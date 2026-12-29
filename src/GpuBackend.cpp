// SPDX-License-Identifier: GPL-3.0-only
#include "GpuBackend.h"
#include "BackendPolicy.h"
#include "FenceWait.h"
#include "FlowGpu.h"
#include "NgxSession.h"
#include "ShaderSource.h"
#if __has_include("NeuralShaders.h")
#include "NeuralShaders.h"
#endif
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <iomanip>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace neural {
using Microsoft::WRL::ComPtr;
namespace {
using Clock = std::chrono::steady_clock;
struct Busy : std::runtime_error { using std::runtime_error::runtime_error; };
double milliseconds(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}
void hr(HRESULT result, const char* phase) {
    if (FAILED(result)) {
        std::ostringstream message;
        message << phase << " HRESULT=0x" << std::hex << static_cast<unsigned>(result);
        throw std::runtime_error(message.str());
    }
}
constexpr unsigned kLanczosLutSize = 257;
constexpr unsigned kSrvsPerDispatch = 9;
constexpr unsigned kUavsPerDispatch = 4;
constexpr unsigned kDescriptorsPerDispatch = kSrvsPerDispatch + kUavsPerDispatch;
constexpr unsigned kDescriptorHeapCapacity = 2048;

struct alignas(16) Parameters {
    Extent source, inference, flow, flowColor;
    unsigned flowGrid = 8; float flowDivisor = 1; unsigned stageMode = 0, view = 0;
    float mix = 1, strength = 1, chroma = 1, lightness = 1, darken = 1, brighten = 1, hue = 0, darkProtect = 0;
    float brightProtect = 0, compression = 0, low = 1, high = 1;
    unsigned debug = 0, af = 0; float weight = 0, appearWeight = 0;
    unsigned history = 0, motion = 0; float testDelta = 0; unsigned recoveryFlags = 0;
    float midtone = 1, chromaProtection = 0; unsigned residualReuse = 0, residualAge = 0;
    // v0.4.0 Native HDR Scheme B parameters (offset 144..175, total 176 bytes).
    unsigned hdr = 0;
    float hdrWhiteScale = 1.f;
    float invHdrWhiteScale = 1.f;
    float hdrPeakScale = 1.f;
    float hdrHiEnd = 1.35f;
    float hdrShoulder = 1.f;
    float hdrLogPeakDenom = 0.f;
    float hdrInvLogPeakDenom = 0.f;
};
static_assert(sizeof(Parameters) == 176);

enum Shader {
    Proxy, ProxyVertical, ProxyHorizontal, ModelTest, Delta, Dense, DenseFloat,
    FlowColor, FlowLuma, Zero, Temporal, Compose, Reuse, ClearChanged, CompareInput, ShaderCount
};
constexpr const char* entries[]{
    "Proxy", "ProxyVertical", "ProxyHorizontal", "ModelTest", "Delta", "Dense", "DenseFloat",
    "FlowColor", "FlowLuma", "Zero", "Temporal", "Compose", "Reuse", "ClearChanged", "CompareInput"
};
static_assert(std::size(entries) == ShaderCount);

struct ShaderBytecode {
    std::array<std::vector<unsigned char>, ShaderCount> bytes;
    double elapsedMs = 0;
};
const ShaderBytecode& shaderBytecode() {
    static const auto cached = [] {
        ShaderBytecode result;
        const auto start = Clock::now();
        for (unsigned i = 0; i < ShaderCount; ++i) {
#ifdef NEURAL_HAS_PRECOMPILED_SHADERS
            const unsigned char* precompiledData = nullptr;
            std::size_t precompiledSize = 0;
            if (precompiledShader(entries[i], precompiledData, precompiledSize) && precompiledData && precompiledSize) {
                result.bytes[i].assign(precompiledData, precompiledData + precompiledSize);
                continue;
            }
#endif
            ComPtr<ID3DBlob> blob, error;
            const D3D_SHADER_MACRO verify[] = {{"VERIFY_INPUT", "1"}, {nullptr, nullptr}};
            const auto compiled = D3DCompile(shaderSource, sizeof(shaderSource) - 1, "neural.hlsl",
                i >= ClearChanged ? verify : nullptr, nullptr, entries[i], "cs_5_0",
                D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS, 0, &blob, &error);
            if (FAILED(compiled)) {
                throw std::runtime_error(std::string("Compile ") + entries[i] + ": " +
                    (error ? std::string(static_cast<const char*>(error->GetBufferPointer()), error->GetBufferSize())
                           : "unknown shader error"));
            }
            auto* data = static_cast<const unsigned char*>(blob->GetBufferPointer());
            result.bytes[i].assign(data, data + blob->GetBufferSize());
        }
        result.elapsedMs = milliseconds(start);
        return result;
    }();
    return cached;
}

struct SharedPipelines {
    ComPtr<ID3D12RootSignature> root;
    std::array<ComPtr<ID3D12PipelineState>, ShaderCount> pipeline;
    ComPtr<ID3D12Resource> lanczosLut;
    double shaderCompileMs = 0;
};

ComPtr<ID3D12Resource> createLanczos2Lut(ID3D12Device* device) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = kLanczosLutSize * sizeof(float);
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buffer;
    hr(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer)), "Create Lanczos2 LUT buffer");
    void* mapped = nullptr;
    D3D12_RANGE readNone{0, 0};
    hr(buffer->Map(0, &readNone, &mapped), "Map Lanczos2 LUT buffer");
    auto* lut = static_cast<float*>(mapped);
    auto sinc = [](double x) {
        if (std::abs(x) < 1e-8) return 1.0;
        const double px = x * 3.14159265358979323846;
        return std::sin(px) / px;
    };
    for (unsigned i = 0; i < kLanczosLutSize; ++i) {
        const double x = 2.0 * static_cast<double>(i) / static_cast<double>(kLanczosLutSize - 1);
        lut[i] = x >= 2.0 ? 0.f : static_cast<float>(sinc(x) * sinc(x * 0.5));
    }
    buffer->Unmap(0, nullptr);
    return buffer;
}

std::shared_ptr<SharedPipelines> buildSharedPipelines(ID3D12Device* device) {
    auto shared = std::make_shared<SharedPipelines>();
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kSrvsPerDispatch, 0, 0, 0};
    ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kUavsPerDispatch, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[3]{};
    for (int i = 0; i < 2; ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[i].DescriptorTable = {1, &ranges[i]};
        params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[2].Constants = {0, 0, static_cast<unsigned>(sizeof(Parameters) / 4)};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 3;
    desc.pParameters = params;
    desc.NumStaticSamplers = 1;
    desc.pStaticSamplers = &sampler;
    ComPtr<ID3DBlob> blob, error;
    hr(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error), "Serialize shader root signature");
    hr(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&shared->root)),
       "Create shader root signature");
    const auto& cached = shaderBytecode();
    shared->shaderCompileMs = cached.elapsedMs;
    for (unsigned i = 0; i < ShaderCount; ++i) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = shared->root.Get();
        pso.CS = {cached.bytes[i].data(), cached.bytes[i].size()};
        hr(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&shared->pipeline[i])), "Create compute pipeline");
    }
    shared->lanczosLut = createLanczos2Lut(device);
    return shared;
}

struct Texture {
    ComPtr<ID3D12Resource> resource;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    Extent extent;
    std::uint64_t allocatedBytes = 0;
    bool uavDirty = false;
};

struct BarrierBatch {
    std::array<D3D12_RESOURCE_BARRIER, 16> items{};
    UINT count = 0;
    void transition(Texture& t, D3D12_RESOURCE_STATES to) {
        if (!t.resource) return;
        if (t.state != to) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {t.resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, t.state, to};
            items[count++] = b;
            t.state = to;
            t.uavDirty = false;
        } else if (to == D3D12_RESOURCE_STATE_UNORDERED_ACCESS && t.uavDirty) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = t.resource.Get();
            items[count++] = b;
            t.uavDirty = false;
        }
    }
    void flush(ID3D12GraphicsCommandList* list) {
        if (count) {
            list->ResourceBarrier(count, items.data());
            count = 0;
        }
    }
};

void transition(ID3D12GraphicsCommandList* list, Texture& t, D3D12_RESOURCE_STATES to) {
    if (!t.resource || t.state == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {t.resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, t.state, to};
    list->ResourceBarrier(1, &b);
    t.state = to;
    t.uavDirty = false;
}

ComPtr<IDXGIAdapter1> adapterFor(ID3D11Device* device) {
    ComPtr<IDXGIDevice> dxgi;
    hr(device->QueryInterface(IID_PPV_ARGS(&dxgi)), "Query OBS DXGI device");
    ComPtr<IDXGIAdapter> adapter;
    hr(dxgi->GetAdapter(&adapter), "Read OBS rendering adapter");
    ComPtr<IDXGIAdapter1> result;
    hr(adapter.As(&result), "Query OBS adapter");
    return result;
}

const char* staticStateLiteral(const std::string& state) noexcept {
    if (state == "processing") return "processing";
    if (state == "busy") return "busy";
    if (state == "initializing") return "initializing";
    if (state == "degraded") return "degraded";
    if (state == "passthrough") return "passthrough";
    return "waiting";
}

bool flowChanged(const Settings& a, const Settings& b) {
    if (a.flow != b.flow) return true;
    if (a.flow == 1 && a.amdQuality != b.amdQuality) return true;
    if (a.flow == 2 && a.nvQuality != b.nvQuality) return true;
    if ((a.flow == 3 || a.flow == 4) && a.laminarQuality != b.laminarQuality) return true;
    if (a.flow == 0 && (a.af >= 2) != (b.af >= 2)) return true;
    if ((a.flow == 3 || a.flow == 4) && a.hdr != b.hdr) return true;
    return false;
}
} // namespace

void warmShaderBytecode() { (void)shaderBytecode(); }

std::string Diagnostics::report() const {
    std::ostringstream out;
    out << std::fixed << std::setprecision(3)
        << "DLSS5 Neural Filter\nstate=" << state << "\nerror=" << error << "\nfirstError=" << firstError
        << "\nsource=" << source.width << 'x' << source.height << "\ninference=" << inference.width << 'x' << inference.height
        << "\nhdr=" << hdr << "; sdrWhiteNits=" << sdrWhiteNits << "; hdrPeakNits=" << hdrPeakNits
        << "; externalRuntime=" << externalRuntime
        << "\n" << identity << "\nflow=" << flow << "; valid=" << flowValid << "; flowDispatches=" << flowDispatches
        << "\nframes=" << frames << "; Evaluate=" << evaluations << "; cacheHits=" << cacheHits
        << "; resets=" << resets << "; passthrough=" << passthrough
        << "; temporalCommits=" << temporalCommits << "; nrMotionValid=" << nrMotionValid
        << "; exactInputComparisons=" << inputComparisons
        << "\nrenderRequests=" << renderRequests << "; completedFrames=" << completedFrames
        << "; displays=" << displays << "; busy=" << busy << "; skippedCandidates=" << droppedCandidates
        << "\nsubmittedFence=" << submittedFence << "; completedFence=" << completedFence
        << "; displayedFrame=" << displayedFrame << "; outputAgeMs=" << outputAgeMs
        << "; outputAvailable=" << outputAvailable
        << "\nrequestedModelPreset=" << modelPreset << "; actualModel=unknown; processingMode=" << processingMode
        << "; updateInterval=" << updateInterval << "; currentPercent=" << currentPercent
        << "; fullUpdates=" << fullUpdates << "; lightweightComposites=" << lightweightComposites
        << "; residualAge=" << residualAge << "; adaptive=" << adaptiveReason
        << "\ninitializationMs=" << initializationMs << "; shaderCompileMs=" << shaderCompileMs
        << "; featureCreateMs=" << featureCreateMs
        << "\ncpuRecordSubmitMs=" << cpuSubmitMs << "; allocatorWaitMs=" << waitMs
        << "\ngpuPrepareMs=" << gpuPrepareMs << "; gpuFlowMs=" << gpuFlowMs << "; gpuNrMs=" << gpuNrMs
        << "; gpuPostMs=" << gpuPostMs << "; gpuTemporalMs=" << gpuTemporalMs
        << "; gpuD3D12TotalMs=" << gpuTotalMs
        << "\nownedTextureAllocationBytes=" << allocatedBytes
        << "\nGPU timings cover D3D12 stages; OBS capture/draw and D3D11 copies are not included."
        << "\nNGX private allocations and optical-flow context allocations are additional.";
    return out.str();
}

struct GpuBackend::Impl {
    mutable std::mutex mutex;
    Diagnostics diag;
    BackendTestMode mode;
    ComPtr<ID3D11Device5> device11;
    ComPtr<ID3D11DeviceContext4> context11;
    ComPtr<ID3D11Texture2D> sharedInput11, sharedOutput11;
    ComPtr<ID3D11Fence> inputFence11, outputFence11;
    ComPtr<ID3D12Device> device;
    std::shared_ptr<NgxSession> ngx;
    ComPtr<ID3D12CommandQueue> queue;
    std::array<ComPtr<ID3D12CommandAllocator>, 3> allocator;
    std::array<ComPtr<ID3D12GraphicsCommandList>, 3> list;
    ComPtr<ID3D12Fence> inputFence, completed;
    std::uint64_t inputValue = 0, submitted = 0, obsDrainValue = 0;
    HANDLE event = nullptr;
    std::shared_ptr<SharedPipelines> pipelines;
    ComPtr<ID3D12DescriptorHeap> descriptors;
    unsigned descriptorSize = 0, descriptorCursor = 0;
    ComPtr<ID3D12QueryHeap> queries;
    ComPtr<ID3D12Resource> timingReadback;
    std::uint64_t frequency = 0;
    bool timingsPending = false, initialized = false, failed = false, forceReset = true, nvResetPending = true;
    int nvParity = 0;
    bool nvHavePrevious = false;
    bool hdrActive = false;

    // GPU textures (right-sized & lazily allocated where possible)
    Texture input, output, proxy, proxyIntermediate, zeroMotion, depth, motion;
    Texture reducedDelta, metrics, stable, previousDelta, previousGuide, nextGuide, previousInput, reprojected;
    std::array<Texture, 2> flowColor;
    std::array<ComPtr<ID3D11Texture2D>, 2> flowColor11;
    Texture changedFlag;
    ComPtr<ID3D12Resource> changedReadback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT changedFootprint{};

    struct Pass {
        Texture output;
        NVSDK_NGX_Parameter* parameters = nullptr;
        NVSDK_NGX_Handle* handle = nullptr;
        bool reset = true;
    };
    std::array<Pass, 3> passes;
    std::unique_ptr<FlowGpu> flow;
    Settings previousSettings;
    Settings preparedSettings;
    int preparedPasses = 0;
    FrameKey lastKey;
    std::uint64_t previousTime = 0;
    std::uint64_t lastObserveTime = 0;
    bool hasInput = false, hasNeural = false, hasHistory = false, constantZerosInitialized = false;
    bool realtime = false, ready = false, resetPending = false;
    bool reuseOnly = false;
    std::unique_ptr<Impl> lightweight;
    detail::InputClock clock;
    detail::AdaptiveResolution adaptive;
    std::uint64_t lastFullSerial = 0, submittedSerial = 0, submittedEpoch = 0;
    int lastProcessingMode = 0;
    int lastUpdateInterval = 2;

    struct Snapshot {
        Texture proxy, result, reference;
        FrameKey key;
        Settings settings;
        std::uint64_t serial = 0, epoch = 0, time = 0, fence = 0, readFence = 0;
        bool valid = false;
    };
    std::array<Snapshot, 2> snapshots;
    int snapshotWrite = -1;
    std::array<Texture, 3> motionChain;
    unsigned validLinks = 0;
    std::uint64_t lastLightSerial = 0, lastLightEpoch = 0;
    bool lightInvalid = false, lightNeedsUpdate = false;
    Texture alternateOutput;
    ComPtr<ID3D11Texture2D> alternateOutput11;

    enum class Pending { None, Frame, Verify };
    Pending pending = Pending::None;
    int readySlot = 0, writeSlot = 0, displaySlot = 0;
    std::array<std::uint64_t, 2> slotReadFence{}, slotFrame{}, slotTime{};
    std::array<std::uint64_t, 2> slotEpoch{};
    std::uint64_t requiredEpoch = 0;
    std::array<Settings, 2> slotSettings{};
    std::array<FrameKey, 2> slotKey{};
    std::array<bool, 2> slotInvalidateDisplay{};
    std::array<bool, 2> slotHasResidual{};
    std::uint64_t outputSerial = 0, displayCycle = 0;
    std::uint64_t lastBusyCycle = 0;
    bool displayFrozen = false, verificationReady = false, verificationChanged = false;
    bool degraded = false;
    unsigned recoveryFrames = 0;
    ComPtr<ID3D12Fence> testDelayFence;
    std::uint64_t testDelayValue = 0;
    unsigned testDelayMs = 0;
    std::jthread testDelayWorker;
    FrameKey verificationKey;
    Extent sourceExtent, inference;
    unsigned waitBudgetMs = 3;

    explicit Impl(BackendTestMode value, unsigned timeout = 3, BackendScheduling scheduling = BackendScheduling::Immediate)
        : mode(value), realtime(scheduling == BackendScheduling::CompletedFrames), waitBudgetMs(timeout) {}
    ~Impl() {
        if (ngx) for (auto& p : passes) ngx->release(p.parameters, p.handle);
        if (event) CloseHandle(event);
    }

    bool inFlight() const noexcept {
        if (lightweight && lightweight->inFlight()) return true;
        if (completed && completed->GetCompletedValue() < submitted) return true;
        if (inputFence && inputFence->GetCompletedValue() < obsDrainValue) return true;
        return flow && flow->fence() && flow->fence()->GetCompletedValue() < flow->fenceValue();
    }

    void wait(unsigned timeout, bool waitObs = false) {
        if (flow) flow->check();
        const bool gpuPending = (completed && completed->GetCompletedValue() < submitted) ||
            (flow && flow->fence() && flow->fence()->GetCompletedValue() < flow->fenceValue());
        if (!gpuPending && !(waitObs && inputFence && inputFence->GetCompletedValue() < obsDrainValue)) {
            if (flow) flow->check();
            if (waitObs && lightweight) lightweight->wait(timeout, true);
            return;
        }
        const auto start = Clock::now();
        if (completed->GetCompletedValue() < submitted) {
            if (!waitForFence(completed.Get(), submitted, event, timeout))
                throw Busy("GPU completion is pending");
        }
        if (flow && flow->fence() && flow->fence()->GetCompletedValue() < flow->fenceValue()) {
            const auto elapsed = milliseconds(start);
            const unsigned remaining = elapsed >= timeout ? 0 : timeout - static_cast<unsigned>(elapsed);
            if (!waitForFence(flow->fence(), flow->fenceValue(), event, remaining))
                throw Busy("Optical-flow completion is pending");
        }
        if (waitObs && inputFence && inputFence->GetCompletedValue() < obsDrainValue) {
            const auto elapsed = milliseconds(start);
            const unsigned remaining = elapsed >= timeout ? 0 : timeout - static_cast<unsigned>(elapsed);
            if (!waitForFence(inputFence.Get(), obsDrainValue, event, remaining))
                throw Busy("OBS output copy is pending");
        }
        diag.waitMs = milliseconds(start);
        if (flow) flow->check();
        if (waitObs && lightweight) {
            const auto elapsed = milliseconds(start);
            lightweight->wait(elapsed >= timeout ? 0 : timeout - static_cast<unsigned>(elapsed), true);
        }
    }

    Texture texture(Extent e, DXGI_FORMAT format, bool shared = false, ComPtr<ID3D11Texture2D>* native = nullptr) {
        Texture t;
        t.extent = e;
        t.format = format;
        if (shared) {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = e.width;
            desc.Height = e.height;
            desc.ArraySize = 1;
            desc.MipLevels = 1;
            desc.Format = format;
            desc.SampleDesc.Count = 1;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
            desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
            hr(device11->CreateTexture2D(&desc, nullptr, native->ReleaseAndGetAddressOf()), "Create OBS shared texture");
            ComPtr<IDXGIResource1> dxgi;
            hr(native->As(&dxgi), "Query shared texture");
            HANDLE handle = nullptr;
            hr(dxgi->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle),
               "Share OBS texture");
            const auto result = device->OpenSharedHandle(handle, IID_PPV_ARGS(&t.resource));
            CloseHandle(handle);
            hr(result, "Open OBS texture in D3D12");
        } else {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = e.width;
            desc.Height = e.height;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Format = format;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            hr(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(&t.resource)), "Allocate neural texture");
        }
        const auto desc = t.resource->GetDesc();
        t.allocatedBytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
        diag.allocatedBytes += t.allocatedBytes;
        return t;
    }

    void releaseTexture(Texture& t) noexcept {
        if (t.allocatedBytes <= diag.allocatedBytes) diag.allocatedBytes -= t.allocatedBytes;
        t = {};
    }

    void createSharedFence(ComPtr<ID3D12Fence>& gpu, ComPtr<ID3D11Fence>& obs) {
        hr(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&gpu)), "Create shared graphics fence");
        HANDLE handle = nullptr;
        hr(device->CreateSharedHandle(gpu.Get(), nullptr, GENERIC_ALL, nullptr, &handle), "Share graphics fence");
        const auto result = device11->OpenSharedFence(handle, IID_PPV_ARGS(&obs));
        CloseHandle(handle);
        hr(result, "Open graphics fence in OBS");
    }

    void ensurePassTexture(int index) {
        if (!passes[index].output.resource)
            passes[index].output = texture(inference, DXGI_FORMAT_R8G8B8A8_UNORM);
    }

    void ensureTemporalResources(bool isHdr) {
        if (!stable.resource) stable = texture(sourceExtent, DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (!previousDelta.resource) previousDelta = texture(sourceExtent, DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (!isHdr) {
            // SDR temporal guide uses R8G8B8A8_UNORM (half bandwidth, zero pow() on previous frame).
            if (!previousGuide.resource) previousGuide = texture(sourceExtent, DXGI_FORMAT_R8G8B8A8_UNORM);
            if (!nextGuide.resource) nextGuide = texture(sourceExtent, DXGI_FORMAT_R8G8B8A8_UNORM);
        }
    }

    void ensureDisplayResources() {
        if (!sharedInput11) {
            releaseTexture(input);
            input = texture(sourceExtent, DXGI_FORMAT_R16G16B16A16_FLOAT, true, &sharedInput11);
        }
        if (!sharedOutput11) {
            output = texture(sourceExtent, DXGI_FORMAT_R16G16B16A16_FLOAT, true, &sharedOutput11);
        }
        if (realtime && !alternateOutput11) {
            alternateOutput = texture(sourceExtent, DXGI_FORMAT_R16G16B16A16_FLOAT, true, &alternateOutput11);
        }
        if (!reducedDelta.resource) reducedDelta = texture(inference, DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (!metrics.resource) metrics = texture(inference, DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (!previousInput.resource) previousInput = texture(sourceExtent, DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (!changedFlag.resource) {
            changedFlag = texture({1, 1}, DXGI_FORMAT_R32_UINT);
            const auto flagDesc = changedFlag.resource->GetDesc();
            UINT64 flagBytes = 0;
            device->GetCopyableFootprints(&flagDesc, 0, 1, 0, &changedFootprint, nullptr, nullptr, &flagBytes);
            D3D12_HEAP_PROPERTIES readback{};
            readback.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC buffer{};
            buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            buffer.Width = flagBytes;
            buffer.Height = 1;
            buffer.DepthOrArraySize = 1;
            buffer.MipLevels = 1;
            buffer.SampleDesc.Count = 1;
            buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            hr(device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(&changedReadback)), "Allocate input-verification metadata");
        }
    }

    void initialize(ID3D11Device* obs, Extent source, const Settings& settings,
                    ID3D12Device* sharedDevice = nullptr,
                    ID3D11DeviceContext4* sharedContext = nullptr,
                    std::shared_ptr<SharedPipelines> sharedPipelines = nullptr) {
        const auto initializeStart = Clock::now();
        previousSettings = preparedSettings = settings;
        lastProcessingMode = settings.processingMode;
        lastUpdateInterval = settings.updateInterval;
        hdrActive = settings.hdr;
        sourceExtent = source;
        inference = inferenceExtent(source, settings);
        if (!safeExtent(inference) || source.width > 3840 || source.height > 2160)
            throw std::runtime_error("Inference safety envelope: 256x144 through 3840x2160; lower source scaling or size is unsupported");
        hr(obs->QueryInterface(IID_PPV_ARGS(&device11)), "OBS device lacks ID3D11Device5 shared-fence capability");
        if (sharedContext) context11 = sharedContext;
        else {
            ComPtr<ID3D11DeviceContext> context;
            obs->GetImmediateContext(&context);
            hr(context.As(&context11), "OBS context lacks ID3D11DeviceContext4 shared-fence capability");
        }
        auto adapter = adapterFor(obs);
        if (sharedDevice) {
            device = sharedDevice;
            diag.identity = ngx ? ngx->identity : "private residual-composition queue";
        } else if (mode == BackendTestMode::Neural) {
            ngx = NgxSession::acquire(adapter.Get(), settings.runtime);
            device = ngx->device;
            diag.identity = ngx->identity;
            diag.externalRuntime = ngx->isExternalRuntime();
        } else {
            hr(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)),
               "Create identity-test D3D12 device");
            diag.identity = "TEST BACKEND: not neural inference";
        }
        D3D12_COMMAND_QUEUE_DESC q{};
        ComPtr<IDXGIDevice> hostDxgi;
        INT hostPriority = 0;
        if (SUCCEEDED(obs->QueryInterface(IID_PPV_ARGS(&hostDxgi)))) hostDxgi->GetGPUThreadPriority(&hostPriority);
        hr(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)), "Create private graphics queue");
        diag.identity += "; hostGpuPriority=" + std::to_string(hostPriority) +
                         "; privateQueuePriority=" + std::to_string(q.Priority);
        for (int i = 0; i < 3; ++i) {
            hr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator[i])),
               "Create graphics allocator");
            hr(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator[i].Get(), nullptr,
                IID_PPV_ARGS(&list[i])), "Create graphics list");
            hr(list[i]->Close(), "Close initial list");
        }
        createSharedFence(inputFence, inputFence11);
        createSharedFence(completed, outputFence11);
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) throw std::runtime_error("Create graphics completion event failed");

        const bool alternatingParent = !reuseOnly && settings.processingMode == 1;
        if (alternatingParent) {
            // Alternating parent is NR-snapshot-only: receives D3D12 copies from
            // lightweight, never duplicates display, temporal, or FlowGpu state.
            input = texture(source, DXGI_FORMAT_R16G16B16A16_FLOAT);
        } else {
            ensureDisplayResources();
        }
        proxy = texture(inference, DXGI_FORMAT_R8G8B8A8_UNORM);
        if (!reuseOnly) {
            for (int i = 0; i < settings.passes; ++i) ensurePassTexture(i);
            zeroMotion = texture(inference, DXGI_FORMAT_R32G32_FLOAT);
            depth = texture(inference, DXGI_FORMAT_R32_FLOAT);
        }
        motion = texture(inference, DXGI_FORMAT_R32G32_FLOAT);
        if (reuseOnly) {
            for (auto& link : motionChain) link = texture(inference, DXGI_FORMAT_R32G32_FLOAT);
            reprojected = texture(inference, DXGI_FORMAT_R16G16B16A16_FLOAT);
        }

        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap.NumDescriptors = kDescriptorHeapCapacity;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        hr(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&descriptors)), "Create shader descriptor arena");
        descriptorSize = device->GetDescriptorHandleIncrementSize(heap.Type);

        pipelines = sharedPipelines ? std::move(sharedPipelines) : buildSharedPipelines(device.Get());
        diag.shaderCompileMs = pipelines->shaderCompileMs;

        D3D12_QUERY_HEAP_DESC query{};
        query.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        query.Count = 12;
        hr(device->CreateQueryHeap(&query, IID_PPV_ARGS(&queries)), "Create GPU timestamp queries");
        D3D12_HEAP_PROPERTIES readback{};
        readback.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = 12 * sizeof(std::uint64_t);
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hr(device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&timingReadback)), "Allocate timing readback");
        hr(queue->GetTimestampFrequency(&frequency), "Query GPU timestamp frequency");

        if (!alternatingParent) {
            flow = std::make_unique<FlowGpu>();
            configureFlow(settings);
        } else {
            diag.flow = "shared-lightweight";
        }
        diag.source = source;
        diag.inference = inference;
        diag.hdr = settings.hdr;
        diag.sdrWhiteNits = settings.sdrWhiteNits;
        diag.hdrPeakNits = settings.hdrPeakNits;
        initialized = true;
        previousSettings = settings;
        diag.initializationMs = milliseconds(initializeStart);
    }

    void configureFlow(const Settings& settings) {
        if (!flow) flow = std::make_unique<FlowGpu>();
        for (int i = 0; i < 2; ++i) {
            releaseTexture(flowColor[i]);
            flowColor11[i].Reset();
        }
        nvParity = 0;
        nvHavePrevious = false;
        nvResetPending = true;
        try {
            flow->initialize(device.Get(), device11.Get(), inference, settings);
            const auto kind = flow->executionKind();
            if (kind == FlowExecutionKind::AsyncD3D11TwoFrame) {
                for (int i = 0; i < 2; ++i)
                    flowColor[i] = texture(flow->colorExtent(), flow->colorFormat(), true, &flowColor11[i]);
                flow->prepareNvInputs(flowColor[0].resource.Get(), flowColor[1].resource.Get(),
                    flowColor11[0].Get(), flowColor11[1].Get());
            } else if (kind == FlowExecutionKind::AsyncD3D11SingleFrame) {
                flowColor[0] = texture(flow->colorExtent(), flow->colorFormat(), true, &flowColor11[0]);
                flow->prepareLaminarInput(flowColor[0].resource.Get(), flowColor11[0].Get());
            } else if (kind == FlowExecutionKind::InlineD3D12) {
                flowColor[0] = texture(flow->colorExtent(), flow->colorFormat());
            }
            diag.flow = flow->description();
        } catch (const std::exception& e) {
            Settings none = settings;
            none.flow = 0;
            none.af = 0;
            flow->initialize(device.Get(), device11.Get(), inference, none);
            diag.flow = std::string("unavailable; fallback=zero-NR-motion/static-AF; ") + e.what();
            writeDiagnosticLog(diag.flow);
        }
        preparedSettings.flow = settings.flow;
        preparedSettings.amdQuality = settings.amdQuality;
        preparedSettings.nvQuality = settings.nvQuality;
        preparedSettings.laminarQuality = settings.laminarQuality;
        preparedSettings.af = settings.af;
    }

    ID3D12GraphicsCommandList* begin(int index) {
        hr(allocator[index]->Reset(), "Reset completed allocator");
        hr(list[index]->Reset(allocator[index].Get(), nullptr), "Reset completed command list");
        return list[index].Get();
    }

    void submit(int index) {
        hr(list[index]->Close(), "Close graphics list");
        ID3D12CommandList* command[]{list[index].Get()};
        queue->ExecuteCommandLists(1, command);
        hr(queue->Signal(completed.Get(), ++submitted), "Signal graphics completion");
    }

    void timestamp(ID3D12GraphicsCommandList* command, unsigned index) {
        command->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
    }

    void harvest() {
        if (!timingsPending) return;
        void* data = nullptr;
        D3D12_RANGE range{0, 12 * sizeof(std::uint64_t)};
        hr(timingReadback->Map(0, &range, &data), "Read completed GPU timestamps");
        const auto* ticks = static_cast<const std::uint64_t*>(data);
        auto duration = [&](int a, int b) {
            return ticks[b] >= ticks[a] ? (ticks[b] - ticks[a]) * 1000.0 / frequency : 0.;
        };
        diag.gpuPrepareMs = duration(0, 1);
        diag.gpuFlowMs = duration(2, 3);
        diag.gpuNrMs = duration(4, 5);
        diag.gpuPostMs = duration(6, 7);
        diag.gpuTemporalMs = duration(8, 9);
        diag.gpuTotalMs = duration(0, 11);
        D3D12_RANGE none{0, 0};
        timingReadback->Unmap(0, &none);
        timingsPending = false;
        if (!realtime && !reuseOnly) ++diag.completedFrames;
    }

    void dispatch(ID3D12GraphicsCommandList* command, Shader shader, Parameters params, Extent extent,
                  const std::array<Texture*, 8>& srvs = {}, const std::array<Texture*, 4>& uavs = {},
                  bool bindLanczosLut = false) {
        if (descriptorCursor + kDescriptorsPerDispatch > kDescriptorHeapCapacity)
            throw std::runtime_error("Shader descriptor arena exhausted");
        const unsigned base = descriptorCursor;
        descriptorCursor += kDescriptorsPerDispatch;

        BarrierBatch batch;
        for (unsigned i = 0; i < 8; ++i)
            if (srvs[i]) batch.transition(*srvs[i], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        for (unsigned i = 0; i < 4; ++i)
            if (uavs[i]) batch.transition(*uavs[i], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        batch.flush(command);

        auto cpu = descriptors->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += static_cast<SIZE_T>(base) * descriptorSize;
        for (unsigned i = 0; i < 8; ++i) {
            auto* tex = srvs[i];
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
            d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Format = tex ? tex->format : (i == 6 ? DXGI_FORMAT_R16G16_SINT :
                                            i == 7 ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT);
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(tex ? tex->resource.Get() : nullptr, &d, cpu);
            cpu.ptr += descriptorSize;
        }
        // Slot t8: Buffer<float> Lanczos2 LUT (257 entries)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
            d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            d.Format = DXGI_FORMAT_R32_FLOAT;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Buffer.FirstElement = 0;
            d.Buffer.NumElements = bindLanczosLut ? kLanczosLutSize : 0;
            device->CreateShaderResourceView(bindLanczosLut ? pipelines->lanczosLut.Get() : nullptr, &d, cpu);
            cpu.ptr += descriptorSize;
        }
        for (unsigned i = 0; i < 4; ++i) {
            auto* tex = uavs[i];
            D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
            d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            d.Format = tex ? tex->format : (i == 2 ? DXGI_FORMAT_R32G32_FLOAT :
                                            i == 3 ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT);
            device->CreateUnorderedAccessView(tex ? tex->resource.Get() : nullptr, nullptr, &d, cpu);
            cpu.ptr += descriptorSize;
        }
        auto gpu = descriptors->GetGPUDescriptorHandleForHeapStart();
        gpu.ptr += static_cast<UINT64>(base) * descriptorSize;
        ID3D12DescriptorHeap* heaps[]{descriptors.Get()};
        command->SetDescriptorHeaps(1, heaps);
        command->SetComputeRootSignature(pipelines->root.Get());
        command->SetPipelineState(pipelines->pipeline[shader].Get());
        command->SetComputeRootDescriptorTable(0, gpu);
        gpu.ptr += static_cast<UINT64>(kSrvsPerDispatch) * descriptorSize;
        command->SetComputeRootDescriptorTable(1, gpu);
        command->SetComputeRoot32BitConstants(2, sizeof(params) / 4, &params, 0);
        command->Dispatch((extent.width + 7) / 8, (extent.height + 7) / 8, 1);
        for (auto* tex : uavs) if (tex) tex->uavDirty = true;
    }

    void copy(ID3D12GraphicsCommandList* command, Texture& destination, Texture& source) {
        BarrierBatch batch;
        batch.transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE);
        batch.transition(destination, D3D12_RESOURCE_STATE_COPY_DEST);
        batch.flush(command);
        command->CopyResource(destination.resource.Get(), source.resource.Get());
    }

    Parameters parameters(const Settings& settings, std::uint64_t now, bool history, bool motionValid) {
        Parameters p;
        p.source = sourceExtent;
        p.inference = inference;
        p.mix = settings.mix;
        p.strength = settings.strength;
        p.chroma = settings.chroma;
        p.lightness = settings.lightness;
        p.darken = settings.darken;
        p.brighten = settings.brighten;
        p.hue = settings.hue;
        p.darkProtect = settings.darkProtect;
        p.brightProtect = settings.brightProtect;
        p.compression = settings.compression;
        p.low = settings.low;
        p.high = settings.high;
        p.view = settings.view;
        p.debug = settings.debug;
        p.af = settings.af;
        p.midtone = settings.midtone;
        p.chromaProtection = settings.chromaProtection;
        // Missing flow is an explicit static fallback, never stale vector reuse.
        if (p.af >= 2 && (!flow || !flow->method())) p.af = 1;
        p.weight = historyWeight(previousTime, now, settings.responseMs, settings.afStrength);
        p.appearWeight = historyWeight(previousTime, now, 180, settings.afStrength);
        p.history = history;
        p.motion = motionValid;
        p.testDelta = mode == BackendTestMode::ControlledDelta ? .03f : 0;
        p.recoveryFlags = (settings.processingMode == 1 && settings.flow != 0 && flow && flow->supportsRecovery()) ? 1u : 0u;
        if (flow && flow->method()) {
            p.flow = flow->vectorExtent();
            p.flowColor = flow->colorExtent();
            p.flowGrid = static_cast<unsigned>(flow->grid());
            p.flowDivisor = flow->divisor();
        }
        if (settings.hdr) {
            const float sdrWhite = (std::isfinite(settings.sdrWhiteNits) && settings.sdrWhiteNits > 0.f)
                ? std::clamp(settings.sdrWhiteNits, 80.f, 1000.f) : 203.f;
            const float hdrPeak = (std::isfinite(settings.hdrPeakNits) && settings.hdrPeakNits >= sdrWhite)
                ? std::clamp(settings.hdrPeakNits, sdrWhite, 10000.f) : std::max(1000.f, sdrWhite);
            p.hdr = 1u | (sourceExtent != inference ? 2u : 0u);
            p.hdrWhiteScale = std::max(sdrWhite / 80.f, 1e-4f);
            p.invHdrWhiteScale = 1.f / p.hdrWhiteScale;
            p.hdrPeakScale = std::clamp(hdrPeak / sdrWhite, 1.f, 125.f);
            p.hdrHiEnd = std::max(1.05f, std::cbrt(p.hdrPeakScale));
            p.hdrShoulder = 1.f;
            p.hdrLogPeakDenom = std::log1p(p.hdrPeakScale / p.hdrShoulder);
            p.hdrInvLogPeakDenom = p.hdrLogPeakDenom > 0.f ? 1.f / p.hdrLogPeakDenom : 0.f;
        }
        return p;
    }

    void recordProxy(ID3D12GraphicsCommandList* command, const Parameters& params) {
        if (sourceExtent == inference) {
            dispatch(command, Proxy, params, inference, {&input}, {&proxy});
        } else {
            if (!proxyIntermediate.resource)
                proxyIntermediate = texture({sourceExtent.width, inference.height}, DXGI_FORMAT_R16G16B16A16_FLOAT);
            dispatch(command, ProxyVertical, params, {sourceExtent.width, inference.height},
                {&input}, {&proxyIntermediate}, true);
            dispatch(command, ProxyHorizontal, params, inference,
                {&proxyIntermediate}, {&proxy}, true);
        }
    }

    void recordFlow(ID3D12GraphicsCommandList*& command, int& listIndex,
                    const Parameters& params, const Settings& settings,
                    bool same, bool reset, bool contiguous, bool motionValid) {
        if (!flow || !flow->method()) return;
        const auto kind = flow->executionKind();
        if (kind == FlowExecutionKind::AsyncD3D11TwoFrame) {
            // Ping-pong NVOF R8 inputs: run FlowLuma ONCE per frame, zero previousProxy copy.
            if (!same || !nvHavePrevious) {
                const int cur = nvParity;
                const int prev = 1 - nvParity;
                dispatch(command, FlowLuma, params, flow->colorExtent(), {&proxy},
                    {nullptr, nullptr, nullptr, &flowColor[cur]});
                transition(command, flowColor[cur], D3D12_RESOURCE_STATE_COMMON);
                if (!same && motionValid && nvHavePrevious) {
                    submit(listIndex);
                    flow->submitNv(flowColor[cur].resource.Get(), flowColor[prev].resource.Get(),
                        flowColor11[cur].Get(), flowColor11[prev].Get(),
                        completed.Get(), submitted, nvResetPending);
                    nvResetPending = false;
                    hr(queue->Wait(flow->fence(), flow->fenceValue()), "Wait NVOF completion");
                    listIndex = (listIndex + 1) % 3;
                    command = begin(listIndex);
                    Texture vectors;
                    vectors.resource = flow->vectors();
                    vectors.extent = flow->vectorExtent();
                    vectors.format = flow->vectorFormat();
                    dispatch(command, Dense, params, inference,
                        {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &vectors},
                        {nullptr, nullptr, &motion});
                    transition(command, vectors, D3D12_RESOURCE_STATE_COMMON);
                    ++diag.flowDispatches;
                }
                if (!same || !nvHavePrevious) {
                    nvParity = 1 - nvParity;
                    nvHavePrevious = true;
                }
            }
            return;
        }
        if (!(!same || (reset && flow->readyForMotion()))) return;
        if (kind == FlowExecutionKind::InlineD3D12) {
            dispatch(command, FlowColor, params, flow->colorExtent(), {&proxy}, {&flowColor[0]});
            transition(command, flowColor[0], D3D12_RESOURCE_STATE_COMMON);
            flow->recordAmd(command, flowColor[0].resource.Get(), reset || !contiguous);
            ++diag.flowDispatches;
            if (motionValid) {
                Texture vectors;
                vectors.resource = flow->vectors();
                vectors.extent = flow->vectorExtent();
                vectors.format = flow->vectorFormat();
                dispatch(command, Dense, params, inference,
                    {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &vectors},
                    {nullptr, nullptr, &motion});
                transition(command, vectors, D3D12_RESOURCE_STATE_COMMON);
            }
        } else if (kind == FlowExecutionKind::AsyncD3D11SingleFrame) {
            if (flow->colorFormat() == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                Parameters fp = params;
                fp.stageMode |= 2u; // Unpremultiply straight linear HDR for Laminar LinearHdr
                dispatch(command, FlowColor, fp, flow->colorExtent(), {&input}, {&flowColor[0]});
            } else if (flow->colorExtent() == inference && proxy.format == flowColor[0].format) {
                copy(command, flowColor[0], proxy);
            } else {
                dispatch(command, FlowColor, params, flow->colorExtent(), {&proxy}, {&flowColor[0]});
            }
            transition(command, flowColor[0], D3D12_RESOURCE_STATE_COMMON);
            submit(listIndex);
            const ColorTransfer transfer = (flow->colorFormat() == DXGI_FORMAT_R16G16B16A16_FLOAT)
                ? (settings.hdr ? settings.colorTransfer : ColorTransfer::LinearHdr)
                : ColorTransfer::SdrGamma;
            flow->submitLaminar(flowColor[0].resource.Get(), flowColor11[0].Get(),
                completed.Get(), submitted, transfer, settings.sdrWhiteNits, reset || !contiguous);
            hr(queue->Wait(flow->fence(), flow->fenceValue()), "Wait Laminar completion");
            listIndex = (listIndex + 1) % 3;
            command = begin(listIndex);
            ++diag.flowDispatches;
            if (motionValid) {
                Texture vectors;
                vectors.resource = flow->vectors();
                vectors.extent = flow->vectorExtent();
                vectors.format = flow->vectorFormat();
                dispatch(command, DenseFloat, params, inference,
                    {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &vectors},
                    {nullptr, nullptr, &motion});
                transition(command, vectors, D3D12_RESOURCE_STATE_COMMON);
            }
        }
    }

    Texture& frameOutput(int slot) { return slot ? alternateOutput : output; }
    ID3D11Texture2D* frameOutput11(int slot) { return slot ? alternateOutput11.Get() : sharedOutput11.Get(); }

    void poll(std::uint64_t now) {
        if (!initialized) return;
        if (flow) flow->check();
        diag.submittedFence = submitted;
        diag.completedFence = completed->GetCompletedValue();
        if (diag.completedFence == UINT64_MAX) throw std::runtime_error("GPU fence reports device removal");
        if (pending == Pending::None || diag.completedFence < submitted) return;
        if (flow) flow->check();
        if (pending == Pending::Frame) {
            harvest();
            ready = true;
            readySlot = writeSlot;
            ++diag.completedFrames;
            if (snapshotWrite >= 0) {
                snapshots[snapshotWrite].valid = true;
                snapshotWrite = -1;
            }
            if (slotInvalidateDisplay[readySlot]) displayFrozen = false;
            if (now >= slotTime[readySlot] && now - slotTime[readySlot] < 100000000ull) ++recoveryFrames;
            else recoveryFrames = 0;
        } else {
            void* data = nullptr;
            D3D12_RANGE range{0, sizeof(unsigned)};
            hr(changedReadback->Map(0, &range, &data), "Read completed input verification");
            verificationChanged = *static_cast<const unsigned*>(data) != 0;
            D3D12_RANGE none{0, 0};
            changedReadback->Unmap(0, &none);
            verificationReady = true;
            ++diag.inputComparisons;
        }
        pending = Pending::None;
    }

    bool display(ID3D11Texture2D* destination, FrameKey key, std::uint64_t now, bool busyState = false) {
        diag.outputAvailable = false;
        if (!ready || key.extent != sourceExtent || (reuseOnly && slotEpoch[readySlot] != requiredEpoch) ||
            slotKey[readySlot].generation != key.generation || slotKey[readySlot].inputRevision != key.inputRevision) {
            diag.state = busyState ? "busy" : "initializing";
            return false;
        }
        if (!displayFrozen || displayCycle != key.cycle || degraded ||
            slotKey[displaySlot].generation != key.generation || slotKey[displaySlot].inputRevision != key.inputRevision ||
            (reuseOnly && slotEpoch[displaySlot] != requiredEpoch)) {
            displaySlot = readySlot;
            displayCycle = key.cycle;
            displayFrozen = true;
        }
        diag.outputAgeMs = now > slotTime[displaySlot] ? (now - slotTime[displaySlot]) / 1000000. : 0;
        if (diag.outputAgeMs > 500) { if (!degraded) recoveryFrames = 0; degraded = true; }
        if (degraded && recoveryFrames >= 3) degraded = false;
        if (degraded) { diag.state = "degraded"; return false; }
        // This slot's D3D12 fence is already complete. Never add a wait for
        // current inference to the OBS immediate context.
        context11->CopyResource(destination, frameOutput11(displaySlot));
        slotReadFence[displaySlot] = obsDrainValue = ++inputValue;
        hr(context11->Signal(inputFence11.Get(), obsDrainValue), "Signal displayed OBS copy");
        context11->Flush();
        ++diag.displays;
        diag.displayedFrame = slotFrame[displaySlot];
        diag.outputAvailable = true;
        diag.state = busyState ? "busy" : "processing";
        diag.error.clear();
        return true;
    }

    bool hold(ID3D11Texture2D* destination, FrameKey key, std::uint64_t now) {
        ++diag.busy;
        if (key.cycle != lastKey.cycle && key.cycle != lastBusyCycle) {
            ++diag.droppedCandidates;
            lastBusyCycle = key.cycle;
        }
        return display(destination, key, now, true);
    }

    void ensureReuse(const Settings& settings) {
        if (!snapshots[0].proxy.resource) {
            for (auto& snapshot : snapshots) {
                snapshot.proxy = texture(inference, DXGI_FORMAT_R8G8B8A8_UNORM);
                snapshot.result = texture(inference, DXGI_FORMAT_R8G8B8A8_UNORM);
                snapshot.reference = texture(sourceExtent, DXGI_FORMAT_R16G16B16A16_FLOAT);
            }
        }
        if (!lightweight) {
            lightweight = std::make_unique<Impl>(mode, waitBudgetMs,
                realtime ? BackendScheduling::CompletedFrames : BackendScheduling::Immediate);
            lightweight->reuseOnly = true;
            lightweight->initialize(device11.Get(), sourceExtent, settings,
                device.Get(), context11.Get(), pipelines);
            diag.flow = lightweight->diag.flow;
        }
    }

    void prepare(ID3D11Device* obs, Extent source, const Settings& settings,
                 std::shared_ptr<NgxSession> session, ID3D12Device* sharedDevice, ID3D11DeviceContext4* context,
                 const std::function<bool()>& cancelled) {
        ngx = std::move(session);
        initialize(obs, source, settings, sharedDevice, context);
        if (cancelled()) return;
        if (settings.processingMode) ensureReuse(settings);
        if (cancelled()) return;
        if (!ngx) { preparedPasses = settings.passes; return; }
        auto* command = begin(0);
        for (int i = 0; i < settings.passes; ++i) {
            ensurePassTexture(i);
            const auto start = Clock::now();
            {
                std::scoped_lock lock(ngx->execution);
                if (cancelled()) break;
                auto& pass = passes[i];
                ngx->create(command, inference, &pass.parameters, &pass.handle, settings.modelPreset);
                pass.reset = true;
            }
            diag.featureCreateMs += milliseconds(start);
            preparedPasses = i + 1;
        }
        if (!preparedPasses) return;
        submit(0);
        wait(3000);
    }

    int publishSnapshot(ID3D12GraphicsCommandList* command, const Settings& settings, FrameKey key,
                        std::uint64_t now, const Snapshot* activeRead) {
        int selected = -1;
        for (int i = 0; i < static_cast<int>(snapshots.size()); ++i) {
            auto& snapshot = snapshots[i];
            if (!snapshot.proxy.resource || &snapshot == activeRead ||
                (lightweight && snapshot.readFence > lightweight->completed->GetCompletedValue()))
                continue;
            if (selected < 0 || snapshot.serial < snapshots[selected].serial) selected = i;
        }
        if (selected < 0) throw std::runtime_error("No retired residual snapshot is available");
        auto& snapshot = snapshots[selected];
        snapshot.valid = false;
        copy(command, snapshot.proxy, proxy);
        copy(command, snapshot.result, passes[settings.passes - 1].output);
        copy(command, snapshot.reference, input);
        BarrierBatch batch;
        batch.transition(snapshot.proxy, D3D12_RESOURCE_STATE_COMMON);
        batch.transition(snapshot.result, D3D12_RESOURCE_STATE_COMMON);
        batch.transition(snapshot.reference, D3D12_RESOURCE_STATE_COMMON);
        batch.transition(input, D3D12_RESOURCE_STATE_COMMON);
        batch.flush(command);
        snapshot.key = key;
        snapshot.settings = settings;
        snapshot.time = now;
        snapshot.serial = submittedSerial;
        snapshot.epoch = submittedEpoch;
        snapshotWrite = selected;
        return selected;
    }

    Snapshot* usableSnapshot(const Settings& settings, FrameKey key) {
        Snapshot* selected = nullptr;
        for (auto& snapshot : snapshots) {
            if (!snapshot.valid || snapshot.fence > completed->GetCompletedValue() || snapshot.epoch != clock.epoch ||
                snapshot.key.generation != key.generation || snapshot.key.inputRevision != key.inputRevision ||
                snapshot.settings.passes != settings.passes || snapshot.settings.modelPreset != settings.modelPreset ||
                settings.firstDirty(snapshot.settings) < settings.passes || clock.serial < snapshot.serial) continue;
            if (!selected || snapshot.serial > selected->serial) selected = &snapshot;
        }
        diag.residualAge = selected ? clock.serial - selected->serial : 0;
        return selected && diag.residualAge <= 3 ? selected : nullptr;
    }

    // Alternating-mode NR-snapshot producer (P0 #1 fix):
    // Runs ONLY NGX Evaluate + publishSnapshot using lightweight's already-prepared
    // input, proxy, and 1-frame motion (zero duplicate FlowGpu, Proxy, Delta,
    // Temporal, Compose, or OBS display/Flush).
    Snapshot* processFullSnapshot(const Settings& settings, FrameKey key, std::uint64_t now,
                                  bool reset, bool sameInput, bool motionValid,
                                  ID3D12Fence* handoffFence, std::uint64_t handoffValue,
                                  const Snapshot* activeRead) {
        if (failed) return nullptr;
        diag.waitMs = 0;
        wait(realtime ? 0 : waitBudgetMs);
        harvest();
        const auto start = Clock::now();
        descriptorCursor = 0;
        const bool same = sameInput && hasInput && key == lastKey;
        const bool activeNrChanged = settings.firstDirty(previousSettings) < std::min(settings.passes, previousSettings.passes);
        reset = reset || forceReset || (!same && !temporalPair(previousTime, now, false)) ||
            (hasInput && (key.inputRevision != lastKey.inputRevision || key.generation != lastKey.generation));
        const int first = same && hasNeural && !reset ? settings.firstDirty(previousSettings) : 0;
        std::unique_lock<std::timed_mutex> execution;
        if (ngx && first < settings.passes) {
            execution = std::unique_lock<std::timed_mutex>(ngx->execution, std::defer_lock);
            if (!execution.try_lock_for(std::chrono::milliseconds(1)))
                throw Busy("Shared NGX session submission budget exhausted");
        }
        if (reset) {
            for (auto& p : passes) p.reset = true;
            ++diag.resets;
        }
        if (activeNrChanged)
            for (int i = settings.firstDirty(previousSettings); i < settings.passes; ++i) passes[i].reset = true;
        if (settings.passes > previousSettings.passes)
            for (int i = previousSettings.passes; i < settings.passes; ++i) passes[i].reset = true;

        hr(queue->Wait(handoffFence, handoffValue), "Wait lightweight handoff for NR snapshot");
        input.state = D3D12_RESOURCE_STATE_COMMON;
        proxy.state = D3D12_RESOURCE_STATE_COMMON;
        motion.state = D3D12_RESOURCE_STATE_COMMON;

        bool recordedConstantZeros = false;
        auto* command = begin(0);
        timestamp(command, 0);
        timestamp(command, 1);
        timestamp(command, 2);
        timestamp(command, 3);
        auto params = parameters(settings, now, false, motionValid);
        if (mode == BackendTestMode::ControlledDelta) params.testDelta = (key.cycle & 1) ? .03f : .02f;
        if (!constantZerosInitialized) {
            dispatch(command, Zero, params, inference, {}, {nullptr, nullptr, &zeroMotion, &depth});
            recordedConstantZeros = true;
        }
        timestamp(command, 4);
        for (int i = first; i < settings.passes; ++i) {
            ensurePassTexture(i);
            auto& p = passes[i];
            if (ngx && !p.handle) {
                const auto featureStart = Clock::now();
                ngx->create(command, inference, &p.parameters, &p.handle, settings.modelPreset);
                p.reset = true;
                diag.featureCreateMs += milliseconds(featureStart);
            }
            Texture& previous = i ? passes[i - 1].output : proxy;
            auto& nrMotion = settings.flow && motionValid ? motion : zeroMotion;
            BarrierBatch batch;
            batch.transition(previous, D3D12_RESOURCE_STATE_COMMON);
            batch.transition(p.output, D3D12_RESOURCE_STATE_COMMON);
            batch.transition(nrMotion, D3D12_RESOURCE_STATE_COMMON);
            batch.transition(depth, D3D12_RESOURCE_STATE_COMMON);
            batch.flush(command);
            if (ngx) {
                ngx->evaluate(command, p.parameters, p.handle, previous.resource.Get(), p.output.resource.Get(),
                    nrMotion.resource.Get(), depth.resource.Get(), inference, settings.pass[i],
                    reset || p.reset || (same && i >= first));
                p.output.state = D3D12_RESOURCE_STATE_COMMON;
                p.output.uavDirty = false;
            } else {
                dispatch(command, ModelTest, params, inference, {&previous}, {&p.output});
            }
            ++diag.evaluations;
            p.reset = false;
            preparedPasses = std::max(preparedPasses, i + 1);
        }
        if (execution.owns_lock()) execution.unlock();
        timestamp(command, 5);
        timestamp(command, 6);
        timestamp(command, 7);
        timestamp(command, 8);
        timestamp(command, 9);
        timestamp(command, 10);
        if (first < settings.passes) ++diag.fullUpdates;
        snapshotWrite = -1;
        const int publishedIdx = publishSnapshot(command, settings, key, now, activeRead);
        timestamp(command, 11);
        command->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 12, timingReadback.Get(), 0);
        if (realtime && testDelayMs) {
            if (!testDelayFence) hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&testDelayFence)),
                "Create controlled delay fence");
            if (testDelayWorker.joinable()) testDelayWorker.join();
            const auto value = ++testDelayValue;
            hr(queue->Wait(testDelayFence.Get(), value), "Queue controlled GPU delay");
            testDelayWorker = std::jthread([fence = testDelayFence, value, delay = testDelayMs] {
                Sleep(delay);
                fence->Signal(value);
            });
        }
        submit(0);
        timingsPending = true;
        if (recordedConstantZeros) constantZerosInitialized = true;
        snapshots[publishedIdx].fence = submitted;
        Snapshot* immediateSnapshot = nullptr;
        if (realtime) {
            pending = Pending::Frame;
            slotTime[writeSlot] = now;
            resetPending = false;
        } else {
            snapshots[publishedIdx].valid = true;
            snapshotWrite = -1;
            immediateSnapshot = &snapshots[publishedIdx];
        }
        if (!same) previousTime = now;
        diag.nrMotionValid = settings.flow && motionValid;
        diag.cpuSubmitMs = milliseconds(start);
        diag.hdr = settings.hdr;
        diag.sdrWhiteNits = settings.sdrWhiteNits;
        diag.hdrPeakNits = settings.hdrPeakNits;
        lastKey = key;
        previousSettings = settings;
        hasInput = hasNeural = true;
        forceReset = false;
        return immediateSnapshot;
    }

    struct HandoffTargets {
        Texture* input = nullptr;
        Texture* proxy = nullptr;
        Texture* motion = nullptr;
        ID3D12Fence* parentCompleted = nullptr;
        std::function<Snapshot*(ID3D12Fence*, std::uint64_t, bool, bool, bool, const Snapshot*)> invoke;
    };

    bool composeHistory(ID3D11Texture2D* original, ID3D11Texture2D* destination, const Settings& settings,
                        FrameKey key, std::uint64_t now, std::uint64_t serial, std::uint64_t epoch,
                        Snapshot* snapshot, bool reset, bool allowNewInput,
                        HandoffTargets* handoff = nullptr) {
        if (requiredEpoch != epoch) displayFrozen = false;
        requiredEpoch = epoch;
        if (realtime) poll(now);
        if (pending != Pending::None) return hold(destination, key, now);
        if (!allowNewInput && !handoff && (!hasInput || key != lastKey)) return display(destination, key, now);
        diag.waitMs = 0;
        wait(realtime ? 0 : waitBudgetMs);
        harvest();
        bool same = hasInput && key == lastKey;
        const bool outletChanged = settings.outletKey() != previousSettings.outletKey();
        bool verified = false;
        if (verificationReady) {
            verified = verificationKey == key;
            if (verified && verificationChanged) {
                same = false;
                reset = true;
                lightInvalid = true;
                snapshot = nullptr;
                displayFrozen = false;
            }
            verificationReady = false;
        }
        descriptorCursor = 0;
        if (same && !reset && !forceReset && !verified) {
            context11->CopyResource(sharedInput11.Get(), original);
            hr(context11->Signal(inputFence11.Get(), ++inputValue), "Signal light input verification");
            context11->Flush();
            hr(queue->Wait(inputFence.Get(), inputValue), "Wait light input verification");
            input.state = D3D12_RESOURCE_STATE_COMMON;
            auto* command = begin(0);
            Parameters params;
            params.source = sourceExtent;
            params.inference = inference;
            dispatch(command, ClearChanged, params, {1, 1}, {}, {&changedFlag});
            dispatch(command, CompareInput, params, sourceExtent, {&input, &previousInput}, {&changedFlag});
            transition(command, changedFlag, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = changedReadback.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint = changedFootprint;
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = changedFlag.resource.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            command->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            transition(command, input, D3D12_RESOURCE_STATE_COMMON);
            submit(0);
            if (realtime) {
                pending = Pending::Verify;
                verificationKey = key;
                return display(destination, key, now);
            }
            wait(waitBudgetMs);
            void* data = nullptr;
            D3D12_RANGE range{0, sizeof(unsigned)};
            hr(changedReadback->Map(0, &range, &data), "Read light input-verification flag");
            const bool changed = *static_cast<const unsigned*>(data) != 0;
            D3D12_RANGE none{0, 0};
            changedReadback->Unmap(0, &none);
            ++diag.inputComparisons;
            if (changed) {
                same = false;
                reset = true;
                lightInvalid = true;
                snapshot = nullptr;
            }
            descriptorCursor = 0;
        }
        if (same && !reset && !forceReset && !outletChanged && !handoff) {
            ++diag.cacheHits;
            if (realtime) return display(destination, key, now);
            hr(context11->Wait(outputFence11.Get(), submitted), "Wait cached light output");
            context11->CopyResource(destination, sharedOutput11.Get());
            obsDrainValue = ++inputValue;
            hr(context11->Signal(inputFence11.Get(), obsDrainValue), "Signal cached light copy");
            context11->Flush();
            return true;
        }
        writeSlot = realtime && ready ? 1 - readySlot : 0;
        if (realtime) {
            if (displayFrozen && displayCycle == key.cycle && writeSlot == displaySlot) {
                readySlot = displaySlot;
                writeSlot = 1 - displaySlot;
            }
            if (inputFence->GetCompletedValue() < slotReadFence[writeSlot]) return hold(destination, key, now);
        }
        const auto start = Clock::now();
        reset = reset || forceReset || lastLightEpoch != epoch || (!same && !temporalPair(previousTime, now, false));
        if (reset) nvResetPending = true;
        if (reset || outletChanged) hasHistory = false;
        const bool contiguous = hasInput && lastLightSerial + 1 == serial && lastLightEpoch == epoch;
        const bool cachedMotion = same && lastLightSerial == serial && lastLightEpoch == epoch && diag.flowValid;
        const bool motionValid = !reset && flow && flow->method() && ((contiguous && !same && flow->readyForMotion()) || cachedMotion);
        auto params = parameters(settings, now, hasHistory, motionValid);

        context11->CopyResource(sharedInput11.Get(), original);
        hr(context11->Signal(inputFence11.Get(), ++inputValue), "Signal current light input");
        context11->Flush();
        hr(queue->Wait(inputFence.Get(), inputValue), "Wait current light capture");
        input.state = D3D12_RESOURCE_STATE_COMMON;

        int listIndex = 0;
        auto* command = begin(listIndex);
        timestamp(command, 0);
        recordProxy(command, params);
        if (!motionValid && params.af != 0) dispatch(command, Zero, params, inference, {}, {nullptr, nullptr, &motion, nullptr});
        timestamp(command, 1);
        timestamp(command, 2);
        recordFlow(command, listIndex, params, settings, same, reset, contiguous, motionValid);
        if (!same) {
            if (motionValid) {
                auto spare = std::move(motionChain[2]);
                motionChain[2] = std::move(motionChain[1]);
                motionChain[1] = std::move(motionChain[0]);
                motionChain[0] = std::move(spare);
                copy(command, motionChain[0], motion);
                validLinks = std::min(3u, validLinks + 1);
            } else {
                validLinks = 0;
            }
        }
        timestamp(command, 3);
        timestamp(command, 4);
        timestamp(command, 5);

        // Single-pipeline handoff to parent NR snapshot on due frames (P0 #1 fix).
        if (handoff && handoff->invoke) {
            copy(command, *handoff->input, input);
            copy(command, *handoff->proxy, proxy);
            if (motionValid) copy(command, *handoff->motion, motion);
            BarrierBatch batch;
            batch.transition(*handoff->input, D3D12_RESOURCE_STATE_COMMON);
            batch.transition(*handoff->proxy, D3D12_RESOURCE_STATE_COMMON);
            if (motionValid) batch.transition(*handoff->motion, D3D12_RESOURCE_STATE_COMMON);
            batch.flush(command);
            submit(listIndex);
            const auto handoffValue = submitted;
            Snapshot* fresh = handoff->invoke(completed.Get(), handoffValue, same, reset, motionValid, snapshot);
            if (fresh && handoff->parentCompleted) {
                hr(queue->Wait(handoff->parentCompleted, fresh->fence), "Wait immediate parent NR snapshot");
                snapshot = fresh;
            }
            listIndex = (listIndex + 1) % 3;
            command = begin(listIndex);
        }

        timestamp(command, 6);
        Texture* currentDelta = &reducedDelta;
        if (snapshot) {
            dispatch(command, Delta, params, inference, {&snapshot->proxy, &snapshot->result}, {&reducedDelta, &metrics});
            const auto age = serial >= snapshot->serial ? serial - snapshot->serial : 0;
            if (age) {
                auto reuseParams = params;
                reuseParams.residualAge = static_cast<unsigned>(age);
                reuseParams.residualReuse = settings.residualTransfer && settings.flow && flow && flow->method() ? 2u : 1u;
                reuseParams.recoveryFlags = (reuseParams.residualReuse == 2 && settings.flow != 0 && flow && flow->supportsRecovery()) ? 1u : 0u;
                reuseParams.motion = motionValid && validLinks >= age;
                dispatch(command, Reuse, reuseParams, inference, {&input, &reducedDelta, &snapshot->reference,
                    &motionChain[0], &motionChain[1], &motionChain[2]}, {&reprojected});
                currentDelta = &reprojected;
                if (reuseParams.residualReuse == 2 && !reuseParams.motion) lightNeedsUpdate = true;
            }
            BarrierBatch snapBatch;
            snapBatch.transition(snapshot->proxy, D3D12_RESOURCE_STATE_COMMON);
            snapBatch.transition(snapshot->result, D3D12_RESOURCE_STATE_COMMON);
            snapBatch.transition(snapshot->reference, D3D12_RESOURCE_STATE_COMMON);
            snapBatch.flush(command);
            diag.residualAge = age;
        } else {
            dispatch(command, Delta, params, inference, {&proxy, &proxy}, {&reducedDelta, &metrics});
            diag.residualAge = 0;
        }
        timestamp(command, 7);
        timestamp(command, 8);
        Texture* displayDelta = currentDelta;
        const bool useSdrGuide = params.af != 0 && !settings.hdr;
        if (params.af != 0) {
            ensureTemporalResources(settings.hdr);
            Parameters tp = params;
            if (useSdrGuide) tp.stageMode |= 1u;
            Texture* prevGuideTex = useSdrGuide ? &previousGuide : &previousInput;
            Texture* nextGuideTex = useSdrGuide ? &nextGuide : nullptr;
            dispatch(command, Temporal, tp, sourceExtent,
                {currentDelta, &previousDelta, &input, prevGuideTex, &motion},
                {&stable, nextGuideTex});
            displayDelta = &stable;
        }
        timestamp(command, 9);
        timestamp(command, 10);
        auto& targetOutput = frameOutput(writeSlot);
        // Write Compose directly to shared targetOutput (saves 64 MB VRAM + copy at 4K).
        dispatch(command, Compose, params, sourceExtent, {&input, displayDelta, &metrics}, {&targetOutput});
        transition(command, targetOutput, D3D12_RESOURCE_STATE_COMMON);
        if (!same || !hasHistory) {
            if (params.af != 0) {
                std::swap(stable, previousDelta);
                if (useSdrGuide) std::swap(previousGuide, nextGuide);
            }
            copy(command, previousInput, input);
            hasHistory = true;
            if (!same) ++diag.temporalCommits;
        }
        transition(command, input, D3D12_RESOURCE_STATE_COMMON);
        timestamp(command, 11);
        command->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 12, timingReadback.Get(), 0);
        submit(listIndex);
        timingsPending = true;
        if (snapshot) snapshot->readFence = submitted;
        ++diag.lightweightComposites;
        slotTime[writeSlot] = now;
        slotFrame[writeSlot] = ++outputSerial;
        slotKey[writeSlot] = key;
        slotSettings[writeSlot] = settings;
        slotEpoch[writeSlot] = epoch;
        slotHasResidual[writeSlot] = snapshot != nullptr;
        slotInvalidateDisplay[writeSlot] = (same && outletChanged) ||
            (displayFrozen && displayCycle == key.cycle && outletChanged);
        if (realtime) pending = Pending::Frame;
        else {
            hr(context11->Wait(outputFence11.Get(), submitted), "Wait offline light result");
            context11->CopyResource(destination, sharedOutput11.Get());
            obsDrainValue = ++inputValue;
            hr(context11->Signal(inputFence11.Get(), obsDrainValue), "Signal offline light copy");
            context11->Flush();
        }
        if (!same) {
            ++diag.frames;
            previousTime = now;
        }
        diag.flowValid = motionValid;
        diag.cpuSubmitMs = milliseconds(start);
        diag.hdr = settings.hdr;
        diag.sdrWhiteNits = settings.sdrWhiteNits;
        diag.hdrPeakNits = settings.hdrPeakNits;
        lastKey = key;
        previousSettings = settings;
        hasInput = true;
        forceReset = false;
        lastLightSerial = serial;
        lastLightEpoch = epoch;
        return realtime ? display(destination, key, now) : true;
    }

    bool process(ID3D11Device* obs, ID3D11Texture2D* original, ID3D11Texture2D* destination,
                 const Settings& settings, FrameKey key, std::uint64_t now, bool reset) {
        if (failed) { ++diag.passthrough; return false; }
        ++diag.renderRequests;
        const auto priorEpoch = clock.epoch;
        const bool newCycle = clock.observe(key, now, reset);
        if (!initialized) initialize(obs, key.extent, settings);
        diag.modelPreset = settings.modelPreset;
        diag.processingMode = settings.processingMode;
        diag.updateInterval = settings.updateInterval;
        diag.currentPercent = settings.scaling ? settings.percent : 100;
        diag.hdr = settings.hdr;
        diag.sdrWhiteNits = settings.sdrWhiteNits;
        diag.hdrPeakNits = settings.hdrPeakNits;
        lastUpdateInterval = settings.updateInterval;

        if (!settings.processingMode) {
            if (lastProcessingMode != 0) {
                forceReset = true;
                hasHistory = false;
                ensureDisplayResources();
                if (!flow) {
                    flow = std::make_unique<FlowGpu>();
                    configureFlow(settings);
                }
            }
            lastProcessingMode = 0;
            return processFull(obs, original, destination, settings, key, now, reset);
        }

        ensureReuse(settings);
        if (lastProcessingMode != 1 || priorEpoch != clock.epoch) {
            forceReset = true;
            hasHistory = false;
            lightweight->forceReset = true;
            lightweight->hasHistory = false;
        }
        lastProcessingMode = 1;
        if (lightweight->lightInvalid) {
            ++clock.epoch;
            lightweight->lightInvalid = false;
            forceReset = true;
            hasHistory = false;
            lightweight->forceReset = true;
            lightweight->hasHistory = false;
        }
        if (realtime) poll(now);
        else if (submitted && completed->GetCompletedValue() >= submitted) harvest();

        auto* snapshot = usableSnapshot(settings, key);
        const bool passChanged = hasInput && (settings.passes != previousSettings.passes ||
            settings.firstDirty(previousSettings) < std::min(settings.passes, previousSettings.passes));
        const bool unconsumedCycle = newCycle || !lightweight->hasInput || lightweight->lastKey != key;
        const bool due = forceReset || reset || passChanged || !hasInput ||
            (unconsumedCycle && (!snapshot || lightweight->lightNeedsUpdate ||
                clock.serial - lastFullSerial >= static_cast<unsigned>(settings.updateInterval)));

        HandoffTargets handoff;
        HandoffTargets* handoffPtr = nullptr;
        if (due && pending == Pending::None) {
            handoff.input = &input;
            handoff.proxy = &proxy;
            handoff.motion = &motion;
            handoff.parentCompleted = completed.Get();
            handoff.invoke = [&](ID3D12Fence* fence, std::uint64_t value, bool sameIn, bool resetIn,
                                 bool motionValidIn, const Snapshot* activeRead) -> Snapshot* {
                submittedSerial = clock.serial;
                submittedEpoch = clock.epoch;
                const auto before = diag.fullUpdates;
                Snapshot* produced = nullptr;
                try {
                    produced = processFullSnapshot(settings, key, now,
                        reset || resetIn || priorEpoch != clock.epoch, sameIn, motionValidIn,
                        fence, value, activeRead);
                } catch (const Busy&) {
                    ++diag.busy;
                    resetPending = resetPending || reset;
                }
                if (diag.fullUpdates != before) {
                    lastFullSerial = clock.serial;
                    lightweight->lightNeedsUpdate = false;
                }
                return produced;
            };
            handoffPtr = &handoff;
        } else if (due && pending != Pending::None) {
            ++diag.busy;
            if (newCycle) {
                ++diag.droppedCandidates;
                lastBusyCycle = key.cycle;
            }
        }

        const auto beforeLight = lightweight->diag;
        const bool allowLight = newCycle || reset || priorEpoch != clock.epoch ||
            !lightweight->hasInput || lightweight->lastKey != key ||
            settings.outletKey() != lightweight->previousSettings.outletKey();
        const bool displayed = lightweight->composeHistory(original, destination, settings, key, now,
            clock.serial, clock.epoch, snapshot, reset || priorEpoch != clock.epoch, allowLight, handoffPtr);

        diag.frames += lightweight->diag.frames - beforeLight.frames;
        diag.lightweightComposites += lightweight->diag.lightweightComposites - beforeLight.lightweightComposites;
        diag.temporalCommits += lightweight->diag.temporalCommits - beforeLight.temporalCommits;
        diag.inputComparisons += lightweight->diag.inputComparisons - beforeLight.inputComparisons;
        diag.cacheHits += lightweight->diag.cacheHits - beforeLight.cacheHits;
        diag.displays += lightweight->diag.displays - beforeLight.displays;
        diag.flowDispatches += lightweight->diag.flowDispatches - beforeLight.flowDispatches;
        diag.flow = lightweight->diag.flow;
        diag.flowValid = lightweight->diag.flowValid;
        diag.gpuFlowMs = lightweight->diag.gpuFlowMs;
        diag.residualAge = lightweight->diag.residualAge;
        diag.outputAvailable = displayed;
        diag.outputAgeMs = lightweight->diag.outputAgeMs;
        diag.displayedFrame = lightweight->diag.displayedFrame;
        diag.state = displayed ? (pending == Pending::None ? "processing" : "busy") : "initializing";
        return displayed;
    }

    bool processFull(ID3D11Device* obs, ID3D11Texture2D* original, ID3D11Texture2D* destination,
                     const Settings& settings, FrameKey key, std::uint64_t now, bool reset) {
        if (failed) { ++diag.passthrough; return false; }
        if (!initialized) initialize(obs, key.extent, settings);
        if (realtime) {
            resetPending = resetPending || reset;
            poll(now);
            if (pending != Pending::None) return hold(destination, key, now);
            writeSlot = ready ? 1 - readySlot : 0;
            reset = resetPending;
        }
        diag.waitMs = 0;
        wait(realtime ? 0 : waitBudgetMs);
        harvest();
        const auto start = Clock::now();
        descriptorCursor = 0;
        bool same = hasInput && key == lastKey;
        bool verified = false;
        if (realtime && verificationReady) {
            verified = verificationKey == key;
            if (verified && verificationChanged) {
                same = false;
                reset = true;
                displayFrozen = false;
            }
            verificationReady = false;
        }
        if (same && !reset && !forceReset && !verified) {
            context11->CopyResource(sharedInput11.Get(), original);
            hr(context11->Signal(inputFence11.Get(), ++inputValue), "Signal duplicate-input verification");
            context11->Flush();
            hr(queue->Wait(inputFence.Get(), inputValue), "Wait duplicate-input capture");
            input.state = D3D12_RESOURCE_STATE_COMMON;
            auto* verify = begin(0);
            Parameters p;
            p.source = sourceExtent;
            p.inference = inference;
            dispatch(verify, ClearChanged, p, {1, 1}, {}, {&changedFlag});
            dispatch(verify, CompareInput, p, sourceExtent, {&input, &previousInput}, {&changedFlag});
            transition(verify, changedFlag, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = changedReadback.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint = changedFootprint;
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = changedFlag.resource.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            verify->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            transition(verify, input, D3D12_RESOURCE_STATE_COMMON);
            submit(0);
            if (realtime) {
                pending = Pending::Verify;
                verificationKey = key;
                return display(destination, key, now);
            }
            wait(waitBudgetMs);
            void* data = nullptr;
            D3D12_RANGE range{0, sizeof(unsigned)};
            hr(changedReadback->Map(0, &range, &data), "Read input-verification flag");
            const bool changed = *static_cast<const unsigned*>(data) != 0;
            D3D12_RANGE none{0, 0};
            changedReadback->Unmap(0, &none);
            ++diag.inputComparisons;
            if (changed) { same = false; reset = true; }
            descriptorCursor = 0;
        }
        const bool outletChanged = settings.outletKey() != previousSettings.outletKey();
        const bool activeNrChanged = settings.firstDirty(previousSettings) < std::min(settings.passes, previousSettings.passes);
        if (same && hasNeural && !outletChanged && !activeNrChanged && settings.passes == previousSettings.passes && !reset && !forceReset) {
            if (realtime) { ++diag.cacheHits; return display(destination, key, now); }
            hr(context11->Wait(outputFence11.Get(), submitted), "OBS wait for cached output");
            context11->CopyResource(destination, sharedOutput11.Get());
            ++diag.cacheHits;
            obsDrainValue = ++inputValue;
            hr(context11->Signal(inputFence11.Get(), obsDrainValue), "Signal cached OBS output copy");
            context11->Flush();
            diag.state = "processing";
            diag.cpuSubmitMs = milliseconds(start);
            return true;
        }
        if (realtime) {
            if (displayFrozen && displayCycle == key.cycle && writeSlot == displaySlot) {
                readySlot = displaySlot;
                writeSlot = 1 - displaySlot;
            }
            if (inputFence->GetCompletedValue() < slotReadFence[writeSlot]) return hold(destination, key, now);
        }
        reset = reset || forceReset || (!same && !temporalPair(previousTime, now, false)) ||
            (hasInput && (key.inputRevision != lastKey.inputRevision || key.generation != lastKey.generation));
        const int first = same && hasNeural && !reset ? settings.firstDirty(previousSettings) : 0;
        std::unique_lock<std::timed_mutex> execution;
        if (ngx && first < settings.passes) {
            execution = std::unique_lock<std::timed_mutex>(ngx->execution, std::defer_lock);
            if (!execution.try_lock_for(std::chrono::milliseconds(1)))
                throw Busy("Shared NGX session submission budget exhausted");
        }
        if (reset) nvResetPending = true;
        if (reset || outletChanged || activeNrChanged || settings.passes != previousSettings.passes) hasHistory = false;
        if (reset) {
            for (auto& p : passes) p.reset = true;
            ++diag.resets;
        }
        if (activeNrChanged)
            for (int i = settings.firstDirty(previousSettings); i < settings.passes; ++i) passes[i].reset = true;
        if (settings.passes > previousSettings.passes)
            for (int i = previousSettings.passes; i < settings.passes; ++i) passes[i].reset = true;

        bool recordedConstantZeros = false;
        int listIndex = 0;
        auto* command = begin(listIndex);
        timestamp(command, 0);
        const bool motionValid = !same && hasInput && !reset && temporalPair(previousTime, now, false) &&
                                 flow && flow->method() && flow->readyForMotion();
        auto params = parameters(settings, now, hasHistory, motionValid);
        if (mode == BackendTestMode::ControlledDelta) params.testDelta = (key.cycle & 1) ? .03f : .02f;
        if (!same || !hasNeural || reset) {
            context11->CopyResource(sharedInput11.Get(), original);
            hr(context11->Signal(inputFence11.Get(), ++inputValue), "OBS signal input copy");
            context11->Flush();
            hr(queue->Wait(inputFence.Get(), inputValue), "D3D12 wait for OBS input copy");
            input.state = D3D12_RESOURCE_STATE_COMMON;
            recordProxy(command, params);
            if (!constantZerosInitialized) {
                dispatch(command, Zero, params, inference, {}, {nullptr, nullptr, &zeroMotion, &depth});
                recordedConstantZeros = true;
            }
            if (!motionValid && params.af != 0) dispatch(command, Zero, params, inference, {}, {nullptr, nullptr, &motion, nullptr});
        }
        timestamp(command, 1);
        timestamp(command, 2);
        recordFlow(command, listIndex, params, settings, same, reset, hasInput, motionValid);
        timestamp(command, 3);
        timestamp(command, 4);
        for (int i = first; i < settings.passes; ++i) {
            ensurePassTexture(i);
            auto& p = passes[i];
            if (ngx && !p.handle) {
                const auto featureStart = Clock::now();
                ngx->create(command, inference, &p.parameters, &p.handle, settings.modelPreset);
                p.reset = true;
                diag.featureCreateMs += milliseconds(featureStart);
            }
            Texture& previous = i ? passes[i - 1].output : proxy;
            auto& nrMotion = settings.flow && motionValid ? motion : zeroMotion;
            BarrierBatch batch;
            batch.transition(previous, D3D12_RESOURCE_STATE_COMMON);
            batch.transition(p.output, D3D12_RESOURCE_STATE_COMMON);
            batch.transition(nrMotion, D3D12_RESOURCE_STATE_COMMON);
            batch.transition(depth, D3D12_RESOURCE_STATE_COMMON);
            batch.flush(command);
            if (ngx) {
                ngx->evaluate(command, p.parameters, p.handle, previous.resource.Get(), p.output.resource.Get(),
                    nrMotion.resource.Get(), depth.resource.Get(), inference, settings.pass[i],
                    reset || p.reset || (same && i >= first));
                p.output.state = D3D12_RESOURCE_STATE_COMMON;
                p.output.uavDirty = false;
            } else {
                dispatch(command, ModelTest, params, inference, {&previous}, {&p.output});
            }
            ++diag.evaluations;
            p.reset = false;
            preparedPasses = std::max(preparedPasses, i + 1);
        }
        if (execution.owns_lock()) execution.unlock();
        timestamp(command, 5);
        timestamp(command, 6);
        if (first < settings.passes) ++diag.fullUpdates;
        dispatch(command, Delta, params, inference, {&proxy, &passes[settings.passes - 1].output}, {&reducedDelta, &metrics});
        timestamp(command, 7);
        timestamp(command, 8);
        Texture* displayDelta = &reducedDelta;
        const bool useSdrGuide = params.af != 0 && !settings.hdr;
        if (params.af != 0) {
            ensureTemporalResources(settings.hdr);
            Parameters tp = params;
            if (useSdrGuide) tp.stageMode |= 1u;
            Texture* prevGuideTex = useSdrGuide ? &previousGuide : &previousInput;
            Texture* nextGuideTex = useSdrGuide ? &nextGuide : nullptr;
            dispatch(command, Temporal, tp, sourceExtent,
                {&reducedDelta, &previousDelta, &input, prevGuideTex, &motion},
                {&stable, nextGuideTex});
            displayDelta = &stable;
        }
        timestamp(command, 9);
        timestamp(command, 10);
        auto& targetOutput = frameOutput(realtime ? writeSlot : 0);
        dispatch(command, Compose, params, sourceExtent, {&input, displayDelta, &metrics}, {&targetOutput});
        transition(command, targetOutput, D3D12_RESOURCE_STATE_COMMON);
        // Commit history only for a newly accepted input or a reset revision.
        if (!same || !hasNeural || !hasHistory) {
            if (params.af != 0) {
                std::swap(stable, previousDelta);
                if (useSdrGuide) std::swap(previousGuide, nextGuide);
            }
            copy(command, previousInput, input);
            hasHistory = true;
            if (!same || !hasNeural) ++diag.temporalCommits;
        }
        transition(command, input, D3D12_RESOURCE_STATE_COMMON);
        timestamp(command, 11);
        command->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 12, timingReadback.Get(), 0);
        if (realtime && testDelayMs) {
            if (!testDelayFence) hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&testDelayFence)),
                "Create controlled delay fence");
            if (testDelayWorker.joinable()) testDelayWorker.join();
            const auto value = ++testDelayValue;
            hr(queue->Wait(testDelayFence.Get(), value), "Queue controlled GPU delay");
            testDelayWorker = std::jthread([fence = testDelayFence, value, delay = testDelayMs] {
                Sleep(delay);
                fence->Signal(value);
            });
        }
        submit(listIndex);
        timingsPending = true;
        if (recordedConstantZeros) constantZerosInitialized = true;
        if (realtime) {
            pending = Pending::Frame;
            slotTime[writeSlot] = now;
            slotFrame[writeSlot] = ++outputSerial;
            slotKey[writeSlot] = key;
            slotSettings[writeSlot] = settings;
            slotInvalidateDisplay[writeSlot] = (key == lastKey &&
                (reset || outletChanged || activeNrChanged || settings.passes != previousSettings.passes));
            resetPending = false;
        } else {
            hr(context11->Wait(outputFence11.Get(), submitted), "OBS wait for complete neural frame");
            context11->CopyResource(destination, sharedOutput11.Get());
            obsDrainValue = ++inputValue;
            hr(context11->Signal(inputFence11.Get(), obsDrainValue), "Signal OBS output copy");
            context11->Flush();
        }
        if (!same) {
            ++diag.frames;
            previousTime = now;
        } else {
            ++diag.cacheHits;
        }
        diag.flowValid = motionValid;
        diag.nrMotionValid = settings.flow && motionValid;
        diag.cpuSubmitMs = milliseconds(start);
        diag.state = "processing";
        diag.error.clear();
        lastKey = key;
        previousSettings = settings;
        hasInput = hasNeural = true;
        forceReset = false;
        return realtime ? display(destination, key, now) : true;
    }
};

struct GpuBackend::Preparation {
    struct Key {
        ID3D11Device* host = nullptr;
        Extent source, inference;
        std::string runtime;
        int model = 1, passes = 1, mode = 0, flow = 0, quality = 0, afFamily = 0;
        bool hdr = false;
        ColorTransfer transfer = ColorTransfer::SdrGamma;
        bool operator==(const Key&) const = default;
    };
    struct Request {
        Key key;
        Settings settings;
        ComPtr<ID3D11Device> host;
        ComPtr<ID3D11DeviceContext4> context;
        ComPtr<ID3D12Device> device;
        std::shared_ptr<NgxSession> session;
        BackendTestMode mode = BackendTestMode::Neural;
        BackendScheduling scheduling = BackendScheduling::CompletedFrames;
        unsigned budget = 3, testDelay = 0;
        std::uint64_t serial = 0;
    };
    mutable std::mutex mutex;
    std::optional<Request> latest;
    std::optional<Key> desired;
    std::unique_ptr<Impl> ready;
    std::atomic<std::uint64_t> serial = 0;
    std::uint64_t readySerial = 0;
    bool working = false, claimed = false, closed = false;
    std::atomic<unsigned> retiring = 0;
    std::string error;
    static Key key(ID3D11Device* host, Extent source, const Settings& s) {
        const int flowQuality = s.flow == 1 ? s.amdQuality :
                                s.flow == 2 ? s.nvQuality :
                                (s.flow == 3 || s.flow == 4) ? s.laminarQuality : 0;
        return {host, source, inferenceExtent(source, s), s.runtime, s.modelPreset, s.passes, s.processingMode,
            s.flow, flowQuality, s.flow == 0 && s.af >= 2 ? 1 : 0, s.hdr, s.colorTransfer};
    }
};

namespace {
void pinModule() noexcept {
    HMODULE ignored = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                      reinterpret_cast<LPCWSTR>(&pinModule), &ignored);
}
using Preparation = GpuBackend::Preparation;
using BackendImpl = GpuBackend::Impl;
struct Background {
    struct Retired { std::unique_ptr<BackendImpl> value; std::shared_ptr<Preparation> owner; };
    std::mutex mutex;
    std::condition_variable wake;
    std::vector<std::shared_ptr<Preparation>> owners;
    std::vector<Retired> retired;
    std::vector<std::shared_ptr<NgxSession>> sessions;
    void run() {
        for (;;) {
            std::vector<Retired> garbage;
            std::vector<std::shared_ptr<NgxSession>> oldSessions;
            std::shared_ptr<Preparation> owner;
            std::optional<Preparation::Request> request;
            std::vector<Retired> abandoned;
            {
                std::unique_lock lock(mutex);
                for (auto i = retired.begin(); i != retired.end();) {
                    if (!i->value->inFlight()) { garbage.push_back(std::move(*i)); i = retired.erase(i); }
                    else ++i;
                }
                oldSessions.swap(sessions);
                for (auto i = owners.begin(); i != owners.end();) {
                    auto state = *i;
                    std::scoped_lock stateLock(state->mutex);
                    if (state->ready && (state->closed || !state->desired || state->latest)) {
                        ++state->retiring;
                        abandoned.push_back({std::move(state->ready), state});
                    }
                    if (state->closed && !state->working && !state->claimed && !state->ready && state->retiring.load() == 0) {
                        i = owners.erase(i);
                        continue;
                    }
                    if (!owner && !state->closed && !state->working && !state->claimed && !state->ready &&
                        state->retiring.load() == 0 && state->latest) {
                        owner = state;
                        request = std::move(state->latest);
                        state->latest.reset();
                        state->working = true;
                    }
                    ++i;
                }
                if (!owner && garbage.empty() && abandoned.empty() && oldSessions.empty()) {
                    if (retired.empty()) wake.wait(lock);
                    else wake.wait_for(lock, std::chrono::milliseconds(10));
                    continue;
                }
            }
            for (auto& item : abandoned) { item.value.reset(); --item.owner->retiring; }
            oldSessions.clear();
            for (auto& item : garbage) {
                item.value.reset();
                if (item.owner) --item.owner->retiring;
            }
            if (!owner) continue;
            std::unique_ptr<BackendImpl> candidate;
            std::string error;
            try {
                candidate = std::make_unique<BackendImpl>(request->mode, request->budget, request->scheduling);
                candidate->testDelayMs = request->testDelay;
                candidate->prepare(request->host.Get(), request->key.source, request->settings,
                    request->session, request->device.Get(), request->context.Get(),
                    [owner, serial = request->serial] { return owner->serial.load() != serial; });
            } catch (const std::exception& e) { error = e.what(); }
            bool publish = false;
            {
                std::scoped_lock lock(owner->mutex);
                publish = error.empty() && !owner->closed && owner->serial == request->serial;
                if (publish) {
                    owner->ready = std::move(candidate);
                    owner->readySerial = request->serial;
                    owner->working = false;
                } else if (!owner->closed && owner->serial == request->serial) {
                    owner->error = error;
                }
            }
            if (candidate && candidate->inFlight()) {
                ++owner->retiring;
                std::scoped_lock lock(mutex);
                retired.push_back({std::move(candidate), owner});
            }
            candidate.reset();
            if (!publish) {
                std::scoped_lock lock(owner->mutex);
                owner->working = false;
            }
        }
    }
};
std::atomic<Background*> backgroundInstance = nullptr;
Background& background() {
    static auto* instance = [] {
        pinModule();
        auto* value = new Background;
        backgroundInstance.store(value);
        std::thread([value] { value->run(); }).detach();
        return value;
    }();
    return *instance;
}
void notifyBackground() {
    if (auto* service = backgroundInstance.load()) {
        std::scoped_lock lock(service->mutex);
        service->wake.notify_one();
    }
}
std::shared_ptr<Preparation> preparation() {
    auto state = std::make_shared<Preparation>();
    auto& service = background();
    { std::scoped_lock lock(service.mutex); service.owners.push_back(state); }
    return state;
}
void retire(std::unique_ptr<BackendImpl> value, const std::shared_ptr<Preparation>& owner = {}) {
    if (!value) return;
    if (owner) ++owner->retiring;
    auto& service = background();
    { std::scoped_lock lock(service.mutex); service.retired.push_back({std::move(value), owner}); }
    service.wake.notify_one();
}
void retireSession(std::shared_ptr<NgxSession> value) {
    if (!value) return;
    auto& service = background();
    { std::scoped_lock lock(service.mutex); service.sessions.push_back(std::move(value)); }
    service.wake.notify_one();
}
void cancelPreparation(const std::shared_ptr<Preparation>& state, bool close = false) {
    if (!state) return;
    {
        std::scoped_lock lock(state->mutex);
        if (!state->desired && !state->latest && (!close || state->closed)) return;
        ++state->serial;
        state->desired.reset();
        state->latest.reset();
        state->closed = state->closed || close;
        state->error.clear();
    }
    notifyBackground();
}
bool preparationIdle(const std::shared_ptr<Preparation>& state) {
    if (!state) return true;
    std::scoped_lock lock(state->mutex);
    return !state->working && !state->ready && !state->claimed && !state->latest && state->retiring.load() == 0;
}
void releaseClaim(const std::shared_ptr<Preparation>& state) {
    if (state) { std::scoped_lock lock(state->mutex); state->claimed = false; }
    notifyBackground();
}
void requestPreparation(const std::shared_ptr<Preparation>& state, Preparation::Request request) {
    {
        std::scoped_lock lock(state->mutex);
        if (state->closed || (state->desired && *state->desired == request.key)) return;
        state->desired = request.key;
        request.serial = ++state->serial;
        state->latest = std::move(request);
        state->error.clear();
    }
    notifyBackground();
}
std::unique_ptr<BackendImpl> takePrepared(const std::shared_ptr<Preparation>& state, const Preparation::Key& key) {
    std::scoped_lock lock(state->mutex);
    if (!state->ready || state->readySerial != state->serial || !state->desired || *state->desired != key) return {};
    state->claimed = true;
    return std::move(state->ready);
}
} // namespace

GpuBackend::GpuBackend(BackendTestMode mode, unsigned budget, BackendScheduling scheduling)
    : impl_(std::make_unique<Impl>(mode, std::clamp(budget, 1u, 3000u), scheduling)),
      mode_(mode), waitBudgetMs_(std::clamp(budget, 1u, 3000u)), scheduling_(scheduling) {}

GpuBackend::~GpuBackend() {
    cancelPreparation(preparation_, true);
    retire(std::move(warming_), preparation_);
    releaseClaim(preparation_);
    retire(std::move(recovery_), preparation_);
    retire(std::move(impl_), preparation_);
    retireSession(std::move(sessionAnchor_));
}

void GpuBackend::collectRetired() noexcept {}

bool GpuBackend::process(ID3D11Device* device, ID3D11Texture2D* input, ID3D11Texture2D* output,
                         const Settings& settings, FrameKey key, std::uint64_t time, bool resetRequested) {
    collectRetired();
    if (!impl_->initialized && preparation_ && !preparationIdle(preparation_)) {
        cancelPreparation(preparation_);
        impl_->diag.state = "initializing";
        impl_->diag.outputAvailable = false;
        impl_->diag.adaptiveReason = "finishing previous resource preparation";
        return false;
    }
    Settings effective = settings;
    const bool automatic = settings.scaling && settings.resolutionControl == 0;
    // P0 #2 fix: compare passes against previousSettings (not immutable preparedSettings)
    // and updateInterval against lastUpdateInterval so reducing passes (e.g. 3->1)
    // invalidates adaptive measurements ONCE rather than permanently every frame.
    const bool structuralEdit = impl_->initialized && (
        key.extent != impl_->sourceExtent || device != impl_->device11.Get() ||
        effective.runtime != impl_->preparedSettings.runtime ||
        effective.modelPreset != impl_->preparedSettings.modelPreset ||
        effective.hdr != impl_->preparedSettings.hdr ||
        effective.colorTransfer != impl_->preparedSettings.colorTransfer ||
        flowChanged(effective, impl_->preparedSettings) ||
        effective.passes != impl_->previousSettings.passes ||
        effective.processingMode != impl_->lastProcessingMode ||
        (effective.processingMode == 1 && settings.updateInterval != impl_->lastUpdateInterval));
    if (structuralEdit) {
        impl_->adaptive.invalidateMeasurements("structural change");
        if (recovery_) retire(std::move(recovery_), preparation_);
    }
    if (!automatic && recovery_) retire(std::move(recovery_), preparation_);
    if (automatic) {
        const int minimum = detail::safeMinimumPercent(key.extent);
        impl_->adaptive.percent = std::clamp(impl_->adaptive.percent, minimum, 100);
        impl_->adaptive.proposal = std::clamp(impl_->adaptive.proposal, minimum, 100);
        effective.resolutionControl = 1;
        effective.percent = impl_->adaptive.proposal;
    }
    auto sameResources = [&](const Impl& value, bool candidate = false) {
        if (key.extent != value.sourceExtent || inferenceExtent(key.extent, effective) != value.inference ||
            effective.runtime != value.preparedSettings.runtime || effective.modelPreset != value.preparedSettings.modelPreset ||
            effective.hdr != value.preparedSettings.hdr || effective.colorTransfer != value.preparedSettings.colorTransfer ||
            (value.device11 && device != value.device11.Get())) return false;
        if (!value.realtime) return true;
        return !flowChanged(effective, value.preparedSettings) &&
            (value.failed || effective.passes <= ((candidate || !value.hasNeural) ? value.preparedSettings.passes : value.preparedPasses)) &&
            (value.failed || effective.processingMode == value.preparedSettings.processingMode) &&
            (value.failed || !effective.processingMode || (candidate ? value.preparedSettings.processingMode != 0 : value.lightweight != nullptr));
    };
    const bool rebuild = (impl_->initialized || impl_->failed) && !sameResources(*impl_);
    if (warming_ && (!rebuild || !sameResources(*warming_, true))) {
        retire(std::move(warming_), preparation_);
        releaseClaim(preparation_);
    }
    if (!rebuild && preparation_) cancelPreparation(preparation_);
    std::string preparationReason;
    if (rebuild) {
        const bool asynchronous = impl_->realtime && impl_->initialized && !impl_->failed &&
            device == impl_->device11.Get() && effective.runtime == impl_->preparedSettings.runtime;
        bool canInitialize = true;
        if (asynchronous) {
            if (!warming_ && automatic && recovery_ && !recovery_->failed &&
                sameResources(*recovery_, true) && device == recovery_->device11.Get() &&
                effective.runtime == recovery_->preparedSettings.runtime) {
                cancelPreparation(preparation_);
                warming_ = std::move(recovery_);
                warming_->forceReset = true;
                warming_->hasHistory = false;
                warming_->resetPending = true;
                warming_->ready = false;
                warming_->displayFrozen = false;
                if (warming_->lightweight) {
                    warming_->lightweight->forceReset = true;
                    warming_->lightweight->hasHistory = false;
                    warming_->lightweight->ready = false;
                    warming_->lightweight->displayFrozen = false;
                }
                ++warming_->clock.epoch;
                warmBaseline_ = impl_->diag;
                const auto keptBytes = warming_->diag.allocatedBytes;
                warming_->diag = warmBaseline_;
                warming_->diag.allocatedBytes = keptBytes;
                warming_->adaptive = impl_->adaptive;
                warming_->diag.state = "initializing";
            } else {
                if (!preparation_) preparation_ = preparation();
                Preparation::Request request;
                request.key = Preparation::key(device, key.extent, effective);
                request.settings = effective;
                request.host = device;
                request.context = impl_->context11;
                request.device = impl_->device;
                request.session = impl_->ngx;
                request.mode = mode_;
                request.scheduling = scheduling_;
                request.budget = waitBudgetMs_;
                request.testDelay = impl_->testDelayMs;
                requestPreparation(preparation_, std::move(request));
                if (!warming_) {
                    warming_ = takePrepared(preparation_, Preparation::key(device, key.extent, effective));
                    if (warming_) {
                        warmBaseline_ = impl_->diag;
#define INHERIT_COUNTER(name) warming_->diag.name += warmBaseline_.name
                        INHERIT_COUNTER(frames); INHERIT_COUNTER(evaluations); INHERIT_COUNTER(cacheHits); INHERIT_COUNTER(resets);
                        INHERIT_COUNTER(passthrough); INHERIT_COUNTER(temporalCommits); INHERIT_COUNTER(inputComparisons);
                        INHERIT_COUNTER(flowDispatches); INHERIT_COUNTER(renderRequests); INHERIT_COUNTER(completedFrames);
                        INHERIT_COUNTER(displays); INHERIT_COUNTER(busy); INHERIT_COUNTER(droppedCandidates);
                        INHERIT_COUNTER(fullUpdates); INHERIT_COUNTER(lightweightComposites);
#undef INHERIT_COUNTER
                        warming_->adaptive = impl_->adaptive;
                        if (warming_->diag.firstError.empty()) warming_->diag.firstError = impl_->diag.firstError;
                    }
                }
            }
            if (preparation_) {
                std::scoped_lock stateLock(preparation_->mutex);
                preparationReason = preparation_->error.empty()
                    ? "preparing requested resources; showing current completed output"
                    : "preparation failed; keeping completed output: " + preparation_->error;
            } else {
                preparationReason = "warming standby tier; showing current completed output";
            }
        } else {
            cancelPreparation(preparation_);
            canInitialize = preparationIdle(preparation_);
            if (!warming_ && canInitialize) {
                warming_ = std::make_unique<Impl>(mode_, waitBudgetMs_, scheduling_);
                warmBaseline_ = impl_->diag;
                warming_->diag = warmBaseline_;
                warming_->diag.allocatedBytes = 0;
                warming_->sourceExtent = key.extent;
                warming_->inference = inferenceExtent(key.extent, effective);
                warming_->previousSettings = warming_->preparedSettings = effective;
                warming_->adaptive = impl_->adaptive;
                warming_->testDelayMs = impl_->testDelayMs;
                warming_->diag.state = "initializing";
            }
            preparationReason = canInitialize ? "initializing selected runtime" : "finishing resource preparation";
        }
        bool candidateReady = false;
        if (warming_ && !warming_->failed) {
            try {
                candidateReady = warming_->process(device, input, output, effective, key, time, resetRequested);
                candidateReady = candidateReady && (!warming_->realtime || warming_->ready);
                if (candidateReady && warming_->realtime && effective.processingMode) {
                    const auto& light = warming_->lightweight;
                    candidateReady = light && light->diag.outputAvailable && light->slotHasResidual[light->displaySlot];
                }
            } catch (const Busy&) { ++warming_->diag.busy; }
            catch (const std::exception& e) {
                warming_->failed = true;
                warming_->diag.error = e.what();
                if (warming_->diag.firstError.empty()) warming_->diag.firstError = e.what();
                writeDiagnosticLog(std::string("Replacement backend: ") + e.what());
            }
        }
        const bool frozen = impl_->realtime && ((impl_->lightweight && impl_->lightweight->displayFrozen &&
            impl_->lightweight->displayCycle == key.cycle) || (impl_->displayFrozen && impl_->displayCycle == key.cycle));
        if (candidateReady && !frozen) {
#define MERGE_COUNTER(name) warming_->diag.name += impl_->diag.name - warmBaseline_.name
            MERGE_COUNTER(frames); MERGE_COUNTER(evaluations); MERGE_COUNTER(cacheHits); MERGE_COUNTER(resets);
            MERGE_COUNTER(passthrough); MERGE_COUNTER(temporalCommits); MERGE_COUNTER(inputComparisons);
            MERGE_COUNTER(flowDispatches); MERGE_COUNTER(renderRequests); MERGE_COUNTER(completedFrames);
            MERGE_COUNTER(displays); MERGE_COUNTER(busy); MERGE_COUNTER(droppedCandidates);
            MERGE_COUNTER(fullUpdates); MERGE_COUNTER(lightweightComposites);
#undef MERGE_COUNTER
            if (automatic) warming_->adaptive.switched(effective.percent);
            else warming_->adaptive.reason = "manual resolution";
            const bool keepRecovery = automatic && impl_->initialized && !impl_->failed &&
                key.extent == impl_->sourceExtent &&
                effective.runtime == impl_->preparedSettings.runtime &&
                effective.modelPreset == impl_->preparedSettings.modelPreset &&
                effective.hdr == impl_->preparedSettings.hdr &&
                effective.colorTransfer == impl_->preparedSettings.colorTransfer &&
                !flowChanged(effective, impl_->preparedSettings) &&
                effective.passes == impl_->previousSettings.passes &&
                effective.processingMode == impl_->lastProcessingMode;
            if (keepRecovery) {
                if (recovery_) retire(std::move(recovery_), preparation_);
                recovery_ = std::move(impl_);
            } else {
                retire(std::move(impl_), preparation_);
            }
            impl_ = std::move(warming_);
            releaseClaim(preparation_);
            if (impl_->ngx && SUCCEEDED(impl_->ngx->device->GetDeviceRemovedReason())) {
                if (sessionAnchor_ != impl_->ngx) retireSession(std::move(sessionAnchor_));
                sessionAnchor_ = impl_->ngx;
            }
            impl_->diag.adaptiveReason = "requested resources active; " + impl_->adaptive.reason;
            return true;
        }
        if (warming_ && warming_->failed && effective.runtime != impl_->previousSettings.runtime) {
            impl_->diag.error = warming_->diag.error;
            if (impl_->diag.firstError.empty()) impl_->diag.firstError = warming_->diag.error;
            impl_->diag.state = "passthrough";
            ++impl_->diag.passthrough;
            return false;
        }
        if (warming_ && !warming_->failed) {
            preparationReason = candidateReady
                ? "requested result ready; waiting for next video cycle; showing current completed output"
                : "resources prepared; waiting for first requested result; showing current completed output";
        }
        if (key.extent != impl_->sourceExtent || device != impl_->device11.Get()) {
            impl_->diag.outputAvailable = false;
            impl_->diag.state = "initializing";
            impl_->diag.adaptiveReason = preparationReason;
            return false;
        }
        effective.percent = impl_->diag.currentPercent;
        effective.resolutionControl = 1;
        effective.scaling = effective.percent != 100 || settings.scaling;
        effective.runtime = impl_->previousSettings.runtime;
        effective.modelPreset = impl_->previousSettings.modelPreset;
        effective.hdr = impl_->preparedSettings.hdr;
        effective.colorTransfer = impl_->preparedSettings.colorTransfer;
        effective.flow = impl_->preparedSettings.flow;
        effective.amdQuality = impl_->preparedSettings.amdQuality;
        effective.nvQuality = impl_->preparedSettings.nvQuality;
        effective.laminarQuality = impl_->preparedSettings.laminarQuality;
        if (effective.flow == 0 && (effective.af >= 2) != (impl_->preparedSettings.af >= 2))
            effective.af = impl_->previousSettings.af;
        if (impl_->realtime) {
            effective.passes = impl_->previousSettings.passes;
            effective.processingMode = impl_->lastProcessingMode;
        }
        if (warming_ && warming_->failed)
            preparationReason = "candidate failed; keeping completed output: " + warming_->diag.error;
        impl_->adaptive.reason = preparationReason;
    }

    std::scoped_lock lock(impl_->mutex);
    try {
        if (impl_->initialized && flowChanged(effective, impl_->preparedSettings)) {
            if (effective.processingMode == 1 && impl_->lightweight) {
                impl_->lightweight->wait(impl_->realtime ? 0 : waitBudgetMs_);
                impl_->lightweight->configureFlow(effective);
                impl_->lightweight->forceReset = true;
                impl_->preparedSettings.flow = effective.flow;
                impl_->preparedSettings.amdQuality = effective.amdQuality;
                impl_->preparedSettings.nvQuality = effective.nvQuality;
                impl_->preparedSettings.laminarQuality = effective.laminarQuality;
                impl_->preparedSettings.af = effective.af;
                impl_->diag.flow = impl_->lightweight->diag.flow;
            } else {
                impl_->wait(impl_->realtime ? 0 : waitBudgetMs_);
                impl_->configureFlow(effective);
            }
            resetRequested = true;
        }
        const bool accepted = impl_->process(device, input, output, effective, key, time, resetRequested);
        if (impl_->ngx && SUCCEEDED(impl_->ngx->device->GetDeviceRemovedReason())) {
            if (sessionAnchor_ != impl_->ngx) retireSession(std::move(sessionAnchor_));
            sessionAnchor_ = impl_->ngx;
        }
        if (!rebuild && !warming_) {
            // P0 #3 fix: include optical flow + Dense/DenseFloat (gpuFlowMs) in
            // scalableFullMs, and pass alternating scalable light timings + jitter.
            double jitterRatio = 1.0;
            if (impl_->lastObserveTime && time > impl_->lastObserveTime && !resetRequested) {
                const double targetNs = 1e9 / std::clamp(static_cast<double>(settings.targetFps), 1.0, 240.0);
                const double deltaNs = static_cast<double>(time - impl_->lastObserveTime);
                if (deltaNs > 0.0 && deltaNs < targetNs * 8.0) jitterRatio = deltaNs / targetNs;
            }
            impl_->lastObserveTime = time;

            const double lightMs = (effective.processingMode == 1 && impl_->lightweight)
                ? impl_->lightweight->diag.gpuTotalMs : 0.0;
            const double scalableLightMs = (effective.processingMode == 1 && impl_->lightweight)
                ? (impl_->lightweight->diag.gpuPrepareMs + impl_->lightweight->diag.gpuFlowMs + impl_->lightweight->diag.gpuPostMs)
                : -1.0;
            // In alternating mode parent mirrors lightweight's gpuFlowMs for Diagnostics;
            // exclude it from parentScalable so flow GPU time is counted exactly once.
            const double parentScalable = effective.processingMode == 1
                ? (impl_->diag.gpuPrepareMs + impl_->diag.gpuNrMs + impl_->diag.gpuPostMs)
                : (impl_->diag.gpuPrepareMs + impl_->diag.gpuFlowMs + impl_->diag.gpuNrMs + impl_->diag.gpuPostMs);
            const double fullMs = effective.processingMode == 1 ? (impl_->diag.gpuTotalMs + lightMs) : impl_->diag.gpuTotalMs;
            const double scalableFullMs = std::min(fullMs, effective.processingMode == 1
                ? (parentScalable + std::max(0.0, scalableLightMs)) : parentScalable);
            const double fixedFullMs = std::max(0.0, fullMs - scalableFullMs);
            impl_->adaptive.observe(key.cycle, key.extent, settings, impl_->diag.completedFrames,
                fullMs, lightMs, impl_->diag.droppedCandidates, impl_->diag.outputAgeMs,
                scalableFullMs, fixedFullMs, scalableLightMs, -1.0, jitterRatio);
        }
        impl_->diag.adaptiveReason = rebuild ? preparationReason : "requested resources active; " + impl_->adaptive.reason;
        impl_->diag.modelPreset = settings.modelPreset;
        return accepted;
    } catch (const Busy&) {
        if (impl_->realtime) {
            impl_->resetPending = impl_->resetPending || resetRequested;
            impl_->diag.error.clear();
            return impl_->hold(output, key, time);
        }
        impl_->diag.state = "busy";
        impl_->diag.error = "GPU submission is still pending";
        ++impl_->diag.busy;
        ++impl_->diag.passthrough;
        return false;
    } catch (const std::exception& e) {
        impl_->diag.error = e.what();
        if (impl_->device) {
            const HRESULT removed = impl_->device->GetDeviceRemovedReason();
            if (FAILED(removed)) {
                std::ostringstream reason;
                reason << "; deviceRemovedReason=0x" << std::hex << static_cast<unsigned>(removed);
                impl_->diag.error += reason.str();
                ComPtr<ID3D12DeviceRemovedExtendedData1> dred;
                if (SUCCEEDED(impl_->device.As(&dred))) {
                    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 breadcrumbs{};
                    if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput1(&breadcrumbs))) {
                        for (auto* node = breadcrumbs.pHeadAutoBreadcrumbNode; node; node = node->pNext) {
                            if (node->pLastBreadcrumbValue && *node->pLastBreadcrumbValue < node->BreadcrumbCount) {
                                const auto last = *node->pLastBreadcrumbValue;
                                impl_->diag.error += "; DRED=" + std::to_string(last) + "/" + std::to_string(node->BreadcrumbCount);
                                if (node->pCommandListDebugNameA) impl_->diag.error += " list=" + std::string(node->pCommandListDebugNameA);
                                if (last < node->BreadcrumbCount) impl_->diag.error += " op=" + std::to_string(node->pCommandHistory[last]);
                            }
                        }
                    }
                    D3D12_DRED_PAGE_FAULT_OUTPUT1 fault{};
                    if (SUCCEEDED(dred->GetPageFaultAllocationOutput1(&fault)) && fault.PageFaultVA)
                        impl_->diag.error += "; DRED pageFaultVA=" + std::to_string(fault.PageFaultVA);
                }
            }
            ComPtr<ID3D12InfoQueue> messages;
            if (SUCCEEDED(impl_->device.As(&messages))) {
                const auto total = messages->GetNumStoredMessagesAllowedByRetrievalFilter();
                for (UINT64 i = total > 10 ? total - 10 : 0; i < total; ++i) {
                    SIZE_T size = 0;
                    messages->GetMessage(i, nullptr, &size);
                    std::vector<unsigned char> bytes(size);
                    auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
                    if (SUCCEEDED(messages->GetMessage(i, message, &size)) && message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR)
                        impl_->diag.error += "; D3D12=" + std::string(message->pDescription);
                }
            }
        }
        if (impl_->diag.firstError.empty()) impl_->diag.firstError = e.what();
        impl_->diag.state = "passthrough";
        ++impl_->diag.passthrough;
        impl_->failed = true;
        impl_->hasHistory = false;
        impl_->forceReset = true;
        impl_->hasNeural = false;
        impl_->ready = false;
        writeDiagnosticLog(impl_->diag.error);
        return false;
    }
}

void GpuBackend::reset() noexcept {
    std::scoped_lock lock(impl_->mutex);
    impl_->forceReset = true;
    impl_->hasHistory = false;
    ++impl_->clock.epoch;
    if (impl_->lightweight) {
        impl_->lightweight->forceReset = true;
        impl_->lightweight->hasHistory = false;
    }
    if (warming_) {
        warming_->forceReset = true;
        warming_->hasHistory = false;
        ++warming_->clock.epoch;
    }
}

void GpuBackend::setTestDelay(unsigned delay) {
    if (mode_ != BackendTestMode::ControlledDelta || scheduling_ != BackendScheduling::CompletedFrames)
        throw std::runtime_error("Controlled delay requires the realtime test backend");
    std::scoped_lock lock(impl_->mutex);
    impl_->testDelayMs = std::min(delay, 200u);
}

void GpuBackend::retry() noexcept {
    try {
        if (!preparation_) preparation_ = preparation();
        cancelPreparation(preparation_);
        if (preparation_ && preparation_->retiring.load() >= 2) {
            impl_->diag.error = "GPU retirement limit reached; wait for completion or restart OBS";
            return;
        }
        retire(std::move(warming_), preparation_);
        releaseClaim(preparation_);
        retire(std::move(recovery_), preparation_);
        const auto previous = impl_->diag;
        retire(std::move(impl_), preparation_);
        impl_ = std::make_unique<Impl>(mode_, waitBudgetMs_, scheduling_);
        impl_->diag = previous;
        impl_->diag.error.clear();
        impl_->diag.allocatedBytes = 0;
        impl_->diag.state = "initializing";
        impl_->diag.source = {};
        impl_->diag.inference = {};
    } catch (...) {}
}

Diagnostics GpuBackend::diagnostics() const {
    std::scoped_lock lock(impl_->mutex);
    auto result = impl_->diag;
    result.preparingResources = bool(warming_) || !preparationIdle(preparation_);
    if (impl_->lightweight) result.allocatedBytes += impl_->lightweight->diag.allocatedBytes;
    if (warming_) {
        result.allocatedBytes += warming_->diag.allocatedBytes;
        if (warming_->lightweight) result.allocatedBytes += warming_->lightweight->diag.allocatedBytes;
    }
    return result;
}

FastStatus GpuBackend::fastStatus() const noexcept {
    std::scoped_lock lock(impl_->mutex);
    const auto& d = impl_->diag;
    FastStatus s;
    s.state = staticStateLiteral(d.state);
    s.hasError = !d.error.empty();
    s.outputAvailable = d.outputAvailable;
    s.preparingResources = bool(warming_) || !preparationIdle(preparation_);
    s.hdr = d.hdr;
    s.externalRuntime = d.externalRuntime;
    s.flowValid = d.flowValid;
    s.modelPreset = d.modelPreset;
    s.processingMode = d.processingMode;
    s.updateInterval = d.updateInterval;
    s.currentPercent = d.currentPercent;
    s.source = d.source;
    s.inference = d.inference;
    s.completedFrames = d.completedFrames;
    s.busy = d.busy;
    s.fullUpdates = d.fullUpdates;
    s.lightweightComposites = d.lightweightComposites;
    s.residualAge = d.residualAge;
    s.gpuFlowMs = d.gpuFlowMs;
    s.gpuNrMs = d.gpuNrMs;
    s.gpuTotalMs = d.gpuTotalMs;
    s.outputAgeMs = d.outputAgeMs;
    return s;
}

std::vector<std::array<float, 2>> GpuBackend::inspectMotion() {
    std::scoped_lock lock(impl_->mutex);
    if (!impl_->initialized) throw std::runtime_error("Motion probe needs an initialized GPU backend");
    auto* target = (impl_->lastProcessingMode == 1 && impl_->lightweight && impl_->lightweight->initialized)
        ? impl_->lightweight.get() : impl_.get();
    target->wait(3000);
    target->harvest();
    auto desc = target->motion.resource->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes = 0;
    target->device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = bytes;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;
    hr(target->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&readback)), "Allocate offline motion probe");
    auto* command = target->begin(0);
    transition(command, target->motion, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = readback.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = target->motion.resource.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    command->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    target->submit(0);
    target->wait(3000);
    void* mapped = nullptr;
    D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};
    hr(readback->Map(0, &range, &mapped), "Map offline motion probe");
    std::vector<std::array<float, 2>> result(static_cast<size_t>(target->inference.width) * target->inference.height);
    for (unsigned y = 0; y < target->inference.height; ++y) {
        std::memcpy(result.data() + static_cast<size_t>(y) * target->inference.width,
            static_cast<const unsigned char*>(mapped) + footprint.Offset + y * footprint.Footprint.RowPitch,
            target->inference.width * sizeof(std::array<float, 2>));
    }
    D3D12_RANGE none{0, 0};
    readback->Unmap(0, &none);
    return result;
}
} // namespace neural

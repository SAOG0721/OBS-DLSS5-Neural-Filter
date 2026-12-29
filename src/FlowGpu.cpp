// SPDX-License-Identifier: GPL-3.0-only
// FidelityFX setup adapted from Jay's MIT Resolve AmdFlow integration.
// Project Laminar v0.5.0 (MPL-2.0) runs on a dedicated private D3D11.4 device.
#include "FlowGpu.h"
#include <laminar/laminar_engine.h>
#include <Windows.h>
#include <dxgi1_6.h>
#include <ffx_dx12.h>
#include <ffx_opticalflow.h>
#include <nvOpticalFlowD3D11.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

namespace neural {
using Microsoft::WRL::ComPtr;
namespace {
bool nvofTraceEnabled() noexcept {
    static const bool enabled = GetEnvironmentVariableW(L"NEURAL_NVOF_TRACE", nullptr, 0) != 0;
    return enabled;
}
void trace(const char* phase) {
    if (nvofTraceEnabled()) {
        std::fprintf(stderr, "NVOF phase: %s\n", phase);
        std::fflush(stderr);
    }
}
void hr(HRESULT result, const char* label) {
    if (FAILED(result)) throw std::runtime_error(std::string(label) + " HRESULT=" + std::to_string(static_cast<unsigned>(result)));
}
void ffx(FfxErrorCode result, const char* label) {
    if (result != FFX_OK) throw std::runtime_error(std::string(label) + " FFX=" + std::to_string(result));
}
void nv(NV_OF_STATUS result, const char* label) {
    if (result != NV_OF_SUCCESS) throw std::runtime_error(std::string(label) + " NVOF=" + std::to_string(result));
}
ComPtr<ID3D12Resource> texture(ID3D12Device* device, Extent e, DXGI_FORMAT format) {
    D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{}; desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = e.width; desc.Height = e.height; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
    desc.SampleDesc.Count = 1; desc.Format = format; desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> result;
    hr(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(&result)), "Allocate motion texture");
    return result;
}
ComPtr<IDXGIAdapter1> adapterByLuid(ID3D12Device* device, ID3D11Device* obsDevice) {
    if (device) {
        const LUID luid = device->GetAdapterLuid();
        ComPtr<IDXGIFactory4> factory4;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory4)))) {
            ComPtr<IDXGIAdapter1> adapter;
            if (SUCCEEDED(factory4->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)))) return adapter;
        }
    }
    if (obsDevice) {
        ComPtr<IDXGIDevice> dxgi;
        hr(obsDevice->QueryInterface(IID_PPV_ARGS(&dxgi)), "Read optical-flow DXGI device");
        ComPtr<IDXGIAdapter> adapter;
        hr(dxgi->GetAdapter(&adapter), "Read optical-flow rendering adapter");
        ComPtr<IDXGIAdapter1> adapter1;
        hr(adapter.As(&adapter1), "Query optical-flow adapter");
        return adapter1;
    }
    throw std::runtime_error("Optical flow adapter lookup failed");
}
DXGI_FORMAT resolveTypedSrvFormat(DXGI_FORMAT format) noexcept {
    switch (format) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        default: return format;
    }
}
laminar::ColorTransfer mapLaminarTransfer(ColorTransfer transfer) noexcept {
    switch (transfer) {
        case ColorTransfer::LinearHdr: return laminar::ColorTransfer::LinearHdr;
        case ColorTransfer::PqHdr10: return laminar::ColorTransfer::PqHdr10;
        case ColorTransfer::SdrGamma:
        default: return laminar::ColorTransfer::SdrGamma;
    }
}
const char* laminarQualityName(int quality) noexcept {
    switch (quality) {
        case 0: return "Fast";
        case 1: return "Balanced";
        default: return "Quality";
    }
}
} // namespace

struct FlowGpu::Impl {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Resource> motion, scd;
    FfxOpticalflowContext context{};
    std::vector<unsigned char> scratch;
    bool amd = false;
    bool hdr = false;
    bool needsReference = true;
    int selected = 0, grid = 8, quality = 0;
    float vectorDivisor = 1.f;
    DXGI_FORMAT colorFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT vectorFmt = DXGI_FORMAT_UNKNOWN;
    Extent color{}, vectors{};

    // Private D3D11.4 context shared by NVOF and Laminar (never OBS's context).
    ComPtr<ID3D11Device5> device11;
    ComPtr<ID3D11DeviceContext4> context11;
    ComPtr<ID3D11Fence> completed11;
    ComPtr<ID3D12Fence> completed;
    std::uint64_t fenceValue = 0;

    // NVOF state
    HMODULE module = nullptr;
    NV_OF_D3D11_API_FUNCTION_LIST api{};
    NvOFHandle handle = nullptr;
    struct NvInputSlot {
        ID3D12Resource* key = nullptr;
        ComPtr<ID3D11Texture2D> shared11;
        NvOFGPUBufferHandle reg = nullptr;
    };
    std::array<NvInputSlot, 4> nvInputs{};
    std::size_t nvNextEvict = 0;
    ComPtr<ID3D11Texture2D> nvOutput11;
    NvOFGPUBufferHandle nvOutputReg = nullptr;
    struct Job {
        ComPtr<ID3D12Fence> ready;
        std::uint64_t readyValue = 0, completedValue = 0;
        NvOFGPUBufferHandle inputReg = nullptr, referenceReg = nullptr;
        bool reset = false;
    };
    mutable std::mutex workerMutex;
    std::condition_variable workerWake;
    std::optional<Job> job;
    std::string workerError;
    HANDLE readyEvent = nullptr;
    std::jthread worker;

    // Laminar state (pure GPU fence sync, zero CPU worker thread)
    std::unique_ptr<laminar::Engine> laminarEngine;
    struct LaminarInputSlot {
        ID3D12Resource* key = nullptr;
        ComPtr<ID3D11Texture2D> tex11;
        ComPtr<ID3D11ShaderResourceView> srv;
    };
    std::array<LaminarInputSlot, 4> laminarInputs{};
    std::size_t laminarNextEvict = 0;
    ID3D12Fence* cachedReadyFence = nullptr;
    ComPtr<ID3D11Fence> cachedReadyFence11;

    ~Impl() {
        if (worker.joinable()) {
            worker.request_stop();
            workerWake.notify_one();
            worker.join();
        }
        if (readyEvent) CloseHandle(readyEvent);
        if (amd) ffxOpticalflowContextDestroy(&context);
        if (laminarEngine) {
            laminarEngine->Shutdown();
            laminarEngine.reset();
        }
        if (handle) {
            trace("destructor NVOF enter");
            for (auto& slot : nvInputs) {
                if (slot.reg) {
                    api.nvOFUnregisterResourceD3D11(slot.reg);
                    slot.reg = nullptr;
                    trace("destructor unregister complete");
                }
            }
            if (nvOutputReg) {
                api.nvOFUnregisterResourceD3D11(nvOutputReg);
                nvOutputReg = nullptr;
                trace("destructor unregister output complete");
            }
            api.nvOFDestroy(handle);
            trace("destructor NVOF complete");
        }
        if (module) FreeLibrary(module);
    }

    NvOFGPUBufferHandle ensureNvInput(ID3D12Resource* resource, ID3D11Texture2D* provided) {
        trace("ensureNvInput enter");
        for (auto& slot : nvInputs) {
            if (slot.key == resource && slot.reg) return slot.reg;
        }
        if (!provided) throw std::runtime_error("NVOF requires a same-adapter shared D3D11 texture");
        NvInputSlot* target = nullptr;
        for (auto& slot : nvInputs) {
            if (!slot.key) { target = &slot; break; }
        }
        if (!target) {
            target = &nvInputs[nvNextEvict % nvInputs.size()];
            ++nvNextEvict;
            if (target->reg) {
                nv(api.nvOFUnregisterResourceD3D11(target->reg), "Unregister NVOF texture");
                target->reg = nullptr;
            }
            target->shared11.Reset();
            target->key = nullptr;
        }
        ComPtr<IDXGIResource1> share;
        hr(provided->QueryInterface(IID_PPV_ARGS(&share)), "Query NVOF input sharing");
        HANDLE token = nullptr;
        hr(share->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &token), "Share NVOF input texture");
        const auto opened = device11->OpenSharedResource1(token, IID_PPV_ARGS(&target->shared11));
        CloseHandle(token);
        hr(opened, "Open NVOF input on private context");
        nv(api.nvOFRegisterResourceD3D11(handle, target->shared11.Get(), &target->reg), "Register NVOF D3D11 texture");
        target->key = resource;
        trace("ensureNvInput complete");
        return target->reg;
    }

    LaminarInputSlot* findLaminarInput(ID3D12Resource* key) noexcept {
        for (auto& slot : laminarInputs) {
            if (slot.key == key && slot.srv) return &slot;
        }
        return nullptr;
    }

    LaminarInputSlot& openLaminarInputHandle(ID3D12Resource* key, HANDLE sharedNtHandle) {
        if (auto* existing = findLaminarInput(key)) return *existing;
        if (!sharedNtHandle) throw std::runtime_error("Laminar requires a valid shared NT handle");
        LaminarInputSlot* target = nullptr;
        for (auto& slot : laminarInputs) {
            if (!slot.key) { target = &slot; break; }
        }
        if (!target) {
            target = &laminarInputs[laminarNextEvict % laminarInputs.size()];
            ++laminarNextEvict;
            target->srv.Reset();
            target->tex11.Reset();
            target->key = nullptr;
        }
        hr(device11->OpenSharedResource1(sharedNtHandle, IID_PPV_ARGS(&target->tex11)),
           "Open Laminar shared input on private D3D11.4 device");
        D3D11_TEXTURE2D_DESC desc{};
        target->tex11->GetDesc(&desc);
        const DXGI_FORMAT typed = resolveTypedSrvFormat(desc.Format);
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        const D3D11_SHADER_RESOURCE_VIEW_DESC* pSrvDesc = nullptr;
        if (typed != desc.Format) {
            srvDesc.Format = typed;
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MipLevels = 1;
            pSrvDesc = &srvDesc;
        }
        hr(device11->CreateShaderResourceView(target->tex11.Get(), pSrvDesc, &target->srv),
           "Create Laminar input SRV");
        target->key = key;
        return *target;
    }

    ID3D11Fence* ensureReadyFence11(ID3D12Fence* readyFence) {
        if (!readyFence) return nullptr;
        if (cachedReadyFence == readyFence && cachedReadyFence11) return cachedReadyFence11.Get();
        cachedReadyFence11.Reset();
        cachedReadyFence = nullptr;
        HANDLE shared = nullptr;
        hr(device->CreateSharedHandle(readyFence, nullptr, GENERIC_ALL, nullptr, &shared),
           "Share Laminar producer fence");
        const auto opened = device11->OpenSharedFence(shared, IID_PPV_ARGS(&cachedReadyFence11));
        CloseHandle(shared);
        hr(opened, "Open Laminar producer fence on private D3D11.4 device");
        cachedReadyFence = readyFence;
        return cachedReadyFence11.Get();
    }

    void createPrivateD3D11(ID3D12Device* d3d12Device, ID3D11Device* obsDevice, const char* label) {
        auto adapter = adapterByLuid(d3d12Device, obsDevice);
        ComPtr<ID3D11Device> privateDevice;
        ComPtr<ID3D11DeviceContext> context;
        const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        hr(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION, &privateDevice, nullptr, &context), label);
        hr(privateDevice.As(&device11), "Optical flow private device lacks ID3D11Device5");
        hr(context.As(&context11), "Optical flow private context lacks ID3D11DeviceContext4");
    }

    void createSharedCompletionFence(ID3D12Device* d3d12Device, const char* label) {
        hr(d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&completed)), label);
        HANDLE shared = nullptr;
        hr(d3d12Device->CreateSharedHandle(completed.Get(), nullptr, GENERIC_ALL, nullptr, &shared),
           "Share optical-flow completion fence");
        const auto result = device11->OpenSharedFence(shared, IID_PPV_ARGS(&completed11));
        CloseHandle(shared);
        hr(result, "Open optical-flow completion fence on private D3D11.4 device");
    }

    void run(std::stop_token stop) {
        while (!stop.stop_requested()) {
            Job next;
            {
                std::unique_lock lock(workerMutex);
                workerWake.wait(lock, [&] { return stop.stop_requested() || job.has_value(); });
                if (stop.stop_requested()) return;
                next = std::move(*job);
                job.reset();
            }
            try {
                // NvOFExecute uses its own driver engine. A queued D3D11 Wait
                // did not order reads of externally-produced shared R8 inputs.
                // Resolve that producer fence on this private worker, keeping
                // the OBS/render submit path nonblocking.
                for (;;) {
                    const auto value = next.ready->GetCompletedValue();
                    if (value == UINT64_MAX) throw std::runtime_error("NVOF producer device was removed");
                    if (value >= next.readyValue) break;
                    if (stop.stop_requested()) return;
                    hr(next.ready->SetEventOnCompletion(next.readyValue, readyEvent), "Arm NVOF input completion");
                    const auto result = WaitForSingleObject(readyEvent, 50);
                    if (result != WAIT_OBJECT_0 && result != WAIT_TIMEOUT) throw std::runtime_error("Wait for NVOF input failed");
                }
                NV_OF_EXECUTE_INPUT_PARAMS in{};
                in.inputFrame = next.inputReg;
                in.referenceFrame = next.referenceReg;
                in.disableTemporalHints = next.reset ? NV_OF_TRUE : NV_OF_FALSE;
                NV_OF_EXECUTE_OUTPUT_PARAMS out{};
                out.outputBuffer = nvOutputReg;
                nv(api.nvOFExecute(handle, &in, &out), "Dispatch NVOF D3D11");
                hr(context11->Signal(completed11.Get(), next.completedValue), "Signal NVOF completion");
                context11->Flush();
            } catch (const std::exception& e) {
                {
                    std::scoped_lock lock(workerMutex);
                    workerError = e.what();
                }
                // Release queued GPU consumers so the backend can surface the
                // failure before publication instead of retaining a dead wait.
                completed->Signal(next.completedValue);
            }
        }
    }
};

FlowGpu::FlowGpu() : impl_(std::make_unique<Impl>()) {}
FlowGpu::~FlowGpu() = default;

void FlowGpu::initialize(ID3D12Device* device, ID3D11Device* obsDevice, Extent inference, const Settings& settings) {
    auto next = std::make_unique<Impl>();
    auto& p = *next;
    p.device = device;
    p.hdr = settings.hdr;
    p.selected = settings.flow ? settings.flow : (settings.af >= 2 ? 1 : 0);
    if (!p.selected) {
        impl_ = std::move(next);
        return;
    }

    switch (static_cast<FlowBackend>(p.selected)) {
        case FlowBackend::AmdOf: {
            p.quality = settings.flow == 0 ? 1 : std::clamp(settings.amdQuality, 0, 1);
            p.color = p.quality ? inference : Extent{std::max(1u, inference.width / 2), std::max(1u, inference.height / 2)};
            p.grid = 8;
            p.vectorDivisor = 1.f;
            p.colorFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
            p.vectorFmt = DXGI_FORMAT_R16G16_SINT;
            p.scratch.resize(ffxGetScratchMemorySizeDX12(FFX_OPTICALFLOW_CONTEXT_COUNT));
            FfxOpticalflowContextDescription d{};
            d.resolution = {p.color.width, p.color.height};
            ffx(ffxGetInterfaceDX12(&d.backendInterface, ffxGetDeviceDX12(device), p.scratch.data(),
                p.scratch.size(), FFX_OPTICALFLOW_CONTEXT_COUNT), "Initialize AMDOF backend");
            ffx(ffxOpticalflowContextCreate(&p.context, &d), "Create AMDOF context");
            p.amd = true;
            FfxOpticalflowSharedResourceDescriptions shared{};
            ffx(ffxOpticalflowGetSharedResourceDescriptions(&p.context, &shared), "Query AMDOF outputs");
            p.vectors = {shared.opticalFlowVector.resourceDescription.width, shared.opticalFlowVector.resourceDescription.height};
            if (shared.opticalFlowVector.resourceDescription.format != FFX_API_SURFACE_FORMAT_R16G16_SINT)
                throw std::runtime_error("AMDOF vector format is unsupported");
            p.motion = texture(device, p.vectors, DXGI_FORMAT_R16G16_SINT);
            const auto& sd = shared.opticalFlowSCD.resourceDescription;
            p.scd = texture(device, {sd.width, sd.height}, DXGI_FORMAT_R32_UINT);
            break;
        }
        case FlowBackend::NvOf: {
            p.quality = std::clamp(settings.nvQuality, 1, 5);
            p.color = inference;
            p.grid = p.quality >= 4 ? 2 : 4;
            p.vectorDivisor = 32.f;
            p.colorFmt = DXGI_FORMAT_R8_UNORM;
            p.vectorFmt = DXGI_FORMAT_R16G16_SINT;
            p.vectors = {(inference.width + p.grid - 1) / p.grid, (inference.height + p.grid - 1) / p.grid};
            p.module = LoadLibraryExW(L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!p.module) throw std::runtime_error("NVOF driver component is unavailable");
            using CreateApi = NV_OF_STATUS(NVOFAPI*)(uint32_t, NV_OF_D3D11_API_FUNCTION_LIST*);
            const auto create = reinterpret_cast<CreateApi>(GetProcAddress(p.module, "NvOFAPICreateInstanceD3D11"));
            if (!create) throw std::runtime_error("NVOF D3D11 API is unavailable");
            nv(create(NV_OF_API_VERSION, &p.api), "Query NVOF API");
            if (!p.api.nvCreateOpticalFlowD3D11 || !p.api.nvOFInit || !p.api.nvOFExecute ||
                !p.api.nvOFRegisterResourceD3D11 || !p.api.nvOFUnregisterResourceD3D11 || !p.api.nvOFDestroy)
                throw std::runtime_error("NVOF required interfaces are missing");
            p.createPrivateD3D11(device, obsDevice, "Create private NVOF D3D11 device");
            nv(p.api.nvCreateOpticalFlowD3D11(p.device11.Get(), p.context11.Get(), &p.handle), "Create NVOF D3D11 instance");
            uint32_t count = 0;
            nv(p.api.nvOFGetSurfaceFormatCountD3D11(p.handle, NV_OF_BUFFER_USAGE_INPUT, NV_OF_MODE_OPTICALFLOW, &count), "Query NVOF formats");
            std::vector<DXGI_FORMAT> formats(count);
            nv(p.api.nvOFGetSurfaceFormatD3D11(p.handle, NV_OF_BUFFER_USAGE_INPUT, NV_OF_MODE_OPTICALFLOW, formats.data()), "Read NVOF formats");
            if (std::find(formats.begin(), formats.end(), DXGI_FORMAT_R8_UNORM) == formats.end())
                throw std::runtime_error("NVOF lacks the required R8 grayscale input format");
            NV_OF_INIT_PARAMS init{};
            init.width = inference.width;
            init.height = inference.height;
            init.outGridSize = static_cast<NV_OF_OUTPUT_VECTOR_GRID_SIZE>(p.grid);
            init.mode = NV_OF_MODE_OPTICALFLOW;
            init.perfLevel = p.quality == 1 ? NV_OF_PERF_LEVEL_FAST :
                             (p.quality == 3 || p.quality == 5 ? NV_OF_PERF_LEVEL_SLOW : NV_OF_PERF_LEVEL_MEDIUM);
            init.inputBufferFormat = NV_OF_BUFFER_FORMAT_GRAYSCALE8;
            trace("nvOFInit enter");
            nv(p.api.nvOFInit(p.handle, &init), "Initialize NVOF");
            trace("nvOFInit complete");
            D3D11_TEXTURE2D_DESC vectorsDesc{};
            vectorsDesc.Width = p.vectors.width;
            vectorsDesc.Height = p.vectors.height;
            vectorsDesc.MipLevels = 1;
            vectorsDesc.ArraySize = 1;
            vectorsDesc.Format = DXGI_FORMAT_R16G16_SINT;
            vectorsDesc.SampleDesc.Count = 1;
            vectorsDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            vectorsDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
            hr(p.device11->CreateTexture2D(&vectorsDesc, nullptr, &p.nvOutput11), "Create NVOF shared vector texture");
            ComPtr<IDXGIResource1> vectorDxgi;
            hr(p.nvOutput11.As(&vectorDxgi), "Query NVOF shared vector resource");
            HANDLE vectorHandle = nullptr;
            hr(vectorDxgi->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &vectorHandle), "Share NVOF vectors");
            const auto vectorResult = device->OpenSharedHandle(vectorHandle, IID_PPV_ARGS(&p.motion));
            CloseHandle(vectorHandle);
            hr(vectorResult, "Open NVOF vectors in D3D12");
            trace("output texture created");
            p.createSharedCompletionFence(device, "Create NVOF fence");
            nv(p.api.nvOFRegisterResourceD3D11(p.handle, p.nvOutput11.Get(), &p.nvOutputReg), "Register NVOF output texture");
            p.readyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!p.readyEvent) throw std::runtime_error("Create NVOF input event failed");
            p.worker = std::jthread([state = next.get()](std::stop_token stop) { state->run(stop); });
            break;
        }
        case FlowBackend::LaminarDisPP:
        case FlowBackend::LaminarCpmLk: {
            if (inference.width < 32 || inference.height < 32)
                throw std::runtime_error("Laminar optical flow requires at least 32x32 resolution");
            p.quality = std::clamp(settings.laminarQuality, 0, 2);
            p.color = inference;
            p.vectors = inference;
            p.grid = 1;
            p.vectorDivisor = 1.f;
            p.colorFmt = settings.hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
            p.vectorFmt = DXGI_FORMAT_R16G16_FLOAT;
            p.createPrivateD3D11(device, obsDevice, "Create private Laminar D3D11.4 device");

            p.laminarEngine = std::make_unique<laminar::Engine>();
            laminar::Config cfg{};
            cfg.width = inference.width;
            cfg.height = inference.height;
            cfg.backend = (static_cast<FlowBackend>(p.selected) == FlowBackend::LaminarCpmLk)
                ? laminar::Backend::CpmLk : laminar::Backend::DisPP;
            cfg.preset = p.quality == 0 ? laminar::Preset::Fast :
                         (p.quality == 1 ? laminar::Preset::Balanced : laminar::Preset::Quality);
            cfg.sharedOutputTextures = true;
            cfg.outputFullResForward = false;
            cfg.enableProfiling = false;
            if (!p.laminarEngine->Initialize(p.device11.Get(), p.context11.Get(), cfg)) {
                throw std::runtime_error("Initialize Laminar optical flow failed: " + p.laminarEngine->GetLastError());
            }
            const auto view = p.laminarEngine->GetOutputView();
            if (!view.flowBackwardTexture)
                throw std::runtime_error("Laminar optical flow did not expose a shared backward flow texture");

            ComPtr<IDXGIResource1> vectorDxgi;
            hr(view.flowBackwardTexture->QueryInterface(IID_PPV_ARGS(&vectorDxgi)),
               "Query Laminar shared flow resource");
            HANDLE vectorHandle = nullptr;
            hr(vectorDxgi->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &vectorHandle),
               "Share Laminar flow texture");
            const auto vectorResult = device->OpenSharedHandle(vectorHandle, IID_PPV_ARGS(&p.motion));
            CloseHandle(vectorHandle);
            hr(vectorResult, "Open Laminar flow texture in D3D12");

            p.createSharedCompletionFence(device, "Create Laminar completion fence");
            break;
        }
        case FlowBackend::None:
        default:
            throw std::runtime_error("Unsupported optical flow backend id=" + std::to_string(p.selected));
    }
    impl_ = std::move(next);
}

void FlowGpu::recordAmd(ID3D12GraphicsCommandList* list, ID3D12Resource* color, bool reset) {
    auto& p = *impl_;
    if (p.selected != static_cast<int>(FlowBackend::AmdOf)) return;
    reset = reset || p.needsReference;
    FfxOpticalflowDispatchDescription d{};
    d.commandList = ffxGetCommandListDX12(list);
    d.reset = reset;
    d.color = ffxGetResourceDX12(color, ffxGetResourceDescriptionDX12(color), L"Neural filter color", FFX_API_RESOURCE_STATE_COMMON);
    d.opticalFlowVector = ffxGetResourceDX12(p.motion.Get(),
        ffxGetResourceDescriptionDX12(p.motion.Get(), FFX_API_RESOURCE_USAGE_UAV), L"Neural filter vectors", FFX_API_RESOURCE_STATE_COMMON);
    d.opticalFlowSCD = ffxGetResourceDX12(p.scd.Get(),
        ffxGetResourceDescriptionDX12(p.scd.Get(), FFX_API_RESOURCE_USAGE_UAV), L"Neural filter scene change", FFX_API_RESOURCE_STATE_COMMON);
    d.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    d.minMaxLuminance = {0, 1};
    ffx(ffxOpticalflowContextDispatch(&p.context, &d), "Dispatch AMDOF");
    if (reset) {
        // The SDK suppresses flow for its first six frame indices. Prime the
        // same reference on the GPU; this does not accept additional OBS frames.
        d.reset = false;
        for (int i = 0; i < 5; ++i) ffx(ffxOpticalflowContextDispatch(&p.context, &d), "Prime AMDOF reference");
    }
    p.needsReference = false;
}

void FlowGpu::prepareNvInputs(ID3D12Resource* current, ID3D12Resource* previous,
                              ID3D11Texture2D* current11, ID3D11Texture2D* previous11) {
    auto& p = *impl_;
    if (p.selected != static_cast<int>(FlowBackend::NvOf)) return;
    p.ensureNvInput(current, current11);
    p.ensureNvInput(previous, previous11);
}

void FlowGpu::submitNv(ID3D12Resource* current, ID3D12Resource* previous,
                       ID3D11Texture2D* current11, ID3D11Texture2D* previous11,
                       ID3D12Fence* ready, std::uint64_t readyValue, bool reset) {
    auto& p = *impl_;
    if (p.selected != static_cast<int>(FlowBackend::NvOf)) return;
    trace("submitNv enter");
    check();
    const auto inputReg = p.ensureNvInput(current, current11);
    const auto referenceReg = p.ensureNvInput(previous, previous11);
    {
        std::scoped_lock lock(p.workerMutex);
        if (p.job) throw std::runtime_error("NVOF submission already queued");
        p.job = Impl::Job{ready, readyValue, ++p.fenceValue, inputReg, referenceReg, reset || p.needsReference};
    }
    p.workerWake.notify_one();
    p.needsReference = false;
    trace("submitNv complete");
}

void FlowGpu::prepareLaminarInput(ID3D12Resource* current, ID3D11Texture2D* current11) {
    auto& p = *impl_;
    if (p.selected != static_cast<int>(FlowBackend::LaminarDisPP) &&
        p.selected != static_cast<int>(FlowBackend::LaminarCpmLk)) return;
    if (p.findLaminarInput(current)) return;
    if (!current11) throw std::runtime_error("Laminar requires a same-adapter shared D3D11 texture or NT handle");
    ComPtr<IDXGIResource1> share;
    hr(current11->QueryInterface(IID_PPV_ARGS(&share)), "Query Laminar input sharing");
    HANDLE token = nullptr;
    hr(share->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &token), "Share Laminar input texture");
    try {
        p.openLaminarInputHandle(current, token);
    } catch (...) {
        CloseHandle(token);
        throw;
    }
    CloseHandle(token);
}

void FlowGpu::prepareLaminarInputHandle(ID3D12Resource* key, void* sharedNtHandle) {
    auto& p = *impl_;
    if (p.selected != static_cast<int>(FlowBackend::LaminarDisPP) &&
        p.selected != static_cast<int>(FlowBackend::LaminarCpmLk)) return;
    p.openLaminarInputHandle(key, static_cast<HANDLE>(sharedNtHandle));
}

void FlowGpu::submitLaminar(ID3D12Resource* current, ID3D11Texture2D* current11,
                            ID3D12Fence* readyFence, std::uint64_t readyValue,
                            ColorTransfer transfer, float sdrWhiteNits, bool reset) {
    auto& p = *impl_;
    if (p.selected != static_cast<int>(FlowBackend::LaminarDisPP) &&
        p.selected != static_cast<int>(FlowBackend::LaminarCpmLk)) return;
    if (!p.laminarEngine || !p.laminarEngine->IsInitialized())
        throw std::runtime_error("Laminar optical flow engine is not initialized");
    auto* slot = p.findLaminarInput(current);
    if (!slot) {
        prepareLaminarInput(current, current11);
        slot = p.findLaminarInput(current);
    }
    if (!slot || !slot->srv) throw std::runtime_error("Laminar input SRV unavailable");

    if (readyFence && readyValue > 0) {
        auto* ready11 = p.ensureReadyFence11(readyFence);
        hr(p.context11->Wait(ready11, readyValue), "Wait Laminar input producer fence");
    }

    laminar::FrameInput input{};
    input.colorSrv = slot->srv.Get();
    input.transfer = mapLaminarTransfer(transfer);
    input.sdrWhiteNits = (std::isfinite(sdrWhiteNits) && sdrWhiteNits > 1.0f) ? sdrWhiteNits : 203.0f;
    input.forceReset = reset || p.needsReference;
    if (!p.laminarEngine->Execute(input)) {
        throw std::runtime_error("Dispatch Laminar optical flow failed: " + p.laminarEngine->GetLastError());
    }
    hr(p.context11->Signal(p.completed11.Get(), ++p.fenceValue), "Signal Laminar completion");
    p.context11->Flush();
    p.needsReference = false;
}

ID3D12Resource* FlowGpu::vectors() const noexcept { return impl_->motion.Get(); }
ID3D12Fence* FlowGpu::fence() const noexcept { return impl_->completed.Get(); }
std::uint64_t FlowGpu::fenceValue() const noexcept { return impl_->fenceValue; }
Extent FlowGpu::vectorExtent() const noexcept { return impl_->vectors; }
Extent FlowGpu::colorExtent() const noexcept { return impl_->color; }
DXGI_FORMAT FlowGpu::colorFormat() const noexcept { return impl_->colorFmt; }
DXGI_FORMAT FlowGpu::vectorFormat() const noexcept { return impl_->vectorFmt; }
int FlowGpu::grid() const noexcept { return impl_->grid; }
float FlowGpu::divisor() const noexcept { return impl_->vectorDivisor; }
int FlowGpu::method() const noexcept { return impl_->selected; }
FlowBackend FlowGpu::backend() const noexcept { return static_cast<FlowBackend>(impl_->selected); }

FlowExecutionKind FlowGpu::executionKind() const noexcept {
    switch (backend()) {
        case FlowBackend::AmdOf: return FlowExecutionKind::InlineD3D12;
        case FlowBackend::NvOf: return FlowExecutionKind::AsyncD3D11TwoFrame;
        case FlowBackend::LaminarDisPP:
        case FlowBackend::LaminarCpmLk: return FlowExecutionKind::AsyncD3D11SingleFrame;
        case FlowBackend::None:
        default: return FlowExecutionKind::None;
    }
}

bool FlowGpu::needsDenseConversion() const noexcept { return impl_->selected != 0; }
bool FlowGpu::isFloatMotion() const noexcept {
    return backend() == FlowBackend::LaminarDisPP || backend() == FlowBackend::LaminarCpmLk;
}
bool FlowGpu::needsSharedInputs() const noexcept {
    return backend() == FlowBackend::NvOf || isFloatMotion();
}
bool FlowGpu::needsPreviousColor() const noexcept { return backend() == FlowBackend::NvOf; }
bool FlowGpu::needsLumaInput() const noexcept { return backend() == FlowBackend::NvOf; }
bool FlowGpu::runsOnResetFrame() const noexcept {
    return backend() == FlowBackend::AmdOf || isFloatMotion();
}
bool FlowGpu::supportsRecovery() const noexcept { return backend() == FlowBackend::NvOf; }
bool FlowGpu::supportsHdrInput() const noexcept { return isFloatMotion(); }
bool FlowGpu::readyForMotion() const noexcept {
    switch (backend()) {
        case FlowBackend::NvOf: return true;
        case FlowBackend::AmdOf:
        case FlowBackend::LaminarDisPP:
        case FlowBackend::LaminarCpmLk: return !impl_->needsReference;
        case FlowBackend::None:
        default: return false;
    }
}

void FlowGpu::check() const {
    std::scoped_lock lock(impl_->workerMutex);
    if (!impl_->workerError.empty()) throw std::runtime_error(impl_->workerError);
}

std::string FlowGpu::description() const {
    const auto& p = *impl_;
    switch (backend()) {
        case FlowBackend::None:
            return "none";
        case FlowBackend::AmdOf:
            return "AMDOF; quality=" + std::to_string(p.quality) + "; grid=" + std::to_string(p.grid) +
                   "; current-to-previous/inference-pixels/y-down; divisor=" + std::to_string(divisor()) +
                   "; api=D3D12; input=RGBA8-sRGB";
        case FlowBackend::NvOf:
            return "NVOF; quality=" + std::to_string(p.quality) + "; grid=" + std::to_string(p.grid) +
                   "; current-to-previous/inference-pixels/y-down; divisor=" + std::to_string(divisor()) +
                   "; api=D3D11; input=R8-grayscale; GPU-shared-fences";
        case FlowBackend::LaminarDisPP:
        case FlowBackend::LaminarCpmLk:
            return std::string(backend() == FlowBackend::LaminarCpmLk ? "Laminar CPM-LK" : "Laminar DIS++") +
                   "; quality=" + std::to_string(p.quality) + " (" + laminarQualityName(p.quality) + ")" +
                   "; grid=1; current-to-previous/inference-pixels/y-down; format=R16G16F; divisor=1.0" +
                   "; api=D3D11.4-private; input=" + (p.hdr ? "RGBA16F-HDR" : "RGBA8-sRGB") +
                   "; GPU-shared-fences";
        default:
            return "unknown";
    }
}
} // namespace neural

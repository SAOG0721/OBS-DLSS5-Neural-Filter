// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "Settings.h"
#include <array>
#include <d3d11_4.h>
#include <d3d12.h>
#include <memory>
#include <string>
#include <vector>

namespace neural {
struct NgxSession;
std::string resolveRuntimePath(const std::string& selection);
void warmShaderBytecode();
struct Diagnostics {
    std::string state = "waiting", error, firstError, identity, flow = "none";
    std::uint64_t frames = 0, evaluations = 0, cacheHits = 0, resets = 0, passthrough = 0;
    double cpuSubmitMs = 0, waitMs = 0, gpuPrepareMs = 0, gpuFlowMs = 0, gpuNrMs = 0, gpuPostMs = 0,
           gpuTemporalMs = 0, gpuTotalMs = 0;
    std::uint64_t allocatedBytes = 0;
    Extent source, inference;
    bool flowValid = false;
    bool nrMotionValid = false;
    bool hdr = false;
    bool externalRuntime = false;
    double sdrWhiteNits = 203.0, hdrPeakNits = 1000.0;
    std::uint64_t temporalCommits = 0;
    std::uint64_t inputComparisons = 0;
    std::uint64_t flowDispatches = 0;
    std::uint64_t renderRequests=0, completedFrames=0, displays=0, busy=0, droppedCandidates=0;
    std::uint64_t submittedFence=0, completedFence=0, displayedFrame=0;
    double outputAgeMs=0, initializationMs=0, shaderCompileMs=0, featureCreateMs=0;
    bool outputAvailable=false,preparingResources=false;
    int modelPreset=1,processingMode=0,updateInterval=2,currentPercent=100;
    std::uint64_t fullUpdates=0,lightweightComposites=0,residualAge=0;
    std::string adaptiveReason;
    std::string report() const;
};
// Zero-allocation per-frame status snapshot for OBS tick/render paths.
struct FastStatus {
    const char* state = "waiting"; // static literal: waiting|initializing|processing|busy|degraded|passthrough
    bool hasError = false;
    bool outputAvailable = false;
    bool preparingResources = false;
    bool hdr = false;
    bool externalRuntime = false;
    bool flowValid = false;
    int modelPreset = 1, processingMode = 0, updateInterval = 2, currentPercent = 100;
    Extent source, inference;
    std::uint64_t completedFrames = 0, busy = 0, fullUpdates = 0, lightweightComposites = 0, residualAge = 0;
    double gpuFlowMs = 0, gpuNrMs = 0, gpuTotalMs = 0, outputAgeMs = 0;
};
enum class BackendTestMode { Neural, Identity, ControlledDelta };
enum class BackendScheduling { Immediate, CompletedFrames };
class GpuBackend {
public:
    struct Impl;
    struct Preparation;
    // OBS uses the default 3 ms. Offline readback probes may use a longer
    // budget so scheduler jitter does not masquerade as a pixel-contract fault.
    explicit GpuBackend(BackendTestMode mode = BackendTestMode::Neural, unsigned waitBudgetMs = 3,
                        BackendScheduling scheduling = BackendScheduling::Immediate);
    ~GpuBackend();
    GpuBackend(const GpuBackend&) = delete;
    GpuBackend& operator=(const GpuBackend&) = delete;
    // All input/output textures are same-device, premultiplied RGBA16F.
    // SDR uses linear [0, 1] (GS_CS_SRGB_16F); Native HDR Scheme B uses linear
    // scRGB (GS_CS_709_SCRGB, 1.0 == 80 nits) with Settings::hdr=true,
    // Settings::colorTransfer=ColorTransfer::LinearHdr, sdrWhiteNits & hdrPeakNits.
    bool process(ID3D11Device* device, ID3D11Texture2D* input, ID3D11Texture2D* output,
                 const Settings& settings, FrameKey key, std::uint64_t timeNs, bool reset);
    void reset() noexcept;
    void retry() noexcept;
    Diagnostics diagnostics() const;
    FastStatus fastStatus() const noexcept;
    // Offline test/probe only. Never called from the OBS render path.
    std::vector<std::array<float,2>> inspectMotion();
    static void collectRetired() noexcept;
    // ControlledDelta test backend only; unavailable to the production filter.
    void setTestDelay(unsigned milliseconds);
private:
    std::unique_ptr<Impl> impl_;
    std::unique_ptr<Impl> warming_;
    std::unique_ptr<Impl> recovery_;
    std::shared_ptr<Preparation> preparation_;
    Diagnostics warmBaseline_;
    // Preserve the last healthy device/runtime across failed selections and
    // size rebuilds. Feature handles and textures remain per backend instance.
    std::shared_ptr<NgxSession> sessionAnchor_;
    BackendTestMode mode_;
    unsigned waitBudgetMs_;
    BackendScheduling scheduling_;
};
} // namespace neural

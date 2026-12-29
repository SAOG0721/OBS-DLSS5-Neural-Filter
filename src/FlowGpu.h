// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "Settings.h"
#include <d3d12.h>
#include <d3d11_4.h>
#include <memory>
#include <string>
namespace neural {
enum class FlowBackend : int {
    None = 0,
    AmdOf = 1,
    NvOf = 2,
    LaminarDisPP = 3,
    LaminarCpmLk = 4,
};

enum class FlowExecutionKind : std::uint8_t {
    None = 0,
    InlineD3D12 = 1,           // AMDOF: records directly on caller's D3D12 command list
    AsyncD3D11TwoFrame = 2,    // NVOF: private D3D11 + worker, takes current & previous R8 frames
    AsyncD3D11SingleFrame = 3, // Laminar: private D3D11.4 GPU-fenced, takes single shared input frame
};

class FlowGpu {
public:
    FlowGpu();
    ~FlowGpu();
    // AMDOF records on the caller's list. NVOF uses a private D3D11 device +
    // background worker for its hardware engine. Laminar runs on a dedicated
    // private D3D11.4 device (matched by adapter LUID) with pure GPU fence
    // Wait/Signal and zero CPU blocking.
    void initialize(ID3D12Device* device, ID3D11Device* obsDevice, Extent inference, const Settings& settings);

    // Inline D3D12 dispatch (AMDOF).
    void recordAmd(ID3D12GraphicsCommandList* list, ID3D12Resource* color, bool reset);

    // Two-frame D3D11 dispatch (NVOF). Ping-ponging current/previous reuses cached registrations.
    void prepareNvInputs(ID3D12Resource* current, ID3D12Resource* previous,
                         ID3D11Texture2D* current11, ID3D11Texture2D* previous11);
    void submitNv(ID3D12Resource* current, ID3D12Resource* previous,
                  ID3D11Texture2D* current11, ID3D11Texture2D* previous11,
                  ID3D12Fence* readyFence, std::uint64_t readyValue, bool reset);

    // Single-frame GPU-fenced private D3D11.4 dispatch (Laminar DIS++ / CPM-LK).
    // Inputs are opened once on the private D3D11.4 device and cached by key.
    void prepareLaminarInput(ID3D12Resource* current, ID3D11Texture2D* current11);
    void prepareLaminarInputHandle(ID3D12Resource* key, void* sharedNtHandle);
    void submitLaminar(ID3D12Resource* current, ID3D11Texture2D* current11,
                       ID3D12Fence* readyFence, std::uint64_t readyValue,
                       ColorTransfer transfer, float sdrWhiteNits, bool reset);

    ID3D12Resource* vectors() const noexcept;
    ID3D12Fence* fence() const noexcept;
    std::uint64_t fenceValue() const noexcept;
    Extent vectorExtent() const noexcept;
    Extent colorExtent() const noexcept;
    DXGI_FORMAT colorFormat() const noexcept;
    DXGI_FORMAT vectorFormat() const noexcept;
    int grid() const noexcept;
    float divisor() const noexcept;
    int method() const noexcept;
    FlowBackend backend() const noexcept;
    FlowExecutionKind executionKind() const noexcept;

    // Capability queries replacing hardcoded backend-id checks.
    bool needsDenseConversion() const noexcept;
    bool isFloatMotion() const noexcept;
    bool needsSharedInputs() const noexcept;
    bool needsPreviousColor() const noexcept;
    bool needsLumaInput() const noexcept;
    bool runsOnResetFrame() const noexcept;
    bool supportsRecovery() const noexcept;
    bool supportsHdrInput() const noexcept;
    bool readyForMotion() const noexcept;

    void check() const;
    std::string description() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}

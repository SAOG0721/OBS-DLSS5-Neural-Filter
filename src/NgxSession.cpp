// SPDX-License-Identifier: MIT
// SEH, private-runtime compatibility, and external AMD DLSSNR runtime adapted
// from Jay's MIT Resolve integration and Magpie Experimental v0.7.2.
#include "NgxSession.h"
#include "vendor/Feature18Parameters.h"
#include <Windows.h>
#include <ShlObj.h>
#include <bcrypt.h>
#include <wintrust.h>
#include <softpub.h>
#include <d3d12sdklayers.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <stdexcept>
#include <vector>
namespace neural {
namespace {
using namespace resolve_dlss5;
using Microsoft::WRL::ComPtr;

constexpr NVSDK_NGX_Feature kFeatureDlssNr = static_cast<NVSDK_NGX_Feature>(18);
constexpr unsigned long long kSignedSnippetApplicationId = 0x0876232Cull;
constexpr char kProjectId[] = "7c134ab9-9677-4af5-a2b2-bca943350861";
constexpr char kEngineVersion[] = "OBS-DLSS5-Neural-Filter";

constexpr UINT kVendorNvidia = 0x10DE;
constexpr UINT kVendorAmd = 0x1002;
constexpr wchar_t kObsExternalDllEnv[] = L"OBS_DLSS5_EXTERNAL_DLL";
constexpr wchar_t kMagpieExternalDllEnv[] = L"MAGPIE_DLSSNR_EXTERNAL_DLL";
constexpr wchar_t kAmdShaderDirEnv[] = L"MAGPIE_DLSSNR_AMD_SHADER_DIR";
constexpr wchar_t kAmdModelDirEnv[] = L"MAGPIE_DLSSNR_AMD_MODEL_DIR";
constexpr wchar_t kAmdCacheDirEnv[] = L"MAGPIE_DLSSNR_AMD_CACHE_DIR";
constexpr wchar_t kAmdRuntimeDirName[] = L"dlssnr-amd";
constexpr wchar_t kAmdCoreDllName[] = L"dlssnr_core.dll";
constexpr char kAmdD3D12HookExportName[] = "NR_OrigD3D12DeviceCreateCL";
constexpr wchar_t kAmdExtractorExeName[] = L"dlssnr_extract_model.exe";
constexpr wchar_t kNvidiaSnippetDllName[] = L"nvngx_dlssnr.dll";
constexpr wchar_t kAmdPrimaryModelFile[] = L"CC_SMALL_FP8.bin";
constexpr wchar_t kAmdSecondaryModelFile[] = L"CC_SILVER_AARDWOLD.bin";
constexpr wchar_t kExtractMutexName[] = L"Local\\ObsDlss5_DlssNrAmdModelExtract";
constexpr DWORD kExtractTimeoutMs = 120000;

using SnippetInitExtFn = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*,
                                                       ID3D12Device*, NVSDK_NGX_Version,
                                                       const NVSDK_NGX_Parameter*);
using AllocateParametersFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using DestroyParametersFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
using CreateFeatureFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
                                                      NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using EvaluateFeatureFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*,
                                                        const NVSDK_NGX_Handle*,
                                                        const NVSDK_NGX_Parameter*,
                                                        PFN_NVSDK_NGX_ProgressCallback);
using ReleaseFeatureFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
using ShutdownFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12Device*);
using GetModuleFileNameWFn = DWORD(WINAPI*)(HMODULE, LPWSTR, DWORD);

std::atomic<HMODULE> g_callerModule = nullptr;
std::atomic<GetModuleFileNameWFn> g_originalGetModuleFileNameW = nullptr;
std::mutex g_logMutex;
std::mutex g_hookMutex;
std::timed_mutex g_runtimeExecutionMutex;
struct CallerHook { HMODULE module=nullptr; std::uint32_t references=0; };
std::map<void**,CallerHook> g_callerHooks;

template <typename T>
void* functionAddress(T function) noexcept {
    void* result = nullptr;
    static_assert(sizeof(function) == sizeof(result));
    std::memcpy(&result, &function, sizeof(result));
    return result;
}

template <typename T>
T getExport(HMODULE module, const char* name) noexcept {
    return reinterpret_cast<T>(GetProcAddress(module, name));
}

bool ngxSucceeded(NVSDK_NGX_Result result) noexcept { return NVSDK_NGX_SUCCEED(result); }

LONG captureNgxException(DWORD code, DWORD* sehCode) noexcept {
    *sehCode = code;
    return EXCEPTION_EXECUTE_HANDLER;
}

NVSDK_NGX_Result callCoreInitSafely(const wchar_t* applicationDataPath, ID3D12Device* device,
                                    const NVSDK_NGX_FeatureCommonInfo* featureInfo,
                                    DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return NVSDK_NGX_D3D12_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM,
                                                   kEngineVersion, applicationDataPath, device,
                                                   featureInfo, NVSDK_NGX_Version_API);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callAllocateParametersSafely(NVSDK_NGX_Parameter** parameters,
                                              DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return NVSDK_NGX_D3D12_AllocateParameters(parameters);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callAllocateParametersFnSafely(AllocateParametersFn function,
                                                NVSDK_NGX_Parameter** parameters,
                                                DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return function(parameters);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callCreateFeatureSafely(CreateFeatureFn function,
                                         ID3D12GraphicsCommandList* commandList,
                                         NVSDK_NGX_Parameter* parameters,
                                         NVSDK_NGX_Handle** feature, DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return function(commandList, kFeatureDlssNr, parameters, feature);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callEvaluateFeatureSafely(EvaluateFeatureFn function,
                                           ID3D12GraphicsCommandList* commandList,
                                           const NVSDK_NGX_Handle* feature,
                                           const NVSDK_NGX_Parameter* parameters,
                                           DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return function(commandList, feature, parameters, nullptr);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callReleaseFeatureSafely(ReleaseFeatureFn function, NVSDK_NGX_Handle* feature,
                                          DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return function(feature);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callDestroyParametersSafely(NVSDK_NGX_Parameter* parameters,
                                             DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return NVSDK_NGX_D3D12_DestroyParameters(parameters);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callDestroyParametersFnSafely(DestroyParametersFn function,
                                               NVSDK_NGX_Parameter* parameters,
                                               DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return function(parameters);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callShutdownSafely(ShutdownFn function, ID3D12Device* device,
                                    DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return function(device);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callSnippetInitSafely(SnippetInitExtFn function,
                                       const wchar_t* applicationDataPath, ID3D12Device* device,
                                       DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return function(kSignedSnippetApplicationId, applicationDataPath, device,
                        NVSDK_NGX_Version_API, nullptr);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result NVSDK_CONV setScalingRatioCallback(NVSDK_NGX_Parameter* parameters) noexcept {
    __try {
        if (!parameters) {
            return NVSDK_NGX_Result_FAIL_InvalidParameter;
        }
        parameters->Set(ngx_parameter::ScalingRatio, 1.0F);
        return NVSDK_NGX_Result_Success;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

bool setCreateParametersSafely(NVSDK_NGX_Parameter* parameters, unsigned int width,
                               unsigned int height, int preset, DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        parameters->Set(ngx_parameter::Width, width);
        parameters->Set(ngx_parameter::Height, height);
        parameters->Set(ngx_parameter::InputWidth, width);
        parameters->Set(ngx_parameter::InputHeight, height);
        parameters->Set(ngx_parameter::OutputWidth, width);
        parameters->Set(ngx_parameter::OutputHeight, height);
        parameters->Set(ngx_parameter::OutputDotWidth, width);
        parameters->Set(ngx_parameter::OutputDotHeight, height);
        parameters->Set(ngx_parameter::Upscaling, 0U);
        parameters->Set(ngx_parameter::Scale, 1.0F);
        parameters->Set(ngx_parameter::ScalingRatio, 1.0F);
        parameters->Set(ngx_parameter::ScalingRatioCallback,
                        functionAddress(&setScalingRatioCallback));
        parameters->Set(ngx_parameter::Preset, preset);
        parameters->Set(NVSDK_NGX_Parameter_Width, width);
        parameters->Set(NVSDK_NGX_Parameter_Height, height);
        parameters->Set(NVSDK_NGX_Parameter_PerfQualityValue,
                        static_cast<int>(NVSDK_NGX_PerfQuality_Value_Balanced));
        parameters->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1U);
        parameters->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1U);
        return true;
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return false;
    }
}

void setFullSubrect(NVSDK_NGX_Parameter* parameters, const char* baseX, const char* baseY,
                    const char* widthName, const char* heightName, unsigned int width,
                    unsigned int height) {
    parameters->Set(baseX, 0U);
    parameters->Set(baseY, 0U);
    parameters->Set(widthName, width);
    parameters->Set(heightName, height);
}

bool setEvaluateParametersSafely(NVSDK_NGX_Parameter* parameters, ID3D12Resource* color,
                                 ID3D12Resource* output, ID3D12Resource* motion,
                                 ID3D12Resource* depth, unsigned int width, unsigned int height,
                                 const Feature18Settings* settings, bool resetHistory,
                                 DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        parameters->Set(ngx_parameter::Color, color);
        parameters->Set(ngx_parameter::Output, output);
        parameters->Set(ngx_parameter::MotionVectors, motion);
        parameters->Set(ngx_parameter::Depth, depth);
        setFullSubrect(parameters, ngx_parameter::ColorSubrectBaseX,
                       ngx_parameter::ColorSubrectBaseY, ngx_parameter::ColorSubrectWidth,
                       ngx_parameter::ColorSubrectHeight, width, height);
        setFullSubrect(parameters, ngx_parameter::OutputSubrectBaseX,
                       ngx_parameter::OutputSubrectBaseY, ngx_parameter::OutputSubrectWidth,
                       ngx_parameter::OutputSubrectHeight, width, height);
        setFullSubrect(parameters, ngx_parameter::MotionSubrectBaseX,
                       ngx_parameter::MotionSubrectBaseY, ngx_parameter::MotionSubrectWidth,
                       ngx_parameter::MotionSubrectHeight, width, height);
        setFullSubrect(parameters, ngx_parameter::DepthSubrectBaseX,
                       ngx_parameter::DepthSubrectBaseY, ngx_parameter::DepthSubrectWidth,
                       ngx_parameter::DepthSubrectHeight, width, height);
        parameters->Set(ngx_parameter::MotionScaleX, settings->motionScaleX);
        parameters->Set(ngx_parameter::MotionScaleY, settings->motionScaleY);
        const int depthInverted = settings->depthConvention == DepthConvention::ForceNormal ? 0 : 1;
        parameters->Set(ngx_parameter::DepthInverted, depthInverted);
        parameters->Set(ngx_parameter::IndicatorInvertX, 0);
        parameters->Set(ngx_parameter::IndicatorInvertY, 0);
        parameters->Set(ngx_parameter::Enabled, 1);
        parameters->Set(ngx_parameter::Reset, resetHistory ? 1 : 0);
        parameters->Set(ngx_parameter::Style, settings->style);
        parameters->Set(ngx_parameter::Intensity, settings->intensity);
        parameters->Set(ngx_parameter::LocalToneStrength, settings->localToneStrength);
        parameters->Set(ngx_parameter::LocalStructureStrength, settings->localStructureStrength);
        parameters->Set(ngx_parameter::SkinStructureStrength, settings->skinStructureStrength);
        parameters->Set(ngx_parameter::UseAutoMask, settings->useAutoMask ? 1 : 0);
        parameters->Set(ngx_parameter::UiCorrection, settings->uiCorrection ? 1 : 0);
        return true;
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return false;
    }
}

DWORD WINAPI snippetGetModuleFileNameW(HMODULE module, LPWSTR filename, DWORD size) noexcept {
    if (module == g_callerModule.load(std::memory_order_acquire)) {
        constexpr wchar_t kAuthorizedCaller[] = L"nvngx.dll";
        constexpr DWORD kAuthorizedLength = ARRAYSIZE(kAuthorizedCaller) - 1;
        if (!filename || !size) {
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return 0;
        }
        if (size <= kAuthorizedLength) {
            if (size > 1) {
                std::memcpy(filename, kAuthorizedCaller,
                            static_cast<std::size_t>(size - 1) * sizeof(wchar_t));
            }
            filename[size - 1] = L'\0';
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return size;
        }
        std::memcpy(filename, kAuthorizedCaller, sizeof(kAuthorizedCaller));
        return kAuthorizedLength;
    }

    const auto original = g_originalGetModuleFileNameW.load(std::memory_order_acquire);
    if (original) {
        return original(module, filename, size);
    }
    SetLastError(ERROR_INVALID_FUNCTION);
    return 0;
}

void** findImportedFunctionSlot(HMODULE module, const char* functionName) noexcept {
    if (!module || !functionName) {
        return nullptr;
    }
    auto* base = reinterpret_cast<std::byte*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        return nullptr;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return nullptr;
    }
    const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!directory.VirtualAddress || !directory.Size ||
        directory.VirtualAddress >= nt->OptionalHeader.SizeOfImage ||
        directory.Size > nt->OptionalHeader.SizeOfImage ||
        directory.VirtualAddress > nt->OptionalHeader.SizeOfImage - directory.Size) {
        return nullptr;
    }
    auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress);
    const auto* descriptorEnd = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(
        base + directory.VirtualAddress + directory.Size);
    for (; descriptor < descriptorEnd && descriptor->Name; ++descriptor) {
        if (descriptor->Name >= nt->OptionalHeader.SizeOfImage) {
            continue;
        }
        const char* libraryName = reinterpret_cast<const char*>(base + descriptor->Name);
        if (_stricmp(libraryName, "KERNEL32.dll") != 0 &&
            _stricmp(libraryName, "api-ms-win-core-libraryloader-l1-2-0.dll") != 0 &&
            _stricmp(libraryName, "api-ms-win-core-libraryloader-l1-1-0.dll") != 0) {
            continue;
        }
        if (!descriptor->OriginalFirstThunk || !descriptor->FirstThunk) {
            continue;
        }
        auto* nameThunk =
            reinterpret_cast<IMAGE_THUNK_DATA64*>(base + descriptor->OriginalFirstThunk);
        auto* addressThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + descriptor->FirstThunk);
        for (; nameThunk->u1.AddressOfData; ++nameThunk, ++addressThunk) {
            if (IMAGE_SNAP_BY_ORDINAL64(nameThunk->u1.Ordinal)) {
                continue;
            }
            const auto nameRva = static_cast<std::uint32_t>(nameThunk->u1.AddressOfData);
            if (nameRva >= nt->OptionalHeader.SizeOfImage) {
                return nullptr;
            }
            const auto* import = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + nameRva);
            if (std::strcmp(reinterpret_cast<const char*>(import->Name), functionName) == 0) {
                return reinterpret_cast<void**>(&addressThunk->u1.Function);
            }
        }
    }
    return nullptr;
}

bool installSnippetCallerCompatibility(HMODULE snippetModule, void*** slotOut) noexcept {
    std::scoped_lock lock(g_hookMutex);
    void** slot = findImportedFunctionSlot(snippetModule, "GetModuleFileNameW");
    if (!slot) {
        return false;
    }
    if (auto existing=g_callerHooks.find(slot);existing!=g_callerHooks.end()) {
        if (existing->second.module!=snippetModule) return false;
        ++existing->second.references;
        *slotOut = slot;
        writeDiagnosticLog("Reused DLSSNR caller hook reference");
        return true;
    }
    const auto kernel=GetModuleHandleW(L"kernel32.dll");
    const auto systemFunction=kernel ? GetProcAddress(kernel,"GetModuleFileNameW") : nullptr;
    if (!systemFunction || *slot != functionAddress(systemFunction)) {
        writeDiagnosticLog("Private runtime caller slot is already owned by another hook");
        return false;
    }
    const void* hookAddress = functionAddress(&snippetGetModuleFileNameW);
    HMODULE callerModule = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(hookAddress), &callerModule)) {
        return false;
    }
    DWORD oldProtection = 0;
    try { g_callerHooks.emplace(slot,CallerHook{snippetModule,1}); }
    catch (...) { return false; }
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtection)) {
        g_callerHooks.erase(slot);
        return false;
    }
    g_callerModule.store(callerModule, std::memory_order_release);
    GetModuleFileNameWFn originalFunction = reinterpret_cast<GetModuleFileNameWFn>(systemFunction);
    g_originalGetModuleFileNameW.store(originalFunction, std::memory_order_release);
    void* original = InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(slot),
                                                const_cast<void*>(hookAddress),functionAddress(systemFunction));
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), oldProtection, &ignored);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    if (original!=functionAddress(systemFunction)) { g_callerHooks.erase(slot); return false; }
    *slotOut = slot;
    writeDiagnosticLog("Installed process-level DLSSNR caller hook: refs=1");
    return true;
}

bool restoreSnippetCallerCompatibility(void** slot) noexcept {
    if (!slot) {
        return true;
    }
    std::scoped_lock lock(g_hookMutex);
    auto existing=g_callerHooks.find(slot);
    if (existing==g_callerHooks.end()) return false;
    if (existing->second.references > 1) {
        --existing->second.references;
        writeDiagnosticLog("Released shared DLSSNR caller hook reference");
        return true;
    }
    const auto original = g_originalGetModuleFileNameW.load(std::memory_order_acquire);
    DWORD oldProtection = 0;
    if (!original || !VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtection)) {
        return false;
    }
    const auto replaced=InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(slot),
        functionAddress(original),functionAddress(&snippetGetModuleFileNameW));
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), oldProtection, &ignored);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    if (replaced!=functionAddress(&snippetGetModuleFileNameW)) return false;
    g_callerHooks.erase(existing);
    writeDiagnosticLog("Restored process-level DLSSNR caller hook: refs=0");
    return true;
}

std::wstring readEnvString(const wchar_t* name) noexcept {
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (!required) return {};
    std::wstring value(required, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), required);
    if (!written || written >= required) return {};
    value.resize(written);
    while (!value.empty() && std::iswspace(value.front())) value.erase(value.begin());
    while (!value.empty() && std::iswspace(value.back())) value.pop_back();
    return value;
}

bool equalsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    }
    return true;
}

bool fileExistsNonEmpty(const std::filesystem::path& path) noexcept {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec) && !ec &&
           std::filesystem::file_size(path, ec) > 0 && !ec;
}

std::filesystem::path moduleFile() {
    HMODULE module = nullptr;
    const void* address = functionAddress(&moduleFile);
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(address), &module)) {
        return {};
    }
    std::wstring path(32768, L'\0');
    const DWORD size = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    if (!size || size >= path.size()) {
        return {};
    }
    path.resize(size);
    return std::filesystem::path(path);
}
std::filesystem::path moduleDirectory() { return moduleFile().parent_path(); }

std::filesystem::path resolveLocalAppDataDir() noexcept {
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &raw)) && raw) {
        std::filesystem::path result(raw);
        CoTaskMemFree(raw);
        return result;
    }
    if (raw) CoTaskMemFree(raw);
    const auto env = readEnvString(L"LOCALAPPDATA");
    return env.empty() ? std::filesystem::path{} : std::filesystem::path(env);
}

std::filesystem::path applicationDataDirectory() {
    const auto local = resolveLocalAppDataDir();
    if (local.empty()) return moduleDirectory();
    return local / L"Dlss5NeuralFilter" / L"NGX";
}

std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring wide(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (!n && !s.empty()) throw std::runtime_error("Runtime path is not valid UTF-8");
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string sha256(const std::filesystem::path& path) {
    BCRYPT_ALG_HANDLE algorithm = nullptr; BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        throw std::runtime_error("Open SHA256 provider failed");
    const auto status = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0);
    if (status < 0) { BCryptCloseAlgorithmProvider(algorithm,0); throw std::runtime_error("Create SHA256 failed"); }
    std::ifstream f(path, std::ios::binary);
    char chunk[65536]; bool okay = static_cast<bool>(f);
    while (f && f.read(chunk,sizeof(chunk)).gcount()) {
        if (BCryptHashData(hash,reinterpret_cast<PUCHAR>(chunk),static_cast<ULONG>(f.gcount()),0) < 0) okay=false;
    }
    if (f.bad()) okay=false;
    unsigned char digest[32]{};
    if (BCryptFinishHash(hash,digest,sizeof(digest),0) < 0) okay=false;
    BCryptDestroyHash(hash); BCryptCloseAlgorithmProvider(algorithm,0);
    if (!okay) throw std::runtime_error("Runtime SHA256 read failed");
    std::ostringstream s; s << std::hex << std::setfill('0');
    for (auto b : digest) s << std::setw(2) << static_cast<unsigned>(b);
    return s.str();
}
const std::string& cachedPluginIdentitySuffix() {
    static const std::string suffix = [] {
        const auto plugin = moduleFile();
        if (plugin.empty()) return std::string{};
        return "; pluginBinary=" + utf8(plugin.wstring()) + "; pluginSHA256=" + sha256(plugin);
    }();
    return suffix;
}
std::string runtimeIdentity(const std::filesystem::path& path, const DXGI_ADAPTER_DESC1& gpu,
                            IDXGIAdapter1* adapter, const char* pathTag) {
    std::ostringstream s;
    s << "runtime=" << utf8(path.wstring()) << "; sha256=" << sha256(path);
    DWORD ignored = 0, size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    std::vector<unsigned char> version(size);
    VS_FIXEDFILEINFO* info = nullptr; UINT infoSize = 0;
    if (size && GetFileVersionInfoW(path.c_str(),0,size,version.data()) &&
        VerQueryValueW(version.data(),L"\\",reinterpret_cast<void**>(&info),&infoSize) && infoSize >= sizeof(*info))
        s << "; version=" << HIWORD(info->dwFileVersionMS) << '.' << LOWORD(info->dwFileVersionMS)
          << '.' << HIWORD(info->dwFileVersionLS) << '.' << LOWORD(info->dwFileVersionLS);
    WINTRUST_FILE_INFO file{}; file.cbStruct=sizeof(file); file.pcwszFilePath=path.c_str();
    WINTRUST_DATA trust{}; trust.cbStruct=sizeof(trust); trust.dwUIChoice=WTD_UI_NONE;
    trust.fdwRevocationChecks=WTD_REVOKE_NONE; trust.dwUnionChoice=WTD_CHOICE_FILE; trust.pFile=&file;
    trust.dwProvFlags=WTD_CACHE_ONLY_URL_RETRIEVAL; trust.dwStateAction=WTD_STATEACTION_VERIFY;
    GUID policy=WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG result=WinVerifyTrust(nullptr,&policy,&trust);
    trust.dwStateAction=WTD_STATEACTION_CLOSE; WinVerifyTrust(nullptr,&policy,&trust);
    s << "; Authenticode=" << std::hex << static_cast<unsigned long>(result) << std::dec
      << "; gpu=" << utf8(gpu.Description) << "; pci=" << std::hex << gpu.VendorId << ':' << gpu.DeviceId
      << "; luid=" << static_cast<unsigned>(gpu.AdapterLuid.HighPart) << ':' << gpu.AdapterLuid.LowPart << std::dec;
    s << "; path=" << pathTag << "; motion=current-to-previous/pixels/y-down; depth=constant";
    LARGE_INTEGER driver{};
    if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice),&driver)))
        s << "; driver=" << HIWORD(driver.HighPart) << '.' << LOWORD(driver.HighPart)
          << '.' << HIWORD(driver.LowPart) << '.' << LOWORD(driver.LowPart);
    else s << "; driver=unreported";
    using OsVersionFn=LONG(WINAPI*)(OSVERSIONINFOW*);
    const auto versionFn=reinterpret_cast<OsVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"RtlGetVersion"));
    OSVERSIONINFOW os{}; os.dwOSVersionInfoSize=sizeof(os);
    if (versionFn && versionFn(&os)==0)
        s << "; Windows=" << os.dwMajorVersion << '.' << os.dwMinorVersion << '.' << os.dwBuildNumber;
    s << cachedPluginIdentitySuffix();
    return s.str();
}
void checkNgx(const char* phase, NVSDK_NGX_Result result, DWORD seh) {
    if (!seh && ngxSucceeded(result)) return;
    std::ostringstream s; s << phase << " result=0x" << std::hex << static_cast<unsigned>(result)
                            << " SEH=0x" << seh;
    throw std::runtime_error(s.str());
}

std::wstring quoteCommandLineArg(const std::wstring& arg) {
    std::wstring result = L"\"";
    std::size_t backslashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            result.append(backslashes * 2 + 1, L'\\');
            result.push_back(L'"');
            backslashes = 0;
        } else {
            result.append(backslashes, L'\\');
            backslashes = 0;
            result.push_back(ch);
        }
    }
    result.append(backslashes * 2, L'\\');
    result.push_back(L'"');
    return result;
}

std::string readLogSnippet(const std::filesystem::path& logPath) noexcept {
    try {
        std::ifstream stream(logPath, std::ios::binary);
        if (!stream) return {};
        std::string content((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
        while (!content.empty() && (content.back() == '\r' || content.back() == '\n' || content.back() == ' '))
            content.pop_back();
        constexpr std::size_t kMaxSnippet = 400;
        if (content.size() > kMaxSnippet) content = "..." + content.substr(content.size() - kMaxSnippet);
        return content;
    } catch (...) {
        return {};
    }
}

struct ExternalPaths {
    std::filesystem::path dllPath;
    std::filesystem::path runtimeDir;
    std::filesystem::path extractorPath;
    std::filesystem::path sourceWeightsDllPath;
    std::filesystem::path cacheDir;
    std::filesystem::path modelDir;
    std::filesystem::path modelFilePath;
    bool isOverride = false;
};

std::filesystem::path findBundledNvidiaWeights(const std::filesystem::path& runtimeDir) noexcept {
    std::error_code ec;
    const auto modDir = moduleDirectory();
    const std::filesystem::path candidates[] = {
        modDir / L"runtime" / kNvidiaSnippetDllName,
        modDir / kNvidiaSnippetDllName,
        runtimeDir.parent_path() / kNvidiaSnippetDllName,
    };
    for (const auto& candidate : candidates) {
        if (!candidate.empty() && std::filesystem::is_regular_file(candidate, ec) && !ec) return candidate;
    }
    return modDir / L"runtime" / kNvidiaSnippetDllName;
}

ExternalPaths resolveExternalPaths(const std::string& selection) {
    ExternalPaths paths;
    const std::wstring envObs = readEnvString(kObsExternalDllEnv);
    const std::wstring envMagpie = envObs.empty() ? readEnvString(kMagpieExternalDllEnv) : envObs;
    if (!selection.empty()) {
        paths.dllPath = std::filesystem::path(wide(selection));
        paths.runtimeDir = paths.dllPath.parent_path();
        paths.isOverride = true;
    } else if (!envMagpie.empty()) {
        paths.dllPath = std::filesystem::path(envMagpie);
        paths.runtimeDir = paths.dllPath.parent_path();
        paths.isOverride = true;
    } else {
        const auto modDir = moduleDirectory();
        const auto underRuntime = modDir / L"runtime" / kAmdRuntimeDirName;
        const auto direct = modDir / kAmdRuntimeDirName;
        std::error_code ec;
        if (std::filesystem::is_regular_file(underRuntime / kAmdCoreDllName, ec) ||
            !std::filesystem::is_regular_file(direct / kAmdCoreDllName, ec)) {
            paths.runtimeDir = underRuntime;
        } else {
            paths.runtimeDir = direct;
        }
        paths.dllPath = paths.runtimeDir / kAmdCoreDllName;
        paths.isOverride = false;
    }
    paths.extractorPath = paths.runtimeDir / kAmdExtractorExeName;
    paths.sourceWeightsDllPath = findBundledNvidiaWeights(paths.runtimeDir);

    const auto overrideModelDir = readEnvString(kAmdModelDirEnv);
    if (!overrideModelDir.empty()) {
        paths.modelDir = std::filesystem::path(overrideModelDir);
        paths.cacheDir = paths.modelDir.parent_path().empty() ? paths.modelDir : paths.modelDir.parent_path();
    } else {
        const auto localAppData = resolveLocalAppDataDir();
        paths.cacheDir = localAppData.empty() ? paths.runtimeDir
                                              : (localAppData / L"Dlss5NeuralFilter" / kAmdRuntimeDirName);
        paths.modelDir = paths.cacheDir / L"models";
    }
    paths.modelFilePath = paths.modelDir / kAmdPrimaryModelFile;
    return paths;
}

bool isDisallowedExternalPath(const std::filesystem::path& candidate) noexcept {
    if (candidate.empty()) return true;
    return equalsIgnoreCase(candidate.filename().native(), kNvidiaSnippetDllName);
}

struct HandleCloser {
    HANDLE handle = nullptr;
    ~HandleCloser() { if (handle) CloseHandle(handle); }
};

void ensureExternalModelWeights(const ExternalPaths& paths) {
    if (fileExistsNonEmpty(paths.modelFilePath)) return;

    const DWORD extractorAttrs = GetFileAttributesW(paths.extractorPath.c_str());
    const bool extractorExists = extractorAttrs != INVALID_FILE_ATTRIBUTES &&
        !(extractorAttrs & FILE_ATTRIBUTE_DIRECTORY);
    if (paths.isOverride && !extractorExists) {
        writeDiagnosticLog("External DLSSNR override active without extractor; skipping automatic weight extraction");
        return;
    }

    static std::mutex processMutex;
    std::scoped_lock localLock(processMutex);

    HandleCloser namedMutex{CreateMutexW(nullptr, FALSE, kExtractMutexName)};
    bool holdsNamedMutex = false;
    if (namedMutex.handle) {
        const DWORD waitResult = WaitForSingleObject(namedMutex.handle, kExtractTimeoutMs);
        if (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_ABANDONED) {
            holdsNamedMutex = true;
        } else {
            throw std::runtime_error("Wait for AMD DLSSNR model extraction lock failed, Win32=" +
                std::to_string(waitResult == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError()));
        }
    }
    struct MutexReleaser {
        HANDLE h = nullptr;
        ~MutexReleaser() { if (h) ReleaseMutex(h); }
    } releaseGuard{holdsNamedMutex ? namedMutex.handle : nullptr};

    if (fileExistsNonEmpty(paths.modelFilePath)) return;

    if (!extractorExists) {
        throw std::runtime_error("Missing dlssnr_extract_model.exe for first-run AMD model extraction: " +
            utf8(paths.extractorPath.wstring()));
    }
    const DWORD sourceAttrs = GetFileAttributesW(paths.sourceWeightsDllPath.c_str());
    if (sourceAttrs == INVALID_FILE_ATTRIBUTES || (sourceAttrs & FILE_ATTRIBUTE_DIRECTORY)) {
        throw std::runtime_error("Missing nvngx_dlssnr.dll required to extract AMD model weights: " +
            utf8(paths.sourceWeightsDllPath.wstring()));
    }

    std::error_code ec;
    std::filesystem::create_directories(paths.modelDir, ec);
    if (ec) {
        throw std::runtime_error("Create AMD DLSSNR writable model directory failed: " +
            utf8(paths.modelDir.wstring()) + " (" + ec.message() + ")");
    }

    const std::filesystem::path stagingDir = paths.modelDir /
        (L".extract-tmp-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
         std::to_wstring(GetCurrentThreadId()) + L"-" + std::to_wstring(GetTickCount64()));
    std::filesystem::create_directories(stagingDir, ec);
    if (ec) {
        throw std::runtime_error("Create AMD DLSSNR extraction staging directory failed: " + ec.message());
    }
    struct StagingCleaner {
        std::filesystem::path dir;
        ~StagingCleaner() { std::error_code ignore; std::filesystem::remove_all(dir, ignore); }
    } stagingCleanup{stagingDir};

    const std::filesystem::path logPath = stagingDir / L"extract.log";
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HandleCloser logHandle{CreateFileW(logPath.c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    if (logHandle.handle && logHandle.handle != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = logHandle.handle;
        si.hStdError = logHandle.handle;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    } else {
        logHandle.handle = nullptr;
    }

    std::wstring cmdLine = quoteCommandLineArg(paths.extractorPath.native()) + L" --only-small-fp8 " +
        quoteCommandLineArg(paths.sourceWeightsDllPath.native()) + L" " +
        quoteCommandLineArg(stagingDir.native());
    std::vector<wchar_t> mutableCmd(cmdLine.begin(), cmdLine.end());
    mutableCmd.push_back(L'\0');

    writeDiagnosticLog("Extracting AMD DLSSNR model weights from " +
        utf8(paths.sourceWeightsDllPath.wstring()) + " into " + utf8(paths.modelDir.wstring()));

    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessW(paths.extractorPath.c_str(), mutableCmd.data(),
        nullptr, nullptr, logHandle.handle ? TRUE : FALSE, CREATE_NO_WINDOW,
        nullptr, paths.runtimeDir.c_str(), &si, &pi);
    if (logHandle.handle) { CloseHandle(logHandle.handle); logHandle.handle = nullptr; }
    if (!created) {
        throw std::runtime_error("Launch dlssnr_extract_model.exe failed, Win32=" + std::to_string(GetLastError()));
    }
    HandleCloser procGuard{pi.hProcess}, threadGuard{pi.hThread};

    const DWORD waitResult = WaitForSingleObject(pi.hProcess, kExtractTimeoutMs);
    if (waitResult == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, ERROR_TIMEOUT);
        WaitForSingleObject(pi.hProcess, 5000);
        throw std::runtime_error("dlssnr_extract_model.exe timed out");
    }
    if (waitResult != WAIT_OBJECT_0) {
        throw std::runtime_error("Wait for dlssnr_extract_model.exe failed, Win32=" + std::to_string(GetLastError()));
    }
    DWORD exitCode = 1;
    if (!GetExitCodeProcess(pi.hProcess, &exitCode) || exitCode != 0) {
        const auto snippet = readLogSnippet(logPath);
        throw std::runtime_error("dlssnr_extract_model.exe failed (exit=" + std::to_string(exitCode) + ")" +
            (snippet.empty() ? "" : ": " + snippet));
    }

    const auto stagedPrimary = stagingDir / kAmdPrimaryModelFile;
    if (!fileExistsNonEmpty(stagedPrimary)) {
        throw std::runtime_error("dlssnr_extract_model.exe completed without producing CC_SMALL_FP8.bin");
    }
    if (!MoveFileExW(stagedPrimary.c_str(), paths.modelFilePath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        throw std::runtime_error("Commit extracted CC_SMALL_FP8.bin failed, Win32=" + std::to_string(GetLastError()));
    }
    const auto stagedSecondary = stagingDir / kAmdSecondaryModelFile;
    if (fileExistsNonEmpty(stagedSecondary)) {
        MoveFileExW(stagedSecondary.c_str(), (paths.modelDir / kAmdSecondaryModelFile).c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    }
    writeDiagnosticLog("AMD DLSSNR model extraction completed: " + utf8(paths.modelFilePath.wstring()));
}

void enableOptionalD3D12Diagnostics() noexcept {
    if (GetEnvironmentVariableW(L"NEURAL_DRED", nullptr, 0)) {
        ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dred;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred)))) {
            dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        }
    }
    if (GetEnvironmentVariableW(L"NEURAL_D3D12_DEBUG", nullptr, 0)) {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
    }
}

std::mutex registryMutex;
std::map<std::wstring,std::weak_ptr<NgxSession>> sessions;
} // namespace

void writeDiagnosticLog(const std::string& message) noexcept {
    try { const auto s="[DLSS5 Neural Filter] "+message+"\n"; OutputDebugStringA(s.c_str()); } catch (...) {}
}

struct NgxSession::Impl {
    HMODULE module = nullptr;
    void** hook = nullptr;
    AllocateParametersFn allocateParameters = nullptr;
    DestroyParametersFn destroyParameters = nullptr;
    CreateFeatureFn create = nullptr;
    EvaluateFeatureFn evaluate = nullptr;
    ReleaseFeatureFn release = nullptr;
    ShutdownFn shutdown = nullptr;
    bool core = false;
    bool snippet = false;
    bool external = false;
    bool retainModule = false;
    bool pinned = false;
};

NgxSession::NgxSession() : execution(g_runtimeExecutionMutex), impl(std::make_unique<Impl>()) {}

bool NgxSession::isNvidiaAdapter(IDXGIAdapter1* adapter) noexcept {
    if (!adapter) return false;
    DXGI_ADAPTER_DESC1 desc{};
    return SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == kVendorNvidia;
}

bool NgxSession::isAmdAdapter(IDXGIAdapter1* adapter) noexcept {
    if (!adapter) return false;
    DXGI_ADAPTER_DESC1 desc{};
    return SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == kVendorAmd;
}

std::string resolveRuntimePath(const std::string& selection) {
    std::filesystem::path path;
    if (!selection.empty()) path = std::filesystem::path(wide(selection));
    else {
        path = moduleDirectory() / L"runtime" / kNvidiaSnippetDllName;
        std::error_code error;
        if (!std::filesystem::is_regular_file(path, error)) {
            const auto adjacent = moduleDirectory() / kNvidiaSnippetDllName;
            if (std::filesystem::is_regular_file(adjacent, error)) path = adjacent;
        }
    }
    return utf8(std::filesystem::weakly_canonical(path).wstring());
}

std::shared_ptr<NgxSession> NgxSession::acquire(IDXGIAdapter1* adapter, const std::string& selection) {
    if (!adapter) throw std::runtime_error("OBS graphics adapter is unavailable");
    DXGI_ADAPTER_DESC1 gpu{};
    if (FAILED(adapter->GetDesc1(&gpu))) throw std::runtime_error("Read OBS adapter identity failed");

    // NVIDIA (0x10DE) ALWAYS uses the built-in NVIDIA NGX path with zero AMD load.
    const bool useExternal = [&] {
        if (gpu.VendorId == kVendorNvidia) return false;
        if (gpu.VendorId == kVendorAmd) return true;
        if (!selection.empty() && !isDisallowedExternalPath(std::filesystem::path(wide(selection)))) return true;
        return !readEnvString(kObsExternalDllEnv).empty() || !readEnvString(kMagpieExternalDllEnv).empty();
    }();

    if (useExternal) {
        const auto paths = resolveExternalPaths(selection);
        if (isDisallowedExternalPath(paths.dllPath)) {
            throw std::runtime_error("Refused to load NVIDIA nvngx_dlssnr.dll on a non-NVIDIA adapter");
        }
        std::error_code ec;
        const auto canonical = std::filesystem::weakly_canonical(paths.dllPath, ec);
        const auto resolvedDll = ec ? paths.dllPath : canonical;
        if (!std::filesystem::is_regular_file(resolvedDll, ec) || ec) {
            throw std::runtime_error("External AMD DLSSNR runtime not found: " + utf8(resolvedDll.wstring()));
        }

        const auto key = L"ext|" + resolvedDll.wstring() + L"|" +
            std::to_wstring(gpu.AdapterLuid.HighPart) + L":" + std::to_wstring(gpu.AdapterLuid.LowPart);
        std::scoped_lock lock(registryMutex);
        if (auto cached = sessions[key].lock(); cached && SUCCEEDED(cached->device->GetDeviceRemovedReason()))
            return cached;

        // 1. Atomically extract CC_SMALL_FP8.bin BEFORE LoadLibraryExW
        //    (dlssnr_core.dll runs configure_network() in DllMain on attach).
        ensureExternalModelWeights(paths);

        // 2. Configure shader/model/cache env vars before DllMain runs.
        if (!paths.cacheDir.empty()) {
            std::error_code cacheEc;
            std::filesystem::create_directories(paths.cacheDir, cacheEc);
        }
        if (readEnvString(kAmdShaderDirEnv).empty() && !paths.runtimeDir.empty())
            SetEnvironmentVariableW(kAmdShaderDirEnv, paths.runtimeDir.c_str());
        if (readEnvString(kAmdModelDirEnv).empty() && !paths.modelDir.empty())
            SetEnvironmentVariableW(kAmdModelDirEnv, paths.modelDir.c_str());
        if (readEnvString(kAmdCacheDirEnv).empty() && !paths.cacheDir.empty())
            SetEnvironmentVariableW(kAmdCacheDirEnv, paths.cacheDir.c_str());

        auto session = std::shared_ptr<NgxSession>(new NgxSession);
        session->externalRuntime = true;
        session->impl->external = true;
        enableOptionalD3D12Diagnostics();

        HRESULT created = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&session->device));
        if (FAILED(created)) {
            created = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&session->device));
        }
        if (FAILED(created)) {
            std::ostringstream message;
            message << "Create standalone D3D12 device for external DLSSNR failed, HRESULT=0x"
                    << std::hex << static_cast<unsigned>(created);
            throw std::runtime_error(message.str());
        }

        session->identity = runtimeIdentity(resolvedDll, gpu, adapter, "external-amd-dlssnr");
        const auto data = applicationDataDirectory();
        std::filesystem::create_directories(data, ec);
        {
            std::scoped_lock execLock(g_runtimeExecutionMutex);
            auto& impl = *session->impl;
            impl.module = LoadLibraryExW(resolvedDll.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (!impl.module) {
                throw std::runtime_error("Load external AMD DLSSNR runtime failed, Win32=" +
                    std::to_string(GetLastError()));
            }
            const auto init = getExport<SnippetInitExtFn>(impl.module, "NVSDK_NGX_D3D12_Init_Ext");
            impl.shutdown = getExport<ShutdownFn>(impl.module, "NVSDK_NGX_D3D12_Shutdown1");
            impl.allocateParameters = getExport<AllocateParametersFn>(impl.module, "NVSDK_NGX_D3D12_AllocateParameters");
            impl.destroyParameters = getExport<DestroyParametersFn>(impl.module, "NVSDK_NGX_D3D12_DestroyParameters");
            impl.create = getExport<CreateFeatureFn>(impl.module, "NVSDK_NGX_D3D12_CreateFeature");
            impl.evaluate = getExport<EvaluateFeatureFn>(impl.module, "NVSDK_NGX_D3D12_EvaluateFeature");
            impl.release = getExport<ReleaseFeatureFn>(impl.module, "NVSDK_NGX_D3D12_ReleaseFeature");
            if (!init || !impl.shutdown || !impl.allocateParameters || !impl.destroyParameters ||
                !impl.create || !impl.evaluate || !impl.release) {
                throw std::runtime_error("External DLSSNR runtime lacks required NGX D3D12 exports");
            }

            // CRITICAL: dlssnr_core.dll patches process-wide D3D12 COM vtables
            // inside CreateFeature without unhooking on Shutdown1/DLL_PROCESS_DETACH.
            // Pin permanently so FreeLibrary never unmaps live hooked vtable pages.
            if (const FARPROC hookExport = GetProcAddress(impl.module, kAmdD3D12HookExportName)) {
                HMODULE pinnedModule = nullptr;
                if (GetModuleHandleExW(
                        GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                        reinterpret_cast<LPCWSTR>(hookExport), &pinnedModule)) {
                    impl.pinned = true;
                    writeDiagnosticLog("Pinned external DLSSNR DLL in-process (exports NR_OrigD3D12DeviceCreateCL)");
                } else {
                    impl.retainModule = true;
                    writeDiagnosticLog("Pin external DLSSNR DLL failed; retaining module handle to protect D3D12 vtables");
                }
            }

            DWORD seh = 0;
            const auto result = callSnippetInitSafely(init, data.c_str(), session->device.Get(), &seh);
            checkNgx("External DLSSNR Init_Ext", result, seh);
            impl.snippet = true;
        }
        session->identity += session->impl->pinned ? "; vtablePin=pinned" :
                             (session->impl->retainModule ? "; vtablePin=retained" : "; vtablePin=unneeded");
        sessions[key] = session;
        writeDiagnosticLog(session->identity);
        return session;
    }

    if (gpu.VendorId != kVendorNvidia) {
        throw std::runtime_error("DLSSNR requires an NVIDIA RTX GPU or AMD RDNA3/4 GPU with the dlssnr-amd runtime");
    }

    const auto path = std::filesystem::path(wide(resolveRuntimePath(selection)));
    if (!std::filesystem::is_regular_file(path)) throw std::runtime_error("Runtime DLL not found: " + utf8(path.wstring()));
    const auto key = path.wstring() + L"|" + std::to_wstring(gpu.AdapterLuid.HighPart) + L":" + std::to_wstring(gpu.AdapterLuid.LowPart);
    std::scoped_lock lock(registryMutex);
    if (auto cached = sessions[key].lock(); cached && SUCCEEDED(cached->device->GetDeviceRemovedReason())) return cached;
    auto session = std::shared_ptr<NgxSession>(new NgxSession);
    enableOptionalD3D12Diagnostics();
    const auto created = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&session->device));
    if (FAILED(created)) {
        std::ostringstream message; message << "Create D3D12 device failed, HRESULT=0x" << std::hex << static_cast<unsigned>(created);
        throw std::runtime_error(message.str());
    }
    session->identity = runtimeIdentity(path, gpu, adapter, "experimental-direct-snippet");
    const auto data = applicationDataDirectory(); std::filesystem::create_directories(data);
    const auto directory = path.parent_path().wstring(); const wchar_t* paths[]{directory.c_str()};
    NVSDK_NGX_FeatureCommonInfo featureInfo{}; featureInfo.PathListInfo.Path = paths; featureInfo.PathListInfo.Length = 1;
    // Keep the session outside this scope: a failed initialization must release
    // the non-recursive gate before ~NgxSession performs its partial shutdown.
    {
        std::scoped_lock execLock(g_runtimeExecutionMutex);
        DWORD seh = 0; auto result = callCoreInitSafely(data.c_str(), session->device.Get(), &featureInfo, &seh);
        checkNgx("NGX core init", result, seh); session->impl->core = true;
        session->impl->module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!session->impl->module) throw std::runtime_error("Load selected runtime failed, Win32=" + std::to_string(GetLastError()));
        auto& impl = *session->impl;
        const auto init = getExport<SnippetInitExtFn>(impl.module, "NVSDK_NGX_D3D12_Init_Ext");
        impl.create = getExport<CreateFeatureFn>(impl.module, "NVSDK_NGX_D3D12_CreateFeature");
        impl.evaluate = getExport<EvaluateFeatureFn>(impl.module, "NVSDK_NGX_D3D12_EvaluateFeature");
        impl.release = getExport<ReleaseFeatureFn>(impl.module, "NVSDK_NGX_D3D12_ReleaseFeature");
        impl.shutdown = getExport<ShutdownFn>(impl.module, "NVSDK_NGX_D3D12_Shutdown1");
        if (!init || !impl.create || !impl.evaluate || !impl.release || !impl.shutdown)
            throw std::runtime_error("Selected runtime lacks required Feature 18 exports");
        if (!installSnippetCallerCompatibility(impl.module, &impl.hook))
            throw std::runtime_error("Private runtime caller compatibility unavailable");
        result = callSnippetInitSafely(init, data.c_str(), session->device.Get(), &seh);
        checkNgx("Feature 18 Init_Ext", result, seh); impl.snippet = true;
    }
    sessions[key] = session; writeDiagnosticLog(session->identity); return session;
}

NgxSession::~NgxSession() {
    std::scoped_lock lock(execution);
    DWORD seh = 0;
    if (impl->external) {
        if (impl->snippet && impl->shutdown && device) callShutdownSafely(impl->shutdown, device.Get(), &seh);
        if (impl->module && !impl->retainModule) FreeLibrary(impl->module);
        return;
    }
    if (impl->snippet) callShutdownSafely(impl->shutdown, device.Get(), &seh);
    const bool restored = restoreSnippetCallerCompatibility(impl->hook);
    if (impl->module && restored) FreeLibrary(impl->module);
    if (impl->core) callShutdownSafely(&NVSDK_NGX_D3D12_Shutdown1, device.Get(), &seh);
}

void NgxSession::create(ID3D12GraphicsCommandList* list, Extent e, NVSDK_NGX_Parameter** parameters,
                        NVSDK_NGX_Handle** handle, int modelPreset) {
    if (modelPreset < 0 || modelPreset > 2) throw std::runtime_error("Invalid DLSSNR model preset");
    DWORD seh = 0;
    auto result = impl->external
        ? callAllocateParametersFnSafely(impl->allocateParameters, parameters, &seh)
        : callAllocateParametersSafely(parameters, &seh);
    checkNgx("Allocate NR parameters", result, seh);
    if (!*parameters) throw std::runtime_error("Allocate NR returned null parameters");
    if (!setCreateParametersSafely(*parameters, e.width, e.height, modelPreset, &seh))
        checkNgx("Set NR create parameters", NVSDK_NGX_Result_FAIL_PlatformError, seh);
    result = callCreateFeatureSafely(impl->create, list, *parameters, handle, &seh);
    checkNgx("Create Feature 18", result, seh);
    if (!*handle) throw std::runtime_error("Create NR returned null feature");
}

void NgxSession::evaluate(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* parameters, NVSDK_NGX_Handle* handle,
                          ID3D12Resource* input, ID3D12Resource* output, ID3D12Resource* motion, ID3D12Resource* depth,
                          Extent e, const PassSettings& p, bool reset) {
    resolve_dlss5::Feature18Settings settings;
    settings.style = p.style; settings.intensity = p.intensity; settings.localToneStrength = p.tone;
    settings.localStructureStrength = p.structure; settings.skinStructureStrength = p.skin;
    settings.useAutoMask = p.mask; settings.uiCorrection = p.ui;
    DWORD seh = 0;
    if (!setEvaluateParametersSafely(parameters, input, output, motion, depth, e.width, e.height, &settings, reset, &seh))
        checkNgx("Set NR evaluate parameters", NVSDK_NGX_Result_FAIL_PlatformError, seh);
    const auto result = callEvaluateFeatureSafely(impl->evaluate, list, handle, parameters, &seh);
    checkNgx("Evaluate Feature 18", result, seh);
}

void NgxSession::release(NVSDK_NGX_Parameter* parameters, NVSDK_NGX_Handle* handle) noexcept {
    std::scoped_lock lock(execution); DWORD seh = 0;
    if (handle && impl->release) callReleaseFeatureSafely(impl->release, handle, &seh);
    if (parameters) {
        if (impl->external && impl->destroyParameters)
            callDestroyParametersFnSafely(impl->destroyParameters, parameters, &seh);
        else
            callDestroyParametersSafely(parameters, &seh);
    }
}
} // namespace neural

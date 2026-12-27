#include "MSFrameGenBackend.h"

#include <ffx_api.h>
#include <dx12/ffx_api_dx12.h>
#include <ffx_framegeneration.h>
#include <dx12/ffx_api_framegeneration_dx12.h>
#include <ffx_upscale.h>

#include <sl.h>
#include <sl_consts.h>
#include <sl_core_api.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <sl_result.h>
#include <sl_version.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>

namespace prismshade::windows {

namespace {

std::wstring to_lower_copy(const wchar_t *value)
{
   if (value == nullptr) return {};
   std::wstring out(value);
   for (wchar_t &ch : out) {
      ch = static_cast<wchar_t>(std::towlower(ch));
   }
   return out;
}

sl::float4x4 to_streamline_matrix_transposed(const float colMajorRowStorage[16])
{
   // PrismShade stores 4x4 matrices in row-major memory for column-vector
   // multiplication (clip = M * world). Streamline uses row-vector
   // multiplication (clip = world * M_sl), which is the transpose of M.
   sl::float4x4 m{};
   for (int row = 0; row < 4; ++row) {
      m[row] = sl::float4(
         colMajorRowStorage[0 * 4 + row],
         colMajorRowStorage[1 * 4 + row],
         colMajorRowStorage[2 * 4 + row],
         colMajorRowStorage[3 * 4 + row]);
   }
   return m;
}

void multiply4_colvec(const float a[16], const float b[16], float out[16])
{
   for (int row = 0; row < 4; ++row) {
      for (int col = 0; col < 4; ++col) {
         double sum = 0.0;
         for (int k = 0; k < 4; ++k) {
            sum += static_cast<double>(a[row * 4 + k]) * static_cast<double>(b[k * 4 + col]);
         }
         out[row * 4 + col] = static_cast<float>(sum);
      }
   }
}

const char *sl_result_name(sl::Result result)
{
   switch (result) {
      case sl::Result::eOk: return "eOk";
      case sl::Result::eErrorIO: return "eErrorIO";
      case sl::Result::eErrorDriverOutOfDate: return "eErrorDriverOutOfDate";
      case sl::Result::eErrorOSOutOfDate: return "eErrorOSOutOfDate";
      case sl::Result::eErrorOSDisabledHWS: return "eErrorOSDisabledHWS (enable Windows HAGS)";
      case sl::Result::eErrorDeviceNotCreated: return "eErrorDeviceNotCreated";
      case sl::Result::eErrorNoSupportedAdapterFound: return "eErrorNoSupportedAdapterFound";
      case sl::Result::eErrorAdapterNotSupported: return "eErrorAdapterNotSupported";
      case sl::Result::eErrorNoPlugins: return "eErrorNoPlugins";
      case sl::Result::eErrorVulkanAPI: return "eErrorVulkanAPI";
      case sl::Result::eErrorDXGIAPI: return "eErrorDXGIAPI";
      case sl::Result::eErrorD3DAPI: return "eErrorD3DAPI";
      case sl::Result::eErrorNRDAPI: return "eErrorNRDAPI";
      case sl::Result::eErrorNVAPI: return "eErrorNVAPI";
      case sl::Result::eErrorReflexAPI: return "eErrorReflexAPI";
      case sl::Result::eErrorNGXFailed: return "eErrorNGXFailed";
      case sl::Result::eErrorJSONParsing: return "eErrorJSONParsing";
      case sl::Result::eErrorMissingProxy: return "eErrorMissingProxy";
      case sl::Result::eErrorMissingResourceState: return "eErrorMissingResourceState";
      case sl::Result::eErrorInvalidIntegration: return "eErrorInvalidIntegration";
      case sl::Result::eErrorMissingInputParameter: return "eErrorMissingInputParameter";
      case sl::Result::eErrorNotInitialized: return "eErrorNotInitialized";
      case sl::Result::eErrorComputeFailed: return "eErrorComputeFailed";
      case sl::Result::eErrorInitNotCalled: return "eErrorInitNotCalled";
      case sl::Result::eErrorExceptionHandler: return "eErrorExceptionHandler";
      case sl::Result::eErrorInvalidParameter: return "eErrorInvalidParameter";
      case sl::Result::eErrorMissingConstants: return "eErrorMissingConstants";
      case sl::Result::eErrorDuplicatedConstants: return "eErrorDuplicatedConstants";
      case sl::Result::eErrorMissingOrInvalidAPI: return "eErrorMissingOrInvalidAPI";
      case sl::Result::eErrorCommonConstantsMissing: return "eErrorCommonConstantsMissing";
      case sl::Result::eErrorUnsupportedInterface: return "eErrorUnsupportedInterface";
      case sl::Result::eErrorFeatureMissing: return "eErrorFeatureMissing";
      case sl::Result::eErrorFeatureNotSupported: return "eErrorFeatureNotSupported";
      case sl::Result::eErrorFeatureMissingHooks: return "eErrorFeatureMissingHooks";
      case sl::Result::eErrorFeatureFailedToLoad: return "eErrorFeatureFailedToLoad";
      case sl::Result::eErrorFeatureWrongPriority: return "eErrorFeatureWrongPriority";
      case sl::Result::eErrorFeatureMissingDependency: return "eErrorFeatureMissingDependency";
      case sl::Result::eErrorFeatureManagerInvalidState: return "eErrorFeatureManagerInvalidState";
      case sl::Result::eErrorInvalidState: return "eErrorInvalidState";
      case sl::Result::eWarnOutOfVRAM: return "eWarnOutOfVRAM";
      default: return "sl::Result(unknown)";
   }
}

bool create_system_dxgi_factory2(Microsoft::WRL::ComPtr<IDXGIFactory2> &factory, std::string *error)
{
   // Load CreateDXGIFactory2 directly from System32\dxgi.dll so Streamline's
   // D3D12 swapchain factory does not collide with PrismShade's local dxgi.dll
   // proxy sitting beside the overlay executable.
   wchar_t sysDir[MAX_PATH]{};
   const UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
   if (len > 0 && len < MAX_PATH) {
      const std::filesystem::path sysDxgi = std::filesystem::path(sysDir) / L"dxgi.dll";
      HMODULE mod = LoadLibraryW(sysDxgi.c_str());
      if (mod != nullptr) {
         using Fn = HRESULT(WINAPI *)(UINT, REFIID, void **);
         const auto createFn = reinterpret_cast<Fn>(reinterpret_cast<void *>(
            GetProcAddress(mod, "CreateDXGIFactory2")));
         if (createFn != nullptr) {
            const HRESULT hr = createFn(0, IID_PPV_ARGS(factory.ReleaseAndGetAddressOf()));
            if (SUCCEEDED(hr)) return true;
         }
      }
   }
   if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(factory.ReleaseAndGetAddressOf())))) {
      if (error != nullptr) *error = "CreateDXGIFactory2 failed";
      return false;
   }
   return true;
}

bool factory_supports_tearing(IDXGIFactory2 *factory)
{
   if (factory == nullptr) return false;
   Microsoft::WRL::ComPtr<IDXGIFactory5> factory5;
   BOOL allowTearing = FALSE;
   if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(factory5.GetAddressOf())))
       && factory5 != nullptr
       && SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
             &allowTearing, sizeof(allowTearing)))) {
      return allowTearing != FALSE;
   }
   return false;
}

bool create_standard_d3d12_swapchain(IDXGIFactory2 *factory, ID3D12CommandQueue *queue,
   HWND window, UINT width, UINT height, DXGI_FORMAT format, UINT backBufferCount,
   bool setMaxLatency, bool allowTearing,
   Microsoft::WRL::ComPtr<IDXGISwapChain3> &swapchain, std::string *error)
{
   DXGI_SWAP_CHAIN_DESC1 description{};
   description.Width = width;
   description.Height = height;
   description.Format = format;
   description.Stereo = FALSE;
   description.SampleDesc.Count = 1;
   description.SampleDesc.Quality = 0;
   description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
   description.BufferCount = backBufferCount;
   description.Scaling = DXGI_SCALING_STRETCH;
   description.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
   description.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
   description.Flags = allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
   Microsoft::WRL::ComPtr<IDXGISwapChain1> swap1;
   HRESULT created = factory->CreateSwapChainForHwnd(queue, window, &description,
      nullptr, nullptr, swap1.GetAddressOf());
   if (FAILED(created) && description.Flags != 0u) {
      description.Flags = 0u;
      created = factory->CreateSwapChainForHwnd(queue, window, &description,
         nullptr, nullptr, swap1.GetAddressOf());
   }
   if (FAILED(created)) {
      if (error != nullptr) {
         char text[96]{};
         std::snprintf(text, sizeof(text), "flip-model swapchain creation failed HRESULT=0x%08lx",
            static_cast<unsigned long>(created));
         *error = text;
      }
      return false;
   }
   if (FAILED(swap1.As(&swapchain))) {
      if (error != nullptr) *error = "IDXGISwapChain3 unavailable";
      return false;
   }
   (void)factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
   if (setMaxLatency) {
      Microsoft::WRL::ComPtr<IDXGISwapChain2> swap2;
      if (SUCCEEDED(swapchain.As(&swap2))) {
         (void)swap2->SetMaximumFrameLatency(2);
      }
   }
   return true;
}

class PassthroughBackend final : public IFrameGenBackend {
public:
   const char *name() const override { return "d3d12-passthrough"; }
   bool is_frame_gen() const override { return false; }

   bool initialize(IDXGIAdapter *, std::string *) override { return true; }

   bool create_device_and_swapchain(IDXGIAdapter *adapter, HWND window,
      UINT width, UINT height, DXGI_FORMAT format, UINT backBufferCount,
      Microsoft::WRL::ComPtr<ID3D12Device> &nativeDevice,
      Microsoft::WRL::ComPtr<ID3D12CommandQueue> &queue,
      Microsoft::WRL::ComPtr<IDXGISwapChain3> &swapchain,
      std::string *error) override
   {
      if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0,
             IID_PPV_ARGS(nativeDevice.ReleaseAndGetAddressOf())))) {
         if (error != nullptr) *error = "D3D12 feature level 12_0 device unavailable on the overlay adapter";
         return false;
      }
      const D3D12_COMMAND_QUEUE_DESC queueDesc{
         D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
      if (FAILED(nativeDevice->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.ReleaseAndGetAddressOf())))) {
         if (error != nullptr) *error = "D3D12 command queue creation failed";
         return false;
      }
      Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
      if (!create_system_dxgi_factory2(factory, error)) {
         return false;
      }
      const bool tearing = factory_supports_tearing(factory.Get());
      return create_standard_d3d12_swapchain(factory.Get(), queue.Get(), window, width, height,
         format, backBufferCount, true, tearing, swapchain, error);
   }

   void before_resize() override {}
   bool after_resize(UINT, UINT) override { return true; }

   bool prepare_present(const FrameGenFrameInput &, bool &forceNoVsync) override
   {
      forceNoVsync = false;
      return false;
   }

   void after_present(HRESULT presentResult) override
   {
      if (SUCCEEDED(presentResult)) {
         ++realFrames_;
         ++presentedFrames_;
      }
   }

   void shutdown() override {}

   FrameGenTelemetry telemetry() const override
   {
      FrameGenTelemetry out{};
      out.backendName = name();
      out.active = false;
      out.generatingThisFrame = false;
      out.multiplier = 1;
      out.realFrames = realFrames_;
      out.presentedFrames = presentedFrames_;
      out.generatedFrames = 0;
      return out;
   }

private:
   std::uint64_t realFrames_ = 0;
   std::uint64_t presentedFrames_ = 0;
};

struct StreamlineApi {
   HMODULE module = nullptr;
   PFun_slInit *slInit = nullptr;
   PFun_slShutdown *slShutdown = nullptr;
   PFun_slIsFeatureSupported *slIsFeatureSupported = nullptr;
   PFun_slGetFeatureRequirements *slGetFeatureRequirements = nullptr;
   PFun_slGetFeatureFunction *slGetFeatureFunction = nullptr;
   PFun_slSetD3DDevice *slSetD3DDevice = nullptr;
   PFun_slUpgradeInterface *slUpgradeInterface = nullptr;
   PFun_slGetNativeInterface *slGetNativeInterface = nullptr;
   PFun_slGetNewFrameToken *slGetNewFrameToken = nullptr;
   PFun_slSetConstants *slSetConstants = nullptr;
   PFun_slSetTagForFrame *slSetTagForFrame = nullptr;
   PFun_slFreeResources *slFreeResources = nullptr;
   PFun_slEvaluateFeature *slEvaluateFeature = nullptr;

   PFun_slDLSSSetOptions *slDLSSSetOptions = nullptr;
   PFun_slDLSSGetState *slDLSSGetState = nullptr;
   PFun_slDLSSGSetOptions *slDLSSGSetOptions = nullptr;
   PFun_slDLSSGGetState *slDLSSGGetState = nullptr;
   PFun_slReflexSetOptions *slReflexSetOptions = nullptr;
   PFun_slReflexSleep *slReflexSleep = nullptr;
   PFun_slPCLSetMarker *slPCLSetMarker = nullptr;

   bool load(const std::filesystem::path &interposerPath, std::string *error)
   {
      unload();
      module = LoadLibraryW(interposerPath.c_str());
      if (module == nullptr) {
         if (error != nullptr) {
            char text[160]{};
            std::snprintf(text, sizeof(text), "LoadLibraryW(sl.interposer.dll) failed error=%lu",
               GetLastError());
            *error = text;
         }
         return false;
      }
      auto resolve = [&](auto &fn, const char *symbol) -> bool {
         fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(
            reinterpret_cast<void *>(GetProcAddress(module, symbol)));
         if (fn == nullptr && error != nullptr) {
            *error = std::string("sl.interposer.dll missing export ") + symbol;
         }
         return fn != nullptr;
      };
      const bool ok = resolve(slInit, "slInit")
         && resolve(slShutdown, "slShutdown")
         && resolve(slIsFeatureSupported, "slIsFeatureSupported")
         && resolve(slGetFeatureRequirements, "slGetFeatureRequirements")
         && resolve(slGetFeatureFunction, "slGetFeatureFunction")
         && resolve(slSetD3DDevice, "slSetD3DDevice")
         && resolve(slUpgradeInterface, "slUpgradeInterface")
         && resolve(slGetNativeInterface, "slGetNativeInterface")
         && resolve(slGetNewFrameToken, "slGetNewFrameToken")
         && resolve(slSetConstants, "slSetConstants")
         && resolve(slSetTagForFrame, "slSetTagForFrame")
         && resolve(slFreeResources, "slFreeResources")
         && resolve(slEvaluateFeature, "slEvaluateFeature");
      if (!ok) unload();
      return ok;
   }

   bool resolve_feature_functions(std::string *error)
   {
      auto get_fn = [&](sl::Feature feature, const char *symbol, auto &fn) -> bool {
         void *raw = nullptr;
         const sl::Result r = slGetFeatureFunction(feature, symbol, raw);
         if (r != sl::Result::eOk || raw == nullptr) {
            if (error != nullptr) {
               *error = std::string("slGetFeatureFunction(") + symbol + ") failed: " + sl_result_name(r);
            }
            return false;
         }
         fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(raw);
         return true;
      };
      return get_fn(sl::kFeatureDLSS_G, "slDLSSGSetOptions", slDLSSGSetOptions)
         && get_fn(sl::kFeatureDLSS_G, "slDLSSGGetState", slDLSSGGetState)
         && get_fn(sl::kFeatureReflex, "slReflexSetOptions", slReflexSetOptions)
         && get_fn(sl::kFeatureReflex, "slReflexSleep", slReflexSleep)
         && get_fn(sl::kFeaturePCL, "slPCLSetMarker", slPCLSetMarker);
   }

   bool resolve_dlss_functions()
   {
      void *rawSet = nullptr;
      void *rawGet = nullptr;
      if (slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSSetOptions", rawSet) != sl::Result::eOk
          || rawSet == nullptr) {
         return false;
      }
      if (slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSGetState", rawGet) != sl::Result::eOk
          || rawGet == nullptr) {
         return false;
      }
      slDLSSSetOptions = reinterpret_cast<PFun_slDLSSSetOptions *>(rawSet);
      slDLSSGetState = reinterpret_cast<PFun_slDLSSGetState *>(rawGet);
      return true;
   }

   void unload()
   {
      if (module != nullptr) {
         FreeLibrary(module);
         module = nullptr;
      }
      slInit = nullptr;
      slShutdown = nullptr;
      slIsFeatureSupported = nullptr;
      slGetFeatureRequirements = nullptr;
      slGetFeatureFunction = nullptr;
      slSetD3DDevice = nullptr;
      slUpgradeInterface = nullptr;
      slGetNativeInterface = nullptr;
      slGetNewFrameToken = nullptr;
      slSetConstants = nullptr;
      slSetTagForFrame = nullptr;
      slFreeResources = nullptr;
      slEvaluateFeature = nullptr;
      slDLSSSetOptions = nullptr;
      slDLSSGetState = nullptr;
      slDLSSGSetOptions = nullptr;
      slDLSSGGetState = nullptr;
      slReflexSetOptions = nullptr;
      slReflexSleep = nullptr;
      slPCLSetMarker = nullptr;
   }
};

constexpr std::uint8_t kDlssGFocusGatePattern[] = {
   0x48, 0x8b, 0x01, 0xff, 0x50, 0x18, 0x84, 0xc0, 0x0f, 0x85};
constexpr std::uint8_t kDlssGFocusGatePatchedPattern[] = {
   0x48, 0x8b, 0x01, 0xff, 0x50, 0x18, 0x84, 0xc0, 0x90, 0xe9};

std::size_t count_pattern(const std::uint8_t *image, std::size_t imageSize,
   const std::uint8_t *pattern, std::size_t patternSize, std::size_t *offset)
{
   std::size_t found = 0;
   std::size_t count = 0;
   if (image == nullptr || imageSize < patternSize) return 0;
   for (std::size_t at = 0; at + patternSize <= imageSize; ++at) {
      if (std::memcmp(image + at, pattern, patternSize) != 0) continue;
      found = at;
      if (++count > 1) return count;
      at += patternSize - 1;
   }
   if (offset != nullptr) *offset = found;
   return count;
}

// sl.dlss_g's `shouldInterpolate` calls the Streamline keyboard API's
// focus query and returns false when the foreground window does not belong to
// this process or its parent. The overlay is a click-through layered window
// above Roblox, so Roblox owns the foreground and DLSS-G silently runs the
// bypass path (copies the frame, generates zero). Patch only that plugin's
// focus branch to take the focused path. The pattern is tied to one plugin
// build; a mismatch fails closed instead of guessing at code bytes.
bool apply_dlssg_focus_patch(std::string *error)
{
   HMODULE module = GetModuleHandleW(L"sl.dlss_g.dll");
   if (module == nullptr) {
      if (error != nullptr) *error = "sl.dlss_g.dll is not loaded";
      return false;
   }
   const auto *base = reinterpret_cast<const std::uint8_t *>(module);
   const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0
       || dos->e_lfanew > 0x100000) {
      if (error != nullptr) *error = "sl.dlss_g.dll has no valid DOS header";
      return false;
   }
   const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE
       || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
      if (error != nullptr) *error = "sl.dlss_g.dll is not a PE32+ image";
      return false;
   }
   const std::size_t imageSize = nt->OptionalHeader.SizeOfImage;
   if (imageSize < 0x1000 || imageSize > 128u * 1024u * 1024u) {
      if (error != nullptr) *error = "sl.dlss_g.dll image size is out of range";
      return false;
   }

   std::size_t offset = 0;
   if (count_pattern(base, imageSize, kDlssGFocusGatePatchedPattern,
          sizeof(kDlssGFocusGatePatchedPattern), &offset) == 1) {
      return true;   // already patched in this loaded plugin
   }
   if (!find_dlssg_focus_gate_patch_offset(base, imageSize, &offset)) {
      if (error != nullptr) {
         *error = "sl.dlss_g.dll focus-gate pattern was not found exactly once";
      }
      return false;
   }
   std::uint8_t *branch = const_cast<std::uint8_t *>(base + offset);
   if (branch[0] != 0x0f || branch[1] != 0x85) {
      if (error != nullptr) *error = "sl.dlss_g.dll focus branch bytes changed";
      return false;
   }
   DWORD previous = 0;
   if (!VirtualProtect(branch, 2, PAGE_EXECUTE_READWRITE, &previous)) {
      if (error != nullptr) {
         *error = "VirtualProtect failed on sl.dlss_g.dll focus branch";
      }
      return false;
   }
   branch[0] = 0x90;   // nop
   branch[1] = 0xe9;   // jmp rel32, same displacement as the original jne
   DWORD restored = 0;
   (void)VirtualProtect(branch, 2, previous, &restored);
   FlushInstructionCache(GetCurrentProcess(), branch, 2);
   return true;
}

constexpr std::uint8_t kNvngxMfgGatePattern[] = {
   0x81, 0xfd, 0xb0, 0x01, 0x00, 0x00,
   0x0f, 0x8c, 0x9c, 0x00, 0x00, 0x00,
   0xbf, 0x05, 0x00, 0x00, 0x00};
constexpr std::uint8_t kNvngxMfgGatePatchedPattern[] = {
   0x81, 0xfd, 0xb0, 0x01, 0x00, 0x00,
   0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
   0xbf, 0x05, 0x00, 0x00, 0x00};
constexpr std::uint8_t kNvngxMfgValidatorPattern[] = {
   0x3d, 0xb0, 0x01, 0x00, 0x00, 0x0f, 0x93, 0xc0, 0x88, 0x47, 0x28};
constexpr std::uint8_t kNvngxMfgValidatorPatchedPattern[] = {
   0x3d, 0xb0, 0x01, 0x00, 0x00, 0xb0, 0x01, 0x90, 0x88, 0x47, 0x28};

bool should_force_nvngx_mfg(const DXGI_ADAPTER_DESC &desc, bool &explicitSetting)
{
   wchar_t value[32]{};
   const DWORD length = GetEnvironmentVariableW(L"PRISMSHADE_DLSSG_FORCE_MFG",
      value, static_cast<DWORD>(std::size(value)));
   if (length > 0 && length < std::size(value)) {
      const std::wstring setting = to_lower_copy(value);
      explicitSetting = true;
      return !(setting == L"0" || setting == L"off" || setting == L"false" || setting == L"no");
   }
   explicitSetting = false;
   const std::wstring name = to_lower_copy(desc.Description);
   return name.find(L"rtx 40") != std::wstring::npos;
}

// nvngx_dlssg has two Blackwell predicates: PopulateParameters gates
// DLSSG.MultiFrameCountMax (cmp arch, 0x1b0; jl max=1; else max=5), and
// EndpointCore::Create sets m_bMultiFrameSupported with cmp eax,0x1b0;
// setae al. Ada/RTX 40 canonicalises to 0x190 and fails both; its sm_89 SASS
// and PTX kernels are present. Patch both predicates only, leaving the backend
// arch value at 0x190 so model/kernel selection stays on the SM89 path.
bool apply_nvngx_mfg_patch(HMODULE module, std::string *error)
{
   if (module == nullptr) {
      if (error != nullptr) *error = "nvngx_dlssg.dll module is null";
      return false;
   }
   const auto *base = reinterpret_cast<const std::uint8_t *>(module);
   const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0
       || dos->e_lfanew > 0x100000) {
      if (error != nullptr) *error = "nvngx_dlssg.dll has no valid DOS header";
      return false;
   }
   const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE
       || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
      if (error != nullptr) *error = "nvngx_dlssg.dll is not a PE32+ image";
      return false;
   }
   const std::size_t imageSize = nt->OptionalHeader.SizeOfImage;
   if (imageSize < 0x1000 || imageSize > 128u * 1024u * 1024u) {
      if (error != nullptr) *error = "nvngx_dlssg.dll image size is out of range";
      return false;
   }
   std::size_t patchedAt = 0;
   if (count_pattern(base, imageSize, kNvngxMfgGatePatchedPattern,
          sizeof(kNvngxMfgGatePatchedPattern), &patchedAt) != 1) {
      std::size_t branchOffset = 0;
      if (!find_nvngx_mfg_gate_patch_offset(base, imageSize, &branchOffset)) {
         if (error != nullptr) {
            *error = "nvngx_dlssg.dll multi-frame architecture pattern was not found exactly once";
         }
         return false;
      }
      std::uint8_t *branch = const_cast<std::uint8_t *>(base + branchOffset);
      if (branch[0] != 0x0f || branch[1] != 0x8c) {
         if (error != nullptr) *error = "nvngx_dlssg.dll multi-frame branch bytes changed";
         return false;
      }
      DWORD previous = 0;
      if (!VirtualProtect(branch, 6, PAGE_EXECUTE_READWRITE, &previous)) {
         if (error != nullptr) {
            *error = "VirtualProtect failed on nvngx_dlssg.dll multi-frame branch";
         }
         return false;
      }
      std::memset(branch, 0x90, 6);
      DWORD restored = 0;
      (void)VirtualProtect(branch, 6, previous, &restored);
      FlushInstructionCache(GetCurrentProcess(), branch, 6);
   }
   // EndpointCore::Create sets m_bMultiFrameSupported with
   // `cmp eax, 0x1b0; setae al; mov [rdi+0x28], al`. The validator reads that
   // flag and rejects count/index >1 when it is zero. Force the flag true while
   // leaving the backend arch value (and SM=89 model selection) untouched.
   if (count_pattern(base, imageSize, kNvngxMfgValidatorPatchedPattern,
          sizeof(kNvngxMfgValidatorPatchedPattern), &patchedAt) != 1) {
      std::size_t validatorOffset = 0;
      if (count_pattern(base, imageSize, kNvngxMfgValidatorPattern,
             sizeof(kNvngxMfgValidatorPattern), &validatorOffset) != 1) {
         if (error != nullptr) {
            *error = "nvngx_dlssg.dll multi-frame validator pattern was not found exactly once";
         }
         return false;
      }
      std::uint8_t *validator = const_cast<std::uint8_t *>(base + validatorOffset + 5);
      if (validator[0] != 0x0f || validator[1] != 0x93 || validator[2] != 0xc0) {
         if (error != nullptr) *error = "nvngx_dlssg.dll multi-frame validator bytes changed";
         return false;
      }
      DWORD previous = 0;
      if (!VirtualProtect(validator, 3, PAGE_EXECUTE_READWRITE, &previous)) {
         if (error != nullptr) {
            *error = "VirtualProtect failed on nvngx_dlssg.dll multi-frame validator";
         }
         return false;
      }
      validator[0] = 0xb0;   // mov al, 1
      validator[1] = 0x01;
      validator[2] = 0x90;   // nop
      DWORD restored = 0;
      (void)VirtualProtect(validator, 3, previous, &restored);
      FlushInstructionCache(GetCurrentProcess(), validator, 3);
   }
   return true;
}

// Preload the NGX feature DLL before slInit so its patched capability query is
// what sl.dlss_g sees when it seeds ctx+0x460C during plugin startup.
bool preload_and_patch_nvngx_mfg(const std::filesystem::path &pluginDir,
   std::string *error)
{
   HMODULE module = GetModuleHandleW(L"nvngx_dlssg.dll");
   if (module == nullptr) {
      const std::filesystem::path path = pluginDir / L"nvngx_dlssg.dll";
      std::error_code ec;
      if (!std::filesystem::exists(path, ec)) {
         if (error != nullptr) *error = "nvngx_dlssg.dll is not present in " + pluginDir.u8string();
         return false;
      }
      module = LoadLibraryW(path.c_str());
      if (module == nullptr) {
         if (error != nullptr) {
            char text[128]{};
            std::snprintf(text, sizeof(text), "LoadLibraryW(nvngx_dlssg.dll) failed error=%lu",
               GetLastError());
            *error = text;
         }
         return false;
      }
   }
   return apply_nvngx_mfg_patch(module, error);
}

class DlssGBackend final : public IFrameGenBackend {
public:
   explicit DlssGBackend(std::filesystem::path pluginDirectory)
      : pluginDir_(std::move(pluginDirectory))
   {
   }

   ~DlssGBackend() override { shutdown(); }

   const char *name() const override { return "dlss-g"; }
   bool is_frame_gen() const override { return true; }
   bool dlaa_supported() const override { return dlaaSupported_; }

   bool initialize(IDXGIAdapter *adapter, std::string *reason) override
   {
      if (initialized_) return true;
      if (adapter == nullptr) {
         if (reason != nullptr) *reason = "missing DXGI adapter";
         return false;
      }
      if (pluginDir_.empty()) pluginDir_ = default_framegen_plugin_dir();
      const std::filesystem::path interposerPath = pluginDir_ / L"sl.interposer.dll";
      std::error_code ec;
      if (!std::filesystem::exists(interposerPath, ec)) {
         if (reason != nullptr) {
            *reason = "Streamline DLLs not found in " + pluginDir_.u8string();
         }
         return false;
      }
      DXGI_ADAPTER_DESC desc{};
      if (FAILED(adapter->GetDesc(&desc))) {
         if (reason != nullptr) *reason = "adapter GetDesc failed";
         return false;
      }

      std::string loadErr;
      if (!api_.load(interposerPath, &loadErr)) {
         if (reason != nullptr) *reason = loadErr;
         return false;
      }

      const std::wstring pluginDirWide = pluginDir_.wstring();
      const wchar_t *pluginPaths[] = {pluginDirWide.c_str()};
      const sl::Feature features[] = {
         sl::kFeatureDLSS, sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};

      sl::Preferences pref{};
      pref.showConsole = false;
      pref.logLevel = sl::LogLevel::eDefault;
      pref.pathsToPlugins = pluginPaths;
      pref.numPathsToPlugins = 1;
      pref.pathToLogsAndData = nullptr;
      pref.flags = sl::PreferenceFlags::eDisableCLStateTracking
         | sl::PreferenceFlags::eUseFrameBasedResourceTagging
         | sl::PreferenceFlags::eUseDXGIFactoryProxy;
      pref.featuresToLoad = features;
      pref.numFeaturesToLoad = static_cast<uint32_t>(std::size(features));
      pref.engine = sl::EngineType::eCustom;
      pref.engineVersion = "1.0.0";
      pref.projectId = "d4e8d2a1-7a5b-4a8e-9b2e-6d8c3a9f2c11";
      pref.renderAPI = sl::RenderAPI::eD3D12;

      bool mfgExplicit = false;
      const bool forceMfg = should_force_nvngx_mfg(desc, mfgExplicit);
      std::string mfgError;
      if (forceMfg) {
         if (preload_and_patch_nvngx_mfg(pluginDir_, &mfgError)) {
            mfgOverrideApplied_ = true;
         } else if (mfgExplicit) {
            if (reason != nullptr) *reason = "DLSS-G MFG override failed: " + mfgError;
            api_.unload();
            return false;
         }
      }

      const sl::Result initRes = api_.slInit(pref, sl::kSDKVersion);
      if (initRes != sl::Result::eOk) {
         if (reason != nullptr) {
            *reason = std::string("slInit failed: ") + sl_result_name(initRes);
         }
         api_.unload();
         return false;
      }
      slInitialized_ = true;

      sl::AdapterInfo adapterInfo{};
      adapterInfo.deviceLUID = reinterpret_cast<uint8_t *>(&desc.AdapterLuid);
      adapterInfo.deviceLUIDSizeInBytes = sizeof(LUID);
      const sl::Result supRes = api_.slIsFeatureSupported(sl::kFeatureDLSS_G, adapterInfo);
      if (supRes != sl::Result::eOk) {
         if (reason != nullptr) {
            *reason = std::string("DLSS-G unsupported on adapter: ") + sl_result_name(supRes);
         }
         shutdown();
         return false;
      }

      sl::FeatureRequirements reqs{};
      if (api_.slGetFeatureRequirements(sl::kFeatureDLSS_G, reqs) == sl::Result::eOk) {
         if ((reqs.flags & sl::FeatureRequirementFlags::eD3D12Supported) == 0) {
            if (reason != nullptr) *reason = "DLSS-G reports D3D12 unsupported";
            shutdown();
            return false;
         }
      }

      dlaaSupported_ = (api_.slIsFeatureSupported(sl::kFeatureDLSS, adapterInfo) == sl::Result::eOk);

      initialized_ = true;
      detail_ = dlaaSupported_ ? "supported+dlaa" : "supported";
      if (mfgOverrideApplied_) detail_ += "+mfg-force";
      return true;
   }

   bool create_device_and_swapchain(IDXGIAdapter *adapter, HWND window,
      UINT width, UINT height, DXGI_FORMAT format, UINT backBufferCount,
      Microsoft::WRL::ComPtr<ID3D12Device> &nativeDevice,
      Microsoft::WRL::ComPtr<ID3D12CommandQueue> &queue,
      Microsoft::WRL::ComPtr<IDXGISwapChain3> &swapchain,
      std::string *error) override
   {
      if (!initialized_) {
         if (error != nullptr) *error = "DlssGBackend not initialized";
         return false;
      }
      if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0,
             IID_PPV_ARGS(nativeDevice.ReleaseAndGetAddressOf())))) {
         if (error != nullptr) *error = "D3D12CreateDevice failed for Streamline";
         return false;
      }

      // Upgrade a proxy reference of the D3D12 device so Streamline hooks
      // CreateCommandQueue, while keeping nativeDevice for standard D3D12 calls.
      ID3D12Device *proxyDeviceRaw = nativeDevice.Get();
      proxyDeviceRaw->AddRef();
      void *proxyDevicePtr = proxyDeviceRaw;
      const sl::Result devUpRes = api_.slUpgradeInterface(&proxyDevicePtr);
      if (devUpRes != sl::Result::eOk || proxyDevicePtr == nullptr) {
         proxyDeviceRaw->Release();
         if (error != nullptr) {
            *error = std::string("slUpgradeInterface(ID3D12Device) failed: ") + sl_result_name(devUpRes);
         }
         return false;
      }
      proxyDevice_.Attach(static_cast<ID3D12Device *>(proxyDevicePtr));

      const sl::Result setDevRes = api_.slSetD3DDevice(nativeDevice.Get());
      if (setDevRes != sl::Result::eOk) {
         if (error != nullptr) {
            *error = std::string("slSetD3DDevice failed: ") + sl_result_name(setDevRes);
         }
         return false;
      }

      if (!api_.resolve_feature_functions(error)) {
         return false;
      }
      if (dlaaSupported_ && !api_.resolve_dlss_functions()) {
         dlaaSupported_ = false;
         detail_ = "supported";
      }
      {
         std::string focusError;
         if (!apply_dlssg_focus_patch(&focusError)) {
            if (error != nullptr) {
               *error = "DLSS-G focus gate bypass failed: " + focusError;
            }
            return false;
         }
      }

      const D3D12_COMMAND_QUEUE_DESC queueDesc{
         D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
      if (FAILED(proxyDevice_->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.ReleaseAndGetAddressOf())))) {
         if (error != nullptr) *error = "Streamline proxy CreateCommandQueue failed";
         return false;
      }
      nativeDevice_ = nativeDevice.Get();
      queue_ = queue;

      Microsoft::WRL::ComPtr<IDXGIFactory2> nativeFactory;
      if (!create_system_dxgi_factory2(nativeFactory, error)) {
         return false;
      }
      IDXGIFactory2 *proxyFactoryRaw = nativeFactory.Get();
      proxyFactoryRaw->AddRef();
      void *proxyFactoryPtr = proxyFactoryRaw;
      const sl::Result facUpRes = api_.slUpgradeInterface(&proxyFactoryPtr);
      if (facUpRes != sl::Result::eOk || proxyFactoryPtr == nullptr) {
         proxyFactoryRaw->Release();
         if (error != nullptr) {
            *error = std::string("slUpgradeInterface(IDXGIFactory2) failed: ") + sl_result_name(facUpRes);
         }
         return false;
      }
      proxyFactory_.Attach(static_cast<IDXGIFactory2 *>(proxyFactoryPtr));

      const bool tearing = factory_supports_tearing(nativeFactory.Get());
      // Streamline DLSS-G manages swapchain frame latency; do not call
      // SetMaximumFrameLatency while sl.dlss_g is loaded.
      if (!create_standard_d3d12_swapchain(proxyFactory_.Get(), queue.Get(), window, width, height,
             format, backBufferCount, false, tearing, swapchain, error)) {
         return false;
      }

      sl::ReflexOptions reflexOpts{};
      reflexOpts.mode = sl::ReflexMode::eLowLatencyWithBoost;
      reflexOpts.frameLimitUs = 0;
      (void)api_.slReflexSetOptions(reflexOpts);

      width_ = width;
      height_ = height;
      format_ = format;
      backBufferCount_ = backBufferCount;
      deviceReady_ = true;
      return true;
   }

   void before_resize() override
   {
      if (!deviceReady_) return;
      sl::DLSSGOptions off{};
      off.mode = sl::DLSSGMode::eOff;
      (void)api_.slDLSSGSetOptions(viewport_, off);
      (void)api_.slFreeResources(sl::kFeatureDLSS_G, viewport_);
      if (dlaaSupported_) {
         (void)api_.slFreeResources(sl::kFeatureDLSS, viewport_);
         (void)api_.slFreeResources(sl::kFeatureDLSS, dlaaViewport_);
      }
      dlssgOptsCached_ = false;
      presentDlssCached_ = false;
      standaloneDlssCached_ = false;
      active_ = false;
      generatingThisFrame_ = false;
      wasGenerating_ = false;
      staleColourStreak_ = 0;
      dlaaActiveThisFrame_ = false;
      standaloneDlaaActive_ = false;
      constantsSetThisFrame_ = false;
   }

   bool after_resize(UINT width, UINT height) override
   {
      width_ = width;
      height_ = height;
      if (deviceReady_ && api_.slReflexSetOptions != nullptr) {
         sl::ReflexOptions reflexOpts{};
         reflexOpts.mode = sl::ReflexMode::eLowLatencyWithBoost;
         reflexOpts.frameLimitUs = 0;
         (void)api_.slReflexSetOptions(reflexOpts);
      }
      consecutiveNoGen_ = 0;
      lastActualPresented_ = 1;
      return true;
   }

   bool prepare_present(const FrameGenFrameInput &input, bool &forceNoVsync) override
   {
      forceNoVsync = false;
      generatingThisFrame_ = false;
      dlaaActiveThisFrame_ = false;
      if (input.dlaaEnabled || !dlaaSupported_) {
         standaloneDlaaActive_ = false;
      }
      constantsSetThisFrame_ = false;
      currentToken_ = nullptr;
      if (!deviceReady_) return false;

      const uint32_t frameIdx = ++frameIndex_;
      if (api_.slGetNewFrameToken(currentToken_, &frameIdx) != sl::Result::eOk
          || currentToken_ == nullptr) {
         return false;
      }

      // Reflex markers are required by Streamline while DLSS-G is active.
      (void)api_.slPCLSetMarker(sl::PCLMarker::eSimulationStart, *currentToken_);
      (void)api_.slPCLSetMarker(sl::PCLMarker::eSimulationEnd, *currentToken_);
      (void)api_.slPCLSetMarker(sl::PCLMarker::eRenderSubmitStart, *currentToken_);

      const bool hasMotionInputs = input.hasDepth && !input.mvDebug
         && input.motionVectors != nullptr && input.depth != nullptr
         && input.currentCamera != nullptr && input.currentCamera->valid
         && input.mvFrame != nullptr;
      // Avoid hard-toggling DLSS-G eOn->eOff->eOn on a transient single
      // duplicate frame (!newColour), which resets optical flow and causes
      // black frame flashes. Only pause after >2 consecutive stale frames.
      if (input.newColour) {
         staleColourStreak_ = 0;
      } else if (staleColourStreak_ < 100u) {
         ++staleColourStreak_;
      }
      const bool colourLive = input.newColour || (wasGenerating_ && staleColourStreak_ <= 2u);
      const bool canGenerate = input.frameGenEnabled && colourLive && !input.menuOpen
         && hasMotionInputs;
      const bool canDlaa = dlaaSupported_
         && (input.upscaleMode != UpscaleMode::Off || input.dlaaEnabled)
         && input.colour != nullptr && hasMotionInputs;

      sl::Constants constants{};
      const bool constantsValid = (canGenerate || canDlaa) && build_streamline_constants(
         *input.currentCamera,
         input.previousCamera != nullptr ? *input.previousCamera : *input.currentCamera,
         input.hasPreviousCamera,
         input.mvFrame->reset,
         constants);

      if (constantsValid) {
         constantsSetThisFrame_ =
            (api_.slSetConstants(constants, *currentToken_, viewport_) == sl::Result::eOk);
      }

      const bool dlssgValid = canGenerate && constantsSetThisFrame_;
      if (dlssgValid) {
         sl::Extent fullExtent{0, 0, input.width, input.height};
         sl::Resource depthRes(sl::ResourceType::eTex2d, input.depth,
            static_cast<uint32_t>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
         sl::Resource mvRes(sl::ResourceType::eTex2d, input.motionVectors,
            static_cast<uint32_t>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));

         const sl::ResourceTag tags[2] = {
            sl::ResourceTag(&depthRes, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &fullExtent),
            sl::ResourceTag(&mvRes, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &fullExtent),
         };
         (void)api_.slSetTagForFrame(*currentToken_, viewport_, tags, 2, nullptr);
      }

      const uint32_t requestedGen = input.numFramesToGenerate > 0 ? input.numFramesToGenerate : 1u;
      const uint32_t maxGen = maxFramesToGenerate_ > 0 ? maxFramesToGenerate_ : 1u;
      const uint32_t clampedGen = requestedGen < maxGen ? requestedGen : maxGen;
      const sl::DLSSGMode targetDlssgMode = dlssgValid ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
      sl::Result optRes = sl::Result::eOk;
      if (!dlssgOptsCached_ || lastDlssgMode_ != targetDlssgMode || lastDlssgNumGen_ != clampedGen
          || lastDlssgW_ != input.width || lastDlssgH_ != input.height) {
         sl::DLSSGOptions opts{};
         opts.mode = targetDlssgMode;
         opts.numFramesToGenerate = clampedGen;
         opts.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
         opts.numBackBuffers = backBufferCount_;
         opts.mvecDepthWidth = input.width;
         opts.mvecDepthHeight = input.height;
         opts.colorWidth = input.width;
         opts.colorHeight = input.height;
         opts.colorBufferFormat = static_cast<uint32_t>(format_);
         opts.mvecBufferFormat = static_cast<uint32_t>(DXGI_FORMAT_R16G16_FLOAT);
         opts.depthBufferFormat = static_cast<uint32_t>(DXGI_FORMAT_R32_FLOAT);
         optRes = api_.slDLSSGSetOptions(viewport_, opts);
         if (optRes == sl::Result::eOk) {
            dlssgOptsCached_ = true;
            lastDlssgMode_ = targetDlssgMode;
            lastDlssgNumGen_ = clampedGen;
            lastDlssgW_ = input.width;
            lastDlssgH_ = input.height;
         }
      }
      (void)api_.slPCLSetMarker(sl::PCLMarker::eRenderSubmitEnd, *currentToken_);
      (void)api_.slPCLSetMarker(sl::PCLMarker::ePresentStart, *currentToken_);

      if (dlssgValid && optRes == sl::Result::eOk) {
         generatingThisFrame_ = true;
         wasGenerating_ = true;
         currentNumToGenerate_ = clampedGen;
         active_ = true;
         // Always present with syncInterval=0 while DLSS-G is active so DXGI
         // VSync on 60Hz displays doesn't cap generated frames back down to 1x;
         // Streamline/Reflex handles frame pacing internally.
         forceNoVsync = true;
         return true;
      }
      generatingThisFrame_ = false;
      wasGenerating_ = false;
      consecutiveNoGen_ = 0;
      return false;
   }

   bool evaluate_dlaa(ID3D12GraphicsCommandList *list, const FrameGenFrameInput &input,
      ID3D12Resource *outputUavTex) override
   {
      dlaaActiveThisFrame_ = false;
      const UpscaleMode mode = input.upscaleMode != UpscaleMode::Off
         ? input.upscaleMode
         : (input.dlaaEnabled ? UpscaleMode::NativeAA : UpscaleMode::Off);
      if (!deviceReady_ || !dlaaSupported_ || mode == UpscaleMode::Off || !constantsSetThisFrame_
          || currentToken_ == nullptr || list == nullptr || outputUavTex == nullptr
          || api_.slDLSSSetOptions == nullptr || api_.slEvaluateFeature == nullptr
          || input.mvDebug || !input.hasDepth || input.colour == nullptr
          || input.depth == nullptr || input.motionVectors == nullptr
          || input.width == 0 || input.height == 0) {
         return false;
      }

      const UINT renderW = input.renderWidth > 0 ? input.renderWidth : input.width;
      const UINT renderH = input.renderHeight > 0 ? input.renderHeight : input.height;
      const UINT outW = input.outputWidth > 0 ? input.outputWidth : input.width;
      const UINT outH = input.outputHeight > 0 ? input.outputHeight : input.height;

      const sl::DLSSMode slMode = to_sl_dlss_mode(mode);
      if (!ensure_dlss_options(viewport_, slMode, outW, outH,
             presentDlssCached_, presentDlssMode_, presentDlssOutW_, presentDlssOutH_)) {
         return false;
      }

      sl::Extent renderExtent{0, 0, renderW, renderH};
      sl::Extent outExtent{0, 0, outW, outH};
      sl::Extent fullExtent{0, 0, input.width, input.height};
      sl::Resource colourIn(sl::ResourceType::eTex2d, input.colour,
         static_cast<uint32_t>(D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE));
      sl::Resource colourOut(sl::ResourceType::eTex2d, outputUavTex,
         static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
      sl::Resource depthRes(sl::ResourceType::eTex2d, input.depth,
         static_cast<uint32_t>(D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE));
      sl::Resource mvRes(sl::ResourceType::eTex2d, input.motionVectors,
         static_cast<uint32_t>(D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE));

      const sl::ResourceTag dlssTags[4] = {
         sl::ResourceTag(&colourIn, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent),
         sl::ResourceTag(&colourOut, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eOnlyValidNow, &outExtent),
         sl::ResourceTag(&depthRes, sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent),
         sl::ResourceTag(&mvRes, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent),
      };
      if (api_.slSetTagForFrame(*currentToken_, viewport_, dlssTags, 4, list) != sl::Result::eOk) {
         return false;
      }

      const sl::BaseStructure *inputs[] = {&viewport_};
      const sl::Result evalRes = api_.slEvaluateFeature(sl::kFeatureDLSS, *currentToken_, inputs, 1, list);
      if (evalRes != sl::Result::eOk) {
         return false;
      }

      // Restore DLSS-G's eValidUntilPresent depth/MV tags if DLSS-G is also running this frame,
      // because the eOnlyValidNow tags above were scoped to the DLAA command list evaluation.
      if (generatingThisFrame_) {
         sl::Resource depthPsr(sl::ResourceType::eTex2d, input.depth,
            static_cast<uint32_t>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
         sl::Resource mvPsr(sl::ResourceType::eTex2d, input.motionVectors,
            static_cast<uint32_t>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
         const sl::ResourceTag fgTags[2] = {
            sl::ResourceTag(&depthPsr, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &fullExtent),
            sl::ResourceTag(&mvPsr, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &fullExtent),
         };
         (void)api_.slSetTagForFrame(*currentToken_, viewport_, fgTags, 2, nullptr);
      }

      dlaaActiveThisFrame_ = true;
      return true;
   }

   bool evaluate_dlaa_standalone(ID3D12GraphicsCommandList *list, const FrameGenFrameInput &input,
      ID3D12Resource *outputUavTex) override
   {
      dlaaActiveThisFrame_ = false;
      const UpscaleMode mode = input.upscaleMode != UpscaleMode::Off
         ? input.upscaleMode
         : (input.dlaaEnabled ? UpscaleMode::NativeAA : UpscaleMode::Off);
      if (!deviceReady_ || !dlaaSupported_ || mode == UpscaleMode::Off
          || list == nullptr || outputUavTex == nullptr
          || api_.slDLSSSetOptions == nullptr || api_.slEvaluateFeature == nullptr
          || input.mvDebug || !input.hasDepth || input.colour == nullptr
          || input.depth == nullptr || input.motionVectors == nullptr
          || input.currentCamera == nullptr || !input.currentCamera->valid
          || input.mvFrame == nullptr || input.width == 0 || input.height == 0) {
         return false;
      }

      const UINT renderW = input.renderWidth > 0 ? input.renderWidth : input.width;
      const UINT renderH = input.renderHeight > 0 ? input.renderHeight : input.height;
      const UINT outW = input.outputWidth > 0 ? input.outputWidth : input.width;
      const UINT outH = input.outputHeight > 0 ? input.outputHeight : input.height;

      const uint32_t frameIdx = ++frameIndex_;
      sl::FrameToken *token = nullptr;
      if (api_.slGetNewFrameToken(token, &frameIdx) != sl::Result::eOk || token == nullptr) {
         return false;
      }

      sl::Constants constants{};
      if (!build_streamline_constants(
             *input.currentCamera,
             input.previousCamera != nullptr ? *input.previousCamera : *input.currentCamera,
             input.hasPreviousCamera,
             input.mvFrame->reset,
             constants)) {
         return false;
      }
      if (api_.slSetConstants(constants, *token, dlaaViewport_) != sl::Result::eOk) {
         return false;
      }

      const sl::DLSSMode slMode = to_sl_dlss_mode(mode);
      if (!ensure_dlss_options(dlaaViewport_, slMode, outW, outH,
             standaloneDlssCached_, standaloneDlssMode_, standaloneDlssOutW_, standaloneDlssOutH_)) {
         return false;
      }

      sl::Extent renderExtent{0, 0, renderW, renderH};
      sl::Extent outExtent{0, 0, outW, outH};
      sl::Resource colourIn(sl::ResourceType::eTex2d, input.colour,
         static_cast<uint32_t>(D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE));
      sl::Resource colourOut(sl::ResourceType::eTex2d, outputUavTex,
         static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
      sl::Resource depthRes(sl::ResourceType::eTex2d, input.depth,
         static_cast<uint32_t>(D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE));
      sl::Resource mvRes(sl::ResourceType::eTex2d, input.motionVectors,
         static_cast<uint32_t>(D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE));

      const sl::ResourceTag dlssTags[4] = {
         sl::ResourceTag(&colourIn, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent),
         sl::ResourceTag(&colourOut, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eOnlyValidNow, &outExtent),
         sl::ResourceTag(&depthRes, sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent),
         sl::ResourceTag(&mvRes, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent),
      };
      if (api_.slSetTagForFrame(*token, dlaaViewport_, dlssTags, 4, list) != sl::Result::eOk) {
         return false;
      }

      const sl::BaseStructure *inputs[] = {&dlaaViewport_};
      const bool ran = (api_.slEvaluateFeature(sl::kFeatureDLSS, *token, inputs, 1, list) == sl::Result::eOk);
      standaloneDlaaActive_ = ran;
      return ran;
   }

   void after_present(HRESULT presentResult) override
   {
      if (deviceReady_ && currentToken_ != nullptr) {
         (void)api_.slPCLSetMarker(sl::PCLMarker::ePresentEnd, *currentToken_);
         currentToken_ = nullptr;
      }
      if (!SUCCEEDED(presentResult)) return;
      ++realFrames_;

      if (deviceReady_) {
         sl::DLSSGState state{};
         if (api_.slDLSSGGetState(viewport_, state, nullptr) == sl::Result::eOk) {
            lastStatus_ = static_cast<std::uint32_t>(state.status);
            maxFramesToGenerate_ = state.numFramesToGenerateMax;
            vsyncSupported_ = state.bIsVsyncSupportAvailable == sl::Boolean::eTrue;
            inputsCompletionFence_ = static_cast<ID3D12Fence *>(state.inputsProcessingCompletionFence);
            inputsCompletionValue_ = state.lastPresentInputsProcessingCompletionFenceValue;
            const std::uint32_t presented = state.numFramesActuallyPresented > 0
               ? state.numFramesActuallyPresented : 1u;
            lastActualPresented_ = presented;
            presentedFrames_ += presented;
            if (presented > 1u) {
               generatedFrames_ += (presented - 1u);
               consecutiveNoGen_ = 0;
            } else if (generatingThisFrame_) {
               if (consecutiveNoGen_ < 100u) ++consecutiveNoGen_;
            }
            if (state.status != sl::DLSSGStatus::eOk) {
               generatingThisFrame_ = false;
            } else if (generatingThisFrame_ && consecutiveNoGen_ >= 4u) {
               // DLSS-G accepted options but silently bypassed interpolation
               // (e.g. driver/HAGS/DWM suppression); stop reporting active gen.
               generatingThisFrame_ = false;
            }
            return;
         }
      }
      ++presentedFrames_;
   }

   bool inputs_completion_fence(ID3D12Fence *&fence, std::uint64_t &value) const override
   {
      if (inputsCompletionFence_ != nullptr && inputsCompletionValue_ != 0) {
         fence = inputsCompletionFence_;
         value = inputsCompletionValue_;
         return true;
      }
      fence = nullptr;
      value = 0;
      return false;
   }

   void shutdown() override
   {
      if (deviceReady_) {
         before_resize();
         deviceReady_ = false;
      }
      queue_.Reset();
      nativeDevice_ = nullptr;
      proxyFactory_.Reset();
      proxyDevice_.Reset();
      if (slInitialized_ && api_.slShutdown != nullptr) {
         (void)api_.slShutdown();
         slInitialized_ = false;
      }
      api_.unload();
      initialized_ = false;
      active_ = false;
      generatingThisFrame_ = false;
      dlaaSupported_ = false;
      dlaaActiveThisFrame_ = false;
      standaloneDlaaActive_ = false;
      constantsSetThisFrame_ = false;
      mfgOverrideApplied_ = false;
      currentToken_ = nullptr;
   }

   FrameGenTelemetry telemetry() const override
   {
      FrameGenTelemetry out{};
      out.backendName = name();
      out.active = active_;
      out.generatingThisFrame = generatingThisFrame_;
      out.dlaaSupported = dlaaSupported_;
      out.dlaaActiveThisFrame = dlaaActiveThisFrame_ || standaloneDlaaActive_;
      out.multiplier = generatingThisFrame_
         ? (lastActualPresented_ > 1u ? lastActualPresented_ : (currentNumToGenerate_ + 1u))
         : 1u;
      out.maxFramesToGenerate = maxFramesToGenerate_;
      out.lastStatus = lastStatus_;
      out.realFrames = realFrames_;
      out.presentedFrames = presentedFrames_;
      out.generatedFrames = generatedFrames_;
      out.detail = detail_;
      return out;
   }

private:
   void drain_gpu_queue()
   {
      if (nativeDevice_ == nullptr || !queue_) return;
      Microsoft::WRL::ComPtr<ID3D12Fence> fence;
      if (FAILED(nativeDevice_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) return;
      HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      if (ev == nullptr) return;
      if (SUCCEEDED(queue_->Signal(fence.Get(), 1))) {
         if (fence->GetCompletedValue() < 1) {
            if (SUCCEEDED(fence->SetEventOnCompletion(1, ev))) {
               WaitForSingleObject(ev, 2000);
            }
         }
      }
      CloseHandle(ev);
   }

   bool ensure_dlss_options(sl::ViewportHandle vp, sl::DLSSMode slMode, UINT outW, UINT outH,
      bool &cached, sl::DLSSMode &lastMode, UINT &lastOutW, UINT &lastOutH)
   {
      if (cached && lastMode == slMode && lastOutW == outW && lastOutH == outH) {
         return true;
      }
      if (cached) {
         // Free the previous DLSS mode/resolution's NGX model/scratch VRAM before
         // switching modes so repeated mode changes never accumulate gigabytes of VRAM.
         drain_gpu_queue();
         (void)api_.slFreeResources(sl::kFeatureDLSS, vp);
         cached = false;
      }
      sl::DLSSOptions dlssOpts{};
      dlssOpts.mode = slMode;
      dlssOpts.outputWidth = outW;
      dlssOpts.outputHeight = outH;
      dlssOpts.colorBuffersHDR = sl::Boolean::eFalse;
      dlssOpts.useAutoExposure = sl::Boolean::eTrue;
      dlssOpts.dlaaPreset = sl::DLSSPreset::ePresetK;
      dlssOpts.qualityPreset = sl::DLSSPreset::ePresetK;
      dlssOpts.balancedPreset = sl::DLSSPreset::ePresetK;
      dlssOpts.performancePreset = sl::DLSSPreset::ePresetM;
      dlssOpts.ultraPerformancePreset = sl::DLSSPreset::ePresetL;
      if (api_.slDLSSSetOptions(vp, dlssOpts) != sl::Result::eOk) {
         return false;
      }
      cached = true;
      lastMode = slMode;
      lastOutW = outW;
      lastOutH = outH;
      return true;
   }

   static sl::DLSSMode to_sl_dlss_mode(UpscaleMode mode)
   {
      switch (mode) {
         case UpscaleMode::Quality: return sl::DLSSMode::eMaxQuality;
         case UpscaleMode::Balanced: return sl::DLSSMode::eBalanced;
         case UpscaleMode::Performance: return sl::DLSSMode::eMaxPerformance;
         case UpscaleMode::UltraPerformance: return sl::DLSSMode::eUltraPerformance;
         case UpscaleMode::Supersample: return sl::DLSSMode::eMaxQuality;
         case UpscaleMode::NativeAA: return sl::DLSSMode::eDLAA;
         case UpscaleMode::Off:
         default: return sl::DLSSMode::eOff;
      }
   }

   std::filesystem::path pluginDir_;
   StreamlineApi api_{};
   ID3D12Device *nativeDevice_ = nullptr;
   Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
   Microsoft::WRL::ComPtr<ID3D12Device> proxyDevice_;
   Microsoft::WRL::ComPtr<IDXGIFactory2> proxyFactory_;
   sl::ViewportHandle viewport_{0};
   sl::ViewportHandle dlaaViewport_{1};
   bool dlssgOptsCached_ = false;
   sl::DLSSGMode lastDlssgMode_ = sl::DLSSGMode::eOff;
   std::uint32_t lastDlssgNumGen_ = 0;
   UINT lastDlssgW_ = 0;
   UINT lastDlssgH_ = 0;
   bool presentDlssCached_ = false;
   sl::DLSSMode presentDlssMode_ = sl::DLSSMode::eOff;
   UINT presentDlssOutW_ = 0;
   UINT presentDlssOutH_ = 0;
   bool standaloneDlssCached_ = false;
   sl::DLSSMode standaloneDlssMode_ = sl::DLSSMode::eOff;
   UINT standaloneDlssOutW_ = 0;
   UINT standaloneDlssOutH_ = 0;
   sl::FrameToken *currentToken_ = nullptr;
   uint32_t frameIndex_ = 0;
   UINT width_ = 0;
   UINT height_ = 0;
   DXGI_FORMAT format_ = DXGI_FORMAT_R8G8B8A8_UNORM;
   UINT backBufferCount_ = 3;
   bool initialized_ = false;
   bool slInitialized_ = false;
   bool deviceReady_ = false;
   bool active_ = false;
   bool generatingThisFrame_ = false;
   bool wasGenerating_ = false;
   std::uint32_t staleColourStreak_ = 0;
   bool dlaaSupported_ = false;
   bool dlaaActiveThisFrame_ = false;
   bool standaloneDlaaActive_ = false;
   bool constantsSetThisFrame_ = false;
   bool mfgOverrideApplied_ = false;
   bool vsyncSupported_ = false;
   std::uint32_t maxFramesToGenerate_ = 0;
   std::uint32_t currentNumToGenerate_ = 1;
   std::uint32_t lastActualPresented_ = 1;
   std::uint32_t consecutiveNoGen_ = 0;
   std::uint32_t lastStatus_ = 0;
   std::uint64_t realFrames_ = 0;
   std::uint64_t presentedFrames_ = 0;
   std::uint64_t generatedFrames_ = 0;
   ID3D12Fence *inputsCompletionFence_ = nullptr;
   std::uint64_t inputsCompletionValue_ = 0;
   std::string detail_;
};

struct FidelityFxApi {
   HMODULE module = nullptr;
   PfnFfxCreateContext ffxCreateContext = nullptr;
   PfnFfxDestroyContext ffxDestroyContext = nullptr;
   PfnFfxConfigure ffxConfigure = nullptr;
   PfnFfxQuery ffxQuery = nullptr;
   PfnFfxDispatch ffxDispatch = nullptr;

   bool load(const std::filesystem::path &loaderPath, std::string *error)
   {
      unload();
      // LOAD_WITH_ALTERED_SEARCH_PATH ensures amd_fidelityfx_loader_dx12.dll
      // finds amd_fidelityfx_framegeneration_dx12.dll right beside it.
      module = LoadLibraryExW(loaderPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
      if (module == nullptr) {
         if (error != nullptr) {
            char text[192]{};
            std::snprintf(text, sizeof(text),
               "LoadLibraryExW(amd_fidelityfx_loader_dx12.dll) failed error=%lu",
               GetLastError());
            *error = text;
         }
         return false;
      }
      auto resolve = [&](auto &fn, const char *symbol) -> bool {
         fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(
            reinterpret_cast<void *>(GetProcAddress(module, symbol)));
         if (fn == nullptr && error != nullptr) {
            *error = std::string("amd_fidelityfx_loader_dx12.dll missing export ") + symbol;
         }
         return fn != nullptr;
      };
      const bool ok = resolve(ffxCreateContext, "ffxCreateContext")
         && resolve(ffxDestroyContext, "ffxDestroyContext")
         && resolve(ffxConfigure, "ffxConfigure")
         && resolve(ffxQuery, "ffxQuery")
         && resolve(ffxDispatch, "ffxDispatch");
      if (!ok) unload();
      return ok;
   }

   void unload()
   {
      if (module != nullptr) {
         FreeLibrary(module);
         module = nullptr;
      }
      ffxCreateContext = nullptr;
      ffxDestroyContext = nullptr;
      ffxConfigure = nullptr;
      ffxQuery = nullptr;
      ffxDispatch = nullptr;
   }
};

class Fsr31Backend final : public IFrameGenBackend {
public:
   explicit Fsr31Backend(std::filesystem::path pluginDirectory)
      : pluginDir_(std::move(pluginDirectory))
   {
   }

   ~Fsr31Backend() override { shutdown(); }

   const char *name() const override { return "fsr-3.1"; }
   bool is_frame_gen() const override { return true; }
   bool dlaa_supported() const override { return upscaleContext_ != nullptr; }

   bool initialize(IDXGIAdapter *adapter, std::string *reason) override
   {
      if (initialized_) return true;
      if (adapter == nullptr) {
         if (reason != nullptr) *reason = "missing DXGI adapter";
         return false;
      }
      if (pluginDir_.empty()) pluginDir_ = default_framegen_plugin_dir();
      const std::filesystem::path loaderPath = pluginDir_ / L"amd_fidelityfx_loader_dx12.dll";
      const std::filesystem::path fgDllPath = pluginDir_ / L"amd_fidelityfx_framegeneration_dx12.dll";
      const std::filesystem::path upscaleDllPath = pluginDir_ / L"amd_fidelityfx_upscaler_dx12.dll";
      std::error_code ec;
      if (!std::filesystem::exists(loaderPath, ec) || !std::filesystem::exists(fgDllPath, ec)) {
         if (reason != nullptr) {
            *reason = "FidelityFX FSR 3.1 DLLs not found in " + pluginDir_.u8string();
         }
         return false;
      }
      upscalerAvailable_ = std::filesystem::exists(upscaleDllPath, ec);
      std::string loadErr;
      if (!api_.load(loaderPath, &loadErr)) {
         if (reason != nullptr) *reason = loadErr;
         return false;
      }
      QueryPerformanceFrequency(&qpcFreq_);
      initialized_ = true;
      detail_ = upscalerAvailable_ ? "supported+nativeaa" : "supported";
      return true;
   }

   bool create_device_and_swapchain(IDXGIAdapter *adapter, HWND window,
      UINT width, UINT height, DXGI_FORMAT format, UINT backBufferCount,
      Microsoft::WRL::ComPtr<ID3D12Device> &nativeDevice,
      Microsoft::WRL::ComPtr<ID3D12CommandQueue> &queue,
      Microsoft::WRL::ComPtr<IDXGISwapChain3> &swapchain,
      std::string *error) override
   {
      if (!initialized_) {
         if (error != nullptr) *error = "Fsr31Backend not initialized";
         return false;
      }
      if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0,
             IID_PPV_ARGS(nativeDevice.ReleaseAndGetAddressOf())))) {
         if (error != nullptr) *error = "D3D12CreateDevice failed for FSR 3.1";
         return false;
      }
      const D3D12_COMMAND_QUEUE_DESC queueDesc{
         D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
      if (FAILED(nativeDevice->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.ReleaseAndGetAddressOf())))) {
         if (error != nullptr) *error = "CreateCommandQueue failed for FSR 3.1";
         return false;
      }
      Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
      if (!create_system_dxgi_factory2(factory, error)) {
         return false;
      }

      const bool tearing = factory_supports_tearing(factory.Get());
      DXGI_SWAP_CHAIN_DESC1 scDesc{};
      scDesc.Width = width;
      scDesc.Height = height;
      scDesc.Format = format;
      scDesc.Stereo = FALSE;
      scDesc.SampleDesc.Count = 1;
      scDesc.SampleDesc.Quality = 0;
      scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
      scDesc.BufferCount = backBufferCount;
      scDesc.Scaling = DXGI_SCALING_STRETCH;
      scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
      scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
      scDesc.Flags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;

      ffxCreateContextDescFrameGenerationSwapChainVersionDX12 verDesc{};
      verDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
      verDesc.header.pNext = nullptr;
      verDesc.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;

      IDXGISwapChain4 *rawSwapChain4 = nullptr;
      ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 scCreate{};
      scCreate.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
      scCreate.header.pNext = &verDesc.header;
      scCreate.swapchain = &rawSwapChain4;
      scCreate.hwnd = window;
      scCreate.desc = &scDesc;
      scCreate.fullscreenDesc = nullptr;
      scCreate.dxgiFactory = factory.Get();
      scCreate.gameQueue = queue.Get();

      const ffxReturnCode_t scRes = api_.ffxCreateContext(&swapChainContext_, &scCreate.header, nullptr);
      if (scRes != FFX_API_RETURN_OK || rawSwapChain4 == nullptr) {
         if (error != nullptr) {
            char text[128]{};
            std::snprintf(text, sizeof(text), "FFX swapchain context creation failed code=%u", scRes);
            *error = text;
         }
         return false;
      }
      swapChain4_.Attach(rawSwapChain4);
      if (FAILED(swapChain4_.As(&swapchain))) {
         if (error != nullptr) *error = "FFX swapchain did not expose IDXGISwapChain3";
         return false;
      }
      (void)factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);

      device_ = nativeDevice.Get();
      queue_ = queue;
      width_ = width;
      height_ = height;
      format_ = format;
      if (!create_fg_context(error)) {
         return false;
      }
      if (upscalerAvailable_) {
         (void)create_upscale_context();
      }
      deviceReady_ = true;
      return true;
   }

   void before_resize() override
   {
      if (!deviceReady_ || fgContext_ == nullptr) return;
      configure_fg(false, 0);
      if (swapChainContext_ != nullptr) {
         ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 waitDesc{};
         waitDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
         waitDesc.header.pNext = nullptr;
         (void)api_.ffxDispatch(&swapChainContext_, &waitDesc.header);
      }
      if (upscaleContext_ != nullptr) {
         drain_gpu_queue();
         (void)api_.ffxDestroyContext(&upscaleContext_, nullptr);
         upscaleContext_ = nullptr;
         upscaleMaxRenderW_ = 0;
         upscaleMaxRenderH_ = 0;
         upscaleMaxOutW_ = 0;
         upscaleMaxOutH_ = 0;
      }
      (void)api_.ffxDestroyContext(&fgContext_, nullptr);
      fgContext_ = nullptr;
      active_ = false;
      generatingThisFrame_ = false;
      wasGenerating_ = false;
      staleColourStreak_ = 0;
      dlaaActiveThisFrame_ = false;
      standaloneDlaaActive_ = false;
   }

   bool after_resize(UINT width, UINT height) override
   {
      if (!deviceReady_) return false;
      width_ = width;
      height_ = height;
      std::string err;
      if (!create_fg_context(&err)) return false;
      if (upscalerAvailable_) {
         (void)create_upscale_context();
      }
      return true;
   }

   bool prepare_present(const FrameGenFrameInput &input, bool &forceNoVsync) override
   {
      forceNoVsync = false;
      generatingThisFrame_ = false;
      dlaaActiveThisFrame_ = false;
      if (input.dlaaEnabled || upscaleContext_ == nullptr) {
         standaloneDlaaActive_ = false;
      }
      if (!deviceReady_ || fgContext_ == nullptr) return false;

      if (input.newColour) {
         staleColourStreak_ = 0;
      } else if (staleColourStreak_ < 100u) {
         ++staleColourStreak_;
      }
      const bool colourLive = input.newColour || (wasGenerating_ && staleColourStreak_ <= 2u);
      const bool canGenerate = input.frameGenEnabled && colourLive && input.hasDepth
         && !input.mvDebug && !input.menuOpen
         && input.motionVectors != nullptr && input.depth != nullptr
         && input.currentCamera != nullptr && input.currentCamera->valid
         && input.mvFrame != nullptr;
      generatingThisFrame_ = canGenerate;
      wasGenerating_ = canGenerate;
      if (canGenerate) {
         active_ = true;
         forceNoVsync = true;
      }
      // FSR 3.1 PrepareV2 records directly on the open command list in
      // record_pre_present() with allowAsyncWorkloads=false, so inputs can
      // return to COMMON at the end of that same command list.
      return false;
   }

   void record_pre_present(ID3D12GraphicsCommandList *commandList, const FrameGenFrameInput &input) override
   {
      if (!deviceReady_ || fgContext_ == nullptr || commandList == nullptr) return;

      const uint64_t id = ++frameId_;
      if (!generatingThisFrame_) {
         configure_fg(false, id);
         return;
      }

      LARGE_INTEGER now{};
      QueryPerformanceCounter(&now);
      float deltaMs = 16.6667f;
      if (lastQpc_.QuadPart != 0 && qpcFreq_.QuadPart != 0) {
         const double elapsed = static_cast<double>(now.QuadPart - lastQpc_.QuadPart) * 1000.0
            / static_cast<double>(qpcFreq_.QuadPart);
         deltaMs = static_cast<float>(std::clamp(elapsed, 1.0, 100.0));
      }
      lastQpc_ = now;
      lastReset_.store(input.mvFrame->reset, std::memory_order_release);

      ffxDispatchDescFrameGenerationPrepareV2 prep{};
      prep.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
      prep.header.pNext = nullptr;
      prep.frameID = id;
      prep.flags = 0;
      prep.commandList = commandList;
      prep.renderSize = {input.width, input.height};
      prep.jitterOffset = {0.0f, 0.0f};
      // MSMotionVectors writes UV-space prevUV - currUV; FSR 3.1 multiplies by
      // motionVectorScale to convert to pixel space.
      prep.motionVectorScale = {static_cast<float>(input.width), static_cast<float>(input.height)};
      prep.frameTimeDelta = deltaMs;
      prep.reset = input.mvFrame->reset;
      prep.cameraNear = input.currentCamera->input.near_plane;
      prep.cameraFar = 100000.0f;
      prep.cameraFovAngleVertical = input.currentCamera->input.vertical_fov_radians;
      prep.viewSpaceToMetersFactor = 0.28f;
      prep.depth = ffxApiGetResourceDX12(input.depth, FFX_API_RESOURCE_STATE_PIXEL_READ);
      prep.motionVectors = ffxApiGetResourceDX12(input.motionVectors, FFX_API_RESOURCE_STATE_PIXEL_READ);
      prep.cameraPosition[0] = input.currentCamera->position[0];
      prep.cameraPosition[1] = input.currentCamera->position[1];
      prep.cameraPosition[2] = input.currentCamera->position[2];
      prep.cameraUp[0] = input.currentCamera->up[0];
      prep.cameraUp[1] = input.currentCamera->up[1];
      prep.cameraUp[2] = input.currentCamera->up[2];
      prep.cameraRight[0] = input.currentCamera->right[0];
      prep.cameraRight[1] = input.currentCamera->right[1];
      prep.cameraRight[2] = input.currentCamera->right[2];
      prep.cameraForward[0] = -input.currentCamera->back[0];
      prep.cameraForward[1] = -input.currentCamera->back[1];
      prep.cameraForward[2] = -input.currentCamera->back[2];

      // Per FidelityFX SDK 1.1.x, ffxConfigure(FRAMEGENERATION) with the
      // current frameID MUST run BEFORE ffxDispatch(PREPARE_V2); calling
      // PREPARE_V2 first causes FSR 3.1 to see enabled=false or a mismatched
      // frameID (skipping generation or flashing black frames).
      if (!configure_fg(true, id)) {
         generatingThisFrame_ = false;
         wasGenerating_ = false;
         (void)configure_fg(false, id);
         return;
      }
      const ffxReturnCode_t prepRes = api_.ffxDispatch(&fgContext_, &prep.header);
      lastStatus_.store(prepRes, std::memory_order_relaxed);
      if (prepRes != FFX_API_RETURN_OK) {
         generatingThisFrame_ = false;
         wasGenerating_ = false;
         (void)configure_fg(false, id);
      }
   }

   bool evaluate_dlaa(ID3D12GraphicsCommandList *list, const FrameGenFrameInput &input,
      ID3D12Resource *outputUavTex) override
   {
      dlaaActiveThisFrame_ = dispatch_fsr_native_aa(list, input, outputUavTex);
      return dlaaActiveThisFrame_;
   }

   bool evaluate_dlaa_standalone(ID3D12GraphicsCommandList *list, const FrameGenFrameInput &input,
      ID3D12Resource *outputUavTex) override
   {
      standaloneDlaaActive_ = dispatch_fsr_native_aa(list, input, outputUavTex);
      return standaloneDlaaActive_;
   }

   void after_present(HRESULT presentResult) override
   {
      if (!SUCCEEDED(presentResult)) return;
      ++realFrames_;
      ++presentedFrames_;
      const std::uint64_t genNow = generatedFrames_.load(std::memory_order_acquire);
      if (generatingThisFrame_) {
         if (genNow > lastGeneratedBeforePresent_) {
            consecutiveNoGen_ = 0;
         } else {
            if (consecutiveNoGen_ < 100u) ++consecutiveNoGen_;
            if (consecutiveNoGen_ >= 4u) generatingThisFrame_ = false;
         }
      } else {
         consecutiveNoGen_ = 0;
      }
      lastGeneratedBeforePresent_ = genNow;
   }

   void shutdown() override
   {
      if (deviceReady_) {
         before_resize();
         deviceReady_ = false;
      }
      // Release our swapchain ref before destroying the FFX swapchain context
      // so the proxy swapchain can cleanly join its present thread.
      swapChain4_.Reset();
      if (swapChainContext_ != nullptr) {
         (void)api_.ffxDestroyContext(&swapChainContext_, nullptr);
         swapChainContext_ = nullptr;
      }
      queue_.Reset();
      device_ = nullptr;
      api_.unload();
      initialized_ = false;
      active_ = false;
      generatingThisFrame_ = false;
   }

   FrameGenTelemetry telemetry() const override
   {
      const std::uint64_t gen = generatedFrames_.load(std::memory_order_acquire);
      FrameGenTelemetry out{};
      out.backendName = name();
      out.active = active_;
      out.generatingThisFrame = generatingThisFrame_;
      out.dlaaSupported = upscaleContext_ != nullptr;
      out.dlaaActiveThisFrame = dlaaActiveThisFrame_ || standaloneDlaaActive_;
      out.multiplier = generatingThisFrame_ ? 2u : 1u;
      out.maxFramesToGenerate = 1u;
      out.lastStatus = lastStatus_.load(std::memory_order_relaxed);
      out.realFrames = realFrames_;
      out.presentedFrames = presentedFrames_ + gen;
      out.generatedFrames = gen;
      out.detail = detail_;
      return out;
   }

private:
   void drain_gpu_queue()
   {
      if (device_ == nullptr || !queue_) return;
      Microsoft::WRL::ComPtr<ID3D12Fence> fence;
      if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) return;
      HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      if (ev == nullptr) return;
      if (SUCCEEDED(queue_->Signal(fence.Get(), 1))) {
         if (fence->GetCompletedValue() < 1) {
            if (SUCCEEDED(fence->SetEventOnCompletion(1, ev))) {
               WaitForSingleObject(ev, 2000);
            }
         }
      }
      CloseHandle(ev);
   }

   static ffxReturnCode_t frame_gen_dispatch_callback(ffxDispatchDescFrameGeneration *params, void *userCtx)
   {
      auto *self = static_cast<Fsr31Backend *>(userCtx);
      if (self == nullptr || params == nullptr || self->fgContext_ == nullptr) {
         return FFX_API_RETURN_ERROR_PARAMETER;
      }
      params->reset = self->lastReset_.load(std::memory_order_acquire);
      params->backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
      params->minMaxLuminance[0] = 0.0f;
      params->minMaxLuminance[1] = 1000.0f;
      const ffxReturnCode_t res = self->api_.ffxDispatch(&self->fgContext_, &params->header);
      self->lastStatus_.store(res, std::memory_order_relaxed);
      if (res == FFX_API_RETURN_OK && params->numGeneratedFrames > 0) {
         self->generatedFrames_.fetch_add(params->numGeneratedFrames, std::memory_order_release);
      }
      return res;
   }

   bool create_fg_context(std::string *error)
   {
      if (device_ == nullptr) return false;
      ffxCreateContextDescFrameGenerationVersion verDesc{};
      verDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
      verDesc.header.pNext = nullptr;
      verDesc.version = FFX_FRAMEGENERATION_VERSION;

      ffxCreateBackendDX12Desc backendDesc{};
      backendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
      backendDesc.header.pNext = &verDesc.header;
      backendDesc.device = device_;

      ffxCreateContextDescFrameGeneration fgCreate{};
      fgCreate.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
      fgCreate.header.pNext = &backendDesc.header;
      fgCreate.flags = FFX_FRAMEGENERATION_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS
         | FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED
         | FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
      fgCreate.displaySize = {width_, height_};
      fgCreate.maxRenderSize = {width_, height_};
      fgCreate.backBufferFormat = ffxApiGetSurfaceFormatDX12(format_);

      const ffxReturnCode_t fgRes = api_.ffxCreateContext(&fgContext_, &fgCreate.header, nullptr);
      if (fgRes != FFX_API_RETURN_OK || fgContext_ == nullptr) {
         if (error != nullptr) {
            char text[128]{};
            std::snprintf(text, sizeof(text), "FFX FrameGeneration context creation failed code=%u", fgRes);
            *error = text;
         }
         return false;
      }
      return true;
   }

   bool create_upscale_context(UINT maxRenderW = 0, UINT maxRenderH = 0, UINT maxOutW = 0, UINT maxOutH = 0)
   {
      const UINT rW = maxRenderW > 0 ? maxRenderW : width_;
      const UINT rH = maxRenderH > 0 ? maxRenderH : height_;
      const UINT oW = maxOutW > 0 ? maxOutW : width_;
      const UINT oH = maxOutH > 0 ? maxOutH : height_;
      if (device_ == nullptr || rW == 0 || rH == 0 || oW == 0 || oH == 0) return false;
      if (upscaleContext_ != nullptr && upscaleMaxOutW_ == oW && upscaleMaxOutH_ == oH
          && upscaleMaxRenderW_ >= rW && upscaleMaxRenderH_ >= rH) {
         return true;
      }
      if (upscaleContext_ != nullptr) {
         drain_gpu_queue();
         (void)api_.ffxDestroyContext(&upscaleContext_, nullptr);
         upscaleContext_ = nullptr;
         upscaleMaxRenderW_ = 0;
         upscaleMaxRenderH_ = 0;
         upscaleMaxOutW_ = 0;
         upscaleMaxOutH_ = 0;
      }
      ffxCreateBackendDX12Desc backendDesc{};
      backendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
      backendDesc.header.pNext = nullptr;
      backendDesc.device = device_;

      ffxCreateContextDescUpscale upCreate{};
      upCreate.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
      upCreate.header.pNext = &backendDesc.header;
      // Motion vectors are rendered at renderSize (renderW x renderH) with
      // motionVectorScale = {renderW, renderH}, so do NOT set
      // FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS (which would read
      // outside [0..renderW, 0..renderH] during Quality/Balanced/Perf scaling).
      upCreate.flags = FFX_UPSCALE_ENABLE_DEPTH_INVERTED
         | FFX_UPSCALE_ENABLE_DEPTH_INFINITE
         | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE
         | FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
      upCreate.maxRenderSize = {rW, rH};
      upCreate.maxUpscaleSize = {oW, oH};
      upCreate.fpMessage = nullptr;

      const ffxReturnCode_t res = api_.ffxCreateContext(&upscaleContext_, &upCreate.header, nullptr);
      if (res != FFX_API_RETURN_OK || upscaleContext_ == nullptr) {
         upscaleContext_ = nullptr;
         upscaleMaxRenderW_ = 0;
         upscaleMaxRenderH_ = 0;
         upscaleMaxOutW_ = 0;
         upscaleMaxOutH_ = 0;
         return false;
      }
      upscaleMaxRenderW_ = rW;
      upscaleMaxRenderH_ = rH;
      upscaleMaxOutW_ = oW;
      upscaleMaxOutH_ = oH;
      return true;
   }

   bool dispatch_fsr_native_aa(ID3D12GraphicsCommandList *list, const FrameGenFrameInput &input,
      ID3D12Resource *outputUavTex)
   {
      const UpscaleMode mode = input.upscaleMode != UpscaleMode::Off
         ? input.upscaleMode
         : (input.dlaaEnabled ? UpscaleMode::NativeAA : UpscaleMode::Off);
      if (!deviceReady_ || !upscalerAvailable_ || mode == UpscaleMode::Off
          || list == nullptr || outputUavTex == nullptr
          || input.mvDebug || !input.hasDepth || input.colour == nullptr
          || input.depth == nullptr || input.motionVectors == nullptr
          || input.currentCamera == nullptr || !input.currentCamera->valid
          || input.mvFrame == nullptr || input.width == 0 || input.height == 0) {
         return false;
      }

      const UINT renderW = input.renderWidth > 0 ? input.renderWidth : input.width;
      const UINT renderH = input.renderHeight > 0 ? input.renderHeight : input.height;
      const UINT outW = input.outputWidth > 0 ? input.outputWidth : input.width;
      const UINT outH = input.outputHeight > 0 ? input.outputHeight : input.height;
      if (!create_upscale_context(input.width, input.height, outW, outH)) {
         return false;
      }

      LARGE_INTEGER now{};
      QueryPerformanceCounter(&now);
      float deltaMs = 16.6667f;
      if (lastUpscaleQpc_.QuadPart != 0 && qpcFreq_.QuadPart != 0) {
         const double elapsed = static_cast<double>(now.QuadPart - lastUpscaleQpc_.QuadPart) * 1000.0
            / static_cast<double>(qpcFreq_.QuadPart);
         deltaMs = static_cast<float>(std::clamp(elapsed, 1.0, 100.0));
      }
      lastUpscaleQpc_ = now;

      ffxDispatchDescUpscale dispatch{};
      dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
      dispatch.header.pNext = nullptr;
      dispatch.commandList = list;
      dispatch.color = ffxApiGetResourceDX12(input.colour, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
      dispatch.depth = ffxApiGetResourceDX12(input.depth, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
      dispatch.motionVectors = ffxApiGetResourceDX12(input.motionVectors, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
      dispatch.exposure = ffxApiGetResourceDX12(nullptr);
      dispatch.reactive = ffxApiGetResourceDX12(nullptr);
      dispatch.transparencyAndComposition = ffxApiGetResourceDX12(nullptr);
      dispatch.output = ffxApiGetResourceDX12(outputUavTex, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
      dispatch.jitterOffset = {0.0f, 0.0f};
      dispatch.motionVectorScale = {static_cast<float>(renderW), static_cast<float>(renderH)};
      dispatch.renderSize = {renderW, renderH};
      dispatch.upscaleSize = {outW, outH};
      dispatch.enableSharpening = false;
      dispatch.sharpness = 0.0f;
      dispatch.frameTimeDelta = deltaMs;
      dispatch.preExposure = 1.0f;
      dispatch.reset = input.mvFrame->reset;
      dispatch.cameraNear = input.currentCamera->input.near_plane;
      dispatch.cameraFar = 100000.0f;
      dispatch.cameraFovAngleVertical = input.currentCamera->input.vertical_fov_radians;
      dispatch.viewSpaceToMetersFactor = 0.28f;
      dispatch.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;

      return api_.ffxDispatch(&upscaleContext_, &dispatch.header) == FFX_API_RETURN_OK;
   }

   bool configure_fg(bool enabled, uint64_t frameId)
   {
      if (fgContext_ == nullptr || !swapChain4_) return false;
      ffxConfigureDescFrameGeneration cfg{};
      cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
      cfg.header.pNext = nullptr;
      cfg.swapChain = swapChain4_.Get();
      cfg.presentCallback = nullptr;
      cfg.presentCallbackUserContext = nullptr;
      cfg.frameGenerationCallback = enabled ? &Fsr31Backend::frame_gen_dispatch_callback : nullptr;
      cfg.frameGenerationCallbackUserContext = enabled ? this : nullptr;
      cfg.frameGenerationEnabled = enabled;
      cfg.allowAsyncWorkloads = false;
      cfg.flags = 0;
      cfg.onlyPresentGenerated = false;
      cfg.generationRect = {0, 0, static_cast<int32_t>(width_), static_cast<int32_t>(height_)};
      cfg.frameID = frameId;
      const ffxReturnCode_t res = api_.ffxConfigure(&fgContext_, &cfg.header);
      if (res != FFX_API_RETURN_OK) lastStatus_.store(res, std::memory_order_relaxed);
      return res == FFX_API_RETURN_OK;
   }

   static sl::DLSSMode to_sl_dlss_mode(UpscaleMode mode)
   {
      switch (mode) {
         case UpscaleMode::Quality: return sl::DLSSMode::eMaxQuality;
         case UpscaleMode::Balanced: return sl::DLSSMode::eBalanced;
         case UpscaleMode::Performance: return sl::DLSSMode::eMaxPerformance;
         case UpscaleMode::UltraPerformance: return sl::DLSSMode::eUltraPerformance;
         case UpscaleMode::Supersample: return sl::DLSSMode::eMaxQuality;
         case UpscaleMode::NativeAA: return sl::DLSSMode::eDLAA;
         case UpscaleMode::Off:
         default: return sl::DLSSMode::eOff;
      }
   }

   std::filesystem::path pluginDir_;
   FidelityFxApi api_{};
   ID3D12Device *device_ = nullptr;
   Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
   Microsoft::WRL::ComPtr<IDXGISwapChain4> swapChain4_;
   ffxContext swapChainContext_ = nullptr;
   ffxContext fgContext_ = nullptr;
   ffxContext upscaleContext_ = nullptr;
   UINT upscaleMaxRenderW_ = 0;
   UINT upscaleMaxRenderH_ = 0;
   UINT upscaleMaxOutW_ = 0;
   UINT upscaleMaxOutH_ = 0;
   UINT width_ = 0;
   UINT height_ = 0;
   DXGI_FORMAT format_ = DXGI_FORMAT_R8G8B8A8_UNORM;
   uint64_t frameId_ = 0;
   LARGE_INTEGER qpcFreq_{};
   LARGE_INTEGER lastQpc_{};
   LARGE_INTEGER lastUpscaleQpc_{};
   bool initialized_ = false;
   bool upscalerAvailable_ = false;
   bool deviceReady_ = false;
   bool active_ = false;
   bool generatingThisFrame_ = false;
   bool wasGenerating_ = false;
   std::uint32_t staleColourStreak_ = 0;
   bool dlaaActiveThisFrame_ = false;
   bool standaloneDlaaActive_ = false;
   std::atomic<bool> lastReset_{true};
   std::atomic<std::uint32_t> lastStatus_{0};
   std::uint32_t consecutiveNoGen_ = 0;
   std::uint64_t realFrames_ = 0;
   std::uint64_t presentedFrames_ = 0;
   std::atomic<std::uint64_t> generatedFrames_{0};
   std::uint64_t lastGeneratedBeforePresent_ = 0;
   std::string detail_;
};

}  // namespace

bool find_dlssg_focus_gate_patch_offset(const std::uint8_t *image, std::size_t imageSize,
   std::size_t *branchOffset)
{
   if (branchOffset == nullptr) return false;
   std::size_t at = 0;
   if (count_pattern(image, imageSize, kDlssGFocusGatePattern,
          sizeof(kDlssGFocusGatePattern), &at) != 1) {
      return false;
   }
   *branchOffset = at + 8;
   return true;
}

bool find_nvngx_mfg_gate_patch_offset(const std::uint8_t *image, std::size_t imageSize,
   std::size_t *branchOffset)
{
   if (branchOffset == nullptr) return false;
   std::size_t at = 0;
   if (count_pattern(image, imageSize, kNvngxMfgGatePattern,
          sizeof(kNvngxMfgGatePattern), &at) != 1) {
      return false;
   }
   *branchOffset = at + 6;
   return true;
}

bool find_nvngx_mfg_validator_patch_offset(const std::uint8_t *image,
   std::size_t imageSize, std::size_t *branchOffset)
{
   if (branchOffset == nullptr) return false;
   std::size_t at = 0;
   if (count_pattern(image, imageSize, kNvngxMfgValidatorPattern,
          sizeof(kNvngxMfgValidatorPattern), &at) != 1) {
      return false;
   }
   *branchOffset = at + 5;
   return true;
}

void compute_upscale_dimensions(UpscaleMode mode, UINT displayW, UINT displayH,
   UINT &renderW, UINT &renderH, UINT &outputW, UINT &outputH)
{
   outputW = displayW;
   outputH = displayH;
   switch (mode) {
      case UpscaleMode::Quality:
         renderW = std::max<UINT>(64, (displayW * 2u) / 3u);
         renderH = std::max<UINT>(64, (displayH * 2u) / 3u);
         break;
      case UpscaleMode::Balanced:
         renderW = std::max<UINT>(64, (displayW * 10u) / 17u);
         renderH = std::max<UINT>(64, (displayH * 10u) / 17u);
         break;
      case UpscaleMode::Performance:
         renderW = std::max<UINT>(64, displayW / 2u);
         renderH = std::max<UINT>(64, displayH / 2u);
         break;
      case UpscaleMode::UltraPerformance:
         renderW = std::max<UINT>(64, displayW / 3u);
         renderH = std::max<UINT>(64, displayH / 3u);
         break;
      case UpscaleMode::Supersample:
         renderW = displayW;
         renderH = displayH;
         outputW = (displayW * 3u) / 2u;
         outputH = (displayH * 3u) / 2u;
         break;
      case UpscaleMode::Off:
      case UpscaleMode::NativeAA:
      default:
         renderW = displayW;
         renderH = displayH;
         break;
   }
   renderW &= ~1u;
   renderH &= ~1u;
   outputW &= ~1u;
   outputH &= ~1u;
}

FrameGenMode parse_framegen_mode(const wchar_t *value)
{
   const std::wstring lower = to_lower_copy(value);
   if (lower.empty() || lower == L"off" || lower == L"0" || lower == L"false" || lower == L"none") {
      return FrameGenMode::Off;
   }
   if (lower == L"auto" || lower == L"1" || lower == L"true" || lower == L"on") {
      return FrameGenMode::Auto;
   }
   if (lower == L"dlss" || lower == L"dlssg" || lower == L"dlss-g" || lower == L"streamline") {
      return FrameGenMode::DlssG;
   }
   if (lower == L"fsr" || lower == L"fsr3" || lower == L"fsr31" || lower == L"fsr-3.1") {
      return FrameGenMode::Fsr31;
   }
   return FrameGenMode::Off;
}

const char *framegen_mode_name(FrameGenMode mode)
{
   switch (mode) {
      case FrameGenMode::Off: return "off";
      case FrameGenMode::Auto: return "auto";
      case FrameGenMode::DlssG: return "dlss";
      case FrameGenMode::Fsr31: return "fsr";
      default: return "off";
   }
}

bool build_streamline_constants(const CameraState &current, const CameraState &previous,
   bool hasPrevious, bool reset, sl::Constants &out)
{
   out = sl::Constants{};
   if (!current.valid) return false;

   // Reversed-Z infinite-far projection in column-vector form (matches MSMotionVectors.cpp).
   const float proj[16] = {
      current.input.projection_x, 0.0f, 0.0f, 0.0f,
      0.0f, current.input.projection_y, 0.0f, 0.0f,
      0.0f, 0.0f, 0.0f, current.input.near_plane,
      0.0f, 0.0f, -1.0f, 0.0f,
   };
   float invProj[16]{};
   if (!invert_matrix4(proj, invProj)) return false;

   const CameraState &prev = (hasPrevious && previous.valid) ? previous : current;
   float clipToPrevCol[16]{};
   float prevToClipCol[16]{};
   multiply4_colvec(prev.view_proj, current.inv_view_proj, clipToPrevCol);
   multiply4_colvec(current.view_proj, prev.inv_view_proj, prevToClipCol);

   out.cameraViewToClip = to_streamline_matrix_transposed(proj);
   out.clipToCameraView = to_streamline_matrix_transposed(invProj);
   out.clipToPrevClip = to_streamline_matrix_transposed(clipToPrevCol);
   out.prevClipToClip = to_streamline_matrix_transposed(prevToClipCol);

   out.jitterOffset = sl::float2(0.0f, 0.0f);
   // MSMotionVectors outputs prevUV - currUV in UV [0, 1] units (delta in [-1, 1]).
   out.mvecScale = sl::float2(1.0f, 1.0f);
   out.cameraPinholeOffset = sl::float2(0.0f, 0.0f);

   out.cameraPos = sl::float3(current.position[0], current.position[1], current.position[2]);
   out.cameraRight = sl::float3(current.right[0], current.right[1], current.right[2]);
   out.cameraUp = sl::float3(current.up[0], current.up[1], current.up[2]);
   // Published view basis is right/up/back (camera looks down -back).
   out.cameraFwd = sl::float3(-current.back[0], -current.back[1], -current.back[2]);

   out.cameraNear = current.input.near_plane;
   out.cameraFar = 100000.0f;
   out.cameraFOV = current.input.vertical_fov_radians;
   out.cameraAspectRatio = current.input.aspect;
   out.motionVectorsInvalidValue = sl::INVALID_FLOAT;

   out.depthInverted = sl::Boolean::eTrue;
   out.cameraMotionIncluded = sl::Boolean::eTrue;
   out.motionVectors3D = sl::Boolean::eFalse;
   out.reset = (reset || !hasPrevious) ? sl::Boolean::eTrue : sl::Boolean::eFalse;
   out.orthographicProjection = sl::Boolean::eFalse;
   out.motionVectorsDilated = sl::Boolean::eFalse;
   out.motionVectorsJittered = sl::Boolean::eFalse;
   return true;
}

std::filesystem::path default_framegen_plugin_dir()
{
   wchar_t envPath[MAX_PATH * 2]{};
   const DWORD envLen = GetEnvironmentVariableW(L"PRISMSHADE_FRAMEGEN_DIR", envPath,
      static_cast<DWORD>(std::size(envPath)));
   if (envLen > 0 && envLen < std::size(envPath)) {
      return std::filesystem::path(envPath);
   }
   wchar_t exePath[MAX_PATH * 2]{};
   const DWORD exeLen = GetModuleFileNameW(nullptr, exePath,
      static_cast<DWORD>(std::size(exePath)));
   if (exeLen > 0 && exeLen < std::size(exePath)) {
      const std::filesystem::path beside = std::filesystem::path(exePath).parent_path() / L"prismshade-framegen";
      std::error_code ec;
      const auto has_runtime = [&](const std::filesystem::path &dir) {
         return std::filesystem::is_regular_file(dir / L"sl.interposer.dll", ec)
            || std::filesystem::is_regular_file(dir / L"amd_fidelityfx_loader_dx12.dll", ec);
      };
      if (has_runtime(beside)) {
         return beside;
      }
      wchar_t localAppData[MAX_PATH * 2]{};
      const DWORD localLen = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData,
         static_cast<DWORD>(std::size(localAppData)));
      if (localLen > 0 && localLen < std::size(localAppData)) {
         const std::filesystem::path persistent =
            std::filesystem::path(localAppData) / L"PrismShade" / L"prismshade-framegen";
         if (has_runtime(persistent)) {
            return persistent;
         }
      }
      return beside;
   }
   return std::filesystem::path(L"prismshade-framegen");
}

std::unique_ptr<IFrameGenBackend> create_passthrough_backend()
{
   return std::make_unique<PassthroughBackend>();
}

std::unique_ptr<IFrameGenBackend> create_dlssg_backend(const std::filesystem::path &pluginDirectory)
{
   return std::make_unique<DlssGBackend>(pluginDirectory);
}

std::unique_ptr<IFrameGenBackend> create_fsr31_backend(const std::filesystem::path &pluginDirectory)
{
   return std::make_unique<Fsr31Backend>(pluginDirectory);
}

}  // namespace prismshade::windows

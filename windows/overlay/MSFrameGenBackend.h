#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "MSMotionVectors.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace sl {
struct Constants;
}

namespace prismshade::windows {

enum class FrameGenMode : std::uint8_t {
   Off = 0,
   Auto = 1,
   DlssG = 2,
   Fsr31 = 3,
};

enum class UpscaleMode : std::uint8_t {
   Off = 0,
   NativeAA = 1,          // 100% -> 100% (DLAA / FSR Native AA)
   Quality = 2,           // 67% -> 100% (1.5x upscale)
   Balanced = 3,          // 58% -> 100% (1.7x upscale)
   Performance = 4,       // 50% -> 100% (2.0x upscale)
   UltraPerformance = 5,  // 33% -> 100% (3.0x upscale)
   Supersample = 6,       // 100% -> 150% AI upscale -> downsampled to 100%
};

void compute_upscale_dimensions(UpscaleMode mode, UINT displayW, UINT displayH,
   UINT &renderW, UINT &renderH, UINT &outputW, UINT &outputH);

FrameGenMode parse_framegen_mode(const wchar_t *value);
const char *framegen_mode_name(FrameGenMode mode);

// Converts PrismShade's column-vector CameraState matrices (clip = M * world)
// into NVIDIA Streamline's row-vector sl::Constants layout (clip = world * M).
// Exposed as a pure function so unit tests can verify matrix transpose,
// handedness, mvecScale, and reset handling without loading Streamline DLLs.
bool build_streamline_constants(const CameraState &current, const CameraState &previous,
   bool hasPrevious, bool reset, sl::Constants &out);

struct FrameGenFrameInput {
   ID3D12Resource *colour = nullptr;
   ID3D12Resource *ui = nullptr;
   ID3D12Resource *motionVectors = nullptr;
   ID3D12Resource *depth = nullptr;
   UINT width = 0;
   UINT height = 0;
   UINT renderWidth = 0;
   UINT renderHeight = 0;
   UINT outputWidth = 0;
   UINT outputHeight = 0;
   bool newColour = false;
   bool hasDepth = false;
   bool mvDebug = false;
   bool menuOpen = false;
   bool frameGenEnabled = true;
   bool dlaaEnabled = false;
   UpscaleMode upscaleMode = UpscaleMode::Off;
   std::uint32_t numFramesToGenerate = 1;
   const MotionVectorFrame *mvFrame = nullptr;
   const CameraState *currentCamera = nullptr;
   const CameraState *previousCamera = nullptr;
   bool hasPreviousCamera = false;
};

struct FrameGenTelemetry {
   const char *backendName = "d3d12-passthrough";
   bool active = false;
   bool generatingThisFrame = false;
   bool dlaaSupported = false;
   bool dlaaActiveThisFrame = false;
   std::uint32_t multiplier = 1;
   std::uint32_t maxFramesToGenerate = 0;
   std::uint32_t lastStatus = 0;
   std::uint64_t realFrames = 0;
   std::uint64_t presentedFrames = 0;
   std::uint64_t generatedFrames = 0;
   std::string detail;
};

// Backend interface owned by InteropPresenter.
// Slice 3 implements PassthroughBackend and DlssGBackend (NVIDIA Streamline).
// Slice 4 drops Fsr31Backend (AMD FidelityFX) into this same interface.
class IFrameGenBackend {
public:
   virtual ~IFrameGenBackend() = default;

   virtual const char *name() const = 0;
   virtual bool is_frame_gen() const = 0;
   virtual bool dlaa_supported() const { return false; }
   // Optional hook called while the pre-present D3D12 command list is open
   // (before the composite draw, with colour/depth/mv in ALL_SHADER_RESOURCE
   // and outputUavTex in UNORDERED_ACCESS). Returns true if DLAA wrote
   // antialiased output into outputUavTex.
   virtual bool evaluate_dlaa(ID3D12GraphicsCommandList *, const FrameGenFrameInput &,
      ID3D12Resource * /*outputUavTex*/)
   {
      return false;
   }
   // Standalone DLAA evaluation on a separate Streamline viewport handle, used
   // by Under-UI mode to antialias the pre-UI 3D scene before Roblox draws UI.
   virtual bool evaluate_dlaa_standalone(ID3D12GraphicsCommandList *, const FrameGenFrameInput &,
      ID3D12Resource * /*outputUavTex*/)
   {
      return false;
   }
   virtual bool initialize(IDXGIAdapter *adapter, std::string *reason) = 0;
   virtual bool create_device_and_swapchain(IDXGIAdapter *adapter, HWND window,
      UINT width, UINT height, DXGI_FORMAT format, UINT backBufferCount,
      Microsoft::WRL::ComPtr<ID3D12Device> &nativeDevice,
      Microsoft::WRL::ComPtr<ID3D12CommandQueue> &queue,
      Microsoft::WRL::ComPtr<IDXGISwapChain3> &swapchain,
      std::string *error) = 0;
   virtual void before_resize() = 0;
   virtual bool after_resize(UINT width, UINT height) = 0;
   // Optional hook called while the pre-present D3D12 command list is still open
   // (after the composite draw, with shared inputs in PIXEL_SHADER_RESOURCE).
   // Used by FSR 3.1 to record ffxDispatchDescFrameGenerationPrepareV2.
   virtual void record_pre_present(ID3D12GraphicsCommandList *, const FrameGenFrameInput &) {}
   // Called before recording end-of-list barriers and IDXGISwapChain::Present(). Returns true if the backend will read tagged
   // shared resources during Present() (so D3D12 keeps them in PSR state until
   // post-present).
   virtual bool prepare_present(const FrameGenFrameInput &input, bool &forceNoVsync) = 0;
   virtual void after_present(HRESULT presentResult) = 0;
   // Optional GPU fence that signals when the backend has finished reading all
   // tagged input resources from the last Present(). The presenter waits on
   // this fence on its D3D12 queue before transitioning shared inputs back to
   // COMMON and releasing the slot to D3D11.
   virtual bool inputs_completion_fence(ID3D12Fence *&fence, std::uint64_t &value) const
   {
      fence = nullptr;
      value = 0;
      return false;
   }
   virtual void shutdown() = 0;
   virtual FrameGenTelemetry telemetry() const = 0;
};

std::unique_ptr<IFrameGenBackend> create_passthrough_backend();
std::unique_ptr<IFrameGenBackend> create_dlssg_backend(const std::filesystem::path &pluginDirectory = {});
std::unique_ptr<IFrameGenBackend> create_fsr31_backend(const std::filesystem::path &pluginDirectory = {});

// Resolves the default external directory containing Streamline / FidelityFX
// runtime DLLs: PRISMSHADE_FRAMEGEN_DIR, then <exe_dir>\prismshade-framegen.
std::filesystem::path default_framegen_plugin_dir();

// Locates the single `shouldInterpolate` focus-gate branch in a Streamline
// sl.dlss_g.dll image (call [rax+0x18]; test al,al; jne). Returns the offset of
// the 0F 85 opcode pair so the runtime can redirect the gate to the focused
// path for the click-through overlay. Exposed for the unit test.
bool find_dlssg_focus_gate_patch_offset(const std::uint8_t *image, std::size_t imageSize,
   std::size_t *branchOffset);

// Locates the NVIDIA NGX DLSS-G device-architecture gate in nvngx_dlssg.dll
// (`cmp ebp, 0x1b0; jl fallback_to_max_1; mov edi, 5`). Returns the offset of
// the 0F 8C opcode pair so the runtime can bypass the Ada/RTX-40 cap when MFR
// override is requested. Exposed for the unit test.
bool find_nvngx_mfg_gate_patch_offset(const std::uint8_t *image, std::size_t imageSize,
   std::size_t *branchOffset);

// Locates the second NGX DLSS-G multi-frame gate in nvngx_dlssg.dll
// (`cmp eax, 0x1b0; setae al; mov [rdi+0x28], al`). Returns the offset of the
// 0F 93 C0 pair so the runtime can force m_bMultiFrameSupported true on Ada.
bool find_nvngx_mfg_validator_patch_offset(const std::uint8_t *image,
   std::size_t imageSize, std::size_t *branchOffset);

}  // namespace prismshade::windows

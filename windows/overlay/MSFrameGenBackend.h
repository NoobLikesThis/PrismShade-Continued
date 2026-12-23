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
   bool newColour = false;
   bool hasDepth = false;
   bool mvDebug = false;
   bool menuOpen = false;
   bool frameGenEnabled = true;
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

}  // namespace prismshade::windows

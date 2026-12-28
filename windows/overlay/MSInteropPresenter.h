#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "MSFrameGenBackend.h"
#include "MSWindowsHost.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace prismshade::windows {

class RayTracingRenderer;
class NeuralRenderer;

// Slice 1 of the D3D11 -> D3D12 presenter bridge. The overlay keeps rendering on
// its D3D11 device into shared ring textures (a scene colour target and a
// separate transparent UI target for the PrismShade menu); a companion D3D12
// device on the same adapter presents them through a flip-model swapchain with
// a passthrough composite. No frame-generation SDK is loaded here yet; the
// same ring and fences are what a backend will consume later.
class InteropPresenter {
public:
   // 4-deep ring & flip-model swapchain gives DLSS-G 3x/4x MFG and FSR 3.1
   // enough in-flight headroom so D3D11/D3D12 never overwrite a slot or
   // backbuffer while async interpolation is still reading it (prevents black flicker).
   static constexpr std::size_t kSlots = 4;
   static constexpr UINT kBackBuffers = 4;
   static constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
   static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_R32_FLOAT;
   static constexpr DXGI_FORMAT kMotionFormat = DXGI_FORMAT_R16G16_FLOAT;

   InteropPresenter();
   ~InteropPresenter();
   InteropPresenter(const InteropPresenter &) = delete;
   InteropPresenter &operator=(const InteropPresenter &) = delete;

   // The overlay window stays layered/click-through (WS_EX_LAYERED +
   // WS_EX_TRANSPARENT): a flip-model swapchain still presents on it and the
   // layered style keeps cross-process mouse passthrough working.
   bool initialize(ID3D11Device *device, ID3D11DeviceContext *context, HWND window,
      UINT width, UINT height, std::string *error,
      FrameGenMode mode = FrameGenMode::Off,
      const std::filesystem::path &pluginDirectory = {});
   void shutdown();
   bool active() const { return active_; }
   bool resize(UINT width, UINT height);
   // Blocks on the CPU until every submitted frame has completed on both devices.
   bool drain();

   struct SlotView {
      ID3D11Texture2D *colour = nullptr;
      ID3D11RenderTargetView *colourRtv = nullptr;
      ID3D11Texture2D *ui = nullptr;
      ID3D11RenderTargetView *uiRtv = nullptr;
      ID3D11Texture2D *mv = nullptr;
      ID3D11RenderTargetView *mvRtv = nullptr;
      ID3D11Texture2D *depth = nullptr;
      ID3D11RenderTargetView *depthRtv = nullptr;
   };
   // Waits (GPU side) until D3D12 has released the next ring slot, then hands
   // back the D3D11 targets the overlay renders the frame into.
   bool begin_frame(SlotView &view);
   struct PresentParams {
      bool waitForRefresh = false;
      bool newColour = false;
      bool reset = false;
      bool hasDepth = false;
      bool menuOpen = false;
      bool uiHasContent = true;
      bool frameGenEnabled = true;
      bool dlaaEnabled = false;
      UpscaleMode upscaleMode = UpscaleMode::Off;
      UINT renderWidth = 0;
      UINT renderHeight = 0;
      std::uint32_t numFramesToGenerate = 1;
      const MotionVectorFrame *mvFrame = nullptr;
      const CameraState *currentCamera = nullptr;
      const CameraState *previousCamera = nullptr;
      bool hasPreviousCamera = false;
      // Optional hardware ray tracing tuning parameters (9 floats).
      bool hasRayTracingSettings = false;
      float rtReflectionStrength = 1.0f;
      float rtRoughness = 0.10f;
      float rtAoRadius = 12.0f;
      float rtAoStrength = 0.55f;
      float rtGiStrength = 0.30f;
      float rtTemporalBlend = 0.85f;
      float rtRayLength = 800.0f;
      int rtAoSamples = 2;
      bool rtWorldCacheEnabled = true;
      bool rtLayerOnly = false;
      // Bitmask for installed FX layers: 0=standalone, 1=RAYTRACE, 2=RAYTRACE_GI, 3=both.
      std::uint32_t rtLayerMask = 0;
      // Optional Over-UI neural rendering (runs post-composite before present).
      bool hasNeuralSettings = false;
      OverlayNeuralSettings neuralSettings{};
      float cameraProjX = 0.0f;
      float cameraProjY = 0.0f;
      float cameraNearPlane = 0.1f;
   };
   // Signals D3D11 finished the slot, records the composite, feeds the active
   // frame-generation backend (if any), presents, and releases the slot back
   // to D3D11 on the D3D12 completion fence.
   HRESULT present(const PresentParams &params);
   HRESULT present(bool waitForRefresh, bool reset = false, bool hasDepth = false);
   void set_mv_debug(bool enabled) { mvDebug_ = enabled; }
   bool mv_debug() const { return mvDebug_; }

   UINT width() const { return width_; }
   UINT height() const { return height_; }
   int current_slot() const { return currentSlot_; }
   const char *backend_name() const;
   FrameGenMode requested_mode() const { return requestedMode_; }
   bool frame_gen_backend_active() const { return backend_ && backend_->is_frame_gen(); }
   bool dlaa_supported() const { return backend_ && backend_->dlaa_supported(); }
   FrameGenTelemetry frame_gen_telemetry() const;

   // Dedicated single-slot D3D11 <-> D3D12 handoff for Under-UI DLAA so DLAA
   // antialiases the pre-UI 3D scene before Roblox draws its HUD.
   struct StandaloneDlaaView {
      ID3D11Texture2D *colour = nullptr;
      ID3D11RenderTargetView *colourRtv = nullptr;
      ID3D11Texture2D *mv = nullptr;
      ID3D11RenderTargetView *mvRtv = nullptr;
      ID3D11Texture2D *depth = nullptr;
      ID3D11RenderTargetView *depthRtv = nullptr;
      ID3D11RenderTargetView *scaledMvRtv = nullptr;
      ID3D11RenderTargetView *scaledDepthRtv = nullptr;
      ID3D11Texture2D *out = nullptr;
      ID3D11ShaderResourceView *outSrv = nullptr;
      ID3D11Texture2D *rtLayer = nullptr;
      ID3D11Texture2D *rtGiLayer = nullptr;
   };
   bool begin_standalone_dlaa(StandaloneDlaaView &view);
   bool finish_standalone_dlaa(const PresentParams &params);
   // Hardware ray tracing (DXR) uses the same standalone handoff slot with its
   // own D3D12 pipeline; independent of the frame-generation backend.
   bool raytracing_supported() const;
   const char *raytracing_status() const;
   UINT raytracing_keyframes() const;
   bool begin_standalone_raytracing(StandaloneDlaaView &view,
      bool needOut = true, bool needRtLayer = true, bool needRtGiLayer = true,
      bool needScaledInputs = false);
   bool finish_standalone_raytracing(const PresentParams &params);
   // Fused single-submission D3D12 pass: evaluates ANY upscale mode (NativeAA,
   // Quality, Balanced, Performance, UltraPerformance, or 1.5x Supersample) and
   // immediately runs Hardware DXR in ONE D3D11->D3D12 submission with zero
   // mid-frame CPU wait and zero intermediate D3D11 copies.
   bool finish_standalone_dlaa_and_raytracing(const PresentParams &params,
      bool *dlaaRanOut = nullptr, bool *rtRanOut = nullptr);
   // Native D3D12 Neural Rendering (Turbo DLSS 5 NGX Feature 18 + AAA PrismNeural PBR).
   bool neural_supported() const;
   bool neural_dlss5_available() const;
   bool neural_dlss5_active() const;
   const char *neural_status() const;
   const char *neural_backend() const;
   UINT neural_working_width() const;
   UINT neural_working_height() const;
   bool begin_standalone_neural(StandaloneDlaaView &view);
   bool finish_standalone_neural(const PresentParams &params, const OverlayNeuralSettings &settings);
   // Releases a begun-but-unfinished standalone slot without touching the GPU.
   void cancel_standalone_dlaa() { standalone_.inFlight = false; }
   const std::string &frame_gen_fallback_reason() const { return fallbackReason_; }
   const std::string &error() const { return error_; }

private:
   struct Slot {
      Microsoft::WRL::ComPtr<ID3D12Resource> colour;
      Microsoft::WRL::ComPtr<ID3D12Resource> ui;
      Microsoft::WRL::ComPtr<ID3D12Resource> mv;
      Microsoft::WRL::ComPtr<ID3D12Resource> depth;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> colour11;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> ui11;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> mv11;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> depth11;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> colourRtv;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> uiRtv;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> mvRtv;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> depthRtv;
      // D3D11 signals d11Done; D3D12 waits on it before sampling.
      Microsoft::WRL::ComPtr<ID3D12Fence> d11Done;
      Microsoft::WRL::ComPtr<ID3D11Fence> d11Done11;
      // D3D12 signals d12Done after sampling; D3D11 waits on it before reusing.
      Microsoft::WRL::ComPtr<ID3D12Fence> d12Done;
      Microsoft::WRL::ComPtr<ID3D11Fence> d12Done11;
      Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
      Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
      Microsoft::WRL::ComPtr<ID3D12CommandAllocator> postAllocator;
      Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> postList;
      std::uint64_t counter = 0;
      std::uint64_t submitted = 0;
      // Last value actually signalled on d12Done.  Kept separate from counter
      // so a present that failed before signalling cannot wedge the next wait.
      std::uint64_t d12DoneValue = 0;
   };

   bool create_backbuffer_views();
   void release_swapchain();
   bool create_pipeline();
   void release_pipeline();
   bool create_ring();
   void release_ring();
   bool wait_cpu(ID3D12Fence *fence, std::uint64_t value);
   HRESULT present_slot(Slot &slot, std::size_t slotIndex, const PresentParams &params);
   bool fail(const std::string &message);

   std::array<Slot, kSlots> slots_{};
   std::size_t nextSlot_ = 0;
   int currentSlot_ = -1;

   struct StandaloneDlaaSlot {
      Microsoft::WRL::ComPtr<ID3D12Resource> colour;
      Microsoft::WRL::ComPtr<ID3D12Resource> mv;
      Microsoft::WRL::ComPtr<ID3D12Resource> depth;
      Microsoft::WRL::ComPtr<ID3D12Resource> scaledMv;
      Microsoft::WRL::ComPtr<ID3D12Resource> scaledDepth;
      Microsoft::WRL::ComPtr<ID3D12Resource> out;
      Microsoft::WRL::ComPtr<ID3D12Resource> rtLayer;
      Microsoft::WRL::ComPtr<ID3D12Resource> rtGiLayer;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> colour11;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> mv11;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> depth11;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> scaledMv11;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> scaledDepth11;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> out11;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> rtLayer11;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> rtGiLayer11;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> colourRtv;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> mvRtv;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> depthRtv;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> scaledMvRtv;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> scaledDepthRtv;
      Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> outSrv;
      Microsoft::WRL::ComPtr<ID3D12Fence> d11Done;
      Microsoft::WRL::ComPtr<ID3D11Fence> d11Done11;
      Microsoft::WRL::ComPtr<ID3D12Fence> d12Done;
      Microsoft::WRL::ComPtr<ID3D11Fence> d12Done11;
      static constexpr std::size_t kAllocators = 2;
      std::array<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>, kAllocators> allocators;
      Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
      std::uint64_t counter = 0;
      std::array<std::uint64_t, kAllocators> submitted{};
      std::uint64_t d12DoneValue = 0;
      bool ready = false;
      bool inFlight = false;
   };
   StandaloneDlaaSlot standalone_{};
   bool ensure_standalone_dlaa_slot(bool needOut, bool needRtLayer, bool needRtGiLayer,
      bool needScaledInputs = false);
   bool ensure_dlaa_output();
   Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dlaaRtvHeap_;
   void release_standalone_dlaa_slot();

   Microsoft::WRL::ComPtr<ID3D11Device> device_;
   Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
   Microsoft::WRL::ComPtr<ID3D11Device1> device1_;
   Microsoft::WRL::ComPtr<ID3D11Device5> device5_;
   Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context4_;
   Microsoft::WRL::ComPtr<ID3D12Device> device12_;
   Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
   Microsoft::WRL::ComPtr<IDXGISwapChain3> swap_;
   Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvHeap_;
   UINT rtvSize_ = 0;
   std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kBackBuffers> backbuffers_{};
   Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srvHeap_;
   UINT srvSize_ = 0;
   Microsoft::WRL::ComPtr<ID3D12Resource> dlaaOutput_;
   Microsoft::WRL::ComPtr<ID3D12Resource> ssOutput_;
   UINT ssWidth_ = 0;
   UINT ssHeight_ = 0;
   Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> standaloneRtvHeap_;
   bool ensure_ss_output(UINT width, UINT height);
   Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
   Microsoft::WRL::ComPtr<ID3D12Fence> idleFence_;
   std::uint64_t idleValue_ = 0;
   std::array<std::uint64_t, kBackBuffers> backbufferFence_{};
   HANDLE event_ = nullptr;
   HWND window_ = nullptr;
   UINT width_ = 0;
   UINT height_ = 0;
   bool mvDebug_ = false;
   bool active_ = false;
   FrameGenMode requestedMode_ = FrameGenMode::Off;
   std::unique_ptr<IFrameGenBackend> backend_;
   std::unique_ptr<RayTracingRenderer> raytracing_;
   std::string raytracingStatus_ = "unavailable";
   std::unique_ptr<NeuralRenderer> neural_;
   std::string neuralStatus_ = "unavailable";
   std::string fallbackReason_;
   std::string error_;
};

}  // namespace prismshade::windows

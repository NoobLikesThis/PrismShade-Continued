#pragma once

#include "../platform/MSWin32.h"
#include "MSDepthProbe.h"
#include "MSFrameGenBackend.h"
#include "MSMotionVectors.h"
#include "MSWeatherSystem.h"
#include "../transport/MSColorPacket.h"
#include "../transport/MSDepthPacket.h"
#include "../bridge/MSRingLayout.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <memory>
#include <string>
#include <vector>

namespace prismshade::windows {

class InteropPresenter;

class OverlayRender {
   friend struct ColorRingTestAccess;
public:
   OverlayRender();
   ~OverlayRender();
   // `allowInterop` enables the D3D11->D3D12 present bridge when a companion
   // flip-model swapchain can be created on the window. False keeps the D3D11
   // bitblt swapchain path unchanged (tests, preview and check modes use it).
   bool initialize(HWND window, std::uint64_t adapter, bool allowInterop = false,
      FrameGenMode frameGenMode = FrameGenMode::Off);
   // True when the D3D12 flip-model presenter is driving the window.
   bool interop_active() const;
   const char *presenter_backend() const;
   const char *bridge_error() const;
   FrameGenTelemetry frame_gen_telemetry() const;
   const char *frame_gen_fallback_reason() const;
   // Slice 2: camera-driven depth + motion vector pass and MV debug view.
   void set_motion_vectors_enabled(bool enabled) { motionVectorsEnabled_ = enabled; }
   void set_mv_debug(bool enabled);
   void set_menu_open(bool open) { menuOpen_ = open; }
   void set_framegen_live_config(bool enabled, std::uint32_t numFramesToGenerate, bool allowUnderUi,
      UpscaleMode upscaleMode = UpscaleMode::Off, bool autoBypass = false, bool performanceMode = false)
   {
      frameGenLiveEnabled_ = enabled;
      frameGenNumToGenerate_ = numFramesToGenerate > 0 ? numFramesToGenerate : 1u;
      frameGenAllowUnderUi_ = allowUnderUi;
      frameGenAutoBypass_ = autoBypass;
      performanceMode_ = performanceMode;
      if (!autoBypass) {
         fgAutoBypassActive_ = false;
         fgAutoBypassCandidateSince_ = 0;
      }
      upscaleMode_ = upscaleMode;
      dlaaLiveEnabled_ = (upscaleMode != UpscaleMode::Off);
      if (upscaleMode == UpscaleMode::Off) underUiDlaaActive_ = false;
   }
   bool performance_mode() const { return performanceMode_; }
   bool prepare_under_ui_half_res(ID3D11Texture2D *sceneColour, ID3D11Texture2D *sceneDepth,
      ID3D11Texture2D *&halfColourOut, ID3D11Texture2D *&halfDepthOut);
   bool finish_under_ui_half_res(ID3D11Texture2D *sceneColour, bool sharpen = true);
   void set_camera(const float world_to_view[12], float projection_x, float projection_y,
      float near_plane, float vertical_fov_radians, float aspect, bool valid);
   const MotionVectorFrame &motion_vector_frame() const { return mvFrame_; }
   const MotionVectorDiagnostics &motion_vector_diagnostics() const
   {
      return cameraHistory_.diagnostics();
   }
   // `renderHeight` is the height the swap chain renders at. When it is larger
   // than the window, Present scales the result down to the window.
   bool resize(UINT width, UINT height, UINT renderHeight = 0);
   bool import_color(const ColorFrame &frame);
   // The host side of the frame ring (MV's direction): this process owns the
   // shared colour surfaces, the client opens them by name and copies its
   // presented frame into the next slot.  Returns false when the page cannot be
   // created, in which case the window capture stays the colour source.
   bool start_color_ring(DWORD process);
   bool color_ring_live() const { return ringLive_; }
   long ring_error() const { return ringError_; }
   std::uint64_t ring_requests() const { return ringRequests_; }
   std::uint64_t ring_layouts() const { return ringLayouts_; }
   std::uint64_t ring_client_entries() const { return ringClientEntries_; }
   UINT ring_width() const { return ringWidth_; }
   UINT ring_height() const { return ringHeight_; }
   // A captured window frame (ADR 0038): the region of `frame` at `left`,
   // `top` becomes the scene color. There is no depth on this path.
   bool import_capture(ID3D11Texture2D *frame, UINT left, UINT top, UINT width, UINT height);
   // The capture's own size, so the shader can sharpen in source pixels rather
   // than output ones. Set whenever the frame is imported.
   void set_source_size(UINT width, UINT height)
   {
      sourceWidth_ = width;
      sourceHeight_ = height;
      // Scaling in either direction: up needs a sharpen, down needs a real filter
      // or it aliases. The two passes are mutually exclusive.
      const bool valid = width != 0 && height != 0;
      downscale_ = valid && (width > width_ || height > height_);
      upscale_ = valid && !downscale_ && (width != width_ || height != height_);
   }
   // Frame generation: present an interpolated frame before each real one, so the
   // display sees two per captured frame. Capped at 2x by design - past that the
   // ghosting costs more than the smoothness buys. With the own engine attached
   // the chain runs once per client frame into post-FX targets and the final pass
   // cross-fades those processed frames, so both Presents stay aligned.
   void set_frame_generation(bool enabled)
   {
      frameGeneration_ = enabled;
      if (!frameGeneration_) {
         previousColor_.Reset();
         previousColorView_.Reset();
         postFxPreviousValid_ = false;
      }
   }
   // Display period from the overlay's monitor, used to skip the interpolated
   // present when the client already runs too close to the refresh rate for a
   // second frame to fit. Zero leaves the gate off (tests and unknown displays).
   void set_display_refresh(double seconds)
   {
      displayRefreshMs_ = seconds > 0.0 ? seconds * 1000.0 : 0.0;
   }
   // The scene viewport the client rendered the 3D depth into, in depth-target
   // pixels (dynamic resolution: top-left sub-rect of a full-size target).
   // A zero or out-of-range rect keeps the last valid mapping for the current
   // session, generation and depth-surface size instead of snapping to identity.
   void set_scene_depth_rect(std::uint64_t left, std::uint64_t top,
      std::uint64_t right, std::uint64_t bottom)
   {
      if (pairedDepthWidth_ == 0 || pairedDepthHeight_ == 0) return;
      if (depthRectSurfaceWidth_ != pairedDepthWidth_
          || depthRectSurfaceHeight_ != pairedDepthHeight_) {
         clear_depth_rect();
         depthRectSurfaceWidth_ = pairedDepthWidth_;
         depthRectSurfaceHeight_ = pairedDepthHeight_;
      }
      if (right <= left || bottom <= top) return;
      // The stub crops its shared depth surface to the scene rect.  When the
      // paired depth texture already has the rect's shape, the whole texture
      // is the scene and the rect's full-target origin must not be applied a
      // second time.  This compares before clipping: the cropped rect lives at
      // its full-target origin, which is usually outside the cropped texture.
      if (right - left == pairedDepthWidth_ && bottom - top == pairedDepthHeight_) {
         depthRectUV_[0] = 0.0f;
         depthRectUV_[1] = 0.0f;
         depthRectUV_[2] = 1.0f;
         depthRectUV_[3] = 1.0f;
         depthRectValid_ = true;
         return;
      }
      if (right > pairedDepthWidth_) right = pairedDepthWidth_;
      if (bottom > pairedDepthHeight_) bottom = pairedDepthHeight_;
      if (right <= left || bottom <= top) return;
      const float width = static_cast<float>(pairedDepthWidth_);
      const float height = static_cast<float>(pairedDepthHeight_);
      depthRectUV_[0] = static_cast<float>(left) / width;
      depthRectUV_[1] = static_cast<float>(top) / height;
      depthRectUV_[2] = static_cast<float>(right - left) / width;
      depthRectUV_[3] = static_cast<float>(bottom - top) / height;
      depthRectValid_ = true;
   }
   // Resample a scene depth surface into the full-size output depth attachment
   // using the scene viewport rect.  The under-UI scene service hands the engine
   // the client's raw shared depth; when graphics quality renders the scene at a
   // smaller or sub-rect size that depth must be remapped to the composite size
   // exactly as the over-UI raw pass does.  Returns the full-size depth texture
   // (owned by this renderer) or nullptr on failure.
   ID3D11Texture2D *resample_scene_depth(ID3D11ShaderResourceView *colourSrv,
      ID3D11ShaderResourceView *depthSrv, UINT sourceWidth, UINT sourceHeight,
      const int rect[4]);
   // Builds the full-size under-UI camera motion-vector texture (and advances
   // underUiCameraHistory_ once per scene frame).  When renderTexture is false
   // (no installed FX samples the MOTION semantic), only CPU camera history is
   // advanced, skipping the 8.3 MB texture allocation and full-screen MV pass.
   bool prepare_under_ui_motion(std::uint64_t frame, bool depthReady, bool renderTexture = true);
   ID3D11Texture2D *under_ui_motion_texture() const
   {
      return underUiMvTextureReady_ ? underUiMvTexture_.Get() : nullptr;
   }
   // Runs NVIDIA DLAA in-place on the pre-UI 3D scene texture (using the
   // resampled 0-lag scene depth in outputDepth_) so Roblox's HUD stays crisp.
   bool run_under_ui_dlaa(ID3D11Texture2D *sceneColour, std::uint64_t frame);
   // Hardware ray tracing (DXR) on the Under-UI scene.  Requires the interop
   // presenter's D3D12 device with DXR tier 1.0 and the frame prepared by
   // prepare_under_ui_motion; returns true when the scene texture was graded.
   bool raytracing_available() const;
   const char *raytracing_status() const;
   UINT raytracing_keyframes() const;
   bool run_under_ui_raytracing(ID3D11Texture2D *sceneColour, std::uint64_t frame,
      const float *settings9 = nullptr, std::uint32_t rtLayerMask = 0);
   // Fused Under-UI DLAA + Hardware DXR in a single D3D11->D3D12 submission when
   // NativeAA is active; falls back cleanly to sequential passes for scaled modes.
   bool run_under_ui_dlaa_and_raytracing(ID3D11Texture2D *sceneColour, std::uint64_t frame,
      const float *settings9, bool *dlaaRanOut = nullptr, bool *rtRanOut = nullptr,
      std::uint32_t rtLayerMask = 0);
   // Premultiplied Hardware DXR reflection texture produced when (rtLayerMask & 1) != 0,
   // bound to the engine's RAYTRACE semantic.
   ID3D11Texture2D *under_ui_raytrace_texture() const
   {
      return underUiRayTraceTexture_;
   }
   // Hardware DXR diffuse GI (RGB) + contact AO (A) texture produced when (rtLayerMask & 2) != 0,
   // bound to the engine's RAYTRACE_GI semantic.
   ID3D11Texture2D *under_ui_raytrace_gi_texture() const
   {
      return underUiRayTraceGiTexture_;
   }
   void set_weather_settings(const OverlayWeatherSettings &settings)
   {
      weatherSystem_.set_settings(settings);
   }
   const OverlayWeatherSettings &weather_settings() const { return weatherSystem_.settings(); }
   void invalidate_weather_views() { weatherSystem_.invalidate_external_views(); }
   bool run_under_ui_weather_pre(ID3D11Texture2D *sceneColour, ID3D11Texture2D *depthTexture, float timeSeconds);
   bool run_under_ui_weather_post(ID3D11Texture2D *sceneColour, ID3D11Texture2D *depthTexture, float timeSeconds);
   // Native D3D12 Neural Rendering (Turbo DLSS 5 NGX + Built-in AAA PrismNeural PBR).
   void set_neural_settings(const OverlayNeuralSettings &settings) { neuralSettings_ = settings; }
   const OverlayNeuralSettings &neural_settings() const { return neuralSettings_; }
   bool neural_available() const;
   bool neural_dlss5_available() const;
   bool neural_dlss5_active() const;
   const char *neural_status() const;
   UINT neural_working_width() const;
   UINT neural_working_height() const;
   bool run_under_ui_neural(ID3D11Texture2D *sceneColour, std::uint64_t frame);
   bool frame_generation() const { return frameGeneration_; }
   // Whether the last draw sampled a paired client depth (and therefore wrote
   // it into the depth attachment). A false here means the engine got a stale
   // attachment; surfaced on the FRAME log line.
   bool paired_depth_ready() const { return pairedDepthSrv_ != nullptr; }
   bool depth_sampled_last_draw() const { return lastDepthSampled_; }
   // Whether the last draw actually issued the interpolated Present. With
   // PrismShade effects on, each Present runs the effect chain, so the extra
   // Present is skipped while one Present alone fills the frame budget.
   bool frame_generation_active() const { return lastInterpolated_; }
   // What the swapchain actually is. A menu laid out for one size and presented at
   // another is the shape of a resize report.
   void present_size(UINT &width, UINT &height) const
   {
      width = width_;
      height = height_;
   }
   // The window's client height, which can be smaller than the swap chain's.
   UINT window_height() const { return windowHeight_; }
   // The chain the engine attaches to, after initialize() has created it.
   IDXGISwapChain *swapchain() const { return swap_.Get(); }
   // The engine's frame entry, resolved from PrismShadeEngine.dll by the overlay.
   using DrawFrameFn = int (*)(void *, void *, void *, void *, unsigned long long);
   void set_draw_frame(DrawFrameFn entry) { drawFrame_ = entry; }
   // Renders the engine chain into a private target (post-FX frame generation).
   using DrawFrameToFn = int (*)(void *, void *, unsigned long long);
   void set_draw_frame_to(DrawFrameToFn entry) { drawFrameTo_ = entry; }
   // Whether an enabled effect samples DEPTH; interpolated Presents are skipped
   // while true so a cross-faded frame never carries a single frame's depth.
   using UsesDepthFn = int (*)();
   void set_uses_depth(UsesDepthFn entry) { usesDepth_ = entry; }
   // Under-UI presentation: the client stub has already graded the 3D scene
   // below its UI, so the overlay must not run its own effect chain and must
   // not cross-fade over the composited frame.  The frame-generation extra
   // Present is skipped too: it could only repeat this frame, and a repeat is
   // a full pass for no new pixel.  It still draws the client colour and the
   // PrismShade menu.  Set per pass from the stub-acknowledged feed state.
   void set_under_ui(bool enabled) {
      if (underUi_ != enabled) {
         postFxPreviousValid_ = false;
         if (!enabled) underUiDlaaActive_ = false;
      }
      underUi_ = enabled;
   }
   bool under_ui_active() const { return underUi_; }
   // The menu draws on the back buffer the overlay just composed.
   using DrawMenuFn = void (*)(ID3D11Texture2D *);
   void set_draw_menu(DrawMenuFn entry) { drawMenu_ = entry; }
   // True when the last menu render emitted ImGui draw vertices.
   using MenuHasContentFn = int (*)();
   void set_menu_has_content(MenuHasContentFn entry) { menuHasContent_ = entry; }
   // Drops the engine's and menu's cached back-buffer views before ResizeBuffers.
   using ReleaseTargetsFn = void (*)();
   void set_release_targets(ReleaseTargetsFn entry) { releaseTargets_ = entry; }
   // Called by the overlay after draw(): draws the menu on the back buffer.
   void draw_menu();
   // Presents the menu on its own when no captured frame was drawn this pass.
   void present();
   // The device and context the engine is initialised on.
   ID3D11Device *engine_device() const { return device_.Get(); }
   ID3D11DeviceContext *engine_context() const { return context_.Get(); }
   bool upload_depth(const DepthHeader &header, const std::vector<float> &pixels);
   // Takes the game's own depth surface as a shared GPU texture: opened on this
   // device, sampled directly, and bound to the DEPTH semantic in place of a
   // reconstruction.  Returns false when the handle cannot be opened (wrong
   // adapter, dead producer), in which case the reconstruction stays in use.
   bool adopt_shared_depth(const DepthHeader &header);
   bool shared_depth_live() const { return sharedDepthSrv_ != nullptr; }
   // Why the last shared-surface open failed, for the log. E_INVALIDARG is the
   // usual wrong-adapter or wrong-format answer; 0x887A0004 is unsupported.
   long shared_error() const { return sharedError_; }
   bool preview();
   // `waitForRefresh` presents on the next refresh; without it the frame goes
   // to the window at once and DWM shows the newest at its next composition,
   // which is how the window capture path, paced by the frames it receives,
   // keeps a frame from waiting a refresh before it is presented.
   // `exposeDriverDepth` is false while PrismShade's own effects are on: the depth
   // attachment is left unbound then, so the driver's filter module has nothing
   // to spend its depth passes on. PrismShade's effects still get the client's
   // surface through the add-on's own binding.
   bool draw(bool depthReady, bool waitForRefresh, bool exposeDriverDepth = true);
   bool check_color();
   bool check_depth();
   // The scene color at one pixel, for the capture control: BGRA bytes.
   bool read_color(UINT x, UINT y, unsigned char *bgra);
   // The frame as the recorder needs it: colour rows top down and the depth the
   // frame was drawn with, both on the CPU. Only called while a recording runs.
   bool read_frame(std::vector<std::uint8_t> &bgra, std::vector<float> &depth, UINT &width, UINT &height);
   // Same readback from an explicit colour + depth texture pair (used by Under-UI
   // recording to capture the raw pre-UI composite and its exact 0-lag depth).
   bool read_frame_from(ID3D11Texture2D *colourTex, ID3D11Texture2D *depthTex,
      std::vector<std::uint8_t> &bgra, std::vector<float> &depth, UINT &width, UINT &height);
   // BGRA rows, top down, from any texture on this device - the recorder uses it
   // to read the overlay's own presented window, which is the only surface that
   // carries PrismShade's effects.
   bool read_texture(ID3D11Texture2D *texture, std::vector<std::uint8_t> &bgra, UINT &width, UINT &height);
   ID3D11Device *device() const { return device_.Get(); }
   // The depth-stencil the overlay writes this frame, as a shader resource so
   // the PrismShade add-on can bind it to the DEPTH semantic and effects sample it
   // directly instead of guessing which draw carried the game's own depth.
   ID3D11ShaderResourceView *depth_shader_view() const
   {
      // A client that disconnected leaves its last shared depth open. Once the
      // producer stops, the attachment is cleared; effects must sample that, not
      // the stale buffer that was on screen when the session ended.
      if (!depthFresh_) return outputDepthSrv_.Get();
      // While the output is scaled, the colour on screen is one capture behind the
      // depth the client just published. An effect that reads depth (a rim light,
      // an AO pass) would draw against the next frame and sit one edge off. The
      // mirror below keeps the pair on the same frame.
      // While PrismShade's effects are on the driver attachment is withheld, so the
      // held copy is no longer refreshed: handing it to an effect would blur
      // against the frame that was up when effects were switched on.  Effects
      // get the live surface; the held copy is the driver's timing, kept for
      // when the attachment is exposed again.
      // With the colour one capture behind, the matching depth is the held
      // copy - and it is refreshed every frame now, whether the attachment is
      // exposed or not, so it is no longer the frozen frame that broke DOF.
      // Client colour: the shared surface is the client's own depth for the frame
      // being drawn, sampled with the output's UVs, so it is aligned at any scale -
      // softer only when the game renders smaller, never a frame out. The attachment
      // is a resampled copy of it and the held copy is a frame older; neither is both
      // present and aligned once the game upscales.
      // Client colour pairs its own depth surface with the colour slot; the
      // attachment holds that paired depth resampled to the output, never the
      // live shared depth or a capture-era held copy.
      if (clientColour_) return outputDepthSrv_.Get();
      if (directColour_ && sharedDepthSrv_ != nullptr) return sharedDepthSrv_.Get();
      if (!directColour_ && previousDepthValid_ && previousDepthSrv_ != nullptr) {
         return previousDepthSrv_.Get();
      }
      return outputDepthSrv_.Get();
   }
   // True when depth_shader_view() is a real surface the add-on can bind.
   bool depth_shader_ready() const { return depth_shader_view() != nullptr; }
   // Whether a GPU-sampled frame of that depth passed validation, so the menu
   // can say the depth is real instead of guessing from a header.
   bool depth_validated() const { return probe_.validated(); }
   // Whether DXGI accepted the two-frame queue (both frame-generation
   // Presents fit without serialising; one made Present block).
   bool frame_latency_limited() const { return frameLatencyLimited_; }
   HRESULT last_result() const { return lastResult_; }
   // Presents issued since start-up: with frame generation on this is twice the
   // captured frame count, and it is the number the display actually sees.
   std::uint64_t presented() const { return presented_; }
   // Interpolated Presents DXGI refused because the queue still held the
   // previous frame: the extra draw ran and nothing was shown.
   std::uint64_t dropped_presents() const { return droppedPresents_; }
   UINT last_depth_bands() const { return lastDepthBands_; }
   bool last_depth_copied() const { return lastDepthCopied_; }
   std::uint64_t copied_index() const { return copiedIndex_; }
   // Milliseconds the last Present call itself blocked.  Timing only: the draw
   // average already contains it, and the split names which side is the ceiling.
   double present_call_ms() const { return presentCallMs_; }
   // Import accounting: how often the overlay called, how often it got a key,
   // and how often the keyed mutex refused.  A gap here is the fps ceiling.
   std::uint64_t import_calls() const { return importCalls_; }
   std::uint64_t import_ok() const { return importOk_; }
   std::uint64_t import_busy() const { return importBusy_; }
   // Client frames imported and then superseded or discarded before a draw:
   // the overlay is being paced below the client rate, or a failed import
   // cleared a pending frame.  Explicit so a skipped frame is never silent.
   std::uint64_t skipped_frames() const { return skippedFrames_; }

private:
   bool service_color_ring();
   bool acquire_ring_color();
   void release_ring_color();
   bool ensure_postfx_targets();
   void reset_postfx_targets();
   void draw_menu_to_ui();
   void begin_interop_frame();
   void render_motion_vectors();
   bool ensure_under_ui_mv_targets();
   void release_under_ui_mv_targets();
   bool blit_srv_to_rtv(ID3D11ShaderResourceView *srcSrv, ID3D11RenderTargetView *dstRtv,
      UINT dstW, UINT dstH, bool bilinear);
   bool draw_standalone_motion(ID3D11RenderTargetView *mvRtv, ID3D11RenderTargetView *depthRtv,
      const MotionVectorFrame &uMv, UINT renderW, UINT renderH);
   ID3D11ShaderResourceView *cached_scene_srv(ID3D11Texture2D *tex);
   ID3D11RenderTargetView *cached_scene_rtv(ID3D11Texture2D *tex);
   void clear_cached_scene_views();
   bool succeeded(HRESULT result) { lastResult_ = result; return SUCCEEDED(result); }
   HRESULT lastResult_ = S_OK;
   bool frameLatencyLimited_ = false;
   template<class Type> using Pointer = Microsoft::WRL::ComPtr<Type>;
   Pointer<ID3D11Device> device_;
   Pointer<ID3D11DeviceContext> context_;
   Pointer<IDXGISwapChain1> swap_;
   // D3D11->D3D12 passthrough presenter; null when the bridge is off or failed
   // to initialize and swap_ is the D3D11 bitblt swapchain.
   std::unique_ptr<InteropPresenter> presenter_;
   std::string bridgeError_;
   Pointer<ID3D11Texture2D> interopColourTex_;
   Pointer<ID3D11Texture2D> uiTarget_;
   Pointer<ID3D11RenderTargetView> uiTargetView_;
   static constexpr std::size_t kUiSlotCapacity = 4;
   bool uiSlotClean_[kUiSlotCapacity] = {};
   bool lastUiHasContent_ = false;
   bool interopPending_ = false;
   Pointer<ID3D11RenderTargetView> mvTargetView_;
   Pointer<ID3D11RenderTargetView> depthTargetView_;
   Pointer<ID3D11PixelShader> mvPixel_;
   Pointer<ID3D11Buffer> mvBuffer_;
   CameraHistory cameraHistory_;
   CameraHistory underUiCameraHistory_;
   CameraInput cameraInput_;
   MotionVectorFrame mvFrame_;
   // Under-UI motion vectors for ray tracing/accumulation: full-size
   // R16G16_FLOAT texture, built once per scene request from outputDepth_.
   Pointer<ID3D11Texture2D> underUiMvTexture_;
   Pointer<ID3D11RenderTargetView> underUiMvRtv_;
   MotionVectorFrame underUiMvFrame_{};
   std::uint64_t underUiMvSequence_ = 0;
   bool underUiMvFrameReady_ = false;
   bool underUiMvTextureReady_ = false;
   bool underUiServicedThisDraw_ = false;
   ID3D11Texture2D *underUiRayTraceTexture_ = nullptr;
   ID3D11Texture2D *underUiRayTraceGiTexture_ = nullptr;
   bool motionVectorsEnabled_ = false;
   bool mvDebug_ = false;
   bool menuOpen_ = false;
   bool frameGenLiveEnabled_ = true;
   std::uint32_t frameGenNumToGenerate_ = 1;
   bool frameGenAllowUnderUi_ = true;
   bool frameGenAutoBypass_ = false;
   bool performanceMode_ = false;
   bool fgAutoBypassActive_ = false;
   unsigned long long fgAutoBypassCandidateSince_ = 0;
   double clientFrameIntervalMs_ = 0.0;
   std::uint64_t lastClientFrameIndex_ = 0;
   unsigned long long lastClientFrameTick_ = 0;
   Microsoft::WRL::ComPtr<ID3D11Texture2D> perfHalfColour_;
   Microsoft::WRL::ComPtr<ID3D11RenderTargetView> perfHalfColourRtv_;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> perfHalfColourSrv_;
   Microsoft::WRL::ComPtr<ID3D11Texture2D> perfHalfDepth_;
   Microsoft::WRL::ComPtr<ID3D11DepthStencilView> perfHalfDepthDsv_;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> perfHalfDepthSrv_;
   UINT perfHalfWidth_ = 0;
   UINT perfHalfHeight_ = 0;
   bool ensure_perf_half_targets(UINT fullW, UINT fullH);
   void reset_perf_half_targets();
   bool dlaaLiveEnabled_ = false;
   UpscaleMode upscaleMode_ = UpscaleMode::Off;
   bool underUiDlaaActive_ = false;
   Pointer<ID3D11VertexShader> vertex_;
   Pointer<ID3D11PixelShader> pixel_;
   Pointer<ID3D11PixelShader> pixelPoint_;
   Pointer<ID3D11PixelShader> pixelPointDepth_;
   Pointer<ID3D11PixelShader> pixelFinal_;
   Pointer<ID3D11PixelShader> pixelDepthOnly_;
   Pointer<ID3D11SamplerState> sampler_;
   Pointer<ID3D11SamplerState> pointSampler_;
   Pointer<ID3D11Buffer> screenBuffer_;
   Pointer<ID3D11DepthStencilState> depthState_;
   // Depth already written by copying the client's surface in, so the shader's
   // own SV_Depth write must not overwrite it.
   Pointer<ID3D11DepthStencilState> depthKeepState_;
   // Depth disabled entirely for the colour-only final passes.
   Pointer<ID3D11DepthStencilState> depthOffState_;
   DepthProbe probe_;
   Pointer<ID3D11RenderTargetView> output_;
   Pointer<ID3D11Texture2D> outputDepth_;
   // Static: a renderer is recreated when the adapter or the mode changes, and
   // the bindings must survive that.
   static inline DrawFrameFn drawFrame_ = nullptr;
   static inline DrawFrameToFn drawFrameTo_ = nullptr;
   static inline UsesDepthFn usesDepth_ = nullptr;
   static inline bool underUi_ = false;
   static inline DrawMenuFn drawMenu_ = nullptr;
   static inline MenuHasContentFn menuHasContent_ = nullptr;
   static inline ReleaseTargetsFn releaseTargets_ = nullptr;
   Pointer<ID3D11DepthStencilView> outputDepthView_;
   Pointer<ID3D11ShaderResourceView> outputDepthSrv_;
   Pointer<ID3D11Texture2D> sharedDepth_;
   Pointer<ID3D11ShaderResourceView> sharedDepthSrv_;
   long sharedError_ = 0;
   // The previous frame's client depth, kept while the output is scaled. The
   // upscaler holds the colour back a frame; this holds the depth with it.
   Pointer<ID3D11Texture2D> previousDepth_;
   Pointer<ID3D11ShaderResourceView> previousDepthSrv_;
   bool previousDepthValid_ = false;
   // Present only when the producer published a keyed-mutex surface.  Held for
   // the length of one draw with a bounded wait: if the producer is gone the
   // frame falls back to the uploaded depth instead of blocking.
   Pointer<IDXGIKeyedMutex> sharedDepthOwnership_;
   std::uint64_t sharedDepthHandle_ = 0;
   // A client that alternates between two views would otherwise rebuild this
   // surface on every frame - new open, new view, new key - which reads as
   // flicker. The documented rule is three consecutive sightings before a shape
   // change is accepted; the first adoption is immediate.
   std::uint64_t pendingDepthHandle_ = 0;
   unsigned pendingDepthSightings_ = 0;
   Pointer<ID3D11Texture2D> shared_;
   Pointer<IDXGIKeyedMutex> ownership_;
   Pointer<ID3D11Texture2D> color_;
   // True when the client renders at one resolution and presents at another: the
   // game's own upscaler, not the overlay's supersampling. The depth surface then
   // has the render size while the colour on screen has the output size, and the
   // held copy is the one that matches the client's own frame.
   bool clientScaled_ = false;
   Pointer<ID3D11ShaderResourceView> colorView_;
   // The client publishes colour into two alternating shared surfaces so its
   // copy never waits on this side.  Each one is opened once and kept.
   struct ColourSlot {
      std::uint64_t handle = 0;
      std::uint64_t lastIndex = 0;
      Pointer<ID3D11Texture2D> shared;
      Pointer<IDXGIKeyedMutex> ownership;
      Pointer<ID3D11ShaderResourceView> sharedView;
      // The depth surface from the same stub ring slot, published with this
      // colour handle: both describe one client frame.
      std::uint64_t depthHandle = 0;
      UINT depthWidth = 0;
      UINT depthHeight = 0;
      Pointer<ID3D11Texture2D> depthShared;
      Pointer<ID3D11ShaderResourceView> depthView;
   };
   // One cache entry per stub colour/depth ring slot (8 handles).
   ColourSlot colourSlots_[8];
   // MV's shape: the key is taken before sampling and released after the draw,
   // so the surface is sampled in place instead of copied into our own texture.
   Pointer<IDXGIKeyedMutex> heldColour_;
   // The paired depth surface of the client frame currently imported.
   Pointer<ID3D11Texture2D> pairedDepthTexture_;
   Pointer<ID3D11ShaderResourceView> pairedDepthSrv_;
   UINT pairedDepthWidth_ = 0;
   UINT pairedDepthHeight_ = 0;
   float depthRectUV_[4] = {0.0f, 0.0f, 1.0f, 1.0f};
   // Last valid rect is scoped to one depth-surface shape; generator/session
   // changes and swap-chain resizes clear it back to identity.
   bool depthRectValid_ = false;
   UINT depthRectSurfaceWidth_ = 0;
   UINT depthRectSurfaceHeight_ = 0;
   void clear_depth_rect()
   {
      depthRectUV_[0] = depthRectUV_[1] = 0.0f;
      depthRectUV_[2] = depthRectUV_[3] = 1.0f;
      depthRectValid_ = false;
      depthRectSurfaceWidth_ = 0;
      depthRectSurfaceHeight_ = 0;
   }
   bool lastDepthSampled_ = false;
   void release_held_colour();
   // Clears the current colour source and its paired depth views together.  A
   // failure after the key is released must never leave a surface that draw()
   // would still sample.
   void drop_color_source();
   // Counts a frame that was imported but replaced or discarded before draw()
   // presented it, once per sequence number.
   void account_unpresented()
   {
      if (colorSequence_ > lastDrawnSequence_ && colorSequence_ > lastAccountedSequence_) {
         ++skippedFrames_;
         lastAccountedSequence_ = colorSequence_;
      }
   }
   // One black pixel, sampled when no frame has arrived. PrismShade draws its menu
   // through this swapchain, so the overlay presents even with nothing to show.
   Pointer<ID3D11Texture2D> blank_;
   Pointer<ID3D11ShaderResourceView> blankView_;
   // The previous captured frame, for the interpolated present.
   Pointer<ID3D11Texture2D> previousColor_;
   Pointer<ID3D11ShaderResourceView> previousColorView_;
   // Post-effect targets for manual PrismShade rendering: the effect chain runs
   // once into one of these, then the upscaler and frame-generation blend read
   // the effected frames instead of re-running PrismShade on every Present.
   Pointer<ID3D11Texture2D> postFxTexture_[2];
   Pointer<ID3D11ShaderResourceView> postFxView_[2];
   Pointer<ID3D11RenderTargetView> postFxTarget_[2];
   Pointer<ID3D11RenderTargetView> postFxTargetSrgb_[2];
   int postFxCurrent_ = 0;
   bool postFxPreviousValid_ = false;
   bool postFxReady_ = false;
   // The interpolated present is a cross-fade of two frames, so anything that
   // moved ghosts. A 32x32 crop of the centre is read back once per frame and
   // the extra present is only made while that crop barely changed.
   Pointer<ID3D11Texture2D> motionStaging_;
   std::vector<std::uint8_t> previousMotion_;
   // Scratch for the readback rows, swapped with previousMotion_ each frame so
   // the per-frame compare allocates nothing after the first crop.
   std::vector<std::uint8_t> motionCurrent_;
   std::uint64_t motionIndex_ = 0;
   UINT motionWidth_ = 0;
   UINT motionHeight_ = 0;
   DXGI_FORMAT motionFormat_ = DXGI_FORMAT_UNKNOWN;
   // A crop copied but not yet read: the map is retried without waiting.
   bool motionPending_ = false;
   float motion_ = 255.0f;
   bool haveMotion_ = false;
   bool interpolation_safe();
   bool ensure_previous_color();
   // Shape of color_, updated where the source texture is set, so the per-frame
   // lazy copy check does not issue two COM GetDesc calls every frame.
   UINT colorWidth_ = 0;
   UINT colorHeight_ = 0;
   DXGI_FORMAT colorFormat_ = DXGI_FORMAT_UNKNOWN;
   bool previousColorPresent_ = false;
   UINT previousColorWidth_ = 0;
   UINT previousColorHeight_ = 0;
   DXGI_FORMAT previousColorFormat_ = DXGI_FORMAT_UNKNOWN;
   bool frameGeneration_ = false;
   std::uint64_t colorSequence_ = 0;
   std::uint64_t lastDrawnSequence_ = 0;
   std::uint64_t lastAccountedSequence_ = 0;
   std::uint64_t skippedFrames_ = 0;
   bool depthFresh_ = false;
   Pointer<ID3D11Texture2D> depth_;
   Pointer<ID3D11ShaderResourceView> depthView_;
   // Reused across uploads: resampling a small take up to output size is a
   // full-frame float buffer that would otherwise allocate on every take.
   std::vector<float> depthResample_;
   std::vector<std::uint32_t> depthResampleX_;
   UINT depthResampleSrcW_ = 0;
   UINT depthResampleDstW_ = 0;
   std::uint64_t lastUploadedDepthFrame_ = 0;
   UINT lastUploadedDepthW_ = 0;
   UINT lastUploadedDepthH_ = 0;
   Pointer<ID3D11Texture2D> controlReadback_;
   Pointer<ID3D11Texture2D> recordColor_;
   Pointer<ID3D11Texture2D> recordDepth_;
   Pointer<ID3D11Texture2D> controlDepthReadback_;
   std::uint64_t sharedHandle_ = 0;
   std::uint64_t copiedIndex_ = 0;
   double presentCallMs_ = 0.0;
   // Smoothed client frame interval, from successful colour imports.
   double sourceIntervalMs_ = 0.0;
   double displayRefreshMs_ = 0.0;
   unsigned long long lastImportTick_ = 0;
   bool lastInterpolated_ = false;
   std::uint64_t importCalls_ = 0;
   std::uint64_t importOk_ = 0;
   std::uint64_t importBusy_ = 0;
   std::uint64_t presented_ = 0;
   std::uint64_t droppedPresents_ = 0;
   UINT lastDepthBands_ = 0;
   bool lastDepthCopied_ = false;
   std::uint64_t generation_ = 0;
   std::uint64_t session_ = 0;
   UINT width_ = 640;
   UINT height_ = 360;
   UINT windowHeight_ = 0;
   UINT sourceWidth_ = 0;
   UINT sourceHeight_ = 0;
   bool upscale_ = false;
   // Output sharpening requested through outputHeight: applied at the window's
   // own resolution instead of growing the swapchain and paying 1.78x effect cost.
   bool sharpenOutput_ = false;
   // The capture is larger than the output: a downscale is a supersample, so it
   // must be filtered rather than point-sampled.
   bool downscale_ = false;
   // The host side of the frame ring: the shared colour surfaces, the client's
   // request and publish cursors, and the slot held for the draw.  When the
   // presented colour came from the ring it is the client's current frame, so
   // the depth pairing uses the current depth rather than the held one.
   psring::Record *ring_ = nullptr;
   HANDLE ringSection_ = nullptr;
   std::uint64_t ringRequestSeen_ = 0;
   std::uint64_t ringPublishSeen_ = 0;
   std::uint64_t lastRingPublishDrawn_ = 0;
   std::uint64_t ringPublishedLayout_ = 0;
   ULONGLONG ringPublishedMilliseconds_ = 0;
   ULONGLONG ringRetryAt_ = 0;
   UINT ringWidth_ = 0;
   UINT ringHeight_ = 0;
   DXGI_FORMAT ringFormat_ = DXGI_FORMAT_UNKNOWN;
   Pointer<ID3D11Texture2D> ringTexture_[psring::kSlots];
   Pointer<ID3D11ShaderResourceView> ringView_[psring::kSlots];
   Pointer<IDXGIKeyedMutex> ringKey_[psring::kSlots];
   int ringSlot_ = -1;
   int ringHeld_ = -1;
   bool ringLive_ = false;
   bool directColour_ = false;
   // True while the colour source is the client's shared surface (import_color).
   bool clientColour_ = false;
   bool exposeDepth_ = true;
   long ringError_ = 0;
   std::uint64_t ringRequests_ = 0;
   std::uint64_t ringLayouts_ = 0;
   std::uint64_t ringClientEntries_ = 0;
   struct CachedSceneView {
      ID3D11Texture2D *texture = nullptr;
      Pointer<ID3D11ShaderResourceView> srv;
      Pointer<ID3D11RenderTargetView> rtv;
   };
   static constexpr std::size_t kSceneViewCacheSize = 4;
   CachedSceneView sceneViewCache_[kSceneViewCacheSize]{};
   std::size_t sceneViewCacheNext_ = 0;
   WeatherSystem weatherSystem_;
   OverlayNeuralSettings neuralSettings_{};
};

// Cross-module handoff for the PrismShade add-on, which runs in this same process
// but cannot see this object.  Returns the live depth view, or null once the
// overlay is gone, so a stale add-on frame binds nothing rather than a dead
// resource.
ID3D11ShaderResourceView *overlay_depth_shader_view();

}

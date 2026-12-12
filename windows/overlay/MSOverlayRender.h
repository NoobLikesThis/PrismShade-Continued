#pragma once

#include "../platform/MSWin32.h"
#include "MSDepthProbe.h"
#include "../transport/MSColorPacket.h"
#include "../transport/MSDepthPacket.h"
#include "../bridge/MSRingLayout.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <vector>

namespace prismshade::windows {

class OverlayRender {
   friend struct ColorRingTestAccess;
public:
   ~OverlayRender();
   bool initialize(HWND window, std::uint64_t adapter);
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
      // or it aliases.
      upscale_ = width != 0 && height != 0 && (width != width_ || height != height_);
      downscale_ = width != 0 && height != 0 && width > width_;
   }
   // Frame generation: present an interpolated frame before each real one, so the
   // display sees two per captured frame. Capped at 2x by design - past that the
   // ghosting costs more than the smoothness buys.
   void set_frame_generation(bool enabled) { frameGeneration_ = enabled; }
   bool frame_generation() const { return frameGeneration_; }
   // What the swapchain actually is. A menu laid out for one size and presented at
   // another is the shape of a resize report.
   void present_size(UINT &width, UINT &height) const
   {
      width = width_;
      height = height_;
   }
   // The window's client height, which can be smaller than the swap chain's.
   UINT window_height() const { return windowHeight_; }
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
   // `exposeDriverDepth` is false while ReShade's own effects are on: the depth
   // attachment is left unbound then, so the driver's filter module has nothing
   // to spend its depth passes on. ReShade's effects still get the client's
   // surface through the add-on's own binding.
   bool draw(bool depthReady, bool waitForRefresh, bool exposeDriverDepth = true);
   bool check_color();
   bool check_depth();
   // The scene color at one pixel, for the capture control: BGRA bytes.
   bool read_color(UINT x, UINT y, unsigned char *bgra);
   // The frame as the recorder needs it: colour rows top down and the depth the
   // frame was drawn with, both on the CPU. Only called while a recording runs.
   bool read_frame(std::vector<std::uint8_t> &bgra, std::vector<float> &depth, UINT &width, UINT &height);
   // BGRA rows, top down, from any texture on this device - the recorder uses it
   // to read the overlay's own presented window, which is the only surface that
   // carries ReShade's effects.
   bool read_texture(ID3D11Texture2D *texture, std::vector<std::uint8_t> &bgra, UINT &width, UINT &height);
   ID3D11Device *device() const { return device_.Get(); }
   // The depth-stencil the overlay writes this frame, as a shader resource so
   // the ReShade add-on can bind it to the DEPTH semantic and effects sample it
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
      // While ReShade's effects are on the driver attachment is withheld, so the
      // held copy is no longer refreshed: handing it to an effect would blur
      // against the frame that was up when effects were switched on.  Effects
      // get the live surface; the held copy is the driver's timing, kept for
      // when the attachment is exposed again.
      // With the colour one capture behind, the matching depth is the held
      // copy - and it is refreshed every frame now, whether the attachment is
      // exposed or not, so it is no longer the frozen frame that broke DOF.
      if (directColour_) return outputDepthSrv_.Get();
      // The ring presents the client's current frame, so its depth is the
      // current one too; only the capture path needs the held pair.
      if (!directColour_ && upscale_ && depthCopyBound_ < 2
         && depthCopies_[depthCopyBound_].view != nullptr) {
         return depthCopies_[depthCopyBound_].view.Get();
      }
      return outputDepthSrv_.Get();
   }
   // Whether a GPU-sampled frame of that depth passed validation, so the menu
   // can say the depth is real instead of guessing from a header.
   bool depth_validated() const { return probe_.validated(); }
   // Whether DXGI accepted a frame queue of one.
   bool frame_latency_limited() const { return frameLatencyLimited_; }
   HRESULT last_result() const { return lastResult_; }
   // Presents issued since start-up: with frame generation on this is twice the
   // captured frame count, and it is the number the display actually sees.
   std::uint64_t presented() const { return presented_; }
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

private:
   bool service_color_ring();
   bool acquire_ring_color();
   void release_ring_color();
   bool succeeded(HRESULT result) { lastResult_ = result; return SUCCEEDED(result); }
   HRESULT lastResult_ = S_OK;
   bool frameLatencyLimited_ = false;
   template<class Type> using Pointer = Microsoft::WRL::ComPtr<Type>;
   Pointer<ID3D11Device> device_;
   Pointer<ID3D11DeviceContext> context_;
   Pointer<IDXGISwapChain1> swap_;
   Pointer<ID3D11VertexShader> vertex_;
   Pointer<ID3D11PixelShader> pixel_;
   Pointer<ID3D11SamplerState> sampler_;
   Pointer<ID3D11Buffer> screenBuffer_;
   Pointer<ID3D11DepthStencilState> depthState_;
   // Depth already written by copying the client's surface in, so the shader's
   // own SV_Depth write must not overwrite it.
   Pointer<ID3D11DepthStencilState> depthKeepState_;
   DepthProbe probe_;
   Pointer<ID3D11RenderTargetView> output_;
   Pointer<ID3D11Texture2D> outputDepth_;
   Pointer<ID3D11DepthStencilView> outputDepthView_;
   Pointer<ID3D11ShaderResourceView> outputDepthSrv_;
   Pointer<ID3D11Texture2D> sharedDepth_;
   Pointer<ID3D11ShaderResourceView> sharedDepthSrv_;
   long sharedError_ = 0;
   // The previous frame's client depth, kept while the output is scaled. The
   // upscaler holds the colour back a frame; this holds the depth with it.
   // The client writes ONE depth surface; by the time this side draws, that
   // surface may already hold the next frame - a depth image leading the
   // colour on screen by one frame, which puts a rim light off its object.
   // Keep the last two copies, each tagged with the client's own frame
   // number, and bind the copy whose frame equals the colour being drawn.
   // MV's exact-frame pairing, without its event handshake.
   struct DepthCopy {
      Pointer<ID3D11Texture2D> texture;
      Pointer<ID3D11ShaderResourceView> view;
      std::uint64_t frame = 0;
   };
   DepthCopy depthCopies_[2];
   unsigned depthCopyNext_ = 0;
   unsigned depthCopyBound_ = ~0u;
   // One-frame colour delay copies.  Written on import, the other one drawn on
   // the next frame, so the colour trails the client by exactly one frame.
   struct ColourCopy {
      Pointer<ID3D11Texture2D> texture;
      Pointer<ID3D11ShaderResourceView> view;
   };
   ColourCopy colourCopies_[2];
   unsigned colourCopyNext_ = 0;
   unsigned colourCopyBound_ = ~0u;
   std::uint64_t colourFrame_ = 0;
   std::uint64_t depthFrame_ = 0;
   // Present only when the producer published a keyed-mutex surface.  Held for
   // the length of one draw with a bounded wait: if the producer is gone the
   // frame falls back to the uploaded depth instead of blocking.
   Pointer<IDXGIKeyedMutex> sharedDepthOwnership_;
   std::uint64_t sharedDepthHandle_ = 0;
   // The client alternates depth surfaces by design, so each handle is opened
   // once and kept.  The old rule waited for three consecutive sightings of a
   // new handle before switching, which an alternating client never gives it:
   // depth stayed on the first surface while the client wrote the other one, a
   // frame behind for SSR and friends.  Same shape as the colour slots above.
   struct SharedDepthSlot {
      std::uint64_t handle = 0;
      std::uint64_t frame = 0;
      Pointer<ID3D11Texture2D> shared;
      Pointer<ID3D11ShaderResourceView> view;
      Pointer<IDXGIKeyedMutex> ownership;
   };
   SharedDepthSlot depthSlots_[4];
   unsigned depthSlotCount_ = 0;
   unsigned activeDepthSlot_ = ~0u;
   // The last handle offered that was not already held, and what opening it
   // returned: a second surface that fails to open would otherwise look
   // exactly like a producer that only ever publishes one.
   std::uint64_t sharedAttemptHandle_ = 0;
   long sharedAttemptResult_ = 0;
public:
   // Picks the depth whose client frame is the newest one not ahead of the
   // colour about to be drawn.  Depth and colour are produced by different
   // threads, so the newest depth can belong to a frame the colour has not
   // reached; sampling it is exactly the depth-ahead-of-colour skew that made
   // effects look misaligned during motion.
   void match_depth_to_frame(std::uint64_t colourFrame);
   // Copy the client's shared depth right now, in the same pass as the colour
   // import, and bind that copy for the coming draw.  Taken at one instant there
   // is nothing to pair by number: both surfaces are the client's newest frame.
   bool capture_depth_snapshot();
   // Direct evidence for the depth pairing: every surface the reader holds and
   // which one is bound.  Printed in the status line so a log shows the
   // alternation instead of it having to be inferred.
   unsigned depth_slot_count() const { return depthSlotCount_; }
   unsigned active_depth_slot() const { return activeDepthSlot_; }
   std::uint64_t depth_slot_handle(unsigned index) const
   { return index < depthSlotCount_ ? depthSlots_[index].handle : 0; }
   std::uint64_t depth_attempt_handle() const { return sharedAttemptHandle_; }
   long depth_attempt_result() const { return sharedAttemptResult_; }
   // Pairing evidence, printed in the status line: the client frame the colour
   // being drawn belongs to, the frame the shared surface currently holds, and
   // the frame of the private copy actually bound for the effects.
   std::uint64_t colour_frame() const { return colourFrame_; }
   std::uint64_t depth_frame() const { return depthFrame_; }
   std::uint64_t bound_depth_frame() const
   { return activeDepthSlot_ < depthSlotCount_ ? depthSlots_[activeDepthSlot_].frame : 0; }
private:
   Pointer<ID3D11Texture2D> shared_;
   Pointer<IDXGIKeyedMutex> ownership_;
   Pointer<ID3D11Texture2D> color_;
   Pointer<ID3D11ShaderResourceView> colorView_;
   // The client publishes colour into two alternating shared surfaces so its
   // copy never waits on this side.  Each one is opened once and kept.
   struct ColourSlot {
      std::uint64_t handle = 0;
      std::uint64_t lastIndex = 0;
      Pointer<ID3D11Texture2D> shared;
      Pointer<IDXGIKeyedMutex> ownership;
      Pointer<ID3D11ShaderResourceView> sharedView;
   };
   ColourSlot colourSlots_[5];
   // MV's shape: the key is taken before sampling and released after the draw,
   // so the surface is sampled in place instead of copied into our own texture.
   Pointer<IDXGIKeyedMutex> heldColour_;
   void release_held_colour();
   // One black pixel, sampled when no frame has arrived. ReShade draws its menu
   // through this swapchain, so the overlay presents even with nothing to show.
   Pointer<ID3D11Texture2D> blank_;
   Pointer<ID3D11ShaderResourceView> blankView_;
   // The previous captured frame, for the interpolated present.
   Pointer<ID3D11Texture2D> previousColor_;
   Pointer<ID3D11ShaderResourceView> previousColorView_;
   // The interpolated present is a cross-fade of two frames, so anything that
   // moved ghosts. A 32x32 crop of the centre is read back once per frame and
   // the extra present is only made while that crop barely changed.
   Pointer<ID3D11Texture2D> motionStaging_;
   std::vector<std::uint8_t> previousMotion_;
   std::uint64_t motionIndex_ = 0;
   UINT motionWidth_ = 0;
   UINT motionHeight_ = 0;
   DXGI_FORMAT motionFormat_ = DXGI_FORMAT_UNKNOWN;
   float motion_ = 255.0f;
   bool haveMotion_ = false;
   bool interpolation_safe();
   bool frameGeneration_ = false;
   bool depthFresh_ = false;
   Pointer<ID3D11Texture2D> depth_;
   Pointer<ID3D11ShaderResourceView> depthView_;
   Pointer<ID3D11Texture2D> controlReadback_;
   Pointer<ID3D11Texture2D> recordColor_;
   Pointer<ID3D11Texture2D> recordDepth_;
   Pointer<ID3D11Texture2D> controlDepthReadback_;
   std::uint64_t sharedHandle_ = 0;
   std::uint64_t copiedIndex_ = 0;
   // Measured client frame interval, from the colour records themselves, so the
   // keyed-mutex wait follows the client's rate instead of a 60 fps constant.
   std::uint64_t lastImportTick_ = 0;
   double frameIntervalMs_ = 16.0;
   double presentCallMs_ = 0.0;
   std::uint64_t importCalls_ = 0;
   std::uint64_t importOk_ = 0;
   std::uint64_t importBusy_ = 0;
   std::uint64_t presented_ = 0;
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
   bool exposeDepth_ = true;
   long ringError_ = 0;
   std::uint64_t ringRequests_ = 0;
   std::uint64_t ringLayouts_ = 0;
   std::uint64_t ringClientEntries_ = 0;
};

// Cross-module handoff for the ReShade add-on, which runs in this same process
// but cannot see this object.  Returns the live depth view, or null once the
// overlay is gone, so a stale add-on frame binds nothing rather than a dead
// resource.
ID3D11ShaderResourceView *overlay_depth_shader_view();
// The depth-frame offset this session is running with, for the log.
int overlay_depth_offset();

}

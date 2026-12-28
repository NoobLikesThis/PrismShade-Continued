#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "MSWindowsHost.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace prismshade::windows {

struct NeuralFrameParams {
   UINT width = 0;
   UINT height = 0;
   bool hasDepth = false;
   bool hasMotion = false;
   bool reset = true;
   UINT frameIndex = 0;
   float projX = 0.0f;       // Optional real camera projection X (0 -> default 70 deg FOV)
   float projY = 0.0f;       // Optional real camera projection Y
   float nearPlane = 0.1f;   // Reversed-Z near plane
   bool hasWorldCamera = false;
   float invViewProj[16]{};
   float cameraPos[3]{};
   float worldUpView[3]{0.0f, 1.0f, 0.0f};
   OverlayNeuralSettings settings{};
};

// Native D3D12 Neural Rendering & AAA PrismNeural PBR engine.
// Runs directly inside InteropPresenter's existing D3D12 command list —
// zero ReShade add-ons, zero OptiScaler hijacking, zero software optical flow,
// true Under-UI 3D-scene execution.
class NeuralRenderer {
public:
   static constexpr UINT kUploadFrames = 2;

   NeuralRenderer();
   ~NeuralRenderer();
   NeuralRenderer(const NeuralRenderer &) = delete;
   NeuralRenderer &operator=(const NeuralRenderer &) = delete;

   bool initialize(ID3D12Device *device, const std::vector<std::filesystem::path> &searchPaths,
      std::string *statusOut = nullptr);
   void shutdown();
   void release_size_resources();

   bool available() const { return computeReady_; }
   bool dlss5_ngx_available() const { return ngxReady_ && !ngxCreateFailedPermanent_ && !dlssnrDllPath_.empty(); }
   bool dlss5_active_last_frame() const { return lastUsedDlss5_; }
   const char *status() const { return status_.c_str(); }
   const char *active_backend_name() const { return activeBackend_.c_str(); }
   const std::filesystem::path &dlssnr_dll_path() const { return dlssnrDllPath_; }
   UINT working_width() const { return lastUsedDlss5_ ? workWidth_ : relightW_; }
   UINT working_height() const { return lastUsedDlss5_ ? workHeight_ : relightH_; }

   // Records the full pass onto `list`:
   //   - `colour` (R8G8B8A8_UNORM), `depth` (R32_FLOAT, optional), `motion` (R16G16_FLOAT, optional)
   //     must be in D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE.
   //   - `output` (R8G8B8A8_UNORM) must be in D3D12_RESOURCE_STATE_UNORDERED_ACCESS.
   bool render(ID3D12GraphicsCommandList *list, ID3D12Resource *colour, DXGI_FORMAT colourFormat,
      ID3D12Resource *depth, ID3D12Resource *motion, ID3D12Resource *output,
      const NeuralFrameParams &params);

private:
   struct NgxApi;

   bool init_compute_pipelines(std::string *error);
   bool init_ngx_runtime(const std::vector<std::filesystem::path> &searchPaths, std::string *detail);
   bool ensure_work_resources(UINT fullW, UINT fullH, UINT workW, UINT workH, bool needSecondPass);
   bool ensure_relight_resources(UINT fullW, UINT fullH, UINT halfW, UINT halfH);
   bool ensure_ngx_features(ID3D12GraphicsCommandList *list, UINT workW, UINT workH,
      const OverlayNeuralSettings &settings);
   void release_ngx_features();

   bool render_dlss5_ngx(ID3D12GraphicsCommandList *list, ID3D12Resource *colour, DXGI_FORMAT colourFormat,
      ID3D12Resource *depth, ID3D12Resource *motion, ID3D12Resource *output,
      const NeuralFrameParams &params, UINT workW, UINT workH, bool foveated, float effScale);
   bool render_prism_neural_pbr(ID3D12GraphicsCommandList *list, ID3D12Resource *colour, DXGI_FORMAT colourFormat,
      ID3D12Resource *depth, ID3D12Resource *motion, ID3D12Resource *output,
      const NeuralFrameParams &params, UINT halfW, UINT halfH,
      UINT passIndex, UINT totalPasses, UINT slot);

   ID3D12Device *device_ = nullptr;
   bool computeReady_ = false;
   bool ngxReady_ = false;
   bool ngxCreateFailedPermanent_ = false;
   bool lastUsedDlss5_ = false;
   std::string status_ = "uninitialized";
   std::string activeBackend_ = "off";
   std::filesystem::path dlssnrDllPath_;
   std::vector<std::filesystem::path> searchPaths_;

   Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSig_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> psoEncode_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> psoCompose_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> psoEstimateLight_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> psoBuildPyramid_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> psoLightField_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> psoTemporal_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> psoBloomDown_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> psoBloomUp_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> psoNeuralComposite_;
   Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> descHeap_;
   UINT descSize_ = 0;

   // Up to 10 sequential passes per frame (16 x 256-byte CB slots per pass so all
   // dispatches across all passes in one command list have independent CBs).
   static constexpr UINT kMaxNeuralPasses = 10;
   static constexpr UINT kCbSlotsPerFrame = 16 * kMaxNeuralPasses;
   Microsoft::WRL::ComPtr<ID3D12Resource> cbUpload_[kUploadFrames];
   std::uint8_t *cbMapped_[kUploadFrames]{};
   UINT frameSlot_ = 0;

   // Working-resolution textures for DLSS 5 NGX (lazy)
   UINT fullWidth_ = 0;
   UINT fullHeight_ = 0;
   UINT workWidth_ = 0;
   UINT workHeight_ = 0;
   Microsoft::WRL::ComPtr<ID3D12Resource> workColor_;
   Microsoft::WRL::ComPtr<ID3D12Resource> workOutputA_;
   Microsoft::WRL::ComPtr<ID3D12Resource> workOutputB_;
   Microsoft::WRL::ComPtr<ID3D12Resource> workDepth_;
   Microsoft::WRL::ComPtr<ID3D12Resource> workMotion_;
   D3D12_RESOURCE_STATES workColorState_ = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES workOutputAState_ = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES workOutputBState_ = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES workDepthState_ = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES workMotionState_ = D3D12_RESOURCE_STATE_COMMON;

   // AAA PrismNeural PBR resources (lazy — 0 VRAM when disabled!)
   UINT relightW_ = 0;
   UINT relightH_ = 0;
   UINT bloomW_[3]{};
   UINT bloomH_[3]{};
   Microsoft::WRL::ComPtr<ID3D12Resource> lightStateBuf_[2];
   D3D12_RESOURCE_STATES lightStateBufState_[2]{D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
   UINT lightStateIdx_ = 0;

   Microsoft::WRL::ComPtr<ID3D12Resource> relightBounce_;
   Microsoft::WRL::ComPtr<ID3D12Resource> relightSpec_;
   Microsoft::WRL::ComPtr<ID3D12Resource> relightHalfDepth_;
   Microsoft::WRL::ComPtr<ID3D12Resource> relightHistBounce_[2];
   Microsoft::WRL::ComPtr<ID3D12Resource> relightHistSpec_[2];
   Microsoft::WRL::ComPtr<ID3D12Resource> bloomExtract_;   // half-res bright pass
   Microsoft::WRL::ComPtr<ID3D12Resource> bloomDown_[3];   // 1/4, 1/8, 1/16
   Microsoft::WRL::ComPtr<ID3D12Resource> bloomUp_[2];     // 1/8, 1/4
   D3D12_RESOURCE_STATES relightBounceState_ = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES relightSpecState_ = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES relightHalfDepthState_ = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES relightHistBounceState_[2]{D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
   D3D12_RESOURCE_STATES relightHistSpecState_[2]{D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
   D3D12_RESOURCE_STATES bloomExtractState_ = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES bloomDownState_[3]{
      D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
   D3D12_RESOURCE_STATES bloomUpState_[2]{
      D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
   UINT relightHistIndex_ = 0;
   bool relightHistValid_ = false;
   Microsoft::WRL::ComPtr<ID3D12Resource> relightPingPong_;
   UINT relightPingPongW_ = 0;
   UINT relightPingPongH_ = 0;
   DXGI_FORMAT relightPingPongFmt_ = DXGI_FORMAT_UNKNOWN;
   D3D12_RESOURCE_STATES relightPingPongState_ = D3D12_RESOURCE_STATE_COMMON;

   // NGX Feature 18 runtime & latched creation config
   std::unique_ptr<NgxApi> ngx_;
   UINT ngxFeatWidth_ = 0;
   UINT ngxFeatHeight_ = 0;
   std::uint32_t ngxFeatPreset_ = 0xFFFFFFFFu;
   std::uint32_t ngxFeatStyle_ = 0xFFFFFFFFu;
   std::uint32_t ngxFeatPasses_ = 0;
   std::uint32_t ngxFeatAutoMask_ = 0xFFFFFFFFu;
   bool ngxNeedReset_ = true;
};

}  // namespace prismshade::windows

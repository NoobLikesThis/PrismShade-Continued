#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <string>

namespace prismshade::windows {

// Per-frame camera inputs for the DXR pass.  Matrices are row-major, matching
// CameraState.view_proj / inv_view_proj (column-vector: clip = M * world).
struct RayTracingCamera {
   const float *invViewProj = nullptr;  // 16 floats
   const float *viewProj = nullptr;     // 16 floats
   const float *cameraPosition = nullptr;  // 3 floats, world space
   const float *cameraForward = nullptr;   // optional 3 floats, normalized world forward
};

struct RayTracingFrameParams {
   UINT width = 0;
   UINT height = 0;
   RayTracingCamera camera{};
   bool reset = true;
   UINT frameIndex = 0;
   float reflectionStrength = 1.0f;
   float roughness = 0.10f;
   float aoRadius = 12.0f;
   float aoStrength = 0.55f;
   float giStrength = 0.30f;
   float temporalBlend = 0.85f;
   float rayLength = 1000.0f;
   int aoSamples = 2;
   bool worldCacheEnabled = true;
};

// D3D12 World-Space Hardware Ray Tracing (DXR 1.1) pass for the Under-UI scene.
//
// Solves SSR's off-screen/occlusion limits with three world-space caches on GPU:
//   1. An 8-slot persistent World-Space Keyframe BLAS/TLAS ring (1 live BLAS +
//      up to 7 cached world-space meshes from recent camera angles/positions),
//      with AnyHit live-depth free-space carving so moved objects never ghost.
//   2. A 64x32x64 toroidal 3D World-Space Radiance Voxel Clipmap around the
//      camera for reflections/GI beyond the 8 keyframes.
//   3. A 256x256 persistent 360-degree World-Space Octahedral Sky Probe.
//
// Reflections and GI/AO are traced demodulated and cleaned by a motion-vector
// temporal + edge-aware spatial bilateral denoiser before physical compositing
// onto the unblurred live scene texture.
class RayTracingRenderer {
public:
   static constexpr UINT kKeyframeSlots = 8;

   RayTracingRenderer();
   ~RayTracingRenderer();
   RayTracingRenderer(const RayTracingRenderer &) = delete;
   RayTracingRenderer &operator=(const RayTracingRenderer &) = delete;

   bool initialize(ID3D12Device *device, std::string *reason);
   void shutdown();
   void release_size_resources();
   bool available() const { return available_; }
   const char *status() const { return status_.c_str(); }
   UINT active_keyframe_count() const;

   // Records the whole pass on `list`: colour/depth/motion must be in
   // ALL_SHADER_RESOURCE, output in UNORDERED_ACCESS.  The pass manages its own
   // keyframe/voxel/sky/history resources and leaves them in reusable states.
   bool render(ID3D12GraphicsCommandList *list, ID3D12Resource *colour, DXGI_FORMAT colourFormat,
      ID3D12Resource *depth, ID3D12Resource *motion, ID3D12Resource *output,
      const RayTracingFrameParams &params);

private:
   struct KeyframeSlot {
      Microsoft::WRL::ComPtr<ID3D12Resource> vertexBuffer;
      Microsoft::WRL::ComPtr<ID3D12Resource> indexBuffer;
      Microsoft::WRL::ComPtr<ID3D12Resource> blasResult;
      Microsoft::WRL::ComPtr<ID3D12Resource> colourTex;
      D3D12_RESOURCE_STATES geometryState = D3D12_RESOURCE_STATE_COMMON;
      D3D12_RESOURCE_STATES colourState = D3D12_RESOURCE_STATE_COMMON;
      float viewProj[16]{};
      float cameraPos[3]{};
      float cameraForward[3]{0.0f, 0.0f, -1.0f};
      UINT64 capturedFrame = 0;
      bool valid = false;
   };

   bool ensure_size(UINT width, UINT height, std::string *reason);
   bool ensure_world_caches(std::string *reason);
   void invalidate_world_cache();
   void release_pipeline();
   UINT pick_next_live_slot(const float camPos[3], const float camForward[3]) const;
   bool should_keep_as_keyframe(const float camPos[3], const float camForward[3]) const;

   Microsoft::WRL::ComPtr<ID3D12Device5> device_;
   Microsoft::WRL::ComPtr<ID3D12RootSignature> computeRoot_;
   Microsoft::WRL::ComPtr<ID3D12RootSignature> rtRoot_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> buildVerticesPso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> buildIndicesPso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> copyKeyframePso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> clearWorldCachePso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> updateSkyProbePso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> injectVoxelsPso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> scrollClearVoxelsPso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> denoiseCompositePso_;
   Microsoft::WRL::ComPtr<ID3D12StateObject> rtState_;
   Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap_;
   UINT descriptorSize_ = 0;

   Microsoft::WRL::ComPtr<ID3D12Resource> sbt_;
   D3D12_GPU_VIRTUAL_ADDRESS sbtRayGen_ = 0;
   D3D12_GPU_VIRTUAL_ADDRESS sbtMiss_ = 0;
   D3D12_GPU_VIRTUAL_ADDRESS sbtHitGroup_ = 0;

   Microsoft::WRL::ComPtr<ID3D12Resource> constants_;
   Microsoft::WRL::ComPtr<ID3D12Resource> keyframeConstants_;
   Microsoft::WRL::ComPtr<ID3D12Resource> scrollConstants_;

   // Persistent world-space caches (size-independent).
   Microsoft::WRL::ComPtr<ID3D12Resource> skyProbe_;
   Microsoft::WRL::ComPtr<ID3D12Resource> voxelGrid_;
   D3D12_RESOURCE_STATES skyProbeState_ = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES voxelGridState_ = D3D12_RESOURCE_STATE_COMMON;
   bool worldCachesReady_ = false;
   bool worldCachesNeedClear_ = true;
   int voxelCellOrigin_[3] = {0, 0, 0};
   bool voxelOriginValid_ = false;

   // Per-size buffers (rebuilt on resolution change).
   std::array<KeyframeSlot, kKeyframeSlots> keyframes_{};
   UINT liveSlot_ = 0;
   UINT64 frameCounter_ = 0;
   UINT64 lastCaptureFrame_ = 0;

   Microsoft::WRL::ComPtr<ID3D12Resource> blasScratch_;
   Microsoft::WRL::ComPtr<ID3D12Resource> instanceBuffer_;
   Microsoft::WRL::ComPtr<ID3D12Resource> tlasResult_;
   Microsoft::WRL::ComPtr<ID3D12Resource> tlasScratch_;

   Microsoft::WRL::ComPtr<ID3D12Resource> rawRefl_;
   Microsoft::WRL::ComPtr<ID3D12Resource> rawGiAo_;
   Microsoft::WRL::ComPtr<ID3D12Resource> historyRefl_[2];
   Microsoft::WRL::ComPtr<ID3D12Resource> historyGiAo_[2];
   Microsoft::WRL::ComPtr<ID3D12Resource> prevDepth_[2];
   D3D12_RESOURCE_STATES rawReflState_ = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES rawGiAoState_ = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES historyReflState_[2] = {
      D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
   D3D12_RESOURCE_STATES historyGiAoState_[2] = {
      D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
   D3D12_RESOURCE_STATES prevDepthState_[2] = {
      D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};

   UINT width_ = 0;
   UINT height_ = 0;
   UINT keyframeWidth_ = 0;
   UINT keyframeHeight_ = 0;
   UINT gridWidth_ = 0;
   UINT gridHeight_ = 0;
   UINT indexCount_ = 0;
   UINT vertexCount_ = 0;
   UINT historyIndex_ = 0;
   bool firstFrame_ = true;
   bool sized_ = false;
   bool available_ = false;
   std::string status_ = "unavailable";
};

}  // namespace prismshade::windows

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
   // Layer-only bitmask for installed FX shaders (0 = standalone composite for unit tests):
   //   bit 0 (1): export premultiplied reflections to `output` (RAYTRACE semantic)
   //   bit 1 (2): export diffuse GI + AO to `giOutput` (RAYTRACE_GI semantic)
   std::uint32_t raytraceLayerMask = 0;
   // Legacy convenience flag equivalent to raytraceLayerMask = 1 when mask is 0.
   bool raytraceLayerOnly = false;
};

// High-performance D3D12 World-Space Hardware Ray Tracing (DXR 1.1 Inline RayQuery)
// pass for the Under-UI scene, accelerating BVH traversal directly on hardware RT Cores.
//
// Architecture:
//   1. An 8-slot persistent World-Space Keyframe BLAS/TLAS ring:
//      - Live slot (mask 0x01, FORCE_OPAQUE, PREFER_FAST_BUILD) runs 100% in fixed-function
//        RT Core hardware with zero shader callbacks.
//      - Up to 7 cached world-space keyframe BLASes (mask 0x02, PREFER_FAST_TRACE)
//        run ALU-first candidate culling and inline live-depth free-space carving.
//   2. Full-resolution LDS-cached reflections (TraceReflections, cs_6_5 RayQuery)
//      + Half-resolution 2x2 Bayer diffuse GI/AO (TraceGiAo, cs_6_5 RayQuery).
//   3. Persistent 256x256 360-degree World-Space Octahedral Sky/Environment Probe
//      with 1-threadgroup ring precomputation (ComputeSkyProbeRing + CompleteSkyProbe).
//   4. Compile-time specialized LDS-cached bilateral denoise & composite permutations
//      (composite / reflection-only / GI-only / both-layers) with 7x7 half-res GI LDS cache.
class RayTracingRenderer {
public:
   static constexpr UINT kKeyframeSlots = 8;
   static constexpr UINT kUploadFrames = 2;
   static constexpr UINT kDescriptorsPerFrame = 56;
   static constexpr UINT kDescriptorCount = kDescriptorsPerFrame * kUploadFrames;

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
   // ALL_SHADER_RESOURCE, output (and optional giOutput) in UNORDERED_ACCESS.
   bool render(ID3D12GraphicsCommandList *list, ID3D12Resource *colour, DXGI_FORMAT colourFormat,
      ID3D12Resource *depth, ID3D12Resource *motion, ID3D12Resource *output,
      const RayTracingFrameParams &params, ID3D12Resource *giOutput = nullptr);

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

   struct CachedDescriptor {
      const void *resource = nullptr;
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
      UINT param = 0;
      std::uint8_t kind = 0;  // 0=empty, 1=tex2d_srv, 2=tex2d_uav, 3=tlas, 4=buf_uav
   };

   bool ensure_size(UINT width, UINT height, std::string *reason);
   bool ensure_refl_resources(std::string *reason);
   bool ensure_gi_resources(std::string *reason);
   bool ensure_world_caches(std::string *reason);
   void invalidate_world_cache();
   void invalidate_descriptor_cache();
   void release_pipeline();
   UINT pick_next_live_slot(const float camPos[3], const float camForward[3]) const;
   bool should_keep_as_keyframe(const float camPos[3], const float camForward[3]) const;

   Microsoft::WRL::ComPtr<ID3D12Device5> device_;
   Microsoft::WRL::ComPtr<ID3D12RootSignature> computeRoot_;
   Microsoft::WRL::ComPtr<ID3D12RootSignature> rtRoot_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> buildDepthMeshPso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> copyKeyframePso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> clearSkyProbePso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> updateSkyProbePso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> computeSkyRingPso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> completeSkyProbePso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> traceReflPso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> traceGiAoPso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> denoisePso_[4];
   Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap_;
   UINT descriptorSize_ = 0;
   std::array<CachedDescriptor, kDescriptorCount> descriptorCache_{};

   // Double-buffered upload resources (persistently mapped) so pipelined GPU frames never race on CPU writes.
   Microsoft::WRL::ComPtr<ID3D12Resource> constants_[kUploadFrames];
   Microsoft::WRL::ComPtr<ID3D12Resource> keyframeConstants_[kUploadFrames];
   Microsoft::WRL::ComPtr<ID3D12Resource> instanceBuffer_[kUploadFrames];
   void *constantsMapped_[kUploadFrames] = {nullptr, nullptr};
   void *keyframeConstantsMapped_[kUploadFrames] = {nullptr, nullptr};
   void *instanceBufferMapped_[kUploadFrames] = {nullptr, nullptr};

   // Persistent world-space sky probe caches (size-independent) + 1x1 dummy textures for inactive lazy layers.
   Microsoft::WRL::ComPtr<ID3D12Resource> skyProbe_;
   Microsoft::WRL::ComPtr<ID3D12Resource> skyProbeResolved_;
   Microsoft::WRL::ComPtr<ID3D12Resource> skyRingBuf_;
   Microsoft::WRL::ComPtr<ID3D12Resource> dummySrvTex_;
   Microsoft::WRL::ComPtr<ID3D12Resource> dummyUavTex_;
   D3D12_RESOURCE_STATES skyProbeState_ = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES skyProbeResolvedState_ = D3D12_RESOURCE_STATE_COMMON;
   D3D12_RESOURCE_STATES skyRingBufState_ = D3D12_RESOURCE_STATE_COMMON;
   bool worldCachesReady_ = false;
   bool worldCachesNeedClear_ = true;
   bool skyProbeResolvedValid_ = false;

   // Per-size buffers (rebuilt on resolution change).
   std::array<KeyframeSlot, kKeyframeSlots> keyframes_{};
   UINT liveSlot_ = 0;
   UINT64 frameCounter_ = 0;
   UINT64 lastCaptureFrame_ = 0;

   Microsoft::WRL::ComPtr<ID3D12Resource> blasScratch_;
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
   UINT reflWidth_ = 0;
   UINT reflHeight_ = 0;
   UINT giWidth_ = 0;
   UINT giHeight_ = 0;
   UINT keyframeWidth_ = 0;
   UINT keyframeHeight_ = 0;
   UINT gridWidth_ = 0;
   UINT gridHeight_ = 0;
   UINT indexCount_ = 0;
   UINT vertexCount_ = 0;
   UINT historyIndex_ = 0;
   bool firstFrame_ = true;
   bool sized_ = false;
   bool reflSized_ = false;
   bool giSized_ = false;
   bool available_ = false;
   std::string status_ = "unavailable";
};

}  // namespace prismshade::windows

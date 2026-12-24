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

#include <cstdint>
#include <string>

namespace prismshade::windows {

// Per-frame camera inputs for the DXR pass.  Matrices are row-major, matching
// CameraState.view_proj / inv_view_proj (column-vector: clip = M * world).
struct RayTracingCamera {
   const float *invViewProj = nullptr;  // 16 floats
   const float *viewProj = nullptr;     // 16 floats
   const float *cameraPosition = nullptr;  // 3 floats, world space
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
};

// D3D12 hardware ray tracing (DXR) pass for the Under-UI scene.
//
// The acceleration structure is a triangle grid reconstructed from the raw
// reversed-Z depth buffer through the measured inverse view-projection.  Each
// frame a compute pre-pass writes world-space vertices and indices; a DXR
// pipeline traces reflections, AO and a single diffuse bounce against the BLAS
// and writes the temporally accumulated result to the output UAV.
class RayTracingRenderer {
public:
   RayTracingRenderer();
   ~RayTracingRenderer();
   RayTracingRenderer(const RayTracingRenderer &) = delete;
   RayTracingRenderer &operator=(const RayTracingRenderer &) = delete;

   bool initialize(ID3D12Device *device, std::string *reason);
   void shutdown();
   void release_size_resources();
   bool available() const { return available_; }
   const char *status() const { return status_.c_str(); }

   // Records the whole pass on `list`: colour/depth/motion must be in
   // ALL_SHADER_RESOURCE, output in UNORDERED_ACCESS.  The pass manages its own
   // history/geometry/BLAS/TLAS resources and leaves them in reusable states.
   bool render(ID3D12GraphicsCommandList *list, ID3D12Resource *colour, DXGI_FORMAT colourFormat,
      ID3D12Resource *depth, ID3D12Resource *motion, ID3D12Resource *output,
      const RayTracingFrameParams &params);

private:
   bool ensure_size(UINT width, UINT height, std::string *reason);
   void release_pipeline();

   Microsoft::WRL::ComPtr<ID3D12Device5> device_;
   Microsoft::WRL::ComPtr<ID3D12RootSignature> prepassRoot_;
   Microsoft::WRL::ComPtr<ID3D12RootSignature> rtRoot_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> buildVerticesPso_;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> buildIndicesPso_;
   Microsoft::WRL::ComPtr<ID3D12StateObject> rtState_;
   Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap_;
   UINT descriptorSize_ = 0;

   Microsoft::WRL::ComPtr<ID3D12Resource> sbt_;
   D3D12_GPU_VIRTUAL_ADDRESS sbtRayGen_ = 0;
   D3D12_GPU_VIRTUAL_ADDRESS sbtMiss_ = 0;
   D3D12_GPU_VIRTUAL_ADDRESS sbtHitGroup_ = 0;

   Microsoft::WRL::ComPtr<ID3D12Resource> constants_;
   Microsoft::WRL::ComPtr<ID3D12Resource> history_[2];
   Microsoft::WRL::ComPtr<ID3D12Resource> vertexBuffer_;
   Microsoft::WRL::ComPtr<ID3D12Resource> indexBuffer_;
   Microsoft::WRL::ComPtr<ID3D12Resource> instanceBuffer_;
   Microsoft::WRL::ComPtr<ID3D12Resource> blasResult_;
   Microsoft::WRL::ComPtr<ID3D12Resource> blasScratch_;
   Microsoft::WRL::ComPtr<ID3D12Resource> tlasResult_;
   Microsoft::WRL::ComPtr<ID3D12Resource> tlasScratch_;

   D3D12_RESOURCE_STATES historyState_[2] = {
      D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
   D3D12_RESOURCE_STATES geometryState_ = D3D12_RESOURCE_STATE_COMMON;
   UINT width_ = 0;
   UINT height_ = 0;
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

#include "MSRayTracing.h"
#include "MSRayTracingDxil.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace prismshade::windows {

namespace {

// Shader-visible CBV_SRV_UAV descriptor heap layout (56 slots per frame):
//   0..12  DXR SRV table (t0..t12): Colour, Depth, Motion, TLAS, SkyProbeResolved, KeyframeColours[0..7]
//   13..14 DXR UAV table (u0..u1):  RawRefl, RawGiAo
//   15..22 Compute SRV table A (t0..t7): Colour, Depth, Motion, RawRefl, RawGiAo, HistReflR, HistGiAoR, PrevDepthR
//   23..27 Compute UAV table Geom (u0..u4): LiveVertex, LiveIndex, SkyProbeUav, (pad x2)
//   28..32 Compute UAV table Denoise (u0..u4): OutputUav, HistReflW, HistGiAoW, PrevDepthW, GiAoLayerOut
//   33..37 Compute UAV table Copy (u0..u4): KeyframeCopyDestUav, (pad x4)
//   38..42 Compute UAV table SkyRing (u0..u4): SkyRingBufUav, (pad x4)
//   43..47 Compute UAV table SkyResolve (u0..u4): SkyProbeResolvedUav, (pad x4)
//   48..55 Compute SRV table B (t0..t7): Colour, Depth, Motion, SkyProbeRaw, (pad x4)
constexpr UINT kSlotRtSrvBase = 0;
constexpr UINT kSlotRtColour = 0;
constexpr UINT kSlotRtDepth = 1;
constexpr UINT kSlotRtMotion = 2;
constexpr UINT kSlotRtTlas = 3;
constexpr UINT kSlotRtSkyProbe = 4;
constexpr UINT kSlotRtKeyframeBase = 5;  // 5..12

constexpr UINT kSlotRtUavBase = 13;
constexpr UINT kSlotRtRawReflUav = 13;
constexpr UINT kSlotRtRawGiAoUav = 14;

constexpr UINT kSlotCsSrvBase = 15;
constexpr UINT kSlotCsColour = 15;
constexpr UINT kSlotCsDepth = 16;
constexpr UINT kSlotCsMotion = 17;
constexpr UINT kSlotCsRawRefl = 18;
constexpr UINT kSlotCsRawGiAo = 19;
constexpr UINT kSlotCsHistReflR = 20;
constexpr UINT kSlotCsHistGiAoR = 21;
constexpr UINT kSlotCsPrevDepthR = 22;

constexpr UINT kSlotCsUavGeomBase = 23;
constexpr UINT kSlotCsVertexUav = 23;
constexpr UINT kSlotCsIndexUav = 24;
constexpr UINT kSlotCsSkyProbeUav = 25;

constexpr UINT kSlotCsUavDenoiseBase = 28;
constexpr UINT kSlotCsOutputUav = 28;
constexpr UINT kSlotCsHistReflW = 29;
constexpr UINT kSlotCsHistGiAoW = 30;
constexpr UINT kSlotCsPrevDepthW = 31;
constexpr UINT kSlotCsGiOutUav = 32;

constexpr UINT kSlotCsUavCopyBase = 33;
constexpr UINT kSlotCsKeyframeCopyUav = 33;

constexpr UINT kSlotCsUavSkyRingBase = 38;
constexpr UINT kSlotCsSkyRingUav = 38;

constexpr UINT kSlotCsUavSkyResolveBase = 43;
constexpr UINT kSlotCsSrvSkyResolveBase = 48;

static_assert(kSlotCsSrvSkyResolveBase + 8 == RayTracingRenderer::kDescriptorsPerFrame,
   "Descriptor layout mismatch");

// 480x270 adaptive-diagonal world-space depth mesh: 2.25x finer triangle grid
// eliminates coarse staircase silhouettes while keeping BLAS builds ~0.25 ms.
// 320x180 world-space BLAS grid (115K tris vs 259K -> 2.25x faster per-frame BLAS build & VRAM,
// while full-res Stage 0 SSR handles 100% of on-screen silhouettes at 1x1 pixel precision).
constexpr UINT kMaxGridWidth = 320;
constexpr UINT kMaxGridHeight = 180;
constexpr UINT kSkyProbeSize = 256;
constexpr UINT kSkyRingElements = 49;  // 48 ring taps + 1 indoor/validity summary

D3D12_RESOURCE_BARRIER transition_barrier(ID3D12Resource *resource,
   D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
   D3D12_RESOURCE_BARRIER barrier{};
   barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
   barrier.Transition.pResource = resource;
   barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
   barrier.Transition.StateBefore = before;
   barrier.Transition.StateAfter = after;
   return barrier;
}

D3D12_RESOURCE_BARRIER uav_barrier(ID3D12Resource *resource)
{
   D3D12_RESOURCE_BARRIER barrier{};
   barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
   barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
   barrier.UAV.pResource = resource;
   return barrier;
}

void push_transition(D3D12_RESOURCE_BARRIER *barriers, UINT &count, ID3D12Resource *resource,
   D3D12_RESOURCE_STATES &state, D3D12_RESOURCE_STATES after)
{
   if (state == after || resource == nullptr) return;
   barriers[count++] = transition_barrier(resource, state, after);
   state = after;
}

bool create_buffer(ID3D12Device *device, UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
   D3D12_RESOURCE_STATES state, D3D12_HEAP_TYPE heapType,
   Microsoft::WRL::ComPtr<ID3D12Resource> &resource)
{
   D3D12_HEAP_PROPERTIES heap{};
   heap.Type = heapType;
   heap.CreationNodeMask = 1;
   heap.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC desc{};
   desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
   desc.Width = bytes;
   desc.Height = 1;
   desc.DepthOrArraySize = 1;
   desc.MipLevels = 1;
   desc.Format = DXGI_FORMAT_UNKNOWN;
   desc.SampleDesc.Count = 1;
   desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
   desc.Flags = flags;
   return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
      state, nullptr, IID_PPV_ARGS(resource.ReleaseAndGetAddressOf())));
}

bool create_texture2d(ID3D12Device *device, UINT width, UINT height, DXGI_FORMAT format,
   D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
   Microsoft::WRL::ComPtr<ID3D12Resource> &resource)
{
   D3D12_HEAP_PROPERTIES heap{};
   heap.Type = D3D12_HEAP_TYPE_DEFAULT;
   heap.CreationNodeMask = 1;
   heap.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC desc{};
   desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
   desc.Width = width;
   desc.Height = height;
   desc.DepthOrArraySize = 1;
   desc.MipLevels = 1;
   desc.Format = format;
   desc.SampleDesc.Count = 1;
   desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
   desc.Flags = flags;
   return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
      state, nullptr, IID_PPV_ARGS(resource.ReleaseAndGetAddressOf())));
}

void extract_forward_from_inv_vp(const float invVP[16], const float camPos[3], float outForward[3])
{
   const float rx = invVP[0 * 4 + 3];
   const float ry = invVP[1 * 4 + 3];
   const float rz = invVP[2 * 4 + 3];
   const float rw = invVP[3 * 4 + 3];
   float fx = 0.0f, fy = 0.0f, fz = -1.0f;
   if (std::fabs(rw) > 1e-6f) {
      fx = rx / rw - camPos[0];
      fy = ry / rw - camPos[1];
      fz = rz / rw - camPos[2];
   } else {
      fx = rx;
      fy = ry;
      fz = rz;
   }
   const float len2 = fx * fx + fy * fy + fz * fz;
   if (len2 < 1e-6f) {
      const float hx = invVP[0 * 4 + 2] * 0.5f + invVP[0 * 4 + 3];
      const float hy = invVP[1 * 4 + 2] * 0.5f + invVP[1 * 4 + 3];
      const float hz = invVP[2 * 4 + 2] * 0.5f + invVP[2 * 4 + 3];
      const float hw = invVP[3 * 4 + 2] * 0.5f + invVP[3 * 4 + 3];
      if (std::fabs(hw) > 1e-6f) {
         fx = hx / hw - camPos[0];
         fy = hy / hw - camPos[1];
         fz = hz / hw - camPos[2];
      }
   }
   const float len = std::sqrt(fx * fx + fy * fy + fz * fz);
   if (len > 1e-5f) {
      outForward[0] = fx / len;
      outForward[1] = fy / len;
      outForward[2] = fz / len;
   } else {
      outForward[0] = 0.0f;
      outForward[1] = 0.0f;
      outForward[2] = -1.0f;
   }
}

struct TraceConstants {
   float invViewProj[16];
   float viewProj[16];
   float cameraPos[4];
   float grid[4];
   float rtParams[4];
   float rtParams2[4];
   float rtParams3[4];
   float screen[4];
   float reserved[4];
   float cacheParams[4];
};
static_assert(sizeof(TraceConstants) == 256, "TraceConstants size mismatch");

struct KeyframeGpuData {
   float viewProj[16];
   float camPosValid[4];
   float camForwardAge[4];
};
struct KeyframeConstants {
   KeyframeGpuData slots[RayTracingRenderer::kKeyframeSlots];
};
static_assert(sizeof(KeyframeConstants) == 768, "KeyframeConstants size mismatch");

}  // namespace

RayTracingRenderer::RayTracingRenderer() = default;

RayTracingRenderer::~RayTracingRenderer()
{
   shutdown();
}

UINT RayTracingRenderer::active_keyframe_count() const
{
   UINT count = 0;
   for (const auto &kf : keyframes_) {
      if (kf.valid) ++count;
   }
   return count;
}

void RayTracingRenderer::invalidate_world_cache()
{
   for (auto &kf : keyframes_) {
      kf.valid = false;
      kf.capturedFrame = 0;
   }
   liveSlot_ = 0;
   lastCaptureFrame_ = 0;
   worldCachesNeedClear_ = true;
   skyProbeResolvedValid_ = false;
   firstFrame_ = true;
}

void RayTracingRenderer::invalidate_descriptor_cache()
{
   descriptorCache_.fill(CachedDescriptor{});
}

void RayTracingRenderer::release_pipeline()
{
   for (auto &pso : denoisePso_) {
      pso.Reset();
   }
   traceGiAoPso_.Reset();
   traceReflPso_.Reset();
   completeSkyProbePso_.Reset();
   computeSkyRingPso_.Reset();
   updateSkyProbePso_.Reset();
   clearSkyProbePso_.Reset();
   copyKeyframePso_.Reset();
   buildDepthMeshPso_.Reset();
   rtRoot_.Reset();
   computeRoot_.Reset();
}

void RayTracingRenderer::release_size_resources()
{
   invalidate_descriptor_cache();
   for (auto &kf : keyframes_) {
      kf.vertexBuffer.Reset();
      kf.indexBuffer.Reset();
      kf.blasResult.Reset();
      kf.colourTex.Reset();
      kf.geometryState = D3D12_RESOURCE_STATE_COMMON;
      kf.colourState = D3D12_RESOURCE_STATE_COMMON;
      kf.valid = false;
      kf.capturedFrame = 0;
   }
   blasScratch_.Reset();
   for (UINT f = 0; f < kUploadFrames; ++f) {
      if (instanceBuffer_[f] && instanceBufferMapped_[f] != nullptr) {
         instanceBuffer_[f]->Unmap(0, nullptr);
         instanceBufferMapped_[f] = nullptr;
      }
      instanceBuffer_[f].Reset();
   }
   tlasResult_.Reset();
   tlasScratch_.Reset();
   rawRefl_.Reset();
   rawGiAo_.Reset();
   for (int i = 0; i < 2; ++i) {
      historyRefl_[i].Reset();
      historyGiAo_[i].Reset();
      prevDepth_[i].Reset();
      historyReflState_[i] = D3D12_RESOURCE_STATE_COMMON;
      historyGiAoState_[i] = D3D12_RESOURCE_STATE_COMMON;
      prevDepthState_[i] = D3D12_RESOURCE_STATE_COMMON;
   }
   rawReflState_ = D3D12_RESOURCE_STATE_COMMON;
   rawGiAoState_ = D3D12_RESOURCE_STATE_COMMON;
   liveSlot_ = 0;
   lastCaptureFrame_ = 0;
   width_ = 0;
   height_ = 0;
   reflWidth_ = 0;
   reflHeight_ = 0;
   giWidth_ = 0;
   giHeight_ = 0;
   keyframeWidth_ = 0;
   keyframeHeight_ = 0;
   gridWidth_ = 0;
   gridHeight_ = 0;
   indexCount_ = 0;
   vertexCount_ = 0;
   historyIndex_ = 0;
   firstFrame_ = true;
   sized_ = false;
   reflSized_ = false;
   giSized_ = false;
}

void RayTracingRenderer::shutdown()
{
   release_size_resources();
   dummyUavTex_.Reset();
   dummySrvTex_.Reset();
   skyRingBuf_.Reset();
   skyProbeResolved_.Reset();
   skyProbe_.Reset();
   skyRingBufState_ = D3D12_RESOURCE_STATE_COMMON;
   skyProbeResolvedState_ = D3D12_RESOURCE_STATE_COMMON;
   skyProbeState_ = D3D12_RESOURCE_STATE_COMMON;
   worldCachesReady_ = false;
   worldCachesNeedClear_ = true;
   skyProbeResolvedValid_ = false;
   for (UINT f = 0; f < kUploadFrames; ++f) {
      if (keyframeConstants_[f] && keyframeConstantsMapped_[f] != nullptr) {
         keyframeConstants_[f]->Unmap(0, nullptr);
         keyframeConstantsMapped_[f] = nullptr;
      }
      if (constants_[f] && constantsMapped_[f] != nullptr) {
         constants_[f]->Unmap(0, nullptr);
         constantsMapped_[f] = nullptr;
      }
      keyframeConstants_[f].Reset();
      constants_[f].Reset();
   }
   heap_.Reset();
   descriptorSize_ = 0;
   release_pipeline();
   device_.Reset();
   available_ = false;
   status_ = "unavailable";
}

bool RayTracingRenderer::initialize(ID3D12Device *device, std::string *reason)
{
   auto fail = [&](const std::string &why) {
      if (reason != nullptr) *reason = why;
      status_ = why;
      return false;
   };
   if (device == nullptr) return fail("no D3D12 device");
   if (FAILED(device->QueryInterface(IID_PPV_ARGS(device_.GetAddressOf())))) {
      return fail("ID3D12Device5 unavailable");
   }
   D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
   if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5)))
       || options5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1) {
      return fail("DXR raytracing tier 1.1 (RT Core inline RayQuery) unsupported on this adapter");
   }

   // --- 1. DXR Global Root Signature (t0..t12, u0..u1, b0, b1, s0 clamp) ---
   {
      D3D12_DESCRIPTOR_RANGE srvRange{};
      srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
      srvRange.NumDescriptors = 13;
      srvRange.BaseShaderRegister = 0;
      srvRange.RegisterSpace = 0;
      D3D12_DESCRIPTOR_RANGE uavRange{};
      uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
      uavRange.NumDescriptors = 2;
      uavRange.BaseShaderRegister = 0;
      uavRange.RegisterSpace = 0;
      D3D12_ROOT_PARAMETER parameters[4]{};
      parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameters[0].DescriptorTable.NumDescriptorRanges = 1;
      parameters[0].DescriptorTable.pDescriptorRanges = &srvRange;
      parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameters[1].DescriptorTable.NumDescriptorRanges = 1;
      parameters[1].DescriptorTable.pDescriptorRanges = &uavRange;
      parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameters[2].Descriptor.ShaderRegister = 0;
      parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameters[3].Descriptor.ShaderRegister = 1;
      parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

      D3D12_STATIC_SAMPLER_DESC sampler{};
      sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
      sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      sampler.MaxAnisotropy = 1;
      sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      sampler.MaxLOD = D3D12_FLOAT32_MAX;
      sampler.ShaderRegister = 0;
      sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

      D3D12_ROOT_SIGNATURE_DESC desc{};
      desc.NumParameters = 4;
      desc.pParameters = parameters;
      desc.NumStaticSamplers = 1;
      desc.pStaticSamplers = &sampler;
      Microsoft::WRL::ComPtr<ID3DBlob> blob, errors;
      if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
             blob.GetAddressOf(), errors.GetAddressOf()))
          || FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(),
             blob->GetBufferSize(), IID_PPV_ARGS(rtRoot_.GetAddressOf())))) {
         return fail("ray tracing global root signature creation failed");
      }
   }

   // --- 2. Shared Compute Root Signature (t0..t7, u0..u4, b0, root SRV t8, s0 clamp) ---
   {
      D3D12_DESCRIPTOR_RANGE srvRange{};
      srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
      srvRange.NumDescriptors = 8;
      srvRange.BaseShaderRegister = 0;
      D3D12_DESCRIPTOR_RANGE uavRange{};
      uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
      uavRange.NumDescriptors = 5;
      uavRange.BaseShaderRegister = 0;
      D3D12_ROOT_PARAMETER parameters[4]{};
      parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameters[0].DescriptorTable.NumDescriptorRanges = 1;
      parameters[0].DescriptorTable.pDescriptorRanges = &srvRange;
      parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameters[1].DescriptorTable.NumDescriptorRanges = 1;
      parameters[1].DescriptorTable.pDescriptorRanges = &uavRange;
      parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameters[2].Descriptor.ShaderRegister = 0;
      parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
      parameters[3].Descriptor.ShaderRegister = 8;
      parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

      D3D12_STATIC_SAMPLER_DESC sampler{};
      sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
      sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      sampler.MaxAnisotropy = 1;
      sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      sampler.MaxLOD = D3D12_FLOAT32_MAX;
      sampler.ShaderRegister = 0;
      sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

      D3D12_ROOT_SIGNATURE_DESC desc{};
      desc.NumParameters = 4;
      desc.pParameters = parameters;
      desc.NumStaticSamplers = 1;
      desc.pStaticSamplers = &sampler;
      Microsoft::WRL::ComPtr<ID3DBlob> blob, errors;
      if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
             blob.GetAddressOf(), errors.GetAddressOf()))
          || FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(),
             blob->GetBufferSize(), IID_PPV_ARGS(computeRoot_.GetAddressOf())))) {
         return fail("ray tracing compute root signature creation failed");
      }
   }

   // --- 3. All 12 Precompiled SM 6.5 DXIL Compute & DXR 1.1 PSOs (zero runtime D3DCompile!) ---
   auto make_dxil_cs = [&](ID3D12RootSignature *rootSig, const unsigned char *dxil, std::size_t bytes,
                           const char *label, Microsoft::WRL::ComPtr<ID3D12PipelineState> &pso) -> bool {
      D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
      desc.pRootSignature = rootSig;
      desc.CS = {dxil, bytes};
      if (FAILED(device_->CreateComputePipelineState(&desc, IID_PPV_ARGS(pso.ReleaseAndGetAddressOf())))) {
         status_ = std::string("DXR 1.1 compute PSO creation failed (") + label + ")";
         return false;
      }
      return true;
   };
   if (!make_dxil_cs(computeRoot_.Get(), kBuildDepthMeshDxil, kBuildDepthMeshDxilSize,
          "BuildDepthMesh", buildDepthMeshPso_)
       || !make_dxil_cs(computeRoot_.Get(), kClearSkyProbeDxil, kClearSkyProbeDxilSize,
          "ClearSkyProbe", clearSkyProbePso_)
       || !make_dxil_cs(computeRoot_.Get(), kUpdateSkyProbeDxil, kUpdateSkyProbeDxilSize,
          "UpdateSkyProbe", updateSkyProbePso_)
       || !make_dxil_cs(computeRoot_.Get(), kComputeSkyRingDxil, kComputeSkyRingDxilSize,
          "ComputeSkyProbeRing", computeSkyRingPso_)
       || !make_dxil_cs(computeRoot_.Get(), kCopyKeyframeDxil, kCopyKeyframeDxilSize,
          "CopyKeyframeColour", copyKeyframePso_)
       || !make_dxil_cs(computeRoot_.Get(), kCompleteSkyProbeDxil, kCompleteSkyProbeDxilSize,
          "CompleteSkyProbe", completeSkyProbePso_)
       || !make_dxil_cs(rtRoot_.Get(), kTraceReflectionsDxil, kTraceReflectionsDxilSize,
          "TraceReflections", traceReflPso_)
       || !make_dxil_cs(rtRoot_.Get(), kTraceGiAoDxil, kTraceGiAoDxilSize,
          "TraceGiAo", traceGiAoPso_)
       || !make_dxil_cs(computeRoot_.Get(), kDenoiseCompositeDxil, kDenoiseCompositeDxilSize,
          "DenoiseComposite", denoisePso_[0])
       || !make_dxil_cs(computeRoot_.Get(), kDenoiseReflLayerDxil, kDenoiseReflLayerDxilSize,
          "DenoiseReflLayer", denoisePso_[1])
       || !make_dxil_cs(computeRoot_.Get(), kDenoiseGiLayerDxil, kDenoiseGiLayerDxilSize,
          "DenoiseGiLayer", denoisePso_[2])
       || !make_dxil_cs(computeRoot_.Get(), kDenoiseBothLayersDxil, kDenoiseBothLayersDxilSize,
          "DenoiseBothLayers", denoisePso_[3])) {
      if (reason != nullptr) *reason = status_;
      return false;
   }

   // --- 4. Double-buffered descriptor heap & constant buffers ---
   {
      D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
      heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
      heapDesc.NumDescriptors = kDescriptorCount;
      heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
      if (FAILED(device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap_.GetAddressOf())))) {
         return fail("ray tracing descriptor heap creation failed");
      }
      descriptorSize_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      invalidate_descriptor_cache();
   }
   for (UINT f = 0; f < kUploadFrames; ++f) {
      if (!create_buffer(device_.Get(), 256, D3D12_RESOURCE_FLAG_NONE,
             D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD, constants_[f])
          || !create_buffer(device_.Get(), 1024, D3D12_RESOURCE_FLAG_NONE,
             D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD, keyframeConstants_[f])
          || FAILED(constants_[f]->Map(0, nullptr, &constantsMapped_[f]))
          || FAILED(keyframeConstants_[f]->Map(0, nullptr, &keyframeConstantsMapped_[f]))) {
         return fail("ray tracing constant buffer creation failed");
      }
      std::memset(keyframeConstantsMapped_[f], 0, 1024);
   }
   if (!ensure_world_caches(reason)) {
      return false;
   }

   available_ = true;
   status_ = "dxr-1.1-world";
   return true;
}

bool RayTracingRenderer::ensure_world_caches(std::string *reason)
{
   if (worldCachesReady_) return true;
   if (!create_texture2d(device_.Get(), kSkyProbeSize, kSkyProbeSize, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, skyProbe_)
       || !create_texture2d(device_.Get(), kSkyProbeSize, kSkyProbeSize, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, skyProbeResolved_)
       || !create_buffer(device_.Get(), static_cast<UINT64>(kSkyRingElements) * sizeof(float) * 4,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
          D3D12_HEAP_TYPE_DEFAULT, skyRingBuf_)
       || !create_texture2d(device_.Get(), 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, dummySrvTex_)
       || !create_texture2d(device_.Get(), 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, dummyUavTex_)) {
      if (reason != nullptr) *reason = "world-space sky probe cache creation failed";
      return false;
   }
   skyProbeState_ = D3D12_RESOURCE_STATE_COMMON;
   skyProbeResolvedState_ = D3D12_RESOURCE_STATE_COMMON;
   skyRingBufState_ = D3D12_RESOURCE_STATE_COMMON;
   worldCachesReady_ = true;
   worldCachesNeedClear_ = true;
   skyProbeResolvedValid_ = false;
   return true;
}

bool RayTracingRenderer::ensure_refl_resources(std::string *reason)
{
   if (reflSized_) return true;
   if (!create_texture2d(device_.Get(), reflWidth_, reflHeight_, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, rawRefl_)
       || !create_texture2d(device_.Get(), width_, height_, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, historyRefl_[0])
       || !create_texture2d(device_.Get(), width_, height_, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, historyRefl_[1])) {
      rawRefl_.Reset();
      historyRefl_[0].Reset();
      historyRefl_[1].Reset();
      if (reason != nullptr) *reason = "ray tracing reflection texture creation failed";
      return false;
   }
   rawReflState_ = D3D12_RESOURCE_STATE_COMMON;
   historyReflState_[0] = D3D12_RESOURCE_STATE_COMMON;
   historyReflState_[1] = D3D12_RESOURCE_STATE_COMMON;
   reflSized_ = true;
   firstFrame_ = true;
   return true;
}

bool RayTracingRenderer::ensure_gi_resources(std::string *reason)
{
   if (giSized_) return true;
   if (!create_texture2d(device_.Get(), giWidth_, giHeight_, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, rawGiAo_)
       || !create_texture2d(device_.Get(), width_, height_, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, historyGiAo_[0])
       || !create_texture2d(device_.Get(), width_, height_, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, historyGiAo_[1])) {
      rawGiAo_.Reset();
      historyGiAo_[0].Reset();
      historyGiAo_[1].Reset();
      if (reason != nullptr) *reason = "ray tracing GI/AO texture creation failed";
      return false;
   }
   rawGiAoState_ = D3D12_RESOURCE_STATE_COMMON;
   historyGiAoState_[0] = D3D12_RESOURCE_STATE_COMMON;
   historyGiAoState_[1] = D3D12_RESOURCE_STATE_COMMON;
   giSized_ = true;
   firstFrame_ = true;
   return true;
}

bool RayTracingRenderer::ensure_size(UINT width, UINT height, std::string *reason)
{
   if (width == 0 || height == 0) {
      if (reason != nullptr) *reason = "invalid ray tracing size";
      return false;
   }
   if (sized_ && width == width_ && height == height_) return true;
   release_size_resources();
   width_ = width;
   height_ = height;
   reflWidth_ = width;
   reflHeight_ = height;
   giWidth_ = std::max(1u, (width + 1u) / 2u);
   giHeight_ = std::max(1u, (height + 1u) / 2u);
   keyframeWidth_ = std::max(64u, (width + 1u) / 2u);
   keyframeHeight_ = std::max(64u, (height + 1u) / 2u);
   UINT scale = 1;
   scale = std::max(scale, (width + kMaxGridWidth - 1) / kMaxGridWidth);
   scale = std::max(scale, (height + kMaxGridHeight - 1) / kMaxGridHeight);
   gridWidth_ = std::max(2u, width / scale);
   gridHeight_ = std::max(2u, height / scale);
   // +1 extra vertex stores a quiet-NaN sentinel for DXR Inactive Primitives.
   vertexCount_ = gridWidth_ * gridHeight_ + 1u;
   indexCount_ = 2 * (gridWidth_ - 1) * (gridHeight_ - 1) * 3;

   if (!create_texture2d(device_.Get(), width, height, DXGI_FORMAT_R32_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, prevDepth_[0])
       || !create_texture2d(device_.Get(), width, height, DXGI_FORMAT_R32_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, prevDepth_[1])) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing depth history texture creation failed";
      return false;
   }

   // Packed float3 vertices (12 bytes/vertex instead of 16 bytes -> -25% VB VRAM & BLAS read BW).
   const UINT64 vertexBytes = static_cast<UINT64>(vertexCount_) * sizeof(float) * 3;
   const UINT64 indexBytes = static_cast<UINT64>(indexCount_) * sizeof(std::uint32_t);

   D3D12_RAYTRACING_GEOMETRY_DESC probeGeom{};
   probeGeom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
   probeGeom.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
   probeGeom.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
   probeGeom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
   probeGeom.Triangles.IndexCount = indexCount_;
   probeGeom.Triangles.VertexCount = vertexCount_;
   probeGeom.Triangles.VertexBuffer.StrideInBytes = sizeof(float) * 3;
   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blasInputs{};
   blasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
   blasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
   blasInputs.NumDescs = 1;
   blasInputs.pGeometryDescs = &probeGeom;
   blasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
   D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blasTraceInfo{};
   device_->GetRaytracingAccelerationStructurePrebuildInfo(&blasInputs, &blasTraceInfo);
   blasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
   D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blasFastInfo{};
   device_->GetRaytracingAccelerationStructurePrebuildInfo(&blasInputs, &blasFastInfo);
   const UINT64 blasResultBytes = std::max(blasTraceInfo.ResultDataMaxSizeInBytes, blasFastInfo.ResultDataMaxSizeInBytes);
   const UINT64 blasScratchBytes = std::max(blasTraceInfo.ScratchDataSizeInBytes, blasFastInfo.ScratchDataSizeInBytes);
   if (blasResultBytes == 0 || blasScratchBytes == 0) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing BLAS prebuild info unavailable";
      return false;
   }

   if (!create_buffer(device_.Get(), blasScratchBytes,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
          D3D12_HEAP_TYPE_DEFAULT, blasScratch_)) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing BLAS scratch creation failed";
      return false;
   }

   for (UINT i = 0; i < kKeyframeSlots; ++i) {
      auto &kf = keyframes_[i];
      if (!create_buffer(device_.Get(), vertexBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_COMMON, D3D12_HEAP_TYPE_DEFAULT, kf.vertexBuffer)
          || !create_buffer(device_.Get(), indexBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_COMMON, D3D12_HEAP_TYPE_DEFAULT, kf.indexBuffer)
          || !create_buffer(device_.Get(), blasResultBytes,
             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
             D3D12_HEAP_TYPE_DEFAULT, kf.blasResult)
          || !create_texture2d(device_.Get(), keyframeWidth_, keyframeHeight_, DXGI_FORMAT_R8G8B8A8_UNORM,
             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, kf.colourTex)) {
         release_size_resources();
         if (reason != nullptr) *reason = "keyframe slot resource creation failed";
         return false;
      }
      kf.geometryState = D3D12_RESOURCE_STATE_COMMON;
      kf.colourState = D3D12_RESOURCE_STATE_COMMON;
      kf.valid = false;
   }

   for (UINT f = 0; f < kUploadFrames; ++f) {
      if (!create_buffer(device_.Get(), sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * kKeyframeSlots,
             D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
             D3D12_HEAP_TYPE_UPLOAD, instanceBuffer_[f])
          || FAILED(instanceBuffer_[f]->Map(0, nullptr, &instanceBufferMapped_[f]))) {
         release_size_resources();
         if (reason != nullptr) *reason = "ray tracing instance buffer creation failed";
         return false;
      }
   }

   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasInputs{};
   tlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
   tlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
   tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
   tlasInputs.NumDescs = kKeyframeSlots;
   tlasInputs.InstanceDescs = instanceBuffer_[0]->GetGPUVirtualAddress();
   D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlasInfo{};
   device_->GetRaytracingAccelerationStructurePrebuildInfo(&tlasInputs, &tlasInfo);
   if (tlasInfo.ResultDataMaxSizeInBytes == 0 || tlasInfo.ScratchDataSizeInBytes == 0) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing TLAS prebuild info unavailable";
      return false;
   }
   if (!create_buffer(device_.Get(), tlasInfo.ScratchDataSizeInBytes,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
          D3D12_HEAP_TYPE_DEFAULT, tlasScratch_)
       || !create_buffer(device_.Get(), tlasInfo.ResultDataMaxSizeInBytes,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
          D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
          D3D12_HEAP_TYPE_DEFAULT, tlasResult_)) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing TLAS buffer creation failed";
      return false;
   }

   worldCachesNeedClear_ = true;
   sized_ = true;
   return true;
}

bool RayTracingRenderer::should_keep_as_keyframe(const float camPos[3], const float camForward[3]) const
{
   UINT cachedCount = 0;
   float maxDot = -2.0f;
   float minDistSq = 1e30f;
   for (UINT i = 0; i < kKeyframeSlots; ++i) {
      if (i == liveSlot_ || !keyframes_[i].valid) continue;
      ++cachedCount;
      const auto &kf = keyframes_[i];
      const float dx = camPos[0] - kf.cameraPos[0];
      const float dy = camPos[1] - kf.cameraPos[1];
      const float dz = camPos[2] - kf.cameraPos[2];
      const float dSq = dx * dx + dy * dy + dz * dz;
      const float dot = camForward[0] * kf.cameraForward[0]
         + camForward[1] * kf.cameraForward[1]
         + camForward[2] * kf.cameraForward[2];
      if (dSq < 12.25f && dot > maxDot) {
         maxDot = dot;
      }
      if (dSq < minDistSq) {
         minDistSq = dSq;
      }
   }
   if (cachedCount == 0) return true;
   if (frameCounter_ > lastCaptureFrame_ && (frameCounter_ - lastCaptureFrame_) < 3) {
      return false;
   }
   constexpr float kCos16Deg = 0.96126f;
   return (minDistSq >= 12.25f) || (maxDot < kCos16Deg);
}

UINT RayTracingRenderer::pick_next_live_slot(const float camPos[3], const float camForward[3]) const
{
   for (UINT i = 0; i < kKeyframeSlots; ++i) {
      if (i != liveSlot_ && !keyframes_[i].valid) return i;
   }
   UINT victim = (liveSlot_ + 1) % kKeyframeSlots;
   float worstScore = -1e30f;
   for (UINT i = 0; i < kKeyframeSlots; ++i) {
      if (i == liveSlot_) continue;
      const auto &kf = keyframes_[i];
      const float dx = camPos[0] - kf.cameraPos[0];
      const float dy = camPos[1] - kf.cameraPos[1];
      const float dz = camPos[2] - kf.cameraPos[2];
      const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
      const float dot = camForward[0] * kf.cameraForward[0]
         + camForward[1] * kf.cameraForward[1]
         + camForward[2] * kf.cameraForward[2];
      const float age = static_cast<float>(frameCounter_ > kf.capturedFrame
         ? (frameCounter_ - kf.capturedFrame) : 0);
      const float score = dist * 0.5f + std::max(0.0f, dot) * 20.0f + std::min(age * 0.05f, 25.0f);
      if (score > worstScore) {
         worstScore = score;
         victim = i;
      }
   }
   return victim;
}

bool RayTracingRenderer::render(ID3D12GraphicsCommandList *list, ID3D12Resource *colour,
   DXGI_FORMAT colourFormat, ID3D12Resource *depth, ID3D12Resource *motion,
   ID3D12Resource *output, const RayTracingFrameParams &params, ID3D12Resource *giOutput)
{
   if (!available_ || list == nullptr || colour == nullptr || depth == nullptr || motion == nullptr
       || output == nullptr || params.camera.invViewProj == nullptr || params.camera.viewProj == nullptr
       || params.camera.cameraPosition == nullptr) {
      return false;
   }
   if (params.width == 0 || params.height == 0) return false;
   std::string sizeError;
   if (!ensure_size(params.width, params.height, &sizeError)) {
      status_ = sizeError;
      return false;
   }
   const std::uint32_t effectiveLayerMask = params.raytraceLayerMask != 0u
      ? (params.raytraceLayerMask & 3u)
      : (params.raytraceLayerOnly ? 1u : 0u);
   const bool wantRefl = (effectiveLayerMask == 0u) || ((effectiveLayerMask & 1u) != 0u);
   const bool wantGiAo = (effectiveLayerMask == 0u) || ((effectiveLayerMask & 2u) != 0u);
   if (wantRefl && !ensure_refl_resources(&sizeError)) {
      status_ = sizeError;
      return false;
   }
   if (wantGiAo && !ensure_gi_resources(&sizeError)) {
      status_ = sizeError;
      return false;
   }
   Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> list4;
   if (FAILED(list->QueryInterface(IID_PPV_ARGS(list4.GetAddressOf())))) return false;

   ++frameCounter_;
   const bool effectiveReset = params.reset || firstFrame_;
   if (effectiveReset) {
      invalidate_world_cache();
   }

   float camPos[3] = {
      params.camera.cameraPosition[0],
      params.camera.cameraPosition[1],
      params.camera.cameraPosition[2]};
   float camForward[3]{0.0f, 0.0f, -1.0f};
   if (params.camera.cameraForward != nullptr) {
      const float flen = std::sqrt(
         params.camera.cameraForward[0] * params.camera.cameraForward[0]
         + params.camera.cameraForward[1] * params.camera.cameraForward[1]
         + params.camera.cameraForward[2] * params.camera.cameraForward[2]);
      if (flen > 1e-5f) {
         camForward[0] = params.camera.cameraForward[0] / flen;
         camForward[1] = params.camera.cameraForward[1] / flen;
         camForward[2] = params.camera.cameraForward[2] / flen;
      }
   } else {
      extract_forward_from_inv_vp(params.camera.invViewProj, camPos, camForward);
   }

   // Evict cached keyframes that are > 90 studs away or stale (> 900 frames old after moving > 8 studs).
   for (UINT i = 0; i < kKeyframeSlots; ++i) {
      if (i == liveSlot_ || !keyframes_[i].valid) continue;
      const float dx = camPos[0] - keyframes_[i].cameraPos[0];
      const float dy = camPos[1] - keyframes_[i].cameraPos[1];
      const float dz = camPos[2] - keyframes_[i].cameraPos[2];
      const float distSq = dx * dx + dy * dy + dz * dz;
      const std::uint64_t age = frameCounter_ > keyframes_[i].capturedFrame
         ? (frameCounter_ - keyframes_[i].capturedFrame) : 0u;
      if (distSq > 90.0f * 90.0f || (age > 900u && distSq > 64.0f)) {
         keyframes_[i].valid = false;
      }
   }

   const bool useWorldCache = wantRefl && params.worldCacheEnabled;
   const bool captureKeyframe = useWorldCache && should_keep_as_keyframe(camPos, camForward);

   KeyframeSlot &liveKf = keyframes_[liveSlot_];
   std::memcpy(liveKf.viewProj, params.camera.viewProj, sizeof(liveKf.viewProj));
   std::memcpy(liveKf.cameraPos, camPos, sizeof(camPos));
   std::memcpy(liveKf.cameraForward, camForward, sizeof(camForward));
   liveKf.capturedFrame = frameCounter_;
   liveKf.valid = true;

   const int readIndex = static_cast<int>(historyIndex_);
   const int writeIndex = 1 - readIndex;
   const UINT ringIdx = static_cast<UINT>(frameCounter_ % kUploadFrames);
   const UINT heapBase = ringIdx * kDescriptorsPerFrame;
   const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = heap_->GetCPUDescriptorHandleForHeapStart();
   const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = heap_->GetGPUDescriptorHandleForHeapStart();
   auto cpuAt = [&](UINT slot) {
      D3D12_CPU_DESCRIPTOR_HANDLE handle = cpuStart;
      handle.ptr += static_cast<SIZE_T>(heapBase + slot) * descriptorSize_;
      return handle;
   };
   auto gpuAt = [&](UINT slot) {
      D3D12_GPU_DESCRIPTOR_HANDLE handle = gpuStart;
      handle.ptr += static_cast<UINT64>(heapBase + slot) * descriptorSize_;
      return handle;
   };
   auto write_tex2d_srv = [&](UINT slot, ID3D12Resource *resource, DXGI_FORMAT format) {
      auto &c = descriptorCache_[heapBase + slot];
      if (c.kind == 1 && c.resource == resource && c.format == format) return;
      D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
      desc.Format = format;
      desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      desc.Texture2D.MipLevels = 1;
      device_->CreateShaderResourceView(resource, &desc, cpuAt(slot));
      c = {resource, format, 0u, 1u};
   };
   auto write_tex2d_uav = [&](UINT slot, ID3D12Resource *resource, DXGI_FORMAT format) {
      auto &c = descriptorCache_[heapBase + slot];
      if (c.kind == 2 && c.resource == resource && c.format == format) return;
      D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
      desc.Format = format;
      desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      device_->CreateUnorderedAccessView(resource, nullptr, &desc, cpuAt(slot));
      c = {resource, format, 0u, 2u};
   };
   auto write_tlas_srv = [&](UINT slot, ID3D12Resource *tlasRes) {
      auto &c = descriptorCache_[heapBase + slot];
      if (c.kind == 3 && c.resource == tlasRes) return;
      D3D12_SHADER_RESOURCE_VIEW_DESC tlasSrv{};
      tlasSrv.Format = DXGI_FORMAT_UNKNOWN;
      tlasSrv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
      tlasSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      tlasSrv.RaytracingAccelerationStructure.Location = tlasRes->GetGPUVirtualAddress();
      device_->CreateShaderResourceView(nullptr, &tlasSrv, cpuAt(slot));
      c = {tlasRes, DXGI_FORMAT_UNKNOWN, 0u, 3u};
   };
   auto write_struct_buf_uav = [&](UINT slot, ID3D12Resource *buf, UINT numElements, UINT stride) {
      auto &c = descriptorCache_[heapBase + slot];
      if (c.kind == 4 && c.resource == buf && c.param == numElements) return;
      D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
      uav.Format = DXGI_FORMAT_UNKNOWN;
      uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      uav.Buffer.NumElements = numElements;
      uav.Buffer.StructureByteStride = stride;
      device_->CreateUnorderedAccessView(buf, nullptr, &uav, cpuAt(slot));
      c = {buf, DXGI_FORMAT_UNKNOWN, numElements, 4u};
   };

   // --- Populate descriptor tables (cached: skips ~35+ unchanged internal descriptors/frame) ---
   write_tex2d_srv(kSlotRtColour, colour, colourFormat);
   write_tex2d_srv(kSlotRtDepth, depth, DXGI_FORMAT_R32_FLOAT);
   write_tex2d_srv(kSlotRtMotion, motion, DXGI_FORMAT_R16G16_FLOAT);
   write_tlas_srv(kSlotRtTlas, tlasResult_.Get());
   write_tex2d_srv(kSlotRtSkyProbe, skyProbeResolved_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   for (UINT i = 0; i < kKeyframeSlots; ++i) {
      write_tex2d_srv(kSlotRtKeyframeBase + i, keyframes_[i].colourTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
   }

   ID3D12Resource *rawReflRes = wantRefl ? rawRefl_.Get() : nullptr;
   ID3D12Resource *rawGiAoRes = wantGiAo ? rawGiAo_.Get() : nullptr;
   ID3D12Resource *histReflReadRes = wantRefl ? historyRefl_[readIndex].Get() : dummySrvTex_.Get();
   ID3D12Resource *histGiAoReadRes = wantGiAo ? historyGiAo_[readIndex].Get() : dummySrvTex_.Get();
   ID3D12Resource *histReflWriteRes = wantRefl ? historyRefl_[writeIndex].Get() : dummyUavTex_.Get();
   ID3D12Resource *histGiAoWriteRes = wantGiAo ? historyGiAo_[writeIndex].Get() : dummyUavTex_.Get();

   // DXR UAVs (13..14)
   write_tex2d_uav(kSlotRtRawReflUav, rawReflRes ? rawReflRes : dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotRtRawGiAoUav, rawGiAoRes ? rawGiAoRes : dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

   // Compute SRVs (15..22)
   write_tex2d_srv(kSlotCsColour, colour, colourFormat);
   write_tex2d_srv(kSlotCsDepth, depth, DXGI_FORMAT_R32_FLOAT);
   write_tex2d_srv(kSlotCsMotion, motion, DXGI_FORMAT_R16G16_FLOAT);
   write_tex2d_srv(kSlotCsRawRefl, rawReflRes ? rawReflRes : dummySrvTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsRawGiAo, rawGiAoRes ? rawGiAoRes : dummySrvTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsHistReflR, histReflReadRes, DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsHistGiAoR, histGiAoReadRes, DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsPrevDepthR, prevDepth_[readIndex].Get(), DXGI_FORMAT_R32_FLOAT);

   // Compute Geometry/SkyProbe UAVs (23..27)
   write_struct_buf_uav(kSlotCsVertexUav, liveKf.vertexBuffer.Get(), vertexCount_, sizeof(float) * 3);
   write_struct_buf_uav(kSlotCsIndexUav, liveKf.indexBuffer.Get(), indexCount_, sizeof(std::uint32_t));
   write_tex2d_uav(kSlotCsSkyProbeUav, skyProbe_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsUavGeomBase + 3, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsUavGeomBase + 4, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

   // Compute Denoise/Composite UAVs (28..32)
   ID3D12Resource *giDest = (giOutput != nullptr) ? giOutput : output;
   const DXGI_FORMAT outFormat = output->GetDesc().Format;
   const DXGI_FORMAT giFormat = giDest->GetDesc().Format;
   write_tex2d_uav(kSlotCsOutputUav, output, outFormat);
   write_tex2d_uav(kSlotCsHistReflW, histReflWriteRes, DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsHistGiAoW, histGiAoWriteRes, DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsPrevDepthW, prevDepth_[writeIndex].Get(), DXGI_FORMAT_R32_FLOAT);
   write_tex2d_uav(kSlotCsGiOutUav, giDest, giFormat);

   // Compute Keyframe Copy UAV (33..37)
   write_tex2d_uav(kSlotCsKeyframeCopyUav, liveKf.colourTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
   write_tex2d_uav(kSlotCsKeyframeCopyUav + 1, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsKeyframeCopyUav + 2, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsKeyframeCopyUav + 3, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsKeyframeCopyUav + 4, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

   // Compute SkyRing UAV (38..42)
   write_struct_buf_uav(kSlotCsSkyRingUav, skyRingBuf_.Get(), kSkyRingElements, sizeof(float) * 4);
   write_tex2d_uav(kSlotCsUavSkyRingBase + 1, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsUavSkyRingBase + 2, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsUavSkyRingBase + 3, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsUavSkyRingBase + 4, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

   // Compute Sky Probe Resolve UAV (43..47) & SRV (48..55) tables
   write_tex2d_uav(kSlotCsUavSkyResolveBase + 0, skyProbeResolved_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsUavSkyResolveBase + 1, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsUavSkyResolveBase + 2, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsUavSkyResolveBase + 3, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_uav(kSlotCsUavSkyResolveBase + 4, dummyUavTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 0, colour, colourFormat);
   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 1, depth, DXGI_FORMAT_R32_FLOAT);
   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 2, motion, DXGI_FORMAT_R16G16_FLOAT);
   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 3, skyProbe_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 4, dummySrvTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 5, dummySrvTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 6, dummySrvTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   write_tex2d_srv(kSlotCsSrvSkyResolveBase + 7, dummySrvTex_.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);

   // --- Upload constant buffers ---
   UINT activeInstances = 0;
   {
      D3D12_RAYTRACING_INSTANCE_DESC instances[kKeyframeSlots]{};
      const float identity[12] = {1.0f, 0.0f, 0.0f, 0.0f,
                                  0.0f, 1.0f, 0.0f, 0.0f,
                                  0.0f, 0.0f, 1.0f, 0.0f};
      KeyframeConstants kfConst{};
      for (UINT i = 0; i < kKeyframeSlots; ++i) {
         const bool include = (i == liveSlot_) || (useWorldCache && keyframes_[i].valid);
         std::memcpy(kfConst.slots[i].viewProj, keyframes_[i].viewProj, sizeof(kfConst.slots[i].viewProj));
         kfConst.slots[i].camPosValid[0] = keyframes_[i].cameraPos[0];
         kfConst.slots[i].camPosValid[1] = keyframes_[i].cameraPos[1];
         kfConst.slots[i].camPosValid[2] = keyframes_[i].cameraPos[2];
         kfConst.slots[i].camPosValid[3] = include ? 1.0f : 0.0f;
         kfConst.slots[i].camForwardAge[0] = keyframes_[i].cameraForward[0];
         kfConst.slots[i].camForwardAge[1] = keyframes_[i].cameraForward[1];
         kfConst.slots[i].camForwardAge[2] = keyframes_[i].cameraForward[2];
         kfConst.slots[i].camForwardAge[3] = static_cast<float>(frameCounter_ > keyframes_[i].capturedFrame
            ? (frameCounter_ - keyframes_[i].capturedFrame) : 0);
         if (!include) continue;

         D3D12_RAYTRACING_INSTANCE_DESC &inst = instances[activeInstances++];
         std::memcpy(inst.Transform, identity, sizeof(identity));
         inst.InstanceID = i;
         inst.InstanceContributionToHitGroupIndex = 0;
         inst.InstanceMask = (i == liveSlot_) ? 0x01u : 0x02u;
         inst.Flags = (i == liveSlot_)
            ? (D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OPAQUE | D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE)
            : (D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE | D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE);
         inst.AccelerationStructure = keyframes_[i].blasResult->GetGPUVirtualAddress();
      }

      if (instanceBufferMapped_[ringIdx] == nullptr || keyframeConstantsMapped_[ringIdx] == nullptr) {
         return false;
      }
      std::memcpy(instanceBufferMapped_[ringIdx], instances,
         sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * activeInstances);
      std::memcpy(keyframeConstantsMapped_[ringIdx], &kfConst, sizeof(kfConst));
   }
   {
      TraceConstants tc{};
      std::memcpy(tc.invViewProj, params.camera.invViewProj, sizeof(tc.invViewProj));
      std::memcpy(tc.viewProj, params.camera.viewProj, sizeof(tc.viewProj));
      tc.cameraPos[0] = camPos[0];
      tc.cameraPos[1] = camPos[1];
      tc.cameraPos[2] = camPos[2];
      tc.cameraPos[3] = static_cast<float>(liveSlot_);
      tc.grid[0] = static_cast<float>(gridWidth_);
      tc.grid[1] = static_cast<float>(gridHeight_);
      tc.grid[2] = static_cast<float>(width_);
      tc.grid[3] = static_cast<float>(height_);
      tc.rtParams[0] = params.reflectionStrength;
      tc.rtParams[1] = params.roughness;
      tc.rtParams[2] = params.aoRadius;
      tc.rtParams[3] = params.aoStrength;
      tc.rtParams2[0] = params.giStrength;
      tc.rtParams2[1] = params.temporalBlend;
      tc.rtParams2[2] = effectiveReset ? 1.0f : 0.0f;
      tc.rtParams2[3] = static_cast<float>(frameCounter_ & 0xFFFFu);
      tc.rtParams3[0] = params.rayLength;
      tc.rtParams3[1] = effectiveLayerMask != 0u
         ? -static_cast<float>(effectiveLayerMask)
         : static_cast<float>(std::clamp(params.aoSamples, 1, 4));
      tc.rtParams3[2] = useWorldCache ? 1.0f : 0.0f;
      tc.rtParams3[3] = static_cast<float>(activeInstances);
      tc.screen[0] = static_cast<float>(width_);
      tc.screen[1] = static_cast<float>(height_);
      tc.screen[2] = 1.0f / static_cast<float>(width_);
      tc.screen[3] = 1.0f / static_cast<float>(height_);
      tc.cacheParams[0] = static_cast<float>(keyframeWidth_);
      tc.cacheParams[1] = static_cast<float>(keyframeHeight_);
      tc.cacheParams[2] = static_cast<float>(kSkyProbeSize);
      tc.cacheParams[3] = static_cast<float>(frameCounter_ & 3u);
      if (constantsMapped_[ringIdx] == nullptr) return false;
      std::memcpy(constantsMapped_[ringIdx], &tc, sizeof(tc));
   }

   // --- Bind descriptor heap & batch compute resource transitions ---
   ID3D12DescriptorHeap *heaps[] = {heap_.Get()};
   list->SetDescriptorHeaps(1, heaps);

   const bool needSkyResolve = useWorldCache
      && (!skyProbeResolvedValid_ || worldCachesNeedClear_ || captureKeyframe
          || frameCounter_ <= 4u || (frameCounter_ & 3u) == 0u);
   {
      D3D12_RESOURCE_BARRIER preBarriers[24]{};
      UINT nb = 0;
      if (liveKf.geometryState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
         preBarriers[nb++] = transition_barrier(liveKf.vertexBuffer.Get(), liveKf.geometryState,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         preBarriers[nb++] = transition_barrier(liveKf.indexBuffer.Get(), liveKf.geometryState,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         liveKf.geometryState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      }
      if (worldCachesNeedClear_ || useWorldCache) {
         push_transition(preBarriers, nb, skyProbe_.Get(), skyProbeState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      if (needSkyResolve) {
         push_transition(preBarriers, nb, skyRingBuf_.Get(), skyRingBufState_,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         push_transition(preBarriers, nb, skyProbeResolved_.Get(), skyProbeResolvedState_,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      } else {
         push_transition(preBarriers, nb, skyProbeResolved_.Get(), skyProbeResolvedState_,
            D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      }
      for (UINT i = 0; i < kKeyframeSlots; ++i) {
         if (i == liveSlot_ && captureKeyframe) {
            push_transition(preBarriers, nb, keyframes_[i].colourTex.Get(), keyframes_[i].colourState,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         } else {
            push_transition(preBarriers, nb, keyframes_[i].colourTex.Get(), keyframes_[i].colourState,
               D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
         }
      }
      if (wantRefl) {
         push_transition(preBarriers, nb, historyRefl_[readIndex].Get(), historyReflState_[readIndex],
            D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
         push_transition(preBarriers, nb, historyRefl_[writeIndex].Get(), historyReflState_[writeIndex],
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         push_transition(preBarriers, nb, rawRefl_.Get(), rawReflState_,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      if (wantGiAo) {
         push_transition(preBarriers, nb, historyGiAo_[readIndex].Get(), historyGiAoState_[readIndex],
            D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
         push_transition(preBarriers, nb, historyGiAo_[writeIndex].Get(), historyGiAoState_[writeIndex],
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         push_transition(preBarriers, nb, rawGiAo_.Get(), rawGiAoState_,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      push_transition(preBarriers, nb, prevDepth_[readIndex].Get(), prevDepthState_[readIndex],
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      push_transition(preBarriers, nb, prevDepth_[writeIndex].Get(), prevDepthState_[writeIndex],
         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      if (nb > 0) list->ResourceBarrier(nb, preBarriers);
   }

   // --- 1. Stage A: Fused Depth Mesh + Sky Probe Clear/Update (overlapped!) ---
   list->SetComputeRootSignature(computeRoot_.Get());
   list->SetComputeRootDescriptorTable(0, gpuAt(kSlotCsSrvBase));
   list->SetComputeRootDescriptorTable(1, gpuAt(kSlotCsUavGeomBase));
   list->SetComputeRootConstantBufferView(2, constants_[ringIdx]->GetGPUVirtualAddress());

   list->SetPipelineState(buildDepthMeshPso_.Get());
   list->Dispatch((gridWidth_ + 7) / 8, (gridHeight_ + 7) / 8, 1);

   if (worldCachesNeedClear_) {
      list->SetPipelineState(clearSkyProbePso_.Get());
      list->Dispatch((kSkyProbeSize + 7) / 8, (kSkyProbeSize + 7) / 8, 1);
      D3D12_RESOURCE_BARRIER clearBarrier = uav_barrier(skyProbe_.Get());
      list->ResourceBarrier(1, &clearBarrier);
      worldCachesNeedClear_ = false;
   }

   if (useWorldCache) {
      list->SetPipelineState(updateSkyProbePso_.Get());
      list->Dispatch((96 + 7) / 8, (54 + 7) / 8, 1);
   }

   // Batched barrier A->B: geometry -> SRV for BLAS, skyProbe -> SRV for SkyRing/DXR.
   {
      D3D12_RESOURCE_BARRIER stageAB[4]{};
      UINT nb = 0;
      stageAB[nb++] = transition_barrier(liveKf.vertexBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      stageAB[nb++] = transition_barrier(liveKf.indexBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      liveKf.geometryState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      push_transition(stageAB, nb, skyProbe_.Get(), skyProbeState_,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      list->ResourceBarrier(nb, stageAB);
   }

   // --- 2. Stage B: Build live BLAS overlapped with ComputeSkyProbeRing + CopyKeyframeColour ---
   D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
   geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
   geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
   geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
   geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
   geometry.Triangles.IndexCount = indexCount_;
   geometry.Triangles.VertexCount = vertexCount_;
   geometry.Triangles.IndexBuffer = liveKf.indexBuffer->GetGPUVirtualAddress();
   geometry.Triangles.VertexBuffer.StartAddress = liveKf.vertexBuffer->GetGPUVirtualAddress();
   geometry.Triangles.VertexBuffer.StrideInBytes = sizeof(float) * 3;
   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blasInputs{};
   blasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
   blasInputs.Flags = captureKeyframe
      ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE
      : D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
   blasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
   blasInputs.NumDescs = 1;
   blasInputs.pGeometryDescs = &geometry;
   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blasBuild{};
   blasBuild.Inputs = blasInputs;
   blasBuild.ScratchAccelerationStructureData = blasScratch_->GetGPUVirtualAddress();
   blasBuild.DestAccelerationStructureData = liveKf.blasResult->GetGPUVirtualAddress();
   list4->BuildRaytracingAccelerationStructure(&blasBuild, 0, nullptr);

   // D3D12 spec: BuildRaytracingAccelerationStructure may clobber compute root
   // signature, root arguments, and pipeline state on the command list. Always
   // rebind computeRoot_ + descriptor heap + CBV(2) before dispatching!
   if (needSkyResolve || captureKeyframe) {
      list->SetDescriptorHeaps(1, heaps);
      list->SetComputeRootSignature(computeRoot_.Get());
      list->SetComputeRootConstantBufferView(2, constants_[ringIdx]->GetGPUVirtualAddress());
   }
   if (needSkyResolve) {
      list->SetComputeRootDescriptorTable(0, gpuAt(kSlotCsSrvSkyResolveBase));
      list->SetComputeRootDescriptorTable(1, gpuAt(kSlotCsUavSkyRingBase));
      list->SetPipelineState(computeSkyRingPso_.Get());
      list->Dispatch(1, 1, 1);
   }
   if (captureKeyframe) {
      list->SetComputeRootDescriptorTable(0, gpuAt(kSlotCsSrvBase));
      list->SetComputeRootDescriptorTable(1, gpuAt(kSlotCsUavCopyBase));
      list->SetPipelineState(copyKeyframePso_.Get());
      list->Dispatch((keyframeWidth_ + 7) / 8, (keyframeHeight_ + 7) / 8, 1);
   }

   // Batched barrier B->C: BLAS UAV + skyRingBuf -> SRV + keyframe colour -> SRV.
   {
      D3D12_RESOURCE_BARRIER stageBC[4]{};
      UINT nb = 0;
      stageBC[nb++] = uav_barrier(liveKf.blasResult.Get());
      if (needSkyResolve) {
         push_transition(stageBC, nb, skyRingBuf_.Get(), skyRingBufState_,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      }
      push_transition(stageBC, nb, liveKf.colourTex.Get(), liveKf.colourState,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      list->ResourceBarrier(nb, stageBC);
   }

   // --- 3. Stage C: Build TLAS overlapped with CompleteSkyProbe ---
   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasInputs{};
   tlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
   tlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
   tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
   tlasInputs.NumDescs = activeInstances;
   tlasInputs.InstanceDescs = instanceBuffer_[ringIdx]->GetGPUVirtualAddress();
   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlasBuild{};
   tlasBuild.Inputs = tlasInputs;
   tlasBuild.ScratchAccelerationStructureData = tlasScratch_->GetGPUVirtualAddress();
   tlasBuild.DestAccelerationStructureData = tlasResult_->GetGPUVirtualAddress();
   list4->BuildRaytracingAccelerationStructure(&tlasBuild, 0, nullptr);

   if (needSkyResolve) {
      list->SetDescriptorHeaps(1, heaps);
      list->SetComputeRootSignature(computeRoot_.Get());
      list->SetComputeRootDescriptorTable(0, gpuAt(kSlotCsSrvSkyResolveBase));
      list->SetComputeRootDescriptorTable(1, gpuAt(kSlotCsUavSkyResolveBase));
      list->SetComputeRootConstantBufferView(2, constants_[ringIdx]->GetGPUVirtualAddress());
      list->SetComputeRootShaderResourceView(3, skyRingBuf_->GetGPUVirtualAddress());
      list->SetPipelineState(completeSkyProbePso_.Get());
      list->Dispatch((kSkyProbeSize + 7) / 8, (kSkyProbeSize + 7) / 8, 1);
      skyProbeResolvedValid_ = true;
   }

   // Batched barrier C->D: TLAS UAV + skyProbeResolved -> SRV for TraceReflections.
   {
      D3D12_RESOURCE_BARRIER stageCD[2]{};
      UINT nb = 0;
      stageCD[nb++] = uav_barrier(tlasResult_.Get());
      push_transition(stageCD, nb, skyProbeResolved_.Get(), skyProbeResolvedState_,
         D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      list->ResourceBarrier(nb, stageCD);
   }

   // --- 3. Hardware DXR 1.1 Inline RayQuery Passes (RT Cores, zero SBT overhead) ---
   list->SetDescriptorHeaps(1, heaps);
   list->SetComputeRootSignature(rtRoot_.Get());
   list->SetComputeRootDescriptorTable(0, gpuAt(kSlotRtSrvBase));
   list->SetComputeRootDescriptorTable(1, gpuAt(kSlotRtUavBase));
   list->SetComputeRootConstantBufferView(2, constants_[ringIdx]->GetGPUVirtualAddress());
   list->SetComputeRootConstantBufferView(3, keyframeConstants_[ringIdx]->GetGPUVirtualAddress());
   if (wantRefl) {
      list->SetPipelineState(traceReflPso_.Get());
      list->Dispatch((reflWidth_ + 7) / 8, (reflHeight_ + 7) / 8, 1);
   }
   if (wantGiAo) {
      list->SetPipelineState(traceGiAoPso_.Get());
      list->Dispatch((giWidth_ + 7) / 8, (giHeight_ + 7) / 8, 1);
   }

   // --- 4. Specialized LDS-Cached Edge-Aware Bilateral Denoise & Composite ---
   {
      D3D12_RESOURCE_BARRIER rawToSrv[2]{};
      UINT nb = 0;
      if (wantRefl) {
         push_transition(rawToSrv, nb, rawRefl_.Get(), rawReflState_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      }
      if (wantGiAo) {
         push_transition(rawToSrv, nb, rawGiAo_.Get(), rawGiAoState_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      }
      if (nb > 0) list->ResourceBarrier(nb, rawToSrv);
   }

   list->SetComputeRootSignature(computeRoot_.Get());
   list->SetComputeRootDescriptorTable(0, gpuAt(kSlotCsSrvBase));
   list->SetComputeRootDescriptorTable(1, gpuAt(kSlotCsUavDenoiseBase));
   list->SetComputeRootConstantBufferView(2, constants_[ringIdx]->GetGPUVirtualAddress());
   list->SetPipelineState(denoisePso_[effectiveLayerMask].Get());
   list->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);

   if (captureKeyframe) {
      lastCaptureFrame_ = frameCounter_;
      liveSlot_ = pick_next_live_slot(camPos, camForward);
   }

   historyIndex_ = static_cast<UINT>(writeIndex);
   firstFrame_ = false;
   return true;
}

}  // namespace prismshade::windows

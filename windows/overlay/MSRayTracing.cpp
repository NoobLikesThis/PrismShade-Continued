#include "MSRayTracing.h"
#include "MSRayTracingDxil.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace prismshade::windows {

namespace {

constexpr UINT kDescriptorCount = 9;
constexpr UINT kSlotColour = 0;
constexpr UINT kSlotDepth = 1;
constexpr UINT kSlotMotion = 2;
constexpr UINT kSlotHistory = 3;
constexpr UINT kSlotTlas = 4;
constexpr UINT kSlotVertexUav = 5;
constexpr UINT kSlotIndexUav = 6;
constexpr UINT kSlotOutputUav = 7;
constexpr UINT kSlotHistoryUav = 8;
constexpr UINT kShaderTableRecordSize = 64;
constexpr UINT kMaxGridWidth = 480;
constexpr UINT kMaxGridHeight = 270;

// Runtime-compiled compute prepass.  It writes the world-space grid vertices
// reconstructed from the raw reversed-Z depth and the per-cell triangle index
// buffer; cells with missing depth or a large depth jump emit degenerate
// triangles so the BLAS contains no connecting sheets across sky/foregrounds.
const char *kPrepassSource = R"(
Texture2D<float> DepthTex : register(t0);
RWStructuredBuffer<float4> Vertices : register(u0);
RWStructuredBuffer<uint> Indices : register(u1);

cbuffer FrameParams : register(b0)
{
    float4 invVP0;
    float4 invVP1;
    float4 invVP2;
    float4 invVP3;
    float4 viewProj0;
    float4 viewProj1;
    float4 viewProj2;
    float4 viewProj3;
    float4 cameraPos;
    float4 gridParams;
    float4 rtParams;
    float4 rtParams2;
    float4 rtParams3;
    float4 screenParams;
};

float4 mul_rows(float4 r0, float4 r1, float4 r2, float4 r3, float4 v)
{
    return float4(dot(r0, v), dot(r1, v), dot(r2, v), dot(r3, v));
}

float raw_depth_at(Texture2D<float> tex, int2 pixel, int2 limit)
{
    int2 p = clamp(pixel, int2(0, 0), limit - 1);
    float d = tex.Load(int3(p, 0));
    if (!(d == d) || abs(d) > 1000.0) return 0.0;
    return d;
}

float3 unproject(float2 uv, float depth)
{
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 h = mul_rows(invVP0, invVP1, invVP2, invVP3, float4(ndc, depth, 1.0));
    if (!(h.w > 1e-6) || !(h.w < 1e6)) return float3(0.0, 0.0, 0.0);
    return h.xyz / h.w;
}

float corner_depth(uint2 vertex, uint gw, uint gh, uint dw, uint dh)
{
    float2 uv = (float2(vertex) + 0.5) / float2(gw, gh);
    int2 pix = clamp(int2(uv * float2(dw, dh)), int2(0, 0), int2((int)dw - 1, (int)dh - 1));
    return raw_depth_at(DepthTex, pix, int2(dw, dh));
}

[numthreads(8, 8, 1)]
void BuildVertices(uint3 id : SV_DispatchThreadID)
{
    uint gw = (uint)gridParams.x;
    uint gh = (uint)gridParams.y;
    if (id.x >= gw || id.y >= gh) return;
    uint dw = (uint)gridParams.z;
    uint dh = (uint)gridParams.w;
    float depth = corner_depth(id.xy, gw, gh, dw, dh);
    float3 world = float3(0.0, 0.0, 0.0);
    float valid = 0.0;
    if (depth > 1e-6)
    {
        float2 uv = (float2(id.xy) + 0.5) / float2(gw, gh);
        float3 p = unproject(uv, depth);
        if (p.x == p.x && p.y == p.y && p.z == p.z && dot(p, p) > 0.0 && dot(p, p) < 1e12)
        {
            world = p;
            valid = 1.0;
        }
    }
    Vertices[id.y * gw + id.x] = float4(world, valid);
}

[numthreads(8, 8, 1)]
void BuildIndices(uint3 id : SV_DispatchThreadID)
{
    uint gw = (uint)gridParams.x;
    uint gh = (uint)gridParams.y;
    if (id.x >= gw - 1 || id.y >= gh - 1) return;
    uint dw = (uint)gridParams.z;
    uint dh = (uint)gridParams.w;
    uint v00 = id.y * gw + id.x;
    uint v10 = v00 + 1;
    uint v01 = v00 + gw;
    uint v11 = v01 + 1;
    float d00 = corner_depth(uint2(id.x, id.y), gw, gh, dw, dh);
    float d10 = corner_depth(uint2(id.x + 1, id.y), gw, gh, dw, dh);
    float d01 = corner_depth(uint2(id.x, id.y + 1), gw, gh, dw, dh);
    float d11 = corner_depth(uint2(id.x + 1, id.y + 1), gw, gh, dw, dh);
    uint outIndex = (id.y * (gw - 1) + id.x) * 6;
    bool valid = d00 > 1e-6 && d10 > 1e-6 && d01 > 1e-6 && d11 > 1e-6;
    if (valid)
    {
        float w00 = 1.0 / d00;
        float w10 = 1.0 / d10;
        float w01 = 1.0 / d01;
        float w11 = 1.0 / d11;
        float minView = min(min(w00, w10), min(w01, w11));
        float maxView = max(max(w00, w10), max(w01, w11));
        valid = maxView <= minView * 2.0 + 4.0;
    }
    if (valid)
    {
        Indices[outIndex + 0] = v00;
        Indices[outIndex + 1] = v10;
        Indices[outIndex + 2] = v01;
        Indices[outIndex + 3] = v10;
        Indices[outIndex + 4] = v11;
        Indices[outIndex + 5] = v01;
    }
    else
    {
        Indices[outIndex + 0] = 0;
        Indices[outIndex + 1] = 0;
        Indices[outIndex + 2] = 0;
        Indices[outIndex + 3] = 0;
        Indices[outIndex + 4] = 0;
        Indices[outIndex + 5] = 0;
    }
}
)";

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

void emit_transition(ID3D12GraphicsCommandList *list, ID3D12Resource *resource,
   D3D12_RESOURCE_STATES &state, D3D12_RESOURCE_STATES after)
{
   if (state == after || resource == nullptr) return;
   D3D12_RESOURCE_BARRIER barrier = transition_barrier(resource, state, after);
   list->ResourceBarrier(1, &barrier);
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

bool create_texture(ID3D12Device *device, UINT width, UINT height, DXGI_FORMAT format,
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

bool compile_compute(const char *source, const char *entry, Microsoft::WRL::ComPtr<ID3DBlob> &blob)
{
   Microsoft::WRL::ComPtr<ID3DBlob> errors;
   const HRESULT hr = D3DCompile(source, std::strlen(source), "PrismShade ray tracing prepass",
      nullptr, nullptr, entry, "cs_5_0", D3DCOMPILE_ENABLE_STRICTNESS, 0,
      blob.ReleaseAndGetAddressOf(), errors.GetAddressOf());
   if (FAILED(hr)) {
      blob.Reset();
      return false;
   }
   return true;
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
};
static_assert(sizeof(TraceConstants) == 224, "constant layout mismatch");

}  // namespace

RayTracingRenderer::RayTracingRenderer() = default;

RayTracingRenderer::~RayTracingRenderer()
{
   shutdown();
}

void RayTracingRenderer::release_pipeline()
{
   rtState_.Reset();
   buildIndicesPso_.Reset();
   buildVerticesPso_.Reset();
   rtRoot_.Reset();
   prepassRoot_.Reset();
}

void RayTracingRenderer::release_size_resources()
{
   history_[0].Reset();
   history_[1].Reset();
   vertexBuffer_.Reset();
   indexBuffer_.Reset();
   instanceBuffer_.Reset();
   blasResult_.Reset();
   blasScratch_.Reset();
   tlasResult_.Reset();
   tlasScratch_.Reset();
   historyState_[0] = D3D12_RESOURCE_STATE_COMMON;
   historyState_[1] = D3D12_RESOURCE_STATE_COMMON;
   geometryState_ = D3D12_RESOURCE_STATE_COMMON;
   width_ = 0;
   height_ = 0;
   gridWidth_ = 0;
   gridHeight_ = 0;
   indexCount_ = 0;
   vertexCount_ = 0;
   historyIndex_ = 0;
   firstFrame_ = true;
   sized_ = false;
}

void RayTracingRenderer::shutdown()
{
   release_size_resources();
   constants_.Reset();
   sbt_.Reset();
   heap_.Reset();
   descriptorSize_ = 0;
   release_pipeline();
   device_.Reset();
   available_ = false;
   status_ = "unavailable";
}

bool RayTracingRenderer::initialize(ID3D12Device *device, std::string *reason)
{
   auto fail = [&](const char *why) {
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
       || options5.RaytracingTier < D3D12_RAYTRACING_TIER_1_0) {
      return fail("DXR raytracing tier 1.0 unsupported on this D3D12 adapter");
   }

   // --- root signatures ---------------------------------------------------
   {
      D3D12_DESCRIPTOR_RANGE srvRange{};
      srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
      srvRange.NumDescriptors = 5;
      srvRange.BaseShaderRegister = 0;
      srvRange.RegisterSpace = 0;
      srvRange.OffsetInDescriptorsFromTableStart = 0;
      D3D12_DESCRIPTOR_RANGE uavRange{};
      uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
      uavRange.NumDescriptors = 2;
      uavRange.BaseShaderRegister = 0;
      uavRange.RegisterSpace = 0;
      uavRange.OffsetInDescriptorsFromTableStart = 0;
      D3D12_ROOT_PARAMETER parameters[3]{};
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
      parameters[2].Descriptor.RegisterSpace = 0;
      parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      D3D12_STATIC_SAMPLER_DESC sampler{};
      sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
      sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      sampler.MipLODBias = 0.0f;
      sampler.MaxAnisotropy = 1;
      sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
      sampler.MinLOD = 0.0f;
      sampler.MaxLOD = D3D12_FLOAT32_MAX;
      sampler.ShaderRegister = 0;
      sampler.RegisterSpace = 0;
      sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      D3D12_ROOT_SIGNATURE_DESC desc{};
      desc.NumParameters = 3;
      desc.pParameters = parameters;
      desc.NumStaticSamplers = 1;
      desc.pStaticSamplers = &sampler;
      desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
      Microsoft::WRL::ComPtr<ID3DBlob> blob;
      Microsoft::WRL::ComPtr<ID3DBlob> errors;
      if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
             blob.GetAddressOf(), errors.GetAddressOf()))
          || FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(),
             blob->GetBufferSize(), IID_PPV_ARGS(rtRoot_.GetAddressOf())))) {
         return fail("ray tracing global root signature creation failed");
      }
   }
   {
      D3D12_DESCRIPTOR_RANGE srvRange{};
      srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
      srvRange.NumDescriptors = 1;
      srvRange.BaseShaderRegister = 0;
      srvRange.RegisterSpace = 0;
      srvRange.OffsetInDescriptorsFromTableStart = 0;
      D3D12_DESCRIPTOR_RANGE uavRange{};
      uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
      uavRange.NumDescriptors = 2;
      uavRange.BaseShaderRegister = 0;
      uavRange.RegisterSpace = 0;
      uavRange.OffsetInDescriptorsFromTableStart = 0;
      D3D12_ROOT_PARAMETER parameters[3]{};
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
      parameters[2].Descriptor.RegisterSpace = 0;
      parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      D3D12_ROOT_SIGNATURE_DESC desc{};
      desc.NumParameters = 3;
      desc.pParameters = parameters;
      desc.NumStaticSamplers = 0;
      desc.pStaticSamplers = nullptr;
      desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
      Microsoft::WRL::ComPtr<ID3DBlob> blob;
      Microsoft::WRL::ComPtr<ID3DBlob> errors;
      if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
             blob.GetAddressOf(), errors.GetAddressOf()))
          || FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(),
             blob->GetBufferSize(), IID_PPV_ARGS(prepassRoot_.GetAddressOf())))) {
         return fail("ray tracing prepass root signature creation failed");
      }
   }

   // --- compute prepass pipelines ----------------------------------------
   {
      Microsoft::WRL::ComPtr<ID3DBlob> verticesBlob;
      Microsoft::WRL::ComPtr<ID3DBlob> indicesBlob;
      if (!compile_compute(kPrepassSource, "BuildVertices", verticesBlob)
          || !compile_compute(kPrepassSource, "BuildIndices", indicesBlob)) {
         return fail("ray tracing prepass shader compilation failed");
      }
      D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
      desc.pRootSignature = prepassRoot_.Get();
      desc.CS = {verticesBlob->GetBufferPointer(), verticesBlob->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&desc, IID_PPV_ARGS(buildVerticesPso_.GetAddressOf())))) {
         return fail("ray tracing vertex prepass pipeline creation failed");
      }
      desc.CS = {indicesBlob->GetBufferPointer(), indicesBlob->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&desc, IID_PPV_ARGS(buildIndicesPso_.GetAddressOf())))) {
         return fail("ray tracing index prepass pipeline creation failed");
      }
   }

   // --- DXR pipeline state ------------------------------------------------
   {
      D3D12_EXPORT_DESC exports[3]{};
      exports[0].Name = L"RayGen";
      exports[1].Name = L"ClosestHit";
      exports[2].Name = L"Miss";
      D3D12_DXIL_LIBRARY_DESC library{};
      library.DXILLibrary = {kRayTracingDxil, kRayTracingDxilSize};
      library.NumExports = 3;
      library.pExports = exports;
      D3D12_HIT_GROUP_DESC hitGroup{};
      hitGroup.HitGroupExport = L"HitGroup";
      hitGroup.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
      hitGroup.ClosestHitShaderImport = L"ClosestHit";
      D3D12_RAYTRACING_SHADER_CONFIG shaderConfig{};
      shaderConfig.MaxPayloadSizeInBytes = 32;
      shaderConfig.MaxAttributeSizeInBytes = 8;
      D3D12_GLOBAL_ROOT_SIGNATURE globalRoot{};
      globalRoot.pGlobalRootSignature = rtRoot_.Get();
      D3D12_RAYTRACING_PIPELINE_CONFIG pipelineConfig{};
      pipelineConfig.MaxTraceRecursionDepth = 1;
      D3D12_STATE_SUBOBJECT subobjects[5]{};
      subobjects[0].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY;
      subobjects[0].pDesc = &library;
      subobjects[1].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP;
      subobjects[1].pDesc = &hitGroup;
      subobjects[2].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG;
      subobjects[2].pDesc = &shaderConfig;
      subobjects[3].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE;
      subobjects[3].pDesc = &globalRoot;
      subobjects[4].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG;
      subobjects[4].pDesc = &pipelineConfig;
      D3D12_STATE_OBJECT_DESC desc{};
      desc.Type = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
      desc.NumSubobjects = 5;
      desc.pSubobjects = subobjects;
      if (FAILED(device_->CreateStateObject(&desc, IID_PPV_ARGS(rtState_.GetAddressOf())))) {
         return fail("DXR ray tracing pipeline state creation failed");
      }
   }

   // --- descriptor heap, SBT and constants -------------------------------
   {
      D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
      heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
      heapDesc.NumDescriptors = kDescriptorCount;
      heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
      if (FAILED(device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap_.GetAddressOf())))) {
         return fail("ray tracing descriptor heap creation failed");
      }
      descriptorSize_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
   }
   {
      if (!create_buffer(device_.Get(), kShaderTableRecordSize * 3, D3D12_RESOURCE_FLAG_NONE,
             D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD, sbt_)) {
         return fail("ray tracing shader binding table creation failed");
      }
      Microsoft::WRL::ComPtr<ID3D12StateObjectProperties> properties;
      if (FAILED(rtState_.As(&properties))) {
         return fail("ray tracing state object properties unavailable");
      }
      const void *rayGenId = properties->GetShaderIdentifier(L"RayGen");
      const void *missId = properties->GetShaderIdentifier(L"Miss");
      const void *hitId = properties->GetShaderIdentifier(L"HitGroup");
      if (rayGenId == nullptr || missId == nullptr || hitId == nullptr) {
         return fail("ray tracing shader identifiers unavailable");
      }
      void *mapped = nullptr;
      if (FAILED(sbt_->Map(0, nullptr, &mapped))) {
         return fail("ray tracing shader binding table map failed");
      }
      std::memset(mapped, 0, kShaderTableRecordSize * 3);
      std::memcpy(mapped, rayGenId, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
      std::memcpy(static_cast<unsigned char *>(mapped) + kShaderTableRecordSize,
         missId, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
      std::memcpy(static_cast<unsigned char *>(mapped) + kShaderTableRecordSize * 2,
         hitId, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
      sbt_->Unmap(0, nullptr);
      sbtRayGen_ = sbt_->GetGPUVirtualAddress();
      sbtMiss_ = sbtRayGen_ + kShaderTableRecordSize;
      sbtHitGroup_ = sbtRayGen_ + kShaderTableRecordSize * 2;
   }
   if (!create_buffer(device_.Get(), 256, D3D12_RESOURCE_FLAG_NONE,
          D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD, constants_)) {
      return fail("ray tracing constant buffer creation failed");
   }

   available_ = true;
   status_ = options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1 ? "dxr-1.1" : "dxr-1.0";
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
   UINT scale = 1;
   scale = std::max(scale, (width + kMaxGridWidth - 1) / kMaxGridWidth);
   scale = std::max(scale, (height + kMaxGridHeight - 1) / kMaxGridHeight);
   gridWidth_ = std::max(2u, width / scale);
   gridHeight_ = std::max(2u, height / scale);
   vertexCount_ = gridWidth_ * gridHeight_;
   indexCount_ = 2 * (gridWidth_ - 1) * (gridHeight_ - 1) * 3;

   if (!create_texture(device_.Get(), width, height, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, history_[0])
       || !create_texture(device_.Get(), width, height, DXGI_FORMAT_R16G16B16A16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, history_[1])) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing history texture creation failed";
      return false;
   }
   const UINT64 vertexBytes = static_cast<UINT64>(vertexCount_) * sizeof(float) * 4;
   const UINT64 indexBytes = static_cast<UINT64>(indexCount_) * sizeof(std::uint32_t);
   if (!create_buffer(device_.Get(), vertexBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
          D3D12_RESOURCE_STATE_COMMON, D3D12_HEAP_TYPE_DEFAULT, vertexBuffer_)
       || !create_buffer(device_.Get(), indexBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
          D3D12_RESOURCE_STATE_COMMON, D3D12_HEAP_TYPE_DEFAULT, indexBuffer_)) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing geometry buffer creation failed";
      return false;
   }

   D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
   geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
   geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
   geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
   geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
   geometry.Triangles.IndexCount = indexCount_;
   geometry.Triangles.VertexCount = vertexCount_;
   geometry.Triangles.IndexBuffer = indexBuffer_->GetGPUVirtualAddress();
   geometry.Triangles.VertexBuffer.StartAddress = vertexBuffer_->GetGPUVirtualAddress();
   geometry.Triangles.VertexBuffer.StrideInBytes = sizeof(float) * 4;
   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blasInputs{};
   blasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
   blasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
   blasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
   blasInputs.NumDescs = 1;
   blasInputs.pGeometryDescs = &geometry;
   D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blasInfo{};
   device_->GetRaytracingAccelerationStructurePrebuildInfo(&blasInputs, &blasInfo);
   if (blasInfo.ResultDataMaxSizeInBytes == 0 || blasInfo.ScratchDataSizeInBytes == 0) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing BLAS prebuild info unavailable";
      return false;
   }
   if (!create_buffer(device_.Get(), blasInfo.ScratchDataSizeInBytes,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
          D3D12_HEAP_TYPE_DEFAULT, blasScratch_)
       || !create_buffer(device_.Get(), blasInfo.ResultDataMaxSizeInBytes,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
          D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
          D3D12_HEAP_TYPE_DEFAULT, blasResult_)) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing BLAS buffer creation failed";
      return false;
   }

   if (!create_buffer(device_.Get(), sizeof(D3D12_RAYTRACING_INSTANCE_DESC), D3D12_RESOURCE_FLAG_NONE,
          D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_HEAP_TYPE_UPLOAD, instanceBuffer_)) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing instance buffer creation failed";
      return false;
   }
   {
      D3D12_RAYTRACING_INSTANCE_DESC instance{};
      const float identity[12] = {1.0f, 0.0f, 0.0f, 0.0f,
                                  0.0f, 1.0f, 0.0f, 0.0f,
                                  0.0f, 0.0f, 1.0f, 0.0f};
      std::memcpy(instance.Transform, identity, sizeof(identity));
      instance.InstanceID = 0;
      instance.InstanceContributionToHitGroupIndex = 0;
      instance.InstanceMask = 0xFF;
      instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
      instance.AccelerationStructure = blasResult_->GetGPUVirtualAddress();
      void *mapped = nullptr;
      if (FAILED(instanceBuffer_->Map(0, nullptr, &mapped))) {
         release_size_resources();
         if (reason != nullptr) *reason = "ray tracing instance buffer map failed";
         return false;
      }
      std::memcpy(mapped, &instance, sizeof(instance));
      instanceBuffer_->Unmap(0, nullptr);
   }

   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasInputs{};
   tlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
   tlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
   tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
   tlasInputs.NumDescs = 1;
   tlasInputs.InstanceDescs = instanceBuffer_->GetGPUVirtualAddress();
   D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlasInfo{};
   device_->GetRaytracingAccelerationStructurePrebuildInfo(&tlasInputs, &tlasInfo);
   if (tlasInfo.ResultDataMaxSizeInBytes == 0 || tlasInfo.ScratchDataSizeInBytes == 0) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing TLAS prebuild info unavailable";
      return false;
   }
   if (!create_buffer(device_.Get(), tlasInfo.ScratchDataSizeInBytes,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
          D3D12_HEAP_TYPE_DEFAULT, tlasScratch_)
       || !create_buffer(device_.Get(), tlasInfo.ResultDataMaxSizeInBytes,
          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
          D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
          D3D12_HEAP_TYPE_DEFAULT, tlasResult_)) {
      release_size_resources();
      if (reason != nullptr) *reason = "ray tracing TLAS buffer creation failed";
      return false;
   }
   sized_ = true;
   return true;
}

bool RayTracingRenderer::render(ID3D12GraphicsCommandList *list, ID3D12Resource *colour,
   DXGI_FORMAT colourFormat, ID3D12Resource *depth, ID3D12Resource *motion,
   ID3D12Resource *output, const RayTracingFrameParams &params)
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
      available_ = false;
      return false;
   }
   Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> list4;
   if (FAILED(list->QueryInterface(IID_PPV_ARGS(list4.GetAddressOf())))) return false;

   const int readIndex = static_cast<int>(historyIndex_);
   const int writeIndex = 1 - readIndex;
   const bool effectiveReset = params.reset || firstFrame_;
   const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = heap_->GetCPUDescriptorHandleForHeapStart();
   const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = heap_->GetGPUDescriptorHandleForHeapStart();
   auto cpuAt = [&](UINT slot) {
      D3D12_CPU_DESCRIPTOR_HANDLE handle = cpuStart;
      handle.ptr += static_cast<SIZE_T>(slot) * descriptorSize_;
      return handle;
   };
   auto gpuAt = [&](UINT slot) {
      D3D12_GPU_DESCRIPTOR_HANDLE handle = gpuStart;
      handle.ptr += static_cast<UINT64>(slot) * descriptorSize_;
      return handle;
   };
   auto write_texture_srv = [&](UINT slot, ID3D12Resource *resource, DXGI_FORMAT format) {
      D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
      desc.Format = format;
      desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      desc.Texture2D.MostDetailedMip = 0;
      desc.Texture2D.MipLevels = 1;
      desc.Texture2D.PlaneSlice = 0;
      desc.Texture2D.ResourceMinLODClamp = 0.0f;
      device_->CreateShaderResourceView(resource, &desc, cpuAt(slot));
   };
   write_texture_srv(kSlotColour, colour, colourFormat);
   write_texture_srv(kSlotDepth, depth, DXGI_FORMAT_R32_FLOAT);
   write_texture_srv(kSlotMotion, motion, DXGI_FORMAT_R16G16_FLOAT);
   write_texture_srv(kSlotHistory, history_[readIndex].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
   {
      D3D12_SHADER_RESOURCE_VIEW_DESC tlasSrv{};
      tlasSrv.Format = DXGI_FORMAT_UNKNOWN;
      tlasSrv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
      tlasSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      tlasSrv.RaytracingAccelerationStructure.Location = tlasResult_->GetGPUVirtualAddress();
      device_->CreateShaderResourceView(nullptr, &tlasSrv, cpuAt(kSlotTlas));
   }
   {
      D3D12_UNORDERED_ACCESS_VIEW_DESC vertexUav{};
      vertexUav.Format = DXGI_FORMAT_UNKNOWN;
      vertexUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      vertexUav.Buffer.NumElements = vertexCount_;
      vertexUav.Buffer.StructureByteStride = sizeof(float) * 4;
      device_->CreateUnorderedAccessView(vertexBuffer_.Get(), nullptr, &vertexUav, cpuAt(kSlotVertexUav));
      D3D12_UNORDERED_ACCESS_VIEW_DESC indexUav{};
      indexUav.Format = DXGI_FORMAT_UNKNOWN;
      indexUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      indexUav.Buffer.NumElements = indexCount_;
      indexUav.Buffer.StructureByteStride = sizeof(std::uint32_t);
      device_->CreateUnorderedAccessView(indexBuffer_.Get(), nullptr, &indexUav, cpuAt(kSlotIndexUav));
      D3D12_UNORDERED_ACCESS_VIEW_DESC outputUav{};
      outputUav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      outputUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      outputUav.Texture2D.MipSlice = 0;
      outputUav.Texture2D.PlaneSlice = 0;
      device_->CreateUnorderedAccessView(output, nullptr, &outputUav, cpuAt(kSlotOutputUav));
      D3D12_UNORDERED_ACCESS_VIEW_DESC historyUav{};
      historyUav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
      historyUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      historyUav.Texture2D.MipSlice = 0;
      historyUav.Texture2D.PlaneSlice = 0;
      device_->CreateUnorderedAccessView(history_[writeIndex].Get(), nullptr, &historyUav,
         cpuAt(kSlotHistoryUav));
   }

   // Fill the per-frame constant buffer.  The overlapping struct layout is
   // shared by both the compute prepass and the ray tracing library.
   TraceConstants constants{};
   std::memcpy(constants.invViewProj, params.camera.invViewProj, sizeof(constants.invViewProj));
   std::memcpy(constants.viewProj, params.camera.viewProj, sizeof(constants.viewProj));
   std::memcpy(constants.cameraPos, params.camera.cameraPosition, sizeof(float) * 3);
   constants.cameraPos[3] = 0.0f;
   constants.grid[0] = static_cast<float>(gridWidth_);
   constants.grid[1] = static_cast<float>(gridHeight_);
   constants.grid[2] = static_cast<float>(width_);
   constants.grid[3] = static_cast<float>(height_);
   constants.rtParams[0] = params.reflectionStrength;
   constants.rtParams[1] = params.roughness;
   constants.rtParams[2] = params.aoRadius;
   constants.rtParams[3] = params.aoStrength;
   constants.rtParams2[0] = params.giStrength;
   constants.rtParams2[1] = params.temporalBlend;
   constants.rtParams2[2] = effectiveReset ? 1.0f : 0.0f;
   constants.rtParams2[3] = static_cast<float>(params.frameIndex % 100000u) * 0.61803398875f;
   constants.rtParams3[0] = params.rayLength;
   constants.rtParams3[1] = static_cast<float>(std::clamp(params.aoSamples, 1, 4));
   constants.rtParams3[2] = 0.0f;
   constants.rtParams3[3] = 0.0f;
   constants.screen[0] = static_cast<float>(width_);
   constants.screen[1] = static_cast<float>(height_);
   constants.screen[2] = 1.0f / static_cast<float>(width_);
   constants.screen[3] = 1.0f / static_cast<float>(height_);
   {
      void *mapped = nullptr;
      if (FAILED(constants_->Map(0, nullptr, &mapped))) return false;
      std::memset(mapped, 0, 256);
      std::memcpy(mapped, &constants, sizeof(constants));
      constants_->Unmap(0, nullptr);
   }

   ID3D12DescriptorHeap *heaps[] = {heap_.Get()};
   list->SetDescriptorHeaps(1, heaps);
   emit_transition(list, history_[readIndex].Get(), historyState_[readIndex],
      D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
   emit_transition(list, history_[writeIndex].Get(), historyState_[writeIndex],
      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
   if (geometryState_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
      D3D12_RESOURCE_BARRIER toUav[2] = {
         transition_barrier(vertexBuffer_.Get(), geometryState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
         transition_barrier(indexBuffer_.Get(), geometryState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
      list->ResourceBarrier(2, toUav);
      geometryState_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
   }

   // --- compute prepass: reconstruct the world-space grid mesh -----------
   list->SetComputeRootSignature(prepassRoot_.Get());
   list->SetComputeRootDescriptorTable(0, gpuAt(kSlotDepth));
   list->SetComputeRootDescriptorTable(1, gpuAt(kSlotVertexUav));
   list->SetComputeRootConstantBufferView(2, constants_->GetGPUVirtualAddress());
   list->SetPipelineState(buildVerticesPso_.Get());
   list->Dispatch((gridWidth_ + 7) / 8, (gridHeight_ + 7) / 8, 1);
   list->SetPipelineState(buildIndicesPso_.Get());
   list->Dispatch((gridWidth_ - 1 + 7) / 8, (gridHeight_ - 1 + 7) / 8, 1);

   D3D12_RESOURCE_BARRIER geometryBarriers[2] = {
      uav_barrier(vertexBuffer_.Get()), uav_barrier(indexBuffer_.Get())};
   list->ResourceBarrier(2, geometryBarriers);
   D3D12_RESOURCE_BARRIER toGeometryInput[2] = {
      transition_barrier(vertexBuffer_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
      transition_barrier(indexBuffer_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
   list->ResourceBarrier(2, toGeometryInput);
   geometryState_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

   // --- acceleration structure build -------------------------------------
   D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
   geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
   geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
   geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
   geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
   geometry.Triangles.IndexCount = indexCount_;
   geometry.Triangles.VertexCount = vertexCount_;
   geometry.Triangles.IndexBuffer = indexBuffer_->GetGPUVirtualAddress();
   geometry.Triangles.VertexBuffer.StartAddress = vertexBuffer_->GetGPUVirtualAddress();
   geometry.Triangles.VertexBuffer.StrideInBytes = sizeof(float) * 4;
   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blasInputs{};
   blasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
   blasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
   blasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
   blasInputs.NumDescs = 1;
   blasInputs.pGeometryDescs = &geometry;
   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blasBuild{};
   blasBuild.Inputs = blasInputs;
   blasBuild.ScratchAccelerationStructureData = blasScratch_->GetGPUVirtualAddress();
   blasBuild.DestAccelerationStructureData = blasResult_->GetGPUVirtualAddress();
   list4->BuildRaytracingAccelerationStructure(&blasBuild, 0, nullptr);
   D3D12_RESOURCE_BARRIER blasBarrier = uav_barrier(blasResult_.Get());
   list4->ResourceBarrier(1, &blasBarrier);

   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasInputs{};
   tlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
   tlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
   tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
   tlasInputs.NumDescs = 1;
   tlasInputs.InstanceDescs = instanceBuffer_->GetGPUVirtualAddress();
   D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlasBuild{};
   tlasBuild.Inputs = tlasInputs;
   tlasBuild.ScratchAccelerationStructureData = tlasScratch_->GetGPUVirtualAddress();
   tlasBuild.DestAccelerationStructureData = tlasResult_->GetGPUVirtualAddress();
   list4->BuildRaytracingAccelerationStructure(&tlasBuild, 0, nullptr);
   D3D12_RESOURCE_BARRIER tlasBarrier = uav_barrier(tlasResult_.Get());
   list4->ResourceBarrier(1, &tlasBarrier);

   // --- trace -------------------------------------------------------------
   list->SetComputeRootSignature(rtRoot_.Get());
   list->SetComputeRootDescriptorTable(0, gpuAt(kSlotColour));
   list->SetComputeRootDescriptorTable(1, gpuAt(kSlotOutputUav));
   list->SetComputeRootConstantBufferView(2, constants_->GetGPUVirtualAddress());
   list4->SetPipelineState1(rtState_.Get());
   D3D12_DISPATCH_RAYS_DESC rays{};
   rays.RayGenerationShaderRecord.StartAddress = sbtRayGen_;
   rays.RayGenerationShaderRecord.SizeInBytes = kShaderTableRecordSize;
   rays.MissShaderTable.StartAddress = sbtMiss_;
   rays.MissShaderTable.SizeInBytes = kShaderTableRecordSize;
   rays.MissShaderTable.StrideInBytes = kShaderTableRecordSize;
   rays.HitGroupTable.StartAddress = sbtHitGroup_;
   rays.HitGroupTable.SizeInBytes = kShaderTableRecordSize;
   rays.HitGroupTable.StrideInBytes = kShaderTableRecordSize;
   rays.Width = width_;
   rays.Height = height_;
   rays.Depth = 1;
   list4->DispatchRays(&rays);

   historyIndex_ = static_cast<UINT>(writeIndex);
   firstFrame_ = false;
   return true;
}

}  // namespace prismshade::windows

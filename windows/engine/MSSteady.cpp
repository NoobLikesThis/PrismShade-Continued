#include "MSSteady.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <vector>

#include <d3dcompiler.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint32_t kMaxRuns = 64;

constexpr float kHistoryWeight = MSSteadyHistoryWeight;
constexpr float kDemodulationFloor = MSSteadyDemodulationFloor;
constexpr float kDepthTolerance = MSSteadyDepthTolerance;
constexpr float kColorTolerance = MSSteadyColorTolerance;
constexpr float kSkyDistance = MSSteadySkyDistance;

// Every kernel of the steady pass.
//   - cs_steady_across (64x1 LDS tile): loads depth/before/scene once per pixel
//     (8x fewer global loads, 8x fewer demodulation divisions) and runs all
//     horizontal bilateral taps strictly from on-chip LDS with combined single exp().
//   - cs_steady_down (8x16 LDS tile): loads RGBA16F scratch + before once per pixel
//     (6x fewer global loads) and runs all vertical taps from LDS with single exp().
//   - ps_steady_over_time_apply (MRT): fuses temporal reprojection + scene RGB apply
//     into ONE pass using CPU-precomputed relative rotation/translation (eliminates
//     1 fullscreen pass and 16.6 MB/frame RGBA16F read).
constexpr char kSteadySource[] = R"hlsl(
Texture2D<float4> before_tex : register(t0);
Texture2D<float> depth_tex : register(t1);
Texture2D<float4> spatial_tex : register(t2);
Texture2D<float4> history_tex : register(t3);
Texture2D<float4> scene_tex : register(t4);
RWTexture2D<float4> out_uav : register(u0);
SamplerState point_clamp : register(s0);
SamplerState linear_clamp : register(s1);

cbuffer SteadyConstants : register(b0) {
    float2 scene_size;
    float2 depth_size;
    int reach;
    int temporal;
    float depth_tolerance;
    float color_tolerance;
    float demodulation_floor;
    float history_weight;
    float sky_distance;
    float current_near;
    float4 current_view[3];
    float4 previous_view[3];
    float2 current_projection;
    float2 previous_projection;
};

cbuffer SteadyDerived : register(b1) {
    float4 rel_rot0;      // xyz = row 0 of prevRot * transpose(currRot), w = rel_trans.x
    float4 rel_rot1;      // xyz = row 1, w = rel_trans.y
    float4 rel_rot2;      // xyz = row 2, w = rel_trans.z
    float4 precomp0;      // xy = 1/scene_size, z = 1/(color_tolerance^2), w = same_depth_size (>0.5)
    float4 precomp1;      // xy = 1/current_projection, zw = depth_size / scene_size
};

float depth_at(int2 pixel) {
    if (precomp0.w > 0.5) {
        return depth_tex.Load(int3(pixel, 0));
    }
    int2 depth_pixel = clamp(int2((float2(pixel) + 0.5) * precomp1.zw),
                             int2(0, 0), int2(depth_size) - 1);
    return depth_tex.Load(int3(depth_pixel, 0));
}

float relative_distance(float value) {
    return value > 0.0 ? 1.0 / value : 0.0;
}

float surface_slope(float centre, float before, float after) {
    float change_before = abs(before - centre);
    float change_after = abs(after - centre);
    return change_before <= change_after ? centre - before : after - centre;
}

float combined_weight(float centre, bool centre_sky, float inv_depth_tol,
                      float neighbour, float slope, float offset, float box,
                      float3 centre_before, float3 sample_before) {
    float3 delta = sample_before - centre_before;
    float col_term = dot(delta, delta) * precomp0.z;
    bool neighbour_sky = neighbour <= 0.0;
    if (centre_sky || neighbour_sky) {
        return (centre_sky && neighbour_sky) ? (box * exp(-col_term)) : 0.0;
    }
    float error = (neighbour - (centre + slope * offset)) * inv_depth_tol;
    return box * exp(-error * error - col_term);
}

#ifdef PASS_ACROSS
// 64x1 horizontal strip + 4px halo each side = 72 entries (2,016 B LDS).
groupshared float sDist[72];
groupshared float3 sBefore[72];
groupshared float3 sDemod[72];

void load_across_entry(uint slot, int x, int y, int maxX) {
    int2 p = int2(clamp(x, 0, maxX), y);
    float3 bef = before_tex.Load(int3(p, 0)).rgb;
    float3 aft = scene_tex.Load(int3(p, 0)).rgb;
    sDist[slot] = relative_distance(depth_at(p));
    sBefore[slot] = bef;
    sDemod[slot] = (aft - bef) / (bef + demodulation_floor);
}

[numthreads(64, 1, 1)]
void cs_steady_across(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
    int w = (int)scene_size.x;
    int h = (int)scene_size.y;
    int maxX = w - 1;
    int y = min((int)id.y, h - 1);
    int baseX = (int)(gid.x * 64u) - 4;

    load_across_entry(gtid.x, baseX + (int)gtid.x, y, maxX);
    if (gtid.x < 8u) {
        load_across_entry(gtid.x + 64u, baseX + (int)(gtid.x + 64u), y, maxX);
    }
    GroupMemoryBarrierWithGroupSync();

    if ((int)id.x >= w || (int)id.y >= h) return;

    uint lx = gtid.x + 4u;
    float centre = sDist[lx];
    float slope = surface_slope(centre, sDist[lx - 1u], sDist[lx + 1u]);
    bool centre_sky = centre <= 0.0;
    float inv_depth_tol = centre_sky ? 0.0 : (1.0 / (centre * depth_tolerance));
    float3 centre_before = sBefore[lx];
    float3 sum = sDemod[lx];
    float total = 1.0;

#if defined(FIXED_REACH)
    [unroll]
    for (int offset = -FIXED_REACH; offset <= FIXED_REACH; ++offset) {
        if (offset == 0) continue;
        uint idx = (uint)((int)lx + offset);
        float box = (abs(offset) == FIXED_REACH) ? 0.5 : 1.0;
        float weight = combined_weight(centre, centre_sky, inv_depth_tol, sDist[idx],
                                       slope, float(offset), box, centre_before, sBefore[idx]);
        sum += sDemod[idx] * weight;
        total += weight;
    }
#else
    [loop]
    for (int offset = -reach; offset <= reach; ++offset) {
        if (offset == 0) continue;
        uint idx = (uint)((int)lx + offset);
        float box = (abs(offset) == reach) ? 0.5 : 1.0;
        float weight = combined_weight(centre, centre_sky, inv_depth_tol, sDist[idx],
                                       slope, float(offset), box, centre_before, sBefore[idx]);
        sum += sDemod[idx] * weight;
        total += weight;
    }
#endif

    out_uav[id.xy] = float4(sum / max(total, 1e-6), min(centre, sky_distance));
}
#endif

#ifdef PASS_DOWN
// 8x16 vertical tile + 4px halo top/bottom = 24x8 entries (5,376 B LDS; 8x float4 = 32 conflict-free banks).
groupshared float4 sSpatial[24][8];
groupshared float3 sBeforeD[24][8];

void load_down_entry(uint ly, uint lx, int x, int y, int maxY) {
    int2 p = int2(x, clamp(y, 0, maxY));
    sSpatial[ly][lx] = spatial_tex.Load(int3(p, 0));
    sBeforeD[ly][lx] = before_tex.Load(int3(p, 0)).rgb;
}

[numthreads(8, 16, 1)]
void cs_steady_down(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
    int w = (int)scene_size.x;
    int h = (int)scene_size.y;
    int maxY = h - 1;
    int x = min((int)id.x, w - 1);
    int baseY = (int)(gid.y * 16u) - 4;

    load_down_entry(gtid.y, gtid.x, x, baseY + (int)gtid.y, maxY);
    if (gtid.y < 8u) {
        load_down_entry(gtid.y + 16u, gtid.x, x, baseY + (int)(gtid.y + 16u), maxY);
    }
    GroupMemoryBarrierWithGroupSync();

    if ((int)id.x >= w || (int)id.y >= h) return;

    uint lx = gtid.x;
    uint ly = gtid.y + 4u;
    float4 sp0 = sSpatial[ly][lx];
    float centre = sp0.a;
    float slope = surface_slope(centre, sSpatial[ly - 1u][lx].a, sSpatial[ly + 1u][lx].a);
    bool centre_sky = centre <= 0.0;
    float inv_depth_tol = centre_sky ? 0.0 : (1.0 / (centre * depth_tolerance));
    float3 centre_before = sBeforeD[ly][lx];
    float3 sum = sp0.rgb;
    float total = 1.0;

#if defined(FIXED_REACH)
    [unroll]
    for (int offset = -FIXED_REACH; offset <= FIXED_REACH; ++offset) {
        if (offset == 0) continue;
        uint row = (uint)((int)ly + offset);
        float4 sp = sSpatial[row][lx];
        float box = (abs(offset) == FIXED_REACH) ? 0.5 : 1.0;
        float weight = combined_weight(centre, centre_sky, inv_depth_tol, sp.a,
                                       slope, float(offset), box, centre_before, sBeforeD[row][lx]);
        sum += sp.rgb * weight;
        total += weight;
    }
#else
    [loop]
    for (int offset = -reach; offset <= reach; ++offset) {
        if (offset == 0) continue;
        uint row = (uint)((int)ly + offset);
        float4 sp = sSpatial[row][lx];
        float box = (abs(offset) == reach) ? 0.5 : 1.0;
        float weight = combined_weight(centre, centre_sky, inv_depth_tol, sp.a,
                                       slope, float(offset), box, centre_before, sBeforeD[row][lx]);
        sum += sp.rgb * weight;
        total += weight;
    }
#endif

    out_uav[id.xy] = float4(sum / max(total, 1e-6), 0.0);
}
#endif

struct SteadyMrtOut {
    float4 history : SV_Target0;
    float4 scene   : SV_Target1;
};

SteadyMrtOut ps_steady_over_time_apply(float4 position : SV_Position) {
    int2 pixel = int2(position.xy);
    float4 spatial = spatial_tex.Load(int3(pixel, 0));
    float depth = depth_at(pixel);
    float view_distance = depth > 0.0
        ? min(current_near / depth, sky_distance * 0.99)
        : sky_distance;
    float3 result = spatial.rgb;

    if (temporal != 0) {
        float2 uv = (float2(pixel) + 0.5) * precomp0.xy;
        float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
        float3 ray = float3(ndc * precomp1.xy, -1.0);
        bool sky = depth <= 0.0;
        float3 previous_space;

        if (sky) {
            previous_space = float3(dot(rel_rot0.xyz, ray),
                                    dot(rel_rot1.xyz, ray),
                                    dot(rel_rot2.xyz, ray));
        } else {
            float3 view = ray * view_distance;
            previous_space = float3(dot(rel_rot0.xyz, view) + rel_rot0.w,
                                    dot(rel_rot1.xyz, view) + rel_rot1.w,
                                    dot(rel_rot2.xyz, view) + rel_rot2.w);
        }

        float neg_z = -previous_space.z;
        if (neg_z > 1e-4) {
            float2 previous_ndc = previous_space.xy * previous_projection / neg_z;
            float2 previous_uv = float2(previous_ndc.x * 0.5 + 0.5, 0.5 - previous_ndc.y * 0.5);
            if (all(previous_uv >= 0.0) && all(previous_uv <= 1.0)) {
                float4 history = history_tex.SampleLevel(linear_clamp, previous_uv, 0.0);
                bool matches = sky
                    ? history.a >= sky_distance * 0.99
                    : abs(history.a - view_distance) <= view_distance * 0.05;
                if (matches) {
                    int2 limit = int2(scene_size) - 1;
                    float3 low = spatial.rgb;
                    float3 high = spatial.rgb;
                    [unroll]
                    for (int y = -1; y <= 1; ++y) {
                        [unroll]
                        for (int x = -1; x <= 1; ++x) {
                            if (x == 0 && y == 0) continue;
                            int2 neighbour_pixel = clamp(pixel + int2(x, y), int2(0, 0), limit);
                            float3 sample_colour = spatial_tex.Load(int3(neighbour_pixel, 0)).rgb;
                            low = min(low, sample_colour);
                            high = max(high, sample_colour);
                        }
                    }
                    float3 margin = (high - low) * 0.25 + 0.01;
                    result = lerp(spatial.rgb, clamp(history.rgb, low - margin, high + margin), history_weight);
                }
            }
        }
    }

    float4 before = before_tex.Load(int3(pixel, 0));
    float3 added = result * (before.rgb + demodulation_floor);

    SteadyMrtOut output;
    output.history = float4(result, view_distance);
    output.scene = float4(before.rgb + added, before.a);
    return output;
}

float4 vs_fullscreen(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
)hlsl";

DXGI_FORMAT typed_scene_format(DXGI_FORMAT format) {
   switch (format) {
   case DXGI_FORMAT_R8G8B8A8_TYPELESS:
      return DXGI_FORMAT_R8G8B8A8_UNORM;
   case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      return DXGI_FORMAT_B8G8R8A8_UNORM;
   case DXGI_FORMAT_R10G10B10A2_TYPELESS:
      return DXGI_FORMAT_R10G10B10A2_UNORM;
   case DXGI_FORMAT_R16G16B16A16_TYPELESS:
      return DXGI_FORMAT_R16G16B16A16_FLOAT;
   default:
      return format;
   }
}

bool apply_format_supported(DXGI_FORMAT format) {
   switch (typed_scene_format(format)) {
   case DXGI_FORMAT_R8G8B8A8_UNORM:
   case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
   case DXGI_FORMAT_B8G8R8A8_UNORM:
   case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
   case DXGI_FORMAT_R10G10B10A2_UNORM:
   case DXGI_FORMAT_R16G16B16A16_FLOAT:
      return true;
   default:
      return false;
   }
}

DXGI_FORMAT depth_read_format(DXGI_FORMAT format) {
   switch (format) {
   case DXGI_FORMAT_R32_TYPELESS:
   case DXGI_FORMAT_D32_FLOAT:
      return DXGI_FORMAT_R32_FLOAT;
   case DXGI_FORMAT_R32G8X24_TYPELESS:
   case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
      return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
   case DXGI_FORMAT_R24G8_TYPELESS:
   case DXGI_FORMAT_D24_UNORM_S8_UINT:
      return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
   case DXGI_FORMAT_R16_TYPELESS:
   case DXGI_FORMAT_D16_UNORM:
      return DXGI_FORMAT_R16_UNORM;
   default:
      return format;
   }
}

MSSteadyCamera identity_camera() {
   MSSteadyCamera camera;
   camera.world_to_view[0] = 1.0f;
   camera.world_to_view[5] = 1.0f;
   camera.world_to_view[10] = 1.0f;
   camera.projection_x = 1.0f;
   camera.projection_y = 1.0f;
   return camera;
}

struct Run {
   uint64_t key = 0;
   bool begun = false;
   bool has_history = false;
   uint32_t newest = 0;
   uint32_t pattern_pixels = 8;
   uint32_t width = 0;
   uint32_t height = 0;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   MSSteadyCamera previous_camera;
   uint64_t last_used = 0;

   ID3D11Texture2D *scene = nullptr;
   ComPtr<ID3D11ShaderResourceView> scene_view;
   ComPtr<ID3D11RenderTargetView> scene_target;

   ID3D11Texture2D *depth = nullptr;
   DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN;
   uint32_t depth_width = 0;
   uint32_t depth_height = 0;
   ComPtr<ID3D11ShaderResourceView> depth_view;

   ComPtr<ID3D11Texture2D> before;
   ComPtr<ID3D11ShaderResourceView> before_view;

   ComPtr<ID3D11Texture2D> history[2];
   ComPtr<ID3D11ShaderResourceView> history_view[2];
   ComPtr<ID3D11RenderTargetView> history_target[2];
};

struct SteadyDerivedConstants {
   float rel_rot0[4];
   float rel_rot1[4];
   float rel_rot2[4];
   float precomp0[4];
   float precomp1[4];
};
static_assert(sizeof(SteadyDerivedConstants) == 80, "SteadyDerivedConstants must be 16-byte aligned");

struct SavedState {
   ComPtr<ID3D11RenderTargetView> targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
   ComPtr<ID3D11DepthStencilView> depth;
   UINT viewport_count = 0;
   D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
   UINT scissor_count = 0;
   D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
   ComPtr<ID3D11RasterizerState> rasterizer;
   ComPtr<ID3D11BlendState> blend;
   FLOAT blend_factor[4] = {};
   UINT sample_mask = 0;
   ComPtr<ID3D11VertexShader> vertex_shader;
   ComPtr<ID3D11PixelShader> pixel_shader;
   ComPtr<ID3D11ComputeShader> compute_shader;
   ComPtr<ID3D11InputLayout> input_layout;
   D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
   ComPtr<ID3D11Buffer> ps_constants[2];
   ComPtr<ID3D11Buffer> cs_constants[2];
   ComPtr<ID3D11ShaderResourceView> ps_views[5];
   ComPtr<ID3D11ShaderResourceView> cs_views[5];
   ComPtr<ID3D11UnorderedAccessView> cs_uav;
   ComPtr<ID3D11SamplerState> samplers[2];

   void save(ID3D11DeviceContext *context) {
      ID3D11RenderTargetView *raw_targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
      context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, raw_targets,
                                 depth.ReleaseAndGetAddressOf());
      for (size_t index = 0; index < std::size(raw_targets); ++index) {
         targets[index].Attach(raw_targets[index]);
      }

      viewport_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
      context->RSGetViewports(&viewport_count, viewports);

      scissor_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
      context->RSGetScissorRects(&scissor_count, scissors);
      context->RSGetState(rasterizer.ReleaseAndGetAddressOf());

      context->OMGetBlendState(blend.ReleaseAndGetAddressOf(), blend_factor, &sample_mask);
      context->VSGetShader(vertex_shader.ReleaseAndGetAddressOf(), nullptr, nullptr);
      context->PSGetShader(pixel_shader.ReleaseAndGetAddressOf(), nullptr, nullptr);
      context->CSGetShader(compute_shader.ReleaseAndGetAddressOf(), nullptr, nullptr);
      context->IAGetInputLayout(input_layout.ReleaseAndGetAddressOf());
      context->IAGetPrimitiveTopology(&topology);

      ID3D11Buffer *raw_ps_cb[2] = {};
      context->PSGetConstantBuffers(0, 2, raw_ps_cb);
      for (int i = 0; i < 2; ++i) ps_constants[i].Attach(raw_ps_cb[i]);

      ID3D11Buffer *raw_cs_cb[2] = {};
      context->CSGetConstantBuffers(0, 2, raw_cs_cb);
      for (int i = 0; i < 2; ++i) cs_constants[i].Attach(raw_cs_cb[i]);

      ID3D11ShaderResourceView *raw_ps_views[5] = {};
      context->PSGetShaderResources(0, 5, raw_ps_views);
      for (int i = 0; i < 5; ++i) ps_views[i].Attach(raw_ps_views[i]);

      ID3D11ShaderResourceView *raw_cs_views[5] = {};
      context->CSGetShaderResources(0, 5, raw_cs_views);
      for (int i = 0; i < 5; ++i) cs_views[i].Attach(raw_cs_views[i]);

      ID3D11UnorderedAccessView *raw_uav = nullptr;
      context->CSGetUnorderedAccessViews(0, 1, &raw_uav);
      cs_uav.Attach(raw_uav);

      ID3D11SamplerState *raw_samplers[2] = {};
      context->PSGetSamplers(0, 2, raw_samplers);
      for (int i = 0; i < 2; ++i) samplers[i].Attach(raw_samplers[i]);
   }

   void restore(ID3D11DeviceContext *context) {
      ID3D11UnorderedAccessView *null_uav = nullptr;
      context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);

      ID3D11ShaderResourceView *raw_cs_views[5] = {};
      for (int i = 0; i < 5; ++i) raw_cs_views[i] = cs_views[i].Get();
      context->CSSetShaderResources(0, 5, raw_cs_views);

      ID3D11Buffer *raw_cs_cb[2] = {cs_constants[0].Get(), cs_constants[1].Get()};
      context->CSSetConstantBuffers(0, 2, raw_cs_cb);
      context->CSSetShader(compute_shader.Get(), nullptr, 0);

      ID3D11UnorderedAccessView *orig_uav = cs_uav.Get();
      if (orig_uav != nullptr) {
         context->CSSetUnorderedAccessViews(0, 1, &orig_uav, nullptr);
      }

      ID3D11RenderTargetView *raw_targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
      for (size_t index = 0; index < std::size(raw_targets); ++index) {
         raw_targets[index] = targets[index].Get();
      }
      context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, raw_targets, depth.Get());
      context->RSSetViewports(viewport_count, viewports);
      context->RSSetScissorRects(scissor_count, scissors);
      context->RSSetState(rasterizer.Get());
      context->OMSetBlendState(blend.Get(), blend_factor, sample_mask);
      context->VSSetShader(vertex_shader.Get(), nullptr, 0);
      context->PSSetShader(pixel_shader.Get(), nullptr, 0);
      context->IASetInputLayout(input_layout.Get());
      context->IASetPrimitiveTopology(topology);

      ID3D11Buffer *raw_ps_cb[2] = {ps_constants[0].Get(), ps_constants[1].Get()};
      context->PSSetConstantBuffers(0, 2, raw_ps_cb);

      ID3D11ShaderResourceView *raw_ps_views[5] = {};
      for (int i = 0; i < 5; ++i) raw_ps_views[i] = ps_views[i].Get();
      context->PSSetShaderResources(0, 5, raw_ps_views);

      ID3D11SamplerState *raw_samplers[2] = {samplers[0].Get(), samplers[1].Get()};
      context->PSSetSamplers(0, 2, raw_samplers);
   }
};

}  // namespace

struct MSSteady::Impl {
   ID3D11Device *device = nullptr;
   ID3D11DeviceContext *context = nullptr;
   bool kernels_ready = false;
   bool last_temporal = false;
   std::string problem;

   ComPtr<ID3D11VertexShader> vertex_shader;
   // Specialized unrolled LDS compute shaders for reach=4 (SSR/GI), reach=2 (MXAO), and generic.
   ComPtr<ID3D11ComputeShader> across_cs_r4;
   ComPtr<ID3D11ComputeShader> across_cs_r2;
   ComPtr<ID3D11ComputeShader> across_cs_gen;
   ComPtr<ID3D11ComputeShader> down_cs_r4;
   ComPtr<ID3D11ComputeShader> down_cs_r2;
   ComPtr<ID3D11ComputeShader> down_cs_gen;
   ComPtr<ID3D11PixelShader> over_time_apply_shader;
   ComPtr<ID3D11Buffer> constants;
   ComPtr<ID3D11Buffer> derived_constants;
   ComPtr<ID3D11SamplerState> point_sampler;
   ComPtr<ID3D11SamplerState> linear_sampler;
   ComPtr<ID3D11BlendState> mrt_apply_blend;
   ComPtr<ID3D11Texture2D> dummy_depth;
   ComPtr<ID3D11ShaderResourceView> dummy_depth_view;
   uint32_t scratch_width = 0;
   uint32_t scratch_height = 0;
   ComPtr<ID3D11Texture2D> scratch[2];
   ComPtr<ID3D11ShaderResourceView> scratch_view[2];
   ComPtr<ID3D11UnorderedAccessView> scratch_uav[2];
   std::vector<Run> runs;
   uint64_t use_serial = 0;

   bool fail(const std::string &message);
   bool compile(ComPtr<ID3DBlob> &bytecode, const char *entry, const char *profile,
                const D3D_SHADER_MACRO *macros = nullptr);
   bool create_shared();
   void release();
   void release_scratch();
   bool ensure_scratch(uint32_t width, uint32_t height);
   void release_scene_references();
   void trim(uint32_t run_count);

   bool begin(uint32_t group, uint64_t group_key, ID3D11Texture2D *scene, uint32_t width,
              uint32_t height, DXGI_FORMAT format, uint32_t pattern_pixels);
   bool finish(uint32_t group, ID3D11Texture2D *scene, ID3D11Texture2D *depth,
               const MSSteadyCamera *camera);

   bool ensure_run(Run &run, uint32_t width, uint32_t height, DXGI_FORMAT format);
};

bool MSSteady::Impl::fail(const std::string &message) {
   problem = message;
   return false;
}

bool MSSteady::Impl::compile(ComPtr<ID3DBlob> &bytecode, const char *entry, const char *profile,
                             const D3D_SHADER_MACRO *macros) {
   ComPtr<ID3DBlob> errors;
   const UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
   HRESULT result = D3DCompile(kSteadySource, sizeof(kSteadySource) - 1, "MSSteady.hlsl", macros,
                              nullptr, entry, profile, flags, 0,
                              bytecode.ReleaseAndGetAddressOf(), errors.ReleaseAndGetAddressOf());

   if (FAILED(result)) {
      std::string message = std::string("could not compile ") + entry;
      if (errors != nullptr) {
         message += ": ";
         message += static_cast<const char *>(errors->GetBufferPointer());
      }
      return fail(message);
   }
   return true;
}

bool MSSteady::Impl::create_shared() {
   ComPtr<ID3DBlob> vertex_bytecode;
   if (!compile(vertex_bytecode, "vs_fullscreen", "vs_5_0")) {
      return false;
   }
   if (FAILED(device->CreateVertexShader(vertex_bytecode->GetBufferPointer(),
                                        vertex_bytecode->GetBufferSize(), nullptr,
                                        vertex_shader.ReleaseAndGetAddressOf()))) {
      return fail("could not create the steady vertex shader");
   }

   auto make_cs = [this](const char *entry, const D3D_SHADER_MACRO *macros,
                         ComPtr<ID3D11ComputeShader> &shader) {
      ComPtr<ID3DBlob> bytecode;
      if (!compile(bytecode, entry, "cs_5_0", macros)) return false;
      if (FAILED(device->CreateComputeShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(),
                                            nullptr, shader.ReleaseAndGetAddressOf()))) {
         return fail(std::string("could not create the compute shader ") + entry);
      }
      return true;
   };

   const D3D_SHADER_MACRO across_r4[] = {{"PASS_ACROSS", "1"}, {"FIXED_REACH", "4"}, {nullptr, nullptr}};
   const D3D_SHADER_MACRO across_r2[] = {{"PASS_ACROSS", "1"}, {"FIXED_REACH", "2"}, {nullptr, nullptr}};
   const D3D_SHADER_MACRO across_gen[] = {{"PASS_ACROSS", "1"}, {nullptr, nullptr}};
   const D3D_SHADER_MACRO down_r4[] = {{"PASS_DOWN", "1"}, {"FIXED_REACH", "4"}, {nullptr, nullptr}};
   const D3D_SHADER_MACRO down_r2[] = {{"PASS_DOWN", "1"}, {"FIXED_REACH", "2"}, {nullptr, nullptr}};
   const D3D_SHADER_MACRO down_gen[] = {{"PASS_DOWN", "1"}, {nullptr, nullptr}};

   if (!make_cs("cs_steady_across", across_r4, across_cs_r4)
       || !make_cs("cs_steady_across", across_r2, across_cs_r2)
       || !make_cs("cs_steady_across", across_gen, across_cs_gen)
       || !make_cs("cs_steady_down", down_r4, down_cs_r4)
       || !make_cs("cs_steady_down", down_r2, down_cs_r2)
       || !make_cs("cs_steady_down", down_gen, down_cs_gen)) {
      return false;
   }

   ComPtr<ID3DBlob> pixel_bytecode;
   if (!compile(pixel_bytecode, "ps_steady_over_time_apply", "ps_5_0")) {
      return false;
   }
   if (FAILED(device->CreatePixelShader(pixel_bytecode->GetBufferPointer(),
                                       pixel_bytecode->GetBufferSize(), nullptr,
                                       over_time_apply_shader.ReleaseAndGetAddressOf()))) {
      return fail("could not create the pixel shader ps_steady_over_time_apply");
   }

   D3D11_SAMPLER_DESC sampler = {};
   sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
   sampler.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
   sampler.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
   sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
   sampler.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
   sampler.MaxLOD = D3D11_FLOAT32_MAX;
   if (FAILED(device->CreateSamplerState(&sampler, point_sampler.ReleaseAndGetAddressOf()))) {
      return fail("could not create the steady point sampler");
   }

   sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
   if (FAILED(device->CreateSamplerState(&sampler, linear_sampler.ReleaseAndGetAddressOf()))) {
      return fail("could not create the steady linear sampler");
   }

   D3D11_BUFFER_DESC buffer = {};
   buffer.ByteWidth = sizeof(MSSteadyConstants);
   buffer.Usage = D3D11_USAGE_DYNAMIC;
   buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
   buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
   if (FAILED(device->CreateBuffer(&buffer, nullptr, constants.ReleaseAndGetAddressOf()))) {
      return fail("could not create the steady constant buffer");
   }

   buffer.ByteWidth = sizeof(SteadyDerivedConstants);
   if (FAILED(device->CreateBuffer(&buffer, nullptr, derived_constants.ReleaseAndGetAddressOf()))) {
      return fail("could not create the steady derived constant buffer");
   }

   D3D11_BLEND_DESC blend = {};
   blend.IndependentBlendEnable = TRUE;
   blend.RenderTarget[0].BlendEnable = FALSE;
   blend.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
   blend.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
   blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
   blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
   blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
   blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
   blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
   blend.RenderTarget[1] = blend.RenderTarget[0];
   blend.RenderTarget[1].RenderTargetWriteMask =
      D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
   if (FAILED(device->CreateBlendState(&blend, mrt_apply_blend.ReleaseAndGetAddressOf()))) {
      return fail("could not create the steady apply blend state");
   }

   const float zero = 0.0f;
   D3D11_TEXTURE2D_DESC depth_desc = {};
   depth_desc.Width = 1;
   depth_desc.Height = 1;
   depth_desc.MipLevels = 1;
   depth_desc.ArraySize = 1;
   depth_desc.Format = DXGI_FORMAT_R32_FLOAT;
   depth_desc.SampleDesc.Count = 1;
   depth_desc.Usage = D3D11_USAGE_IMMUTABLE;
   depth_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

   D3D11_SUBRESOURCE_DATA depth_data = {};
   depth_data.pSysMem = &zero;
   depth_data.SysMemPitch = sizeof(float);
   if (FAILED(device->CreateTexture2D(&depth_desc, &depth_data, dummy_depth.ReleaseAndGetAddressOf()))) {
      return fail("could not create the steady fallback depth texture");
   }
   if (FAILED(device->CreateShaderResourceView(dummy_depth.Get(), nullptr,
                                              dummy_depth_view.ReleaseAndGetAddressOf()))) {
      return fail("could not view the steady fallback depth texture");
   }

   return true;
}

void MSSteady::Impl::release_scratch() {
   for (uint32_t index = 0; index < 2; ++index) {
      scratch_uav[index].Reset();
      scratch_view[index].Reset();
      scratch[index].Reset();
   }
   scratch_width = 0;
   scratch_height = 0;
}

bool MSSteady::Impl::ensure_scratch(uint32_t width, uint32_t height) {
   if (scratch[0] != nullptr && scratch_width == width && scratch_height == height) {
      return true;
   }
   release_scratch();

   D3D11_TEXTURE2D_DESC desc = {};
   desc.Width = width;
   desc.Height = height;
   desc.MipLevels = 1;
   desc.ArraySize = 1;
   desc.SampleDesc.Count = 1;
   desc.Usage = D3D11_USAGE_DEFAULT;
   desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
   desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

   for (uint32_t index = 0; index < 2; ++index) {
      if (FAILED(device->CreateTexture2D(&desc, nullptr, scratch[index].ReleaseAndGetAddressOf()))
          || FAILED(device->CreateShaderResourceView(scratch[index].Get(), nullptr,
                                                     scratch_view[index].ReleaseAndGetAddressOf()))
          || FAILED(device->CreateUnorderedAccessView(scratch[index].Get(), nullptr,
                                                      scratch_uav[index].ReleaseAndGetAddressOf()))) {
         release_scratch();
         return fail("could not create the steady spatial scratch textures");
      }
   }
   scratch_width = width;
   scratch_height = height;
   return true;
}

void MSSteady::Impl::release() {
   runs.clear();
   release_scratch();
   use_serial = 0;
   vertex_shader.Reset();
   across_cs_r4.Reset();
   across_cs_r2.Reset();
   across_cs_gen.Reset();
   down_cs_r4.Reset();
   down_cs_r2.Reset();
   down_cs_gen.Reset();
   over_time_apply_shader.Reset();
   constants.Reset();
   derived_constants.Reset();
   point_sampler.Reset();
   linear_sampler.Reset();
   mrt_apply_blend.Reset();
   dummy_depth.Reset();
   dummy_depth_view.Reset();
   kernels_ready = false;
}

void MSSteady::Impl::release_scene_references() {
   for (Run &run : runs) {
      run.scene = nullptr;
      run.scene_view.Reset();
      run.scene_target.Reset();
      run.depth = nullptr;
      run.depth_view.Reset();
      run.depth_format = DXGI_FORMAT_UNKNOWN;
      run.depth_width = 0;
      run.depth_height = 0;
      run.begun = false;
   }
}

void MSSteady::Impl::trim(uint32_t run_count) {
   const uint64_t oldest_used = run_count == 0
      ? use_serial + 1
      : use_serial - std::min<uint64_t>(run_count - 1, use_serial);

   for (Run &run : runs) {
      if (run.last_used != 0 && run.last_used < oldest_used) {
         run = Run{};
      }
   }
   if (run_count == 0) {
      release_scratch();
   }
}

bool MSSteady::Impl::ensure_run(Run &run, uint32_t width, uint32_t height, DXGI_FORMAT format) {
   if (!ensure_scratch(width, height)) {
      return false;
   }
   if (run.before.Get() != nullptr && run.width == width && run.height == height
       && run.format == format) {
      return true;
   }

   run.has_history = false;
   run.previous_camera = MSSteadyCamera{};
   run.newest = 0;
   run.scene = nullptr;
   run.scene_view.Reset();
   run.scene_target.Reset();
   run.depth = nullptr;
   run.depth_format = DXGI_FORMAT_UNKNOWN;
   run.depth_width = 0;
   run.depth_height = 0;
   run.depth_view.Reset();
   run.before.Reset();
   run.before_view.Reset();

   for (uint32_t index = 0; index < 2; ++index) {
      run.history[index].Reset();
      run.history_view[index].Reset();
      run.history_target[index].Reset();
   }

   D3D11_TEXTURE2D_DESC desc = {};
   desc.Width = width;
   desc.Height = height;
   desc.MipLevels = 1;
   desc.ArraySize = 1;
   desc.SampleDesc.Count = 1;
   desc.Usage = D3D11_USAGE_DEFAULT;
   desc.Format = format;
   desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

   if (FAILED(device->CreateTexture2D(&desc, nullptr, run.before.ReleaseAndGetAddressOf()))
       || FAILED(device->CreateShaderResourceView(run.before.Get(), nullptr,
                                                run.before_view.ReleaseAndGetAddressOf()))) {
      return fail("could not create the steady before texture");
   }

   desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
   desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

   for (uint32_t index = 0; index < 2; ++index) {
      if (FAILED(device->CreateTexture2D(&desc, nullptr, run.history[index].ReleaseAndGetAddressOf()))
          || FAILED(device->CreateShaderResourceView(run.history[index].Get(), nullptr,
                                                   run.history_view[index].ReleaseAndGetAddressOf()))
          || FAILED(device->CreateRenderTargetView(run.history[index].Get(), nullptr,
                                                  run.history_target[index].ReleaseAndGetAddressOf()))) {
         return fail("could not create the steady history textures");
      }
   }

   run.width = width;
   run.height = height;
   run.format = format;
   return true;
}

bool MSSteady::Impl::begin(uint32_t group, uint64_t group_key, ID3D11Texture2D *scene,
                           uint32_t width, uint32_t height, DXGI_FORMAT format,
                           uint32_t pattern_pixels) {
   if (!kernels_ready || context == nullptr) {
      return fail("the steady kernels are not ready");
   }
   if (scene == nullptr) {
      return fail("no scene texture");
   }
   if (group >= kMaxRuns) {
      return fail("too many steady runs");
   }

   D3D11_TEXTURE2D_DESC scene_desc = {};
   scene->GetDesc(&scene_desc);
   if (format == DXGI_FORMAT_UNKNOWN) {
      format = scene_desc.Format;
   }
   if (scene_desc.Width != width || scene_desc.Height != height) {
      return fail("the scene size does not match the texture");
   }

   const DXGI_FORMAT typed = typed_scene_format(scene_desc.Format);
   if (format == DXGI_FORMAT_UNKNOWN || format == scene_desc.Format) {
      format = typed;
   }
   if (typed != format) {
      return fail("the scene format does not match the texture");
   }
   if (scene_desc.SampleDesc.Count != 1 || scene_desc.MipLevels != 1 || scene_desc.ArraySize != 1) {
      return fail("the scene texture must be a single-sampled 2D texture");
   }
   if ((scene_desc.BindFlags & D3D11_BIND_RENDER_TARGET) == 0) {
      return fail("the scene texture is not a render target");
   }
   if (!apply_format_supported(format)) {
      return fail("the scene format is not supported");
   }

   if (runs.size() <= group) {
      runs.resize(group + 1);
   }

   Run &run = runs[group];
   if (run.key != group_key) {
      run.key = group_key;
      run.has_history = false;
      run.previous_camera = MSSteadyCamera{};
   }

   run.pattern_pixels = pattern_pixels;
   run.begun = false;
   run.last_used = ++use_serial;

   if (!ensure_run(run, width, height, format)) {
      return false;
   }

   if (run.scene != scene || run.scene_view == nullptr || run.scene_target == nullptr) {
      run.scene = scene;
      run.scene_view.Reset();
      run.scene_target.Reset();

      D3D11_SHADER_RESOURCE_VIEW_DESC scene_srv_desc = {};
      scene_srv_desc.Format = format;
      scene_srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      scene_srv_desc.Texture2D.MostDetailedMip = 0;
      scene_srv_desc.Texture2D.MipLevels = 1;
      if (FAILED(device->CreateShaderResourceView(scene, &scene_srv_desc,
                                                 run.scene_view.ReleaseAndGetAddressOf()))) {
         return fail("could not view the scene as a shader resource");
      }

      D3D11_RENDER_TARGET_VIEW_DESC scene_rtv_desc = {};
      scene_rtv_desc.Format = format;
      scene_rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
      scene_rtv_desc.Texture2D.MipSlice = 0;
      if (FAILED(device->CreateRenderTargetView(scene, &scene_rtv_desc,
                                               run.scene_target.ReleaseAndGetAddressOf()))) {
         return fail("could not view the scene as a render target");
      }
   }

   context->OMSetRenderTargets(0, nullptr, nullptr);
   context->CopyResource(run.before.Get(), scene);

   run.begun = true;
   problem.clear();
   return true;
}

bool MSSteady::Impl::finish(uint32_t group, ID3D11Texture2D *scene, ID3D11Texture2D *depth,
                            const MSSteadyCamera *camera) {
   if (!kernels_ready || context == nullptr) {
      return fail("the steady kernels are not ready");
   }
   if (group >= runs.size()) {
      return fail("finish without begin");
   }

   Run &run = runs[group];
   if (!run.begun) {
      return fail("finish without begin");
   }
   run.begun = false;
   if (scene == nullptr || scene != run.scene) {
      return fail("finish got a different scene texture");
   }

   ID3D11ShaderResourceView *depth_resource = dummy_depth_view.Get();
   uint32_t depth_width = 1;
   uint32_t depth_height = 1;

   if (depth != nullptr) {
      D3D11_TEXTURE2D_DESC depth_desc = {};
      depth->GetDesc(&depth_desc);
      depth_width = depth_desc.Width;
      depth_height = depth_desc.Height;

      if (run.depth != depth || run.depth_format != depth_desc.Format
          || run.depth_width != depth_desc.Width || run.depth_height != depth_desc.Height) {
         run.depth = depth;
         run.depth_format = depth_desc.Format;
         run.depth_width = depth_desc.Width;
         run.depth_height = depth_desc.Height;
         run.depth_view.Reset();

         if (depth_desc.SampleDesc.Count == 1) {
            D3D11_SHADER_RESOURCE_VIEW_DESC view_desc = {};
            view_desc.Format = depth_read_format(depth_desc.Format);
            view_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            view_desc.Texture2D.MipLevels = 1;

            if (FAILED(device->CreateShaderResourceView(depth, &view_desc,
                                                       run.depth_view.ReleaseAndGetAddressOf()))) {
               device->CreateShaderResourceView(depth, nullptr,
                                                run.depth_view.ReleaseAndGetAddressOf());
            }
         }
      }

      if (run.depth_view != nullptr) {
         depth_resource = run.depth_view.Get();
      } else {
         depth_width = 1;
         depth_height = 1;
      }
   }

   const bool current_valid = camera != nullptr && camera->valid;
   const bool previous_valid = run.previous_camera.valid;
   const bool temporal = run.has_history && current_valid && previous_valid
      && camera->near_plane > 0.0f;
   last_temporal = temporal;

   const MSSteadyCamera current = current_valid ? *camera : identity_camera();
   const MSSteadyCamera previous = previous_valid ? run.previous_camera : identity_camera();

   MSSteadyConstants values = {};
   values.scene_width = static_cast<float>(run.width);
   values.scene_height = static_cast<float>(run.height);
   values.depth_width = static_cast<float>(depth_width);
   values.depth_height = static_cast<float>(depth_height);
   values.reach = std::clamp(static_cast<int>(run.pattern_pixels / 2u), 1, 4);
   values.temporal = temporal ? 1 : 0;
   values.depth_tolerance = kDepthTolerance;
   values.color_tolerance = kColorTolerance;
   values.demodulation_floor = kDemodulationFloor;
   values.history_weight = kHistoryWeight;
   values.sky_distance = kSkyDistance;
   values.current_near = current_valid ? std::max(camera->near_plane, 0.0f) : 0.0f;

   for (int row = 0; row < 3; ++row) {
      for (int column = 0; column < 4; ++column) {
         values.current_view[row][column] = current.world_to_view[row * 4 + column];
         values.previous_view[row][column] = previous.world_to_view[row * 4 + column];
      }
   }
   values.current_projection_x = current.projection_x;
   values.current_projection_y = current.projection_y;
   values.previous_projection_x = previous.projection_x;
   values.previous_projection_y = previous.projection_y;

   D3D11_MAPPED_SUBRESOURCE mapped = {};
   if (FAILED(context->Map(constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
      return fail("could not update the steady constants");
   }
   std::memcpy(mapped.pData, &values, sizeof(values));
   context->Unmap(constants.Get(), 0);

   SteadyDerivedConstants derived = {};
   float relRot[3][3] = {};
   for (int i = 0; i < 3; ++i) {
      for (int k = 0; k < 3; ++k) {
         relRot[i][k] = values.previous_view[i][0] * values.current_view[k][0]
                      + values.previous_view[i][1] * values.current_view[k][1]
                      + values.previous_view[i][2] * values.current_view[k][2];
      }
   }
   const float ct[3] = {values.current_view[0][3], values.current_view[1][3], values.current_view[2][3]};
   const float relT[3] = {
      values.previous_view[0][3] - (relRot[0][0] * ct[0] + relRot[0][1] * ct[1] + relRot[0][2] * ct[2]),
      values.previous_view[1][3] - (relRot[1][0] * ct[0] + relRot[1][1] * ct[1] + relRot[1][2] * ct[2]),
      values.previous_view[2][3] - (relRot[2][0] * ct[0] + relRot[2][1] * ct[1] + relRot[2][2] * ct[2])};
   derived.rel_rot0[0] = relRot[0][0]; derived.rel_rot0[1] = relRot[0][1]; derived.rel_rot0[2] = relRot[0][2]; derived.rel_rot0[3] = relT[0];
   derived.rel_rot1[0] = relRot[1][0]; derived.rel_rot1[1] = relRot[1][1]; derived.rel_rot1[2] = relRot[1][2]; derived.rel_rot1[3] = relT[1];
   derived.rel_rot2[0] = relRot[2][0]; derived.rel_rot2[1] = relRot[2][1]; derived.rel_rot2[2] = relRot[2][2]; derived.rel_rot2[3] = relT[2];
   derived.precomp0[0] = run.width > 0 ? (1.0f / static_cast<float>(run.width)) : 0.0f;
   derived.precomp0[1] = run.height > 0 ? (1.0f / static_cast<float>(run.height)) : 0.0f;
   derived.precomp0[2] = 1.0f / (kColorTolerance * kColorTolerance);
   derived.precomp0[3] = (depth_width == run.width && depth_height == run.height) ? 1.0f : 0.0f;
   derived.precomp1[0] = (values.current_projection_x != 0.0f) ? (1.0f / values.current_projection_x) : 0.0f;
   derived.precomp1[1] = (values.current_projection_y != 0.0f) ? (1.0f / values.current_projection_y) : 0.0f;
   derived.precomp1[2] = static_cast<float>(depth_width) * derived.precomp0[0];
   derived.precomp1[3] = static_cast<float>(depth_height) * derived.precomp0[1];

   if (FAILED(context->Map(derived_constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
      return fail("could not update the steady derived constants");
   }
   std::memcpy(mapped.pData, &derived, sizeof(derived));
   context->Unmap(derived_constants.Get(), 0);

   SavedState saved;
   saved.save(context);

   // Unbind any caller RTVs so scene_view can bind as CS SRV without hazard.
   context->OMSetRenderTargets(0, nullptr, nullptr);
   ID3D11ShaderResourceView *null_views[5] = {};
   context->PSSetShaderResources(0, 5, null_views);

   ID3D11Buffer *buffers[2] = {constants.Get(), derived_constants.Get()};
   context->CSSetConstantBuffers(0, 2, buffers);

   // Pass 1: LDS-cached horizontal separable bilateral filter (64x1 tiles).
   ID3D11ComputeShader *acrossCs = values.reach == 4 ? across_cs_r4.Get()
      : (values.reach == 2 ? across_cs_r2.Get() : across_cs_gen.Get());
   ID3D11ShaderResourceView *across_views[5] = {
      run.before_view.Get(), depth_resource, nullptr, nullptr, run.scene_view.Get()};
   ID3D11UnorderedAccessView *uav0 = scratch_uav[0].Get();
   context->CSSetShader(acrossCs, nullptr, 0);
   context->CSSetShaderResources(0, 5, across_views);
   context->CSSetUnorderedAccessViews(0, 1, &uav0, nullptr);
   context->Dispatch((run.width + 63u) / 64u, run.height, 1u);

   // Pass 2: LDS-cached vertical separable bilateral filter (8x16 tiles).
   ID3D11UnorderedAccessView *null_uav = nullptr;
   context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
   ID3D11ComputeShader *downCs = values.reach == 4 ? down_cs_r4.Get()
      : (values.reach == 2 ? down_cs_r2.Get() : down_cs_gen.Get());
   ID3D11ShaderResourceView *down_views[5] = {
      run.before_view.Get(), nullptr, scratch_view[0].Get(), nullptr, nullptr};
   ID3D11UnorderedAccessView *uav1 = scratch_uav[1].Get();
   context->CSSetShader(downCs, nullptr, 0);
   context->CSSetShaderResources(0, 5, down_views);
   context->CSSetUnorderedAccessViews(0, 1, &uav1, nullptr);
   context->Dispatch((run.width + 7u) / 8u, (run.height + 15u) / 16u, 1u);

   // Unbind CS UAV/SRVs before PS MRT reads scratch_view[1] and writes scene_target.
   context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
   context->CSSetShaderResources(0, 5, null_views);

   // Pass 3: Fused temporal reprojection + scene apply MRT pass.
   const uint32_t next = 1u - run.newest;
   D3D11_VIEWPORT viewport = {};
   viewport.Width = static_cast<float>(run.width);
   viewport.Height = static_cast<float>(run.height);
   viewport.MaxDepth = 1.0f;
   context->RSSetViewports(1, &viewport);
   context->RSSetState(nullptr);
   context->IASetInputLayout(nullptr);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context->VSSetShader(vertex_shader.Get(), nullptr, 0);
   context->PSSetShader(over_time_apply_shader.Get(), nullptr, 0);
   ID3D11SamplerState *samplers[2] = {point_sampler.Get(), linear_sampler.Get()};
   context->PSSetSamplers(0, 2, samplers);
   context->PSSetConstantBuffers(0, 2, buffers);
   ID3D11RenderTargetView *mrt[2] = {run.history_target[next].Get(), run.scene_target.Get()};
   context->OMSetRenderTargets(2, mrt, nullptr);
   context->OMSetBlendState(mrt_apply_blend.Get(), nullptr, 0xFFFFFFFFu);
   ID3D11ShaderResourceView *fused_views[5] = {
      run.before_view.Get(), depth_resource, scratch_view[1].Get(),
      run.history_view[run.newest].Get(), nullptr};
   context->PSSetShaderResources(0, 5, fused_views);
   context->Draw(3, 0);

   saved.restore(context);

   run.newest = next;
   run.has_history = true;
   run.previous_camera = camera != nullptr ? *camera : MSSteadyCamera{};

   problem.clear();
   return true;
}

MSSteady::MSSteady() : impl_(std::make_unique<Impl>()) {}

MSSteady::~MSSteady() = default;

bool MSSteady::initialize(ID3D11Device *device, ID3D11DeviceContext *context) {
   impl_->release();
   impl_->problem.clear();
   if (device == nullptr || context == nullptr) {
      return impl_->fail("no Direct3D device");
   }
   impl_->device = device;
   impl_->context = context;
   if (!impl_->create_shared()) {
      return false;
   }
   impl_->kernels_ready = true;
   return true;
}

void MSSteady::shutdown() {
   impl_->release();
   impl_->device = nullptr;
   impl_->context = nullptr;
   impl_->problem.clear();
}

bool MSSteady::ready() const { return impl_->kernels_ready; }
const std::string &MSSteady::problem() const { return impl_->problem; }
bool MSSteady::last_temporal() const { return impl_->last_temporal; }

void MSSteady::reset() {
   for (Run &run : impl_->runs) {
      run.has_history = false;
      run.previous_camera = MSSteadyCamera{};
   }
   impl_->problem.clear();
}

void MSSteady::release_scene_references() { impl_->release_scene_references(); }
void MSSteady::trim(uint32_t run_count) { impl_->trim(run_count); }

bool MSSteady::begin(uint32_t group, uint64_t group_key, ID3D11Texture2D *scene, uint32_t width,
                     uint32_t height, DXGI_FORMAT format, uint32_t pattern_pixels) {
   return impl_->begin(group, group_key, scene, width, height, format, pattern_pixels);
}

bool MSSteady::finish(uint32_t group, ID3D11Texture2D *scene, ID3D11Texture2D *depth,
                      const MSSteadyCamera *camera) {
   return impl_->finish(group, scene, depth, camera);
}

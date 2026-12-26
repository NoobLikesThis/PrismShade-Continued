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

// The kernels read these from the constant buffer; the CPU side fills it from
// the header's constants so the two cannot drift.
constexpr float kHistoryWeight = MSSteadyHistoryWeight;
constexpr float kDemodulationFloor = MSSteadyDemodulationFloor;
constexpr float kDepthTolerance = MSSteadyDepthTolerance;
constexpr float kColorTolerance = MSSteadyColorTolerance;
constexpr float kSkyDistance = MSSteadySkyDistance;

// Every kernel of the steady pass. The cbuffer matches MSSteadyConstants field
// for field; the CPU struct's static_asserts are in MSSteady.h.
constexpr char kSteadySource[] = R"hlsl(
Texture2D<float4> before_tex : register(t0);
Texture2D<float> depth_tex : register(t1);
Texture2D<float4> spatial_tex : register(t2);
Texture2D<float4> history_tex : register(t3);
Texture2D<float4> scene_tex : register(t4);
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

// Reads depth through its first channel, rescaling to the depth texture's own
// size so a half-resolution depth buffer still lines up.
float depth_at(int2 pixel) {
    float2 uv = (float2(pixel) + 0.5) / scene_size;
    int2 depth_pixel = clamp(int2(uv * depth_size), int2(0, 0), int2(depth_size) - 1);
    return depth_tex.Load(int3(depth_pixel, 0));
}

// Reversed-Z with no far plane: view distance in near-plane units, sky 0.
float relative_distance(float value) {
    return value > 0.0 ? 1.0 / value : 0.0;
}

// The neighbour with the smaller change defines the plane, so a depth edge on
// one side does not tilt it.
float surface_slope(float centre, float before, float after) {
    float change_before = abs(before - centre);
    float change_after = abs(after - centre);
    return change_before <= change_after ? centre - before : after - centre;
}

float colour_weight(float3 centre, float3 neighbour) {
    float3 delta = neighbour - centre;
    float inv_tol = 1.0 / color_tolerance;
    return exp(-dot(delta, delta) * (inv_tol * inv_tol));
}

float neighbour_weight(float centre, float neighbour, float slope, float offset, float box) {
    bool centre_sky = centre <= 0.0;
    bool neighbour_sky = neighbour <= 0.0;
    if (centre_sky || neighbour_sky) {
        return (centre_sky && neighbour_sky) ? box : 0.0;
    }
    float error = (neighbour - (centre + slope * offset)) / (centre * depth_tolerance);
    return box * exp(-error * error);
}

float4 ps_steady_across(float4 position : SV_Position) : SV_Target {
    int2 pixel = int2(position.xy);
    int2 limit = int2(scene_size) - 1;
    float centre = relative_distance(depth_at(pixel));
    float slope = surface_slope(centre,
        relative_distance(depth_at(clamp(pixel + int2(-1, 0), int2(0, 0), limit))),
        relative_distance(depth_at(clamp(pixel + int2(1, 0), int2(0, 0), limit))));
    float3 centre_before = before_tex.Load(int3(pixel, 0)).rgb;
    float3 sum = float3(0.0, 0.0, 0.0);
    float total = 0.0;
    for (int offset = -reach; offset <= reach; ++offset) {
        int2 sample_pixel = clamp(pixel + int2(offset, 0), int2(0, 0), limit);
        float neighbour = relative_distance(depth_at(sample_pixel));
        float box = abs(offset) == reach ? 0.5 : 1.0;
        float3 sample_before = before_tex.Load(int3(sample_pixel, 0)).rgb;
        float3 sample_after = scene_tex.Load(int3(sample_pixel, 0)).rgb;
        float weight = neighbour_weight(centre, neighbour, slope, float(offset), box)
            * colour_weight(centre_before, sample_before);
        sum += ((sample_after - sample_before) / (sample_before + demodulation_floor)) * weight;
        total += weight;
    }
    // Alpha carries the view distance for the down pass.
    return float4(sum / max(total, 1e-6), min(centre, sky_distance));
}

float4 ps_steady_down(float4 position : SV_Position) : SV_Target {
    int2 pixel = int2(position.xy);
    int2 limit = int2(scene_size) - 1;
    float centre = spatial_tex.Load(int3(pixel, 0)).a;
    float slope = surface_slope(centre,
        spatial_tex.Load(int3(clamp(pixel + int2(0, -1), int2(0, 0), limit), 0)).a,
        spatial_tex.Load(int3(clamp(pixel + int2(0, 1), int2(0, 0), limit), 0)).a);
    float3 centre_before = before_tex.Load(int3(pixel, 0)).rgb;
    float3 sum = float3(0.0, 0.0, 0.0);
    float total = 0.0;
    for (int offset = -reach; offset <= reach; ++offset) {
        int2 sample_pixel = clamp(pixel + int2(0, offset), int2(0, 0), limit);
        float4 sp = spatial_tex.Load(int3(sample_pixel, 0));
        float box = abs(offset) == reach ? 0.5 : 1.0;
        float weight = neighbour_weight(centre, sp.a, slope, float(offset), box)
            * colour_weight(centre_before, before_tex.Load(int3(sample_pixel, 0)).rgb);
        // The across result is the contribution already averaged along x; the
        // two passes are separable only if down averages that, not the raw one.
        sum += sp.rgb * weight;
        total += weight;
    }
    return float4(sum / max(total, 1e-6), 0.0);
}

float4 ps_steady_over_time(float4 position : SV_Position) : SV_Target {
    int2 pixel = int2(position.xy);
    float4 spatial = spatial_tex.Load(int3(pixel, 0));
    float depth = depth_at(pixel);
    float view_distance = depth > 0.0
        ? min(current_near / depth, sky_distance * 0.99)
        : sky_distance;
    float3 result = spatial.rgb;

    if (temporal != 0) {
        float2 uv = (float2(pixel) + 0.5) / scene_size;
        float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
        // The published view basis is right/up/back: a point in front of the
        // camera has negative view-space z, so the ray points down -z.
        float3 ray = float3(ndc / current_projection, -1.0);
        float3x3 current_rotation = float3x3(current_view[0].xyz, current_view[1].xyz, current_view[2].xyz);
        float3x3 previous_rotation = float3x3(previous_view[0].xyz, previous_view[1].xyz, previous_view[2].xyz);
        float3 current_translation = float3(current_view[0].w, current_view[1].w, current_view[2].w);
        float3 previous_translation = float3(previous_view[0].w, previous_view[1].w, previous_view[2].w);
        bool sky = depth <= 0.0;
        float3 previous_space;

        if (sky) {
            // A direction has no position: rotate the ray, never translate it.
            previous_space = mul(previous_rotation, mul(transpose(current_rotation), ray));
        } else {
            float3 view = ray * view_distance;
            float3 world = mul(transpose(current_rotation), view - current_translation);
            previous_space = mul(previous_rotation, world) + previous_translation;
        }

        float2 previous_ndc = previous_space.xy * previous_projection / max(-previous_space.z, 1e-4);
        float2 previous_uv = float2(previous_ndc.x * 0.5 + 0.5, 0.5 - previous_ndc.y * 0.5);

        if (-previous_space.z > 1e-4 && all(previous_uv >= 0.0) && all(previous_uv <= 1.0)) {
            float4 history = history_tex.SampleLevel(linear_clamp, previous_uv, 0.0);
            bool matches = sky
                ? history.a >= sky_distance * 0.99
                : abs(history.a - view_distance) <= view_distance * 0.05;
            if (matches) {
                // Neighbourhood clamp: reject big changes rather than ghost them.
                float3 low = spatial.rgb;
                float3 high = spatial.rgb;
                for (int y = -1; y <= 1; ++y) {
                    for (int x = -1; x <= 1; ++x) {
                        int2 neighbour_pixel = clamp(pixel + int2(x, y), int2(0, 0), int2(scene_size) - 1);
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

    return float4(result, view_distance);
}

float4 ps_steady_apply(float4 position : SV_Position) : SV_Target {
    int2 pixel = int2(position.xy);
    float4 before = before_tex.Load(int3(pixel, 0));
    float4 smoothed = spatial_tex.Load(int3(pixel, 0));
    float3 added = smoothed.rgb * (before.rgb + demodulation_floor);
    return float4(before.rgb + added, before.a);
}

float4 vs_fullscreen(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
)hlsl";

// The scene formats the apply pipeline is built for. The apply shader is
// format independent; the scene's render-target and shader views are the
// per-format part, and these are the formats the views are known to support.
// Typeless resources (the overlay's post-FX ping-pong targets) use their typed
// view format for the views and the before copy.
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

// The SRV format a depth texture is readable through. The same mapping
// MSEffectRuntime uses for its depth view: a typeless depth resource cannot be
// read directly, and D24/D32S8 need their packed view format.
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

// Stands in for a camera the caller did not supply. The temporal flag keeps it
// out of the reprojection, so its only job is to keep the maths finite.
MSSteadyCamera identity_camera() {
   MSSteadyCamera camera;
   camera.world_to_view[0] = 1.0f;
   camera.world_to_view[5] = 1.0f;
   camera.world_to_view[10] = 1.0f;
   camera.projection_x = 1.0f;
   camera.projection_y = 1.0f;
   return camera;
}

// One run's state: the scene copy, the history pair and the two spatial
// scratch textures. Everything is at the scene size; the textures are
// recreated when the size or the scene format changes.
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
   // The serial of the last begin() that used this run; trim() drops the runs
   // an older frame left behind.
   uint64_t last_used = 0;

   ID3D11Texture2D *scene = nullptr;
   ComPtr<ID3D11ShaderResourceView> scene_view;
   ComPtr<ID3D11RenderTargetView> scene_target;

   // The depth view is cached on the texture and its description: a game's
   // depth surface keeps its pointer and format across frames.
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

// The pipeline state the passes touch, captured and put back so the steady
// passes are invisible to whatever was drawing before them.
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
   ComPtr<ID3D11InputLayout> input_layout;
   D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
   ComPtr<ID3D11Buffer> constants;
   ComPtr<ID3D11ShaderResourceView> views[5];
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
      context->IAGetInputLayout(input_layout.ReleaseAndGetAddressOf());
      context->IAGetPrimitiveTopology(&topology);

      ID3D11Buffer *buffer = nullptr;
      context->PSGetConstantBuffers(0, 1, &buffer);
      constants.Attach(buffer);

      ID3D11ShaderResourceView *raw_views[5] = {};
      context->PSGetShaderResources(0, 5, raw_views);
      for (int index = 0; index < 5; ++index) {
         views[index].Attach(raw_views[index]);
      }

      ID3D11SamplerState *raw_samplers[2] = {};
      context->PSGetSamplers(0, 2, raw_samplers);
      for (int index = 0; index < 2; ++index) {
         samplers[index].Attach(raw_samplers[index]);
      }
   }

   void restore(ID3D11DeviceContext *context) {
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

      ID3D11Buffer *buffer = constants.Get();
      context->PSSetConstantBuffers(0, 1, &buffer);

      ID3D11ShaderResourceView *raw_views[5] = {};
      for (int index = 0; index < 5; ++index) {
         raw_views[index] = views[index].Get();
      }
      context->PSSetShaderResources(0, 5, raw_views);

      ID3D11SamplerState *raw_samplers[2] = {};
      for (int index = 0; index < 2; ++index) {
         raw_samplers[index] = samplers[index].Get();
      }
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
   ComPtr<ID3D11PixelShader> across_shader;
   ComPtr<ID3D11PixelShader> down_shader;
   ComPtr<ID3D11PixelShader> over_time_shader;
   ComPtr<ID3D11PixelShader> apply_shader;
   ComPtr<ID3D11Buffer> constants;
   ComPtr<ID3D11SamplerState> point_sampler;
   ComPtr<ID3D11SamplerState> linear_sampler;
   // Apply writes RGB only, so scene alpha keeps exactly what the effects left.
   ComPtr<ID3D11BlendState> apply_blend;
   // Bound when the caller has no depth: one texel of zero, which reads as sky.
   ComPtr<ID3D11Texture2D> dummy_depth;
   ComPtr<ID3D11ShaderResourceView> dummy_depth_view;
   // Spatial scratch pair is shared across all runs (only one run finishes at a
   // time), saving 33 MB of R16G16B16A16_FLOAT VRAM per additional steady run.
   uint32_t scratch_width = 0;
   uint32_t scratch_height = 0;
   ComPtr<ID3D11Texture2D> scratch[2];
   ComPtr<ID3D11ShaderResourceView> scratch_view[2];
   ComPtr<ID3D11RenderTargetView> scratch_target[2];
   std::vector<Run> runs;
   uint64_t use_serial = 0;

   bool fail(const std::string &message);
   bool compile(ComPtr<ID3DBlob> &bytecode, const char *entry, const char *profile);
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
   void draw_pass(ID3D11RenderTargetView *target, ID3D11PixelShader *shader,
                  ID3D11BlendState *blend, ID3D11ShaderResourceView *const views[5]);
};

bool MSSteady::Impl::fail(const std::string &message) {
   problem = message;
   return false;
}

bool MSSteady::Impl::compile(ComPtr<ID3DBlob> &bytecode, const char *entry, const char *profile) {
   ComPtr<ID3DBlob> errors;
   const UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
   HRESULT result = D3DCompile(kSteadySource, sizeof(kSteadySource) - 1, "MSSteady.hlsl", nullptr,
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

   auto make_pixel = [this](const char *entry, ComPtr<ID3D11PixelShader> &shader) {
      ComPtr<ID3DBlob> bytecode;

      if (!compile(bytecode, entry, "ps_5_0")) {
         return false;
      }

      if (FAILED(device->CreatePixelShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(),
                                          nullptr, shader.ReleaseAndGetAddressOf()))) {
         return fail(std::string("could not create the pixel shader ") + entry);
      }

      return true;
   };

   if (!make_pixel("ps_steady_across", across_shader)
       || !make_pixel("ps_steady_down", down_shader)
       || !make_pixel("ps_steady_over_time", over_time_shader)
       || !make_pixel("ps_steady_apply", apply_shader)) {
      return false;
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

   D3D11_BLEND_DESC blend = {};
   blend.RenderTarget[0].BlendEnable = FALSE;
   blend.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
   blend.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
   blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
   blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
   blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
   blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
   blend.RenderTarget[0].RenderTargetWriteMask =
      D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;

   if (FAILED(device->CreateBlendState(&blend, apply_blend.ReleaseAndGetAddressOf()))) {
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
      scratch_target[index].Reset();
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
   desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

   for (uint32_t index = 0; index < 2; ++index) {
      if (FAILED(device->CreateTexture2D(&desc, nullptr, scratch[index].ReleaseAndGetAddressOf()))
          || FAILED(device->CreateShaderResourceView(scratch[index].Get(), nullptr,
                                                     scratch_view[index].ReleaseAndGetAddressOf()))
          || FAILED(device->CreateRenderTargetView(scratch[index].Get(), nullptr,
                                                   scratch_target[index].ReleaseAndGetAddressOf()))) {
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
   across_shader.Reset();
   down_shader.Reset();
   over_time_shader.Reset();
   apply_shader.Reset();
   constants.Reset();
   point_sampler.Reset();
   linear_sampler.Reset();
   apply_blend.Reset();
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
   // begin() stamps each run with an increasing serial, and the runs of this
   // frame are the run_count most recent ones. Anything older is history of a
   // previous preset, size or stage. Assigning a fresh Run releases its
   // textures and views; the entry itself stays for reuse.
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

   // A resize or a format change invalidates everything the run holds.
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

   // The scene views outlive the frame - they are what keeps the back buffer
   // alive - so they are cached on the texture instead of rebuilt every begin.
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

   // CopyResource cannot read a texture that is still bound as a render target.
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

      // The view is cached on the texture and its description; a game's depth
      // surface keeps both across frames.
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
         // Documented fallback: unusable depth reads as sky.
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

   SavedState saved;
   saved.save(context);

   D3D11_VIEWPORT viewport = {};
   viewport.Width = static_cast<float>(run.width);
   viewport.Height = static_cast<float>(run.height);
   viewport.MaxDepth = 1.0f;

   const uint32_t next = 1u - run.newest;

   // Set invariant pipeline state once across all four steady passes.
   context->RSSetViewports(1, &viewport);
   context->RSSetState(nullptr);
   context->IASetInputLayout(nullptr);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context->VSSetShader(vertex_shader.Get(), nullptr, 0);
   ID3D11SamplerState *samplers[2] = {point_sampler.Get(), linear_sampler.Get()};
   context->PSSetSamplers(0, 2, samplers);
   ID3D11Buffer *buffers[1] = {constants.Get()};
   context->PSSetConstantBuffers(0, 1, buffers);

   ID3D11ShaderResourceView *across_views[5] = {
      run.before_view.Get(), depth_resource, nullptr, nullptr, run.scene_view.Get()};
   draw_pass(scratch_target[0].Get(), across_shader.Get(), nullptr, across_views);

   ID3D11ShaderResourceView *down_views[5] = {
      run.before_view.Get(), depth_resource, scratch_view[0].Get(), nullptr,
      run.scene_view.Get()};
   draw_pass(scratch_target[1].Get(), down_shader.Get(), nullptr, down_views);

   ID3D11ShaderResourceView *time_views[5] = {
      nullptr, depth_resource, scratch_view[1].Get(), run.history_view[run.newest].Get(),
      nullptr};
   draw_pass(run.history_target[next].Get(), over_time_shader.Get(), nullptr, time_views);

   ID3D11ShaderResourceView *apply_views[5] = {
      run.before_view.Get(), depth_resource, run.history_view[next].Get(), nullptr, nullptr};
   draw_pass(run.scene_target.Get(), apply_shader.Get(), apply_blend.Get(), apply_views);

   saved.restore(context);

   run.newest = next;
   run.has_history = true;
   run.previous_camera = camera != nullptr ? *camera : MSSteadyCamera{};

   problem.clear();
   return true;
}

void MSSteady::Impl::draw_pass(ID3D11RenderTargetView *target, ID3D11PixelShader *shader,
                               ID3D11BlendState *blend, ID3D11ShaderResourceView *const views[5]) {
   // Unbind SRVs before switching RTV so a prior pass's SRV never hazards the next RTV.
   ID3D11ShaderResourceView *null_views[5] = {};
   context->PSSetShaderResources(0, 5, null_views);
   context->OMSetRenderTargets(1, &target, nullptr);
   context->OMSetBlendState(blend, nullptr, 0xFFFFFFFFu);
   context->PSSetShader(shader, nullptr, 0);
   context->PSSetShaderResources(0, 5, views);
   context->Draw(3, 0);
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

bool MSSteady::ready() const {
   return impl_->kernels_ready;
}

const std::string &MSSteady::problem() const {
   return impl_->problem;
}

bool MSSteady::last_temporal() const {
   return impl_->last_temporal;
}

void MSSteady::reset() {
   for (Run &run : impl_->runs) {
      run.has_history = false;
      run.previous_camera = MSSteadyCamera{};
   }

   impl_->problem.clear();
}

void MSSteady::release_scene_references() {
   impl_->release_scene_references();
}

void MSSteady::trim(uint32_t run_count) {
   impl_->trim(run_count);
}

bool MSSteady::begin(uint32_t group, uint64_t group_key, ID3D11Texture2D *scene, uint32_t width,
                     uint32_t height, DXGI_FORMAT format, uint32_t pattern_pixels) {
   return impl_->begin(group, group_key, scene, width, height, format, pattern_pixels);
}

bool MSSteady::finish(uint32_t group, ID3D11Texture2D *scene, ID3D11Texture2D *depth,
                      const MSSteadyCamera *camera) {
   return impl_->finish(group, scene, depth, camera);
}

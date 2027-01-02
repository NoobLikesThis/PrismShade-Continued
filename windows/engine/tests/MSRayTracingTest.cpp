// Offscreen control for the MOTION, RAYTRACE, and RAYTRACE_GI engine semantics:
// verifies the host camera motion texture and DXR reflection/GI layers reach
// installed community FX shaders cleanly, and that SSR_WORLD_UP tracks the camera.

#include "MSEffectRuntime.h"

#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint32_t kWidth = 64;
constexpr uint32_t kHeight = 64;
int failures = 0;

void check(bool condition, const char *what)
{
   std::printf("%s %s\n", condition ? "ok  " : "FAIL", what);
   if (!condition) ++failures;
}

bool write_text(const char *path, const char *text)
{
   std::ofstream file(path, std::ios::trunc);
   if (!file) return false;
   file << text;
   return static_cast<bool>(file);
}

bool read_center(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *texture, float rgba[4])
{
   D3D11_TEXTURE2D_DESC desc{};
   texture->GetDesc(&desc);
   D3D11_TEXTURE2D_DESC staging = desc;
   staging.Usage = D3D11_USAGE_STAGING;
   staging.BindFlags = 0;
   staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   staging.MiscFlags = 0;
   ComPtr<ID3D11Texture2D> copy;
   if (FAILED(device->CreateTexture2D(&staging, nullptr, copy.GetAddressOf()))) return false;
   context->CopyResource(copy.Get(), texture);
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
   const BYTE *row = static_cast<const BYTE *>(mapped.pData)
      + static_cast<std::size_t>(desc.Height / 2) * mapped.RowPitch;
   const BYTE *pixel = row + static_cast<std::size_t>(desc.Width / 2) * 4;
   for (int i = 0; i < 4; ++i) rgba[i] = static_cast<float>(pixel[i]) / 255.0f;
   context->Unmap(copy.Get(), 0);
   return true;
}

const char *kMotionProbe =
   "texture2D BackBufferTex : COLOR;\n"
   "texture2D MotionTex : MOTION;\n"
   "sampler2D BackBufferSampler { Texture = BackBufferTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };\n"
   "sampler2D MotionSampler { Texture = MotionTex; MinFilter = POINT; MagFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };\n"
   "void VS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)\n"
   "{\n"
   "   uv = float2((id << 1) & 2, id & 2);\n"
   "   position = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
   "}\n"
   "float4 PS(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target\n"
   "{\n"
   "   float2 mv = tex2D(MotionSampler, uv).xy;\n"
   "   return float4(mv.x * 0.5 + 0.5, mv.y * 0.5 + 0.5, 0.25, 1.0);\n"
   "}\n"
   "technique MotionProbe { pass P { VertexShader = VS; PixelShader = PS; } }\n";

const char *kRaytraceProbe =
   "uniform float SSR_RAYTRACED < source = \"raytrace\"; >;\n"
   "uniform float2 SSR_RAY_SIZE < source = \"raytracesize\"; >;\n"
   "uniform float3 SSR_WORLD_UP = float3(0.0, 1.0, 0.0);\n"
   "texture2D SSR_RayTex : RAYTRACE;\n"
   "sampler2D sSSR_RayTex { Texture = SSR_RayTex; MinFilter = LINEAR; MagFilter = LINEAR; AddressU = CLAMP; AddressV = CLAMP; };\n"
   "void VS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)\n"
   "{\n"
   "   uv = float2((id << 1) & 2, id & 2);\n"
   "   position = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
   "}\n"
   "float4 PS(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target\n"
   "{\n"
   "   float4 rt = tex2D(sSSR_RayTex, uv);\n"
   "   return float4(rt.r, SSR_RAYTRACED, saturate(SSR_WORLD_UP.y), 1.0);\n"
   "}\n"
   "technique RaytraceProbe { pass P { VertexShader = VS; PixelShader = PS; } }\n";

const char *kRaytraceGiProbe =
   "uniform float DAZED_RAYTRACED_GI < source = \"raytrace_gi\"; >;\n"
   "texture2D DAZED_RayGiTex : RAYTRACE_GI;\n"
   "sampler2D sDAZED_RayGiTex { Texture = DAZED_RayGiTex; MinFilter = LINEAR; MagFilter = LINEAR; AddressU = CLAMP; AddressV = CLAMP; };\n"
   "void VS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0)\n"
   "{\n"
   "   uv = float2((id << 1) & 2, id & 2);\n"
   "   position = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
   "}\n"
   "float4 PS(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target\n"
   "{\n"
   "   float4 gi = tex2D(sDAZED_RayGiTex, uv);\n"
   "   return float4(gi.r, DAZED_RAYTRACED_GI, gi.a, 1.0);\n"
   "}\n"
   "technique RaytraceGiProbe { pass P { VertexShader = VS; PixelShader = PS; } }\n";

}  // namespace

int main(int argc, char **argv)
{
   if (argc < 2) {
      std::printf("usage: dazedfx-raytracing-test <shipped shaders directory>\n");
      return 2;
   }

   const char *shipped = argv[1];
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
   D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
   HRESULT created = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
      0, levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
      device.GetAddressOf(), &level, context.GetAddressOf());
   if (FAILED(created)) {
      created = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
         0, levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
         device.GetAddressOf(), &level, context.GetAddressOf());
   }
   if (FAILED(created)) {
      std::printf("FAIL no Direct3D 11 device HRESULT=0x%08lx\n",
         static_cast<unsigned long>(created));
      return 1;
   }

   D3D11_TEXTURE2D_DESC colour_desc{};
   colour_desc.Width = kWidth;
   colour_desc.Height = kHeight;
   colour_desc.MipLevels = 1;
   colour_desc.ArraySize = 1;
   colour_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   colour_desc.SampleDesc.Count = 1;
   colour_desc.Usage = D3D11_USAGE_DEFAULT;
   colour_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
   ComPtr<ID3D11Texture2D> colour;
   check(SUCCEEDED(device->CreateTexture2D(&colour_desc, nullptr, colour.GetAddressOf())),
      "colour texture created");
   ComPtr<ID3D11RenderTargetView> colour_rtv;
   device->CreateRenderTargetView(colour.Get(), nullptr, colour_rtv.GetAddressOf());
   const float clear_colour[4] = {0.2f, 0.4f, 0.6f, 1.0f};
   context->ClearRenderTargetView(colour_rtv.Get(), clear_colour);

   D3D11_TEXTURE2D_DESC depth_desc = colour_desc;
   depth_desc.Format = DXGI_FORMAT_R32_TYPELESS;
   depth_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
   ComPtr<ID3D11Texture2D> depth;
   check(SUCCEEDED(device->CreateTexture2D(&depth_desc, nullptr, depth.GetAddressOf())),
      "depth texture created");
   D3D11_DEPTH_STENCIL_VIEW_DESC dsv_desc{};
   dsv_desc.Format = DXGI_FORMAT_D32_FLOAT;
   dsv_desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
   ComPtr<ID3D11DepthStencilView> dsv;
   device->CreateDepthStencilView(depth.Get(), &dsv_desc, dsv.GetAddressOf());
   context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 0.5f, 0);

   D3D11_TEXTURE2D_DESC motion_desc = colour_desc;
   motion_desc.Format = DXGI_FORMAT_R16G16_FLOAT;
   ComPtr<ID3D11Texture2D> motion;
   check(SUCCEEDED(device->CreateTexture2D(&motion_desc, nullptr, motion.GetAddressOf())),
      "motion texture created");
   ComPtr<ID3D11RenderTargetView> motion_rtv;
   device->CreateRenderTargetView(motion.Get(), nullptr, motion_rtv.GetAddressOf());
   const float clear_motion[4] = {0.25f, 0.5f, 0.0f, 0.0f};
   context->ClearRenderTargetView(motion_rtv.Get(), clear_motion);

   check(write_text("motion_probe.fx", kMotionProbe), "motion probe written");
   check(write_text("motion_probe.ini",
      "Techniques=MotionProbe@motion_probe.fx\n"
      "TechniqueSorting=MotionProbe@motion_probe.fx\n"
      "[motion_probe.fx]\n"), "motion probe preset written");
   check(write_text("raytrace_probe.fx", kRaytraceProbe), "raytrace probe written");
   check(write_text("raytrace_probe.ini",
      "Techniques=RaytraceProbe@raytrace_probe.fx\n"
      "TechniqueSorting=RaytraceProbe@raytrace_probe.fx\n"
      "[raytrace_probe.fx]\n"
      "SSR_WORLD_UP=0.0,0.0,0.0\n"), "raytrace probe preset written");
   check(write_text("raytrace_gi_probe.fx", kRaytraceGiProbe), "raytrace GI probe written");
   check(write_text("raytrace_gi_probe.ini",
      "Techniques=RaytraceGiProbe@raytrace_gi_probe.fx\n"
      "TechniqueSorting=RaytraceGiProbe@raytrace_gi_probe.fx\n"
      "[raytrace_gi_probe.fx]\n"), "raytrace GI probe preset written");
   check(write_text("raytrace_both.ini",
      "Techniques=RaytraceProbe@raytrace_probe.fx,RaytraceGiProbe@raytrace_gi_probe.fx\n"
      "TechniqueSorting=RaytraceProbe@raytrace_probe.fx,RaytraceGiProbe@raytrace_gi_probe.fx\n"),
      "combined raytrace preset written");

   MSEffectRuntime runtime;
   std::string errors;
   check(runtime.initialize(device.Get(), context.Get(), &errors), "engine initialized");
   MSEffectRuntimeSettings settings;
   settings.effect_search_paths.push_back(shipped);
   settings.effect_search_paths.push_back(".");
   settings.texture_search_paths.push_back(shipped);
   runtime.set_settings(settings);
   check(runtime.load_effects(kWidth, kHeight, &errors), "shipped effects compiled");
   if (!errors.empty()) std::printf("--- engine messages ---\n%s", errors.c_str());
   check(errors.empty(), "no effect errors");

   check(runtime.load_preset("motion_probe.ini", &errors), "motion probe preset loaded");
   check(runtime.uses_motion(), "uses_motion reports the enabled MOTION technique");
   check(runtime.uses_raytrace_mask() == 0u, "uses_raytrace_mask is 0 when no RAYTRACE consumer is active");
   runtime.render(colour.Get(), depth.Get(), 0.016, 0.016, 1, motion.Get());
   float pixel[4] = {};
   check(read_center(device.Get(), context.Get(), colour.Get(), pixel), "motion probe read back");
   check(std::fabs(pixel[0] - 0.625f) < 0.03f && std::fabs(pixel[1] - 0.75f) < 0.03f,
      "MOTION semantic carries UV-space vectors to the shader");

   // RAYTRACE semantic + source="raytrace" + live SSR_WORLD_UP probe:
   // verifies a patched SSR shader receives the DXR reflection texture,
   // SSR_RAYTRACED toggles cleanly, and SSR_WORLD_UP ignores stale preset zeros.
   ComPtr<ID3D11Texture2D> raytraceTex;
   check(SUCCEEDED(device->CreateTexture2D(&colour_desc, nullptr, raytraceTex.GetAddressOf())),
      "raytrace layer texture created");
   ComPtr<ID3D11RenderTargetView> raytraceRtv;
   device->CreateRenderTargetView(raytraceTex.Get(), nullptr, raytraceRtv.GetAddressOf());
   const float clear_rt[4] = {0.80f, 0.20f, 0.40f, 0.90f};
   context->ClearRenderTargetView(raytraceRtv.Get(), clear_rt);

   check(runtime.load_preset("raytrace_probe.ini", &errors), "raytrace probe preset loaded");
   check(runtime.uses_raytrace() && runtime.uses_raytrace_mask() == 1u,
      "uses_raytrace_mask detects RAYTRACE (bit 0) consumer");
   MSEffectCamera cam{};
   cam.valid = true;
   cam.world_to_view[0] = 1.0f;
   cam.world_to_view[5] = 0.8660254f;
   cam.world_to_view[6] = -0.5f;
   cam.world_to_view[9] = 0.5f;
   cam.world_to_view[10] = 0.8660254f;
   cam.projection_x = 1.0f;
   cam.projection_y = 1.0f;
   cam.near_plane = 0.1f;
   cam.vertical_fov_radians = 1.22173f;
   cam.aspect = 1.0f;
   runtime.set_frame_camera(cam);
   runtime.set_raytrace_texture(raytraceTex.Get());
   runtime.render(colour.Get(), depth.Get(), 0.096, 0.016, 6, motion.Get());
   check(read_center(device.Get(), context.Get(), colour.Get(), pixel), "raytrace probe read back (active)");
   check(std::fabs(pixel[0] - 0.80f) < 0.03f && pixel[1] > 0.95f && std::fabs(pixel[2] - 0.866f) < 0.03f,
      "RAYTRACE texture, SSR_RAYTRACED=1, and camera SSR_WORLD_UP reach shader");

   runtime.set_raytrace_texture(nullptr);
   runtime.render(colour.Get(), depth.Get(), 0.112, 0.016, 7, motion.Get());
   check(read_center(device.Get(), context.Get(), colour.Get(), pixel), "raytrace probe read back (off)");
   check(pixel[0] < 0.02f && pixel[1] < 0.02f && std::fabs(pixel[2] - 0.866f) < 0.03f,
      "RAYTRACE falls back cleanly to zero alpha and SSR_RAYTRACED=0 when off");

   // RAYTRACE_GI semantic + source="raytrace_gi" probe:
   ComPtr<ID3D11Texture2D> raytraceGiTex;
   check(SUCCEEDED(device->CreateTexture2D(&colour_desc, nullptr, raytraceGiTex.GetAddressOf())),
      "raytrace GI layer texture created");
   ComPtr<ID3D11RenderTargetView> raytraceGiRtv;
   device->CreateRenderTargetView(raytraceGiTex.Get(), nullptr, raytraceGiRtv.GetAddressOf());
   const float clear_gi[4] = {0.65f, 0.30f, 0.15f, 0.50f};
   context->ClearRenderTargetView(raytraceGiRtv.Get(), clear_gi);

   check(runtime.load_preset("raytrace_gi_probe.ini", &errors), "raytrace GI probe preset loaded");
   check(runtime.uses_raytrace() && runtime.uses_raytrace_mask() == 2u,
      "uses_raytrace_mask detects RAYTRACE_GI (bit 1) consumer");
   runtime.set_raytrace_gi_texture(raytraceGiTex.Get());
   runtime.render(colour.Get(), depth.Get(), 0.128, 0.016, 8, motion.Get());
   check(read_center(device.Get(), context.Get(), colour.Get(), pixel), "raytrace GI probe read back (active)");
   check(std::fabs(pixel[0] - 0.65f) < 0.03f && pixel[1] > 0.95f && std::fabs(pixel[2] - 0.50f) < 0.03f,
      "RAYTRACE_GI texture and DAZED_RAYTRACED_GI=1 reach shader");

   runtime.set_raytrace_gi_texture(nullptr);
   runtime.render(colour.Get(), depth.Get(), 0.144, 0.016, 9, motion.Get());
   check(read_center(device.Get(), context.Get(), colour.Get(), pixel), "raytrace GI probe read back (off)");
   check(pixel[0] < 0.02f && pixel[1] < 0.02f && pixel[2] > 0.95f,
      "RAYTRACE_GI falls back cleanly to (0,0,0,1) and DAZED_RAYTRACED_GI=0 when off");

   check(runtime.load_preset("raytrace_both.ini", &errors), "combined raytrace preset loaded");
   check(runtime.uses_raytrace_mask() == 3u, "uses_raytrace_mask returns 3 when both RAYTRACE and RAYTRACE_GI are active");

   if (failures != 0) {
      std::printf("%d failure(s)\n", failures);
      return 1;
   }
   std::printf("ray tracing: ok\n");
   return 0;
}

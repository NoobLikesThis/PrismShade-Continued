// Offscreen positive control for the Direct3D 11 render half. It builds a
// small device, clears a colour and a depth texture, and checks what the test
// effects write back:
//   runtime.fx       presented colour -> back buffer copy -> render target -> present
//   chain_test.fx    a second technique reads the first technique's back buffer output
//   sampler_test.fx  a sampler state bound at s1 while its texture binds at t0
//   texture_test.fx  a PPM from the texture search path
//   depth_test.fx    the supplied depth buffer as the DEPTH semantic

#include "MSEffectRuntime.h"

#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint32_t kWidth = 128;
constexpr uint32_t kHeight = 128;

int failures = 0;

void check(bool condition, const char *what) {
   if (condition) {
      std::printf("ok   %s\n", what);
   } else {
      std::printf("FAIL %s\n", what);
      failures++;
   }
}

bool close_to(float actual, float expected, float tolerance = 2.5f / 255.0f) {
   return std::fabs(actual - expected) <= tolerance;
}

bool find_uniform(const MSEffectRuntime &runtime, const std::string &effect_file, const std::string &name,
                  uint64_t &handle) {
   for (std::size_t index = 0; index < runtime.uniform_count(); index++) {
      MSEffectUniformView view;

      if (runtime.uniform_at(index, &view) && view.effect_file == effect_file && view.name == name) {
         handle = view.handle;
         return true;
      }
   }

   return false;
}

bool write_preset(const char *path, const char *technique, const char *effect, const char *extra_keys = "") {
   std::ofstream preset(path, std::ios::trunc);

   if (!preset) {
      return false;
   }

   if (extra_keys[0] != '\0') {
      preset << extra_keys;
   }

   preset << "Techniques=" << technique << '@' << effect << '\n';
   preset << "TechniqueSorting=" << technique << '@' << effect << '\n';
   preset << '[' << effect << "]\n";

   return static_cast<bool>(preset);
}

bool create_device(ComPtr<ID3D11Device> &device, ComPtr<ID3D11DeviceContext> &context) {
   D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
   D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;

   HRESULT result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels,
                                      static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                      device.ReleaseAndGetAddressOf(), &level,
                                      context.ReleaseAndGetAddressOf());

   if (FAILED(result)) {
      result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels,
                                 static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                 device.ReleaseAndGetAddressOf(), &level,
                                 context.ReleaseAndGetAddressOf());
   }

   return SUCCEEDED(result);
}

bool read_center(ID3D11Device *device, ID3D11DeviceContext *context, ID3D11Texture2D *texture,
                 float rgba[4]) {
   D3D11_TEXTURE2D_DESC desc = {};
   texture->GetDesc(&desc);

   desc.BindFlags = 0;
   desc.Usage = D3D11_USAGE_STAGING;
   desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   desc.MiscFlags = 0;
   desc.SampleDesc.Count = 1;

   ComPtr<ID3D11Texture2D> staging;

   if (FAILED(device->CreateTexture2D(&desc, nullptr, staging.ReleaseAndGetAddressOf()))) {
      return false;
   }

   context->CopyResource(staging.Get(), texture);

   D3D11_MAPPED_SUBRESOURCE mapped = {};

   if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
      return false;
   }

   const uint8_t *row = static_cast<const uint8_t *>(mapped.pData)
      + static_cast<size_t>(desc.Height / 2) * mapped.RowPitch;
   const uint8_t *pixel = row + static_cast<size_t>(desc.Width / 2) * 4;

   for (int channel = 0; channel < 4; channel++) {
      rgba[channel] = pixel[channel] / 255.0f;
   }

   context->Unmap(staging.Get(), 0);

   return true;
}

}  // namespace

int main(int argc, char **argv) {
   if (argc < 2) {
      std::printf("usage: prismfx-runtime-test <effects directory>\n");
      return 1;
   }

   std::string effects_directory = argv[1];

   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;

   if (!create_device(device, context)) {
      std::printf("FAIL could not create a Direct3D 11 device\n");
      return 1;
   }

   D3D11_TEXTURE2D_DESC color_desc = {};
   color_desc.Width = kWidth;
   color_desc.Height = kHeight;
   color_desc.MipLevels = 1;
   color_desc.ArraySize = 1;
   color_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   color_desc.SampleDesc.Count = 1;
   color_desc.Usage = D3D11_USAGE_DEFAULT;
   color_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

   ComPtr<ID3D11Texture2D> color;

   if (FAILED(device->CreateTexture2D(&color_desc, nullptr, color.ReleaseAndGetAddressOf()))) {
      std::printf("FAIL could not create the colour texture\n");
      return 1;
   }

   D3D11_TEXTURE2D_DESC depth_desc = color_desc;
   depth_desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
   depth_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;

   ComPtr<ID3D11Texture2D> depth;

   if (FAILED(device->CreateTexture2D(&depth_desc, nullptr, depth.ReleaseAndGetAddressOf()))) {
      std::printf("FAIL could not create the depth texture\n");
      return 1;
   }

   ComPtr<ID3D11RenderTargetView> color_view;
   ComPtr<ID3D11DepthStencilView> depth_view;
   device->CreateRenderTargetView(color.Get(), nullptr, color_view.ReleaseAndGetAddressOf());
   device->CreateDepthStencilView(depth.Get(), nullptr, depth_view.ReleaseAndGetAddressOf());

   const float clear_color[4] = {0.4f, 0.6f, 0.8f, 1.0f};
   context->ClearRenderTargetView(color_view.Get(), clear_color);
   context->ClearDepthStencilView(depth_view.Get(), D3D11_CLEAR_DEPTH, 0.5f, 0);

   MSEffectRuntime runtime;
   std::string errors;

   check(runtime.initialize(device.Get(), context.Get(), &errors), "engine initialized");

   MSEffectRuntimeSettings settings;
   settings.effect_search_paths.push_back(effects_directory);
   settings.texture_search_paths.push_back(effects_directory);
   runtime.set_settings(settings);

   bool loaded = runtime.load_effects(kWidth, kHeight, &errors);
   check(loaded, "effects compiled and built");

   if (!errors.empty()) {
      std::printf("--- engine messages ---\n%s", errors.c_str());
   }

   check(!runtime.compiling(), "compile progress clears when effects are ready");
   {
      bool any_enabled = false;
      for (const MSEffectTechniqueInfo &technique : runtime.techniques()) {
         any_enabled = any_enabled || technique.enabled;
      }
      check(!any_enabled, "effects start off until a preset enables them");

      MSEffectTechniqueView first;
      check(runtime.technique_at(0, &first), "first technique exists");
      if (runtime.technique_at(0, &first)) {
         check(runtime.set_technique_enabled_handle(first.handle, true), "technique toggled on");
         MSEffectTechniqueView toggled;
         check(runtime.technique_at(0, &toggled) && toggled.enabled, "technique reports on after toggle");
         MSEffectTechniqueView by_handle;
         check(runtime.technique_by_handle(first.handle, &by_handle) && by_handle.name == first.name
               && by_handle.effect_file == first.effect_file && by_handle.enabled == toggled.enabled,
               "technique handle lookup matches index lookup");
         check(!runtime.technique_by_handle(0, &by_handle), "technique handle zero is refused");
         check(runtime.set_technique_enabled_handle(first.handle, false), "technique toggled off");
      }

      MSEffectUniformView uniform_by_index;
      if (runtime.uniform_count() > 0 && runtime.uniform_at(0, &uniform_by_index)) {
         MSEffectUniformView uniform_by_handle;
         check(runtime.uniform_by_handle(uniform_by_index.handle, &uniform_by_handle)
               && uniform_by_handle.name == uniform_by_index.name
               && uniform_by_handle.effect_file == uniform_by_index.effect_file
               && uniform_by_handle.rows == uniform_by_index.rows
               && uniform_by_handle.columns == uniform_by_index.columns,
               "uniform handle lookup matches index lookup");
         check(!runtime.uniform_by_handle(0, &uniform_by_handle), "uniform handle zero is refused");
      }
   }

   {
      std::ofstream preset("runtime-test.ini", std::ios::trunc);
      preset << "Techniques=RuntimeTest@runtime.fx\n";
      preset << "TechniqueSorting=RuntimeTest@runtime.fx\n";
      preset << "[runtime.fx]\n";
      preset << "Scale=0.5\n";
      preset << "Tint=1.0,0.5\n";
   }

   check(runtime.load_preset("runtime-test.ini", &errors), "runtime preset loaded");
   check(runtime.techniques_rendered_last_frame() == 0, "nothing drawn before the first frame");

   D3D11_VIEWPORT game_viewport = {};
   game_viewport.Width = 64.0f;
   game_viewport.Height = 64.0f;
   game_viewport.MinDepth = 0.0f;
   game_viewport.MaxDepth = 1.0f;
   context->RSSetViewports(1, &game_viewport);
   ID3D11RenderTargetView *game_target = color_view.Get();
   context->OMSetRenderTargets(1, &game_target, depth_view.Get());

   runtime.render(color.Get(), depth.Get(), 1.0, 1.0 / 60.0, 1);
   check(runtime.techniques_rendered_last_frame() == 1, "one technique rendered");

   UINT restored_viewports = 1;
   D3D11_VIEWPORT restored_viewport = {};
   context->RSGetViewports(&restored_viewports, &restored_viewport);
   check(restored_viewports == 1 && restored_viewport.Width == 64.0f, "game viewport restored");

   ID3D11RenderTargetView *restored_target = nullptr;
   context->OMGetRenderTargets(1, &restored_target, nullptr);
   check(restored_target == color_view.Get(), "game render target restored");

   if (restored_target != nullptr) {
      restored_target->Release();
   }

   float pixel[4] = {};
   check(read_center(device.Get(), context.Get(), color.Get(), pixel), "colour read back");
   std::printf("runtime.fx pixel: %.3f %.3f %.3f %.3f\n", pixel[0], pixel[1], pixel[2], pixel[3]);
   check(close_to(pixel[0], 0.2f) && close_to(pixel[1], 0.15f) && close_to(pixel[2], 0.4f),
         "preset scalar and vector uniforms scaled the presented colour");

   check(runtime.save_preset("runtime-test-saved.ini", &errors), "preset saved");
   check(runtime.load_preset("runtime-test-saved.ini", &errors), "saved preset loaded");

   {
      std::ofstream preset("texture-test.ini", std::ios::trunc);
      preset << "Techniques=TextureTest@texture_test.fx\n";
      preset << "TechniqueSorting=TextureTest@texture_test.fx\n";
      preset << "[texture_test.fx]\n";
   }

   check(runtime.load_preset("texture-test.ini", &errors), "texture preset loaded");
   runtime.render(color.Get(), depth.Get(), 2.0, 1.0 / 60.0, 2);
   check(read_center(device.Get(), context.Get(), color.Get(), pixel), "texture pixel read back");
   std::printf("texture_test.fx pixel: %.3f %.3f %.3f %.3f\n", pixel[0], pixel[1], pixel[2], pixel[3]);
   check(close_to(pixel[0], 1.0f) && close_to(pixel[1], 128.0f / 255.0f) && close_to(pixel[2], 64.0f / 255.0f),
         "texture source sampled from the search path");

   {
      std::ofstream preset("depth-test.ini", std::ios::trunc);
      preset << "Techniques=DepthTest@depth_test.fx\n";
      preset << "TechniqueSorting=DepthTest@depth_test.fx\n";
      preset << "[depth_test.fx]\n";
   }

   check(runtime.load_preset("depth-test.ini", &errors), "depth preset loaded");
   runtime.render(color.Get(), depth.Get(), 3.0, 1.0 / 60.0, 3);
   check(read_center(device.Get(), context.Get(), color.Get(), pixel), "depth pixel read back");
   std::printf("depth_test.fx pixel: %.3f %.3f %.3f %.3f\n", pixel[0], pixel[1], pixel[2], pixel[3]);
   check(close_to(pixel[0], 0.5f, 0.005f), "depth texture bound as the DEPTH semantic");

   runtime.set_effects_enabled(false);
   runtime.render(color.Get(), depth.Get(), 4.0, 1.0 / 60.0, 4);
   check(runtime.techniques_rendered_last_frame() == 0, "disabled engine draws nothing");
   runtime.set_effects_enabled(true);

   {
      std::ofstream preset("chain-test.ini", std::ios::trunc);
      preset << "Techniques=RuntimeTest@runtime.fx,ChainTest@chain_test.fx\n";
      preset << "TechniqueSorting=RuntimeTest@runtime.fx,ChainTest@chain_test.fx\n";
      preset << "[runtime.fx]\n";
      preset << "Scale=0.5\n";
      preset << "Tint=1.0,0.5\n";
   }

   context->ClearRenderTargetView(color_view.Get(), clear_color);
   check(runtime.load_preset("chain-test.ini", &errors), "chain preset loaded");
   runtime.render(color.Get(), depth.Get(), 5.0, 1.0 / 60.0, 5);
   check(runtime.techniques_rendered_last_frame() == 2, "two techniques chained");
   check(read_center(device.Get(), context.Get(), color.Get(), pixel), "chain pixel read back");
   std::printf("chain_test.fx pixel: %.3f %.3f %.3f %.3f\n", pixel[0], pixel[1], pixel[2], pixel[3]);
   check(close_to(pixel[0], 0.1f) && close_to(pixel[1], 0.075f) && close_to(pixel[2], 0.2f),
         "second technique read the first technique's back buffer write");

   {
      std::ofstream preset("sampler-test.ini", std::ios::trunc);
      preset << "Techniques=SamplerTest@sampler_test.fx\n";
      preset << "TechniqueSorting=SamplerTest@sampler_test.fx\n";
      preset << "[sampler_test.fx]\n";
   }

   context->ClearRenderTargetView(color_view.Get(), clear_color);
   check(runtime.load_preset("sampler-test.ini", &errors), "sampler preset loaded");
   runtime.render(color.Get(), depth.Get(), 6.0, 1.0 / 60.0, 6);
   check(read_center(device.Get(), context.Get(), color.Get(), pixel), "sampler pixel read back");
   std::printf("sampler_test.fx pixel: %.3f %.3f %.3f %.3f\n", pixel[0], pixel[1], pixel[2], pixel[3]);
   check(close_to(pixel[0], 1.0f) && close_to(pixel[1], 0.0f) && close_to(pixel[2], 0.0f),
         "sampler state bound at its own slot");

   {
      std::ofstream preset("frametime-test.ini", std::ios::trunc);
      preset << "Techniques=FrameTimeTest@frametime_test.fx\n";
      preset << "TechniqueSorting=FrameTimeTest@frametime_test.fx\n";
      preset << "[frametime_test.fx]\n";
   }

   context->ClearRenderTargetView(color_view.Get(), clear_color);
   check(runtime.load_preset("frametime-test.ini", &errors), "frametime preset loaded");
   runtime.render(color.Get(), depth.Get(), 7.0, 1.0 / 60.0, 7);
   check(read_center(device.Get(), context.Get(), color.Get(), pixel), "frametime pixel read back");
   std::printf("frametime_test.fx pixel: %.3f %.3f %.3f %.3f\n", pixel[0], pixel[1], pixel[2], pixel[3]);
   check(close_to(pixel[0], (1000.0f / 60.0f) / 32.0f), "frametime special is milliseconds");

   check(runtime.frames_rendered() == 7, "frame counter advanced");
   check(runtime.last_errors().empty(), "no engine errors were reported");

   // --- real distances, measured FOV and the depth encode ---
   check(!runtime.real_depth(), "real depth off by default");
   check(runtime.measured_fov(), "measured FOV on by default");

   {
      float near_plane = 0.0f;
      float far_plane = 0.0f;
      runtime.clip_planes(&near_plane, &far_plane);
      check(near_plane == 0.1f && far_plane == 3000.0f, "clip planes default to 0.1 / 3000");
      runtime.set_clip_planes(5.0f, 10.0f);
      runtime.clip_planes(&near_plane, &far_plane);
      check(near_plane == 5.0f && far_plane == 10.0f, "clip planes set when valid");
      runtime.set_clip_planes(10.0f, 5.0f);
      runtime.set_clip_planes(-1.0f, 10.0f);
      runtime.clip_planes(&near_plane, &far_plane);
      check(near_plane == 5.0f && far_plane == 10.0f, "invalid clip planes ignored");
      runtime.set_clip_planes(0.1f, 3000.0f);
   }

   // A 32-bit float depth target so a raw value of 0.0083 reads exactly.
   D3D11_TEXTURE2D_DESC real_depth_desc = color_desc;
   real_depth_desc.Format = DXGI_FORMAT_D32_FLOAT;
   real_depth_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
   ComPtr<ID3D11Texture2D> real_depth;
   ComPtr<ID3D11DepthStencilView> real_depth_view;
   const float raw_depth_value = 0.0083f;
   check(SUCCEEDED(device->CreateTexture2D(&real_depth_desc, nullptr, real_depth.ReleaseAndGetAddressOf()))
         && SUCCEEDED(device->CreateDepthStencilView(real_depth.Get(), nullptr,
                                                     real_depth_view.ReleaseAndGetAddressOf())),
         "real depth texture created");
   context->ClearDepthStencilView(real_depth_view.Get(), D3D11_CLEAR_DEPTH, raw_depth_value, 0);

   const float clip_near = 0.1f;
   const float clip_far = 3000.0f;
   const float expected_distance = clip_near * clip_far
      / (clip_near + raw_depth_value * (clip_far - clip_near));

   {
      check(write_preset("distance-test.ini", "DistanceTest", "distance_test.fx"), "distance preset written");
      check(runtime.load_preset("distance-test.ini", &errors), "distance preset loaded");
      context->ClearRenderTargetView(color_view.Get(), clear_color);
      runtime.render(color.Get(), depth.Get(), 8.0, 1.0 / 60.0, 8);
      check(read_center(device.Get(), context.Get(), color.Get(), pixel), "raw depth pixel read back");
      check(close_to(pixel[0], 0.5f, 0.005f), "default DEPTH semantic is the raw depth buffer");
      check(pixel[2] > 0.9f, "bufready_depth true for raw depth");
   }

   {
      check(write_preset("real-depth-test.ini", "DistanceTest", "distance_test.fx", "PrismShadeRealDepth=1\n"),
            "real distance preset written");
      check(runtime.load_preset("real-depth-test.ini", &errors), "real distance preset loaded");
      check(runtime.real_depth(), "PrismShadeRealDepth=1 enables real distances");
      context->ClearRenderTargetView(color_view.Get(), clear_color);
      runtime.render(color.Get(), real_depth.Get(), 9.0, 1.0 / 60.0, 9);
      check(read_center(device.Get(), context.Get(), color.Get(), pixel), "encoded depth pixel read back");
      std::printf("distance_test.fx pixel: %.3f %.3f %.3f %.3f (expected %.3f studs)\n",
                  pixel[0], pixel[1], pixel[2], pixel[3], expected_distance);
      check(close_to(pixel[1] * 16.0f, expected_distance, 0.25f),
            "encoded depth decodes back to the clip-plane distance");
      check(pixel[2] > 0.9f, "bufready_depth true for encoded depth");
   }

   {
      check(write_preset("unresolved-depth-test.ini", "DistanceUnresolvedTest", "distance_unresolved_test.fx",
                         "PrismShadeRealDepth=1\n"),
            "unresolved depth preset written");
      check(runtime.load_preset("unresolved-depth-test.ini", &errors), "unresolved depth preset loaded");
      context->ClearRenderTargetView(color_view.Get(), clear_color);
      runtime.render(color.Get(), real_depth.Get(), 10.0, 1.0 / 60.0, 10);
      check(read_center(device.Get(), context.Get(), color.Get(), pixel), "unresolved depth pixel read back");
      check(pixel[2] < 0.1f, "bufready_depth false when reading distance without a usable depth");

      check(write_preset("unresolved-raw-test.ini", "DistanceUnresolvedTest", "distance_unresolved_test.fx"),
            "unresolved raw preset written");
      check(runtime.load_preset("unresolved-raw-test.ini", &errors), "unresolved raw preset loaded");
      context->ClearRenderTargetView(color_view.Get(), clear_color);
      runtime.render(color.Get(), depth.Get(), 11.0, 1.0 / 60.0, 11);
      check(read_center(device.Get(), context.Get(), color.Get(), pixel), "unresolved raw pixel read back");
      check(pixel[2] > 0.9f, "bufready_depth true when the effect reads raw depth");
   }

   {
      check(write_preset("dof-test.ini", "DofTest", "DOF.fx"), "depth-of-field preset written");
      check(runtime.load_preset("dof-test.ini", &errors), "depth-of-field preset loaded");
      context->ClearRenderTargetView(color_view.Get(), clear_color);
      runtime.render(color.Get(), real_depth.Get(), 12.0, 1.0 / 60.0, 12);
      check(read_center(device.Get(), context.Get(), color.Get(), pixel), "depth-of-field pixel read back");
      check(close_to(pixel[1] * 16.0f, expected_distance, 0.25f),
            "a depth-of-field effect reads distance without RealDepth or a camera");
      check(pixel[2] > 0.9f, "bufready_depth true for depth of field");
   }

   {
      check(write_preset("fov-test.ini", "FovTest", "fov_test.fx"), "FOV preset written");
      check(runtime.load_preset("fov-test.ini", &errors), "FOV preset loaded");
      runtime.set_measured_camera(90.0f, 0.1f, 16.0f / 9.0f);
      context->ClearRenderTargetView(color_view.Get(), clear_color);
      runtime.render(color.Get(), depth.Get(), 13.0, 1.0 / 60.0, 13);
      check(read_center(device.Get(), context.Get(), color.Get(), pixel), "FOV pixel read back");
      std::printf("fov_test.fx pixel: %.3f %.3f %.3f %.3f\n", pixel[0], pixel[1], pixel[2], pixel[3]);
      check(close_to(pixel[0], 80.0f / 180.0f), "measured FOV clamped to ui_max");
      check(close_to(pixel[1], 70.0f / 180.0f), "only the named FOV uniform is overridden");

      runtime.set_measured_camera(30.0f, 0.1f, 16.0f / 9.0f);
      context->ClearRenderTargetView(color_view.Get(), clear_color);
      runtime.render(color.Get(), depth.Get(), 13.5, 1.0 / 60.0, 13);
      check(read_center(device.Get(), context.Get(), color.Get(), pixel), "FOV low clamp pixel read back");
      check(close_to(pixel[0], 60.0f / 180.0f), "measured FOV clamped to ui_min");

      uint64_t fov_handle = 0;
      float stored = 0.0f;
      check(find_uniform(runtime, "fov_test.fx", "VERTICAL_FOV", fov_handle), "FOV uniform found");
      check(runtime.get_uniform_bytes(fov_handle, &stored, sizeof(stored)) && stored == 70.0f,
            "the uniform store keeps the author's value");

      runtime.set_measured_fov(false);
      context->ClearRenderTargetView(color_view.Get(), clear_color);
      runtime.render(color.Get(), depth.Get(), 14.0, 1.0 / 60.0, 14);
      check(read_center(device.Get(), context.Get(), color.Get(), pixel), "FOV opt-out pixel read back");
      check(close_to(pixel[0], 70.0f / 180.0f), "following off uploads the preset value");
      runtime.set_measured_fov(true);

      check(write_preset("fov-off-test.ini", "FovTest", "fov_test.fx", "PrismShadeMeasuredFov=0\n"),
            "FOV opt-out preset written");
      check(runtime.load_preset("fov-off-test.ini", &errors), "FOV opt-out preset loaded");
      check(!runtime.measured_fov(), "PrismShadeMeasuredFov=0 parsed from the preset");
      check(runtime.load_preset("fov-test.ini", &errors), "FOV preset reloaded");
      check(runtime.measured_fov(), "measured FOV returns to its default");
   }

   {
      MSEffectCamera camera;
      camera.valid = true;
      camera.near_plane = 0.5f;
      camera.aspect = 16.0f / 9.0f;
      camera.vertical_fov_radians = 60.0f * 3.14159265358979323846f / 180.0f;
      camera.world_to_view[0] = 1.0f;
      runtime.set_frame_camera(camera);
      MSEffectCamera round_trip = runtime.frame_camera();
      check(round_trip.valid && round_trip.near_plane == 0.5f
            && round_trip.vertical_fov_radians == camera.vertical_fov_radians
            && round_trip.world_to_view[0] == 1.0f, "frame camera round trips");

      float degrees = 0.0f;
      float near_plane = 0.0f;
      float aspect = 0.0f;
      runtime.measured_camera(&degrees, &near_plane, &aspect);
      check(std::fabs(degrees - 60.0f) < 0.01f && near_plane == 0.5f
            && std::fabs(aspect - 16.0f / 9.0f) < 1e-4f, "valid frame camera feeds the measured numbers");
      check(std::fabs(runtime.applied_field_of_view() - 60.0f) < 0.01f,
            "applied FOV reports the angle in force");

      camera.vertical_fov_radians = 200.0f * 3.14159265358979323846f / 180.0f;
      runtime.set_frame_camera(camera);
      runtime.measured_camera(&degrees, nullptr, nullptr);
      check(std::fabs(degrees - 60.0f) < 0.01f, "out-of-range camera FOV ignored");

      runtime.set_measured_fov(false);
      check(runtime.applied_field_of_view() == 0.0f, "applied FOV zero when following is off");
      runtime.set_measured_fov(true);
   }

   runtime.reload();
   check(!runtime.effects_ready(), "reload drops ready effects");
   check(runtime.take_reload_request(), "reload request recorded");
   check(!runtime.take_reload_request(), "reload request consumed once");
   check(runtime.load_effects(kWidth, kHeight, &errors), "effects reload at the current frame size");
   check(runtime.effects_ready(), "effects ready after reload");

   runtime.shutdown();

   if (argc >= 3) {
      MSEffectRuntime shipped;
      std::string shipped_errors;

      check(shipped.initialize(device.Get(), context.Get(), &shipped_errors), "shipped effect engine initialized");

      std::filesystem::path shaders = argv[2];
      std::filesystem::path client = shaders.parent_path().parent_path();
      bool settings_loaded = shipped.load_settings_ini(client / "PrismShadeEngine.ini", &shipped_errors);
      check(settings_loaded, "client PrismShadeEngine.ini loaded");

      bool shipped_loaded = shipped.load_effects(kWidth, kHeight, &shipped_errors);
      check(shipped_loaded, "shipped PrismDepthFeed compiled and built");

      if (!shipped_errors.empty()) {
         std::printf("--- shipped engine messages ---\n%s", shipped_errors.c_str());
      }

      check(shipped.preset_loaded(), "client preset loaded through PrismShadeEngine.ini");

      context->ClearRenderTargetView(color_view.Get(), clear_color);
      shipped.render(color.Get(), depth.Get(), 5.0, 1.0 / 60.0, 1);
      check(shipped.techniques_rendered_last_frame() == 1, "shipped technique rendered");
      check(read_center(device.Get(), context.Get(), color.Get(), pixel), "shipped pixel read back");
      std::printf("PrismDepthFeed.fx pixel: %.3f %.3f %.3f %.3f\n", pixel[0], pixel[1], pixel[2], pixel[3]);
      check(close_to(pixel[0], 0.4f) && close_to(pixel[1], 0.6f) && close_to(pixel[2], 0.8f),
            "shipped effect copied the presented colour through its pass");

      shipped.shutdown();
   }

   std::printf("%s\n", failures == 0 ? "all runtime checks passed" : "runtime checks failed");

   return failures == 0 ? 0 : 1;
}

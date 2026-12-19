// Alignment and state-fidelity probes for the Direct3D 11 effect runtime.
// The tests mirror the production overlay: a raw pass writes this frame's
// colour and depth, then the engine renders a depth-reading multi-pass effect
// into the same surface. Every scenario changes frame data each step so a
// stale colour copy, a stale depth view, or a missing SRGB view shows up as a
// wrong pixel instead of a plausible one.

#include "MSEffectRuntime.h"

#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <d3d11.h>
#include <d3dcompiler.h>

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint32_t kWidth = 64;
constexpr uint32_t kHeight = 64;

int failures = 0;

void check(bool condition, const char *what) {
   std::printf("%s %s\n", condition ? "ok  " : "FAIL", what);
   if (!condition) {
      failures++;
   }
}

bool close_to(float actual, float expected, float tolerance = 2.5f / 255.0f) {
   return std::fabs(actual - expected) <= tolerance;
}

bool create_device(ComPtr<ID3D11Device> &device, ComPtr<ID3D11DeviceContext> &context,
                   ComPtr<ID3D11InfoQueue> &info_queue) {
   D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
   D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;

   HRESULT result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                      D3D11_CREATE_DEVICE_DEBUG, levels,
                                      static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                      device.ReleaseAndGetAddressOf(), &level,
                                      context.ReleaseAndGetAddressOf());

   if (FAILED(result)) {
      result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels,
                                 static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                 device.ReleaseAndGetAddressOf(), &level,
                                 context.ReleaseAndGetAddressOf());
   }

   if (FAILED(result)) {
      result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels,
                                 static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                 device.ReleaseAndGetAddressOf(), &level,
                                 context.ReleaseAndGetAddressOf());
   }

   if (SUCCEEDED(result)) {
      device.As(&info_queue);
   }

   return SUCCEEDED(result);
}

std::string drain_debug_errors(ID3D11InfoQueue *queue) {
   if (queue == nullptr) {
      return std::string();
   }

   std::string text;
   const UINT64 count = queue->GetNumStoredMessages();

   for (UINT64 index = 0; index < count; index++) {
      SIZE_T length = 0;
      queue->GetMessage(index, nullptr, &length);

      if (length == 0) {
         continue;
      }

      std::vector<uint8_t> buffer(length);
      D3D11_MESSAGE *message = reinterpret_cast<D3D11_MESSAGE *>(buffer.data());

      if (FAILED(queue->GetMessage(index, message, &length))) {
         continue;
      }

      if (message->Severity == D3D11_MESSAGE_SEVERITY_ERROR
          || message->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION) {
         text += message->pDescription;
         text += '\n';
      }
   }

   queue->ClearStoredMessages();
   return text;
}

struct RawPainter {
   ComPtr<ID3D11VertexShader> vertex;
   ComPtr<ID3D11PixelShader> pixel;
   ComPtr<ID3D11Buffer> constants;
   ComPtr<ID3D11DepthStencilState> depth_state;

   struct Values {
      float color[4];
      float params[4];
   };

   bool initialize(ID3D11Device *device) {
      const char *source = R"(
         cbuffer Raw : register(b0) { float4 color; float4 params; };
         struct V { float4 position : SV_Position; float2 uv : TEXCOORD0; };
         V vs(uint id : SV_VertexID) {
            V output;
            output.uv = float2((id << 1) & 2, id & 2);
            output.position = float4(output.uv * float2(2, -2) + float2(-1, 1), 0, 1);
            return output;
         }
         struct P { float4 color : SV_Target; float depth : SV_Depth; };
         P ps(V input) {
            P output;
            if (params.y > 0.5) {
               float2 uv = saturate(input.uv);
               output.color = float4(uv.x, uv.y, 0.25, 1.0);
               output.depth = 0.25 + 0.5 * uv.x + 0.125 * uv.y;
            } else {
               output.color = color;
               output.depth = params.x;
            }
            return output;
         }
      )";

      ComPtr<ID3DBlob> vs_blob;
      ComPtr<ID3DBlob> ps_blob;
      ComPtr<ID3DBlob> errors;

      HRESULT result = D3DCompile(source, std::strlen(source), "raw", nullptr, nullptr, "vs", "vs_5_0",
                                  0, 0, vs_blob.GetAddressOf(), errors.GetAddressOf());

      if (FAILED(result)) {
         return false;
      }

      result = D3DCompile(source, std::strlen(source), "raw", nullptr, nullptr, "ps", "ps_5_0",
                          0, 0, ps_blob.GetAddressOf(), errors.ReleaseAndGetAddressOf());

      if (FAILED(result)) {
         return false;
      }

      if (FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                            nullptr, vertex.GetAddressOf()))
          || FAILED(device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(),
                                              nullptr, pixel.GetAddressOf()))) {
         return false;
      }

      D3D11_BUFFER_DESC desc = {};
      desc.ByteWidth = sizeof(Values);
      desc.Usage = D3D11_USAGE_DYNAMIC;
      desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

      if (FAILED(device->CreateBuffer(&desc, nullptr, constants.GetAddressOf()))) {
         return false;
      }

      D3D11_DEPTH_STENCIL_DESC depth = {};
      depth.DepthEnable = TRUE;
      depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
      depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
      return SUCCEEDED(device->CreateDepthStencilState(&depth, depth_state.GetAddressOf()));
   }

   void paint(ID3D11DeviceContext *context, ID3D11RenderTargetView *target,
              ID3D11DepthStencilView *depth, const float color[4], float depth_value,
              bool leave_bound = false, bool pattern = false) {
      D3D11_MAPPED_SUBRESOURCE mapped = {};

      if (SUCCEEDED(context->Map(constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
         Values values = {};
         std::memcpy(values.color, color, sizeof(values.color));
         values.params[0] = depth_value;
         values.params[1] = pattern ? 1.0f : 0.0f;
         std::memcpy(mapped.pData, &values, sizeof(values));
         context->Unmap(constants.Get(), 0);
      }

      D3D11_VIEWPORT viewport = {};
      viewport.Width = static_cast<float>(kWidth);
      viewport.Height = static_cast<float>(kHeight);
      viewport.MaxDepth = 1.0f;

      context->OMSetRenderTargets(1, &target, depth);
      context->RSSetViewports(1, &viewport);
      context->RSSetState(nullptr);
      context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
      context->OMSetDepthStencilState(depth_state.Get(), 0);
      context->IASetInputLayout(nullptr);
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      ID3D11Buffer *buffer = constants.Get();
      context->VSSetShader(vertex.Get(), nullptr, 0);
      context->PSSetShader(pixel.Get(), nullptr, 0);
      context->VSSetConstantBuffers(0, 1, &buffer);
      context->PSSetConstantBuffers(0, 1, &buffer);
      context->Draw(3, 0);

      if (!leave_bound) {
         ID3D11RenderTargetView *null_target = nullptr;
         context->OMSetRenderTargets(1, &null_target, nullptr);
      }
   }
};

struct Surface {
   ComPtr<ID3D11Texture2D> texture;
   ComPtr<ID3D11RenderTargetView> rtv;
   ComPtr<ID3D11DepthStencilView> dsv;
   DXGI_FORMAT read_format = DXGI_FORMAT_UNKNOWN;

   bool create_color(ID3D11Device *device, DXGI_FORMAT resource_format, DXGI_FORMAT view_format) {
      D3D11_TEXTURE2D_DESC desc = {};
      desc.Width = kWidth;
      desc.Height = kHeight;
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Format = resource_format;
      desc.SampleDesc.Count = 1;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

      if (FAILED(device->CreateTexture2D(&desc, nullptr, texture.ReleaseAndGetAddressOf()))) {
         return false;
      }

      D3D11_RENDER_TARGET_VIEW_DESC view = {};
      view.Format = view_format;
      view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;

      if (FAILED(device->CreateRenderTargetView(texture.Get(), &view, rtv.ReleaseAndGetAddressOf()))) {
         return false;
      }

      read_format = view_format;
      return true;
   }

   bool create_depth(ID3D11Device *device, DXGI_FORMAT resource_format, DXGI_FORMAT dsv_format) {
      D3D11_TEXTURE2D_DESC desc = {};
      desc.Width = kWidth;
      desc.Height = kHeight;
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Format = resource_format;
      desc.SampleDesc.Count = 1;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_DEPTH_STENCIL
         | (resource_format == DXGI_FORMAT_D24_UNORM_S8_UINT ? 0 : D3D11_BIND_SHADER_RESOURCE);

      if (FAILED(device->CreateTexture2D(&desc, nullptr, texture.ReleaseAndGetAddressOf()))) {
         return false;
      }

      D3D11_DEPTH_STENCIL_VIEW_DESC view = {};
      view.Format = dsv_format;
      view.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;

      return SUCCEEDED(device->CreateDepthStencilView(texture.Get(), &view, dsv.ReleaseAndGetAddressOf()));
   }
};

bool read_pixel(ID3D11Device *device, ID3D11DeviceContext *context, ID3D11Texture2D *texture,
                DXGI_FORMAT format, uint32_t x, uint32_t y, float rgba[4]) {
   D3D11_TEXTURE2D_DESC desc = {};
   texture->GetDesc(&desc);

   // A typed staging copy is the readback; the source can be typeless.
   desc.Format = format;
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
      + static_cast<size_t>(y) * mapped.RowPitch;
   const uint8_t *pixel = row + static_cast<size_t>(x) * 4;
   const bool bgra = format == DXGI_FORMAT_B8G8R8A8_UNORM
      || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;

   rgba[0] = bgra ? pixel[2] / 255.0f : pixel[0] / 255.0f;
   rgba[1] = pixel[1] / 255.0f;
   rgba[2] = bgra ? pixel[0] / 255.0f : pixel[2] / 255.0f;
   rgba[3] = pixel[3] / 255.0f;
   context->Unmap(staging.Get(), 0);
   return true;
}

bool read_center(ID3D11Device *device, ID3D11DeviceContext *context, ID3D11Texture2D *texture,
                 DXGI_FORMAT format, float rgba[4]) {
   return read_pixel(device, context, texture, format, kWidth / 2, kHeight / 2, rgba);
}

void write_preset(const char *name, const char *techniques) {
   std::ofstream preset(name, std::ios::trunc);
   preset << "Techniques=" << techniques << "\n";
   preset << "TechniqueSorting=" << techniques << "\n";
}

}  // namespace

int main(int argc, char **argv) {
   if (argc < 2) {
      std::printf("usage: prismfx-alignment-test <alignment effects directory>\n");
      return 1;
   }

   std::string effects_directory = argv[1];

   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   ComPtr<ID3D11InfoQueue> queue;

   if (!create_device(device, context, queue)) {
      std::printf("FAIL could not create a Direct3D 11 device\n");
      return 1;
   }

   RawPainter painter;

   if (!painter.initialize(device.Get())) {
      std::printf("FAIL could not build the raw pass shader\n");
      return 1;
   }

   MSEffectRuntime runtime;
   std::string errors;
   check(runtime.initialize(device.Get(), context.Get(), &errors), "engine initialized");

   MSEffectRuntimeSettings settings;
   settings.effect_search_paths.push_back(effects_directory);
   settings.texture_search_paths.push_back(effects_directory);
   runtime.set_settings(settings);
   check(runtime.load_effects(kWidth, kHeight, &errors), "alignment effects compiled and built");

   if (!errors.empty()) {
      std::printf("--- engine messages ---\n%s", errors.c_str());
   }

   // Production manual mode: typeless post-FX colour target and a typeless
   // R32 depth attachment read through a direct R32_FLOAT shader view.
   Surface color;
   Surface depth;
   check(color.create_color(device.Get(), DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM),
         "typeless colour target created");
   check(depth.create_depth(device.Get(), DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT),
         "typeless R32 depth target created");

   write_preset("pair.ini", "FramePair@frame_pair_test.fx");
   check(runtime.load_preset("pair.ini", &errors), "pair preset loaded");
   check(runtime.uses_depth(), "pair effect reports DEPTH use");

   {
      bool all_paired = true;
      for (int frame = 1; frame <= 8 && all_paired; frame++) {
         const float depth_value = (frame % 2) == 0 ? 0.25f : 0.75f;
         const float color_value[4] = {depth_value, 0.5f, 0.25f, 1.0f};
         // Odd frames leave the raw pass's RTV and DSV bound, as the overlay's
         // automatic Present path does; even frames unbind first, as the
         // frame-generation manual path does.
         painter.paint(context.Get(), color.rtv.Get(), depth.dsv.Get(), color_value, depth_value,
                       (frame % 2) != 0);
         if (queue != nullptr) {
            queue->ClearStoredMessages();
         }
         runtime.render(color.texture.Get(), depth.texture.Get(), 1.0 + frame, 1.0 / 120.0,
                        static_cast<uint64_t>(frame));
         context->Flush();
         const std::string debug = drain_debug_errors(queue.Get());

         if (!debug.empty()) {
            all_paired = false;
            std::printf("--- debug layer (typeless chain frame %d) ---\n%s", frame, debug.c_str());
         }

         float pixel[4] = {};
         if (!read_center(device.Get(), context.Get(), color.texture.Get(), color.read_format, pixel)) {
            all_paired = false;
            break;
         }

         if (!close_to(pixel[0], 0.5f) || !close_to(pixel[1], 0.5f) || !close_to(pixel[2], 0.5f)) {
            std::printf("frame %d typeless chain mismatch: %.3f %.3f %.3f (depth %.2f)\n", frame,
                        pixel[0], pixel[1], pixel[2], depth_value);
            all_paired = false;
         }
      }

      check(all_paired, "typeless target: colour, depth and pass copies stay on one frame");
   }

   // Frame generation renders into two alternating post-FX targets and then
   // presents them later. Each engine call must copy the target it was handed,
   // with no stale copy from the other target.
   Surface color_alt;
   check(color_alt.create_color(device.Get(), DXGI_FORMAT_B8G8R8A8_TYPELESS,
                                DXGI_FORMAT_B8G8R8A8_UNORM),
         "alternate frame-generation target created");
   write_preset("pair.ini", "FramePair@frame_pair_test.fx");
   check(runtime.load_preset("pair.ini", &errors), "pair preset reloaded for alternating targets");
   {
      bool alternating_ok = true;
      for (int frame = 1; frame <= 6 && alternating_ok; frame++) {
         Surface &target = (frame % 2) == 0 ? color_alt : color;
         const float depth_value = (frame % 2) == 0 ? 0.25f : 0.75f;
         const float color_value[4] = {depth_value, 0.5f, 0.25f, 1.0f};
         painter.paint(context.Get(), target.rtv.Get(), depth.dsv.Get(), color_value, depth_value);
         runtime.render(target.texture.Get(), depth.texture.Get(), 2.5 + frame, 1.0 / 120.0,
                        static_cast<uint64_t>(frame));
         context->Flush();
         float pixel[4] = {};
         read_center(device.Get(), context.Get(), target.texture.Get(), target.read_format, pixel);

         if (!close_to(pixel[0], 0.5f) || !close_to(pixel[1], 0.5f) || !close_to(pixel[2], 0.5f)) {
            std::printf("frame %d alternating-target mismatch: %.3f %.3f %.3f\n", frame, pixel[0],
                        pixel[1], pixel[2]);
            alternating_ok = false;
         }
      }

      check(alternating_ok, "alternating post-FX targets each get a fresh colour copy and depth");
   }

   // Copy path: D24 depth has no shader view in the test surface, so the engine
   // has to copy it into its own typeless R24G8 target each frame.
   Surface color_copy_path;
   Surface depth_copy_path;
   check(color_copy_path.create_color(device.Get(), DXGI_FORMAT_R8G8B8A8_TYPELESS,
                                      DXGI_FORMAT_R8G8B8A8_UNORM),
         "copy-path colour target created");
   check(depth_copy_path.create_depth(device.Get(), DXGI_FORMAT_D24_UNORM_S8_UINT,
                                      DXGI_FORMAT_D24_UNORM_S8_UINT),
         "D24 depth target created");

   {
      bool all_paired = true;
      for (int frame = 1; frame <= 6 && all_paired; frame++) {
         const float depth_value = (frame % 2) == 0 ? 0.25f : 0.75f;
         const float color_value[4] = {depth_value, 0.5f, 0.25f, 1.0f};
         painter.paint(context.Get(), color_copy_path.rtv.Get(), depth_copy_path.dsv.Get(), color_value,
                       depth_value);
         const std::string before = drain_debug_errors(queue.Get());
         (void)before;
         runtime.render(color_copy_path.texture.Get(), depth_copy_path.texture.Get(), 2.0 + frame,
                        1.0 / 120.0, static_cast<uint64_t>(frame));
         context->Flush();
         const std::string debug = drain_debug_errors(queue.Get());

         if (!debug.empty()) {
            all_paired = false;
            std::printf("--- debug layer (copy path frame %d) ---\n%s", frame, debug.c_str());
         }

         float pixel[4] = {};
         if (!read_center(device.Get(), context.Get(), color_copy_path.texture.Get(),
                          color_copy_path.read_format, pixel)) {
            all_paired = false;
            break;
         }

         if (!close_to(pixel[0], 0.5f) || !close_to(pixel[1], 0.5f) || !close_to(pixel[2], 0.5f)) {
            std::printf("frame %d copy path mismatch: %.3f %.3f %.3f (depth %.2f)\n", frame,
                        pixel[0], pixel[1], pixel[2], depth_value);
            all_paired = false;
         }
      }

      check(all_paired, "D24 copy path: colour and depth stay on one frame");
   }

   // Two techniques: the second reads the first's backbuffer write through
   // COLOR and the current frame through the direct DEPTH view.
   write_preset("chain.ini", "FramePair@frame_pair_test.fx,PairChain@pair_chain_test.fx");
   check(runtime.load_preset("chain.ini", &errors), "pair chain preset loaded");
   {
      bool chain_ok = true;
      for (int frame = 1; frame <= 6 && chain_ok; frame++) {
         const float depth_value = (frame % 2) == 0 ? 0.75f : 0.25f;
         const float color_value[4] = {depth_value, 0.5f, 0.25f, 1.0f};
         painter.paint(context.Get(), color.rtv.Get(), depth.dsv.Get(), color_value, depth_value);
         runtime.render(color.texture.Get(), depth.texture.Get(), 3.0 + frame, 1.0 / 120.0,
                        static_cast<uint64_t>(frame));
         context->Flush();
         const std::string debug = drain_debug_errors(queue.Get());

         if (!debug.empty()) {
            chain_ok = false;
            std::printf("--- debug layer (chain frame %d) ---\n%s", frame, debug.c_str());
         }

         float pixel[4] = {};
         read_center(device.Get(), context.Get(), color.texture.Get(), color.read_format, pixel);
         const bool ok = close_to(pixel[0], 0.75f) && close_to(pixel[1], depth_value)
            && close_to(pixel[2], 0.5f);

         if (!ok) {
            std::printf("frame %d chain mismatch: %.3f %.3f %.3f expected 0.750 %.3f 0.500\n", frame,
                        pixel[0], pixel[1], pixel[2], depth_value);
            chain_ok = false;
         }
      }

      check(chain_ok, "second technique sees refreshed COLOR and same-frame DEPTH");
   }

   // sRGB: write path, sample path, backbuffer write, and COLOR sRGB sampling.
   Surface color8;
   check(color8.create_color(device.Get(), DXGI_FORMAT_B8G8R8A8_TYPELESS,
                             DXGI_FORMAT_B8G8R8A8_UNORM),
         "B8G8R8A8 colour target created");

   // Stencil + generated mip levels on a multi-target pass, as MXAO uses.
   write_preset("stencil.ini",
      "StaleStencil@stencil_mip_test.fx,StencilMip@stencil_mip_test.fx");
   check(runtime.load_preset("stencil.ini", &errors), "stencil/mip preset loaded");
   {
      bool stencil_ok = true;
      for (int frame = 1; frame <= 4 && stencil_ok; frame++) {
         const float depth_value = (frame % 2) == 0 ? 0.75f : 0.25f;
         const float color_value[4] = {0.4f, 0.6f, 0.8f, 1.0f};
         painter.paint(context.Get(), color8.rtv.Get(), depth.dsv.Get(), color_value, depth_value);
         runtime.render(color8.texture.Get(), depth.texture.Get(), 20.0 + frame, 1.0 / 120.0,
                        static_cast<uint64_t>(frame));
         context->Flush();
         float pixel[4] = {};
         float left[4] = {};
         read_center(device.Get(), context.Get(), color8.texture.Get(), color8.read_format, pixel);
         read_pixel(device.Get(), context.Get(), color8.texture.Get(), color8.read_format, 8, 32, left);

         if (!close_to(pixel[0], 0.25f) || !close_to(pixel[1], 0.5f) || !close_to(pixel[2], 0.75f)
             || !close_to(left[0], 0.0f) || !close_to(left[1], 0.0f) || !close_to(left[2], 0.0f)) {
            std::printf("frame %d stencil/mip mismatch: right %.3f %.3f %.3f left %.3f %.3f %.3f\n",
                        frame, pixel[0], pixel[1], pixel[2], left[0], left[1], left[2]);
            stencil_ok = false;
         }
      }

      check(stencil_ok,
            "stencil clears per technique and generated mip levels work on backbuffer passes");
   }

   const float half_grey[4] = {0.5f, 0.5f, 0.5f, 1.0f};
   // Spatial pairing: depth is a function of the raw pass's pixel coordinates,
   // so a flip, shift or mismatch between the applied colour and depth fails at
   // off-centre pixels where a vertical flip would otherwise cancel out.
   write_preset("spatial.ini", "SpatialPair@spatial_pair_test.fx");
   check(runtime.load_preset("spatial.ini", &errors), "spatial preset loaded");
   painter.paint(context.Get(), color8.rtv.Get(), depth.dsv.Get(), half_grey, 0.5f, false, true);
   runtime.render(color8.texture.Get(), depth.texture.Get(), 21.0, 1.0 / 120.0, 21);
   context->Flush();
   {
      const uint32_t points[4][2] = {{8, 5}, {48, 40}, {16, 54}, {55, 9}};
      bool spatial_ok = true;

      for (const auto &point : points) {
         float pixel[4] = {};
         read_pixel(device.Get(), context.Get(), color8.texture.Get(), color8.read_format,
                    point[0], point[1], pixel);

         if (!close_to(pixel[0], 0.5f, 0.015f) || !close_to(pixel[1], 0.5f, 0.015f)
             || !close_to(pixel[2], 0.5f, 0.015f)) {
            std::printf("spatial pixel (%u,%u) mismatch: %.3f %.3f %.3f\n", point[0], point[1],
                        pixel[0], pixel[1], pixel[2]);
            spatial_ok = false;
         }
      }

      check(spatial_ok, "COLOR and DEPTH share orientation and pixel coordinates across the frame");
   }

   const float srgb_encoded = 0.7354f; // linear 0.5 -> sRGB
   const float srgb_linear = 0.2140f;  // sRGB 0.5 -> linear

   write_preset("srgb-write.ini", "SrgbWrite@srgb_write_test.fx");
   check(runtime.load_preset("srgb-write.ini", &errors), "sRGB write preset loaded");
   painter.paint(context.Get(), color8.rtv.Get(), depth.dsv.Get(), half_grey, 0.5f);
   runtime.render(color8.texture.Get(), depth.texture.Get(), 10.0, 1.0 / 120.0, 10);
   context->Flush();
   {
      float pixel[4] = {};
      read_center(device.Get(), context.Get(), color8.texture.Get(), color8.read_format, pixel);
      std::printf("srgb write pixel: %.3f %.3f %.3f\n", pixel[0], pixel[1], pixel[2]);
      check(close_to(pixel[0], srgb_encoded, 0.01f) && close_to(pixel[1], srgb_encoded, 0.01f)
               && close_to(pixel[2], srgb_encoded, 0.01f),
            "RGBA8 render target with SRGBWriteEnable stores sRGB-encoded bytes");
   }

   write_preset("srgb-sample.ini", "SrgbSample@srgb_sample_test.fx");
   check(runtime.load_preset("srgb-sample.ini", &errors), "sRGB sample preset loaded");
   painter.paint(context.Get(), color8.rtv.Get(), depth.dsv.Get(), half_grey, 0.5f);
   runtime.render(color8.texture.Get(), depth.texture.Get(), 11.0, 1.0 / 120.0, 11);
   context->Flush();
   {
      float pixel[4] = {};
      read_center(device.Get(), context.Get(), color8.texture.Get(), color8.read_format, pixel);
      std::printf("srgb sample pixel: %.3f %.3f %.3f\n", pixel[0], pixel[1], pixel[2]);
      check(close_to(pixel[0], srgb_linear, 0.01f) && close_to(pixel[1], srgb_linear, 0.01f)
               && close_to(pixel[2], srgb_linear, 0.01f),
            "RGBA8 sampler with SRGB=true linearizes on sample");
   }

   write_preset("bb-srgb-write.ini", "BackbufferSrgbWrite@backbuffer_srgb_test.fx");
   check(runtime.load_preset("bb-srgb-write.ini", &errors), "backbuffer sRGB write preset loaded");
   painter.paint(context.Get(), color8.rtv.Get(), depth.dsv.Get(), half_grey, 0.5f);
   runtime.render(color8.texture.Get(), depth.texture.Get(), 12.0, 1.0 / 120.0, 12);
   context->Flush();
   {
      float pixel[4] = {};
      read_center(device.Get(), context.Get(), color8.texture.Get(), color8.read_format, pixel);
      std::printf("backbuffer srgb write pixel: %.3f %.3f %.3f\n", pixel[0], pixel[1], pixel[2]);
      check(close_to(pixel[0], srgb_encoded, 0.01f) && close_to(pixel[1], srgb_encoded, 0.01f)
               && close_to(pixel[2], srgb_encoded, 0.01f),
            "backbuffer pass with SRGBWriteEnable uses the sRGB render target view");
   }

   write_preset("color-srgb.ini", "ColorSrgbSample@color_srgb_test.fx");
   check(runtime.load_preset("color-srgb.ini", &errors), "COLOR sRGB sample preset loaded");
   painter.paint(context.Get(), color8.rtv.Get(), depth.dsv.Get(), half_grey, 0.5f);
   runtime.render(color8.texture.Get(), depth.texture.Get(), 13.0, 1.0 / 120.0, 13);
   context->Flush();
   {
      float pixel[4] = {};
      read_center(device.Get(), context.Get(), color8.texture.Get(), color8.read_format, pixel);
      std::printf("COLOR srgb sample pixel: %.3f %.3f %.3f\n", pixel[0], pixel[1], pixel[2]);
      check(close_to(pixel[0], srgb_linear, 0.01f) && close_to(pixel[1], srgb_linear, 0.01f)
               && close_to(pixel[2], srgb_linear, 0.01f),
            "COLOR semantic with SRGB=true samples through an sRGB view");
   }

   // Compile-time frame macros must describe the actual B8G8R8A8_UNORM target.
   write_preset("macro.ini", "MacroTest@macro_test.fx");
   check(runtime.load_preset("macro.ini", &errors), "macro preset loaded");
   runtime.render(color8.texture.Get(), depth.texture.Get(), 14.0, 1.0 / 120.0, 14);
   context->Flush();
   {
      float pixel[4] = {};
      read_center(device.Get(), context.Get(), color8.texture.Get(), color8.read_format, pixel);
      std::printf("macro pixel: %.3f %.3f %.3f (expect .750 .750 .750)\n", pixel[0], pixel[1], pixel[2]);
      check(close_to(pixel[0], 0.75f, 0.01f) && close_to(pixel[1], 0.75f, 0.01f)
               && close_to(pixel[2], 0.75f, 0.01f),
            "BUFFER_COLOR_* macros match B8G8R8A8_UNORM (87, 8-bit, sRGB)");
   }

   // Shared scratch texture across two effect files, as ReShade pools them.
   write_preset("shared.ini", "SharedWriter@shared_writer.fx,SharedReader@shared_reader.fx");
   check(runtime.load_preset("shared.ini", &errors), "shared texture preset loaded");
   painter.paint(context.Get(), color8.rtv.Get(), depth.dsv.Get(), half_grey, 0.5f);
   runtime.render(color8.texture.Get(), depth.texture.Get(), 15.0, 1.0 / 120.0, 15);
   context->Flush();
   {
      float pixel[4] = {};
      read_center(device.Get(), context.Get(), color8.texture.Get(), color8.read_format, pixel);
      std::printf("shared texture pixel: %.3f %.3f %.3f (expect .250 .500 .750)\n", pixel[0], pixel[1],
                  pixel[2]);
      check(close_to(pixel[0], 0.25f) && close_to(pixel[1], 0.5f) && close_to(pixel[2], 0.75f),
            "effects sharing a texture name resolve to one render target");
   }

   runtime.shutdown();

   if (argc >= 3) {
      MSEffectRuntime real;
      std::string real_errors;
      check(real.initialize(device.Get(), context.Get(), &real_errors), "real-effect smoke engine initialized");
      MSEffectRuntimeSettings real_settings;
      real_settings.effect_search_paths.push_back(argv[2]);
      real_settings.texture_search_paths.push_back(argv[2]);
      real.set_settings(real_settings);
      check(real.load_effects(kWidth, kHeight, &real_errors), "real effects compiled and built");

      struct Case {
         const char *file;
         const char *technique;
      };
      const Case cases[] = {
         {"qUINT_ssr.fx", "SSR"},
         {"MXAO.fx", "MXAO"},
         {"RimLight.fx", "RimLight"},
      };

      for (const Case &item : cases) {
         if (!std::filesystem::exists(std::filesystem::path(argv[2]) / item.file)) {
            continue;
         }

         std::string preset_name = std::string("real-") + item.file + ".ini";
         std::string techniques = std::string(item.technique) + "@" + item.file;
         std::ofstream preset(preset_name, std::ios::trunc);
         preset << "Techniques=" << techniques << "\n";
         preset << "TechniqueSorting=" << techniques << "\n";
         preset.close();

         const bool loaded = real.load_preset(preset_name, &real_errors);
         const float color_value[4] = {0.4f, 0.6f, 0.8f, 1.0f};
         painter.paint(context.Get(), color8.rtv.Get(), depth.dsv.Get(), color_value, 0.5f);
         if (queue != nullptr) {
            queue->ClearStoredMessages();
         }
         real.render(color8.texture.Get(), depth.texture.Get(), 30.0, 1.0 / 120.0, 1);
         context->Flush();
         const std::string debug = drain_debug_errors(queue.Get());
         float pixel[4] = {};
         read_center(device.Get(), context.Get(), color8.texture.Get(), color8.read_format, pixel);
         std::printf("real %s pixel: %.3f %.3f %.3f\n", item.file, pixel[0], pixel[1], pixel[2]);

         if (!debug.empty()) {
            std::printf("--- debug layer (%s) ---\n%s", item.file, debug.c_str());
         }

         const bool ok = loaded && debug.empty() && real.techniques_rendered_last_frame() == 1
            && pixel[0] > 0.05f && pixel[1] > 0.05f && pixel[2] > 0.05f;
         char label[128];
         std::snprintf(label, sizeof(label), "%s renders cleanly in one frame", item.file);
         check(ok, label);
      }

      real.shutdown();
   }

   std::printf("%s\n", failures == 0 ? "all alignment checks passed" : "alignment checks failed");
   return failures == 0 ? 0 : 1;
}

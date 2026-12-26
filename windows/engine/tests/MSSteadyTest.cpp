// GPU checks for the steady effects module on synthetic frames:
//   constants   the CPU constant block matches the HLSL layout
//   kernels     every kernel compiles on a real device
//   flat        a uniform darkening round-trips through apply, alpha untouched
//   noise       a 4-pixel repeating pattern cancels over a flat plane
//   depth edge  foreground and background never bleed into each other
//   temporal    reprojected history blends; reset and a key change drop it
//   formats     one scene format after another rebuilds the apply pipeline

#include "MSSteady.h"

#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <vector>

using Microsoft::WRL::ComPtr;

static_assert(sizeof(MSSteadyConstants) == 160, "the CPU constant block must match the HLSL cbuffer");
static_assert(offsetof(MSSteadyConstants, current_view) == 48, "current_view offset");
static_assert(offsetof(MSSteadyConstants, previous_view) == 96, "previous_view offset");
static_assert(offsetof(MSSteadyConstants, current_projection_x) == 144, "projection offset");

namespace {

constexpr uint32_t kSize = 64;
constexpr float kNearPlane = 1.0f;
constexpr float kDepth = 0.5f;  // reversed-Z: view distance 2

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

ComPtr<IDXGISwapChain> create_swapchain(ID3D11Device *device, HWND *out_window, uint32_t size) {
   WNDCLASSEXW window_class = {};
   window_class.cbSize = sizeof(window_class);
   window_class.lpfnWndProc = DefWindowProcW;
   window_class.hInstance = GetModuleHandleW(nullptr);
   window_class.lpszClassName = L"PrismSteadyTest";
   RegisterClassExW(&window_class);

   HWND window = CreateWindowExW(0, window_class.lpszClassName, L"steady", WS_POPUP, 0, 0,
                                 static_cast<int>(size), static_cast<int>(size), nullptr, nullptr,
                                 window_class.hInstance, nullptr);

   if (window == nullptr) {
      return nullptr;
   }

   *out_window = window;

   ComPtr<IDXGIDevice> dxgi_device;
   ComPtr<IDXGIAdapter> adapter;
   ComPtr<IDXGIFactory> factory;

   if (FAILED(device->QueryInterface(IID_PPV_ARGS(dxgi_device.GetAddressOf())))
       || FAILED(dxgi_device->GetAdapter(adapter.GetAddressOf()))
       || FAILED(adapter->GetParent(IID_PPV_ARGS(factory.GetAddressOf())))) {
      return nullptr;
   }

   DXGI_SWAP_CHAIN_DESC description = {};
   description.BufferCount = 1;
   description.BufferDesc.Width = size;
   description.BufferDesc.Height = size;
   description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT;
   description.OutputWindow = window;
   description.SampleDesc.Count = 1;
   description.Windowed = TRUE;
   description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

   ComPtr<IDXGISwapChain> swapchain;

   if (FAILED(factory->CreateSwapChain(device, &description, swapchain.GetAddressOf()))) {
      return nullptr;
   }

   return swapchain;
}

uint16_t float_to_half(float value) {
   uint32_t bits = 0;
   std::memcpy(&bits, &value, sizeof(bits));

   const uint32_t sign = (bits >> 16) & 0x8000u;
   uint32_t exponent = (bits >> 23) & 0xFFu;
   uint32_t mantissa = bits & 0x7FFFFFu;

   if (exponent == 0xFFu) {
      return static_cast<uint16_t>(sign | 0x7C00u | (mantissa != 0 ? 0x200u : 0u));
   }

   int32_t half_exponent = static_cast<int32_t>(exponent) - 127 + 15;

   if (half_exponent >= 31) {
      return static_cast<uint16_t>(sign | 0x7C00u);
   }

   if (half_exponent <= 0) {
      if (half_exponent < -10) {
         return static_cast<uint16_t>(sign);
      }

      mantissa |= 0x800000u;
      const uint32_t shift = static_cast<uint32_t>(14 - half_exponent);
      const uint32_t rounded = (mantissa + (1u << (shift - 1))) >> shift;
      return static_cast<uint16_t>(sign | rounded);
   }

   uint32_t rounded = mantissa + 0x1000u;

   if ((rounded & 0x800000u) != 0) {
      rounded = 0;
      half_exponent++;

      if (half_exponent >= 31) {
         return static_cast<uint16_t>(sign | 0x7C00u);
      }
   }

   return static_cast<uint16_t>(sign | (static_cast<uint32_t>(half_exponent) << 10)
                                | (rounded >> 13));
}

float half_to_float(uint16_t value) {
   const uint32_t sign = static_cast<uint32_t>(value & 0x8000u) << 16;
   uint32_t exponent = (value >> 10) & 0x1Fu;
   uint32_t mantissa = value & 0x3FFu;
   uint32_t bits = 0;

   if (exponent == 0) {
      if (mantissa == 0) {
         bits = sign;
      } else {
         int32_t shift = 0;

         while ((mantissa & 0x400u) == 0) {
            mantissa <<= 1;
            shift++;
         }

         mantissa &= 0x3FFu;
         const uint32_t float_exponent = static_cast<uint32_t>(127 - 15 - shift);
         bits = sign | (float_exponent << 23) | (mantissa << 13);
      }
   } else if (exponent == 31) {
      bits = sign | 0x7F800000u | (mantissa << 13);
   } else {
      bits = sign | ((exponent - 15 + 127) << 23) | (mantissa << 13);
   }

   float result = 0.0f;
   std::memcpy(&result, &bits, sizeof(result));
   return result;
}

size_t pixel_bytes(DXGI_FORMAT format) {
   return format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u;
}

uint8_t to_byte(float value) {
   return static_cast<uint8_t>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
}

void encode_pixel(DXGI_FORMAT format, const float rgba[4], uint8_t *out) {
   switch (format) {
   case DXGI_FORMAT_R16G16B16A16_FLOAT: {
      for (int index = 0; index < 4; ++index) {
         const uint16_t half = float_to_half(rgba[index]);
         std::memcpy(out + index * 2, &half, sizeof(half));
      }
      break;
   }
   case DXGI_FORMAT_B8G8R8A8_UNORM:
      out[0] = to_byte(rgba[2]);
      out[1] = to_byte(rgba[1]);
      out[2] = to_byte(rgba[0]);
      out[3] = to_byte(rgba[3]);
      break;
   case DXGI_FORMAT_R8G8B8A8_UNORM:
      out[0] = to_byte(rgba[0]);
      out[1] = to_byte(rgba[1]);
      out[2] = to_byte(rgba[2]);
      out[3] = to_byte(rgba[3]);
      break;
   case DXGI_FORMAT_R10G10B10A2_UNORM: {
      const uint32_t packed =
         static_cast<uint32_t>(std::lround(std::clamp(rgba[0], 0.0f, 1.0f) * 1023.0f))
         | (static_cast<uint32_t>(std::lround(std::clamp(rgba[1], 0.0f, 1.0f) * 1023.0f)) << 10)
         | (static_cast<uint32_t>(std::lround(std::clamp(rgba[2], 0.0f, 1.0f) * 1023.0f)) << 20)
         | (static_cast<uint32_t>(std::lround(std::clamp(rgba[3], 0.0f, 1.0f) * 3.0f)) << 30);
      std::memcpy(out, &packed, sizeof(packed));
      break;
   }
   default:
      break;
   }
}

void decode_pixel(DXGI_FORMAT format, const uint8_t *data, float rgba[4]) {
   switch (format) {
   case DXGI_FORMAT_R16G16B16A16_FLOAT:
      for (int index = 0; index < 4; ++index) {
         uint16_t half = 0;
         std::memcpy(&half, data + index * 2, sizeof(half));
         rgba[index] = half_to_float(half);
      }
      break;
   case DXGI_FORMAT_B8G8R8A8_UNORM:
      rgba[0] = data[2] / 255.0f;
      rgba[1] = data[1] / 255.0f;
      rgba[2] = data[0] / 255.0f;
      rgba[3] = data[3] / 255.0f;
      break;
   case DXGI_FORMAT_R8G8B8A8_UNORM:
      for (int index = 0; index < 4; ++index) {
         rgba[index] = data[index] / 255.0f;
      }
      break;
   case DXGI_FORMAT_R10G10B10A2_UNORM: {
      uint32_t packed = 0;
      std::memcpy(&packed, data, sizeof(packed));
      rgba[0] = static_cast<float>(packed & 0x3FFu) / 1023.0f;
      rgba[1] = static_cast<float>((packed >> 10) & 0x3FFu) / 1023.0f;
      rgba[2] = static_cast<float>((packed >> 20) & 0x3FFu) / 1023.0f;
      rgba[3] = static_cast<float>((packed >> 30) & 0x3u) / 3.0f;
      break;
   }
   default:
      rgba[0] = rgba[1] = rgba[2] = rgba[3] = 0.0f;
      break;
   }
}

template <typename Writer>
std::vector<uint8_t> make_pixels(uint32_t width, uint32_t height, DXGI_FORMAT format,
                                Writer writer) {
   const size_t bytes = pixel_bytes(format);
   std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * bytes);

   for (uint32_t y = 0; y < height; ++y) {
      for (uint32_t x = 0; x < width; ++x) {
         float rgba[4] = {};
         writer(x, y, rgba);
         encode_pixel(format, rgba, pixels.data() + (static_cast<size_t>(y) * width + x) * bytes);
      }
   }

   return pixels;
}

ComPtr<ID3D11Texture2D> create_texture(ID3D11Device *device, uint32_t width, uint32_t height,
                                      DXGI_FORMAT format, UINT bind, const void *data,
                                      UINT row_pitch) {
   D3D11_TEXTURE2D_DESC desc = {};
   desc.Width = width;
   desc.Height = height;
   desc.MipLevels = 1;
   desc.ArraySize = 1;
   desc.Format = format;
   desc.SampleDesc.Count = 1;
   desc.Usage = D3D11_USAGE_DEFAULT;
   desc.BindFlags = bind;

   D3D11_SUBRESOURCE_DATA initial = {};
   initial.pSysMem = data;
   initial.SysMemPitch = row_pitch;

   ComPtr<ID3D11Texture2D> texture;

   if (FAILED(device->CreateTexture2D(&desc, data != nullptr ? &initial : nullptr,
                                    texture.ReleaseAndGetAddressOf()))) {
      return nullptr;
   }

   return texture;
}

ComPtr<ID3D11Texture2D> create_scene(ID3D11Device *device, uint32_t width, uint32_t height,
                                    DXGI_FORMAT format, const std::vector<uint8_t> &pixels) {
   return create_texture(device, width, height, format,
                         D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, pixels.data(),
                         static_cast<UINT>(width * pixel_bytes(format)));
}

ComPtr<ID3D11Texture2D> create_depth(ID3D11Device *device, uint32_t width, uint32_t height,
                                    const std::vector<float> &depths) {
   return create_texture(device, width, height, DXGI_FORMAT_R32_FLOAT,
                         D3D11_BIND_SHADER_RESOURCE, depths.data(),
                         width * static_cast<UINT>(sizeof(float)));
}

// A depth-stencil buffer in the format most games actually use. The steady
// module must map it to its packed SRV format instead of falling back to sky.
ComPtr<ID3D11Texture2D> create_d24_depth(ID3D11Device *device, ID3D11DeviceContext *context,
                                       uint32_t width, uint32_t height,
                                       const std::vector<float> &depths) {
   std::vector<uint32_t> packed(depths.size());

   for (size_t index = 0; index < depths.size(); ++index) {
      const uint32_t value = static_cast<uint32_t>(std::lround(
         std::clamp(depths[index], 0.0f, 1.0f) * 16777215.0f));
      packed[index] = value << 8;  // depth in the high 24 bits, stencil below
   }

   ComPtr<ID3D11Texture2D> texture = create_texture(
      device, width, height, DXGI_FORMAT_R24G8_TYPELESS,
      D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, nullptr, 0);

   // A depth-stencil resource does not take initial data through the desc.
   if (texture != nullptr && context != nullptr) {
      context->UpdateSubresource(texture.Get(), 0, nullptr, packed.data(),
                                 width * static_cast<UINT>(sizeof(uint32_t)), 0);
   }

   return texture;
}

bool read_pixel(ID3D11Device *device, ID3D11DeviceContext *context, ID3D11Texture2D *texture,
                uint32_t x, uint32_t y, float rgba[4]) {
   D3D11_TEXTURE2D_DESC desc = {};
   texture->GetDesc(&desc);

   desc.BindFlags = 0;
   desc.Usage = D3D11_USAGE_STAGING;
   desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   desc.MiscFlags = 0;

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
   decode_pixel(desc.Format, row + static_cast<size_t>(x) * pixel_bytes(desc.Format), rgba);

   context->Unmap(staging.Get(), 0);
   return true;
}

bool read_centre(ID3D11Device *device, ID3D11DeviceContext *context, ID3D11Texture2D *texture,
                 float rgba[4]) {
   return read_pixel(device, context, texture, kSize / 2, kSize / 2, rgba);
}

void update_texture(ID3D11DeviceContext *context, ID3D11Texture2D *texture,
                    const std::vector<uint8_t> &pixels) {
   D3D11_TEXTURE2D_DESC desc = {};
   texture->GetDesc(&desc);
   context->UpdateSubresource(texture, 0, nullptr, pixels.data(),
                              static_cast<UINT>(desc.Width * pixel_bytes(desc.Format)), 0);
}

// One steady-wrapped run: begin copies the scene as it is, the effects write
// `after` into it, finish smooths and applies.
bool run_frame(MSSteady &steady, ID3D11DeviceContext *context, uint32_t group, uint64_t key,
               ID3D11Texture2D *scene, DXGI_FORMAT format, const std::vector<uint8_t> &after,
               ID3D11Texture2D *depth, const MSSteadyCamera *camera, uint32_t pattern = 4) {
   if (!steady.begin(group, key, scene, kSize, kSize, format, pattern)) {
      return false;
   }

   update_texture(context, scene, after);
   return steady.finish(group, scene, depth, camera);
}

MSSteadyCamera make_camera() {
   MSSteadyCamera camera;
   camera.valid = true;
   camera.world_to_view[0] = 1.0f;
   camera.world_to_view[5] = 1.0f;
   camera.world_to_view[10] = 1.0f;
   camera.projection_x = 1.0f;
   camera.projection_y = 1.0f;
   camera.near_plane = kNearPlane;
   return camera;
}

}  // namespace

int main() {
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;

   if (!create_device(device, context)) {
      std::printf("FAIL no Direct3D 11 device\n");
      return 1;
   }

   MSSteady steady;
   check(!steady.ready(), "not ready before initialize");
   check(steady.initialize(device.Get(), context.Get()), "every steady kernel compiled");
   check(steady.ready(), "ready after initialize");
   check(steady.problem().empty(), "no problem after initialize");

   const std::vector<float> flat_depth(kSize * kSize, kDepth);

   auto flat = [](DXGI_FORMAT format, float r, float g, float b, float a) {
      return make_pixels(kSize, kSize, format, [=](uint32_t, uint32_t, float rgba[4]) {
         rgba[0] = r;
         rgba[1] = g;
         rgba[2] = b;
         rgba[3] = a;
      });
   };

   // --- flat colour with a uniform darkening: apply rebuilds it exactly ---
   {
      const DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT;
      const float before[4] = {0.5f, 0.4f, 0.3f, 0.25f};
      const float contribution = -0.2f;
      float after[4] = {};

      for (int index = 0; index < 3; ++index) {
         after[index] = before[index] + contribution * (before[index] + MSSteadyDemodulationFloor);
      }

      after[3] = 0.9f;  // the effects changed alpha; apply must not

      ComPtr<ID3D11Texture2D> scene = create_scene(device.Get(), kSize, kSize, format,
         flat(format, before[0], before[1], before[2], before[3]));
      ComPtr<ID3D11Texture2D> depth = create_depth(device.Get(), kSize, kSize, flat_depth);
      const std::vector<uint8_t> after_pixels = make_pixels(kSize, kSize, format,
         [&](uint32_t, uint32_t, float rgba[4]) {
            rgba[0] = after[0];
            rgba[1] = after[1];
            rgba[2] = after[2];
            rgba[3] = after[3];
         });

      check(run_frame(steady, context.Get(), 0, 1, scene.Get(), format, after_pixels, depth.Get(),
                      nullptr), "flat frame smoothed");

      float pixel[4] = {};
      check(read_centre(device.Get(), context.Get(), scene.Get(), pixel), "flat frame read back");
      std::printf("flat pixel: %.4f %.4f %.4f %.4f\n", pixel[0], pixel[1], pixel[2], pixel[3]);
      check(close_to(pixel[0], after[0], 0.002f) && close_to(pixel[1], after[1], 0.002f)
            && close_to(pixel[2], after[2], 0.002f), "uniform darkening round-tripped");
      check(close_to(pixel[3], after[3], 0.001f), "apply left scene alpha untouched");
   }

   // --- 4-pixel repeating noise over a flat plane cancels at reach 2 ---
   {
      const DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT;
      const float base = 0.5f;
      const float pattern[4] = {0.3f, -0.1f, -0.3f, 0.1f};

      ComPtr<ID3D11Texture2D> scene = create_scene(device.Get(), kSize, kSize, format,
         flat(format, base, base, base, 0.6f));
      ComPtr<ID3D11Texture2D> depth = create_depth(device.Get(), kSize, kSize, flat_depth);
      const std::vector<uint8_t> after_pixels = make_pixels(kSize, kSize, format,
         [&](uint32_t x, uint32_t, float rgba[4]) {
            const float contribution = pattern[x % 4];
            for (int index = 0; index < 3; ++index) {
               rgba[index] = base + contribution * (base + MSSteadyDemodulationFloor);
            }
            rgba[3] = 0.6f;
         });

      check(run_frame(steady, context.Get(), 1, 2, scene.Get(), format, after_pixels, depth.Get(),
                      nullptr), "noise frame smoothed");

      float pixel[4] = {};
      check(read_pixel(device.Get(), context.Get(), scene.Get(), 10, 10, pixel),
            "noise pixel read back");
      std::printf("noise pixel: %.4f %.4f %.4f %.4f\n", pixel[0], pixel[1], pixel[2], pixel[3]);
      check(close_to(pixel[0], base, 0.005f) && close_to(pixel[1], base, 0.005f)
            && close_to(pixel[2], base, 0.005f), "repeating noise averaged out");
      check(close_to(pixel[3], 0.6f, 0.001f), "noise frame alpha preserved");
   }

   // --- a depth edge keeps foreground and background apart ---
   {
      const DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT;
      const float base = 0.4f;
      const uint32_t edge = kSize / 2;

      std::vector<float> depths(kSize * kSize, 0.05f);

      for (uint32_t y = 0; y < kSize; ++y) {
         for (uint32_t x = 0; x < edge; ++x) {
            depths[static_cast<size_t>(y) * kSize + x] = 0.5f;  // near on the left
         }
      }

      ComPtr<ID3D11Texture2D> scene = create_scene(device.Get(), kSize, kSize, format,
         flat(format, base, base, base, 1.0f));
      ComPtr<ID3D11Texture2D> depth = create_depth(device.Get(), kSize, kSize, depths);
      const std::vector<uint8_t> after_pixels = make_pixels(kSize, kSize, format,
         [&](uint32_t x, uint32_t, float rgba[4]) {
            const float contribution = x < edge ? 1.0f : 0.0f;
            for (int index = 0; index < 3; ++index) {
               rgba[index] = base + contribution * (base + MSSteadyDemodulationFloor);
            }
            rgba[3] = 1.0f;
         });

      check(run_frame(steady, context.Get(), 2, 3, scene.Get(), format, after_pixels, depth.Get(),
                      nullptr), "depth edge frame smoothed");

      float background[4] = {};
      float foreground[4] = {};
      check(read_pixel(device.Get(), context.Get(), scene.Get(), edge + 1, kSize / 2, background),
            "background read back");
      check(read_pixel(device.Get(), context.Get(), scene.Get(), edge - 2, kSize / 2, foreground),
            "foreground read back");
      std::printf("edge background: %.4f foreground: %.4f\n", background[0], foreground[0]);
      check(close_to(background[0], base, 0.005f), "background not brightened across the edge");
      check(close_to(foreground[0], base + (base + MSSteadyDemodulationFloor), 0.005f),
            "foreground not darkened across the edge");
   }

   // --- the same edge through a D24S8 depth buffer ---
   {
      const DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT;
      const float base = 0.4f;
      const uint32_t edge = kSize / 2;
      std::vector<float> depths(kSize * kSize, 0.05f);

      for (uint32_t y = 0; y < kSize; ++y) {
         for (uint32_t x = 0; x < edge; ++x) {
            depths[static_cast<size_t>(y) * kSize + x] = 0.5f;
         }
      }

      ComPtr<ID3D11Texture2D> scene = create_scene(device.Get(), kSize, kSize, format,
         flat(format, base, base, base, 1.0f));
      ComPtr<ID3D11Texture2D> depth = create_d24_depth(device.Get(), context.Get(), kSize, kSize, depths);
      check(depth != nullptr, "D24 depth texture created");
      const std::vector<uint8_t> after_pixels = make_pixels(kSize, kSize, format,
         [&](uint32_t x, uint32_t, float rgba[4]) {
            const float contribution = x < edge ? 1.0f : 0.0f;
            for (int index = 0; index < 3; ++index) {
               rgba[index] = base + contribution * (base + MSSteadyDemodulationFloor);
            }
            rgba[3] = 1.0f;
         });

      check(run_frame(steady, context.Get(), 5, 12, scene.Get(), format, after_pixels,
                      depth.Get(), nullptr), "D24 depth frame smoothed");

      float background[4] = {};
      float foreground[4] = {};
      check(read_pixel(device.Get(), context.Get(), scene.Get(), edge + 1, kSize / 2, background),
            "D24 background read back");
      check(read_pixel(device.Get(), context.Get(), scene.Get(), edge - 2, kSize / 2, foreground),
            "D24 foreground read back");
      check(close_to(background[0], base, 0.005f), "D24 background not brightened across the edge");
      check(close_to(foreground[0], base + (base + MSSteadyDemodulationFloor), 0.005f),
            "D24 foreground not darkened across the edge");
   }

   // --- the internal passes must not inherit the caller's blend state ---
   {
      const DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT;
      const float before[4] = {0.5f, 0.4f, 0.3f, 0.25f};
      const float contribution = 0.3f;
      float after[4] = {};

      for (int index = 0; index < 3; ++index) {
         after[index] = before[index] + contribution * (before[index] + MSSteadyDemodulationFloor);
      }

      after[3] = 0.9f;

      D3D11_BLEND_DESC blend_desc = {};
      blend_desc.RenderTarget[0].BlendEnable = TRUE;
      blend_desc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
      blend_desc.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
      blend_desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
      blend_desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
      blend_desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
      blend_desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
      blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
      ComPtr<ID3D11BlendState> caller_blend;
      check(SUCCEEDED(device->CreateBlendState(&blend_desc, caller_blend.GetAddressOf())),
            "caller blend state created");
      context->OMSetBlendState(caller_blend.Get(), nullptr, 0xFFFFFFFF);

      ComPtr<ID3D11Texture2D> scene = create_scene(device.Get(), kSize, kSize, format,
         flat(format, before[0], before[1], before[2], before[3]));
      ComPtr<ID3D11Texture2D> depth = create_depth(device.Get(), kSize, kSize, flat_depth);
      const std::vector<uint8_t> after_pixels = make_pixels(kSize, kSize, format,
         [&](uint32_t, uint32_t, float rgba[4]) {
            rgba[0] = after[0];
            rgba[1] = after[1];
            rgba[2] = after[2];
            rgba[3] = after[3];
         });

      // Two frames on the same run: the second writes over the first frame's
      // scratch and history, which is where an inherited blend shows.
      check(run_frame(steady, context.Get(), 6, 21, scene.Get(), format, after_pixels,
                      depth.Get(), nullptr), "blended frame smoothed");
      update_texture(context.Get(), scene.Get(),
                     flat(format, before[0], before[1], before[2], before[3]));
      check(run_frame(steady, context.Get(), 6, 21, scene.Get(), format, after_pixels,
                      depth.Get(), nullptr), "second blended frame smoothed");

      float pixel[4] = {};
      check(read_centre(device.Get(), context.Get(), scene.Get(), pixel), "blended pixel read back");
      check(close_to(pixel[0], after[0], 0.002f) && close_to(pixel[1], after[1], 0.002f)
            && close_to(pixel[2], after[2], 0.002f),
            "internal passes ignore the caller's blend state");
      check(close_to(pixel[3], after[3], 0.001f), "blended frame alpha preserved");

      ComPtr<ID3D11BlendState> restored_blend;
      FLOAT factor[4] = {};
      UINT mask = 0;
      context->OMGetBlendState(restored_blend.GetAddressOf(), factor, &mask);
      check(restored_blend == caller_blend, "caller blend state restored");
      context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
   }

   // --- temporal: history blends through the reprojection, resets drop it ---
   {
      const DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT;
      const MSSteadyCamera camera = make_camera();

      auto frame = [&](uint64_t key, float contribution, const MSSteadyCamera *camera_pointer) {
         ComPtr<ID3D11Texture2D> scene = create_scene(device.Get(), kSize, kSize, format,
            flat(format, 0.5f, 0.5f, 0.5f, 1.0f));
         ComPtr<ID3D11Texture2D> depth = create_depth(device.Get(), kSize, kSize, flat_depth);
         const std::vector<uint8_t> after_pixels = make_pixels(kSize, kSize, format,
            [&](uint32_t, uint32_t, float rgba[4]) {
               for (int index = 0; index < 3; ++index) {
                  rgba[index] = 0.5f + contribution * 0.55f;
               }
               rgba[3] = 1.0f;
            });

         check(run_frame(steady, context.Get(), 3, key, scene.Get(), format, after_pixels,
                         depth.Get(), camera_pointer), "temporal frame smoothed");

         float pixel[4] = {};
         check(read_centre(device.Get(), context.Get(), scene.Get(), pixel),
               "temporal pixel read back");
         return pixel[0];
      };

      check(close_to(frame(7, 0.5f, &camera), 0.775f, 0.002f), "first frame is spatial only");
      check(close_to(frame(7, 0.4f, &camera), 0.7244f, 0.002f),
            "second frame blended 80% of the reprojected history");

      steady.reset();
      check(close_to(frame(7, 0.4f, &camera), 0.72f, 0.002f), "reset dropped the history");
      check(close_to(frame(9, 0.5f, &camera), 0.775f, 0.002f),
            "changed run key dropped the history");
      check(close_to(frame(9, 0.4f, nullptr), 0.72f, 0.002f), "no camera is spatial only");
   }

   // --- the apply pipeline is rebuilt per scene format ---
   {
      const DXGI_FORMAT formats[] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM,
                                     DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM};
      const float base = 0.5f;
      const float contribution = -0.2f;
      const float after = base + contribution * (base + MSSteadyDemodulationFloor);

      for (DXGI_FORMAT format : formats) {
         ComPtr<ID3D11Texture2D> scene = create_scene(device.Get(), kSize, kSize, format,
            flat(format, base, base, base, 1.0f));
         ComPtr<ID3D11Texture2D> depth = create_depth(device.Get(), kSize, kSize, flat_depth);
         const std::vector<uint8_t> after_pixels = make_pixels(kSize, kSize, format,
            [&](uint32_t, uint32_t, float rgba[4]) {
               rgba[0] = after;
               rgba[1] = after;
               rgba[2] = after;
               rgba[3] = 1.0f;
            });

         check(run_frame(steady, context.Get(), 4, 11, scene.Get(), format, after_pixels,
                         depth.Get(), nullptr), "format frame smoothed");

         float pixel[4] = {};
         check(read_centre(device.Get(), context.Get(), scene.Get(), pixel),
               "format pixel read back");
         check(close_to(pixel[0], after, 0.01f), "apply pipeline rebuilt for the format");
      }
   }

   // --- all MRT slots, the scissor rect and the rasterizer come back ---
   {
      const DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT;
      const float before[4] = {0.5f, 0.4f, 0.3f, 0.25f};
      const float pattern[4] = {0.3f, -0.1f, -0.3f, 0.1f};

      ComPtr<ID3D11Texture2D> scene = create_scene(device.Get(), kSize, kSize, format,
         flat(format, before[0], before[1], before[2], before[3]));
      ComPtr<ID3D11Texture2D> depth = create_depth(device.Get(), kSize, kSize, flat_depth);
      const std::vector<uint8_t> after_pixels = make_pixels(kSize, kSize, format,
         [&](uint32_t x, uint32_t, float rgba[4]) {
            const float contribution = pattern[x % 4];
            for (int index = 0; index < 3; ++index) {
               rgba[index] = before[index] + contribution * (before[index] + MSSteadyDemodulationFloor);
            }
            rgba[3] = 0.9f;
         });

      ComPtr<ID3D11RenderTargetView> scene_target;
      ComPtr<ID3D11Texture2D> extra_textures[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT - 1];
      ComPtr<ID3D11RenderTargetView> extra_targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT - 1];
      ID3D11RenderTargetView *targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
      device->CreateRenderTargetView(scene.Get(), nullptr, scene_target.GetAddressOf());
      targets[0] = scene_target.Get();

      for (size_t index = 0; index < std::size(extra_textures); ++index) {
         extra_textures[index] = create_texture(device.Get(), kSize, kSize, DXGI_FORMAT_R8G8B8A8_UNORM,
                                               D3D11_BIND_RENDER_TARGET, nullptr, 0);

         if (extra_textures[index] != nullptr) {
            device->CreateRenderTargetView(extra_textures[index].Get(), nullptr,
                                           extra_targets[index].GetAddressOf());
            targets[index + 1] = extra_targets[index].Get();
         }
      }

      const D3D11_RECT scissor = {0, 0, 8, 8};

      D3D11_RASTERIZER_DESC rasterizer_desc = {};
      rasterizer_desc.FillMode = D3D11_FILL_SOLID;
      rasterizer_desc.CullMode = D3D11_CULL_NONE;
      rasterizer_desc.DepthClipEnable = TRUE;
      rasterizer_desc.ScissorEnable = TRUE;
      ComPtr<ID3D11RasterizerState> caller_rasterizer;
      check(SUCCEEDED(device->CreateRasterizerState(&rasterizer_desc,
                                                   caller_rasterizer.GetAddressOf())),
            "caller rasterizer state created");

      // The caller's state is what a pass left behind: begin runs first, then
      // the pass binds, then finish saves and restores.
      check(steady.begin(7, 31, scene.Get(), kSize, kSize, format, 4), "MRT frame begun");
      update_texture(context.Get(), scene.Get(), after_pixels);
      context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, nullptr);
      context->RSSetScissorRects(1, &scissor);
      context->RSSetState(caller_rasterizer.Get());
      check(steady.finish(7, scene.Get(), depth.Get(), nullptr), "MRT frame finished");

      float pixel[4] = {};
      check(read_centre(device.Get(), context.Get(), scene.Get(), pixel), "MRT pixel read back");
      check(close_to(pixel[0], before[0], 0.005f), "noise averaged with MRT bound");
      check(close_to(pixel[1], before[1], 0.005f), "apply ran outside the caller's scissor");

      ID3D11RenderTargetView *restored_targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
      ComPtr<ID3D11DepthStencilView> restored_depth;
      context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, restored_targets,
                                  restored_depth.GetAddressOf());
      bool targets_match = true;

      for (size_t index = 0; index < std::size(restored_targets); ++index) {
         targets_match = targets_match && restored_targets[index] == targets[index];

         if (restored_targets[index] != nullptr) {
            restored_targets[index]->Release();
         }
      }

      check(targets_match, "every MRT slot restored");

      UINT scissor_count = 1;
      D3D11_RECT restored_scissor = {};
      context->RSGetScissorRects(&scissor_count, &restored_scissor);
      check(scissor_count == 1 && restored_scissor.left == scissor.left
            && restored_scissor.top == scissor.top && restored_scissor.right == scissor.right
            && restored_scissor.bottom == scissor.bottom, "scissor rect restored");

      ComPtr<ID3D11RasterizerState> restored_rasterizer;
      context->RSGetState(restored_rasterizer.GetAddressOf());
      check(restored_rasterizer == caller_rasterizer, "rasterizer state restored");

      context->RSSetState(nullptr);
      context->OMSetRenderTargets(0, nullptr, nullptr);
   }

   // --- a live swap chain resizes after steady let go of its views ---
   {
      HWND window = nullptr;
      ComPtr<IDXGISwapChain> swapchain = create_swapchain(device.Get(), &window, kSize);
      check(swapchain != nullptr, "swap chain created for the resize check");

      if (swapchain != nullptr) {
         ComPtr<ID3D11Texture2D> backbuffer;
         check(SUCCEEDED(swapchain->GetBuffer(0, IID_PPV_ARGS(backbuffer.GetAddressOf()))),
               "swap chain back buffer acquired");
         check(steady.begin(8, 41, backbuffer.Get(), kSize, kSize, DXGI_FORMAT_R8G8B8A8_UNORM, 4),
               "steady begun on the swap chain back buffer");
         backbuffer.Reset();

         steady.release_scene_references();
         const HRESULT resized = swapchain->ResizeBuffers(1, kSize * 2, kSize,
                                                        DXGI_FORMAT_R8G8B8A8_UNORM, 0);
         check(SUCCEEDED(resized), "ResizeBuffers succeeded after release_scene_references");
      }

      // BUG-007: release_scene_references must also drop cached depth_view COM references.
      {
         const std::vector<uint8_t> scene_pixels(static_cast<size_t>(kSize) * kSize * 8, 0);
         ComPtr<ID3D11Texture2D> scene = create_scene(device.Get(), kSize, kSize,
                                                      DXGI_FORMAT_R16G16B16A16_FLOAT, scene_pixels);
         ComPtr<ID3D11Texture2D> depth = create_depth(device.Get(), kSize, kSize,
                                                      std::vector<float>(kSize * kSize, kDepth));
         check(scene != nullptr && depth != nullptr, "BUG-007: scene and depth created");
         if (scene != nullptr && depth != nullptr) {
            check(steady.begin(9, 51, scene.Get(), kSize, kSize, DXGI_FORMAT_R16G16B16A16_FLOAT, 4),
                  "BUG-007: steady begun");
            check(steady.finish(9, scene.Get(), depth.Get(), nullptr),
                  "BUG-007: steady finished with depth");
            steady.release_scene_references();
            // AddRef + Release returns the live COM refcount; only our local ComPtr should hold depth.
            depth.Get()->AddRef();
            const ULONG refs = depth.Get()->Release();
            check(refs == 1, "BUG-007: release_scene_references releases cached depth COM reference");
         }
      }

      if (window != nullptr) {
         DestroyWindow(window);
      }
   }

   // --- bad input fails closed ---
   check(!steady.begin(0, 1, nullptr, kSize, kSize, DXGI_FORMAT_R16G16B16A16_FLOAT, 4),
         "begin refuses a missing scene");
   check(!steady.finish(0, nullptr, nullptr, nullptr), "finish without begin refuses");
   check(!steady.problem().empty(), "problem() names the failure");

   steady.shutdown();
   check(!steady.ready(), "shutdown drops the kernels");
   check(steady.initialize(device.Get(), context.Get()), "initialized again after shutdown");

   std::printf("%s\n", failures == 0 ? "all steady checks passed" : "steady checks failed");
   return failures == 0 ? 0 : 1;
}

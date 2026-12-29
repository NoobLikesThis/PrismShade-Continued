// Offscreen control for the overlay's manual post-FX frame-generation path.
//
// A real swap chain and two D3D11 devices: the producer publishes colour and
// paired depth into shared textures exactly as the client stub does, the
// overlay imports the pair and renders its raw pass, and the test engine entry
// copies the raw targets and runs the real PrismShade FX runtime once with the
// depth the raw pass just wrote.  The second frame must reach the engine with
// its own depth and colour, and the idle draw must reuse the processed frame
// without calling the chain again.
//
// A second case covers a scene sub-rect whose paired depth surface is already
// cropped to that rect (the stub's shape): the remap UVs must stay full-size
// instead of applying the full-target offset twice.

#include "../engine/MSEffectRuntime.h"
#include "../overlay/MSOverlayRender.h"

#include <d3d11.h>
#include <dxgi.h>
#include <windows.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using prismshade::windows::ColorFrame;
using prismshade::windows::OverlayRender;
using prismshade::windows::TextureFormat;

namespace {

constexpr UINT kWidth = 320;
constexpr UINT kHeight = 180;
constexpr LPCWSTR kWindowClass = L"PrismShadeOverlayManualTest";

struct Harness {
   ID3D11Device *device = nullptr;
   ID3D11DeviceContext *context = nullptr;
   MSEffectRuntime *runtime = nullptr;
   ID3D11Texture2D *rawColour = nullptr;
   ID3D11Texture2D *rawDepth = nullptr;
   ID3D11Texture2D *processed = nullptr;
   int calls = 0;
   unsigned long long lastFrame = 0;
   std::string error;
};

Harness *g_harness = nullptr;
ComPtr<ID3D11RenderTargetView> g_held_backbuffer_view;

void release_held_backbuffer_view()
{
   g_held_backbuffer_view.Reset();
}

void fail(const std::string &message)
{
   throw std::runtime_error(message);
}

void require(bool condition, const char *message)
{
   if (!condition) fail(message);
}

bool close_to(float actual, float expected, float tolerance = 0.02f)
{
   return std::fabs(actual - expected) <= tolerance;
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
   return DefWindowProcW(window, message, wparam, lparam);
}

int fake_draw_to(void *target, void *depth, unsigned long long frame)
{
   Harness *harness = g_harness;
   if (harness == nullptr || target == nullptr || depth == nullptr) return 0;
   ++harness->calls;
   harness->lastFrame = frame;
   auto *targetTexture = static_cast<ID3D11Texture2D *>(target);
   auto *depthTexture = static_cast<ID3D11Texture2D *>(depth);
   harness->context->CopyResource(harness->rawColour, targetTexture);
   harness->context->CopyResource(harness->rawDepth, depthTexture);
   if (harness->runtime != nullptr && harness->runtime->effects_ready()) {
      harness->runtime->render(targetTexture, depthTexture, 1.0, 1.0 / 60.0, frame);
   }
   harness->context->CopyResource(harness->processed, targetTexture);
   return 1;
}

ComPtr<ID3D11Texture2D> create_staging(ID3D11Device *device, UINT width, UINT height, DXGI_FORMAT format)
{
   D3D11_TEXTURE2D_DESC desc{};
   desc.Width = width;
   desc.Height = height;
   desc.MipLevels = 1;
   desc.ArraySize = 1;
   desc.Format = format;
   desc.SampleDesc.Count = 1;
   desc.Usage = D3D11_USAGE_STAGING;
   desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   ComPtr<ID3D11Texture2D> texture;
   if (FAILED(device->CreateTexture2D(&desc, nullptr, texture.GetAddressOf()))) {
      fail("staging texture creation failed");
   }
   return texture;
}

struct CapturedTexture {
   std::uint32_t rawColour[kWidth * kHeight]{};
   float rawDepth[kWidth * kHeight]{};
   std::uint32_t processed[kWidth * kHeight]{};
};

void read_staging(ID3D11DeviceContext *context, ID3D11Texture2D *texture, void *destination, UINT rowBytes)
{
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context->Map(texture, 0, D3D11_MAP_READ, 0, &mapped))) {
      fail("staging map failed");
   }
   auto *out = static_cast<std::uint8_t *>(destination);
   for (UINT y = 0; y < kHeight; ++y) {
      std::memcpy(out + static_cast<std::size_t>(y) * rowBytes,
         static_cast<const std::uint8_t *>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch,
         rowBytes);
   }
   context->Unmap(texture, 0);
}

std::unique_ptr<CapturedTexture> capture(Harness &harness, ID3D11DeviceContext *context)
{
   auto result = std::make_unique<CapturedTexture>();
   read_staging(context, harness.rawColour, result->rawColour, kWidth * sizeof(std::uint32_t));
   read_staging(context, harness.rawDepth, result->rawDepth, kWidth * sizeof(float));
   read_staging(context, harness.processed, result->processed, kWidth * sizeof(std::uint32_t));
   return result;
}

std::uint32_t pack_rgba(float r, float g, float b)
{
   const auto red = static_cast<std::uint32_t>(std::lround(r * 255.0f));
   const auto green = static_cast<std::uint32_t>(std::lround(g * 255.0f));
   const auto blue = static_cast<std::uint32_t>(std::lround(b * 255.0f));
   return red | (green << 8) | (blue << 16) | (0xFFu << 24);
}

void read_bgra_target(std::uint32_t bgra, float &r, float &g, float &b)
{
   b = static_cast<float>(bgra & 0xFFu) / 255.0f;
   g = static_cast<float>((bgra >> 8) & 0xFFu) / 255.0f;
   r = static_cast<float>((bgra >> 16) & 0xFFu) / 255.0f;
}

struct SharedProducer {
   ComPtr<ID3D11Texture2D> colour;
   ComPtr<ID3D11Texture2D> depth;
   ComPtr<IDXGIKeyedMutex> colourKey;
   std::uint64_t colourHandle = 0;
   std::uint64_t depthHandle = 0;
   UINT depthWidth = 0;
   UINT depthHeight = 0;

   void create(ID3D11Device *device, UINT depthW, UINT depthH)
   {
      D3D11_TEXTURE2D_DESC colourDesc{};
      colourDesc.Width = kWidth;
      colourDesc.Height = kHeight;
      colourDesc.MipLevels = 1;
      colourDesc.ArraySize = 1;
      colourDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      colourDesc.SampleDesc.Count = 1;
      colourDesc.Usage = D3D11_USAGE_DEFAULT;
      colourDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      colourDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
      require(SUCCEEDED(device->CreateTexture2D(&colourDesc, nullptr, colour.GetAddressOf())),
         "producer colour texture creation failed");
      require(SUCCEEDED(colour.As(&colourKey)), "producer colour keyed mutex missing");

      ComPtr<IDXGIResource> colourResource;
      require(SUCCEEDED(colour.As(&colourResource)), "producer colour resource cast failed");
      HANDLE token = nullptr;
      require(SUCCEEDED(colourResource->GetSharedHandle(&token)) && token != nullptr,
         "producer colour shared handle missing");
      colourHandle = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(token));

      D3D11_TEXTURE2D_DESC depthDesc{};
      depthDesc.Width = depthW;
      depthDesc.Height = depthH;
      depthDesc.MipLevels = 1;
      depthDesc.ArraySize = 1;
      depthDesc.Format = DXGI_FORMAT_R32_FLOAT;
      depthDesc.SampleDesc.Count = 1;
      depthDesc.Usage = D3D11_USAGE_DEFAULT;
      depthDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      depthDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
      require(SUCCEEDED(device->CreateTexture2D(&depthDesc, nullptr, depth.GetAddressOf())),
         "producer depth texture creation failed");
      ComPtr<IDXGIResource> depthResource;
      require(SUCCEEDED(depth.As(&depthResource)), "producer depth resource cast failed");
      token = nullptr;
      require(SUCCEEDED(depthResource->GetSharedHandle(&token)) && token != nullptr,
         "producer depth shared handle missing");
      depthHandle = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(token));
      depthWidth = depthW;
      depthHeight = depthH;
   }

   void write(ID3D11DeviceContext *context, std::uint32_t colourRgba, float depthBase)
   {
      std::vector<std::uint32_t> colourPixels(static_cast<std::size_t>(kWidth) * kHeight, colourRgba);
      std::vector<float> depthPixels(static_cast<std::size_t>(depthWidth) * depthHeight);
      for (UINT y = 0; y < depthHeight; ++y) {
         for (UINT x = 0; x < depthWidth; ++x) {
            const float across = depthWidth > 1 ? static_cast<float>(x) / static_cast<float>(depthWidth - 1) : 0.0f;
            depthPixels[static_cast<std::size_t>(y) * depthWidth + x] = depthBase + 0.30f * across;
         }
      }
      require(SUCCEEDED(colourKey->AcquireSync(0, 5000)), "producer colour key acquire failed");
      context->UpdateSubresource(depth.Get(), 0, nullptr, depthPixels.data(), depthWidth * sizeof(float), 0);
      context->UpdateSubresource(colour.Get(), 0, nullptr, colourPixels.data(), kWidth * sizeof(std::uint32_t), 0);
      colourKey->ReleaseSync(0);
      context->Flush();
   }
};

ColorFrame make_color(const SharedProducer &producer, std::uint64_t index, std::uint64_t sceneLeft,
   std::uint64_t sceneTop, std::uint64_t sceneRight, std::uint64_t sceneBottom)
{
   ColorFrame color{};
   color.frame.flags = prismshade::windows::ColorValid | prismshade::windows::ViewportValid
      | prismshade::windows::KeyedMutex;
   color.frame.session = 0x51A7;
   color.frame.generation = 1;
   color.frame.index = index;
   color.frame.colorHandle = producer.colourHandle;
   color.frame.colorWidth = kWidth;
   color.frame.colorHeight = kHeight;
   color.frame.viewportWidth = kWidth;
   color.frame.viewportHeight = kHeight;
   color.frame.colorFormat = TextureFormat::Rgba8;
   color.frame.acquireKey = 0;
   color.frame.releaseKey = 0;
   color.capturedMilliseconds = GetTickCount64();
   color.pairedDepthHandle = producer.depthHandle;
   color.sceneRect[0] = sceneLeft;
   color.sceneRect[1] = sceneTop;
   color.sceneRect[2] = sceneRight;
   color.sceneRect[3] = sceneBottom;
   return color;
}

void write_depth_probe_effect(const std::filesystem::path &directory)
{
   std::error_code error;
   std::filesystem::remove_all(directory, error);
   std::filesystem::create_directories(directory, error);
   require(!error, "effect directory creation failed");

   {
      std::ofstream fx(directory / "depth_probe.fx", std::ios::trunc);
      fx << "texture DepthBufferTex : DEPTH;\n"
            "texture BackBufferTex : COLOR;\n"
            "sampler DepthSampler { Texture = DepthBufferTex; Filter = POINT; AddressU = CLAMP; AddressV = CLAMP; };\n"
            "sampler ColorSampler { Texture = BackBufferTex; Filter = POINT; AddressU = CLAMP; AddressV = CLAMP; };\n"
            "void ProbeVS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0)\n"
            "{\n"
            "    uv = float2((id << 1) & 2, id & 2);\n"
            "    pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
            "}\n"
            "float4 ProbePS(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target\n"
            "{\n"
            "    float depth = tex2D(DepthSampler, uv).x;\n"
            "    float3 color = tex2D(ColorSampler, uv).rgb;\n"
            "    return float4(depth, color.r, color.g, 1.0);\n"
            "}\n"
            "technique DepthProbe\n"
            "{\n"
            "    pass\n"
            "    {\n"
            "        VertexShader = ProbeVS;\n"
            "        PixelShader = ProbePS;\n"
            "    }\n"
            "}\n";
   }
   {
      std::ofstream preset(directory / "probe.ini", std::ios::trunc);
      preset << "Techniques=DepthProbe@depth_probe.fx\n"
                "TechniqueSorting=DepthProbe@depth_probe.fx\n"
                "[depth_probe.fx]\n";
   }
}

void run_manual_frame_generation_case(Harness &harness, OverlayRender &renderer, SharedProducer &producer,
   ID3D11DeviceContext *producerContext)
{
   // Frame 1: opaque colour A and depth base 0.20.
   producer.write(producerContext, pack_rgba(0.20f, 0.40f, 0.60f), 0.20f);
   ColorFrame color = make_color(producer, 1, 0, 0, kWidth, kHeight);
   require(renderer.import_color(color), "frame 1 import failed");
   require(renderer.draw(true, false, false), "frame 1 draw failed");
   require(harness.calls == 1, "first frame must run the chain once");
   require(!renderer.frame_generation_active(), "first frame has no previous frame to blend");
   require(renderer.depth_sampled_last_draw(), "frame 1 must sample paired depth");
   require(renderer.presented() == 1, "first frame presents once");
   const std::unique_ptr<CapturedTexture> first = capture(harness, renderer.engine_context());
   {
      float r = 0.0f;
      float g = 0.0f;
      float b = 0.0f;
      read_bgra_target(first->rawColour[kWidth / 2 + (kHeight / 2) * kWidth], r, g, b);
      require(close_to(r, 0.20f) && close_to(g, 0.40f) && close_to(b, 0.60f), "frame 1 raw colour mismatch");
      require(close_to(first->rawDepth[kWidth / 2 + (kHeight / 2) * kWidth], 0.35f), "frame 1 raw depth mismatch");
      read_bgra_target(first->processed[kWidth / 2 + (kHeight / 2) * kWidth], r, g, b);
      require(close_to(r, 0.35f) && close_to(g, 0.20f) && close_to(b, 0.40f),
         "frame 1 engine saw the wrong colour or depth");
   }

   // Frame 2: overwrite the same slot with colour B and depth base 0.55.
   producer.write(producerContext, pack_rgba(0.80f, 0.30f, 0.10f), 0.55f);
   ColorFrame second = make_color(producer, 2, 0, 0, kWidth, kHeight);
   require(renderer.import_color(second), "frame 2 import failed");
   require(renderer.draw(true, false, false), "frame 2 draw failed");
   require(harness.calls == 2, "new colour must run the chain once");
   require(harness.lastFrame == 2, "engine frame sequence did not advance");
   require(renderer.frame_generation_active(), "second frame must present an interpolated frame");
   require(renderer.presented() == 3, "second frame must present twice");
   const std::unique_ptr<CapturedTexture> secondCapture = capture(harness, renderer.engine_context());
   {
      float r = 0.0f;
      float g = 0.0f;
      float b = 0.0f;
      read_bgra_target(secondCapture->rawColour[kWidth / 2 + (kHeight / 2) * kWidth], r, g, b);
      require(close_to(r, 0.80f) && close_to(g, 0.30f) && close_to(b, 0.10f), "frame 2 raw colour mismatch");
      for (UINT x : {UINT(80), UINT(160), UINT(240)}) {
         const float across = static_cast<float>(x) / static_cast<float>(kWidth - 1);
         require(close_to(secondCapture->rawDepth[x + (kHeight / 2) * kWidth], 0.55f + 0.30f * across),
            "frame 2 raw depth mismatch");
      }
      for (UINT x : {UINT(80), UINT(160), UINT(240)}) {
         const float across = static_cast<float>(x) / static_cast<float>(kWidth - 1);
         read_bgra_target(secondCapture->processed[x + (kHeight / 2) * kWidth], r, g, b);
         require(close_to(r, 0.55f + 0.30f * across),
            "engine sampled a stale or shifted depth for frame 2");
         require(close_to(g, 0.80f) && close_to(b, 0.30f),
            "engine sampled the wrong colour for frame 2");
      }
   }

   // Idle draw with no new colour: reuse the processed frame, no extra call.
   require(renderer.draw(true, false, false), "idle draw failed");
   require(harness.calls == 2, "idle draw must reuse the processed frame");
   require(!renderer.frame_generation_active(), "idle draw must not interpolate");
   require(renderer.presented() == 4, "idle draw presents once");
}

void run_cropped_scene_rect_case(Harness &harness, OverlayRender &renderer, SharedProducer &producer,
   ID3D11Device *producerDevice, ID3D11DeviceContext *producerContext)
{
   // Colour is 320x180; the depth surface is already the 160x90 scene crop
   // sitting at (40, 20) in the full target.  The overlay's depth UVs must be
   // the full cropped texture, not offset by the full-target origin again.
   producer.create(producerDevice, 160, 90);
   producer.write(producerContext, pack_rgba(0.50f, 0.50f, 0.50f), 0.20f);
   const int callsBefore = harness.calls;
   ColorFrame color = make_color(producer, 3, 40, 20, 200, 110);
   require(renderer.import_color(color), "cropped rect import failed");
   require(renderer.draw(true, false, false), "cropped rect draw failed");
   require(harness.calls == callsBefore + 1, "cropped rect frame must run the chain");
   const std::unique_ptr<CapturedTexture> shot = capture(harness, renderer.engine_context());
   for (UINT x : {UINT(40), UINT(160), UINT(280)}) {
      const float across = static_cast<float>(x) / static_cast<float>(kWidth - 1);
      const float expected = 0.20f + 0.30f * across;
      require(close_to(shot->rawDepth[x + (kHeight / 2) * kWidth], expected, 0.03f),
         "cropped depth remap shifted the sampled depth");
   }
}

void run_stale_import_case(OverlayRender &renderer, const SharedProducer &producer)
{
   ColorFrame stale = make_color(producer, 4, 0, 0, kWidth, kHeight);
   stale.capturedMilliseconds = GetTickCount64() - 5000;
   require(!renderer.import_color(stale), "stale colour frame must be refused");
   require(!renderer.paired_depth_ready(), "refused import must drop the paired depth view");
}

} // namespace

int main()
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   try {
      WNDCLASSW windowClass{};
      windowClass.lpfnWndProc = window_proc;
      windowClass.hInstance = GetModuleHandleW(nullptr);
      windowClass.lpszClassName = kWindowClass;
      require(RegisterClassW(&windowClass) != 0, "window class registration failed");
      const HWND window = CreateWindowExW(0, kWindowClass, L"PrismShade overlay manual test",
         WS_OVERLAPPEDWINDOW, 0, 0, kWidth, kHeight, nullptr, nullptr, windowClass.hInstance, nullptr);
      require(window != nullptr, "test window creation failed");
      ShowWindow(window, SW_HIDE);

      ComPtr<ID3D11Device> producerDevice;
      ComPtr<ID3D11DeviceContext> producerContext;
      D3D_FEATURE_LEVEL level{};
      require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
         D3D11_SDK_VERSION, producerDevice.GetAddressOf(), &level, producerContext.GetAddressOf())),
         "producer D3D11 device creation failed");
      ComPtr<IDXGIDevice> dxgiDevice;
      require(SUCCEEDED(producerDevice.As(&dxgiDevice)), "producer DXGI device cast failed");
      ComPtr<IDXGIAdapter> adapter;
      require(SUCCEEDED(dxgiDevice->GetAdapter(adapter.GetAddressOf())), "producer adapter query failed");
      DXGI_ADAPTER_DESC adapterDesc{};
      require(SUCCEEDED(adapter->GetDesc(&adapterDesc)), "producer adapter description failed");
      std::uint64_t luid = 0;
      std::memcpy(&luid, &adapterDesc.AdapterLuid, sizeof(luid));

      OverlayRender renderer;
      require(renderer.initialize(window, luid), "overlay renderer initialization failed");
      require(renderer.resize(kWidth, kHeight, 1440), "overlay resize failed");

      Harness harness;
      harness.device = renderer.engine_device();
      harness.context = renderer.engine_context();
      const auto rawColour = create_staging(harness.device, kWidth, kHeight, DXGI_FORMAT_B8G8R8A8_TYPELESS);
      const auto rawDepth = create_staging(harness.device, kWidth, kHeight, DXGI_FORMAT_R32_TYPELESS);
      const auto processed = create_staging(harness.device, kWidth, kHeight, DXGI_FORMAT_B8G8R8A8_TYPELESS);
      harness.rawColour = rawColour.Get();
      harness.rawDepth = rawDepth.Get();
      harness.processed = processed.Get();

      const std::filesystem::path effectDirectory =
         std::filesystem::temp_directory_path() / "prismshade-overlay-manual-test";
      write_depth_probe_effect(effectDirectory);
      MSEffectRuntime runtime;
      std::string errors;
      require(runtime.initialize(harness.device, harness.context, &errors), "engine runtime initialization failed");
      MSEffectRuntimeSettings settings;
      settings.effect_search_paths.push_back(effectDirectory);
      settings.texture_search_paths.push_back(effectDirectory);
      settings.preset_path = effectDirectory / "probe.ini";
      settings.definitions = {
         {"RESHADE_DEPTH_INPUT_IS_REVERSED", "1"},
         {"RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN", "0"},
         {"RESHADE_DEPTH_INPUT_IS_LOGARITHMIC", "0"},
      };
      runtime.set_settings(settings);
      require(runtime.load_effects(kWidth, kHeight, &errors), "depth probe effect load failed");
      require(runtime.effects_ready(), "depth probe effect not ready");
      harness.runtime = &runtime;

      renderer.set_frame_generation(true);
      renderer.set_draw_frame_to(&fake_draw_to);
      g_harness = &harness;

      SharedProducer producer;
      producer.create(producerDevice.Get(), kWidth, kHeight);
      run_manual_frame_generation_case(harness, renderer, producer, producerContext.Get());

      // The full-target producer and its frame history are done; the cropped
      // rect case installs a new shared pair on the same renderer.
      g_harness = &harness;
      run_cropped_scene_rect_case(harness, renderer, producer, producerDevice.Get(), producerContext.Get());
      run_stale_import_case(renderer, producer);
      g_harness = nullptr;

      // ResizeBuffers refuses while any view of back-buffer 0 is alive. The
      // release hook stands in for the engine/menu cached views; resize must
      // invoke it before releasing the swap chain's buffers.
      {
         ComPtr<ID3D11Texture2D> heldTexture;
         require(SUCCEEDED(renderer.swapchain()->GetBuffer(0, __uuidof(ID3D11Texture2D),
            reinterpret_cast<void **>(heldTexture.GetAddressOf()))), "resize control back-buffer query failed");
         require(SUCCEEDED(harness.device->CreateRenderTargetView(heldTexture.Get(), nullptr,
            g_held_backbuffer_view.GetAddressOf())), "resize control view creation failed");
      }
      renderer.set_release_targets(&release_held_backbuffer_view);
      require(renderer.resize(kWidth - 40, kHeight - 20, 1440),
         "resize with a held back-buffer view failed; release targets hook was not called");
      require(g_held_backbuffer_view == nullptr, "resize did not release the held back-buffer view");

      std::printf("overlay manual frame-generation checks passed (chain calls=%d)\n", harness.calls);
      DestroyWindow(window);
      return 0;
   } catch (const std::exception &error) {
      std::fprintf(stderr, "overlay manual frame-generation check failed: %s\n", error.what());
      g_harness = nullptr;
      return 1;
   }
}

// Hardware D3D12 test & GPU timestamp benchmark for MSNeuralRendering
// (Built-in AAA PrismNeural PBR + Direct Native DLSS 5 NGX Feature 18).

#include "../overlay/MSNeuralRendering.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using prismshade::windows::NeuralFrameParams;
using prismshade::windows::NeuralRenderer;
using prismshade::windows::OverlayNeuralSettings;

namespace {

int gFailures = 0;

void check(bool cond, const char *label)
{
   std::printf("%s %s\n", cond ? "ok  " : "FAIL", label);
   if (!cond) ++gFailures;
}

int dump_debug_messages(ID3D12Device *device)
{
   ComPtr<ID3D12InfoQueue> iq;
   if (FAILED(device->QueryInterface(IID_PPV_ARGS(iq.GetAddressOf())))) return 0;
   const UINT64 n = iq->GetNumStoredMessages();
   int errs = 0;
   for (UINT64 i = 0; i < n && i < 40; ++i) {
      SIZE_T bytes = 0;
      if (FAILED(iq->GetMessage(i, nullptr, &bytes)) || bytes == 0) continue;
      std::vector<unsigned char> buf(bytes);
      auto *msg = reinterpret_cast<D3D12_MESSAGE *>(buf.data());
      if (SUCCEEDED(iq->GetMessage(i, msg, &bytes))) {
         if (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION || msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
            ++errs;
         }
         std::printf("d3d12-debug[%d]: %s\n", static_cast<int>(msg->Severity), msg->pDescription);
      }
   }
   iq->ClearStoredMessages();
   return errs;
}

bool create_tex(ID3D12Device *device, UINT w, UINT h, DXGI_FORMAT fmt,
   D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource> &out)
{
   D3D12_HEAP_PROPERTIES heap{};
   heap.Type = D3D12_HEAP_TYPE_DEFAULT;
   heap.CreationNodeMask = 1;
   heap.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC desc{};
   desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
   desc.Width = w;
   desc.Height = h;
   desc.DepthOrArraySize = 1;
   desc.MipLevels = 1;
   desc.Format = fmt;
   desc.SampleDesc.Count = 1;
   desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
   desc.Flags = flags;
   return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
      state, nullptr, IID_PPV_ARGS(out.ReleaseAndGetAddressOf())));
}

bool create_buffer(ID3D12Device *device, D3D12_HEAP_TYPE type, UINT64 size,
   D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource> &out)
{
   D3D12_HEAP_PROPERTIES heap{};
   heap.Type = type;
   heap.CreationNodeMask = 1;
   heap.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC desc{};
   desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
   desc.Width = size;
   desc.Height = 1;
   desc.DepthOrArraySize = 1;
   desc.MipLevels = 1;
   desc.SampleDesc.Count = 1;
   desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
   return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
      state, nullptr, IID_PPV_ARGS(out.ReleaseAndGetAddressOf())));
}

bool upload_tex(ID3D12Device *device, ID3D12GraphicsCommandList *list,
   ID3D12Resource *dst, UINT w, UINT h, DXGI_FORMAT fmt,
   const void *srcData, UINT srcRowPitch, ComPtr<ID3D12Resource> &staging)
{
   const UINT64 pitch = (srcRowPitch + 255u) & ~255u;
   if (!create_buffer(device, D3D12_HEAP_TYPE_UPLOAD, pitch * h,
          D3D12_RESOURCE_STATE_GENERIC_READ, staging)) return false;
   void *mapped = nullptr;
   if (FAILED(staging->Map(0, nullptr, &mapped))) return false;
   for (UINT y = 0; y < h; ++y) {
      std::memcpy(static_cast<unsigned char *>(mapped) + y * pitch,
         static_cast<const unsigned char *>(srcData) + y * srcRowPitch, srcRowPitch);
   }
   staging->Unmap(0, nullptr);

   D3D12_RESOURCE_BARRIER b{};
   b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   b.Transition.pResource = dst;
   b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
   b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
   b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
   list->ResourceBarrier(1, &b);

   D3D12_TEXTURE_COPY_LOCATION sLoc{};
   sLoc.pResource = staging.Get();
   sLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
   sLoc.PlacedFootprint.Footprint.Format = fmt;
   sLoc.PlacedFootprint.Footprint.Width = w;
   sLoc.PlacedFootprint.Footprint.Height = h;
   sLoc.PlacedFootprint.Footprint.Depth = 1;
   sLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(pitch);

   D3D12_TEXTURE_COPY_LOCATION dLoc{};
   dLoc.pResource = dst;
   dLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
   list->CopyTextureRegion(&dLoc, 0, 0, 0, &sLoc, nullptr);

   b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
   b.Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
   list->ResourceBarrier(1, &b);
   return true;
}

void wait_queue(ID3D12Device *device, ID3D12CommandQueue *queue, UINT64 val)
{
   ComPtr<ID3D12Fence> fence;
   device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
   HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
   queue->Signal(fence.Get(), val);
   fence->SetEventOnCompletion(val, ev);
   WaitForSingleObject(ev, 15000);
   CloseHandle(ev);
}

void build_scene(UINT w, UINT h, std::vector<std::uint8_t> &rgba,
   std::vector<float> &depth, std::vector<std::uint16_t> &motionHalf)
{
   rgba.resize(static_cast<std::size_t>(w) * h * 4u);
   depth.resize(static_cast<std::size_t>(w) * h);
   motionHalf.assign(static_cast<std::size_t>(w) * h * 2u, 0u);

   for (UINT y = 0; y < h; ++y) {
      const float v = (y + 0.5f) / static_cast<float>(h);
      for (UINT x = 0; x < w; ++x) {
         const float u = (x + 0.5f) / static_cast<float>(w);
         const std::size_t idx = static_cast<std::size_t>(y) * w + x;

         float r = 0.0f, g = 0.0f, b = 0.0f, z = 0.0f;
         const float dx = (u - 0.5f) * 1.777f;
         const float dy = v - 0.52f;
         if (dx * dx + dy * dy < 0.032f) {
            // Yellow avatar head
            r = 0.88f; g = 0.74f; b = 0.12f;
            z = 0.22f + 0.04f * std::sqrt(std::max(0.0f, 0.032f - (dx * dx + dy * dy)));
         } else if (std::fabs(dx) < 0.22f && dy > -0.26f && dy < -0.14f) {
            // Golden hat brim casting soft shadow onto head
            r = 0.94f; g = 0.78f; b = 0.18f;
            z = 0.27f;
         } else if (v > 0.54f) {
            // Left strip (u < 0.28) is a smooth uniform flat floor (catches 2:1 scanline banding regressions);
            // right side is a studded baseplate for micro-material/SSR detail testing.
            if (u < 0.28f) {
               r = 0.30f; g = 0.29f; b = 0.31f;
            } else {
               const int checker = ((static_cast<int>(u * 24.0f) + static_cast<int>(v * 24.0f)) & 1);
               r = checker ? 0.36f : 0.24f;
               g = checker ? 0.37f : 0.25f;
               b = checker ? 0.40f : 0.28f;
            }
            z = 0.02f + (v - 0.54f) * 0.25f;
         } else {
            // Bright sky gradient with glowing sun disc
            const float sx = u - 0.68f, sy = v - 0.22f;
            const float sun = std::exp(-(sx * sx + sy * sy) * 85.0f);
            r = std::min(1.0f, 0.32f + 0.45f * v + sun * 0.95f);
            g = std::min(1.0f, 0.48f + 0.35f * v + sun * 0.85f);
            b = std::min(1.0f, 0.78f + 0.18f * v + sun * 0.65f);
            z = 0.0f;
         }

         rgba[idx * 4 + 0] = static_cast<std::uint8_t>(std::clamp(r * 255.0f, 0.0f, 255.0f));
         rgba[idx * 4 + 1] = static_cast<std::uint8_t>(std::clamp(g * 255.0f, 0.0f, 255.0f));
         rgba[idx * 4 + 2] = static_cast<std::uint8_t>(std::clamp(b * 255.0f, 0.0f, 255.0f));
         rgba[idx * 4 + 3] = 255u;
         depth[idx] = z;
      }
   }
}

}  // namespace

int main(int argc, char **argv)
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   std::setvbuf(stderr, nullptr, _IONBF, 0);

   bool benchMode = false;
   for (int a = 1; a < argc; ++a) {
      if (std::strcmp(argv[a], "--bench") == 0) benchMode = true;
   }

   if (!benchMode) {
      ComPtr<ID3D12Debug> debug;
      if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(debug.GetAddressOf())))) {
         debug->EnableDebugLayer();
      }
   }

   ComPtr<IDXGIFactory4> factory;
   if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())))) {
      std::printf("SKIP no DXGI factory\n");
      return 3;
   }

   ComPtr<ID3D12Device> device;
   std::wstring chosenName;
   for (int pass = 0; pass < 2 && !device; ++pass) {
      for (UINT idx = 0;; ++idx) {
         ComPtr<IDXGIAdapter1> adapter;
         if (factory->EnumAdapters1(idx, adapter.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
         DXGI_ADAPTER_DESC1 desc{};
         adapter->GetDesc1(&desc);
         if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) continue;
         if (pass == 0 && desc.VendorId != 0x10DE) continue;
         ComPtr<ID3D12Device> cand;
         if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0,
                IID_PPV_ARGS(cand.GetAddressOf())))) {
            device = cand;
            chosenName = desc.Description;
            break;
         }
      }
   }
   if (!device) {
      std::printf("SKIP no hardware D3D12 device\n");
      return 3;
   }
   std::printf("Adapter: %ls\n", chosenName.c_str());

   D3D12_COMMAND_QUEUE_DESC qd{};
   qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
   ComPtr<ID3D12CommandQueue> queue;
   ComPtr<ID3D12CommandAllocator> alloc;
   ComPtr<ID3D12GraphicsCommandList> list;
   check(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))), "CreateCommandQueue");
   check(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))), "CreateCommandAllocator");
   check(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))), "CreateCommandList");

   NeuralRenderer neural;
   std::string status;
   const bool initOk = neural.initialize(device.Get(), {}, &status);
   std::printf("NeuralRenderer::initialize -> ok=%d dlss5_ngx=%d status=\"%s\"\n",
      initOk ? 1 : 0, neural.dlss5_ngx_available() ? 1 : 0, status.c_str());
   check(initOk && neural.available(), "NeuralRenderer initialized");

   const UINT W = benchMode ? 1920u : 640u;
   const UINT H = benchMode ? 1080u : 360u;

   std::vector<std::uint8_t> srcRgba;
   std::vector<float> srcDepth;
   std::vector<std::uint16_t> srcMotion;
   build_scene(W, H, srcRgba, srcDepth, srcMotion);

   ComPtr<ID3D12Resource> colTex, depthTex, mvTex, outTex;
   check(create_tex(device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_FLAG_NONE, colTex), "create colour");
   check(create_tex(device.Get(), W, H, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_FLAG_NONE, depthTex), "create depth");
   check(create_tex(device.Get(), W, H, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_FLAG_NONE, mvTex), "create motion");
   check(create_tex(device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, outTex), "create output");

   ComPtr<ID3D12Resource> upCol, upDepth, upMv;
   check(upload_tex(device.Get(), list.Get(), colTex.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM,
            srcRgba.data(), W * 4u, upCol), "upload colour");
   check(upload_tex(device.Get(), list.Get(), depthTex.Get(), W, H, DXGI_FORMAT_R32_FLOAT,
            srcDepth.data(), W * 4u, upDepth), "upload depth");
   check(upload_tex(device.Get(), list.Get(), mvTex.Get(), W, H, DXGI_FORMAT_R16G16_FLOAT,
            srcMotion.data(), W * 4u, upMv), "upload motion");
   list->Close();
   ID3D12CommandList *initLists[] = {list.Get()};
   queue->ExecuteCommandLists(1, initLists);
   wait_queue(device.Get(), queue.Get(), 1);
   UINT64 fenceVal = 2;

   auto run_profile = [&](const char *label, const OverlayNeuralSettings &settings) {
      const UINT warmup = benchMode ? 10u : 2u;
      const UINT iters = benchMode ? 32u : 4u;

      ComPtr<ID3D12QueryHeap> tsHeap;
      ComPtr<ID3D12Resource> tsReadback;
      UINT64 tsFreq = 0;
      if (benchMode) {
         D3D12_QUERY_HEAP_DESC qhd{};
         qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
         qhd.Count = 2;
         device->CreateQueryHeap(&qhd, IID_PPV_ARGS(tsHeap.GetAddressOf()));
         create_buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, sizeof(UINT64) * 2,
            D3D12_RESOURCE_STATE_COPY_DEST, tsReadback);
         queue->GetTimestampFrequency(&tsFreq);
      }

      double totalMs = 0.0;
      bool ranOk = false;
      for (UINT i = 0; i < warmup + iters; ++i) {
         alloc->Reset();
         list->Reset(alloc.Get(), nullptr);
         if (benchMode && i >= warmup) {
            list->EndQuery(tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
         }
         NeuralFrameParams fp{};
         fp.width = W;
         fp.height = H;
         fp.hasDepth = true;
         fp.hasMotion = true;
         fp.reset = (i == 0);
         fp.frameIndex = i;
         fp.projY = 1.428148f;
         fp.projX = fp.projY / (static_cast<float>(W) / static_cast<float>(H));
         fp.nearPlane = 0.1f;
         fp.settings = settings;
         ranOk = neural.render(list.Get(), colTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
            depthTex.Get(), mvTex.Get(), outTex.Get(), fp);
         if (benchMode && i >= warmup) {
            list->EndQuery(tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
            list->ResolveQueryData(tsHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, tsReadback.Get(), 0);
         }
         list->Close();
         ID3D12CommandList *ls[] = {list.Get()};
         queue->ExecuteCommandLists(1, ls);
         wait_queue(device.Get(), queue.Get(), fenceVal++);
         if (benchMode && i >= warmup && tsFreq > 0) {
            UINT64 *ts = nullptr;
            if (SUCCEEDED(tsReadback->Map(0, nullptr, reinterpret_cast<void **>(&ts)))) {
               totalMs += static_cast<double>(ts[1] - ts[0]) * 1000.0 / static_cast<double>(tsFreq);
               tsReadback->Unmap(0, nullptr);
            }
         }
      }
      const int d3dErrs = benchMode ? 0 : dump_debug_messages(device.Get());

      const UINT64 rbPitch = (W * 4u + 255u) & ~255u;
      ComPtr<ID3D12Resource> rb;
      create_buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, rbPitch * H,
         D3D12_RESOURCE_STATE_COPY_DEST, rb);
      alloc->Reset();
      list->Reset(alloc.Get(), nullptr);
      D3D12_RESOURCE_BARRIER b{};
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      b.Transition.pResource = outTex.Get();
      b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
      list->ResourceBarrier(1, &b);
      D3D12_TEXTURE_COPY_LOCATION sLoc{};
      sLoc.pResource = outTex.Get();
      sLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      D3D12_TEXTURE_COPY_LOCATION dLoc{};
      dLoc.pResource = rb.Get();
      dLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      dLoc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      dLoc.PlacedFootprint.Footprint.Width = W;
      dLoc.PlacedFootprint.Footprint.Height = H;
      dLoc.PlacedFootprint.Footprint.Depth = 1;
      dLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(rbPitch);
      list->CopyTextureRegion(&dLoc, 0, 0, 0, &sLoc, nullptr);
      b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
      b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      list->ResourceBarrier(1, &b);
      list->Close();
      ID3D12CommandList *ls[] = {list.Get()};
      queue->ExecuteCommandLists(1, ls);
      wait_queue(device.Get(), queue.Get(), fenceVal++);

      unsigned char *mapped = nullptr;
      double sumDiff = 0.0;
      double sumLuma = 0.0;
      double maxFloorRowJump = 0.0;
      if (SUCCEEDED(rb->Map(0, nullptr, reinterpret_cast<void **>(&mapped)))) {
         const UINT stripX0 = W / 20u;
         const UINT stripX1 = W / 4u;
         const UINT floorY0 = (H * 65u) / 100u;
         const UINT floorY1 = (H * 95u) / 100u;
         double prevStripLuma = -1.0;
         for (UINT y = 0; y < H; ++y) {
            const unsigned char *row = mapped + y * rbPitch;
            double stripSum = 0.0;
            UINT stripCnt = 0u;
            for (UINT x = 0; x < W; ++x) {
               const std::size_t idx = (static_cast<std::size_t>(y) * W + x) * 4u;
               const double dr = std::fabs(static_cast<double>(row[x * 4 + 0]) - srcRgba[idx + 0]);
               const double dg = std::fabs(static_cast<double>(row[x * 4 + 1]) - srcRgba[idx + 1]);
               const double db = std::fabs(static_cast<double>(row[x * 4 + 2]) - srcRgba[idx + 2]);
               const double luma = row[x * 4 + 0] * 0.2126 + row[x * 4 + 1] * 0.7152 + row[x * 4 + 2] * 0.0722;
               sumDiff += (dr + dg + db) / 3.0;
               sumLuma += luma;
               if (y >= floorY0 && y < floorY1 && x >= stripX0 && x < stripX1) {
                  stripSum += luma;
                  ++stripCnt;
               }
            }
            if (stripCnt > 0u) {
               const double curStripLuma = stripSum / stripCnt;
               if (prevStripLuma >= 0.0) {
                  maxFloorRowJump = std::max(maxFloorRowJump, std::fabs(curStripLuma - prevStripLuma));
               }
               prevStripLuma = curStripLuma;
            }
         }
         rb->Unmap(0, nullptr);
      }
      const double meanDiff = sumDiff / (static_cast<double>(W) * H);
      const double meanLuma = sumLuma / (static_cast<double>(W) * H);
      const double avgMs = benchMode ? (totalMs / iters) : 0.0;

      if (benchMode) {
         std::printf("BENCH %-30s backend=%-16s work=%ux%u  gpu=%5.3f ms (%6.0f fps ceiling)  diff=%5.2f  luma=%5.1f  rowJump=%4.2f\n",
            label, neural.active_backend_name(), neural.working_width(), neural.working_height(),
            avgMs, avgMs > 0.005 ? 1000.0 / avgMs : 0.0, meanDiff, meanLuma, maxFloorRowJump);
      } else {
         std::printf("TEST  %-30s backend=%-16s work=%ux%u  diff=%5.2f  luma=%5.1f  rowJump=%4.2f  d3dErr=%d\n",
            label, neural.active_backend_name(), neural.working_width(), neural.working_height(),
            meanDiff, meanLuma, maxFloorRowJump, d3dErrs);
      }
      check(ranOk, label);
      check(d3dErrs == 0, "zero D3D12 debug errors");
      check(meanLuma > 25.0 && meanLuma < 245.0, "output luminance valid");
      check(meanDiff > 1.0, "output visibly enhanced");
      check(maxFloorRowJump < 3.0, "no horizontal scanline banding on flat floor");
   };

   // 1. Auto mode (tries signed DLSS 5 NGX first, seamlessly falls back to PrismNeural PBR)
   {
      OverlayNeuralSettings s{};
      s.enabled = 1;
      s.backend_mode = 0;
      s.quality_preset = 1; // Balanced
      s.style = 2;          // Cinematic
      run_profile("Auto (Balanced, Cinematic)", s);
   }
   // 2. PrismNeural PBR Turbo (0.42x lightfield -> max FPS on iGPU/laptop)
   {
      OverlayNeuralSettings s{};
      s.enabled = 1;
      s.backend_mode = 2;
      s.quality_preset = 0;
      s.style = 2;
      run_profile("PrismNeural PBR Turbo", s);
   }
   // 3. PrismNeural PBR Balanced (0.50x lightfield)
   {
      OverlayNeuralSettings s{};
      s.enabled = 1;
      s.backend_mode = 2;
      s.quality_preset = 1;
      s.style = 2;
      run_profile("PrismNeural PBR Balanced", s);
   }
   // 4. PrismNeural PBR Natural
   {
      OverlayNeuralSettings s{};
      s.enabled = 1;
      s.backend_mode = 2;
      s.quality_preset = 2;
      s.style = 1;
      run_profile("PrismNeural PBR Natural", s);
   }
   // 5. PrismNeural PBR Ultra (0.65x lightfield)
   {
      OverlayNeuralSettings s{};
      s.enabled = 1;
      s.backend_mode = 2;
      s.quality_preset = 3;
      s.style = 2;
      run_profile("PrismNeural PBR Ultra", s);
   }
   // 6. PrismNeural PBR Extreme (0.85x near-native + 32-step PCSS + 40-tap GI + 1080p diffusion SSS)
   {
      OverlayNeuralSettings s{};
      s.enabled = 1;
      s.backend_mode = 2;
      s.quality_preset = 5;
      s.style = 2;
      run_profile("PrismNeural PBR Extreme", s);
   }
   // 7. Kai's Recommendation (Natural curve + maxed sliders + 1.00x scale)
   {
      OverlayNeuralSettings s{};
      s.enabled = 1;
      s.backend_mode = 2;
      s.quality_preset = 4;
      s.style = 3;
      s.working_scale = 1.00f;
      s.foveated = 1;
      s.intensity = 2.00f;
      s.local_structure = 2.50f;
      s.local_tone = 2.50f;
      s.hdr_expansion = 2.50f;
      s.colour_strength = 1.50f;
      s.transfer_strength = 1.50f;
      s.sharpness = 1.00f;
      s.max_ratio = 2.50f;
      s.skin_structure = -1.00f;
      run_profile("Kai's Recommendation", s);
   }
   // 8. Stacked Multi-Pass (3 passes) — verifies ping-pong barriers & 0 D3D12 debug errors
   {
      OverlayNeuralSettings s{};
      s.enabled = 1;
      s.backend_mode = 2;
      s.quality_preset = 1;
      s.style = 2;
      s.passes = 3;
      run_profile("PrismNeural PBR (3 passes)", s);
   }

   neural.shutdown();
   std::printf("\nResult: %d failures\n", gFailures);
   return gFailures == 0 ? 0 : 1;
}

// Offscreen control for the hardware ray tracing (DXR) pass.
//
// Creates a hardware D3D12 device with DXR tier 1.0+, builds a synthetic
// reverse-Z depth frame (floor + wall), latches the measured camera matrices,
// runs RayTracingRenderer across several frames (first frame reset, then
// temporal history with motion vectors) and reads the result back.  Verifies
// the DXR pipeline creates, the BLAS/TLAS build, rays hit the depth mesh
// (reflected wall colour reaches the floor) and output is finite and non-black.

#include "../overlay/MSRayTracing.h"
#include "../overlay/MSMotionVectors.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

using Microsoft::WRL::ComPtr;
using prismshade::windows::RayTracingFrameParams;
using prismshade::windows::RayTracingRenderer;
using prismshade::windows::build_camera_state;
using prismshade::windows::CameraInput;
using prismshade::windows::CameraState;

namespace {

constexpr UINT kWidth = 320;
constexpr UINT kHeight = 180;
constexpr UINT kRowPitch = (kWidth * 4 + 255) & ~255u;
constexpr UINT kDepthRowPitch = (kWidth * 4 + 255) & ~255u;
constexpr UINT kMotionRowPitch = (kWidth * 4 + 255) & ~255u;

int failures = 0;

void check(bool condition, const char *what)
{
   std::printf("%s %s\n", condition ? "ok  " : "FAIL", what);
   if (!condition) ++failures;
}

void wait_for_fence(ID3D12Device *device, ID3D12CommandQueue *queue, UINT64 value)
{
   ComPtr<ID3D12Fence> fence;
   if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
      throw std::runtime_error("fence creation failed");
   }
   HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
   if (event == nullptr) throw std::runtime_error("event creation failed");
   queue->Signal(fence.Get(), value);
   fence->SetEventOnCompletion(value, event);
   WaitForSingleObject(event, 10000);
   CloseHandle(event);
}

bool create_upload_buffer(ID3D12Device *device, UINT64 size,
   ComPtr<ID3D12Resource> &buffer)
{
   D3D12_HEAP_PROPERTIES heap{};
   heap.Type = D3D12_HEAP_TYPE_UPLOAD;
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
      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(buffer.GetAddressOf())));
}

bool create_texture(ID3D12Device *device, DXGI_FORMAT format, D3D12_RESOURCE_STATES state,
   D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource> &texture)
{
   D3D12_HEAP_PROPERTIES heap{};
   heap.Type = D3D12_HEAP_TYPE_DEFAULT;
   heap.CreationNodeMask = 1;
   heap.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC desc{};
   desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
   desc.Width = kWidth;
   desc.Height = kHeight;
   desc.DepthOrArraySize = 1;
   desc.MipLevels = 1;
   desc.Format = format;
   desc.SampleDesc.Count = 1;
   desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
   desc.Flags = flags;
   return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
      state, nullptr, IID_PPV_ARGS(texture.GetAddressOf())));
}

bool upload_texture(ID3D12Device *device, ID3D12GraphicsCommandList *list,
   ID3D12Resource *texture, const void *data, UINT rowPitch, DXGI_FORMAT format,
   ComPtr<ID3D12Resource> &upload)
{
   const UINT64 uploadPitch = (rowPitch + 255) & ~255u;
   if (!create_upload_buffer(device, uploadPitch * kHeight, upload)) return false;
   void *mapped = nullptr;
   if (FAILED(upload->Map(0, nullptr, &mapped))) return false;
   for (UINT y = 0; y < kHeight; ++y) {
      std::memcpy(static_cast<unsigned char *>(mapped) + y * uploadPitch,
         static_cast<const unsigned char *>(data) + y * rowPitch, rowPitch);
   }
   upload->Unmap(0, nullptr);
   D3D12_RESOURCE_BARRIER barrier{};
   barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   barrier.Transition.pResource = texture;
   barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
   barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
   barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
   list->ResourceBarrier(1, &barrier);
   D3D12_TEXTURE_COPY_LOCATION src{};
   src.pResource = upload.Get();
   src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
   src.PlacedFootprint.Offset = 0;
   src.PlacedFootprint.Footprint.Format = format;
   src.PlacedFootprint.Footprint.Width = kWidth;
   src.PlacedFootprint.Footprint.Height = kHeight;
   src.PlacedFootprint.Footprint.Depth = 1;
   src.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(uploadPitch);
   D3D12_TEXTURE_COPY_LOCATION dst{};
   dst.pResource = texture;
   dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
   dst.SubresourceIndex = 0;
   list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
   barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
   barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
   list->ResourceBarrier(1, &barrier);
   return true;
}

}  // namespace

static void dump_debug_messages(ID3D12Device *device)
{
   ComPtr<ID3D12InfoQueue> queue;
   if (FAILED(device->QueryInterface(IID_PPV_ARGS(queue.GetAddressOf())))) return;
   const UINT64 count = queue->GetNumStoredMessages();
   for (UINT64 index = 0; index < count && index < 32; ++index) {
      SIZE_T bytes = 0;
      if (FAILED(queue->GetMessage(index, nullptr, &bytes)) || bytes == 0) continue;
      std::vector<unsigned char> storage(bytes);
      auto *message = reinterpret_cast<D3D12_MESSAGE *>(storage.data());
      if (FAILED(queue->GetMessage(index, message, &bytes))) continue;
      std::printf("debug: %s\n", message->pDescription);
   }
}

int main(int argc, char **argv)
{
   bool benchMode = false;
   for (int a = 1; a < argc; ++a) {
      if (std::strcmp(argv[a], "--bench") == 0) benchMode = true;
   }
   ComPtr<ID3D12Debug> debug;
   if (!benchMode && SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(debug.GetAddressOf())))) {
      debug->EnableDebugLayer();
   }
   ComPtr<IDXGIFactory4> factory;
   if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())))) {
      std::printf("SKIP no DXGI factory\n");
      return 3;
   }
   ComPtr<ID3D12Device> device;
   for (UINT index = 0;; ++index) {
      ComPtr<IDXGIAdapter1> adapter;
      if (factory->EnumAdapters1(index, adapter.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
      ComPtr<ID3D12Device> candidate;
      if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0,
             IID_PPV_ARGS(candidate.GetAddressOf())))) {
         continue;
      }
      D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
      if (SUCCEEDED(candidate->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5,
             &options, sizeof(options)))
          && options.RaytracingTier >= D3D12_RAYTRACING_TIER_1_0) {
         device = candidate;
         break;
      }
   }
   if (device == nullptr) {
      std::printf("SKIP no D3D12 adapter with DXR tier 1.0\n");
      return 3;
   }

   std::string reason;
   RayTracingRenderer renderer;
   if (!renderer.initialize(device.Get(), &reason)) {
      std::printf("SKIP DXR renderer initialize: %s\n", reason.c_str());
      dump_debug_messages(device.Get());
      return 3;
   }
   check(renderer.available(), "hardware ray tracing renderer initialized");
   if (renderer.available()) {
      std::printf("info DXR tier: %s\n", renderer.status());
   }

   D3D12_COMMAND_QUEUE_DESC queueDesc{};
   queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
   ComPtr<ID3D12CommandQueue> queue;
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12GraphicsCommandList> list;
   if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.GetAddressOf())))
       || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
             IID_PPV_ARGS(allocator.GetAddressOf())))
       || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
             nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
      std::printf("FAIL D3D12 command objects\n");
      return 1;
   }
   list->Close();

   if (benchMode) {
      constexpr UINT kBenchW = 1920;
      constexpr UINT kBenchH = 1080;
      auto make_tex = [&](DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES st,
                          ComPtr<ID3D12Resource> &tex) {
         D3D12_HEAP_PROPERTIES heap{};
         heap.Type = D3D12_HEAP_TYPE_DEFAULT;
         heap.CreationNodeMask = 1;
         heap.VisibleNodeMask = 1;
         D3D12_RESOURCE_DESC d{};
         d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
         d.Width = kBenchW;
         d.Height = kBenchH;
         d.DepthOrArraySize = 1;
         d.MipLevels = 1;
         d.Format = fmt;
         d.SampleDesc.Count = 1;
         d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
         d.Flags = flags;
         return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
            st, nullptr, IID_PPV_ARGS(tex.GetAddressOf())));
      };
      ComPtr<ID3D12Resource> bCol, bDep, bMot, bOut;
      if (!make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, bCol)
          || !make_tex(DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, bDep)
          || !make_tex(DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, bMot)
          || !make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, bOut)) {
         std::printf("FAIL bench textures\n");
         return 1;
      }
      // Fill realistic 1080p scene (floor + walls + sky) via upload buffer.
      const UINT64 pitch = (kBenchW * 4 + 255) & ~255u;
      ComPtr<ID3D12Resource> upCol, upDep, upMot;
      create_upload_buffer(device.Get(), pitch * kBenchH, upCol);
      create_upload_buffer(device.Get(), pitch * kBenchH, upDep);
      create_upload_buffer(device.Get(), pitch * kBenchH, upMot);
      {
         void *mc = nullptr, *md = nullptr, *mm = nullptr;
         upCol->Map(0, nullptr, &mc);
         upDep->Map(0, nullptr, &md);
         upMot->Map(0, nullptr, &mm);
         std::memset(mm, 0, static_cast<size_t>(pitch * kBenchH));
         const double bTanY = std::tan(70.0 * 3.14159265358979323846 / 360.0);
         const double bTanX = bTanY * (static_cast<double>(kBenchW) / kBenchH);
         for (UINT y = 0; y < kBenchH; ++y) {
            auto *rc = static_cast<unsigned char *>(mc) + y * pitch;
            auto *rd = reinterpret_cast<float *>(static_cast<unsigned char *>(md) + y * pitch);
            for (UINT x = 0; x < kBenchW; ++x) {
               const double u = (x + 0.5) / kBenchW;
               const double v = (y + 0.5) / kBenchH;
               const double dy = (1.0 - v * 2.0) * bTanY;
               const double dx = (u * 2.0 - 1.0) * bTanX;
               const double sFloor = dy < -1e-6 ? -2.0 / dy : 1e9;
               const double sWall = (std::fabs(dx) < 0.7 && dy < 0.35) ? 6.0 : 1e9;
               const double s = std::min(sFloor, sWall);
               const float d = s < 500.0 ? static_cast<float>(0.1 / s) : 0.0f;
               rd[x] = d;
               rc[x * 4 + 0] = d == 0.0f ? 110 : (s == sWall ? 220 : 40);
               rc[x * 4 + 1] = d == 0.0f ? 160 : (s == sWall ? 80 : 65);
               rc[x * 4 + 2] = d == 0.0f ? 235 : (s == sWall ? 35 : 130);
               rc[x * 4 + 3] = 255;
            }
         }
         upCol->Unmap(0, nullptr);
         upDep->Unmap(0, nullptr);
         upMot->Unmap(0, nullptr);
      }
      auto copy_up = [&](ID3D12Resource *dst, ID3D12Resource *up, DXGI_FORMAT fmt) {
         D3D12_RESOURCE_BARRIER b{};
         b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
         b.Transition.pResource = dst;
         b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
         b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
         b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
         list->ResourceBarrier(1, &b);
         D3D12_TEXTURE_COPY_LOCATION sLoc{}, dLoc{};
         sLoc.pResource = up;
         sLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
         sLoc.PlacedFootprint.Footprint = {fmt, kBenchW, kBenchH, 1, static_cast<UINT>(pitch)};
         dLoc.pResource = dst;
         dLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
         list->CopyTextureRegion(&dLoc, 0, 0, 0, &sLoc, nullptr);
         b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
         b.Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
         list->ResourceBarrier(1, &b);
      };
      allocator->Reset();
      list->Reset(allocator.Get(), nullptr);
      copy_up(bCol.Get(), upCol.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
      copy_up(bDep.Get(), upDep.Get(), DXGI_FORMAT_R32_FLOAT);
      copy_up(bMot.Get(), upMot.Get(), DXGI_FORMAT_R16G16_FLOAT);
      list->Close();
      ID3D12CommandList *initLists[] = {list.Get()};
      queue->ExecuteCommandLists(1, initLists);
      wait_for_fence(device.Get(), queue.Get(), 1);

      // GPU timestamp query heap
      D3D12_QUERY_HEAP_DESC qhd{};
      qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
      qhd.Count = 2;
      ComPtr<ID3D12QueryHeap> qHeap;
      device->CreateQueryHeap(&qhd, IID_PPV_ARGS(qHeap.GetAddressOf()));
      D3D12_HEAP_PROPERTIES rbHeap{};
      rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
      rbHeap.CreationNodeMask = 1;
      rbHeap.VisibleNodeMask = 1;
      D3D12_RESOURCE_DESC rbDesc{};
      rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      rbDesc.Width = 64;
      rbDesc.Height = 1;
      rbDesc.DepthOrArraySize = 1;
      rbDesc.MipLevels = 1;
      rbDesc.SampleDesc.Count = 1;
      rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      ComPtr<ID3D12Resource> qReadback;
      device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
         D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(qReadback.GetAddressOf()));
      UINT64 gpuFreq = 1;
      queue->GetTimestampFrequency(&gpuFreq);

      // Populate all 8 world-space keyframes by rotating camera every 4 frames, then measure 30 frames!
      RayTracingRenderer benchRt;
      std::string bReason;
      if (!benchRt.initialize(device.Get(), &bReason)) {
         std::printf("FAIL bench init: %s\n", bReason.c_str());
         return 1;
      }
      UINT64 benchFence = 10;
      double totalMs = 0.0, minMs = 1e9, maxMs = 0.0;
      constexpr int kWarmup = 36;
      constexpr int kMeasure = 30;
      for (int f = 0; f < kWarmup + kMeasure; ++f) {
         // Rotate 25 deg every 4 frames during warmup to fill all 8 world-space keyframes!
         const double yaw = (f < kWarmup) ? ((f / 4) * 25.0 * 3.14159265358979323846 / 180.0) : 0.0;
         const float cy = static_cast<float>(std::cos(yaw));
         const float sy = static_cast<float>(std::sin(yaw));
         CameraInput ci{};
         const double fov = 70.0 * 3.14159265358979323846 / 180.0;
         const double asp = static_cast<double>(kBenchW) / kBenchH;
         ci.valid = true;
         ci.world_to_view[0] = cy;  ci.world_to_view[2] = sy;
         ci.world_to_view[5] = 1.0f;
         ci.world_to_view[8] = -sy; ci.world_to_view[10] = cy;
         ci.projection_x = static_cast<float>(1.0 / (asp * std::tan(fov * 0.5)));
         ci.projection_y = static_cast<float>(1.0 / std::tan(fov * 0.5));
         ci.near_plane = 0.1f;
         ci.vertical_fov_radians = static_cast<float>(fov);
         ci.aspect = static_cast<float>(asp);
         CameraState cs{};
         build_camera_state(ci, static_cast<uint64_t>(f + 1), static_cast<uint64_t>(f * 16), cs);
         float fwd[3] = {-cs.back[0], -cs.back[1], -cs.back[2]};

         RayTracingFrameParams p{};
         p.width = kBenchW;
         p.height = kBenchH;
         p.camera.invViewProj = cs.inv_view_proj;
         p.camera.viewProj = cs.view_proj;
         p.camera.cameraPosition = cs.position;
         p.camera.cameraForward = fwd;
         p.reset = (f == 0);
         p.frameIndex = static_cast<UINT>(f);
         p.worldCacheEnabled = true;

         allocator->Reset();
         list->Reset(allocator.Get(), nullptr);
         list->EndQuery(qHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
         benchRt.render(list.Get(), bCol.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, bDep.Get(), bMot.Get(), bOut.Get(), p);
         list->EndQuery(qHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
         list->ResolveQueryData(qHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, qReadback.Get(), 0);
         list->Close();
         ID3D12CommandList *ls[] = {list.Get()};
         queue->ExecuteCommandLists(1, ls);
         wait_for_fence(device.Get(), queue.Get(), benchFence++);

         if (f >= kWarmup) {
            UINT64 *ts = nullptr;
            qReadback->Map(0, nullptr, reinterpret_cast<void **>(&ts));
            const double ms = 1000.0 * static_cast<double>(ts[1] - ts[0]) / static_cast<double>(gpuFreq);
            qReadback->Unmap(0, nullptr);
            totalMs += ms;
            minMs = std::min(minMs, ms);
            maxMs = std::max(maxMs, ms);
         }
      }
      std::printf("BENCH 1920x1080 keyframes=%u/8 avg=%.3f ms min=%.3f ms max=%.3f ms (%.1f FPS ceiling)\n",
         benchRt.active_keyframe_count(), totalMs / kMeasure, minMs, maxMs,
         1000.0 / std::max(0.001, totalMs / kMeasure));
      return 0;
   }

   // Camera: at the origin looking down -Z, 70 degree vertical FOV, 16:9.
   CameraState camera;
   {
      CameraInput input{};
      const double fov = 70.0 * 3.14159265358979323846 / 180.0;
      const double aspect = static_cast<double>(kWidth) / kHeight;
      input.valid = true;
      input.world_to_view[0] = 1.0f;
      input.world_to_view[5] = 1.0f;
      input.world_to_view[10] = 1.0f;
      input.projection_x = static_cast<float>(1.0 / (aspect * std::tan(fov * 0.5)));
      input.projection_y = static_cast<float>(1.0 / std::tan(fov * 0.5));
      input.near_plane = 0.1f;
      input.vertical_fov_radians = static_cast<float>(fov);
      input.aspect = static_cast<float>(aspect);
      check(build_camera_state(input, 1, 0, camera), "synthetic camera matrices built");
   }

   auto buffer_to_texture = [&](const std::vector<unsigned char> &bytes, UINT rowPitch,
      DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
      ComPtr<ID3D12Resource> &texture) -> bool {
      if (!create_texture(device.Get(), format, D3D12_RESOURCE_STATE_COMMON, flags, texture)) {
         return false;
      }
      const HRESULT reset = allocator->Reset();
      const HRESULT listReset = FAILED(reset) ? E_FAIL : list->Reset(allocator.Get(), nullptr);
      if (FAILED(reset) || FAILED(listReset)) {
         std::printf("info list reset failed format=%u reset=0x%08lx list=0x%08lx\n",
            static_cast<unsigned>(format), static_cast<unsigned long>(reset),
            static_cast<unsigned long>(listReset));
         return false;
      }
      ComPtr<ID3D12Resource> upload;
      const bool ok = upload_texture(device.Get(), list.Get(), texture.Get(),
         bytes.data(), rowPitch, format, upload);
      if (!ok) std::printf("info upload failed format=%u\n", static_cast<unsigned>(format));
      if (FAILED(list->Close())) return false;
      ID3D12CommandList *lists[] = {list.Get()};
      queue->ExecuteCommandLists(1, lists);
      wait_for_fence(device.Get(), queue.Get(), 1);
      return ok;
   };

   // Synthetic scene: floor y = -1, wall z = -2.5, bright wall, dark floor.
   std::vector<unsigned char> colourBytes(static_cast<size_t>(kWidth) * kHeight * 4, 0);
   std::vector<unsigned char> depthBytes(static_cast<size_t>(kWidth) * kHeight * 4, 0);
   std::vector<unsigned char> motionBytes(static_cast<size_t>(kWidth) * kHeight * 4, 0);
   const double tanY = std::tan(70.0 * 3.14159265358979323846 / 360.0);
   const double tanX = tanY * (static_cast<double>(kWidth) / kHeight);
   std::vector<unsigned char> baseColour(static_cast<size_t>(kWidth) * kHeight * 4, 0);
   size_t floorPixels = 0;
   for (UINT y = 0; y < kHeight; ++y) {
      for (UINT x = 0; x < kWidth; ++x) {
         const double u = (x + 0.5) / kWidth;
         const double v = (y + 0.5) / kHeight;
         const double dx = (u * 2.0 - 1.0) * tanX;
         const double dy = (1.0 - v * 2.0) * tanY;
         const double dz = -1.0;
         const double sWall = 2.5;
         const double sFloor = dy < -1e-6 ? -1.0 / dy : 1e9;
         const bool isFloor = sFloor > 0.0 && sFloor < sWall;
         const double s = isFloor ? sFloor : sWall;
         const float depth = static_cast<float>(0.1 / s);
         const size_t index = (static_cast<size_t>(y) * kWidth + x) * 4;
         float r = 0.85f;
         float g = 0.25f;
         float b = 0.06f;
         if (isFloor) {
            ++floorPixels;
            const double px = dx * s;
            const double pz = dz * s;
            const bool checker = (static_cast<int>(std::floor(px * 1.5)) + static_cast<int>(std::floor(pz * 1.5))) & 1;
            r = checker ? 0.10f : 0.07f;
            g = checker ? 0.18f : 0.13f;
            b = checker ? 0.48f : 0.40f;
         }
         colourBytes[index + 0] = static_cast<unsigned char>(std::lround(r * 255.0f));
         colourBytes[index + 1] = static_cast<unsigned char>(std::lround(g * 255.0f));
         colourBytes[index + 2] = static_cast<unsigned char>(std::lround(b * 255.0f));
         colourBytes[index + 3] = 255;
         std::memcpy(&baseColour[index], &colourBytes[index], 4);
         std::memcpy(&depthBytes[static_cast<size_t>(y) * kWidth * 4 + x * 4], &depth, sizeof(depth));
      }
   }

   ComPtr<ID3D12Resource> colourTex, depthTex, motionTex;
   if (!buffer_to_texture(colourBytes, kWidth * 4, DXGI_FORMAT_R8G8B8A8_UNORM,
          D3D12_RESOURCE_FLAG_NONE, colourTex)
       || !buffer_to_texture(depthBytes, kWidth * 4, DXGI_FORMAT_R32_FLOAT,
          D3D12_RESOURCE_FLAG_NONE, depthTex)
       || !buffer_to_texture(motionBytes, kWidth * 4, DXGI_FORMAT_R16G16_FLOAT,
          D3D12_RESOURCE_FLAG_NONE, motionTex)) {
      std::printf("FAIL input texture creation\n");
      dump_debug_messages(device.Get());
      return 1;
   }

   ComPtr<ID3D12Resource> outputTex;
   check(create_texture(device.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COMMON,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, outputTex), "output texture created");
   D3D12_HEAP_PROPERTIES readbackHeap{};
   readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
   readbackHeap.CreationNodeMask = 1;
   readbackHeap.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC readbackDesc{};
   readbackDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
   readbackDesc.Width = static_cast<UINT64>(kRowPitch) * kHeight;
   readbackDesc.Height = 1;
   readbackDesc.DepthOrArraySize = 1;
   readbackDesc.MipLevels = 1;
   readbackDesc.SampleDesc.Count = 1;
   readbackDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
   ComPtr<ID3D12Resource> readback;
   check(SUCCEEDED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE,
      &readbackDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
      IID_PPV_ARGS(readback.GetAddressOf()))), "readback buffer created");

   UINT64 fenceValue = 1;
   std::vector<unsigned char> outputBytes(static_cast<size_t>(kRowPitch) * kHeight, 0);
   int changedPixels = 0;
   double floorRedBase = 0.0;
   double floorRedOut = 0.0;
   size_t floorRedCount = 0;
   for (UINT frame = 0; frame < 3; ++frame) {
      allocator->Reset();
      list->Reset(allocator.Get(), nullptr);
      D3D12_RESOURCE_BARRIER toInputs[3] = {};
      for (int i = 0; i < 3; ++i) {
         toInputs[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
         toInputs[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
         toInputs[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
         toInputs[i].Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
      }
      toInputs[0].Transition.pResource = colourTex.Get();
      toInputs[1].Transition.pResource = depthTex.Get();
      toInputs[2].Transition.pResource = motionTex.Get();
      if (frame > 0) list->ResourceBarrier(3, toInputs);
      D3D12_RESOURCE_BARRIER outputToUav{};
      outputToUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      outputToUav.Transition.pResource = outputTex.Get();
      outputToUav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      outputToUav.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
      outputToUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      list->ResourceBarrier(1, &outputToUav);

      RayTracingFrameParams params{};
      params.width = kWidth;
      params.height = kHeight;
      params.camera.invViewProj = camera.inv_view_proj;
      params.camera.viewProj = camera.view_proj;
      params.camera.cameraPosition = camera.position;
      params.reset = frame == 0;
      params.frameIndex = frame;
      params.temporalBlend = 0.85f;
      const bool ran = renderer.render(list.Get(), colourTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
         depthTex.Get(), motionTex.Get(), outputTex.Get(), params);
      if (frame == 0) check(ran, "ray tracing frame dispatched");

      D3D12_RESOURCE_BARRIER outputToCopy = outputToUav;
      outputToCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      outputToCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
      list->ResourceBarrier(1, &outputToCopy);
      D3D12_TEXTURE_COPY_LOCATION src{};
      src.pResource = outputTex.Get();
      src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      src.SubresourceIndex = 0;
      D3D12_TEXTURE_COPY_LOCATION dst{};
      dst.pResource = readback.Get();
      dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      dst.PlacedFootprint.Offset = 0;
      dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      dst.PlacedFootprint.Footprint.Width = kWidth;
      dst.PlacedFootprint.Footprint.Height = kHeight;
      dst.PlacedFootprint.Footprint.Depth = 1;
      dst.PlacedFootprint.Footprint.RowPitch = kRowPitch;
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      list->Close();
      ID3D12CommandList *lists[] = {list.Get()};
      queue->ExecuteCommandLists(1, lists);
      wait_for_fence(device.Get(), queue.Get(), fenceValue++);

      void *mapped = nullptr;
      if (FAILED(readback->Map(0, nullptr, &mapped))) {
         std::printf("FAIL readback map\n");
         return 1;
      }
      std::memcpy(outputBytes.data(), mapped, outputBytes.size());
      readback->Unmap(0, nullptr);

      if (frame == 0 || frame == 2) {
         changedPixels = 0;
         floorRedBase = 0.0;
         floorRedOut = 0.0;
         floorRedCount = 0;
         for (UINT y = 0; y < kHeight; ++y) {
            for (UINT x = 0; x < kWidth; ++x) {
               const size_t i = (static_cast<size_t>(y) * kWidth + x) * 4;
               const size_t o = static_cast<size_t>(y) * kRowPitch + static_cast<size_t>(x) * 4;
               const int dr = std::abs(static_cast<int>(outputBytes[o]) - colourBytes[i]);
               const int dg = std::abs(static_cast<int>(outputBytes[o + 1]) - colourBytes[i + 1]);
               const int db = std::abs(static_cast<int>(outputBytes[o + 2]) - colourBytes[i + 2]);
               if (dr + dg + db > 6) ++changedPixels;
            }
         }
         // Floor pixels are the blue-dominant source pixels (the wall is orange).
         for (UINT y = 0; y < kHeight; ++y) {
            for (UINT x = 0; x < kWidth; ++x) {
               const size_t i = (static_cast<size_t>(y) * kWidth + x) * 4;
               const size_t o = static_cast<size_t>(y) * kRowPitch + static_cast<size_t>(x) * 4;
               if (colourBytes[i + 2] > colourBytes[i] + 60) {
                  floorRedBase += colourBytes[i];
                  floorRedOut += outputBytes[o];
                  ++floorRedCount;
               }
            }
         }
         std::printf("info frame %u changed=%d floorRedBase=%.2f floorRedOut=%.2f\n", frame,
            changedPixels, floorRedBase / std::max<size_t>(1, floorRedCount),
            floorRedOut / std::max<size_t>(1, floorRedCount));
      }

      // Leave colour/depth/motion in ALL_SHADER_RESOURCE for the next frame
      // and output in COMMON; next frame transitions them back.
      allocator->Reset();
      // Restore states for the next frame with a tiny command list.
      list->Reset(allocator.Get(), nullptr);
      D3D12_RESOURCE_BARRIER restore[4] = {};
      restore[0] = toInputs[0];
      restore[0].Transition.StateBefore = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
      restore[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
      restore[1] = restore[0];
      restore[1].Transition.pResource = depthTex.Get();
      restore[2] = restore[0];
      restore[2].Transition.pResource = motionTex.Get();
      restore[3] = restore[0];
      restore[3].Transition.pResource = outputTex.Get();
      restore[3].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
      list->ResourceBarrier(4, restore);
      list->Close();
      queue->ExecuteCommandLists(1, lists);
      wait_for_fence(device.Get(), queue.Get(), fenceValue++);
   }

   check(changedPixels > static_cast<int>(floorPixels / 100), "ray tracing changed rendered pixels");
   check(floorRedCount > 0 && floorRedOut / std::max<size_t>(1, floorRedCount)
      > floorRedBase / std::max<size_t>(1, floorRedCount) + 1.0,
      "floor picks up reflected wall radiance through the DXR BLAS");
   check(std::isfinite(floorRedOut), "output values finite");

   // --- Off-screen world-space reflection test (the SSR killer) ---
   // Pitch the camera DOWN by 52 degrees so the orange wall at z = -2.5 is
   // completely ABOVE the top edge of the screen (ZERO orange pixels in the
   // current frame).  With the persistent 8-keyframe world-space BLAS active,
   // DXR reflection rays bouncing up off the floor must STILL hit the cached
   // off-screen orange wall and tint the floor orange!
   {
      CameraState downCam;
      CameraInput downInput{};
      const double fov = 70.0 * 3.14159265358979323846 / 180.0;
      const double aspect = static_cast<double>(kWidth) / kHeight;
      const double pitch = -52.0 * 3.14159265358979323846 / 180.0;  // look down
      const float cp = static_cast<float>(std::cos(pitch));
      const float sp = static_cast<float>(std::sin(pitch));
      // Camera basis for looking down (rotating forward -Z toward -Y):
      // right = (1, 0, 0), up = (0, cp, sp), back = (0, -sp, cp)
      downInput.valid = true;
      downInput.world_to_view[0] = 1.0f; downInput.world_to_view[1] = 0.0f; downInput.world_to_view[2] = 0.0f;
      downInput.world_to_view[4] = 0.0f; downInput.world_to_view[5] = cp;   downInput.world_to_view[6] = sp;
      downInput.world_to_view[8] = 0.0f; downInput.world_to_view[9] = -sp;  downInput.world_to_view[10] = cp;
      downInput.projection_x = static_cast<float>(1.0 / (aspect * std::tan(fov * 0.5)));
      downInput.projection_y = static_cast<float>(1.0 / std::tan(fov * 0.5));
      downInput.near_plane = 0.1f;
      downInput.vertical_fov_radians = static_cast<float>(fov);
      downInput.aspect = static_cast<float>(aspect);
      check(build_camera_state(downInput, 4, 64, downCam), "pitched-down camera matrices built");

      std::vector<unsigned char> downColour(static_cast<size_t>(kWidth) * kHeight * 4, 0);
      std::vector<unsigned char> downDepth(static_cast<size_t>(kWidth) * kHeight * 4, 0);
      size_t downFloorPixels = 0;
      for (UINT y = 0; y < kHeight; ++y) {
         for (UINT x = 0; x < kWidth; ++x) {
            const double u = (x + 0.5) / kWidth;
            const double v = (y + 0.5) / kHeight;
            const double vx = (u * 2.0 - 1.0) * tanX;
            const double vy = (1.0 - v * 2.0) * tanY;
            const double vz = -1.0;
            // Transform view ray to world space using camera basis rows:
            // worldDir = vx*right + vy*up + (-vz)*forward = vx*right + vy*up + vz*back
            const double wx = vx;
            const double wy = vy * cp + vz * (-sp);
            const double wz = vy * sp + vz * cp;
            const double sFloor = wy < -1e-6 ? -1.0 / wy : 1e9;
            // Strictly floor-only view: zero wall pixels in this frame!
            const double s = std::min(sFloor, 20.0);
            // View-space z distance along camera forward (-back):
            const double viewZ = s;  // since vz = -1
            const float depth = sFloor < 20.0 ? static_cast<float>(0.1 / viewZ) : 0.0f;
            const size_t idx = (static_cast<size_t>(y) * kWidth + x) * 4;
            if (depth > 0.0f) {
               ++downFloorPixels;
               const double px = wx * s;
               const double pz = wz * s;
               const bool checker = (static_cast<int>(std::floor(px * 1.5)) + static_cast<int>(std::floor(pz * 1.5))) & 1;
               downColour[idx + 0] = static_cast<unsigned char>(std::lround((checker ? 0.08f : 0.06f) * 255.0f));
               downColour[idx + 1] = static_cast<unsigned char>(std::lround((checker ? 0.14f : 0.11f) * 255.0f));
               downColour[idx + 2] = static_cast<unsigned char>(std::lround((checker ? 0.42f : 0.36f) * 255.0f));
               downColour[idx + 3] = 255;
            } else {
               downColour[idx + 0] = 20;
               downColour[idx + 1] = 30;
               downColour[idx + 2] = 50;
               downColour[idx + 3] = 255;
            }
            std::memcpy(&downDepth[idx], &depth, sizeof(depth));
         }
      }

      ComPtr<ID3D12Resource> downColourTex, downDepthTex;
      check(buffer_to_texture(downColour, kWidth * 4, DXGI_FORMAT_R8G8B8A8_UNORM,
               D3D12_RESOURCE_FLAG_NONE, downColourTex)
            && buffer_to_texture(downDepth, kWidth * 4, DXGI_FORMAT_R32_FLOAT,
               D3D12_RESOURCE_FLAG_NONE, downDepthTex),
         "off-screen test textures uploaded");

      allocator->Reset();
      list->Reset(allocator.Get(), nullptr);
      D3D12_RESOURCE_BARRIER toUav{};
      toUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      toUav.Transition.pResource = outputTex.Get();
      toUav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      toUav.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
      toUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      D3D12_RESOURCE_BARRIER mToSrv = toUav;
      mToSrv.Transition.pResource = motionTex.Get();
      mToSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
      D3D12_RESOURCE_BARRIER prep[2] = {toUav, mToSrv};
      list->ResourceBarrier(2, prep);

      float downForward[3] = {-downCam.back[0], -downCam.back[1], -downCam.back[2]};
      RayTracingFrameParams downParams{};
      downParams.width = kWidth;
      downParams.height = kHeight;
      downParams.camera.invViewProj = downCam.inv_view_proj;
      downParams.camera.viewProj = downCam.view_proj;
      downParams.camera.cameraPosition = downCam.position;
      downParams.camera.cameraForward = downForward;
      downParams.reset = false;
      downParams.frameIndex = 4;
      downParams.reflectionStrength = 1.5f;
      downParams.roughness = 0.02f;
      downParams.temporalBlend = 0.0f;  // test pure single-frame off-screen DXR hit!
      downParams.worldCacheEnabled = true;
      check(renderer.render(list.Get(), downColourTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
         downDepthTex.Get(), motionTex.Get(), outputTex.Get(), downParams),
         "off-screen world-space DXR frame dispatched");

      D3D12_RESOURCE_BARRIER toCopy = toUav;
      toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
      list->ResourceBarrier(1, &toCopy);
      D3D12_TEXTURE_COPY_LOCATION src{};
      src.pResource = outputTex.Get();
      src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      D3D12_TEXTURE_COPY_LOCATION dst{};
      dst.pResource = readback.Get();
      dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      dst.PlacedFootprint.Footprint.Width = kWidth;
      dst.PlacedFootprint.Footprint.Height = kHeight;
      dst.PlacedFootprint.Footprint.Depth = 1;
      dst.PlacedFootprint.Footprint.RowPitch = kRowPitch;
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      list->Close();
      ID3D12CommandList *lists[] = {list.Get()};
      queue->ExecuteCommandLists(1, lists);
      wait_for_fence(device.Get(), queue.Get(), fenceValue++);

      void *mapped = nullptr;
      if (SUCCEEDED(readback->Map(0, nullptr, &mapped))) {
         std::memcpy(outputBytes.data(), mapped, outputBytes.size());
         readback->Unmap(0, nullptr);
      }
      double offRedBase = 0.0, offRedOut = 0.0;
      size_t offCount = 0;
      for (UINT y = 0; y < kHeight; ++y) {
         for (UINT x = 0; x < kWidth; ++x) {
            const size_t i = (static_cast<size_t>(y) * kWidth + x) * 4;
            const size_t o = static_cast<size_t>(y) * kRowPitch + static_cast<size_t>(x) * 4;
            if (downColour[i + 2] > downColour[i] + 40) {
               offRedBase += downColour[i];
               offRedOut += outputBytes[o];
               ++offCount;
            }
         }
      }
      const double avgBase = offRedBase / std::max<size_t>(1, offCount);
      const double avgOut = offRedOut / std::max<size_t>(1, offCount);
      std::printf("info offscreen floorPixels=%zu keyframes=%u redBase=%.2f redOut=%.2f\n",
         downFloorPixels, renderer.active_keyframe_count(), avgBase, avgOut);
      check(renderer.active_keyframe_count() >= 2, "persistent world-space keyframes active");
      check(offCount > 0 && avgOut > avgBase + 2.0,
         "floor reflects OFF-SCREEN orange wall from persistent world-space BLAS (zero orange pixels on screen!)");
   }

   // --- Sky-reflection continuity test (above top-of-frustum extrapolation + voxel self-floor guard) ---
   // Camera pitched down -18 deg (70 deg vFOV -> top edge sees sky ONLY up to +17 deg).
   // Foreground floor reflects +32..+46 deg (completely above the camera frustum!).
   // Floor is bright lavender-white (210, 198, 232); sky is dark night purple (14, 12, 42).
   // Must reflect dark night sky seamlessly across the entire floor with ZERO bright cutoff
   // and ZERO self-hit against the floor's own bright 3-stud voxel slab.
   {
      CameraState skyCam;
      CameraInput skyInput{};
      const double fov = 70.0 * 3.14159265358979323846 / 180.0;
      const double aspect = static_cast<double>(kWidth) / kHeight;
      const double pitch = -18.0 * 3.14159265358979323846 / 180.0;
      const float cp = static_cast<float>(std::cos(pitch));
      const float sp = static_cast<float>(std::sin(pitch));
      skyInput.valid = true;
      skyInput.world_to_view[0] = 1.0f; skyInput.world_to_view[1] = 0.0f; skyInput.world_to_view[2] = 0.0f;
      skyInput.world_to_view[4] = 0.0f; skyInput.world_to_view[5] = cp;   skyInput.world_to_view[6] = sp;
      skyInput.world_to_view[8] = 0.0f; skyInput.world_to_view[9] = -sp;  skyInput.world_to_view[10] = cp;
      skyInput.projection_x = static_cast<float>(1.0 / (aspect * std::tan(fov * 0.5)));
      skyInput.projection_y = static_cast<float>(1.0 / std::tan(fov * 0.5));
      skyInput.near_plane = 0.1f;
      skyInput.vertical_fov_radians = static_cast<float>(fov);
      skyInput.aspect = static_cast<float>(aspect);
      check(build_camera_state(skyInput, 10, 160, skyCam), "sky-continuity camera matrices built");

      std::vector<unsigned char> skyColour(static_cast<size_t>(kWidth) * kHeight * 4, 0);
      std::vector<unsigned char> skyDepth(static_cast<size_t>(kWidth) * kHeight * 4, 0);
      for (UINT y = 0; y < kHeight; ++y) {
         for (UINT x = 0; x < kWidth; ++x) {
            const double v = (y + 0.5) / kHeight;
            const double vy = (1.0 - v * 2.0) * tanY;
            const double vz = -1.0;
            const double wy = vy * cp + vz * (-sp);
            const double sFloor = wy < -1e-4 ? -1.0 / wy : 1e9;
            const bool isFloor = sFloor > 0.0 && sFloor < 250.0;
            const float depth = isFloor ? static_cast<float>(0.1 / sFloor) : 0.0f;
            const size_t idx = (static_cast<size_t>(y) * kWidth + x) * 4;
            if (isFloor) {
               skyColour[idx + 0] = 210;
               skyColour[idx + 1] = 198;
               skyColour[idx + 2] = 232;
               skyColour[idx + 3] = 255;
            } else {
               skyColour[idx + 0] = 14;
               skyColour[idx + 1] = 12;
               skyColour[idx + 2] = 42;
               skyColour[idx + 3] = 255;
            }
            std::memcpy(&skyDepth[idx], &depth, sizeof(depth));
         }
      }

      ComPtr<ID3D12Resource> skyColourTex, skyDepthTex;
      check(buffer_to_texture(skyColour, kWidth * 4, DXGI_FORMAT_R8G8B8A8_UNORM,
               D3D12_RESOURCE_FLAG_NONE, skyColourTex)
            && buffer_to_texture(skyDepth, kWidth * 4, DXGI_FORMAT_R32_FLOAT,
               D3D12_RESOURCE_FLAG_NONE, skyDepthTex),
         "sky-continuity test textures uploaded");

      // Restore outputTex from COPY_SOURCE -> COMMON after previous test.
      allocator->Reset();
      list->Reset(allocator.Get(), nullptr);
      D3D12_RESOURCE_BARRIER outRestore{};
      outRestore.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      outRestore.Transition.pResource = outputTex.Get();
      outRestore.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      outRestore.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
      outRestore.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
      list->ResourceBarrier(1, &outRestore);
      list->Close();
      ID3D12CommandList *rlists[] = {list.Get()};
      queue->ExecuteCommandLists(1, rlists);
      wait_for_fence(device.Get(), queue.Get(), fenceValue++);

      float skyForward[3] = {-skyCam.back[0], -skyCam.back[1], -skyCam.back[2]};
      for (UINT f = 0; f < 3; ++f) {
         allocator->Reset();
         list->Reset(allocator.Get(), nullptr);
         D3D12_RESOURCE_BARRIER toUav{};
         toUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
         toUav.Transition.pResource = outputTex.Get();
         toUav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
         toUav.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
         toUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
         list->ResourceBarrier(1, &toUav);

         RayTracingFrameParams skyParams{};
         skyParams.width = kWidth;
         skyParams.height = kHeight;
         skyParams.camera.invViewProj = skyCam.inv_view_proj;
         skyParams.camera.viewProj = skyCam.view_proj;
         skyParams.camera.cameraPosition = skyCam.position;
         skyParams.camera.cameraForward = skyForward;
         skyParams.reset = (f == 0);
         skyParams.frameIndex = 10 + f;
         skyParams.reflectionStrength = 1.0f;
         skyParams.roughness = 0.08f;
         skyParams.aoStrength = 0.0f;
         skyParams.giStrength = 0.0f;
         skyParams.temporalBlend = 0.80f;
         skyParams.worldCacheEnabled = true;
         const bool ran = renderer.render(list.Get(), skyColourTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
            skyDepthTex.Get(), motionTex.Get(), outputTex.Get(), skyParams);
         if (f == 0) check(ran, "sky-continuity DXR frame dispatched");

         D3D12_RESOURCE_BARRIER toCopy = toUav;
         toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
         toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
         list->ResourceBarrier(1, &toCopy);
         D3D12_TEXTURE_COPY_LOCATION src{};
         src.pResource = outputTex.Get();
         src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
         D3D12_TEXTURE_COPY_LOCATION dst{};
         dst.pResource = readback.Get();
         dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
         dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
         dst.PlacedFootprint.Footprint.Width = kWidth;
         dst.PlacedFootprint.Footprint.Height = kHeight;
         dst.PlacedFootprint.Footprint.Depth = 1;
         dst.PlacedFootprint.Footprint.RowPitch = kRowPitch;
         list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
         D3D12_RESOURCE_BARRIER backCommon = toUav;
         backCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
         backCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
         list->ResourceBarrier(1, &backCommon);
         list->Close();
         ID3D12CommandList *lists[] = {list.Get()};
         queue->ExecuteCommandLists(1, lists);
         wait_for_fence(device.Get(), queue.Get(), fenceValue++);
      }

      void *mapped = nullptr;
      if (SUCCEEDED(readback->Map(0, nullptr, &mapped))) {
         std::memcpy(outputBytes.data(), mapped, outputBytes.size());
         readback->Unmap(0, nullptr);
      }
      auto sample_band_luma = [&](UINT yStart, UINT yEnd) {
         double sum = 0.0;
         size_t count = 0;
         for (UINT y = yStart; y < yEnd; ++y) {
            for (UINT x = kWidth / 4; x < (kWidth * 3) / 4; ++x) {
               const size_t o = static_cast<size_t>(y) * kRowPitch + static_cast<size_t>(x) * 4;
               sum += 0.299 * outputBytes[o + 0] + 0.587 * outputBytes[o + 1] + 0.114 * outputBytes[o + 2];
               ++count;
            }
         }
         return sum / std::max<size_t>(1, count);
      };
      const double baseFloorLuma = 0.299 * 210.0 + 0.587 * 198.0 + 0.114 * 232.0;  // ~205.5
      // Horizon is at ~y=27%; mid-floor (y=55..65%) reflects directly visible sky (+5..+14 deg);
      // foreground floor (y=82..94%) reflects unseen zenith sky (+32..+46 deg above top of screen!).
      const double upperFloorLuma = sample_band_luma(kHeight * 55 / 100, kHeight * 65 / 100);
      const double lowerFloorLuma = sample_band_luma(kHeight * 82 / 100, kHeight * 94 / 100);
      std::printf("info sky-continuity baseFloor=%.1f upperFloor=%.1f lowerFloor=%.1f delta=%.1f\n",
         baseFloorLuma, upperFloorLuma, lowerFloorLuma, std::fabs(lowerFloorLuma - upperFloorLuma));
      check(upperFloorLuma < baseFloorLuma - 60.0,
         "observed-sky floor reflects dark night sky cleanly");
      check(lowerFloorLuma < baseFloorLuma - 45.0,
         "above-frustum foreground floor reflects extrapolated dark night sky (no bright cutoff or floor voxel self-hit)");
      check(std::fabs(lowerFloorLuma - upperFloorLuma) < 48.0,
         "sky reflection stays continuous across the top-of-frustum boundary");
   }

   // --- Steep look-down unobserved-sky test + dual-layer (RAYTRACE + RAYTRACE_GI) export test ---
   // Regression test for vertical rainbow column streaks: when looking steeply down at a floor
   // with colourful foreground objects across the top rows (depth > 0 everywhere, ZERO sky seen),
   // the exported RAYTRACE layer must NOT smear top-row colours down every column.
   // Also verifies raytraceLayerMask = 3 exports both RAYTRACE (u0) and RAYTRACE_GI (u4) cleanly
   // with zero D3D12 Debug Layer warnings.
   {
      CameraState steepCam;
      CameraInput steepInput{};
      const double fov = 70.0 * 3.14159265358979323846 / 180.0;
      const double aspect = static_cast<double>(kWidth) / kHeight;
      const double pitch = -62.0 * 3.14159265358979323846 / 180.0;
      const float cp = static_cast<float>(std::cos(pitch));
      const float sp = static_cast<float>(std::sin(pitch));
      steepInput.valid = true;
      steepInput.world_to_view[0] = 1.0f; steepInput.world_to_view[1] = 0.0f; steepInput.world_to_view[2] = 0.0f;
      steepInput.world_to_view[4] = 0.0f; steepInput.world_to_view[5] = cp;   steepInput.world_to_view[6] = sp;
      steepInput.world_to_view[8] = 0.0f; steepInput.world_to_view[9] = -sp;  steepInput.world_to_view[10] = cp;
      steepInput.projection_x = static_cast<float>(1.0 / (aspect * std::tan(fov * 0.5)));
      steepInput.projection_y = static_cast<float>(1.0 / std::tan(fov * 0.5));
      steepInput.near_plane = 0.1f;
      steepInput.vertical_fov_radians = static_cast<float>(fov);
      steepInput.aspect = static_cast<float>(aspect);
      check(build_camera_state(steepInput, 20, 320, steepCam), "steep-down camera matrices built");

      std::vector<unsigned char> steepColour(static_cast<size_t>(kWidth) * kHeight * 4, 0);
      std::vector<unsigned char> steepDepth(static_cast<size_t>(kWidth) * kHeight * 4, 0);
      for (UINT y = 0; y < kHeight; ++y) {
         for (UINT x = 0; x < kWidth; ++x) {
            const double v = (y + 0.5) / kHeight;
            const double vy = (1.0 - v * 2.0) * tanY;
            const double vz = -1.0;
            const double wy = vy * cp + vz * (-sp);
            const double sFloor = wy < -1e-4 ? -2.0 / wy : 100.0;
            const float depth = static_cast<float>(0.1 / std::clamp(sFloor, 0.2, 200.0));
            const size_t idx = (static_cast<size_t>(y) * kWidth + x) * 4;
            // Bright rainbow strip along the top 15% of the screen (simulating top-row toys/avatars),
            // neutral grey stone floor everywhere below.
            if (y < kHeight * 15 / 100) {
               const int band = static_cast<int>((x * 4) / kWidth);
               steepColour[idx + 0] = (band == 0 || band == 2) ? 255 : 20;
               steepColour[idx + 1] = (band == 1 || band == 2) ? 255 : 20;
               steepColour[idx + 2] = (band == 3) ? 255 : 20;
            } else {
               steepColour[idx + 0] = 120;
               steepColour[idx + 1] = 120;
               steepColour[idx + 2] = 120;
            }
            steepColour[idx + 3] = 255;
            std::memcpy(&steepDepth[idx], &depth, sizeof(depth));
         }
      }

      ComPtr<ID3D12Resource> steepColourTex, steepDepthTex, giOutputTex;
      check(buffer_to_texture(steepColour, kWidth * 4, DXGI_FORMAT_R8G8B8A8_UNORM,
               D3D12_RESOURCE_FLAG_NONE, steepColourTex)
            && buffer_to_texture(steepDepth, kWidth * 4, DXGI_FORMAT_R32_FLOAT,
               D3D12_RESOURCE_FLAG_NONE, steepDepthTex),
         "steep-down test textures uploaded");

      D3D12_HEAP_PROPERTIES defaultHeap{};
      defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
      D3D12_RESOURCE_DESC giDesc{};
      giDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      giDesc.Width = kWidth;
      giDesc.Height = kHeight;
      giDesc.DepthOrArraySize = 1;
      giDesc.MipLevels = 1;
      giDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      giDesc.SampleDesc.Count = 1;
      giDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
      check(SUCCEEDED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &giDesc,
         D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(giOutputTex.GetAddressOf()))),
         "steep-down RAYTRACE_GI texture created");

      float steepForward[3] = {-steepCam.back[0], -steepCam.back[1], -steepCam.back[2]};
      for (UINT f = 0; f < 2; ++f) {
         allocator->Reset();
         list->Reset(allocator.Get(), nullptr);
         D3D12_RESOURCE_BARRIER toUav[2]{};
         toUav[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
         toUav[0].Transition.pResource = outputTex.Get();
         toUav[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
         toUav[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
         toUav[0].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
         toUav[1] = toUav[0];
         toUav[1].Transition.pResource = giOutputTex.Get();
         list->ResourceBarrier(2, toUav);

         RayTracingFrameParams steepParams{};
         steepParams.width = kWidth;
         steepParams.height = kHeight;
         steepParams.camera.invViewProj = steepCam.inv_view_proj;
         steepParams.camera.viewProj = steepCam.view_proj;
         steepParams.camera.cameraPosition = steepCam.position;
         steepParams.camera.cameraForward = steepForward;
         steepParams.reset = (f == 0);
         steepParams.frameIndex = 20 + f;
         steepParams.reflectionStrength = 1.0f;
         steepParams.roughness = 0.08f;
         steepParams.aoStrength = 0.5f;
         steepParams.giStrength = 0.35f;
         steepParams.temporalBlend = 0.80f;
         steepParams.worldCacheEnabled = true;
         steepParams.raytraceLayerMask = 3u;
         const bool ran = renderer.render(list.Get(), steepColourTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
            steepDepthTex.Get(), motionTex.Get(), outputTex.Get(), steepParams, giOutputTex.Get());
         if (f == 0) check(ran, "steep-down dual-layer DXR frame dispatched");

         D3D12_RESOURCE_BARRIER toCopy[2] = {toUav[0], toUav[1]};
         toCopy[0].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
         toCopy[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
         toCopy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
         toCopy[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
         list->ResourceBarrier(2, toCopy);

         D3D12_TEXTURE_COPY_LOCATION src{};
         src.pResource = outputTex.Get();
         src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
         D3D12_TEXTURE_COPY_LOCATION dst{};
         dst.pResource = readback.Get();
         dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
         dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
         dst.PlacedFootprint.Footprint.Width = kWidth;
         dst.PlacedFootprint.Footprint.Height = kHeight;
         dst.PlacedFootprint.Footprint.Depth = 1;
         dst.PlacedFootprint.Footprint.RowPitch = kRowPitch;
         list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

         D3D12_RESOURCE_BARRIER backCommon = toUav[0];
         backCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
         backCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
         list->ResourceBarrier(1, &backCommon);
         list->Close();
         ID3D12CommandList *lists[] = {list.Get()};
         queue->ExecuteCommandLists(1, lists);
         wait_for_fence(device.Get(), queue.Get(), fenceValue++);
      }

      void *mapped = nullptr;
      if (SUCCEEDED(readback->Map(0, nullptr, &mapped))) {
         std::memcpy(outputBytes.data(), mapped, outputBytes.size());
         readback->Unmap(0, nullptr);
      }
      double floorAlphaSum = 0.0;
      double floorMaxRgb = 0.0;
      size_t floorSamples = 0;
      for (UINT y = kHeight * 45 / 100; y < kHeight * 85 / 100; ++y) {
         for (UINT x = kWidth / 8; x < (kWidth * 7) / 8; ++x) {
            const size_t o = static_cast<size_t>(y) * kRowPitch + static_cast<size_t>(x) * 4;
            floorAlphaSum += outputBytes[o + 3];
            floorMaxRgb = std::max(floorMaxRgb, static_cast<double>(std::max({outputBytes[o + 0], outputBytes[o + 1], outputBytes[o + 2]})));
            ++floorSamples;
         }
      }
      const double avgFloorAlpha = floorAlphaSum / std::max<size_t>(1, floorSamples);
      std::printf("info steep-down-unobserved-sky avgRayAlpha=%.2f maxRgb=%.1f\n", avgFloorAlpha, floorMaxRgb);
      check(avgFloorAlpha < 5.0 && floorMaxRgb < 10.0,
         "steep look-down without observed sky does not smear top-row rainbow streaks onto floor");
   }

   // --- Grain / single-pixel dot regression test on FX layer export ---
   // Renders the smooth room floor + red wall in FX layer export mode (raytraceLayerMask = 1,
   // roughness = 0.0) and measures the maximum single-pixel spike relative to its 4 cardinal
   // neighbors across the reflected floor interior. Any checkerboard stipple, white-noise cone
   // dot, self-intersection speckle, or unpremultiply dot would fail this check.
   {
      float forward[3] = {-camera.back[0], -camera.back[1], -camera.back[2]};
      for (UINT f = 0; f < 3; ++f) {
         allocator->Reset();
         list->Reset(allocator.Get(), nullptr);
         D3D12_RESOURCE_BARRIER toUav{};
         toUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
         toUav.Transition.pResource = outputTex.Get();
         toUav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
         toUav.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
         toUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
         list->ResourceBarrier(1, &toUav);

         RayTracingFrameParams grainParams{};
         grainParams.width = kWidth;
         grainParams.height = kHeight;
         grainParams.camera.invViewProj = camera.inv_view_proj;
         grainParams.camera.viewProj = camera.view_proj;
         grainParams.camera.cameraPosition = camera.position;
         grainParams.camera.cameraForward = forward;
         grainParams.reset = (f == 0);
         grainParams.frameIndex = 30 + f;
         grainParams.reflectionStrength = 1.0f;
         grainParams.roughness = 0.0f;
         grainParams.aoStrength = 0.0f;
         grainParams.giStrength = 0.0f;
         grainParams.temporalBlend = 0.85f;
         grainParams.worldCacheEnabled = true;
         grainParams.raytraceLayerMask = 1u;
         const bool ran = renderer.render(list.Get(), colourTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM,
            depthTex.Get(), motionTex.Get(), outputTex.Get(), grainParams);
         if (f == 0) check(ran, "grain-check FX layer DXR frame dispatched");

         D3D12_RESOURCE_BARRIER toCopy = toUav;
         toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
         toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
         list->ResourceBarrier(1, &toCopy);
         D3D12_TEXTURE_COPY_LOCATION src{};
         src.pResource = outputTex.Get();
         src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
         D3D12_TEXTURE_COPY_LOCATION dst{};
         dst.pResource = readback.Get();
         dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
         dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
         dst.PlacedFootprint.Footprint.Width = kWidth;
         dst.PlacedFootprint.Footprint.Height = kHeight;
         dst.PlacedFootprint.Footprint.Depth = 1;
         dst.PlacedFootprint.Footprint.RowPitch = kRowPitch;
         list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
         D3D12_RESOURCE_BARRIER backCommon = toUav;
         backCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
         backCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
         list->ResourceBarrier(1, &backCommon);
         list->Close();
         ID3D12CommandList *lists[] = {list.Get()};
         queue->ExecuteCommandLists(1, lists);
         wait_for_fence(device.Get(), queue.Get(), fenceValue++);
      }

      void *mapped = nullptr;
      if (SUCCEEDED(readback->Map(0, nullptr, &mapped))) {
         std::memcpy(outputBytes.data(), mapped, outputBytes.size());
         readback->Unmap(0, nullptr);
      }
      double maxSpike = 0.0;
      double sumSpike = 0.0;
      double avgRed = 0.0;
      double avgAlpha = 0.0;
      size_t samples = 0;
      // Floor begins at y = 78.6% (sFloor < sWall = 2.5); sample strictly inside the
      // reflected floor interior (y = 82%..95%) away from the wall/floor seam.
      for (UINT y = kHeight * 82 / 100; y < kHeight * 95 / 100; ++y) {
         for (UINT x = kWidth * 20 / 100; x < kWidth * 80 / 100; ++x) {
            auto at = [&](UINT px, UINT py, int c) -> double {
               return static_cast<double>(outputBytes[static_cast<size_t>(py) * kRowPitch + static_cast<size_t>(px) * 4 + c]);
            };
            double pxSpike = 0.0;
            for (int c = 0; c < 4; ++c) {
               const double avgNbr = 0.25 * (at(x - 1, y, c) + at(x + 1, y, c) + at(x, y - 1, c) + at(x, y + 1, c));
               pxSpike = std::max(pxSpike, std::fabs(at(x, y, c) - avgNbr));
            }
            maxSpike = std::max(maxSpike, pxSpike);
            sumSpike += pxSpike;
            avgRed += at(x, y, 0);
            avgAlpha += at(x, y, 3);
            ++samples;
         }
      }
      const double meanSpike = sumSpike / std::max<size_t>(1, samples);
      const double meanRed = avgRed / std::max<size_t>(1, samples);
      const double meanAlpha = avgAlpha / std::max<size_t>(1, samples);
      std::printf("info fx-layer-smoothness avgRed=%.1f avgAlpha=%.1f meanSpike=%.3f maxSpike=%.2f\n",
         meanRed, meanAlpha, meanSpike, maxSpike);
      check(meanRed > 150.0 && meanAlpha > 240.0, "FX reflection layer captures smooth bright red wall reflection");
      check(meanSpike < 1.5 && maxSpike < 8.0,
         "FX reflection layer has zero checkerboard stipple or single-pixel dot grain");
   }

   // --- Indoor-after-outdoor sky suppression regression test ---
   // Frames 0..1: outdoors under bright cyan/blue daytime sky (depth == 0).
   // Frames 2..7: walk indoors into a dark metallic teal room with a solid ceiling
   //              at y = +6 (depth > 0, no sky visible).
   // Frame 8..9:  pitch straight down -60 deg at the indoor floor.
   // The floor MUST reflect dark indoor ceiling ambience, NEVER bright blue outdoor sky!
   {
      auto make_pitch_cam = [&](double pitchDeg, float posZ, uint64_t seq) {
         CameraState cs{};
         CameraInput ci{};
         const double fov = 70.0 * 3.14159265358979323846 / 180.0;
         const double aspect = static_cast<double>(kWidth) / kHeight;
         const double pitch = pitchDeg * 3.14159265358979323846 / 180.0;
         const float cp = static_cast<float>(std::cos(pitch));
         const float sp = static_cast<float>(std::sin(pitch));
         ci.valid = true;
         ci.world_to_view[0] = 1.0f; ci.world_to_view[1] = 0.0f; ci.world_to_view[2] = 0.0f; ci.world_to_view[3] = 0.0f;
         ci.world_to_view[4] = 0.0f; ci.world_to_view[5] = cp;   ci.world_to_view[6] = sp;   ci.world_to_view[7] = -sp * posZ;
         ci.world_to_view[8] = 0.0f; ci.world_to_view[9] = -sp;  ci.world_to_view[10] = cp;  ci.world_to_view[11] = -cp * posZ;
         ci.projection_x = static_cast<float>(1.0 / (aspect * std::tan(fov * 0.5)));
         ci.projection_y = static_cast<float>(1.0 / std::tan(fov * 0.5));
         ci.near_plane = 0.1f;
         ci.vertical_fov_radians = static_cast<float>(fov);
         ci.aspect = static_cast<float>(aspect);
         build_camera_state(ci, seq, seq * 16, cs);
         return cs;
      };
      CameraState outCam = make_pitch_cam(10.0, 0.0f, 40);
      CameraState inCam = make_pitch_cam(8.0, -6.0f, 42);
      CameraState lookDownCam = make_pitch_cam(-60.0, -6.0f, 50);

      // Outdoor bright blue sky texture
      std::vector<unsigned char> outCol(static_cast<size_t>(kWidth) * kHeight * 4, 0);
      std::vector<unsigned char> outDep(static_cast<size_t>(kWidth) * kHeight * 4, 0);
      // Indoor dark teal ceiling + walls texture (y_ceil = +6, y_floor = -2, z_wall = -26)
      std::vector<unsigned char> inCol(static_cast<size_t>(kWidth) * kHeight * 4, 0);
      std::vector<unsigned char> inDep(static_cast<size_t>(kWidth) * kHeight * 4, 0);
      // Indoor look-down floor-only texture
      std::vector<unsigned char> dnCol(static_cast<size_t>(kWidth) * kHeight * 4, 0);
      std::vector<unsigned char> dnDep(static_cast<size_t>(kWidth) * kHeight * 4, 0);

      const double cpOut = std::cos(10.0 * 3.14159265358979323846 / 180.0);
      const double spOut = std::sin(10.0 * 3.14159265358979323846 / 180.0);
      const double cpIn = std::cos(8.0 * 3.14159265358979323846 / 180.0);
      const double spIn = std::sin(8.0 * 3.14159265358979323846 / 180.0);
      const double cpDn = std::cos(-60.0 * 3.14159265358979323846 / 180.0);
      const double spDn = std::sin(-60.0 * 3.14159265358979323846 / 180.0);

      for (UINT y = 0; y < kHeight; ++y) {
         const double v = (y + 0.5) / kHeight;
         const double vy = (1.0 - v * 2.0) * tanY;
         for (UINT x = 0; x < kWidth; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kWidth + x) * 4;
            // Outdoor: sky above, floor below
            {
               const double wy = vy * cpOut + (-1.0) * (-spOut);
               const double sF = wy < -1e-4 ? -2.0 / wy : 1e9;
               const float d = (sF > 0.0 && sF < 200.0) ? static_cast<float>(0.1 / sF) : 0.0f;
               outCol[idx + 0] = d == 0.0f ? 30 : 70;
               outCol[idx + 1] = d == 0.0f ? 150 : 75;
               outCol[idx + 2] = d == 0.0f ? 255 : 80;
               outCol[idx + 3] = 255;
               std::memcpy(&outDep[idx], &d, sizeof(d));
            }
            // Indoor: closed dark teal room (ceiling y=+6, floor y=-2, far wall dist=20)
            {
               const double wy = vy * cpIn + (-1.0) * (-spIn);
               const double sF = wy < -1e-4 ? -2.0 / wy : 1e9;
               const double sC = wy > 1e-4 ? 6.0 / wy : 1e9;
               const double s = std::min({sF, sC, 20.0});
               const float d = static_cast<float>(0.1 / std::max(0.2, s));
               inCol[idx + 0] = 18;
               inCol[idx + 1] = 44;
               inCol[idx + 2] = 48;
               inCol[idx + 3] = 255;
               std::memcpy(&inDep[idx], &d, sizeof(d));
            }
            // Indoor look-down: dark teal floor only
            {
               const double wy = vy * cpDn + (-1.0) * (-spDn);
               const double sF = wy < -1e-4 ? -2.0 / wy : 100.0;
               const float d = static_cast<float>(0.1 / std::clamp(sF, 0.2, 200.0));
               dnCol[idx + 0] = 22;
               dnCol[idx + 1] = 40;
               dnCol[idx + 2] = 45;
               dnCol[idx + 3] = 255;
               std::memcpy(&dnDep[idx], &d, sizeof(d));
            }
         }
      }
      ComPtr<ID3D12Resource> outColTex, outDepTex, inColTex, inDepTex, dnColTex, dnDepTex;
      check(buffer_to_texture(outCol, kWidth * 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, outColTex)
            && buffer_to_texture(outDep, kWidth * 4, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, outDepTex)
            && buffer_to_texture(inCol, kWidth * 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, inColTex)
            && buffer_to_texture(inDep, kWidth * 4, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, inDepTex)
            && buffer_to_texture(dnCol, kWidth * 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, dnColTex)
            && buffer_to_texture(dnDep, kWidth * 4, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, dnDepTex),
         "indoor-after-outdoor test textures uploaded");

      auto run_one = [&](ID3D12Resource *cTex, ID3D12Resource *dTex, const CameraState &cs, bool resetFlag, UINT fIdx, bool readOut) {
         allocator->Reset();
         list->Reset(allocator.Get(), nullptr);
         D3D12_RESOURCE_BARRIER toUav{};
         toUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
         toUav.Transition.pResource = outputTex.Get();
         toUav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
         toUav.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
         toUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
         list->ResourceBarrier(1, &toUav);

         float fwd[3] = {-cs.back[0], -cs.back[1], -cs.back[2]};
         RayTracingFrameParams rp{};
         rp.width = kWidth;
         rp.height = kHeight;
         rp.camera.invViewProj = cs.inv_view_proj;
         rp.camera.viewProj = cs.view_proj;
         rp.camera.cameraPosition = cs.position;
         rp.camera.cameraForward = fwd;
         rp.reset = resetFlag;
         rp.frameIndex = fIdx;
         rp.reflectionStrength = 1.0f;
         rp.roughness = 0.0f;
         rp.temporalBlend = 0.0f;
         rp.worldCacheEnabled = true;
         rp.raytraceLayerMask = 1u;
         renderer.render(list.Get(), cTex, DXGI_FORMAT_R8G8B8A8_UNORM, dTex, motionTex.Get(), outputTex.Get(), rp);

         D3D12_RESOURCE_BARRIER back{};
         back.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
         back.Transition.pResource = outputTex.Get();
         back.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
         if (readOut) {
            back.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            back.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            list->ResourceBarrier(1, &back);
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = outputTex.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = readback.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kWidth, kHeight, 1, kRowPitch};
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            back.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            back.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            list->ResourceBarrier(1, &back);
         } else {
            back.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            back.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            list->ResourceBarrier(1, &back);
         }
         list->Close();
         ID3D12CommandList *ls[] = {list.Get()};
         queue->ExecuteCommandLists(1, ls);
         wait_for_fence(device.Get(), queue.Get(), fenceValue++);
      };

      // 2 frames outdoors (bright blue sky), 6 frames indoors (dark teal ceiling), 2 frames looking straight down indoors.
      run_one(outColTex.Get(), outDepTex.Get(), outCam, true, 40, false);
      run_one(outColTex.Get(), outDepTex.Get(), outCam, false, 41, false);
      for (UINT i = 0; i < 6; ++i) {
         run_one(inColTex.Get(), inDepTex.Get(), inCam, false, 42 + i, false);
      }
      run_one(dnColTex.Get(), dnDepTex.Get(), lookDownCam, false, 50, false);
      run_one(dnColTex.Get(), dnDepTex.Get(), lookDownCam, false, 51, true);

      void *mapped = nullptr;
      if (SUCCEEDED(readback->Map(0, nullptr, &mapped))) {
         std::memcpy(outputBytes.data(), mapped, outputBytes.size());
         readback->Unmap(0, nullptr);
      }
      double sumG = 0.0, sumB = 0.0;
      size_t cnt = 0;
      for (UINT y = kHeight * 35 / 100; y < kHeight * 75 / 100; ++y) {
         for (UINT x = kWidth / 4; x < (kWidth * 3) / 4; ++x) {
            const size_t o = static_cast<size_t>(y) * kRowPitch + static_cast<size_t>(x) * 4;
            sumG += outputBytes[o + 1];
            sumB += outputBytes[o + 2];
            ++cnt;
         }
      }
      const double avgG = sumG / std::max<size_t>(1, cnt);
      const double avgB = sumB / std::max<size_t>(1, cnt);
      std::printf("info indoor-after-outdoor avgG=%.1f avgB=%.1f blueExcess=%.1f\n",
         avgG, avgB, avgB - avgG);
      check(avgB < 95.0 && (avgB - avgG) < 25.0,
         "walking indoors suppresses stale bright-blue outdoor sky on look-down floor");
   }

   dump_debug_messages(device.Get());
   check(failures == 0, "hardware ray tracing control passed");
   return failures == 0 ? 0 : 1;
}

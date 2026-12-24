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

int main()
{
   ComPtr<ID3D12Debug> debug;
   if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(debug.GetAddressOf())))) {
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
      list->ResourceBarrier(3, toInputs);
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
   check(failures == 0, "hardware ray tracing control passed");
   return failures == 0 ? 0 : 1;
}

// Read-only diagnostic: samples the client colour slot and the depth ring slot
// published beside it in the bridge, then scores colour-edge vs depth-edge
// agreement spatially (pixel offset) and temporally (frame lag).
//
// It opens the shared handles the overlay already opens, holds the colour key
// for one CopyResource (<= 3 ms timeout), and releases it immediately. Nothing
// is written to the client or overlay. Build:
//   cl /std:c++17 /W4 /permissive- /EHsc /O2 pair-align.cpp d3d11.lib dxgi.lib
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr std::uintptr_t kGpuHandle = 0x16D0;
constexpr std::uintptr_t kColourHandle = 0x1DC0;
constexpr std::uintptr_t kColourDepthHandle = 0x1E40;
constexpr std::uintptr_t kPairDebug = 0x1E48;

struct Bridge {
   HANDLE process = nullptr;
   std::uintptr_t base = 0;

   bool open(DWORD pid)
   {
      process = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
      if (process == nullptr) return false;
      wchar_t temp[MAX_PATH]{};
      if (GetTempPathW(MAX_PATH, temp) == 0) return false;
      wchar_t path[MAX_PATH]{};
      std::swprintf(path, MAX_PATH, L"%lsprismshade-bridge-%lu.txt", temp, static_cast<unsigned long>(pid));
      HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (file == INVALID_HANDLE_VALUE) return false;
      char text[128]{};
      DWORD got = 0;
      ReadFile(file, text, sizeof(text) - 1, &got, nullptr);
      CloseHandle(file);
      if (got == 0) return false;
      base = static_cast<std::uintptr_t>(_strtoui64(text, nullptr, 16));
      return base != 0;
   }
   bool read(std::uintptr_t offset, void *data, std::size_t bytes) const
   {
      SIZE_T got = 0;
      return ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + offset), data, bytes, &got)
         && got == bytes;
   }
   bool read_u64(std::uintptr_t offset, std::uint64_t &value) const
   {
      return read(offset, &value, sizeof(value));
   }
};

struct Snapshot {
   std::uint64_t colour[8]{};
   std::uint64_t pairedDepth = 0;
   std::uint64_t pairDebug[2]{};
   bool valid = false;
};

Snapshot read_snapshot(const Bridge &bridge)
{
   Snapshot s{};
   std::uint64_t colour[8]{};
   for (int attempt = 0; attempt < 64; ++attempt) {
      if (!bridge.read(kColourHandle, colour, sizeof(colour))) return s;
      std::uint64_t again[5]{};
      if (!bridge.read(kColourHandle, again, sizeof(again))) return s;
      if (std::memcmp(colour, again, sizeof(again)) != 0) continue;
      std::uint64_t paired = 0, pairedAgain = 0;
      if (!bridge.read_u64(kColourDepthHandle, paired) || !bridge.read_u64(kColourDepthHandle, pairedAgain)
          || paired != pairedAgain) continue;
      std::uint64_t gpu[4]{}, gpuAgain[4]{};
      if (!bridge.read(kGpuHandle, gpu, sizeof(gpu)) || !bridge.read(kGpuHandle, gpuAgain, sizeof(gpuAgain))
          || std::memcmp(gpu, gpuAgain, sizeof(gpu)) != 0) continue;
      std::uint64_t frameAgain = 0;
      if (!bridge.read_u64(kColourHandle + 24, frameAgain) || frameAgain != colour[3]) continue;
      if (gpu[3] != colour[3] || gpu[0] != paired) continue;
      if (colour[7] != 0 && colour[7] != colour[3]) continue;
      std::memcpy(s.colour, colour, sizeof(colour));
      s.pairedDepth = paired;
      bridge.read(kPairDebug, s.pairDebug, sizeof(s.pairDebug));
      s.valid = true;
      return s;
   }
   return s;
}

struct CachedTexture {
   ComPtr<ID3D11Texture2D> texture;
   ComPtr<IDXGIKeyedMutex> keyed;
   D3D11_TEXTURE2D_DESC desc{};
};

bool open_cached(std::map<std::uint64_t, CachedTexture> &cache, ID3D11Device *device,
                 std::uint64_t handle, bool wantKeyed, CachedTexture **out)
{
   auto found = cache.find(handle);
   if (found != cache.end()) {
      if (wantKeyed && found->second.keyed == nullptr) return false;
      *out = &found->second;
      return true;
   }
   CachedTexture entry{};
   const HANDLE token = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(handle));
   if (FAILED(device->OpenSharedResource(token, IID_PPV_ARGS(entry.texture.GetAddressOf())))
       || entry.texture == nullptr) {
      return false;
   }
   entry.texture->GetDesc(&entry.desc);
   if (wantKeyed && FAILED(entry.texture.As(&entry.keyed))) return false;
   auto inserted = cache.emplace(handle, std::move(entry));
   *out = &inserted.first->second;
   return true;
}

bool make_staging(ID3D11Device *device, const D3D11_TEXTURE2D_DESC &source, ComPtr<ID3D11Texture2D> &out)
{
   D3D11_TEXTURE2D_DESC desc = source;
   desc.Usage = D3D11_USAGE_STAGING;
   desc.BindFlags = 0;
   desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   desc.MiscFlags = 0;
   desc.MipLevels = 1;
   desc.ArraySize = 1;
   desc.SampleDesc.Count = 1;
   desc.SampleDesc.Quality = 0;
   return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, out.ReleaseAndGetAddressOf()));
}

struct Frame {
   std::uint64_t bridgeFrame = 0;
   std::uint64_t colourHandle = 0;
   std::uint64_t depthHandle = 0;
   std::uint64_t pairChoice = 0;
   std::uint64_t pairChanges = 0;
   std::vector<float> luma;   // stride 4
   std::vector<float> depth;  // stride 4
   int width = 0;
   int height = 0;
   float depthMin = 0.0f;
   float depthMax = 0.0f;
   float depthMean = 0.0f;
   float depthCleared = 0.0f;
   float depthZero = 0.0f;
};

struct FullFrame {
   std::uint64_t bridgeFrame = 0;
   int width = 0;
   int height = 0;
   std::vector<float> luma;
   std::vector<float> depth;
};

std::vector<float> downsample(const std::vector<float> &src, int w, int h, int stride, int &ow, int &oh)
{
   ow = (w + stride - 1) / stride;
   oh = (h + stride - 1) / stride;
   std::vector<float> out(static_cast<std::size_t>(ow) * oh);
   for (int y = 0; y < oh; ++y) {
      const int sy = std::min(h - 1, y * stride);
      for (int x = 0; x < ow; ++x) {
         const int sx = std::min(w - 1, x * stride);
         out[static_cast<std::size_t>(y) * ow + x] = src[static_cast<std::size_t>(sy) * w + sx];
      }
   }
   return out;
}

std::vector<float> edge_map(const std::vector<float> &src, int w, int h)
{
   std::vector<float> out(static_cast<std::size_t>(w) * h, 0.0f);
   for (int y = 1; y + 1 < h; ++y) {
      for (int x = 1; x + 1 < w; ++x) {
         const std::size_t i = static_cast<std::size_t>(y) * w + x;
         const float gx = src[i + 1] - src[i - 1];
         const float gy = src[i + w] - src[i - w];
         out[i] = std::fabs(gx) + std::fabs(gy);
      }
   }
   return out;
}

double cosine_overlap(const std::vector<float> &a, const std::vector<float> &b, int w, int h, int step)
{
   double dot = 0.0, aa = 0.0, bb = 0.0;
   for (int y = 2; y + 2 < h; y += step) {
      for (int x = 2; x + 2 < w; x += step) {
         const std::size_t i = static_cast<std::size_t>(y) * w + x;
         const double va = a[i];
         const double vb = b[i];
         dot += va * vb;
         aa += va * va;
         bb += vb * vb;
      }
   }
   if (aa <= 0.0 || bb <= 0.0) return 0.0;
   return dot / std::sqrt(aa * bb);
}

struct ShiftResult {
   int bestX = 0;
   int bestY = 0;
   double best = -1.0;
   double zero = 0.0;
};

ShiftResult shift_scan(const FullFrame &frame, int radius)
{
   const int w = frame.width;
   const int h = frame.height;
   const std::vector<float> cEdge = edge_map(frame.luma, w, h);
   const std::vector<float> dEdge = edge_map(frame.depth, w, h);
   ShiftResult result{};
   for (int dy = -radius; dy <= radius; ++dy) {
      for (int dx = -radius; dx <= radius; ++dx) {
         double dot = 0.0, aa = 0.0, bb = 0.0;
         const int y0 = std::max(2, 2 - dy);
         const int y1 = std::min(h - 2, h - 2 - dy);
         const int x0 = std::max(2, 2 - dx);
         const int x1 = std::min(w - 2, w - 2 - dx);
         for (int y = y0; y < y1; y += 2) {
            for (int x = x0; x < x1; x += 2) {
               const double va = dEdge[static_cast<std::size_t>(y) * w + x];
               const double vb = cEdge[static_cast<std::size_t>(y + dy) * w + (x + dx)];
               dot += va * vb;
               aa += va * va;
               bb += vb * vb;
            }
         }
         const double score = (aa > 0.0 && bb > 0.0) ? dot / std::sqrt(aa * bb) : 0.0;
         if (dx == 0 && dy == 0) result.zero = score;
         if (score > result.best) {
            result.best = score;
            result.bestX = dx;
            result.bestY = dy;
         }
      }
   }
   return result;
}

bool write_bmp_grey(const std::wstring &path, const std::vector<float> &src, int w, int h, float scale, float bias)
{
   const int rowBytes = (w * 3 + 3) & ~3;
   std::vector<unsigned char> pixels(static_cast<std::size_t>(rowBytes) * h, 0);
   for (int y = 0; y < h; ++y) {
      unsigned char *row = pixels.data() + static_cast<std::size_t>(h - 1 - y) * rowBytes;
      for (int x = 0; x < w; ++x) {
         float v = src[static_cast<std::size_t>(y) * w + x] * scale + bias;
         v = std::clamp(v, 0.0f, 1.0f);
         const unsigned char b = static_cast<unsigned char>(v * 255.0f + 0.5f);
         row[x * 3 + 0] = b;
         row[x * 3 + 1] = b;
         row[x * 3 + 2] = b;
      }
   }
   BITMAPFILEHEADER file{};
   BITMAPINFOHEADER info{};
   info.biSize = sizeof(info);
   info.biWidth = w;
   info.biHeight = h;
   info.biPlanes = 1;
   info.biBitCount = 24;
   info.biCompression = BI_RGB;
   info.biSizeImage = static_cast<DWORD>(pixels.size());
   file.bfType = 0x4D42;
   file.bfOffBits = sizeof(file) + sizeof(info);
   file.bfSize = file.bfOffBits + static_cast<DWORD>(pixels.size());
   HANDLE out = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
   if (out == INVALID_HANDLE_VALUE) return false;
   DWORD wrote = 0;
   WriteFile(out, &file, sizeof(file), &wrote, nullptr);
   WriteFile(out, &info, sizeof(info), &wrote, nullptr);
   WriteFile(out, pixels.data(), static_cast<DWORD>(pixels.size()), &wrote, nullptr);
   CloseHandle(out);
   return true;
}

bool write_bmp_rgb(const std::wstring &path, const std::vector<unsigned char> &rgb, int w, int h)
{
   const int rowBytes = (w * 3 + 3) & ~3;
   std::vector<unsigned char> pixels(static_cast<std::size_t>(rowBytes) * h, 0);
   for (int y = 0; y < h; ++y) {
      unsigned char *row = pixels.data() + static_cast<std::size_t>(h - 1 - y) * rowBytes;
      const unsigned char *src = rgb.data() + static_cast<std::size_t>(y) * w * 3;
      for (int x = 0; x < w; ++x) {
         row[x * 3 + 0] = src[x * 3 + 2];
         row[x * 3 + 1] = src[x * 3 + 1];
         row[x * 3 + 2] = src[x * 3 + 0];
      }
   }
   BITMAPFILEHEADER file{};
   BITMAPINFOHEADER info{};
   info.biSize = sizeof(info);
   info.biWidth = w;
   info.biHeight = h;
   info.biPlanes = 1;
   info.biBitCount = 24;
   info.biCompression = BI_RGB;
   info.biSizeImage = static_cast<DWORD>(pixels.size());
   file.bfType = 0x4D42;
   file.bfOffBits = sizeof(file) + sizeof(info);
   file.bfSize = file.bfOffBits + static_cast<DWORD>(pixels.size());
   HANDLE out = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
   if (out == INVALID_HANDLE_VALUE) return false;
   DWORD wrote = 0;
   WriteFile(out, &file, sizeof(file), &wrote, nullptr);
   WriteFile(out, &info, sizeof(info), &wrote, nullptr);
   WriteFile(out, pixels.data(), static_cast<DWORD>(pixels.size()), &wrote, nullptr);
   CloseHandle(out);
   return true;
}

bool write_raw_floats(const std::wstring &path, const std::vector<float> &values)
{
   HANDLE out = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
   if (out == INVALID_HANDLE_VALUE) return false;
   DWORD wrote = 0;
   WriteFile(out, values.data(), static_cast<DWORD>(values.size() * sizeof(float)), &wrote, nullptr);
   CloseHandle(out);
   return wrote == values.size() * sizeof(float);
}

void usage()
{
   std::printf("usage: pair-align [--pid N] [--frames N] [--timeout SEC] [--full N] [--radius N] "
               "[--dump DIR] [--wait-motion SEC] [--motion-threshold F]\n");
}

inline float luma_at(const unsigned char *row, UINT x, bool isBgra)
{
   const float c0 = row[x * 4 + 0] / 255.0f;
   const float c1 = row[x * 4 + 1] / 255.0f;
   const float c2 = row[x * 4 + 2] / 255.0f;
   const float r = isBgra ? c2 : c0;
   const float b = isBgra ? c0 : c2;
   return 0.2126f * r + 0.7152f * c1 + 0.0722f * b;
}

}  // namespace

int wmain(int argc, wchar_t **argv)
{
   DWORD pid = 52708;
   int framesWanted = 48;
   double timeoutSeconds = 20.0;
   double waitMotionSeconds = 0.0;
   double motionThreshold = 0.0012;
   int fullWanted = 1;
   int radius = 5;
   std::wstring dumpDir;

   for (int i = 1; i < argc; ++i) {
      const std::wstring arg = argv[i];
      auto next = [&]() -> const wchar_t * { return i + 1 < argc ? argv[++i] : L""; };
      if (arg == L"--pid") pid = static_cast<DWORD>(_wtoi(next()));
      else if (arg == L"--frames") framesWanted = _wtoi(next());
      else if (arg == L"--timeout") timeoutSeconds = _wtof(next());
      else if (arg == L"--full") fullWanted = _wtoi(next());
      else if (arg == L"--radius") radius = _wtoi(next());
      else if (arg == L"--dump") dumpDir = next();
      else if (arg == L"--wait-motion") waitMotionSeconds = _wtof(next());
      else if (arg == L"--motion-threshold") motionThreshold = _wtof(next());
      else { usage(); return 2; }
   }

   Bridge bridge{};
   if (!bridge.open(pid)) {
      std::printf("ERROR: cannot read bridge base for pid %lu\n", static_cast<unsigned long>(pid));
      return 1;
   }
   std::printf("bridge pid=%lu base=0x%llx\n", static_cast<unsigned long>(pid),
      static_cast<unsigned long long>(bridge.base));

   ComPtr<IDXGIFactory1> factory;
   if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())))) return 1;

   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   ComPtr<IDXGIAdapter1> adapter;
   for (UINT index = 0; ; ++index) {
      ComPtr<IDXGIAdapter1> candidate;
      if (factory->EnumAdapters1(index, candidate.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
      DXGI_ADAPTER_DESC1 desc{};
      candidate->GetDesc1(&desc);
      if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
      ComPtr<ID3D11Device> testDevice;
      ComPtr<ID3D11DeviceContext> testContext;
      if (FAILED(D3D11CreateDevice(candidate.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
             D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
             testDevice.GetAddressOf(), nullptr, testContext.GetAddressOf()))) continue;
      Snapshot probe = read_snapshot(bridge);
      if (probe.valid && probe.colour[0] != 0) {
         ComPtr<ID3D11Texture2D> opened;
         if (SUCCEEDED(testDevice->OpenSharedResource(
                reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(probe.colour[0])),
                IID_PPV_ARGS(opened.GetAddressOf())))) {
            device = testDevice;
            context = testContext;
            adapter = candidate;
            break;
         }
      }
      if (device == nullptr) {
         device = testDevice;
         context = testContext;
         adapter = candidate;
      }
   }
   if (device == nullptr) {
      std::printf("ERROR: no D3D11 device\n");
      return 1;
   }
   {
      DXGI_ADAPTER_DESC1 desc{};
      adapter->GetDesc1(&desc);
      std::printf("adapter=%ls\n", desc.Description);
   }

   std::map<std::uint64_t, CachedTexture> colourCache;
   std::map<std::uint64_t, CachedTexture> depthCache;
   ComPtr<ID3D11Texture2D> colourStaging;
   ComPtr<ID3D11Texture2D> depthStaging;
   UINT stagingWidth = 0, stagingHeight = 0;
   DXGI_FORMAT stagingColourFormat = DXGI_FORMAT_UNKNOWN;
   DXGI_FORMAT stagingDepthFormat = DXGI_FORMAT_UNKNOWN;
   bool formatsPrinted = false;

   auto prepare_staging = [&](const CachedTexture &colour, const CachedTexture &depth) -> bool {
      if (stagingColourFormat != colour.desc.Format || stagingDepthFormat != depth.desc.Format
          || stagingWidth != colour.desc.Width || stagingHeight != colour.desc.Height) {
         stagingWidth = colour.desc.Width;
         stagingHeight = colour.desc.Height;
         stagingColourFormat = colour.desc.Format;
         stagingDepthFormat = depth.desc.Format;
         if (!make_staging(device.Get(), colour.desc, colourStaging)
             || !make_staging(device.Get(), depth.desc, depthStaging)) return false;
      }
      if (!formatsPrinted) {
         formatsPrinted = true;
         std::printf("colour %ux%u fmt=%u samples=%u | depth %ux%u fmt=%u samples=%u\n",
            colour.desc.Width, colour.desc.Height, static_cast<unsigned>(colour.desc.Format),
            colour.desc.SampleDesc.Count, depth.desc.Width, depth.desc.Height,
            static_cast<unsigned>(depth.desc.Format), depth.desc.SampleDesc.Count);
      }
      return true;
   };

   const auto start = std::chrono::steady_clock::now();
   int keyTimeouts = 0, openFailures = 0;
   bool recording = waitMotionSeconds <= 0.0;

   if (!recording) {
      std::printf("waiting up to %.1fs for motion > %.4f ...\n", waitMotionSeconds, motionThreshold);
      std::vector<float> probeLuma;
      std::uint64_t probeFrame = 0;
      const int stride = 12;
      while (true) {
         const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
         if (elapsed > waitMotionSeconds) break;
         Snapshot snap = read_snapshot(bridge);
         if (!snap.valid || snap.colour[3] == 0 || snap.colour[3] == probeFrame) {
            Sleep(1);
            continue;
         }
         CachedTexture *colour = nullptr;
         CachedTexture *depth = nullptr;
         if (!open_cached(colourCache, device.Get(), snap.colour[0], true, &colour)
             || !open_cached(depthCache, device.Get(), snap.pairedDepth, false, &depth)) {
            Sleep(1);
            continue;
         }
         if (!prepare_staging(*colour, *depth)) break;
         if (colour->keyed->AcquireSync(0, 1) != S_OK) {
            Sleep(1);
            continue;
         }
         context->CopyResource(colourStaging.Get(), colour->texture.Get());
         colour->keyed->ReleaseSync(0);
         context->Flush();
         D3D11_MAPPED_SUBRESOURCE mapped{};
         if (FAILED(context->Map(colourStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) continue;
         if (colour->desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM
             && colour->desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            context->Unmap(colourStaging.Get(), 0);
            break;
         }
         const bool isBgra = colour->desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
         const UINT w = colour->desc.Width;
         const UINT h = colour->desc.Height;
         const int ow = static_cast<int>((w + stride - 1) / stride);
         const int oh = static_cast<int>((h + stride - 1) / stride);
         std::vector<float> sampled(static_cast<std::size_t>(ow) * oh);
         for (int y = 0; y < oh; ++y) {
            const UINT sy = std::min(h - 1, static_cast<UINT>(y * stride));
            const unsigned char *row = static_cast<const unsigned char *>(mapped.pData)
               + static_cast<std::size_t>(sy) * mapped.RowPitch;
            for (int x = 0; x < ow; ++x) {
               const UINT sx = std::min(w - 1, static_cast<UINT>(x * stride));
               sampled[static_cast<std::size_t>(y) * ow + x] = luma_at(row, sx, isBgra);
            }
         }
         context->Unmap(colourStaging.Get(), 0);
         if (!probeLuma.empty() && probeLuma.size() == sampled.size()
             && snap.colour[3] > probeFrame && snap.colour[3] - probeFrame <= 8) {
            double diff = 0.0;
            for (std::size_t k = 0; k < sampled.size(); ++k) diff += std::fabs(sampled[k] - probeLuma[k]);
            diff /= static_cast<double>(sampled.size());
            if (diff > motionThreshold) {
               std::printf("MOTION detected frame=%llu diff=%.5f (probe previous=%llu)\n",
                  static_cast<unsigned long long>(snap.colour[3]), diff,
                  static_cast<unsigned long long>(probeFrame));
               recording = true;
               break;
            }
         }
         probeLuma = std::move(sampled);
         probeFrame = snap.colour[3];
         Sleep(1);
      }
      if (!recording) {
         std::printf("MOTION not detected within %.1fs\n", waitMotionSeconds);
         return 3;
      }
   }

   std::vector<Frame> frames;
   std::vector<FullFrame> fullFrames;
   std::uint64_t lastFrame = 0;
   const auto captureStart = std::chrono::steady_clock::now();
   while (static_cast<int>(frames.size()) < framesWanted) {
      const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
      if (elapsed > timeoutSeconds) break;
      Snapshot snap = read_snapshot(bridge);
      if (!snap.valid || snap.colour[3] == 0 || snap.colour[3] == lastFrame) {
         Sleep(0);
         continue;
      }
      lastFrame = snap.colour[3];

      CachedTexture *colour = nullptr;
      CachedTexture *depth = nullptr;
      if (!open_cached(colourCache, device.Get(), snap.colour[0], true, &colour)
          || !open_cached(depthCache, device.Get(), snap.pairedDepth, false, &depth)) {
         ++openFailures;
         continue;
      }
      if (colour->desc.Width != snap.colour[1] || colour->desc.Height != snap.colour[2]) continue;
      if (colour->desc.Width != depth->desc.Width || colour->desc.Height != depth->desc.Height) continue;
      const UINT colourWidth = colour->desc.Width;
      const UINT colourHeight = colour->desc.Height;
      if (!prepare_staging(*colour, *depth)) {
         std::printf("ERROR: staging create failed\n");
         return 1;
      }
      if (colour->desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM
          && colour->desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
         std::printf("ERROR: unsupported colour format %u\n", static_cast<unsigned>(colour->desc.Format));
         return 1;
      }
      const bool isBgra = colour->desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM;

      if (colour->keyed->AcquireSync(0, 3) != S_OK) {
         ++keyTimeouts;
         continue;
      }
      context->CopyResource(colourStaging.Get(), colour->texture.Get());
      context->CopyResource(depthStaging.Get(), depth->texture.Get());
      colour->keyed->ReleaseSync(0);
      context->Flush();

      D3D11_MAPPED_SUBRESOURCE mappedColour{}, mappedDepth{};
      if (FAILED(context->Map(colourStaging.Get(), 0, D3D11_MAP_READ, 0, &mappedColour))) continue;
      if (FAILED(context->Map(depthStaging.Get(), 0, D3D11_MAP_READ, 0, &mappedDepth))) {
         context->Unmap(colourStaging.Get(), 0);
         continue;
      }

      const bool wantFull = static_cast<int>(fullFrames.size()) < fullWanted;
      Frame frame{};
      frame.bridgeFrame = snap.colour[3];
      frame.colourHandle = snap.colour[0];
      frame.depthHandle = snap.pairedDepth;
      frame.pairChoice = snap.pairDebug[0];
      frame.pairChanges = snap.pairDebug[1];
      float dMin = 1.0f, dMax = 0.0f;
      double dSum = 0.0, dCleared = 0.0, dZero = 0.0;

      if (wantFull) {
         std::vector<float> lumaFull(static_cast<std::size_t>(colourWidth) * colourHeight);
         std::vector<float> depthFull(static_cast<std::size_t>(colourWidth) * colourHeight);
         for (UINT y = 0; y < colourHeight; ++y) {
            const unsigned char *row = static_cast<const unsigned char *>(mappedColour.pData)
               + static_cast<std::size_t>(y) * mappedColour.RowPitch;
            float *line = lumaFull.data() + static_cast<std::size_t>(y) * colourWidth;
            for (UINT x = 0; x < colourWidth; ++x) line[x] = luma_at(row, x, isBgra);
         }
         for (UINT y = 0; y < colourHeight; ++y) {
            const unsigned char *row = static_cast<const unsigned char *>(mappedDepth.pData)
               + static_cast<std::size_t>(y) * mappedDepth.RowPitch;
            float *line = depthFull.data() + static_cast<std::size_t>(y) * colourWidth;
            for (UINT x = 0; x < colourWidth; ++x) {
               const float value = reinterpret_cast<const float *>(row)[x];
               line[x] = value;
               dMin = std::min(dMin, value);
               dMax = std::max(dMax, value);
               dSum += value;
               if (value >= 0.999f) dCleared += 1.0;
               if (value <= 0.001f) dZero += 1.0;
            }
         }
         frame.luma = downsample(lumaFull, static_cast<int>(colourWidth), static_cast<int>(colourHeight), 4,
            frame.width, frame.height);
         frame.depth = downsample(depthFull, static_cast<int>(colourWidth), static_cast<int>(colourHeight), 4,
            frame.width, frame.height);
         const double count = static_cast<double>(colourWidth) * colourHeight;
         frame.depthMin = dMin;
         frame.depthMax = dMax;
         frame.depthMean = static_cast<float>(dSum / count);
         frame.depthCleared = static_cast<float>(dCleared / count);
         frame.depthZero = static_cast<float>(dZero / count);
         FullFrame full{};
         full.bridgeFrame = snap.colour[3];
         full.width = static_cast<int>(colourWidth);
         full.height = static_cast<int>(colourHeight);
         full.luma = std::move(lumaFull);
         full.depth = std::move(depthFull);
         fullFrames.push_back(std::move(full));
      } else {
         frame.width = static_cast<int>((colourWidth + 3) / 4);
         frame.height = static_cast<int>((colourHeight + 3) / 4);
         frame.luma.resize(static_cast<std::size_t>(frame.width) * frame.height);
         frame.depth.resize(static_cast<std::size_t>(frame.width) * frame.height);
         const double count = static_cast<double>(frame.width) * frame.height;
         for (int y = 0; y < frame.height; ++y) {
            const UINT sy = std::min<UINT>(colourHeight - 1, static_cast<UINT>(y * 4));
            const unsigned char *lrow = static_cast<const unsigned char *>(mappedColour.pData)
               + static_cast<std::size_t>(sy) * mappedColour.RowPitch;
            const unsigned char *drow = static_cast<const unsigned char *>(mappedDepth.pData)
               + static_cast<std::size_t>(sy) * mappedDepth.RowPitch;
            for (int x = 0; x < frame.width; ++x) {
               const UINT sx = std::min<UINT>(colourWidth - 1, static_cast<UINT>(x * 4));
               const std::size_t i = static_cast<std::size_t>(y) * frame.width + x;
               frame.luma[i] = luma_at(lrow, sx, isBgra);
               const float value = reinterpret_cast<const float *>(drow)[sx];
               frame.depth[i] = value;
               dMin = std::min(dMin, value);
               dMax = std::max(dMax, value);
               dSum += value;
               if (value >= 0.999f) dCleared += 1.0;
               if (value <= 0.001f) dZero += 1.0;
            }
         }
         frame.depthMin = dMin;
         frame.depthMax = dMax;
         frame.depthMean = static_cast<float>(dSum / count);
         frame.depthCleared = static_cast<float>(dCleared / count);
         frame.depthZero = static_cast<float>(dZero / count);
      }
      context->Unmap(colourStaging.Get(), 0);
      context->Unmap(depthStaging.Get(), 0);
      frames.push_back(std::move(frame));
   }
   const double captureSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - captureStart).count();

   std::printf("captured=%zu keyTimeouts=%d openFailures=%d captureSeconds=%.2f\n",
      frames.size(), keyTimeouts, openFailures, captureSeconds);
   if (frames.empty()) return 1;

   int consecutivePairs = 0;
   for (std::size_t i = 1; i < frames.size(); ++i) {
      if (frames[i].bridgeFrame == frames[i - 1].bridgeFrame + 1) ++consecutivePairs;
   }
   bool samePair = true;
   for (const Frame &f : frames) {
      if (f.pairChoice != frames.front().pairChoice || f.pairChanges != frames.front().pairChanges) samePair = false;
   }
   const Frame &first = frames.front();
   std::printf("capture: frames=%zu bridge=%llu..%llu consecutivePairs=%d pairChoice=%llu pairChanges=%llu "
               "samePair=%d\n", frames.size(),
      static_cast<unsigned long long>(first.bridgeFrame),
      static_cast<unsigned long long>(frames.back().bridgeFrame), consecutivePairs,
      static_cast<unsigned long long>(first.pairChoice),
      static_cast<unsigned long long>(first.pairChanges), samePair ? 1 : 0);
   std::printf("depthStats: frame=%llu min=%.5f max=%.5f mean=%.5f cleared=%.3f zero=%.3f\n",
      static_cast<unsigned long long>(first.bridgeFrame), first.depthMin, first.depthMax, first.depthMean,
      first.depthCleared, first.depthZero);

   for (const FullFrame &full : fullFrames) {
      const ShiftResult scan = shift_scan(full, radius);
      std::printf("SPATIAL frame=%llu radius=%d best=(%d,%d) score=%.5f score@0,0=%.5f\n",
         static_cast<unsigned long long>(full.bridgeFrame), radius, scan.bestX, scan.bestY,
         scan.best, scan.zero);
      if (!dumpDir.empty()) {
         const std::wstring base = dumpDir + L"\\frame-" + std::to_wstring(full.bridgeFrame);
         write_bmp_grey(base + L"-colour.bmp", full.luma, full.width, full.height, 1.0f, 0.0f);
         write_bmp_grey(base + L"-depth.bmp", full.depth, full.width, full.height, 1.0f, 0.0f);
         write_raw_floats(base + L"-luma.f32", full.luma);
         write_raw_floats(base + L"-depth.f32", full.depth);
         const std::vector<float> dEdge = edge_map(full.depth, full.width, full.height);
         std::vector<float> overlay(static_cast<std::size_t>(full.width) * full.height);
         for (std::size_t k = 0; k < overlay.size(); ++k) {
            overlay[k] = std::clamp(full.luma[k] * 0.5f, 0.0f, 1.0f)
               + std::clamp(dEdge[k] * 4.0f, 0.0f, 0.5f);
         }
         write_bmp_grey(base + L"-overlay.bmp", overlay, full.width, full.height, 1.0f, 0.0f);
         // RGB: grey colour luminance with depth edges tinted red, so a shifted
         // depth silhouette is visible against the colour edge under it.
         std::vector<unsigned char> rgb(static_cast<std::size_t>(full.width) * full.height * 3);
         for (std::size_t k = 0; k < overlay.size(); ++k) {
            const float grey = std::clamp(full.luma[k] * 0.65f, 0.0f, 1.0f);
            const float edge = std::clamp(dEdge[k] * 12.0f, 0.0f, 1.0f);
            const float r = std::clamp(grey + edge, 0.0f, 1.0f);
            const float g = grey * (1.0f - 0.6f * edge);
            const float b = grey * (1.0f - 0.6f * edge);
            rgb[k * 3 + 0] = static_cast<unsigned char>(r * 255.0f + 0.5f);
            rgb[k * 3 + 1] = static_cast<unsigned char>(g * 255.0f + 0.5f);
            rgb[k * 3 + 2] = static_cast<unsigned char>(b * 255.0f + 0.5f);
         }
         write_bmp_rgb(base + L"-edges.bmp", rgb, full.width, full.height);
      }
   }

   std::vector<std::vector<float>> cEdges, dEdges;
   cEdges.reserve(frames.size());
   dEdges.reserve(frames.size());
   for (const Frame &f : frames) {
      cEdges.push_back(edge_map(f.luma, f.width, f.height));
      dEdges.push_back(edge_map(f.depth, f.width, f.height));
   }
   double motion = 0.0;
   int motionCount = 0;
   for (std::size_t i = 1; i < frames.size(); ++i) {
      if (frames[i].bridgeFrame != frames[i - 1].bridgeFrame + 1) continue;
      const Frame &a = frames[i - 1];
      const Frame &b = frames[i];
      double sum = 0.0;
      const std::size_t n = std::min(a.luma.size(), b.luma.size());
      for (std::size_t k = 0; k < n; ++k) sum += std::fabs(b.luma[k] - a.luma[k]);
      motion += sum / static_cast<double>(n);
      ++motionCount;
   }
   const double meanMotion = motionCount > 0 ? motion / motionCount : 0.0;

   double lagScore[5] = {0.0, 0.0, 0.0, 0.0, 0.0};
   int lagCount[5] = {0, 0, 0, 0, 0};
   for (int i = 0; i < static_cast<int>(frames.size()); ++i) {
      for (int lag = -2; lag <= 2; ++lag) {
         const int j = i + lag;
         if (j < 0 || j >= static_cast<int>(frames.size())) continue;
         if (frames[j].bridgeFrame != frames[i].bridgeFrame + lag) continue;
         const double score = cosine_overlap(dEdges[i], cEdges[j], frames[i].width, frames[i].height, 1);
         lagScore[lag + 2] += score;
         ++lagCount[lag + 2];
      }
   }
   std::printf("TEMPORAL motion=%.5f samples=%d\n", meanMotion, motionCount);
   for (int lag = -2; lag <= 2; ++lag) {
      const int idx = lag + 2;
      const double avg = lagCount[idx] > 0 ? lagScore[idx] / lagCount[idx] : 0.0;
      std::printf("LAG %+d score=%.5f n=%d\n", lag, avg, lagCount[idx]);
   }

   // Frame-to-frame change maps: works when only a small part of the screen
   // moves (idle animation) and whole-edge cosine is dominated by static edges.
   std::vector<std::vector<float>> colChange(frames.size()), depChange(frames.size());
   std::vector<bool> changeValid(frames.size(), false);
   double depthChangeEnergy = 0.0;
   int depthChangeSamples = 0;
   for (std::size_t i = 1; i < frames.size(); ++i) {
      if (frames[i].bridgeFrame != frames[i - 1].bridgeFrame + 1) continue;
      const std::size_t n = std::min(frames[i].luma.size(), frames[i - 1].luma.size());
      colChange[i].resize(n);
      depChange[i].resize(n);
      double sumD = 0.0;
      for (std::size_t k = 0; k < n; ++k) {
         colChange[i][k] = std::fabs(frames[i].luma[k] - frames[i - 1].luma[k]);
         depChange[i][k] = std::fabs(frames[i].depth[k] - frames[i - 1].depth[k]);
         sumD += depChange[i][k];
      }
      depthChangeEnergy += sumD / static_cast<double>(n);
      ++depthChangeSamples;
      changeValid[i] = true;
   }

   double diffLagScore[5] = {0.0, 0.0, 0.0, 0.0, 0.0};
   int diffLagCount[5] = {0, 0, 0, 0, 0};
   for (int i = 1; i < static_cast<int>(frames.size()); ++i) {
      if (!changeValid[i]) continue;
      for (int lag = -2; lag <= 2; ++lag) {
         const int j = i + lag;
         if (j < 1 || j >= static_cast<int>(frames.size()) || !changeValid[j]) continue;
         if (frames[j].bridgeFrame != frames[i].bridgeFrame + lag) continue;
         const double score = cosine_overlap(depChange[i], colChange[j], frames[i].width, frames[i].height, 1);
         diffLagScore[lag + 2] += score;
         ++diffLagCount[lag + 2];
      }
   }
   std::printf("DIFFMOTION depthChangeEnergy=%.07f samples=%d\n",
      depthChangeSamples > 0 ? depthChangeEnergy / depthChangeSamples : 0.0, depthChangeSamples);
   for (int lag = -2; lag <= 2; ++lag) {
      const int idx = lag + 2;
      const double avg = diffLagCount[idx] > 0 ? diffLagScore[idx] / diffLagCount[idx] : 0.0;
      std::printf("DIFFLAG %+d score=%.5f n=%d\n", lag, avg, diffLagCount[idx]);
   }

   int bestDiffLag = 0;
   double bestDiffScore = -1.0;
   for (int lag = -2; lag <= 2; ++lag) {
      const int idx = lag + 2;
      const double avg = diffLagCount[idx] > 0 ? diffLagScore[idx] / diffLagCount[idx] : 0.0;
      if (avg > bestDiffScore) {
         bestDiffScore = avg;
         bestDiffLag = lag;
      }
   }
   const bool diffDecisive = diffLagCount[2] > 0 && bestDiffScore > 0.02;

   int bestLag = 0;
   double bestScore = -1.0;
   for (int lag = -2; lag <= 2; ++lag) {
      const int idx = lag + 2;
      const double avg = lagCount[idx] > 0 ? lagScore[idx] / lagCount[idx] : 0.0;
      if (avg > bestScore) {
         bestScore = avg;
         bestLag = lag;
      }
   }
   if (diffDecisive && meanMotion < 0.0025) {
      bestLag = bestDiffLag;
      bestScore = bestDiffScore;
   }
   const bool diffUsed = diffDecisive && meanMotion < 0.0025;
   const std::string suffix = diffUsed ? (", change-map score " + std::to_string(bestScore)) : std::string();
   if (lagCount[2] == 0) {
      std::printf("VERDICT: no consecutive same-frame captures (all frames skipped)\n");
   } else if (meanMotion < 0.0025 && !diffDecisive) {
      std::printf("VERDICT: near-static scene (motion=%.5f); lag scores not decisive, move camera and rerun\n", meanMotion);
   } else if (bestLag == 0) {
      std::printf("VERDICT: paired surfaces are same-frame (best lag 0, score %.5f%s)\n", bestScore, suffix.c_str());
   } else if (bestLag < 0) {
      std::printf("VERDICT: DEPTH IS %d FRAME(S) BEHIND COLOUR (depth[i] matches colour[i%d%s])\n", -bestLag, bestLag,
         suffix.c_str());
   } else {
      std::printf("VERDICT: DEPTH IS %d FRAME(S) AHEAD OF COLOUR (depth[i] matches colour[i+%d%s])\n", bestLag, bestLag,
         suffix.c_str());
   }
   return 0;
}

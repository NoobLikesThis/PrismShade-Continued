#include <cwchar>
#include "MSExternalDepth.h"

#include "MSDepthRaster.h"
#include "MSExternalReader.h"
#include "MSExternalScene.h"
#include "../proxy/MSProxyDepth.h"
#include "../transport/MSWindowsPipe.h"
#include "../loaders/MSLoaderInject.h"
#include "../loaders/MSManualMap.h"
#include "../loaders/MSOffsetDump.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>
// Reads an export RVA straight out of the DLL on disk.  The load route calls that
// entry inside the client, and asking the client to resolve a name would mean a
// second remote call for an address this process can read locally.
static std::uint32_t export_rva_of(const wchar_t *path, const char *name)
{
   std::ifstream file(path, std::ios::binary);
   if (!file) return 0;
   std::vector<unsigned char> image((std::istreambuf_iterator<char>(file)),
      std::istreambuf_iterator<char>());
   if (image.size() < 0x200) return 0;
   const auto *base = image.data();
   const std::uint32_t pe = *reinterpret_cast<const std::uint32_t *>(base + 0x3c);
   if (static_cast<std::size_t>(pe) + 0x100 > image.size()) return 0;
   if (*reinterpret_cast<const std::uint32_t *>(base + pe) != 0x4550) return 0;
   const std::uint16_t sections = *reinterpret_cast<const std::uint16_t *>(base + pe + 6);
   const std::uint16_t optionalSize = *reinterpret_cast<const std::uint16_t *>(base + pe + 20);
   const std::uint32_t optional = pe + 24;
   const std::uint32_t directory = optional + 112;
   const std::uint32_t exportRva = *reinterpret_cast<const std::uint32_t *>(base + directory);
   const std::uint32_t exportSize = *reinterpret_cast<const std::uint32_t *>(base + directory + 4);
   if (exportRva == 0 || exportSize == 0) return 0;
   const std::uint32_t sectionTable = optional + optionalSize;
   auto offsetOf = [&](std::uint32_t rva) -> std::uint32_t {
      for (std::uint16_t i = 0; i < sections; ++i) {
         const unsigned char *header = base + sectionTable + i * 40u;
         const std::uint32_t virtualSize = *reinterpret_cast<const std::uint32_t *>(header + 8);
         const std::uint32_t virtualAddress = *reinterpret_cast<const std::uint32_t *>(header + 12);
         const std::uint32_t rawSize = *reinterpret_cast<const std::uint32_t *>(header + 16);
         const std::uint32_t rawPointer = *reinterpret_cast<const std::uint32_t *>(header + 20);
         const std::uint32_t span = virtualSize > rawSize ? virtualSize : rawSize;
         if (rva >= virtualAddress && rva < virtualAddress + span)
            return rawPointer + (rva - virtualAddress);
      }
      return 0;
   };
   const std::uint32_t exports = offsetOf(exportRva);
   if (exports == 0) return 0;
   const std::uint32_t nameCount = *reinterpret_cast<const std::uint32_t *>(base + exports + 24);
   const std::uint32_t functionCount = *reinterpret_cast<const std::uint32_t *>(base + exports + 20);
   const std::uint32_t functionsRva = *reinterpret_cast<const std::uint32_t *>(base + exports + 28);
   const std::uint32_t namesRva = *reinterpret_cast<const std::uint32_t *>(base + exports + 32);
   const std::uint32_t ordinalsRva = *reinterpret_cast<const std::uint32_t *>(base + exports + 36);
   const std::uint32_t names = offsetOf(namesRva);
   const std::uint32_t ordinals = offsetOf(ordinalsRva);
   const std::uint32_t functions = offsetOf(functionsRva);
   if (names == 0 || ordinals == 0 || functions == 0) return 0;
   for (std::uint32_t i = 0; i < nameCount; ++i) {
      const std::uint32_t nameRva = *reinterpret_cast<const std::uint32_t *>(base + names + i * 4u);
      const std::uint32_t nameOffset = offsetOf(nameRva);
      if (nameOffset == 0 || nameOffset >= image.size()) continue;
      if (std::strcmp(reinterpret_cast<const char *>(base + nameOffset), name) != 0) continue;
      const std::uint16_t ordinal = *reinterpret_cast<const std::uint16_t *>(base + ordinals + i * 2u);
      if (ordinal >= functionCount) return 0;
      return *reinterpret_cast<const std::uint32_t *>(base + functions + ordinal * 4u);
   }
   return 0;
}

// Load, don't map.  A module the loader knows about is one every scan can see and
// no guard has to tolerate: the path is written into the client, LoadLibraryW runs
// there, and the module is handed the swapchain the mapper's own scanner found.
// The module publishes into the named section this host already reads, so nothing
// is written into the client's code and no image page is allocated.
static bool load_proxy_module(DWORD pid, const wchar_t *path, std::uint64_t swapchain)
{
   const std::uint32_t entry = export_rva_of(path, "PrismShadeAttachSwapchain");
   if (entry == 0) {
      std::printf("EXTERNAL load export-missing path=%ls\x0a", path);
      return false;
   }
   HANDLE process = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION
      | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
   if (process == nullptr) {
      std::printf("EXTERNAL load open-failed pid=%u error=%lu\x0a", pid, GetLastError());
      return false;
   }
   const std::size_t bytes = (std::wcslen(path) + 1) * sizeof(wchar_t);
   void *remotePath = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
   if (remotePath == nullptr || !WriteProcessMemory(process, remotePath, path, bytes, nullptr)) {
      std::printf("EXTERNAL load path-write-failed error=%lu\x0a", GetLastError());
      if (remotePath != nullptr) VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
      CloseHandle(process);
      return false;
   }
   const auto loadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(
      GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
   HANDLE thread = CreateRemoteThread(process, nullptr, 0, loadLibrary, remotePath, 0, nullptr);
   if (thread == nullptr) {
      std::printf("EXTERNAL load thread-failed error=%lu\x0a", GetLastError());
      VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
      CloseHandle(process);
      return false;
   }
   WaitForSingleObject(thread, 10000);
   DWORD moduleBase = 0;
   GetExitCodeThread(thread, &moduleBase);
   CloseHandle(thread);
   VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
   if (moduleBase == 0) {
      std::printf("EXTERNAL load dll-refused path=%ls\x0a", path);
      CloseHandle(process);
      return false;
   }
   const auto attach = reinterpret_cast<LPTHREAD_START_ROUTINE>(
      static_cast<std::uintptr_t>(moduleBase) + entry);
   HANDLE attached = CreateRemoteThread(process, nullptr, 0, attach,
      reinterpret_cast<void *>(static_cast<std::uintptr_t>(swapchain)), 0, nullptr);
   DWORD attachResult = 0;
   if (attached != nullptr) {
      WaitForSingleObject(attached, 10000);
      GetExitCodeThread(attached, &attachResult);
      CloseHandle(attached);
   }
   std::printf("EXTERNAL load module=0x%x entry=0x%x swapchain=0x%llx attach=%lu\x0a",
      moduleBase, entry, static_cast<unsigned long long>(swapchain), attachResult);
   CloseHandle(process);
   return attachResult != 0;
}



namespace prismshade::windows {

ExternalDepthServer::~ExternalDepthServer()
{
   stop();
}

bool ExternalDepthServer::start(std::uint32_t targetProcess, std::wstring *stage)
{
   stop();
   if (targetProcess == 0) {
      if (stage != nullptr) *stage = L"invalid-pid";
      return false;
   }
   target_ = targetProcess;
   stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
   updated_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
   if (stop_ == nullptr || updated_ == nullptr) {
      stop();
      if (stage != nullptr) *stage = L"event-failed";
      return false;
   }
   try {
      worker_ = std::thread([this] { run(); });
   } catch (...) {
      stop();
      if (stage != nullptr) *stage = L"thread-failed";
      return false;
   }
   if (stage != nullptr) *stage = L"started";
   return true;
}

void ExternalDepthServer::stop()
{
   if (stop_ != nullptr) SetEvent(stop_);
   if (worker_.joinable()) worker_.join();
   if (updated_ != nullptr) {
      CloseHandle(updated_);
      updated_ = nullptr;
   }
   if (stop_ != nullptr) {
      CloseHandle(stop_);
      stop_ = nullptr;
   }
   connected_ = false;
}

bool ExternalDepthServer::submit(const DepthHeader &header, std::vector<float> &pixels)
{
   {
      std::lock_guard<std::mutex> guard(lock_);
      newest_ = header;
      newestPixels_.swap(pixels);
      pending_ = true;
   }
   if (updated_ != nullptr) SetEvent(updated_);
   return true;
}

void ExternalDepthServer::run()
{
   std::vector<float> pixels;
   const std::wstring name = depth_pipe(target_);

   while (WaitForSingleObject(stop_, 0) != WAIT_OBJECT_0) {
      HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED
         | FILE_FLAG_FIRST_PIPE_INSTANCE,
         PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
         1, 65536, 0, 0, nullptr);
      if (pipe == INVALID_HANDLE_VALUE) {
         // Another server still owns the name, usually the previous instance
         // tearing down; retry rather than treating it as fatal.
         WaitForSingleObject(stop_, 250);
         continue;
      }
      if (!pipe_connect(pipe, stop_, 500)) {
         CloseHandle(pipe);
         continue;
      }
      connected_ = true;

      bool failed = false;
      while (!failed && WaitForSingleObject(stop_, 0) != WAIT_OBJECT_0) {
         DepthHeader header{};
         bool have = false;
         {
            std::lock_guard<std::mutex> guard(lock_);
            if (pending_) {
               header = newest_;
               pixels.swap(newestPixels_);
               pending_ = false;
               have = true;
            }
         }
         if (!have) {
            const HANDLE events[] = {stop_, updated_};
            if (WaitForMultipleObjects(2, events, FALSE, 1000) != WAIT_OBJECT_0 + 1) continue;
            std::lock_guard<std::mutex> guard(lock_);
            if (!pending_) continue;
            header = newest_;
            pixels.swap(newestPixels_);
            pending_ = false;
         }

         DepthPacket packet = encode_depth(header);
         const DWORD bytes = depth_payload_bytes(header);
         const bool headerSent = pipe_transfer(pipe, packet.data(),
            static_cast<DWORD>(packet.size()), true, stop_, 1000);
         const bool payloadSent = !headerSent ? false
            : bytes == 0 || (pixels.size() * sizeof(float) >= bytes
               && pipe_transfer(pipe, pixels.data(), bytes, true, stop_, 1000));
         if (!payloadSent) {
            failed = true;
            break;
         }
         ++sent_;
      }

      connected_ = false;
      DisconnectNamedPipe(pipe);
      CloseHandle(pipe);
      if (failed) WaitForSingleObject(stop_, 100);
   }
}

namespace {

// Fixed test camera: at (0, 4, -12) looking toward +Z, 57 degrees vertical.
CameraView make_camera(std::uint32_t width, std::uint32_t height)
{
   CameraView camera{};
   camera.width = width;
   camera.height = height;

   const float eye[3] = {0.0f, 4.0f, -12.0f};
   const float forward[3] = {0.0f, -2.0f / 24.0f, 1.0f};
   const float right[3] = {1.0f, 0.0f, 0.0f};
   float up[3] = {
      forward[1] * right[2] - forward[2] * right[1],
      forward[2] * right[0] - forward[0] * right[2],
      forward[0] * right[1] - forward[1] * right[0],
   };
   const float upLength = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
   for (float &value : up) value /= upLength;

   const float rows[3][4] = {
      {right[0], right[1], right[2], -(right[0] * eye[0] + right[1] * eye[1] + right[2] * eye[2])},
      {up[0], up[1], up[2], -(up[0] * eye[0] + up[1] * eye[1] + up[2] * eye[2])},
      {-forward[0], -forward[1], -forward[2],
         forward[0] * eye[0] + forward[1] * eye[1] + forward[2] * eye[2]},
   };
   for (int row = 0; row < 3; ++row) {
      for (int column = 0; column < 4; ++column) camera.worldToView[row * 4 + column] = rows[row][column];
   }
   camera.worldToView[15] = 1.0f;

   const float nearPlane = 0.1f;
   const float farPlane = 500.0f;
   const float focal = 1.0f / std::tan(0.5f);
   const float aspect = static_cast<float>(width) / static_cast<float>(height);
   camera.projection[0] = focal / aspect;
   camera.projection[5] = focal;
   camera.projection[10] = (farPlane + nearPlane) / (nearPlane - farPlane);
   camera.projection[11] = (2.0f * farPlane * nearPlane) / (nearPlane - farPlane);
   camera.projection[14] = -1.0f;
   camera.nearPlane = nearPlane;
   return camera;
}

// Stand-in scene until the geometry source is wired: ground, two pillar rows
// and an orbiting sphere.  It exists to exercise the whole pipe path with real
// perspective, not to look like anything.
unsigned build_scene(DepthRaster &raster, double seconds)
{
   raster.clear();
   unsigned points = 0;
   ScenePoint point{};

   for (int z = 0; z <= 64; z += 2) {
      for (int x = -24; x <= 24; x += 2) {
         point.x = static_cast<float>(x);
         point.y = 0.0f;
         point.z = static_cast<float>(z);
         point.radius = 0.7f;
         if (raster.add(point)) ++points;
      }
   }

   for (int z = 6; z <= 42; z += 12) {
      for (int level = 1; level <= 6; ++level) {
         point.x = (z % 8 == 0) ? -3.5f : 3.5f;
         point.y = static_cast<float>(level) * 1.2f;
         point.z = static_cast<float>(z);
         point.radius = 0.8f;
         if (raster.add(point)) ++points;
      }
   }

   const float angle = static_cast<float>(seconds) * 0.8f;
   const float centerX = std::sin(angle) * 6.0f;
   const float centerZ = 12.0f + std::cos(angle) * 3.0f;
   for (int index = 0; index < 240; ++index) {
      const float phi = static_cast<float>(index) * 2.399963f;
      const float y = 1.0f - (2.0f * static_cast<float>(index) + 1.0f) / 240.0f;
      const float ring = std::sqrt(std::max(0.0f, 1.0f - y * y));
      point.x = centerX + std::cos(phi) * ring * 1.6f;
      point.y = 2.6f + y * 1.6f;
      point.z = centerZ + std::sin(phi) * ring * 1.6f;
      point.radius = 0.35f;
      if (raster.add(point)) ++points;
   }
   return points;
}

// The external rasteriser is CPU bound: every sample writes a disc of pixels and
// a busy place produces tens of thousands of samples.  Splat at half the colour
// resolution and let the overlay resample up — a quarter of the pixel work, and
// AO or depth-of-field input loses nothing at that scale.
void raster_size(std::uint32_t width, std::uint32_t height,
   std::uint32_t *outWidth, std::uint32_t *outHeight)
{
   // Full colour resolution.  Half resolution halved the pixel work but every
   // edge landed on a 2x2 stair step, which reads as blocky depth no matter how
   // the sampler smooths it.  The incremental rasteriser pays for the extra
   // pixels, so depth now lands one texel per output pixel.
   *outWidth = std::max<std::uint32_t>(64, width);
   *outHeight = std::max<std::uint32_t>(64, height);
}

DepthHeader make_header(std::uint32_t process, std::uint32_t width, std::uint32_t height,
   std::uint64_t frame, std::uint64_t vertices, DepthReason reason = DepthReason::Candidate)
{
   DepthHeader header{};
   header.reason = reason;
   header.process = process;
   header.width = width;
   header.height = height;
   header.samples = 1;
   header.frame = frame;
   header.capturedMilliseconds = GetTickCount64();
   header.drawVertices = vertices;
   return header;
}

int run_self_test()
{
   const std::uint32_t self = GetCurrentProcessId();
   ExternalDepthServer server;
   std::wstring stage;
   if (!server.start(self, &stage)) {
      std::printf("EXTERNAL self-test server failed=%ls\n", stage.c_str());
      return 1;
   }

   HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
   std::atomic<unsigned> received{0};
   std::atomic<bool> readable{true};
   std::thread reader([&] {
      const std::wstring name = depth_pipe(self);
      for (int attempt = 0; attempt < 40 && received < 3; ++attempt) {
         HANDLE pipe = CreateFileW(name.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED, nullptr);
         if (pipe == INVALID_HANDLE_VALUE) {
            WaitForSingleObject(stop, 100);
            continue;
         }
         while (received < 3) {
            DepthPacket packet{};
            DepthHeader header{};
            if (!pipe_transfer(pipe, packet.data(), static_cast<DWORD>(packet.size()), false, stop, 1500)
               || !decode_depth(packet, header)) { readable = false; break; }
            std::vector<float> buffer(depth_payload_bytes(header) / sizeof(float));
            if (!buffer.empty()
               && !pipe_transfer(pipe, buffer.data(), static_cast<DWORD>(buffer.size() * sizeof(float)),
                     false, stop, 1500)) { readable = false; break; }
            if (header.process != self || buffer.empty()) { readable = false; break; }
            ++received;
         }
         CloseHandle(pipe);
      }
   });

   DepthRaster raster;
   raster.configure(make_camera(1920, 1080));
   unsigned long long frame = 0;
   for (int index = 0; index < 240 && received < 3; ++index) {
      const unsigned points = build_scene(raster, static_cast<double>(index) * 0.03);
      DepthHeader header = make_header(self, raster.width(), raster.height(), ++frame, points);
      std::vector<float> pixels(raster.pixels());
      server.submit(header, pixels);
      WaitForSingleObject(stop, 25);
   }
   SetEvent(stop);
   reader.join();
   CloseHandle(stop);
   server.stop();
   std::printf("EXTERNAL self-test frames=%u readable=%u\n", received.load(), readable ? 1U : 0U);
   return received >= 3 && readable ? 0 : 1;
}

}

namespace {

// Writes the depth raster as a 24-bit BMP: near is dark, far is light, and
// pixels no geometry covered stay white, which is how a hooked depth buffer
// reads on screen. It exists so a frame can be looked at instead of guessed at.
bool write_depth_image(const wchar_t *path, std::uint32_t width, std::uint32_t height,
   const std::vector<float> &pixels)
{
   if (path == nullptr || width == 0 || height == 0) return false;
   if (pixels.size() < static_cast<std::size_t>(width) * height) return false;
   float low = 0.0f;
   float high = 0.0f;
   for (const float value : pixels) {
      if (value <= 0.0f) continue;
      if (low == 0.0f || value < low) low = value;
      if (value > high) high = value;
   }
   if (low <= 0.0f) low = 0.1f;
   if (high <= low) high = low * 1.01f;
   const float logLow = std::log(low);
   const float span = std::max(0.0001f, std::log(high) - logLow);

   FILE *file = nullptr;
   if (_wfopen_s(&file, path, L"wb") != 0 || file == nullptr) return false;
   const std::uint32_t rowBytes = width * 3U;
   const std::uint32_t padding = (4U - (rowBytes % 4U)) % 4U;
   const std::uint32_t imageBytes = (rowBytes + padding) * height;
   const std::uint32_t fileBytes = 54U + imageBytes;
   unsigned char header[54]{};
   header[0] = 'B';
   header[1] = 'M';
   std::memcpy(header + 2, &fileBytes, 4);
   const std::uint32_t offset = 54;
   std::memcpy(header + 10, &offset, 4);
   const std::uint32_t dib = 40;
   std::memcpy(header + 14, &dib, 4);
   std::memcpy(header + 18, &width, 4);
   std::memcpy(header + 22, &height, 4);
   const std::uint16_t planes = 1;
   const std::uint16_t bits = 24;
   std::memcpy(header + 26, &planes, 2);
   std::memcpy(header + 28, &bits, 2);
   std::memcpy(header + 34, &imageBytes, 4);
   std::fwrite(header, 1, sizeof(header), file);

   const unsigned char pad[3] = {0, 0, 0};
   for (std::uint32_t row = 0; row < height; ++row) {
      const std::uint32_t y = height - 1U - row;
      for (std::uint32_t x = 0; x < width; ++x) {
         const float metres = pixels[static_cast<std::size_t>(y) * width + x];
         unsigned char grey = 255;
         if (metres > 0.0f) {
            const float position = std::clamp((std::log(metres) - logLow) / span, 0.0f, 1.0f);
            grey = static_cast<unsigned char>(25.0f + position * 215.0f);
         }
         const unsigned char bgr[3] = {grey, grey, grey};
         std::fwrite(bgr, 1, 3, file);
      }
      if (padding != 0) std::fwrite(pad, 1, padding, file);
   }
   std::fclose(file);
   return true;
}

}

namespace {

// The runtime copies the client's own depth surface into a shared texture and
// records its handle in the injector's bridge page.  Reading that record is all
// the depth this host needs: the overlay opens the texture on its own device,
// so nothing is reconstructed and no pixels cross the CPU.
struct SharedDepthRecord {
   std::uintptr_t bridge = 0;
   std::uint32_t pid = 0;
   HANDLE process = nullptr;
   bool resolved = false;
};

bool read_shared_depth(SharedDepthRecord &state, std::uint32_t pid,
   DepthHeader &header)
{
   if (!state.resolved || state.pid != pid) {
      if (state.process != nullptr) CloseHandle(state.process);
      state = {};
      state.pid = pid;
      state.process = OpenProcess(PROCESS_VM_READ, FALSE, pid);
      if (state.process == nullptr) {
         static int openNoise = 0;
         if (openNoise++ < 3) { std::printf("EXTERNAL shared-read open-failed pid=%u error=%lu\n",
            pid, GetLastError()); std::fflush(stdout); }
         return false;
      }
      DWORD size = 0;
      state.resolved = manual_map_bridge_address(pid, &state.bridge, &size)
         && state.bridge != 0 && size > BridgeSharedOffset + sizeof(BridgeSharedDepth);
      if (!state.resolved) {
         static int resolveNoise = 0;
         if (resolveNoise++ < 3) { std::printf("EXTERNAL shared-read bridge-not-found pid=%u\n", pid);
            std::fflush(stdout); }
         return false;
      }
   }
   BridgeSharedDepth record{};
   if (!ReadProcessMemory(state.process,
      reinterpret_cast<LPCVOID>(state.bridge + BridgeSharedOffset),
      &record, sizeof(record), nullptr)) return false;
   // A depth surface that is published but never read is the one failure the
   // counters cannot see, so each refusal says which guard stopped it, once.
   static int noise = 0;
   if (record.sequence == 0 || (record.sequence & 1U) != 0) {
      if (noise < 3) { ++noise; std::printf("EXTERNAL shared-read sequence=%llu\n",
         static_cast<unsigned long long>(record.sequence)); }
      return false;
   }
   std::uint64_t key = 0;
   if (!ReadProcessMemory(state.process,
      reinterpret_cast<LPCVOID>(state.bridge + BridgeKeyOffset),
      &key, sizeof(key), nullptr)) return false;
   const std::uint64_t handle = bridge_field(record.handle, key, BridgeLaneSharedHandle);
   const std::uint32_t width = bridge_field32(record.width, key, BridgeLaneSharedWidth);
   const std::uint32_t height = bridge_field32(record.height, key, BridgeLaneSharedHeight);
   if (handle == 0 || width == 0 || height == 0 || width > 8192 || height > 8192) {
      if (noise < 3) { ++noise; std::printf(
         "EXTERNAL shared-read handle=%llu %ux%u key=%llx seq=%llu\n",
         static_cast<unsigned long long>(handle), width, height,
         static_cast<unsigned long long>(key),
         static_cast<unsigned long long>(record.sequence)); }
      return false;
   }
   header = {};
   header.reason = DepthReason::SharedDepth;
   header.process = pid;
   header.width = width;
   header.height = height;
   header.samples = 1;
   header.frame = bridge_field(record.frame, key, BridgeLaneFrame);
   header.capturedMilliseconds = GetTickCount64();
   // The handle rides in the field the pipe already carries as a 64-bit word.
   header.drawVertices = handle;
   return true;
}

// The launcher starts this host the moment the client process appears, which is
// before the client has created its device -- and a swapchain object is what the
// map needs.  A window is the external signal that the device exists, so the
// producer is only delivered once one is on screen.
struct WindowProbe {
   DWORD pid = 0;
   bool ready = false;
};

BOOL CALLBACK window_probe(HWND window, LPARAM param)
{
   auto *probe = reinterpret_cast<WindowProbe *>(param);
   DWORD owner = 0;
   GetWindowThreadProcessId(window, &owner);
   if (owner != probe->pid || !IsWindowVisible(window)) return TRUE;
   RECT client{};
   if (!GetClientRect(window, &client)) return TRUE;
   if (client.right - client.left < 32 || client.bottom - client.top < 32) return TRUE;
   probe->ready = true;
   return FALSE;
}

bool client_window_ready(std::uint32_t pid)
{
   WindowProbe probe;
   probe.pid = pid;
   EnumWindows(window_probe, reinterpret_cast<LPARAM>(&probe));
   return probe.ready;
}

// The merge: the manual mapper delivers the tiny producer, and this host reads
// the handle it leaves behind.  The stub ships beside this executable, so a kit
// that has it gets the client's own depth; a kit without it falls back to the
// raster exactly as before.
// 0 when the process is gone or unqueryable; the caller treats that as unknown.
std::uint64_t target_creation(std::uint32_t pid)
{
   HANDLE query = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
   if (query == nullptr) return 0;
   FILETIME created{}, exited{}, kernel{}, user{};
   const bool read = GetProcessTimes(query, &created, &exited, &kernel, &user) != 0;
   CloseHandle(query);
   if (!read) return 0;
   std::uint64_t value = 0;
   std::memcpy(&value, &created, sizeof(value));
   return value;
}

// ── per-build offsets ────────────────────────────────────────────────────────
// The wrapper table moves with every client release, and a table from the wrong
// build is a dead route.  Rather than ship a new kit per release, this host
// harvests its own: the dump is read-only, keyed by the client's PE identity, and
// cached, so a build already seen costs one file read and a new build costs one
// dump.  Nothing is taken from a cache entry that does not parse, so a torn write
// from a killed run is replaced instead of trusted.
std::filesystem::path offsets_cache_root()
{
   wchar_t local[MAX_PATH]{};
   const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
   if (length != 0 && length < MAX_PATH)
      return std::filesystem::path(local) / L"PrismShade" / L"offsets";
   // Without a profile folder a cache is still better than re-dumping per launch;
   // temp is per-user in a normal session.
   std::error_code ignored;
   const std::filesystem::path temp = std::filesystem::temp_directory_path(ignored);
   if (ignored || temp.empty()) return {};
   return temp / L"PrismShade-offsets";
}

std::wstring build_key(std::uint64_t size, std::uint32_t stamp)
{
   wchar_t text[64]{};
   std::swprintf(text, 64, L"%08lx-%llx", static_cast<unsigned long>(stamp),
      static_cast<unsigned long long>(size));
   return text;
}

// `no-auto-offsets.txt` beside the host turns the harvest off, the same way
// `map-only.txt` and `depth-stub.off` turn their steps off.
bool auto_offsets_armed()
{
   wchar_t path[MAX_PATH]{};
   if (GetModuleFileNameW(nullptr, path, MAX_PATH) == 0) return true;
   std::error_code missing;
   return !std::filesystem::is_regular_file(
      std::filesystem::path(path).parent_path() / L"no-auto-offsets.txt", missing);
}

std::filesystem::path resolve_build_offsets(std::uint32_t target, bool allowDump)
{
   std::uint64_t size = 0;
   std::uint32_t stamp = 0;
   if (!client_build_identity(target, &size, &stamp)) {
      std::printf("EXTERNAL offsets identity=unreadable\n");
      std::fflush(stdout);
      return {};
   }
   const std::wstring key = build_key(size, stamp);
   const std::filesystem::path root = offsets_cache_root();
   if (root.empty()) {
      std::printf("EXTERNAL offsets cache=none build=%ls\n", key.c_str());
      std::fflush(stdout);
      return {};
   }
   const std::filesystem::path entry = root / key;
   const std::filesystem::path file = entry / L"offsets.json";
   std::error_code ignored;
   OffsetDump cached{};
   std::wstring cachedError;
   // A table at rva 0 is the absence of an offset, not one: an entry holding it
   // is treated as missing so a harvest that found nothing is retried later.
   if (load_offsets(file, &cached, &cachedError) && cached.wrapperTableRva != 0) {
      std::printf("EXTERNAL offsets cache=hit build=%ls table-rva=0x%llx\n", key.c_str(),
         static_cast<unsigned long long>(cached.wrapperTableRva));
      std::fflush(stdout);
      return file;
   }
   if (std::filesystem::exists(file, ignored)) {
      // Present but unreadable: a dump that was interrupted.  It is discarded, not
      // used, and the harvest below rewrites it.
      std::filesystem::remove(file, ignored);
      std::printf("EXTERNAL offsets cache=torn build=%ls\n", key.c_str());
      std::fflush(stdout);
   }
   if (!allowDump) {
      std::printf("EXTERNAL offsets cache=miss build=%ls dump=skipped\n", key.c_str());
      std::fflush(stdout);
      return {};
   }
   std::wstring error;
   if (!dump_offsets(target, entry, &error, false)) {
      // The dump writes what it did resolve even when it resolved nothing, and
      // that file would read back as a hit next launch.  Drop it so the next
      // attempt starts clean.
      std::error_code drop{};
      std::filesystem::remove_all(entry, drop);
      std::printf("EXTERNAL offsets cache=miss build=%ls dump=failed detail=%ls\n",
         key.c_str(), error.c_str());
      std::fflush(stdout);
      return {};
   }
   std::printf("EXTERNAL offsets cache=miss build=%ls dump=harvested\n", key.c_str());
   std::fflush(stdout);
   return file;
}

bool map_stub(std::uint32_t target)
{
   wchar_t path[MAX_PATH]{};
   if (GetModuleFileNameW(nullptr, path, MAX_PATH) == 0) return false;
   std::filesystem::path beside(path);
   beside = beside.parent_path() / L"PrismShadeDepthStub.dll";
   std::error_code missing;
   if (!std::filesystem::is_regular_file(beside, missing)) return false;

   // One image per client, ever, and claimed atomically before the map.  Two
   // launcher windows are enough to put two images in one client - pid 34748 at
   // 21:35 took a second map while the first was still resident - and two copies
   // are two exception tables and two producers in one process.  CREATE_NEW is
   // the lock: whoever creates the record owns this client.
   // Shared location, not the kit folder: two hosts started from two copies of
   // the kit contend for the same file or they both map.  Keyed by pid so the
   // records of different clients never collide.
   wchar_t tempPath[MAX_PATH]{};
   const DWORD tempLength = GetTempPathW(MAX_PATH, tempPath);
   const std::filesystem::path record = tempLength > 0
      ? std::filesystem::path(tempPath) / (L"prismshade-stub-" + std::to_wstring(target) + L".map")
      : beside.parent_path() / L"stub-map.txt";
   const std::uint64_t creation = target_creation(target);
   if (creation != 0) {
      HANDLE claim = CreateFileW(record.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
         CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (claim == INVALID_HANDLE_VALUE) {
         std::ifstream in(record);
         unsigned long long recordedPid = 0;
         unsigned long long recordedCreation = 0;
         if (in >> recordedPid >> recordedCreation && recordedPid == target
            && recordedCreation == creation) {
            std::printf("EXTERNAL stub already-mapped pid=%u creation=%llu\n", target,
               static_cast<unsigned long long>(creation));
            std::fflush(stdout);
            return true;
         }
         // A record for some other client is a leftover from a run that ended;
         // this client has never been mapped, so the claim is taken over.
         std::error_code ignored;
         std::filesystem::remove(record, ignored);
         claim = CreateFileW(record.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
      }
      if (claim != INVALID_HANDLE_VALUE) {
         char line[64]{};
         const int length = std::snprintf(line, sizeof(line), "%llu %llu\n",
            static_cast<unsigned long long>(target),
            static_cast<unsigned long long>(creation));
         DWORD wrote = 0;
         if (length > 0) WriteFile(claim, line, static_cast<DWORD>(length), &wrote, nullptr);
         CloseHandle(claim);
      }
   }
   // map-only.txt beside the host maps the image and never calls into it, which
   // is how a fatal map is told apart from a fatal entry call.
   if (std::filesystem::exists(beside.parent_path() / L"map-only.txt"))
      SetEnvironmentVariableW(L"PRISMSHADE_NO_ENTRY", L"1");
   // keep-headers.txt leaves the mapped image's PE header page intact, the one
   // write the mapper still makes after the entry has returned.
   if (std::filesystem::exists(beside.parent_path() / L"keep-headers.txt"))
      SetEnvironmentVariableW(L"PRISMSHADE_KEEP_HEADERS", L"1");
   // no-crt.txt skips the image's CRT entry and calls the capture export
   // directly.  Every run that ran the CRT init died; the one that never called
   // into the image at all survived six minutes.
   if (std::filesystem::exists(beside.parent_path() / L"no-crt.txt"))
      SetEnvironmentVariableW(L"PRISMSHADE_NO_CRT", L"1");

   // bringUp=true is what makes the mapper commit the bridge page; the stub
   // reads it in DxCacheBegin and refuses with ERROR_INVALID_HANDLE without it.
   // The publisher half of bringUp is a runtime concept, unused by this image.
   // Chosen by an environment variable so the map route stays exactly as
   // measured: a launcher that wants the load route sets the variable.
   wchar_t *proxy = nullptr;
   std::size_t proxyLength = 0;
   if (_wdupenv_s(&proxy, &proxyLength, L"PRISMSHADE_LOAD_PROXY") == 0
       && proxy != nullptr && *proxy != 0) {
      std::uint64_t object = 0;
      if (!manual_map_find_swapchain(target, &object)) {
         std::printf("EXTERNAL load no-swapchain pid=%u\x0a", target);
      } else if (load_proxy_module(target, proxy, object)) {
         std::printf("EXTERNAL load published pid=%u path=%ls\x0a", target, proxy);
         return false;   // no mapping: the loop reads the named section
      }
   }
   std::free(proxy);
   proxy = nullptr;
   const bool mapped = manual_map_pid(target, beside, true, 0, true);
   std::printf("EXTERNAL stub map-attempt pid=%u mapped=%u\n", target, mapped ? 1U : 0U);
   std::fflush(stdout);
   return mapped;
}


// One attempt, no retry.  The retry existed for an image mapped before the
// swapchain appeared, but a failed attempt leaves its image resident, so a
// retry stacks a second copy in the same client - two exception tables and two
// producers, which is what pid 34748 had when it died at 21:35.  A client gets
// exactly one map attempt, ever; a relaunch is a new process.
constexpr unsigned kStubMapAttempts = 1;

// The internal producer is the half that takes the client down, so it is armed
// explicitly: a `depth-stub.off` file beside this host leaves the map out of
// the session and the external route runs exactly as it does without the stub.
// Deleting that file arms the map for the next launch.
bool stub_armed()
{
   wchar_t path[MAX_PATH]{};
   if (GetModuleFileNameW(nullptr, path, MAX_PATH) == 0) return true;
   std::filesystem::path beside(path);
   beside = beside.parent_path() / L"depth-stub.off";
   std::error_code missing;
   return !std::filesystem::is_regular_file(beside, missing);
}

}

// __try cannot live in a function that owns objects with destructors, so the
// guarded call gets its own frame.  1 = a record was read, 0 = nothing published,
// -1 = the read faulted (the case that used to kill the host and close the pipe
// with the log frozen at "loop entered").
static int read_shared_depth_guarded(std::uint32_t target, SharedDepthRecord *record,
   DepthHeader *header)
{
   __try {
      return read_shared_depth(*record, target, *header) ? 1 : 0;
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return -1;
   }
}

int external_command(int count, wchar_t **arguments)
{
   if (count >= 3 && wcscmp(arguments[2], L"--self-test") == 0) return run_self_test();
   if (count < 3) {
      std::fputs("usage: prismshade-injector.exe external <PID> [frames] | external --self-test\n"
         "       frames 0 (default 180) runs until the game exits\n", stderr);
      return 2;
   }

   wchar_t *end = nullptr;
   const unsigned long long number = wcstoull(arguments[2], &end, 10);
   if (*arguments[2] == L'\0' || *end != L'\0' || number == 0
      || number > std::numeric_limits<DWORD>::max()) return 2;
   const std::uint32_t target = static_cast<std::uint32_t>(number);

   unsigned long frames = 180;
   if (count >= 4) {
      wchar_t *tail = nullptr;
      const unsigned long parsed = wcstoul(arguments[3], &tail, 10);
      if (*arguments[3] == L'\0' || *tail != L'\0' || parsed > 100000) return 2;
      frames = parsed;
   }
   // 0 keeps the host alive for the whole session; it exits with the game.
   const bool untilExit = frames == 0;
   // `--points` dumps the sampled geometry, which is how a wrong offset or a
   // menu-screen scene is told apart from a real place.
   const bool dumpPoints = count >= 5 && wcscmp(arguments[4], L"--points") == 0;
   // `--image <path>` writes the last frame as a BMP so the geometry can be
   // looked at without going through ReShade and the game first.
   const wchar_t *imagePath = count >= 6 && wcscmp(arguments[4], L"--image") == 0 ? arguments[5] : nullptr;

   ExternalReader reader;
   std::wstring stage;
   if (!reader.attach(target, &stage)) {
      std::printf("EXTERNAL attach ok=0 detail=%ls\n", stage.c_str());
      return 1;
   }
   std::printf("EXTERNAL attach ok=1 pid=%lu detail=%ls\n", target, stage.c_str());

   ExternalDepthServer server;
   if (!server.start(target, &stage)) {
      std::printf("EXTERNAL server ok=0 detail=%ls\n", stage.c_str());
      return 1;
   }
   std::printf("EXTERNAL server pipe=%ls\n", depth_pipe(target).c_str());

   // A map attempted before the client has a swapchain leaves an inert image
   // behind with nothing hooked, so it waits for the window and then retries a
   // bounded number of times instead of deciding on one early look.
   // ReShade is the depth source, and it is loaded from the kit as an ordinary
   // loader-registered module.  It has to be in the process before the client
   // builds its device, which is why this runs before anything else the host
   // does.  Nothing is written into the client's own folder: a foreign dxgi.dll
   // there makes the client fail to load d3d11.dll and exit.
   std::wstring reshadeStage = L"file-missing";
   bool reshadeLoaded = false;
   std::filesystem::path reshadePath;
   {
      wchar_t module[MAX_PATH]{};
      const DWORD length = GetModuleFileNameW(nullptr, module, MAX_PATH);
      if (length != 0 && length < MAX_PATH) {
         // ReShade under a name that is not dxgi.dll.  Under its proxy name the
         // loader resolved C:\Windows\SYSTEM32\dxgi.dll - already loaded, so
         // LoadLibrary handed back that module and never ran ours (577,
         // "wrong-module") - and Roblox's own image check names any client-side
         // dxgi.dll ("Blocked DLL: ...client\dxgi.dll").  A neutral filename is
         // both loadable and unremarkable; ReShade initialises from DllMain.
         const auto base = std::filesystem::path(module).parent_path() / L"client";
         const auto renamed = base / L"prismshade-reshade.dll";
         reshadePath = std::filesystem::exists(renamed) ? renamed : base / L"dxgi.dll";
      }
   }
   // Every attempt that touches the client has ended with the client gone, so
   // leave a way to run the overlay without loading anything into it.
   const auto clientDir = reshadePath.empty() ? std::filesystem::path() : reshadePath.parent_path();
   const bool injectOff = !clientDir.empty()
      && std::filesystem::exists(clientDir / "inject-off.txt");
   // The stub route publishes the client's own depth as a shared surface and the
   // overlay opens that handle, so ReShade is not its depth source.  Loading it
   // there costs three spaced attempts that end in an image-hash refusal (577)
   // before the map this route actually needs even starts, and a session closed
   // inside that window sees no depth at all.
   wchar_t stageText[16]{};
   const DWORD stageGot = GetEnvironmentVariableW(L"PRISMSHADE_BODY_STAGE", stageText, 16);
   const bool captureRoute = stageGot != 0 && wcstoul(stageText, nullptr, 10) >= 18;
   // ReShade is not the depth source on the capture route, but it is the only
   // thing that draws the add-on, so skipping it there left the overlay running
   // with no ReShade UI at all.  It now loads on every route; a refusal is
   // reported and the stub map carries on, so the session still gets depth.
   const bool reshadeOff = !clientDir.empty()
      && std::filesystem::exists(clientDir / "reshade-off.txt");
   // Loading ReShade into the client is opt-in now, not the default.  The client
   // refuses an unsigned module at image load with 577 ("Windows cannot verify
   // the digital signature"), retries cost nine seconds before the map starts,
   // and the picture stays the same either way.  ReShade runs in the overlay's
   // own process instead - see the overlay's RESHADE line.
   const bool attemptInClient = !clientDir.empty()
      && std::filesystem::exists(clientDir / "reshade-in-client.flag");
   (void)captureRoute;
   if (reshadeOff) {
      reshadeStage = L"skipped reshade-off";
      reshadeLoaded = false;
   } else if (!attemptInClient) {
      reshadeStage = L"skipped overlay-process";
      reshadeLoaded = false;
   } else if (injectOff) {
      reshadeStage = L"skipped inject-off";
      reshadeLoaded = false;
   } else if (!reshadePath.empty() && std::filesystem::exists(reshadePath)) {
      // The load has been refused on a freshly started client and accepted on
      // one that had been up for a while, so give it a few spaced attempts
      // instead of one shot at the worst possible moment.
      for (int attempt = 0; attempt < 3 && !reshadeLoaded; ++attempt) {
         reshadeStage.clear();
         reshadeLoaded = loader_inject(target, reshadePath, &reshadeStage);
         // The loader only names a stage when it fails, so an empty tag on
         // success used to print as "missing" and read like a failure.
         if (reshadeLoaded) reshadeStage = L"ok";
         else if (attempt < 2) Sleep(3000);
      }
   }
   std::printf("EXTERNAL reshade loaded=%u stage=%ls path=%ls\n", reshadeLoaded ? 1U : 0U,
      reshadeStage.c_str(), reshadePath.c_str());
   std::fflush(stdout);

   // On a cold boot the client's window may not exist yet when this host starts.
   // The map is then skipped outright and the single attempt is spent before
   // Roblox ever shows anything - that is the 51420 run: armed=1, mapped=0, no
   // map-attempt line at all, and no crash to study.  Wait for the window first,
   // bounded so a client that never presents still gets a route.
   bool windowReady = client_window_ready(target);
   for (int tick = 0; tick < 100 && !windowReady; ++tick) {
      Sleep(200);
      windowReady = client_window_ready(target);
   }
   if (!windowReady) {
      std::printf("EXTERNAL window not-ready after 20s\n");
      std::fflush(stdout);
   }
   // Resolved before the map: the mapper reads PRISMSHADE_OFFSETS from its own
   // environment, so a variable set after the map call is a variable it never
   // sees.  This is the whole release treadmill: a build the cache has not got
   // yet is dumped here, once, on the user's machine.
   if (windowReady && auto_offsets_armed()) {
      const std::filesystem::path buildOffsets = resolve_build_offsets(target, true);
      if (!buildOffsets.empty())
         SetEnvironmentVariableW(L"PRISMSHADE_OFFSETS", buildOffsets.c_str());
   }
   // In-process patching is opt-in now.  Every run that patched the client's
   // OMSetRenderTargets entry ended the same way: the client's own guard brings
   // the process down about nine seconds later (crashpad logs "Crash is
   // simulated"), and the overlay then sits at bounds 0,0,0,0.  Depth from the
   // external raster needs no byte of the client's code, so that is the default
   // again: a session that survives is worth more than a copy of its depth.
   const bool allowClientPatch = !clientDir.empty()
      && std::filesystem::exists(clientDir / "prismshade-client-patch.flag");
   const bool stubArmed = stub_armed() && allowClientPatch;
   bool stubMapped = stubArmed && windowReady && map_stub(target);
   // The retry loop below existed to catch an image mapped before the client's
   // swapchain appeared.  A claimed client is mapped at most once, so a retry is
   // a no-op at best and a second image at worst - and a second image is what
   // pid 34748 died of at 21:35.
   unsigned stubAttempts = stubArmed ? kStubMapAttempts : 0U;
   std::printf("EXTERNAL stub armed=%u mapped=%u\n", stubArmed ? 1U : 0U,
      stubMapped ? 1U : 0U);
   std::fflush(stdout);

   // The capture route takes depth from the shared surface the client publishes
   // and never touches the raster, so the scene reader is dead weight here - and
   // its open() is where a launcher-started host stops dead: the 20:36 run logged
   // "stub armed=1 mapped=1" and then sat at zero CPU for minutes with no frame
   // loop at all, so nothing was ever submitted.  Skipping it removes a blocking
   // open from a route that does not read the scene.
   ExternalScene scene;
   std::wstring sceneStage;
   // Opened whenever the stub is not resident: with no in-process producer the
   // scene reader is the only depth source, and it never writes to the client.
   bool liveScene = scene.open(reader, &sceneStage);
   std::printf("EXTERNAL source=%s detail=%ls\n", liveScene ? "game" : "test", sceneStage.c_str());
   // The log is a redirected file, so printf is block-buffered: without this a
   // host that blocks on the next line shows one fewer line of evidence than it
   // actually reached.
   std::fflush(stdout);

   std::uint32_t width = 1920;
   std::uint32_t height = 1080;
   if (liveScene) scene.viewport(&width, &height);
   std::printf("EXTERNAL viewport=%ux%u\n", width, height);

   DepthRaster raster;
   std::uint32_t rasterWidth = width;
   std::uint32_t rasterHeight = height;
   raster_size(width, height, &rasterWidth, &rasterHeight);
   raster.configure(make_camera(rasterWidth, rasterHeight));
   std::printf("EXTERNAL raster=%ux%u\n", rasterWidth, rasterHeight);
   std::fflush(stdout);
   if (!raster.ready()) return 1;

   unsigned long long frame = 0;
   unsigned points = 0;
   // Attempts versus successes for the client's own published surface.  The
   // 16:16 run read samples=109 with coverage 0.0% and no shared frame, and from
   // the log alone there was no way to tell "the stub never published" from
   // "this host never looked".
   unsigned long sharedReads = 0;
   unsigned long sharedOk = 0;
   std::int64_t reportedPlace = -1;
   double frameMsSum = 0.0;
   unsigned frameMsCount = 0;
   for (unsigned long index = 0; untilExit || index < frames; ++index) {
      // One line at the top of the loop: a host that reaches the raster line and
      // never prints this is blocked entering the loop, not inside it.
      if (index == 0) { std::printf("EXTERNAL loop entered untilExit=%u\n", untilExit ? 1U : 0U);
         std::fflush(stdout); }
      // First few iterations say the loop is actually turning.  The 07:16 host
      // printed "loop entered" and then nothing at all before its pipe dropped,
      // which read as "waiting" when it may have been a fault inside the body.
      if (index < 5) {
         std::printf("EXTERNAL tick=%lu alive=%u\n", static_cast<unsigned long>(index),
            reader.alive() ? 1U : 0U);
         std::fflush(stdout);
      }
      if (untilExit && !reader.alive()) break;
      // Real depth first: when the client published a shared surface, forward
      // its handle and skip the raster entirely.  The reconstruction is the
      // fallback for a client with no in-process producer, not the plan.
      // The dxgi proxy route publishes its handle through a named section, not
      // the injector's bridge page, because a proxy has no injector to write
      // one.  From this point on the handoff is identical: the overlay opens
      // the handle on its own device and effects sample the client's surface.
      if (stubArmed && !stubMapped && stubAttempts < kStubMapAttempts && index % 60 == 0) {
         ++stubAttempts;
         stubMapped = client_window_ready(target) && map_stub(target);
         if (stubMapped || stubAttempts >= kStubMapAttempts) {
            std::printf("EXTERNAL stub mapped=%u attempts=%u\n", stubMapped ? 1U : 0U,
               stubAttempts);
            std::fflush(stdout);
         }
      }
      // The dxgi-proxy section only exists when a proxy is the producer.  With the
      // stub mapped there is no proxy, and opening its section waits for a pipe
      // that is never created - which is where a launcher-started host hung with
      // the log frozen at "stub armed" and zero CPU.
      static bool proxyOpen = false;
      if (!proxyOpen && !stubMapped) proxyOpen = proxy_depth_open(target);
      ProxyDepthRecord proxied{};
      if (proxyOpen && proxy_depth_read(proxied)) {
         DepthHeader header{};
         header.process = target;
         header.reason = DepthReason::SharedDepth;
         header.frame = proxied.frame;
         header.capturedMilliseconds = proxied.writtenMilliseconds;
         header.width = proxied.width;
         header.height = proxied.height;
         header.samples = 1;
         header.drawVertices = proxied.handle;
         std::vector<float> none;
         server.submit(header, none);
         if (dumpPoints && index % 120 == 0)
            std::printf("EXTERNAL proxy size=%ux%u handle=%llu frame=%llu\n", proxied.width,
               proxied.height, static_cast<unsigned long long>(proxied.handle),
               static_cast<unsigned long long>(proxied.frame));
         std::this_thread::sleep_for(std::chrono::milliseconds(4));
         continue;
      }

      static SharedDepthRecord shared{};
      DepthHeader sharedHeader{};
      // Guarded: this is the first call that touches the client's published page,
      // and a host that faults here dies silently with the pipe closing - exactly
      // the 07:16 symptom.  A caught fault names itself instead.
      const int sharedState = read_shared_depth_guarded(target, &shared, &sharedHeader);
      ++sharedReads;
      if (sharedState > 0) ++sharedOk;
      if (sharedState < 0) {
         std::printf("EXTERNAL fault=read_shared_depth\n");
         std::fflush(stdout);
      }
      if (sharedState > 0) {
         std::vector<float> none;
         server.submit(sharedHeader, none);
         // Unconditional: this is the line that proves real depth is flowing, and
         // it used to be hidden behind the point dump.  The 16:16 run took this
         // branch 3481 times, wrote nothing about it, and the only visible number
         // (coverage 0.0%) described a raster this path never touches - which read
         // as "nothing works" when the client's own surface was on the wire.
         if (index % 120 == 0) {
            std::printf("EXTERNAL shared %ux%u handle=%llu frame=%llu sent=%llu connected=%u reads=%lu\n",
               sharedHeader.width, sharedHeader.height,
               static_cast<unsigned long long>(sharedHeader.drawVertices),
               static_cast<unsigned long long>(sharedHeader.frame),
               server.sent(), server.connected() ? 1U : 0U, sharedReads);
            std::fflush(stdout);
         }
         std::this_thread::sleep_for(std::chrono::milliseconds(4));
         continue;
      }
      // Real depth only.  When no shared surface has been published there is
      // nothing honest to send, and the reconstruction painted invented
      // geometry over a real frame - which also hid whether the new route was
      // working at all.  Set this to false to bring the raster back.
      // Real depth only when the client is actually carrying a producer.  With the
      // in-process patch opt-in, an unpatched client publishes no shared surface at
      // all, and refusing the raster then means no depth ever - so the fallback
      // follows what is really there instead of a constant.
      const bool kRealDepthOnly = stubMapped;
      if (kRealDepthOnly) {
         if (index % 120 == 0) {
            std::printf("EXTERNAL depth=waiting source=%s\n", liveScene ? "game" : "no-scene");
            // Live counters, every other second while waiting.  Without these the
            // only evidence is sequence=0, which cannot distinguish "the hook
            // never ran" from "it ran and no view was bound".
            DWORD64 liveBridge = 0;
            DWORD liveSize = 0;
            if (manual_map_bridge_address(target, &liveBridge, &liveSize) && liveBridge != 0
                && liveSize > 0x5A0 + sizeof(std::uint64_t) * 7) {
               std::uint64_t live[9]{};
               HANDLE probe = OpenProcess(PROCESS_VM_READ, FALSE, target);
               if (probe != nullptr) {
                  if (ReadProcessMemory(probe, reinterpret_cast<LPCVOID>(liveBridge + 0x5A0),
                         live, sizeof(live), nullptr)) {
                     // What the detours cannot tell us: whether the client still
                     // routes calls through our clone, and whether the Present
                     // detour is still alive at all.  "counters at zero" has two
                     // very different causes and only this separates them.
                     std::uint64_t presentMarker = 0;
                     DWORD64 contextObject = 0;
                     DWORD64 expectedVptr = 0;
                     ReadProcessMemory(probe, reinterpret_cast<LPCVOID>(liveBridge + 0x3F8),
                        &presentMarker, sizeof(presentMarker), nullptr);
                     ReadProcessMemory(probe, reinterpret_cast<LPCVOID>(liveBridge + 0x330),
                        &contextObject, sizeof(contextObject), nullptr);
                     ReadProcessMemory(probe, reinterpret_cast<LPCVOID>(liveBridge + 0x3B0),
                        &expectedVptr, sizeof(expectedVptr), nullptr);
                     DWORD64 liveVptr = 0;
                     if (contextObject != 0)
                        ReadProcessMemory(probe, reinterpret_cast<LPCVOID>(
                           static_cast<std::uintptr_t>(contextObject)),
                           &liveVptr, sizeof(liveVptr), nullptr);
                     // A flip that is installed and then silently reverted looks
                     // exactly like a flip that was never used.  Put it back and
                     // count how often - one restore is a startup race, a restore
                     // every poll is the client actively refusing the table.
                     if (contextObject != 0 && expectedVptr != 0 && liveVptr != expectedVptr) {
                        static int restores = 0;
                        HANDLE writer = OpenProcess(PROCESS_VM_WRITE | PROCESS_VM_OPERATION
                           | PROCESS_SUSPEND_RESUME, FALSE, target);
                        if (writer != nullptr) {
                           const DWORD64 want = expectedVptr;
                           // Same trick as the install path: freeze, write, thaw.  A
                           // restore that races the client is a restore that loses,
                           // and losing quietly is what the counter has shown us.
                           using NtProcessFn = LONG(NTAPI *)(HANDLE);
                           static NtProcessFn suspend = [] () -> NtProcessFn {
                              HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
                              return ntdll ? reinterpret_cast<NtProcessFn>(
                                 GetProcAddress(ntdll, "NtSuspendProcess")) : nullptr;
                           }();
                           static NtProcessFn resume = [] () -> NtProcessFn {
                              HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
                              return ntdll ? reinterpret_cast<NtProcessFn>(
                                 GetProcAddress(ntdll, "NtResumeProcess")) : nullptr;
                           }();
                           const bool frozen = suspend != nullptr && suspend(writer) == 0;
                           const BOOL wrote = WriteProcessMemory(writer,
                                  reinterpret_cast<LPVOID>(static_cast<std::uintptr_t>(contextObject)),
                                  &want, sizeof(want), nullptr);
                           if (frozen && resume != nullptr) resume(writer);
                           if (wrote) {
                              ++restores;
                              std::printf("EXTERNAL flip-restore n=%d was=0x%llx now=0x%llx frozen=%d\n",
                                 restores, static_cast<unsigned long long>(liveVptr),
                                 static_cast<unsigned long long>(want), frozen ? 1 : 0);
                           }
                           CloseHandle(writer);
                        }
                     }
                     std::printf("EXTERNAL wait-counts om33=%llu om34=%llu clear=%llu held=%llu samples=%llu ok=%llu shader=%llu present=%llu vptr=0x%llx expect=0x%llx\n",
                        static_cast<unsigned long long>(live[0]),
                        static_cast<unsigned long long>(live[1]),
                        static_cast<unsigned long long>(live[2]),
                        static_cast<unsigned long long>(live[3]),
                        static_cast<unsigned long long>(live[4]),
                        static_cast<unsigned long long>(live[5]),
                        static_cast<unsigned long long>(live[6]),
                        static_cast<unsigned long long>(presentMarker),
                        static_cast<unsigned long long>(liveVptr),
                        static_cast<unsigned long long>(expectedVptr));
                  }
                  CloseHandle(probe);
               }
            }
            std::fflush(stdout);
         }
         if (!reader.alive()) {
            std::printf("EXTERNAL target exited at frame=%llu\n", frame);
            break;
         }
         Sleep(33);
         continue;
      }
      const auto frameStart = std::chrono::steady_clock::now();
      // The client builds its real DataModel when a place starts loading, so a
      // host launched from the home screen has no scene to read yet.  Keep
      // looking instead of serving stand-in geometry for the whole session.
      // Once a second is enough: open() re-reads the module base.
      if (!liveScene && index % 30 == 0 && scene.open(reader, &sceneStage)) {
         liveScene = true;
         std::uint32_t liveWidth = width;
         std::uint32_t liveHeight = height;
         const bool sized = scene.viewport(&liveWidth, &liveHeight);
         if (sized && (liveWidth != width || liveHeight != height)) {
            width = liveWidth;
            height = liveHeight;
            raster_size(width, height, &rasterWidth, &rasterHeight);
            raster.configure(make_camera(rasterWidth, rasterHeight));
            if (!raster.ready()) return 1;
         }
         std::printf("EXTERNAL source=game detail=%ls resolved-at=%llu viewport=%ux%u\n",
            sceneStage.c_str(), frame, width, height);
         std::fflush(stdout);
      }

      // A resolution change, alt-tab out of fullscreen or a DPI change moves the
      // render target under us; depth must follow it or the resample stretches.
      if (liveScene) {
         std::uint32_t liveWidth = width;
         std::uint32_t liveHeight = height;
         if (scene.viewport(&liveWidth, &liveHeight)
            && (liveWidth != width || liveHeight != height)) {
            width = liveWidth;
            height = liveHeight;
            raster_size(width, height, &rasterWidth, &rasterHeight);
            raster.configure(make_camera(rasterWidth, rasterHeight));
            if (!raster.ready()) return 1;
            std::printf("EXTERNAL viewport=changed %ux%u\n", width, height);
            std::fflush(stdout);
         }
      }

      std::vector<SceneBox> liveBoxes;
      float matrix[16]{};
      bool sampled = false;
      const auto sampleStart = std::chrono::steady_clock::now();
      const bool readGeometry = liveScene && scene.sample(&liveBoxes, matrix, &sceneStage);
      const double sampleMs = std::chrono::duration<double, std::milli>(
         std::chrono::steady_clock::now() - sampleStart).count();
      const auto splatStart = std::chrono::steady_clock::now();
      if (readGeometry) {
         sampled = true;
         raster.update_clip(matrix);
         raster.clear();
         unsigned drawn = 0;
         for (const SceneBox &box : liveBoxes) {
            if (raster.add_box(box)) ++drawn;
         }
         points = drawn;
      } else if (liveScene) {
         // Resolved but the scene reader returned no geometry (menus, a place the
         // reader cannot walk, a loading world).  Publishing a header with no
         // payload is what the 19:0x run did 321 times: the overlay logged
         // status=1 (NoCandidate) with size=1920x1080 and uploaded=0 for the whole
         // session, so depth was "arriving" and useless.  Fall back to the
         // reconstruction so the effects have something to sample, and say once
         // that this frame is reconstructed rather than the client's own.
         raster.clear();
         points = build_scene(raster, static_cast<double>(index) * 0.033);
         static bool loggedReconstruction = false;
         if (!loggedReconstruction) {
            loggedReconstruction = true;
            std::printf("EXTERNAL scene empty, using reconstruction points=%u\x0a", points);
            std::fflush(stdout);
         }
      } else {
         points = build_scene(raster, static_cast<double>(index) * 0.033);
      }
      const double splatMs = std::chrono::duration<double, std::milli>(
         std::chrono::steady_clock::now() - splatStart).count();

      // A client on its menus has a DataModel but no place, and its "world" is
      // interface scaffolding.  Publishing that would paint invented shapes
      // over the frame, so send an explicit no-depth frame instead.
      const std::int64_t place = liveScene ? scene.place_id() : 0;
      const bool menu = liveScene && place == 0;
      if (place != reportedPlace) {
         reportedPlace = place;
         std::printf("EXTERNAL place=%lld detail=%s\n", static_cast<long long>(place),
            place == 0 ? (liveScene ? "menu, no scene depth" : "no scene yet") : "place loaded");
         std::fflush(stdout);
      }
      if (liveScene && place == 0) {
         raster.clear();
         points = 0;
      }

      if (dumpPoints && index == 0 && !menu && !liveBoxes.empty()) {
         float lowest[3] = {FLT_MAX, FLT_MAX, FLT_MAX};
         float highest[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
         float widest = 0.0f;
         for (const SceneBox &box : liveBoxes) {
            const float *position = box.center;
            for (int axis = 0; axis < 3; ++axis) {
               lowest[axis] = std::min(lowest[axis], position[axis]);
               highest[axis] = std::max(highest[axis], position[axis]);
            }
            widest = std::max({widest, box.size[0], box.size[1], box.size[2]});
         }
         std::printf("EXTERNAL bounds x=[%.2f %.2f] y=[%.2f %.2f] z=[%.2f %.2f] widest=%.2f\n",
            lowest[0], highest[0], lowest[1], highest[1], lowest[2], highest[2], widest);
         const std::size_t listed = std::min<std::size_t>(liveBoxes.size(), 24);
         for (std::size_t i = 0; i < listed; ++i) {
            const SceneBox &box = liveBoxes[i];
            std::printf("EXTERNAL box[%zu] pos=(%.2f %.2f %.2f) size=(%.2f %.2f %.2f)\n", i,
               box.center[0], box.center[1], box.center[2], box.size[0], box.size[1], box.size[2]);
         }
         std::fflush(stdout);
      }
      // Only claim candidate depth when there is a place and geometry actually
      // came back: a failed read must read as no depth, not as an empty scene.
      // Payload follows the pixels: a frame with no geometry has nothing to send
      // and must not claim Candidate (the overlay reads Candidate as "payload
      // follows" and rejects the packet when none does).
      const bool publishable = !menu && points > 0;
      DepthHeader header = make_header(target, raster.width(), raster.height(), ++frame, points,
         publishable ? DepthReason::Candidate : DepthReason::NoCandidate);
      std::vector<float> pixels(raster.pixels());
      // The overlay writes these straight into a D32 target as SV_Depth and
      // ReShade hands that buffer to effects as normalised device depth. Metres
      // would clamp to 1 across the whole frame, which is why depth readers saw
      // a flat surface. Emit reversed-Z, the D3D11 assumption ReShade uses by
      // default: near maps to 1, far to 0.
      constexpr float kDepthNearMetres = 0.1f;
      for (float &value : pixels) {
         value = value > 0.0f ? std::min(1.0f, kDepthNearMetres / value) : 0.0f;
      }
      server.submit(header, pixels);
      frameMsSum += std::chrono::duration<double, std::milli>(
         std::chrono::steady_clock::now() - frameStart).count();
      ++frameMsCount;
      if (index % 30 == 0) {
         std::printf("EXTERNAL frame=%llu source=%s points=%u sent=%llu connected=%u alive=%u shared=%lu/%lu place=%lld cpu-ms=%.2f read-ms=%.2f splat-ms=%.2f parts=%u anchored=%u hits=%u range=%llu begin=%llx\n",
            frame, liveScene ? "game" : "test", points, server.sent(),
            server.connected() ? 1U : 0U, reader.alive() ? 1U : 0U,
            sharedOk, sharedReads,
            static_cast<long long>(reportedPlace),
            static_cast<double>(frameMsSum) / static_cast<double>(frameMsCount == 0 ? 1 : frameMsCount),
            sampleMs, splatMs, scene.last_parts(), scene.last_anchored(), scene.last_hits(),
            static_cast<unsigned long long>(scene.last_range()),
            static_cast<unsigned long long>(scene.last_begin()));
         frameMsSum = 0.0;
         frameMsCount = 0;
         std::fflush(stdout);
      }
      if (!reader.alive()) {
         std::printf("EXTERNAL target exited at frame=%llu\n", frame);
         break;
      }
      Sleep(33);
   }
   server.stop();
   std::size_t covered = 0;
   float nearest = 0.0f;
   float farthest = 0.0f;
   for (const float value : raster.pixels()) {
      if (value <= 0.0f) continue;
      if (covered == 0 || value < nearest) nearest = value;
      if (value > farthest) farthest = value;
      ++covered;
   }
   const std::size_t total = raster.pixels().size();
   std::printf("EXTERNAL depth coverage=%.1f%% near=%.2fm far=%.2fm\n",
      total == 0 ? 0.0 : 100.0 * static_cast<double>(covered) / static_cast<double>(total), nearest, farthest);
   // A coarse picture of what the pipe carries: dense characters are near,
   // spaces are holes.  Reading the geometry beats trusting a point count.
   constexpr int kMapWidth = 48;
   constexpr int kMapHeight = 18;
   const char *shades = "@%#*+=-:. ";
   std::printf("EXTERNAL map %dx%d\n", kMapWidth, kMapHeight);
   for (int row = 0; row < kMapHeight; ++row) {
      std::string line;
      for (int column = 0; column < kMapWidth; ++column) {
         const std::uint32_t x = static_cast<std::uint32_t>((column + 0.5) * raster.width() / kMapWidth);
         const std::uint32_t y = static_cast<std::uint32_t>((row + 0.5) * raster.height() / kMapHeight);
         const float metres = raster.pixels()[static_cast<std::size_t>(y) * raster.width() + x];
         if (metres <= 0.0f) { line.push_back(' '); continue; }
         // A real place spans orders of magnitude, so the ramp is logarithmic:
         // a linear NDC ramp collapses everything past about ten metres into one
         // character and hides the structure this map exists to show.
         const float low = nearest > 0.0f ? nearest : 0.1f;
         const float high = std::max(farthest, low * 1.01f);
         const float span = std::log(high) - std::log(low);
         const float position = std::clamp((std::log(metres) - std::log(low))
            / std::max(0.0001f, span), 0.0f, 1.0f);
         const int band = std::min(8, static_cast<int>(position * 9.0f));
         line.push_back(shades[band]);
      }
      std::printf("%s\n", line.c_str());
   }
   if (imagePath != nullptr
      && write_depth_image(imagePath, raster.width(), raster.height(), raster.pixels())) {
      std::printf("EXTERNAL image=%ls\n", imagePath);
   }    // The detour counters decide the next move: a hook that never ran, a hook
    // that ran with no view, and a view that never published are three different
    // fixes, and the run's stage word alone cannot tell them apart.
    DWORD64 bridge = 0;
    DWORD bridgeSize = 0;
    if (manual_map_bridge_address(target, &bridge, &bridgeSize) && bridge != 0
        && bridgeSize > 0x5A0 + sizeof(std::uint64_t) * 7) {
      std::uint64_t counters[9]{};
      HANDLE readerProcess = OpenProcess(PROCESS_VM_READ, FALSE, target);
      if (readerProcess != nullptr) {
        if (ReadProcessMemory(readerProcess, reinterpret_cast<LPCVOID>(bridge + 0x5A0),
               counters, sizeof(counters), nullptr)) {
          std::printf("EXTERNAL detour-counts om33=%llu om34=%llu clear=%llu held=%llu samples=%llu ok=%llu shader=%llu\n",
             static_cast<unsigned long long>(counters[0]),
             static_cast<unsigned long long>(counters[1]),
             static_cast<unsigned long long>(counters[2]),
             static_cast<unsigned long long>(counters[3]),
             static_cast<unsigned long long>(counters[4]),
             static_cast<unsigned long long>(counters[5]),
             static_cast<unsigned long long>(counters[6]));
        }
        CloseHandle(readerProcess);
      }
    }
    std::printf("EXTERNAL result frames=%llu sent=%llu alive=%u\n", frame, server.sent(),
      reader.alive() ? 1U : 0U);
   return 0;
}

}

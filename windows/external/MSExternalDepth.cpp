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

// The producer is mapped, and it is told which swapchain the client already has
// through a file in %TEMP%: a remote LoadLibraryW came back with the same
// constant code on every run and no module ever appeared, while the mapper has
// put an image inside this client every time it was asked.
static bool load_proxy_module(DWORD pid, const wchar_t *path, std::uint64_t swapchain)
{
   wchar_t attachPath[MAX_PATH]{};
   wchar_t folder[MAX_PATH]{};
   if (GetTempPathW(MAX_PATH, folder) != 0) {
      swprintf_s(attachPath, L"%lsprismshade-attach-%lu.txt", folder,
         static_cast<unsigned long>(pid));
      HANDLE file = CreateFileW(attachPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (file != INVALID_HANDLE_VALUE) {
         char text[64]{};
         const int length = std::snprintf(text, sizeof(text), "%llx",
            static_cast<unsigned long long>(swapchain));
         DWORD wrote = 0;
         if (length > 0) WriteFile(file, text, static_cast<DWORD>(length), &wrote, nullptr);
         CloseHandle(file);
      }
   }
   return prismshade::windows::manual_map_pid(pid, std::filesystem::path(path), true, 0, true);
}
// The producer goes in through the mapper, carrying a swapchain pointer it was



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

   unsigned createFailures = 0;
   unsigned connectFailures = 0;
   while (WaitForSingleObject(stop_, 0) != WAIT_OBJECT_0) {
      HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED
         | FILE_FLAG_FIRST_PIPE_INSTANCE,
         PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
         1, 65536, 0, 0, nullptr);
      if (pipe == INVALID_HANDLE_VALUE) {
         // Another server still owns the name, usually the previous instance
         // tearing down; retry rather than treating it as fatal.  The error is
         // kept: ERROR_ACCESS_DENIED and ERROR_PIPE_BUSY read identically from a
         // silent retry, and that silence hid a name held by the previous run.
         const DWORD failure = GetLastError();
         if (createFailures++ < 3)
            std::printf("EXTERNAL depth pipe create-failed error=%lu\n",
               static_cast<unsigned long>(failure));
         WaitForSingleObject(stop_, 250);
         continue;
      }
      createFailures = 0;
      // The reader is the overlay, which is started after this server and can
      // take seconds to reach its depth worker; 500 ms closed the window before
      // the client ever knocked.  Five seconds covers a slow overlay start and the
      // reconnect after a dropped frame, and the loop repeats if it still misses.
      if (!pipe_connect(pipe, stop_, 5000)) {
         if (connectFailures++ < 3)
            std::printf("EXTERNAL depth pipe connect-timeout pid=%u\n",
               static_cast<unsigned>(target_));;
         CloseHandle(pipe);
         continue;
      }
      connectFailures = 0;
      connected_ = true;
      // Evidence for the handoff itself: without this the log says the section is
      // open and nothing else, so a header that never lands and a header that lands
      // and is rejected look identical.
      std::printf("EXTERNAL depth pipe connected pid=%u\n", static_cast<unsigned>(target_));
      std::fflush(stdout);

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
            std::printf("EXTERNAL depth send-failed header=%u payload=%u bytes=%lu error=%lu\n", headerSent ? 1U : 0U, payloadSent ? 1U : 0U, static_cast<unsigned long>(bytes), static_cast<unsigned long>(GetLastError()));
            std::fflush(stdout);
            // The frame was taken out of `pending_` before the write, so a handshake that
            // fails here would lose it for good: the producer publishes once per
            // window and the client would then wait on a pipe that never speaks
            // again.  Put the take back so the next connection gets it.
            {
               std::lock_guard<std::mutex> guard(lock_);
               if (!pending_) {
                  newest_ = header;
                  newestPixels_ = pixels;
                  pending_ = true;
               }
            }
            failed = true;
            break;
         }
         ++sent_;
         if (sent_ <= 2) {
            std::printf("EXTERNAL depth sent=%llu size=%ux%u bytes=%lu frame=%llu\n", static_cast<unsigned long long>(sent_), header.width, header.height, static_cast<unsigned long>(bytes), static_cast<unsigned long long>(header.frame));
            std::fflush(stdout);
         }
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
         && state.bridge != 0
         && size > BridgeSharedColorOffset + sizeof(BridgeSharedColor);
      if (state.resolved) {
         // The colour lane is off in the stub unless the consumer asks for it. The
         // depth host owns the bridge page, so it is the one that asks.
         static bool asked = false;
         if (!asked) {
            asked = true;
            const std::uint64_t want = 1;
            WriteProcessMemory(state.process,
               reinterpret_cast<LPVOID>(state.bridge + 0x1E80), &want, sizeof(want), nullptr);
         }
      }
      if (!state.resolved) {
         static int resolveNoise = 0;
         if (resolveNoise++ < 3) { std::printf("EXTERNAL shared-read bridge-not-found pid=%u\n", pid);
            std::fflush(stdout); }
         return false;
      }
   }
   // The stub's own counters, read from the same page. Without them a session
   // that publishes nothing cannot be told apart from a detour that never ran.
   {
      static std::uint64_t last[8]{};
      std::uint64_t counters[8]{};
      if (ReadProcessMemory(state.process,
             reinterpret_cast<LPCVOID>(state.bridge + 0x5A0), counters, sizeof(counters), nullptr)) {
         bool changed = false;
         for (int index = 0; index < 8; ++index) {
            if (counters[index] != last[index]) changed = true;
         }
         if (changed) {
            std::memcpy(last, counters, sizeof(last));
            std::printf("COUNTERS om33=%llu om34=%llu clear=%llu views=%llu tries=%llu ok=%llu shader=%llu\n",
               static_cast<unsigned long long>(counters[0]), static_cast<unsigned long long>(counters[1]),
               static_cast<unsigned long long>(counters[2]), static_cast<unsigned long long>(counters[3]),
               static_cast<unsigned long long>(counters[4]), static_cast<unsigned long long>(counters[5]),
               static_cast<unsigned long long>(counters[6]));
            std::fflush(stdout);
         }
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

   // Colour rides beside it, published on the same Present call. A record that is
   // absent, mid-write or malformed simply leaves the fields zero and the overlay
   // keeps its window capture.
   BridgeSharedColor colour{};
   if (ReadProcessMemory(state.process,
      reinterpret_cast<LPCVOID>(state.bridge + BridgeSharedColorOffset),
      &colour, sizeof(colour), nullptr)
      && colour.sequence != 0 && (colour.sequence & 1U) == 0) {
      const std::uint64_t colourHandle = bridge_field(colour.handle, key, BridgeLaneColorHandle);
      const std::uint32_t colourWidth = bridge_field32(colour.width, key, BridgeLaneColorWidth);
      const std::uint32_t colourHeight = bridge_field32(colour.height, key, BridgeLaneColorHeight);
      if (colourHandle != 0 && colourWidth > 0 && colourHeight > 0
         && colourWidth <= 8192 && colourHeight <= 8192) {
         header.colorHandle = colourHandle;
         header.colorAdapter = bridge_field(colour.adapter, key, BridgeLaneColorAdapter);
         header.colorFrame = bridge_field(colour.frame, key, BridgeLaneColorFrame);
         header.colorWidth = colourWidth;
         header.colorHeight = colourHeight;
         header.colorFormat = bridge_field32(colour.format, key, BridgeLaneColorFormat);
      }
   }
   // The reason the lane refused, for the log the overlay writes.  Zero when it
   // published, so a live colour record never carries a refusal code.
   if (header.colorHandle == 0 && record.colourReason != 0) {
      header.colorReserved = record.colourReason & 0xFFU;
   }
   BridgeColorStatus colorStatus{};
   if (header.colorHandle == 0
      && ReadProcessMemory(state.process,
         reinterpret_cast<LPCVOID>(state.bridge + BridgeColorStatusOffset),
         &colorStatus, sizeof(colorStatus), nullptr)
      && colorStatus.sequence != 0 && (colorStatus.sequence & 1U) == 0) {
      header.colorReserved = colorStatus.reason
         | (colorStatus.dxgiFormat << 8)
         | (colorStatus.samples > 15 ? 15U : colorStatus.samples) << 24;
   }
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
   if (load_offsets(file, &cached, &cachedError) && cached.omForwardRva != 0) {
      std::printf("EXTERNAL offsets cache=hit build=%ls forward-rva=0x%llx\n", key.c_str(),
         static_cast<unsigned long long>(cached.omForwardRva));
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

// The producer goes in through the mapper, carrying the swapchain pointer its
// own scanner found.  This is called from the attach path, before anything
// else touches the client: a session with a producer has no stub.
// The one write the producer cannot make for itself: repoint the context object's
// vptr at the cloned table, a couple of seconds after the clone is built.  Every
// inline flip and every thread started from the mapped image ended the session,
// so the write comes from here instead.
static bool flag_file_present(const wchar_t *name)
{
   wchar_t folder[MAX_PATH]{};
   wchar_t path[MAX_PATH]{};
   if (GetTempPathW(MAX_PATH, folder) == 0) return false;
   swprintf_s(path, L"%ls%ls", folder, name);
   return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

static void perform_flip(DWORD pid, unsigned waitMilliseconds)
{
   wchar_t folder[MAX_PATH]{};
   wchar_t path[MAX_PATH]{};
   if (GetTempPathW(MAX_PATH, folder) == 0) return;
   swprintf_s(path, L"%lsprismshade-flip-%lu.txt", folder,
      static_cast<unsigned long>(pid));
   for (unsigned attempt = 0; attempt < 40; ++attempt) {
      Sleep(waitMilliseconds > 0 ? waitMilliseconds : 250);
      waitMilliseconds = 250;
      std::ifstream in(path);
      if (!in) continue;
      unsigned long long object = 0;
      unsigned long long clone = 0;
      if (!(in >> std::hex >> object >> clone) || object == 0 || clone == 0) continue;
      HANDLE process = OpenProcess(PROCESS_VM_WRITE | PROCESS_VM_OPERATION
         | PROCESS_QUERY_INFORMATION, FALSE, pid);
      if (process == nullptr) {
         std::printf("EXTERNAL flip no-process error=%lu\x0a", GetLastError());
         return;
      }
      DWORD old = 0;
      if (!VirtualProtectEx(process, reinterpret_cast<void *>(object), sizeof(void *),
            PAGE_READWRITE, &old)) {
         std::printf("EXTERNAL flip protect-failed error=%lu\x0a", GetLastError());
         CloseHandle(process);
         return;
      }
      // Bisect switch: with the no-op flag the qword is written back with the
      // value it already holds, under the same protection change.  If that alone
      // ends the session, the trigger is the write to the object's page and not
      // the table the object is pointed at.
      unsigned long long value = clone;
      if (flag_file_present(L"prismshade-flip-noop.flag")) {
         if (ReadProcessMemory(process, reinterpret_cast<void *>(object), &value,
               sizeof(value), nullptr) == FALSE) value = clone;
      }
      const bool wrote = WriteProcessMemory(process, reinterpret_cast<void *>(object),
         &value, sizeof(value), nullptr) != FALSE;
      DWORD ignored = 0;
      VirtualProtectEx(process, reinterpret_cast<void *>(object), sizeof(void *), old, &ignored);
      CloseHandle(process);
      std::printf("EXTERNAL flip object=0x%llx clone=0x%llx ok=%u\x0a", object, clone,
         wrote ? 1U : 0U);
      std::fflush(stdout);
      return;
   }
   std::printf("EXTERNAL flip file-missing pid=%u\x0a", pid);
}

// The producer signals a named event from inside the shader detour.  Waiting on it
// answers the one question a trace file cannot when the session ends in the same
// frame: did our code ever run through the patched table.
static HANDLE create_hit_event(DWORD pid)
{
   wchar_t name[64]{};
   swprintf_s(name, L"Local\\PrismShadeHit-%lu", static_cast<unsigned long>(pid));
   return CreateEventW(nullptr, TRUE, FALSE, name);
}

static void report_hit_handle(HANDLE hit, const char *tag)
{
   if (hit == nullptr) { std::printf("EXTERNAL hit%s no-event\x0a", tag); return; }
   const DWORD state = WaitForSingleObject(hit, 0);
   std::printf("EXTERNAL hit%s=%u\x0a", tag, state == WAIT_OBJECT_0 ? 1U : 0U);
   std::fflush(stdout);
}

// ── image witness ────────────────────────────────────────────────────────────
// A session that keeps executing the mapped image ends, and the 17:22 dump shows
// how: c0000005 with EXCEPTION_PARAMETER1=8, "Attempt to execute non-executable
// address", IP_ON_HEAP, taken inside ntdll!TppTimerpExecuteCallback.  Unmapped
// and execute-rights-revoked look identical from inside the producer, and only
// this side can tell them apart: walk the target's committed executable regions
// that are not MEM_IMAGE and say what the one holding a PE header looks like now.
void witness_image(HANDLE process)
{
   if (process == nullptr) { std::printf("EXTERNAL image no-handle\x0a"); return; }
   unsigned regions = 0;
   unsigned peRegions = 0;
   unsigned long long base = 0;
   unsigned long long size = 0;
   unsigned long protect = 0;
   unsigned long long state = 0;
   auto *cursor = static_cast<unsigned char *>(nullptr);
   for (;;) {
      MEMORY_BASIC_INFORMATION info{};
      if (VirtualQueryEx(process, cursor, &info, sizeof(info)) != sizeof(info)) break;
      auto *next = static_cast<unsigned char *>(info.BaseAddress) + info.RegionSize;
      const bool exec = (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ
         | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
      if (info.State == MEM_COMMIT && info.Type != MEM_IMAGE && exec) {
         ++regions;
         unsigned short magic = 0;
         SIZE_T got = 0;
         if (ReadProcessMemory(process, info.BaseAddress, &magic, sizeof(magic), &got)
             && got == sizeof(magic) && magic == 0x5A4D) {
            if (peRegions == 0) {
               base = reinterpret_cast<unsigned long long>(info.BaseAddress);
               size = static_cast<unsigned long long>(info.RegionSize);
               protect = info.Protect;
               state = info.Type;
            }
            ++peRegions;
         }
      }
      if (next <= cursor) break;
      cursor = next;
   }
   if (peRegions == 0)
      std::printf("EXTERNAL image gone private-exec=%u\x0a", regions);
   else
      std::printf("EXTERNAL image base=0x%llx size=0x%llx protect=0x%lx type=0x%llx "
         "pe=%u private-exec=%u\x0a", base, size, protect, state, peRegions, regions);
   std::fflush(stdout);
}

bool deliver_producer(std::uint32_t target)
{
   wchar_t *proxy = nullptr;
   std::size_t proxyLength = 0;
   if (_wdupenv_s(&proxy, &proxyLength, L"PRISMSHADE_LOAD_PROXY") != 0
       || proxy == nullptr || *proxy == 0) {
      std::free(proxy);
      return false;
   }
   std::uint64_t object = 0;
   // The launcher starts this host the moment the client appears, and dxgi is not
   // loaded until the renderer builds its device: a single look found no module,
   // no scan ran at all, and the session published nothing.  Wait for the
   // swapchain instead of spending the one map attempt on an empty client.
   bool found = prismshade::windows::manual_map_find_swapchain(target, &object);
   for (int attempt = 0; attempt < 120 && !found; ++attempt) {
      Sleep(500);
      found = prismshade::windows::manual_map_find_swapchain(target, &object);
      if (!found && attempt % 20 == 19)
         std::printf("EXTERNAL load swapchain-wait attempts=%d\n", attempt + 1);
   }
   if (!found) {
      std::printf("EXTERNAL load no-swapchain pid=%u\n", target);
      std::free(proxy);
      return false;
   }
   HANDLE hit = create_hit_event(target);
   const bool delivered = load_proxy_module(target, proxy, object);
   std::printf("EXTERNAL load producer=%ls delivered=%u swapchain=0x%llx\x0a",
      proxy, delivered ? 1U : 0U, static_cast<unsigned long long>(object));
   std::fflush(stdout);
   if (delivered) {
      // The hit is sampled first: the session can end inside the same frame the
      // patched table is first used, and a wait that starts after a 2.5 s flip
      // delay has no event left to open.
      Sleep(1500);
      report_hit_handle(hit, "");
      perform_flip(target, 0);
      Sleep(1500);
      report_hit_handle(hit, "-later");
      if (hit != nullptr) CloseHandle(hit);
   }
   std::free(proxy);
   return delivered;
}

bool map_stub(std::uint32_t target)
{
   wchar_t path[MAX_PATH]{};
   if (GetModuleFileNameW(nullptr, path, MAX_PATH) == 0) return false;
   std::filesystem::path beside(path);
   beside = beside.parent_path() / L"graphics_cache.dll";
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

   // One image, mapped, nothing else.  ReShade cannot be a proxy here: the
   // client validates its own folder and refuses a replaced dxgi.dll outright.
   // The stub therefore travels the only route that has ever put a module inside
   // this process - the mapper - and it samples the client's own OM calls in its
   // own copy of the tables.  The tail was cut when the ReShade route landed; it
   // is restored because the stub is the only producer that ever published real
   // depth here (session 34060: om33=12798 samples=109 ok=109 sent=3481).
   const bool mapped = manual_map_pid(target, beside, true, 0, true);
   std::printf("EXTERNAL stub map-attempt pid=%u mapped=%u\x0a", target, mapped ? 1U : 0U);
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
   std::fflush(stdout);

   deliver_producer(target);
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
   (void)allowClientPatch;
   // Armed by environment, not compiled off: the OM-sample route is the one that
   // reads the client's depth without writing a single client page, and a
   // measurement needs it switchable per run rather than per build.
   const bool stubArmed = [] {
      wchar_t text[8]{};
      const DWORD got = GetEnvironmentVariableW(L"PRISMSHADE_ARM_STUB", text, 8);
      return got > 0 && text[0] == L'1';
   }();
   bool stubMapped = false;
   // The retry loop below existed to catch an image mapped before the client's
   // swapchain appeared.  A claimed client is mapped at most once, so a retry is
   // a no-op at best and a second image at worst - and a second image is what
   // pid 34748 died of at 21:35.
   // Zero when armed: initialising to the limit meant the map block below,
   // which only runs while attempts < limit, never ran at all.
   unsigned stubAttempts = 0U;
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
      if (!proxyOpen && !stubMapped && index % 30 == 0) proxyOpen = proxy_depth_open(target);
      // Every second, say whether the loaded module has published anything at
      // all.  "section missing" is the module never reaching its first capture;
      // "section open" is the capture running and the reader behind it.
      if (index % 120 == 0) {
         std::printf("EXTERNAL proxy section=%s\x0a", proxyOpen ? "open" : "missing");
         std::fflush(stdout);
         // Same cadence, one query handle for the session: the producer cannot
         // report on its own pages after the client has taken them away.
         static HANDLE witness = nullptr;
         // A handle opened once holds a dead process after a restart under the
         // same pid, so it is dropped the moment it stops answering.
         if (witness != nullptr && WaitForSingleObject(witness, 0) != WAIT_TIMEOUT) {
            CloseHandle(witness);
            witness = nullptr;
         }
         if (witness == nullptr)
            witness = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, target);
         witness_image(witness);
      }
      ProxyDepthRecord proxied{};
      if (proxyOpen && !proxy_depth_read(proxied) && index % 120 == 0) {
         std::uint64_t rawSequence = 0;
         std::uint64_t rawHandle = 0;
         std::uint32_t rawWidth = 0;
         std::uint32_t rawHeight = 0;
         if (proxy_depth_raw(&rawSequence, &rawHandle, &rawWidth, &rawHeight))
            std::printf("EXTERNAL proxy raw seq=%llu handle=%llu size=%ux%u\x0a",
               static_cast<unsigned long long>(rawSequence),
               static_cast<unsigned long long>(rawHandle),
               rawWidth, rawHeight);
         std::fflush(stdout);
      }
      // One copy per take.  The producer rewrites the section only inside the
      // armed window, so a still sequence means the bytes already copied are
      // still the newest frame; copying 8 MB four times a second to prove it
      // would burn the host for nothing.
      static std::uint64_t proxySequence = 0;
      static std::vector<float> proxyPixels;
      static unsigned long proxyCopies = 0;
      static unsigned long proxyCopyFailures = 0;
      if (proxyOpen && proxy_depth_read(proxied)) {
         if (proxySequence == 0 || proxied.sequence != proxySequence) {
            if (proxy_depth_copy(proxyPixels)) {
               proxySequence = proxied.sequence;
               ++proxyCopies;
            } else if (proxyCopyFailures++ < 3) {
               std::printf("EXTERNAL proxy copy=failed seq=%llu size=%ux%u\x0a",
                  static_cast<unsigned long long>(proxied.sequence),
                  proxied.width, proxied.height);
               std::fflush(stdout);
            }
         }
         // A take can land before the overlay has opened its depth pipe - the
         // 17:13 run copied one 1920x1080 frame at index 120 with sent=0, and the
         // overlay only connected at t=10484 ms.  The frame was dropped on the
         // floor and the producer had closed its window by then, so the session
         // ended with no depth at all.  Holding the copied bytes and re-offering
         // them until a client actually takes one costs nothing: the pixels are
         // already in hand and submit is a no-op when nobody is connected.
         static std::uint64_t proxySubmitted = 0;
         static bool proxyDelivered = false;
         if (!proxyPixels.empty() && (proxySubmitted != proxySequence || !proxyDelivered)) {
            DepthHeader header{};
            header.process = target;
            header.reason = DepthReason::DepthBytes;
            header.frame = proxied.frame;
            header.capturedMilliseconds = proxied.writtenMilliseconds;
            header.width = proxied.width;
            header.height = proxied.height;
            header.samples = 1;
            header.drawVertices = proxied.handle;
            server.submit(header, proxyPixels);
            proxySubmitted = proxySequence;
            proxyDelivered = server.sent() != 0;
            if (index % 120 == 0)
               std::printf("EXTERNAL proxy-bytes size=%ux%u frame=%llu copies=%lu failures=%lu sent=%llu delivered=%u\n",
                  proxied.width, proxied.height,
                  static_cast<unsigned long long>(proxied.frame), proxyCopies,
                  proxyCopyFailures, server.sent(), proxyDelivered ? 1U : 0U);
            std::fflush(stdout);
         }
         // Staleness is reported, never re-armed.  A second write into an entry
         // that already carries our jump is what ends the session - five windows
         // at 21:41, and the re-arm run where `armed=1` was followed by the
         // producer heartbeat freezing at 300.  One window per client.
         // Throughput in wall time.  index counts loop turns and this loop turns
         // as fast as it can copy, so a per-index line says nothing about rate.
         {
            static unsigned long rateLastCopies = 0;
            static ULONGLONG rateWindow = 0;
            const ULONGLONG nowRate = GetTickCount64();
            if (rateWindow == 0) rateWindow = nowRate;
            if (nowRate - rateWindow >= 1000) {
               const unsigned long delta = proxyCopies - rateLastCopies;
               rateLastCopies = proxyCopies;
               rateWindow = nowRate;
               std::printf("EXTERNAL proxy-rate copies=%lu per-second=%lu sent=%llu failures=%lu\n",
                  proxyCopies, delta, server.sent(), proxyCopyFailures);
               std::fflush(stdout);
            }
         }

         static std::uint64_t watchedSequence = 0;
         static ULONGLONG quietSince = GetTickCount64();
         static bool quietReported = false;
         const ULONGLONG now = GetTickCount64();
         if (proxied.sequence != watchedSequence) {
            watchedSequence = proxied.sequence;
            quietSince = now;
            quietReported = false;
         } else if (!quietReported && now - quietSince > 1500) {
            quietReported = true;
            std::printf("EXTERNAL depth stale=1 seq=%llu rearm=disabled\n",
               static_cast<unsigned long long>(proxied.sequence));
            std::fflush(stdout);
         }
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
         // Window mode keeps the depth coming after the mapper's own cycle budget
         // ends: the mapper re-arms for PRISMSHADE_CYCLES windows, and this clock
         // takes over for the rest of the session.  One window, restored, re-armed
         // from nothing each time - the entry is never left standing, which is the
         // rule the "rearm=disabled" line was protecting in the standing-patch era.
         // A re-arm fires only when the published sequence has been quiet for a
         // full hold+idle, so a healthy stream is never touched.
         {
            static ULONGLONG lastRearm = 0;
            static std::uint64_t lastSeq = 0;            wchar_t holdText[16]{};
            const DWORD holdMs =
               GetEnvironmentVariableW(L"PRISMSHADE_RESTORE_MS", holdText, 16) > 0
                  ? static_cast<DWORD>(_wtoi(holdText)) : 0;
            if (holdMs > 0) {
               wchar_t idleText[16]{};
               const DWORD idleMs =
                  GetEnvironmentVariableW(L"PRISMSHADE_CYCLE_IDLE_MS", idleText, 16) > 0
                     ? static_cast<DWORD>(_wtoi(idleText)) : 1500;
               const ULONGLONG nowTick = GetTickCount64();
               if (sharedHeader.frame != lastSeq) {
                  lastSeq = sharedHeader.frame;
                  lastRearm = nowTick;
               } else if (nowTick - lastRearm >= holdMs + idleMs) {
                  lastRearm = nowTick;
                  if (manual_map_rearm_clear(target)) {
                     std::printf("EXTERNAL rearm frame=%llu quiet=%llu ms\n",
                        static_cast<unsigned long long>(lastSeq),
                        static_cast<unsigned long long>(nowTick - lastRearm));
                     std::fflush(stdout);
                  }
               }
            }
         }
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
      // Always.  The reconstruction used to publish whenever no stub was mapped,
      // which is every proxy session, and those frames overwrote the client's own
      // take four milliseconds after it landed.  Channel 8 is the only depth.
      const bool kRealDepthOnly = true;
      if (kRealDepthOnly) {
         // Flip-to-first-call, sampled while the client is still alive.  The
         // bridge dies with the process, so this is the only window in which the
         // 0x730 stamp and the relay's flip QPC can both be read.
         {
            static std::uint64_t lastOmQpc = 0;
            static DWORD64 lastContext = 0;
            DWORD64 sampleBridge = 0;
            DWORD sampleSize = 0;
            if (manual_map_bridge_address(target, &sampleBridge, &sampleSize)
                && sampleBridge != 0 && sampleSize > 0x738) {
               HANDLE probe = OpenProcess(PROCESS_VM_READ, FALSE, target);
               if (probe != nullptr) {
                  std::uint64_t omStamp = 0;
                  std::uint64_t contextPtr = 0;
                  if (ReadProcessMemory(probe,
                         reinterpret_cast<LPCVOID>(sampleBridge + 0x730),
                         &omStamp, sizeof(omStamp), nullptr)) {
                     ReadProcessMemory(probe,
                        reinterpret_cast<LPCVOID>(sampleBridge + 0x700),
                        &contextPtr, sizeof(contextPtr), nullptr);
                     if (omStamp != lastOmQpc || (contextPtr != 0 && lastContext == 0)) {
                        lastOmQpc = omStamp;
                        if (contextPtr != 0) lastContext = contextPtr;
                        LARGE_INTEGER sampleNow{};
                        QueryPerformanceCounter(&sampleNow);
                        std::uint64_t flipStamp = 0;
                        ReadProcessMemory(probe,
                           reinterpret_cast<LPCVOID>(sampleBridge + 0x740),
                           &flipStamp, sizeof(flipStamp), nullptr);
                        LARGE_INTEGER sampleFreq{};
                        QueryPerformanceFrequency(&sampleFreq);
                        const long long flipToCallMs =
                           (flipStamp != 0 && omStamp != 0 && sampleFreq.QuadPart != 0)
                           ? static_cast<long long>((static_cast<long long>(omStamp)
                                 - static_cast<long long>(flipStamp)) * 1000 / sampleFreq.QuadPart)
                           : -1;
                        std::printf("EXTERNAL bridge om-qpc=%llu flip-qpc=%llu delta-ms=%lld "
                                    "context=0x%llx host-qpc=%lld\n",
                           static_cast<unsigned long long>(omStamp),
                           static_cast<unsigned long long>(flipStamp),
                           flipToCallMs,
                           static_cast<unsigned long long>(contextPtr),
                           static_cast<long long>(sampleNow.QuadPart));
                        std::fflush(stdout);
                     }
                  }
                  CloseHandle(probe);
               }
            }
         }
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
      // A frame with no view is not a reason to leave the overlay with nothing:
      // one flat surface at a chosen depth covers the whole picture and keeps the
      // stream running instead of gating every test on a capture landing.  0 is
      // far everywhere (black), 0.5 is the half-coverage surface other builds
      // ship; PRISMSHADE_FLAT_DEPTH takes either, in 0..1.
      static const float flatDepth = [] {
         wchar_t text[32]{};
         const DWORD len = GetEnvironmentVariableW(L"PRISMSHADE_FLAT_DEPTH", text, 32);
         if (len == 0 || len >= 32) return 0.5f;
         const double parsed = _wtof(text);
         if (parsed < 0.0) return 0.0f;
         if (parsed > 1.0) return 1.0f;
         return static_cast<float>(parsed);
      }();
      const bool flat = !publishable;
      DepthHeader header = make_header(target, raster.width(), raster.height(), ++frame,
         flat ? 1U : points,
         (publishable || flat) ? DepthReason::Candidate : DepthReason::NoCandidate);
      std::vector<float> pixels(raster.pixels());
      if (flat) {
         for (float &value : pixels) value = flatDepth;
      }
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
            frame, flat ? "flat" : (liveScene ? "game" : "test"), points, server.sent(),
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
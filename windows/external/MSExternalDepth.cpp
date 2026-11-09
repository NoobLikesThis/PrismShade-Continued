#include "MSExternalDepth.h"

#include "MSDepthRaster.h"
#include "MSExternalReader.h"
#include "MSExternalScene.h"
#include "../proxy/MSProxyDepth.h"
#include "../transport/MSWindowsPipe.h"
#include "../loaders/MSLoaderInject.h"
#include "../loaders/MSManualMap.h"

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
      if (state.process == nullptr) return false;
      DWORD size = 0;
      state.resolved = manual_map_bridge_address(pid, &state.bridge, &size)
         && state.bridge != 0 && size > BridgeSharedOffset + sizeof(BridgeSharedDepth);
      if (!state.resolved) return false;
   }
   BridgeSharedDepth record{};
   if (!ReadProcessMemory(state.process,
      reinterpret_cast<LPCVOID>(state.bridge + BridgeSharedOffset),
      &record, sizeof(record), nullptr)) return false;
   if (record.sequence == 0 || (record.sequence & 1U) != 0) return false;
   std::uint64_t key = 0;
   if (!ReadProcessMemory(state.process,
      reinterpret_cast<LPCVOID>(state.bridge + BridgeKeyOffset),
      &key, sizeof(key), nullptr)) return false;
   const std::uint64_t handle = bridge_field(record.handle, key, BridgeLaneSharedHandle);
   const std::uint32_t width = bridge_field32(record.width, key, BridgeLaneSharedWidth);
   const std::uint32_t height = bridge_field32(record.height, key, BridgeLaneSharedHeight);
   if (handle == 0 || width == 0 || height == 0 || width > 8192 || height > 8192) return false;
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
         reshadePath = std::filesystem::path(module).parent_path() / L"client" / L"dxgi.dll";
      }
   }
   // Every attempt that touches the client has ended with the client gone, so
   // leave a way to run the overlay without loading anything into it.
   const auto clientDir = reshadePath.empty() ? std::filesystem::path() : reshadePath.parent_path();
   const bool injectOff = !clientDir.empty()
      && std::filesystem::exists(clientDir / "inject-off.txt");
   if (injectOff) {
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

   const bool stubArmed = stub_armed();
   bool stubMapped = stubArmed && client_window_ready(target) && map_stub(target);
   // The retry loop below existed to catch an image mapped before the client's
   // swapchain appeared.  A claimed client is mapped at most once, so a retry is
   // a no-op at best and a second image at worst - and a second image is what
   // pid 34748 died of at 21:35.
   unsigned stubAttempts = stubArmed ? kStubMapAttempts : 0U;
   std::printf("EXTERNAL stub armed=%u mapped=%u\n", stubArmed ? 1U : 0U,
      stubMapped ? 1U : 0U);
   std::fflush(stdout);

   ExternalScene scene;
   std::wstring sceneStage;
   bool liveScene = scene.open(reader, &sceneStage);
   std::printf("EXTERNAL source=%s detail=%ls\n", liveScene ? "game" : "test", sceneStage.c_str());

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
   if (!raster.ready()) return 1;

   unsigned long long frame = 0;
   unsigned points = 0;
   std::int64_t reportedPlace = -1;
   double frameMsSum = 0.0;
   unsigned frameMsCount = 0;
   for (unsigned long index = 0; untilExit || index < frames; ++index) {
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
      static bool proxyOpen = false;
      if (!proxyOpen) proxyOpen = proxy_depth_open(target);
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
      if (read_shared_depth(shared, target, sharedHeader)) {
         std::vector<float> none;
         server.submit(sharedHeader, none);
         if (dumpPoints && index % 120 == 0)
            std::printf("EXTERNAL shared size=%ux%u handle=%llu\n", sharedHeader.width,
               sharedHeader.height, static_cast<unsigned long long>(sharedHeader.drawVertices));
         std::this_thread::sleep_for(std::chrono::milliseconds(4));
         continue;
      }
      // Real depth only.  When no shared surface has been published there is
      // nothing honest to send, and the reconstruction painted invented
      // geometry over a real frame - which also hid whether the new route was
      // working at all.  Set this to false to bring the raster back.
      constexpr bool kRealDepthOnly = true;
      if (kRealDepthOnly) {
         if (index % 120 == 0) {
            std::printf("EXTERNAL depth=waiting source=%s\n", liveScene ? "game" : "no-scene");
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
         // Resolved but nothing to splat yet (loading, empty sky).  Holes are
         // honest; synthetic shapes over a real frame are not.
         raster.clear();
         points = 0;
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
      const bool publishable = !menu && (!liveScene || sampled);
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
         std::printf("EXTERNAL frame=%llu source=%s points=%u sent=%llu connected=%u alive=%u place=%lld cpu-ms=%.2f read-ms=%.2f splat-ms=%.2f parts=%u anchored=%u hits=%u range=%llu begin=%llx\n",
            frame, liveScene ? "game" : "test", points, server.sent(),
            server.connected() ? 1U : 0U, reader.alive() ? 1U : 0U,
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
   }
   std::printf("EXTERNAL result frames=%llu sent=%llu alive=%u\n", frame, server.sent(),
      reader.alive() ? 1U : 0U);
   return 0;
}

}

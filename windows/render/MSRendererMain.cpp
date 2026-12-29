// prismshade-render: a take, rendered again without the game.
//
//   prismshade-render <take folder> [--height N] [--out FOLDER]
//
// Reads the take's colour video and depth sidecar, resamples every frame to the
// size asked for (shrink averages, grow sharpens - see MSColorScale), runs the
// take's selected PrismShade `.ini` shader preset through prismfx on a headless
// D3D11 device (feeding both colour and depth), and writes a new take beside it:
// color.mp4, depth.bin and render.json.

#include "MSColorScale.h"
#include "MSOfflineInterp.h"

#include "../engine/MSEffectRuntime.h"
#include "../overlay/MSRecorder.h"
#include "../transport/MSDepthCodec.h"
#include "../transport/MSRecording.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")

namespace {

using prismshade::windows::Recorder;
namespace colorscale = prismshade::windows::colorscale;
namespace recording = prismshade::windows::recording;

struct Options {
   std::filesystem::path take;
   std::filesystem::path out;
   std::uint32_t height = 0;
   std::uint32_t fps = 0;   // 0: the take's own rate, read from take.json
   std::uint32_t interp = 1; // 1 = off, 2 = 2x, 3 = 3x, 4 = 4x GPU optical flow
   std::string presetOverride;
};

std::filesystem::path executable_dir()
{
   wchar_t exePath[MAX_PATH * 2]{};
   const DWORD len = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
   if (len > 0 && len < std::size(exePath)) {
      return std::filesystem::path(exePath).parent_path();
   }
   std::error_code ec;
   return std::filesystem::current_path(ec);
}

std::filesystem::path resolve_preset_path(const std::string &presetName, const std::filesystem::path &kitDir)
{
   if (presetName.empty()) return {};
   std::error_code ec;
   const std::filesystem::path raw = std::filesystem::u8path(presetName);
   if (raw.is_absolute() && std::filesystem::is_regular_file(raw, ec)) return raw;

   const std::filesystem::path cwd = std::filesystem::current_path(ec);
   const std::filesystem::path candidates[] = {
      kitDir / L"presets" / raw,
      kitDir / raw,
      kitDir.parent_path() / L"presets" / raw,
      cwd / L"presets" / raw,
      cwd / raw,
   };
   for (const auto &candidate : candidates) {
      if (std::filesystem::is_regular_file(candidate, ec)) return candidate;
   }
   wchar_t localAppData[MAX_PATH * 2]{};
   const DWORD localLen = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData,
      static_cast<DWORD>(std::size(localAppData)));
   if (localLen > 0 && localLen < std::size(localAppData)) {
      const std::filesystem::path persistent = std::filesystem::path(localAppData) / L"PrismShade" / L"presets" / raw;
      if (std::filesystem::is_regular_file(persistent, ec)) return persistent;
   }
   return {};
}

class OfflineEffectRunner {
public:
   bool initialize(const std::filesystem::path &kitDir, const std::filesystem::path &presetPath,
      std::uint32_t width, std::uint32_t height, std::string &problem)
   {
      width_ = width;
      height_ = height;

      const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
      HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
         D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, static_cast<UINT>(std::size(levels)),
         D3D11_SDK_VERSION, device_.ReleaseAndGetAddressOf(), nullptr, context_.ReleaseAndGetAddressOf());
      if (FAILED(hr)) {
         hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION, device_.ReleaseAndGetAddressOf(), nullptr, context_.ReleaseAndGetAddressOf());
      }
      if (FAILED(hr) || !device_ || !context_) {
         problem = "could not create a D3D11 device for offline shader rendering";
         return false;
      }

      D3D11_TEXTURE2D_DESC colorDesc{};
      colorDesc.Width = width;
      colorDesc.Height = height;
      colorDesc.MipLevels = 1;
      colorDesc.ArraySize = 1;
      colorDesc.Format = DXGI_FORMAT_B8G8R8A8_TYPELESS;
      colorDesc.SampleDesc.Count = 1;
      colorDesc.Usage = D3D11_USAGE_DEFAULT;
      colorDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      if (FAILED(device_->CreateTexture2D(&colorDesc, nullptr, colorTex_.ReleaseAndGetAddressOf()))) {
         problem = "could not allocate the offline colour texture";
         return false;
      }

      D3D11_TEXTURE2D_DESC stagingDesc = colorDesc;
      stagingDesc.Usage = D3D11_USAGE_STAGING;
      stagingDesc.BindFlags = 0;
      stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      if (FAILED(device_->CreateTexture2D(&stagingDesc, nullptr, stagingTex_.ReleaseAndGetAddressOf()))) {
         problem = "could not allocate the offline readback texture";
         return false;
      }

      D3D11_TEXTURE2D_DESC depthDesc{};
      depthDesc.Width = width;
      depthDesc.Height = height;
      depthDesc.MipLevels = 1;
      depthDesc.ArraySize = 1;
      depthDesc.Format = DXGI_FORMAT_R32_FLOAT;
      depthDesc.SampleDesc.Count = 1;
      depthDesc.Usage = D3D11_USAGE_DEFAULT;
      depthDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      if (FAILED(device_->CreateTexture2D(&depthDesc, nullptr, depthTex_.ReleaseAndGetAddressOf()))) {
         problem = "could not allocate the offline depth texture";
         return false;
      }

      std::string initErrors;
      if (!runtime_.initialize(device_.Get(), context_.Get(), &initErrors)) {
         problem = initErrors.empty() ? "prismfx initialization failed" : initErrors;
         return false;
      }

      std::error_code ec;
      const std::filesystem::path iniCandidates[] = {
         kitDir / L"PrismShadeEngine.ini",
         std::filesystem::current_path(ec) / L"PrismShadeEngine.ini",
      };
      bool loadedIni = false;
      for (const auto &ini : iniCandidates) {
         if (std::filesystem::is_regular_file(ini, ec)) {
            std::string iniErrors;
            loadedIni = runtime_.load_settings_ini(ini, &iniErrors);
            if (loadedIni) break;
         }
      }

      MSEffectRuntimeSettings settings = runtime_.settings();
      if (!loadedIni) {
         settings.effect_search_paths = {
            kitDir / L"prismshade-shaders" / L"Shaders",
            kitDir / L"shaders",
            kitDir / L"reshade-shaders" / L"Shaders",
         };
         settings.texture_search_paths = {
            kitDir / L"prismshade-shaders" / L"Textures",
            kitDir / L"textures",
            kitDir / L"reshade-shaders" / L"Textures",
         };
         settings.definitions = {
            {"RESHADE_DEPTH_INPUT_IS_REVERSED", "1"},
            {"RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN", "0"},
            {"RESHADE_DEPTH_INPUT_IS_LOGARITHMIC", "0"},
            {"RESHADE_DEPTH_LINEARIZATION_FAR_PLANE", "1000.0"},
         };
      }
      auto add_unique_dir = [&](std::vector<std::filesystem::path> &list, const std::filesystem::path &dir) {
         if (dir.empty() || !std::filesystem::is_directory(dir, ec)) return;
         for (const auto &existing : list) {
            if (existing == dir) return;
         }
         list.push_back(dir);
      };
      // Include persistent user-installed shader/texture packs outside the kit
      // folder so offline rendering finds community packs even after a kit unpack.
      add_unique_dir(settings.effect_search_paths, kitDir.parent_path() / L"user-effects" / L"Shaders");
      add_unique_dir(settings.texture_search_paths, kitDir.parent_path() / L"user-effects" / L"Textures");
      wchar_t localAppData[MAX_PATH * 2]{};
      const DWORD localLen = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData,
         static_cast<DWORD>(std::size(localAppData)));
      if (localLen > 0 && localLen < std::size(localAppData)) {
         const std::filesystem::path userEffects = std::filesystem::path(localAppData) / L"PrismShade" / L"user-effects";
         add_unique_dir(settings.effect_search_paths, userEffects / L"Shaders");
         add_unique_dir(settings.texture_search_paths, userEffects / L"Textures");
      }
      settings.preset_path = presetPath;
      settings.skip_loading_disabled_effects = true;
      runtime_.set_settings(std::move(settings));
      runtime_.set_effects_enabled(true);

      std::string loadErrors;
      if (!runtime_.load_effects(width, height, &loadErrors) && !runtime_.effects_ready()) {
         problem = loadErrors.empty() ? "no shader effects could be loaded for this preset" : loadErrors;
         return false;
      }

      enabledTechniques_ = 0;
      for (const auto &tech : runtime_.techniques()) {
         if (tech.enabled) ++enabledTechniques_;
      }
      if (!loadErrors.empty()) {
         std::printf("shader warnings: %s\n", loadErrors.c_str());
      }
      if (enabledTechniques_ == 0) {
         problem = "the preset named no shader techniques found on disk";
         if (!loadErrors.empty()) {
            problem += " (" + loadErrors + ")";
         }
         return false;
      }
      active_ = true;
      return true;
   }

   bool active() const { return active_; }
   std::uint32_t enabled_techniques() const { return enabledTechniques_; }
   ID3D11Device *device() const { return device_.Get(); }
   ID3D11DeviceContext *context() const { return context_.Get(); }

   bool apply(std::uint8_t *bgraPixels, const float *depthPixels,
      double timeSeconds, double deltaSeconds, std::uint64_t frameIndex)
   {
      if (!active_ || bgraPixels == nullptr) return false;

      const UINT rowPitch = width_ * 4u;
      context_->UpdateSubresource(colorTex_.Get(), 0, nullptr, bgraPixels, rowPitch, 0);
      if (depthPixels != nullptr) {
         context_->UpdateSubresource(depthTex_.Get(), 0, nullptr, depthPixels,
            width_ * static_cast<UINT>(sizeof(float)), 0);
      }

      runtime_.render(colorTex_.Get(), depthPixels != nullptr ? depthTex_.Get() : nullptr,
         timeSeconds, deltaSeconds, frameIndex);

      context_->CopyResource(stagingTex_.Get(), colorTex_.Get());
      D3D11_MAPPED_SUBRESOURCE mapped{};
      if (FAILED(context_->Map(stagingTex_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
         return false;
      }
      const auto *src = static_cast<const std::uint8_t *>(mapped.pData);
      for (std::uint32_t y = 0; y < height_; ++y) {
         std::memcpy(bgraPixels + static_cast<std::size_t>(y) * rowPitch,
            src + static_cast<std::size_t>(y) * mapped.RowPitch, rowPitch);
      }
      context_->Unmap(stagingTex_.Get(), 0);
      return true;
   }

   void shutdown()
   {
      runtime_.release_frame_targets();
      runtime_.shutdown();
      depthTex_.Reset();
      stagingTex_.Reset();
      colorTex_.Reset();
      context_.Reset();
      device_.Reset();
      active_ = false;
   }

private:
   Microsoft::WRL::ComPtr<ID3D11Device> device_;
   Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
   Microsoft::WRL::ComPtr<ID3D11Texture2D> colorTex_;
   Microsoft::WRL::ComPtr<ID3D11Texture2D> stagingTex_;
   Microsoft::WRL::ComPtr<ID3D11Texture2D> depthTex_;
   MSEffectRuntime runtime_;
   std::uint32_t width_ = 0;
   std::uint32_t height_ = 0;
   std::uint32_t enabledTechniques_ = 0;
   bool active_ = false;
};

// Paths reach the console through Rust's stdout capture, so keep every byte UTF-8
// instead of the ANSI code page a narrow argv would have produced.
std::string utf8(const std::wstring &text)
{
   if (text.empty()) return {};

   const int length = static_cast<int>(text.size());
   const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), length, nullptr, 0, nullptr, nullptr);
   if (needed <= 0) return {};

   std::string out(static_cast<std::size_t>(needed), '\0');
   if (WideCharToMultiByte(CP_UTF8, 0, text.data(), length, out.data(), needed, nullptr, nullptr) <= 0) return {};
   return out;
}

// Media Foundation's URL source and sink treat a verbatim prefix as a UNC
// authority and fail with ERROR_BAD_NETPATH. Strip it only at the MF boundary so
// the filesystem calls keep long-path support.
std::wstring media_url(const std::filesystem::path &path)
{
   std::wstring url = path.native();
   if (url.rfind(L"\\\\?\\UNC\\", 0) == 0) {
      url.replace(0, 8, L"\\\\");
   } else if (url.rfind(L"\\\\?\\", 0) == 0) {
      url.erase(0, 4);
   }
   return url;
}

void usage()
{
   std::printf("prismshade-render <take folder> [--height N] [--out FOLDER]\n");
   std::printf("  --height N    height to render at (default: the take's own)\n");
   std::printf("  --out FOLDER  where the render goes (default: <take>/rendered)\n");
   std::printf("  --fps N       write at this rate (default: the take's own)\n");
}

bool parse(int argc, wchar_t **argv, Options &options)
{
   for (int at = 1; at < argc; ++at) {
      const std::wstring arg = argv[at];

      if (arg == L"--help" || arg == L"-h") {
         usage();
         return false;
      }
      if (arg == L"--height" && at + 1 < argc) {
         options.height = static_cast<std::uint32_t>(std::wcstoul(argv[++at], nullptr, 10));
         continue;
      }
      if (arg == L"--out" && at + 1 < argc) {
         options.out = std::filesystem::path(argv[++at]);
         continue;
      }
      if (arg == L"--fps" && at + 1 < argc) {
         options.fps = static_cast<std::uint32_t>(std::wcstoul(argv[++at], nullptr, 10));
         continue;
      }
      if (arg == L"--preset" && at + 1 < argc) {
         options.presetOverride = utf8(argv[++at]);
         continue;
      }
      if (arg == L"--interp" && at + 1 < argc) {
         const auto raw = static_cast<std::uint32_t>(std::wcstoul(argv[++at], nullptr, 10));
         options.interp = std::clamp(raw, 1u, 4u);
         continue;
      }
      if (!arg.empty() && arg[0] == L'-') {
         std::printf("unknown option: %s\n", utf8(arg).c_str());
         return false;
      }
      if (options.take.empty()) {
         options.take = std::filesystem::path(arg);
         continue;
      }
      std::printf("only one take at a time\n");
      return false;
   }

   if (options.take.empty()) {
      usage();
      return false;
   }
   if (options.out.empty()) {
      options.out = options.take / "rendered";
   }
   return true;
}

// The take's own file, read once. The overlay writes the rate it recorded at and
// the page writes the preset; both live in this one small document.
std::string read_take_file(const std::filesystem::path &take)
{
   std::FILE *file = nullptr;
   if (_wfopen_s(&file, (take / "take.json").c_str(), L"rb") != 0 || file == nullptr) return {};

   std::string text;
   char buffer[512];
   std::size_t read = 0;
   while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, read);
   std::fclose(file);

   return text;
}

// One quoted field. Used for the preset, which is kept so the render says what look
// it was asked to carry even though running it needs the live PrismShade runtime.
std::string read_take_text(const std::string &text, const char *key)
{
   const std::size_t at = text.find(key);
   if (at == std::string::npos) return {};

   const std::size_t colon = text.find(':', at);
   if (colon == std::string::npos) return {};

   const std::size_t open = text.find('"', colon);
   if (open == std::string::npos) return {};

   std::string result;
   for (std::size_t i = open + 1; i < text.size(); ++i) {
      const char ch = text[i];
      if (ch == '\\' && i + 1 < text.size()) {
         const char esc = text[++i];
         switch (esc) {
            case '"': result.push_back('"'); break;
            case '\\': result.push_back('\\'); break;
            case '/': result.push_back('/'); break;
            case 'n': result.push_back('\n'); break;
            case 'r': result.push_back('\r'); break;
            case 't': result.push_back('\t'); break;
            default: result.push_back(esc); break;
         }
         continue;
      }
      if (ch == '"') return result;
      result.push_back(ch);
   }
   return {};
}

// One number: quoted or bare, since the overlay writes it bare and a hand-edited
// take may quote it.
std::uint32_t read_take_number(const std::string &text, const char *key, std::uint32_t fallback)
{
   const std::size_t at = text.find(key);
   if (at == std::string::npos) return fallback;

   const std::size_t colon = text.find(':', at);
   if (colon == std::string::npos) return fallback;

   std::size_t begin = colon + 1;
   while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '"')) ++begin;

   const char *digits = text.c_str() + begin;
   if (*digits < '0' || *digits > '9') return fallback;

   return static_cast<std::uint32_t>(std::strtoul(digits, nullptr, 10));
}

struct Decoder {
   IMFSourceReader *reader = nullptr;
   bool mediaFoundation = false;
   std::uint32_t width = 0;
   std::uint32_t height = 0;
   LONG stride = 0;
   std::vector<std::uint8_t> frame;
   std::int64_t timestamp = 0;

   ~Decoder() { close(); }

   bool refresh_format()
   {
      if (reader == nullptr) return false;
      IMFMediaType *current = nullptr;
      if (FAILED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &current))
          || current == nullptr) {
         return false;
      }
      UINT32 frameWidth = 0;
      UINT32 frameHeight = 0;
      MFGetAttributeSize(current, MF_MT_FRAME_SIZE, &frameWidth, &frameHeight);
      UINT32 frameStride = 0;
      if (FAILED(current->GetUINT32(MF_MT_DEFAULT_STRIDE, &frameStride))) frameStride = frameWidth * 4;
      current->Release();
      if (frameWidth == 0 || frameHeight == 0) return false;
      width = frameWidth;
      height = frameHeight;
      stride = static_cast<LONG>(frameStride);
      frame.assign(static_cast<std::size_t>(frameWidth) * frameHeight * 4, 0);
      return true;
   }

   bool open(const std::filesystem::path &file, std::string &problem)
   {
      // The reader needs Media Foundation running, and the writer starts it later;
      // starting here keeps the order inside one process honest.
      if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
         problem = "Media Foundation did not start";
         return false;
      }
      mediaFoundation = true;

      // The decoder hands out NV12 on its own; the reader's own video processor is
      // what turns that into the RGB frames the encoder wants, and it has to be
      // asked for before the reader exists.
      IMFAttributes *attributes = nullptr;
      if (FAILED(MFCreateAttributes(&attributes, 1)) || attributes == nullptr) {
         problem = "no reader attributes";
         return false;
      }
      attributes->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
      const std::wstring url = media_url(file);
      const HRESULT created = MFCreateSourceReaderFromURL(url.c_str(), attributes, &reader);
      attributes->Release();
      if (FAILED(created) || reader == nullptr) {
         char detail[128];
         std::snprintf(detail, sizeof(detail), "the colour video could not be opened (0x%08lx)",
            static_cast<unsigned long>(created));
         problem = detail;
         return false;
      }

      IMFMediaType *type = nullptr;
      if (FAILED(MFCreateMediaType(&type)) || type == nullptr) {
         problem = "no media type";
         return false;
      }
      type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
      type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
      const HRESULT set = reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, type);
      type->Release();
      if (FAILED(set)) {
         problem = "the decoder will not give RGB frames";
         return false;
      }

      if (!refresh_format()) {
         problem = "the decoder has no usable current format";
         return false;
      }
      return true;
   }

   // 1 a frame, 0 the end, -1 a read that failed.
   int next()
   {
      for (int attempt = 0; attempt < 8; ++attempt) {
         DWORD flags = 0;
         LONGLONG sampleTime = 0;
         IMFSample *sample = nullptr;
         const HRESULT read = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, &flags, &sampleTime, &sample);
         if (FAILED(read)) return -1;
         if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) {
            if (sample != nullptr) sample->Release();
            return 0;
         }
         if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0) {
            if (sample != nullptr) sample->Release();
            if (!refresh_format()) return -1;
            continue;
         }
         if (sample == nullptr) {
            if ((flags & MF_SOURCE_READERF_STREAMTICK) != 0) continue;
            return -1;
         }
         timestamp = static_cast<std::int64_t>(sampleTime);

         IMFMediaBuffer *buffer = nullptr;
         if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) || buffer == nullptr) {
            sample->Release();
            return -1;
         }

         BYTE *data = nullptr;
         DWORD length = 0;
         int result = -1;
         if (SUCCEEDED(buffer->Lock(&data, nullptr, &length))) {
            const std::size_t rowBytes = static_cast<std::size_t>(width) * 4;
            const LONG step = stride < 0 ? -stride : stride;

            if (length >= rowBytes * height && step >= static_cast<LONG>(rowBytes)) {
               for (std::uint32_t y = 0; y < height; ++y) {
                  const std::uint32_t sourceRow = stride < 0 ? height - 1 - y : y;
                  std::memcpy(frame.data() + static_cast<std::size_t>(y) * rowBytes,
                     data + static_cast<std::size_t>(sourceRow) * step, rowBytes);
               }
               result = 1;
            }
            buffer->Unlock();
         }

         buffer->Release();
         sample->Release();
         return result;
      }
      return -1;
   }

   void close()
   {
      if (reader != nullptr) {
         reader->Release();
         reader = nullptr;
      }
      if (mediaFoundation) {
         MFShutdown();
         mediaFoundation = false;
      }
   }
};

// Upsamples the sidecar's half-size depth to frame size using edge-aware
// bilinear interpolation: smooth surfaces (floors, walls) get continuous
// slopes so depth-derived normals (SSR, MXAO) have zero 2x2 stair-step
// stripes, while hard silhouettes snap to nearest to avoid halo bleeding.
void expand_depth(const float *source, std::uint32_t sourceWidth, std::uint32_t sourceHeight,
   std::vector<float> &target, std::uint32_t width, std::uint32_t height)
{
   target.resize(static_cast<std::size_t>(width) * height);
   if (sourceWidth == 0 || sourceHeight == 0 || width == 0 || height == 0) return;
   if (sourceWidth == width && sourceHeight == height) {
      std::memcpy(target.data(), source, static_cast<std::size_t>(width) * height * sizeof(float));
      return;
   }

   const float scaleX = static_cast<float>(sourceWidth) / static_cast<float>(width);
   const float scaleY = static_cast<float>(sourceHeight) / static_cast<float>(height);
   const int maxX = static_cast<int>(sourceWidth) - 1;
   const int maxY = static_cast<int>(sourceHeight) - 1;

   // Precompute per-column sample coordinates once (avoids 6M floor/clamp calls per frame).
   struct XSample {
      int x0;
      int x1;
      int xn;
      float tx;
   };
   thread_local std::vector<XSample> xTable;
   thread_local std::uint32_t cachedSrcW = 0;
   thread_local std::uint32_t cachedDstW = 0;
   if (cachedSrcW != sourceWidth || cachedDstW != width || xTable.size() != width) {
      xTable.resize(width);
      for (std::uint32_t x = 0; x < width; ++x) {
         const float fx = (static_cast<float>(x) + 0.5f) * scaleX - 0.5f;
         const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, maxX);
         const int x1 = std::clamp(x0 + 1, 0, maxX);
         const int xn = std::clamp(static_cast<int>(std::floor(fx + 0.5f)), 0, maxX);
         const float tx = std::clamp(fx - static_cast<float>(x0), 0.0f, 1.0f);
         xTable[x] = {x0, x1, xn, tx};
      }
      cachedSrcW = sourceWidth;
      cachedDstW = width;
   }
   const XSample *xs = xTable.data();

   for (std::uint32_t y = 0; y < height; ++y) {
      const float fy = (static_cast<float>(y) + 0.5f) * scaleY - 0.5f;
      const int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, maxY);
      const int y1 = std::clamp(y0 + 1, 0, maxY);
      const float ty = std::clamp(fy - static_cast<float>(y0), 0.0f, 1.0f);
      const int yn = std::clamp(static_cast<int>(std::floor(fy + 0.5f)), 0, maxY);

      const float *row0 = source + static_cast<std::size_t>(y0) * sourceWidth;
      const float *row1 = source + static_cast<std::size_t>(y1) * sourceWidth;
      const float *rowN = source + static_cast<std::size_t>(yn) * sourceWidth;
      float *dstRow = target.data() + static_cast<std::size_t>(y) * width;

      for (std::uint32_t x = 0; x < width; ++x) {
         const XSample &s = xs[x];
         const float d00 = row0[s.x0];
         const float d10 = row0[s.x1];
         const float d01 = row1[s.x0];
         const float d11 = row1[s.x1];
         const float dMin = std::min(std::min(d00, d10), std::min(d01, d11));
         const float dMax = std::max(std::max(d00, d10), std::max(d01, d11));

         if (dMin > 0.0f && (dMax - dMin) <= 0.05f * std::max(dMax, 1e-4f)) {
            const float top = d00 + (d10 - d00) * s.tx;
            const float bot = d01 + (d11 - d01) * s.tx;
            dstRow[x] = top + (bot - top) * ty;
         } else {
            dstRow[x] = rowN[s.xn];
         }
      }
   }
}

std::string describe(const std::filesystem::path &path)
{
   return utf8(path.native());
}

} // namespace

int wmain(int argc, wchar_t **argv)
{
   (void)SetConsoleOutputCP(CP_UTF8);
   Options options;
   if (!parse(argc, argv, options)) return 1;

   std::error_code error;
   if (!std::filesystem::is_directory(options.take, error)) {
      std::printf("not a take folder: %s\n", describe(options.take).c_str());
      return 2;
   }

   const std::filesystem::path videoPath = options.take / "color.mp4";
   const std::filesystem::path depthPath = options.take / "depth.bin";

   if (!std::filesystem::is_regular_file(videoPath, error)) {
      std::printf("this take has no colour video: %s\n", describe(videoPath).c_str());
      return 2;
   }

   std::FILE *depthFile = nullptr;
   if (_wfopen_s(&depthFile, depthPath.c_str(), L"rb") != 0 || depthFile == nullptr) {
      std::printf("this take has no depth sidecar: %s\n", describe(depthPath).c_str());
      return 2;
   }

   recording::Header header;
   if (!recording::read_header(depthFile, header)) {
      std::fclose(depthFile);
      std::printf("the depth sidecar has no readable header\n");
      return 2;
   }

   const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
   const bool comOwned = SUCCEEDED(com);

   Decoder decoder;
   std::string problem;
   if (!decoder.open(videoPath, problem)) {
      std::printf("%s\n", problem.c_str());
      std::fclose(depthFile);
      if (comOwned) CoUninitialize();
      return 2;
   }

   // Height asked for, or the take's own; both dimensions stay even because
   // H.264 4:2:0 encoders reject odd widths or heights.
   const std::uint32_t rawHeight = options.height != 0 ? options.height : decoder.height;
   const std::uint32_t targetHeight = (rawHeight + 1u) & ~1u;
   const double aspect = static_cast<double>(decoder.width) / static_cast<double>(decoder.height);
   std::uint32_t targetWidth = static_cast<std::uint32_t>(aspect * targetHeight + 0.5);
   targetWidth += targetWidth & 1u;

   if (targetWidth == 0 || targetHeight == 0 || targetWidth > 7680 || targetHeight > 4320) {
      std::printf("that size is not one this renderer will write: %ux%u\n", targetWidth, targetHeight);
      std::fclose(depthFile);
      if (comOwned) CoUninitialize();
      return 2;
   }

   // The take's own rate unless the caller asked for another; 30 when the take
   // predates the field.
   const std::string takeText = read_take_file(options.take);
   std::uint32_t fps = options.fps;
   if (fps == 0) fps = read_take_number(takeText, "\"fps\"", 30);
   if (fps < 10 || fps > 240) fps = 30;
   const std::string preset = !options.presetOverride.empty()
      ? options.presetOverride
      : read_take_text(takeText, "\"preset\"");

   OfflineEffectRunner effectRunner;
   if (!preset.empty()) {
      const std::filesystem::path kitDir = executable_dir();
      const std::filesystem::path presetPath = resolve_preset_path(preset, kitDir);
      if (presetPath.empty()) {
         std::printf("preset not found: %s (looked in %s)\n", preset.c_str(), describe(kitDir).c_str());
         std::fclose(depthFile);
         if (comOwned) CoUninitialize();
         return 2;
      }
      std::string fxProblem;
      if (!effectRunner.initialize(kitDir, presetPath, targetWidth, targetHeight, fxProblem)) {
         std::printf("shader setup failed: %s\n", fxProblem.c_str());
         std::fclose(depthFile);
         if (comOwned) CoUninitialize();
         return 2;
      }
      std::printf("preset: %s (%u enabled techniques)\n", describe(presetPath.filename()).c_str(),
         effectRunner.enabled_techniques());
   }

   const std::uint32_t interp = std::clamp(options.interp, 1u, 4u);
   const std::uint32_t outputFps = std::min(240u, fps * interp);

   Microsoft::WRL::ComPtr<ID3D11Device> standaloneDevice;
   Microsoft::WRL::ComPtr<ID3D11DeviceContext> standaloneContext;
   prismshade::windows::OfflineInterpolator interpolator;
   if (interp > 1u) {
      ID3D11Device *interpDevice = effectRunner.device();
      ID3D11DeviceContext *interpContext = effectRunner.context();
      if (interpDevice == nullptr || interpContext == nullptr) {
         const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
         HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION, standaloneDevice.ReleaseAndGetAddressOf(), nullptr,
            standaloneContext.ReleaseAndGetAddressOf());
         if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
               D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, static_cast<UINT>(std::size(levels)),
               D3D11_SDK_VERSION, standaloneDevice.ReleaseAndGetAddressOf(), nullptr,
               standaloneContext.ReleaseAndGetAddressOf());
         }
         interpDevice = standaloneDevice.Get();
         interpContext = standaloneContext.Get();
      }
      std::string interpProblem;
      if (!interpolator.initialize(interpDevice, interpContext, targetWidth, targetHeight, interpProblem)) {
         std::printf("frame interpolation setup failed: %s\n", interpProblem.c_str());
         effectRunner.shutdown();
         std::fclose(depthFile);
         if (comOwned) CoUninitialize();
         return 2;
      }
      std::printf("interp: %ux (%u fps -> %u fps)\n", interp, fps, outputFps);
   }

   Recorder recorder;
   if (!recorder.start(options.out, targetWidth, targetHeight, outputFps, problem)) {
      std::printf("%s\n", problem.c_str());
      interpolator.shutdown();
      effectRunner.shutdown();
      std::fclose(depthFile);
      if (comOwned) CoUninitialize();
      return 2;
   }

   std::printf("take:   %s\n", describe(options.take).c_str());
   std::printf("source: %ux%u\n", decoder.width, decoder.height);
   std::printf("output: %ux%u at %u fps -> %s\n", targetWidth, targetHeight, outputFps, describe(options.out).c_str());

   const auto started = std::chrono::steady_clock::now();
   std::vector<std::uint8_t> rendered(static_cast<std::size_t>(targetWidth) * targetHeight * 4, 0);
   std::vector<std::uint8_t> interpFrame(interp > 1u ? rendered.size() : 0, 0);
   std::vector<std::uint8_t> encoded;
   std::vector<float> reduced;
   std::vector<float> expanded;

   const bool resample = targetWidth != decoder.width || targetHeight != decoder.height;
   std::uint64_t sourceFrames = 0;
   std::uint64_t frames = 0;
   int status = 0;

   // Timestamp-aligned depth timeline: Media Foundation's CFR H.264 encoder can
   // duplicate frames when live recording runs slower than the nominal fps, so
   // color.mp4 can have more decoded frames than depth.bin. Matching by each
   // frame's relative 100ns timestamp keeps colour and depth locked together all
   // the way to the end of the clip instead of drifting and running out early.
   struct DepthSlot {
      bool valid = false;
      std::int64_t pts = 0;
      std::vector<float> expanded;
   };
   DepthSlot depthCurr;
   DepthSlot depthNext;
   bool haveFirstDepthPts = false;
   std::int64_t firstDepthPts = 0;
   bool haveFirstVideoPts = false;
   std::int64_t firstVideoPts = 0;
   bool havePrevRelVideoPts = false;
   std::int64_t prevRelVideoPts = 0;
   std::int64_t lastSubmittedPts = -1;

   auto read_depth_slot = [&](DepthSlot &slot) -> bool {
      slot.valid = false;
      recording::FrameRecord record;
      while (recording::read_frame(depthFile, record, encoded) == 1) {
         if (encoded.empty()) continue;
         const std::uint32_t depthWidth = header.depthWidth;
         const std::uint32_t depthHeight = header.depthHeight;
         reduced.resize(static_cast<std::size_t>(depthWidth) * depthHeight);
         if (depthWidth >= 2 && depthHeight >= 2
            && prismshade::windows::depthcodec::decode(encoded.data(), encoded.size(), depthWidth, depthHeight,
               reduced.data())) {
            expand_depth(reduced.data(), depthWidth, depthHeight, slot.expanded, targetWidth, targetHeight);
            slot.pts = record.ptsMicroseconds;
            if (!haveFirstDepthPts) {
               firstDepthPts = slot.pts;
               haveFirstDepthPts = true;
            }
            slot.valid = true;
            return true;
         }
      }
      return false;
   };

   read_depth_slot(depthCurr);
   if (depthCurr.valid) {
      read_depth_slot(depthNext);
   }

   while ((status = decoder.next()) == 1) {
      if (resample) {
         colorscale::resize(decoder.frame.data(), decoder.width, decoder.height, rendered.data(), targetWidth,
            targetHeight);
      } else {
         rendered = decoder.frame;
      }

      if (!haveFirstVideoPts) {
         firstVideoPts = decoder.timestamp;
         haveFirstVideoPts = true;
      }
      const std::int64_t relVideoPts = decoder.timestamp - firstVideoPts;
      while (depthNext.valid && (depthNext.pts - firstDepthPts) <= relVideoPts) {
         depthCurr = std::move(depthNext);
         read_depth_slot(depthNext);
      }

      const float *depth = nullptr;
      if (depthCurr.valid) {
         depth = depthCurr.expanded.data();
         if (depthNext.valid) {
            const std::int64_t errCurr = std::llabs((depthCurr.pts - firstDepthPts) - relVideoPts);
            const std::int64_t errNext = std::llabs((depthNext.pts - firstDepthPts) - relVideoPts);
            if (errNext < errCurr) {
               depth = depthNext.expanded.data();
            }
         }
      }

      // Preserve the source take's real-time presentation timestamps so rendered
      // clips always play at true 1.0x speed even if the live capture dropped frames.
      const std::int64_t frameStep100ns = 10'000'000 / std::max(1u, outputFps);
      std::int64_t currentPts = relVideoPts;
      if (havePrevRelVideoPts && currentPts <= prevRelVideoPts) {
         currentPts = prevRelVideoPts + frameStep100ns * static_cast<std::int64_t>(interp);
      }
      const double deltaSeconds = havePrevRelVideoPts
         ? std::clamp(static_cast<double>(currentPts - prevRelVideoPts) / 10'000'000.0, 0.001, 0.25)
         : (1.0 / static_cast<double>(std::max(1u, fps)));
      const double timeSeconds = static_cast<double>(currentPts) / 10'000'000.0;
      if (effectRunner.active()) {
         effectRunner.apply(rendered.data(), depth, timeSeconds, deltaSeconds, sourceFrames);
      }

      if (interp > 1u) {
         if (interpolator.push_frame(rendered.data())) {
            interpolator.compute_flow();
            const std::int64_t span = havePrevRelVideoPts ? (currentPts - prevRelVideoPts)
               : (frameStep100ns * static_cast<std::int64_t>(interp));
            for (std::uint32_t step = 1; step < interp; ++step) {
               const float t = static_cast<float>(step) / static_cast<float>(interp);
               if (interpolator.interpolate(t, interpFrame.data())) {
                  std::int64_t interpPts = prevRelVideoPts + (span * static_cast<std::int64_t>(step))
                     / static_cast<std::int64_t>(interp);
                  if (interpPts <= lastSubmittedPts) interpPts = lastSubmittedPts + 1;
                  recorder.submit_at(interpFrame.data(), targetWidth, targetHeight, depth, targetWidth, targetHeight,
                     interpPts);
                  lastSubmittedPts = interpPts;
                  ++frames;
               }
            }
         }
      }

      std::int64_t outPts = currentPts;
      if (outPts <= lastSubmittedPts) outPts = lastSubmittedPts + 1;
      recorder.submit_at(rendered.data(), targetWidth, targetHeight, depth, targetWidth, targetHeight, outPts);
      lastSubmittedPts = outPts;
      prevRelVideoPts = currentPts;
      havePrevRelVideoPts = true;
      ++frames;
      ++sourceFrames;

      if (sourceFrames % 30 == 0) std::printf("frame %llu\n", static_cast<unsigned long long>(frames));
   }

   const std::uint32_t appliedTechniques = effectRunner.enabled_techniques();
   interpolator.shutdown();
   effectRunner.shutdown();
   standaloneContext.Reset();
   standaloneDevice.Reset();
   recorder.stop();
   std::fclose(depthFile);
   decoder.close();

   const double seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

   // What the render was, so the page and a later pass both know.
   std::FILE *report = nullptr;
   if (_wfopen_s(&report, (options.out / "render.json").c_str(), L"wb") == 0 && report != nullptr) {
      std::fprintf(report,
         "{\n  \"source\": \"%s\",\n  \"preset\": \"%s\",\n  \"techniques\": %u,\n  \"interp\": %u,\n  \"fps\": %u,\n  \"width\": %u,\n  \"height\": %u,\n  \"frames\": %llu,\n"
         "  \"video\": \"%s\",\n  \"seconds\": %.1f\n}\n",
         describe(options.take.filename()).c_str(), preset.c_str(), appliedTechniques, interp, outputFps,
         targetWidth, targetHeight, static_cast<unsigned long long>(frames), recorder.videoState().c_str(), seconds);
      std::fclose(report);
   }

   if (status < 0) {
      std::printf("the video stopped early: %llu frames written\n", static_cast<unsigned long long>(frames));
      if (comOwned) CoUninitialize();
      return 3;
   }

   std::printf("done:   %llu frames, video %s, %.1f s\n", static_cast<unsigned long long>(frames),
      recorder.videoState().c_str(), seconds);

   if (comOwned) CoUninitialize();

   return 0;
}

// prismshade-render: a take, rendered again without the game.
//
//   prismshade-render <take folder> [--height N] [--out FOLDER]
//
// Reads the take's colour video and depth sidecar, resamples every frame to the
// size asked for (shrink averages, grow sharpens - see MSColorScale), and writes
// a new take beside it: colour.mp4, depth.bin and render.json. The depth is
// carried across frame for frame, so the result is as re-processable as the take
// it came from.
//
// The preset recorded on a take is a PrismShade `.ini`, and PrismShade has no offline
// entry point - it is a Present hook in a live process. So a render runs
// PrismShade's own chain (the resample above) and carries the preset name into
// render.json rather than pretending to have run it.

#include "MSColorScale.h"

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
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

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

   const std::size_t close = text.find('"', open + 1);
   if (close == std::string::npos) return {};

   return text.substr(open + 1, close - open - 1);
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
   std::uint32_t width = 0;
   std::uint32_t height = 0;
   LONG stride = 0;
   std::vector<std::uint8_t> frame;

   ~Decoder() { close(); }

   bool open(const std::filesystem::path &file, std::string &problem)
   {
      // The reader needs Media Foundation running, and the writer starts it later;
      // starting here keeps the order inside one process honest.
      if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
         problem = "Media Foundation did not start";
         return false;
      }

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

      IMFMediaType *current = nullptr;
      if (FAILED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &current)) || current == nullptr) {
         problem = "the decoder has no current format";
         return false;
      }
      UINT32 frameWidth = 0;
      UINT32 frameHeight = 0;
      MFGetAttributeSize(current, MF_MT_FRAME_SIZE, &frameWidth, &frameHeight);
      UINT32 frameStride = 0;
      if (FAILED(current->GetUINT32(MF_MT_DEFAULT_STRIDE, &frameStride))) frameStride = frameWidth * 4;
      current->Release();

      width = frameWidth;
      height = frameHeight;
      stride = static_cast<LONG>(frameStride);
      frame.assign(static_cast<std::size_t>(frameWidth) * frameHeight * 4, 0);

      if (frameWidth == 0 || frameHeight == 0) {
         problem = "the video reports an empty frame";
         return false;
      }
      return true;
   }

   // 1 a frame, 0 the end, -1 a read that failed.
   int next()
   {
      DWORD flags = 0;
      IMFSample *sample = nullptr;
      const HRESULT read = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, &flags, nullptr, &sample);
      if (FAILED(read)) return -1;
      if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) {
         if (sample != nullptr) sample->Release();
         return 0;
      }
      if (sample == nullptr) return -1;
      if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0) {
         sample->Release();
         return 1;   // the next read carries the new format; the copy below stays safe
      }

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

   void close()
   {
      if (reader != nullptr) {
         reader->Release();
         reader = nullptr;
      }
   }
};

// The sidecar's half-size depth, put back at frame size so the writer can reduce it
// again. The writer takes the median of each 2x2 block, so a nearest double is an
// exact round trip: the render's depth matches the take's.
void expand_depth(const float *source, std::uint32_t sourceWidth, std::uint32_t sourceHeight,
   std::vector<float> &target, std::uint32_t width, std::uint32_t height)
{
   target.resize(static_cast<std::size_t>(width) * height);

   for (std::uint32_t y = 0; y < height; ++y) {
      const std::uint32_t sourceY = std::min(sourceHeight - 1, y * sourceHeight / std::max(1u, height));
      for (std::uint32_t x = 0; x < width; ++x) {
         const std::uint32_t sourceX = std::min(sourceWidth - 1, x * sourceWidth / std::max(1u, width));
         target[static_cast<std::size_t>(y) * width + x] = source[static_cast<std::size_t>(sourceY) * sourceWidth + sourceX];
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

   // Height asked for, or the take's own; width follows the source's aspect and
   // stays even, because the encoder and the container both prefer it.
   const std::uint32_t targetHeight = options.height != 0 ? options.height : decoder.height;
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

   Recorder recorder;
   if (!recorder.start(options.out, targetWidth, targetHeight, fps, problem)) {
      std::printf("%s\n", problem.c_str());
      std::fclose(depthFile);
      if (comOwned) CoUninitialize();
      return 2;
   }

   std::printf("take:   %s\n", describe(options.take).c_str());
   std::printf("source: %ux%u\n", decoder.width, decoder.height);
   std::printf("output: %ux%u at %u fps -> %s\n", targetWidth, targetHeight, fps, describe(options.out).c_str());

   const auto started = std::chrono::steady_clock::now();
   std::vector<std::uint8_t> rendered(static_cast<std::size_t>(targetWidth) * targetHeight * 4, 0);
   std::vector<std::uint8_t> encoded;
   std::vector<float> reduced;
   std::vector<float> expanded;

   const bool resample = targetWidth != decoder.width || targetHeight != decoder.height;
   std::uint64_t frames = 0;
   int status = 0;

   while ((status = decoder.next()) == 1) {
      if (resample) {
         colorscale::resize(decoder.frame.data(), decoder.width, decoder.height, rendered.data(), targetWidth,
            targetHeight);
      } else {
         rendered = decoder.frame;
      }

      // Depth for this frame, when the sidecar has one. A take whose video outran
      // its depth keeps the frames it has; matching by index is what keeps them
      // lined up.
      const float *depth = nullptr;
      recording::FrameRecord record;
      const int depthRead = recording::read_frame(depthFile, record, encoded);
      if (depthRead == 1 && !encoded.empty()) {
         const std::uint32_t depthWidth = header.depthWidth;
         const std::uint32_t depthHeight = header.depthHeight;
         reduced.resize(static_cast<std::size_t>(depthWidth) * depthHeight);

         if (depthWidth >= 2 && depthHeight >= 2
            && prismshade::windows::depthcodec::decode(encoded.data(), encoded.size(), depthWidth, depthHeight,
               reduced.data())) {
            expand_depth(reduced.data(), depthWidth, depthHeight, expanded, targetWidth, targetHeight);
            depth = expanded.data();
         }
      }

      // A frame clock, not the wall clock: this loop runs faster than playback, and
      // the encoder needs one frame's time to follow the last.
      const std::int64_t pts = static_cast<std::int64_t>(frames) * 10'000'000 / std::max(1u, fps);
      recorder.submit_at(rendered.data(), targetWidth, targetHeight, depth, targetWidth, targetHeight, pts);
      ++frames;

      if (frames % 30 == 0) std::printf("frame %llu\n", static_cast<unsigned long long>(frames));
   }

   recorder.stop();
   std::fclose(depthFile);
   decoder.close();

   const double seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
   const std::string preset = read_take_text(takeText, "\"preset\"");

   // What the render was, so the page and a later pass both know.
   std::FILE *report = nullptr;
   if (_wfopen_s(&report, (options.out / "render.json").c_str(), L"wb") == 0 && report != nullptr) {
      std::fprintf(report,
         "{\n  \"source\": \"%s\",\n  \"preset\": \"%s\",\n  \"width\": %u,\n  \"height\": %u,\n  \"frames\": %llu,\n"
         "  \"video\": \"%s\",\n  \"seconds\": %.1f\n}\n",
         describe(options.take.filename()).c_str(), preset.c_str(), targetWidth, targetHeight,
         static_cast<unsigned long long>(frames), recorder.videoState().c_str(), seconds);
      std::fclose(report);
   }

   if (status < 0) {
      std::printf("the video stopped early: %llu frames written\n", static_cast<unsigned long long>(frames));
      if (comOwned) CoUninitialize();
      return 3;
   }

   std::printf("done:   %llu frames, video %s, %.1f s\n", static_cast<unsigned long long>(frames),
      recorder.videoState().c_str(), seconds);

   if (MFShutdown() == S_OK && comOwned) CoUninitialize();
   else if (comOwned) CoUninitialize();

   return 0;
}

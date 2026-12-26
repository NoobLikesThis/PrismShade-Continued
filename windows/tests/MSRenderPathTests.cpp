#include "../overlay/MSRecorder.h"
#include "../platform/MSWin32.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

// The renderer takes a take folder on the command line and opens the colour
// video through Media Foundation. This drives the real prismshade-render.exe
// against a real Recorder take in a path with spaces and non-ASCII characters,
// first with the plain path and then with the verbatim \\?\ form into the same
// default rendered folder. The pre-fix reader rejected the verbatim path with
// 0x80070035; both launches must exit 0 and write a real video and depth sidecar.

namespace {

using prismshade::windows::Handle;
using prismshade::windows::Recorder;

constexpr std::uint32_t kWidth = 320;
constexpr std::uint32_t kHeight = 180;
constexpr std::uint32_t kFps = 30;
constexpr std::uint32_t kFrames = 6;

int g_failures = 0;

void expect(bool condition, const std::string &message)
{
   if (condition) return;
   std::cerr << "FAIL: " << message << "\n";
   ++g_failures;
}

std::string utf8(const std::wstring &text)
{
   if (text.empty()) return {};
   const int input = static_cast<int>(text.size());
   const int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), input, nullptr, 0, nullptr, nullptr);
   if (length <= 0) return "<path>";
   std::string result(static_cast<std::size_t>(length), '\0');
   WideCharToMultiByte(CP_UTF8, 0, text.data(), input, result.data(), length, nullptr, nullptr);
   return result;
}

std::string read_text(const std::filesystem::path &file)
{
   std::ifstream stream(file, std::ios::binary);
   if (!stream) return {};
   return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

bool file_nonempty(const std::filesystem::path &file)
{
   std::error_code error;
   if (!std::filesystem::is_regular_file(file, error)) return false;
   const std::uintmax_t size = std::filesystem::file_size(file, error);
   return !error && size > 0;
}

std::wstring quote_argument(const std::wstring &argument)
{
   if (!argument.empty() && argument.find_first_of(L" \t\n\v\"") == std::wstring::npos) return argument;

   std::wstring quoted = L"\"";
   for (auto at = argument.begin(); ; ++at) {
      std::size_t backslashes = 0;
      while (at != argument.end() && *at == L'\\') {
         ++at;
         ++backslashes;
      }
      if (at == argument.end()) {
         quoted.append(backslashes * 2, L'\\');
         break;
      }
      if (*at == L'"') {
         quoted.append(backslashes * 2 + 1, L'\\');
         quoted.push_back(L'"');
      } else {
         quoted.append(backslashes, L'\\');
         quoted.push_back(*at);
      }
   }
   quoted.push_back(L'"');
   return quoted;
}

struct RenderRun {
   bool launched = false;
   bool exited = false;
   bool timedOut = false;
   DWORD exitCode = 0;
   DWORD launchError = 0;
   std::string output;
};

RenderRun run_renderer(const std::filesystem::path &executable, const std::filesystem::path &take,
   const std::filesystem::path &logPath, const std::wstring &extraArgs = {})
{
   RenderRun run;
   SECURITY_ATTRIBUTES inherit{};
   inherit.nLength = sizeof(inherit);
   inherit.bInheritHandle = TRUE;

   Handle log(CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
   Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL, nullptr));
   if (!log || !input) {
      run.launchError = GetLastError();
      return run;
   }

   std::wstring command = quote_argument(executable.wstring()) + L" " + quote_argument(take.wstring());
   if (!extraArgs.empty()) {
      command += L" " + extraArgs;
   }
   STARTUPINFOW startup{};
   startup.cb = sizeof(startup);
   startup.dwFlags = STARTF_USESTDHANDLES;
   startup.hStdInput = input.get();
   startup.hStdOutput = log.get();
   startup.hStdError = log.get();
   PROCESS_INFORMATION process{};
   if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
          nullptr, &startup, &process)) {
      run.launchError = GetLastError();
      return run;
   }
   run.launched = true;
   Handle child(process.hProcess);
   CloseHandle(process.hThread);

   const DWORD waited = WaitForSingleObject(child.get(), 60000);
   if (waited == WAIT_TIMEOUT) {
      run.timedOut = true;
      TerminateProcess(child.get(), 1);
      WaitForSingleObject(child.get(), 5000);
   } else if (waited == WAIT_OBJECT_0) {
      run.exited = TRUE == GetExitCodeProcess(child.get(), &run.exitCode);
   } else {
      run.launchError = GetLastError();
   }

   log.reset();
   input.reset();
   run.output = read_text(logPath);
   return run;
}

struct TempRoot {
   std::filesystem::path path;
   bool owned = false;
   ~TempRoot() { cleanup(); }

   bool cleanup()
   {
      if (!owned) return true;
      std::error_code error;
      std::filesystem::remove_all(path, error);
      if (error) return false;
      owned = false;
      return true;
   }
};

bool create_fixture(const std::filesystem::path &take)
{
   Recorder recorder;
   std::string problem;
   if (!recorder.start(take, kWidth, kHeight, kFps, problem)) {
      expect(false, "Recorder could not start the fixture take: " + problem);
      return false;
   }

   std::vector<std::uint8_t> bgra(static_cast<std::size_t>(kWidth) * kHeight * 4);
   std::vector<float> depth(static_cast<std::size_t>(kWidth) * kHeight);
   for (std::uint32_t frame = 0; frame < kFrames; ++frame) {
      for (std::uint32_t y = 0; y < kHeight; ++y) {
         for (std::uint32_t x = 0; x < kWidth; ++x) {
            const std::size_t pixel = static_cast<std::size_t>(y) * kWidth + x;
            bgra[pixel * 4 + 0] = static_cast<std::uint8_t>((x + frame * 17) & 0xFFu);
            bgra[pixel * 4 + 1] = static_cast<std::uint8_t>((y + frame * 9) & 0xFFu);
            bgra[pixel * 4 + 2] = static_cast<std::uint8_t>((x + y + frame * 31) & 0xFFu);
            bgra[pixel * 4 + 3] = 255;
            depth[pixel] = 0.5f + static_cast<float>((x + y + frame) % 64) * 0.01f;
         }
      }
      const std::int64_t pts = static_cast<std::int64_t>(frame) * 10'000'000LL / kFps;
      recorder.submit_at(bgra.data(), kWidth, kHeight, depth.data(), kWidth, kHeight, pts);
   }
   recorder.stop();

   if (recorder.frames() != kFrames) {
      expect(false, "Recorder accepted " + std::to_string(recorder.frames()) + " of " + std::to_string(kFrames)
         + " fixture frames");
      return false;
   }
   if (recorder.videoState() != "h264") {
      expect(false, "Recorder did not produce H.264 colour video: " + recorder.videoState());
      return false;
   }
   if (!file_nonempty(take / "color.mp4") || !file_nonempty(take / "depth.bin")) {
      expect(false, "Recorder fixture is missing color.mp4 or depth.bin");
      return false;
   }
   return true;
}

void check_render(const std::string &label, const RenderRun &run, const std::filesystem::path &rendered)
{
   if (!run.launched) {
      expect(false, label + " did not launch (Win32 error " + std::to_string(run.launchError) + ")");
      return;
   }
   if (run.timedOut) {
      expect(false, label + " timed out");
      return;
   }
   if (!run.exited) {
      expect(false, label + " did not report an exit code (Win32 error " + std::to_string(run.launchError) + ")");
      return;
   }
   if (run.exitCode != 0) {
      expect(false, label + " exited " + std::to_string(run.exitCode) + "\n--- renderer output ---\n" + run.output
         + "-----------------------");
      return;
   }

   const std::filesystem::path color = rendered / "color.mp4";
   const std::filesystem::path depth = rendered / "depth.bin";
   expect(file_nonempty(color), label + " did not create a non-empty " + utf8(color.wstring()));
   expect(file_nonempty(depth), label + " did not create a non-empty " + utf8(depth.wstring()));

   const std::string report = read_text(rendered / "render.json");
   expect(report.find("\"video\": \"h264\"") != std::string::npos,
      label + " did not report a written H.264 video:\n" + report + "\n--- renderer output ---\n" + run.output);
}

} // namespace

int wmain(int count, wchar_t **arguments)
{
   if (count != 2) {
      std::cerr << "usage: prismshade_render_path_tests <prismshade-render.exe>\n";
      return 1;
   }

   const std::filesystem::path executable = arguments[1];
   if (!file_nonempty(executable)) {
      std::cerr << "FAIL: prismshade-render executable not found: " << utf8(executable.wstring()) << "\n";
      return 1;
   }

   std::error_code error;
   const std::filesystem::path temp = std::filesystem::temp_directory_path(error);
   if (error) {
      std::cerr << "FAIL: temp directory unavailable: " << error.message() << "\n";
      return 1;
   }

   TempRoot root;
   root.path = temp / (L"PrismShade R\u00e9nder Test " + std::to_wstring(GetCurrentProcessId()) + L"-"
      + std::to_wstring(GetTickCount64()));
   if (std::filesystem::exists(root.path, error)) {
      std::cerr << "FAIL: temporary test directory already exists: " << utf8(root.path.wstring()) << "\n";
      return 1;
   }
   if (!std::filesystem::create_directories(root.path, error) || error) {
      std::cerr << "FAIL: could not create temporary test directory: " << error.message() << "\n";
      return 1;
   }
   root.owned = true;

   const std::filesystem::path take = root.path / L"take-render-path";
   const std::filesystem::path rendered = take / L"rendered";

   bool fixture = false;
   try {
      fixture = create_fixture(take);
   } catch (const std::exception &exception) {
      expect(false, std::string("Recorder fixture threw: ") + exception.what());
   }

   if (fixture) {
      const RenderRun plain = run_renderer(executable, take, root.path / L"render-plain.log");
      check_render("plain-path render", plain, rendered);

      // The second run uses the verbatim path and the same default rendered
      // folder, which is the overwrite check. Remove only the report so the
      // second run has to write its own; the video and depth outputs remain in
      // place for the sink writer and depth writer to replace.
      std::error_code ignored;
      std::filesystem::remove(rendered / L"render.json", ignored);

      const std::wstring plainText = take.wstring();
      const std::wstring verbatimText = L"\\\\?\\" + plainText;
      const RenderRun verbatim = run_renderer(executable, std::filesystem::path(verbatimText),
         root.path / L"render-verbatim.log");
      check_render("verbatim-path overwrite render", verbatim, rendered);

      // BUG-022 & BUG-025: odd window dimensions + mid-recording resize + odd --height
      // must encode cleanly to even H.264 dimensions without freezing or failing.
      const std::filesystem::path oddTake = root.path / L"take-odd-resize";
      {
         Recorder oddRecorder;
         std::string problem;
         const std::uint32_t oddW = 321;
         const std::uint32_t oddH = 181;
         expect(oddRecorder.start(oddTake, oddW, oddH, kFps, problem),
            "BUG-022: Recorder starts on odd dimensions 321x181: " + problem);
         std::vector<std::uint8_t> oddBgra(static_cast<std::size_t>(oddW) * oddH * 4, 180);
         std::vector<float> oddDepth(static_cast<std::size_t>(oddW) * oddH, 0.5f);
         std::vector<std::uint8_t> resizedBgra(static_cast<std::size_t>(340) * 190 * 4, 210);
         std::vector<float> resizedDepth(static_cast<std::size_t>(340) * 190, 0.4f);
         for (std::uint32_t f = 0; f < 4; ++f) {
            const std::int64_t pts = static_cast<std::int64_t>(f) * 10'000'000LL / kFps;
            if (f < 2) {
               oddRecorder.submit_at(oddBgra.data(), oddW, oddH, oddDepth.data(), oddW, oddH, pts);
            } else {
               oddRecorder.submit_at(resizedBgra.data(), 340, 190, resizedDepth.data(), 340, 190, pts);
            }
         }
         oddRecorder.stop();
         expect(oddRecorder.videoState() == "h264",
            "BUG-022: odd-size recorder produced H.264 (" + oddRecorder.videoState() + ")");
         expect(file_nonempty(oddTake / "color.mp4") && file_nonempty(oddTake / "depth.bin"),
            "BUG-022: odd/resized take wrote color.mp4 and depth.bin");
         const std::filesystem::path oddRendered = oddTake / L"rendered";
         const RenderRun oddRun = run_renderer(executable, oddTake, root.path / L"render-odd.log", L"--height 181");
         check_render("BUG-025 odd-height render", oddRun, oddRendered);
      }
   }

   if (!root.cleanup()) {
      expect(false, "could not remove temporary test directory " + utf8(root.path.wstring()));
   }

   if (g_failures == 0) {
      std::cout << "render paths: all checks passed\n";
      return 0;
   }
   std::cout << "render paths: " << g_failures << " failed\n";
   return 1;
}

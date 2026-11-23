#include "../hardening/MSSpoof.h"
#include "../platform/MSWin32.h"
#include "../loaders/MSWindowsLoader.h"
#include "../loaders/MSLoaderPreflight.h"
#include "../loaders/MSManualMap.h"
#include "../transport/MSDepthPacket.h"
#include "../overlay/MSOverlayWindow.h"
#include "MSWindowsHost.h"
#include "MSControlPipe.h"
#include "../platform/MSProcessLog.h"
#include "../platform/MSConsoleMirror.h"
#include "../platform/MSProtect.h"

#include <shellapi.h>
#include <tlhelp32.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>
#include <vector>
#include <mutex>
#include <exception>
#include <atomic>

using namespace prismshade::windows;

static Handle stopped;
static Handle finished;
static Handle controlStopped;
static HWND statusWindow = nullptr;
static std::atomic<DWORD> consoleEvent{MAXDWORD};
static_assert(std::atomic<DWORD>::is_always_lock_free);
static std::filesystem::path directory;
static std::filesystem::path logDirectory;
static ControlState controlState;
static std::mutex controlLock;
// Roblox sessions capture the client's window from outside its process
// (ADR 0038). --hook-capture keeps the loader path for a client that accepts
// it; fixtures always use the loader, since the controls exercise it.
static bool hookCapture = false;
// Every adopted client joins this job.  The job is created with
// KILL_ON_JOB_CLOSE, so the moment this controller process ends - Quit, the
// console closing, a crash, a taskkill - Windows closes the handle and the
// client goes with it.  Closing PrismShade used to leave an untethered client
// running with a flipped context table and no owner.

// Whether ending a session ends the game with it. Read from the environment the
// launcher sets; both the job object and end_session consult this one value.
static bool close_with_app()
{
   wchar_t flag[8]{};
   return GetEnvironmentVariableW(MS_WSTR(0x0201, L"PRISMSHADE_CLOSE_ROBLOX"), flag, 8) > 0 && flag[0] == L'1';
}

static NOTIFYICONDATAW tray{};
static constexpr wchar_t RunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

static bool startup(bool enable)
{
   HKEY key = nullptr;
   const LSTATUS opened = RegCreateKeyExW(HKEY_CURRENT_USER, RunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
   if (opened != ERROR_SUCCESS) { std::fprintf(stderr, "ERROR startup registry open status=%ld\n", opened); return false; }
   const std::wstring command = L"\"" + (directory / L"injector.exe").wstring() + L"\" --watch";
   if (enable && command.size() > 260) { std::fputs("ERROR startup command exceeds the 260-character limit\n", stderr); RegCloseKey(key); return false; }
   const LSTATUS result = enable ? RegSetValueExW(key, L"PrismShadeWindows", 0, REG_SZ,
      reinterpret_cast<const BYTE *>(command.c_str()), static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)))
      : RegDeleteValueW(key, L"PrismShadeWindows");
   RegCloseKey(key);
   const bool success = result == ERROR_SUCCESS || (!enable && result == ERROR_FILE_NOT_FOUND);
   if (!success) std::fprintf(stderr, "ERROR startup registry write/delete status=%ld\n", result);
   return success;
}

// One file, linked into the kit. A hard link is the person's own bytes under a second
// name: nothing is copied, nothing is duplicated on disk, and removing the kit removes
// only the name. Falls back to a copy when the two folders sit on different volumes.
static void link_file(const std::filesystem::path &source, const std::filesystem::path &target)
{
   std::error_code stamp;
   const bool current = std::filesystem::exists(target, stamp) && !stamp
      && std::filesystem::last_write_time(target, stamp) >= std::filesystem::last_write_time(source, stamp);
   if (current) return;

   std::filesystem::remove(target, stamp);
   if (!CreateHardLinkW(target.c_str(), source.c_str(), nullptr)) {
      std::filesystem::copy_file(source, target, std::filesystem::copy_options::overwrite_existing, stamp);
   }
}

// Every file under `from` gets a name under `to`, then names whose source is gone are
// removed. Deleting an effect in the person's folder deletes it from the kit too, so a
// search path never lists a file that no longer exists.
static void mirror_tree(const std::filesystem::path &from, const std::filesystem::path &to)
{
   std::error_code walk;
   std::filesystem::create_directories(to, walk);
   if (walk) return;

   std::vector<std::filesystem::path> folders;
   if (std::filesystem::is_directory(from, walk)) {
      for (std::filesystem::recursive_directory_iterator it(from, walk), end; !walk && it != end; it.increment(walk)) {
         const std::filesystem::path relative = std::filesystem::relative(it->path(), from, walk);
         if (walk || relative.empty()) break;

         if (!it->is_regular_file(walk)) continue;
         const std::filesystem::path target = to / relative;
         std::error_code parent;
         std::filesystem::create_directories(target.parent_path(), parent);
         if (parent) continue;
         link_file(it->path(), target);
      }
   }

   for (std::filesystem::recursive_directory_iterator it(to, walk), end; !walk && it != end; it.increment(walk)) {
      if (it->is_directory(walk)) {
         folders.push_back(std::filesystem::relative(it->path(), to, walk));
         continue;
      }
      const std::filesystem::path relative = std::filesystem::relative(it->path(), to, walk);
      if (walk) break;
      if (!std::filesystem::exists(from / relative, walk)) {
         std::error_code ignored;
         std::filesystem::remove(it->path(), ignored);
      }
   }

   // Deepest first, so a folder emptied by the prune above can go too.
   std::sort(folders.begin(), folders.end(), [](const auto &left, const auto &right) {
      return left.native().size() > right.native().size();
   });
   for (const auto &folder : folders) {
      std::error_code ignored;
      std::filesystem::remove(to / folder, ignored);
   }
}

// ReShade compiles every .fx it can see at startup. Its SkipLoadingDisabledEffects
// setting is documented but ignored by 6.8 - a session with one enabled effect
// still compiled 665 files here. The reliable lever is the search path: mirror only
// the effects the current preset names, so what is not in use is never compiled.
[[maybe_unused]] static void mirror_preset_effects(const std::filesystem::path &person,
   const std::filesystem::path &target, const std::filesystem::path &preset)
{
   std::error_code error;
   std::filesystem::remove_all(target, error);
   std::filesystem::create_directories(target, error);
   if (error) return;

   std::string text;
   {
      std::FILE *file = nullptr;
      if (_wfopen_s(&file, preset.c_str(), L"rb") == 0 && file != nullptr) {
         char buffer[8192];
         std::size_t read = 0;
         while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, read);
         std::fclose(file);
      }
   }

   std::vector<std::string> wanted;
   const std::string key = "Techniques=";
   const std::size_t at = text.find(key);
   if (at != std::string::npos) {
      const std::size_t end = text.find('\n', at);
      std::string line = text.substr(at + key.size(),
         end == std::string::npos ? std::string::npos : end - (at + key.size()));
      std::size_t start = 0;
      while (start < line.size()) {
         const std::size_t comma = line.find(',', start);
         std::string token = line.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
         const std::size_t nameAt = token.find('@');
         if (nameAt != std::string::npos) {
            std::string name = token.substr(nameAt + 1);
            while (!name.empty() && (name.back() == '\r' || name.back() == ' ')) name.pop_back();
            for (char &character : name) {
               if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
            }
            if (!name.empty()) wanted.push_back(name);
         }
         if (comma == std::string::npos) break;
         start = comma + 1;
      }
   }

   const auto source = person / L"Shaders";
   std::error_code walk;
   for (std::filesystem::recursive_directory_iterator it(source, walk), last; !walk && it != last; it.increment(walk)) {
      if (!it->is_regular_file(walk)) continue;
      std::string name = it->path().filename().u8string();
      for (char &character : name) {
         if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
      }
      if (std::find(wanted.begin(), wanted.end(), name) == wanted.end()) continue;

      const std::filesystem::path relative = it->path().lexically_relative(source);
      std::filesystem::path root;
      if (!relative.empty() && *relative.begin() == L"Community") {
         int parts = 0;
         for (const auto &part : relative) {
            root /= part;
            if (++parts == 4) break;
         }
      } else {
         root = relative.parent_path();
      }

      if (root.empty()) {
         // A loose effect: its includes sit beside it at the folder's root.
         std::filesystem::create_directories(target, walk);
         if (!walk) link_file(it->path(), target / relative.filename());
         continue;
      }
      mirror_tree(source / root, target / root);
   }

   // Loose headers never compile, and a loose effect may include them.
   for (std::filesystem::directory_iterator it(person, walk), last; !walk && it != last; it.increment(walk)) {
      if (!it->is_regular_file(walk)) continue;
      if (_wcsicmp(it->path().extension().c_str(), L".fxh") != 0) continue;
      link_file(it->path(), target / it->path().filename());
   }
}

// Effects the person added from the in-game library. They live outside the preset
// until they are enabled, but they were added on purpose, so they stay in the
// search path across sessions.
[[maybe_unused]] static void mirror_loaded_effects(const std::filesystem::path &person,
   const std::filesystem::path &target)
{
   wchar_t profile[32768]{};
   if (GetEnvironmentVariableW(L"LOCALAPPDATA", profile, 32768) == 0) return;
   const std::filesystem::path list = std::filesystem::path(profile) / L"PrismShade" / L"loaded-effects.txt";

   FILE *file = nullptr;
   if (_wfopen_s(&file, list.c_str(), L"rb") != 0 || file == nullptr) return;
   std::string text;
   char buffer[4096];
   std::size_t read = 0;
   while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, read);
   std::fclose(file);

   const auto shaders = person / L"Shaders";
   std::size_t start = 0;
   while (start < text.size()) {
      const std::size_t end = text.find('\n', start);
      std::string line = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
      start = end == std::string::npos ? text.size() : end + 1;
      if (line.empty()) continue;

      // A line from loaded-effects.txt is data, not a path to obey. Absolute paths
      // and any `..` component are refused: a bare name resolved against the
      // person's root produces `..` as the mirror root, and mirroring that prunes
      // the kit's whole Shaders tree.
      const std::filesystem::path entry(line);
      if (entry.is_absolute()) continue;
      bool escapes = false;
      for (const auto &part : entry) {
         if (part == L"..") { escapes = true; break; }
      }
      if (escapes) continue;

      std::filesystem::path source = shaders / entry;
      if (!std::filesystem::is_regular_file(source)) source = person / entry;
      if (!std::filesystem::is_regular_file(source)) continue;

      const std::filesystem::path relative = source.lexically_relative(shaders);
      if (relative.empty() || *relative.begin() == L"..") {
         // A loose file beside the library rather than inside it: one file and its
         // headers, never a tree above the root.
         std::error_code error;
         std::filesystem::create_directories(target, error);
         if (!error) link_file(source, target / source.filename());
         continue;
      }
      std::filesystem::path root;
      if (!relative.empty() && *relative.begin() == L"Community") {
         int parts = 0;
         for (const auto &part : relative) {
            root /= part;
            if (++parts == 4) break;
         }
      } else {
         root = relative.parent_path();
      }

      if (root.empty()) {
         std::error_code error;
         std::filesystem::create_directories(target, error);
         if (!error) link_file(source, target / relative.filename());
         continue;
      }
      mirror_tree(shaders / root, target / root);
   }
}

// The merged image: every role is this same file, relaunched with a mode flag.
static std::filesystem::path runtime_image()
{
   wchar_t path[32768]{};
   if (GetModuleFileNameW(nullptr, path, 32768) == 0) return {};
   return std::filesystem::path(path);
}

static void defaults()
{
   const auto preset = directory / L"PrismShadePreset.ini";
   if (!std::filesystem::exists(preset)) {
      FILE *file = open_file(preset.c_str(), L"w");
      if (file) {
         std::fputs(MS_STR(0x0202, "Techniques=\nTechniqueSorting=\n"), file);
         std::fclose(file);
      }
   }
   // The person's own effects live outside the kit, so an update cannot remove them.
   wchar_t profile[32768]{};
   std::wstring userEffects;
   if (GetEnvironmentVariableW(L"LOCALAPPDATA", profile, 32768) > 0) {
      userEffects = std::wstring(profile) + L"\\PrismShade\\user-effects";
      std::error_code created;
      std::filesystem::create_directories(userEffects, created);
   }

   const auto config = directory / L"ReShade.ini";
   const std::string userEffectsUtf8 = std::filesystem::path(userEffects).u8string();

   // ReShade.ini ships with the kit and names only the kit's own library. It was only
   // written when missing, so the user's folder never reached the search path and
   // ReShade kept reading whichever kit it found - an older version's, in the report.
   // The line is checked and rewritten on every session instead.
   std::string text;
   if (std::filesystem::exists(config)) {
      std::FILE *file = nullptr;
      if (_wfopen_s(&file, config.c_str(), L"rb") == 0 && file != nullptr) {
         char buffer[8192];
         std::size_t read = 0;
         while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, read);
         std::fclose(file);
      }
   }

   // One path, the kit's own. This ReShade treats the whole value as a single glob -
   // its log shows `...\Shaders\**;...\user-effects\**` failing to resolve as one
   // path, error 123 - so the person's folder cannot be a second entry. It is mirrored
   // into the kit under the one glob instead.
   const std::string wanted = MS_STR(0x020f, ".\\reshade-shaders\\Shaders\\**");

   if (!userEffects.empty()) {
      const std::filesystem::path person(userEffects);
      const auto shaders = directory / L"reshade-shaders" / L"Shaders";

      // The preset ReShade actually has open, which is not necessarily the shipped
      // one: the person may have switched to a saved look.
      std::filesystem::path currentPreset = directory / L"PrismShadePreset.ini";
      const std::string presetKey = "PresetPath=";
      const std::size_t presetAt = text.find(presetKey);
      if (presetAt != std::string::npos) {
         const std::size_t presetEnd = text.find('\n', presetAt);
         std::string value = text.substr(presetAt + presetKey.size(),
            presetEnd == std::string::npos ? std::string::npos : presetEnd - (presetAt + presetKey.size()));
         while (!value.empty() && (value.back() == '\r' || value.back() == ' ')) value.pop_back();
         if (!value.empty()) {
            const std::filesystem::path candidate(value);
            currentPreset = candidate.is_absolute() ? candidate : directory / candidate;
         }
      }

      // Compile only what the session uses. ReShade 6.8 compiles every effect it
      // can see, and the full mirror made startup 3 minutes long - one effect on
      // its own took 48 s. Everything installed still shows on the Library page and
      // can be added there, which writes it into loaded-effects.txt.
      mirror_preset_effects(person, shaders / L"User", currentPreset);
      mirror_loaded_effects(person, shaders / L"User");
      // Textures cost nothing until an effect samples them, and an effect that
      // needs one is already compiled only while it is in the preset.
      mirror_tree(person / L"Textures", directory / L"reshade-shaders" / L"Textures" / L"User");
   }

   // Effects are compiled at startup, one at a time. With a whole library mirrored
   // into the kit that is hundreds of compiles before the first frame. ReShade can
   // skip every effect the preset does not use and compile one the moment it is
   // switched on; the cache lives beside the person's effects so an update that
   // wipes the kit does not throw away everything already compiled.
   wchar_t profilePath[32768]{};
   std::wstring cacheFolder;
   if (GetEnvironmentVariableW(L"LOCALAPPDATA", profilePath, 32768) > 0) {
      cacheFolder = std::wstring(profilePath) + L"\\PrismShade\\cache\\reshade";
      std::error_code created;
      std::filesystem::create_directories(cacheFolder, created);
   }
   const std::string cacheValue = cacheFolder.empty()
      ? std::string() : std::filesystem::path(cacheFolder).u8string();

   const bool crlfFile = text.find("\r\n") != std::string::npos;
   bool changed = false;
   const auto set_value = [&](const std::string &name, const std::string &value) {
      if (value.empty()) return;
      const std::string prefix = name + "=";
      const std::size_t at = text.find(prefix);
      if (at != std::string::npos) {
         const std::size_t end = text.find('\n', at);
         const std::size_t stop = end == std::string::npos ? text.size() : end;
         // Compare without the carriage return; a value that matches on CRLF must
         // not rewrite the file on every session.
         const bool crlf = stop > at && text[stop - 1] == '\r';
         const std::size_t length = stop - at - prefix.size() - (crlf ? 1 : 0);
         if (text.compare(at + prefix.size(), length, value) == 0) return;
         text.replace(at, stop - at, prefix + value + (crlf ? "\r" : ""));
      } else {
         if (!text.empty() && text.back() != '\n') text += crlfFile ? "\r\n" : "\n";
         text += prefix + value + (crlfFile ? "\r\n" : "\n");
      }
      changed = true;
   };

   if (text.empty()) {
      FILE *file = open_file(config.c_str(), L"w");
      if (!file) return;
      std::fputs(MS_STR(0x0210, "[GENERAL]\nEffectSearchPaths="), file);
      std::fputs(wanted.c_str(), file);
      std::fputs(MS_STR(0x0211, "\nTextureSearchPaths=.\\reshade-shaders\\Textures\\**\n"
                               "PresetPath=.\\PrismShadePreset.ini\n"
                               "SkipLoadingDisabledEffects=0\nNoEffectCache=0\n"), file);
      if (!cacheValue.empty()) {
         std::fputs("IntermediateCachePath=", file);
         std::fputs(cacheValue.c_str(), file);
         std::fputs("\n", file);
      }
      std::fputs(MS_STR(0x0212, "\n[INPUT]\nKeyOverlay=36,0,0,0\n"), file);
      std::fclose(file);
      return;
   }

   set_value(MS_STR(0x0213, "EffectSearchPaths"), wanted);
   set_value("SkipLoadingDisabledEffects", "0");
   set_value("NoEffectCache", "0");
   set_value("IntermediateCachePath", cacheValue);
   if (!changed) return;

   FILE *file = open_file(config.c_str(), L"w");
   if (!file) return;
   std::fwrite(text.data(), 1, text.size(), file);
   std::fclose(file);
}

static void notice(const wchar_t *message)
{
   if (!statusWindow) return;
   NOTIFYICONDATAW notification = tray;
   notification.uFlags = NIF_INFO;
   notification.dwInfoFlags = NIIF_INFO;
   wcsncpy_s(notification.szInfoTitle, L"PrismShade", _TRUNCATE);
   wcsncpy_s(notification.szInfo, message, _TRUNCATE);
   Shell_NotifyIconW(NIM_MODIFY, &notification);
}

static bool run_entry(DWORD pid, std::uint64_t creation, bool start, DWORD *resultCode = nullptr)
{
   std::wstring executable = (directory / L"injector.exe").wstring();
   std::wstring action = start ? L"start" : L"stop";
   std::wstring number = std::to_wstring(pid);
   std::wstring runtime = (directory / L"PrismShadeRuntime.dll").wstring();
   wchar_t *arguments[] = {executable.data(), action.data(), number.data(), runtime.data()};
   const int result = runtime_command(4, arguments, creation);
   if (resultCode) *resultCode = static_cast<DWORD>(result);
   return result == 0;
}

static bool run_manual_entry(DWORD pid, std::uint64_t creation, bool start, DWORD *resultCode = nullptr, bool bringUp = false)
{
   std::printf("STATUS Manual-map %s target=%lu creation=%llu\n",
      start ? "start" : "stop", pid,
      static_cast<unsigned long long>(creation));
   const std::filesystem::path runtime = directory / L"PrismShadeRuntime.dll";
   // manual_map_pid opens through NtOpenProcess with a minimal access mask and
   // closes the handle inside the call; the caller never holds a writable
   // handle to the target.
   const bool ok = manual_map_pid(pid, runtime, start, creation, bringUp);
   if (resultCode) *resultCode = ok ? ERROR_SUCCESS : ERROR_GEN_FAILURE;
   return ok;
}

struct Session {
   DWORD pid = 0;
   std::uint64_t creation = 0;
   Handle target;
   Handle reservation;
   Handle job;
   Handle overlay;
   bool autoLaunchAttempted = false;
   bool attempted = false;
   bool started = false;
   bool manualDelivery = false;
   DWORD failure = 0;
   // Set when the client keeps its process handle but loses every window.  The
   // half-dead state that used to need a manual taskkill starts here.
   ULONGLONG windowlessSince = 0;
};

struct RendererProcess {
   ProcessIdentity target{};
   ProcessIdentity identity{};
   Handle process;
   ULONGLONG started = GetTickCount64();
};

static std::map<DWORD, RendererProcess> registeredRenderers;

static void collect_renderers()
{
   for (auto iterator = registeredRenderers.begin(); iterator != registeredRenderers.end();) {
      auto &renderer = iterator->second;
      if (WaitForSingleObject(renderer.process.get(), 0) != WAIT_OBJECT_0) { ++iterator; continue; }
      DWORD code = 0;
      const BOOL observed = GetExitCodeProcess(renderer.process.get(), &code);
      bool captureReady = false;
      for (const auto &entry : controlState.sessions()) {
         if (entry.message.target == renderer.target && entry.message.stage != ControlStage::Failed
            && WaitForSingleObject(stopped.get(), 0) == WAIT_TIMEOUT && matching_process(renderer.target)) captureReady = true;
      }
      std::printf("OVERLAY exited renderer=%u target=%u exit-observed=%u exit-code=%lu capture-ready=%u\n",
         renderer.identity.pid, renderer.target.pid, observed ? 1U : 0U, code, captureReady ? 1U : 0U);
      // An overlay that dies within seconds of starting is almost always the
      // neural consumer loaded into a process it does not fit. Take it out so the
      // next Start still has FX, and say so.
      if (code != 0 && GetTickCount64() - renderer.started < 10000) {
         const auto neural = directory / L"winmm.dll";
         const auto off = directory / L"winmm.dll.off";
         std::error_code error;
         if (std::filesystem::exists(neural, error)) {
            std::filesystem::rename(neural, off, error);
            if (!error) {
               std::fputs("DLSS neural consumer disabled after an early overlay exit (winmm.dll.off)\n", stdout);
               std::fflush(stdout);
            }
         }
      }
      controlState.detach(renderer.target, renderer.identity);
      if (captureReady) std::printf(MS_STR(0x0301, "STATUS Open %s target=%u\n"), utf8_path(OverlayExecutable).c_str(), renderer.target.pid);
      iterator = registeredRenderers.erase(iterator);
   }
}

static bool identify(Session &session, DWORD pid)
{
   session.pid = pid;
   // PROCESS_SET_QUOTA is what AssignProcessToJobObject needs; PROCESS_TERMINATE
   // is what the job needs to end an adopted client.
   session.target.reset(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION
      | PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, pid));
   if (!session.target) { session.failure = GetLastError(); return false; }
   if (!same_account(session.target.get())) { session.failure = ERROR_ACCESS_DENIED; return false; }
   FILETIME created{}, exited{}, kernel{}, user{};
   if (!GetProcessTimes(session.target.get(), &created, &exited, &kernel, &user)) { session.failure = GetLastError(); return false; }
   std::memcpy(&session.creation, &created, sizeof(session.creation));
   // The client is never adopted into a kill-on-close job: the game is the user's,
   // and closing PrismShade must leave it running.  Stop is still the way to end
   // a session, and it asks the client to close rather than killing it.
   return true;
}

static bool prepare(Session &session)
{
   session.attempted = true;
   std::printf("STATUS Preparing capture target=%lu creation=%llu\n", session.pid,
      static_cast<unsigned long long>(session.creation));
   const std::wstring reservation = L"Local\\PrismShadeTarget-" + std::to_wstring(session.pid)
      + L"-" + std::to_wstring(session.creation);
   session.reservation.reset(CreateMutexW(nullptr, FALSE, reservation.c_str()));
   const DWORD reservationError = GetLastError();
   if (!session.reservation || reservationError == ERROR_ALREADY_EXISTS) { session.failure = reservationError; return false; }
   // bringUp allocates the bridge page and the rel32 trampoline page in the
   // target and keeps the publisher threads out of it, which is what the real
   // client needs.  It is scoped to the client: the self-tests map the runtime
   // into a host of ours where the publisher path must stay intact, or the
   // readiness handshake never fires.
   bool targetIsClient = false;
   {
      wchar_t imagePath[MAX_PATH * 2]{};
      DWORD imageLength = static_cast<DWORD>(sizeof(imagePath) / sizeof(imagePath[0]));
      if (QueryFullProcessImageNameW(session.target.get(), 0, imagePath, &imageLength)) {
         const std::wstring image(imagePath, imageLength);
         targetIsClient = image.find(L"RobloxPlayerBeta.exe") != std::wstring::npos;
      }
   }
   const bool ok = hookCapture
      ? run_manual_entry(session.pid, session.creation, true, &session.failure, targetIsClient)
      : run_entry(session.pid, session.creation, true, &session.failure);
   if (!ok) {
      notice(L"Runtime loading failed. See the active injector log for the observed error.");
      return false;
   }
   session.started = true;
   session.manualDelivery = hookCapture;
   std::printf("CAPTURE ready target=%lu\n", session.pid);
   return true;
}

// Window capture needs no delivery: the session is reserved, nothing is
// loaded, and the overlay captures the window the controller selected.
static bool prepare_window_capture(Session &session)
{
   session.attempted = true;
   std::printf("STATUS Preparing window capture target=%lu creation=%llu\n", session.pid,
      static_cast<unsigned long long>(session.creation));
   const std::wstring reservation = L"Local\\PrismShadeTarget-" + std::to_wstring(session.pid)
      + L"-" + std::to_wstring(session.creation);
   session.reservation.reset(CreateMutexW(nullptr, FALSE, reservation.c_str()));
   const DWORD reservationError = GetLastError();
   if (!session.reservation || reservationError == ERROR_ALREADY_EXISTS) { session.failure = reservationError; return false; }
   std::printf("CAPTURE ready target=%lu mode=window\n", session.pid);
   return true;
}

// The window writes the session's output height, frame generation and capture rate
// into Session.ini before a session starts. The overlay reads them from its
// environment - and the overlay the controller starts inherits this process's block.
// Without this, the controller's own automatic start carried none of them: frame
// generation and output scaling ran on their defaults while the window's copy of the
// same settings never reached a process, because the launcher only starts an overlay
// when none is running, and the controller's is already up by then.
static void apply_session_settings(const std::filesystem::path &folder)
{
   FILE *file = nullptr;
   if (_wfopen_s(&file, (folder / MS_WSTR(0x0205, L"Session.ini")).c_str(), L"rb") != 0 || !file) {
      // No file: a session started outside the window. Clear anything inherited so a
      // previous session's numbers cannot leak into this one.
      SetEnvironmentVariableW(MS_WSTR(0x020c, L"PRISMSHADE_OUTPUT"), nullptr);
      SetEnvironmentVariableW(MS_WSTR(0x020d, L"PRISMSHADE_FRAMEGEN"), nullptr);
      SetEnvironmentVariableW(MS_WSTR(0x020e, L"PRISMSHADE_RECORD_FPS"), nullptr);
      return;
   }

   std::string text;
   char buffer[4096];
   std::size_t read = 0;
   while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, read);
   std::fclose(file);

   const auto value = [&](const char *key) -> std::string {
      const std::string wanted = std::string(key) + "=";
      std::size_t at = text.find(wanted);
      while (at != std::string::npos && at != 0 && text[at - 1] != '\n') at = text.find(wanted, at + 1);
      if (at == std::string::npos) return {};
      const std::size_t start = at + wanted.size();
      const std::size_t end = text.find('\n', start);
      std::string found = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
      while (!found.empty() && (found.back() == '\r' || found.back() == ' ')) found.pop_back();
      return found;
   };

   const auto apply = [](const wchar_t *name, const std::string &raw, bool keepZero) {
      if (raw.empty() || (!keepZero && raw == "0")) {
         SetEnvironmentVariableW(name, nullptr);
         return;
      }
      const std::wstring wide(raw.begin(), raw.end());
      SetEnvironmentVariableW(name, wide.c_str());
   };

   apply(MS_WSTR(0x0206, L"PRISMSHADE_OUTPUT"), value(MS_STR(0x0207, "outputHeight")), false);
   apply(MS_WSTR(0x0208, L"PRISMSHADE_FRAMEGEN"), value(MS_STR(0x0209, "frameGeneration")), true);
   apply(MS_WSTR(0x020a, L"PRISMSHADE_RECORD_FPS"), value(MS_STR(0x020b, "captureFps")), false);
}

static bool begin(Session &session, bool control)
{
   if (!prepare(session)) return false;
   session.job.reset(CreateJobObjectW(nullptr, nullptr));
   // Whether closing PrismShade closes the game with it. The launcher passes the
   // person's choice in the environment; the default is to leave the game running.
   JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
   const bool closeWithApp = close_with_app();
   if (closeWithApp) {
      limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
   }
   if (!session.job || !SetInformationJobObject(session.job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) return false;
   std::printf("JOB close-with-app=%u\n", closeWithApp ? 1u : 0u);
   apply_session_settings(directory);
   const auto overlay = runtime_image();
   std::wstring command = L"\"" + overlay.wstring() + (control ? L"\" --overlay --check " : L"\" --overlay --pid ") + std::to_wstring(session.pid);
   STARTUPINFOW startupInfo{};
   startupInfo.cb = sizeof(startupInfo);
   PROCESS_INFORMATION process{};
   if (!CreateProcessW(overlay.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED,
      nullptr, directory.c_str(), &startupInfo, &process)) {
      std::fprintf(stderr, "Overlay launch failed: Windows error %lu target=%lu\n", GetLastError(), session.pid);
      return false;
   }
   session.overlay.reset(process.hProcess);
   Handle thread(process.hThread);
   if (!AssignProcessToJobObject(session.job.get(), session.overlay.get())) {
      TerminateProcess(session.overlay.get(), 1);
      return false;
   }
   if (ResumeThread(thread.get()) == static_cast<DWORD>(-1)) return false;
   std::printf("OVERLAY started pid=%lu target=%lu\n", process.dwProcessId, session.pid);
   std::fflush(stdout);
   return true;
}

// Start the ordinary renderer once for the selected live session. Its normal
// controller handshake retains duplicate-renderer and process-identity checks.
static void start_renderer(Session &session)
{
   session.autoLaunchAttempted = true;
   // This is the path a launcher-started session takes, and it used to skip the
   // session settings: frame generation and output scaling ran on defaults while
   // Session.ini said otherwise. The overlay inherits this process's environment,
   // so the values have to be set before CreateProcess, same as start().
   apply_session_settings(directory);
   const auto executable = runtime_image();
   std::wstring command = L"\"" + executable.wstring() + L"\" --overlay";
   STARTUPINFOW info{};
   info.cb = sizeof(info);
   PROCESS_INFORMATION process{};
   if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
      nullptr, directory.c_str(), &info, &process)) {
      std::fprintf(stderr, "ERROR automatic overlay launch target=%lu code=%lu; open the overlay to retry\n", session.pid, GetLastError());
      return;
   }
   session.overlay.reset(process.hProcess);
   Handle thread(process.hThread);
   std::printf(MS_STR(0x0300, "OVERLAY automatic start renderer=%lu target=%lu\n"), process.dwProcessId, session.pid);
}

static BOOL CALLBACK close_window(HWND window, LPARAM pid)
{
   DWORD process = 0;
   GetWindowThreadProcessId(window, &process);
   if (process == static_cast<DWORD>(pid)) PostMessageW(window, WM_CLOSE, 0, 0);
   return TRUE;
}

static void finish(Session &session)
{
   if (session.overlay && WaitForSingleObject(session.overlay.get(), 0) != WAIT_OBJECT_0) {
      EnumWindows(close_window, static_cast<LPARAM>(GetProcessId(session.overlay.get())));
      if (WaitForSingleObject(session.overlay.get(), 3000) != WAIT_OBJECT_0) TerminateProcess(session.overlay.get(), 1);
   }
   session.overlay.reset();
   session.job.reset();
   if (session.started && session.manualDelivery && WaitForSingleObject(session.target.get(), 0) != WAIT_OBJECT_0) {
      // A manually mapped image is not in the loader module list, so stopping it
      // used to mean mapping a second copy into the live client just to call the
      // close export -- and that second map is what ended the client with
      // 0xC0000141 on the stop pass.  The image stays resident until the game
      // exits; nothing here holds a writable handle to it.
      std::printf("STOP capture left resident target=%lu\n", session.pid);
   } else if (session.started && WaitForSingleObject(session.target.get(), 0) != WAIT_OBJECT_0) {
      // Stop through the same delivery path that loaded the runtime: a
      // manually mapped image is absent from the loader module list, so the
      // ordinary loader stop cannot find it.
      const bool stoppedOk = hookCapture ? run_manual_entry(session.pid, session.creation, false)
                                         : run_entry(session.pid, session.creation, false);
      if (!stoppedOk)
         std::fprintf(stderr, "ERROR capture stop failed target=%lu; see loader output\n", session.pid);
   }
   session.started = false;
   // Leaving the game running is the default. The launcher's switch decides, and it
   // reaches here through the same variable the job object reads: before this,
   // stopping a session closed the client whatever the switch said, because this
   // function asked it to close and then killed it.
   if (!close_with_app()) {
      std::printf("TARGET left running pid=%lu close-with-app=0\n", session.pid);
      return;
   }

   // The job object only fires when this process's handle table closes, and the
   // controller deliberately keeps running between sessions - so a hung client
   // outlived it.  Ask first, kill only if asking fails: a hard TerminateProcess
   // leaves the client's single-instance state pointing at a window that no
   // longer exists, and the NEXT launch then dies at SingleInstanceGuard with
   // 0x80070578 Invalid window handle.  WM_CLOSE lets it clear that record.
   if (session.target && WaitForSingleObject(session.target.get(), 0) != WAIT_OBJECT_0) {
      if (HWND window = process_window(session.pid)) {
         PostMessageW(window, WM_CLOSE, 0, 0);
         std::printf("TARGET close-request pid=%lu window=%p\n", session.pid,
            static_cast<void *>(window));
         WaitForSingleObject(session.target.get(), 10000);
      }
      if (WaitForSingleObject(session.target.get(), 0) != WAIT_OBJECT_0) {
         const BOOL killed = TerminateProcess(session.target.get(), static_cast<UINT>(-2));
         std::printf("TARGET force-quit pid=%lu ok=%u code=%lu\n", session.pid,
            killed ? 1U : 0U, killed ? 0UL : GetLastError());
         if (killed) WaitForSingleObject(session.target.get(), 3000);
      }
   }
}

// A client that answers a null message within 300 ms is alive.  Its top-level
// window can be missing for a moment while Roblox rebuilds the swapchain, and
// treating that gap as death is what terminated pid 65560 on 06:32.
static bool process_responding(DWORD pid)
{
   struct Probe { DWORD pid; bool found; } probe{pid, false};
   EnumWindows([](HWND window, LPARAM data) -> BOOL {
      auto probe = reinterpret_cast<Probe *>(data);
      DWORD owner = 0;
      GetWindowThreadProcessId(window, &owner);
      if (owner != probe->pid) return TRUE;
      DWORD_PTR result = 0;
      if (SendMessageTimeoutW(window, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 300,
             &result) != 0) {
         probe->found = true;
         return FALSE;
      }
      return TRUE;
   }, reinterpret_cast<LPARAM>(&probe));
   return probe.found;
}

static void close_registered(ProcessIdentity renderer)
{
   Handle process(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, renderer.pid));
   if (!process || !(process_identity(process.get()) == renderer)) return;
   EnumWindows(close_window, static_cast<LPARAM>(renderer.pid));
}

static void serve_control(HANDLE pipe)
{
   while (WaitForSingleObject(controlStopped.get(), 0) != WAIT_OBJECT_0) {
      if (!pipe_connect(pipe, controlStopped.get(), 500)) continue;
      ControlMessage request{};
      if (control_request(pipe, request, runtime_image(), controlStopped.get())) {
         ControlMessage response{};
         bool changed = request.operation != ControlOperation::Report;
         {
            std::lock_guard<std::mutex> guard(controlLock);
            collect_renderers();
            for (const auto &entry : controlState.sessions()) {
               if (entry.message.renderer.pid != 0 && !matching_process(entry.message.renderer)) {
                  std::printf("STATUS Open %s target=%u; previous renderer exited\n",
                     utf8_path(OverlayExecutable).c_str(), entry.message.target.pid);
                  controlState.detach(entry.message.target, entry.message.renderer);
               }
               if (entry.message.target == request.target)
                  changed = changed || entry.message.stage != request.stage || entry.message.error != request.error;
            }
            if (request.operation == ControlOperation::Discover) response = controlState.discover();
            else if (request.operation == ControlOperation::Register || request.operation == ControlOperation::Activate)
               response = controlState.register_renderer(request);
            else response = controlState.report(request);
            const bool ownRegistration = (request.operation == ControlOperation::Register || request.operation == ControlOperation::Activate)
               && response.renderer == request.renderer && response.stage == ControlStage::Connecting;
            if (ownRegistration && registeredRenderers.find(request.renderer.pid) == registeredRenderers.end()) {
               RendererProcess renderer;
               renderer.target = request.target;
               renderer.identity = request.renderer;
               renderer.process.reset(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, renderer.identity.pid));
               if (renderer.process && process_identity(renderer.process.get()) == renderer.identity)
                  registeredRenderers.emplace(renderer.identity.pid, std::move(renderer));
               else {
                  controlState.detach(request.target, request.renderer);
                  response.stage = ControlStage::Failed;
                  response.error = ControlIdentityError;
               }
            }
            response.operation = request.operation;
         }
         if (changed && request.operation != ControlOperation::Discover) {
            std::printf("STATUS %s target=%u renderer=%u code=%u\n", control_stage_name(response.stage),
               response.target.pid, response.renderer.pid, response.error);
         }
         if (control_reply(pipe, response, controlStopped.get())) {
            unsigned char acknowledged = 0;
            pipe_transfer(pipe, &acknowledged, 1, false, controlStopped.get(), 250);
         }
      } else std::fprintf(stderr, "CONTROL rejected request error=%lu\n", GetLastError());
      DisconnectNamedPipe(pipe);
   }
}

static bool client_library_beside_executable(DWORD pid)
{
   Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
   if (!process) return false;
   wchar_t path[MAX_PATH * 2]{};
   DWORD size = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
   if (!QueryFullProcessImageNameW(process.get(), 0, path, &size)) return false;
   std::error_code error;
   return std::filesystem::exists(std::filesystem::path(path).parent_path() / L"RobloxPlayerBeta.dll", error);
}

static std::vector<DWORD> roblox_processes()
{
   std::vector<DWORD> result;
   Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
   PROCESSENTRY32W entry{};
   entry.dwSize = sizeof(entry);
   if (!snapshot || !Process32FirstW(snapshot.get(), &entry)) return result;
   do {
      const bool renamedName = renamed_client_name(entry.szExeFile);
      const bool libraryBeside = renamedName && client_library_beside_executable(entry.th32ProcessID);
      if (roblox_client_process(entry.szExeFile, libraryBeside)) result.push_back(entry.th32ProcessID);
   } while (Process32NextW(snapshot.get(), &entry));
   return result;
}

static void watch(DWORD fixture = 0, bool observeOnly = false)
{
   std::map<DWORD, Session> sessions;
   std::map<DWORD, DWORD> inspectionFailures;
   DWORD lastForeground = 0;
   std::uint64_t focusSequence = 0;
   ControlStage selection = ControlStage::Waiting;
   // Created before the first client is adopted, and never closed on purpose:
   // its closure is the signal that takes the client down with this process.
   // No kill-on-exit job: closing PrismShade leaves the client running.
   const bool windowCapture = fixture == 0 && !hookCapture;
   std::puts(observeOnly ? "MODE Observation only: no runtime loading, capture or overlay. Login startup is unchanged."
      : windowCapture ? "MODE Window capture: the Roblox window is captured from outside; nothing is loaded into Roblox."
      : "MODE Capture enabled: one loading attempt per Roblox session.");
   std::puts("STATUS Waiting for Roblox");
   try {
   while (WaitForSingleObject(stopped.get(), 500) != WAIT_OBJECT_0) {
      DWORD foreground = 0;
      GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
      if (foreground != lastForeground) { ++focusSequence; lastForeground = foreground; }
      {
         std::lock_guard<std::mutex> guard(controlLock);
         collect_renderers();
      }
      for (auto iterator = sessions.begin(); iterator != sessions.end();) {
         auto &session = iterator->second;
         if (WaitForSingleObject(session.target.get(), 0) == WAIT_OBJECT_0) {
            const ProcessIdentity target{session.pid, session.creation};
            DWORD code = 0;
            const BOOL observed = GetExitCodeProcess(session.target.get(), &code);
            ControlStage stage = ControlStage::Waiting;
            {
               std::lock_guard<std::mutex> guard(controlLock);
               for (const auto &entry : controlState.sessions())
                  if (entry.message.target == target) stage = entry.message.stage;
            }
            std::printf("TARGET exited pid=%lu creation=%llu exit-observed=%u exit-code=%lu (0x%08lx) capture-attempted=%u capture-started=%u stage=%s\n",
               session.pid, static_cast<unsigned long long>(session.creation), observed ? 1U : 0U, code, code,
               session.attempted ? 1U : 0U, session.started ? 1U : 0U, control_stage_name(stage));
            {
               std::lock_guard<std::mutex> guard(controlLock);
               for (const auto &entry : controlState.sessions())
                  if (entry.message.target == target) close_registered(entry.message.renderer);
               controlState.remove(target);
            }
            finish(session);
            iterator = sessions.erase(iterator);
            if (sessions.empty()) std::puts("STATUS Waiting for Roblox");
         } else {
            // A client that still holds a live process handle but has had no
            // window for a long time is the state this kit used to leave behind.
            // Twenty seconds was the old bar and it fired on a working client:
            // Roblox drops its top-level window for a moment while it rebuilds
            // the swapchain, the watchdog read that as gone, and pid 65560 was
            // terminated by this very line - the "crash" in the 06:32 log.
            // Two minutes, and only when the process also stops answering: a
            // client that is still pumping messages is alive and none of this
            // process's business.
            const HWND liveWindow = process_window(session.pid);
            if (liveWindow != nullptr) {
               session.windowlessSince = 0;
            } else if (session.windowlessSince == 0) {
               session.windowlessSince = GetTickCount64();
            } else if (GetTickCount64() - session.windowlessSince > 120000
                       && !process_responding(session.pid)) {
               session.windowlessSince = 0;
               const BOOL killed = TerminateProcess(session.target.get(), static_cast<UINT>(-2));
               std::printf("TARGET watchdog-quit pid=%lu windowless=120s unresponsive=1 ok=%u code=%lu\n",
                  session.pid, killed ? 1U : 0U, killed ? 0UL : GetLastError());
            }
            ++iterator;
         }
      }
      for (DWORD pid : fixture != 0 ? std::vector<DWORD>{fixture} : roblox_processes()) {
         auto found = sessions.find(pid);
         if (found == sessions.end()) {
            Session session;
            if (!identify(session, pid)) {
               const auto previous = inspectionFailures.find(pid);
               if (previous == inspectionFailures.end() || previous->second != session.failure)
                  std::fprintf(stderr, "STATUS Failed: target inspection/account check target=%lu code=%lu\n", pid, session.failure);
               if (inspectionFailures.size() >= 64) inspectionFailures.erase(inspectionFailures.begin());
               inspectionFailures[pid] = session.failure;
               continue;
            }
            if (sessions.size() >= 16) {
               std::fprintf(stderr, "STATUS Failed: session limit of 16 reached target=%lu\n", pid);
               continue;
            }
            inspectionFailures.erase(pid);
            std::printf("TARGET selected pid=%lu creation=%llu mode=%s\n", pid,
               static_cast<unsigned long long>(session.creation), observeOnly ? "observe" : windowCapture ? "window-capture" : "capture");
            found = sessions.emplace(pid, std::move(session)).first;
            if (observeOnly && fixture != 0) {
               const auto name = L"Local\\PrismShadeObserved-" + std::to_wstring(pid);
               Handle event(OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str()));
               if (event) SetEvent(event.get());
            }
         }
         if (observeOnly) continue;
         auto &session = found->second;
         const ProcessIdentity target{session.pid, session.creation};
         RECT bounds{};
         const bool visible = target_client_bounds(process_window(pid), bounds);
         if (!session.attempted && visible) {
            const bool requiredFiles = std::filesystem::exists(runtime_image())
               && (windowCapture || std::filesystem::exists(directory / L"PrismShadeRuntime.dll"));
            const bool effectsReady = fixture != 0 || NvidiaFilenameExperiment || std::filesystem::exists(directory / L"dxgi.dll")
               || std::filesystem::exists(directory / L"d3d11.dll");
            if (!requiredFiles || !effectsReady) continue;
            {
               std::lock_guard<std::mutex> guard(controlLock);
               if (!controlState.prepare(target)) { session.attempted = true; continue; }
               controlState.observe(target, visible, foreground == pid ? focusSequence : 0);
            }
            const bool prepared = windowCapture ? prepare_window_capture(session) : prepare(session);
            const DWORD error = session.failure;
            {
               std::lock_guard<std::mutex> guard(controlLock);
               if (prepared) controlState.ready(target, windowCapture);
               else controlState.fail(target, error);
            }
            if (prepared) {
               std::printf("STATUS Open %s target=%lu\n", utf8_path(OverlayExecutable).c_str(), pid);
               if (fixture != 0) {
                  const auto name = L"Local\\PrismShadePrepared-" + std::to_wstring(pid);
                  Handle event(OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str()));
                  if (event) SetEvent(event.get());
               }
            }
            else if (windowCapture) { std::fprintf(stderr, "STATUS Failed: window capture reservation target=%lu code=%lu\n", pid, error); finish(session); }
            else { std::fprintf(stderr, "STATUS Failed: runtime loading target=%lu loader-status=%lu; see loader output above\n", pid, error); finish(session); }
         }
         bool automaticStart = false;
         {
            std::lock_guard<std::mutex> guard(controlLock);
            controlState.observe(target, visible, foreground == pid ? focusSequence : 0);
            const auto selected = controlState.discover();
            automaticStart = fixture == 0 && !session.autoLaunchAttempted && selected.target == target
               && selected.stage == ControlStage::Ready && selected.renderer.pid == 0;
            for (const auto &entry : controlState.sessions()) {
               const auto &message = entry.message;
               if (message.target == target && message.renderer.pid != 0 && !matching_process(message.renderer)) {
                  const auto renderer = message.renderer;
                  Handle exited(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, renderer.pid));
                  DWORD exitCode = 0;
                  const bool observedExit = exited && process_identity(exited.get()) == renderer && GetExitCodeProcess(exited.get(), &exitCode);
                  std::printf("OVERLAY exited renderer=%u target=%lu exit-observed=%u exit-code=%lu; capture stays ready\n",
                     renderer.pid, pid, observedExit ? 1U : 0U, exitCode);
                  controlState.detach(target, renderer);
                  std::printf("STATUS Open %s target=%lu\n", utf8_path(OverlayExecutable).c_str(), pid);
                  break;
               }
            }
         }
         if (automaticStart) start_renderer(session);
      }
      {
         std::lock_guard<std::mutex> guard(controlLock);
         const auto stage = controlState.discover().stage;
         if (stage == ControlStage::Ambiguous && selection != stage) std::puts("STATUS Focus the intended Roblox window, then open the overlay.");
         selection = stage;
      }
   }
   } catch (const std::exception &error) { std::fprintf(stderr, "ERROR watcher exception: %s\n", error.what()); }
   catch (...) { std::fputs("ERROR watcher unknown exception\n", stderr); }
   {
      std::lock_guard<std::mutex> guard(controlLock);
      controlState.shutdown();
      for (const auto &entry : controlState.sessions()) close_registered(entry.message.renderer);
   }
   std::puts("STATUS Stopping capture and overlays");
   for (auto &entry : sessions) {
      try { finish(entry.second); }
      catch (const std::exception &error) { std::fprintf(stderr, "ERROR shutdown exception: %s\n", error.what()); }
      catch (...) { std::fputs("ERROR shutdown unknown exception\n", stderr); }
   }
   std::puts("STOP capture cleanup completed");
}

static LRESULT CALLBACK status_proc(HWND window, UINT message, WPARAM key, LPARAM data)
{
   if (message == WM_APP + 1 && LOWORD(data) == WM_RBUTTONUP) {
      HMENU menu = CreatePopupMenu();
      AppendMenuW(menu, MF_STRING, 1, L"Configure ReShade");
      AppendMenuW(menu, MF_STRING, 2, L"Open logs");
      AppendMenuW(menu, MF_STRING, 3, L"Disable automatic startup and quit");
      AppendMenuW(menu, MF_STRING, 4, L"Quit");
      POINT point{};
      GetCursorPos(&point);
      SetForegroundWindow(window);
      TrackPopupMenu(menu, TPM_RIGHTBUTTON, point.x, point.y, 0, window, nullptr);
      DestroyMenu(menu);
      return 0;
   }
   if (message == WM_COMMAND) {
      const auto command = LOWORD(key);
      if (command == 1) ShellExecuteW(nullptr, L"open", (directory / OverlayExecutable).c_str(), L"--setup", directory.c_str(), SW_SHOW);
      if (command == 2) ShellExecuteW(nullptr, L"open", logDirectory.c_str(), nullptr, nullptr, SW_SHOW);
      if (command == 3) startup(false);
      if (command == 3 || command == 4) PostMessageW(window, WM_CLOSE, 0, 0);
      return 0;
   }
   if (message == WM_CLOSE) { SetEvent(stopped.get()); PostQuitMessage(0); return 0; }
   if (message == WM_QUERYENDSESSION) { SetEvent(stopped.get()); return TRUE; }
   if (message == WM_ENDSESSION && key != 0) { SetEvent(stopped.get()); PostQuitMessage(0); return 0; }
   return DefWindowProcW(window, message, key, data);
}

static BOOL WINAPI console_control(DWORD event)
{
   const bool stop = event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT || event == CTRL_CLOSE_EVENT
      || event == CTRL_LOGOFF_EVENT || event == CTRL_SHUTDOWN_EVENT;
   if (!stop || !stopped) return FALSE;
   consoleEvent.store(event);
   SetEvent(stopped.get());
   if (statusWindow) PostMessageW(statusWindow, WM_CLOSE, 0, 0);
   if (event == CTRL_CLOSE_EVENT && finished) WaitForSingleObject(finished.get(), 4500);
   return TRUE;
}

static bool redirect_output(const std::filesystem::path &file)
{
   // The process log is already open for writing in this process and the console
   // mirror reads it live, so the reopen has to share the file. _wfreopen_s opens
   // in secure mode and fails against that existing write handle; _wfreopen shares,
   // which is the only reason the deprecation warning is suppressed here.
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
   const bool stdoutRedirected = _wfreopen(file.c_str(), L"a", stdout) != nullptr;
   const bool stderrRedirected = stdoutRedirected && _wfreopen(file.c_str(), L"a", stderr) != nullptr;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
   if (!stderrRedirected) return false;
   setvbuf(stdout, nullptr, _IONBF, 0);
   setvbuf(stderr, nullptr, _IONBF, 0);
   return true;
}

#include "../platform/MSLogCrypto.h"

#include "../platform/MSLogCrypto.h"

namespace {

std::filesystem::path g_log_folder;

// Runs after the controller's own log object has closed, because locals in
// wWinMain are destroyed before atexit handlers. stdout is moved to NUL first so
// no file handle keeps the plain log open, then every remaining .log is sealed.
void seal_logs_at_exit()
{
   if (!prismshade::logging::available() || g_log_folder.empty()) return;
   std::fflush(stdout);
   std::fflush(stderr);
   FILE *sink = nullptr;
   _wfreopen_s(&sink, L"NUL", L"w", stdout);
   _wfreopen_s(&sink, L"NUL", L"w", stderr);
   prismshade::logging::encrypt_previous(g_log_folder);
}

}

int prismshade_controller_main(HINSTANCE instance)
{
   wchar_t executable[32768]{};
   GetModuleFileNameW(nullptr, executable, 32768);
   directory = std::filesystem::path(executable).parent_path();
   SetCurrentDirectoryW(directory.c_str());
   // The previous session's logs are sealed with this build's key at start-up;
   // PrismShade-LogView.exe beside the installer reads them back. Nothing in a
   // distribution leaves the machine as readable text.
   g_log_folder = prismshade::windows::fallback_logs();
   if (prismshade::logging::available()) {
      prismshade::logging::encrypt_previous(g_log_folder);
      std::atexit(seal_logs_at_exit);
      // Idle for 500 ms and the file locks: the pass runs while the session is
      // live, not only when it ends, so a kill costs at most half a second of text.
      std::thread([] {
         for (;;) {
            Sleep(500);
            prismshade::logging::encrypt_previous(g_log_folder);
         }
      }).detach();
   }
   ProcessLog processLog({}, L"injector");
   prismshade::windows::spoof::attach_log(processLog.file());
   prismshade::windows::spoof::apply("injector", true);
   if (!processLog.file()) {
      MessageBoxW(nullptr, L"Cannot create a log in the kit folder or LOCALAPPDATA\\PrismShade\\Logs.", L"PrismShade log failure", MB_OK | MB_ICONERROR);
      return 1;
   }
   try {
   logDirectory = processLog.directory();
   if (!GetConsoleWindow()) AllocConsole();
   if (!redirect_output(processLog.path())) {
      std::fputs("ERROR cannot redirect controller output into process log\n", processLog.file());
      MessageBoxW(nullptr, L"Injector log redirection failed. See its current process log.", L"PrismShade", MB_OK | MB_ICONERROR);
      return 1;
   }
   ConsoleMirror mirror(processLog.path());
   if (!mirror.active()) {
      std::fputs("ERROR live console mirror could not start\n", processLog.file());
      MessageBoxW(nullptr, L"Live console could not start. See the injector log.", L"PrismShade", MB_OK | MB_ICONERROR);
      return 1;
   }
   std::printf("LOGS %s\nKeep this console open.\n", utf8_path(logDirectory).c_str());
   int count = 0;
   wchar_t **arguments = CommandLineToArgvW(GetCommandLineW(), &count);
   if (!arguments) { std::fprintf(stderr, "ERROR command line parsing failed error=%lu\n", GetLastError()); return 1; }
   const bool uninstall = count == 2 && wcscmp(arguments[1], L"--uninstall") == 0;
   const bool watchMode = count == 2 && wcscmp(arguments[1], L"--watch") == 0;
   // Depth now comes from the external host, so window capture is the default and
   // nothing is loaded into the client.  --hook-capture is still accepted for a
   // client that takes the runtime, and existing shortcuts keep working.
   const bool hookCaptureRequested = count == 2 && wcscmp(arguments[1], L"--hook-capture") == 0;
   hookCapture = hookCaptureRequested;
   // External route (ADR 0038): the overlay captures the client's window and no
   // payload is mapped into Roblox.  --watch always asks for the loader path, so
   // this flag is the way to select window capture by hand.
   const bool windowCaptureRequested = count == 2 && wcscmp(arguments[1], L"--window-capture") == 0;
   if (windowCaptureRequested) hookCapture = false;
   const bool observation = (count == 2 || count == 3) && wcscmp(arguments[1], L"--observe") == 0;
   // Observation is the capture-free baseline, so it never loads anything.
   if (observation) hookCapture = false;
   const bool attach = (count == 3 || count == 4) && wcscmp(arguments[1], L"--attach") == 0;
   const bool preparation = count == 3 && wcscmp(arguments[1], L"--prepare") == 0;
   // Depth bring-up: one-shot manual-map capture path against a live target.
   const bool depthMode = count == 3 && wcscmp(arguments[1], L"--depth") == 0;
   if (depthMode) hookCapture = true;
   const bool control = attach && count == 4 && wcscmp(arguments[3], L"--control") == 0;
   const bool direct = count == 4 && (wcscmp(arguments[1], L"start") == 0 || wcscmp(arguments[1], L"stop") == 0);
   if (direct) {
      const int result = runtime_command(count, arguments);
      LocalFree(arguments);
      return result;
   }
   if (uninstall) {
      const bool removed = startup(false);
      Handle event(OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\PrismShadeControllerStop"));
      if (event) SetEvent(event.get());
      LocalFree(arguments);
      return removed ? 0 : 1;
   }
   if (count != 1 && !watchMode && !hookCaptureRequested && !windowCaptureRequested && !observation && !attach && !preparation && !depthMode) { std::fputs("ERROR invalid launch arguments\n", stderr); LocalFree(arguments); return 2; }
   DWORD pid = 0;
   if (attach || preparation || depthMode || (observation && count == 3)) {
      wchar_t *end = nullptr;
      const auto number = wcstoull(arguments[2], &end, 10);
      if (*end != L'\0' || number == 0 || number > MAXDWORD || (count == 4 && !control)) { LocalFree(arguments); return 2; }
      pid = static_cast<DWORD>(number);
   }
   const bool install = count == 1;
   LocalFree(arguments);
   if (!observation) defaults();
   const bool runtimeWanted = hookCapture || attach || preparation;
   // The merged image is this process, so it cannot be missing; only the in-process
   // runtime and ReShade's files are checked against the folder.
   const bool incompleteKit = runtimeWanted
      && !std::filesystem::exists(directory / L"PrismShadeRuntime.dll");
   if (!observation && incompleteKit) {
      std::fputs(MS_STR(0x0302, "ERROR kit is incomplete: missing PrismShadeRuntime.dll\n"), stderr);
      MessageBoxW(nullptr, L"Extract the entire kit into one folder. Required files are missing. See the injector log.", L"PrismShade", MB_OK | MB_ICONERROR);
      return 1;
   }
   const bool requiresReShade = !observation && !attach && !preparation && !NvidiaFilenameExperiment;
   if (requiresReShade && !std::filesystem::exists(directory / L"dxgi.dll") && !std::filesystem::exists(directory / L"d3d11.dll")) {
      // Status only. A modal box here ran before the controller loop started, so
      // a double-click launch sat on a dialog waiting for a keypress and looked
      // like the injector had failed to load. The console and the process log
      // both carry the same notice, and capture keeps waiting for ReShade.
      std::fputs("STATUS Failed: ReShade DLL missing. Install ReShade using DirectX 10/11/12; capture waits until it is present.\n", stderr);
   }
   if (attach) {
      Session session;
      if (!identify(session, pid) || !begin(session, control)) { finish(session); return 1; }
      const DWORD timeout = control ? 25000 : INFINITE;
      const DWORD waited = WaitForSingleObject(session.overlay.get(), timeout);
      DWORD result = 1;
      if (waited == WAIT_OBJECT_0) GetExitCodeProcess(session.overlay.get(), &result);
      finish(session);
      return static_cast<int>(result);
   }
   if (depthMode) {
      Session session;
      if (!identify(session, pid)) {
         std::fprintf(stderr, "ERROR depth target identify failed pid=%lu\n", pid);
         return 1;
      }
      session.attempted = true;
      DWORD failure = 0;
      const bool ok = run_manual_entry(session.pid, session.creation, true, &failure, true);
      std::uintptr_t stageAddress = 0;
      if (manual_map_progress_address(session.pid, &stageAddress)) {
         Handle reader(OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION
            | SYNCHRONIZE, FALSE, session.pid));
         DWORD lastStage = 0;
         for (int sample = 0; sample < 80; ++sample) {
            if (reader && WaitForSingleObject(reader.get(), 0) == WAIT_OBJECT_0) {
               DWORD code = 0;
               GetExitCodeProcess(reader.get(), &code);
               std::printf("DEPTH target-exited code=%lu (0x%08lx) after-stage=%lu\n",
                  code, code, lastStage);
               break;
            }
            DWORD value = 0;
            SIZE_T got = 0;
            if (reader && ReadProcessMemory(reader.get(),
                   reinterpret_cast<LPCVOID>(stageAddress), &value, sizeof(value), &got)
                && got == sizeof(value) && value != lastStage) {
               lastStage = value;
               std::printf("DEPTH stage=%lu\n", value);
            }
            Sleep(500);
         }
      }

      // Bridge readback: the injector committed the page, the client's own
      // render thread filled it, and this process only reads.  A frame count of
      // zero with a live target means the detour published nothing.
      std::uintptr_t bridgeAddress = 0;
      DWORD bridgeSize = 0;
      unsigned bridgeFrames = 0;
      unsigned long long detourHits = 0;
      if (manual_map_bridge_address(session.pid, &bridgeAddress, &bridgeSize)) {
         Handle reader(OpenProcess(PROCESS_VM_READ, FALSE, session.pid));
         ReadProcessMemory(reader.get(), reinterpret_cast<LPCVOID>(bridgeAddress
                + prismshade::windows::BridgeMarkerOffset),
            &detourHits, sizeof(detourHits), nullptr);
         std::uint64_t bridgeKey = 0;
         ReadProcessMemory(reader.get(), reinterpret_cast<LPCVOID>(bridgeAddress
               + prismshade::windows::BridgeKeyOffset), &bridgeKey, sizeof(bridgeKey), nullptr);
         std::uint64_t lastSequence = 0;
         for (int sample = 0; sample < 60 && reader; ++sample) {
            prismshade::windows::BridgeFrame frame{};
            SIZE_T got = 0;
            if (!ReadProcessMemory(reader.get(), reinterpret_cast<LPCVOID>(bridgeAddress),
                   &frame, sizeof(frame), &got) || got != sizeof(frame)) break;
            frame.headerBytes = bridge_field32(frame.headerBytes, bridgeKey, BridgeLaneHeaderBytes);
            frame.payloadBytes = bridge_field32(frame.payloadBytes, bridgeKey, BridgeLanePayloadBytes);
            frame.frame = bridge_field(frame.frame, bridgeKey, BridgeLaneFrame);
            frame.capturedMilliseconds = bridge_field(frame.capturedMilliseconds, bridgeKey,
               BridgeLaneMilliseconds);
            frame.drawVertices = bridge_field(frame.drawVertices, bridgeKey, BridgeLaneVertices);
            frame.process = bridge_field32(frame.process, bridgeKey, BridgeLaneProcess);
            frame.reason = bridge_field32(frame.reason, bridgeKey, BridgeLaneReason);
            frame.width = bridge_field32(frame.width, bridgeKey, BridgeLaneWidth);
            frame.height = bridge_field32(frame.height, bridgeKey, BridgeLaneHeight);
            frame.samples = bridge_field32(frame.samples, bridgeKey, BridgeLaneSamples);
            if (frame.sequence != lastSequence && (frame.sequence & 1) == 0) {
               lastSequence = frame.sequence;
               ++bridgeFrames;
               std::printf("DEPTH bridge frame=%llu reason=%lu size=%lux%lu samples=%lu payload=%lu\n",
                  static_cast<unsigned long long>(frame.frame),
                  static_cast<unsigned long>(frame.reason), frame.width, frame.height,
                  frame.samples, static_cast<unsigned long>(frame.payloadBytes));
            }
            Sleep(250);
         }
      } else {
         std::printf("DEPTH bridge=none\n");
      }
      std::printf("DEPTH result=%s failure=%lu pid=%lu bridge-frames=%u detour-hits=%llu\n",
         ok ? "ok" : "failed", failure, session.pid, bridgeFrames, detourHits);
      return ok ? 0 : 1;
   }
   Handle singleton(CreateMutexW(nullptr, FALSE, L"Local\\PrismShadeWindowsController"));
   if (!singleton) { std::fprintf(stderr, "ERROR singleton creation error=%lu\n", GetLastError()); return 1; }
   if (GetLastError() == ERROR_ALREADY_EXISTS) {
      const HWND existing = FindWindowW(ControllerWindowClass, nullptr);
      const HWND console = existing ? static_cast<HWND>(GetPropW(existing, L"PrismShadeConsole")) : nullptr;
      if (console) { ShowWindow(console, SW_RESTORE); SetForegroundWindow(console); }
      if (observation) {
         std::fputs("ERROR observation did not start: quit the existing injector first. Its capture mode is unchanged.\n", stderr);
         MessageBoxW(nullptr, L"Observation did not start. Quit the existing injector from its tray menu first, then run observe-roblox.cmd again.", L"PrismShade", MB_OK | MB_ICONERROR);
         return 1;
      }
      std::puts("Controller already running; use its console and matching kit.");
      return 0;
   }
   // PrismShade no longer registers itself at login: the launcher starts the
   // watcher when it is opened and closes it when it closes.  An entry written
   // by an older build is deleted here so the watcher cannot come back on boot.
   startup(false);
   stopped.reset(CreateEventW(nullptr, TRUE, FALSE, L"Local\\PrismShadeControllerStop"));
   if (!stopped) return 1;
   ResetEvent(stopped.get());
   finished.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
   controlStopped.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
   Handle pipe = create_control_pipe();
   if (!finished || !controlStopped || !pipe) {
      std::fprintf(stderr, "ERROR control initialization error=%lu\n", GetLastError());
      MessageBoxW(nullptr, L"Control channel could not start. See the injector log.", L"PrismShade", MB_OK | MB_ICONERROR);
      return 1;
   }
   WNDCLASSW windowClass{};
   windowClass.lpfnWndProc = status_proc;
   windowClass.hInstance = instance;
   windowClass.lpszClassName = ControllerWindowClass;
   RegisterClassW(&windowClass);
   statusWindow = CreateWindowW(windowClass.lpszClassName, L"PrismShade", WS_OVERLAPPED,
      0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
   if (!statusWindow) return 1;
   SetPropW(statusWindow, L"PrismShadeConsole", GetConsoleWindow());
   if (!SetConsoleCtrlHandler(console_control, TRUE)) {
      std::fprintf(stderr, "ERROR console control registration error=%lu\n", GetLastError());
      DestroyWindow(statusWindow);
      return 1;
   }
   DWORD consolePid = 0;
   const HWND consoleWindow = GetConsoleWindow();
   if (consoleWindow) GetWindowThreadProcessId(consoleWindow, &consolePid);
   std::printf("WINDOW status=%p class=%ls console=%p console-owner=%lu\n",
      static_cast<void *>(statusWindow), ControllerWindowClass, static_cast<void *>(consoleWindow), consolePid);
   tray.cbSize = sizeof(tray);
   tray.hWnd = statusWindow;
   tray.uID = 1;
   tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
   tray.uCallbackMessage = WM_APP + 1;
   tray.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
   wcsncpy_s(tray.szTip, L"PrismShade: watching for Roblox", _TRUNCATE);
   Shell_NotifyIconW(NIM_ADD, &tray);
   if (install) notice(L"Keep the injector console open. Start Roblox, then open the overlay executable.");
   std::thread server;
   std::thread worker;
   try {
   server = std::thread([&pipe] {
      try { serve_control(pipe.get()); }
      catch (const std::exception &error) { std::fprintf(stderr, "ERROR control worker exception: %s\n", error.what()); SetEvent(stopped.get()); }
      catch (...) { std::fputs("ERROR control worker unknown exception\n", stderr); SetEvent(stopped.get()); }
   });
   worker = std::thread([pid, preparation, observation] {
      watch(preparation || observation ? pid : 0, observation);
      PostMessageW(statusWindow, WM_CLOSE, 0, 0);
   });
   } catch (const std::exception &error) {
      std::fprintf(stderr, "ERROR worker startup exception: %s\n", error.what());
      SetEvent(stopped.get()); SetEvent(controlStopped.get());
      if (server.joinable()) server.join();
      SetEvent(finished.get());
      return 1;
   }
   MSG message{};
   while (GetMessageW(&message, nullptr, 0, 0) > 0) { TranslateMessage(&message); DispatchMessageW(&message); }
   const DWORD stopEvent = consoleEvent.load();
   if (stopEvent == MAXDWORD) std::puts("STOP message loop ended; no console-control event observed");
   else std::printf("STOP message loop ended console-control-event=%lu\n", stopEvent);
   SetEvent(stopped.get());
   worker.join();
   SetEvent(controlStopped.get());
   server.join();
   Shell_NotifyIconW(NIM_DELETE, &tray);
   DestroyWindow(statusWindow);
   const DWORD finalConsoleEvent = consoleEvent.load();
   if (finalConsoleEvent != MAXDWORD) std::printf("STOP cleanup console-control-event=%lu\n", finalConsoleEvent);
   std::puts("STOP controller cleanup completed; returning exit-code=0");
   SetEvent(finished.get());
   SetConsoleCtrlHandler(console_control, FALSE);
   return 0;
   } catch (const std::exception &error) { std::fprintf(processLog.file(), "ERROR controller exception: %s\n", error.what()); }
   catch (...) { std::fputs("ERROR controller unknown exception\n", processLog.file()); }
   MessageBoxW(nullptr, L"Injector startup failed. Send the devs the current injector log.", L"PrismShade", MB_OK | MB_ICONERROR);
   return 1;
}

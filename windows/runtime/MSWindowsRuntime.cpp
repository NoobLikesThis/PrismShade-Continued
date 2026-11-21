#include "../bridge/MSDepthCapture.h"
#include "../bridge/MSDepthPublisher.h"
#include "../platform/MSWin32.h"
#include "../loaders/MSManualMap.h"

#include <atomic>

static HMODULE runtimeModule = nullptr;

// Raw Win32 step log — no CRT required, safe before any initialization.
// Diagnostic builds only: in a hardened build the process must not touch the
// disk from inside the target, and the step strings are a static signature.
// Crash reporting is always compiled in: it writes only from an exception
// filter, so a healthy target never touches the disk, and the faulting module
// plus RIP is the only way to tell our detour from a client integrity kill.
#ifdef PRISMSHADE_RUNTIME_DIAG
static void diag(const char *msg)
{
   HANDLE f = CreateFileA("C:\\Users\\Public\\ps_rt.log",
      GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_ALWAYS, 0, nullptr);
   if (f == INVALID_HANDLE_VALUE) return;
   SetFilePointer(f, 0, nullptr, FILE_END);
   DWORD n = 0;
   WriteFile(f, msg, static_cast<DWORD>(lstrlenA(msg)), &n, nullptr);
   CloseHandle(f);
}
static void diag_hex(const char *tag, unsigned long long value)
{
   char line[160]{};
   unsigned used = 0;
   for (const char *p = tag; *p && used + 3 < sizeof(line); ++p) line[used++] = *p;
   line[used++] = '=';
   line[used++] = '0';
   line[used++] = 'x';
   static const char hex[] = "0123456789abcdef";
   bool started = false;
   for (int shift = 60; shift >= 0; shift -= 4) {
      const unsigned digit = static_cast<unsigned>((value >> shift) & 0xF);
      if (!started && digit == 0 && shift != 0) continue;
      started = true;
      if (used + 2 >= sizeof(line)) break;
      line[used++] = hex[digit];
   }
   line[used++] = '\n';
   line[used] = '\0';
   diag(line);
}

// "crash-module=<file>" — the owning module of the faulting address, so a
// symbol-less crash report still names the binary it died in.
static void diag_module(const char *tag, unsigned long long address)
{
   HMODULE owner = nullptr;
   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
      | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
      reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(address)), &owner)) return;
   wchar_t path[MAX_PATH]{};
   if (!GetModuleFileNameW(owner, path, MAX_PATH)) return;
   const wchar_t *file = path;
   for (const wchar_t *p = path; *p; ++p) if (*p == L'\\') file = p + 1;
   char line[MAX_PATH + 32]{};
   unsigned used = 0;
   for (const char *p = tag; *p && used < sizeof(line) - 1; ++p) line[used++] = *p;
   line[used++] = '=';
   for (const wchar_t *p = file; *p && used < sizeof(line) - 2; ++p)
      line[used++] = (*p < 128) ? static_cast<char>(*p) : '?';
   line[used++] = '\n';
   diag(line);
}

static LONG WINAPI crash_filter(EXCEPTION_POINTERS *info)
{
   if (info && info->ExceptionRecord) {
      const auto *record = info->ExceptionRecord;
      diag_module("crash-module", reinterpret_cast<unsigned long long>(record->ExceptionAddress));
      diag_hex("crash code", static_cast<unsigned long long>(record->ExceptionCode));
      diag_hex("crash address", reinterpret_cast<unsigned long long>(record->ExceptionAddress));
      if (record->NumberParameters >= 2) {
         diag_hex("crash info0", static_cast<unsigned long long>(record->ExceptionInformation[0]));
         diag_hex("crash info1", static_cast<unsigned long long>(record->ExceptionInformation[1]));
      }
      if (info->ContextRecord) {
         diag_hex("crash rip", static_cast<unsigned long long>(info->ContextRecord->Rip));
         diag_hex("crash rsp", static_cast<unsigned long long>(info->ContextRecord->Rsp));
         diag_hex("crash rcx", static_cast<unsigned long long>(info->ContextRecord->Rcx));
         diag_hex("crash rax", static_cast<unsigned long long>(info->ContextRecord->Rax));
      }
   }
   return EXCEPTION_CONTINUE_SEARCH;
}
static LONG CALLBACK crash_vectored(EXCEPTION_POINTERS *info)
{
   crash_filter(info);
   return EXCEPTION_CONTINUE_SEARCH;
}

// Every entry point needs the recorders, not just the manual-map one: a fault
// in the hooked Present/Draw path is raised on a thread that reached capture
// through DxCacheOpen, and without a filter the run leaves no trace of
// where it died.
static std::atomic<bool> crashFiltersInstalled{false};
static void install_crash_filters()
{
   if (crashFiltersInstalled.exchange(true)) return;
   SetUnhandledExceptionFilter(crash_filter);
   AddVectoredExceptionHandler(1, crash_vectored);
}
#define PS_DIAG(message) diag(message)
#define PS_INSTALL_CRASH_FILTERS() install_crash_filters()
#else
#define PS_DIAG(message) ((void)0)
#define PS_INSTALL_CRASH_FILTERS() ((void)0)
#endif

extern "C" __declspec(dllexport) DWORD WINAPI DxCacheOpen(void *)
{
   PS_INSTALL_CRASH_FILTERS();
   HMODULE pinned = nullptr;
   GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
      reinterpret_cast<LPCWSTR>(runtimeModule), &pinned);
   try {
      return prismshade::windows::capture_start();
   } catch (...) {
      return ERROR_UNHANDLED_EXCEPTION;
   }
}

extern "C" __declspec(dllexport) DWORD WINAPI DxCacheClose(void *)
{
   try {
      return prismshade::windows::capture_stop();
   } catch (...) {
      return ERROR_UNHANDLED_EXCEPTION;
   }
}

static bool signal_host(const prismshade::windows::ManualMapArg *a)
{
   // The completion event is an accelerator only: the injector always requires
   // the stub's own `done` word, so a failure to set it costs a poll tick and
   // never the entry.
   if (!a) { PS_DIAG("step=signal-null\n"); return false; }
   // The injector duplicated its event straight into this process when the
   // handle field is present, so no name lookup or cross-process access check
   // is involved.
   if (a->eventHandle) {
      PS_DIAG("step=signal-direct\n");
      const HANDLE ev = reinterpret_cast<HANDLE>(a->eventHandle);
      const DWORD evResult = SetEvent(ev);
      CloseHandle(ev);
      if (evResult != 0) { PS_DIAG("step=signal-set-ok\n"); return true; }
      PS_DIAG("step=signal-set-failed\n");
   }
   if (!a->eventName[0]) { PS_DIAG("step=signal-empty\n"); return false; }
   PS_DIAG("step=signal-open\n");
   const HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, a->eventName);
   if (!ev) { PS_DIAG("step=signal-open-failed\n"); return false; }
   const DWORD evResult = SetEvent(ev);
   CloseHandle(ev);
   if (evResult != 0) { PS_DIAG("step=signal-set-ok\n"); return true; }
   PS_DIAG("step=signal-set-failed\n");
   return false;
}

extern "C" __declspec(dllexport) DWORD WINAPI DxCacheBegin(void *arg)
{
   auto *a = static_cast<prismshade::windows::ManualMapArg *>(arg);
   if (a) a->stage = 1;
   PS_DIAG("step=entry\n");
   if (a) a->stage = 2;
   PS_INSTALL_CRASH_FILTERS();
   if (a) a->stage = 3;
   // This entry runs on a borrowed target thread.  Mark it so capture_start()
   // never builds a probe device here.
   prismshade::windows::capture_mark_injected_entry();
   if (a) a->stage = 4;
   PS_DIAG("step=got-arg\n");

   // The injector resolves the Present/Draw addresses in its own process.  Pass
   // them through so this process never creates a probe window, a D3D device or
   // a hook-probe window class inside the target.
   if (a && a->hookTargets[0]) {
      prismshade::windows::capture_provide_hook_targets(a->hookTargets);
      if (a) a->stage = 5;
      PS_DIAG("step=hook-targets-provided\n");
   }
   // Delivered separately: the translated d3d11/dxgi slots are rejected when
   // the client maps a different build, while this export address is read from
   // the target module itself and is always valid.
   if (a && a->factoryTarget) {
      prismshade::windows::capture_provide_factory_target(a->factoryTarget);
   }

   DWORD result = 0;
   prismshade::windows::capture_set_bringup(a != nullptr && a->bringUp != 0);
   if (a) a->stage = 6;
   PS_DIAG("step=before-try\n");
   try {
      PS_DIAG("step=before-capture\n");
      if (a) a->stage = 7;
      if (a) a->stage = 100;
      prismshade::windows::capture_set_progress(a ? &a->stage : nullptr);
      if (a) a->stage = 101;
      prismshade::windows::capture_set_nt_stub(a ? a->ntStub : 0);
      // Bridge before capture_start: the Present detour can fire the moment the
      // first hook is enabled, and it reads this without a lock.
      // 0 is meaningful here: it installs no hooks at all, which separates a
      // patch the client refuses from a detour that faults on its own.
      prismshade::windows::capture_set_hook_limit(a ? static_cast<int>(a->hookLimit) : 5);
      prismshade::windows::capture_set_stop_stage(a ? static_cast<int>(a->stopStage) : 0);
      prismshade::windows::capture_set_body_stage(a && a->bodyStage ? static_cast<int>(a->bodyStage) : 4);
      prismshade::windows::publisher_set_bridge(a ? a->bridgeBase : 0,
         a ? a->bridgeSize : 0);
      prismshade::windows::capture_provide_trampoline(a ? a->trampolineBase : 0,
         a ? a->trampolineSize : 0);
      prismshade::windows::capture_provide_swapchain(a ? a->swapchainObject : 0);
      if (a && a->swapchainObjectCount != 0)
         prismshade::windows::capture_provide_swapchains(a->swapchainObjects, a->swapchainObjectCount);
      if (a && a->factoryCount != 0)
         prismshade::windows::capture_provide_factories(a->factoryObjects, a->factoryCount);
      result = prismshade::windows::capture_start();
      PS_DIAG("step=after-capture\n");
   } catch (...) {
      PS_DIAG("step=caught-exception\n");
      result = ERROR_UNHANDLED_EXCEPTION;
      if (a) a->stage = 103;
   }

   PS_DIAG("step=before-signal\n");
   const bool signaled = signal_host(a);
   (void)signaled;
   PS_DIAG(signaled ? "signal-return\n" : "signal-refused\n");
   // The last store wins: publish the refusal code here so the injector can
   // name the failing branch even though the entry returned immediately.
   if (a) a->stage = result ? 3000 + (result & 0xFFF) : (a->stage >= 1000 ? a->stage : 11);
   PS_DIAG("step=done\n");
   return result;
}

extern "C" __declspec(dllexport) DWORD WINAPI DxCacheEnd(void *arg)
{
   auto *a = static_cast<prismshade::windows::ManualMapArg *>(arg);
   DWORD result = 0;
   try {
      result = prismshade::windows::capture_stop();
   } catch (...) {
      result = ERROR_UNHANDLED_EXCEPTION;
   }

   signal_host(a);
   PS_DIAG("signal-return-end\n");
   return result;
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID)
{
   if (reason == DLL_PROCESS_ATTACH) runtimeModule = module;
   return TRUE;
}

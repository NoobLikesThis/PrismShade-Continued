// A disposable stand-in for the client: a real D3D11 swapchain on a real
// window with a scene-sized depth buffer bound, presenting until told to stop.
//
// It exists so the manual map can be exercised against a process that owns a
// live swapchain without touching the game and without an elevated shell: the
// mapper spawns this itself, so it already holds the rights the map needs.
//
// usage: prismshade_depth_target.exe [seconds]   (default 120)
// prints one line when the swapchain exists, one per ten seconds, and a full
// first-chance report plus a minidump if it takes an access violation.

#include <d3d11.h>
#include <dbghelp.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#pragma comment(lib, "dbghelp.lib")

static const wchar_t *kWindowClass = L"PrismShadeDepthTarget";
static constexpr unsigned kWidth = 640;
static constexpr unsigned kHeight = 360;

static volatile LONG g_reported = 0;

static void write_dump(EXCEPTION_POINTERS *info)
{
   wchar_t directory[MAX_PATH]{};
   const DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", directory, MAX_PATH);
   if (got == 0 || got >= MAX_PATH) return;
   std::wstring path = std::wstring(directory) + L"\\PrismShadeDumps";
   CreateDirectoryW(path.c_str(), nullptr);
   path += L"\\target-" + std::to_wstring(GetCurrentProcessId()) + L"-"
      + std::to_wstring(GetTickCount64()) + L".dmp";
   HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
      FILE_ATTRIBUTE_NORMAL, nullptr);
   if (file == INVALID_HANDLE_VALUE) {
      std::printf("TARGET dump-unwritable error=%lu\n",
         static_cast<unsigned long>(GetLastError()));
      return;
   }
   MINIDUMP_EXCEPTION_INFORMATION details{};
   details.ThreadId = GetCurrentThreadId();
   details.ExceptionPointers = info;
   details.ClientPointers = FALSE;
   const BOOL written = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file,
      static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules
         | MiniDumpWithIndirectlyReferencedMemory), &details, nullptr, nullptr);
   CloseHandle(file);
   std::printf("TARGET dump written=%d path=%ls\n", written ? 1 : 0, path.c_str());
}

// First-chance, not last: the earlier unhandled filter never ran at all, which
// says the fault either never reached it or something consumed it first.  A
// vectored handler runs before every other consumer, so nothing can hide it.
static LONG CALLBACK violation_watch(EXCEPTION_POINTERS *info)
{
   const EXCEPTION_RECORD *record = info != nullptr ? info->ExceptionRecord : nullptr;
   if (record == nullptr || record->ExceptionCode != 0xC0000005) return EXCEPTION_CONTINUE_SEARCH;
   if (InterlockedExchange(&g_reported, 1) != 0) return EXCEPTION_CONTINUE_SEARCH;

   std::printf("TARGET av thread=%lu address=%p\n",
      static_cast<unsigned long>(GetCurrentThreadId()), record->ExceptionAddress);
   if (record->NumberParameters >= 2) {
      std::printf("TARGET av access=%llu fault=%p\n",
         static_cast<unsigned long long>(record->ExceptionInformation[0]),
         reinterpret_cast<void *>(record->ExceptionInformation[1]));
   }
   if (info->ContextRecord != nullptr) {
      const CONTEXT *context = info->ContextRecord;
      std::printf("TARGET av rip=%p rsp=%p rbp=%p rbx=%p\n",
         reinterpret_cast<void *>(context->Rip), reinterpret_cast<void *>(context->Rsp),
         reinterpret_cast<void *>(context->Rbp), reinterpret_cast<void *>(context->Rbx));
      // The stack scan is the caller chain the debugger cannot walk: values in
      // code ranges name the frames that were live when the pointer went bad.
      // Kept first-chance, in-process, where the memory is still readable.
      const std::uint64_t *stack =
         reinterpret_cast<const std::uint64_t *>(context->Rsp);
      __try {
         for (int word = 0; word < 32; ++word) {
            std::printf("TARGET av q[%d]=%016llx\n", word,
               static_cast<unsigned long long>(stack[word]));
         }
         // The control page through rbx: the blob's started/result/done/stage
         // words and the tail breadcrumb, read at the moment of the fault.  A
         // second blob run in flight shows up as done=0 stage=3/4; a finished
         // one is done=1 stage=5 tail=0x77777777.
         const volatile DWORD *words =
            reinterpret_cast<const volatile DWORD *>(context->Rbx);
         DWORD snap[6] = {};
         for (int word = 0; word < 6; ++word) snap[word] = words[word];
         std::printf("TARGET av rbxpage started=%lu result=%lu done=%lu "
            "stage=%lu w4=%lu w5=%lu\n", snap[0], snap[1], snap[2], snap[3],
            snap[4], snap[5]);
         NT_TIB *tib = reinterpret_cast<NT_TIB *>(__readgsqword(0x30));
         std::printf("TARGET av stack-base=%p limit=%p tid=%lu\n",
            tib != nullptr ? tib->StackBase : nullptr,
            tib != nullptr ? tib->StackLimit : nullptr,
            static_cast<unsigned long>(GetCurrentThreadId()));
         // Where the qword that was executed lives on this thread's stack, and
         // what thread this is: the start address names the loop that handed
         // out the corrupted pointer.
         const std::uint64_t base =
            reinterpret_cast<std::uint64_t>(tib != nullptr ? tib->StackBase : nullptr);
         const std::uint64_t limit =
            reinterpret_cast<std::uint64_t>(tib != nullptr ? tib->StackLimit : nullptr);
         for (std::uint64_t at = limit; at + 8 <= base; at += 8) {
            const std::uint64_t value = *reinterpret_cast<const std::uint64_t *>(at);
            if (value == reinterpret_cast<std::uint64_t>(record->ExceptionAddress)) {
               std::printf("TARGET av bad-qword at rsp+%llu\n",
                  static_cast<unsigned long long>(context->Rsp - at));
            }
         }
         using StartFn = std::int32_t (NTAPI *)(HANDLE, std::uint32_t, void *, std::size_t, void *);
         HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
         const auto start = reinterpret_cast<StartFn>(
            ntdll != nullptr ? GetProcAddress(ntdll, "NtQueryInformationThread") : nullptr);
         std::size_t startAddress = 0;
         if (start != nullptr
             && start(GetCurrentThread(), 9 /* ThreadQuerySetWin32StartAddress */,
                &startAddress, sizeof(startAddress), nullptr) >= 0) {
            std::printf("TARGET av thread-start=%p\n",
               reinterpret_cast<const void *>(startAddress));
         }
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         std::printf("TARGET av stack-unreadable\n");
      }
   }
   write_dump(info);
   return EXCEPTION_CONTINUE_SEARCH;
}

static LONG WINAPI crash_filter(EXCEPTION_POINTERS *info)
{
   const EXCEPTION_RECORD *record = info != nullptr ? info->ExceptionRecord : nullptr;
   std::printf("TARGET unhandled code=0x%08lx address=%p\n",
      record != nullptr ? static_cast<unsigned long>(record->ExceptionCode) : 0UL,
      record != nullptr ? record->ExceptionAddress : nullptr);
   if (InterlockedExchange(&g_reported, 1) == 0) write_dump(info);
   return EXCEPTION_EXECUTE_HANDLER;
}

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
   if (message == WM_CLOSE) {
      DestroyWindow(window);
      return 0;
   }
   if (message == WM_DESTROY) {
      PostQuitMessage(0);
      return 0;
   }
   return DefWindowProcW(window, message, wparam, lparam);
}

int main(int argc, char **argv)
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   AddVectoredExceptionHandler(1, violation_watch);
   SetUnhandledExceptionFilter(crash_filter);
   unsigned seconds = 120;
   if (argc > 1) {
      const int parsed = std::atoi(argv[1]);
      if (parsed > 0) seconds = static_cast<unsigned>(parsed);
   }

   WNDCLASSW windowClass{};
   windowClass.lpfnWndProc = window_proc;
   windowClass.hInstance = GetModuleHandleW(nullptr);
   windowClass.lpszClassName = kWindowClass;
   if (RegisterClassW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
      std::printf("TARGET window-class-failed error=%lu\n",
         static_cast<unsigned long>(GetLastError()));
      return 2;
   }
   const HWND window = CreateWindowExW(0, kWindowClass, L"PrismShade depth target",
      WS_OVERLAPPEDWINDOW, 0, 0, static_cast<int>(kWidth), static_cast<int>(kHeight),
      nullptr, nullptr, windowClass.hInstance, nullptr);
   if (window == nullptr) {
      std::printf("TARGET window-failed error=%lu\n",
         static_cast<unsigned long>(GetLastError()));
      return 2;
   }
   // Never shown: a windowed swapchain presents fine while hidden, and a hidden
   // window cannot steal focus from whatever the user has in front.
   ShowWindow(window, SW_HIDE);

   DXGI_SWAP_CHAIN_DESC description{};
   description.BufferCount = 2;
   description.BufferDesc.Width = kWidth;
   description.BufferDesc.Height = kHeight;
   description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
   description.OutputWindow = window;
   description.SampleDesc.Count = 1;
   description.Windowed = TRUE;
   description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

   ID3D11Device *device = nullptr;
   ID3D11DeviceContext *context = nullptr;
   IDXGISwapChain *swapchain = nullptr;
   const HRESULT created = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE,
      nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &description, &swapchain, &device, nullptr,
      &context);
   if (FAILED(created)) {
      std::printf("TARGET device-failed hr=0x%08lx (no GPU in this session?)\n",
         static_cast<unsigned long>(created));
      return 3;
   }

   D3D11_TEXTURE2D_DESC depthDescription{};
   depthDescription.Width = kWidth;
   depthDescription.Height = kHeight;
   depthDescription.MipLevels = 1;
   depthDescription.ArraySize = 1;
   depthDescription.Format = DXGI_FORMAT_D32_FLOAT;
   depthDescription.SampleDesc.Count = 1;
   depthDescription.Usage = D3D11_USAGE_DEFAULT;
   depthDescription.BindFlags = D3D11_BIND_DEPTH_STENCIL;
   ID3D11Texture2D *depthTexture = nullptr;
   ID3D11DepthStencilView *depthView = nullptr;
   if (FAILED(device->CreateTexture2D(&depthDescription, nullptr, &depthTexture))
      || FAILED(device->CreateDepthStencilView(depthTexture, nullptr, &depthView))) {
      std::printf("TARGET depth-failed\n");
      return 3;
   }
   // Bound for every frame, exactly as the client binds its scene depth: the
   // producer only ever sees what the context is holding when Present is called.
   context->OMSetRenderTargets(0, nullptr, depthView);

   // Bench handoff: the mapper cannot always locate a live swapchain by scanning
   // another process, so this target names its own pointer on a section.  The
   // producer never reads it - it is only how the bench says which object to
   // hook, the same slot an operator fills for the client from an offset dump.
   wchar_t sectionName[64]{};
   swprintf_s(sectionName, L"Local\\PrismShadeBenchSwapchain-%lu",
      static_cast<unsigned long>(GetCurrentProcessId()));
   HANDLE handoff = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
      0x1000, sectionName);
   if (handoff != nullptr) {
      void *view = MapViewOfFile(handoff, FILE_MAP_WRITE, 0, 0, 0x1000);
      if (view != nullptr) {
         const std::uint64_t pointer = reinterpret_cast<std::uint64_t>(swapchain);
         // Second qword: the depth view itself.  The read-only sampler anchors
         // its vtable on the bench target's real DSV, and the same d3d11.dll
         // runs in the live client, so the RVA transfers.
         const std::uint64_t viewPointer =
            reinterpret_cast<std::uint64_t>(depthView);
         std::memcpy(view, &pointer, sizeof(pointer));
         std::memcpy(static_cast<std::uint8_t *>(view) + 8, &viewPointer,
            sizeof(viewPointer));
         std::printf("TARGET swapchain-section=%ls object=0x%llx depthview=0x%llx\n",
            sectionName, static_cast<unsigned long long>(pointer),
            static_cast<unsigned long long>(viewPointer));
      }
   }

   // A real frame binds color and depth together; a draw with no render target
   // took the device down on the first Present (0x887a0005).
   ID3D11RenderTargetView *colorView = nullptr;
   {
      ID3D11Texture2D *backBuffer = nullptr;
      if (SUCCEEDED(swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D),
             reinterpret_cast<void **>(&backBuffer))) && backBuffer != nullptr) {
         device->CreateRenderTargetView(backBuffer, nullptr, &colorView);
         backBuffer->Release();
      }
      std::printf("TARGET color-view=%s\n", colorView != nullptr ? "ok" : "failed");
   }

   D3D11_VIEWPORT viewport{};
   viewport.Width = static_cast<float>(kWidth);
   viewport.Height = static_cast<float>(kHeight);
   viewport.MaxDepth = 1.0f;
   context->RSSetViewports(1, &viewport);

   // The producer samples on a shader bind, not on Present: its trigger is the
   // client's sky pass, and a target that only presents never fires it.  One
   // pixel shader and one draw per frame is the smallest honest stand-in.
   ID3D11VertexShader *vertexShader = nullptr;
   ID3D11PixelShader *shader = nullptr;
   {
      // One line each, no input layout: SV_VertexID covers the vertex stage and
      // SV_Position covers the pixel stage, so the draw needs nothing else.
      const char *vertexSource =
         "float4 vmain(uint id:SV_VertexID):SV_Position{float2 p[3]={float2(-1,-1),"
         "float2(3,-1),float2(-1,3)};return float4(p[id],0.5,1.0);}";
      const char *source =
         "float4 main(float4 position:SV_Position):SV_Target{return float4(position.z,0,0,1);}";
      ID3DBlob *code = nullptr;
      ID3DBlob *errors = nullptr;
      HRESULT compiled = D3DCompile(vertexSource, std::strlen(vertexSource), "depth_target",
         nullptr, nullptr, "vmain", "vs_5_0", 0, 0, &code, &errors);
      if (SUCCEEDED(compiled) && code != nullptr) {
         device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr,
            &vertexShader);
      } else {
         std::printf("TARGET vs-failed hr=0x%08lx %s\n",
            static_cast<unsigned long>(compiled),
            errors != nullptr ? static_cast<const char *>(errors->GetBufferPointer()) : "");
      }
      if (errors != nullptr) { errors->Release(); errors = nullptr; }
      if (code != nullptr) { code->Release(); code = nullptr; }
      compiled = D3DCompile(source, std::strlen(source), "depth_target", nullptr, nullptr,
         "main", "ps_5_0", 0, 0, &code, &errors);
      if (SUCCEEDED(compiled) && code != nullptr) {
         device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr,
            &shader);
      } else {
         std::printf("TARGET ps-failed hr=0x%08lx %s\n",
            static_cast<unsigned long>(compiled),
            errors != nullptr ? static_cast<const char *>(errors->GetBufferPointer()) : "");
      }
      if (errors != nullptr) errors->Release();
      if (code != nullptr) code->Release();
   }

   {
      // What the external scanner is supposed to find: the vtable pointer and
      // the Present slot its prologue compare reads.
      void **table = *reinterpret_cast<void ***>(swapchain);
      unsigned char head[16]{};
      if (table != nullptr && table[8] != nullptr) std::memcpy(head, table[8], sizeof(head));
      std::printf("TARGET vtable=%p slot8=%p head=%02x %02x %02x %02x %02x %02x %02x %02x"
         " %02x %02x %02x %02x %02x %02x %02x %02x\n",
         static_cast<void *>(table),
         static_cast<void *>(table != nullptr ? table[8] : nullptr),
         head[0], head[1], head[2], head[3], head[4], head[5], head[6], head[7],
         head[8], head[9], head[10], head[11], head[12], head[13], head[14], head[15]);
      HMODULE owner = nullptr;
      if (table != nullptr && table[8] != nullptr
          && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
             reinterpret_cast<LPCWSTR>(table[8]), &owner) && owner != nullptr) {
         wchar_t modulePath[MAX_PATH]{};
         GetModuleFileNameW(owner, modulePath, MAX_PATH);
         std::printf("TARGET slot8-module=%ls base=%p rva=0x%llx\n", modulePath,
            static_cast<void *>(owner),
            static_cast<unsigned long long>(
               reinterpret_cast<std::uintptr_t>(table[8])
               - reinterpret_cast<std::uintptr_t>(owner)));
      }
   }

   std::printf("TARGET ready pid=%lu size=%ux%u depth=D32_FLOAT\n",
      static_cast<unsigned long>(GetCurrentProcessId()), kWidth, kHeight);

   const ULONGLONG started = GetTickCount64();
   const ULONGLONG deadline = started + static_cast<ULONGLONG>(seconds) * 1000ULL;
   ULONGLONG nextReport = started + 10000ULL;
   unsigned frames = 0;
   while (GetTickCount64() < deadline) {
      MSG message{};
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
         TranslateMessage(&message);
         DispatchMessageW(&message);
      }
      if (shader != nullptr && vertexShader != nullptr) {
         const float clear[4] = {0.05f, 0.06f, 0.08f, 1.0f};
         context->OMSetRenderTargets(1, &colorView, depthView);
         context->ClearRenderTargetView(colorView, clear);
         context->ClearDepthStencilView(depthView, D3D11_CLEAR_DEPTH, 1.0f, 0);
         context->IASetInputLayout(nullptr);
         context->VSSetShader(vertexShader, nullptr, 0);
         context->PSSetShader(shader, nullptr, 0);
         context->Draw(3, 0);
      }
      const HRESULT presented = swapchain->Present(1, 0);
      if (presented == DXGI_ERROR_DEVICE_REMOVED || presented == DXGI_ERROR_DEVICE_RESET) {
         std::printf("TARGET device-lost hr=0x%08lx frames=%u\n",
            static_cast<unsigned long>(presented), frames);
         return 4;
      }
      ++frames;
      if (GetTickCount64() >= nextReport) {
         nextReport += 10000ULL;
         // The live entry, re-read every report: a chain moved to another
         // implementation shows up here as a changed slot 8.
         void **liveTable = *reinterpret_cast<void ***>(swapchain);
         std::printf("TARGET alive t=%llus frames=%u slot8=%p\n",
            static_cast<unsigned long long>((GetTickCount64() - started) / 1000ULL), frames,
            static_cast<void *>(liveTable != nullptr ? liveTable[8] : nullptr));
      }
   }

   std::printf("TARGET survived %us frames=%u\n", seconds, frames);
   // Ordered teardown: nothing bound when the view and the texture go.
   context->OMSetRenderTargets(0, nullptr, nullptr);
   if (shader != nullptr) shader->Release();
   if (vertexShader != nullptr) vertexShader->Release();
   if (colorView != nullptr) colorView->Release();
   depthView->Release();
   depthTexture->Release();
   swapchain->Release();
   context->Release();
   device->Release();
   DestroyWindow(window);
   return 0;
}

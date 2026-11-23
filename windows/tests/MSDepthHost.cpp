#include "../platform/MSWin32.h"
#include <cstring>
#include "../platform/MSCaptureCompatibility.h"
#include "../platform/MSProcessLog.h"
#include "MSWindowsHost.h"
#include "MSFixtureShutdown.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstdarg>
#include <exception>
#include <filesystem>

using namespace prismshade::windows;
using Microsoft::WRL::ComPtr;

class FixtureDiagnostics {
public:
   explicit FixtureDiagnostics(FILE *file) : file_(file) {}

   void write(const char *format, ...) {
      va_list arguments;
      va_start(arguments, format);
      va_list mirror;
      va_copy(mirror, arguments);
      std::vfprintf(stderr, format, arguments);
      if (file_) std::vfprintf(file_, format, mirror);
      va_end(mirror);
      va_end(arguments);
   }

   void stage(const char *name) {
      stage_ = name;
      write("TEST stage=%s\n", stage_);
   }

   int fail(const char *reason, int code = 1) {
      write("FAIL stage=%s reason=%s exit-code=%d\n", stage_, reason, code);
      return code;
   }

   int win32_failure(const char *operation) {
      const DWORD error = GetLastError();
      write("FAIL stage=%s operation=%s win32-error=%lu\n", stage_, operation, error);
      return 1;
   }

   bool graphics_result(const char *operation, HRESULT result) {
      if (SUCCEEDED(result)) return true;
      write("FAIL stage=%s operation=%s hr=0x%08lx\n", stage_, operation, static_cast<unsigned long>(result));
      return false;
   }

private:
   FILE *file_ = nullptr;
   const char *stage_ = "startup";
};

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM key, LPARAM data)
{
   if (message == WM_DESTROY) {
      PostQuitMessage(0);
      return 0;
   }
   return DefWindowProcW(window, message, key, data);
}

static bool shader(const char *source, const char *entry, const char *profile, ComPtr<ID3DBlob> &code, FixtureDiagnostics &diagnostics)
{
   ComPtr<ID3DBlob> errors;
   const HRESULT result = D3DCompile(source, std::strlen(source), "PrismShade depth control", nullptr,
      nullptr, entry, profile, D3DCOMPILE_ENABLE_STRICTNESS, 0, code.GetAddressOf(), errors.GetAddressOf());
   if (FAILED(result) && errors) diagnostics.write("%s\n", static_cast<const char *>(errors->GetBufferPointer()));
   return diagnostics.graphics_result("D3DCompile", result);
}

static bool inject(const std::filesystem::path &directory, const wchar_t *action, FixtureDiagnostics &diagnostics)
{
   const auto executable = directory / L"prismshade-injector.exe";
   const auto runtime = directory / L"PrismShadeRuntime.dll";
   std::wstring command = L"\"" + executable.wstring() + L"\" " + action + L" "
      + std::to_wstring(GetCurrentProcessId()) + L" \"" + runtime.wstring() + L"\"";
   STARTUPINFOW startup{};
   startup.cb = sizeof(startup);
   PROCESS_INFORMATION child{};
   if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr,
      directory.c_str(), &startup, &child)) { diagnostics.win32_failure("CreateProcessW low-level loader"); return false; }
   Handle process(child.hProcess);
   CloseHandle(child.hThread);
   const DWORD waited = WaitForSingleObject(process.get(), 20000);
   if (waited != WAIT_OBJECT_0) {
      diagnostics.write("LOADER wait-result=%lu\n", waited);
      TerminateProcess(process.get(), 1);
      return false;
   }
   DWORD result = 1;
   const BOOL observed = GetExitCodeProcess(process.get(), &result);
   diagnostics.write("LOADER action=%ls exit-observed=%u exit-code=%lu\n", action, observed ? 1U : 0U, result);
   return observed && result == 0;
}

static Handle launch(const std::filesystem::path &directory, const wchar_t *name, const std::wstring &arguments, FixtureDiagnostics &diagnostics)
{
   const auto executable = directory / name;
   std::wstring command = L"\"" + executable.wstring() + L"\" " + arguments;
   STARTUPINFOW startup{};
   startup.cb = sizeof(startup);
   PROCESS_INFORMATION child{};
   if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr,
      directory.c_str(), &startup, &child)) { diagnostics.win32_failure("CreateProcessW fixture child"); return Handle{}; }
   CloseHandle(child.hThread);
   diagnostics.write("CHILD image=%ls pid=%lu arguments=%ls\n", name, child.dwProcessId, arguments.c_str());
   return Handle(child.hProcess);
}

static bool loader_case(const std::filesystem::path &directory, IDXGISwapChain *swap, HANDLE entry,
   const wchar_t *action, const wchar_t *library, DWORD expected, bool invoked, FixtureDiagnostics &diagnostics)
{
   if (!ResetEvent(entry)) return false;
   const std::wstring arguments = std::wstring(action) + L" " + std::to_wstring(GetCurrentProcessId())
      + L" \"" + (directory / library).wstring() + L"\"";
   Handle child = launch(directory, L"prismshade-injector.exe", arguments, diagnostics);
   if (!child) return false;
   const ULONGLONG began = GetTickCount64();
   DWORD waited = WAIT_TIMEOUT;
   bool presenting = true;
   while ((waited = WaitForSingleObject(child.get(), 0)) == WAIT_TIMEOUT && GetTickCount64() - began < 20000) {
      MSG message{};
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
         if (message.message == WM_QUIT) presenting = false;
         TranslateMessage(&message);
         DispatchMessageW(&message);
      }
      presenting = presenting && diagnostics.graphics_result("Loader host Present", swap->Present(1, 0));
      if (!presenting) break;
   }
   if (waited != WAIT_OBJECT_0) {
      TerminateProcess(child.get(), 1);
      WaitForSingleObject(child.get(), 2000);
      diagnostics.write("LOADER CONTROL incomplete wait=%lu presenting=%u\n", waited, presenting ? 1U : 0U);
      return false;
   }
   DWORD code = 0;
   const bool observed = GetExitCodeProcess(child.get(), &code) != FALSE;
   const bool entryInvoked = WaitForSingleObject(entry, 0) == WAIT_OBJECT_0;
   diagnostics.write("LOADER CONTROL action=%ls library=%ls code=%lu expected=%lu entry=%u expected-entry=%u target=%lu\n",
      action, library, code, expected, entryInvoked ? 1U : 0U, invoked ? 1U : 0U, GetCurrentProcessId());
   return presenting && observed && code == expected && entryInvoked == invoked;
}

static bool loader_host_color(ID3D11Device *device, ID3D11DeviceContext *context, IDXGISwapChain *swap,
   ID3D11RenderTargetView *view, FixtureDiagnostics &diagnostics)
{
   const float expected[] = {0.2F, 0.4F, 0.6F, 1.0F};
   context->ClearRenderTargetView(view, expected);
   ComPtr<ID3D11Texture2D> color;
   if (!diagnostics.graphics_result("Loader host GetBuffer", swap->GetBuffer(0, __uuidof(ID3D11Texture2D),
      reinterpret_cast<void **>(color.GetAddressOf())))) return false;
   D3D11_TEXTURE2D_DESC description{};
   color->GetDesc(&description);
   description.Usage = D3D11_USAGE_STAGING;
   description.BindFlags = 0;
   description.MiscFlags = 0;
   description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   ComPtr<ID3D11Texture2D> staging;
   if (!diagnostics.graphics_result("Loader host staging", device->CreateTexture2D(&description, nullptr, staging.GetAddressOf()))) return false;
   context->CopyResource(staging.Get(), color.Get());
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (!diagnostics.graphics_result("Loader host color read", context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
   const auto *pixel = static_cast<const unsigned char *>(mapped.pData);
   const bool correct = pixel[0] == 51 && pixel[1] == 102 && pixel[2] == 153 && pixel[3] == 255;
   diagnostics.write("HOST COLOR rgba=%u,%u,%u,%u target=%lu\n", pixel[0], pixel[1], pixel[2], pixel[3], GetCurrentProcessId());
   context->Unmap(staging.Get(), 0);
   return correct && diagnostics.graphics_result("Loader host continued Present", swap->Present(1, 0));
}

static int loader_control(const std::filesystem::path &directory, ID3D11Device *device, ID3D11DeviceContext *context,
   IDXGISwapChain *swap, ID3D11RenderTargetView *view, bool restricted, FixtureDiagnostics &diagnostics)
{
   const auto name = L"Local\\PrismShadeLoaderEntry-" + std::to_wstring(GetCurrentProcessId());
   Handle entry(CreateEventW(nullptr, TRUE, FALSE, name.c_str()));
   if (!entry) return diagnostics.win32_failure("CreateEventW loader control");
   const auto target = std::to_wstring(GetCurrentProcessId());
   if (!SetEnvironmentVariableW(L"PRISMSHADE_LOADER_CONTROL_TARGET", target.c_str()))
      return diagnostics.win32_failure("SetEnvironmentVariableW loader target");
   const auto exercise = [&](const char *stage, const wchar_t *action, const wchar_t *library, DWORD code, bool invoked) {
      diagnostics.stage(stage);
      return loader_case(directory, swap, entry.get(), action, library, code, invoked, diagnostics)
         && loader_host_color(device, context, swap, view, diagnostics);
   };
   if (restricted) {
      PROCESS_MITIGATION_BINARY_SIGNATURE_POLICY signatures{};
      signatures.MicrosoftSignedOnly = 1;
      if (!SetProcessMitigationPolicy(ProcessSignaturePolicy, &signatures, sizeof(signatures)))
         return diagnostics.win32_failure("SetProcessMitigationPolicy signatures");
      PROCESS_MITIGATION_BINARY_SIGNATURE_POLICY observedSignatures{};
      if (!GetProcessMitigationPolicy(GetCurrentProcess(), ProcessSignaturePolicy, &observedSignatures, sizeof(observedSignatures)))
         return diagnostics.win32_failure("GetProcessMitigationPolicy signatures fixture");
      if (!observedSignatures.MicrosoftSignedOnly) return diagnostics.fail("Requested signature policy was not observed");
      if (!exercise("restricted-signature-declined", L"start", L"PrismShadeLoaderControl.dll", 1, false))
         return diagnostics.fail("Restricted signature loading was not declined without entry");
      PROCESS_MITIGATION_DYNAMIC_CODE_POLICY dynamicCode{};
      dynamicCode.ProhibitDynamicCode = 1;
      if (!SetProcessMitigationPolicy(ProcessDynamicCodePolicy, &dynamicCode, sizeof(dynamicCode)))
         return diagnostics.win32_failure("SetProcessMitigationPolicy dynamic code");
      PROCESS_MITIGATION_DYNAMIC_CODE_POLICY observedDynamicCode{};
      if (!GetProcessMitigationPolicy(GetCurrentProcess(), ProcessDynamicCodePolicy, &observedDynamicCode, sizeof(observedDynamicCode)))
         return diagnostics.win32_failure("GetProcessMitigationPolicy dynamic code fixture");
      diagnostics.write("POLICY dynamic-code requested=0x%08lx observed=0x%08lx\n", dynamicCode.Flags, observedDynamicCode.Flags);
      if (!observedDynamicCode.ProhibitDynamicCode) return diagnostics.fail("Requested dynamic-code policy was not observed");
      if (!exercise("restricted-dynamic-code-declined", L"start", L"PrismShadeLoaderControl.dll", 1, false))
         return diagnostics.fail("Restricted dynamic-code loading was not declined without entry");
   } else {
      if (GetModuleHandleW(L"PrismShadeLoaderControl.dll")) return diagnostics.fail("Loader control already resident");
      if (!SetEnvironmentVariableW(L"PRISMSHADE_LOADER_CONTROL_RETURN", L"0")) return diagnostics.win32_failure("Set loader return");
      if (!exercise("loader-success", L"start", L"PrismShadeLoaderControl.dll", 0, true)
         || !exercise("loader-repeated-start", L"start", L"PrismShadeLoaderControl.dll", 0, true))
         return diagnostics.fail("Ordinary loader delivery or repeated start failed");
      if (!SetEnvironmentVariableW(L"PRISMSHADE_LOADER_CONTROL_RETURN", L"1")) return diagnostics.win32_failure("Set loader failure");
      if (!exercise("loader-entry-error", L"start", L"PrismShadeLoaderControl.dll", 1, true))
         return diagnostics.fail("Runtime entry failure did not preserve the host");
      if (!SetEnvironmentVariableW(L"PRISMSHADE_LOADER_CONTROL_RETURN", L"3221227292")) return diagnostics.win32_failure("Set loader status");
      if (!exercise("loader-entry-status", L"start", L"PrismShadeLoaderControl.dll", 1, true)
         || !exercise("loader-stop", L"stop", L"PrismShadeLoaderControl.dll", 0, true))
         return diagnostics.fail("Runtime error status or stop did not preserve the host");
      if (!exercise("loader-dll-rejected", L"start", L"PrismShadeLoaderReject.dll", 1, false)
         || GetModuleHandleW(L"PrismShadeLoaderReject.dll") != nullptr)
         return diagnostics.fail("Rejected DLL did not preserve the host or remained resident");
      if (!exercise("loader-path-missing", L"start", L"PrismShadeMissingControl.dll", 1, false))
         return diagnostics.fail("Missing DLL did not preserve the host");
   }
   std::puts(restricted ? "Restricted loader preparation declined; known host color and presentation preserved."
      : "Ordinary delivery, repeated start, entry errors, stop and rejected DLL controls preserved known host color and presentation.");
   return 0;
}

static int capture_preflight_control(const std::filesystem::path &directory, ID3D11Device *device,
   ID3D11DeviceContext *context, IDXGISwapChain *swap, ID3D11RenderTargetView *view, FixtureDiagnostics &diagnostics)
{
   const auto name = L"Local\\PrismShadeLoaderEntry-" + std::to_wstring(GetCurrentProcessId());
   Handle entry(CreateEventW(nullptr, TRUE, FALSE, name.c_str()));
   if (!entry) return diagnostics.win32_failure("CreateEventW capture preflight");
   USHORT nativeMachine = 0;
   if (!capture_native_machine(nativeMachine)) return diagnostics.win32_failure("Capture native-machine query");
   const bool supported = supports_capture_hooks(nativeMachine);
   diagnostics.write("CAPTURE PREFLIGHT native-machine=0x%04x supported=%u\n",
      nativeMachine, supported ? 1U : 0U);
   diagnostics.stage("capture-preflight-start");
   if (!loader_case(directory, swap, entry.get(), L"start", L"PrismShadeRuntime.dll", supported ? 0 : 1, false, diagnostics)
      || !GetModuleHandleW(L"PrismShadeRuntime.dll") || !loader_host_color(device, context, swap, view, diagnostics))
      return diagnostics.fail("Capture preparation did not preserve known host color and presentation");
   diagnostics.stage("capture-preflight-stop");
   if (!loader_case(directory, swap, entry.get(), L"stop", L"PrismShadeRuntime.dll", 0, false, diagnostics)
      || !loader_host_color(device, context, swap, view, diagnostics))
      return diagnostics.fail("Capture cleanup did not preserve known host color and presentation");
   std::puts(supported ? "Native capture start and stop preserved known host color and presentation."
      : "Unsupported capture hooks declined; ordinary DLL delivery and cleanup preserved known host color and presentation.");
   return 0;
}

static bool stop_controller(HANDLE child, FixtureDiagnostics &diagnostics)
{
   const auto result = request_fixture_shutdown(child, ControllerWindowClass);
   diagnostics.write("SHUTDOWN request pid=%lu class=%ls window=%p posted=%u win32-error=%lu\n",
      result.pid, result.windowClass, static_cast<void *>(result.window), result.requested ? 1U : 0U, result.error);
   return result.requested;
}

struct ManualChildren {
   Handle controller;
   Handle reopened;
   Handle duplicate;
   ~ManualChildren() {
      for (auto *child : {&controller, &reopened, &duplicate}) {
         if (!*child || WaitForSingleObject(child->get(), 0) == WAIT_OBJECT_0) continue;
         request_fixture_shutdown(child->get(), child == &controller ? ControllerWindowClass : RendererWindowClass);
         if (WaitForSingleObject(child->get(), 4000) != WAIT_OBJECT_0) TerminateProcess(child->get(), 1);
      }
   }
};

static int observation_control(const std::filesystem::path &directory, IDXGISwapChain *swap, FixtureDiagnostics &diagnostics)
{
   diagnostics.stage("observation-baseline");
   if (GetModuleHandleW(L"PrismShadeRuntime.dll")) return diagnostics.fail("Runtime already loaded before observation");
   const auto name = L"Local\\PrismShadeObserved-" + std::to_wstring(GetCurrentProcessId());
   Handle observed(CreateEventW(nullptr, TRUE, FALSE, name.c_str()));
   if (!observed) return diagnostics.win32_failure("CreateEventW observation");
   ResetEvent(observed.get());
   ManualChildren children;
   children.controller = launch(directory, L"injector.exe", L"--observe " + std::to_wstring(GetCurrentProcessId()), diagnostics);
   if (!children.controller) return diagnostics.fail("Observation controller did not launch");
   const ULONGLONG began = GetTickCount64();
   ULONGLONG selectedAt = 0;
   ULONGLONG stoppedAt = 0;
   while (GetTickCount64() - began < 10000) {
      MSG message{};
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
         if (message.message == WM_QUIT) return diagnostics.fail("Observation window closed before completion");
         TranslateMessage(&message);
         DispatchMessageW(&message);
      }
      if (!diagnostics.graphics_result("Observation Present", swap->Present(1, 0))) return diagnostics.fail("Observation presentation failed");
      if (GetModuleHandleW(L"PrismShadeRuntime.dll")) return diagnostics.fail("Observation unexpectedly loaded capture");
      if (selectedAt == 0 && WaitForSingleObject(observed.get(), 0) == WAIT_OBJECT_0) selectedAt = GetTickCount64();
      const bool controllerExited = WaitForSingleObject(children.controller.get(), 0) == WAIT_OBJECT_0;
      if (controllerExited) {
         DWORD code = 1;
         const BOOL observedExit = GetExitCodeProcess(children.controller.get(), &code);
         diagnostics.write("OBSERVATION controller exit-observed=%u exit-code=%lu shutdown-requested=%u\n",
            observedExit ? 1U : 0U, code, stoppedAt != 0 ? 1U : 0U);
         if (stoppedAt == 0 || !observedExit || code != 0) return diagnostics.fail("Observation controller exited unexpectedly");
         std::puts("Observation selected the live host without loading capture; controller shutdown preserved presentation.");
         return 0;
      }
      if (selectedAt != 0 && stoppedAt == 0 && GetTickCount64() - selectedAt >= 1500) {
         if (!stop_controller(children.controller.get(), diagnostics)) return diagnostics.fail("Observation controller shutdown request failed");
         stoppedAt = GetTickCount64();
      }
   }
   return diagnostics.fail("Observation did not select and stop within ten seconds");
}

static int run_fixture(int count, wchar_t **arguments, const std::filesystem::path &directory, FixtureDiagnostics &diagnostics)
{
   const bool automatic = count == 2 && wcscmp(arguments[1], L"--auto-self-test") == 0;
   const bool manual = count == 2 && wcscmp(arguments[1], L"--manual-self-test") == 0;
   const bool observation = count == 2 && wcscmp(arguments[1], L"--observe-self-test") == 0;
   const bool capturePreflight = count == 2 && wcscmp(arguments[1], L"--capture-preflight-self-test") == 0;
   const bool loader = count == 2 && wcscmp(arguments[1], L"--loader-self-test") == 0;
   const bool restrictedLoader = count == 2 && wcscmp(arguments[1], L"--restricted-loader-self-test") == 0;
   const bool check = manual || automatic || (count == 2 && wcscmp(arguments[1], L"--self-test") == 0);
   if (count > 1 && !check && !observation && !loader && !restrictedLoader && !capturePreflight) {
      std::fputs("usage: prismshade-depth-host.exe [--self-test|--auto-self-test|--manual-self-test|--observe-self-test|--loader-self-test|--restricted-loader-self-test|--capture-preflight-self-test]\n", stderr);
      return diagnostics.fail("Invalid fixture arguments", 2);
   }
   diagnostics.write("MODE manual=%u automatic=%u observation=%u raw-check=%u target=%lu\n",
      manual ? 1U : 0U, automatic ? 1U : 0U, observation ? 1U : 0U, check && !manual && !automatic ? 1U : 0U, GetCurrentProcessId());
   diagnostics.stage("window-creation");
   const HINSTANCE instance = GetModuleHandleW(nullptr);
   WNDCLASSW windowClass{};
   windowClass.lpfnWndProc = window_proc;
   windowClass.hInstance = instance;
   windowClass.lpszClassName = L"PrismShadeDepthControl";
   RegisterClassW(&windowClass);
   HWND window = CreateWindowW(windowClass.lpszClassName, L"PrismShade synthetic depth - PID in console",
      WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT, 680, 430,
      nullptr, nullptr, instance, nullptr);
   if (!window) return diagnostics.win32_failure("CreateWindowW fixture");
   DXGI_SWAP_CHAIN_DESC description{};
   description.BufferCount = 1;
   description.BufferDesc.Width = 640;
   description.BufferDesc.Height = 360;
   description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
   description.SampleDesc.Count = 1;
   description.OutputWindow = window;
   description.Windowed = TRUE;
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   ComPtr<IDXGISwapChain> swap;
   diagnostics.stage("graphics-device");
   HRESULT created = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
      nullptr, 0, D3D11_SDK_VERSION, &description, swap.GetAddressOf(), device.GetAddressOf(),
      nullptr, context.GetAddressOf());
   diagnostics.write("DEVICE hardware hr=0x%08lx\n", static_cast<unsigned long>(created));
   if (FAILED(created)) {
      created = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
         0, nullptr, 0, D3D11_SDK_VERSION, &description, swap.GetAddressOf(), device.GetAddressOf(),
         nullptr, context.GetAddressOf());
      diagnostics.write("DEVICE warp hr=0x%08lx\n", static_cast<unsigned long>(created));
   }
   if (!diagnostics.graphics_result("D3D11CreateDeviceAndSwapChain", created)) return diagnostics.fail("No graphics device");
   ComPtr<ID3D11Texture2D> color;
   ComPtr<ID3D11RenderTargetView> colorView;
   ComPtr<ID3D11Texture2D> depth;
   ComPtr<ID3D11DepthStencilView> depthView;
   ComPtr<ID3D11DepthStencilState> depthState;
   diagnostics.stage("color-target");
   if (!diagnostics.graphics_result("GetBuffer", swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(color.GetAddressOf())))
      || !diagnostics.graphics_result("CreateRenderTargetView", device->CreateRenderTargetView(color.Get(), nullptr, colorView.GetAddressOf())))
      return diagnostics.fail("Color target creation failed");
   if (capturePreflight) return capture_preflight_control(directory, device.Get(), context.Get(), swap.Get(), colorView.Get(), diagnostics);
   if (loader || restrictedLoader) {
      const int result = loader_control(directory, device.Get(), context.Get(), swap.Get(), colorView.Get(), restrictedLoader, diagnostics);
      DestroyWindow(window);
      return result;
   }
   D3D11_TEXTURE2D_DESC depthDescription{};
   depthDescription.Width = 640;
   depthDescription.Height = 360;
   depthDescription.MipLevels = 1;
   depthDescription.ArraySize = 1;
   depthDescription.Format = DXGI_FORMAT_D32_FLOAT;
   depthDescription.SampleDesc.Count = 1;
   depthDescription.BindFlags = D3D11_BIND_DEPTH_STENCIL;
   diagnostics.stage("depth-target");
   if (!diagnostics.graphics_result("CreateTexture2D", device->CreateTexture2D(&depthDescription, nullptr, depth.GetAddressOf()))
      || !diagnostics.graphics_result("CreateDepthStencilView", device->CreateDepthStencilView(depth.Get(), nullptr, depthView.GetAddressOf())))
      return diagnostics.fail("Depth target creation failed");
   D3D11_DEPTH_STENCIL_DESC state{};
   state.DepthEnable = TRUE;
   state.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
   state.DepthFunc = D3D11_COMPARISON_ALWAYS;
   if (!diagnostics.graphics_result("CreateDepthStencilState", device->CreateDepthStencilState(&state, depthState.GetAddressOf())))
      return diagnostics.fail("Depth state creation failed");
   const char *source = R"(
struct V { float4 position : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint index : SV_VertexID) {
   V output;
   output.uv = float2((index << 1) & 2, index & 2);
   output.position = float4(output.uv * float2(2, -2) + float2(-1, 1), 0, 1);
   return output;
}
struct P { float4 color : SV_Target; float depth : SV_Depth; };
P ps(V input) {
   P output;
   output.depth = input.uv.x < 0.5 ? 0.2 : 0.8;
   output.color = float4(output.depth.xxx, 1);
   return output;
})";
   ComPtr<ID3DBlob> vertexCode;
   ComPtr<ID3DBlob> pixelCode;
   ComPtr<ID3D11VertexShader> vertex;
   ComPtr<ID3D11PixelShader> pixel;
   diagnostics.stage("fixture-shaders");
   if (!shader(source, "vs", "vs_5_0", vertexCode, diagnostics) || !shader(source, "ps", "ps_5_0", pixelCode, diagnostics))
      return diagnostics.fail("Fixture shader compilation failed");
   if (!diagnostics.graphics_result("CreateVertexShader", device->CreateVertexShader(vertexCode->GetBufferPointer(), vertexCode->GetBufferSize(), nullptr, vertex.GetAddressOf()))
      || !diagnostics.graphics_result("CreatePixelShader", device->CreatePixelShader(pixelCode->GetBufferPointer(), pixelCode->GetBufferSize(), nullptr, pixel.GetAddressOf())))
      return diagnostics.fail("Fixture shader creation failed");

   Handle checker;
   Handle positiveDepth;
   if (manual || automatic) {
      const auto name = L"Local\\PrismShadePositiveDepth-" + std::to_wstring(GetCurrentProcessId());
      positiveDepth.reset(CreateEventW(nullptr, TRUE, FALSE, name.c_str()));
      if (!positiveDepth) return diagnostics.win32_failure("CreateEventW positive depth");
   }
   ManualChildren manualChildren;
   if (observation) {
      const int result = observation_control(directory, swap.Get(), diagnostics);
      DestroyWindow(window);
      return result;
   }
   if (check) {
      diagnostics.stage("capture-preparation");
      if (!manual && !automatic && (!inject(directory, L"start", diagnostics) || !inject(directory, L"start", diagnostics)))
         return diagnostics.fail("Raw capture loading or repeated start failed");
      if (manual) {
         const auto name = L"Local\\PrismShadePrepared-" + std::to_wstring(GetCurrentProcessId());
         Handle ready(CreateEventW(nullptr, TRUE, FALSE, name.c_str()));
         if (!ready) return diagnostics.win32_failure("CreateEventW capture readiness");
         ResetEvent(ready.get());
         manualChildren.controller = launch(directory, L"injector.exe", L"--prepare " + std::to_wstring(GetCurrentProcessId()), diagnostics);
         if (!manualChildren.controller) return diagnostics.fail("Preparation controller did not launch");
         const DWORD waited = WaitForSingleObject(ready.get(), 20000);
         if (waited != WAIT_OBJECT_0) {
            const DWORD error = waited == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
            DWORD code = 0;
            const BOOL observedExit = GetExitCodeProcess(manualChildren.controller.get(), &code);
            diagnostics.write("PREPARE wait-result=%lu wait-error=%lu controller-exit-observed=%u controller-exit-code=%lu\n",
               waited, error, observedExit ? 1U : 0U, code);
            return diagnostics.fail("Capture readiness not signaled within twenty seconds; see injector log");
         }
         diagnostics.stage("manual-renderer-launch");
         checker = launch(directory, OverlayExecutable, L"--manual-check", diagnostics);
         if (!checker) return diagnostics.fail("Manual renderer did not launch");
      } else {
      const auto viewer = directory / (automatic ? L"injector.exe" : L"prismshade-depth.exe");
      std::wstring command = L"\"" + viewer.wstring() + (automatic ? L"\" --attach " : L"\" --check ")
         + std::to_wstring(GetCurrentProcessId()) + (automatic ? L" --control" : L"");
      STARTUPINFOW startup{};
      startup.cb = sizeof(startup);
      PROCESS_INFORMATION child{};
      if (!CreateProcessW(viewer.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr,
         directory.c_str(), &startup, &child)) return diagnostics.win32_failure("CreateProcessW checker");
      checker.reset(child.hProcess);
      CloseHandle(child.hThread);
      }
   }
   diagnostics.stage("known-color-depth-and-absent-depth");
   diagnostics.write("Synthetic host PID=%lu; expected depth: left=0.2 right=0.8\n", GetCurrentProcessId());
   std::fflush(stdout);
   const ULONGLONG began = GetTickCount64();
   bool done = false;
   bool relaunched = false;
   bool stopping = false;
   ULONGLONG reopenedAt = 0;
   ULONGLONG stopAt = 0;
   while (!done) {
      MSG message{};
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
         if (message.message == WM_QUIT) done = true;
         TranslateMessage(&message);
         DispatchMessageW(&message);
      }
      const ULONGLONG elapsed = GetTickCount64() - began;
      const bool overlaySawDepth = positiveDepth && WaitForSingleObject(positiveDepth.get(), 0) == WAIT_OBJECT_0;
      const bool duplicateDone = manualChildren.duplicate
         && WaitForSingleObject(manualChildren.duplicate.get(), 0) == WAIT_OBJECT_0;
      // Keep depth available until the overlay verifies it and any duplicate can activate it.
      const bool depthOn = !check || relaunched
         || (positiveDepth ? !overlaySawDepth || (manual && !duplicateDone) : elapsed < 2500U);
      const float clear[] = {0.05F, 0.05F, 0.05F, 1.0F};
      context->ClearRenderTargetView(colorView.Get(), clear);
      context->ClearDepthStencilView(depthView.Get(), D3D11_CLEAR_DEPTH, 0.0F, 0);
      ID3D11RenderTargetView *target = colorView.Get();
      context->OMSetRenderTargets(1, &target, depthOn ? depthView.Get() : nullptr);
      context->OMSetDepthStencilState(depthState.Get(), 0);
      D3D11_VIEWPORT viewport{0, 0, 640, 360, 0, 1};
      context->RSSetViewports(1, &viewport);
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      context->VSSetShader(vertex.Get(), nullptr, 0);
      context->PSSetShader(pixel.Get(), nullptr, 0);
      if (depthOn) context->Draw(3, 0);
      if (!diagnostics.graphics_result("Fixture Present", swap->Present(1, 0))) return diagnostics.fail("Host presentation failed");
      if (manual && overlaySawDepth && !manualChildren.duplicate) {
         manualChildren.duplicate = launch(directory, OverlayExecutable, L"", diagnostics);
         if (!manualChildren.duplicate) return diagnostics.fail("Duplicate renderer did not launch");
      }
      if (check && WaitForSingleObject(checker.get(), 0) == WAIT_OBJECT_0) {
         if (!manual) done = true;
         else if (!relaunched) {
            DWORD result = 1, duplicateResult = 1;
            const BOOL checkerExitObserved = GetExitCodeProcess(checker.get(), &result);
            diagnostics.write("CHECKER exit-observed=%u exit-code=%lu\n", checkerExitObserved ? 1U : 0U, result);
            if (!checkerExitObserved || result != 0) return diagnostics.fail("Color/depth checker failed; see overlay log");
            diagnostics.stage("duplicate-activation");
            const DWORD duplicateWait = WaitForSingleObject(manualChildren.duplicate.get(), 2000);
            const BOOL duplicateExitObserved = manualChildren.duplicate && GetExitCodeProcess(manualChildren.duplicate.get(), &duplicateResult);
            diagnostics.write("DUPLICATE wait-result=%lu exit-observed=%u exit-code=%lu\n", duplicateWait, duplicateExitObserved ? 1U : 0U, duplicateResult);
            if (duplicateWait != WAIT_OBJECT_0 || !duplicateExitObserved || duplicateResult != 0)
               return diagnostics.fail("Duplicate renderer did not activate the existing session");
            diagnostics.stage("renderer-restart");
            manualChildren.reopened = launch(directory, OverlayExecutable, L"", diagnostics);
            if (!manualChildren.reopened) return diagnostics.fail("Renderer restart did not launch");
            relaunched = true;
            reopenedAt = GetTickCount64();
         }
      }
      if (manual && relaunched && !stopping && GetTickCount64() - reopenedAt >= 1500) {
         if (WaitForSingleObject(manualChildren.reopened.get(), 0) != WAIT_TIMEOUT) {
            DWORD code = 0;
            const BOOL observedExit = GetExitCodeProcess(manualChildren.reopened.get(), &code);
            diagnostics.write("RESTART exit-observed=%u exit-code=%lu\n", observedExit ? 1U : 0U, code);
            return diagnostics.fail("Restarted renderer exited before controller shutdown");
         }
         diagnostics.stage("controller-shutdown");
         if (!stop_controller(manualChildren.controller.get(), diagnostics)) return diagnostics.fail("Controller shutdown request failed");
         stopping = true;
         stopAt = GetTickCount64();
      }
      if (manual && stopping) {
         const bool controllerStopped = WaitForSingleObject(manualChildren.controller.get(), 0) == WAIT_OBJECT_0;
         const bool overlayStopped = WaitForSingleObject(manualChildren.reopened.get(), 0) == WAIT_OBJECT_0;
         if (controllerStopped && overlayStopped) {
            DWORD controllerResult = 1, overlayResult = 1;
            const BOOL controllerExitObserved = GetExitCodeProcess(manualChildren.controller.get(), &controllerResult);
            const BOOL overlayExitObserved = GetExitCodeProcess(manualChildren.reopened.get(), &overlayResult);
            diagnostics.write("SHUTDOWN controller-exit-observed=%u controller-code=%lu (0x%08lx) overlay-exit-observed=%u overlay-code=%lu (0x%08lx)\n",
               controllerExitObserved ? 1U : 0U, controllerResult, controllerResult,
               overlayExitObserved ? 1U : 0U, overlayResult, overlayResult);
            if (!controllerExitObserved || controllerResult != 0 || !overlayExitObserved || overlayResult != 0)
               return diagnostics.fail("Controller or renderer shutdown failed");
            done = true;
         }
         if (!done && GetTickCount64() - stopAt > 6000) return diagnostics.fail("Controller/renderer shutdown exceeded six seconds");
      }
      if (check && elapsed > (manual ? 25000U : 18000U)) {
         if (manual) return diagnostics.fail("Manual fixture exceeded twenty-five seconds after preparation");
         done = true;
      }
   }
   diagnostics.stage("fixture-completion");
   if (check && !automatic && !manual && !inject(directory, L"stop", diagnostics)) return diagnostics.fail("Raw capture stop failed");
   if (check) {
      if (WaitForSingleObject(checker.get(), 3000) != WAIT_OBJECT_0) {
         TerminateProcess(checker.get(), 1);
         return diagnostics.fail("Checker did not exit within three seconds");
      }
      DWORD result = 1;
      if (!GetExitCodeProcess(checker.get(), &result)) return diagnostics.win32_failure("GetExitCodeProcess checker");
      diagnostics.write("CHECKER final-exit-code=%lu\n", result);
      if (result != 0) return diagnostics.fail("Final checker exit was nonzero");
      std::puts(manual ? "Manual capture, separate renderer, duplicate, restart, absent-depth and shutdown controls passed."
         : automatic ? "Automatic injector, GPU color, depth and absent-depth controls passed."
         : "Synthetic depth, absent-depth and repeated-start controls passed.");
   }
   DestroyWindow(window);
   return 0;
}

// Writes where the fixture actually died: code, RIP, owning module.  The
// synthetic host is a test process, so an unhandled fault here is data.
static LONG WINAPI report_fault(EXCEPTION_POINTERS *info)
{
   const auto *record = info ? info->ExceptionRecord : nullptr;
   const auto *context = info ? info->ContextRecord : nullptr;
   HMODULE owner = nullptr;
   wchar_t module[MAX_PATH]{};
   if (context) GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
      | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
      reinterpret_cast<LPCWSTR>(context->Rip), &owner);
   if (owner) GetModuleFileNameW(owner, module, MAX_PATH);
   char line[600]{};
   _snprintf_s(line, sizeof(line), _TRUNCATE,
      "FAULT code=0x%08lx rip=0x%llx module=%ls access=0x%llx\r\n",
      record ? record->ExceptionCode : 0,
      context ? static_cast<unsigned long long>(context->Rip) : 0ULL,
      owner ? module : L"(unmapped)",
      record && record->NumberParameters >= 2
         ? static_cast<unsigned long long>(record->ExceptionInformation[1]) : 0ULL);
   std::fputs(line, stderr);
   std::fflush(stderr);
   const HANDLE file = CreateFileA("C:/Users/Public/ps_host_fault.log", GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
   if (file != INVALID_HANDLE_VALUE) {
      SetFilePointer(file, 0, nullptr, FILE_END);
      DWORD written = 0;
      WriteFile(file, line, static_cast<DWORD>(std::strlen(line)), &written, nullptr);
      CloseHandle(file);
   }
   return EXCEPTION_EXECUTE_HANDLER;
}

int prismshade_host_main(int count, wchar_t **arguments)
{
   SetUnhandledExceptionFilter(report_fault);
   try {
      wchar_t executable[32768]{};
      const DWORD length = GetModuleFileNameW(nullptr, executable, 32768);
      if (length == 0 || length >= 32768) {
         std::fprintf(stderr, "FAIL stage=startup operation=GetModuleFileNameW error=%lu\n", GetLastError());
         return 1;
      }
      const auto directory = std::filesystem::path(executable).parent_path();
      ProcessLog processLog({}, L"depth-host");
      FixtureDiagnostics diagnostics(processLog.file());
      diagnostics.write("LOGS %s\n", processLog.directory().u8string().c_str());
      diagnostics.write("TEST LOG %s\n", processLog.path().u8string().c_str());
      if (!processLog.file()) diagnostics.write("ERROR fixture log unavailable; console diagnostics remain active\n");
      try {
         const int result = run_fixture(count, arguments, directory, diagnostics);
         diagnostics.write("TEST finished exit-code=%d\n", result);
         return result;
      } catch (const std::exception &error) {
         diagnostics.write("EXCEPTION %s\n", error.what());
         return diagnostics.fail("Fixture exception");
      } catch (...) {
         return diagnostics.fail("Unknown fixture exception");
      }
   } catch (const std::exception &error) {
      std::fprintf(stderr, "FAIL stage=startup exception=%s\n", error.what());
      return 1;
   } catch (...) {
      std::fputs("FAIL stage=startup unknown exception\n", stderr);
      return 1;
   }
}

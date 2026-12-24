// Slice 3 tests: FrameGenMode parsing, Streamline sl::Constants matrix/scale
// conversion, safe fallback when Streamline DLLs are absent, and a live
// Streamline DLSS-G + Reflex bring-up test when the external DLL folder exists.

#include "../overlay/MSFrameGenBackend.h"
#include "../overlay/MSInteropPresenter.h"

#include <sl_consts.h>
#include <d3d11.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace prismshade::windows;

namespace {

void require(bool condition, const char *message)
{
   if (!condition) throw std::runtime_error(message);
}

bool near_eq(float a, float b, float eps = 1e-4f)
{
   return std::fabs(a - b) <= eps;
}

CameraInput make_camera(float x, float y, float z, float yawRadians = 0.0f)
{
   const float c = std::cos(yawRadians);
   const float s = std::sin(yawRadians);
   // Right-handed camera basis: right, up, back (camera looks down -back).
   const float right[3] = {c, 0.0f, -s};
   const float up[3] = {0.0f, 1.0f, 0.0f};
   const float back[3] = {s, 0.0f, c};
   const float pos[3] = {x, y, z};

   CameraInput in{};
   in.valid = true;
   in.world_to_view[0] = right[0];
   in.world_to_view[1] = right[1];
   in.world_to_view[2] = right[2];
   in.world_to_view[3] = -(right[0] * pos[0] + right[1] * pos[1] + right[2] * pos[2]);
   in.world_to_view[4] = up[0];
   in.world_to_view[5] = up[1];
   in.world_to_view[6] = up[2];
   in.world_to_view[7] = -(up[0] * pos[0] + up[1] * pos[1] + up[2] * pos[2]);
   in.world_to_view[8] = back[0];
   in.world_to_view[9] = back[1];
   in.world_to_view[10] = back[2];
   in.world_to_view[11] = -(back[0] * pos[0] + back[1] * pos[1] + back[2] * pos[2]);
   in.aspect = 16.0f / 9.0f;
   in.vertical_fov_radians = 1.22173048f;  // 70 deg
   in.projection_y = 1.0f / std::tan(in.vertical_fov_radians * 0.5f);
   in.projection_x = in.projection_y / in.aspect;
   in.near_plane = 0.5f;
   return in;
}

void test_mode_parsing()
{
   require(parse_framegen_mode(nullptr) == FrameGenMode::Off, "null mode should be Off");
   require(parse_framegen_mode(L"off") == FrameGenMode::Off, "off mode mismatch");
   require(parse_framegen_mode(L"0") == FrameGenMode::Off, "0 mode mismatch");
   require(parse_framegen_mode(L"auto") == FrameGenMode::Auto, "auto mode mismatch");
   require(parse_framegen_mode(L"1") == FrameGenMode::Auto, "1 mode mismatch");
   require(parse_framegen_mode(L"dlss") == FrameGenMode::DlssG, "dlss mode mismatch");
   require(parse_framegen_mode(L"DLSS-G") == FrameGenMode::DlssG, "DLSS-G mode mismatch");
   require(parse_framegen_mode(L"fsr") == FrameGenMode::Fsr31, "fsr mode mismatch");
   require(parse_framegen_mode(L"FSR31") == FrameGenMode::Fsr31, "FSR31 mode mismatch");
}

void test_streamline_constants()
{
   CameraState curr{};
   CameraState prev{};
   require(build_camera_state(make_camera(10.0f, 5.0f, 20.0f, 0.0f), 2, 32, curr), "curr camera failed");
   require(build_camera_state(make_camera(10.0f, 5.0f, 20.0f, 0.0f), 1, 16, prev), "prev camera failed");

   sl::Constants c{};
   require(build_streamline_constants(curr, prev, true, false, c), "build_streamline_constants failed");

   // Verify row-vector projection matrix: [vx, vy, vz, 1] * cameraViewToClip = [px*vx, py*vy, near, -vz].
   const float vx = 2.0f, vy = -1.5f, vz = -10.0f;
   const float cx = vx * c.cameraViewToClip[0].x + vy * c.cameraViewToClip[1].x + vz * c.cameraViewToClip[2].x + c.cameraViewToClip[3].x;
   const float cy = vx * c.cameraViewToClip[0].y + vy * c.cameraViewToClip[1].y + vz * c.cameraViewToClip[2].y + c.cameraViewToClip[3].y;
   const float cz = vx * c.cameraViewToClip[0].z + vy * c.cameraViewToClip[1].z + vz * c.cameraViewToClip[2].z + c.cameraViewToClip[3].z;
   const float cw = vx * c.cameraViewToClip[0].w + vy * c.cameraViewToClip[1].w + vz * c.cameraViewToClip[2].w + c.cameraViewToClip[3].w;
   require(near_eq(cx, curr.input.projection_x * vx), "cameraViewToClip X mismatch");
   require(near_eq(cy, curr.input.projection_y * vy), "cameraViewToClip Y mismatch");
   require(near_eq(cz, curr.input.near_plane), "cameraViewToClip Z (reversed-Z near) mismatch");
   require(near_eq(cw, -vz), "cameraViewToClip W mismatch");

   // Stationary camera => clipToPrevClip must be identity.
   for (int r = 0; r < 4; ++r) {
      const float row[4] = {c.clipToPrevClip[r].x, c.clipToPrevClip[r].y, c.clipToPrevClip[r].z, c.clipToPrevClip[r].w};
      for (int col = 0; col < 4; ++col) {
         require(near_eq(row[col], r == col ? 1.0f : 0.0f, 1e-3f), "stationary clipToPrevClip not identity");
      }
   }
   require(near_eq(c.mvecScale.x, 1.0f) && near_eq(c.mvecScale.y, 1.0f), "mvecScale must be (1,1)");
   require(c.depthInverted == sl::Boolean::eTrue, "depthInverted must be eTrue");
   require(c.cameraMotionIncluded == sl::Boolean::eTrue, "cameraMotionIncluded must be eTrue");
   require(c.reset == sl::Boolean::eFalse, "reset must be eFalse when valid previous exists");
   require(near_eq(c.cameraFwd.x, 0.0f) && near_eq(c.cameraFwd.y, 0.0f) && near_eq(c.cameraFwd.z, -1.0f),
      "cameraFwd must be -back");
}

void test_dlssg_focus_patch_pattern()
{
   const std::uint8_t pattern[] = {
      0x48, 0x8b, 0x01, 0xff, 0x50, 0x18, 0x84, 0xc0, 0x0f, 0x85};
   std::vector<std::uint8_t> image(0x140, 0x90);
   const std::size_t at = 0x20;
   std::copy(std::begin(pattern), std::end(pattern), image.begin() + at);
   std::size_t branch = 0;
   require(find_dlssg_focus_gate_patch_offset(image.data(), image.size(), &branch),
      "the dlss_g focus gate pattern must be found");
   require(branch == at + 8, "the dlss_g focus branch must point at the JNE opcode");
   require(image[branch] == 0x0f && image[branch + 1] == 0x85,
      "the located dlss_g branch must be the JNE pair");

   require(!find_dlssg_focus_gate_patch_offset(image.data(), 12, &branch),
      "a short image must not match the dlss_g focus gate");
   image[branch] = 0x90;
   image[branch + 1] = 0xe9;
   require(!find_dlssg_focus_gate_patch_offset(image.data(), image.size(), &branch),
      "a patched dlss_g branch must not match the original pattern");

   std::copy(std::begin(pattern), std::end(pattern), image.begin() + at);
   std::copy(std::begin(pattern), std::end(pattern), image.begin() + 0x80);
   require(!find_dlssg_focus_gate_patch_offset(image.data(), image.size(), &branch),
      "multiple dlss_g focus gate matches must fail closed");
}

void test_nvngx_mfg_patch_pattern()
{
   const std::uint8_t pattern[] = {
      0x81, 0xfd, 0xb0, 0x01, 0x00, 0x00,
      0x0f, 0x8c, 0x9c, 0x00, 0x00, 0x00,
      0xbf, 0x05, 0x00, 0x00, 0x00};
   std::vector<std::uint8_t> image(0x160, 0x90);
   const std::size_t at = 0x30;
   std::copy(std::begin(pattern), std::end(pattern), image.begin() + at);
   std::size_t branch = 0;
   require(find_nvngx_mfg_gate_patch_offset(image.data(), image.size(), &branch),
      "the nvngx_dlssg multi-frame architecture pattern must be found");
   require(branch == at + 6, "the nvngx_dlssg branch must point at the JL opcode");
   require(image[branch] == 0x0f && image[branch + 1] == 0x8c,
      "the located nvngx_dlssg branch must be the JL pair");
   require(!find_nvngx_mfg_gate_patch_offset(image.data(), 12, &branch),
      "a short image must not match the nvngx_dlssg pattern");
   std::memset(image.data() + branch, 0x90, 6);
   require(!find_nvngx_mfg_gate_patch_offset(image.data(), image.size(), &branch),
      "a patched nvngx_dlssg branch must not match the original pattern");
   std::copy(std::begin(pattern), std::end(pattern), image.begin() + at);
   std::copy(std::begin(pattern), std::end(pattern), image.begin() + 0x90);
   require(!find_nvngx_mfg_gate_patch_offset(image.data(), image.size(), &branch),
      "multiple nvngx_dlssg matches must fail closed");

   const std::uint8_t validator[] = {
      0x3d, 0xb0, 0x01, 0x00, 0x00, 0x0f, 0x93, 0xc0, 0x88, 0x47, 0x28};
   std::fill(image.begin(), image.end(), 0x90);
   std::copy(std::begin(validator), std::end(validator), image.begin() + at);
   require(find_nvngx_mfg_validator_patch_offset(image.data(), image.size(), &branch),
      "the nvngx_dlssg multi-frame validator pattern must be found");
   require(branch == at + 5 && image[branch] == 0x0f && image[branch + 1] == 0x93
         && image[branch + 2] == 0xc0,
      "the nvngx_dlssg validator offset must point at the SETAE opcode");
   std::copy(std::begin(validator), std::end(validator), image.begin() + 0x90);
   require(!find_nvngx_mfg_validator_patch_offset(image.data(), image.size(), &branch),
      "multiple nvngx_dlssg validator matches must fail closed");
}

LRESULT CALLBACK test_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
   return DefWindowProcW(window, message, wparam, lparam);
}

void test_fallback_and_live_dlssg()
{
   const HINSTANCE instance = GetModuleHandleW(nullptr);
   WNDCLASSW wc{};
   wc.lpfnWndProc = test_window_proc;
   wc.hInstance = instance;
   wc.lpszClassName = L"PrismShadeFrameGenTestWindow";
   (void)RegisterClassW(&wc);
   const HWND window = CreateWindowExW(0, wc.lpszClassName, L"PrismShade FG Test",
      WS_POPUP, 0, 0, 640, 360, nullptr, nullptr, instance, nullptr);
   require(window != nullptr, "test window creation failed");

   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
          D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
          device.GetAddressOf(), nullptr, context.GetAddressOf()))) {
      DestroyWindow(window);
      std::printf("SKIP GPU unavailable for FrameGen test\n");
      return;
   }

   // 1. Missing DLL directory must cleanly fall back to passthrough without crashing.
   {
      InteropPresenter presenter;
      std::string err;
      const bool ok = presenter.initialize(device.Get(), context.Get(), window, 640, 360, &err,
         FrameGenMode::DlssG, L"C:\\nonexistent_prismshade_framegen_dir");
      require(ok, "presenter should fall back to passthrough when Streamline DLLs are missing");
      require(std::string(presenter.backend_name()) == "d3d12-passthrough", "expected passthrough fallback");
      require(!presenter.frame_gen_fallback_reason().empty(), "expected non-empty fallback reason");
      presenter.shutdown();
   }
   {
      InteropPresenter presenter;
      std::string err;
      const bool ok = presenter.initialize(device.Get(), context.Get(), window, 640, 360, &err,
         FrameGenMode::Fsr31, L"C:\\nonexistent_prismshade_framegen_dir");
      require(ok, "presenter should fall back to passthrough when FSR 3.1 DLLs are missing");
      require(std::string(presenter.backend_name()) == "d3d12-passthrough", "expected passthrough fallback for FSR");
      require(!presenter.frame_gen_fallback_reason().empty(), "expected non-empty FSR fallback reason");
      presenter.shutdown();
   }

   // 2. If Streamline DLLs are staged in LOCALAPPDATA\PrismShade\kit\prismshade-framegen,
   // exercise real Streamline DLSS-G + Reflex init, tagged frames, resize, and shutdown.
   wchar_t localAppData[MAX_PATH]{};
   const DWORD envLen = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
   if (envLen > 0 && envLen < MAX_PATH) {
      std::filesystem::path kitFg = std::filesystem::path(localAppData)
         / L"PrismShade" / L"prismshade-framegen";
      if (!std::filesystem::exists(kitFg / L"sl.interposer.dll")) {
         kitFg = std::filesystem::path(localAppData) / L"PrismShade" / L"kit" / L"prismshade-framegen";
      }
      if (std::filesystem::exists(kitFg / L"sl.interposer.dll")) {
         InteropPresenter presenter;
         std::string err;
         const bool ok = presenter.initialize(device.Get(), context.Get(), window, 640, 360, &err,
            FrameGenMode::DlssG, kitFg);
         require(ok, "presenter initialize with staged Streamline dir failed");
         std::printf("LIVE_STREAMLINE backend=%s fallback=%s\n",
            presenter.backend_name(), presenter.frame_gen_fallback_reason().c_str());
         std::fflush(stdout);

         CameraHistory history;
         for (int i = 0; i < 8; ++i) {
            std::printf("  frame %d begin\n", i);
            std::fflush(stdout);
            InteropPresenter::SlotView view{};
            require(presenter.begin_frame(view), "begin_frame failed");
            const float colour[4] = {0.1f * static_cast<float>(i % 5), 0.3f, 0.5f, 1.0f};
            const float ui[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            const float mv[4] = {0.002f, 0.0f, 0.0f, 0.0f};
            const float depth[4] = {0.25f, 0.0f, 0.0f, 0.0f};
            context->ClearRenderTargetView(view.colourRtv, colour);
            context->ClearRenderTargetView(view.uiRtv, ui);
            context->ClearRenderTargetView(view.mvRtv, mv);
            context->ClearRenderTargetView(view.depthRtv, depth);

            const CameraInput cam = make_camera(static_cast<float>(i) * 0.2f, 5.0f, 20.0f,
               static_cast<float>(i) * 0.01f);
            const MotionVectorFrame mvf = history.update(cam, true, static_cast<std::uint64_t>(i + 1),
               static_cast<std::uint64_t>((i + 1) * 16), true);

            InteropPresenter::PresentParams params{};
            params.waitForRefresh = false;
            params.newColour = true;
            params.reset = mvf.reset;
            params.hasDepth = mvf.has_depth;
            params.dlaaEnabled = true;
            params.mvFrame = &mvf;
            params.currentCamera = &history.current();
            params.previousCamera = &history.previous();
            params.hasPreviousCamera = mvf.previous_valid;
            require(SUCCEEDED(presenter.present(params)), "present with DLSS-G failed");
            std::printf("  frame %d presented\n", i);
            std::fflush(stdout);
         }
         std::printf("  resizing to 800x450\n");
         std::fflush(stdout);
         require(presenter.resize(800, 450), "resize with DLSS-G failed");
         history.note_resize();
         for (int i = 0; i < 3; ++i) {
            InteropPresenter::SlotView view{};
            require(presenter.begin_frame(view), "begin_frame after resize failed");
            const float colour[4] = {0.2f, 0.4f, 0.6f, 1.0f};
            const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            context->ClearRenderTargetView(view.colourRtv, colour);
            context->ClearRenderTargetView(view.uiRtv, zero);
            context->ClearRenderTargetView(view.mvRtv, zero);
            context->ClearRenderTargetView(view.depthRtv, zero);
            const CameraInput cam = make_camera(2.0f + static_cast<float>(i) * 0.2f, 5.0f, 20.0f);
            const MotionVectorFrame mvf = history.update(cam, true, static_cast<std::uint64_t>(20 + i),
               static_cast<std::uint64_t>((20 + i) * 16), true);
            InteropPresenter::PresentParams params{};
            params.newColour = true;
            params.reset = mvf.reset;
            params.hasDepth = mvf.has_depth;
            params.dlaaEnabled = true;
            params.mvFrame = &mvf;
            params.currentCamera = &history.current();
            params.previousCamera = &history.previous();
            params.hasPreviousCamera = mvf.previous_valid;
            require(SUCCEEDED(presenter.present(params)), "present after resize failed");
         }
         // Also exercise standalone Under-UI DLAA (separate viewport handle) on the same presenter.
         if (presenter.dlaa_supported()) {
            InteropPresenter::StandaloneDlaaView uView{};
            require(presenter.begin_standalone_dlaa(uView), "begin_standalone_dlaa failed");
            const float c[4] = {0.3f, 0.5f, 0.7f, 1.0f};
            const float z[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            const float d[4] = {0.25f, 0.0f, 0.0f, 0.0f};
            context->ClearRenderTargetView(uView.colourRtv, c);
            context->ClearRenderTargetView(uView.mvRtv, z);
            context->ClearRenderTargetView(uView.depthRtv, d);
            const CameraInput uCam = make_camera(3.0f, 5.0f, 20.0f);
            const MotionVectorFrame uMvf = history.update(uCam, true, 99, 1600, true);
            InteropPresenter::PresentParams uParams{};
            uParams.newColour = true;
            uParams.reset = uMvf.reset;
            uParams.hasDepth = uMvf.has_depth;
            uParams.dlaaEnabled = true;
            uParams.mvFrame = &uMvf;
            uParams.currentCamera = &history.current();
            uParams.previousCamera = &history.previous();
            uParams.hasPreviousCamera = uMvf.previous_valid;
            uParams.upscaleMode = UpscaleMode::Quality;
            require(presenter.finish_standalone_dlaa(uParams), "finish_standalone_dlaa (Quality) failed");

            // Also verify 1.5x Supersampling (100% -> 150% -> downsampled 100%) in standalone Under-UI mode.
            InteropPresenter::StandaloneDlaaView ssView{};
            require(presenter.begin_standalone_dlaa(ssView), "begin_standalone_dlaa (Supersample) failed");
            context->ClearRenderTargetView(ssView.colourRtv, c);
            context->ClearRenderTargetView(ssView.mvRtv, z);
            context->ClearRenderTargetView(ssView.depthRtv, d);
            const CameraInput ssCam = make_camera(3.2f, 5.0f, 20.0f);
            const MotionVectorFrame ssMvf = history.update(ssCam, true, 100, 1616, true);
            InteropPresenter::PresentParams ssParams{};
            ssParams.newColour = true;
            ssParams.reset = ssMvf.reset;
            ssParams.hasDepth = ssMvf.has_depth;
            ssParams.dlaaEnabled = true;
            ssParams.upscaleMode = UpscaleMode::Supersample;
            ssParams.mvFrame = &ssMvf;
            ssParams.currentCamera = &history.current();
            ssParams.previousCamera = &history.previous();
            ssParams.hasPreviousCamera = ssMvf.previous_valid;
            require(presenter.finish_standalone_dlaa(ssParams), "finish_standalone_dlaa (Supersample) failed");
            std::printf("  standalone Under-UI DLSS Quality + 1.5x Supersampling passed\n");
            std::fflush(stdout);
         }
         const FrameGenTelemetry t = presenter.frame_gen_telemetry();
         std::printf("LIVE_STREAMLINE_STATS backend=%s active=%u max_gen=%u dlaa=%u/%u real=%llu presented=%llu generated=%llu status=0x%x detail=%s\n",
            t.backendName, t.active ? 1u : 0u, t.maxFramesToGenerate,
            t.dlaaActiveThisFrame ? 1u : 0u, t.dlaaSupported ? 1u : 0u,
            static_cast<unsigned long long>(t.realFrames),
            static_cast<unsigned long long>(t.presentedFrames),
            static_cast<unsigned long long>(t.generatedFrames),
            t.lastStatus, t.detail.c_str());
         if (std::filesystem::exists(kitFg / L"sl.dlss.dll")
             && std::filesystem::exists(kitFg / L"nvngx_dlss.dll")) {
            require(t.dlaaSupported, "expected DLAA supported when sl.dlss.dll + nvngx_dlss.dll are staged");
            require(t.dlaaActiveThisFrame, "expected DLAA active on evaluated frame");
         }
         std::fflush(stdout);
         presenter.shutdown();
         std::printf("  shutdown complete\n");
         std::fflush(stdout);
      }

      // 3. Exercise real AMD FidelityFX FSR 3.1 Frame Generation on DX12
      // (works on NVIDIA, AMD, and Intel GPUs).
      if (std::filesystem::exists(kitFg / L"amd_fidelityfx_loader_dx12.dll")) {
         InteropPresenter presenter;
         std::string err;
         const bool ok = presenter.initialize(device.Get(), context.Get(), window, 640, 360, &err,
            FrameGenMode::Fsr31, kitFg);
         require(ok, "presenter initialize with staged FSR 3.1 dir failed");
         std::printf("LIVE_FSR31 backend=%s fallback=%s\n",
            presenter.backend_name(), presenter.frame_gen_fallback_reason().c_str());
         std::fflush(stdout);
         require(std::string(presenter.backend_name()) == "fsr-3.1", "expected fsr-3.1 backend");

         CameraHistory history;
         for (int i = 0; i < 8; ++i) {
            InteropPresenter::SlotView view{};
            require(presenter.begin_frame(view), "FSR begin_frame failed");
            const float colour[4] = {0.1f * static_cast<float>(i % 5), 0.3f, 0.5f, 1.0f};
            const float ui[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            const float mv[4] = {0.002f, 0.0f, 0.0f, 0.0f};
            const float depth[4] = {0.25f, 0.0f, 0.0f, 0.0f};
            context->ClearRenderTargetView(view.colourRtv, colour);
            context->ClearRenderTargetView(view.uiRtv, ui);
            context->ClearRenderTargetView(view.mvRtv, mv);
            context->ClearRenderTargetView(view.depthRtv, depth);

            const CameraInput cam = make_camera(static_cast<float>(i) * 0.2f, 5.0f, 20.0f,
               static_cast<float>(i) * 0.01f);
            const MotionVectorFrame mvf = history.update(cam, true, static_cast<std::uint64_t>(i + 1),
               static_cast<std::uint64_t>((i + 1) * 16), true);

            InteropPresenter::PresentParams params{};
            params.waitForRefresh = false;
            params.newColour = true;
            params.reset = mvf.reset;
            params.hasDepth = mvf.has_depth;
            params.dlaaEnabled = true;
            params.mvFrame = &mvf;
            params.currentCamera = &history.current();
            params.previousCamera = &history.previous();
            params.hasPreviousCamera = mvf.previous_valid;
            require(SUCCEEDED(presenter.present(params)), "present with FSR 3.1 failed");
         }
         require(presenter.resize(800, 450), "resize with FSR 3.1 failed");
         history.note_resize();
         for (int i = 0; i < 3; ++i) {
            InteropPresenter::SlotView view{};
            require(presenter.begin_frame(view), "FSR begin_frame after resize failed");
            const float colour[4] = {0.2f, 0.4f, 0.6f, 1.0f};
            const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            context->ClearRenderTargetView(view.colourRtv, colour);
            context->ClearRenderTargetView(view.uiRtv, zero);
            context->ClearRenderTargetView(view.mvRtv, zero);
            context->ClearRenderTargetView(view.depthRtv, zero);
            const CameraInput cam = make_camera(2.0f + static_cast<float>(i) * 0.2f, 5.0f, 20.0f);
            const MotionVectorFrame mvf = history.update(cam, true, static_cast<std::uint64_t>(20 + i),
               static_cast<std::uint64_t>((20 + i) * 16), true);
            InteropPresenter::PresentParams params{};
            params.newColour = true;
            params.reset = mvf.reset;
            params.hasDepth = mvf.has_depth;
            params.dlaaEnabled = true;
            params.mvFrame = &mvf;
            params.currentCamera = &history.current();
            params.previousCamera = &history.previous();
            params.hasPreviousCamera = mvf.previous_valid;
            require(SUCCEEDED(presenter.present(params)), "FSR present after resize failed");
         }
         if (presenter.dlaa_supported()) {
            InteropPresenter::StandaloneDlaaView uView{};
            require(presenter.begin_standalone_dlaa(uView), "FSR begin_standalone_dlaa failed");
            const float c[4] = {0.3f, 0.5f, 0.7f, 1.0f};
            const float z[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            const float d[4] = {0.25f, 0.0f, 0.0f, 0.0f};
            context->ClearRenderTargetView(uView.colourRtv, c);
            context->ClearRenderTargetView(uView.mvRtv, z);
            context->ClearRenderTargetView(uView.depthRtv, d);
            const CameraInput uCam = make_camera(3.0f, 5.0f, 20.0f);
            const MotionVectorFrame uMvf = history.update(uCam, true, 99, 1600, true);
            InteropPresenter::PresentParams uParams{};
            uParams.newColour = true;
            uParams.reset = uMvf.reset;
            uParams.hasDepth = uMvf.has_depth;
            uParams.dlaaEnabled = true;
            uParams.mvFrame = &uMvf;
            uParams.currentCamera = &history.current();
            uParams.previousCamera = &history.previous();
            uParams.hasPreviousCamera = uMvf.previous_valid;
            require(presenter.finish_standalone_dlaa(uParams), "FSR finish_standalone_dlaa failed");
            std::printf("  standalone Under-UI FSR Native AA passed\n");
            std::fflush(stdout);
         }
         const FrameGenTelemetry t = presenter.frame_gen_telemetry();
         std::printf("LIVE_FSR31_STATS backend=%s active=%u max_gen=%u nativeaa=%u/%u real=%llu presented=%llu generated=%llu status=0x%x\n",
            t.backendName, t.active ? 1u : 0u, t.maxFramesToGenerate,
            t.dlaaActiveThisFrame ? 1u : 0u, t.dlaaSupported ? 1u : 0u,
            static_cast<unsigned long long>(t.realFrames),
            static_cast<unsigned long long>(t.presentedFrames),
            static_cast<unsigned long long>(t.generatedFrames),
            t.lastStatus);
         if (std::filesystem::exists(kitFg / L"amd_fidelityfx_upscaler_dx12.dll")) {
            require(t.dlaaSupported, "expected FSR Native AA supported when amd_fidelityfx_upscaler_dx12.dll is staged");
            require(t.dlaaActiveThisFrame, "expected FSR Native AA active on evaluated frame");
         }
         std::fflush(stdout);
         require(t.lastStatus == 0, "FSR 3.1 reported non-zero error status");
         presenter.shutdown();
         std::printf("  FSR 3.1 shutdown complete\n");
         std::fflush(stdout);
      }
   }

   DestroyWindow(window);
}

}  // namespace

int main()
{
   try {
      test_mode_parsing();
      test_streamline_constants();
      test_dlssg_focus_patch_pattern();
      test_nvngx_mfg_patch_pattern();
      test_fallback_and_live_dlssg();
      std::printf("framegen backend test passed\n");
      return 0;
   } catch (const std::exception &e) {
      std::fprintf(stderr, "framegen backend test failed: %s\n", e.what());
      return 1;
   }
}

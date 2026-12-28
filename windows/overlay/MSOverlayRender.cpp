#include "MSOverlayRender.h"
#include "MSInteropPresenter.h"

#include <d3dcompiler.h>
#include <dwmapi.h>
#include <algorithm>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <dxgi1_4.h>

namespace prismshade::windows {

static DXGI_FORMAT color_format(TextureFormat format)
{
   switch (format) {
      case TextureFormat::Rgba8: return DXGI_FORMAT_R8G8B8A8_UNORM;
      case TextureFormat::Bgra8: return DXGI_FORMAT_B8G8R8A8_UNORM;
      // The client's own frame target on the current build is 10-bit.
      case TextureFormat::Rgb10a2: return DXGI_FORMAT_R10G10B10A2_UNORM;
      default: return DXGI_FORMAT_UNKNOWN;
   }
}

namespace {
OverlayRender *gLive = nullptr;

// Camera reprojection into screen-space motion vectors (slice 2).
// Convention: prevUV - currUV in D3D UV space (+X right, +Y down), matching
// MSMotionVectors.h's CPU mirror. Depth is reversed-Z infinite far (near = 1,
// sky = 0); sky unprojects the far ray at ndc.z = 0 through the current
// inverse view-projection and reprojects the resulting direction with the
// previous view-projection (no translation). Camera-only vectors cover static
// geometry and camera turns; moving objects rely on the backend's optical flow.
const char *kMotionVectorSource = R"(
Texture2D<float> depthTexture : register(t0);
cbuffer MotionVectors : register(b0) {
   // Pre-multiplied row-major matrices computed once on CPU per frame:
   //   reproj = previousVP * currentInvVP (geometry reprojection)
   //   sky    = previousVP_noTrans * currentInvVP (infinite-far sky ray)
   //   currentInv3 = row 3 of currentInvVP (homogeneous w range check)
   float4 reproj0;
   float4 reproj1;
   float4 reproj2;
   float4 reproj3;
   float4 sky0;
   float4 sky1;
   float4 sky2;
   float4 sky3;
   float4 currentInv3;
   // x = width, y = height, z = has paired depth, w = camera reset.
   float4 params;
   // x = depthW, y = depthH, z = 1/width, w = 1/height (eliminates per-pixel GetDimensions).
   float4 depthParams;
};
struct V { float4 position : SV_Position; };
V vs(uint id : SV_VertexID) {
   V output;
   float2 uv = float2((id << 1) & 2, id & 2);
   output.position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
   return output;
}
struct P { float2 motion : SV_Target0; float depth : SV_Target1; };
// Explicit row dot-products: no reliance on HLSL float4x4 constructor packing
// or mul() order. Rows are the CPU row-major matrix rows (column-vector math).
float4 mul_rows(float4 r0, float4 r1, float4 r2, float4 r3, float4 v) {
   return float4(dot(r0, v), dot(r1, v), dot(r2, v), dot(r3, v));
}
P ps(V input) {
   P output;
   int2 pixel = int2(input.position.xy);
   float2 uv = (float2(pixel) + 0.5) * depthParams.zw;
   int2 depthPixel;
   if (depthParams.x == params.x && depthParams.y == params.y) {
      depthPixel = pixel;
   } else {
      depthPixel = clamp(int2(uv * depthParams.xy), int2(0, 0),
         int2(max(1, (int)depthParams.x) - 1, max(1, (int)depthParams.y) - 1));
   }
   float depth = params.z > 0.5 ? depthTexture.Load(int3(depthPixel, 0)) : 0.0;
   if (!(depth == depth) || abs(depth) > 1000.0) depth = 0.0;
   output.depth = depth;
   output.motion = float2(0, 0);
   if (params.w > 0.5 || params.z < 0.5) return output;
   float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
   float4 prevClip;
   if (depth <= 1e-6) {
      prevClip = mul_rows(sky0, sky1, sky2, sky3, float4(ndc, 0.0, 1.0));
      if (!(prevClip.w > 1e-6)) return output;
   } else {
      float4 clipIn = float4(ndc, depth, 1.0);
      float hw = dot(currentInv3, clipIn);
      if (!(hw > 1e-6) || !(hw < 1e6)) return output;
      prevClip = mul_rows(reproj0, reproj1, reproj2, reproj3, clipIn);
      if (!(prevClip.w > 1e-6 * hw)) return output;
   }
   float2 prevNdc = prevClip.xy / prevClip.w;
   float2 prevUv = float2(prevNdc.x * 0.5 + 0.5, 0.5 - prevNdc.y * 0.5);
   float2 motion = prevUv - uv;
   // Reject non-finite reprojections and extreme near-plane/grazing jumps:
   // valid single-frame camera motion never exceeds ~1 screen width, whereas
   // tiny prevClip.w values near edges would otherwise clamp to huge vectors
   // and shake/warp the edges of the overlay in DLSS-G / FSR 3.1 / DLAA.
   if (!(motion.x == motion.x) || !(motion.y == motion.y)
       || abs(motion.x) > 1.5 || abs(motion.y) > 1.5) return output;
   output.motion = clamp(motion, float2(-1.0, -1.0), float2(1.0, 1.0));
   return output;
}
)";

void fill_mv_constants(float out[44], const MotionVectorFrame &frame,
   UINT width, UINT height, UINT depthWidth, UINT depthHeight)
{
   const float *c = frame.current_inv_view_proj;
   const float *p = frame.previous_view_proj;
   // reproj = previousVP * currentInvVP
   for (int r = 0; r < 4; ++r) {
      for (int col = 0; col < 4; ++col) {
         out[r * 4 + col] =
            p[r * 4 + 0] * c[0 * 4 + col] +
            p[r * 4 + 1] * c[1 * 4 + col] +
            p[r * 4 + 2] * c[2 * 4 + col] +
            p[r * 4 + 3] * c[3 * 4 + col];
         // sky = previousVP(col3=0) * currentInvVP
         out[16 + r * 4 + col] =
            p[r * 4 + 0] * c[0 * 4 + col] +
            p[r * 4 + 1] * c[1 * 4 + col] +
            p[r * 4 + 2] * c[2 * 4 + col];
      }
   }
   out[32] = c[12];
   out[33] = c[13];
   out[34] = c[14];
   out[35] = c[15];
   out[36] = static_cast<float>(width);
   out[37] = static_cast<float>(height);
   out[38] = frame.has_depth ? 1.0f : 0.0f;
   out[39] = frame.reset ? 1.0f : 0.0f;
   out[40] = static_cast<float>(depthWidth > 0 ? depthWidth : width);
   out[41] = static_cast<float>(depthHeight > 0 ? depthHeight : height);
   out[42] = width > 0 ? (1.0f / static_cast<float>(width)) : 0.0f;
   out[43] = height > 0 ? (1.0f / static_cast<float>(height)) : 0.0f;
}

double qpc_frequency()
{
   static const double frequency = [] {
      LARGE_INTEGER value{};
      QueryPerformanceFrequency(&value);
      return static_cast<double>(value.QuadPart != 0 ? value.QuadPart : 1);
   }();
   return frequency;
}

// A keyed-mutex key held for the length of a copy.  Releases on every exit,
// including a throw from the D3D calls between acquire and release.
class KeyedMutexKey {
public:
   KeyedMutexKey() = default;
   ~KeyedMutexKey() { reset(); }
   KeyedMutexKey(const KeyedMutexKey &) = delete;
   KeyedMutexKey &operator=(const KeyedMutexKey &) = delete;
   // WAIT_ABANDONED still means the key is owned: the previous owner died
   // holding it, so the surface is static and this takes it and gives it back.
   bool acquire(IDXGIKeyedMutex *mutex, std::uint64_t key, DWORD milliseconds)
   {
      if (mutex == nullptr) return false;
      const HRESULT result = mutex->AcquireSync(key, milliseconds);
      if (result != S_OK && result != WAIT_ABANDONED) return false;
      mutex_ = mutex;
      return true;
   }
   void reset()
   {
      if (mutex_ != nullptr) {
         mutex_->ReleaseSync(0);
         mutex_ = nullptr;
      }
   }
private:
   IDXGIKeyedMutex *mutex_ = nullptr;
};
}

OverlayRender::OverlayRender() = default;

OverlayRender::~OverlayRender()
{
   if (gLive == this) gLive = nullptr;
   output_.Reset();
   interopColourTex_.Reset();
   uiTargetView_.Reset();
   uiTarget_.Reset();
   mvTargetView_.Reset();
   depthTargetView_.Reset();
   clear_cached_scene_views();
   release_under_ui_mv_targets();
   reset_perf_half_targets();
   interopPending_ = false;
   if (presenter_) presenter_->shutdown();
   presenter_.reset();
   // The addon is unloaded with the engine; never keep pointers into it or into
   // an engine instance that has been shut down across a renderer recreate.
   drawFrame_ = nullptr;
   drawFrameTo_ = nullptr;
   usesDepth_ = nullptr;
   underUi_ = false;
   drawMenu_ = nullptr;
   menuHasContent_ = nullptr;
   releaseTargets_ = nullptr;
   release_held_colour();
   // A held ring slot would stay locked for the client after this renderer is
   // gone, and the key objects are about to be dropped.
   release_ring_color();
   if (ring_ != nullptr) {
      UnmapViewOfFile(ring_);
      ring_ = nullptr;
   }
   if (ringSection_ != nullptr) {
      CloseHandle(ringSection_);
      ringSection_ = nullptr;
   }
}

ID3D11ShaderResourceView *overlay_depth_shader_view()
{
   if (gLive == nullptr) return nullptr;
   return gLive->depth_shader_view();
}

// PrismShade is loaded into this process, so its add-on can resolve this export and
// bind the depth the overlay just wrote to the DEPTH semantic.
extern "C" __declspec(dllexport) void *PrismShadeOverlayDepthView()
{
   return overlay_depth_shader_view();
}

// Whether that view is the client's own shared surface rather than a reconstructed
// fallback. The add-on binds it first when it is: PrismShade's generic depth can hold a
// copy from before the overlay withheld the attachment, which reads as no depth.
extern "C" __declspec(dllexport) int PrismShadeOverlayDepthShared()
{
   // The contract is whether the view is the client's own shared surface, so
   // ask about that surface and not about any depth view existing.
   return gLive != nullptr && gLive->shared_depth_live() ? 1 : 0;
}

bool OverlayRender::initialize(HWND window, std::uint64_t adapter, bool allowInterop,
   FrameGenMode frameGenMode)
{
   Pointer<IDXGIFactory1> factory;
   if (!succeeded(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())))) return false;
   Pointer<IDXGIAdapter1> selected;
   if (adapter != 0) {
      for (UINT index = 0; ; ++index) {
         Pointer<IDXGIAdapter1> candidate;
         if (factory->EnumAdapters1(index, candidate.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
         if (!candidate) return false;
         DXGI_ADAPTER_DESC1 description{};
         if (!succeeded(candidate->GetDesc1(&description))) continue;
         std::uint64_t luid = 0;
         std::memcpy(&luid, &description.AdapterLuid, sizeof(luid));
         if (luid == adapter) { selected = candidate; break; }
      }
      if (!selected) {
         Pointer<IDXGIFactory4> factory4;
         LUID luid{};
         std::memcpy(&luid, &adapter, sizeof(luid));
         if (!succeeded(factory.As(&factory4))
            || !succeeded(factory4->EnumAdapterByLuid(luid, IID_PPV_ARGS(selected.GetAddressOf())))) return false;
      }
   }
   // Window capture passes no adapter, and D3D11CreateDevice(nullptr) takes the
   // first one - on a hybrid laptop that is the integrated GPU, so the whole
   // overlay and every PrismShade effect ran on the iGPU while the game rendered on
   // the discrete card.  A 4060 machine reported 2 FPS for exactly that.  The
   // adapter with the most dedicated memory is the discrete one on every laptop
   // this ships to.
   if (!selected) {
      SIZE_T bestMemory = 0;
      for (UINT index = 0; ; ++index) {
         Pointer<IDXGIAdapter1> candidate;
         if (factory->EnumAdapters1(index, candidate.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
         if (!candidate) break;
         DXGI_ADAPTER_DESC1 description{};
         if (!succeeded(candidate->GetDesc1(&description))) continue;
         if ((description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) continue;
         if (description.DedicatedVideoMemory > bestMemory) {
            bestMemory = description.DedicatedVideoMemory;
            selected = candidate;
         }
      }
   }
   const auto driver = selected ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
   if (!succeeded(D3D11CreateDevice(selected.Get(), driver, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
      nullptr, 0, D3D11_SDK_VERSION, device_.GetAddressOf(), nullptr, context_.GetAddressOf()))) return false;
   // DXGI otherwise lets three frames queue ahead of the display, and each
   // queued frame is one more frame between the game and the screen.
   Pointer<IDXGIDevice1> queue;
   frameLatencyLimited_ = SUCCEEDED(device_.As(&queue)) && SUCCEEDED(queue->SetMaximumFrameLatency(2));
   // Slice 1 bridge: a companion D3D12 device presents the same frame through a
   // flip-model swapchain. The window is already non-layered when the host asks
   // for it. Any failure leaves swap_ null here and the D3D11 bitblt path below
   // takes over untouched.
   if (allowInterop) {
      auto presenter = std::make_unique<InteropPresenter>();
      if (presenter->initialize(device_.Get(), context_.Get(), window, width_, height_,
             &bridgeError_, frameGenMode)) {
         presenter->set_mv_debug(mvDebug_);
         presenter_ = std::move(presenter);
      } else {
         bridgeError_ = presenter->error();
      }
   }
   Pointer<IDXGIFactory2> factory2;
   if (!succeeded(factory.As(&factory2))) return false;
   if (!interop_active()) {
      DXGI_SWAP_CHAIN_DESC1 description{};
      description.Width = width_;
      description.Height = height_;
      description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      description.SampleDesc.Count = 1;
      description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
      description.BufferCount = 2;
      // Bitblt on purpose: the flip model measured the same present rate here
      // (82 vs 84) and composed with a half-pixel bilinear blur over the whole
      // picture, which is the softness that reads as low quality.
      description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
      description.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
      // PrismShade needs the HWND to register its settings-menu input handler.
      if (!succeeded(factory2->CreateSwapChainForHwnd(device_.Get(), window, &description, nullptr,
         nullptr, swap_.GetAddressOf()))) return false;
      factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
   }
   const char *source = R"(
Texture2D<float4> scene : register(t0);
Texture2D<float> rawDepth : register(t1);
Texture2D<float4> previous : register(t2);
SamplerState linearSampler : register(s0);
SamplerState pointSampler : register(s1);
cbuffer Screen : register(b0) {
   float2 screenSize;
   float2 sharpen;
   float2 inverseTexel;
   // blend.x is the cross-fade amount; blend.y samples the depth attachment.
   float2 blend;
   // Sub-rect of the depth texture the 3D scene was rendered into, normalised:
   // under dynamic resolution the scene sits in the top-left corner of a
   // full-size target and is upscaled when compositing.
   float4 depthRect;
   // Exact dimensions of rawDepth (xy = width, height; zw = 1/width, 1/height)
   // for edge-aware planar depth upsampling without per-pixel GetDimensions().
   float4 depthTexel;
};
struct V { float4 position : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint index : SV_VertexID) {
   V output;
   output.uv = float2((index << 1) & 2, index & 2);
   output.position = float4(output.uv * float2(2, -2) + float2(-1, 1), 0, 1);
   return output;
}
#if defined(DEPTH_ONLY) || (!defined(FINAL_PASS) && !defined(DEPTH_POINT))
// Discontinuity-safe planar bilinear depth upsampling for reversed-Z depth.
// In perspective projection, reversed-Z depth (near / z) is mathematically
// linear in screen space across any flat plane or triangle. Nearest-neighbor
// upsampling under Roblox <8 graphics quality DRS repeats every Nth row/column
// (e.g. every 11th row at ~91% scale), snapping SSR/MXAO reconstructed normals
// toward +Z and producing periodic horizontal/vertical stripes. Checking
// 2nd-derivative planar continuity keeps continuous surfaces (including grazing
// floors right up to the horizon) exact bilinear while isolating true silhouette
// edges and sky boundaries with zero halos.
float sample_depth_edge_aware(float2 depthUv) {
   if (depthTexel.x < 1.0 || depthTexel.y < 1.0) {
      return rawDepth.Sample(pointSampler, depthUv);
   }
   int2 texDims = int2(depthTexel.xy);
   int2 rectMin = clamp(int2(floor(depthRect.xy * depthTexel.xy + 0.5)),
      int2(0, 0), texDims - int2(1, 1));
   int2 rectMax = clamp(int2(floor((depthRect.xy + depthRect.zw) * depthTexel.xy + 0.5)) - int2(1, 1),
      rectMin, texDims - int2(1, 1));

   float2 srcPos = depthUv * depthTexel.xy - 0.5;
   int2 i0 = int2(floor(srcPos));
   float2 f = frac(srcPos);

   int2 p00 = clamp(i0,               rectMin, rectMax);
   int2 p10 = clamp(i0 + int2(1, 0),  rectMin, rectMax);
   int2 p01 = clamp(i0 + int2(0, 1),  rectMin, rectMax);
   int2 p11 = clamp(i0 + int2(1, 1),  rectMin, rectMax);

   float d00 = rawDepth.Load(int3(p00, 0));
   float d10 = rawDepth.Load(int3(p10, 0));
   float d01 = rawDepth.Load(int3(p01, 0));
   float d11 = rawDepth.Load(int3(p11, 0));

   float dMin = min(min(d00, d10), min(d01, d11));
   float dMax = max(max(d00, d10), max(d01, d11));

   // Fast path (~95% of pixels): non-sky continuous surface within 12% depth.
   if (dMin > 1e-6 && (dMax - dMin) <= dMax * 0.12) {
      return lerp(lerp(d00, d10, f.x), lerp(d01, d11, f.x), f.y);
   }

   // Grazing-plane continuity check (e.g. distant floor just below the horizon
   // where reversed-Z depth changes smoothly by 15-50% per pixel): verify
   // second-derivative continuity against outer neighbours before rejecting bilinear.
   if (dMin > 1e-6) {
      float dL = rawDepth.Load(int3(clamp(i0 + int2(-1, 0), rectMin, rectMax), 0));
      float dR = rawDepth.Load(int3(clamp(i0 + int2( 2, 0), rectMin, rectMax), 0));
      float dU = rawDepth.Load(int3(clamp(i0 + int2( 0,-1), rectMin, rectMax), 0));
      float dD = rawDepth.Load(int3(clamp(i0 + int2( 0, 2), rectMin, rectMax), 0));
      float dx = abs(d10 - d00);
      float dy = abs(d01 - d00);
      float twist = abs((d00 + d11) - (d10 + d01));
      float maxDx = max(abs(d00 - dL), abs(dR - d10)) * 2.0 + dMax * 0.02;
      float maxDy = max(abs(d00 - dU), abs(dD - d01)) * 2.0 + dMax * 0.02;
      float maxTwist = max(dx, dy) * 0.5 + dMax * 0.02;
      if (dx <= maxDx && dy <= maxDy && twist <= maxTwist) {
         return lerp(lerp(d00, d10, f.x), lerp(d01, d11, f.x), f.y);
      }
   }

   // True silhouette edge or sky boundary: anchor to nearest texel and blend
   // only neighbours on the same surface (zero foreground-to-background halos).
   float dNear = (f.y < 0.5) ? ((f.x < 0.5) ? d00 : d10) : ((f.x < 0.5) ? d01 : d11);
   if (dNear <= 1e-6) return 0.0;

   float tol = dNear * 0.12;
   float w00 = (d00 > 1e-6 && abs(d00 - dNear) <= tol) ? (1.0 - f.x) * (1.0 - f.y) : 0.0;
   float w10 = (d10 > 1e-6 && abs(d10 - dNear) <= tol) ? f.x * (1.0 - f.y) : 0.0;
   float w01 = (d01 > 1e-6 && abs(d01 - dNear) <= tol) ? (1.0 - f.x) * f.y : 0.0;
   float w11 = (d11 > 1e-6 && abs(d11 - dNear) <= tol) ? f.x * f.y : 0.0;
   float wSum = w00 + w10 + w01 + w11;
   return (wSum > 1e-5) ? ((d00 * w00 + d10 * w10 + d01 * w01 + d11 * w11) / wSum) : dNear;
}
#endif
#ifdef DEPTH_ONLY
struct P { float depth : SV_Depth; };
P ps(V input) {
   P output;
   float2 uv = input.position.xy / screenSize;
   float2 depthUv = float2(depthRect.x + uv.x * depthRect.z, depthRect.y + uv.y * depthRect.w);
   output.depth = sample_depth_edge_aware(depthUv);
   return output;
}
#else
#ifdef FINAL_PASS
struct P { float4 color : SV_Target; };
#else
struct P { float4 color : SV_Target; float depth : SV_Depth; };
#endif
#ifdef SCENE_POINT
float3 sceneAt(float2 uv, int2 pixel, int2 limit) {
   return scene.Load(int3(clamp(pixel, int2(0, 0), limit), 0)).rgb;
}
float3 previousAt(float2 uv, int2 pixel, int2 limit) {
   return previous.Load(int3(clamp(pixel, int2(0, 0), limit), 0)).rgb;
}
#else
float3 sceneAt(float2 uv, int2 pixel, int2 limit) {
   return scene.Sample(linearSampler, uv).rgb;
}
float3 previousAt(float2 uv, int2 pixel, int2 limit) {
   return previous.Sample(linearSampler, uv).rgb;
}
#endif
P ps(V input) {
   P output;
   float2 uv = input.position.xy / screenSize;
   const int2 pixel = int2(input.position.xy);
   const int2 limit = int2(screenSize) - int2(1, 1);
   float3 base = sceneAt(uv, pixel, limit);
   // sharpen.x is 1 when the output is larger than the capture: a light unsharp
   // mask over the bilinear upscale. Four extra taps, no extra target, and it puts
   // back the edge definition bilinear alone loses at 1.5x and 2x.
   if (sharpen.x > 0.5) {
      float3 left = sceneAt(uv - float2(inverseTexel.x, 0), pixel + int2(-1, 0), limit);
      float3 right = sceneAt(uv + float2(inverseTexel.x, 0), pixel + int2(1, 0), limit);
      float3 up = sceneAt(uv - float2(0, inverseTexel.y), pixel + int2(0, -1), limit);
      float3 down = sceneAt(uv + float2(0, inverseTexel.y), pixel + int2(0, 1), limit);
      float3 blurred = (left + right + up + down) * 0.25;
      base = saturate(base + (base - blurred) * 0.6);
   }
   // Downscale: four taps averaged, which is the cheap box filter. A single
   // bilinear tap on a shrinking image is how supersampling turns into aliasing.
   // Mutually exclusive with the upscale sharpen: downscale is box only,
   // upscale is unsharp only.
   else if (sharpen.y > 0.5) {
      float3 a = sceneAt(uv + float2(-inverseTexel.x, -inverseTexel.y) * 0.5, pixel, limit);
      float3 b = sceneAt(uv + float2(inverseTexel.x, -inverseTexel.y) * 0.5, pixel, limit);
      float3 c = sceneAt(uv + float2(-inverseTexel.x, inverseTexel.y) * 0.5, pixel, limit);
      float3 d = sceneAt(uv + float2(inverseTexel.x, inverseTexel.y) * 0.5, pixel, limit);
      base = (a + b + c + d) * 0.25;
   }
   output.color = float4(base, 1);
   // Skip the depth fetch when the attachment keeps its existing depth (no
   // binding, a copied depth, or the interpolated present whose SV_Depth is
   // masked).  Full-size 1:1 depth uses a direct texel load; scaling and
   // sub-rect depth keep the linear sampler.
#ifndef FINAL_PASS
#ifdef DEPTH_POINT
   output.depth = blend.y > 0.5 ? rawDepth.Load(int3(clamp(pixel, int2(0, 0), limit), 0)) : 0.0;
#else
   float2 depthUv = float2(depthRect.x + uv.x * depthRect.z, depthRect.y + uv.y * depthRect.w);
   output.depth = blend.y > 0.5 ? sample_depth_edge_aware(depthUv) : 0.0;
#endif
#endif
   // Interpolated present: the previous captured frame blended under this one.
   // A cross-fade, not motion compensation - it smooths panning and shows a
   // double image on anything fast, which is the quality gate this has to pass.
   if (blend.x > 0.001) {
      float3 earlier = previousAt(uv, pixel, limit);
      output.color.rgb = lerp(base, earlier, blend.x);
   }
   return output;
}
#endif)";
   Pointer<ID3DBlob> vertexCode;
   Pointer<ID3DBlob> pixelCode;
   Pointer<ID3DBlob> pixelPointCode;
   Pointer<ID3DBlob> pixelPointDepthCode;
   Pointer<ID3DBlob> pixelFinalCode;
   Pointer<ID3DBlob> pixelDepthOnlyCode;
   Pointer<ID3DBlob> mvPixelCode;
   Pointer<ID3DBlob> errors;
   const D3D_SHADER_MACRO pointMacros[] = {{"SCENE_POINT", "1"}, {nullptr, nullptr}};
   const D3D_SHADER_MACRO pointDepthMacros[] = {
      {"SCENE_POINT", "1"}, {"DEPTH_POINT", "1"}, {nullptr, nullptr}};
   const D3D_SHADER_MACRO finalMacros[] = {
      {"SCENE_POINT", "1"}, {"FINAL_PASS", "1"}, {nullptr, nullptr}};
   const D3D_SHADER_MACRO depthOnlyMacros[] = {
      {"DEPTH_ONLY", "1"}, {nullptr, nullptr}};
   constexpr UINT kCompileFlags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
   if (!succeeded(D3DCompile(source, std::strlen(source), "PrismShade overlay", nullptr, nullptr, "vs", "vs_5_0",
      kCompileFlags, 0, vertexCode.GetAddressOf(), errors.GetAddressOf()))
      || !succeeded(D3DCompile(source, std::strlen(source), "PrismShade overlay", nullptr, nullptr, "ps", "ps_5_0",
         kCompileFlags, 0, pixelCode.GetAddressOf(), errors.ReleaseAndGetAddressOf()))
      || !succeeded(D3DCompile(source, std::strlen(source), "PrismShade overlay", pointMacros, nullptr, "ps", "ps_5_0",
         kCompileFlags, 0, pixelPointCode.GetAddressOf(), errors.ReleaseAndGetAddressOf()))
      || !succeeded(D3DCompile(source, std::strlen(source), "PrismShade overlay", pointDepthMacros, nullptr, "ps", "ps_5_0",
         kCompileFlags, 0, pixelPointDepthCode.GetAddressOf(), errors.ReleaseAndGetAddressOf()))
      || !succeeded(D3DCompile(source, std::strlen(source), "PrismShade overlay", finalMacros, nullptr, "ps", "ps_5_0",
         kCompileFlags, 0, pixelFinalCode.GetAddressOf(), errors.ReleaseAndGetAddressOf()))
      || !succeeded(D3DCompile(source, std::strlen(source), "PrismShade overlay", depthOnlyMacros, nullptr, "ps", "ps_5_0",
         kCompileFlags, 0, pixelDepthOnlyCode.GetAddressOf(), errors.ReleaseAndGetAddressOf()))
      || !succeeded(D3DCompile(kMotionVectorSource, std::strlen(kMotionVectorSource), "PrismShade motion vectors",
         nullptr, nullptr, "ps", "ps_5_0", kCompileFlags, 0,
         mvPixelCode.GetAddressOf(), errors.ReleaseAndGetAddressOf()))) return false;
   if (!succeeded(device_->CreateVertexShader(vertexCode->GetBufferPointer(), vertexCode->GetBufferSize(), nullptr, vertex_.GetAddressOf()))
      || !succeeded(device_->CreatePixelShader(pixelCode->GetBufferPointer(), pixelCode->GetBufferSize(), nullptr, pixel_.GetAddressOf()))
      || !succeeded(device_->CreatePixelShader(pixelPointCode->GetBufferPointer(), pixelPointCode->GetBufferSize(), nullptr, pixelPoint_.GetAddressOf()))
      || !succeeded(device_->CreatePixelShader(pixelPointDepthCode->GetBufferPointer(), pixelPointDepthCode->GetBufferSize(), nullptr, pixelPointDepth_.GetAddressOf()))
      || !succeeded(device_->CreatePixelShader(pixelFinalCode->GetBufferPointer(), pixelFinalCode->GetBufferSize(), nullptr, pixelFinal_.GetAddressOf()))
      || !succeeded(device_->CreatePixelShader(pixelDepthOnlyCode->GetBufferPointer(), pixelDepthOnlyCode->GetBufferSize(), nullptr, pixelDepthOnly_.GetAddressOf()))
      || !succeeded(device_->CreatePixelShader(mvPixelCode->GetBufferPointer(), mvPixelCode->GetBufferSize(), nullptr, mvPixel_.GetAddressOf()))) return false;
   D3D11_SAMPLER_DESC sampler{};
   sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
   sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
   sampler.MaxLOD = D3D11_FLOAT32_MAX;
   if (!succeeded(device_->CreateSamplerState(&sampler, sampler_.GetAddressOf()))) return false;
   sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
   if (!succeeded(device_->CreateSamplerState(&sampler, pointSampler_.GetAddressOf()))) return false;
   D3D11_BUFFER_DESC screen{};
   screen.ByteWidth = sizeof(float) * 16;
   screen.Usage = D3D11_USAGE_DYNAMIC;
   screen.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
   screen.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
   if (!succeeded(device_->CreateBuffer(&screen, nullptr, screenBuffer_.GetAddressOf()))) return false;
   D3D11_BUFFER_DESC motion{};
   motion.ByteWidth = sizeof(float) * 44;  // reproj(16) + sky(16) + currentInv3(4) + params(4) + depthParams(4)
   motion.Usage = D3D11_USAGE_DYNAMIC;
   motion.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
   motion.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
   if (!succeeded(device_->CreateBuffer(&motion, nullptr, mvBuffer_.GetAddressOf()))) return false;
   D3D11_DEPTH_STENCIL_DESC depth{};
   depth.DepthEnable = TRUE;
   depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
   depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
   if (!succeeded(device_->CreateDepthStencilState(&depth, depthState_.GetAddressOf()))) return false;
   depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
   if (!succeeded(device_->CreateDepthStencilState(&depth, depthKeepState_.GetAddressOf()))) return false;
   depth.DepthEnable = FALSE;
   if (!succeeded(device_->CreateDepthStencilState(&depth, depthOffState_.GetAddressOf()))) return false;
   gLive = this;
   return resize(width_, height_);
}

bool OverlayRender::interop_active() const
{
   return presenter_ && presenter_->active();
}

const char *OverlayRender::presenter_backend() const
{
   return interop_active() ? presenter_->backend_name() : "d3d11-bitblt";
}

const char *OverlayRender::bridge_error() const
{
   return bridgeError_.c_str();
}

FrameGenTelemetry OverlayRender::frame_gen_telemetry() const
{
   if (interop_active()) return presenter_->frame_gen_telemetry();
   return FrameGenTelemetry{};
}

const char *OverlayRender::frame_gen_fallback_reason() const
{
   if (interop_active()) return presenter_->frame_gen_fallback_reason().c_str();
   return "";
}

void OverlayRender::set_mv_debug(bool enabled)
{
   mvDebug_ = enabled;
   if (presenter_) presenter_->set_mv_debug(enabled);
}

void OverlayRender::set_camera(const float world_to_view[12], float projection_x,
   float projection_y, float near_plane, float vertical_fov_radians, float aspect, bool valid)
{
   cameraInput_ = CameraInput{};
   cameraInput_.valid = valid && world_to_view != nullptr;
   if (cameraInput_.valid) {
      std::memcpy(cameraInput_.world_to_view, world_to_view, sizeof(cameraInput_.world_to_view));
   }
   cameraInput_.projection_x = projection_x;
   cameraInput_.projection_y = projection_y;
   cameraInput_.near_plane = near_plane;
   cameraInput_.vertical_fov_radians = vertical_fov_radians;
   cameraInput_.aspect = aspect;
}

void OverlayRender::begin_interop_frame()
{
   if (!interop_active() || interopPending_) return;
   InteropPresenter::SlotView view{};
   if (!presenter_->begin_frame(view)) {
      lastResult_ = E_FAIL;
      return;
   }
   interopColourTex_ = view.colour;
   output_ = view.colourRtv;
   uiTarget_ = view.ui;
   uiTargetView_ = view.uiRtv;
   mvTargetView_ = view.mvRtv;
   depthTargetView_ = view.depthRtv;
   interopPending_ = true;
}

void OverlayRender::render_motion_vectors()
{
   if (!interop_active() || !motionVectorsEnabled_) return;
   if (!mvTargetView_ || !depthTargetView_) return;
   const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
   if (mvPixel_ == nullptr || mvBuffer_ == nullptr || outputDepthSrv_ == nullptr || vertex_ == nullptr) {
      context_->ClearRenderTargetView(mvTargetView_.Get(), zero);
      context_->ClearRenderTargetView(depthTargetView_.Get(), zero);
      return;
   }
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context_->Map(mvBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
   float values[44]{};
   fill_mv_constants(values, mvFrame_, width_, height_, width_, height_);
   std::memcpy(mapped.pData, values, sizeof(values));
   context_->Unmap(mvBuffer_.Get(), 0);

   ID3D11RenderTargetView *targets[2] = {mvTargetView_.Get(), depthTargetView_.Get()};
   context_->OMSetRenderTargets(2, targets, nullptr);
   context_->OMSetDepthStencilState(depthOffState_.Get(), 0);
   context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
   context_->RSSetState(nullptr);
   context_->IASetInputLayout(nullptr);
   context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context_->GSSetShader(nullptr, nullptr, 0);
   context_->HSSetShader(nullptr, nullptr, 0);
   context_->DSSetShader(nullptr, nullptr, 0);
   context_->CSSetShader(nullptr, nullptr, 0);
   context_->VSSetShader(vertex_.Get(), nullptr, 0);
   context_->PSSetShader(mvPixel_.Get(), nullptr, 0);
   ID3D11ShaderResourceView *depthSrv = outputDepthSrv_.Get();
   context_->PSSetShaderResources(0, 1, &depthSrv);
   ID3D11Buffer *constant = mvBuffer_.Get();
   context_->PSSetConstantBuffers(0, 1, &constant);
   const D3D11_VIEWPORT full{0.0f, 0.0f, static_cast<FLOAT>(width_), static_cast<FLOAT>(height_), 0.0f, 1.0f};
   context_->RSSetViewports(1, &full);
   context_->Draw(3, 0);
   ID3D11RenderTargetView *none[2] = {nullptr, nullptr};
   context_->OMSetRenderTargets(2, none, nullptr);
   ID3D11ShaderResourceView *noResource = nullptr;
   context_->PSSetShaderResources(0, 1, &noResource);
}

void OverlayRender::draw_menu_to_ui()
{
   lastUiHasContent_ = false;
   if (!interop_active() || !uiTargetView_ || !uiTarget_) return;
   if (drawMenu_ == nullptr) return;
   // Track per-slot cleanliness across all interop ring slots: once a slot
   // has been cleared and no ImGui vertices are drawn, skip both the 8.3 MB
   // clear here and the 8.3 MB UI read in D3D12 composite (16.6 MB/frame saved).
   const int slot = presenter_ ? presenter_->current_slot() : -1;
   static_assert(kUiSlotCapacity >= InteropPresenter::kSlots,
      "uiSlotClean_ capacity must cover all InteropPresenter ring slots");
   constexpr int kUiSlots = static_cast<int>(InteropPresenter::kSlots);
   const bool alreadyClean = (slot >= 0 && slot < kUiSlots) && uiSlotClean_[slot];
   if (!alreadyClean) {
      const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
      context_->ClearRenderTargetView(uiTargetView_.Get(), clear);
   }
   try {
      drawMenu_(uiTarget_.Get());
   } catch (...) {
   }
   const bool hasContent = (menuHasContent_ == nullptr) || (menuHasContent_() != 0);
   lastUiHasContent_ = hasContent;
   if (slot >= 0 && slot < kUiSlots) {
      uiSlotClean_[slot] = !hasContent;
   }
}

void OverlayRender::draw_menu()
{
   if (interop_active()) {
      if (interopPending_) draw_menu_to_ui();
      return;
   }
   if (drawMenu_ == nullptr || !swap_ || !device_ || !context_ || !output_) {
      return;
   }
   try {
      Pointer<ID3D11Texture2D> target;
      if (SUCCEEDED(swap_->GetBuffer(0, IID_PPV_ARGS(target.GetAddressOf())))) {
         drawMenu_(target.Get());
      }
   } catch (...) {
   }
}

void OverlayRender::present()
{
   if (interop_active()) {
      if (!interopPending_) return;
      LARGE_INTEGER presentStart{};
      LARGE_INTEGER presentEnd{};
      QueryPerformanceCounter(&presentStart);
      InteropPresenter::PresentParams params{};
      params.waitForRefresh = false;
      params.reset = mvFrame_.reset;
      params.hasDepth = mvFrame_.has_depth;
      params.uiHasContent = lastUiHasContent_;
      lastResult_ = presenter_->present(params);
      QueryPerformanceCounter(&presentEnd);
      presentCallMs_ = static_cast<double>(presentEnd.QuadPart - presentStart.QuadPart) * 1000.0
         / qpc_frequency();
      if (SUCCEEDED(lastResult_)) ++presented_;
      interopPending_ = false;
      return;
   }
   if (!swap_) return;
   try {
      // A menu-only fallback must not wait out a refresh: the next pass draws
      // it again. Drops are counted so a stuck queue stays visible.
      const HRESULT result = swap_->Present(0, DXGI_PRESENT_DO_NOT_WAIT);
      if (SUCCEEDED(result)) ++presented_;
      else if (result == DXGI_ERROR_WAS_STILL_DRAWING) ++droppedPresents_;
   } catch (...) {
   }
}

void OverlayRender::reset_postfx_targets()
{
   for (int index = 0; index < 2; ++index) {
      postFxTargetSrgb_[index].Reset();
      postFxTarget_[index].Reset();
      postFxView_[index].Reset();
      postFxTexture_[index].Reset();
   }
   postFxCurrent_ = 0;
   postFxPreviousValid_ = false;
   postFxReady_ = false;
}

bool OverlayRender::ensure_postfx_targets()
{
   // Interop mode never uses the legacy 2-frame bitblt cross-fade, so 1 target
   // suffices for Over-UI (saving 8.3 MB VRAM at 1080p); legacy frame-gen needs 2.
   const int needed = interop_active() ? 1 : 2;
   if (postFxReady_ && postFxTexture_[0] && (needed == 1 || postFxTexture_[1])) return true;
   UINT targetWidth = 0;
   UINT targetHeight = 0;
   DXGI_FORMAT unorm = DXGI_FORMAT_UNKNOWN;
   DXGI_FORMAT srgb = DXGI_FORMAT_UNKNOWN;
   if (interop_active()) {
      // The bridge ring is fixed to R8G8B8A8_UNORM at the overlay output size.
      targetWidth = width_;
      targetHeight = height_;
      unorm = DXGI_FORMAT_R8G8B8A8_UNORM;
      srgb = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
   } else {
      if (!swap_) return false;
      Pointer<ID3D11Texture2D> backbuffer;
      if (!succeeded(swap_->GetBuffer(0, IID_PPV_ARGS(backbuffer.GetAddressOf())))) return false;
      D3D11_TEXTURE2D_DESC source{};
      backbuffer->GetDesc(&source);
      targetWidth = source.Width;
      targetHeight = source.Height;
      if (source.Format == DXGI_FORMAT_B8G8R8A8_UNORM || source.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
          || source.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS) {
         unorm = DXGI_FORMAT_B8G8R8A8_UNORM;
         srgb = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
      } else if (source.Format == DXGI_FORMAT_R8G8B8A8_UNORM || source.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
          || source.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) {
         unorm = DXGI_FORMAT_R8G8B8A8_UNORM;
         srgb = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
      } else {
         return false;
      }
   }
   D3D11_TEXTURE2D_DESC descriptor{};
   descriptor.Width = targetWidth;
   descriptor.Height = targetHeight;
   descriptor.MipLevels = 1;
   descriptor.ArraySize = 1;
   descriptor.Format = (unorm == DXGI_FORMAT_B8G8R8A8_UNORM)
      ? DXGI_FORMAT_B8G8R8A8_TYPELESS : DXGI_FORMAT_R8G8B8A8_TYPELESS;
   descriptor.SampleDesc.Count = 1;
   descriptor.Usage = D3D11_USAGE_DEFAULT;
   descriptor.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
   descriptor.CPUAccessFlags = 0;
   descriptor.MiscFlags = 0;
   D3D11_SHADER_RESOURCE_VIEW_DESC view{};
   view.Format = unorm;
   view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
   view.Texture2D.MipLevels = 1;
   D3D11_RENDER_TARGET_VIEW_DESC targetFormat{};
   targetFormat.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
   targetFormat.Texture2D.MipSlice = 0;
   for (int index = 0; index < needed; ++index) {
      targetFormat.Format = unorm;
      if (!succeeded(device_->CreateTexture2D(&descriptor, nullptr, postFxTexture_[index].GetAddressOf()))
          || !succeeded(device_->CreateShaderResourceView(postFxTexture_[index].Get(), &view,
                postFxView_[index].GetAddressOf()))
          || !succeeded(device_->CreateRenderTargetView(postFxTexture_[index].Get(), &targetFormat,
                postFxTarget_[index].GetAddressOf()))) {
         reset_postfx_targets();
         return false;
      }
      targetFormat.Format = srgb;
      if (!succeeded(device_->CreateRenderTargetView(postFxTexture_[index].Get(), &targetFormat,
             postFxTargetSrgb_[index].GetAddressOf()))) {
         reset_postfx_targets();
         return false;
      }
   }
   postFxCurrent_ = 0;
   postFxPreviousValid_ = false;
   postFxReady_ = true;
   return true;
}

bool OverlayRender::resize(UINT width, UINT height, UINT renderHeight)
{
   if (width == 0 || height == 0 || width > 16384 || height > 16384) return false;
   // The swap chain stays at the game window's own resolution. Asking for a
   // larger output height switches on the 5-tap sharpening pass at this
   // resolution instead of rendering every PrismShade effect at 1.78x the pixels
   // and stretching the result back down through Present. The window is never
   // larger than the game's client area, so this keeps the final pass and
   // PrismShade at the same size as the source (and as the paired depth target).
   const bool sharpenRequested = renderHeight != 0 && renderHeight <= 16384;
   UINT widthUsed = width;
   UINT heightUsed = height;
   if ((output_ || interop_active()) && outputDepth_ != nullptr
       && widthUsed == width_ && heightUsed == height_) {
      // Documented as the window's client height, so it moves even when the
      // swap chain does not.
      windowHeight_ = height;
      if (sharpenRequested != sharpenOutput_) {
         sharpenOutput_ = sharpenRequested;
         set_source_size(sourceWidth_, sourceHeight_);
      }
      return true;
   }
   if (interop_active() && interopPending_) {
      lastResult_ = E_FAIL;
      return false;
   }
   // A resize invalidates the previous camera/MV frame: the first frame after
   // it must reset history rather than reproject across the size change.
   cameraHistory_.note_resize();
   underUiCameraHistory_.note_resize();
   mvFrame_ = MotionVectorFrame{};
   clear_cached_scene_views();
   release_under_ui_mv_targets();
   reset_perf_half_targets();
   weatherSystem_.invalidate_external_views();
   underUiRayTraceTexture_ = nullptr;
   underUiRayTraceGiTexture_ = nullptr;
   for (bool &clean : uiSlotClean_) clean = false;
   lastUiHasContent_ = false;
   // The host colour ring is independent of the swapchain; do not keep a slot
   // keyed across the presenter drain and ResizeBuffers.
   release_ring_color();
   // The engine runtime and the addon cache views of back-buffer 0; DXGI refuses
   // ResizeBuffers while any of them are alive. Release them before the swap chain.
   if (releaseTargets_ != nullptr) releaseTargets_();
   reset_postfx_targets();
   reset_perf_half_targets();
   context_->OMSetRenderTargets(0, nullptr, nullptr);
   output_.Reset();
   interopColourTex_.Reset();
   uiTargetView_.Reset();
   uiTarget_.Reset();
   mvTargetView_.Reset();
   depthTargetView_.Reset();
   outputDepthSrv_.Reset();
   outputDepthView_.Reset();
   outputDepth_.Reset();
   previousDepth_.Reset();
   previousDepthSrv_.Reset();
   previousDepthValid_ = false;
   controlDepthReadback_.Reset();
   if (interop_active()) {
      if (!presenter_->resize(widthUsed, heightUsed)) {
         bridgeError_ = presenter_->error();
         if (!presenter_->active()) {
            lastResult_ = E_FAIL;
            return false;
         }
         // A transient ResizeBuffers failure (fullscreen transition, a view
         // released one pass late) leaves the presenter alive at its old size.
         // Render there and retry the requested size next pass instead of
         // ending the session and dropping the frame already imported this pass.
         widthUsed = width_;
         heightUsed = height_;
         if (presenter_->width() != width_ || presenter_->height() != height_) {
            lastResult_ = E_FAIL;
            return false;
         }
         lastResult_ = S_OK;
      }
   } else {
      const HRESULT resized = swap_->ResizeBuffers(0, widthUsed, heightUsed, DXGI_FORMAT_UNKNOWN, 0);
      lastResult_ = resized;
      if (FAILED(resized)) {
         // A fullscreen transition, or a view released one pass late, fails this
         // with a transient error.  Only a removed or reset device ends the
         // session: rebuild against the buffers that still exist and retry the
         // requested size on the next pass.
         const HRESULT reason = device_->GetDeviceRemovedReason();
         if (resized == DXGI_ERROR_DEVICE_REMOVED || resized == DXGI_ERROR_DEVICE_RESET
            || reason == DXGI_ERROR_DEVICE_REMOVED || reason == DXGI_ERROR_DEVICE_RESET) return false;
         widthUsed = width_;
         heightUsed = height_;
      }
      Pointer<ID3D11Texture2D> backbuffer;
      if (!succeeded(swap_->GetBuffer(0, IID_PPV_ARGS(backbuffer.GetAddressOf())))
         || !succeeded(device_->CreateRenderTargetView(backbuffer.Get(), nullptr, output_.GetAddressOf()))) return false;
   }
   D3D11_TEXTURE2D_DESC descriptor{};
   descriptor.Width = widthUsed;
   descriptor.Height = heightUsed;
   descriptor.MipLevels = descriptor.ArraySize = descriptor.SampleDesc.Count = 1;
   // Typeless so both the D32_FLOAT depth view and the R32_FLOAT shader view
   // are legal on the same surface; the effects read the resampled output depth.
   descriptor.Format = DXGI_FORMAT_R32_TYPELESS;
   descriptor.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
   if (!succeeded(device_->CreateTexture2D(&descriptor, nullptr, outputDepth_.GetAddressOf()))) return false;
   D3D11_DEPTH_STENCIL_VIEW_DESC depthView{};
   depthView.Format = DXGI_FORMAT_D32_FLOAT;
   depthView.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
   depthView.Texture2D.MipSlice = 0;
   D3D11_SHADER_RESOURCE_VIEW_DESC depthSrv{};
   depthSrv.Format = DXGI_FORMAT_R32_FLOAT;
   depthSrv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
   depthSrv.Texture2D.MipLevels = 1;
   if (!succeeded(device_->CreateDepthStencilView(outputDepth_.Get(), &depthView, outputDepthView_.GetAddressOf()))
      || !succeeded(device_->CreateShaderResourceView(outputDepth_.Get(), &depthSrv, outputDepthSrv_.GetAddressOf()))) return false;
   // previousDepth_ is allocated lazily in draw() only on legacy delayed-capture paths
   // (saves 8.3 MB VRAM at 1080p / 33.2 MB at 4K on every normal client-colour session).
   width_ = widthUsed;
   height_ = heightUsed;
   windowHeight_ = height;
   if (widthUsed == width && heightUsed == height) sharpenOutput_ = sharpenRequested;
   clear_depth_rect();
   set_source_size(sourceWidth_, sourceHeight_);
   return true;
}

bool OverlayRender::import_color(const ColorFrame &color)
{
   const Frame &frame = color.frame;
   ++importCalls_;
   // Client colour is the source: the frame is 1:1 with its depth, and frame
   // generation blends against a private copy of the last frame (no CPU
   // readback, so the client's key is never waited on).
   clientColour_ = true;
   // A stale or invalid frame must still give the key back: the one from the
   // last draw is held here, and the client cannot write that slot without it.
   // Once the key is released the cached surface views must not be sampled
   // again without a key: drop the pair so the next draw clears instead of
   // reading a slot the producer may already be overwriting.
   if (!color_fresh(color, GetTickCount64(), 1000) || validate(frame) != Error::None) {
      account_unpresented();
      // The discarded pending sequence is resolved: the next idle draw keeps
      // the last processed frame instead of treating the drop as a new frame
      // and presenting a blank one.
      lastDrawnSequence_ = colorSequence_;
      release_held_colour();
      drop_color_source();
      return false;
   }
   if (generation_ != frame.generation || session_ != frame.session) {
      account_unpresented();
      lastDrawnSequence_ = colorSequence_;
      release_held_colour();
      for (auto &candidate : colourSlots_) candidate = ColourSlot{};
      previousColor_.Reset();
      previousColorView_.Reset();
      drop_color_source();
      // A new client session is a new depth source: the old verdict says
      // nothing about it.
      probe_.reset();
      postFxPreviousValid_ = false;
      clear_depth_rect();
      generation_ = frame.generation;
      session_ = frame.session;
      copiedIndex_ = 0;
   }
   ColourSlot *slot = nullptr;
   for (auto &candidate : colourSlots_) {
      if (candidate.handle != 0 && candidate.handle == frame.colorHandle) { slot = &candidate; break; }
   }
   if (slot == nullptr) {
      // The stub ring has eight slots: while one is held for a draw, the client
      // still has the rest to copy into.  The one that has gone longest without
      // a frame is the one to rebuild, never the surface whose key is still held.
      for (auto &candidate : colourSlots_) {
         if (heldColour_ && candidate.ownership.Get() == heldColour_.Get()) continue;
         if (candidate.handle == 0) { slot = &candidate; break; }
         if (slot == nullptr || candidate.lastIndex < slot->lastIndex) slot = &candidate;
      }
      if (slot == nullptr) {
         // Defensive: every slot carries a held key.  Give up the pending frame
         // rather than evicting the surface whose key this side owns.
         account_unpresented();
         release_held_colour();
         slot = &colourSlots_[0];
         for (auto &candidate : colourSlots_) {
            if (candidate.handle == 0) { slot = &candidate; break; }
            if (candidate.lastIndex < slot->lastIndex) slot = &candidate;
         }
      }
      *slot = ColourSlot{};
      const HANDLE token = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(frame.colorHandle));
      if (!succeeded(device_->OpenSharedResource(token, IID_PPV_ARGS(slot->shared.GetAddressOf())))) {
         if (!heldColour_) drop_color_source();
         return false;
      }
      D3D11_TEXTURE2D_DESC descriptor{};
      slot->shared->GetDesc(&descriptor);
      const bool matches = descriptor.Width == frame.colorWidth && descriptor.Height == frame.colorHeight
         && descriptor.Format == color_format(frame.colorFormat) && descriptor.SampleDesc.Count == 1
         && descriptor.ArraySize == 1 && descriptor.MipLevels == 1
         && (descriptor.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) != 0;
      if (!matches || !succeeded(slot->shared.As(&slot->ownership))) {
         *slot = ColourSlot{};
         if (!heldColour_) drop_color_source();
         return false;
      }
      if (!succeeded(device_->CreateShaderResourceView(slot->shared.Get(), nullptr,
             slot->sharedView.GetAddressOf()))) {
         *slot = ColourSlot{};
         if (!heldColour_) drop_color_source();
         return false;
      }
      slot->handle = frame.colorHandle;
   }
   // MV's shape: the key is held from here to the end of the draw and the shared
   // surface is sampled in place.  A private copy cost a full-frame blit per
   // import and put the image a frame behind the client.
   // Take the new slot's key BEFORE releasing a pending frame's key.  A busy
   // acquire then leaves the held frame intact (still keyed and drawable)
   // instead of discarding it and drawing an unkeyed or blank surface, and a
   // repeat import of the same held slot needs no second acquire.
   const bool alreadyHeld = heldColour_ && slot->ownership
      && heldColour_.Get() == slot->ownership.Get();
   if (!alreadyHeld) {
      lastResult_ = slot->ownership->AcquireSync(frame.acquireKey, 6);
      // An abandoned mutex is owned by us, not busy: the previous owner died
      // holding it, so take the frame and give the key back at the usual place.
      if (lastResult_ == WAIT_ABANDONED) lastResult_ = S_OK;
      if (lastResult_ != S_OK) {
         ++importBusy_;
         // Keep a pending keyed frame so a busy slot costs a retry, not the
         // frame.  With nothing held, fail closed so an unlocked shared slot is
         // never sampled (that is tearing).
         if (!heldColour_) drop_color_source();
         return false;
      }
      release_held_colour();
      heldColour_ = slot->ownership;
   }
   slot->lastIndex = frame.index;
   // Open the depth surface published beside this colour slot once per handle.
   // It lives in the stub's depth ring at the same slot index, so colour and
   // depth are always the same client frame; plain shared, no key wait.
   if (color.pairedDepthHandle != 0 && color.pairedDepthHandle != slot->depthHandle) {
      slot->depthShared.Reset();
      slot->depthView.Reset();
      slot->depthHandle = 0;
      slot->depthWidth = 0;
      slot->depthHeight = 0;
      Pointer<ID3D11Texture2D> depth;
      const HANDLE depthToken = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(color.pairedDepthHandle));
      if (succeeded(device_->OpenSharedResource(depthToken, IID_PPV_ARGS(depth.GetAddressOf()))) && depth) {
         D3D11_TEXTURE2D_DESC depthDesc{};
         depth->GetDesc(&depthDesc);
         D3D11_SHADER_RESOURCE_VIEW_DESC depthViewDesc{};
         switch (depthDesc.Format) {
            case DXGI_FORMAT_R32_TYPELESS:
            case DXGI_FORMAT_D32_FLOAT:
               depthViewDesc.Format = DXGI_FORMAT_R32_FLOAT;
               break;
            case DXGI_FORMAT_R24G8_TYPELESS:
            case DXGI_FORMAT_D24_UNORM_S8_UINT:
               depthViewDesc.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
               break;
            case DXGI_FORMAT_R32G8X24_TYPELESS:
            case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
               depthViewDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
               break;
            case DXGI_FORMAT_R16_TYPELESS:
            case DXGI_FORMAT_D16_UNORM:
               depthViewDesc.Format = DXGI_FORMAT_R16_UNORM;
               break;
            default:
               depthViewDesc.Format = depthDesc.Format;
               break;
         }
         depthViewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
         depthViewDesc.Texture2D.MipLevels = 1;
         Pointer<ID3D11ShaderResourceView> depthView;
         if (succeeded(device_->CreateShaderResourceView(depth.Get(), &depthViewDesc, depthView.GetAddressOf()))
             && depthView) {
            slot->depthShared = depth;
            slot->depthView = depthView;
            slot->depthHandle = color.pairedDepthHandle;
            slot->depthWidth = depthDesc.Width;
            slot->depthHeight = depthDesc.Height;
         }
      }
   }
   // A frame without a paired depth handle must not reuse the slot's stale
   // depth surface: leave the pair empty so the output keeps its previous
   // paired depth instead.
   if (color.pairedDepthHandle == 0) {
      pairedDepthTexture_.Reset();
      pairedDepthSrv_.Reset();
      pairedDepthWidth_ = 0;
      pairedDepthHeight_ = 0;
   } else {
      pairedDepthTexture_ = slot->depthShared;
      pairedDepthSrv_ = slot->depthView;
      pairedDepthWidth_ = slot->depthWidth;
      pairedDepthHeight_ = slot->depthHeight;
   }
   // Use the scene viewport that travelled with this colour frame so the depth
   // remap never runs a frame ahead of the paired depth during dynamic resolution.
   set_scene_depth_rect(color.sceneRect[0], color.sceneRect[1],
      color.sceneRect[2], color.sceneRect[3]);
   const bool newFrame = frame.index != copiedIndex_;
   if (newFrame) {
      // A pending frame that is still undrawn when the next one is imported is
      // an explicit pace skip: the host drew below the client rate.  Count it
      // instead of silently jumping the sequence.
      account_unpresented();
      copiedIndex_ = frame.index;
      ++colorSequence_;
   }
   ++importOk_;
   // Client frame interval: frame generation needs two Presents inside one.
   if (newFrame) {
      const unsigned long long now = GetTickCount64();
      if (lastImportTick_ != 0 && now > lastImportTick_ && now - lastImportTick_ < 500) {
         const double delta = static_cast<double>(now - lastImportTick_);
         sourceIntervalMs_ = sourceIntervalMs_ > 0.0 ? sourceIntervalMs_ * 0.8 + delta * 0.2 : delta;
      }
      lastImportTick_ = now;
      // True Roblox frame interval derived from the monotonic client Present
      // index (accurate even while DLSS-G throttles overlay import rate).
      if (lastClientFrameTick_ != 0 && frame.index > lastClientFrameIndex_
          && now > lastClientFrameTick_ && now - lastClientFrameTick_ < 500) {
         const std::uint64_t indexDelta = frame.index - lastClientFrameIndex_;
         if (indexDelta <= 32u) {
            const double trueMs = static_cast<double>(now - lastClientFrameTick_)
               / static_cast<double>(indexDelta);
            clientFrameIntervalMs_ = clientFrameIntervalMs_ > 0.0
               ? clientFrameIntervalMs_ * 0.85 + trueMs * 0.15
               : trueMs;
         }
      }
      lastClientFrameIndex_ = frame.index;
      lastClientFrameTick_ = now;
   }
   color_ = slot->shared;
   colorView_ = slot->sharedView;
   colorWidth_ = frame.colorWidth;
   colorHeight_ = frame.colorHeight;
   colorFormat_ = color_format(frame.colorFormat);
   // The source is the client's colour size: when the swap chain renders larger
   // (outputHeight), upscale_ turns on and the pass sharpens the enlargement.
   set_source_size(frame.colorWidth, frame.colorHeight);
   // The manual post-effect path keeps the previous processed frame; the raw
   // shared colour copy is only needed by the automatic-Present fallback.
   const bool frameGenActive = frameGeneration_;
   const bool manualPath = frameGenActive && drawFrameTo_ != nullptr;
   if (frameGenActive && !manualPath) {
      ensure_previous_color();
   } else {
      previousColor_.Reset();
      previousColorView_.Reset();
   }
   return true;
}

// Lazily allocate and seed the previous-colour copy used by frame generation.
// Recreated whenever the colour shape or format changes; callers hold the
// client key when sampling a shared colour surface.
bool OverlayRender::ensure_previous_color()
{
   if (!frameGeneration_ || !color_) return false;
   D3D11_TEXTURE2D_DESC source{};
   if (colorWidth_ == 0 || colorHeight_ == 0 || colorFormat_ == DXGI_FORMAT_UNKNOWN) {
      color_->GetDesc(&source);
      colorWidth_ = source.Width;
      colorHeight_ = source.Height;
      colorFormat_ = source.Format;
   } else {
      source.Width = colorWidth_;
      source.Height = colorHeight_;
      source.Format = colorFormat_;
   }
   if (previousColor_) {
      if (previousColorPresent_ && previousColorWidth_ == colorWidth_
         && previousColorHeight_ == colorHeight_ && previousColorFormat_ == colorFormat_) {
         if (!previousColorView_ && (FAILED(device_->CreateShaderResourceView(previousColor_.Get(), nullptr,
                previousColorView_.GetAddressOf())) || !previousColorView_)) {
            previousColor_.Reset();
            previousColorView_.Reset();
            return false;
         }
         return previousColorView_ != nullptr;
      }
      previousColor_.Reset();
      previousColorView_.Reset();
      previousColorPresent_ = false;
   }
   D3D11_TEXTURE2D_DESC keep = source;
   keep.MiscFlags = 0;
   keep.BindFlags = D3D11_BIND_SHADER_RESOURCE;
   keep.CPUAccessFlags = 0;
   keep.Usage = D3D11_USAGE_DEFAULT;
   keep.MipLevels = 1;
   keep.ArraySize = 1;
   keep.SampleDesc.Count = 1;
   keep.SampleDesc.Quality = 0;
   if (FAILED(device_->CreateTexture2D(&keep, nullptr, previousColor_.GetAddressOf())) || !previousColor_
       || FAILED(device_->CreateShaderResourceView(previousColor_.Get(), nullptr,
             previousColorView_.GetAddressOf())) || !previousColorView_) {
      previousColor_.Reset();
      previousColorView_.Reset();
      return false;
   }
   previousColorPresent_ = true;
   previousColorWidth_ = colorWidth_;
   previousColorHeight_ = colorHeight_;
   previousColorFormat_ = colorFormat_;
   context_->CopyResource(previousColor_.Get(), color_.Get());
   return true;
}

void OverlayRender::release_held_colour()
{
   if (heldColour_) {
      heldColour_->ReleaseSync(0);
      heldColour_.Reset();
   }
}

void OverlayRender::drop_color_source()
{
   color_.Reset();
   colorView_.Reset();
   pairedDepthTexture_.Reset();
   pairedDepthSrv_.Reset();
   pairedDepthWidth_ = 0;
   pairedDepthHeight_ = 0;
}

bool OverlayRender::import_capture(ID3D11Texture2D *frame, UINT left, UINT top, UINT width, UINT height)
{
   if (!frame || width == 0 || height == 0) return false;
   D3D11_TEXTURE2D_DESC source{};
   frame->GetDesc(&source);
   const bool inside = left < source.Width && top < source.Height && width <= source.Width - left && height <= source.Height - top;
   if (!inside) return false;
   // Capture colour replaces client colour: give any key the last import took
   // back, and drop the paired depth views a client-colour frame owned.
   if (clientColour_) {
      account_unpresented();
      lastDrawnSequence_ = colorSequence_;
   }
   release_held_colour();
   clientColour_ = false;
   if (pairedDepthTexture_ || pairedDepthSrv_) {
      pairedDepthTexture_.Reset();
      pairedDepthSrv_.Reset();
      pairedDepthWidth_ = 0;
      pairedDepthHeight_ = 0;
   }
   D3D11_TEXTURE2D_DESC descriptor{};
   if (color_) color_->GetDesc(&descriptor);
   const bool matches = color_ && descriptor.Width == width && descriptor.Height == height && descriptor.Format == source.Format;
   if (!matches) {
      colorView_.Reset();
      color_.Reset();
      shared_.Reset();
      ownership_.Reset();
      descriptor = {};
      descriptor.Width = width;
      descriptor.Height = height;
      descriptor.MipLevels = descriptor.ArraySize = descriptor.SampleDesc.Count = 1;
      descriptor.Format = source.Format;
      descriptor.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      if (!succeeded(device_->CreateTexture2D(&descriptor, nullptr, color_.GetAddressOf()))
         || !succeeded(device_->CreateShaderResourceView(color_.Get(), nullptr, colorView_.GetAddressOf()))) return false;
      sharedHandle_ = 0;
      copiedIndex_ = 0;
      controlReadback_.Reset();
      previousColorView_.Reset();
      previousColor_.Reset();
      previousColorPresent_ = false;
   }
   colorWidth_ = width;
   colorHeight_ = height;
   colorFormat_ = source.Format;
   // Keep the frame that is about to be overwritten: it is the other half of the
   // interpolated present. The copy only exists while frame generation is on
   // and the manual post-effect path is not keeping the processed history.
   ID3D11ShaderResourceView *empty[] = {nullptr, nullptr, nullptr};
   context_->PSSetShaderResources(0, 3, empty);
   const bool frameGenActive = frameGeneration_;
   const bool manualPath = frameGenActive && drawFrameTo_ != nullptr;
   if (frameGenActive && color_ && !manualPath) {
      if (ensure_previous_color()) context_->CopyResource(previousColor_.Get(), color_.Get());
   } else {
      previousColorView_.Reset();
      previousColor_.Reset();
   }
   const D3D11_BOX region{left, top, 0, left + width, top + height, 1};
   context_->CopySubresourceRegion(color_.Get(), 0, 0, 0, 0, frame, 0, &region);
   set_source_size(width, height);
   ++copiedIndex_;
   ++colorSequence_;
   lastResult_ = S_OK;
   return true;
}

// True while the centre of the frame has not changed enough for a 50/50 blend of
// two frames to show as a second image. A moving camera or moving interface text
// pushes the difference past the limit, and the interpolated present is skipped
// for that frame - the real frame still goes out.
bool OverlayRender::interpolation_safe()
{
   if (!color_) return false;
   // Read a crop copied on an earlier pass without waiting for it: Map on a
   // staging texture whose copy is still in flight returns WAS_STILL_DRAWING,
   // and the last verdict stands for this frame.  The motion gate is a quality
   // hint, never worth stalling the pipeline for.
   if (motionPending_) {
      D3D11_MAPPED_SUBRESOURCE mapped{};
      const HRESULT mappedResult = context_->Map(motionStaging_.Get(), 0, D3D11_MAP_READ,
         D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
      if (mappedResult == DXGI_ERROR_WAS_STILL_DRAWING) return motion_ <= 1.5f;
      motionPending_ = false;
      if (SUCCEEDED(mappedResult)) {
         const std::size_t rowBytes = static_cast<std::size_t>(motionWidth_) * 4;
         motionCurrent_.resize(rowBytes * motionHeight_);
         for (UINT y = 0; y < motionHeight_; ++y) {
            std::memcpy(motionCurrent_.data() + rowBytes * y,
               static_cast<const std::uint8_t *>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch,
               rowBytes);
         }
         context_->Unmap(motionStaging_.Get(), 0);
         if (haveMotion_ && previousMotion_.size() == motionCurrent_.size()) {
            double total = 0.0;
            for (std::size_t index = 0; index < motionCurrent_.size(); ++index) {
               total += std::abs(static_cast<int>(motionCurrent_[index]) - static_cast<int>(previousMotion_[index]));
            }
            motion_ = static_cast<float>(total / static_cast<double>(motionCurrent_.size()));
         } else {
            motion_ = 255.0f;
         }
         previousMotion_.swap(motionCurrent_);
         haveMotion_ = true;
      }
   }
   if (motionIndex_ == copiedIndex_) return motion_ <= 1.5f;
   motionIndex_ = copiedIndex_;

   D3D11_TEXTURE2D_DESC description{};
   color_->GetDesc(&description);
   const UINT width = description.Width < 32 ? description.Width : 32;
   const UINT height = description.Height < 32 ? description.Height : 32;
   if (!motionStaging_ || motionWidth_ != width || motionHeight_ != height
      || motionFormat_ != description.Format) {
      motionStaging_.Reset();
      motionPending_ = false;
      D3D11_TEXTURE2D_DESC staging = description;
      staging.Width = width;
      staging.Height = height;
      staging.MipLevels = 1;
      staging.ArraySize = 1;
      staging.Usage = D3D11_USAGE_STAGING;
      staging.BindFlags = 0;
      staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      staging.MiscFlags = 0;
      staging.SampleDesc.Count = 1;
      staging.SampleDesc.Quality = 0;
      if (FAILED(device_->CreateTexture2D(&staging, nullptr, motionStaging_.GetAddressOf()))) {
         motionStaging_.Reset();
         return false;
      }
      motionWidth_ = width;
      motionHeight_ = height;
      motionFormat_ = description.Format;
      previousMotion_.assign(static_cast<std::size_t>(width) * height * 4, 0);
      haveMotion_ = false;
   }

   const UINT left = (description.Width - width) / 2;
   const UINT top = (description.Height - height) / 2;
   const D3D11_BOX box{left, top, 0, left + width, top + height, 1};
   context_->CopySubresourceRegion(motionStaging_.Get(), 0, 0, 0, 0, color_.Get(), 0, &box);
   motionPending_ = true;
   return motion_ <= 1.5f;
}

bool OverlayRender::read_frame(std::vector<std::uint8_t> &bgra, std::vector<float> &depth, UINT &width, UINT &height)
{
   return read_frame_from(color_.Get(), outputDepth_.Get(), bgra, depth, width, height);
}

bool OverlayRender::read_frame_from(ID3D11Texture2D *colourTex, ID3D11Texture2D *depthTex,
   std::vector<std::uint8_t> &bgra, std::vector<float> &depth, UINT &width, UINT &height)
{
   if (colourTex == nullptr || depthTex == nullptr) return false;
   D3D11_TEXTURE2D_DESC colour{};
   colourTex->GetDesc(&colour);

   bool recreateColour = !recordColor_;
   if (recordColor_) {
      D3D11_TEXTURE2D_DESC held{};
      recordColor_->GetDesc(&held);
      recreateColour = held.Width != colour.Width || held.Height != colour.Height
         || held.Format != colour.Format;
   }
   if (recreateColour) {
      recordColor_.Reset();
      D3D11_TEXTURE2D_DESC staging = colour;
      staging.BindFlags = 0;
      staging.MiscFlags = 0;
      staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      staging.Usage = D3D11_USAGE_STAGING;
      if (!succeeded(device_->CreateTexture2D(&staging, nullptr, recordColor_.GetAddressOf()))) return false;
   }
   D3D11_TEXTURE2D_DESC depthSource{};
   depthTex->GetDesc(&depthSource);
   bool recreateDepth = !recordDepth_;
   if (recordDepth_) {
      D3D11_TEXTURE2D_DESC held{};
      recordDepth_->GetDesc(&held);
      recreateDepth = held.Width != depthSource.Width || held.Height != depthSource.Height;
   }
   if (recreateDepth) {
      recordDepth_.Reset();
      D3D11_TEXTURE2D_DESC staging{};
      depthTex->GetDesc(&staging);
      staging.BindFlags = 0;
      staging.MiscFlags = 0;
      staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      staging.Usage = D3D11_USAGE_STAGING;
      staging.Format = DXGI_FORMAT_R32_TYPELESS;
      if (!succeeded(device_->CreateTexture2D(&staging, nullptr, recordDepth_.GetAddressOf()))) return false;
   }

   // The colour slot is sampled in place, so its copy runs under the slot key
   // when reading color_ directly; under-UI callers already hold their mutex.
   KeyedMutexKey colourKey;
   for (auto &slot : colourSlots_) {
      if (slot.shared.Get() == colourTex) {
         if (!colourKey.acquire(slot.ownership.Get(), 0, 6)) return false;
         break;
      }
   }
   context_->CopyResource(recordColor_.Get(), colourTex);
   colourKey.reset();
   context_->CopyResource(recordDepth_.Get(), depthTex);

   D3D11_MAPPED_SUBRESOURCE mappedColor{};
   if (!succeeded(context_->Map(recordColor_.Get(), 0, D3D11_MAP_READ, 0, &mappedColor))) return false;
   width = colour.Width;
   height = colour.Height;
   bgra.resize(static_cast<std::size_t>(width) * height * 4);
   const auto copy_row_bgra8 = [](DXGI_FORMAT fmt, const std::uint8_t *srcRow, std::uint8_t *dstRow, UINT rowWidth) {
      if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM || fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS) {
         const auto *src32 = reinterpret_cast<const std::uint32_t *>(srcRow);
         for (UINT x = 0; x < rowWidth; ++x) {
            const std::uint32_t p = src32[x];
            const std::uint32_t r = ((p & 0x3FFu) * 255u + 511u) / 1023u;
            const std::uint32_t g = (((p >> 10) & 0x3FFu) * 255u + 511u) / 1023u;
            const std::uint32_t b = (((p >> 20) & 0x3FFu) * 255u + 511u) / 1023u;
            const std::uint32_t a = ((p >> 30) & 0x3u) * 85u;
            dstRow[x * 4u + 0u] = static_cast<std::uint8_t>(b);
            dstRow[x * 4u + 1u] = static_cast<std::uint8_t>(g);
            dstRow[x * 4u + 2u] = static_cast<std::uint8_t>(r);
            dstRow[x * 4u + 3u] = static_cast<std::uint8_t>(a);
         }
      } else if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM
                 || fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                 || fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS) {
         const auto *src32 = reinterpret_cast<const std::uint32_t *>(srcRow);
         auto *dst32 = reinterpret_cast<std::uint32_t *>(dstRow);
         for (UINT x = 0; x < rowWidth; ++x) {
            const std::uint32_t p = src32[x];
            dst32[x] = (p & 0xFF00FF00u) | ((p & 0x00FF0000u) >> 16) | ((p & 0x000000FFu) << 16);
         }
      } else {
         std::memcpy(dstRow, srcRow, static_cast<std::size_t>(rowWidth) * 4u);
      }
   };
   for (UINT y = 0; y < height; ++y) {
      const auto *srcRow = static_cast<const std::uint8_t *>(mappedColor.pData)
         + static_cast<std::size_t>(y) * mappedColor.RowPitch;
      auto *dstRow = bgra.data() + static_cast<std::size_t>(y) * width * 4;
      copy_row_bgra8(colour.Format, srcRow, dstRow, width);
   }
   context_->Unmap(recordColor_.Get(), 0);

   D3D11_MAPPED_SUBRESOURCE mappedDepth{};
   if (!succeeded(context_->Map(recordDepth_.Get(), 0, D3D11_MAP_READ, 0, &mappedDepth))) return false;
   depth.resize(static_cast<std::size_t>(width) * height);
   // The depth attachment is the swapchain's shape while the colour can be the
   // client's own: map the source rows instead of reading past them.
   const UINT depthWidth = depthSource.Width;
   const UINT depthHeight = depthSource.Height;
   if (depthWidth == 0 || depthHeight == 0) {
      context_->Unmap(recordDepth_.Get(), 0);
      return false;
   }
   std::vector<UINT> srcXTable;
   if (depthWidth != width) {
      srcXTable.resize(width);
      for (UINT x = 0; x < width; ++x) {
         srcXTable[x] = std::min(depthWidth - 1,
            static_cast<UINT>(static_cast<std::uint64_t>(x) * depthWidth / width));
      }
   }
   for (UINT y = 0; y < height; ++y) {
      const UINT sourceY = std::min(depthHeight - 1,
         static_cast<UINT>(static_cast<std::uint64_t>(y) * depthHeight / height));
      const auto *row = reinterpret_cast<const float *>(
         static_cast<const std::uint8_t *>(mappedDepth.pData)
         + static_cast<std::size_t>(sourceY) * mappedDepth.RowPitch);
      float *target = depth.data() + static_cast<std::size_t>(y) * width;
      if (depthWidth == width) {
         std::memcpy(target, row, static_cast<std::size_t>(width) * sizeof(float));
      } else {
         for (UINT x = 0; x < width; ++x) {
            target[x] = row[srcXTable[x]];
         }
      }
   }
   context_->Unmap(recordDepth_.Get(), 0);
   return true;
}

bool OverlayRender::read_texture(ID3D11Texture2D *texture, std::vector<std::uint8_t> &bgra,
   UINT &width, UINT &height)
{
   if (texture == nullptr) return false;
   D3D11_TEXTURE2D_DESC colour{};
   texture->GetDesc(&colour);
   if (colour.Width == 0 || colour.Height == 0) return false;
   D3D11_TEXTURE2D_DESC staging = colour;
   staging.BindFlags = 0;
   staging.MiscFlags = 0;
   staging.Usage = D3D11_USAGE_STAGING;
   staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   staging.MipLevels = 1;
   staging.ArraySize = 1;
   staging.SampleDesc.Count = 1;
   staging.SampleDesc.Quality = 0;
   Pointer<ID3D11Texture2D> readback;
   if (!succeeded(device_->CreateTexture2D(&staging, nullptr, readback.GetAddressOf()))) return false;
   context_->CopyResource(readback.Get(), texture);
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (!succeeded(context_->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
   width = colour.Width;
   height = colour.Height;
   bgra.resize(static_cast<std::size_t>(width) * height * 4);
   const bool isRgb10 = colour.Format == DXGI_FORMAT_R10G10B10A2_UNORM
      || colour.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS;
   const bool swapRB = colour.Format == DXGI_FORMAT_R8G8B8A8_UNORM
      || colour.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
      || colour.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS;
   for (UINT y = 0; y < height; ++y) {
      const auto *srcRow = static_cast<const std::uint8_t *>(mapped.pData)
         + static_cast<std::size_t>(y) * mapped.RowPitch;
      auto *dstRow = bgra.data() + static_cast<std::size_t>(y) * width * 4;
      if (isRgb10) {
         const auto *src32 = reinterpret_cast<const std::uint32_t *>(srcRow);
         for (UINT x = 0; x < width; ++x) {
            const std::uint32_t p = src32[x];
            dstRow[x * 4u + 0u] = static_cast<std::uint8_t>((((p >> 20) & 0x3FFu) * 255u + 511u) / 1023u);
            dstRow[x * 4u + 1u] = static_cast<std::uint8_t>((((p >> 10) & 0x3FFu) * 255u + 511u) / 1023u);
            dstRow[x * 4u + 2u] = static_cast<std::uint8_t>(((p & 0x3FFu) * 255u + 511u) / 1023u);
            dstRow[x * 4u + 3u] = static_cast<std::uint8_t>(((p >> 30) & 0x3u) * 85u);
         }
      } else if (swapRB) {
         const auto *src32 = reinterpret_cast<const std::uint32_t *>(srcRow);
         auto *dst32 = reinterpret_cast<std::uint32_t *>(dstRow);
         for (UINT x = 0; x < width; ++x) {
            const std::uint32_t p = src32[x];
            dst32[x] = (p & 0xFF00FF00u) | ((p & 0x00FF0000u) >> 16) | ((p & 0x000000FFu) << 16);
         }
      } else {
         std::memcpy(dstRow, srcRow, static_cast<std::size_t>(width) * 4);
      }
   }
   context_->Unmap(readback.Get(), 0);
   return true;
}

bool OverlayRender::read_color(UINT x, UINT y, unsigned char *bgra)
{
   if (!color_ || !bgra) return false;
   D3D11_TEXTURE2D_DESC descriptor{};
   color_->GetDesc(&descriptor);
   if (x >= descriptor.Width || y >= descriptor.Height) return false;
   Pointer<ID3D11Texture2D> readback;
   descriptor.BindFlags = descriptor.MiscFlags = 0;
   descriptor.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   descriptor.Usage = D3D11_USAGE_STAGING;
   if (!succeeded(device_->CreateTexture2D(&descriptor, nullptr, readback.GetAddressOf()))) return false;
   context_->CopyResource(readback.Get(), color_.Get());
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (!succeeded(context_->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
   const auto *pixel = static_cast<const unsigned char *>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch
      + static_cast<std::size_t>(x) * 4U;
   const bool rgbaOrder = descriptor.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
   bgra[0] = rgbaOrder ? pixel[2] : pixel[0];
   bgra[1] = pixel[1];
   bgra[2] = rgbaOrder ? pixel[0] : pixel[2];
   bgra[3] = pixel[3];
   context_->Unmap(readback.Get(), 0);
   return true;
}

bool OverlayRender::upload_depth(const DepthHeader &header, const std::vector<float> &pixels)
{
   // Candidate is the host raster; DepthBytes is a take of the client's own
   // depth buffer, copied out and uploaded here.  Both arrive as R32 floats.
   // A header-only/zero-payload take has no pixels to resample: both words are
   // zero for a rejected shape (samples != 1 or zero dimension), so requiring a
   // non-zero payload keeps the resample below from reading an empty vector.
   const std::size_t expected = depth_payload_bytes(header);
   if ((header.reason != DepthReason::Candidate && header.reason != DepthReason::DepthBytes)
      || expected == 0 || expected != pixels.size() * sizeof(float)) return false;
   if (!color_) return false;
   D3D11_TEXTURE2D_DESC colorDesc{};
   color_->GetDesc(&colorDesc);
   // A bridge take is a small grid (32x18) lifted from the bridge page, so the
   // full-frame gate would reject it on scale alone; it is resampled below like
   // any other mismatched take.
   // The bridge page carries a 32x18 grid, so a small byte take is that grid
   // rather than a full-resolution client take; it is resampled below.
   const bool bridgeTake = header.reason == DepthReason::DepthBytes
      && header.width <= 64 && header.height <= 64;
   if (!bridgeTake && !scene_dimensions_match(header.width, header.height, colorDesc.Width, colorDesc.Height)) return false;

   // The outside host sizes its raster from the game's render target, which is
   // not the same as the client area the capture path grabs (borders and DPI
   // scaling differ).  The depth texture must match the colour frame exactly or
   // the pixel shader writes depth with mismatched geometry, so resample rather
   // than refuse the frame.
   const std::uint32_t outWidth = colorDesc.Width;
   const std::uint32_t outHeight = colorDesc.Height;
   if (depth_ && header.frame != 0 && header.frame == lastUploadedDepthFrame_
       && outWidth == lastUploadedDepthW_ && outHeight == lastUploadedDepthH_) {
      return true;
   }
   const bool sameSize = header.width == outWidth && header.height == outHeight;
   const float *source = pixels.data();
   if (!sameSize) {
      depthResample_.resize(static_cast<std::size_t>(outWidth) * outHeight);
      if (depthResampleSrcW_ != header.width || depthResampleDstW_ != outWidth
          || depthResampleX_.size() != outWidth) {
         depthResampleX_.resize(outWidth);
         for (std::uint32_t x = 0; x < outWidth; ++x) {
            depthResampleX_[x] = std::min(header.width - 1,
               static_cast<std::uint32_t>(static_cast<std::uint64_t>(x) * header.width / outWidth));
         }
         depthResampleSrcW_ = header.width;
         depthResampleDstW_ = outWidth;
      }
      const std::uint32_t *const xMap = depthResampleX_.data();
      std::uint32_t prevSrcY = UINT32_MAX;
      for (std::uint32_t y = 0; y < outHeight; ++y) {
         const std::uint32_t sourceY = std::min(header.height - 1,
            static_cast<std::uint32_t>(static_cast<std::uint64_t>(y) * header.height / outHeight));
         float *dstRow = depthResample_.data() + static_cast<std::size_t>(y) * outWidth;
         if (sourceY == prevSrcY) {
            std::memcpy(dstRow, dstRow - outWidth, static_cast<std::size_t>(outWidth) * sizeof(float));
            continue;
         }
         prevSrcY = sourceY;
         const float *srcRow = pixels.data() + static_cast<std::size_t>(sourceY) * header.width;
         for (std::uint32_t x = 0; x < outWidth; ++x) {
            dstRow[x] = srcRow[xMap[x]];
         }
      }
      source = depthResample_.data();
   }

   D3D11_TEXTURE2D_DESC descriptor{};
   if (depth_) depth_->GetDesc(&descriptor);
   if (!depth_ || descriptor.Width != outWidth || descriptor.Height != outHeight) {
      depthView_.Reset();
      depth_.Reset();
      descriptor = {};
      descriptor.Width = outWidth;
      descriptor.Height = outHeight;
      descriptor.MipLevels = descriptor.ArraySize = descriptor.SampleDesc.Count = 1;
      descriptor.Format = DXGI_FORMAT_R32_FLOAT;
      descriptor.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      if (!succeeded(device_->CreateTexture2D(&descriptor, nullptr, depth_.GetAddressOf()))
         || !succeeded(device_->CreateShaderResourceView(depth_.Get(), nullptr, depthView_.GetAddressOf()))) return false;
   }
   ID3D11ShaderResourceView *empty = nullptr;
   context_->PSSetShaderResources(1, 1, &empty);
   context_->UpdateSubresource(depth_.Get(), 0, nullptr, source, outWidth * sizeof(float), 0);
   lastUploadedDepthFrame_ = header.frame;
   lastUploadedDepthW_ = outWidth;
   lastUploadedDepthH_ = outHeight;
   return true;
}

bool OverlayRender::adopt_shared_depth(const DepthHeader &header)
{
   if (header.reason != DepthReason::SharedDepth) return false;
   const HANDLE token = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(header.drawVertices));
   if (token == nullptr || header.width == 0 || header.height == 0) return false;

   if (sharedDepthHandle_ == header.drawVertices && sharedDepth_) {
      pendingDepthHandle_ = 0;
      pendingDepthSightings_ = 0;
      return true;
   }

   // A shape change is only accepted after three frames that agree on it. The
   // client alternates between two views on some graphics levels, and swapping
   // on the first sighting rebuilt the surface every frame: new open, new view,
   // new key, so the depth alternated with it. The first adoption is immediate -
   // there is nothing to flicker between yet.
   const bool first = sharedDepth_ == nullptr;
   if (!first) {
      if (pendingDepthHandle_ == header.drawVertices) {
         ++pendingDepthSightings_;
      } else {
         pendingDepthHandle_ = header.drawVertices;
         pendingDepthSightings_ = 1;
      }
      if (pendingDepthSightings_ < 3) return true;
   }

   {
      // Open into temporaries and swap only once the new surface is complete.  A
      // handle republished by the client can fail to open for a single frame;
      // dropping the old surface for that frame is the blink that shows up as
      // "depth disappears for a frame".  Keeping it costs one stale frame.
      Pointer<ID3D11Texture2D> opened;
      const long openedResult = device_->OpenSharedResource(token, IID_PPV_ARGS(opened.GetAddressOf()));
      if (!succeeded(openedResult)) {
         // The one fact a failed depth session needs. A wrong adapter and a surface
         // the vGPU driver will not share both land here, with different codes.
         sharedError_ = openedResult;
         return sharedDepth_ != nullptr;
      }
      D3D11_TEXTURE2D_DESC source{};
      opened->GetDesc(&source);
      // The client's surface is typeless or D32; the sampler wants a float view.
      Pointer<ID3D11ShaderResourceView> view;
      D3D11_SHADER_RESOURCE_VIEW_DESC description{};
      description.Format = DXGI_FORMAT_R32_FLOAT;
      description.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      description.Texture2D.MipLevels = 1;
      const long viewed = device_->CreateShaderResourceView(opened.Get(), &description, view.GetAddressOf());
      if (!succeeded(viewed)) {
         sharedError_ = viewed;
         // A depth format that is not a single 32-bit channel cannot be sampled
         // as float; report it rather than binding a view that reads garbage.
         // "opened but unviewable" is a producer bug (BindFlags), so name it.
         static bool loggedOnce = false;
         if (!loggedOnce) {
            loggedOnce = true;
            std::fprintf(stderr, "DEPTH adopt view-failed format=%u bind=%u misc=%u\n",
               static_cast<unsigned>(source.Format), source.BindFlags, source.MiscFlags);
         }
         return sharedDepth_ != nullptr;
      }
      // Optional: a producer that publishes with KEYEDMUTEX also hands us the
      // interface.  Absent, the surface is plain shared and needs no lock.
      Pointer<IDXGIKeyedMutex> ownership;
      opened.As(&ownership);
      sharedDepthOwnership_ = ownership;
      sharedDepthSrv_ = view;
      sharedDepth_ = opened;
      previousDepthValid_ = false;
      sharedDepthHandle_ = header.drawVertices;
      pendingDepthHandle_ = 0;
      pendingDepthSightings_ = 0;
   }
   return true;
}

bool OverlayRender::preview()
{
   D3D11_TEXTURE2D_DESC descriptor{};
   descriptor.Width = 640;
   descriptor.Height = 360;
   descriptor.MipLevels = descriptor.ArraySize = descriptor.SampleDesc.Count = 1;
   descriptor.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   descriptor.BindFlags = D3D11_BIND_SHADER_RESOURCE;
   std::vector<std::uint32_t> colors(640U * 360U);
   std::vector<float> depths(colors.size());
   for (std::size_t i = 0; i < colors.size(); ++i) {
      const bool left = i % 640 < 320;
      colors[i] = left ? 0xffaa6633U : 0xff3366aaU;
      depths[i] = left ? 0.2F : 0.8F;
   }
   D3D11_SUBRESOURCE_DATA data{colors.data(), 640U * 4U, 0};
   if (!succeeded(device_->CreateTexture2D(&descriptor, &data, color_.GetAddressOf()))
      || !succeeded(device_->CreateShaderResourceView(color_.Get(), nullptr, colorView_.GetAddressOf()))) return false;
   colorWidth_ = descriptor.Width;
   colorHeight_ = descriptor.Height;
   colorFormat_ = descriptor.Format;
   DepthHeader header{};
   header.reason = DepthReason::Candidate;
   header.width = 640;
   header.height = 360;
   header.samples = 1;
   return upload_depth(header, depths);
}

static DXGI_FORMAT ring_view_format(DXGI_FORMAT format)
{
   // The texture keeps the client's own format so CopyResource accepts it; the
   // view reads the encoded bytes, which is what the capture path sampled too.
   switch (format) {
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
      default: return format;
   }
}

static bool ring_format_supported(DXGI_FORMAT format)
{
   return format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
      || format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
}

bool OverlayRender::start_color_ring(DWORD process)
{
   if (ring_ != nullptr) return true;
   if (process == 0) return false;
   wchar_t name[64]{};
   psring::section_name(process, name);
   SetLastError(ERROR_SUCCESS);
   ringSection_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
      static_cast<DWORD>(psring::kSectionBytes), name);
   // A second overlay for the same client would fight over the page; the capture
   // path is the honest answer there.
   const DWORD created = GetLastError();
   if (ringSection_ == nullptr || created == ERROR_ALREADY_EXISTS) {
      if (ringSection_ != nullptr) CloseHandle(ringSection_);
      ringSection_ = nullptr;
      ringError_ = ringSection_ == nullptr && created == ERROR_SUCCESS
         ? ERROR_ALREADY_EXISTS : static_cast<long>(created);
      return false;
   }
   ring_ = static_cast<psring::Record *>(MapViewOfFile(ringSection_, FILE_MAP_ALL_ACCESS, 0, 0,
      psring::kSectionBytes));
   if (ring_ == nullptr) {
      ringError_ = static_cast<long>(GetLastError());
      CloseHandle(ringSection_);
      ringSection_ = nullptr;
      return false;
   }
   std::memset(ring_, 0, psring::kSectionBytes);
   ring_->magic = psring::kMagic;
   ring_->recordVersion = psring::kVersion;
   return true;
}

bool OverlayRender::service_color_ring()
{
   if (ring_ == nullptr || ring_->magic != psring::kMagic
      || ring_->recordVersion != psring::kVersion) return false;
   // The client bumps this once per completed frame edge: a still counter means
   // the hooked route is not producing usable frames, whatever the surfaces do.
   {
      const std::uint64_t entries = ring_->clientEntries;
      if (entries != ringClientEntries_) ringClientEntries_ = entries;
   }
   // The client names the shape its backbuffer wants.  Surfaces are rebuilt only
   // when that request changes, which is the resize path and nothing else.
   const std::uint64_t request = ring_->requestSequence;
   if ((request & 1U) == 0 && request != ringRequestSeen_) {
      const std::uint64_t width = ring_->requestWidth;
      const std::uint64_t height = ring_->requestHeight;
      const std::uint64_t format = ring_->requestFormat;
      const std::uint64_t version = ring_->requestVersion;
      if (ring_->requestSequence == request) {
         const bool supported = version != 0 && width >= 320 && height >= 200
            && width <= 8192 && height <= 8192
            && ring_format_supported(static_cast<DXGI_FORMAT>(format));
         if (!supported) {
            ringRequestSeen_ = request;
            ++ringRequests_;
         } else if (ringWidth_ != width || ringHeight_ != height || ringFormat_ != format) {
            if (GetTickCount64() >= ringRetryAt_) {
               ++ringRequests_;
               // Invalidate the old layout before releasing anything the client
               // may still be opening.  A failed rebuild leaves the phase odd.
               if ((ring_->layoutSequence & 1U) == 0) ring_->layoutSequence += 1;
               // The held slot is about to be destroyed: give its key back first.
               release_ring_color();
               for (UINT slot = 0; slot < psring::kSlots; ++slot) {
                  ringTexture_[slot].Reset();
                  ringView_[slot].Reset();
                  ringKey_[slot].Reset();
               }
               ringWidth_ = static_cast<UINT>(width);
               ringHeight_ = static_cast<UINT>(height);
               ringFormat_ = static_cast<DXGI_FORMAT>(format);
               ringSlot_ = -1;
               ringPublishedLayout_ = 0;
               ringPublishedMilliseconds_ = 0;
               // The old publish belongs to the destroyed layout.  Start after the
               // current cursor so a pre-resize frame cannot validate against the
               // newly created textures.
               ringPublishSeen_ = ring_->publishSequence;
               std::uint64_t handles[psring::kSlots]{};
               bool created = true;
               for (UINT slot = 0; slot < psring::kSlots && created; ++slot) {
                  D3D11_TEXTURE2D_DESC descriptor{};
                  descriptor.Width = ringWidth_;
                  descriptor.Height = ringHeight_;
                  descriptor.MipLevels = 1;
                  descriptor.ArraySize = 1;
                  descriptor.Format = ringFormat_;
                  descriptor.SampleDesc.Count = 1;
                  descriptor.Usage = D3D11_USAGE_DEFAULT;
                  descriptor.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                  descriptor.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
                  if (!succeeded(device_->CreateTexture2D(&descriptor, nullptr, ringTexture_[slot].GetAddressOf()))) {
                     created = false;
                     break;
                  }
                  IDXGIResource *resource = nullptr;
                  HANDLE token = nullptr;
                  if (!succeeded(ringTexture_[slot]->QueryInterface(__uuidof(IDXGIResource),
                        reinterpret_cast<void **>(&resource)))) {
                     created = false;
                     break;
                  }
                  if (resource == nullptr) {
                     lastResult_ = E_POINTER;
                     created = false;
                     break;
                  }
                  if (!succeeded(resource->GetSharedHandle(&token))) {
                     resource->Release();
                     created = false;
                     break;
                  }
                  resource->Release();
                  if (token == nullptr) {
                     lastResult_ = E_POINTER;
                     created = false;
                     break;
                  }
                  handles[slot] = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(token));
                  D3D11_SHADER_RESOURCE_VIEW_DESC view{};
                  view.Format = ring_view_format(ringFormat_);
                  view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                  view.Texture2D.MipLevels = 1;
                  if (!succeeded(device_->CreateShaderResourceView(ringTexture_[slot].Get(), &view,
                        ringView_[slot].GetAddressOf()))
                     || !succeeded(ringTexture_[slot].As(&ringKey_[slot]))) {
                     created = false;
                     break;
                  }
               }
               ringError_ = created ? 0 : static_cast<long>(lastResult_);
               if (!created) {
                  for (UINT slot = 0; slot < psring::kSlots; ++slot) {
                     ringTexture_[slot].Reset();
                     ringView_[slot].Reset();
                     ringKey_[slot].Reset();
                  }
                  ringWidth_ = ringHeight_ = 0;
                  ringFormat_ = DXGI_FORMAT_UNKNOWN;
                  ringRetryAt_ = GetTickCount64() + 250;
               } else {
                  // Publish the handles as one even/odd phase; the client reads the
                  // whole layout or none of it.
                  ring_->layoutWidth = ringWidth_;
                  ring_->layoutHeight = ringHeight_;
                  ring_->layoutFormat = static_cast<std::uint64_t>(ringFormat_);
                  for (UINT slot = 0; slot < psring::kSlots; ++slot)
                     ring_->handle[slot] = handles[slot];
                  ring_->layoutSequence += 1;
                  ringPublishedLayout_ = ring_->layoutSequence;
                  ++ringLayouts_;
                  ringRequestSeen_ = request;
                  ringRetryAt_ = 0;
               }
            }
         } else {
            ringRequestSeen_ = request;
            ++ringRequests_;
         }
      }
   }
   // The newest slot the client finished writing.  A publish caught mid-write is
   // skipped, never waited for: the previous frame is already on screen.
   const std::uint64_t publish = ring_->publishSequence;
   if ((publish & 1U) == 0 && publish != ringPublishSeen_) {
      const std::uint64_t slot = ring_->publishSlot;
      const std::uint64_t milliseconds = ring_->publishMilliseconds;
      const std::uint64_t layout = ring_->layoutSequence;
      const std::uint64_t publishLayout = ring_->publishLayout;
      if ((layout & 1U) == 0 && publishLayout == layout
         && publishLayout == ringPublishedLayout_
         && ring_->publishSequence == publish && ring_->layoutSequence == layout
         && slot < psring::kSlots) {
         ringPublishSeen_ = publish;
         ringSlot_ = static_cast<int>(slot);
         ringPublishedMilliseconds_ = milliseconds;
         (void)milliseconds;
      }
   }
   // A client that stopped presenting - a disconnect, a load screen that never
   // returns - leaves its last frame in the ring.  Past this window the capture
   // is the honest picture again, exactly as the depth attachment clears on a
   // stale producer.
   if (ringSlot_ >= 0 && GetTickCount64() - ringPublishedMilliseconds_ > 250) ringSlot_ = -1;
   return ringSlot_ >= 0 && ringView_[ringSlot_] != nullptr;
}

bool OverlayRender::acquire_ring_color()
{
   ringLive_ = false;
   const int slot = service_color_ring() ? ringSlot_ : -1;
   if (slot < 0 || !ringKey_[slot]) {
      // The colour source stays whatever import_color left: a failed ring
      // acquire must not keep the previous ring frame's scaling flags.
      set_source_size(colorWidth_, colorHeight_);
      return false;
   }
   // Bounded, and a miss is a skipped frame, never a stall: the capture path is
   // already presenting behind this one.
   const HRESULT acquired = ringKey_[slot]->AcquireSync(0, 2);
   lastResult_ = acquired;
   // An abandoned mutex is owned, not busy: the previous owner died holding it,
   // so the slot is static and release_ring_color() gives the key back.
   if (acquired != S_OK && acquired != WAIT_ABANDONED) {
      set_source_size(colorWidth_, colorHeight_);
      return false;
   }
   ringHeld_ = slot;
   ringLive_ = true;
   sourceWidth_ = ringWidth_;
   sourceHeight_ = ringHeight_;
   downscale_ = ringWidth_ > width_ || ringHeight_ > height_;
   upscale_ = !downscale_ && (ringWidth_ != width_ || ringHeight_ != height_);
   return true;
}

void OverlayRender::release_ring_color()
{
   if (ringHeld_ < 0) return;
   if (ringKey_[ringHeld_]) ringKey_[ringHeld_]->ReleaseSync(0);
   ringHeld_ = -1;
}

ID3D11Texture2D *OverlayRender::resample_scene_depth(ID3D11ShaderResourceView *colourSrv,
   ID3D11ShaderResourceView *depthSrv, UINT sourceWidth, UINT sourceHeight,
   const int rect[4])
{
   (void)colourSrv;
   if (outputDepth_ == nullptr || outputDepthView_ == nullptr || vertex_ == nullptr
       || pixelDepthOnly_ == nullptr || screenBuffer_ == nullptr
       || depthSrv == nullptr || sourceWidth == 0 || sourceHeight == 0) return nullptr;
   int left = rect != nullptr ? rect[0] : 0;
   int top = rect != nullptr ? rect[1] : 0;
   int right = rect != nullptr ? rect[2] : static_cast<int>(sourceWidth);
   int bottom = rect != nullptr ? rect[3] : static_cast<int>(sourceHeight);
   if (right <= left || bottom <= top) {
      left = 0;
      top = 0;
      right = static_cast<int>(sourceWidth);
      bottom = static_cast<int>(sourceHeight);
   }
   if (left < 0) left = 0;
   if (top < 0) top = 0;
   if (right > static_cast<int>(sourceWidth)) right = static_cast<int>(sourceWidth);
   if (bottom > static_cast<int>(sourceHeight)) bottom = static_cast<int>(sourceHeight);
   if (right <= left || bottom <= top) return nullptr;
   const bool fullRect = (right - left == static_cast<int>(sourceWidth)
       && bottom - top == static_cast<int>(sourceHeight));
   // 1:1 full-rect fast path: direct GPU DMA copy with zero shader work, zero
   // colour traffic, and zero scratch render target (saves 8.3 MB VRAM and 4x BW).
   if (fullRect && sourceWidth == width_ && sourceHeight == height_) {
      Pointer<ID3D11Resource> depthRes;
      depthSrv->GetResource(depthRes.GetAddressOf());
      Pointer<ID3D11Texture2D> depthTex;
      if (depthRes && SUCCEEDED(depthRes.As(&depthTex)) && depthTex) {
         D3D11_TEXTURE2D_DESC ddesc{};
         depthTex->GetDesc(&ddesc);
         const bool formatCompat = ddesc.Format == DXGI_FORMAT_R32_TYPELESS
            || ddesc.Format == DXGI_FORMAT_R32_FLOAT
            || ddesc.Format == DXGI_FORMAT_D32_FLOAT;
         if (formatCompat && ddesc.Width == width_ && ddesc.Height == height_
             && ddesc.SampleDesc.Count == 1) {
            if (ddesc.MipLevels == 1 && ddesc.ArraySize == 1) {
               context_->CopyResource(outputDepth_.Get(), depthTex.Get());
            } else {
               context_->CopySubresourceRegion(outputDepth_.Get(), 0, 0, 0, 0,
                  depthTex.Get(), 0, nullptr);
            }
            return outputDepth_.Get();
         }
      }
   }
   float rectUV[4];
   if (fullRect) {
      rectUV[0] = 0.0f;
      rectUV[1] = 0.0f;
      rectUV[2] = 1.0f;
      rectUV[3] = 1.0f;
   } else {
      rectUV[0] = static_cast<float>(left) / static_cast<float>(sourceWidth);
      rectUV[1] = static_cast<float>(top) / static_cast<float>(sourceHeight);
      rectUV[2] = static_cast<float>(right - left) / static_cast<float>(sourceWidth);
      rectUV[3] = static_cast<float>(bottom - top) / static_cast<float>(sourceHeight);
   }
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context_->Map(screenBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return nullptr;
   const float sizes[16] = {static_cast<float>(width_), static_cast<float>(height_),
      0.0f, 0.0f,
      1.0f / static_cast<float>(sourceWidth), 1.0f / static_cast<float>(sourceHeight),
      0.0f, 1.0f,
      rectUV[0], rectUV[1], rectUV[2], rectUV[3],
      static_cast<float>(sourceWidth), static_cast<float>(sourceHeight),
      1.0f / static_cast<float>(sourceWidth), 1.0f / static_cast<float>(sourceHeight)};
   std::memcpy(mapped.pData, sizes, sizeof(sizes));
   context_->Unmap(screenBuffer_.Get(), 0);
   // Depth-only pass: binds zero colour RTVs (never touches presented slots and
   // requires no 8.3 MB scratch colour target).
   context_->OMSetRenderTargets(0, nullptr, outputDepthView_.Get());
   context_->OMSetDepthStencilState(depthState_.Get(), 0);
   context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
   context_->RSSetState(nullptr);
   context_->IASetInputLayout(nullptr);
   context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context_->GSSetShader(nullptr, nullptr, 0);
   context_->HSSetShader(nullptr, nullptr, 0);
   context_->DSSetShader(nullptr, nullptr, 0);
   context_->CSSetShader(nullptr, nullptr, 0);
   context_->VSSetShader(vertex_.Get(), nullptr, 0);
   context_->PSSetShader(pixelDepthOnly_.Get(), nullptr, 0);
   ID3D11ShaderResourceView *resources[] = {nullptr, depthSrv, nullptr};
   context_->PSSetShaderResources(0, 3, resources);
   ID3D11SamplerState *samplers[] = {sampler_.Get(), pointSampler_.Get()};
   context_->PSSetSamplers(0, 2, samplers);
   ID3D11Buffer *screenBuffer = screenBuffer_.Get();
   context_->PSSetConstantBuffers(0, 1, &screenBuffer);
   const D3D11_VIEWPORT full{0.0f, 0.0f, static_cast<FLOAT>(width_), static_cast<FLOAT>(height_), 0.0f, 1.0f};
   context_->RSSetViewports(1, &full);
   context_->Draw(3, 0);
   context_->OMSetRenderTargets(0, nullptr, nullptr);
   ID3D11ShaderResourceView *none[3] = {nullptr, nullptr, nullptr};
   context_->PSSetShaderResources(0, 3, none);
   return outputDepth_.Get();
}

void OverlayRender::release_under_ui_mv_targets()
{
   underUiMvRtv_.Reset();
   underUiMvTexture_.Reset();
   underUiMvFrameReady_ = false;
   underUiMvTextureReady_ = false;
   underUiServicedThisDraw_ = false;
}

bool OverlayRender::ensure_under_ui_mv_targets()
{
   if (device_ == nullptr || width_ == 0 || height_ == 0) return false;
   if (underUiMvTexture_ != nullptr) {
      D3D11_TEXTURE2D_DESC existing{};
      underUiMvTexture_->GetDesc(&existing);
      if (existing.Width == width_ && existing.Height == height_) return true;
      release_under_ui_mv_targets();
   }
   D3D11_TEXTURE2D_DESC desc{};
   desc.Width = width_;
   desc.Height = height_;
   desc.MipLevels = 1;
   desc.ArraySize = 1;
   desc.Format = DXGI_FORMAT_R16G16_FLOAT;
   desc.SampleDesc.Count = 1;
   desc.Usage = D3D11_USAGE_DEFAULT;
   desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
   Pointer<ID3D11Texture2D> texture;
   Pointer<ID3D11RenderTargetView> rtv;
   if (FAILED(device_->CreateTexture2D(&desc, nullptr, texture.GetAddressOf()))
       || FAILED(device_->CreateRenderTargetView(texture.Get(), nullptr, rtv.GetAddressOf()))) {
      return false;
   }
   underUiMvTexture_ = texture;
   underUiMvRtv_ = rtv;
   return true;
}

bool OverlayRender::prepare_under_ui_motion(std::uint64_t frame, bool depthReady, bool renderTexture)
{
   underUiMvTextureReady_ = false;
   underUiMvSequence_ = frame;
   underUiMvFrameReady_ = true;
   underUiServicedThisDraw_ = true;
   underUiMvFrame_ = underUiCameraHistory_.update(cameraInput_, true, frame,
      static_cast<std::uint64_t>(GetTickCount64()), depthReady);
   if (!renderTexture || !depthReady || outputDepthSrv_ == nullptr || mvPixel_ == nullptr
       || mvBuffer_ == nullptr || vertex_ == nullptr || depthOffState_ == nullptr
       || !ensure_under_ui_mv_targets()) {
      return false;
   }
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context_->Map(mvBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
      return false;
   }
   float values[44]{};
   fill_mv_constants(values, underUiMvFrame_, width_, height_, width_, height_);
   std::memcpy(mapped.pData, values, sizeof(values));
   context_->Unmap(mvBuffer_.Get(), 0);

   ID3D11RenderTargetView *target = underUiMvRtv_.Get();
   context_->OMSetRenderTargets(1, &target, nullptr);
   context_->OMSetDepthStencilState(depthOffState_.Get(), 0);
   context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
   context_->RSSetState(nullptr);
   context_->IASetInputLayout(nullptr);
   context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context_->GSSetShader(nullptr, nullptr, 0);
   context_->HSSetShader(nullptr, nullptr, 0);
   context_->DSSetShader(nullptr, nullptr, 0);
   context_->CSSetShader(nullptr, nullptr, 0);
   context_->VSSetShader(vertex_.Get(), nullptr, 0);
   context_->PSSetShader(mvPixel_.Get(), nullptr, 0);
   ID3D11ShaderResourceView *depthSrv = outputDepthSrv_.Get();
   context_->PSSetShaderResources(0, 1, &depthSrv);
   ID3D11Buffer *constant = mvBuffer_.Get();
   context_->PSSetConstantBuffers(0, 1, &constant);
   const D3D11_VIEWPORT full{0.0f, 0.0f, static_cast<FLOAT>(width_), static_cast<FLOAT>(height_), 0.0f, 1.0f};
   context_->RSSetViewports(1, &full);
   context_->Draw(3, 0);
   context_->OMSetRenderTargets(0, nullptr, nullptr);
   ID3D11ShaderResourceView *noResource = nullptr;
   context_->PSSetShaderResources(0, 1, &noResource);
   underUiMvTextureReady_ = true;
   return true;
}

bool OverlayRender::blit_srv_to_rtv(ID3D11ShaderResourceView *srcSrv,
   ID3D11RenderTargetView *dstRtv, UINT dstW, UINT dstH, bool bilinear)
{
   if (srcSrv == nullptr || dstRtv == nullptr || dstW == 0 || dstH == 0) return false;
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context_->Map(screenBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
      return false;
   }
   const float sizes[16] = {
      static_cast<float>(dstW), static_cast<float>(dstH),
      0.0f, 0.0f,
      1.0f / static_cast<float>(width_), 1.0f / static_cast<float>(height_),
      0.0f, 0.0f,
      0.0f, 0.0f, 1.0f, 1.0f,
      0.0f, 0.0f, 0.0f, 0.0f};
   std::memcpy(mapped.pData, sizes, sizeof(sizes));
   context_->Unmap(screenBuffer_.Get(), 0);
   context_->OMSetRenderTargets(1, &dstRtv, nullptr);
   context_->OMSetDepthStencilState(depthOffState_.Get(), 0);
   context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
   context_->RSSetState(nullptr);
   context_->IASetInputLayout(nullptr);
   context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context_->GSSetShader(nullptr, nullptr, 0);
   context_->HSSetShader(nullptr, nullptr, 0);
   context_->DSSetShader(nullptr, nullptr, 0);
   context_->CSSetShader(nullptr, nullptr, 0);
   context_->VSSetShader(vertex_.Get(), nullptr, 0);
   context_->PSSetShader(bilinear ? pixel_.Get() : pixelFinal_.Get(), nullptr, 0);
   ID3D11ShaderResourceView *srvs[3] = {srcSrv, nullptr, nullptr};
   context_->PSSetShaderResources(0, 3, srvs);
   ID3D11SamplerState *samplers[2] = {sampler_.Get(), pointSampler_.Get()};
   context_->PSSetSamplers(0, 2, samplers);
   ID3D11Buffer *cb = screenBuffer_.Get();
   context_->PSSetConstantBuffers(0, 1, &cb);
   const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<FLOAT>(dstW), static_cast<FLOAT>(dstH), 0.0f, 1.0f};
   context_->RSSetViewports(1, &vp);
   context_->Draw(3, 0);
   context_->OMSetRenderTargets(0, nullptr, nullptr);
   ID3D11ShaderResourceView *clearSrvs[3] = {nullptr, nullptr, nullptr};
   context_->PSSetShaderResources(0, 3, clearSrvs);
   return true;
}

void OverlayRender::reset_perf_half_targets()
{
   perfHalfColourSrv_.Reset();
   perfHalfColourRtv_.Reset();
   perfHalfColour_.Reset();
   perfHalfDepthSrv_.Reset();
   perfHalfDepthDsv_.Reset();
   perfHalfDepth_.Reset();
   perfHalfWidth_ = 0;
   perfHalfHeight_ = 0;
}

bool OverlayRender::ensure_perf_half_targets(UINT fullW, UINT fullH)
{
   if (!device_ || fullW == 0 || fullH == 0) return false;
   const UINT halfW = (std::max)(320u, fullW / 2u);
   const UINT halfH = (std::max)(180u, fullH / 2u);
   if (perfHalfColour_ && perfHalfDepth_ && perfHalfWidth_ == halfW && perfHalfHeight_ == halfH) {
      return true;
   }
   reset_perf_half_targets();
   D3D11_TEXTURE2D_DESC cDesc{};
   cDesc.Width = halfW;
   cDesc.Height = halfH;
   cDesc.MipLevels = 1;
   cDesc.ArraySize = 1;
   cDesc.Format = InteropPresenter::kFormat;
   cDesc.SampleDesc.Count = 1;
   cDesc.Usage = D3D11_USAGE_DEFAULT;
   cDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
   if (!succeeded(device_->CreateTexture2D(&cDesc, nullptr, perfHalfColour_.GetAddressOf()))
       || !succeeded(device_->CreateRenderTargetView(perfHalfColour_.Get(), nullptr, perfHalfColourRtv_.GetAddressOf()))
       || !succeeded(device_->CreateShaderResourceView(perfHalfColour_.Get(), nullptr, perfHalfColourSrv_.GetAddressOf()))) {
      reset_perf_half_targets();
      return false;
   }
   D3D11_TEXTURE2D_DESC dDesc{};
   dDesc.Width = halfW;
   dDesc.Height = halfH;
   dDesc.MipLevels = 1;
   dDesc.ArraySize = 1;
   dDesc.Format = DXGI_FORMAT_R32_TYPELESS;
   dDesc.SampleDesc.Count = 1;
   dDesc.Usage = D3D11_USAGE_DEFAULT;
   dDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
   D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
   dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
   dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
   D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
   srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
   srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
   srvDesc.Texture2D.MipLevels = 1;
   if (!succeeded(device_->CreateTexture2D(&dDesc, nullptr, perfHalfDepth_.GetAddressOf()))
       || !succeeded(device_->CreateDepthStencilView(perfHalfDepth_.Get(), &dsvDesc, perfHalfDepthDsv_.GetAddressOf()))
       || !succeeded(device_->CreateShaderResourceView(perfHalfDepth_.Get(), &srvDesc, perfHalfDepthSrv_.GetAddressOf()))) {
      reset_perf_half_targets();
      return false;
   }
   perfHalfWidth_ = halfW;
   perfHalfHeight_ = halfH;
   return true;
}

bool OverlayRender::prepare_under_ui_half_res(ID3D11Texture2D *sceneColour, ID3D11Texture2D *sceneDepth,
   ID3D11Texture2D *&halfColourOut, ID3D11Texture2D *&halfDepthOut)
{
   halfColourOut = nullptr;
   halfDepthOut = nullptr;
   if (!device_ || !context_ || sceneColour == nullptr) return false;
   D3D11_TEXTURE2D_DESC desc{};
   sceneColour->GetDesc(&desc);
   if (!ensure_perf_half_targets(desc.Width, desc.Height)) return false;

   ID3D11ShaderResourceView *colourSrv = cached_scene_srv(sceneColour);
   if (colourSrv == nullptr) return false;
   if (!blit_srv_to_rtv(colourSrv, perfHalfColourRtv_.Get(), perfHalfWidth_, perfHalfHeight_, true)) {
      return false;
   }
   halfColourOut = perfHalfColour_.Get();

   if (sceneDepth != nullptr) {
      ID3D11ShaderResourceView *depthSrv = (sceneDepth == outputDepth_.Get())
         ? outputDepthSrv_.Get() : cached_scene_srv(sceneDepth);
      if (depthSrv != nullptr && screenBuffer_ && vertex_ && pixel_) {
         D3D11_MAPPED_SUBRESOURCE mapped{};
         if (SUCCEEDED(context_->Map(screenBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            const float sizes[16] = {
               static_cast<float>(perfHalfWidth_), static_cast<float>(perfHalfHeight_),
               0.0f, 0.0f,
               1.0f / static_cast<float>(desc.Width), 1.0f / static_cast<float>(desc.Height),
               0.0f, 1.0f,
               0.0f, 0.0f, 1.0f, 1.0f,
               static_cast<float>(desc.Width), static_cast<float>(desc.Height),
               1.0f / static_cast<float>(desc.Width), 1.0f / static_cast<float>(desc.Height)};
            std::memcpy(mapped.pData, sizes, sizeof(sizes));
            context_->Unmap(screenBuffer_.Get(), 0);
            context_->OMSetRenderTargets(0, nullptr, perfHalfDepthDsv_.Get());
            context_->OMSetDepthStencilState(depthState_.Get(), 0);
            context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
            context_->RSSetState(nullptr);
            context_->IASetInputLayout(nullptr);
            context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context_->GSSetShader(nullptr, nullptr, 0);
            context_->HSSetShader(nullptr, nullptr, 0);
            context_->DSSetShader(nullptr, nullptr, 0);
            context_->CSSetShader(nullptr, nullptr, 0);
            context_->VSSetShader(vertex_.Get(), nullptr, 0);
            // Use normalized-UV `pixel_` (not `pixelPointDepth_` which uses
            // unscaled Load(int3(pixel, 0)) for 1:1 full-res only).
            context_->PSSetShader(pixel_.Get(), nullptr, 0);
            ID3D11ShaderResourceView *srvs[3] = {colourSrv, depthSrv, nullptr};
            context_->PSSetShaderResources(0, 3, srvs);
            ID3D11SamplerState *samplers[2] = {sampler_.Get(), pointSampler_.Get()};
            context_->PSSetSamplers(0, 2, samplers);
            ID3D11Buffer *cb = screenBuffer_.Get();
            context_->PSSetConstantBuffers(0, 1, &cb);
            const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<FLOAT>(perfHalfWidth_),
               static_cast<FLOAT>(perfHalfHeight_), 0.0f, 1.0f};
            context_->RSSetViewports(1, &vp);
            context_->Draw(3, 0);
            context_->OMSetRenderTargets(0, nullptr, nullptr);
            ID3D11ShaderResourceView *clearSrvs[3] = {nullptr, nullptr, nullptr};
            context_->PSSetShaderResources(0, 3, clearSrvs);
            halfDepthOut = perfHalfDepth_.Get();
         }
      }
   }
   return true;
}

bool OverlayRender::finish_under_ui_half_res(ID3D11Texture2D *sceneColour, bool sharpen)
{
   if (!device_ || !context_ || sceneColour == nullptr || !perfHalfColourSrv_) return false;
   D3D11_TEXTURE2D_DESC desc{};
   sceneColour->GetDesc(&desc);
   ID3D11RenderTargetView *dstRtv = cached_scene_rtv(sceneColour);
   if (dstRtv == nullptr || !screenBuffer_ || !vertex_ || !pixel_) return false;
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context_->Map(screenBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
      return false;
   }
   // Bilinear (+ optional unsharp-mask) upscale from half-res back to full native resolution.
   // Must use `pixel_` (linearSampler UV) rather than `pixelFinal_` (SCENE_POINT Load).
   const float sizes[16] = {
      static_cast<float>(desc.Width), static_cast<float>(desc.Height),
      sharpen ? 1.0f : 0.0f, 0.0f,
      1.0f / static_cast<float>(perfHalfWidth_), 1.0f / static_cast<float>(perfHalfHeight_),
      0.0f, 0.0f,
      0.0f, 0.0f, 1.0f, 1.0f,
      0.0f, 0.0f, 0.0f, 0.0f};
   std::memcpy(mapped.pData, sizes, sizeof(sizes));
   context_->Unmap(screenBuffer_.Get(), 0);
   context_->OMSetRenderTargets(1, &dstRtv, nullptr);
   context_->OMSetDepthStencilState(depthOffState_.Get(), 0);
   context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
   context_->RSSetState(nullptr);
   context_->IASetInputLayout(nullptr);
   context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context_->GSSetShader(nullptr, nullptr, 0);
   context_->HSSetShader(nullptr, nullptr, 0);
   context_->DSSetShader(nullptr, nullptr, 0);
   context_->CSSetShader(nullptr, nullptr, 0);
   context_->VSSetShader(vertex_.Get(), nullptr, 0);
   context_->PSSetShader(pixel_.Get(), nullptr, 0);
   ID3D11ShaderResourceView *srvs[3] = {perfHalfColourSrv_.Get(), nullptr, nullptr};
   context_->PSSetShaderResources(0, 3, srvs);
   ID3D11SamplerState *samplers[2] = {sampler_.Get(), pointSampler_.Get()};
   context_->PSSetSamplers(0, 2, samplers);
   ID3D11Buffer *cb = screenBuffer_.Get();
   context_->PSSetConstantBuffers(0, 1, &cb);
   const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<FLOAT>(desc.Width), static_cast<FLOAT>(desc.Height), 0.0f, 1.0f};
   context_->RSSetViewports(1, &vp);
   context_->Draw(3, 0);
   context_->OMSetRenderTargets(0, nullptr, nullptr);
   ID3D11ShaderResourceView *clearSrvs[3] = {nullptr, nullptr, nullptr};
   context_->PSSetShaderResources(0, 3, clearSrvs);
   return true;
}

void OverlayRender::clear_cached_scene_views()
{
   for (auto &entry : sceneViewCache_) {
      entry.srv.Reset();
      entry.rtv.Reset();
      entry.texture = nullptr;
   }
   sceneViewCacheNext_ = 0;
}

ID3D11ShaderResourceView *OverlayRender::cached_scene_srv(ID3D11Texture2D *tex)
{
   if (tex == nullptr || !device_) return nullptr;
   for (auto &entry : sceneViewCache_) {
      if (entry.texture == tex) {
         if (!entry.srv) {
            if (FAILED(device_->CreateShaderResourceView(tex, nullptr, entry.srv.GetAddressOf()))) {
               return nullptr;
            }
         }
         return entry.srv.Get();
      }
   }
   auto &slot = sceneViewCache_[sceneViewCacheNext_];
   sceneViewCacheNext_ = (sceneViewCacheNext_ + 1) % kSceneViewCacheSize;
   slot.srv.Reset();
   slot.rtv.Reset();
   slot.texture = tex;
   if (FAILED(device_->CreateShaderResourceView(tex, nullptr, slot.srv.GetAddressOf()))) {
      slot.texture = nullptr;
      return nullptr;
   }
   return slot.srv.Get();
}

ID3D11RenderTargetView *OverlayRender::cached_scene_rtv(ID3D11Texture2D *tex)
{
   if (tex == nullptr || !device_) return nullptr;
   for (auto &entry : sceneViewCache_) {
      if (entry.texture == tex) {
         if (!entry.rtv) {
            if (FAILED(device_->CreateRenderTargetView(tex, nullptr, entry.rtv.GetAddressOf()))) {
               return nullptr;
            }
         }
         return entry.rtv.Get();
      }
   }
   auto &slot = sceneViewCache_[sceneViewCacheNext_];
   sceneViewCacheNext_ = (sceneViewCacheNext_ + 1) % kSceneViewCacheSize;
   slot.srv.Reset();
   slot.rtv.Reset();
   slot.texture = tex;
   if (FAILED(device_->CreateRenderTargetView(tex, nullptr, slot.rtv.GetAddressOf()))) {
      slot.texture = nullptr;
      return nullptr;
   }
   return slot.rtv.Get();
}

bool OverlayRender::draw_standalone_motion(ID3D11RenderTargetView *mvRtv,
   ID3D11RenderTargetView *depthRtv, const MotionVectorFrame &uMv, UINT renderW, UINT renderH)
{
   if (mvRtv == nullptr || depthRtv == nullptr || mvPixel_ == nullptr || mvBuffer_ == nullptr
       || outputDepthSrv_ == nullptr || vertex_ == nullptr || depthOffState_ == nullptr) {
      return false;
   }
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context_->Map(mvBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
   float values[44]{};
   fill_mv_constants(values, uMv, renderW, renderH, width_, height_);
   std::memcpy(mapped.pData, values, sizeof(values));
   context_->Unmap(mvBuffer_.Get(), 0);
   ID3D11RenderTargetView *targets[2] = {mvRtv, depthRtv};
   context_->OMSetRenderTargets(2, targets, nullptr);
   context_->OMSetDepthStencilState(depthOffState_.Get(), 0);
   context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
   context_->RSSetState(nullptr);
   context_->IASetInputLayout(nullptr);
   context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context_->GSSetShader(nullptr, nullptr, 0);
   context_->HSSetShader(nullptr, nullptr, 0);
   context_->DSSetShader(nullptr, nullptr, 0);
   context_->CSSetShader(nullptr, nullptr, 0);
   context_->VSSetShader(vertex_.Get(), nullptr, 0);
   context_->PSSetShader(mvPixel_.Get(), nullptr, 0);
   ID3D11ShaderResourceView *depthSrv = outputDepthSrv_.Get();
   context_->PSSetShaderResources(0, 1, &depthSrv);
   ID3D11Buffer *constant = mvBuffer_.Get();
   context_->PSSetConstantBuffers(0, 1, &constant);
   const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<FLOAT>(renderW), static_cast<FLOAT>(renderH), 0.0f, 1.0f};
   context_->RSSetViewports(1, &vp);
   context_->Draw(3, 0);
   ID3D11RenderTargetView *clearTargets[2] = {nullptr, nullptr};
   context_->OMSetRenderTargets(2, clearTargets, nullptr);
   ID3D11ShaderResourceView *clearSrv = nullptr;
   context_->PSSetShaderResources(0, 1, &clearSrv);
   return true;
}

bool OverlayRender::run_under_ui_dlaa(ID3D11Texture2D *sceneColour, std::uint64_t frame)
{
   if (!dlaaLiveEnabled_ || !interop_active() || !presenter_ || !presenter_->dlaa_supported()
       || sceneColour == nullptr || outputDepthSrv_ == nullptr
       || mvPixel_ == nullptr || mvBuffer_ == nullptr || vertex_ == nullptr
       || pixelFinal_ == nullptr || screenBuffer_ == nullptr) {
      underUiDlaaActive_ = false;
      return false;
   }
   D3D11_TEXTURE2D_DESC sceneDesc{};
   sceneColour->GetDesc(&sceneDesc);
   if (sceneDesc.Width != width_ || sceneDesc.Height != height_) {
      underUiDlaaActive_ = false;
      return false;
   }

   InteropPresenter::StandaloneDlaaView view{};
   if (!presenter_->begin_standalone_dlaa(view)) {
      underUiDlaaActive_ = false;
      return false;
   }

   auto blit_scaled = [&](ID3D11ShaderResourceView *srcSrv, ID3D11RenderTargetView *dstRtv,
      UINT dstW, UINT dstH, bool bilinear) -> bool {
      return blit_srv_to_rtv(srcSrv, dstRtv, dstW, dstH, bilinear);
   };

   UINT renderW = width_;
   UINT renderH = height_;
   UINT outW = width_;
   UINT outH = height_;
   compute_upscale_dimensions(upscaleMode_, width_, height_, renderW, renderH, outW, outH);
   const bool scaledDown = (renderW != width_ || renderH != height_);

   // 1. Copy/downsample pre-UI 3D scene colour into the shared D3D11->D3D12 input texture.
   if (!scaledDown && sceneDesc.Format == InteropPresenter::kFormat) {
      context_->CopyResource(view.colour, sceneColour);
   } else {
      ID3D11ShaderResourceView *srcSrv = cached_scene_srv(sceneColour);
      if (srcSrv == nullptr || !blit_scaled(srcSrv, view.colourRtv, renderW, renderH, scaledDown)) {
         presenter_->cancel_standalone_dlaa();
         underUiDlaaActive_ = false;
         return false;
      }
   }

   // 2. Compute 0-lag motion vectors + R32_FLOAT depth at renderW x renderH.
   MotionVectorFrame uMv;
   if (underUiMvFrameReady_ && underUiMvSequence_ == frame) {
      uMv = underUiMvFrame_;
   } else {
      uMv = underUiCameraHistory_.update(cameraInput_, true, frame,
         static_cast<std::uint64_t>(GetTickCount64()), true);
   }
   if (!scaledDown && underUiMvTextureReady_ && underUiMvSequence_ == frame
       && underUiMvTexture_ && outputDepth_ && view.mv != nullptr && view.depth != nullptr) {
      // Reuse already-rendered Under-UI MV texture + outputDepth_ via DMA copy (0 PS work!).
      context_->CopyResource(view.mv, underUiMvTexture_.Get());
      context_->CopyResource(view.depth, outputDepth_.Get());
   } else {
      if (scaledDown) {
         const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
         context_->ClearRenderTargetView(view.mvRtv, zero);
         context_->ClearRenderTargetView(view.depthRtv, zero);
      }
      (void)draw_standalone_motion(view.mvRtv, view.depthRtv, uMv, renderW, renderH);
   }

   // 3. Evaluate NVIDIA DLSS or AMD FSR 3.1 on D3D12.
   InteropPresenter::PresentParams params{};
   params.newColour = true;
   params.reset = uMv.reset;
   params.hasDepth = uMv.has_depth;
   params.dlaaEnabled = true;
   params.upscaleMode = upscaleMode_;
   params.renderWidth = renderW;
   params.renderHeight = renderH;
   params.mvFrame = &uMv;
   params.currentCamera = &underUiCameraHistory_.current();
   params.previousCamera = &underUiCameraHistory_.previous();
   params.hasPreviousCamera = uMv.previous_valid;
   const bool ran = presenter_->finish_standalone_dlaa(params);

   // 4. Copy the upscaled/antialiased 3D scene back into Roblox's pre-UI scene target.
   if (ran) {
      if (sceneDesc.Format == InteropPresenter::kFormat) {
         context_->CopyResource(sceneColour, view.out);
      } else {
         ID3D11RenderTargetView *dstRtv = cached_scene_rtv(sceneColour);
         if (dstRtv != nullptr) {
            (void)blit_scaled(view.outSrv, dstRtv, width_, height_, false);
         }
      }
   }
   underUiDlaaActive_ = ran;
   return ran;
}

bool OverlayRender::raytracing_available() const
{
   return interop_active() && presenter_ != nullptr && presenter_->raytracing_supported();
}

const char *OverlayRender::raytracing_status() const
{
   return presenter_ != nullptr ? presenter_->raytracing_status() : "unavailable";
}

UINT OverlayRender::raytracing_keyframes() const
{
   return presenter_ != nullptr ? presenter_->raytracing_keyframes() : 0u;
}

bool OverlayRender::run_under_ui_weather_pre(ID3D11Texture2D *sceneColour, ID3D11Texture2D *depthTexture, float timeSeconds)
{
   if (device_ == nullptr || context_ == nullptr || sceneColour == nullptr) return false;
   if (!weatherSystem_.wants_pre_fx()) return false;
   WeatherCameraState cam{};
   if (cameraInput_.valid) {
      cam.right[0] = cameraInput_.world_to_view[0];
      cam.right[1] = cameraInput_.world_to_view[1];
      cam.right[2] = cameraInput_.world_to_view[2];
      cam.up[0] = cameraInput_.world_to_view[4];
      cam.up[1] = cameraInput_.world_to_view[5];
      cam.up[2] = cameraInput_.world_to_view[6];
      cam.back[0] = cameraInput_.world_to_view[8];
      cam.back[1] = cameraInput_.world_to_view[9];
      cam.back[2] = cameraInput_.world_to_view[10];
      const float t0 = cameraInput_.world_to_view[3];
      const float t1 = cameraInput_.world_to_view[7];
      const float t2 = cameraInput_.world_to_view[11];
      cam.position[0] = -(cam.right[0] * t0 + cam.up[0] * t1 + cam.back[0] * t2);
      cam.position[1] = -(cam.right[1] * t0 + cam.up[1] * t1 + cam.back[1] * t2);
      cam.position[2] = -(cam.right[2] * t0 + cam.up[2] * t1 + cam.back[2] * t2);
      cam.projX = cameraInput_.projection_x;
      cam.projY = cameraInput_.projection_y;
      cam.nearPlane = cameraInput_.near_plane;
      cam.valid = true;
   }
   return weatherSystem_.apply_pre_fx(device_.Get(), context_.Get(), sceneColour, depthTexture, cam, timeSeconds);
}

bool OverlayRender::run_under_ui_weather_post(ID3D11Texture2D *sceneColour, ID3D11Texture2D *depthTexture, float timeSeconds)
{
   if (device_ == nullptr || context_ == nullptr || sceneColour == nullptr) return false;
   if (!weatherSystem_.wants_post_fx()) return false;
   WeatherCameraState cam{};
   if (cameraInput_.valid) {
      cam.right[0] = cameraInput_.world_to_view[0];
      cam.right[1] = cameraInput_.world_to_view[1];
      cam.right[2] = cameraInput_.world_to_view[2];
      cam.up[0] = cameraInput_.world_to_view[4];
      cam.up[1] = cameraInput_.world_to_view[5];
      cam.up[2] = cameraInput_.world_to_view[6];
      cam.back[0] = cameraInput_.world_to_view[8];
      cam.back[1] = cameraInput_.world_to_view[9];
      cam.back[2] = cameraInput_.world_to_view[10];
      const float t0 = cameraInput_.world_to_view[3];
      const float t1 = cameraInput_.world_to_view[7];
      const float t2 = cameraInput_.world_to_view[11];
      cam.position[0] = -(cam.right[0] * t0 + cam.up[0] * t1 + cam.back[0] * t2);
      cam.position[1] = -(cam.right[1] * t0 + cam.up[1] * t1 + cam.back[1] * t2);
      cam.position[2] = -(cam.right[2] * t0 + cam.up[2] * t1 + cam.back[2] * t2);
      cam.projX = cameraInput_.projection_x;
      cam.projY = cameraInput_.projection_y;
      cam.nearPlane = cameraInput_.near_plane;
      cam.valid = true;
   }
   return weatherSystem_.apply_post_fx(device_.Get(), context_.Get(), sceneColour, depthTexture, cam, timeSeconds);
}

bool OverlayRender::run_under_ui_raytracing(ID3D11Texture2D *sceneColour, std::uint64_t frame,
   const float *settings9, std::uint32_t rtLayerMask)
{
   underUiRayTraceTexture_ = nullptr;
   underUiRayTraceGiTexture_ = nullptr;
   if (!raytracing_available() || sceneColour == nullptr || outputDepthSrv_ == nullptr
       || mvPixel_ == nullptr || mvBuffer_ == nullptr || vertex_ == nullptr
       || depthOffState_ == nullptr || pixelFinal_ == nullptr || screenBuffer_ == nullptr) {
      return false;
   }
   D3D11_TEXTURE2D_DESC sceneDesc{};
   sceneColour->GetDesc(&sceneDesc);
   if (sceneDesc.Width != width_ || sceneDesc.Height != height_) return false;
   if (!underUiMvFrameReady_ || underUiMvSequence_ != frame || !underUiMvFrame_.has_depth
       || !underUiMvFrame_.current_valid || !underUiCameraHistory_.current().valid) {
      return false;
   }

   const bool needOut = (rtLayerMask == 0u);
   const bool needRtLayer = (rtLayerMask != 0u) && ((rtLayerMask & 1u) != 0u);
   const bool needRtGiLayer = (rtLayerMask & 2u) != 0u;
   InteropPresenter::StandaloneDlaaView view{};
   if (!presenter_->begin_standalone_raytracing(view, needOut, needRtLayer, needRtGiLayer)) return false;
   bool copiedIn = false;
   if (sceneDesc.Format == InteropPresenter::kFormat) {
      context_->CopyResource(view.colour, sceneColour);
      copiedIn = true;
   } else {
      ID3D11ShaderResourceView *srcSrv = cached_scene_srv(sceneColour);
      if (srcSrv != nullptr) {
         copiedIn = blit_srv_to_rtv(srcSrv, view.colourRtv, width_, height_, false);
      }
   }
   bool mvCopied = false;
   if (copiedIn) {
      if (underUiMvTextureReady_ && underUiMvSequence_ == frame
          && underUiMvTexture_ && outputDepth_ && view.mv != nullptr && view.depth != nullptr) {
         context_->CopyResource(view.mv, underUiMvTexture_.Get());
         context_->CopyResource(view.depth, outputDepth_.Get());
         mvCopied = true;
      } else {
         mvCopied = draw_standalone_motion(view.mvRtv, view.depthRtv, underUiMvFrame_, width_, height_);
      }
   }
   if (!copiedIn || !mvCopied) {
      presenter_->cancel_standalone_dlaa();
      return false;
   }

   InteropPresenter::PresentParams params{};
   params.newColour = true;
   params.reset = underUiMvFrame_.reset;
   params.hasDepth = underUiMvFrame_.has_depth;
   params.mvFrame = &underUiMvFrame_;
   params.currentCamera = &underUiCameraHistory_.current();
   params.previousCamera = &underUiCameraHistory_.previous();
   params.hasPreviousCamera = underUiMvFrame_.previous_valid;
   params.rtLayerMask = rtLayerMask;
   params.rtLayerOnly = rtLayerMask != 0u;
   if (settings9 != nullptr) {
      params.hasRayTracingSettings = true;
      params.rtReflectionStrength = settings9[0];
      params.rtRoughness = settings9[1];
      params.rtAoRadius = settings9[2];
      params.rtAoStrength = settings9[3];
      params.rtGiStrength = settings9[4];
      params.rtTemporalBlend = settings9[5];
      params.rtRayLength = settings9[6];
      params.rtAoSamples = static_cast<int>(settings9[7] + 0.5f);
      params.rtWorldCacheEnabled = settings9[8] > 0.5f;
   }
   const bool ran = presenter_->finish_standalone_raytracing(params);
   if (ran) {
      if (rtLayerMask != 0u) {
         if ((rtLayerMask & 1u) != 0u) underUiRayTraceTexture_ = view.rtLayer;
         if ((rtLayerMask & 2u) != 0u) underUiRayTraceGiTexture_ = view.rtGiLayer;
      } else if (sceneDesc.Format == InteropPresenter::kFormat) {
         context_->CopyResource(sceneColour, view.out);
      } else {
         ID3D11RenderTargetView *dstRtv = cached_scene_rtv(sceneColour);
         if (dstRtv != nullptr) {
            (void)blit_srv_to_rtv(view.outSrv, dstRtv, width_, height_, false);
         }
      }
   }
   return ran;
}

bool OverlayRender::run_under_ui_dlaa_and_raytracing(ID3D11Texture2D *sceneColour, std::uint64_t frame,
   const float *settings9, bool *dlaaRanOut, bool *rtRanOut, std::uint32_t rtLayerMask)
{
   if (dlaaRanOut != nullptr) *dlaaRanOut = false;
   if (rtRanOut != nullptr) *rtRanOut = false;
   underUiRayTraceTexture_ = nullptr;
   underUiRayTraceGiTexture_ = nullptr;
   // Fuse ALL upscale modes (NativeAA, Quality, Balanced, Performance, UltraPerf,
   // and 1.5x Supersample) with Hardware DXR in ONE D3D11->D3D12 submission:
   // eliminates the mid-frame Flush, fence stall, and 33.2 MB BGRA<->RGBA round-trip!
   const bool canFuse = dlaaLiveEnabled_ && (upscaleMode_ != UpscaleMode::Off)
      && raytracing_available() && presenter_ != nullptr && presenter_->dlaa_supported()
      && sceneColour != nullptr && outputDepthSrv_ != nullptr
      && mvPixel_ != nullptr && mvBuffer_ != nullptr && vertex_ != nullptr
      && depthOffState_ != nullptr && pixelFinal_ != nullptr && screenBuffer_ != nullptr
      && underUiMvFrameReady_ && underUiMvSequence_ == frame && underUiMvFrame_.has_depth
      && underUiMvFrame_.current_valid && underUiCameraHistory_.current().valid;
   if (!canFuse) {
      const bool dlaaRan = run_under_ui_dlaa(sceneColour, frame);
      const bool rtRan = run_under_ui_raytracing(sceneColour, frame, settings9, rtLayerMask);
      if (dlaaRanOut != nullptr) *dlaaRanOut = dlaaRan;
      if (rtRanOut != nullptr) *rtRanOut = rtRan;
      return rtRan;
   }

   D3D11_TEXTURE2D_DESC sceneDesc{};
   sceneColour->GetDesc(&sceneDesc);
   if (sceneDesc.Width != width_ || sceneDesc.Height != height_) {
      const bool dlaaRan = run_under_ui_dlaa(sceneColour, frame);
      const bool rtRan = run_under_ui_raytracing(sceneColour, frame, settings9, rtLayerMask);
      if (dlaaRanOut != nullptr) *dlaaRanOut = dlaaRan;
      if (rtRanOut != nullptr) *rtRanOut = rtRan;
      return rtRan;
   }

   UINT renderW = width_;
   UINT renderH = height_;
   UINT outW = width_;
   UINT outH = height_;
   compute_upscale_dimensions(upscaleMode_, width_, height_, renderW, renderH, outW, outH);
   const bool scaledDown = (renderW != width_ || renderH != height_);

   const bool needRtLayer = (rtLayerMask != 0u) && ((rtLayerMask & 1u) != 0u);
   const bool needRtGiLayer = (rtLayerMask & 2u) != 0u;
   InteropPresenter::StandaloneDlaaView view{};
   if (!presenter_->begin_standalone_raytracing(view, /*needOut=*/true, needRtLayer, needRtGiLayer, scaledDown)) {
      underUiDlaaActive_ = false;
      return false;
   }
   bool copiedIn = false;
   if (!scaledDown && sceneDesc.Format == InteropPresenter::kFormat) {
      context_->CopyResource(view.colour, sceneColour);
      copiedIn = true;
   } else {
      ID3D11ShaderResourceView *srcSrv = cached_scene_srv(sceneColour);
      if (srcSrv != nullptr) {
         copiedIn = blit_srv_to_rtv(srcSrv, view.colourRtv, renderW, renderH, scaledDown);
      }
   }
   bool mvReady = false;
   if (copiedIn) {
      // Full-res MV + Depth for Hardware DXR (and NativeAA / Supersample upscaler).
      if (underUiMvTextureReady_ && underUiMvSequence_ == frame
          && underUiMvTexture_ && outputDepth_ && view.mv != nullptr && view.depth != nullptr) {
         context_->CopyResource(view.mv, underUiMvTexture_.Get());
         context_->CopyResource(view.depth, outputDepth_.Get());
         mvReady = true;
      } else {
         mvReady = draw_standalone_motion(view.mvRtv, view.depthRtv, underUiMvFrame_, width_, height_);
      }
      // Scaled MV + Depth for Quality/Balanced/Performance/UltraPerf upscaler.
      if (mvReady && scaledDown && view.scaledMvRtv != nullptr && view.scaledDepthRtv != nullptr) {
         const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
         context_->ClearRenderTargetView(view.scaledMvRtv, zero);
         context_->ClearRenderTargetView(view.scaledDepthRtv, zero);
         mvReady = draw_standalone_motion(view.scaledMvRtv, view.scaledDepthRtv, underUiMvFrame_, renderW, renderH);
      }
   }
   if (!copiedIn || !mvReady) {
      presenter_->cancel_standalone_dlaa();
      underUiDlaaActive_ = false;
      return false;
   }

   InteropPresenter::PresentParams params{};
   params.newColour = true;
   params.reset = underUiMvFrame_.reset;
   params.hasDepth = underUiMvFrame_.has_depth;
   params.dlaaEnabled = true;
   params.upscaleMode = upscaleMode_;
   params.renderWidth = renderW;
   params.renderHeight = renderH;
   params.mvFrame = &underUiMvFrame_;
   params.currentCamera = &underUiCameraHistory_.current();
   params.previousCamera = &underUiCameraHistory_.previous();
   params.hasPreviousCamera = underUiMvFrame_.previous_valid;
   params.rtLayerMask = rtLayerMask;
   params.rtLayerOnly = rtLayerMask != 0u;
   if (settings9 != nullptr) {
      params.hasRayTracingSettings = true;
      params.rtReflectionStrength = settings9[0];
      params.rtRoughness = settings9[1];
      params.rtAoRadius = settings9[2];
      params.rtAoStrength = settings9[3];
      params.rtGiStrength = settings9[4];
      params.rtTemporalBlend = settings9[5];
      params.rtRayLength = settings9[6];
      params.rtAoSamples = static_cast<int>(settings9[7] + 0.5f);
      params.rtWorldCacheEnabled = settings9[8] > 0.5f;
   }

   bool dlaaRan = false;
   bool rtRan = false;
   const bool anyRan = presenter_->finish_standalone_dlaa_and_raytracing(params, &dlaaRan, &rtRan);
   const bool copySceneOut = rtLayerMask != 0u ? dlaaRan : anyRan;
   if (copySceneOut) {
      if (sceneDesc.Format == InteropPresenter::kFormat) {
         context_->CopyResource(sceneColour, view.out);
      } else {
         ID3D11RenderTargetView *dstRtv = cached_scene_rtv(sceneColour);
         if (dstRtv != nullptr) {
            (void)blit_srv_to_rtv(view.outSrv, dstRtv, width_, height_, false);
         }
      }
   }
   if (rtLayerMask != 0u && rtRan) {
      if ((rtLayerMask & 1u) != 0u) underUiRayTraceTexture_ = view.rtLayer;
      if ((rtLayerMask & 2u) != 0u) underUiRayTraceGiTexture_ = view.rtGiLayer;
   }
   underUiDlaaActive_ = dlaaRan;
   if (dlaaRanOut != nullptr) *dlaaRanOut = dlaaRan;
   if (rtRanOut != nullptr) *rtRanOut = rtRan;
   return rtRan;
}

bool OverlayRender::neural_available() const
{
   return presenter_ != nullptr && presenter_->neural_supported();
}

bool OverlayRender::neural_dlss5_available() const
{
   return presenter_ != nullptr && presenter_->neural_dlss5_available();
}

bool OverlayRender::neural_dlss5_active() const
{
   return presenter_ != nullptr && presenter_->neural_dlss5_active();
}

const char *OverlayRender::neural_status() const
{
   return presenter_ != nullptr ? presenter_->neural_status() : "unavailable";
}

UINT OverlayRender::neural_working_width() const
{
   return presenter_ != nullptr ? presenter_->neural_working_width() : 0u;
}

UINT OverlayRender::neural_working_height() const
{
   return presenter_ != nullptr ? presenter_->neural_working_height() : 0u;
}

bool OverlayRender::run_under_ui_neural(ID3D11Texture2D *sceneColour, std::uint64_t frame)
{
   if (neuralSettings_.enabled == 0u || !neural_available() || sceneColour == nullptr
       || pixelFinal_ == nullptr || screenBuffer_ == nullptr) {
      return false;
   }
   D3D11_TEXTURE2D_DESC sceneDesc{};
   sceneColour->GetDesc(&sceneDesc);
   if (sceneDesc.Width != width_ || sceneDesc.Height != height_) return false;

   InteropPresenter::StandaloneDlaaView view{};
   if (!presenter_->begin_standalone_neural(view)) return false;

   bool copiedIn = false;
   if (sceneDesc.Format == InteropPresenter::kFormat) {
      context_->CopyResource(view.colour, sceneColour);
      copiedIn = true;
   } else {
      ID3D11ShaderResourceView *srcSrv = cached_scene_srv(sceneColour);
      if (srcSrv != nullptr) {
         copiedIn = blit_srv_to_rtv(srcSrv, view.colourRtv, width_, height_, false);
      }
   }
   if (!copiedIn) {
      presenter_->cancel_standalone_dlaa();
      return false;
   }

   bool haveDepth = false;
   bool haveMv = false;
   if (outputDepthSrv_ != nullptr && view.mv != nullptr && view.depth != nullptr) {
      if (underUiMvTextureReady_ && underUiMvSequence_ == frame && underUiMvTexture_ && outputDepth_) {
         context_->CopyResource(view.mv, underUiMvTexture_.Get());
         context_->CopyResource(view.depth, outputDepth_.Get());
         haveDepth = underUiMvFrame_.has_depth;
         haveMv = underUiMvFrame_.previous_valid;
      } else if (underUiMvFrameReady_ && underUiMvSequence_ == frame
                 && draw_standalone_motion(view.mvRtv, view.depthRtv, underUiMvFrame_, width_, height_)) {
         haveDepth = underUiMvFrame_.has_depth;
         haveMv = underUiMvFrame_.previous_valid;
      } else if (outputDepth_ != nullptr) {
         context_->CopyResource(view.depth, outputDepth_.Get());
         const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
         if (view.mvRtv != nullptr) context_->ClearRenderTargetView(view.mvRtv, zero);
         haveDepth = true;
      }
   }

   InteropPresenter::PresentParams params{};
   params.newColour = true;
   params.reset = !haveMv || (underUiMvFrameReady_ && underUiMvFrame_.reset);
   params.hasDepth = haveDepth;
   params.mvFrame = (haveMv && underUiMvFrameReady_) ? &underUiMvFrame_ : nullptr;
   params.currentCamera = underUiCameraHistory_.current().valid ? &underUiCameraHistory_.current() : nullptr;
   params.cameraProjX = cameraInput_.valid ? cameraInput_.projection_x : 0.0f;
   params.cameraProjY = cameraInput_.valid ? cameraInput_.projection_y : 0.0f;
   params.cameraNearPlane = (cameraInput_.valid && cameraInput_.near_plane > 0.001f)
      ? cameraInput_.near_plane : 0.1f;

   const bool ran = presenter_->finish_standalone_neural(params, neuralSettings_);
   if (ran) {
      if (sceneDesc.Format == InteropPresenter::kFormat) {
         context_->CopyResource(sceneColour, view.out);
      } else {
         ID3D11RenderTargetView *dstRtv = cached_scene_rtv(sceneColour);
         if (dstRtv != nullptr) {
            (void)blit_srv_to_rtv(view.outSrv, dstRtv, width_, height_, false);
         }
      }
   }
   return ran;
}

bool OverlayRender::draw(bool depthReady, bool waitForRefresh, bool exposeDriverDepth)
{
   // Every key taken for this pass is returned on every exit, including a throw
   // from the menu or an engine entry point.
   struct KeyScope {
      OverlayRender *self;
      ~KeyScope()
      {
         self->release_held_colour();
         self->release_ring_color();
      }
   } keys{this};
   const bool interop = interop_active();
   if (interop) begin_interop_frame();
   if (interop && !interopPending_) return false;
   // PrismShade draws its menu through this swapchain, so a session with no colour yet
   // still has to present. One black pixel stands in until a frame arrives.
   if (!output_) return false;
   const bool ringColour = acquire_ring_color();
   directColour_ = ringColour;
   const bool newColour = (colorSequence_ != lastDrawnSequence_)
      || (ringColour && ringPublishSeen_ != lastRingPublishDrawn_);
   // Under-UI: the client stub already graded the scene below its UI, so the
   // colour imported here is final.  Keep the plain copy/resample pass for it,
   // draw the menu, and skip the engine chain.  In the D3D12 bridge, frame
   // generation is disabled too (via menuOpen below): the client composite is
   // async-graded and the graded scene can lag a frame behind the depth/camera
   // motion vectors, so DLSS-G over it warps/flickers composite frames.
   const bool underUi = under_ui_active();
   const bool underUiServicedThisPass = underUiServicedThisDraw_;
   underUiServicedThisDraw_ = false;
   const bool haveDepthForMv = (clientColour_ && pairedDepthSrv_ != nullptr)
      || (!clientColour_ && depthReady && (sharedDepthSrv_ != nullptr || depthView_ != nullptr));
   if (interop && motionVectorsEnabled_) {
      // Camera history advances only on a genuinely new client frame; duplicate
      // or paused draws reuse the previous frame's reset flag and matrices.
      // Under-UI services scene_request(T+1) (reading camera T+1) before draw()
      // presents the already-completed colour(T), so use the previous under-UI
      // camera when a fresh scene request was just serviced this pass to keep
      // motion vectors locked to colour(T) instead of leading by 1 frame.
      const CameraInput &mvCam = (underUi && underUiServicedThisPass
         && underUiCameraHistory_.previous().valid)
         ? underUiCameraHistory_.previous().input
         : cameraInput_;
      const std::uint64_t mvSeq = ringColour ? ringPublishSeen_ : colorSequence_;
      mvFrame_ = cameraHistory_.update(mvCam, newColour, mvSeq,
         static_cast<std::uint64_t>(GetTickCount64()), haveDepthForMv);
   }
   const bool postUiUpscale = dlaaLiveEnabled_ && !(underUi && (underUiDlaaActive_ || performanceMode_));
   // Auto-bypass FrameGen when Roblox's true frame rate is already near the
   // display's refresh rate, with hysteresis + 500 ms dwell so it never flickers.
   if (frameGenAutoBypass_ && frameGenLiveEnabled_ && displayRefreshMs_ > 0.0
       && clientFrameIntervalMs_ > 0.0) {
      const ULONGLONG nowTick = GetTickCount64();
      const bool wantBypass = fgAutoBypassActive_
         ? (clientFrameIntervalMs_ < displayRefreshMs_ * 1.28)
         : (clientFrameIntervalMs_ <= displayRefreshMs_ * 1.12);
      if (wantBypass != fgAutoBypassActive_) {
         if (fgAutoBypassCandidateSince_ == 0) {
            fgAutoBypassCandidateSince_ = nowTick;
         } else if (nowTick - fgAutoBypassCandidateSince_ >= 500) {
            fgAutoBypassActive_ = wantBypass;
            fgAutoBypassCandidateSince_ = 0;
         }
      } else {
         fgAutoBypassCandidateSince_ = 0;
      }
   } else {
      fgAutoBypassActive_ = false;
      fgAutoBypassCandidateSince_ = 0;
   }
   const bool fgEffectiveEnabled = frameGenLiveEnabled_ && !fgAutoBypassActive_;
   const bool fgPausedByState = menuOpen_ || (underUi && !frameGenAllowUnderUi_) || fgAutoBypassActive_;
   const bool overUiNeural = !underUi && !performanceMode_ && neuralSettings_.enabled != 0u
      && presenter_ != nullptr && presenter_->neural_supported();
   const bool needPresentMv = interop && motionVectorsEnabled_
      && (mvDebug_ || postUiUpscale || overUiNeural
          || (fgEffectiveEnabled && !fgPausedByState && presenter_->frame_gen_backend_active()));
   auto present_interop = [&]() {
      LARGE_INTEGER presentStart{};
      LARGE_INTEGER presentEnd{};
      QueryPerformanceCounter(&presentStart);
      InteropPresenter::PresentParams params{};
      params.waitForRefresh = waitForRefresh;
      params.newColour = newColour;
      params.reset = mvFrame_.reset;
      params.hasDepth = mvFrame_.has_depth;
      // Pause FG while the interactive Home menu is open; allow during Under-UI
      // when configured by the user.
      params.menuOpen = fgPausedByState;
      params.uiHasContent = lastUiHasContent_;
      params.frameGenEnabled = fgEffectiveEnabled;
      // When Under-UI DLSS/FSR is already running on the pre-UI 3D scene before
      // Roblox draws its UI, skip post-UI upscaling so Roblox's HUD stays crisp.
      params.dlaaEnabled = postUiUpscale;
      params.upscaleMode = postUiUpscale ? upscaleMode_ : UpscaleMode::Off;
      params.numFramesToGenerate = frameGenNumToGenerate_;
      params.mvFrame = &mvFrame_;
      params.currentCamera = &cameraHistory_.current();
      params.previousCamera = &cameraHistory_.previous();
      params.hasPreviousCamera = mvFrame_.previous_valid;
      if (overUiNeural) {
         params.hasNeuralSettings = true;
         params.neuralSettings = neuralSettings_;
         params.cameraProjX = cameraInput_.valid ? cameraInput_.projection_x : 0.0f;
         params.cameraProjY = cameraInput_.valid ? cameraInput_.projection_y : 0.0f;
         params.cameraNearPlane = (cameraInput_.valid && cameraInput_.near_plane > 0.001f)
            ? cameraInput_.near_plane : 0.1f;
      }
      lastResult_ = presenter_->present(params);
      QueryPerformanceCounter(&presentEnd);
      presentCallMs_ = static_cast<double>(presentEnd.QuadPart - presentStart.QuadPart) * 1000.0
         / qpc_frequency();
      if (SUCCEEDED(lastResult_)) ++presented_;
      interopPending_ = false;
   };
   if (!blankView_) {
      D3D11_TEXTURE2D_DESC blank{};
      blank.Width = blank.Height = 1;
      blank.MipLevels = blank.ArraySize = 1;
      blank.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      blank.SampleDesc.Count = 1;
      blank.Usage = D3D11_USAGE_IMMUTABLE;
      blank.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      const std::uint32_t pixel = 0xFF000000u;
      D3D11_SUBRESOURCE_DATA data{};
      data.pSysMem = &pixel;
      data.SysMemPitch = sizeof(pixel);
      if (succeeded(device_->CreateTexture2D(&blank, &data, blank_.GetAddressOf()))) {
         device_->CreateShaderResourceView(blank_.Get(), nullptr, blankView_.GetAddressOf());
      }
   }
   // The client's own frame, written into a surface this process owns: one hop,
   // no capture.  A client that has not attached, or a slot whose key is held,
   // falls back to the capture that is already running.
   const bool haveColour = colorView_ != nullptr;
   ID3D11ShaderResourceView *colour = ringColour ? ringView_[ringSlot_].Get()
      : haveColour ? colorView_.Get() : blankView_.Get();
   // The full-screen triangle overwrites every output pixel and writes alpha 1,
   // so no full-frame render-target clear is needed here.
   // The attachment is only wiped when there is no real surface to write into
   // it. With one, a frame that does not carry a fresh take keeps the previous
   // depth instead of being cleared to 1.0 and then rewritten a frame later -
   // that clear-and-refill was another way the image could flip.
   depthFresh_ = depthReady;
   exposeDepth_ = exposeDriverDepth;
   // The copy runs whenever a producer exists, even while the attachment is
   // withheld: PrismShade must sample a private surface, never the client's live
   // one, which it writes at the same time.
   const bool haveShared = depthReady && sharedDepthSrv_ != nullptr;
   // Keep the previous depth when a paired client depth was imported; only
   // clear when there is no depth source and nothing to keep.
   if (!haveShared && pairedDepthSrv_ == nullptr && !clientColour_) {
      context_->ClearDepthStencilView(outputDepthView_.Get(), D3D11_CLEAR_DEPTH, 1, 0);
   }
   // A client colour frame with no paired depth must never be drawn over the
   // previous frame's depth: that is colour N against depth N-1. Clear the
   // attachment to the far plane so this frame has no stale scene depth.
   if (clientColour_ && pairedDepthSrv_ == nullptr) {
      context_->ClearDepthStencilView(outputDepthView_.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
   }
   // Validate the depth the effects are about to sample, on the GPU.  The probe
   // sets its own targets, viewport and shaders and unbinds them again, so the
   // frame's own setup below overwrites whatever it left behind.
   // The picker is the same one PrismShade's effects use: the client's shared
   // surface when one has ever been published, the uploaded take otherwise.
   //
   // It used to re-decide per frame, and a frame that missed the producer's key
   // inside the bounded key wait fell back to the uploaded stand-in.  With
   // the key alternating under a multisampled client that is a depth image
   // swapping between the real surface and a 640x360 reconstruction every other
   // frame, which is the flicker.  Once a shared surface exists it is the only
   // source; a missed key costs one frame of the same surface, never a different
   // depth.
   // The capture path presents colour one frame after the client drew it, so the
   // depth that belongs to the colour on screen is the previous frame's, not this
   // one's. Output scaling used to be the only path that held it back; the window
   // capture is always behind, so the pair is kept on the same frame on every path
   // where the depth attachment matches the client surface.
   // The held copy is created lazily now: it has to match the client's shape,
   // which is only known from the shared surface itself.
   // Held copy when the capture lags or the output is scaled; at 1:1 with client
   // colour the live depth is the same frame and is used directly.
   // Direct client colour hands effects the attachment itself; only the capture path
   // needs the held copy, because only that path's colour is a frame behind.
   // Client colour arrives as a keyed colour slot + depth pair, so the live
   // shared depth is already this frame's; only the capture path holds it back.
   // Client colour pairs its own depth surface with its colour slot; never pair
   // it with the live shared depth or a held capture copy.
   const bool clientPair = clientColour_;
   const bool delayDepth = !directColour_ && !clientColour_;
   ID3D11ShaderResourceView *depthInput = clientColour_
      ? pairedDepthSrv_.Get() : haveShared ? sharedDepthSrv_.Get() : depthView_.Get();
   // Copy the client's own surface straight into this frame's depth attachment
   // while the producer's key is held, then let go of the key before the draw.
   // Holding it across the whole 32-band draw is what made the depth trail: the
   // producer could not publish while this consumer was drawing.
   // Only the non-client-colour capture fallback uses the legacy shared depth.
   // A plain-shared ring has no keyed mutex, so with no ownership interface it is
   // treated as held without a key wait; a keyed surface keeps the bounded wait.
   KeyedMutexKey sharedKey;
   bool sharedHeld = false;
   const bool sharedDepthPath = !clientPair && haveShared && sharedDepth_ != nullptr;
   if (sharedDepthPath) {
      if (sharedDepthOwnership_) {
         // Bounded, and its result no longer selects a different surface: a dead
         // producer must not stall the consumer, and a live one must not be
         // replaced by a stand-in mid-session.
         // Six milliseconds rather than two. Two was short enough that a producer
         // publishing late lost the key, the attachment kept the previous depth, and a
         // depth-hungry effect (MXAO) smeared the difference across the frame as
         // trailing ghosts. Still bounded: a dead producer must not stall the consumer.
         sharedHeld = sharedKey.acquire(sharedDepthOwnership_.Get(), 0, 6);
      } else {
         sharedHeld = true;
      }
   }
   if (sharedDepthPath && !sharedHeld) {
      // A missed key means the surface is being written: sample the held copy (or
      // nothing) instead of the live view.
      depthInput = previousDepthValid_ && previousDepthSrv_ ? previousDepthSrv_.Get() : nullptr;
   }
   bool depthCopied = false;
   if (sharedDepthPath && sharedHeld) {
      D3D11_TEXTURE2D_DESC source{};
      D3D11_TEXTURE2D_DESC target{};
      sharedDepth_->GetDesc(&source);
      // The game's own upscaler makes the client's render size differ from the
      // swapchain's; the overlay's supersampling is a different flag, and gating
      // the held copy on it was why scaling still had no depth.
      {
         D3D11_TEXTURE2D_DESC swapShape{};
         if (color_ != nullptr) color_->GetDesc(&swapShape);
         clientScaled_ = swapShape.Width != 0
            && (swapShape.Width != source.Width || swapShape.Height != source.Height);
      }
      outputDepth_->GetDesc(&target);
      // With the game's upscaler on, the shader has already written depth into the
      // output-sized attachment at this frame's UVs. That surface is the resampled
      // depth, so the hold is taken from it - copying the client-sized surface can
      // never run (shapes differ) and effects were left reading the cleared target.
      ID3D11Texture2D *holdSource = sharedDepth_.Get();
      // The driver copy below can only copy the client-sized surface when its
      // shape matches the output attachment; compare before `source` is
      // repointed at outputDepth_ for the held copy.
      const bool same = source.Width == target.Width && source.Height == target.Height
         && (source.Format == target.Format
            || (source.Format == DXGI_FORMAT_R32_TYPELESS && target.Format == DXGI_FORMAT_D32_FLOAT)
            || (source.Format == DXGI_FORMAT_D32_FLOAT && target.Format == DXGI_FORMAT_R32_TYPELESS));
      if (clientScaled_ && outputDepth_ != nullptr) {
         outputDepth_->GetDesc(&source);
         holdSource = outputDepth_.Get();
      }
      // The held copy is sized to the client's own surface, not the swapchain.
      // With output scaling those differ (1080p client into a 1440p output), and
      // a copy needs identical shapes - the old copy could never run, so the
      // held depth that effects and the add-on read was the cleared attachment.
      if (delayDepth) {
         bool hold = previousDepth_ != nullptr;
         if (hold) {
            D3D11_TEXTURE2D_DESC held{};
            previousDepth_->GetDesc(&held);
            hold = held.Width == source.Width && held.Height == source.Height
               && (held.Format == source.Format
                  || (held.Format == DXGI_FORMAT_D32_FLOAT && source.Format == DXGI_FORMAT_R32_TYPELESS)
                  || (held.Format == DXGI_FORMAT_R32_TYPELESS && source.Format == DXGI_FORMAT_D32_FLOAT));
         }
         if (!hold) {
            previousDepth_.Reset();
            previousDepthSrv_.Reset();
            previousDepthValid_ = false;
            D3D11_TEXTURE2D_DESC descriptor = source;
            descriptor.MipLevels = descriptor.ArraySize = descriptor.SampleDesc.Count = 1;
            descriptor.Usage = D3D11_USAGE_DEFAULT;
            descriptor.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            descriptor.CPUAccessFlags = 0;
            descriptor.MiscFlags = 0;
            D3D11_SHADER_RESOURCE_VIEW_DESC heldView{};
            heldView.Format = DXGI_FORMAT_R32_FLOAT;
            heldView.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            heldView.Texture2D.MipLevels = 1;
            hold = succeeded(device_->CreateTexture2D(&descriptor, nullptr, previousDepth_.GetAddressOf()))
               && succeeded(device_->CreateShaderResourceView(previousDepth_.Get(), &heldView,
                  previousDepthSrv_.GetAddressOf()));
            if (!hold) {
               previousDepth_.Reset();
               previousDepthSrv_.Reset();
            }
         }
         if (hold) {
            context_->CopyResource(previousDepth_.Get(), holdSource);
            previousDepthValid_ = true;
            depthInput = previousDepthSrv_.Get();
         }
      }
      if (same && exposeDriverDepth) {
         // A full-frame copy only when the driver attachment is actually bound.
         // With effects on it is withheld and the add-on samples the private
         // held copy, so this was a second full depth copy per frame for nothing.
         context_->CopyResource(outputDepth_.Get(), sharedDepth_.Get());
         depthCopied = true;
      }
   }
   sharedKey.reset();
   if (haveShared || depthReady || pairedDepthSrv_) {
      // Validation is diagnostic: a per-frame draw, copy and flush bought nothing
      // the effects could see. Twice a second is enough to catch a surface that
      // starts working later.
      static ULONGLONG lastProbeTick = 0;
      const ULONGLONG probeNow = GetTickCount64();
      if (probeNow - lastProbeTick >= 2000) {
         lastProbeTick = probeNow;
         probe_.tick(device_.Get(), context_.Get(), vertex_.Get(), depthInput);
      }
   }
   // If frame generation was switched on after the last import, create and seed
   // the previous-colour copy lazily now that the client key is held.
   const bool manualFrameGen = frameGeneration_ && drawFrameTo_ != nullptr;
   if (frameGeneration_ && clientColour_ && color_ && heldColour_ && !manualFrameGen) {
      ensure_previous_color();
   }
   ID3D11RenderTargetView *output = output_.Get();
   // The depth attachment stays bound even when no take has arrived: the driver's
   // post-processing looks for a depth surface on the pipeline when the frame is
   // presented, and an unbound one reads as "this application has no depth".
   // It is unbound on purpose while PrismShade's effects are on.
   // Bound for the draw on both paths.  When the driver's copy is withheld the
   // attachment is unbound before Present instead - but the shader's SV_Depth
   // still has to land somewhere, because the add-on samples exactly this
   // surface.  Unbinding it for the whole draw left that surface at whatever it
   // held when the attachment was last exposed: depth effects on a frozen frame.
   // A copied depth is already exact; the shader's SV_Depth write would replace
   // it with a sampled copy of the same surface, so writes are masked off. With
   // no depth bound the attachment keeps its cleared far-plane (or previous
   // paired) value instead of being overwritten with the unbound sampler's zero.
   // Client colour carries its paired depth in the colour slot itself; legacy
   // shared-depth readiness must not hide a valid paired view.
   ID3D11ShaderResourceView *depthBinding = clientColour_
      ? pairedDepthSrv_.Get()
      : (haveShared ? depthInput : (depthReady ? depthInput : nullptr));
   // Skip reading/writing SV_Depth (16.6 MB/frame at 1080p) when no active
   // effect, motion-vector consumer, or driver depth attachment needs depth.
   const bool engineNeedsDepth = (usesDepth_ == nullptr) || (usesDepth_() != 0);
   const bool hostDepthNeeded = underUi
      ? (needPresentMv || exposeDriverDepth)
      : (engineNeedsDepth || needPresentMv || exposeDriverDepth);
   const bool keepDepth = depthCopied || depthBinding == nullptr || !hostDepthNeeded;
   const bool sampleDepth = depthBinding != nullptr && !keepDepth;
   lastDepthSampled_ = sampleDepth;
   context_->OMSetRenderTargets(1, &output, hostDepthNeeded ? outputDepthView_.Get() : nullptr);
   context_->OMSetDepthStencilState(!hostDepthNeeded ? depthOffState_.Get()
      : (keepDepth ? depthKeepState_.Get() : depthState_.Get()), 0);
   context_->IASetInputLayout(nullptr);
   context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context_->VSSetShader(vertex_.Get(), nullptr, 0);
   // At 1:1 the pixel centres fall on texel centres exactly, so point filtering
   // returns the same texels as bilinear without fetching the neighbouring taps.
   // Scaling paths keep the linear shader.
   const bool pointScene = sourceWidth_ > 0 && sourceHeight_ > 0
      && sourceWidth_ == width_ && sourceHeight_ == height_ && !upscale_ && !downscale_;
   const bool fullDepthPoint = pointScene && clientColour_ && pairedDepthSrv_
      && depthRectValid_
      && pairedDepthWidth_ == width_ && pairedDepthHeight_ == height_
      && depthRectUV_[0] == 0.0f && depthRectUV_[1] == 0.0f
      && depthRectUV_[2] == 1.0f && depthRectUV_[3] == 1.0f;
   context_->PSSetShader(pointScene ? (fullDepthPoint ? pixelPointDepth_.Get() : pixelPoint_.Get())
                                    : pixel_.Get(), nullptr, 0);
   ID3D11ShaderResourceView *resources[] = {colour, depthBinding,
      (frameGeneration_ && previousColorView_) ? previousColorView_.Get() : nullptr};
   context_->PSSetShaderResources(0, 3, resources);
   ID3D11SamplerState *samplers[] = {sampler_.Get(), pointSampler_.Get()};
   context_->PSSetSamplers(0, 2, samplers);
   ID3D11Buffer *screenBuffer = screenBuffer_.Get();
   context_->PSSetConstantBuffers(0, 1, &screenBuffer);

   auto set_blend = [&](float blend, bool writeDepthSample, int mode, UINT targetW = 0, UINT targetH = 0) {
      D3D11_MAPPED_SUBRESOURCE mapped{};
      if (FAILED(context_->Map(screenBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
      const UINT outW = targetW > 0 ? targetW : width_;
      const UINT outH = targetH > 0 ? targetH : height_;
      float sharpenX = 0.0f;
      float sharpenY = 0.0f;
      if (mode == 0) {
         // Raw PrismShade input: resample to output size, no upscale sharpening.
         sharpenY = downscale_ ? 1.0f : 0.0f;
      } else if (mode == 1) {
         sharpenX = ((upscale_ || sharpenOutput_) && !downscale_) ? 1.0f : 0.0f;
         sharpenY = downscale_ ? 1.0f : 0.0f;
      } else {
         // Post-effect output pass: 1:1 postFx texture; only output sharpening.
         sharpenX = ((upscale_ || sharpenOutput_) && !downscale_) ? 1.0f : 0.0f;
      }
      UINT depthTexW = width_;
      UINT depthTexH = height_;
      if (clientColour_ && pairedDepthWidth_ > 0 && pairedDepthHeight_ > 0) {
         depthTexW = pairedDepthWidth_;
         depthTexH = pairedDepthHeight_;
      } else if (haveShared && sharedDepth_ != nullptr) {
         D3D11_TEXTURE2D_DESC sd{};
         sharedDepth_->GetDesc(&sd);
         if (sd.Width > 0 && sd.Height > 0) {
            depthTexW = sd.Width;
            depthTexH = sd.Height;
         }
      }
      const float sizes[16] = {static_cast<float>(outW), static_cast<float>(outH),
         sharpenX, sharpenY,
         sourceWidth_ > 0 ? 1.0f / static_cast<float>(sourceWidth_) : 0.0f,
         sourceHeight_ > 0 ? 1.0f / static_cast<float>(sourceHeight_) : 0.0f,
         blend, writeDepthSample ? 1.0f : 0.0f,
         depthRectUV_[0], depthRectUV_[1], depthRectUV_[2], depthRectUV_[3],
         static_cast<float>(depthTexW), static_cast<float>(depthTexH),
         depthTexW > 0 ? 1.0f / static_cast<float>(depthTexW) : 0.0f,
         depthTexH > 0 ? 1.0f / static_cast<float>(depthTexH) : 0.0f};
      std::memcpy(mapped.pData, sizes, sizeof(sizes));
      context_->Unmap(screenBuffer, 0);
   };

   const D3D11_VIEWPORT full{0.0f, 0.0f, static_cast<FLOAT>(width_), static_cast<FLOAT>(height_), 0.0f, 1.0f};

   // Manual post-effect pipeline: run the engine chain once into postFx[current]
   // with this frame's paired depth, then let the frame-generation blend and
   // output sharpening read the effected frames.  With frame generation off the
   // automatic Present path already runs the chain once per Present, with one
   // less full-frame pass.
   const bool engineDepthReady = sampleDepth || depthCopied;
   // Performance mode Over-UI half-resolution path: downsample raw scene +
   // depth to 1/2 resolution (4x fewer pixels), run the entire FX chain there,
   // then CAS-upscale back to full native resolution before Present.
   if (performanceMode_ && !underUi && !frameGeneration_ && drawFrameTo_ != nullptr
       && ensure_perf_half_targets(width_, height_)) {
      ID3D11RenderTargetView *halfRtv = perfHalfColourRtv_.Get();
      context_->OMSetRenderTargets(1, &halfRtv, hostDepthNeeded ? perfHalfDepthDsv_.Get() : nullptr);
      context_->OMSetDepthStencilState(!hostDepthNeeded ? depthOffState_.Get()
         : (keepDepth ? depthKeepState_.Get() : depthState_.Get()), 0);
      const D3D11_VIEWPORT halfVp{0.0f, 0.0f, static_cast<FLOAT>(perfHalfWidth_),
         static_cast<FLOAT>(perfHalfHeight_), 0.0f, 1.0f};
      context_->RSSetViewports(1, &halfVp);
      context_->PSSetShader(pixel_.Get(), nullptr, 0);
      set_blend(0.0f, sampleDepth, 0, perfHalfWidth_, perfHalfHeight_);
      context_->Draw(3, 0);
      release_held_colour();
      release_ring_color();
      context_->OMSetRenderTargets(0, nullptr, nullptr);
      try {
         drawFrameTo_(perfHalfColour_.Get(),
            engineDepthReady ? perfHalfDepth_.Get() : nullptr,
            static_cast<unsigned long long>(colorSequence_));
      } catch (...) {
      }
      // CAS-sharpened upscale back to full native output target.
      {
         D3D11_MAPPED_SUBRESOURCE mapped{};
         if (SUCCEEDED(context_->Map(screenBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            const float sizes[16] = {
               static_cast<float>(width_), static_cast<float>(height_),
               1.0f, 0.0f,
               1.0f / static_cast<float>(perfHalfWidth_), 1.0f / static_cast<float>(perfHalfHeight_),
               0.0f, 0.0f,
               0.0f, 0.0f, 1.0f, 1.0f,
               0.0f, 0.0f, 0.0f, 0.0f};
            std::memcpy(mapped.pData, sizes, sizeof(sizes));
            context_->Unmap(screenBuffer, 0);
         }
         context_->OMSetRenderTargets(1, &output, nullptr);
         context_->OMSetDepthStencilState(depthOffState_.Get(), 0);
         context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
         context_->RSSetState(nullptr);
         context_->IASetInputLayout(nullptr);
         context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
         context_->GSSetShader(nullptr, nullptr, 0);
         context_->HSSetShader(nullptr, nullptr, 0);
         context_->DSSetShader(nullptr, nullptr, 0);
         context_->CSSetShader(nullptr, nullptr, 0);
         context_->VSSetShader(vertex_.Get(), nullptr, 0);
         context_->PSSetShader(pixel_.Get(), nullptr, 0);
         ID3D11ShaderResourceView *upSrvs[3] = {perfHalfColourSrv_.Get(), nullptr, nullptr};
         context_->PSSetShaderResources(0, 3, upSrvs);
         context_->PSSetSamplers(0, 2, samplers);
         context_->PSSetConstantBuffers(0, 1, &screenBuffer);
         context_->RSSetViewports(1, &full);
         context_->Draw(3, 0);
      }
      lastDepthCopied_ = depthCopied;
      lastDepthBands_ = 1;
      if (interop) {
         draw_menu_to_ui();
         if (needPresentMv) render_motion_vectors();
         present_interop();
      } else {
         draw_menu();
         LARGE_INTEGER presentStart{};
         LARGE_INTEGER presentEnd{};
         QueryPerformanceCounter(&presentStart);
         lastResult_ = swap_->Present(waitForRefresh ? 1 : 0, 0);
         QueryPerformanceCounter(&presentEnd);
         presentCallMs_ = static_cast<double>(presentEnd.QuadPart - presentStart.QuadPart) * 1000.0
            / qpc_frequency();
         if (SUCCEEDED(lastResult_)) ++presented_;
      }
      lastDrawnSequence_ = colorSequence_;
      lastAccountedSequence_ = colorSequence_;
      if (ringColour) lastRingPublishDrawn_ = ringPublishSeen_;
      return SUCCEEDED(lastResult_);
   }
   // Over-UI bridge without legacy bitblt frame-gen or output sharpening draws
   // the raw scene straight into interopColourTex_ and runs drawFrameTo_ in
   // place there, avoiding postFxTexture_[0] (8.3 MB VRAM) and the extra
   // final-blit fullscreen pass (16.6 MB/frame) every frame.
   const bool directOverUiInterop = interop && !underUi && !frameGeneration_
      && !upscale_ && !downscale_ && !sharpenOutput_
      && drawFrameTo_ != nullptr && interopColourTex_ != nullptr;
   const bool manualMode = !directOverUiInterop
      && (frameGeneration_ || (interop && !underUi))
      && drawFrameTo_ != nullptr && ensure_postfx_targets();
   if (manualMode) {
      const int current = interop ? 0 : postFxCurrent_;
      const int previous = interop ? 0 : (1 - current);
      const bool reuseLatest = !newColour && postFxPreviousValid_;
      // The engine treats the passed render target as its input back buffer (it
      // copies that resource into its effect colour target first), so the raw
      // scene is drawn into the post-FX target itself and the chain renders in
      // place there. A duplicate idle draw (menu refresh) reuses the already
      // processed frame and skips the chain.
      if (!reuseLatest) {
         ID3D11RenderTargetView *rawTargets[] = {postFxTarget_[current].Get()};
         context_->OMSetRenderTargets(1, rawTargets, outputDepthView_.Get());
         context_->OMSetDepthStencilState(keepDepth ? depthKeepState_.Get() : depthState_.Get(), 0);
         context_->RSSetViewports(1, &full);
         set_blend(0.0f, sampleDepth, 0);
         context_->Draw(3, 0);
         // The raw pass has queued its sample of the client colour slot; the
         // engine chain only reads our post-FX target, so hand the producer's
         // key back before running it instead of holding the slot across the
         // whole preset.
         release_held_colour();
         // The raw pass was the last draw that sampled the ring slot: hand the
         // key back before the engine chain and Present, not after them.
         release_ring_color();
         context_->OMSetRenderTargets(0, nullptr, nullptr);
         // Under-UI: the client stub already graded the scene below its UI, so
         // the raw final client frame stays in postFx[current]. In bridge mode
         // we still call drawFrameTo_ so proxy_effects_render_to pumps
         // prepare_effects() (reload / "Show all FX" / resize recompiles) while
         // skipping runtime->render internally when under_ui_active is set.
         if (!underUi || interop) {
            try {
               drawFrameTo_(postFxTexture_[current].Get(),
                  engineDepthReady ? outputDepth_.Get() : nullptr,
                  static_cast<unsigned long long>(colorSequence_));
            } catch (...) {
            }
         }
      } else {
         release_held_colour();
         release_ring_color();
      }
      lastDepthCopied_ = depthCopied;
      lastDepthBands_ = 1;
      const int latest = reuseLatest ? previous : current;
      const bool havePrevious = postFxPreviousValid_ && !reuseLatest;
      // Same as the ReShade path: each client frame is processed once with its
      // own paired depth, then the interpolated Present cross-fades the two
      // already-processed frames. Depth-reading effects stay aligned because
      // the chain never samples depth for a blended frame.
      // Under-UI: the client stub already graded the scene below its UI, so the
      // composited frame is final and must not be cross-faded over (the same
      // rule the automatic path applies with `!underUi`).  The raw composite
      // stays in postFx[current] and is presented once.
      // The engine path keeps the interpolated Present even when the swapchain
      // Present does not wait: the pacing on that path happens inside the
      // engine's own present, not in the swapchain call.
      // A bitblt swapchain has no present queue: two back-to-back Presents
      // overwrite the same redirection surface before DWM samples it, so the
      // interpolated frame was never displayed. Only interpolate when half the
      // client interval still fits a display refresh, and wait for one
      // composition between the interpolated and real Present.
      const bool refreshHeadroom = displayRefreshMs_ <= 0.0 || sourceIntervalMs_ <= 0.0
         || sourceIntervalMs_ >= displayRefreshMs_ * 1.9;
      // The bridge presents through D3D12; the old bitblt cross-fade and its
      // double Present do not apply to it. Frame generation returns as a
      // backend on top of the ring in the next slice.
      lastInterpolated_ = !interop && !underUi && frameGeneration_ && newColour && havePrevious
         && refreshHeadroom;
      auto prepare_final = [&](float blend, bool usePrevious) {
         context_->OMSetRenderTargets(1, &output, outputDepthView_.Get());
         context_->OMSetDepthStencilState(depthOffState_.Get(), 0);
         context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
         context_->RSSetState(nullptr);
         context_->IASetInputLayout(nullptr);
         context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
         context_->GSSetShader(nullptr, nullptr, 0);
         context_->HSSetShader(nullptr, nullptr, 0);
         context_->DSSetShader(nullptr, nullptr, 0);
         context_->CSSetShader(nullptr, nullptr, 0);
         context_->VSSetShader(vertex_.Get(), nullptr, 0);
         context_->PSSetShader(pixelFinal_.Get(), nullptr, 0);
         ID3D11ShaderResourceView *finalResources[] = {postFxView_[latest].Get(), nullptr,
            usePrevious ? postFxView_[previous].Get() : nullptr};
         context_->PSSetShaderResources(0, 3, finalResources);
         context_->PSSetSamplers(0, 2, samplers);
         context_->PSSetConstantBuffers(0, 1, &screenBuffer);
         set_blend(blend, false, 2);
         context_->RSSetViewports(1, &full);
      };
      if (!interop && lastInterpolated_) {
         prepare_final(0.5f, true);
         context_->Draw(3, 0);
         draw_menu();
         if (!exposeDriverDepth) context_->OMSetRenderTargets(1, &output, nullptr);
         const HRESULT interpolated = swap_->Present(0, 0);
         if (SUCCEEDED(interpolated)) {
            ++presented_;
            // Let DWM compose the interpolated copy before the real frame
            // replaces the redirection surface. This is the separation a
            // bitblt swapchain does not provide on its own.
            (void)DwmFlush();
         } else if (interpolated == DXGI_ERROR_WAS_STILL_DRAWING) {
            ++droppedPresents_;
         }
      }
      prepare_final(0.0f, false);
      context_->Draw(3, 0);
      if (interop) {
         draw_menu_to_ui();
         if (!exposeDriverDepth) context_->OMSetRenderTargets(1, &output, nullptr);
         if (needPresentMv) render_motion_vectors();
         present_interop();
         if (!reuseLatest) {
            postFxCurrent_ = previous;
            postFxPreviousValid_ = true;
            lastDrawnSequence_ = colorSequence_;
            lastAccountedSequence_ = colorSequence_;
            if (ringColour) lastRingPublishDrawn_ = ringPublishSeen_;
         }
         return SUCCEEDED(lastResult_);
      }
      if (underUi && drawFrame_ != nullptr) {
         try {
            drawFrame_(swap_.Get(), device_.Get(), context_.Get(), nullptr,
               static_cast<unsigned long long>(colorSequence_));
         } catch (...) {
         }
      } else {
         draw_menu();
      }
      if (!exposeDriverDepth) context_->OMSetRenderTargets(1, &output, nullptr);
      {
         LARGE_INTEGER presentStart{};
         LARGE_INTEGER presentEnd{};
         QueryPerformanceCounter(&presentStart);
         lastResult_ = swap_->Present(waitForRefresh ? 1 : 0, 0);
         QueryPerformanceCounter(&presentEnd);
         presentCallMs_ = static_cast<double>(presentEnd.QuadPart - presentStart.QuadPart) * 1000.0
            / qpc_frequency();
      }
      if (SUCCEEDED(lastResult_)) ++presented_;
      if (!reuseLatest) {
         postFxCurrent_ = previous;
         postFxPreviousValid_ = true;
         lastDrawnSequence_ = colorSequence_;
         lastAccountedSequence_ = colorSequence_;
      }
      return SUCCEEDED(lastResult_);
   } else {
      postFxPreviousValid_ = false;
   }

   // Frame generation: the interpolated frame goes out first, then the real one.
   // Two Presents per newly imported client frame (capped at 2x), whatever the
   // display refresh: the request is 240 fps on a 120 fps client and higher
   // refresh displays take the full stream.  An idle/menu draw of a frame that
   // was already presented is not duplicated.
   // The own engine's chain and menu need depth from the same frame as the
   // colour. The interpolated frame is a 50/50 cross-fade of two frames and
   // has no matching depth (outputDepth_ still holds the previous frame), so
   // frame generation is skipped while an engine draw entry is attached or while
   // the client stub grades under its UI (the composited frame is final).
   // waitForRefresh is the caller saying the real Present will wait for the
   // display. Without it both Presents land in one composition and only the last
   // one is shown, so the interpolated draw would be pure waste. The motion gate
   // now runs for client colour too: a cross-fade of a fast pan double-images
   // just the same.
   const bool refreshHeadroom = displayRefreshMs_ <= 0.0 || sourceIntervalMs_ <= 0.0
      || sourceIntervalMs_ >= displayRefreshMs_ * 1.9;
   lastInterpolated_ = !interop && !underUi && frameGeneration_ && drawFrame_ == nullptr
      && newColour && previousColorView_ && interpolation_safe() && refreshHeadroom;
   if (!interop && lastInterpolated_) {
      // The interpolated frame matches previousColor_, not the current frame, so
      // mask SV_Depth here and leave the previous depth in outputDepth_ until the
      // real draw below writes the current frame's depth.
      context_->OMSetDepthStencilState(depthKeepState_.Get(), 0);
      set_blend(0.5f, false, 1);
      context_->RSSetViewports(1, &full);
      context_->Draw(3, 0);
      if (!exposeDriverDepth) context_->OMSetRenderTargets(1, &output, nullptr);
      const HRESULT interpolated = swap_->Present(0, 0);
      if (SUCCEEDED(interpolated)) {
         ++presented_;
         (void)DwmFlush();
      } else if (interpolated == DXGI_ERROR_WAS_STILL_DRAWING) {
         ++droppedPresents_;
      }
      context_->OMSetRenderTargets(1, &output, outputDepthView_.Get());
      context_->OMSetDepthStencilState(keepDepth ? depthKeepState_.Get() : depthState_.Get(), 0);
   }

   set_blend(0.0f, sampleDepth, 1);
   // PrismShade's Generic Depth add-on builds its candidate list from the draws
   // that touch a depth-stencil, and copies a candidate before clear operations
   // or fullscreen draws.  One fullscreen triangle writing SV_Depth is invisible
   // to that heuristic and gets copied before it ever writes, which is why depth
   // never reached the effects.  Issue the frame as horizontal bands instead:
   // many depth-using draws, none of them fullscreen.
   //
   // The bands partition the viewport, so they do not multiply fill cost. They
   // do multiply draw submissions, viewport changes and Generic Depth callbacks,
   // which is why they are reserved for the genuine reconstruction fallback.
   lastDepthCopied_ = depthCopied;
   lastDepthBands_ = 0;
   // The bands exist for the driver's Generic Depth discovery only. While
   // PrismShade's effects are on the attachment is withheld and the add-on binds
   // our depth view directly, so thirty-two fullscreen draws are pure cost - and
   // on a machine whose shared depth is rejected they ran every frame, which is
   // the 2 FPS report. Bands are now reserved for an exposed attachment with a
   // reconstruction and nothing better to bind.
   if (depthCopied || haveShared || clientColour_ || depthBinding == nullptr || !exposeDriverDepth) {
      // Interop fast path when no depth write is needed (Under-UI without
      // present-time MV, or Over-UI with no depth-reading effects/MV): skip
      // 16.6 MB/frame of unused SV_Depth and use direct DMA CopyResource when
      // source colour is 1:1 RGBA8.
      const bool skipHostDepthWrite = interop && !hostDepthNeeded;
      if (skipHostDepthWrite && pointScene && !upscale_ && !downscale_ && !sharpenOutput_
          && !ringColour && haveColour && color_ && interopColourTex_
          && colorFormat_ == InteropPresenter::kFormat) {
         context_->CopyResource(interopColourTex_.Get(), color_.Get());
         lastDepthBands_ = 1;
      } else {
         if (skipHostDepthWrite && pointScene && !upscale_ && !downscale_ && !sharpenOutput_) {
            context_->OMSetRenderTargets(1, &output, nullptr);
            context_->OMSetDepthStencilState(depthOffState_.Get(), 0);
            context_->PSSetShader(pixelFinal_.Get(), nullptr, 0);
         }
         context_->RSSetViewports(1, &full);
         context_->Draw(3, 0);
         lastDepthBands_ = 1;
      }
   } else {
      constexpr UINT kDepthBands = 32;
      for (UINT band = 0; band < kDepthBands; ++band) {
         const UINT top = static_cast<UINT>((static_cast<UINT64>(band) * height_) / kDepthBands);
         const UINT bottom = static_cast<UINT>((static_cast<UINT64>(band + 1) * height_) / kDepthBands);
         if (bottom <= top) continue;
         const D3D11_VIEWPORT slice{0.0f, static_cast<FLOAT>(top), static_cast<FLOAT>(width_),
            static_cast<FLOAT>(bottom - top), 0.0f, 1.0f};
         context_->RSSetViewports(1, &slice);
         context_->Draw(3, 0);
         ++lastDepthBands_;
      }
   }
   // The driver only reads a depth attachment at Present; with PrismShade's effects
   // on it is withheld here, after the shader has filled it.
   if (!exposeDriverDepth) context_->OMSetRenderTargets(1, &output, nullptr);
   // Frame generation's other half: keep this frame's colour as the previous
   // one for the next interpolated present.  A GPU copy while the key is held;
   // no readback, so the client is never waited on.
   if (frameGeneration_ && clientColour_ && previousColor_ && color_) {
      context_->CopyResource(previousColor_.Get(), color_.Get());
   }
   // MV's handoff: the key is held only for the draw.  Handing it back before
   // Present keeps the client's copy from ever finding this slot busy, which is
   // what dropped its publishes to a third of its frame rate.
   release_held_colour();
   // The client stub graded the scene under Roblox's UI before publishing this
   // colour; running the engine chain here would grade the composite a second
   // time.  The engine call is still made so its effect loader and menu pump
   // stay alive; proxy_effects_present/render_to skip only runtime->render when
   // under-UI is active.  Without an engine, draw the menu directly.
   if (interop) {
      release_ring_color();
      if ((underUi || directOverUiInterop) && drawFrameTo_ != nullptr && interopColourTex_ != nullptr) {
         context_->OMSetRenderTargets(0, nullptr, nullptr);
         ID3D11Texture2D *pumpTarget = (underUi && performanceMode_ && ensure_perf_half_targets(width_, height_))
            ? perfHalfColour_.Get() : interopColourTex_.Get();
         try {
            drawFrameTo_(pumpTarget,
               engineDepthReady ? outputDepth_.Get() : nullptr,
               static_cast<unsigned long long>(colorSequence_));
         } catch (...) {
         }
      }
      // No D3D11 swapchain in bridge mode: PrismShadeDrawFrame cannot draw into
      // its backbuffer, so the raw pass already in the ring target is presented
      // with the menu on the separate UI target.
      draw_menu_to_ui();
   } else if (drawFrame_ != nullptr) {
      ID3D11Texture2D *scene = clientColour_
         ? (engineDepthReady ? outputDepth_.Get() : nullptr)
         : (haveShared && sharedDepth_ ? sharedDepth_.Get() : depth_.Get());
      try {
         drawFrame_(swap_.Get(), device_.Get(), context_.Get(), scene,
            static_cast<unsigned long long>(colorSequence_));
      } catch (...) {
      }
   } else if (underUi) {
      draw_menu();
   }
   // The ring slot has been sampled for the last time: hand it back before the
   // blocking Present, exactly as the colour slot is handed back above.
   release_ring_color();
   if (interop) {
      if (needPresentMv) render_motion_vectors();
      present_interop();
   } else {
      // Timing only: how long Present itself blocks, split from the shader.
      LARGE_INTEGER presentStart{};
      LARGE_INTEGER presentEnd{};
      QueryPerformanceCounter(&presentStart);
      lastResult_ = swap_->Present(waitForRefresh ? 1 : 0, 0);
      QueryPerformanceCounter(&presentEnd);
      presentCallMs_ = static_cast<double>(presentEnd.QuadPart - presentStart.QuadPart) * 1000.0
         / qpc_frequency();
      if (SUCCEEDED(lastResult_)) ++presented_;
   }
   lastDrawnSequence_ = colorSequence_;
   lastAccountedSequence_ = colorSequence_;
   if (ringColour) lastRingPublishDrawn_ = ringPublishSeen_;
   return SUCCEEDED(lastResult_);
}

bool OverlayRender::check_color()
{
   if (!color_) return false;
   if (!controlReadback_) {
      D3D11_TEXTURE2D_DESC descriptor{};
      color_->GetDesc(&descriptor);
      if (descriptor.Width != 640 || descriptor.Height != 360) return false;
      descriptor.BindFlags = descriptor.MiscFlags = 0;
      descriptor.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      descriptor.Usage = D3D11_USAGE_STAGING;
      if (!succeeded(device_->CreateTexture2D(&descriptor, nullptr, controlReadback_.GetAddressOf()))) return false;
   }
   context_->CopyResource(controlReadback_.Get(), color_.Get());
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (!succeeded(context_->Map(controlReadback_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
   const auto *row = static_cast<const unsigned char *>(mapped.pData) + 180U * mapped.RowPitch;
   const int left = row[160U * 4U];
   const int right = row[480U * 4U];
   context_->Unmap(controlReadback_.Get(), 0);
   return std::abs(left - 51) <= 2 && std::abs(right - 204) <= 2;
}

bool OverlayRender::check_depth()
{
   if (!controlDepthReadback_) {
      D3D11_TEXTURE2D_DESC descriptor{};
      outputDepth_->GetDesc(&descriptor);
      descriptor.Format = DXGI_FORMAT_R32_TYPELESS;
      descriptor.BindFlags = 0;
      descriptor.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      descriptor.Usage = D3D11_USAGE_STAGING;
      if (!succeeded(device_->CreateTexture2D(&descriptor, nullptr, controlDepthReadback_.GetAddressOf()))) return false;
   }
   context_->CopyResource(controlDepthReadback_.Get(), outputDepth_.Get());
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (!succeeded(context_->Map(controlDepthReadback_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
   const auto *row = static_cast<const unsigned char *>(mapped.pData) + static_cast<std::size_t>(height_ / 2) * mapped.RowPitch;
   float left = 0;
   float right = 0;
   std::memcpy(&left, row + (width_ / 4) * sizeof(float), sizeof(float));
   std::memcpy(&right, row + (width_ * 3 / 4) * sizeof(float), sizeof(float));
   context_->Unmap(controlDepthReadback_.Get(), 0);
   return std::abs(left - 0.2F) < 0.005F && std::abs(right - 0.8F) < 0.005F;
}

}

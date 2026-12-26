#include "MSProxyDepth.h"

#include <dxgi.h>
#include <wrl/client.h>

#include <cstring>
#include <cwchar>
#include <cstdlib>
#include <atomic>
#include <mutex>

namespace prismshade::windows {
namespace {

using Microsoft::WRL::ComPtr;

// The record page, then the frame.
constexpr SIZE_T kSectionBytes = ProxyDepthPayloadOffset + ProxyDepthPayloadBytes;

HANDLE gProducerSection = nullptr;
ProxyDepthRecord *gProducerView = nullptr;
HANDLE gReaderSection = nullptr;
const ProxyDepthRecord *gReaderView = nullptr;
// The pid the section was opened for: the record must name the same producer,
// or a recycled section name hands us another process's frames.
std::uint32_t gReaderPid = 0;

// The render thread and, when the pump is armed, a second thread both drive
// capture; every cached surface below is shared, so a take is serialised.
std::mutex gCaptureLock;

// Two staging textures used as a ring: the copy queued on one frame is read on
// the next, so Map never waits on the copy it just issued.
constexpr int kStagingCount = 2;
ComPtr<ID3D11Texture2D> gStaging[kStagingCount];
D3D11_TEXTURE2D_DESC gStagingDesc{};
ComPtr<ID3D11Device> gStagingDevice;
// The copy that has been queued but not read back, with the frame and source
// shape it was queued for: the record describes the frame that was copied,
// not the frame that happens to be present when it finally drains.
struct PendingFrame {
   int slot = -1;
   D3D11_TEXTURE2D_DESC source{};
   std::uint64_t frame = 0;
};
PendingFrame gPending;
int gStagingWrite = 0;

// The resolve target is rebuilt only when the shape changes.  Creating one
// per take put sixty 8 MB surfaces a second on the client's device, which is
// the kind of churn that ends a session by itself.
ComPtr<ID3D11Texture2D> gResolve;
ComPtr<ID3D11Device> gResolveDevice;
D3D11_TEXTURE2D_DESC gResolveDesc{};

// The shader pass that resolves multisampled depth.  The output view is cached
// by target identity; the input side is below, because a depth surface often
// cannot be viewed at all.
struct ResolvePass {
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> deferred;
   ComPtr<ID3D11VertexShader> vertex;
   ComPtr<ID3D11PixelShader> pixel;
   ComPtr<ID3D11RasterizerState> raster;
   ComPtr<ID3D11RenderTargetView> output;
   ComPtr<ID3D11Texture2D> outputSource;
};
ResolvePass gResolvePass;

// Input views.  A depth texture is only viewable when it is typeless and was
// created with BIND_SHADER_RESOURCE, so the direct attempt is made once per
// resource and its answer cached; when it is no, the depth is copied into a
// texture of ours that can be viewed.
ComPtr<ID3D11Texture2D> gDirectSource;
ComPtr<ID3D11ShaderResourceView> gDirectView;
ComPtr<ID3D11Texture2D> gMsCopy;
ComPtr<ID3D11Device> gMsCopyDevice;
D3D11_TEXTURE2D_DESC gMsCopyDesc{};
ComPtr<ID3D11ShaderResourceView> gMsCopyView;
std::uint64_t gHandle = 0;

// ── multisampled depth resolve ────────────────────────────────────────────────
// D3D11 has no depth resolve: ResolveSubresource on a multisampled D32 surface
// leaves the R32 target at zero (standalone probe on an RTX 5050, for both a
// D32_FLOAT and an R32_TYPELESS source), while the same call on a colour surface
// works.  A full-screen triangle that load-combines the subsamples is the only
// resolve that produces data.  The shader is windows/stub/MSMsaaResolve.hlsl -
// max over the subsamples, the nearest surface in reversed-Z - committed here
// as bytecode so the proxy carries no d3dcompiler dependency inside the client
// (a missing import there is a jump to nothing; the 20:08 client died that way).
// Regenerate with:
//   fxc /Tvs_5_0 /E vs_main /Fh resolve-vs.h MSMsaaResolve.hlsl
//   fxc /Tps_5_0 /E ps_main /Fh resolve-ps.h MSMsaaResolve.hlsl
constexpr unsigned char kResolveVsBytes[] = {
     68,   88,   66,   67,  134,  203,  149,  113,  206,  255,  123,   94,
    232,   50,  167,   70,   51,  193,   41,  231,    1,    0,    0,    0,
    104,    2,    0,    0,    5,    0,    0,    0,   52,    0,    0,    0,
    160,    0,    0,    0,  212,    0,    0,    0,    8,    1,    0,    0,
    204,    1,    0,    0,   82,   68,   69,   70,  100,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
     60,    0,    0,    0,    0,    5,  254,  255,    0,    1,    0,    0,
     60,    0,    0,    0,   82,   68,   49,   49,   60,    0,    0,    0,
     24,    0,    0,    0,   32,    0,    0,    0,   40,    0,    0,    0,
     36,    0,    0,    0,   12,    0,    0,    0,    0,    0,    0,    0,
     77,  105,   99,  114,  111,  115,  111,  102,  116,   32,   40,   82,
     41,   32,   72,   76,   83,   76,   32,   83,  104,   97,  100,  101,
    114,   32,   67,  111,  109,  112,  105,  108,  101,  114,   32,   49,
     48,   46,   49,    0,   73,   83,   71,   78,   44,    0,    0,    0,
      1,    0,    0,    0,    8,    0,    0,    0,   32,    0,    0,    0,
      0,    0,    0,    0,    6,    0,    0,    0,    1,    0,    0,    0,
      0,    0,    0,    0,    1,    1,    0,    0,   83,   86,   95,   86,
    101,  114,  116,  101,  120,   73,   68,    0,   79,   83,   71,   78,
     44,    0,    0,    0,    1,    0,    0,    0,    8,    0,    0,    0,
     32,    0,    0,    0,    0,    0,    0,    0,    1,    0,    0,    0,
      3,    0,    0,    0,    0,    0,    0,    0,   15,    0,    0,    0,
     83,   86,   95,   80,  111,  115,  105,  116,  105,  111,  110,    0,
     83,   72,   69,   88,  188,    0,    0,    0,   80,    0,    1,    0,
     47,    0,    0,    0,  106,    8,    0,    1,   96,    0,    0,    4,
     18,   16,   16,    0,    0,    0,    0,    0,    6,    0,    0,    0,
    103,    0,    0,    4,  242,   32,   16,    0,    0,    0,    0,    0,
      1,    0,    0,    0,  104,    0,    0,    2,    1,    0,    0,    0,
     32,    0,    0,   10,   50,    0,   16,    0,    0,    0,    0,    0,
      6,   16,   16,    0,    0,    0,    0,    0,    2,   64,    0,    0,
      1,    0,    0,    0,    2,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,   55,    0,    0,   15,   50,   32,   16,    0,
      0,    0,    0,    0,   70,    0,   16,    0,    0,    0,    0,    0,
      2,   64,    0,    0,    0,    0,   64,   64,    0,    0,   64,   64,
      0,    0,    0,    0,    0,    0,    0,    0,    2,   64,    0,    0,
      0,    0,  128,  191,    0,    0,  128,  191,    0,    0,    0,    0,
      0,    0,    0,    0,   54,    0,    0,    8,  194,   32,   16,    0,
      0,    0,    0,    0,    2,   64,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,  128,   63,
     62,    0,    0,    1,   83,   84,   65,   84,  148,    0,    0,    0,
      4,    0,    0,    0,    1,    0,    0,    0,    0,    0,    0,    0,
      2,    0,    0,    0,    0,    0,    0,    0,    1,    0,    0,    0,
      0,    0,    0,    0,    1,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    1,    0,    0,    0,    1,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,
};

constexpr unsigned char kResolvePsBytes[] = {
     68,   88,   66,   67,  158,   91,  229,    0,   11,   85,  205,  106,
    164,   98,   20,   32,  224,  200,  171,  196,    1,    0,    0,    0,
     92,    3,    0,    0,    5,    0,    0,    0,   52,    0,    0,    0,
    200,    0,    0,    0,  252,    0,    0,    0,   48,    1,    0,    0,
    192,    2,    0,    0,   82,   68,   69,   70,  140,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    1,    0,    0,    0,
     60,    0,    0,    0,    0,    5,  255,  255,    0,    1,    0,    0,
     99,    0,    0,    0,   82,   68,   49,   49,   60,    0,    0,    0,
     24,    0,    0,    0,   32,    0,    0,    0,   40,    0,    0,    0,
     36,    0,    0,    0,   12,    0,    0,    0,    0,    0,    0,    0,
     92,    0,    0,    0,    2,    0,    0,    0,    5,    0,    0,    0,
      6,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      1,    0,    0,    0,    1,    0,    0,    0,  103,   68,  101,  112,
    116,  104,    0,   77,  105,   99,  114,  111,  115,  111,  102,  116,
     32,   40,   82,   41,   32,   72,   76,   83,   76,   32,   83,  104,
     97,  100,  101,  114,   32,   67,  111,  109,  112,  105,  108,  101,
    114,   32,   49,   48,   46,   49,    0,  171,   73,   83,   71,   78,
     44,    0,    0,    0,    1,    0,    0,    0,    8,    0,    0,    0,
     32,    0,    0,    0,    0,    0,    0,    0,    1,    0,    0,    0,
      3,    0,    0,    0,    0,    0,    0,    0,   15,    3,    0,    0,
     83,   86,   95,   80,  111,  115,  105,  116,  105,  111,  110,    0,
     79,   83,   71,   78,   44,    0,    0,    0,    1,    0,    0,    0,
      8,    0,    0,    0,   32,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    3,    0,    0,    0,    0,    0,    0,    0,
      1,   14,    0,    0,   83,   86,   95,   84,   97,  114,  103,  101,
    116,    0,  171,  171,   83,   72,   69,   88,  136,    1,    0,    0,
     80,    0,    0,    0,   98,    0,    0,    0,  106,    8,    0,    1,
     88,   32,    0,    4,    0,  112,   16,    0,    0,    0,    0,    0,
     85,   85,    0,    0,  100,   32,    0,    4,   50,   16,   16,    0,
      0,    0,    0,    0,    1,    0,    0,    0,  101,    0,    0,    3,
     18,   32,   16,    0,    0,    0,    0,    0,  104,    0,    0,    2,
      3,    0,    0,    0,  111,    8,    0,    5,   18,    0,   16,    0,
      0,    0,    0,    0,   10,  112,   16,    0,    0,    0,    0,    0,
     27,    0,    0,    5,   50,    0,   16,    0,    1,    0,    0,    0,
     70,   16,   16,    0,    0,    0,    0,    0,   54,    0,    0,    8,
    194,    0,   16,    0,    1,    0,    0,    0,    2,   64,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,   46,    0,    0,  139,    2,    1,    0,  128,
     67,   85,   21,    0,   34,    0,   16,    0,    0,    0,    0,    0,
     70,   15,   16,    0,    1,    0,    0,    0,   22,  126,   16,    0,
      0,    0,    0,    0,    1,   64,    0,    0,    0,    0,    0,    0,
     54,    0,    0,    5,   66,    0,   16,    0,    0,    0,    0,    0,
     26,    0,   16,    0,    0,    0,    0,    0,   54,    0,    0,    5,
    130,    0,   16,    0,    0,    0,    0,    0,    1,   64,    0,    0,
      1,    0,    0,    0,   48,    0,    0,    1,   80,    0,    0,    7,
     18,    0,   16,    0,    2,    0,    0,    0,   58,    0,   16,    0,
      0,    0,    0,    0,   10,    0,   16,    0,    0,    0,    0,    0,
      3,    0,    4,    3,   10,    0,   16,    0,    2,    0,    0,    0,
     46,    0,    0,  139,    2,    1,    0,  128,   67,   85,   21,    0,
     18,    0,   16,    0,    2,    0,    0,    0,   70,   14,   16,    0,
      1,    0,    0,    0,   70,  126,   16,    0,    0,    0,    0,    0,
     58,    0,   16,    0,    0,    0,    0,    0,   52,    0,    0,    7,
     66,    0,   16,    0,    0,    0,    0,    0,   42,    0,   16,    0,
      0,    0,    0,    0,   10,    0,   16,    0,    2,    0,    0,    0,
     30,    0,    0,    7,  130,    0,   16,    0,    0,    0,    0,    0,
     58,    0,   16,    0,    0,    0,    0,    0,    1,   64,    0,    0,
      1,    0,    0,    0,   22,    0,    0,    1,   54,    0,    0,    5,
     18,   32,   16,    0,    0,    0,    0,    0,   42,    0,   16,    0,
      0,    0,    0,    0,   62,    0,    0,    1,   83,   84,   65,   84,
    148,    0,    0,    0,   15,    0,    0,    0,    3,    0,    0,    0,
      0,    0,    0,    0,    2,    0,    0,    0,    1,    0,    0,    0,
      1,    0,    0,    0,    1,    0,    0,    0,    1,    0,    0,    0,
      1,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    2,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    4,    0,    0,    0,
      0,    0,    0,    0,    1,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    0,    0,    0,
};

void release_resolve_views()
{
   gResolvePass.output.Reset();
   gResolvePass.outputSource.Reset();
}

void release_input_views()
{
   gDirectView.Reset();
   gDirectSource.Reset();
   gMsCopyView.Reset();
   gMsCopy.Reset();
   gMsCopyDevice.Reset();
   gMsCopyDesc = {};
}

// A multisampled copy of the depth in a texture this module can view.  Needed
// when the client's depth is D32_FLOAT (it cannot carry BIND_SHADER_RESOURCE at
// all) or is typeless without that flag.
bool ensure_ms_copy(ID3D11Device *device, const D3D11_TEXTURE2D_DESC &source)
{
   D3D11_TEXTURE2D_DESC copy = source;
   copy.Format = DXGI_FORMAT_R32_TYPELESS;
   copy.BindFlags = D3D11_BIND_SHADER_RESOURCE;
   copy.Usage = D3D11_USAGE_DEFAULT;
   copy.CPUAccessFlags = 0;
   copy.MiscFlags = 0;
   copy.ArraySize = 1;
   copy.MipLevels = 1;
   if (gMsCopy != nullptr && gMsCopyDevice.Get() == device
      && gMsCopyDesc.Width == copy.Width && gMsCopyDesc.Height == copy.Height
      && gMsCopyDesc.SampleDesc.Count == copy.SampleDesc.Count
      && gMsCopyDesc.SampleDesc.Quality == copy.SampleDesc.Quality) {
      return true;
   }
   gMsCopyView.Reset();
   gMsCopy.Reset();
   gMsCopyDevice.Reset();
   gMsCopyDesc = {};
   if (FAILED(device->CreateTexture2D(&copy, nullptr, gMsCopy.GetAddressOf()))) return false;
   gMsCopyDevice = device;
   gMsCopyDesc = copy;
   return true;
}

// The shader-readable view of `source`: the source itself when it can be
// viewed, otherwise a fresh multisampled copy of it.  The copy costs one
// multisample blit per frame; it is still far cheaper than a CPU readback.
ID3D11ShaderResourceView *resolve_input(ID3D11Device *device,
   ID3D11DeviceContext *context, ID3D11Texture2D *source)
{
   if (gDirectSource.Get() != source) {
      gDirectSource = source;
      gDirectView.Reset();
      D3D11_SHADER_RESOURCE_VIEW_DESC view{};
      view.Format = DXGI_FORMAT_R32_FLOAT;
      view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
      device->CreateShaderResourceView(source, &view, gDirectView.GetAddressOf());
   }
   if (gDirectView) return gDirectView.Get();
   D3D11_TEXTURE2D_DESC description{};
   source->GetDesc(&description);
   if (!ensure_ms_copy(device, description)) return nullptr;
   context->CopyResource(gMsCopy.Get(), source);
   if (gMsCopyView == nullptr) {
      D3D11_SHADER_RESOURCE_VIEW_DESC view{};
      view.Format = DXGI_FORMAT_R32_FLOAT;
      view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
      if (FAILED(device->CreateShaderResourceView(gMsCopy.Get(), &view,
             gMsCopyView.GetAddressOf()))) {
         return nullptr;
      }
   }
   return gMsCopyView.Get();
}

// The single-sample R32 target the multisampled source is resolved into.  It
// is also what the staging copy is built from, so the copy is R32 to R32.
bool ensure_resolve(ID3D11Device *device, const D3D11_TEXTURE2D_DESC &source)
{
   D3D11_TEXTURE2D_DESC target = source;
   target.Format = DXGI_FORMAT_R32_FLOAT;
   target.SampleDesc.Count = 1;
   target.SampleDesc.Quality = 0;
   target.ArraySize = 1;
   target.MipLevels = 1;
   target.Usage = D3D11_USAGE_DEFAULT;
   target.BindFlags = D3D11_BIND_RENDER_TARGET;
   target.CPUAccessFlags = 0;
   target.MiscFlags = 0;
   if (gResolve != nullptr && gResolveDevice.Get() == device
      && gResolveDesc.Width == target.Width && gResolveDesc.Height == target.Height
      && gResolveDesc.Format == target.Format) {
      return true;
   }
   release_resolve_views();
   gResolve.Reset();
   gResolveDevice.Reset();
   gResolveDesc = {};
   if (FAILED(device->CreateTexture2D(&target, nullptr, gResolve.GetAddressOf()))) return false;
   gResolveDevice = device;
   gResolveDesc = target;
   return true;
}

// Resolves multisampled depth into gResolve by drawing the full-screen triangle
// on a deferred context and executing the finished list on the client's.  The
// list runs with restoreContextState, so the client pipeline is left exactly as
// it was found.
bool run_resolve(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *source)
{
   if (gResolve == nullptr) return false;
   if (gResolvePass.device.Get() != device) {
      release_resolve_views();
      release_input_views();
      gResolvePass = ResolvePass{};
      if (FAILED(device->CreateVertexShader(kResolveVsBytes, sizeof(kResolveVsBytes), nullptr,
             gResolvePass.vertex.GetAddressOf()))
          || FAILED(device->CreatePixelShader(kResolvePsBytes, sizeof(kResolvePsBytes), nullptr,
             gResolvePass.pixel.GetAddressOf()))) {
         gResolvePass = ResolvePass{};
         return false;
      }
      D3D11_RASTERIZER_DESC raster{};
      raster.FillMode = D3D11_FILL_SOLID;
      raster.CullMode = D3D11_CULL_NONE;
      raster.DepthClipEnable = TRUE;
      if (FAILED(device->CreateRasterizerState(&raster, gResolvePass.raster.GetAddressOf()))) {
         gResolvePass = ResolvePass{};
         return false;
      }
      if (FAILED(device->CreateDeferredContext(0, gResolvePass.deferred.GetAddressOf()))) {
         gResolvePass = ResolvePass{};
         return false;
      }
      gResolvePass.device = device;
   }
   ID3D11ShaderResourceView *input = resolve_input(device, context, source);
   if (input == nullptr) return false;
   if (gResolvePass.outputSource.Get() != gResolve.Get()) {
      gResolvePass.output.Reset();
      gResolvePass.outputSource = gResolve;
      D3D11_RENDER_TARGET_VIEW_DESC view{};
      view.Format = DXGI_FORMAT_R32_FLOAT;
      view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
      if (FAILED(device->CreateRenderTargetView(gResolve.Get(), &view,
             gResolvePass.output.GetAddressOf()))) {
         gResolvePass.outputSource.Reset();
         return false;
      }
   }
   if (!gResolvePass.deferred || !gResolvePass.vertex || !gResolvePass.pixel
      || !gResolvePass.raster || !gResolvePass.output) {
      return false;
   }
   ID3D11RenderTargetView *output = gResolvePass.output.Get();
   const D3D11_VIEWPORT viewport{0.0f, 0.0f,
      static_cast<FLOAT>(gResolveDesc.Width), static_cast<FLOAT>(gResolveDesc.Height), 0.0f, 1.0f};
   ID3D11DeviceContext *deferred = gResolvePass.deferred.Get();
   deferred->OMSetRenderTargets(1, &output, nullptr);
   deferred->RSSetViewports(1, &viewport);
   deferred->RSSetState(gResolvePass.raster.Get());
   deferred->IASetInputLayout(nullptr);
   deferred->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   deferred->VSSetShader(gResolvePass.vertex.Get(), nullptr, 0);
   deferred->PSSetShader(gResolvePass.pixel.Get(), nullptr, 0);
   deferred->PSSetShaderResources(0, 1, &input);
   deferred->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
   deferred->OMSetDepthStencilState(nullptr, 0);
   deferred->Draw(3, 0);
   ComPtr<ID3D11CommandList> list;
   if (FAILED(deferred->FinishCommandList(FALSE, list.GetAddressOf())) || !list) return false;
   context->ExecuteCommandList(list.Get(), TRUE);
   return true;
}

bool ensure_staging(ID3D11Device *device, const D3D11_TEXTURE2D_DESC &source)
{
   D3D11_TEXTURE2D_DESC staging = source;
   staging.Usage = D3D11_USAGE_STAGING;
   staging.BindFlags = 0;
   staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   staging.MiscFlags = 0;
   staging.ArraySize = 1;
   staging.MipLevels = 1;
   staging.SampleDesc.Count = 1;
   staging.SampleDesc.Quality = 0;
   if (gStaging[0] != nullptr && gStagingDevice.Get() == device
      && gStagingDesc.Width == staging.Width && gStagingDesc.Height == staging.Height
      && gStagingDesc.Format == staging.Format) {
      return true;
   }
   // A shape change retires the queued copy: it describes the old surface.
   gPending = PendingFrame{};
   gStaging[0].Reset();
   gStaging[1].Reset();
   gStagingDevice.Reset();
   gStagingDesc = staging;
   if (FAILED(device->CreateTexture2D(&staging, nullptr, gStaging[0].GetAddressOf()))) return false;
   if (FAILED(device->CreateTexture2D(&staging, nullptr, gStaging[1].GetAddressOf()))) {
      gStaging[0].Reset();
      return false;
   }
   gStagingDevice = device;
   gStagingWrite = 0;
   return true;
}

// A DACL that grants only this user and SYSTEM.  The proxy links no security
// API, so the SID comes from ntdll and the ACL is laid out by hand - the same
// shape the injector uses for its private handoff records.
bool account_descriptor(std::vector<std::uint8_t> &descriptor)
{
   using OpenTokenFn = LONG (NTAPI *)(HANDLE, ULONG, PHANDLE);
   using QueryTokenFn = LONG (NTAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   const auto openToken = ntdll == nullptr ? nullptr
      : reinterpret_cast<OpenTokenFn>(GetProcAddress(ntdll, "NtOpenProcessToken"));
   const auto queryToken = ntdll == nullptr ? nullptr
      : reinterpret_cast<QueryTokenFn>(GetProcAddress(ntdll, "NtQueryInformationToken"));
   if (openToken == nullptr || queryToken == nullptr) return false;
   HANDLE token = nullptr;
   if (openToken(GetCurrentProcess(), 0x0008 /* TOKEN_QUERY */, &token) < 0 || token == nullptr)
      return false;
   ULONG bytes = 0;
   queryToken(token, 1 /* TokenUser */, nullptr, 0, &bytes);
   std::vector<std::uint8_t> buffer(bytes);
   const LONG status = queryToken(token, 1, buffer.data(), bytes, &bytes);
   CloseHandle(token);
   if (status < 0 || bytes < sizeof(TOKEN_USER)) return false;
   const auto *user = reinterpret_cast<const TOKEN_USER *>(buffer.data());
   if (user->User.Sid == nullptr) return false;
   const auto *raw = reinterpret_cast<const std::uint8_t *>(user->User.Sid);
   const std::size_t length = 8 + 4 * static_cast<std::size_t>(
      reinterpret_cast<const SID *>(user->User.Sid)->SubAuthorityCount);
   if (static_cast<std::size_t>(raw - buffer.data()) + length > bytes) return false;

   constexpr std::uint8_t kSystemSid[] = {0x01, 0x01, 0, 0, 0, 0, 0, 5, 0x12, 0, 0, 0};
   const std::size_t userAce = sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + length;
   const std::size_t systemAce = sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + sizeof(kSystemSid);
   const std::size_t aclBytes = sizeof(ACL) + userAce + systemAce;
   descriptor.assign(sizeof(SECURITY_DESCRIPTOR) + aclBytes, 0);
   auto *sd = reinterpret_cast<SECURITY_DESCRIPTOR *>(descriptor.data());
   auto *acl = reinterpret_cast<ACL *>(descriptor.data() + sizeof(SECURITY_DESCRIPTOR));
   sd->Revision = SECURITY_DESCRIPTOR_REVISION;
   // Absolute format: sd->Dacl holds a pointer, not a relative offset.
   sd->Control = SE_DACL_PRESENT;
   sd->Dacl = acl;
   acl->AclRevision = ACL_REVISION;
   acl->AclSize = static_cast<WORD>(aclBytes);
   acl->AceCount = 2;
   std::uint8_t *at = reinterpret_cast<std::uint8_t *>(acl) + sizeof(ACL);
   const auto add = [&at](const std::uint8_t *sid, std::size_t sidLength) {
      auto *ace = reinterpret_cast<ACCESS_ALLOWED_ACE *>(at);
      ace->Header.AceType = ACCESS_ALLOWED_ACE_TYPE;
      ace->Header.AceSize =
         static_cast<WORD>(sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + sidLength);
      ace->Mask = 0x1F01FF;   // FILE_ALL_ACCESS
      std::memcpy(&ace->SidStart, sid, sidLength);
      at += ace->Header.AceSize;
   };
   add(raw, length);
   add(kSystemSid, sizeof(kSystemSid));
   return true;
}

bool ensure_section(std::uint32_t pid)
{
   if (gProducerView != nullptr) return true;
   if (pid == 0) return false;
   wchar_t name[96]{};
   proxy_depth_section_name(pid, name);
   std::vector<std::uint8_t> descriptor;
   SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
   if (account_descriptor(descriptor)) attributes.lpSecurityDescriptor = descriptor.data();
   SetLastError(ERROR_SUCCESS);
   gProducerSection = CreateFileMappingW(INVALID_HANDLE_VALUE,
      attributes.lpSecurityDescriptor != nullptr ? &attributes : nullptr, PAGE_READWRITE,
      0, static_cast<DWORD>(kSectionBytes), name);
   if (gProducerSection == nullptr) return false;
   // A same-user process can create the section first (the name is just our pid)
   // and would then receive every depth frame.  Only a section this process made
   // is ours; ERROR_ALREADY_EXISTS covers both a squatter and a stale run.
   if (GetLastError() == ERROR_ALREADY_EXISTS) {
      CloseHandle(gProducerSection);
      gProducerSection = nullptr;
      return false;
   }
   gProducerView = static_cast<ProxyDepthRecord *>(
      MapViewOfFile(gProducerSection, FILE_MAP_WRITE, 0, 0, kSectionBytes));
   if (gProducerView == nullptr) {
      CloseHandle(gProducerSection);
      gProducerSection = nullptr;
      return false;
   }
   *gProducerView = ProxyDepthRecord{};
   return true;
}

enum class Take { Published, NotReady, Failed };

// Copies one staged frame into the section.  DO_NOT_WAIT is the point: Present
// must never block on the GPU copy it queued on the previous frame.
Take take_staging(ID3D11DeviceContext *context, int slot, bool wait,
   const D3D11_TEXTURE2D_DESC &source, std::uint64_t frame)
{
   if (slot < 0 || slot >= kStagingCount || !gStaging[slot]) return Take::Failed;
   D3D11_MAPPED_SUBRESOURCE mapped{};
   gCaptureStage = 7;
   const HRESULT mappedResult = context->Map(gStaging[slot].Get(), 0, D3D11_MAP_READ,
      wait ? 0U : static_cast<UINT>(D3D11_MAP_FLAG_DO_NOT_WAIT), &mapped);
   if (mappedResult == DXGI_ERROR_WAS_STILL_DRAWING) return Take::NotReady;
   if (FAILED(mappedResult)) return Take::Failed;
   if (!ensure_section(static_cast<std::uint32_t>(GetCurrentProcessId()))) {
      context->Unmap(gStaging[slot].Get(), 0);
      gCaptureStage = 10;
      return Take::Failed;
   }

   // The bytes go into the section inside the odd sequence, so a reader either
   // copies a whole frame or sees the sequence move and skips it.
   const std::size_t rowBytes = static_cast<std::size_t>(source.Width) * 4U;
   InterlockedIncrement64(reinterpret_cast<volatile LONG64 *>(&gProducerView->sequence));
   auto *target = reinterpret_cast<std::uint8_t *>(gProducerView) + ProxyDepthPayloadOffset;
   const auto *bytes = static_cast<const std::uint8_t *>(mapped.pData);
   for (UINT row = 0; row < source.Height; ++row) {
      std::memcpy(target + static_cast<std::size_t>(row) * rowBytes,
         bytes + static_cast<std::size_t>(row) * mapped.RowPitch, rowBytes);
   }
   context->Unmap(gStaging[slot].Get(), 0);
   gCaptureStage = 5;

   gProducerView->handle = 1;
   gProducerView->frame = frame;
   gProducerView->writtenMilliseconds = GetTickCount64();
   gProducerView->width = source.Width;
   gProducerView->height = source.Height;
   gProducerView->format = static_cast<std::uint32_t>(source.Format);
   gProducerView->pid = GetCurrentProcessId();
   gProducerView->rowBytes = static_cast<std::uint32_t>(rowBytes);
   gProducerView->payloadBytes = static_cast<std::uint32_t>(rowBytes * source.Height);
   InterlockedIncrement64(reinterpret_cast<volatile LONG64 *>(&gProducerView->sequence));
   gHandle = 1;
   return Take::Published;
}

}   // namespace

void proxy_depth_section_name(std::uint32_t pid, wchar_t (&name)[96])
{
   // Local\ so the section lives only as long as this logon session and a
   // different user's client can never collide with this one.
#ifdef _MSC_VER
   swprintf_s(name, L"Local\\PrismShadeProxyDepth-%lu", static_cast<unsigned long>(pid));
#else
   swprintf(name, 96, L"Local\\PrismShadeProxyDepth-%lu", static_cast<unsigned long>(pid));
#endif
}

// Written by the render thread just before each risky call and read by the
// producer's watchdog: when the render thread hangs, the last value names the call.
volatile LONG gCaptureStage = 0;

std::atomic<std::uint32_t> gExpectWidth{0};
std::atomic<std::uint32_t> gExpectHeight{0};

void proxy_depth_expect(std::uint32_t width, std::uint32_t height)
{
   gExpectWidth.store(width, std::memory_order_relaxed);
   gExpectHeight.store(height, std::memory_order_relaxed);
}

// One predicate for selection and capture both.  A client whose depth is
// 24-bit must not win the selector only to be dropped at the copy: the shared
// record is four-byte R32 depth, so these three formats are the whole set.
bool proxy_depth_format_supported(DXGI_FORMAT format)
{
   switch (format) {
   case DXGI_FORMAT_R32_TYPELESS:
   case DXGI_FORMAT_D32_FLOAT:
   case DXGI_FORMAT_R32_FLOAT:
      return true;
   default:
      return false;
   }
}

// Parses the attach handoff: a hex swapchain pointer, then optional pid and
// process creation time.  The old writer's file is the pointer alone and is
// still accepted; when the extra fields are there they must name this process,
// because a pointer reused by a later run is indistinguishable from a live one.
bool proxy_handoff_pointer(const char *text, std::uintptr_t &pointer)
{
   if (text == nullptr) return false;
   char *end = nullptr;
   const unsigned long long value = _strtoui64(text, &end, 16);
   if (end == text || value == 0) return false;
   const unsigned long pid = strtoul(end, &end, 10);
   const unsigned long long created = _strtoui64(end, &end, 16);
   if (pid != 0 && pid != GetCurrentProcessId()) return false;
   if (created != 0) {
      FILETIME creation{}, exited{}, kernel{}, user{};
      unsigned long long stamp = 0;
      if (!GetProcessTimes(GetCurrentProcess(), &creation, &exited, &kernel, &user)) return false;
      std::memcpy(&stamp, &creation, sizeof(stamp));
      if (stamp != created) return false;
   }
   pointer = static_cast<std::uintptr_t>(value);
   return true;
}

bool proxy_depth_capture(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *depth, std::uint64_t frame)
{
   if (!device || !context || !depth) return false;
   D3D11_TEXTURE2D_DESC source{};
   depth->GetDesc(&source);
   if (source.Width == 0 || source.Height == 0 || source.Width > 4096
      || source.Height > 4096) {
      return false;
   }
   if (!proxy_depth_format_supported(source.Format)) {
      gCaptureStage = 8;
      return false;
   }
   // The record carries one 2D frame: an array is refused rather than resolved
   // as its first slice and published as if it were the scene.
   if (source.ArraySize != 1) return false;
   // Exact swap chain size only.  The game clears 512 and 1024 shadow cascades
   // through this same entry; 1024 passes a flat floor and publishes a cascade as
   // depth, which is the shape captured in the 17:35 run (0x04000400).
   if (gExpectWidth.load(std::memory_order_relaxed) != 0
      && (source.Width != gExpectWidth.load(std::memory_order_relaxed)
         || source.Height != gExpectHeight.load(std::memory_order_relaxed))) {
      gCaptureStage = 13;
      return false;
   }

   // The clear hands over whatever is bound, and the game clears several small
   // cascades before it clears the main target.  A take below the window's own
   // resolution is a cascade or a bloom chain, never the scene depth, and
   // publishing one would put a shadow map on the wire and call it depth.
   if (source.Width < 1024) return false;
   const std::size_t sourceRowBytes = static_cast<std::size_t>(source.Width) * 4U;
   if (sourceRowBytes * static_cast<std::size_t>(source.Height) > ProxyDepthPayloadBytes) {
      gCaptureStage = 9;
      return false;
   }

   std::lock_guard<std::mutex> lock(gCaptureLock);

   // Read the previous frame's copy before queueing this one.  DO_NOT_WAIT
   // turns "GPU still busy" into a dropped frame, never a stall on Present.
   bool published = false;
   if (gPending.slot >= 0) {
      const Take previous = take_staging(context, gPending.slot, false, gPending.source,
         gPending.frame);
      if (previous == Take::NotReady) return false;
      gPending.slot = -1;
      if (previous != Take::Published) return false;
      published = true;
   }

   ID3D11Texture2D *surface = depth;
   D3D11_TEXTURE2D_DESC stagingSource = source;
   if (source.SampleDesc.Count != 1) {
      // Multisampled depth is the normal case on this client.  ResolveSubresource
      // produces zeros for depth, so the shader pass writes the R32 target and
      // that target - not the multisampled source - is what gets staged.
      gCaptureStage = 12;
      if (!ensure_resolve(device, source) || !run_resolve(device, context, depth)) {
         return published;
      }
      surface = gResolve.Get();
      stagingSource = gResolveDesc;
   }

   if (!ensure_staging(device, stagingSource)) {
      gCaptureStage = 3;
      return published;
   }

   const int slot = gStagingWrite;
   gStagingWrite ^= 1;
   gCaptureStage = 4;
   context->CopyResource(gStaging[slot].Get(), surface);
   gPending.slot = slot;
   gPending.source = source;
   gPending.frame = frame;
   return published;
}

// The sample seam asks for a frame now; Present never takes this path.  Blocks
// on the queued copy and publishes it, so a caller that has no frame boundary to
// wait for still gets the frame it just queued.
bool proxy_depth_drain(ID3D11DeviceContext *context)
{
   if (context == nullptr) return false;
   std::lock_guard<std::mutex> lock(gCaptureLock);
   if (gPending.slot < 0) return false;
   const Take taken = take_staging(context, gPending.slot, true, gPending.source,
      gPending.frame);
   gPending.slot = -1;
   return taken == Take::Published;
}

// One staging read of the captured surface, written as a raw frame: a small header
// then the rows.  It exists so a depth frame can be looked at instead of described.
bool proxy_depth_snapshot(ID3D11DeviceContext *context, ID3D11Texture2D *depth,
   const wchar_t *path)
{
   if (context == nullptr || depth == nullptr || path == nullptr) return false;
   D3D11_TEXTURE2D_DESC desc{};
   depth->GetDesc(&desc);
   if (desc.ArraySize != 1) return false;
   ID3D11Device *device = nullptr;
   context->GetDevice(&device);
   if (device == nullptr) return false;
   std::lock_guard<std::mutex> lock(gCaptureLock);
   ID3D11Texture2D *surface = depth;
   D3D11_TEXTURE2D_DESC readback = desc;
   if (desc.SampleDesc.Count != 1) {
      if (!ensure_resolve(device, desc) || !run_resolve(device, context, depth)) {
         device->Release();
         return false;
      }
      surface = gResolve.Get();
      readback = gResolveDesc;
   }
   D3D11_TEXTURE2D_DESC staging = readback;
   staging.Usage = D3D11_USAGE_STAGING;
   staging.BindFlags = 0;
   staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   staging.MiscFlags = 0;
   staging.ArraySize = 1;
   staging.MipLevels = 1;
   staging.SampleDesc.Count = 1;
   staging.SampleDesc.Quality = 0;
   ComPtr<ID3D11Texture2D> copy;
   const HRESULT created = device->CreateTexture2D(&staging, nullptr, copy.GetAddressOf());
   device->Release();
   if (FAILED(created)) return false;
   context->CopyResource(copy.Get(), surface);
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
   HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
      FILE_ATTRIBUTE_NORMAL, nullptr);
   bool ok = file != INVALID_HANDLE_VALUE;
   if (ok) {
      DWORD written = 0;
      const std::uint32_t header[3] = { desc.Width, desc.Height,
         static_cast<std::uint32_t>(desc.Format) };
      ok = WriteFile(file, header, sizeof(header), &written, nullptr) != 0;
      const std::uint32_t rowBytes = readback.Width
         * (readback.Format == DXGI_FORMAT_R32G8X24_TYPELESS
            || readback.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ? 8u : 4u);
      for (UINT y = 0; ok && y < desc.Height; ++y) {
         const auto *row = static_cast<const unsigned char *>(mapped.pData)
            + static_cast<std::size_t>(y) * mapped.RowPitch;
         ok = WriteFile(file, row, rowBytes, &written, nullptr) != 0;
      }
      CloseHandle(file);
   }
   context->Unmap(copy.Get(), 0);
   return ok;
}

bool proxy_depth_open(std::uint32_t pid)
{
   if (gReaderView != nullptr) return true;
   if (pid == 0) return false;
   wchar_t name[96]{};
   proxy_depth_section_name(pid, name);
   gReaderSection = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
   if (gReaderSection == nullptr) return false;
   gReaderView = static_cast<const ProxyDepthRecord *>(
      MapViewOfFile(gReaderSection, FILE_MAP_READ, 0, 0, kSectionBytes));
   if (gReaderView == nullptr) {
      CloseHandle(gReaderSection);
      gReaderSection = nullptr;
      return false;
   }
   gReaderPid = pid;
   return true;
}

void proxy_depth_close()
{
   if (gReaderView != nullptr) {
      UnmapViewOfFile(gReaderView);
      gReaderView = nullptr;
   }
   gReaderPid = 0;
   if (gReaderSection != nullptr) {
      CloseHandle(gReaderSection);
      gReaderSection = nullptr;
   }
   if (gProducerView != nullptr) {
      UnmapViewOfFile(gProducerView);
      gProducerView = nullptr;
   }
   if (gProducerSection != nullptr) {
      CloseHandle(gProducerSection);
      gProducerSection = nullptr;
   }
   {
      std::lock_guard<std::mutex> lock(gCaptureLock);
      gPending = PendingFrame{};
      gStaging[0].Reset();
      gStaging[1].Reset();
      gStagingDevice.Reset();
      gStagingDesc = {};
      gResolve.Reset();
      gResolveDevice.Reset();
      gResolveDesc = {};
      release_resolve_views();
      release_input_views();
      gResolvePass = ResolvePass{};
   }
   gHandle = 0;
}

std::uint64_t proxy_depth_handle()
{
   return gHandle;
}

bool proxy_depth_raw(std::uint64_t *sequence, std::uint64_t *handle,
   std::uint32_t *width, std::uint32_t *height)
{
   if (gReaderView == nullptr) return false;
   if (sequence) *sequence = gReaderView->sequence;
   if (handle) *handle = gReaderView->handle;
   if (width) *width = gReaderView->width;
   if (height) *height = gReaderView->height;
   return true;
}

bool proxy_depth_read(ProxyDepthRecord &record)
{
   if (gReaderView == nullptr) return false;
   const std::uint64_t before = gReaderView->sequence;
   if (before == 0 || (before & 1) != 0) return false;
   ProxyDepthRecord copy{};
   copy.handle = gReaderView->handle;
   copy.frame = gReaderView->frame;
   copy.writtenMilliseconds = gReaderView->writtenMilliseconds;
   copy.width = gReaderView->width;
   copy.height = gReaderView->height;
   copy.format = gReaderView->format;
   copy.pid = gReaderView->pid;
   copy.rowBytes = gReaderView->rowBytes;
   copy.payloadBytes = gReaderView->payloadBytes;
   const std::uint64_t after = gReaderView->sequence;
   if (before != after) return false;
   if (copy.handle == 0 || copy.width == 0 || copy.height == 0) return false;
   if (copy.pid != gReaderPid) return false;
   copy.sequence = after;
   record = copy;
   return true;
}

bool proxy_depth_copy(std::vector<float> &pixels)
{
   if (gReaderView == nullptr) return false;
   const std::uint64_t before = gReaderView->sequence;
   if (before == 0 || (before & 1) != 0) return false;
   const std::uint32_t width = gReaderView->width;
   const std::uint32_t height = gReaderView->height;
   const std::uint32_t payload = gReaderView->payloadBytes;
   if (gReaderView->pid != gReaderPid) return false;
   if (width == 0 || height == 0) return false;
   if (payload == 0 || payload > ProxyDepthPayloadBytes) return false;
   if (static_cast<std::uint64_t>(payload) != static_cast<std::uint64_t>(width) * height * 4U) return false;
   const auto *source = reinterpret_cast<const std::uint8_t *>(gReaderView) + ProxyDepthPayloadOffset;
   pixels.resize(static_cast<std::size_t>(width) * height);
   std::memcpy(pixels.data(), source, payload);
   const std::uint64_t after = gReaderView->sequence;
   if (before != after) return false;
   return true;
}

}

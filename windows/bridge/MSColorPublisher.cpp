#include "MSColorPublisher.h"
#include "MSDepthPublisher.h"
#include "../transport/MSColorPacket.h"
#include "../transport/MSWindowsPipe.h"
#include "../platform/MSProcessLog.h"

#include <dxgi.h>
#include <wrl/client.h>
#include <atomic>
#include <mutex>
#include <process.h>
#include <exception>

namespace prismshade::windows {

using Microsoft::WRL::ComPtr;
// Defined in MSDepthPublisher.cpp beside the account-only pipe DACL.
Handle create_publisher_pipe(const wchar_t *name, DWORD openMode, DWORD pipeMode, DWORD buffer);
static Handle stopped;
static Handle updated;
static Handle worker;
static std::atomic<bool> connected{false};
static std::atomic<std::uint64_t> connection{0};
static SrwMutex mailbox;
static ColorFrame latest{};
static bool available = false;
static ComPtr<ID3D11Texture2D> shared;
static ComPtr<IDXGIKeyedMutex> ownership;
static ComPtr<ID3D11Device> producer;
static D3D11_TEXTURE2D_DESC descriptor{};
static std::uint64_t generation = 0;
static std::uint64_t resourceConnection = 0;
static std::uint64_t adapter = 0;
static std::uint64_t sharedHandle = 0;

static void serve(FILE *log)
{
   DWORD lastError = 0;
   while (WaitForSingleObject(stopped.get(), 0) != WAIT_OBJECT_0) {
      Handle pipe(create_publisher_pipe(color_pipe(GetCurrentProcessId()).c_str(),
         PIPE_ACCESS_OUTBOUND, PIPE_TYPE_BYTE | PIPE_WAIT, 4096));
      if (!pipe) {
         // A squatter or a transient error must not end publishing for the
         // session; back off and retry, logging only when the reason changes.
         const DWORD error = GetLastError();
         if (log && error != lastError)
            std::fprintf(log, "ERROR color pipe creation failed Windows error=%lu\n", error);
         lastError = error;
         if (WaitForSingleObject(stopped.get(), 1000) == WAIT_OBJECT_0) break;
         continue;
      }
      lastError = 0;
      if (!pipe_connect(pipe.get(), stopped.get(), 1000)) continue;
      {
         std::lock_guard<SrwMutex> guard(mailbox);
         available = false;
      }
      ++connection;
      connected = true;
      ULONG clientPid = 0;
      Handle client;
      if (GetNamedPipeClientProcessId(pipe.get(), &clientPid))
         client.reset(OpenProcess(SYNCHRONIZE, FALSE, clientPid));
      const HANDLE events[] = {stopped.get(), updated.get(), client.get()};
      while (true) {
         const DWORD waited = WaitForMultipleObjects(client ? 3U : 2U, events, FALSE, 1000);
         const bool ending = waited == WAIT_OBJECT_0 || waited == WAIT_FAILED
            || (client && waited == WAIT_OBJECT_0 + 2);
         if (ending) break;
         ColorFrame frame{};
         {
            std::lock_guard<SrwMutex> guard(mailbox);
            if (!available) continue;
            frame = latest;
            available = false;
         }
         auto packet = encode_color(frame);
         if (!pipe_transfer(pipe.get(), packet.data(), static_cast<DWORD>(packet.size()), true, stopped.get(), 250)) break;
      }
      connected = false;
      DisconnectNamedPipe(pipe.get());
   }
}

static unsigned int __stdcall worker_entry(void *)
{
   try {
      ProcessLog log(module_directory(reinterpret_cast<LPCWSTR>(&worker_entry)), L"capture-color");
      if (log.file()) std::fputs("START color publisher worker\n", log.file());
      try { serve(log.file()); }
      catch (const std::exception &error) { if (log.file()) std::fprintf(log.file(), "ERROR color publisher exception: %s\n", error.what()); }
      catch (...) { if (log.file()) std::fputs("ERROR color publisher unknown exception\n", log.file()); }
      if (log.file()) std::fprintf(log.file(), "STOP color publisher requested=%u\n",
         WaitForSingleObject(stopped.get(), 0) == WAIT_OBJECT_0 ? 1U : 0U);
   } catch (...) { OutputDebugStringW(L"PrismShade color publisher diagnostics failed\n"); }
   connected = false;
   return 0;
}

bool color_publisher_start()
{
   // Same rule as the depth publisher: the page store needs no worker, and the
   // pipe worker is a development-only path.
   if (publisher_bridge_active()) return false;
#if defined(PRISMSHADE_ALLOW_PIPE_PUBLISHER)
   stopped.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
   updated.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
   if (!stopped || !updated) return false;
   worker.reset(reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, worker_entry, nullptr, 0, nullptr)));
   return static_cast<bool>(worker);
#else
   return false;
#endif
}

void color_publisher_stop()
{
   if (stopped) SetEvent(stopped.get());
   if (worker) WaitForSingleObject(worker.get(), INFINITE);
   worker.reset();
   stopped.reset();
   updated.reset();
   connected = false;
   shared.Reset();
   ownership.Reset();
   producer.Reset();
}

static TextureFormat texture_format(DXGI_FORMAT format)
{
   switch (format) {
      case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return TextureFormat::Rgba8;
      case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return TextureFormat::Bgra8;
      default: return TextureFormat::Unknown;
   }
}

void export_color(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *source, std::uint64_t frameIndex, std::uint64_t capturedMilliseconds)
{
   if (!connected) return;
   D3D11_TEXTURE2D_DESC sourceDesc{};
   source->GetDesc(&sourceDesc);
   const auto format = texture_format(sourceDesc.Format);
   if (format == TextureFormat::Unknown || sourceDesc.SampleDesc.Count != 1) return;
   const auto session = connection.load();
   const DXGI_FORMAT exportFormat = format == TextureFormat::Rgba8
      ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
   const bool rebuild = !shared || producer.Get() != device || resourceConnection != session
      || descriptor.Width != sourceDesc.Width || descriptor.Height != sourceDesc.Height
      || descriptor.Format != exportFormat;
   if (rebuild) {
      shared.Reset();
      ownership.Reset();
      descriptor = sourceDesc;
      descriptor.Format = exportFormat;
      descriptor.MipLevels = 1;
      descriptor.ArraySize = 1;
      descriptor.Usage = D3D11_USAGE_DEFAULT;
      descriptor.CPUAccessFlags = 0;
      descriptor.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
      descriptor.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
      if (FAILED(device->CreateTexture2D(&descriptor, nullptr, shared.GetAddressOf()))
         || FAILED(shared.As(&ownership))) {
         shared.Reset();
         ownership.Reset();
         return;
      }
      ComPtr<IDXGIResource> resource;
      ComPtr<IDXGIDevice> dxgiDevice;
      ComPtr<IDXGIAdapter> dxgiAdapter;
      DXGI_ADAPTER_DESC adapterDesc{};
      HANDLE token = nullptr;
      if (FAILED(shared.As(&resource)) || FAILED(resource->GetSharedHandle(&token))
         || FAILED(device->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf())))
         || FAILED(dxgiDevice->GetAdapter(dxgiAdapter.GetAddressOf()))
         || FAILED(dxgiAdapter->GetDesc(&adapterDesc))) {
         shared.Reset();
         return;
      }
      std::memcpy(&adapter, &adapterDesc.AdapterLuid, sizeof(adapter));
      sharedHandle = reinterpret_cast<std::uintptr_t>(token);
      producer = device;
      resourceConnection = session;
      ++generation;
   }
   std::unique_lock<SrwMutex> guard(mailbox, std::try_to_lock);
   if (!guard) return;
   // The key is handed back on every exit, including a copy that faults.
   struct Keyed {
      IDXGIKeyedMutex *mutex;
      bool held = false;
      ~Keyed() { if (held) mutex->ReleaseSync(1); }
   } key{ownership.Get()};
   const HRESULT acquired = key.mutex->AcquireSync(0, 0);
   if (acquired == static_cast<HRESULT>(WAIT_ABANDONED)) {
      // The previous owner died holding the key: it is ours now, but the
      // surface is unknown.  Hand it to the consumer with the key it waits for
      // and rebuild the surface on the next frame.
      key.mutex->ReleaseSync(1);
      shared.Reset();
      return;
   }
   if (acquired != S_OK) return;
   key.held = true;
   context->CopyResource(shared.Get(), source);
   context->Flush();
   const HRESULT released = key.mutex->ReleaseSync(1);
   key.held = false;
   if (FAILED(released)) {
      shared.Reset();
      return;
   }
   ColorFrame frame{};
   frame.capturedMilliseconds = capturedMilliseconds;
   frame.frame.flags = ColorValid | ViewportValid | KeyedMutex;
   frame.frame.session = session;
   frame.frame.index = frameIndex;
   frame.frame.generation = generation;
   frame.frame.adapter = adapter;
   frame.frame.colorHandle = sharedHandle;
   frame.frame.colorWidth = frame.frame.viewportWidth = descriptor.Width;
   frame.frame.colorHeight = frame.frame.viewportHeight = descriptor.Height;
   frame.frame.colorFormat = format;
   frame.frame.acquireKey = 1;
   latest = frame;
   available = true;
   SetEvent(updated.get());
}

}

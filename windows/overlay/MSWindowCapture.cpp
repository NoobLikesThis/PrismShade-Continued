#include "MSWindowCapture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <new>
#include <inspectable.h>
#include <roapi.h>
#include <winstring.h>

// The capture types are WinRT ABI interfaces. The shipping MSVC build takes
// Microsoft's declarations from the Windows SDK, so the vtables and IIDs are
// theirs. MinGW's SDK stops at IGraphicsCaptureSession, so the cross build
// carries the matching declarations here.
#ifdef _MSC_VER
#pragma warning(push, 3)
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#pragma warning(pop)
#endif

namespace prismshade::windows {

// These interfaces are implemented by Windows, outside this translation unit.
// Internal linkage lets GCC treat the hierarchy as closed and replace WinRT
// vtable calls with __cxa_pure_virtual, even though activation succeeded.
// Keep the ABI types in a named namespace, including optional SDK extensions.
namespace capture_detail {

#define PRISMSHADE_IID(Interface, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) \
   template <> \
   const IID &iid_of<Interface>() \
   { \
      static const IID iid = {l, w1, w2, {b1, b2, b3, b4, b5, b6, b7, b8}}; \
      return iid; \
   }

#ifdef _MSC_VER

namespace abi = ABI::Windows::Graphics::Capture;
using ABI::Windows::Foundation::IClosable;
using ABI::Windows::Graphics::SizeInt32;
using ABI::Windows::Graphics::DirectX::DirectXPixelFormat;
using ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized;
using ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice;
using ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface;
using Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;
using ItemInterop = IGraphicsCaptureItemInterop;

template <typename Interface>
const IID &iid_of()
{
   return __uuidof(Interface);
}

using FrameArrivedHandler = ABI::Windows::Foundation::ITypedEventHandler<abi::Direct3D11CaptureFramePool *, IInspectable *>;
using ItemClosedHandler = ABI::Windows::Foundation::ITypedEventHandler<abi::GraphicsCaptureItem *, IInspectable *>;

#else

struct SizeInt32 {
   INT32 Width;
   INT32 Height;
};

struct EventRegistrationToken {
   INT64 value;
};

enum DirectXPixelFormat : int {
   DirectXPixelFormat_B8G8R8A8UIntNormalized = 87,
};

struct IDirect3DDevice : IInspectable {
   virtual HRESULT STDMETHODCALLTYPE Trim() = 0;
};

struct IDirect3DSurface : IInspectable {
   virtual HRESULT STDMETHODCALLTYPE get_Description(void *description) = 0;
};

struct IClosable : IInspectable {
   virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};

namespace abi {

struct IGraphicsCaptureItem : IInspectable {
   virtual HRESULT STDMETHODCALLTYPE get_DisplayName(HSTRING *value) = 0;
   virtual HRESULT STDMETHODCALLTYPE get_Size(SizeInt32 *value) = 0;
   virtual HRESULT STDMETHODCALLTYPE add_Closed(void *handler, EventRegistrationToken *token) = 0;
   virtual HRESULT STDMETHODCALLTYPE remove_Closed(EventRegistrationToken token) = 0;
};

struct IGraphicsCaptureSession : IInspectable {
   virtual HRESULT STDMETHODCALLTYPE StartCapture() = 0;
};

struct IGraphicsCaptureSession2 : IInspectable {
   virtual HRESULT STDMETHODCALLTYPE get_IsCursorCaptureEnabled(unsigned char *value) = 0;
   virtual HRESULT STDMETHODCALLTYPE put_IsCursorCaptureEnabled(unsigned char value) = 0;
};

struct IGraphicsCaptureSession3 : IInspectable {
   virtual HRESULT STDMETHODCALLTYPE get_IsBorderRequired(unsigned char *value) = 0;
   virtual HRESULT STDMETHODCALLTYPE put_IsBorderRequired(unsigned char value) = 0;
};

struct IGraphicsCaptureSessionStatics : IInspectable {
   virtual HRESULT STDMETHODCALLTYPE IsSupported(unsigned char *value) = 0;
};

struct IDirect3D11CaptureFrame : IInspectable {
   virtual HRESULT STDMETHODCALLTYPE get_Surface(IDirect3DSurface **value) = 0;
   virtual HRESULT STDMETHODCALLTYPE get_SystemRelativeTime(INT64 *value) = 0;
   virtual HRESULT STDMETHODCALLTYPE get_ContentSize(SizeInt32 *value) = 0;
};

struct IDirect3D11CaptureFramePool : IInspectable {
   virtual HRESULT STDMETHODCALLTYPE Recreate(IDirect3DDevice *device, DirectXPixelFormat format, INT32 buffers, SizeInt32 size) = 0;
   virtual HRESULT STDMETHODCALLTYPE TryGetNextFrame(IDirect3D11CaptureFrame **frame) = 0;
   virtual HRESULT STDMETHODCALLTYPE add_FrameArrived(void *handler, EventRegistrationToken *token) = 0;
   virtual HRESULT STDMETHODCALLTYPE remove_FrameArrived(EventRegistrationToken token) = 0;
   virtual HRESULT STDMETHODCALLTYPE CreateCaptureSession(IGraphicsCaptureItem *item, IGraphicsCaptureSession **session) = 0;
   virtual HRESULT STDMETHODCALLTYPE get_DispatcherQueue(void **queue) = 0;
};

struct IDirect3D11CaptureFramePoolStatics2 : IInspectable {
   virtual HRESULT STDMETHODCALLTYPE CreateFreeThreaded(IDirect3DDevice *device, DirectXPixelFormat format, INT32 buffers,
                                                       SizeInt32 size, IDirect3D11CaptureFramePool **pool) = 0;
};

}

struct ItemInterop : IUnknown {
   virtual HRESULT STDMETHODCALLTYPE CreateForWindow(HWND window, REFIID iid, void **item) = 0;
   virtual HRESULT STDMETHODCALLTYPE CreateForMonitor(HMONITOR monitor, REFIID iid, void **item) = 0;
};

struct IDirect3DDxgiInterfaceAccess : IUnknown {
   virtual HRESULT STDMETHODCALLTYPE GetInterface(REFIID iid, void **object) = 0;
};

struct FrameArrivedHandler : IUnknown {
   virtual HRESULT STDMETHODCALLTYPE Invoke(abi::IDirect3D11CaptureFramePool *sender, IInspectable *args) = 0;
};

struct ItemClosedHandler : IUnknown {
   virtual HRESULT STDMETHODCALLTYPE Invoke(abi::IGraphicsCaptureItem *sender, IInspectable *args) = 0;
};

// Only the interfaces the class asks for by IID; the rest come typed out of
// factory and pool methods.
template <typename Interface>
const IID &iid_of();

PRISMSHADE_IID(abi::IGraphicsCaptureItem, 0x79C3F95B, 0x31F7, 0x4EC2, 0xA4, 0x64, 0x63, 0x2E, 0xF5, 0xD3, 0x07, 0x60)
PRISMSHADE_IID(abi::IGraphicsCaptureSession2, 0x2C39AE40, 0x7D2E, 0x5044, 0x80, 0x4E, 0x8B, 0x67, 0x99, 0xD4, 0xCF, 0x9E)
PRISMSHADE_IID(abi::IGraphicsCaptureSession3, 0xF2CDD966, 0x22AE, 0x5EA1, 0x95, 0x96, 0x3A, 0x28, 0x93, 0x44, 0xC3, 0xBE)
PRISMSHADE_IID(abi::IGraphicsCaptureSessionStatics, 0x2224A540, 0x5974, 0x49AA, 0xB2, 0x32, 0x08, 0x82, 0x53, 0x6F, 0x4C, 0xB5)
PRISMSHADE_IID(abi::IDirect3D11CaptureFramePoolStatics2, 0x589B103F, 0x6BBC, 0x5DF5, 0xA9, 0x91, 0x02, 0xE2, 0x8B, 0x3B, 0x66, 0xD5)
PRISMSHADE_IID(ItemInterop, 0x3628E81B, 0x3CAC, 0x4C60, 0xB7, 0xF4, 0x23, 0xCE, 0x0E, 0x0C, 0x33, 0x56)
PRISMSHADE_IID(IDirect3DDevice, 0xA37624AB, 0x8D5F, 0x4650, 0x9D, 0x3E, 0x9E, 0xAE, 0x3D, 0x9B, 0xC6, 0x70)
PRISMSHADE_IID(IDirect3DDxgiInterfaceAccess, 0xA9B3D012, 0x3DF2, 0x4EE3, 0xB8, 0xD1, 0x86, 0x95, 0xF4, 0x57, 0xD3, 0xC1)
PRISMSHADE_IID(IClosable, 0x30D5A829, 0x7FA4, 0x4026, 0x83, 0xBB, 0xD7, 0x5B, 0xAE, 0x4E, 0xA9, 0x9E)

#endif

struct TimeSpanValue {
   INT64 Duration;
};

// GraphicsCaptureSession.MinUpdateInterval, from Windows 11 24H2. Declared
// here for both compilers, since a Windows SDK older than 24H2 lacks it.
struct CaptureSessionUpdateInterval : IInspectable {
   virtual HRESULT STDMETHODCALLTYPE get_MinUpdateInterval(TimeSpanValue *value) = 0;
   virtual HRESULT STDMETHODCALLTYPE put_MinUpdateInterval(TimeSpanValue value) = 0;
};

PRISMSHADE_IID(CaptureSessionUpdateInterval, 0x67C0EA62, 0x1F85, 0x5061, 0x92, 0x5A, 0x23, 0x9B, 0xE0, 0xAC, 0x09, 0xCB)

#undef PRISMSHADE_IID

// TypedEventHandler<Direct3D11CaptureFramePool, Object>, the FrameArrived
// delegate, and IAgileObject, which marks it callable from the pool's own
// threads.
constexpr IID kFrameArrivedHandlerIid = {0x51A947F7, 0x79CF, 0x5A3E, {0xA3, 0xA5, 0x12, 0x89, 0xCF, 0xA6, 0xDF, 0xE8}};
constexpr IID kItemClosedHandlerIid = {0xE9C610C0, 0xA68C, 0x5BD9, {0x80, 0x21, 0x85, 0x89, 0x34, 0x6E, 0xEE, 0xE2}};
constexpr IID kAgileObjectIid = {0x94EA2B94, 0xE9CC, 0x49E0, {0xC0, 0xFF, 0xEE, 0x64, 0xCA, 0x8F, 0x5B, 0x90}};

// RO_E_CLOSED: the capture item or its pool was closed (window recreation,
// device reset, fullscreen transition).
constexpr HRESULT kCaptureClosed = static_cast<HRESULT>(0x80000013UL);

template <class Type>
using Pointer = Microsoft::WRL::ComPtr<Type>;

// One buffer is kept free for the pool to write into, the rest hold queued
// frames (the one handed over plus up to two waiting). That consumes frames
// in order and drops the oldest when the consumer falls behind, never the
// newest, with at most two frames of backlog.
constexpr INT32 kPoolBuffers = 4;
constexpr std::size_t kMaxQueuedFrames = static_cast<std::size_t>(kPoolBuffers) - 1;

// Windows 11 24H2 delivers at most 60 frames a second unless a session asks
// for less time between frames; one millisecond, in 100 ns units, leaves the
// display's refresh as the only limit.
constexpr INT64 kMinimumUpdateInterval = 10000;
constexpr const wchar_t *kItemClass = L"Windows.Graphics.Capture.GraphicsCaptureItem";
constexpr const wchar_t *kPoolClass = L"Windows.Graphics.Capture.Direct3D11CaptureFramePool";
constexpr const wchar_t *kSessionClass = L"Windows.Graphics.Capture.GraphicsCaptureSession";

// The WinRT entry points, bound at run time so an older Windows without them
// reports a missing export rather than a missing DLL at load.
struct Runtime {
   HRESULT(WINAPI *initialize)(RO_INIT_TYPE) = nullptr;
   HRESULT(WINAPI *activation_factory)(HSTRING, REFIID, void **) = nullptr;
   HRESULT(WINAPI *string_reference)(PCWSTR, UINT32, HSTRING_HEADER *, HSTRING *) = nullptr;
   HRESULT(WINAPI *device_from_dxgi)(IDXGIDevice *, IInspectable **) = nullptr;

   bool complete() const
   {
      return initialize && activation_factory && string_reference && device_from_dxgi;
   }
};

const Runtime &runtime()
{
   static const Runtime loaded = [] {
      Runtime result;
      const HMODULE combase = LoadLibraryW(L"combase.dll");
      const HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
      if (combase) {
         result.initialize = function_address<decltype(result.initialize)>(combase, "RoInitialize");
         result.activation_factory = function_address<decltype(result.activation_factory)>(combase, "RoGetActivationFactory");
         result.string_reference = function_address<decltype(result.string_reference)>(combase, "WindowsCreateStringReference");
      }
      if (d3d11) {
         result.device_from_dxgi = function_address<decltype(result.device_from_dxgi)>(d3d11, "CreateDirect3D11DeviceFromDXGIDevice");
      }
      return result;
   }();
   return loaded;
}

HRESULT initialize_runtime()
{
   const Runtime &entry = runtime();
   if (!entry.complete()) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
   const HRESULT result = entry.initialize(RO_INIT_MULTITHREADED);
   // The thread may already hold an apartment of the other kind; activation
   // still works in it.
   const bool usable = SUCCEEDED(result) || result == RPC_E_CHANGED_MODE;
   return usable ? S_OK : result;
}

template <typename Interface>
HRESULT activation_factory(const wchar_t *className, Pointer<Interface> &factory)
{
   const Runtime &entry = runtime();
   HSTRING_HEADER header{};
   HSTRING name = nullptr;
   const HRESULT named = entry.string_reference(className, static_cast<UINT32>(std::wcslen(className)), &header, &name);
   if (FAILED(named)) return named;
   return entry.activation_factory(name, iid_of<Interface>(), reinterpret_cast<void **>(factory.ReleaseAndGetAddressOf()));
}

void close(IInspectable *object)
{
   if (!object) return;
   Pointer<IClosable> closable;
   if (SUCCEEDED(object->QueryInterface(iid_of<IClosable>(), reinterpret_cast<void **>(closable.GetAddressOf())))) closable->Close();
}

// Frames taken from the pool and waiting for the render loop, oldest first.
// Held frames keep their pool buffer, so the queue sits below the pool size:
// the pool always has one buffer free to accept the next frame instead of
// dropping it.
struct FrameQueue {
   // poolLock serializes pool calls (TryGetNextFrame in the callback, Recreate
   // in next_frame); lock guards the queue itself. Order: poolLock, then lock.
   std::mutex poolLock;
   std::mutex lock;
   std::array<Pointer<abi::IDirect3D11CaptureFrame>, kMaxQueuedFrames> frames;
   std::size_t count = 0;
};

void enqueue_frame(FrameQueue &queue, Pointer<abi::IDirect3D11CaptureFrame> &candidate, std::atomic<unsigned long long> &seen)
{
   seen.fetch_add(1, std::memory_order_relaxed);
   if (queue.count == kMaxQueuedFrames) {
      close(queue.frames[0].Get());
      for (std::size_t index = 1; index < queue.count; ++index) queue.frames[index - 1] = queue.frames[index];
      queue.frames[queue.count - 1].Reset();
      --queue.count;
   }
   queue.frames[queue.count++] = candidate;
}

// Pulls every frame the pool holds into the bounded queue. Called from the
// pool's FrameArrived callback and, as a fallback, from next_frame; poolLock
// keeps pool calls serialized with Recreate.
void drain_pool(FrameQueue &queue, std::atomic<bool> &closed, abi::IDirect3D11CaptureFramePool *pool,
   std::atomic<unsigned long long> &seen)
{
   if (!pool) return;
   std::lock_guard<std::mutex> poolGuard(queue.poolLock);
   for (INT32 drained = 0; drained < kPoolBuffers; ++drained) {
      if (closed.load(std::memory_order_acquire)) return;
      Pointer<abi::IDirect3D11CaptureFrame> candidate;
      const HRESULT result = pool->TryGetNextFrame(candidate.GetAddressOf());
      if (FAILED(result)) {
         if (result == kCaptureClosed) closed.store(true, std::memory_order_release);
         return;
      }
      if (!candidate) return;
      std::lock_guard<std::mutex> guard(queue.lock);
      if (closed.load(std::memory_order_acquire)) {
         close(candidate.Get());
         return;
      }
      enqueue_frame(queue, candidate, seen);
   }
}

bool take_queued(FrameQueue &queue, Pointer<abi::IDirect3D11CaptureFrame> &out, bool &more)
{
   std::lock_guard<std::mutex> guard(queue.lock);
   if (queue.count == 0) return false;
   out = queue.frames[0];
   for (std::size_t index = 1; index < queue.count; ++index) queue.frames[index - 1] = queue.frames[index];
   queue.frames[queue.count - 1].Reset();
   --queue.count;
   more = queue.count != 0;
   return true;
}

// Takes frames from the pool as they arrive, before the pool can overwrite
// or drop them, and wakes the render loop. Holds its own event handle and
// shared queue so it stays safe for as long as the pool keeps a reference.
class FrameArrived final : public FrameArrivedHandler {
public:
   FrameArrived(HANDLE event, std::shared_ptr<FrameQueue> queue, std::shared_ptr<std::atomic<bool>> closed,
      std::shared_ptr<std::atomic<unsigned long long>> seen)
      : event_(event), queue_(std::move(queue)), closed_(std::move(closed)), seen_(std::move(seen))
   {
   }

   ~FrameArrived()
   {
      CloseHandle(event_);
   }

   FrameArrived(const FrameArrived &) = delete;
   FrameArrived &operator=(const FrameArrived &) = delete;

   HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **object) override
   {
      if (!object) return E_POINTER;
      const bool known = IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, kAgileObjectIid) || IsEqualIID(iid, kFrameArrivedHandlerIid);
      if (!known) {
         *object = nullptr;
         return E_NOINTERFACE;
      }
      *object = static_cast<FrameArrivedHandler *>(this);
      AddRef();
      return S_OK;
   }

   ULONG STDMETHODCALLTYPE AddRef() override
   {
      return ++references_;
   }

   ULONG STDMETHODCALLTYPE Release() override
   {
      const ULONG remaining = --references_;
      if (remaining == 0) delete this;
      return remaining;
   }

   HRESULT STDMETHODCALLTYPE Invoke(abi::IDirect3D11CaptureFramePool *sender, IInspectable *) override
   {
      if (sender) drain_pool(*queue_, *closed_, sender, *seen_);
      if (!closed_->load(std::memory_order_acquire)) SetEvent(event_);
      return S_OK;
   }

private:
   std::atomic<ULONG> references_{1};
   HANDLE event_;
   std::shared_ptr<FrameQueue> queue_;
   std::shared_ptr<std::atomic<bool>> closed_;
   std::shared_ptr<std::atomic<unsigned long long>> seen_;
};

// Marks the session closed when Windows closes the capture item (swapchain
// reset, resolution change, device reset, fullscreen toggle). Without this
// the pool stops delivering frames while active() stays true and the host
// never restarts capture on the new window.
class ItemClosed final : public ItemClosedHandler {
public:
   explicit ItemClosed(std::shared_ptr<std::atomic<bool>> closed) : closed_(std::move(closed)) {}

   HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **object) override
   {
      if (!object) return E_POINTER;
      const bool known = IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, kAgileObjectIid) || IsEqualIID(iid, kItemClosedHandlerIid);
      if (!known) {
         *object = nullptr;
         return E_NOINTERFACE;
      }
      *object = static_cast<ItemClosedHandler *>(this);
      AddRef();
      return S_OK;
   }

   ULONG STDMETHODCALLTYPE AddRef() override
   {
      return ++references_;
   }

   ULONG STDMETHODCALLTYPE Release() override
   {
      const ULONG remaining = --references_;
      if (remaining == 0) delete this;
      return remaining;
   }

   HRESULT STDMETHODCALLTYPE Invoke(abi::IGraphicsCaptureItem *, IInspectable *) override
   {
      closed_->store(true, std::memory_order_release);
      return S_OK;
   }

private:
   std::atomic<ULONG> references_{1};
   std::shared_ptr<std::atomic<bool>> closed_;
};

}

using namespace capture_detail;

struct WindowCapture::State {
   HWND window = nullptr;
   HANDLE frameArrived = nullptr;
   HRESULT lastResult = S_OK;
   bool cursorExcluded = false;
   bool borderRemoved = false;
   bool intervalLowered = false;
   bool frameEventRegistered = false;
   bool closedEventRegistered = false;
   bool borderlessRequired = false;
   EventRegistrationToken frameArrivedToken{};
   EventRegistrationToken closedToken{};
   std::shared_ptr<FrameQueue> queue;
   std::shared_ptr<std::atomic<bool>> closed;
   std::shared_ptr<std::atomic<unsigned long long>> seen;
   SizeInt32 poolSize{};
   Pointer<IDirect3DDevice> device;
   Pointer<abi::IGraphicsCaptureItem> item;
   Pointer<abi::IDirect3D11CaptureFramePool> pool;
   Pointer<abi::IGraphicsCaptureSession> session;
   Pointer<abi::IDirect3D11CaptureFrame> frame;
};

WindowCapture::WindowCapture() : state_(std::make_unique<State>())
{
   state_->frameArrived = CreateEventW(nullptr, FALSE, FALSE, nullptr);
   state_->queue = std::make_shared<FrameQueue>();
   state_->closed = std::make_shared<std::atomic<bool>>(false);
   state_->seen = std::make_shared<std::atomic<unsigned long long>>(0);
}

WindowCapture::~WindowCapture()
{
   stop();
   if (state_->frameArrived) CloseHandle(state_->frameArrived);
}

bool WindowCapture::supported(HRESULT &result)
{
   result = initialize_runtime();
   if (FAILED(result)) return false;
   Pointer<abi::IGraphicsCaptureSessionStatics> statics;
   result = activation_factory(kSessionClass, statics);
   if (FAILED(result)) return false;
   unsigned char value = 0;
   result = statics->IsSupported(&value);
   return SUCCEEDED(result) && value != 0;
}

void WindowCapture::set_borderless_required(bool required)
{
   state_->borderlessRequired = required;
}

bool WindowCapture::start(HWND window, ID3D11Device *device)
{
   stop();
   State &state = *state_;
   // Fresh session state: a late callback from a previous pool holds the old
   // shared state and cannot touch this one.
   state.queue = std::make_shared<FrameQueue>();
   state.closed = std::make_shared<std::atomic<bool>>(false);
   state.window = window;
   auto fail = [this, &state](HRESULT result) {
      stop();
      state.lastResult = result;
      return false;
   };
   if (!window || !device) return fail(E_INVALIDARG);
   const HRESULT initialized = initialize_runtime();
   if (FAILED(initialized)) return fail(initialized);

   Pointer<ItemInterop> interop;
   HRESULT result = activation_factory(kItemClass, interop);
   if (FAILED(result)) return fail(result);
   result = interop->CreateForWindow(window, iid_of<abi::IGraphicsCaptureItem>(), reinterpret_cast<void **>(state.item.GetAddressOf()));
   if (FAILED(result)) return fail(result);
   result = state.item->get_Size(&state.poolSize);
   if (FAILED(result)) return fail(result);
   if (state.poolSize.Width <= 0 || state.poolSize.Height <= 0) return fail(HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE));

   Pointer<IDXGIDevice> dxgiDevice;
   result = device->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()));
   if (FAILED(result)) return fail(result);
   Pointer<IInspectable> inspectableDevice;
   result = runtime().device_from_dxgi(dxgiDevice.Get(), inspectableDevice.GetAddressOf());
   if (FAILED(result)) return fail(result);
   result = inspectableDevice->QueryInterface(iid_of<IDirect3DDevice>(), reinterpret_cast<void **>(state.device.GetAddressOf()));
   if (FAILED(result)) return fail(result);

   Pointer<abi::IDirect3D11CaptureFramePoolStatics2> poolStatics;
   result = activation_factory(kPoolClass, poolStatics);
   if (FAILED(result)) return fail(result);
   result = poolStatics->CreateFreeThreaded(state.device.Get(), DirectXPixelFormat_B8G8R8A8UIntNormalized, kPoolBuffers,
      state.poolSize, state.pool.GetAddressOf());
   if (FAILED(result)) return fail(result);
   result = state.pool->CreateCaptureSession(state.item.Get(), state.session.GetAddressOf());
   if (FAILED(result)) return fail(result);

   // The item reports window recreation and device resets that stop the pool.
   ItemClosed *closedHandler = new (std::nothrow) ItemClosed(state.closed);
   if (closedHandler) {
      state.closedEventRegistered = SUCCEEDED(state.item->add_Closed(closedHandler, &state.closedToken));
      closedHandler->Release();
   }

   // The loop waits on this event rather than polling once per refresh, so a
   // frame is drawn the moment it arrives. Without it the loop still polls
   // on its pacing timer and next_frame reads the pool directly.
   HANDLE handlerEvent = nullptr;
   const bool duplicated = state.frameArrived && DuplicateHandle(GetCurrentProcess(), state.frameArrived, GetCurrentProcess(),
      &handlerEvent, 0, FALSE, DUPLICATE_SAME_ACCESS);
   if (duplicated) {
      FrameArrived *handler = new (std::nothrow) FrameArrived(handlerEvent, state.queue, state.closed, state.seen);
      if (handler) {
         state.frameEventRegistered = SUCCEEDED(state.pool->add_FrameArrived(handler, &state.frameArrivedToken));
         handler->Release();
      } else {
         CloseHandle(handlerEvent);
      }
   }

   // The cursor is drawn by Windows over the overlay already, and the capture
   // border would frame the game; both requests are refused by older Windows
   // and recorded rather than required.
   Pointer<abi::IGraphicsCaptureSession2> session2;
   if (SUCCEEDED(state.session->QueryInterface(iid_of<abi::IGraphicsCaptureSession2>(), reinterpret_cast<void **>(session2.GetAddressOf()))))
      state.cursorExcluded = SUCCEEDED(session2->put_IsCursorCaptureEnabled(0));
   Pointer<abi::IGraphicsCaptureSession3> session3;
   if (SUCCEEDED(state.session->QueryInterface(iid_of<abi::IGraphicsCaptureSession3>(), reinterpret_cast<void **>(session3.GetAddressOf()))))
      state.borderRemoved = SUCCEEDED(session3->put_IsBorderRequired(0));
   // The border is drawn when capture starts, so refusing here, before
   // StartCapture, leaves the game untouched.
   if (state.borderlessRequired && !state.borderRemoved) {
      stop();
      state.lastResult = kCaptureRefused;
      return false;
   }
   Pointer<CaptureSessionUpdateInterval> session5;
   if (SUCCEEDED(state.session->QueryInterface(iid_of<CaptureSessionUpdateInterval>(), reinterpret_cast<void **>(session5.GetAddressOf()))))
      state.intervalLowered = SUCCEEDED(session5->put_MinUpdateInterval(TimeSpanValue{kMinimumUpdateInterval}));

   result = state.session->StartCapture();
   if (FAILED(result)) return fail(result);
   state.lastResult = S_OK;
   return true;
}

void WindowCapture::stop()
{
   State &state = *state_;
   if (state.closed) state.closed->store(true, std::memory_order_release);
   if (state.item && state.closedEventRegistered) state.item->remove_Closed(state.closedToken);
   state.closedEventRegistered = false;
   state.closedToken = {};
   if (state.frame) close(state.frame.Get());
   state.frame.Reset();
   close(state.session.Get());
   state.session.Reset();
   if (state.pool && state.frameEventRegistered) state.pool->remove_FrameArrived(state.frameArrivedToken);
   close(state.pool.Get());
   state.pool.Reset();
   if (state.queue) {
      std::lock_guard<std::mutex> guard(state.queue->lock);
      for (std::size_t index = 0; index < state.queue->count; ++index) {
         close(state.queue->frames[index].Get());
         state.queue->frames[index].Reset();
      }
      state.queue->count = 0;
   }
   state.item.Reset();
   state.device.Reset();
   state.window = nullptr;
   state.poolSize = {};
   state.cursorExcluded = false;
   state.borderRemoved = false;
   state.intervalLowered = false;
   state.frameEventRegistered = false;
   state.frameArrivedToken = {};
}

bool WindowCapture::active() const
{
   return state_->session != nullptr && state_->closed && !state_->closed->load(std::memory_order_acquire);
}

HWND WindowCapture::window() const
{
   return state_->window;
}

bool WindowCapture::next_frame(Pointer<ID3D11Texture2D> &texture, UINT &width, UINT &height)
{
   State &state = *state_;
   if (!state.pool) return false;
   if (state.closed->load(std::memory_order_acquire)) {
      state.lastResult = kCaptureClosed;
      return false;
   }
   // Always close the previously handed-over frame before dropping our
   // reference: releasing the COM pointer alone does not return its buffer
   // to the pool.
   if (state.frame) close(state.frame.Get());
   state.frame.Reset();

   // Hand over queued frames oldest first so every frame the game produces is
   // consumed. The queue is bounded; if the consumer falls behind, the oldest
   // queued frame is dropped rather than the newest. The pool callback fills
   // the queue on arrival; the direct drain covers a failed event registration
   // or a frame that landed before the callback ran.
   Pointer<abi::IDirect3D11CaptureFrame> next;
   bool more = false;
   if (!take_queued(*state.queue, next, more)) {
      drain_pool(*state.queue, *state.closed, state.pool.Get(), *state.seen);
      if (!take_queued(*state.queue, next, more)) {
         if (state.closed->load(std::memory_order_acquire)) state.lastResult = kCaptureClosed;
         return false;
      }
   }
   state.frame = next;
   if (more) SetEvent(state.frameArrived);

   HRESULT result = S_OK;
   SizeInt32 content{};
   result = state.frame->get_ContentSize(&content);
   if (FAILED(result)) { state.lastResult = result; return false; }
   Pointer<IDirect3DSurface> surface;
   result = state.frame->get_Surface(surface.GetAddressOf());
   if (FAILED(result)) { state.lastResult = result; return false; }
   Pointer<IDirect3DDxgiInterfaceAccess> access;
   result = surface->QueryInterface(iid_of<IDirect3DDxgiInterfaceAccess>(), reinterpret_cast<void **>(access.GetAddressOf()));
   if (FAILED(result)) { state.lastResult = result; return false; }
   result = access->GetInterface(IID_PPV_ARGS(texture.ReleaseAndGetAddressOf()));
   if (FAILED(result)) { state.lastResult = result; return false; }

   D3D11_TEXTURE2D_DESC descriptor{};
   texture->GetDesc(&descriptor);
   const bool contentValid = content.Width > 0 && content.Height > 0;
   if (!contentValid) return false;
   width = std::min(static_cast<UINT>(content.Width), descriptor.Width);
   height = std::min(static_cast<UINT>(content.Height), descriptor.Height);

   // The pool is sized to the window; a resized window delivers its new
   // content size in a frame of the old size until the pool follows it.
   // Recreate invalidates every frame of the old pool, so close them and
   // reset the texture before recreating, and skip this transition frame.
   const bool sizeChanged = content.Width != state.poolSize.Width || content.Height != state.poolSize.Height;
   if (sizeChanged) {
      close(state.frame.Get());
      state.frame.Reset();
      texture.Reset();
      std::lock_guard<std::mutex> poolGuard(state.queue->poolLock);
      std::lock_guard<std::mutex> guard(state.queue->lock);
      for (std::size_t index = 0; index < state.queue->count; ++index) {
         close(state.queue->frames[index].Get());
         state.queue->frames[index].Reset();
      }
      state.queue->count = 0;
      result = state.pool->Recreate(state.device.Get(), DirectXPixelFormat_B8G8R8A8UIntNormalized, kPoolBuffers, content);
      if (SUCCEEDED(result)) state.poolSize = content;
      else state.lastResult = result;
      return false;
   }
   return true;
}

bool WindowCapture::frame_is_client_area() const
{
   return false;
}

const char *WindowCapture::name() const
{
   return "window";
}

HRESULT WindowCapture::last_result() const
{
   return state_->lastResult;
}

bool WindowCapture::cursor_excluded() const
{
   return state_->cursorExcluded;
}

bool WindowCapture::border_removed() const
{
   return state_->borderRemoved;
}

bool WindowCapture::interval_lowered() const
{
   return state_->intervalLowered;
}

bool WindowCapture::frame_event_registered() const
{
   return state_->frameEventRegistered;
}

HANDLE WindowCapture::frame_event() const
{
   return state_->frameArrived;
}

unsigned long long WindowCapture::frames() const
{
   return state_->seen->load(std::memory_order_relaxed);
}

}

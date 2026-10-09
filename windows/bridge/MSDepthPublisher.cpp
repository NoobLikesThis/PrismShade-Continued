#include "MSDepthPublisher.h"
#include "../transport/MSWindowsPipe.h"
#include "../platform/MSProcessLog.h"

#include <mutex>
#include <process.h>
#include <exception>

namespace prismshade::windows {

static Handle stop;
static Handle updated;
static Handle worker;
static std::mutex mailbox;
static DepthHeader newest{};
static std::vector<float> newestPixels;
static bool available = false;

static void publish_worker(FILE *log)
{
   std::vector<float> pixels;
   const std::wstring name = depth_pipe(GetCurrentProcessId());
   while (WaitForSingleObject(stop.get(), 0) != WAIT_OBJECT_0) {
      Handle pipe(CreateNamedPipeW(name.c_str(), PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED
         | FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT
         | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 0, 0, nullptr));
      if (!pipe) { if (log) std::fprintf(log, "ERROR depth pipe creation failed Windows error=%lu\n", GetLastError()); return; }
      if (!pipe_connect(pipe.get(), stop.get(), 1000)) continue;
      const HANDLE events[] = {stop.get(), updated.get()};
      while (WaitForMultipleObjects(2, events, FALSE, 1000) != WAIT_OBJECT_0) {
         DepthHeader header{};
         {
            std::lock_guard<std::mutex> guard(mailbox);
            if (!available) continue;
            header = newest;
            pixels.swap(newestPixels);
            available = false;
         }
         DepthPacket packet = encode_depth(header);
         if (!pipe_transfer(pipe.get(), packet.data(), static_cast<DWORD>(packet.size()), true, stop.get(), 1000)) break;
         const DWORD bytes = depth_payload_bytes(header);
         if (bytes != 0 && !pipe_transfer(pipe.get(), pixels.data(), bytes, true, stop.get(), 1000)) break;
      }
      DisconnectNamedPipe(pipe.get());
   }
}

static unsigned int __stdcall worker_entry(void *)
{
   try {
      ProcessLog log(module_directory(reinterpret_cast<LPCWSTR>(&worker_entry)), L"capture-depth");
      if (log.file()) std::fputs("START depth publisher worker\n", log.file());
      try { publish_worker(log.file()); }
      catch (const std::exception &error) { if (log.file()) std::fprintf(log.file(), "ERROR depth publisher exception: %s\n", error.what()); }
      catch (...) { if (log.file()) std::fputs("ERROR depth publisher unknown exception\n", log.file()); }
      if (log.file()) std::fprintf(log.file(), "STOP depth publisher requested=%u\n",
         WaitForSingleObject(stop.get(), 0) == WAIT_OBJECT_0 ? 1U : 0U);
   } catch (...) { OutputDebugStringW(L"PrismShade depth publisher diagnostics failed\n"); }
   return 0;
}

bool publisher_start()
{
   stop.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
   updated.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
   if (!stop || !updated) return false;
   worker.reset(reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, worker_entry, nullptr, 0, nullptr)));
   return static_cast<bool>(worker);
}

void publisher_stop()
{
   if (stop) SetEvent(stop.get());
   if (worker) WaitForSingleObject(worker.get(), INFINITE);
   worker.reset();
   std::lock_guard<std::mutex> guard(mailbox);
   available = false;
   newestPixels.clear();
   stop.reset();
   updated.reset();
}

void publish_depth(const DepthHeader &header, std::vector<float> &pixels)
{
   std::unique_lock<std::mutex> guard(mailbox, std::try_to_lock);
   if (!guard || !updated) return;
   const std::size_t expected = depth_payload_bytes(header) / sizeof(float);
   if (pixels.size() != expected) return;
   if (header.frame < newest.frame) return;
   newest = header;
   if (expected == 0) newestPixels.clear();
   else newestPixels.swap(pixels);
   available = true;
   SetEvent(updated.get());
}

}

#include <cstdio>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>

#include "MSIntegrity.h"
#include "MSSpoof.h"

// The spoofed build's self-check, runnable without the game and without elevation.
//
//     prismshade_spoof_selftest              # expects an intact image
//     prismshade_spoof_selftest --tampered   # expects a patched one to be refused
//
// The build's verification does this: guard the test binary, run it once, patch a
// byte inside .text, run it again and expect the refusal. That is the whole claim
// the integrity guard makes, tested end to end.

// Applies the guard exactly as the shipped images do, then does the first things the
// controller does afterwards: start a thread and unwind an exception.  The header
// wipe removes the PE headers, so an exception directory that went with them shows
// up here as a terminate instead of a catch.  A guard that breaks its own process
// fails here instead of on someone's screen.
__declspec(noinline) static void throw_from_frame()
{
   throw std::runtime_error("selftest");
}

static int guarded_thread()
{
   prismshade::windows::spoof::apply("selftest", true);
   std::printf("guard applied\n");

   try {
      throw_from_frame();
      std::printf("throw: not thrown\n");
      return 1;
   } catch (const std::runtime_error &) {
      std::printf("throw: caught\n");
   } catch (...) {
      std::printf("throw: caught the wrong type\n");
      return 1;
   }

   try {
      std::thread worker([] {});
      worker.join();
      std::printf("thread: ok\n");
      return 0;
   } catch (const std::system_error &error) {
      std::printf("thread: system_error %d %s\n", error.code().value(), error.what());
      return 1;
   } catch (const std::exception &error) {
      std::printf("thread: exception %s\n", error.what());
      return 1;
   }
}

int main(int argc, char **argv)
{
   if (argc > 1 && std::string(argv[1]) == "--guarded-thread") {
      return guarded_thread();
   }

   if (argc > 1 && std::string(argv[1]) == "--checks") {
      const unsigned reasons = prismshade::windows::spoof::diagnose();
      std::printf("reasons=0x%02x debugger=%u patched=%u hooked=%u sandbox=%u\n", reasons,
         reasons & 1u ? 1u : 0u, reasons & 2u ? 1u : 0u, reasons & 4u ? 1u : 0u, reasons & 8u ? 1u : 0u);
      return 0;
   }

   const bool expectTampered = argc > 1 && std::string(argv[1]) == "--tampered";

   const bool armed = prismshade::windows::spoof::integrity::arm();
   const bool intact = prismshade::windows::spoof::integrity::intact();

   std::printf("armed=%s intact=%s crc=%08x\n", armed ? "yes" : "no", intact ? "yes" : "no",
      prismshade::windows::spoof::integrity::expected_checksum());

   if (expectTampered) {
      // A file patched on disk fails arm() before it is ever asked about memory,
      // which is exactly what the overlay does with it.
      if (armed && intact) {
         std::printf("FAIL: the patch was not noticed\n");
         return 1;
      }
      std::printf("ok: the patch was refused\n");
      return 0;
   }

   if (!armed || !intact) {
      std::printf("FAIL: the image does not match its own guard\n");
      return 1;
   }

   std::printf("ok: the image matches its guard\n");
   return 0;
}

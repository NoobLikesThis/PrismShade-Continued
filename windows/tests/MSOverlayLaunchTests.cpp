#include "../overlay/MSOverlayLaunch.h"

#include <cstdlib>
#include <iostream>

using namespace prismshade::windows;

static void require(bool value, const char *message)
{
   if (!value) {
      std::cerr << message << "\n";
      std::exit(1);
   }
}

int main()
{
   const wchar_t *automatic[] = {L"overlay.exe"};
   require(overlay_launch(1, automatic).mode == OverlayMode::Manual,
      "Double-clicking the overlay must select a persistent manual renderer");
   const wchar_t *setup[] = {L"overlay.exe", L"--setup"};
   const wchar_t *manualCheck[] = {L"overlay.exe", L"--manual-check"};
   require(overlay_launch(2, manualCheck).mode == OverlayMode::ManualCheck, "Manual synthetic control unavailable");
   require(overlay_launch(2, setup).mode == OverlayMode::Setup, "Explicit PrismShade setup unavailable");
   const wchar_t *captureCheck[] = {L"overlay.exe", L"--capture-check"};
   require(overlay_launch(2, captureCheck).mode == OverlayMode::CaptureCheck, "Window capture control unavailable");
   const wchar_t *game[] = {L"overlay.exe", L"--pid", L"1234"};
   const auto attached = overlay_launch(3, game);
   require(attached.mode == OverlayMode::Attach && attached.pid == 1234, "Game attachment identity changed");
   const wchar_t *check[] = {L"overlay.exe", L"--check", L"4294967295"};
   require(overlay_launch(3, check).mode == OverlayMode::Check, "Synthetic control unavailable");
   for (const auto number : {L"", L"0", L"-1", L"+1", L"1234x", L"4294967296"}) {
      const wchar_t *invalid[] = {L"overlay.exe", L"--pid", number};
      require(overlay_launch(3, invalid).mode == OverlayMode::Invalid, "Invalid process identity accepted");
   }
   const wchar_t *unknown[] = {L"overlay.exe", L"--unknown"};
   require(overlay_launch(2, unknown).mode == OverlayMode::Invalid, "Unknown mode accepted");
   std::cout << "Manual overlay launch and explicit setup controls passed\n";
}

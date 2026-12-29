#include "../overlay/MSCapturePolicy.h"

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

static void check_modes()
{
   require(capture_mode(L"") == CaptureMode::Automatic, "An empty value must leave the choice to the overlay");
   require(capture_mode(L"window") == CaptureMode::Window, "The window mode is not recognized");
   require(capture_mode(L"desktop") == CaptureMode::Desktop, "The desktop mode is not recognized");
   require(capture_mode(L"Desktop") == CaptureMode::Automatic, "Mode names are lowercase");
   require(capture_mode(L"both") == CaptureMode::Automatic, "An unknown mode must not select a backend");
}

static void check_attempts()
{
   CaptureAttempt attempts[kMaximumCaptureAttempts]{};

   require(capture_attempts(CaptureMode::Window, false, attempts) == 1 && attempts[0].backend == CaptureBackend::Window
         && !attempts[0].borderlessRequired,
      "Forced window capture must try only window capture and accept its border");
   require(capture_attempts(CaptureMode::Desktop, false, attempts) == 1 && attempts[0].backend == CaptureBackend::Desktop,
      "Forced desktop capture must try only the desktop");

   const std::size_t automatic = capture_attempts(CaptureMode::Automatic, false, attempts);
   require(automatic == 3, "Automatic mode must have three attempts");
   require(attempts[0].backend == CaptureBackend::Window && attempts[0].borderlessRequired,
      "Automatic mode must first ask for window capture without a border");
   require(attempts[1].backend == CaptureBackend::Desktop, "Automatic mode must take the desktop when the border stays");
   require(attempts[2].backend == CaptureBackend::Window && !attempts[2].borderlessRequired,
      "Automatic mode must end with window capture and its border so the overlay still runs");

   const std::size_t afterRefusal = capture_attempts(CaptureMode::Automatic, true, attempts);
   require(afterRefusal == 2, "A refused border must not be asked for again");
   require(attempts[0].backend == CaptureBackend::Desktop, "After a refusal the desktop comes first");
   require(attempts[1].backend == CaptureBackend::Window && !attempts[1].borderlessRequired,
      "After a refusal window capture with its border is the last resort");
}

static void check_desktop_build()
{
   require(!desktop_capture_available(18363), "Windows 10 version 1909 cannot exclude a window from capture");
   require(!desktop_capture_available(19040), "A build before version 2004 must not take the desktop path");
   require(desktop_capture_available(19041), "Windows 10 version 2004 takes the desktop path");
   require(desktop_capture_available(19045), "Windows 10 version 22H2 takes the desktop path");
   require(desktop_capture_available(26100), "Windows 11 takes the desktop path");
}

static void check_client_region()
{
   const ScreenRect primary{0, 0, 1920, 1080};
   CaptureCrop crop{};

   require(client_inside_monitor({0, 23, 1920, 1080}, primary, crop) && crop.left == 0 && crop.top == 23 && crop.width == 1920
         && crop.height == 1057,
      "A maximized client area below its title bar must crop to the monitor");
   require(client_inside_monitor({300, 200, 1100, 800}, primary, crop) && crop.left == 300 && crop.top == 200
         && crop.width == 800 && crop.height == 600,
      "A windowed client area must crop at its offset");

   const ScreenRect left{-1920, 0, 0, 1080};
   require(client_inside_monitor({-1900, 40, -100, 1000}, left, crop) && crop.left == 20 && crop.top == 40 && crop.width == 1800
         && crop.height == 960,
      "A monitor left of the primary has a negative origin");
   require(client_inside_monitor({0, 0, 1920, 1080}, left, crop) == false, "A client area on another monitor must be refused");
   require(client_inside_monitor({-100, 0, 500, 500}, primary, crop) == false, "A client area spanning two monitors must be refused, not clipped");
   require(client_inside_monitor({100, 100, 100, 500}, primary, crop) == false, "An empty client area must be refused");
   require(client_inside_monitor({100, 500, 400, 100}, primary, crop) == false, "An inverted client area must be refused");
}

int main()
{
   check_modes();
   check_attempts();
   check_desktop_build();
   check_client_region();
   std::cout << "Capture mode, attempt order and desktop crop controls passed\n";
}

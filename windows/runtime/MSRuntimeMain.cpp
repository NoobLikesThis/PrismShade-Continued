#include "MSRuntimeModes.h"

#include <shellapi.h>
#include <string>

// The role is the first argument, and only the roles below are recognised. An
// unknown switch falls through to the controller, which is what a plain launch is.
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, wchar_t *, int)
{
   int count = 0;
   wchar_t **arguments = CommandLineToArgvW(GetCommandLineW(), &count);

   const auto mode = [&]() -> std::wstring {
      if (arguments == nullptr || count < 2) return L"";
      return arguments[1];
   }();

   int result = 0;
   if (mode == L"--overlay") {
      result = prismshade_overlay_main(instance);
   } else if (mode == L"--host") {
      result = prismshade_host_main(count - 1, arguments + 1);
   } else if (mode == L"--inject") {
      result = prismshade_inject_main(count - 1, arguments + 1);
   } else if (mode == L"--view") {
      result = prismshade_depthview_main(count - 1, arguments + 1);
   } else {
      result = prismshade_controller_main(instance);
   }

   if (arguments != nullptr) LocalFree(arguments);
   return result;
}

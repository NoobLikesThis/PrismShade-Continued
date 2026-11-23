// The legacy single-role targets still need their own entry point now that the
// role functions have names. Compile this file into a target with exactly one of
// these definitions; the merged runtime does not use it.
#include "MSRuntimeModes.h"

#if defined(PS_ROLE_OVERLAY)
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, wchar_t *, int)
{
   return prismshade_overlay_main(instance);
}
#elif defined(PS_ROLE_CONTROLLER)
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, wchar_t *, int)
{
   return prismshade_controller_main(instance);
}
#elif defined(PS_ROLE_HOST)
int wmain(int count, wchar_t **arguments)
{
   return prismshade_host_main(count, arguments);
}
#elif defined(PS_ROLE_INJECT)
int wmain(int count, wchar_t **arguments)
{
   return prismshade_inject_main(count, arguments);
}
#elif defined(PS_ROLE_VIEW)
int wmain(int count, wchar_t **arguments)
{
   return prismshade_depthview_main(count, arguments);
}
#endif

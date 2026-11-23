#pragma once

#include <windows.h>

// One image, several roles.
//
// The product is shipped as a single executable: started with no arguments it is
// the controller; with --overlay it is the overlay ReShade lives in; with --host it
// is the depth supervisor; and the two diagnostic roles follow the same pattern.
// That is what MV does and it is the only way to keep our own code out of a folder.
//
// The stub DLL is the exception: it is mapped into the client from a file, so it
// stays a file. ReShade, its effects and the add-on remain files because ReShade
// loads them by name.
int prismshade_controller_main(HINSTANCE instance);
int prismshade_overlay_main(HINSTANCE instance);
int prismshade_host_main(int count, wchar_t **arguments);
int prismshade_inject_main(int count, wchar_t **arguments);
int prismshade_depthview_main(int count, wchar_t **arguments);

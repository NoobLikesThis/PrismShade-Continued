#pragma once

// The one place the add-on includes ImGui and the host compatibility API:
// ImTextureID sized to the engine's resource views, the pinned imgui.h, then
// the local compatibility layer that binds every call to the engine, the ImGui
// host or the configuration file. Windows.h's min and max macros would break
// the standard algorithms the menu uses, so they are kept out here.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef ImTextureID
#define ImTextureID ImU64
#endif

#ifdef __MINGW32__
// The compatibility API uses __uuidof in a template body. MSVC resolves it as
// an intrinsic; MinGW emulates it with a template that guiddef.h declares and
// that the lean windows.h leaves out.
#include <guiddef.h>
#endif

#include "MSImGui.h"

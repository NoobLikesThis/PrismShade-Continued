#pragma once

// The one place the add-on includes ImGui and the ReShade API, in the order
// ReShade requires: ImTextureID sized to ReShade's resource views, the pinned
// imgui.h, then reshade.hpp, which redirects every ImGui call to the function
// table of the ReShade instance that loaded the add-on. reshade.hpp includes
// Windows.h, whose min and max macros would break the standard algorithms the
// menu uses, so they are kept out here.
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
// reshade.hpp uses __uuidof in a template body. MSVC resolves it as an
// intrinsic; MinGW emulates it with a template that guiddef.h declares and
// that the lean windows.h leaves out.
#include <guiddef.h>
#endif

#include <imgui.h>
#include <reshade.hpp>

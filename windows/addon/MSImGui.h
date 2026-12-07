#pragma once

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
#include <guiddef.h>
#endif
#include <imgui.h>
#ifdef _WIN32
#include "MSReShadeCompat.h"
#endif

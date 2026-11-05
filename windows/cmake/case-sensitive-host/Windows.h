// reshade.hpp, vendored byte-identical, includes <Windows.h>; MinGW ships the
// header as windows.h, which a case-sensitive cross host does not match.
#pragma once

// Skip this shim on case-insensitive hosts, where windows.h also finds it.
#include_next <windows.h>

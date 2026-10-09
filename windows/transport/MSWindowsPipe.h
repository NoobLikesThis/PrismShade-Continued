#pragma once

#include "../platform/MSWin32.h"

namespace prismshade::windows {

bool pipe_connect(HANDLE pipe, HANDLE stop, DWORD timeoutMilliseconds);
bool pipe_transfer(HANDLE pipe, void *bytes, DWORD size, bool write, HANDLE stop, DWORD timeoutMilliseconds);

}

#pragma once

#include <cstdint>

namespace prismshade::windows {

int runtime_command(int count, wchar_t **arguments, std::uint64_t expectedCreation = 0);
int manual_command(int count, wchar_t **arguments);
// Loads the runtime as an ordinary, loader-registered module (MSLoaderInject.h)
// instead of mapping it privately.
int loader_command(int count, wchar_t **arguments);
// External (out-of-process) read probe; see windows/external/MSExternalReader.h.
int probe_command(int count, wchar_t **arguments);

}

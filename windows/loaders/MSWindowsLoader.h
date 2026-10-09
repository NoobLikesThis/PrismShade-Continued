#pragma once

#include <cstdint>

namespace prismshade::windows {

int runtime_command(int count, wchar_t **arguments, std::uint64_t expectedCreation = 0);

}

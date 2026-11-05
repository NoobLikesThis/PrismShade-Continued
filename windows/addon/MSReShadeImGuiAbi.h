#pragma once

namespace prismshade::menu {

// Called after register_addon, before the first ImGui call. MSVC builds already
// use ReShade's ABI; MinGW builds adapt the small vector-return functions.
bool bind_reshade_imgui_abi();

}

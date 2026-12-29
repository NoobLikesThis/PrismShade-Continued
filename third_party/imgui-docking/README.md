# Dear ImGui header, docking branch

Source: https://github.com/ocornut/imgui

Version: 1.92.5 docking (`IMGUI_VERSION_NUM` 19250)

Revision: 3912b3d9a9c1b3f17431aebafd86d2f40ee6e59c (the `deps/imgui` submodule of ReShade
revision 7bf9de8b33bc)

License: MIT; see [LICENSE.txt](LICENSE.txt).

Only `imgui.h` and `imconfig.h` are vendored, unchanged. ReShade's `reshade_overlay.hpp`
refuses any other `IMGUI_VERSION_NUM`, and it supplies every function body through its
function table, so no ImGui source is compiled into the add-on. `ImTextureID` must be
defined as `ImU64` before the header is included; the add-on's CMake target does that.

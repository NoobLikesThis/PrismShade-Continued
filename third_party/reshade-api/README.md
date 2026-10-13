# ReShade add-on API

Source: https://github.com/crosire/reshade

Revision: 7bf9de8b33bc (`include/` at that commit, the revision the macOS runtime follows)

API version: 20 (`RESHADE_API_VERSION` in `reshade.hpp`)

License: BSD-3-Clause OR MIT per the headers' SPDX lines; see [LICENSE.md](LICENSE.md).

The eight headers are unchanged upstream source. The PrismShade add-on includes them to
register with the ReShade that the tester installs into the overlay process, to draw its
window through that ReShade's ImGui instance (`reshade_overlay.hpp` forwards every ImGui
call to a function table the add-on fetches at registration) and to read and write
techniques, uniforms and presets through `reshade::api::effect_runtime`. No ReShade source
is compiled here; the installed ReShade DLL provides every implementation at run time.

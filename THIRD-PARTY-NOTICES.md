# Third-party notices

PrismShade carries code from the libraries below and downloads ReShade effects from their
authors. Full license texts sit beside this file under `third_party/` in the repository and
in `licenses/` inside a built kit.

## Code inside PrismShade

| Component | License | Copyright | Text |
| --- | --- | --- | --- |
| Dear ImGui (docking) | MIT | Omar Cornut | `third_party/imgui-docking/LICENSE.txt` |
| reshadefx | BSD 3-clause | Patrick Mours | `third_party/reshadefx/LICENSE.md` |
| MinHook | BSD 2-clause | Tsuda Kageyu | `third_party/minhook/LICENSE.txt` |
| stb single-file libraries | MIT or public domain | Sean Barrett | `third_party/stb/LICENSE` |
| NVIDIA Streamline headers | MIT (NSight Perf SDK license for `sl_nvperf`) | NVIDIA Corporation | `third_party/streamline/LICENSE.txt` |
| AMD FidelityFX SDK headers | MIT | Advanced Micro Devices, Inc. | `third_party/fidelityfx/` headers |
| Roboto (launcher/overlay text) | Apache-2.0 | The Roboto Project Authors | `windows/assets/licenses/Roboto-LICENSE.txt` |
| Jua (overlay typeface) | SIL OFL 1.1 | The Jua Project Authors | `windows/assets/licenses/Jua-OFL.txt` |
| Font Awesome | SIL OFL 1.1 / MIT | Dave Gandy | `windows/assets/fonts/fontawesome-webfont.ttf` |

The reshadefx copy carries edits marked `PrismShade:` in the source.

The optional NVIDIA Streamline/DLSS and AMD FidelityFX runtime DLLs are not bundled. They
are placed by the user and remain under their vendors' licenses.

## ReShade effects

No community effect file ships in this repository. The launcher downloads each selected
collection to the user's own machine from its author's repository. Each file keeps its
author's license in its header. PrismShade patches a few effects in memory as it compiles
them; no modified effect is written to disk or redistributed.

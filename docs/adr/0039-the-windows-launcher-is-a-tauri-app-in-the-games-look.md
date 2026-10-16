# ADR 0039: The Windows launcher is a Tauri app in the Games look

Status: accepted, built and checked in a browser preview with mocked commands on 2026-10-15

Date: 2026-10-15

## Context

The Windows kit is a folder of programs: `injector.exe` (the watcher, with its live console),
the overlay, ReShade and `PrismShade.addon`. A tester starts them by double-clicking in the right
order and reads a console to know what is happening. The devs asked for a launcher that does this
for them and looks as good as the macOS PrismShade Games app: grain, shaders, interactive controls
and animation.

## Decision

- The launcher is a Tauri 2 shell in Rust (`launcher/src-tauri/`) around a React and TypeScript
  interface (`launcher/src/`), with its own identifier (`io.github.prism-shader.prismshade-windows`)
  and an NSIS bundle. Its build products stay under `out/launcher`.
- It drives the kit and does not replace any part of it. Start runs `injector.exe` from the chosen
  kit folder in its own console, as a double-click does. Open overlay runs the overlay executable.
  Stop posts `WM_CLOSE` to the kit's own controller and overlay windows, as the kit's fixtures do,
  and kills nothing. Nothing is loaded into Roblox ([ADR 0038](0038-windows-color-comes-from-window-capture.md)).
- What the launcher shows comes from files and processes it can read: the kit's folder (the
  injector, the overlay, `dxgi.dll` or `d3d11.dll` as the controller checks), `ReShade.log` for
  whether the add-on loaded, the newest `injector-*.log` for the controller's last `STATUS` line, and
  the process list for the watcher, the overlay and Roblox. A log from a watcher that is no longer
  running is ignored. Roblox is found as `RobloxPlayerBeta.exe`, or `eurotrucks2.exe` with
  `RobloxPlayerBeta.dll` beside it. Bloxstrap, Fishstrap, Froststrap and Voidstrap are listed only
  by whether their folders exist.
- The window has no native frame. Its drag strip and minimize, maximize and close buttons are drawn
  by the interface and stay above the welcome tour.
- The look follows the Games app (the macOS repository's ADR 0039, not vendored): glass squares
  on a blue ink background, Geist and Geist Mono, a tilted rounded square as every marker,
  `@paper-design/shaders-react` for the mesh backdrop and the tour panel, Motion for springs and
  shared highlights, Radix for switches, tabs and tooltips. Icons are Remix Icon only, chosen over
  Phosphor at the devs' request on 2026-10-15: line icons, with the filled variant on the active page.
  Nothing glows.
- The one new visual is a hand-written GLSL fragment shader, `PrismField`: a beam meets a tilted
  glass square and leaves as a spectrum, with film grain. It is the Home card's art and fades into
  the tour. The pointer tilts the glass and bends the beam, on touch too. Its energy follows the
  kit's state: dim while idle, brighter while connecting, full while rendering.
- Quality is a setting: High, Balanced (smaller and slower shaders, for a GPU that also runs the
  game) and Low (no shaders, plain gradients). Reduced animations hold every shader on one still
  frame. Shaders stop while the window is hidden, and a machine without WebGL gets plain gradients.
  The page holds at most three WebGL contexts.
- Home states plainly that depth effects cannot work on window capture.

## Consequences

- The launcher adds nothing to the capture path, so it cannot change whether Roblox accepts the kit.
- The Rust modules for the kit, logs, processes, Roblox install and settings have unit tests that run
  on macOS (21 tests). The Windows-only code, which closes the kit's windows, and the process
  listing were type-checked for `x86_64-pc-windows-msvc`. The whole Tauri crate was not built for
  Windows: the cross-build needs a resource compiler that was not installed.
- The interface was checked in a browser preview with mocked commands at 1280 by 800, in the ready,
  rendering, no-kit, failed and onboarding scenes and on Settings. It has not been run inside the
  Tauri window on Windows, so WebView2's shader behaviour, the window buttons, starting the watcher
  and finding Roblox are unverified.
- The launcher looks for the kit beside itself, then in its parent, and otherwise asks for a folder.
  It does not download or update the kit, and does not install ReShade, which stays the tester's
  step from the official download.

#pragma once

#include <cstdint>

namespace prismshade::windows {

inline constexpr wchar_t OverlayExecutable[] = L"overlay.exe";
inline constexpr bool NvidiaFilenameExperiment = false;
inline constexpr wchar_t ControllerWindowClass[] = L"PrismShadeController";
inline constexpr wchar_t RendererWindowClass[] = L"PrismShadeShaderOverlay";
// The overlay window's input switch. The overlay registers its chord as this
// hotkey id, only while it is shown, so the key reaches other programs while
// the game is not in front.
inline constexpr int OverlayInputHotkey = 1;

// The registered message the PrismShade add-on sends the overlay window; its
// WPARAM is one of the requests below.
//   OverlayInputChord   LPARAM: the switch's chord, the virtual key in the
//                       low 16 bits and MOD_ flags in the next 16; zero for
//                       none.
//   OverlayInputOn/Off  switch input as the hotkey does.
//   OverlayFramePacing  LPARAM: an OverlayPacing mode in the low 8 bits and,
//                       for OverlayPacingLimited, frames per second above.
//   OverlayCounters     returns the address of the overlay's OverlayCounters,
//                       which the add-on reads on the overlay's own thread.
inline constexpr wchar_t OverlayMessage[] = L"PrismShade.Overlay";
inline constexpr unsigned OverlayInputChord = 0;
inline constexpr unsigned OverlayInputOn = 1;
inline constexpr unsigned OverlayInputOff = 2;
inline constexpr unsigned OverlayFramePacing = 3;
inline constexpr unsigned OverlayCounters = 4;
// Returns an OverlayDepthStatus value; no texture or pointer crosses this query.
inline constexpr unsigned OverlayDepth = 5;
// The add-on posts this every frame its menu is on screen. The overlay treats a
// recent one as "the person is in the menu" and makes its window take clicks,
// instead of waiting for a chord nobody was told about.
inline constexpr unsigned OverlayMenu = 6;
// LPARAM 1: the overlay keeps its depth attachment so the driver's
// post-processing can sample scene depth. Withheld while PrismShade's own
// effects are on so the driver chain and the engine chain do not double-run.
// 8, not 6: 6 is OverlayMenu, and the overlay checks this one first, so a menu
// frame was read as "withhold depth" - opening the menu broke Ansel every time.
inline constexpr unsigned OverlayDriverDepth = 8;
// LPARAM 1 starts a recording into the folder this build uses for captures,
// LPARAM 0 stops it.
inline constexpr unsigned OverlayRecord = 7;
// LPARAM bit-packed: bit 0 = live FG enabled, bit 1 = allow during Under-UI,
// bit 2 = upscale/AA enabled (legacy), bit 3 = live Hardware DXR Ray Tracing
// enabled from the Performance tab, bit 4 = World-Space off-screen RT cache
// enabled, bit 5 = RT config bits present (backward-compat sentinel),
// bits 8..15 = numFramesToGenerate (1 = 2x .. 5 = 6x),
// bits 16..19 = UpscaleMode (0=Off, 1=NativeAA/DLAA, 2=Quality, 3=Balanced, 4=Performance,
// 5=UltraPerformance, 6=Supersampling 1.5x).
inline constexpr unsigned OverlayFrameGenConfig = 9;
// LPARAM: pointer to an OverlayWeatherSettings struct in the same process.
// Sent synchronously via SendMessageW whenever the Weather tab changes.
inline constexpr unsigned OverlayWeatherConfig = 10;
// LPARAM: pointer to an OverlayNeuralSettings struct in the same process.
// Sent synchronously via SendMessageW whenever the Neural / DLSS 5 tab changes.
inline constexpr unsigned OverlayNeuralConfig = 11;

// Built-in native Weather presets (runs under-UI before & after user .fx).
enum class OverlayWeatherPreset : std::uint32_t {
   Off = 0,
   Sunny = 1,
   Overcast = 2,
   Snow = 3,
   Blizzard = 4,
   Rain = 5,
   Thunderstorm = 6,
   Fog = 7,
   Sakura = 8,
};

// Built-in procedural skies plus user-supplied equirectangular images.
enum class OverlaySkyboxMode : std::uint32_t {
   GameDefault = 0,
   ClearDay = 1,
   GoldenSunset = 2,
   OvercastWinter = 3,
   StormClouds = 4,
   StarryNight = 5,
   AuroraNight = 6,
   CustomImage = 7,
};

struct OverlayWeatherSettings {
   std::uint32_t size = sizeof(OverlayWeatherSettings);
   std::uint32_t enabled = 0;
   std::uint32_t weather_preset = 0; // OverlayWeatherPreset
   std::uint32_t skybox_mode = 0;    // OverlaySkyboxMode
   float intensity = 0.70f;
   float wind = 0.35f;
   float particle_size = 0.55f;
   float surface_effect = 0.65f;
   float fog_density = 0.40f;
   float sun_bloom = 0.55f;
   float sun_elevation = 0.42f;
   float sun_azimuth = 0.35f;
   float sky_exposure = 1.00f;
   float weather_distance = 450.0f;  // 75..2000 studs map reach
   std::uint32_t use_raytracing = 1;
   char custom_skybox_path[260]{};
};

// Live native D3D12 Neural Rendering (Turbo DLSS 5 NGX Feature 18 + Built-in
// AAA PrismNeural PBR) configuration shared between add-on UI and overlay.
struct OverlayNeuralSettings {
   std::uint32_t size = sizeof(OverlayNeuralSettings);
   std::uint32_t enabled = 0;           // 0 = Off, 1 = On
   // 0 = Auto (Signed Native DLSS 5 NGX if active, else PrismNeural PBR)
   // 1 = Force Native DLSS 5 (NGX Feature 18)
   // 2 = PrismNeural PBR (Built-in AAA Relighting, SSGI, Soft Shadows, GGX, Volumetric Bloom)
   std::uint32_t backend_mode = 0;
   // 0 = Turbo (0.50 + Foveated), 1 = Balanced (0.65), 2 = Quality (0.80),
   // 3 = Ultra (1.00), 4 = Custom, 5 = Extreme (Full-Cinema Reference Overhaul)
   std::uint32_t quality_preset = 1;
   std::uint32_t model_preset = 0;      // 0..3 (DLSSNR.Hint.Render.Preset)
   std::uint32_t style = 2;             // 0 = Standard, 1 = Natural, 2 = Cinematic, 3 = Kai's Recommendation
   std::uint32_t passes = 1;            // 1..10 sequential neural passes
   // 0 = Depth-Bilateral Lighting + Colour, 1 = Matched Residual, 2 = Direct Bilateral
   std::uint32_t transfer_mode = 0;
   // 0 = After FX, 1 = Before FX (default — relights raw 3D scene before SSR/grading)
   std::uint32_t stage = 1;
   std::uint32_t auto_mask = 1;
   std::uint32_t foveated = 0;
   std::uint32_t pre_enhance = 1;

   float working_scale = 0.65f;
   float intensity = 1.05f;
   float local_structure = 0.85f;
   float local_tone = 1.00f;
   float skin_structure = -1.0f;
   float transfer_strength = 1.00f;
   float colour_strength = 1.00f;
   float hdr_expansion = 1.28f;
   float max_ratio = 2.50f;
   float sharpness = 0.08f;
};

inline void resolve_neural_profile(const OverlayNeuralSettings &s, float &scaleOut, bool &foveatedOut)
{
   switch (s.quality_preset) {
      case 0: scaleOut = 0.50f; foveatedOut = true;  break;
      case 1: scaleOut = 0.65f; foveatedOut = false; break;
      case 2: scaleOut = 0.80f; foveatedOut = false; break;
      case 3: scaleOut = 1.00f; foveatedOut = false; break;
      default:
         scaleOut = s.working_scale < 0.35f ? 0.35f : (s.working_scale > 1.00f ? 1.00f : s.working_scale);
         foveatedOut = s.foveated != 0u;
         break;
   }
}

// When the overlay draws: once per display refresh, only when the game shows
// a new frame, or at most a set number of times a second.
inline constexpr unsigned OverlayPacingDisplay = 0;
inline constexpr unsigned OverlayPacingMatchGame = 1;
inline constexpr unsigned OverlayPacingLimited = 2;

// What the overlay counts for the add-on's Performance page. `size` grows
// with the struct, so a reader checks it before using a later field.
struct OverlayFrameCounters {
   std::uint32_t size = sizeof(OverlayFrameCounters);
   std::uint32_t target_process = 0;
   std::uint64_t captured_frames = 0;
   // Frames actually presented, which is what the display sees: with frame
   // generation on, that is twice the captured count.
   std::uint64_t presented_frames = 0;
   // Live Frame Generation state reported back to the add-on's Performance page.
   // backend: 0 = off/passthrough, 1 = DLSS-G, 2 = FSR 3.1.
   std::uint32_t framegen_backend = 0;
   std::uint32_t framegen_max_gen = 0;
   std::uint32_t framegen_multiplier = 1;
   std::uint32_t framegen_generating = 0;
   std::uint32_t framegen_dlaa_supported = 0;
   std::uint32_t framegen_dlaa_active = 0;
   // 1 when the launcher/session asked for Frame Generation even if the
   // requested backend failed to start and the bridge fell back to passthrough.
   std::uint32_t framegen_requested = 0;
   // Live Hardware DXR World-Space Ray Tracing state reported to Performance.
   std::uint32_t raytracing_supported = 0;
   std::uint32_t raytracing_active = 0;
   std::uint32_t raytracing_keyframes = 0;
   // Live Native Neural Rendering (DLSS 5 NGX + PrismNeural PBR) telemetry.
   std::uint32_t neural_available = 0;
   std::uint32_t neural_active = 0;
   std::uint32_t neural_dlss5_available = 0;
   std::uint32_t neural_dlss5_active = 0;
   std::uint32_t neural_work_width = 0;
   std::uint32_t neural_work_height = 0;
   char neural_status[96]{};
};

}

#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include "MSMenuModel.h"

// The interface preferences of the PrismShade menu, kept in PrismShade.ini
// beside the add-on. They key on stable names, never positions, so a file
// written by one build reads in the next.
namespace prismshade::menu {

// Persisted tone values: retain the three legacy dark values and append light.
enum class Tone {
   charcoal = 0,
   midnight = 1,
   black = 2,
   light = 3,
};

constexpr int kToneCount = 4;

// How the overlay opens over the game: the overlay key, or a PrismShade
// button drawn over the game.
enum class OpenMode {
   keybind = 0,
   button = 1,
};

constexpr int kOpenModeCount = 2;

// How often the overlay draws over the game: once per display refresh, only
// when the game shows a new frame, or at most a chosen rate.
enum class FrameLimit {
   display = 0,
   match_game = 1,
   custom = 2,
};

constexpr int kFrameLimitCount = 3;

struct Prefs {
   // Unified PrismShade Coral seed (#E86878); accent_enabled defaults false so
   // fresh overlays follow the launcher's Session.ini accent seamlessly.
   float accent[3] = {232.0f / 255.0f, 104.0f / 255.0f, 120.0f / 255.0f};
   bool accent_enabled = false;
   Tone tone = Tone::charcoal;
   float window_opacity = 1.0f;
   float scale = 1.0f;
   bool drag_as_slider = true;
   // Rows and spacing a step tighter, for a window that holds more without
   // scrolling.
   bool compact_rows = false;
   float grain_strength = 0.15f;
   bool animations_enabled = true;
   // The simple view is the floating window; false opens PrismShade's own window
   // on the overlay key instead.
   bool simple_view = true;
   // The simple window's width in pixels; zero takes the default for the
   // screen.
   float width = 0.0f;
   float height = 0.0f;
   float window_x = 24.0f;
   float window_y = 24.0f;
   // Scales the rounded window, card, and control corners (0.5 = subtle, 2.0 = plush).
   float rounding = 1.0f;
   // Shortcuts chosen in the Keybinds card, by KeyAction. A shortcut whose
   // `key_chosen` is false is left as PrismShade sets it.
   KeyChord keys[kKeyActionCount] = {};
   bool key_chosen[kKeyActionCount] = {};
   OpenMode open_mode = OpenMode::keybind;
   // The on-screen button's place as shares of the free space across and
   // down the game's window; negative is the bottom-right corner.
   float launcher_x = -1.0f;
   float launcher_y = -1.0f;
   // The average frame rates over the game, and the corner they sit in.
   bool fps_counter = false;
   ScreenCorner fps_corner = ScreenCorner::bottom_left;
   // Records the client's render-target bind order for one session, so the
   // scene/UI boundary can be found from the client itself. Off by default: it
   // writes a file per session and is only ever on while someone is looking.
   bool pass_order_log = false;
   // Grades the finished image over Roblox's own UI instead of the base
   // under-UI scene path. Off by default; the menu's Over UI switch turns it on.
   bool over_ui = false;
   // Smooths noisy depth-reading effects without changing the preset.
   bool steady_effects = false;
   // Feeds depth-reading effects linear distances instead of raw depth.
   bool real_depth = false;
   // Matches the effects' field of view to the game's measured camera.
   bool follow_game_camera = true;
   FrameLimit frame_limit = FrameLimit::display;
   int frame_rate_limit = 60;
   // Live D3D12 bridge Frame Generation & Upscaling controls (DLSS / FSR 3.1).
   bool framegen_enabled = true;
   int framegen_multiplier = 2;
   bool framegen_under_ui = true;
   bool framegen_auto_bypass = true;
   // 0=Off, 1=DLAA/NativeAA, 2=Quality, 3=Balanced, 4=Performance, 5=UltraPerf, 6=Supersampling 1.5x
   int upscale_mode = 0;
   // Live Hardware DXR World-Space Ray Tracing controls in the Performance tab.
   bool raytracing_enabled = false;
   bool raytracing_world_cache = true;
   // Native Weather & Custom Skybox controls in the Weather tab.
   bool weather_enabled = false;
   int weather_preset = 3;            // 0=Off,1=Sunny,2=Overcast,3=Snow,4=Blizzard,5=Rain,6=Thunderstorm,7=Fog,8=Sakura
   int skybox_mode = 3;               // 0=Game,1=ClearDay,2=GoldenSunset,3=OvercastWinter,4=Storm,5=Night,6=Aurora,7=Custom
   float weather_intensity = 0.72f;
   float weather_wind = 0.35f;
   float weather_particle_size = 0.58f;
   float weather_surface_effect = 0.65f;
   float weather_fog_density = 0.40f;
   float weather_sun_bloom = 0.55f;
   float weather_sun_elevation = 0.42f;
   float weather_sun_azimuth = 0.35f;
   float weather_sky_exposure = 1.00f;
   float weather_distance = 450.0f;
   bool weather_use_raytracing = true;
   std::string weather_custom_skybox;
   // Live Native D3D12 Neural Rendering (PrismNeural PBR + Native DLSS 5 NGX).
   bool neural_enabled = false;
   int neural_backend = 0;            // 0=Auto, 1=Native DLSS 5 (NGX), 2=PrismNeural PBR
   int neural_quality = 1;            // 0=Turbo, 1=Balanced, 2=Quality, 3=Ultra/Native, 4=Custom
   int neural_style = 2;              // 0=Standard, 1=Natural, 2=Cinematic
   int neural_stage = 1;              // 0=After FX, 1=Before FX (default)
   int neural_transfer_mode = 0;      // 0=Lighting+Colour, 1=Matched Residual, 2=Direct Bilateral
   int neural_model_preset = 0;       // 0..3 (DLSS 5 NGX Hint.Render.Preset)
   int neural_passes = 1;             // 1..2 sequential DLSS 5 passes
   bool neural_auto_mask = true;
   bool neural_foveated = false;
   bool neural_pre_enhance = true;
   float neural_working_scale = 0.65f;
   float neural_intensity = 1.05f;
   float neural_local_structure = 0.85f;
   float neural_local_tone = 1.00f;
   float neural_skin_structure = -1.0f;
   float neural_transfer_strength = 1.00f;
   float neural_colour_strength = 1.00f;
   float neural_hdr_expansion = 1.28f;
   float neural_max_ratio = 2.50f;
   float neural_sharpness = 0.08f;
};

// The three effect toggles a recording pauses so the take stays raw. They
// live apart from Prefs so the user's saved choices are never overwritten by
// the temporary off state.
struct EffectPrefs {
   bool steady_effects = false;
   bool real_depth = false;
   bool follow_game_camera = false;
};

EffectPrefs effect_prefs(const Prefs &prefs);
void set_effect_prefs(Prefs &prefs, const EffectPrefs &values);
// All off while a recording runs; the saved values otherwise.
EffectPrefs effective_effect_prefs(const Prefs &prefs, bool recording);
bool same_effect_prefs(const EffectPrefs &left, const EffectPrefs &right);

constexpr float kMinScale = 0.75f;
constexpr float kMaxScale = 2.0f;
constexpr float kMinOpacity = 0.25f;
constexpr float kMaxOpacity = 1.0f;
constexpr float kMaxWidth = 8192.0f;
// Rounded corners are the default everywhere; 0.5 is the softest setting so
// old files saved with 0.00 still load rounded instead of square.
constexpr float kMinRounding = 0.5f;
constexpr float kMaxRounding = 2.0f;
constexpr int kMinFrameRateLimit = 20;
constexpr int kMaxFrameRateLimit = 360;

struct MenuBounds {
   float x;
   float y;
   float width;
   float height;
};

MenuBounds fit_menu_window(float display_width, float display_height, float width, float height, float x, float y);

// The file's text for these preferences.
std::string serialize_prefs(const Prefs &prefs);

// Reads preferences from a file's text. Unknown keys are ignored, missing
// keys keep their defaults, and out-of-range values are clamped, so an edited
// or older file never produces an unusable menu. Shortcuts are read from the
// Keys section; one with no key reads as cleared.
Prefs parse_prefs(std::string_view text);

// False when the file is missing or unreadable; `prefs` then keeps defaults.
bool load_prefs(const std::filesystem::path &path, Prefs &prefs);

// False when the file could not be written.
bool save_prefs(const std::filesystem::path &path, const Prefs &prefs);

// Field-by-field, so a struct with padding never compares as changed.
bool same_prefs(const Prefs &left, const Prefs &right);

// Full-preset settings section ([PrismShade.Settings]) embedded inside .ini
// presets so a single preset file can save & restore DLSS/FSR FrameGen,
// Upscaling, Ray Tracing, Weather/Skybox, and rendering modes alongside FX.
std::string serialize_preset_settings(const Prefs &prefs);
bool parse_preset_settings(std::string_view text, Prefs &prefs);
bool preset_file_has_settings(const std::filesystem::path &preset_path);
bool load_preset_settings_from_file(const std::filesystem::path &preset_path, Prefs &prefs);
bool write_preset_settings_to_file(const std::filesystem::path &preset_path, const Prefs &prefs);

}

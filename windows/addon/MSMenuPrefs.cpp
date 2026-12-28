#include "MSMenuPrefs.h"

#include <algorithm>
#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace prismshade::menu {

namespace {

constexpr const char *kSection = "[Interface]";
constexpr const char *kKeysSection = "[Keys]";
constexpr const char *kClearedChord = "0,0,0,0";
// The separate overlay input switch of an earlier build; its chord becomes
// the overlay key when that was never chosen.
constexpr const char *kLegacyInputKey = "KeyOverlayInput";

int accent_byte(float component)
{
   float clamped = std::clamp(component, 0.0f, 1.0f);

   return static_cast<int>(clamped * 255.0f + 0.5f);
}

std::string_view trimmed(std::string_view text)
{
   while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r')) {
      text.remove_prefix(1);
   }

   while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
      text.remove_suffix(1);
   }

   return text;
}

bool parse_int(std::string_view value, int &out)
{
   std::string buffer(value);
   char *end = nullptr;
   long parsed = std::strtol(buffer.c_str(), &end, 10);
   bool consumed_everything = end != nullptr && *end == '\0' && !buffer.empty();

   if (!consumed_everything) {
      return false;
   }

   out = static_cast<int>(parsed);

   return true;
}

bool parse_float(std::string_view value, float &out)
{
   std::string buffer(value);
   char *end = nullptr;
   float parsed = std::strtof(buffer.c_str(), &end);
   bool consumed_everything = end != nullptr && *end == '\0' && !buffer.empty() && std::isfinite(parsed);

   if (!consumed_everything) {
      return false;
   }

   out = parsed;

   return true;
}

void apply_accent(std::string_view value, Prefs &prefs)
{
   int bytes[3] = {0, 0, 0};
   std::size_t component = 0;
   std::size_t start = 0;

   while (component < 3 && start <= value.size()) {
      std::size_t comma = value.find(',', start);
      std::string_view piece = trimmed(value.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start));

      if (!parse_int(piece, bytes[component])) {
         return;
      }

      component++;

      if (comma == std::string_view::npos) {
         break;
      }

      start = comma + 1;
   }

   if (component != 3) {
      return;
   }

   for (std::size_t index = 0; index < 3; index++) {
      prefs.accent[index] = static_cast<float>(std::clamp(bytes[index], 0, 255)) / 255.0f;
   }
}

bool parse_flag(std::string_view value, bool &out)
{
   int flag = 0;

   if (!parse_int(value, flag)) {
      return false;
   }

   out = flag != 0;

   return true;
}

void apply_key(std::string_view key, std::string_view value, Prefs &prefs)
{
   float number = 0.0f;
   int integer = 0;

   if (key == "accent") {
      apply_accent(value, prefs);
   } else if (key == "accent_enabled") {
      parse_flag(value, prefs.accent_enabled);
   } else if (key == "tone") {
      bool known_tone = parse_int(value, integer) && integer >= 0 && integer < kToneCount;

      if (known_tone) {
         prefs.tone = static_cast<Tone>(integer);
      }
   } else if (key == "opacity") {
      if (parse_float(value, number)) {
         prefs.window_opacity = std::clamp(number, kMinOpacity, kMaxOpacity);
      }
   } else if (key == "scale") {
      if (parse_float(value, number)) {
         prefs.scale = std::clamp(number, kMinScale, kMaxScale);
      }
   } else if (key == "drag_as_slider") {
      parse_flag(value, prefs.drag_as_slider);
   } else if (key == "compact_rows") {
      parse_flag(value, prefs.compact_rows);
   } else if (key == "simple_view") {
      parse_flag(value, prefs.simple_view);
   } else if (key == "width") {
      if (parse_float(value, number)) {
         prefs.width = std::clamp(number, 0.0f, kMaxWidth);
      }
   } else if (key == "height" || key == "window_x" || key == "window_y") {
      if (parse_float(value, number)) {
         float &field = key == "height" ? prefs.height : key == "window_x" ? prefs.window_x : prefs.window_y;
         field = std::clamp(number, 0.0f, kMaxWidth);
      }
   } else if (key == "grain_strength") {
      if (parse_float(value, number)) prefs.grain_strength = std::clamp(number, 0.0f, 1.0f);
   } else if (key == "animations_enabled") {
      parse_flag(value, prefs.animations_enabled);
   } else if (key == "rounding") {
      if (parse_float(value, number)) {
         prefs.rounding = std::clamp(number, kMinRounding, kMaxRounding);
      }
   } else if (key == "open_mode") {
      bool known_mode = parse_int(value, integer) && integer >= 0 && integer < kOpenModeCount;

      if (known_mode) {
         prefs.open_mode = static_cast<OpenMode>(integer);
      }
   } else if (key == "fps_counter") {
      parse_flag(value, prefs.fps_counter);
   } else if (key == "pass_order_log") {
      parse_flag(value, prefs.pass_order_log);
   } else if (key == "over_ui") {
      parse_flag(value, prefs.over_ui);
   } else if (key == "steady_effects") {
      parse_flag(value, prefs.steady_effects);
   } else if (key == "real_depth") {
      parse_flag(value, prefs.real_depth);
   } else if (key == "follow_game_camera") {
      parse_flag(value, prefs.follow_game_camera);
   } else if (key == "fps_corner") {
      bool known_corner = parse_int(value, integer) && integer >= 0 && integer < kScreenCornerCount;

      if (known_corner) {
         prefs.fps_corner = static_cast<ScreenCorner>(integer);
      }
   } else if (key == "frame_limit") {
      bool known_limit = parse_int(value, integer) && integer >= 0 && integer < kFrameLimitCount;

      if (known_limit) {
         prefs.frame_limit = static_cast<FrameLimit>(integer);
      }
   } else if (key == "frame_rate_limit") {
      if (parse_int(value, integer)) {
         prefs.frame_rate_limit = std::clamp(integer, kMinFrameRateLimit, kMaxFrameRateLimit);
      }
   } else if (key == "framegen_enabled") {
      parse_flag(value, prefs.framegen_enabled);
   } else if (key == "framegen_multiplier") {
      if (parse_int(value, integer)) {
         prefs.framegen_multiplier = std::clamp(integer, 2, 6);
      }
   } else if (key == "framegen_under_ui") {
      parse_flag(value, prefs.framegen_under_ui);
   } else if (key == "framegen_auto_bypass") {
      parse_flag(value, prefs.framegen_auto_bypass);
   } else if (key == "upscale_mode") {
      if (parse_int(value, integer)) {
         prefs.upscale_mode = std::clamp(integer, 0, 6);
      }
   } else if (key == "raytracing_enabled") {
      parse_flag(value, prefs.raytracing_enabled);
   } else if (key == "raytracing_world_cache") {
      parse_flag(value, prefs.raytracing_world_cache);
   } else if (key == "weather_enabled") {
      parse_flag(value, prefs.weather_enabled);
   } else if (key == "weather_preset") {
      if (parse_int(value, integer)) prefs.weather_preset = std::clamp(integer, 0, 8);
   } else if (key == "skybox_mode") {
      if (parse_int(value, integer)) prefs.skybox_mode = std::clamp(integer, 0, 7);
   } else if (key == "weather_intensity") {
      if (parse_float(value, number)) prefs.weather_intensity = std::clamp(number, 0.0f, 1.0f);
   } else if (key == "weather_wind") {
      if (parse_float(value, number)) prefs.weather_wind = std::clamp(number, 0.0f, 1.0f);
   } else if (key == "weather_particle_size") {
      if (parse_float(value, number)) prefs.weather_particle_size = std::clamp(number, 0.0f, 1.0f);
   } else if (key == "weather_surface_effect") {
      if (parse_float(value, number)) prefs.weather_surface_effect = std::clamp(number, 0.0f, 1.0f);
   } else if (key == "weather_fog_density") {
      if (parse_float(value, number)) prefs.weather_fog_density = std::clamp(number, 0.0f, 1.0f);
   } else if (key == "weather_sun_bloom") {
      if (parse_float(value, number)) prefs.weather_sun_bloom = std::clamp(number, 0.0f, 1.0f);
   } else if (key == "weather_sun_elevation") {
      if (parse_float(value, number)) prefs.weather_sun_elevation = std::clamp(number, 0.02f, 0.96f);
   } else if (key == "weather_sun_azimuth") {
      if (parse_float(value, number)) prefs.weather_sun_azimuth = std::clamp(number, 0.0f, 1.0f);
   } else if (key == "weather_sky_exposure") {
      if (parse_float(value, number)) prefs.weather_sky_exposure = std::clamp(number, 0.25f, 2.5f);
   } else if (key == "weather_distance") {
      if (parse_float(value, number)) {
         if (number <= 1.0f) number = 75.0f + std::clamp(number, 0.0f, 1.0f) * 1925.0f;
         prefs.weather_distance = std::clamp(number, 75.0f, 2000.0f);
      }
   } else if (key == "weather_use_raytracing") {
      parse_flag(value, prefs.weather_use_raytracing);
   } else if (key == "weather_custom_skybox") {
      prefs.weather_custom_skybox = std::string(value);
   } else if (key == "neural_enabled") {
      parse_flag(value, prefs.neural_enabled);
   } else if (key == "neural_backend") {
      if (parse_int(value, integer)) prefs.neural_backend = std::clamp(integer, 0, 2);
   } else if (key == "neural_quality") {
      if (parse_int(value, integer)) prefs.neural_quality = std::clamp(integer, 0, 5);
   } else if (key == "neural_style") {
      if (parse_int(value, integer)) prefs.neural_style = std::clamp(integer, 0, 3);
   } else if (key == "neural_stage") {
      if (parse_int(value, integer)) prefs.neural_stage = std::clamp(integer, 0, 1);
   } else if (key == "neural_transfer_mode") {
      if (parse_int(value, integer)) prefs.neural_transfer_mode = std::clamp(integer, 0, 2);
   } else if (key == "neural_model_preset") {
      if (parse_int(value, integer)) prefs.neural_model_preset = std::clamp(integer, 0, 3);
   } else if (key == "neural_passes") {
      if (parse_int(value, integer)) prefs.neural_passes = std::clamp(integer, 1, 10);
   } else if (key == "neural_auto_mask") {
      parse_flag(value, prefs.neural_auto_mask);
   } else if (key == "neural_foveated") {
      parse_flag(value, prefs.neural_foveated);
   } else if (key == "neural_pre_enhance") {
      parse_flag(value, prefs.neural_pre_enhance);
   } else if (key == "neural_working_scale") {
      if (parse_float(value, number)) prefs.neural_working_scale = std::clamp(number, 0.35f, 1.00f);
   } else if (key == "neural_intensity") {
      if (parse_float(value, number)) prefs.neural_intensity = std::clamp(number, 0.0f, 2.0f);
   } else if (key == "neural_local_structure") {
      if (parse_float(value, number)) prefs.neural_local_structure = std::clamp(number, 0.0f, 2.5f);
   } else if (key == "neural_local_tone") {
      if (parse_float(value, number)) prefs.neural_local_tone = std::clamp(number, 0.0f, 2.5f);
   } else if (key == "neural_skin_structure") {
      if (parse_float(value, number)) prefs.neural_skin_structure = std::clamp(number, -1.0f, 1.5f);
   } else if (key == "neural_transfer_strength") {
      if (parse_float(value, number)) prefs.neural_transfer_strength = std::clamp(number, 0.0f, 1.5f);
   } else if (key == "neural_colour_strength") {
      if (parse_float(value, number)) prefs.neural_colour_strength = std::clamp(number, 0.0f, 1.5f);
   } else if (key == "neural_hdr_expansion") {
      if (parse_float(value, number)) prefs.neural_hdr_expansion = std::clamp(number, 0.5f, 2.5f);
   } else if (key == "neural_max_ratio") {
      if (parse_float(value, number)) prefs.neural_max_ratio = std::clamp(number, 1.2f, 6.0f);
   } else if (key == "neural_sharpness") {
      if (parse_float(value, number)) prefs.neural_sharpness = std::clamp(number, 0.0f, 1.0f);
   } else if (key == "dlaa_enabled") {
      bool legacy_dlaa = false;
      if (parse_flag(value, legacy_dlaa) && legacy_dlaa && prefs.upscale_mode == 0) {
         prefs.upscale_mode = 1;
      }
   } else if (key == "launcher_x" || key == "launcher_y") {
      float &share = key == "launcher_x" ? prefs.launcher_x : prefs.launcher_y;

      if (parse_float(value, number)) {
         share = number < 0.0f ? -1.0f : std::min(number, 1.0f);
      }
   }
}

bool parse_chord_value(std::string_view value, KeyChord &chord)
{
   bool cleared = value == kClearedChord || value == "0";

   if (cleared) {
      chord = KeyChord();
      return true;
   }

   return parse_key_chord(value, chord);
}

void apply_shortcut(std::string_view key, std::string_view value, Prefs &prefs)
{
   for (std::size_t index = 0; index < kKeyActionCount; index++) {
      if (key != key_action_info(index).name) {
         continue;
      }

      KeyChord chord;

      if (parse_chord_value(value, chord)) {
         prefs.keys[index] = chord;
         prefs.key_chosen[index] = true;
      }

      return;
   }
}

}

MenuBounds fit_menu_window(float display_width, float display_height, float width, float height, float x, float y)
{
   float available_width = std::max(1.0f, display_width);
   float available_height = std::max(1.0f, display_height);
   width = std::clamp(width, std::min(360.0f, available_width), available_width);
   height = std::clamp(height, std::min(280.0f, available_height), available_height);
   return {std::clamp(x, 0.0f, available_width - width), std::clamp(y, 0.0f, available_height - height), width, height};
}

std::string serialize_prefs(const Prefs &prefs)
{
   char accent[32];
   std::snprintf(accent, sizeof(accent), "%d,%d,%d", accent_byte(prefs.accent[0]), accent_byte(prefs.accent[1]),
                 accent_byte(prefs.accent[2]));

   char opacity[32];
   std::snprintf(opacity, sizeof(opacity), "%.2f", std::clamp(prefs.window_opacity, kMinOpacity, kMaxOpacity));

   char scale[32];
   std::snprintf(scale, sizeof(scale), "%.2f", std::clamp(prefs.scale, kMinScale, kMaxScale));

   char width[32];
   std::snprintf(width, sizeof(width), "%.0f", std::clamp(prefs.width, 0.0f, kMaxWidth));

   char rounding[32];
   std::snprintf(rounding, sizeof(rounding), "%.2f", std::clamp(prefs.rounding, kMinRounding, kMaxRounding));

   char launcher_x[32];
   std::snprintf(launcher_x, sizeof(launcher_x), "%.4f", prefs.launcher_x < 0.0f ? -1.0f : std::min(prefs.launcher_x, 1.0f));

   char launcher_y[32];
   std::snprintf(launcher_y, sizeof(launcher_y), "%.4f", prefs.launcher_y < 0.0f ? -1.0f : std::min(prefs.launcher_y, 1.0f));

   std::string text = kSection;
   text += "\naccent=";
   text += accent;
   text += "\naccent_enabled=";
   text += prefs.accent_enabled ? "1" : "0";
   text += "\ntone=";
   text += std::to_string(static_cast<int>(prefs.tone));
   text += "\nopacity=";
   text += opacity;
   text += "\nscale=";
   text += scale;
   text += "\ndrag_as_slider=";
   text += prefs.drag_as_slider ? "1" : "0";
   text += "\ncompact_rows=";
   text += prefs.compact_rows ? "1" : "0";
   text += "\nsimple_view=";
   text += prefs.simple_view ? "1" : "0";
   text += "\nwidth=";
   text += width;
   text += "\nheight=" + std::to_string(prefs.height);
   text += "\nwindow_x=" + std::to_string(prefs.window_x);
   text += "\nwindow_y=" + std::to_string(prefs.window_y);
   text += "\ngrain_strength=" + std::to_string(prefs.grain_strength);
   text += "\nanimations_enabled=";
   text += prefs.animations_enabled ? "1" : "0";
   text += "\nrounding=";
   text += rounding;
   text += "\nopen_mode=";
   text += std::to_string(static_cast<int>(prefs.open_mode));
   text += "\nlauncher_x=";
   text += launcher_x;
   text += "\nlauncher_y=";
   text += launcher_y;
   text += "\nfps_counter=";
   text += prefs.fps_counter ? "1" : "0";
   text += "\npass_order_log=";
   text += prefs.pass_order_log ? "1" : "0";
   text += "\nover_ui=";
   text += prefs.over_ui ? "1" : "0";
   text += "\nsteady_effects=";
   text += prefs.steady_effects ? "1" : "0";
   text += "\nreal_depth=";
   text += prefs.real_depth ? "1" : "0";
   text += "\nfollow_game_camera=";
   text += prefs.follow_game_camera ? "1" : "0";
   text += "\nfps_corner=";
   text += std::to_string(static_cast<int>(prefs.fps_corner));
   text += "\nframe_limit=";
   text += std::to_string(static_cast<int>(prefs.frame_limit));
   text += "\nframe_rate_limit=";
   text += std::to_string(std::clamp(prefs.frame_rate_limit, kMinFrameRateLimit, kMaxFrameRateLimit));
   text += "\nframegen_enabled=";
   text += prefs.framegen_enabled ? "1" : "0";
   text += "\nframegen_multiplier=";
   text += std::to_string(std::clamp(prefs.framegen_multiplier, 2, 6));
   text += "\nframegen_under_ui=";
   text += prefs.framegen_under_ui ? "1" : "0";
   text += "\nframegen_auto_bypass=";
   text += prefs.framegen_auto_bypass ? "1" : "0";
   text += "\nupscale_mode=";
   text += std::to_string(std::clamp(prefs.upscale_mode, 0, 6));
   text += "\nraytracing_enabled=";
   text += prefs.raytracing_enabled ? "1" : "0";
   text += "\nraytracing_world_cache=";
   text += prefs.raytracing_world_cache ? "1" : "0";
   text += "\nweather_enabled=";
   text += prefs.weather_enabled ? "1" : "0";
   text += "\nweather_preset=";
   text += std::to_string(std::clamp(prefs.weather_preset, 0, 8));
   text += "\nskybox_mode=";
   text += std::to_string(std::clamp(prefs.skybox_mode, 0, 7));
   auto fmt_f = [](float v) {
      char b[32]{};
      std::snprintf(b, sizeof(b), "%.3f", v);
      return std::string(b);
   };
   text += "\nweather_intensity=";
   text += fmt_f(prefs.weather_intensity);
   text += "\nweather_wind=";
   text += fmt_f(prefs.weather_wind);
   text += "\nweather_particle_size=";
   text += fmt_f(prefs.weather_particle_size);
   text += "\nweather_surface_effect=";
   text += fmt_f(prefs.weather_surface_effect);
   text += "\nweather_fog_density=";
   text += fmt_f(prefs.weather_fog_density);
   text += "\nweather_sun_bloom=";
   text += fmt_f(prefs.weather_sun_bloom);
   text += "\nweather_sun_elevation=";
   text += fmt_f(prefs.weather_sun_elevation);
   text += "\nweather_sun_azimuth=";
   text += fmt_f(prefs.weather_sun_azimuth);
   text += "\nweather_sky_exposure=";
   text += fmt_f(prefs.weather_sky_exposure);
   text += "\nweather_distance=";
   text += fmt_f(prefs.weather_distance);
   text += "\nweather_use_raytracing=";
   text += prefs.weather_use_raytracing ? "1" : "0";
   if (!prefs.weather_custom_skybox.empty()) {
      text += "\nweather_custom_skybox=";
      text += prefs.weather_custom_skybox;
   }
   text += "\nneural_enabled=";
   text += prefs.neural_enabled ? "1" : "0";
   text += "\nneural_backend=";
   text += std::to_string(std::clamp(prefs.neural_backend, 0, 2));
   text += "\nneural_quality=";
   text += std::to_string(std::clamp(prefs.neural_quality, 0, 5));
   text += "\nneural_style=";
   text += std::to_string(std::clamp(prefs.neural_style, 0, 3));
   text += "\nneural_stage=";
   text += std::to_string(std::clamp(prefs.neural_stage, 0, 1));
   text += "\nneural_transfer_mode=";
   text += std::to_string(std::clamp(prefs.neural_transfer_mode, 0, 2));
   text += "\nneural_model_preset=";
   text += std::to_string(std::clamp(prefs.neural_model_preset, 0, 3));
   text += "\nneural_passes=";
   text += std::to_string(std::clamp(prefs.neural_passes, 1, 10));
   text += "\nneural_auto_mask=";
   text += prefs.neural_auto_mask ? "1" : "0";
   text += "\nneural_foveated=";
   text += prefs.neural_foveated ? "1" : "0";
   text += "\nneural_pre_enhance=";
   text += prefs.neural_pre_enhance ? "1" : "0";
   text += "\nneural_working_scale=";
   text += fmt_f(std::clamp(prefs.neural_working_scale, 0.35f, 1.00f));
   text += "\nneural_intensity=";
   text += fmt_f(std::clamp(prefs.neural_intensity, 0.0f, 2.0f));
   text += "\nneural_local_structure=";
   text += fmt_f(std::clamp(prefs.neural_local_structure, 0.0f, 2.5f));
   text += "\nneural_local_tone=";
   text += fmt_f(std::clamp(prefs.neural_local_tone, 0.0f, 2.5f));
   text += "\nneural_skin_structure=";
   text += fmt_f(std::clamp(prefs.neural_skin_structure, -1.0f, 1.5f));
   text += "\nneural_transfer_strength=";
   text += fmt_f(std::clamp(prefs.neural_transfer_strength, 0.0f, 1.5f));
   text += "\nneural_colour_strength=";
   text += fmt_f(std::clamp(prefs.neural_colour_strength, 0.0f, 1.5f));
   text += "\nneural_hdr_expansion=";
   text += fmt_f(std::clamp(prefs.neural_hdr_expansion, 0.5f, 2.5f));
   text += "\nneural_max_ratio=";
   text += fmt_f(std::clamp(prefs.neural_max_ratio, 1.2f, 6.0f));
   text += "\nneural_sharpness=";
   text += fmt_f(std::clamp(prefs.neural_sharpness, 0.0f, 1.0f));
   text += "\n";

   bool any_shortcut = std::any_of(std::begin(prefs.key_chosen), std::end(prefs.key_chosen), [](bool chosen) {
      return chosen;
   });

   if (!any_shortcut) {
      return text;
   }

   text += "\n";
   text += kKeysSection;
   text += "\n";

   for (std::size_t index = 0; index < kKeyActionCount; index++) {
      if (prefs.key_chosen[index]) {
         text += key_action_info(index).name;
         text += "=";
         text += key_chord_value(prefs.keys[index]);
         text += "\n";
      }
   }

   return text;
}

Prefs parse_prefs(std::string_view text)
{
   Prefs prefs;
   bool in_section = false;
   bool in_keys = false;
   KeyChord legacy_input;
   bool has_legacy_input = false;
   std::size_t start = 0;

   while (start < text.size()) {
      std::size_t newline = text.find('\n', start);
      std::string_view line = trimmed(text.substr(start, newline == std::string_view::npos ? std::string_view::npos : newline - start));
      start = newline == std::string_view::npos ? text.size() : newline + 1;

      bool is_comment = line.empty() || line.front() == ';' || line.front() == '#';

      if (is_comment) {
         continue;
      }

      if (line.front() == '[') {
         in_section = line == kSection;
         in_keys = line == kKeysSection;
         continue;
      }

      std::size_t equals = line.find('=');

      if (equals == std::string_view::npos) {
         continue;
      }

      std::string_view key = trimmed(line.substr(0, equals));
      std::string_view value = trimmed(line.substr(equals + 1));

      bool is_legacy_input = in_keys && key == kLegacyInputKey;

      if (in_section) {
         apply_key(key, value, prefs);
      } else if (is_legacy_input) {
         has_legacy_input = parse_chord_value(value, legacy_input) && legacy_input.key != 0;
      } else if (in_keys) {
         apply_shortcut(key, value, prefs);
      }
   }

   std::size_t overlay = static_cast<std::size_t>(KeyAction::overlay);
   bool adopts_legacy_input = has_legacy_input && !prefs.key_chosen[overlay];

   if (adopts_legacy_input) {
      prefs.keys[overlay] = legacy_input;
      prefs.key_chosen[overlay] = true;
   }

   return prefs;
}

bool load_prefs(const std::filesystem::path &path, Prefs &prefs)
{
   std::ifstream file(path, std::ios::binary);

   if (!file) {
      return false;
   }

   std::ostringstream text;
   text << file.rdbuf();
   prefs = parse_prefs(text.str());

   return true;
}

bool save_prefs(const std::filesystem::path &path, const Prefs &prefs)
{
   std::error_code dir_error;
   if (path.has_parent_path()) {
      std::filesystem::create_directories(path.parent_path(), dir_error);
   }

   const std::string data = serialize_prefs(prefs);

#ifdef _WIN32
   std::filesystem::path temp = path;
   temp += L".tmp";
   {
      std::ofstream file(temp, std::ios::binary | std::ios::trunc);
      if (file) {
         file.write(data.data(), static_cast<std::streamsize>(data.size()));
         file.flush();
         if (file) {
            file.close();
            if (MoveFileExW(temp.c_str(), path.c_str(),
                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
               return true;
            }
         }
      }
      std::error_code remove_error;
      std::filesystem::remove(temp, remove_error);
   }
#endif

   std::ofstream file(path, std::ios::binary | std::ios::trunc);

   if (!file) {
      return false;
   }

   file.write(data.data(), static_cast<std::streamsize>(data.size()));

   return static_cast<bool>(file);
}

EffectPrefs effect_prefs(const Prefs &prefs)
{
   return EffectPrefs{prefs.steady_effects, prefs.real_depth, prefs.follow_game_camera};
}

void set_effect_prefs(Prefs &prefs, const EffectPrefs &values)
{
   prefs.steady_effects = values.steady_effects;
   prefs.real_depth = values.real_depth;
   prefs.follow_game_camera = values.follow_game_camera;
}

EffectPrefs effective_effect_prefs(const Prefs &prefs, bool recording)
{
   return recording ? EffectPrefs{} : effect_prefs(prefs);
}

bool same_effect_prefs(const EffectPrefs &left, const EffectPrefs &right)
{
   return left.steady_effects == right.steady_effects && left.real_depth == right.real_depth
      && left.follow_game_camera == right.follow_game_camera;
}

bool same_prefs(const Prefs &left, const Prefs &right)
{
   bool same_accent = left.accent[0] == right.accent[0] && left.accent[1] == right.accent[1]
      && left.accent[2] == right.accent[2] && left.accent_enabled == right.accent_enabled;
   bool same_look = left.tone == right.tone && left.window_opacity == right.window_opacity
      && left.scale == right.scale && left.width == right.width
      && left.height == right.height && left.window_x == right.window_x && left.window_y == right.window_y;
   bool same_behavior = left.drag_as_slider == right.drag_as_slider && left.simple_view == right.simple_view
      && left.compact_rows == right.compact_rows && left.over_ui == right.over_ui
      && left.steady_effects == right.steady_effects && left.real_depth == right.real_depth
      && left.follow_game_camera == right.follow_game_camera;
   bool same_corners = left.rounding == right.rounding && left.grain_strength == right.grain_strength
      && left.animations_enabled == right.animations_enabled;
   bool same_opening = left.open_mode == right.open_mode && left.launcher_x == right.launcher_x
      && left.launcher_y == right.launcher_y;
   bool same_performance = left.fps_counter == right.fps_counter && left.fps_corner == right.fps_corner
      && left.pass_order_log == right.pass_order_log
      && left.frame_limit == right.frame_limit && left.frame_rate_limit == right.frame_rate_limit
      && left.framegen_enabled == right.framegen_enabled
      && left.framegen_multiplier == right.framegen_multiplier
      && left.framegen_under_ui == right.framegen_under_ui
      && left.framegen_auto_bypass == right.framegen_auto_bypass
      && left.upscale_mode == right.upscale_mode
      && left.raytracing_enabled == right.raytracing_enabled
      && left.raytracing_world_cache == right.raytracing_world_cache
      && left.weather_enabled == right.weather_enabled
      && left.weather_preset == right.weather_preset
      && left.skybox_mode == right.skybox_mode
      && left.weather_intensity == right.weather_intensity
      && left.weather_wind == right.weather_wind
      && left.weather_particle_size == right.weather_particle_size
      && left.weather_surface_effect == right.weather_surface_effect
      && left.weather_fog_density == right.weather_fog_density
      && left.weather_sun_bloom == right.weather_sun_bloom
      && left.weather_sun_elevation == right.weather_sun_elevation
      && left.weather_sun_azimuth == right.weather_sun_azimuth
      && left.weather_sky_exposure == right.weather_sky_exposure
      && left.weather_distance == right.weather_distance
      && left.weather_use_raytracing == right.weather_use_raytracing
      && left.weather_custom_skybox == right.weather_custom_skybox
      && left.neural_enabled == right.neural_enabled
      && left.neural_backend == right.neural_backend
      && left.neural_quality == right.neural_quality
      && left.neural_style == right.neural_style
      && left.neural_stage == right.neural_stage
      && left.neural_transfer_mode == right.neural_transfer_mode
      && left.neural_model_preset == right.neural_model_preset
      && left.neural_passes == right.neural_passes
      && left.neural_auto_mask == right.neural_auto_mask
      && left.neural_foveated == right.neural_foveated
      && left.neural_pre_enhance == right.neural_pre_enhance
      && left.neural_working_scale == right.neural_working_scale
      && left.neural_intensity == right.neural_intensity
      && left.neural_local_structure == right.neural_local_structure
      && left.neural_local_tone == right.neural_local_tone
      && left.neural_skin_structure == right.neural_skin_structure
      && left.neural_transfer_strength == right.neural_transfer_strength
      && left.neural_colour_strength == right.neural_colour_strength
      && left.neural_hdr_expansion == right.neural_hdr_expansion
      && left.neural_max_ratio == right.neural_max_ratio
      && left.neural_sharpness == right.neural_sharpness;
   bool same_shortcuts = true;

   for (std::size_t index = 0; index < kKeyActionCount; index++) {
      bool same_choice = left.key_chosen[index] == right.key_chosen[index];
      bool same_key = !left.key_chosen[index] || same_chord(left.keys[index], right.keys[index]);
      same_shortcuts = same_shortcuts && same_choice && same_key;
   }

   return same_accent && same_look && same_behavior && same_corners && same_shortcuts && same_opening && same_performance;
}

namespace {

constexpr std::string_view kPresetSettingsHeader = "[PrismShade.Settings]";

std::string strip_preset_settings_section(std::string_view text)
{
   std::string out;
   out.reserve(text.size());
   bool in_section = false;
   std::size_t pos = 0;

   while (pos < text.size()) {
      std::size_t line_end = text.find('\n', pos);
      const bool has_nl = line_end != std::string_view::npos;
      std::size_t next = has_nl ? line_end + 1 : text.size();
      std::string_view raw_line = text.substr(pos, next - pos);
      std::string_view trimmed_line = trimmed(raw_line);

      if (trimmed_line.size() >= 2 && trimmed_line.front() == '[' && trimmed_line.back() == ']') {
         in_section = (trimmed_line == kPresetSettingsHeader);
      }
      if (!in_section) {
         out.append(raw_line);
      }
      pos = next;
   }

   while (!out.empty() && (out.back() == '\r' || out.back() == '\n')) {
      out.pop_back();
   }
   return out;
}

}

std::string serialize_preset_settings(const Prefs &prefs)
{
   std::string text;
   text.reserve(1024);
   text += "\n\n";
   text += kPresetSettingsHeader;
   text += "\nover_ui=";
   text += prefs.over_ui ? "1" : "0";
   text += "\nsteady_effects=";
   text += prefs.steady_effects ? "1" : "0";
   text += "\nreal_depth=";
   text += prefs.real_depth ? "1" : "0";
   text += "\nfollow_game_camera=";
   text += prefs.follow_game_camera ? "1" : "0";
   text += "\nframe_limit=";
   text += std::to_string(static_cast<int>(prefs.frame_limit));
   text += "\nframe_rate_limit=";
   text += std::to_string(std::clamp(prefs.frame_rate_limit, kMinFrameRateLimit, kMaxFrameRateLimit));
   text += "\nframegen_enabled=";
   text += prefs.framegen_enabled ? "1" : "0";
   text += "\nframegen_multiplier=";
   text += std::to_string(std::clamp(prefs.framegen_multiplier, 2, 6));
   text += "\nframegen_under_ui=";
   text += prefs.framegen_under_ui ? "1" : "0";
   text += "\nframegen_auto_bypass=";
   text += prefs.framegen_auto_bypass ? "1" : "0";
   text += "\nupscale_mode=";
   text += std::to_string(std::clamp(prefs.upscale_mode, 0, 6));
   text += "\nraytracing_enabled=";
   text += prefs.raytracing_enabled ? "1" : "0";
   text += "\nraytracing_world_cache=";
   text += prefs.raytracing_world_cache ? "1" : "0";
   text += "\nweather_enabled=";
   text += prefs.weather_enabled ? "1" : "0";
   text += "\nweather_preset=";
   text += std::to_string(std::clamp(prefs.weather_preset, 0, 8));
   text += "\nskybox_mode=";
   text += std::to_string(std::clamp(prefs.skybox_mode, 0, 7));
   auto fmt_f = [](float v) {
      char b[32]{};
      std::snprintf(b, sizeof(b), "%.3f", v);
      return std::string(b);
   };
   text += "\nweather_intensity=";
   text += fmt_f(std::clamp(prefs.weather_intensity, 0.0f, 1.0f));
   text += "\nweather_wind=";
   text += fmt_f(std::clamp(prefs.weather_wind, 0.0f, 1.0f));
   text += "\nweather_particle_size=";
   text += fmt_f(std::clamp(prefs.weather_particle_size, 0.25f, 1.50f));
   text += "\nweather_surface_effect=";
   text += fmt_f(std::clamp(prefs.weather_surface_effect, 0.0f, 1.0f));
   text += "\nweather_fog_density=";
   text += fmt_f(std::clamp(prefs.weather_fog_density, 0.0f, 1.0f));
   text += "\nweather_sun_bloom=";
   text += fmt_f(std::clamp(prefs.weather_sun_bloom, 0.0f, 1.0f));
   text += "\nweather_sun_elevation=";
   text += fmt_f(std::clamp(prefs.weather_sun_elevation, 0.05f, 0.95f));
   text += "\nweather_sun_azimuth=";
   text += fmt_f(std::clamp(prefs.weather_sun_azimuth, 0.0f, 1.0f));
   text += "\nweather_sky_exposure=";
   text += fmt_f(std::clamp(prefs.weather_sky_exposure, 0.50f, 1.80f));
   text += "\nweather_distance=";
   text += fmt_f(std::clamp(prefs.weather_distance, 75.0f, 2000.0f));
   text += "\nweather_use_raytracing=";
   text += prefs.weather_use_raytracing ? "1" : "0";
   if (!prefs.weather_custom_skybox.empty()) {
      text += "\nweather_custom_skybox=";
      text += prefs.weather_custom_skybox;
   }
   text += "\nneural_enabled=";
   text += prefs.neural_enabled ? "1" : "0";
   text += "\nneural_backend=";
   text += std::to_string(std::clamp(prefs.neural_backend, 0, 2));
   text += "\nneural_quality=";
   text += std::to_string(std::clamp(prefs.neural_quality, 0, 5));
   text += "\nneural_style=";
   text += std::to_string(std::clamp(prefs.neural_style, 0, 3));
   text += "\nneural_stage=";
   text += std::to_string(std::clamp(prefs.neural_stage, 0, 1));
   text += "\nneural_transfer_mode=";
   text += std::to_string(std::clamp(prefs.neural_transfer_mode, 0, 2));
   text += "\nneural_model_preset=";
   text += std::to_string(std::clamp(prefs.neural_model_preset, 0, 3));
   text += "\nneural_passes=";
   text += std::to_string(std::clamp(prefs.neural_passes, 1, 10));
   text += "\nneural_auto_mask=";
   text += prefs.neural_auto_mask ? "1" : "0";
   text += "\nneural_foveated=";
   text += prefs.neural_foveated ? "1" : "0";
   text += "\nneural_pre_enhance=";
   text += prefs.neural_pre_enhance ? "1" : "0";
   text += "\nneural_working_scale=";
   text += fmt_f(std::clamp(prefs.neural_working_scale, 0.35f, 1.00f));
   text += "\nneural_intensity=";
   text += fmt_f(std::clamp(prefs.neural_intensity, 0.0f, 2.0f));
   text += "\nneural_local_structure=";
   text += fmt_f(std::clamp(prefs.neural_local_structure, 0.0f, 2.5f));
   text += "\nneural_local_tone=";
   text += fmt_f(std::clamp(prefs.neural_local_tone, 0.0f, 2.5f));
   text += "\nneural_skin_structure=";
   text += fmt_f(std::clamp(prefs.neural_skin_structure, -1.0f, 1.5f));
   text += "\nneural_transfer_strength=";
   text += fmt_f(std::clamp(prefs.neural_transfer_strength, 0.0f, 1.5f));
   text += "\nneural_colour_strength=";
   text += fmt_f(std::clamp(prefs.neural_colour_strength, 0.0f, 1.5f));
   text += "\nneural_hdr_expansion=";
   text += fmt_f(std::clamp(prefs.neural_hdr_expansion, 0.5f, 2.5f));
   text += "\nneural_max_ratio=";
   text += fmt_f(std::clamp(prefs.neural_max_ratio, 1.2f, 6.0f));
   text += "\nneural_sharpness=";
   text += fmt_f(std::clamp(prefs.neural_sharpness, 0.0f, 1.0f));
   text += "\n";
   return text;
}

bool parse_preset_settings(std::string_view text, Prefs &prefs)
{
   bool in_section = false;
   bool found = false;
   std::size_t pos = 0;

   while (pos < text.size()) {
      std::size_t line_end = text.find('\n', pos);
      std::size_t next = line_end == std::string_view::npos ? text.size() : line_end + 1;
      std::string_view line = trimmed(text.substr(pos, (line_end == std::string_view::npos ? text.size() : line_end) - pos));
      pos = next;

      if (line.empty() || line.front() == ';' || line.front() == '#') {
         continue;
      }
      if (line.front() == '[' && line.back() == ']') {
         in_section = (line == kPresetSettingsHeader);
         if (in_section) found = true;
         continue;
      }
      if (!in_section) {
         continue;
      }

      std::size_t eq = line.find('=');
      if (eq == std::string_view::npos) continue;
      std::string_view key = trimmed(line.substr(0, eq));
      std::string_view value = trimmed(line.substr(eq + 1));

      float number = 0.0f;
      int integer = 0;
      if (key == "over_ui") {
         parse_flag(value, prefs.over_ui);
      } else if (key == "steady_effects") {
         parse_flag(value, prefs.steady_effects);
      } else if (key == "real_depth") {
         parse_flag(value, prefs.real_depth);
      } else if (key == "follow_game_camera") {
         parse_flag(value, prefs.follow_game_camera);
      } else if (key == "frame_limit") {
         if (parse_int(value, integer) && integer >= 0 && integer < kFrameLimitCount) {
            prefs.frame_limit = static_cast<FrameLimit>(integer);
         }
      } else if (key == "frame_rate_limit") {
         if (parse_int(value, integer)) {
            prefs.frame_rate_limit = std::clamp(integer, kMinFrameRateLimit, kMaxFrameRateLimit);
         }
      } else if (key == "framegen_enabled") {
         parse_flag(value, prefs.framegen_enabled);
      } else if (key == "framegen_multiplier") {
         if (parse_int(value, integer)) {
            prefs.framegen_multiplier = std::clamp(integer, 2, 6);
         }
      } else if (key == "framegen_under_ui") {
         parse_flag(value, prefs.framegen_under_ui);
      } else if (key == "framegen_auto_bypass") {
         parse_flag(value, prefs.framegen_auto_bypass);
      } else if (key == "upscale_mode") {
         if (parse_int(value, integer)) {
            prefs.upscale_mode = std::clamp(integer, 0, 6);
         }
      } else if (key == "raytracing_enabled") {
         parse_flag(value, prefs.raytracing_enabled);
      } else if (key == "raytracing_world_cache") {
         parse_flag(value, prefs.raytracing_world_cache);
      } else if (key == "weather_enabled") {
         parse_flag(value, prefs.weather_enabled);
      } else if (key == "weather_preset") {
         if (parse_int(value, integer)) {
            prefs.weather_preset = std::clamp(integer, 0, 8);
         }
      } else if (key == "skybox_mode") {
         if (parse_int(value, integer)) {
            prefs.skybox_mode = std::clamp(integer, 0, 7);
         }
      } else if (key == "weather_intensity") {
         if (parse_float(value, number)) prefs.weather_intensity = std::clamp(number, 0.0f, 1.0f);
      } else if (key == "weather_wind") {
         if (parse_float(value, number)) prefs.weather_wind = std::clamp(number, 0.0f, 1.0f);
      } else if (key == "weather_particle_size") {
         if (parse_float(value, number)) prefs.weather_particle_size = std::clamp(number, 0.25f, 1.50f);
      } else if (key == "weather_surface_effect") {
         if (parse_float(value, number)) prefs.weather_surface_effect = std::clamp(number, 0.0f, 1.0f);
      } else if (key == "weather_fog_density") {
         if (parse_float(value, number)) prefs.weather_fog_density = std::clamp(number, 0.0f, 1.0f);
      } else if (key == "weather_sun_bloom") {
         if (parse_float(value, number)) prefs.weather_sun_bloom = std::clamp(number, 0.0f, 1.0f);
      } else if (key == "weather_sun_elevation") {
         if (parse_float(value, number)) prefs.weather_sun_elevation = std::clamp(number, 0.05f, 0.95f);
      } else if (key == "weather_sun_azimuth") {
         if (parse_float(value, number)) prefs.weather_sun_azimuth = std::clamp(number, 0.0f, 1.0f);
      } else if (key == "weather_sky_exposure") {
         if (parse_float(value, number)) prefs.weather_sky_exposure = std::clamp(number, 0.50f, 1.80f);
      } else if (key == "weather_distance") {
         if (parse_float(value, number)) prefs.weather_distance = std::clamp(number, 75.0f, 2000.0f);
      } else if (key == "weather_use_raytracing") {
         parse_flag(value, prefs.weather_use_raytracing);
      } else if (key == "weather_custom_skybox") {
         prefs.weather_custom_skybox = std::string(value);
      } else if (key == "neural_enabled") {
         parse_flag(value, prefs.neural_enabled);
      } else if (key == "neural_backend") {
         if (parse_int(value, integer)) prefs.neural_backend = std::clamp(integer, 0, 2);
      } else if (key == "neural_quality") {
         if (parse_int(value, integer)) prefs.neural_quality = std::clamp(integer, 0, 5);
      } else if (key == "neural_style") {
         if (parse_int(value, integer)) prefs.neural_style = std::clamp(integer, 0, 3);
      } else if (key == "neural_stage") {
         if (parse_int(value, integer)) prefs.neural_stage = std::clamp(integer, 0, 1);
      } else if (key == "neural_transfer_mode") {
         if (parse_int(value, integer)) prefs.neural_transfer_mode = std::clamp(integer, 0, 2);
      } else if (key == "neural_model_preset") {
         if (parse_int(value, integer)) prefs.neural_model_preset = std::clamp(integer, 0, 3);
      } else if (key == "neural_passes") {
         if (parse_int(value, integer)) prefs.neural_passes = std::clamp(integer, 1, 10);
      } else if (key == "neural_auto_mask") {
         parse_flag(value, prefs.neural_auto_mask);
      } else if (key == "neural_foveated") {
         parse_flag(value, prefs.neural_foveated);
      } else if (key == "neural_pre_enhance") {
         parse_flag(value, prefs.neural_pre_enhance);
      } else if (key == "neural_working_scale") {
         if (parse_float(value, number)) prefs.neural_working_scale = std::clamp(number, 0.35f, 1.00f);
      } else if (key == "neural_intensity") {
         if (parse_float(value, number)) prefs.neural_intensity = std::clamp(number, 0.0f, 2.0f);
      } else if (key == "neural_local_structure") {
         if (parse_float(value, number)) prefs.neural_local_structure = std::clamp(number, 0.0f, 2.5f);
      } else if (key == "neural_local_tone") {
         if (parse_float(value, number)) prefs.neural_local_tone = std::clamp(number, 0.0f, 2.5f);
      } else if (key == "neural_skin_structure") {
         if (parse_float(value, number)) prefs.neural_skin_structure = std::clamp(number, -1.0f, 1.5f);
      } else if (key == "neural_transfer_strength") {
         if (parse_float(value, number)) prefs.neural_transfer_strength = std::clamp(number, 0.0f, 1.5f);
      } else if (key == "neural_colour_strength") {
         if (parse_float(value, number)) prefs.neural_colour_strength = std::clamp(number, 0.0f, 1.5f);
      } else if (key == "neural_hdr_expansion") {
         if (parse_float(value, number)) prefs.neural_hdr_expansion = std::clamp(number, 0.5f, 2.5f);
      } else if (key == "neural_max_ratio") {
         if (parse_float(value, number)) prefs.neural_max_ratio = std::clamp(number, 1.2f, 6.0f);
      } else if (key == "neural_sharpness") {
         if (parse_float(value, number)) prefs.neural_sharpness = std::clamp(number, 0.0f, 1.0f);
      }
   }

   return found;
}

bool preset_file_has_settings(const std::filesystem::path &preset_path)
{
   std::ifstream file(preset_path, std::ios::binary);
   if (!file) return false;
   std::string line;
   while (std::getline(file, line)) {
      if (trimmed(line) == kPresetSettingsHeader) return true;
   }
   return false;
}

bool load_preset_settings_from_file(const std::filesystem::path &preset_path, Prefs &prefs)
{
   std::ifstream file(preset_path, std::ios::binary);
   if (!file) return false;
   std::ostringstream buffer;
   buffer << file.rdbuf();
   return parse_preset_settings(buffer.str(), prefs);
}

bool write_preset_settings_to_file(const std::filesystem::path &preset_path, const Prefs &prefs)
{
   std::string existing;
   {
      std::ifstream in(preset_path, std::ios::binary);
      if (in) {
         std::ostringstream buffer;
         buffer << in.rdbuf();
         existing = buffer.str();
      }
   }
   std::string body = strip_preset_settings_section(existing);
   body += serialize_preset_settings(prefs);

   std::ofstream out(preset_path, std::ios::binary | std::ios::trunc);
   if (!out) return false;
   out.write(body.data(), static_cast<std::streamsize>(body.size()));
   return out.good();
}

}

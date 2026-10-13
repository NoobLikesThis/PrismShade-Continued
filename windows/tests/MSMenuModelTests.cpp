#include "../addon/MSMenuModel.h"
#include "../addon/MSMenuPrefs.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>

using namespace prismshade::menu;

static void require(bool value, const char *message)
{
   if (!value) { std::cerr << message << "\n"; std::exit(1); }
}

static TechniqueEntry technique(std::uint64_t id, bool enabled)
{
   TechniqueEntry entry;
   entry.id = id;
   entry.enabled = enabled;
   return entry;
}

static void test_effect_list()
{
   EffectList list;
   std::vector<std::uint64_t> shown = list.update("look.ini", {technique(1, true), technique(2, false), technique(3, true)});
   require(shown == std::vector<std::uint64_t>({1, 3}), "only the preset's enabled techniques are listed");

   EffectList keeps;
   keeps.update("look.ini", {technique(1, true), technique(2, true)});
   std::vector<std::uint64_t> after_turning_off = keeps.update("look.ini", {technique(1, false), technique(2, true)});
   require(after_turning_off == std::vector<std::uint64_t>({1, 2}), "a technique turned off stays listed so it can come back");
   std::vector<std::uint64_t> other_preset = keeps.update("other.ini", {technique(1, false), technique(2, true)});
   require(other_preset == std::vector<std::uint64_t>({2}), "another preset lists only what it turns on");

   EffectList adds;
   adds.update("look.ini", {technique(1, true), technique(2, false)});
   require(adds.update("look.ini", {technique(1, true), technique(2, true)}) == std::vector<std::uint64_t>({1, 2}),
      "a technique turned on joins the list");

   EffectList order;
   order.update("look.ini", {technique(1, true), technique(2, true)});
   require(order.update("look.ini", {technique(2, true), technique(1, true)}) == std::vector<std::uint64_t>({2, 1}),
      "the list follows the techniques' render order");

   EffectList skips;
   TechniqueEntry forced = technique(2, true);
   forced.listable = false;
   require(skips.update("look.ini", {technique(1, true), forced}) == std::vector<std::uint64_t>({1}),
      "hidden and self-enabling techniques are never listed");

   EffectList forgets;
   forgets.update("look.ini", {technique(1, true), technique(2, true)});
   require(forgets.update("look.ini", {technique(2, true)}) == std::vector<std::uint64_t>({2}),
      "a technique no longer loaded is not listed");
}

static void test_notices()
{
   EmptyState listed;
   listed.technique_count = 3;
   listed.listed_count = 2;
   require(empty_notice(listed).empty(), "a filled list draws no notice");

   EmptyState none;
   require(empty_notice(none).find("no effects") != std::string::npos, "no techniques says where effects come from");

   EmptyState unused;
   unused.technique_count = 12;
   require(empty_notice(unused).find("12 effects") != std::string::npos, "an unused preset counts the effects");
}

static void test_formats()
{
   require(float_format(1.0f, "") == "%.0f", "a step of one shows no decimals");
   require(float_format(0.1f, "") == "%.1f", "a step of a tenth shows one decimal");
   require(float_format(0.001f, "") == "%.3f", "the default step shows three decimals");
   require(float_format(0.5f, "%") == "%.1f%%", "a percent unit is escaped");
   require(escaped_units(" px") == " px", "plain units pass through");
}

static void test_widget_plans()
{
   UniformAnnotations slider;
   slider.ui_type = "slider";
   slider.ui_label = "Strength";
   slider.has_min = slider.has_max = slider.has_step = true;
   slider.min_float = 0.0f;
   slider.max_float = 2.0f;
   slider.step_float = 0.01f;
   WidgetPlan plan = plan_widget(BaseType::floating, 1, 1, "fStrength", slider, true);
   require(plan.kind == WidgetKind::slider && plan.label == "Strength" && plan.format == "%.2f", "a float slider keeps its label, range and precision");
   require(plan.max_float == 2.0f && plan.step_float == 0.01f, "slider limits come from the annotations");

   UniformAnnotations unlabeled;
   plan = plan_widget(BaseType::floating, 1, 1, "fRaw", unlabeled, true);
   require(plan.kind == WidgetKind::input && plan.label == "fRaw", "no ui_type and no label draws a number box named after the uniform");
   require(plan.min_float == std::numeric_limits<float>::lowest(), "an input without limits is unbounded");

   UniformAnnotations drag;
   drag.ui_type = "drag";
   drag.has_min = drag.has_max = true;
   drag.min_float = 0.0f;
   drag.max_float = 1.0f;
   require(plan_widget(BaseType::floating, 1, 1, "f", drag, true).kind == WidgetKind::slider, "a ranged drag becomes a slider with the preference on");
   require(plan_widget(BaseType::floating, 1, 1, "f", drag, false).kind == WidgetKind::drag_without_step, "a ranged drag without a step stays a plain drag with the preference off");
   drag.has_step = true;
   drag.step_float = 0.05f;
   require(plan_widget(BaseType::floating, 1, 1, "f", drag, false).kind == WidgetKind::drag, "a drag with a step gets step buttons");

   UniformAnnotations color;
   color.ui_type = "color";
   require(plan_widget(BaseType::floating, 3, 1, "c", color, true).kind == WidgetKind::color_rgb, "a float3 color edits as RGB");
   require(plan_widget(BaseType::floating, 4, 1, "c", color, true).kind == WidgetKind::color_rgba, "a float4 color edits as RGBA");
   require(plan_widget(BaseType::floating, 1, 1, "c", color, true).kind == WidgetKind::color_alpha, "a float color edits as an alpha slider");

   UniformAnnotations combo;
   combo.ui_type = "combo";
   combo.ui_items = "Off\0On\0";
   require(plan_widget(BaseType::signed_integer, 1, 1, "i", combo, true).kind == WidgetKind::combo, "an int combo lists its items");
   require(plan_widget(BaseType::boolean, 1, 1, "b", combo, true).kind == WidgetKind::bool_combo, "a bool combo is the two-state combo");

   UniformAnnotations radio;
   radio.ui_type = "radio";
   require(plan_widget(BaseType::unsigned_integer, 1, 1, "u", radio, true).kind == WidgetKind::radio, "a radio list is a radio list");

   UniformAnnotations button;
   button.ui_type = "button";
   require(plan_widget(BaseType::boolean, 1, 1, "b", button, true).kind == WidgetKind::button, "a bool button is a button");

   UniformAnnotations plain;
   require(plan_widget(BaseType::boolean, 1, 1, "b", plain, true).kind == WidgetKind::checkbox_list, "a plain bool is a checkbox");
   plan = plan_widget(BaseType::signed_integer, 1, 1, "i", plain, true);
   require(plan.kind == WidgetKind::input && plan.format == "%d" && plan.min_int == std::numeric_limits<std::int32_t>::min(), "a plain int is an unbounded number box");
   require(plan_widget(BaseType::floating, 3, 3, "m", plain, true).kind == WidgetKind::matrix_input, "a matrix edits row by row");
   require(plan_widget(BaseType::floating, 7, 1, "v", plain, true).rows == 4, "rows are capped at four");
}

static void test_filter()
{
   require(matches_filter("Ambient Occlusion", "MXAO.fx", ""), "an empty filter matches everything");
   require(matches_filter("Ambient Occlusion", "MXAO.fx", "occl"), "the label matches without regard to case");
   require(matches_filter("Ambient Occlusion", "MXAO.fx", "mxao"), "the effect file matches too");
   require(!matches_filter("Ambient Occlusion", "MXAO.fx", "bloom"), "an unrelated filter does not match");
}

static void test_prefs()
{
   Prefs defaults;
   require(parse_prefs("").scale == 1.0f && parse_prefs("").drag_as_slider, "an empty file keeps the defaults");

   Prefs edited;
   edited.accent[0] = 1.0f;
   // Bytes in the file, so a component must be one of their 256 values.
   edited.accent[1] = 128.0f / 255.0f;
   edited.accent[2] = 0.0f;
   edited.accent_enabled = true;
   edited.tone = Tone::midnight;
   edited.window_opacity = 0.5f;
   edited.scale = 1.25f;
   edited.drag_as_slider = false;
   edited.simple_view = false;
   edited.width = 540.0f;
   Prefs round_trip = parse_prefs(serialize_prefs(edited));
   require(same_prefs(round_trip, edited), "every preference survives a round trip");
   require(!same_prefs(round_trip, defaults), "edited preferences differ from the defaults");
   require(round_trip.accent[0] == 1.0f && round_trip.accent[2] == 0.0f, "the accent survives a round trip");

   Prefs clamped = parse_prefs("[Interface]\nscale=9\naccent=300,-4,12\nopacity=0\ntone=7\nwidth=-5\nunknown=1\n");
   require(clamped.scale == kMaxScale, "an out-of-range scale is clamped");
   require(clamped.accent[0] == 1.0f && clamped.accent[1] == 0.0f, "accent bytes are clamped");
   require(clamped.window_opacity == kMinOpacity, "opacity never drops below the floor");
   require(clamped.tone == Tone::charcoal, "an unknown tone keeps the default");
   require(clamped.width == 0.0f, "a negative width reads as the default width");

   Prefs older = parse_prefs("[Interface]\naccent=10,20,30\nscale=1.5\n");
   require(!older.accent_enabled && older.simple_view && older.tone == Tone::charcoal, "a file from before these keys keeps their defaults");

   Prefs other_section = parse_prefs("[Other]\nscale=1.5\n");
   require(other_section.scale == 1.0f, "keys outside the interface section are ignored");

   Prefs garbage = parse_prefs("[Interface]\nscale=abc\ndrag_as_slider=x\n");
   require(garbage.scale == 1.0f && garbage.drag_as_slider, "unparsable values keep the defaults");

   std::filesystem::path file = std::filesystem::temp_directory_path() / "prismshade-menu-prefs-test.ini";
   require(save_prefs(file, edited), "preferences save to a file");
   Prefs loaded;
   require(load_prefs(file, loaded) && loaded.scale == 1.25f, "preferences load from the file");
   std::filesystem::remove(file);
   require(!load_prefs(file, loaded), "a missing file reports failure");
}

static void test_preset_files()
{
   std::filesystem::path folder = std::filesystem::temp_directory_path() / "prismshade-menu-presets-test";
   std::filesystem::remove_all(folder);
   std::filesystem::create_directories(folder);
   std::ofstream(folder / "b-look.ini") << "[x]\n";
   std::ofstream(folder / "A-look.ini") << "[x]\n";
   std::ofstream(folder / "notes.txt") << "no\n";

   std::vector<std::filesystem::path> files = preset_files(folder);
   require(files.size() == 2, "only .ini files are presets");
   require(files[0].filename() == "A-look.ini" && files[1].filename() == "b-look.ini", "presets sort by name without regard to case");
   std::filesystem::remove_all(folder);
   require(preset_files(folder).empty(), "a missing folder lists nothing");
}

// A getter with the copy contract of ReShade's runtime_api.cpp at the pinned
// revision: no buffer reports length plus terminator; a buffer receives
// string::copy's count, without it; absent text reports zero and false.
static auto reshade_getter(const std::string &text, bool present)
{
   return [text, present](char *buffer, std::size_t *size) {
      if (!present) {
         *size = 0;
         return false;
      }

      if (buffer == nullptr) {
         *size = text.size() + 1;
      } else if (*size != 0) {
         *size = text.copy(buffer, *size - 1);
         buffer[*size] = '\0';
      }

      return true;
   };
}

static void test_reshade_strings()
{
   require(read_reshade_string(reshade_getter("Deband", true)) == "Deband", "a short name keeps its last character");
   require(read_reshade_string(reshade_getter("HDR", true)) == "HDR", "a three-character name is whole");
   require(read_reshade_string(reshade_getter("", true)).empty(), "an empty name reads as empty");
   require(read_reshade_string(reshade_getter("ui_label", false)).empty(), "a missing annotation reads as empty");

   std::string exact(511, 'x');
   require(read_reshade_string(reshade_getter(exact, true)) == exact, "a name that fills the buffer is whole");

   std::string longer(700, 'y');
   require(read_reshade_string(reshade_getter(longer, true)) == longer, "a name longer than the buffer is whole");
}

static void test_key_chords()
{
   KeyChord chord;
   require(parse_key_chord("36,0,0,0", chord) && chord.key == 36 && !chord.ctrl && !chord.shift && !chord.alt,
      "the file form parses");
   require(key_chord_label(chord) == "Home", "Home is named");
   require(parse_key_chord(std::string("192\0" "1\0" "0\0" "1\0", 10), chord) && chord.key == 192 && chord.ctrl && !chord.shift && chord.alt,
      "the NUL-separated form the add-on API hands over parses");
   require(key_chord_label(chord) == "Ctrl+Alt+` (backtick)", "modifiers lead the key name, and the backtick is named");
   require(parse_key_chord("120", chord) && chord.key == 120 && key_chord_label(chord) == "F9", "a lone code is a key");
   require(!parse_key_chord("", chord), "an empty value is not a key");
   require(!parse_key_chord("0,0,0,0", chord), "an unset key is not a key");
   require(!parse_key_chord("Home,0,0,0", chord), "a name is not a code");
   require(key_name(65) == "A" && key_name(53) == "5" && key_name(100) == "Numpad 4" && key_name(123) == "F12", "characters, numpad and function keys are named");
   require(key_name(250) == "key 250", "an unknown code keeps its number");
}

static void test_engine_status()
{
   EngineSummary loading;
   require(engine_status(loading).light == EngineLight::loading, "no techniques yet reads as loading");

   EngineSummary off;
   off.technique_count = 36;
   off.effects_enabled = false;
   off.enabled_count = 3;
   require(engine_status(off).light == EngineLight::off && engine_status(off).label == "Effects off",
      "switched-off effects read as off whatever is enabled");

   EngineSummary one;
   one.technique_count = 36;
   one.enabled_count = 1;
   require(engine_status(one).detail == "1 effect on", "one effect is singular");

   EngineSummary several;
   several.technique_count = 36;
   several.enabled_count = 8;
   EngineStatus status = engine_status(several);
   require(status.light == EngineLight::on && status.label == "Engine on" && status.detail == "8 effects on",
      "several effects count in the detail");

   EngineSummary none;
   none.technique_count = 36;
   require(engine_status(none).detail == "No effects on", "loaded with nothing on says so");
}

static void test_depth_source()
{
   require(depth_source("none") == DepthSource::none, "the overlay's none reads as no depth");
   require(depth_source(nullptr) == DepthSource::unknown, "no variable leaves depth unknown");
   require(depth_source("") == DepthSource::unknown, "an empty variable leaves depth unknown");
   require(depth_source("hook") == DepthSource::unknown, "another path leaves depth unknown");
   require(depth_source("NONE") == DepthSource::unknown, "the value is matched exactly");
   require(!depth_notice(DepthSource::none).empty(), "no depth is explained");
   require(depth_notice(DepthSource::unknown).empty(), "unknown depth says nothing");
}

int main()
{
   test_effect_list();
   test_notices();
   test_formats();
   test_widget_plans();
   test_filter();
   test_prefs();
   test_preset_files();
   test_reshade_strings();
   test_key_chords();
   test_engine_status();
   test_depth_source();
   std::cout << "menu model: ok\n";
   return 0;
}

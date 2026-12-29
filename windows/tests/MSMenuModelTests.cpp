#include "../addon/MSEffectFiles.h"
#include "../addon/MSMenuModel.h"
#include "../addon/MSMenuPrefs.h"
#include "../addon/MSMenuGrain.h"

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
      "hidden helper techniques are never listed in the editable chain");

   EffectList forgets;
   forgets.update("look.ini", {technique(1, true), technique(2, true)});
   require(forgets.update("look.ini", {technique(2, true)}) == std::vector<std::uint64_t>({2}),
      "a technique no longer loaded is not listed");

   EffectList removes;
   removes.update("look.ini", {technique(1, true), technique(2, false), technique(3, true)});
   removes.update("look.ini", {technique(1, true), technique(2, true), technique(3, true)});
   removes.remove(2);
   require(removes.update("look.ini", {technique(1, true), technique(2, false), technique(3, true)})
              == std::vector<std::uint64_t>({1, 3}),
      "a removed technique, turned off, leaves the list");
   require(removes.update("look.ini", {technique(1, true), technique(2, true), technique(3, true)})
              == std::vector<std::uint64_t>({1, 2, 3}),
      "a removed technique turned on again comes back");

   EffectList restores;
   restores.update("look.ini", {technique(1, true), technique(2, true)});
   restores.remove(1);
   restores.restore(1);
   require(restores.update("look.ini", {technique(1, false), technique(2, true)}) == std::vector<std::uint64_t>({1, 2}),
      "a restored technique is listed again in render order, even while off");
}

static void test_effect_order()
{
   std::vector<std::uint64_t> order = {10, 20, 30, 40, 50};
   require(move_in_order(order, 20, 40) == std::vector<std::uint64_t>({10, 30, 40, 20, 50}),
      "moving down places the effect after the one it is dropped on");
   require(move_in_order(order, 40, 20) == std::vector<std::uint64_t>({10, 40, 20, 30, 50}),
      "moving up places the effect before the one it is dropped on");
   require(move_in_order(order, 10, 50) == std::vector<std::uint64_t>({20, 30, 40, 50, 10}), "an effect moves to the very end");
   require(move_in_order(order, 50, 10) == std::vector<std::uint64_t>({50, 10, 20, 30, 40}), "an effect moves to the very start");
   require(move_in_order(order, 30, 30) == order, "dropping an effect on itself changes nothing");
   require(move_in_order(order, 30, 99) == order && move_in_order(order, 99, 30) == order,
      "an effect that is not loaded changes nothing");

   std::vector<std::uint64_t> listed = {20, 40, 50};
   require(listed_neighbor(listed, 40, -1) == 20 && listed_neighbor(listed, 40, 1) == 50, "neighbors are the listed ones");
   require(listed_neighbor(listed, 20, -1) == 0 && listed_neighbor(listed, 50, 1) == 0, "the ends have no neighbor past them");
   require(listed_neighbor(listed, 30, 1) == 0, "an unlisted effect has no neighbor");
   require(move_in_order(order, 50, listed_neighbor(listed, 50, -1)) == std::vector<std::uint64_t>({10, 20, 30, 50, 40}),
      "moving up one place jumps over effects that are not listed");

   TechniqueEntry helper = technique(30, false);
   helper.listable = false;
   std::vector<TechniqueEntry> loaded = {technique(10, false), technique(20, true), helper, technique(40, true), technique(50, false)};
   require(all_effects_order({40, 20}, loaded) == std::vector<std::uint64_t>({40, 20, 10, 30, 50}),
      "the All view keeps the preset's effects first, then the rest in render order, helpers included");
   require(all_effects_order({40, 99}, loaded) == std::vector<std::uint64_t>({40, 10, 20, 30, 50}),
      "a listed effect that is no longer loaded is left out of the All view");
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
   auto bounds = fit_menu_window(1280.0f, 720.0f, 600.0f, 500.0f, 1100.0f, -10.0f);
   require(bounds.x == 680.0f && bounds.y == 0.0f, "dragging stays inside the game viewport");
   auto small = fit_menu_window(320.0f, 200.0f, 600.0f, 500.0f, 80.0f, 90.0f);
   require(small.width == 320.0f && small.height == 200.0f && small.x == 0.0f && small.y == 0.0f,
      "a smaller viewport keeps the menu reachable");
   Prefs invalid = parse_prefs("[Interface]\nwindow_x=nan\nwindow_y=inf\nheight=-20\n");
   require(invalid.window_x == Prefs().window_x && invalid.window_y == Prefs().window_y && invalid.height == 0.0f,
      "invalid saved geometry does not strand the window");
   auto grain = make_menu_grain();
   require(grain == make_menu_grain(), "grain is stable instead of flickering between frames");
   std::uint64_t sum = 0;
   for (std::uint32_t pixel : grain) {
      require((pixel >> 24) == 255, "grain texels have defined opaque alpha");
      sum += pixel & 255;
   }
   require(sum / grain.size() > 110 && sum / grain.size() < 145, "grain has balanced luminance");
   Prefs defaults;
   require(defaults.tone == Tone::charcoal, "Material defaults to the shared dark scheme");
   require(parse_prefs("[Interface]\ntone=0\n").tone == Tone::charcoal, "saved charcoal remains dark");
   require(parse_prefs("[Interface]\ntone=1\n").tone == Tone::midnight, "saved midnight retains its value");
   require(parse_prefs("[Interface]\ntone=2\n").tone == Tone::black, "saved black retains its value");
   require(parse_prefs("[Interface]\ntone=3\n").tone == Tone::light, "the appended light theme can be loaded");
   require(parse_prefs(serialize_prefs(defaults)).tone == Tone::charcoal, "the Material default survives a round trip");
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
   edited.compact_rows = true;
   edited.simple_view = false;
   edited.width = 540.0f;
   edited.height = 620.0f;
   edited.window_x = 320.0f;
   edited.window_y = 180.0f;
   edited.rounding = 1.5f;
   edited.grain_strength = 0.37f;
   edited.animations_enabled = false;
   edited.keys[0] = KeyChord{192, false, false, false};
   edited.key_chosen[0] = true;
   edited.keys[1] = KeyChord{192, true, false, false};
   edited.key_chosen[1] = true;
   edited.key_chosen[3] = true;
   edited.open_mode = OpenMode::button;
   edited.launcher_x = 0.25f;
   edited.launcher_y = 0.75f;
   edited.fps_counter = true;
   edited.fps_corner = ScreenCorner::top_right;
   edited.over_ui = true;
   edited.frame_limit = FrameLimit::custom;
   edited.frame_rate_limit = 90;
   Prefs round_trip = parse_prefs(serialize_prefs(edited));
   require(!defaults.over_ui, "under-UI grading is the base mode");
   require(round_trip.over_ui, "the over-UI choice survives a round trip");
   require(parse_prefs("[Interface]\nover_ui=0\n").over_ui == false
              && !parse_prefs(serialize_prefs(defaults)).over_ui,
          "over_ui=0 reads as under-UI and the default serializes as under-UI");
   Prefs older_without_over_ui = parse_prefs("[Interface]\npass_order_log=0\n");
   require(!older_without_over_ui.over_ui, "a file saved before over_ui keeps the under-UI base");
   require(!same_prefs(round_trip, defaults) && same_prefs(round_trip, edited) && same_prefs(defaults, Prefs()),
          "under-UI is part of the changed-preference check");
   require(round_trip.open_mode == OpenMode::button && round_trip.launcher_x == 0.25f && round_trip.launcher_y == 0.75f,
      "the open mode and the button's place survive a round trip");
   require(round_trip.fps_counter && round_trip.fps_corner == ScreenCorner::top_right && round_trip.frame_limit == FrameLimit::custom
              && round_trip.frame_rate_limit == 90,
      "the frame-rate readout and the overlay's limit survive a round trip");
   Prefs limits = parse_prefs("[Interface]\nframe_rate_limit=5000\nframe_limit=9\nfps_corner=-1\n");
   require(limits.frame_rate_limit == kMaxFrameRateLimit && limits.frame_limit == FrameLimit::display
              && limits.fps_corner == ScreenCorner::bottom_left,
      "an out-of-range limit is clamped and unknown choices keep their defaults");
   require(same_prefs(round_trip, edited), "every preference survives a round trip");
   require(round_trip.rounding == 1.5f, "the corner roundness survives a round trip");
   require(round_trip.compact_rows, "the compact rows choice survives a round trip");

   require(round_trip.key_chosen[1] && round_trip.keys[1].ctrl && round_trip.keys[1].key == 192, "a chosen shortcut survives a round trip");
   require(round_trip.key_chosen[3] && round_trip.keys[3].key == 0, "a cleared shortcut stays cleared");
   require(!round_trip.key_chosen[2], "a shortcut never chosen stays unchosen");
   require(serialize_prefs(Prefs()).find("[Keys]") == std::string::npos, "no chosen shortcut writes no Keys section");
   require(!same_prefs(round_trip, defaults), "edited preferences differ from the defaults");
   require(round_trip.accent[0] == 1.0f && round_trip.accent[2] == 0.0f, "the accent survives a round trip");

   Prefs grain_limits = parse_prefs("[Interface]\ngrain_strength=4\nanimations_enabled=0\n");
   require(grain_limits.grain_strength == 1.0f && !grain_limits.animations_enabled,
      "grain is clamped and motion can be disabled");
   Prefs clamped = parse_prefs("[Interface]\nscale=9\naccent=300,-4,12\nopacity=0\ntone=7\nwidth=-5\nrounding=9\nunknown=1\n[Keys]\nKeyOverlay=Home\nKeyUnknown=36,0,0,0\n");
   require(clamped.scale == kMaxScale, "an out-of-range scale is clamped");
   require(clamped.rounding == kMaxRounding, "an out-of-range roundness is clamped");
   Prefs square = parse_prefs("[Interface]\nrounding=0\n");
   require(square.rounding == kMinRounding && square.rounding >= 0.5f, "an old square-corner file loads rounded");
   require(!clamped.key_chosen[0], "an unreadable shortcut is ignored");
   require(clamped.accent[0] == 1.0f && clamped.accent[1] == 0.0f, "accent bytes are clamped");
   require(clamped.window_opacity == kMinOpacity, "opacity never drops below the floor");
   require(clamped.tone == defaults.tone, "an unknown tone keeps the default");
   require(clamped.width == 0.0f, "a negative width reads as the default width");

   Prefs legacy = parse_prefs("[Keys]\nKeyOverlayInput=9,0,0,0\n");
   require(legacy.key_chosen[0] && legacy.keys[0].key == 9, "an earlier build's input switch becomes the overlay key");
   Prefs both = parse_prefs("[Keys]\nKeyOverlayInput=9,0,0,0\nKeyOverlay=192,0,0,0\n");
   require(both.keys[0].key == 192, "a chosen overlay key wins over the earlier input switch");
   Prefs default_mode = parse_prefs("[Interface]\nopen_mode=5\nlauncher_x=-3\nlauncher_y=7\n");
   require(default_mode.open_mode == OpenMode::keybind && default_mode.launcher_x == -1.0f && default_mode.launcher_y == 1.0f,
      "an unknown mode keeps the key, and the button's place is clamped");

   Prefs older = parse_prefs("[Interface]\naccent=10,20,30\nscale=1.5\n");
   require(older.accent_enabled == defaults.accent_enabled && older.simple_view && older.tone == defaults.tone, "a file from before these keys keeps their defaults");

   Prefs other_section = parse_prefs("[Other]\nscale=1.5\n");
   require(other_section.scale == 1.0f, "keys outside the interface section are ignored");

   Prefs garbage = parse_prefs("[Interface]\nscale=abc\ndrag_as_slider=x\n");
   require(garbage.scale == 1.0f && garbage.drag_as_slider, "unparsable values keep the defaults");

   std::filesystem::path file = std::filesystem::temp_directory_path() / "prismshade-menu-prefs-test.ini";
   edited.framegen_enabled = false;
   edited.framegen_multiplier = 4;
   edited.framegen_under_ui = false;
   edited.upscale_mode = 2;
   edited.raytracing_enabled = true;
   edited.raytracing_world_cache = false;
   edited.neural_enabled = true;
   edited.neural_backend = 2;
   edited.neural_quality = 0;
   edited.neural_style = 1;
   edited.neural_stage = 1;
   edited.neural_foveated = true;
   edited.neural_working_scale = 0.50f;
   edited.neural_intensity = 1.25f;
   edited.neural_hdr_expansion = 1.50f;
   require(save_prefs(file, edited), "preferences save to a file");
   Prefs loaded;
   require(load_prefs(file, loaded) && loaded.scale == 1.25f
              && !loaded.framegen_enabled && loaded.framegen_multiplier == 4 && !loaded.framegen_under_ui
              && loaded.upscale_mode == 2 && loaded.raytracing_enabled && !loaded.raytracing_world_cache
              && loaded.neural_enabled && loaded.neural_backend == 2 && loaded.neural_quality == 0
              && loaded.neural_style == 1 && loaded.neural_stage == 1 && loaded.neural_foveated
              && loaded.neural_working_scale == 0.50f && loaded.neural_intensity == 1.25f
              && loaded.neural_hdr_expansion == 1.50f,
           "preferences (including DLSS, FrameGen, Ray Tracing, and Neural Rendering) load from the file");
   std::filesystem::remove(file);
   require(!load_prefs(file, loaded), "a missing file reports failure");
}

static void test_recording_effect_prefs()
{
   Prefs original;
   original.steady_effects = true;
   original.real_depth = true;
   original.follow_game_camera = true;
   original.over_ui = true;
   const EffectPrefs snapshot = effect_prefs(original);
   require(snapshot.steady_effects && snapshot.real_depth && snapshot.follow_game_camera,
      "a recording snapshot keeps all three effect toggles");

   const EffectPrefs paused = effective_effect_prefs(original, true);
   require(!paused.steady_effects && !paused.real_depth && !paused.follow_game_camera,
      "recording pauses steady effects, real distances and follow game camera");
   require(original.steady_effects && original.real_depth && original.follow_game_camera,
      "pausing while recording leaves the saved preferences untouched");
   require(effective_effect_prefs(Prefs(), true).follow_game_camera == false,
      "follow game camera pauses while recording even when it defaults on");
   require(effective_effect_prefs(Prefs(), false).follow_game_camera,
      "follow game camera defaults back on when not recording");

   std::filesystem::path file = std::filesystem::temp_directory_path() / "prismshade-recording-prefs-test.ini";
   require(save_prefs(file, original), "recording start saves the user's preferences");
   Prefs loaded;
   require(load_prefs(file, loaded) && loaded.steady_effects && loaded.real_depth && loaded.follow_game_camera,
      "the saved file keeps the user's effect toggles during a take");
   std::filesystem::remove(file);

   Prefs changed = original;
   changed.steady_effects = false;
   changed.real_depth = false;
   changed.follow_game_camera = false;
   changed.over_ui = false;
   set_effect_prefs(changed, snapshot);
   require(same_effect_prefs(effect_prefs(changed), snapshot) && changed.over_ui == false,
      "stopping restores only the three effect toggles from the snapshot");
   const EffectPrefs restored = effective_effect_prefs(changed, false);
   require(restored.steady_effects && restored.real_depth && restored.follow_game_camera,
      "the effect path sees the restored toggles after recording stops");
}

static void test_preset_files()
{
   std::filesystem::path folder = std::filesystem::temp_directory_path() / L"prismshade-menu-presets-test";
   std::filesystem::remove_all(folder);
   std::filesystem::create_directories(folder);
   std::ofstream(folder / L"b-look.ini") << "[x]\n";
   std::ofstream(folder / L"A-look.ini") << "[x]\n";
   std::ofstream(folder / L"Upper.INI") << "[x]\n";
   std::ofstream(folder / L"caf\u00E9-\u0442\u0435\u0441\u0442.INI") << "[x]\n";
   std::ofstream(folder / L"notes.txt") << "no\n";

   std::vector<std::filesystem::path> files = preset_files(folder);
   require(files.size() == 4, "all .ini/.INI files including non-ASCII names are listed as presets");
   require(files[0].filename() == L"A-look.ini" && files[1].filename() == L"b-look.ini",
      "presets sort by name without regard to case");
   require(files[2].filename() == L"caf\u00E9-\u0442\u0435\u0441\u0442.INI" && files[3].filename() == L"Upper.INI",
      "uppercase .INI and non-ASCII preset names sort cleanly without throwing");
   std::filesystem::remove_all(folder);
   require(preset_files(folder).empty(), "a missing folder lists nothing");
}

static void test_preset_recognition()
{
   require(looks_like_preset("Techniques=MXAO@qUINT_mxao.fx\nTechniqueSorting=MXAO@qUINT_mxao.fx\n"), "a saved preset is recognized");
   require(looks_like_preset("\xEF\xBB\xBFTechniques=\r\n"), "a byte order mark and an empty technique list are fine");
   require(looks_like_preset("[Sepia.fx]\nTint=1.0,0.9,0.8\n"), "an effect section alone is a preset");
   require(looks_like_preset("  techniquesorting = A@B.fx\n"), "keys match without regard to case or spacing");
   require(!looks_like_preset("[GENERAL]\nPresetPath=.\\look.ini\n[INPUT]\nKeyOverlay=36,0,0,0\n"), "PrismShadeEngine.ini is not a preset");
   require(!looks_like_preset("[Interface]\nscale=1.25\n"), "PrismShade.ini is not a preset");
   require(!looks_like_preset("[OVERLAY]\nTechniques=x\n"), "a Techniques key inside another section does not count");
   require(!looks_like_preset(""), "an empty file is not a preset");
}

static void test_preset_import()
{
   std::filesystem::path root = std::filesystem::temp_directory_path() / "prismshade-menu-import-test";
   std::filesystem::path presets = root / "presets";
   std::filesystem::path downloads = root / "downloads";
   std::filesystem::remove_all(root);
   std::filesystem::create_directories(presets);
   std::filesystem::create_directories(downloads);

   const std::string look = "Techniques=Tint@Sepia.fx\n[Sepia.fx]\nStrength=0.58\n";
   const std::string other = "Techniques=Border@Border.fx\n";
   std::ofstream(downloads / "Look.ini", std::ios::binary) << look;
   std::ofstream(downloads / "Legacy.txt", std::ios::binary) << other;
   std::ofstream(downloads / "PrismShadeEngine.ini", std::ios::binary) << "[GENERAL]\nPresetPath=.\\Look.ini\n";

   std::string contents;
   require(read_preset(downloads / "Look.ini", contents) == PresetCheck::ok && contents == look, "a preset reads whole");
   require(read_preset(downloads / "PrismShadeEngine.ini", contents) == PresetCheck::not_a_preset, "PrismShadeEngine.ini is refused");
   require(read_preset(downloads / "missing.ini", contents) == PresetCheck::unreadable, "a missing file is unreadable");

   ImportTarget fresh = import_target(presets, downloads / "Look.ini", look);
   require(fresh.path == presets / "Look.ini" && !fresh.already_present, "a new preset keeps its name");

   ImportTarget renamed = import_target(presets, downloads / "Legacy.txt", other);
   require(renamed.path == presets / "Legacy.ini", "a .txt preset is copied with the .ini extension the picker lists");

   std::ofstream(presets / "Look.ini", std::ios::binary) << look;
   ImportTarget again = import_target(presets, downloads / "Look.ini", look);
   require(again.path == presets / "Look.ini" && again.already_present, "importing the same preset twice reuses the copy");

   ImportTarget in_place = import_target(presets, presets / "Look.ini", look);
   require(in_place.path == presets / "Look.ini" && in_place.already_present, "a preset already in the folder is not copied");

   const std::string changed = "Techniques=Tint@Sepia.fx\n[Sepia.fx]\nStrength=0.90\n";
   ImportTarget clash = import_target(presets, downloads / "Look.ini", changed);
   require(clash.path == presets / "Look (2).ini" && !clash.already_present, "a different preset with a taken name gets a numbered name");

   std::ofstream(presets / "Look (2).ini", std::ios::binary) << other;
   require(import_target(presets, downloads / "Look.ini", changed).path == presets / "Look (3).ini", "numbering skips every taken name");

   std::filesystem::remove_all(root);
}

// A getter with the copy contract of PrismShade's runtime_api.cpp at the pinned
// revision: no buffer reports length plus terminator; a buffer receives
// string::copy's count, without it; absent text reports zero and false.
static auto prism_getter(const std::string &text, bool present)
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

static void test_prism_strings()
{
   require(read_host_string(prism_getter("Deband", true)) == "Deband", "a short name keeps its last character");
   require(read_host_string(prism_getter("HDR", true)) == "HDR", "a three-character name is whole");
   require(read_host_string(prism_getter("", true)).empty(), "an empty name reads as empty");
   require(read_host_string(prism_getter("ui_label", false)).empty(), "a missing annotation reads as empty");

   std::string exact(511, 'x');
   require(read_host_string(prism_getter(exact, true)) == exact, "a name that fills the buffer is whole");

   std::string longer(700, 'y');
   require(read_host_string(prism_getter(longer, true)) == longer, "a name longer than the buffer is whole");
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

   KeyChord none;
   require(key_chord_label(none) == "Not set", "no key reads as not set");
   KeyChord ctrl_backtick;
   ctrl_backtick.key = 192;
   ctrl_backtick.ctrl = true;
   require(key_chord_value(ctrl_backtick) == "192,1,0,0" && key_chord_value(none) == "0,0,0,0", "chords write in PrismShade's file form");
   KeyChord round_trip;
   require(parse_key_chord(key_chord_value(ctrl_backtick), round_trip) && same_chord(round_trip, ctrl_backtick), "the file form reads back");
   KeyChord stray_modifier;
   stray_modifier.ctrl = true;
   require(same_chord(none, stray_modifier), "two unset shortcuts match whatever their modifiers");
   KeyChord plain_backtick{192, false, false, false};
   require(!same_chord(ctrl_backtick, plain_backtick), "modifiers tell chords apart");
}

static void test_keybinds()
{
   require(key_action_info(0).action == KeyAction::overlay && std::string(key_action_info(0).name) == "KeyOverlay", "the overlay key comes first");
   require(key_action_info(0).fallback.key == 0x77 && key_action_info(0).fallback.shift
      && !key_action_info(0).fallback.ctrl, "the overlay key falls back to Shift+F8");
   require(key_action_info(0).required && !key_action_info(1).required, "only the overlay key is required");
   require(kKeyActionCount == 6 && key_action_info(5).action == KeyAction::screenshot, "one overlay key, no separate input switch");

   KeyChord home{36, false, false, false};
   KeyChord backtick{192, false, false, false};
   KeyChord f9{120, false, false, false};
   require(key_sync(backtick, home, backtick) == KeySync::in_step, "a configuration holding the choice is in step");
   require(key_sync(home, home, backtick) == KeySync::rewrite, "PrismShade's save of the loaded chord is written over");
   require(key_sync(f9, home, backtick) == KeySync::adopt, "a chord chosen on PrismShade's own page is adopted");

   require(capturable_key(65) && capturable_key(192) && capturable_key(123) && capturable_key(36), "letters, symbols, function keys and Home are shortcuts");
   require(!capturable_key(1) && !capturable_key(2) && !capturable_key(4), "mouse buttons are not shortcuts");
   require(!capturable_key(16) && !capturable_key(17) && !capturable_key(18) && !capturable_key(162) && !capturable_key(91), "modifiers alone are not shortcuts");
   require(!capturable_key(27) && !capturable_key(8), "Escape cancels and Backspace clears");

   KeyChord chords[3] = {backtick, f9, backtick};
   require(key_conflict(chords, 3, 0) == 2 && key_conflict(chords, 3, 1) == -1, "a chord used twice is reported");
   KeyChord unset[2] = {KeyChord(), KeyChord()};
   require(key_conflict(unset, 2, 0) == -1, "unset shortcuts never conflict");

   KeyChord ctrl_shift_tab{9, true, true, false};
   require(overlay_input_chord(ctrl_shift_tab) == (9u | (0x6u << 16)), "the overlay message packs the key and the hotkey flags");
   require(overlay_input_chord(backtick) == 192u && overlay_input_chord(KeyChord()) == 0u, "no modifiers packs the key alone, no key packs zero");
   KeyChord alt_f9{120, false, false, true};
   require(overlay_input_chord(alt_f9) >> 16 == 0x1u, "Alt is the hotkey's Alt flag");
}

static void test_corner_placement()
{
   float x = 0.0f;
   float y = 0.0f;
   corner_origin(ScreenCorner::bottom_left, 1920.0f, 1080.0f, 120.0f, 40.0f, 16.0f, 60.0f, 0.0f, x, y);
   require(x == 16.0f && y == 1024.0f, "bottom left sits a margin in from both edges");
   corner_origin(ScreenCorner::top_right, 1920.0f, 1080.0f, 120.0f, 40.0f, 16.0f, 60.0f, 0.0f, x, y);
   require(x == 1784.0f && y == 76.0f, "a top corner clears the game's top bar");
   corner_origin(ScreenCorner::top_left, 1920.0f, 1080.0f, 120.0f, 40.0f, 16.0f, 60.0f, 600.0f, x, y);
   require(x == 616.0f, "a left corner clears the open menu");
   corner_origin(ScreenCorner::top_left, 100.0f, 50.0f, 120.0f, 40.0f, 16.0f, 60.0f, 600.0f, x, y);
   require(x == 0.0f && y == 10.0f, "a readout larger than the room left stays on screen");
}

static void test_rate_meter()
{
   RateMeter meter;
   require(meter.rate() < 0.0, "no samples, no rate");

   std::uint64_t frames = 0;

   for (int frame = 0; frame <= 288; frame++) {
      meter.sample(static_cast<double>(frame) / 144.0, frames++);
   }

   require(meter.rate() > 143.0 && meter.rate() < 145.0, "144 frames a second read as 144");
   require(meter.history().size() == 4 && meter.history().back() > 143.0f, "a reading joins the history every half second");

   for (int frame = 289; frame <= 289 + 60; frame++) {
      meter.sample(2.0 + static_cast<double>(frame - 288) / 60.0, frames);
      frames += (frame % 2 == 0) ? 1 : 0;
   }

   require(meter.rate() > 29.0 && meter.rate() < 31.5, "the rate follows a drop within a second");

   RateMeter short_span;
   short_span.sample(0.0, 0);
   short_span.sample(0.1, 14);
   require(short_span.rate() < 0.0, "a tenth of a second is too short to call a rate");

   RateMeter history;

   for (int step = 0; step < 200; step++) {
      history.sample(static_cast<double>(step) * 0.5, static_cast<std::uint64_t>(step) * 30);
   }

   require(history.history().size() == RateMeter::kHistoryLength, "the history keeps the last thirty seconds");
}

static void test_gpu_load()
{
   const std::string adapter = gpu_adapter_name(0, 0xD1A2);
   require(adapter == "luid_0x00000000_0x0000D1A2", "adapter names follow the counter instances");

   std::vector<GpuEngineReading> readings = {
      {"pid_100_luid_0x00000000_0x0000D1A2_phys_0_eng_0_engtype_3D", 40.0},
      {"pid_200_luid_0x00000000_0x0000D1A2_phys_0_eng_0_engtype_3D", 15.0},
      {"pid_100_luid_0x00000000_0x0000D1A2_phys_0_eng_3_engtype_VideoDecode", 70.0},
      {"pid_300_luid_0x00000000_0x0000d1a2_phys_0_eng_0_engtype_3D", 10.0},
      {"pid_100_luid_0x00000000_0x00001111_phys_0_eng_0_engtype_3D", 99.0},
      {"not_a_process", 50.0},
   };

   GpuLoad load = gpu_load(readings, 100, 200, adapter);
   require(load.total == 70.0, "the GPU's load is its busiest engine");
   require(load.game == 70.0 && load.overlay == 15.0, "a process's load is its own busiest engine");

   GpuLoad all = gpu_load(readings, 100, 200, "");
   require(all.total == 99.0, "no adapter filter takes every adapter's engines");

   std::vector<GpuEngineReading> crowded = {
      {"pid_1_luid_0x0_0x1_phys_0_eng_0_engtype_3D", 80.0}, {"pid_2_luid_0x0_0x1_phys_0_eng_0_engtype_3D", 60.0},
   };
   require(gpu_load(crowded, 1, 2, "").total == 100.0, "loads are capped at a hundred");
   require(gpu_load(crowded, 0, 2, "").game == 0.0, "no game process, no game load");

   std::vector<GpuEngineReading> memory = {
      {"luid_0x00000000_0x0000D1A2_phys_0", 3.0e9}, {"luid_0x00000000_0x00001111_phys_0", 1.0e9},
   };
   require(adapter_total(memory, adapter) == 3.0e9, "adapter memory counts only that adapter");
}

static void test_launcher_placement()
{
   require(launcher_position(-1.0f, 1000.0f, 200.0f, 20.0f) == 780.0f, "the default sits at the far edge, a margin in");
   require(launcher_position(0.0f, 1000.0f, 200.0f, 20.0f) == 0.0f && launcher_position(1.0f, 1000.0f, 200.0f, 20.0f) == 800.0f,
      "shares span the free space");
   require(launcher_position(0.5f, 1000.0f, 200.0f, 20.0f) == 400.0f, "a share places the button within it");
   require(launcher_share(400.0f, 1000.0f, 200.0f) == 0.5f, "a position reads back to its share");
   require(launcher_share(5000.0f, 1000.0f, 200.0f) == 1.0f && launcher_share(-50.0f, 1000.0f, 200.0f) == 0.0f, "shares are clamped");
   require(launcher_share(10.0f, 100.0f, 200.0f) == 0.0f && launcher_position(0.5f, 100.0f, 200.0f, 20.0f) == 0.0f,
      "a window narrower than the button pins it to the start");
}

static void test_folder_switch()
{
   require(cleaned_path_text("  \"C:\\Users\\Jr\\Presets\"  ") == "C:\\Users\\Jr\\Presets", "Explorer's quotes and spaces are dropped");
   require(cleaned_path_text("D:\\Looks") == "D:\\Looks", "a plain path stays as typed");

   std::filesystem::path root = std::filesystem::temp_directory_path() / "prismshade-menu-folder-test";
   std::filesystem::remove_all(root);
   std::filesystem::path kit = root / "kit";
   std::filesystem::path shared = root / "shared";
   std::filesystem::path empty = root / "empty";
   std::filesystem::create_directories(kit);
   std::filesystem::create_directories(shared);
   std::filesystem::create_directories(empty);
   std::ofstream(kit / "Look.ini") << "Techniques=Tint@Sepia.fx\n";
   std::ofstream(shared / "PrismShadeEngine.ini") << "[GENERAL]\nPresetPath=x\n";
   std::ofstream(shared / "Bright.ini") << "Techniques=HDR@HDR.fx\n";
   std::ofstream(shared / "Zoned.ini") << "Techniques=Border@Border.fx\n";

   FolderSwitch first = preset_for_folder(shared, kit / "Look.ini");
   require(first.preset == shared / "Bright.ini" && !first.copy_current, "the first preset by name loads, skipping PrismShadeEngine.ini");

   std::ofstream(shared / "Look.ini") << "Techniques=Tint@Sepia.fx\n";
   FolderSwitch same = preset_for_folder(shared, kit / "Look.ini");
   require(same.preset == shared / "Look.ini" && !same.copy_current, "a preset with the current name wins");

   FolderSwitch copy = preset_for_folder(empty, kit / "Look.ini");
   require(copy.preset == empty / "Look.ini" && copy.copy_current, "an empty folder gets a copy of the current preset");

   std::filesystem::remove_all(root);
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
   require(depth_source("waiting_scene") == DepthSource::waiting_scene, "waiting scene parses");
   require(depth_source("host_unavailable") == DepthSource::host_unavailable, "host unavailable parses");
   require(depth_source("shared_rejected") == DepthSource::shared_rejected, "shared rejected parses");
   require(depth_source("unsupported_format") == DepthSource::unsupported_format, "unsupported format parses");
   require(depth_source("stale") == DepthSource::stale, "stale parses");
   require(depth_source("target_missing") == DepthSource::target_missing, "target missing parses");
   require(!depth_notice(DepthSource::waiting_scene).empty(), "waiting scene is explained");
   require(!depth_notice(DepthSource::host_unavailable).empty(), "host unavailable is explained");
   require(!depth_notice(DepthSource::shared_rejected).empty(), "shared rejected is explained");
   require(!depth_notice(DepthSource::unsupported_format).empty(), "unsupported format is explained");
   require(!depth_notice(DepthSource::stale).empty(), "stale depth is explained");
   require(!depth_notice(DepthSource::target_missing).empty(), "missing target is explained");
   require(depth_notice(DepthSource::host_unavailable).find("administrator") != std::string::npos,
      "host unavailable tells the user to run as administrator");
   require(depth_notice(DepthSource::shared_rejected).find("same GPU") != std::string::npos,
      "shared rejected explains hybrid GPU mismatch");
   require(depth_notice(DepthSource::waiting_scene).find("3D place") != std::string::npos,
      "waiting scene tells the user to join a 3D place");
   require(depth_source(nullptr) == DepthSource::unknown, "no variable leaves depth unknown");
   require(depth_source("") == DepthSource::unknown, "an empty variable leaves depth unknown");
   require(depth_source("hook") == DepthSource::unknown, "another path leaves depth unknown");
   require(depth_source("NONE") == DepthSource::unknown, "the value is matched exactly");
   require(!depth_notice(DepthSource::none).empty(), "no depth is explained");
   require(!depth_notice(DepthSource::unknown).empty(), "unknown depth is explicit");
   require(depth_notice(DepthSource::candidate).find("reconstructed") != std::string::npos,
      "candidate depth is named as the outside reconstruction it is");
   require(depth_notice(DepthSource::preview).find("test pattern") != std::string::npos,
      "preview depth is identified as synthetic");
   require(depth_notice(DepthSource::validated).find("available") != std::string::npos,
      "future validated depth has a status");
   using prismshade::windows::overlay_depth_status;
   require(overlay_depth_status(true, false, true, false) == DepthSource::candidate, "streamed depth reaches the capture path");
   require(overlay_depth_status(false, true, false, false) == DepthSource::preview, "preview has synthetic depth");
   require(overlay_depth_status(false, false, true, false) == DepthSource::candidate, "fresh hook depth is only a candidate");
   require(overlay_depth_status(false, false, true, true) == DepthSource::validated, "a checked scene-depth grid is validated");
   require(overlay_depth_status(false, false, false, false) == DepthSource::none, "stale depth is unavailable");
   require(overlay_depth_status(true, false, false, false) == DepthSource::none, "stale capture depth is unavailable");
   using prismshade::windows::overlay_depth_detail;
   require(overlay_depth_detail(false, false, true, true, true, false, false, false, false, true)
         == DepthSource::target_missing, "missing Roblox target is named");
   require(overlay_depth_detail(false, true, true, true, true, false, false, false, false, true)
         == DepthSource::validated, "live shared depth is validated");
   require(overlay_depth_detail(false, true, false, false, true, false, false, false, false, true)
         == DepthSource::stale, "shared depth with no fresh frame is stale");
   require(overlay_depth_detail(false, true, false, false, false, true, false, false, false, true)
         == DepthSource::shared_rejected, "rejected shared depth is named");
   require(overlay_depth_detail(false, true, false, false, false, false, true, false, false, true)
         == DepthSource::unsupported_format, "unsupported depth format is named");
   require(overlay_depth_detail(false, true, false, false, false, false, false, false, true, true)
         == DepthSource::waiting_scene, "3D scene with no depth yet says waiting");
   require(overlay_depth_detail(false, true, false, false, false, false, false, false, false, true)
         == DepthSource::host_unavailable, "no shared surface after grace names the depth host");
   require(overlay_depth_detail(false, true, false, false, false, false, false, false, false, false)
         == DepthSource::waiting_scene, "early startup waits instead of blaming the host");
}

static void write_file(const std::filesystem::path &path, const char *text)
{
   std::filesystem::create_directories(path.parent_path());
   std::ofstream(path) << text;
}

static void test_search_folders()
{
   std::filesystem::path base = "/kit";
   static const char raw[] = ".\\prismshade-shaders\\Shaders\\**\0.\\prismshade-shaders\\Shaders\0extra, ";
   std::string listed(raw, sizeof(raw) - 1);
   std::vector<SearchFolder> folders = search_folders(listed, base);
   require(folders.size() == 2, "a folder listed twice is searched once");
   require(folders[0].folder == std::filesystem::path("/kit/prismshade-shaders/Shaders") && folders[0].recursive,
      "a path ending in ** is searched with every folder below it");
   require(folders[1].folder == std::filesystem::path("/kit/extra") && !folders[1].recursive, "commas separate paths too");
   require(searched("/kit/prismshade-shaders/Shaders/SweetFX/FXAA.fx", folders), "a pack folder below a ** path is searched");
   require(searched("/kit/extra/Look.fx", folders) && !searched("/kit/extra/deeper/Look.fx", folders),
      "a plain path is searched without the folders below it");
   require(!searched("/kit/Duplicate effects/prismshade-shaders/Shaders/FXAA.fx", folders), "a folder beside the shaders is not");
}

static void test_duplicate_effects()
{
   namespace fs = std::filesystem;
   fs::path base = fs::temp_directory_path() / "prismshade-menu-duplicates-test";
   fs::remove_all(base);
   fs::path shaders = base / "prismshade-shaders" / "Shaders";
   fs::path store = base / "Duplicate effects";

   write_file(shaders / "FXAA.fx", "loose copy");
   write_file(shaders / "SweetFX" / "FXAA.fx", "pack copy");
   write_file(shaders / "Bloom.fx", "newer loose copy");
   write_file(shaders / "Pack" / "Bloom.fx", "older pack copy");
   write_file(shaders / "Other" / "bloom.fx", "another effect to PrismShade");
   write_file(shaders / "Only.fx", "single");
   write_file(shaders / "Pack" / "Notes.txt", "not an effect");
   write_file(shaders / "Pack" / "Shout.FX", "not loaded either");

   fs::file_time_type now = fs::last_write_time(shaders / "FXAA.fx");
   fs::last_write_time(shaders / "SweetFX" / "FXAA.fx", now + std::chrono::seconds(1));
   fs::last_write_time(shaders / "Pack" / "Bloom.fx", now - std::chrono::hours(24));
   fs::last_write_time(shaders / "Bloom.fx", now);

   std::vector<SearchFolder> folders = search_folders("prismshade-shaders/Shaders/**", base);
   std::vector<EffectFile> files = find_effect_files(folders);
   require(files.size() == 6, "every .fx file in the folders is found, and nothing else");

   std::vector<DuplicateEffect> duplicates = duplicate_effects(files);
   require(duplicates.size() == 2, "file names found twice are duplicates, matched exactly as PrismShade matches them");
   require(duplicates[0].extra.size() == 1, "a name differing only in case is another effect");
   require(duplicates[0].keep == (shaders / "Bloom.fx").lexically_normal(), "the newer copy is kept");
   require(duplicates[1].keep == (shaders / "SweetFX" / "FXAA.fx").lexically_normal(),
      "of copies equally new, the one in its pack's folder is kept");
   require(duplicates[1].extra.size() == 1 && duplicates[1].extra[0] == (shaders / "FXAA.fx").lexically_normal(),
      "the loose copy is the extra one");

   FileMoves moved = set_aside(duplicates, base, store);
   require(moved.moved == 2 && moved.failed == 0, "both extra copies are moved");
   require(fs::exists(store / "prismshade-shaders" / "Shaders" / "FXAA.fx") && !fs::exists(shaders / "FXAA.fx"),
      "an extra copy keeps its place below the folder it moved to");
   require(set_aside_count(store) == 2, "every move is recorded");
   require(duplicate_effects(find_effect_files(folders)).empty(), "afterwards each file name loads once");

   FileMoves returned = put_back(store);
   require(returned.moved == 2 && returned.failed == 0, "put back returns both copies");
   require(fs::exists(shaders / "FXAA.fx") && fs::exists(shaders / "Pack" / "Bloom.fx"), "the copies are where they were");
   require(!fs::exists(store), "the emptied folder goes with them");

   set_aside(duplicate_effects(find_effect_files(folders)), base, store);
   write_file(shaders / "FXAA.fx", "a new file in the old place");
   FileMoves blocked = put_back(store);
   require(blocked.moved == 1 && blocked.failed == 1 && !blocked.error.empty(), "a copy whose place was taken stays set aside");
   require(set_aside_count(store) == 1, "the record keeps the copy that could not go back");

   fs::remove_all(base);
}

static void test_preset_full_settings()
{
   namespace fs = std::filesystem;
   fs::path path = fs::temp_directory_path() / "prismshade-full-preset-test.ini";
   fs::remove(path);

   // Plain FX-only preset returns false and leaves prefs untouched.
   write_file(path, "Techniques=SSR@qUINT_ssr.fx\n\n[qUINT_ssr.fx]\nSSR_INTENSITY=0.800000\n");
   require(!preset_file_has_settings(path), "plain FX preset has no PrismShade.Settings");
   Prefs loaded{};
   loaded.framegen_multiplier = 4;
   require(!load_preset_settings_from_file(path, loaded), "loading plain FX preset returns false");
   require(loaded.framegen_multiplier == 4, "plain FX preset leaves existing performance settings untouched");

   // Write full performance/DLSS/FG/RT/weather settings into the preset.
   Prefs saved{};
   saved.over_ui = true;
   saved.steady_effects = true;
   saved.real_depth = true;
   saved.follow_game_camera = false;
   saved.frame_limit = FrameLimit::custom;
   saved.frame_rate_limit = 144;
   saved.framegen_enabled = true;
   saved.framegen_multiplier = 3;
   saved.framegen_under_ui = false;
   saved.framegen_auto_bypass = false;
   saved.upscale_mode = 2;
   saved.raytracing_enabled = true;
   saved.raytracing_world_cache = false;
   saved.weather_enabled = true;
   saved.weather_preset = 5;
   saved.skybox_mode = 6;
   saved.weather_intensity = 0.85f;
   saved.weather_distance = 1200.0f;
   saved.weather_custom_skybox = "C:/sky/aurora.hdr";
   saved.neural_enabled = true;
   saved.neural_backend = 2;
   saved.neural_quality = 2;
   saved.neural_style = 2;
   saved.neural_stage = 1;
   saved.neural_working_scale = 0.80f;
   saved.neural_intensity = 1.40f;
   saved.neural_sharpness = 0.35f;
   saved.tone = Tone::light; // UI-only: must NOT overwrite user's UI theme.

   require(write_preset_settings_to_file(path, saved), "write_preset_settings_to_file succeeds");
   require(preset_file_has_settings(path), "preset now has PrismShade.Settings");

   // Verify existing FX section was preserved and settings round-trip accurately.
   Prefs restored{};
   restored.tone = Tone::charcoal;
   require(load_preset_settings_from_file(path, restored), "load_preset_settings_from_file succeeds");
   require(restored.over_ui == true && restored.steady_effects == true && restored.real_depth == true
      && restored.follow_game_camera == false, "rendering modes round-trip");
   require(restored.frame_limit == FrameLimit::custom && restored.frame_rate_limit == 144, "frame pacing round-trips");
   require(restored.framegen_enabled == true && restored.framegen_multiplier == 3
      && restored.framegen_under_ui == false && restored.framegen_auto_bypass == false
      && restored.upscale_mode == 2, "DLSS/FG settings round-trip");
   require(restored.raytracing_enabled == true && restored.raytracing_world_cache == false, "ray tracing settings round-trip");
   require(restored.weather_enabled == true && restored.weather_preset == 5 && restored.skybox_mode == 6
      && restored.weather_custom_skybox == "C:/sky/aurora.hdr", "weather & skybox settings round-trip");
   require(restored.neural_enabled == true && restored.neural_backend == 2 && restored.neural_quality == 2
      && restored.neural_style == 2 && restored.neural_stage == 1 && restored.neural_working_scale == 0.80f
      && restored.neural_intensity == 1.40f && restored.neural_sharpness == 0.35f,
      "neural rendering settings round-trip");
   require(restored.tone == Tone::charcoal, "UI appearance theme is not overwritten by preset settings");

   // Re-writing replaces the old [PrismShade.Settings] without duplicating it.
   saved.raytracing_enabled = false;
   require(write_preset_settings_to_file(path, saved), "second write succeeds");
   require(load_preset_settings_from_file(path, restored), "reload after second write succeeds");
   require(restored.raytracing_enabled == false, "updated setting takes effect");

   fs::remove(path);
}

int main()
{
   test_effect_list();
   test_effect_order();
   test_search_folders();
   test_duplicate_effects();
   test_notices();
   test_formats();
   test_widget_plans();
   test_filter();
   test_prefs();
   test_preset_full_settings();
   test_recording_effect_prefs();
   test_preset_files();
   test_preset_recognition();
   test_preset_import();
   test_prism_strings();
   test_key_chords();
   test_keybinds();
   test_launcher_placement();
   test_rate_meter();
   test_corner_placement();
   test_gpu_load();
   test_folder_switch();
   test_engine_status();
   test_depth_source();
   std::cout << "menu model: ok\n";
   return 0;
}

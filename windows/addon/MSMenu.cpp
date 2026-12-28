#include "MSMenu.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <string>
#include <system_error>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <objbase.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <shlobj.h>

#include "MSEffectFiles.h"
#include "MSEffectRuntime.h"
#include "MSMenuIcons.h"
#include "MSMenuGrain.h"
#include "MSMenuHost.h"
#include "MSMenuModel.h"
#include "MSMenuPrefs.h"
#include "MSMenuShell.h"
#include "MSMenuTheme.h"
#include "MSWidgets.h"
#include "MSSystemStats.h"
#include "MSWindowsHost.h"

namespace fs = std::filesystem;

using prism::api::effect_runtime;
using prism::api::effect_technique;
using prism::api::effect_uniform_variable;
using prism::api::input_source;

namespace prismshade::menu {

namespace {

struct MenuGrainTexture {
   prism::api::device *device = nullptr;
   prism::api::resource texture{};
   prism::api::resource_view view{};
};
std::unordered_map<effect_runtime *, MenuGrainTexture> grain_textures;

void release_grain(MenuGrainTexture &grain)
{
   if (grain.view.handle != 0) grain.device->destroy_resource_view(grain.view);
   if (grain.texture.handle != 0) grain.device->destroy_resource(grain.texture);
}

ImVec4 with_alpha(const ImVec4 &color, float alpha)
{
   return ImVec4(color.x, color.y, color.z, alpha);
}

constexpr float kSettingsWidgetShare = 0.55f;
constexpr float kWindowShare = 0.56f;
constexpr float kWindowMinimumFonts = 23.5f;
constexpr float kContentPaddingFonts = 1.6f;
constexpr float kWindowMinimumWidth = 360.0f;
constexpr double kPresetSaveDelaySeconds = 1.0;
constexpr std::size_t kMaxComponents = 16;
constexpr const char *kPrefsFileName = "PrismShade.ini";
constexpr const char *kDepthVariable = "PRISMSHADE_DEPTH";
constexpr const char *kBuild = PRISMSHADE_BUILD_ID;
constexpr const wchar_t *kWebsite = L"https://github.com/prism-shader/Windows-prism-shade";
constexpr double kNoticeSeconds = 8.0;
// The drag-and-drop payload of an effect row: its technique handle.
constexpr const char *kEffectPayload = "PRISMSHADE_EFFECT";
constexpr float kDragOutlineThickness = 1.5f;
// A dragged row this close to the effect card's top or bottom scrolls the
// list at this speed.
constexpr float kDragScrollEdgeRows = 1.5f;
constexpr float kDragScrollFontsPerSecond = 30.0f;
// The folder beside PrismShade's base path that extra copies of effect files
// move to, outside every effect search path.
constexpr const char *kDuplicateFolderName = "Duplicate effects";
// The duplicated effects the Home notice names before summing up the rest.
constexpr std::size_t kNamedDoubledEffects = 3;
constexpr int kKeySyncFrames = 60;
constexpr std::size_t kPathBufferSize = 1024;
constexpr const wchar_t *kLauncherClass = L"PrismShadeLauncher";
constexpr UINT_PTR kLauncherTimer = 1;
constexpr UINT kLauncherTimerMilliseconds = 100;
constexpr LONG kLauncherDragThreshold = 4;
constexpr float kLauncherMarginFonts = 1.2f;
constexpr int kRefreshFrames = 120;
constexpr float kBadgeMarginFonts = 1.0f;
// Roblox's top bar, which a readout in a top corner stays below.
constexpr float kGameTopBarFonts = 3.6f;
constexpr double kBytesPerGigabyte = 1024.0 * 1024.0 * 1024.0;
constexpr ULONGLONG kPresetPathCacheMilliseconds = 500;
constexpr ULONGLONG kEffectFilesCacheMilliseconds = 1000;
constexpr ULONGLONG kUniformCacheMilliseconds = 250;

// The picker's title. Its address also names this module to
// GetModuleHandleExW, since the text lives in the module's image.
constexpr wchar_t kImportTitle[] = L"Import custom presets";

enum class Page {
   home,
   weather,
   performance,
   dlss5,
   settings,
   about,
};

// One technique as the page draws it.
struct TechniqueView {
   effect_technique handle{};
   std::string name;
   std::string effect_name;
   std::string label;
   std::string tooltip;
   bool enabled = false;
   bool listable = true;
   std::size_t copies = 1;
};

// One uniform's value, in every representation the widgets edit.
struct UniformValue {
   float as_float[kMaxComponents] = {};
   std::int32_t as_int[kMaxComponents] = {};
   std::uint32_t as_uint[kMaxComponents] = {};
};

struct UniformView {
   effect_uniform_variable handle{};
   std::string name;
   BaseType type = BaseType::floating;
   unsigned rows = 1;
   unsigned columns = 1;
   unsigned array_length = 0;
   UniformAnnotations annotations;
   bool is_special = false;
};

struct UniformCacheEntry {
   effect_runtime *runtime = nullptr;
   ULONGLONG refreshed_at = 0;
   std::vector<UniformView> uniforms;
};

// A line under a row saying what an action did, shown for a few seconds.
struct Notice {
   std::string text;
   bool is_problem = false;
   double until = 0.0;
};

// Defined with the rest of the notice helpers; the export path needs it first.
void show_notice(Notice &notice, const std::string &text, bool is_problem);

// An effect the last removal took off the list, by file and technique name
// so its Undo still finds it after the effects reload.
struct RemovedEffect {
   std::string effect_name;
   std::string technique_name;
   bool was_enabled = false;
};

// The effect file names PrismShade loads from more than one place, found on a
// worker thread when a page first needs them and again after a move, a
// put-back or a reload. The worker fills the `scanned_*` fields and sets
// `finished`; the drawing thread applies them to the visible fields.
struct DuplicateScan {
   bool stale = true;
   bool running = false;
   fs::path base;
   fs::path store;
   std::vector<SearchFolder> folders;
   std::atomic<bool> finished{false};
   HANDLE worker = nullptr;
   std::vector<DuplicateEffect> scanned_duplicates;
   std::size_t scanned_extra_count = 0;
   std::size_t scanned_set_aside_count = 0;
   std::vector<DuplicateEffect> duplicates;
   std::size_t extra_count = 0;
   std::size_t set_aside_count = 0;
   Notice notice;
};

// The last removal, kept for its Undo while its notice shows.
struct Removal {
   std::vector<RemovedEffect> effects;
   std::string preset;
   Notice notice;
};

// The Import custom presets picker. It runs on a thread of its own so the
// overlay keeps presenting while it is open; the drawing thread starts it,
// waits for `finished`, and does the import itself.
struct PresetImport {
   // Only the drawing thread reads and writes this.
   bool picking = false;
   std::atomic<bool> finished{false};
   std::atomic<DWORD> thread_id{0};
   HWND owner = nullptr;
   // Written by the picker thread before it sets `finished`.
   HRESULT result = S_OK;
   std::vector<fs::path> chosen;
   Notice notice;
};

// The Keybinds card. PrismShade reads its keys when it starts and acts on those
// for the whole run, so a key changed here is handled by the menu itself
// until the next start, while PrismShadeEngine.ini carries it from then on. `loaded`
// is what PrismShade acts on this run, `wanted` what the card chose.
struct Keybinds {
   bool synced = false;
   KeyChord loaded[kKeyActionCount] = {};
   KeyChord wanted[kKeyActionCount] = {};
   // The shortcut waiting for its new keys, or -1, and the frame the card
   // last drew, so a capture ends when the card is not on screen.
   int capturing = -1;
   int drawn_frame = 0;
   int sync_countdown = 0;
   // Set around the menu's own overlay and effects requests, so the guards
   // against PrismShade's old keys let them through.
   bool acting = false;
   // The overlay's window when the add-on draws over the game, and the
   // message that drives its input switch; both unset in the setup preview.
   HWND game_window = nullptr;
   UINT input_message = 0;
   std::uint32_t sent_chord = 0;
   bool chord_sent = false;
   // What the overlay's input and the view were last frame, so a change on
   // either side can be followed by the other.
   bool input_was_on = false;
   bool view_was_open = false;
   Notice notice;
};

// The PrismShade button over the game. ImGui draws it on the overlay, which
// lets every click through to the game, so an almost invisible window of the
// same size sits on top of it to take the clicks. That window's procedure
// runs on the overlay's own thread, as this add-on's frames do.
struct Launcher {
   HWND window = nullptr;
   bool hovered = false;
   bool tracking = false;
   bool pressed = false;
   bool dragging = false;
   // A drag ended and the new place belongs in the preferences.
   bool moved = false;
   POINT press_cursor{};
   ImVec2 press_origin;
   ImVec2 origin;
   RECT placed{};
};

// The frame rates the Performance page and the readout over the game show:
// the overlay's own presented frames, and the game frames the overlay picks
// up, counted by the overlay process.
struct FrameStats {
   RateMeter overlay;
   RateMeter game;
   // Frames the display actually receives: with frame generation on this is twice
   // the captured count, and it is the number to quote when someone asks what the
   // overlay is presenting.
   RateMeter shown;
   std::uint64_t presented = 0;
   const prismshade::windows::OverlayFrameCounters *counters = nullptr;
   bool counters_asked = false;
   double refresh = 0.0;
   int refresh_countdown = 0;
   std::uint32_t sent_pacing = 0;
   bool pacing_sent = false;
   std::uint32_t sent_framegen = 0;
   bool framegen_sent = false;
   prismshade::windows::OverlayWeatherSettings sent_weather{};
   bool weather_sent = false;
   prismshade::windows::OverlayNeuralSettings sent_neural{};
   bool neural_sent = false;
};

struct MenuState {
   PresetImport preset_import;
   // What the last "Import .fx" said, and when, so the line fades like the others.
   std::string effect_import_notice;
   double effect_import_notice_at = 0.0;
   // `effect_import_running` belongs to the drawing thread; the picker thread
   // publishes its result by setting `effect_import_finished`.
   bool effect_import_running = false;
   std::atomic<bool> effect_import_finished{false};
   std::atomic<DWORD> effect_import_thread_id{0};
   HRESULT effect_import_result = S_OK;
   HWND effect_import_owner = nullptr;
   std::vector<fs::path> effect_import_files;
   Keybinds keybinds;
   Launcher launcher;
   FrameStats frame_stats;
   // Whether a take is running. The overlay owns the files; this is the switch's
   // own state, and it is reset when a new session starts.
   bool recording = false;
   // The effect chain state and three effect toggles paused by the take; put
   // back when recording stops.
   EffectPrefs recording_effect_prefs;
   bool recording_effects_enabled = true;
   // The simple window's width as last drawn, so a readout in a left corner
   // can stay clear of it.
   float window_width = 0.0f;
   Notice folders_notice;
   Notice export_notice;
   std::string export_notice_tooltip;
   bool duplicates_dismissed = false;
   bool library_banner_dismissed = false;
   char local_files_text[kPathBufferSize] = "";
   char presets_text[kPathBufferSize] = "";
   bool presets_editing = false;
   Prefs prefs;
   Prefs written_prefs;
   fs::path addon_directory;
   fs::path prefs_file;
   fs::path kit_prefs_mirror;
   EffectList list;
   std::vector<fs::path> preset_files;
   // Effect list filter: 0 = Active (enabled only), 1 = Preset, 2 = All loaded.
   int effect_filter = 2;
   bool show_all = true;
   bool collapse_requested = false;
   char search[64] = "";
   char new_preset_name[128] = "";
   bool current_preset_has_settings = false;
   bool performance_mode_active = false;
   bool perf_saved_valid = false;
   bool perf_saved_framegen_enabled = true;
   int perf_saved_framegen_multiplier = 2;
   int perf_saved_upscale_mode = 0;
   bool perf_saved_raytracing_enabled = false;
   bool perf_saved_neural_enabled = false;
   bool preset_dirty = false;
   double preset_dirty_since = 0.0;
   // The technique whose row is being dragged, zero when none.
   std::uint64_t dragging = 0;
   // The technique selected for the wide Master-Detail Effect Inspector.
   std::uint64_t inspected_effect = 0;
   // The list is virtualized while every row is collapsed; an open settings
   // panel gives the row a variable height and the full list is drawn instead.
   bool effects_expanded = false;
   std::vector<const TechniqueView *> effect_rows;
   std::unordered_map<std::string, UniformCacheEntry> uniform_cache;
   std::string scanned_preset;
   // The cached current preset path and the DLSS 5 files check.
   std::string cached_preset_path;
   effect_runtime *cached_preset_runtime = nullptr;
   ULONGLONG cached_preset_at = 0;
   bool preset_path_cached = false;
   bool dlss5_checked = false;
   bool dlss5_present = false;
   ULONGLONG dlss5_checked_at = 0;
   fs::path dlss5_folder;
   bool frame_dirty = false;
   Removal removal;
   DuplicateScan duplicate_scan;
   Page page = Page::home;
   DepthSource depth = DepthSource::unknown;
   // The simple window is showing.
   bool simple_open = false;
   // PrismShade's own window is showing, as far as its open events and this
   // add-on's own requests say.
   bool advanced_open = false;
};

// What one frame of the window reads from PrismShade, shared by the rail's
// status chip and the Home page.
struct FrameData {
   std::vector<TechniqueView> techniques;
   std::vector<std::uint64_t> listed;
   std::unordered_map<std::uint64_t, std::size_t> index_by_handle;
   std::unordered_set<std::uint64_t> listed_handles;
   std::vector<std::uint64_t> all_order;
};

MenuState &state()
{
   static MenuState *instance = new MenuState();

   return *instance;
}

// Drops the 150 ms FrameData cache so a change made inside the menu shows on
// the very next frame instead of waiting for the timer.
void invalidate_frame()
{
   state().frame_dirty = true;
}

std::string uniform_string(effect_runtime *runtime, effect_uniform_variable variable, const char *annotation)
{
   return read_host_string([&](char *buffer, std::size_t *size) {
      return runtime->get_annotation_string_from_uniform_variable(variable, annotation, buffer, size);
   });
}

std::string technique_string(effect_runtime *runtime, effect_technique technique, const char *annotation)
{
   return read_host_string([&](char *buffer, std::size_t *size) {
      return runtime->get_annotation_string_from_technique(technique, annotation, buffer, size);
   });
}

bool uniform_flag(effect_runtime *runtime, effect_uniform_variable variable, const char *annotation)
{
   bool value = false;
   bool present = runtime->get_annotation_bool_from_uniform_variable(variable, annotation, &value, 1);

   return present && value;
}

std::string overlay_key_label(effect_runtime *runtime)
{
   std::string stored = read_host_string([&](char *buffer, std::size_t *size) {
      return prism::get_config_value(runtime, "INPUT", "KeyOverlay", buffer, size);
   });
   KeyChord chord;

   // One default for the whole add-on: the key action table's fallback.
   if (!parse_key_chord(stored, chord) || chord.key == 0) {
      chord = key_action_info(static_cast<std::size_t>(KeyAction::overlay)).fallback;
   }

   return key_chord_label(chord);
}

void invalidate_preset_path()
{
   state().preset_path_cached = false;
   invalidate_frame();
}

std::string query_current_preset_path(effect_runtime *runtime)
{
   return read_host_string([&](char *buffer, std::size_t *size) {
      runtime->get_current_preset_path(buffer, size);
      return *size > 0;
   });
}

std::string current_preset_path(effect_runtime *runtime)
{
   MenuState &menu = state();
   const ULONGLONG now = GetTickCount64();

   if (menu.preset_path_cached && menu.cached_preset_runtime == runtime
       && now - menu.cached_preset_at < kPresetPathCacheMilliseconds) {
      return menu.cached_preset_path;
   }

   menu.cached_preset_path = query_current_preset_path(runtime);
   menu.cached_preset_runtime = runtime;
   menu.cached_preset_at = now;
   menu.preset_path_cached = true;

   return menu.cached_preset_path;
}

std::vector<TechniqueView> read_techniques(effect_runtime *runtime)
{
   std::vector<TechniqueView> techniques;

   // The engine answers each indexed technique in one call. The compatibility
   // layer resolves a handle by walking the whole library instead, so reading
   // the list through it was quadratic and made every menu refresh expensive.
   if (MSEffectRuntime *engine = prism::compat::engine_runtime(); engine != nullptr) {
      std::vector<MSEffectAnnotationView> annotations;
      const std::size_t count = engine->technique_count();
      techniques.reserve(count);

      for (std::size_t index = 0; index < count; index++) {
         MSEffectTechniqueView view;
         annotations.clear();

         if (!engine->technique_at(index, &view, &annotations)) {
            continue;
         }

         TechniqueView technique;
         technique.handle = effect_technique(view.handle);
         technique.name = std::move(view.name);
         technique.effect_name = std::move(view.effect_file);
         technique.enabled = view.enabled;
         technique.listable = !view.hidden;

         for (const MSEffectAnnotationView &annotation : annotations) {
            if (annotation.name == "ui_label") {
               technique.label = annotation.text;
            } else if (annotation.name == "ui_tooltip") {
               technique.tooltip = annotation.text;
            }
         }

         if (technique.label.empty()) {
            technique.label = technique.name;
         }

         techniques.push_back(std::move(technique));
      }

      return techniques;
   }

   runtime->enumerate_techniques(nullptr, [](effect_runtime *inner, effect_technique technique, void *user_data) {
      auto &list = *static_cast<std::vector<TechniqueView> *>(user_data);

      TechniqueView view;
      view.handle = technique;
      view.name = read_host_string([&](char *buffer, std::size_t *size) {
         inner->get_technique_name(technique, buffer, size);
         return *size > 0;
      });
      view.effect_name = read_host_string([&](char *buffer, std::size_t *size) {
         inner->get_technique_effect_name(technique, buffer, size);
         return *size > 0;
      });
      view.label = technique_string(inner, technique, "ui_label");
      view.tooltip = technique_string(inner, technique, "ui_tooltip");
      view.enabled = inner->get_technique_state(technique);

      if (view.label.empty()) {
         view.label = view.name;
      }

      bool hidden = false;
      bool is_hidden = inner->get_annotation_bool_from_technique(technique, "hidden", &hidden, 1) && hidden;
      view.listable = !is_hidden;

      list.push_back(view);
   }, &techniques);

   return techniques;
}

BaseType base_type_from(prism::api::format format)
{
   switch (format) {
      case prism::api::format::r32_typeless:
         return BaseType::boolean;
      case prism::api::format::r32_sint:
         return BaseType::signed_integer;
      case prism::api::format::r32_uint:
         return BaseType::unsigned_integer;
      default:
         return BaseType::floating;
   }
}

UniformAnnotations read_annotations(effect_runtime *runtime, effect_uniform_variable variable, BaseType type)
{
   UniformAnnotations annotations;
   annotations.ui_type = uniform_string(runtime, variable, "ui_type");
   annotations.ui_label = uniform_string(runtime, variable, "ui_label");
   annotations.ui_tooltip = uniform_string(runtime, variable, "ui_tooltip");
   annotations.ui_items = uniform_string(runtime, variable, "ui_items");
   annotations.ui_units = uniform_string(runtime, variable, "ui_units");
   annotations.ui_category = uniform_string(runtime, variable, "ui_category");
   annotations.ui_text = uniform_string(runtime, variable, "ui_text");

   if (type == BaseType::floating) {
      annotations.has_min = runtime->get_annotation_float_from_uniform_variable(variable, "ui_min", &annotations.min_float, 1);
      annotations.has_max = runtime->get_annotation_float_from_uniform_variable(variable, "ui_max", &annotations.max_float, 1);
      annotations.has_step = runtime->get_annotation_float_from_uniform_variable(variable, "ui_step", &annotations.step_float, 1);
   } else if (type == BaseType::unsigned_integer) {
      annotations.has_min = runtime->get_annotation_uint_from_uniform_variable(variable, "ui_min", &annotations.min_uint, 1);
      annotations.has_max = runtime->get_annotation_uint_from_uniform_variable(variable, "ui_max", &annotations.max_uint, 1);
      annotations.has_step = runtime->get_annotation_uint_from_uniform_variable(variable, "ui_step", &annotations.step_uint, 1);
   } else {
      annotations.has_min = runtime->get_annotation_int_from_uniform_variable(variable, "ui_min", &annotations.min_int, 1);
      annotations.has_max = runtime->get_annotation_int_from_uniform_variable(variable, "ui_max", &annotations.max_int, 1);
      annotations.has_step = runtime->get_annotation_int_from_uniform_variable(variable, "ui_step", &annotations.step_int, 1);
   }

   std::int32_t spacing = 0;

   if (runtime->get_annotation_int_from_uniform_variable(variable, "ui_spacing", &spacing, 1)) {
      annotations.spacing = spacing;
   }

   annotations.hidden = uniform_flag(runtime, variable, "hidden");
   annotations.noedit = uniform_flag(runtime, variable, "noedit");
   annotations.noreset = uniform_flag(runtime, variable, "noreset");
   annotations.category_closed = uniform_flag(runtime, variable, "ui_category_closed");
   annotations.category_toggle = uniform_flag(runtime, variable, "ui_category_toggle");

   return annotations;
}

UniformAnnotations engine_annotations(const std::vector<MSEffectAnnotationView> &list, BaseType type)
{
   UniformAnnotations annotations;
   auto number = [](const MSEffectAnnotationView &a) -> double {
      switch (a.kind) {
         case MSEffectAnnotationKind::floating: return a.floating;
         case MSEffectAnnotationKind::signed_integer: return static_cast<double>(a.integer);
         case MSEffectAnnotationKind::unsigned_integer: return static_cast<double>(a.unsigned_integer);
         case MSEffectAnnotationKind::boolean: return a.boolean ? 1.0 : 0.0;
         default: return 0.0;
      }
   };
   auto integer = [&](const MSEffectAnnotationView &a) -> std::int32_t {
      return static_cast<std::int32_t>(number(a));
   };
   auto unsigned_value = [&](const MSEffectAnnotationView &a) -> std::uint32_t {
      return static_cast<std::uint32_t>(number(a));
   };
   auto flag = [&](const MSEffectAnnotationView &a) -> bool {
      return a.kind == MSEffectAnnotationKind::boolean ? a.boolean : number(a) != 0.0;
   };

   for (const MSEffectAnnotationView &a : list) {
      const std::string &name = a.name;
      if (name == "ui_type") annotations.ui_type = a.text;
      else if (name == "ui_label") annotations.ui_label = a.text;
      else if (name == "ui_tooltip") annotations.ui_tooltip = a.text;
      else if (name == "ui_items") annotations.ui_items = a.text;
      else if (name == "ui_units") annotations.ui_units = a.text;
      else if (name == "ui_category") annotations.ui_category = a.text;
      else if (name == "ui_text") annotations.ui_text = a.text;
      else if (name == "ui_min" || name == "ui_max" || name == "ui_step") {
         const bool is_min = name == "ui_min";
         const bool is_max = name == "ui_max";
         if (type == BaseType::floating) {
            const float value = static_cast<float>(number(a));
            if (is_min) { annotations.has_min = true; annotations.min_float = value; }
            else if (is_max) { annotations.has_max = true; annotations.max_float = value; }
            else { annotations.has_step = true; annotations.step_float = value; }
         } else if (type == BaseType::unsigned_integer) {
            const std::uint32_t value = unsigned_value(a);
            if (is_min) { annotations.has_min = true; annotations.min_uint = value; }
            else if (is_max) { annotations.has_max = true; annotations.max_uint = value; }
            else { annotations.has_step = true; annotations.step_uint = value; }
         } else {
            const std::int32_t value = integer(a);
            if (is_min) { annotations.has_min = true; annotations.min_int = value; }
            else if (is_max) { annotations.has_max = true; annotations.max_int = value; }
            else { annotations.has_step = true; annotations.step_int = value; }
         }
      } else if (name == "ui_spacing") annotations.spacing = integer(a);
      else if (name == "hidden") annotations.hidden = flag(a);
      else if (name == "noedit") annotations.noedit = flag(a);
      else if (name == "noreset") annotations.noreset = flag(a);
      else if (name == "ui_category_closed") annotations.category_closed = flag(a);
      else if (name == "ui_category_toggle") annotations.category_toggle = flag(a);
   }

   return annotations;
}

std::vector<UniformView> read_uniforms(effect_runtime *runtime, const std::string &effect_name)
{
   std::vector<UniformView> uniforms;

   // One locked pass over the engine's uniforms for this effect; the
   // compatibility callbacks look every annotation up by scanning the whole
   // library, which stalled the drawer while its sliders refreshed.
   if (MSEffectRuntime *engine = prism::compat::engine_runtime(); engine != nullptr) {
      for (MSEffectUniformEntry &entry : engine->uniforms_for_effect(effect_name)) {
         UniformView uniform;
         uniform.handle = effect_uniform_variable(entry.view.handle);
         uniform.name = std::move(entry.view.name);
         switch (entry.view.type) {
            case MSEffectValueType::boolean: uniform.type = BaseType::boolean; break;
            case MSEffectValueType::signed_integer: uniform.type = BaseType::signed_integer; break;
            case MSEffectValueType::unsigned_integer: uniform.type = BaseType::unsigned_integer; break;
            default: uniform.type = BaseType::floating; break;
         }
         uniform.rows = entry.view.rows;
         uniform.columns = entry.view.columns;
         uniform.array_length = entry.view.array_length;

         for (const MSEffectAnnotationView &annotation : entry.annotations) {
            if (annotation.name == "source") {
               uniform.is_special = !annotation.text.empty();
            }
         }

         uniform.annotations = engine_annotations(entry.annotations, uniform.type);
         uniforms.push_back(std::move(uniform));
      }

      return uniforms;
   }

   runtime->enumerate_uniform_variables(effect_name.c_str(), [](effect_runtime *inner, effect_uniform_variable variable, void *user_data) {
      auto &list = *static_cast<std::vector<UniformView> *>(user_data);

      UniformView view;
      view.handle = variable;
      view.name = read_host_string([&](char *buffer, std::size_t *size) {
         inner->get_uniform_variable_name(variable, buffer, size);
         return *size > 0;
      });

      prism::api::format base_type = prism::api::format::unknown;
      inner->get_uniform_variable_type(variable, &base_type, &view.rows, &view.columns, &view.array_length);
      view.type = base_type_from(base_type);
      view.annotations = read_annotations(inner, variable, view.type);

      // A uniform with a source annotation is fed by the runtime (time, keys,
      // the mouse) and is not a setting.
      view.is_special = !uniform_string(inner, variable, "source").empty();

      list.push_back(view);
   }, &uniforms);

   return uniforms;
}

const std::vector<UniformView> &cached_uniforms(effect_runtime *runtime, const std::string &effect_name)
{
   MenuState &menu = state();
   const ULONGLONG now = GetTickCount64();
   auto found = menu.uniform_cache.find(effect_name);

   if (found != menu.uniform_cache.end()) {
      UniformCacheEntry &entry = found->second;

      if (entry.runtime == runtime && now - entry.refreshed_at < kUniformCacheMilliseconds) {
         return entry.uniforms;
      }

      entry.runtime = runtime;
      entry.refreshed_at = now;
      entry.uniforms = read_uniforms(runtime, effect_name);
      return entry.uniforms;
   }

   UniformCacheEntry entry;
   entry.runtime = runtime;
   entry.refreshed_at = now;
   entry.uniforms = read_uniforms(runtime, effect_name);
   auto inserted = menu.uniform_cache.emplace(effect_name, std::move(entry));
   return inserted.first->second.uniforms;
}

// Arrays are listed by the runtime but not drawn by the drawer; they must not
// make an effect look editable when its drawer would come up empty.
bool has_editable_settings(const std::vector<UniformView> &uniforms)
{
   return std::any_of(uniforms.begin(), uniforms.end(), [](const UniformView &uniform) {
      return !uniform.is_special && !uniform.annotations.hidden && uniform.array_length <= 1;
   });
}

std::size_t component_count(const UniformView &uniform)
{
   return std::min<std::size_t>(static_cast<std::size_t>(uniform.rows) * uniform.columns, kMaxComponents);
}

UniformValue read_value(effect_runtime *runtime, const UniformView &uniform)
{
   UniformValue value;
   std::size_t components = component_count(uniform);

   if (MSEffectRuntime *engine = prism::compat::engine_runtime(); engine != nullptr) {
      std::uint32_t raw[kMaxComponents] = {};
      engine->get_uniform_bytes(uniform.handle.handle, raw, components * sizeof(std::uint32_t));

      if (uniform.type == BaseType::floating) {
         std::memcpy(value.as_float, raw, components * sizeof(float));
      } else if (uniform.type == BaseType::signed_integer) {
         std::memcpy(value.as_int, raw, components * sizeof(std::int32_t));
      } else if (uniform.type == BaseType::boolean) {
         for (std::size_t index = 0; index < components; index++) {
            value.as_uint[index] = raw[index] != 0 ? 1u : 0u;
         }
      } else {
         std::memcpy(value.as_uint, raw, components * sizeof(std::uint32_t));
      }

      return value;
   }

   if (uniform.type == BaseType::floating) {
      runtime->get_uniform_value_float(uniform.handle, value.as_float, components);
   } else if (uniform.type == BaseType::signed_integer) {
      runtime->get_uniform_value_int(uniform.handle, value.as_int, components);
   } else if (uniform.type == BaseType::unsigned_integer) {
      runtime->get_uniform_value_uint(uniform.handle, value.as_uint, components);
   } else {
      bool flags[kMaxComponents] = {};
      runtime->get_uniform_value_bool(uniform.handle, flags, components);

      for (std::size_t index = 0; index < components; index++) {
         value.as_uint[index] = flags[index] ? 1u : 0u;
      }
   }

   return value;
}

void write_value(effect_runtime *runtime, const UniformView &uniform, const UniformValue &value)
{
   std::size_t components = component_count(uniform);

   if (MSEffectRuntime *engine = prism::compat::engine_runtime(); engine != nullptr) {
      std::uint32_t raw[kMaxComponents] = {};

      if (uniform.type == BaseType::floating) {
         std::memcpy(raw, value.as_float, components * sizeof(float));
      } else if (uniform.type == BaseType::signed_integer) {
         std::memcpy(raw, value.as_int, components * sizeof(std::int32_t));
      } else if (uniform.type == BaseType::boolean) {
         for (std::size_t index = 0; index < components; index++) {
            raw[index] = value.as_uint[index] != 0 ? 1u : 0u;
         }
      } else {
         std::memcpy(raw, value.as_uint, components * sizeof(std::uint32_t));
      }

      engine->set_uniform_bytes(uniform.handle.handle, raw, components * sizeof(std::uint32_t));
      return;
   }

   if (uniform.type == BaseType::floating) {
      runtime->set_uniform_value_float(uniform.handle, value.as_float, components);
   } else if (uniform.type == BaseType::signed_integer) {
      runtime->set_uniform_value_int(uniform.handle, value.as_int, components);
   } else if (uniform.type == BaseType::unsigned_integer) {
      runtime->set_uniform_value_uint(uniform.handle, value.as_uint, components);
   } else {
      bool flags[kMaxComponents] = {};

      for (std::size_t index = 0; index < components; index++) {
         flags[index] = value.as_uint[index] != 0;
      }

      runtime->set_uniform_value_bool(uniform.handle, flags, components);
   }
}

void mark_preset_dirty()
{
   MenuState &menu = state();
   menu.preset_dirty = true;
   menu.preset_dirty_since = ImGui::GetTime();
}

void save_full_preset(effect_runtime *runtime, bool include_settings)
{
   if (runtime == nullptr) return;
   MenuState &menu = state();
   runtime->save_current_preset();
   menu.preset_dirty = false;
   const fs::path current = fs::u8path(current_preset_path(runtime));
   if (!current.empty() && (include_settings || menu.current_preset_has_settings)) {
      if (write_preset_settings_to_file(current, menu.prefs)) {
         menu.current_preset_has_settings = true;
      }
   }
}

void apply_preset_settings(const fs::path &preset_path)
{
   MenuState &menu = state();
   menu.current_preset_has_settings = false;
   if (preset_path.empty()) return;
   if (load_preset_settings_from_file(preset_path, menu.prefs)) {
      menu.current_preset_has_settings = true;
      menu.frame_stats.framegen_sent = false;
      menu.frame_stats.weather_sent = false;
      menu.frame_stats.neural_sent = false;
      menu.frame_stats.pacing_sent = false;
   }
}

bool create_new_preset(effect_runtime *runtime, std::string raw_name)
{
   MenuState &menu = state();
   auto trim_spaces = [](std::string &s) {
      while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
      while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
   };
   trim_spaces(raw_name);
   std::string clean;
   clean.reserve(raw_name.size());
   for (char ch : raw_name) {
      if (ch == '<' || ch == '>' || ch == ':' || ch == '"' || ch == '/' || ch == '\\'
          || ch == '|' || ch == '?' || ch == '*' || static_cast<unsigned char>(ch) < 32) {
         continue;
      }
      clean.push_back(ch);
   }
   trim_spaces(clean);
   if (clean.empty()) {
      show_notice(menu.export_notice, "Enter a preset name first.", true);
      return false;
   }
   if (clean.size() < 4
       || !(clean[clean.size() - 4] == '.'
            && (clean[clean.size() - 3] == 'i' || clean[clean.size() - 3] == 'I')
            && (clean[clean.size() - 2] == 'n' || clean[clean.size() - 2] == 'N')
            && (clean[clean.size() - 1] == 'i' || clean[clean.size() - 1] == 'I'))) {
      clean += ".ini";
   }

   const fs::path current = fs::u8path(current_preset_path(runtime));
   fs::path folder = current.empty() ? fs::path() : current.parent_path();
   std::error_code error;
   if (folder.empty() || !fs::is_directory(folder, error)) {
      if (!menu.prefs_file.empty()) {
         folder = menu.prefs_file.parent_path() / L"presets";
         fs::create_directories(folder, error);
      }
   }
   if (folder.empty()) {
      show_notice(menu.export_notice, "Could not find presets folder.", true);
      return false;
   }

   fs::path target = folder / fs::u8path(clean);
   const std::string stem = target.stem().u8string();
   for (int copy = 2; copy < 1000 && fs::exists(target, error); ++copy) {
      target = folder / fs::u8path(stem + "-" + std::to_string(copy) + ".ini");
   }

   // Save active FX state first, copy it into the new preset file, then embed
   // all PrismShade performance/RT/weather/rendering settings.
   if (!current.empty() && fs::is_regular_file(current, error)) {
      runtime->save_current_preset();
      fs::copy_file(current, target, fs::copy_options::overwrite_existing, error);
      if (error) {
         show_notice(menu.export_notice, "Could not create preset: " + error.message(), true);
         return false;
      }
   }
   if (!write_preset_settings_to_file(target, menu.prefs)) {
      show_notice(menu.export_notice, "Could not write preset settings.", true);
      return false;
   }

   runtime->set_current_preset_path(target.u8string().c_str());
   invalidate_preset_path();
   menu.preset_dirty = false;
   menu.current_preset_has_settings = true;
   menu.preset_files = preset_files(folder);
   menu.new_preset_name[0] = '\0';
   menu.export_notice_tooltip = target.u8string();
   show_notice(menu.export_notice, "Created " + target.filename().u8string() + " (FX + settings)", false);
   return true;
}

// A changed value reaches the preset file once the hand is off the control,
// so a dragged slider does not rewrite the file every frame.
void save_preset_when_settled(effect_runtime *runtime)
{
   MenuState &menu = state();
   bool settled = menu.preset_dirty && !ImGui::IsAnyItemActive()
      && ImGui::GetTime() - menu.preset_dirty_since >= kPresetSaveDelaySeconds;

   if (settled) {
      save_full_preset(runtime, false);
   }
}

bool draw_bool_widget(const UniformView &uniform, const WidgetPlan &plan, UniformValue &value)
{
   int components = static_cast<int>(component_count(uniform));

   if (plan.kind == WidgetKind::button) {
      if (material_button(plan.label.c_str(), ImVec2(ImGui::CalcItemWidth(), 0.0f))) {
         value.as_uint[0] = 1;
         return true;
      }

      // A pressed button reads as true for one frame only.
      if (value.as_uint[0] != 0) {
         value.as_uint[0] = 0;
         return true;
      }

      return false;
   }

   if (plan.kind == WidgetKind::bool_combo) {
      bool checked = value.as_uint[0] != 0;
      bool changed = combo_with_buttons(plan.label.c_str(), &checked);

      value.as_uint[0] = checked ? 1u : 0u;

      return changed;
   }

   return checkbox_list(plan.label.c_str(), uniform.annotations.ui_items, value.as_uint, components);
}

bool draw_integer_widget(const UniformView &uniform, const WidgetPlan &plan, UniformValue &value)
{
   bool is_signed = uniform.type == BaseType::signed_integer;
   ImGuiDataType data_type = is_signed ? ImGuiDataType_S32 : ImGuiDataType_U32;
   const void *minimum = is_signed ? static_cast<const void *>(&plan.min_int) : &plan.min_uint;
   const void *maximum = is_signed ? static_cast<const void *>(&plan.max_int) : &plan.max_uint;
   const void *step = is_signed ? static_cast<const void *>(&plan.step_int) : &plan.step_uint;
   const char *label = plan.label.c_str();
   const char *format = plan.format.c_str();
   const std::string &items = uniform.annotations.ui_items;
   // read_value fills as_uint for unsigned uniforms and as_int for signed ones;
   // editing the other array would show 0 and write 0 back.
   void *data = is_signed ? static_cast<void *>(value.as_int) : static_cast<void *>(value.as_uint);

   switch (plan.kind) {
      case WidgetKind::slider:
         return slider_with_buttons(label, data_type, data, plan.rows, step, minimum, maximum, format);
      case WidgetKind::drag_without_step:
         return ImGui::DragScalarN(label, data_type, data, plan.rows, 1.0f, minimum, maximum, format);
      case WidgetKind::drag:
         return drag_with_buttons(label, data_type, data, plan.rows, step, minimum, maximum, format);
      case WidgetKind::list:
      case WidgetKind::combo:
      case WidgetKind::radio: {
         // These widgets edit an int index only, so the value is edited in a
         // copy and carried back into the array its type uses.
         int index = is_signed ? value.as_int[0] : static_cast<int>(value.as_uint[0]);
         bool changed = plan.kind == WidgetKind::list ? list_with_buttons(label, items, &index)
            : plan.kind == WidgetKind::combo ? combo_with_buttons(label, items, &index)
                                           : radio_list(label, items, &index);

         if (changed) {
            if (is_signed) {
               value.as_int[0] = index;
            } else {
               value.as_uint[0] = static_cast<std::uint32_t>(index);
            }
         }

         return changed;
      }
      case WidgetKind::matrix_input: {
         bool changed = false;

         for (int row = 0; row < plan.rows; row++) {
            std::string row_label = plan.label + " [row " + std::to_string(row) + "]";
            void *row_data = is_signed ? static_cast<void *>(&value.as_int[plan.columns * row])
                                       : static_cast<void *>(&value.as_uint[plan.columns * row]);
            changed |= ImGui::InputScalarN(row_label.c_str(), data_type, row_data, plan.columns);
         }

         return changed;
      }
      default:
         return ImGui::InputScalarN(label, data_type, data, plan.rows);
   }
}

bool draw_float_widget(const WidgetPlan &plan, UniformValue &value)
{
   const char *label = plan.label.c_str();
   const char *format = plan.format.c_str();

   switch (plan.kind) {
      case WidgetKind::slider:
         return slider_with_buttons(label, ImGuiDataType_Float, value.as_float, plan.rows, &plan.step_float,
                                    &plan.min_float, &plan.max_float, format);
      case WidgetKind::drag_without_step:
         return ImGui::DragScalarN(label, ImGuiDataType_Float, value.as_float, plan.rows, plan.step_float,
                                   &plan.min_float, &plan.max_float, format);
      case WidgetKind::drag:
         return drag_with_buttons(label, ImGuiDataType_Float, value.as_float, plan.rows, &plan.step_float,
                                  &plan.min_float, &plan.max_float, format);
      // Colours are edited unclamped: HDR effects take components above 1.
      case WidgetKind::color_alpha:
         return slider_for_alpha_value(label, value.as_float);
      case WidgetKind::color_rgb:
         return ImGui::ColorEdit3(label, value.as_float, ImGuiColorEditFlags_NoOptions | ImGuiColorEditFlags_HDR);
      case WidgetKind::color_rgba:
         return ImGui::ColorEdit4(label, value.as_float,
                                  ImGuiColorEditFlags_NoOptions | ImGuiColorEditFlags_AlphaBar | ImGuiColorEditFlags_HDR);
      case WidgetKind::matrix_input: {
         bool changed = false;

         for (int row = 0; row < plan.rows; row++) {
            std::string row_label = plan.label + " [row " + std::to_string(row) + "]";
            changed |= ImGui::InputScalarN(row_label.c_str(), ImGuiDataType_Float, &value.as_float[plan.columns * row],
                                           plan.columns);
         }

         return changed;
      }
      default:
         return ImGui::InputScalarN(label, ImGuiDataType_Float, value.as_float, plan.rows);
   }
}

// One uniform: spacing, text, the widget for its type, tooltip, and the reset
// context menu. Returns true when the value changed.
bool draw_uniform(effect_runtime *runtime, const UniformView &uniform)
{
   const UniformAnnotations &annotations = uniform.annotations;
   WidgetPlan plan = plan_widget(uniform.type, uniform.rows, uniform.columns, uniform.name, annotations,
                                 state().prefs.drag_as_slider);
   UniformValue value = read_value(runtime, uniform);
   bool modified = false;

   for (int spacing = annotations.spacing; spacing > 0; spacing--) {
      ImGui::Spacing();
   }

   if (!annotations.ui_text.empty()) {
      ImGui::PushTextWrapPos();
      ImGui::TextUnformatted(annotations.ui_text.c_str());
      ImGui::PopTextWrapPos();
   }

   ImGui::BeginDisabled(annotations.noedit);

   if (uniform.type == BaseType::boolean) {
      modified = draw_bool_widget(uniform, plan, value);
   } else if (uniform.type == BaseType::floating) {
      modified = draw_float_widget(plan, value);
   } else {
      modified = draw_integer_widget(uniform, plan, value);
   }

   if (modified) {
      write_value(runtime, uniform, value);
      mark_preset_dirty();
   }

   ImGui::EndDisabled();

   bool shows_tooltip = !annotations.ui_tooltip.empty()
      && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled);

   if (shows_tooltip && ImGui::BeginTooltip()) {
      ImGui::TextUnformatted(annotations.ui_tooltip.c_str());
      ImGui::EndTooltip();
   }

   if (ImGui::BeginPopupContextItem("##context")) {
      ImGui::BeginDisabled(annotations.noreset);

      if (material_button(MS_ICON_UNDO " Reset to default", ImVec2(18.0f * ImGui::GetFontSize(), 0.0f))) {
         runtime->reset_uniform_value(uniform.handle);
         mark_preset_dirty();
         ImGui::CloseCurrentPopup();
      }

      ImGui::EndDisabled();
      ImGui::EndPopup();
   }

   return modified;
}

// The body of one effect section: categories and every visible uniform, as
// PrismShade's variable editor draws them.
void draw_effect_uniforms(effect_runtime *runtime, const std::vector<UniformView> &uniforms)
{
   bool category_closed = false;
   bool category_visible = true;
   std::string current_category;

   for (std::size_t index = 0; index < uniforms.size(); index++) {
      const UniformView &uniform = uniforms[index];
      const UniformAnnotations &annotations = uniform.annotations;
      bool is_array = uniform.array_length > 1;

      if (annotations.hidden || uniform.is_special || is_array) {
         continue;
      }

      if (annotations.ui_category != current_category) {
         current_category = annotations.ui_category;
         category_closed = false;
         category_visible = true;

         if (!current_category.empty()) {
            if (annotations.category_toggle) {
               category_visible = read_value(runtime, uniform).as_uint[0] != 0;
            }

            if (category_visible) {
               std::string id = current_category + std::to_string(index);
               category_closed = !category_header(current_category.c_str(), id.c_str(), !annotations.category_closed);

               if (ImGui::BeginPopupContextItem(id.c_str())) {
                  std::string reset_label = MS_ICON_UNDO " Reset all in '" + current_category + "' to default";
                  std::string message = "Do you really want to reset all values in '" + current_category
                     + "' to their defaults?";

                  if (confirm_button(reset_label.c_str(), ImGui::GetContentRegionAvail().x, message.c_str())) {
                     for (const UniformView &other : uniforms) {
                        bool same_category = other.annotations.ui_category == current_category;
                        bool resets = same_category && !other.annotations.noreset && !other.is_special;

                        if (resets) {
                           runtime->reset_uniform_value(other.handle);
                        }
                     }

                     mark_preset_dirty();
                  }

                  ImGui::EndPopup();
               }
            }
         }
      }

      bool hidden_by_category = category_closed || (!category_visible && !annotations.category_toggle);

      if (hidden_by_category) {
         continue;
      }

      ImGui::PushID(static_cast<int>(index));
      draw_uniform(runtime, uniform);
      ImGui::PopID();
   }
}

// The preset before or after the current one in its folder, wrapping round.
void step_preset(effect_runtime *runtime, int direction)
{
   MenuState &menu = state();
   fs::path current = fs::u8path(current_preset_path(runtime));
   std::vector<fs::path> files = preset_files(current.parent_path());

   if (files.empty()) {
      return;
   }

   auto found = std::find(files.begin(), files.end(), current);
   std::size_t count = files.size();
   std::size_t index = found == files.end() ? 0 : static_cast<std::size_t>(found - files.begin());
   std::size_t next = direction < 0 ? (index + count - 1) % count : (index + 1) % count;

   runtime->set_current_preset_path(files[next].u8string().c_str());
   invalidate_preset_path();
   menu.preset_dirty = false;
   apply_preset_settings(files[next]);
}

// Strips repeated trailing `-export` / `-export-<N>` / ` export <N>` suffixes so
// exporting an already-exported preset never produces `...export 3 export 3 export 2`.
std::string strip_export_suffix(std::string stem)
{
   auto trim_tail = [](std::string &s) {
      while (!s.empty() && (s.back() == ' ' || s.back() == '-' || s.back() == '_')) {
         s.pop_back();
      }
   };
   auto iequals = [](std::string_view a, std::string_view b) {
      if (a.size() != b.size()) return false;
      for (std::size_t i = 0; i < a.size(); ++i) {
         char ca = a[i] >= 'A' && a[i] <= 'Z' ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
         char cb = b[i] >= 'A' && b[i] <= 'Z' ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
         if (ca != cb) return false;
      }
      return true;
   };

   for (int pass = 0; pass < 12; ++pass) {
      trim_tail(stem);
      std::size_t end = stem.size();
      // Optional trailing digits after separator (e.g. `-2` or ` 3`)
      std::size_t digits_start = end;
      while (digits_start > 0 && stem[digits_start - 1] >= '0' && stem[digits_start - 1] <= '9') {
         --digits_start;
      }
      if (digits_start < end && digits_start > 0
          && (stem[digits_start - 1] == '-' || stem[digits_start - 1] == ' ' || stem[digits_start - 1] == '_')) {
         end = digits_start - 1;
      }
      if (end >= 7) {
         const char sep = stem[end - 7];
         const std::string_view word(stem.data() + end - 6, 6);
         if ((sep == '-' || sep == ' ' || sep == '_') && iequals(word, "export")) {
            stem.erase(end - 7);
            continue;
         }
      }
      break;
   }
   trim_tail(stem);
   return stem.empty() ? std::string("PrismShadePreset") : stem;
}

// Copies the current preset into the person's Downloads folder. A modal save
// dialog used to open here, on the game's render thread; that is a shell window
// pumped by the frame that draws the menu, and taking the client down with it is
// not a trade worth a folder picker. One copy_file cannot block the frame.
bool export_preset(effect_runtime *runtime)
{
   MenuState &menu = state();
   const fs::path current = fs::u8path(current_preset_path(runtime));

   if (current.empty()) {
      menu.export_notice_tooltip.clear();
      show_notice(menu.export_notice, "Export failed: no current preset.", true);
      return false;
   }

   save_full_preset(runtime, true);
   invalidate_frame();

   fs::path folder;
   PWSTR downloads = nullptr;
   if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DEFAULT, nullptr, &downloads))
       && downloads != nullptr) {
      folder = downloads;
      CoTaskMemFree(downloads);
   }

   std::error_code error;
   const bool used_downloads = !folder.empty() && fs::is_directory(folder, error);
   if (!used_downloads) {
      folder = current.parent_path();
   }

   const std::string base_stem = strip_export_suffix(current.stem().u8string());
   fs::path target = folder / (base_stem + "-export.ini");
   for (int copy = 2; copy < 1000 && fs::exists(target, error); ++copy) {
      target = folder / (base_stem + "-export-" + std::to_string(copy) + ".ini");
   }

   fs::copy_file(current, target, fs::copy_options::overwrite_existing, error);
   if (error) {
      menu.export_notice_tooltip.clear();
      show_notice(menu.export_notice, "Export failed: " + error.message(), true);
      return false;
   }

   menu.export_notice_tooltip = target.u8string();
   const std::string where = used_downloads ? "Downloads" : "preset folder";
   show_notice(menu.export_notice, "Exported " + target.filename().u8string() + " to " + where, false);
   return true;
}

struct PickResult {
   HRESULT result = S_OK;
   std::vector<fs::path> files;
};

// The Explorer file picker, owned by the overlay's window so it stays above
// the overlay, which is topmost over the game. It opens in Downloads until
// Windows remembers the folder last picked from.
PickResult pick_preset_files(HWND owner)
{
   PickResult picked;
   HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
   IFileOpenDialog *dialog = nullptr;
   picked.result = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));

   if (SUCCEEDED(picked.result)) {
      const COMDLG_FILTERSPEC filters[] = {
         {L"PrismShade presets (*.ini, *.txt)", L"*.ini;*.txt"},
         {L"All files (*.*)", L"*.*"},
      };
      FILEOPENDIALOGOPTIONS options = 0;
      IShellItem *downloads = nullptr;

      dialog->GetOptions(&options);
      dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST | FOS_ALLOWMULTISELECT);
      dialog->SetFileTypes(2, filters);
      dialog->SetTitle(kImportTitle);
      dialog->SetOkButtonLabel(L"Import");

      if (SUCCEEDED(SHCreateItemFromParsingName(L"shell:Downloads", nullptr, IID_PPV_ARGS(&downloads)))) {
         dialog->SetDefaultFolder(downloads);
         downloads->Release();
      }

      picked.result = dialog->Show(owner);
      IShellItemArray *items = nullptr;
      bool chose = SUCCEEDED(picked.result) && SUCCEEDED(dialog->GetResults(&items));

      if (chose) {
         DWORD count = 0;
         items->GetCount(&count);

         for (DWORD index = 0; index < count; index++) {
            IShellItem *item = nullptr;
            PWSTR path = nullptr;

            if (FAILED(items->GetItemAt(index, &item))) {
               continue;
            }

            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
               picked.files.emplace_back(path);
               CoTaskMemFree(path);
            }

            item->Release();
         }

         items->Release();
      }

      dialog->Release();
   }

   if (SUCCEEDED(apartment)) {
      CoUninitialize();
   }

   return picked;
}

// The picker thread holds a reference to this module and drops it as it
// exits, so PrismShade unloading the add-on while the picker is open cannot
// unmap the code the thread is running.
DWORD WINAPI preset_picker_thread(LPVOID parameter)
{
   HMODULE module = static_cast<HMODULE>(parameter);
   PresetImport &picker = state().preset_import;
   picker.thread_id.store(GetCurrentThreadId());

   PickResult picked = pick_preset_files(picker.owner);
   picker.result = picked.result;
   picker.chosen = std::move(picked.files);
   picker.finished.store(true, std::memory_order_release);

   FreeLibraryAndExitThread(module, 0);
}

void log_import(prism::log::level level, const std::string &line)
{
   prism::log::message(level, ("Preset import: " + line).c_str());
}

void show_notice(Notice &notice, const std::string &text, bool is_problem)
{
   notice.text = text;
   notice.is_problem = is_problem;
   notice.until = ImGui::GetTime() + kNoticeSeconds;
}

bool notice_showing(const Notice &notice)
{
   return !notice.text.empty() && ImGui::GetTime() < notice.until;
}

// The pass-order recording switch is a file in %TEMP%, because the writer lives
// inside the client and the client only ever reads one flag: the stub in the
// game process looks for this name and records while it exists.
void sync_pass_order_flag(const Prefs &prefs)
{
   wchar_t folder[MAX_PATH]{};
   if (GetTempPathW(MAX_PATH, folder) == 0) return;
   const std::wstring path = std::wstring(folder) + L"prismshade-pass-order.flag";

   if (prefs.pass_order_log) {
      HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
   } else {
      DeleteFileW(path.c_str());
   }
}

void draw_notice_text(const char *text, bool is_problem)
{
   ImGui::PushStyleColor(ImGuiCol_Text, is_problem ? palette().warning : palette().text_disabled);
   ImGui::PushTextWrapPos();
   ImGui::TextUnformatted(text);
   ImGui::PopTextWrapPos();
   ImGui::PopStyleColor();
}

void draw_notice(const Notice &notice)
{
   if (notice_showing(notice)) {
      draw_notice_text(notice.text.c_str(), notice.is_problem);
   }
}

void set_import_notice(const std::string &text, bool is_problem)
{
   show_notice(state().preset_import.notice, text, is_problem);
}

void start_preset_import(effect_runtime *runtime)
{
   PresetImport &picker = state().preset_import;

   if (picker.picking) {
      return;
   }

   HMODULE module = nullptr;
   bool referenced = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, kImportTitle, &module) != FALSE;

   if (!referenced) {
      set_import_notice("Windows could not open the file picker.", true);
      log_import(prism::log::level::error, "GetModuleHandleExW failed with error " + std::to_string(GetLastError()) + ".");
      return;
   }

   picker.owner = static_cast<HWND>(runtime->get_hwnd());
   picker.result = S_OK;
   picker.chosen.clear();
   picker.finished.store(false);
   picker.thread_id.store(0);
   picker.picking = true;

   HANDLE thread = CreateThread(nullptr, 0, preset_picker_thread, module, 0, nullptr);

   if (thread == nullptr) {
      picker.picking = false;
      FreeLibrary(module);
      set_import_notice("Windows could not open the file picker.", true);
      log_import(prism::log::level::error, "CreateThread failed with error " + std::to_string(GetLastError()) + ".");
      return;
   }

   CloseHandle(thread);
   log_import(prism::log::level::info, "opened the file picker.");
}

std::string refusal(PresetCheck check, const fs::path &file)
{
   std::string name = "'" + file.filename().u8string() + "'";

   switch (check) {
      case PresetCheck::too_large:
         return name + " is too large to be a PrismShade preset.";
      case PresetCheck::not_a_preset:
         return name + " is not a PrismShade preset: it has no Techniques line and no effect sections.";
      default:
         return "Could not read " + name + ".";
   }
}

// The same picker with effect filters. Effects and their shared headers go into the
// folder PrismShade already scans, and the chain is reloaded so the file appears in the
// list without a restart.
PickResult pick_effect_files(HWND owner)
{
   PickResult picked;
   HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
   IFileOpenDialog *dialog = nullptr;
   picked.result = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));

   if (SUCCEEDED(picked.result)) {
      const COMDLG_FILTERSPEC filters[] = {
         {L"PrismShade effects (*.fx, *.fxh)", L"*.fx;*.fxh"},
         {L"Effect shaders (*.fx)", L"*.fx"},
         {L"Shared headers (*.fxh)", L"*.fxh"},
      };
      FILEOPENDIALOGOPTIONS options = 0;
      IShellItem *downloads = nullptr;

      dialog->GetOptions(&options);
      dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST | FOS_ALLOWMULTISELECT);
      dialog->SetFileTypes(3, filters);
      dialog->SetTitle(L"Import effects");
      dialog->SetOkButtonLabel(L"Import");

      if (SUCCEEDED(SHCreateItemFromParsingName(L"shell:Downloads", nullptr, IID_PPV_ARGS(&downloads)))) {
         dialog->SetDefaultFolder(downloads);
         downloads->Release();
      }

      picked.result = dialog->Show(owner);
      IShellItemArray *items = nullptr;
      bool chose = SUCCEEDED(picked.result) && SUCCEEDED(dialog->GetResults(&items));

      if (chose) {
         DWORD count = 0;
         items->GetCount(&count);

         for (DWORD index = 0; index < count; index++) {
            IShellItem *item = nullptr;
            PWSTR path = nullptr;

            if (FAILED(items->GetItemAt(index, &item))) {
               continue;
            }

            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
               picked.files.emplace_back(path);
               CoTaskMemFree(path);
            }

            item->Release();
         }

         items->Release();
      }

      dialog->Release();
   }

   if (SUCCEEDED(apartment)) {
      CoUninitialize();
   }

   return picked;
}

// Copies chosen .fx/.fxh into the shader folder, then reloads. A file already there
// is left alone: someone importing their own copy should not silently replace an
// effect the preset depends on.
void import_effects(effect_runtime *runtime, const std::vector<fs::path> &files)
{
   MenuState &menu = state();
   // Outside the kit on purpose: an update replaces the kit, and nobody should lose
   // their own effects to a version bump. The controller puts this folder on PrismShade's
   // search path when it writes the config.
   wchar_t profile[32768]{};
   fs::path folder = menu.addon_directory / "prismshade-shaders" / "Shaders";
   if (GetEnvironmentVariableW(L"LOCALAPPDATA", profile, 32768) > 0) {
      folder = fs::path(profile) / "PrismShade" / "user-effects";
   }
   std::error_code created;
   fs::create_directories(folder, created);

   std::size_t copied = 0;
   std::size_t present = 0;
   std::string problem;

   for (const fs::path &source : files) {
      std::string extension = source.extension().u8string();
      std::transform(extension.begin(), extension.end(), extension.begin(),
         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

      if (extension != ".fx" && extension != ".fxh") {
         problem = problem.empty() ? "'" + source.filename().u8string() + "' is not an .fx or .fxh file." : problem;
         continue;
      }

      const fs::path target = folder / source.filename();
      std::error_code exists_error;
      if (fs::exists(target, exists_error) && !exists_error) {
         present++;
         continue;
      }

      std::error_code error;
      fs::copy_file(source, target, fs::copy_options::none, error);

      if (error) {
         problem = "Could not copy '" + source.filename().u8string() + "': " + error.message();
         continue;
      }

      copied++;
   }

   if (copied > 0) {
      runtime->reload_effect_next_frame(nullptr);
      invalidate_frame();
   }

   std::string notice;
   if (copied > 0) {
      notice = "Imported " + std::to_string(copied) + (copied == 1 ? " effect." : " effects.");
   }
   if (present > 0) {
      notice += (notice.empty() ? "" : " ") + std::to_string(present) + " already in the shaders folder.";
   }
   if (!problem.empty()) {
      notice += (notice.empty() ? "" : " ") + problem;
   }
   if (notice.empty()) {
      notice = "Nothing chosen.";
   }

   state().effect_import_notice = notice;
   state().effect_import_notice_at = ImGui::GetTime();

   prism::log::message(prism::log::level::info, ("Effect import: " + notice).c_str());
}

DWORD WINAPI effect_picker_thread(LPVOID parameter)
{
   HMODULE module = static_cast<HMODULE>(parameter);
   MenuState &menu = state();
   menu.effect_import_thread_id.store(GetCurrentThreadId());

   PickResult picked = pick_effect_files(menu.effect_import_owner);
   menu.effect_import_result = picked.result;
   menu.effect_import_files = std::move(picked.files);
   menu.effect_import_finished.store(true, std::memory_order_release);

   FreeLibraryAndExitThread(module, 0);
   return 0;
}

// Runs the picker on its own thread so the overlay keeps presenting while Explorer is
// open; the drawing thread does the copying when it reports back.
void start_effect_import(effect_runtime *runtime)
{
   MenuState &menu = state();

   if (menu.effect_import_running) {
      return;
   }

   HMODULE module = nullptr;
   bool referenced = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
      reinterpret_cast<LPCWSTR>(&effect_picker_thread), &module) != FALSE;

   if (!referenced) {
      menu.effect_import_notice = "Windows could not open the file picker.";
      menu.effect_import_notice_at = ImGui::GetTime();
      return;
   }

   menu.effect_import_owner = static_cast<HWND>(runtime->get_hwnd());
   menu.effect_import_result = S_OK;
   menu.effect_import_files.clear();
   menu.effect_import_finished.store(false);
   menu.effect_import_thread_id.store(0);
   menu.effect_import_running = true;

   HANDLE thread = CreateThread(nullptr, 0, effect_picker_thread, module, 0, nullptr);

   if (thread == nullptr) {
      menu.effect_import_running = false;
      menu.effect_import_thread_id.store(0);
      FreeLibrary(module);
      menu.effect_import_notice = "Windows could not open the file picker.";
      menu.effect_import_notice_at = ImGui::GetTime();
      return;
   }

   CloseHandle(thread);
}

// Called every frame: finishes an import that the picker thread completed.
void poll_effect_import(effect_runtime *runtime)
{
   MenuState &menu = state();

   if (!menu.effect_import_running || !menu.effect_import_finished.load(std::memory_order_acquire)) {
      return;
   }

   menu.effect_import_running = false;
   menu.effect_import_thread_id.store(0);

   if (SUCCEEDED(menu.effect_import_result) && !menu.effect_import_files.empty()) {
      import_effects(runtime, menu.effect_import_files);
   }

   menu.effect_import_files.clear();
}

// Copies each chosen preset into the folder the picker lists, then loads the
// first one. A preset already there is loaded without a second copy.
void import_presets(effect_runtime *runtime, const std::vector<fs::path> &files)
{
   MenuState &menu = state();
   fs::path current = fs::u8path(current_preset_path(runtime));
   fs::path folder = current.empty() ? menu.addon_directory : current.parent_path();
   std::vector<fs::path> imported;
   std::size_t already_present = 0;
   std::string problem;

   for (const fs::path &source : files) {
      std::string contents;
      PresetCheck check = read_preset(source, contents);

      if (check != PresetCheck::ok) {
         problem = refusal(check, source);
         log_import(prism::log::level::warning, problem);
         continue;
      }

      ImportTarget target = import_target(folder, source, contents);

      if (target.path.empty()) {
         problem = "Every name for '" + source.filename().u8string() + "' is taken in the presets folder.";
         log_import(prism::log::level::warning, problem);
         continue;
      }

      if (target.already_present) {
         already_present++;
      } else {
         std::error_code error;
         fs::copy_file(source, target.path, fs::copy_options::none, error);

         if (error) {
            problem = "Could not copy '" + source.filename().u8string() + "' into the presets folder: " + error.message();
            log_import(prism::log::level::warning, problem);
            continue;
         }
      }

      std::string how = target.already_present ? "' is already in the presets folder as '" : "' copied to '";
      log_import(prism::log::level::info, "'" + source.u8string() + how + target.path.u8string() + "'.");
      imported.push_back(target.path);
   }

   if (imported.empty()) {
      if (!problem.empty()) {
         set_import_notice(problem, true);
      }

      return;
   }

   runtime->set_current_preset_path(imported.front().u8string().c_str());
   invalidate_preset_path();
   menu.preset_dirty = false;
   apply_preset_settings(imported.front());
   log_import(prism::log::level::info, "loaded '" + imported.front().u8string() + "'.");

   std::string loaded = imported.front().stem().u8string();
   bool single = imported.size() == 1;
   bool single_already_present = single && already_present == 1;
   std::string summary;

   if (single_already_present) {
      summary = loaded + " is already in your presets; loaded it.";
   } else if (single) {
      summary = "Imported " + loaded + " into your presets and loaded it.";
   } else {
      summary = "Imported " + std::to_string(imported.size()) + " presets and loaded " + loaded + ".";
   }

   if (!problem.empty()) {
      summary += " " + problem;
   }

   set_import_notice(summary, !problem.empty());
}

// Runs every frame: once the picker closes, imports what it returned.
void finish_preset_import(effect_runtime *runtime)
{
   PresetImport &picker = state().preset_import;
   bool picker_closed = picker.picking && picker.finished.load(std::memory_order_acquire);

   if (!picker_closed) {
      return;
   }

   picker.picking = false;
   picker.thread_id.store(0);

   bool cancelled = picker.result == HRESULT_FROM_WIN32(ERROR_CANCELLED);
   bool failed = FAILED(picker.result) && !cancelled;

   if (failed) {
      char code[16]{};
      std::snprintf(code, sizeof(code), "0x%08lX", static_cast<unsigned long>(picker.result));
      std::string problem = std::string("Windows could not show the file picker (") + code + ").";
      set_import_notice(problem, true);
      log_import(prism::log::level::error, problem);
   } else if (cancelled) {
      log_import(prism::log::level::info, "the file picker was closed without a choice.");
   }

   std::vector<fs::path> chosen = std::move(picker.chosen);
   picker.chosen.clear();

   if (!chosen.empty()) {
      import_presets(runtime, chosen);
   }
}

BOOL CALLBACK close_picker_window(HWND window, LPARAM)
{
   PostMessageW(window, WM_CLOSE, 0, 0);

   return TRUE;
}

// One line under the preset bar: what the last import did, or that the
// picker is waiting.
void import_notice()
{
   PresetImport &picker = state().preset_import;

   if (picker.picking) {
      draw_notice_text("Choose presets in the Import custom presets window.", false);
   } else {
      draw_notice(picker.notice);
   }
}

// The overflow menu beside the preset picker: the less-used actions live here
// so Home keeps one slim toolbar.
void preset_menu_popup(effect_runtime *runtime, float menu_width)
{
   MenuState &menu = state();
   ImGui::SetNextItemWidth(menu_width);
   const bool submitted = ImGui::InputTextWithHint("##new_preset_name", "New preset name...",
                                                   menu.new_preset_name, sizeof(menu.new_preset_name),
                                                   ImGuiInputTextFlags_EnterReturnsTrue);
   if (submitted || material_button(MS_ICON_PLUS " Create preset##create_preset", ImVec2(menu_width, 0.0f))) {
      if (create_new_preset(runtime, menu.new_preset_name)) {
         ImGui::CloseCurrentPopup();
      }
   }
   ImGui::SetItemTooltip("Create a new preset saving all active FX, sliders, DLSS/FrameGen, Ray Tracing, and Weather.");

   shell_divider();

   if (material_button("Save preset##save_preset", ImVec2(menu_width, 0.0f))) {
      save_full_preset(runtime, true);
      const fs::path current = fs::u8path(current_preset_path(runtime));
      menu.export_notice_tooltip = current.u8string();
      show_notice(menu.export_notice,
                  current.empty() ? std::string("Preset saved") : ("Saved " + current.filename().u8string() + " (FX + settings)"), false);
      ImGui::CloseCurrentPopup();
   }

   ImGui::SetItemTooltip("Save effects, sliders, DLSS/FrameGen, Ray Tracing, and Weather to the active preset.");

   if (material_button("Reload effects", ImVec2(menu_width, 0.0f))) {
      runtime->reload_effect_next_frame(nullptr);
      invalidate_frame();
   }

   ImGui::SetItemTooltip("Load newly installed effects and retry shaders that failed to compile.");

   ImGui::BeginDisabled(state().effect_import_running);

   if (material_button("Import .fx", ImVec2(menu_width, 0.0f))) {
      start_effect_import(runtime);
   }

   ImGui::EndDisabled();
   ImGui::SetItemTooltip("Copy your own .fx or .fxh files into the shaders folder and reload the chain.");

   shell_divider();

   bool picking = state().preset_import.picking;

   ImGui::BeginDisabled(picking);

   if (material_button(MS_ICON_PLUS " Import presets##import_presets", ImVec2(menu_width, 0.0f))) {
      start_preset_import(runtime);
   }

   ImGui::EndDisabled();

   if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled) && ImGui::BeginTooltip()) {
      ImGui::TextUnformatted(picking ? "Choose presets in the window that opened." : "Import custom presets.");
      ImGui::EndTooltip();
   }

   if (material_button("Export##export_preset", ImVec2(menu_width, 0.0f))) {
      export_preset(runtime);
   }

   ImGui::SetItemTooltip("Export the current preset to your Downloads folder.");

   if (material_button(MS_ICON_REFRESH " Reload preset & effects##reload", ImVec2(menu_width, 0.0f))) {
      state().duplicate_scan.stale = true;
      runtime->reload_effect_next_frame(nullptr);
      invalidate_frame();
   }

   ImGui::SetItemTooltip("Load the preset and every effect again, including effects added since PrismShade started.");

   bool effect_notice = !state().effect_import_notice.empty()
      && ImGui::GetTime() - state().effect_import_notice_at < kNoticeSeconds;
   bool notice_active = state().preset_import.picking || notice_showing(state().preset_import.notice)
      || notice_showing(state().export_notice) || effect_notice;

   if (notice_active) {
      shell_divider();
      import_notice();
      draw_notice(state().export_notice);

      if (effect_notice) {
         draw_notice_text(state().effect_import_notice.c_str(), false);
      }
   }
}

// Formats raw preset filenames cleanly for display (`PrismShadePreset` -> `PrismShade Preset`).
std::string pretty_preset_name(const std::string &raw)
{
   if (raw.empty()) return "Default Preset";
   std::string out;
   out.reserve(raw.size() + 6);
   for (std::size_t i = 0; i < raw.size(); ++i) {
      const char ch = raw[i];
      if (ch == '_' || ch == '-') {
         if (!out.empty() && out.back() != ' ') out.push_back(' ');
         continue;
      }
      const bool is_upper = ch >= 'A' && ch <= 'Z';
      if (is_upper && !out.empty() && out.back() != ' ') {
         const char prev = raw[i - 1];
         const bool prev_lower = prev >= 'a' && prev <= 'z';
         const bool prev_digit = prev >= '0' && prev <= '9';
         const bool next_lower = (i + 1 < raw.size()) && raw[i + 1] >= 'a' && raw[i + 1] <= 'z';
         const bool prev_upper = prev >= 'A' && prev <= 'Z';
         if (prev_lower || prev_digit || (prev_upper && next_lower)) {
            out.push_back(' ');
         }
      }
      out.push_back(ch);
   }
   // Keep the PrismShade brand name intact (`PrismShadePreset` -> `PrismShade Preset`).
   for (std::size_t pos = 0; (pos = out.find("Prism Shade", pos)) != std::string::npos; ) {
      out.replace(pos, 11, "PrismShade");
      pos += 10;
   }
   return out;
}

bool is_depth_effect(const TechniqueView &t)
{
   auto contains_ci = [](const std::string &haystack, const char *needle) {
      if (haystack.empty()) return false;
      std::string low = haystack;
      for (char &c : low) {
         if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
      }
      return low.find(needle) != std::string::npos;
   };
   static const char *const kDepthHints[] = {
      "ssr", "mxao", "ssao", "hbao", "rtgi", "dof", "depth", "fog", "mist",
      "ambient occlusion", "screen space reflection", "depth of field"
   };
   for (const char *hint : kDepthHints) {
      if (contains_ci(t.name, hint) || contains_ci(t.label, hint)
          || contains_ci(t.effect_name, hint) || contains_ci(t.tooltip, hint)) {
         return true;
      }
   }
   return false;
}

// Cozy Material 3 Expressive preset row: `<` `>` circular tonal buttons,
// rounded preset picker pill (`PrismShade Preset ⌄`), and `+` tools button.
void preset_row(effect_runtime *runtime, const FrameData &, bool)
{
   MenuState &menu = state();
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const float avail_w = ImGui::GetContentRegionAvail().x;
   const float ctrl_h = 32.0f * dp;
   const float gap = 7.0f * dp;
   const ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();

   const fs::path current = fs::u8path(current_preset_path(runtime));
   const std::string name = current.empty() ? std::string("Choose a preset")
                                            : pretty_preset_name(current.stem().u8string());
   const ImVec2 origin = ImGui::GetCursorScreenPos();

   // 1. `<` and `>` circular tonal steppers.
   if (shell_arrow_button("##previous_preset", ImGuiDir_Left, ImVec2(ctrl_h, ctrl_h))) {
      step_preset(runtime, -1);
   }
   ImGui::SetItemTooltip("Previous preset");

   ImGui::SameLine(0.0f, gap);
   if (shell_arrow_button("##next_preset", ImGuiDir_Right, ImVec2(ctrl_h, ctrl_h))) {
      step_preset(runtime, 1);
   }
   ImGui::SetItemTooltip("Next preset");

   // 2. Pill-rounded Preset picker dropdown.
   const float plus_w = ctrl_h;
   const float picker_w = std::max(100.0f * dp, avail_w - ctrl_h * 2.0f - plus_w - gap * 3.0f);
   ImGui::SameLine(0.0f, gap);
   const ImVec2 pmin = ImGui::GetCursorScreenPos();
   const ImVec2 pmax(pmin.x + picker_w, pmin.y + ctrl_h);
   if (ImGui::InvisibleButton("##preset_hero", ImVec2(picker_w, ctrl_h), ImGuiButtonFlags_EnableNav)) {
      ImGui::OpenPopup("##preset_picker_popup");
   }
   const bool hovered = ImGui::IsItemHovered();
   const bool open = ImGui::IsPopupOpen("##preset_picker_popup");
   if (hovered) {
      ImGui::SetTooltip("Switch preset");
   }
   const float pr = std::clamp(11.0f * dp * surface.rounding, 0.0f, ctrl_h * 0.5f);
   shell_gradient_fill(draw, pmin, pmax, hovered || open ? surface.card_high : surface.recess, pr, 0, false, 0.26f);

   // Subtle right chevron cap matching the reference's cohesive dropdown.
   const float cap_w = 30.0f * dp;
   const ImVec2 cmin(pmax.x - cap_w, pmin.y);
   shell_gradient_fill(draw, cmin, pmax, surface.button, pr, ImDrawFlags_RoundCornersRight, true, 0.30f);
   const ImVec2 cc(cmin.x + cap_w * 0.5f, pmin.y + ctrl_h * 0.5f);
   const float cr = 3.8f * dp;
   const ImVec2 tri[3] = {ImVec2(cc.x - cr * 1.15f, cc.y - cr * 0.55f), ImVec2(cc.x + cr * 1.15f, cc.y - cr * 0.55f),
                          ImVec2(cc.x, cc.y + cr * 0.75f)};
   draw->AddConvexPolyFilled(tri, 3, ImGui::GetColorU32(surface.on_button));

   const float text_left = pmin.x + 12.0f * dp;
   const float text_right = cmin.x - 8.0f * dp;
   const float text_inner = std::max(0.0f, text_right - text_left);
   const float name_w = shell_bold_font()->CalcTextSizeA(13.8f * dp, FLT_MAX, 0.0f, name.c_str()).x;
   const float name_x = text_left + std::max(0.0f, (text_inner - name_w) * 0.5f);
   draw->PushClipRect(ImVec2(text_left, pmin.y), ImVec2(std::max(text_left + 4.0f, text_right), pmax.y), true);
   draw->AddText(shell_bold_font(), 13.8f * dp, ImVec2(name_x, pmin.y + (ctrl_h - 13.8f * dp) * 0.5f),
                 ImGui::GetColorU32(surface.text), name.c_str());
   draw->PopClipRect();

   if (ImGui::BeginPopup("##preset_picker_popup")) {
      if (ImGui::IsWindowAppearing()) {
         menu.preset_files = preset_files(current.parent_path());
      }
      if (menu.preset_files.empty()) {
         ImGui::TextDisabled("No presets in %s", current.parent_path().u8string().c_str());
      }
      for (const fs::path &file : menu.preset_files) {
         bool is_current = file == current;
         std::string pretty = pretty_preset_name(file.stem().u8string());
         if (ImGui::Selectable(pretty.c_str(), is_current)) {
            runtime->set_current_preset_path(file.u8string().c_str());
            invalidate_preset_path();
            menu.preset_dirty = false;
            apply_preset_settings(file);
         }
      }
      ImGui::EndPopup();
   }

   // 3. Circular tonal `+` button (opens Preset tools: Import, Export, Import .fx, Reload).
   ImGui::SameLine(0.0f, gap);
   const ImVec2 bmin = ImGui::GetCursorScreenPos();
   const ImVec2 bmax(bmin.x + plus_w, bmin.y + ctrl_h);
   if (ImGui::InvisibleButton("##preset_plus", ImVec2(plus_w, ctrl_h), ImGuiButtonFlags_EnableNav)) {
      ImGui::OpenPopup("##preset_more");
   }
   const bool phov = ImGui::IsItemHovered();
   const bool pheld = ImGui::IsItemActive();
   const ImVec2 pc((bmin.x + bmax.x) * 0.5f, (bmin.y + bmax.y) * 0.5f);
   shell_gradient_circle(draw, pc, ctrl_h * 0.5f, surface.button, 24, 0.30f);
   if (phov || pheld) {
      draw->AddCircleFilled(pc, ctrl_h * 0.5f,
                            ImGui::GetColorU32(with_alpha(surface.on_button, pheld ? kMSStatePressed : kMSStateHover)), 24);
   }
   const float arm = 4.6f * dp;
   const ImU32 pink = ImGui::GetColorU32(surface.on_button);
   draw->AddLine(ImVec2(pc.x - arm, pc.y), ImVec2(pc.x + arm, pc.y), pink, 1.7f * dp);
   draw->AddLine(ImVec2(pc.x, pc.y - arm), ImVec2(pc.x, pc.y + arm), pink, 1.7f * dp);
   ImGui::SetItemTooltip("Preset tools: Import presets, Export, Import .fx, Reload");

   if (ImGui::BeginPopup("##preset_more")) {
      preset_menu_popup(runtime, font * 15.0f);
      ImGui::EndPopup();
   }

   (void)origin;
}

// Places `moved` where `target` is in PrismShade's render order, which the
// preset saves as its technique sorting.
void move_effect(effect_runtime *runtime, const FrameData &frame, std::uint64_t moved, std::uint64_t target)
{
   std::vector<std::uint64_t> order;
   order.reserve(frame.techniques.size());

   for (const TechniqueView &technique : frame.techniques) {
      order.push_back(technique.handle.handle);
   }

   std::vector<std::uint64_t> moved_order = move_in_order(order, moved, target);

   if (moved_order == order) {
      return;
   }

   std::vector<effect_technique> handles;
   handles.reserve(moved_order.size());

   for (std::uint64_t id : moved_order) {
      handles.push_back(effect_technique{id});
   }

   runtime->reorder_techniques(handles.size(), handles.data());
   mark_preset_dirty();
   invalidate_frame();
}

// Turns the effects off and takes them off the list; their settings stay in
// the preset, and Add effect or the notice's Undo brings them back.
void remove_effects(effect_runtime *runtime, const std::vector<const TechniqueView *> &techniques)
{
   MenuState &menu = state();
   Removal &removal = menu.removal;
   removal.effects.clear();
   removal.preset = current_preset_path(runtime);

   for (const TechniqueView *technique : techniques) {
      RemovedEffect removed;
      removed.effect_name = technique->effect_name;
      removed.technique_name = technique->name;
      removed.was_enabled = technique->enabled;
      removal.effects.push_back(removed);

      if (technique->enabled) {
         runtime->set_technique_state(technique->handle, false);
      }

      menu.list.remove(technique->handle.handle);
   }

   bool single = techniques.size() == 1;
   std::string text = single ? "Removed " + techniques.front()->label + "."
                             : "Removed " + std::to_string(techniques.size()) + " effects that were off.";
   show_notice(removal.notice, text, false);
   mark_preset_dirty();
   invalidate_frame();
}

void undo_removal(effect_runtime *runtime)
{
   MenuState &menu = state();
   Removal &removal = menu.removal;
   bool same_preset = removal.preset == current_preset_path(runtime);

   if (same_preset) {
      for (const RemovedEffect &removed : removal.effects) {
         effect_technique technique = runtime->find_technique(removed.effect_name.c_str(), removed.technique_name.c_str());

         if (technique.handle == 0) {
            continue;
         }

         menu.list.restore(technique.handle);

         if (removed.was_enabled) {
            runtime->set_technique_state(technique, true);
         }
      }

      mark_preset_dirty();
      invalidate_frame();
   }

   removal.effects.clear();
   removal.notice.until = 0.0;
}

// The slim inline row under the toolbar after a removal, with its Undo.
void removal_notice(effect_runtime *runtime)
{
   Removal &removal = state().removal;

   if (!notice_showing(removal.notice)) {
      return;
   }

   ShellBanner banner = shell_banner("##removal_notice", removal.notice.text.c_str(), "Undo", palette().accent, false,
                                     removal.notice.text.c_str());

   if (banner.action) {
      undo_removal(runtime);
   }
}

// The right-click menu of one effect row.
void effect_menu(effect_runtime *runtime, const FrameData &frame, const TechniqueView &technique)
{
   std::uint64_t id = technique.handle.handle;
   std::uint64_t above = listed_neighbor(frame.listed, id, -1);
   std::uint64_t below = listed_neighbor(frame.listed, id, 1);

   ImGui::TextUnformatted(technique.label.c_str());
   ImGui::TextDisabled("%s", technique.effect_name.c_str());
   ImGui::Separator();

   if (ImGui::MenuItem(technique.enabled ? "Turn off" : "Turn on", nullptr, false, true)) {
      runtime->set_technique_state(technique.handle, !technique.enabled);
      mark_preset_dirty();
      invalidate_frame();
   }

   const std::vector<UniformView> &uniforms = cached_uniforms(runtime, technique.effect_name);
   bool has_settings = has_editable_settings(uniforms);

   // A second step, since a reset cannot be undone.
   if (ImGui::BeginMenu("Reset settings", has_settings)) {
      std::string confirm = "Reset every setting of " + technique.effect_name;

      if (ImGui::MenuItem(confirm.c_str(), nullptr, false, true)) {
         for (const UniformView &uniform : uniforms) {
            if (!uniform.is_special) {
               runtime->reset_uniform_value(uniform.handle);
            }
         }

         mark_preset_dirty();
         invalidate_frame();
      }

      ImGui::EndMenu();
   }

   ImGui::Separator();

   if (ImGui::MenuItem("Move up", nullptr, false, above != 0)) {
      move_effect(runtime, frame, id, above);
   }

   if (ImGui::MenuItem("Move down", nullptr, false, below != 0)) {
      move_effect(runtime, frame, id, below);
   }

   if (ImGui::MenuItem("Move to top", nullptr, false, above != 0)) {
      move_effect(runtime, frame, id, frame.listed.front());
   }

   if (ImGui::MenuItem("Move to bottom", nullptr, false, below != 0)) {
      move_effect(runtime, frame, id, frame.listed.back());
   }

   ImGui::Separator();
   ImGui::PushStyleColor(ImGuiCol_Text, palette().danger);
   bool remove = ImGui::MenuItem("Remove", nullptr, false, true);
   ImGui::PopStyleColor();
   ImGui::SetItemTooltip("Turns it off and takes it off this list. Add effect brings it back with its settings.");

   if (remove) {
      remove_effects(runtime, {&technique});
   }

   std::vector<const TechniqueView *> off;

   for (std::uint64_t listed : frame.listed) {
      auto found = frame.index_by_handle.find(listed);

      if (found != frame.index_by_handle.end() && !frame.techniques[found->second].enabled) {
         off.push_back(&frame.techniques[found->second]);
      }
   }

   if (!off.empty()) {
      std::string label = "Remove effects that are off (" + std::to_string(off.size()) + ")";

      ImGui::PushStyleColor(ImGuiCol_Text, palette().danger);
      bool remove_off = ImGui::MenuItem(label.c_str(), nullptr, false, true);
      ImGui::PopStyleColor();
      ImGui::SetItemTooltip("Takes every effect that is off off this list.");

      if (remove_off) {
         remove_effects(runtime, off);
      }
   }
}

bool performance_mode(effect_runtime *runtime);

void draw_effect_settings_drawer(effect_runtime *runtime, const TechniqueView &technique,
                                 std::unordered_set<std::string> &effects_drawn)
{
   bool drawn_above = effects_drawn.find(technique.effect_name) != effects_drawn.end();

   shell_settings_begin();

   if (!technique.effect_name.empty()) {
      ImGui::TextDisabled("Shader file: %s", technique.effect_name.c_str());
      ImGui::Spacing();
   }

   if (drawn_above) {
      ImGui::PushTextWrapPos();
      ImGui::TextDisabled("Its settings are above, with the rest of %s.", technique.effect_name.c_str());
      ImGui::PopTextWrapPos();
   } else if (performance_mode(runtime)) {
      effects_drawn.insert(technique.effect_name);
      ImGui::PushTextWrapPos();
      ImGui::TextDisabled("Performance mode has built these settings into the effect at their saved values. Turn it off "
                          "at the bottom of this page to change them.");
      ImGui::PopTextWrapPos();
   } else {
      effects_drawn.insert(technique.effect_name);
      const std::vector<UniformView> &uniforms = cached_uniforms(runtime, technique.effect_name);
      bool has_settings = has_editable_settings(uniforms);

      if (has_settings) {
         draw_effect_uniforms(runtime, uniforms);
      } else {
         ImGui::TextDisabled("This effect has no settings.");
      }
   }

   shell_settings_end();
}

// `has_twin` when PrismShade loaded the same file name from another folder too,
// so another row carries the same file and technique name.
bool effect_row(effect_runtime *runtime, const FrameData &frame, const TechniqueView &technique, bool has_twin,
                bool listed, bool show_settings, std::unordered_set<std::string> &effects_drawn,
                float explicit_width = 0.0f, bool master_detail = false)
{
   MenuState &menu = state();
   std::uint64_t id = technique.handle.handle;

   ImGui::PushID(technique.effect_name.c_str());
   ImGui::PushID(technique.name.c_str());

   if (has_twin) {
      ImGui::PushID(reinterpret_cast<const void *>(static_cast<std::uintptr_t>(id)));
   }

   ImVec2 row_start = ImGui::GetCursorScreenPos();
   bool enabled = technique.enabled;
   bool removed = false;
   bool clicked_select = false;
   const bool depth_ready = menu.depth == DepthSource::validated || menu.depth == DepthSource::candidate;
   const bool depth_warning = !depth_ready && enabled && is_depth_effect(technique);
   const bool selected = master_detail && menu.inspected_effect == id;

   bool open = shell_list_row(technique.label.c_str(), technique.effect_name.c_str(), &enabled, listed,
                              listed ? &removed : nullptr, menu.collapse_requested, depth_warning, explicit_width,
                              master_detail, selected, &clicked_select);
   if (clicked_select) {
      menu.inspected_effect = id;
   }
   if (enabled != technique.enabled) {
      runtime->set_technique_state(technique.handle, enabled);
      mark_preset_dirty();
      invalidate_frame();
      if (master_detail) {
         menu.inspected_effect = id;
      }
   }
   if (removed) {
      remove_effects(runtime, {&technique});
   }

   ImVec2 row_end = ImGui::GetItemRectMax();
   bool dragging_any = menu.dragging != 0;

   if (!dragging_any && ImGui::BeginItemTooltip()) {
      if (!technique.tooltip.empty()) {
         ImGui::TextUnformatted(technique.tooltip.c_str());
         ImGui::Spacing();
      }

      if (depth_warning) {
         ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
         ImGui::TextUnformatted("Scene depth is unavailable — this effect won't be visible until depth is active.");
         ImGui::PopStyleColor();
         ImGui::Spacing();
      }

      ImGui::TextDisabled("%s", technique.effect_name.c_str());

      if (has_twin) {
         ImGui::TextDisabled("PrismShade loads this file from two folders; Keep one copy of each fixes that.");
      }

      ImGui::TextDisabled("Drag to move it, right-click for more.");
      ImGui::EndTooltip();
   }

   if (listed && ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceNoHoldToOpenOthers)) {
      ImGui::SetDragDropPayload(kEffectPayload, &id, sizeof(id), ImGuiCond_Once);
      menu.dragging = id;
      ImGui::TextUnformatted(technique.label.c_str());
      ImGui::EndDragDropSource();
   }

   if (listed && ImGui::BeginDragDropTarget()) {
      ImGuiDragDropFlags accept = ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect;
      const ImGuiPayload *payload = ImGui::AcceptDragDropPayload(kEffectPayload, accept);
      bool carries_effect = payload && payload->DataSize == static_cast<int>(sizeof(std::uint64_t));

      if (carries_effect) {
         std::uint64_t moved = 0;
         std::memcpy(&moved, payload->Data, sizeof(moved));
         move_effect(runtime, frame, moved, id);
      }

      ImGui::EndDragDropTarget();
   }

   if (menu.dragging == id) {
      ImVec2 padding = ImGui::GetStyle().ItemInnerSpacing;
      ImGui::GetWindowDrawList()->AddRect(ImVec2(row_start.x - padding.x * 0.5f, row_start.y - padding.y * 0.5f),
                                          ImVec2(row_end.x + padding.x * 0.5f, row_end.y + padding.y * 0.5f),
                                          ImGui::GetColorU32(palette().accent), 0.0f, 0,
                                          kDragOutlineThickness);
   }

   if (listed && ImGui::BeginPopupContextItem("##effect_menu", ImGuiPopupFlags_MouseButtonRight)) {
      effect_menu(runtime, frame, technique);
      ImGui::EndPopup();
   }

   if (open && show_settings && !master_detail) {
      draw_effect_settings_drawer(runtime, technique, effects_drawn);
   }

   if (has_twin) {
      ImGui::PopID();
   }

   ImGui::PopID();
   ImGui::PopID();

   return open;
}

bool skip_loading_disabled_effects(effect_runtime *runtime);

void effect_list(effect_runtime *runtime, const FrameData &frame, bool master_detail)
{
   MenuState &menu = state();
   // The pointers are into this frame's cached techniques; the list can return
   // before filling them, so a previous frame's rows must not survive here.
   menu.effect_rows.clear();
   const bool active_only = menu.effect_filter == 0;
   const bool show_all = menu.effect_filter == 2;
   menu.show_all = show_all;
   bool all_empty = show_all && frame.techniques.empty();

   if (frame.listed.empty() && (!show_all || all_empty)) {
      float font = ImGui::GetFontSize();

      ImGui::Dummy(ImVec2(0.0f, font * 0.9f));
      if (frame.techniques.empty()) {
         shell_scan_row(skip_loading_disabled_effects(runtime) ? "Waiting for preset effects..." : "Compiling shader effects...");
         ImGui::Dummy(ImVec2(0.0f, font * 0.5f));
         ImGui::PushStyleColor(ImGuiCol_Text, palette().text_disabled);
         ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(font * 8.0f, ImGui::GetContentRegionAvail().x - font * 1.5f));
         ImGui::TextUnformatted(skip_loading_disabled_effects(runtime)
            ? "Effects appear here as soon as PrismShade finishes compiling. If this preset has no active effects yet, click 'Browse all installed' above."
            : "PrismShade is compiling your shader library in the background. Effects will appear here automatically.");
         ImGui::PopTextWrapPos();
         ImGui::PopStyleColor();
      } else {
         EmptyState empty;
         empty.technique_count = frame.techniques.size();
         empty.listed_count = 0;

         ImGui::PushStyleColor(ImGuiCol_Text, palette().text_disabled);
         ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(font * 8.0f, ImGui::GetContentRegionAvail().x - font * 1.5f));
         ImGui::TextUnformatted(empty_notice(empty).c_str());
         ImGui::PopTextWrapPos();
         ImGui::PopStyleColor();
      }
      ImGui::Dummy(ImVec2(0.0f, font * 1.1f));

      return;
   }

   bool searching = menu.search[0] != '\0';
   std::unordered_set<std::string> effects_drawn;
   const ImGuiPayload *payload = ImGui::GetDragDropPayload();
   bool dragging_effect = payload && payload->IsDataType(kEffectPayload);

   if (!dragging_effect) {
      menu.dragging = 0;
   }

   const std::vector<std::uint64_t> &order = show_all ? frame.all_order : frame.listed;
   std::vector<const TechniqueView *> &rows = menu.effect_rows;
   rows.clear();

   for (std::uint64_t id : order) {
      auto found = frame.index_by_handle.find(id);

      if (found == frame.index_by_handle.end()) {
         continue;
      }

      const TechniqueView &technique = frame.techniques[found->second];

      if (active_only && !technique.enabled) {
         continue;
      }

      if (searching && !matches_filter(technique.label, technique.effect_name, menu.search)) {
         continue;
      }

      rows.push_back(&technique);
   }

   // Ensure a valid default effect is selected for the Master-Detail Inspector.
   if (master_detail && !rows.empty()) {
      bool valid = false;
      for (const TechniqueView *t : rows) {
         if (t->handle.handle == menu.inspected_effect) {
            valid = true;
            break;
         }
      }
      if (!valid) {
         menu.inspected_effect = rows.front()->handle.handle;
         for (const TechniqueView *t : rows) {
            if (t->enabled) {
               menu.inspected_effect = t->handle.handle;
               break;
            }
         }
      }
   }

   auto draw_row = [&](std::size_t index, bool show_settings) {
      const TechniqueView &technique = *rows[index];
      bool listed = frame.listed_handles.find(technique.handle.handle) != frame.listed_handles.end();
      return effect_row(runtime, frame, technique, technique.copies > 1, listed, show_settings, effects_drawn,
                        0.0f, master_detail);
   };

   // Clean single-column hairline-separated list rendered directly on the obsidian glass!
   const bool use_clipper = !menu.effects_expanded && rows.size() > 120;
   if (!use_clipper) {
      bool any_open = false;
      for (std::size_t index = 0; index < rows.size(); index++) {
         any_open = draw_row(index, !master_detail) || any_open;
      }
      menu.effects_expanded = any_open;
   } else {
      bool any_open = false;
      ImGuiListClipper clipper;
      clipper.Begin(static_cast<int>(rows.size()), shell_list_row_height());
      while (clipper.Step()) {
         for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; index++) {
            any_open = draw_row(static_cast<std::size_t>(index), !master_detail) || any_open;
         }
      }
      menu.effects_expanded = any_open;
   }
   menu.collapse_requested = false;

   if (rows.empty()) {
      ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.6f));
      if (searching) {
         ImGui::TextDisabled("%s", show_all ? "No loaded effect matches." : "No effect in this view matches.");
      } else if (active_only) {
         ImGui::TextDisabled("No effects are turned on yet. Switch to Preset or All to enable effects.");
      }
   }

   // So an effect can travel past the rows that fit in the card.
   if (menu.dragging != 0) {
      ImGuiIO &io = ImGui::GetIO();
      float edge = ImGui::GetFrameHeight() * kDragScrollEdgeRows;
      float top = ImGui::GetWindowPos().y;
      float bottom = top + ImGui::GetWindowHeight();
      float step = ImGui::GetFontSize() * kDragScrollFontsPerSecond * io.DeltaTime;
      bool near_top = io.MousePos.y < top + edge;
      bool near_bottom = io.MousePos.y > bottom - edge;

      if (near_top) {
         ImGui::SetScrollY(std::max(0.0f, ImGui::GetScrollY() - step));
      } else if (near_bottom) {
         ImGui::SetScrollY(std::min(ImGui::GetScrollMaxY(), ImGui::GetScrollY() + step));
      }
   }
}

// The search box over the effects and the segmented filter pills (Active /
// Preset / All), plus a quick Collapse button whenever a drawer is open.
void search_row(effect_runtime *, const FrameData &)
{
   MenuState &menu = state();
   ImGuiStyle &style = ImGui::GetStyle();
   float font = ImGui::GetFontSize();
   float row_width = ImGui::GetContentRegionAvail().x;
   static const char *const kFilterLabels[] = {"Active", "Preset", "All"};
   float pills_width = shell_filter_pills_width(kFilterLabels, 3);
   float collapse_width = menu.effects_expanded ? (ImGui::CalcTextSize("Collapse").x + font * 0.9f + style.ItemSpacing.x) : 0.0f;
   float search_width = std::max(font * 5.0f, row_width - pills_width - collapse_width - style.ItemSpacing.x);

   search_input_box(menu.search, static_cast<int>(sizeof(menu.search)), search_width);
   ImGui::SameLine();
   menu.effect_filter = shell_filter_pills("##effect_filter", kFilterLabels, 3, menu.effect_filter);
   menu.show_all = menu.effect_filter == 2;
   ImGui::SetItemTooltip("Active: turned-on effects only. Preset: effects in this preset. All: every loaded effect.");

   if (menu.effects_expanded) {
      ImGui::SameLine();
      if (shell_link_button("Collapse")) {
         menu.collapse_requested = true;
      }
      ImGui::SetItemTooltip("Collapse every open effect settings drawer.");
   }
}

bool performance_mode(effect_runtime *runtime)
{
   bool enabled = false;
   prism::get_config_value(runtime, "GENERAL", "PerformanceMode", enabled);

   return enabled;
}

bool skip_loading_disabled_effects(effect_runtime *runtime)
{
   bool skipped = false;

   if (prism::get_config_value(runtime, "GENERAL", "SkipLoadingDisabledEffects", skipped)) {
      return skipped;
   }

   prism::get_config_value(nullptr, "GENERAL", "SkipLoadingDisabledEffects", skipped);

   return skipped;
}

// The reload reads the preset file, so edits not yet saved are saved first.
void save_before_reload(effect_runtime *runtime)
{
   MenuState &menu = state();

   if (menu.preset_dirty) {
      save_full_preset(runtime, false);
   }
}

// Switches PrismShade from loading only the preset's effects to loading every
// installed effect, then reloads so the All effects view lists the library.
// The write goes through the runtime so PrismShade reloads its configuration
// and picks up the new skip flag before the queued effect reload runs.
void load_installed_effect_library(effect_runtime *runtime)
{
   save_before_reload(runtime);
   prism::set_config_value(runtime, "GENERAL", "SkipLoadingDisabledEffects", "0");
   runtime->reload_effect_next_frame(nullptr);
   invalidate_frame();
   prism::log::message(prism::log::level::info,
      "Loading every installed effect: SkipLoadingDisabledEffects=0; reloading effects.");
}

void restore_fast_startup(effect_runtime *runtime)
{
   save_before_reload(runtime);
   prism::set_config_value(runtime, "GENERAL", "SkipLoadingDisabledEffects", "1");
   runtime->reload_effect_next_frame(nullptr);
   invalidate_frame();
   prism::log::message(prism::log::level::info,
      "Restoring fast startup: SkipLoadingDisabledEffects=1; reloading preset effects only.");
}

// PrismShade reads its whole configuration again when an add-on writes to it
// through the runtime, as its own Reload button does, so the new mode holds
// for the reload asked for here. Performance mode compiles the values the
// preset file holds into the effects.
void set_performance_mode(effect_runtime *runtime, bool enabled)
{
   MenuState &menu = state();
   save_before_reload(runtime);
   if (enabled && !menu.performance_mode_active) {
      if (!menu.perf_saved_valid) {
         menu.perf_saved_framegen_enabled = menu.prefs.framegen_enabled;
         menu.perf_saved_framegen_multiplier = menu.prefs.framegen_multiplier;
         menu.perf_saved_upscale_mode = menu.prefs.upscale_mode;
         menu.perf_saved_raytracing_enabled = menu.prefs.raytracing_enabled;
         menu.perf_saved_neural_enabled = menu.prefs.neural_enabled;
         menu.perf_saved_valid = true;
      }
      // Performance mode: 1/2 resolution FX + scene upscaled via 50% DLSS/FSR/CAS,
      // 2x Frame Generation, Ray Tracing & Neural Rendering OFF, Weather preserved as configured.
      menu.prefs.framegen_enabled = true;
      menu.prefs.framegen_multiplier = 2;
      menu.prefs.upscale_mode = 4; // Performance (50%)
      menu.prefs.raytracing_enabled = false;
      menu.prefs.neural_enabled = false;
   } else if (!enabled && menu.performance_mode_active) {
      if (menu.perf_saved_valid) {
         menu.prefs.framegen_enabled = menu.perf_saved_framegen_enabled;
         menu.prefs.framegen_multiplier = menu.perf_saved_framegen_multiplier;
         menu.prefs.upscale_mode = menu.perf_saved_upscale_mode;
         menu.prefs.raytracing_enabled = menu.perf_saved_raytracing_enabled;
         menu.prefs.neural_enabled = menu.perf_saved_neural_enabled;
         menu.perf_saved_valid = false;
      }
   }
   menu.performance_mode_active = enabled;
   menu.frame_stats.framegen_sent = false;
   menu.frame_stats.neural_sent = false;
   prism::set_config_value(runtime, "GENERAL", "PerformanceMode", enabled);
   runtime->reload_effect_next_frame(nullptr);
   invalidate_frame();
   prism::log::message(prism::log::level::info,
                         enabled ? "Performance mode on (half-res + 2x FG + 50% upscale, RT off); reloading effects."
                                 : "Performance mode off (restored full-res settings); reloading effects.");
}

std::string joined_names(const std::vector<std::string> &names)
{
   std::size_t named = std::min(names.size(), kNamedDoubledEffects);
   std::size_t rest = names.size() - named;
   std::string text;

   for (std::size_t index = 0; index < named; index++) {
      bool last_named = index + 1 == named;
      bool before_last = index + 2 == named && rest == 0;

      text += names[index];

      if (!last_named) {
         text += before_last ? " and " : ", ";
      }
   }

   if (rest > 0) {
      text += " and " + std::to_string(rest) + " more";
   }

   return text;
}

// The scan worker: holds a reference to this module until it exits, so
// unloading the add-on while a scan runs cannot unmap its code.
DWORD WINAPI duplicate_scan_thread(LPVOID parameter)
{
   HMODULE module = static_cast<HMODULE>(parameter);
   DuplicateScan &scan = state().duplicate_scan;

   try {
      std::vector<DuplicateEffect> duplicates = duplicate_effects(find_effect_files(scan.folders));
      std::size_t extra_count = 0;

      for (const DuplicateEffect &duplicate : duplicates) {
         extra_count += duplicate.extra.size();
      }

      std::size_t set_aside_copies = set_aside_count(scan.store);
      scan.scanned_duplicates = std::move(duplicates);
      scan.scanned_extra_count = extra_count;
      scan.scanned_set_aside_count = set_aside_copies;
   } catch (...) {
      // A filesystem failure just ends the scan without results; never let an
      // exception terminate the overlay process.
   }
   scan.finished.store(true, std::memory_order_release);

   FreeLibraryAndExitThread(module, 0);
}

void apply_duplicate_scan(DuplicateScan &scan)
{
   scan.duplicates = std::move(scan.scanned_duplicates);
   scan.scanned_duplicates.clear();
   scan.extra_count = scan.scanned_extra_count;
   scan.set_aside_count = scan.scanned_set_aside_count;
   scan.scanned_extra_count = 0;
   scan.scanned_set_aside_count = 0;

   std::string line = "Duplicate effects: " + std::to_string(scan.duplicates.size()) + " file names load more than once, " +
                      std::to_string(scan.set_aside_count) + " copies set aside.";
   prism::log::message(prism::log::level::info, line.c_str());
}

// Finishes a scan that the worker completed; called on the drawing thread.
void poll_duplicate_scan()
{
   DuplicateScan &scan = state().duplicate_scan;

   if (scan.worker == nullptr || !scan.finished.load(std::memory_order_acquire)) {
      return;
   }

   WaitForSingleObject(scan.worker, INFINITE);
   CloseHandle(scan.worker);
   scan.worker = nullptr;
   scan.running = false;
   apply_duplicate_scan(scan);
}

// Finds the effect file names PrismShade loads more than once, on a worker
// thread on the first frame that needs them and again after anything that
// moves files. While the scan runs, the UI shows the scan in progress.
void scan_duplicates(effect_runtime *runtime)
{
   DuplicateScan &scan = state().duplicate_scan;
   poll_duplicate_scan();

   if (!scan.stale || scan.running) {
      return;
   }

   scan.stale = false;
   scan.base = fs::u8path(read_host_string([](char *buffer, std::size_t *size) {
      prism::get_host_base_path(buffer, size);
      return *size > 0;
   }));
   std::string listed = read_host_string([&](char *buffer, std::size_t *size) {
      return prism::get_config_value(runtime, "GENERAL", "EffectSearchPaths", buffer, size);
   });

   scan.folders = search_folders(listed, scan.base);
   scan.store = scan.base / kDuplicateFolderName;
   scan.duplicates.clear();
   scan.extra_count = 0;
   scan.set_aside_count = 0;
   scan.scanned_duplicates.clear();
   scan.scanned_extra_count = 0;
   scan.scanned_set_aside_count = 0;
   scan.finished.store(false, std::memory_order_relaxed);
   scan.running = true;

   HMODULE module = nullptr;
   bool referenced = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
      reinterpret_cast<LPCWSTR>(&duplicate_scan_thread), &module) != FALSE;
   HANDLE thread = referenced ? CreateThread(nullptr, 0, duplicate_scan_thread, module, 0, nullptr) : nullptr;

   if (thread == nullptr) {
      if (referenced) {
         FreeLibrary(module);
      }

      // Fallback if a worker cannot start: the scan still completes.
      std::vector<DuplicateEffect> duplicates = duplicate_effects(find_effect_files(scan.folders));
      std::size_t extra_count = 0;

      for (const DuplicateEffect &duplicate : duplicates) {
         extra_count += duplicate.extra.size();
      }

      std::size_t set_aside_copies = set_aside_count(scan.store);
      scan.running = false;
      scan.scanned_duplicates = std::move(duplicates);
      scan.scanned_extra_count = extra_count;
      scan.scanned_set_aside_count = set_aside_copies;
      apply_duplicate_scan(scan);
      return;
   }

   scan.worker = thread;
}

void keep_one_copy(effect_runtime *runtime)
{
   DuplicateScan &scan = state().duplicate_scan;
   bool store_searched = searched(scan.store / "probe.fx", scan.folders);

   if (store_searched) {
      show_notice(scan.notice, "The Duplicate effects folder is inside a folder PrismShade searches for effects, so nothing was "
                               "moved.", true);
      return;
   }

   save_before_reload(runtime);
   FileMoves moves = set_aside(scan.duplicates, scan.base, scan.store);
   std::string text = "Moved " + std::to_string(moves.moved) + " extra copies to Duplicate effects; reloading the effects.";

   if (moves.failed > 0) {
      text += " " + std::to_string(moves.failed) + " could not move: " + moves.error;
   }

   show_notice(scan.notice, text, moves.failed > 0);
   prism::log::message(moves.failed > 0 ? prism::log::level::warning : prism::log::level::info,
                         ("Duplicate effects: " + text).c_str());
   scan.stale = true;
   runtime->reload_effect_next_frame(nullptr);
   invalidate_frame();
}

void put_duplicates_back(effect_runtime *runtime)
{
   DuplicateScan &scan = state().duplicate_scan;

   save_before_reload(runtime);
   FileMoves moves;

   try {
      moves = put_back(scan.store);
   } catch (...) {
      // A record corrupted by something else must not take the overlay down.
      show_notice(scan.notice, "The set-aside record could not be read; nothing was put back.", true);
      return;
   }

   std::string text = "Put " + std::to_string(moves.moved) + " copies back; reloading the effects.";

   if (moves.failed > 0) {
      text += " " + std::to_string(moves.failed) + " stayed in Duplicate effects: " + moves.error;
   }

   show_notice(scan.notice, text, moves.failed > 0);
   prism::log::message(moves.failed > 0 ? prism::log::level::warning : prism::log::level::info,
                         ("Duplicate effects: " + text).c_str());
   scan.stale = true;
   runtime->reload_effect_next_frame(nullptr);
   invalidate_frame();
}

std::string keep_one_copy_tooltip()
{
   DuplicateScan &scan = state().duplicate_scan;

   return "Keeps the newest copy of each file, the one in its pack's folder when the copies are as new, and moves the other " +
          std::to_string(scan.extra_count) + " to " + scan.store.u8string() +
          ", where PrismShade does not look. The effects reload afterwards; Settings > Folders puts the copies back.";
}

// The overlay process sets this before PrismShade starts, so it is read once at
// initialization rather than every frame.
std::string environment_value(const char *name)
{
   char value[64]{};
   const DWORD length = GetEnvironmentVariableA(name, value, sizeof(value));
   const bool read = length != 0 && length < sizeof(value);

   return read ? std::string(value, length) : std::string();
}

void post_record_message(bool recording)
{
   Keybinds &keys = state().keybinds;

   if (keys.input_message != 0 && keys.game_window != nullptr) {
      PostMessageW(keys.game_window, keys.input_message, prismshade::windows::OverlayRecord, recording ? 1 : 0);
   }
}

bool same_normalized_path(const fs::path &left, const fs::path &right)
{
   auto normalize = [](const fs::path &value) {
      std::wstring text = value.lexically_normal().wstring();
      while (text.size() > 3 && (text.back() == L'\\' || text.back() == L'/')) {
         text.pop_back();
      }
      return text;
   };
   const std::wstring a = normalize(left);
   const std::wstring b = normalize(right);
   return !a.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0;
}

bool managed_profile_root(const fs::path &addon_directory, fs::path &profile_root)
{
   wchar_t local_appdata[32768]{};
   const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", local_appdata,
      static_cast<DWORD>(std::size(local_appdata)));
   if (length == 0 || length >= std::size(local_appdata)) {
      return false;
   }
   const fs::path root = fs::path(local_appdata) / L"PrismShade";
   if (!same_normalized_path(addon_directory, root / L"kit")) {
      return false;
   }
   profile_root = root;
   return true;
}

bool persist_prefs(MenuState &menu)
{
   const bool saved = save_prefs(menu.prefs_file, menu.prefs);
   if (saved && !menu.kit_prefs_mirror.empty()
       && !same_normalized_path(menu.kit_prefs_mirror, menu.prefs_file)) {
      (void)save_prefs(menu.kit_prefs_mirror, menu.prefs);
   }
   return saved;
}

void begin_recording(effect_runtime *runtime)
{
   MenuState &menu = state();

   if (menu.recording) {
      return;
   }

   // Persist the user's real preferences before anything is paused; a crash
   // mid-take must leave the original toggles on disk, not the paused values.
   if (persist_prefs(menu)) {
      menu.written_prefs = menu.prefs;
   }

   menu.recording_effect_prefs = effect_prefs(menu.prefs);
   menu.recording = true;

   if (runtime != nullptr) {
      // Flush a pending preset edit before the chain pauses so slider values
      // are not lost while effects are off.
      save_full_preset(runtime, false);
      menu.recording_effects_enabled = runtime->get_effects_state();
      runtime->set_effects_state(false);
   }

   invalidate_frame();
   post_record_message(true);
}

void end_recording(effect_runtime *runtime)
{
   MenuState &menu = state();

   if (!menu.recording) {
      return;
   }

   // Stop the overlay before restoring effects so the final recorded frames
   // stay raw.
   post_record_message(false);
   menu.recording = false;

   if (runtime != nullptr) {
      runtime->set_effects_state(menu.recording_effects_enabled);
   }

   set_effect_prefs(menu.prefs, menu.recording_effect_prefs);

   if (!same_prefs(menu.prefs, menu.written_prefs) && persist_prefs(menu)) {
      menu.written_prefs = menu.prefs;
   }

   invalidate_frame();
}

// Bottom quick controls with clear visual hierarchy:
// Row 1: Master `Run the effect chain` toggle on left + distinct `Record` capture action on right.
// Row 2: Four mode toggles (`Performance mode`, `Over UI`, `Steady`, `Real distances`) — 4 across when wide, 2x2 when compact.
void master_rows(effect_runtime *runtime)
{
   MenuState &menu = state();
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const float avail_w = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
   const ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();

   // 1. Top utility strip: Master chain switch (left) | vertical hairline | Record take action (right).
   {
      const float row_h = shell_toggle_row_height(false);
      const ImVec2 row_origin = ImGui::GetCursorScreenPos();
      const bool wide_strip = avail_w >= font * 27.0f;
      const char *rec_label = menu.recording
         ? (wide_strip ? "Stop recording" : "Stop rec")
         : (wide_strip ? "Record take" : "Record");
      const float rec_w = wide_strip
         ? std::max(shell_tonal_pill_width("Stop recording", true), shell_tonal_pill_width("Record take", true))
         : std::max(shell_tonal_pill_width("Stop rec", true), shell_tonal_pill_width("Record", true));
      const float sep_gap = 10.0f * dp;
      const float toggle_area_w = std::max(font * 7.0f, avail_w - rec_w - sep_gap * 2.0f);

      bool effects_enabled = runtime->get_effects_state();
      ImGui::PushID("##master_strip");
      ImGui::BeginChild("##master_toggle_slot", ImVec2(toggle_area_w, row_h), ImGuiChildFlags_None,
                        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
      if (shell_toggle_row("##run_chain", "Run the effect chain", "", &effects_enabled, !menu.recording)) {
         runtime->set_effects_state(effects_enabled);
         invalidate_frame();
      }
      ImGui::SetItemTooltip(menu.recording
         ? "Paused while recording; your saved effect settings return when the take ends."
         : "Master switch: turn the entire shader chain on or off.");
      ImGui::EndChild();
      ImGui::PopID();

      const float sep_x = row_origin.x + toggle_area_w + sep_gap;
      draw->AddLine(ImVec2(sep_x, row_origin.y + 5.0f * dp), ImVec2(sep_x, row_origin.y + row_h - 5.0f * dp),
                    ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.08f) : with_alpha(surface.outline, 0.25f)),
                    1.0f);

      const float rec_h = 29.0f * dp;
      ImGui::SetCursorScreenPos(ImVec2(row_origin.x + avail_w - rec_w, row_origin.y + (row_h - rec_h) * 0.5f));
      if (shell_tonal_pill_button("##pill_rec", rec_label, menu.recording, rec_w, true, true)) {
         if (menu.recording) {
            end_recording(runtime);
         } else {
            begin_recording(runtime);
         }
      }
      ImGui::SetItemTooltip(menu.recording
         ? "Recording raw video & depth. Effects, Steady, Real distances, and Follow game camera are paused until you stop."
         : "Record raw video & depth to Videos\\PrismShade Captures for offline post-processing.");

      ImGui::SetCursorScreenPos(ImVec2(row_origin.x, row_origin.y + row_h + 3.0f * dp));
   }

   // Subtle hairline between master/record strip and the 4 mode toggles.
   {
      const ImVec2 lo = ImGui::GetCursorScreenPos();
      draw->AddLine(ImVec2(lo.x, lo.y), ImVec2(lo.x + avail_w, lo.y),
                    ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.06f) : with_alpha(surface.outline, 0.20f)),
                    1.0f);
      ImGui::Dummy(ImVec2(avail_w, 4.0f * dp));
   }

   // 2. Four mode toggles: 1 clean row of 4 when wide, or balanced 2x2 grid when compact.
   const char *const labels[4] = {"Performance mode", "Over UI", "Steady", "Real distances"};
   const float gap_x = 6.0f * dp;
   float min_w[4] = {};
   float sum_w = 0.0f;
   for (int i = 0; i < 4; ++i) {
      min_w[i] = shell_tonal_pill_width(labels[i]);
      sum_w += min_w[i];
   }

   const bool single_row = (sum_w + gap_x * 3.0f) <= avail_w && avail_w >= font * 26.0f;
   float pill_w[4] = {};
   if (single_row) {
      const float extra = (avail_w - (sum_w + gap_x * 3.0f)) / 4.0f;
      for (int i = 0; i < 4; ++i) pill_w[i] = min_w[i] + extra;
   } else {
      const float half = std::max(60.0f * dp, (avail_w - gap_x) * 0.5f);
      for (int i = 0; i < 4; ++i) pill_w[i] = half;
   }

   auto place_pill = [&](int i) -> float {
      if ((single_row && i > 0) || (!single_row && (i == 1 || i == 3))) {
         ImGui::SameLine(0.0f, gap_x);
      }
      return pill_w[i];
   };

   {
      const float w = place_pill(0);
      bool perf = performance_mode(runtime);
      if (shell_tonal_pill_button("##pill_perf", labels[0], perf, w)) {
         set_performance_mode(runtime, !perf);
      }
      ImGui::SetItemTooltip("Locks shader parameters for faster FPS. Turn off to tweak sliders.");
   }
   {
      const float w = place_pill(1);
      if (shell_tonal_pill_button("##pill_over_ui", labels[1], menu.prefs.over_ui, w)) {
         menu.prefs.over_ui = !menu.prefs.over_ui;
         if (persist_prefs(menu)) menu.written_prefs = menu.prefs;
      }
      ImGui::SetItemTooltip("Apply shaders on top of Roblox's HUD (off keeps menus and chat crisp).");
   }
   {
      const float w = place_pill(2);
      const EffectPrefs active = effective_effect_prefs(menu.prefs, menu.recording);
      if (shell_tonal_pill_button("##pill_steady", labels[2], active.steady_effects, w) && !menu.recording) {
         menu.prefs.steady_effects = !menu.prefs.steady_effects;
         if (persist_prefs(menu)) menu.written_prefs = menu.prefs;
      }
      ImGui::SetItemTooltip(menu.recording
         ? "Steady is paused while recording; your saved setting returns when you stop."
         : "Temporal depth smoothing: reduces shimmer and flicker in AO and reflections.");
   }
   {
      const float w = place_pill(3);
      const EffectPrefs active = effective_effect_prefs(menu.prefs, menu.recording);
      if (shell_tonal_pill_button("##pill_real_dist", labels[3], active.real_depth, w) && !menu.recording) {
         menu.prefs.real_depth = !menu.prefs.real_depth;
         if (persist_prefs(menu)) menu.written_prefs = menu.prefs;
      }
      ImGui::SetItemTooltip(menu.recording
         ? "Real distances is paused while recording; your saved setting returns when you stop."
         : "Linearized depth: converts raw depth values into real-world distances for DoF, fog, and AO.");
   }
}

float home_utility_height()
{
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const float avail_w = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
   const float gap_x = 6.0f * dp;
   const char *const labels[4] = {"Performance mode", "Over UI", "Steady", "Real distances"};
   float sum_w = 0.0f;
   for (int i = 0; i < 4; ++i) sum_w += shell_tonal_pill_width(labels[i]);
   const float sp = ImGui::GetStyle().ItemSpacing.y;
   const int pill_rows = ((sum_w + gap_x * 3.0f) <= avail_w && avail_w >= font * 26.0f) ? 1 : 2;
   return shell_toggle_row_height(false) + 7.0f * dp + sp + static_cast<float>(pill_rows) * 29.0f * dp
        + static_cast<float>(pill_rows - 1) * sp + 10.0f * dp;
}

// Inline Settings Inspector pane sitting cleanly underneath the Effect Chain box
// (matching the reference's vertical split, always live and editable!).
void draw_effect_inspector(effect_runtime *runtime, const FrameData &frame)
{
   MenuState &menu = state();
   const float dp = ImGui::GetFontSize() / 16.0f;
   const ShellSurface surface = shell_current_surface();

   const TechniqueView *selected = nullptr;
   auto found = frame.index_by_handle.find(menu.inspected_effect);
   if (found != frame.index_by_handle.end()) {
      selected = &frame.techniques[found->second];
   } else if (!menu.effect_rows.empty()) {
      selected = menu.effect_rows.front();
      menu.inspected_effect = selected->handle.handle;
   }

   if (selected == nullptr) {
      ImGui::PushStyleColor(ImGuiCol_Text, surface.text_secondary);
      ImGui::TextUnformatted("Select an effect to edit its settings.");
      ImGui::PopStyleColor();
      return;
   }

   const bool depth_ready = menu.depth == DepthSource::validated || menu.depth == DepthSource::candidate;
   const bool depth_warn = !depth_ready && selected->enabled && is_depth_effect(*selected);

   // Clean left-aligned header inside the Inspector card: bold effect name + muted .fx filename.
   {
      const float avail_w = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
      const ImVec2 h_origin = ImGui::GetCursorScreenPos();
      const float title_px = 15.0f * dp;
      const float fx_px = 11.5f * dp;
      ImDrawList *draw = ImGui::GetWindowDrawList();

      const float name_w = shell_bold_font()->CalcTextSizeA(title_px, FLT_MAX, 0.0f, selected->label.c_str()).x;
      draw->PushClipRect(h_origin, ImVec2(h_origin.x + avail_w, h_origin.y + title_px + 8.0f * dp), true);
      draw->AddText(shell_bold_font(), title_px, h_origin, ImGui::GetColorU32(surface.text), selected->label.c_str());
      if (!selected->effect_name.empty()) {
         draw->AddText(ImGui::GetFont(), fx_px,
                       ImVec2(h_origin.x + name_w + 9.0f * dp, h_origin.y + 3.0f * dp),
                       ImGui::GetColorU32(with_alpha(surface.text_secondary, 0.72f)),
                       selected->effect_name.c_str());
      }
      draw->PopClipRect();
      ImGui::Dummy(ImVec2(avail_w, title_px + 7.0f * dp));
   }

   if (depth_warn) {
      ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
      ImGui::PushTextWrapPos();
      ImGui::TextUnformatted("Scene depth unavailable — this effect won't be visible until depth is active.");
      ImGui::PopTextWrapPos();
      ImGui::PopStyleColor();
      ImGui::Spacing();
   }

   if (performance_mode(runtime)) {
      ImGui::PushTextWrapPos();
      ImGui::TextDisabled("Performance mode is on. Turn off Performance mode below to adjust sliders.");
      ImGui::PopTextWrapPos();
   } else {
      const std::vector<UniformView> &uniforms = cached_uniforms(runtime, selected->effect_name);
      bool has_settings = has_editable_settings(uniforms);
      if (has_settings) {
         ImGui::PushID(selected->effect_name.c_str());
         ImGui::PushItemWidth(std::max(120.0f * dp, ImGui::GetContentRegionAvail().x * 0.52f));
         draw_effect_uniforms(runtime, uniforms);
         ImGui::PopItemWidth();
         ImGui::PopID();
      } else {
         ImGui::TextDisabled("This effect has no adjustable parameters.");
      }
   }
}

// Consolidated single-slot banner above the search bar so multiple notices
// never pile up and consume vertical space on Home.
void draw_home_banner(effect_runtime *runtime, const FrameData &frame)
{
   MenuState &menu = state();
   DuplicateScan &scan = menu.duplicate_scan;
   scan_duplicates(runtime);

   // Priority 1: Active transient toast (import, export, or duplicate fix result).
   if (menu.preset_import.picking) {
      shell_banner("##import_pick_toast", "Choose presets in the file dialog…", nullptr, palette().accent, true,
                   "Waiting for the Import presets window.");
      return;
   }
   if (notice_showing(menu.preset_import.notice)) {
      const ImVec4 tone = menu.preset_import.notice.is_problem ? palette().warning : palette().success;
      if (shell_banner("##import_toast", menu.preset_import.notice.text.c_str(), nullptr, tone, false,
                       menu.preset_import.notice.text.c_str(), true).dismissed) {
         menu.preset_import.notice.until = 0.0;
      }
      return;
   }
   if (notice_showing(menu.export_notice)) {
      const ImVec4 tone = menu.export_notice.is_problem ? palette().warning : palette().success;
      const char *tip = !menu.export_notice_tooltip.empty() ? menu.export_notice_tooltip.c_str()
                                                            : menu.export_notice.text.c_str();
      if (shell_banner("##export_toast", menu.export_notice.text.c_str(), nullptr, tone, false, tip, true).dismissed) {
         menu.export_notice.until = 0.0;
      }
      return;
   }
   const bool effect_notice = !menu.effect_import_notice.empty()
      && ImGui::GetTime() - menu.effect_import_notice_at < kNoticeSeconds;
   if (effect_notice) {
      if (shell_banner("##fx_import_toast", menu.effect_import_notice.c_str(), nullptr, palette().success, false,
                       menu.effect_import_notice.c_str(), true).dismissed) {
         menu.effect_import_notice.clear();
      }
      return;
   }
   if (notice_showing(scan.notice)) {
      const ImVec4 tone = scan.notice.is_problem ? palette().warning : palette().success;
      if (shell_banner("##dup_notice_toast", scan.notice.text.c_str(), nullptr, tone, false,
                       scan.notice.text.c_str(), true).dismissed) {
         scan.notice.until = 0.0;
      }
      return;
   }

   // Priority 2: Duplicate effect files warning (dismissible for this session).
   if (!scan.duplicates.empty() && !menu.duplicates_dismissed) {
      std::vector<std::string> doubled;
      for (std::uint64_t id : frame.listed) {
         auto found = frame.index_by_handle.find(id);
         if (found == frame.index_by_handle.end()) continue;
         const TechniqueView &technique = frame.techniques[found->second];
         if (technique.copies > 1 && std::find(doubled.begin(), doubled.end(), technique.label) == doubled.end()) {
            doubled.push_back(technique.label);
         }
      }
      std::string detail = std::to_string(scan.duplicates.size()) +
                           " effect files appear in the shaders folders more than once";
      detail += doubled.empty() ? "." : " (" + joined_names(doubled) + ").";
      detail += " " + keep_one_copy_tooltip();
      std::string summary = std::to_string(scan.duplicates.size())
         + (scan.duplicates.size() == 1 ? " duplicate effect file found" : " duplicate effect files found");
      ShellBanner banner = shell_banner("##duplicates_banner", summary.c_str(), "Fix duplicates", palette().warning,
                                        scan.running, detail.c_str(), true);
      if (banner.action) keep_one_copy(runtime);
      if (banner.dismissed) menu.duplicates_dismissed = true;
      return;
   }

   // Priority 3: Fast-startup / full-library strip (dismissible for this session).
   if (!menu.library_banner_dismissed) {
      if (skip_loading_disabled_effects(runtime)) {
         ShellBanner library = shell_banner("##library_banner", "Fast startup: preset effects only", "Browse all",
                                            palette().accent, false,
                                            "Only this preset's effects are loaded so startup stays fast. Click to load every installed effect.",
                                            true);
         if (library.action) load_installed_effect_library(runtime);
         if (library.dismissed) menu.library_banner_dismissed = true;
      } else if (frame.techniques.size() > 40) {
         ShellBanner fast = shell_banner("##fast_startup_banner", "Full library loaded (slower startup)", "Fast startup",
                                         palette().accent, false,
                                         "Done picking effects? Enable fast startup so future launches compile only your preset's effects in ~1-2s.",
                                         true);
         if (fast.action) restore_fast_startup(runtime);
         if (fast.dismissed) menu.library_banner_dismissed = true;
      }
   }
}

void draw_home(effect_runtime *runtime, const FrameData &frame)
{
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const ShellSurface surface = shell_current_surface();
   const float avail_w = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
   const float box_r = std::clamp(18.0f * dp * surface.rounding, 0.0f, 22.0f * dp);
   const ImVec4 box_border = surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.07f) : with_alpha(surface.outline, 0.22f);

   preset_row(runtime, frame, false);
   draw_home_banner(runtime, frame);

   // Wide BLOWOUT two-column workspace:
   // Left (46%): Floating Effect Chain card (Search + Effects + Master/Record + 2x2 mode pills)
   // Right (54%): Floating Parameter Inspector card (BLOWOUT stacked full-width sliders)
   if (avail_w >= font * 34.0f) {
      const float col_gap = 12.0f * dp;
      const float left_w = std::floor((avail_w - col_gap) * 0.47f);
      const float right_w = std::max(160.0f * dp, avail_w - col_gap - left_w);
      const float col_h = std::max(180.0f * dp, ImGui::GetContentRegionAvail().y);
      const ImVec2 cols_origin = ImGui::GetCursorScreenPos();
      ImDrawList *draw = ImGui::GetWindowDrawList();

      // Left Column: Effect Chain + Bottom Quick Controls
      {
         const ImVec2 cmin = cols_origin;
         const ImVec2 cmax(cmin.x + left_w, cmin.y + col_h);
         draw->AddRectFilled(cmin, cmax, ImGui::GetColorU32(surface.card), box_r);
         draw->AddRect(cmin, cmax, ImGui::GetColorU32(box_border), box_r, 0, 1.0f);

         const float pad = 12.0f * dp;
         ImGui::SetCursorScreenPos(ImVec2(cmin.x + pad, cmin.y + pad));
         ImGui::BeginGroup();
         ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
         ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
         if (ImGui::BeginChild("##home_left_col", ImVec2(std::max(1.0f, left_w - pad * 2.0f), std::max(1.0f, col_h - pad * 2.0f)),
                               ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            search_row(runtime, frame);
            const float bottom_h = home_utility_height();
            const float list_h = std::max(72.0f * dp, ImGui::GetContentRegionAvail().y - bottom_h - 6.0f * dp);
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 2.0f * dp));
            ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 5.0f * dp);
            if (ImGui::BeginChild("##effects", ImVec2(0.0f, list_h), ImGuiChildFlags_None)) {
               effect_list(runtime, frame, true);
            }
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::Dummy(ImVec2(0.0f, 4.0f * dp));
            master_rows(runtime);
         }
         ImGui::EndChild();
         ImGui::PopStyleColor();
         ImGui::PopStyleVar();
         ImGui::EndGroup();
      }

      // Right Column: Live Parameter Inspector (BLOWOUT right-panel feel)
      {
         const ImVec2 rmin(cols_origin.x + left_w + col_gap, cols_origin.y);
         const ImVec2 rmax(rmin.x + right_w, rmin.y + col_h);
         draw->AddRectFilled(rmin, rmax, ImGui::GetColorU32(surface.card), box_r);
         draw->AddRect(rmin, rmax, ImGui::GetColorU32(box_border), box_r, 0, 1.0f);

         const float inset = 4.0f * dp;
         ImGui::SetCursorScreenPos(ImVec2(rmin.x + inset, rmin.y + inset));
         ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * dp, 12.0f * dp));
         ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 5.0f * dp);
         ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
         if (ImGui::BeginChild("##inspector_box", ImVec2(std::max(1.0f, right_w - inset * 2.0f), std::max(1.0f, col_h - inset * 2.0f)),
                               ImGuiChildFlags_AlwaysUseWindowPadding)) {
            draw_effect_inspector(runtime, frame);
         }
         ImGui::EndChild();
         ImGui::PopStyleColor();
         ImGui::PopStyleVar(2);
      }

      ImGui::SetCursorScreenPos(ImVec2(cols_origin.x, cols_origin.y + col_h));
      ImGui::Dummy(ImVec2(avail_w, 0.0f));
      return;
   }

   // Compact single-column stacked layout (< ~544px)
   search_row(runtime, frame);

   const float bottom_h = home_utility_height();
   const float splitter_h = 12.0f * dp;
   const float middle_avail = std::max(140.0f * dp, ImGui::GetContentRegionAvail().y - bottom_h - splitter_h);
   const float list_h = std::max(84.0f * dp, std::floor(middle_avail * 0.52f));
   const float inspector_h = std::max(64.0f * dp, middle_avail - list_h);

   {
      const ImVec2 box_min = ImGui::GetCursorScreenPos();
      const float box_w = ImGui::GetContentRegionAvail().x;
      const ImVec2 box_max(box_min.x + box_w, box_min.y + list_h);
      ImDrawList *draw = ImGui::GetWindowDrawList();
      draw->AddRectFilled(box_min, box_max, ImGui::GetColorU32(surface.card), box_r);
      draw->AddRect(box_min, box_max, ImGui::GetColorU32(box_border), box_r, 0, 1.0f);

      const float inset = 4.0f * dp;
      ImGui::SetCursorScreenPos(ImVec2(box_min.x + inset, box_min.y + inset));
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f * dp, 5.0f * dp));
      ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 2.0f * dp));
      ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 5.0f * dp);
      ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
      if (ImGui::BeginChild("##effects", ImVec2(std::max(1.0f, box_w - inset * 2.0f), std::max(1.0f, list_h - inset * 2.0f)),
                            ImGuiChildFlags_AlwaysUseWindowPadding)) {
         effect_list(runtime, frame, true);
      }
      ImGui::EndChild();
      ImGui::PopStyleColor();
      ImGui::PopStyleVar(3);
      ImGui::SetCursorScreenPos(ImVec2(box_min.x, box_max.y));
      ImGui::Dummy(ImVec2(box_w, 0.0f));
   }

   ImGui::Dummy(ImVec2(0.0f, 4.0f * dp));

   {
      const ImVec2 box_min = ImGui::GetCursorScreenPos();
      const float box_w = ImGui::GetContentRegionAvail().x;
      const ImVec2 box_max(box_min.x + box_w, box_min.y + inspector_h);
      ImDrawList *draw = ImGui::GetWindowDrawList();
      draw->AddRectFilled(box_min, box_max, ImGui::GetColorU32(surface.card), box_r);
      draw->AddRect(box_min, box_max, ImGui::GetColorU32(box_border), box_r, 0, 1.0f);

      const float inset = 4.0f * dp;
      ImGui::SetCursorScreenPos(ImVec2(box_min.x + inset, box_min.y + inset));
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * dp, 10.0f * dp));
      ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 5.0f * dp);
      ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
      if (ImGui::BeginChild("##inspector_box", ImVec2(std::max(1.0f, box_w - inset * 2.0f), std::max(1.0f, inspector_h - inset * 2.0f)),
                            ImGuiChildFlags_AlwaysUseWindowPadding)) {
         draw_effect_inspector(runtime, frame);
      }
      ImGui::EndChild();
      ImGui::PopStyleColor();
      ImGui::PopStyleVar(2);
      ImGui::SetCursorScreenPos(ImVec2(box_min.x, box_max.y));
      ImGui::Dummy(ImVec2(box_w, 0.0f));
   }

   master_rows(runtime);
}

void open_folder(const fs::path &folder)
{
   if (folder.empty()) {
      return;
   }

   std::error_code error;
   fs::create_directories(folder, error);
   ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void open_url(const wchar_t *url)
{
   ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
}

KeyChord config_chord(effect_runtime *runtime, const KeyActionInfo &info)
{
   std::string stored = read_host_string([&](char *buffer, std::size_t *size) {
      return prism::get_config_value(runtime, "INPUT", info.name, buffer, size);
   });
   KeyChord chord;

   if (stored.empty()) {
      return info.fallback;
   }

   // A stored "0,0,0,0" is a key left unset.
   return parse_key_chord(stored, chord) ? chord : KeyChord();
}

void write_config_chord(effect_runtime *runtime, const KeyActionInfo &info, const KeyChord &chord)
{
   prism::set_config_value(runtime, "INPUT", info.name, key_chord_value(chord).c_str());
}

// Over the game the overlay draws in a tool window of its own class (layered
// in bitblt mode, or non-layered when the D3D12 flip-model bridge strips
// WS_EX_LAYERED); the setup preview's window is an ordinary WS_OVERLAPPEDWINDOW,
// and any other host is neither.
bool is_game_overlay(HWND window)
{
   wchar_t name[64]{};
   bool named = window != nullptr && GetClassNameW(window, name, 64) != 0;
   bool is_overlay = named && std::wcscmp(name, prismshade::windows::RendererWindowClass) == 0;
   LONG_PTR ex_style = is_overlay ? GetWindowLongPtrW(window, GWL_EXSTYLE) : 0;
   bool is_game = is_overlay && ((ex_style & (WS_EX_TOOLWINDOW | WS_EX_LAYERED)) != 0);

   return is_game;
}

void log_keys(prism::log::level level, const std::string &line)
{
   prism::log::message(level, ("Keybinds: " + line).c_str());
}

std::size_t key_index(KeyAction action)
{
   return static_cast<std::size_t>(action);
}

bool changed_this_run(const Keybinds &keys, KeyAction action)
{
   std::size_t index = key_index(action);

   return !same_chord(keys.loaded[index], keys.wanted[index]);
}

// PrismShade's modifier rule: a shortcut fires only with exactly its modifiers
// held.
bool chord_pressed(effect_runtime *runtime, const KeyChord &chord)
{
   if (chord.key == 0 || !runtime->is_key_pressed(chord.key)) {
      return false;
   }

   bool ctrl = runtime->is_key_down(VK_CONTROL);
   bool shift = runtime->is_key_down(VK_SHIFT);
   bool alt = runtime->is_key_down(VK_MENU);

   return ctrl == chord.ctrl && shift == chord.shift && alt == chord.alt;
}

// The first frame reads what PrismShade loaded and applies the shortcuts saved
// in PrismShade.ini; later syncs put a choice back when PrismShade's own save
// overwrote it, and take up a key changed on PrismShade's Settings page.
void sync_keybinds(effect_runtime *runtime)
{
   MenuState &menu = state();
   Keybinds &keys = menu.keybinds;

   if (keys.synced && --keys.sync_countdown > 0) {
      return;
   }

   keys.sync_countdown = kKeySyncFrames;

   if (!keys.synced) {
      keys.synced = true;
      HWND window = static_cast<HWND>(runtime->get_hwnd());

      if (is_game_overlay(window)) {
         keys.game_window = window;
         keys.input_message = RegisterWindowMessageW(prismshade::windows::OverlayMessage);
      }

      for (std::size_t index = 0; index < kKeyActionCount; index++) {
         const KeyActionInfo &info = key_action_info(index);
         keys.loaded[index] = config_chord(runtime, info);
         keys.wanted[index] = menu.prefs.key_chosen[index] ? menu.prefs.keys[index] : keys.loaded[index];

         if (!same_chord(keys.loaded[index], keys.wanted[index])) {
            write_config_chord(runtime, info, keys.wanted[index]);
            log_keys(prism::log::level::info, std::string(info.name) + " is " + key_chord_label(keys.wanted[index])
               + "; the menu handles it until PrismShade next starts.");
         }
      }

      return;
   }

   for (std::size_t index = 0; index < kKeyActionCount; index++) {
      const KeyActionInfo &info = key_action_info(index);
      KeyChord config = config_chord(runtime, info);
      KeySync sync = key_sync(config, keys.loaded[index], keys.wanted[index]);

      if (sync == KeySync::rewrite) {
         write_config_chord(runtime, info, keys.wanted[index]);
      } else if (sync == KeySync::adopt) {
         keys.loaded[index] = config;
         keys.wanted[index] = config;
         menu.prefs.key_chosen[index] = false;
         log_keys(prism::log::level::info, std::string(info.name) + " was changed on PrismShade's Settings page to "
            + key_chord_label(config) + ".");
      }
   }
}

// Tells the overlay which chord its input switch registers over the game:
// the overlay key in keybind mode, none in button mode or while the card
// waits for new keys. Posted only when it changes.
void update_input_chord()
{
   MenuState &menu = state();
   Keybinds &keys = menu.keybinds;

   if (keys.game_window == nullptr || keys.input_message == 0) {
      return;
   }

   bool key_opens = menu.prefs.open_mode == OpenMode::keybind;
   bool uses_key = key_opens && keys.capturing < 0;
   const KeyChord &overlay = keys.wanted[key_index(KeyAction::overlay)];
   std::uint32_t chord = uses_key ? overlay_input_chord(overlay) : 0u;

   if (keys.chord_sent && chord == keys.sent_chord) {
      return;
   }

   PostMessageW(keys.game_window, keys.input_message, prismshade::windows::OverlayInputChord, static_cast<LPARAM>(chord));
   // The addon host owns the global overlay hotkey; move it with the chord so
   // a changed key or Button mode leaves no stale chord registered.
   set_host_overlay_hotkey(chord);
   keys.sent_chord = chord;
   keys.chord_sent = true;

   if (keys.capturing < 0) {
      std::string line = key_opens ? "over the game, " + key_chord_label(overlay) + " opens the overlay ready for clicks."
                                   : "over the game, the PrismShade button opens the overlay.";
      log_keys(prism::log::level::info, line);
   }
}

void request_input(bool on)
{
   const Keybinds &keys = state().keybinds;

   if (keys.game_window != nullptr && keys.input_message != 0) {
      WPARAM request = on ? prismshade::windows::OverlayInputOn : prismshade::windows::OverlayInputOff;
      PostMessageW(keys.game_window, keys.input_message, request, 0);
   }
}

bool view_open()
{
   const MenuState &menu = state();

   return menu.simple_open || menu.advanced_open;
}

// The chosen view: the simple window, or PrismShade's own window as the
// advanced view. PrismShade's window reports its state back through
// on_open_overlay.
void open_view(effect_runtime *runtime)
{
   MenuState &menu = state();
   menu.keybinds.acting = true;

   if (menu.prefs.simple_view) {
      menu.simple_open = true;
   } else if (!menu.advanced_open) {
      runtime->open_overlay(true, input_source::keyboard);
   }

   menu.keybinds.acting = false;
}

void close_view(effect_runtime *runtime)
{
   MenuState &menu = state();
   menu.keybinds.acting = true;
   menu.simple_open = false;

   if (menu.advanced_open) {
      runtime->open_overlay(false, input_source::keyboard);
   }

   menu.keybinds.acting = false;
}

// Over the game the overlay key and the button switch the overlay's input,
// and the view follows: input on opens it, input off closes it. A view closed
// from inside it, with Escape, the logo or PrismShade's key, turns input off, so
// one key or one click is all it ever takes.
void couple_view_and_input(effect_runtime *runtime)
{
   Keybinds &keys = state().keybinds;

   if (keys.game_window == nullptr) {
      return;
   }

   bool input_on = (GetWindowLongPtrW(keys.game_window, GWL_EXSTYLE) & WS_EX_TRANSPARENT) == 0;

   if (input_on != keys.input_was_on) {
      keys.input_was_on = input_on;

      if (input_on && !view_open()) {
         open_view(runtime);
      } else if (!input_on && view_open()) {
         close_view(runtime);
      }
   }

   const bool view_open_now = view_open();

   // Keep the overlay's input switch and the visible menu in lockstep. The
   // menu can open while another window has focus, or close while the overlay
   // is between frames; a single mismatch must still restore click-through.
   // Retry a refused switch at a human cadence instead of every menu frame.
   if (input_on != view_open_now) {
      static ULONGLONG lastRequest = 0;
      const ULONGLONG now = GetTickCount64();
      if (view_open_now != keys.view_was_open || now - lastRequest >= 250) {
         request_input(view_open_now);
         lastRequest = now;
      }
   }

   keys.view_was_open = view_open_now;
}

void toggle_window(effect_runtime *runtime)
{
   MenuState &menu = state();

   if (menu.keybinds.game_window != nullptr) {
      if (view_open()) {
         close_view(runtime);
      } else {
         request_input(true);
      }

      return;
   }

   menu.keybinds.acting = true;

   // PrismShade's window reports its own state back through on_open_overlay.
   if (menu.prefs.simple_view) {
      menu.simple_open = !menu.simple_open;
   } else {
      runtime->open_overlay(!menu.advanced_open, input_source::keyboard);
   }

   menu.keybinds.acting = false;
}

void run_shortcut(effect_runtime *runtime, KeyAction action)
{
   Keybinds &keys = state().keybinds;

   switch (action) {
      case KeyAction::overlay:
         toggle_window(runtime);
         break;
      case KeyAction::effects:
         if (state().recording) {
            break;
         }
         keys.acting = true;
         runtime->set_effects_state(!runtime->get_effects_state());
         keys.acting = false;
         invalidate_frame();
         break;
      case KeyAction::reload:
         runtime->reload_effect_next_frame(nullptr);
         invalidate_frame();
         break;
      case KeyAction::previous_preset:
         step_preset(runtime, -1);
         break;
      case KeyAction::next_preset:
         step_preset(runtime, 1);
         break;
      case KeyAction::screenshot:
         runtime->save_screenshot(nullptr);
         break;
   }
}

// PrismShade acts on the keys it loaded; a key changed this run is the menu's
// to act on.
void run_changed_shortcuts(effect_runtime *runtime)
{
   Keybinds &keys = state().keybinds;
   bool typing = ImGui::GetIO().WantTextInput;

   if (keys.capturing >= 0 || typing) {
      return;
   }

   for (std::size_t index = 0; index < kKeyActionCount; index++) {
      const KeyActionInfo &info = key_action_info(index);
      bool handled_here = changed_this_run(keys, info.action);

      if (handled_here && chord_pressed(runtime, keys.wanted[index])) {
         run_shortcut(runtime, info.action);
      }
   }
}

// Whether PrismShade's overlay or effects request comes from a key that no
// longer does that, or arrives while the card waits for new keys.
bool old_key_pressed(effect_runtime *runtime, KeyAction action)
{
   const Keybinds &keys = state().keybinds;

   if (keys.acting) {
      return false;
   }

   if (keys.capturing >= 0) {
      return true;
   }

   return changed_this_run(keys, action) && chord_pressed(runtime, keys.loaded[key_index(action)]);
}

// While the card waits for keys the overlay registers no chord, so the
// overlay key itself can be pressed and read; update_input_chord puts it
// back once the capture ends.
void end_capture()
{
   state().keybinds.capturing = -1;
}

void start_capture(std::size_t index)
{
   state().keybinds.capturing = static_cast<int>(index);
}

void apply_shortcut(effect_runtime *runtime, std::size_t index, const KeyChord &chord)
{
   MenuState &menu = state();
   Keybinds &keys = menu.keybinds;
   const KeyActionInfo &info = key_action_info(index);
   std::string label = key_chord_label(chord);

   keys.wanted[index] = chord;
   menu.prefs.keys[index] = chord;
   menu.prefs.key_chosen[index] = true;
   write_config_chord(runtime, info, chord);

   show_notice(keys.notice, std::string(info.label) + ": " + label + ".", false);
   log_keys(prism::log::level::info, std::string(info.name) + " set to " + label + ".");
}

// Reads the next keys while a shortcut waits for them. Escape cancels,
// Backspace clears and a click anywhere else gives up.
void capture_shortcut(effect_runtime *runtime)
{
   Keybinds &keys = state().keybinds;

   if (keys.capturing < 0) {
      return;
   }

   std::size_t index = static_cast<std::size_t>(keys.capturing);
   const KeyActionInfo &info = key_action_info(index);

   if (runtime->is_key_pressed(VK_ESCAPE)) {
      end_capture();
      return;
   }

   if (runtime->is_key_pressed(VK_BACK)) {
      end_capture();

      if (info.required) {
         show_notice(keys.notice, std::string(info.label) + " needs a key, so it cannot be cleared.", true);
      } else {
         apply_shortcut(runtime, index, KeyChord());
      }

      return;
   }

   for (unsigned key = 1; key < 256; key++) {
      if (!capturable_key(key) || !runtime->is_key_pressed(key)) {
         continue;
      }

      KeyChord chord;
      chord.key = key;
      chord.ctrl = runtime->is_key_down(VK_CONTROL);
      chord.shift = runtime->is_key_down(VK_SHIFT);
      chord.alt = runtime->is_key_down(VK_MENU);

      end_capture();
      apply_shortcut(runtime, index, chord);

      return;
   }
}

// The keys PrismShade keeps answering until it next starts, for the shortcuts
// whose old key nothing can stop.
std::string old_keys_still_live(const Keybinds &keys)
{
   std::string actions;

   for (std::size_t index = 0; index < kKeyActionCount; index++) {
      const KeyActionInfo &info = key_action_info(index);
      bool guarded = info.action == KeyAction::overlay || info.action == KeyAction::effects;
      bool still_live = !guarded && changed_this_run(keys, info.action) && keys.loaded[index].key != 0;

      if (still_live) {
         actions += actions.empty() ? "" : ", ";
         actions += std::string(info.label) + " (" + key_chord_label(keys.loaded[index]) + ")";
      }
   }

   return actions;
}

void key_row(effect_runtime *, std::size_t index)
{
   Keybinds &keys = state().keybinds;
   const KeyActionInfo &info = key_action_info(index);
   int conflict = key_conflict(keys.wanted, kKeyActionCount, index);
   std::string note = conflict >= 0
      ? std::string("Also used by ") + key_action_info(static_cast<std::size_t>(conflict)).label + "."
      : std::string();
   bool capturing = keys.capturing == static_cast<int>(index);

   ImGui::PushID(static_cast<int>(index));

   if (shell_key_row("##chord", info.label, key_chord_label(keys.wanted[index]), capturing, keys.wanted[index].key == 0, note)) {
      if (capturing) {
         end_capture();
      } else {
         start_capture(index);
      }
   }

   ImGui::PopID();
}

void open_mode_row()
{
   static const char *const kOpenModes[] = {"Keybind", "Button"};
   Prefs &prefs = state().prefs;
   int mode = static_cast<int>(prefs.open_mode);
   const char *hint = prefs.open_mode == OpenMode::keybind
      ? "Over the game, the Open overlay shortcut below opens and closes the menu."
      : "Over the game, click the floating PrismShade button to open the overlay, or drag it to move it.";

   if (shell_choice_row("##open_mode", "Open the overlay with", kOpenModes, kOpenModeCount, &mode, hint)) {
      prefs.open_mode = static_cast<OpenMode>(mode);
   }
}

void keybinds_card(effect_runtime *runtime)
{
   MenuState &menu = state();
   Keybinds &keys = menu.keybinds;

   {
      keys.drawn_frame = ImGui::GetFrameCount();
      shell_section("Keybinds");

      // Trigger mode sits cleanly above the shortcut list instead of splitting it in half.
      open_mode_row();
      shell_divider();

      for (std::size_t index = 0; index < kKeyActionCount; index++) {
         key_row(runtime, index);
      }

      bool clicked_away = keys.capturing >= 0 && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::IsAnyItemHovered();

      if (clicked_away) {
         end_capture();
      }

      capture_shortcut(runtime);

      std::string still_live = old_keys_still_live(keys);

      if (!still_live.empty()) {
         draw_notice_text(("Until the overlay restarts, PrismShade also answers the old keys of " + still_live + ".").c_str(), true);
      }

      draw_notice(keys.notice);
   }
}

LRESULT CALLBACK launcher_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
   Launcher &launcher = state().launcher;

   switch (message) {
      case WM_MOUSEACTIVATE:
         return MA_NOACTIVATE;
      case WM_MOUSEMOVE: {
         if (!launcher.tracking) {
            TRACKMOUSEEVENT track{};
            track.cbSize = sizeof(track);
            track.dwFlags = TME_LEAVE;
            track.hwndTrack = window;
            launcher.tracking = TrackMouseEvent(&track) != FALSE;
         }

         launcher.hovered = true;

         if (launcher.pressed) {
            POINT cursor{};
            GetCursorPos(&cursor);
            LONG across = cursor.x - launcher.press_cursor.x;
            LONG down = cursor.y - launcher.press_cursor.y;
            bool beyond_threshold = std::abs(across) > kLauncherDragThreshold || std::abs(down) > kLauncherDragThreshold;

            launcher.dragging = launcher.dragging || beyond_threshold;

            if (launcher.dragging) {
               launcher.origin = ImVec2(launcher.press_origin.x + static_cast<float>(across),
                                        launcher.press_origin.y + static_cast<float>(down));
            }
         }

         return 0;
      }
      case WM_MOUSELEAVE:
         launcher.hovered = false;
         launcher.tracking = false;
         return 0;
      case WM_LBUTTONDOWN:
         SetCapture(window);
         GetCursorPos(&launcher.press_cursor);
         launcher.press_origin = launcher.origin;
         launcher.pressed = true;
         launcher.dragging = false;
         return 0;
      case WM_LBUTTONUP: {
         bool clicked = launcher.pressed && !launcher.dragging;
         launcher.moved = launcher.pressed && launcher.dragging;
         launcher.pressed = false;
         launcher.dragging = false;
         ReleaseCapture();

         if (clicked) {
            request_input(true);
         }

         return 0;
      }
      case WM_CAPTURECHANGED:
         // Losing the mouse mid-drag, as on a switch to another window,
         // keeps the place reached so far.
         launcher.moved = launcher.moved || launcher.dragging;
         launcher.pressed = false;
         launcher.dragging = false;
         return 0;
      case WM_TIMER: {
         // The overlay can hide without drawing another frame, when the game
         // is minimized; the click catcher must not stay behind on its own.
         HWND owner = GetWindow(window, GW_OWNER);
         bool owner_hidden = owner == nullptr || !IsWindowVisible(owner);

         if (wparam == kLauncherTimer && owner_hidden && IsWindowVisible(window)) {
            ShowWindow(window, SW_HIDE);
         }

         return 0;
      }
      default:
         return DefWindowProcW(window, message, wparam, lparam);
   }
}

HMODULE addon_module()
{
   HMODULE module = nullptr;
   DWORD flags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
   GetModuleHandleExW(flags, kImportTitle, &module);

   return module;
}

// Layered at an alpha of 1 in 255: invisible over the game, yet Windows
// still hit-tests it, which a fully transparent layered window is not.
HWND create_launcher(HWND owner)
{
   static bool registered = false;
   HMODULE module = addon_module();

   if (!registered) {
      WNDCLASSEXW window_class{};
      window_class.cbSize = sizeof(window_class);
      window_class.lpfnWndProc = launcher_proc;
      window_class.hInstance = module;
      window_class.hCursor = LoadCursorW(nullptr, IDC_HAND);
      window_class.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
      window_class.lpszClassName = kLauncherClass;
      registered = RegisterClassExW(&window_class) != 0;
   }

   DWORD extended = WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST;
   HWND window = CreateWindowExW(extended, kLauncherClass, L"PrismShade", WS_POPUP, 0, 0, 1, 1, owner, nullptr, module, nullptr);

   if (window == nullptr) {
      log_keys(prism::log::level::error, "the PrismShade button could not be created, error " + std::to_string(GetLastError()) + ".");
      return nullptr;
   }

   SetLayeredWindowAttributes(window, 0, 1, LWA_ALPHA);
   SetTimer(window, kLauncherTimer, kLauncherTimerMilliseconds, nullptr);

   return window;
}

bool launcher_wanted()
{
   const MenuState &menu = state();
   HWND game = menu.keybinds.game_window;
   bool button_mode = menu.prefs.open_mode == OpenMode::button;

   return game != nullptr && button_mode && IsWindowVisible(game) && !view_open();
}

void hide_launcher()
{
   Launcher &launcher = state().launcher;

   if (launcher.window != nullptr && IsWindowVisible(launcher.window)) {
      ShowWindow(launcher.window, SW_HIDE);
   }

   launcher.hovered = false;
}

// Draws the button over the game and keeps the window that takes its clicks
// exactly over it.
void draw_launcher()
{
   MenuState &menu = state();
   Launcher &launcher = menu.launcher;
   HWND game = menu.keybinds.game_window;
   ImVec2 display = ImGui::GetIO().DisplaySize;
   ImVec2 size = shell_launcher_size();
   float margin = ImGui::GetFontSize() * kLauncherMarginFonts;

   if (launcher.window == nullptr) {
      launcher.window = create_launcher(game);
   }

   if (launcher.window == nullptr) {
      return;
   }

   if (launcher.moved) {
      menu.prefs.launcher_x = launcher_share(launcher.origin.x, display.x, size.x);
      menu.prefs.launcher_y = launcher_share(launcher.origin.y, display.y, size.y);
      launcher.moved = false;
   }

   if (launcher.dragging) {
      launcher.origin.x = std::clamp(launcher.origin.x, 0.0f, std::max(0.0f, display.x - size.x));
      launcher.origin.y = std::clamp(launcher.origin.y, 0.0f, std::max(0.0f, display.y - size.y));
   } else {
      launcher.origin = ImVec2(launcher_position(menu.prefs.launcher_x, display.x, size.x, margin),
                               launcher_position(menu.prefs.launcher_y, display.y, size.y, margin));
   }

   shell_launcher(ImGui::GetForegroundDrawList(nullptr), launcher.origin, launcher.hovered, launcher.pressed);

   POINT client{};
   ClientToScreen(game, &client);

   RECT placed{};
   placed.left = client.x + static_cast<LONG>(launcher.origin.x);
   placed.top = client.y + static_cast<LONG>(launcher.origin.y);
   placed.right = placed.left + static_cast<LONG>(size.x);
   placed.bottom = placed.top + static_cast<LONG>(size.y);

   bool needs_placing = !EqualRect(&placed, &launcher.placed) || !IsWindowVisible(launcher.window);

   if (needs_placing) {
      SetWindowPos(launcher.window, HWND_TOPMOST, placed.left, placed.top, placed.right - placed.left, placed.bottom - placed.top,
                   SWP_NOACTIVATE | SWP_SHOWWINDOW);
      launcher.placed = placed;
   }
}

void switch_to_preset(effect_runtime *runtime, const fs::path &preset)
{
   runtime->set_current_preset_path(preset.u8string().c_str());
   invalidate_preset_path();
   state().preset_dirty = false;
   apply_preset_settings(preset);
}

// Typing another folder into the Presets box: the preset with the current
// one's name there, else the first preset there, else a copy of the current
// preset. A preset file typed in loads directly.
void change_presets_folder(effect_runtime *runtime, const std::string &text)
{
   MenuState &menu = state();
   Notice &notice = menu.folders_notice;
   if (text.empty()) {
      return;
   }

   fs::path target;
   fs::path current;

   try {
      target = fs::u8path(text);
      current = fs::u8path(current_preset_path(runtime));
   } catch (const std::exception &) {
      show_notice(notice, "That is not a valid folder path.", true);
      return;
   }

   std::error_code error;
   std::string contents;

   bool is_preset_file = fs::is_regular_file(target, error) && read_preset(target, contents) == PresetCheck::ok;

   if (is_preset_file) {
      switch_to_preset(runtime, target);
      show_notice(notice, "Loaded " + target.stem().u8string() + ".", false);
      log_import(prism::log::level::info, "loaded '" + target.u8string() + "' typed into the Presets box.");
      return;
   }

   if (!fs::is_directory(target, error)) {
      show_notice(notice, "There is no folder at " + text + ".", true);
      return;
   }

   bool same_folder = !current.empty() && fs::equivalent(target, current.parent_path(), error);

   if (same_folder) {
      return;
   }

   FolderSwitch choice = preset_for_folder(target, current.empty() ? fs::path("PrismShadePreset.ini") : current);

   if (choice.copy_current) {
      bool has_current = !current.empty() && fs::is_regular_file(current, error);

      if (!has_current) {
         show_notice(notice, "That folder has no preset, and there is no current preset to copy into it.", true);
         return;
      }

      save_full_preset(runtime, true);
      fs::copy_file(current, choice.preset, fs::copy_options::none, error);

      if (error) {
         show_notice(notice, "Could not copy " + current.filename().u8string() + " into that folder: " + error.message(), true);
         return;
      }
   }

   switch_to_preset(runtime, choice.preset);

   std::string name = choice.preset.stem().u8string();
   std::string summary = choice.copy_current ? "Copied " + name + " into the new presets folder and loaded it."
                                             : "Presets now come from that folder; loaded " + name + ".";

   show_notice(notice, summary, false);
   log_import(prism::log::level::info, "presets folder is now '" + target.u8string() + "'; loaded '" + choice.preset.u8string() + "'.");
}

void fill_path(char *buffer, std::size_t size, const fs::path &path)
{
   std::string text = path.u8string();
   std::size_t length = std::min(text.size(), size - 1);

   std::memcpy(buffer, text.data(), length);
   buffer[length] = '\0';
}

void copy_path(const char *path, const char *what)
{
   ImGui::SetClipboardText(path);
   show_notice(state().folders_notice, std::string("Copied the ") + what + " path.", false);
}

// Under the folders: whether effect files load twice, and the way back for
// copies set aside.
void duplicates_row(effect_runtime *runtime)
{
   DuplicateScan &scan = state().duplicate_scan;
   scan_duplicates(runtime);

   shell_divider();
   ImGui::TextDisabled("Duplicate effects");

   bool has_duplicates = !scan.duplicates.empty();
   bool has_set_aside = scan.set_aside_count > 0;

   if (has_duplicates) {
      std::string status = std::to_string(scan.duplicates.size()) + " effect files load more than once.";
      ImGui::TextDisabled("%s", status.c_str());

      if (material_button("Keep one copy of each")) {
         keep_one_copy(runtime);
      }

      ImGui::SetItemTooltip("%s", keep_one_copy_tooltip().c_str());
   }

   if (has_set_aside) {
      std::string status = std::to_string(scan.set_aside_count) + " copies are set aside in Duplicate effects.";
      ImGui::TextDisabled("%s", status.c_str());

      if (material_button("Put them back")) {
         put_duplicates_back(runtime);
      }

      ImGui::SetItemTooltip("Moves every set-aside copy back to its folder, unless another file has taken its place, and "
                            "reloads the effects.");
      ImGui::SameLine();

      if (material_button(MS_ICON_FOLDER " Open##duplicates")) {
         open_folder(scan.store);
      }
   }

   if (!has_duplicates && !has_set_aside) {
      ImGui::TextDisabled(scan.running ? "Checking for duplicate effect files..." : "Every effect file loads once.");
   } else if (scan.running) {
      ImGui::TextDisabled("Checking for duplicate effect files...");
   }

   draw_notice(scan.notice);
}

void folders_card(effect_runtime *runtime)
{
   MenuState &menu = state();

   {
      shell_section("Folders");

      ImGuiStyle &style = ImGui::GetStyle();
      const char *local_label = MS_ICON_FOLDER " Local Files";
      const char *presets_label = MS_ICON_FOLDER " Presets";
      float label_width = std::max(ImGui::CalcTextSize(local_label).x, ImGui::CalcTextSize(presets_label).x);
      float button_width = label_width + style.FramePadding.x * 4.0f;
      fs::path presets = fs::u8path(current_preset_path(runtime)).parent_path();

      fill_path(menu.local_files_text, sizeof(menu.local_files_text), menu.addon_directory);

      if (!menu.presets_editing) {
         fill_path(menu.presets_text, sizeof(menu.presets_text), presets);
      }

      ShellPathRow local = shell_path_row("##local_files", local_label, button_width, menu.local_files_text,
                                          sizeof(menu.local_files_text), true,
                                          "The kit folder: overlay.exe, PrismShadeEngine.dll, this add-on and logs. It is "
                                          "wherever the kit was unpacked.");

      if (local.open) {
         open_folder(menu.addon_directory);
      }

      if (local.copy) {
         copy_path(menu.local_files_text, "local files");
      }

      ShellPathRow preset_row = shell_path_row("##presets", presets_label, button_width, menu.presets_text,
                                               sizeof(menu.presets_text), false,
                                               "Where the current preset is kept. Type or paste another folder and press "
                                               "Enter to use it.");
      menu.presets_editing = preset_row.editing;

      if (preset_row.open) {
         open_folder(presets);
      }

      if (preset_row.copy) {
         copy_path(menu.presets_text, "presets");
      }

      if (preset_row.submitted) {
         menu.presets_editing = false;
         change_presets_folder(runtime, cleaned_path_text(menu.presets_text));
      }

      draw_notice(menu.folders_notice);
      duplicates_row(runtime);
   }
}

void draw_settings(effect_runtime *runtime)
{
   MenuState &menu = state();
   Prefs &prefs = menu.prefs;

   // The scopes rebuild from the preferences every frame, so `apply` needs
   // no step of its own; `save` is handled once the hand is off the control.
   shell_card_begin("##look_card");
   shell_look_section(&prefs);
   shell_card_end();

   shell_card_begin("##keys_card");
   keybinds_card(runtime);
   shell_card_end();

   shell_card_begin("##folders_card");
   folders_card(runtime);
   shell_card_end();

   // Keybinds are PrismShade's and the overlay's, not this window's, so they
   // survive the reset.
   {
      const char *reset_label = MS_ICON_UNDO " Reset window settings";
      const float avail_w = ImGui::GetContentRegionAvail().x;
      const float btn_w = ImGui::CalcTextSize(reset_label).x + ImGui::GetStyle().FramePadding.x * 2.0f + 16.0f * (ImGui::GetFontSize() / 16.0f);
      if (avail_w > btn_w) {
         ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail_w - btn_w) * 0.5f);
      }
      if (material_button(reset_label)) {
         Prefs fresh;
         std::copy(std::begin(prefs.keys), std::end(prefs.keys), std::begin(fresh.keys));
         std::copy(std::begin(prefs.key_chosen), std::end(prefs.key_chosen), std::begin(fresh.key_chosen));
         prefs = fresh;
      }
   }

   ImGui::Dummy(ImVec2(0.0f, 14.0f * (ImGui::GetFontSize() / 16.0f)));
}

double steady_seconds()
{
   static const double frequency = [] {
      LARGE_INTEGER value{};
      QueryPerformanceFrequency(&value);
      return static_cast<double>(value.QuadPart != 0 ? value.QuadPart : 1);
   }();
   LARGE_INTEGER counter{};
   QueryPerformanceCounter(&counter);

   return static_cast<double>(counter.QuadPart) / frequency;
}

// The refresh rate of the monitor the overlay is on; zero when Windows does
// not say.
double display_refresh(HWND window)
{
   HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
   MONITORINFOEXW info{};
   info.cbSize = sizeof(info);

   if (monitor == nullptr || !GetMonitorInfoW(monitor, &info)) {
      return 0.0;
   }

   DEVMODEW mode{};
   mode.dmSize = sizeof(mode);
   bool known = EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) != FALSE && mode.dmDisplayFrequency > 1;

   return known ? static_cast<double>(mode.dmDisplayFrequency) : 0.0;
}

// Runs every presented frame: one more overlay frame, the game frames the
// overlay counted so far, and now and then the display's refresh rate.
void track_frames(effect_runtime *runtime)
{
   MenuState &menu = state();
   FrameStats &stats = menu.frame_stats;
   Keybinds &keys = menu.keybinds;
   double now = steady_seconds();

   stats.presented++;
   stats.overlay.sample(now, stats.presented);

   bool asks_for_counters = !stats.counters_asked && keys.game_window != nullptr && keys.input_message != 0;

   if (asks_for_counters) {
      stats.counters_asked = true;
      LRESULT address = SendMessageW(keys.game_window, keys.input_message, prismshade::windows::OverlayCounters, 0);
      const auto *counters = reinterpret_cast<const prismshade::windows::OverlayFrameCounters *>(address);
      bool usable = counters != nullptr && counters->size >= sizeof(prismshade::windows::OverlayFrameCounters);
      stats.counters = usable ? counters : nullptr;
   }

   if (stats.counters != nullptr) {
      stats.game.sample(now, stats.counters->captured_frames);
      stats.shown.sample(now, stats.counters->presented_frames);
   }

   if (--stats.refresh_countdown <= 0) {
      stats.refresh = display_refresh(static_cast<HWND>(runtime->get_hwnd()));
      stats.refresh_countdown = kRefreshFrames;
   }
}

// Tells the overlay how often to draw over the game. Posted only when it
// changes.
void update_frame_pacing()
{
   MenuState &menu = state();
   FrameStats &stats = menu.frame_stats;
   const Keybinds &keys = menu.keybinds;

   if (keys.game_window == nullptr || keys.input_message == 0) {
      return;
   }

   std::uint32_t mode = prismshade::windows::OverlayPacingDisplay;

   if (menu.prefs.frame_limit == FrameLimit::match_game) {
      mode = prismshade::windows::OverlayPacingMatchGame;
   } else if (menu.prefs.frame_limit == FrameLimit::custom) {
      mode = prismshade::windows::OverlayPacingLimited;
   }

   std::uint32_t rate = static_cast<std::uint32_t>(std::clamp(menu.prefs.frame_rate_limit, kMinFrameRateLimit, kMaxFrameRateLimit));
   std::uint32_t pacing = mode | (rate << 8);

   if (stats.pacing_sent && pacing == stats.sent_pacing) {
      return;
   }

   PostMessageW(keys.game_window, keys.input_message, prismshade::windows::OverlayFramePacing, static_cast<LPARAM>(pacing));
   stats.sent_pacing = pacing;
   stats.pacing_sent = true;
}

void update_framegen_config()
{
   MenuState &menu = state();
   FrameStats &stats = menu.frame_stats;
   const Keybinds &keys = menu.keybinds;

   if (keys.game_window == nullptr || keys.input_message == 0) {
      return;
   }

   const std::uint32_t mult = static_cast<std::uint32_t>(std::clamp(menu.prefs.framegen_multiplier, 2, 6));
   const std::uint32_t num_gen = mult - 1u;
   const std::uint32_t up_mode = static_cast<std::uint32_t>(std::clamp(menu.prefs.upscale_mode, 0, 6));
   const std::uint32_t packed = (menu.prefs.framegen_enabled ? 1u : 0u)
      | (menu.prefs.framegen_under_ui ? 2u : 0u)
      | (up_mode != 0u ? 4u : 0u)
      | (menu.prefs.raytracing_enabled ? 8u : 0u)
      | (menu.prefs.raytracing_world_cache ? 16u : 0u)
      | 32u
      | (menu.prefs.framegen_auto_bypass ? 64u : 0u)
      | (menu.performance_mode_active ? 128u : 0u)
      | (num_gen << 8)
      | (up_mode << 16);

   if (stats.framegen_sent && packed == stats.sent_framegen) {
      return;
   }

   PostMessageW(keys.game_window, keys.input_message, prismshade::windows::OverlayFrameGenConfig, static_cast<LPARAM>(packed));
   stats.sent_framegen = packed;
   stats.framegen_sent = true;
}

void update_weather_config()
{
   MenuState &menu = state();
   FrameStats &stats = menu.frame_stats;
   const Keybinds &keys = menu.keybinds;

   if (keys.game_window == nullptr || keys.input_message == 0) {
      return;
   }

   prismshade::windows::OverlayWeatherSettings cfg{};
   cfg.size = sizeof(cfg);
   cfg.enabled = menu.prefs.weather_enabled ? 1u : 0u;
   cfg.weather_preset = static_cast<std::uint32_t>(std::clamp(menu.prefs.weather_preset, 0, 8));
   cfg.skybox_mode = static_cast<std::uint32_t>(std::clamp(menu.prefs.skybox_mode, 0, 7));
   cfg.intensity = std::clamp(menu.prefs.weather_intensity, 0.0f, 1.0f);
   cfg.wind = std::clamp(menu.prefs.weather_wind, 0.0f, 1.0f);
   cfg.particle_size = std::clamp(menu.prefs.weather_particle_size, 0.0f, 1.0f);
   cfg.surface_effect = std::clamp(menu.prefs.weather_surface_effect, 0.0f, 1.0f);
   cfg.fog_density = std::clamp(menu.prefs.weather_fog_density, 0.0f, 1.0f);
   cfg.sun_bloom = std::clamp(menu.prefs.weather_sun_bloom, 0.0f, 1.0f);
   cfg.sun_elevation = std::clamp(menu.prefs.weather_sun_elevation, 0.02f, 0.96f);
   cfg.sun_azimuth = std::clamp(menu.prefs.weather_sun_azimuth, 0.0f, 1.0f);
   cfg.sky_exposure = std::clamp(menu.prefs.weather_sky_exposure, 0.25f, 2.5f);
   cfg.weather_distance = std::clamp(menu.prefs.weather_distance, 75.0f, 2000.0f);
   cfg.use_raytracing = menu.prefs.weather_use_raytracing ? 1u : 0u;
   if (!menu.prefs.weather_custom_skybox.empty()) {
      _snprintf_s(cfg.custom_skybox_path, sizeof(cfg.custom_skybox_path), _TRUNCATE, "%s",
                  menu.prefs.weather_custom_skybox.c_str());
   }

   if (stats.weather_sent && std::memcmp(&cfg, &stats.sent_weather, sizeof(cfg)) == 0) {
      return;
   }

   SendMessageW(keys.game_window, keys.input_message, prismshade::windows::OverlayWeatherConfig,
                reinterpret_cast<LPARAM>(&cfg));
   stats.sent_weather = cfg;
   stats.weather_sent = true;
}

void update_neural_config()
{
   MenuState &menu = state();
   FrameStats &stats = menu.frame_stats;
   const Keybinds &keys = menu.keybinds;

   if (keys.game_window == nullptr || keys.input_message == 0) {
      return;
   }

   prismshade::windows::OverlayNeuralSettings cfg{};
   cfg.size = sizeof(cfg);
   cfg.enabled = (menu.prefs.neural_enabled && !menu.performance_mode_active) ? 1u : 0u;
   cfg.backend_mode = static_cast<std::uint32_t>(std::clamp(menu.prefs.neural_backend, 0, 2));
   cfg.quality_preset = static_cast<std::uint32_t>(std::clamp(menu.prefs.neural_quality, 0, 5));
   cfg.model_preset = static_cast<std::uint32_t>(std::clamp(menu.prefs.neural_model_preset, 0, 3));
   cfg.style = static_cast<std::uint32_t>(std::clamp(menu.prefs.neural_style, 0, 3));
   cfg.passes = static_cast<std::uint32_t>(std::clamp(menu.prefs.neural_passes, 1, 10));
   cfg.transfer_mode = static_cast<std::uint32_t>(std::clamp(menu.prefs.neural_transfer_mode, 0, 2));
   cfg.stage = static_cast<std::uint32_t>(std::clamp(menu.prefs.neural_stage, 0, 1));
   cfg.auto_mask = menu.prefs.neural_auto_mask ? 1u : 0u;
   cfg.foveated = menu.prefs.neural_foveated ? 1u : 0u;
   cfg.pre_enhance = menu.prefs.neural_pre_enhance ? 1u : 0u;
   cfg.working_scale = std::clamp(menu.prefs.neural_working_scale, 0.35f, 1.00f);
   cfg.intensity = std::clamp(menu.prefs.neural_intensity, 0.0f, 2.0f);
   cfg.local_structure = std::clamp(menu.prefs.neural_local_structure, 0.0f, 2.5f);
   cfg.local_tone = std::clamp(menu.prefs.neural_local_tone, 0.0f, 2.5f);
   cfg.skin_structure = std::clamp(menu.prefs.neural_skin_structure, -1.0f, 1.5f);
   cfg.transfer_strength = std::clamp(menu.prefs.neural_transfer_strength, 0.0f, 1.5f);
   cfg.colour_strength = std::clamp(menu.prefs.neural_colour_strength, 0.0f, 1.5f);
   cfg.hdr_expansion = std::clamp(menu.prefs.neural_hdr_expansion, 0.5f, 2.5f);
   cfg.max_ratio = std::clamp(menu.prefs.neural_max_ratio, 1.2f, 6.0f);
   cfg.sharpness = std::clamp(menu.prefs.neural_sharpness, 0.0f, 1.0f);

   if (stats.neural_sent && std::memcmp(&cfg, &stats.sent_neural, sizeof(cfg)) == 0) {
      return;
   }

   SendMessageW(keys.game_window, keys.input_message, prismshade::windows::OverlayNeuralConfig,
                reinterpret_cast<LPARAM>(&cfg));
   stats.sent_neural = cfg;
   stats.neural_sent = true;
}

std::string whole_number(double value)
{
   return value < 0.0 ? std::string("--") : std::to_string(static_cast<long long>(value + 0.5));
}

std::string percent_text(double value)
{
   return value < 0.0 ? std::string("--") : whole_number(value) + "%";
}

std::string gigabytes(double bytes)
{
   if (bytes < 0.0) {
      return "--";
   }

   char text[32];
   std::snprintf(text, sizeof(text), "%.1f GB", bytes / kBytesPerGigabyte);

   return text;
}

std::string used_of_total(double used, double total)
{
   if (used < 0.0 || total <= 0.0) {
      return gigabytes(used);
   }

   char text[48];
   std::snprintf(text, sizeof(text), "%.1f / %.1f GB", used / kBytesPerGigabyte, total / kBytesPerGigabyte);

   return text;
}

std::string frame_time(double rate)
{
   if (rate <= 0.0) {
      return "Waiting for frames";
   }

   char text[48];
   std::snprintf(text, sizeof(text), "%.1f ms a frame", 1000.0 / rate);

   return text;
}

std::string refresh_text(double refresh)
{
   return refresh > 0.0 ? whole_number(refresh) + " Hz" : std::string("its refresh rate");
}

void frame_rate_card()
{
   MenuState &menu = state();
   FrameStats &stats = menu.frame_stats;
   Prefs &prefs = menu.prefs;
   ImGuiStyle &style = ImGui::GetStyle();
   bool over_game = menu.keybinds.game_window != nullptr;

   shell_section("Frame rate");

   double game_rate = stats.game.rate();
   double shown_rate = stats.shown.rate();
   bool use_shown = shown_rate > 1.0;
   double overlay_rate = use_shown ? shown_rate : stats.overlay.rate();
   const auto &overlay_history = use_shown ? stats.shown.history() : stats.overlay.history();
   float scale = static_cast<float>(std::max({stats.refresh, game_rate, overlay_rate, 30.0}) * 1.1);

   for (float value : stats.game.history()) {
      scale = std::max(scale, value * 1.1f);
   }

   for (float value : overlay_history) {
      scale = std::max(scale, value * 1.1f);
   }

   float width = (ImGui::GetContentRegionAvail().x - style.ItemSpacing.x) * 0.5f;
   std::string game_detail = over_game ? frame_time(game_rate) : std::string("Shown over the game");

   shell_stat("##roblox", "Roblox", over_game ? whole_number(game_rate) : std::string("--"), "FPS", game_detail,
              stats.game.history(), scale, width);
   ImGui::SameLine(0.0f, style.ItemSpacing.x);
   shell_stat("##overlay", "Overlay", whole_number(overlay_rate), "FPS", frame_time(overlay_rate), overlay_history,
              scale, width);

   shell_card_begin("##fps_card");
   shell_toggle_row("##fps_counter", "Show FPS over the game", "Shows Roblox and Overlay rates in a corner",
                    &prefs.fps_counter);

   static const char *const kCorners[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
   int corner = static_cast<int>(prefs.fps_corner);

   ImGui::BeginDisabled(!prefs.fps_counter);

   if (shell_combo_row("##fps_corner", "Corner", kCorners, kScreenCornerCount, &corner)) {
      prefs.fps_corner = static_cast<ScreenCorner>(corner);
   }

   ImGui::EndDisabled();

   std::string note = "Roblox's rate caps at your display refresh (" + refresh_text(stats.refresh) + ").";
   draw_notice_text(note.c_str(), false);

   // What the display actually receives. With frame generation on this sits
   // above the captured rate, and the ratio is the honest multiplier.
   const double shown = stats.shown.rate();
   const double captured = stats.game.rate();
   if (shown > 1.0) {
      char line[160]{};
      if (captured > 1.0 && shown > captured * 1.2) {
         _snprintf_s(line, sizeof(line), _TRUNCATE, "Presented %.0f FPS (%.1fx captured)",
            shown, shown / captured);
      } else {
         _snprintf_s(line, sizeof(line), _TRUNCATE, "Presented %.0f FPS", shown);
      }
      draw_notice_text(line, false);
   }
   shell_card_end();
}

void overlay_limit_card()
{
   MenuState &menu = state();
   Prefs &prefs = menu.prefs;
   ImGuiStyle &style = ImGui::GetStyle();
   double refresh = menu.frame_stats.refresh;

   shell_card_begin("##pacing_card");
   shell_section("Overlay frame rate");

   static const char *const kLimits[] = {"Display", "Roblox", "Custom"};
   int limit = static_cast<int>(prefs.frame_limit);
   std::string hint;

   if (prefs.frame_limit == FrameLimit::display) {
      hint = "Caps the overlay to your display's refresh rate (" + refresh_text(refresh)
             + "), skipping extra frames when Roblox runs faster.";
   } else if (prefs.frame_limit == FrameLimit::match_game) {
      hint = "Draws only when Roblox shows a new frame, so the overlay never works harder than the game; at least ten "
             "times a second while the game is still.";
   } else {
      hint = "Draws at most this many times a second, skipping a Roblox frame rather than showing it late; a limit above "
             "your display's refresh draws once per refresh.";
   }

   if (shell_choice_row("##frame_limit", "Limit", kLimits, kFrameLimitCount, &limit, hint.c_str())) {
      prefs.frame_limit = static_cast<FrameLimit>(limit);
   }

   if (prefs.frame_limit == FrameLimit::custom) {
      ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * kSettingsWidgetShare - style.ItemInnerSpacing.x);
      ImGui::SliderInt("Frame rate limit", &prefs.frame_rate_limit, kMinFrameRateLimit, kMaxFrameRateLimit, "%d FPS",
                       ImGuiSliderFlags_AlwaysClamp);
   }

   if (menu.keybinds.game_window == nullptr) {
      draw_notice_text("The limit applies while the overlay runs over the game.", false);
   }
   shell_card_end();
}

std::string process_shares(double game, double overlay, bool over_game, std::string (*format)(double))
{
   std::string text = over_game ? "Roblox " + format(game) + "  \xC2\xB7  " : std::string();

   return text + "Overlay " + format(overlay);
}

void system_card(const SystemSnapshot &system, bool over_game)
{
   shell_card_begin("##system_card");
   shell_section("System");

   float cpu = system.cpu_percent < 0.0 ? -1.0f : static_cast<float>(system.cpu_percent / 100.0);
   shell_meter_row("CPU", system.cpu_name, percent_text(system.cpu_percent), cpu,
                   process_shares(system.game_cpu_percent, system.overlay_cpu_percent, over_game, percent_text));

   float gpu = system.gpu_percent < 0.0 ? -1.0f : static_cast<float>(system.gpu_percent / 100.0);
   shell_meter_row("GPU", system.gpu_name, percent_text(system.gpu_percent), gpu,
                   process_shares(system.game_gpu_percent, system.overlay_gpu_percent, over_game, percent_text));

   bool video_known = system.gpu_memory_used >= 0.0 && system.gpu_memory_total > 0.0;
   float video = video_known ? static_cast<float>(system.gpu_memory_used / system.gpu_memory_total) : -1.0f;
   shell_meter_row("GPU memory", "", used_of_total(system.gpu_memory_used, system.gpu_memory_total), video,
                   "Dedicated video memory in use by every program");

   bool memory_known = system.memory_used >= 0.0 && system.memory_total > 0.0;
   float memory = memory_known ? static_cast<float>(system.memory_used / system.memory_total) : -1.0f;
   shell_meter_row("Memory", "RAM", used_of_total(system.memory_used, system.memory_total), memory,
                   process_shares(system.game_memory, system.overlay_memory, over_game, gigabytes));

   ImGui::Spacing();
   draw_notice_text(system.sampled ? "Updated every second while this page is open." : "Reading the system...", false);
   shell_card_end();
}

void effects_card()
{
   MenuState &menu = state();
   const EffectPrefs active = effective_effect_prefs(menu.prefs, menu.recording);
   bool steady_effects = active.steady_effects;
   bool real_depth = active.real_depth;
   bool follow_game_camera = active.follow_game_camera;
   const bool enabled = !menu.recording;

   shell_card_begin("##effects_card");
   shell_section("Effects");
   if (shell_toggle_row("##steady_effects", "Steady effects",
                        "Smooths shimmer in depth-based effects", &steady_effects, enabled)) {
      menu.prefs.steady_effects = steady_effects;
   }
   if (shell_toggle_row("##real_depth", "Real distances",
                        "Uses real-world linear depth instead of raw depth", &real_depth, enabled)) {
      menu.prefs.real_depth = real_depth;
   }
   if (shell_toggle_row("##follow_game_camera", "Follow game camera",
                        "Matches effect FOV to the game's camera", &follow_game_camera, enabled)) {
      menu.prefs.follow_game_camera = follow_game_camera;
   }
   if (menu.recording) {
      ImGui::TextDisabled("Paused while recording. Your saved settings return when the take ends.");
   }
   shell_card_end();
}

void frame_gen_card()
{
   MenuState &menu = state();
   Prefs &prefs = menu.prefs;
   const auto *counters = menu.frame_stats.counters;
   const std::uint32_t backend = counters != nullptr ? counters->framegen_backend : 0u;
   const std::uint32_t max_gen = counters != nullptr && counters->framegen_max_gen > 0
      ? std::min(counters->framegen_max_gen, 5u) : 1u;

   const bool requested = counters != nullptr && counters->framegen_requested != 0u;
   const char *backend_label = backend == 1u ? "NVIDIA DLSS Frame Generation"
      : backend == 2u ? "AMD FSR 3.1 Frame Generation"
      : requested ? "Not active (requested backend unavailable — check PrismShade logs)"
      : "Not active (enable Frame generation in launcher Settings)";

   shell_card_begin("##framegen_card");
   shell_section("Frame generation");
   draw_notice_text(backend_label, false);

   const bool available = backend != 0u;
   ImGui::BeginDisabled(!available);

   bool fg_changed = false;
   if (shell_toggle_row("##fg_enabled", "Enable frame generation",
                        "Pause or resume generated frames live", &prefs.framegen_enabled)) {
      fg_changed = true;
   }

   static const char *const kMultipliers[] = {
      "2x (1 generated)",
      "3x (2 generated)",
      "4x (3 generated)",
      "5x (4 generated)",
      "6x (5 generated)",
   };
   const int max_choices = static_cast<int>(max_gen);
   int choice = std::clamp(prefs.framegen_multiplier - 2, 0, max_choices - 1);
   ImGui::BeginDisabled(!prefs.framegen_enabled || max_choices <= 1);
   if (shell_combo_row("##fg_mult", "Multiplier", kMultipliers, max_choices, &choice)) {
      prefs.framegen_multiplier = choice + 2;
      fg_changed = true;
   }
   ImGui::EndDisabled();

   if (shell_toggle_row("##fg_under_ui", "Use with Under-UI",
                        "Keep frame generation active with Under-UI effects", &prefs.framegen_under_ui)) {
      fg_changed = true;
   }

   ImGui::BeginDisabled(!prefs.framegen_enabled);
   if (shell_toggle_row("##fg_auto_bypass", "Auto-bypass at display refresh",
                        "Pause frame gen when Roblox already reaches your display's refresh rate",
                        &prefs.framegen_auto_bypass)) {
      fg_changed = true;
   }
   ImGui::EndDisabled();

   ImGui::EndDisabled();

   const bool dlaa_supported = counters != nullptr && counters->framegen_dlaa_supported != 0u;
   static const char *const kDlssModes[] = {
      "Off",
      "DLAA (100% Native)",
      "Quality (67%)",
      "Balanced (58%)",
      "Performance (50%)",
      "Ultra Performance (33%)",
      "Supersampling (1.5x)",
   };
   static const char *const kFsrModes[] = {
      "Off",
      "FSR Native AA (100%)",
      "Quality (67%)",
      "Balanced (58%)",
      "Performance (50%)",
      "Ultra Performance (33%)",
      "Supersampling (1.5x)",
   };
   const char *upscale_label = backend == 2u ? "AMD FSR 3.1"
      : backend == 1u ? "NVIDIA DLSS"
      : "Upscaling / AA";
   const char *const *mode_list = backend == 2u ? kFsrModes : kDlssModes;
   int up_choice = std::clamp(prefs.upscale_mode, 0, 6);
   ImGui::BeginDisabled(!dlaa_supported);
   if (shell_combo_row("##fg_upscale_mode", upscale_label, mode_list, 7, &up_choice)) {
      prefs.upscale_mode = up_choice;
      fg_changed = true;
   }
   ImGui::EndDisabled();
   if (fg_changed && persist_prefs(menu)) {
      menu.written_prefs = menu.prefs;
   }
   if (dlaa_supported && prefs.upscale_mode > 0) {
      draw_notice_text(
         backend == 2u
            ? "AMD FSR 3.1 runs Under-UI so HUD text stays crisp."
            : "NVIDIA DLSS runs Under-UI so HUD text stays crisp.",
         false);
   }

   if (available && prefs.framegen_enabled) {
      char info[128]{};
      const std::uint32_t target_mult = std::min(static_cast<std::uint32_t>(std::clamp(prefs.framegen_multiplier, 2, 6)),
         max_gen + 1u);
      _snprintf_s(info, sizeof(info), _TRUNCATE,
         "Target: %ux (up to %ux on this GPU). Pauses while the menu is open.",
         target_mult, max_gen + 1u);
      draw_notice_text(info, false);
   }
   shell_card_end();
}

void ray_tracing_card()
{
   MenuState &menu = state();
   Prefs &prefs = menu.prefs;
   const auto *counters = menu.frame_stats.counters;
   const bool supported = counters != nullptr && counters->raytracing_supported != 0u;
   const bool active = supported && counters->raytracing_active != 0u;
   const std::uint32_t keyframes = counters != nullptr ? counters->raytracing_keyframes : 0u;

   char status[160]{};
   if (active) {
      if (prefs.raytracing_world_cache) {
         _snprintf_s(status, sizeof(status), _TRUNCATE,
            "DXR 1.1 Active · %u/8 world keyframes", keyframes);
      } else {
         _snprintf_s(status, sizeof(status), _TRUNCATE,
            "DXR 1.1 Active · Live scene view");
      }
   } else if (supported && prefs.over_ui) {
      _snprintf_s(status, sizeof(status), _TRUNCATE,
         "DXR 1.1 Ready — turn off Over UI on Home to activate");
   } else if (supported && prefs.raytracing_enabled) {
      _snprintf_s(status, sizeof(status), _TRUNCATE,
         "DXR 1.1 Armed — enable an SSR or RT/GI effect to activate");
   } else if (supported) {
      _snprintf_s(status, sizeof(status), _TRUNCATE, "DXR 1.1 Ready");
   } else {
      _snprintf_s(status, sizeof(status), _TRUNCATE,
         "Unavailable (requires D3D12 bridge and a DXR 1.1 GPU)");
   }

   shell_card_begin("##raytracing_card");
   shell_section("Ray tracing");
   draw_notice_text(status, false);

   ImGui::BeginDisabled(!supported);
   bool rt_changed = false;
   if (shell_toggle_row("##rt_enabled", "Enable ray tracing",
                        "Hardware DXR reflections, AO, and GI under Roblox UI",
                        &prefs.raytracing_enabled)) {
      rt_changed = true;
   }

   ImGui::BeginDisabled(!prefs.raytracing_enabled);
   if (shell_toggle_row("##rt_world_cache", "World-space off-screen cache",
                        "Caches off-screen meshes and sky probe",
                        &prefs.raytracing_world_cache)) {
      rt_changed = true;
   }
   ImGui::EndDisabled();
   ImGui::EndDisabled();
   if (rt_changed && persist_prefs(menu)) {
      menu.written_prefs = menu.prefs;
   }

   if (supported && prefs.raytracing_enabled) {
      if (prefs.over_ui) {
         draw_notice_text(
            "Over UI is on — turn it off on Home to run hardware ray tracing on the 3D scene.",
            true);
      } else if (category_header("Supported shaders", "##rt_supported_shaders", false)) {
         draw_notice_text(
            "Feeds installed reflection and GI shaders automatically: qUINT_ssr, BaBa_SSR, iMMERSE RTGI, DH_UBER_RT, RadiantGI, Quark GI, and compatible depth-based effects.",
            false);
      }
   }
   shell_card_end();
}

void advanced_debug_card()
{
   Prefs &prefs = state().prefs;
   shell_card_begin("##perf_debug_card");
   if (category_header("Advanced / Debug", "##perf_debug_header", false)) {
      if (shell_toggle_row("##pass_order", "Record pass order",
                           "Logs render-target bind order this session",
                           &prefs.pass_order_log)) {
         sync_pass_order_flag(prefs);
      }
      draw_notice_text(
         "Writes %TEMP%\\prismshade-pass-order-<pid>.log while enabled. Used to diagnose the scene/UI boundary; leave off during normal play.",
         false);
   }
   shell_card_end();
}

void draw_page_description(const char *text);

fs::path weather_skyboxes_folder()
{
   wchar_t local_app[MAX_PATH]{};
   DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", local_app, MAX_PATH);
   fs::path root = (len > 0 && len < MAX_PATH) ? fs::path(local_app) : fs::temp_directory_path();
   return root / L"PrismShade" / L"Skyboxes";
}

void apply_weather_preset_defaults(Prefs &prefs, int preset)
{
   prefs.weather_enabled = true;
   prefs.weather_preset = preset;
   switch (preset) {
   case 0: // Clear
      prefs.skybox_mode = 1;
      prefs.weather_intensity = 0.0f;
      prefs.weather_wind = 0.15f;
      prefs.weather_surface_effect = 0.0f;
      prefs.weather_fog_density = 0.12f;
      prefs.weather_sun_bloom = 0.45f;
      prefs.weather_sun_elevation = 0.52f;
      prefs.weather_sky_exposure = 1.05f;
      break;
   case 1: // Sunny
      prefs.skybox_mode = 1;
      prefs.weather_intensity = 0.45f;
      prefs.weather_wind = 0.15f;
      prefs.weather_particle_size = 0.40f;
      prefs.weather_surface_effect = 0.0f;
      prefs.weather_fog_density = 0.18f;
      prefs.weather_sun_bloom = 0.80f;
      prefs.weather_sun_elevation = 0.36f;
      prefs.weather_sky_exposure = 1.15f;
      break;
   case 2: // Overcast
      prefs.skybox_mode = 3;
      prefs.weather_intensity = 0.0f;
      prefs.weather_wind = 0.28f;
      prefs.weather_surface_effect = 0.0f;
      prefs.weather_fog_density = 0.35f;
      prefs.weather_sun_bloom = 0.35f;
      prefs.weather_sun_elevation = 0.48f;
      prefs.weather_sky_exposure = 0.95f;
      break;
   case 3: // Snow
      prefs.skybox_mode = 3;
      prefs.weather_intensity = 0.78f;
      prefs.weather_wind = 0.24f;
      prefs.weather_particle_size = 0.45f;
      prefs.weather_surface_effect = 0.65f;
      prefs.weather_fog_density = 0.46f;
      prefs.weather_sun_bloom = 0.22f;
      prefs.weather_sun_elevation = 0.16f;
      prefs.weather_sky_exposure = 1.00f;
      break;
   case 4: // Blizzard
      prefs.skybox_mode = 3;
      prefs.weather_intensity = 0.96f;
      prefs.weather_wind = 0.85f;
      prefs.weather_particle_size = 0.72f;
      prefs.weather_surface_effect = 0.90f;
      prefs.weather_fog_density = 0.75f;
      prefs.weather_sun_bloom = 0.30f;
      prefs.weather_sun_elevation = 0.35f;
      prefs.weather_sky_exposure = 0.92f;
      break;
   case 5: // Rain
      prefs.skybox_mode = 4;
      prefs.weather_intensity = 0.75f;
      prefs.weather_wind = 0.35f;
      prefs.weather_particle_size = 0.52f;
      prefs.weather_surface_effect = 0.78f;
      prefs.weather_fog_density = 0.44f;
      prefs.weather_sun_bloom = 0.22f;
      prefs.weather_sun_elevation = 0.45f;
      prefs.weather_sky_exposure = 0.88f;
      break;
   case 6: // Thunderstorm
      prefs.skybox_mode = 4;
      prefs.weather_intensity = 0.95f;
      prefs.weather_wind = 0.78f;
      prefs.weather_particle_size = 0.65f;
      prefs.weather_surface_effect = 0.92f;
      prefs.weather_fog_density = 0.58f;
      prefs.weather_sun_bloom = 0.15f;
      prefs.weather_sun_elevation = 0.40f;
      prefs.weather_sky_exposure = 0.78f;
      break;
   case 7: // Fog
      prefs.skybox_mode = 3;
      prefs.weather_intensity = 0.15f;
      prefs.weather_wind = 0.15f;
      prefs.weather_surface_effect = 0.0f;
      prefs.weather_fog_density = 0.88f;
      prefs.weather_sun_bloom = 0.40f;
      prefs.weather_sun_elevation = 0.30f;
      prefs.weather_sky_exposure = 0.90f;
      break;
   case 8: // Sakura
      prefs.skybox_mode = 2;
      prefs.weather_intensity = 0.68f;
      prefs.weather_wind = 0.40f;
      prefs.weather_particle_size = 0.62f;
      prefs.weather_surface_effect = 0.0f;
      prefs.weather_fog_density = 0.24f;
      prefs.weather_sun_bloom = 0.68f;
      prefs.weather_sun_elevation = 0.22f;
      prefs.weather_sky_exposure = 1.05f;
      break;
   default:
      break;
   }
}

void apply_skybox_preset_defaults(Prefs &prefs, int sky_mode)
{
   prefs.weather_enabled = true;
   prefs.skybox_mode = std::clamp(sky_mode, 0, 7);
   switch (prefs.skybox_mode) {
   case 0: // Game Sky
      prefs.weather_sun_bloom = 0.25f;
      prefs.weather_sky_exposure = 1.00f;
      break;
   case 1: // Clear Sun
      prefs.weather_sun_bloom = 0.72f;
      prefs.weather_sun_elevation = 0.44f;
      prefs.weather_sky_exposure = 1.08f;
      prefs.weather_fog_density = 0.16f;
      break;
   case 2: // Golden Hour
      prefs.weather_sun_bloom = 0.82f;
      prefs.weather_sun_elevation = 0.16f;
      prefs.weather_sky_exposure = 1.06f;
      prefs.weather_fog_density = 0.26f;
      break;
   case 3: // Winter
      prefs.weather_sun_bloom = 0.22f;
      prefs.weather_sun_elevation = 0.16f;
      prefs.weather_sky_exposure = 1.00f;
      prefs.weather_fog_density = 0.46f;
      break;
   case 4: // Storm
      prefs.weather_sun_bloom = 0.18f;
      prefs.weather_sun_elevation = 0.42f;
      prefs.weather_sky_exposure = 0.84f;
      prefs.weather_fog_density = 0.48f;
      break;
   case 5: // Starry Night
      prefs.weather_sun_bloom = 0.28f;
      prefs.weather_sun_elevation = 0.56f;
      prefs.weather_sky_exposure = 1.05f;
      prefs.weather_fog_density = 0.22f;
      break;
   case 6: // Aurora
      prefs.weather_sun_bloom = 0.30f;
      prefs.weather_sun_elevation = 0.52f;
      prefs.weather_sky_exposure = 1.12f;
      prefs.weather_fog_density = 0.24f;
      break;
   case 7: // Custom
      prefs.weather_sky_exposure = 1.00f;
      break;
   default:
      break;
   }
}

void draw_weather()
{
   MenuState &menu = state();
   Prefs &prefs = menu.prefs;
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   bool changed = false;

   static std::vector<std::string> cached_skyboxes;
   static ULONGLONG skyboxes_scanned_at = 0;
   const ULONGLONG now = GetTickCount64();
   auto scan_skyboxes = [&]() {
      cached_skyboxes.clear();
      std::error_code ec;
      const fs::path folder = weather_skyboxes_folder();
      fs::create_directories(folder, ec);
      if (fs::exists(folder, ec)) {
         for (const auto &entry : fs::directory_iterator(folder, ec)) {
            std::error_code entry_ec;
            if (!entry.is_regular_file(entry_ec) || entry_ec) continue;
            std::string ext = entry.path().extension().u8string();
            for (char &ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp") {
               cached_skyboxes.push_back(entry.path().u8string());
            }
         }
         std::sort(cached_skyboxes.begin(), cached_skyboxes.end());
      }
      skyboxes_scanned_at = GetTickCount64();
   };
   if (skyboxes_scanned_at == 0 || now - skyboxes_scanned_at > 5000ULL) {
      scan_skyboxes();
   }

   // --- Card 1: Sky & Atmosphere (skybox, sun bloom, sun position, horizon fog) ---
   shell_card_begin("##weather_sky_card");
   shell_section("Sky & atmosphere");

   if (shell_toggle_row("##weather_enabled", "Enable weather & sky",
                        "Runs natively under Roblox UI so SSR & DXR reflect the custom sky",
                        &prefs.weather_enabled)) {
      changed = true;
   }

   ImGui::BeginDisabled(!prefs.weather_enabled);

   static const char *const kSkyboxNames[8] = {
      "Game Sky",
      "Clear Sun",
      "Golden Hour",
      "Winter",
      "Storm",
      "Starry Night",
      "Aurora",
      "Custom",
   };
   const float sky_avail_w = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
   const float sky_gap = 8.0f * dp;
   const int sky_cols = 4;
   const float sky_pill_w = std::max(40.0f * dp, (sky_avail_w - sky_gap * static_cast<float>(sky_cols - 1)) / static_cast<float>(sky_cols));
   for (int i = 0; i < 8; ++i) {
      if (i % sky_cols != 0) ImGui::SameLine(0.0f, sky_gap);
      const bool selected = prefs.weather_enabled && prefs.skybox_mode == i;
      char id[48]{};
      _snprintf_s(id, sizeof(id), _TRUNCATE, "##sky_preset_%d", i);
      if (shell_tonal_pill_button(id, kSkyboxNames[i], selected, sky_pill_w)) {
         apply_skybox_preset_defaults(prefs, i);
         if (i == 7 && prefs.weather_custom_skybox.empty() && !cached_skyboxes.empty()) {
            prefs.weather_custom_skybox = cached_skyboxes.front();
         }
         changed = true;
      }
   }
   ImGui::Dummy(ImVec2(0.0f, 4.0f * dp));

   if (prefs.skybox_mode == 7) {
      std::vector<std::string> labels;
      std::vector<const char *> ptrs;
      int selected_img = 0;
      for (std::size_t i = 0; i < cached_skyboxes.size(); ++i) {
         labels.push_back(fs::u8path(cached_skyboxes[i]).filename().u8string());
         if (cached_skyboxes[i] == prefs.weather_custom_skybox) {
            selected_img = static_cast<int>(i);
         }
      }
      for (const auto &s : labels) ptrs.push_back(s.c_str());

      if (!ptrs.empty()) {
         if (shell_combo_row("##weather_custom_sky", "Image file", ptrs.data(),
                             static_cast<int>(ptrs.size()), &selected_img)) {
            prefs.weather_custom_skybox = cached_skyboxes[static_cast<std::size_t>(selected_img)];
            changed = true;
         }
      } else {
         draw_notice_text("Drop any 360° equirectangular .png or .jpg into your Skyboxes folder.", false);
      }

      const float avail = ImGui::GetContentRegionAvail().x;
      const float gap = 8.0f * dp;
      const float btn_w = std::max(80.0f * dp, (avail - gap) * 0.5f);
      if (shell_tonal_pill_button("##open_skyboxes", "Open Skyboxes folder", false, btn_w)) {
         std::error_code ec;
         const fs::path folder = weather_skyboxes_folder();
         fs::create_directories(folder, ec);
         ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
      }
      ImGui::SameLine(0.0f, gap);
      if (shell_tonal_pill_button("##refresh_skyboxes", "Refresh list", false, btn_w)) {
         scan_skyboxes();
      }
   }

   if (shell_slider_row("##weather_sun_bloom", "Sun & sky bloom", &prefs.weather_sun_bloom, 0.0f, 1.0f, "%.2f",
                        "Volumetric sun shafts and atmospheric sky glare")) {
      changed = true;
   }
   if (shell_slider_row("##weather_sun_elev", "Sun height", &prefs.weather_sun_elevation, 0.04f, 0.92f, "%.2f",
                        "Height of the sun or moon above the horizon")) {
      changed = true;
   }
   if (shell_slider_row("##weather_sun_azim", "Sun direction", &prefs.weather_sun_azimuth, 0.0f, 1.0f, "%.2f",
                        "Compass angle around the sky")) {
      changed = true;
   }
   if (shell_slider_row("##weather_sky_exp", "Sky brightness", &prefs.weather_sky_exposure, 0.35f, 1.85f, "%.2fx",
                        "Exposure of the custom or procedural skybox")) {
      changed = true;
   }
   if (shell_slider_row("##weather_fog", "Horizon fog", &prefs.weather_fog_density, 0.0f, 1.0f, "%.2f",
                        "Atmospheric distance fog blended into the skybox horizon")) {
      changed = true;
   }

   ImGui::EndDisabled();
   shell_card_end();

   // --- Card 2: Weather Presets, Precipitation, Surface Snow/Wetness & RT Sync ---
   shell_card_begin("##weather_fx_card");
   shell_section("Weather");

   static const char *const kPresetLabels[9] = {
      "Clear", "Sunny", "Overcast",
      "Snow", "Blizzard", "Rain",
      "Thunderstorm", "Fog", "Sakura",
   };
   const float avail_w = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
   const float pill_gap = 8.0f * dp;
   const int cols = 3;
   const float pill_w = std::max(40.0f * dp, (avail_w - pill_gap * static_cast<float>(cols - 1)) / static_cast<float>(cols));
   for (int i = 0; i < 9; ++i) {
      if (i % cols != 0) ImGui::SameLine(0.0f, pill_gap);
      const bool selected = prefs.weather_enabled && prefs.weather_preset == i;
      char id[48]{};
      _snprintf_s(id, sizeof(id), _TRUNCATE, "##weather_preset_%d", i);
      if (shell_tonal_pill_button(id, kPresetLabels[i], selected, pill_w)) {
         apply_weather_preset_defaults(prefs, i);
         changed = true;
      }
   }

   ImGui::Dummy(ImVec2(0.0f, 6.0f * dp));
   ImGui::BeginDisabled(!prefs.weather_enabled);

   if (shell_slider_row("##weather_intensity", "Intensity", &prefs.weather_intensity, 0.0f, 1.0f, "%.2f",
                        "Density of falling snow, rain, petals, or sunlit dust")) {
      changed = true;
   }
   if (shell_slider_row("##weather_wind", "Wind", &prefs.weather_wind, 0.0f, 1.0f, "%.2f",
                        "Cloud drift speed and precipitation slant")) {
      changed = true;
   }
   if (shell_slider_row("##weather_size", "Particle size", &prefs.weather_particle_size, 0.0f, 1.0f, "%.2f",
                        "Size of foreground bokeh snowflakes, raindrops, or petals")) {
      changed = true;
   }
   if (shell_slider_row("##weather_distance", "Weather distance", &prefs.weather_distance, 75.0f, 2000.0f, "%.0f studs",
                        "How far across the map snow, rain, wet surfaces, and storm curtains extend (75 to 2000 studs)")) {
      changed = true;
   }
   const char *surface_label = (prefs.weather_preset == 3 || prefs.weather_preset == 4)
      ? "Surface snow"
      : (prefs.weather_preset == 5 || prefs.weather_preset == 6 ? "Wet surfaces" : "Surface effect");
   if (shell_slider_row("##weather_surface", surface_label, &prefs.weather_surface_effect, 0.0f, 1.0f, "%.2f",
                        "Upward-facing ground snow cover or wet glossy rain surfaces")) {
      changed = true;
   }

   const auto *counters = menu.frame_stats.counters;
   const bool rt_active = counters != nullptr && counters->raytracing_active != 0u;
   const char *rt_sub = rt_active
      ? "Active — DXR & SSR reflections are synced to your custom skybox"
      : "Feeds your custom skybox & wet/snow surfaces directly into SSR & DXR";
   if (shell_toggle_row("##weather_rt_sync", "Sync with Ray Tracing & SSR", rt_sub, &prefs.weather_use_raytracing)) {
      changed = true;
   }

   ImGui::EndDisabled();
   shell_card_end();

   if (changed && persist_prefs(menu)) {
      menu.written_prefs = menu.prefs;
   }
}

void draw_performance()
{
   MenuState &menu = state();
   const FrameStats &stats = menu.frame_stats;
   bool over_game = menu.keybinds.game_window != nullptr && stats.counters != nullptr;
   std::uint32_t game_process = over_game ? stats.counters->target_process : 0;

   request_system_stats(game_process);

   {
      const SystemSnapshot &system = system_stats();
      if (!system.gpu_name.empty()) {
         draw_page_description(system.gpu_name.c_str());
      }
   }

   frame_rate_card();
   frame_gen_card();
   ray_tracing_card();
   effects_card();
   overlay_limit_card();
   system_card(system_stats(), over_game);
   advanced_debug_card();
   ImGui::Dummy(ImVec2(0.0f, 14.0f * (ImGui::GetFontSize() / 16.0f)));
}

// The average frame rates in a corner of the game, while the readout is on.
void draw_fps_badge()
{
   MenuState &menu = state();
   const FrameStats &stats = menu.frame_stats;
   ImVec2 display = ImGui::GetIO().DisplaySize;
   ImVec2 size = shell_fps_badge_size();
   float font = ImGui::GetFontSize();
   bool over_game = menu.keybinds.game_window != nullptr;
   float left_inset = menu.simple_open ? menu.window_width : 0.0f;
   float top_inset = over_game ? font * kGameTopBarFonts : 0.0f;
   float x = 0.0f;
   float y = 0.0f;

   corner_origin(menu.prefs.fps_corner, display.x, display.y, size.x, size.y, font * kBadgeMarginFonts, top_inset, left_inset, x, y);

   std::string game = over_game ? whole_number(stats.game.rate()) : std::string("--");
   double overlay_rate = stats.shown.rate() > 1.0 ? stats.shown.rate() : stats.overlay.rate();
   shell_fps_badge(ImGui::GetForegroundDrawList(nullptr), ImVec2(x, y), game, whole_number(overlay_rate));
}

// A small dark obsidian pill at the top of the game while the background compiler
// works, matching the floating FPS readout.
void draw_compiling_pill(MSEffectRuntime *engine)
{
   if (engine == nullptr || !engine->compiling()) {
      return;
   }

   char text[64] = {};
   std::snprintf(text, sizeof(text), "Compiling  %u", engine->compile_remaining());

   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const ImVec2 display = ImGui::GetIO().DisplaySize;
   const ImVec2 text_size = ImGui::CalcTextSize(text);
   const float height = font * 1.80f;
   const float padding = font * 0.85f;
   const float dot_space = font * 0.75f;
   const float width = text_size.x + padding * 2.0f + dot_space;
   const ImVec2 origin((display.x - width) * 0.5f, font * 1.0f);
   const ImVec2 end(origin.x + width, origin.y + height);
   const ShellSurface surface = shell_current_surface();
   const float rounding = std::clamp(height * 0.5f * surface.rounding, 0.0f, height * 0.5f);
   ImDrawList *draw = ImGui::GetForegroundDrawList(nullptr);

   draw->AddRectFilled(ImVec2(origin.x + 1.0f, origin.y + 3.0f), ImVec2(end.x + 1.0f, end.y + 4.0f),
                       ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, surface.dark ? 0.34f : 0.14f)), rounding);
   const ImVec4 card = surface.dark ? ImVec4(0.055f, 0.067f, 0.098f, 0.88f) : ImVec4(0.96f, 0.97f, 0.99f, 0.92f);
   const ImVec4 border = surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.12f) : with_alpha(surface.outline, 0.30f);
   const ImVec4 on_card = surface.dark ? ImVec4(0.95f, 0.96f, 0.99f, 0.98f) : surface.text;

   draw->AddRectFilled(origin, end, ImGui::GetColorU32(card), rounding);
   draw->AddRect(origin, end, ImGui::GetColorU32(border), rounding, 0, 1.0f);

   const float pulse = surface.animations_enabled
      ? 0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 4.2f) : 0.5f;
   const ImVec2 dot(origin.x + padding + 3.0f * dp, origin.y + height * 0.5f);
   draw->AddCircleFilled(dot, (5.5f + 1.8f * pulse) * dp, ImGui::GetColorU32(with_alpha(surface.accent, 0.22f)));
   draw->AddCircleFilled(dot, 2.8f * dp, ImGui::GetColorU32(surface.accent));

   draw->AddText(ImVec2(origin.x + padding + dot_space, origin.y + (height - text_size.y) * 0.5f),
                 ImGui::GetColorU32(on_card), text);
}

void draw_about()
{
   MenuState &menu = state();
   float font = ImGui::GetFontSize();

   shell_card_begin("##about_hero");
   {
      ShellSurface surface = shell_current_surface();
      float width = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
      float mark = font * 2.8f;
      ImVec2 origin = ImGui::GetCursorScreenPos();
      ImDrawList *draw = ImGui::GetWindowDrawList();

      const float title_size = font * 1.6f;
      const float caption = font * 0.85f;
      const float title_w = shell_bold_font()->CalcTextSizeA(title_size, FLT_MAX, 0.0f, "PrismShade").x;
      const float cap_w = ImGui::GetFont()->CalcTextSizeA(caption, FLT_MAX, 0.0f, "In-game overlay").x;
      const float block_w = mark + font * 0.8f + std::max(title_w, cap_w);
      const float start_x = origin.x + std::max(0.0f, (width - block_w) * 0.5f);

      shell_logo_mark(draw, ImVec2(start_x + mark * 0.5f, origin.y + mark * 0.5f), mark * 0.5f, surface.accent_fill, surface.on_accent_fill);

      const float text_x = start_x + mark + font * 0.8f;
      const float total = title_size + font * 0.12f + caption;
      const float top = origin.y + (mark - total) * 0.5f;
      draw->PushClipRect(ImVec2(text_x, origin.y), ImVec2(origin.x + width, origin.y + mark), true);
      draw->AddText(shell_bold_font(), title_size, ImVec2(text_x, top), ImGui::GetColorU32(surface.text), "PrismShade");
      draw->AddText(ImGui::GetFont(), caption, ImVec2(text_x, top + title_size + font * 0.12f),
                    ImGui::GetColorU32(surface.text_secondary), "In-game overlay");
      draw->PopClipRect();
      ImGui::Dummy(ImVec2(width, mark + font * 0.45f));

      char build_line[128]{};
      std::snprintf(build_line, sizeof(build_line), "Build %s. PrismShade engine, API %u.", kBuild,
                    static_cast<unsigned>(PRISM_HOST_API_VERSION));
      draw_page_description(build_line);
   }
   shell_card_end();

   shell_card_begin("##about_body");
   ImGui::PushTextWrapPos();
   ImGui::TextUnformatted("Manage your shader chain, tweak effect parameters in real time, and switch presets "
                          "directly inside the PrismShade engine.");
   ImGui::Spacing();
   ImGui::TextUnformatted("Built on the PrismShade D3D11 engine, Dear ImGui by Omar Cornut (MIT) and MinHook "
                          "by Tsuda Kageyu (BSD-2-Clause). Their licenses are beside the kit.");
   ImGui::PopTextWrapPos();
   shell_card_end();

   shell_card_begin("##about_credits");
   {
      const char *gh_label = MS_ICON_FOLDER " Windows-prism-shade on GitHub";
      const float avail_w = ImGui::GetContentRegionAvail().x;
      const float btn_w = ImGui::CalcTextSize(gh_label).x + ImGui::GetStyle().FramePadding.x * 2.0f + 16.0f * (font / 16.0f);
      if (avail_w > btn_w) {
         ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail_w - btn_w) * 0.5f);
      }
      if (material_button(gh_label)) {
         open_url(kWebsite);
      }
   }
   shell_card_end();

   shell_card_begin("##about_storage");
   ImGui::PushTextWrapPos();
   ImGui::TextDisabled("Window settings: %s", menu.prefs_file.u8string().c_str());
   ImGui::PopTextWrapPos();
   shell_card_end();
   ImGui::Dummy(ImVec2(0.0f, 14.0f * (font / 16.0f)));
}

// Native D3D12 Neural Rendering page: built-in AAA PrismNeural PBR (all GPUs,
// zero external DLLs, ~0.8 ms at 1080p) plus Turbo Native DLSS 5 (NGX Feature 18)
// when an official NVIDIA-signed nvngx_dlssnr.dll is installed.
void draw_dlss5()
{
   MenuState &menu = state();
   Prefs &prefs = menu.prefs;
   const SystemSnapshot &system = system_stats();
   const auto *counters = menu.frame_stats.counters;
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   bool changed = false;

   const bool has_counters = counters != nullptr && counters->size >= sizeof(prismshade::windows::OverlayFrameCounters);
   const bool available = has_counters && counters->neural_available != 0u;
   const bool active = has_counters && counters->neural_active != 0u;
   const bool dlss5_avail = has_counters && counters->neural_dlss5_available != 0u;
   const bool dlss5_active = has_counters && counters->neural_dlss5_active != 0u;
   const std::uint32_t work_w = has_counters ? counters->neural_work_width : 0u;
   const std::uint32_t work_h = has_counters ? counters->neural_work_height : 0u;
   const char *live_note = (has_counters && counters->neural_status[0] != '\0') ? counters->neural_status : nullptr;

   // --- Card 1: Engine Control, Backend, Speed Profile & Style ---
   shell_card_begin("##neural_engine_card");
   shell_section("Neural Rendering");

   char status_line[192]{};
   if (active) {
      const char *engine_name = dlss5_active ? "Native DLSS 5 (NGX)" : "PrismNeural PBR";
      if (work_w > 0u && work_h > 0u) {
         _snprintf_s(status_line, sizeof(status_line), _TRUNCATE,
            "Active · %s · %ux%u working buffer", engine_name, work_w, work_h);
      } else {
         _snprintf_s(status_line, sizeof(status_line), _TRUNCATE, "Active · %s", engine_name);
      }
   } else if (menu.performance_mode_active) {
      _snprintf_s(status_line, sizeof(status_line), _TRUNCATE,
         "Paused while Performance mode is active");
   } else if (available) {
      if (dlss5_avail) {
         _snprintf_s(status_line, sizeof(status_line), _TRUNCATE,
            "Ready · Native DLSS 5 (NGX) + PrismNeural PBR available");
      } else {
         _snprintf_s(status_line, sizeof(status_line), _TRUNCATE,
            "Ready · Built-in PrismNeural PBR (all GPUs, ~0.8 ms at 1080p)");
      }
   } else if (live_note != nullptr) {
      _snprintf_s(status_line, sizeof(status_line), _TRUNCATE, "%s", live_note);
   } else {
      _snprintf_s(status_line, sizeof(status_line), _TRUNCATE,
         "Waiting for the D3D12 overlay bridge");
   }
   draw_notice_text(status_line, !available && has_counters && !menu.performance_mode_active);

   if (live_note != nullptr && active) {
      draw_notice_text(live_note, false);
   }

   if (shell_toggle_row("##neural_enabled", "Enable Neural Rendering",
                        "Real-time PBR relighting, soft cast shadows, SSGI, glossy reflections & volumetric bloom",
                        &prefs.neural_enabled)) {
      if (prefs.neural_enabled && menu.performance_mode_active) {
         prefs.neural_enabled = false;
      } else {
         changed = true;
      }
   }

   ImGui::BeginDisabled(!prefs.neural_enabled || menu.performance_mode_active);

   // Engine backend pills.
   ImGui::Dummy(ImVec2(0.0f, 4.0f * dp));
   shell_section("Engine");
   {
      static const char *const kBackends[3] = {"Auto", "DLSS 5 NGX", "PrismNeural"};
      const float avail_w = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
      const float gap = 8.0f * dp;
      const float pill_w = std::max(44.0f * dp, (avail_w - gap * 2.0f) / 3.0f);
      for (int i = 0; i < 3; ++i) {
         if (i > 0) ImGui::SameLine(0.0f, gap);
         char id[32]{};
         _snprintf_s(id, sizeof(id), _TRUNCATE, "##neural_backend_%d", i);
         if (shell_tonal_pill_button(id, kBackends[i], prefs.neural_backend == i, pill_w)) {
            prefs.neural_backend = i;
            changed = true;
         }
      }
   }

   // Speed profile pills (3x2 grid: Turbo, Balanced, Quality / Ultra, Extreme, Custom).
   ImGui::Dummy(ImVec2(0.0f, 6.0f * dp));
   shell_section("Speed profile");
   {
      static const char *const kProfiles[6] = {"Turbo", "Balanced", "Quality", "Ultra", "Extreme", "Custom"};
      static const int kProfileIds[6] = {0, 1, 2, 3, 5, 4};
      const float avail_w = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
      const float gap = 6.0f * dp;
      const int cols = 3;
      const float pill_w = std::max(44.0f * dp, (avail_w - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols));
      for (int i = 0; i < 6; ++i) {
         if (i % cols != 0) ImGui::SameLine(0.0f, gap);
         const int pid = kProfileIds[i];
         char id[32]{};
         _snprintf_s(id, sizeof(id), _TRUNCATE, "##neural_prof_%d", pid);
         if (shell_tonal_pill_button(id, kProfiles[i], prefs.neural_quality == pid, pill_w)) {
            prefs.neural_quality = pid;
            if (pid == 0) { prefs.neural_working_scale = 0.50f; prefs.neural_foveated = true; }
            else if (pid == 1) { prefs.neural_working_scale = 0.65f; prefs.neural_foveated = false; }
            else if (pid == 2) { prefs.neural_working_scale = 0.80f; prefs.neural_foveated = false; }
            else if (pid == 3) { prefs.neural_working_scale = 1.00f; prefs.neural_foveated = false; }
            else if (pid == 5) { prefs.neural_working_scale = 1.00f; prefs.neural_foveated = false; }
            changed = true;
         }
      }
      if (prefs.neural_quality == 5) {
         draw_notice_text("Extreme: near-native lightfield, 32-step PCSS shadows, 40-tap GI/AO, 16-step volumetric shafts & 1080p diffusion SSS.", false);
      }
   }

   // Visual style pills + Kai's Recommendation preset.
   ImGui::Dummy(ImVec2(0.0f, 6.0f * dp));
   shell_section("Visual style");
   {
      static const char *const kRow1[3] = {"Standard", "Natural", "Cinematic"};
      const float avail_w = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
      const float gap = 8.0f * dp;
      const float pill_w3 = std::max(44.0f * dp, (avail_w - gap * 2.0f) / 3.0f);
      for (int i = 0; i < 3; ++i) {
         if (i > 0) ImGui::SameLine(0.0f, gap);
         char id[32]{};
         _snprintf_s(id, sizeof(id), _TRUNCATE, "##neural_style_%d", i);
         if (shell_tonal_pill_button(id, kRow1[i], prefs.neural_style == i, pill_w3)) {
            prefs.neural_style = i;
            changed = true;
         }
      }
      ImGui::Dummy(ImVec2(0.0f, 4.0f * dp));
      if (shell_tonal_pill_button("##neural_style_3", "Kai's Recommendation", prefs.neural_style == 3, avail_w)) {
         prefs.neural_style = 3;
         prefs.neural_quality = 4;
         prefs.neural_working_scale = 1.00f;
         prefs.neural_foveated = true;
         prefs.neural_transfer_mode = 0;
         prefs.neural_model_preset = 0;
         prefs.neural_intensity = 2.00f;
         prefs.neural_local_structure = 2.50f;
         prefs.neural_local_tone = 2.50f;
         prefs.neural_hdr_expansion = 2.50f;
         prefs.neural_colour_strength = 1.50f;
         prefs.neural_transfer_strength = 1.50f;
         prefs.neural_sharpness = 1.00f;
         prefs.neural_max_ratio = 2.50f;
         prefs.neural_skin_structure = -1.00f;
         changed = true;
      }
      if (prefs.neural_style == 3) {
         draw_notice_text("Kai's Recommendation: Natural lighting curve with maxed material detail, shadows, HDR bloom, and 1.00x scale.", false);
      }
   }

   // Pipeline stage pills (Before FX is recommended and default).
   ImGui::Dummy(ImVec2(0.0f, 6.0f * dp));
   shell_section("Pipeline stage");
   {
      static const char *const kStages[2] = {"Before FX (Recommended)", "After FX"};
      static const int kStageValues[2] = {1, 0};
      const float avail_w = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
      const float gap = 8.0f * dp;
      const float pill_w = std::max(60.0f * dp, (avail_w - gap) * 0.5f);
      for (int i = 0; i < 2; ++i) {
         if (i > 0) ImGui::SameLine(0.0f, gap);
         char id[32]{};
         _snprintf_s(id, sizeof(id), _TRUNCATE, "##neural_stage_%d", i);
         if (shell_tonal_pill_button(id, kStages[i], prefs.neural_stage == kStageValues[i], pill_w)) {
            prefs.neural_stage = kStageValues[i];
            changed = true;
         }
      }
      draw_notice_text("Before FX relights the raw 3D world so SSR & shaders reflect the overhauled lighting cleanly under Roblox UI.", false);
   }

   ImGui::EndDisabled();
   shell_card_end();

   // --- Card 2: Relighting & Material Sliders ---
   shell_card_begin("##neural_tuning_card");
   shell_section("Relighting & materials");
   ImGui::BeginDisabled(!prefs.neural_enabled || menu.performance_mode_active);

   if (shell_slider_row("##neural_intensity", "Intensity", &prefs.neural_intensity, 0.0f, 2.0f, "%.2f",
                        "Overall PBR relighting, soft shadow depth, and neural enhancement strength")) {
      changed = true;
   }
   if (shell_slider_row("##neural_structure", "Material detail", &prefs.neural_local_structure, 0.0f, 2.5f, "%.2f",
                        "Micro-surface texture relief, metallic sheen, and cloth grain")) {
      changed = true;
   }
   if (shell_slider_row("##neural_tone", "Shadows & contrast", &prefs.neural_local_tone, 0.0f, 2.5f, "%.2f",
                        "Soft directional cast shadows, multi-scale ambient occlusion, and local tone")) {
      changed = true;
   }
   if (shell_slider_row("##neural_hdr", "HDR bloom & gloss", &prefs.neural_hdr_expansion, 0.5f, 2.5f, "%.2f",
                        "Glossy clearcoat reflections, silhouette light-wrap, and volumetric Mie bloom")) {
      changed = true;
   }
   if (shell_slider_row("##neural_colour", "Colour richness", &prefs.neural_colour_strength, 0.0f, 1.5f, "%.2f",
                        "Indirect SSGI colour bounce, warm subsurface wrap, and vibrant highlights")) {
      changed = true;
   }
   if (shell_slider_row("##neural_transfer", "Blend strength", &prefs.neural_transfer_strength, 0.0f, 1.5f, "%.2f",
                        "How strongly the neural lighting pass blends onto the scene")) {
      changed = true;
   }
   if (shell_slider_row("##neural_sharpness", "Edge crispness", &prefs.neural_sharpness, 0.0f, 1.0f, "%.2f",
                        "Contrast-adaptive sharpening pass after depth-guided bilateral upsampling")) {
      changed = true;
   }

   ImGui::Dummy(ImVec2(0.0f, 4.0f * dp));
   if (shell_tonal_pill_button("##neural_reset_defaults", "Reset to Cinematic defaults", false,
                               std::max(120.0f * dp, ImGui::GetContentRegionAvail().x))) {
      prefs.neural_style = 2;
      prefs.neural_stage = 1;
      prefs.neural_intensity = 1.05f;
      prefs.neural_local_structure = 0.85f;
      prefs.neural_local_tone = 1.00f;
      prefs.neural_skin_structure = -1.0f;
      prefs.neural_transfer_strength = 1.00f;
      prefs.neural_colour_strength = 1.00f;
      prefs.neural_hdr_expansion = 1.28f;
      prefs.neural_max_ratio = 2.50f;
      prefs.neural_sharpness = 0.08f;
      changed = true;
   }

   ImGui::EndDisabled();
   shell_card_end();

   // --- Card 3: Collapsible Advanced & DLSS 5 NGX Controls ---
   shell_card_begin("##neural_adv_card");
   if (category_header("Advanced & DLSS 5 NGX", "##neural_adv_header", false)) {
      ImGui::BeginDisabled(!prefs.neural_enabled || menu.performance_mode_active);

      if (shell_slider_row("##neural_work_scale", "Working scale", &prefs.neural_working_scale, 0.35f, 1.00f, "%.2fx",
                           "Internal processing scale (lower = quadratically faster; upsampled with depth-guided bilateral)")) {
         prefs.neural_quality = 4; // Custom
         changed = true;
      }
      if (shell_toggle_row("##neural_foveated", "Foveated compression",
                           "Packs higher detail near screen centre to save GPU time on wide viewports",
                           &prefs.neural_foveated)) {
         prefs.neural_quality = 4; // Custom
         changed = true;
      }

      static const char *const kTransferModes[3] = {"Lighting + Colour", "Matched Residual", "Direct Bilateral"};
      if (shell_combo_row("##neural_transfer_mode", "Upsample transfer", kTransferModes, 3, &prefs.neural_transfer_mode)) {
         changed = true;
      }

      static const char *const kModelPresets[4] = {"Preset A (Default)", "Preset B", "Preset C", "Preset D"};
      if (shell_combo_row("##neural_model_preset", "DLSS 5 model preset", kModelPresets, 4, &prefs.neural_model_preset)) {
         changed = true;
      }

      float passes_f = static_cast<float>(std::clamp(prefs.neural_passes, 1, 10));
      if (shell_slider_row("##neural_passes", "DLSS 5 passes", &passes_f, 1.0f, 10.0f, "%.0f",
                           "1 = normal gameplay; 2-10 = stacked multi-pass experimentation (heavy GPU cost)")) {
         prefs.neural_passes = std::clamp(static_cast<int>(std::lround(passes_f)), 1, 10);
         changed = true;
      }

      if (shell_slider_row("##neural_max_ratio", "Highlight guard", &prefs.neural_max_ratio, 1.2f, 6.0f, "%.2fx",
                           "Maximum luminance boost ratio before soft rolloff prevents clipping")) {
         changed = true;
      }
      if (shell_slider_row("##neural_skin", "Smooth surface detail", &prefs.neural_skin_structure, -1.0f, 1.5f, "%.2f",
                           "Negative keeps smooth gradients clean; positive enhances micro-texture")) {
         changed = true;
      }
      if (shell_toggle_row("##neural_pre_enh", "Pre-NR depth conditioning",
                           "Adds soft occlusion and surface cues before DLSS 5 neural inference",
                           &prefs.neural_pre_enhance)) {
         changed = true;
      }
      if (shell_toggle_row("##neural_auto_mask", "Auto sky & depth mask",
                           "Protects skyboxes and distant fog from over-sharpening",
                           &prefs.neural_auto_mask)) {
         changed = true;
      }

      ImGui::EndDisabled();

      ImGui::Dummy(ImVec2(0.0f, 4.0f * dp));
      char hw_note[192]{};
      _snprintf_s(hw_note, sizeof(hw_note), _TRUNCATE, "GPU: %s · Native DLSS 5 NGX: %s",
                  system.gpu_name.empty() ? "Unknown" : system.gpu_name.c_str(),
                  dlss5_avail ? "Signed runtime active" : "Using built-in PrismNeural PBR");
      draw_notice_text(hw_note, false);
   }
   shell_card_end();

   if (changed && persist_prefs(menu)) {
      menu.written_prefs = menu.prefs;
   }
   ImGui::Dummy(ImVec2(0.0f, 14.0f * dp));
}

EngineStatus frame_status(effect_runtime *runtime, const FrameData &frame)
{
   EngineSummary summary;
   summary.technique_count = frame.techniques.size();
   summary.effects_enabled = runtime->get_effects_state();

   // Only what the list shows: hidden helper techniques are loaded but never
   // listed, so counting them made the chip disagree with the rows.
   for (const TechniqueView &technique : frame.techniques) {
      summary.enabled_count += technique.enabled && technique.listable ? 1 : 0;
   }

   return engine_status(summary);
}

void show_advanced_view(effect_runtime *runtime)
{
   MenuState &menu = state();
   bool opened = runtime->open_overlay(true, input_source::keyboard);

   if (!opened) {
      // The advanced window lives in PrismShade. Without it the simple view
      // stays open, so the overlay never takes input with nothing drawn.
      menu.prefs.simple_view = true;
      menu.simple_open = true;
      menu.advanced_open = false;

      return;
   }

   menu.prefs.simple_view = false;
   menu.simple_open = false;
   menu.advanced_open = true;
}

void show_simple_view(effect_runtime *runtime)
{
   MenuState &menu = state();
   menu.prefs.simple_view = true;
   menu.simple_open = true;

   if (menu.advanced_open) {
      runtime->open_overlay(false, input_source::keyboard);
      menu.advanced_open = false;
   }
}

// One page as the rail and the pivot draw it. The description is the line under
// the title, the way the macOS overlay introduces a page.
struct PageEntry {
   Page page;
   const char *label;
   const char *title;
   const char *description;
};

constexpr PageEntry kBasePages[] = {
   {Page::home, "Effects", "Effects",
    "Flip a switch to turn an effect on, or click its name to adjust sliders."},
   {Page::weather, "Weather", "Weather",
    "Custom skyboxes, volumetric sun bloom, snow, rain, and atmospheric fog."},
   {Page::dlss5, "DLSS 5", "Neural / DLSS 5",
    "Built-in PrismNeural PBR relighting and native DLSS 5 acceleration."},
   {Page::performance, "Performance", "Performance",
    "Live frame rates, frame generation, ray tracing, and system load."},
   {Page::settings, "Settings", "Settings",
    "Choose your theme, accent color, shortcuts, and folder locations."},
   {Page::about, "About", "About", "Version, credits, and the folders PrismShade uses."},
};

std::vector<PageEntry> page_entries()
{
   return std::vector<PageEntry>(kBasePages, kBasePages + IM_ARRAYSIZE(kBasePages));
}

int page_index(Page page)
{
   const std::vector<PageEntry> pages = page_entries();

   for (int index = 0; index < static_cast<int>(pages.size()); index++) {
      if (pages[index].page == page) {
         return index;
      }
   }

   return 0;
}

// What the host reports about depth, in a few words; the full notice is the
// status tooltip.
std::string depth_caption()
{
   DepthSource depth = state().depth;

   if (depth == DepthSource::validated) {
      return "Scene depth available";
   }

   if (depth == DepthSource::preview) {
      return "Test-pattern depth";
   }

   if (depth == DepthSource::candidate) {
      return "External depth";
   }

   switch (depth) {
      case DepthSource::waiting_scene: return "Waiting for scene depth";
      case DepthSource::host_unavailable: return "No depth host";
      case DepthSource::shared_rejected: return "Depth surface rejected";
      case DepthSource::unsupported_format: return "Unsupported depth format";
      case DepthSource::stale: return "Depth stale";
      case DepthSource::target_missing: return "Waiting for Roblox window";
      default: break;
   }

   return "No scene depth";
}

// The status and the way to PrismShade's own window, at the foot of the pane or
// under the content in a narrow window.
void draw_status_foot(effect_runtime *runtime, const FrameData &frame)
{
   EngineStatus status = frame_status(runtime, frame);
   std::string notice = depth_notice(state().depth);

   status.tooltip = status.tooltip.empty() ? notice : status.tooltip + "\n" + notice;
   const bool rail = ImGui::GetContentRegionAvail().x < ImGui::GetFontSize() * 8.0f;
   if (rail) {
      ImGui::TextColored(palette().accent, "%s", status.light == EngineLight::on ? "Live" : "Idle");
      ImGui::SetItemTooltip("%s\n%s", status.label.c_str(), status.tooltip.c_str());
   } else {
      shell_status(status, depth_caption());
   }
}

// Clean left-aligned subtitle line under a page title (matching BLOWOUT & Cognify).
void draw_page_description(const char *text)
{
   if (text == nullptr || text[0] == '\0') {
      return;
   }
   ImGui::PushStyleColor(ImGuiCol_Text, palette().text_disabled);
   ImGui::PushTextWrapPos();
   ImGui::TextUnformatted(text);
   ImGui::PopTextWrapPos();
   ImGui::PopStyleColor();
   ImGui::Spacing();
}

// Whether the effects have scene depth to read, in one small pill beside the page
// title. It was a line of text at the foot of the pane, and the foot went away with
// the rest of the old chrome; depth is the one status worth keeping in sight.
void draw_depth_pill(ImVec2 row_origin, float row_right)
{
   const DepthSource depth = state().depth;
   const bool ready = depth == DepthSource::validated || depth == DepthSource::candidate;
   const char *text = ready ? "Scene depth" : "No scene depth";

   const float font = ImGui::GetFontSize();
   const ImVec2 size = ImGui::CalcTextSize(text);
   const ImVec2 after = ImGui::GetCursorScreenPos();
   const float height = font * 1.75f;
   const float width = size.x + font * 2.35f;
   const ImVec2 origin(row_right - width, row_origin.y + font * 0.18f);
   ShellSurface surface = shell_current_surface();

   ImGui::SetCursorScreenPos(origin);
   ImGui::InvisibleButton("##depth-pill", ImVec2(width, height));
   if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("%s", depth_notice(depth).c_str());
   }

   ImDrawList *draw = ImGui::GetWindowDrawList();
   const ImVec2 end(origin.x + width, origin.y + height);
   const float rounding = std::min(height * 0.5f * std::max(0.0f, std::min(surface.rounding, 1.0f)), height * 0.5f);
   draw->AddRectFilled(origin, end, ImGui::GetColorU32(surface.card), rounding);
   draw->AddRect(origin, end, ImGui::GetColorU32(with_alpha(surface.outline, 0.4f)), rounding, 0, 1.0f);

   const ImVec4 dot_colour = ready ? palette().accent : palette().text_disabled;
   const ImVec2 dot(origin.x + font * 0.95f, origin.y + height * 0.5f);
   draw->AddCircleFilled(dot, font * 0.34f, ImGui::GetColorU32(with_alpha(dot_colour, 0.18f)));
   draw->AddCircleFilled(dot, font * 0.2f, ImGui::GetColorU32(dot_colour));
   draw->AddText(ImVec2(origin.x + font * 1.55f, origin.y + (height - size.y) * 0.5f),
      ImGui::GetColorU32(surface.text), text);

   ImGui::SetCursorScreenPos(after);
}

// The menu is on screen, so the overlay should be taking clicks. Posted every frame
// it draws: the overlay treats silence as "menu closed" and goes back to
// click-through on its own.
void tell_host_menu_is_open()
{
   Keybinds &keys = state().keybinds;
   if (keys.input_message == 0 || keys.game_window == nullptr) return;

   // Every post wakes the overlay's message wait for an extra pass; one post
   // per drawn frame spun its loop at two to three times the client's rate.
   // Its menu timeout is 1.5 s, so a quarter-second heartbeat holds it open.
   static ULONGLONG postedAt = 0;
   const ULONGLONG now = GetTickCount64();
   if (postedAt != 0 && now - postedAt < 250) return;
   postedAt = now;

   PostMessageW(keys.game_window, keys.input_message, prismshade::windows::OverlayMenu, 0);
}

void draw_page(effect_runtime *runtime, const FrameData &frame){
   tell_host_menu_is_open();
   MenuState &menu = state();

   const std::vector<PageEntry> pages = page_entries();
   const PageEntry &entry = pages[page_index(menu.page)];

   // Every page leads cleanly with its crisp title; keep Home compact so the
   // 2-column workspace gets maximum vertical room.
   const char *heading = menu.page == Page::home ? "Effects" : entry.title;
   shell_page_title(heading);
   if (menu.page != Page::home) {
      draw_page_description(entry.description);
   }

   if (menu.page == Page::home) {
      draw_home(runtime, frame);
   } else if (menu.page == Page::weather) {
      draw_weather();
   } else if (menu.page == Page::performance) {
      draw_performance();
   } else if (menu.page == Page::dlss5) {
      draw_dlss5();
   } else if (menu.page == Page::settings) {
      draw_settings(runtime);
   } else {
      draw_about();
   }
}

// Two-pane Material 3 Expressive layout matching the reference:
// Left warm tonal navigation rail (brand, Home/Performance/Settings, bottom About + Status card)
// and right workspace pane.
void draw_two_pane(effect_runtime *runtime, const FrameData &frame, bool *request_close, bool *request_drag)
{
   MenuState &menu = state();
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const std::vector<PageEntry> pages = page_entries();
   const EngineStatus status = frame_status(runtime, frame);
   const DepthSource depth = state().depth;
   const bool depth_ready = depth == DepthSource::validated || depth == DepthSource::candidate;
   const char *depth_label = depth_ready ? "Scene depth" : "No scene depth";
   std::string depth_tip = depth_notice(depth);
   if (!status.tooltip.empty()) depth_tip = status.tooltip + "\n" + depth_tip;

   // 1. Left warm tonal navigation rail (ZERO Built-in effects section!).
   shell_pane_begin();
   {
      const ImVec2 brand_pos = ImGui::GetCursorScreenPos();
      shell_brand_clean();
      // Drag the brand header to move the floating overlay.
      const ImVec2 after_brand = ImGui::GetCursorScreenPos();
      ImGui::SetCursorScreenPos(brand_pos);
      ImGui::InvisibleButton("##drag_brand", ImVec2(ImGui::GetContentRegionAvail().x, after_brand.y - brand_pos.y));
      if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f)) {
         *request_drag = true;
      }
      ImGui::SetCursorScreenPos(after_brand);
      ImGui::Dummy(ImVec2(0.0f, 8.0f * dp));

      // Top nav group: Home, Performance, (DLSS 5 if installed), Settings.
      for (const PageEntry &entry : pages) {
         if (entry.page == Page::about) continue;
         const char *rail_label = entry.page == Page::home ? "Home" : entry.label;
         if (shell_nav_item(rail_label, menu.page == entry.page)) {
            menu.page = entry.page;
         }
      }

      // Pin About and compact glowing status orb cleanly at the bottom of the slim icon rail.
      const float sp = ImGui::GetStyle().ItemSpacing.y;
      const float nav_h = font * 2.65f;
      const float foot_block_h = nav_h + 36.0f * dp + sp * 2.0f + 4.0f * dp;
      const float avail_y = ImGui::GetContentRegionAvail().y;
      if (avail_y > foot_block_h + sp) {
         ImGui::Dummy(ImVec2(0.0f, avail_y - foot_block_h - sp));
      }

      if (shell_nav_item("About", menu.page == Page::about)) {
         menu.page = Page::about;
      }

      bool clicked_depth = false;
      shell_status_card(status, depth_label, depth_ready, depth_tip.c_str(), &clicked_depth);
      if (clicked_depth) {
         menu.page = Page::performance;
      }
   }
   shell_pane_end();

   ImGui::SameLine(0.0f, 0.0f);

   // 2. Floating BLOWOUT 22px rounded main stage (`surface.pane` + clean 1px border).
   const ShellSurface surface = shell_current_surface();
   const float margin = 10.0f * dp;
   const ImVec2 stage_pos(ImGui::GetCursorScreenPos().x, ImGui::GetWindowPos().y + margin);
   const float stage_w = std::max(120.0f * dp, ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - margin - stage_pos.x);
   const float stage_h = std::max(120.0f * dp, ImGui::GetWindowHeight() - margin * 2.0f);
   const float stage_r = std::clamp(22.0f * dp * surface.rounding, 0.0f, 24.0f * dp);
   ImDrawList *wdraw = ImGui::GetWindowDrawList();
   wdraw->AddRectFilled(stage_pos, ImVec2(stage_pos.x + stage_w, stage_pos.y + stage_h),
                        ImGui::GetColorU32(surface.pane), stage_r);
   wdraw->AddRect(stage_pos, ImVec2(stage_pos.x + stage_w, stage_pos.y + stage_h),
                  ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.075f) : with_alpha(surface.outline, 0.24f)),
                  stage_r, 0, 1.0f);

   ImGui::SetCursorScreenPos(stage_pos);
   bool page_scrolls_itself = menu.page == Page::home;
   ImGuiWindowFlags page_flags = page_scrolls_itself ? ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                                                     : ImGuiWindowFlags_None;

   ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f * dp, 16.0f * dp));
   bool open = ImGui::BeginChild("##content", ImVec2(stage_w, stage_h), ImGuiChildFlags_AlwaysUseWindowPadding, page_flags);
   ImGui::PopStyleVar();

   if (open) {
      // Invisible top drag bar across the top margin of the workspace.
      const ImVec2 win_pos = ImGui::GetWindowPos();
      const float win_w = ImGui::GetWindowWidth();
      const ImVec2 saved = ImGui::GetCursorScreenPos();
      ImGui::SetCursorScreenPos(ImVec2(win_pos.x, win_pos.y));
      ImGui::SetNextItemAllowOverlap();
      ImGui::InvisibleButton("##drag_right_top", ImVec2(std::max(1.0f, win_w - 50.0f * dp), 46.0f * dp));
      if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f)) {
         *request_drag = true;
      }
      ImGui::SetCursorScreenPos(saved);

      if (shell_close_button_overlay(ImVec2(win_pos.x + win_w - 16.0f * dp, win_pos.y + 16.0f * dp))) {
         *request_close = true;
      }

      draw_page(runtime, frame);
   }

   ImGui::EndChild();
}

// Compact single-column fallback for very narrow windows (< ~540px).
void draw_with_pane(effect_runtime *runtime, const FrameData &frame)
{
   MenuState &menu = state();
   const float dp = ImGui::GetFontSize() / 16.0f;
   const float pad_x = 16.0f * dp;
   const float pad_y = 6.0f * dp;
   const DepthSource depth = state().depth;
   const bool depth_ready = depth == DepthSource::validated || depth == DepthSource::candidate;
   const float footer_h = shell_footer_bar_height();
   const float content_h = std::max(1.0f, ImGui::GetWindowPos().y + ImGui::GetWindowHeight()
                                          - ImGui::GetCursorScreenPos().y - footer_h);

   bool page_scrolls_itself = menu.page == Page::home;
   ImGuiWindowFlags page_flags = page_scrolls_itself ? ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                                                     : ImGuiWindowFlags_None;

   ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad_x, pad_y));
   bool open = ImGui::BeginChild("##content", ImVec2(0.0f, content_h), ImGuiChildFlags_AlwaysUseWindowPadding, page_flags);
   ImGui::PopStyleVar();

   if (open) {
      draw_page(runtime, frame);
   }

   ImGui::EndChild();

   const EngineStatus status = frame_status(runtime, frame);
   const char *depth_label = depth_ready ? "Scene depth" : "No scene depth";
   std::string depth_tip = depth_notice(depth);
   if (!status.tooltip.empty()) {
      depth_tip = status.tooltip + "\n" + depth_tip;
   }
   const ShellFooterAction foot = shell_footer_bar(status, depth_label, depth_ready, depth_tip.c_str());
   if (foot.open_depth_help) {
      menu.page = Page::performance;
   }
}

FrameData read_frame(effect_runtime *runtime)
{
   MenuState &menu = state();
   FrameData frame;
   frame.techniques = read_techniques(runtime);

   std::vector<TechniqueEntry> entries;
   entries.reserve(frame.techniques.size());
   frame.index_by_handle.reserve(frame.techniques.size());
   std::unordered_map<std::string, std::size_t> copies_by_name;
   copies_by_name.reserve(frame.techniques.size());
   std::vector<std::string> keys;
   keys.reserve(frame.techniques.size());

   for (TechniqueView &technique : frame.techniques) {
      frame.index_by_handle.emplace(technique.handle.handle, entries.size());

      TechniqueEntry entry;
      entry.id = technique.handle.handle;
      entry.enabled = technique.enabled;
      entry.listable = technique.listable;
      entries.push_back(entry);

      std::string key = technique.effect_name;
      key.push_back('\x1f');
      key += technique.name;
      copies_by_name[key]++;
      keys.push_back(std::move(key));
   }

   for (std::size_t index = 0; index < frame.techniques.size(); index++) {
      frame.techniques[index].copies = copies_by_name[keys[index]];
   }

   // The frame refresh queries the path itself and refreshes the short-lived
   // cache, so per-frame drawers never call into PrismShade for it.
   const ULONGLONG now = GetTickCount64();
   std::string preset = query_current_preset_path(runtime);
   menu.cached_preset_path = preset;
   menu.cached_preset_runtime = runtime;
   menu.cached_preset_at = now;
   menu.preset_path_cached = true;

   if (preset != menu.scanned_preset) {
      menu.scanned_preset = preset;
      menu.uniform_cache.clear();
      menu.current_preset_has_settings = !preset.empty() && preset_file_has_settings(fs::u8path(preset));
   }

   frame.listed = menu.list.update(preset, entries);
   frame.listed_handles.insert(frame.listed.begin(), frame.listed.end());
   frame.all_order = all_effects_order(frame.listed, entries);

   return frame;
}

// The floating window keeps its own geometry, independent of PrismShade docking.
namespace {
// Launcher session settings (`snow=0|1` and `theme=0..3`) read once per second
// from Session.ini beside this module so live Launcher changes sync cleanly.
struct SessionSync {
   bool snow = false;
   int theme = -1;
};

SessionSync read_session_sync()
{
   static SessionSync cached{};
   static ULONGLONG read_at = 0;
   const ULONGLONG now = GetTickCount64();
   if (now - read_at < 1000) return cached;
   read_at = now;

   wchar_t path[MAX_PATH]{};
   HMODULE self = nullptr;
   if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
          | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
          reinterpret_cast<LPCWSTR>(&read_session_sync), &self) == FALSE) return cached;
   if (GetModuleFileNameW(self, path, MAX_PATH) == 0) return cached;
   if (wchar_t *slash = wcsrchr(path, L'\\')) *slash = 0;
   wcscat_s(path, _TRUNCATE, L"\\Session.ini");

   HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
   if (file == INVALID_HANDLE_VALUE) return cached;
   char text[512]{};
   DWORD got = 0;
   const BOOL read = ReadFile(file, text, sizeof(text) - 1, &got, nullptr);
   CloseHandle(file);
   if (read == FALSE) return cached;

   cached.snow = strstr(text, "snow=1") != nullptr;
   const char *tkey = strstr(text, "theme=");
   if (tkey != nullptr && tkey[6] >= '0' && tkey[6] <= '3') {
      cached.theme = tkey[6] - '0';
   }
   return cached;
}

bool session_snow()
{
   return read_session_sync().snow;
}

// Gentle atmospheric in-game snow drawn directly behind cards and controls on
// the translucent backdrop — never accumulating bright crusts over card borders
// or sitting boldly on top of dense text/sliders.
struct SnowFlake {
   float x = 0.0f;
   float y = 0.0f;
   float vx = 0.0f;
   float vy = 0.0f;
   float speed = 26.0f;
   float drift = 6.0f;
   float radius = 1.1f;
   float phase = 0.0f;
   float depth = 0.5f;
};

struct SnowState {
   bool running = false;
   float last_time = 0.0f;
   ImVec2 last_mouse{-9999.0f, -9999.0f};
   unsigned spawn_counter = 1;
   std::vector<SnowFlake> flakes;
};

SnowState &snow_state()
{
   static SnowState state;
   return state;
}

float snow_rand(unsigned seed)
{
   const float value = std::sin(static_cast<float>(seed) * 12.9898f + 4.1414f) * 43758.5453f;
   return value - std::floor(value);
}

void snow_reset()
{
   SnowState &s = snow_state();
   if (!s.running && s.flakes.empty()) {
      return;
   }
   s.running = false;
   s.last_time = 0.0f;
   s.last_mouse = ImVec2(-9999.0f, -9999.0f);
   s.flakes.clear();
}

void snow_spawn_flake(SnowState &s, SnowFlake &flake, float width, float height, bool spread)
{
   const unsigned seed = s.spawn_counter++;
   flake.depth = snow_rand(seed * 17u + 7u);
   flake.x = snow_rand(seed * 3u + 1u) * width;
   flake.y = spread ? snow_rand(seed * 3u + 2u) * height : -4.0f - snow_rand(seed * 3u + 2u) * 24.0f;
   flake.vx = 0.0f;
   flake.vy = 0.0f;
   flake.speed = 18.0f + flake.depth * 26.0f;
   flake.drift = 4.0f + snow_rand(seed * 7u + 4u) * 8.0f;
   flake.radius = 0.85f + flake.depth * 0.90f;
   flake.phase = snow_rand(seed * 13u + 6u) * 6.2831853f;
}

void snow_frame_draw(ImVec2 at, ImVec2 size, float, bool animations_enabled)
{
   SnowState &s = snow_state();
   if (!session_snow() || !animations_enabled || size.x < 40.0f || size.y < 40.0f) {
      snow_reset();
      return;
   }

   const float now = static_cast<float>(ImGui::GetTime());
   const std::size_t target_count = static_cast<std::size_t>(std::clamp(static_cast<int>(size.x * size.y / 11000.0f), 26, 48));
   if (!s.running || s.flakes.size() != target_count) {
      s.running = true;
      s.last_time = now;
      s.spawn_counter = 1;
      s.flakes.resize(target_count);
      for (std::size_t i = 0; i < s.flakes.size(); ++i) {
         snow_spawn_flake(s, s.flakes[i], size.x, size.y, true);
      }
   }
   float dt = std::clamp(now - s.last_time, 0.0f, 0.05f);
   if (dt <= 0.0f) dt = 0.0001f;
   s.last_time = now;

   // Gentle cursor air-wake parting (matching the Launcher's snow feel).
   const ImVec2 mouse = ImGui::GetIO().MousePos;
   const bool mouse_inside = mouse.x >= at.x && mouse.x <= at.x + size.x && mouse.y >= at.y && mouse.y <= at.y + size.y;
   float mouse_vx = 0.0f;
   float mouse_vy = 0.0f;
   if (mouse_inside && s.last_mouse.x > -9000.0f) {
      mouse_vx = (mouse.x - s.last_mouse.x) / dt;
      mouse_vy = (mouse.y - s.last_mouse.y) / dt;
   }
   const float mouse_speed = std::sqrt(mouse_vx * mouse_vx + mouse_vy * mouse_vy);
   s.last_mouse = mouse_inside ? mouse : ImVec2(-9999.0f, -9999.0f);

   const float decay = std::pow(0.92f, dt * 60.0f);
   for (SnowFlake &flake : s.flakes) {
      if (mouse_inside && mouse_speed > 50.0f) {
         const float dx = (at.x + flake.x) - mouse.x;
         const float dy = (at.y + flake.y) - mouse.y;
         const float dist2 = dx * dx + dy * dy;
         constexpr float kWakeRadius = 56.0f;
         if (dist2 > 1.0f && dist2 < kWakeRadius * kWakeRadius) {
            const float dist = std::sqrt(dist2);
            const float falloff = 1.0f - dist / kWakeRadius;
            const float push = falloff * falloff * std::min(140.0f, mouse_speed * 0.22f);
            flake.vx += (dx / dist) * push * dt * 10.0f;
            flake.vy += (dy / dist) * push * dt * 8.0f;
         }
      }
      flake.vx *= decay;
      flake.vy *= decay;
      flake.y += (flake.speed + flake.vy) * dt;
      flake.x += (flake.drift + std::sin(now * 0.65f + flake.phase) * 7.5f + flake.vx) * dt;
      if (flake.x < -6.0f) flake.x += size.x + 12.0f;
      else if (flake.x > size.x + 6.0f) flake.x -= size.x + 12.0f;
      if (flake.y > size.y + 6.0f) {
         snow_spawn_flake(s, flake, size.x, size.y, false);
      }
   }

   ImDrawList *draw = ImGui::GetWindowDrawList();
   draw->PushClipRect(at, ImVec2(at.x + size.x, at.y + size.y), true);
   const ImDrawListFlags saved_flags = draw->Flags;
   draw->Flags |= ImDrawListFlags_AntiAliasedFill;
   const bool dark = shell_current_surface().dark;

   for (const SnowFlake &flake : s.flakes) {
      const int alpha = dark ? (34 + static_cast<int>(flake.depth * 56.0f))
                             : (28 + static_cast<int>(flake.depth * 44.0f));
      const ImU32 col = dark ? IM_COL32(236, 242, 255, alpha) : IM_COL32(115, 134, 168, alpha);
      draw->AddCircleFilled(ImVec2(at.x + flake.x, at.y + flake.y), flake.radius, col, 10);
   }

   draw->Flags = saved_flags;
   draw->PopClipRect();
}
}

void draw_simple_window(effect_runtime *runtime)
{
   MenuState &menu = state();
   Prefs &prefs = menu.prefs;
   {
      // Live-sync theme changes initiated in Launcher Settings via Session.ini.
      static int last_launcher_theme = -1;
      const int launcher_theme = read_session_sync().theme;
      if (launcher_theme >= 0 && launcher_theme < kToneCount) {
         if (last_launcher_theme >= 0 && launcher_theme != last_launcher_theme) {
            prefs.tone = static_cast<Tone>(launcher_theme);
         }
         last_launcher_theme = launcher_theme;
      }
   }
   ImVec2 display = ImGui::GetIO().DisplaySize;
   // Escape that ends a capture this frame must not also close the window.
   bool was_capturing = menu.keybinds.capturing >= 0;
   float font = ImGui::GetFontSize();
   float default_width = std::min(font * 48.0f, std::max(display.x * kWindowShare, font * kWindowMinimumFonts));
   float width = prefs.width > 0.0f ? prefs.width : default_width;
   float height = prefs.height > 0.0f ? prefs.height : std::min(display.y * 0.72f, font * 34.0f);
   MenuBounds bounds = fit_menu_window(display.x, display.y, width, height, prefs.window_x, prefs.window_y);

   ImGui::SetNextWindowPos(ImVec2(bounds.x, bounds.y), ImGuiCond_Always);
   if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      ImGui::SetNextWindowSize(ImVec2(bounds.width, bounds.height), ImGuiCond_Always);
   } else {
      ImGui::SetNextWindowSize(ImVec2(bounds.width, bounds.height), ImGuiCond_Appearing);
   }
   ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(kWindowMinimumWidth, display.x), std::min(280.0f, display.y)),
                                      display);

   ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse
      | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings
      | ImGuiWindowFlags_NoDocking;

   ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
   bool open = ImGui::Begin("PrismShade###prismshade_simple", nullptr, window_flags);
   ImGui::PopStyleVar();

   if (open) {
      const ImVec2 window_at = ImGui::GetWindowPos();
      const ImVec2 window_size(ImGui::GetWindowWidth(), ImGui::GetWindowHeight());
      float drawn_width = window_size.x;
      // Paint backdrop first, then gentle snow BEHIND all cards and controls so
      // flakes enhance atmosphere without sitting boldly on top of dense text.
      shell_backdrop(window_at, window_size, ImGui::GetStyle().WindowRounding);
      snow_frame_draw(window_at, window_size, ImGui::GetStyle().WindowRounding, menu.prefs.animations_enabled);
      menu.window_width = drawn_width;
      prefs.width = drawn_width;
      prefs.height = ImGui::GetWindowHeight();
      prefs.window_x = bounds.x;
      prefs.window_y = bounds.y;

      shell_window_shadow(ImGui::GetWindowPos(), ImGui::GetWindowSize());

      // The list of ~1000 techniques, with their names copied and their state
      // queried, is not something to rebuild sixty times a second. It is read at
      // most every 150 ms, and at once when the menu marks it dirty after a
      // change, so a toggle shows on the next frame and a quick second click
      // sees the new state. An empty list is cached like any other.
      static FrameData cached;
      static bool cachedValid = false;
      static ULONGLONG cachedAt = 0;
      const ULONGLONG cachedNow = GetTickCount64();
      if (!cachedValid || menu.frame_dirty || cachedNow - cachedAt >= 150) {
         cached = read_frame(runtime);
         // Every row pointer in effect_rows pointed into the replaced frame's
         // techniques vector.
         menu.effect_rows.clear();
         cachedAt = cachedNow;
         cachedValid = true;
         menu.frame_dirty = false;
      }
      FrameData &frame = cached;

      const bool two_pane = shell_wide(drawn_width);
      bool request_close = false;
      bool request_drag = false;

      if (two_pane) {
         draw_two_pane(runtime, frame, &request_close, &request_drag);
      } else {
         const EngineStatus status = frame_status(runtime, frame);
         std::string tip = depth_notice(state().depth);
         if (!status.tooltip.empty()) tip = status.tooltip + "\n" + tip;

         const std::vector<PageEntry> pages = page_entries();
         std::vector<const char *> labels;
         labels.reserve(pages.size());
         for (const PageEntry &entry : pages) {
            labels.push_back(entry.page == Page::home ? "Home" : entry.label);
         }

         ShellBarAction action = shell_header_bar("PrismShade", labels.data(), static_cast<int>(labels.size()),
                                                  page_index(menu.page), status, tip, true);
         if (action.selected_tab >= 0 && action.selected_tab < static_cast<int>(pages.size())) {
            menu.page = pages[static_cast<std::size_t>(action.selected_tab)].page;
         }
         request_close = action.close;
         request_drag = action.dragging;
         draw_with_pane(runtime, frame);
      }

      if (request_close) {
         menu.simple_open = false;
      }

      if (request_drag) {
         ImVec2 delta = ImGui::GetIO().MouseDelta;
         MenuBounds moved = fit_menu_window(display.x, display.y, prefs.width, prefs.height,
                                             prefs.window_x + delta.x, prefs.window_y + delta.y);
         prefs.window_x = moved.x;
         prefs.window_y = moved.y;
      }
   }

   ImGui::End();

   bool escape = ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::IsAnyItemActive() && !was_capturing;

   if (escape) {
      menu.simple_open = false;
   }
}

void save_prefs_if_changed()
{
   MenuState &menu = state();
   bool changed = !same_prefs(menu.prefs, menu.written_prefs);
   bool editing = ImGui::IsAnyItemActive() || ImGui::IsMouseDown(ImGuiMouseButton_Left);

   if (changed && (!editing || !menu.simple_open) && persist_prefs(menu)) {
      menu.written_prefs = menu.prefs;
   }
}

}

void shell_snow_surface(ImGuiID, ImVec2, ImVec2, float)
{
   // Snow renders softly behind cards without per-card rim accumulation.
}

void initialize_runtime(effect_runtime *runtime)
{
   if (grain_textures.find(runtime) != grain_textures.end()) return;
   auto *device = runtime->get_device();
   if (device->get_api() != prism::api::device_api::d3d11) return;
   auto pixels = make_menu_grain();
   prism::api::resource_desc descriptor(kMenuGrainSize, kMenuGrainSize, 1, 1,
      prism::api::format::r8g8b8a8_unorm, 1, prism::api::memory_heap::default_, prism::api::resource_usage::shader_resource);
   prism::api::subresource_data initial{pixels.data(), kMenuGrainSize * 4, kMenuGrainSize * kMenuGrainSize * 4};
   MenuGrainTexture grain;
   grain.device = device;
   bool created = device->create_resource(descriptor, &initial, prism::api::resource_usage::shader_resource, &grain.texture);
   if (created) {
      created = device->create_resource_view(grain.texture, prism::api::resource_usage::shader_resource,
         prism::api::resource_view_desc(prism::api::format::r8g8b8a8_unorm), &grain.view);
   }
   if (!created) {
      release_grain(grain);
      prism::log::message(prism::log::level::warning, "Menu grain unavailable; drawing without texture grain.");
      return;
   }
   grain_textures.emplace(runtime, grain);
}

void destroy_runtime(effect_runtime *runtime)
{
   auto found = grain_textures.find(runtime);
   if (found != grain_textures.end()) {
      release_grain(found->second);
      grain_textures.erase(found);
   }
   shell_set_grain_texture(0);

   MenuState &menu = state();
   menu.frame_dirty = true;
   menu.uniform_cache.clear();
   menu.preset_path_cached = false;
}

void initialize(const fs::path &addon_directory)
{
   MenuState &menu = state();
   std::string depth = environment_value(kDepthVariable);
   menu.depth = depth_source(depth.empty() ? nullptr : depth.c_str());
   menu.addon_directory = addon_directory;
   fs::path profile_root;
   bool loaded_existing = false;
   if (managed_profile_root(addon_directory, profile_root)) {
      // Packaged kits extract to %LOCALAPPDATA%\PrismShade\kit and discard that
      // folder on exit and rebuild. Keep PrismShade.ini at the profile root so
      // DLSS/FSR, FrameGen, Ray Tracing, and UI preferences always survive.
      menu.prefs_file = profile_root / kPrefsFileName;
      menu.kit_prefs_mirror = addon_directory / kPrefsFileName;
      loaded_existing = load_prefs(menu.prefs_file, menu.prefs);
      if (!loaded_existing) {
         const fs::path legacy = profile_root / L"presets" / kPrefsFileName;
         if (load_prefs(menu.kit_prefs_mirror, menu.prefs) || load_prefs(legacy, menu.prefs)) {
            loaded_existing = true;
            (void)persist_prefs(menu);
         }
      }
   } else {
      menu.prefs_file = addon_directory / kPrefsFileName;
      menu.kit_prefs_mirror.clear();
      loaded_existing = load_prefs(menu.prefs_file, menu.prefs);
   }
   if (!loaded_existing) {
      const int launcher_theme = read_session_sync().theme;
      if (launcher_theme >= 0 && launcher_theme < kToneCount) {
         menu.prefs.tone = static_cast<Tone>(launcher_theme);
      }
   }
   // Every launch starts with PrismShade; the legacy editor remains an explicit action.
   menu.prefs.simple_view = true;
   menu.written_prefs = menu.prefs;
   // A flag left behind by a previous session must not keep recording.
   sync_pass_order_flag(menu.prefs);
   bool pink_default = menu.prefs.accent[0] == 238.0f / 255.0f
      && menu.prefs.accent[1] == 174.0f / 255.0f && menu.prefs.accent[2] == 201.0f / 255.0f;
   bool soft_blue_default = menu.prefs.accent[0] == 143.0f / 255.0f
      && menu.prefs.accent[1] == 190.0f / 255.0f && menu.prefs.accent[2] == 245.0f / 255.0f;
   bool previous_default = pink_default || soft_blue_default;

   if (previous_default) {
      Prefs defaults;
      std::copy(std::begin(defaults.accent), std::end(defaults.accent), std::begin(menu.prefs.accent));
   }
}

void shutdown()
{
   for (auto &entry : grain_textures) release_grain(entry.second);
   grain_textures.clear();
   shell_set_grain_texture(0);
   MenuState &menu = state();

   if (!same_prefs(menu.prefs, menu.written_prefs)) {
      persist_prefs(menu);
   }

   // Any file picker still open is cancelled; its thread then finishes on its own.
   DWORD picker_thread = menu.preset_import.thread_id.load();
   bool picker_open = menu.preset_import.picking && picker_thread != 0;

   if (picker_open) {
      EnumThreadWindows(picker_thread, close_picker_window, 0);
   }

   DWORD effect_picker = menu.effect_import_thread_id.load();
   if (menu.effect_import_running && effect_picker != 0) {
      EnumThreadWindows(effect_picker, close_picker_window, 0);
   }

   // The duplicate scan worker holds a module reference of its own; waiting
   // for it before the add-on unloads keeps its code mapped until it exits.
   if (menu.duplicate_scan.worker != nullptr) {
      WaitForSingleObject(menu.duplicate_scan.worker, INFINITE);
      CloseHandle(menu.duplicate_scan.worker);
      menu.duplicate_scan.worker = nullptr;
      menu.duplicate_scan.running = false;
   }

   // The click catcher's procedure lives in this module, so neither the
   // window nor its class may outlive it. The overlay normally destroys the
   // catcher with its own window before this runs.
   if (menu.launcher.window != nullptr && IsWindow(menu.launcher.window)) {
      DestroyWindow(menu.launcher.window);
   }

   menu.launcher.window = nullptr;
   UnregisterClassW(kLauncherClass, addon_module());
   stop_system_stats();

   // Reset transient per-session state so a later re-initialization starts clean.
   menu.keybinds = Keybinds{};
   menu.frame_stats = FrameStats{};
   menu.recording = false;
   menu.simple_open = false;
   menu.advanced_open = false;
   menu.window_width = 0.0f;
   menu.cached_preset_runtime = nullptr;
   menu.cached_preset_path.clear();
   menu.preset_path_cached = false;
   menu.uniform_cache.clear();
   menu.frame_dirty = true;
}

// The overlay renders above the window size when it supersamples; PrismShade draws
// the interface in swap-chain pixels, so its menu would come out smaller by that
// ratio. The overlay publishes the ratio and this brings the menu back to the
// size the person expects.
bool interface_scale(float &scale)
{
   static ULONGLONG checkedAt = 0;
   static bool found = false;
   static float cached = 1.0f;
   const ULONGLONG now = GetTickCount64();
   if (checkedAt != 0 && now - checkedAt < 1000) {
      if (found) scale = cached;
      return found;
   }
   checkedAt = now;
   char text[32]{};
   if (GetEnvironmentVariableA("PRISMSHADE_UI_SCALE", text, sizeof(text)) == 0) {
      found = false;
      return false;
   }
   const float parsed = static_cast<float>(std::atof(text));
   if (!(parsed > 1.0f && parsed < 4.0f)) {
      found = false;
      return false;
   }
   found = true;
   cached = parsed;
   scale = parsed;
   return true;
}

bool ui_open()
{
   const MenuState &menu = state();
   return menu.simple_open || launcher_wanted();
}

void draw_overlay(effect_runtime *runtime)
{
   MenuState &menu = state();
   Keybinds &keys = menu.keybinds;
   bool card_hidden = keys.capturing >= 0 && ImGui::GetFrameCount() - keys.drawn_frame > 1;

   // Keep the chain off for the whole take even if another path turns it on.
   if (menu.recording && runtime->get_effects_state()) {
      runtime->set_effects_state(false);
      invalidate_frame();
   }

   // A reload or preset change happened since the last frame: uniform handles
   // from the old load are stale, and the cache must not be trusted by any
   // drawer this frame. Cleared here, never in the middle of a draw.
   if (menu.frame_dirty) {
      menu.uniform_cache.clear();
   }

   if (card_hidden) {
      end_capture();
   }

   sync_keybinds(runtime);
   update_input_chord();
   update_frame_pacing();
   update_framegen_config();
   update_weather_config();
   update_neural_config();
   poll_duplicate_scan();
   poll_effect_import(runtime);

   bool shows_launcher = launcher_wanted();
   bool shows_badge = menu.prefs.fps_counter;
   const bool ui_visible = menu.simple_open || shows_launcher || shows_badge;

   // Frame-rate history and the depth status message only feed a visible
   // PrismShade window or the FPS badge; skip them while everything is closed.
   static bool was_visible = false;

   if (ui_visible) {
      if (!was_visible) {
         menu.frame_stats.overlay.reset();
         menu.frame_stats.game.reset();
         menu.frame_stats.shown.reset();
      }

      was_visible = true;
      track_frames(runtime);
      if (keys.game_window != nullptr && keys.input_message != 0) {
         LRESULT depth = SendMessageW(keys.game_window, keys.input_message, prismshade::windows::OverlayDepth, 0);
         bool known = depth >= 0 && depth <= static_cast<LRESULT>(DepthSource::target_missing);
         if (known && depth != 0) menu.depth = static_cast<DepthSource>(depth);
      }
   } else {
      was_visible = false;
   }
   run_changed_shortcuts(runtime);
   couple_view_and_input(runtime);

   if (!shows_launcher) {
      hide_launcher();
   }

   if (ui_visible) {
      auto grain = grain_textures.find(runtime);
      shell_set_grain_texture(grain == grain_textures.end() ? 0 : grain->second.view.handle);
      float uiScale = 0.0f;
      const bool supersampled = interface_scale(uiScale);
      const float scale = menu.prefs.scale * (supersampled ? uiScale : 1.0f);
      bool scaled = scale != 1.0f;

      if (scaled) {
         ImGui::PushFont(nullptr, ImGui::GetFontSize() * scale);
      }

      {
         ThemeScope theme(menu.prefs);
         ShellStyleScope shell(menu.prefs);

         if (menu.simple_open) {
            draw_simple_window(runtime);
         } else {
            snow_reset();
         }

         if (shows_launcher) {
            draw_launcher();
         }

         if (shows_badge) {
            draw_fps_badge();
         }
      }

      if (scaled) {
         ImGui::PopFont();
      }
   }

   {
      MSEffectRuntime *engine = prism::compat::engine_runtime();
      if (engine != nullptr && engine->compiling()) {
         ThemeScope theme(menu.prefs);
         ShellStyleScope shell(menu.prefs);
         draw_compiling_pill(engine);
      }
   }

   finish_preset_import(runtime);
   save_preset_when_settled(runtime);
   save_prefs_if_changed();
}

void draw_switch_tab(effect_runtime *runtime)
{
   ImGui::PushTextWrapPos();
   ImGui::TextUnformatted("The simple view is PrismShade's own window: the preset, the effects it uses with their settings, "
                          "and a list to add more. The other pages here are the advanced view.");
   ImGui::PopTextWrapPos();
   ImGui::Spacing();

   if (material_button("Open the simple view")) {
      show_simple_view(runtime);
   }

   ImGui::SameLine();
   ImGui::TextDisabled("%s opens it from the game once this is the chosen view.", overlay_key_label(runtime).c_str());
}

bool on_open_overlay(effect_runtime *runtime, bool open, input_source source)
{
   MenuState &menu = state();
   bool from_old_key = source == input_source::keyboard && old_key_pressed(runtime, KeyAction::overlay);

   if (from_old_key) {
      return true;
   }

   if (open) {
      bool takes_the_key = menu.prefs.simple_view;

      if (takes_the_key) {
         menu.simple_open = !menu.simple_open;

         return true;
      }

      // The same key closes the advanced window it opened, instead of leaving
      // it latched open with no way back.
      if (menu.advanced_open) {
         menu.advanced_open = false;
         runtime->open_overlay(false, source);

         return false;
      }

      menu.advanced_open = true;

      return false;
   }

   menu.advanced_open = false;

   return false;
}

bool on_set_effects_state(effect_runtime *runtime, bool)
{
   if (state().recording) {
      return true;
   }

   return old_key_pressed(runtime, KeyAction::effects);
}

}  // namespace prismshade::menu

extern "C" __declspec(dllexport) bool PrismShadeMenuUnderUiEnabled()
{
   return !prismshade::menu::state().prefs.over_ui;
}

extern "C" __declspec(dllexport) bool PrismShadeMenuSteadyEffectsEnabled()
{
   const auto &menu = prismshade::menu::state();
   return prismshade::menu::effective_effect_prefs(menu.prefs, menu.recording).steady_effects;
}

extern "C" __declspec(dllexport) bool PrismShadeMenuRealDepthEnabled()
{
   const auto &menu = prismshade::menu::state();
   return prismshade::menu::effective_effect_prefs(menu.prefs, menu.recording).real_depth;
}

extern "C" __declspec(dllexport) bool PrismShadeMenuFollowGameCameraEnabled()
{
   const auto &menu = prismshade::menu::state();
   return prismshade::menu::effective_effect_prefs(menu.prefs, menu.recording).follow_game_camera;
}

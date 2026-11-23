#include "MSMenu.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <set>
#include <string>
#include <system_error>
#include <vector>
#include <utility>
#include <unordered_map>
#include <set>
#include <vector>

#include <objbase.h>
#include <shellapi.h>
#include <shobjidl.h>

#include "MSEffectFiles.h"
#include "MSMenuIcons.h"
#include "MSMenuGrain.h"
#include "MSMenuModel.h"
#include "MSMenuPrefs.h"
#include "MSMenuShell.h"
#include "MSMenuTheme.h"
#include "MSReShadeWidgets.h"
#include "MSSystemStats.h"
#include "MSWindowsHost.h"

namespace fs = std::filesystem;

using reshade::api::effect_runtime;
using reshade::api::effect_technique;
using reshade::api::effect_uniform_variable;
using reshade::api::input_source;

namespace prismshade::menu {

namespace {

struct MenuGrainTexture {
   reshade::api::device *device = nullptr;
   reshade::api::resource texture{};
   reshade::api::resource_view view{};
};
std::unordered_map<effect_runtime *, MenuGrainTexture> grain_textures;

void release_grain(MenuGrainTexture &grain)
{
   if (grain.view.handle != 0) grain.device->destroy_resource_view(grain.view);
   if (grain.texture.handle != 0) grain.device->destroy_resource(grain.texture);
}

constexpr float kSettingsWidgetShare = 0.55f;
constexpr float kWindowShare = 0.36f;
constexpr float kWindowMinimumFonts = 24.0f;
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
// The folder beside ReShade's base path that extra copies of effect files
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

// The picker's title. Its address also names this module to
// GetModuleHandleExW, since the text lives in the module's image.
constexpr wchar_t kImportTitle[] = L"Import custom presets";

enum class Page {
   home,
   library,
   performance,
   dlss5,
   settings,
   about,
};

// One installed effect the overlay has not loaded. The library page lists these
// without compiling them: adding one copies it into the live search path and
// reloads, which is the moment it compiles.
struct LibraryEntry {
   std::string name;
   fs::path relative;
   fs::path source;
   fs::path root;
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

// A line under a row saying what an action did, shown for a few seconds.
struct Notice {
   std::string text;
   bool is_problem = false;
   double until = 0.0;
};

// An effect the last removal took off the list, by file and technique name
// so its Undo still finds it after the effects reload.
struct RemovedEffect {
   std::string effect_name;
   std::string technique_name;
   bool was_enabled = false;
};

// The effect file names ReShade loads from more than one place, found when
// a page first needs them and again after a move, a put-back or a reload.
struct DuplicateScan {
   bool stale = true;
   fs::path base;
   fs::path store;
   std::vector<SearchFolder> folders;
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

// The Keybinds card. ReShade reads its keys when it starts and acts on those
// for the whole run, so a key changed here is handled by the menu itself
// until the next start, while ReShade.ini carries it from then on. `loaded`
// is what ReShade acts on this run, `wanted` what the card chose.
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
   // against ReShade's old keys let them through.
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
};

struct MenuState {
   PresetImport preset_import;
   // The library of installed effects that are not loaded.
   std::vector<LibraryEntry> library;
   char library_search[64] = "";
   ULONGLONG library_scanned = 0;
   std::string notice;
   double notice_at = 0.0;
   // An effect just added, to switch on once ReShade has compiled it.
   std::string pending_effect;
   std::string pending_technique;
   // What the last "Import .fx" said, and when, so the line fades like the others.
   std::string effect_import_notice;
   double effect_import_notice_at = 0.0;
   bool effect_import_running = false;
   bool effect_import_ready = false;
   HRESULT effect_import_result = S_OK;
   HWND effect_import_owner = nullptr;
   std::vector<fs::path> effect_import_files;
   Keybinds keybinds;
   Launcher launcher;
   FrameStats frame_stats;
   // Whether a take is running. The overlay owns the files; this is the switch's
   // own state, and it is reset when a new session starts.
   bool recording = false;
   // The simple window's width as last drawn, so a readout in a left corner
   // can stay clear of it.
   float window_width = 0.0f;
   Notice folders_notice;
   char local_files_text[kPathBufferSize] = "";
   char presets_text[kPathBufferSize] = "";
   bool presets_editing = false;
   Prefs prefs;
   Prefs written_prefs;
   fs::path addon_directory;
   fs::path prefs_file;
   EffectList list;
   std::vector<fs::path> preset_files;
   // The All view: every loaded effect, not only the ones the preset uses.
   bool show_all = true;
   char search[64] = "";
   bool preset_dirty = false;
   double preset_dirty_since = 0.0;
   // Save-as: the name typed in the dialog, and whether the modal is up.
   bool preset_save_open = false;
   char preset_save_name[64] = "";
   // The technique whose row is being dragged, zero when none.
   std::uint64_t dragging = 0;
   Removal removal;
   DuplicateScan duplicate_scan;
   Page page = Page::home;
   DepthSource depth = DepthSource::unknown;
   // The simple window is showing.
   bool simple_open = false;
   // ReShade's own window is showing, as far as its open events and this
   // add-on's own requests say.
   bool reshade_open = false;
};

// What one frame of the window reads from ReShade, shared by the rail's
// status chip and the Home page.
struct FrameData {
   std::vector<TechniqueView> techniques;
   std::vector<std::uint64_t> listed;
};

MenuState &state()
{
   static MenuState *instance = new MenuState();

   return *instance;
}

std::string uniform_string(effect_runtime *runtime, effect_uniform_variable variable, const char *annotation)
{
   return read_reshade_string([&](char *buffer, std::size_t *size) {
      return runtime->get_annotation_string_from_uniform_variable(variable, annotation, buffer, size);
   });
}

std::string technique_string(effect_runtime *runtime, effect_technique technique, const char *annotation)
{
   return read_reshade_string([&](char *buffer, std::size_t *size) {
      return runtime->get_annotation_string_from_technique(technique, annotation, buffer, size);
   });
}

bool uniform_flag(effect_runtime *runtime, effect_uniform_variable variable, const char *annotation)
{
   bool value = false;
   bool present = runtime->get_annotation_bool_from_uniform_variable(variable, annotation, &value, 1);

   return present && value;
}

// ReShade's default overlay key when its configuration does not name one.
constexpr unsigned kDefaultOverlayKey = 36;

std::string overlay_key_label(effect_runtime *runtime)
{
   std::string stored = read_reshade_string([&](char *buffer, std::size_t *size) {
      return reshade::get_config_value(runtime, "INPUT", "KeyOverlay", buffer, size);
   });
   KeyChord chord;

   if (!parse_key_chord(stored, chord)) {
      chord.key = kDefaultOverlayKey;
   }

   return key_chord_label(chord);
}

std::string current_preset_path(effect_runtime *runtime)
{
   return read_reshade_string([&](char *buffer, std::size_t *size) {
      runtime->get_current_preset_path(buffer, size);
      return *size > 0;
   });
}

std::vector<TechniqueView> read_techniques(effect_runtime *runtime)
{
   std::vector<TechniqueView> techniques;

   runtime->enumerate_techniques(nullptr, [](effect_runtime *inner, effect_technique technique, void *user_data) {
      auto &list = *static_cast<std::vector<TechniqueView> *>(user_data);

      TechniqueView view;
      view.handle = technique;
      view.name = read_reshade_string([&](char *buffer, std::size_t *size) {
         inner->get_technique_name(technique, buffer, size);
         return *size > 0;
      });
      view.effect_name = read_reshade_string([&](char *buffer, std::size_t *size) {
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

BaseType base_type_from(reshade::api::format format)
{
   switch (format) {
      case reshade::api::format::r32_typeless:
         return BaseType::boolean;
      case reshade::api::format::r32_sint:
         return BaseType::signed_integer;
      case reshade::api::format::r32_uint:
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

std::vector<UniformView> read_uniforms(effect_runtime *runtime, const std::string &effect_name)
{
   std::vector<UniformView> uniforms;

   runtime->enumerate_uniform_variables(effect_name.c_str(), [](effect_runtime *inner, effect_uniform_variable variable, void *user_data) {
      auto &list = *static_cast<std::vector<UniformView> *>(user_data);

      UniformView view;
      view.handle = variable;
      view.name = read_reshade_string([&](char *buffer, std::size_t *size) {
         inner->get_uniform_variable_name(variable, buffer, size);
         return *size > 0;
      });

      reshade::api::format base_type = reshade::api::format::unknown;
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

std::size_t component_count(const UniformView &uniform)
{
   return std::min<std::size_t>(static_cast<std::size_t>(uniform.rows) * uniform.columns, kMaxComponents);
}

UniformValue read_value(effect_runtime *runtime, const UniformView &uniform)
{
   UniformValue value;
   std::size_t components = component_count(uniform);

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

// A changed value reaches the preset file once the hand is off the control,
// so a dragged slider does not rewrite the file every frame.
void save_preset_when_settled(effect_runtime *runtime)
{
   MenuState &menu = state();
   bool settled = menu.preset_dirty && !ImGui::IsAnyItemActive()
      && ImGui::GetTime() - menu.preset_dirty_since >= kPresetSaveDelaySeconds;

   if (settled) {
      runtime->save_current_preset();
      menu.preset_dirty = false;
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

   switch (plan.kind) {
      case WidgetKind::slider:
         return slider_with_buttons(label, data_type, value.as_int, plan.rows, step, minimum, maximum, format);
      case WidgetKind::drag_without_step:
         return ImGui::DragScalarN(label, data_type, value.as_int, plan.rows, 1.0f, minimum, maximum, format);
      case WidgetKind::drag:
         return drag_with_buttons(label, data_type, value.as_int, plan.rows, step, minimum, maximum, format);
      case WidgetKind::list:
         return list_with_buttons(label, items, &value.as_int[0]);
      case WidgetKind::combo:
         return combo_with_buttons(label, items, &value.as_int[0]);
      case WidgetKind::radio:
         return radio_list(label, items, &value.as_int[0]);
      case WidgetKind::matrix_input: {
         bool changed = false;

         for (int row = 0; row < plan.rows; row++) {
            std::string row_label = plan.label + " [row " + std::to_string(row) + "]";
            changed |= ImGui::InputScalarN(row_label.c_str(), data_type, &value.as_int[plan.columns * row], plan.columns);
         }

         return changed;
      }
      default:
         return ImGui::InputScalarN(label, data_type, value.as_int, plan.rows);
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
// ReShade's variable editor draws them.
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

void mirror_preset_effects(const fs::path &preset);

void preset_picker(effect_runtime *runtime, float width)
{
   MenuState &menu = state();
   fs::path current = fs::u8path(current_preset_path(runtime));
   std::string name = current.empty() ? std::string("(no preset)") : current.stem().u8string();

   ImGui::SetNextItemWidth(width);

   if (!ImGui::BeginCombo("##preset", name.c_str(), ImGuiComboFlags_HeightLarge)) {
      ImGui::SetItemTooltip("The preset: which effects are on and their values.");
      return;
   }

   if (ImGui::IsWindowAppearing()) {
      menu.preset_files = preset_files(current.parent_path());
   }

   if (menu.preset_files.empty()) {
      ImGui::TextDisabled("No presets in %s", current.parent_path().u8string().c_str());
   }

   for (const fs::path &file : menu.preset_files) {
      bool is_current = file == current;

      if (ImGui::Selectable(file.stem().u8string().c_str(), is_current)) {
         mirror_preset_effects(file);
         runtime->set_current_preset_path(file.u8string().c_str());
         runtime->reload_effect_next_frame(nullptr);
         menu.preset_dirty = false;
      }
   }

   ImGui::EndCombo();
}

// Copies the effects a preset names from the installed library into the live
// search path before the preset is loaded. ReShade only compiles what it can see,
// so without this a preset switch shows techniques that never resolve.
void mirror_preset_effects(const fs::path &preset)
{
   FILE *file = nullptr;
   if (_wfopen_s(&file, preset.c_str(), L"rb") != 0 || file == nullptr) return;

   std::string text;
   char buffer[8192];
   std::size_t read = 0;
   while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, read);
   std::fclose(file);

   std::vector<std::string> wanted;
   const std::string key = "Techniques=";
   const std::size_t at = text.find(key);
   if (at != std::string::npos) {
      const std::size_t end = text.find('\n', at);
      std::string line = text.substr(at + key.size(),
         end == std::string::npos ? std::string::npos : end - (at + key.size()));
      std::size_t start = 0;
      while (start < line.size()) {
         const std::size_t comma = line.find(',', start);
         std::string token = line.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
         const std::size_t nameAt = token.find('@');
         if (nameAt != std::string::npos) {
            std::string name = token.substr(nameAt + 1);
            while (!name.empty() && (name.back() == '\r' || name.back() == ' ')) name.pop_back();
            if (!name.empty()) { for (char &c : name) { if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a'); } wanted.push_back(name); }
         }
         if (comma == std::string::npos) break;
         start = comma + 1;
      }
   }
   if (wanted.empty()) return;

   wchar_t profile[32768]{};
   if (GetEnvironmentVariableW(L"LOCALAPPDATA", profile, 32768) == 0) return;
   const fs::path library = fs::path(profile) / "PrismShade" / "user-effects" / "Shaders";
   const fs::path search = state().addon_directory / "reshade-shaders" / "Shaders";
   std::error_code walk;

   for (std::filesystem::recursive_directory_iterator it(library, walk), last; !walk && it != last; it.increment(walk)) {
      if (!it->is_regular_file(walk)) continue;
      if (_wcsicmp(it->path().extension().c_str(), L".fx") != 0) continue;
      std::string name = it->path().filename().u8string();
      for (char &c : name) { if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a'); }
      if (std::find(wanted.begin(), wanted.end(), name) == wanted.end()) continue;

      const fs::path relative = it->path().lexically_relative(library);
      const fs::path target = search / relative;
      if (std::filesystem::exists(target, walk)) continue;
      std::filesystem::create_directories(target.parent_path(), walk);
      std::filesystem::copy_file(it->path(), target, std::filesystem::copy_options::overwrite_existing, walk);

      // Headers an effect includes sit beside it or higher up the same tree.
      fs::path directory = it->path().parent_path();
      for (int depth = 0; depth < 4 && !directory.empty(); ++depth) {
         std::error_code inner;
         for (std::filesystem::directory_iterator header(directory, inner), lastHeader; !inner && header != lastHeader; header.increment(inner)) {
            if (!header->is_regular_file(inner)) continue;
            if (_wcsicmp(header->path().extension().c_str(), L".fxh") != 0) continue;
            const fs::path headerRelative = header->path().lexically_relative(library);
            const fs::path headerTarget = search / headerRelative;
            if (std::filesystem::exists(headerTarget, inner)) continue;
            std::filesystem::create_directories(headerTarget.parent_path(), inner);
            std::filesystem::copy_file(header->path(), headerTarget, std::filesystem::copy_options::overwrite_existing, inner);
         }
         if (directory == library) break;
         directory = directory.parent_path();
      }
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

   mirror_preset_effects(files[next]);
   runtime->set_current_preset_path(files[next].u8string().c_str());
   runtime->reload_effect_next_frame(nullptr);
   menu.preset_dirty = false;
}

// Writes the state under a new name in the preset folder and switches to it, so
// the next change keeps landing in the file the person just made.
bool save_preset_as(effect_runtime *runtime, const char *name)
{
   MenuState &menu = state();
   std::string clean(name);

   while (!clean.empty() && (clean.back() == ' ' || clean.back() == '.')) {
      clean.pop_back();
   }

   if (clean.empty()) {
      return false;
   }

   for (char &character : clean) {
      if (std::strchr("\\/:*?\"<>|", character) != nullptr) {
         character = '_';
      }
   }

   const fs::path current = fs::u8path(current_preset_path(runtime));
   const fs::path folder = current.parent_path();
   const fs::path target = folder / fs::u8path(clean + ".ini");

   runtime->set_current_preset_path(target.u8string().c_str());
   runtime->save_current_preset();
   menu.preset_dirty = false;
   menu.preset_files = preset_files(folder);
   return true;
}

// Copies the current preset to wherever the person points. The preset is saved
// first, so the file that leaves is the one on screen.
bool export_preset(effect_runtime *runtime)
{
   const fs::path current = fs::u8path(current_preset_path(runtime));

   if (current.empty()) {
      return false;
   }

   runtime->save_current_preset();

   IFileSaveDialog *dialog = nullptr;
   if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))
       || dialog == nullptr) {
      return false;
   }

   const COMDLG_FILTERSPEC filters[] = {
      {L"ReShade presets (*.ini)", L"*.ini"},
      {L"All files (*.*)", L"*.*"},
   };

   dialog->SetFileTypes(2, filters);
   dialog->SetDefaultExtension(L"ini");
   dialog->SetFileName(current.stem().c_str());
   dialog->SetTitle(L"Export preset");

   bool saved = false;
   if (SUCCEEDED(dialog->Show(static_cast<HWND>(runtime->get_hwnd())))) {
      IShellItem *item = nullptr;
      if (SUCCEEDED(dialog->GetResult(&item)) && item != nullptr) {
         PWSTR path = nullptr;
         if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path != nullptr) {
            std::error_code error;
            fs::copy_file(current, fs::path(path), fs::copy_options::overwrite_existing, error);
            saved = !error;
            CoTaskMemFree(path);
         }
         item->Release();
      }
   }

   dialog->Release();
   return saved;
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
         {L"ReShade presets (*.ini, *.txt)", L"*.ini;*.txt"},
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
// exits, so ReShade unloading the add-on while the picker is open cannot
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

void log_import(reshade::log::level level, const std::string &line)
{
   reshade::log::message(level, ("Preset import: " + line).c_str());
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
      log_import(reshade::log::level::error, "GetModuleHandleExW failed with error " + std::to_string(GetLastError()) + ".");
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
      log_import(reshade::log::level::error, "CreateThread failed with error " + std::to_string(GetLastError()) + ".");
      return;
   }

   CloseHandle(thread);
   log_import(reshade::log::level::info, "opened the file picker.");
}

std::string refusal(PresetCheck check, const fs::path &file)
{
   std::string name = "'" + file.filename().u8string() + "'";

   switch (check) {
      case PresetCheck::too_large:
         return name + " is too large to be a ReShade preset.";
      case PresetCheck::not_a_preset:
         return name + " is not a ReShade preset: it has no Techniques line and no effect sections.";
      default:
         return "Could not read " + name + ".";
   }
}

// The same picker with effect filters. Effects and their shared headers go into the
// folder ReShade already scans, and the chain is reloaded so the file appears in the
// list without a restart.
PickResult pick_effect_files(HWND owner)
{
   PickResult picked;
   HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
   IFileOpenDialog *dialog = nullptr;
   picked.result = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));

   if (SUCCEEDED(picked.result)) {
      const COMDLG_FILTERSPEC filters[] = {
         {L"ReShade effects (*.fx, *.fxh)", L"*.fx;*.fxh"},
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
   // their own effects to a version bump. The controller puts this folder on ReShade's
   // search path when it writes the config.
   wchar_t profile[32768]{};
   fs::path folder = menu.addon_directory / "reshade-shaders" / "Shaders";
   if (GetEnvironmentVariableW(L"LOCALAPPDATA", profile, 32768) > 0) {
      folder = fs::path(profile) / "PrismShade" / "user-effects" / "Shaders";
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
      if (fs::exists(target)) {
         present++;
         continue;
      }

      std::error_code error;
      fs::copy_file(source, target, fs::copy_options::none, error);

      if (error) {
         problem = "Could not copy '" + source.filename().u8string() + "': " + error.message();
         continue;
      }

      // The live search path carries only the effects the preset names, so an
      // import becomes visible this session by landing in the mirror as well.
      // If it is enabled it joins the preset and the controller keeps it.
      std::error_code mirrorError;
      const fs::path live = menu.addon_directory / "reshade-shaders" / "Shaders" / "User";
      fs::create_directories(live, mirrorError);
      if (!mirrorError) {
         fs::copy_file(source, live / source.filename(),
            fs::copy_options::overwrite_existing, mirrorError);
      }

      copied++;
   }

   if (copied > 0) {
      // Re-selecting the preset is the full reload that rescans the search path;
      // a plain reload only recompiles what ReShade already knows.
      const std::string current = current_preset_path(runtime);
      if (!current.empty()) runtime->set_current_preset_path(current.c_str());
      runtime->reload_effect_next_frame(nullptr);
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

   reshade::log::message(reshade::log::level::info, ("Effect import: " + notice).c_str());
}

DWORD WINAPI effect_picker_thread(LPVOID parameter)
{
   HMODULE module = static_cast<HMODULE>(parameter);
   MenuState &menu = state();

   PickResult picked = pick_effect_files(menu.effect_import_owner);
   menu.effect_import_result = picked.result;
   menu.effect_import_files = std::move(picked.files);
   menu.effect_import_running = false;
   menu.effect_import_ready = true;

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
   menu.effect_import_ready = false;
   menu.effect_import_running = true;

   HANDLE thread = CreateThread(nullptr, 0, effect_picker_thread, module, 0, nullptr);

   if (thread == nullptr) {
      menu.effect_import_running = false;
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

   if (!menu.effect_import_ready) {
      return;
   }

   menu.effect_import_ready = false;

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
         log_import(reshade::log::level::warning, problem);
         continue;
      }

      ImportTarget target = import_target(folder, source, contents);

      if (target.path.empty()) {
         problem = "Every name for '" + source.filename().u8string() + "' is taken in the presets folder.";
         log_import(reshade::log::level::warning, problem);
         continue;
      }

      if (target.already_present) {
         already_present++;
      } else {
         std::error_code error;
         fs::copy_file(source, target.path, fs::copy_options::none, error);

         if (error) {
            problem = "Could not copy '" + source.filename().u8string() + "' into the presets folder: " + error.message();
            log_import(reshade::log::level::warning, problem);
            continue;
         }
      }

      std::string how = target.already_present ? "' is already in the presets folder as '" : "' copied to '";
      log_import(reshade::log::level::info, "'" + source.u8string() + how + target.path.u8string() + "'.");
      imported.push_back(target.path);
   }

   if (imported.empty()) {
      if (!problem.empty()) {
         set_import_notice(problem, true);
      }

      return;
   }

   runtime->set_current_preset_path(imported.front().u8string().c_str());
   menu.preset_dirty = false;
   log_import(reshade::log::level::info, "loaded '" + imported.front().u8string() + "'.");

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
      log_import(reshade::log::level::error, problem);
   } else if (cancelled) {
      log_import(reshade::log::level::info, "the file picker was closed without a choice.");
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

// The square button beside the preset picker.
void import_button(effect_runtime *runtime, float size)
{
   bool picking = state().preset_import.picking;

   ImGui::BeginDisabled(picking);

   if (material_button(MS_ICON_PLUS "##import_presets", ImVec2(size, size))) {
      start_preset_import(runtime);
   }

   ImGui::EndDisabled();

   bool shows_tooltip = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled);

   if (shows_tooltip && ImGui::BeginTooltip()) {
      ImGui::TextUnformatted(picking ? "Choose presets in the window that opened." : "Import custom presets.");
      ImGui::EndTooltip();
   }
}

// One line under the preset row: what the last import did, or that the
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

void preset_row(effect_runtime *runtime)
{
   ImGuiStyle &style = ImGui::GetStyle();
   float button = ImGui::GetFrameHeight();

   if (ImGui::ArrowButton("##previous_preset", ImGuiDir_Left)) {
      step_preset(runtime, -1);
   }

   ImGui::SetItemTooltip("Previous preset");
   ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);

   if (ImGui::ArrowButton("##next_preset", ImGuiDir_Right)) {
      step_preset(runtime, 1);
   }

   ImGui::SetItemTooltip("Next preset");
   ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);

   // Four controls beside the arrows now: import, save as, export, reload.
   float picker_width = ImGui::GetContentRegionAvail().x - (button + style.ItemInnerSpacing.x) * 4.0f;
   preset_picker(runtime, picker_width);
   ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
   import_button(runtime, button);
   ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);

   if (material_button(MS_ICON_FLOPPY "##save_preset_as", ImVec2(button, button))) {
      MenuState &menu = state();
      menu.preset_save_open = true;
      const fs::path current = fs::u8path(current_preset_path(runtime));
      std::snprintf(menu.preset_save_name, sizeof(menu.preset_save_name), "%s copy", current.stem().u8string().c_str());
      ImGui::OpenPopup("Save preset as");
   }

   ImGui::SetItemTooltip("Save the current effects and values under a new name.");
   ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);

   if (material_button(MS_ICON_FOLDER "##export_preset", ImVec2(button, button))) {
      export_preset(runtime);
   }

   ImGui::SetItemTooltip("Export the current preset to a file you choose, to share or to keep.");
   ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);

   if (material_button(MS_ICON_REFRESH "##reload", ImVec2(button, button))) {
      state().duplicate_scan.stale = true;
      runtime->reload_effect_next_frame(nullptr);
   }

   ImGui::SetItemTooltip("Load the preset and every effect again, including effects added since ReShade started.");

   if (ImGui::BeginPopupModal("Save preset as", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
      MenuState &menu = state();
      ImGui::TextUnformatted("Name for this preset");
      ImGui::SetNextItemWidth(280.0f);
      const bool entered = ImGui::InputText("##preset_save_name", menu.preset_save_name, sizeof(menu.preset_save_name),
         ImGuiInputTextFlags_EnterReturnsTrue);

      if (entered || ImGui::Button("Save")) {
         if (save_preset_as(runtime, menu.preset_save_name)) {
            menu.preset_save_open = false;
            ImGui::CloseCurrentPopup();
         }
      }

      ImGui::SameLine();

      if (ImGui::Button("Cancel")) {
         menu.preset_save_open = false;
         ImGui::CloseCurrentPopup();
      }

      ImGui::EndPopup();
   }
}

// Places `moved` where `target` is in ReShade's render order, which the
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
   }

   removal.effects.clear();
   removal.notice.until = 0.0;
}

// The line under the search row after a removal, with its Undo.
void removal_notice(effect_runtime *runtime)
{
   Removal &removal = state().removal;

   if (!notice_showing(removal.notice)) {
      return;
   }

   ImGui::TextDisabled("%s", removal.notice.text.c_str());
   ImGui::SameLine();

   if (ImGui::SmallButton("Undo")) {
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
   }

   std::vector<UniformView> uniforms = read_uniforms(runtime, technique.effect_name);
   bool has_settings = std::any_of(uniforms.begin(), uniforms.end(), [](const UniformView &uniform) {
      return !uniform.is_special && !uniform.annotations.hidden;
   });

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
      auto found = std::find_if(frame.techniques.begin(), frame.techniques.end(), [listed](const TechniqueView &candidate) {
         return candidate.handle.handle == listed;
      });

      if (found != frame.techniques.end() && !found->enabled) {
         off.push_back(&*found);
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

// `has_twin` when ReShade loaded the same file name from another folder too,
// so another row carries the same file and technique name.
void effect_row(effect_runtime *runtime, const FrameData &frame, const TechniqueView &technique, bool has_twin,
                bool listed, std::vector<std::string> &effects_drawn)
{
   MenuState &menu = state();
   std::uint64_t id = technique.handle.handle;

   // By file and name rather than position, so a row keeps its open state
   // and its drag while it moves, and two effects' same-named techniques
   // stay apart. Twins add their handle, which holds until effects reload.
   ImGui::PushID(technique.effect_name.c_str());
   ImGui::PushID(technique.name.c_str());

   if (has_twin) {
      ImGui::PushID(reinterpret_cast<const void *>(static_cast<std::uintptr_t>(id)));
   }

   ImVec2 row_start = ImGui::GetCursorScreenPos();
   bool enabled = technique.enabled;

   bool open = shell_list_row(technique.label.c_str(), technique.effect_name.c_str(), &enabled, listed);
   if (enabled != technique.enabled) {
      runtime->set_technique_state(technique.handle, enabled);
      mark_preset_dirty();
   }

   ImVec2 row_end = ImGui::GetItemRectMax();
   bool dragging_any = menu.dragging != 0;

   if (!dragging_any && ImGui::BeginItemTooltip()) {
      if (!technique.tooltip.empty()) {
         ImGui::TextUnformatted(technique.tooltip.c_str());
         ImGui::Spacing();
      }

      ImGui::TextDisabled("%s", technique.effect_name.c_str());

      if (has_twin) {
         ImGui::TextDisabled("ReShade loads this file from two folders; Keep one copy of each fixes that.");
      }

      ImGui::TextDisabled("Drag to move it, right-click for more.");
      ImGui::EndTooltip();
   }

   // Dragging the name moves the effect as the pointer passes other rows, as
   // ReShade's own list does. A drag never opens or closes the row. Only the
   // preset's effects move: the All view keeps ReShade's order for the rest.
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

   if (open) {
      bool drawn_above = std::find(effects_drawn.begin(), effects_drawn.end(), technique.effect_name) != effects_drawn.end();

      shell_settings_begin();

      if (drawn_above) {
         ImGui::PushTextWrapPos();
         ImGui::TextDisabled("Its settings are above, with the rest of %s.", technique.effect_name.c_str());
         ImGui::PopTextWrapPos();
      } else if (performance_mode(runtime)) {
         // Performance mode compiles the settings in as constants, so ReShade
         // has no variables left to list.
         effects_drawn.push_back(technique.effect_name);
         ImGui::PushTextWrapPos();
         ImGui::TextDisabled("Performance mode has built these settings into the effect at their saved values. Turn it off "
                             "at the bottom of this page to change them.");
         ImGui::PopTextWrapPos();
      } else {
         effects_drawn.push_back(technique.effect_name);
         std::vector<UniformView> uniforms = read_uniforms(runtime, technique.effect_name);
         bool has_settings = std::any_of(uniforms.begin(), uniforms.end(), [](const UniformView &uniform) {
            return !uniform.is_special && !uniform.annotations.hidden;
         });

         if (has_settings) {
            draw_effect_uniforms(runtime, uniforms);
         } else {
            ImGui::TextDisabled("This effect has no settings.");
         }
      }

      shell_settings_end();
   }

   if (has_twin) {
      ImGui::PopID();
   }

   ImGui::PopID();
   ImGui::PopID();
}

// How many loaded techniques share this one's file and technique name.
std::size_t technique_copies(const FrameData &frame, const TechniqueView &technique)
{
   return static_cast<std::size_t>(std::count_if(frame.techniques.begin(), frame.techniques.end(), [&](const TechniqueView &other) {
      return other.effect_name == technique.effect_name && other.name == technique.name;
   }));
}

void effect_list(effect_runtime *runtime, const FrameData &frame)
{
   MenuState &menu = state();
   bool all_empty = menu.show_all && frame.techniques.empty();

   if (frame.listed.empty() && (!menu.show_all || all_empty)) {
      EmptyState empty;
      empty.technique_count = frame.techniques.size();
      empty.listed_count = 0;

      ImGui::PushTextWrapPos();
      ImGui::TextDisabled("%s", empty_notice(empty).c_str());
      ImGui::PopTextWrapPos();

      return;
   }

   bool searching = menu.search[0] != '\0';
   std::size_t shown = 0;
   std::vector<std::string> effects_drawn;
   const ImGuiPayload *payload = ImGui::GetDragDropPayload();
   bool dragging_effect = payload && payload->IsDataType(kEffectPayload);

   if (!dragging_effect) {
      menu.dragging = 0;
   }

   std::vector<std::uint64_t> order = frame.listed;

   if (menu.show_all) {
      std::vector<TechniqueEntry> entries;
      entries.reserve(frame.techniques.size());

      for (const TechniqueView &technique : frame.techniques) {
         TechniqueEntry entry;
         entry.id = technique.handle.handle;
         entry.enabled = technique.enabled;
         entry.listable = technique.listable;
         entries.push_back(entry);
      }

      order = all_effects_order(frame.listed, entries);
   }

   for (std::uint64_t id : order) {
      auto found = std::find_if(frame.techniques.begin(), frame.techniques.end(), [id](const TechniqueView &technique) {
         return technique.handle.handle == id;
      });

      if (found == frame.techniques.end()) {
         continue;
      }

      bool hidden_by_search = searching && !matches_filter(found->label, found->effect_name, menu.search);

      if (hidden_by_search) {
         continue;
      }

      bool listed = std::find(frame.listed.begin(), frame.listed.end(), id) != frame.listed.end();
      effect_row(runtime, frame, *found, technique_copies(frame, *found) > 1, listed, effects_drawn);
      shown++;
   }

   if (searching && shown == 0) {
      ImGui::TextDisabled(menu.show_all ? "No loaded effect matches." : "No effect in this preset matches.");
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

// The search box over the effects and the chip that shows every loaded
// effect rather than the preset's.
void search_row(effect_runtime *, const FrameData &)
{
   MenuState &menu = state();
   ImGuiStyle &style = ImGui::GetStyle();
   float font = ImGui::GetFontSize();
   float row_width = ImGui::GetContentRegionAvail().x;
   float check_width = ImGui::CalcTextSize("All effects").x + font * 2.0f;

   search_input_box(menu.search, static_cast<int>(sizeof(menu.search)), row_width - check_width - style.ItemSpacing.x);
   ImGui::SameLine();
   shell_check("##show_all", "All effects", &menu.show_all);
   ImGui::SetItemTooltip("Every effect ReShade has loaded, not only this preset's. Missing one? Add its folder in Advanced and reload.");
}

bool performance_mode(effect_runtime *runtime)
{
   bool enabled = false;
   reshade::get_config_value(runtime, "GENERAL", "PerformanceMode", enabled);

   return enabled;
}

// The reload reads the preset file, so edits not yet saved are saved first.
void save_before_reload(effect_runtime *runtime)
{
   MenuState &menu = state();

   if (menu.preset_dirty) {
      runtime->save_current_preset();
      menu.preset_dirty = false;
   }
}

// ReShade reads its whole configuration again when an add-on writes to it
// through the runtime, as its own Reload button does, so the new mode holds
// for the reload asked for here. Performance mode compiles the values the
// preset file holds into the effects.
void set_performance_mode(effect_runtime *runtime, bool enabled)
{
   save_before_reload(runtime);
   reshade::set_config_value(runtime, "GENERAL", "PerformanceMode", enabled);
   runtime->reload_effect_next_frame(nullptr);
   reshade::log::message(reshade::log::level::info,
                         enabled ? "Performance mode on; reloading effects." : "Performance mode off; reloading effects.");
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

// Finds the effect file names ReShade loads more than once, on the first
// frame that needs them and again after anything that moves files.
void scan_duplicates(effect_runtime *runtime)
{
   DuplicateScan &scan = state().duplicate_scan;

   if (!scan.stale) {
      return;
   }

   scan.stale = false;
   scan.base = fs::u8path(read_reshade_string([](char *buffer, std::size_t *size) {
      reshade::get_reshade_base_path(buffer, size);
      return *size > 0;
   }));
   std::string listed = read_reshade_string([&](char *buffer, std::size_t *size) {
      return reshade::get_config_value(runtime, "GENERAL", "EffectSearchPaths", buffer, size);
   });

   scan.folders = search_folders(listed, scan.base);
   scan.store = scan.base / kDuplicateFolderName;
   scan.duplicates = duplicate_effects(find_effect_files(scan.folders));
   scan.extra_count = 0;

   for (const DuplicateEffect &duplicate : scan.duplicates) {
      scan.extra_count += duplicate.extra.size();
   }

   scan.set_aside_count = set_aside_count(scan.store);

   std::string line = "Duplicate effects: " + std::to_string(scan.duplicates.size()) + " file names load more than once, " +
                      std::to_string(scan.set_aside_count) + " copies set aside.";
   reshade::log::message(reshade::log::level::info, line.c_str());
}

void keep_one_copy(effect_runtime *runtime)
{
   DuplicateScan &scan = state().duplicate_scan;
   bool store_searched = searched(scan.store / "probe.fx", scan.folders);

   if (store_searched) {
      show_notice(scan.notice, "The Duplicate effects folder is inside a folder ReShade searches for effects, so nothing was "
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
   reshade::log::message(moves.failed > 0 ? reshade::log::level::warning : reshade::log::level::info,
                         ("Duplicate effects: " + text).c_str());
   scan.stale = true;
   runtime->reload_effect_next_frame(nullptr);
}

void put_duplicates_back(effect_runtime *runtime)
{
   DuplicateScan &scan = state().duplicate_scan;

   save_before_reload(runtime);
   FileMoves moves = put_back(scan.store);
   std::string text = "Put " + std::to_string(moves.moved) + " copies back; reloading the effects.";

   if (moves.failed > 0) {
      text += " " + std::to_string(moves.failed) + " stayed in Duplicate effects: " + moves.error;
   }

   show_notice(scan.notice, text, moves.failed > 0);
   reshade::log::message(moves.failed > 0 ? reshade::log::level::warning : reshade::log::level::info,
                         ("Duplicate effects: " + text).c_str());
   scan.stale = true;
   runtime->reload_effect_next_frame(nullptr);
}

std::string keep_one_copy_tooltip()
{
   DuplicateScan &scan = state().duplicate_scan;

   return "Keeps the newest copy of each file, the one in its pack's folder when the copies are as new, and moves the other " +
          std::to_string(scan.extra_count) + " to " + scan.store.u8string() +
          ", where ReShade does not look. The effects reload afterwards; Settings > Folders puts the copies back.";
}

// Said on Home, where the doubled effects show, when files load twice.
void duplicates_card(effect_runtime *runtime, const FrameData &frame)
{
   DuplicateScan &scan = state().duplicate_scan;
   scan_duplicates(runtime);

   bool has_duplicates = !scan.duplicates.empty();

   if (!has_duplicates && !notice_showing(scan.notice)) {
      return;
   }

   {
      if (has_duplicates) {
         std::vector<std::string> doubled;

         for (std::uint64_t id : frame.listed) {
            auto found = std::find_if(frame.techniques.begin(), frame.techniques.end(), [id](const TechniqueView &technique) {
               return technique.handle.handle == id;
            });
            bool twin = found != frame.techniques.end() && technique_copies(frame, *found) > 1;

            if (twin && std::find(doubled.begin(), doubled.end(), found->label) == doubled.end()) {
               doubled.push_back(found->label);
            }
         }

         std::string text = std::to_string(scan.duplicates.size()) +
                            " effect files are in the shaders folders more than once. ReShade loads every copy, and a preset "
                            "turns them all on";
         text += doubled.empty() ? ", so an effect from one of them runs once per copy." : ", so " + joined_names(doubled) + " run twice.";

         ImGui::PushTextWrapPos();
         ImGui::TextDisabled("%s", text.c_str());
         ImGui::PopTextWrapPos();

         if (material_button("Keep one copy of each")) {
            keep_one_copy(runtime);
         }

         ImGui::SetItemTooltip("%s", keep_one_copy_tooltip().c_str());
      }

      draw_notice(scan.notice);
   }

   shell_divider();
}

// The overlay process sets this before ReShade starts, so it is read once at
// initialization rather than every frame.
std::string environment_value(const char *name)
{
   char value[64]{};
   const DWORD length = GetEnvironmentVariableA(name, value, sizeof(value));
   const bool read = length != 0 && length < sizeof(value);

   return read ? std::string(value, length) : std::string();
}

// The two switches under the list: every effect, and performance mode.
void show_advanced_view(effect_runtime *runtime);

void master_rows(effect_runtime *runtime){
   bool effects_enabled = runtime->get_effects_state();

   if (shell_toggle_row("##effects_on", "Effects", "", &effects_enabled)) {
      runtime->set_effects_state(effects_enabled);
   }

   ImGui::SetItemTooltip("Turn every effect on or off.");

   bool performance = performance_mode(runtime);

   if (shell_toggle_row("##performance_mode", "Performance mode", "", &performance)) {
      set_performance_mode(runtime, performance);
   }

   ImGui::SetItemTooltip("Compiles every effect with its saved settings built in, so effects run faster. Settings cannot "
                         "change until it is off again. Switching saves the preset and reloads every effect.");
}

[[maybe_unused]] static void draw_library(effect_runtime *runtime, const FrameData &frame);
static void refresh_library(const std::vector<TechniqueView> &techniques);
static bool add_library_effect(effect_runtime *runtime, const LibraryEntry &entry);

// Installed effects that are not in the search path, listed inside the same
// scroll as the loaded ones. A row loads and compiles that single effect; nothing
// else is touched.
void library_rows(effect_runtime *runtime, const FrameData &frame)
{
   MenuState &menu = state();
   const ULONGLONG now = GetTickCount64();
   if (menu.library_scanned == 0 || now - menu.library_scanned > 5000) {
      refresh_library(frame.techniques);
      menu.library_scanned = now;
   }
   if (menu.library.empty()) return;

   const auto lower = [](std::string text) {
      for (char &c : text) {
         if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
      }
      return text;
   };

   shell_divider();
   ImGui::TextDisabled("Installed, not loaded - %d", static_cast<int>(menu.library.size()));
   const std::string query = lower(menu.search);
   int shown = 0;
   for (const LibraryEntry &entry : menu.library) {
      if (shown >= 400) break;
      if (!query.empty() && lower(entry.name).find(query) == std::string::npos) continue;
      ++shown;
      ImGui::PushID(entry.relative.u8string().c_str());
      if (material_button("Load")) {
         reshade::log::message(reshade::log::level::info,
            ("Library load pressed: " + entry.relative.u8string()).c_str());
         add_library_effect(runtime, entry);
      }
      ImGui::SameLine();
      ImGui::TextUnformatted(entry.name.c_str());
      ImGui::SameLine();
      ImGui::TextDisabled("%s", entry.relative.u8string().c_str());
      ImGui::PopID();
   }
}

void draw_home(effect_runtime *runtime, const FrameData &frame)
{
   ImGuiStyle &style = ImGui::GetStyle();

   duplicates_card(runtime, frame);
   preset_row(runtime);
   poll_effect_import(runtime);
   import_notice();
   search_row(runtime, frame);
   // The tools sit in a row, as they do in the macOS overlay, instead of stacking
   // full-width buttons above the list.
   if (material_button("Reload effects")) runtime->reload_effect_next_frame(nullptr);
   ImGui::SetItemTooltip("Load newly installed effects and retry shaders that failed to compile.");
   ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
   ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
   ImGui::BeginDisabled(state().effect_import_running);
   if (material_button("Import .fx")) {
      start_effect_import(runtime);
   }
   ImGui::EndDisabled();
   ImGui::SetItemTooltip("Copy your own .fx or .fxh files into the shaders folder and reload the chain.");
   ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
   if (material_button("Chain options")) show_advanced_view(runtime);
   ImGui::SetItemTooltip("ReShade's full editor for this chain.");

   if (!state().effect_import_notice.empty()
       && ImGui::GetTime() - state().effect_import_notice_at < kNoticeSeconds) {
      draw_notice_text(state().effect_import_notice.c_str(), false);
   }
   removal_notice(runtime);
   ImGui::Spacing();

   // Record: one switch, and the overlay owns the files. It writes colour.mp4 and
   // depth.bin under Videos\PrismShade Captures, one folder per take.
   {
      MenuState &menu = state();
      bool recording = menu.recording;
      if (shell_toggle_row("##record", "Record",
             "Writes colour.mp4 and depth.bin into Videos\\PrismShade Captures, one folder per take.", &recording)) {
         menu.recording = recording;
         Keybinds &keys = menu.keybinds;
         if (keys.input_message != 0 && keys.game_window != nullptr) {
            PostMessageW(keys.game_window, keys.input_message, prismshade::windows::OverlayRecord,
               recording ? 1 : 0);
         }
      }
   }

   float bottom = shell_toggle_row_height(false) * 2.0f + style.ItemSpacing.y * 3.0f;

   ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
   bool open = ImGui::BeginChild("##effects", ImVec2(0.0f, -bottom), ImGuiChildFlags_None);
   ImGui::PopStyleVar();

   if (open) {
      effect_list(runtime, frame);
      library_rows(runtime, frame);
   }

   ImGui::EndChild();
   shell_divider();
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
   std::string stored = read_reshade_string([&](char *buffer, std::size_t *size) {
      return reshade::get_config_value(runtime, "INPUT", info.name, buffer, size);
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
   reshade::set_config_value(runtime, "INPUT", info.name, key_chord_value(chord).c_str());
}

// Over the game the overlay draws in a layered window of its own class; the
// setup preview's window is an ordinary one, and any other host is neither.
bool is_game_overlay(HWND window)
{
   wchar_t name[64]{};
   bool named = window != nullptr && GetClassNameW(window, name, 64) != 0;
   bool is_overlay = named && std::wcscmp(name, prismshade::windows::RendererWindowClass) == 0;
   bool is_layered = is_overlay && (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_LAYERED) != 0;

   return is_layered;
}

void log_keys(reshade::log::level level, const std::string &line)
{
   reshade::log::message(level, ("Keybinds: " + line).c_str());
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

// ReShade's modifier rule: a shortcut fires only with exactly its modifiers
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

// The first frame reads what ReShade loaded and applies the shortcuts saved
// in PrismShade.ini; later syncs put a choice back when ReShade's own save
// overwrote it, and take up a key changed on ReShade's Settings page.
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
            log_keys(reshade::log::level::info, std::string(info.name) + " is " + key_chord_label(keys.wanted[index])
               + "; the menu handles it until ReShade next starts.");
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
         log_keys(reshade::log::level::info, std::string(info.name) + " was changed on ReShade's Settings page to "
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
   keys.sent_chord = chord;
   keys.chord_sent = true;

   if (keys.capturing < 0) {
      std::string line = key_opens ? "over the game, " + key_chord_label(overlay) + " opens the overlay ready for clicks."
                                   : "over the game, the PrismShade button opens the overlay.";
      log_keys(reshade::log::level::info, line);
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

   return menu.simple_open || menu.reshade_open;
}

// The chosen view: the simple window, or ReShade's own window as the
// advanced view. ReShade's window reports its state back through
// on_open_overlay.
void open_view(effect_runtime *runtime)
{
   MenuState &menu = state();
   menu.keybinds.acting = true;

   if (menu.prefs.simple_view) {
      menu.simple_open = true;
   } else if (!menu.reshade_open) {
      runtime->open_overlay(true, input_source::keyboard);
   }

   menu.keybinds.acting = false;
}

void close_view(effect_runtime *runtime)
{
   MenuState &menu = state();
   menu.keybinds.acting = true;
   menu.simple_open = false;

   if (menu.reshade_open) {
      runtime->open_overlay(false, input_source::keyboard);
   }

   menu.keybinds.acting = false;
}

// Over the game the overlay key and the button switch the overlay's input,
// and the view follows: input on opens it, input off closes it. A view closed
// from inside it, with Escape, the logo or ReShade's key, turns input off, so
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
   } else if (view_open() != keys.view_was_open) {
      request_input(view_open());
   }

   keys.view_was_open = view_open();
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

   // ReShade's window reports its own state back through on_open_overlay.
   if (menu.prefs.simple_view) {
      menu.simple_open = !menu.simple_open;
   } else {
      runtime->open_overlay(!menu.reshade_open, input_source::keyboard);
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
         keys.acting = true;
         runtime->set_effects_state(!runtime->get_effects_state());
         keys.acting = false;
         break;
      case KeyAction::reload:
         runtime->reload_effect_next_frame(nullptr);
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

// ReShade acts on the keys it loaded; a key changed this run is the menu's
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

// Whether ReShade's overlay or effects request comes from a key that no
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
   log_keys(reshade::log::level::info, std::string(info.name) + " set to " + label + ".");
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

// The keys ReShade keeps answering until it next starts, for the shortcuts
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
      ? "Over the game, the key above opens the overlay ready for clicks, and closes it again."
      : "Over the game, click the PrismShade button to open the overlay, and drag it to move it. The logo at the top of "
        "this window closes it.";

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

      key_row(runtime, key_index(KeyAction::overlay));
      open_mode_row();

      for (std::size_t index = key_index(KeyAction::overlay) + 1; index < kKeyActionCount; index++) {
         key_row(runtime, index);
      }

      bool clicked_away = keys.capturing >= 0 && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::IsAnyItemHovered();

      if (clicked_away) {
         end_capture();
      }

      capture_shortcut(runtime);

      std::string still_live = old_keys_still_live(keys);

      if (!still_live.empty()) {
         draw_notice_text(("Until the overlay restarts, ReShade also answers the old keys of " + still_live + ".").c_str(), true);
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
      log_keys(reshade::log::level::error, "the PrismShade button could not be created, error " + std::to_string(GetLastError()) + ".");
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
   state().preset_dirty = false;
}

// Typing another folder into the Presets box: the preset with the current
// one's name there, else the first preset there, else a copy of the current
// preset. A preset file typed in loads directly.
void change_presets_folder(effect_runtime *runtime, const std::string &text)
{
   MenuState &menu = state();
   Notice &notice = menu.folders_notice;
   fs::path target = fs::u8path(text);
   fs::path current = fs::u8path(current_preset_path(runtime));
   std::error_code error;
   std::string contents;

   if (text.empty()) {
      return;
   }

   bool is_preset_file = fs::is_regular_file(target, error) && read_preset(target, contents) == PresetCheck::ok;

   if (is_preset_file) {
      switch_to_preset(runtime, target);
      show_notice(notice, "Loaded " + target.stem().u8string() + ".", false);
      log_import(reshade::log::level::info, "loaded '" + target.u8string() + "' typed into the Presets box.");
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

      runtime->save_current_preset();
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
   log_import(reshade::log::level::info, "presets folder is now '" + target.u8string() + "'; loaded '" + choice.preset.u8string() + "'.");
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

   ImGui::Spacing();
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
      ImGui::TextDisabled("Every effect file loads once.");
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
                                          "The kit folder: overlay.exe, ReShade, this add-on and ReShade.log. It is "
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
   shell_look_section(&prefs);
   ImGui::Spacing();
   ImGui::Spacing();
   keybinds_card(runtime);
   ImGui::Spacing();
   ImGui::Spacing();
   folders_card(runtime);
   ImGui::Spacing();
   ImGui::Spacing();

   // Keybinds are ReShade's and the overlay's, not this window's, so they
   // survive the reset.
   if (material_button(MS_ICON_UNDO " Reset window settings")) {
      Prefs fresh;
      std::copy(std::begin(prefs.keys), std::end(prefs.keys), std::begin(fresh.keys));
      std::copy(std::begin(prefs.key_chosen), std::end(prefs.key_chosen), std::begin(fresh.key_chosen));
      prefs = fresh;
   }
}

double steady_seconds()
{
   LARGE_INTEGER frequency{};
   LARGE_INTEGER counter{};
   QueryPerformanceFrequency(&frequency);
   QueryPerformanceCounter(&counter);

   return static_cast<double>(counter.QuadPart) / static_cast<double>(frequency.QuadPart);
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

// Frame generation is an environment switch set by the controller or the window,
// so it is read once: it cannot change while the overlay is running.
// The overlay renders above the window size when it supersamples; ReShade draws
// the interface in swap-chain pixels, so its menu would come out smaller by that
// ratio. The overlay publishes the ratio before ReShade loads and this brings the
// menu back to the size the person expects.
bool interface_scale(float &scale)
{
   char text[32]{};
   if (GetEnvironmentVariableA("PRISMSHADE_UI_SCALE", text, sizeof(text)) == 0) return false;
   const float parsed = static_cast<float>(std::atof(text));
   if (!(parsed > 1.0f && parsed < 4.0f)) return false;
   scale = parsed;
   return true;
}

bool frame_generation_on()
{
   static const bool enabled = [] {
      wchar_t value[8]{};
      return GetEnvironmentVariableW(L"PRISMSHADE_FRAMEGEN", value, 8) > 0 && value[0] == L'1';
   }();
   return enabled;
}

void frame_rate_card()
{
   MenuState &menu = state();
   FrameStats &stats = menu.frame_stats;
   Prefs &prefs = menu.prefs;
   ImGuiStyle &style = ImGui::GetStyle();
   bool over_game = menu.keybinds.game_window != nullptr;

   {
      shell_section("Frame rate");

      double game_rate = stats.game.rate();
      double overlay_rate = stats.overlay.rate();
      // What frame generation actually adds up to: the rate the display receives,
      // sampled from the overlay's presented count rather than inferred.
      const bool framegen = frame_generation_on();
      const double generated_rate = stats.shown.rate();
      float scale = static_cast<float>(std::max({stats.refresh, game_rate, overlay_rate, generated_rate, 30.0}) * 1.1);

      for (float value : stats.game.history()) {
         scale = std::max(scale, value * 1.1f);
      }

      for (float value : stats.overlay.history()) {
         scale = std::max(scale, value * 1.1f);
      }

      if (framegen) {
         for (float value : stats.shown.history()) {
            scale = std::max(scale, value * 1.1f);
         }
      }

      const int columns = framegen ? 3 : 2;
      float width = (ImGui::GetContentRegionAvail().x - style.ItemSpacing.x * (columns - 1)) / columns;
      std::string game_detail = over_game ? frame_time(game_rate) : std::string("Shown over the game");

      shell_stat("##roblox", "Roblox", over_game ? whole_number(game_rate) : std::string("--"), "FPS", game_detail,
                      stats.game.history(), scale, width);
      ImGui::SameLine(0.0f, style.ItemSpacing.x);
      shell_stat("##overlay", "Overlay", whole_number(overlay_rate), "FPS", frame_time(overlay_rate), stats.overlay.history(),
                      scale, width);

      if (framegen) {
         char detail[64]{};
         _snprintf_s(detail, sizeof(detail), _TRUNCATE, "%.0f generated", std::max(0.0, generated_rate - game_rate));
         ImGui::SameLine(0.0f, style.ItemSpacing.x);
         shell_stat("##framegen", "Frame gen", whole_number(generated_rate), "FPS", detail,
                         stats.shown.history(), scale, width);
      }

      ImGui::Spacing();

      shell_toggle_row("##fps_counter", "Show FPS over the game", "Both rates, averaged over the last second, in a corner",
                       &prefs.fps_counter);

      static const char *const kCorners[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
      int corner = static_cast<int>(prefs.fps_corner);

      ImGui::BeginDisabled(!prefs.fps_counter);

      if (shell_combo_row("##fps_corner", "Corner", kCorners, kScreenCornerCount, &corner)) {
         prefs.fps_corner = static_cast<ScreenCorner>(corner);
      }

      ImGui::EndDisabled();
      ImGui::Spacing();

      std::string note = "Roblox's rate counts the frames Windows hands the overlay, so it reads at most your display's "
         + refresh_text(stats.refresh) + ".";
      draw_notice_text(note.c_str(), false);

      // What the display actually receives. With frame generation on this sits
      // above the captured rate, and the ratio is the honest multiplier.
      const double shown = stats.shown.rate();
      const double captured = stats.game.rate();
      if (shown > 1.0) {
         char line[160]{};
         if (captured > 1.0 && shown > captured * 1.2) {
            _snprintf_s(line, sizeof(line), _TRUNCATE, "Presented %.0f FPS (%.1fx the captured rate)",
               shown, shown / captured);
         } else {
            _snprintf_s(line, sizeof(line), _TRUNCATE, "Presented %.0f FPS", shown);
         }
         draw_notice_text(line, false);
      }
   }
}

void overlay_limit_card()
{
   MenuState &menu = state();
   Prefs &prefs = menu.prefs;
   ImGuiStyle &style = ImGui::GetStyle();
   double refresh = menu.frame_stats.refresh;

   {
      shell_section("Overlay frame rate");

      static const char *const kLimits[] = {"Display", "Roblox", "Custom"};
      int limit = static_cast<int>(prefs.frame_limit);
      std::string hint;

      if (prefs.frame_limit == FrameLimit::display) {
         hint = "Draws each Roblox frame the moment it arrives, and once per refresh of your display (" + refresh_text(refresh)
                + ") while Roblox shows none.";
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
         ImGui::Spacing();
         draw_notice_text("The limit applies while the overlay runs over the game.", false);
      }
   }
}

std::string process_shares(double game, double overlay, bool over_game, std::string (*format)(double))
{
   std::string text = over_game ? "Roblox " + format(game) + "  \xC2\xB7  " : std::string();

   return text + "Overlay " + format(overlay);
}

void system_card(const SystemSnapshot &system, bool over_game)
{
   {
      shell_section("System");

      float cpu = system.cpu_percent < 0.0 ? -1.0f : static_cast<float>(system.cpu_percent / 100.0);
      shell_meter_row("CPU", system.cpu_name, percent_text(system.cpu_percent), cpu,
                      process_shares(system.game_cpu_percent, system.overlay_cpu_percent, over_game, percent_text));
      ImGui::Spacing();

      float gpu = system.gpu_percent < 0.0 ? -1.0f : static_cast<float>(system.gpu_percent / 100.0);
      shell_meter_row("GPU", system.gpu_name, percent_text(system.gpu_percent), gpu,
                      process_shares(system.game_gpu_percent, system.overlay_gpu_percent, over_game, percent_text));
      ImGui::Spacing();

      bool video_known = system.gpu_memory_used >= 0.0 && system.gpu_memory_total > 0.0;
      float video = video_known ? static_cast<float>(system.gpu_memory_used / system.gpu_memory_total) : -1.0f;
      shell_meter_row("GPU memory", "", used_of_total(system.gpu_memory_used, system.gpu_memory_total), video,
                      "Dedicated video memory in use by every program");
      ImGui::Spacing();

      bool memory_known = system.memory_used >= 0.0 && system.memory_total > 0.0;
      float memory = memory_known ? static_cast<float>(system.memory_used / system.memory_total) : -1.0f;
      shell_meter_row("Memory", "RAM", used_of_total(system.memory_used, system.memory_total), memory,
                      process_shares(system.game_memory, system.overlay_memory, over_game, gigabytes));

      ImGui::Spacing();
      draw_notice_text(system.sampled ? "Updated every second while this page is open." : "Reading the system...", false);
   }
}

void draw_performance()
{
   MenuState &menu = state();
   const FrameStats &stats = menu.frame_stats;
   bool over_game = menu.keybinds.game_window != nullptr && stats.counters != nullptr;
   std::uint32_t game_process = over_game ? stats.counters->target_process : 0;

   request_system_stats(game_process);

   // The adapter's own name, at the top where a report is easiest to read. The GPU
   // row further down carries it too, but that row is a meter; this is the line
   // someone copies into a message when something is wrong.
   {
      const SystemSnapshot &system = system_stats();
      if (!system.gpu_name.empty()) {
         ImGui::TextDisabled("%s", system.gpu_name.c_str());
         ImGui::Spacing();
      }
   }

   frame_rate_card();
   ImGui::Spacing();
   ImGui::Spacing();
   overlay_limit_card();
   ImGui::Spacing();
   ImGui::Spacing();
   system_card(system_stats(), over_game);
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
   shell_fps_badge(ImGui::GetForegroundDrawList(nullptr), ImVec2(x, y), game, whole_number(stats.overlay.rate()));
}

void draw_about()
{
   MenuState &menu = state();

   {
      ImGui::PushTextWrapPos();
      ImGui::TextDisabled("Build %s. ReShade add-on API %u.", kBuild, static_cast<unsigned>(RESHADE_API_VERSION));
      ImGui::Spacing();
      ImGui::TextUnformatted("The simple view lists the effects the current preset uses and the effects ReShade has loaded. "
                             "Switching, editing and presets go through the ReShade that loaded this add-on; its own pages "
                             "are the advanced view.");
      ImGui::Spacing();
      ImGui::TextUnformatted("Built on ReShade by Patrick Mours (BSD-3-Clause), Dear ImGui by Omar Cornut (MIT) and MinHook "
                             "by Tsuda Kageyu (BSD-2-Clause). Their licenses are beside the kit.");
      ImGui::Spacing();

      if (material_button(MS_ICON_FOLDER " Windows-prism-shade on GitHub")) {
         open_url(kWebsite);
      }

      ImGui::Spacing();
      ImGui::TextDisabled("Window settings: %s", menu.prefs_file.u8string().c_str());
      ImGui::PopTextWrapPos();
   }
}

// The DLSS 5 page. Only reachable while the feeder is in the kit, so everything
// here can assume the add-on and the effect are on disk. It still has to say when
// the card is not the one the model was built for, and when a runtime is missing.
bool dlss_neural_mode();

void draw_dlss5(effect_runtime *runtime, const FrameData &frame)
{
   MenuState &menu = state();
   const SystemSnapshot &system = system_stats();

   const auto lower = [](std::string text) {
      for (char &character : text) {
         if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
         }
      }
      return text;
   };

   const std::string gpu = system.gpu_name;
   const std::string name = lower(gpu);
   const bool nvidia = name.find("nvidia") != std::string::npos || name.find("geforce") != std::string::npos
      || name.find("rtx") != std::string::npos || name.find("quadro") != std::string::npos;
   const bool series50 = gpu.find("RTX 50") != std::string::npos;
   const bool neural = dlss_neural_mode();

   shell_section("Pipeline");
   ImGui::TextUnformatted(neural ? "DLSS 5 - neural rendering on top of Super Resolution"
                                 : "DLSS 4.5 - Super Resolution (DLAA), no neural pass");
   ImGui::TextDisabled("Switch pipeline on the launcher's DLSS page; restart the overlay after.");

   shell_section("The card");
   ImGui::PushTextWrapPos();

   if (gpu.empty()) {
      ImGui::TextUnformatted("The adapter name was not reported.");
   } else {
      ImGui::TextUnformatted(gpu.c_str());
   }

   // The 50-series requirement belongs to the neural pass, not to 4.5. In 4.5 mode
   // only a non-NVIDIA card gets a warning at all.
   if (!nvidia || (neural && !series50)) {
      ImGui::Spacing();
      ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.74f, 0.36f, 1.0f));
      if (!nvidia) {
         ImGui::TextWrapped("DLSS needs an NVIDIA RTX card. %s is not one, so the feed cannot run here.",
            gpu.empty() ? "This adapter" : gpu.c_str());
      } else {
         ImGui::TextWrapped("DLSS 5's neural model was made for RTX 50 series. %s is not one. Choose DLSS 4.5 "
                            "on the launcher's DLSS page for Super Resolution on this card.",
            gpu.c_str());
      }
      ImGui::PopStyleColor();
   } else if (neural) {
      ImGui::Spacing();
      ImGui::TextDisabled("RTX 50 series: the card this model was built for.");
   }

   ImGui::PopTextWrapPos();

   shell_section("Feed");
   {
      const TechniqueView *feed = nullptr;
      for (const TechniqueView &technique : frame.techniques) {
         if (lower(technique.effect_name) == "dlss5_feed.fx" || technique.name == "DLSS5_Feed") {
            feed = &technique;
            break;
         }
      }

      if (feed == nullptr) {
         ImGui::PushTextWrapPos();
         ImGui::TextDisabled("The effect is not loaded in this session yet. Restart the overlay after installing.");
         ImGui::PopTextWrapPos();
      } else {
         ImGui::TextUnformatted(feed->enabled ? "The feed is on." : "The feed is off.");
         if (material_button(feed->enabled ? "Turn the DLSS 5 feed off" : "Turn the DLSS 5 feed on")) {
            runtime->set_technique_state(feed->handle, !feed->enabled);
            mark_preset_dirty();
         }
      }

      ImGui::Spacing();
      ImGui::TextDisabled("Motion vectors are the effect's own estimator (DLSS5_MV_PROVIDER=5).");
      ImGui::TextDisabled("The feeder's panel, with neural rendering, preset and intensity: Alt+C.");
   }

   shell_section("What is on disk");
   {
      std::error_code error;
      const auto present = [&](const char *file) {
         return fs::exists(menu.addon_directory / file, error);
      };

      ImGui::Text("Feeder add-on: %s", present("dlss5-feed.addon64") ? "installed" : "missing");
      ImGui::Text("Neural runtime: %s", present("winmm.dll") ? "installed" : "not installed");
      ImGui::Text("nvngx_dlss.dll: %s", present("nvngx_dlss.dll") ? "present" : "missing");
      ImGui::Text("nvngx_dlssnr.dll: %s", present("nvngx_dlssnr.dll") ? "present" : "missing");

      if (!present("winmm.dll") || !present("nvngx_dlss.dll") || !present("nvngx_dlssnr.dll")) {
         ImGui::PushTextWrapPos();
         ImGui::TextDisabled("The launcher's DLSS 5 page downloads the neural runtime and takes the two NVIDIA "
                             "DLLs you already have. Without them the feed runs plain DLAA.");
         ImGui::PopTextWrapPos();
      }
   }
}

EngineStatus frame_status(effect_runtime *runtime, const FrameData &frame)
{
   EngineSummary summary;
   summary.technique_count = frame.techniques.size();
   summary.effects_enabled = runtime->get_effects_state();

   for (const TechniqueView &technique : frame.techniques) {
      summary.enabled_count += technique.enabled ? 1 : 0;
   }

   return engine_status(summary);
}

void show_advanced_view(effect_runtime *runtime)
{
   MenuState &menu = state();
   menu.prefs.simple_view = false;
   menu.simple_open = false;
   menu.reshade_open = runtime->open_overlay(true, input_source::keyboard);
}

void show_simple_view(effect_runtime *runtime)
{
   MenuState &menu = state();
   menu.prefs.simple_view = true;
   menu.simple_open = true;

   if (menu.reshade_open) {
      runtime->open_overlay(false, input_source::keyboard);
      menu.reshade_open = false;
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
    "Your effect chain: switch effects on, reorder them and edit their settings."},
   {Page::performance, "Statistics", "Statistics",
    "What the game, the overlay and the display are doing."},
   {Page::settings, "Settings", "Settings",
    "Where the overlay sits, how it opens and what it does at start-up."},
   {Page::about, "About", "About", "Version, credits and the folders this build reads."},
};

constexpr PageEntry kDlss5Page = {
   Page::dlss5, "DLSS", "DLSS",
   "DLSS 4.5 Super Resolution or DLSS 5 neural rendering, for the frame the overlay presents.",
};

// The launcher stores which pipeline was chosen next to the downloaded pieces.
// 4.5 is DLAA only and works on any RTX card; 5 adds the neural pass.
bool dlss_neural_mode()
{
   wchar_t profile[32768]{};
   if (GetEnvironmentVariableW(L"LOCALAPPDATA", profile, 32768) == 0) return true;
   FILE *file = nullptr;
   const fs::path state = fs::path(profile) / "PrismShade" / "dlss5" / "state.json";
   if (_wfopen_s(&file, state.c_str(), L"rb") != 0 || file == nullptr) return true;
   char text[512]{};
   const std::size_t read = std::fread(text, 1, sizeof(text) - 1, file);
   std::fclose(file);
   const std::string body(text, read);
   return body.find("\"mode\":\"dlss45\"") == std::string::npos;
}

// The DLSS 5 page exists only while the feeder is in this kit. A page that cannot
// do anything is worse than no page, and a session without the feeder must not
// show one.
bool dlss5_installed()
{
   std::error_code error;
   const fs::path folder = state().addon_directory;
   const bool feeder = fs::exists(folder / "dlss5-feed.addon64", error);
   const bool effect = fs::exists(folder / "reshade-shaders" / "Shaders" / "DLSS5_Feed.fx", error);

   return feeder && effect;
}

std::vector<PageEntry> page_entries()
{
   std::vector<PageEntry> pages(kBasePages, kBasePages + IM_ARRAYSIZE(kBasePages));

   if (dlss5_installed()) {
      pages.push_back(kDlss5Page);
   }

   return pages;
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

   return "No scene depth";
}

// The status and the way to ReShade's own window, at the foot of the pane or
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

   if (shell_link_button("Editor")) {
      show_advanced_view(runtime);
   }

   ImGui::SetItemTooltip("ReShade's full editor");
}

// The one line under a page title. Wrapped disabled text, indented to the page
// content edge, so it never competes with the title.
void draw_page_description(const char *text)
{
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
   const char *text = ready ? "Scene depth" : "No depth";

   const float font = ImGui::GetFontSize();
   const ImVec2 size = ImGui::CalcTextSize(text);
   const ImVec2 after = ImGui::GetCursorScreenPos();
   const float height = font * 1.7f;
   const float width = size.x + font * 2.8f;
   const ImVec2 origin(row_right - width, row_origin.y + font * 0.1f);

   ImGui::SetCursorScreenPos(origin);
   ImGui::InvisibleButton("##depth-pill", ImVec2(width, height));
   if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("%s", depth_notice(depth).c_str());
   }

   ImDrawList *draw = ImGui::GetWindowDrawList();
   draw->AddRectFilled(origin, ImVec2(origin.x + width, origin.y + height),
      ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.06f)), height * 0.5f);
   draw->AddCircleFilled(ImVec2(origin.x + font * 0.95f, origin.y + height * 0.5f), font * 0.2f,
      ImGui::GetColorU32(ready ? palette().accent : palette().text_disabled));
   draw->AddText(ImVec2(origin.x + font * 1.65f, origin.y + (height - size.y) * 0.5f),
      ImGui::GetColorU32(palette().text), text);

   ImGui::SetCursorScreenPos(after);
}

// The menu is on screen, so the overlay should be taking clicks. Posted every frame
// it draws: the overlay treats silence as "menu closed" and goes back to
// click-through on its own.
void tell_host_menu_is_open()
{
   Keybinds &keys = state().keybinds;
   if (keys.input_message == 0 || keys.game_window == nullptr) return;

   PostMessageW(keys.game_window, keys.input_message, prismshade::windows::OverlayMenu, 0);
}

// ---------------------------------------------------------------- library page

static std::string ascii_lower(std::string text)
{
   for (char &character : text) {
      if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
   }
   return text;
}

static std::string read_small_text(const fs::path &file)
{
   FILE *handle = nullptr;
   if (_wfopen_s(&handle, file.c_str(), L"rb") != 0 || handle == nullptr) return {};
   std::string text;
   char buffer[4096];
   std::size_t read = 0;
   while (text.size() < 65536 && (read = std::fread(buffer, 1, sizeof(buffer), handle)) > 0) {
      text.append(buffer, read);
   }
   std::fclose(handle);
   return text;
}

static std::string effect_technique(const fs::path &file)
{
   const std::string text = read_small_text(file);
   const std::string key = "technique ";
   std::size_t at = 0;
   while ((at = text.find(key, at)) != std::string::npos) {
      const bool line_start = at == 0 || text[at - 1] == '\n' || text[at - 1] == '\r'
         || text[at - 1] == ' ' || text[at - 1] == '\t';
      std::size_t start = at + key.size();
      std::size_t end = start;
      while (end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_')) ++end;
      if (line_start && end > start) return text.substr(start, end - start);
      at = start;
   }
   return {};
}

static void refresh_library(const std::vector<TechniqueView> &techniques)
{
   MenuState &menu = state();
   std::set<std::string> loaded;
   for (const TechniqueView &technique : techniques) {
      loaded.insert(ascii_lower(technique.effect_name));
   }

   menu.library.clear();
   std::set<std::string> seen;
   const auto push = [&](const fs::path &file, const fs::path &relative, const fs::path &root) {
      const std::string name = file.filename().u8string();
      const std::string key = ascii_lower(name);
      if (loaded.count(key) != 0 || !seen.insert(key).second) return;
      menu.library.push_back(LibraryEntry{name, relative, file, root});
   };

   const auto scan_tree = [&](const fs::path &root) {
      std::error_code walk;
      for (fs::recursive_directory_iterator it(root, walk), end; !walk && it != end; it.increment(walk)) {
         if (!it->is_regular_file(walk)) continue;
         if (_wcsicmp(it->path().extension().c_str(), L".fx") != 0) continue;
         push(it->path(), it->path().lexically_relative(root), root);
      }
   };
   const auto scan_flat = [&](const fs::path &root) {
      std::error_code walk;
      for (fs::directory_iterator it(root, walk), end; !walk && it != end; it.increment(walk)) {
         if (!it->is_regular_file(walk)) continue;
         if (_wcsicmp(it->path().extension().c_str(), L".fx") != 0) continue;
         push(it->path(), it->path().filename(), root);
      }
   };

   wchar_t profile[32768]{};
   if (GetEnvironmentVariableW(L"LOCALAPPDATA", profile, 32768) > 0) {
      const fs::path person = fs::path(profile) / "PrismShade" / "user-effects";
      scan_tree(person / "Shaders");
      scan_flat(person);
   }
   scan_tree(menu.addon_directory / "reshade-shaders" / "Shaders");

   std::sort(menu.library.begin(), menu.library.end(), [](const LibraryEntry &left, const LibraryEntry &right) {
      return left.relative.u8string() < right.relative.u8string();
   });
}

static void append_loaded(const fs::path &relative)
{
   wchar_t profile[32768]{};
   if (GetEnvironmentVariableW(L"LOCALAPPDATA", profile, 32768) == 0) return;
   const fs::path list = fs::path(profile) / "PrismShade" / "loaded-effects.txt";
   const std::string line = relative.u8string();
   const std::string existing = read_small_text(list);
   if (existing.find(line) != std::string::npos) return;

   FILE *handle = nullptr;
   if (_wfopen_s(&handle, list.c_str(), L"ab") == 0 && handle != nullptr) {
      std::fputs(line.c_str(), handle);
      std::fputs("\r\n", handle);
      std::fclose(handle);
   }
}

static bool add_library_effect(effect_runtime *runtime, const LibraryEntry &entry)
{
   MenuState &menu = state();
   // Same destination shape the preset mirror uses: the search root, with the
   // library's own relative layout under it. Copying into a "User" subfolder looked
   // equivalent and was not - ReShade never picked those files up on reload.
   // The controller mirrors loaded-effects.txt into Shaders\User; this must write
   // there too, or the same effect exists twice under the search glob.
   const fs::path target = menu.addon_directory / "reshade-shaders" / "Shaders" / "User";
   std::error_code error;
   fs::create_directories(target, error);

   const fs::path relative = entry.relative;
   if (!relative.empty() && *relative.begin() == L"Community") {
      fs::path root;
      int parts = 0;
      for (const auto &part : relative) {
         root /= part;
         if (++parts == 4) break;
      }
      fs::copy(entry.root / root, target / root,
         fs::copy_options::recursive | fs::copy_options::overwrite_existing, error);
   } else {
      fs::copy_file(entry.source, target / entry.source.filename(),
         fs::copy_options::overwrite_existing, error);
      // A loose effect may include headers sitting beside it.
      std::error_code walk;
      for (fs::directory_iterator it(entry.root, walk), end; !walk && it != end; it.increment(walk)) {
         if (!it->is_regular_file(walk)) continue;
         if (_wcsicmp(it->path().extension().c_str(), L".fxh") != 0) continue;
         std::error_code copy;
         fs::copy_file(it->path(), target / it->path().filename(),
            fs::copy_options::overwrite_existing, copy);
      }
   }

   if (error) {
      menu.notice = "Could not load " + entry.name + ": " + error.message();
      menu.notice_at = ImGui::GetTime();
      reshade::log::message(reshade::log::level::error,
         ("Library copy failed: " + entry.relative.u8string() + ": " + error.message()).c_str());
      return false;
   }
   reshade::log::message(reshade::log::level::info,
      ("Library copied to " + (target / relative).u8string()).c_str());

   append_loaded(relative);
   menu.pending_effect = ascii_lower(entry.name);
   menu.pending_technique = effect_technique(entry.source);
   menu.notice = "Loading " + entry.name + "...";
   menu.notice_at = ImGui::GetTime();
   menu.library_scanned = 0;
   // ReShade 6.8 recompiles the effects it already knows on a reload; it does not
   // rescan the search path for files that appeared after start-up. Re-selecting
   // the preset is the full reload that does - the same one a preset switch does,
   // which is why that path compiled and this one did not.
   const std::string current = current_preset_path(runtime);
   if (!current.empty()) {
      runtime->set_current_preset_path(current.c_str());
   }
   runtime->reload_effect_next_frame(nullptr);
   return true;
}

static void apply_pending_enable(effect_runtime *runtime, const FrameData &frame)
{
   MenuState &menu = state();
   if (menu.pending_effect.empty()) return;
   for (const TechniqueView &technique : frame.techniques) {
      if (ascii_lower(technique.effect_name) != menu.pending_effect) continue;
      if (!menu.pending_technique.empty() && technique.name != menu.pending_technique) continue;
      if (!technique.enabled) {
         runtime->set_technique_state(technique.handle, true);
         mark_preset_dirty();
      }
      menu.pending_effect.clear();
      menu.pending_technique.clear();
      menu.notice = "Loaded " + technique.effect_name + ".";
      menu.notice_at = ImGui::GetTime();
      break;
   }
}

[[maybe_unused]] static void draw_library(effect_runtime *runtime, const FrameData &frame)
{
   MenuState &menu = state();
   const ULONGLONG now = GetTickCount64();
   if (menu.library_scanned == 0 || now - menu.library_scanned > 5000) {
      refresh_library(frame.techniques);
      menu.library_scanned = now;
   }

   ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.6f);
   ImGui::InputTextWithHint("##librarysearch", "Search installed effects...", menu.library_search,
      IM_ARRAYSIZE(menu.library_search));
   ImGui::SameLine();
   if (material_button("Rescan")) menu.library_scanned = 0;
   ImGui::SameLine();
   ImGui::TextDisabled("%d installed, not loaded", static_cast<int>(menu.library.size()));

   const std::string query = ascii_lower(menu.library_search);
   ImGui::PushTextWrapPos();
   ImGui::TextDisabled("Adding one copies it into the live search path and compiles just that effect. "
                       "Nothing else is loaded.");
   ImGui::PopTextWrapPos();

   ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
   ImGui::BeginChild("##library-list", ImVec2(0, 0));
   ImGui::PopStyleVar();

   int shown = 0;
   for (std::size_t index = 0; index < menu.library.size() && shown < 120; ++index) {
      const LibraryEntry &entry = menu.library[index];
      const std::string relative = entry.relative.u8string();
      if (!query.empty() && ascii_lower(entry.name + " " + relative).find(query) == std::string::npos) continue;
      ++shown;

      ImGui::PushID(static_cast<int>(index));
      if (ImGui::SmallButton("Add")) add_library_effect(runtime, entry);
      ImGui::SameLine();
      ImGui::TextUnformatted(entry.name.c_str());
      if (!relative.empty()) {
         ImGui::SameLine();
         ImGui::TextDisabled("%s", relative.c_str());
      }
      ImGui::PopID();
   }
   if (shown == 0) {
      ImGui::TextDisabled(menu.library.empty() ? "Every installed effect is loaded."
                                               : "Nothing matches that search.");
   }
   ImGui::EndChild();

   if (!menu.notice.empty() && ImGui::GetTime() - menu.notice_at < 6.0) {
      ImGui::TextDisabled("%s", menu.notice.c_str());
   }
}

void draw_page(effect_runtime *runtime, const FrameData &frame){
   tell_host_menu_is_open();
   MenuState &menu = state();

   // A page can disappear mid-session: the feeder removed from the kit, or a new
   // kit unpacked under a session that was already up.
   if (menu.page == Page::dlss5 && !dlss5_installed()) {
      menu.page = Page::home;
   }
   // The library lives inside the effects page now; an old preference that points
   // at its own page would draw nothing.
   if (menu.page == Page::library) {
      menu.page = Page::home;
   }

   apply_pending_enable(runtime, frame);

   const std::vector<PageEntry> pages = page_entries();
   const PageEntry &entry = pages[page_index(menu.page)];

   const ImVec2 titleOrigin = ImGui::GetCursorScreenPos();
   const float titleRight = titleOrigin.x + ImGui::GetContentRegionAvail().x;
   shell_page_title(entry.title);
   draw_depth_pill(titleOrigin, titleRight);
   draw_page_description(entry.description);

   if (menu.page == Page::home) {
      draw_home(runtime, frame);
   } else if (menu.page == Page::performance) {
      draw_performance();
   } else if (menu.page == Page::dlss5) {
      draw_dlss5(runtime, frame);
   } else if (menu.page == Page::settings) {
      draw_settings(runtime);
   } else {
      draw_about();
   }
}

// The wide layout: the pane at the left, the page beside it.
void draw_with_pane(effect_runtime *runtime, const FrameData &frame)
{
   MenuState &menu = state();
   float font = ImGui::GetFontSize();
   float padding = font * kContentPaddingFonts;

   shell_pane_begin();

   // The mark, drawn in the accent: the same shape the launcher uses, so the two
   // surfaces identify the app the same way.
   {
      const float mark = font * 1.35f;
      ImVec2 origin = ImGui::GetCursorScreenPos();
      ImDrawList *draw = ImGui::GetWindowDrawList();
      const ImU32 colour = ImGui::GetColorU32(palette().accent);
      const float inset = mark * 0.16f;
      draw->AddRect(ImVec2(origin.x + inset, origin.y + inset),
         ImVec2(origin.x + mark - inset, origin.y + mark - inset), colour, mark * 0.28f, 0, font * 0.12f);
      draw->AddLine(ImVec2(origin.x + mark * 0.34f, origin.y + mark * 0.66f),
         ImVec2(origin.x + mark * 0.66f, origin.y + mark * 0.34f), colour, font * 0.12f);
      ImGui::Dummy(ImVec2(mark, mark));
      ImGui::Dummy(ImVec2(0.0f, font * 0.5f));
   }

   for (const PageEntry &entry : page_entries()) {
      if (shell_nav_item(entry.label, menu.page == entry.page)) {
         menu.page = entry.page;
      }
   }

   shell_pane_end();
   ImGui::SameLine(0.0f, 0.0f);

   bool page_scrolls_itself = menu.page == Page::home;
   ImGuiWindowFlags page_flags = page_scrolls_itself ? ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                                                     : ImGuiWindowFlags_None;

   ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padding, padding * 0.5f));
   bool open = ImGui::BeginChild("##content", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding, page_flags);
   ImGui::PopStyleVar();

   if (open) {
      draw_page(runtime, frame);
   }

   ImGui::EndChild();
}

// The narrow layout: a pivot of the pages across the top, the status under
// the page.
void draw_with_pivot(effect_runtime *runtime, const FrameData &frame)
{
   MenuState &menu = state();
   float font = ImGui::GetFontSize();
   float padding = font * 1.0f;
   const std::vector<PageEntry> pages = page_entries();
   std::vector<const char *> labels;
   labels.reserve(pages.size());
   for (const PageEntry &entry : pages) {
      labels.push_back(entry.label);
   }

   int pressed = shell_pivot(labels.data(), static_cast<int>(labels.size()), page_index(menu.page));

   if (pressed >= 0) {
      menu.page = pages[pressed].page;
   }

   bool page_scrolls_itself = menu.page == Page::home;
   ImGuiWindowFlags page_flags = page_scrolls_itself ? ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                                                     : ImGuiWindowFlags_None;
   float foot = font * 2.4f;

   ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padding, padding * 0.5f));
   bool open = ImGui::BeginChild("##content", ImVec2(0.0f, -foot), ImGuiChildFlags_AlwaysUseWindowPadding, page_flags);
   ImGui::PopStyleVar();

   if (open) {
      draw_page(runtime, frame);
   }

   ImGui::EndChild();

   ImVec2 origin = ImGui::GetCursorScreenPos();
   float width = ImGui::GetWindowWidth();
   EngineStatus status = frame_status(runtime, frame);
   std::string notice = depth_notice(state().depth);

   status.tooltip = status.tooltip.empty() ? notice : status.tooltip + "\n" + notice;
   ImGui::SetCursorScreenPos(ImVec2(origin.x + padding, origin.y + font * 0.2f));
   shell_status(status, "");
   ImGui::SetCursorScreenPos(ImVec2(origin.x + width - padding - ImGui::CalcTextSize("Advanced").x - font * 0.4f, origin.y + font * 0.1f));

   if (shell_link_button("Editor")) {
      show_advanced_view(runtime);
   }

   ImGui::SetItemTooltip("ReShade's full editor");
}

FrameData read_frame(effect_runtime *runtime)
{
   MenuState &menu = state();
   FrameData frame;
   frame.techniques = read_techniques(runtime);

   std::vector<TechniqueEntry> entries;
   entries.reserve(frame.techniques.size());

   for (const TechniqueView &technique : frame.techniques) {
      TechniqueEntry entry;
      entry.id = technique.handle.handle;
      entry.enabled = technique.enabled;
      entry.listable = technique.listable;
      entries.push_back(entry);
   }

   frame.listed = menu.list.update(current_preset_path(runtime), entries);

   return frame;
}

// The floating window keeps its own geometry, independent of ReShade docking.
void draw_simple_window(effect_runtime *runtime)
{
   MenuState &menu = state();
   Prefs &prefs = menu.prefs;
   ImVec2 display = ImGui::GetIO().DisplaySize;
   // Escape that ends a capture this frame must not also close the window.
   bool was_capturing = menu.keybinds.capturing >= 0;
   float font = ImGui::GetFontSize();
   float default_width = std::min(font * 44.0f, std::max(display.x * kWindowShare, font * kWindowMinimumFonts));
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
      float drawn_width = ImGui::GetWindowWidth();
      menu.window_width = drawn_width;
      prefs.width = drawn_width;
      prefs.height = ImGui::GetWindowHeight();
      prefs.window_x = bounds.x;
      prefs.window_y = bounds.y;

      shell_window_shadow(ImGui::GetWindowPos(), ImGui::GetWindowSize());
      ShellBarAction action = shell_title_bar("PrismShade");

      if (action.close) {
         menu.simple_open = false;
      }

      if (action.dragging) {
         ImVec2 delta = ImGui::GetIO().MouseDelta;
         MenuBounds moved = fit_menu_window(display.x, display.y, prefs.width, prefs.height,
                                             prefs.window_x + delta.x, prefs.window_y + delta.y);
         prefs.window_x = moved.x;
         prefs.window_y = moved.y;
      }

      // The list of ~1000 techniques, with their names copied and their state
      // queried, is not something to rebuild sixty times a second. It is read at
      // most every 150 ms; a toggle is imperceptible at that, and the menu stops
      // asking ReShade a thousand questions per frame.
      static FrameData cached;
      static ULONGLONG cachedAt = 0;
      const ULONGLONG cachedNow = GetTickCount64();
      if (cached.techniques.empty() || cachedNow - cachedAt >= 150) {
         cached = read_frame(runtime);
         cachedAt = cachedNow;
      }
      FrameData &frame = cached;

      if (shell_wide(drawn_width)) {
         draw_with_pane(runtime, frame);
      } else {
         draw_with_pivot(runtime, frame);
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

   if (changed && !editing && save_prefs(menu.prefs_file, menu.prefs)) {
      menu.written_prefs = menu.prefs;
   }
}

}

void initialize_runtime(effect_runtime *runtime)
{
   if (grain_textures.find(runtime) != grain_textures.end()) return;
   auto *device = runtime->get_device();
   if (device->get_api() != reshade::api::device_api::d3d11) return;
   auto pixels = make_menu_grain();
   reshade::api::resource_desc descriptor(kMenuGrainSize, kMenuGrainSize, 1, 1,
      reshade::api::format::r8g8b8a8_unorm, 1, reshade::api::memory_heap::default_, reshade::api::resource_usage::shader_resource);
   reshade::api::subresource_data initial{pixels.data(), kMenuGrainSize * 4, kMenuGrainSize * kMenuGrainSize * 4};
   MenuGrainTexture grain;
   grain.device = device;
   bool created = device->create_resource(descriptor, &initial, reshade::api::resource_usage::shader_resource, &grain.texture);
   if (created) {
      created = device->create_resource_view(grain.texture, reshade::api::resource_usage::shader_resource,
         reshade::api::resource_view_desc(reshade::api::format::r8g8b8a8_unorm), &grain.view);
   }
   if (!created) {
      release_grain(grain);
      reshade::log::message(reshade::log::level::warning, "Menu grain unavailable; drawing without texture grain.");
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
}

void initialize(const fs::path &addon_directory)
{
   MenuState &menu = state();
   std::string depth = environment_value(kDepthVariable);
   menu.depth = depth_source(depth.empty() ? nullptr : depth.c_str());
   menu.addon_directory = addon_directory;
   menu.prefs_file = addon_directory / kPrefsFileName;
   load_prefs(menu.prefs_file, menu.prefs);
   // The pass-order page switch is gone; make sure a flag left by an older build
   // cannot keep the stub writing files.
   menu.prefs.pass_order_log = false;
   sync_pass_order_flag(menu.prefs);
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
      save_prefs(menu.prefs_file, menu.prefs);
   }

   // A picker still open is cancelled; its thread then finishes on its own.
   DWORD picker_thread = menu.preset_import.thread_id.load();
   bool picker_open = menu.preset_import.picking && picker_thread != 0;

   if (picker_open) {
      EnumThreadWindows(picker_thread, close_picker_window, 0);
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
}

void draw_overlay(effect_runtime *runtime)
{
   auto grain = grain_textures.find(runtime);
   shell_set_grain_texture(grain == grain_textures.end() ? 0 : grain->second.view.handle);
   MenuState &menu = state();
   Keybinds &keys = menu.keybinds;
   bool card_hidden = keys.capturing >= 0 && ImGui::GetFrameCount() - keys.drawn_frame > 1;

   if (card_hidden) {
      end_capture();
   }

   sync_keybinds(runtime);
   update_input_chord();
   update_frame_pacing();
   track_frames(runtime);
   if (keys.game_window != nullptr && keys.input_message != 0) {
      LRESULT depth = SendMessageW(keys.game_window, keys.input_message, prismshade::windows::OverlayDepth, 0);
      bool known = depth >= 0 && depth <= static_cast<LRESULT>(DepthSource::validated);
      if (known && depth != 0) menu.depth = static_cast<DepthSource>(depth);
   }
   run_changed_shortcuts(runtime);
   couple_view_and_input(runtime);

   bool shows_launcher = launcher_wanted();
   bool shows_badge = menu.prefs.fps_counter;

   if (!shows_launcher) {
      hide_launcher();
   }

   if (menu.simple_open || shows_launcher || shows_badge) {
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

   finish_preset_import(runtime);
   save_preset_when_settled(runtime);
   save_prefs_if_changed();
}

void draw_switch_tab(effect_runtime *runtime)
{
   ImGui::PushTextWrapPos();
   ImGui::TextUnformatted("The simple view is PrismShade's own window: the preset, the effects it uses with their settings, "
                          "and a list to add more. ReShade's pages here are the advanced view.");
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

      menu.reshade_open = true;

      return false;
   }

   menu.reshade_open = false;

   return false;
}

bool on_set_effects_state(effect_runtime *runtime, bool)
{
   return old_key_pressed(runtime, KeyAction::effects);
}

}

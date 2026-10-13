#include "MSMenu.h"

#include <algorithm>
#include <cfloat>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <shellapi.h>

#include "MSMenuIcons.h"
#include "MSMenuModel.h"
#include "MSMenuPrefs.h"
#include "MSMenuShell.h"
#include "MSMenuTheme.h"
#include "MSReShadeWidgets.h"

namespace fs = std::filesystem;

using reshade::api::effect_runtime;
using reshade::api::effect_technique;
using reshade::api::effect_uniform_variable;
using reshade::api::input_source;

namespace prismshade::menu {

namespace {

constexpr float kAddListRows = 14.0f;
constexpr float kSettingsWidgetShare = 0.55f;
constexpr float kWindowShare = 0.35f;
constexpr float kWindowMinimumFonts = 38.0f;
constexpr float kWindowMinimumWidth = 200.0f;
constexpr double kPresetSaveDelaySeconds = 1.0;
constexpr std::size_t kMaxComponents = 16;
constexpr const char *kPrefsFileName = "PrismShade.ini";
constexpr const char *kLogsFolderName = "logs";
constexpr const char *kDepthVariable = "PRISMSHADE_DEPTH";
constexpr const char *kBuild = "2026-10-13-simple-view";
constexpr const wchar_t *kWebsite = L"https://github.com/prism-shader/Windows-prism-shade";

enum class Page {
   home,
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

struct MenuState {
   Prefs prefs;
   Prefs written_prefs;
   fs::path addon_directory;
   fs::path prefs_file;
   EffectList list;
   std::vector<fs::path> preset_files;
   char add_filter[64] = "";
   char search[64] = "";
   bool preset_dirty = false;
   double preset_dirty_since = 0.0;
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
      std::int32_t timeout = 0;
      bool switches_itself_off = inner->get_annotation_int_from_technique(technique, "timeout", &timeout, 1) && timeout > 0;
      view.listable = !is_hidden && !switches_itself_off;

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
      if (ImGui::Button(plan.label.c_str(), ImVec2(ImGui::CalcItemWidth(), 0.0f))) {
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

      if (ImGui::Button(MS_ICON_UNDO " Reset to default", ImVec2(18.0f * ImGui::GetFontSize(), 0.0f))) {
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
         runtime->set_current_preset_path(file.u8string().c_str());
         menu.preset_dirty = false;
      }
   }

   ImGui::EndCombo();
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
   menu.preset_dirty = false;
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

   float picker_width = ImGui::GetContentRegionAvail().x - button - style.ItemInnerSpacing.x;
   preset_picker(runtime, picker_width);
   ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);

   if (ImGui::Button(MS_ICON_REFRESH "##reload", ImVec2(button, button))) {
      runtime->reload_effect_next_frame(nullptr);
   }

   ImGui::SetItemTooltip("Load the preset and every effect again, including effects added since ReShade started.");
}

void effect_row(effect_runtime *runtime, const TechniqueView &technique, std::vector<std::string> &effects_drawn)
{
   ImGui::PushID(technique.name.c_str());

   bool enabled = technique.enabled;

   if (ImGui::Checkbox("##on", &enabled)) {
      runtime->set_technique_state(technique.handle, enabled);
      mark_preset_dirty();
   }

   ImGui::SetItemTooltip(enabled ? "Turn this effect off." : "Turn this effect on.");
   ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);

   ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_NoTreePushOnOpen | ImGuiTreeNodeFlags_SpanAvailWidth;
   ImVec4 label_color = ImGui::GetStyleColorVec4(enabled ? ImGuiCol_Text : ImGuiCol_TextDisabled);

   ImGui::PushStyleColor(ImGuiCol_Text, label_color);
   bool open = ImGui::TreeNodeEx("##settings", flags, "%s", technique.label.c_str());
   ImGui::PopStyleColor();

   if (ImGui::BeginItemTooltip()) {
      if (!technique.tooltip.empty()) {
         ImGui::TextUnformatted(technique.tooltip.c_str());
         ImGui::Spacing();
      }

      ImGui::TextDisabled("%s", technique.effect_name.c_str());
      ImGui::EndTooltip();
   }

   if (open) {
      bool drawn_above = std::find(effects_drawn.begin(), effects_drawn.end(), technique.effect_name) != effects_drawn.end();

      // Widths follow the indented space, so labels and reset buttons fit.
      ImGui::Indent();
      ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * kSettingsWidgetShare);

      if (drawn_above) {
         ImGui::PushTextWrapPos();
         ImGui::TextDisabled("Its settings are above, with the rest of %s.", technique.effect_name.c_str());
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

      ImGui::PopItemWidth();
      ImGui::Unindent();
      ImGui::Spacing();
   }

   ImGui::PopID();
}

void effect_list(effect_runtime *runtime, const FrameData &frame)
{
   MenuState &menu = state();

   if (frame.listed.empty()) {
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

   for (std::uint64_t id : frame.listed) {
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

      effect_row(runtime, *found, effects_drawn);
      shown++;
   }

   if (searching && shown == 0) {
      ImGui::TextDisabled("No effect in this preset matches the search.");
   }
}

void add_effect_popup(effect_runtime *runtime, const FrameData &frame)
{
   MenuState &menu = state();

   if (!ImGui::BeginPopup("##add_effect")) {
      return;
   }

   if (ImGui::IsWindowAppearing()) {
      menu.add_filter[0] = '\0';
      ImGui::SetKeyboardFocusHere();
   }

   search_input_box(menu.add_filter, static_cast<int>(sizeof(menu.add_filter)), 0.0f);

   std::vector<std::size_t> candidates;

   for (std::size_t position = 0; position < frame.techniques.size(); position++) {
      const TechniqueView &technique = frame.techniques[position];
      bool is_listed = std::find(frame.listed.begin(), frame.listed.end(), technique.handle.handle) != frame.listed.end();
      bool matches = matches_filter(technique.label, technique.effect_name, menu.add_filter);

      if (technique.listable && !is_listed && matches) {
         candidates.push_back(position);
      }
   }

   float list_height = ImGui::GetTextLineHeightWithSpacing() * kAddListRows;

   if (ImGui::BeginChild("##candidates", ImVec2(0.0f, list_height), ImGuiChildFlags_Borders)) {
      if (candidates.empty()) {
         ImGui::TextDisabled("No other effects match.");
      }

      ImGuiListClipper clipper;
      clipper.Begin(static_cast<int>(candidates.size()));

      while (clipper.Step()) {
         for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; row++) {
            const TechniqueView &technique = frame.techniques[candidates[static_cast<std::size_t>(row)]];

            ImGui::PushID(technique.name.c_str());

            if (ImGui::Selectable(technique.label.c_str(), false)) {
               runtime->set_technique_state(technique.handle, true);
               mark_preset_dirty();
               ImGui::CloseCurrentPopup();
            }

            ImGui::SameLine();
            ImGui::TextDisabled("%s", technique.effect_name.c_str());
            ImGui::PopID();
         }
      }
   }

   ImGui::EndChild();
   ImGui::EndPopup();
}

// The search box over the preset's effects and the button that adds another
// one. The list opens below the row, as wide as it.
void search_row(effect_runtime *runtime, const FrameData &frame)
{
   MenuState &menu = state();
   ImGuiStyle &style = ImGui::GetStyle();
   ImVec2 row_position = ImGui::GetCursorScreenPos();
   float row_width = ImGui::GetContentRegionAvail().x;
   float add_width = ImGui::CalcTextSize(MS_ICON_PLUS " Add effect").x + style.FramePadding.x * 2.0f;

   search_input_box(menu.search, static_cast<int>(sizeof(menu.search)), row_width - add_width - style.ItemSpacing.x);
   ImGui::SameLine();

   if (ImGui::Button(MS_ICON_PLUS " Add effect", ImVec2(add_width, 0.0f))) {
      ImGui::OpenPopup("##add_effect");
   }

   ImGui::SetItemTooltip("Turn on an effect this preset does not use.");

   float row_height = ImGui::GetFrameHeight();

   ImGui::SetNextWindowPos(ImVec2(row_position.x, row_position.y + row_height + style.ItemSpacing.y), ImGuiCond_Appearing,
                           ImVec2(0.0f, 0.0f));
   ImGui::SetNextWindowSize(ImVec2(row_width, 0.0f));
   add_effect_popup(runtime, frame);
}

bool performance_mode(effect_runtime *runtime)
{
   bool enabled = false;
   reshade::get_config_value(runtime, "GENERAL", "PerformanceMode", enabled);

   return enabled;
}

float switches_height()
{
   float rows = shell_switch_row_height(false) + shell_switch_row_height(true);
   float padding = ImGui::GetFontSize() * 0.55f * 2.0f;

   return rows + ImGui::GetStyle().ItemSpacing.y + padding + 2.0f;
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

void switches_card(effect_runtime *runtime)
{
   if (shell_card_begin("##switches", ImVec2(-FLT_MIN, switches_height()))) {
      bool effects_enabled = runtime->get_effects_state();

      if (shell_switch_row("##effects_on", "Effects on", "", &effects_enabled)) {
         runtime->set_effects_state(effects_enabled);
      }

      ImGui::SetItemTooltip("Turn every effect on or off.");

      // ReShade reads Performance Mode from its configuration when it loads
      // and when its own Reload button runs, which no add-on call triggers,
      // so the row shows the state and the page that changes it.
      bool performance = performance_mode(runtime);
      shell_switch_row("##performance_mode", "Performance mode", "Faster, values locked. Set in the advanced view", &performance,
                       false);
      ImGui::SetItemTooltip("Reloads every effect into a faster form that cannot be tweaked. Change it on ReShade's "
                            "Settings page in the advanced view; it applies after ReShade's Reload.");
   }

   shell_card_end();
}

// What the overlay process cannot offer on this path, said once rather than
// per effect: the add-on cannot see which effects read depth, since ReShade
// exposes a texture's annotations to add-ons but not its semantic.
void depth_card()
{
   std::string notice = depth_notice(state().depth);

   if (notice.empty()) {
      return;
   }

   if (shell_card_begin("##depth", ImVec2(-FLT_MIN, 0.0f))) {
      ImGui::PushTextWrapPos();
      ImGui::TextDisabled("%s", notice.c_str());
      ImGui::PopTextWrapPos();
   }

   shell_card_end();
   ImGui::Spacing();
}

void draw_home(effect_runtime *runtime, const FrameData &frame)
{
   depth_card();
   preset_row(runtime);
   search_row(runtime, frame);
   ImGui::Spacing();

   float bottom_height = switches_height() + ImGui::GetStyle().ItemSpacing.y;

   if (shell_card_begin("##effects", ImVec2(-FLT_MIN, -bottom_height))) {
      effect_list(runtime, frame);
   }

   shell_card_end();
   switches_card(runtime);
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

std::string config_key_label(effect_runtime *runtime, const char *key, const char *fallback)
{
   std::string stored = read_reshade_string([&](char *buffer, std::size_t *size) {
      return reshade::get_config_value(runtime, "INPUT", key, buffer, size);
   });
   KeyChord chord;

   if (!parse_key_chord(stored, chord)) {
      return fallback;
   }

   return key_chord_label(chord);
}

void key_line(const char *what, const std::string &key)
{
   float column = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x * kSettingsWidgetShare;

   ImGui::TextUnformatted(what);
   ImGui::SameLine(column);
   ImGui::TextDisabled("%s", key.c_str());
}

void controls_card(Prefs &prefs)
{
   if (shell_card_begin("##controls", ImVec2(-FLT_MIN, 0.0f))) {
      ImGui::TextUnformatted("Controls");
      ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * kSettingsWidgetShare - ImGui::GetStyle().ItemInnerSpacing.x);
      ImGui::SliderFloat("Size", &prefs.scale, kMinScale, kMaxScale, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
      ImGui::SetItemTooltip("Scales the text and controls of this window.");

      shell_switch_row("##drag_as_slider", "Show drag values as sliders", "Ranged number boxes become sliders with step buttons",
                       &prefs.drag_as_slider);
   }

   shell_card_end();
}

void keys_card(effect_runtime *runtime)
{
   if (shell_card_begin("##keys", ImVec2(-FLT_MIN, 0.0f))) {
      ImGui::TextUnformatted("Keys");
      key_line("Open and close this window", overlay_key_label(runtime));
      key_line("Overlay input on and off in game", "Ctrl+Home");
      key_line("Effects on and off", config_key_label(runtime, "KeyEffects", "Not set"));
      key_line("Reload effects", config_key_label(runtime, "KeyReload", "Not set"));
      key_line("Previous preset", config_key_label(runtime, "KeyPreviousPreset", "Not set"));
      key_line("Next preset", config_key_label(runtime, "KeyNextPreset", "Not set"));
      ImGui::Spacing();
      ImGui::PushTextWrapPos();
      ImGui::TextDisabled("Change ReShade's keys on its Settings page in the advanced view. While overlay input is off in game, "
                          "clicks reach Roblox.");
      ImGui::PopTextWrapPos();
   }

   shell_card_end();
}

void folders_card(effect_runtime *runtime)
{
   MenuState &menu = state();

   if (shell_card_begin("##folders", ImVec2(-FLT_MIN, 0.0f))) {
      ImGui::TextUnformatted("Folders");

      float width = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x * 2.0f) / 3.0f;

      if (ImGui::Button(MS_ICON_FOLDER " Kit", ImVec2(width, 0.0f))) {
         open_folder(menu.addon_directory);
      }

      ImGui::SetItemTooltip("The folder with overlay.exe, ReShade and this add-on.");
      ImGui::SameLine();

      if (ImGui::Button(MS_ICON_FOLDER " Presets", ImVec2(width, 0.0f))) {
         open_folder(fs::u8path(current_preset_path(runtime)).parent_path());
      }

      ImGui::SetItemTooltip("Where the current preset is kept.");
      ImGui::SameLine();

      if (ImGui::Button(MS_ICON_FOLDER " Logs", ImVec2(width, 0.0f))) {
         open_folder(menu.addon_directory / kLogsFolderName);
      }

      ImGui::SetItemTooltip("The injector's and overlay's logs. ReShade.log is in the kit folder.");
   }

   shell_card_end();
}

void draw_settings(effect_runtime *runtime)
{
   MenuState &menu = state();
   Prefs &prefs = menu.prefs;

   // The scopes rebuild from the preferences every frame, so `apply` needs
   // no step of its own; `save` is handled once the hand is off the control.
   shell_look_card(&prefs);
   ImGui::Spacing();
   controls_card(prefs);
   ImGui::Spacing();
   keys_card(runtime);
   ImGui::Spacing();
   folders_card(runtime);
   ImGui::Spacing();

   if (ImGui::Button(MS_ICON_UNDO " Reset this window's settings")) {
      prefs = Prefs();
   }
}

void draw_about()
{
   MenuState &menu = state();

   if (shell_card_begin("##about", ImVec2(-FLT_MIN, 0.0f))) {
      ImGui::PushTextWrapPos();
      ImGui::TextUnformatted("PrismShade for Windows");
      ImGui::TextDisabled("Build %s. ReShade add-on API %u.", kBuild, static_cast<unsigned>(RESHADE_API_VERSION));
      ImGui::Spacing();
      ImGui::TextUnformatted("The simple view lists the effects the current preset uses and the effects ReShade has loaded. "
                             "Switching, editing and presets go through the ReShade that loaded this add-on; its own pages "
                             "are the advanced view.");
      ImGui::Spacing();
      ImGui::TextUnformatted("Built on ReShade by Patrick Mours (BSD-3-Clause), Dear ImGui by Omar Cornut (MIT) and MinHook "
                             "by Tsuda Kageyu (BSD-2-Clause). Their licenses are beside the kit.");
      ImGui::Spacing();

      if (ImGui::Button(MS_ICON_FOLDER " Windows-prism-shade on GitHub")) {
         open_url(kWebsite);
      }

      ImGui::Spacing();
      ImGui::TextDisabled("Window settings: %s", menu.prefs_file.u8string().c_str());
      ImGui::PopTextWrapPos();
   }

   shell_card_end();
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

void draw_rail(effect_runtime *runtime, const FrameData &frame, float rail_width, bool compact)
{
   MenuState &menu = state();
   ImGuiStyle &style = ImGui::GetStyle();
   float font = ImGui::GetFontSize();
   ShellSurface surface = shell_current_surface();

   ImVec2 origin = ImGui::GetWindowPos();
   ImVec2 size = ImGui::GetWindowSize();
   ImDrawList *draw = ImGui::GetWindowDrawList();

   draw->AddRectFilled(origin, ImVec2(origin.x + rail_width, origin.y + size.y), ImGui::GetColorU32(surface.sidebar));
   draw->AddLine(ImVec2(origin.x + rail_width - 0.5f, origin.y), ImVec2(origin.x + rail_width - 0.5f, origin.y + size.y),
                 ImGui::GetColorU32(surface.border));

   ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(font * 0.6f, font * 0.8f));
   bool open = ImGui::BeginChild("##rail", ImVec2(rail_width, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding,
                                 ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
   ImGui::PopStyleVar();

   if (open) {
      ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(style.ItemSpacing.x, font * 0.25f));

      shell_brand(compact);
      ImGui::Dummy(ImVec2(0.0f, font * 0.8f));

      struct NavEntry {
         Page page;
         const char *id;
         const char *label;
         ShellIcon icon;
      };

      static const NavEntry kNav[] = {
         {Page::home, "##nav_home", "Home", ShellIcon::home},
         {Page::settings, "##nav_settings", "Settings", ShellIcon::settings},
         {Page::about, "##nav_about", "About", ShellIcon::about},
      };

      for (const NavEntry &entry : kNav) {
         bool selected = menu.page == entry.page;

         if (shell_nav_button(entry.id, entry.label, entry.icon, selected, compact)) {
            menu.page = entry.page;
         }

         if (compact) {
            ImGui::SetItemTooltip("%s", entry.label);
         }
      }

      float chip_height = font * (compact ? 2.3f : 3.0f);
      float foot_height = chip_height + ImGui::GetFrameHeight() + style.ItemSpacing.y * 2.0f;
      float gap = ImGui::GetContentRegionAvail().y - foot_height;

      if (gap > 0.0f) {
         ImGui::Dummy(ImVec2(0.0f, gap));
      }

      shell_status_chip(frame_status(runtime, frame), compact);

      if (ImGui::Button(compact ? "Adv." : "Advanced view", ImVec2(-FLT_MIN, 0.0f))) {
         show_advanced_view(runtime);
      }

      ImGui::SetItemTooltip("Show ReShade's full interface: every effect, the render order, preprocessor definitions, "
                            "and its Add-ons, Settings, Statistics and Log pages.");

      ImGui::PopStyleVar();
   }

   ImGui::EndChild();
}

void draw_page_header(Page page)
{
   if (page == Page::home) {
      shell_header("Home", "Your effect chain: switch effects on and change their settings.");
   } else if (page == Page::settings) {
      shell_header("Settings", "How this window looks and behaves.");
   } else {
      shell_header("About", "Version, credits and licenses.");
   }
}

void draw_content(effect_runtime *runtime, const FrameData &frame)
{
   MenuState &menu = state();
   float font = ImGui::GetFontSize();

   ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(font * 1.0f, font * 0.9f));
   bool open = ImGui::BeginChild("##content", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding,
                                 ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
   ImGui::PopStyleVar();

   if (open) {
      draw_page_header(menu.page);

      bool page_scrolls_itself = menu.page == Page::home;
      ImGuiWindowFlags page_flags = page_scrolls_itself ? ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                                                        : ImGuiWindowFlags_None;

      if (ImGui::BeginChild("##page", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None, page_flags)) {
         if (menu.page == Page::home) {
            draw_home(runtime, frame);
         } else if (menu.page == Page::settings) {
            draw_settings(runtime);
         } else {
            draw_about();
         }
      }

      ImGui::EndChild();
   }

   ImGui::EndChild();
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

// The window stays pinned to the left edge at full height; only its right
// edge moves, as ReShade's own dock does.
void draw_simple_window(effect_runtime *runtime)
{
   MenuState &menu = state();
   Prefs &prefs = menu.prefs;
   ImVec2 display = ImGui::GetIO().DisplaySize;
   float font = ImGui::GetFontSize();
   float default_width = std::max(display.x * kWindowShare, font * kWindowMinimumFonts);
   float width = prefs.width > 0.0f ? prefs.width : default_width;

   ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always, ImVec2(0.0f, 0.0f));
   ImGui::SetNextWindowSize(ImVec2(width, display.y), ImGuiCond_Appearing);
   ImGui::SetNextWindowSizeConstraints(ImVec2(kWindowMinimumWidth, display.y), ImVec2(display.x, display.y));

   ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse
      | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings
      | ImGuiWindowFlags_NoDocking;

   ImVec4 hidden = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);

   // The rail and content children bring their own padding; popups opened
   // inside keep the style's, so the push ends right after Begin.
   ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
   ImGui::PushStyleColor(ImGuiCol_ResizeGrip, hidden);
   ImGui::PushStyleColor(ImGuiCol_ResizeGripHovered, hidden);
   ImGui::PushStyleColor(ImGuiCol_ResizeGripActive, hidden);

   bool open = ImGui::Begin("PrismShade###prismshade_simple", nullptr, window_flags);

   ImGui::PopStyleColor(3);
   ImGui::PopStyleVar();

   if (open) {
      float drawn_width = ImGui::GetWindowWidth();
      bool resized = drawn_width != width && !ImGui::IsMouseDown(ImGuiMouseButton_Left);

      if (resized) {
         prefs.width = drawn_width;
      }

      FrameData frame = read_frame(runtime);
      bool compact = drawn_width < shell_compact_below();
      float rail_width = shell_rail_width(drawn_width);

      draw_rail(runtime, frame, rail_width, compact);
      ImGui::SameLine(0.0f, 0.0f);
      draw_content(runtime, frame);
   }

   ImGui::End();

   bool escape = ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::IsAnyItemActive();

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

void initialize(const fs::path &addon_directory)
{
   MenuState &menu = state();
   std::string depth = environment_value(kDepthVariable);
   menu.depth = depth_source(depth.empty() ? nullptr : depth.c_str());
   menu.addon_directory = addon_directory;
   menu.prefs_file = addon_directory / kPrefsFileName;
   load_prefs(menu.prefs_file, menu.prefs);
   menu.written_prefs = menu.prefs;
}

void shutdown()
{
   MenuState &menu = state();

   if (!same_prefs(menu.prefs, menu.written_prefs)) {
      save_prefs(menu.prefs_file, menu.prefs);
   }
}

void draw_overlay(effect_runtime *runtime)
{
   MenuState &menu = state();

   if (menu.simple_open) {
      bool scaled = menu.prefs.scale != 1.0f;

      if (scaled) {
         ImGui::PushFont(nullptr, ImGui::GetFontSize() * menu.prefs.scale);
      }

      {
         ThemeScope theme(menu.prefs);
         ShellStyleScope shell(menu.prefs);
         draw_simple_window(runtime);
      }

      if (scaled) {
         ImGui::PopFont();
      }
   }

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

   if (ImGui::Button("Open the simple view")) {
      show_simple_view(runtime);
   }

   ImGui::SameLine();
   ImGui::TextDisabled("%s opens it from the game once this is the chosen view.", overlay_key_label(runtime).c_str());
}

bool on_open_overlay(effect_runtime *, bool open, input_source)
{
   MenuState &menu = state();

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

}

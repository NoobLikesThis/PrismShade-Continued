#include "MSMenu.h"

#include <algorithm>
#include <cfloat>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "MSMenuIcons.h"
#include "MSMenuModel.h"
#include "MSMenuPrefs.h"
#include "MSReShadeWidgets.h"

namespace fs = std::filesystem;

using reshade::api::effect_runtime;
using reshade::api::effect_technique;
using reshade::api::effect_uniform_variable;

namespace prismshade::menu {

namespace {

constexpr float kAddListRows = 14.0f;
constexpr float kSettingsWidgetShare = 0.55f;
constexpr double kPresetSaveDelaySeconds = 1.0;
constexpr std::size_t kMaxComponents = 16;
constexpr const char *kPrefsFileName = "PrismShade.ini";
constexpr const char *kBuild = "2026-10-13-reshade-menu";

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
   fs::path prefs_file;
   EffectList list;
   std::vector<fs::path> preset_files;
   char add_filter[64] = "";
   bool preset_dirty = false;
   double preset_dirty_since = 0.0;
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

void preset_picker(effect_runtime *runtime)
{
   MenuState &menu = state();
   fs::path current = fs::u8path(current_preset_path(runtime));
   std::string name = current.empty() ? std::string("(no preset)") : current.stem().u8string();

   ImGui::SetNextItemWidth(-FLT_MIN);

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

void switch_row(effect_runtime *runtime)
{
   ImGuiStyle &style = ImGui::GetStyle();
   float row_end = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
   float save_width = ImGui::CalcTextSize(MS_ICON_FLOPPY " Save").x + style.FramePadding.x * 2.0f;

   bool effects_enabled = runtime->get_effects_state();

   if (ImGui::Checkbox("Effects on", &effects_enabled)) {
      runtime->set_effects_state(effects_enabled);
   }

   ImGui::SetItemTooltip("Turn every effect on or off.");
   ImGui::SameLine(row_end - save_width);

   if (ImGui::Button(MS_ICON_FLOPPY " Save")) {
      runtime->save_current_preset();
      state().preset_dirty = false;
   }

   ImGui::SetItemTooltip("Write the current effects and values to the preset file now. Changes also save on "
                         "their own a second after the last edit.");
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

void effect_list(effect_runtime *runtime, const std::vector<TechniqueView> &techniques,
                 const std::vector<std::uint64_t> &listed)
{
   if (listed.empty()) {
      EmptyState empty;
      empty.technique_count = techniques.size();
      empty.listed_count = 0;

      ImGui::PushTextWrapPos();
      ImGui::TextDisabled("%s", empty_notice(empty).c_str());
      ImGui::PopTextWrapPos();

      return;
   }

   std::vector<std::string> effects_drawn;

   for (std::uint64_t id : listed) {
      auto found = std::find_if(techniques.begin(), techniques.end(), [id](const TechniqueView &technique) {
         return technique.handle.handle == id;
      });

      if (found != techniques.end()) {
         effect_row(runtime, *found, effects_drawn);
      }
   }
}

void add_effect_popup(effect_runtime *runtime, const std::vector<TechniqueView> &techniques,
                      const std::vector<std::uint64_t> &listed)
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

   for (std::size_t position = 0; position < techniques.size(); position++) {
      const TechniqueView &technique = techniques[position];
      bool is_listed = std::find(listed.begin(), listed.end(), technique.handle.handle) != listed.end();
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
            const TechniqueView &technique = techniques[candidates[static_cast<std::size_t>(row)]];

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

void add_effect_button(effect_runtime *runtime, const std::vector<TechniqueView> &techniques,
                       const std::vector<std::uint64_t> &listed)
{
   ImVec2 button_position = ImGui::GetCursorScreenPos();
   float button_width = ImGui::GetContentRegionAvail().x;

   if (ImGui::Button(MS_ICON_PLUS " Add an effect", ImVec2(button_width, 0.0f))) {
      ImGui::OpenPopup("##add_effect");
   }

   // Opens upward from the button, which sits at the bottom of the window.
   ImGui::SetNextWindowPos(button_position, ImGuiCond_Appearing, ImVec2(0.0f, 1.0f));
   ImGui::SetNextWindowSize(ImVec2(button_width, 0.0f));
   add_effect_popup(runtime, techniques, listed);
}

void draw_home(effect_runtime *runtime)
{
   MenuState &menu = state();
   std::vector<TechniqueView> techniques = read_techniques(runtime);

   std::vector<TechniqueEntry> entries;
   entries.reserve(techniques.size());

   for (const TechniqueView &technique : techniques) {
      TechniqueEntry entry;
      entry.id = technique.handle.handle;
      entry.enabled = technique.enabled;
      entry.listable = technique.listable;
      entries.push_back(entry);
   }

   const std::vector<std::uint64_t> &listed = menu.list.update(current_preset_path(runtime), entries);

   preset_picker(runtime);
   switch_row(runtime);

   ImGui::Spacing();
   ImGui::SeparatorText("Effects in this preset");

   float bottom_height = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y;

   if (ImGui::BeginChild("##effects", ImVec2(0.0f, -bottom_height))) {
      effect_list(runtime, techniques, listed);
   }

   ImGui::EndChild();

   ImGui::Spacing();
   add_effect_button(runtime, techniques, listed);
}

void draw_settings(effect_runtime *runtime)
{
   MenuState &menu = state();
   Prefs &prefs = menu.prefs;

   ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * kSettingsWidgetShare);

   ImGui::SeparatorText("Appearance");
   ImGui::ColorEdit3("Accent", prefs.accent, ImGuiColorEditFlags_NoOptions);
   ImGui::SetItemTooltip("The color of switches, sliders and highlighted rows in this window.");
   ImGui::SliderFloat("Size", &prefs.scale, kMinScale, kMaxScale, "%.2fx");
   ImGui::SetItemTooltip("Scales the text and controls of this window. Ctrl+scroll in ReShade's own pages scales those.");

   ImGui::SeparatorText("Controls");
   ImGui::Checkbox("Show drag values as sliders", &prefs.drag_as_slider);
   ImGui::SetItemTooltip("Some effects mark ranged values as plain number boxes. This draws them as sliders with "
                         "step buttons when they have both limits.");

   ImGui::SeparatorText("Keys");
   ImGui::PushTextWrapPos();
   std::string keys_text = overlay_key_label(runtime) + " opens and closes this menu, as ReShade's overlay key; "
      "change it on ReShade's Settings page. In the game overlay, Ctrl+Home turns input for the overlay on "
      "and off; while it is off, clicks reach Roblox.";
   ImGui::TextUnformatted(keys_text.c_str());
   ImGui::PopTextWrapPos();

   ImGui::Spacing();

   if (ImGui::Button(MS_ICON_UNDO " Reset this window's settings")) {
      prefs = Prefs();
   }

   ImGui::PopItemWidth();
}

void draw_about()
{
   MenuState &menu = state();

   ImGui::PushTextWrapPos();
   ImGui::TextUnformatted("PrismShade for Windows");
   ImGui::TextDisabled("Build %s. ReShade add-on API %u.", kBuild, static_cast<unsigned>(RESHADE_API_VERSION));
   ImGui::Spacing();
   ImGui::TextUnformatted("This window lists the effects the current preset uses and the effects ReShade has "
                          "loaded. Switching, editing and presets go through the ReShade that loaded it; "
                          "ReShade's own pages stay beside it for everything else.");
   ImGui::Spacing();
   ImGui::TextDisabled("Window settings: %s", menu.prefs_file.u8string().c_str());
   ImGui::PopTextWrapPos();
}

// The macOS theme's accent alphas, applied to ReShade's style for this window
// only, so the accent is PrismShade's while ReShade's pages keep theirs.
int push_accent(const Prefs &prefs)
{
   auto accent = [&](float alpha) {
      return ImVec4(prefs.accent[0], prefs.accent[1], prefs.accent[2], alpha);
   };

   ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, accent(0.47f));
   ImGui::PushStyleColor(ImGuiCol_FrameBgActive, accent(0.59f));
   ImGui::PushStyleColor(ImGuiCol_CheckMark, accent(0.80f));
   ImGui::PushStyleColor(ImGuiCol_SliderGrab, accent(0.60f));
   ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, accent(1.00f));
   ImGui::PushStyleColor(ImGuiCol_Button, accent(0.40f));
   ImGui::PushStyleColor(ImGuiCol_ButtonHovered, accent(0.70f));
   ImGui::PushStyleColor(ImGuiCol_ButtonActive, accent(1.00f));
   ImGui::PushStyleColor(ImGuiCol_Header, accent(0.40f));
   ImGui::PushStyleColor(ImGuiCol_HeaderHovered, accent(0.70f));
   ImGui::PushStyleColor(ImGuiCol_HeaderActive, accent(1.00f));
   ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, accent(0.43f));

   return 12;
}

void save_prefs_if_changed()
{
   MenuState &menu = state();
   bool changed = std::memcmp(menu.prefs.accent, menu.written_prefs.accent, sizeof(menu.prefs.accent)) != 0
      || menu.prefs.scale != menu.written_prefs.scale
      || menu.prefs.drag_as_slider != menu.written_prefs.drag_as_slider;
   bool editing = ImGui::IsAnyItemActive();

   if (changed && !editing && save_prefs(menu.prefs_file, menu.prefs)) {
      menu.written_prefs = menu.prefs;
   }
}

}

void initialize(const fs::path &addon_directory)
{
   MenuState &menu = state();
   menu.prefs_file = addon_directory / kPrefsFileName;
   load_prefs(menu.prefs_file, menu.prefs);
   menu.written_prefs = menu.prefs;
}

void shutdown()
{
   MenuState &menu = state();
   bool changed = std::memcmp(&menu.prefs, &menu.written_prefs, sizeof(Prefs)) != 0;

   if (changed) {
      save_prefs(menu.prefs_file, menu.prefs);
   }
}

void draw(effect_runtime *runtime)
{
   MenuState &menu = state();
   bool scaled = menu.prefs.scale != 1.0f;

   if (scaled) {
      ImGui::PushFont(nullptr, ImGui::GetFontSize() * menu.prefs.scale);
   }

   int pushed_colors = push_accent(menu.prefs);

   if (ImGui::BeginTabBar("##prismshade_tabs")) {
      if (ImGui::BeginTabItem("Home")) {
         draw_home(runtime);
         ImGui::EndTabItem();
      }

      if (ImGui::BeginTabItem("Settings")) {
         draw_settings(runtime);
         ImGui::EndTabItem();
      }

      if (ImGui::BeginTabItem("About")) {
         draw_about();
         ImGui::EndTabItem();
      }

      ImGui::EndTabBar();
   }

   ImGui::PopStyleColor(pushed_colors);

   if (scaled) {
      ImGui::PopFont();
   }

   save_preset_when_settled(runtime);
   save_prefs_if_changed();
}

}

// Translated from ReShade source/imgui_widgets.cpp and source/runtime_gui.cpp
// by way of the macOS overlay's ui/widgets/MSReShadeWidgets.cpp.
// Copyright (C) 2014 Patrick Mours. SPDX-License-Identifier: BSD-3-Clause.
// See third_party/reshade-api/LICENSE.md.

#include "MSReShadeWidgets.h"
#include "MSMenuTheme.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <type_traits>
#include <vector>

#include "MSMenuIcons.h"
#include "MSMenuTheme.h"

namespace prismshade::menu {

const char *rendered_text_end(const char *label)
{
   const char *marker = std::strstr(label, "##");

   return marker != nullptr ? marker : label + std::strlen(label);
}

namespace {

void label_after_widget(const char *label)
{
   const char *end = rendered_text_end(label);
   bool has_visible_label = end != label;

   if (has_visible_label) {
      ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
      ImGui::PushTextWrapPos(0.0f);
      ImGui::TextUnformatted(label, end);
      ImGui::PopTextWrapPos();
   }
}

// ReShade's ui_items annotation lists entries separated by '\0'. A last entry
// without its terminator still counts, so a list written without the final
// "\0" loses nothing.
std::vector<std::string> split_items(std::string_view items)
{
   std::vector<std::string> entries;
   std::size_t offset = 0;

   while (offset < items.size()) {
      std::size_t next = items.find('\0', offset);

      if (next == std::string_view::npos) {
         next = items.size();
      }

      entries.emplace_back(items.substr(offset, next - offset));
      offset = next + 1;
   }

   return entries;
}

bool step_through_items(int count, int *value, float button_size, float button_spacing)
{
   bool changed = false;

   ImGui::BeginDisabled(count == 0);
   ImGui::SameLine(0.0f, button_spacing);

   if (material_button("<", ImVec2(button_size, 0.0f))) {
      *value = *value <= 0 ? count - 1 : *value - 1;
      changed = true;
   }

   ImGui::SameLine(0.0f, button_spacing);

   if (material_button(">", ImVec2(button_size, 0.0f))) {
      *value = *value >= count - 1 ? 0 : *value + 1;
      changed = true;
   }

   ImGui::EndDisabled();

   return changed;
}

bool select_from_items(const std::vector<std::string> &entries, int *value)
{
   bool changed = false;

   for (int index = 0; index < static_cast<int>(entries.size()); index++) {
      ImGui::PushID(index);

      bool selected = *value == index;

      if (ImGui::Selectable(entries[static_cast<std::size_t>(index)].c_str(), &selected)) {
         *value = index;
         changed = true;
      }

      if (selected) {
         ImGui::SetItemDefaultFocus();
      }

      ImGui::PopID();
   }

   return changed;
}

// One press of a ReShade step button: the value moved by the step and stopped
// at the limit it moves toward, unless Ctrl lets the step pass the limits.
// The step is taken in a wider type, so an unsigned value never wraps below
// zero and a signed one never overflows.
template <typename T>
T step_value(T value, T step, bool up, T minimum, T maximum, bool ignore_limits)
{
   using Wide = std::conditional_t<std::is_floating_point_v<T>, double, std::int64_t>;

   Wide moved = up ? Wide(value) + Wide(step) : Wide(value) - Wide(step);
   bool past_maximum = up && moved > Wide(maximum);
   bool past_minimum = !up && moved < Wide(minimum);

   if (!ignore_limits && past_maximum) {
      moved = Wide(maximum);
   }

   if (!ignore_limits && past_minimum) {
      moved = Wide(minimum);
   }

   moved = std::clamp(moved, Wide(std::numeric_limits<T>::lowest()), Wide(std::numeric_limits<T>::max()));

   return static_cast<T>(moved);
}

// ReShade's slider_with_buttons and drag_with_buttons: one widget per
// component, each with step buttons when the row is wide enough, otherwise a
// single pair of buttons stepping every component. Holding Ctrl lets the
// buttons step past the limits; holding Shift hides the per-component buttons.
template <typename T>
bool scalar_with_buttons(bool drag, const char *label, ImGuiDataType data_type, T *value, int components,
                         T step, T minimum, T maximum, const char *format)
{
   bool changed = false;

   float button_size = ImGui::GetFrameHeight();
   float button_spacing = ImGui::GetStyle().ItemInnerSpacing.x;
   float item_width = ImGui::CalcItemWidth();
   float item_width_with_buttons = item_width - static_cast<float>(components) * 2.0f * (button_spacing + button_size);

   bool with_buttons = item_width_with_buttons > 50.0f * static_cast<float>(components) && !ImGui::GetIO().KeyShift;
   bool shared_buttons = !with_buttons && item_width > 50.0f + 2.0f * (button_spacing + button_size);
   bool ignore_limits = ImGui::GetIO().KeyCtrl;

   float row_width = with_buttons ? item_width_with_buttons : item_width;

   if (shared_buttons) {
      row_width -= 2.0f * (button_spacing + button_size);
   }
   float component_width = std::max(1.0f, (row_width - button_spacing * static_cast<float>(components - 1))
                                             / static_cast<float>(components));

   auto step_down = [&](int component) {
      value[component] = step_value(value[component], step, false, minimum, maximum, ignore_limits);
   };

   auto step_up = [&](int component) {
      value[component] = step_value(value[component], step, true, minimum, maximum, ignore_limits);
   };

   ImGui::BeginGroup();
   ImGui::PushID(label);

   for (int component = 0; component < components; component++) {
      ImGui::PushID(component);

      if (component > 0) {
         ImGui::SameLine(0.0f, button_spacing);
      }

      ImGui::SetNextItemWidth(component_width);

      if (drag) {
         changed |= ImGui::DragScalar("##value", data_type, value + component, static_cast<float>(step), &minimum,
                                      &maximum, format);
      } else {
         // Keep ImGui's input, navigation and Ctrl-click editing, but place
         // the position marker in the lower padding, clear of the number.
         ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
         ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
         changed |= ImGui::SliderScalar("##value", data_type, value + component, &minimum, &maximum, format);
         ImGui::PopStyleColor(2);

         bool editing_text = ImGui::IsItemActive() && ImGui::GetIO().KeyCtrl;
         double range = static_cast<double>(maximum) - static_cast<double>(minimum);

         if (!editing_text && range > 0.0) {
            ImVec2 start = ImGui::GetItemRectMin();
            ImVec2 end = ImGui::GetItemRectMax();
            float inset = std::max(6.0f, ImGui::GetStyle().FrameRounding);
            float progress = static_cast<float>(std::clamp((static_cast<double>(value[component]) - static_cast<double>(minimum)) / range, 0.0, 1.0));
            float left = start.x + inset;
            float right = std::max(left, end.x - inset);
            float marker = left + (right - left) * progress;
            float y = end.y - 4.0f;
            ImDrawList *draw = ImGui::GetWindowDrawList();
            ImVec4 rail = palette().text;
            rail.w = 0.12f;
            draw->AddRectFilled(ImVec2(left, y - 1.0f), ImVec2(right, y + 1.0f), ImGui::GetColorU32(rail), 1.0f);
            draw->AddRectFilled(ImVec2(left, y - 1.0f), ImVec2(marker, y + 1.0f), ImGui::GetColorU32(palette().accent), 1.0f);
            draw->AddCircleFilled(ImVec2(marker, y), 2.5f, ImGui::GetColorU32(palette().accent));
         }
      }

      if (with_buttons) {
         ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
         ImGui::SameLine(0.0f, button_spacing);

         bool can_step_down = ignore_limits || value[component] > minimum;

         if (material_button("<", ImVec2(button_size, 0.0f)) && can_step_down) {
            step_down(component);
            changed = true;
         }

         ImGui::SameLine(0.0f, button_spacing);

         bool can_step_up = ignore_limits || value[component] < maximum;

         if (material_button(">", ImVec2(button_size, 0.0f)) && can_step_up) {
            step_up(component);
            changed = true;
         }

         ImGui::PopItemFlag();
      }

      ImGui::PopID();
   }

   if (shared_buttons) {
      ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
      ImGui::SameLine(0.0f, button_spacing);

      bool can_step_down = ignore_limits || value[0] > minimum;

      if (material_button("<", ImVec2(button_size, 0.0f)) && can_step_down) {
         for (int component = 0; component < components; component++) {
            step_down(component);
         }

         changed = true;
      }

      ImGui::SameLine(0.0f, button_spacing);

      bool can_step_up = ignore_limits || value[0] < maximum;

      if (material_button(">", ImVec2(button_size, 0.0f)) && can_step_up) {
         for (int component = 0; component < components; component++) {
            step_up(component);
         }

         changed = true;
      }

      ImGui::PopItemFlag();
   }

   ImGui::PopID();
   label_after_widget(label);
   ImGui::EndGroup();

   return changed;
}

bool typed_scalar_with_buttons(bool drag, const char *label, ImGuiDataType data_type, void *value, int components,
                               const void *step, const void *minimum, const void *maximum, const char *format)
{
   switch (data_type) {
      case ImGuiDataType_S32:
         return scalar_with_buttons<ImS32>(drag, label, data_type, static_cast<ImS32 *>(value), components,
                                           *static_cast<const ImS32 *>(step), *static_cast<const ImS32 *>(minimum),
                                           *static_cast<const ImS32 *>(maximum), format);
      case ImGuiDataType_U32:
         return scalar_with_buttons<ImU32>(drag, label, data_type, static_cast<ImU32 *>(value), components,
                                           *static_cast<const ImU32 *>(step), *static_cast<const ImU32 *>(minimum),
                                           *static_cast<const ImU32 *>(maximum), format);
      case ImGuiDataType_Float:
         return scalar_with_buttons<float>(drag, label, data_type, static_cast<float *>(value), components,
                                           *static_cast<const float *>(step), *static_cast<const float *>(minimum),
                                           *static_cast<const float *>(maximum), format);
      default:
         return false;
   }
}

}

bool search_input_box(char *filter, int filter_size, float width)
{
   bool changed = false;
   bool show_clear_button = filter[0] != '\0';

   if (width == 0.0f) {
      width = ImGui::GetContentRegionAvail().x;
   }

   float clear_width = show_clear_button ? ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.x : 0.0f;

   ImGui::SetNextItemWidth(width - clear_width);

   if (ImGui::InputTextWithHint("##filter", "Search " MS_ICON_SEARCH, filter, static_cast<std::size_t>(filter_size),
                                ImGuiInputTextFlags_AutoSelectAll)) {
      changed = true;
   }

   if (show_clear_button) {
      ImGui::SameLine();

      if (material_button(MS_ICON_CANCEL "##clear_filter", ImVec2(ImGui::GetFrameHeight(), 0.0f))) {
         filter[0] = '\0';
         changed = true;
      }
   }

   return changed;
}

bool popup_button(const char *label, float width)
{
   if (material_button(label, ImVec2(width, 0.0f))) {
      ImGui::OpenPopup(label);
   }

   return ImGui::BeginPopup(label);
}

bool confirm_button(const char *label, float width, const char *message)
{
   bool confirmed = false;

   if (!popup_button(label, width)) {
      return false;
   }

   ImGui::TextUnformatted(message);

   // The two buttons are SameLine apart, which leaves ItemSpacing between them.
   // Measuring with any other gap makes the row wider than the popup it is in
   // at some scales, and an auto-sizing popup then grows a pixel every frame.
   float button_width = std::floor((ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) / 2.0f);

   if (material_button(MS_ICON_OK " Yes", ImVec2(button_width, 0.0f))) {
      ImGui::CloseCurrentPopup();
      confirmed = true;
   }

   ImGui::SameLine();

   if (material_button(MS_ICON_CANCEL " No", ImVec2(button_width, 0.0f))) {
      ImGui::CloseCurrentPopup();
   }

   ImGui::EndPopup();

   return confirmed;
}

bool radio_list(const char *label, std::string_view items, int *value)
{
   bool changed = false;
   float item_width = ImGui::CalcItemWidth();
   std::vector<std::string> entries = split_items(items);

   ImGui::BeginGroup();

   for (std::size_t index = 0; index < entries.size(); index++) {
      changed |= ImGui::RadioButton(entries[index].c_str(), value, static_cast<int>(index));
   }

   if (rendered_text_end(label) != label) {
      ImGui::SameLine(item_width, ImGui::GetStyle().ItemInnerSpacing.x);
      ImGui::TextUnformatted(label, rendered_text_end(label));
   }

   ImGui::EndGroup();

   return changed;
}

bool checkbox_list(const char *label, std::string_view items, unsigned int *values, int components)
{
   if (items.empty()) {
      bool checked = values[0] != 0;
      bool changed = ImGui::Checkbox(label, &checked);

      if (changed) {
         values[0] = checked ? 1u : 0u;
      }

      return changed;
   }

   bool changed = false;
   float item_width = ImGui::CalcItemWidth();
   std::vector<std::string> entries = split_items(items);

   ImGui::BeginGroup();

   for (std::size_t index = 0; index < entries.size() && index < static_cast<std::size_t>(components); index++) {
      bool checked = values[index] != 0;

      if (ImGui::Checkbox(entries[index].c_str(), &checked)) {
         values[index] = checked ? 1u : 0u;
         changed = true;
      }
   }

   if (rendered_text_end(label) != label) {
      ImGui::SameLine(item_width, ImGui::GetStyle().ItemInnerSpacing.x);
      ImGui::TextUnformatted(label, rendered_text_end(label));
   }

   ImGui::EndGroup();

   return changed;
}

bool list_with_buttons(const char *label, std::string_view items, int *value)
{
   bool changed = false;

   float button_size = ImGui::GetFrameHeight();
   float button_spacing = ImGui::GetStyle().ItemInnerSpacing.x;
   float item_width = ImGui::CalcItemWidth() - 2.0f * (button_spacing + button_size);

   std::vector<std::string> entries = split_items(items);
   int count = static_cast<int>(entries.size());
   bool has_value = *value >= 0 && *value < count;

   ImGui::BeginGroup();
   ImGui::BeginGroup();
   ImGui::PushID(label);

   ImVec2 hover_position = ImGui::GetCursorScreenPos();
   hover_position.y += button_size;

   ImGui::SetNextItemWidth(item_width);

   if (ImGui::BeginCombo("##value", has_value ? entries[static_cast<std::size_t>(*value)].c_str() : nullptr,
                         ImGuiComboFlags_NoArrowButton)) {
      changed |= select_from_items(entries, value);
      ImGui::EndCombo();
   }

   changed |= step_through_items(count, value, button_size, button_spacing);

   ImGui::PopID();
   ImGui::EndGroup();

   bool is_hovered = ImGui::IsItemHovered();

   label_after_widget(label);
   ImGui::EndGroup();

   // ReShade shows the whole list under the widget while it is hovered.
   if (is_hovered) {
      const ImGuiStyle &style = ImGui::GetStyle();
      float list_height = (ImGui::GetFontSize() + style.ItemSpacing.y) * 8.0f - style.ItemSpacing.y
         + style.WindowPadding.y * 2.0f;

      ImGui::SetNextWindowPos(hover_position);
      ImGui::SetNextWindowSizeConstraints(ImVec2(item_width, 0.0f), ImVec2(FLT_MAX, list_height));
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(style.FramePadding.x, style.WindowPadding.y));
      ImGui::Begin("##spinner_items", nullptr,
                   ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove
                      | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings
                      | ImGuiWindowFlags_AlwaysAutoResize);
      ImGui::PopStyleVar();

      for (int index = 0; index < count; index++) {
         bool selected = *value == index;

         ImGui::Selectable(entries[static_cast<std::size_t>(index)].c_str(), selected);

         if (selected) {
            ImGui::SetScrollHereY();
         }
      }

      ImGui::End();
   }

   return changed;
}

bool combo_with_buttons(const char *label, std::string_view items, int *value)
{
   bool changed = false;

   float button_size = ImGui::GetFrameHeight();
   float button_spacing = ImGui::GetStyle().ItemInnerSpacing.x;
   float item_width = ImGui::CalcItemWidth() - 2.0f * (button_spacing + button_size);

   std::vector<std::string> entries = split_items(items);
   int count = static_cast<int>(entries.size());
   bool has_value = *value >= 0 && *value < count;

   ImGui::BeginGroup();
   ImGui::PushID(label);
   ImGui::SetNextItemWidth(item_width);

   // An inline list, not a combo popup.
   //
   // The overlay is click-through until the person turns editing on, and a popup is
   // its own window: it can open behind this one, or be dismissed by the click that
   // the game receives next. Opening the choices in place has neither problem, and
   // they close on the choice itself.
   const ImGuiID list = ImGui::GetID("##value");
   bool expanded = ImGui::GetStateStorage()->GetInt(list, 0) != 0;
   const char *current = has_value ? entries[static_cast<std::size_t>(*value)].c_str() : "Choose";
   if (ImGui::Button(current, ImVec2(item_width, 0.0f))) {
      expanded = !expanded;
      ImGui::GetStateStorage()->SetInt(list, expanded ? 1 : 0);
   }

   if (expanded) {
      const float list_height = ImGui::GetFrameHeightWithSpacing() * 6.0f;
      if (ImGui::BeginChild("##items", ImVec2(item_width, list_height), ImGuiChildFlags_Borders)) {
         for (int index = 0; index < count; ++index) {
            const bool selected_item = index == *value;
            if (ImGui::Selectable(entries[static_cast<std::size_t>(index)].c_str(), selected_item)) {
               *value = index;
               changed = true;
               ImGui::GetStateStorage()->SetInt(list, 0);
            }
         }
      }
      ImGui::EndChild();
   }

   changed |= step_through_items(count, value, button_size, button_spacing);

   ImGui::PopID();
   label_after_widget(label);
   ImGui::EndGroup();

   return changed;
}

bool combo_with_buttons(const char *label, bool *value)
{
   static const char kOffOn[] = "Off\0On\0";
   int current = *value ? 1 : 0;
   bool changed = combo_with_buttons(label, std::string_view(kOffOn, sizeof(kOffOn) - 1), &current);

   *value = current != 0;

   return changed;
}

bool slider_with_buttons(const char *label, ImGuiDataType data_type, void *value, int components,
                         const void *step, const void *minimum, const void *maximum, const char *format)
{
   return typed_scalar_with_buttons(false, label, data_type, value, components, step, minimum, maximum, format);
}

bool drag_with_buttons(const char *label, ImGuiDataType data_type, void *value, int components,
                       const void *step, const void *minimum, const void *maximum, const char *format)
{
   return typed_scalar_with_buttons(true, label, data_type, value, components, step, minimum, maximum, format);
}

bool slider_for_alpha_value(const char *label, float *value)
{
   float button_size = ImGui::GetFrameHeight();
   float button_spacing = ImGui::GetStyle().ItemInnerSpacing.x;

   ImGui::BeginGroup();
   ImGui::PushID(label);

   ImGui::SetNextItemWidth(ImGui::CalcItemWidth() - (button_spacing + button_size));
   bool changed = ImGui::SliderFloat("##value", value, 0.0f, 1.0f);

   ImGui::SameLine(0.0f, button_spacing);
   ImGui::ColorButton("##preview", ImVec4(1.0f, 1.0f, 1.0f, *value),
                      ImGuiColorEditFlags_NoOptions | ImGuiColorEditFlags_NoPicker);

   ImGui::PopID();
   label_after_widget(label);
   ImGui::EndGroup();

   return changed;
}

// ReShade centres a category label by padding it with spaces to the item width
// and keeps the widget id stable with "###" so the padding can change freely.
bool category_header(const char *label, const char *id, bool default_open)
{
   const char *label_end = rendered_text_end(label);
   float label_width = ImGui::CalcTextSize(label, label_end).x;
   float space_width = ImGui::CalcTextSize(" ").x;
   float padding_width = (ImGui::CalcItemWidth() - label_width - 45.0f) / 2.0f;

   int space_count = 0;

   for (float filled = 0.0f; filled < padding_width && space_count < 120; filled += space_width) {
      space_count += 1;
   }

   char padded[384];
   std::snprintf(padded, sizeof(padded), "%*s%.*s###%s", space_count, "", static_cast<int>(label_end - label), label, id);

   ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_NoTreePushOnOpen;

   if (default_open) {
      flags |= ImGuiTreeNodeFlags_DefaultOpen;
   }

   return ImGui::TreeNodeEx(padded, flags);
}

}

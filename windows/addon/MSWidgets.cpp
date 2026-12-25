// Widget helpers adapted from the macOS overlay's ui/widgets code.
// Copyright (C) 2014 Patrick Mours. SPDX-License-Identifier: BSD-3-Clause.
// See third_party/reshadefx/LICENSE.md.

#include "MSWidgets.h"
#include "MSMenuShell.h"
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

namespace prismshade::menu {

const char *rendered_text_end(const char *label)
{
   const char *marker = std::strstr(label, "##");

   return marker != nullptr ? marker : label + std::strlen(label);
}

namespace {

ImGuiID gDoubleClickEditId = 0;
bool gDoubleClickEditFocus = false;

ImVec4 alpha_color(const ImVec4 &c, float a)
{
   return ImVec4(c.x, c.y, c.z, a);
}

float scaled_rounding(float base_radius, const ShellSurface &surface, float limit)
{
   return std::clamp(base_radius * surface.rounding, 0.0f, limit);
}

// Left-aligned clipped parameter label matching Overlay Settings row alignment.
void draw_left_label(ImDrawList *draw, ImVec2 origin, float label_width, float frame_h, const char *label,
                     const char *end, bool window_hovered)
{
   if (end <= label || label_width <= 4.0f) {
      return;
   }

   const float font = ImGui::GetFontSize();
   const float right = origin.x + label_width - 8.0f * (font / 16.0f);
   const ShellSurface surface = shell_current_surface();
   const ImVec2 text_sz = ImGui::CalcTextSize(label, end);

   draw->PushClipRect(origin, ImVec2(std::max(origin.x + 2.0f, right), origin.y + frame_h), true);
   draw->AddText(ImVec2(origin.x, origin.y + (frame_h - text_sz.y) * 0.5f),
                 ImGui::GetColorU32(surface.text), label, end);
   draw->PopClipRect();

   if (text_sz.x > (right - origin.x) && window_hovered
       && ImGui::IsMouseHoveringRect(origin, ImVec2(right, origin.y + frame_h), true)) {
      ImGui::SetTooltip("%.*s", static_cast<int>(end - label), label);
   }
}

// Quiet compact ghost stepper chevron (< / >) that stays understated at rest
// and brightens smoothly on hover/focus without jarring box clutter.
bool ghost_step_button(const char *id, bool forward, float size, bool emphasize, bool enabled = true)
{
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   const float dp = ImGui::GetFontSize() / 16.0f;

   ImGui::BeginDisabled(!enabled);
   const bool pressed = ImGui::InvisibleButton(id, ImVec2(size, size), ImGuiButtonFlags_EnableNav) && enabled;
   const bool hovered = enabled && ImGui::IsItemHovered();
   const bool held = enabled && ImGui::IsItemActive();
   ImGui::EndDisabled();

   ImDrawList *draw = ImGui::GetWindowDrawList();
   const ShellSurface surface = shell_current_surface();
   const ImVec2 centre(origin.x + size * 0.5f, origin.y + size * 0.5f);
   const float r = size * 0.46f;

   if (hovered || held) {
      draw->AddCircleFilled(centre, r, ImGui::GetColorU32(held ? surface.pressed : surface.hover), 18);
   }

   const float rest_a = !enabled ? 0.16f : (emphasize ? 0.62f : 0.28f);
   const ImVec4 ink = hovered ? surface.text : alpha_color(surface.text_secondary, rest_a);
   const float hw = size * 0.14f;
   const float hh = size * 0.25f;
   const float dir = forward ? 1.0f : -1.0f;
   const float stroke = std::max(1.35f, 1.4f * dp);
   draw->AddLine(ImVec2(centre.x - hw * dir, centre.y - hh), ImVec2(centre.x + hw * dir, centre.y),
                 ImGui::GetColorU32(ink), stroke);
   draw->AddLine(ImVec2(centre.x + hw * dir, centre.y), ImVec2(centre.x - hw * dir, centre.y + hh),
                 ImGui::GetColorU32(ink), stroke);
   return pressed;
}

template <typename T>
void format_scalar(char *buf, std::size_t buf_size, T val, const char *format)
{
   const char *fmt = (format != nullptr && format[0] != '\0')
      ? format
      : (std::is_floating_point_v<T> ? "%.3f" : (std::is_signed_v<T> ? "%d" : "%u"));
   if constexpr (std::is_floating_point_v<T>) {
      std::snprintf(buf, buf_size, fmt, static_cast<double>(val));
   } else {
      std::snprintf(buf, buf_size, fmt, val);
   }
}

// The ui_items annotation lists entries separated by '\0'. A last entry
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

// One press of a step button: the value moved by the step and stopped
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

// Unified parameter row matching Overlay Settings:
// Single component: [Left-aligned label]  [Thin accent slider track + centered thumb]  [Editable value + subtle < >]
// Multi component:  [Left-aligned label]  [Compact component fields with double-click edit + subtle < >]
template <typename T>
bool scalar_with_buttons(bool drag, const char *label, ImGuiDataType data_type, T *value, int components,
                         T step, T minimum, T maximum, const char *format)
{
   bool changed = false;
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const float frame_h = ImGui::GetFrameHeight();
   const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
   const float row_w = std::max(ImGui::GetContentRegionAvail().x, font * 10.0f);
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   const char *label_end = rendered_text_end(label);
   const bool has_label = label_end > label;
   const bool ignore_limits = ImGui::GetIO().KeyCtrl;
   const ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();

   const bool window_hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
   const bool row_hovered = window_hovered
      && ImGui::IsMouseHoveringRect(origin, ImVec2(origin.x + row_w, origin.y + frame_h), true);

   const float label_share = components == 1 ? 0.42f : 0.36f;
   const float label_w = has_label ? std::clamp(row_w * label_share, font * 4.5f, row_w * 0.48f) : 0.0f;
   const float ctrl_x = origin.x + label_w;
   const float ctrl_w = std::max(font * 5.0f, row_w - label_w);

   auto step_down = [&](int component) {
      value[component] = step_value(value[component], step, false, minimum, maximum, ignore_limits);
   };
   auto step_up = [&](int component) {
      value[component] = step_value(value[component], step, true, minimum, maximum, ignore_limits);
   };

   ImGui::BeginGroup();
   ImGui::PushID(label);

   if (components == 1 && !drag) {
      // BLOWOUT Material 3 stacked full-width slider (matches Bass / Loudness / Output):
      // Row 1: [Left-aligned label]                       [subtle < > on hover] [Bold editable value]
      // Row 2: [Full-width 6px rounded tinted fill track + 13px round accent thumb]
      const float top_h = font * 1.24f;
      const float track_row_h = font * 1.18f;
      const float total_h = top_h + track_row_h;
      const bool block_hovered = window_hovered
         && ImGui::IsMouseHoveringRect(origin, ImVec2(origin.x + row_w, origin.y + total_h), true);

      const float step_sz = std::max(16.0f * dp, font * 1.05f);
      const float step_gap = 2.0f * dp;
      const float val_w = std::clamp(font * 3.8f, 52.0f * dp, row_w * 0.34f);
      const bool show_steps = !ImGui::GetIO().KeyShift && row_w >= (val_w + step_sz * 2.0f + step_gap + font * 5.0f);
      const float steps_total = show_steps ? (step_sz * 2.0f + step_gap + 6.0f * dp) : 0.0f;
      const float val_x = origin.x + row_w - val_w;
      const float top_label_w = std::max(font * 3.0f, row_w - val_w - steps_total - 8.0f * dp);

      const ImGuiID value_id = ImGui::GetID("##value");
      const bool editing = gDoubleClickEditId == value_id;

      // Subtle full-block hover wash.
      if (block_hovered) {
         draw->AddRectFilled(ImVec2(origin.x - 6.0f * dp, origin.y - 2.0f * dp),
                             ImVec2(origin.x + row_w + 6.0f * dp, origin.y + total_h + 2.0f * dp),
                             ImGui::GetColorU32(alpha_color(surface.text, surface.dark ? 0.032f : 0.038f)),
                             scaled_rounding(10.0f * dp, surface, 12.0f * dp));
      }

      // 1. Top-left parameter label.
      draw_left_label(draw, origin, top_label_w, top_h, label, label_end, window_hovered);

      // 2. Top-right editable tabular value (double-click to type exact number).
      const float top_mid = origin.y + top_h * 0.5f;
      ImGui::SetCursorScreenPos(ImVec2(val_x, origin.y));
      if (editing) {
         ImGui::SetNextItemWidth(val_w);
         ImGui::PushStyleColor(ImGuiCol_FrameBg, surface.field);
         ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(5.0f * dp, 2.0f * dp));
         if (gDoubleClickEditFocus) {
            ImGui::SetKeyboardFocusHere();
            gDoubleClickEditFocus = false;
         }
         const bool submitted = ImGui::InputScalar("##edit", data_type, value, nullptr, nullptr, format,
                                                   ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_EnterReturnsTrue);
         ImGui::PopStyleVar();
         ImGui::PopStyleColor();
         if (submitted || ImGui::IsItemDeactivatedAfterEdit()) {
            changed = true;
            gDoubleClickEditId = 0;
         } else if (ImGui::IsItemDeactivated() || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            gDoubleClickEditId = 0;
         }
      } else {
         ImGui::InvisibleButton("##val_hit", ImVec2(val_w, top_h));
         const bool val_hov = ImGui::IsItemHovered();
         if (val_hov && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            gDoubleClickEditId = value_id;
            gDoubleClickEditFocus = true;
         }
         if (val_hov) {
            const float chip_r = scaled_rounding(6.0f * dp, surface, top_h * 0.5f);
            draw->AddRectFilled(ImVec2(val_x, origin.y), ImVec2(val_x + val_w, origin.y + top_h),
                                ImGui::GetColorU32(surface.hover), chip_r);
            ImGui::SetTooltip("Double-click to type an exact value");
         }
         char readout[64]{};
         format_scalar(readout, sizeof(readout), value[0], format);
         const float val_px = font * 0.90f;
         const float tw = ImGui::GetFont()->CalcTextSizeA(val_px, FLT_MAX, 0.0f, readout).x;
         draw->PushClipRect(ImVec2(val_x + 2.0f, origin.y), ImVec2(val_x + val_w, origin.y + top_h), true);
         draw->AddText(ImGui::GetFont(), val_px,
                       ImVec2(val_x + val_w - tw - 2.0f * dp, top_mid - val_px * 0.52f),
                       ImGui::GetColorU32(val_hov || block_hovered ? surface.text : surface.text_secondary),
                       readout);
         draw->PopClipRect();
      }

      // 3. Subtle < > steppers tucked beside the value (brighten on hover).
      if (show_steps) {
         const float step_y = origin.y + (top_h - step_sz) * 0.5f;
         const float sx = val_x - (step_sz * 2.0f + step_gap + 4.0f * dp);
         const bool emphasize = block_hovered || editing;
         ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
         ImGui::SetCursorScreenPos(ImVec2(sx, step_y));
         if (ghost_step_button("##step_down", false, step_sz, emphasize, ignore_limits || value[0] > minimum)) {
            step_down(0);
            changed = true;
         }
         ImGui::SetCursorScreenPos(ImVec2(sx + step_sz + step_gap, step_y));
         if (ghost_step_button("##step_up", true, step_sz, emphasize, ignore_limits || value[0] < maximum)) {
            step_up(0);
            changed = true;
         }
         ImGui::PopItemFlag();
      }

      // 4. Bottom full-width BLOWOUT 6px filled slider track + 13px round thumb.
      const float track_y = origin.y + top_h;
      const float middle = track_y + track_row_h * 0.5f;
      ImGui::SetCursorScreenPos(ImVec2(origin.x, track_y));
      ImGui::SetNextItemWidth(row_w);
      ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
      ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
      ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
      ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
      ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
      ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
      ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, std::max(1.0f, (track_row_h - font) * 0.5f)));
      changed |= ImGui::SliderScalar("##value", data_type, value, &minimum, &maximum, "",
                                     ignore_limits ? ImGuiSliderFlags_None : ImGuiSliderFlags_AlwaysClamp);
      const bool slider_hot = ImGui::IsItemHovered() || ImGui::IsItemActive();
      const bool ctrl_editing = ImGui::IsItemActive() && ImGui::GetIO().KeyCtrl;
      if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
         gDoubleClickEditId = value_id;
         gDoubleClickEditFocus = true;
      }
      ImGui::PopStyleVar();
      ImGui::PopStyleColor(6);

      if (!ctrl_editing) {
         const float thumb_r = font * 0.39f;
         const float left = origin.x + thumb_r;
         const float right = std::max(left, origin.x + row_w - thumb_r);
         const double range = static_cast<double>(maximum) - static_cast<double>(minimum);
         const float progress = range > 0.0
            ? static_cast<float>(std::clamp((static_cast<double>(value[0]) - static_cast<double>(minimum)) / range, 0.0, 1.0))
            : 0.0f;
         const float marker = left + (right - left) * progress;
         const float track_h = std::max(5.0f, font * 0.34f);

         draw->AddRectFilled(ImVec2(left, middle - track_h * 0.5f), ImVec2(right, middle + track_h * 0.5f),
                             ImGui::GetColorU32(surface.dark ? surface.field : alpha_color(surface.outline, 0.30f)),
                             track_h * 0.5f);
         if (marker > left + 1.0f) {
            draw->AddRectFilled(ImVec2(left, middle - track_h * 0.5f), ImVec2(marker, middle + track_h * 0.5f),
                                ImGui::GetColorU32(surface.accent), track_h * 0.5f);
         }
         if (slider_hot) {
            draw->AddCircleFilled(ImVec2(marker, middle), thumb_r * 1.65f,
                                  ImGui::GetColorU32(alpha_color(surface.accent, 0.18f)));
         }
         draw->AddCircleFilled(ImVec2(marker, middle), thumb_r, ImGui::GetColorU32(surface.accent), 22);
      }

      ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y));
      ImGui::Dummy(ImVec2(row_w, total_h + 2.0f * dp));
   } else {
      // Subtle full-row hover tint + left label for drag / multi-component rows.
      if (row_hovered) {
         draw->AddRectFilled(ImVec2(origin.x - 4.0f * dp, origin.y),
                             ImVec2(origin.x + row_w + 4.0f * dp, origin.y + frame_h),
                             ImGui::GetColorU32(alpha_color(surface.text, surface.dark ? 0.032f : 0.038f)),
                             scaled_rounding(8.0f * dp, surface, frame_h * 0.5f));
      }
      draw_left_label(draw, origin, label_w, frame_h, label, label_end, window_hovered);

      // Drag mode or multi-component (float2/3/4, int2/3/4): left label + right recessed fields + subtle < >.
      const float step_sz = std::max(16.0f * dp, frame_h * 0.76f);
      const float step_gap = 2.0f * dp;
      const bool show_steps = !ImGui::GetIO().KeyShift && ctrl_w >= (step_sz * 2.0f + step_gap + 44.0f * dp * static_cast<float>(components));
      const float steps_total = show_steps ? (step_sz * 2.0f + step_gap + 4.0f * dp) : 0.0f;
      const float fields_w = std::max(font * 3.0f, ctrl_w - steps_total);
      const float comp_w = std::max(28.0f * dp, (fields_w - spacing * static_cast<float>(components - 1)) / static_cast<float>(components));
      const float box_r = scaled_rounding(8.0f * dp, surface, frame_h * 0.5f);

      for (int component = 0; component < components; component++) {
         ImGui::PushID(component);
         const float fx = ctrl_x + static_cast<float>(component) * (comp_w + spacing);
         ImGui::SetCursorScreenPos(ImVec2(fx, origin.y));
         ImGui::SetNextItemWidth(comp_w);

         const ImVec2 bmin(fx, origin.y);
         const ImVec2 bmax(fx + comp_w, origin.y + frame_h);
         shell_gradient_fill(draw, bmin, bmax, surface.recess, box_r, 0, false, 0.20f);
         draw->AddRect(bmin, bmax,
                       ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.08f) : alpha_color(surface.outline, 0.26f)),
                       box_r, 0, 1.0f);

         const ImGuiID value_id = ImGui::GetID("##value");
         if (gDoubleClickEditId == value_id) {
            ImGui::PushStyleColor(ImGuiCol_FrameBg, surface.field);
            if (gDoubleClickEditFocus) {
               ImGui::SetKeyboardFocusHere();
               gDoubleClickEditFocus = false;
            }
            const bool submitted = ImGui::InputScalar("##value", data_type, value + component, nullptr, nullptr, format,
                                                      ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::PopStyleColor();
            if (submitted || ImGui::IsItemDeactivatedAfterEdit()) {
               changed = true;
               gDoubleClickEditId = 0;
            } else if (ImGui::IsItemDeactivated() || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
               gDoubleClickEditId = 0;
            }
         } else if (drag) {
            ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
            ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(1.0f, 1.0f, 1.0f, 0.05f));
            ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(1.0f, 1.0f, 1.0f, 0.09f));
            changed |= ImGui::DragScalar("##value", data_type, value + component, static_cast<float>(step), &minimum,
                                         &maximum, format);
            ImGui::PopStyleColor(3);
            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
               gDoubleClickEditId = value_id;
               gDoubleClickEditFocus = true;
            }
         } else {
            ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
            ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(1.0f, 1.0f, 1.0f, 0.05f));
            ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(1.0f, 1.0f, 1.0f, 0.09f));
            ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
            ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
            changed |= ImGui::SliderScalar("##value", data_type, value + component, &minimum, &maximum, format);
            ImGui::PopStyleColor(5);
            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
               gDoubleClickEditId = value_id;
               gDoubleClickEditFocus = true;
            }
            const bool editing_text = ImGui::IsItemActive() && ImGui::GetIO().KeyCtrl;
            const double range = static_cast<double>(maximum) - static_cast<double>(minimum);
            if (!editing_text && range > 0.0) {
               const float progress = static_cast<float>(std::clamp((static_cast<double>(value[component]) - static_cast<double>(minimum)) / range, 0.0, 1.0));
               const float fill_x = bmin.x + comp_w * progress;
               if (fill_x > bmin.x + 2.0f) {
                  draw->PushClipRect(bmin, ImVec2(fill_x, bmax.y), true);
                  shell_gradient_accent(draw, bmin, bmax, surface.accent, box_r, 0, 0.16f);
                  draw->PopClipRect();
               }
            }
         }
         ImGui::PopID();
      }

      if (show_steps) {
         const float step_y = origin.y + (frame_h - step_sz) * 0.5f;
         const float sx = origin.x + row_w - (step_sz * 2.0f + step_gap);
         ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
         ImGui::SetCursorScreenPos(ImVec2(sx, step_y));
         if (ghost_step_button("##shared_down", false, step_sz, row_hovered, ignore_limits || value[0] > minimum)) {
            for (int component = 0; component < components; component++) step_down(component);
            changed = true;
         }
         ImGui::SetCursorScreenPos(ImVec2(sx + step_sz + step_gap, step_y));
         if (ghost_step_button("##shared_up", true, step_sz, row_hovered, ignore_limits || value[0] < maximum)) {
            for (int component = 0; component < components; component++) step_up(component);
            changed = true;
         }
         ImGui::PopItemFlag();
      }

      ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y));
      ImGui::Dummy(ImVec2(row_w, frame_h));
   }

   ImGui::PopID();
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
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;

   if (width == 0.0f) {
      width = ImGui::GetContentRegionAvail().x;
   }

   const float frame_h = ImGui::GetFrameHeight();
   const float clear_width = show_clear_button ? frame_h + ImGui::GetStyle().ItemSpacing.x : 0.0f;
   const float box_w = std::max(font * 4.0f, width - clear_width);
   const ImVec2 pad = ImGui::GetStyle().FramePadding;
   const ShellSurface surface = shell_current_surface();
   const float box_r = scaled_rounding(11.0f * dp, surface, frame_h * 0.5f);

   {
      const ImVec2 smin = ImGui::GetCursorScreenPos();
      shell_gradient_fill(ImGui::GetWindowDrawList(), smin, ImVec2(smin.x + box_w, smin.y + frame_h),
                          surface.recess, box_r, 0, false, 0.22f);
   }
   ImGui::SetNextItemWidth(box_w);
   ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, box_r);
   ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(font * 1.90f, pad.y));
   ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
   ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));

   if (ImGui::InputTextWithHint("##filter", "Search", filter, static_cast<std::size_t>(filter_size),
                                ImGuiInputTextFlags_AutoSelectAll)) {
      changed = true;
   }

   const ImVec2 rmin = ImGui::GetItemRectMin();
   const ImVec2 rmax = ImGui::GetItemRectMax();
   const bool active = ImGui::IsItemActive();

   ImGui::PopStyleColor();
   ImGui::PopStyleVar(3);

   const ImVec4 border_col = active
      ? alpha_color(surface.accent, 0.65f)
      : (surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.085f) : alpha_color(surface.outline, 0.26f));
   ImGui::GetWindowDrawList()->AddRect(rmin, rmax, ImGui::GetColorU32(border_col), box_r, 0, active ? 1.25f : 1.0f);

   // Minimal vector magnifying glass inside the left shoulder.
   {
      ImDrawList *draw = ImGui::GetWindowDrawList();
      const ImVec2 c(rmin.x + font * 0.95f, (rmin.y + rmax.y) * 0.5f - 0.5f * dp);
      const float r = font * 0.28f;
      const ImU32 ink = ImGui::GetColorU32(active ? palette().accent : palette().text_disabled);
      draw->AddCircle(c, r, ink, 16, std::max(1.3f, 1.4f * dp));
      draw->AddLine(ImVec2(c.x + r * 0.72f, c.y + r * 0.72f), ImVec2(c.x + r * 1.38f, c.y + r * 1.38f),
                    ink, std::max(1.4f, 1.5f * dp));
   }

   if (show_clear_button) {
      ImGui::SameLine();

      if (material_button(MS_ICON_CANCEL "##clear_filter", ImVec2(frame_h, 0.0f))) {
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
   const float font = ImGui::GetFontSize();
   const float frame_h = ImGui::GetFrameHeight();
   const float row_w = std::max(ImGui::GetContentRegionAvail().x, font * 10.0f);
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   const char *label_end = rendered_text_end(label);
   const bool has_label = label_end > label;
   const float label_w = has_label ? std::clamp(row_w * 0.42f, font * 4.5f, row_w * 0.48f) : 0.0f;
   std::vector<std::string> entries = split_items(items);

   ImGui::BeginGroup();
   ImGui::PushID(label);
   draw_left_label(ImGui::GetWindowDrawList(), origin, label_w, frame_h, label, label_end,
                   ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem));

   ImGui::SetCursorScreenPos(ImVec2(origin.x + label_w, origin.y));
   ImGui::BeginGroup();
   for (std::size_t index = 0; index < entries.size(); index++) {
      changed |= ImGui::RadioButton(entries[index].c_str(), value, static_cast<int>(index));
   }
   ImGui::EndGroup();
   ImGui::PopID();
   ImGui::EndGroup();

   return changed;
}

bool checkbox_list(const char *label, std::string_view items, unsigned int *values, int components)
{
   const char *label_end = rendered_text_end(label);
   if (items.empty()) {
      // Single boolean parameter -> clean Settings-style left label + right toggle switch.
      bool checked = values[0] != 0;
      const std::string visible(label, label_end);
      ImGui::BeginGroup();
      ImGui::PushID(label);
      const bool changed = shell_toggle_row("##bool", visible.c_str(), "", &checked);
      ImGui::PopID();
      ImGui::EndGroup();
      if (changed) {
         values[0] = checked ? 1u : 0u;
      }
      return changed;
   }

   bool changed = false;
   const float font = ImGui::GetFontSize();
   const float frame_h = ImGui::GetFrameHeight();
   const float row_w = std::max(ImGui::GetContentRegionAvail().x, font * 10.0f);
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   const bool has_label = label_end > label;
   const float label_w = has_label ? std::clamp(row_w * 0.42f, font * 4.5f, row_w * 0.48f) : 0.0f;
   std::vector<std::string> entries = split_items(items);

   ImGui::BeginGroup();
   ImGui::PushID(label);
   draw_left_label(ImGui::GetWindowDrawList(), origin, label_w, frame_h, label, label_end,
                   ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem));

   ImGui::SetCursorScreenPos(ImVec2(origin.x + label_w, origin.y));
   ImGui::BeginGroup();
   for (std::size_t index = 0; index < entries.size() && index < static_cast<std::size_t>(components); index++) {
      bool checked = values[index] != 0;
      ImGui::PushID(static_cast<int>(index));
      if (shell_check("##chk", entries[index].c_str(), &checked)) {
         values[index] = checked ? 1u : 0u;
         changed = true;
      }
      ImGui::PopID();
   }
   ImGui::EndGroup();
   ImGui::PopID();
   ImGui::EndGroup();

   return changed;
}

bool list_with_buttons(const char *label, std::string_view items, int *value)
{
   bool changed = false;
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const float frame_h = ImGui::GetFrameHeight();
   const float row_w = std::max(ImGui::GetContentRegionAvail().x, font * 10.0f);
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   const char *label_end = rendered_text_end(label);
   const bool has_label = label_end > label;
   const float label_w = has_label ? std::clamp(row_w * 0.42f, font * 4.5f, row_w * 0.48f) : 0.0f;
   const float ctrl_x = origin.x + label_w;
   const float ctrl_w = std::max(font * 5.0f, row_w - label_w);
   const float step_sz = std::max(16.0f * dp, frame_h * 0.76f);
   const float step_gap = 2.0f * dp;
   const float steps_total = step_sz * 2.0f + step_gap + 4.0f * dp;
   const float combo_w = std::max(font * 3.5f, ctrl_w - steps_total);
   const ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();

   const bool window_hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
   const bool row_hovered = window_hovered
      && ImGui::IsMouseHoveringRect(origin, ImVec2(origin.x + row_w, origin.y + frame_h), true);

   std::vector<std::string> entries = split_items(items);
   int count = static_cast<int>(entries.size());
   bool has_value = *value >= 0 && *value < count;

   ImGui::BeginGroup();
   ImGui::PushID(label);
   draw_left_label(draw, origin, label_w, frame_h, label, label_end, window_hovered);

   ImVec2 hover_position(ctrl_x, origin.y + frame_h);
   ImGui::SetCursorScreenPos(ImVec2(ctrl_x, origin.y));
   ImGui::SetNextItemWidth(combo_w);
   const float r = scaled_rounding(10.0f * dp, surface, frame_h * 0.5f);
   ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, r);
   ImGui::PushStyleColor(ImGuiCol_FrameBg, surface.recess);
   ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, surface.card_high);
   ImGui::PushStyleColor(ImGuiCol_FrameBgActive, surface.card_high);
   if (ImGui::BeginCombo("##value", has_value ? entries[static_cast<std::size_t>(*value)].c_str() : nullptr,
                         ImGuiComboFlags_NoArrowButton)) {
      changed |= select_from_items(entries, value);
      ImGui::EndCombo();
   }
   const bool is_hovered = ImGui::IsItemHovered();
   ImGui::PopStyleColor(3);
   ImGui::PopStyleVar();

   draw->AddRect(ImVec2(ctrl_x, origin.y), ImVec2(ctrl_x + combo_w, origin.y + frame_h),
                 ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, is_hovered ? 0.14f : 0.075f)
                                                 : alpha_color(surface.outline, 0.26f)),
                 r, 0, 1.0f);

   const float step_y = origin.y + (frame_h - step_sz) * 0.5f;
   const float sx = origin.x + row_w - (step_sz * 2.0f + step_gap);
   ImGui::SetCursorScreenPos(ImVec2(sx, step_y));
   if (ghost_step_button("##prev", false, step_sz, row_hovered, count > 0)) {
      *value = *value <= 0 ? count - 1 : *value - 1;
      changed = true;
   }
   ImGui::SetCursorScreenPos(ImVec2(sx + step_sz + step_gap, step_y));
   if (ghost_step_button("##next", true, step_sz, row_hovered, count > 0)) {
      *value = *value >= count - 1 ? 0 : *value + 1;
      changed = true;
   }

   ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y));
   ImGui::Dummy(ImVec2(row_w, frame_h));
   ImGui::PopID();
   ImGui::EndGroup();

   if (is_hovered) {
      const ImGuiStyle &style = ImGui::GetStyle();
      float list_height = (font + style.ItemSpacing.y) * 8.0f - style.ItemSpacing.y + style.WindowPadding.y * 2.0f;

      ImGui::SetNextWindowPos(hover_position);
      ImGui::SetNextWindowSizeConstraints(ImVec2(combo_w, 0.0f), ImVec2(FLT_MAX, list_height));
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
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const float frame_h = ImGui::GetFrameHeight();
   const float row_w = std::max(ImGui::GetContentRegionAvail().x, font * 10.0f);
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   const char *label_end = rendered_text_end(label);
   const bool has_label = label_end > label;
   const float label_w = has_label ? std::clamp(row_w * 0.42f, font * 4.5f, row_w * 0.48f) : 0.0f;
   const float ctrl_x = origin.x + label_w;
   const float ctrl_w = std::max(font * 5.0f, row_w - label_w);
   const float step_sz = std::max(16.0f * dp, frame_h * 0.76f);
   const float step_gap = 2.0f * dp;
   const float steps_total = step_sz * 2.0f + step_gap + 4.0f * dp;
   const float combo_w = std::max(font * 3.5f, ctrl_w - steps_total);
   const ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();

   const bool window_hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
   const bool row_hovered = window_hovered
      && ImGui::IsMouseHoveringRect(origin, ImVec2(origin.x + row_w, origin.y + frame_h), true);

   std::vector<std::string> entries = split_items(items);
   int count = static_cast<int>(entries.size());
   bool has_value = *value >= 0 && *value < count;

   ImGui::BeginGroup();
   ImGui::PushID(label);
   draw_left_label(draw, origin, label_w, frame_h, label, label_end, window_hovered);

   // Inline expandable selector matching shell_combo_row styling, safe inside
   // the click-through overlay without creating a detached popup window.
   const ImGuiID list_id = ImGui::GetID("##value");
   bool expanded = ImGui::GetStateStorage()->GetInt(list_id, 0) != 0;
   const char *current = has_value ? entries[static_cast<std::size_t>(*value)].c_str() : "Choose";

   ImGui::SetCursorScreenPos(ImVec2(ctrl_x, origin.y));
   const bool pressed = ImGui::InvisibleButton("##combo_btn", ImVec2(combo_w, frame_h), ImGuiButtonFlags_EnableNav);
   const bool hovered = ImGui::IsItemHovered();
   if (pressed) {
      expanded = !expanded;
      ImGui::GetStateStorage()->SetInt(list_id, expanded ? 1 : 0);
   }

   const ImVec2 bmin(ctrl_x, origin.y);
   const ImVec2 bmax(ctrl_x + combo_w, origin.y + frame_h);
   const float r = scaled_rounding(10.0f * dp, surface, frame_h * 0.5f);
   shell_gradient_fill(draw, bmin, bmax, hovered || expanded ? surface.card_high : surface.recess, r, 0, false, 0.20f);
   draw->AddRect(bmin, bmax,
                 ImGui::GetColorU32(expanded ? alpha_color(surface.accent, 0.55f)
                                             : (surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, hovered ? 0.14f : 0.08f)
                                                             : alpha_color(surface.outline, 0.26f))),
                 r, 0, 1.0f);

   const float text_x = bmin.x + 10.0f * dp;
   const float text_right = bmax.x - 22.0f * dp;
   const float inner_w = std::max(0.0f, text_right - text_x);
   const float current_w = ImGui::CalcTextSize(current).x;
   const float tx = text_x + std::max(0.0f, (inner_w - current_w) * 0.5f);
   draw->PushClipRect(ImVec2(text_x, bmin.y), ImVec2(std::max(text_x + 4.0f, text_right), bmax.y), true);
   draw->AddText(ImVec2(tx, bmin.y + (frame_h - font) * 0.5f), ImGui::GetColorU32(surface.text), current);
   draw->PopClipRect();

   // Small vector dropdown chevron.
   {
      const ImVec2 cc(bmax.x - 12.0f * dp, (bmin.y + bmax.y) * 0.5f);
      const float cr = font * 0.19f;
      const ImU32 cink = ImGui::GetColorU32(hovered || expanded ? surface.text : surface.text_secondary);
      const float flip = expanded ? -1.0f : 1.0f;
      const ImVec2 pts[3] = {ImVec2(cc.x - cr * 1.15f, cc.y - cr * 0.45f * flip),
                             ImVec2(cc.x, cc.y + cr * 0.60f * flip),
                             ImVec2(cc.x + cr * 1.15f, cc.y - cr * 0.45f * flip)};
      draw->AddPolyline(pts, 3, cink, ImDrawFlags_None, std::max(1.35f, 1.4f * dp));
   }

   const float step_y = origin.y + (frame_h - step_sz) * 0.5f;
   const float sx = origin.x + row_w - (step_sz * 2.0f + step_gap);
   ImGui::SetCursorScreenPos(ImVec2(sx, step_y));
   if (ghost_step_button("##prev", false, step_sz, row_hovered, count > 0)) {
      *value = *value <= 0 ? count - 1 : *value - 1;
      changed = true;
   }
   ImGui::SetCursorScreenPos(ImVec2(sx + step_sz + step_gap, step_y));
   if (ghost_step_button("##next", true, step_sz, row_hovered, count > 0)) {
      *value = *value >= count - 1 ? 0 : *value + 1;
      changed = true;
   }

   if (expanded) {
      const float rows_to_show = static_cast<float>(std::min(count, 6));
      const float list_height = std::max(frame_h, ImGui::GetFrameHeightWithSpacing() * rows_to_show + 8.0f * dp);
      ImGui::SetCursorScreenPos(ImVec2(ctrl_x, origin.y + frame_h + 3.0f * dp));
      ImGui::PushStyleColor(ImGuiCol_ChildBg, surface.card_high);
      ImGui::PushStyleColor(ImGuiCol_Border, surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.10f) : alpha_color(surface.outline, 0.28f));
      ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, scaled_rounding(10.0f * dp, surface, 14.0f * dp));
      if (ImGui::BeginChild("##items", ImVec2(combo_w, list_height), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding)) {
         for (int index = 0; index < count; ++index) {
            const bool selected_item = index == *value;
            if (ImGui::Selectable(entries[static_cast<std::size_t>(index)].c_str(), selected_item)) {
               *value = index;
               changed = true;
               ImGui::GetStateStorage()->SetInt(list_id, 0);
            }
         }
      }
      ImGui::EndChild();
      ImGui::PopStyleVar();
      ImGui::PopStyleColor(2);
   } else {
      ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y));
      ImGui::Dummy(ImVec2(row_w, frame_h));
   }

   ImGui::PopID();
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
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const float frame_h = ImGui::GetFrameHeight();
   const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
   const float row_w = std::max(ImGui::GetContentRegionAvail().x, font * 10.0f);
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   const char *label_end = rendered_text_end(label);
   const bool has_label = label_end > label;
   const float label_w = has_label ? std::clamp(row_w * 0.42f, font * 4.5f, row_w * 0.48f) : 0.0f;
   const float ctrl_x = origin.x + label_w;
   const float ctrl_w = std::max(font * 5.0f, row_w - label_w);
   const float preview_sz = std::max(16.0f * dp, frame_h * 0.78f);
   const float val_w = font * 2.8f;
   const float track_w = std::max(font * 2.5f, ctrl_w - preview_sz - val_w - spacing * 2.0f);
   const float middle = origin.y + frame_h * 0.5f;
   const ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();

   ImGui::BeginGroup();
   ImGui::PushID(label);
   draw_left_label(draw, origin, label_w, frame_h, label, label_end,
                   ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem));

   ImGui::SetCursorScreenPos(ImVec2(ctrl_x, origin.y));
   ImGui::SetNextItemWidth(track_w);
   ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   const bool changed = ImGui::SliderFloat("##value", value, 0.0f, 1.0f, "", ImGuiSliderFlags_AlwaysClamp);
   const bool hot = ImGui::IsItemHovered() || ImGui::IsItemActive();
   ImGui::PopStyleColor(6);

   const float left = ctrl_x + 6.0f * dp;
   const float right = std::max(left, ctrl_x + track_w - 6.0f * dp);
   const float marker = left + (right - left) * std::clamp(*value, 0.0f, 1.0f);
   const float track_h = std::max(3.0f, font * 0.21f);
   draw->AddRectFilled(ImVec2(left, middle - track_h * 0.5f), ImVec2(right, middle + track_h * 0.5f),
                       ImGui::GetColorU32(alpha_color(surface.text, surface.dark ? 0.14f : 0.12f)), track_h * 0.5f);
   shell_gradient_accent(draw, ImVec2(left, middle - track_h * 0.5f), ImVec2(marker, middle + track_h * 0.5f),
                         surface.accent, track_h * 0.5f);
   if (hot) {
      draw->AddCircleFilled(ImVec2(marker, middle), font * 0.52f, ImGui::GetColorU32(alpha_color(surface.accent, 0.16f)));
   }
   shell_gradient_circle(draw, ImVec2(marker, middle), font * 0.30f, surface.accent, 18, 0.24f);

   char buf[32]{};
   std::snprintf(buf, sizeof(buf), "%.2f", *value);
   const float val_px = font * 0.90f;
   const float tw = ImGui::GetFont()->CalcTextSizeA(val_px, FLT_MAX, 0.0f, buf).x;
   const float vx = ctrl_x + track_w + spacing;
   draw->AddText(ImGui::GetFont(), val_px, ImVec2(vx + val_w - tw, middle - val_px * 0.52f),
                 ImGui::GetColorU32(surface.text_secondary), buf);

   const ImVec2 pc(origin.x + row_w - preview_sz * 0.5f, middle);
   draw->AddCircleFilled(pc, preview_sz * 0.45f, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, std::clamp(*value, 0.0f, 1.0f))), 18);
   draw->AddCircle(pc, preview_sz * 0.45f, ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.24f) : alpha_color(surface.outline, 0.45f)), 18, 1.0f);

   ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y));
   ImGui::Dummy(ImVec2(row_w, frame_h));
   ImGui::PopID();
   ImGui::EndGroup();

   return changed;
}

// Centered collapsible section header (chevron + bold title centered together
// whenever they fit, smoothly falling back to left-aligned when wider).
bool category_header(const char *label, const char *id, bool default_open)
{
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const float width = std::max(ImGui::GetContentRegionAvail().x, font * 6.0f);
   const float height = font * 1.72f;
   const char *label_end = rendered_text_end(label);
   const ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();

   ImGui::Dummy(ImVec2(0.0f, 2.0f * dp));
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   const ImVec2 end(origin.x + width, origin.y + height);

   // Top hairline divider separates parameter groups cleanly.
   draw->AddLine(ImVec2(origin.x, origin.y + 0.5f), ImVec2(end.x, origin.y + 0.5f),
                 ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.065f) : alpha_color(surface.outline, 0.22f)),
                 1.0f);

   // Use `id` directly as the button ID so BeginPopupContextItem(id) attaches cleanly.
   const ImGuiID state_id = ImGui::GetID(id);
   bool open = ImGui::GetStateStorage()->GetInt(state_id, default_open ? 1 : 0) != 0;

   if (ImGui::InvisibleButton(id, ImVec2(width, height), ImGuiButtonFlags_EnableNav)) {
      open = !open;
      ImGui::GetStateStorage()->SetInt(state_id, open ? 1 : 0);
   }
   const bool hovered = ImGui::IsItemHovered();
   const bool held = ImGui::IsItemActive();

   if (hovered || held) {
      draw->AddRectFilled(ImVec2(origin.x, origin.y + 2.0f * dp), end,
                          ImGui::GetColorU32(held ? surface.pressed : surface.hover),
                          scaled_rounding(8.0f * dp, surface, height * 0.5f));
   }

   // Left-aligned chevron + restrained accent category title (BLOWOUT Material 3 style).
   const float pad_x = 6.0f * dp;
   const float title_px = font * 0.88f;
   const float cr = font * 0.21f;
   const float ch_span = cr * 2.2f;
   const float ch_gap = 7.0f * dp;
   const float start_x = origin.x + pad_x;

   const float cy = origin.y + height * 0.5f + 1.0f * dp;
   const ImVec2 ch(start_x + cr * 1.1f, cy);
   const ImU32 ch_col = ImGui::GetColorU32(open ? surface.accent : surface.text_secondary);
   const float stroke = std::max(1.4f, 1.45f * dp);
   if (open) {
      const ImVec2 pts[3] = {ImVec2(ch.x - cr * 1.1f, ch.y - cr * 0.45f),
                             ImVec2(ch.x, ch.y + cr * 0.65f),
                             ImVec2(ch.x + cr * 1.1f, ch.y - cr * 0.45f)};
      draw->AddPolyline(pts, 3, ch_col, ImDrawFlags_None, stroke);
   } else {
      const ImVec2 pts[3] = {ImVec2(ch.x - cr * 0.45f, ch.y - cr * 1.1f),
                             ImVec2(ch.x + cr * 0.65f, ch.y),
                             ImVec2(ch.x - cr * 0.45f, ch.y + cr * 1.1f)};
      draw->AddPolyline(pts, 3, ch_col, ImDrawFlags_None, stroke);
   }

   const float tx = start_x + ch_span + ch_gap;
   const ImU32 title_col = ImGui::GetColorU32(open ? surface.accent : (hovered ? surface.text : surface.text_secondary));
   draw->PushClipRect(ImVec2(tx, origin.y), ImVec2(end.x - pad_x, end.y), true);
   draw->AddText(shell_bold_font(), title_px, ImVec2(tx, cy - title_px * 0.52f), title_col, label, label_end);
   draw->PopClipRect();

   return open;
}

}

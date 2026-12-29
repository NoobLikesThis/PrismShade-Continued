#pragma once

#include <string>
#include <string_view>

#include "MSMenuImGui.h"

// Translations of PrismShade's overlay widgets (source/imgui_widgets.cpp), as the
// macOS overlay carries them, so PrismShade controls look and behave like
// PrismShade's inside PrismShade's own overlay. Only public ImGui calls are used:
// the add-on reaches ImGui through PrismShade's function table, which exports no
// internals.
namespace prismshade::menu {

// Search box with a clear button while it holds text. Returns true on change.
bool search_input_box(char *filter, int filter_size, float width);

// Button that opens a popup. Returns true while the popup is open; call
// ImGui::EndPopup when it does.
bool popup_button(const char *label, float width);

// Button that asks for confirmation. Returns true once Yes is pressed.
bool confirm_button(const char *label, float width, const char *message);

// The widgets PrismShade's variable editor draws for uniforms. `items` is a
// ui_items annotation: entries separated by '\0'. Scalar widgets take
// ImGuiDataType_S32, U32 or Float and one widget per component.
bool radio_list(const char *label, std::string_view items, int *value);
bool checkbox_list(const char *label, std::string_view items, unsigned int *values, int components);
bool list_with_buttons(const char *label, std::string_view items, int *value);
bool combo_with_buttons(const char *label, std::string_view items, int *value);
bool combo_with_buttons(const char *label, bool *value);
bool slider_with_buttons(const char *label, ImGuiDataType data_type, void *value, int components,
                         const void *step, const void *minimum, const void *maximum, const char *format);
bool drag_with_buttons(const char *label, ImGuiDataType data_type, void *value, int components,
                       const void *step, const void *minimum, const void *maximum, const char *format);
bool slider_for_alpha_value(const char *label, float *value);

// PrismShade's ui_category header: a left-aligned collapsible section header
// with a vector chevron beside the title. `id` keeps the widget id stable.
bool category_header(const char *label, const char *id, bool default_open);

// The end of the visible part of a label: before "##" when it has one.
const char *rendered_text_end(const char *label);

}

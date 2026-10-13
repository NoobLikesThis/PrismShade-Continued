#include "MSMenuModel.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <system_error>

namespace prismshade::menu {

const std::vector<std::uint64_t> &EffectList::update(const std::string &preset,
                                                     const std::vector<TechniqueEntry> &techniques)
{
   if (preset != preset_) {
      preset_ = preset;
      used_.clear();
   }

   for (const TechniqueEntry &technique : techniques) {
      bool already_used = std::find(used_.begin(), used_.end(), technique.id) != used_.end();
      bool newly_used = technique.listable && technique.enabled && !already_used;

      if (newly_used) {
         used_.push_back(technique.id);
      }
   }

   shown_.clear();

   for (const TechniqueEntry &technique : techniques) {
      bool is_used = std::find(used_.begin(), used_.end(), technique.id) != used_.end();

      if (technique.listable && is_used) {
         shown_.push_back(technique.id);
      }
   }

   return shown_;
}

std::string empty_notice(const EmptyState &state)
{
   if (state.listed_count > 0) {
      return "";
   }

   if (state.technique_count == 0) {
      return "ReShade found no effects. Put .fx files in its effect search paths (Settings in ReShade's own "
             "menu), then reload effects there.";
   }

   return "This preset turns no effects on. Add one below, from the " + std::to_string(state.technique_count)
      + " effects ReShade loaded.";
}

std::string escaped_units(std::string_view units)
{
   std::string escaped;
   escaped.reserve(units.size());

   for (char character : units) {
      if (character == '%') {
         escaped += '%';
      }

      escaped += character;
   }

   return escaped;
}

std::string float_format(float step, std::string_view units)
{
   std::string format = "%.0f";

   for (float scale = 1.0f; scale * step < 1.0f && format[2] < '9'; scale *= 10.0f) {
      format[2]++;
   }

   return format + escaped_units(units);
}

namespace {

// Effects such as qUINT mark ranged values "drag", which ReShade draws as a
// number box without a slider bar. With the preference on, a drag with both
// limits is drawn as ReShade's slider with step buttons instead.
bool drag_shows_as_slider(const UniformAnnotations &annotations, bool drag_as_slider)
{
   bool is_drag = annotations.ui_type == "drag";
   bool has_range = annotations.has_min && annotations.has_max;

   return is_drag && has_range && drag_as_slider;
}

WidgetPlan plan_bool(const UniformAnnotations &annotations, WidgetPlan plan)
{
   if (annotations.ui_type == "button") {
      plan.kind = WidgetKind::button;
   } else if (annotations.ui_type == "combo") {
      plan.kind = WidgetKind::bool_combo;
   } else {
      plan.kind = WidgetKind::checkbox_list;
   }

   return plan;
}

WidgetPlan plan_integer(BaseType type, const UniformAnnotations &annotations, bool drag_as_slider, WidgetPlan plan)
{
   bool is_slider = annotations.ui_type == "slider" || drag_shows_as_slider(annotations, drag_as_slider);
   bool is_signed = type == BaseType::signed_integer;

   plan.min_int = annotations.has_min ? annotations.min_int : (is_slider ? 0 : std::numeric_limits<std::int32_t>::min());
   plan.max_int = annotations.has_max ? annotations.max_int : (is_slider ? 1 : std::numeric_limits<std::int32_t>::max());
   plan.step_int = annotations.has_step ? annotations.step_int : 1;
   plan.min_uint = annotations.has_min ? annotations.min_uint : 0u;
   plan.max_uint = annotations.has_max ? annotations.max_uint : (is_slider ? 1u : std::numeric_limits<std::uint32_t>::max());
   plan.step_uint = annotations.has_step ? annotations.step_uint : 1u;
   plan.format = std::string(is_signed ? "%d" : "%u") + escaped_units(annotations.ui_units);

   bool is_matrix = plan.columns > 1;

   if (is_slider) {
      plan.kind = WidgetKind::slider;
   } else if (annotations.ui_type == "drag") {
      bool without_step = !annotations.has_step || (is_signed ? annotations.step_int == 0 : annotations.step_uint == 0u);
      plan.kind = without_step ? WidgetKind::drag_without_step : WidgetKind::drag;
   } else if (annotations.ui_type == "list") {
      plan.kind = WidgetKind::list;
   } else if (annotations.ui_type == "combo") {
      plan.kind = WidgetKind::combo;
   } else if (annotations.ui_type == "radio") {
      plan.kind = WidgetKind::radio;
   } else if (is_matrix) {
      plan.kind = WidgetKind::matrix_input;
   } else {
      plan.kind = WidgetKind::input;
   }

   return plan;
}

WidgetPlan plan_float(const UniformAnnotations &annotations, bool drag_as_slider, WidgetPlan plan)
{
   bool is_slider = annotations.ui_type == "slider" || drag_shows_as_slider(annotations, drag_as_slider);

   plan.min_float = annotations.has_min ? annotations.min_float
                                        : (is_slider ? 0.0f : std::numeric_limits<float>::lowest());
   plan.max_float = annotations.has_max ? annotations.max_float
                                        : (is_slider ? 1.0f : std::numeric_limits<float>::max());
   plan.step_float = annotations.has_step ? annotations.step_float : 0.001f;
   plan.format = float_format(plan.step_float, annotations.ui_units);

   bool is_color = annotations.ui_type == "color";
   bool is_matrix = plan.columns > 1;

   if (is_slider) {
      plan.kind = WidgetKind::slider;
   } else if (annotations.ui_type == "drag") {
      bool without_step = !annotations.has_step || annotations.step_float == 0.0f;
      plan.kind = without_step ? WidgetKind::drag_without_step : WidgetKind::drag;
   } else if (is_color && plan.rows == 1) {
      plan.kind = WidgetKind::color_alpha;
   } else if (is_color && plan.rows == 3) {
      plan.kind = WidgetKind::color_rgb;
   } else if (is_color && plan.rows == 4) {
      plan.kind = WidgetKind::color_rgba;
   } else if (is_matrix) {
      plan.kind = WidgetKind::matrix_input;
   } else {
      plan.kind = WidgetKind::input;
   }

   return plan;
}

}

WidgetPlan plan_widget(BaseType type, unsigned rows, unsigned columns, const std::string &name,
                       const UniformAnnotations &annotations, bool drag_as_slider)
{
   WidgetPlan plan;
   plan.label = annotations.ui_label.empty() ? name : annotations.ui_label;
   plan.rows = static_cast<int>(std::max(1u, std::min(rows, 4u)));
   plan.columns = static_cast<int>(std::max(1u, std::min(columns, 4u)));

   if (type == BaseType::boolean) {
      return plan_bool(annotations, plan);
   }

   if (type == BaseType::floating) {
      return plan_float(annotations, drag_as_slider, plan);
   }

   return plan_integer(type, annotations, drag_as_slider, plan);
}

namespace {

bool contains_ignoring_case(std::string_view text, std::string_view needle)
{
   if (needle.empty()) {
      return true;
   }

   if (needle.size() > text.size()) {
      return false;
   }

   auto same_letter = [](char left, char right) {
      return std::tolower(static_cast<unsigned char>(left)) == std::tolower(static_cast<unsigned char>(right));
   };

   return std::search(text.begin(), text.end(), needle.begin(), needle.end(), same_letter) != text.end();
}

}

bool matches_filter(std::string_view label, std::string_view effect_name, std::string_view filter)
{
   return contains_ignoring_case(label, filter) || contains_ignoring_case(effect_name, filter);
}

std::vector<std::filesystem::path> preset_files(const std::filesystem::path &directory)
{
   std::vector<std::filesystem::path> files;
   std::error_code error;

   for (const auto &entry : std::filesystem::directory_iterator(directory, error)) {
      bool is_preset = entry.is_regular_file(error) && entry.path().extension() == ".ini";

      if (is_preset) {
         files.push_back(entry.path());
      }
   }

   std::sort(files.begin(), files.end(), [](const std::filesystem::path &left, const std::filesystem::path &right) {
      std::string left_name = left.filename().string();
      std::string right_name = right.filename().string();

      for (char &character : left_name) {
         character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
      }

      for (char &character : right_name) {
         character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
      }

      return left_name < right_name;
   });

   return files;
}

namespace {

struct NamedKey {
   unsigned key;
   const char *name;
};

// Keys whose virtual-key code is not their own character.
constexpr NamedKey kNamedKeys[] = {
   {8, "Backspace"},   {9, "Tab"},         {13, "Enter"},       {19, "Pause"},
   {20, "Caps Lock"},  {27, "Escape"},     {32, "Space"},       {33, "Page Up"},
   {34, "Page Down"},  {35, "End"},        {36, "Home"},        {37, "Left"},
   {38, "Up"},         {39, "Right"},      {40, "Down"},        {44, "Print Screen"},
   {45, "Insert"},     {46, "Delete"},     {106, "Numpad *"},   {107, "Numpad +"},
   {109, "Numpad -"},  {110, "Numpad ."},  {111, "Numpad /"},   {144, "Num Lock"},
   {145, "Scroll Lock"}, {186, ";"},       {187, "="},          {188, ","},
   {189, "-"},         {190, "."},         {191, "/"},          {192, "` (backtick)"},
   {219, "["},         {220, "\\"},        {221, "]"},          {222, "'"},
};

constexpr unsigned kFirstDigit = 48;
constexpr unsigned kLastDigit = 57;
constexpr unsigned kFirstLetter = 65;
constexpr unsigned kLastLetter = 90;
constexpr unsigned kFirstNumpadDigit = 96;
constexpr unsigned kLastNumpadDigit = 105;
constexpr unsigned kFirstFunctionKey = 112;
constexpr unsigned kLastFunctionKey = 123;

bool parse_field(std::string_view field, unsigned &value)
{
   if (field.empty() || field.size() > 9) {
      return false;
   }

   value = 0;

   for (char character : field) {
      bool is_digit = character >= '0' && character <= '9';

      if (!is_digit) {
         return false;
      }

      value = value * 10 + static_cast<unsigned>(character - '0');
   }

   return true;
}

}

bool parse_key_chord(std::string_view text, KeyChord &chord)
{
   unsigned fields[4] = {0, 0, 0, 0};
   std::size_t count = 0;
   std::size_t start = 0;

   while (start <= text.size() && count < 4) {
      std::size_t end = text.find_first_of(std::string_view(",\0", 2), start);

      if (end == std::string_view::npos) {
         end = text.size();
      }

      std::string_view field = text.substr(start, end - start);
      bool trailing_empty = field.empty() && end == text.size();

      if (trailing_empty) {
         break;
      }

      if (!parse_field(field, fields[count])) {
         return false;
      }

      ++count;
      start = end + 1;
   }

   if (count == 0 || fields[0] == 0) {
      return false;
   }

   chord.key = fields[0];
   chord.ctrl = fields[1] != 0;
   chord.shift = fields[2] != 0;
   chord.alt = fields[3] != 0;

   return true;
}

std::string key_name(unsigned key)
{
   for (const NamedKey &named : kNamedKeys) {
      if (named.key == key) {
         return named.name;
      }
   }

   bool is_character = (key >= kFirstDigit && key <= kLastDigit) || (key >= kFirstLetter && key <= kLastLetter);

   if (is_character) {
      return std::string(1, static_cast<char>(key));
   }

   if (key >= kFirstNumpadDigit && key <= kLastNumpadDigit) {
      return "Numpad " + std::to_string(key - kFirstNumpadDigit);
   }

   if (key >= kFirstFunctionKey && key <= kLastFunctionKey) {
      return "F" + std::to_string(key - kFirstFunctionKey + 1);
   }

   return "key " + std::to_string(key);
}

std::string key_chord_label(const KeyChord &chord)
{
   std::string label;

   if (chord.ctrl) {
      label += "Ctrl+";
   }

   if (chord.shift) {
      label += "Shift+";
   }

   if (chord.alt) {
      label += "Alt+";
   }

   return label + key_name(chord.key);
}

namespace {

std::string effects_text(std::size_t count)
{
   return std::to_string(count) + (count == 1 ? " effect" : " effects");
}

}

EngineStatus engine_status(const EngineSummary &summary)
{
   EngineStatus status;

   if (summary.technique_count == 0) {
      status.light = EngineLight::loading;
      status.label = "Loading effects";
      status.detail = "Waiting for ReShade";
      status.tooltip = "ReShade is compiling its effect library, or found no effects in its search paths.";
   } else if (!summary.effects_enabled) {
      status.light = EngineLight::off;
      status.label = "Effects off";
      status.detail = "Switched off";
      status.tooltip = "Turn Effects on, below the list, to bring them back.";
   } else if (summary.enabled_count > 0) {
      status.light = EngineLight::on;
      status.label = "Engine on";
      status.detail = effects_text(summary.enabled_count) + " on";
   } else {
      status.light = EngineLight::on;
      status.label = "Engine on";
      status.detail = "No effects on";
   }

   return status;
}

DepthSource depth_source(const char *value)
{
   if (value == nullptr) {
      return DepthSource::unknown;
   }

   std::string_view text(value);

   return text == "none" ? DepthSource::none : DepthSource::unknown;
}

std::string depth_notice(DepthSource source)
{
   if (source != DepthSource::none) {
      return "";
   }

   return "No depth here: the game's depth buffer exists only inside its own process, and PrismShade captures the "
      "game's window from outside it. Effects that read depth, such as ambient occlusion, reflections and depth of "
      "field, draw nothing however they are set. Color effects work.";
}

}

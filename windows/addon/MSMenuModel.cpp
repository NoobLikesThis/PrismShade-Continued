#include "MSMenuModel.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <limits>
#include <system_error>
#include <unordered_set>

namespace prismshade::menu {

const std::vector<std::uint64_t> &EffectList::update(const std::string &preset,
                                                     const std::vector<TechniqueEntry> &techniques)
{
   if (preset != preset_) {
      preset_ = preset;
      used_.clear();
   }

   // Handles are only stable until the effects reload: drop the ones the
   // runtime no longer lists, or a reused handle shows as enabled by itself.
   std::unordered_set<std::uint64_t> live;

   for (const TechniqueEntry &technique : techniques) {
      live.insert(technique.id);
   }

   used_.erase(std::remove_if(used_.begin(), used_.end(), [&live](std::uint64_t id) {
      return live.find(id) == live.end();
   }), used_.end());

   std::unordered_set<std::uint64_t> used(used_.begin(), used_.end());

   for (const TechniqueEntry &technique : techniques) {
      bool newly_used = technique.listable && technique.enabled && used.insert(technique.id).second;

      if (newly_used) {
         used_.push_back(technique.id);
      }
   }

   shown_.clear();

   for (const TechniqueEntry &technique : techniques) {
      bool is_used = used.find(technique.id) != used.end();

      if (technique.listable && is_used) {
         shown_.push_back(technique.id);
      }
   }

   return shown_;
}

void EffectList::remove(std::uint64_t id)
{
   used_.erase(std::remove(used_.begin(), used_.end(), id), used_.end());
   shown_.erase(std::remove(shown_.begin(), shown_.end(), id), shown_.end());
}

void EffectList::restore(std::uint64_t id)
{
   bool already_used = std::find(used_.begin(), used_.end(), id) != used_.end();

   if (!already_used) {
      used_.push_back(id);
   }
}

std::vector<std::uint64_t> move_in_order(const std::vector<std::uint64_t> &order, std::uint64_t moved,
                                         std::uint64_t target)
{
   auto moved_at = std::find(order.begin(), order.end(), moved);
   auto target_at = std::find(order.begin(), order.end(), target);
   bool movable = moved != target && moved_at != order.end() && target_at != order.end();

   if (!movable) {
      return order;
   }

   bool moving_down = moved_at < target_at;
   std::vector<std::uint64_t> result;
   result.reserve(order.size());

   for (std::uint64_t id : order) {
      if (id == moved) {
         continue;
      }

      if (id == target && !moving_down) {
         result.push_back(moved);
      }

      result.push_back(id);

      if (id == target && moving_down) {
         result.push_back(moved);
      }
   }

   return result;
}

std::uint64_t listed_neighbor(const std::vector<std::uint64_t> &listed, std::uint64_t id, int offset)
{
   auto found = std::find(listed.begin(), listed.end(), id);

   if (found == listed.end()) {
      return 0;
   }

   std::ptrdiff_t position = (found - listed.begin()) + offset;
   bool inside = position >= 0 && position < static_cast<std::ptrdiff_t>(listed.size());

   return inside ? listed[static_cast<std::size_t>(position)] : 0;
}

std::vector<std::uint64_t> all_effects_order(const std::vector<std::uint64_t> &listed,
                                             const std::vector<TechniqueEntry> &techniques)
{
   std::vector<std::uint64_t> result;
   result.reserve(techniques.size());

   std::unordered_set<std::uint64_t> loaded;
   loaded.reserve(techniques.size());

   for (const TechniqueEntry &entry : techniques) {
      loaded.insert(entry.id);
   }

   for (std::uint64_t id : listed) {
      if (loaded.find(id) != loaded.end()) {
         result.push_back(id);
      }
   }

   std::unordered_set<std::uint64_t> added(result.begin(), result.end());

   for (const TechniqueEntry &entry : techniques) {
      if (added.insert(entry.id).second) {
         result.push_back(entry.id);
      }
   }

   return result;
}

std::string empty_notice(const EmptyState &state)
{
   if (state.listed_count > 0) {
      return "";
   }

   if (state.technique_count == 0) {
      return "PrismShade found no effects. Put .fx files in its effect search paths (Settings in PrismShade's own "
             "menu), then reload effects there.";
   }

   return "This preset turns no effects on. Add one below, from the " + std::to_string(state.technique_count)
      + " effects PrismShade loaded.";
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

// Effects such as qUINT mark ranged values "drag", which PrismShade draws as a
// number box without a slider bar. With the preference on, a drag with both
// limits is drawn as PrismShade's slider with step buttons instead.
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
      std::error_code entry_error;
      if (!entry.is_regular_file(entry_error) || entry_error) {
         continue;
      }

      std::string ext = entry.path().extension().u8string();
      for (char &character : ext) {
         character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
      }

      if (ext == ".ini") {
         files.push_back(entry.path());
      }
   }

   std::sort(files.begin(), files.end(), [](const std::filesystem::path &left, const std::filesystem::path &right) {
      std::string left_name = left.filename().u8string();
      std::string right_name = right.filename().u8string();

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

constexpr std::uintmax_t kMaxPresetBytes = 4u * 1024u * 1024u;
constexpr int kMaxImportCopies = 99;
constexpr std::string_view kByteOrderMark = "\xEF\xBB\xBF";

std::string_view trimmed(std::string_view text)
{
   constexpr std::string_view kBlank = " \t\r";
   std::size_t first = text.find_first_not_of(kBlank);

   if (first == std::string_view::npos) {
      return {};
   }

   std::size_t last = text.find_last_not_of(kBlank);

   return text.substr(first, last - first + 1);
}

bool same_ignoring_case(std::string_view left, std::string_view right)
{
   auto same_letter = [](char a, char b) {
      return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
   };

   return left.size() == right.size() && std::equal(left.begin(), left.end(), right.begin(), same_letter);
}

bool ends_with_ignoring_case(std::string_view text, std::string_view suffix)
{
   return text.size() >= suffix.size() && same_ignoring_case(text.substr(text.size() - suffix.size()), suffix);
}

// Reads a whole file of at most `limit` bytes. False when it cannot be read
// or is larger.
bool read_limited(const std::filesystem::path &file, std::uintmax_t limit, std::string &contents)
{
   std::error_code error;
   std::uintmax_t size = std::filesystem::file_size(file, error);
   bool fits = !error && size <= limit;

   if (!fits) {
      return false;
   }

   std::ifstream stream(file, std::ios::binary);

   if (!stream) {
      return false;
   }

   contents.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());

   return !stream.bad();
}

}

bool looks_like_preset(std::string_view text)
{
   bool starts_with_mark = text.substr(0, kByteOrderMark.size()) == kByteOrderMark;

   if (starts_with_mark) {
      text.remove_prefix(kByteOrderMark.size());
   }

   bool in_global_section = true;
   std::size_t start = 0;

   while (start < text.size()) {
      std::size_t end = text.find('\n', start);

      if (end == std::string_view::npos) {
         end = text.size();
      }

      std::string_view line = trimmed(text.substr(start, end - start));
      start = end + 1;

      bool is_section = line.size() >= 2 && line.front() == '[' && line.back() == ']';

      if (is_section) {
         std::string_view section = trimmed(line.substr(1, line.size() - 2));

         if (ends_with_ignoring_case(section, ".fx")) {
            return true;
         }

         in_global_section = false;
         continue;
      }

      std::size_t equals = line.find('=');
      bool is_global_key = in_global_section && equals != std::string_view::npos;

      if (!is_global_key) {
         continue;
      }

      std::string_view key = trimmed(line.substr(0, equals));
      bool names_techniques = same_ignoring_case(key, "Techniques") || same_ignoring_case(key, "TechniqueSorting");

      if (names_techniques) {
         return true;
      }
   }

   return false;
}

PresetCheck read_preset(const std::filesystem::path &file, std::string &contents)
{
   std::error_code error;
   std::uintmax_t size = std::filesystem::file_size(file, error);

   if (error) {
      return PresetCheck::unreadable;
   }

   if (size > kMaxPresetBytes) {
      return PresetCheck::too_large;
   }

   if (!read_limited(file, kMaxPresetBytes, contents)) {
      return PresetCheck::unreadable;
   }

   return looks_like_preset(contents) ? PresetCheck::ok : PresetCheck::not_a_preset;
}

ImportTarget import_target(const std::filesystem::path &folder, const std::filesystem::path &source,
                           std::string_view contents)
{
   std::string stem = source.stem().u8string();
   ImportTarget target;

   if (stem.empty()) {
      stem = "Imported preset";
   }

   for (int copy = 1; copy <= kMaxImportCopies; copy++) {
      std::string name = copy == 1 ? stem : stem + " (" + std::to_string(copy) + ")";
      std::filesystem::path candidate = folder / std::filesystem::u8path(name + ".ini");
      std::error_code error;
      bool taken = std::filesystem::exists(candidate, error) || error;

      if (!taken) {
         target.path = candidate;
         return target;
      }

      std::string existing;
      bool holds_same_preset = read_limited(candidate, kMaxPresetBytes, existing) && existing == contents;

      if (holds_same_preset) {
         target.path = candidate;
         target.already_present = true;
         return target;
      }
   }

   return target;
}

std::string cleaned_path_text(std::string_view text)
{
   std::string_view path = trimmed(text);
   bool quoted = path.size() >= 2 && path.front() == '"' && path.back() == '"';

   if (quoted) {
      path = trimmed(path.substr(1, path.size() - 2));
   }

   return std::string(path);
}

FolderSwitch preset_for_folder(const std::filesystem::path &folder, const std::filesystem::path &current_preset)
{
   FolderSwitch choice;
   std::filesystem::path same_name = folder / current_preset.filename();
   std::string contents;

   if (read_preset(same_name, contents) == PresetCheck::ok) {
      choice.preset = same_name;
      return choice;
   }

   for (const std::filesystem::path &file : preset_files(folder)) {
      if (read_preset(file, contents) == PresetCheck::ok) {
         choice.preset = file;
         return choice;
      }
   }

   choice.preset = same_name;
   choice.copy_current = true;

   return choice;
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
   if (chord.key == 0) {
      return "Not set";
   }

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

std::string key_chord_value(const KeyChord &chord)
{
   return std::to_string(chord.key) + (chord.ctrl ? ",1" : ",0") + (chord.shift ? ",1" : ",0") + (chord.alt ? ",1" : ",0");
}

bool same_chord(const KeyChord &left, const KeyChord &right)
{
   bool both_unset = left.key == 0 && right.key == 0;

   if (both_unset) {
      return true;
   }

   return left.key == right.key && left.ctrl == right.ctrl && left.shift == right.shift && left.alt == right.alt;
}

namespace {

constexpr unsigned kPrintScreenKey = 44;

constexpr KeyActionInfo kKeyActions[kKeyActionCount] = {
   {KeyAction::overlay, "KeyOverlay", "Open and close the overlay", {0x77, false, true, false}, true},
   {KeyAction::effects, "KeyEffects", "Toggle effects", {}, false},
   {KeyAction::reload, "KeyReload", "Reload effects", {}, false},
   {KeyAction::previous_preset, "KeyPreviousPreset", "Previous preset", {}, false},
   {KeyAction::next_preset, "KeyNextPreset", "Next preset", {}, false},
   {KeyAction::screenshot, "KeyScreenshot", "Screenshot", {kPrintScreenKey, false, false, false}, false},
};

// RegisterHotKey's modifier flags.
constexpr std::uint32_t kHotkeyAlt = 0x1;
constexpr std::uint32_t kHotkeyControl = 0x2;
constexpr std::uint32_t kHotkeyShift = 0x4;

}

const KeyActionInfo &key_action_info(std::size_t index)
{
   return kKeyActions[std::min(index, kKeyActionCount - 1)];
}

KeySync key_sync(const KeyChord &config, const KeyChord &loaded, const KeyChord &wanted)
{
   if (same_chord(config, wanted)) {
      return KeySync::in_step;
   }

   if (same_chord(config, loaded)) {
      return KeySync::rewrite;
   }

   return KeySync::adopt;
}

bool capturable_key(unsigned key)
{
   constexpr unsigned kBackspace = 8;
   constexpr unsigned kShift = 16;
   constexpr unsigned kAlt = 18;
   constexpr unsigned kEscape = 27;
   constexpr unsigned kLeftWindows = 91;
   constexpr unsigned kRightWindows = 92;
   constexpr unsigned kLeftShift = 160;
   constexpr unsigned kRightAlt = 165;
   constexpr unsigned kLastMouseButton = 6;
   constexpr unsigned kLastKey = 254;

   bool is_mouse_button = key <= kLastMouseButton;
   bool is_modifier = (key >= kShift && key <= kAlt) || key == kLeftWindows || key == kRightWindows
      || (key >= kLeftShift && key <= kRightAlt);
   bool is_command = key == kEscape || key == kBackspace;

   return !is_mouse_button && !is_modifier && !is_command && key <= kLastKey;
}

int key_conflict(const KeyChord *chords, std::size_t count, std::size_t index)
{
   if (index >= count || chords[index].key == 0) {
      return -1;
   }

   for (std::size_t other = 0; other < count; other++) {
      if (other != index && same_chord(chords[other], chords[index])) {
         return static_cast<int>(other);
      }
   }

   return -1;
}

std::uint32_t overlay_input_chord(const KeyChord &chord)
{
   if (chord.key == 0) {
      return 0;
   }

   std::uint32_t modifiers = (chord.alt ? kHotkeyAlt : 0u) | (chord.ctrl ? kHotkeyControl : 0u) | (chord.shift ? kHotkeyShift : 0u);

   return (chord.key & 0xFFFFu) | (modifiers << 16);
}

float launcher_position(float share, float display, float size, float margin)
{
   float free_space = std::max(0.0f, display - size);

   if (share < 0.0f) {
      return std::max(0.0f, free_space - margin);
   }

   return std::clamp(share, 0.0f, 1.0f) * free_space;
}

void RateMeter::sample(double now, std::uint64_t total)
{
   readings_.push_back(Reading{now, total});

   auto expired = std::find_if(readings_.begin(), readings_.end(), [now](const Reading &reading) {
      return now - reading.time <= kWindowSeconds;
   });

   // One reading older than the window stays, so the window is always full.
   if (expired != readings_.begin()) {
      readings_.erase(readings_.begin(), expired - 1);
   }

   if (next_history_ < 0.0) {
      next_history_ = now + kHistoryStepSeconds;
   } else if (now >= next_history_) {
      history_.push_back(static_cast<float>(std::max(0.0, rate())));
      next_history_ = now + kHistoryStepSeconds;

      if (history_.size() > kHistoryLength) {
         history_.erase(history_.begin());
      }
   }
}

void RateMeter::reset()
{
   readings_.clear();
   history_.clear();
   next_history_ = -1.0;
}

double RateMeter::rate() const
{
   constexpr double kMinimumSpan = 0.25;

   if (readings_.size() < 2) {
      return -1.0;
   }

   const Reading &first = readings_.front();
   const Reading &last = readings_.back();
   double span = last.time - first.time;

   if (span < kMinimumSpan || last.total < first.total) {
      return -1.0;
   }

   return static_cast<double>(last.total - first.total) / span;
}

const std::vector<float> &RateMeter::history() const
{
   return history_;
}

namespace {

bool contains_text_ignoring_case(std::string_view text, std::string_view needle)
{
   auto same_letter = [](char left, char right) {
      return std::tolower(static_cast<unsigned char>(left)) == std::tolower(static_cast<unsigned char>(right));
   };

   return std::search(text.begin(), text.end(), needle.begin(), needle.end(), same_letter) != text.end();
}

bool engine_process(std::string_view instance, std::uint32_t &process)
{
   constexpr std::string_view kPrefix = "pid_";

   if (instance.substr(0, kPrefix.size()) != kPrefix) {
      return false;
   }

   std::size_t end = instance.find('_', kPrefix.size());
   std::string_view digits = instance.substr(kPrefix.size(), end == std::string_view::npos ? std::string_view::npos : end - kPrefix.size());
   unsigned value = 0;

   if (!parse_field(digits, value)) {
      return false;
   }

   process = value;

   return true;
}

}

GpuLoad gpu_load(const std::vector<GpuEngineReading> &readings, std::uint32_t game_process, std::uint32_t overlay_process,
                 std::string_view adapter)
{
   struct Engine {
      std::string_view key;
      double total = 0.0;
      double game = 0.0;
      double overlay = 0.0;
   };

   std::vector<Engine> engines;

   for (const GpuEngineReading &reading : readings) {
      std::string_view instance = reading.instance;
      std::size_t luid = instance.find("luid_");
      std::uint32_t process = 0;
      bool named = luid != std::string_view::npos && engine_process(instance, process);
      bool on_adapter = adapter.empty() || contains_text_ignoring_case(instance, adapter);

      if (!named || !on_adapter) {
         continue;
      }

      std::string_view key = instance.substr(luid);
      auto found = std::find_if(engines.begin(), engines.end(), [key](const Engine &engine) {
         return engine.key == key;
      });

      if (found == engines.end()) {
         engines.push_back(Engine{key});
         found = engines.end() - 1;
      }

      double utilization = std::max(0.0, reading.utilization);
      found->total += utilization;
      found->game += process == game_process && game_process != 0 ? utilization : 0.0;
      found->overlay += process == overlay_process ? utilization : 0.0;
   }

   GpuLoad load;

   for (const Engine &engine : engines) {
      load.total = std::max(load.total, engine.total);
      load.game = std::max(load.game, engine.game);
      load.overlay = std::max(load.overlay, engine.overlay);
   }

   load.total = std::min(load.total, 100.0);
   load.game = std::min(load.game, 100.0);
   load.overlay = std::min(load.overlay, 100.0);

   return load;
}

std::string gpu_adapter_name(std::uint32_t high, std::uint32_t low)
{
   char name[40];
   std::snprintf(name, sizeof(name), "luid_0x%08X_0x%08X", high, low);

   return name;
}

double adapter_total(const std::vector<GpuEngineReading> &readings, std::string_view adapter)
{
   double total = 0.0;

   for (const GpuEngineReading &reading : readings) {
      if (adapter.empty() || contains_text_ignoring_case(reading.instance, adapter)) {
         total += std::max(0.0, reading.utilization);
      }
   }

   return total;
}

void corner_origin(ScreenCorner corner, float display_width, float display_height, float width, float height, float margin,
                   float top_inset, float left_inset, float &x, float &y)
{
   bool left = corner == ScreenCorner::top_left || corner == ScreenCorner::bottom_left;
   bool top = corner == ScreenCorner::top_left || corner == ScreenCorner::top_right;

   x = left ? left_inset + margin : display_width - width - margin;
   y = top ? top_inset + margin : display_height - height - margin;
   x = std::max(0.0f, std::min(x, display_width - width));
   y = std::max(0.0f, std::min(y, display_height - height));
}

float launcher_share(float position, float display, float size)
{
   float free_space = display - size;

   if (free_space <= 0.0f) {
      return 0.0f;
   }

   return std::clamp(position / free_space, 0.0f, 1.0f);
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
      status.detail = "Waiting for PrismShade";
      status.tooltip = "PrismShade is compiling its effect library, or found no effects in its search paths.";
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

   if (text == "none") return DepthSource::none;
   if (text == "candidate") return DepthSource::candidate;
   if (text == "preview") return DepthSource::preview;
   if (text == "validated") return DepthSource::validated;
   if (text == "waiting_scene") return DepthSource::waiting_scene;
   if (text == "host_unavailable") return DepthSource::host_unavailable;
   if (text == "shared_rejected") return DepthSource::shared_rejected;
   if (text == "unsupported_format") return DepthSource::unsupported_format;
   if (text == "stale") return DepthSource::stale;
   if (text == "target_missing") return DepthSource::target_missing;

   return DepthSource::unknown;
}

std::string depth_notice(DepthSource source)
{
   switch (source) {
      case DepthSource::none:
         return "No scene depth is available. Color effects still work. Open PrismShade → Diagnostics → Depth health for the exact cause and fix.";
      case DepthSource::candidate:
         return "External depth: reconstructed from the game's scene each frame by the outside reader, refreshed "
            "with every color frame. It is not the client's own depth buffer, so thin objects and transparent "
            "surfaces are approximate.";
      case DepthSource::preview:
         return "Depth preview: synthetic test pattern, not game geometry.";
      case DepthSource::validated:
         return "Scene depth available.";
      case DepthSource::waiting_scene:
         return "No scene depth yet. Roblox is probably on a menu, loading screen, or in a 2D place. Join a 3D place and wait a second. If this is already a 3D scene, open PrismShade → Diagnostics → Depth health.";
      case DepthSource::host_unavailable:
         return "No scene depth is arriving from the depth host. Make sure PrismShade was started as administrator and you accepted UAC; allow the PrismShade kit folder in antivirus; use the standard 64-bit Roblox client. PrismShade → Diagnostics → Depth health names the exact blocker.";
      case DepthSource::shared_rejected:
         return "Roblox's depth surface could not be opened on the overlay's GPU adapter. On hybrid-graphics laptops set both Roblox and PrismShade to the same GPU in Windows Settings → System → Display → Graphics, update the GPU driver, then restart Roblox. Diagnostics → Depth health has the exact error code.";
      case DepthSource::unsupported_format:
         return "Roblox is using a depth format PrismShade cannot read. Lower/change Roblox graphics quality or MSAA and restart the session. If it persists, send PrismShade → Diagnostics → Depth health to the developer.";
      case DepthSource::stale:
         return "Scene depth stopped refreshing. Bring Roblox to the foreground; if it stays stale, restart the session from PrismShade. Diagnostics → Depth health has the last depth status.";
      case DepthSource::target_missing:
         return "PrismShade has not found the Roblox window. Bring Roblox to the foreground, make sure it is not minimized, or click Roblox once. If it still fails, restart the session from PrismShade.";
      default:
         return "Depth status unknown. Depth effects are available; scene depth has not been confirmed. Open PrismShade → Diagnostics → Depth health.";
   }
}

}

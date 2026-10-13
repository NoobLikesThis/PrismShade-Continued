#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

// The parts of the PrismShade menu that need no ReShade and no ImGui: which
// techniques the simple view lists, what each uniform's widget is, how a
// preset folder is listed, and the notices the page shows. Everything here is
// a translation of the macOS overlay's simple view, so the two platforms list
// and edit effects by the same rules, and everything here is unit tested on
// every platform the repository builds on.
namespace prismshade::menu {

// One technique as the effect list needs it. `id` is whatever the runtime
// uses to name the technique; the list only compares it.
struct TechniqueEntry {
   std::uint64_t id = 0;
   bool enabled = false;
   // False for techniques people cannot switch: hidden ones, and ones that
   // turn themselves on for a time.
   bool listable = true;
};

// The simple view lists the techniques the current preset uses: the ones on
// when it loaded and the ones turned on since. A technique turned off stays
// listed, so it can be turned back on, until another preset loads.
class EffectList {
public:
   // `techniques` is in render order. Returns the ids to list, in that order.
   const std::vector<std::uint64_t> &update(const std::string &preset, const std::vector<TechniqueEntry> &techniques);

private:
   std::string preset_;
   std::vector<std::uint64_t> used_;
   std::vector<std::uint64_t> shown_;
};

// What the page knows when its effect list has nothing to show.
struct EmptyState {
   std::size_t technique_count = 0;
   std::size_t listed_count = 0;
};

// The line to draw where the effect list would be, saying why it is empty and
// what to do; empty when the list has entries.
std::string empty_notice(const EmptyState &state);

// The uniform's scalar type as ReShade reports it.
enum class BaseType {
   boolean,
   signed_integer,
   unsigned_integer,
   floating,
};

// Which ReShade widget a uniform draws with, decided from its type and
// annotations exactly as the macOS overlay decides it.
enum class WidgetKind {
   button,
   bool_combo,
   checkbox_list,
   slider,
   drag,
   drag_without_step,
   list,
   combo,
   radio,
   color_alpha,
   color_rgb,
   color_rgba,
   matrix_input,
   input,
};

// The annotations a uniform carries, as the menu reads them from the runtime.
// Missing annotations keep the zero values; the `has_*` flags say which were
// present, because a missing limit changes the widget.
struct UniformAnnotations {
   std::string ui_type;
   std::string ui_label;
   std::string ui_tooltip;
   std::string ui_items;
   std::string ui_units;
   std::string ui_category;
   std::string ui_text;
   float min_float = 0.0f;
   float max_float = 0.0f;
   float step_float = 0.0f;
   std::int32_t min_int = 0;
   std::int32_t max_int = 0;
   std::int32_t step_int = 0;
   std::uint32_t min_uint = 0;
   std::uint32_t max_uint = 0;
   std::uint32_t step_uint = 0;
   bool has_min = false;
   bool has_max = false;
   bool has_step = false;
   int spacing = 0;
   bool hidden = false;
   bool noedit = false;
   bool noreset = false;
   bool category_closed = false;
   bool category_toggle = false;
};

// Everything the drawing code needs to draw one uniform.
struct WidgetPlan {
   WidgetKind kind = WidgetKind::input;
   std::string label;
   std::string format;
   int rows = 1;
   int columns = 1;
   float min_float = 0.0f;
   float max_float = 0.0f;
   float step_float = 0.0f;
   std::int32_t min_int = 0;
   std::int32_t max_int = 0;
   std::int32_t step_int = 0;
   std::uint32_t min_uint = 0;
   std::uint32_t max_uint = 0;
   std::uint32_t step_uint = 0;
};

// Decides the widget for a uniform. `drag_as_slider` is the interface
// preference that draws a ranged "drag" as a slider with step buttons.
WidgetPlan plan_widget(BaseType type, unsigned rows, unsigned columns, const std::string &name,
                       const UniformAnnotations &annotations, bool drag_as_slider);

// "%" in a units annotation would be read as a format directive.
std::string escaped_units(std::string_view units);

// Display precision follows the step: "%.0f", "%.1f", "%.2f", and so on.
std::string float_format(float step, std::string_view units);

// Case-insensitive substring match of the add-effect filter against a
// technique's label and its effect file. An empty filter matches everything.
bool matches_filter(std::string_view label, std::string_view effect_name, std::string_view filter);

// The preset files beside the current preset: every .ini in the folder,
// sorted by name without regard to case. An unreadable folder lists nothing.
std::vector<std::filesystem::path> preset_files(const std::filesystem::path &directory);

// Reads a string through one of ReShade's buffer getters, which all share one
// contract at the pinned revision: given a buffer, the getter sets the size
// to the characters it copied, without the terminator; given no buffer, to
// the length it needs, with it. The getter returns false when there is
// nothing to read. Only a copy that fills the stack buffer, and so may have
// been cut, asks for the full length.
template <typename Getter>
std::string read_reshade_string(Getter getter)
{
   char buffer[512];
   std::size_t copied = sizeof(buffer);

   if (!getter(buffer, &copied)) {
      return "";
   }

   bool possibly_cut = copied >= sizeof(buffer) - 1;

   if (!possibly_cut) {
      return std::string(buffer, copied);
   }

   std::size_t needed = 0;
   getter(nullptr, &needed);

   if (needed <= sizeof(buffer)) {
      return std::string(buffer, copied);
   }

   std::string text(needed, '\0');
   std::size_t length = needed;
   getter(text.data(), &length);
   text.resize(length);

   return text;
}

// A key ReShade stores in its configuration: the virtual-key code and the
// three modifier flags, written "36,0,0,0" in the file and handed to add-ons
// as elements separated by NUL bytes.
struct KeyChord {
   unsigned key = 0;
   bool ctrl = false;
   bool shift = false;
   bool alt = false;
};

bool parse_key_chord(std::string_view text, KeyChord &chord);

// The name a key cap carries on a US layout: "Home", "F9", "`", "A"; any other
// code reads "key N".
std::string key_name(unsigned key);

// "Ctrl+Shift+Home" for the chord, modifiers first.
std::string key_chord_label(const KeyChord &chord);

// The light in the sidebar's status chip.
enum class EngineLight {
   on,
   loading,
   off,
};

// What ReShade is doing, as far as the add-on can tell: whether it has
// techniques to list yet, whether effects are switched on, and how many are.
struct EngineSummary {
   std::size_t technique_count = 0;
   std::size_t enabled_count = 0;
   bool effects_enabled = true;
};

struct EngineStatus {
   EngineLight light = EngineLight::off;
   std::string label;
   std::string detail;
   std::string tooltip;
};

EngineStatus engine_status(const EngineSummary &summary);

// What the overlay process tells the add-on about the scene depth, through
// the PRISMSHADE_DEPTH variable it sets before ReShade starts. "none" is the
// window capture path, where depth exists only inside the game's process;
// anything else, including no variable at all, leaves it unknown and the
// menu says nothing.
enum class DepthSource {
   unknown,
   none,
};

DepthSource depth_source(const char *value);

// The one line Home shows when there is no depth. Empty when there is, or
// when the overlay said nothing.
std::string depth_notice(DepthSource source);

}

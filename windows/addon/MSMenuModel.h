#pragma once

#include "../platform/MSOverlayDepth.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

// The parts of the PrismShade menu that need no PrismShade and no ImGui: which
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
   // False for hidden helper techniques controlled by their effect.
   bool listable = true;
};

// The simple view lists the techniques the current preset uses: the ones on
// when it loaded and the ones turned on since. A technique turned off stays
// listed, so it can be turned back on, until another preset loads.
class EffectList {
public:
   // `techniques` is in render order. Returns the ids to list, in that order.
   const std::vector<std::uint64_t> &update(const std::string &preset, const std::vector<TechniqueEntry> &techniques);

   // Takes a technique off the list until it is turned on again; the caller
   // turns it off. Its settings stay in the preset.
   void remove(std::uint64_t id);

   // Lists a removed technique again, on or off.
   void restore(std::uint64_t id);

private:
   std::string preset_;
   std::vector<std::uint64_t> used_;
   std::vector<std::uint64_t> shown_;
};

// The render order with `moved` placed where `target` is: after it when
// `moved` comes before it, before it otherwise, so dragging an effect onto
// another takes that one's place. `order` holds every technique in render
// order, and the others keep their order. Unchanged when either is missing
// or both are the same.
std::vector<std::uint64_t> move_in_order(const std::vector<std::uint64_t> &order, std::uint64_t moved,
                                         std::uint64_t target);

// The listed technique `offset` places from `id`, negative being up the
// list, or zero when there is none.
std::uint64_t listed_neighbor(const std::vector<std::uint64_t> &listed, std::uint64_t id, int offset);

// Every loaded technique for the All view: the listed ones first, in list
// order, then the rest in render order. Hidden helpers stay in, so the view
// can show them dimmed.
std::vector<std::uint64_t> all_effects_order(const std::vector<std::uint64_t> &listed,
                                             const std::vector<TechniqueEntry> &techniques);

// What the page knows when its effect list has nothing to show.
struct EmptyState {
   std::size_t technique_count = 0;
   std::size_t listed_count = 0;
};

// The line to draw where the effect list would be, saying why it is empty and
// what to do; empty when the list has entries.
std::string empty_notice(const EmptyState &state);

// The uniform's scalar type as PrismShade reports it.
enum class BaseType {
   boolean,
   signed_integer,
   unsigned_integer,
   floating,
};

// Which PrismShade widget a uniform draws with, decided from its type and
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

// Whether a file's text is a PrismShade preset: a Techniques or TechniqueSorting
// key before the first section, or a section named after an effect file.
// PrismShadeEngine.ini and PrismShade.ini carry neither, so importing one is refused.
bool looks_like_preset(std::string_view text);

// What reading a file chosen for import found.
enum class PresetCheck {
   ok,
   unreadable,
   too_large,
   not_a_preset,
};

// Reads a file chosen for import into `contents` and checks that it is a
// preset. Presets are a few kilobytes; anything over a few megabytes is not
// one and is not read.
PresetCheck read_preset(const std::filesystem::path &file, std::string &contents);

// Where an imported preset's copy goes in the presets folder.
struct ImportTarget {
   // Empty when every candidate name is taken by a different file.
   std::filesystem::path path;
   // The file at `path` already holds the imported preset, so nothing is
   // copied and the import only switches to it.
   bool already_present = false;
};

// The copy of `source` in `folder`: its own name with the .ini extension the
// picker lists, or the first free "name (2).ini", "name (3).ini" and so on
// when another preset already has that name. A candidate that already holds
// `contents` is reused, so importing a preset twice, or importing one from
// the presets folder itself, adds no second copy.
ImportTarget import_target(const std::filesystem::path &folder, const std::filesystem::path &source,
                           std::string_view contents);

// A path as typed or pasted: surrounding spaces and the quotes Explorer's
// "Copy as path" adds are dropped.
std::string cleaned_path_text(std::string_view text);

// The preset to load when the presets folder becomes `folder`.
struct FolderSwitch {
   std::filesystem::path preset;
   // The folder holds no preset, so the current one is copied there as
   // `preset` first.
   bool copy_current = false;
};

// The preset with the current preset's name when the folder has one, else
// the first preset there by name, else a copy of the current preset.
FolderSwitch preset_for_folder(const std::filesystem::path &folder, const std::filesystem::path &current_preset);

// Reads a string through one of PrismShade's buffer getters, which all share one
// contract at the pinned revision: given a buffer, the getter sets the size
// to the characters it copied, without the terminator; given no buffer, to
// the length it needs, with it. The getter returns false when there is
// nothing to read. Only a copy that fills the stack buffer, and so may have
// been cut, asks for the full length.
template <typename Getter>
std::string read_host_string(Getter getter)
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

// A key PrismShade stores in its configuration: the virtual-key code and the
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

// "Ctrl+Shift+Home" for the chord, modifiers first; "Not set" for no key.
std::string key_chord_label(const KeyChord &chord);

// The file form PrismShade writes: "192,0,0,0", and "0,0,0,0" for no key.
std::string key_chord_value(const KeyChord &chord);

bool same_chord(const KeyChord &left, const KeyChord &right);

// The shortcuts the Keybinds card edits, all PrismShade's, kept in its
// configuration's INPUT section. The overlay key is also the overlay's input
// switch over the game, so one key opens the overlay ready for clicks.
enum class KeyAction {
   overlay,
   effects,
   reload,
   previous_preset,
   next_preset,
   screenshot,
};

constexpr std::size_t kKeyActionCount = 6;

struct KeyActionInfo {
   KeyAction action;
   // The key's name in PrismShadeEngine.ini and in PrismShade.ini.
   const char *name;
   const char *label;
   // What applies when no configuration names the key.
   KeyChord fallback;
   // The overlay key cannot be cleared, or nothing would bring the window
   // back.
   bool required;
};

const KeyActionInfo &key_action_info(std::size_t index);

// What one sync of a changed shortcut does, given PrismShade's configuration,
// the chord PrismShade itself acts on this run and the chord chosen in the
// card. PrismShade writes every key back from memory whenever it saves its
// configuration, as it does on a preset switch, which puts back the chord it
// loaded; any other value is a change made on PrismShade's own Settings page.
enum class KeySync {
   in_step,
   rewrite,
   adopt,
};

KeySync key_sync(const KeyChord &config, const KeyChord &loaded, const KeyChord &wanted);

// Whether a key pressed while the card waits for one becomes the shortcut.
// Mouse buttons, the modifiers on their own, Escape and Backspace do not:
// the modifiers join the next key, Escape cancels and Backspace clears.
bool capturable_key(unsigned key);

// The other shortcut with the same chord as `chords[index]`, or -1. A
// shortcut with no key conflicts with nothing.
int key_conflict(const KeyChord *chords, std::size_t count, std::size_t index);

// The chord as the overlay's input message carries it: the virtual key in the
// low 16 bits and the RegisterHotKey modifier flags in the next 16; zero for
// no key.
std::uint32_t overlay_input_chord(const KeyChord &chord);

// Where the on-screen button sits along one axis of the game's window. The
// position is kept as a share of the free space, so the button keeps its
// place against the nearest edges when the window is resized; a negative
// share puts it at the far edge, `margin` in.
float launcher_position(float share, float display, float size, float margin);

// The share `launcher_position` reads back to `position`.
float launcher_share(float position, float display, float size);

enum class ScreenCorner {
   top_left = 0,
   top_right = 1,
   bottom_left = 2,
   bottom_right = 3,
};

constexpr int kScreenCornerCount = 4;

// Where a readout of `width` by `height` sits in a corner of the game,
// `margin` in from the edges. A top corner also clears `top_inset`, the
// height of the game's own top bar, and a left corner `left_inset`, the
// width of the menu while it is open.
void corner_origin(ScreenCorner corner, float display_width, float display_height, float width, float height, float margin,
                   float top_inset, float left_inset, float &x, float &y);

// A counter's rate per second over the last second, from samples of its
// running total, with a history of half-second readings for a graph. Feed it
// every frame: the overlay's presented frames, or the game frames the
// overlay picked up.
class RateMeter {
public:
   static constexpr double kWindowSeconds = 1.0;
   static constexpr double kHistoryStepSeconds = 0.5;
   static constexpr std::size_t kHistoryLength = 60;

   void sample(double now, std::uint64_t total);

   // Drops every sample and the history graph, for a meter whose caller was
   // hidden for a while; the next sample starts a fresh window.
   void reset();

   // Negative until the samples span a quarter of a second.
   double rate() const;

   // Oldest first.
   const std::vector<float> &history() const;

private:
   struct Reading {
      double time;
      std::uint64_t total;
   };

   std::vector<Reading> readings_;
   std::vector<float> history_;
   double next_history_ = -1.0;
};

// One reading of a Windows "GPU Engine" counter instance, named like
// "pid_1234_luid_0x00000000_0x0000D1A2_phys_0_eng_0_engtype_3D".
struct GpuEngineReading {
   std::string instance;
   double utilization = 0.0;
};

// The load Task Manager shows: per engine, the sum over processes; the GPU's
// load is its busiest engine, and a process's load its own busiest engine.
// `adapter` keeps only one adapter's engines, matched without regard to
// case; empty keeps all. Percentages are capped at 100.
struct GpuLoad {
   double total = 0.0;
   double game = 0.0;
   double overlay = 0.0;
};

GpuLoad gpu_load(const std::vector<GpuEngineReading> &readings, std::uint32_t game_process, std::uint32_t overlay_process,
                 std::string_view adapter);

// The adapter part of a counter instance name, "luid_0x00000000_0x0000D1A2",
// from a DXGI adapter LUID.
std::string gpu_adapter_name(std::uint32_t high, std::uint32_t low);

// The sum of the readings whose instance names the adapter, as "GPU Adapter
// Memory" reports one instance per physical part.
double adapter_total(const std::vector<GpuEngineReading> &readings, std::string_view adapter);

// The light in the sidebar's status chip.
enum class EngineLight {
   on,
   loading,
   off,
};

// What PrismShade is doing, as far as the add-on can tell: whether it has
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

// Live host status, shared with the renderer. The environment value is only
// a fallback for hosts without the live query.
using DepthSource = prismshade::windows::OverlayDepthStatus;

DepthSource depth_source(const char *value);

// The status Home shows without inferring which third-party effects use depth.
std::string depth_notice(DepthSource source);

}

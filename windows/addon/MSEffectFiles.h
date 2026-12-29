#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

// The effect files PrismShade loads, found the way it finds them, and the file
// names it loads from more than one place. PrismShade searches every folder
// below a search path that ends in "**" and loads each .fx file it meets, so
// a file copied into the shaders folder beside the pack folder it came from
// loads twice; a preset names techniques by file name, so it turns both
// copies on. Portable and unit tested.
namespace prismshade::menu {

// One folder PrismShade searches; `recursive` for a search path ending in "**".
struct SearchFolder {
   std::filesystem::path folder;
   bool recursive = false;
};

// PrismShade's EffectSearchPaths as its configuration returns them, separated
// by NUL characters or commas, resolved against `base` and made unique as
// PrismShade makes them: a folder listed both ways is searched recursively.
std::vector<SearchFolder> search_folders(const std::string &listed, const std::filesystem::path &base);

struct EffectFile {
   std::filesystem::path path;
   // Last write time in seconds, on whatever scale the file system keeps.
   double modified = 0.0;
};

// The .fx files in the folders, in the order PrismShade meets them; a file two
// overlapping folders both reach is listed once.
std::vector<EffectFile> find_effect_files(const std::vector<SearchFolder> &folders);

// A file name found in more than one place, the copy to keep, and the rest.
struct DuplicateEffect {
   std::string name;
   std::filesystem::path keep;
   std::vector<std::filesystem::path> extra;
};

// Copies written this close together count as equally new.
inline constexpr double kSameTimeSeconds = 2.0;

// The file names found more than once. Names match exactly, as PrismShade
// matches a preset's effect names: "cEnsor.fx" and "Censor.fx" are two
// effects to it. The copy kept is the newest, and of copies equally new the
// deepest in the folders, which is a pack's own copy beside the headers the
// pack ships, rather than one copied out of it.
std::vector<DuplicateEffect> duplicate_effects(const std::vector<EffectFile> &files);

// Whether PrismShade would load an effect file at `path`.
bool searched(const std::filesystem::path &path, const std::vector<SearchFolder> &folders);

// Where an extra copy goes below `store`: at its path relative to `base`, or
// under "elsewhere" when it lies outside `base`.
std::filesystem::path set_aside_path(const std::filesystem::path &file, const std::filesystem::path &base,
                                     const std::filesystem::path &store);

// The record of moves kept in `store`, one "original<TAB>moved" line each.
std::filesystem::path set_aside_record(const std::filesystem::path &store);

struct FileMoves {
   std::size_t moved = 0;
   std::size_t failed = 0;
   // The first failure, for the notice and the log.
   std::string error;
};

// Moves every extra copy below `store` and records each move.
FileMoves set_aside(const std::vector<DuplicateEffect> &duplicates, const std::filesystem::path &base,
                    const std::filesystem::path &store);

// Moves the recorded copies back where nothing has taken their place; the
// record keeps those that could not go back, and goes with the last of them.
FileMoves put_back(const std::filesystem::path &store);

// How many copies the record holds.
std::size_t set_aside_count(const std::filesystem::path &store);

}

#include "MSEffectFiles.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iterator>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace prismshade::menu {

namespace fs = std::filesystem;

namespace {

constexpr const char *kRecordName = "moved.txt";
constexpr const char *kRecordHeader =
   "# PrismShade moved these effect files here so PrismShade loads each file name once. Settings > Folders > Put them back "
   "returns them.";
constexpr const char *kElsewhere = "elsewhere";

std::string lowercase(std::string text)
{
   for (char &character : text) {
      character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
   }

   return text;
}

std::string trimmed(const std::string &text)
{
   std::size_t first = text.find_first_not_of(" \t\r\n");

   if (first == std::string::npos) {
      return "";
   }

   std::size_t last = text.find_last_not_of(" \t\r\n");

   return text.substr(first, last - first + 1);
}

// Backslashes separate folders in PrismShade's configuration on every system
// the tests run on, not only on Windows.
fs::path config_path(std::string text)
{
   std::replace(text.begin(), text.end(), '\\', '/');

   return fs::u8path(text);
}

std::size_t depth(const fs::path &path)
{
   return static_cast<std::size_t>(std::distance(path.begin(), path.end()));
}

bool inside(const fs::path &path, const fs::path &folder)
{
   fs::path relative = path.lexically_relative(folder);
   bool related = !relative.empty() && relative != fs::path(".");

   return related && *relative.begin() != "..";
}

double modified_seconds(const fs::path &path)
{
   std::error_code error;
   fs::file_time_type time = fs::last_write_time(path, error);

   if (error) {
      return 0.0;
   }

   return std::chrono::duration<double>(time.time_since_epoch()).count();
}

// A rename where the file system allows it, else a copy and a removal.
bool move_file(const fs::path &from, const fs::path &to, std::string &error_text)
{
   std::error_code error;
   fs::create_directories(to.parent_path(), error);
   error.clear();
   fs::rename(from, to, error);

   if (!error) {
      return true;
   }

   std::error_code copy_error;
   bool copied = fs::copy_file(from, to, fs::copy_options::none, copy_error);

   if (copied) {
      std::error_code remove_error;

      if (fs::remove(from, remove_error)) {
         return true;
      }

      std::string reason = remove_error.message();
      fs::remove(to, remove_error);
      error_text = from.u8string() + ": " + reason;

      return false;
   }

   error_text = from.u8string() + ": " + copy_error.message();

   return false;
}

fs::path free_path(const fs::path &wanted)
{
   std::error_code error;

   if (!fs::exists(wanted, error)) {
      return wanted;
   }

   for (int copy = 2; copy < 1000; copy++) {
      std::string name = wanted.stem().u8string() + " (" + std::to_string(copy) + ")" + wanted.extension().u8string();
      fs::path candidate = wanted.parent_path() / fs::u8path(name);

      if (!fs::exists(candidate, error)) {
         return candidate;
      }
   }

   return wanted;
}

struct RecordLine {
   fs::path original;
   fs::path moved;
};

std::vector<RecordLine> read_record(const fs::path &store)
{
   std::vector<RecordLine> lines;
   std::ifstream file(set_aside_record(store), std::ios::binary);
   std::string line;

   while (std::getline(file, line)) {
      line = trimmed(line);
      std::size_t tab = line.find('\t');
      bool usable = !line.empty() && line[0] != '#' && tab != std::string::npos;

      if (usable) {
         // The record is a file like any other: a corrupted line is skipped,
         // never an exception out of the render thread.
         try {
            lines.push_back({fs::u8path(line.substr(0, tab)), fs::u8path(line.substr(tab + 1))});
         } catch (const fs::filesystem_error &) {
         }
      }
   }

   return lines;
}

bool write_record(const fs::path &store, const std::vector<RecordLine> &lines)
{
   std::error_code error;
   fs::create_directories(store, error);
   std::ofstream file(set_aside_record(store), std::ios::binary | std::ios::trunc);

   if (!file) {
      return false;
   }

   file << kRecordHeader << "\n";

   for (const RecordLine &line : lines) {
      file << line.original.u8string() << "\t" << line.moved.u8string() << "\n";
   }

   return static_cast<bool>(file);
}

// Folders the moves emptied, deepest first, then the store itself.
void remove_empty_folders(const fs::path &store)
{
   std::error_code error;
   std::vector<fs::path> folders;

   for (fs::recursive_directory_iterator it(store, fs::directory_options::skip_permission_denied, error), end; it != end;
        it.increment(error)) {
      if (it->is_directory(error)) {
         folders.push_back(it->path());
      }
   }

   std::sort(folders.begin(), folders.end(), [](const fs::path &left, const fs::path &right) {
      return depth(left) > depth(right);
   });

   for (const fs::path &folder : folders) {
      if (fs::is_empty(folder, error)) {
         fs::remove(folder, error);
      }
   }

   if (fs::is_empty(store, error)) {
      fs::remove(store, error);
   }
}

}

std::vector<SearchFolder> search_folders(const std::string &listed, const fs::path &base)
{
   std::vector<SearchFolder> folders;
   std::string entry;

   auto add = [&](const std::string &raw) {
      std::string text = trimmed(raw);

      if (text.empty()) {
         return;
      }

      fs::path path = config_path(text);
      bool recursive = path.filename() == "**";

      if (recursive) {
         path = path.parent_path();
      }

      if (path.is_relative()) {
         path = base / path;
      }

      path = path.lexically_normal();

      if (!path.has_filename()) {
         path = path.parent_path();
      }

      auto known = std::find_if(folders.begin(), folders.end(), [&path](const SearchFolder &folder) {
         return folder.folder == path;
      });

      if (known != folders.end()) {
         known->recursive = known->recursive || recursive;
      } else {
         folders.push_back({path, recursive});
      }
   };

   for (char character : listed) {
      bool separator = character == '\0' || character == ',';

      if (separator) {
         add(entry);
         entry.clear();
      } else {
         entry += character;
      }
   }

   add(entry);

   return folders;
}

std::vector<EffectFile> find_effect_files(const std::vector<SearchFolder> &folders)
{
   std::vector<EffectFile> files;
   std::unordered_set<fs::path> seen;

   auto consider = [&](const fs::directory_entry &entry) {
      std::error_code error;
      bool effect = !entry.is_directory(error) && entry.path().extension() == ".fx";

      if (!effect) {
         return;
      }

      fs::path path = entry.path().lexically_normal();
      bool already_found = !seen.insert(path).second;

      if (!already_found) {
         files.push_back({path, modified_seconds(path)});
      }
   };

   for (const SearchFolder &folder : folders) {
      std::error_code error;

      if (folder.recursive) {
         for (fs::recursive_directory_iterator it(folder.folder, fs::directory_options::skip_permission_denied, error), end;
              it != end; it.increment(error)) {
            consider(*it);
         }
      } else {
         for (fs::directory_iterator it(folder.folder, fs::directory_options::skip_permission_denied, error), end; it != end;
              it.increment(error)) {
            consider(*it);
         }
      }
   }

   return files;
}

std::vector<DuplicateEffect> duplicate_effects(const std::vector<EffectFile> &files)
{
   std::unordered_map<std::string, std::size_t> group_index;
   std::vector<std::vector<const EffectFile *>> groups;

   for (const EffectFile &file : files) {
      std::string key = file.path.filename().u8string();
      auto known = group_index.find(key);

      if (known == group_index.end()) {
         std::size_t index = groups.size();
         group_index.emplace(std::move(key), index);
         groups.push_back({&file});
      } else {
         groups[known->second].push_back(&file);
      }
   }

   std::vector<DuplicateEffect> duplicates;

   for (const std::vector<const EffectFile *> &group : groups) {
      if (group.size() < 2) {
         continue;
      }

      const EffectFile *keep = group.front();

      for (const EffectFile *copy : group) {
         bool newer = copy->modified > keep->modified + kSameTimeSeconds;
         bool equally_new = std::fabs(copy->modified - keep->modified) <= kSameTimeSeconds;
         bool deeper = depth(copy->path) > depth(keep->path);

         if (newer || (equally_new && deeper)) {
            keep = copy;
         }
      }

      DuplicateEffect duplicate;
      duplicate.name = group.front()->path.filename().u8string();
      duplicate.keep = keep->path;

      for (const EffectFile *copy : group) {
         if (copy != keep) {
            duplicate.extra.push_back(copy->path);
         }
      }

      duplicates.push_back(duplicate);
   }

   std::sort(duplicates.begin(), duplicates.end(), [](const DuplicateEffect &left, const DuplicateEffect &right) {
      std::string left_name = lowercase(left.name);
      std::string right_name = lowercase(right.name);

      if (left_name != right_name) {
         return left_name < right_name;
      }

      return left.name < right.name;
   });

   return duplicates;
}

bool searched(const fs::path &path, const std::vector<SearchFolder> &folders)
{
   fs::path normal = path.lexically_normal();

   for (const SearchFolder &folder : folders) {
      bool reached = folder.recursive ? inside(normal, folder.folder) : normal.parent_path() == folder.folder;

      if (reached) {
         return true;
      }
   }

   return false;
}

fs::path set_aside_path(const fs::path &file, const fs::path &base, const fs::path &store)
{
   fs::path normal = file.lexically_normal();

   if (inside(normal, base.lexically_normal())) {
      return store / normal.lexically_relative(base.lexically_normal());
   }

   std::string root = normal.root_name().u8string();
   root.erase(std::remove(root.begin(), root.end(), ':'), root.end());

   return store / kElsewhere / fs::u8path(root) / normal.relative_path();
}

fs::path set_aside_record(const fs::path &store)
{
   return store / kRecordName;
}

FileMoves set_aside(const std::vector<DuplicateEffect> &duplicates, const fs::path &base, const fs::path &store)
{
   FileMoves moves;
   std::vector<RecordLine> record = read_record(store);
   std::vector<RecordLine> moved_now;

   for (const DuplicateEffect &duplicate : duplicates) {
      for (const fs::path &extra : duplicate.extra) {
         fs::path target = free_path(set_aside_path(extra, base, store));
         std::string error_text;

         if (move_file(extra, target, error_text)) {
            record.push_back({extra, target});
            moved_now.push_back({extra, target});
            moves.moved++;
         } else {
            moves.failed++;

            if (moves.error.empty()) {
               moves.error = error_text;
            }
         }
      }
   }

   // A moved file with no record line can never be put back, so a failed
   // record write undoes this run's moves instead of leaving them hidden.
   if (moves.moved > 0 && !write_record(store, record)) {
      for (const RecordLine &line : moved_now) {
         std::string ignored;
         move_file(line.moved, line.original, ignored);
      }

      moves.failed += moves.moved;
      moves.moved = 0;

      if (moves.error.empty()) {
         moves.error = "could not write " + set_aside_record(store).u8string();
      }
   }

   return moves;
}

FileMoves put_back(const fs::path &store)
{
   FileMoves moves;
   std::vector<RecordLine> kept;

   for (const RecordLine &line : read_record(store)) {
      std::error_code error;
      bool still_set_aside = fs::exists(line.moved, error);
      bool place_taken = fs::exists(line.original, error);

      if (!still_set_aside) {
         continue;
      }

      std::string error_text = line.original.u8string() + ": another file is there now";
      bool returned = !place_taken && move_file(line.moved, line.original, error_text);

      if (returned) {
         moves.moved++;
         continue;
      }

      kept.push_back(line);
      moves.failed++;

      if (moves.error.empty()) {
         moves.error = error_text;
      }
   }

   std::error_code error;

   if (kept.empty()) {
      fs::remove(set_aside_record(store), error);
      remove_empty_folders(store);
   } else if (!write_record(store, kept)) {
      moves.failed++;

      if (moves.error.empty()) {
         moves.error = "could not update " + set_aside_record(store).u8string();
      }
   }

   return moves;
}

std::size_t set_aside_count(const fs::path &store)
{
   return read_record(store).size();
}

}

#include "MSEffectIni.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

namespace {

std::string trim(const std::string &text) {
   const char *whitespace = " \t\r\n";
   size_t first = text.find_first_not_of(whitespace);

   if (first == std::string::npos) {
      return std::string();
   }

   size_t last = text.find_last_not_of(whitespace);

   return text.substr(first, last - first + 1);
}

}  // namespace

bool MSEffectIni::load(const std::filesystem::path &path, std::string *errors) {
   std::ifstream stream(path, std::ios::binary);

   if (!stream) {
      if (errors != nullptr) {
         *errors = "could not open '" + path.string() + "'";
      }

      return false;
   }

   std::ostringstream contents;
   contents << stream.rdbuf();

   if (!parse(contents.str())) {
      if (errors != nullptr) {
         *errors = "malformed line in '" + path.string() + "'";
      }

      return false;
   }

   return true;
}

bool MSEffectIni::save(const std::filesystem::path &path, std::string *errors) const {
   // Write beside the target and rename over it: a crash mid-write leaves the
   // previous file intact instead of a truncated one.
   std::filesystem::path temporary = path;
   temporary += ".tmp";

   {
      std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);

      if (!stream) {
         if (errors != nullptr) {
            *errors = "could not write '" + temporary.string() + "'";
         }

         return false;
      }

      stream << text();

      if (!stream) {
         if (errors != nullptr) {
            *errors = "could not write '" + temporary.string() + "'";
         }

         stream.close();
         std::error_code ignored;
         std::filesystem::remove(temporary, ignored);
         return false;
      }
   }

   std::error_code code;
   std::filesystem::rename(temporary, path, code);

   if (code) {
      // Some implementations refuse to rename over an existing file.
      std::filesystem::remove(path, code);
      code.clear();
      std::filesystem::rename(temporary, path, code);
   }

   if (code) {
      if (errors != nullptr) {
         *errors = "could not replace '" + path.string() + "': " + code.message();
      }

      return false;
   }

   return true;
}

bool MSEffectIni::parse(const std::string &text) {
   decltype(sections_) parsed;

   auto add = [&parsed](const std::string &section, const std::string &key,
                        const std::string &value) {
      std::vector<std::pair<std::string, std::string>> &entries = parsed[section];

      for (std::pair<std::string, std::string> &entry : entries) {
         if (entry.first == key) {
            entry.second = value;
            return;
         }
      }

      entries.emplace_back(key, value);
   };

   std::string content = text;

   if (content.size() >= 3 && static_cast<unsigned char>(content[0]) == 0xEF
       && static_cast<unsigned char>(content[1]) == 0xBB && static_cast<unsigned char>(content[2]) == 0xBF) {
      content.erase(0, 3);
   }

   std::string section;
   std::istringstream lines(content);
   std::string line;

   while (std::getline(lines, line)) {
      if (!line.empty() && line.back() == '\r') {
         line.pop_back();
      }

      std::string trimmed = trim(line);

      if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#') {
         continue;
      }

      if (trimmed.front() == '[') {
         // A section line must close: a half-written header is not skipped,
         // it fails the load so the caller keeps the previous preset.
         if (trimmed.back() != ']') {
            return false;
         }

         section = trim(trimmed.substr(1, trimmed.size() - 2));
         parsed.try_emplace(section);
         continue;
      }

      size_t equals = trimmed.find('=');

      if (equals == std::string::npos) {
         return false;
      }

      const std::string key = trim(trimmed.substr(0, equals));

      if (key.empty()) {
         return false;
      }

      add(section, key, trim(trimmed.substr(equals + 1)));
   }

   sections_ = std::move(parsed);
   return true;
}

std::string MSEffectIni::text() const {
   std::ostringstream out;

   auto unnamed = sections_.find(std::string());

   if (unnamed != sections_.end()) {
      for (const std::pair<std::string, std::string> &key : unnamed->second) {
         out << key.first << '=' << key.second << '\n';
      }
   }

   for (const std::pair<const std::string, std::vector<std::pair<std::string, std::string>>> &section : sections_) {
      if (section.first.empty()) {
         continue;
      }

      out << '\n' << '[' << section.first << "]\n";

      for (const std::pair<std::string, std::string> &key : section.second) {
         out << key.first << '=' << key.second << '\n';
      }
   }

   return out.str();
}

bool MSEffectIni::has(const std::string &section, const std::string &key) const {
   auto found = sections_.find(section);

   if (found == sections_.end()) {
      return false;
   }

   return std::any_of(found->second.begin(), found->second.end(),
                      [&key](const std::pair<std::string, std::string> &entry) {
                         return entry.first == key;
                      });
}

std::string MSEffectIni::get(const std::string &section, const std::string &key,
                             const std::string &fallback) const {
   auto found = sections_.find(section);

   if (found == sections_.end()) {
      return fallback;
   }

   for (const std::pair<std::string, std::string> &entry : found->second) {
      if (entry.first == key) {
         return entry.second;
      }
   }

   return fallback;
}

void MSEffectIni::set(const std::string &section, const std::string &key, const std::string &value) {
   std::vector<std::pair<std::string, std::string>> &entries = sections_[section];

   for (std::pair<std::string, std::string> &entry : entries) {
      if (entry.first == key) {
         entry.second = value;
         return;
      }
   }

   entries.emplace_back(key, value);
}

void MSEffectIni::remove(const std::string &section, const std::string &key) {
   auto found = sections_.find(section);

   if (found == sections_.end()) {
      return;
   }

   std::vector<std::pair<std::string, std::string>> &entries = found->second;
   entries.erase(std::remove_if(entries.begin(), entries.end(),
                                [&key](const std::pair<std::string, std::string> &entry) {
                                   return entry.first == key;
                                }),
                 entries.end());
}

std::vector<std::string> MSEffectIni::sections() const {
   std::vector<std::string> names;

   for (const auto &section : sections_) {
      names.push_back(section.first);
   }

   return names;
}

std::vector<std::pair<std::string, std::string>> MSEffectIni::keys(const std::string &section) const {
   auto found = sections_.find(section);

   return found == sections_.end() ? std::vector<std::pair<std::string, std::string>>() : found->second;
}

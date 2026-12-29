#include "MSEffectIni.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <fstream>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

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
         *errors = "could not open '" + path.u8string() + "'";
      }

      return false;
   }

   std::ostringstream contents;
   contents << stream.rdbuf();

   if (!parse(contents.str())) {
      if (errors != nullptr) {
         *errors = "malformed line in '" + path.u8string() + "'";
      }

      return false;
   }

   return true;
}

bool MSEffectIni::save(const std::filesystem::path &path, std::string *errors) const {
   // Write beside the target with a unique temp name and atomically replace it:
   // concurrent writers never collide on a shared .tmp file, and a failure never
   // deletes the existing file first.
   static std::atomic<uint64_t> save_counter{0};
   const uint64_t seq = save_counter.fetch_add(1, std::memory_order_relaxed);
#ifdef _WIN32
   const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
   const unsigned long pid = 0;
#endif
   std::filesystem::path temporary = path;
   temporary += ".tmp." + std::to_string(pid) + "." + std::to_string(seq);

   {
      std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);

      if (!stream) {
         if (errors != nullptr) {
            *errors = "could not write '" + temporary.u8string() + "'";
         }

         return false;
      }

      stream << text();
      stream.flush();

      if (!stream) {
         if (errors != nullptr) {
            *errors = "could not write '" + temporary.u8string() + "'";
         }

         stream.close();
         std::error_code ignored;
         std::filesystem::remove(temporary, ignored);
         return false;
      }
   }

#ifdef _WIN32
   DWORD move_error = ERROR_SUCCESS;
   bool replaced = false;
   for (int attempt = 0; attempt < 6; ++attempt) {
      if (MoveFileExW(temporary.c_str(), path.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE) {
         replaced = true;
         break;
      }
      move_error = GetLastError();
      if (move_error != ERROR_SHARING_VIOLATION && move_error != ERROR_ACCESS_DENIED) {
         break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
   }

   if (!replaced) {
      std::error_code ignored;
      std::filesystem::remove(temporary, ignored);
      if (errors != nullptr) {
         *errors = "could not replace '" + path.u8string() + "': Win32 error "
            + std::to_string(move_error);
      }
      return false;
   }
#else
   std::error_code code;
   std::filesystem::rename(temporary, path, code);

   if (code) {
      std::error_code ignored;
      std::filesystem::remove(temporary, ignored);
      if (errors != nullptr) {
         *errors = "could not replace '" + path.u8string() + "': " + code.message();
      }

      return false;
   }
#endif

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

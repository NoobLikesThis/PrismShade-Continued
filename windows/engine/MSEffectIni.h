#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

// A small INI reader/writer for PrismShadeEngine.ini and PrismShade preset files. It keeps
// keys in the order they were read and writes them back the same way, so a
// preset the engine saves stays diffable against the one it loaded.
class MSEffectIni {
public:
   bool load(const std::filesystem::path &path, std::string *errors = nullptr);
   bool save(const std::filesystem::path &path, std::string *errors = nullptr) const;
   bool parse(const std::string &text);
   std::string text() const;

   bool has(const std::string &section, const std::string &key) const;
   std::string get(const std::string &section, const std::string &key,
                   const std::string &fallback = std::string()) const;
   void set(const std::string &section, const std::string &key, const std::string &value);
   void remove(const std::string &section, const std::string &key);

   std::vector<std::string> sections() const;
   std::vector<std::pair<std::string, std::string>> keys(const std::string &section) const;

private:
   // Section name to ordered key/value pairs. The empty name is the unnamed
   // section at the top of the file.
   std::map<std::string, std::vector<std::pair<std::string, std::string>>> sections_;
};

#include "MSMenuPrefs.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace prismshade::menu {

namespace {

constexpr const char *kSection = "[Interface]";

int accent_byte(float component)
{
   float clamped = std::clamp(component, 0.0f, 1.0f);

   return static_cast<int>(clamped * 255.0f + 0.5f);
}

std::string_view trimmed(std::string_view text)
{
   while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r')) {
      text.remove_prefix(1);
   }

   while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
      text.remove_suffix(1);
   }

   return text;
}

bool parse_int(std::string_view value, int &out)
{
   std::string buffer(value);
   char *end = nullptr;
   long parsed = std::strtol(buffer.c_str(), &end, 10);
   bool consumed_everything = end != nullptr && *end == '\0' && !buffer.empty();

   if (!consumed_everything) {
      return false;
   }

   out = static_cast<int>(parsed);

   return true;
}

bool parse_float(std::string_view value, float &out)
{
   std::string buffer(value);
   char *end = nullptr;
   float parsed = std::strtof(buffer.c_str(), &end);
   bool consumed_everything = end != nullptr && *end == '\0' && !buffer.empty();

   if (!consumed_everything) {
      return false;
   }

   out = parsed;

   return true;
}

void apply_accent(std::string_view value, Prefs &prefs)
{
   int bytes[3] = {0, 0, 0};
   std::size_t component = 0;
   std::size_t start = 0;

   while (component < 3 && start <= value.size()) {
      std::size_t comma = value.find(',', start);
      std::string_view piece = trimmed(value.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start));

      if (!parse_int(piece, bytes[component])) {
         return;
      }

      component++;

      if (comma == std::string_view::npos) {
         break;
      }

      start = comma + 1;
   }

   if (component != 3) {
      return;
   }

   for (std::size_t index = 0; index < 3; index++) {
      prefs.accent[index] = static_cast<float>(std::clamp(bytes[index], 0, 255)) / 255.0f;
   }
}

void apply_key(std::string_view key, std::string_view value, Prefs &prefs)
{
   if (key == "accent") {
      apply_accent(value, prefs);
   } else if (key == "scale") {
      float scale = 0.0f;

      if (parse_float(value, scale)) {
         prefs.scale = std::clamp(scale, kMinScale, kMaxScale);
      }
   } else if (key == "drag_as_slider") {
      int flag = 0;

      if (parse_int(value, flag)) {
         prefs.drag_as_slider = flag != 0;
      }
   }
}

}

std::string serialize_prefs(const Prefs &prefs)
{
   char accent[32];
   std::snprintf(accent, sizeof(accent), "%d,%d,%d", accent_byte(prefs.accent[0]), accent_byte(prefs.accent[1]),
                 accent_byte(prefs.accent[2]));

   char scale[32];
   std::snprintf(scale, sizeof(scale), "%.2f", std::clamp(prefs.scale, kMinScale, kMaxScale));

   std::string text = kSection;
   text += "\naccent=";
   text += accent;
   text += "\nscale=";
   text += scale;
   text += "\ndrag_as_slider=";
   text += prefs.drag_as_slider ? "1" : "0";
   text += "\n";

   return text;
}

Prefs parse_prefs(std::string_view text)
{
   Prefs prefs;
   bool in_section = false;
   std::size_t start = 0;

   while (start < text.size()) {
      std::size_t newline = text.find('\n', start);
      std::string_view line = trimmed(text.substr(start, newline == std::string_view::npos ? std::string_view::npos : newline - start));
      start = newline == std::string_view::npos ? text.size() : newline + 1;

      bool is_comment = line.empty() || line.front() == ';' || line.front() == '#';

      if (is_comment) {
         continue;
      }

      if (line.front() == '[') {
         in_section = line == kSection;
         continue;
      }

      std::size_t equals = line.find('=');
      bool is_assignment = in_section && equals != std::string_view::npos;

      if (is_assignment) {
         apply_key(trimmed(line.substr(0, equals)), trimmed(line.substr(equals + 1)), prefs);
      }
   }

   return prefs;
}

bool load_prefs(const std::filesystem::path &path, Prefs &prefs)
{
   std::ifstream file(path, std::ios::binary);

   if (!file) {
      return false;
   }

   std::ostringstream text;
   text << file.rdbuf();
   prefs = parse_prefs(text.str());

   return true;
}

bool save_prefs(const std::filesystem::path &path, const Prefs &prefs)
{
   std::ofstream file(path, std::ios::binary | std::ios::trunc);

   if (!file) {
      return false;
   }

   file << serialize_prefs(prefs);

   return static_cast<bool>(file);
}

}

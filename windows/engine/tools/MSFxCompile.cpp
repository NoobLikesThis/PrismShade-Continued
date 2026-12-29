// prismfx-compile: compiles a PrismShade FX file the way the Direct3D 11 engine
// will, then reports what the effect declares. It exists so the compiler can
// be exercised without a game, a device or the overlay.

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "MSEffectCompiler.h"

namespace {

void print_usage() {
   std::puts(
      "usage: prismfx-compile <effect.fx> [options]\n"
      "  --width <n>        BUFFER_WIDTH handed to the effect (default 1920)\n"
      "  --height <n>       BUFFER_HEIGHT handed to the effect (default 1080)\n"
      "  --include <dir>    include directory (repeatable)\n"
      "  --define <name>=<value>\n"
      "                     preprocessor definition (repeatable)\n"
      "  --out <dir>        write <effect>.<entry>.dxbc and .asm\n"
      "  --quiet            print only errors\n"
      "  --no-optimize      compile with optimization disabled\n");
}

std::string type_text(const reshadefx::type &type) {
   const char *base = "?";

   switch (type.base) {
      case reshadefx::type::t_bool:
         base = "bool";
         break;
      case reshadefx::type::t_int:
         base = "int";
         break;
      case reshadefx::type::t_uint:
         base = "uint";
         break;
      case reshadefx::type::t_float:
         base = "float";
         break;
      case reshadefx::type::t_min16int:
         base = "min16int";
         break;
      case reshadefx::type::t_min16uint:
         base = "min16uint";
         break;
      case reshadefx::type::t_min16float:
         base = "min16float";
         break;
      default:
         break;
   }

   std::string text = base;

   if (type.rows > 1 && type.cols > 1) {
      text += std::to_string(type.rows) + "x" + std::to_string(type.cols);
   } else if (type.rows > 1) {
      text += std::to_string(type.rows);
   }

   if (type.array_length > 0) {
      text += "[" + std::to_string(type.array_length) + "]";
   }

   return text;
}

const char *shader_stage_text(reshadefx::shader_type type) {
   switch (type) {
      case reshadefx::shader_type::vertex:
         return "vs";
      case reshadefx::shader_type::pixel:
         return "ps";
      case reshadefx::shader_type::compute:
         return "cs";
      default:
         return "??";
   }
}

std::string file_token(std::string name) {
   for (char &character : name) {
      bool allowed = (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z')
         || (character >= '0' && character <= '9') || character == '_' || character == '-';
      if (!allowed) {
         character = '_';
      }
   }

   return name;
}

bool parse_dimension(const char *text, uint32_t &value) {
   if (text == nullptr || text[0] == '\0' || text[0] == '-') {
      return false;
   }

   char *end = nullptr;
   const unsigned long parsed = std::strtoul(text, &end, 10);
   const bool whole_text = end != text && end != nullptr && *end == '\0';
   const bool in_range = parsed >= 1 && parsed <= 65536;

   if (!whole_text || !in_range) {
      return false;
   }

   value = static_cast<uint32_t>(parsed);
   return true;
}

bool write_file(const std::filesystem::path &path, const std::string &bytes) {
   std::ofstream stream(path, std::ios::binary | std::ios::trunc);

   if (!stream) {
      return false;
   }

   stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));

   return static_cast<bool>(stream);
}

bool report(const MSEffectCompileResult &result, const std::filesystem::path &out) {
   bool written = true;

   for (const std::pair<std::string, std::string> &definition : result.used_definitions) {
      std::printf("definition: %s=%s\n", definition.first.c_str(), definition.second.c_str());
   }

   for (const std::pair<std::string, float> &constant : result.depth_constants) {
      std::printf("depth-constant: %s=%g\n", constant.first.c_str(), constant.second);
   }

   for (const std::string &name : result.unresolved_depth_definitions) {
      std::printf("depth-constant-unresolved: %s\n", name.c_str());
   }

   for (const reshadefx::texture &texture : result.module.textures) {
      std::printf("texture: %s %ux%ux%u format=%u levels=%u%s%s\n", texture.unique_name.c_str(),
                  texture.width, texture.height, texture.depth, static_cast<unsigned>(texture.format),
                  texture.levels, texture.render_target ? " render-target" : "",
                  texture.storage_access ? " storage" : "");
   }

   for (const reshadefx::sampler &sampler : result.module.samplers) {
      std::printf("sampler: %s texture=%s%s\n", sampler.unique_name.c_str(), sampler.texture_name.c_str(),
                  sampler.srgb ? " srgb" : "");
   }

   for (const reshadefx::uniform &uniform : result.module.uniforms) {
      std::printf("uniform: %s %s offset=%u size=%u\n", uniform.name.c_str(),
                  type_text(uniform.type).c_str(), uniform.offset, uniform.size);
   }

   for (const reshadefx::technique &technique : result.module.techniques) {
      std::printf("technique: %s passes=%zu\n", technique.name.c_str(), technique.passes.size());

      for (size_t index = 0; index < technique.passes.size(); index++) {
         const reshadefx::pass &pass = technique.passes[index];

         std::printf("  pass[%zu]: target=%s vs=%s ps=%s cs=%s draws=%u\n", index,
                     pass.render_target_names[0].empty() ? "backbuffer" : pass.render_target_names[0].c_str(),
                     pass.vs_entry_point.empty() ? "-" : pass.vs_entry_point.c_str(),
                     pass.ps_entry_point.empty() ? "-" : pass.ps_entry_point.c_str(),
                     pass.cs_entry_point.empty() ? "-" : pass.cs_entry_point.c_str(),
                     pass.num_vertices);
      }
   }

   for (const std::pair<std::string, MSEffectEntryPoint> &entry : result.entry_points) {
      std::printf("entry: %s %s %zu bytes\n", entry.first.c_str(), shader_stage_text(entry.second.type),
                  entry.second.bytecode.size());

      if (!out.empty()) {
         std::error_code error;
         std::filesystem::create_directories(out, error);

         if (error) {
            std::fprintf(stderr, "could not create output directory: %s\n", error.message().c_str());
            written = false;
            continue;
         }

         std::string token = file_token(entry.first);

         if (!write_file(out / (token + ".dxbc"), entry.second.bytecode)) {
            std::fprintf(stderr, "could not write %s\n", (out / (token + ".dxbc")).string().c_str());
            written = false;
         }

         if (!entry.second.assembly.empty()
             && !write_file(out / (token + ".asm"), entry.second.assembly)) {
            std::fprintf(stderr, "could not write %s\n", (out / (token + ".asm")).string().c_str());
            written = false;
         }
      }
   }

   return written;
}

}  // namespace

int main(int argc, char **argv) {
   if (argc < 2) {
      print_usage();
      return 1;
   }

   MSEffectCompileRequest request;
   std::filesystem::path output_directory;
   bool quiet = false;
   bool parsed_effect = false;

   for (int index = 1; index < argc; index++) {
      std::string argument = argv[index];

      if (argument == "--width" && index + 1 < argc) {
         if (!parse_dimension(argv[++index], request.buffer_width)) {
            std::fprintf(stderr, "invalid --width (expected 1..65536)\n");
            return 1;
         }
      } else if (argument == "--height" && index + 1 < argc) {
         if (!parse_dimension(argv[++index], request.buffer_height)) {
            std::fprintf(stderr, "invalid --height (expected 1..65536)\n");
            return 1;
         }
      } else if (argument == "--include" && index + 1 < argc) {
         request.include_paths.emplace_back(argv[++index]);
      } else if (argument == "--define" && index + 1 < argc) {
         std::string definition = argv[++index];
         size_t equals = definition.find('=');

         if (equals == std::string::npos) {
            request.definitions.emplace_back(definition, "1");
         } else {
            request.definitions.emplace_back(definition.substr(0, equals), definition.substr(equals + 1));
         }
      } else if (argument == "--out" && index + 1 < argc) {
         output_directory = argv[++index];
      } else if (argument == "--no-optimize") {
         request.optimization_level = -1;
      } else if (argument == "--quiet") {
         quiet = true;
      } else if (argument == "--help" || argument == "-h") {
         print_usage();
         return 0;
      } else if (!argument.empty() && argument[0] == '-') {
         std::fprintf(stderr, "unknown option: %s\n", argument.c_str());
         return 1;
      } else if (!parsed_effect) {
         request.source_file = argument;
         parsed_effect = true;
      } else {
         std::fprintf(stderr, "only one effect file may be given\n");
         return 1;
      }
   }

   if (!parsed_effect) {
      print_usage();
      return 1;
   }

   MSEffectCompileResult result = ms_effect_compile_on_large_stack(request);

   if (!result.errors.empty()) {
      std::fputs(result.errors.c_str(), stderr);
   }

   if (!result.success) {
      std::fprintf(stderr, "effect failed: %s\n", request.source_file.string().c_str());
      return 1;
   }

   if (!quiet) {
      std::printf("effect: %s\n", request.source_file.string().c_str());
      std::printf("status: ok preprocess=%.2fms parse=%.2fms d3d=%.2fms\n", result.preprocess_ms,
                  result.parse_ms, result.translate_ms);

      for (const std::filesystem::path &included : result.included_files) {
         std::printf("included: %s\n", included.string().c_str());
      }

      if (!report(result, output_directory)) {
         return 1;
      }
   }

   return 0;
}

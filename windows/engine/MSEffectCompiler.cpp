// Portions translated from PrismShade runtime.cpp (load_effect):
// Copyright (C) 2014 Patrick Mours
// SPDX-License-Identifier: BSD-3-Clause

#include "MSEffectCompiler.h"
#include "MSEffectPatch.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <memory>
#include <new>
#include <process.h>
#include <string>
#include <vector>
#include <windows.h>

#include "effect_codegen.hpp"
#include "effect_parser.hpp"
#include "effect_preprocessor.hpp"

namespace {

using Clock = std::chrono::steady_clock;

double elapsed_ms(Clock::time_point start) {
   return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void append_error(std::string &errors, const std::string &text) {
   if (text.empty()) {
      return;
   }

   errors += text;

   if (errors.back() != '\n') {
      errors += '\n';
   }
}

std::string trim(const std::string &text) {
   const char *whitespace = " \t\r\n";
   size_t first = text.find_first_not_of(whitespace);

   if (first == std::string::npos) {
      return std::string();
   }

   size_t last = text.find_last_not_of(whitespace);

   return text.substr(first, last - first + 1);
}

// The overlay lists only definitions an effect author means to be edited.
// Engine-provided macros, header guards and private names are hidden, exactly
// as PrismShade's own list hides them.
bool is_listed_definition(const std::string &name) {
   bool too_short = name.size() < 8;
   bool is_private = !name.empty() && name[0] == '_';
   bool is_engine_macro = name.compare(0, 7, "BUFFER_") == 0 || name.compare(0, 8, "RESHADE_") == 0;
   bool is_include_guard = name.find("INCLUDE_") != std::string::npos;

   return !(too_short || is_private || is_engine_macro || is_include_guard);
}

std::unique_ptr<reshadefx::codegen> make_hlsl_backend(bool performance_mode) {
   return std::unique_ptr<reshadefx::codegen>(
      reshadefx::create_codegen_hlsl(50, false, performance_mode));
}

// PrismShade rejects these after parsing, before any resource exists.
bool validate_module(const reshadefx::effect_module &module, std::string &errors) {
   bool valid = true;

   for (const reshadefx::texture &texture : module.textures) {
      bool semantic_is_written = !texture.semantic.empty()
         && (texture.render_target || texture.storage_access);

      if (semantic_is_written) {
         append_error(errors, "error: " + texture.unique_name
                                 + ": texture with a semantic used as a render target or storage");
         valid = false;
      }
   }

   return valid;
}

void warn_of_render_target_reads(const reshadefx::effect_module &module, std::string &errors) {
   for (const reshadefx::technique &technique : module.techniques) {
      for (size_t pass_index = 0; pass_index < technique.passes.size(); pass_index++) {
         const reshadefx::pass &pass = technique.passes[pass_index];
         std::vector<std::string> warned;

         for (const reshadefx::texture_binding &binding : pass.texture_bindings) {
            if (binding.index >= module.samplers.size()) {
               continue;
            }

            const std::string &texture = module.samplers[binding.index].texture_name;
            bool is_warned = std::find(warned.begin(), warned.end(), texture) != warned.end();

            if (is_warned || !ms_effect_pass_renders_to(pass, texture)) {
               continue;
            }

            warned.push_back(texture);
            append_error(errors, "warning: " + technique.name + " pass " + std::to_string(pass_index) + ": '"
                                    + texture + "' reads as zero in the pass that renders to it, as on Direct3D 11");
         }
      }
   }
}

// Folds a macro the way the effect's code would: its name, expanded by the
// effect's own preprocessor, initializes a float uniform in a separate parse,
// so (250*2), 500.0f and the name of another macro all give the number the
// effect used. Runs after the effect's parse, whose input it must not join.
bool fold_macro(reshadefx::preprocessor &preprocessor, const std::string &name, float &value) {
   size_t start = preprocessor.output().size();

   if (!preprocessor.append_string("uniform float MSMacroValue = " + name + ";\n")) {
      return false;
   }

   std::unique_ptr<reshadefx::codegen> backend = make_hlsl_backend(false);
   reshadefx::parser parser;

   if (!parser.parse(preprocessor.output().substr(start), backend.get())) {
      return false;
   }

   const std::vector<reshadefx::uniform> &uniforms = backend->module().uniforms;
   bool is_folded = uniforms.size() == 1 && uniforms[0].has_initializer_value && uniforms[0].type.is_scalar()
      && uniforms[0].type.is_floating_point();

   if (!is_folded || !std::isfinite(uniforms[0].initializer_value.as_float[0])) {
      return false;
   }

   value = uniforms[0].initializer_value.as_float[0];

   return true;
}

uint32_t renderer_id_for(const MSEffectCompileRequest &request) {
   char *override_text = nullptr;
   size_t override_size = 0;
   uint32_t renderer_id = request.renderer_id;

   if (_dupenv_s(&override_text, &override_size, "MS_FX_RENDERER_ID") == 0 && override_text != nullptr) {
      renderer_id = ms_effect_renderer_id_from_text(override_text, request.renderer_id);
      free(override_text);
   }

   return renderer_id;
}

void compile_into(const MSEffectCompileRequest &request, MSEffectCompileResult &result) {
   Clock::time_point start = Clock::now();

   reshadefx::preprocessor preprocessor;

   preprocessor.add_macro_definition("__RESHADE__", std::to_string(kMSEffectCompatibilityVersion));
   preprocessor.add_macro_definition("__RESHADE_PERMUTATION__", "0");
   preprocessor.add_macro_definition("__RESHADE_PERFORMANCE_MODE__", request.performance_mode ? "1" : "0");
   preprocessor.add_macro_definition("__VENDOR__", std::to_string(request.vendor_id));
   preprocessor.add_macro_definition("__DEVICE__", std::to_string(request.device_id));

   uint32_t renderer_id = renderer_id_for(request);

   preprocessor.add_macro_definition("__RENDERER__", std::to_string(renderer_id));
   preprocessor.add_macro_definition("__APPLICATION__", "0");
   preprocessor.add_macro_definition("BUFFER_WIDTH", std::to_string(request.buffer_width));
   preprocessor.add_macro_definition("BUFFER_HEIGHT", std::to_string(request.buffer_height));
   preprocessor.add_macro_definition("BUFFER_RCP_WIDTH", "(1.0 / BUFFER_WIDTH)");
   preprocessor.add_macro_definition("BUFFER_RCP_HEIGHT", "(1.0 / BUFFER_HEIGHT)");
   preprocessor.add_macro_definition("BUFFER_COLOR_SPACE", std::to_string(request.color_space));
   preprocessor.add_macro_definition("BUFFER_COLOR_FORMAT", std::to_string(request.color_format));
   preprocessor.add_macro_definition("BUFFER_COLOR_BIT_DEPTH", std::to_string(request.color_bit_depth));

   for (const std::pair<std::string, std::string> &definition : request.definitions) {
      if (definition.first.empty()) {
         continue;
      }

      preprocessor.add_macro_definition(definition.first,
                                        definition.second.empty() ? "1" : definition.second);
   }

   for (const std::filesystem::path &include_path : request.include_paths) {
      preprocessor.add_include_path(include_path);
   }

   // Conversion macros PrismShade adds for effects written against older versions.
   preprocessor.append_string(
      "#define tex2Doffset(s, coords, offset) tex2D(s, coords, offset)\n"
      "#define tex2Dlodoffset(s, coords, offset) tex2Dlod(s, coords, offset)\n"
      "#define tex2Dgather(s, t, c) tex2Dgather##c(s, t)\n"
      "#define tex2Dgatheroffset(s, t, o, c) tex2Dgather##c(s, t, o)\n"
      "#define tex2Dgather0 tex2DgatherR\n"
      "#define tex2Dgather1 tex2DgatherG\n"
      "#define tex2Dgather2 tex2DgatherB\n"
      "#define tex2Dgather3 tex2DgatherA\n");

   // Apply verified engine patches in memory when the file matches an upstream
   // community effect (leaving the .fx file on disk completely untouched).
   bool preprocessed = false;
   {
      std::ifstream stream(request.source_file, std::ios::binary);
      if (stream.good()) {
         std::string raw((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
         unsigned char *patched = nullptr;
         std::size_t patched_length = 0;
         const MSEffectPatchResult patch_result = ms_effect_patch(
            reinterpret_cast<const unsigned char *>(raw.data()), raw.size(),
            &patched, &patched_length);
         if (patch_result == MS_EFFECT_PATCH_APPLIED && patched != nullptr) {
            std::string changed(reinterpret_cast<const char *>(patched), patched_length);
            std::free(patched);
            changed.push_back('\n');
            if (changed.compare(0, 3, "\xEF\xBB\xBF") == 0) {
               changed.erase(0, 3);
            }
            preprocessed = preprocessor.append_string(std::move(changed), request.source_file);
         } else {
            if (patched != nullptr) {
               std::free(patched);
            }
            preprocessed = preprocessor.append_file(request.source_file);
         }
      } else {
         preprocessed = preprocessor.append_file(request.source_file);
      }
   }

   append_error(result.errors, preprocessor.errors());
   if (!preprocessed && result.errors.empty()) {
      append_error(result.errors, "error: could not open '" + request.source_file.string() + "'");
   }
   result.included_files = preprocessor.included_files();
   std::sort(result.included_files.begin(), result.included_files.end());

   std::vector<std::string> depth_macros;

   for (const std::pair<std::string, std::string> &definition : preprocessor.used_macro_definitions()) {
      if (is_listed_definition(definition.first)) {
         result.used_definitions.emplace_back(definition.first, trim(definition.second));
      }

      if (definition.first.compare(0, 14, "RESHADE_DEPTH_") == 0) {
         depth_macros.push_back(definition.first);
      }
   }

   std::sort(result.used_definitions.begin(), result.used_definitions.end());
   result.preprocess_ms = elapsed_ms(start);

   if (!preprocessed) {
      return;
   }

   start = Clock::now();

   // Debug names would put effect identifiers into the DXBC strings table for
   // no runtime gain, so the shipped bytecode keeps none.
   std::unique_ptr<reshadefx::codegen> backend(
      reshadefx::create_codegen_dxbc(50, false, request.performance_mode, request.optimization_level));
   reshadefx::parser parser;

   bool parsed = parser.parse(preprocessor.output(), backend.get());

   append_error(result.errors, parser.errors());
   result.module = backend->module();

   if (parsed) {
      for (const std::string &name : depth_macros) {
         float value = 0.0f;

         if (fold_macro(preprocessor, name, value)) {
            result.depth_constants.emplace_back(name, value);
         } else {
            result.unresolved_depth_definitions.push_back(name);
         }
      }
   }

   result.parse_ms = elapsed_ms(start);

   if (!parsed || !validate_module(result.module, result.errors)) {
      return;
   }

   warn_of_render_target_reads(result.module, result.errors);

   start = Clock::now();

   bool translated = true;

   for (const std::pair<std::string, reshadefx::shader_type> &entry : result.module.entry_points) {
      MSEffectEntryPoint entry_point;
      std::string assembly_errors;

      entry_point.name = entry.first;
      entry_point.type = entry.second;

      if (!backend->assemble_code_for_entry_point(entry.first, entry_point.bytecode,
                                                  entry_point.assembly, assembly_errors)) {
         append_error(result.errors, assembly_errors);
         append_error(result.errors, "error: " + entry.first + ": Direct3D compilation failed");
         translated = false;
         continue;
      }

      result.entry_points.emplace(entry.first, std::move(entry_point));
   }

   result.translate_ms = elapsed_ms(start);
   result.success = translated;
}

}  // namespace

uint32_t ms_effect_renderer_id_from_text(const char *text, uint32_t fallback) {
   constexpr unsigned long kLargestRendererId = 0xfffff;

   if (text == nullptr || text[0] == '\0') {
      return fallback;
   }

   char *end = nullptr;
   bool is_hex = text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
   unsigned long value = std::strtoul(text, &end, is_hex ? 16 : 10);
   bool whole_text = end != text && *end == '\0';
   bool in_range = value >= 1 && value <= kLargestRendererId;

   return whole_text && in_range && text[0] != '-' ? static_cast<uint32_t>(value) : fallback;
}

MSEffectCompileResult ms_effect_compile(const MSEffectCompileRequest &request) {
   MSEffectCompileResult result;

   try {
      compile_into(request, result);
   } catch (const std::bad_alloc &) {
      result.success = false;
      append_error(result.errors, "error: ran out of memory while compiling the effect");
   } catch (const std::exception &failure) {
      result.success = false;
      append_error(result.errors, std::string("error: internal compiler error: ") + failure.what());
   } catch (...) {
      result.success = false;
      append_error(result.errors, "error: internal compiler error");
   }

   return result;
}

namespace {

constexpr size_t kCompilerStackBytes = 64u * 1024u * 1024u;
constexpr DWORD kCompilerTimeoutMs = 30000;

// The request lives in the heap job instead of on the caller's stack: a
// timed-out worker may still be reading it after the caller returns. The
// worker holds a reference to this module until it exits, so an abandoned
// thread cannot execute unmapped code if the host unloads the engine.
struct StackJob {
   MSEffectCompileRequest request;
   MSEffectCompileResult result;
   std::atomic<int> state{0};  // 0 running, 1 finished, 2 abandoned
   HMODULE module = nullptr;
};

unsigned __stdcall run_stack_job(void *argument) {
   StackJob *job = static_cast<StackJob *>(argument);

   try {
      job->result = ms_effect_compile(job->request);
   } catch (const std::bad_alloc &) {
      job->result = MSEffectCompileResult{};
      job->result.success = false;
      job->result.errors = "error: ran out of memory while compiling the effect\n";
   } catch (const std::exception &failure) {
      job->result = MSEffectCompileResult{};
      job->result.success = false;
      job->result.errors = std::string("error: internal compiler error: ") + failure.what() + "\n";
   } catch (...) {
      job->result = MSEffectCompileResult{};
      job->result.success = false;
      job->result.errors = "error: internal compiler error\n";
   }

   int running = 0;

   if (!job->state.compare_exchange_strong(running, 1, std::memory_order_acq_rel)) {
      // The caller timed out and abandoned the job; reclaim it and exit through
      // the module reference taken before the thread was started. Exiting here
      // never returns into code a host could unload after the last reference.
      HMODULE module = job->module;
      delete job;

      if (module != nullptr) {
         FreeLibraryAndExitThread(module, 0);
      }
   }

   return 0;
}

}  // namespace

MSEffectCompileResult ms_effect_compile_on_large_stack(const MSEffectCompileRequest &request) {
   MSEffectCompileResult timeout_result;

   std::unique_ptr<StackJob> job;
   try {
      job = std::make_unique<StackJob>();
      job->request = request;
   } catch (const std::bad_alloc &) {
      timeout_result.errors = "error: ran out of memory while preparing the compiler job\n";
      return timeout_result;
   }

   HMODULE module = nullptr;
   bool referenced = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                        reinterpret_cast<LPCWSTR>(&run_stack_job), &module) != FALSE;
   job->module = referenced ? module : nullptr;

   // _beginthreadex reserves the stack and commits pages as they are used, so
   // the 64 MiB costs address space, not memory.
   uintptr_t thread = _beginthreadex(nullptr, static_cast<unsigned>(kCompilerStackBytes), run_stack_job,
                                     job.get(), 0, nullptr);

   if (thread == 0) {
      if (job->module != nullptr) {
         FreeLibrary(job->module);
      }
      timeout_result.errors = "error: could not start a compiler thread\n";

      return timeout_result;
   }

   HANDLE handle = reinterpret_cast<HANDLE>(thread);
   const DWORD wait = WaitForSingleObject(handle, kCompilerTimeoutMs);
   StackJob *raw = job.release();

   if (wait == WAIT_OBJECT_0) {
      CloseHandle(handle);
      HMODULE job_module = raw->module;
      MSEffectCompileResult result = std::move(raw->result);
      delete raw;
      if (job_module != nullptr) {
         FreeLibrary(job_module);
      }
      return result;
   }

   // The worker publishes state 1 immediately before returning. If it already
   // did, the job is ours to read and delete; if it is still running, state 2
   // tells the worker to delete it when (if) it finishes.
   const int previous = raw->state.exchange(2, std::memory_order_acq_rel);

   if (previous == 1) {
      // The worker has finished its work and is only returning from the thread
      // entry point; let it leave our code before releasing the module.
      WaitForSingleObject(handle, INFINITE);
      CloseHandle(handle);
      HMODULE job_module = raw->module;
      MSEffectCompileResult result = std::move(raw->result);
      delete raw;

      if (job_module != nullptr) {
         FreeLibrary(job_module);
      }

      return result;
   }

   CloseHandle(handle);
   timeout_result.errors = "error: the effect compiler timed out\n";
   return timeout_result;
}

bool ms_effect_pass_renders_to(const reshadefx::pass &pass, const std::string &texture_name) {
   // PrismShade binds the render targets from slot 0 up to the first empty one, and a pass whose
   // slot 0 is empty draws to the back buffer alone. A name after a gap is never bound.
   for (const std::string &target : pass.render_target_names) {
      if (target.empty()) {
         break;
      }

      if (target == texture_name) {
         return true;
      }
   }

   return false;
}

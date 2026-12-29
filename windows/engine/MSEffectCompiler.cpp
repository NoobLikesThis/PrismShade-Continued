// Portions translated from PrismShade runtime.cpp (load_effect):
// Copyright (C) 2014 Patrick Mours
// SPDX-License-Identifier: BSD-3-Clause

#include "MSEffectCompiler.h"
#include "MSEffectPatch.h"

#include <algorithm>
#include <atomic>
#include <cctype>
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
#include <system_error>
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

bool text_linearizes_depth(const std::string &raw) {
   auto contains_ci = [&](const char *needle) {
      const size_t nlen = std::strlen(needle);
      if (nlen == 0 || raw.size() < nlen) return false;
      for (size_t i = 0; i + nlen <= raw.size(); ++i) {
         size_t j = 0;
         for (; j < nlen; ++j) {
            unsigned char c = static_cast<unsigned char>(raw[i + j]);
            if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
            if (static_cast<char>(c) != needle[j]) break;
         }
         if (j == nlen) return true;
      }
      return false;
   };
   return contains_ci("getlinearizeddepth")
      || contains_ci("linearizeddepth")
      || contains_ci("linear_depth")
      || contains_ci("reshade_depth_linearization_far_plane");
}

bool read_file_fast(const std::filesystem::path &path, std::string &out) {
   std::ifstream stream(path, std::ios::binary | std::ios::ate);
   if (!stream.good()) {
      return false;
   }
   const std::streamoff size = stream.tellg();
   if (size < 0) {
      return false;
   }
   out.resize(static_cast<size_t>(size));
   stream.seekg(0, std::ios::beg);
   if (size > 0 && !stream.read(out.data(), size)) {
      out.clear();
      return false;
   }
   return true;
}

// -----------------------------------------------------------------------------
// Compiled Effect Binary Disk Cache
// -----------------------------------------------------------------------------

constexpr uint32_t kCacheMagic = 0x43584653u;  // "SFXC"
constexpr uint32_t kCacheFormatVersion = 1u;
// Bump when MSEffectPatch rules, hash inputs, or compatibility macros change.
constexpr uint32_t kCacheEngineEpoch = 202612261u;

struct Hash128 {
   uint64_t lo = 14695981039346656037ull;
   uint64_t hi = 0x9e3779b97f4a7c15ull;

   void mix_bytes(const void *data, size_t bytes) {
      const auto *p = static_cast<const uint8_t *>(data);
      for (size_t i = 0; i < bytes; ++i) {
         lo ^= p[i];
         lo *= 1099511628211ull;
         hi ^= static_cast<uint64_t>(p[i]) + 0x9e3779b97f4a7c15ull + (hi << 6) + (hi >> 2);
         hi *= 0xbf58476d1ce4e5b9ull;
      }
   }

   void mix_u32(uint32_t v) { mix_bytes(&v, sizeof(v)); }
   void mix_u64(uint64_t v) { mix_bytes(&v, sizeof(v)); }
   void mix_str(const std::string &s) {
      const uint32_t len = static_cast<uint32_t>(s.size());
      mix_u32(len);
      if (len > 0) mix_bytes(s.data(), len);
   }
};

Hash128 compute_request_hash(const MSEffectCompileRequest &request, uint32_t renderer_id) {
   Hash128 h;
   h.mix_u32(kCacheFormatVersion);
   h.mix_u32(kCacheEngineEpoch);
   h.mix_u32(kMSEffectCompatibilityVersion);
   std::string src_u8 = request.source_file.u8string();
   for (char &ch : src_u8) {
      if (ch == '\\') ch = '/';
      if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
   }
   h.mix_str(src_u8);
   h.mix_u32(request.buffer_width);
   h.mix_u32(request.buffer_height);
   h.mix_u32(request.color_format);
   h.mix_u32(request.color_space);
   h.mix_u32(request.color_bit_depth);
   h.mix_u32(request.vendor_id);
   h.mix_u32(request.device_id);
   h.mix_u32(renderer_id);
   h.mix_u32(request.performance_mode ? 1u : 0u);
   h.mix_u32(static_cast<uint32_t>(request.optimization_level));
   h.mix_u32(request.want_assembly ? 1u : 0u);
   // Include search path order affects which overriding .fxh header resolves an #include.
   h.mix_u32(static_cast<uint32_t>(request.include_paths.size()));
   for (const std::filesystem::path &inc : request.include_paths) {
      std::string inc_u8 = inc.u8string();
      for (char &ch : inc_u8) {
         if (ch == '\\') ch = '/';
         if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
      }
      h.mix_str(inc_u8);
   }
   h.mix_u32(static_cast<uint32_t>(request.definitions.size()));
   for (const auto &def : request.definitions) {
      h.mix_str(def.first);
      h.mix_str(def.second);
   }
   return h;
}

std::filesystem::path cache_file_path(const MSEffectCompileRequest &request, const Hash128 &hash) {
   std::string stem = request.source_file.stem().u8string();
   for (char &ch : stem) {
      const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
         || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
      if (!ok) ch = '_';
   }
   if (stem.size() > 32) stem.resize(32);
   char suffix[48]{};
   std::snprintf(suffix, sizeof(suffix), "_%016llx%016llx.psfx",
                 static_cast<unsigned long long>(hash.hi),
                 static_cast<unsigned long long>(hash.lo));
   return request.cache_directory / (stem + suffix);
}

struct BinWriter {
   std::vector<uint8_t> buf;

   template <typename T>
   void pod(const T &v) {
      const size_t at = buf.size();
      buf.resize(at + sizeof(T));
      std::memcpy(buf.data() + at, &v, sizeof(T));
   }
   void u8(uint8_t v) { buf.push_back(v); }
   void u16(uint16_t v) { pod(v); }
   void u32(uint32_t v) { pod(v); }
   void u64(uint64_t v) { pod(v); }
   void i64(int64_t v) { pod(v); }
   void f32(float v) { pod(v); }
   void str(const std::string &s) {
      u32(static_cast<uint32_t>(s.size()));
      if (!s.empty()) {
         const size_t at = buf.size();
         buf.resize(at + s.size());
         std::memcpy(buf.data() + at, s.data(), s.size());
      }
   }
   void write_type(const reshadefx::type &t) {
      u32(static_cast<uint32_t>(t.base));
      u32(t.rows);
      u32(t.cols);
      u32(t.qualifiers);
      u32(t.array_length);
      u32(t.struct_definition);
   }
   void write_constant(const reshadefx::constant &c) {
      for (int i = 0; i < 16; ++i) u32(c.as_uint[i]);
      str(c.string_data);
      u32(static_cast<uint32_t>(c.array_data.size()));
      for (const reshadefx::constant &elem : c.array_data) {
         write_constant(elem);
      }
   }
   void write_annotations(const std::vector<reshadefx::annotation> &anns) {
      u32(static_cast<uint32_t>(anns.size()));
      for (const reshadefx::annotation &a : anns) {
         write_type(a.type);
         str(a.name);
         write_constant(a.value);
      }
   }
};

struct BinReader {
   const uint8_t *data = nullptr;
   size_t size = 0;
   size_t pos = 0;
   bool ok = true;

   template <typename T>
   T pod() {
      T v{};
      if (!ok || pos + sizeof(T) > size) {
         ok = false;
         return v;
      }
      std::memcpy(&v, data + pos, sizeof(T));
      pos += sizeof(T);
      return v;
   }
   uint8_t u8() { return pod<uint8_t>(); }
   uint16_t u16() { return pod<uint16_t>(); }
   uint32_t u32() { return pod<uint32_t>(); }
   uint64_t u64() { return pod<uint64_t>(); }
   int64_t i64() { return pod<int64_t>(); }
   float f32() { return pod<float>(); }
   std::string str() {
      const uint32_t len = u32();
      if (!ok || pos + len > size) {
         ok = false;
         return {};
      }
      std::string s(reinterpret_cast<const char *>(data + pos), len);
      pos += len;
      return s;
   }
   reshadefx::type read_type() {
      reshadefx::type t{};
      t.base = static_cast<reshadefx::type::datatype>(u32());
      t.rows = u32();
      t.cols = u32();
      t.qualifiers = u32();
      t.array_length = u32();
      t.struct_definition = u32();
      return t;
   }
   reshadefx::constant read_constant(int depth = 0) {
      reshadefx::constant c{};
      if (depth > 8) { ok = false; return c; }
      for (int i = 0; i < 16; ++i) c.as_uint[i] = u32();
      c.string_data = str();
      const uint32_t count = u32();
      if (!ok || count > 65536u) { ok = false; return c; }
      c.array_data.reserve(count);
      for (uint32_t i = 0; i < count && ok; ++i) {
         c.array_data.push_back(read_constant(depth + 1));
      }
      return c;
   }
   std::vector<reshadefx::annotation> read_annotations() {
      const uint32_t count = u32();
      std::vector<reshadefx::annotation> anns;
      if (!ok || count > 4096u) { ok = false; return anns; }
      anns.reserve(count);
      for (uint32_t i = 0; i < count && ok; ++i) {
         reshadefx::annotation a;
         a.type = read_type();
         a.name = str();
         a.value = read_constant();
         anns.push_back(std::move(a));
      }
      return anns;
   }
};

bool file_stamp(const std::filesystem::path &path, uint64_t &file_size, int64_t &mtime_ticks) {
   std::error_code ec;
   const uintmax_t sz = std::filesystem::file_size(path, ec);
   if (ec) return false;
   const auto wt = std::filesystem::last_write_time(path, ec);
   if (ec) return false;
   file_size = static_cast<uint64_t>(sz);
   mtime_ticks = static_cast<int64_t>(wt.time_since_epoch().count());
   return true;
}

bool try_load_cache(const MSEffectCompileRequest &request, uint32_t renderer_id,
                    MSEffectCompileResult &result) {
   if (request.cache_directory.empty() || request.source_file.empty()) {
      return false;
   }
   const Hash128 req_hash = compute_request_hash(request, renderer_id);
   const std::filesystem::path path = cache_file_path(request, req_hash);
   std::string raw;
   if (!read_file_fast(path, raw) || raw.size() < 32) {
      return false;
   }

   BinReader r{reinterpret_cast<const uint8_t *>(raw.data()), raw.size(), 0, true};
   if (r.u32() != kCacheMagic || r.u32() != kCacheFormatVersion) return false;
   if (r.u64() != req_hash.lo || r.u64() != req_hash.hi) return false;

   // Verify every source/included file still has the exact same size & mtime.
   const uint32_t dep_count = r.u32();
   if (!r.ok || dep_count == 0 || dep_count > 4096u) return false;
   std::vector<std::filesystem::path> included;
   included.reserve(dep_count);
   for (uint32_t i = 0; i < dep_count; ++i) {
      const std::string dep_u8 = r.str();
      const uint64_t expected_size = r.u64();
      const int64_t expected_mtime = r.i64();
      if (!r.ok) return false;
      const std::filesystem::path dep_path = std::filesystem::u8path(dep_u8);
      uint64_t actual_size = 0;
      int64_t actual_mtime = 0;
      if (!file_stamp(dep_path, actual_size, actual_mtime)
          || actual_size != expected_size || actual_mtime != expected_mtime) {
         return false;
      }
      included.push_back(dep_path);
   }

   MSEffectCompileResult loaded;
   loaded.success = true;
   loaded.from_cache = true;
   loaded.included_files = std::move(included);
   loaded.source_linearizes_depth = r.u8() != 0;
   loaded.errors = r.str();

   // used_definitions
   const uint32_t used_def_count = r.u32();
   if (!r.ok || used_def_count > 4096u) return false;
   loaded.used_definitions.reserve(used_def_count);
   for (uint32_t i = 0; i < used_def_count && r.ok; ++i) {
      std::string k = r.str();
      std::string v = r.str();
      loaded.used_definitions.emplace_back(std::move(k), std::move(v));
   }

   // depth_constants
   const uint32_t dc_count = r.u32();
   if (!r.ok || dc_count > 256u) return false;
   loaded.depth_constants.reserve(dc_count);
   for (uint32_t i = 0; i < dc_count && r.ok; ++i) {
      std::string k = r.str();
      const float v = r.f32();
      loaded.depth_constants.emplace_back(std::move(k), v);
   }

   // unresolved_depth_definitions
   const uint32_t udc_count = r.u32();
   if (!r.ok || udc_count > 256u) return false;
   loaded.unresolved_depth_definitions.reserve(udc_count);
   for (uint32_t i = 0; i < udc_count && r.ok; ++i) {
      loaded.unresolved_depth_definitions.push_back(r.str());
   }

   // module.textures
   reshadefx::effect_module &m = loaded.module;
   m.total_uniform_size = r.u32();
   const uint32_t tex_count = r.u32();
   if (!r.ok || tex_count > 4096u) return false;
   m.textures.reserve(tex_count);
   for (uint32_t i = 0; i < tex_count && r.ok; ++i) {
      reshadefx::texture t{};
      t.width = r.u32();
      t.height = r.u32();
      t.depth = r.u16();
      t.levels = r.u16();
      t.type = static_cast<reshadefx::texture_type>(r.u8());
      t.format = static_cast<reshadefx::texture_format>(r.u8());
      t.id = r.u32();
      t.name = r.str();
      t.unique_name = r.str();
      t.semantic = r.str();
      t.annotations = r.read_annotations();
      t.render_target = r.u8() != 0;
      t.storage_access = r.u8() != 0;
      t.semantic_binding = r.u32();
      m.textures.push_back(std::move(t));
   }

   // module.samplers
   const uint32_t samp_count = r.u32();
   if (!r.ok || samp_count > 4096u) return false;
   m.samplers.reserve(samp_count);
   for (uint32_t i = 0; i < samp_count && r.ok; ++i) {
      reshadefx::sampler s{};
      s.filter = static_cast<reshadefx::filter_mode>(r.u8());
      s.address_u = static_cast<reshadefx::texture_address_mode>(r.u8());
      s.address_v = static_cast<reshadefx::texture_address_mode>(r.u8());
      s.address_w = static_cast<reshadefx::texture_address_mode>(r.u8());
      s.min_lod = r.f32();
      s.max_lod = r.f32();
      s.lod_bias = r.f32();
      s.type = r.read_type();
      s.id = r.u32();
      s.name = r.str();
      s.unique_name = r.str();
      s.texture_name = r.str();
      s.annotations = r.read_annotations();
      s.srgb = r.u8() != 0;
      m.samplers.push_back(std::move(s));
   }

   // module.storages
   const uint32_t stor_count = r.u32();
   if (!r.ok || stor_count > 4096u) return false;
   m.storages.reserve(stor_count);
   for (uint32_t i = 0; i < stor_count && r.ok; ++i) {
      reshadefx::storage s{};
      s.level = r.u16();
      s.type = r.read_type();
      s.id = r.u32();
      s.name = r.str();
      s.unique_name = r.str();
      s.texture_name = r.str();
      m.storages.push_back(std::move(s));
   }

   // module.uniforms
   const uint32_t uni_count = r.u32();
   if (!r.ok || uni_count > 16384u) return false;
   m.uniforms.reserve(uni_count);
   for (uint32_t i = 0; i < uni_count && r.ok; ++i) {
      reshadefx::uniform u{};
      u.type = r.read_type();
      u.name = r.str();
      u.unique_name = r.str();
      u.size = r.u32();
      u.offset = r.u32();
      u.annotations = r.read_annotations();
      u.has_initializer_value = r.u8() != 0;
      if (u.has_initializer_value) {
         u.initializer_value = r.read_constant();
      }
      m.uniforms.push_back(std::move(u));
   }

   // module.techniques
   const uint32_t tech_count = r.u32();
   if (!r.ok || tech_count > 4096u) return false;
   m.techniques.reserve(tech_count);
   for (uint32_t i = 0; i < tech_count && r.ok; ++i) {
      reshadefx::technique tech{};
      tech.name = r.str();
      tech.annotations = r.read_annotations();
      const uint32_t pass_count = r.u32();
      if (!r.ok || pass_count > 1024u) return false;
      tech.passes.reserve(pass_count);
      for (uint32_t p = 0; p < pass_count && r.ok; ++p) {
         reshadefx::pass pass{};
         pass.name = r.str();
         for (int k = 0; k < 8; ++k) pass.render_target_names[k] = r.str();
         pass.vs_entry_point = r.str();
         pass.ps_entry_point = r.str();
         pass.cs_entry_point = r.str();
         pass.generate_mipmaps = r.u8() != 0;
         pass.clear_render_targets = r.u8() != 0;
         for (int k = 0; k < 8; ++k) {
            pass.blend_enable[k] = r.u8() != 0;
            pass.source_color_blend_factor[k] = static_cast<reshadefx::blend_factor>(r.u8());
            pass.dest_color_blend_factor[k] = static_cast<reshadefx::blend_factor>(r.u8());
            pass.color_blend_op[k] = static_cast<reshadefx::blend_op>(r.u8());
            pass.source_alpha_blend_factor[k] = static_cast<reshadefx::blend_factor>(r.u8());
            pass.dest_alpha_blend_factor[k] = static_cast<reshadefx::blend_factor>(r.u8());
            pass.alpha_blend_op[k] = static_cast<reshadefx::blend_op>(r.u8());
            pass.render_target_write_mask[k] = r.u8();
         }
         pass.srgb_write_enable = r.u8() != 0;
         pass.stencil_enable = r.u8() != 0;
         pass.stencil_read_mask = r.u8();
         pass.stencil_write_mask = r.u8();
         pass.stencil_reference_value = r.u8();
         pass.stencil_comparison_func = static_cast<reshadefx::stencil_func>(r.u8());
         pass.stencil_pass_op = static_cast<reshadefx::stencil_op>(r.u8());
         pass.stencil_fail_op = static_cast<reshadefx::stencil_op>(r.u8());
         pass.stencil_depth_fail_op = static_cast<reshadefx::stencil_op>(r.u8());
         pass.topology = static_cast<reshadefx::primitive_topology>(r.u8());
         pass.num_vertices = r.u32();
         pass.viewport_width = r.u32();
         pass.viewport_height = r.u32();
         pass.viewport_dispatch_z = r.u32();

         const uint32_t tb_count = r.u32();
         if (!r.ok || tb_count > 1024u) return false;
         pass.texture_bindings.reserve(tb_count);
         for (uint32_t b = 0; b < tb_count && r.ok; ++b) {
            reshadefx::texture_binding tb{};
            tb.index = static_cast<size_t>(r.u32());
            tb.entry_point_binding = r.u32();
            tb.srgb = r.u8() != 0;
            pass.texture_bindings.push_back(tb);
         }
         const uint32_t sb_count = r.u32();
         if (!r.ok || sb_count > 1024u) return false;
         pass.sampler_bindings.reserve(sb_count);
         for (uint32_t b = 0; b < sb_count && r.ok; ++b) {
            reshadefx::sampler_binding sb{};
            sb.index = static_cast<size_t>(r.u32());
            sb.entry_point_binding = r.u32();
            pass.sampler_bindings.push_back(sb);
         }
         const uint32_t ub_count = r.u32();
         if (!r.ok || ub_count > 1024u) return false;
         pass.storage_bindings.reserve(ub_count);
         for (uint32_t b = 0; b < ub_count && r.ok; ++b) {
            reshadefx::storage_binding ub{};
            ub.index = static_cast<size_t>(r.u32());
            ub.entry_point_binding = r.u32();
            pass.storage_bindings.push_back(ub);
         }
         tech.passes.push_back(std::move(pass));
      }
      m.techniques.push_back(std::move(tech));
   }

   // module.entry_points + compiled entry_points
   const uint32_t ep_count = r.u32();
   if (!r.ok || ep_count > 4096u) return false;
   m.entry_points.reserve(ep_count);
   loaded.entry_points.reserve(ep_count);
   for (uint32_t i = 0; i < ep_count && r.ok; ++i) {
      MSEffectEntryPoint ep{};
      ep.name = r.str();
      ep.type = static_cast<reshadefx::shader_type>(r.u8());
      ep.bytecode = r.str();
      ep.assembly = r.str();
      m.entry_points.emplace_back(ep.name, ep.type);
      loaded.entry_points.emplace(ep.name, std::move(ep));
   }

   if (!r.ok || r.pos != r.size) {
      return false;
   }

   result = std::move(loaded);
   return true;
}

void save_cache(const MSEffectCompileRequest &request, uint32_t renderer_id,
                const MSEffectCompileResult &result) {
   if (!result.success || request.cache_directory.empty() || request.source_file.empty()) {
      return;
   }
   std::error_code ec;
   std::filesystem::create_directories(request.cache_directory, ec);
   if (ec) return;

   const Hash128 req_hash = compute_request_hash(request, renderer_id);

   // Collect unique dependency stamps (source file + all included files).
   std::vector<std::filesystem::path> deps = result.included_files;
   deps.push_back(request.source_file);
   std::sort(deps.begin(), deps.end());
   deps.erase(std::unique(deps.begin(), deps.end()), deps.end());

   struct StampEntry {
      std::string path_u8;
      uint64_t size = 0;
      int64_t mtime = 0;
   };
   std::vector<StampEntry> stamps;
   stamps.reserve(deps.size());
   for (const std::filesystem::path &dep : deps) {
      StampEntry se{};
      if (!file_stamp(dep, se.size, se.mtime)) {
         return;
      }
      se.path_u8 = dep.u8string();
      stamps.push_back(std::move(se));
   }

   BinWriter w;
   w.buf.reserve(64 * 1024);
   w.u32(kCacheMagic);
   w.u32(kCacheFormatVersion);
   w.u64(req_hash.lo);
   w.u64(req_hash.hi);

   w.u32(static_cast<uint32_t>(stamps.size()));
   for (const StampEntry &se : stamps) {
      w.str(se.path_u8);
      w.u64(se.size);
      w.i64(se.mtime);
   }

   w.u8(result.source_linearizes_depth ? 1u : 0u);
   w.str(result.errors);

   w.u32(static_cast<uint32_t>(result.used_definitions.size()));
   for (const auto &d : result.used_definitions) {
      w.str(d.first);
      w.str(d.second);
   }
   w.u32(static_cast<uint32_t>(result.depth_constants.size()));
   for (const auto &dc : result.depth_constants) {
      w.str(dc.first);
      w.f32(dc.second);
   }
   w.u32(static_cast<uint32_t>(result.unresolved_depth_definitions.size()));
   for (const auto &u : result.unresolved_depth_definitions) {
      w.str(u);
   }

   const reshadefx::effect_module &m = result.module;
   w.u32(m.total_uniform_size);

   w.u32(static_cast<uint32_t>(m.textures.size()));
   for (const reshadefx::texture &t : m.textures) {
      w.u32(t.width);
      w.u32(t.height);
      w.u16(t.depth);
      w.u16(t.levels);
      w.u8(static_cast<uint8_t>(t.type));
      w.u8(static_cast<uint8_t>(t.format));
      w.u32(t.id);
      w.str(t.name);
      w.str(t.unique_name);
      w.str(t.semantic);
      w.write_annotations(t.annotations);
      w.u8(t.render_target ? 1u : 0u);
      w.u8(t.storage_access ? 1u : 0u);
      w.u32(t.semantic_binding);
   }

   w.u32(static_cast<uint32_t>(m.samplers.size()));
   for (const reshadefx::sampler &s : m.samplers) {
      w.u8(static_cast<uint8_t>(s.filter));
      w.u8(static_cast<uint8_t>(s.address_u));
      w.u8(static_cast<uint8_t>(s.address_v));
      w.u8(static_cast<uint8_t>(s.address_w));
      w.f32(s.min_lod);
      w.f32(s.max_lod);
      w.f32(s.lod_bias);
      w.write_type(s.type);
      w.u32(s.id);
      w.str(s.name);
      w.str(s.unique_name);
      w.str(s.texture_name);
      w.write_annotations(s.annotations);
      w.u8(s.srgb ? 1u : 0u);
   }

   w.u32(static_cast<uint32_t>(m.storages.size()));
   for (const reshadefx::storage &s : m.storages) {
      w.u16(s.level);
      w.write_type(s.type);
      w.u32(s.id);
      w.str(s.name);
      w.str(s.unique_name);
      w.str(s.texture_name);
   }

   w.u32(static_cast<uint32_t>(m.uniforms.size()));
   for (const reshadefx::uniform &u : m.uniforms) {
      w.write_type(u.type);
      w.str(u.name);
      w.str(u.unique_name);
      w.u32(u.size);
      w.u32(u.offset);
      w.write_annotations(u.annotations);
      w.u8(u.has_initializer_value ? 1u : 0u);
      if (u.has_initializer_value) {
         w.write_constant(u.initializer_value);
      }
   }

   w.u32(static_cast<uint32_t>(m.techniques.size()));
   for (const reshadefx::technique &tech : m.techniques) {
      w.str(tech.name);
      w.write_annotations(tech.annotations);
      w.u32(static_cast<uint32_t>(tech.passes.size()));
      for (const reshadefx::pass &pass : tech.passes) {
         w.str(pass.name);
         for (int k = 0; k < 8; ++k) w.str(pass.render_target_names[k]);
         w.str(pass.vs_entry_point);
         w.str(pass.ps_entry_point);
         w.str(pass.cs_entry_point);
         w.u8(pass.generate_mipmaps ? 1u : 0u);
         w.u8(pass.clear_render_targets ? 1u : 0u);
         for (int k = 0; k < 8; ++k) {
            w.u8(pass.blend_enable[k] ? 1u : 0u);
            w.u8(static_cast<uint8_t>(pass.source_color_blend_factor[k]));
            w.u8(static_cast<uint8_t>(pass.dest_color_blend_factor[k]));
            w.u8(static_cast<uint8_t>(pass.color_blend_op[k]));
            w.u8(static_cast<uint8_t>(pass.source_alpha_blend_factor[k]));
            w.u8(static_cast<uint8_t>(pass.dest_alpha_blend_factor[k]));
            w.u8(static_cast<uint8_t>(pass.alpha_blend_op[k]));
            w.u8(pass.render_target_write_mask[k]);
         }
         w.u8(pass.srgb_write_enable ? 1u : 0u);
         w.u8(pass.stencil_enable ? 1u : 0u);
         w.u8(pass.stencil_read_mask);
         w.u8(pass.stencil_write_mask);
         w.u8(pass.stencil_reference_value);
         w.u8(static_cast<uint8_t>(pass.stencil_comparison_func));
         w.u8(static_cast<uint8_t>(pass.stencil_pass_op));
         w.u8(static_cast<uint8_t>(pass.stencil_fail_op));
         w.u8(static_cast<uint8_t>(pass.stencil_depth_fail_op));
         w.u8(static_cast<uint8_t>(pass.topology));
         w.u32(pass.num_vertices);
         w.u32(pass.viewport_width);
         w.u32(pass.viewport_height);
         w.u32(pass.viewport_dispatch_z);

         w.u32(static_cast<uint32_t>(pass.texture_bindings.size()));
         for (const reshadefx::texture_binding &tb : pass.texture_bindings) {
            w.u32(static_cast<uint32_t>(tb.index));
            w.u32(tb.entry_point_binding);
            w.u8(tb.srgb ? 1u : 0u);
         }
         w.u32(static_cast<uint32_t>(pass.sampler_bindings.size()));
         for (const reshadefx::sampler_binding &sb : pass.sampler_bindings) {
            w.u32(static_cast<uint32_t>(sb.index));
            w.u32(sb.entry_point_binding);
         }
         w.u32(static_cast<uint32_t>(pass.storage_bindings.size()));
         for (const reshadefx::storage_binding &ub : pass.storage_bindings) {
            w.u32(static_cast<uint32_t>(ub.index));
            w.u32(ub.entry_point_binding);
         }
      }
   }

   w.u32(static_cast<uint32_t>(m.entry_points.size()));
   for (const auto &ep_meta : m.entry_points) {
      auto it = result.entry_points.find(ep_meta.first);
      w.str(ep_meta.first);
      w.u8(static_cast<uint8_t>(ep_meta.second));
      if (it != result.entry_points.end()) {
         w.str(it->second.bytecode);
         w.str(it->second.assembly);
      } else {
         w.str(std::string());
         w.str(std::string());
      }
   }

   const std::filesystem::path dst = cache_file_path(request, req_hash);
   std::filesystem::path tmp = dst;
   tmp += L".tmp." + std::to_wstring(GetCurrentThreadId());
   {
      std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
      if (!out.good()) return;
      out.write(reinterpret_cast<const char *>(w.buf.data()), static_cast<std::streamsize>(w.buf.size()));
      if (!out.good()) {
         out.close();
         std::filesystem::remove(tmp, ec);
         return;
      }
   }
   if (MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING) == 0) {
      std::filesystem::remove(tmp, ec);
   }
}

void compile_into(const MSEffectCompileRequest &request, MSEffectCompileResult &result) {
   const uint32_t renderer_id = renderer_id_for(request);

   if (try_load_cache(request, renderer_id, result)) {
      return;
   }

   Clock::time_point start = Clock::now();

   reshadefx::preprocessor preprocessor;

   preprocessor.add_macro_definition("__RESHADE__", std::to_string(kMSEffectCompatibilityVersion));
   preprocessor.add_macro_definition("__RESHADE_PERMUTATION__", "0");
   preprocessor.add_macro_definition("__RESHADE_PERFORMANCE_MODE__", request.performance_mode ? "1" : "0");
   preprocessor.add_macro_definition("__VENDOR__", std::to_string(request.vendor_id));
   preprocessor.add_macro_definition("__DEVICE__", std::to_string(request.device_id));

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

   // Read the .fx file once into memory: check depth linearization intent,
   // apply verified in-memory community shader patches when matched, strip
   // UTF-8 BOM + normalize trailing newline, and feed directly to reshadefx
   // without re-reading the file a second or third time.
   bool preprocessed = false;
   {
      std::string raw;
      if (read_file_fast(request.source_file, raw)) {
         result.source_linearizes_depth = text_linearizes_depth(raw);
         unsigned char *patched = nullptr;
         std::size_t patched_length = 0;
         const MSEffectPatchResult patch_result = ms_effect_patch(
            reinterpret_cast<const unsigned char *>(raw.data()), raw.size(),
            &patched, &patched_length);
         std::string source;
         if (patch_result == MS_EFFECT_PATCH_APPLIED && patched != nullptr) {
            source.assign(reinterpret_cast<const char *>(patched), patched_length);
            std::free(patched);
         } else {
            if (patched != nullptr) {
               std::free(patched);
            }
            source = std::move(raw);
         }
         if (source.compare(0, 3, "\xEF\xBB\xBF") == 0) {
            source.erase(0, 3);
         }
         if (source.empty() || source.back() != '\n') {
            source.push_back('\n');
         }
         preprocessed = preprocessor.append_string(std::move(source), request.source_file);
      } else {
         preprocessed = preprocessor.append_file(request.source_file);
      }
   }

   append_error(result.errors, preprocessor.errors());
   if (!preprocessed && result.errors.empty()) {
      append_error(result.errors, "error: could not open '" + request.source_file.u8string() + "'");
   }
   result.included_files = preprocessor.included_files();
   if (preprocessed && !request.source_file.empty()) {
      result.included_files.push_back(request.source_file);
   }
   std::sort(result.included_files.begin(), result.included_files.end());
   result.included_files.erase(std::unique(result.included_files.begin(), result.included_files.end()),
                               result.included_files.end());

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
      reshadefx::create_codegen_dxbc(50, false, request.performance_mode,
                                     request.optimization_level, request.want_assembly));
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
   if (result.success) {
      save_cache(request, renderer_id, result);
   }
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
   // Fast path: a valid binary cache hit needs no parser recursion and no
   // 64 MiB stack OS thread creation.
   if (!request.cache_directory.empty() && !request.source_file.empty()) {
      MSEffectCompileResult cached;
      if (try_load_cache(request, renderer_id_for(request), cached)) {
         return cached;
      }
   }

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

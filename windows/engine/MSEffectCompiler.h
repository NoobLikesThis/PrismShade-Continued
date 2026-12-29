#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "effect_module.hpp"

// PrismShade FX compilation for Direct3D 11, in the same stages PrismShade itself
// uses: preprocess, parse, then generate HLSL and let D3DCompile produce the
// DXBC every pass runs. Nothing here touches a device, so the same code serves
// the runtime, the compile tool and the tests.
//
// An effect file is untrusted input. Every failure comes back as text in
// `errors`, in PrismShade's own message format, and never as an exception.

// One entry point as D3DCompile produced it. `bytecode` is the DXBC blob a
// shader object is created from; `assembly` is its disassembly, kept for
// diagnostics and for the compile tool's output.
struct MSEffectEntryPoint {
   std::string name;
   reshadefx::shader_type type = reshadefx::shader_type::unknown;
   std::string bytecode;
   std::string assembly;
};

// The value PrismShade reports as __RESHADE__ for the revision this engine
// follows, so effects that branch on it take the same path they take in
// PrismShade.
constexpr uint32_t kMSEffectCompatibilityVersion = 60800;

// __RENDERER__ for Direct3D 11 at feature level 11_0, the value PrismShade
// reports on Windows. Effects written against Windows PrismShade take their D3D
// branch instead of a Vulkan or Metal one.
constexpr uint32_t kMSEffectRendererId = 0xb000;

// The value of an MS_FX_RENDERER_ID setting, decimal or 0x hexadecimal,
// between 1 and 0xfffff, or `fallback` when the text is missing, malformed or
// out of range.
uint32_t ms_effect_renderer_id_from_text(const char *text, uint32_t fallback);

struct MSEffectCompileRequest {
   std::filesystem::path source_file;

   // Directories searched for includes after the including file's own folder.
   std::vector<std::filesystem::path> include_paths;

   // Ordered by precedence: the first definition of a name wins, as in
   // PrismShade, so per-effect preset definitions come before preset-wide ones
   // and those before configuration-wide ones.
   std::vector<std::pair<std::string, std::string>> definitions;

   uint32_t buffer_width = 1920;
   uint32_t buffer_height = 1080;

   // PrismShade API values describing the frame the effects run on. The default
   // matches the overlay's B8G8R8A8_UNORM sRGB target, using ReShade's
   // api::format numbering: b8g8r8a8_unorm is 87 (api::format::b8g8r8a8_unorm),
   // not reshadefx::texture_format::rgba8 (28), which describes RGBA8 textures.
   uint32_t color_format = 87;  // api::format::b8g8r8a8_unorm for the B8G8R8A8_UNORM target
   uint32_t color_space = 1;    // BUFFER_COLOR_SPACE_SRGB
   uint32_t color_bit_depth = 8;

   uint32_t vendor_id = 0;
   uint32_t device_id = 0;

   // __RENDERER__; MS_FX_RENDERER_ID overrides it for a launch.
   uint32_t renderer_id = kMSEffectRendererId;

   // PrismShade's Performance Mode. Uniforms with an initializer become constants
   // holding their initializers, so D3DCompile folds them and changing one
   // needs a recompile.
   bool performance_mode = false;

   // D3DCompile optimization level, -1 for none, 0 through 3.
   int optimization_level = 3;

   // Disassemble each compiled DXBC blob into text. Needed by prismfx-compile
   // (--out .asm); the runtime sets this false to avoid D3DDisassemble cost and RAM.
   bool want_assembly = true;

   // Optional persistent directory for compiled DXBC/module cache files.
   // Empty disables disk caching.
   std::filesystem::path cache_directory;
};

struct MSEffectCompileResult {
   bool success = false;

   // Errors and warnings, one per line, as PrismShade prints them.
   std::string errors;

   reshadefx::effect_module module;
   std::unordered_map<std::string, MSEffectEntryPoint> entry_points;

   // Preprocessor definitions the effect actually consulted, filtered as
   // PrismShade's overlay filters them, for editing in the UI.
   std::vector<std::pair<std::string, std::string>> used_definitions;

   // The RESHADE_DEPTH_* macros the effect consulted, evaluated as its own
   // code evaluates them, so its depth can be encoded the way it decodes
   // depth. One that does not fold to a number is listed as unresolved.
   std::vector<std::pair<std::string, float>> depth_constants;
   std::vector<std::string> unresolved_depth_definitions;
   std::vector<std::filesystem::path> included_files;

   // True when the effect's raw source text mentions RESHADE_DEPTH_LINEARIZATION_FAR_PLANE
   // (computed during compile so the runtime does not re-read the .fx file from disk).
   bool source_linearizes_depth = false;
   bool from_cache = false;

   double preprocess_ms = 0.0;
   double parse_ms = 0.0;
   double translate_ms = 0.0;
};

MSEffectCompileResult ms_effect_compile(const MSEffectCompileRequest &request);

// Runs ms_effect_compile on a dedicated thread with a large stack and waits
// for it. The parser is recursive descent, and deeply nested expressions in
// real effects exceed the default stack; overflowing it would take the host
// process down with it.
MSEffectCompileResult ms_effect_compile_on_large_stack(const MSEffectCompileRequest &request);

// Whether the pass renders to the texture. PrismShade reports a pass that samples
// one of its own render targets as error X3020 and still runs it; D3D11 then
// reads zero. Only the render targets PrismShade binds count: those from slot 0
// up to the first empty slot.
bool ms_effect_pass_renders_to(const reshadefx::pass &pass, const std::string &texture_name);

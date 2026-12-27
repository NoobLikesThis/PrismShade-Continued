#include "MSEffectRuntime.h"

#include "MSImage.h"
#include "MSEffectCompiler.h"
#include "MSEffectIni.h"
#include "MSSteady.h"

#include <wrl/client.h>

#include <d3dcompiler.h>
#include <d3d11shader.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace {

std::string lower(std::string text) {
   std::transform(text.begin(), text.end(), text.begin(),
                  [](unsigned char character) { return static_cast<char>(std::tolower(character)); });

   return text;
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

std::vector<std::string> split_list(const std::string &text, char separator) {
   std::vector<std::string> items;
   std::string current;
   std::istringstream stream(text);

   while (std::getline(stream, current, separator)) {
      std::string item = trim(current);

      if (!item.empty()) {
         items.push_back(item);
      }
   }

   return items;
}

std::string join_list(const std::vector<std::string> &items) {
   std::string text;

   for (size_t index = 0; index < items.size(); index++) {
      if (index != 0) {
         text += ',';
      }

      text += items[index];
   }

   return text;
}

double now_seconds() {
   using clock = std::chrono::steady_clock;
   return std::chrono::duration<double>(clock::now().time_since_epoch()).count();
}

// The engine has no logger; decisions that are otherwise invisible go to the
// debugger's output window.
void debug_log(const std::string &text) {
   OutputDebugStringA(("PrismShade: " + text + "\n").c_str());
}

std::filesystem::file_time_type file_write_time(const std::filesystem::path &path) {
   std::error_code code;
   const std::filesystem::file_time_type time = std::filesystem::last_write_time(path, code);
   return code ? std::filesystem::file_time_type{} : time;
}

std::string annotation_string(const std::vector<reshadefx::annotation> &annotations, const char *name) {
   for (const reshadefx::annotation &annotation : annotations) {
      if (annotation.name == name) {
         return annotation.value.string_data;
      }
   }

   return std::string();
}

int annotation_int(const std::vector<reshadefx::annotation> &annotations, const char *name, int fallback) {
   for (const reshadefx::annotation &annotation : annotations) {
      if (annotation.name == name) {
         return annotation.value.as_int[0];
      }
   }

   return fallback;
}

float annotation_float(const std::vector<reshadefx::annotation> &annotations, const char *name, float fallback) {
   for (const reshadefx::annotation &annotation : annotations) {
      if (annotation.name == name) {
         return annotation.value.as_float[0];
      }
   }

   return fallback;
}

uint32_t component_count(const reshadefx::type &type) {
   return static_cast<uint32_t>(type.rows) * static_cast<uint32_t>(type.cols);
}

MSEffectAnnotationView annotation_view(const reshadefx::annotation &annotation) {
   MSEffectAnnotationView view;
   view.name = annotation.name;

   switch (annotation.type.base) {
      case reshadefx::type::t_bool:
         view.kind = MSEffectAnnotationKind::boolean;
         view.boolean = annotation.value.as_uint[0] != 0;
         break;
      case reshadefx::type::t_int:
      case reshadefx::type::t_min16int:
         view.kind = MSEffectAnnotationKind::signed_integer;
         view.integer = annotation.value.as_int[0];
         break;
      case reshadefx::type::t_uint:
      case reshadefx::type::t_min16uint:
         view.kind = MSEffectAnnotationKind::unsigned_integer;
         view.unsigned_integer = annotation.value.as_uint[0];
         break;
      case reshadefx::type::t_float:
      case reshadefx::type::t_min16float:
         view.kind = MSEffectAnnotationKind::floating;
         view.floating = annotation.value.as_float[0];
         break;
      default:
         view.kind = MSEffectAnnotationKind::string;
         view.text = annotation.value.string_data;
         break;
   }

   return view;
}

MSEffectValueType value_type(const reshadefx::type &type) {
   switch (type.base) {
      case reshadefx::type::t_bool:
         return MSEffectValueType::boolean;
      case reshadefx::type::t_int:
      case reshadefx::type::t_min16int:
         return MSEffectValueType::signed_integer;
      case reshadefx::type::t_uint:
      case reshadefx::type::t_min16uint:
         return MSEffectValueType::unsigned_integer;
      case reshadefx::type::t_float:
      case reshadefx::type::t_min16float:
      default:
         return MSEffectValueType::floating;
   }
}

uint64_t make_handle(size_t group, size_t item) {
   return (static_cast<uint64_t>(group) + 1) << 32 | (static_cast<uint64_t>(item) + 1);
}

bool split_handle(uint64_t handle, size_t &group, size_t &item) {
   uint64_t high = handle >> 32;
   uint64_t low = handle & 0xFFFFFFFFu;

   if (high == 0 || low == 0) {
      return false;
   }

   group = static_cast<size_t>(high - 1);
   item = static_cast<size_t>(low - 1);

   return true;
}

DXGI_FORMAT dxgi_format(reshadefx::texture_format format) {
   switch (format) {
      case reshadefx::texture_format::r8:
         return DXGI_FORMAT_R8_UNORM;
      case reshadefx::texture_format::r16f:
         return DXGI_FORMAT_R16_FLOAT;
      case reshadefx::texture_format::r16:
         return DXGI_FORMAT_R16_UNORM;
      case reshadefx::texture_format::r32f:
         return DXGI_FORMAT_R32_FLOAT;
      case reshadefx::texture_format::r32u:
         return DXGI_FORMAT_R32_UINT;
      case reshadefx::texture_format::r32i:
         return DXGI_FORMAT_R32_SINT;
      case reshadefx::texture_format::rg8:
         return DXGI_FORMAT_R8G8_UNORM;
      case reshadefx::texture_format::rg16f:
         return DXGI_FORMAT_R16G16_FLOAT;
      case reshadefx::texture_format::rg16:
         return DXGI_FORMAT_R16G16_UNORM;
      case reshadefx::texture_format::rg32f:
         return DXGI_FORMAT_R32G32_FLOAT;
      case reshadefx::texture_format::rgba8:
         return DXGI_FORMAT_R8G8B8A8_UNORM;
      case reshadefx::texture_format::rgba16f:
         return DXGI_FORMAT_R16G16B16A16_FLOAT;
      case reshadefx::texture_format::rgba16:
         return DXGI_FORMAT_R16G16B16A16_UNORM;
      case reshadefx::texture_format::rgba32f:
         return DXGI_FORMAT_R32G32B32A32_FLOAT;
      case reshadefx::texture_format::rgba32u:
         return DXGI_FORMAT_R32G32B32A32_UINT;
      case reshadefx::texture_format::rgba32i:
         return DXGI_FORMAT_R32G32B32A32_SINT;
      case reshadefx::texture_format::rgb10a2:
         return DXGI_FORMAT_R10G10B10A2_UNORM;
      case reshadefx::texture_format::rg11b10f:
         return DXGI_FORMAT_R11G11B10_FLOAT;
      default:
         return DXGI_FORMAT_R8G8B8A8_UNORM;
   }
}

// A typeless colour texture needs a typed format for its view. PrismShade does
// the same before it creates the effect's copy of the back buffer.
DXGI_FORMAT typed_format(DXGI_FORMAT format) {
   switch (format) {
      case DXGI_FORMAT_R8G8B8A8_TYPELESS:
         return DXGI_FORMAT_R8G8B8A8_UNORM;
      case DXGI_FORMAT_B8G8R8A8_TYPELESS:
         return DXGI_FORMAT_B8G8R8A8_UNORM;
      case DXGI_FORMAT_R10G10B10A2_TYPELESS:
         return DXGI_FORMAT_R10G10B10A2_UNORM;
      case DXGI_FORMAT_R16G16B16A16_TYPELESS:
         return DXGI_FORMAT_R16G16B16A16_FLOAT;
      default:
         return format;
   }
}

// The sRGB view format for an 8-bit UNORM colour format, or the same format
// when no sRGB variant exists. ReShade creates both views for every RGBA8
// texture and for the back buffer colour resource.
DXGI_FORMAT srgb_format(DXGI_FORMAT format) {
   switch (format) {
      case DXGI_FORMAT_R8G8B8A8_UNORM:
         return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
      case DXGI_FORMAT_B8G8R8A8_UNORM:
         return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
      default:
         return format;
   }
}

// D3D11 only allows both UNORM and sRGB views on a typeless resource (or a
// swap chain back buffer). ReShade creates its RGBA8 textures typeless for
// this reason; color_copy does the same so sampler.srgb and SRGBWriteEnable
// have real views to bind when the source is not a swap chain buffer.
DXGI_FORMAT resource_format_for_views(DXGI_FORMAT view_format) {
   switch (view_format) {
      case DXGI_FORMAT_R8G8B8A8_UNORM:
         return DXGI_FORMAT_R8G8B8A8_TYPELESS;
      case DXGI_FORMAT_B8G8R8A8_UNORM:
         return DXGI_FORMAT_B8G8R8A8_TYPELESS;
      default:
         return view_format;
   }
}

// An SRV of a depth texture reads one channel, and a typeless depth resource
// cannot be read directly.
DXGI_FORMAT depth_srv_format(DXGI_FORMAT format) {
   switch (format) {
      case DXGI_FORMAT_R32_TYPELESS:
      case DXGI_FORMAT_D32_FLOAT:
         return DXGI_FORMAT_R32_FLOAT;
      case DXGI_FORMAT_R32G8X24_TYPELESS:
      case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
         return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
      case DXGI_FORMAT_R24G8_TYPELESS:
      case DXGI_FORMAT_D24_UNORM_S8_UINT:
         return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
      case DXGI_FORMAT_R16_TYPELESS:
      case DXGI_FORMAT_D16_UNORM:
         return DXGI_FORMAT_R16_UNORM;
      default:
         return format;
   }
}

D3D11_FILTER dxgi_filter(reshadefx::filter_mode filter) {
   switch (filter) {
      case reshadefx::filter_mode::min_mag_mip_point:
         return D3D11_FILTER_MIN_MAG_MIP_POINT;
      case reshadefx::filter_mode::min_mag_point_mip_linear:
         return D3D11_FILTER_MIN_MAG_POINT_MIP_LINEAR;
      case reshadefx::filter_mode::min_point_mag_linear_mip_point:
         return D3D11_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT;
      case reshadefx::filter_mode::min_point_mag_mip_linear:
         return D3D11_FILTER_MIN_POINT_MAG_MIP_LINEAR;
      case reshadefx::filter_mode::min_linear_mag_mip_point:
         return D3D11_FILTER_MIN_LINEAR_MAG_MIP_POINT;
      case reshadefx::filter_mode::min_linear_mag_point_mip_linear:
         return D3D11_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR;
      case reshadefx::filter_mode::min_mag_linear_mip_point:
         return D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
      case reshadefx::filter_mode::anisotropic:
         return D3D11_FILTER_ANISOTROPIC;
      case reshadefx::filter_mode::min_mag_mip_linear:
      default:
         return D3D11_FILTER_MIN_MAG_MIP_LINEAR;
   }
}

D3D11_TEXTURE_ADDRESS_MODE dxgi_address(reshadefx::texture_address_mode mode) {
   switch (mode) {
      case reshadefx::texture_address_mode::wrap:
         return D3D11_TEXTURE_ADDRESS_WRAP;
      case reshadefx::texture_address_mode::mirror:
         return D3D11_TEXTURE_ADDRESS_MIRROR;
      case reshadefx::texture_address_mode::border:
         return D3D11_TEXTURE_ADDRESS_BORDER;
      case reshadefx::texture_address_mode::clamp:
      default:
         return D3D11_TEXTURE_ADDRESS_CLAMP;
   }
}

D3D11_BLEND dxgi_blend(reshadefx::blend_factor factor) {
   switch (factor) {
      case reshadefx::blend_factor::zero:
         return D3D11_BLEND_ZERO;
      case reshadefx::blend_factor::one:
         return D3D11_BLEND_ONE;
      case reshadefx::blend_factor::source_color:
         return D3D11_BLEND_SRC_COLOR;
      case reshadefx::blend_factor::one_minus_source_color:
         return D3D11_BLEND_INV_SRC_COLOR;
      case reshadefx::blend_factor::dest_color:
         return D3D11_BLEND_DEST_COLOR;
      case reshadefx::blend_factor::one_minus_dest_color:
         return D3D11_BLEND_INV_DEST_COLOR;
      case reshadefx::blend_factor::source_alpha:
         return D3D11_BLEND_SRC_ALPHA;
      case reshadefx::blend_factor::one_minus_source_alpha:
         return D3D11_BLEND_INV_SRC_ALPHA;
      case reshadefx::blend_factor::dest_alpha:
         return D3D11_BLEND_DEST_ALPHA;
      case reshadefx::blend_factor::one_minus_dest_alpha:
         return D3D11_BLEND_INV_DEST_ALPHA;
      default:
         return D3D11_BLEND_ONE;
   }
}

D3D11_BLEND_OP dxgi_blend_op(reshadefx::blend_op op) {
   switch (op) {
      case reshadefx::blend_op::subtract:
         return D3D11_BLEND_OP_SUBTRACT;
      case reshadefx::blend_op::reverse_subtract:
         return D3D11_BLEND_OP_REV_SUBTRACT;
      case reshadefx::blend_op::min:
         return D3D11_BLEND_OP_MIN;
      case reshadefx::blend_op::max:
         return D3D11_BLEND_OP_MAX;
      case reshadefx::blend_op::add:
      default:
         return D3D11_BLEND_OP_ADD;
   }
}

D3D11_STENCIL_OP dxgi_stencil_op(reshadefx::stencil_op op) {
   switch (op) {
      case reshadefx::stencil_op::zero:
         return D3D11_STENCIL_OP_ZERO;
      case reshadefx::stencil_op::replace:
         return D3D11_STENCIL_OP_REPLACE;
      case reshadefx::stencil_op::increment_saturate:
         return D3D11_STENCIL_OP_INCR_SAT;
      case reshadefx::stencil_op::decrement_saturate:
         return D3D11_STENCIL_OP_DECR_SAT;
      case reshadefx::stencil_op::invert:
         return D3D11_STENCIL_OP_INVERT;
      case reshadefx::stencil_op::increment:
         return D3D11_STENCIL_OP_INCR;
      case reshadefx::stencil_op::decrement:
         return D3D11_STENCIL_OP_DECR;
      case reshadefx::stencil_op::keep:
      default:
         return D3D11_STENCIL_OP_KEEP;
   }
}

D3D11_COMPARISON_FUNC dxgi_compare(reshadefx::stencil_func func) {
   switch (func) {
      case reshadefx::stencil_func::never:
         return D3D11_COMPARISON_NEVER;
      case reshadefx::stencil_func::less:
         return D3D11_COMPARISON_LESS;
      case reshadefx::stencil_func::equal:
         return D3D11_COMPARISON_EQUAL;
      case reshadefx::stencil_func::less_equal:
         return D3D11_COMPARISON_LESS_EQUAL;
      case reshadefx::stencil_func::greater:
         return D3D11_COMPARISON_GREATER;
      case reshadefx::stencil_func::not_equal:
         return D3D11_COMPARISON_NOT_EQUAL;
      case reshadefx::stencil_func::greater_equal:
         return D3D11_COMPARISON_GREATER_EQUAL;
      case reshadefx::stencil_func::always:
      default:
         return D3D11_COMPARISON_ALWAYS;
   }
}

D3D11_PRIMITIVE_TOPOLOGY dxgi_topology(reshadefx::primitive_topology topology) {
   switch (topology) {
      case reshadefx::primitive_topology::point_list:
         return D3D11_PRIMITIVE_TOPOLOGY_POINTLIST;
      case reshadefx::primitive_topology::line_list:
         return D3D11_PRIMITIVE_TOPOLOGY_LINELIST;
      case reshadefx::primitive_topology::line_strip:
         return D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP;
      case reshadefx::primitive_topology::triangle_strip:
         return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
      case reshadefx::primitive_topology::triangle_list:
      default:
         return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
   }
}

// Depth-of-field effects always read distance instead of the raw depth buffer,
// matched by exact file name. ADR 0011.
bool is_depth_of_field_effect(const std::string &file) {
   static const char *const names[] = {
      "cinematicdof.fx", "dof.fx", "focaldof.fx", "lightdof.fx", "pirate_depth_dof.fx", "quint_dof.fx",
   };
   const std::string lowered = lower(file);

   for (const char *name : names) {
      if (lowered == name) {
         return true;
      }
   }

   return false;
}

constexpr float kDefaultClipNear = 0.1f;
constexpr float kDefaultClipFar = 3000.0f;

// Effects that read raw depth in raw reversed-Z units or whose whole
// parameterization is tuned in the old far-plane metric. Real distances'
// metric change rescales them (MXAO's AO radius 5-8x broader, RimLight's
// normals stretched), so they keep raw depth even when Real distances is on.
bool keeps_raw_depth_effect(const std::string &file) {
   static const char *const names[] = {"mxao.fx", "zeal_rimlight.fx"};
   const std::string lowered = lower(file);

   for (const char *name : names) {
      if (lowered == name) {
         return true;
      }
   }

   return false;
}

std::string effect_stem(const std::string &file) {
   const size_t dot = file.find_last_of('.');
   const size_t slash = file.find_last_of("/\\");

   if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
      return file.substr(0, dot);
   }

   return file;
}

// Steady effects: a technique is eligible by name list, not by intent. Parts
// match anywhere in the lowercased name; ao and gi only as whole words.
bool named_as_noisy_depth_effect(const std::string &name) {
   const std::string lowered = lower(name);
   static const char *const parts[] = {
      "mxao", "ssao", "hbao", "gtao", "ssdo", "ssr", "reflection", "rtgi",
      "illumination", "ambientocclusion",
   };

   for (const char *part : parts) {
      if (lowered.find(part) != std::string::npos) {
         return true;
      }
   }

   size_t position = 0;

   while (position < lowered.size()) {
      while (position < lowered.size()
             && !std::isalnum(static_cast<unsigned char>(lowered[position]))) {
         ++position;
      }

      const size_t start = position;

      while (position < lowered.size()
             && std::isalnum(static_cast<unsigned char>(lowered[position]))) {
         ++position;
      }

      if (position > start) {
         const std::string word = lowered.substr(start, position - start);

         if (word == "ao" || word == "gi") {
            return true;
         }
      }
   }

   return false;
}

uint32_t steady_noise_pattern(const std::string &effect_name, const std::string &technique_name) {
   const std::string lowered = lower(effect_name + " " + technique_name);

   return lowered.find("mxao") != std::string::npos ? 4u : 8u;
}

constexpr uint64_t kSteadyFnvOffset = 14695981039346656037ull;
constexpr uint64_t kSteadyFnvPrime = 1099511628211ull;
constexpr size_t kSteadyMaxRuns = 64;

// Real distances only suits effects whose own code turns the depth value into
// a distance. Testing the RESHADE_DEPTH_* macros cannot tell: ReShade.fxh's
// #ifndef guards pull FAR_PLANE into every effect that includes the header,
// even when the effect never calls GetLinearizedDepth (Zeal_RimLight stubs its
// linearization out). The effect's own source is the reliable signal.
bool source_linearizes_depth(const fs::path &path) {
   std::ifstream stream(path, std::ios::binary);

   if (!stream) {
      return false;
   }

   std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
   const std::string lowered = lower(text);

   return lowered.find("getlinearizeddepth") != std::string::npos
      || lowered.find("linearizeddepth") != std::string::npos
      || lowered.find("linear_depth") != std::string::npos
      || lowered.find("reshade_depth_linearization_far_plane") != std::string::npos;
}

// How an effect declared it treats depth:
//   texture DepthTex : DEPTH < string prismshade_depth = "raw"; >;
// "raw" keeps the reversed-Z value, "linear" (or "linearized") asks for the
// distance metric. A declaration beats every name heuristic.
enum class DepthIntent { undeclared, raw, linearizes };

DepthIntent declared_depth_intent(const reshadefx::effect_module &module) {
   for (const reshadefx::texture &info : module.textures) {
      for (const reshadefx::annotation &annotation : info.annotations) {
         if (annotation.name != "prismshade_depth") {
            continue;
         }

         const std::string value = lower(annotation.value.string_data);

         if (value == "raw") {
            return DepthIntent::raw;
         }

         if (value == "linear" || value == "linearized") {
            return DepthIntent::linearizes;
         }
      }
   }

   return DepthIntent::undeclared;
}

}  // namespace

struct MSEffectRuntime::Impl {
   ID3D11Device *device = nullptr;
   ID3D11DeviceContext *context = nullptr;

   MSEffectRuntimeSettings settings;

   struct Texture {
      ComPtr<ID3D11Resource> resource;
      ComPtr<ID3D11ShaderResourceView> srv;
      ComPtr<ID3D11ShaderResourceView> srv_srgb;
      ComPtr<ID3D11RenderTargetView> rtv;
      ComPtr<ID3D11RenderTargetView> rtv_srgb;
      ComPtr<ID3D11UnorderedAccessView> uav;

      std::string unique_name;
      std::string semantic;
      // Resolved once at load: resolve_texture runs per binding per frame and
      // used to lowercase the semantic string every time.
      enum class SemanticKind : uint8_t { none, color, depth, motion, raytrace, raytrace_gi, other };
      SemanticKind semantic_kind = SemanticKind::none;
      std::string source;
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
      uint32_t width = 1;
      uint32_t height = 1;
      uint32_t depth = 1;
      uint32_t levels = 1;
      bool render_target = false;
      bool storage = false;
      bool mip_autogen = false;
      bool is_2d = true;
   };

   using TexturePtr = std::shared_ptr<Texture>;

   enum class Special {
      none,
      frame_time,
      frame_count,
      random,
      ping_pong,
      date,
      timer,
      key,
      mouse_point,
      mouse_delta,
      mouse_button,
      mouse_wheel,
      overlay_open,
      overlay_active,
      overlay_hovered,
      screenshot,
      buffer_ready_depth,
      raytrace,
      raytrace_gi,
      raytrace_size,
      unknown,
   };

   struct Uniform {
      reshadefx::uniform info;
      Special special = Special::none;
      bool field_of_view = false;
      bool world_up = false;
      // Pre-parsed annotation parameters for special & camera uniforms (zero per-frame string scans).
      std::int64_t random_low = 0;
      std::int64_t random_span = static_cast<std::int64_t>(RAND_MAX) + 1;
      float pp_min = 0.0f;
      float pp_max = 1.0f;
      float pp_step = 1.0f;
      float pp_smoothing = 0.0f;
      float fov_min = -std::numeric_limits<float>::max();
      float fov_max = std::numeric_limits<float>::max();
      float ping_pong[2] = {0.0f, 0.0f};
      bool ping_pong_started = false;
   };

   // How an effect's own RESHADE_DEPTH_* chain expects depth: the same numbers
   // its decode snippet uses. Two effects with equal decodings share one
   // encoded depth texture.
   struct DepthDecoding {
      float far_plane = 1000.0f;
      float multiplier = 1.0f;
      float reversed = 1.0f;
      float logarithmic = 0.0f;

      bool operator==(const DepthDecoding &other) const {
         return far_plane == other.far_plane && multiplier == other.multiplier
            && reversed == other.reversed && logarithmic == other.logarithmic;
      }
   };

   struct TextureBinding {
      uint32_t slot = 0;
      size_t index = 0;
      bool srgb = false;
   };

   struct ResolvedTextureBinding {
      uint32_t slot = 0;
      Texture::SemanticKind semantic = Texture::SemanticKind::none;
      ID3D11ShaderResourceView *static_srv = nullptr;
      bool srgb = false;
   };

   struct Pass {
      bool compute = false;
      ComPtr<ID3D11VertexShader> vertex_shader;
      ComPtr<ID3D11PixelShader> pixel_shader;
      ComPtr<ID3D11ComputeShader> compute_shader;
      ComPtr<ID3D11BlendState> blend_state;
      ComPtr<ID3D11DepthStencilState> depth_stencil_state;
      std::vector<std::string> targets;
      std::vector<TextureBinding> textures;
      std::vector<std::pair<uint32_t, size_t>> sampler_bindings;
      std::vector<std::pair<uint32_t, size_t>> storages;
      // Pre-resolved at build_effect() so render_pass() does zero map lookups or refcount churn.
      std::vector<Texture *> resolved_targets;
      std::vector<ID3D11RenderTargetView *> resolved_rtvs;
      std::vector<ResolvedTextureBinding> resolved_textures;
      std::vector<ID3D11SamplerState *> resolved_samplers;
      std::vector<ID3D11UnorderedAccessView *> resolved_uavs;
      uint32_t srv_count = 0;
      uint32_t first_target_width = 0;
      uint32_t first_target_height = 0;
      bool targets_valid = true;
      bool reads_backbuffer = false;
      bool needs_mip_autogen = false;
      bool vs_uses_srvs = false;
      bool vs_uses_samplers = false;
      bool vs_uses_cb = false;
      bool ps_uses_srvs = true;
      bool ps_uses_samplers = true;
      bool ps_uses_cb = true;
      bool cs_uses_srvs = true;
      bool cs_uses_samplers = true;
      bool cs_uses_cb = true;
      bool generate_mipmaps = true;
      bool clear_targets = false;
      bool srgb_write_enable = false;
      bool uses_stencil = false;
      uint8_t stencil_reference = 0;
      D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
      uint32_t vertices = 3;
      uint32_t viewport_width = 0;
      uint32_t viewport_height = 0;
      uint32_t dispatch_z = 1;
   };

   struct Technique {
      std::string name;
      bool enabled = false;
      bool uses_stencil = false;
      // Precomputed at build_effect(): bit0=depth, bit1=motion, bit2=raytrace, bit3=raytrace_gi.
      uint32_t semantic_mask = 0;
      bool steady_eligible = false;
      uint32_t steady_pattern = 8;
      std::vector<Pass> passes;
   };

   // Everything the engine changes on the context, captured before the first
   // technique and put back after the last. Slot ranges are bounded to what
   // loaded effects actually touch so we don't save/restore 384 unused SRVs.
   struct SavedState {
      UINT saved_vs_cbs = 0;
      UINT saved_ps_cbs = 0;
      UINT saved_cs_cbs = 0;
      UINT saved_vs_srvs = 0;
      UINT saved_ps_srvs = 0;
      UINT saved_cs_srvs = 0;
      UINT saved_vs_samplers = 0;
      UINT saved_ps_samplers = 0;
      UINT saved_cs_samplers = 0;
      UINT saved_cs_uavs = 0;
      bool saved_compute = false;
      ComPtr<ID3D11RenderTargetView> render_targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      UINT render_target_count = 0;
      ComPtr<ID3D11DepthStencilView> depth_stencil;
      D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
      UINT viewport_count = 0;
      D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
      UINT scissor_count = 0;
      ComPtr<ID3D11BlendState> blend_state;
      FLOAT blend_factor[4] = {};
      UINT sample_mask = 0;
      ComPtr<ID3D11DepthStencilState> depth_stencil_state;
      UINT stencil_reference = 0;
      ComPtr<ID3D11RasterizerState> rasterizer_state;
      ComPtr<ID3D11InputLayout> input_layout;
      D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
      ComPtr<ID3D11VertexShader> vertex_shader;
      ComPtr<ID3D11PixelShader> pixel_shader;
      ComPtr<ID3D11ComputeShader> compute_shader;
      ComPtr<ID3D11GeometryShader> geometry_shader;
      ComPtr<ID3D11HullShader> hull_shader;
      ComPtr<ID3D11DomainShader> domain_shader;
      ComPtr<ID3D11Buffer> vertex_constants[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
      ComPtr<ID3D11Buffer> pixel_constants[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
      ComPtr<ID3D11Buffer> compute_constants[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
      ComPtr<ID3D11ShaderResourceView> vertex_resources[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
      ComPtr<ID3D11ShaderResourceView> pixel_resources[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
      ComPtr<ID3D11ShaderResourceView> compute_resources[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
      ComPtr<ID3D11SamplerState> vertex_samplers[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
      ComPtr<ID3D11SamplerState> pixel_samplers[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
      ComPtr<ID3D11SamplerState> compute_samplers[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
      ComPtr<ID3D11UnorderedAccessView> compute_access[D3D11_PS_CS_UAV_REGISTER_COUNT];
      UINT compute_access_counts[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
   };

   struct Effect {
      std::string file;
      fs::path path;
      MSEffectCompileResult compiled;
      std::map<std::string, TexturePtr> textures;
      std::map<std::string, ComPtr<ID3D11SamplerState>> samplers;
      std::vector<ComPtr<ID3D11UnorderedAccessView>> storage_views;
      ComPtr<ID3D11Buffer> constants;
      std::vector<Uniform> uniforms;
      std::vector<size_t> special_uniform_indices;
      std::vector<size_t> fov_uniform_indices;
      std::vector<size_t> world_up_uniform_indices;
      std::vector<uint8_t> uniform_data;
      bool constants_dirty = true;
      bool last_patched_camera = false;
      std::vector<Technique> techniques;
      std::map<std::string, ComPtr<ID3D11VertexShader>> vertex_shaders;
      std::map<std::string, ComPtr<ID3D11PixelShader>> pixel_shaders;
      std::map<std::string, ComPtr<ID3D11ComputeShader>> compute_shaders;
      std::string errors;

      // Per-effect depth state, resolved once at load.
      DepthDecoding depth_decoding;
      std::string depth_problem;
      bool has_field_of_view = false;
      bool has_world_up = false;
      // True when the effect consults RESHADE_DEPTH_LINEARIZATION_FAR_PLANE,
      // i.e. its decode chain turns the depth value into distance. Effects
      // that sample raw depth without linearizing (e.g. Zeal_RimLight) keep
      // the raw depth even when Real distances is on.
      bool linearizes_depth = false;
      // True when the effect keeps raw depth under Real distances: declared,
      // or matched by the MXAO/RimLight name list.
      bool keeps_raw_depth = false;
      // Resolved once at load; prepare_depth_frame used to lowercase the file
      // name for every technique of every effect, every frame.
      bool depth_of_field = false;

      // Per-frame decisions from prepare_depth_frame, read by the passes,
      // the specials and the constant upload.
      bool frame_takes_camera = false;
      float frame_field_of_view = 0.0f;
      ID3D11ShaderResourceView *frame_depth = nullptr;
   };

   static constexpr uint32_t kSemanticBitDepth = 1u << 0;
   static constexpr uint32_t kSemanticBitMotion = 1u << 1;
   static constexpr uint32_t kSemanticBitRayTrace = 1u << 2;
   static constexpr uint32_t kSemanticBitRayTraceGi = 1u << 3;

   std::vector<Effect> effects;
   std::vector<std::pair<size_t, size_t>> technique_order;
   mutable std::recursive_mutex mutex;
   bool effects_loaded = false;
   std::atomic<bool> effects_enabled{true};
   // Lock-free summary of enabled techniques' semantics: bit0=depth, bit1=motion,
   // bit2=raytrace, bit3=raytrace_gi. Updated on load/preset/toggle.
   std::atomic<uint32_t> active_semantic_mask{0};
   // Bumped by shutdown(); a load that started under an older generation does
   // not commit its effects into a runtime that is being torn down.
   uint64_t generation = 0;
   // The frame number of the last GetDeviceRemovedReason check.
   uint64_t device_check_frame = ~uint64_t{0};
   // Recomputed only when a new effect set commits, not scanned every frame.
   bool any_stencil_pass = false;
   // Exact pipeline watermarks across loaded effects, for trimmed state save/restore.
   UINT used_vs_cbs = 0;
   UINT used_ps_cbs = 1;
   UINT used_cs_cbs = 0;
   UINT used_vs_srvs = 0;
   UINT used_ps_srvs = 4;
   UINT used_cs_srvs = 0;
   UINT used_vs_samplers = 0;
   UINT used_ps_samplers = 2;
   UINT used_cs_samplers = 0;
   UINT used_cs_uavs = 0;
   bool has_compute_pass = false;
   // Per-frame cached date for Special::date uniforms (at most one localtime_s per frame).
   bool frame_date_valid = false;
   int frame_date_values[4] = {};
   // Per-frame cached camera snapshot for world_up + steady.
   bool frame_camera_fetched = false;
   MSEffectCamera frame_camera_cached{};
   // Render-thread scratch, reused across frames and passes so a pass does not
   // allocate its binding arrays on every draw.
   std::vector<uint8_t> active_effects;
   std::vector<ID3D11ShaderResourceView *> pass_srvs;
   // Per-frame pipeline state shadow to skip redundant binds across passes.
   bool frame_common_state_set = false;
   ID3D11VertexShader *cur_vs = nullptr;
   ID3D11PixelShader *cur_ps = nullptr;
   ID3D11BlendState *cur_blend = nullptr;
   ID3D11DepthStencilState *cur_dss = nullptr;
   UINT cur_stencil_ref = 0;
   D3D11_PRIMITIVE_TOPOLOGY cur_topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
   ID3D11Buffer *cur_vs_cb = nullptr;
   ID3D11Buffer *cur_ps_cb = nullptr;
   bool cur_blend_known = false;
   bool cur_dss_known = false;
   bool cur_cs_bound = false;
   uint32_t cur_vp_w = 0;
   uint32_t cur_vp_h = 0;
   uint32_t color_source_samples = 1;
   std::atomic<bool> compile_active{false};
   std::atomic<bool> compile_cancelled{false};
   std::atomic<bool> reload_requested{false};
   std::atomic<uint32_t> compile_total{0};
   std::atomic<uint32_t> compile_done{0};
   uint32_t loaded_width = 0;
   uint32_t loaded_height = 0;

   // Deferred texture uploads for mipmapped / 3D source textures created on the
   // background compile worker: flushed once on the render thread so
   // load_effects() never calls ID3D11DeviceContext methods off-thread.
   struct PendingTextureUpload {
      ComPtr<ID3D11Resource> resource;
      ComPtr<ID3D11ShaderResourceView> mip_srv;
      std::vector<uint8_t> pixels;
      UINT row_pitch = 0;
      UINT slice_pitch = 0;
   };
   std::vector<PendingTextureUpload> pending_uploads;

   MSEffectIni preset;
   fs::path preset_path;
   bool has_preset = false;
   // Modification time of the preset as last read or written, so a save picks
   // up an edit made outside the engine instead of overwriting it.
   fs::file_time_type preset_write_time{};

   ComPtr<ID3D11RasterizerState> rasterizer_state;

   ComPtr<ID3D11Texture2D> color_source;
   ComPtr<ID3D11RenderTargetView> backbuffer_rtv;
   ComPtr<ID3D11RenderTargetView> backbuffer_rtv_srgb;
   // A flip-model swap chain and the manual post-FX ping-pong alternate between
   // a few textures. Keep one RTV pair per resource instead of creating views on
   // every present.
   struct CachedBackbufferView {
      ComPtr<ID3D11Texture2D> resource;
      DXGI_FORMAT view_format = DXGI_FORMAT_UNKNOWN;
      ComPtr<ID3D11RenderTargetView> rtv;
      ComPtr<ID3D11RenderTargetView> srgb;
   };
   static constexpr size_t kCachedBackbufferViews = 4;
   CachedBackbufferView cached_backbuffer_views[kCachedBackbufferViews];
   size_t cached_backbuffer_next = 0;
   // Slots the engine itself bound in the previous pass; only those need
   // clearing between passes.
   UINT bound_vs_srvs = 0;
   UINT bound_ps_srvs = 0;
   UINT bound_cs_srvs = 0;
   UINT bound_vs_samplers = 0;
   UINT bound_ps_samplers = 0;
   UINT bound_cs_samplers = 0;
   UINT bound_cs_uavs = 0;
   ComPtr<ID3D11Texture2D> color_copy;
   ComPtr<ID3D11ShaderResourceView> color_srv;
   ComPtr<ID3D11ShaderResourceView> color_srv_srgb;
   ComPtr<ID3D11RenderTargetView> color_copy_rtv;
   bool backbuffer_dirty = false;
   uint32_t color_copy_width = 0;
   uint32_t color_copy_height = 0;
   DXGI_FORMAT color_copy_format = DXGI_FORMAT_UNKNOWN;

   // Host camera motion vectors for the MOTION semantic (under-UI request
   // path). Cached by texture pointer; the host owns the texture.
   ComPtr<ID3D11Texture2D> motion_source;
   ComPtr<ID3D11ShaderResourceView> motion_srv;
   // Host hardware DXR reflection layer for the RAYTRACE semantic (premultiplied
   // colour in RGB, hit confidence in A). Null falls back to a 1x1 zero-alpha SRV.
   ComPtr<ID3D11Texture2D> raytrace_source;
   ComPtr<ID3D11ShaderResourceView> raytrace_srv;
   uint32_t raytrace_width = 0;
   uint32_t raytrace_height = 0;
   ComPtr<ID3D11Texture2D> empty_raytrace_tex;
   ComPtr<ID3D11ShaderResourceView> empty_raytrace_srv;
   // Host hardware DXR diffuse GI (RGB) + contact AO (A) layer for RAYTRACE_GI.
   // Null falls back to a 1x1 neutral SRV (0, 0, 0, 1).
   ComPtr<ID3D11Texture2D> raytrace_gi_source;
   ComPtr<ID3D11ShaderResourceView> raytrace_gi_srv;
   ComPtr<ID3D11Texture2D> empty_raytrace_gi_tex;
   ComPtr<ID3D11ShaderResourceView> empty_raytrace_gi_srv;
   ComPtr<ID3D11Texture2D> depth_source;
   ComPtr<ID3D11Texture2D> depth_copy;
   ComPtr<ID3D11ShaderResourceView> depth_srv;
   uint32_t depth_copy_width = 0;
   uint32_t depth_copy_height = 0;
   DXGI_FORMAT depth_copy_format = DXGI_FORMAT_UNKNOWN;
   bool depth_direct = false;
   // The raw depth the encode pass reads, keyed on the supplied texture's
   // description: a new size or format drops every encoded copy.
   uint32_t raw_depth_width = 0;
   uint32_t raw_depth_height = 0;
   DXGI_FORMAT raw_depth_format = DXGI_FORMAT_UNKNOWN;

   // Real distances: the fullscreen encode pass from raw depth to the value
   // each effect's decode chain turns back into a distance.
   static constexpr size_t kMaxDepthDecodings = 4;
   struct EncodedDepth {
      DepthDecoding decoding;
      bool used = false;
      uint64_t last_frame = 0;
      ComPtr<ID3D11Texture2D> texture;
      ComPtr<ID3D11ShaderResourceView> srv;
      ComPtr<ID3D11RenderTargetView> rtv;
   };
   EncodedDepth encoded_depth[kMaxDepthDecodings];
   uint64_t depth_frame_serial = 0;
   uint32_t encoded_width = 0;
   uint32_t encoded_height = 0;
   DXGI_FORMAT encoded_source_format = DXGI_FORMAT_UNKNOWN;
   ComPtr<ID3D11VertexShader> distance_vertex_shader;
   ComPtr<ID3D11PixelShader> distance_pixel_shader;
   ComPtr<ID3D11Buffer> distance_constants;
   ComPtr<ID3D11SamplerState> distance_sampler;
   bool distance_ready = false;
   bool distance_attempted = false;
   std::string distance_problem;

   // Under-UI scene colour conversion. The scene target is linear while the
   // effect chain is authored for the display-referred back buffer; the flag is
   // set by the under-UI scene render and consumed by one render() call.
   std::atomic<bool> scene_colour_linear{false};
   // Set by the overlay when the D3D12 DXR pass already ran on this under-UI
   // frame; consumed by the next render() to skip the screen-space fallback FX.
   ComPtr<ID3D11VertexShader> scene_colour_vertex_shader;
   ComPtr<ID3D11PixelShader> scene_encode_pixel_shader;
   ComPtr<ID3D11PixelShader> scene_encode_mrt_pixel_shader;
   ComPtr<ID3D11PixelShader> scene_decode_pixel_shader;
   ComPtr<ID3D11Texture2D> scene_original;
   ComPtr<ID3D11ShaderResourceView> scene_original_srv;
   uint32_t scene_original_width = 0;
   uint32_t scene_original_height = 0;
   DXGI_FORMAT scene_original_format = DXGI_FORMAT_UNKNOWN;
   bool scene_colour_ready = false;
   bool scene_colour_attempted = false;

   // PrismShadeRealDepth / PrismShadeMeasuredFov and the measured camera. The
   // camera is written from the render pass while render() runs on its own
   // thread, so the numbers are atomics and the struct has its own lock.
   std::atomic<bool> real_depth_enabled{false};
   std::atomic<bool> measured_fov_enabled{true};
   std::atomic<float> measured_degrees{0.0f};
   std::atomic<float> measured_near_plane{0.0f};
   std::atomic<float> measured_aspect{0.0f};
   // Steady-clock seconds of the last accepted measured angle; the camera
   // expires after 500 ms without a fresh one.
   std::atomic<double> measured_time{0.0};
   std::atomic<float> clip_near{kDefaultClipNear};
   std::atomic<float> clip_far{kDefaultClipFar};
   mutable std::mutex camera_mutex;
   MSEffectCamera frame_camera_state;

   // Reused by upload_constants for the copy that carries the FOV override, so
   // the uniform store itself is never touched.
   std::vector<uint8_t> patched_uniforms;

   // Steady effects: the smoothing module, this frame's run plan and the
   // status line. Off by default; history resets across any unsmoothed frame.
   struct SteadyRunPlan {
      uint32_t pattern_pixels = 8;
      uint64_t key = kSteadyFnvOffset;
      size_t first_order = 0;
      size_t last_order = 0;
      std::string names;
   };
   std::unique_ptr<MSSteady> steady;
   bool steady_attempted = false;
   std::atomic<bool> steady_enabled{false};
   uint64_t steady_serial = 0;
   uint64_t steady_last_serial = 0;
   bool steady_history_active = false;
   std::string steady_status_text;
   std::vector<SteadyRunPlan> steady_runs;
   std::vector<int> steady_run_for_order;
   std::vector<uint8_t> steady_run_begun;

   ComPtr<ID3D11Texture2D> stencil_texture;
   ComPtr<ID3D11DepthStencilView> stencil_view;
   uint32_t stencil_width = 0;
   uint32_t stencil_height = 0;

   std::atomic<bool> overlay_open{false};
   std::atomic<bool> overlay_active{false};
   std::atomic<bool> overlay_hovered{false};
   std::atomic<bool> screenshot_active{false};

   // Written by the render thread, read by the menu without taking the frame
   // mutex.
   std::atomic<uint32_t> width{0};
   std::atomic<uint32_t> height{0};
   std::atomic<uint64_t> frames_rendered{0};
   std::atomic<uint32_t> techniques_rendered_last_frame{0};
   double frame_time = 0.0;
   double delta_time = 0.0;
   uint64_t frame_count = 0;
   std::string errors;

   bool initialize(ID3D11Device *new_device, ID3D11DeviceContext *new_context, std::string *out_errors);
   void shutdown();
   void capture_state(SavedState &state);
   void restore_state(const SavedState &state);
   void unbind_pipeline_used();
   void invalidate_frame_state_shadow();
   void refresh_active_semantics();
   void release_pass_bindings();
   void release_pass_srvs(bool unbind_rtvs);
   void ensure_backbuffer_copy();
   bool load_settings_ini(const fs::path &path, std::string *out_errors);
   bool load_effects(uint32_t new_width, uint32_t new_height, std::string *out_errors);
   void reload();
   bool take_reload_request();
   void render(ID3D11Texture2D *color, ID3D11Texture2D *depth, double time_seconds, double delta_seconds,
               uint64_t new_frame_count, ID3D11Texture2D *motion_vectors = nullptr);
   bool build_effect(Effect &effect, const std::map<std::string, TexturePtr> &texture_pool,
                     const MSEffectRuntimeSettings &compile_settings);
   bool ensure_frame_targets(ID3D11Texture2D *color, ID3D11Texture2D *depth);
   void render_technique(Effect &effect, Technique &technique);
   void render_pass(Effect &effect, Pass &pass);
   void upload_constants(Effect &effect);
   void update_specials(Effect &effect);
   void write_defaults(Effect &effect);
   void write_uniform_default(Effect &effect, Uniform &uniform);
   void apply_preset();
   void resolve_depth_decoding(Effect &effect, const MSEffectRuntimeSettings &compile_settings);
   bool ensure_distance_pipeline();
   ID3D11ShaderResourceView *encoded_depth_for(const DepthDecoding &decoding);
   void encode_depth(const DepthDecoding &decoding, EncodedDepth &entry);
   void prepare_depth_frame();
   void release_distance_resources();
   bool ensure_scene_colour_pipeline();
   bool ensure_scene_original(ID3D11Texture2D *source);
   void draw_scene_colour(ID3D11PixelShader *pixel_shader, ID3D11ShaderResourceView *source_view,
                          ID3D11ShaderResourceView *original_view,
                          ID3D11RenderTargetView *second_target = nullptr);
   bool technique_reads_depth(const Effect &effect, const Technique &technique) const;
   MSEffectCamera current_camera() const;
   void release_steady();
   void rebuild_order();
   bool set_technique_enabled(const std::string &technique, const std::string &effect_file, bool enabled);
   bool save_preset(const fs::path &path, std::string *out_errors);
   std::vector<MSEffectTechniqueInfo> technique_list() const;
   std::size_t uniform_count() const;
   bool uniform_at(std::size_t index, MSEffectUniformView *view,
                   std::vector<MSEffectAnnotationView> *annotations) const;
   std::vector<MSEffectUniformEntry> uniforms_for_effect(const std::string &effect_file) const;
   bool uniform_by_handle(uint64_t handle, MSEffectUniformView *view) const;
   bool technique_by_handle(uint64_t handle, MSEffectTechniqueView *view) const;
   bool uses_depth() const;
   bool uses_motion() const;
   uint32_t uses_raytrace_mask() const;
   void set_raytrace_texture(ID3D11Texture2D *texture);
   void set_raytrace_gi_texture(ID3D11Texture2D *texture);
   ID3D11ShaderResourceView *ensure_empty_raytrace_srv();
   ID3D11ShaderResourceView *ensure_empty_raytrace_gi_srv();
   bool uniform_handle(std::size_t index, uint64_t *handle) const;
   std::size_t technique_count() const;
   bool technique_at(std::size_t index, MSEffectTechniqueView *view,
                     std::vector<MSEffectAnnotationView> *annotations) const;
   bool decode_technique(uint64_t handle, size_t &effect, size_t &technique) const;
   bool decode_uniform(uint64_t handle, size_t &effect, size_t &uniform) const;
   MSEffectUniformView make_uniform_view(size_t effect_index, size_t uniform_index) const;
   const reshadefx::technique *find_technique_source(const Effect &effect, const std::string &name) const;
   bool move_technique(uint64_t handle, uint64_t target_handle);
   bool set_technique_enabled_handle(uint64_t handle, bool enabled);
   bool set_technique_order(const uint64_t *handles, std::size_t count);

   static Texture::SemanticKind classify_semantic(const std::string &semantic);
   TexturePtr find_texture(Effect &effect, const std::string &unique_name);
   ID3D11ShaderResourceView *resolve_texture(Effect &effect, const std::string &unique_name,
                                             bool srgb = false);
   ComPtr<ID3D11SamplerState> create_sampler(const reshadefx::sampler &info, std::string &out_errors);
   TexturePtr create_texture(const reshadefx::texture &info, std::string &out_errors,
                             const std::vector<fs::path> &texture_search_paths,
                             const std::unordered_map<std::string, fs::path> &texture_file_index,
                             std::vector<PendingTextureUpload> &deferred_uploads);
   fs::path find_texture_file(const std::string &name,
                              const std::vector<fs::path> &texture_search_paths,
                              const std::unordered_map<std::string, fs::path> &texture_file_index) const;

   void write_scalar(Effect &effect, Uniform &uniform, double value);
   void write_bytes(Effect &effect, size_t offset, const void *bytes, size_t size);
   bool apply_uniform_text(Effect &effect, Uniform &uniform, const std::string &text);
   std::string format_uniform(const Effect &effect, const Uniform &uniform) const;
   static Special special_from_annotations(const std::vector<reshadefx::annotation> &annotations);
};

namespace {

std::string format_float(float value) {
   char text[64];
   std::snprintf(text, sizeof(text), "%.9g", value);

   return text;
}

struct ShaderStageUsage {
   bool uses_cb = true;
   bool uses_srvs = true;
   bool uses_samplers = true;
   UINT max_srv = 0;
   UINT max_sampler = 0;
};

ShaderStageUsage reflect_shader_usage(const std::string &bytecode) {
   ShaderStageUsage usage{};
   if (bytecode.empty()) {
      usage.uses_cb = false;
      usage.uses_srvs = false;
      usage.uses_samplers = false;
      return usage;
   }
   ComPtr<ID3D11ShaderReflection> reflection;
   if (FAILED(D3DReflect(bytecode.data(), bytecode.size(), __uuidof(ID3D11ShaderReflection),
                         reinterpret_cast<void **>(reflection.GetAddressOf())))
       || reflection == nullptr) {
      // Fail safe: assume all resource stages may be used.
      return usage;
   }
   D3D11_SHADER_DESC desc{};
   if (FAILED(reflection->GetDesc(&desc))) {
      return usage;
   }
   usage.uses_cb = desc.ConstantBuffers > 0;
   usage.uses_srvs = false;
   usage.uses_samplers = false;
   for (UINT i = 0; i < desc.BoundResources; ++i) {
      D3D11_SHADER_INPUT_BIND_DESC bind{};
      if (FAILED(reflection->GetResourceBindingDesc(i, &bind))) {
         continue;
      }
      if (bind.Type == D3D_SIT_TEXTURE || bind.Type == D3D_SIT_TBUFFER
          || bind.Type == D3D_SIT_STRUCTURED || bind.Type == D3D_SIT_BYTEADDRESS) {
         usage.uses_srvs = true;
         usage.max_srv = std::max(usage.max_srv, bind.BindPoint + bind.BindCount);
      } else if (bind.Type == D3D_SIT_SAMPLER) {
         usage.uses_samplers = true;
         usage.max_sampler = std::max(usage.max_sampler, bind.BindPoint + bind.BindCount);
      }
   }
   return usage;
}

}  // namespace

bool MSEffectRuntime::Impl::initialize(ID3D11Device *new_device, ID3D11DeviceContext *new_context,
                                       std::string *out_errors) {
   if (new_device == nullptr || new_context == nullptr) {
      if (out_errors != nullptr) {
         *out_errors = "the engine needs a Direct3D 11 device and context";
      }

      return false;
   }

   device = new_device;
   context = new_context;

   D3D11_RASTERIZER_DESC rasterizer = {};
   rasterizer.FillMode = D3D11_FILL_SOLID;
   rasterizer.CullMode = D3D11_CULL_NONE;
   rasterizer.DepthClipEnable = TRUE;
   rasterizer.ScissorEnable = FALSE;
   rasterizer.MultisampleEnable = FALSE;
   rasterizer.AntialiasedLineEnable = FALSE;

   HRESULT result = device->CreateRasterizerState(&rasterizer, rasterizer_state.ReleaseAndGetAddressOf());

   if (FAILED(result)) {
      if (out_errors != nullptr) {
         *out_errors = "could not create the rasterizer state";
      }

      return false;
   }

   std::srand(static_cast<unsigned int>(std::time(nullptr)));

   return true;
}

void MSEffectRuntime::Impl::shutdown() {
   compile_cancelled.store(true, std::memory_order_release);
   std::lock_guard<std::recursive_mutex> lock(mutex);
   generation++;
   effects.clear();
   pending_uploads.clear();
   technique_order.clear();
   effects_loaded = false;
   active_semantic_mask.store(0u, std::memory_order_release);
   any_stencil_pass = false;
   used_vs_cbs = 0;
   used_ps_cbs = 1;
   used_cs_cbs = 0;
   used_vs_srvs = 0;
   used_ps_srvs = 4;
   used_cs_srvs = 0;
   used_vs_samplers = 0;
   used_ps_samplers = 2;
   used_cs_samplers = 0;
   used_cs_uavs = 0;
   has_compute_pass = false;
   active_effects.clear();
   pass_srvs.clear();
   backbuffer_dirty = false;
   color_source_samples = 1;
   color_source.Reset();
   backbuffer_rtv.Reset();
   backbuffer_rtv_srgb.Reset();
   for (CachedBackbufferView &cached : cached_backbuffer_views) {
      cached = CachedBackbufferView{};
   }
   cached_backbuffer_next = 0;
   color_copy.Reset();
   color_srv.Reset();
   color_srv_srgb.Reset();
   color_copy_rtv.Reset();
   color_copy_width = 0;
   color_copy_height = 0;
   color_copy_format = DXGI_FORMAT_UNKNOWN;
   motion_source.Reset();
   motion_srv.Reset();
   raytrace_source.Reset();
   raytrace_srv.Reset();
   raytrace_width = 0;
   raytrace_height = 0;
   empty_raytrace_tex.Reset();
   empty_raytrace_srv.Reset();
   raytrace_gi_source.Reset();
   raytrace_gi_srv.Reset();
   empty_raytrace_gi_tex.Reset();
   empty_raytrace_gi_srv.Reset();
   depth_source.Reset();
   depth_copy.Reset();
   depth_srv.Reset();
   depth_copy_width = 0;
   depth_copy_height = 0;
   depth_copy_format = DXGI_FORMAT_UNKNOWN;
   depth_direct = false;
   release_distance_resources();
   release_steady();
   distance_vertex_shader.Reset();
   distance_pixel_shader.Reset();
   distance_constants.Reset();
   distance_sampler.Reset();
   distance_ready = false;
   distance_attempted = false;
   distance_problem.clear();
   scene_colour_vertex_shader.Reset();
   scene_encode_pixel_shader.Reset();
   scene_encode_mrt_pixel_shader.Reset();
   scene_decode_pixel_shader.Reset();
   scene_original.Reset();
   scene_original_srv.Reset();
   scene_original_width = 0;
   scene_original_height = 0;
   scene_original_format = DXGI_FORMAT_UNKNOWN;
   scene_colour_ready = false;
   scene_colour_attempted = false;
   stencil_texture.Reset();
   stencil_view.Reset();
   stencil_width = 0;
   stencil_height = 0;
   rasterizer_state.Reset();
   preset = MSEffectIni();
   preset_path.clear();
   has_preset = false;
   device = nullptr;
   context = nullptr;
   width.store(0, std::memory_order_relaxed);
   height.store(0, std::memory_order_relaxed);
}

void MSEffectRuntime::Impl::invalidate_frame_state_shadow() {
   frame_common_state_set = false;
   cur_vs = nullptr;
   cur_ps = nullptr;
   cur_blend = nullptr;
   cur_dss = nullptr;
   cur_stencil_ref = 0;
   cur_topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
   cur_vs_cb = nullptr;
   cur_ps_cb = nullptr;
   cur_blend_known = false;
   cur_dss_known = false;
   cur_cs_bound = false;
   cur_vp_w = 0;
   cur_vp_h = 0;
}

void MSEffectRuntime::Impl::refresh_active_semantics() {
   uint32_t mask = 0u;
   for (const std::pair<size_t, size_t> &entry : technique_order) {
      if (entry.first >= effects.size()) {
         continue;
      }
      const Effect &effect = effects[entry.first];
      if (entry.second >= effect.techniques.size()) {
         continue;
      }
      const Technique &technique = effect.techniques[entry.second];
      if (technique.enabled) {
         mask |= technique.semantic_mask;
      }
   }
   active_semantic_mask.store(mask, std::memory_order_release);
}

void MSEffectRuntime::Impl::unbind_pipeline_used() {
   ID3D11ShaderResourceView *null_srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
   ID3D11SamplerState *null_samplers[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT] = {};
   ID3D11UnorderedAccessView *null_uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};

   if (used_ps_srvs != 0) {
      context->PSSetShaderResources(0, used_ps_srvs, null_srvs);
   }
   if (used_vs_srvs != 0) {
      context->VSSetShaderResources(0, used_vs_srvs, null_srvs);
   }
   if (used_cs_srvs != 0) {
      context->CSSetShaderResources(0, used_cs_srvs, null_srvs);
   }
   if (used_ps_samplers != 0) {
      context->PSSetSamplers(0, used_ps_samplers, null_samplers);
   }
   if (used_vs_samplers != 0) {
      context->VSSetSamplers(0, used_vs_samplers, null_samplers);
   }
   if (used_cs_samplers != 0) {
      context->CSSetSamplers(0, used_cs_samplers, null_samplers);
   }
   if (used_cs_uavs != 0) {
      context->CSSetUnorderedAccessViews(0, used_cs_uavs, null_uavs, nullptr);
   }
   context->OMSetRenderTargets(0, nullptr, nullptr);
}

void MSEffectRuntime::Impl::ensure_backbuffer_copy() {
   if (!backbuffer_dirty || color_copy == nullptr || color_source == nullptr) {
      return;
   }
   if (color_source_samples > 1) {
      context->ResolveSubresource(color_copy.Get(), 0, color_source.Get(), 0, color_copy_format);
   } else {
      context->CopyResource(color_copy.Get(), color_source.Get());
   }
   backbuffer_dirty = false;
}

void MSEffectRuntime::Impl::capture_state(SavedState &state) {
   state.saved_vs_cbs = used_vs_cbs;
   state.saved_ps_cbs = used_ps_cbs;
   state.saved_cs_cbs = used_cs_cbs;
   state.saved_vs_srvs = used_vs_srvs;
   state.saved_ps_srvs = used_ps_srvs;
   state.saved_cs_srvs = used_cs_srvs;
   state.saved_vs_samplers = used_vs_samplers;
   state.saved_ps_samplers = used_ps_samplers;
   state.saved_cs_samplers = used_cs_samplers;
   state.saved_cs_uavs = used_cs_uavs;
   state.saved_compute = has_compute_pass;

   ID3D11RenderTargetView *render_targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
   context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, render_targets,
                               state.depth_stencil.ReleaseAndGetAddressOf());

   for (size_t index = 0; index < std::size(render_targets); index++) {
      state.render_targets[index].Attach(render_targets[index]);
   }

   state.render_target_count = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;

   state.viewport_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
   context->RSGetViewports(&state.viewport_count, state.viewports);
   state.scissor_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
   context->RSGetScissorRects(&state.scissor_count, state.scissors);
   context->OMGetBlendState(state.blend_state.ReleaseAndGetAddressOf(), state.blend_factor, &state.sample_mask);
   context->OMGetDepthStencilState(state.depth_stencil_state.ReleaseAndGetAddressOf(), &state.stencil_reference);
   context->RSGetState(state.rasterizer_state.ReleaseAndGetAddressOf());
   context->IAGetInputLayout(state.input_layout.ReleaseAndGetAddressOf());
   context->IAGetPrimitiveTopology(&state.topology);
   context->VSGetShader(state.vertex_shader.ReleaseAndGetAddressOf(), nullptr, nullptr);
   context->PSGetShader(state.pixel_shader.ReleaseAndGetAddressOf(), nullptr, nullptr);
   if (state.saved_compute) {
      context->CSGetShader(state.compute_shader.ReleaseAndGetAddressOf(), nullptr, nullptr);
   }
   context->GSGetShader(state.geometry_shader.ReleaseAndGetAddressOf(), nullptr, nullptr);
   context->HSGetShader(state.hull_shader.ReleaseAndGetAddressOf(), nullptr, nullptr);
   context->DSGetShader(state.domain_shader.ReleaseAndGetAddressOf(), nullptr, nullptr);

   ID3D11Buffer *constants[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {};
   if (state.saved_vs_cbs != 0) {
      context->VSGetConstantBuffers(0, state.saved_vs_cbs, constants);
      for (UINT index = 0; index < state.saved_vs_cbs; index++) {
         state.vertex_constants[index].Attach(constants[index]);
         constants[index] = nullptr;
      }
   }
   if (state.saved_ps_cbs != 0) {
      context->PSGetConstantBuffers(0, state.saved_ps_cbs, constants);
      for (UINT index = 0; index < state.saved_ps_cbs; index++) {
         state.pixel_constants[index].Attach(constants[index]);
         constants[index] = nullptr;
      }
   }
   if (state.saved_cs_cbs != 0) {
      context->CSGetConstantBuffers(0, state.saved_cs_cbs, constants);
      for (UINT index = 0; index < state.saved_cs_cbs; index++) {
         state.compute_constants[index].Attach(constants[index]);
         constants[index] = nullptr;
      }
   }

   ID3D11ShaderResourceView *resources[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
   if (state.saved_vs_srvs != 0) {
      context->VSGetShaderResources(0, state.saved_vs_srvs, resources);
      for (UINT index = 0; index < state.saved_vs_srvs; index++) {
         state.vertex_resources[index].Attach(resources[index]);
         resources[index] = nullptr;
      }
   }
   if (state.saved_ps_srvs != 0) {
      context->PSGetShaderResources(0, state.saved_ps_srvs, resources);
      for (UINT index = 0; index < state.saved_ps_srvs; index++) {
         state.pixel_resources[index].Attach(resources[index]);
         resources[index] = nullptr;
      }
   }
   if (state.saved_cs_srvs != 0) {
      context->CSGetShaderResources(0, state.saved_cs_srvs, resources);
      for (UINT index = 0; index < state.saved_cs_srvs; index++) {
         state.compute_resources[index].Attach(resources[index]);
         resources[index] = nullptr;
      }
   }

   ID3D11SamplerState *samplers[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT] = {};
   if (state.saved_vs_samplers != 0) {
      context->VSGetSamplers(0, state.saved_vs_samplers, samplers);
      for (UINT index = 0; index < state.saved_vs_samplers; index++) {
         state.vertex_samplers[index].Attach(samplers[index]);
         samplers[index] = nullptr;
      }
   }
   if (state.saved_ps_samplers != 0) {
      context->PSGetSamplers(0, state.saved_ps_samplers, samplers);
      for (UINT index = 0; index < state.saved_ps_samplers; index++) {
         state.pixel_samplers[index].Attach(samplers[index]);
         samplers[index] = nullptr;
      }
   }
   if (state.saved_cs_samplers != 0) {
      context->CSGetSamplers(0, state.saved_cs_samplers, samplers);
      for (UINT index = 0; index < state.saved_cs_samplers; index++) {
         state.compute_samplers[index].Attach(samplers[index]);
         samplers[index] = nullptr;
      }
   }

   if (state.saved_cs_uavs != 0) {
      ID3D11UnorderedAccessView *access[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
      context->CSGetUnorderedAccessViews(0, state.saved_cs_uavs, access);
      for (UINT index = 0; index < state.saved_cs_uavs; index++) {
         state.compute_access[index].Attach(access[index]);
      }
      std::fill(state.compute_access_counts, state.compute_access_counts + state.saved_cs_uavs, 0xFFFFFFFFu);
   }
}

void MSEffectRuntime::Impl::restore_state(const SavedState &state) {
   ID3D11RenderTargetView *render_targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};

   for (size_t index = 0; index < std::size(render_targets); index++) {
      render_targets[index] = state.render_targets[index].Get();
   }

   context->OMSetRenderTargets(state.render_target_count, render_targets, state.depth_stencil.Get());
   context->RSSetViewports(state.viewport_count, state.viewports);
   context->RSSetScissorRects(state.scissor_count, state.scissors);
   context->OMSetBlendState(state.blend_state.Get(), state.blend_factor, state.sample_mask);
   context->OMSetDepthStencilState(state.depth_stencil_state.Get(), state.stencil_reference);
   context->RSSetState(state.rasterizer_state.Get());
   context->IASetInputLayout(state.input_layout.Get());
   context->IASetPrimitiveTopology(state.topology);
   context->VSSetShader(state.vertex_shader.Get(), nullptr, 0);
   context->PSSetShader(state.pixel_shader.Get(), nullptr, 0);
   if (state.saved_compute) {
      context->CSSetShader(state.compute_shader.Get(), nullptr, 0);
   }
   context->GSSetShader(state.geometry_shader.Get(), nullptr, 0);
   context->HSSetShader(state.hull_shader.Get(), nullptr, 0);
   context->DSSetShader(state.domain_shader.Get(), nullptr, 0);

   ID3D11Buffer *constants[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {};
   if (state.saved_vs_cbs != 0) {
      for (UINT index = 0; index < state.saved_vs_cbs; index++) {
         constants[index] = state.vertex_constants[index].Get();
      }
      context->VSSetConstantBuffers(0, state.saved_vs_cbs, constants);
   }
   if (state.saved_ps_cbs != 0) {
      for (UINT index = 0; index < state.saved_ps_cbs; index++) {
         constants[index] = state.pixel_constants[index].Get();
      }
      context->PSSetConstantBuffers(0, state.saved_ps_cbs, constants);
   }
   if (state.saved_cs_cbs != 0) {
      for (UINT index = 0; index < state.saved_cs_cbs; index++) {
         constants[index] = state.compute_constants[index].Get();
      }
      context->CSSetConstantBuffers(0, state.saved_cs_cbs, constants);
   }

   ID3D11ShaderResourceView *resources[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
   if (state.saved_vs_srvs != 0) {
      for (UINT index = 0; index < state.saved_vs_srvs; index++) {
         resources[index] = state.vertex_resources[index].Get();
      }
      context->VSSetShaderResources(0, state.saved_vs_srvs, resources);
   }
   if (state.saved_ps_srvs != 0) {
      for (UINT index = 0; index < state.saved_ps_srvs; index++) {
         resources[index] = state.pixel_resources[index].Get();
      }
      context->PSSetShaderResources(0, state.saved_ps_srvs, resources);
   }
   if (state.saved_cs_srvs != 0) {
      for (UINT index = 0; index < state.saved_cs_srvs; index++) {
         resources[index] = state.compute_resources[index].Get();
      }
      context->CSSetShaderResources(0, state.saved_cs_srvs, resources);
   }

   ID3D11SamplerState *samplers[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT] = {};
   if (state.saved_vs_samplers != 0) {
      for (UINT index = 0; index < state.saved_vs_samplers; index++) {
         samplers[index] = state.vertex_samplers[index].Get();
      }
      context->VSSetSamplers(0, state.saved_vs_samplers, samplers);
   }
   if (state.saved_ps_samplers != 0) {
      for (UINT index = 0; index < state.saved_ps_samplers; index++) {
         samplers[index] = state.pixel_samplers[index].Get();
      }
      context->PSSetSamplers(0, state.saved_ps_samplers, samplers);
   }
   if (state.saved_cs_samplers != 0) {
      for (UINT index = 0; index < state.saved_cs_samplers; index++) {
         samplers[index] = state.compute_samplers[index].Get();
      }
      context->CSSetSamplers(0, state.saved_cs_samplers, samplers);
   }

   if (state.saved_cs_uavs != 0) {
      ID3D11UnorderedAccessView *access[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
      for (UINT index = 0; index < state.saved_cs_uavs; index++) {
         access[index] = state.compute_access[index].Get();
      }
      context->CSSetUnorderedAccessViews(0, state.saved_cs_uavs, access,
                                         state.compute_access_counts);
   }
}

void MSEffectRuntime::Impl::release_pass_srvs(bool unbind_rtvs) {
   if (context == nullptr) {
      bound_vs_srvs = bound_ps_srvs = bound_cs_srvs = 0;
      bound_cs_uavs = 0;
      return;
   }

   ID3D11ShaderResourceView *no_srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
   ID3D11UnorderedAccessView *no_uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};

   if (bound_vs_srvs != 0) {
      context->VSSetShaderResources(0, std::min<UINT>(bound_vs_srvs, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT), no_srvs);
      bound_vs_srvs = 0;
   }
   if (bound_ps_srvs != 0) {
      context->PSSetShaderResources(0, std::min<UINT>(bound_ps_srvs, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT), no_srvs);
      bound_ps_srvs = 0;
   }
   if (bound_cs_srvs != 0) {
      context->CSSetShaderResources(0, std::min<UINT>(bound_cs_srvs, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT), no_srvs);
      bound_cs_srvs = 0;
   }
   if (bound_cs_uavs != 0) {
      context->CSSetUnorderedAccessViews(0, std::min<UINT>(bound_cs_uavs, D3D11_PS_CS_UAV_REGISTER_COUNT), no_uavs, nullptr);
      bound_cs_uavs = 0;
   }
   if (unbind_rtvs) {
      context->OMSetRenderTargets(0, nullptr, nullptr);
   }
}

void MSEffectRuntime::Impl::release_pass_bindings() {
   if (context == nullptr) {
      bound_vs_srvs = bound_ps_srvs = bound_cs_srvs = 0;
      bound_vs_samplers = bound_ps_samplers = bound_cs_samplers = 0;
      bound_cs_uavs = 0;
      return;
   }

   ID3D11ShaderResourceView *no_srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
   ID3D11SamplerState *no_samplers[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT] = {};
   ID3D11UnorderedAccessView *no_uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};

   if (bound_vs_srvs != 0) {
      context->VSSetShaderResources(0, std::min<UINT>(bound_vs_srvs, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT), no_srvs);
      bound_vs_srvs = 0;
   }
   if (bound_ps_srvs != 0) {
      context->PSSetShaderResources(0, std::min<UINT>(bound_ps_srvs, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT), no_srvs);
      bound_ps_srvs = 0;
   }
   if (bound_cs_srvs != 0) {
      context->CSSetShaderResources(0, std::min<UINT>(bound_cs_srvs, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT), no_srvs);
      bound_cs_srvs = 0;
   }
   if (bound_vs_samplers != 0) {
      context->VSSetSamplers(0, std::min<UINT>(bound_vs_samplers, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT), no_samplers);
      bound_vs_samplers = 0;
   }
   if (bound_ps_samplers != 0) {
      context->PSSetSamplers(0, std::min<UINT>(bound_ps_samplers, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT), no_samplers);
      bound_ps_samplers = 0;
   }
   if (bound_cs_samplers != 0) {
      context->CSSetSamplers(0, std::min<UINT>(bound_cs_samplers, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT), no_samplers);
      bound_cs_samplers = 0;
   }
   if (bound_cs_uavs != 0) {
      context->CSSetUnorderedAccessViews(0, std::min<UINT>(bound_cs_uavs, D3D11_PS_CS_UAV_REGISTER_COUNT), no_uavs, nullptr);
      bound_cs_uavs = 0;
   }
   context->OMSetRenderTargets(0, nullptr, nullptr);
}

bool MSEffectRuntime::Impl::load_settings_ini(const fs::path &path, std::string *out_errors) {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   MSEffectIni ini;
   std::string load_errors;

   if (!ini.load(path, &load_errors)) {
      if (out_errors != nullptr) {
         *out_errors = load_errors;
      }

      return false;
   }

   fs::path base = path.parent_path();
   MSEffectRuntimeSettings loaded;

   auto resolve = [&base](const std::string &text) -> fs::path {
      fs::path value = fs::u8path(text);

      while (!value.empty() && (value.filename() == "**" || value.filename() == "*")) {
         value = value.parent_path();
      }

      if (value.empty()) {
         value = ".";
      }

      return value.is_absolute() ? value : base / value;
   };

   for (const std::string &entry : split_list(ini.get("GENERAL", "EffectSearchPaths"), ',')) {
      loaded.effect_search_paths.push_back(resolve(entry));
   }

   for (const std::string &entry : split_list(ini.get("GENERAL", "TextureSearchPaths"), ',')) {
      loaded.texture_search_paths.push_back(resolve(entry));
   }

   for (const std::string &entry : split_list(ini.get("GENERAL", "PreprocessorDefinitions"), ',')) {
      size_t equals = entry.find('=');

      if (equals == std::string::npos) {
         loaded.definitions.emplace_back(entry, "1");
      } else {
         loaded.definitions.emplace_back(trim(entry.substr(0, equals)), trim(entry.substr(equals + 1)));
      }
   }

   std::string preset_value = trim(ini.get("GENERAL", "PresetPath"));

   if (!preset_value.empty()) {
      loaded.preset_path = resolve(preset_value);
   }

   std::string cache_value = trim(ini.get("GENERAL", "IntermediateCachePath"));

   if (!cache_value.empty()) {
      loaded.intermediate_cache_path = resolve(cache_value);
   }

   loaded.performance_mode = trim(ini.get("GENERAL", "PerformanceMode")) == "1";
   loaded.skip_loading_disabled_effects = trim(ini.get("GENERAL", "SkipLoadingDisabledEffects")) == "1";

   // Optional clip planes for the depth encode; invalid or missing text keeps
   // the built-in defaults (0.1, 3000).
   float depth_near = kDefaultClipNear;
   float depth_far = kDefaultClipFar;
   const std::string depth_near_text = trim(ini.get("GENERAL", "DepthNear"));
   const std::string depth_far_text = trim(ini.get("GENERAL", "DepthFar"));

   if (!depth_near_text.empty() && !depth_far_text.empty()) {
      const float parsed_near = std::strtof(depth_near_text.c_str(), nullptr);
      const float parsed_far = std::strtof(depth_far_text.c_str(), nullptr);

      if (std::isfinite(parsed_near) && std::isfinite(parsed_far) && parsed_near > 0.0f
          && parsed_far > parsed_near) {
         depth_near = parsed_near;
         depth_far = parsed_far;
      }
   }

   clip_near.store(depth_near);
   clip_far.store(depth_far);

   settings = loaded;
   preset_path = loaded.preset_path;
   {
      std::error_code exists_code;
      has_preset = !preset_path.empty() && fs::exists(preset_path, exists_code) && !exists_code;
   }

   if (has_preset) {
      std::string preset_errors;

      if (preset.load(preset_path, &preset_errors)) {
         preset_write_time = file_write_time(preset_path);
      } else if (out_errors != nullptr) {
         *out_errors = preset_errors;
      }
   }

   return true;
}

bool MSEffectRuntime::Impl::load_effects(uint32_t new_width, uint32_t new_height, std::string *out_errors) {
   struct CompileProgressGuard {
      std::atomic<bool> *active;
      ~CompileProgressGuard() { active->store(false, std::memory_order_release); }
   };
   compile_active.store(true, std::memory_order_release);
   compile_cancelled.store(false, std::memory_order_release);
   reload_requested.store(false, std::memory_order_release);
   compile_total.store(0, std::memory_order_relaxed);
   compile_done.store(0, std::memory_order_relaxed);
   CompileProgressGuard progress_guard{&compile_active};

   if (device == nullptr || context == nullptr) {
      std::lock_guard<std::recursive_mutex> lock(mutex);
      errors = "the engine is not initialized";
      effects_loaded = false;
      if (out_errors != nullptr) {
         *out_errors = errors;
      }
      return false;
   }

   const uint32_t compile_width = new_width == 0 ? 1 : new_width;
   const uint32_t compile_height = new_height == 0 ? 1 : new_height;
   MSEffectRuntimeSettings compile_settings;
   uint64_t load_generation = 0;
   bool preset_has_techniques = false;
   std::string preset_techniques;
   {
      std::lock_guard<std::recursive_mutex> lock(mutex);
      compile_settings = settings;
      load_generation = generation;
      preset_has_techniques = has_preset && preset.has(std::string(), "Techniques");
      if (preset_has_techniques) {
         preset_techniques = preset.get(std::string(), "Techniques");
      }
   }
   // A present Techniques key is authoritative even when empty: an empty preset
   // compiles nothing instead of falling back to the whole installed library.
   const bool fast_startup_filtered = compile_settings.skip_loading_disabled_effects && preset_has_techniques;

   std::vector<fs::path> files;
   std::set<std::string> seen;

   for (const fs::path &root : compile_settings.effect_search_paths) {
      std::error_code code;

      if (!fs::exists(root, code)) {
         continue;
      }

      if (fs::is_regular_file(root, code)) {
         files.push_back(root);
         continue;
      }

      for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, code), end;
           it != end && !code; it.increment(code)) {
         std::error_code entry_code;
         if (!it->is_regular_file(entry_code) || entry_code) {
            continue;
         }

         if (lower(it->path().extension().u8string()) == ".fx") {
            files.push_back(it->path());
         }
      }
   }

   std::sort(files.begin(), files.end());

   std::vector<fs::path> uniqueFiles;
   std::vector<std::string> uniqueNames;

   for (const fs::path &file : files) {
      std::string filename_u8 = file.filename().u8string();
      std::string key = lower(filename_u8);

      if (!seen.insert(key).second) {
         continue;
      }

      uniqueFiles.push_back(file);
      uniqueNames.push_back(std::move(filename_u8));
   }

   // Fast startup: compile only the effect files the active preset names. The
   // menu's "Browse all installed" clears SkipLoadingDisabledEffects and reloads
   // the full library. Missing preset or no Techniques key falls back to all files.
   if (fast_startup_filtered) {
      std::set<std::string> wanted;
      for (const std::string &entry : split_list(preset_techniques, ',')) {
         const size_t at = entry.rfind('@');
         if (at == std::string::npos) {
            continue;
         }
         std::string file = lower(trim(entry.substr(at + 1)));
         const size_t slash = file.find_last_of("/\\");
         if (slash != std::string::npos) {
            file = file.substr(slash + 1);
         }
         if (!file.empty()) {
            wanted.insert(file);
         }
      }
      std::vector<fs::path> filteredFiles;
      std::vector<std::string> filteredNames;
      for (size_t index = 0; index < uniqueFiles.size(); index++) {
         if (wanted.count(lower(uniqueNames[index])) != 0) {
            filteredFiles.push_back(uniqueFiles[index]);
            filteredNames.push_back(uniqueNames[index]);
         }
      }
      uniqueFiles.swap(filteredFiles);
      uniqueNames.swap(filteredNames);
   }

   // Include search roots plus only subdirectories that actually contain header
   // files (.fxh/.h), avoiding O(all_dirs) stat storms per #include. Shallow
   // directories come first so the kit's own ReShade.fxh wins over pack copies.
   std::vector<fs::path> include_roots;
   for (const fs::path &root : compile_settings.effect_search_paths) {
      std::error_code code;
      include_roots.push_back(root);
      if (!fs::is_directory(root, code)) {
         continue;
      }
      for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, code), end;
           it != end && !code; it.increment(code)) {
         std::error_code entry_code;
         if (!it->is_regular_file(entry_code) || entry_code) {
            continue;
         }
         const std::string ext = lower(it->path().extension().u8string());
         if (ext == ".fxh" || ext == ".h") {
            include_roots.push_back(it->path().parent_path());
         }
      }
   }
   std::sort(include_roots.begin(), include_roots.end(), [](const fs::path &left, const fs::path &right) {
      const auto left_depth = std::distance(left.begin(), left.end());
      const auto right_depth = std::distance(right.begin(), right.end());
      return left_depth != right_depth ? left_depth < right_depth : left < right;
   });
   include_roots.erase(std::unique(include_roots.begin(), include_roots.end()), include_roots.end());

   // Compile the whole library across a bounded worker pool; one 64 MiB
   // stack thread per effect ran the cold load for minutes. Only the device
   // resource build stays on this thread.
   compile_total.store(static_cast<uint32_t>(uniqueFiles.size()), std::memory_order_relaxed);
   std::vector<MSEffectCompileResult> compiled(uniqueFiles.size());
   std::atomic<size_t> nextIndex{0};
   const unsigned hardware = std::thread::hardware_concurrency();
   const unsigned workerCount = std::max(1u, std::min(8u, hardware == 0 ? 4u : hardware));

   {
      std::vector<std::thread> workers;
      workers.reserve(workerCount);

      for (unsigned worker = 0; worker < workerCount; ++worker) {
         workers.emplace_back([&]() {
            for (;;) {
               if (compile_cancelled.load(std::memory_order_acquire)) {
                  return;
               }
               const size_t index = nextIndex.fetch_add(1);
               if (index >= uniqueFiles.size()) {
                  return;
               }

               const fs::path &file = uniqueFiles[index];
               // Known reshadefx parser hangs in the community library; skip
               // them so the remaining effects load instead of stalling startup.
               if (lower(uniqueNames[index]) == "motionfocus.fx" || lower(uniqueNames[index]) == "dlss5_feed.fx") {
                  compiled[index].success = false;
                  compiled[index].errors = "skipped: effect triggers a compiler hang";
                  compile_done.fetch_add(1, std::memory_order_release);
                  continue;
               }
               MSEffectCompileRequest request;
               request.source_file = file;
               request.buffer_width = compile_width;
               request.buffer_height = compile_height;
               request.color_format = compile_settings.color_format;
               request.color_space = compile_settings.color_space;
               request.color_bit_depth = compile_settings.color_bit_depth;
               request.definitions = compile_settings.definitions;
               request.performance_mode = compile_settings.performance_mode;
               request.want_assembly = false;
               request.cache_directory = compile_settings.intermediate_cache_path;
               // With persistent binary caching active, compile shaders at full
               // Level 3 for faster GPU execution; without a cache, stay at Level 1.
               request.optimization_level = compile_settings.intermediate_cache_path.empty() ? 1 : 3;
               request.include_paths.push_back(file.parent_path());

               for (const fs::path &root : include_roots) {
                  request.include_paths.push_back(root);
               }

               try {
                  compiled[index] = ms_effect_compile_on_large_stack(request);
               } catch (const std::exception &error) {
                  compiled[index].success = false;
                  compiled[index].errors =
                     std::string("the effect compiler threw: ") + error.what();
               } catch (...) {
                  compiled[index].success = false;
                  compiled[index].errors = "the effect compiler threw an unknown exception";
               }
               compile_done.fetch_add(1, std::memory_order_release);
            }
         });
      }

      for (std::thread &worker : workers) {
         worker.join();
      }
   }

   if (compile_cancelled.load(std::memory_order_acquire)) {
      if (out_errors != nullptr) {
         *out_errors = "effect compilation was cancelled";
      }
      return false;
   }

   // ReShade keeps one resource per texture unique name across every effect
   // file, merging render-target/storage usage and mip levels. Build that pool
   // once here so a scratch texture written by one effect is the same render
   // target the next effect samples.
   std::vector<std::pair<std::string, reshadefx::texture>> texture_specs;
   std::map<std::string, size_t> texture_spec_index;
   bool any_source_texture = false;

   for (const MSEffectCompileResult &result : compiled) {
      if (!result.success) {
         continue;
      }

      for (const reshadefx::texture &info : result.module.textures) {
         if (info.semantic.empty() && !annotation_string(info.annotations, "source").empty()) {
            any_source_texture = true;
         }
         auto found = texture_spec_index.find(info.unique_name);

         if (found == texture_spec_index.end()) {
            texture_spec_index.emplace(info.unique_name, texture_specs.size());
            texture_specs.emplace_back(info.unique_name, info);
         } else {
            reshadefx::texture &merged = texture_specs[found->second].second;
            merged.render_target = merged.render_target || info.render_target;
            merged.storage_access = merged.storage_access || info.storage_access;
            merged.levels = std::max(merged.levels, info.levels);
         }
      }
   }

   // Build a single lowercase filename -> path index across TextureSearchPaths
   // when any source texture is needed, replacing O(textures * files) recursive walks.
   std::unordered_map<std::string, fs::path> texture_file_index;
   if (any_source_texture) {
      for (const fs::path &root : compile_settings.texture_search_paths) {
         std::error_code code;
         if (!fs::exists(root, code)) {
            continue;
         }
         for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, code), end;
              it != end && !code; it.increment(code)) {
            std::error_code entry_code;
            if (!it->is_regular_file(entry_code) || entry_code) {
               continue;
            }
            texture_file_index.emplace(lower(it->path().filename().u8string()), it->path());
         }
      }
   }

   std::map<std::string, TexturePtr> texture_pool;
   std::vector<PendingTextureUpload> local_pending_uploads;
   std::string texture_pool_errors;

   for (const std::pair<std::string, reshadefx::texture> &entry : texture_specs) {
      if (compile_cancelled.load(std::memory_order_acquire)) {
         if (out_errors != nullptr) {
            *out_errors = "effect compilation was cancelled";
         }
         return false;
      }
      TexturePtr texture = create_texture(entry.second, texture_pool_errors,
                                          compile_settings.texture_search_paths,
                                          texture_file_index, local_pending_uploads);

      if (texture != nullptr) {
         texture_pool.emplace(entry.first, texture);
      }
   }

   std::vector<Effect> built;
   std::string localErrors = texture_pool_errors;

   for (size_t index = 0; index < uniqueFiles.size(); ++index) {
      Effect effect;
      effect.file = uniqueNames[index];
      effect.path = uniqueFiles[index];
      effect.compiled = std::move(compiled[index]);

      if (!effect.compiled.success) {
         effect.errors = effect.compiled.errors;

         if (effect.errors.empty()) {
            effect.errors = "the effect did not compile";
         }

         localErrors += "[" + effect.file + "] " + effect.errors;

         if (localErrors.back() != '\n') {
            localErrors += '\n';
         }

         continue;
      }

      if (!build_effect(effect, texture_pool, compile_settings)) {
         localErrors += "[" + effect.file + "] " + effect.errors + '\n';
         continue;
      }

      built.push_back(std::move(effect));
   }

   // An empty fast-startup preset is a valid empty library, not a missing install.
   if (!fast_startup_filtered && built.empty() && localErrors.empty()) {
      localErrors = "no effect files were found in the effect search paths\n";
   }

   {
      std::lock_guard<std::recursive_mutex> lock(mutex);

      if (generation != load_generation || compile_cancelled.load(std::memory_order_acquire)) {
         if (out_errors != nullptr) {
            *out_errors = "the engine shut down while the effects were loading";
         }

         return false;
      }

      effects = std::move(built);
      pending_uploads = std::move(local_pending_uploads);
      loaded_width = compile_width;
      loaded_height = compile_height;
      any_stencil_pass = false;
      used_vs_cbs = 0;
      used_ps_cbs = 1;
      used_cs_cbs = 0;
      used_vs_srvs = 0;
      used_ps_srvs = 4;
      used_cs_srvs = 0;
      used_vs_samplers = 0;
      used_ps_samplers = 2;
      used_cs_samplers = 0;
      used_cs_uavs = 0;
      has_compute_pass = false;

      for (const Effect &effect : effects) {
         const bool has_cb = effect.constants != nullptr;
         for (const Technique &technique : effect.techniques) {
            for (const Pass &pass : technique.passes) {
               if (pass.uses_stencil) {
                  any_stencil_pass = true;
               }
               if (pass.compute) {
                  has_compute_pass = true;
                  if (has_cb && pass.cs_uses_cb) used_cs_cbs = std::max<UINT>(used_cs_cbs, 1u);
                  if (pass.cs_uses_srvs) used_cs_srvs = std::max<UINT>(used_cs_srvs, pass.srv_count);
                  if (pass.cs_uses_samplers) {
                     used_cs_samplers = std::max<UINT>(used_cs_samplers, static_cast<UINT>(pass.resolved_samplers.size()));
                  }
                  used_cs_uavs = std::max<UINT>(used_cs_uavs, static_cast<UINT>(pass.resolved_uavs.size()));
               } else {
                  if (has_cb && pass.vs_uses_cb) used_vs_cbs = std::max<UINT>(used_vs_cbs, 1u);
                  if (has_cb && pass.ps_uses_cb) used_ps_cbs = std::max<UINT>(used_ps_cbs, 1u);
                  if (pass.vs_uses_srvs) used_vs_srvs = std::max<UINT>(used_vs_srvs, pass.srv_count);
                  if (pass.ps_uses_srvs) used_ps_srvs = std::max<UINT>(used_ps_srvs, pass.srv_count);
                  if (pass.vs_uses_samplers) {
                     used_vs_samplers = std::max<UINT>(used_vs_samplers, static_cast<UINT>(pass.resolved_samplers.size()));
                  }
                  if (pass.ps_uses_samplers) {
                     used_ps_samplers = std::max<UINT>(used_ps_samplers, static_cast<UINT>(pass.resolved_samplers.size()));
                  }
               }
            }
         }
      }
      used_vs_srvs = std::min<UINT>(used_vs_srvs, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT);
      used_ps_srvs = std::min<UINT>(used_ps_srvs, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT);
      used_cs_srvs = std::min<UINT>(used_cs_srvs, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT);
      used_vs_samplers = std::min<UINT>(used_vs_samplers, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT);
      used_ps_samplers = std::min<UINT>(used_ps_samplers, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT);
      used_cs_samplers = std::min<UINT>(used_cs_samplers, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT);
      used_cs_uavs = std::min<UINT>(used_cs_uavs, D3D11_PS_CS_UAV_REGISTER_COUNT);

      technique_order.clear();
      errors = std::move(localErrors);
      // A reload requested while the worker ran leaves the runtime unloaded
      // until the next load commits the changed settings.
      effects_loaded = !reload_requested.load(std::memory_order_acquire);
      apply_preset();
      rebuild_order();
      refresh_active_semantics();
      if (out_errors != nullptr) {
         *out_errors = errors;
      }
      // Zero effects with no errors is a loaded empty library (empty fast-startup
      // preset); real compile failures still report false.
      return !effects.empty() || errors.empty();
   }
}

void MSEffectRuntime::Impl::reload() {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   reload_requested.store(true, std::memory_order_release);
   // A failed distance compile is retried after a reload instead of staying
   // dead for the session.
   distance_attempted = false;
   effects_loaded = false;
}

bool MSEffectRuntime::Impl::take_reload_request() {
   return reload_requested.exchange(false, std::memory_order_acq_rel);
}

bool MSEffectRuntime::Impl::technique_reads_depth(const Effect &effect, const Technique &technique) const {
   const reshadefx::effect_module &module = effect.compiled.module;

   auto texture_is_depth = [&effect](const std::string &name) {
      auto found = effect.textures.find(name);

      return found != effect.textures.end() && found->second != nullptr
         && found->second->semantic_kind == Texture::SemanticKind::depth;
   };

   for (const Pass &pass : technique.passes) {
      for (const TextureBinding &binding : pass.textures) {
         if (binding.index < module.samplers.size()
             && texture_is_depth(module.samplers[binding.index].texture_name)) {
            return true;
         }
      }

      for (const std::pair<uint32_t, size_t> &binding : pass.storages) {
         if (binding.second < module.storages.size()
             && texture_is_depth(module.storages[binding.second].texture_name)) {
            return true;
         }
      }
   }

   return false;
}

MSEffectCamera MSEffectRuntime::Impl::current_camera() const {
   std::lock_guard<std::mutex> lock(camera_mutex);
   return frame_camera_state;
}

void MSEffectRuntime::Impl::release_steady() {
   if (steady != nullptr) {
      steady->reset();
      steady->shutdown();
      steady.reset();
   }

   steady_attempted = false;
   steady_serial = 0;
   steady_last_serial = 0;
   steady_history_active = false;
   steady_status_text.clear();
   steady_runs.clear();
   steady_run_for_order.clear();
   steady_run_begun.clear();
}

void MSEffectRuntime::Impl::render(ID3D11Texture2D *color, ID3D11Texture2D *depth, double time_seconds,
                                   double delta_seconds, uint64_t new_frame_count,
                                   ID3D11Texture2D *motion_vectors) {
   if (device == nullptr || context == nullptr || color == nullptr) {
      return;
   }

   std::lock_guard<std::recursive_mutex> lock(mutex);

   // Every render call advances the steady serial, including the ones that
   // return early below: history from two frames ago must never pass for one.
   steady_serial++;

   // Under-UI scene colour: the flag is set by the scene render only and is
   // consumed here, so a later over-UI render can never inherit it.
   const bool sceneConvertRequested =
      scene_colour_linear.exchange(false, std::memory_order_relaxed);

   // One device-state check per frame: after a TDR every draw is a no-op, so
   // stop claiming the effects are loaded and let the host rebuild.
   if (new_frame_count != device_check_frame) {
      device_check_frame = new_frame_count;

      if (FAILED(device->GetDeviceRemovedReason())) {
         effects_loaded = false;
         errors = "the Direct3D device was removed";
         return;
      }
   }

   D3D11_TEXTURE2D_DESC color_desc = {};
   color->GetDesc(&color_desc);

   // Nothing to draw: leave the caller's context untouched instead of paying a
   // full state capture, pipeline unbind and restore for an empty frame.
   techniques_rendered_last_frame.store(0, std::memory_order_relaxed);
   if (!effects_loaded || color_desc.Width != loaded_width || color_desc.Height != loaded_height) {
      return;
   }

   width.store(color_desc.Width, std::memory_order_relaxed);
   height.store(color_desc.Height, std::memory_order_relaxed);
   frame_time = time_seconds;
   delta_time = delta_seconds;
   frame_count = new_frame_count;

   if (!effects_enabled.load(std::memory_order_relaxed)) {
      if (steady != nullptr && steady_history_active) {
         steady->reset();
         steady_history_active = false;
         steady_last_serial = 0;
      }
      steady_status_text = steady_enabled.load(std::memory_order_relaxed)
         ? "No ambient occlusion, reflection or illumination effect is on" : std::string();
      frames_rendered.fetch_add(1, std::memory_order_relaxed);
      return;
   }

   active_effects.assign(effects.size(), 0);
   bool any_enabled = false;

   for (const std::pair<size_t, size_t> &entry : technique_order) {
      if (entry.first >= effects.size() || entry.first >= active_effects.size()) {
         continue;
      }

      Effect &effect = effects[entry.first];

      if (entry.second >= effect.techniques.size() || !effect.techniques[entry.second].enabled) {
         continue;
      }

      active_effects[entry.first] = 1;
      any_enabled = true;
   }

   if (!any_enabled) {
      if (steady != nullptr && steady_history_active) {
         steady->reset();
         steady_history_active = false;
         steady_last_serial = 0;
      }
      steady_status_text = steady_enabled.load(std::memory_order_relaxed)
         ? "No ambient occlusion, reflection or illumination effect is on" : std::string();
      frames_rendered.fetch_add(1, std::memory_order_relaxed);
      return;
   }

   SavedState saved;
   capture_state(saved);
   // The caller's raw pass may still have its render target / depth attachment
   // bound; clear the output stage before copying the colour or creating and
   // binding the depth SRV on the same surfaces.
   unbind_pipeline_used();
   release_pass_bindings();
   invalidate_frame_state_shadow();
   frame_date_valid = false;
   frame_camera_fetched = false;

   struct RestoreGuard {
      Impl *impl;
      SavedState *state;

      ~RestoreGuard() {
         impl->restore_state(*state);
      }
   } guard = {this, &saved};

   if (!ensure_frame_targets(color, depth)) {
      return;
   }

   // Flush source texture uploads queued by background load_effects() on the
   // render thread where ID3D11DeviceContext access is strictly single-threaded.
   if (!pending_uploads.empty()) {
      for (PendingTextureUpload &upload : pending_uploads) {
         if (upload.resource != nullptr && !upload.pixels.empty()) {
            context->UpdateSubresource(upload.resource.Get(), 0, nullptr, upload.pixels.data(),
                                       upload.row_pitch, upload.slice_pitch);
            if (upload.mip_srv != nullptr) {
               context->GenerateMips(upload.mip_srv.Get());
            }
         }
      }
      pending_uploads.clear();
   }

   // Bind the host's camera motion vectors for the MOTION semantic. A null
   // texture clears the cache so a later request cannot sample a destroyed
   // surface from an earlier stage.
   if (motion_vectors != motion_source.Get()) {
      motion_source.Reset();
      motion_srv.Reset();
      if (motion_vectors != nullptr) {
         D3D11_TEXTURE2D_DESC motion_desc{};
         motion_vectors->GetDesc(&motion_desc);
         ComPtr<ID3D11ShaderResourceView> view;
         if (motion_desc.Width == loaded_width && motion_desc.Height == loaded_height
             && SUCCEEDED(device->CreateShaderResourceView(motion_vectors, nullptr,
                   view.GetAddressOf())) && view != nullptr) {
            motion_source = motion_vectors;
            motion_srv = view;
         }
      }
   }

   // The under-UI scene is linear while the effect chain is display-referred.
   // Feed the chain an sRGB-encoded copy, then move the chain's relative change
   // back onto the original linear scene.  The flag is only ever set by the
   // under-UI scene render, so no format guess is needed here.
   const bool sceneConvert = sceneConvertRequested && ensure_scene_colour_pipeline();

   bool sceneConverted = false;

   if (sceneConvert && ensure_scene_original(color)) {
      // Copy linear scene once into scene_original and sample it directly during
      // EncodePS (eliminating a wasted pre-encode CopyResource to color_copy).
      // When color_copy_rtv is available, EncodeMrtPS populates BOTH color and
      // color_copy in a single pass so pass 0 skips CopyResource(color_copy, color) too!
      context->CopyResource(scene_original.Get(), color);
      if (color_copy_rtv != nullptr && scene_encode_mrt_pixel_shader != nullptr) {
         draw_scene_colour(scene_encode_mrt_pixel_shader.Get(), scene_original_srv.Get(), nullptr,
                           color_copy_rtv.Get());
         backbuffer_dirty = false;
      } else {
         draw_scene_colour(scene_encode_pixel_shader.Get(), scene_original_srv.Get(), nullptr);
         backbuffer_dirty = true;
      }
      invalidate_frame_state_shadow();
      sceneConverted = true;
   }

   // Decide which effects read distance this frame and encode the depth they
   // need before any technique samples it.
   prepare_depth_frame();

   const bool steadyWanted = steady_enabled.load(std::memory_order_relaxed);
   bool steadyUsable = false;

   if (steadyWanted) {
      if (steady == nullptr) {
         steady = std::make_unique<MSSteady>();
      }

      if (!steady_attempted) {
         steady_attempted = true;
         steady->initialize(device, context);
      }

      if (steady->ready()) {
         steadyUsable = color_desc.SampleDesc.Count == 1 && color_desc.MipLevels == 1
            && color_desc.ArraySize == 1
            && (color_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;
      }
   }

   steady_runs.clear();
   steady_run_for_order.assign(technique_order.size(), -1);

   // Run identity includes the stage. Flip-model back buffers alternate every
   // frame, so the colour pointer cannot stand for a stage; the paired depth
   // surface can: under-UI grades against its shared depth, Present against the
   // client's. Two stages must never share history.
   const uint64_t steady_stage =
      depth != nullptr ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(depth)) : 0;

   if (steadyWanted && steadyUsable) {
      int previous_run = -1;

      for (size_t position = 0; position < technique_order.size(); ++position) {
         const std::pair<size_t, size_t> &entry = technique_order[position];

         if (entry.first >= effects.size()) {
            previous_run = -1;
            continue;
         }

         Effect &effect = effects[entry.first];

         if (entry.second >= effect.techniques.size()) {
            previous_run = -1;
            continue;
         }

         Technique &technique = effect.techniques[entry.second];

         if (!technique.enabled) {
            previous_run = -1;
            continue;
         }

         if (!technique.steady_eligible) {
            previous_run = -1;
            continue;
         }

         const uint32_t pattern = technique.steady_pattern;

         if (previous_run < 0
             || steady_runs[static_cast<size_t>(previous_run)].pattern_pixels != pattern) {
            if (steady_runs.size() >= kSteadyMaxRuns) {
               previous_run = -1;
               continue;
            }

            SteadyRunPlan plan;
            plan.pattern_pixels = pattern;
            plan.key = (kSteadyFnvOffset ^ steady_stage) * kSteadyFnvPrime;
            plan.first_order = position;
            plan.last_order = position;
            steady_runs.push_back(std::move(plan));
            previous_run = static_cast<int>(steady_runs.size() - 1);
         }

         SteadyRunPlan &plan = steady_runs[static_cast<size_t>(previous_run)];
         const uint64_t technique_id = make_handle(entry.first, entry.second);
         plan.key = (plan.key ^ technique_id) * kSteadyFnvPrime;
         plan.last_order = position;

         if (!plan.names.empty()) {
            plan.names += ", ";
         }

         plan.names += technique.name;
         steady_run_for_order[position] = previous_run;
      }
   }

   const bool steadySmoothing = steadyWanted && steadyUsable && steady != nullptr
      && steady->ready() && !steady_runs.empty();

   if (steadySmoothing) {
      if (steady_last_serial + 1 != steady_serial) {
         steady->reset();
      }
   } else if (steady != nullptr && steady_history_active) {
      steady->reset();
      steady_history_active = false;
      steady_last_serial = 0;
   }

   // Only fetch the camera mutex once per frame if either steady smoothing or
   // a world_up uniform needs it.
   MSEffectCamera cameraState{};
   if (steadySmoothing) {
      cameraState = current_camera();
      frame_camera_cached = cameraState;
      frame_camera_fetched = true;
   }

   // Only effects with an enabled technique can reach the GPU this frame; their
   // constants still get the current specials. Disabled effects pay nothing.
   for (size_t index = 0; index < effects.size(); ++index) {
      if (index >= active_effects.size() || active_effects[index] == 0) {
         continue;
      }

      Effect &effect = effects[index];
      update_specials(effect);
      upload_constants(effect);
   }

   MSSteadyCamera steadyCamera{};
   steadyCamera.valid = cameraState.valid;

   for (int index = 0; index < 12; ++index) {
      steadyCamera.world_to_view[index] = cameraState.world_to_view[index];
   }

   steadyCamera.projection_x = cameraState.projection_x;
   steadyCamera.projection_y = cameraState.projection_y;
   steadyCamera.near_plane = cameraState.near_plane;
   steadyCamera.vertical_fov_radians = cameraState.vertical_fov_radians;
   steadyCamera.aspect = cameraState.aspect;

   steady_run_begun.assign(steady_runs.size(), 0);
   bool steadyAnyFinished = false;
   bool steadyFinishFailed = false;
   std::string steadyFailure;

   for (size_t position = 0; position < technique_order.size(); ++position) {
      const std::pair<size_t, size_t> &entry = technique_order[position];

      if (entry.first >= effects.size()) {
         continue;
      }

      Effect &effect = effects[entry.first];

      if (entry.second >= effect.techniques.size()) {
         continue;
      }

      Technique &technique = effect.techniques[entry.second];

      if (!technique.enabled) {
         continue;
      }

      const int runIndex = position < steady_run_for_order.size()
         ? steady_run_for_order[position] : -1;

      if (runIndex >= 0 && steadySmoothing) {
         const SteadyRunPlan &plan = steady_runs[static_cast<size_t>(runIndex)];

         if (position == plan.first_order) {
            const bool begun = steady->begin(static_cast<uint32_t>(runIndex), plan.key, color,
               color_desc.Width, color_desc.Height, color_desc.Format, plan.pattern_pixels);

            if (begun) {
               steady_run_begun[static_cast<size_t>(runIndex)] = 1;
            } else {
               steadyFinishFailed = true;
               steadyFailure = steady->problem();
            }
         }
      }

      render_technique(effect, technique);
      techniques_rendered_last_frame.fetch_add(1, std::memory_order_relaxed);

      if (runIndex >= 0 && steadySmoothing) {
         const SteadyRunPlan &plan = steady_runs[static_cast<size_t>(runIndex)];

         if (position == plan.last_order
             && steady_run_begun[static_cast<size_t>(runIndex)] != 0) {
            if (steady->finish(static_cast<uint32_t>(runIndex), color, depth, &steadyCamera)) {
               steadyAnyFinished = true;
               // The apply pass wrote the presented texture through its own
               // view; the runtime's cached copy is stale now.
               backbuffer_dirty = true;
            } else {
               steadyFinishFailed = true;
               steadyFailure = steady->problem();
            }
            invalidate_frame_state_shadow();
         }
      }
   }

   if (!steadyWanted) {
      steady_status_text.clear();
   } else if (steady == nullptr || !steady->ready()) {
      steady_status_text = steady != nullptr && !steady->problem().empty()
         ? "Not available: " + steady->problem() : "Starting";
   } else if (!steadyUsable) {
      steady_status_text = "Not available: the scene is not readable";
   } else if (steady_runs.empty()) {
      steady_status_text = "No ambient occlusion, reflection or illumination effect is on";
   } else if (steadyFinishFailed) {
      steady_status_text = steadyFailure.empty()
         ? "Waiting for depth" : "Not available: " + steadyFailure;
   } else if (!steadyAnyFinished) {
      steady_status_text = "Waiting for depth";
   } else {
      std::string names;

      for (const SteadyRunPlan &plan : steady_runs) {
         if (!names.empty()) {
            names += ", ";
         }

         names += plan.names;
      }

      if (steady->last_temporal()) {
         steady_status_text = "Smoothing " + names + " in the image and over time";
      } else if (cameraState.valid) {
         steady_status_text = "Smoothing " + names
            + " in the image; over time from the next frame";
      } else {
         steady_status_text = "Smoothing " + names + " in the image; the camera is not known";
      }
   }

   if (steadySmoothing && steadyAnyFinished) {
      steady_last_serial = steady_serial;
      steady_history_active = true;
   } else if (steady != nullptr && steady_history_active) {
      steady->reset();
      steady_history_active = false;
      steady_last_serial = 0;
   }

   // Runs past this frame's plan are stale (a preset change, steady off, a
   // stage switch). Their textures are the expensive part; drop them now.
   if (steady != nullptr) {
      steady->trim(steadySmoothing ? static_cast<uint32_t>(steady_runs.size()) : 0u);
   }

   if (sceneConverted) {
      // The last technique may still have color_copy bound as a shader resource
      // and color bound as its target; release both before copying between them.
      release_pass_bindings();
      context->OMSetRenderTargets(0, nullptr, nullptr);
      ensure_backbuffer_copy();
      draw_scene_colour(scene_decode_pixel_shader.Get(), color_srv.Get(), scene_original_srv.Get());
   }

   frames_rendered.fetch_add(1, std::memory_order_relaxed);
}

MSEffectRuntime::Impl::TexturePtr MSEffectRuntime::Impl::find_texture(Effect &effect,
                                                                     const std::string &unique_name) {
   auto found = effect.textures.find(unique_name);

   return found == effect.textures.end() ? nullptr : found->second;
}

MSEffectRuntime::Impl::Texture::SemanticKind MSEffectRuntime::Impl::classify_semantic(const std::string &semantic) {
   if (semantic.empty()) {
      return Texture::SemanticKind::none;
   }

   const std::string kind = lower(semantic);

   if (kind == "color" || kind == "backbuffer") {
      return Texture::SemanticKind::color;
   }

   if (kind == "depth") {
      return Texture::SemanticKind::depth;
   }

   if (kind == "motion" || kind == "motionvectors" || kind == "motion_vectors"
       || kind == "motionvector") {
      return Texture::SemanticKind::motion;
   }

   if (kind == "raytrace") {
      return Texture::SemanticKind::raytrace;
   }

   if (kind == "raytrace_gi" || kind == "raytracegi") {
      return Texture::SemanticKind::raytrace_gi;
   }

   return Texture::SemanticKind::other;
}

ID3D11ShaderResourceView *MSEffectRuntime::Impl::ensure_empty_raytrace_srv() {
   if (empty_raytrace_srv != nullptr) {
      return empty_raytrace_srv.Get();
   }
   if (device == nullptr) {
      return nullptr;
   }
   D3D11_TEXTURE2D_DESC desc{};
   desc.Width = 1;
   desc.Height = 1;
   desc.MipLevels = 1;
   desc.ArraySize = 1;
   desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   desc.SampleDesc.Count = 1;
   desc.Usage = D3D11_USAGE_IMMUTABLE;
   desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
   const uint32_t zero = 0u;
   D3D11_SUBRESOURCE_DATA init{};
   init.pSysMem = &zero;
   init.SysMemPitch = sizeof(zero);
   if (SUCCEEDED(device->CreateTexture2D(&desc, &init, empty_raytrace_tex.ReleaseAndGetAddressOf()))) {
      (void)device->CreateShaderResourceView(empty_raytrace_tex.Get(), nullptr,
                                             empty_raytrace_srv.ReleaseAndGetAddressOf());
   }
   return empty_raytrace_srv.Get();
}

ID3D11ShaderResourceView *MSEffectRuntime::Impl::ensure_empty_raytrace_gi_srv() {
   if (empty_raytrace_gi_srv != nullptr) {
      return empty_raytrace_gi_srv.Get();
   }
   if (device == nullptr) {
      return nullptr;
   }
   D3D11_TEXTURE2D_DESC desc{};
   desc.Width = 1;
   desc.Height = 1;
   desc.MipLevels = 1;
   desc.ArraySize = 1;
   desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   desc.SampleDesc.Count = 1;
   desc.Usage = D3D11_USAGE_IMMUTABLE;
   desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
   // Neutral fallback: zero GI bounce (RGB=0), unoccluded AO (A=255 -> 1.0).
   const uint32_t neutral = 0xFF000000u;
   D3D11_SUBRESOURCE_DATA init{};
   init.pSysMem = &neutral;
   init.SysMemPitch = sizeof(neutral);
   if (SUCCEEDED(device->CreateTexture2D(&desc, &init, empty_raytrace_gi_tex.ReleaseAndGetAddressOf()))) {
      (void)device->CreateShaderResourceView(empty_raytrace_gi_tex.Get(), nullptr,
                                             empty_raytrace_gi_srv.ReleaseAndGetAddressOf());
   }
   return empty_raytrace_gi_srv.Get();
}

ID3D11ShaderResourceView *MSEffectRuntime::Impl::resolve_texture(Effect &effect,
                                                                 const std::string &unique_name,
                                                                 bool srgb) {
   TexturePtr texture = find_texture(effect, unique_name);

   if (texture == nullptr) {
      return nullptr;
   }

   switch (texture->semantic_kind) {
      case Texture::SemanticKind::color:
         if (srgb && color_srv_srgb != nullptr) {
            return color_srv_srgb.Get();
         }

         return color_srv.Get();
      case Texture::SemanticKind::depth:
         return effect.frame_depth;
      case Texture::SemanticKind::motion:
         return motion_srv.Get();
      case Texture::SemanticKind::raytrace:
         return raytrace_srv != nullptr ? raytrace_srv.Get() : ensure_empty_raytrace_srv();
      case Texture::SemanticKind::raytrace_gi:
         return raytrace_gi_srv != nullptr ? raytrace_gi_srv.Get() : ensure_empty_raytrace_gi_srv();
      case Texture::SemanticKind::other:
         return nullptr;
      case Texture::SemanticKind::none:
      default:
         break;
   }

   if (srgb && texture->srv_srgb != nullptr) {
      return texture->srv_srgb.Get();
   }

   return texture->srv.Get();
}

fs::path MSEffectRuntime::Impl::find_texture_file(
   const std::string &name,
   const std::vector<fs::path> &texture_search_paths,
   const std::unordered_map<std::string, fs::path> &texture_file_index) const {
   if (name.empty()) {
      return {};
   }

   std::string normalized = name;
   std::replace(normalized.begin(), normalized.end(), '\\', '/');

   fs::path relative = fs::u8path(normalized);
   std::error_code code;

   for (const fs::path &root : texture_search_paths) {
      fs::path direct = root / relative;

      if (fs::is_regular_file(direct, code)) {
         return direct;
      }
   }

   const std::string key = lower(relative.filename().u8string());
   auto indexed = texture_file_index.find(key);
   if (indexed != texture_file_index.end()) {
      return indexed->second;
   }

   return {};
}

MSEffectRuntime::Impl::TexturePtr MSEffectRuntime::Impl::create_texture(
   const reshadefx::texture &info, std::string &out_errors,
   const std::vector<fs::path> &texture_search_paths,
   const std::unordered_map<std::string, fs::path> &texture_file_index,
   std::vector<PendingTextureUpload> &deferred_uploads) {
   TexturePtr texture = std::make_shared<Texture>();

   texture->unique_name = info.unique_name;
   texture->semantic = info.semantic;
   texture->semantic_kind = classify_semantic(texture->semantic);
   texture->source = annotation_string(info.annotations, "source");
   texture->render_target = info.render_target;
   texture->storage = info.storage_access;
   texture->width = std::max<uint32_t>(info.width, 1);
   texture->height = std::max<uint32_t>(info.height, 1);
   texture->depth = std::max<uint32_t>(info.depth, 1);
   texture->levels = std::max<uint32_t>(info.levels, 1);

   if (!texture->semantic.empty()) {
      return texture;
   }

   texture->format = dxgi_format(info.format);

   std::vector<uint8_t> pixels;
   bool has_source = !texture->source.empty();

   if (has_source) {
      fs::path file = find_texture_file(texture->source, texture_search_paths, texture_file_index);

      if (file.empty()) {
         out_errors += "texture '" + texture->source + "' was not found; the effect samples black\n";
         has_source = false;
      } else {
         int image_width = 0;
         int image_height = 0;
         std::string image_errors;

         if (!ms_load_image_rgba8(file, image_width, image_height, pixels, &image_errors)) {
            out_errors += image_errors + "; the effect samples black\n";
            has_source = false;
         } else {
            texture->width = std::max<uint32_t>(static_cast<uint32_t>(image_width), 1);
            texture->height = std::max<uint32_t>(static_cast<uint32_t>(image_height), 1);
            // Source images are RGBA8 and sample as float4 whatever precision
            // the declaration asks for; a float texture would only change how
            // the same eight bits reach the shader.
            texture->format = DXGI_FORMAT_R8G8B8A8_UNORM;
            texture->levels = 1;
         }
      }
   }

   UINT format_support = 0;
   device->CheckFormatSupport(texture->format, &format_support);

   if (texture->render_target) {
      // ReShade only creates a mip chain for a render target when the effect
      // asked for more than one level; a plain RT is one level and costs no
      // GenerateMips work. Explicit levels need the autogen flag to be filled.
      texture->mip_autogen = info.levels > 1 && (format_support & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN) != 0;
      texture->levels = info.levels > 1 ? info.levels : 1;
   }

   UINT bind_flags = D3D11_BIND_SHADER_RESOURCE;

   if (texture->render_target) {
      bind_flags |= D3D11_BIND_RENDER_TARGET;
   }

   if (texture->storage) {
      bind_flags |= D3D11_BIND_UNORDERED_ACCESS;
   }

   const DXGI_FORMAT resource_format = resource_format_for_views(texture->format);

   // D3D11 takes one initial-data entry per subresource. A source image is one
   // slice of pixels, so a mipmapped or 3D texture is created empty and mip 0 /
   // slice 0 is uploaded afterwards instead of letting the runtime read past a
   // single stack entry.
   const bool one_subresource = texture->levels <= 1
      && (info.type != reshadefx::texture_type::texture_3d || texture->depth <= 1);
   const bool upload_source = has_source && one_subresource;

   bool needs_deferred_upload = false;
   UINT deferred_row_pitch = 0;
   UINT deferred_slice_pitch = 0;

   if (info.type == reshadefx::texture_type::texture_1d && !texture->render_target) {
      D3D11_TEXTURE1D_DESC desc = {};
      desc.Width = texture->width;
      desc.MipLevels = texture->levels;
      desc.ArraySize = 1;
      desc.Format = resource_format;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = bind_flags;
      desc.MiscFlags = texture->mip_autogen ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;

      D3D11_SUBRESOURCE_DATA data = {};
      data.pSysMem = upload_source ? pixels.data() : nullptr;
      data.SysMemPitch = texture->width * 4;

      ComPtr<ID3D11Texture1D> resource;
      HRESULT result = device->CreateTexture1D(&desc, upload_source ? &data : nullptr,
                                                resource.ReleaseAndGetAddressOf());

      if (FAILED(result)) {
         out_errors += "could not create texture '" + info.unique_name + "'\n";

         return nullptr;
      }

      if (has_source && !one_subresource) {
         needs_deferred_upload = true;
         deferred_row_pitch = texture->width * 4;
         deferred_slice_pitch = 0;
      }

      texture->resource = resource;
      texture->is_2d = false;
      texture->depth = 1;
   } else if (info.type == reshadefx::texture_type::texture_3d) {
      D3D11_TEXTURE3D_DESC desc = {};
      desc.Width = texture->width;
      desc.Height = texture->height;
      desc.Depth = texture->depth;
      desc.MipLevels = texture->levels;
      desc.Format = resource_format;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = bind_flags;
      desc.MiscFlags = texture->mip_autogen ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;

      D3D11_SUBRESOURCE_DATA data = {};
      data.pSysMem = upload_source ? pixels.data() : nullptr;
      data.SysMemPitch = texture->width * 4;
      data.SysMemSlicePitch = texture->width * texture->height * 4;

      ComPtr<ID3D11Texture3D> resource;
      HRESULT result = device->CreateTexture3D(&desc, upload_source ? &data : nullptr,
                                                resource.ReleaseAndGetAddressOf());

      if (FAILED(result)) {
         out_errors += "could not create texture '" + info.unique_name + "'\n";

         return nullptr;
      }

      if (has_source && !one_subresource) {
         needs_deferred_upload = true;
         deferred_row_pitch = texture->width * 4;
         deferred_slice_pitch = texture->width * texture->height * 4;
      }

      texture->resource = resource;
      texture->is_2d = false;
   } else {
      D3D11_TEXTURE2D_DESC desc = {};
      desc.Width = texture->width;
      desc.Height = texture->height;
      desc.MipLevels = texture->levels;
      desc.ArraySize = 1;
      desc.Format = resource_format;
      desc.SampleDesc.Count = 1;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = bind_flags;
      desc.MiscFlags = texture->mip_autogen ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;

      D3D11_SUBRESOURCE_DATA data = {};
      data.pSysMem = upload_source ? pixels.data() : nullptr;
      data.SysMemPitch = texture->width * 4;

      ComPtr<ID3D11Texture2D> resource;
      HRESULT result = device->CreateTexture2D(&desc, upload_source ? &data : nullptr,
                                                resource.ReleaseAndGetAddressOf());

      if (FAILED(result)) {
         out_errors += "could not create texture '" + info.unique_name + "'\n";

         return nullptr;
      }

      if (has_source && !one_subresource) {
         needs_deferred_upload = true;
         deferred_row_pitch = texture->width * 4;
         deferred_slice_pitch = 0;
      }

      texture->resource = resource;
   }

   D3D11_SHADER_RESOURCE_VIEW_DESC srv = {};
   srv.Format = texture->format;
   srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;

   if (info.type == reshadefx::texture_type::texture_1d && !texture->is_2d) {
      srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1D;
      srv.Texture1D.MostDetailedMip = 0;
      srv.Texture1D.MipLevels = texture->levels == 0 ? static_cast<UINT>(-1) : texture->levels;
   } else if (info.type == reshadefx::texture_type::texture_3d) {
      srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
      srv.Texture3D.MostDetailedMip = 0;
      srv.Texture3D.MipLevels = texture->levels == 0 ? static_cast<UINT>(-1) : texture->levels;
   } else {
      srv.Texture2D.MostDetailedMip = 0;
      srv.Texture2D.MipLevels = texture->levels == 0 ? static_cast<UINT>(-1) : texture->levels;
   }

   HRESULT result = device->CreateShaderResourceView(texture->resource.Get(), &srv,
                                                      texture->srv.ReleaseAndGetAddressOf());

   if (FAILED(result)) {
      out_errors += "could not create a view for texture '" + info.unique_name + "'\n";

      return nullptr;
   }

   if (needs_deferred_upload) {
      PendingTextureUpload upload;
      upload.resource = texture->resource;
      if (texture->mip_autogen) {
         upload.mip_srv = texture->srv;
      }
      upload.pixels = std::move(pixels);
      upload.row_pitch = deferred_row_pitch;
      upload.slice_pitch = deferred_slice_pitch;
      deferred_uploads.push_back(std::move(upload));
   }

   texture->srv_srgb = texture->srv;
   const DXGI_FORMAT srgb = srgb_format(texture->format);

   if (srgb != texture->format && !texture->storage) {
      D3D11_SHADER_RESOURCE_VIEW_DESC srgb_desc = srv;
      srgb_desc.Format = srgb;
      ComPtr<ID3D11ShaderResourceView> srgb_view;

      if (SUCCEEDED(device->CreateShaderResourceView(texture->resource.Get(), &srgb_desc,
                                                     srgb_view.GetAddressOf()))
          && srgb_view != nullptr) {
         texture->srv_srgb = srgb_view;
      }
   }

   if (texture->render_target && texture->is_2d) {
      D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
      rtv_desc.Format = texture->format;
      rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
      rtv_desc.Texture2D.MipSlice = 0;
      result = device->CreateRenderTargetView(texture->resource.Get(), &rtv_desc,
                                               texture->rtv.ReleaseAndGetAddressOf());

      if (FAILED(result)) {
         out_errors += "texture '" + info.unique_name + "' cannot be a render target\n";

         return nullptr;
      }

      texture->rtv_srgb = texture->rtv;

      if (srgb != texture->format && !texture->storage) {
         D3D11_RENDER_TARGET_VIEW_DESC srgb_desc = {};
         srgb_desc.Format = srgb;
         srgb_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
         srgb_desc.Texture2D.MipSlice = 0;
         ComPtr<ID3D11RenderTargetView> srgb_view;

         if (SUCCEEDED(device->CreateRenderTargetView(texture->resource.Get(), &srgb_desc,
                                                      srgb_view.GetAddressOf()))
             && srgb_view != nullptr) {
            texture->rtv_srgb = srgb_view;
         }
      }
   }

   if (texture->storage && texture->is_2d) {
      D3D11_UNORDERED_ACCESS_VIEW_DESC uav = {};
      uav.Format = texture->format;
      uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
      uav.Texture2D.MipSlice = 0;

      device->CreateUnorderedAccessView(texture->resource.Get(), &uav,
                                        texture->uav.ReleaseAndGetAddressOf());
   }

   return texture;
}

ComPtr<ID3D11SamplerState> MSEffectRuntime::Impl::create_sampler(const reshadefx::sampler &info,
                                                                  std::string &out_errors) {
   D3D11_SAMPLER_DESC desc = {};
   desc.Filter = dxgi_filter(info.filter);
   desc.AddressU = dxgi_address(info.address_u);
   desc.AddressV = dxgi_address(info.address_v);
   desc.AddressW = dxgi_address(info.address_w);
   desc.MipLODBias = info.lod_bias;
   desc.MaxAnisotropy = info.filter == reshadefx::filter_mode::anisotropic ? 16 : 1;
   desc.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
   desc.BorderColor[0] = 0.0f;
   desc.BorderColor[1] = 0.0f;
   desc.BorderColor[2] = 0.0f;
   desc.BorderColor[3] = 0.0f;
   desc.MinLOD = std::max(info.min_lod, 0.0f);
   desc.MaxLOD = std::min(std::max(info.max_lod, desc.MinLOD), D3D11_FLOAT32_MAX);

   ComPtr<ID3D11SamplerState> sampler;
   HRESULT result = device->CreateSamplerState(&desc, sampler.ReleaseAndGetAddressOf());

   if (FAILED(result)) {
      out_errors += "could not create sampler '" + info.unique_name + "'\n";

      return nullptr;
   }

   return sampler;
}

bool MSEffectRuntime::Impl::build_effect(Effect &effect,
                                         const std::map<std::string, TexturePtr> &texture_pool,
                                         const MSEffectRuntimeSettings &compile_settings) {
   const reshadefx::effect_module &module = effect.compiled.module;
   std::string &build_errors = effect.errors;

   for (const reshadefx::texture &info : module.textures) {
      auto found = texture_pool.find(info.unique_name);

      if (found == texture_pool.end() || found->second == nullptr) {
         continue;
      }

      if (found->second->semantic != info.semantic) {
         build_errors += "texture '" + info.unique_name
            + "': another effect defines the same texture with a different semantic\n";
         continue;
      }

      effect.textures.emplace(info.unique_name, found->second);
   }

   for (const reshadefx::sampler &info : module.samplers) {
      ComPtr<ID3D11SamplerState> sampler = create_sampler(info, build_errors);

      if (sampler != nullptr) {
         effect.samplers.emplace(info.unique_name, sampler);
      }
   }

   std::unordered_map<std::string, ShaderStageUsage> vs_usage;
   std::unordered_map<std::string, ShaderStageUsage> ps_usage;
   std::unordered_map<std::string, ShaderStageUsage> cs_usage;

   for (const std::pair<std::string, MSEffectEntryPoint> &entry : effect.compiled.entry_points) {
      const MSEffectEntryPoint &shader = entry.second;

      if (shader.bytecode.empty()) {
         continue;
      }

      if (shader.type == reshadefx::shader_type::vertex) {
         ComPtr<ID3D11VertexShader> object;
         HRESULT result = device->CreateVertexShader(shader.bytecode.data(), shader.bytecode.size(), nullptr,
                                                      object.ReleaseAndGetAddressOf());

         if (SUCCEEDED(result)) {
            effect.vertex_shaders.emplace(entry.first, object);
            vs_usage.emplace(entry.first, reflect_shader_usage(shader.bytecode));
         } else {
            build_errors += "could not create vertex shader '" + entry.first + "'\n";
         }
      } else if (shader.type == reshadefx::shader_type::pixel) {
         ComPtr<ID3D11PixelShader> object;
         HRESULT result = device->CreatePixelShader(shader.bytecode.data(), shader.bytecode.size(), nullptr,
                                                     object.ReleaseAndGetAddressOf());

         if (SUCCEEDED(result)) {
            effect.pixel_shaders.emplace(entry.first, object);
            ps_usage.emplace(entry.first, reflect_shader_usage(shader.bytecode));
         } else {
            build_errors += "could not create pixel shader '" + entry.first + "'\n";
         }
      } else if (shader.type == reshadefx::shader_type::compute) {
         ComPtr<ID3D11ComputeShader> object;
         HRESULT result = device->CreateComputeShader(shader.bytecode.data(), shader.bytecode.size(), nullptr,
                                                       object.ReleaseAndGetAddressOf());

         if (SUCCEEDED(result)) {
            effect.compute_shaders.emplace(entry.first, object);
            cs_usage.emplace(entry.first, reflect_shader_usage(shader.bytecode));
         } else {
            build_errors += "could not create compute shader '" + entry.first + "'\n";
         }
      }
   }

   // D3D11 shader objects now own the compiled shaders; release DXBC bytecode
   // and assembly strings immediately to reclaim tens of MB of process RAM.
   effect.compiled.entry_points.clear();
   std::unordered_map<std::string, MSEffectEntryPoint>().swap(effect.compiled.entry_points);

   effect.uniform_data.assign((module.total_uniform_size + 15u) & ~15u, 0);
   effect.constants_dirty = true;
   effect.last_patched_camera = false;
   effect.special_uniform_indices.clear();
   effect.fov_uniform_indices.clear();
   effect.world_up_uniform_indices.clear();

   for (const reshadefx::uniform &info : module.uniforms) {
      Uniform uniform;
      uniform.info = info;
      uniform.special = special_from_annotations(info.annotations);
      const size_t uniform_index = effect.uniforms.size();
      if (uniform.special != Special::none && uniform.special != Special::unknown) {
         effect.special_uniform_indices.push_back(uniform_index);
         if (uniform.special == Special::random) {
            const std::int64_t minimum = annotation_int(info.annotations, "min", 0);
            const std::int64_t maximum = annotation_int(info.annotations, "max", RAND_MAX);
            uniform.random_low = std::min(minimum, maximum);
            uniform.random_span = std::max<std::int64_t>(1, std::max(minimum, maximum) - uniform.random_low + 1);
         } else if (uniform.special == Special::ping_pong) {
            uniform.pp_min = annotation_float(info.annotations, "min", 0.0f);
            uniform.pp_max = annotation_float(info.annotations, "max", 1.0f);
            uniform.pp_step = annotation_float(info.annotations, "step", 1.0f);
            uniform.pp_smoothing = annotation_float(info.annotations, "smoothing", 0.0f);
         }
      }
      // Only a float scalar with the exact name is a vertical FOV in degrees:
      // names like fov or GI_FOV are fractions or horizontal angles.
      if (info.type.is_scalar() && info.type.is_floating_point() && info.type.array_length == 0
          && (info.name == "SSR_FIELD_OF_VIEW" || info.name == "VERTICAL_FOV")) {
         uniform.field_of_view = true;
         effect.has_field_of_view = true;
         for (const reshadefx::annotation &annotation : info.annotations) {
            if (annotation.name == "ui_min") {
               uniform.fov_min = annotation.type.is_floating_point()
                  ? annotation.value.as_float[0] : static_cast<float>(annotation.value.as_int[0]);
            } else if (annotation.name == "ui_max") {
               uniform.fov_max = annotation.type.is_floating_point()
                  ? annotation.value.as_float[0] : static_cast<float>(annotation.value.as_int[0]);
            }
         }
         effect.fov_uniform_indices.push_back(uniform_index);
      }
      if (info.type.is_floating_point() && info.type.rows >= 3 && info.type.cols == 1
          && info.type.array_length == 0 && info.name == "SSR_WORLD_UP") {
         uniform.world_up = true;
         effect.has_world_up = true;
         effect.world_up_uniform_indices.push_back(uniform_index);
      }
      effect.uniforms.push_back(std::move(uniform));
   }

   resolve_depth_decoding(effect, compile_settings);

   write_defaults(effect);

   if (!effect.uniform_data.empty()) {
      D3D11_BUFFER_DESC desc = {};
      desc.ByteWidth = static_cast<UINT>(effect.uniform_data.size());
      desc.Usage = D3D11_USAGE_DYNAMIC;
      desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

      HRESULT result = device->CreateBuffer(&desc, nullptr, effect.constants.ReleaseAndGetAddressOf());

      if (FAILED(result)) {
         build_errors += "could not create the constant buffer\n";
      }
   }

   for (const reshadefx::storage &info : module.storages) {
      TexturePtr texture = find_texture(effect, info.texture_name);

      if (texture == nullptr || texture->resource == nullptr) {
         effect.storage_views.push_back(nullptr);
         continue;
      }

      D3D11_UNORDERED_ACCESS_VIEW_DESC desc = {};
      desc.Format = texture->format;
      desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
      desc.Texture2D.MipSlice = static_cast<UINT>(info.level);

      ComPtr<ID3D11UnorderedAccessView> view;
      HRESULT result = device->CreateUnorderedAccessView(texture->resource.Get(), &desc,
                                                          view.ReleaseAndGetAddressOf());

      if (FAILED(result)) {
         build_errors += "could not create a storage view for '" + info.texture_name + "'\n";
      }

      effect.storage_views.push_back(view);
   }

   for (const reshadefx::technique &info : module.techniques) {
      Technique technique;
      technique.name = info.name;

      for (const reshadefx::pass &pass_info : info.passes) {
         Pass pass;
         pass.compute = !pass_info.cs_entry_point.empty();

         if (pass.compute) {
            auto found = effect.compute_shaders.find(pass_info.cs_entry_point);

            if (found == effect.compute_shaders.end()) {
               build_errors += "technique '" + info.name + "' has no compute shader '" + pass_info.cs_entry_point + "'\n";
               continue;
            }

            pass.compute_shader = found->second;
            auto cu = cs_usage.find(pass_info.cs_entry_point);
            if (cu != cs_usage.end()) {
               pass.cs_uses_cb = cu->second.uses_cb;
               pass.cs_uses_srvs = cu->second.uses_srvs;
               pass.cs_uses_samplers = cu->second.uses_samplers;
            }
            pass.viewport_width = pass_info.viewport_width;
            pass.viewport_height = pass_info.viewport_height;
            pass.dispatch_z = pass_info.viewport_dispatch_z == 0 ? 1 : pass_info.viewport_dispatch_z;
         } else {
            auto vertex = effect.vertex_shaders.find(pass_info.vs_entry_point);
            auto pixel = effect.pixel_shaders.find(pass_info.ps_entry_point);

            if (vertex == effect.vertex_shaders.end() || pixel == effect.pixel_shaders.end()) {
               build_errors += "technique '" + info.name + "' is missing a shader\n";
               continue;
            }

            pass.vertex_shader = vertex->second;
            pass.pixel_shader = pixel->second;
            auto vu = vs_usage.find(pass_info.vs_entry_point);
            if (vu != vs_usage.end()) {
               pass.vs_uses_cb = vu->second.uses_cb;
               pass.vs_uses_srvs = vu->second.uses_srvs;
               pass.vs_uses_samplers = vu->second.uses_samplers;
            }
            auto pu = ps_usage.find(pass_info.ps_entry_point);
            if (pu != ps_usage.end()) {
               pass.ps_uses_cb = pu->second.uses_cb;
               pass.ps_uses_srvs = pu->second.uses_srvs;
               pass.ps_uses_samplers = pu->second.uses_samplers;
            }
            pass.topology = dxgi_topology(pass_info.topology);
            pass.vertices = pass_info.num_vertices == 0 ? 3 : pass_info.num_vertices;
            // ReShade forces a back-buffer pass to the full frame and uses the
            // parser's target dimensions for named render targets.
            pass.viewport_width = pass_info.render_target_names[0].empty() ? 0 : pass_info.viewport_width;
            pass.viewport_height = pass_info.render_target_names[0].empty() ? 0 : pass_info.viewport_height;

            D3D11_BLEND_DESC blend = {};
            blend.AlphaToCoverageEnable = FALSE;
            blend.IndependentBlendEnable = TRUE;

            for (size_t index = 0; index < 8; index++) {
               blend.RenderTarget[index].BlendEnable = pass_info.blend_enable[index] ? TRUE : FALSE;
               blend.RenderTarget[index].SrcBlend = dxgi_blend(pass_info.source_color_blend_factor[index]);
               blend.RenderTarget[index].DestBlend = dxgi_blend(pass_info.dest_color_blend_factor[index]);
               blend.RenderTarget[index].BlendOp = dxgi_blend_op(pass_info.color_blend_op[index]);
               blend.RenderTarget[index].SrcBlendAlpha = dxgi_blend(pass_info.source_alpha_blend_factor[index]);
               blend.RenderTarget[index].DestBlendAlpha = dxgi_blend(pass_info.dest_alpha_blend_factor[index]);
               blend.RenderTarget[index].BlendOpAlpha = dxgi_blend_op(pass_info.alpha_blend_op[index]);
               blend.RenderTarget[index].RenderTargetWriteMask = pass_info.render_target_write_mask[index];
            }

            HRESULT result = device->CreateBlendState(&blend, pass.blend_state.ReleaseAndGetAddressOf());

            if (FAILED(result)) {
               build_errors += "could not create blend state for '" + info.name + "'\n";
            }

            if (pass_info.stencil_enable) {
               D3D11_DEPTH_STENCIL_DESC depth_stencil = {};
               depth_stencil.DepthEnable = FALSE;
               depth_stencil.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
               depth_stencil.DepthFunc = D3D11_COMPARISON_ALWAYS;
               depth_stencil.StencilEnable = TRUE;
               depth_stencil.StencilReadMask = pass_info.stencil_read_mask;
               depth_stencil.StencilWriteMask = pass_info.stencil_write_mask;

               D3D11_DEPTH_STENCILOP_DESC front = {};
               front.StencilFailOp = dxgi_stencil_op(pass_info.stencil_fail_op);
               front.StencilDepthFailOp = dxgi_stencil_op(pass_info.stencil_depth_fail_op);
               front.StencilPassOp = dxgi_stencil_op(pass_info.stencil_pass_op);
               front.StencilFunc = dxgi_compare(pass_info.stencil_comparison_func);

               depth_stencil.FrontFace = front;
               depth_stencil.BackFace = front;

               result = device->CreateDepthStencilState(&depth_stencil,
                                                        pass.depth_stencil_state.ReleaseAndGetAddressOf());

               if (SUCCEEDED(result)) {
                  pass.uses_stencil = true;
                  pass.stencil_reference = pass_info.stencil_reference_value;
               } else {
                  build_errors += "could not create stencil state for '" + info.name + "'\n";
               }
            }
         }

         for (const std::string &target : pass_info.render_target_names) {
            if (target.empty()) {
               break;
            }

            pass.targets.push_back(target);
         }

         for (const reshadefx::texture_binding &binding : pass_info.texture_bindings) {
            pass.textures.push_back(TextureBinding{binding.entry_point_binding, binding.index, binding.srgb});
         }

         for (const reshadefx::sampler_binding &binding : pass_info.sampler_bindings) {
            pass.sampler_bindings.emplace_back(binding.entry_point_binding, binding.index);
         }

         for (const reshadefx::storage_binding &binding : pass_info.storage_bindings) {
            pass.storages.emplace_back(binding.entry_point_binding, binding.index);
         }

         pass.generate_mipmaps = pass_info.generate_mipmaps;
         pass.clear_targets = pass_info.clear_render_targets;
         pass.srgb_write_enable = pass_info.srgb_write_enable;

         // Pre-resolve render targets, SRVs, samplers, UAVs, and mip autogen once at build_effect().
         pass.targets_valid = true;
         pass.needs_mip_autogen = false;
         if (!pass.targets.empty()) {
            pass.resolved_targets.reserve(pass.targets.size());
            pass.resolved_rtvs.reserve(pass.targets.size());
            for (const std::string &target_name : pass.targets) {
               TexturePtr texture = find_texture(effect, target_name);
               if (texture == nullptr || texture->rtv == nullptr) {
                  pass.targets_valid = false;
                  break;
               }
               if (pass.resolved_targets.empty()) {
                  pass.first_target_width = texture->width;
                  pass.first_target_height = texture->height;
               }
               if (pass.generate_mipmaps && texture->mip_autogen && texture->srv != nullptr) {
                  pass.needs_mip_autogen = true;
               }
               pass.resolved_targets.push_back(texture.get());
               pass.resolved_rtvs.push_back(pass.srgb_write_enable && texture->rtv_srgb != nullptr
                  ? texture->rtv_srgb.Get() : texture->rtv.Get());
            }
         }

         pass.srv_count = 0;
         pass.reads_backbuffer = false;
         pass.resolved_textures.reserve(pass.textures.size());
         for (const TextureBinding &binding : pass.textures) {
            if (binding.index >= module.samplers.size()) {
               continue;
            }
            const reshadefx::sampler &samp_info = module.samplers[binding.index];
            TexturePtr tex = find_texture(effect, samp_info.texture_name);
            ResolvedTextureBinding rtb{};
            rtb.slot = binding.slot;
            rtb.srgb = binding.srgb;
            if (tex != nullptr) {
               rtb.semantic = tex->semantic_kind;
               if (rtb.semantic == Texture::SemanticKind::color) {
                  pass.reads_backbuffer = true;
               } else if (rtb.semantic == Texture::SemanticKind::depth) {
                  technique.semantic_mask |= kSemanticBitDepth;
               } else if (rtb.semantic == Texture::SemanticKind::motion) {
                  technique.semantic_mask |= kSemanticBitMotion;
               } else if (rtb.semantic == Texture::SemanticKind::raytrace) {
                  technique.semantic_mask |= kSemanticBitRayTrace;
               } else if (rtb.semantic == Texture::SemanticKind::raytrace_gi) {
                  technique.semantic_mask |= kSemanticBitRayTraceGi;
               } else if (rtb.semantic == Texture::SemanticKind::none) {
                  rtb.static_srv = (binding.srgb && tex->srv_srgb != nullptr)
                     ? tex->srv_srgb.Get() : tex->srv.Get();
               }
            }
            pass.srv_count = std::max(pass.srv_count, binding.slot + 1u);
            pass.resolved_textures.push_back(rtb);
         }

         for (const std::pair<uint32_t, size_t> &binding : pass.sampler_bindings) {
            if (binding.second >= module.samplers.size()) {
               continue;
            }
            const reshadefx::sampler &samp_info = module.samplers[binding.second];
            auto state = effect.samplers.find(samp_info.unique_name);
            if (state == effect.samplers.end()) {
               continue;
            }
            if (binding.first >= pass.resolved_samplers.size()) {
               pass.resolved_samplers.resize(binding.first + 1u, nullptr);
            }
            pass.resolved_samplers[binding.first] = state->second.Get();
         }

         for (const std::pair<uint32_t, size_t> &binding : pass.storages) {
            if (binding.second < module.storages.size()) {
               TexturePtr tex = find_texture(effect, module.storages[binding.second].texture_name);
               if (tex != nullptr && tex->semantic_kind == Texture::SemanticKind::depth) {
                  technique.semantic_mask |= kSemanticBitDepth;
               }
            }
            if (binding.second >= effect.storage_views.size()) {
               continue;
            }
            if (binding.first >= pass.resolved_uavs.size()) {
               pass.resolved_uavs.resize(binding.first + 1u, nullptr);
            }
            pass.resolved_uavs[binding.first] = effect.storage_views[binding.second].Get();
         }

         if (pass.uses_stencil) {
            technique.uses_stencil = true;
         }
         technique.passes.push_back(std::move(pass));
      }

      if (!technique.passes.empty()) {
         const std::string stem = effect_stem(effect.file);
         technique.steady_eligible = (named_as_noisy_depth_effect(stem)
               || named_as_noisy_depth_effect(technique.name))
            && !effect.depth_of_field
            && ((technique.semantic_mask & kSemanticBitDepth) != 0u);
         technique.steady_pattern = steady_noise_pattern(stem, technique.name);
         effect.techniques.push_back(std::move(technique));
      }
   }

   return !effect.techniques.empty();
}

bool MSEffectRuntime::Impl::ensure_frame_targets(ID3D11Texture2D *color, ID3D11Texture2D *depth) {
   if (color == nullptr) {
      return false;
   }

   D3D11_TEXTURE2D_DESC color_desc = {};
   color->GetDesc(&color_desc);

   DXGI_FORMAT color_view_format = typed_format(color_desc.Format);

   color_source = color;
   CachedBackbufferView *cached_view = nullptr;
   for (CachedBackbufferView &candidate : cached_backbuffer_views) {
      if (candidate.resource.Get() == color && candidate.view_format == color_view_format) {
         cached_view = &candidate;
         break;
      }
   }
   if (cached_view == nullptr) {
      CachedBackbufferView fresh;
      D3D11_RENDER_TARGET_VIEW_DESC rtv = {};
      rtv.Format = color_view_format;
      rtv.ViewDimension = color_desc.SampleDesc.Count > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMS
                                                         : D3D11_RTV_DIMENSION_TEXTURE2D;

      if (FAILED(device->CreateRenderTargetView(color, &rtv, fresh.rtv.GetAddressOf()))) {
         errors = "the presented texture cannot be a render target";
         backbuffer_rtv.Reset();
         backbuffer_rtv_srgb.Reset();
         return false;
      }

      // Pass.SRGBWriteEnable renders through the sRGB view, as ReShade does;
      // when the target has no sRGB variant the plain UNORM view is the right
      // (and only) fallback.
      fresh.srgb = fresh.rtv;
      const DXGI_FORMAT backbuffer_srgb = srgb_format(color_view_format);

      if (backbuffer_srgb != color_view_format) {
         rtv.Format = backbuffer_srgb;
         ComPtr<ID3D11RenderTargetView> srgb_view;

         if (SUCCEEDED(device->CreateRenderTargetView(color, &rtv, srgb_view.GetAddressOf()))
             && srgb_view != nullptr) {
            fresh.srgb = srgb_view;
         }
      }
      fresh.resource = color;
      fresh.view_format = color_view_format;
      // Replace the least recently inserted entry; the cache is tiny and only
      // has to cover the swap chain's back buffers and the post-FX ping-pong.
      cached_view = &cached_backbuffer_views[cached_backbuffer_next];
      cached_backbuffer_next = (cached_backbuffer_next + 1) % kCachedBackbufferViews;
      *cached_view = std::move(fresh);
   }
   backbuffer_rtv = cached_view->rtv;
   backbuffer_rtv_srgb = cached_view->srgb;

   // A flip-model swap chain alternates between a few textures, so the copy
   // and its view are keyed on the description, not on the pointer. Only the
   // render-target view has to follow the presented texture.
   if (color_copy == nullptr || color_srv == nullptr || color_copy_width != color_desc.Width
       || color_copy_height != color_desc.Height || color_copy_format != color_view_format) {
      color_copy.Reset();
      color_srv.Reset();
      color_srv_srgb.Reset();
      color_copy_rtv.Reset();

      D3D11_TEXTURE2D_DESC copy_desc = color_desc;
      copy_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
      copy_desc.Usage = D3D11_USAGE_DEFAULT;
      copy_desc.CPUAccessFlags = 0;
      copy_desc.MiscFlags = 0;
      copy_desc.SampleDesc.Count = 1;
      copy_desc.SampleDesc.Quality = 0;
      copy_desc.MipLevels = 1;
      copy_desc.ArraySize = 1;

      if (color_desc.SampleDesc.Count > 1) {
         copy_desc.Format = color_view_format;
      } else {
         copy_desc.Format = resource_format_for_views(color_view_format);
      }

      ComPtr<ID3D11Texture2D> copy;

      if (FAILED(device->CreateTexture2D(&copy_desc, nullptr, copy.ReleaseAndGetAddressOf()))) {
         copy_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
         if (FAILED(device->CreateTexture2D(&copy_desc, nullptr, copy.ReleaseAndGetAddressOf()))) {
            errors = "could not create the effect's copy of the presented texture";

            return false;
         }
      }

      if ((copy_desc.BindFlags & D3D11_BIND_RENDER_TARGET) != 0) {
         D3D11_RENDER_TARGET_VIEW_DESC copy_rtv = {};
         copy_rtv.Format = typed_format(copy_desc.Format);
         copy_rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
         (void)device->CreateRenderTargetView(copy.Get(), &copy_rtv, color_copy_rtv.ReleaseAndGetAddressOf());
      }

      D3D11_SHADER_RESOURCE_VIEW_DESC srv = {};
      srv.Format = typed_format(copy_desc.Format);
      srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      srv.Texture2D.MostDetailedMip = 0;
      srv.Texture2D.MipLevels = 1;

      if (FAILED(device->CreateShaderResourceView(copy.Get(), &srv, color_srv.ReleaseAndGetAddressOf()))) {
         errors = "could not read the effect's copy of the presented texture";

         return false;
      }

      color_srv_srgb = color_srv;
      const DXGI_FORMAT copy_view_format = typed_format(copy_desc.Format);
      const DXGI_FORMAT copy_srgb = srgb_format(copy_view_format);
      const bool castable_copy = copy_desc.Format != copy_view_format;

      if (copy_srgb != copy_view_format && castable_copy) {
         srv.Format = copy_srgb;
         ComPtr<ID3D11ShaderResourceView> srgb_view;

         if (SUCCEEDED(device->CreateShaderResourceView(copy.Get(), &srv, srgb_view.GetAddressOf()))
             && srgb_view != nullptr) {
            color_srv_srgb = srgb_view;
         }
      }

      color_copy = copy;
      color_copy_width = color_desc.Width;
      color_copy_height = color_desc.Height;
      color_copy_format = color_view_format;
   }

   // Defer the CopyResource/ResolveSubresource until a pass actually reads COLOR/BACKBUFFER
   // (or sceneConvert needs it), avoiding unnecessary 8+ MB GPU blits per frame.
   color_source_samples = color_desc.SampleDesc.Count;
   backbuffer_dirty = true;

   if (depth != depth_source.Get()) {
      depth_source = depth;
      depth_direct = false;
      depth_copy.Reset();
      depth_srv.Reset();

      if (depth == nullptr) {
         depth_copy_width = 0;
         depth_copy_height = 0;
         depth_copy_format = DXGI_FORMAT_UNKNOWN;
         raw_depth_width = 0;
         raw_depth_height = 0;
         raw_depth_format = DXGI_FORMAT_UNKNOWN;
      }
   }

   if (depth != nullptr) {
      D3D11_TEXTURE2D_DESC depth_desc = {};
      depth->GetDesc(&depth_desc);
      raw_depth_width = depth_desc.Width;
      raw_depth_height = depth_desc.Height;
      raw_depth_format = depth_desc.Format;

      if (depth_desc.SampleDesc.Count != 1) {
         depth_copy.Reset();
         depth_srv.Reset();
         depth_direct = false;
      } else {
         // The overlay's depth attachment is already a viewable R32_TYPELESS /
         // D32_FLOAT surface. Bind an SRV on it directly, the way ReShade's DEPTH
         // binding samples outputDepthSrv_ directly, instead of copying it every
         // frame into a second texture.
         const bool can_direct = depth_desc.Format == DXGI_FORMAT_R32_TYPELESS
            || depth_desc.Format == DXGI_FORMAT_D32_FLOAT;
         if (can_direct) {
            if (!depth_direct || depth_srv == nullptr) {
               depth_copy.Reset();
               D3D11_SHADER_RESOURCE_VIEW_DESC direct = {};
               direct.Format = DXGI_FORMAT_R32_FLOAT;
               direct.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
               direct.Texture2D.MostDetailedMip = 0;
               direct.Texture2D.MipLevels = 1;
               ComPtr<ID3D11ShaderResourceView> view;
               if (SUCCEEDED(device->CreateShaderResourceView(depth, &direct, view.GetAddressOf()))
                   && view != nullptr) {
                  depth_srv = view;
                  depth_direct = true;
               } else {
                  depth_srv.Reset();
                  depth_direct = false;
               }
            }
         } else {
            depth_direct = false;
         }

         if (!depth_direct) {
            bool copy_matches = depth_copy != nullptr && depth_srv != nullptr && depth_copy_width == depth_desc.Width
               && depth_copy_height == depth_desc.Height && depth_copy_format == depth_desc.Format;

            if (!copy_matches) {
               depth_copy.Reset();
               depth_srv.Reset();

               D3D11_TEXTURE2D_DESC copy_desc = depth_desc;
               copy_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
               copy_desc.Usage = D3D11_USAGE_DEFAULT;
               copy_desc.CPUAccessFlags = 0;
               copy_desc.MiscFlags = 0;
               copy_desc.MipLevels = 1;
               copy_desc.ArraySize = 1;

               // A depth SRV needs a typeless resource for the R24/R32 view, and
               // many games create their depth buffer in the typed format. The
               // copy is typeless so the view exists, and copying between the
               // typed source and typeless destination is the format-compatible
               // case Direct3D allows.
               switch (depth_desc.Format) {
                  case DXGI_FORMAT_D32_FLOAT:
                     copy_desc.Format = DXGI_FORMAT_R32_TYPELESS;
                     break;
                  case DXGI_FORMAT_D24_UNORM_S8_UINT:
                     copy_desc.Format = DXGI_FORMAT_R24G8_TYPELESS;
                     break;
                  case DXGI_FORMAT_D16_UNORM:
                     copy_desc.Format = DXGI_FORMAT_R16_TYPELESS;
                     break;
                  case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
                     copy_desc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
                     break;
                  default:
                     copy_desc.Format = depth_desc.Format;
                     break;
               }

               ComPtr<ID3D11Texture2D> copy;

               if (SUCCEEDED(device->CreateTexture2D(&copy_desc, nullptr, copy.ReleaseAndGetAddressOf()))) {
                  D3D11_SHADER_RESOURCE_VIEW_DESC srv = {};
                  srv.Format = depth_srv_format(depth_desc.Format);
                  srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                  srv.Texture2D.MostDetailedMip = 0;
                  srv.Texture2D.MipLevels = 1;

                  if (SUCCEEDED(device->CreateShaderResourceView(copy.Get(), &srv,
                                                                  depth_srv.ReleaseAndGetAddressOf()))) {
                     depth_copy = copy;
                     depth_copy_width = depth_desc.Width;
                     depth_copy_height = depth_desc.Height;
                     depth_copy_format = depth_desc.Format;
                  }
               }
            }
         }
      }
   }

   if (depth != nullptr && !depth_direct && depth_copy != nullptr) {
      context->CopyResource(depth_copy.Get(), depth);
   }

   if (any_stencil_pass && (stencil_texture == nullptr || stencil_width != color_desc.Width
                            || stencil_height != color_desc.Height)) {
      stencil_texture.Reset();
      stencil_view.Reset();

      D3D11_TEXTURE2D_DESC desc = {};
      desc.Width = color_desc.Width;
      desc.Height = color_desc.Height;
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
      desc.SampleDesc.Count = 1;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;

      if (SUCCEEDED(device->CreateTexture2D(&desc, nullptr, stencil_texture.ReleaseAndGetAddressOf()))) {
         device->CreateDepthStencilView(stencil_texture.Get(), nullptr, stencil_view.ReleaseAndGetAddressOf());
         stencil_width = color_desc.Width;
         stencil_height = color_desc.Height;
      }
   }

   return true;
}

void MSEffectRuntime::Impl::resolve_depth_decoding(Effect &effect,
                                                   const MSEffectRuntimeSettings &compile_settings) {
   DepthDecoding decoding;
   std::string problem;

   auto find_constant = [&effect](const std::string &name, float &value) {
      for (const std::pair<std::string, float> &constant : effect.compiled.depth_constants) {
         if (constant.first == name) {
            value = constant.second;
            return true;
         }
      }

      return false;
   };

   auto find_definition = [&compile_settings](const std::string &name, float &value) {
      for (const std::pair<std::string, std::string> &definition : compile_settings.definitions) {
         if (definition.first != name) {
            continue;
         }

         const char *text = definition.second.c_str();
         char *end = nullptr;
         const float parsed = std::strtof(text, &end);

         if (end != text && end != nullptr && *end == '\0' && std::isfinite(parsed)) {
            value = parsed;
            return true;
         }

         return false;
      }

      return false;
   };

   auto read = [&](const char *name, float fallback) {
      float value = 0.0f;

      if (find_constant(name, value) || find_definition(name, value)) {
         return value;
      }

      return fallback;
   };

   // A macro the effect consulted but its own preprocessor could not fold to a
   // number gives no depth at all, never a guessed curve.
   for (const std::string &name : effect.compiled.unresolved_depth_definitions) {
      if (problem.empty()) {
         problem = name + " did not resolve to a number";
      }
   }

   decoding.far_plane = read("RESHADE_DEPTH_LINEARIZATION_FAR_PLANE", 1000.0f);
   decoding.multiplier = read("RESHADE_DEPTH_MULTIPLIER", 1.0f);
   decoding.reversed = read("RESHADE_DEPTH_INPUT_IS_REVERSED", 1.0f);
   decoding.logarithmic = read("RESHADE_DEPTH_INPUT_IS_LOGARITHMIC", 0.0f);

   if (!std::isfinite(decoding.far_plane) || decoding.far_plane <= 1.0f) {
      if (problem.empty()) {
         problem = "RESHADE_DEPTH_LINEARIZATION_FAR_PLANE is " + format_float(decoding.far_plane)
            + ", not above 1";
      }
   }

   if (!std::isfinite(decoding.multiplier) || decoding.multiplier == 0.0f) {
      if (problem.empty()) {
         problem = "RESHADE_DEPTH_MULTIPLIER is zero";
      }
   }

   effect.depth_decoding = decoding;
   effect.depth_problem = problem;
   effect.depth_of_field = is_depth_of_field_effect(effect.file);

   // A declaration on the effect's depth texture beats the name and source
   // heuristics; either way, record why so a wrong choice is diagnosable.
   const DepthIntent intent = declared_depth_intent(effect.compiled.module);

   if (intent != DepthIntent::undeclared) {
      effect.linearizes_depth = intent == DepthIntent::linearizes;
      effect.keeps_raw_depth = intent == DepthIntent::raw;
      debug_log(effect.file + (effect.keeps_raw_depth
         ? " keeps raw depth (declared)" : " reads distance (declared)"));
   } else {
      effect.linearizes_depth = effect.compiled.source_linearizes_depth;
      effect.keeps_raw_depth = keeps_raw_depth_effect(effect.file);

      if (effect.keeps_raw_depth) {
         debug_log(effect.file + " keeps raw depth (name heuristic)");
      } else if (effect.linearizes_depth) {
         debug_log(effect.file + " reads distance (source scan)");
      }
   }
}

bool MSEffectRuntime::Impl::ensure_distance_pipeline() {
   if (distance_ready) {
      return true;
   }

   if (distance_attempted || device == nullptr || context == nullptr) {
      return false;
   }

   distance_attempted = true;

   // The exact inverse of the standard RESHADE_DEPTH_* decode chain: the value
   // written here is what the effect's own snippet turns back into a distance.
   static const char *const source = R"(
cbuffer DistanceConstants : register(b0)
{
    float near_clip;
    float far_clip;
    float far_plane;
    float multiplier;
    float reversed;
    float logarithmic;
    float2 padding;
};

Texture2D<float> raw_depth : register(t0);
SamplerState raw_sampler : register(s0);

struct VSOutput
{
    float4 position : SV_Position;
    float2 texcoord : TEXCOORD0;
};

VSOutput FullscreenVS(uint id : SV_VertexID)
{
    VSOutput output;
    output.texcoord = float2((id << 1) & 2, id & 2);
    output.position = float4(output.texcoord * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return output;
}

float4 EncodeDepthPS(VSOutput input) : SV_Target
{
    float roblox = raw_depth.Load(int3(int2(input.position.xy), 0));
    float distance_value = near_clip * far_clip / (near_clip + roblox * (far_clip - near_clip));
    float linear_depth = saturate(distance_value / far_plane);
    float value = linear_depth * far_plane / (1.0 + linear_depth * (far_plane - 1.0));
    value = reversed != 0.0 ? 1.0 - value : value;

    if (logarithmic != 0.0)
    {
        value = log(0.01 * value + 1.0) * (1.0 / log(1.01));
    }

    return float4(value / multiplier, 0.0, 0.0, 1.0);
}
)";

   const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
   ComPtr<ID3DBlob> vertex_blob;
   ComPtr<ID3DBlob> pixel_blob;
   ComPtr<ID3DBlob> error_blob;

   HRESULT result = D3DCompile(source, std::strlen(source), "prismfx_distance", nullptr, nullptr,
                              "FullscreenVS", "vs_5_0", flags, 0,
                              vertex_blob.GetAddressOf(), error_blob.GetAddressOf());

   if (FAILED(result) || vertex_blob == nullptr) {
      distance_problem = error_blob != nullptr
         ? std::string(static_cast<const char *>(error_blob->GetBufferPointer()), error_blob->GetBufferSize())
         : std::string("the distance vertex shader did not compile");
      return false;
   }

   error_blob.Reset();
   result = D3DCompile(source, std::strlen(source), "prismfx_distance", nullptr, nullptr,
                       "EncodeDepthPS", "ps_5_0", flags, 0,
                       pixel_blob.GetAddressOf(), error_blob.GetAddressOf());

   if (FAILED(result) || pixel_blob == nullptr) {
      distance_problem = error_blob != nullptr
         ? std::string(static_cast<const char *>(error_blob->GetBufferPointer()), error_blob->GetBufferSize())
         : std::string("the distance pixel shader did not compile");
      return false;
   }

   if (FAILED(device->CreateVertexShader(vertex_blob->GetBufferPointer(), vertex_blob->GetBufferSize(), nullptr,
                                         distance_vertex_shader.ReleaseAndGetAddressOf()))
       || FAILED(device->CreatePixelShader(pixel_blob->GetBufferPointer(), pixel_blob->GetBufferSize(), nullptr,
                                          distance_pixel_shader.ReleaseAndGetAddressOf()))) {
      distance_problem = "the distance shaders could not be created";
      return false;
   }

   D3D11_BUFFER_DESC buffer = {};
   buffer.ByteWidth = 32;  // 8 floats: six values and two of padding
   buffer.Usage = D3D11_USAGE_DYNAMIC;
   buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
   buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

   if (FAILED(device->CreateBuffer(&buffer, nullptr, distance_constants.ReleaseAndGetAddressOf()))) {
      distance_problem = "the distance constant buffer could not be created";
      return false;
   }

   D3D11_SAMPLER_DESC sampler = {};
   sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
   sampler.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
   sampler.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
   sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
   sampler.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
   sampler.MaxLOD = D3D11_FLOAT32_MAX;

   if (FAILED(device->CreateSamplerState(&sampler, distance_sampler.ReleaseAndGetAddressOf()))) {
      distance_problem = "the distance sampler could not be created";
      return false;
   }

   distance_ready = true;
   distance_problem.clear();

   return true;
}

void MSEffectRuntime::Impl::release_distance_resources() {
   for (EncodedDepth &entry : encoded_depth) {
      entry = EncodedDepth{};
   }

   encoded_width = 0;
   encoded_height = 0;
   encoded_source_format = DXGI_FORMAT_UNKNOWN;
   // A failed compile is retried the next time distance is needed instead of
   // staying dead for the session.
   distance_attempted = false;
}

// The under-UI scene arrives in the client's linear scene encoding while every
// effect is authored against the display-referred back buffer.  These shaders
// apply the same sRGB transfer the hardware would through an _SRGB view, which
// the 10-bit scene format does not have.  They are only used for the under-UI
// scene render: the over-UI paths never set the flag.
bool MSEffectRuntime::Impl::ensure_scene_colour_pipeline() {
   if (scene_colour_ready) return true;
   if (scene_colour_attempted) return false;

   scene_colour_attempted = true;

   constexpr char source[] = R"hlsl(
Texture2D<float4> gSource : register(t0);
Texture2D<float4> gOriginal : register(t1);

struct VSOutput
{
    float4 position : SV_Position;
};

VSOutput FullscreenVS(uint id : SV_VertexID)
{
    VSOutput output;
    output.position = float4((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0, 0.0, 1.0);
    return output;
}

float3 LinearToSrgb(float3 value)
{
    value = saturate(value);
    const float3 low = value * 12.92;
    const float3 high = 1.055 * pow(max(value, 1e-8), 1.0 / 2.4) - 0.055;
    return lerp(low, high, step(0.0031308, value));
}

// The scene target is pre-composite, so it sits below the final image by the
// game's exposure and tonemap.  This lift is the approximation of that gap; it
// only shapes what the chain sees and cancels exactly in DecodePS.
float3 Display(float3 linear)
{
    return LinearToSrgb(saturate(linear * 2.0));
}

float4 EncodePS(VSOutput input) : SV_Target
{
    const int2 coord = int2(input.position.xy);
    const float4 value = gSource.Load(int3(coord, 0));
    return float4(Display(value.rgb), value.a);
}

struct EncodeMrtOut
{
    float4 scene : SV_Target0;
    float4 copy  : SV_Target1;
};

EncodeMrtOut EncodeMrtPS(VSOutput input)
{
    const int2 coord = int2(input.position.xy);
    const float4 value = gSource.Load(int3(coord, 0));
    const float4 encoded = float4(Display(value.rgb), value.a);
    EncodeMrtOut o;
    o.scene = encoded;
    o.copy = encoded;
    return o;
}

float4 DecodePS(VSOutput input) : SV_Target
{
    const int2 coord = int2(input.position.xy);
    const float4 graded = gSource.Load(int3(coord, 0));
    const float4 original = gOriginal.Load(int3(coord, 0));
    // The chain ran in the display-referred encoding.  Carry its relative
    // change back onto the scene's own linear values instead of inverting the
    // transfer, so HDR range survives and the game's tonemap sees the same
    // picture the effect intended.
    const float3 displayed = Display(original.rgb);
    const float3 ratio = graded.rgb / max(displayed, 1e-4);
    return float4(saturate(original.rgb * min(ratio, 8.0)), original.a);
}
)hlsl";

   const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
   ComPtr<ID3DBlob> vertex_blob;
   ComPtr<ID3DBlob> encode_blob;
   ComPtr<ID3DBlob> encode_mrt_blob;
   ComPtr<ID3DBlob> decode_blob;
   ComPtr<ID3DBlob> error_blob;

   HRESULT result = D3DCompile(source, std::strlen(source), "prismfx_scene_colour",
                              nullptr, nullptr, "FullscreenVS", "vs_5_0", flags, 0,
                              vertex_blob.GetAddressOf(), error_blob.GetAddressOf());

   if (FAILED(result) || vertex_blob == nullptr) {
      return false;
   }

   error_blob.Reset();
   result = D3DCompile(source, std::strlen(source), "prismfx_scene_colour",
                       nullptr, nullptr, "EncodePS", "ps_5_0", flags, 0,
                       encode_blob.GetAddressOf(), error_blob.GetAddressOf());

   if (FAILED(result) || encode_blob == nullptr) {
      return false;
   }

   error_blob.Reset();
   (void)D3DCompile(source, std::strlen(source), "prismfx_scene_colour",
                    nullptr, nullptr, "EncodeMrtPS", "ps_5_0", flags, 0,
                    encode_mrt_blob.GetAddressOf(), error_blob.GetAddressOf());

   error_blob.Reset();
   result = D3DCompile(source, std::strlen(source), "prismfx_scene_colour",
                       nullptr, nullptr, "DecodePS", "ps_5_0", flags, 0,
                       decode_blob.GetAddressOf(), error_blob.GetAddressOf());

   if (FAILED(result) || decode_blob == nullptr) {
      return false;
   }

   if (FAILED(device->CreateVertexShader(vertex_blob->GetBufferPointer(),
                vertex_blob->GetBufferSize(), nullptr,
                scene_colour_vertex_shader.ReleaseAndGetAddressOf()))
       || FAILED(device->CreatePixelShader(encode_blob->GetBufferPointer(),
                encode_blob->GetBufferSize(), nullptr,
                scene_encode_pixel_shader.ReleaseAndGetAddressOf()))
       || FAILED(device->CreatePixelShader(decode_blob->GetBufferPointer(),
                decode_blob->GetBufferSize(), nullptr,
                scene_decode_pixel_shader.ReleaseAndGetAddressOf()))) {
      return false;
   }

   if (encode_mrt_blob != nullptr) {
      (void)device->CreatePixelShader(encode_mrt_blob->GetBufferPointer(),
         encode_mrt_blob->GetBufferSize(), nullptr,
         scene_encode_mrt_pixel_shader.ReleaseAndGetAddressOf());
   }

   scene_colour_ready = true;
   return true;
}

void MSEffectRuntime::Impl::draw_scene_colour(ID3D11PixelShader *pixel_shader,
                                              ID3D11ShaderResourceView *source_view,
                                              ID3D11ShaderResourceView *original_view,
                                              ID3D11RenderTargetView *second_target) {
   if (context == nullptr || pixel_shader == nullptr || source_view == nullptr
       || backbuffer_rtv == nullptr || rasterizer_state == nullptr
       || scene_colour_vertex_shader == nullptr) {
      return;
   }

   D3D11_TEXTURE2D_DESC desc = {};
   color_source->GetDesc(&desc);

   D3D11_VIEWPORT viewport = {};
   viewport.Width = static_cast<float>(desc.Width);
   viewport.Height = static_cast<float>(desc.Height);
   viewport.MaxDepth = 1.0f;

   ID3D11RenderTargetView *targets[2] = {backbuffer_rtv.Get(), second_target};
   ID3D11ShaderResourceView *views[2] = {source_view, original_view};
   context->OMSetRenderTargets(second_target != nullptr ? 2u : 1u, targets, nullptr);
   context->RSSetViewports(1, &viewport);
   context->RSSetState(rasterizer_state.Get());
   context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
   context->OMSetDepthStencilState(nullptr, 0);
   context->IASetInputLayout(nullptr);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context->GSSetShader(nullptr, nullptr, 0);
   context->HSSetShader(nullptr, nullptr, 0);
   context->DSSetShader(nullptr, nullptr, 0);
   if (has_compute_pass) {
      context->CSSetShader(nullptr, nullptr, 0);
   }
   context->VSSetShader(scene_colour_vertex_shader.Get(), nullptr, 0);
   context->PSSetShader(pixel_shader, nullptr, 0);
   context->PSSetShaderResources(0, original_view != nullptr ? 2u : 1u, views);
   context->Draw(3, 0);

   // Unbind before the caller copies from the same texture: a source still
   // bound as a render target has undefined copy content.
   context->OMSetRenderTargets(0, nullptr, nullptr);
   ID3D11ShaderResourceView *none[2] = {nullptr, nullptr};
   context->PSSetShaderResources(0, 2, none);
}

bool MSEffectRuntime::Impl::ensure_scene_original(ID3D11Texture2D *source) {
   if (device == nullptr || source == nullptr) return false;

   D3D11_TEXTURE2D_DESC desc = {};
   source->GetDesc(&desc);

   if (desc.SampleDesc.Count != 1) return false;

   if (scene_original != nullptr && scene_original_width == desc.Width
       && scene_original_height == desc.Height && scene_original_format == desc.Format) {
      return scene_original_srv != nullptr;
   }

   scene_original_srv.Reset();
   scene_original.Reset();
   scene_original_width = 0;
   scene_original_height = 0;
   scene_original_format = DXGI_FORMAT_UNKNOWN;

   D3D11_TEXTURE2D_DESC copy_desc = desc;
   copy_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
   copy_desc.Usage = D3D11_USAGE_DEFAULT;
   copy_desc.CPUAccessFlags = 0;
   copy_desc.MiscFlags = 0;
   copy_desc.MipLevels = 1;
   copy_desc.ArraySize = 1;

   if (FAILED(device->CreateTexture2D(&copy_desc, nullptr,
         scene_original.ReleaseAndGetAddressOf()))) {
      return false;
   }

   D3D11_SHADER_RESOURCE_VIEW_DESC srv = {};
   srv.Format = typed_format(copy_desc.Format);
   srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
   srv.Texture2D.MipLevels = 1;

   if (FAILED(device->CreateShaderResourceView(scene_original.Get(), &srv,
         scene_original_srv.ReleaseAndGetAddressOf()))) {
      scene_original.Reset();
      return false;
   }

   scene_original_width = desc.Width;
   scene_original_height = desc.Height;
   scene_original_format = desc.Format;
   return true;
}

void MSEffectRuntime::Impl::encode_depth(const DepthDecoding &decoding, EncodedDepth &entry) {
   if (context == nullptr || !distance_ready) {
      return;
   }

   if (entry.texture == nullptr) {
      D3D11_TEXTURE2D_DESC desc = {};
      desc.Width = encoded_width;
      desc.Height = encoded_height;
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Format = DXGI_FORMAT_R32_FLOAT;
      desc.SampleDesc.Count = 1;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

      if (FAILED(device->CreateTexture2D(&desc, nullptr, entry.texture.ReleaseAndGetAddressOf()))
          || FAILED(device->CreateShaderResourceView(entry.texture.Get(), nullptr,
                                                     entry.srv.ReleaseAndGetAddressOf()))
          || FAILED(device->CreateRenderTargetView(entry.texture.Get(), nullptr,
                                                   entry.rtv.ReleaseAndGetAddressOf()))) {
         entry = EncodedDepth{};
         return;
      }
   }

   if (entry.rtv == nullptr || depth_srv == nullptr) {
      return;
   }

   D3D11_VIEWPORT viewport = {};
   viewport.Width = static_cast<float>(encoded_width);
   viewport.Height = static_cast<float>(encoded_height);
   viewport.MinDepth = 0.0f;
   viewport.MaxDepth = 1.0f;

   context->RSSetViewports(1, &viewport);
   context->RSSetState(rasterizer_state.Get());
   context->OMSetRenderTargets(1, entry.rtv.GetAddressOf(), nullptr);
   context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
   context->OMSetDepthStencilState(nullptr, 0);
   context->IASetInputLayout(nullptr);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context->VSSetShader(distance_vertex_shader.Get(), nullptr, 0);
   context->PSSetShader(distance_pixel_shader.Get(), nullptr, 0);
   if (has_compute_pass) {
      context->CSSetShader(nullptr, nullptr, 0);
   }
   context->GSSetShader(nullptr, nullptr, 0);
   context->HSSetShader(nullptr, nullptr, 0);
   context->DSSetShader(nullptr, nullptr, 0);

   D3D11_MAPPED_SUBRESOURCE mapped = {};

   if (SUCCEEDED(context->Map(distance_constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
      const float far_clip = clip_far.load(std::memory_order_relaxed);
      // The measured near plane is the game's own projection near; the ini
      // clip planes stay the fallback when no camera is known.
      float near_clip = measured_near_plane.load(std::memory_order_relaxed);

      if (!(near_clip > 0.0f) || !std::isfinite(near_clip)) {
         near_clip = clip_near.load(std::memory_order_relaxed);
      }

      near_clip = std::min(near_clip, far_clip * 0.5f);
      float values[8] = {
         near_clip,
         far_clip,
         decoding.far_plane,
         decoding.multiplier,
         decoding.reversed,
         decoding.logarithmic,
         0.0f,
         0.0f,
      };
      std::memcpy(mapped.pData, values, sizeof(values));
      context->Unmap(distance_constants.Get(), 0);
   }

   ID3D11Buffer *constant_buffer = distance_constants.Get();
   ID3D11ShaderResourceView *raw = depth_srv.Get();
   ID3D11SamplerState *sampler = distance_sampler.Get();
   context->PSSetConstantBuffers(0, 1, &constant_buffer);
   context->PSSetShaderResources(0, 1, &raw);
   context->PSSetSamplers(0, 1, &sampler);
   context->Draw(3, 0);
}

ID3D11ShaderResourceView *MSEffectRuntime::Impl::encoded_depth_for(const DepthDecoding &decoding) {
   if (!distance_ready || depth_srv == nullptr || raw_depth_width == 0 || raw_depth_height == 0) {
      return nullptr;
   }

   if (raw_depth_width != encoded_width || raw_depth_height != encoded_height
       || raw_depth_format != encoded_source_format) {
      release_distance_resources();
      encoded_width = raw_depth_width;
      encoded_height = raw_depth_height;
      encoded_source_format = raw_depth_format;
   }

   size_t chosen = kMaxDepthDecodings;
   size_t reusable = kMaxDepthDecodings;
   size_t oldest = kMaxDepthDecodings;

   for (size_t index = 0; index < kMaxDepthDecodings; index++) {
      EncodedDepth &entry = encoded_depth[index];

      if (entry.used && entry.decoding == decoding) {
         chosen = index;
         break;
      }

      if (!entry.used) {
         if (reusable == kMaxDepthDecodings) {
            reusable = index;
         }
      } else if (entry.last_frame != depth_frame_serial
                 && (oldest == kMaxDepthDecodings
                     || entry.last_frame < encoded_depth[oldest].last_frame)) {
         oldest = index;
      }
   }

   if (chosen == kMaxDepthDecodings) {
      // Never evict a slot an earlier effect already sampled this frame: its
      // stored SRV is still used by that draw. Fail closed instead.
      chosen = reusable != kMaxDepthDecodings ? reusable : oldest;
   }

   if (chosen == kMaxDepthDecodings) {
      return nullptr;
   }

   EncodedDepth &entry = encoded_depth[chosen];

   // One encoding per decoding per frame; the texture is reused across frames
   // and re-encoded only when its slot was evicted.
   const bool fresh = entry.used && entry.last_frame == depth_frame_serial && entry.decoding == decoding;

   if (!fresh) {
      encode_depth(decoding, entry);

      if (entry.srv == nullptr) {
         // Nothing was encoded: leave the slot unclaimed so the next effect can
         // retry, and report no depth rather than an aliased one.
         return nullptr;
      }

      entry.decoding = decoding;
      entry.used = true;
   }

   entry.last_frame = depth_frame_serial;

   return entry.srv.Get();
}

void MSEffectRuntime::Impl::prepare_depth_frame() {
   depth_frame_serial++;

   const bool clip_valid = clip_near.load(std::memory_order_relaxed) > 0.0f
      && clip_far.load(std::memory_order_relaxed) > clip_near.load(std::memory_order_relaxed);
   const bool real_depth = real_depth_enabled.load(std::memory_order_relaxed);
   const bool measuring = measured_fov_enabled.load(std::memory_order_relaxed)
      && !settings.performance_mode;

   // The measured camera is only trusted while it is fresh, matching the
   // overlay's 500 ms gate. A lost camera must stop patching FOV, not freeze the
   // last angle forever.
   if (measuring) {
      const double last = measured_time.load(std::memory_order_relaxed);

      if (last <= 0.0 || now_seconds() - last > 0.5) {
         measured_degrees.store(0.0f, std::memory_order_relaxed);
         measured_near_plane.store(0.0f, std::memory_order_relaxed);
         measured_aspect.store(0.0f, std::memory_order_relaxed);
      }
   }

   const float degrees = measuring ? measured_degrees.load(std::memory_order_relaxed) : 0.0f;

   // The distance pipeline is only worth compiling when an effect could read
   // distance this frame: Real distances, a depth-of-field effect, or the
   // measured camera reaching a FOV uniform.
   if (clip_valid && depth_srv != nullptr) {
      for (size_t index = 0; index < effects.size() && index < active_effects.size(); index++) {
         if (active_effects[index] == 0 || !effects[index].depth_problem.empty()) {
            continue;
         }

         const Effect &effect = effects[index];
         const bool camera_candidate = measuring && degrees > 0.0f && effect.has_field_of_view;

         if ((real_depth && effect.linearizes_depth && !effect.keeps_raw_depth)
             || effect.depth_of_field || camera_candidate) {
            if (!ensure_distance_pipeline() && !distance_problem.empty()) {
               errors += "DEPTH encode: " + distance_problem + "\n";
               distance_problem.clear();
            }
            break;
         }
      }
   }

   bool encoded = false;

   for (size_t index = 0; index < effects.size() && index < active_effects.size(); index++) {
      if (active_effects[index] == 0) {
         continue;
      }

      Effect &effect = effects[index];

      // Patching a FOV uniform needs no depth: never gate it on the distance
      // pipeline.
      const bool takes_camera = measuring && degrees > 0.0f && effect.has_field_of_view;
      const bool real_depth_effect = real_depth && effect.linearizes_depth && !effect.keeps_raw_depth;
      const bool distance_reader = real_depth_effect || effect.depth_of_field;

      effect.frame_takes_camera = takes_camera;
      effect.frame_field_of_view = takes_camera ? degrees : 0.0f;
      effect.frame_depth = depth_srv.Get();

      if (distance_reader) {
         if (!effect.depth_problem.empty()) {
            // The effect's own decode chain cannot be resolved: it asked for
            // distance and must not silently receive raw depth instead.
            effect.frame_depth = nullptr;
         } else if (distance_ready && clip_valid && depth_srv != nullptr) {
            // The encode pass leaves its target and the raw depth bound, so its
            // bindings are cleared below whether or not it produced a texture.
            encoded = true;

            // Replace the raw depth only when the encode produced a texture.
            if (ID3D11ShaderResourceView *encoded_view = encoded_depth_for(effect.depth_decoding)) {
               effect.frame_depth = encoded_view;
            }
         }
      }
   }

   // Leave the encode pass's bindings behind before the techniques draw.
   if (encoded) {
      ID3D11ShaderResourceView *no_srv = nullptr;
      ID3D11SamplerState *no_sampler = nullptr;
      context->PSSetShaderResources(0, 1, &no_srv);
      context->PSSetSamplers(0, 1, &no_sampler);
      context->OMSetRenderTargets(0, nullptr, nullptr);
      invalidate_frame_state_shadow();
   }
}

void MSEffectRuntime::Impl::render_technique(Effect &effect, Technique &technique) {
   // ReShade clears the effect stencil on the first stencil pass of each
   // technique, not once per frame: a technique that relies on discard keeping
   // the previous stencil must not inherit values from an earlier technique.
   if (technique.uses_stencil && stencil_view != nullptr) {
      context->ClearDepthStencilView(stencil_view.Get(), D3D11_CLEAR_STENCIL, 0.0f, 0);
   }

   for (Pass &pass : technique.passes) {
      render_pass(effect, pass);
   }
}

void MSEffectRuntime::Impl::render_pass(Effect &effect, Pass &pass) {
   // Unbind SRVs/UAVs (to avoid RTV/SRV hazards) without redundantly clearing
   // sampler slots on every pass; only clear RTVs when entering compute or when
   // refreshing the backbuffer copy.
   release_pass_srvs(pass.compute || (backbuffer_dirty && pass.reads_backbuffer));

   // Refresh the back-buffer copy only when a pass actually reads COLOR/BACKBUFFER.
   if (backbuffer_dirty && pass.reads_backbuffer) {
      ensure_backbuffer_copy();
   }

   auto resolve_bound_srvs = [&]() -> UINT {
      if (pass.srv_count == 0) {
         return 0;
      }
      pass_srvs.assign(pass.srv_count, nullptr);
      for (const ResolvedTextureBinding &rtb : pass.resolved_textures) {
         ID3D11ShaderResourceView *view = rtb.static_srv;
         switch (rtb.semantic) {
            case Texture::SemanticKind::none:
               break;
            case Texture::SemanticKind::color:
               view = (rtb.srgb && color_srv_srgb != nullptr) ? color_srv_srgb.Get() : color_srv.Get();
               break;
            case Texture::SemanticKind::depth:
               view = effect.frame_depth;
               break;
            case Texture::SemanticKind::motion:
               view = motion_srv.Get();
               break;
            case Texture::SemanticKind::raytrace:
               view = raytrace_srv != nullptr ? raytrace_srv.Get() : ensure_empty_raytrace_srv();
               break;
            case Texture::SemanticKind::raytrace_gi:
               view = raytrace_gi_srv != nullptr ? raytrace_gi_srv.Get() : ensure_empty_raytrace_gi_srv();
               break;
            case Texture::SemanticKind::other:
            default:
               view = nullptr;
               break;
         }
         pass_srvs[rtb.slot] = view;
      }
      return pass.srv_count;
   };

   if (pass.compute) {
      context->CSSetShader(pass.compute_shader.Get(), nullptr, 0);
      cur_cs_bound = true;

      if (pass.cs_uses_cb && effect.constants != nullptr) {
         ID3D11Buffer *constant_buffer = effect.constants.Get();
         context->CSSetConstantBuffers(0, 1, &constant_buffer);
      }

      if (pass.cs_uses_srvs) {
         const UINT srv_count = resolve_bound_srvs();
         if (srv_count != 0) {
            context->CSSetShaderResources(0, srv_count, pass_srvs.data());
            bound_cs_srvs = srv_count;
         }
      }

      if (pass.cs_uses_samplers && !pass.resolved_samplers.empty()) {
         const UINT samp_count = static_cast<UINT>(pass.resolved_samplers.size());
         context->CSSetSamplers(0, samp_count, pass.resolved_samplers.data());
         bound_cs_samplers = std::max(bound_cs_samplers, samp_count);
      }

      if (!pass.resolved_uavs.empty()) {
         const UINT uav_count = static_cast<UINT>(pass.resolved_uavs.size());
         context->CSSetUnorderedAccessViews(0, uav_count, pass.resolved_uavs.data(), nullptr);
         bound_cs_uavs = uav_count;
      }

      context->Dispatch(pass.viewport_width, pass.viewport_height, pass.dispatch_z);

      if (bound_cs_uavs != 0) {
         ID3D11UnorderedAccessView *null_uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
         context->CSSetUnorderedAccessViews(0, bound_cs_uavs, null_uavs, nullptr);
         bound_cs_uavs = 0;
      }

      return;
   }

   const uint32_t frame_width = width.load(std::memory_order_relaxed);
   const uint32_t frame_height = height.load(std::memory_order_relaxed);
   uint32_t target_width = frame_width;
   uint32_t target_height = frame_height;

   ID3D11RenderTargetView *single_backbuffer = nullptr;
   ID3D11RenderTargetView *const *views_ptr = nullptr;
   UINT views_count = 0;

   if (pass.targets.empty()) {
      if (backbuffer_rtv == nullptr) {
         return;
      }
      single_backbuffer = (pass.srgb_write_enable && backbuffer_rtv_srgb != nullptr)
         ? backbuffer_rtv_srgb.Get() : backbuffer_rtv.Get();
      views_ptr = &single_backbuffer;
      views_count = 1;
   } else {
      if (!pass.targets_valid || pass.resolved_rtvs.empty()) {
         return;
      }
      views_ptr = pass.resolved_rtvs.data();
      views_count = static_cast<UINT>(pass.resolved_rtvs.size());
      target_width = pass.first_target_width;
      target_height = pass.first_target_height;
   }

   const bool use_stencil = pass.uses_stencil && stencil_view != nullptr
      && (pass.viewport_width == 0 || pass.viewport_width == frame_width)
      && (pass.viewport_height == 0 || pass.viewport_height == frame_height);
   ID3D11DepthStencilView *depth_view = use_stencil ? stencil_view.Get() : nullptr;

   context->OMSetRenderTargets(views_count, views_ptr, depth_view);

   if (pass.clear_targets) {
      const float black[4] = {0.0f, 0.0f, 0.0f, 0.0f};
      for (UINT i = 0; i < views_count; ++i) {
         context->ClearRenderTargetView(views_ptr[i], black);
      }
   }

   const uint32_t vp_w = pass.viewport_width != 0 ? pass.viewport_width : target_width;
   const uint32_t vp_h = pass.viewport_height != 0 ? pass.viewport_height : target_height;
   if (cur_vp_w != vp_w || cur_vp_h != vp_h) {
      D3D11_VIEWPORT viewport = {};
      viewport.Width = static_cast<float>(vp_w);
      viewport.Height = static_cast<float>(vp_h);
      viewport.MinDepth = 0.0f;
      viewport.MaxDepth = 1.0f;
      context->RSSetViewports(1, &viewport);
      cur_vp_w = vp_w;
      cur_vp_h = vp_h;
   }

   // Set per-frame invariant graphics state once instead of every pass.
   if (!frame_common_state_set) {
      context->RSSetState(rasterizer_state.Get());
      context->IASetInputLayout(nullptr);
      context->GSSetShader(nullptr, nullptr, 0);
      context->HSSetShader(nullptr, nullptr, 0);
      context->DSSetShader(nullptr, nullptr, 0);
      if (has_compute_pass) {
         context->CSSetShader(nullptr, nullptr, 0);
      }
      frame_common_state_set = true;
      cur_cs_bound = false;
   } else if (cur_cs_bound) {
      context->CSSetShader(nullptr, nullptr, 0);
      cur_cs_bound = false;
   }

   ID3D11BlendState *wanted_blend = pass.blend_state.Get();
   if (!cur_blend_known || cur_blend != wanted_blend) {
      const float blend_factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
      context->OMSetBlendState(wanted_blend, wanted_blend != nullptr ? blend_factor : nullptr, 0xFFFFFFFF);
      cur_blend = wanted_blend;
      cur_blend_known = true;
   }

   ID3D11DepthStencilState *wanted_dss = use_stencil ? pass.depth_stencil_state.Get() : nullptr;
   const UINT wanted_ref = use_stencil ? static_cast<UINT>(pass.stencil_reference) : 0u;
   if (!cur_dss_known || cur_dss != wanted_dss || cur_stencil_ref != wanted_ref) {
      context->OMSetDepthStencilState(wanted_dss, wanted_ref);
      cur_dss = wanted_dss;
      cur_stencil_ref = wanted_ref;
      cur_dss_known = true;
   }

   if (cur_topology != pass.topology) {
      context->IASetPrimitiveTopology(pass.topology);
      cur_topology = pass.topology;
   }

   if (cur_vs != pass.vertex_shader.Get()) {
      context->VSSetShader(pass.vertex_shader.Get(), nullptr, 0);
      cur_vs = pass.vertex_shader.Get();
   }
   if (cur_ps != pass.pixel_shader.Get()) {
      context->PSSetShader(pass.pixel_shader.Get(), nullptr, 0);
      cur_ps = pass.pixel_shader.Get();
   }

   ID3D11Buffer *constant_buffer = effect.constants.Get();
   if (constant_buffer != nullptr) {
      if (pass.vs_uses_cb && cur_vs_cb != constant_buffer) {
         context->VSSetConstantBuffers(0, 1, &constant_buffer);
         cur_vs_cb = constant_buffer;
      }
      if (pass.ps_uses_cb && cur_ps_cb != constant_buffer) {
         context->PSSetConstantBuffers(0, 1, &constant_buffer);
         cur_ps_cb = constant_buffer;
      }
   }

   if (pass.vs_uses_srvs || pass.ps_uses_srvs) {
      const UINT srv_count = resolve_bound_srvs();
      if (srv_count != 0) {
         if (pass.vs_uses_srvs) {
            context->VSSetShaderResources(0, srv_count, pass_srvs.data());
            bound_vs_srvs = srv_count;
         }
         if (pass.ps_uses_srvs) {
            context->PSSetShaderResources(0, srv_count, pass_srvs.data());
            bound_ps_srvs = srv_count;
         }
      }
   }

   if (!pass.resolved_samplers.empty()) {
      const UINT samp_count = static_cast<UINT>(pass.resolved_samplers.size());
      if (pass.vs_uses_samplers) {
         context->VSSetSamplers(0, samp_count, pass.resolved_samplers.data());
         bound_vs_samplers = std::max(bound_vs_samplers, samp_count);
      }
      if (pass.ps_uses_samplers) {
         context->PSSetSamplers(0, samp_count, pass.resolved_samplers.data());
         bound_ps_samplers = std::max(bound_ps_samplers, samp_count);
      }
   }

   context->Draw(pass.vertices, 0);

   if (pass.targets.empty()) {
      backbuffer_dirty = true;
   }

   if (pass.needs_mip_autogen) {
      release_pass_bindings();
      for (Texture *texture : pass.resolved_targets) {
         if (texture != nullptr && texture->mip_autogen && texture->srv != nullptr) {
            context->GenerateMips(texture->srv.Get());
         }
      }
   }
}

void MSEffectRuntime::Impl::upload_constants(Effect &effect) {
   if (effect.constants == nullptr || effect.uniform_data.empty()) {
      return;
   }

   // The measured angle is written into this copy only: the uniform store, the
   // preset and save_preset keep the author's number.
   const bool patch_fov = effect.frame_takes_camera && effect.frame_field_of_view > 0.0f
      && !effect.fov_uniform_indices.empty();
   const bool patch_world_up = effect.has_world_up && !effect.world_up_uniform_indices.empty();
   const bool camera_active = patch_fov || patch_world_up;

   // Skip Map(WRITE_DISCARD) + memcpy + Unmap completely when neither uniform_data
   // nor camera overrides changed since the last GPU upload.
   if (!effect.constants_dirty && !camera_active && !effect.last_patched_camera) {
      return;
   }

   const uint8_t *source = effect.uniform_data.data();

   if (camera_active) {
      patched_uniforms = effect.uniform_data;

      float world_up_vec[3] = {0.0f, 1.0f, 0.0f};
      if (patch_world_up) {
         if (!frame_camera_fetched) {
            frame_camera_cached = current_camera();
            frame_camera_fetched = true;
         }
         const MSEffectCamera &cam = frame_camera_cached;
         if (cam.valid) {
            // Column 1 of world_to_view is world +Y expressed in camera view space
            // (x = right, y = up, z = +forward = -back).
            const float ux = cam.world_to_view[1];
            const float uy = cam.world_to_view[5];
            const float uz = -cam.world_to_view[9];
            const float len = std::sqrt(ux * ux + uy * uy + uz * uz);
            if (std::isfinite(len) && len > 1e-4f) {
               world_up_vec[0] = ux / len;
               world_up_vec[1] = uy / len;
               world_up_vec[2] = uz / len;
            }
         }
      }

      if (patch_fov) {
         for (size_t idx : effect.fov_uniform_indices) {
            const Uniform &uniform = effect.uniforms[idx];
            if (uniform.info.offset + sizeof(float) <= patched_uniforms.size()) {
               const float value = std::min(std::max(effect.frame_field_of_view, uniform.fov_min), uniform.fov_max);
               std::memcpy(patched_uniforms.data() + uniform.info.offset, &value, sizeof(value));
            }
         }
      }
      if (patch_world_up) {
         for (size_t idx : effect.world_up_uniform_indices) {
            const Uniform &uniform = effect.uniforms[idx];
            if (uniform.info.offset + sizeof(world_up_vec) <= patched_uniforms.size()) {
               std::memcpy(patched_uniforms.data() + uniform.info.offset, world_up_vec, sizeof(world_up_vec));
            }
         }
      }

      source = patched_uniforms.data();
   }

   D3D11_MAPPED_SUBRESOURCE mapped = {};

   if (SUCCEEDED(context->Map(effect.constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
      std::memcpy(mapped.pData, source, effect.uniform_data.size());
      context->Unmap(effect.constants.Get(), 0);
      effect.constants_dirty = false;
      effect.last_patched_camera = camera_active;
   }
}

void MSEffectRuntime::Impl::write_bytes(Effect &effect, size_t offset, const void *bytes, size_t size) {
   if (offset + size > effect.uniform_data.size()) {
      return;
   }

   uint8_t *dst = effect.uniform_data.data() + offset;
   if (std::memcmp(dst, bytes, size) != 0) {
      std::memcpy(dst, bytes, size);
      effect.constants_dirty = true;
   }
}

void MSEffectRuntime::Impl::write_scalar(Effect &effect, Uniform &uniform, double value) {
   uint32_t offset = uniform.info.offset;

   switch (uniform.info.type.base) {
      case reshadefx::type::t_bool: {
         uint32_t converted = value != 0.0 ? 1u : 0u;
         write_bytes(effect, offset, &converted, sizeof(converted));
         break;
      }
      case reshadefx::type::t_int:
      case reshadefx::type::t_min16int: {
         const double finite = std::isfinite(value) ? value : 0.0;
         const double bounded = std::min(std::max(finite,
            static_cast<double>(std::numeric_limits<int32_t>::min())),
            static_cast<double>(std::numeric_limits<int32_t>::max()));
         int32_t converted = static_cast<int32_t>(bounded);
         write_bytes(effect, offset, &converted, sizeof(converted));
         break;
      }
      case reshadefx::type::t_uint:
      case reshadefx::type::t_min16uint: {
         const double finite = std::isfinite(value) ? value : 0.0;
         const double bounded = std::min(std::max(finite, 0.0),
            static_cast<double>(std::numeric_limits<uint32_t>::max()));
         uint32_t converted = static_cast<uint32_t>(bounded);
         write_bytes(effect, offset, &converted, sizeof(converted));
         break;
      }
      case reshadefx::type::t_float:
      case reshadefx::type::t_min16float:
      default: {
         float converted = static_cast<float>(value);
         write_bytes(effect, offset, &converted, sizeof(converted));
         break;
      }
   }
}

void MSEffectRuntime::Impl::write_defaults(Effect &effect) {
   for (Uniform &uniform : effect.uniforms) {
      write_uniform_default(effect, uniform);
   }
}

void MSEffectRuntime::Impl::write_uniform_default(Effect &effect, Uniform &uniform) {
   if (uniform.info.size == 0) {
      return;
   }

   if (!uniform.info.has_initializer_value) {
      if (uniform.info.offset + uniform.info.size <= effect.uniform_data.size()) {
         uint8_t *dst = effect.uniform_data.data() + uniform.info.offset;
         bool any_nonzero = false;
         for (size_t index = 0; index < uniform.info.size; ++index) {
            if (dst[index] != 0) {
               any_nonzero = true;
               break;
            }
         }
         if (any_nonzero) {
            std::memset(dst, 0, uniform.info.size);
            effect.constants_dirty = true;
         }
      }
      return;
   }

   const reshadefx::type &type = uniform.info.type;
   uint32_t components = component_count(type);
   uint32_t elements = 1;

   if (type.array_length != 0 && type.array_length != 0xFFFFFFFFu && components != 0) {
      elements = type.array_length;
   }

   size_t available = uniform.info.size / sizeof(uint32_t);

   if (components == 0 || static_cast<size_t>(components) * elements > available) {
      return;
   }

   if (type.array_length != 0 && !uniform.info.initializer_value.array_data.empty()) {
      for (uint32_t element = 0; element < elements; element++) {
         const reshadefx::constant &value = uniform.info.initializer_value.array_data[
            std::min<size_t>(element, uniform.info.initializer_value.array_data.size() - 1)];

         write_bytes(effect, uniform.info.offset + element * components * sizeof(uint32_t),
                     value.as_uint, components * sizeof(uint32_t));
      }

      return;
   }

   for (uint32_t element = 0; element < elements; element++) {
      write_bytes(effect, uniform.info.offset + element * components * sizeof(uint32_t),
                  uniform.info.initializer_value.as_uint, components * sizeof(uint32_t));
   }
}

MSEffectRuntime::Impl::Special MSEffectRuntime::Impl::special_from_annotations(
   const std::vector<reshadefx::annotation> &annotations) {
   std::string special = lower(annotation_string(annotations, "source"));

   if (special.empty()) {
      return Special::none;
   }

   if (special == "frametime") {
      return Special::frame_time;
   }
   if (special == "framecount") {
      return Special::frame_count;
   }
   if (special == "random") {
      return Special::random;
   }
   if (special == "pingpong") {
      return Special::ping_pong;
   }
   if (special == "date") {
      return Special::date;
   }
   if (special == "timer") {
      return Special::timer;
   }
   if (special == "key") {
      return Special::key;
   }
   if (special == "mousepoint") {
      return Special::mouse_point;
   }
   if (special == "mousedelta") {
      return Special::mouse_delta;
   }
   if (special == "mousebutton") {
      return Special::mouse_button;
   }
   if (special == "mousewheel") {
      return Special::mouse_wheel;
   }
   if (special == "ui_open" || special == "overlay_open") {
      return Special::overlay_open;
   }
   if (special == "ui_active" || special == "overlay_active") {
      return Special::overlay_active;
   }
   if (special == "ui_hovered" || special == "overlay_hovered") {
      return Special::overlay_hovered;
   }
   if (special == "screenshot") {
      return Special::screenshot;
   }
   if (special == "bufready_depth") {
      return Special::buffer_ready_depth;
   }
   if (special == "raytrace") {
      return Special::raytrace;
   }
   if (special == "raytrace_gi" || special == "raytracegi") {
      return Special::raytrace_gi;
   }
   if (special == "raytracesize") {
      return Special::raytrace_size;
   }

   return Special::unknown;
}

void MSEffectRuntime::Impl::update_specials(Effect &effect) {
   for (size_t idx : effect.special_uniform_indices) {
      Uniform &uniform = effect.uniforms[idx];
      switch (uniform.special) {
         case Special::frame_time:
            // PrismShade's frametime is milliseconds; effects divide it to get fps.
            write_scalar(effect, uniform, delta_time * 1000.0);
            break;
         case Special::frame_count:
            if (uniform.info.type.is_boolean()) {
               write_scalar(effect, uniform, (frame_count % 2) == 0 ? 1.0 : 0.0);
            } else {
               write_scalar(effect, uniform, static_cast<double>(frame_count % 0xFFFFFFFFu));
            }
            break;
         case Special::random: {
            const std::int64_t value = uniform.random_low
               + static_cast<std::int64_t>(std::rand()) % uniform.random_span;
            write_scalar(effect, uniform, static_cast<double>(value));
            break;
         }
         case Special::ping_pong: {
            const float minimum = uniform.pp_min;
            const float maximum = uniform.pp_max;
            const float step = uniform.pp_step;
            const float smoothing = uniform.pp_smoothing;

            if (!uniform.ping_pong_started) {
               if (uniform.info.offset + sizeof(float) <= effect.uniform_data.size()) {
                  std::memcpy(&uniform.ping_pong[0], effect.uniform_data.data() + uniform.info.offset,
                              sizeof(float));
               }

               uniform.ping_pong[1] = 1.0f;
               uniform.ping_pong_started = true;
            }

            float increment = std::max(step, 0.05f);

            if (uniform.ping_pong[1] >= 0.0f) {
               increment = std::max(increment - std::max(0.0f, smoothing - (maximum - uniform.ping_pong[0])), 0.05f);
               uniform.ping_pong[0] += increment * static_cast<float>(delta_time);

               if (uniform.ping_pong[0] >= maximum) {
                  uniform.ping_pong[0] = maximum;
                  uniform.ping_pong[1] = -1.0f;
               }
            } else {
               increment = std::max(increment - std::max(0.0f, smoothing - (uniform.ping_pong[0] - minimum)), 0.05f);
               uniform.ping_pong[0] -= increment * static_cast<float>(delta_time);

               if (uniform.ping_pong[0] <= minimum) {
                  uniform.ping_pong[0] = minimum;
                  uniform.ping_pong[1] = 1.0f;
               }
            }

            write_scalar(effect, uniform, uniform.ping_pong[0]);
            break;
         }
         case Special::date: {
            if (!frame_date_valid) {
               std::time_t now = std::time(nullptr);
               std::tm local = {};
               localtime_s(&local, &now);
               frame_date_values[0] = local.tm_year + 1900;
               frame_date_values[1] = local.tm_mon + 1;
               frame_date_values[2] = local.tm_mday;
               frame_date_values[3] = local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec;
               frame_date_valid = true;
            }
            const size_t components = std::min<size_t>(4, uniform.info.size / sizeof(uint32_t));
            if (components != 0) {
               if (uniform.info.type.is_floating_point()) {
                  float values[4] = {
                     static_cast<float>(frame_date_values[0]),
                     static_cast<float>(frame_date_values[1]),
                     static_cast<float>(frame_date_values[2]),
                     static_cast<float>(frame_date_values[3]),
                  };
                  write_bytes(effect, uniform.info.offset, values, components * sizeof(float));
               } else {
                  write_bytes(effect, uniform.info.offset, frame_date_values,
                              components * sizeof(int));
               }
            }
            break;
         }
         case Special::timer:
            write_scalar(effect, uniform, frame_time * 1000.0);
            break;
         case Special::overlay_open:
            write_scalar(effect, uniform, overlay_open.load(std::memory_order_relaxed) ? 1.0 : 0.0);
            break;
         case Special::overlay_active:
            write_scalar(effect, uniform, overlay_active.load(std::memory_order_relaxed) ? 1.0 : 0.0);
            break;
         case Special::overlay_hovered:
            write_scalar(effect, uniform, overlay_hovered.load(std::memory_order_relaxed) ? 1.0 : 0.0);
            break;
         case Special::screenshot:
            write_scalar(effect, uniform, screenshot_active.load(std::memory_order_relaxed) ? 1.0 : 0.0);
            break;
         case Special::buffer_ready_depth:
            // An effect that reads distance gets false when no depth could be
            // bound: the encoded texture is the only depth it may sample.
            write_scalar(effect, uniform, effect.frame_depth != nullptr ? 1.0 : 0.0);
            break;
         case Special::raytrace:
            write_scalar(effect, uniform, raytrace_srv != nullptr ? 1.0 : 0.0);
            break;
         case Special::raytrace_gi:
            write_scalar(effect, uniform, raytrace_gi_srv != nullptr ? 1.0 : 0.0);
            break;
         case Special::raytrace_size: {
            // Full-resolution target reports (0, 0) so sample_ray_traced uses a
            // direct bilinear fetch (matching macOS MSReshadeStage); reduced
            // targets report their exact dimensions for B-spline upsampling.
            float sz[2] = {0.0f, 0.0f};
            if (raytrace_srv != nullptr
                && (raytrace_width != loaded_width || raytrace_height != loaded_height)) {
               sz[0] = static_cast<float>(raytrace_width);
               sz[1] = static_cast<float>(raytrace_height);
            }
            write_bytes(effect, uniform.info.offset, sz, sizeof(sz));
            break;
         }
         case Special::key:
         case Special::mouse_point:
         case Special::mouse_delta:
         case Special::mouse_button:
         case Special::mouse_wheel:
         case Special::unknown:
         case Special::none:
         default:
            break;
      }
   }
}

bool MSEffectRuntime::Impl::apply_uniform_text(Effect &effect, Uniform &uniform, const std::string &text) {
   std::vector<std::string> values = split_list(text, ',');

   if (values.empty()) {
      return false;
   }

   const reshadefx::type &type = uniform.info.type;
   uint32_t components = component_count(type);

   if (components == 0) {
      return false;
   }

   uint32_t elements = 1;

   if (type.array_length != 0 && type.array_length != 0xFFFFFFFFu) {
      elements = type.array_length;
   }

   size_t slots = static_cast<size_t>(components) * elements;

   if (slots * sizeof(uint32_t) > uniform.info.size) {
      slots = uniform.info.size / sizeof(uint32_t);
   }

   for (size_t index = 0; index < slots && index < values.size(); index++) {
      const std::string &token = values[index];
      size_t offset = uniform.info.offset + index * sizeof(uint32_t);
      bool is_bool = type.base == reshadefx::type::t_bool;
      bool is_int = type.base == reshadefx::type::t_int || type.base == reshadefx::type::t_min16int;
      bool is_uint = type.base == reshadefx::type::t_uint || type.base == reshadefx::type::t_min16uint;
      bool is_float = type.base == reshadefx::type::t_float || type.base == reshadefx::type::t_min16float;

      if (is_bool) {
         uint32_t value = lower(token) == "true" || std::strtod(token.c_str(), nullptr) != 0.0 ? 1u : 0u;
         write_bytes(effect, offset, &value, sizeof(value));
      } else if (is_int) {
         int32_t value = static_cast<int32_t>(std::strtol(token.c_str(), nullptr, 10));
         write_bytes(effect, offset, &value, sizeof(value));
      } else if (is_uint) {
         uint32_t value = static_cast<uint32_t>(std::strtoul(token.c_str(), nullptr, 10));
         write_bytes(effect, offset, &value, sizeof(value));
      } else if (is_float) {
         float value = std::strtof(token.c_str(), nullptr);
         write_bytes(effect, offset, &value, sizeof(value));
      }
   }

   return true;
}

std::string MSEffectRuntime::Impl::format_uniform(const Effect &effect, const Uniform &uniform) const {
   const reshadefx::type &type = uniform.info.type;
   uint32_t components = component_count(type);

   if (components == 0 || uniform.info.offset + uniform.info.size > effect.uniform_data.size()) {
      return std::string();
   }

   size_t slots = uniform.info.size / sizeof(uint32_t);
   std::string text;

   for (size_t index = 0; index < slots; index++) {
      uint32_t bits = 0;
      std::memcpy(&bits, effect.uniform_data.data() + uniform.info.offset + index * sizeof(uint32_t),
                  sizeof(bits));

      if (index != 0) {
         text += ',';
      }

      switch (type.base) {
         case reshadefx::type::t_bool:
            text += (bits != 0) ? "1" : "0";
            break;
         case reshadefx::type::t_int:
         case reshadefx::type::t_min16int: {
            int32_t value = static_cast<int32_t>(bits);
            text += std::to_string(value);
            break;
         }
         case reshadefx::type::t_uint:
         case reshadefx::type::t_min16uint:
            text += std::to_string(bits);
            break;
         case reshadefx::type::t_float:
         case reshadefx::type::t_min16float:
         default: {
            float value = 0.0f;
            std::memcpy(&value, &bits, sizeof(value));
            text += format_float(value);
            break;
         }
      }
   }

   return text;
}

void MSEffectRuntime::Impl::rebuild_order() {
   technique_order.clear();

   std::vector<std::string> sorting;

   if (has_preset) {
      sorting = split_list(preset.get(std::string(), "TechniqueSorting"), ',');
   }

   auto add_entry = [this](const std::string &entry) {
      size_t at = entry.find('@');

      if (at == std::string::npos) {
         return;
      }

      std::string technique = lower(trim(entry.substr(0, at)));
      std::string file = lower(trim(entry.substr(at + 1)));

      for (size_t effect_index = 0; effect_index < effects.size(); effect_index++) {
         if (lower(effects[effect_index].file) != file) {
            continue;
         }

         for (size_t technique_index = 0; technique_index < effects[effect_index].techniques.size();
              technique_index++) {
            if (lower(effects[effect_index].techniques[technique_index].name) != technique) {
               continue;
            }

            std::pair<size_t, size_t> pair = {effect_index, technique_index};
            if (std::find(technique_order.begin(), technique_order.end(), pair) == technique_order.end()) {
               technique_order.push_back(pair);
            }

            return;
         }
      }
   };

   for (const std::string &entry : sorting) {
      add_entry(entry);
   }

   for (size_t effect_index = 0; effect_index < effects.size(); effect_index++) {
      for (size_t technique_index = 0; technique_index < effects[effect_index].techniques.size();
           technique_index++) {
         std::pair<size_t, size_t> pair = {effect_index, technique_index};

         if (std::find(technique_order.begin(), technique_order.end(), pair) == technique_order.end()) {
            technique_order.push_back(pair);
         }
      }
   }
}

void MSEffectRuntime::Impl::apply_preset() {
   // Preset-wide switches live in the unnamed section. Absent keys reset to
   // their defaults: Real distances off, measured FOV on.
   bool real_depth = false;
   bool measured_fov = true;

   if (has_preset) {
      real_depth = trim(preset.get(std::string(), "PrismShadeRealDepth")) == "1";
      measured_fov = trim(preset.get(std::string(), "PrismShadeMeasuredFov")) != "0";
   }

   real_depth_enabled.store(real_depth);
   measured_fov_enabled.store(measured_fov);

   if (effects.empty()) {
      return;
   }

   // Effects start off and uniforms reset to their compiled defaults before
   // applying the new preset, so switching presets never leaks overrides from
   // the previous preset.
   for (Effect &effect : effects) {
      write_defaults(effect);
      for (Technique &technique : effect.techniques) {
         technique.enabled = false;
      }
   }

   if (has_preset && preset.has(std::string(), "Techniques")) {
      std::vector<std::string> enabled = split_list(preset.get(std::string(), "Techniques"), ',');
      std::set<std::string> wanted;

      for (const std::string &entry : enabled) {
         wanted.insert(lower(trim(entry)));
      }

      for (Effect &effect : effects) {
         for (Technique &technique : effect.techniques) {
            std::string key = lower(technique.name + "@" + effect.file);
            technique.enabled = wanted.count(key) != 0;
         }
      }
   }

   for (Effect &effect : effects) {
      std::string effect_section;

      for (const std::string &section : preset.sections()) {
         if (lower(section) == lower(effect.file)) {
            effect_section = section;
            break;
         }
      }

      if (effect_section.empty()) {
         continue;
      }

      for (const std::pair<std::string, std::string> &entry : preset.keys(effect_section)) {
         if (lower(entry.first) == "techniques" || lower(entry.first) == "techniquesorting"
             || lower(entry.first) == "preprocessordefinitions") {
            continue;
         }

         for (Uniform &uniform : effect.uniforms) {
            if (uniform.world_up
                || (uniform.special != Special::none && uniform.special != Special::unknown)) {
               continue;
            }

            std::string name = uniform.info.name;
            std::string key = entry.first;
            size_t name_separator = name.find_last_of(":.");
            size_t key_separator = key.find_last_of(":.");

            std::string bare_name = name_separator == std::string::npos ? name : name.substr(name_separator + 1);
            std::string bare_key = key_separator == std::string::npos ? key : key.substr(key_separator + 1);

            if (lower(name) == lower(key) || (bare_name == bare_key && !bare_key.empty())) {
               apply_uniform_text(effect, uniform, entry.second);
               break;
            }
         }
      }
   }

   rebuild_order();
   refresh_active_semantics();
}

bool MSEffectRuntime::Impl::set_technique_enabled(const std::string &technique, const std::string &effect_file,
                                                  bool enabled) {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   bool found = false;

   for (Effect &effect : effects) {
      if (!effect_file.empty() && lower(effect.file) != lower(effect_file)) {
         continue;
      }

      for (Technique &candidate : effect.techniques) {
         if (lower(candidate.name) == lower(technique)) {
            candidate.enabled = enabled;
            found = true;
         }
      }
   }

   if (!found) {
      return false;
   }

   refresh_active_semantics();

   std::vector<std::string> enabled_entries;

   for (const std::pair<size_t, size_t> &entry : technique_order) {
      if (entry.first >= effects.size() || entry.second >= effects[entry.first].techniques.size()) {
         continue;
      }

      Technique &candidate = effects[entry.first].techniques[entry.second];

      if (candidate.enabled) {
         enabled_entries.push_back(candidate.name + "@" + effects[entry.first].file);
      }
   }

   preset.set(std::string(), "Techniques", join_list(enabled_entries));
   has_preset = true;

   if (!preset_path.empty()) {
      std::string save_errors;
      save_preset(preset_path, &save_errors);
   }

   return true;
}

bool MSEffectRuntime::Impl::save_preset(const fs::path &path, std::string *out_errors) {
   std::lock_guard<std::recursive_mutex> lock(mutex);

   // Pick up an edit made outside the engine since the preset was last read,
   // so the save does not overwrite it with a stale model. A preset that no
   // longer parses is left alone rather than replaced by what is in memory.
   std::error_code exists_code;
   if (fs::exists(path, exists_code) && !exists_code && file_write_time(path) != preset_write_time) {
      MSEffectIni current;
      std::string load_errors;

      if (!current.load(path, &load_errors)) {
         if (out_errors != nullptr) {
            *out_errors = load_errors;
         }

         return false;
      }

      preset = std::move(current);
   }

   std::vector<std::string> sorting;
   std::vector<std::string> enabled;

   for (const std::pair<size_t, size_t> &entry : technique_order) {
      if (entry.first >= effects.size() || entry.second >= effects[entry.first].techniques.size()) {
         continue;
      }

      Technique &technique = effects[entry.first].techniques[entry.second];
      std::string key = technique.name + "@" + effects[entry.first].file;
      sorting.push_back(key);

      if (technique.enabled) {
         enabled.push_back(key);
      }
   }

   // Start from what was loaded: sections this build does not model (unloaded
   // effects, texture assignments, per-effect definitions) survive the save.
   MSEffectIni output = preset;
   output.set(std::string(), "Techniques", join_list(enabled));
   output.set(std::string(), "TechniqueSorting", join_list(sorting));

   // PrismShadeRealDepth / PrismShadeMeasuredFov are owned by the menu
   // preferences; the preset keeps whatever the loaded file carried.

   for (Effect &effect : effects) {
      // Keep the section spelling the loaded preset already used for this file,
      // so a case difference does not make a second section that sorts ahead of
      // the updated one on the next load.
      std::string effect_section = effect.file;

      for (const std::string &candidate : output.sections()) {
         if (lower(candidate) == lower(effect.file)) {
            effect_section = candidate;
            break;
         }
      }

      for (Uniform &uniform : effect.uniforms) {
         if (uniform.special != Special::none && uniform.special != Special::unknown) {
            continue;
         }

         std::string value = format_uniform(effect, uniform);

         if (!value.empty()) {
            output.set(effect_section, uniform.info.name, value);
         }
      }
   }

   // The ini writes beside the target and renames over it, so a crash mid-save
   // leaves the old preset intact.
   if (!output.save(path, out_errors)) {
      return false;
   }

   preset = output;
   preset_path = path;
   has_preset = true;
   preset_write_time = file_write_time(path);

   return true;
}

std::vector<MSEffectTechniqueInfo> MSEffectRuntime::Impl::technique_list() const {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   std::vector<MSEffectTechniqueInfo> list;

   for (const Effect &effect : effects) {
      for (const Technique &technique : effect.techniques) {
         MSEffectTechniqueInfo info;
         info.name = technique.name;
         info.effect_file = effect.file;
         info.enabled = technique.enabled;
         list.push_back(std::move(info));
      }
   }

   return list;
}

bool MSEffectRuntime::Impl::decode_uniform(uint64_t handle, size_t &effect_index, size_t &uniform_index) const {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   if (!split_handle(handle, effect_index, uniform_index)) {
      return false;
   }

   return effect_index < effects.size() && uniform_index < effects[effect_index].uniforms.size();
}

bool MSEffectRuntime::Impl::decode_technique(uint64_t handle, size_t &effect_index,
                                             size_t &technique_index) const {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   if (!split_handle(handle, effect_index, technique_index)) {
      return false;
   }

   return effect_index < effects.size() && technique_index < effects[effect_index].techniques.size();
}

MSEffectUniformView MSEffectRuntime::Impl::make_uniform_view(size_t effect_index,
                                                             size_t uniform_index) const {
   const Effect &effect = effects[effect_index];
   const Uniform &uniform = effect.uniforms[uniform_index];
   MSEffectUniformView view;
   view.handle = make_handle(effect_index, uniform_index);
   view.name = uniform.info.name;
   view.effect_file = effect.file;
   view.type = value_type(uniform.info.type);
   view.rows = uniform.info.type.rows;
   view.columns = uniform.info.type.cols;
   view.array_length = uniform.info.type.array_length == 0xFFFFFFFFu ? 0 : uniform.info.type.array_length;
   view.components = component_count(uniform.info.type);
   return view;
}

const reshadefx::technique *MSEffectRuntime::Impl::find_technique_source(
   const Effect &effect, const std::string &name) const {
   for (const reshadefx::technique &candidate : effect.compiled.module.techniques) {
      if (candidate.name == name) {
         return &candidate;
      }
   }
   return nullptr;
}

std::size_t MSEffectRuntime::Impl::uniform_count() const {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   std::size_t count = 0;

   for (const Effect &effect : effects) {
      count += effect.uniforms.size();
   }

   return count;
}

bool MSEffectRuntime::Impl::uniform_handle(std::size_t index, uint64_t *handle) const {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   std::size_t seen = 0;

   for (size_t effect_index = 0; effect_index < effects.size(); effect_index++) {
      const Effect &effect = effects[effect_index];

      if (index < seen + effect.uniforms.size()) {
         if (handle != nullptr) {
            *handle = make_handle(effect_index, index - seen);
         }

         return true;
      }

      seen += effect.uniforms.size();
   }

   return false;
}

bool MSEffectRuntime::Impl::uniform_at(std::size_t index, MSEffectUniformView *view,
                                       std::vector<MSEffectAnnotationView> *annotations) const {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   std::size_t seen = 0;

   for (size_t effect_index = 0; effect_index < effects.size(); effect_index++) {
      const Effect &effect = effects[effect_index];

      if (index >= seen + effect.uniforms.size()) {
         seen += effect.uniforms.size();
         continue;
      }

      const Uniform &uniform = effect.uniforms[index - seen];

      if (view != nullptr) {
         *view = make_uniform_view(effect_index, index - seen);
      }

      if (annotations != nullptr) {
         annotations->clear();

         for (const reshadefx::annotation &annotation : uniform.info.annotations) {
            annotations->push_back(annotation_view(annotation));
         }
      }

      return true;
   }

   return false;
}

bool MSEffectRuntime::Impl::uniform_by_handle(uint64_t handle, MSEffectUniformView *view) const {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   size_t effect_index = 0;
   size_t uniform_index = 0;

   if (!decode_uniform(handle, effect_index, uniform_index)) {
      return false;
   }

   const Effect &effect = effects[effect_index];
   const Uniform &uniform = effect.uniforms[uniform_index];

   if (view != nullptr) {
      view->handle = handle;
      view->name = uniform.info.name;
      view->effect_file = effect.file;
      view->type = value_type(uniform.info.type);
      view->rows = uniform.info.type.rows;
      view->columns = uniform.info.type.cols;
      view->array_length = uniform.info.type.array_length == 0xFFFFFFFFu ? 0 : uniform.info.type.array_length;
      view->components = component_count(uniform.info.type);
   }

   return true;
}

bool MSEffectRuntime::Impl::technique_by_handle(uint64_t handle, MSEffectTechniqueView *view) const {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   size_t effect_index = 0;
   size_t technique_index = 0;

   if (!decode_technique(handle, effect_index, technique_index)) {
      return false;
   }

   if (view != nullptr) {
      const Effect &effect = effects[effect_index];
      const Technique &technique = effect.techniques[technique_index];
      view->handle = handle;
      view->name = technique.name;
      view->effect_file = effect.file;
      view->enabled = technique.enabled;
      view->hidden = false;

      for (const reshadefx::technique &candidate : effect.compiled.module.techniques) {
         if (candidate.name == technique.name) {
            for (const reshadefx::annotation &annotation : candidate.annotations) {
               if (annotation.name == "hidden") {
                  view->hidden = annotation.value.as_uint[0] != 0;
               }
            }
            break;
         }
      }
   }

   return true;
}

std::vector<MSEffectUniformEntry> MSEffectRuntime::Impl::uniforms_for_effect(
   const std::string &effect_file) const {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   std::vector<MSEffectUniformEntry> list;
   const std::string wanted = lower(effect_file);

   for (size_t effect_index = 0; effect_index < effects.size(); effect_index++) {
      const Effect &effect = effects[effect_index];

      if (lower(effect.file) != wanted) {
         continue;
      }

      list.reserve(effect.uniforms.size());

      for (size_t uniform_index = 0; uniform_index < effect.uniforms.size(); uniform_index++) {
         const Uniform &uniform = effect.uniforms[uniform_index];
         MSEffectUniformEntry entry;
         entry.view = make_uniform_view(effect_index, uniform_index);

         for (const reshadefx::annotation &annotation : uniform.info.annotations) {
            entry.annotations.push_back(annotation_view(annotation));
         }

         list.push_back(std::move(entry));
      }

      break;
   }

   return list;
}

bool MSEffectRuntime::Impl::uses_depth() const {
   return (active_semantic_mask.load(std::memory_order_acquire) & kSemanticBitDepth) != 0u;
}

bool MSEffectRuntime::Impl::uses_motion() const {
   return (active_semantic_mask.load(std::memory_order_acquire) & kSemanticBitMotion) != 0u;
}

uint32_t MSEffectRuntime::Impl::uses_raytrace_mask() const {
   const uint32_t mask = active_semantic_mask.load(std::memory_order_acquire);
   uint32_t out = 0u;
   if ((mask & kSemanticBitRayTrace) != 0u) out |= 1u;
   if ((mask & kSemanticBitRayTraceGi) != 0u) out |= 2u;
   return out;
}

void MSEffectRuntime::Impl::set_raytrace_texture(ID3D11Texture2D *texture) {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   if (texture == raytrace_source.Get()) {
      return;
   }
   raytrace_source.Reset();
   raytrace_srv.Reset();
   raytrace_width = 0;
   raytrace_height = 0;
   if (texture == nullptr || device == nullptr) {
      return;
   }
   D3D11_TEXTURE2D_DESC desc{};
   texture->GetDesc(&desc);
   ComPtr<ID3D11ShaderResourceView> view;
   if (desc.Width > 0 && desc.Height > 0
       && SUCCEEDED(device->CreateShaderResourceView(texture, nullptr, view.GetAddressOf()))
       && view != nullptr) {
      raytrace_source = texture;
      raytrace_srv = view;
      raytrace_width = desc.Width;
      raytrace_height = desc.Height;
   }
}

void MSEffectRuntime::Impl::set_raytrace_gi_texture(ID3D11Texture2D *texture) {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   if (texture == raytrace_gi_source.Get()) {
      return;
   }
   raytrace_gi_source.Reset();
   raytrace_gi_srv.Reset();
   if (texture == nullptr || device == nullptr) {
      return;
   }
   D3D11_TEXTURE2D_DESC desc{};
   texture->GetDesc(&desc);
   ComPtr<ID3D11ShaderResourceView> view;
   if (desc.Width > 0 && desc.Height > 0
       && SUCCEEDED(device->CreateShaderResourceView(texture, nullptr, view.GetAddressOf()))
       && view != nullptr) {
      raytrace_gi_source = texture;
      raytrace_gi_srv = view;
   }
}

std::size_t MSEffectRuntime::Impl::technique_count() const {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   return technique_order.size();
}

bool MSEffectRuntime::Impl::technique_at(std::size_t index, MSEffectTechniqueView *view,
                                         std::vector<MSEffectAnnotationView> *annotations) const {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   if (index >= technique_order.size()) {
      return false;
   }

   size_t effect_index = technique_order[index].first;
   size_t technique_index = technique_order[index].second;

   if (effect_index >= effects.size() || technique_index >= effects[effect_index].techniques.size()) {
      return false;
   }

   const Effect &effect = effects[effect_index];
   const Technique &technique = effect.techniques[technique_index];

   if (view != nullptr) {
      view->handle = make_handle(effect_index, technique_index);
      view->name = technique.name;
      view->effect_file = effect.file;
      view->enabled = technique.enabled;
      view->hidden = false;

      const reshadefx::technique *source = find_technique_source(effect, technique.name);

      if (source != nullptr) {
         for (const reshadefx::annotation &annotation : source->annotations) {
            if (annotation.name == "hidden") {
               view->hidden = annotation.value.as_uint[0] != 0;
            }
         }
      }
   }

   if (annotations != nullptr) {
      annotations->clear();

      const reshadefx::technique *source = find_technique_source(effect, technique.name);

      if (source != nullptr) {
         for (const reshadefx::annotation &annotation : source->annotations) {
            annotations->push_back(annotation_view(annotation));
         }
      }
   }

   return true;
}

bool MSEffectRuntime::Impl::move_technique(uint64_t handle, uint64_t target_handle) {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   size_t source_effect = 0;
   size_t source_technique = 0;
   size_t target_effect = 0;
   size_t target_technique = 0;

   if (!decode_technique(handle, source_effect, source_technique)
       || !decode_technique(target_handle, target_effect, target_technique)) {
      return false;
   }

   std::pair<size_t, size_t> source = {source_effect, source_technique};
   std::pair<size_t, size_t> target = {target_effect, target_technique};
   auto from = std::find(technique_order.begin(), technique_order.end(), source);
   auto to = std::find(technique_order.begin(), technique_order.end(), target);

   if (from == technique_order.end() || to == technique_order.end() || from == to) {
      return false;
   }

   technique_order.erase(from);
   to = std::find(technique_order.begin(), technique_order.end(), target);
   technique_order.insert(to, source);

   return true;
}

bool MSEffectRuntime::Impl::set_technique_enabled_handle(uint64_t handle, bool enabled) {
   std::lock_guard<std::recursive_mutex> lock(mutex);
   size_t effect_index = 0;
   size_t technique_index = 0;

   if (!decode_technique(handle, effect_index, technique_index)) {
      return false;
   }

   return set_technique_enabled(effects[effect_index].techniques[technique_index].name,
                                effects[effect_index].file, enabled);
}

bool MSEffectRuntime::Impl::set_technique_order(const uint64_t *handles, std::size_t count) {
   if (handles == nullptr) {
      return false;
   }

   std::lock_guard<std::recursive_mutex> lock(mutex);
   std::vector<std::pair<size_t, size_t>> order;

   for (std::size_t index = 0; index < count; index++) {
      size_t effect_index = 0;
      size_t technique_index = 0;

      if (!decode_technique(handles[index], effect_index, technique_index)) {
         continue;
      }

      std::pair<size_t, size_t> entry = {effect_index, technique_index};

      if (std::find(order.begin(), order.end(), entry) == order.end()) {
         order.push_back(entry);
      }
   }

   for (const std::pair<size_t, size_t> &entry : technique_order) {
      if (std::find(order.begin(), order.end(), entry) == order.end()) {
         order.push_back(entry);
      }
   }

   technique_order = std::move(order);

   return true;
}

MSEffectRuntime::MSEffectRuntime() : impl_(std::make_unique<Impl>()) {}
MSEffectRuntime::~MSEffectRuntime() = default;

bool MSEffectRuntime::initialize(ID3D11Device *device, ID3D11DeviceContext *context, std::string *errors) {
   return impl_->initialize(device, context, errors);
}

void MSEffectRuntime::shutdown() {
   impl_->shutdown();
}

void MSEffectRuntime::set_settings(MSEffectRuntimeSettings settings) {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   impl_->settings = std::move(settings);
   impl_->preset_path = impl_->settings.preset_path;
   {
      std::error_code exists_code;
      impl_->has_preset = !impl_->preset_path.empty()
         && fs::exists(impl_->preset_path, exists_code) && !exists_code;
   }

   if (impl_->has_preset) {
      if (impl_->preset.load(impl_->preset_path)) {
         impl_->preset_write_time = file_write_time(impl_->preset_path);
      }
   }
}

MSEffectRuntimeSettings MSEffectRuntime::settings() const {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   return impl_->settings;
}

void MSEffectRuntime::set_performance_mode(bool enabled) {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   if (impl_->settings.performance_mode == enabled) {
      return;
   }

   impl_->settings.performance_mode = enabled;
   impl_->reload();
}

void MSEffectRuntime::set_skip_loading_disabled_effects(bool enabled) {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   if (impl_->settings.skip_loading_disabled_effects == enabled) {
      return;
   }

   impl_->settings.skip_loading_disabled_effects = enabled;
   impl_->reload();
}

bool MSEffectRuntime::load_settings_ini(const fs::path &path, std::string *errors) {
   return impl_->load_settings_ini(path, errors);
}

bool MSEffectRuntime::load_effects(uint32_t width, uint32_t height, std::string *errors) {
   return impl_->load_effects(width, height, errors);
}

void MSEffectRuntime::release_frame_targets() {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   impl_->color_source.Reset();
   impl_->backbuffer_rtv.Reset();
   impl_->backbuffer_rtv_srgb.Reset();
   for (auto &cached : impl_->cached_backbuffer_views) {
      cached = {};
   }
   impl_->cached_backbuffer_next = 0;
   impl_->color_srv.Reset();
   impl_->color_srv_srgb.Reset();
   impl_->motion_source.Reset();
   impl_->motion_srv.Reset();
   impl_->raytrace_source.Reset();
   impl_->raytrace_srv.Reset();
   impl_->raytrace_width = 0;
   impl_->raytrace_height = 0;
   impl_->raytrace_gi_source.Reset();
   impl_->raytrace_gi_srv.Reset();
   impl_->depth_source.Reset();
   impl_->depth_copy.Reset();
   impl_->depth_srv.Reset();
   impl_->depth_direct = false;
   impl_->raw_depth_width = 0;
   impl_->raw_depth_height = 0;
   impl_->raw_depth_format = DXGI_FORMAT_UNKNOWN;
   impl_->release_distance_resources();
   impl_->backbuffer_dirty = false;

   // The steady runs cache views of the presented texture; the swap chain
   // cannot be resized while one is alive. Their history is size-keyed anyway.
   if (impl_->steady != nullptr) {
      impl_->steady->release_scene_references();
      impl_->steady->trim(0);
   }

   impl_->steady_history_active = false;
   impl_->steady_last_serial = 0;
}

bool MSEffectRuntime::effects_ready() const {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   return impl_->effects_loaded;
}

bool MSEffectRuntime::compiling() const {
   return impl_->compile_active.load(std::memory_order_acquire);
}

uint32_t MSEffectRuntime::compile_remaining() const {
   const uint32_t total = impl_->compile_total.load(std::memory_order_acquire);
   const uint32_t done = impl_->compile_done.load(std::memory_order_acquire);
   return total > done ? total - done : 0;
}

uint32_t MSEffectRuntime::compile_total() const {
   return impl_->compile_total.load(std::memory_order_acquire);
}

void MSEffectRuntime::reload() {
   impl_->reload();
}

bool MSEffectRuntime::take_reload_request() {
   return impl_->take_reload_request();
}

void MSEffectRuntime::cancel_load() {
   impl_->compile_cancelled.store(true, std::memory_order_release);
}

bool MSEffectRuntime::effects_enabled() const {
   return impl_->effects_enabled.load(std::memory_order_relaxed);
}

void MSEffectRuntime::set_effects_enabled(bool enabled) {
   impl_->effects_enabled.store(enabled, std::memory_order_relaxed);
}

void MSEffectRuntime::set_overlay_state(bool open, bool active, bool hovered) {
   impl_->overlay_open.store(open, std::memory_order_relaxed);
   impl_->overlay_active.store(active, std::memory_order_relaxed);
   impl_->overlay_hovered.store(hovered, std::memory_order_relaxed);
}

void MSEffectRuntime::set_screenshot_active(bool active) {
   impl_->screenshot_active.store(active, std::memory_order_relaxed);
}

void MSEffectRuntime::set_clip_planes(float near_plane, float far_plane) {
   if (!std::isfinite(near_plane) || !std::isfinite(far_plane) || near_plane <= 0.0f
       || far_plane <= near_plane) {
      return;
   }

   impl_->clip_near.store(near_plane, std::memory_order_relaxed);
   impl_->clip_far.store(far_plane, std::memory_order_relaxed);
}

void MSEffectRuntime::clip_planes(float *near_plane, float *far_plane) const {
   if (near_plane != nullptr) {
      *near_plane = impl_->clip_near.load(std::memory_order_relaxed);
   }

   if (far_plane != nullptr) {
      *far_plane = impl_->clip_far.load(std::memory_order_relaxed);
   }
}

void MSEffectRuntime::set_real_depth(bool enabled) {
   impl_->real_depth_enabled.store(enabled, std::memory_order_relaxed);
}

bool MSEffectRuntime::real_depth() const {
   return impl_->real_depth_enabled.load(std::memory_order_relaxed);
}

void MSEffectRuntime::set_measured_fov(bool enabled) {
   impl_->measured_fov_enabled.store(enabled, std::memory_order_relaxed);
}

bool MSEffectRuntime::measured_fov() const {
   return impl_->measured_fov_enabled.load(std::memory_order_relaxed);
}

void MSEffectRuntime::set_measured_camera(float degrees, float near_plane, float aspect) {
   if (std::isfinite(degrees) && degrees > 0.0f) {
      impl_->measured_degrees.store(degrees, std::memory_order_relaxed);
      impl_->measured_time.store(now_seconds(), std::memory_order_relaxed);
   }

   if (std::isfinite(near_plane) && near_plane > 0.0f) {
      impl_->measured_near_plane.store(near_plane, std::memory_order_relaxed);
   }

   if (std::isfinite(aspect) && aspect > 0.0f) {
      impl_->measured_aspect.store(aspect, std::memory_order_relaxed);
   }
}

void MSEffectRuntime::measured_camera(float *degrees, float *near_plane, float *aspect) const {
   if (degrees != nullptr) {
      *degrees = impl_->measured_degrees.load(std::memory_order_relaxed);
   }

   if (near_plane != nullptr) {
      *near_plane = impl_->measured_near_plane.load(std::memory_order_relaxed);
   }

   if (aspect != nullptr) {
      *aspect = impl_->measured_aspect.load(std::memory_order_relaxed);
   }
}

float MSEffectRuntime::applied_field_of_view() const {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);

   if (!impl_->measured_fov_enabled.load(std::memory_order_relaxed)
       || impl_->settings.performance_mode) {
      return 0.0f;
   }

   const float degrees = impl_->measured_degrees.load(std::memory_order_relaxed);

   return degrees > 0.0f ? degrees : 0.0f;
}

void MSEffectRuntime::set_frame_camera(const MSEffectCamera &camera) {
   {
      std::lock_guard<std::mutex> lock(impl_->camera_mutex);
      impl_->frame_camera_state = camera;
   }

   if (!camera.valid) {
      // A camera that disappeared must not keep patching FOV with its last
      // angle.
      impl_->measured_degrees.store(0.0f, std::memory_order_relaxed);
      impl_->measured_near_plane.store(0.0f, std::memory_order_relaxed);
      impl_->measured_aspect.store(0.0f, std::memory_order_relaxed);
      impl_->measured_time.store(0.0, std::memory_order_relaxed);
      return;
   }

   constexpr float pi = 3.14159265358979323846f;
   const float degrees = camera.vertical_fov_radians * (180.0f / pi);

   if (std::isfinite(degrees) && degrees > 5.0f && degrees < 175.0f) {
      impl_->measured_degrees.store(degrees, std::memory_order_relaxed);
      impl_->measured_time.store(now_seconds(), std::memory_order_relaxed);
   }

   if (std::isfinite(camera.near_plane) && camera.near_plane > 0.0f) {
      impl_->measured_near_plane.store(camera.near_plane, std::memory_order_relaxed);
   }

   if (std::isfinite(camera.aspect) && camera.aspect > 0.0f) {
      impl_->measured_aspect.store(camera.aspect, std::memory_order_relaxed);
   }
}

MSEffectCamera MSEffectRuntime::frame_camera() const {
   std::lock_guard<std::mutex> lock(impl_->camera_mutex);
   return impl_->frame_camera_state;
}

void MSEffectRuntime::set_steady_effects(bool enabled) {
   const bool was_enabled = impl_->steady_enabled.exchange(enabled, std::memory_order_relaxed);

   if (!enabled && was_enabled) {
      std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
      impl_->steady_status_text.clear();
      if (impl_->steady != nullptr) {
         impl_->steady->trim(0);
      }
   }
}

bool MSEffectRuntime::steady_effects() const {
   return impl_->steady_enabled.load(std::memory_order_relaxed);
}

std::string MSEffectRuntime::steady_status() const {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   return impl_->steady_status_text;
}

void MSEffectRuntime::render(ID3D11Texture2D *color, ID3D11Texture2D *depth, double time_seconds,
                             double delta_seconds, uint64_t frame_count,
                             ID3D11Texture2D *motion_vectors) {
   impl_->render(color, depth, time_seconds, delta_seconds, frame_count, motion_vectors);
}

void MSEffectRuntime::set_scene_colour_linear(bool linear) {
   impl_->scene_colour_linear.store(linear, std::memory_order_relaxed);
}

std::vector<MSEffectTechniqueInfo> MSEffectRuntime::techniques() const {
   return impl_->technique_list();
}

bool MSEffectRuntime::set_technique_enabled(const std::string &technique, const std::string &effect_file,
                                            bool enabled) {
   return impl_->set_technique_enabled(technique, effect_file, enabled);
}

std::size_t MSEffectRuntime::uniform_count() const {
   return impl_->uniform_count();
}

bool MSEffectRuntime::uniform_at(std::size_t index, MSEffectUniformView *view,
                                 std::vector<MSEffectAnnotationView> *annotations) const {
   return impl_->uniform_at(index, view, annotations);
}

std::vector<MSEffectUniformEntry> MSEffectRuntime::uniforms_for_effect(
   const std::string &effect_file) const {
   return impl_->uniforms_for_effect(effect_file);
}

bool MSEffectRuntime::uniform_by_handle(uint64_t handle, MSEffectUniformView *view) const {
   return impl_->uniform_by_handle(handle, view);
}

bool MSEffectRuntime::technique_by_handle(uint64_t handle, MSEffectTechniqueView *view) const {
   return impl_->technique_by_handle(handle, view);
}

bool MSEffectRuntime::uses_depth() const {
   return impl_->uses_depth();
}

bool MSEffectRuntime::uses_motion() const {
   return impl_->uses_motion();
}

uint32_t MSEffectRuntime::uses_raytrace_mask() const {
   return impl_->uses_raytrace_mask();
}

bool MSEffectRuntime::uses_raytrace() const {
   return impl_->uses_raytrace_mask() != 0u;
}

void MSEffectRuntime::set_raytrace_texture(ID3D11Texture2D *texture) {
   impl_->set_raytrace_texture(texture);
}

void MSEffectRuntime::set_raytrace_gi_texture(ID3D11Texture2D *texture) {
   impl_->set_raytrace_gi_texture(texture);
}

bool MSEffectRuntime::uniform_handle(std::size_t index, uint64_t *handle) const {
   return impl_->uniform_handle(index, handle);
}

bool MSEffectRuntime::uniform_annotations(uint64_t handle,
                                          std::vector<MSEffectAnnotationView> *annotations) const {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   size_t effect_index = 0;
   size_t uniform_index = 0;

   if (!impl_->decode_uniform(handle, effect_index, uniform_index)) {
      return false;
   }

   if (annotations != nullptr) {
      annotations->clear();

      for (const reshadefx::annotation &annotation : impl_->effects[effect_index].uniforms[uniform_index].info.annotations) {
         annotations->push_back(annotation_view(annotation));
      }
   }

   return true;
}

bool MSEffectRuntime::get_uniform_bytes(uint64_t handle, void *data, std::size_t bytes) const {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   size_t effect_index = 0;
   size_t uniform_index = 0;

   if (data == nullptr || !impl_->decode_uniform(handle, effect_index, uniform_index)) {
      return false;
   }

   const MSEffectRuntime::Impl::Effect &effect = impl_->effects[effect_index];
   const MSEffectRuntime::Impl::Uniform &uniform = effect.uniforms[uniform_index];
   std::size_t copy = std::min(bytes, static_cast<std::size_t>(uniform.info.size));

   if (uniform.info.offset + copy > effect.uniform_data.size()) {
      return false;
   }

   std::memcpy(data, effect.uniform_data.data() + uniform.info.offset, copy);
   std::memset(static_cast<uint8_t *>(data) + copy, 0, bytes - copy);

   return true;
}

bool MSEffectRuntime::set_uniform_bytes(uint64_t handle, const void *data, std::size_t bytes) {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   size_t effect_index = 0;
   size_t uniform_index = 0;

   if (data == nullptr || !impl_->decode_uniform(handle, effect_index, uniform_index)) {
      return false;
   }

   MSEffectRuntime::Impl::Effect &effect = impl_->effects[effect_index];
   MSEffectRuntime::Impl::Uniform &uniform = effect.uniforms[uniform_index];

   if (bytes > uniform.info.size
       || uniform.info.offset + bytes > effect.uniform_data.size()) {
      return false;
   }

   uint8_t *dst = effect.uniform_data.data() + uniform.info.offset;
   if (std::memcmp(dst, data, bytes) != 0) {
      std::memcpy(dst, data, bytes);
      effect.constants_dirty = true;
   }

   return true;
}

bool MSEffectRuntime::reset_uniform(uint64_t handle) {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   size_t effect_index = 0;
   size_t uniform_index = 0;

   if (!impl_->decode_uniform(handle, effect_index, uniform_index)) {
      return false;
   }

   impl_->write_uniform_default(impl_->effects[effect_index], impl_->effects[effect_index].uniforms[uniform_index]);

   return true;
}

std::size_t MSEffectRuntime::technique_count() const {
   return impl_->technique_count();
}

bool MSEffectRuntime::technique_at(std::size_t index, MSEffectTechniqueView *view,
                                   std::vector<MSEffectAnnotationView> *annotations) const {
   return impl_->technique_at(index, view, annotations);
}

bool MSEffectRuntime::technique_annotations(uint64_t handle,
                                            std::vector<MSEffectAnnotationView> *annotations) const {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   size_t effect_index = 0;
   size_t technique_index = 0;

   if (!impl_->decode_technique(handle, effect_index, technique_index)) {
      return false;
   }

   if (annotations != nullptr) {
      annotations->clear();
      const MSEffectRuntime::Impl::Effect &effect = impl_->effects[effect_index];
      const reshadefx::technique *source =
         impl_->find_technique_source(effect, effect.techniques[technique_index].name);

      if (source != nullptr) {
         for (const reshadefx::annotation &annotation : source->annotations) {
            annotations->push_back(annotation_view(annotation));
         }
      }
   }

   return true;
}

bool MSEffectRuntime::set_technique_enabled_handle(uint64_t handle, bool enabled) {
   return impl_->set_technique_enabled_handle(handle, enabled);
}

bool MSEffectRuntime::move_technique(uint64_t handle, uint64_t target_handle) {
   return impl_->move_technique(handle, target_handle);
}

bool MSEffectRuntime::set_technique_order(const uint64_t *handles, std::size_t count) {
   return impl_->set_technique_order(handles, count);
}

std::filesystem::path MSEffectRuntime::preset_path() const {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   return impl_->preset_path;
}

bool MSEffectRuntime::set_preset_path(const std::filesystem::path &path, std::string *errors) {
   return load_preset(path, errors);
}

bool MSEffectRuntime::load_preset(const fs::path &path, std::string *errors) {
   MSEffectIni loaded;
   std::string load_errors;

   if (!loaded.load(path, &load_errors)) {
      if (errors != nullptr) {
         *errors = load_errors;
      }

      return false;
   }

   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   impl_->preset = std::move(loaded);
   impl_->preset_path = path;
   impl_->has_preset = true;
   impl_->preset_write_time = file_write_time(path);
   impl_->apply_preset();

   return true;
}

bool MSEffectRuntime::save_preset(const fs::path &path, std::string *errors) const {
   return impl_->save_preset(path, errors);
}

bool MSEffectRuntime::preset_loaded() const {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   return impl_->has_preset;
}

uint32_t MSEffectRuntime::frame_width() const {
   return impl_->width.load(std::memory_order_relaxed);
}

uint32_t MSEffectRuntime::frame_height() const {
   return impl_->height.load(std::memory_order_relaxed);
}

uint64_t MSEffectRuntime::frames_rendered() const {
   return impl_->frames_rendered.load(std::memory_order_relaxed);
}

uint32_t MSEffectRuntime::techniques_rendered_last_frame() const {
   return impl_->techniques_rendered_last_frame.load(std::memory_order_relaxed);
}

std::string MSEffectRuntime::last_errors() const {
   std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
   return impl_->errors;
}

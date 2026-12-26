#include "MSCompat.h"

#include "MSEffectIni.h"
#include "MSEffectRuntime.h"
#include "MSMenuModel.h"
#include "MSWindowsHost.h"

#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

struct CompatHost {
   HWND window = nullptr;
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   MSEffectRuntime *runtime = nullptr;
   std::unique_ptr<prism::api::device> api_device;
   std::unique_ptr<prism::api::command_queue> api_queue;
   prism::api::effect_runtime *api_runtime = nullptr;
   std::filesystem::path config_path;
   MSEffectIni config;
   std::filesystem::file_time_type config_modified{};
   ULONGLONG config_checked_at = 0;
   bool config_loaded = false;
   bool initialized = false;
};

CompatHost &host() {
   static CompatHost instance;
   return instance;
}

// PrismShade writes PrismShadeEngine.ini too (its own Settings page, a preset
// load), so the in-memory copy is only trusted while the file has not moved.
// Reading it again before a read or a whole-file save keeps this add-on from
// answering from a stale snapshot or reverting the other writer.
bool reload_config_if_changed(bool force = false) {
   CompatHost &state = host();

   if (state.config_path.empty()) {
      return false;
   }

   const ULONGLONG now = GetTickCount64();
   if (!force && state.config_loaded && state.config_checked_at != 0
       && (now - state.config_checked_at) < 250) {
      return true;
   }
   state.config_checked_at = now;

   std::error_code error;
   std::filesystem::file_time_type modified = std::filesystem::last_write_time(state.config_path, error);

   if (error) {
      // Said once; a file that appears later is picked up by the next read.
      if (!state.config_loaded) {
         state.config_loaded = true;
         std::string line = "PrismShadeEngine.ini could not be read: " + error.message();
         prism::log::message(prism::log::level::warning, line.c_str());
      }

      return false;
   }

   if (state.config_loaded && modified == state.config_modified) {
      return true;
   }

   std::string errors;
   bool loaded = state.config.load(state.config_path, &errors);
   state.config_modified = modified;
   state.config_loaded = true;

   if (!loaded) {
      std::string line = "PrismShadeEngine.ini could not be read";
      line += errors.empty() ? "." : ": " + errors;
      prism::log::message(prism::log::level::warning, line.c_str());
   }

   return loaded;
}

std::mutex g_log_lock;

// The driver's filter module and PrismShade's own engine are two full-screen
// chains on the same swapchain; running both pays twice. Withhold the depth
// attachment while PrismShade effects are on so only one chain does work.
void tell_overlay_driver_depth(bool expose) {
   using namespace prismshade::windows;
   const UINT message = RegisterWindowMessageW(OverlayMessage);
   if (message == 0) return;
   HWND window = host().window;
   if (window == nullptr || !IsWindow(window)) {
      window = FindWindowW(RendererWindowClass, nullptr);
   }
   if (window == nullptr) return;
   PostMessageW(window, message, OverlayDriverDepth, expose ? 1 : 0);
}

bool copy_string(const std::string &text, char *buffer, std::size_t *size) {
   if (size == nullptr) {
      return false;
   }

   if (text.empty()) {
      *size = 0;
      return false;
   }

   if (buffer == nullptr) {
      *size = text.size() + 1;
      return true;
   }

   std::size_t capacity = *size;
   std::size_t copied = std::min(capacity, text.size());
   std::memcpy(buffer, text.data(), copied);
   *size = copied;

   return true;
}

DXGI_FORMAT dxgi_format(prism::api::format value) {
   switch (value) {
      case prism::api::format::r8g8b8a8_unorm:
         return DXGI_FORMAT_R8G8B8A8_UNORM;
      case prism::api::format::r32_typeless:
         return DXGI_FORMAT_R32_TYPELESS;
      case prism::api::format::r32_sint:
         return DXGI_FORMAT_R32_SINT;
      case prism::api::format::r32_uint:
         return DXGI_FORMAT_R32_UINT;
      default:
         return DXGI_FORMAT_UNKNOWN;
   }
}

bool find_uniform(std::uint64_t handle, MSEffectUniformView &view) {
   MSEffectRuntime *runtime = host().runtime;

   if (runtime == nullptr) {
      return false;
   }

   // Direct handle lookup: the menu queries each property through here and a
   // scan over every uniform made each property O(total uniforms).
   return runtime->uniform_by_handle(handle, &view);
}

bool lookup_technique(std::uint64_t handle, MSEffectTechniqueView &view) {
   MSEffectRuntime *runtime = host().runtime;

   if (runtime == nullptr) {
      return false;
   }

   return runtime->technique_by_handle(handle, &view);
}

const MSEffectAnnotationView *find_annotation(const std::vector<MSEffectAnnotationView> &annotations,
                                              const char *name) {
   for (const MSEffectAnnotationView &annotation : annotations) {
      if (annotation.name == name) {
         return &annotation;
      }
   }

   return nullptr;
}

std::vector<MSEffectAnnotationView> uniform_annotations(std::uint64_t handle) {
   std::vector<MSEffectAnnotationView> annotations;

   if (host().runtime != nullptr) {
      host().runtime->uniform_annotations(handle, &annotations);
   }

   return annotations;
}

std::vector<MSEffectAnnotationView> technique_annotations(std::uint64_t handle) {
   std::vector<MSEffectAnnotationView> annotations;

   if (host().runtime != nullptr) {
      host().runtime->technique_annotations(handle, &annotations);
   }

   return annotations;
}

}  // namespace

namespace prism {

bool register_addon(HMODULE, HMODULE) {
   return true;
}

void unregister_addon(HMODULE, HMODULE) {}

bool register_overlay(const char *, void (*)(api::effect_runtime *)) {
   return true;
}

void unregister_overlay(const char *, void (*)(api::effect_runtime *)) {}

namespace log {

void message(level value, const char *text) {
   if (text == nullptr) {
      return;
   }

   const char *prefix = value == level::error ? "ERROR    " : value == level::warning ? "WARNING  " : "INFO     ";
   wchar_t folder[MAX_PATH] = {};
   std::lock_guard<std::mutex> lock(g_log_lock);

   if (GetTempPathW(MAX_PATH, folder) == 0) {
      return;
   }

   const std::wstring path = std::wstring(folder) + L"prismshade-menu.log";
   HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

   if (file == INVALID_HANDLE_VALUE) {
      return;
   }

   DWORD written = 0;
   WriteFile(file, prefix, static_cast<DWORD>(std::strlen(prefix)), &written, nullptr);
   WriteFile(file, text, static_cast<DWORD>(std::strlen(text)), &written, nullptr);
   WriteFile(file, "\r\n", 2, &written, nullptr);
   CloseHandle(file);
}

}  // namespace log

bool get_config_value(api::effect_runtime *, const char *section, const char *key, char *value,
                      std::size_t *size) {
   if (section == nullptr || key == nullptr) {
      return false;
   }

   reload_config_if_changed();
   std::string stored = host().config.get(section, key);

   return copy_string(stored, value, size);
}

bool get_config_value(api::effect_runtime *, const char *section, const char *key, bool &value) {
   if (section == nullptr || key == nullptr) {
      return false;
   }

   reload_config_if_changed();
   std::string stored = host().config.get(section, key);

   if (stored.empty()) {
      return false;
   }

   value = stored == "1" || stored == "true" || stored == "True";

   return true;
}

bool set_config_value(api::effect_runtime *, const char *section, const char *key, const char *value) {
   if (section == nullptr || key == nullptr || value == nullptr) {
      return false;
   }

   // Start from what is on disk now, so a whole-file save keeps PrismShade's
   // own edits rather than writing them back to an older snapshot.
   reload_config_if_changed(true);
   host().config.set(section, key, value);
   std::string errors;

   if (_stricmp(section, "GENERAL") == 0 && _stricmp(key, "PerformanceMode") == 0 && host().runtime != nullptr) {
      host().runtime->set_performance_mode(_stricmp(value, "1") == 0 || _stricmp(value, "true") == 0);
   }
   if (_stricmp(section, "GENERAL") == 0 && _stricmp(key, "SkipLoadingDisabledEffects") == 0
       && host().runtime != nullptr) {
      host().runtime->set_skip_loading_disabled_effects(_stricmp(value, "1") == 0 || _stricmp(value, "true") == 0);
   }

   bool saved = host().config.save(host().config_path, &errors);

   if (saved) {
      std::error_code error;
      host().config_modified = std::filesystem::last_write_time(host().config_path, error);
      host().config_checked_at = GetTickCount64();
   }

   return saved;
}

bool set_config_value(api::effect_runtime *, const char *section, const char *key, bool value) {
   return set_config_value(nullptr, section, key, value ? "1" : "0");
}

bool get_host_base_path(char *path, std::size_t *size) {
   wchar_t executable[32768] = {};

   if (GetModuleFileNameW(nullptr, executable, 32768) == 0) {
      return false;
   }

   std::filesystem::path directory = std::filesystem::path(executable).parent_path();
   std::string text = directory.u8string();

   return copy_string(text, path, size);
}

namespace api {

bool device::create_resource(const resource_desc &desc, const subresource_data *initial, resource_usage,
                             resource *out) {
   if (device_ == nullptr || out == nullptr) {
      return false;
   }

   D3D11_TEXTURE2D_DESC texture = {};
   texture.Width = desc.width;
   texture.Height = desc.height;
   texture.MipLevels = desc.mip_levels == 0 ? 1 : desc.mip_levels;
   texture.ArraySize = desc.array_size == 0 ? 1 : desc.array_size;
   texture.Format = dxgi_format(desc.value);
   texture.SampleDesc.Count = 1;
   texture.Usage = D3D11_USAGE_DEFAULT;
   texture.BindFlags = D3D11_BIND_SHADER_RESOURCE;

   if (texture.Format == DXGI_FORMAT_UNKNOWN) {
      return false;
   }

   D3D11_SUBRESOURCE_DATA data = {};
   const D3D11_SUBRESOURCE_DATA *initial_data = nullptr;

   if (initial != nullptr && initial->data != nullptr) {
      data.pSysMem = initial->data;
      data.SysMemPitch = initial->row_pitch;
      data.SysMemSlicePitch = initial->slice_pitch;
      initial_data = &data;
   }

   ComPtr<ID3D11Texture2D> created;

   if (FAILED(device_->CreateTexture2D(&texture, initial_data, created.ReleaseAndGetAddressOf()))) {
      return false;
   }

   out->handle = reinterpret_cast<std::uintptr_t>(created.Detach());

   return true;
}

void device::destroy_resource(resource value) {
   if (value.handle != 0) {
      reinterpret_cast<IUnknown *>(value.handle)->Release();
   }
}

bool device::create_resource_view(resource value, resource_usage, const resource_view_desc &desc,
                                  resource_view *out) {
   if (device_ == nullptr || value.handle == 0 || out == nullptr) {
      return false;
   }

   D3D11_SHADER_RESOURCE_VIEW_DESC view = {};
   view.Format = dxgi_format(desc.value);
   view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
   view.Texture2D.MostDetailedMip = 0;
   view.Texture2D.MipLevels = 1;

   ComPtr<ID3D11ShaderResourceView> created;

   if (FAILED(device_->CreateShaderResourceView(
         reinterpret_cast<ID3D11Resource *>(value.handle), &view, created.ReleaseAndGetAddressOf()))) {
      return false;
   }

   out->handle = reinterpret_cast<std::uintptr_t>(created.Detach());

   return true;
}

void device::destroy_resource_view(resource_view value) {
   if (value.handle != 0) {
      reinterpret_cast<IUnknown *>(value.handle)->Release();
   }
}

resource device::get_resource_from_view(resource_view value) const {
   resource result;

   if (value.handle == 0) {
      return result;
   }

   auto *view = reinterpret_cast<ID3D11ShaderResourceView *>(value.handle);
   ComPtr<ID3D11Resource> texture;
   view->GetResource(texture.GetAddressOf());
   result.handle = reinterpret_cast<std::uintptr_t>(texture.Detach());

   return result;
}

namespace {

std::uint32_t component_count(const MSEffectUniformView &view) {
   return std::max(1u, view.rows * view.columns);
}

template <typename T>
void get_uniform_typed(effect_uniform_variable variable, T *values, std::size_t count) {
   if (values == nullptr) {
      return;
   }

   MSEffectUniformView view;

   if (!find_uniform(variable.handle, view)) {
      std::memset(values, 0, count * sizeof(T));
      return;
   }

   // Largest uniform in FX is a 4x4 matrix; a fixed scratch avoids a heap
   // allocation on every widget value read and write.
   constexpr std::size_t kMaxComponents = 16;
   std::size_t components = std::min<std::size_t>(count, component_count(view));
   components = std::min<std::size_t>(components, kMaxComponents);
   std::uint32_t raw[kMaxComponents] = {};

   if (host().runtime != nullptr) {
      host().runtime->get_uniform_bytes(variable.handle, raw, components * sizeof(std::uint32_t));
   }

   for (std::size_t index = 0; index < components; index++) {
      if constexpr (std::is_same_v<T, float>) {
         std::memcpy(&values[index], &raw[index], sizeof(float));
      } else {
         values[index] = static_cast<T>(raw[index]);
      }
   }
}

template <typename T>
void set_uniform_typed(effect_uniform_variable variable, const T *values, std::size_t count) {
   if (values == nullptr) {
      return;
   }

   MSEffectUniformView view;

   if (!find_uniform(variable.handle, view)) {
      return;
   }

   constexpr std::size_t kMaxComponents = 16;
   std::size_t components = std::min<std::size_t>(count, component_count(view));
   components = std::min<std::size_t>(components, kMaxComponents);
   std::uint32_t raw[kMaxComponents] = {};

   for (std::size_t index = 0; index < components; index++) {
      if constexpr (std::is_same_v<T, float>) {
         std::memcpy(&raw[index], &values[index], sizeof(float));
      } else {
         raw[index] = static_cast<std::uint32_t>(values[index]);
      }
   }

   if (host().runtime != nullptr) {
      host().runtime->set_uniform_bytes(variable.handle, raw, components * sizeof(std::uint32_t));
   }
}

}  // namespace

void effect_runtime::enumerate_techniques(const char *effect_name, technique_callback callback,
                                           void *user_data) {
   if (host().runtime == nullptr || callback == nullptr) {
      return;
   }

   for (std::size_t index = 0; index < host().runtime->technique_count(); index++) {
      MSEffectTechniqueView view;

      if (!host().runtime->technique_at(index, &view)) {
         continue;
      }

      if (effect_name != nullptr && _stricmp(view.effect_file.c_str(), effect_name) != 0) {
         continue;
      }

      callback(this, effect_technique(view.handle), user_data);
   }
}

void effect_runtime::enumerate_uniform_variables(const char *effect_name, uniform_callback callback,
                                                  void *user_data) {
   if (host().runtime == nullptr || callback == nullptr) {
      return;
   }

   for (std::size_t index = 0; index < host().runtime->uniform_count(); index++) {
      MSEffectUniformView view;

      if (!host().runtime->uniform_at(index, &view)) {
         continue;
      }

      if (effect_name != nullptr && _stricmp(view.effect_file.c_str(), effect_name) != 0) {
         continue;
      }

      callback(this, effect_uniform_variable(view.handle), user_data);
   }
}

void effect_runtime::enumerate_texture_variables(const char *, texture_callback, void *) {}

effect_technique effect_runtime::find_technique(const char *effect_name, const char *technique_name) {
   if (host().runtime == nullptr || technique_name == nullptr) {
      return {};
   }

   for (std::size_t index = 0; index < host().runtime->technique_count(); index++) {
      MSEffectTechniqueView view;

      if (!host().runtime->technique_at(index, &view)) {
         continue;
      }

      if (effect_name != nullptr && _stricmp(view.effect_file.c_str(), effect_name) != 0) {
         continue;
      }

      if (_stricmp(view.name.c_str(), technique_name) == 0) {
         return effect_technique(view.handle);
      }
   }

   return {};
}

effect_texture_variable effect_runtime::find_texture_variable(const char *, const char *) {
   return {};
}

bool effect_runtime::get_technique_name(effect_technique technique, char *name, std::size_t *size) {
   MSEffectTechniqueView view;

   return lookup_technique(technique.handle, view) && copy_string(view.name, name, size);
}

bool effect_runtime::get_technique_effect_name(effect_technique technique, char *name, std::size_t *size) {
   MSEffectTechniqueView view;

   return lookup_technique(technique.handle, view) && copy_string(view.effect_file, name, size);
}

bool effect_runtime::get_technique_state(effect_technique technique) {
   MSEffectTechniqueView view;

   return lookup_technique(technique.handle, view) && view.enabled;
}

void effect_runtime::set_technique_state(effect_technique technique, bool enabled) {
   if (host().runtime != nullptr) {
      host().runtime->set_technique_enabled_handle(technique.handle, enabled);
   }
}

void effect_runtime::reorder_techniques(std::size_t count, const effect_technique *techniques) {
   if (host().runtime == nullptr || techniques == nullptr) {
      return;
   }

   std::vector<std::uint64_t> handles;

   for (std::size_t index = 0; index < count; index++) {
      handles.push_back(techniques[index].handle);
   }

   host().runtime->set_technique_order(handles.data(), handles.size());
}

bool effect_runtime::get_uniform_variable_name(effect_uniform_variable variable, char *name,
                                                std::size_t *size) {
   MSEffectUniformView view;

   return find_uniform(variable.handle, view) && copy_string(view.name, name, size);
}

void effect_runtime::get_uniform_variable_type(effect_uniform_variable variable, format *type,
                                                std::uint32_t *rows, std::uint32_t *columns,
                                                std::uint32_t *array_length) {
   MSEffectUniformView view;

   if (!find_uniform(variable.handle, view)) {
      if (type != nullptr) {
         *type = format::unknown;
      }
      return;
   }

   if (type != nullptr) {
      switch (view.type) {
         case MSEffectValueType::boolean:
            *type = format::r32_typeless;
            break;
         case MSEffectValueType::signed_integer:
            *type = format::r32_sint;
            break;
         case MSEffectValueType::unsigned_integer:
            *type = format::r32_uint;
            break;
         case MSEffectValueType::floating:
         default:
            *type = format::r8g8b8a8_unorm;
            break;
      }
   }

   if (rows != nullptr) {
      *rows = view.rows;
   }

   if (columns != nullptr) {
      *columns = view.columns;
   }

   if (array_length != nullptr) {
      *array_length = view.array_length;
   }
}

void effect_runtime::get_uniform_value_float(effect_uniform_variable variable, float *values,
                                              std::size_t count) {
   get_uniform_typed(variable, values, count);
}

void effect_runtime::get_uniform_value_int(effect_uniform_variable variable, std::int32_t *values,
                                            std::size_t count) {
   get_uniform_typed(variable, values, count);
}

void effect_runtime::get_uniform_value_uint(effect_uniform_variable variable, std::uint32_t *values,
                                             std::size_t count) {
   get_uniform_typed(variable, values, count);
}

void effect_runtime::get_uniform_value_bool(effect_uniform_variable variable, bool *values,
                                             std::size_t count) {
   if (values == nullptr) {
      return;
   }

   MSEffectUniformView view;

   if (!find_uniform(variable.handle, view)) {
      std::memset(values, 0, count * sizeof(bool));
      return;
   }

   constexpr std::size_t kMaxComponents = 16;
   std::size_t components = std::min<std::size_t>(count, component_count(view));
   components = std::min<std::size_t>(components, kMaxComponents);
   std::uint32_t raw[kMaxComponents] = {};

   if (host().runtime != nullptr) {
      host().runtime->get_uniform_bytes(variable.handle, raw, components * sizeof(std::uint32_t));
   }

   for (std::size_t index = 0; index < components; index++) {
      values[index] = raw[index] != 0;
   }
}

void effect_runtime::set_uniform_value_float(effect_uniform_variable variable, const float *values,
                                              std::size_t count) {
   set_uniform_typed(variable, values, count);
}

void effect_runtime::set_uniform_value_int(effect_uniform_variable variable, const std::int32_t *values,
                                            std::size_t count) {
   set_uniform_typed(variable, values, count);
}

void effect_runtime::set_uniform_value_uint(effect_uniform_variable variable, const std::uint32_t *values,
                                             std::size_t count) {
   set_uniform_typed(variable, values, count);
}

void effect_runtime::set_uniform_value_bool(effect_uniform_variable variable, const bool *values,
                                             std::size_t count) {
   if (values == nullptr) {
      return;
   }

   MSEffectUniformView view;

   if (!find_uniform(variable.handle, view)) {
      return;
   }

   constexpr std::size_t kMaxComponents = 16;
   std::size_t components = std::min<std::size_t>(count, component_count(view));
   components = std::min<std::size_t>(components, kMaxComponents);
   std::uint32_t raw[kMaxComponents] = {};

   for (std::size_t index = 0; index < components; index++) {
      raw[index] = values[index] ? 1u : 0u;
   }

   if (host().runtime != nullptr) {
      host().runtime->set_uniform_bytes(variable.handle, raw, components * sizeof(std::uint32_t));
   }
}

void effect_runtime::reset_uniform_value(effect_uniform_variable variable) {
   if (host().runtime != nullptr) {
      host().runtime->reset_uniform(variable.handle);
   }
}

bool effect_runtime::get_annotation_bool_from_uniform_variable(effect_uniform_variable variable,
                                                                const char *name, bool *values,
                                                                std::size_t count) {
   const std::vector<MSEffectAnnotationView> annotations = uniform_annotations(variable.handle);
   const MSEffectAnnotationView *annotation = find_annotation(annotations, name);

   if (annotation == nullptr || values == nullptr) {
      return false;
   }

   for (std::size_t index = 0; index < count; index++) {
      values[index] = annotation->kind == MSEffectAnnotationKind::boolean ? annotation->boolean
                                                                         : annotation->integer != 0;
   }

   return true;
}

bool effect_runtime::get_annotation_float_from_uniform_variable(effect_uniform_variable variable,
                                                                 const char *name, float *values,
                                                                 std::size_t count) {
   const std::vector<MSEffectAnnotationView> annotations = uniform_annotations(variable.handle);
   const MSEffectAnnotationView *annotation = find_annotation(annotations, name);

   if (annotation == nullptr || values == nullptr) {
      return false;
   }

   for (std::size_t index = 0; index < count; index++) {
      values[index] = annotation->kind == MSEffectAnnotationKind::floating ? annotation->floating
                                                                           : static_cast<float>(annotation->integer);
   }

   return true;
}

bool effect_runtime::get_annotation_int_from_uniform_variable(effect_uniform_variable variable,
                                                               const char *name, std::int32_t *values,
                                                               std::size_t count) {
   const std::vector<MSEffectAnnotationView> annotations = uniform_annotations(variable.handle);
   const MSEffectAnnotationView *annotation = find_annotation(annotations, name);

   if (annotation == nullptr || values == nullptr) {
      return false;
   }

   for (std::size_t index = 0; index < count; index++) {
      values[index] = annotation->integer;
   }

   return true;
}

bool effect_runtime::get_annotation_uint_from_uniform_variable(effect_uniform_variable variable,
                                                                const char *name, std::uint32_t *values,
                                                                std::size_t count) {
   const std::vector<MSEffectAnnotationView> annotations = uniform_annotations(variable.handle);
   const MSEffectAnnotationView *annotation = find_annotation(annotations, name);

   if (annotation == nullptr || values == nullptr) {
      return false;
   }

   for (std::size_t index = 0; index < count; index++) {
      values[index] = annotation->unsigned_integer;
   }

   return true;
}

bool effect_runtime::get_annotation_string_from_uniform_variable(effect_uniform_variable variable,
                                                                  const char *name, char *value,
                                                                  std::size_t *size) {
   const std::vector<MSEffectAnnotationView> annotations = uniform_annotations(variable.handle);
   const MSEffectAnnotationView *annotation = find_annotation(annotations, name);

   return annotation != nullptr && copy_string(annotation->text, value, size);
}

bool effect_runtime::get_annotation_bool_from_technique(effect_technique technique, const char *name,
                                                         bool *values, std::size_t count) {
   const std::vector<MSEffectAnnotationView> annotations = technique_annotations(technique.handle);
   const MSEffectAnnotationView *annotation = find_annotation(annotations, name);

   if (annotation == nullptr || values == nullptr) {
      return false;
   }

   for (std::size_t index = 0; index < count; index++) {
      values[index] = annotation->kind == MSEffectAnnotationKind::boolean ? annotation->boolean
                                                                         : annotation->integer != 0;
   }

   return true;
}

bool effect_runtime::get_annotation_string_from_technique(effect_technique technique, const char *name,
                                                           char *value, std::size_t *size) {
   const std::vector<MSEffectAnnotationView> annotations = technique_annotations(technique.handle);
   const MSEffectAnnotationView *annotation = find_annotation(annotations, name);

   return annotation != nullptr && copy_string(annotation->text, value, size);
}

bool effect_runtime::get_annotation_string_from_texture_variable(effect_texture_variable, const char *,
                                                                  char *, std::size_t *) {
   return false;
}

bool effect_runtime::get_texture_binding(effect_texture_variable, resource_view *, void *) {
   return false;
}

bool is_non_preset_ini_name(const std::wstring &name) {
   return _wcsicmp(name.c_str(), L"PrismShade.ini") == 0
       || _wcsicmp(name.c_str(), L"PrismShadeEngine.ini") == 0
       || _wcsicmp(name.c_str(), L"PrismShadeEngine2.ini") == 0
       || _wcsicmp(name.c_str(), L"Session.ini") == 0;
}

std::wstring normalized_path_string(const std::filesystem::path &path) {
   std::wstring text = path.lexically_normal().wstring();
   for (wchar_t &ch : text) {
      if (ch == L'/') ch = L'\\';
   }
   while (text.size() > 3 && text.back() == L'\\') {
      text.pop_back();
   }
   return text;
}

bool same_path_ci(const std::filesystem::path &left, const std::filesystem::path &right) {
   const std::wstring a = normalized_path_string(left);
   const std::wstring b = normalized_path_string(right);
   return !a.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0;
}

bool managed_kit_profile_root(const std::filesystem::path &kit_dir, std::filesystem::path &profile_root) {
   wchar_t local_appdata[32768]{};
   const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", local_appdata,
      static_cast<DWORD>(std::size(local_appdata)));
   if (length == 0 || length >= std::size(local_appdata)) {
      return false;
   }
   const std::filesystem::path root = std::filesystem::path(local_appdata) / L"PrismShade";
   if (!same_path_ci(kit_dir, root / L"kit")) {
      return false;
   }
   profile_root = root;
   return true;
}

std::string format_engine_preset_path(const std::filesystem::path &kit_dir, const std::filesystem::path &preset_path) {
   const std::wstring kit_norm = normalized_path_string(kit_dir);
   const std::wstring preset_norm = normalized_path_string(preset_path);
   if (!kit_norm.empty() && preset_norm.size() > kit_norm.size() + 1
       && _wcsnicmp(preset_norm.c_str(), kit_norm.c_str(), kit_norm.size()) == 0
       && preset_norm[kit_norm.size()] == L'\\') {
      const std::filesystem::path relative(preset_norm.substr(kit_norm.size() + 1));
      std::string rel = relative.u8string();
      std::replace(rel.begin(), rel.end(), '/', '\\');
      return ".\\" + rel;
   }
   return preset_path.u8string();
}

void write_text_atomic(const std::filesystem::path &dst, const std::string &content) {
   std::filesystem::path temp = dst;
   temp += L".tmp";
   {
      std::ofstream out(temp, std::ios::binary | std::ios::trunc);
      if (!out) return;
      out.write(content.data(), static_cast<std::streamsize>(content.size()));
      out.flush();
      if (!out) return;
   }
   if (MoveFileExW(temp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
      std::error_code ec;
      std::filesystem::remove(temp, ec);
      std::ofstream fallback(dst, std::ios::binary | std::ios::trunc);
      if (fallback) fallback.write(content.data(), static_cast<std::streamsize>(content.size()));
   }
}

void copy_file_atomic(const std::filesystem::path &src, const std::filesystem::path &dst) {
   if (same_path_ci(src, dst)) return;
   std::filesystem::path temp = dst;
   temp += L".tmp";
   std::error_code ec;
   if (std::filesystem::copy_file(src, temp, std::filesystem::copy_options::overwrite_existing, ec) && !ec) {
      if (MoveFileExW(temp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
         return;
      }
      std::filesystem::remove(temp, ec);
   }
   std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
}

void persist_active_preset(const std::filesystem::path &preset_path, bool update_selection) {
   if (preset_path.empty()) return;
   const std::filesystem::path &config_path = host().config_path;
   if (config_path.empty()) return;

   const std::filesystem::path kit_dir = config_path.parent_path();
   if (update_selection) {
      const std::string formatted = format_engine_preset_path(kit_dir, preset_path);
      prism::set_config_value(nullptr, "GENERAL", "PresetPath", formatted.c_str());
   }

   // Mirror preset selection and saved preset edits straight into the persistent
   // profile store when running from the managed kit, so crashes, force-closes,
   // and rebuilds never lose the chosen preset or its tweaked values.
   std::filesystem::path profile_root;
   if (!managed_kit_profile_root(kit_dir, profile_root)) {
      return;
   }
   const std::wstring filename = preset_path.filename().wstring();
   const std::wstring ext = preset_path.extension().wstring();
   if (filename.empty() || _wcsicmp(ext.c_str(), L".ini") != 0 || is_non_preset_ini_name(filename)) {
      return;
   }

   const std::filesystem::path store = profile_root / L"presets";
   std::error_code ec;
   std::filesystem::create_directories(store, ec);
   if (std::filesystem::is_regular_file(preset_path, ec) && !ec) {
      copy_file_atomic(preset_path, store / filename);
   }
   if (update_selection) {
      write_text_atomic(store / L"preset-path.txt", preset_path.filename().u8string() + "\n");
   }
}

bool effect_runtime::get_current_preset_path(char *path, std::size_t *size) {
   if (host().runtime == nullptr) {
      return false;
   }

   const std::string preset = host().runtime->preset_path().u8string();

   return copy_string(preset, path, size);
}

void effect_runtime::set_current_preset_path(const char *path) {
   if (host().runtime == nullptr || path == nullptr) {
      return;
   }

   std::string errors;
   const std::filesystem::path target = std::filesystem::u8path(path);
   if (host().runtime->load_preset(target, &errors)) {
      persist_active_preset(target, true);
   }
   // Fast startup only compiles the active preset's effects; switching preset
   // has to ask the loader to compile the newly named ones.
   if (host().runtime->settings().skip_loading_disabled_effects) {
      host().runtime->reload();
   }
}

void effect_runtime::save_current_preset() {
   if (host().runtime == nullptr || host().runtime->preset_path().empty()) {
      return;
   }

   std::string errors;
   const std::filesystem::path active = host().runtime->preset_path();
   if (host().runtime->save_preset(active, &errors)) {
      persist_active_preset(active, false);
   }
}

void effect_runtime::reload_effect_next_frame(const effect_technique *) {
   if (host().runtime != nullptr) {
      host().runtime->reload();
   }
}

bool effect_runtime::get_effects_state() const {
   return host().runtime != nullptr && host().runtime->effects_enabled();
}

void effect_runtime::set_effects_state(bool enabled) {
   if (host().runtime != nullptr) {
      host().runtime->set_effects_enabled(enabled);
   }
   tell_overlay_driver_depth(!enabled);
}

bool effect_runtime::open_overlay(bool, input_source) {
   return false;
}

bool effect_runtime::is_key_down(std::uint32_t key) {
   return key < 256 && (GetAsyncKeyState(static_cast<int>(key)) & 0x8000) != 0;
}

bool effect_runtime::is_key_pressed(std::uint32_t key) {
   return key < 256 && (GetAsyncKeyState(static_cast<int>(key)) & 0x0001) != 0;
}

void effect_runtime::save_screenshot(const char *) {}

void effect_runtime::update_texture_bindings(const char *, resource_view, resource_view) {}

HWND effect_runtime::get_hwnd() const {
   return host().window;
}

device *effect_runtime::get_device() {
   return host().api_device.get();
}

command_queue *effect_runtime::get_command_queue() {
   return host().api_queue.get();
}

}  // namespace api

namespace compat {

void attach(HWND window, ID3D11Device *device, ID3D11DeviceContext *context, MSEffectRuntime *runtime,
            const std::filesystem::path &config_path) {
   host().window = window;
   host().device = device;
   host().context = context;
   host().runtime = runtime;
   host().api_device = std::make_unique<api::device>(device);
   host().api_queue = std::make_unique<api::command_queue>(context);
   static api::effect_runtime runtime_object;
   host().api_runtime = &runtime_object;
   host().config_path = config_path;
   host().config_loaded = false;
   // A missing or unreadable file leaves the defaults, but it is said in the log
   // instead of looking like a configuration that simply has no keys.
   reload_config_if_changed();
   tell_overlay_driver_depth(!(runtime != nullptr && runtime->effects_enabled()));
}

void detach() {
   host().runtime = nullptr;
   host().api_runtime = nullptr;
   host().api_device.reset();
   host().api_queue.reset();
   host().device.Reset();
   host().context.Reset();
   host().window = nullptr;
}

api::effect_runtime *runtime() {
   return host().api_runtime;
}

MSEffectRuntime *engine_runtime() {
   return host().runtime;
}

HWND window() {
   return host().window;
}

ID3D11Device *device() {
   return host().device.Get();
}

std::uint32_t overlay_key() {
   reload_config_if_changed();
   std::string stored = host().config.get("INPUT", "KeyOverlay");

   if (!stored.empty()) {
      std::uint32_t key = static_cast<std::uint32_t>(std::strtoul(stored.c_str(), nullptr, 10));

      if (key != 0) {
         return key;
      }
   }

   // One default for the add-on: the key action table's fallback.
   return prismshade::menu::key_action_info(
      static_cast<std::size_t>(prismshade::menu::KeyAction::overlay)).fallback.key;
}

}  // namespace compat

}  // namespace prism


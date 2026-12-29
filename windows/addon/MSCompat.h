#pragma once

// The small part of PrismShade's add-on API the PrismShade menu uses, backed by
// the Direct3D 11 engine instead of PrismShade. The menu sources are unchanged:
// they include this header through MSMenuImGui.h, and every call lands on the
// engine, the ImGui host or the configuration file.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include <windows.h>

#include <d3d11.h>

#define PRISM_HOST_API_VERSION 20

class MSEffectRuntime;

namespace prism {

namespace api {

enum class format : std::uint32_t {
   unknown = 0,
   r8g8b8a8_unorm,
   r32_typeless,
   r32_sint,
   r32_uint,
};

enum class device_api : std::uint32_t {
   d3d11,
};

enum class input_source : std::uint32_t {
   keyboard,
   mouse,
};

enum class memory_heap : std::uint32_t {
   default_,
};

enum class resource_usage : std::uint32_t {
   shader_resource = 1,
   render_target = 2,
};

struct resource {
   std::uintptr_t handle = 0;
};

struct resource_view {
   std::uintptr_t handle = 0;
};

struct effect_technique {
   std::uintptr_t handle = 0;

   effect_technique() = default;
   explicit effect_technique(std::uintptr_t value) : handle(value) {}
};

struct effect_uniform_variable {
   std::uintptr_t handle = 0;

   effect_uniform_variable() = default;
   explicit effect_uniform_variable(std::uintptr_t value) : handle(value) {}
};

struct effect_texture_variable {
   std::uintptr_t handle = 0;
};

struct resource_desc {
   resource_desc() = default;
   resource_desc(std::uint32_t width, std::uint32_t height, std::uint16_t depth, std::uint16_t array_size,
                 format value, std::uint16_t mip_levels, memory_heap heap, resource_usage usage)
      : width(width), height(height), depth(depth), array_size(array_size), value(value),
        mip_levels(mip_levels), heap(heap), usage(usage) {}

   std::uint32_t width = 0;
   std::uint32_t height = 0;
   std::uint16_t depth = 1;
   std::uint16_t array_size = 1;
   format value = format::unknown;
   std::uint16_t mip_levels = 1;
   memory_heap heap = memory_heap::default_;
   resource_usage usage = resource_usage::shader_resource;
};

struct subresource_data {
   const void *data = nullptr;
   std::uint32_t row_pitch = 0;
   std::uint32_t slice_pitch = 0;
};

struct resource_view_desc {
   resource_view_desc() = default;
   explicit resource_view_desc(format value) : value(value) {}
   format value = format::unknown;
};

class device {
public:
   explicit device(ID3D11Device *device) : device_(device) {}

   device_api get_api() const { return device_api::d3d11; }
   void *get_native() const { return device_; }
   bool create_resource(const resource_desc &desc, const subresource_data *initial, resource_usage usage,
                        resource *out);
   void destroy_resource(resource value);
   bool create_resource_view(resource value, resource_usage usage, const resource_view_desc &desc,
                             resource_view *out);
   void destroy_resource_view(resource_view value);
   resource get_resource_from_view(resource_view value) const;

private:
   ID3D11Device *device_ = nullptr;
};

class command_queue {
public:
   command_queue() = default;
   explicit command_queue(ID3D11DeviceContext *context) : context_(context) {}
   void *get_native() const { return context_; }

private:
   ID3D11DeviceContext *context_ = nullptr;
};

class command_list {};

class effect_runtime {
public:
   using technique_callback = void (*)(effect_runtime *, effect_technique, void *);
   using uniform_callback = void (*)(effect_runtime *, effect_uniform_variable, void *);
   using texture_callback = void (*)(effect_runtime *, effect_texture_variable, void *);

   void enumerate_techniques(const char *effect_name, technique_callback callback, void *user_data);
   void enumerate_uniform_variables(const char *effect_name, uniform_callback callback, void *user_data);
   void enumerate_texture_variables(const char *effect_name, texture_callback callback, void *user_data);

   effect_technique find_technique(const char *effect_name, const char *technique_name);
   effect_texture_variable find_texture_variable(const char *effect_name, const char *variable_name);

   bool get_technique_name(effect_technique technique, char *name, std::size_t *size);
   bool get_technique_effect_name(effect_technique technique, char *name, std::size_t *size);
   bool get_technique_state(effect_technique technique);
   void set_technique_state(effect_technique technique, bool enabled);
   void reorder_techniques(std::size_t count, const effect_technique *techniques);

   bool get_uniform_variable_name(effect_uniform_variable variable, char *name, std::size_t *size);
   void get_uniform_variable_type(effect_uniform_variable variable, format *type, std::uint32_t *rows,
                                  std::uint32_t *columns, std::uint32_t *array_length);
   void get_uniform_value_float(effect_uniform_variable variable, float *values, std::size_t count);
   void get_uniform_value_int(effect_uniform_variable variable, std::int32_t *values, std::size_t count);
   void get_uniform_value_uint(effect_uniform_variable variable, std::uint32_t *values, std::size_t count);
   void get_uniform_value_bool(effect_uniform_variable variable, bool *values, std::size_t count);
   void set_uniform_value_float(effect_uniform_variable variable, const float *values, std::size_t count);
   void set_uniform_value_int(effect_uniform_variable variable, const std::int32_t *values, std::size_t count);
   void set_uniform_value_uint(effect_uniform_variable variable, const std::uint32_t *values, std::size_t count);
   void set_uniform_value_bool(effect_uniform_variable variable, const bool *values, std::size_t count);
   void reset_uniform_value(effect_uniform_variable variable);

   bool get_annotation_bool_from_uniform_variable(effect_uniform_variable variable, const char *name,
                                                   bool *values, std::size_t count);
   bool get_annotation_float_from_uniform_variable(effect_uniform_variable variable, const char *name,
                                                    float *values, std::size_t count);
   bool get_annotation_int_from_uniform_variable(effect_uniform_variable variable, const char *name,
                                                  std::int32_t *values, std::size_t count);
   bool get_annotation_uint_from_uniform_variable(effect_uniform_variable variable, const char *name,
                                                   std::uint32_t *values, std::size_t count);
   bool get_annotation_string_from_uniform_variable(effect_uniform_variable variable, const char *name,
                                                     char *value, std::size_t *size);

   bool get_annotation_bool_from_technique(effect_technique technique, const char *name, bool *values,
                                            std::size_t count);
   bool get_annotation_string_from_technique(effect_technique technique, const char *name, char *value,
                                              std::size_t *size);

   bool get_annotation_string_from_texture_variable(effect_texture_variable variable, const char *name,
                                                     char *value, std::size_t *size);
   bool get_texture_binding(effect_texture_variable variable, resource_view *view, void *sampler);

   bool get_current_preset_path(char *path, std::size_t *size);
   void set_current_preset_path(const char *path);
   void save_current_preset();
   void reload_effect_next_frame(const effect_technique *technique);

   bool get_effects_state() const;
   void set_effects_state(bool enabled);
   bool open_overlay(bool open, input_source source);

   bool is_key_down(std::uint32_t key);
   bool is_key_pressed(std::uint32_t key);
   void save_screenshot(const char *path);
   void update_texture_bindings(const char *semantic, resource_view view, resource_view sampler);
   HWND get_hwnd() const;   device *get_device();
   command_queue *get_command_queue();
};

}  // namespace api

enum class addon_event {
   init_effect_runtime,
   destroy_effect_runtime,
   prism_overlay,
   prism_begin_effects,
   advanced_open_overlay,
   prism_set_effects_state,
};

namespace log {
enum class level {
   info,
   warning,
   error,
};

void message(level value, const char *text);
}  // namespace log

bool register_addon(HMODULE addon_module, HMODULE host_module);
void unregister_addon(HMODULE addon_module, HMODULE host_module);

template <addon_event Event, typename Function>
bool register_event(Function) {
   return true;
}

template <addon_event Event, typename Function>
void unregister_event(Function) {}

bool register_overlay(const char *title, void (*draw)(api::effect_runtime *runtime));
void unregister_overlay(const char *title, void (*draw)(api::effect_runtime *runtime));

bool get_config_value(api::effect_runtime *runtime, const char *section, const char *key, char *value,
                      std::size_t *size);
bool get_config_value(api::effect_runtime *runtime, const char *section, const char *key, bool &value);
bool set_config_value(api::effect_runtime *runtime, const char *section, const char *key,
                      const char *value);
bool set_config_value(api::effect_runtime *runtime, const char *section, const char *key, bool value);
bool get_host_base_path(char *path, std::size_t *size);

namespace compat {

void attach(HWND window, ID3D11Device *device, ID3D11DeviceContext *context, MSEffectRuntime *runtime,
            const std::filesystem::path &config_path);
void detach();
api::effect_runtime *runtime();
MSEffectRuntime *engine_runtime();
HWND window();
ID3D11Device *device();
std::uint32_t overlay_key();

}  // namespace compat

}  // namespace prism

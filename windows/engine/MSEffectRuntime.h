#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <d3d11.h>

// The Direct3D 11 render half: builds compiled effects into device resources,
// keeps their textures, samplers, constant buffers and pass state, applies
// PrismShade presets, and runs enabled techniques on the frame the host supplies.
//
// The host owns the device, the swap chain and the present call. It hands this
// runtime the colour texture that was just presented and, when it has one, the
// depth texture. The runtime copies the colour once per frame, binds that copy
// as the effects' COLOR semantic, binds the supplied depth as their DEPTH
// semantic, and draws every enabled technique in preset order.

struct MSEffectTechniqueInfo {
   std::string name;
   std::string effect_file;
   bool enabled = false;
};

// A uniform as the menu reads it: type, shape, and the annotations that decide
// its widget. `handle` stays valid until effects reload.
enum class MSEffectValueType {
   boolean,
   signed_integer,
   unsigned_integer,
   floating,
};

enum class MSEffectAnnotationKind {
   boolean,
   signed_integer,
   unsigned_integer,
   floating,
   string,
};

struct MSEffectAnnotationView {
   std::string name;
   MSEffectAnnotationKind kind = MSEffectAnnotationKind::string;
   std::string text;
   bool boolean = false;
   int32_t integer = 0;
   uint32_t unsigned_integer = 0;
   float floating = 0.0f;
};

struct MSEffectUniformView {
   uint64_t handle = 0;
   std::string name;
   std::string effect_file;
   MSEffectValueType type = MSEffectValueType::floating;
   uint32_t rows = 1;
   uint32_t columns = 1;
   uint32_t array_length = 0;
   uint32_t components = 1;
};

struct MSEffectUniformEntry {
   MSEffectUniformView view;
   std::vector<MSEffectAnnotationView> annotations;
};

struct MSEffectTechniqueView {
   uint64_t handle = 0;
   std::string name;
   std::string effect_file;
   bool enabled = false;
   bool hidden = false;
};

// The camera a frame was drawn with, handed in by the host. `world_to_view`
// is a row-major 3x4 view matrix; only the projection numbers cross into the
// effects as the measured vertical field of view.
struct MSEffectCamera {
   bool valid = false;
   float world_to_view[12] = {};
   float projection_x = 0.0f;
   float projection_y = 0.0f;
   float near_plane = 0.0f;
   float vertical_fov_radians = 0.0f;
   float aspect = 0.0f;
};

struct MSEffectRuntimeSettings {
   std::vector<std::filesystem::path> effect_search_paths;
   std::vector<std::filesystem::path> texture_search_paths;
   std::filesystem::path preset_path;
   std::filesystem::path intermediate_cache_path;
   std::vector<std::pair<std::string, std::string>> definitions;
   // Frame colour format handed to effects as BUFFER_COLOR_FORMAT/SPACE/BIT_DEPTH.
   // Defaults match the overlay's B8G8R8A8_UNORM target using ReShade's
   // api::format numbering: b8g8r8a8_unorm (87), sRGB colour space, 8 bits.
   uint32_t color_format = 87;
   uint32_t color_space = 1;
   uint32_t color_bit_depth = 8;
   // PrismShade's Performance Mode: initialised uniforms become constants.
   bool performance_mode = false;
   // Only compile effects named in the preset; the rest of the installed
   // library loads on demand when the menu asks for it.
   bool skip_loading_disabled_effects = false;
};

class MSEffectRuntime {
public:
   MSEffectRuntime();
   ~MSEffectRuntime();

   MSEffectRuntime(const MSEffectRuntime &) = delete;
   MSEffectRuntime &operator=(const MSEffectRuntime &) = delete;

   bool initialize(ID3D11Device *device, ID3D11DeviceContext *context, std::string *errors = nullptr);
   void shutdown();

   void set_settings(MSEffectRuntimeSettings settings);
   MSEffectRuntimeSettings settings() const;
   // PrismShade's Performance Mode switch: the next effect load folds initialised
   // uniforms into constants.
   void set_performance_mode(bool enabled);
   // Fast startup switch: the next effect load compiles only the active preset's
   // effect files when enabled.
   void set_skip_loading_disabled_effects(bool enabled);
   // Reads [GENERAL] EffectSearchPaths, TextureSearchPaths, PresetPath,
   // PreprocessorDefinitions and PerformanceMode from a PrismShadeEngine.ini, resolving
   // relative paths against the file's folder.
   bool load_settings_ini(const std::filesystem::path &path, std::string *errors = nullptr);

   // Scans the effect search paths, compiles every .fx for this frame size and
   // builds its device resources. Errors from one effect do not stop the rest;
   // the combined text is returned and kept for last_errors().
   bool load_effects(uint32_t width, uint32_t height, std::string *errors = nullptr);
   // Drops every cached view of the frame's textures. A swap chain cannot be
   // resized while one of them is alive.
   void release_frame_targets();

   bool effects_ready() const;
   // True while the background compile is running. Safe from the render thread:
   // the values are atomics and do not touch the effect vectors.
   bool compiling() const;
   uint32_t compile_remaining() const;
   uint32_t compile_total() const;
   // Requests a fresh load at the current frame size; existing effects stay
   // until the new load commits.
   void reload();
   bool take_reload_request();
   // Cooperatively cancels an in-flight load_effects() compile so shutdown can
   // join the background loader cleanly without hanging or detaching.
   void cancel_load();

   bool effects_enabled() const;
   void set_effects_enabled(bool enabled);
   // Overlay state the ui_open / overlay_active / overlay_hovered sources read.
   void set_overlay_state(bool open, bool active, bool hovered);
   void set_screenshot_active(bool active);

   // Clip planes the depth encode uses. Valid only when near > 0 and far >
   // near; an invalid pair is ignored. Defaults are 0.1 and 3000.
   void set_clip_planes(float near_plane, float far_plane);
   void clip_planes(float *near_plane, float *far_plane) const;

   // PrismShadeRealDepth (default off) and PrismShadeMeasuredFov (default on),
   // also read from the preset's unnamed section.
   void set_real_depth(bool enabled);
   bool real_depth() const;
   void set_measured_fov(bool enabled);
   bool measured_fov() const;

   // The measured camera. `degrees` is the vertical field of view; the near
   // plane and aspect are readout only. Non-finite or non-positive values are
   // ignored.
   void set_measured_camera(float degrees, float near_plane, float aspect);
   void measured_camera(float *degrees, float *near_plane, float *aspect) const;
   // The vertical FOV in force, or zero when not following the camera.
   float applied_field_of_view() const;

   // The frame's camera. A valid one also feeds the measured FOV: its vertical
   // angle is accepted only in (5, 175) degrees, with a positive near plane
   // and aspect.
   void set_frame_camera(const MSEffectCamera &camera);
   MSEffectCamera frame_camera() const;

   // Steady effects: smooths what runs of noisy depth-reading techniques added
   // to the image. Off by default. steady_status() is the menu's status line.
   void set_steady_effects(bool enabled);
   bool steady_effects() const;
   std::string steady_status() const;

   // The colour texture is the one just presented (the host's back buffer or
   // its copy). The depth texture is optional. `time_seconds` is seconds since
   // the engine started, `delta_seconds` the last frame's duration.
   // `motion_vectors` is optional: an R16G16_FLOAT/R32G32_FLOAT UV-space
   // prevUV - currUV texture from the host camera pass, bound as the MOTION
   // semantic for temporal effects (ray tracing, accumulation).
   void render(ID3D11Texture2D *color, ID3D11Texture2D *depth, double time_seconds,
               double delta_seconds, uint64_t frame_count,
               ID3D11Texture2D *motion_vectors = nullptr);
   // Marks the next render as the under-UI scene: its colour is linear (HDR
   // scene target) while effects are authored against the display-referred back
   // buffer, so the chain is fed an sRGB-encoded copy and its result is decoded
   // back to linear. Consumed by exactly one render call; the over-UI paths
   // never set it.
   void set_scene_colour_linear(bool linear);

   std::vector<MSEffectTechniqueInfo> techniques() const;
   bool set_technique_enabled(const std::string &technique, const std::string &effect_file, bool enabled);

   // Introspection for the menu. Handles are stable until the effects reload.
   std::size_t uniform_count() const;
   bool uniform_at(std::size_t index, MSEffectUniformView *view,
                   std::vector<MSEffectAnnotationView> *annotations = nullptr) const;
   // Every uniform of one effect file, in one locked pass. The menu's settings
   // drawer uses this instead of uniform_count()/uniform_at() which scans all
   // effects for every index.
   std::vector<MSEffectUniformEntry> uniforms_for_effect(const std::string &effect_file) const;
   // Direct handle lookups for hosts: uniform_at()/technique_at() scan by index,
   // which turns per-property menu queries into a linear scan over everything.
   bool uniform_by_handle(uint64_t handle, MSEffectUniformView *view) const;
   bool technique_by_handle(uint64_t handle, MSEffectTechniqueView *view) const;
   // True when any enabled technique's effect samples the DEPTH semantic. The
   // overlay uses this to skip interpolated Presents while a depth-reading
   // effect is on: a 0.5 cross-fade has no matching depth frame.
   bool uses_depth() const;
   // True when an enabled technique samples the MOTION semantic.  The overlay
   // uses this to drive the hardware DXR pass for the ray tracing technique.
   bool uses_motion() const;
   // Bitmask of Hardware DXR layers consumed by currently enabled techniques:
   //   bit 0 (1): RAYTRACE (specular reflections)
   //   bit 1 (2): RAYTRACE_GI (diffuse GI + contact AO)
   uint32_t uses_raytrace_mask() const;
   // True when an enabled technique samples RAYTRACE or RAYTRACE_GI.
   bool uses_raytrace() const;
   // Binds the host's hardware ray traced reflection texture (premultiplied
   // colour in RGB, hit confidence in A) to the RAYTRACE semantic and drives
   // source="raytrace" / source="raytracesize" uniforms. Pass null when off.
   void set_raytrace_texture(ID3D11Texture2D *texture);
   // Binds the host's hardware ray traced diffuse GI (RGB) + contact AO (A)
   // texture to the RAYTRACE_GI semantic and drives source="raytrace_gi".
   void set_raytrace_gi_texture(ID3D11Texture2D *texture);
   bool uniform_handle(std::size_t index, uint64_t *handle) const;
   bool uniform_annotations(uint64_t handle, std::vector<MSEffectAnnotationView> *annotations) const;
   bool get_uniform_bytes(uint64_t handle, void *data, std::size_t bytes) const;
   bool set_uniform_bytes(uint64_t handle, const void *data, std::size_t bytes);
   bool reset_uniform(uint64_t handle);

   std::size_t technique_count() const;
   bool technique_at(std::size_t index, MSEffectTechniqueView *view,
                     std::vector<MSEffectAnnotationView> *annotations = nullptr) const;
   bool technique_annotations(uint64_t handle, std::vector<MSEffectAnnotationView> *annotations) const;
   bool set_technique_enabled_handle(uint64_t handle, bool enabled);
   bool move_technique(uint64_t handle, uint64_t target_handle);
   bool set_technique_order(const uint64_t *handles, std::size_t count);

   std::filesystem::path preset_path() const;
   bool set_preset_path(const std::filesystem::path &path, std::string *errors = nullptr);

   bool load_preset(const std::filesystem::path &path, std::string *errors = nullptr);
   bool save_preset(const std::filesystem::path &path, std::string *errors = nullptr) const;
   bool preset_loaded() const;

   uint32_t frame_width() const;
   uint32_t frame_height() const;
   uint64_t frames_rendered() const;
   uint32_t techniques_rendered_last_frame() const;
   std::string last_errors() const;

private:
   struct Impl;
   std::unique_ptr<Impl> impl_;
};

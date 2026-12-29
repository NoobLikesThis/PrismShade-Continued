#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include <d3d11.h>
#include <dxgi.h>

// Steady effects: smooths what a run of noisy depth-reading effects added to
// the scene, without changing the effects or the preset.
//
// The host wraps one run of effects with begin() and finish():
//
//   begin()   copies the scene as it was before the run, prepares the run's
//             textures and history, and remembers the run key.
//   finish()  rebuilds the run's contribution from that copy and the scene,
//             smooths it (separable weighted box, then a reprojected temporal
//             blend when a camera is known), and writes it back over the scene.
//
// The contribution is demodulated per channel against the colour underneath,
// (after - before) / (before + 0.05), so a darkening is the same fraction on
// every surface and averaging never carries one surface's colour onto the
// next. It is rebuilt as before + smoothed * (before + 0.05).
//
// Alpha is never smoothed and never written back: the apply pass writes RGB
// only, and the internal textures use alpha to carry view distance.
//
// Depth is reversed-Z with no far plane: a pixel at view distance z holds
// near / z, and sky holds 0. Depth is optional; without it every pixel counts
// as sky, so only the colour weight separates neighbours (the reference spec
// assumes depth is present). A supplied depth texture is viewed with the SRV
// format its own format maps to (R32_FLOAT for D32, R24_UNORM_X8_TYPELESS for
// D24S8, R16_UNORM for D16); one that is multisampled or cannot be viewed
// reads as sky too.

// One frame of camera data for temporal reprojection. `world_to_view` is the
// view matrix's first three rows, row-major, each row (x, y, z, translation):
// element [row * 4 + column], so the fourth column is the translation.
struct MSSteadyCamera {
   bool valid = false;
   float world_to_view[12] = {};
   float projection_x = 0.0f;
   float projection_y = 0.0f;
   float near_plane = 0.0f;
   float vertical_fov_radians = 0.0f;
   float aspect = 0.0f;
};

// The GPU constant layout the kernels read. The HLSL cbuffer in MSSteady.cpp
// declares the same fields in the same order; both sides are kept honest by
// the static_assert below and in the test.
struct MSSteadyConstants {
   float scene_width;
   float scene_height;
   float depth_width;
   float depth_height;
   int32_t reach;
   int32_t temporal;
   float depth_tolerance;
   float color_tolerance;
   float demodulation_floor;
   float history_weight;
   float sky_distance;
   float current_near;
   float current_view[3][4];
   float previous_view[3][4];
   float current_projection_x;
   float current_projection_y;
   float previous_projection_x;
   float previous_projection_y;
};

static_assert(sizeof(MSSteadyConstants) == 160, "MSSteadyConstants must match the HLSL cbuffer layout");
static_assert(offsetof(MSSteadyConstants, current_view) == 48, "current_view must start at 48 bytes");
static_assert(offsetof(MSSteadyConstants, previous_view) == 96, "previous_view must start at 96 bytes");
static_assert(offsetof(MSSteadyConstants, current_projection_x) == 144,
              "current_projection must start at 144 bytes");

// Tuning values the kernels are built with.
inline constexpr float MSSteadyHistoryWeight = 0.8f;
inline constexpr float MSSteadyDemodulationFloor = 0.05f;
inline constexpr float MSSteadyDepthTolerance = 0.02f;
inline constexpr float MSSteadyColorTolerance = 0.25f;
inline constexpr float MSSteadySkyDistance = 60000.0f;

class MSSteady {
public:
   MSSteady();
   ~MSSteady();

   MSSteady(const MSSteady &) = delete;
   MSSteady &operator=(const MSSteady &) = delete;

   // Compiles the kernels and creates the shared GPU state. The device and
   // context must outlive the object. Returns false and leaves ready() false
   // when a kernel or a shared resource cannot be made; problem() says why.
   bool initialize(ID3D11Device *device, ID3D11DeviceContext *context);
   // Releases every GPU object. History and runs are dropped; the object can
   // be initialized again.
   void shutdown();

   // True when the kernels are compiled and the shared state exists.
   bool ready() const;
   // The last failure, or empty. A failure stays until reset() or a fresh
   // initialize().
   const std::string &problem() const;
   // Whether the last successful finish() blended history over time.
   bool last_temporal() const;

   // Drops every run's history: the next finish is spatial only, and temporal
   // resumes the frame after that.
   void reset();

   // Drops every run's references to the presented colour texture and its
   // views. A swap chain cannot be resized while a view of a back buffer is
   // alive, so the host calls this before ResizeBuffers; history textures stay.
   void release_scene_references();

   // Releases the textures of runs older than the last `run_count` begins: the
   // runs this frame did not use. A later stage or preset must not inherit
   // their history, and the textures are the expensive part.
   void trim(uint32_t run_count);

   // Starts a run. `group` is the run index inside this frame, `group_key` the
   // FNV-1a key of the run's techniques (a changed key clears that run's
   // history), `scene` the colour texture the effects write, and
   // `pattern_pixels` the effect's noise period (4 or 8; reach is
   // clamp(pattern_pixels / 2, 1, 4)). The scene must be single-sampled, a
   // render target, shader-viewable, and a format the apply pipeline is built
   // for (RGBA8, BGRA8 and their sRGB forms, RGB10A2, RGBA16F). Returns false
   // when the run cannot be prepared - bad texture, size or format, or an
   // allocation failure - and the caller must then skip finish() for this run
   // and leave the effects' output as it is.
   bool begin(uint32_t group, uint64_t group_key, ID3D11Texture2D *scene, uint32_t width,
              uint32_t height, DXGI_FORMAT format, uint32_t pattern_pixels);

   // Smooths the run begun with begin() and writes the result back into
   // `scene`. `depth` is the game's raw reversed-Z depth for this frame, or
   // nullptr; `camera` is this frame's camera, or nullptr when none is known.
   // Returns false when the run was not begun, the scene changed, or a pass
   // could not be prepared. History is stored for the next frame on success.
   bool finish(uint32_t group, ID3D11Texture2D *scene, ID3D11Texture2D *depth,
               const MSSteadyCamera *camera);

private:
   struct Impl;
   std::unique_ptr<Impl> impl_;
};

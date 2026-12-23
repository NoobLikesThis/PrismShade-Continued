#pragma once

#include <cstdint>

// CPU half of the camera-driven motion vector pass (slice 2).
//
// Depth convention: paired Roblox depth is reversed-Z with an infinite far
// plane. Near maps to 1.0, far/sky maps to 0.0, and view distance for a depth
// d > 0 is near / d.
//
// Motion vector convention: UV-space delta prevUV - currUV, with +X right and
// +Y down (D3D texture UV space). A positive X vector means the current pixel's
// world position projected to the right of where it is now in the previous
// frame (camera turned right / moved right). This is the backward reprojection
// vector both Streamline motion vectors and FidelityFX FSR 3.1 frame
// interpolation consume after their scale factor is applied.
//
// Camera-only vectors handle static geometry and camera turns (including the
// skybox via a pure rotational ray). Moving characters/objects need the
// backend's optical flow until per-object engine motion vectors exist.
namespace prismshade::windows {

constexpr float kMotionVectorSkyDepth = 1.0e-6f;
// Reset thresholds for CameraHistory. Roblox units are studs; a teleport or cut
// moves the camera far more than a normal frame, and a 250 ms gap means the
// previous frame is too old to reproject against.
constexpr float kCameraMaxTranslationStep = 64.0f;
constexpr float kCameraMaxRotationStepDegrees = 60.0f;
constexpr float kCameraMaxFovStepDegrees = 30.0f;
constexpr std::uint64_t kCameraMaxFrameGapMs = 250;

struct CameraInput {
   bool valid = false;
   float world_to_view[12]{};  // 3x4 column-vector view: rows right/up/back + translation
   float projection_x = 0.0f;
   float projection_y = 0.0f;
   float near_plane = 0.0f;
   float vertical_fov_radians = 0.0f;
   float aspect = 0.0f;
};

struct CameraState {
   bool valid = false;
   CameraInput input{};
   // Row-major 4x4 matrices, column-vector convention (clip = matrix * world).
   float view_proj[16]{};
   float inv_view_proj[16]{};
   float position[3]{};
   float right[3]{};
   float up[3]{};
   float back[3]{};
   std::uint64_t sequence = 0;
   std::uint64_t timestamp_ms = 0;
};

// Per-frame constants consumed by the D3D11 MV pass and the D3D12 debug shader.
struct MotionVectorFrame {
   bool reset = true;
   bool has_depth = false;
   bool current_valid = false;
   bool previous_valid = false;
   float current_inv_view_proj[16]{};
   float previous_view_proj[16]{};
};

// 1 Hz diagnostics: why frames reset and whether the live stub camera's
// matrices reproduce their own screen coordinates.
struct MotionVectorDiagnostics {
   std::uint64_t frames = 0;
   std::uint64_t resets = 0;
   std::uint64_t reset_first = 0;
   std::uint64_t reset_resize = 0;
   std::uint64_t reset_no_depth = 0;
   std::uint64_t reset_no_camera = 0;
   std::uint64_t reset_gap = 0;
   std::uint64_t reset_teleport = 0;
   std::uint64_t reset_angle = 0;
   std::uint64_t reset_fov = 0;
   std::uint64_t camera_valid_frames = 0;
   std::uint64_t camera_missing_frames = 0;
   std::uint64_t depth_missing_frames = 0;
   std::uint64_t last_reset_sequence = 0;
   std::uint64_t last_gap_ms = 0;
   float last_translation = 0.0f;
   float last_rotation_deg = 0.0f;
   float last_fov_step_deg = 0.0f;
   // Identity check against the real stub camera:
   // maxabs(viewProj * invViewProj - I), and |prevUV-currUV| when previous ==
   // current at screen centre, top-centre and skybox centre.
   float identity_max_error = 0.0f;
   float identity_center = 0.0f;
   float identity_top = 0.0f;
   float identity_sky = 0.0f;
};

bool build_camera_state(const CameraInput &input, std::uint64_t sequence, std::uint64_t timestamp_ms,
   CameraState &out);
bool invert_matrix4(const float input[16], float output[16]);
bool project_to_uv(const float view_proj[16], const float world[4], float &u, float &v);
// Mirrors the D3D11 MV shader exactly. Returns false when the point cannot be
// projected into the previous frame (behind the camera / degenerate).
bool reproject_pixel_to_uv(const MotionVectorFrame &frame, float u, float v, float depth,
   float &previous_u, float &previous_v);
// prevUV - currUV in UV units. Zero on reset, missing depth, invalid camera, or
// when the pixel's previous position is behind the previous camera.
void motion_vector_for_pixel(const MotionVectorFrame &frame, float u, float v, float depth,
   float &mv_x, float &mv_y);

class CameraHistory {
public:
   // Only advances camera history when new_colour is true; duplicate/paused
   // draws return the previous frame's inputs unchanged.
   MotionVectorFrame update(const CameraInput &input, bool new_colour, std::uint64_t sequence,
      std::uint64_t timestamp_ms, bool has_depth);
   // Resize path: forces the next frame to reset and attributes it to resize.
   void note_resize();
   void reset();
   const CameraState &current() const { return current_; }
   const CameraState &previous() const { return previous_; }
   const MotionVectorDiagnostics &diagnostics() const { return diagnostics_; }
private:
   CameraState current_{};
   CameraState previous_{};
   bool have_current_ = false;
   bool pending_resize_ = false;
   MotionVectorFrame last_frame_{};
   bool have_last_frame_ = false;
   std::uint64_t last_timestamp_ms_ = 0;
   MotionVectorDiagnostics diagnostics_{};
};

}  // namespace prismshade::windows

// CPU control for the camera motion vector math and camera history (slice 2).
//
// Analytical expectations are computed with an independent pinhole camera
// formula (no inverse matrices), so a transposed matrix, wrong sign, reversed-Z
// mistake or skybox translation bug fails here before it reaches the GPU.

#include "../overlay/MSMotionVectors.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

using namespace prismshade::windows;

namespace {

constexpr float kProjX = 1.3f;
constexpr float kProjY = 1.7f;
constexpr float kNear = 0.1f;
constexpr float kFov = 2.0f * 0.5404195f;  // 2 * atan(1/1.7)

void require(bool condition, const char *message)
{
   if (!condition) throw std::runtime_error(message);
}

bool close_to(float actual, float expected, float tolerance = 2e-4f)
{
   return std::fabs(actual - expected) <= tolerance;
}

struct Pose {
   float position[3];
   float right[3];
   float up[3];
   float back[3];
};

Pose look_pose(float px, float py, float pz, float yaw, float pitch)
{
   // yaw right around +Y, pitch up around the camera right axis.
   // yaw = 0 looks down -Z with right=(1,0,0), up=(0,1,0), back=(0,0,1).
   const float cy = std::cos(yaw);
   const float sy = std::sin(yaw);
   const float cp = std::cos(pitch);
   const float sp = std::sin(pitch);
   const float right[3] = {cy, 0.0f, sy};
   const float back_yaw[3] = {-sy, 0.0f, cy};
   const float up_yaw[3] = {0.0f, 1.0f, 0.0f};
   // Pitch around right: up = up_yaw*cp + back_yaw*sp? Keep right x up = back.
   // Rotating back toward up by pitch: back = back_yaw*cp - up_yaw*sp,
   // up = up_yaw*cp + back_yaw*sp. right x up = right x up_yaw*cp + right x back_yaw*sp = back_yaw*cp - up_yaw*sp.
   Pose pose{};
   pose.position[0] = px;
   pose.position[1] = py;
   pose.position[2] = pz;
   for (int index = 0; index < 3; ++index) {
      pose.right[index] = right[index];
      pose.up[index] = up_yaw[index] * cp + back_yaw[index] * sp;
      pose.back[index] = back_yaw[index] * cp - up_yaw[index] * sp;
   }
   // Re-orthonormalize up from back x right? cross(back, right) = up (since right x up = back).
   for (int index = 0; index < 3; ++index) {
      pose.up[index] = pose.back[(index + 1) % 3] * pose.right[(index + 2) % 3]
         - pose.back[(index + 2) % 3] * pose.right[(index + 1) % 3];
   }
   return pose;
}

CameraInput camera_input(const Pose &pose)
{
   CameraInput input{};
   input.valid = true;
   const float *rows[3] = {pose.right, pose.up, pose.back};
   for (int row = 0; row < 3; ++row) {
      input.world_to_view[row * 4 + 0] = rows[row][0];
      input.world_to_view[row * 4 + 1] = rows[row][1];
      input.world_to_view[row * 4 + 2] = rows[row][2];
      input.world_to_view[row * 4 + 3] = -(rows[row][0] * pose.position[0]
         + rows[row][1] * pose.position[1] + rows[row][2] * pose.position[2]);
   }
   input.projection_x = kProjX;
   input.projection_y = kProjY;
   input.near_plane = kNear;
   input.vertical_fov_radians = kFov;
   input.aspect = kProjY / kProjX;
   return input;
}

float dot3(const float a[3], const float b[3])
{
   return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

bool pinhole_point(const Pose &pose, const float world[3], float &u, float &v, float &distance)
{
   const float relative[3] = {world[0] - pose.position[0], world[1] - pose.position[1],
      world[2] - pose.position[2]};
   const float x = dot3(pose.right, relative);
   const float y = dot3(pose.up, relative);
   const float back = dot3(pose.back, relative);
   distance = -back;
   if (!(distance > 1e-5f)) return false;
   const float ndc_x = kProjX * x / distance;
   const float ndc_y = kProjY * y / distance;
   u = ndc_x * 0.5f + 0.5f;
   v = 0.5f - ndc_y * 0.5f;
   return true;
}

bool pinhole_direction(const Pose &pose, const float direction[3], float &u, float &v)
{
   const float x = dot3(pose.right, direction);
   const float y = dot3(pose.up, direction);
   const float forward = -dot3(pose.back, direction);
   if (!(forward > 1e-5f)) return false;
   const float ndc_x = kProjX * x / forward;
   const float ndc_y = kProjY * y / forward;
   u = ndc_x * 0.5f + 0.5f;
   v = 0.5f - ndc_y * 0.5f;
   return true;
}

MotionVectorFrame make_frame(const CameraInput &current_input, const CameraInput &previous_input,
   bool has_depth = true)
{
   CameraState current;
   CameraState previous;
   require(build_camera_state(current_input, 10, 1000, current), "current camera state built");
   require(build_camera_state(previous_input, 9, 990, previous), "previous camera state built");
   MotionVectorFrame frame{};
   frame.reset = false;
   frame.has_depth = has_depth;
   frame.current_valid = true;
   frame.previous_valid = true;
   std::memcpy(frame.current_inv_view_proj, current.inv_view_proj, sizeof(frame.current_inv_view_proj));
   std::memcpy(frame.previous_view_proj, previous.view_proj, sizeof(frame.previous_view_proj));
   return frame;
}

void check_point_case(const char *label, const Pose &previous_pose, const Pose &current_pose,
   const float world[3])
{
   float current_u = 0.0f;
   float current_v = 0.0f;
   float current_distance = 0.0f;
   require(pinhole_point(current_pose, world, current_u, current_v, current_distance), label);
   float expected_u = 0.0f;
   float expected_v = 0.0f;
   float previous_distance = 0.0f;
   if (!pinhole_point(previous_pose, world, expected_u, expected_v, previous_distance)) {
      // Behind the previous camera: the pass must emit zero, not a wrapped UV.
      const MotionVectorFrame frame = make_frame(camera_input(current_pose), camera_input(previous_pose));
      float mv_x = 42.0f;
      float mv_y = 42.0f;
      motion_vector_for_pixel(frame, current_u, current_v, kNear / current_distance, mv_x, mv_y);
      require(mv_x == 0.0f && mv_y == 0.0f, "behind previous camera emits zero");
      return;
   }
   const MotionVectorFrame frame = make_frame(camera_input(current_pose), camera_input(previous_pose));
   const float depth = kNear / current_distance;
   float mv_x = 0.0f;
   float mv_y = 0.0f;
   motion_vector_for_pixel(frame, current_u, current_v, depth, mv_x, mv_y);
   const float expected_x = expected_u - current_u;
   const float expected_y = expected_v - current_v;
   if (!close_to(mv_x, expected_x) || !close_to(mv_y, expected_y)) {
      char text[256]{};
      std::snprintf(text, sizeof(text), "%s: mv=(%.6f,%.6f) expected=(%.6f,%.6f)", label,
         static_cast<double>(mv_x), static_cast<double>(mv_y),
         static_cast<double>(expected_x), static_cast<double>(expected_y));
      throw std::runtime_error(text);
   }
   // Verify the tracked view-projection agrees with the independent pinhole.
   CameraState state;
   require(build_camera_state(camera_input(current_pose), 5, 100, state), "state for view-proj check");
   float projected_u = 0.0f;
   float projected_v = 0.0f;
   const float world4[4] = {world[0], world[1], world[2], 1.0f};
   require(project_to_uv(state.view_proj, world4, projected_u, projected_v), "view-proj projection");
   require(close_to(projected_u, current_u, 1e-4f) && close_to(projected_v, current_v, 1e-4f),
      "view-proj disagrees with pinhole camera");
}

void check_sky_case(const char *label, const Pose &previous_pose, const Pose &current_pose,
   const float direction[3], bool expect_zero_translation_only)
{
   float normalize = std::sqrt(dot3(direction, direction));
   const float dir[3] = {direction[0] / normalize, direction[1] / normalize, direction[2] / normalize};
   float current_u = 0.0f;
   float current_v = 0.0f;
   require(pinhole_direction(current_pose, dir, current_u, current_v), label);
   float expected_u = 0.0f;
   float expected_v = 0.0f;
   const bool previous_visible = pinhole_direction(previous_pose, dir, expected_u, expected_v);
   const MotionVectorFrame frame = make_frame(camera_input(current_pose), camera_input(previous_pose));
   float mv_x = 42.0f;
   float mv_y = 42.0f;
   motion_vector_for_pixel(frame, current_u, current_v, 0.0f, mv_x, mv_y);
   if (!previous_visible) {
      require(mv_x == 0.0f && mv_y == 0.0f, "sky behind previous camera emits zero");
      return;
   }
   const float expected_x = expect_zero_translation_only ? 0.0f : expected_u - current_u;
   const float expected_y = expect_zero_translation_only ? 0.0f : expected_v - current_v;
   if (!close_to(mv_x, expected_x) || !close_to(mv_y, expected_y)) {
      char text[256]{};
      std::snprintf(text, sizeof(text), "%s: sky mv=(%.6f,%.6f) expected=(%.6f,%.6f)", label,
         static_cast<double>(mv_x), static_cast<double>(mv_y),
         static_cast<double>(expected_x), static_cast<double>(expected_y));
      throw std::runtime_error(text);
   }
}

void test_reprojection()
{
   const Pose origin = look_pose(0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
   const Pose moved_right = look_pose(0.5f, 0.0f, 0.0f, 0.0f, 0.0f);
   const Pose yaw_right = look_pose(0.0f, 0.0f, 0.0f, 0.25f, 0.0f);
   const Pose yaw_pitch = look_pose(0.3f, -0.2f, 0.4f, -0.3f, 0.2f);
   const Pose yaw_pitch_2 = look_pose(0.45f, -0.15f, 0.5f, -0.22f, 0.16f);

   // Camera moves right: a point in front lands left in the current image, so
   // prevUV - currUV is positive X.
   const float front_point[3] = {0.0f, 0.0f, -5.0f};
   check_point_case("translation geometry", origin, moved_right, front_point);
   {
      const MotionVectorFrame frame = make_frame(camera_input(moved_right), camera_input(origin));
      float u = 0.0f;
      float v = 0.0f;
      float distance = 0.0f;
      require(pinhole_point(moved_right, front_point, u, v, distance), "translation u");
      float mv_x = 0.0f;
      float mv_y = 0.0f;
      motion_vector_for_pixel(frame, u, v, kNear / distance, mv_x, mv_y);
      const float expected_x = kProjX * 0.5f / (2.0f * 5.0f);
      require(mv_x > 0.0f && close_to(mv_x, expected_x), "camera right -> positive X motion vector");
      require(close_to(mv_y, 0.0f), "pure translation right has zero Y flow");
   }

   // Pure yaw right: center pixel's previous UV is to the right of center.
   {
      const MotionVectorFrame frame = make_frame(camera_input(yaw_right), camera_input(origin));
      float mv_x = 0.0f;
      float mv_y = 0.0f;
      motion_vector_for_pixel(frame, 0.5f, 0.5f, kNear / 5.0f, mv_x, mv_y);
      const float expected_x = 0.5f * kProjX * std::tan(0.25f);
      require(close_to(mv_x, expected_x), "yaw right center geometry flow");
      require(close_to(mv_y, 0.0f), "yaw right center has zero Y flow");
      // Sky centre uses the same rotation-only flow (no translation).
      float sky_x = 0.0f;
      float sky_y = 0.0f;
      motion_vector_for_pixel(frame, 0.5f, 0.5f, 0.0f, sky_x, sky_y);
      require(close_to(sky_x, expected_x) && close_to(sky_y, 0.0f), "yaw right sky flow");
   }

   // Skybox is invariant to pure translation (depth 0 is a direction, not a
   // point): moved-right camera with no rotation must produce zero sky flow.
   {
      const float forward[3] = {0.0f, 0.0f, -1.0f};
      check_sky_case("sky translation invariance", origin, moved_right, forward, true);
      const float right_dir[3] = {0.2f, 0.0f, -1.0f};
      check_sky_case("sky translation off-centre", origin, moved_right, right_dir, true);
   }
   // Skybox under rotation + translation follows the previous camera rotation.
   {
      const float direction[3] = {0.25f, 0.1f, -1.0f};
      check_sky_case("sky yaw", origin, yaw_right, direction, false);
      check_sky_case("sky yaw+pitch+translation", origin, yaw_pitch, direction, false);
   }

   // Geometry with real translation + rotation at several depths and points.
   const float points[][3] = {
      {0.0f, 0.0f, -5.0f}, {1.2f, -0.4f, -8.0f}, {-2.0f, 1.0f, -30.0f}, {0.3f, 0.2f, -0.8f},
   };
   for (const auto &point : points) {
      check_point_case("translation geometry off-centre", origin, moved_right, point);
      check_point_case("yaw geometry", origin, yaw_right, point);
      check_point_case("yaw+pitch", origin, yaw_pitch, point);
      check_point_case("combined motion", yaw_pitch, yaw_pitch_2, point);
   }
   // A point that is in front of the current camera but behind the previous
   // camera must emit zero, not a wrapped UV.
   {
      const Pose yaw_quarter = look_pose(0.0f, 0.0f, 0.0f, 1.5707963f, 0.0f);
      const float behind[3] = {5.0f, 0.0f, 0.2f};
      check_point_case("behind previous camera", origin, yaw_quarter, behind);
   }

   // Reversed-Z infinite far: depth = near / distance; a distant point (depth
   // 0.001) must still reproject, while <= 1e-6 is treated as the sky ray.
   {
      const MotionVectorFrame frame = make_frame(camera_input(moved_right), camera_input(origin));
      float near_x = 0.0f;
      float near_y = 0.0f;
      float far_x = 0.0f;
      float far_y = 0.0f;
      // Same world point placement is not needed: both build a point on the
      // forward ray at their own distance.
      motion_vector_for_pixel(frame, 0.5f, 0.5f, kNear / 1.0f, near_x, near_y);
      motion_vector_for_pixel(frame, 0.5f, 0.5f, kNear / 100.0f, far_x, far_y);
      require(near_x > far_x && far_x > 0.0f, "depth scales with near / distance");
      float sky_x = 0.0f;
      float sky_y = 0.0f;
      motion_vector_for_pixel(frame, 0.5f, 0.5f, 1.0e-7f, sky_x, sky_y);
      require(sky_x == 0.0f && sky_y == 0.0f, "sky under pure translation is zero");
      // A non-sky depth must not equal the sky result under translation.
      require(far_x > 0.0f, "finite far geometry follows translation");
   }

   // Missing depth / invalid camera / reset all emit zero.
   {
      const MotionVectorFrame no_depth = make_frame(camera_input(yaw_right), camera_input(origin), false);
      float mv_x = 42.0f;
      float mv_y = 42.0f;
      motion_vector_for_pixel(no_depth, 0.5f, 0.5f, 0.5f, mv_x, mv_y);
      require(mv_x == 0.0f && mv_y == 0.0f, "missing depth emits zero");
      MotionVectorFrame reset = make_frame(camera_input(yaw_right), camera_input(origin));
      reset.reset = true;
      mv_x = 42.0f;
      mv_y = 42.0f;
      motion_vector_for_pixel(reset, 0.5f, 0.5f, 0.5f, mv_x, mv_y);
      require(mv_x == 0.0f && mv_y == 0.0f, "camera reset emits zero");
      MotionVectorFrame invalid = make_frame(camera_input(yaw_right), camera_input(origin));
      invalid.previous_valid = false;
      mv_x = 42.0f;
      mv_y = 42.0f;
      motion_vector_for_pixel(invalid, 0.5f, 0.5f, 0.5f, mv_x, mv_y);
      require(mv_x == 0.0f && mv_y == 0.0f, "missing previous camera emits zero");
   }
}

void test_camera_history()
{
   CameraHistory history;
   const Pose origin = look_pose(0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
   const CameraInput first_input = camera_input(origin);

   // First frame always resets.
   MotionVectorFrame first = history.update(first_input, true, 1, 1000, true);
   require(first.reset && first.has_depth && first.current_valid && !first.previous_valid,
      "first frame resets with valid current camera");
   require(history.current().valid, "current camera state tracked");
   require(history.current().sequence == 1 && history.current().timestamp_ms == 1000,
      "camera sequence and timestamp tracked");
   require(std::fabs(history.current().position[0]) < 1e-6f, "camera position tracked");
   require(std::fabs(history.current().back[2] - 1.0f) < 1e-6f, "camera basis tracked");

   // Small movement on a new frame: no reset, previous camera is frame 1.
   const Pose step = look_pose(0.01f, 0.0f, 0.0f, 0.002f, 0.0f);
   MotionVectorFrame second = history.update(camera_input(step), true, 2, 1010, true);
   require(!second.reset, "small camera step does not reset");
   require(second.previous_valid && second.current_valid && second.has_depth, "second frame valid");
   float mv_x = 0.0f;
   float mv_y = 0.0f;
   motion_vector_for_pixel(second, 0.5f, 0.5f, kNear / 5.0f, mv_x, mv_y);
   require(mv_x > 0.0f && std::fabs(mv_y) < 1e-4f, "small right step gives small positive flow");

   // Duplicate draw: returns the last frame unchanged and does not advance
   // camera history even with a wildly different input/timestamp.
   const Pose far_away = look_pose(500.0f, 500.0f, 500.0f, 1.5f, 0.5f);
   MotionVectorFrame duplicate = history.update(camera_input(far_away), false, 2, 5000, false);
   require(!duplicate.reset && duplicate.has_depth, "duplicate draw reuses last frame");
   require(std::memcmp(duplicate.current_inv_view_proj, second.current_inv_view_proj,
      sizeof(second.current_inv_view_proj)) == 0, "duplicate draw does not change matrices");
   require(history.current().sequence == 2, "duplicate draw does not advance camera history");

   // Next real frame equals the same small step from the stored history.
   const Pose step2 = look_pose(0.02f, 0.0f, 0.0f, 0.004f, 0.0f);
   MotionVectorFrame third = history.update(camera_input(step2), true, 3, 1020, true);
   require(!third.reset, "history intact after duplicate draw");

   // Missing depth resets that frame.
   MotionVectorFrame no_depth = history.update(camera_input(look_pose(0.03f, 0.0f, 0.0f, 0.006f, 0.0f)),
      true, 4, 1030, false);
   require(no_depth.reset && !no_depth.has_depth, "missing depth resets");

   // Large frame gap resets.
   MotionVectorFrame gap = history.update(camera_input(look_pose(0.035f, 0.0f, 0.0f, 0.007f, 0.0f)),
      true, 5, 2000, true);
   require(gap.reset, "large frame gap resets");

   // Teleport (large translation) resets.
   MotionVectorFrame teleport = history.update(camera_input(look_pose(100.0f, 0.0f, 0.0f, 0.0f, 0.0f)),
      true, 6, 2008, true);
   require(teleport.reset, "camera translation teleport resets");

   // Large camera snap (rotation > 60 degrees in one frame) resets.
   MotionVectorFrame snap = history.update(camera_input(look_pose(100.0f, 0.0f, 0.0f, 1.6f, 0.0f)),
      true, 7, 2016, true);
   require(snap.reset, "camera rotation snap resets");

   // A single missing camera frame resets that frame only; the next valid
   // frame within the gap window resumes without a second reset flash.
   CameraInput missing{};
   missing.valid = false;
   MotionVectorFrame lost = history.update(missing, true, 8, 2024, true);
   require(lost.reset && !lost.current_valid, "missing camera resets");
   const Pose recovered_pose = look_pose(100.0f, 0.0f, 0.0f, 1.6f, 0.0f);
   MotionVectorFrame recovered = history.update(camera_input(recovered_pose), true, 9, 2032, true);
   require(!recovered.reset, "brief camera drop does not reset twice");
   require(recovered.previous_valid, "previous camera survives a brief drop");
   MotionVectorFrame steady = history.update(camera_input(look_pose(100.01f, 0.0f, 0.0f, 1.601f, 0.0f)),
      true, 10, 2040, true);
   require(!steady.reset, "small motion after recovery does not reset");

   // A missing camera that lasts past the frame gap resets when it returns.
   MotionVectorFrame lost_short = history.update(missing, true, 11, 2100, true);
   require(lost_short.reset, "missing camera frame resets");
   MotionVectorFrame lost_long = history.update(missing, true, 12, 2300, true);
   require(lost_long.reset, "long missing camera resets");
   MotionVectorFrame after_long_gap = history.update(camera_input(look_pose(100.02f, 0.0f, 0.0f, 1.602f, 0.0f)),
      true, 13, 2320, true);
   require(after_long_gap.reset, "camera returning after a long gap resets");

   // Explicit reset (resize path) forces the next frame to reset and is
   // attributed to resize rather than first frame.
   const std::uint64_t resize_before = history.diagnostics().reset_resize;
   history.note_resize();
   MotionVectorFrame after_reset = history.update(camera_input(look_pose(100.03f, 0.0f, 0.0f, 1.603f, 0.0f)),
      true, 14, 2328, true);
   require(after_reset.reset, "resize/history reset forces reset");
   require(history.diagnostics().reset_resize == resize_before + 1, "resize reset reason counted");
   require(history.diagnostics().identity_max_error < 1e-3f, "live camera identity error small");
   require(history.diagnostics().identity_center < 1e-4f
      && history.diagnostics().identity_top < 1e-4f
      && history.diagnostics().identity_sky < 1e-4f, "identity reprojection is zero");
}

}  // namespace

int main()
{
   try {
      test_reprojection();
      test_camera_history();
      std::printf("motion vector math and camera history checks passed\n");
      return 0;
   } catch (const std::exception &failure) {
      std::fprintf(stderr, "motion vector check failed: %s\n", failure.what());
      return 1;
   }
}

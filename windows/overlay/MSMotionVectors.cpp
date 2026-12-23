#include "MSMotionVectors.h"

#include <algorithm>
#include <cmath>

namespace prismshade::windows {

namespace {

constexpr float kPi = 3.14159265358979323846f;

bool finite(float value)
{
   return std::isfinite(value);
}

void multiply4(const float a[16], const float b[16], float out[16])
{
   for (int row = 0; row < 4; ++row) {
      for (int column = 0; column < 4; ++column) {
         double sum = 0.0;
         for (int k = 0; k < 4; ++k) {
            sum += static_cast<double>(a[row * 4 + k]) * static_cast<double>(b[k * 4 + column]);
         }
         out[row * 4 + column] = static_cast<float>(sum);
      }
   }
}

void multiply_vector(const float matrix[16], const float vector[4], float out[4])
{
   for (int row = 0; row < 4; ++row) {
      double sum = 0.0;
      for (int k = 0; k < 4; ++k) {
         sum += static_cast<double>(matrix[row * 4 + k]) * static_cast<double>(vector[k]);
      }
      out[row] = static_cast<float>(sum);
   }
}

float dot3(const float a[3], const float b[3])
{
   return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

float length3(const float a[3])
{
   return std::sqrt(dot3(a, a));
}

}  // namespace

bool invert_matrix4(const float input[16], float output[16])
{
   // Gauss-Jordan with partial pivoting in double precision. The view-projection
   // matrix is well conditioned; a degenerate camera (zero projection/near) is
   // rejected by build_camera_state before it gets here.
   double a[4][8]{};
   for (int row = 0; row < 4; ++row) {
      for (int column = 0; column < 4; ++column) {
         a[row][column] = static_cast<double>(input[row * 4 + column]);
      }
      a[row][4 + row] = 1.0;
   }
   for (int column = 0; column < 4; ++column) {
      int pivot = column;
      for (int row = column + 1; row < 4; ++row) {
         if (std::fabs(a[row][column]) > std::fabs(a[pivot][column])) pivot = row;
      }
      if (std::fabs(a[pivot][column]) < 1e-12) return false;
      if (pivot != column) {
         for (int k = 0; k < 8; ++k) std::swap(a[pivot][k], a[column][k]);
      }
      const double divisor = a[column][column];
      for (int k = 0; k < 8; ++k) a[column][k] /= divisor;
      for (int row = 0; row < 4; ++row) {
         if (row == column) continue;
         const double factor = a[row][column];
         if (factor == 0.0) continue;
         for (int k = 0; k < 8; ++k) a[row][k] -= factor * a[column][k];
      }
   }
   for (int row = 0; row < 4; ++row) {
      for (int column = 0; column < 4; ++column) {
         const float value = static_cast<float>(a[row][4 + column]);
         if (!finite(value)) return false;
         output[row * 4 + column] = value;
      }
   }
   return true;
}

bool build_camera_state(const CameraInput &input, std::uint64_t sequence, std::uint64_t timestamp_ms,
   CameraState &out)
{
   out = CameraState{};
   if (!input.valid) return false;
   if (!(input.projection_x > 0.0f) || !(input.projection_y > 0.0f)) return false;
   if (!(input.near_plane > 0.0f) || !(input.aspect > 0.0f)) return false;
   if (!(input.vertical_fov_radians > 0.0f && input.vertical_fov_radians < kPi)) return false;
   for (float value : input.world_to_view) {
      if (!finite(value)) return false;
   }
   const float right[3] = {input.world_to_view[0], input.world_to_view[1], input.world_to_view[2]};
   const float up[3] = {input.world_to_view[4], input.world_to_view[5], input.world_to_view[6]};
   const float back[3] = {input.world_to_view[8], input.world_to_view[9], input.world_to_view[10]};
   const float length_right = length3(right);
   const float length_up = length3(up);
   const float length_back = length3(back);
   if (!(length_right > 0.9f && length_right < 1.1f)
       || !(length_up > 0.9f && length_up < 1.1f)
       || !(length_back > 0.9f && length_back < 1.1f)) return false;
   const float t0 = input.world_to_view[3];
   const float t1 = input.world_to_view[7];
   const float t2 = input.world_to_view[11];
   if (!finite(t0) || !finite(t1) || !finite(t2)) return false;

   // world_to_view rows are the camera's right/up/back axes and translation:
   // t = -R * position, so position = -(t0*right + t1*up + t2*back).
   for (int index = 0; index < 3; ++index) {
      out.position[index] = -(t0 * right[index] + t1 * up[index] + t2 * back[index]);
      if (!finite(out.position[index])) return false;
      out.right[index] = right[index];
      out.up[index] = up[index];
      out.back[index] = back[index];
   }

   // View matrix: rows right/up/back + translation, bottom row [0 0 0 1].
   float view[16] = {
      input.world_to_view[0], input.world_to_view[1], input.world_to_view[2], input.world_to_view[3],
      input.world_to_view[4], input.world_to_view[5], input.world_to_view[6], input.world_to_view[7],
      input.world_to_view[8], input.world_to_view[9], input.world_to_view[10], input.world_to_view[11],
      0.0f, 0.0f, 0.0f, 1.0f,
   };
   // Reversed-Z infinite-far projection, column-vector clip = P * view:
   //   clip.x = projection_x * view.x
   //   clip.y = projection_y * view.y
   //   clip.z = near_plane
   //   clip.w = -view.z
   // so ndc.z = clip.z / clip.w = near / view distance: near = 1, sky/far = 0.
   float projection[16] = {
      input.projection_x, 0.0f, 0.0f, 0.0f,
      0.0f, input.projection_y, 0.0f, 0.0f,
      0.0f, 0.0f, 0.0f, input.near_plane,
      0.0f, 0.0f, -1.0f, 0.0f,
   };
   multiply4(projection, view, out.view_proj);
   if (!invert_matrix4(out.view_proj, out.inv_view_proj)) return false;
   out.valid = true;
   out.input = input;
   out.sequence = sequence;
   out.timestamp_ms = timestamp_ms;
   return true;
}

bool project_to_uv(const float view_proj[16], const float world[4], float &u, float &v)
{
   float clip[4]{};
   multiply_vector(view_proj, world, clip);
   if (!(clip[3] > 1e-6f)) return false;
   const float ndc_x = clip[0] / clip[3];
   const float ndc_y = clip[1] / clip[3];
   if (!finite(ndc_x) || !finite(ndc_y)) return false;
   u = ndc_x * 0.5f + 0.5f;
   v = 0.5f - ndc_y * 0.5f;
   return true;
}

bool reproject_pixel_to_uv(const MotionVectorFrame &frame, float u, float v, float depth,
   float &previous_u, float &previous_v)
{
   previous_u = u;
   previous_v = v;
   if (!frame.current_valid || !frame.previous_valid) return false;
   if (!finite(u) || !finite(v) || !finite(depth)) return false;
   const float ndc_x = u * 2.0f - 1.0f;
   const float ndc_y = 1.0f - v * 2.0f;
   const bool sky = depth <= kMotionVectorSkyDepth;
   float world[4]{};
   if (sky) {
      // A depth of 0 has no finite position: unproject the far/infinite ray at
      // ndc.z = 0 through the current inverse view-projection. The result is a
      // world-space direction (w = 0), so the previous view-projection rotates
      // it without translating it (pure rotational sky motion).
      const float clip[4] = {ndc_x, ndc_y, 0.0f, 1.0f};
      float direction[4]{};
      multiply_vector(frame.current_inv_view_proj, clip, direction);
      world[0] = direction[0];
      world[1] = direction[1];
      world[2] = direction[2];
      world[3] = 0.0f;
   } else {
      const float clip[4] = {ndc_x, ndc_y, depth, 1.0f};
      float homogeneous[4]{};
      multiply_vector(frame.current_inv_view_proj, clip, homogeneous);
      if (std::fabs(homogeneous[3]) < 1e-9f) return false;
      world[0] = homogeneous[0] / homogeneous[3];
      world[1] = homogeneous[1] / homogeneous[3];
      world[2] = homogeneous[2] / homogeneous[3];
      world[3] = 1.0f;
   }
   float previous_clip[4]{};
   multiply_vector(frame.previous_view_proj, world, previous_clip);
   if (!(previous_clip[3] > 1e-6f)) return false;
   const float previous_ndc_x = previous_clip[0] / previous_clip[3];
   const float previous_ndc_y = previous_clip[1] / previous_clip[3];
   if (!finite(previous_ndc_x) || !finite(previous_ndc_y)) return false;
   previous_u = previous_ndc_x * 0.5f + 0.5f;
   previous_v = 0.5f - previous_ndc_y * 0.5f;
   return true;
}

void motion_vector_for_pixel(const MotionVectorFrame &frame, float u, float v, float depth,
   float &mv_x, float &mv_y)
{
   mv_x = 0.0f;
   mv_y = 0.0f;
   if (frame.reset || !frame.has_depth) return;
   float previous_u = u;
   float previous_v = v;
   if (!reproject_pixel_to_uv(frame, u, v, depth, previous_u, previous_v)) return;
   mv_x = previous_u - u;
   mv_y = previous_v - v;
}

void CameraHistory::reset()
{
   current_ = CameraState{};
   previous_ = CameraState{};
   have_current_ = false;
   last_frame_ = MotionVectorFrame{};
   have_last_frame_ = false;
   last_timestamp_ms_ = 0;
}

void CameraHistory::note_resize()
{
   pending_resize_ = true;
   reset();
}

MotionVectorFrame CameraHistory::update(const CameraInput &input, bool new_colour,
   std::uint64_t sequence, std::uint64_t timestamp_ms, bool has_depth)
{
   if (!new_colour && have_last_frame_) return last_frame_;

   MotionVectorFrame frame{};
   frame.has_depth = has_depth;
   CameraState next;
   const bool built = build_camera_state(input, sequence, timestamp_ms, next);
   ++diagnostics_.frames;
   if (!has_depth) ++diagnostics_.depth_missing_frames;
   if (!built) {
      // Missing or implausible camera: reset this frame, but keep the last
      // valid camera so a one-frame torn read does not force a second reset
      // when the camera returns (a longer gap still resets below).
      ++diagnostics_.camera_missing_frames;
      ++diagnostics_.reset_no_camera;
      ++diagnostics_.resets;
      diagnostics_.last_reset_sequence = sequence;
      frame.reset = true;
      frame.current_valid = false;
      frame.previous_valid = have_current_;
      for (int index = 0; index < 16; ++index) {
         frame.current_inv_view_proj[index] = current_.inv_view_proj[index];
         frame.previous_view_proj[index] = current_.view_proj[index];
      }
      last_frame_ = frame;
      have_last_frame_ = true;
      return frame;
   }
   ++diagnostics_.camera_valid_frames;

   const bool have_previous = have_current_;
   bool reset = false;
   if (!have_previous) {
      if (pending_resize_) ++diagnostics_.reset_resize;
      else ++diagnostics_.reset_first;
      reset = true;
   }
   pending_resize_ = false;
   if (!has_depth) {
      ++diagnostics_.reset_no_depth;
      reset = true;
   }
   if (have_previous && timestamp_ms >= last_timestamp_ms_
       && timestamp_ms - last_timestamp_ms_ > kCameraMaxFrameGapMs) {
      ++diagnostics_.reset_gap;
      diagnostics_.last_gap_ms = timestamp_ms - last_timestamp_ms_;
      reset = true;
   }
   if (have_previous && !previous_.valid) reset = true;
   if (have_previous && current_.valid) {
      const float dx = next.position[0] - current_.position[0];
      const float dy = next.position[1] - current_.position[1];
      const float dz = next.position[2] - current_.position[2];
      const float translation = std::sqrt(dx * dx + dy * dy + dz * dz);
      const float back_dot = std::clamp(dot3(current_.back, next.back), -1.0f, 1.0f);
      const float right_dot = std::clamp(dot3(current_.right, next.right), -1.0f, 1.0f);
      const float rotation = std::max(std::acos(back_dot), std::acos(right_dot)) * 180.0f / kPi;
      const float fov_step = std::fabs(next.input.vertical_fov_radians
         - current_.input.vertical_fov_radians) * 180.0f / kPi;
      diagnostics_.last_translation = translation;
      diagnostics_.last_rotation_deg = rotation;
      diagnostics_.last_fov_step_deg = fov_step;
      if (translation > kCameraMaxTranslationStep) {
         ++diagnostics_.reset_teleport;
         reset = true;
      }
      if (rotation > kCameraMaxRotationStepDegrees) {
         ++diagnostics_.reset_angle;
         reset = true;
      }
      if (fov_step > kCameraMaxFovStepDegrees) {
         ++diagnostics_.reset_fov;
         reset = true;
      }
   }

   // Live identity check: the stub's own camera matrices must invert and
   // reproduce the current screen coordinates when previous == current.
   float product[16]{};
   multiply4(next.view_proj, next.inv_view_proj, product);
   float max_error = 0.0f;
   for (int row = 0; row < 4; ++row) {
      for (int column = 0; column < 4; ++column) {
         const float expected = row == column ? 1.0f : 0.0f;
         max_error = std::max(max_error, std::fabs(product[row * 4 + column] - expected));
      }
   }
   diagnostics_.identity_max_error = max_error;
   MotionVectorFrame identity{};
   identity.reset = false;
   identity.has_depth = true;
   identity.current_valid = true;
   identity.previous_valid = true;
   for (int index = 0; index < 16; ++index) {
      identity.current_inv_view_proj[index] = next.inv_view_proj[index];
      identity.previous_view_proj[index] = next.view_proj[index];
   }
   float mv_x = 0.0f;
   float mv_y = 0.0f;
   motion_vector_for_pixel(identity, 0.5f, 0.5f, 0.1f, mv_x, mv_y);
   diagnostics_.identity_center = std::sqrt(mv_x * mv_x + mv_y * mv_y);
   motion_vector_for_pixel(identity, 0.5f, 0.1f, 0.1f, mv_x, mv_y);
   diagnostics_.identity_top = std::sqrt(mv_x * mv_x + mv_y * mv_y);
   motion_vector_for_pixel(identity, 0.5f, 0.5f, 0.0f, mv_x, mv_y);
   diagnostics_.identity_sky = std::sqrt(mv_x * mv_x + mv_y * mv_y);

   frame.reset = reset;
   if (reset) {
      ++diagnostics_.resets;
      diagnostics_.last_reset_sequence = sequence;
   }
   frame.current_valid = true;
   frame.previous_valid = have_previous;
   for (int index = 0; index < 16; ++index) {
      frame.current_inv_view_proj[index] = next.inv_view_proj[index];
      frame.previous_view_proj[index] = have_previous ? current_.view_proj[index] : next.view_proj[index];
   }
   previous_ = have_previous ? current_ : next;
   current_ = next;
   have_current_ = true;
   last_timestamp_ms_ = timestamp_ms;
   last_frame_ = frame;
   have_last_frame_ = true;
   return frame;
}

}  // namespace prismshade::windows

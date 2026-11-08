#pragma once

// Does this grid of depth samples look like a rendered scene?
//
// A depth texture that is all one value, all zero, or full of nonsense is what a
// wrong texture, a cleared target or a broken handoff looks like, and binding
// that to the DEPTH semantic is worse than binding nothing: every effect then
// works from flat depth and reads as broken. The sampled grid is small (64x36),
// so this runs on the CPU once a frame without costing anything measurable.

#include <cstddef>
#include <cstdint>

namespace prismshade::windows {

// `samples` are reversed-Z normalised device depths in [0, 1]: 1 is the near
// plane, 0 is the far plane or a pixel nothing was drawn at.
bool has_scene_depth(const float *samples, std::size_t count);

}

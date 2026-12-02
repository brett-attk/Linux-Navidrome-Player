#pragma once

// Shared by the BeatStage translation units (simulation, Cairo, OpenGL).
// Not part of the public BeatStage interface.

#include "ui/beat_stage.hpp"

#include <cmath>

namespace radio::ui::beat_internal {

inline constexpr float kDt =
    static_cast<float>(radio::ui::BeatStage::kStepSeconds);
inline constexpr float kTau = 6.2831853f;
// Soft crossfade at each effect boundary (seconds).
inline constexpr float kEffectFade = 1.6f;

inline void rotate2(float& x, float& y, float ang) {
  const float c = std::cos(ang);
  const float s = std::sin(ang);
  const float nx = x * c - y * s;
  const float ny = x * s + y * c;
  x = nx;
  y = ny;
}

}  // namespace radio::ui::beat_internal

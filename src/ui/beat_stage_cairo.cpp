// BeatStage Cairo renderer (default path).
#include "ui/beat_stage.hpp"

#include "audio/beat_math.hpp"
#include "ui/beat_stage_internal.hpp"
#include "util/log.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace radio::ui {
using namespace beat_internal;

void BeatStage::draw_backdrop(cairo_t* cr, int width, int height) {
  float r = 0;
  float g = 0;
  float b = 0;
  color_from_hue(std::fmod(hue_ + 0.55f, 1.0f), 0.35f, 0.10f, r, g, b);
  cairo_set_source_rgb(cr, r * 0.45f, g * 0.45f, b * 0.55f + 0.04f);
  cairo_paint(cr);

  cairo_pattern_t* wash =
      cairo_pattern_create_radial(width * 0.5, height * 0.55, 8,
                                  width * 0.5, height * 0.55,
                                  std::max(width, height) * 0.7);
  float r2 = 0;
  float g2 = 0;
  float b2 = 0;
  color_from_hue(hue_, 0.7f, 0.35f + pulse_ * 0.35f, r2, g2, b2);
  cairo_pattern_add_color_stop_rgba(wash, 0.0, r2, g2, b2, 0.35);
  cairo_pattern_add_color_stop_rgba(wash, 1.0, 0.02, 0.03, 0.06, 0.0);
  cairo_set_source(cr, wash);
  cairo_paint(cr);
  cairo_pattern_destroy(wash);
}

void BeatStage::draw_fireworks(cairo_t* cr) {
  for (const auto& rocket : rockets_) {
    cairo_set_source_rgb(cr, rocket.r, rocket.g, rocket.b);
    cairo_arc(cr, rocket.x, rocket.y, 2.3, 0, kTau);
    cairo_fill(cr);
  }
  for (const auto& p : particles_) {
    const float a = std::clamp(p.life / p.max_life, 0.0f, 1.0f);
    cairo_set_source_rgba(cr, p.r, p.g, p.b, a);
    cairo_arc(cr, p.x, p.y, p.size * (0.6f + 0.4f * a), 0, kTau);
    cairo_fill(cr);
  }
}

void BeatStage::draw_pulse_rings(cairo_t* cr, int width, int height) {
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  const float cx = width * 0.5f;
  const float cy = height * 0.52f;
  for (int i = 0; i < 6; ++i) {
    const float t = i / 6.0f;
    const float rad =
        18.0f + t * std::min(width, height) * 0.42f + pulse_ * 28.0f;
    const float a = (1.0f - t) * (0.18f + pulse_ * 0.55f);
    cairo_set_source_rgba(cr, (i & 1) ? r2 : r, (i & 1) ? g2 : g,
                          (i & 1) ? b2 : b, a);
    cairo_set_line_width(cr, 2.0 + pulse_ * 3.0);
    cairo_arc(cr, cx, cy, rad, 0, kTau);
    cairo_stroke(cr);
  }
  cairo_set_source_rgba(cr, r, g, b, 0.35 + pulse_ * 0.5);
  cairo_arc(cr, cx, cy, 6.0 + pulse_ * 10.0, 0, kTau);
  cairo_fill(cr);
}

void BeatStage::draw_neon_bars(cairo_t* cr, int width, int height) {
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  const int n = static_cast<int>(bar_levels_.size());
  const float gap = 3.0f;
  const float bar_w = std::max(3.0f, (width - 16.0f - gap * (n - 1)) / n);
  for (int i = 0; i < n; ++i) {
    const float level = std::clamp(bar_levels_[static_cast<std::size_t>(i)] +
                                       pulse_ * 0.15f,
                                   0.0f, 1.0f);
    const float h = std::max(4.0f, level * (height - 24.0f));
    const float x = 8.0f + i * (bar_w + gap);
    const float y = height - 10.0f - h;
    const bool alt = (i & 1) == 0;
    cairo_set_source_rgba(cr, alt ? r : r2, alt ? g : g2, alt ? b : b2,
                          0.35 + level * 0.65);
    cairo_rectangle(cr, x, y, bar_w, h);
    cairo_fill(cr);
  }
}

void BeatStage::draw_starburst(cairo_t* cr, int width, int height) {
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  const float cx = width * 0.5f;
  const float cy = height * 0.5f;
  const int rays = 18;
  for (int i = 0; i < rays; ++i) {
    const float a = time_ * (0.4f + pulse_) + i * (kTau / rays);
    const float len =
        std::min(width, height) * (0.18f + pulse_ * 0.38f + overall_ * 0.12f);
    cairo_set_source_rgba(cr, (i & 1) ? r2 : r, (i & 1) ? g2 : g,
                          (i & 1) ? b2 : b, 0.2 + pulse_ * 0.55);
    cairo_set_line_width(cr, 2.0 + pulse_ * 2.5);
    cairo_move_to(cr, cx, cy);
    cairo_line_to(cr, cx + std::cos(a) * len, cy + std::sin(a) * len);
    cairo_stroke(cr);
  }
}

void BeatStage::draw_fountain(cairo_t* cr) {
  for (const auto& p : particles_) {
    const float a = std::clamp(p.life / p.max_life, 0.0f, 1.0f);
    cairo_set_source_rgba(cr, p.r, p.g, p.b, a);
    cairo_arc(cr, p.x, p.y, p.size * (0.7f + 0.3f * a), 0, kTau);
    cairo_fill(cr);
  }
}

void BeatStage::draw_orbits(cairo_t* cr, int width, int height) {
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  const float cx = width * 0.5f;
  const float cy = height * 0.5f;
  cairo_set_source_rgba(cr, r, g, b, 0.25 + pulse_ * 0.4);
  cairo_arc(cr, cx, cy, 8.0 + pulse_ * 8.0, 0, kTau);
  cairo_fill(cr);
  for (std::size_t i = 0; i < orbiters_.size(); ++i) {
    const auto& o = orbiters_[i];
    const float x = cx + std::cos(o.angle) * o.radius;
    const float y = cy + std::sin(o.angle) * o.radius * 0.72f;
    const bool alt = (i & 1) == 0;
    cairo_set_source_rgba(cr, alt ? r : r2, alt ? g : g2, alt ? b : b2,
                          0.45 + pulse_ * 0.45);
    cairo_arc(cr, x, y, o.size + pulse_ * 3.0f, 0, kTau);
    cairo_fill(cr);
  }
}

void BeatStage::draw_rain(cairo_t* cr) {
  for (const auto& p : particles_) {
    const float a = std::clamp(p.life / p.max_life, 0.0f, 1.0f);
    cairo_set_source_rgba(cr, p.r, p.g, p.b, a);
    cairo_set_line_width(cr, p.size);
    cairo_move_to(cr, p.x, p.y);
    cairo_line_to(cr, p.x + p.vx * 0.03f, p.y + 10.0f + pulse_ * 8.0f);
    cairo_stroke(cr);
  }
}

void BeatStage::draw_tunnel(cairo_t* cr, int width, int height) {
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  const float cx = width * 0.5f;
  const float cy = height * 0.5f;
  for (int i = 0; i < 12; ++i) {
    const float t =
        (i + std::fmod(time_ * (1.2f + pulse_ * 2.0f), 1.0f)) / 12.0f;
    const float scale = t * cam_zoom_;
    const float w = width * scale * 0.9f;
    const float h = height * scale * 0.9f;
    const float a = (1.0f - t) * (0.15f + pulse_ * 0.5f);
    const float rot = cam_spin_ * 0.5f + t * 0.35f + time_ * 0.2f;
    cairo_save(cr);
    cairo_translate(cr, cx, cy);
    cairo_rotate(cr, rot);
    cairo_set_source_rgba(cr, (i & 1) ? r2 : r, (i & 1) ? g2 : g,
                          (i & 1) ? b2 : b, a);
    cairo_set_line_width(cr, 2.0 + pulse_);
    cairo_rectangle(cr, -w * 0.5f, -h * 0.5f, w, h);
    cairo_stroke(cr);
    cairo_restore(cr);
  }
}

void BeatStage::draw_color_snow(cairo_t* cr) {
  for (const auto& p : particles_) {
    const float a = std::clamp(p.life / p.max_life, 0.0f, 1.0f);
    const float s = p.size * (0.7f + 0.3f * a);
    cairo_set_source_rgba(cr, p.r, p.g, p.b, 0.35 + a * 0.55);
    cairo_arc(cr, p.x, p.y, s, 0, kTau);
    cairo_fill(cr);
    // Tiny cross arms so flakes read as snow, not just dots.
    cairo_set_line_width(cr, 1.1);
    cairo_set_source_rgba(cr, p.r, p.g, p.b, 0.25 + a * 0.45);
    cairo_move_to(cr, p.x - s, p.y);
    cairo_line_to(cr, p.x + s, p.y);
    cairo_move_to(cr, p.x, p.y - s);
    cairo_line_to(cr, p.x, p.y + s);
    cairo_stroke(cr);
  }
}

void BeatStage::draw_starfield(cairo_t* cr, int width, int height) {
  const float cx = width * 0.5f;
  const float cy = height * 0.5f;
  const float scale = 0.55f * std::min(width, height) * cam_zoom_;
  const float streak = 6.0f + pulse_ * 28.0f + overall_ * 10.0f;
  for (const auto& star : stars_) {
    float sx0 = star.x;
    float sy0 = star.y;
    rotate2(sx0, sy0, cam_spin_ * 0.4f);
    const float z = std::max(0.05f, star.z);
    const float sx = cx + (sx0 / z) * scale;
    const float sy = cy + (sy0 / z) * scale;
    const float pz = z + 0.045f + pulse_ * 0.04f;
    const float px = cx + (sx0 / pz) * scale;
    const float py = cy + (sy0 / pz) * scale;
    const float bright = std::clamp(1.15f - z, 0.15f, 1.0f);
    cairo_set_source_rgba(cr, star.r, star.g, star.b,
                          0.25 + bright * 0.7);
    cairo_set_line_width(cr, star.size * (0.6f + bright * 0.9f));
    cairo_move_to(cr, px, py);
    const float dx = sx - px;
    const float dy = sy - py;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len > 0.01f && streak > 0.0f) {
      const float extend = std::min(streak, len * (1.0f + pulse_ * 2.5f));
      cairo_line_to(cr, sx + dx / len * extend * 0.15f,
                    sy + dy / len * extend * 0.15f);
    } else {
      cairo_line_to(cr, sx, sy);
    }
    cairo_stroke(cr);
    cairo_set_source_rgba(cr, star.r, star.g, star.b, 0.4 + bright * 0.6);
    cairo_arc(cr, sx, sy, star.size * (0.5f + bright), 0, kTau);
    cairo_fill(cr);
  }
}

void BeatStage::draw_helix(cairo_t* cr, int width, int height) {
  // Stable double helix: constant spin, tiny breathe on radius. Beat drives
  // glitter brightness, not the ribbon shape.
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  constexpr int turns = 56;
  const float spin = time_ * 0.55f;
  const float rad_scale =
      1.0f + std::sin(time_ * 0.7f) * 0.035f + pulse_ * 0.035f;
  const float min_dim = static_cast<float>(std::min(width, height));
  float prev_x[2] = {0, 0};
  float prev_y[2] = {0, 0};
  bool have_prev = false;
  for (int i = 0; i < turns; ++i) {
    const float t = i / static_cast<float>(turns - 1);
    const float ang = t * kTau * 3.0f + spin;
    const float rad = (18.0f + t * min_dim * 0.28f) * rad_scale;
    for (int strand = 0; strand < 2; ++strand) {
      const float a = ang + strand * (kTau * 0.5f);
      float wx = std::cos(a) * rad * 0.018f;
      float wy = (t - 0.5f) * 1.6f;
      float wz = std::sin(a) * rad * 0.018f + (t - 0.5f) * 0.25f;
      float sx = 0;
      float sy = 0;
      project3(wx, wy, wz, sx, sy, width, height);
      const bool alt = strand == 0;
      const float depth_a =
          0.28f + (1.0f - std::fabs(t - 0.5f) * 1.35f) * 0.5f;
      cairo_set_source_rgba(cr, alt ? r : r2, alt ? g : g2, alt ? b : b2,
                            depth_a);
      cairo_arc(cr, sx, sy, 2.0f + pulse_ * 0.6f, 0, kTau);
      cairo_fill(cr);
      if (have_prev) {
        cairo_set_line_width(cr, 1.7 + pulse_ * 0.4);
        cairo_move_to(cr, prev_x[strand], prev_y[strand]);
        cairo_line_to(cr, sx, sy);
        cairo_stroke(cr);
      }

      // Procedural glitter nodes along the strand.
      if ((i % 2) == 0) {
        const float tw =
            0.5f + 0.5f * std::sin(time_ * 4.8f + i * 1.9f + strand * 2.1f);
        const float spark = tw * tw * (0.25f + pulse_ * 0.65f + overall_ * 0.15f);
        if (spark > 0.18f) {
          cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, spark);
          cairo_arc(cr, sx, sy, 1.2 + spark * 2.8, 0, kTau);
          cairo_fill(cr);
          cairo_set_source_rgba(cr, alt ? r2 : r, alt ? g2 : g, alt ? b2 : b,
                                spark * 0.7);
          cairo_arc(cr, sx, sy, 2.4 + spark * 3.5, 0, kTau);
          cairo_fill(cr);
        }
      }
      prev_x[strand] = sx;
      prev_y[strand] = sy;
    }
    have_prev = true;
  }
  for (const auto& p : particles_) {
    const float a = std::clamp(p.life / p.max_life, 0.0f, 1.0f);
    const float tw =
        0.55f + 0.45f * std::sin(time_ * 9.0f + p.x * 0.07f + p.y * 0.05f);
    cairo_set_source_rgba(cr, p.r, p.g, p.b, a * (0.45f + tw * 0.55f));
    cairo_arc(cr, p.x, p.y, p.size * (0.7f + tw * 0.6f), 0, kTau);
    cairo_fill(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, a * tw * 0.7f);
    cairo_arc(cr, p.x, p.y, p.size * 0.45f, 0, kTau);
    cairo_fill(cr);
  }
}

void BeatStage::draw_kaleido(cairo_t* cr, int width, int height) {
  // Mirrored petal mandala: concentric diamond facets with fold symmetry.
  // Ambient spin stays smooth; beat only blooms the rings.
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  const float cx = width * 0.5f;
  const float cy = height * 0.5f;
  const float min_dim = static_cast<float>(std::min(width, height));
  constexpr int folds = 8;
  constexpr int rings = 4;
  const float spin = time_ * 0.28f + cam_spin_ * 0.35f;
  const float bloom = 1.0f + pulse_ * 0.2f + overall_ * 0.06f;

  cairo_set_source_rgba(cr, r, g, b, 0.2 + pulse_ * 0.25);
  cairo_arc(cr, cx, cy, 10.0 + pulse_ * 16.0, 0, kTau);
  cairo_fill(cr);

  for (int ring = rings - 1; ring >= 0; --ring) {
    const float t = (ring + 1) / static_cast<float>(rings);
    const float rad = min_dim * (0.07f + t * 0.34f) * bloom;
    const float petal = min_dim * (0.035f + (1.0f - t) * 0.045f) * bloom;
    const float alpha = 0.14f + (1.0f - t) * 0.4f + pulse_ * 0.22f;
    const float ring_spin = spin * ((ring & 1) ? -0.75f : 1.0f);
    const float half = (kTau / folds) * 0.38f;

    for (int f = 0; f < folds; ++f) {
      const float a = f * (kTau / folds) + ring_spin;
      const bool alt = ((f + ring) & 1) == 0;
      const float tip_x = cx + std::cos(a) * (rad + petal);
      const float tip_y = cy + std::sin(a) * (rad + petal);
      const float base_x = cx + std::cos(a) * (rad - petal * 0.85f);
      const float base_y = cy + std::sin(a) * (rad - petal * 0.85f);
      const float s0x = cx + std::cos(a - half) * rad;
      const float s0y = cy + std::sin(a - half) * rad;
      const float s1x = cx + std::cos(a + half) * rad;
      const float s1y = cy + std::sin(a + half) * rad;

      cairo_set_source_rgba(cr, alt ? r : r2, alt ? g : g2, alt ? b : b2,
                            alpha * 0.55);
      cairo_move_to(cr, tip_x, tip_y);
      cairo_line_to(cr, s0x, s0y);
      cairo_line_to(cr, base_x, base_y);
      cairo_line_to(cr, s1x, s1y);
      cairo_close_path(cr);
      cairo_fill(cr);

      cairo_set_source_rgba(cr, alt ? r : r2, alt ? g : g2, alt ? b : b2,
                            alpha);
      cairo_set_line_width(cr, 1.4 + pulse_ * 1.2);
      cairo_move_to(cr, tip_x, tip_y);
      cairo_line_to(cr, s0x, s0y);
      cairo_line_to(cr, base_x, base_y);
      cairo_line_to(cr, s1x, s1y);
      cairo_close_path(cr);
      cairo_stroke(cr);

      // Soft node at the outer tip.
      cairo_set_source_rgba(cr, alt ? r2 : r, alt ? g2 : g, alt ? b2 : b,
                            0.25 + pulse_ * 0.45);
      cairo_arc(cr, tip_x, tip_y, 2.2 + pulse_ * 2.8, 0, kTau);
      cairo_fill(cr);
    }

    // Connecting ring between petal tips for stained-glass feel.
    cairo_set_source_rgba(cr, (ring & 1) ? r2 : r, (ring & 1) ? g2 : g,
                          (ring & 1) ? b2 : b, 0.1 + pulse_ * 0.2);
    cairo_set_line_width(cr, 1.2);
    cairo_arc(cr, cx, cy, rad + petal * 0.15f, 0, kTau);
    cairo_stroke(cr);
  }
}

void BeatStage::draw_vortex(cairo_t* cr, int width, int height) {
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  const float cx = width * 0.5f;
  const float cy = height * 0.5f;
  const float min_dim = static_cast<float>(std::min(width, height));
  const float spin = time_ * 0.85f;
  for (int i = 0; i < 8; ++i) {
    const float t = i / 8.0f;
    const float rad =
        (16.0f + t * min_dim * 0.72f) * (1.0f + pulse_ * 0.05f);
    const float a = (1.0f - t) * (0.12f + pulse_ * 0.28f);
    cairo_set_source_rgba(cr, (i & 1) ? r2 : r, (i & 1) ? g2 : g,
                          (i & 1) ? b2 : b, a);
    cairo_set_line_width(cr, 1.5 + pulse_ * 0.5);
    cairo_arc(cr, cx, cy, rad, spin + t * 0.4f, spin + t * 0.4f + 4.2f);
    cairo_stroke(cr);
  }

  for (const auto& p : particles_) {
    const float a = std::clamp(p.life / p.max_life, 0.0f, 1.0f);
    const float rad = p.size * (0.95f + a * 0.2f);
    cairo_set_source_rgba(cr, p.r, p.g, p.b, 0.14 + a * 0.28);
    cairo_arc(cr, p.x, p.y, rad * 1.35f, 0, kTau);
    cairo_fill(cr);
    cairo_set_source_rgba(cr, p.r, p.g, p.b, 0.5 + a * 0.5);
    cairo_arc(cr, p.x, p.y, rad, 0, kTau);
    cairo_fill(cr);
  }
}

void BeatStage::draw_lattice(cairo_t* cr, int width, int height) {
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  constexpr int grid = 7;
  float pts[grid][grid][2];
  for (int j = 0; j < grid; ++j) {
    for (int i = 0; i < grid; ++i) {
      const float u = (i / static_cast<float>(grid - 1) - 0.5f) * 2.0f;
      const float v = (j / static_cast<float>(grid - 1) - 0.5f) * 2.0f;
      const float wave =
          std::sin(time_ * 2.0f + u * 3.0f + v * 2.0f) * (0.15f + pulse_ * 0.25f);
      float sx = 0;
      float sy = 0;
      project3(u + wave, v + wave * 0.6f, 0.35f + std::sin(time_ + i + j) * 0.2f,
               sx, sy, width, height);
      pts[j][i][0] = sx;
      pts[j][i][1] = sy;
    }
  }
  for (int j = 0; j < grid; ++j) {
    for (int i = 0; i < grid; ++i) {
      const bool alt = ((i + j) & 1) == 0;
      cairo_set_source_rgba(cr, alt ? r : r2, alt ? g : g2, alt ? b : b2,
                            0.35 + pulse_ * 0.45);
      cairo_arc(cr, pts[j][i][0], pts[j][i][1], 2.0 + pulse_ * 2.5, 0, kTau);
      cairo_fill(cr);
      cairo_set_line_width(cr, 1.2);
      cairo_set_source_rgba(cr, alt ? r : r2, alt ? g : g2, alt ? b : b2,
                            0.18 + pulse_ * 0.3);
      if (i + 1 < grid) {
        cairo_move_to(cr, pts[j][i][0], pts[j][i][1]);
        cairo_line_to(cr, pts[j][i + 1][0], pts[j][i + 1][1]);
        cairo_stroke(cr);
      }
      if (j + 1 < grid) {
        cairo_move_to(cr, pts[j][i][0], pts[j][i][1]);
        cairo_line_to(cr, pts[j + 1][i][0], pts[j + 1][i][1]);
        cairo_stroke(cr);
      }
    }
  }
  // Warp stars drifting through the mesh.
  draw_starfield(cr, width, height);
}

void BeatStage::draw_track_text_cairo(cairo_t* cr, float cx, float cy,
                                      float scale, float alpha, bool with_artist,
                                      bool with_album) const {
  if (presentation_ || !has_track_text() || alpha <= 0.001f) {
    return;
  }
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);

  cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                         CAIRO_FONT_WEIGHT_BOLD);
  const float title_size = std::clamp(18.0f * scale, 11.0f, 42.0f);
  cairo_set_font_size(cr, title_size);
  const std::string& title =
      track_title_.empty() ? track_artist_ : track_title_;
  cairo_text_extents_t ext{};
  cairo_text_extents(cr, title.c_str(), &ext);
  const float tx = cx - ext.width * 0.5f - ext.x_bearing;
  const float ty = cy - ext.height * 0.15f;
  // Soft glow passes.
  for (int i = 3; i >= 1; --i) {
    const float glow_a = alpha * (0.08f + pulse_ * 0.06f) * static_cast<float>(i);
    cairo_set_source_rgba(cr, r, g, b, glow_a);
    cairo_move_to(cr, tx, ty);
    cairo_text_path(cr, title.c_str());
    cairo_set_line_width(cr, 1.2 + i * 1.8 + pulse_ * 2.0);
    cairo_stroke(cr);
  }
  cairo_set_source_rgba(cr, r, g, b, alpha * (0.85 + pulse_ * 0.15));
  cairo_move_to(cr, tx, ty);
  cairo_show_text(cr, title.c_str());

  float y = ty + title_size * 0.95f;
  if (with_artist && !track_artist_.empty() && track_artist_ != title) {
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_NORMAL);
    const float artist_size = std::clamp(12.0f * scale, 9.0f, 22.0f);
    cairo_set_font_size(cr, artist_size);
    cairo_text_extents(cr, track_artist_.c_str(), &ext);
    cairo_set_source_rgba(cr, r2, g2, b2, alpha * 0.8);
    cairo_move_to(cr, cx - ext.width * 0.5f - ext.x_bearing, y);
    cairo_show_text(cr, track_artist_.c_str());
    y += artist_size * 1.05f;
  }
  if (with_album && !track_album_.empty()) {
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_ITALIC,
                           CAIRO_FONT_WEIGHT_NORMAL);
    const float album_size = std::clamp(10.0f * scale, 8.0f, 16.0f);
    cairo_set_font_size(cr, album_size);
    cairo_text_extents(cr, track_album_.c_str(), &ext);
    cairo_set_source_rgba(cr, r2, g2, b2, alpha * 0.55);
    cairo_move_to(cr, cx - ext.width * 0.5f - ext.x_bearing, y);
    cairo_show_text(cr, track_album_.c_str());
  }
}

void BeatStage::draw_title_wave(cairo_t* cr, int width, int height) {
  draw_pulse_rings(cr, width, height);
  const float cx = width * 0.5f;
  const float base_y = height * 0.48f;
  const float wave = std::sin(time_ * 1.4f) * (8.0f + pulse_ * 14.0f);
  const float scale = cam_zoom_ * (0.95f + pulse_ * 0.35f + overall_ * 0.1f);
  draw_track_text_cairo(cr, cx + std::sin(time_ * 0.7f) * 6.0f, base_y + wave,
                        scale, 0.95f, true, false);
}

void BeatStage::draw_name_halo(cairo_t* cr, int width, int height) {
  draw_pulse_rings(cr, width, height);
  draw_starburst(cr, width, height);
  const float scale = cam_zoom_ * (1.0f + pulse_ * 0.4f);
  draw_track_text_cairo(cr, width * 0.5f, height * 0.5f, scale, 0.95f, true,
                        true);
}

void BeatStage::draw_credit_fly(cairo_t* cr, int width, int height) {
  draw_starfield(cr, width, height);
  // Credits rising toward the viewer with perspective-ish scale.
  for (int i = 0; i < 5; ++i) {
    const float t =
        std::fmod(time_ * 0.22f + i * 0.2f, 1.0f);
    const float z = 0.15f + t * 1.8f;
    const float scale = (0.35f + (1.0f - t) * 1.1f) * cam_zoom_;
    const float alpha = (1.0f - t) * (0.35f + pulse_ * 0.45f);
    float sx = 0;
    float sy = 0;
    project3(0.0f, (t - 0.5f) * 0.9f, z * 0.4f, sx, sy, width, height);
    draw_track_text_cairo(cr, sx, sy, scale, alpha, i % 2 == 0, false);
  }
}

void BeatStage::draw_echo_stack(cairo_t* cr, int width, int height) {
  // Slow carousel of a few readable credits — beat only scales gently so
  // positions don't jitter.
  const float cx = width * 0.5f;
  const float cy = height * 0.5f;
  constexpr int copies = 5;
  const float spin = time_ * 0.32f;
  const float orbit_x = std::min(width, height) * 0.14f;
  const float orbit_y = std::min(width, height) * 0.055f;
  const float beat = 1.0f + pulse_ * 0.1f;

  struct Layer {
    int index = 0;
    float depth = 0;
    float ang = 0;
  };
  std::array<Layer, copies> layers{};
  for (int i = 0; i < copies; ++i) {
    layers[static_cast<std::size_t>(i)].index = i;
    layers[static_cast<std::size_t>(i)].ang = spin + i * (kTau / copies);
    layers[static_cast<std::size_t>(i)].depth =
        0.5f + 0.5f * std::cos(layers[static_cast<std::size_t>(i)].ang);
  }
  std::sort(layers.begin(), layers.end(),
            [](const Layer& a, const Layer& b) { return a.depth < b.depth; });

  for (const auto& layer : layers) {
    const float x = cx + std::cos(layer.ang) * orbit_x * beat;
    const float y = cy + std::sin(layer.ang) * orbit_y * beat;
    const float scale =
        cam_zoom_ * (0.52f + layer.depth * 0.58f) * beat;
    const float alpha = 0.22f + layer.depth * 0.78f;
    const float rot = layer.ang * 0.35f + time_ * 0.12f;
    const bool front = layer.depth > 0.82f;

    cairo_save(cr);
    cairo_translate(cr, x, y);
    cairo_rotate(cr, rot);
    if (front) {
      // Soft plate behind the lead card for contrast.
      cairo_set_source_rgba(cr, 0.02, 0.03, 0.06, 0.35 + pulse_ * 0.15);
      cairo_rectangle(cr, -width * 0.28, -28.0, width * 0.56, 56.0);
      cairo_fill(cr);
    }
    draw_track_text_cairo(cr, 0.0f, 0.0f, scale, alpha, front, false);
    cairo_restore(cr);
  }
}

void BeatStage::draw_idle(cairo_t* cr, int width, int height) {
  if (presentation_) {
    return;
  }
  cairo_set_source_rgba(cr, 0.75, 0.8, 0.9, 0.45);
  cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                         CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr, 13.0);
  const char* msg = "Play a song for visuals";
  cairo_text_extents_t extents{};
  cairo_text_extents(cr, msg, &extents);
  cairo_move_to(cr, (width - extents.width) * 0.5,
                height * 0.5 + extents.height * 0.5);
  cairo_show_text(cr, msg);
}

void BeatStage::draw(cairo_t* cr, int width, int height) {
  if (width <= 0 || height <= 0) {
    return;
  }
  draw_backdrop(cr, width, height);

  if (!active_ && rockets_.empty() && particles_.empty() && stars_.empty() &&
      pulse_ <= 0.02f) {
    draw_idle(cr, width, height);
    return;
  }

  if (effect_alpha_ <= 0.001f) {
    return;
  }

  // Draw FX into a group, then fade the whole layer for smooth transitions.
  cairo_push_group(cr);
  cairo_save(cr);
  // Mild camera motion for particle / ring effects; 3D-ish draws bake camera
  // into project3 / their own spin so we skip the 2D transform there.
  const bool bake_cam = effect_ == Effect::Helix || effect_ == Effect::Lattice ||
                        effect_ == Effect::StarField ||
                        effect_ == Effect::Kaleido || effect_ == Effect::Tunnel;
  if (effect_ == Effect::Vortex) {
    // Zoom only — rotating the stage would drag the locked inflow around the rim.
    cairo_translate(cr, width * 0.5, height * 0.5);
    cairo_scale(cr, cam_zoom_, cam_zoom_);
    cairo_translate(cr, -width * 0.5, -height * 0.5);
  } else if (!bake_cam) {
    apply_camera_cairo(cr, width, height);
  }

  switch (effect_) {
    case Effect::Fireworks:
      draw_fireworks(cr);
      break;
    case Effect::PulseRings:
      draw_pulse_rings(cr, width, height);
      break;
    case Effect::NeonBars:
      draw_neon_bars(cr, width, height);
      break;
    case Effect::Starburst:
      draw_starburst(cr, width, height);
      break;
    case Effect::Fountain:
      draw_fountain(cr);
      break;
    case Effect::Orbits:
      draw_orbits(cr, width, height);
      break;
    case Effect::Rain:
      draw_rain(cr);
      break;
    case Effect::Tunnel:
      draw_tunnel(cr, width, height);
      break;
    case Effect::ColorSnow:
      draw_color_snow(cr);
      break;
    case Effect::StarField:
      draw_starfield(cr, width, height);
      break;
    case Effect::Helix:
      draw_helix(cr, width, height);
      break;
    case Effect::Kaleido:
      draw_kaleido(cr, width, height);
      break;
    case Effect::Vortex:
      draw_vortex(cr, width, height);
      break;
    case Effect::Lattice:
      draw_lattice(cr, width, height);
      break;
    case Effect::TitleWave:
      draw_title_wave(cr, width, height);
      break;
    case Effect::NameHalo:
      draw_name_halo(cr, width, height);
      break;
    case Effect::CreditFly:
      draw_credit_fly(cr, width, height);
      break;
    case Effect::EchoStack:
      draw_echo_stack(cr, width, height);
      break;
    case Effect::Count:
      break;
  }
  cairo_restore(cr);
  cairo_pop_group_to_source(cr);
  cairo_paint_with_alpha(cr, effect_alpha_);
}

}  // namespace radio::ui

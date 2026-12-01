#include "ui/beat_stage.hpp"

#include "audio/beat_math.hpp"
#include "util/log.hpp"

#include <epoxy/gl.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>

namespace radio::ui {
namespace {

constexpr float kDt = 1.0f / 60.0f;
constexpr float kTau = 6.2831853f;
// Soft crossfade at each effect boundary (seconds).
constexpr float kEffectFade = 1.6f;

// Triangle mesh: soft discs (mode 0, uv = disc coords) and ribbons (mode 1,
// uv.x = across edge -1..1). Avoids gl_PointCoord (often broken under GtkGLArea).
constexpr const char* kGlVs = R"glsl(
#version 330 core
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;
layout(location = 2) in vec4 a_color;
uniform vec2 u_resolution;
out vec2 v_uv;
out vec4 v_color;
void main() {
  v_uv = a_uv;
  v_color = a_color;
  vec2 ndc = vec2(a_pos.x / u_resolution.x * 2.0 - 1.0,
                  1.0 - a_pos.y / u_resolution.y * 2.0);
  gl_Position = vec4(ndc, 0.0, 1.0);
}
)glsl";

constexpr const char* kGlFs = R"glsl(
#version 330 core
in vec2 v_uv;
in vec4 v_color;
uniform int u_mode;
uniform float u_pulse;
uniform float u_effect_alpha;
out vec4 frag;
void main() {
  float fx = clamp(u_effect_alpha, 0.0, 1.0);
  if (u_mode == 0) {
    float d = length(v_uv);
    // Avoid discard (breaks MSAA / some Mesa GtkGLArea paths); fade instead.
    float mask = 1.0 - smoothstep(0.82, 1.0, d);
    float core = exp(-d * d * 7.5);
    float glow = exp(-d * d * 2.1);
    float rim = smoothstep(1.0, 0.72, d) * smoothstep(0.45, 0.82, d);
    float heat = 1.0 + core * (1.35 + u_pulse * 0.8);
    float alpha = v_color.a * (glow * 0.72 + core * 0.55 + rim * 0.2) * mask * fx;
    // Premultiply for stable compositing over the opaque backdrop.
    vec3 rgb = v_color.rgb * heat * alpha;
    frag = vec4(rgb, alpha);
  } else {
    float soft = 1.0 - abs(v_uv.x);
    soft = soft * soft * (0.65 + soft * 0.35);
    float alpha = v_color.a * soft * fx;
    float heat = 1.0 + soft * (0.35 + u_pulse * 0.45);
    vec3 rgb = v_color.rgb * heat * alpha;
    frag = vec4(rgb, alpha);
  }
}
)glsl";

constexpr const char* kGlBgVs = R"glsl(
#version 330 core
out vec2 v_uv;
void main() {
  // Fullscreen triangle covering the NDC clip space.
  vec2 pos = vec2((gl_VertexID == 2) ? 3.0 : -1.0,
                  (gl_VertexID == 1) ? 3.0 : -1.0);
  gl_Position = vec4(pos, 0.0, 1.0);
  v_uv = pos * 0.5 + 0.5;
}
)glsl";

constexpr const char* kGlBgFs = R"glsl(
#version 330 core
in vec2 v_uv;
uniform vec2 u_resolution;
uniform float u_time;
uniform float u_pulse;
uniform float u_hue;
uniform float u_spin;
out vec4 frag;

vec3 hue_rgb(float h, float s, float v) {
  h = fract(h);
  float c = v * s;
  float x = c * (1.0 - abs(mod(h * 6.0, 2.0) - 1.0));
  float m = v - c;
  vec3 rgb;
  if (h < 1.0/6.0) rgb = vec3(c, x, 0.0);
  else if (h < 2.0/6.0) rgb = vec3(x, c, 0.0);
  else if (h < 3.0/6.0) rgb = vec3(0.0, c, x);
  else if (h < 4.0/6.0) rgb = vec3(0.0, x, c);
  else if (h < 5.0/6.0) rgb = vec3(x, 0.0, c);
  else rgb = vec3(c, 0.0, x);
  return rgb + m;
}

void main() {
  vec2 uv = v_uv;
  float aspect = u_resolution.x / max(u_resolution.y, 1.0);
  vec2 p = (uv - 0.5) * vec2(aspect, 1.0);
  float ca = cos(u_spin * 0.35 + u_time * 0.12);
  float sa = sin(u_spin * 0.35 + u_time * 0.12);
  p = mat2(ca, -sa, sa, ca) * p;

  float d = length(p);
  vec2 b1 = vec2(cos(u_time * 0.7), sin(u_time * 0.55)) * 0.38;
  vec2 b2 = vec2(cos(u_time * 0.45 + 2.1), sin(u_time * 0.9 + 1.3)) * 0.42;
  vec2 b3 = vec2(cos(u_time * 1.1 + 4.0), sin(u_time * 0.35 + 0.7)) * 0.28;
  float blobs = 0.0;
  blobs += 0.62 * exp(-dot(p - b1, p - b1) * 7.5);
  blobs += 0.48 * exp(-dot(p - b2, p - b2) * 5.5);
  blobs += 0.40 * exp(-dot(p - b3, p - b3) * 9.0);
  blobs += 0.22 * exp(-d * d * 3.5);

  float vig = smoothstep(1.25, 0.15, d);
  float pulse = u_pulse;
  vec3 c_deep = hue_rgb(u_hue + 0.55, 0.55, 0.06 + pulse * 0.04);
  vec3 c_mid = hue_rgb(u_hue, 0.75, 0.14 + blobs * 0.22 + pulse * 0.10);
  vec3 c_hot = hue_rgb(u_hue + 0.12, 0.85, 0.28 + pulse * 0.18);
  vec3 col = mix(c_deep, c_mid, clamp(blobs * vig, 0.0, 1.0));
  col = mix(col, c_hot, clamp(blobs * blobs * (0.35 + pulse), 0.0, 0.85));
  col *= vig;

  // Soft radial spokes for depth without hard geometry.
  float spokes = abs(sin(atan(p.y, p.x) * 6.0 + u_time * 0.8 + u_spin));
  col += hue_rgb(u_hue + 0.2, 0.6, 0.15) * spokes * (1.0 - smoothstep(0.1, 0.95, d)) *
         (0.04 + pulse * 0.08);

  float n = fract(sin(dot(uv * u_resolution, vec2(12.9898, 78.233)) + u_time * 17.0) *
                  43758.5453);
  col += (n - 0.5) * (0.02 + pulse * 0.03);
  frag = vec4(max(col, vec3(0.0)), 1.0);
}
)glsl";

// Textured quads for song title / artist (Cairo-rasterized atlas).
constexpr const char* kGlTextVs = R"glsl(
#version 330 core
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;
layout(location = 2) in vec4 a_color;
uniform vec2 u_resolution;
out vec2 v_uv;
out vec4 v_color;
void main() {
  v_uv = a_uv;
  v_color = a_color;
  vec2 ndc = vec2(a_pos.x / u_resolution.x * 2.0 - 1.0,
                  1.0 - a_pos.y / u_resolution.y * 2.0);
  gl_Position = vec4(ndc, 0.0, 1.0);
}
)glsl";

constexpr const char* kGlTextFs = R"glsl(
#version 330 core
in vec2 v_uv;
in vec4 v_color;
uniform sampler2D u_tex;
uniform float u_pulse;
uniform float u_effect_alpha;
out vec4 frag;
void main() {
  vec4 t = texture(u_tex, v_uv);
  float a = t.a * v_color.a * clamp(u_effect_alpha, 0.0, 1.0);
  float heat = 1.0 + u_pulse * 0.55;
  vec3 rgb = t.rgb * v_color.rgb * heat * a;
  frag = vec4(rgb, a);
}
)glsl";

void rotate2(float& x, float& y, float ang) {
  const float c = std::cos(ang);
  const float s = std::sin(ang);
  const float nx = x * c - y * s;
  const float ny = x * s + y * c;
  x = nx;
  y = ny;
}

}  // namespace

BeatStage::BeatStage() {
  root_ = gtk_overlay_new();
  gtk_widget_set_hexpand(root_, TRUE);
  gtk_widget_set_vexpand(root_, TRUE);
  gtk_widget_add_css_class(root_, "beat-stage");

  stage_stack_ = gtk_stack_new();
  gtk_widget_set_hexpand(stage_stack_, TRUE);
  gtk_widget_set_vexpand(stage_stack_, TRUE);
  gtk_widget_add_css_class(stage_stack_, "beat-stage-viewport");
  gtk_widget_set_cursor_from_name(stage_stack_, "pointer");
  gtk_overlay_set_child(GTK_OVERLAY(root_), stage_stack_);

  area_ = GTK_DRAWING_AREA(gtk_drawing_area_new());
  gtk_widget_set_hexpand(GTK_WIDGET(area_), TRUE);
  gtk_widget_set_vexpand(GTK_WIDGET(area_), TRUE);
  gtk_widget_set_cursor_from_name(GTK_WIDGET(area_), "pointer");
  gtk_drawing_area_set_draw_func(
      area_,
      +[](GtkDrawingArea*, cairo_t* cr, int width, int height, gpointer self) {
        static_cast<BeatStage*>(self)->draw(cr, width, height);
      },
      this, nullptr);
  gtk_stack_add_named(GTK_STACK(stage_stack_), GTK_WIDGET(area_), "cairo");
  gtk_stack_set_visible_child_name(GTK_STACK(stage_stack_), "cairo");
  bind_click_toggle(GTK_WIDGET(area_));

  lock_icon_ = gtk_image_new_from_icon_name("system-lock-screen-symbolic");
  gtk_image_set_pixel_size(GTK_IMAGE(lock_icon_), 12);
  gtk_widget_add_css_class(lock_icon_, "beat-stage-lock");
  gtk_widget_set_halign(lock_icon_, GTK_ALIGN_END);
  gtk_widget_set_valign(lock_icon_, GTK_ALIGN_END);
  gtk_widget_set_margin_end(lock_icon_, 6);
  gtk_widget_set_margin_bottom(lock_icon_, 6);
  gtk_widget_set_visible(lock_icon_, FALSE);
  gtk_widget_set_can_target(lock_icon_, FALSE);
  gtk_widget_set_tooltip_text(lock_icon_,
                              "Animation locked — click the stage to unlock");
  gtk_overlay_add_overlay(GTK_OVERLAY(root_), lock_icon_);
  update_lock_ui();

  for (int i = 0; i < 5; ++i) {
    Orbiter o;
    o.angle = i * (kTau / 5.0f);
    o.radius = 28.0f + i * 10.0f;
    o.speed = 0.8f + i * 0.25f;
    o.size = 5.0f + (i % 3);
    orbiters_.push_back(o);
  }
  pick_next_effect();
}

BeatStage::~BeatStage() { detach(); }

void BeatStage::detach() {
  set_foreground(nullptr);
  destroy_gl_resources();
  if (GTK_IS_DRAWING_AREA(area_)) {
    gtk_drawing_area_set_draw_func(area_, nullptr, nullptr, nullptr);
  }
  area_ = nullptr;
  gl_area_ = nullptr;
  stage_stack_ = nullptr;
  lock_icon_ = nullptr;
  root_ = nullptr;
  active_ = false;
  use_opengl_ = false;
  effect_locked_ = false;
  clear_transient();
}

void BeatStage::clear_transient() {
  rockets_.clear();
  particles_.clear();
  stars_.clear();
  cooldown_ = 0.0f;
  pulse_ = 0.0f;
  snow_spawn_ = 0.0f;
  bar_levels_.fill(0.0f);
}

void BeatStage::queue_redraw() {
  if (use_opengl_ && GTK_IS_GL_AREA(gl_area_)) {
    gtk_gl_area_queue_render(gl_area_);
    gtk_widget_queue_draw(GTK_WIDGET(gl_area_));
  } else if (GTK_IS_DRAWING_AREA(area_)) {
    gtk_widget_queue_draw(GTK_WIDGET(area_));
  }
}

int BeatStage::content_width() const {
  if (use_opengl_ && GTK_IS_GL_AREA(gl_area_)) {
    return gtk_widget_get_width(GTK_WIDGET(gl_area_));
  }
  if (GTK_IS_DRAWING_AREA(area_)) {
    return gtk_widget_get_width(GTK_WIDGET(area_));
  }
  return 0;
}

int BeatStage::content_height() const {
  if (use_opengl_ && GTK_IS_GL_AREA(gl_area_)) {
    return gtk_widget_get_height(GTK_WIDGET(gl_area_));
  }
  if (GTK_IS_DRAWING_AREA(area_)) {
    return gtk_widget_get_height(GTK_WIDGET(area_));
  }
  return 0;
}

void BeatStage::set_active(bool active) {
  if (active_ != active) {
    util::log_info("beat",
                   std::string{"active="} + (active ? "true" : "false") +
                       " renderer=" +
                       (use_opengl_ && gl_ready_ ? "opengl" : "cairo") +
                       " effect=" + effect_name(effect_));
  }
  active_ = active;
  if (!active) {
    clear_transient();
    queue_redraw();
  } else if (effect_locked_) {
    // Keep the pinned effect, including across fullscreen where set_active
    // runs again. A spent timer must not roll a new animation.
    effect_alpha_ = 1.0f;
  } else if (effect_timer_ <= 0.0f) {
    pick_next_effect();
  }
}

void BeatStage::reshuffle_effect_deck() {
  const int count = static_cast<int>(Effect::Count);
  for (int i = 0; i < count; ++i) {
    effect_deck_[static_cast<std::size_t>(i)] = static_cast<Effect>(i);
  }
  std::shuffle(effect_deck_.begin(), effect_deck_.end(), rng_);
  // Don't open a new deck on the effect we just finished.
  if (count > 1 && effect_deck_[0] == effect_) {
    std::uniform_int_distribution<int> swap_to(1, count - 1);
    std::swap(effect_deck_[0],
              effect_deck_[static_cast<std::size_t>(swap_to(rng_))]);
  }
  effect_deck_pos_ = 0;
}

const char* BeatStage::effect_name(Effect effect) {
  switch (effect) {
    case Effect::Fireworks:
      return "fireworks";
    case Effect::PulseRings:
      return "pulse_rings";
    case Effect::NeonBars:
      return "neon_bars";
    case Effect::Starburst:
      return "starburst";
    case Effect::Fountain:
      return "fountain";
    case Effect::Orbits:
      return "orbits";
    case Effect::Rain:
      return "rain";
    case Effect::Tunnel:
      return "tunnel";
    case Effect::ColorSnow:
      return "color_snow";
    case Effect::StarField:
      return "starfield";
    case Effect::Helix:
      return "helix";
    case Effect::Kaleido:
      return "kaleido";
    case Effect::Vortex:
      return "vortex";
    case Effect::Lattice:
      return "lattice";
    case Effect::TitleWave:
      return "title_wave";
    case Effect::NameHalo:
      return "name_halo";
    case Effect::CreditFly:
      return "credit_fly";
    case Effect::EchoStack:
      return "echo_stack";
    case Effect::Count:
      return "count";
  }
  return "unknown";
}

const char* BeatStage::effect_label(Effect effect) {
  switch (effect) {
    case Effect::Fireworks:
      return "Fireworks";
    case Effect::PulseRings:
      return "Pulse Rings";
    case Effect::NeonBars:
      return "Neon Bars";
    case Effect::Starburst:
      return "Starburst";
    case Effect::Fountain:
      return "Fountain";
    case Effect::Orbits:
      return "Orbits";
    case Effect::Rain:
      return "Rain";
    case Effect::Tunnel:
      return "Tunnel";
    case Effect::ColorSnow:
      return "Color Snow";
    case Effect::StarField:
      return "Starfield";
    case Effect::Helix:
      return "Helix";
    case Effect::Kaleido:
      return "Kaleido";
    case Effect::Vortex:
      return "Vortex";
    case Effect::Lattice:
      return "Lattice";
    case Effect::TitleWave:
      return "Title Wave";
    case Effect::NameHalo:
      return "Name Halo";
    case Effect::CreditFly:
      return "Credit Fly";
    case Effect::EchoStack:
      return "Echo Stack";
    case Effect::Count:
      return "Unknown";
  }
  return "Unknown";
}

bool BeatStage::has_track_text() const {
  return !track_title_.empty() || !track_artist_.empty();
}

void BeatStage::invalidate_text_texture() { text_texture_dirty_ = true; }

void BeatStage::set_track_info(std::string title, std::string artist,
                               std::string album) {
  if (title == track_title_ && artist == track_artist_ &&
      album == track_album_) {
    return;
  }
  track_title_ = std::move(title);
  track_artist_ = std::move(artist);
  track_album_ = std::move(album);
  invalidate_text_texture();
  util::log_info("beat",
                 std::string{"track_info title=\""} + track_title_ +
                     "\" artist=\"" + track_artist_ + "\" album=\"" +
                     track_album_ + "\"");
  queue_redraw();
}

void BeatStage::update_effect_alpha() {
  // Fade in over the first kEffectFade seconds, fade out over the last.
  // Hue/effect swaps happen at alpha≈0 so the cut is hidden.
  const float fade = kEffectFade;
  const float age = std::max(0.0f, effect_duration_ - effect_timer_);
  float a_in = 1.0f;
  float a_out = 1.0f;
  if (fade > 0.001f) {
    a_in = std::clamp(age / fade, 0.0f, 1.0f);
    a_out = std::clamp(effect_timer_ / fade, 0.0f, 1.0f);
  }
  float a = std::min(a_in, a_out);
  // Smoothstep for a softer ease.
  a = a * a * (3.0f - 2.0f * a);
  effect_alpha_ = std::clamp(a, 0.0f, 1.0f);
}

bool BeatStage::effect_uses_text(Effect effect) const {
  switch (effect) {
    case Effect::TitleWave:
    case Effect::NameHalo:
    case Effect::CreditFly:
    case Effect::EchoStack:
      return true;
    default:
      return false;
  }
}

void BeatStage::restore_parked_text_effect() {
  effect_ = parked_text_effect_;
  parked_text_lock_ = false;
  effect_locked_ = true;
  effect_alpha_ = 1.0f;
  if (effect_timer_ < 1.0f) {
    effect_timer_ = effect_duration_ > 1.0f ? effect_duration_ : 22.0f;
  }
  clear_transient();
  invalidate_text_texture();
  if (effect_ == Effect::CreditFly) {
    seed_starfield(use_opengl_ ? 220 : 140);
  }
  util::log_info("beat", std::string{"restore pinned text effect="} +
                             effect_name(effect_));
}

void BeatStage::pick_next_effect() {
  if (effect_deck_pos_ >= effect_deck_.size()) {
    reshuffle_effect_deck();
  }
  // Skip track-text FX when nothing is playing, and always during fullscreen
  // karaoke so title/artist/album lettering does not cover the lyrics.
  for (int tries = 0; tries < static_cast<int>(Effect::Count) * 2; ++tries) {
    if (effect_deck_pos_ >= effect_deck_.size()) {
      reshuffle_effect_deck();
    }
    effect_ = effect_deck_[effect_deck_pos_++];
    if (presentation_ && effect_uses_text(effect_)) {
      continue;
    }
    if (effect_uses_text(effect_) && !has_track_text()) {
      continue;
    }
    break;
  }
  if ((presentation_ && effect_uses_text(effect_)) ||
      (effect_uses_text(effect_) && !has_track_text())) {
    effect_ = Effect::Fireworks;
  }
  // Base 19–28s (+10s vs previous 9–18), with fade in/out inside that window.
  effect_duration_ =
      std::uniform_real_distribution<float>(19.0f, 28.0f)(rng_);
  effect_timer_ = effect_duration_;
  effect_alpha_ = 0.0f;
  clear_transient();
  // Palette shift while the outgoing FX is fully faded (alpha ~0).
  hue_ = std::fmod(
      hue_ + std::uniform_real_distribution<float>(0.12f, 0.37f)(rng_), 1.0f);
  if (effect_uses_text(effect_)) {
    invalidate_text_texture();
  }

  if (effect_ == Effect::StarField || effect_ == Effect::Lattice ||
      effect_ == Effect::CreditFly) {
    const int base = effect_ == Effect::Lattice ? 64 : 140;
    seed_starfield(use_opengl_ ? base + 80 : base);
  } else if (effect_ == Effect::ColorSnow) {
    const int width = content_width();
    const int height = content_height();
    if (width > 8 && height > 8) {
      spawn_snow(width, height, 0.55f, use_opengl_ ? 84 : 48);
    }
  } else if (effect_ == Effect::Vortex) {
    const int width = content_width();
    const int height = content_height();
    if (width > 8 && height > 8) {
      // Sparse field — fewer orbs so they don't merge into blobs.
      spawn_vortex_stream(width, height, 0.55f, use_opengl_ ? 36 : 28);
    }
  }

  update_effect_alpha();
  update_lock_ui();
  util::log_info(
      "beat",
      std::string{"effect="} + effect_name(effect_) +
          " duration_s=" + std::to_string(effect_duration_) +
          " fade_s=" + std::to_string(kEffectFade) +
          " renderer=" + (use_opengl_ && gl_ready_ ? "opengl" : "cairo") +
          " size=" + std::to_string(content_width()) + "x" +
          std::to_string(content_height()) +
          " particles=" + std::to_string(particles_.size()) +
          " stars=" + std::to_string(stars_.size()) +
          " track=\"" + track_title_ + "\"");
}

void BeatStage::color_from_hue(float hue, float sat, float val, float& r,
                               float& g, float& b) const {
  hue = std::fmod(std::fmod(hue, 1.0f) + 1.0f, 1.0f);
  sat = std::clamp(sat, 0.0f, 1.0f);
  val = std::clamp(val, 0.0f, 1.0f);
  const float c = val * sat;
  const float x = c * (1.0f - std::fabs(std::fmod(hue * 6.0f, 2.0f) - 1.0f));
  const float m = val - c;
  float rp = 0;
  float gp = 0;
  float bp = 0;
  const int sector = static_cast<int>(hue * 6.0f) % 6;
  switch (sector) {
    case 0:
      rp = c;
      gp = x;
      break;
    case 1:
      rp = x;
      gp = c;
      break;
    case 2:
      gp = c;
      bp = x;
      break;
    case 3:
      gp = x;
      bp = c;
      break;
    case 4:
      rp = x;
      bp = c;
      break;
    default:
      rp = c;
      bp = x;
      break;
  }
  r = rp + m;
  g = gp + m;
  b = bp + m;
}

void BeatStage::current_palette(float& r, float& g, float& b, float& r2,
                                float& g2, float& b2) const {
  color_from_hue(hue_, 0.9f, 1.0f, r, g, b);
  color_from_hue(std::fmod(hue_ + 0.18f, 1.0f), 0.85f, 0.95f, r2, g2, b2);
}

void BeatStage::on_levels(float bass, float overall) {
  if (!active_) {
    return;
  }
  bass_ = bass;
  overall_ = overall;
  audio::BeatOnsetState onset{bass_ema_, cooldown_};
  const auto hit = audio::detect_beat_onset(onset, bass, overall, 0.0f);
  bass_ema_ = onset.bass_ema;
  cooldown_ = onset.cooldown;
  pulse_ = std::max(pulse_, hit.pulse);
  hue_ = std::fmod(hue_ + 0.0025f + overall * 0.01f + bass * 0.004f, 1.0f);

  for (std::size_t i = 0; i < bar_levels_.size(); ++i) {
    const float t = static_cast<float>(i) / (bar_levels_.size() - 1);
    const float target =
        std::clamp(overall * (0.35f + 0.65f * (1.0f - std::fabs(t - bass))) +
                       bass * (i < 4 ? 0.55f : 0.15f),
                   0.0f, 1.0f);
    if (target > bar_levels_[i]) {
      bar_levels_[i] = target;
    } else {
      bar_levels_[i] = bar_levels_[i] * 0.78f + target * 0.22f;
    }
  }

  if (hit.hit) {
    const int width = content_width();
    const int height = content_height();
    if (width > 8 && height > 8) {
      on_beat_hit(width, height, hit.energy);
    }
  }
}

void BeatStage::on_beat_hit(int width, int height, float energy) {
  pulse_ = std::max(pulse_, energy);
  switch (effect_) {
    case Effect::Fireworks:
      // Instant burst on the hit; rockets are a secondary delayed bloom.
      spawn_burst(width, height, energy);
      if (energy > 0.55f) {
        launch_rocket(width, height, energy);
      }
      if (energy > 0.85f) {
        launch_rocket(width, height, energy * 0.8f);
      }
      break;
    case Effect::Fountain:
      spawn_fountain(width, height, energy);
      break;
    case Effect::Rain:
      spawn_rain(width, height, energy);
      break;
    case Effect::ColorSnow:
      spawn_snow(width, height, energy, 10 + static_cast<int>(energy * 22.0f));
      break;
    case Effect::StarField:
    case Effect::Lattice:
    case Effect::CreditFly:
      // Warp boost is driven by pulse_ in tick/draw; sprinkle fresh stars.
      for (int i = 0; i < 6 + static_cast<int>(energy * 10.0f); ++i) {
        Star star;
        reset_star(star, true);
        stars_.push_back(star);
      }
      break;
    case Effect::Vortex:
      spawn_vortex_stream(width, height, energy,
                          2 + static_cast<int>(energy * 4.0f));
      break;
    case Effect::Helix:
      spawn_helix_glitter(width, height, energy);
      break;
    case Effect::TitleWave:
    case Effect::NameHalo:
    case Effect::EchoStack:
      spawn_burst(width, height, energy * 0.7f);
      break;
    case Effect::Kaleido:
      // Geometry is the show — avoid random burst spray over the mandala.
      break;
    case Effect::PulseRings:
    case Effect::NeonBars:
    case Effect::Starburst:
    case Effect::Orbits:
    case Effect::Tunnel:
    case Effect::Count:
      break;
  }
}

void BeatStage::launch_rocket(int width, int height, float energy) {
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  const bool alt = std::uniform_int_distribution<int>(0, 1)(rng_) == 1;

  Rocket rocket;
  rocket.x = std::uniform_real_distribution<float>(width * 0.12f,
                                                   width * 0.88f)(rng_);
  // Start mid-low and explode quickly so secondary blooms stay near the beat.
  rocket.y = height * 0.72f;
  rocket.vx = std::uniform_real_distribution<float>(-40.0f, 40.0f)(rng_);
  rocket.vy = -(320.0f + energy * 220.0f);
  rocket.fuse =
      std::uniform_real_distribution<float>(0.28f, 0.48f)(rng_) * height;
  rocket.r = alt ? r2 : r;
  rocket.g = alt ? g2 : g;
  rocket.b = alt ? b2 : b;
  rockets_.push_back(rocket);
}

void BeatStage::explode(const Rocket& rocket) {
  std::uniform_real_distribution<float> angle(0.0f, kTau);
  std::uniform_real_distribution<float> speed(35.0f, 230.0f);
  std::uniform_real_distribution<float> life(0.4f, 1.15f);
  const int count = 26 + static_cast<int>(speed(rng_) / 14.0f);
  for (int i = 0; i < count; ++i) {
    const float a = angle(rng_);
    const float s = speed(rng_);
    Particle p;
    p.x = rocket.x;
    p.y = rocket.y;
    p.vx = std::cos(a) * s;
    p.vy = std::sin(a) * s;
    p.max_life = life(rng_);
    p.life = p.max_life;
    p.r = rocket.r;
    p.g = rocket.g;
    p.b = rocket.b;
    p.size = std::uniform_real_distribution<float>(1.4f, 3.1f)(rng_);
    particles_.push_back(p);
  }
}

void BeatStage::spawn_burst(int width, int height, float energy) {
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  Rocket flash;
  flash.x = std::uniform_real_distribution<float>(width * 0.18f,
                                                  width * 0.82f)(rng_);
  flash.y = std::uniform_real_distribution<float>(height * 0.22f,
                                                  height * 0.62f)(rng_);
  const bool alt = std::uniform_int_distribution<int>(0, 1)(rng_) == 1;
  flash.r = alt ? r2 : r;
  flash.g = alt ? g2 : g;
  flash.b = alt ? b2 : b;
  explode(flash);
  if (energy > 0.75f) {
    Rocket flash2 = flash;
    flash2.x += std::uniform_real_distribution<float>(-60.0f, 60.0f)(rng_);
    flash2.y += std::uniform_real_distribution<float>(-40.0f, 40.0f)(rng_);
    flash2.r = alt ? r : r2;
    flash2.g = alt ? g : g2;
    flash2.b = alt ? b : b2;
    explode(flash2);
  }
}

void BeatStage::spawn_vortex_stream(int width, int height, float energy,
                                    int count) {
  // Large-scale rim of discrete orbs. Reject placements that sit too close so
  // they don't blob together.
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  const float cx = width * 0.5f;
  const float cy = height * 0.5f;
  const float rim = std::min(width, height) * 0.72f;
  constexpr float kMinSep = 34.0f;
  const float min_sep2 = kMinSep * kMinSep;
  for (int i = 0; i < count; ++i) {
    float x = cx;
    float y = cy;
    bool placed = false;
    for (int attempt = 0; attempt < 10; ++attempt) {
      const float a = (count >= 8)
                          ? (i * (kTau / static_cast<float>(count)) +
                             std::uniform_real_distribution<float>(-0.12f,
                                                                   0.12f)(rng_))
                          : std::uniform_real_distribution<float>(0.0f, kTau)(
                                rng_);
      // Prefer the outer half of the large vortex so the field stays open.
      const float rad =
          rim * std::uniform_real_distribution<float>(0.58f, 1.08f)(rng_);
      x = cx + std::cos(a) * rad;
      y = cy + std::sin(a) * rad;
      bool ok = true;
      for (const auto& other : particles_) {
        const float dx = other.x - x;
        const float dy = other.y - y;
        if (dx * dx + dy * dy < min_sep2) {
          ok = false;
          break;
        }
      }
      if (ok) {
        placed = true;
        break;
      }
    }
    if (!placed) {
      continue;
    }

    Particle p;
    p.x = x;
    p.y = y;
    p.vx = 0.0f;
    p.vy = 0.0f;
    p.max_life = std::uniform_real_distribution<float>(3.0f, 5.8f)(rng_);
    p.life = p.max_life;
    const bool alt = (i & 1) == 0;
    p.r = alt ? r : r2;
    p.g = alt ? g : g2;
    p.b = alt ? b : b2;
    if ((i % 4) == 0) {
      float fr = 1;
      float fg = 1;
      float fb = 1;
      color_from_hue(std::fmod(hue_ + (i % 5) * 0.07f, 1.0f), 0.7f, 1.0f, fr,
                     fg, fb);
      p.r = fr;
      p.g = fg;
      p.b = fb;
    }
    p.size = std::uniform_real_distribution<float>(2.4f, 4.2f)(rng_) *
             (0.9f + energy * 0.2f);
    particles_.push_back(p);
  }
}

void BeatStage::spawn_helix_glitter(int width, int height, float energy) {
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  const float spin = time_ * 0.55f;
  const float min_dim = static_cast<float>(std::min(width, height));
  const int count = 10 + static_cast<int>(energy * 22.0f);
  for (int i = 0; i < count; ++i) {
    const float t = std::uniform_real_distribution<float>(0.04f, 0.96f)(rng_);
    const int strand = std::uniform_int_distribution<int>(0, 1)(rng_);
    const float ang = t * kTau * 3.0f + spin + strand * (kTau * 0.5f);
    const float rad = 18.0f + t * min_dim * 0.28f;
    float wx = std::cos(ang) * rad * 0.018f;
    float wy = (t - 0.5f) * 1.6f;
    float wz = std::sin(ang) * rad * 0.018f + (t - 0.5f) * 0.25f;
    float sx = 0;
    float sy = 0;
    project3(wx, wy, wz, sx, sy, width, height);

    Particle p;
    p.x = sx + std::uniform_real_distribution<float>(-4.0f, 4.0f)(rng_);
    p.y = sy + std::uniform_real_distribution<float>(-4.0f, 4.0f)(rng_);
    p.vx = std::uniform_real_distribution<float>(-22.0f, 22.0f)(rng_);
    p.vy = std::uniform_real_distribution<float>(-28.0f, 10.0f)(rng_);
    p.max_life = std::uniform_real_distribution<float>(0.45f, 1.1f)(rng_);
    p.life = p.max_life;
    const bool alt = (i & 1) == 0;
    p.r = alt ? r : r2;
    p.g = alt ? g : g2;
    p.b = alt ? b : b2;
    p.size = std::uniform_real_distribution<float>(1.4f, 3.2f)(rng_) *
             (0.85f + energy * 0.4f);
    particles_.push_back(p);
  }
}

void BeatStage::spawn_fountain(int width, int height, float energy) {
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  const int count = 14 + static_cast<int>(energy * 18.0f);
  for (int i = 0; i < count; ++i) {
    Particle p;
    p.x = width * 0.5f + std::uniform_real_distribution<float>(-18.0f, 18.0f)(rng_);
    p.y = height - 6.0f;
    p.vx = std::uniform_real_distribution<float>(-70.0f, 70.0f)(rng_);
    p.vy = -(160.0f + energy * 220.0f +
             std::uniform_real_distribution<float>(0.0f, 80.0f)(rng_));
    p.max_life = std::uniform_real_distribution<float>(0.5f, 1.1f)(rng_);
    p.life = p.max_life;
    const bool alt = (i & 1) == 0;
    p.r = alt ? r : r2;
    p.g = alt ? g : g2;
    p.b = alt ? b : b2;
    p.size = std::uniform_real_distribution<float>(1.6f, 3.4f)(rng_);
    particles_.push_back(p);
  }
}

void BeatStage::spawn_rain(int width, int height, float energy) {
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  const int count = 10 + static_cast<int>(energy * 20.0f);
  for (int i = 0; i < count; ++i) {
    Particle p;
    p.x = std::uniform_real_distribution<float>(0.0f, static_cast<float>(width))(
        rng_);
    p.y = -8.0f;
    p.vx = std::uniform_real_distribution<float>(-20.0f, 20.0f)(rng_);
    p.vy = 180.0f + energy * 260.0f;
    p.max_life = std::uniform_real_distribution<float>(0.6f, 1.3f)(rng_);
    p.life = p.max_life;
    const bool alt = (i & 1) == 0;
    p.r = alt ? r : r2;
    p.g = alt ? g : g2;
    p.b = alt ? b : b2;
    p.size = std::uniform_real_distribution<float>(1.2f, 2.6f)(rng_);
    particles_.push_back(p);
  }
  (void)height;
}

void BeatStage::spawn_snow(int width, int height, float energy, int count) {
  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  for (int i = 0; i < count; ++i) {
    Particle p;
    p.x = std::uniform_real_distribution<float>(0.0f, static_cast<float>(width))(
        rng_);
    p.y = std::uniform_real_distribution<float>(-height * 0.15f,
                                                height * 0.35f)(rng_);
    p.vx = std::uniform_real_distribution<float>(-28.0f, 28.0f)(rng_);
    p.vy = 28.0f + energy * 70.0f +
           std::uniform_real_distribution<float>(0.0f, 45.0f)(rng_);
    p.max_life = std::uniform_real_distribution<float>(2.2f, 4.8f)(rng_);
    p.life = p.max_life;
    // Spread flake hues across the current palette + neighbors.
    float fr = 1;
    float fg = 1;
    float fb = 1;
    color_from_hue(std::fmod(hue_ + (i % 5) * 0.08f, 1.0f), 0.75f, 1.0f, fr,
                   fg, fb);
    if ((i % 3) == 0) {
      p.r = r2;
      p.g = g2;
      p.b = b2;
    } else if ((i & 1) == 0) {
      p.r = fr;
      p.g = fg;
      p.b = fb;
    } else {
      p.r = r;
      p.g = g;
      p.b = b;
    }
    p.size = std::uniform_real_distribution<float>(2.0f, 5.2f)(rng_);
    particles_.push_back(p);
  }
}

void BeatStage::reset_star(Star& star, bool scatter_depth) {
  star.x = std::uniform_real_distribution<float>(-0.95f, 0.95f)(rng_);
  star.y = std::uniform_real_distribution<float>(-0.95f, 0.95f)(rng_);
  star.z = scatter_depth
               ? std::uniform_real_distribution<float>(0.12f, 1.0f)(rng_)
               : 1.0f;
  float r = 1;
  float g = 1;
  float b = 1;
  color_from_hue(
      std::fmod(hue_ + std::uniform_real_distribution<float>(0.0f, 0.35f)(rng_),
                1.0f),
      0.55f, 1.0f, r, g, b);
  star.r = r;
  star.g = g;
  star.b = b;
  star.size = std::uniform_real_distribution<float>(1.1f, 2.6f)(rng_);
}

void BeatStage::seed_starfield(int count) {
  stars_.clear();
  stars_.reserve(static_cast<std::size_t>(count));
  for (int i = 0; i < count; ++i) {
    Star star;
    reset_star(star, true);
    stars_.push_back(star);
  }
}

void BeatStage::tick_fireworks() {
  for (auto& rocket : rockets_) {
    rocket.x += rocket.vx * kDt;
    rocket.y += rocket.vy * kDt;
    rocket.vy += 95.0f * kDt;
    Particle trail;
    trail.x = rocket.x;
    trail.y = rocket.y;
    trail.vx = -rocket.vx * 0.08f;
    trail.vy = 18.0f;
    trail.max_life = 0.22f;
    trail.life = trail.max_life;
    trail.r = rocket.r;
    trail.g = rocket.g;
    trail.b = rocket.b;
    trail.size = 1.3f;
    particles_.push_back(trail);
  }

  std::vector<Rocket> survivors;
  survivors.reserve(rockets_.size());
  for (const auto& rocket : rockets_) {
    if (rocket.y <= rocket.fuse || rocket.vy >= -18.0f) {
      explode(rocket);
    } else {
      survivors.push_back(rocket);
    }
  }
  rockets_.swap(survivors);

  for (auto& p : particles_) {
    p.x += p.vx * kDt;
    p.y += p.vy * kDt;
    p.vx *= 0.985f;
    p.vy = p.vy * 0.985f + 55.0f * kDt;
    p.life -= kDt;
  }
}

void BeatStage::tick_fountain() {
  for (auto& p : particles_) {
    p.x += p.vx * kDt;
    p.y += p.vy * kDt;
    p.vx *= 0.99f;
    p.vy = p.vy * 0.99f + 140.0f * kDt;
    p.life -= kDt;
  }
}

void BeatStage::tick_rain() {
  for (auto& p : particles_) {
    p.x += p.vx * kDt;
    p.y += p.vy * kDt;
    p.life -= kDt;
  }
}

float BeatStage::ambient_motion_scale() const {
  // OpenGL path reads faster visually (additive glow); ease ambient travel.
  return use_opengl_ ? 0.42f : 1.0f;
}

void BeatStage::tick_snow(int width, int height) {
  const float motion = ambient_motion_scale();
  snow_spawn_ -= kDt;
  if (active_ && snow_spawn_ <= 0.0f && width > 8 && height > 8) {
    spawn_snow(width, height, std::max(0.25f, overall_), 3);
    snow_spawn_ = 0.08f + (1.0f - std::clamp(overall_, 0.0f, 1.0f)) * 0.10f;
  }

  // Gust from beats stays full; sideways drift / fall are ambient.
  const float gust = pulse_ * 55.0f;
  for (auto& p : particles_) {
    p.x += (p.vx * motion + std::sin(time_ * 1.7f + p.y * 0.02f) * 18.0f * motion) *
           kDt;
    p.y += (p.vy * motion + gust) * kDt;
    p.life -= kDt;
    if (p.x < -12.0f) {
      p.x = static_cast<float>(width) + 8.0f;
    } else if (p.x > width + 12.0f) {
      p.x = -8.0f;
    }
    if (p.y > height + 12.0f) {
      p.life = 0.0f;
    }
  }
}

void BeatStage::tick_starfield(int width, int height) {
  (void)width;
  (void)height;
  if (stars_.empty() && active_) {
    seed_starfield(110);
  }
  // Cruise slowly under OpenGL; beat pulse still kicks warp speed.
  const float motion = ambient_motion_scale();
  const float speed =
      0.55f * motion + pulse_ * 1.8f + overall_ * 0.45f * motion;
  for (auto& star : stars_) {
    star.z -= speed * kDt;
    if (star.z <= 0.05f) {
      reset_star(star, false);
    }
  }
  if (stars_.size() > 160) {
    stars_.resize(160);
  }
}

void BeatStage::tick_orbits(float energy) {
  const float motion = ambient_motion_scale();
  for (auto& o : orbiters_) {
    // Ambient orbit slowed; energy keeps beat-reactive angular punch.
    o.speed = 0.7f * motion + energy * 2.8f + o.radius * 0.01f * motion;
    o.angle += o.speed * kDt;
    o.radius = std::clamp(
        o.radius + (energy - 0.4f) * 12.0f * kDt, 18.0f, 110.0f);
  }
}

void BeatStage::tick_vortex(int width, int height) {
  const float motion = ambient_motion_scale();
  snow_spawn_ -= kDt;
  if (active_ && snow_spawn_ <= 0.0f && width > 8 && height > 8) {
    spawn_vortex_stream(width, height, std::max(0.25f, overall_), 1);
    snow_spawn_ = 0.18f;
  }
  const float cx = width * 0.5f;
  const float cy = height * 0.5f;
  // Steady swirl with a gentle pull — keep orbs out on the large ring longer.
  const float swirl = 1.7f * motion + pulse_ * 0.9f + overall_ * 0.9f * motion;
  for (auto& p : particles_) {
    float dx = p.x - cx;
    float dy = p.y - cy;
    const float dist = std::max(8.0f, std::sqrt(dx * dx + dy * dy));
    const float ang = swirl * kDt * (48.0f / dist);
    rotate2(dx, dy, ang);
    const float pull = 1.0f - (5.5f + pulse_ * 8.0f) * kDt / dist;
    p.x = cx + dx * pull;
    p.y = cy + dy * pull;
    p.life -= kDt * 0.35f;
    // Retire before the center pile-up.
    if (dist < 36.0f) {
      p.life = 0.0f;
    }
  }
}

void BeatStage::tick_camera(float energy) {
  const float motion = ambient_motion_scale();
  // Slow ambient breathe/spin; beat punch on zoom stays full strength.
  const float breathe = std::sin(time_ * 0.85f) * 0.07f * motion;
  const float punch = energy * 0.22f;
  const float target = 1.0f + breathe + punch;
  cam_zoom_ = cam_zoom_ * 0.88f + target * 0.12f;
  cam_spin_ += (0.18f * motion + energy * 1.1f + overall_ * 0.4f * motion) * kDt;
  if (cam_spin_ > kTau) {
    cam_spin_ -= kTau;
  }
  cam_tilt_ = std::sin(time_ * 0.62f + energy) * 0.18f * motion + energy * 0.1f;
}

void BeatStage::project3(float x, float y, float z, float& sx, float& sy,
                         int width, int height) const {
  // Tilt around X, then spin around Z, then soft perspective.
  const float ct = std::cos(cam_tilt_);
  const float st = std::sin(cam_tilt_);
  float y1 = y * ct - z * st;
  float z1 = y * st + z * ct;
  float x2 = x;
  float y2 = y1;
  rotate2(x2, y2, cam_spin_ * 0.55f);
  const float depth = std::max(0.18f, z1 + 2.4f);
  const float scale =
      (0.48f * std::min(width, height) * cam_zoom_) / depth;
  sx = width * 0.5f + x2 * scale;
  sy = height * 0.5f + y2 * scale;
}

void BeatStage::apply_camera_cairo(cairo_t* cr, int width,
                                   int height) const {
  cairo_translate(cr, width * 0.5, height * 0.5);
  cairo_scale(cr, cam_zoom_, cam_zoom_);
  cairo_rotate(cr, cam_spin_ * 0.25f);
  cairo_translate(cr, -width * 0.5, -height * 0.5);
}

bool BeatStage::tick() {
  if (!root_) {
    return false;
  }
  if (!active_ && rockets_.empty() && particles_.empty() && stars_.empty() &&
      pulse_ <= 0.01f) {
    return false;
  }

  // Advance the ambient animation clock slower under OpenGL; pulse_/hue stay
  // on real time so beat matching and color remain tight to the music.
  time_ += kDt * ambient_motion_scale();
  cooldown_ = std::max(0.0f, cooldown_ - kDt);
  pulse_ = std::max(0.0f, pulse_ * 0.86f - 0.012f);
  {
    float cam_e = std::max(pulse_, overall_);
    if (effect_ == Effect::Helix || effect_ == Effect::Vortex) {
      // Keep helix / vortex from whipping — soft breathe only.
      cam_e = overall_ * 0.25f + pulse_ * 0.08f;
    }
    tick_camera(cam_e);
  }

  if (active_) {
    if (effect_locked_) {
      // Pinned: hold this effect at full opacity; no cycle/fade.
      effect_alpha_ = 1.0f;
    } else {
      effect_timer_ -= kDt;
      if (effect_timer_ <= 0.0f) {
        // Switch while faded out; next effect starts at alpha 0 and fades in.
        pick_next_effect();
      } else {
        update_effect_alpha();
      }
    }
  } else {
    // Idle / draining: ease FX opacity down so leftovers don't pop off.
    effect_alpha_ = std::max(0.0f, effect_alpha_ - kDt / kEffectFade);
  }

  const int width = content_width();
  const int height = content_height();

  switch (effect_) {
    case Effect::Fireworks:
      tick_fireworks();
      break;
    case Effect::Fountain:
      tick_fountain();
      break;
    case Effect::Rain:
      tick_rain();
      break;
    case Effect::ColorSnow:
      tick_snow(width, height);
      break;
    case Effect::StarField:
    case Effect::Lattice:
    case Effect::CreditFly:
      tick_starfield(width, height);
      break;
    case Effect::Orbits:
      tick_orbits(std::max(pulse_, overall_));
      break;
    case Effect::Vortex:
      tick_vortex(width, height);
      break;
    case Effect::Helix:
      // Glitter drifts gently; don't use firework gravity.
      for (auto& p : particles_) {
        p.x += p.vx * kDt;
        p.y += p.vy * kDt;
        p.vx *= 0.97f;
        p.vy = p.vy * 0.97f - 8.0f * kDt;
        p.life -= kDt;
      }
      break;
    default:
      break;
  }

  particles_.erase(std::remove_if(particles_.begin(), particles_.end(),
                                  [](const Particle& p) {
                                    return p.life <= 0.0f;
                                  }),
                   particles_.end());
  if (particles_.size() > 900) {
    particles_.erase(particles_.begin(),
                     particles_.begin() +
                         static_cast<std::ptrdiff_t>(particles_.size() - 900));
  }

  queue_redraw();
  return active_ || !rockets_.empty() || !particles_.empty() ||
         !stars_.empty() || pulse_ > 0.01f;
}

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

bool BeatStage::gl_log_errors(const char* where) {
  bool any = false;
  for (;;) {
    const GLenum err = glGetError();
    if (err == GL_NO_ERROR) {
      break;
    }
    any = true;
    const char* name = "UNKNOWN";
    switch (err) {
      case GL_INVALID_ENUM:
        name = "INVALID_ENUM";
        break;
      case GL_INVALID_VALUE:
        name = "INVALID_VALUE";
        break;
      case GL_INVALID_OPERATION:
        name = "INVALID_OPERATION";
        break;
      case GL_INVALID_FRAMEBUFFER_OPERATION:
        name = "INVALID_FRAMEBUFFER_OPERATION";
        break;
      case GL_OUT_OF_MEMORY:
        name = "OUT_OF_MEMORY";
        break;
      default:
        break;
    }
    char code_buf[16];
    std::snprintf(code_buf, sizeof(code_buf), "%x",
                  static_cast<unsigned>(err));
    util::log_warn("beat", std::string{"gl_error where="} + where +
                               " code=0x" + code_buf + " name=" + name);
  }
  return any;
}

void BeatStage::fail_gl(const char* reason) {
  util::log_error("beat", std::string{"OpenGL home fx failed; falling back to "
                                      "Cairo. reason="} +
                              reason + " log_path=" + util::log_path());
  gl_failed_ = true;
  gl_ready_ = false;
  use_opengl_ = false;
  if (stage_stack_) {
    gtk_stack_set_visible_child_name(GTK_STACK(stage_stack_), "cairo");
  }
}

unsigned BeatStage::compile_shader(unsigned type, const char* src,
                                   const char* label) {
  const unsigned shader = glCreateShader(type);
  glShaderSource(shader, 1, &src, nullptr);
  glCompileShader(shader);
  int ok = 0;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[1024];
    glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
    util::log_error(
        "beat",
        std::string{"shader compile failed label="} + label +
            " type=" +
            (type == GL_VERTEX_SHADER
                 ? "vertex"
                 : (type == GL_FRAGMENT_SHADER ? "fragment" : "other")) +
            " info=" + log);
    glDeleteShader(shader);
    return 0;
  }
  util::log_debug("beat", std::string{"shader compile ok label="} + label);
  return shader;
}

unsigned BeatStage::link_program(unsigned vs, unsigned fs, const char* label) {
  const unsigned prog = glCreateProgram();
  glAttachShader(prog, vs);
  glAttachShader(prog, fs);
  glLinkProgram(prog);
  int ok = 0;
  glGetProgramiv(prog, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[1024];
    glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
    util::log_error("beat", std::string{"shader link failed label="} + label +
                                " info=" + log);
    glDeleteProgram(prog);
    return 0;
  }
  util::log_debug("beat", std::string{"shader link ok label="} + label +
                              " program=" + std::to_string(prog));
  return prog;
}

void BeatStage::destroy_gl_resources() {
  if (gl_ready_ || gl_program_ || gl_bg_program_ || gl_text_program_ ||
      gl_vao_ || gl_vbo_) {
    util::log_info("beat", "destroying OpenGL beat resources");
  }
  if ((gl_ready_ || gl_program_ || gl_vao_) && GTK_IS_GL_AREA(gl_area_)) {
    gtk_gl_area_make_current(gl_area_);
    if (!gtk_gl_area_get_error(gl_area_)) {
      if (gl_vbo_) {
        glDeleteBuffers(1, &gl_vbo_);
      }
      if (gl_vao_) {
        glDeleteVertexArrays(1, &gl_vao_);
      }
      if (gl_empty_vao_) {
        glDeleteVertexArrays(1, &gl_empty_vao_);
      }
      if (gl_text_tex_) {
        glDeleteTextures(1, &gl_text_tex_);
      }
      if (gl_program_) {
        glDeleteProgram(gl_program_);
      }
      if (gl_bg_program_) {
        glDeleteProgram(gl_bg_program_);
      }
      if (gl_text_program_) {
        glDeleteProgram(gl_text_program_);
      }
      gl_log_errors("destroy_gl_resources");
    }
  }
  gl_vbo_ = 0;
  gl_vao_ = 0;
  gl_empty_vao_ = 0;
  gl_text_tex_ = 0;
  gl_text_tex_w_ = 0;
  gl_text_tex_h_ = 0;
  text_texture_dirty_ = true;
  gl_program_ = 0;
  gl_bg_program_ = 0;
  gl_text_program_ = 0;
  gl_ready_ = false;
  gl_logged_first_frame_ = false;
  gl_logged_active_geometry_ = false;
  gl_logged_zero_size_ = false;
  gl_frames_ = 0;
}

void BeatStage::on_gl_realize() {
  if (!GTK_IS_GL_AREA(gl_area_)) {
    util::log_error("beat", "on_gl_realize: gl_area_ missing");
    return;
  }
  util::log_info("beat", "GL realize begin (need GL 3.3 core)");
  gtk_gl_area_make_current(gl_area_);
  if (GError* err = gtk_gl_area_get_error(gl_area_)) {
    fail_gl(err->message ? err->message : "gtk_gl_area_get_error");
    return;
  }

  const char* vendor =
      reinterpret_cast<const char*>(glGetString(GL_VENDOR));
  const char* renderer =
      reinterpret_cast<const char*>(glGetString(GL_RENDERER));
  const char* version =
      reinterpret_cast<const char*>(glGetString(GL_VERSION));
  const char* glsl =
      reinterpret_cast<const char*>(glGetString(GL_SHADING_LANGUAGE_VERSION));
  util::log_info("beat",
                 std::string{"GL context vendor="} + (vendor ? vendor : "?") +
                     " renderer=" + (renderer ? renderer : "?") +
                     " version=" + (version ? version : "?") +
                     " glsl=" + (glsl ? glsl : "?"));

  const unsigned vs = compile_shader(GL_VERTEX_SHADER, kGlVs, "mesh_vs");
  const unsigned fs = compile_shader(GL_FRAGMENT_SHADER, kGlFs, "mesh_fs");
  const unsigned bg_vs = compile_shader(GL_VERTEX_SHADER, kGlBgVs, "bg_vs");
  const unsigned bg_fs = compile_shader(GL_FRAGMENT_SHADER, kGlBgFs, "bg_fs");
  const unsigned text_vs =
      compile_shader(GL_VERTEX_SHADER, kGlTextVs, "text_vs");
  const unsigned text_fs =
      compile_shader(GL_FRAGMENT_SHADER, kGlTextFs, "text_fs");
  if (!vs || !fs || !bg_vs || !bg_fs || !text_vs || !text_fs) {
    if (vs) {
      glDeleteShader(vs);
    }
    if (fs) {
      glDeleteShader(fs);
    }
    if (bg_vs) {
      glDeleteShader(bg_vs);
    }
    if (bg_fs) {
      glDeleteShader(bg_fs);
    }
    if (text_vs) {
      glDeleteShader(text_vs);
    }
    if (text_fs) {
      glDeleteShader(text_fs);
    }
    fail_gl(!vs || !fs ? "mesh shader compile"
                       : (!bg_vs || !bg_fs ? "backdrop shader compile"
                                           : "text shader compile"));
    return;
  }
  gl_program_ = link_program(vs, fs, "mesh");
  gl_bg_program_ = link_program(bg_vs, bg_fs, "backdrop");
  gl_text_program_ = link_program(text_vs, text_fs, "text");
  glDeleteShader(vs);
  glDeleteShader(fs);
  glDeleteShader(bg_vs);
  glDeleteShader(bg_fs);
  glDeleteShader(text_vs);
  glDeleteShader(text_fs);
  if (!gl_program_ || !gl_bg_program_ || !gl_text_program_) {
    if (gl_program_) {
      glDeleteProgram(gl_program_);
      gl_program_ = 0;
    }
    if (gl_bg_program_) {
      glDeleteProgram(gl_bg_program_);
      gl_bg_program_ = 0;
    }
    if (gl_text_program_) {
      glDeleteProgram(gl_text_program_);
      gl_text_program_ = 0;
    }
    fail_gl(!gl_program_ ? "mesh program link"
                         : (!gl_bg_program_ ? "backdrop program link"
                                            : "text program link"));
    return;
  }

  gl_u_resolution_ = glGetUniformLocation(gl_program_, "u_resolution");
  gl_u_mode_ = glGetUniformLocation(gl_program_, "u_mode");
  gl_u_pulse_ = glGetUniformLocation(gl_program_, "u_pulse");
  gl_u_effect_alpha_ = glGetUniformLocation(gl_program_, "u_effect_alpha");
  gl_bg_u_resolution_ = glGetUniformLocation(gl_bg_program_, "u_resolution");
  gl_bg_u_time_ = glGetUniformLocation(gl_bg_program_, "u_time");
  gl_bg_u_pulse_ = glGetUniformLocation(gl_bg_program_, "u_pulse");
  gl_bg_u_hue_ = glGetUniformLocation(gl_bg_program_, "u_hue");
  gl_bg_u_spin_ = glGetUniformLocation(gl_bg_program_, "u_spin");
  gl_text_u_resolution_ =
      glGetUniformLocation(gl_text_program_, "u_resolution");
  gl_text_u_tex_ = glGetUniformLocation(gl_text_program_, "u_tex");
  gl_text_u_pulse_ = glGetUniformLocation(gl_text_program_, "u_pulse");
  gl_text_u_effect_alpha_ =
      glGetUniformLocation(gl_text_program_, "u_effect_alpha");

  util::log_info(
      "beat",
      std::string{"uniforms mesh(res="} + std::to_string(gl_u_resolution_) +
          " mode=" + std::to_string(gl_u_mode_) +
          " pulse=" + std::to_string(gl_u_pulse_) +
          " effect_alpha=" + std::to_string(gl_u_effect_alpha_) +
          ") bg(res=" + std::to_string(gl_bg_u_resolution_) +
          " time=" + std::to_string(gl_bg_u_time_) +
          " pulse=" + std::to_string(gl_bg_u_pulse_) +
          " hue=" + std::to_string(gl_bg_u_hue_) +
          " spin=" + std::to_string(gl_bg_u_spin_) + ")");

  if (gl_u_resolution_ < 0 || gl_u_mode_ < 0 || gl_bg_u_resolution_ < 0) {
    fail_gl("required shader uniforms missing");
    return;
  }

  glGenVertexArrays(1, &gl_empty_vao_);
  glGenVertexArrays(1, &gl_vao_);
  glGenBuffers(1, &gl_vbo_);
  glBindVertexArray(gl_vao_);
  glBindBuffer(GL_ARRAY_BUFFER, gl_vbo_);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(GlVertex),
                        reinterpret_cast<void*>(offsetof(GlVertex, x)));
  glEnableVertexAttribArray(1);
  glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(GlVertex),
                        reinterpret_cast<void*>(offsetof(GlVertex, u)));
  glEnableVertexAttribArray(2);
  glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(GlVertex),
                        reinterpret_cast<void*>(offsetof(GlVertex, r)));
  glBindVertexArray(0);

  glDisable(GL_CULL_FACE);
  glDisable(GL_DEPTH_TEST);
  glEnable(GL_BLEND);
  glBlendFunc(GL_SRC_ALPHA, GL_ONE);

  if (gl_log_errors("on_gl_realize")) {
    fail_gl("GL errors during realize setup");
    destroy_gl_resources();
    return;
  }

  gl_ready_ = true;
  gl_failed_ = false;
  gl_logged_first_frame_ = false;
  gl_frames_ = 0;
  util::log_info(
      "beat",
      std::string{"OpenGL beat stage ready pipeline=shaded_glow "
                  "programs(mesh="} +
          std::to_string(gl_program_) +
          " bg=" + std::to_string(gl_bg_program_) +
          ") vao=" + std::to_string(gl_vao_) +
          " empty_vao=" + std::to_string(gl_empty_vao_) +
          " vbo=" + std::to_string(gl_vbo_) +
          " log_path=" + util::log_path());
}

void BeatStage::on_gl_unrealize() {
  util::log_info("beat", "GL unrealize");
  destroy_gl_resources();
}

bool BeatStage::on_gl_render() {
  if (!gl_ready_ || !GTK_IS_GL_AREA(gl_area_)) {
    if (use_opengl_ && !gl_logged_zero_size_) {
      util::log_warn("beat",
                     std::string{"GL render skipped ready="} +
                         (gl_ready_ ? "true" : "false") +
                         " gl_area=" + (gl_area_ ? "yes" : "no"));
      gl_logged_zero_size_ = true;
    }
    return TRUE;
  }
  const int width = gtk_widget_get_width(GTK_WIDGET(gl_area_));
  const int height = gtk_widget_get_height(GTK_WIDGET(gl_area_));
  if (width <= 0 || height <= 0) {
    if (!gl_logged_zero_size_) {
      util::log_warn("beat",
                     "GL render skipped zero-size widget width=" +
                         std::to_string(width) +
                         " height=" + std::to_string(height));
      gl_logged_zero_size_ = true;
    }
    return TRUE;
  }
  gl_logged_zero_size_ = false;
  gtk_gl_area_make_current(gl_area_);
  if (GError* err = gtk_gl_area_get_error(gl_area_)) {
    fail_gl(err->message ? err->message : "render-time gtk_gl_area error");
    return TRUE;
  }
  // Bind the area's FBO explicitly (required on some GTK/Mesa paths).
  gtk_gl_area_attach_buffers(gl_area_);
  gl_draw_frame(width, height);
  glFlush();
  if (gl_log_errors("on_gl_render")) {
    // Keep going but leave a breadcrumb; repeated errors stay visible in log.
  }
  return TRUE;
}

void BeatStage::ensure_gl_area() {
  if (gl_area_) {
    return;
  }
  if (!stage_stack_) {
    util::log_error("beat", "ensure_gl_area: stage_stack_ missing");
    return;
  }
  if (gl_failed_) {
    util::log_warn("beat", "ensure_gl_area: skipped gl_failed=true");
    return;
  }
  gl_area_ = GTK_GL_AREA(gtk_gl_area_new());
  gtk_gl_area_set_allowed_apis(gl_area_, GDK_GL_API_GL);
  gtk_gl_area_set_required_version(gl_area_, 3, 3);
  // No depth buffer — screen-space additive FX only; an uncleared depth
  // buffer + accidental depth-test enable was a black-geometry footgun.
  gtk_gl_area_set_has_depth_buffer(gl_area_, FALSE);
  gtk_gl_area_set_has_stencil_buffer(gl_area_, FALSE);
  gtk_gl_area_set_auto_render(gl_area_, FALSE);
  gtk_widget_set_hexpand(GTK_WIDGET(gl_area_), TRUE);
  gtk_widget_set_vexpand(GTK_WIDGET(gl_area_), TRUE);
  if (!presentation_) {
    gtk_widget_set_cursor_from_name(GTK_WIDGET(gl_area_), "pointer");
  }
  g_signal_connect_swapped(gl_area_, "realize",
                           G_CALLBACK(+[](gpointer self) {
                             static_cast<BeatStage*>(self)->on_gl_realize();
                           }),
                           this);
  g_signal_connect_swapped(gl_area_, "unrealize",
                           G_CALLBACK(+[](gpointer self) {
                             static_cast<BeatStage*>(self)->on_gl_unrealize();
                           }),
                           this);
  g_signal_connect(
      gl_area_, "render",
      G_CALLBACK(+[](GtkGLArea*, GdkGLContext*, gpointer self) -> gboolean {
        return static_cast<BeatStage*>(self)->on_gl_render() ? TRUE : FALSE;
      }),
      this);
  gtk_stack_add_named(GTK_STACK(stage_stack_), GTK_WIDGET(gl_area_), "gl");
  bind_click_toggle(GTK_WIDGET(gl_area_));
  util::log_info("beat", "GtkGLArea created api=GL required=3.3 "
                         "auto_render=false depth=false");
}

bool BeatStage::set_use_opengl(bool enabled) {
  if (!root_ || !stage_stack_) {
    util::log_error("beat", "set_use_opengl: root/stack missing enabled=" +
                                std::to_string(enabled ? 1 : 0));
    return false;
  }
  if (!enabled) {
    use_opengl_ = false;
    gtk_stack_set_visible_child_name(GTK_STACK(stage_stack_), "cairo");
    util::log_info("beat", "OpenGL home fx off; stack=cairo");
    queue_redraw();
    return true;
  }
  if (gl_failed_) {
    util::log_warn("beat",
                   "OpenGL home fx unavailable after prior failure; "
                   "restart app to retry. log_path=" +
                       util::log_path());
    return false;
  }
  ensure_gl_area();
  if (!gl_area_) {
    util::log_error("beat", "OpenGL home fx enable failed: no GtkGLArea");
    return false;
  }
  use_opengl_ = true;
  gtk_stack_set_visible_child_name(GTK_STACK(stage_stack_), "gl");
  util::log_info(
      "beat",
      std::string{"OpenGL home fx on; stack=gl ready="} +
          (gl_ready_ ? "true" : "false (waiting for realize)") +
          " effect=" + effect_name(effect_) +
          " log_path=" + util::log_path());
  queue_redraw();
  return true;
}

void BeatStage::bind_click_toggle(GtkWidget* target) {
  if (!GTK_IS_WIDGET(target)) {
    return;
  }
  GtkGesture* gesture = gtk_gesture_click_new();
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gesture), GDK_BUTTON_PRIMARY);
  g_signal_connect(
      gesture, "released",
      G_CALLBACK(+[](GtkGestureClick*, gint n_press, gdouble, gdouble,
                     gpointer self) {
        if (n_press == 1) {
          static_cast<BeatStage*>(self)->on_stage_clicked();
        }
      }),
      this);
  gtk_widget_add_controller(target, GTK_EVENT_CONTROLLER(gesture));
}

void BeatStage::on_stage_clicked() {
  if (presentation_) {
    return;
  }
  set_effect_locked(!effect_locked_);
}

void BeatStage::set_foreground(GtkWidget* widget) {
  if (foreground_ == widget) {
    return;
  }
  if (GTK_IS_WIDGET(foreground_) && GTK_IS_WIDGET(root_) &&
      gtk_widget_get_parent(foreground_) == root_) {
    gtk_widget_unparent(foreground_);
  }
  foreground_ = nullptr;
  if (!GTK_IS_WIDGET(widget) || !GTK_IS_OVERLAY(root_)) {
    return;
  }
  if (gtk_widget_get_parent(widget) != nullptr) {
    gtk_widget_unparent(widget);
  }
  gtk_overlay_add_overlay(GTK_OVERLAY(root_), widget);
  gtk_widget_set_hexpand(widget, TRUE);
  gtk_widget_set_vexpand(widget, TRUE);
  gtk_widget_set_halign(widget, GTK_ALIGN_FILL);
  gtk_widget_set_valign(widget, GTK_ALIGN_FILL);
  gtk_widget_set_can_target(widget, FALSE);
  foreground_ = widget;
}

void BeatStage::set_presentation(bool enabled) {
  if (enabled == presentation_) {
    update_lock_ui();
    apply_stage_cursor();
    return;
  }
  if (enabled) {
    presentation_ = true;
    if (effect_uses_text(effect_)) {
      if (effect_locked_) {
        parked_text_effect_ = effect_;
        parked_text_lock_ = true;
        effect_locked_ = false;
      }
      pick_next_effect();
    }
  } else {
    presentation_ = false;
    if (parked_text_lock_) {
      restore_parked_text_effect();
    }
  }
  util::log_info("beat",
                 std::string{"presentation="} + (enabled ? "true" : "false") +
                     " effect_lock=" + (effect_locked_ ? "true" : "false") +
                     " effect=" + effect_name(effect_) +
                     " parked_text=" + (parked_text_lock_ ? "true" : "false"));
  update_lock_ui();
  apply_stage_cursor();
  queue_redraw();
}

void BeatStage::apply_stage_cursor() {
  auto apply = [this](GtkWidget* widget) {
    if (!GTK_IS_WIDGET(widget)) {
      return;
    }
    if (presentation_) {
      // Inherit the window cursor so fullscreen can hide the pointer.
      gtk_widget_set_cursor(widget, nullptr);
    } else {
      gtk_widget_set_cursor_from_name(widget, "pointer");
    }
  };
  apply(root_);
  apply(stage_stack_);
  apply(GTK_WIDGET(area_));
  apply(GTK_WIDGET(gl_area_));
}

void BeatStage::advance_effect() {
  if (effect_locked_) {
    set_effect_locked(false);
  }
  // Skipping chooses a new animation, so a text pin parked for fullscreen
  // is no longer the one to restore.
  parked_text_lock_ = false;
  pick_next_effect();
  util::log_info("beat",
                 std::string{"effect_advance effect="} + effect_name(effect_));
  queue_redraw();
}

void BeatStage::set_effect_locked(bool locked) {
  if (effect_locked_ == locked) {
    update_lock_ui();
    return;
  }
  effect_locked_ = locked;
  if (effect_locked_) {
    effect_alpha_ = 1.0f;
  }
  util::log_info("beat",
                 std::string{"effect_lock="} +
                     (effect_locked_ ? "true" : "false") +
                     " effect=" + effect_name(effect_));
  update_lock_ui();
  queue_redraw();
}

void BeatStage::update_lock_ui() {
  if (GTK_IS_WIDGET(lock_icon_)) {
    gtk_widget_set_visible(lock_icon_, effect_locked_ ? TRUE : FALSE);
    gtk_widget_set_tooltip_text(
        lock_icon_, presentation_
                        ? nullptr
                        : "Animation locked — click the stage to unlock");
  }
  if (!GTK_IS_WIDGET(root_)) {
    return;
  }
  if (presentation_) {
    gtk_widget_set_tooltip_text(root_, nullptr);
    return;
  }
  const std::string tip =
      effect_locked_
          ? std::string{"Animation: "} + effect_label(effect_) +
                " (locked) — click to resume · Ctrl+Shift+A next"
          : std::string{"Animation: "} + effect_label(effect_) +
                " — click to lock · Ctrl+Shift+A next";
  gtk_widget_set_tooltip_text(root_, tip.c_str());
}

void BeatStage::ensure_gl_text_resources() {
  if (!gl_ready_ || !gl_text_program_) {
    return;
  }
  if (!gl_text_tex_) {
    glGenTextures(1, &gl_text_tex_);
    text_texture_dirty_ = true;
  }
  if (text_texture_dirty_) {
    rebuild_gl_text_texture();
  }
}

void BeatStage::rebuild_gl_text_texture() {
  if (!gl_text_tex_) {
    return;
  }
  constexpr int tw = 512;
  constexpr int th = 256;
  cairo_surface_t* surf =
      cairo_image_surface_create(CAIRO_FORMAT_ARGB32, tw, th);
  cairo_t* cr = cairo_create(surf);
  cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
  cairo_paint(cr);
  cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);

  const std::string title =
      track_title_.empty() ? (track_artist_.empty() ? "Radio" : track_artist_)
                           : track_title_;
  cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                         CAIRO_FONT_WEIGHT_BOLD);
  cairo_set_font_size(cr, 42.0);
  cairo_text_extents_t ext{};
  cairo_text_extents(cr, title.c_str(), &ext);
  float scale = 1.0f;
  if (ext.width > tw - 24.0) {
    scale = static_cast<float>((tw - 24.0) / ext.width);
    cairo_set_font_size(cr, 42.0 * scale);
    cairo_text_extents(cr, title.c_str(), &ext);
  }
  const float title_x = (tw - ext.width) * 0.5f - ext.x_bearing;
  const float title_y = th * 0.42f;
  for (int i = 3; i >= 1; --i) {
    cairo_set_source_rgba(cr, r, g, b, 0.12 * i);
    cairo_move_to(cr, title_x, title_y);
    cairo_text_path(cr, title.c_str());
    cairo_set_line_width(cr, 2.0 + i * 2.5);
    cairo_stroke(cr);
  }
  cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.95);
  cairo_move_to(cr, title_x, title_y);
  cairo_show_text(cr, title.c_str());

  float y = title_y + 42.0 * scale * 0.85f;
  if (!track_artist_.empty() && track_artist_ != title) {
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 26.0);
    cairo_text_extents(cr, track_artist_.c_str(), &ext);
    float as = 1.0f;
    if (ext.width > tw - 24.0) {
      as = static_cast<float>((tw - 24.0) / ext.width);
      cairo_set_font_size(cr, 26.0 * as);
      cairo_text_extents(cr, track_artist_.c_str(), &ext);
    }
    cairo_set_source_rgba(cr, r2, g2, b2, 0.9);
    cairo_move_to(cr, (tw - ext.width) * 0.5f - ext.x_bearing, y);
    cairo_show_text(cr, track_artist_.c_str());
    y += 26.0 * as * 1.05f;
  }
  if (!track_album_.empty()) {
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_ITALIC,
                           CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 18.0);
    cairo_text_extents(cr, track_album_.c_str(), &ext);
    if (ext.width > tw - 24.0) {
      cairo_set_font_size(cr, 18.0 * ((tw - 24.0) / ext.width));
      cairo_text_extents(cr, track_album_.c_str(), &ext);
    }
    cairo_set_source_rgba(cr, r2, g2, b2, 0.65);
    cairo_move_to(cr, (tw - ext.width) * 0.5f - ext.x_bearing, y);
    cairo_show_text(cr, track_album_.c_str());
  }

  cairo_surface_flush(surf);
  const unsigned char* data = cairo_image_surface_get_data(surf);
  glBindTexture(GL_TEXTURE_2D, gl_text_tex_);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  // Cairo ARGB32 on little-endian is BGRA in memory; GL_BGRA matches.
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw, th, 0, GL_BGRA, GL_UNSIGNED_BYTE,
               data);
  glBindTexture(GL_TEXTURE_2D, 0);
  cairo_destroy(cr);
  cairo_surface_destroy(surf);
  gl_text_tex_w_ = tw;
  gl_text_tex_h_ = th;
  text_texture_dirty_ = false;
  gl_log_errors("rebuild_gl_text_texture");
  util::log_debug("beat", "text texture rebuilt " + std::to_string(tw) + "x" +
                              std::to_string(th));
}

void BeatStage::gl_emit_textured_quad(float x0, float y0, float x1, float y1,
                                      float u0, float v0, float u1, float v1,
                                      float r, float g, float b, float a) {
  auto vert = [&](float x, float y, float u, float v) {
    GlVertex out;
    out.x = x;
    out.y = y;
    out.u = u;
    out.v = v;
    out.r = r;
    out.g = g;
    out.b = b;
    out.a = a;
    return out;
  };
  gl_text_tris_.push_back(vert(x0, y0, u0, v0));
  gl_text_tris_.push_back(vert(x1, y0, u1, v0));
  gl_text_tris_.push_back(vert(x1, y1, u1, v1));
  gl_text_tris_.push_back(vert(x0, y0, u0, v0));
  gl_text_tris_.push_back(vert(x1, y1, u1, v1));
  gl_text_tris_.push_back(vert(x0, y1, u0, v1));
}

void BeatStage::gl_flush_text(int width, int height) {
  if (!gl_text_program_ || gl_text_tris_.empty() || !gl_text_tex_) {
    gl_text_tris_.clear();
    return;
  }
  glDisable(GL_CULL_FACE);
  glDisable(GL_DEPTH_TEST);
  glEnable(GL_BLEND);
  glBlendFunc(GL_ONE, GL_ONE);
  glUseProgram(gl_text_program_);
  glUniform2f(gl_text_u_resolution_, static_cast<float>(width),
              static_cast<float>(height));
  if (gl_text_u_pulse_ >= 0) {
    glUniform1f(gl_text_u_pulse_, std::clamp(pulse_, 0.0f, 1.0f));
  }
  if (gl_text_u_effect_alpha_ >= 0) {
    glUniform1f(gl_text_u_effect_alpha_, std::clamp(effect_alpha_, 0.0f, 1.0f));
  }
  if (gl_text_u_tex_ >= 0) {
    glUniform1i(gl_text_u_tex_, 0);
  }
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, gl_text_tex_);
  glBindVertexArray(gl_vao_);
  glBindBuffer(GL_ARRAY_BUFFER, gl_vbo_);
  glBufferData(GL_ARRAY_BUFFER,
               static_cast<GLsizeiptr>(gl_text_tris_.size() * sizeof(GlVertex)),
               gl_text_tris_.data(), GL_STREAM_DRAW);
  glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(gl_text_tris_.size()));
  glBindTexture(GL_TEXTURE_2D, 0);
  glBindVertexArray(0);
  gl_text_tris_.clear();
  gl_log_errors("gl_flush_text");
}

void BeatStage::gl_draw_track_text_fx(int width, int height) {
  if (presentation_ || !has_track_text()) {
    return;
  }
  ensure_gl_text_resources();
  if (!gl_text_tex_ || gl_text_tex_w_ <= 0) {
    return;
  }

  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);
  const float aspect =
      static_cast<float>(gl_text_tex_w_) /
      std::max(1.0f, static_cast<float>(gl_text_tex_h_));

  auto emit_card = [&](float cx, float cy, float card_w, float alpha,
                       float tint_r, float tint_g, float tint_b,
                       float ang = 0.0f) {
    const float card_h = card_w / aspect;
    const float hw = card_w * 0.5f;
    const float hh = card_h * 0.5f;
    float corners[4][2] = {{-hw, -hh}, {hw, -hh}, {hw, hh}, {-hw, hh}};
    const float uvs[4][2] = {{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}};
    for (auto& c : corners) {
      rotate2(c[0], c[1], ang);
      c[0] += cx;
      c[1] += cy;
    }
    auto vert = [&](int i) {
      GlVertex out;
      out.x = corners[i][0];
      out.y = corners[i][1];
      out.u = uvs[i][0];
      out.v = uvs[i][1];
      out.r = tint_r;
      out.g = tint_g;
      out.b = tint_b;
      out.a = alpha;
      return out;
    };
    gl_text_tris_.push_back(vert(0));
    gl_text_tris_.push_back(vert(1));
    gl_text_tris_.push_back(vert(2));
    gl_text_tris_.push_back(vert(0));
    gl_text_tris_.push_back(vert(2));
    gl_text_tris_.push_back(vert(3));
  };

  switch (effect_) {
    case Effect::TitleWave: {
      // Soft rings behind title.
      const float cx = width * 0.5f;
      const float cy = height * 0.5f;
      for (int i = 0; i < 6; ++i) {
        const float t = i / 6.0f;
        const float rad =
            (20.0f + t * std::min(width, height) * 0.38f + pulse_ * 28.0f) *
            cam_zoom_;
        const float a = (1.0f - t) * (0.2f + pulse_ * 0.5f);
        constexpr int segs = 40;
        for (int s = 0; s < segs; ++s) {
          const float a0 = s * (kTau / segs) + cam_spin_ * 0.3f;
          const float a1 = (s + 1) * (kTau / segs) + cam_spin_ * 0.3f;
          gl_emit_line(cx + std::cos(a0) * rad, cy + std::sin(a0) * rad, 0,
                       cx + std::cos(a1) * rad, cy + std::sin(a1) * rad, 0,
                       (i & 1) ? r2 : r, (i & 1) ? g2 : g, (i & 1) ? b2 : b, a,
                       3.0f);
        }
      }
      const float wave = std::sin(time_ * 1.4f) * (10.0f + pulse_ * 18.0f);
      const float card_w =
          std::min(width * 0.92f, 280.0f * cam_zoom_ * (1.0f + pulse_ * 0.25f));
      emit_card(cx + std::sin(time_ * 0.7f) * 8.0f, cy + wave, card_w,
                0.95f, r, g, b);
      break;
    }
    case Effect::NameHalo: {
      const float cx = width * 0.5f;
      const float cy = height * 0.5f;
      const int rays = 20;
      for (int i = 0; i < rays; ++i) {
        const float a = time_ * (0.4f + pulse_) + i * (kTau / rays);
        const float len =
            std::min(width, height) * cam_zoom_ * (0.18f + pulse_ * 0.35f);
        gl_emit_line(cx, cy, 0, cx + std::cos(a) * len, cy + std::sin(a) * len,
                     0, (i & 1) ? r2 : r, (i & 1) ? g2 : g, (i & 1) ? b2 : b,
                     0.25f + pulse_ * 0.5f, 3.5f);
      }
      for (int i = 0; i < 5; ++i) {
        const float t = i / 5.0f;
        const float rad =
            (16.0f + t * std::min(width, height) * 0.36f + pulse_ * 24.0f) *
            cam_zoom_;
        constexpr int segs = 36;
        for (int s = 0; s < segs; ++s) {
          const float a0 = s * (kTau / segs);
          const float a1 = (s + 1) * (kTau / segs);
          gl_emit_line(cx + std::cos(a0) * rad, cy + std::sin(a0) * rad, 0,
                       cx + std::cos(a1) * rad, cy + std::sin(a1) * rad, 0, r, g,
                       b, (1.0f - t) * (0.2f + pulse_ * 0.45f), 2.5f);
        }
      }
      emit_card(cx, cy,
                std::min(width * 0.9f, 300.0f * cam_zoom_ * (1.0f + pulse_ * 0.3f)),
                0.98f, r, g, b);
      break;
    }
    case Effect::CreditFly: {
      for (const auto& star : stars_) {
        float sx0 = star.x;
        float sy0 = star.y;
        rotate2(sx0, sy0, cam_spin_ * 0.4f);
        const float z = std::max(0.05f, star.z);
        const float scale = 0.55f * std::min(width, height) * cam_zoom_;
        const float sx = width * 0.5f + (sx0 / z) * scale;
        const float sy = height * 0.5f + (sy0 / z) * scale;
        const float bright = std::clamp(1.15f - z, 0.15f, 1.0f);
        gl_emit_point(sx, sy, 0, star.r, star.g, star.b, 0.4f + bright * 0.5f,
                      star.size * (4.0f + bright * 6.0f));
      }
      for (int i = 0; i < 5; ++i) {
        const float t = std::fmod(time_ * 0.22f + i * 0.2f, 1.0f);
        const float z = 0.15f + t * 1.8f;
        float sx = 0;
        float sy = 0;
        project3(0.0f, (t - 0.5f) * 0.9f, z * 0.4f, sx, sy, width, height);
        const float card_w =
            std::min(width * 0.85f, (120.0f + (1.0f - t) * 200.0f) * cam_zoom_);
        const float alpha = (1.0f - t) * (0.4f + pulse_ * 0.5f);
        emit_card(sx, sy, card_w, alpha, (i & 1) ? r2 : r, (i & 1) ? g2 : g,
                  (i & 1) ? b2 : b);
      }
      break;
    }
    case Effect::EchoStack: {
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

      gl_emit_point(cx, cy, 0, r, g, b, 0.12f + pulse_ * 0.1f,
                    std::min(width, height) * 0.55f);

      for (const auto& layer : layers) {
        const float x = cx + std::cos(layer.ang) * orbit_x * beat;
        const float y = cy + std::sin(layer.ang) * orbit_y * beat;
        const float card_w =
            std::min(width * 0.82f,
                     (150.0f + layer.depth * 140.0f) * cam_zoom_ * beat);
        const float alpha = 0.2f + layer.depth * 0.8f;
        const float rot = layer.ang * 0.35f + time_ * 0.12f;
        const bool front = layer.depth > 0.82f;
        emit_card(x, y, card_w, alpha, front ? r : r2, front ? g : g2,
                  front ? b : b2, rot);
      }
      break;
    }
    default:
      break;
  }
}

void BeatStage::gl_emit_sprite_quad(float x, float y, float r, float g, float b,
                                    float a, float size, int mode) {
  if (a <= 0.001f || size < 0.5f) {
    return;
  }
  const float h = size * 0.5f;
  auto vert = [&](float px, float py, float u, float v) {
    GlVertex out;
    out.x = px;
    out.y = py;
    out.u = u;
    out.v = v;
    out.r = r;
    out.g = g;
    out.b = b;
    out.a = a;
    return out;
  };
  auto& dst = (mode == 0) ? gl_sprites_ : gl_ribbons_;
  // Two triangles covering the quad; uv in [-1,1] for disc/ribbon shading.
  dst.push_back(vert(x - h, y - h, -1.0f, -1.0f));
  dst.push_back(vert(x + h, y - h, 1.0f, -1.0f));
  dst.push_back(vert(x + h, y + h, 1.0f, 1.0f));
  dst.push_back(vert(x - h, y - h, -1.0f, -1.0f));
  dst.push_back(vert(x + h, y + h, 1.0f, 1.0f));
  dst.push_back(vert(x - h, y + h, -1.0f, 1.0f));
}

void BeatStage::gl_emit_point(float x, float y, float z, float r, float g,
                              float b, float a, float size) {
  (void)z;
  // Soft halo + hot core as UV quads (not GL_POINTS).
  gl_emit_sprite_quad(x, y, r, g, b, a * 0.34f,
                      std::min(160.0f, size * 2.5f), 0);
  gl_emit_sprite_quad(x, y, std::min(1.0f, r * 1.2f), std::min(1.0f, g * 1.15f),
                      std::min(1.0f, b * 1.1f), std::min(1.0f, a * 1.05f),
                      std::max(2.5f, size), 0);
}

void BeatStage::gl_emit_ribbon(float x0, float y0, float x1, float y1, float r,
                              float g, float b, float a, float half_width) {
  float dx = x1 - x0;
  float dy = y1 - y0;
  const float len = std::sqrt(dx * dx + dy * dy);
  if (len < 0.5f || half_width < 0.25f || a <= 0.001f) {
    return;
  }
  dx /= len;
  dy /= len;
  const float nx = -dy * half_width;
  const float ny = dx * half_width;
  auto vert = [&](float x, float y, float across, float along) {
    GlVertex v;
    v.x = x;
    v.y = y;
    v.u = across;
    v.v = along;
    v.r = r;
    v.g = g;
    v.b = b;
    v.a = a;
    return v;
  };
  gl_ribbons_.push_back(vert(x0 + nx, y0 + ny, 1.0f, 0.0f));
  gl_ribbons_.push_back(vert(x0 - nx, y0 - ny, -1.0f, 0.0f));
  gl_ribbons_.push_back(vert(x1 + nx, y1 + ny, 1.0f, 1.0f));
  gl_ribbons_.push_back(vert(x0 - nx, y0 - ny, -1.0f, 0.0f));
  gl_ribbons_.push_back(vert(x1 - nx, y1 - ny, -1.0f, 1.0f));
  gl_ribbons_.push_back(vert(x1 + nx, y1 + ny, 1.0f, 1.0f));
}

void BeatStage::gl_emit_line(float x0, float y0, float z0, float x1, float y1,
                             float z1, float r, float g, float b, float a,
                             float width) {
  (void)z0;
  (void)z1;
  const float w = std::max(1.2f, width);
  gl_emit_ribbon(x0, y0, x1, y1, r, g, b, a * 0.3f, w * 1.85f);
  gl_emit_ribbon(x0, y0, x1, y1, std::min(1.0f, r * 1.15f),
                 std::min(1.0f, g * 1.1f), std::min(1.0f, b * 1.05f), a,
                 w * 0.55f);
}

void BeatStage::gl_draw_shaded_backdrop(int width, int height) {
  if (!gl_bg_program_ || !gl_empty_vao_) {
    return;
  }
  glUseProgram(gl_bg_program_);
  glUniform2f(gl_bg_u_resolution_, static_cast<float>(width),
              static_cast<float>(height));
  glUniform1f(gl_bg_u_time_, time_);
  glUniform1f(gl_bg_u_pulse_, std::clamp(pulse_, 0.0f, 1.0f));
  glUniform1f(gl_bg_u_hue_, hue_);
  glUniform1f(gl_bg_u_spin_, cam_spin_);
  glDisable(GL_CULL_FACE);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_BLEND);
  glBindVertexArray(gl_empty_vao_);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glBindVertexArray(0);
  glEnable(GL_BLEND);
  glBlendFunc(GL_ONE, GL_ONE);
}

void BeatStage::gl_flush_batches(int width, int height) {
  if (!gl_program_) {
    util::log_warn("beat", "gl_flush_batches skipped: mesh program missing");
    gl_sprites_.clear();
    gl_ribbons_.clear();
    return;
  }
  const std::size_t sprite_verts = gl_sprites_.size();
  const std::size_t ribbon_verts = gl_ribbons_.size();

  glDisable(GL_CULL_FACE);
  glDisable(GL_DEPTH_TEST);
  glEnable(GL_BLEND);
  // Premultiplied additive: frag RGB already includes alpha.
  glBlendFunc(GL_ONE, GL_ONE);

  glUseProgram(gl_program_);
  glUniform2f(gl_u_resolution_, static_cast<float>(width),
              static_cast<float>(height));
  if (gl_u_pulse_ >= 0) {
    glUniform1f(gl_u_pulse_, std::clamp(pulse_, 0.0f, 1.0f));
  }
  if (gl_u_effect_alpha_ >= 0) {
    glUniform1f(gl_u_effect_alpha_, std::clamp(effect_alpha_, 0.0f, 1.0f));
  }

  glBindVertexArray(gl_vao_);
  glBindBuffer(GL_ARRAY_BUFFER, gl_vbo_);

  if (effect_alpha_ <= 0.001f) {
    gl_sprites_.clear();
    gl_ribbons_.clear();
    glBindVertexArray(0);
    return;
  }

  if (!gl_ribbons_.empty()) {
    glUniform1i(gl_u_mode_, 1);
    glBufferData(GL_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(gl_ribbons_.size() * sizeof(GlVertex)),
                 gl_ribbons_.data(), GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(gl_ribbons_.size()));
  }
  if (!gl_sprites_.empty()) {
    glUniform1i(gl_u_mode_, 0);
    glBufferData(GL_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(gl_sprites_.size() * sizeof(GlVertex)),
                 gl_sprites_.data(), GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(gl_sprites_.size()));
  }

  glBindVertexArray(0);
  gl_sprites_.clear();
  gl_ribbons_.clear();

  if (!gl_logged_first_frame_) {
    gl_logged_first_frame_ = true;
    util::log_info(
        "beat",
        std::string{"GL first frame size="} + std::to_string(width) + "x" +
            std::to_string(height) + " active=" + (active_ ? "true" : "false") +
            " sprite_verts=" + std::to_string(sprite_verts) +
            " ribbon_verts=" + std::to_string(ribbon_verts));
  }
  if (active_ && !gl_logged_active_geometry_ &&
      sprite_verts + ribbon_verts > 0) {
    gl_logged_active_geometry_ = true;
    util::log_info(
        "beat",
        std::string{"GL active geometry ok effect="} + effect_name(effect_) +
            " sprite_verts=" + std::to_string(sprite_verts) +
            " ribbon_verts=" + std::to_string(ribbon_verts) +
            " particles=" + std::to_string(particles_.size()) +
            " stars=" + std::to_string(stars_.size()) +
            " pulse=" + std::to_string(pulse_) +
            " frames=" + std::to_string(gl_frames_));
  }
  gl_log_errors("gl_flush_batches");
}

void BeatStage::gl_draw_frame(int width, int height) {
  // HiDPI: framebuffer is scale times the CSS size; NDC still uses CSS
  // width/height so widget-space particle coords map across the full area.
  const int scale =
      GTK_IS_WIDGET(gl_area_) ? gtk_widget_get_scale_factor(GTK_WIDGET(gl_area_))
                              : 1;
  glViewport(0, 0, std::max(1, width * scale), std::max(1, height * scale));
  ++gl_frames_;

  // Force known state every frame — GtkGLArea/Mesa may leave cull/depth on.
  glDisable(GL_CULL_FACE);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_SCISSOR_TEST);

  // Opaque clear so a failed backdrop never leaves an undefined/black buffer.
  float br = 0.04f;
  float bg = 0.05f;
  float bb = 0.09f;
  color_from_hue(std::fmod(hue_ + 0.55f, 1.0f), 0.45f, 0.12f + pulse_ * 0.06f,
                 br, bg, bb);
  glDisable(GL_BLEND);
  glClearColor(br, bg, bb, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  gl_sprites_.clear();
  gl_ribbons_.clear();
  gl_draw_shaded_backdrop(width, height);
  if (gl_frames_ == 1) {
    util::log_info("beat",
                   std::string{"GL frame 1 cleared scale="} +
                       std::to_string(scale) + " css=" + std::to_string(width) +
                       "x" + std::to_string(height) + " fb=" +
                       std::to_string(width * scale) + "x" +
                       std::to_string(height * scale));
  }

  if (!active_ && rockets_.empty() && particles_.empty() && stars_.empty() &&
      pulse_ <= 0.02f) {
    gl_flush_batches(width, height);
    return;
  }

  float r = 1;
  float g = 1;
  float b = 1;
  float r2 = 1;
  float g2 = 1;
  float b2 = 1;
  current_palette(r, g, b, r2, g2, b2);

  auto cam_xy = [&](float x, float y, float& ox, float& oy) {
    float dx = x - width * 0.5f;
    float dy = y - height * 0.5f;
    rotate2(dx, dy, cam_spin_ * 0.25f);
    ox = width * 0.5f + dx * cam_zoom_;
    oy = height * 0.5f + dy * cam_zoom_;
  };

  auto emit_particle = [&](const Particle& p, float size_mul) {
    const float a = std::clamp(p.life / p.max_life, 0.0f, 1.0f);
    float sx = p.x;
    float sy = p.y;
    cam_xy(p.x, p.y, sx, sy);
    gl_emit_point(sx, sy, 0, p.r, p.g, p.b, a,
                  p.size * size_mul * (1.1f + a) * cam_zoom_);
  };

  switch (effect_) {
    case Effect::Fireworks:
      for (const auto& rocket : rockets_) {
        float sx = 0;
        float sy = 0;
        cam_xy(rocket.x, rocket.y, sx, sy);
        gl_emit_point(sx, sy, 0, rocket.r, rocket.g, rocket.b, 1.0f, 10.0f);
      }
      for (const auto& p : particles_) {
        emit_particle(p, 3.4f);
      }
      break;
    case Effect::PulseRings: {
      const float cx = width * 0.5f;
      const float cy = height * 0.52f;
      for (int i = 0; i < 8; ++i) {
        const float t = i / 8.0f;
        const float rad =
            (18.0f + t * std::min(width, height) * 0.42f + pulse_ * 34.0f) *
            cam_zoom_;
        const float a = (1.0f - t) * (0.28f + pulse_ * 0.7f);
        constexpr int segs = 48;
        for (int s = 0; s < segs; ++s) {
          const float a0 = s * (kTau / segs) + cam_spin_ * 0.4f;
          const float a1 = (s + 1) * (kTau / segs) + cam_spin_ * 0.4f;
          gl_emit_line(cx + std::cos(a0) * rad, cy + std::sin(a0) * rad, 0,
                       cx + std::cos(a1) * rad, cy + std::sin(a1) * rad, 0,
                       (i & 1) ? r2 : r, (i & 1) ? g2 : g, (i & 1) ? b2 : b, a,
                       4.5f + pulse_ * 3.0f);
        }
      }
      gl_emit_point(cx, cy, 0, r, g, b, 0.65f + pulse_ * 0.35f,
                    22.0f + pulse_ * 36.0f);
      break;
    }
    case Effect::NeonBars: {
      const int n = static_cast<int>(bar_levels_.size());
      const float gap = 3.0f;
      const float bar_w =
          std::max(3.0f, (width - 16.0f - gap * (n - 1)) / n);
      for (int i = 0; i < n; ++i) {
        const float level =
            std::clamp(bar_levels_[static_cast<std::size_t>(i)] + pulse_ * 0.15f,
                       0.0f, 1.0f);
        const float h = std::max(4.0f, level * (height - 24.0f));
        const float x = 8.0f + i * (bar_w + gap) + bar_w * 0.5f;
        const float y0 = static_cast<float>(height - 10);
        const float y1 = y0 - h;
        float sx0 = 0;
        float sy0 = 0;
        float sx1 = 0;
        float sy1 = 0;
        cam_xy(x, y0, sx0, sy0);
        cam_xy(x, y1, sx1, sy1);
        const bool alt = (i & 1) == 0;
        gl_emit_line(sx0, sy0, 0, sx1, sy1, 0, alt ? r : r2, alt ? g : g2,
                     alt ? b : b2, 0.55f + level * 0.45f, bar_w * 1.35f);
        gl_emit_point(sx1, sy1, 0, alt ? r : r2, alt ? g : g2, alt ? b : b2,
                      0.7f + level * 0.3f, bar_w * 2.2f);
      }
      break;
    }
    case Effect::Starburst: {
      const float cx = width * 0.5f;
      const float cy = height * 0.5f;
      const int rays = 28;
      for (int i = 0; i < rays; ++i) {
        const float a =
            time_ * (0.45f + pulse_) + i * (kTau / rays) + cam_spin_;
        const float len = std::min(width, height) * cam_zoom_ *
                          (0.22f + pulse_ * 0.45f + overall_ * 0.14f);
        gl_emit_line(cx, cy, 0, cx + std::cos(a) * len, cy + std::sin(a) * len,
                     0, (i & 1) ? r2 : r, (i & 1) ? g2 : g, (i & 1) ? b2 : b,
                     0.35f + pulse_ * 0.6f, 5.0f + pulse_ * 4.0f);
      }
      gl_emit_point(cx, cy, 0, r, g, b, 0.85f, 28.0f + pulse_ * 40.0f);
      break;
    }
    case Effect::Fountain:
    case Effect::ColorSnow:
      for (const auto& p : particles_) {
        emit_particle(p, effect_ == Effect::ColorSnow ? 4.0f : 3.2f);
      }
      break;
    case Effect::Vortex: {
      const float cx = width * 0.5f;
      const float cy = height * 0.5f;
      const float min_dim =
          static_cast<float>(std::min(width, height)) * cam_zoom_;
      const float spin = time_ * 0.85f;
      for (int i = 0; i < 8; ++i) {
        const float t = i / 8.0f;
        const float rad =
            (16.0f + t * min_dim * 0.72f) * (1.0f + pulse_ * 0.05f);
        const float a = (1.0f - t) * (0.15f + pulse_ * 0.3f);
        constexpr int segs = 48;
        const float start = spin + t * 0.4f;
        for (int s = 0; s < segs; ++s) {
          const float a0 = start + s * (4.2f / segs);
          const float a1 = start + (s + 1) * (4.2f / segs);
          gl_emit_line(cx + std::cos(a0) * rad, cy + std::sin(a0) * rad, 0,
                       cx + std::cos(a1) * rad, cy + std::sin(a1) * rad, 0,
                       (i & 1) ? r2 : r, (i & 1) ? g2 : g, (i & 1) ? b2 : b, a,
                       2.2f);
        }
      }
      for (const auto& p : particles_) {
        const float a = std::clamp(p.life / p.max_life, 0.0f, 1.0f);
        gl_emit_point(p.x, p.y, 0, p.r, p.g, p.b, 0.18f + a * 0.28f,
                      p.size * (3.6f + a * 1.2f));
        gl_emit_point(p.x, p.y, 0, p.r, p.g, p.b, 0.55f + a * 0.45f,
                      p.size * (2.4f + a * 0.9f));
      }
      break;
    }
    case Effect::Rain:
      for (const auto& p : particles_) {
        const float a = std::clamp(p.life / p.max_life, 0.0f, 1.0f);
        float sx0 = 0;
        float sy0 = 0;
        float sx1 = 0;
        float sy1 = 0;
        cam_xy(p.x, p.y, sx0, sy0);
        cam_xy(p.x + p.vx * 0.03f, p.y + 14.0f + pulse_ * 10.0f, sx1, sy1);
        gl_emit_line(sx0, sy0, 0, sx1, sy1, 0, p.r, p.g, p.b, a,
                     p.size * 2.2f + 2.0f);
      }
      break;
    case Effect::StarField:
    case Effect::Lattice: {
      if (effect_ == Effect::Lattice) {
        constexpr int grid = 7;
        float pts[7][7][2];
        for (int j = 0; j < grid; ++j) {
          for (int i = 0; i < grid; ++i) {
            const float u = (i / static_cast<float>(grid - 1) - 0.5f) * 2.0f;
            const float v = (j / static_cast<float>(grid - 1) - 0.5f) * 2.0f;
            const float wave =
                std::sin(time_ * 2.0f + u * 3.0f + v * 2.0f) *
                (0.15f + pulse_ * 0.25f);
            project3(u + wave, v + wave * 0.6f,
                     0.35f + std::sin(time_ + i + j) * 0.2f, pts[j][i][0],
                     pts[j][i][1], width, height);
          }
        }
        for (int j = 0; j < grid; ++j) {
          for (int i = 0; i < grid; ++i) {
            const bool alt = ((i + j) & 1) == 0;
            gl_emit_point(pts[j][i][0], pts[j][i][1], 0, alt ? r : r2,
                          alt ? g : g2, alt ? b : b2, 0.55f + pulse_ * 0.4f,
                          7.0f + pulse_ * 7.0f);
            if (i + 1 < grid) {
              gl_emit_line(pts[j][i][0], pts[j][i][1], 0, pts[j][i + 1][0],
                           pts[j][i + 1][1], 0, alt ? r : r2, alt ? g : g2,
                           alt ? b : b2, 0.3f + pulse_ * 0.35f, 3.0f);
            }
            if (j + 1 < grid) {
              gl_emit_line(pts[j][i][0], pts[j][i][1], 0, pts[j + 1][i][0],
                           pts[j + 1][i][1], 0, alt ? r : r2, alt ? g : g2,
                           alt ? b : b2, 0.3f + pulse_ * 0.35f, 3.0f);
            }
          }
        }
      }
      for (const auto& star : stars_) {
        float sx0 = star.x;
        float sy0 = star.y;
        rotate2(sx0, sy0, cam_spin_ * 0.4f);
        const float z = std::max(0.05f, star.z);
        const float scale = 0.55f * std::min(width, height) * cam_zoom_;
        const float sx = width * 0.5f + (sx0 / z) * scale;
        const float sy = height * 0.5f + (sy0 / z) * scale;
        const float pz = z + 0.05f + pulse_ * 0.05f;
        const float px = width * 0.5f + (sx0 / pz) * scale;
        const float py = height * 0.5f + (sy0 / pz) * scale;
        const float bright = std::clamp(1.15f - z, 0.15f, 1.0f);
        gl_emit_line(px, py, 0, sx, sy, 0, star.r, star.g, star.b,
                     0.4f + bright * 0.55f, 3.5f + bright * 3.0f);
        gl_emit_point(sx, sy, 0, star.r, star.g, star.b, 0.55f + bright * 0.45f,
                      star.size * (5.5f + bright * 10.0f));
      }
      break;
    }
    case Effect::Tunnel: {
      const float cx = width * 0.5f;
      const float cy = height * 0.5f;
      for (int i = 0; i < 16; ++i) {
        const float t =
            (i + std::fmod(time_ * (1.4f + pulse_ * 2.4f), 1.0f)) / 16.0f;
        const float rad =
            std::min(width, height) * 0.48f * t * cam_zoom_;
        const float a = (1.0f - t) * (0.3f + pulse_ * 0.7f);
        const float rot = cam_spin_ * 0.6f + t * 0.4f;
        const bool alt = (i & 1) == 0;
        constexpr int segs = 4;
        for (int s = 0; s < segs; ++s) {
          const float a0 = rot + s * (kTau / segs);
          const float a1 = rot + (s + 1) * (kTau / segs);
          const float rx = rad;
          const float ry = rad * (static_cast<float>(height) /
                                  std::max(1.0f, static_cast<float>(width)));
          gl_emit_line(cx + std::cos(a0) * rx, cy + std::sin(a0) * ry, 0,
                       cx + std::cos(a1) * rx, cy + std::sin(a1) * ry, 0,
                       alt ? r : r2, alt ? g : g2, alt ? b : b2, a,
                       4.5f + pulse_ * 3.0f);
        }
      }
      gl_emit_point(cx, cy, 0, r, g, b, 0.35f + pulse_ * 0.4f,
                    30.0f + pulse_ * 50.0f);
      break;
    }
    case Effect::Orbits: {
      float cx = 0;
      float cy = 0;
      project3(0, 0, 0, cx, cy, width, height);
      gl_emit_point(cx, cy, 0, r, g, b, 0.7f + pulse_ * 0.3f,
                    24.0f + pulse_ * 32.0f);
      for (std::size_t i = 0; i < orbiters_.size(); ++i) {
        const auto& o = orbiters_[i];
        const float x = std::cos(o.angle) * (o.radius * 0.012f);
        const float y = std::sin(o.angle) * (o.radius * 0.009f);
        const float z = std::sin(o.angle * 0.5f + time_) * 0.35f;
        float sx = 0;
        float sy = 0;
        project3(x, y, z, sx, sy, width, height);
        const bool alt = (i & 1) == 0;
        gl_emit_point(sx, sy, 0, alt ? r : r2, alt ? g : g2, alt ? b : b2,
                      0.7f + pulse_ * 0.3f, o.size * (3.4f + pulse_ * 3.0f));
        gl_emit_line(cx, cy, 0, sx, sy, 0, alt ? r : r2, alt ? g : g2,
                     alt ? b : b2, 0.3f + pulse_ * 0.3f, 3.5f);
      }
      break;
    }
    case Effect::Helix: {
      constexpr int turns = 64;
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
              0.35f + (1.0f - std::fabs(t - 0.5f) * 1.35f) * 0.4f;
          gl_emit_point(sx, sy, 0, alt ? r : r2, alt ? g : g2, alt ? b : b2,
                        depth_a, 5.5f + pulse_ * 1.5f);
          if (have_prev) {
            gl_emit_line(prev_x[strand], prev_y[strand], 0, sx, sy, 0,
                         alt ? r : r2, alt ? g : g2, alt ? b : b2,
                         depth_a * 0.9f, 3.2f + pulse_ * 0.8f);
          }

          if ((i % 2) == 0) {
            const float tw =
                0.5f +
                0.5f * std::sin(time_ * 4.8f + i * 1.9f + strand * 2.1f);
            const float spark =
                tw * tw * (0.3f + pulse_ * 0.7f + overall_ * 0.15f);
            if (spark > 0.16f) {
              gl_emit_point(sx, sy, 0, 1.0f, 1.0f, 1.0f, spark,
                            3.5f + spark * 8.0f);
              gl_emit_point(sx, sy, 0, alt ? r2 : r, alt ? g2 : g,
                            alt ? b2 : b, spark * 0.55f, 8.0f + spark * 10.0f);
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
        gl_emit_point(p.x, p.y, 0, p.r, p.g, p.b, a * (0.4f + tw * 0.6f),
                      p.size * (2.2f + tw * 2.0f));
        gl_emit_point(p.x, p.y, 0, 1.0f, 1.0f, 1.0f, a * tw * 0.75f,
                      p.size * 1.2f);
      }
      break;
    }
    case Effect::Kaleido: {
      const float cx = width * 0.5f;
      const float cy = height * 0.5f;
      const float min_dim =
          static_cast<float>(std::min(width, height)) * cam_zoom_;
      constexpr int folds = 8;
      constexpr int rings = 4;
      const float spin = time_ * 0.28f + cam_spin_ * 0.35f;
      const float bloom = 1.0f + pulse_ * 0.2f + overall_ * 0.06f;

      gl_emit_point(cx, cy, 0, r, g, b, 0.35f + pulse_ * 0.35f,
                    28.0f + pulse_ * 36.0f);

      for (int ring = rings - 1; ring >= 0; --ring) {
        const float t = (ring + 1) / static_cast<float>(rings);
        const float rad = min_dim * (0.07f + t * 0.34f) * bloom;
        const float petal = min_dim * (0.035f + (1.0f - t) * 0.045f) * bloom;
        const float alpha = 0.2f + (1.0f - t) * 0.45f + pulse_ * 0.25f;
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
          const float cr_ = alt ? r : r2;
          const float cg_ = alt ? g : g2;
          const float cb_ = alt ? b : b2;
          const float lw = 3.2f + pulse_ * 2.4f;

          gl_emit_line(tip_x, tip_y, 0, s0x, s0y, 0, cr_, cg_, cb_, alpha, lw);
          gl_emit_line(s0x, s0y, 0, base_x, base_y, 0, cr_, cg_, cb_, alpha, lw);
          gl_emit_line(base_x, base_y, 0, s1x, s1y, 0, cr_, cg_, cb_, alpha, lw);
          gl_emit_line(s1x, s1y, 0, tip_x, tip_y, 0, cr_, cg_, cb_, alpha, lw);
          gl_emit_point((tip_x + base_x) * 0.5f, (tip_y + base_y) * 0.5f, 0,
                        cr_, cg_, cb_, alpha * 0.45f, petal * 1.1f);
          gl_emit_point(tip_x, tip_y, 0, alt ? r2 : r, alt ? g2 : g,
                        alt ? b2 : b, 0.35f + pulse_ * 0.45f,
                        5.0f + pulse_ * 6.0f);
        }

        // Soft connecting ring.
        constexpr int segs = 48;
        for (int s = 0; s < segs; ++s) {
          const float a0 = s * (kTau / segs) + ring_spin;
          const float a1 = (s + 1) * (kTau / segs) + ring_spin;
          const float rr = rad + petal * 0.15f;
          gl_emit_line(cx + std::cos(a0) * rr, cy + std::sin(a0) * rr, 0,
                       cx + std::cos(a1) * rr, cy + std::sin(a1) * rr, 0,
                       (ring & 1) ? r2 : r, (ring & 1) ? g2 : g,
                       (ring & 1) ? b2 : b, 0.15f + pulse_ * 0.2f, 2.8f);
        }
      }
      break;
    }
    case Effect::TitleWave:
    case Effect::NameHalo:
    case Effect::CreditFly:
    case Effect::EchoStack:
      gl_draw_track_text_fx(width, height);
      break;
    default:
      for (const auto& p : particles_) {
        emit_particle(p, 3.0f);
      }
      break;
  }

  gl_flush_batches(width, height);
  gl_flush_text(width, height);
}

}  // namespace radio::ui


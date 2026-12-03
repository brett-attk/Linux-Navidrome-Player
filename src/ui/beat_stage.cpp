// BeatStage: widget lifecycle, beat simulation and effect selection.
// Rendering lives in beat_stage_cairo.cpp and beat_stage_gl.cpp.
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

BeatStage::BeatStage() {
  root_ = gtk_overlay_new();
  // Own the subtree: the parent stack drops its ref when the window is
  // disposed, which can happen before MainWindow calls detach().
  g_object_ref_sink(root_);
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
  if (root_) {
    // root_ holds a strong ref, so every widget below is still valid here.
    set_foreground(nullptr);
    // Free GL objects while the area can still make its context current.
    destroy_gl_resources();
    // The widgets can outlive this object (a parent may still hold refs, and
    // ~MainWindow destroys the window after detaching). Drop every handler
    // that carries `this` so a later unrealize, render or click cannot run
    // on freed memory.
    if (gl_area_) {
      g_signal_handlers_disconnect_by_data(gl_area_, this);
    }
    for (GtkGesture* gesture : click_gestures_) {
      g_signal_handlers_disconnect_by_data(gesture, this);
    }
    if (area_) {
      gtk_drawing_area_set_draw_func(area_, nullptr, nullptr, nullptr);
    }
    GtkWidget* root = root_;
    root_ = nullptr;
    g_object_unref(root);
  }
  click_gestures_.clear();
  renderer_changed_ = nullptr;
  area_ = nullptr;
  gl_area_ = nullptr;
  stage_stack_ = nullptr;
  lock_icon_ = nullptr;
  active_ = false;
  idle_requested_ = false;
  idle_alpha_ = 0.0f;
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

void BeatStage::set_idle_scene(bool show) {
  if (idle_requested_ != show) {
    util::log_info("beat", std::string{"idle scene="} +
                               (show ? "requested" : "off") + " renderer=" +
                               (use_opengl_ && gl_ready_ ? "opengl" : "cairo"));
  }
  idle_requested_ = show;
  queue_redraw();
}

bool BeatStage::idle_scene_wanted() const {
  return idle_requested_ && !active_ && root_ != nullptr && use_opengl_ &&
         !gl_failed_ && !disco_failed_;
}

bool BeatStage::idle_scene_running() const {
  return idle_scene_wanted() || idle_alpha_ > 0.0f;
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
  if (effect_ == Effect::CreditFly && active_) {  // see pick_next_effect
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

  // Seed only while playing. Stars recycle rather than expire, so a field
  // seeded while inactive (e.g. the constructor's first pick) would keep
  // tick() returning true forever. The tick functions refill once active.
  if (!active_) {
    // Nothing to seed.
  } else if (effect_ == Effect::StarField || effect_ == Effect::Lattice ||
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
  // Idle scene cross-fade (about a second each way).
  constexpr float kIdleFade = 1.0f;
  if (idle_scene_wanted()) {
    idle_alpha_ = std::min(1.0f, idle_alpha_ + kDt / kIdleFade);
  } else {
    idle_alpha_ = std::max(0.0f, idle_alpha_ - kDt / kIdleFade);
  }
  if (idle_alpha_ > 0.0f) {
    // Wraps long before float precision matters; the shader's motion is
    // not periodic at this length, so a jump once a day is invisible.
    idle_time_ = std::fmod(idle_time_ + kDt, 86400.0f);
  }

  if (!active_ && rockets_.empty() && particles_.empty() && stars_.empty() &&
      pulse_ <= 0.01f) {
    // Nothing left of the beat effects; only the idle scene may need frames.
    if (!idle_scene_running()) {
      return false;
    }
    queue_redraw();
    return true;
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
         !stars_.empty() || pulse_ > 0.01f || idle_scene_running();
}

bool BeatStage::set_use_opengl(bool enabled) {
  if (!root_ || !stage_stack_) {
    util::log_error("beat", "set_use_opengl: root/stack missing enabled=" +
                                std::to_string(enabled ? 1 : 0));
    return false;
  }
  if (!enabled) {
    use_opengl_ = false;
    idle_alpha_ = 0.0f;  // the idle scene is OpenGL only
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
  click_gestures_.push_back(gesture);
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

}  // namespace radio::ui

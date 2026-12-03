#pragma once

#include <gtk/gtk.h>

#include "ui/gl_object.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <random>
#include <string>
#include <vector>

namespace radio::ui {

// Home-sidebar beat playground: randomly cycles visual effects that punch to
// the music and shift color while a song is playing.
//
// The app enables OpenGL by default (--no-opengl-home-fx turns it off): a
// GtkGLArea path draws the same simulation with shaded backdrop, soft glow
// sprites, and additive ribbon strokes. A fresh stage starts on Cairo, and it
// falls back to Cairo whenever GL is unsupported or fails.
class BeatStage {
 public:
  // Simulation step. tick() advances exactly this much time; callers driving
  // it from the frame clock should accumulate real time and step in units of
  // this so animation speed does not depend on the display refresh rate.
  static constexpr double kStepSeconds = 1.0 / 60.0;

  BeatStage();
  ~BeatStage();

  BeatStage(const BeatStage&) = delete;
  BeatStage& operator=(const BeatStage&) = delete;

  GtkWidget* widget() const { return root_; }

  void set_active(bool active);
  // Switch renderer at runtime. If GL init fails, stays on Cairo and returns
  // false.
  bool set_use_opengl(bool enabled);
  bool use_opengl() const { return use_opengl_; }
  // Called when the renderer actually in use changes outside set_use_opengl,
  // i.e. when OpenGL fails at realize or render time and the stage falls
  // back to Cairo. The argument is the new use_opengl() value.
  void set_renderer_changed_callback(std::function<void(bool)> callback);
  bool effect_locked() const { return effect_locked_; }
  // Fullscreen karaoke: no lock tooltip or click-to-toggle. A lock set
  // beforehand stays set.
  void set_presentation(bool enabled);
  // Widget drawn above the stage (fullscreen lyrics). nullptr detaches it.
  // The caller keeps the widget alive.
  void set_foreground(GtkWidget* widget);
  // Skip to the next animation (unlocks if pinned). Used by Ctrl+Shift+A.
  void advance_effect();
  // Drive title/artist/album text FX from the now-playing track.
  void set_track_info(std::string title, std::string artist, std::string album);
  void on_levels(float bass, float overall);
  // Idle scene, OpenGL only: a mirror ball spinning slowly under a spotlight
  // and throwing sparkles around the room. Request it while the stage is
  // visible and nothing is playing; it cross-fades with the beat effects.
  // Under Cairo (or if its shader fails) the request is ignored.
  void set_idle_scene(bool show);
  // The idle scene needs frames: shown, or still fading out.
  bool idle_scene_running() const;
  bool tick();
  void detach();

 private:
  enum class Effect {
    Fireworks,
    PulseRings,
    NeonBars,
    Starburst,
    Fountain,
    Orbits,
    Rain,
    Tunnel,
    ColorSnow,
    StarField,
    Helix,
    Kaleido,
    Vortex,
    Lattice,
    // Track-aware FX (title / artist / album) — especially rich under OpenGL.
    TitleWave,
    NameHalo,
    CreditFly,
    EchoStack,
    Count,
  };

  struct Particle {
    float x = 0;
    float y = 0;
    float vx = 0;
    float vy = 0;
    float life = 0;
    float max_life = 1;
    float r = 1;
    float g = 1;
    float b = 1;
    float size = 2;
  };

  struct Rocket {
    float x = 0;
    float y = 0;
    float vx = 0;
    float vy = 0;
    float fuse = 0;
    float r = 1;
    float g = 1;
    float b = 1;
  };

  struct Orbiter {
    float angle = 0;
    float radius = 40;
    float speed = 1;
    float size = 6;
  };

  // 3D-ish warp stars: x/y are offsets from center, z is depth.
  struct Star {
    float x = 0;
    float y = 0;
    float z = 1;
    float r = 1;
    float g = 1;
    float b = 1;
    float size = 1.5f;
  };

  // Screen-space vertex. `u`/`v` are sprite disc coords (-1..1) or ribbon
  // across/along coords; everything is drawn as textured triangles (no
  // gl_PointCoord — unreliable on some GtkGLArea drivers).
  struct GlVertex {
    float x = 0;
    float y = 0;
    float u = 0;
    float v = 0;
    float r = 1;
    float g = 1;
    float b = 1;
    float a = 1;
  };

  void draw(cairo_t* cr, int width, int height);
  void clear_transient();
  void reshuffle_effect_deck();
  void pick_next_effect();
  bool effect_uses_text(Effect effect) const;
  void restore_parked_text_effect();
  void color_from_hue(float hue, float sat, float val, float& r, float& g,
                      float& b) const;
  void current_palette(float& r, float& g, float& b, float& r2, float& g2,
                       float& b2) const;
  void queue_redraw();
  int content_width() const;
  int content_height() const;

  void on_beat_hit(int width, int height, float energy);
  void launch_rocket(int width, int height, float energy);
  void explode(const Rocket& rocket);
  void spawn_burst(int width, int height, float energy);
  void spawn_fountain(int width, int height, float energy);
  void spawn_rain(int width, int height, float energy);
  void spawn_snow(int width, int height, float energy, int count);
  void spawn_helix_glitter(int width, int height, float energy);
  void spawn_vortex_stream(int width, int height, float energy, int count);
  void seed_starfield(int count);
  void reset_star(Star& star, bool scatter_depth);

  void tick_fireworks();
  void tick_fountain();
  void tick_rain();
  void tick_snow(int width, int height);
  void tick_starfield(int width, int height);
  void tick_orbits(float energy);
  void tick_vortex(int width, int height);
  void tick_camera(float energy);
  void update_effect_alpha();
  // Scales continuous / ambient motion only (warp, drift, spin). Beat pulse,
  // color, and hit intensity stay at full strength. Lower under OpenGL.
  float ambient_motion_scale() const;
  void bind_click_toggle(GtkWidget* target);
  void on_stage_clicked();
  void set_effect_locked(bool locked);
  void update_lock_ui();
  void apply_stage_cursor();

  void draw_backdrop(cairo_t* cr, int width, int height);
  void draw_fireworks(cairo_t* cr);
  void draw_pulse_rings(cairo_t* cr, int width, int height);
  void draw_neon_bars(cairo_t* cr, int width, int height);
  void draw_starburst(cairo_t* cr, int width, int height);
  void draw_fountain(cairo_t* cr);
  void draw_orbits(cairo_t* cr, int width, int height);
  void draw_rain(cairo_t* cr);
  void draw_tunnel(cairo_t* cr, int width, int height);
  void draw_color_snow(cairo_t* cr);
  void draw_starfield(cairo_t* cr, int width, int height);
  void draw_helix(cairo_t* cr, int width, int height);
  void draw_kaleido(cairo_t* cr, int width, int height);
  void draw_vortex(cairo_t* cr, int width, int height);
  void draw_lattice(cairo_t* cr, int width, int height);
  void draw_title_wave(cairo_t* cr, int width, int height);
  void draw_name_halo(cairo_t* cr, int width, int height);
  void draw_credit_fly(cairo_t* cr, int width, int height);
  void draw_echo_stack(cairo_t* cr, int width, int height);
  void draw_idle(cairo_t* cr, int width, int height);
  void draw_track_text_cairo(cairo_t* cr, float cx, float cy, float scale,
                             float alpha, bool with_artist,
                             bool with_album) const;
  bool has_track_text() const;
  void invalidate_text_texture();
  void ensure_gl_text_resources();
  void rebuild_gl_text_texture();
  void gl_emit_textured_quad(float x0, float y0, float x1, float y1, float u0,
                             float v0, float u1, float v1, float r, float g,
                             float b, float a);
  void gl_flush_text(int width, int height);
  void gl_draw_track_text_fx(int width, int height);

  void ensure_gl_area();
  void destroy_gl_resources();
  bool on_gl_render();
  void on_gl_realize();
  void on_gl_unrealize();
  void gl_draw_frame(int width, int height);
  void gl_draw_shaded_backdrop(int width, int height);
  // Compiled on first use; a failure disables only the idle scene.
  bool ensure_disco_program();
  void gl_draw_disco(int width, int height);
  bool idle_scene_wanted() const;
  void gl_emit_point(float x, float y, float z, float r, float g, float b,
                     float a, float size);
  void gl_emit_sprite_quad(float x, float y, float r, float g, float b, float a,
                           float size, int mode);
  void gl_emit_line(float x0, float y0, float z0, float x1, float y1, float z1,
                    float r, float g, float b, float a, float width);
  void gl_emit_ribbon(float x0, float y0, float x1, float y1, float r, float g,
                      float b, float a, float half_width);
  void gl_flush_batches(int width, int height);
  // Project world coords through spin / tilt / zoom into screen pixels.
  void project3(float x, float y, float z, float& sx, float& sy, int width,
                int height) const;
  void apply_camera_cairo(cairo_t* cr, int width, int height) const;
  void fail_gl(const char* reason);
  // Drain GL error queue; logs each error at warn with `where` context.
  // Returns true if any error was present.
  bool gl_log_errors(const char* where);
  static const char* effect_name(Effect effect);
  static const char* effect_label(Effect effect);
  // Uploads `verts` into gl_vbo_ (bound to GL_ARRAY_BUFFER), growing the
  // buffer only when needed and orphaning it otherwise.
  void gl_upload_vertices(const std::vector<GlVertex>& verts);
  // `header` is the #version line (and precision for GLES) for the context.
  static unsigned compile_shader(unsigned type, const char* header,
                                 const char* src,
                                 const char* label);
  static unsigned link_program(unsigned vs, unsigned fs, const char* label);

  // GtkOverlay (public widget). BeatStage holds a strong ref (ref_sink) so
  // the whole subtree stays valid until detach(), even after the window that
  // showed it has been disposed.
  GtkWidget* root_ = nullptr;
  GtkWidget* stage_stack_ = nullptr;    // GtkStack: cairo | gl
  GtkWidget* lock_icon_ = nullptr;      // Tiny lock overlaid bottom-right
  GtkWidget* foreground_ = nullptr;     // Optional overlay (karaoke lyrics)
  GtkDrawingArea* area_ = nullptr;      // Cairo path
  GtkGLArea* gl_area_ = nullptr;        // OpenGL path (created on demand)
  bool use_opengl_ = false;
  bool effect_locked_ = false;          // Click-to-pin current effect
  bool presentation_ = false;           // Fullscreen: no hover hint or click toggle
  // A text animation pinned before fullscreen is hidden while lyrics are up,
  // then restored with the pin when presentation ends.
  bool parked_text_lock_ = false;
  Effect parked_text_effect_ = Effect::TitleWave;
  // Click gestures connected with `this`; disconnected in detach().
  std::vector<GtkGesture*> click_gestures_;
  std::function<void(bool)> renderer_changed_;
  bool gl_ready_ = false;
  bool gl_failed_ = false;
  bool gl_logged_first_frame_ = false;
  bool gl_logged_active_geometry_ = false;
  bool gl_logged_zero_size_ = false;
  unsigned gl_frames_ = 0;
  // Consecutive rendered frames that raised GL errors; fall back to Cairo
  // once this reaches a limit instead of spamming the log forever.
  int gl_error_frames_ = 0;
  // GL error lines written this GL session (rate limiting).
  unsigned gl_error_lines_ = 0;
  // True when the context is OpenGL ES (3.0+) rather than desktop GL 3.3.
  bool gl_is_gles_ = false;
  GlObject gl_program_{GlObject::Kind::Program};       // sprites + ribbons
  GlObject gl_bg_program_{GlObject::Kind::Program};    // shaded backdrop
  GlObject gl_text_program_{GlObject::Kind::Program};  // title/artist quads
  GlObject gl_disco_program_{GlObject::Kind::Program};  // idle mirror ball
  GlObject gl_vao_{GlObject::Kind::VertexArray};
  GlObject gl_empty_vao_{GlObject::Kind::VertexArray};  // attribute-less draws
  GlObject gl_vbo_{GlObject::Kind::Buffer};
  GlObject gl_text_tex_{GlObject::Kind::Texture};
  // Bytes allocated in gl_vbo_ (see gl_upload_vertices).
  std::size_t gl_vbo_capacity_ = 0;
  int gl_text_tex_w_ = 0;
  int gl_text_tex_h_ = 0;
  bool text_texture_dirty_ = true;
  int gl_u_resolution_ = -1;
  int gl_u_mode_ = -1;
  int gl_u_pulse_ = -1;
  int gl_u_effect_alpha_ = -1;
  int gl_bg_u_resolution_ = -1;
  int gl_bg_u_time_ = -1;
  int gl_bg_u_pulse_ = -1;
  int gl_bg_u_hue_ = -1;
  int gl_bg_u_spin_ = -1;
  int gl_disco_u_resolution_ = -1;
  int gl_disco_u_time_ = -1;
  int gl_disco_u_alpha_ = -1;
  // Disco shader failed to build: never retried, beat effects unaffected.
  bool disco_failed_ = false;
  int gl_text_u_resolution_ = -1;
  int gl_text_u_tex_ = -1;
  int gl_text_u_pulse_ = -1;
  int gl_text_u_effect_alpha_ = -1;
  std::vector<GlVertex> gl_sprites_;  // mode 0 soft discs
  std::vector<GlVertex> gl_ribbons_;  // mode 1 soft strokes
  std::vector<GlVertex> gl_text_tris_;

  std::string track_title_;
  std::string track_artist_;
  std::string track_album_;

  bool active_ = false;
  bool idle_requested_ = false;
  float idle_alpha_ = 0.0f;  // idle scene opacity, eased toward 0 or 1
  float idle_time_ = 0.0f;   // idle scene clock (spin, sparkles)
  Effect effect_ = Effect::Fireworks;
  float bass_ = 0.0f;
  float overall_ = 0.0f;
  float cooldown_ = 0.0f;
  float bass_ema_ = 0.0f;  // kept in sync with onset helper state
  float hue_ = 0.72f;
  float effect_timer_ = 0.0f;
  float effect_duration_ = 22.0f;
  // 0..1 opacity for the active FX layer (fade in/out between effects).
  float effect_alpha_ = 1.0f;
  float pulse_ = 0.0f;
  float time_ = 0.0f;
  // Shared camera motion for zoom / spin (Cairo + GL).
  float cam_zoom_ = 1.0f;
  float cam_spin_ = 0.0f;
  float cam_tilt_ = 0.0f;
  std::array<float, 16> bar_levels_{};
  std::array<Effect, static_cast<std::size_t>(Effect::Count)> effect_deck_{};
  std::size_t effect_deck_pos_ =
      static_cast<std::size_t>(Effect::Count);  // force reshuffle
  std::vector<Rocket> rockets_;
  std::vector<Particle> particles_;
  std::vector<Orbiter> orbiters_;
  std::vector<Star> stars_;
  float snow_spawn_ = 0.0f;
  std::mt19937 rng_{std::random_device{}()};
};

}  // namespace radio::ui

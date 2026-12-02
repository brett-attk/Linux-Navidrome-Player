// Home beat visuals: every effect drawn with Cairo and with OpenGL (Mesa
// software GL under Xvfb), effect pinning, presentation mode and teardown.

#include "ui_test_support.hpp"

#include "ui/beat_stage.hpp"

#include <cmath>

using radio::ui::BeatStage;
namespace ui = radio::test::ui;

namespace {

// Enough skips to visit every effect at least once (effects are shuffled in
// a deck, and track-text FX are included).
constexpr int kEffectVisits = 24;

// Drive the stage like MainWindow does: levels from a fake beat, fixed steps,
// and real frames so the draw/render callbacks run.
void run_frames(BeatStage& stage, int frames, int seed) {
  for (int i = 0; i < frames; ++i) {
    const float phase = static_cast<float>(i + seed) * 0.37f;
    const float bass = (i % 8 == 0) ? 1.0f : 0.2f + 0.2f * std::sin(phase);
    stage.on_levels(bass, 0.5f + 0.4f * std::sin(phase * 0.5f));
    stage.tick();
    gtk_widget_queue_draw(stage.widget());
    if (i % 3 == 0) {
      g_main_context_iteration(nullptr, FALSE);
    }
  }
  ui::pump_for(20);
}

void visit_all_effects(BeatStage& stage) {
  for (int visit = 0; visit < kEffectVisits; ++visit) {
    stage.advance_effect();
    run_frames(stage, 40, visit * 13);
  }
}

}  // namespace

TEST(BeatStageUi, cairo_draws_every_effect) {
  ui::NoGtkWarnings no_warnings;
  BeatStage stage;
  stage.set_track_info("Midnight Signal", "The Testers", "Loopback Sessions");
  auto* window = ui::host_window(stage.widget(), 960, 540);
  stage.set_active(true);
  CHECK_FALSE(stage.use_opengl());
  visit_all_effects(stage);

  // Resize mid-animation (karaoke fullscreen does this).
  gtk_window_set_default_size(window, 1600, 900);
  run_frames(stage, 60, 5);
  gtk_window_set_default_size(window, 320, 200);
  run_frames(stage, 60, 9);

  // Silence, then an empty track (text FX with nothing to draw).
  for (int i = 0; i < 90; ++i) {
    stage.on_levels(0.0f, 0.0f);
    stage.tick();
  }
  stage.set_track_info("", "", "");
  visit_all_effects(stage);

  stage.set_active(false);
  stage.detach();
  ui::destroy_window(window);
}

TEST(BeatStageUi, opengl_renders_every_effect_or_falls_back_cleanly) {
  ui::NoGtkWarnings no_warnings;
  BeatStage stage;
  int renderer_changes = 0;
  bool last_renderer = true;
  stage.set_renderer_changed_callback([&](bool gl) {
    ++renderer_changes;
    last_renderer = gl;
  });
  stage.set_track_info("Signal", "Testers", "Sessions");
  CHECK_TRUE(stage.set_use_opengl(true));
  auto* window = ui::host_window(stage.widget(), 960, 540);
  stage.set_active(true);
  visit_all_effects(stage);
  // Xvfb has Mesa llvmpipe, so GL is expected to work. If it does not, the
  // stage must have told us it switched to Cairo.
  if (!stage.use_opengl()) {
    CHECK(renderer_changes >= 1);
    CHECK_FALSE(last_renderer);
  }

  gtk_window_set_default_size(window, 1500, 850);
  run_frames(stage, 60, 3);

  // Switch renderers at runtime both ways.
  stage.set_use_opengl(false);
  CHECK_FALSE(stage.use_opengl());
  run_frames(stage, 30, 4);
  stage.set_use_opengl(true);
  run_frames(stage, 30, 6);

  stage.detach();
  ui::destroy_window(window);
}

// Paused or stopped: the OpenGL disco ball. It fades in, gives way to the
// beat effects when playback starts, and lets the timer stop once hidden.
TEST(BeatStageUi, opengl_idle_disco_scene_fades_and_stops) {
  ui::NoGtkWarnings no_warnings;
  BeatStage stage;
  CHECK_TRUE(stage.set_use_opengl(true));
  auto* window = ui::host_window(stage.widget(), 640, 420);
  ui::pump_for(50);  // realize the GL area

  stage.set_idle_scene(true);
  if (!stage.use_opengl()) {
    // No GL here: the request is ignored and nothing keeps ticking.
    CHECK_FALSE(stage.idle_scene_running());
    stage.detach();
    ui::destroy_window(window);
    return;
  }
  CHECK_TRUE(stage.idle_scene_running());
  for (int i = 0; i < 120; ++i) {
    CHECK_TRUE(stage.tick());
    gtk_widget_queue_draw(stage.widget());
    g_main_context_iteration(nullptr, FALSE);
  }
  ui::pump_for(20);
  CHECK_TRUE(stage.use_opengl());  // the disco shader did not break GL

  // Resize mid-scene (karaoke fullscreen while paused).
  gtk_window_set_default_size(window, 1400, 800);
  run_frames(stage, 30, 2);

  // Playback starts: beat effects take over and the ball fades out.
  stage.set_idle_scene(false);
  stage.set_active(true);
  run_frames(stage, 90, 7);
  CHECK_FALSE(stage.idle_scene_running());
  CHECK_TRUE(stage.use_opengl());

  // Paused again on another page: hidden, so nothing should keep running.
  stage.set_active(false);
  stage.set_idle_scene(false);
  bool still_ticking = true;
  for (int i = 0; i < 600 && still_ticking; ++i) {
    still_ticking = stage.tick();
  }
  CHECK_FALSE(still_ticking);

  stage.detach();
  ui::destroy_window(window);
}

TEST(BeatStageUi, cairo_ignores_idle_scene) {
  ui::NoGtkWarnings no_warnings;
  BeatStage stage;
  auto* window = ui::host_window(stage.widget(), 320, 240);
  stage.set_idle_scene(true);
  CHECK_FALSE(stage.idle_scene_running());
  // Leftover effect state may drain for a while; the request must not keep
  // the timer alive after that.
  bool still_ticking = true;
  for (int i = 0; i < 600 && still_ticking; ++i) {
    still_ticking = stage.tick();
  }
  CHECK_FALSE(still_ticking);
  ui::pump_for(20);
  stage.detach();
  ui::destroy_window(window);
}

TEST(BeatStageUi, pin_presentation_and_foreground) {
  ui::NoGtkWarnings no_warnings;
  BeatStage stage;
  auto* window = ui::host_window(stage.widget());
  stage.set_active(true);
  run_frames(stage, 10, 1);

  // Clicking the stage pins (locks) the current effect; clicking again unpins.
  auto gestures = ui::find_all(stage.widget(), GTK_TYPE_WIDGET);
  CHECK_FALSE(stage.effect_locked());
  bool toggled = false;
  for (GtkWidget* w : gestures) {
    GListModel* controllers = gtk_widget_observe_controllers(w);
    for (guint i = 0; i < g_list_model_get_n_items(controllers) && !toggled; ++i) {
      auto* c = G_OBJECT(g_list_model_get_item(controllers, i));
      if (GTK_IS_GESTURE_CLICK(c)) {
        g_signal_emit_by_name(c, "released", 1, 10.0, 10.0);
        toggled = stage.effect_locked();
      }
      g_object_unref(c);
    }
    g_object_unref(controllers);
  }
  CHECK_TRUE(toggled);
  // Skipping unpins.
  stage.advance_effect();
  CHECK_FALSE(stage.effect_locked());

  // Fullscreen karaoke: lyrics drawn over the stage.
  auto* lyrics = gtk_label_new("Over the stage");
  g_object_ref_sink(lyrics);
  stage.set_presentation(true);
  stage.set_foreground(lyrics);
  run_frames(stage, 30, 2);
  stage.set_foreground(nullptr);
  stage.set_presentation(false);
  g_object_unref(lyrics);
  run_frames(stage, 10, 3);

  stage.detach();
  stage.detach();  // idempotent
  ui::destroy_window(window);
}

TEST(BeatStageUi, destroyed_with_window_still_open) {
  ui::NoGtkWarnings no_warnings;
  auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  auto* window = ui::host_window(box);
  {
    BeatStage stage;
    CHECK_TRUE(stage.set_use_opengl(true));
    gtk_box_append(GTK_BOX(box), stage.widget());
    gtk_widget_set_vexpand(stage.widget(), TRUE);
    stage.set_active(true);
    run_frames(stage, 30, 7);
    gtk_box_remove(GTK_BOX(box), stage.widget());
    stage.detach();
  }
  // Frames after the stage is gone must not reach it.
  ui::pump_for(100);
  ui::destroy_window(window);
}

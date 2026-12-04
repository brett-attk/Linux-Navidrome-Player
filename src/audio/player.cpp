#include "audio/player.hpp"

#include "audio/beat_math.hpp"
#include "util/log.hpp"
#include "util/safe.hpp"

#include <gst/controller/gstdirectcontrolbinding.h>
#include <gst/controller/gstinterpolationcontrolsource.h>
#include <gst/gst.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

namespace radio::audio {
namespace {

struct WatchContext {
  Player* self = nullptr;
  std::shared_ptr<std::atomic<bool>> alive;
};

constexpr int kSpectrumFftBands = 64;
// Fast enough for visuals; still cheap so the playback branch stays primary.
constexpr guint64 kSpectrumIntervalNs = 25 * GST_MSECOND;

bool link_tee_pad(GstElement* tee, GstElement* sink_element) {
  GstPad* tee_src = gst_element_request_pad_simple(tee, "src_%u");
  GstPad* sink_pad = gst_element_get_static_pad(sink_element, "sink");
  if (!tee_src || !sink_pad) {
    if (tee_src) {
      gst_element_release_request_pad(tee, tee_src);
      gst_object_unref(tee_src);
    }
    if (sink_pad) {
      gst_object_unref(sink_pad);
    }
    return false;
  }
  const bool ok = gst_pad_link(tee_src, sink_pad) == GST_PAD_LINK_OK;
  gst_object_unref(sink_pad);
  gst_object_unref(tee_src);
  return ok;
}

// The audible output. RADIO_AUDIO_SINK names another sink factory (tests use
// "fakesink" so they make no sound and need no audio device). A substitute
// sink still runs in real time.
GstElement* make_output_sink() {
  const char* name = g_getenv("RADIO_AUDIO_SINK");
  if (name == nullptr || *name == '\0') {
    return gst_element_factory_make("autoaudiosink", "real-sink");
  }
  GstElement* sink = gst_element_factory_make(name, "real-sink");
  if (sink != nullptr &&
      g_object_class_find_property(G_OBJECT_GET_CLASS(sink), "sync") != nullptr) {
    g_object_set(sink, "sync", TRUE, nullptr);
  }
  return sink;
}

void abandon_element(GstElement*& element) {
  if (element) {
    gst_object_unref(element);
    element = nullptr;
  }
}

// Play-only sink used when the optional visualizer branch cannot be built.
GstElement* build_play_only_sink() {
  auto* bin = gst_bin_new("radio-audio-sink");
  auto* sink = make_output_sink();
  if (!bin || !sink) {
    abandon_element(bin);
    abandon_element(sink);
    return nullptr;
  }
  gst_bin_add(GST_BIN(bin), sink);
  GstPad* sink_pad = gst_element_get_static_pad(sink, "sink");
  if (!sink_pad) {
    gst_object_unref(bin);
    return nullptr;
  }
  gst_element_add_pad(bin, gst_ghost_pad_new("sink", sink_pad));
  gst_object_unref(sink_pad);
  return bin;
}

}  // namespace

Player::Player() {
  static bool gst_inited = false;
  if (!gst_inited) {
    gst_init(nullptr, nullptr);
    gst_inited = true;
  }
  alive_ = std::make_shared<std::atomic<bool>>(true);
  pipeline_ = gst_element_factory_make("playbin", "player");
  if (pipeline_) {
    g_object_set(pipeline_, "volume", volume_, nullptr);
    configure_network_buffering();
    build_audio_filter();
    build_audio_sink();
    if (audio_sink_ && GST_IS_BIN(audio_sink_)) {
      // Borrowed: the bin keeps it alive as long as the pipeline.
      GstElement* out = gst_bin_get_by_name(GST_BIN(audio_sink_), "real-sink");
      if (out) {
        output_sink_ = out;
        gst_object_unref(out);
      }
    }
    // Gapless: runs on a streaming thread near the end of each track.
    g_signal_connect_data(
        pipeline_, "about-to-finish",
        G_CALLBACK(+[](GstElement*, gpointer user_data) {
          auto* d = static_cast<WatchContext*>(user_data);
          if (d->alive && d->alive->load() && d->self) {
            d->self->on_about_to_finish();
          }
        }),
        new WatchContext{this, alive_},
        +[](gpointer p, GClosure*) { delete static_cast<WatchContext*>(p); },
        G_CONNECT_DEFAULT);
  }
}

void Player::on_about_to_finish() {
  std::string uri;
  {
    std::lock_guard<std::mutex> lock(next_uri_mu_);
    if (next_uri_.empty()) {
      return;  // no next track: this one ends with EOS
    }
    uri.swap(next_uri_);
    handed_off_tag_ = std::move(next_tag_);
    next_tag_.clear();
  }
  // Never log the URI — Subsonic stream URLs embed auth tokens.
  util::log_info("playback", "about-to-finish queued next track (gapless)");
  next_uri_used_ = true;
  g_object_set(pipeline_, "uri", uri.c_str(), nullptr);
}

void Player::set_next_uri(std::string uri, std::string tag) {
  std::lock_guard<std::mutex> lock(next_uri_mu_);
  next_uri_ = std::move(uri);
  next_tag_ = next_uri_.empty() ? std::string{} : std::move(tag);
}

bool Player::has_next_uri() const {
  std::lock_guard<std::mutex> lock(next_uri_mu_);
  return !next_uri_.empty();
}

void Player::configure_network_buffering() {
  if (!pipeline_) {
    return;
  }
  // Enable progressive download + demux buffering for HTTP streams so short
  // network stalls do not underrun the audio sink.
  gint flags = 0;
  g_object_get(pipeline_, "flags", &flags, nullptr);
  flags |= kPlayFlagDownload | kPlayFlagBuffering;
  g_object_set(pipeline_, "flags", flags, "buffer-duration",
               static_cast<gint64>(kNetworkBufferDurationNs), "buffer-size",
               kNetworkBufferSizeBytes, nullptr);
}

Player::~Player() {
  destroying_ = true;
  if (alive_) {
    alive_->store(false);
  }
  // Drop callbacks before stop() so empty std::function invokes (which throw
  // bad_function_call and would lazy-start the log writer) cannot run.
  state_cb_ = {};
  progress_cb_ = {};
  eos_cb_ = {};
  error_cb_ = {};
  track_started_cb_ = {};
  stop();
  clear_fade();
  if (tick_id_) {
    g_source_remove(tick_id_);
    tick_id_ = 0;
  }
  if (bus_watch_id_) {
    g_source_remove(bus_watch_id_);
    bus_watch_id_ = 0;
  }
  if (pipeline_) {
    GstBus* bus = gst_element_get_bus(GST_ELEMENT(pipeline_));
    if (bus) {
      gst_bus_set_sync_handler(bus, nullptr, nullptr, nullptr);
      gst_object_unref(bus);
    }
  }
  if (pipeline_) {
    g_object_set(pipeline_, "audio-filter", static_cast<GstElement*>(nullptr),
                 nullptr);
    g_object_set(pipeline_, "audio-sink", static_cast<GstElement*>(nullptr),
                 nullptr);
    gst_object_unref(pipeline_);
    pipeline_ = nullptr;
  }
  equalizer_ = nullptr;
  audio_sink_ = nullptr;
  output_sink_ = nullptr;
  fade_volume_ = nullptr;
}

void Player::build_audio_filter() {
  // EQ, then the fade gain the crossfade ramps. Either may be missing; the
  // other still works.
  auto* eq = gst_element_factory_make("equalizer-10bands", "eq");
  auto* fade = gst_element_factory_make("volume", "fade-volume");
  if (eq && fade) {
    auto* bin = gst_bin_new("radio-filter");
    gst_bin_add_many(GST_BIN(bin), eq, fade, nullptr);
    GstPad* in = gst_element_get_static_pad(eq, "sink");
    GstPad* out = gst_element_get_static_pad(fade, "src");
    if (gst_element_link(eq, fade) && in && out) {
      gst_element_add_pad(bin, gst_ghost_pad_new("sink", in));
      gst_element_add_pad(bin, gst_ghost_pad_new("src", out));
      equalizer_ = eq;
      fade_volume_ = fade;
      g_object_set(pipeline_, "audio-filter", bin, nullptr);
    } else {
      gst_object_unref(bin);
      eq = gst_element_factory_make("equalizer-10bands", "eq");
      fade = nullptr;
    }
    if (in) {
      gst_object_unref(in);
    }
    if (out) {
      gst_object_unref(out);
    }
  }
  if (!equalizer_ && !fade_volume_) {
    if (eq) {
      equalizer_ = eq;
      g_object_set(pipeline_, "audio-filter", eq, nullptr);
    } else if (fade) {
      fade_volume_ = fade;
      g_object_set(pipeline_, "audio-filter", fade, nullptr);
    }
  }
  if (!fade_volume_) {
    util::log_warn("playback", "fade-volume element missing; crossfade off");
  }
  apply_eq_to_element();
}

bool Player::set_fade_ramp(std::int64_t start_stream_ns, std::int64_t length_ns,
                           bool fade_in) {
  if (!fade_volume_ || length_ns <= 0) {
    return false;
  }
  clear_fade(fade_in ? 0.0 : 1.0);
  GstControlSource* cs = gst_interpolation_control_source_new();
  g_object_set(cs, "mode", GST_INTERPOLATION_MODE_LINEAR, nullptr);
  auto* tv = GST_TIMED_VALUE_CONTROL_SOURCE(cs);
  const std::int64_t start = std::max<std::int64_t>(0, start_stream_ns);
  // Hold the starting level from the top of the stream up to the ramp.
  gst_timed_value_control_source_set(tv, 0, fade_in ? 0.0 : 1.0);
  constexpr int kSteps = 24;  // linear segments approximating sin/cos
  for (int i = 0; i <= kSteps; ++i) {
    const double x = static_cast<double>(i) / kSteps;
    const double gain = fade_in ? std::sin(x * M_PI / 2.0) : std::cos(x * M_PI / 2.0);
    const auto t = static_cast<GstClockTime>(start + static_cast<std::int64_t>(
                                                         x * static_cast<double>(length_ns)));
    gst_timed_value_control_source_set(tv, t, gain);
  }
  GstControlBinding* binding = gst_direct_control_binding_new_absolute(
      GST_OBJECT(fade_volume_), "volume", cs);
  gst_object_unref(cs);  // the binding holds it
  if (!binding) {
    return false;
  }
  gst_object_ref(binding);  // ours, until clear_fade()
  gst_object_add_control_binding(GST_OBJECT(fade_volume_), binding);
  fade_binding_ = binding;
  return true;
}

void Player::clear_fade(double level) {
  if (!fade_volume_) {
    return;
  }
  if (fade_binding_) {
    gst_object_remove_control_binding(GST_OBJECT(fade_volume_),
                                      static_cast<GstControlBinding*>(fade_binding_));
    gst_object_unref(fade_binding_);
    fade_binding_ = nullptr;
  }
  g_object_set(fade_volume_, "volume", std::clamp(level, 0.0, 1.0), nullptr);
}

double Player::fade_value_at(std::int64_t stream_ns) const {
  if (!fade_volume_ || !fade_binding_) {
    return fade_level();
  }
  GValue* v = gst_control_binding_get_value(
      static_cast<GstControlBinding*>(fade_binding_),
      static_cast<GstClockTime>(std::max<std::int64_t>(0, stream_ns)));
  if (!v) {
    return fade_level();
  }
  const double out = g_value_get_double(v);
  g_value_unset(v);
  g_free(v);
  return out;
}

double Player::fade_level() const {
  if (!fade_volume_) {
    return 1.0;
  }
  gdouble v = 1.0;
  g_object_get(fade_volume_, "volume", &v, nullptr);
  return v;
}

void Player::preroll_uri(const std::string& uri) {
  if (!pipeline_ || uri.empty()) {
    return;
  }
  buffering_paused_ = false;
  stream_filled_ = false;
  pending_seek_ns_ = -1;
  known_duration_ns_ = 0;
  next_uri_used_ = false;
  util::log_info("playback", "preroll volume=" + std::to_string(volume_));
  gst_element_set_state(GST_ELEMENT(pipeline_), GST_STATE_NULL);
  set_state(State::Stopped);
  g_object_set(pipeline_, "uri", uri.c_str(), "volume", volume_, nullptr);
  ensure_bus_and_tick();
  if (gst_element_set_state(GST_ELEMENT(pipeline_), GST_STATE_PAUSED) ==
      GST_STATE_CHANGE_FAILURE) {
    util::log_error("playback", "preroll failed to reach PAUSED");
  }
}

bool Player::prerolled() const {
  if (!pipeline_) {
    return false;
  }
  GstState current = GST_STATE_VOID_PENDING;
  GstState pending = GST_STATE_VOID_PENDING;
  const GstStateChangeReturn ret =
      gst_element_get_state(GST_ELEMENT(pipeline_), &current, &pending, 0);
  return ret == GST_STATE_CHANGE_SUCCESS && current == GST_STATE_PAUSED &&
         pending == GST_STATE_VOID_PENDING;
}

void Player::start_prerolled() {
  if (pipeline_) {
    gst_element_set_state(GST_ELEMENT(pipeline_), GST_STATE_PLAYING);
  }
}

void Player::sync_started_state() {
  if (pipeline_ && state_ != State::Playing) {
    ensure_bus_and_tick();
    set_state(State::Playing);
  }
}

void Player::build_audio_sink() {
  // Playback is primary. The spectrum visualizer is optional and attached on
  // a leaky side-chain so analyzer stalls never block audible audio.
  auto* bin = gst_bin_new("radio-audio-sink");
  auto* tee = gst_element_factory_make("tee", "audio-tee");
  auto* q_play = gst_element_factory_make("queue", "play-queue");
  auto* sink = make_output_sink();
  auto* q_viz = gst_element_factory_make("queue", "viz-queue");
  auto* convert = gst_element_factory_make("audioconvert", "viz-convert");
  auto* spectrum = gst_element_factory_make("spectrum", "spectrum");
  auto* fakesink = gst_element_factory_make("fakesink", "viz-sink");

  const bool have_play = bin && tee && q_play && sink;
  const bool have_viz = q_viz && convert && spectrum && fakesink;
  if (!have_play) {
    abandon_element(bin);
    abandon_element(tee);
    abandon_element(q_play);
    abandon_element(sink);
    abandon_element(q_viz);
    abandon_element(convert);
    abandon_element(spectrum);
    abandon_element(fakesink);
    // Last resort: plain autoaudiosink so music still works.
    audio_sink_ = build_play_only_sink();
    if (audio_sink_) {
      g_object_set(pipeline_, "audio-sink", audio_sink_, nullptr);
    }
    return;
  }

  if (!have_viz) {
    abandon_element(q_viz);
    abandon_element(convert);
    abandon_element(spectrum);
    abandon_element(fakesink);
    abandon_element(tee);
    abandon_element(q_play);
    gst_bin_add(GST_BIN(bin), sink);
    GstPad* sink_pad = gst_element_get_static_pad(sink, "sink");
    if (!sink_pad) {
      gst_object_unref(bin);
      return;
    }
    gst_element_add_pad(bin, gst_ghost_pad_new("sink", sink_pad));
    gst_object_unref(sink_pad);
    audio_sink_ = bin;
    g_object_set(pipeline_, "audio-sink", bin, nullptr);
    return;
  }

  g_object_set(bin, "message-forward", TRUE, nullptr);
  // Playback queue cushions decode→sink; visualizer must drop, never block.
  g_object_set(q_play, "max-size-buffers", 0, "max-size-bytes", 0,
               "max-size-time",
               static_cast<guint64>(kPlayQueueMaxTimeNs), nullptr);
  g_object_set(q_viz, "leaky", 2 /* GST_QUEUE_LEAK_DOWNSTREAM */,
               "max-size-buffers", 1, "max-size-bytes", 0, "max-size-time",
               static_cast<guint64>(0), nullptr);
  g_object_set(spectrum, "bands", static_cast<guint>(kSpectrumFftBands),
               "threshold", kSpectrumThresholdDb, "interval",
               kSpectrumIntervalNs, "post-messages", TRUE, "message-phase",
               FALSE, "multi-channel", FALSE, nullptr);
  g_object_set(fakesink, "sync", FALSE, "async", FALSE, nullptr);

  gst_bin_add_many(GST_BIN(bin), tee, q_play, sink, q_viz, convert, spectrum,
                   fakesink, nullptr);

  bool ok = link_tee_pad(tee, q_play) && gst_element_link(q_play, sink);
  if (ok) {
    ok = link_tee_pad(tee, q_viz) &&
         gst_element_link_many(q_viz, convert, spectrum, fakesink, nullptr);
  }

  GstPad* tee_sink = gst_element_get_static_pad(tee, "sink");
  if (!ok || !tee_sink) {
    if (tee_sink) {
      gst_object_unref(tee_sink);
    }
    gst_object_unref(bin);
    // Visualizer linkage failed — fall back to play-only so audio still works.
    audio_sink_ = build_play_only_sink();
    if (audio_sink_) {
      g_object_set(pipeline_, "audio-sink", audio_sink_, nullptr);
    }
    return;
  }
  gst_element_add_pad(bin, gst_ghost_pad_new("sink", tee_sink));
  gst_object_unref(tee_sink);

  audio_sink_ = bin;
  g_object_set(pipeline_, "audio-sink", bin, nullptr);
}

void Player::set_state_callback(StateCb cb) { state_cb_ = std::move(cb); }
void Player::set_progress_callback(ProgressCb cb) {
  progress_cb_ = std::move(cb);
}
void Player::set_eos_callback(EosCb cb) { eos_cb_ = std::move(cb); }
void Player::set_error_callback(ErrorCb cb) { error_cb_ = std::move(cb); }
void Player::set_track_started_callback(TrackStartedCb cb) {
  track_started_cb_ = std::move(cb);
}

void Player::set_state(State state) {
  state_ = state;
  if (state_cb_) {
    util::invoke_nothrow(state_cb_, state_);
  }
}

void Player::store_spectrum(void* structure_ptr) {
  // Runs on the GStreamer streaming thread via the sync bus handler.
  // Keep this allocation-free and short so playback stays smooth.
  auto* structure = static_cast<const GstStructure*>(structure_ptr);
  const GValue* magnitudes = gst_structure_get_value(structure, "magnitude");
  if (!magnitudes) {
    return;
  }

  std::array<float, kSpectrumFftBands> raw{};
  std::size_t n = 0;
  if (GST_VALUE_HOLDS_ARRAY(magnitudes)) {
    n = std::min<std::size_t>(gst_value_array_get_size(magnitudes),
                              raw.size());
    for (std::size_t i = 0; i < n; ++i) {
      raw[i] = g_value_get_float(gst_value_array_get_value(
          magnitudes, static_cast<guint>(i)));
    }
  } else if (GST_VALUE_HOLDS_LIST(magnitudes)) {
    n = std::min<std::size_t>(gst_value_list_get_size(magnitudes), raw.size());
    for (std::size_t i = 0; i < n; ++i) {
      raw[i] = g_value_get_float(gst_value_list_get_value(
          magnitudes, static_cast<guint>(i)));
    }
  }
  if (n == 0) {
    return;
  }

  const BeatLevels levels =
      levels_from_magnitudes(std::span<const float>(raw.data(), n));
  {
    std::lock_guard<std::mutex> lock(beat_mu_);
    beat_levels_ = levels;
    ++beat_seq_;
  }
}

bool Player::pull_beat_levels(BeatLevels& out) {
  std::lock_guard<std::mutex> lock(beat_mu_);
  if (beat_pulled_seq_ == beat_seq_) {
    return false;
  }
  out = beat_levels_;
  beat_pulled_seq_ = beat_seq_;
  return true;
}

int Player::on_bus_sync(void* message_ptr) {
  auto* message = static_cast<GstMessage*>(message_ptr);
  if (GST_MESSAGE_TYPE(message) != GST_MESSAGE_ELEMENT) {
    return GST_BUS_PASS;
  }
  const GstStructure* structure = gst_message_get_structure(message);
  if (!structure || !gst_structure_has_name(structure, "spectrum")) {
    return GST_BUS_PASS;
  }
  store_spectrum(const_cast<GstStructure*>(structure));
  return GST_BUS_DROP;
}

bool Player::on_bus_message(void* message_ptr) {
  auto* message = static_cast<GstMessage*>(message_ptr);
  switch (GST_MESSAGE_TYPE(message)) {
    case GST_MESSAGE_EOS:
      util::log_info("playback", "eos position_ns=" +
                                     std::to_string(position_ns()) +
                                     " duration_ns=" +
                                     std::to_string(duration_ns()));
      buffering_paused_ = false;
      stream_filled_ = false;
      set_state(State::Stopped);
      if (eos_cb_) {
        util::invoke_nothrow(eos_cb_);
      }
      break;
    case GST_MESSAGE_BUFFERING: {
      // playbin posts percent while filling network/demux buffers. Pause the
      // pipeline until full so the sink never underruns; keep app state as
      // Playing so the UI does not flicker to pause.
      gint percent = 0;
      gst_message_parse_buffering(message, &percent);
      if (percent < 100) {
        if (state_ == State::Playing && !buffering_paused_) {
          buffering_paused_ = true;
          const std::int64_t heard = output_position_ns();
          const std::string detail = "percent=" + std::to_string(percent) +
                                     " position_ns=" + std::to_string(heard) +
                                     " duration_ns=" + std::to_string(duration_ns());
          if (stream_filled_ && heard - filled_at_ns_ > kUnderrunPlayedNs) {
            // The buffer had filled and music was heard since: the network
            // fell behind and playback stops until it refills. (At stream
            // start playbin reports 100 % and then drops back before any
            // audio plays; that is the normal fill and is not counted.)
            util::log_warn("playback", "underrun: buffering mid-track " + detail);
          } else {
            // Filling up at the start of a stream (or after a seek): normal.
            util::log_info("playback", "buffering " + detail);
          }
          gst_element_set_state(GST_ELEMENT(pipeline_), GST_STATE_PAUSED);
        }
      } else if (!stream_filled_ || buffering_paused_) {
        stream_filled_ = true;
        filled_at_ns_ = std::max<std::int64_t>(output_position_ns(), 0);
      }
      if (percent >= 100 && buffering_paused_) {
        buffering_paused_ = false;
        util::log_info("playback", "buffering complete position_ns=" +
                                       std::to_string(position_ns()));
        if (state_ == State::Playing) {
          gst_element_set_state(GST_ELEMENT(pipeline_), GST_STATE_PLAYING);
        }
      }
      break;
    }
    case GST_MESSAGE_WARNING: {
      GError* err = nullptr;
      gchar* debug = nullptr;
      gst_message_parse_warning(message, &err, &debug);
      std::string msg = err ? err->message : "GStreamer warning";
      if (debug && *debug) {
        msg += " debug=\"";
        msg += debug;
        msg += "\"";
      }
      if (err) {
        g_error_free(err);
      }
      g_free(debug);
      util::log_warn("gst", msg);
      break;
    }
    case GST_MESSAGE_ERROR: {
      GError* err = nullptr;
      gchar* debug = nullptr;
      gst_message_parse_error(message, &err, &debug);
      std::string msg = err ? err->message : "GStreamer error";
      if (debug && *debug) {
        msg += " debug=\"";
        msg += debug;
        msg += "\"";
      }
      if (err) {
        g_error_free(err);
      }
      g_free(debug);
      util::log_error("gst", msg);
      buffering_paused_ = false;
      stream_filled_ = false;
      set_state(State::Stopped);
      if (error_cb_) {
        util::invoke_nothrow(error_cb_, msg);
      }
      break;
    }
    case GST_MESSAGE_STATE_CHANGED: {
      if (GST_MESSAGE_SRC(message) == GST_OBJECT(pipeline_)) {
        GstState old_state = GST_STATE_NULL;
        GstState new_state = GST_STATE_NULL;
        gst_message_parse_state_changed(message, &old_state, &new_state,
                                        nullptr);
        if (new_state == GST_STATE_PLAYING) {
          set_state(State::Playing);
          apply_pending_seek();
        } else if (new_state == GST_STATE_PAUSED && state_ != State::Stopped) {
          // Ignore buffering-induced pauses so the UI stays on Playing.
          if (!buffering_paused_) {
            set_state(State::Paused);
          }
          apply_pending_seek();
        }
      }
      break;
    }
    case GST_MESSAGE_ASYNC_DONE:
      apply_pending_seek();
      break;
    case GST_MESSAGE_STREAM_START:
      stream_filled_ = false;  // a new stream starts filling
      if (next_uri_used_.exchange(false)) {
        known_duration_ns_ = 0;  // the queued track is playing now
        std::string tag;
        {
          std::lock_guard<std::mutex> lock(next_uri_mu_);
          tag.swap(handed_off_tag_);
        }
        util::log_info("playback", "stream-start queued track (gapless) tag=" + tag);
        if (track_started_cb_) {
          util::invoke_nothrow(track_started_cb_, tag);
        }
      }
      break;
    default:
      break;
  }
  return true;
}

bool Player::on_tick() {
  if (!pipeline_ || !progress_cb_ || state_ == State::Stopped) {
    return true;
  }
  gint64 pos = 0;
  gint64 dur = 0;
  if (gst_element_query_position(GST_ELEMENT(pipeline_), GST_FORMAT_TIME,
                                 &pos) &&
      gst_element_query_duration(GST_ELEMENT(pipeline_), GST_FORMAT_TIME,
                                 &dur) &&
      progress_cb_) {
    util::invoke_nothrow(progress_cb_, pos, dur);
  }
  return true;
}

void Player::ensure_bus_and_tick() {
  if (!pipeline_) {
    return;
  }
  if (!bus_watch_id_) {
    GstBus* bus = gst_element_get_bus(GST_ELEMENT(pipeline_));
    if (!bus) {
      return;
    }
    auto* sync_data = new WatchContext{this, alive_};
    gst_bus_set_sync_handler(
        bus,
        +[](GstBus*, GstMessage* message, gpointer user_data) -> GstBusSyncReply {
          auto* d = static_cast<WatchContext*>(user_data);
          if (!d->alive || !d->alive->load() || !d->self) {
            return GST_BUS_PASS;
          }
          return static_cast<GstBusSyncReply>(d->self->on_bus_sync(message));
        },
        sync_data, +[](gpointer p) { delete static_cast<WatchContext*>(p); });

    auto* data = new WatchContext{this, alive_};
    bus_watch_id_ = gst_bus_add_watch(
        bus,
        +[](GstBus*, GstMessage* message, gpointer user_data) -> gboolean {
          auto* d = static_cast<WatchContext*>(user_data);
          if (!d->alive || !d->alive->load() || !d->self) {
            return FALSE;
          }
          return d->self->on_bus_message(message) ? TRUE : FALSE;
        },
        data);
    g_object_set_data_full(G_OBJECT(pipeline_), "radio-bus-data", data,
                           +[](gpointer p) { delete static_cast<WatchContext*>(p); });
    gst_object_unref(bus);
  }

  if (!tick_id_) {
    auto* data = new WatchContext{this, alive_};
    tick_id_ = g_timeout_add_full(
        G_PRIORITY_DEFAULT, 250,
        +[](gpointer user_data) -> gboolean {
          auto* d = static_cast<WatchContext*>(user_data);
          if (!d->alive || !d->alive->load() || !d->self) {
            return G_SOURCE_REMOVE;
          }
          return d->self->on_tick() ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
        },
        data, +[](gpointer p) { delete static_cast<WatchContext*>(p); });
  }
}

void Player::apply_pending_seek() {
  if (!pipeline_ || pending_seek_ns_ < 0) {
    return;
  }
  // Stays pending if refused (still prerolling); the next ASYNC_DONE or
  // state change tries again.
  if (gst_element_seek_simple(GST_ELEMENT(pipeline_), GST_FORMAT_TIME,
                              static_cast<GstSeekFlags>(GST_SEEK_FLAG_FLUSH |
                                                        GST_SEEK_FLAG_KEY_UNIT),
                              pending_seek_ns_)) {
    pending_seek_ns_ = -1;
  }
}

void Player::play_uri(const std::string& uri, std::int64_t start_position_ns) {
  if (!pipeline_) {
    if (error_cb_) {
      util::invoke_nothrow(error_cb_,
                           std::string{"GStreamer playbin unavailable"});
    }
    return;
  }
  if (uri.empty()) {
    if (error_cb_) {
      util::invoke_nothrow(error_cb_, std::string{"Missing stream URL"});
    }
    return;
  }

  buffering_paused_ = false;
  stream_filled_ = false;
  pending_seek_ns_ = start_position_ns;
  known_duration_ns_ = 0;  // a new track; never report the old length
  next_uri_used_ = false;
  // Never log the URI — Subsonic stream URLs embed auth tokens.
  util::log_info("playback",
                 "play_uri start_ns=" + std::to_string(start_position_ns) +
                     " volume=" + std::to_string(volume_));
  gst_element_set_state(GST_ELEMENT(pipeline_), GST_STATE_NULL);
  g_object_set(pipeline_, "uri", uri.c_str(), "volume", volume_, nullptr);
  ensure_bus_and_tick();
  const GstStateChangeReturn ret =
      gst_element_set_state(GST_ELEMENT(pipeline_), GST_STATE_PLAYING);
  if (ret == GST_STATE_CHANGE_FAILURE) {
    util::log_error("playback", "play_uri failed to reach PLAYING");
    set_state(State::Stopped);
    if (error_cb_) {
      util::invoke_nothrow(error_cb_, std::string{"Failed to start playback"});
    }
    return;
  }
  set_state(State::Playing);
}

void Player::pause() {
  if (!pipeline_ || state_ != State::Playing) {
    return;
  }
  util::log_info("playback", "pause position_ns=" + std::to_string(position_ns()));
  buffering_paused_ = false;
  gst_element_set_state(GST_ELEMENT(pipeline_), GST_STATE_PAUSED);
  set_state(State::Paused);
}

void Player::resume() {
  if (!pipeline_ || state_ != State::Paused) {
    return;
  }
  util::log_info("playback",
                 "resume position_ns=" + std::to_string(position_ns()));
  buffering_paused_ = false;
  gst_element_set_state(GST_ELEMENT(pipeline_), GST_STATE_PLAYING);
  set_state(State::Playing);
}

void Player::stop() {
  if (!pipeline_) {
    return;
  }
  if (!destroying_) {
    util::log_info("playback", "stop");
  }
  buffering_paused_ = false;
  stream_filled_ = false;
  pending_seek_ns_ = -1;
  known_duration_ns_ = 0;
  next_uri_used_ = false;
  gst_element_set_state(GST_ELEMENT(pipeline_), GST_STATE_NULL);
  set_state(State::Stopped);
}

void Player::toggle_pause() {
  if (state_ == State::Playing) {
    pause();
  } else if (state_ == State::Paused) {
    resume();
  }
}

void Player::seek_ns(std::int64_t position_ns) {
  if (!pipeline_ || position_ns < 0) {
    return;
  }
  util::log_info("playback",
                 "seek target_ns=" + std::to_string(position_ns) +
                     " duration_ns=" + std::to_string(duration_ns()) +
                     " state=" +
                     (state_ == State::Playing
                          ? "playing"
                          : state_ == State::Paused ? "paused" : "stopped"));
  stream_filled_ = false;  // refilling after a seek is expected
  if (state_ == State::Stopped) {
    pending_seek_ns_ = position_ns;
    return;
  }
  // Until the pipeline has prerolled, GStreamer can accept a seek and still
  // drop it. Keep it pending; ASYNC_DONE / reaching PLAYING applies it.
  GstState current = GST_STATE_VOID_PENDING;
  GstState pending = GST_STATE_VOID_PENDING;
  gst_element_get_state(GST_ELEMENT(pipeline_), &current, &pending, 0);
  if (current < GST_STATE_PAUSED || pending != GST_STATE_VOID_PENDING) {
    pending_seek_ns_ = position_ns;
    return;
  }
  if (!gst_element_seek_simple(GST_ELEMENT(pipeline_), GST_FORMAT_TIME,
                               static_cast<GstSeekFlags>(
                                   GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT),
                               position_ns)) {
    pending_seek_ns_ = position_ns;
  }
}

void Player::seek(double fraction) {
  if (!pipeline_) {
    return;
  }
  fraction = std::clamp(fraction, 0.0, 1.0);
  // duration_ns() keeps the last known length, so a seek made while the
  // pipeline is mid state change (e.g. right after pause) is not dropped.
  const std::int64_t dur = duration_ns();
  if (dur <= 0) {
    return;
  }
  seek_ns(static_cast<std::int64_t>(fraction * static_cast<double>(dur)));
}

void Player::set_volume(double volume) {
  volume_ = std::clamp(volume, 0.0, 1.0);
  if (pipeline_) {
    g_object_set(pipeline_, "volume", volume_, nullptr);
  }
}

void Player::apply_eq_to_element() {
  if (!equalizer_) {
    return;
  }
  for (int i = 0; i < kEqBands; ++i) {
    GObject* band =
        gst_child_proxy_get_child_by_index(GST_CHILD_PROXY(equalizer_), i);
    if (!band) {
      continue;
    }
    const double gain =
        eq_.enabled ? eq_.gains_db[static_cast<std::size_t>(i)] : 0.0;
    const gdouble gain_db = static_cast<gdouble>(std::clamp(gain, -24.0, 12.0));
    g_object_set(band, "gain", gain_db, nullptr);
    g_object_unref(band);
  }
}

void Player::set_eq(const EqSettings& settings) {
  eq_ = settings;
  apply_eq_to_element();
}

double Player::volume() const { return volume_; }

BufferingSettings Player::buffering_settings() const {
  BufferingSettings out;
  if (!pipeline_) {
    return out;
  }
  gint flags = 0;
  gint64 buffer_duration = -1;
  gint buffer_size = -1;
  g_object_get(pipeline_, "flags", &flags, "buffer-duration", &buffer_duration,
               "buffer-size", &buffer_size, nullptr);
  out.download_enabled = (flags & kPlayFlagDownload) != 0;
  out.buffering_enabled = (flags & kPlayFlagBuffering) != 0;
  out.buffer_duration_ns = buffer_duration;
  out.buffer_size_bytes = buffer_size;

  if (audio_sink_) {
    GstElement* q_play =
        gst_bin_get_by_name(GST_BIN(audio_sink_), "play-queue");
    if (q_play) {
      guint64 max_time = 0;
      g_object_get(q_play, "max-size-time", &max_time, nullptr);
      out.play_queue_max_time_ns = max_time;
      gst_object_unref(q_play);
    }
  }
  return out;
}

std::int64_t Player::position_ns() const {
  if (!pipeline_) {
    return 0;
  }
  gint64 pos = 0;
  if (!gst_element_query_position(GST_ELEMENT(pipeline_), GST_FORMAT_TIME,
                                  &pos)) {
    return 0;
  }
  return pos;
}

std::int64_t Player::output_position_ns() const {
  if (!output_sink_) {
    return position_ns();
  }
  gint64 pos = 0;
  if (!gst_element_query_position(GST_ELEMENT(output_sink_), GST_FORMAT_TIME, &pos) ||
      pos < 0) {
    return -1;  // briefly unknown; never fall back to the early pipeline answer
  }
  return pos;
}

std::int64_t Player::output_latency_ns() const {
  // Stream position from playbin leads what leaves the speakers (sink ring
  // buffer, Pulse/PipeWire, DAC). Karaoke apps compensate with a latency
  // offset so highlights track the audible word, not the decode clock.
  constexpr std::int64_t kBaseLatencyNs = 250'000'000LL;  // 250ms floor
  constexpr std::int64_t kFallbackLatencyNs = 450'000'000LL;  // 450ms

  if (!audio_sink_ || !GST_IS_BIN(audio_sink_)) {
    return kFallbackLatencyNs;
  }

  std::int64_t sink_latency_ns = 0;
  GstIterator* it = gst_bin_iterate_recurse(GST_BIN(audio_sink_));
  if (it) {
    GValue item = G_VALUE_INIT;
    while (gst_iterator_next(it, &item) == GST_ITERATOR_OK) {
      auto* el = static_cast<GstElement*>(g_value_get_object(&item));
      g_value_reset(&item);
      if (!el) {
        continue;
      }
      GObjectClass* klass = G_OBJECT_GET_CLASS(el);
      if (!klass || !g_object_class_find_property(klass, "latency-time")) {
        continue;
      }
      gint64 latency_us = 0;
      gint64 buffer_us = 0;
      g_object_get(el, "latency-time", &latency_us, nullptr);
      if (g_object_class_find_property(klass, "buffer-time")) {
        g_object_get(el, "buffer-time", &buffer_us, nullptr);
      }
      // latency-time is the target path delay; buffer-time is headroom.
      // Use latency + a quarter of the buffer (common practical estimate).
      const std::int64_t est_us =
          static_cast<std::int64_t>(latency_us) +
          std::max<std::int64_t>(0, static_cast<std::int64_t>(buffer_us) / 4);
      sink_latency_ns =
          std::max(sink_latency_ns, est_us * 1000);
    }
    g_value_unset(&item);
    gst_iterator_free(it);
  }

  if (sink_latency_ns <= 0) {
    return kFallbackLatencyNs;
  }
  return std::max(kBaseLatencyNs, sink_latency_ns + std::int64_t{50'000'000});
}

std::int64_t Player::duration_ns() const {
  if (!pipeline_) {
    return 0;
  }
  gint64 dur = 0;
  if (gst_element_query_duration(GST_ELEMENT(pipeline_), GST_FORMAT_TIME,
                                 &dur) &&
      dur > 0) {
    known_duration_ns_ = dur;
    return dur;
  }
  // The query fails for a moment while playbin is mid state change (pause,
  // seek, startup on a loaded machine). The track's length has not changed.
  return known_duration_ns_;
}

std::size_t purge_stale_download_buffers(const std::string& dir,
                                         const std::string& prefix) {
  namespace fs = std::filesystem;
  if (dir.empty() || prefix.empty()) {
    return 0;
  }
  // mkstemp-style name: exactly "<prefix>-" plus six letters/digits.
  const std::string lead = prefix + "-";
  auto is_buffer_name = [&lead](const std::string& name) {
    if (name.size() != lead.size() + 6 || name.compare(0, lead.size(), lead) != 0) {
      return false;
    }
    return std::all_of(name.begin() + static_cast<std::ptrdiff_t>(lead.size()),
                       name.end(), [](unsigned char c) { return std::isalnum(c); });
  };

  std::size_t removed = 0;
  std::uintmax_t bytes = 0;
  std::error_code ec;
  fs::directory_iterator it(dir, ec);
  for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
    std::error_code entry_ec;
    if (!it->is_regular_file(entry_ec) ||
        !is_buffer_name(it->path().filename().string())) {
      continue;
    }
    std::error_code size_ec;
    const auto size = it->file_size(size_ec);
    // Unlinking a file another process still has open is harmless on
    // Linux: its reader keeps the data until it closes the file.
    if (fs::remove(it->path(), entry_ec)) {
      ++removed;
      bytes += size_ec ? 0 : size;
    }
  }
  if (removed > 0) {
    util::log_info("audio", "removed stale download buffers count=" +
                                std::to_string(removed) +
                                " bytes=" + std::to_string(bytes));
  }
  return removed;
}

}  // namespace radio::audio

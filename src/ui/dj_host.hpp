#pragma once

// What the DJ window needs from the app. MainWindow implements it; the DJ
// window never sees MainWindow, so it stays a separate, optional add-on.
//
// Queue positions are play-order positions (PlayQueue::at / size). Every
// edit goes through here so the app saves the session, hands the next song
// to the transport and refreshes its own UI.

#include "audio/player.hpp"
#include "queue/play_queue.hpp"
#include "subsonic/client.hpp"
#include "subsonic/models.hpp"

#include <gtk/gtk.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace radio::ui {

class DjHost {
 public:
  virtual ~DjHost() = default;

  virtual const queue::PlayQueue& dj_queue() const = 0;
  virtual subsonic::Client& dj_client() = 0;
  virtual audio::State dj_playback_state() const = 0;
  // Audible position and length of the current song (0 when unknown).
  virtual std::int64_t dj_position_ns() const = 0;
  virtual std::int64_t dj_duration_ns() const = 0;

  // Queue edits. play_now inserts after the current song and plays it.
  virtual void dj_play_next(std::vector<subsonic::Song> songs) = 0;
  virtual void dj_append(std::vector<subsonic::Song> songs) = 0;
  virtual void dj_insert(std::size_t pos, std::vector<subsonic::Song> songs) = 0;
  virtual void dj_play_now(std::vector<subsonic::Song> songs) = 0;
  virtual bool dj_move(std::size_t from, std::size_t to) = 0;
  // False for the current song (skip it instead).
  virtual bool dj_remove(std::size_t pos) = 0;
  virtual void dj_play_at(std::size_t pos) = 0;
  virtual void dj_clear_upcoming() = 0;
  virtual void dj_shuffle_upcoming() = 0;

  virtual void dj_prev() = 0;
  virtual void dj_play_pause() = 0;
  virtual void dj_next() = 0;

  // Opens the app's equalizer over `parent` (settings shared with the app).
  virtual void dj_open_eq(GtkWindow* parent) = 0;
  // 0 = gapless, 1..12 = crossfade seconds. Saved to the app config.
  virtual int dj_crossfade_seconds() const = 0;
  virtual void dj_set_crossfade_seconds(int seconds) = 0;
};

}  // namespace radio::ui

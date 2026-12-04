#pragma once

#include "subsonic/models.hpp"

#include <optional>
#include <vector>

namespace radio::queue {

enum class RepeatMode {
  Off,
  All,
  One,
};

// Playback order is split into two vectors:
//   songs_  = the actual track list (stable indices)
//   order_  = permutation of indices into songs_ (identity, or shuffled)
// current_ indexes into order_, so shuffle can reorder without moving Song objects.
//
// Hand edits (insert/move/remove/...) take positions in play order, the order
// the user sees. They first "materialize" the play order into songs_, so the
// edited order is the order from then on; the shuffle flag is left as it is.
class PlayQueue {
 public:
  void replace(std::vector<subsonic::Song> songs, std::size_t start_index = 0);
  // Adds to the end of the play order. Never reshuffles what is queued.
  void append(std::vector<subsonic::Song> songs);
  // Inserts before play-order position `pos` (clamped to size()).
  void insert(std::size_t pos, std::vector<subsonic::Song> songs);
  // Inserts right after the current song (at upcoming_begin()).
  void play_next(std::vector<subsonic::Song> songs);
  // Moves the song at play-order `from` so it ends up at `to`. The current
  // song stays current. False if either position is out of range.
  bool move(std::size_t from, std::size_t to);
  // Removes the song at play-order `pos`. Refuses the current song.
  bool remove(std::size_t pos);
  // Drops / shuffles everything after the current song.
  void clear_upcoming();
  void shuffle_upcoming();
  // First play-order position after the current song. With no current song
  // (not started, or ended) next() starts from the top, so this is 0.
  std::size_t upcoming_begin() const;
  // Makes play-order `pos` the current song. False if out of range.
  bool jump(std::size_t pos);
  // The song in play order at `pos`, or nullptr.
  const subsonic::Song* at(std::size_t pos) const;
  // What next() would return, without moving.
  std::optional<subsonic::Song> peek_next() const;
  void restore(std::vector<subsonic::Song> songs, std::vector<std::size_t> order,
               int current, bool shuffle, RepeatMode repeat);

  void clear();
  bool empty() const { return songs_.empty(); }
  std::size_t size() const { return songs_.size(); }
  int current_index() const { return current_; }

  const subsonic::Song* current() const;
  subsonic::Song* current_mutable();
  bool update_annotations(const std::string& song_id,
                          const subsonic::Annotations& annotations);
  std::optional<subsonic::Song> next();
  std::optional<subsonic::Song> previous();

  void set_shuffle(bool enabled);
  bool shuffle() const { return shuffle_; }

  void cycle_repeat();
  void set_repeat(RepeatMode mode) { repeat_ = mode; }
  RepeatMode repeat() const { return repeat_; }

  const std::vector<subsonic::Song>& songs() const { return songs_; }
  const std::vector<std::size_t>& order() const { return order_; }

 private:
  void rebuild_order();
  void materialize();

  std::vector<subsonic::Song> songs_;
  std::vector<std::size_t> order_;
  int current_ = -1;
  bool shuffle_ = false;
  RepeatMode repeat_ = RepeatMode::Off;
  // order_ was changed by hand (insert/move/remove...): see set_shuffle().
  bool edited_ = false;
};

}  // namespace radio::queue

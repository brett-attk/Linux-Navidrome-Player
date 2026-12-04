#include "queue/play_queue.hpp"

#include <algorithm>
#include <numeric>
#include <random>

namespace radio::queue {

void PlayQueue::rebuild_order() {
  order_.resize(songs_.size());
  std::iota(order_.begin(), order_.end(), 0);  // 0,1,2,...,n-1
  if (shuffle_ && !order_.empty()) {
    std::mt19937 rng{std::random_device{}()};
    std::shuffle(order_.begin(), order_.end(), rng);
  }
}

void PlayQueue::replace(std::vector<subsonic::Song> songs,
                        std::size_t start_index) {
  songs_ = std::move(songs);
  edited_ = false;
  rebuild_order();
  if (songs_.empty()) {
    current_ = -1;
    return;
  }
  start_index = std::min(start_index, songs_.size() - 1);
  if (shuffle_) {
    // Keep the clicked/selected track first in the shuffled order.
    auto it = std::find(order_.begin(), order_.end(), start_index);
    if (it != order_.end()) {
      std::iter_swap(order_.begin(), it);
    }
    current_ = 0;
  } else {
    current_ = static_cast<int>(start_index);
  }
}

void PlayQueue::append(std::vector<subsonic::Song> songs) {
  if (songs.empty()) {
    return;
  }
  const bool was_empty = songs_.empty();
  for (auto& song : songs) {
    order_.push_back(songs_.size());
    songs_.push_back(std::move(song));
  }
  if (was_empty) {
    current_ = 0;
  }
}

void PlayQueue::materialize() {
  bool identity = true;
  for (std::size_t i = 0; i < order_.size(); ++i) {
    if (order_[i] != i) {
      identity = false;
      break;
    }
  }
  if (identity) {
    return;
  }
  std::vector<subsonic::Song> ordered;
  ordered.reserve(songs_.size());
  for (const auto idx : order_) {
    ordered.push_back(std::move(songs_[idx]));
  }
  songs_ = std::move(ordered);
  std::iota(order_.begin(), order_.end(), 0);
}

std::size_t PlayQueue::upcoming_begin() const {
  return current_ >= 0 ? static_cast<std::size_t>(current_) + 1 : 0;
}

bool PlayQueue::jump(std::size_t pos) {
  if (pos >= order_.size()) {
    return false;
  }
  current_ = static_cast<int>(pos);
  return true;
}

const subsonic::Song* PlayQueue::at(std::size_t pos) const {
  if (pos >= order_.size()) {
    return nullptr;
  }
  return &songs_[order_[pos]];
}

// Hand edits work on order_ (play-order positions -> indices into songs_),
// so they shift integers, never Song objects: a move in a queue of thousands
// costs microseconds. songs_ only takes the visible order (materialize())
// when shuffle is toggled, which is the one place its order matters.

void PlayQueue::insert(std::size_t pos, std::vector<subsonic::Song> songs) {
  if (songs.empty()) {
    return;
  }
  pos = std::min(pos, order_.size());
  const std::size_t n = songs.size();
  const std::size_t first = songs_.size();
  songs_.insert(songs_.end(), std::make_move_iterator(songs.begin()),
                std::make_move_iterator(songs.end()));
  std::vector<std::size_t> idx(n);
  std::iota(idx.begin(), idx.end(), first);
  order_.insert(order_.begin() + static_cast<std::ptrdiff_t>(pos), idx.begin(), idx.end());
  if (current_ >= 0 && pos <= static_cast<std::size_t>(current_)) {
    current_ += static_cast<int>(n);
  }
  edited_ = true;
}

void PlayQueue::play_next(std::vector<subsonic::Song> songs) {
  insert(upcoming_begin(), std::move(songs));
}

bool PlayQueue::move(std::size_t from, std::size_t to) {
  if (from >= order_.size() || to >= order_.size()) {
    return false;
  }
  if (from == to) {
    return true;
  }
  const auto base = order_.begin();
  if (from < to) {
    std::rotate(base + static_cast<std::ptrdiff_t>(from),
                base + static_cast<std::ptrdiff_t>(from + 1),
                base + static_cast<std::ptrdiff_t>(to + 1));
  } else {
    std::rotate(base + static_cast<std::ptrdiff_t>(to),
                base + static_cast<std::ptrdiff_t>(from),
                base + static_cast<std::ptrdiff_t>(from + 1));
  }
  if (current_ >= 0) {
    const auto cur = static_cast<std::size_t>(current_);
    if (from == cur) {
      current_ = static_cast<int>(to);
    } else if (from < cur && to >= cur) {
      --current_;
    } else if (from > cur && to <= cur) {
      ++current_;
    }
  }
  edited_ = true;
  return true;
}

bool PlayQueue::remove(std::size_t pos) {
  if (pos >= order_.size() ||
      (current_ >= 0 && pos == static_cast<std::size_t>(current_))) {
    return false;
  }
  const std::size_t idx = order_[pos];
  order_.erase(order_.begin() + static_cast<std::ptrdiff_t>(pos));
  songs_.erase(songs_.begin() + static_cast<std::ptrdiff_t>(idx));
  for (auto& i : order_) {
    if (i > idx) {
      --i;
    }
  }
  if (current_ >= 0 && pos < static_cast<std::size_t>(current_)) {
    --current_;
  }
  edited_ = true;
  return true;
}

void PlayQueue::clear_upcoming() {
  const std::size_t begin = upcoming_begin();
  if (begin >= order_.size()) {
    return;
  }
  std::vector<bool> drop(songs_.size(), false);
  for (std::size_t p = begin; p < order_.size(); ++p) {
    drop[order_[p]] = true;
  }
  // New index of every kept song.
  std::vector<std::size_t> remap(songs_.size(), 0);
  std::vector<subsonic::Song> kept;
  kept.reserve(begin);
  for (std::size_t i = 0; i < songs_.size(); ++i) {
    if (!drop[i]) {
      remap[i] = kept.size();
      kept.push_back(std::move(songs_[i]));
    }
  }
  songs_ = std::move(kept);
  order_.resize(begin);
  for (auto& i : order_) {
    i = remap[i];
  }
  edited_ = true;
}

void PlayQueue::shuffle_upcoming() {
  const std::size_t begin = upcoming_begin();
  if (begin + 1 >= order_.size()) {
    return;  // zero or one upcoming song: nothing to shuffle
  }
  std::mt19937 rng{std::random_device{}()};
  std::shuffle(order_.begin() + static_cast<std::ptrdiff_t>(begin), order_.end(), rng);
  edited_ = true;
}

std::optional<subsonic::Song> PlayQueue::peek_next() const {
  if (songs_.empty()) {
    return std::nullopt;
  }
  if (repeat_ == RepeatMode::One && current_ >= 0) {
    return *current();
  }
  if (current_ + 1 < static_cast<int>(order_.size())) {
    return songs_[order_[static_cast<std::size_t>(current_ + 1)]];
  }
  if (repeat_ == RepeatMode::All) {
    return songs_[order_[0]];
  }
  return std::nullopt;
}

void PlayQueue::clear() {
  songs_.clear();
  order_.clear();
  edited_ = false;
  current_ = -1;
}

void PlayQueue::restore(std::vector<subsonic::Song> songs,
                        std::vector<std::size_t> order, int current,
                        bool shuffle, RepeatMode repeat) {
  songs_ = std::move(songs);
  shuffle_ = shuffle;
  repeat_ = repeat;
  if (songs_.empty()) {
    order_.clear();
    current_ = -1;
    return;
  }

  if (order.size() == songs_.size()) {
    bool valid = true;
    std::vector<bool> seen(songs_.size(), false);
    for (const auto idx : order) {
      if (idx >= songs_.size() || seen[idx]) {
        valid = false;
        break;
      }
      seen[idx] = true;
    }
    order_ = valid ? std::move(order) : std::vector<std::size_t>{};
  }
  if (order_.empty()) {
    rebuild_order();
  }
  // Not shuffled but not in list order: the session was arranged by hand.
  edited_ = false;
  if (!shuffle_) {
    for (std::size_t i = 0; i < order_.size(); ++i) {
      if (order_[i] != i) {
        edited_ = true;
        break;
      }
    }
  }
  if (current < 0 || current >= static_cast<int>(order_.size())) {
    current_ = 0;
  } else {
    current_ = current;
  }
}

const subsonic::Song* PlayQueue::current() const {
  if (current_ < 0 || current_ >= static_cast<int>(order_.size())) {
    return nullptr;
  }
  return &songs_[order_[static_cast<std::size_t>(current_)]];
}

subsonic::Song* PlayQueue::current_mutable() {
  if (current_ < 0 || current_ >= static_cast<int>(order_.size())) {
    return nullptr;
  }
  return &songs_[order_[static_cast<std::size_t>(current_)]];
}

bool PlayQueue::update_annotations(const std::string& song_id,
                                   const subsonic::Annotations& annotations) {
  bool updated = false;
  for (auto& song : songs_) {
    if (song.id == song_id) {
      song.annotations = annotations;
      updated = true;
    }
  }
  return updated;
}

std::optional<subsonic::Song> PlayQueue::next() {
  if (songs_.empty()) {
    return std::nullopt;  // empty optional = "no next track"
  }
  if (repeat_ == RepeatMode::One && current_ >= 0) {
    return *current();  // stay on the same song
  }

  if (current_ + 1 < static_cast<int>(order_.size())) {
    ++current_;
    return *current();
  }

  if (repeat_ == RepeatMode::All) {
    current_ = 0;  // wrap to start of order_
    return *current();
  }

  current_ = -1;
  return std::nullopt;
}

std::optional<subsonic::Song> PlayQueue::previous() {
  if (songs_.empty()) {
    return std::nullopt;
  }
  if (current_ > 0) {
    --current_;
  } else if (repeat_ == RepeatMode::All) {
    current_ = static_cast<int>(order_.size()) - 1;
  }
  if (current_ < 0) {
    return std::nullopt;
  }
  return *current();
}

void PlayQueue::set_shuffle(bool enabled) {
  if (shuffle_ == enabled) {
    return;
  }
  if (edited_) {
    // Arranged by hand: that arrangement is the order to shuffle from, and
    // the order to come back to when shuffle is turned off.
    materialize();
    edited_ = false;
  }
  // Follow the current song by its index in songs_ (ids can repeat).
  const bool has_current =
      current_ >= 0 && current_ < static_cast<int>(order_.size());
  const std::size_t cur_idx =
      has_current ? order_[static_cast<std::size_t>(current_)] : 0;
  shuffle_ = enabled;
  rebuild_order();
  if (has_current) {
    for (std::size_t i = 0; i < order_.size(); ++i) {
      if (order_[i] == cur_idx) {
        current_ = static_cast<int>(i);
        return;
      }
    }
  }
}

void PlayQueue::cycle_repeat() {
  switch (repeat_) {
    case RepeatMode::Off:
      repeat_ = RepeatMode::All;
      break;
    case RepeatMode::All:
      repeat_ = RepeatMode::One;
      break;
    case RepeatMode::One:
      repeat_ = RepeatMode::Off;
      break;
  }
}

}  // namespace radio::queue

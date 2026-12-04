#include "minitest.hpp"
#include "test_helpers.hpp"

#include "queue/play_queue.hpp"

#include <algorithm>
#include <string>

using radio::queue::PlayQueue;
using radio::queue::RepeatMode;

TEST(PlayQueue, replace_and_current) {
  PlayQueue q;
  q.replace({make_song("a"), make_song("b"), make_song("c")}, 1);
  CHECK_FALSE(q.empty());
  CHECK_EQ(q.size(), 3u);
  CHECK(q.current() != nullptr);
  CHECK_EQ(q.current()->id, std::string("b"));
  CHECK_EQ(q.current_index(), 1);
}

TEST(PlayQueue, next_and_previous_linear) {
  PlayQueue q;
  q.replace({make_song("a"), make_song("b"), make_song("c")}, 0);
  auto n = q.next();
  CHECK(n.has_value());
  CHECK_EQ(n->id, std::string("b"));
  n = q.next();
  CHECK_EQ(n->id, std::string("c"));

  // Still on the last track — previous should step back.
  auto p = q.previous();
  CHECK(p.has_value());
  CHECK_EQ(p->id, std::string("b"));

  // Advance to end again; with Repeat Off, next clears current.
  CHECK(q.next().has_value());
  CHECK_FALSE(q.next().has_value());
  CHECK(q.current() == nullptr);
}

TEST(PlayQueue, repeat_all_wraps) {
  PlayQueue q;
  q.replace({make_song("a"), make_song("b")}, 1);
  q.set_repeat(RepeatMode::All);
  auto n = q.next();
  CHECK(n.has_value());
  CHECK_EQ(n->id, std::string("a"));
}

TEST(PlayQueue, repeat_one_stays) {
  PlayQueue q;
  q.replace({make_song("a"), make_song("b")}, 0);
  q.set_repeat(RepeatMode::One);
  auto n = q.next();
  CHECK(n.has_value());
  CHECK_EQ(n->id, std::string("a"));
  CHECK_EQ(q.current_index(), 0);
}

TEST(PlayQueue, cycle_repeat) {
  PlayQueue q;
  CHECK(q.repeat() == RepeatMode::Off);
  q.cycle_repeat();
  CHECK(q.repeat() == RepeatMode::All);
  q.cycle_repeat();
  CHECK(q.repeat() == RepeatMode::One);
  q.cycle_repeat();
  CHECK(q.repeat() == RepeatMode::Off);
}

TEST(PlayQueue, shuffle_keeps_current_song) {
  PlayQueue q;
  q.replace({make_song("a"), make_song("b"), make_song("c"), make_song("d")},
            2);
  const std::string before = q.current()->id;
  q.set_shuffle(true);
  CHECK_TRUE(q.shuffle());
  CHECK_EQ(q.current()->id, before);
  q.set_shuffle(false);
  CHECK_FALSE(q.shuffle());
  CHECK_EQ(q.current()->id, before);
}

TEST(PlayQueue, shuffle_replace_starts_with_selected) {
  PlayQueue q;
  q.set_shuffle(true);
  q.replace({make_song("a"), make_song("b"), make_song("c")}, 2);
  CHECK_EQ(q.current()->id, std::string("c"));
  CHECK_EQ(q.current_index(), 0);
}

TEST(PlayQueue, append_and_clear) {
  PlayQueue q;
  q.append({make_song("a")});
  CHECK_EQ(q.current()->id, std::string("a"));
  q.append({make_song("b")});
  CHECK_EQ(q.size(), 2u);
  q.clear();
  CHECK_TRUE(q.empty());
  CHECK(q.current() == nullptr);
}

TEST(PlayQueue, restore_valid_order) {
  PlayQueue q;
  q.restore({make_song("a"), make_song("b"), make_song("c")}, {2, 0, 1}, 1,
            true, RepeatMode::All);
  CHECK_TRUE(q.shuffle());
  CHECK(q.repeat() == RepeatMode::All);
  CHECK_EQ(q.current()->id, std::string("a"));
  CHECK_EQ(q.order()[0], 2u);
}

TEST(PlayQueue, restore_invalid_order_rebuilds) {
  PlayQueue q;
  q.restore({make_song("a"), make_song("b")}, {0, 0}, 0, false, RepeatMode::Off);
  CHECK_EQ(q.order().size(), 2u);
  CHECK_EQ(q.order()[0], 0u);
  CHECK_EQ(q.order()[1], 1u);
}

TEST(PlayQueue, update_annotations) {
  PlayQueue q;
  q.replace({make_song("a"), make_song("b")}, 0);
  radio::subsonic::Annotations ann;
  ann.starred = true;
  ann.user_rating = 4;
  CHECK_TRUE(q.update_annotations("b", ann));
  CHECK_FALSE(q.update_annotations("missing", ann));
  q.replace({make_song("a"), make_song("b")}, 1);
  // after replace annotations reset; set again on current path
  q.update_annotations("b", ann);
  CHECK_TRUE(q.current()->annotations.starred);
  CHECK_EQ(q.current()->annotations.user_rating, 4);
}

namespace {

// Song ids in play order, e.g. "abc".
std::string play_order(const PlayQueue& q) {
  std::string out;
  for (std::size_t i = 0; i < q.size(); ++i) {
    out += q.at(i)->id;
  }
  return out;
}

PlayQueue abcde(int current) {
  PlayQueue q;
  q.replace({make_song("a"), make_song("b"), make_song("c"), make_song("d"),
             make_song("e")},
            static_cast<std::size_t>(current));
  return q;
}

}  // namespace

TEST(PlayQueue, append_keeps_shuffled_order_and_current) {
  PlayQueue q;
  q.set_shuffle(true);
  q.replace({make_song("a"), make_song("b"), make_song("c"), make_song("d")}, 2);
  const std::string before = play_order(q);
  const std::string current = q.current()->id;
  q.append({make_song("x"), make_song("y")});
  CHECK_EQ(play_order(q), before + "xy");
  CHECK_EQ(q.current()->id, current);
  CHECK_EQ(q.current_index(), 0);
}

TEST(PlayQueue, insert_before_and_after_current) {
  auto q = abcde(2);  // current c
  q.insert(1, {make_song("x")});
  CHECK_EQ(play_order(q), std::string("axbcde"));
  CHECK_EQ(q.current()->id, std::string("c"));
  q.insert(99, {make_song("y")});  // clamped to the end
  CHECK_EQ(play_order(q), std::string("axbcdey"));
  q.insert(4, {});  // nothing to insert
  CHECK_EQ(q.size(), 7u);
  CHECK_EQ(q.current()->id, std::string("c"));
}

TEST(PlayQueue, play_next_goes_right_after_current) {
  auto q = abcde(1);  // current b
  q.play_next({make_song("x"), make_song("y")});
  CHECK_EQ(play_order(q), std::string("abxycde"));
  CHECK_EQ(q.next()->id, std::string("x"));
  CHECK_EQ(q.next()->id, std::string("y"));
  CHECK_EQ(q.next()->id, std::string("c"));
}

TEST(PlayQueue, edits_follow_the_shuffled_play_order) {
  PlayQueue q;
  q.set_shuffle(true);
  q.replace({make_song("a"), make_song("b"), make_song("c"), make_song("d")}, 0);
  const std::string shuffled = play_order(q);
  q.play_next({make_song("x")});
  // x lands right after the current song in the order the user sees.
  CHECK_EQ(play_order(q), shuffled.substr(0, 1) + "x" + shuffled.substr(1));
  CHECK_TRUE(q.shuffle());
  CHECK_EQ(q.next()->id, std::string("x"));
}

TEST(PlayQueue, move_keeps_current_song_current) {
  auto q = abcde(2);  // current c
  CHECK_TRUE(q.move(4, 3));  // e before d
  CHECK_EQ(play_order(q), std::string("abced"));
  CHECK_EQ(q.current()->id, std::string("c"));
  CHECK_TRUE(q.move(0, 4));  // a from before current to the end
  CHECK_EQ(play_order(q), std::string("bceda"));
  CHECK_EQ(q.current()->id, std::string("c"));
  CHECK_EQ(q.current_index(), 1);
  CHECK_TRUE(q.move(4, 0));  // a back to the front, past current
  CHECK_EQ(play_order(q), std::string("abced"));
  CHECK_EQ(q.current_index(), 2);
  CHECK_TRUE(q.move(2, 4));  // the current song itself
  CHECK_EQ(play_order(q), std::string("abedc"));
  CHECK_EQ(q.current()->id, std::string("c"));
  CHECK_EQ(q.current_index(), 4);
  CHECK_TRUE(q.move(1, 1));
  CHECK_FALSE(q.move(5, 0));
  CHECK_FALSE(q.move(0, 5));
  CHECK_EQ(play_order(q), std::string("abedc"));
}

TEST(PlayQueue, remove_refuses_current_and_keeps_it_current) {
  auto q = abcde(2);  // current c
  CHECK_FALSE(q.remove(2));
  CHECK_FALSE(q.remove(5));
  CHECK_TRUE(q.remove(0));
  CHECK_EQ(play_order(q), std::string("bcde"));
  CHECK_EQ(q.current()->id, std::string("c"));
  CHECK_TRUE(q.remove(3));
  CHECK_EQ(play_order(q), std::string("bcd"));
  CHECK_EQ(q.next()->id, std::string("d"));
}

TEST(PlayQueue, clear_and_shuffle_upcoming_leave_history_alone) {
  auto q = abcde(1);  // current b
  q.shuffle_upcoming();
  const std::string order = play_order(q);
  CHECK_EQ(order.substr(0, 2), std::string("ab"));
  std::string rest = order.substr(2);
  std::sort(rest.begin(), rest.end());
  CHECK_EQ(rest, std::string("cde"));
  CHECK_EQ(q.current()->id, std::string("b"));
  q.clear_upcoming();
  CHECK_EQ(play_order(q), std::string("ab"));
  CHECK_EQ(q.current()->id, std::string("b"));
  CHECK_FALSE(q.peek_next().has_value());
  q.clear_upcoming();  // nothing left: no-op
  q.shuffle_upcoming();
  CHECK_EQ(play_order(q), std::string("ab"));
}

TEST(PlayQueue, upcoming_begin_and_at) {
  PlayQueue empty;
  CHECK_EQ(empty.upcoming_begin(), 0u);
  CHECK(empty.at(0) == nullptr);
  CHECK_FALSE(empty.peek_next().has_value());
  CHECK_FALSE(empty.remove(0));
  CHECK_FALSE(empty.move(0, 0));
  empty.play_next({make_song("a")});  // into an empty queue: nothing current
  CHECK_EQ(empty.size(), 1u);
  CHECK(empty.current() == nullptr);
  CHECK_EQ(empty.peek_next()->id, std::string("a"));
  auto q = abcde(3);
  CHECK_EQ(q.upcoming_begin(), 4u);
  CHECK_EQ(q.at(4)->id, std::string("e"));
  CHECK(q.at(5) == nullptr);
}

TEST(PlayQueue, peek_next_matches_next_for_each_repeat_mode) {
  for (const auto mode : {RepeatMode::Off, RepeatMode::All, RepeatMode::One}) {
    PlayQueue q;
    q.replace({make_song("a"), make_song("b"), make_song("c")}, 0);
    q.set_repeat(mode);
    for (int step = 0; step < 5; ++step) {
      const auto peeked = q.peek_next();
      const auto next = q.next();
      CHECK_EQ(peeked.has_value(), next.has_value());
      if (peeked && next) {
        CHECK_EQ(peeked->id, next->id);
      }
      if (!next) {
        break;
      }
    }
  }
}

TEST(PlayQueue, edited_queue_saves_and_restores) {
  auto q = abcde(2);
  q.move(4, 0);
  q.remove(1);
  q.play_next({make_song("x")});
  PlayQueue restored;
  restored.restore(q.songs(), q.order(), q.current_index(), q.shuffle(),
                   q.repeat());
  CHECK_EQ(play_order(restored), play_order(q));
  CHECK_EQ(restored.current()->id, q.current()->id);
}

TEST(PlayQueue, jump_sets_current_in_play_order) {
  auto q = abcde(0);
  CHECK_TRUE(q.jump(3));
  CHECK_EQ(q.current()->id, std::string("d"));
  CHECK_EQ(q.peek_next()->id, std::string("e"));
  CHECK_FALSE(q.jump(5));
  CHECK_EQ(q.current()->id, std::string("d"));
}

TEST(PlayQueue, edits_on_a_shuffled_queue_keep_play_order_and_current) {
  PlayQueue q;
  q.set_shuffle(true);
  q.replace({make_song("a"), make_song("b"), make_song("c"), make_song("d"),
             make_song("e")},
            0);
  const std::string before = play_order(q);
  const std::string cur = q.current()->id;
  // Move the last song up front of what's next, remove the one after it.
  q.move(4, 1);
  std::string expect = before;
  expect.insert(1, 1, expect[4]);
  expect.erase(5, 1);
  CHECK_EQ(play_order(q), expect);
  CHECK_TRUE(q.remove(2));
  expect.erase(2, 1);
  CHECK_EQ(play_order(q), expect);
  CHECK_EQ(q.current()->id, cur);
  q.insert(1, {make_song("x")});
  expect.insert(1, "x");
  CHECK_EQ(play_order(q), expect);
  q.clear_upcoming();
  CHECK_EQ(play_order(q), cur);
  CHECK_EQ(q.songs().size(), 1u);
  CHECK_EQ(q.order().size(), 1u);
  CHECK_EQ(q.order()[0], 0u);
}

TEST(PlayQueue, shuffle_toggle_after_hand_edits_keeps_the_arrangement) {
  auto q = abcde(1);  // current b
  q.move(4, 2);       // a b e c d
  q.insert(0, {make_song("x")});  // x a b e c d
  CHECK_EQ(play_order(q), std::string("xabecd"));
  q.set_shuffle(true);
  CHECK_EQ(q.current()->id, std::string("b"));
  q.set_shuffle(false);
  // Back to the hand-made order, still on b.
  CHECK_EQ(play_order(q), std::string("xabecd"));
  CHECK_EQ(q.current()->id, std::string("b"));
  CHECK_EQ(q.current_index(), 2);
}

TEST(PlayQueue, duplicate_songs_are_tracked_by_position) {
  PlayQueue q;
  q.replace({make_song("a"), make_song("b")}, 0);
  q.append({make_song("a")});          // a b a
  q.move(2, 1);                         // a a b
  CHECK_EQ(play_order(q), std::string("aab"));
  CHECK_EQ(q.current_index(), 0);
  q.set_shuffle(true);
  q.set_shuffle(false);
  CHECK_EQ(play_order(q), std::string("aab"));
  CHECK_EQ(q.current_index(), 0);  // the first a, not the copy
  CHECK_TRUE(q.remove(1));
  CHECK_EQ(play_order(q), std::string("ab"));
}

TEST(PlayQueue, restore_of_a_hand_arranged_session_keeps_it_on_unshuffle) {
  auto q = abcde(0);
  q.move(4, 1);  // a e b c d
  PlayQueue r;
  r.restore(q.songs(), q.order(), q.current_index(), false, RepeatMode::Off);
  CHECK_EQ(play_order(r), std::string("aebcd"));
  r.set_shuffle(true);
  r.set_shuffle(false);
  CHECK_EQ(play_order(r), std::string("aebcd"));
}

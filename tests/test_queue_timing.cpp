#include "minitest.hpp"

#include "queue/queue_timing.hpp"

using radio::queue::compute_timeline;
using radio::queue::crossfade_overlap_ns;

namespace {
constexpr std::int64_t kS = 1'000'000'000LL;
}

TEST(QueueTiming, back_to_back_when_gapless) {
  const auto t = compute_timeline(30 * kS, 200 * kS, {100, 60}, 0);
  CHECK_EQ(t.start_offsets_ns.size(), 2u);
  CHECK_EQ(t.start_offsets_ns[0], 30 * kS);
  CHECK_EQ(t.start_offsets_ns[1], 130 * kS);
  CHECK_EQ(t.total_ns, 190 * kS);
}

TEST(QueueTiming, crossfade_starts_each_song_early) {
  const auto t = compute_timeline(30 * kS, 200 * kS, {100, 60}, 5);
  CHECK_EQ(t.start_offsets_ns[0], 25 * kS);
  CHECK_EQ(t.start_offsets_ns[1], 120 * kS);
  CHECK_EQ(t.total_ns, 180 * kS);
}

TEST(QueueTiming, short_songs_do_not_crossfade) {
  // An 8 s song is not longer than twice a 5 s fade, so the next song waits.
  CHECK_EQ(crossfade_overlap_ns(8 * kS, 5), 0);
  CHECK_EQ(crossfade_overlap_ns(11 * kS, 5), 5 * kS);
  CHECK_EQ(crossfade_overlap_ns(100 * kS, 0), 0);
  const auto t = compute_timeline(3 * kS, 200 * kS, {8, 50}, 5);
  CHECK_EQ(t.start_offsets_ns[0], 0);    // fade cannot start in the past
  CHECK_EQ(t.start_offsets_ns[1], 8 * kS);
  CHECK_EQ(t.total_ns, 58 * kS);
}

TEST(QueueTiming, nothing_upcoming_or_stopped) {
  const auto only_current = compute_timeline(42 * kS, 100 * kS, {}, 3);
  CHECK_TRUE(only_current.start_offsets_ns.empty());
  CHECK_EQ(only_current.total_ns, 42 * kS);
  const auto stopped = compute_timeline(-5, 0, {10, -3}, 0);
  CHECK_EQ(stopped.start_offsets_ns[0], 0);
  CHECK_EQ(stopped.start_offsets_ns[1], 10 * kS);
  CHECK_EQ(stopped.total_ns, 10 * kS);  // a bad negative duration counts as 0
}

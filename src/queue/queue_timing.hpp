#pragma once

// When each upcoming song starts and when the queue runs out, for the DJ
// window's timing labels. Pure arithmetic so it is easy to test.

#include <algorithm>
#include <cstdint>
#include <vector>

namespace radio::queue {

inline constexpr std::int64_t kTimingSecondNs = 1'000'000'000LL;

struct Timeline {
  // Offset from now at which each upcoming song starts, in queue order.
  std::vector<std::int64_t> start_offsets_ns;
  // Offset from now at which the last song (or the current one) ends.
  std::int64_t total_ns = 0;
};

// A crossfade only happens when the outgoing song is longer than twice the
// fade (Transport applies the same rule), and it starts the next song that
// many seconds early. crossfade_s <= 0 means gapless: back to back.
inline std::int64_t crossfade_overlap_ns(std::int64_t outgoing_duration_ns,
                                         int crossfade_s) {
  if (crossfade_s <= 0) {
    return 0;
  }
  const std::int64_t fade = crossfade_s * kTimingSecondNs;
  return outgoing_duration_ns > 2 * fade ? fade : 0;
}

// current_remaining_ns: what is left of the playing song (0 when stopped).
// current_duration_ns: its full length, for the crossfade rule.
// upcoming_s: durations of the songs after it, in seconds (Song::duration).
inline Timeline compute_timeline(std::int64_t current_remaining_ns,
                                 std::int64_t current_duration_ns,
                                 const std::vector<int>& upcoming_s,
                                 int crossfade_s) {
  Timeline out;
  out.start_offsets_ns.reserve(upcoming_s.size());
  std::int64_t end = std::max<std::int64_t>(0, current_remaining_ns);
  std::int64_t prev_duration = current_duration_ns;
  for (const int seconds : upcoming_s) {
    const std::int64_t duration =
        std::max<std::int64_t>(0, static_cast<std::int64_t>(seconds) * kTimingSecondNs);
    const std::int64_t start =
        std::max<std::int64_t>(0, end - crossfade_overlap_ns(prev_duration, crossfade_s));
    out.start_offsets_ns.push_back(start);
    end = start + duration;
    prev_duration = duration;
  }
  out.total_ns = end;
  return out;
}

}  // namespace radio::queue

#pragma once

// Small album covers for rows of virtualized lists (GtkListView).
//
// List rows are recycled while scrolling, and a long list can ask for many
// covers at once, so this differs from CoverLoader in three ways:
//  - disk reads and image decoding run on worker threads; the main thread
//    only sets finished textures (memory-cache hits are set at once);
//  - each image remembers the cover it last asked for, and a cover that
//    arrives late is only shown if the row still wants it;
//  - each cover is requested once however many rows show it, and at most
//    `max_in_flight` requests run at a time, newest rows first. Requests for
//    rows that scrolled away before their turn are dropped.
// Covers share CoverLoader's memory cache and the on-disk cover cache.

#include "subsonic/client.hpp"

#include <gtk/gtk.h>

#include <cstddef>
#include <memory>
#include <string>

namespace radio::ui {

class RowCovers {
 public:
  // Same request size as the main window's tiles, so disk-cache files are
  // shared with them.
  static constexpr int kRequestSize = 120;

  RowCovers(subsonic::Client& client, int display_px, std::size_t max_in_flight = 4);
  ~RowCovers();
  RowCovers(const RowCovers&) = delete;
  RowCovers& operator=(const RowCovers&) = delete;

  // Shows `cover_id` on `image`, with `placeholder_icon` until it loads (or
  // for good when cover_id is empty or has no image).
  void show(GtkImage* image, const std::string& cover_id, const char* placeholder_icon);

  // For tests and logs.
  std::size_t loads_started() const;
  std::size_t in_flight() const;

  struct Shared;  // state shared with pending callbacks

 private:
  std::shared_ptr<Shared> s_;
};

}  // namespace radio::ui

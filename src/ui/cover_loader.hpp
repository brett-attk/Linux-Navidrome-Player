#pragma once

#include "subsonic/client.hpp"

#include <gtk/gtk.h>

#include <string>
#include <vector>

namespace radio::ui {

class CoverLoader {
 public:
  // Apply cover immediately from memory or disk cache. Returns true if set.
  static bool apply_cached(GtkImage* image, const std::string& cover_id,
                           int request_size, int display_px);

  // Cache-miss path: keep placeholder, fetch via client, then update image.
  static void load_async(GtkImage* image, subsonic::Client& client,
                         const std::string& cover_id, int request_size,
                         int display_px);

  // Convenience: sync cache first, otherwise async fetch.
  static void load(GtkImage* image, subsonic::Client& client,
                   const std::string& cover_id, int request_size,
                   int display_px);

  // Shows an icon and cancels any cover still loading into `image`.
  static void show_placeholder(GtkImage* image, const char* icon_name);

  // Building blocks for loaders that decode off the main thread
  // (ui/row_covers.hpp). memory_texture/remember use the shared in-memory
  // LRU (thread-safe); decode is safe on any thread. Returned textures are
  // owned by the caller (g_object_unref); nullptr on a miss or bad image.
  static GdkTexture* memory_texture(const std::string& cover_id, int display_px);
  static void remember(const std::string& cover_id, int display_px, GdkTexture* texture);
  static GdkTexture* decode(const std::vector<unsigned char>& bytes, int display_px);
};

}  // namespace radio::ui

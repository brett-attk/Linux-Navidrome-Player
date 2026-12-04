#include "ui/row_covers.hpp"

#include "cache/cover_cache.hpp"
#include "ui/cover_loader.hpp"
#include "util/log.hpp"

#include <gio/gio.h>

#include <deque>
#include <unordered_map>
#include <utility>
#include <vector>

namespace radio::ui {
namespace {

constexpr const char* kWantedKey = "row-cover-id";

std::string wanted(GtkImage* image) {
  const auto* id = static_cast<const char*>(g_object_get_data(G_OBJECT(image), kWantedKey));
  return id ? id : "";
}

}  // namespace

struct RowCovers::Shared {
  subsonic::Client& client;
  int display_px;
  std::size_t max_in_flight;
  bool alive = true;
  std::size_t in_flight = 0;
  std::size_t started = 0;
  std::deque<std::string> queue;  // cover ids not started yet; newest at the back
  // Images waiting for a cover (each holds a ref until the cover is done).
  std::unordered_map<std::string, std::vector<GtkImage*>> waiting;

  Shared(subsonic::Client& c, int px, std::size_t max) : client(c), display_px(px), max_in_flight(max) {}

  bool still_wanted(const std::string& id) {
    auto it = waiting.find(id);
    if (it == waiting.end()) {
      return false;
    }
    for (GtkImage* image : it->second) {
      if (wanted(image) == id) {
        return true;
      }
    }
    return false;
  }

  void release(const std::string& id) {
    auto it = waiting.find(id);
    if (it == waiting.end()) {
      return;
    }
    for (GtkImage* image : it->second) {
      g_object_unref(image);
    }
    waiting.erase(it);
  }

  void release_all() {
    for (auto& [_, images] : waiting) {
      for (GtkImage* image : images) {
        g_object_unref(image);
      }
    }
    waiting.clear();
    queue.clear();
  }
};

namespace {

struct Job {
  std::shared_ptr<RowCovers::Shared> s;
  std::string id;
  int display_px = 0;
  bool from_network = false;
  std::vector<unsigned char> bytes;  // network reply to cache and decode
  GdkTexture* result = nullptr;
};

void pump(const std::shared_ptr<RowCovers::Shared>& s);
void start_worker(Job* job);

void finish(const std::shared_ptr<RowCovers::Shared>& s, const std::string& id,
            GdkTexture* texture) {
  if (s->in_flight > 0) {
    --s->in_flight;
  }
  if (texture) {
    CoverLoader::remember(id, s->display_px, texture);
    auto it = s->waiting.find(id);
    if (it != s->waiting.end()) {
      for (GtkImage* image : it->second) {
        // The row may have been recycled for another song meanwhile.
        if (wanted(image) == id) {
          gtk_image_set_from_paintable(image, GDK_PAINTABLE(texture));
        }
      }
    }
    g_object_unref(texture);
  }
  s->release(id);
  pump(s);
}

void worker(GTask* task, gpointer, gpointer data, GCancellable*) {
  auto* job = static_cast<Job*>(data);
  try {
    if (job->from_network) {
      cache::CoverCache::put(job->id, RowCovers::kRequestSize, job->bytes);
      job->result = CoverLoader::decode(job->bytes, job->display_px);
    } else if (auto bytes = cache::CoverCache::get(job->id, RowCovers::kRequestSize)) {
      job->result = CoverLoader::decode(*bytes, job->display_px);
    }
  } catch (...) {
    job->result = nullptr;
  }
  g_task_return_boolean(task, TRUE);
}

void worker_done(GObject*, GAsyncResult*, gpointer data) {
  auto* job = static_cast<Job*>(data);
  auto s = job->s;
  const std::string id = job->id;
  GdkTexture* texture = job->result;
  const bool from_network = job->from_network;
  delete job;
  if (!s->alive) {
    if (texture) {
      g_object_unref(texture);
    }
    return;
  }
  if (texture || from_network) {
    finish(s, id, texture);
    return;
  }
  // Not cached on disk: fetch it (async HTTP), then decode on a worker.
  if (!s->still_wanted(id)) {
    finish(s, id, nullptr);
    return;
  }
  s->client.get_cover_art(
      id, RowCovers::kRequestSize,
      [s, id](std::vector<unsigned char> bytes, std::optional<subsonic::ClientError> err) {
        if (!s->alive) {
          return;
        }
        if (err || bytes.empty()) {
          finish(s, id, nullptr);
          return;
        }
        start_worker(new Job{s, id, s->display_px, true, std::move(bytes), nullptr});
      });
}

void start_worker(Job* job) {
  GTask* task = g_task_new(nullptr, nullptr, worker_done, job);
  g_task_set_task_data(task, job, nullptr);  // freed in worker_done
  g_task_run_in_thread(task, worker);
  g_object_unref(task);
}

void pump(const std::shared_ptr<RowCovers::Shared>& s) {
  while (s->alive && s->in_flight < s->max_in_flight && !s->queue.empty()) {
    // Newest first: the rows on screen now were bound last.
    std::string id = std::move(s->queue.back());
    s->queue.pop_back();
    if (!s->still_wanted(id)) {
      s->release(id);  // scrolled away before its turn
      continue;
    }
    ++s->in_flight;
    ++s->started;
    start_worker(new Job{s, id, s->display_px, false, {}, nullptr});
  }
}

}  // namespace

RowCovers::RowCovers(subsonic::Client& client, int display_px, std::size_t max_in_flight)
    : s_(std::make_shared<Shared>(client, display_px, max_in_flight == 0 ? 1 : max_in_flight)) {}

RowCovers::~RowCovers() {
  s_->alive = false;
  s_->release_all();
}

void RowCovers::show(GtkImage* image, const std::string& cover_id,
                     const char* placeholder_icon) {
  if (!image) {
    return;
  }
  g_object_set_data_full(G_OBJECT(image), kWantedKey, g_strdup(cover_id.c_str()), g_free);
  if (!cover_id.empty()) {
    if (GdkTexture* hit = CoverLoader::memory_texture(cover_id, s_->display_px)) {
      gtk_image_set_from_paintable(image, GDK_PAINTABLE(hit));
      g_object_unref(hit);
      return;
    }
  }
  gtk_image_set_from_icon_name(image, placeholder_icon);
  if (cover_id.empty() || !s_->alive) {
    return;
  }
  auto& images = s_->waiting[cover_id];
  const bool queued = !images.empty();
  bool already = false;
  for (GtkImage* w : images) {
    already = already || w == image;
  }
  if (!already) {
    images.push_back(GTK_IMAGE(g_object_ref(image)));
  }
  if (!queued) {
    s_->queue.push_back(cover_id);
  }
  pump(s_);
}

std::size_t RowCovers::loads_started() const { return s_->started; }
std::size_t RowCovers::in_flight() const { return s_->in_flight; }

}  // namespace radio::ui

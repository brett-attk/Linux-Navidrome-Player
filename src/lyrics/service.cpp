#include "lyrics/service.hpp"

#include "util/log.hpp"
#include "util/safe.hpp"

#include <glib.h>

namespace radio::lyrics {
namespace {

struct IdlePayload {
  std::shared_ptr<LyricsService::SharedState> state;
  LyricsDocument doc;
  std::vector<LyricsSourceOption> sources;
  unsigned generation = 0;
};

bool is_terminal_cache(const LyricsDocument& doc) {
  return doc.status == LyricsStatus::NotFound ||
         doc.status == LyricsStatus::Instrumental || doc.instrumental ||
         doc.has_displayable();
}

bool should_refetch_cleared(const LyricsDocument& doc) {
  if (doc.status == LyricsStatus::Rejected) {
    return true;
  }
  return !doc.has_displayable() && doc.status == LyricsStatus::Ready &&
         !doc.instrumental && !doc.skipped_external_ids.empty();
}

const char* cache_kind(const LyricsDocument& doc) {
  if (doc.status == LyricsStatus::NotFound) {
    return "not_found";
  }
  if (doc.status == LyricsStatus::Instrumental || doc.instrumental) {
    return "instrumental";
  }
  if (doc.has_displayable()) {
    return "hit";
  }
  return "incomplete";
}

}  // namespace

LyricsService::LyricsService() : state_(std::make_shared<SharedState>()) {
  worker_ = std::thread([state = state_] { LyricsService::worker_main(state); });
}

LyricsService::~LyricsService() {
  if (state_) {
    state_->alive.store(false);
    {
      std::lock_guard lock(state_->mu);
      state_->stop = true;
      state_->ready_cb = {};
      state_->interested_song_id.clear();
      while (!state_->jobs.empty()) {
        state_->jobs.pop();
      }
    }
    g_cancellable_cancel(state_->cancel);
    state_->cv.notify_all();
  }
  if (worker_.joinable()) {
    worker_.join();
  }
}

void LyricsService::set_ready_callback(ReadyCb cb) {
  std::lock_guard lock(state_->mu);
  state_->ready_cb = std::move(cb);
}

void LyricsService::cancel() {
  std::lock_guard lock(state_->mu);
  ++state_->generation;
  state_->interested_song_id.clear();
  while (!state_->jobs.empty()) {
    state_->jobs.pop();
  }
  util::log_debug("lyrics", "service cancel");
}

void LyricsService::enqueue(Job job) {
  {
    std::lock_guard lock(state_->mu);
    state_->interested_song_id = job.song.id;
    job.generation = ++state_->generation;
    while (!state_->jobs.empty()) {
      state_->jobs.pop();
    }
    state_->jobs.push(std::move(job));
  }
  state_->cv.notify_one();
}

void LyricsService::request(const subsonic::Song& song) {
  if (song.id.empty() || !state_) {
    return;
  }

  if (auto cached = LyricsStore::load(song.id)) {
    if (should_refetch_cleared(*cached)) {
      util::log_info("lyrics",
                     "request refetch cleared/rejected id=" + song.id +
                         " skips=" +
                         std::to_string(cached->skipped_external_ids.size()));
      Job job;
      job.song = song;
      job.force_fetch = true;
      job.fallback = *cached;
      enqueue(std::move(job));
      return;
    }
    if (is_terminal_cache(*cached)) {
      util::log_info("lyrics", std::string{"request cache "} + cache_kind(*cached) +
                                   " id=" + song.id + " external_id=" +
                                   std::to_string(cached->external_id));
      Job job;
      job.song = song;
      job.sources_only = true;
      job.fallback = *cached;
      enqueue(std::move(job));
      return;
    }
    util::log_info("lyrics", "request cache incomplete refetch id=" + song.id);
    Job job;
    job.song = song;
    job.fallback = *cached;
    enqueue(std::move(job));
    return;
  }

  util::log_info("lyrics", "request cache miss id=" + song.id + " title=\"" +
                               song.title + "\" artist=\"" + song.artist + "\"");
  Job job;
  job.song = song;
  enqueue(std::move(job));
}

void LyricsService::select_source(const subsonic::Song& song,
                                  std::int64_t external_id) {
  if (song.id.empty() || external_id <= 0 || !state_) {
    return;
  }
  Job job;
  job.song = song;
  job.force_fetch = true;
  job.select_id = external_id;
  if (auto cached = LyricsStore::load(song.id)) {
    job.fallback = *cached;
  }
  util::log_info("lyrics", "select source id=" + song.id +
                               " external_id=" + std::to_string(external_id));
  enqueue(std::move(job));
}

void LyricsService::post_ready(const std::shared_ptr<SharedState>& state,
                               LyricsDocument doc,
                               std::vector<LyricsSourceOption> sources,
                               unsigned generation) {
  if (!state) {
    return;
  }
  auto* payload =
      new IdlePayload{state, std::move(doc), std::move(sources), generation};
  g_idle_add_full(
      G_PRIORITY_DEFAULT_IDLE,
      +[](gpointer data) -> gboolean {
        std::unique_ptr<IdlePayload> p(static_cast<IdlePayload*>(data));
        if (!p->state || !p->state->alive.load()) {
          return G_SOURCE_REMOVE;
        }
        ReadyCb cb;
        {
          std::lock_guard lock(p->state->mu);
          if (p->generation != p->state->generation ||
              p->doc.song_id != p->state->interested_song_id) {
            util::log_debug("lyrics", "drop stale result id=" + p->doc.song_id);
            return G_SOURCE_REMOVE;
          }
          cb = p->state->ready_cb;
        }
        if (cb) {
          util::invoke_nothrow(cb, p->doc, p->sources);
        }
        return G_SOURCE_REMOVE;
      },
      payload, nullptr);
}

void LyricsService::worker_main(std::shared_ptr<SharedState> state) {
  while (true) {
    Job job;
    {
      std::unique_lock lock(state->mu);
      state->cv.wait(lock, [&] { return state->stop || !state->jobs.empty(); });
      if (state->stop) {
        return;
      }
      job = std::move(state->jobs.front());
      state->jobs.pop();
    }

    if (job.sources_only) {
      LyricsDocument doc;
      doc.song_id = job.song.id;
      if (job.fallback) {
        doc = *job.fallback;
      } else if (auto cached = LyricsStore::load(job.song.id)) {
        doc = *cached;
      }
      const FetchResult listed = list_lrclib_sources(job.song, state->cancel);
      if (!listed.error.empty()) {
        util::log_warn("lyrics", "sources list failed id=" + job.song.id +
                                     " msg=\"" + listed.error + "\"");
      } else {
        util::log_debug("lyrics", "sources listed id=" + job.song.id +
                                      " count=" +
                                      std::to_string(listed.sources.size()));
      }
      post_ready(state, doc, listed.sources, job.generation);
      continue;
    }

    if (!job.force_fetch && !job.select_id) {
      if (auto cached = LyricsStore::load(job.song.id)) {
        if (is_terminal_cache(*cached)) {
          post_ready(state, *cached, {}, job.generation);
          continue;
        }
      }
    }

    std::vector<std::int64_t> skip_ids;
    if (job.fallback) {
      skip_ids = job.fallback->skipped_external_ids;
    } else if (auto prev = LyricsStore::load(job.song.id)) {
      skip_ids = prev->skipped_external_ids;
    }

    FetchResult result;
    if (job.select_id && *job.select_id > 0) {
      result = fetch_lrclib_by_id(job.song, *job.select_id, state->cancel);
    } else {
      result = fetch_lrclib(job.song, skip_ids, state->cancel);
    }

    if (result.ok) {
      LyricsDocument doc = result.doc;
      if (job.fallback) {
        doc.adopt_preserved_fields_from(*job.fallback);
      } else if (auto prev = LyricsStore::load(job.song.id)) {
        doc.adopt_preserved_fields_from(*prev);
      } else {
        doc.apply_saved_timing_offset();
      }
      LyricsStore::save(doc);
      util::log_info("lyrics", "ready id=" + doc.song_id + " external_id=" +
                                   std::to_string(doc.external_id) +
                                   " sources=" +
                                   std::to_string(result.sources.size()) +
                                   " timing_offset_ms=" +
                                   std::to_string(doc.timing_offset_ms) +
                                   " word_sync=" +
                                   (doc.has_word_sync ? "true" : "false"));
      post_ready(state, doc, result.sources, job.generation);
      continue;
    }

    if (job.select_id || job.force_fetch) {
      util::log_warn("lyrics",
                     std::string{"select/fetch "} +
                         (result.not_found ? "not_found" : "failed") +
                         " id=" + job.song.id +
                         (result.error.empty()
                              ? ""
                              : (" msg=\"" + result.error + "\"")));
      if (job.fallback && job.fallback->has_displayable()) {
        LyricsDocument restored = *job.fallback;
        restored.source = result.not_found ? "no_alternate" : "error";
        post_ready(state, std::move(restored), result.sources, job.generation);
        continue;
      }
    }

    if (result.not_found) {
      util::log_info("lyrics", "not found id=" + job.song.id);
      LyricsStore::mark_not_found(job.song.id, job.song.artist, job.song.title);
      LyricsDocument doc;
      doc.song_id = job.song.id;
      doc.artist = job.song.artist;
      doc.title = job.song.title;
      doc.album = job.song.album;
      doc.status = LyricsStatus::NotFound;
      post_ready(state, std::move(doc), result.sources, job.generation);
      continue;
    }

    util::log_warn("lyrics", "fetch failed id=" + job.song.id + " msg=\"" +
                                 result.error + "\"");
    LyricsDocument doc;
    doc.song_id = job.song.id;
    doc.artist = job.song.artist;
    doc.title = job.song.title;
    doc.album = job.song.album;
    doc.source = "error";
    doc.status = LyricsStatus::Ready;
    post_ready(state, std::move(doc), result.sources, job.generation);
  }
}

}  // namespace radio::lyrics

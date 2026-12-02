#include "minitest.hpp"
#include "test_helpers.hpp"

#include "cache/cover_cache.hpp"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <system_error>

namespace {

struct EnvCache {
  fs::path root;
  explicit EnvCache(const std::string& prefix) {
    root = make_temp_dir(prefix);
    setenv("XDG_CACHE_HOME", (root / "cache").c_str(), 1);
  }
  ~EnvCache() {
    std::error_code ec;
    fs::remove_all(root, ec);
  }
};

}  // namespace

TEST(CoverCache, put_get_roundtrip) {
  EnvCache env("radio-cover");
  const std::vector<unsigned char> bytes = {1, 2, 3, 4, 5, 9};
  radio::cache::CoverCache::put("cover-1", 120, bytes);
  auto got = radio::cache::CoverCache::get("cover-1", 120);
  CHECK_TRUE(got.has_value());
  CHECK_EQ(got->size(), bytes.size());
  CHECK_EQ((*got)[0], static_cast<unsigned char>(1));
  CHECK_EQ((*got)[5], static_cast<unsigned char>(9));
}

TEST(CoverCache, miss_and_empty_id) {
  EnvCache env("radio-cover-miss");
  CHECK_FALSE(radio::cache::CoverCache::get("missing", 64).has_value());
  CHECK_FALSE(radio::cache::CoverCache::get("", 64).has_value());
  radio::cache::CoverCache::put("", 64, {1, 2, 3});  // no-op
  CHECK_FALSE(radio::cache::CoverCache::get("", 64).has_value());
}

TEST(CoverCache, different_sizes_are_separate) {
  EnvCache env("radio-cover-size");
  radio::cache::CoverCache::put("same", 64, {1});
  radio::cache::CoverCache::put("same", 128, {2, 2});
  auto a = radio::cache::CoverCache::get("same", 64);
  auto b = radio::cache::CoverCache::get("same", 128);
  CHECK_TRUE(a.has_value());
  CHECK_TRUE(b.has_value());
  CHECK_EQ(a->size(), 1u);
  CHECK_EQ(b->size(), 2u);
}

TEST(CoverCache, directory_under_xdg_cache) {
  EnvCache env("radio-cover-dir");
  const auto dir = radio::cache::CoverCache::directory();
  CHECK(dir.find("radio-player") != std::string::npos);
  CHECK(dir.find("covers") != std::string::npos);
}

namespace {

// Path of the cache file written by the most recent put().
std::string newest_cache_file() {
  std::string newest;
  fs::file_time_type newest_time{};
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(radio::cache::CoverCache::directory(), ec)) {
    if (e.is_regular_file() && (newest.empty() || e.last_write_time() >= newest_time)) {
      newest = e.path().string();
      newest_time = e.last_write_time();
    }
  }
  return newest;
}

void age_file(const std::string& path, std::chrono::hours by) {
  std::error_code ec;
  fs::last_write_time(path, fs::file_time_type::clock::now() - by, ec);
}

}  // namespace

TEST(CoverCache, expired_entries_are_dropped_on_read) {
  EnvCache env("radio-cover-expired");
  radio::cache::CoverCache::put("old", 64, {7, 7});
  const auto path = newest_cache_file();
  CHECK_TRUE(radio::cache::CoverCache::get("old", 64).has_value());
  age_file(path, std::chrono::hours(24 * (radio::cache::CoverCache::kTtlDays + 1)));
  CHECK_FALSE(radio::cache::CoverCache::get("old", 64).has_value());
  CHECK_FALSE(fs::exists(path));  // removed, not just ignored
}

TEST(CoverCache, purge_removes_only_expired_files) {
  EnvCache env("radio-cover-purge");
  radio::cache::CoverCache::purge_expired();  // no directory yet: no-op
  radio::cache::CoverCache::put("drop", 64, {2});
  const auto drop = newest_cache_file();
  age_file(drop, std::chrono::hours(1));
  radio::cache::CoverCache::put("keep", 64, {1});
  const auto keep = newest_cache_file();
  age_file(drop, std::chrono::hours(24 * (radio::cache::CoverCache::kTtlDays + 2)));
  fs::create_directories(fs::path(radio::cache::CoverCache::directory()) / "subdir");
  radio::cache::CoverCache::purge_expired();
  CHECK_TRUE(fs::exists(keep));
  CHECK_FALSE(fs::exists(drop));
  CHECK_TRUE(fs::exists(fs::path(radio::cache::CoverCache::directory()) / "subdir"));
}

TEST(CoverCache, empty_or_oversized_data_is_not_cached) {
  EnvCache env("radio-cover-sizes");
  radio::cache::CoverCache::put("empty", 64, {});
  CHECK_FALSE(radio::cache::CoverCache::get("empty", 64).has_value());
  radio::cache::CoverCache::put("huge", 64,
                                std::vector<unsigned char>(21 * 1024 * 1024, 1));
  CHECK_FALSE(radio::cache::CoverCache::get("huge", 64).has_value());
  // A zero-length file left on disk (e.g. a crash mid-write) is a miss.
  radio::cache::CoverCache::put("zero", 64, {1});
  { std::ofstream(newest_cache_file(), std::ios::trunc); }
  CHECK_FALSE(radio::cache::CoverCache::get("zero", 64).has_value());
}

TEST(CoverCache, unwritable_cache_dir_is_harmless) {
  EnvCache env("radio-cover-ro");
  // The cache root is a file, so the covers directory cannot be created.
  { std::ofstream(env.root / "cache") << "not a dir"; }
  radio::cache::CoverCache::put("x", 64, {1, 2, 3});
  CHECK_FALSE(radio::cache::CoverCache::get("x", 64).has_value());
  radio::cache::CoverCache::purge_expired();
}

TEST(CoverCache, home_fallback_when_xdg_unset) {
  const char* old_xdg = std::getenv("XDG_CACHE_HOME");
  const std::string saved = old_xdg ? old_xdg : "";
  unsetenv("XDG_CACHE_HOME");
  const auto home = std::getenv("HOME");
  if (home && *home) {
    CHECK_EQ(radio::cache::CoverCache::directory(),
             (fs::path(home) / ".cache" / "radio-player" / "covers").string());
  }
  if (old_xdg) {
    setenv("XDG_CACHE_HOME", saved.c_str(), 1);
  }
}

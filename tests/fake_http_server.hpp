#pragma once

// In-process HTTP server for tests (libsoup SoupServer on its own thread and
// GMainContext), so both async main-loop clients and blocking worker-thread
// clients can talk to it. Requests are answered by a test-supplied handler.

#include <glib.h>
#include <libsoup/soup.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace radio::test {

struct HttpRequest {
  std::string path;                          // e.g. "/rest/ping.view"
  std::map<std::string, std::string> query;  // decoded query parameters
};

struct HttpResponse {
  int status = 200;
  std::string content_type = "application/json";
  std::string body;
  // Never answer: the connection stays open until the server is destroyed
  // (for timeout / cancellation tests).
  bool hang = false;
};

class FakeHttpServer {
 public:
  using Handler = std::function<HttpResponse(const HttpRequest&)>;

  explicit FakeHttpServer(Handler handler) : handler_(std::move(handler)) {
    thread_ = std::thread([this] { run(); });
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait(lock, [this] { return started_; });
  }

  ~FakeHttpServer() {
    if (context_ != nullptr) {
      g_main_context_invoke(
          context_,
          +[](gpointer data) -> gboolean {
            g_main_loop_quit(static_cast<GMainLoop*>(data));
            return G_SOURCE_REMOVE;
          },
          loop_);
    }
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  FakeHttpServer(const FakeHttpServer&) = delete;
  FakeHttpServer& operator=(const FakeHttpServer&) = delete;

  // "http://127.0.0.1:<port>" (no trailing slash). Empty if listen failed.
  const std::string& base_url() const { return base_url_; }

  std::vector<HttpRequest> requests() const {
    std::lock_guard<std::mutex> lock(mu_);
    return requests_;
  }

  std::size_t request_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return requests_.size();
  }

  // Number of requests whose path contains `fragment`.
  std::size_t count(const std::string& fragment) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::size_t n = 0;
    for (const auto& r : requests_) {
      if (r.path.find(fragment) != std::string::npos) {
        ++n;
      }
    }
    return n;
  }

 private:
  void run() {
    context_ = g_main_context_new();
    g_main_context_push_thread_default(context_);
    loop_ = g_main_loop_new(context_, FALSE);
    SoupServer* server = soup_server_new(nullptr, nullptr);
    soup_server_add_handler(server, nullptr, &FakeHttpServer::on_request, this,
                            nullptr);
    GError* error = nullptr;
    if (soup_server_listen_local(server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY,
                                 &error)) {
      GSList* uris = soup_server_get_uris(server);
      if (uris != nullptr) {
        const int port = g_uri_get_port(static_cast<GUri*>(uris->data));
        base_url_ = "http://127.0.0.1:" + std::to_string(port);
      }
      g_slist_free_full(uris, reinterpret_cast<GDestroyNotify>(g_uri_unref));
    } else {
      g_clear_error(&error);
    }
    {
      std::lock_guard<std::mutex> lock(mu_);
      started_ = true;
    }
    cv_.notify_all();
    g_main_loop_run(loop_);
    soup_server_disconnect(server);
    g_object_unref(server);
    // Let disconnect callbacks run before the context goes away.
    while (g_main_context_iteration(context_, FALSE)) {
    }
    g_main_loop_unref(loop_);
    g_main_context_pop_thread_default(context_);
    g_main_context_unref(context_);
  }

  static void on_request(SoupServer*, SoupServerMessage* msg, const char* path,
                         GHashTable* query, gpointer self_ptr) {
    auto* self = static_cast<FakeHttpServer*>(self_ptr);
    HttpRequest request;
    request.path = path != nullptr ? path : "";
    if (query != nullptr) {
      GHashTableIter iter;
      gpointer key = nullptr;
      gpointer value = nullptr;
      g_hash_table_iter_init(&iter, query);
      while (g_hash_table_iter_next(&iter, &key, &value)) {
        request.query[static_cast<const char*>(key)] =
            value != nullptr ? static_cast<const char*>(value) : "";
      }
    }
    {
      std::lock_guard<std::mutex> lock(self->mu_);
      self->requests_.push_back(request);
    }
    const HttpResponse response = self->handler_(request);
    if (response.hang) {
      soup_server_message_pause(msg);
      return;
    }
    soup_server_message_set_status(msg, static_cast<guint>(response.status),
                                   nullptr);
    soup_server_message_set_response(msg, response.content_type.c_str(),
                                     SOUP_MEMORY_COPY, response.body.data(),
                                     response.body.size());
  }

  Handler handler_;
  std::thread thread_;
  GMainContext* context_ = nullptr;
  GMainLoop* loop_ = nullptr;
  std::string base_url_;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  bool started_ = false;
  std::vector<HttpRequest> requests_;
};

// Runs the thread-default (or global default) main context until `done()`
// is true or `timeout_ms` passes. Returns done().
inline bool pump_until(const std::function<bool()>& done,
                       int timeout_ms = 15000) {
  GMainContext* context = g_main_context_get_thread_default();
  if (context == nullptr) {
    context = g_main_context_default();
  }
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (!done() && std::chrono::steady_clock::now() < deadline) {
    if (!g_main_context_iteration(context, FALSE)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  return done();
}

// A Subsonic "ok" envelope around `inner` (JSON members, no braces).
inline std::string subsonic_ok(const std::string& inner = "") {
  std::string body =
      R"({"subsonic-response":{"status":"ok","version":"1.16.1")";
  if (!inner.empty()) {
    body += "," + inner;
  }
  body += "}}";
  return body;
}

inline std::string subsonic_error(int code, const std::string& message) {
  return R"({"subsonic-response":{"status":"failed","version":"1.16.1","error":{"code":)" +
         std::to_string(code) + R"(,"message":")" + message + R"("}}})";
}

}  // namespace radio::test

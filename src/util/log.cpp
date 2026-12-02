#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "util/log.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <string>
#include <system_error>
#include <thread>

#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <glib.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

namespace fs = std::filesystem;

#ifdef RADIO_COVERAGE
extern "C" void __gcov_dump(void);
#endif

namespace radio::util {
namespace {

// Coverage builds only: a process that dies from a signal never writes its
// gcov counters, which would hide the tested crash paths from the report.
void flush_coverage_before_death() {
#ifdef RADIO_COVERAGE
  __gcov_dump();
#endif
}

constexpr std::size_t kMaxQueuedLines = 512;
constexpr std::uintmax_t kRotateBytes = 2 * 1024 * 1024;  // 2 MiB

std::mutex g_mu;
std::condition_variable g_cv;
std::deque<std::string> g_queue;
std::thread g_writer;
std::atomic<bool> g_running{false};
std::atomic<bool> g_drop_notified{false};
std::atomic<int> g_min_level{static_cast<int>(LogLevel::Info)};
bool g_min_level_override = false;
std::string g_path;
std::string g_path_override;
std::string g_run_id;
bool g_started = false;
// Direct append fd. Fatal records use write() on this so they survive the
// process dying before the background writer drains its queue.
std::atomic<int> g_crash_fd{-1};
char g_run_id_safe[16] = {};
sig_atomic_t g_clean_shutdown = 1;
sig_atomic_t g_crash_handlers_installed = 0;
sig_atomic_t g_in_fatal_handler = 0;
bool g_glib_logger_installed = false;

std::string default_log_path() {
  const char* xdg = std::getenv("XDG_STATE_HOME");
  fs::path base;
  if (xdg && *xdg) {
    base = xdg;
  } else {
    const char* home = std::getenv("HOME");
    base = home ? fs::path(home) / ".local" / "state"
                : fs::path(".local") / "state";
  }
  return (base / "radio-player" / "radio-player.log").string();
}

std::string level_tag(LogLevel level) {
  switch (level) {
    case LogLevel::Debug:
      return "DEBUG";
    case LogLevel::Info:
      return "INFO";
    case LogLevel::Warning:
      return "WARN";
    case LogLevel::Error:
      return "ERROR";
  }
  return "ERROR";
}

const char* level_name(LogLevel level) {
  switch (level) {
    case LogLevel::Debug:
      return "debug";
    case LogLevel::Info:
      return "info";
    case LogLevel::Warning:
      return "warn";
    case LogLevel::Error:
      return "error";
  }
  return "error";
}

LogLevel parse_level_env(const char* raw) {
  if (raw == nullptr || *raw == '\0') {
    return LogLevel::Info;
  }
  std::string v = raw;
  for (char& c : v) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  if (v == "debug" || v == "dbg") {
    return LogLevel::Debug;
  }
  if (v == "info") {
    return LogLevel::Info;
  }
  if (v == "warn" || v == "warning") {
    return LogLevel::Warning;
  }
  if (v == "error" || v == "err") {
    return LogLevel::Error;
  }
  return LogLevel::Info;
}

std::string make_run_id() {
  static constexpr char kHex[] = "0123456789abcdef";
  std::random_device rd;
  std::mt19937 gen(rd());
  std::uniform_int_distribution<int> dist(0, 15);
  std::string id(8, '0');
  for (char& c : id) {
    c = kHex[dist(gen)];
  }
  return id;
}

std::string utc_timestamp() {
  using clock = std::chrono::system_clock;
  const auto now = clock::now();
  const std::time_t t = clock::to_time_t(now);
  std::tm tm{};
  gmtime_r(&t, &tm);
  char buf[32];
  if (std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm) == 0) {
    return "unknown-time";
  }
  return buf;
}

void rotate_if_needed(const std::string& path) {
  std::error_code ec;
  if (!fs::exists(path, ec)) {
    return;
  }
  const auto size = fs::file_size(path, ec);
  if (ec || size < kRotateBytes) {
    return;
  }
  const fs::path rotated = fs::path(path).string() + ".old";
  fs::remove(rotated, ec);
  fs::rename(path, rotated, ec);
}

void writer_main(std::string path) {
  std::ofstream out(path, std::ios::out | std::ios::app);
  while (true) {
    std::deque<std::string> batch;
    {
      std::unique_lock<std::mutex> lock(g_mu);
      g_cv.wait(lock, [] {
        return !g_queue.empty() || !g_running.load(std::memory_order_relaxed);
      });
      if (g_queue.empty() && !g_running.load(std::memory_order_relaxed)) {
        break;
      }
      batch.swap(g_queue);
    }
    if (!out) {
      continue;
    }
    for (const auto& line : batch) {
      out << line << '\n';
    }
    out.flush();
  }
}

void enqueue_line_unlocked(std::string line) {
  if (!g_running.load(std::memory_order_relaxed)) {
    return;
  }
  if (g_queue.size() >= kMaxQueuedLines) {
    g_queue.pop_front();
    if (!g_drop_notified.exchange(true, std::memory_order_relaxed)) {
      g_queue.push_back(utc_timestamp() +
                        " [WARN] [log] queue full; older lines were dropped");
      if (g_queue.size() >= kMaxQueuedLines) {
        g_queue.pop_front();
      }
    }
  }
  g_queue.push_back(std::move(line));
}

void write_crash_fd(const char* data, std::size_t len) {
  int fd = g_crash_fd.load(std::memory_order_relaxed);
  if (fd < 0) {
    fd = STDERR_FILENO;
  }
  while (len > 0) {
    const ssize_t n = ::write(fd, data, len);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    data += n;
    len -= static_cast<std::size_t>(n);
  }
}

void open_crash_fd_unlocked() {
  const int previous = g_crash_fd.exchange(-1, std::memory_order_relaxed);
  if (previous >= 0) {
    ::close(previous);
  }
  if (g_path.empty()) {
    return;
  }
  const int fd = ::open(g_path.c_str(),
                        O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
  if (fd >= 0) {
    g_crash_fd.store(fd, std::memory_order_relaxed);
  }
  std::snprintf(g_run_id_safe, sizeof(g_run_id_safe), "%s", g_run_id.c_str());
}

void close_crash_fd() {
  const int fd = g_crash_fd.exchange(-1, std::memory_order_relaxed);
  if (fd >= 0) {
    ::close(fd);
  }
}

struct CrashBuf {
  char data[1024];
  std::size_t n = 0;

  void add(const char* text) {
    if (text == nullptr) {
      return;
    }
    while (*text != '\0' && n + 1 < sizeof(data)) {
      data[n++] = *text++;
    }
  }

  void add_char(char c) {
    if (n + 1 < sizeof(data)) {
      data[n++] = c;
    }
  }
};

void crash_add_dec(CrashBuf& buf, unsigned long value, int width) {
  char tmp[20];
  int n = 0;
  unsigned long v = value;
  do {
    tmp[n++] = static_cast<char>('0' + (v % 10));
    v /= 10;
  } while (v > 0 && n < static_cast<int>(sizeof(tmp)));
  for (int pad = n; pad < width; ++pad) {
    buf.add_char('0');
  }
  while (n > 0) {
    buf.add_char(tmp[--n]);
  }
}

void crash_add_hex(CrashBuf& buf, std::uintptr_t value) {
  buf.add("0x");
  if (value == 0) {
    buf.add_char('0');
    return;
  }
  char tmp[2 * sizeof(value)];
  int n = 0;
  while (value > 0 && n < static_cast<int>(sizeof(tmp))) {
    const unsigned digit = static_cast<unsigned>(value & 0xfu);
    tmp[n++] = static_cast<char>(digit < 10 ? '0' + digit : 'a' + (digit - 10));
    value >>= 4;
  }
  while (n > 0) {
    buf.add_char(tmp[--n]);
  }
}

void crash_add_utc(CrashBuf& buf) {
  timespec ts{};
  if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
    buf.add("unknown-time");
    return;
  }
  long long days = ts.tv_sec / 86400;
  long long rem = ts.tv_sec % 86400;
  if (rem < 0) {
    rem += 86400;
    --days;
  }
  const int hour = static_cast<int>(rem / 3600);
  const int minute = static_cast<int>((rem % 3600) / 60);
  const int second = static_cast<int>(rem % 60);
  // Howard Hinnant, civil_from_days. Pure arithmetic, safe in a signal handler.
  days += 719468;
  const long long era = (days >= 0 ? days : days - 146096) / 146097;
  const unsigned doe = static_cast<unsigned>(days - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  long long year = static_cast<long long>(yoe) + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  const unsigned day = doy - (153 * mp + 2) / 5 + 1;
  const unsigned month = mp < 10 ? mp + 3 : mp - 9;
  year += (month <= 2);
  crash_add_dec(buf, static_cast<unsigned long>(year), 4);
  buf.add_char('-');
  crash_add_dec(buf, month, 2);
  buf.add_char('-');
  crash_add_dec(buf, day, 2);
  buf.add_char('T');
  crash_add_dec(buf, static_cast<unsigned>(hour), 2);
  buf.add_char(':');
  crash_add_dec(buf, static_cast<unsigned>(minute), 2);
  buf.add_char(':');
  crash_add_dec(buf, static_cast<unsigned>(second), 2);
  buf.add_char('Z');
}

void crash_flush_line(CrashBuf& buf) {
  buf.add_char('\n');
  write_crash_fd(buf.data, buf.n);
  buf.n = 0;
}

void crash_begin_error(CrashBuf& buf) {
  crash_add_utc(buf);
  buf.add(" [ERROR] [crash] ");
}

const char* signal_name(int sig) {
  switch (sig) {
    case SIGSEGV:
      return "SIGSEGV";
    case SIGABRT:
      return "SIGABRT";
    case SIGBUS:
      return "SIGBUS";
    case SIGFPE:
      return "SIGFPE";
    case SIGILL:
      return "SIGILL";
    case SIGTRAP:
      return "SIGTRAP";
    case SIGSYS:
      return "SIGSYS";
    case SIGQUIT:
      return "SIGQUIT";
    case SIGTERM:
      return "SIGTERM";
    case SIGINT:
      return "SIGINT";
    case SIGHUP:
      return "SIGHUP";
    default:
      return nullptr;
  }
}

const char* signal_code_name(int sig, int code) {
  if (code == SI_USER) {
    return "SI_USER";
  }
  if (code == SI_TKILL) {
    return "SI_TKILL";
  }
  if (code == SI_KERNEL) {
    return "SI_KERNEL";
  }
  switch (sig) {
    case SIGSEGV:
      if (code == SEGV_MAPERR) return "SEGV_MAPERR";
      if (code == SEGV_ACCERR) return "SEGV_ACCERR";
      break;
    case SIGBUS:
      if (code == BUS_ADRALN) return "BUS_ADRALN";
      if (code == BUS_ADRERR) return "BUS_ADRERR";
      if (code == BUS_OBJERR) return "BUS_OBJERR";
      break;
    case SIGFPE:
      if (code == FPE_INTDIV) return "FPE_INTDIV";
      if (code == FPE_INTOVF) return "FPE_INTOVF";
      if (code == FPE_FLTDIV) return "FPE_FLTDIV";
      if (code == FPE_FLTOVF) return "FPE_FLTOVF";
      if (code == FPE_FLTUND) return "FPE_FLTUND";
      if (code == FPE_FLTRES) return "FPE_FLTRES";
      if (code == FPE_FLTINV) return "FPE_FLTINV";
      if (code == FPE_FLTSUB) return "FPE_FLTSUB";
      break;
    case SIGILL:
      if (code == ILL_ILLOPC) return "ILL_ILLOPC";
      if (code == ILL_ILLOPN) return "ILL_ILLOPN";
      if (code == ILL_ILLADR) return "ILL_ILLADR";
      if (code == ILL_ILLTRP) return "ILL_ILLTRP";
      if (code == ILL_PRVOPC) return "ILL_PRVOPC";
      if (code == ILL_PRVREG) return "ILL_PRVREG";
      if (code == ILL_COPROC) return "ILL_COPROC";
      if (code == ILL_BADSTK) return "ILL_BADSTK";
      break;
    default:
      break;
  }
  return nullptr;
}

bool fatal_signal(int sig) {
  switch (sig) {
    case SIGSEGV:
    case SIGABRT:
    case SIGBUS:
    case SIGFPE:
    case SIGILL:
    case SIGTRAP:
    case SIGSYS:
    case SIGQUIT:
      return true;
    default:
      return false;
  }
}

bool quit_signal(int sig) {
  return sig == SIGTERM || sig == SIGINT || sig == SIGHUP;
}

bool hex_digit(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
         (c >= 'A' && c <= 'F');
}

int hex_value(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return 0;
}

// Finds the /proc/self/maps entry containing addr. path points into `maps`.
bool map_for_address(const char* maps, std::size_t maps_len, std::uintptr_t addr,
                     const char*& path, std::size_t& path_len,
                     std::uintptr_t& offset) {
  const char* p = maps;
  const char* const end = maps + maps_len;
  while (p < end) {
    const char* line = p;
    while (p < end && *p != '\n') {
      ++p;
    }
    const char* line_end = p;
    if (p < end && *p == '\n') {
      ++p;
    }
    const char* cursor = line;
    std::uintptr_t start = 0;
    std::uintptr_t stop = 0;
    if (!hex_digit(*cursor)) {
      continue;
    }
    while (cursor < line_end && hex_digit(*cursor)) {
      start = (start << 4) | static_cast<std::uintptr_t>(hex_value(*cursor));
      ++cursor;
    }
    if (cursor >= line_end || *cursor != '-') {
      continue;
    }
    ++cursor;
    while (cursor < line_end && hex_digit(*cursor)) {
      stop = (stop << 4) | static_cast<std::uintptr_t>(hex_value(*cursor));
      ++cursor;
    }
    if (addr < start || addr >= stop) {
      continue;
    }
    // The pathname is the last field and begins with " /".
    const char* slash = nullptr;
    for (const char* s = cursor; s + 1 < line_end; ++s) {
      if (*s == ' ' && s[1] == '/') {
        slash = s + 1;
        break;
      }
    }
    offset = addr - start;
    if (slash == nullptr) {
      path = nullptr;
      path_len = 0;
    } else {
      path = slash;
      path_len = static_cast<std::size_t>(line_end - slash);
    }
    return true;
  }
  return false;
}

void crash_add_module(CrashBuf& buf, const char* maps, std::size_t maps_len,
                      std::uintptr_t addr) {
  const char* path = nullptr;
  std::size_t path_len = 0;
  std::uintptr_t offset = 0;
  if (!map_for_address(maps, maps_len, addr, path, path_len, offset)) {
    buf.add("module=unmapped");
    return;
  }
  buf.add("module=");
  if (path == nullptr || path_len == 0) {
    buf.add("anonymous");
  } else {
    for (std::size_t i = 0; i < path_len; ++i) {
      buf.add_char(path[i]);
    }
  }
  buf.add(" offset=");
  crash_add_hex(buf, offset);
}

void write_backtrace(void* const* frames, int count, const char* maps,
                     std::size_t maps_len) {
  CrashBuf buf;
  crash_begin_error(buf);
  buf.add("backtrace frames=");
  crash_add_dec(buf, static_cast<unsigned long>(count < 0 ? 0 : count), 0);
  crash_flush_line(buf);
  if (count <= 0) {
    return;
  }
  const int limit = count > 32 ? 32 : count;
  for (int i = 0; i < limit; ++i) {
    crash_begin_error(buf);
    buf.add_char('#');
    crash_add_dec(buf, static_cast<unsigned long>(i), 0);
    buf.add_char(' ');
    const auto addr = reinterpret_cast<std::uintptr_t>(frames[i]);
    crash_add_hex(buf, addr);
    buf.add_char(' ');
    crash_add_module(buf, maps, maps_len, addr);
    crash_flush_line(buf);
  }
}

void on_fatal_signal(int sig, siginfo_t* info, void* context) {
  if (g_in_fatal_handler) {
    struct sigaction reset {};
    reset.sa_handler = SIG_DFL;
    sigaction(sig, &reset, nullptr);
    flush_coverage_before_death();
    raise(sig);
    return;
  }
  g_in_fatal_handler = 1;

  if (quit_signal(sig)) {
    // GLib does not turn these into a clean log_shutdown on this system.
    // Record the signal, then die with the default action. No backtrace:
    // the interrupted frame is just the kill, and si_addr is not a fault.
    CrashBuf buf;
    crash_begin_error(buf);
    buf.add("exit signal=");
    if (const char* name = signal_name(sig)) {
      buf.add(name);
    } else {
      crash_add_dec(buf, static_cast<unsigned long>(sig), 0);
    }
    buf.add(" code=");
    const char* code =
        info != nullptr ? signal_code_name(sig, info->si_code) : nullptr;
    buf.add(code != nullptr ? code : "unknown");
    buf.add(" pid=");
    crash_add_dec(buf, static_cast<unsigned long>(::getpid()), 0);
    buf.add(" tid=");
    crash_add_dec(buf, static_cast<unsigned long>(::syscall(SYS_gettid)), 0);
    buf.add(" run=");
    buf.add(g_run_id_safe[0] != '\0' ? g_run_id_safe : "unknown");
    crash_flush_line(buf);
    const int fd = g_crash_fd.load(std::memory_order_relaxed);
    if (fd >= 0) {
      ::fsync(fd);
    }
    struct sigaction reset {};
    reset.sa_handler = SIG_DFL;
    sigaction(sig, &reset, nullptr);
    flush_coverage_before_death();
    raise(sig);
    return;
  }

  std::uintptr_t ip = 0;
  std::uintptr_t pf_error = 0;
  auto* uctx = static_cast<ucontext_t*>(context);
  if (uctx != nullptr) {
#if defined(__x86_64__)
    ip = static_cast<std::uintptr_t>(uctx->uc_mcontext.gregs[REG_RIP]);
    pf_error = static_cast<std::uintptr_t>(uctx->uc_mcontext.gregs[REG_ERR]);
#elif defined(__aarch64__)
    ip = static_cast<std::uintptr_t>(uctx->uc_mcontext.pc);
#endif
  }

  // BSS, not the alternate signal stack. The handler is not re-entrant.
  static char maps_storage[128 * 1024];
  std::size_t maps_len = 0;
  const int maps_fd = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (maps_fd >= 0) {
    while (maps_len < sizeof(maps_storage)) {
      const ssize_t n =
          ::read(maps_fd, maps_storage + maps_len, sizeof(maps_storage) - maps_len);
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      if (n == 0) {
        break;
      }
      maps_len += static_cast<std::size_t>(n);
    }
    ::close(maps_fd);
  }

  CrashBuf buf;
  crash_begin_error(buf);
  if (fatal_signal(sig)) {
    buf.add("fatal signal=");
  } else {
    buf.add("exit signal=");
  }
  if (const char* name = signal_name(sig)) {
    buf.add(name);
  } else {
    buf.add("signal ");
    crash_add_dec(buf, static_cast<unsigned long>(sig), 0);
  }
  buf.add(" code=");
  const char* code = info != nullptr ? signal_code_name(sig, info->si_code) : nullptr;
  if (code != nullptr) {
    buf.add(code);
  } else if (info != nullptr) {
    crash_add_dec(buf, static_cast<unsigned long>(info->si_code), 0);
  } else {
    buf.add("unknown");
  }
  buf.add(" fault_addr=");
  if (info != nullptr && info->si_addr != nullptr) {
    crash_add_hex(buf, reinterpret_cast<std::uintptr_t>(info->si_addr));
  } else {
    buf.add("none");
  }
  buf.add(" ip=");
  crash_add_hex(buf, ip);
  if (pf_error != 0 || sig == SIGSEGV) {
    buf.add(" pf_error=");
    crash_add_hex(buf, pf_error);
  }
  buf.add(" pid=");
  crash_add_dec(buf, static_cast<unsigned long>(::getpid()), 0);
  buf.add(" tid=");
  crash_add_dec(buf, static_cast<unsigned long>(::syscall(SYS_gettid)), 0);
  buf.add(" run=");
  buf.add(g_run_id_safe[0] != '\0' ? g_run_id_safe : "unknown");
  crash_flush_line(buf);

  if (ip != 0) {
    crash_begin_error(buf);
    buf.add("faulting ");
    crash_add_module(buf, maps_storage, maps_len, ip);
    crash_flush_line(buf);
  }

  void* frames[32];
  const int count = ::backtrace(frames, 32);
  write_backtrace(frames, count, maps_storage, maps_len);
  const int fd = g_crash_fd.load(std::memory_order_relaxed);
  if (fd >= 0) {
    ::fsync(fd);
  }
  struct sigaction reset {};
  reset.sa_handler = SIG_DFL;
  sigaction(sig, &reset, nullptr);
  flush_coverage_before_death();
  raise(sig);
}

void on_process_exit() {
  if (g_clean_shutdown) {
    return;
  }
  CrashBuf buf;
  crash_begin_error(buf);
  buf.add("exit without log_shutdown pid=");
  crash_add_dec(buf, static_cast<unsigned long>(::getpid()), 0);
  buf.add(" run=");
  buf.add(g_run_id_safe[0] != '\0' ? g_run_id_safe : "unknown");
  crash_flush_line(buf);
}

void on_terminate() {
  CrashBuf buf;
  crash_begin_error(buf);
  buf.add("uncaught exception: ");
  try {
    const std::exception_ptr current = std::current_exception();
    if (!current) {
      buf.add("terminate called without an active exception");
    } else {
      std::rethrow_exception(current);
    }
  } catch (const std::exception& ex) {
    buf.add(ex.what());
  } catch (...) {
    buf.add("nonstandard exception");
  }
  crash_flush_line(buf);
  const int fd = g_crash_fd.load(std::memory_order_relaxed);
  if (fd >= 0) {
    ::fsync(fd);
  }
  flush_coverage_before_death();
  std::abort();
}

bool suppressed_gdk_noise(const char* message) {
  if (message == nullptr) {
    return false;
  }
  return std::strstr(message, "VK_SUBOPTIMAL_KHR") != nullptr ||
         std::strstr(message, "VK_ERROR_OUT_OF_DATE_KHR") != nullptr;
}

const char* glib_field(const GLogField* fields, gsize n_fields, const char* key) {
  for (gsize i = 0; i < n_fields; ++i) {
    if (std::strcmp(fields[i].key, key) != 0 || fields[i].value == nullptr) {
      continue;
    }
    if (fields[i].length >= 0) {
      continue;
    }
    return static_cast<const char*>(fields[i].value);
  }
  return nullptr;
}

void write_glib_record(GLogLevelFlags level, const GLogField* fields,
                       gsize n_fields) {
  const int masked = static_cast<int>(level & G_LOG_LEVEL_MASK);
  const char* tag = "WARN";
  if (masked == G_LOG_LEVEL_ERROR || masked == G_LOG_LEVEL_CRITICAL ||
      (level & G_LOG_FLAG_FATAL) != 0) {
    tag = "ERROR";
  }
  const char* domain = glib_field(fields, n_fields, "GLIB_DOMAIN");
  const char* message = glib_field(fields, n_fields, "MESSAGE");
  const char* file = glib_field(fields, n_fields, "CODE_FILE");
  const char* line = glib_field(fields, n_fields, "CODE_LINE");
  const char* func = glib_field(fields, n_fields, "CODE_FUNC");
  if (domain == nullptr || domain[0] == '\0') {
    domain = "glib";
  }
  CrashBuf buf;
  crash_add_utc(buf);
  buf.add(" [");
  buf.add(tag);
  buf.add("] [");
  buf.add(domain);
  buf.add("] ");
  if (file != nullptr) {
    const char* base = file;
    for (const char* p = file; *p != '\0'; ++p) {
      if (*p == '/') {
        base = p + 1;
      }
    }
    buf.add(base);
    if (line != nullptr) {
      buf.add_char(':');
      buf.add(line);
    }
    buf.add_char(' ');
  }
  if (func != nullptr) {
    buf.add(func);
    buf.add(": ");
  }
  if (message == nullptr) {
    buf.add("(no message)");
  } else {
    for (const char* p = message; *p != '\0'; ++p) {
      const char c = (*p == '\n' || *p == '\r') ? ' ' : *p;
      buf.add_char(c);
      if (buf.n + 2 >= sizeof(buf.data)) {
        buf.add("...");
        break;
      }
    }
  }
  crash_flush_line(buf);
}

GLogWriterOutput on_glib_log(GLogLevelFlags level, const GLogField* fields,
                            gsize n_fields, gpointer) {
  static thread_local int depth = 0;
  if (depth > 0) {
    return g_log_writer_default(level, fields, n_fields, nullptr);
  }
  struct DepthGuard {
    int& depth;
    explicit DepthGuard(int& d) : depth(d) { ++depth; }
    ~DepthGuard() { --depth; }
  } guard(depth);

  const int masked = static_cast<int>(level & G_LOG_LEVEL_MASK);
  const bool worth_recording =
      masked == G_LOG_LEVEL_WARNING || masked == G_LOG_LEVEL_CRITICAL ||
      masked == G_LOG_LEVEL_ERROR || (level & G_LOG_FLAG_FATAL) != 0;
  const char* message = glib_field(fields, n_fields, "MESSAGE");
  if (worth_recording) {
    write_glib_record(level, fields, n_fields);
  }
  if (suppressed_gdk_noise(message)) {
    return G_LOG_WRITER_HANDLED;
  }
  return g_log_writer_default(level, fields, n_fields, nullptr);
}

void start_writer_unlocked() {
  if (g_started) {
    return;
  }
  g_path = g_path_override.empty() ? default_log_path() : g_path_override;
  if (g_run_id.empty()) {
    g_run_id = make_run_id();
  }
  if (!g_min_level_override) {
    g_min_level.store(
        static_cast<int>(parse_level_env(std::getenv("RADIO_LOG_LEVEL"))),
        std::memory_order_relaxed);
  }
  std::error_code ec;
  fs::create_directories(fs::path(g_path).parent_path(), ec);
  rotate_if_needed(g_path);
  g_running.store(true, std::memory_order_relaxed);
  g_drop_notified.store(false, std::memory_order_relaxed);
  open_crash_fd_unlocked();
  g_clean_shutdown = 0;
  g_writer = std::thread(writer_main, g_path);
  g_started = true;
}

}  // namespace

void log_set_path_for_test(std::string path) {
  std::lock_guard<std::mutex> lock(g_mu);
  g_path_override = std::move(path);
}

void log_init_for_test(std::string path) {
  log_set_path_for_test(std::move(path));
  // Tests force Debug regardless of RADIO_LOG_LEVEL in the environment.
  log_set_min_level(LogLevel::Debug);
  log_init();
}

void log_set_min_level(LogLevel level) {
  g_min_level_override = true;
  g_min_level.store(static_cast<int>(level), std::memory_order_relaxed);
}

LogLevel log_min_level() {
  return static_cast<LogLevel>(g_min_level.load(std::memory_order_relaxed));
}

void log_init() {
  {
    std::lock_guard<std::mutex> lock(g_mu);
    start_writer_unlocked();
    const auto level =
        static_cast<LogLevel>(g_min_level.load(std::memory_order_relaxed));
    std::string banner = utc_timestamp();
    banner += " [INFO] [app] starting pid=";
    banner += std::to_string(static_cast<long>(getpid()));
    banner += " run=";
    banner += g_run_id;
    banner += " min_level=";
    banner += level_name(level);
    banner += " path=";
    banner += g_path;
    enqueue_line_unlocked(std::move(banner));
  }
  g_cv.notify_one();
}

void log_shutdown() {
  std::thread writer;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_started) {
      return;
    }
    g_clean_shutdown = 1;
    enqueue_line_unlocked(utc_timestamp() +
                          " [INFO] [app] shutting down run=" + g_run_id);
    g_running.store(false, std::memory_order_relaxed);
    writer = std::move(g_writer);
    g_started = false;
  }
  g_cv.notify_all();
  if (writer.joinable()) {
    writer.join();
  }
  close_crash_fd();
}

std::string log_path() {
  std::lock_guard<std::mutex> lock(g_mu);
  if (!g_path.empty()) {
    return g_path;
  }
  if (!g_path_override.empty()) {
    return g_path_override;
  }
  return default_log_path();
}

std::string log_run_id() {
  std::lock_guard<std::mutex> lock(g_mu);
  return g_run_id;
}

void log_install_crash_handlers() {
  if (g_crash_handlers_installed) {
    return;
  }
  g_crash_handlers_installed = 1;

  static char alt_stack[64 * 1024];
  stack_t stack{};
  stack.ss_sp = alt_stack;
  stack.ss_size = sizeof(alt_stack);
  sigaltstack(&stack, nullptr);

  struct sigaction action {};
  action.sa_sigaction = on_fatal_signal;
  action.sa_flags = SA_SIGINFO | SA_ONSTACK;
  sigemptyset(&action.sa_mask);
  // SIGKILL cannot be caught. Quit signals are logged and then use the
  // default action, which is what already ended the process.
  const int signals[] = {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL,
                         SIGTRAP, SIGSYS,  SIGQUIT, SIGTERM, SIGINT,
                         SIGHUP};
  for (const int sig : signals) {
    sigaction(sig, &action, nullptr);
  }
  std::set_terminate(on_terminate);
  std::atexit(on_process_exit);
}

void log_install_glib_logger() {
  if (g_glib_logger_installed) {
    return;
  }
  g_glib_logger_installed = true;
  g_log_set_writer_func(on_glib_log, nullptr, nullptr);
}

void log_message(LogLevel level, std::string_view message) {
  log_message(level, "app", message);
}

void log_message(LogLevel level, std::string_view category,
                 std::string_view message) {
  if (message.empty()) {
    return;
  }
  if (static_cast<int>(level) < g_min_level.load(std::memory_order_relaxed)) {
    return;
  }

  const std::string_view cat = category.empty() ? "app" : category;
  std::string line = utc_timestamp();
  line += " [";
  line += level_tag(level);
  line += "] [";
  line.append(cat.data(), cat.size());
  line += "] ";
  line.append(message.data(), message.size());

  {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_started) {
      start_writer_unlocked();
    }
    enqueue_line_unlocked(std::move(line));
  }
  g_cv.notify_one();
}

}  // namespace radio::util

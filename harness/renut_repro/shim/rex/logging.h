// Tier 2/3 host repro shim: rex/logging.h without spdlog or librexruntime.
// Same macro surface the engine uses, formatted with vendored fmt to stderr.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

#include <fmt/format.h>

namespace rex {

using LogCategoryId = uint32_t;

inline LogCategoryId RegisterLogCategory(const char *name) {
  static uint32_t next = 1;
  (void)name;
  return next++;
}

namespace log {
inline LogCategoryId core() { return 0; }
}  // namespace log

struct LoggerStub {
  bool should_log(int) const { return true; }
  void flush() {}
};
inline LoggerStub *GetLoggerRaw(LogCategoryId) {
  static LoggerStub logger;
  return &logger;
}
inline LoggerStub *GetLogger() { return GetLoggerRaw(0); }

namespace detail {
inline void LogLine(const char *level, std::string_view msg) {
  std::fprintf(stderr, "[%s] %.*s\n", level, int(msg.size()), msg.data());
}
template <typename... Args>
void LogFmt(const char *level, fmt::format_string<Args...> fmt_str, Args &&...args) {
  LogLine(level, fmt::format(fmt_str, std::forward<Args>(args)...));
}
}  // namespace detail

}  // namespace rex

namespace spdlog::level {
constexpr int trace = 0, debug = 1, info = 2, warn = 3, err = 4, critical = 5, off = 6;
}  // namespace spdlog::level

#define REXLOG_CAT_TRACE(cat, ...) do { (void)(cat); } while (0)
#define REXLOG_CAT_DEBUG(cat, ...) do { (void)(cat); } while (0)
#define REXLOG_CAT_INFO(cat, ...) do { (void)(cat); ::rex::detail::LogFmt("info", __VA_ARGS__); } while (0)
#define REXLOG_CAT_WARN(cat, ...) do { (void)(cat); ::rex::detail::LogFmt("warn", __VA_ARGS__); } while (0)
#define REXLOG_CAT_ERROR(cat, ...) do { (void)(cat); ::rex::detail::LogFmt("error", __VA_ARGS__); } while (0)

#define REXLOG_TRACE(...) do { } while (0)
#define REXLOG_DEBUG(...) do { } while (0)
#define REXLOG_INFO(...) ::rex::detail::LogFmt("info", __VA_ARGS__)
#define REXLOG_WARN(...) ::rex::detail::LogFmt("warn", __VA_ARGS__)
#define REXLOG_ERROR(...) ::rex::detail::LogFmt("error", __VA_ARGS__)
#define REXLOG_CRITICAL(...) ::rex::detail::LogFmt("critical", __VA_ARGS__)

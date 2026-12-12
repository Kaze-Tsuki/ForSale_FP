#pragma once

#include <cstdio>

// Server diagnostic logging. printf-style messages in the server go
// through these macros so the destination is a compile-time choice:
//
//   * Live log ON (Debug default): SLOG prints to stdout and
//     SLOG_WARN / SLOG_ERROR print to stderr, each followed by fflush,
//     for watching the server while developing.
//   * Live log OFF (Release default): SLOG is compiled out entirely
//     (its arguments are not evaluated), so per-connection and
//     per-packet info lines cost nothing and never touch the Logger.
//     Only SLOG_WARN / SLOG_ERROR are written, through the Logger
//     singleton (logs/yy-mm-dd-hh.log). Under load this keeps the
//     Logger mutex + per-line flush off the hot path; see
//     src/test/README-stress.md.
//
// Controlled by the FORSALE_LIVE_LOG CMake option:
//   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release   # warn/error to Logger
//   cmake -S . -B build -DFORSALE_LIVE_LOG=ON        # force live log
#if defined(FORSALE_LIVE_LOG)
#define SLOG(...)                                                        \
  do {                                                                   \
    std::printf(__VA_ARGS__);                                            \
    std::fflush(stdout);                                                 \
  } while (0)
#define SLOG_WARN(...)                                                   \
  do {                                                                   \
    std::fprintf(stderr, __VA_ARGS__);                                   \
    std::fflush(stderr);                                                 \
  } while (0)
#define SLOG_ERROR(...)                                                  \
  do {                                                                   \
    std::fprintf(stderr, __VA_ARGS__);                                   \
    std::fflush(stderr);                                                 \
  } while (0)
#else
#include "logger.hpp"

#include <cstdarg>
#include <cstring>

namespace server_log_detail {
inline void write(LogLevel level, const char *format, ...) {
  char buffer[512];
  va_list args;
  va_start(args, format);
  std::vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);
  std::size_t length = std::strlen(buffer);
  while (length > 0 && (buffer[length - 1] == '\n' ||
                        buffer[length - 1] == '\r'))
    buffer[--length] = '\0';
  if (length > 0)
    Logger::instance().log(level, "server", buffer);
}
} // namespace server_log_detail

#define SLOG(...)                                                        \
  do {                                                                   \
  } while (0)
#define SLOG_WARN(...)                                                   \
  ::server_log_detail::write(LogLevel::Warning, __VA_ARGS__)
#define SLOG_ERROR(...)                                                  \
  ::server_log_detail::write(LogLevel::Error, __VA_ARGS__)
#endif

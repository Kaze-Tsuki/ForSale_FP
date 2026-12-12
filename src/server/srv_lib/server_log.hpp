#pragma once

#include <cstdio>

// Server diagnostic logging. Every printf-style message in the server
// goes through SLOG so the destination is a compile-time choice:
//
//   * Live log ON (Debug default): printf to stdout + fflush, for
//     watching the server while developing.
//   * Live log OFF (Release default): the same messages go to the
//     Logger singleton (logs/yy-mm-dd-hh.log) instead of the
//     terminal, so a release server does not spray live log lines
//     (per-packet printf + fflush costs CPU/IO under load; see
//     src/test/README-stress.md).
//
// Controlled by the FORSALE_LIVE_LOG CMake option:
//   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release   # Logger file
//   cmake -S . -B build -DFORSALE_LIVE_LOG=ON        # force stdout
#if defined(FORSALE_LIVE_LOG)
#define SLOG(...)                                                        \
  do {                                                                   \
    std::printf(__VA_ARGS__);                                            \
    std::fflush(stdout);                                                 \
  } while (0)
#else
#include "logger.hpp"

#include <cstdarg>
#include <cstring>

namespace server_log_detail {
inline void write(const char *format, ...) {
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
    Logger::instance().log(LogLevel::Info, "server", buffer);
}
} // namespace server_log_detail

#define SLOG(...) ::server_log_detail::write(__VA_ARGS__)
#endif

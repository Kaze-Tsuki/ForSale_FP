#pragma once

#include <cstdint>
#include <ctime>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>

// Log levels, from lowest to highest severity.
//   Status:  normal state / lifecycle events (start, stop, stage changes)
//   Info:    general informational messages
//   Debug:   verbose diagnostics for development
//   Warning: something unexpected but recoverable
//   Error:   failures that need attention
enum class LogLevel : uint8_t {
  Status = 0,
  Info = 1,
  Debug = 2,
  Warning = 3,
  Error = 4,
};

// Thread-safe singleton logger, shared by the server and the client.
//
// Usage:
//   Logger::instance().log(LogLevel::Info, "GameRoom", "Game started");
//
// Every line is stored as:
//   [LEVEL][caller] detail
//
// Each log file is named after the current time. The default file name
// pattern is "%y-%m-%d-%H" (yy-mm-dd-hh, e.g. "26-12-10-22.log").
// The file is rotated lazily: on every log call the current time is
// checked, and a new file is opened when the name changes. A single
// file therefore never spans more than one day, and no timer thread
// or exact on-the-hour switch is needed.
class Logger {
public:
  static Logger &instance();

  Logger(const Logger &) = delete;
  Logger &operator=(const Logger &) = delete;
  Logger(Logger &&) = delete;
  Logger &operator=(Logger &&) = delete;

  // Main API: logger.log(level, caller, detail)
  void log(LogLevel level, std::string_view caller, std::string_view detail);

  // Optional customization, applied on the next log call:
  // Directory holding the log files (created on demand).
  // Default: "logs".
  void setDirectory(std::string directory);
  // strftime pattern for the file name, without extension.
  // Default: "%y-%m-%d-%H" (yy-mm-dd-hh).
  void setFilenamePattern(std::string pattern);
  // Extension appended to the file name, including the dot.
  // Default: ".log".
  void setExtension(std::string extension);

  // Flush pending output. The logger keeps working after this.
  void flush();
  // Flush pending output and close the current file. A file is
  // reopened automatically on the next log call.
  void shutdown();

private:
  Logger() = default;
  ~Logger();

  const char *levelName(LogLevel level) const;
  std::string fileNameForNow() const;
  void rotateIfNeeded();
  void openFile(const std::string &file_name);

  std::mutex mutex_;
  std::ofstream out_;
  std::string current_file_;
  std::time_t last_open_attempt_ = 0; // throttles failed-open retries
  std::string directory_ = "logs";
  std::string pattern_ = "%y-%m-%d-%H";
  std::string extension_ = ".log";
};

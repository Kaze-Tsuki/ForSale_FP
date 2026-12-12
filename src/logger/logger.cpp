#include "logger.hpp"

#include <chrono>
#include <ctime>
#include <filesystem>
#include <iostream>

namespace {

// Format a time value with a strftime pattern. Returns an empty string
// when the pattern produces nothing (e.g. empty pattern).
std::string formatTime(const std::string &pattern, std::time_t t) {
  std::tm tm_buf{};
  if (localtime_r(&t, &tm_buf) == nullptr)
    return std::string{};
  char buf[256];
  if (std::strftime(buf, sizeof(buf), pattern.c_str(), &tm_buf) == 0)
    return std::string{};
  return buf;
}

} // namespace

Logger::~Logger() { shutdown(); }

Logger &Logger::instance() {
  static Logger instance;
  return instance;
}

const char *Logger::levelName(LogLevel level) const {
  switch (level) {
  case LogLevel::Status:
    return "STATUS";
  case LogLevel::Info:
    return "INFO";
  case LogLevel::Debug:
    return "DEBUG";
  case LogLevel::Warning:
    return "WARNING";
  case LogLevel::Error:
    return "ERROR";
  }
  return "UNKNOWN";
}

std::string Logger::fileNameForNow() const {
  std::string name = formatTime(pattern_, std::time(nullptr));
  if (name.empty())
    name = "log";
  return name + extension_;
}

void Logger::openFile(const std::string &file_name) {
  std::error_code ec;
  std::filesystem::create_directories(directory_, ec);
  const std::filesystem::path path =
      std::filesystem::path(directory_) / file_name;
  out_.open(path, std::ios::app);
  if (!out_) {
    // e.g. EMFILE: retrying on every log call floods stderr; the
    // caller falls back to stderr meanwhile (see rotateIfNeeded).
    last_open_attempt_ = std::time(nullptr);
    std::cerr << "[Logger] failed to open log file: " << path << '\n';
    current_file_.clear();
    return;
  }
  current_file_ = file_name;
}

void Logger::rotateIfNeeded() {
  const std::string wanted = fileNameForNow();
  if (out_.is_open() && wanted == current_file_)
    return;
  if (!out_.is_open() &&
      std::time(nullptr) - last_open_attempt_ < 5)
    return; // recent open failed; retry at most every 5 seconds
  if (out_.is_open())
    out_.close();
  openFile(wanted);
}

void Logger::log(LogLevel level, std::string_view caller,
                 std::string_view detail) {
  std::lock_guard<std::mutex> lock(mutex_);
  rotateIfNeeded();
  if (!out_.is_open()) {
    // Fall back to stderr so the message is not silently lost.
    std::cerr << '[' << levelName(level) << "][" << caller << "] " << detail
              << '\n';
    return;
  }
  out_ << '[' << levelName(level) << "][" << caller << "] " << detail << '\n';
  out_.flush();
}

void Logger::setDirectory(std::string directory) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (directory.empty())
    return;
  directory_ = std::move(directory);
  // Reopen under the new directory on the next log call.
  if (out_.is_open())
    out_.close();
  current_file_.clear();
}

void Logger::setFilenamePattern(std::string pattern) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (pattern.empty())
    return;
  pattern_ = std::move(pattern);
  // Re-evaluate the file name on the next log call.
  if (out_.is_open())
    out_.close();
  current_file_.clear();
}

void Logger::setExtension(std::string extension) {
  std::lock_guard<std::mutex> lock(mutex_);
  extension_ = std::move(extension);
  // Re-evaluate the file name on the next log call.
  if (out_.is_open())
    out_.close();
  current_file_.clear();
}

void Logger::flush() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (out_.is_open())
    out_.flush();
}

void Logger::shutdown() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (out_.is_open())
    out_.close();
  current_file_.clear();
}

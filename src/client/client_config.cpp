#include "client_config.hpp"

#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#include <limits.h>

namespace {

std::filesystem::path executable_directory(const char *argv0) {
  char path[PATH_MAX];
  ssize_t size = readlink("/proc/self/exe", path, sizeof(path) - 1);
  if (size > 0) {
    path[size] = '\0';
    return std::filesystem::path(path).parent_path();
  }
  return std::filesystem::absolute(argv0).parent_path();
}

bool apply_setting_value(RoomConfig &setting, const std::string &key,
                         const std::string &value) {
  if (key == "password") {
    setting.password = value;
    return true;
  }
  char *end = nullptr;
  long number = std::strtol(value.c_str(), &end, 10);
  if (end == value.c_str() || *end != '\0')
    return false;
  if (key == "bid_diff") {
    if (number < -128 || number > 127)
      return false;
    setting.bid_diff = static_cast<int8_t>(number);
    return true;
  }
  if (number < 0 || number > 255)
    return false;

  auto byte = static_cast<uint8_t>(number);
  if (key == "min_users")
    setting.min_users = byte;
  else if (key == "max_users")
    setting.max_users = byte;
  else if (key == "rounds")
    setting.rounds = byte;
  else if (key == "is_private")
    setting.is_private = byte;
  else if (key == "money")
    setting.money = byte;
  else
    return false;
  return true;
}

} // namespace

std::filesystem::path resolve_config_path(int argc, char **argv) {
  const auto directory = executable_directory(argv[0]);
  if (argc < 4)
    return directory / ".forsale";

  std::filesystem::path path(argv[3]);
  return path.is_absolute() ? path : directory / path;
}

bool save_config(const SavedConfig &config, const std::filesystem::path &path) {
  FILE *file = std::fopen(path.c_str(), "w");
  if (!file) {
    std::perror(("Unable to write config " + path.string()).c_str());
    return false;
  }

  std::fprintf(file, "name=%s\nrejoin_token=%s\n", config.name.c_str(),
               config.rejoin_token.c_str());
  for (std::size_t i = 0; i < config.settings.size(); ++i) {
    const auto &setting = config.settings[i];
    std::fprintf(file,
                 "profile.%zu.min_users=%u\nprofile.%zu.max_users=%u\n"
                 "profile.%zu.rounds=%u\nprofile.%zu.bid_diff=%d\n"
                 "profile.%zu.is_private=%u\nprofile.%zu.money=%u\n"
                 "profile.%zu.password=%s\n",
                 i + 1, static_cast<unsigned>(setting.min_users), i + 1,
                 static_cast<unsigned>(setting.max_users), i + 1,
                 static_cast<unsigned>(setting.rounds), i + 1,
                 static_cast<int>(setting.bid_diff), i + 1,
                 static_cast<unsigned>(setting.is_private), i + 1,
                 static_cast<unsigned>(setting.money), i + 1,
                 setting.password.c_str());
  }
  bool success = std::fclose(file) == 0;
  if (!success)
    std::perror(("Unable to finish writing config " + path.string()).c_str());
  return success;
}

bool load_config(SavedConfig &config, const std::filesystem::path &path) {
  FILE *file = std::fopen(path.c_str(), "r");
  if (!file) {
    if (errno != ENOENT) {
      std::perror(("Unable to read config " + path.string()).c_str());
      return false;
    }
    std::printf("Config not found; creating defaults at %s\n", path.c_str());
    return save_config(config, path);
  }

  char buffer[512];
  unsigned line_number = 0;
  while (std::fgets(buffer, sizeof(buffer), file)) {
    ++line_number;
    std::string line(buffer);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
      line.pop_back();
    if (line.empty() || line[0] == '#')
      continue;

    const auto separator = line.find('=');
    if (separator == std::string::npos) {
      std::fprintf(stderr, "Ignoring invalid config line %u\n", line_number);
      continue;
    }
    const std::string key = line.substr(0, separator);
    const std::string value = line.substr(separator + 1);
    if (key == "name") {
      config.name = value;
    } else if (key == "rejoin_token") {
      config.rejoin_token = value;
    } else {
      std::string field = key;
      std::size_t profile_number = 1;
      if (key.rfind("profile.", 0) == 0) {
        const auto field_separator = key.find('.', 8);
        if (field_separator == std::string::npos) {
          std::fprintf(stderr, "Ignoring invalid config key on line %u\n",
                       line_number);
          continue;
        }
        char *end = nullptr;
        long parsed = std::strtol(key.c_str() + 8, &end, 10);
        if (end != key.c_str() + field_separator || parsed < 1 ||
            parsed > 32) {
          std::fprintf(stderr, "Ignoring invalid profile number on line %u\n",
                       line_number);
          continue;
        }
        profile_number = static_cast<std::size_t>(parsed);
        field = key.substr(field_separator + 1);
      }

      if (profile_number > config.settings.size())
        config.settings.resize(profile_number);
      if (!apply_setting_value(config.settings[profile_number - 1], field,
                               value)) {
        std::fprintf(stderr, "Ignoring invalid config value on line %u\n",
                     line_number);
      }
    }
  }
  const bool read_failed = std::ferror(file);
  std::fclose(file);
  if (read_failed) {
    std::perror(("Unable to finish reading config " + path.string()).c_str());
    return false;
  }
  return true;
}

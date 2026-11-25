#ifndef CLIENT_CONFIG_HPP
#define CLIENT_CONFIG_HPP

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

struct RoomConfig {
  uint8_t min_users = 2;
  uint8_t max_users = 4;
  uint8_t rounds = 2;
  uint8_t bid_diff = 1;
  uint8_t is_private = 0;
  uint8_t money = 30;
  std::string password;
};

struct SavedConfig {
  std::string name = "player";
  std::string rejoin_token;
  std::vector<RoomConfig> settings{RoomConfig{}};
};

std::filesystem::path resolve_config_path(int argc, char **argv);
bool save_config(const SavedConfig &config, const std::filesystem::path &path);
bool load_config(SavedConfig &config, const std::filesystem::path &path);

#endif

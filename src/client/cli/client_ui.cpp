#include "client_ui.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

std::string read_line(const char *prompt) {
  std::printf("%s", prompt);
  std::fflush(stdout);
  char buffer[256];
  if (!std::fgets(buffer, sizeof(buffer), stdin))
    return {};
  buffer[strcspn(buffer, "\r\n")] = '\0';
  return buffer;
}

int read_int(const char *prompt, int fallback) {
  std::string value = read_line(prompt);
  if (value.empty())
    return fallback;
  char *end = nullptr;
  long parsed = std::strtol(value.c_str(), &end, 10);
  return end != value.c_str() && *end == '\0' ? static_cast<int>(parsed)
                                              : fallback;
}

uint8_t read_byte(const char *prompt, uint8_t fallback) {
  int value = read_int(prompt, fallback);
  if (value < 0 || value > 255) {
    std::puts("Value must be between 0 and 255; keeping the previous value.");
    return fallback;
  }
  return static_cast<uint8_t>(value);
}

int8_t read_sbyte(const char *prompt, int8_t fallback) {
  int value = read_int(prompt, fallback);
  if (value < -128 || value > 127) {
    std::puts("Value must be between -128 and 127; keeping the previous value.");
    return fallback;
  }
  return static_cast<int8_t>(value);
}

void print_lobby_menu() {
  std::puts("\nLobby commands:");
  std::puts("  list [page]     - list visible rooms (42 per page)");
  std::puts("  settings        - list saved room settings");
  std::puts("  config [number] - edit player name and that room setting");
  std::puts("  create [number] - create using a saved setting (default: 1)");
  std::puts("  join <id> [password] - enter a room (password for private)");
  std::puts("  rejoin [token] - rejoin your game (default: saved token)");
  std::puts("  quit");
}

void print_room_menu() {
  std::puts("\nRoom commands:");
  std::puts("  ready           - send room-ready");
  std::puts("  chat <message>  - send room chat");
  std::puts("  leave           - leave the room");
  std::puts("  help");
  std::puts("  quit");
}

void print_game_menu() {
  std::puts("\nGame commands:");
  std::puts("  bid <price>            - bid in property phase");
  std::puts("  pass                   - pass (Phase 1: take lowest property; Phase 2: play none)");
  std::puts("  sell <property>        - play a property in check phase");
  std::puts("  chat <message>         - send room chat");
  std::puts("  leave                  - leave the room");
  std::puts("  help");
  std::puts("  quit");
}

void print_settings(const SavedConfig &config) {
  std::puts("Saved room settings:");
  for (std::size_t i = 0; i < config.settings.size(); ++i) {
    const auto &setting = config.settings[i];
    std::printf(
        "%zu: users=%u-%u rounds=%u bid_diff=%d money=%u private=%s\n", i + 1,
        static_cast<unsigned>(setting.min_users),
        static_cast<unsigned>(setting.max_users),
        static_cast<unsigned>(setting.rounds),
        static_cast<int>(setting.bid_diff),
        static_cast<unsigned>(setting.money),
        setting.is_private ? "yes" : "no");
  }
}

void print_prompt(ClientStage stage) {
  if (stage == ClientStage::LOBBY)
    std::printf("%s", "lobby> ");
  else if (stage == ClientStage::ROOM)
    std::printf("%s", "room> ");
  else
    std::printf("%s", "game> ");
  std::fflush(stdout);
}

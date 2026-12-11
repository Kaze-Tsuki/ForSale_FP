#ifndef CLI_EVENTS_HPP
#define CLI_EVENTS_HPP

#include "client_protocol.hpp"

// CLI implementation of ClientEvents: prints everything to stdout/stderr,
// preserving the original CLI output format.
struct CliEvents : ClientEvents {
  void on_text(std::string line) override;
  void on_error(std::string line) override;
  void on_rooms(std::vector<RoomInfoBrief> rooms) override;
  void on_room_entered(uint16_t room_id, RoomSetting rule) override;
  void on_game_state(const GameStateMsg &state) override;
  void on_server_closed() override;
};

#endif

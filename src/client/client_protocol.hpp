#ifndef CLIENT_PROTOCOL_HPP
#define CLIENT_PROTOCOL_HPP

#include "client_config.hpp"
#include "data/packet.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// UI-facing events produced while handling server packets. The protocol
// layer stays UI-free: the CLI prints these events, the TUI renders them.
struct ClientEvents {
  virtual ~ClientEvents() = default;
  // Plain server/chat/login/bid text line (already formatted).
  virtual void on_text(std::string line) = 0;
  // Server-side error line.
  virtual void on_error(std::string line) = 0;
  // Room list received in reply to LIST_ROOM.
  virtual void on_rooms(std::vector<RoomInfoBrief> rooms) = 0;
  // Entered a room: room id + its rule.
  virtual void on_room_entered(uint16_t room_id, RoomSetting rule) = 0;
  // Fresh game state.
  virtual void on_game_state(const GameStateMsg &state) = 0;
  // Server closed the connection.
  virtual void on_server_closed() = 0;
};

enum class ClientStage { LOBBY, ROOM, GAME };

struct ClientGameState {
  bool valid = false;
  GameStateMsg state{};
};

int connect_server(const char *ip, int port);
bool send_packet(int fd, const void *packet);
void send_login(int fd, const SavedConfig &config);
// Present a user token in the lobby to rejoin the game it belongs to.
void send_rejoin(int fd, const SavedConfig &config, const std::string &token);
void send_chat(int fd, const std::string &text);
// Request one page of the visible room list (42 rooms per page).
// Pages are 1-based; page 0 also means the first page (old clients
// sent an all-zero payload). Out-of-range pages return an empty list.
void send_list_room(int fd, uint32_t page);
RoomSetting make_room_setting(const RoomConfig &config);
// Each returns false and fills `error` when the action is not allowed now.
bool can_submit_bid(const ClientGameState &game_state, long price,
                    std::string &error);
bool can_submit_pass(const ClientGameState &game_state, std::string &error);
// Pass packet for the current phase: BID_PRICE in Phase 1,
// BID_PROPERTY (property = -1) in Phase 2.
BidMsg make_pass_packet(const ClientGameState &game_state);
bool can_submit_sell(const ClientGameState &game_state, long property,
                     std::string &error);
void handle_packet(const RawPacket &packet, ClientStage &stage,
                   uint16_t &room_id, SavedConfig &config,
                   const std::filesystem::path &config_file,
                   ClientGameState &game_state, ClientEvents &events);

#endif

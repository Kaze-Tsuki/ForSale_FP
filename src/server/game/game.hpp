//

#pragma once

#include <atomic>
#include <cstdint>
#include <memory.h>
#include <memory>
#include <random>
#include <stdlib.h>
#include <vector>

#include "../context/context.hpp"
#include "../srv_lib/room.hpp"
#include "data/packet.hpp"
#include "data/status.hpp"

class GameRoom : public Room, public std::enable_shared_from_this<GameRoom> {
  friend class ServerContext;
  friend class SessionManager;

private:
  uint16_t room_id;
  GameBoardState state{};
  std::shared_ptr<RoomSetting> config;
  std::vector<GameUserState> users;
  // Parallel to users; ready state is not encoded in money.
  std::vector<bool> player_ready;
  ServerContext *ctx_;
  std::vector<struct pollfd> fds;

  // Internal game state for For Sale
  std::vector<uint8_t> property_deck;
  std::vector<uint8_t> check_deck;
  std::vector<uint8_t> table_cards;
  std::vector<uint8_t> player_bids;
  std::vector<bool> player_passed;
  // Phase 2 choice per player: -1 = not submitted yet,
  // -2 = passed (keeps properties, wins no check), >= 0 = property played.
  std::vector<int16_t> player_chosen_property;
  std::vector<uint32_t> cash_after_phase1;
  uint8_t round_start_user{0};
  std::mt19937 rng_;

  // return val : need_broadcast
  bool preparing(int sender_fd, RawPacket *in, RawPacket *out);
  bool game(int sender_fd, RawPacket *in, RawPacket *out);

  void lock_queue();
  void chat_msg(int sender_fd, RawPacket *in, RawPacket *out);

  void deal_property_round();
  void deal_check_round();
  uint8_t next_active_player(uint8_t from_idx) const;
  size_t count_active_players() const;
  void resolve_property_round(uint8_t winner_idx);
  bool pass_one_player(uint8_t idx, bool is_timeout);
  void skip_disconnected_turns();
  bool handle_bid_property(int fd, RawPacket *in, RawPacket *out);
  int16_t lowest_owned_property(uint8_t idx) const;
  size_t count_property_holders() const;
  void auto_select_disconnected_checks();
  bool all_checks_submitted() const;
  void resolve_check_round();
  void finish_game();
  bool handle_bid_check(int fd, RawPacket *in, RawPacket *out);
  void send_game_state();
  void broadcast_text(const char *msg);
  void set_error(RawPacket *out, const char *msg);

  bool register_user(int fd);
  int prepared_count() const;
  int16_t get_user(int fd);

  // idx: index in the fds
  void user_leave(int idx);
  bool handle_rejoin(int fd, int uid);

  void init_game();

  // Server forced to close
  void arbitrary_close();

  // input loop
  void run() override;

public:
  std::atomic<bool> visible;
  // Setup game rule, init
  GameRoom(int room_id, std::shared_ptr<RoomSetting> rule, ServerContext *ctx);

  // Game end, remove from context
  void close_room(bool do_wait_thread = true);

  // get rule to check password
  std::shared_ptr<RoomSetting> get_config();

  // free memory
  ~GameRoom();

  // thread managing
  void start() override;
  void stop() override;
};

void GameRoomThreadFactory(int owner_fd, std::shared_ptr<RoomSetting>,
                           ServerContext *ctx);

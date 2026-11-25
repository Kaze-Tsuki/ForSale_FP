//

#pragma once

#include <atomic>
#include <cstdint>
#include <memory.h>
#include <memory>
#include <stdlib.h>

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
  uint8_t users_size;
  ServerContext *ctx_;
  std::vector<struct pollfd> fds;
  int owner_fd_;

  // return val : need_broadcast
  bool preparing(int sender_fd, RawPacket *in, RawPacket *out);
  bool game(int sender_fd, RawPacket *in, RawPacket *out);

  void lock_queue();
  void chat_msg(int sender_fd, RawPacket *in, RawPacket *out);

  void register_user(int fd);
  int16_t get_user(int fd);

  // idx: index in the fds
  void user_leave(int idx);
  void handle_rejoin(int fd, int uid);

  void init_game();

  // Server forced to close
  void arbitrary_close();

public:
  std::atomic<bool> visible;
  // Setup game rule, init
  GameRoom(int room_id, int owner_fd, std::shared_ptr<RoomSetting> rule,
           ServerContext *ctx);

  // Game end, remove from context
  void close_room();

  // get rule to check password
  std::shared_ptr<RoomSetting> get_config();

  // free memory
  ~GameRoom();

  // input loop
  void run() override;

  // thread managing
  void start() override;
  void stop() override;
};

void GameRoomThreadFactory(int owner_fd, std::shared_ptr<RoomSetting>,
                           ServerContext *ctx);

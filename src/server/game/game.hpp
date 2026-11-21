//

#pragma once

#include <cstdint>
#include <memory.h>
#include <memory>
#include <stdlib.h>

#include "../context/context.hpp"
#include "../srv_lib/room.hpp"
#include "data/packet.hpp"
#include "data/status.hpp"

class GameRoom : public Room, public std::enable_shared_from_this<GameRoom> {
private:
  uint16_t room_id;
  GameBoardState state;
  std::shared_ptr<RoomSetting> config;
  std::vector<GameUserState> users;
  uint8_t users_size;
  std::weak_ptr<ServerContext> ctx_;
  std::vector<struct pollfd> fds;

  // return val : need_broadcast
  bool preparing(RawPacket *in, RawPacket *out);
  bool game(RawPacket *in, RawPacket *out);
  void chat_msg(RawPacket *in, RawPacket *out);

  void register_user(int fd, int user_no);
  int16_t get_user(int fd);

  // idx: index in the fds
  void user_leave(int idx);

  // Server forced to close
  void arbitrary_close();

public:
  // Setup game rule, init
  GameRoom(int room_id, int owner_fd, std::shared_ptr<RoomSetting> rule,
           std::shared_ptr<ServerContext> ctx);

  // Game end, remove from context
  void close_room();
  // free memory
  ~GameRoom();

  // input loop
  void run() override;
};

void GameRoomThreadFactory(int owner_fd, std::shared_ptr<RoomSetting>,
                           std::shared_ptr<ServerContext> ctx);

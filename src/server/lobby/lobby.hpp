// Define of lobby and lobby pool

#pragma once

#include "../context/context.hpp"
#include "../srv_lib/room.hpp"
#include <memory>
#include <vector>

#define LOBBY_THREAD_AMOUNT 4

class LobbyPool;

class Lobby : public Room {
private:
  int hold_connections;
  std::weak_ptr<ServerContext> ctx_;

public:
  Lobby(std::shared_ptr<ServerContext>);
  void run() override;
  int get_conn_amount();
};

class LobbyPool {
private:
  std::vector<std::shared_ptr<Lobby>> pool;
  std::weak_ptr<ServerContext> ctx_;
  std::atomic<uint16_t> push_counter;

public:
  LobbyPool(std::shared_ptr<ServerContext>);
  void push_connection(RoomComm);
  void notify_all(RoomComm);
};

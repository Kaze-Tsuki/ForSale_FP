// Define of lobby and lobby pool

#pragma once

#include "../context/context.hpp"
#include "../srv_lib/room.hpp"
#include "data/packet.hpp"
#include <memory>
#include <sys/poll.h>
#include <vector>

#define LOBBY_THREAD_AMOUNT 4

class LobbyPool;

class Lobby : public Room, public std::enable_shared_from_this<Lobby> {
private:
  int hold_connections;
  ServerContext *ctx_;
  std::vector<struct pollfd> pollfds;

  bool process_pkt(int fd, RawPacket *in, RawPacket *out);
  void arbitrary_close();

public:
  Lobby(ServerContext *);
  void run() override;
  int get_conn_amount();
  void start() override;
  void stop() override;
};

class LobbyPool {
private:
  std::vector<std::shared_ptr<Lobby>> pool;
  ServerContext *ctx_;
  std::atomic<uint16_t> push_counter;

public:
  LobbyPool(ServerContext *ctx);
  ~LobbyPool();
  void push_connection(RoomComm);
  void notify_all(RoomComm);
  void stop_all();
};

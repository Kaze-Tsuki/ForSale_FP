#include "lobby.hpp"
#include "../context/context.hpp"
#include "../game/game.hpp"
#include "data/command.hpp"
#include "data/packet.hpp"
#include "room.hpp"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <ranges>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

LobbyPool::LobbyPool(ServerContext *ctx) : ctx_(ctx), push_counter(0) {
  printf("[LobbyPool][init] start\n");
  for (int i = 0; i < LOBBY_THREAD_AMOUNT; i++) {
    auto lobby = std::make_shared<Lobby>(ctx);
    pool.push_back(lobby);
    lobby->start();
  }
  printf("[LobbyPool][init] end\n");
}

LobbyPool::~LobbyPool() {
  stop_all();
  printf("[LobbyPool][deconstruct] All thread closed\n");
}

void LobbyPool::stop_all() {
  for (auto &l : pool) {
    l->stop();
  }
}

void LobbyPool::push_connection(RoomComm msg) {
  int x = push_counter.fetch_add(1, std::memory_order_relaxed) %
          LOBBY_THREAD_AMOUNT;
  // push event is guaranteed in lobby
  pool.at(x)->push_event(msg);
}

void LobbyPool::notify_all(RoomComm msg) {
  for (auto lobby : pool) {
    // push event is guaranteed in lobby
    lobby->push_event(msg);
  }
}

Lobby::Lobby(ServerContext *ctx) : ctx_(ctx) {}

void Lobby::start() {
  auto self = shared_from_this();
  worker_ = std::thread([self]() { self->run(); });
}

void Lobby::stop() {
  if (running_.exchange(false)) {
    return;
  }
  if (worker_.joinable())
    worker_.join();
}

void Lobby::run() {
  // TODO: Log
  // tmp log: printf
  printf("[Lobby][thread] start\n");
  while (1) {
    if (!ev_qu_.is_empty()) {
      RoomComm msg = ev_qu_.get();
      if (msg.ev == RoomEvent::SHUTDOWN) {
        arbitrary_close();
        return;
      } else if (msg.ev == RoomEvent::NORMMAL_CONNECTION) {
        pollfds.push_back(pollfd{msg.connfd, POLLIN, 0});

        NoteMsg pkt{CmdType::NOTIFY, NoteType::TRANSFER_ROOM, ""};
        send(msg.connfd, &pkt, 256, MSG_NOSIGNAL);
      }
    }
    // update every second
    int ret = poll(pollfds.data(), pollfds.size(), 1000);
    if (ret < 0) {
      // Record to logger
      break;
    }
    if (ret == 0)
      continue;
    RawPacket pkt_in, pkt_out;
    for (int i = 0; i < pollfds.size(); ++i) {
      auto &pollfd = pollfds[i];
      int valread = recv(pollfd.fd, &pkt_in, 256, MSG_NOSIGNAL);
      if (valread == 0) {
        // user close
        pollfds.erase(pollfds.begin() + i);
        i--;
        continue;
      }

      if (process_pkt(pollfd.fd, &pkt_in, &pkt_out)) {
        // user close
        pollfds.erase(pollfds.begin() + i);
        i--;
        continue;
      }
      if (pkt_out.cmd != CmdType::NO_MSG)
        send(pollfd.fd, &pkt_out, 256, MSG_NOSIGNAL);
    }
  }
}

// handle all types of events
// 1. create room
// 2. find room
// 3. enter room
// 4. rejoin room
// others are discarded
// ret: the fd is transfered
bool Lobby::process_pkt(int fd, RawPacket *in, RawPacket *out) {
  // find
  if (in->cmd == CmdType::LIST_ROOM) {
    auto data = ctx_->get_room_info();
    out->cmd = CmdType::LIST_ROOM;
    char *str = out->payload, *start = str;

    for (const auto &x : *data) {
      int w_in = sprintf(str, "%5d %3d %3d %3d %3d\n", x.room_id, x.cur_users,
                         x.min_users, x.max_users, x.rounds);
      str += w_in;
      if (str - start > 252 - 23)
        break;
    }
    send(fd, out, 256, MSG_NOSIGNAL);
    return false;
  } else if (in->cmd == CmdType::ENTER_ROOM) {
    toHostMsg(in);
    RoomMsg *r = (RoomMsg *)in;

    auto room = ctx_->session_mgr_->get_room_by_rid(r->room_id);
    if (room &&
        strcmp(r->password, (char *)room->get_config()->password) == 0) {
      bool success = room->push_event({RoomEvent::NORMMAL_CONNECTION, fd});
      if (success) {
        return true;
      }
    }

    out->cmd = CmdType::ERROR_MSG;
    ((NoteMsg *)out)->note = NoteType::TRANSFER_ROOM;

    send(fd, out, 256, MSG_NOSIGNAL);
    return false;

  } else if (in->cmd == CmdType::CREATE_ROOM) {
    RoomMsg *ro = (RoomMsg *)in;
    // Create a room /w thread
    uint16_t rid = ctx_->session_mgr_->create_room_id();
    auto room = std::make_shared<GameRoom>(
        rid, fd, std::make_shared<RoomSetting>(ro->room_set), ctx_);
    ctx_->session_mgr_->reg_room(rid, room);
    room->start();

    return true;
  }
  // TODO: Rejoin room

  // nothing to do
  out->cmd = CmdType::NO_MSG;
  return false;
}

void Lobby::arbitrary_close() {
  RawPacket pkt{CmdType::SERVER_CLOSE};
  for (auto pollfd : pollfds) {
    send(pollfd.fd, &pkt, 256, MSG_NOSIGNAL);
    close(pollfd.fd);
  }
  return;
}

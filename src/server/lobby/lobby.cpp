#include "lobby.hpp"
#include "../context/context.hpp"
#include "../game/game.hpp"
#include "data/command.hpp"
#include "data/packet.hpp"
#include "room.hpp"
#include "rule/rule.hpp"
#include <arpa/inet.h>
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
  printf("[Lobby][thread] start\n");
  fflush(stdout);
  while (1) {
    while (!ev_qu_.is_empty()) {
      RoomComm msg = ev_qu_.get();
      if (msg.ev == RoomEvent::NORMMAL_CONNECTION) {
        pollfds.push_back(pollfd{msg.connfd, POLLIN, 0});
        printf("[Lobby] added fd=%d to lobby poll list (count=%zu)\n",
               msg.connfd, pollfds.size());
        // send transfer lobby
        NoteMsg x{CmdType::NOTIFY, NoteType::TRANSFER_LOBBY};
        send(msg.connfd, &x, 256, MSG_NOSIGNAL);
        fflush(stdout);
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
      printf("[Lobby] recv fd=%d bytes=%d cmd=%u\n", pollfd.fd, valread,
             static_cast<unsigned>(pkt_in.cmd));
      fflush(stdout);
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
    memset(out, 0, sizeof(*out));
    out->cmd = CmdType::LIST_ROOM;
    constexpr size_t max_rooms =
        (sizeof(out->payload) - 1) / sizeof(RoomInfoBrief);
    uint8_t count = 0;
    for (const auto &room : *data) {
      if (count == max_rooms)
        break;
      RoomInfoBrief packed = room;
      packed.room_id = htons(packed.room_id);
      memcpy(out->payload + 1 + count * sizeof(packed), &packed,
             sizeof(packed));
      ++count;
    }
    out->payload[0] = static_cast<char>(count);
    return false;
  } else if (in->cmd == CmdType::ENTER_ROOM) {
    toHostMsg(in);
    RoomMsg *r = (RoomMsg *)in;

    auto room = ctx_->session_mgr_->get_room_by_rid(r->room_id);
    if (room && (!room->get_config()->is_private ||
                 strcmp(r->password,
                        (char *)room->get_config()->password) == 0)) {
      bool success = room->push_event({RoomEvent::NORMMAL_CONNECTION, fd});
      if (success) {
        return true;
      }
    }

    printf("[Lobby] ENTER_ROOM rejected from fd=%d room_id=%u\n", fd,
           r->room_id);
    fflush(stdout);
    memset(out, 0, sizeof(*out));
    NoteMsg *err = reinterpret_cast<NoteMsg *>(out);
    err->cmd = CmdType::ERROR_MSG;
    err->note = NoteType::PURE_TEXT;
    snprintf(err->ctrl_msg, sizeof(err->ctrl_msg),
             "Room not found or wrong password.");
    return false;

  } else if (in->cmd == CmdType::CREATE_ROOM) {
    RoomMsg *ro = (RoomMsg *)in;

    printf("[Lobby] CREATE_ROOM from fd=%d; min=%u max=%u rounds=%u "
           "diff=%d money=%u\n",
           fd, ro->room_set.min_users, ro->room_set.max_users,
           ro->room_set.rounds, ro->room_set.bid_target_amount_diff,
           ro->room_set.money);
    fflush(stdout);

    if (!check_room_rule(&ro->room_set)) {
      printf("[Lobby] CREATE_ROOM rejected from fd=%d: invalid room "
             "settings\n",
             fd);
      fflush(stdout);
      memset(out, 0, sizeof(*out));
      NoteMsg *err = reinterpret_cast<NoteMsg *>(out);
      err->cmd = CmdType::ERROR_MSG;
      err->note = NoteType::PURE_TEXT;
      snprintf(err->ctrl_msg, sizeof(err->ctrl_msg),
               "Invalid room settings.");
      return false;
    }

    // get room id
    uint16_t rid = ctx_->session_mgr_->create_room_id();
    printf("[Lobby] creating room_id=%u\n", rid);
    fflush(stdout);

    // create a room
    auto rule = std::make_shared<RoomSetting>(ro->room_set);
    auto room = std::make_shared<GameRoom>(rid, rule, ctx_);
    printf("[Lobby] registering room_id=%u\n", rid);
    fflush(stdout);

    ctx_->session_mgr_->reg_room(rid, room);
    printf("[Lobby] starting room_id=%u fd=%d\n", rid, fd);
    fflush(stdout);

    // create a game room thread
    room->start();
    printf("[Lobby] room_id=%u started; sending transfer packets\n", rid);
    fflush(stdout);

    // push the first user
    bool success = room->push_event({RoomEvent::NORMMAL_CONNECTION, fd});

    // remove the user from lobby
    return true;
  }
  // TODO: Rejoin room

  // nothing to do
  out->cmd = CmdType::NO_MSG;
  return false;
}

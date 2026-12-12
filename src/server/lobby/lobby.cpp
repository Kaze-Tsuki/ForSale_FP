#include "lobby.hpp"
#include "server_log.hpp"
#include "../context/context.hpp"
#include "../game/game.hpp"
#include "data/command.hpp"
#include "data/packet.hpp"
#include "room.hpp"
#include "rule/rule.hpp"
#include <arpa/inet.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <ranges>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

LobbyPool::LobbyPool(ServerContext *ctx) : ctx_(ctx), push_counter(0) {
  SLOG("[LobbyPool][init] start\n");
  for (int i = 0; i < LOBBY_THREAD_AMOUNT; i++) {
    auto lobby = std::make_shared<Lobby>(ctx);
    pool.push_back(lobby);
    lobby->start();
  }
  SLOG("[LobbyPool][init] end\n");
}

LobbyPool::~LobbyPool() {
  stop_all();
  SLOG("[LobbyPool][deconstruct] All thread closed\n");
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
  SLOG("[Lobby][thread] start\n");
  while (1) {
    while (!ev_qu_.is_empty()) {
      RoomComm msg = ev_qu_.get();
      if (msg.ev == RoomEvent::NORMMAL_CONNECTION) {
        pollfds.push_back(pollfd{msg.connfd, POLLIN, 0});
        SLOG("[Lobby] added fd=%d to lobby poll list (count=%zu)\n",
               msg.connfd, pollfds.size());
        // send transfer lobby
        NoteMsg x{CmdType::NOTIFY, NoteType::TRANSFER_LOBBY};
        send(msg.connfd, &x, 256, MSG_NOSIGNAL);
      }
    }
    // Poll clients plus the wake fd, so a newly queued connection is
    // picked up immediately instead of after the 1s timeout.
    std::vector<struct pollfd> poll_set = pollfds;
    poll_set.push_back(wake_pollfd());
    int ret = poll(poll_set.data(), poll_set.size(), 1000);
    if (ret < 0) {
      // Record to logger
      break;
    }
    if (ret == 0)
      continue;
    if (poll_set.back().revents & POLLIN)
      drain_wake();
    // Iterate the poll snapshot; pollfds itself shrinks as fds are
    // transferred/closed, so removals below match by fd value, not
    // by snapshot index (index-based erase removed the wrong entry
    // once more than one fd left in the same poll batch).
    auto erase_pollfd = [this](int target) {
      for (auto it = pollfds.begin(); it != pollfds.end(); ++it) {
        if (it->fd == target) {
          pollfds.erase(it);
          return;
        }
      }
    };
    for (int i = 0; i + 1 < static_cast<int>(poll_set.size()); ++i) {
      auto &pollfd = poll_set[i];
      // Only read connections poll() reported readable. Reading every
      // fd in the list blocks this lobby thread on the first silent
      // connection, so enter/rejoin packets from later fds in the
      // same lobby were never processed.
      if (!(pollfd.revents & (POLLIN | POLLHUP | POLLERR)))
        continue;
      const int fd = pollfd.fd;
      std::string &buffer = recv_buffers[fd];
      char chunk[256];
      int valread = recv(fd, chunk, sizeof(chunk) - buffer.size(),
                         MSG_NOSIGNAL);
      if (valread <= 0) {
        // user close
        recv_buffers.erase(fd);
        erase_pollfd(fd);
        continue;
      }
      buffer.append(chunk, static_cast<size_t>(valread));
      if (buffer.size() < sizeof(RawPacket))
        continue; // partial packet; wait for the rest
      RawPacket pkt_in, pkt_out;
      memcpy(&pkt_in, buffer.data(), sizeof(pkt_in));
      buffer.clear();
      SLOG("[Lobby] recv fd=%d bytes=%d cmd=%u\n", fd, valread,
             static_cast<unsigned>(pkt_in.cmd));

      if (process_pkt(fd, &pkt_in, &pkt_out)) {
        // fd transferred to a game room
        recv_buffers.erase(fd);
        erase_pollfd(fd);
        continue;
      }
      if (pkt_out.cmd != CmdType::NO_MSG)
        send(fd, &pkt_out, 256, MSG_NOSIGNAL);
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
      // Room exists but is not accepting new players: the game has
      // already started (or the room is closing). A disconnected
      // player gets back in with their user token via LOGIN/rejoin.
      SLOG_WARN("[Lobby] ENTER_ROOM not accepting fd=%d room_id=%u\n", fd,
             r->room_id);
      memset(out, 0, sizeof(*out));
      NoteMsg *err = reinterpret_cast<NoteMsg *>(out);
      err->cmd = CmdType::ERROR_MSG;
      err->note = NoteType::PURE_TEXT;
      snprintf(err->ctrl_msg, sizeof(err->ctrl_msg),
               "Game already started. Use 'rejoin' with your user token "
               "if you were in this game.");
      return false;
    }

    SLOG_WARN("[Lobby] ENTER_ROOM rejected from fd=%d room_id=%u\n", fd,
           r->room_id);
    memset(out, 0, sizeof(*out));
    NoteMsg *err = reinterpret_cast<NoteMsg *>(out);
    err->cmd = CmdType::ERROR_MSG;
    err->note = NoteType::PURE_TEXT;
    snprintf(err->ctrl_msg, sizeof(err->ctrl_msg),
             "Room not found or wrong password.");
    return false;

  } else if (in->cmd == CmdType::LOGIN) {
    // Rejoin: the client presents the user token (user_id) it was
    // given when it joined a room. Look up that player's room and
    // hand the connection to it as a REJOIN_CONNECTION event. Tokens
    // are deregistered when the game ends, so an expired token (or
    // one from a finished game) finds no room.
    LoginMsg *login = (LoginMsg *)in;
    login->uuid[sizeof(login->uuid) - 1] = '\0';
    char *end = nullptr;
    long uid = std::strtol(login->uuid, &end, 10);
    std::shared_ptr<GameRoom> room;
    if (end != login->uuid && *end == '\0' && uid >= 0 && uid <= 65535) {
      room = ctx_->session_mgr_->get_room_by_uid(
          static_cast<uint16_t>(uid));
    }
    if (room && room->push_event({RoomEvent::REJOIN_CONNECTION, fd,
                                   static_cast<uint16_t>(uid)})) {
      SLOG("[Lobby] rejoin fd=%d uid=%ld\n", fd, uid);
      return true;
    }
    SLOG_WARN("[Lobby] rejoin rejected fd=%d token=<redacted>\n", fd);
    memset(out, 0, sizeof(*out));
    NoteMsg *err = reinterpret_cast<NoteMsg *>(out);
    err->cmd = CmdType::ERROR_MSG;
    err->note = NoteType::PURE_TEXT;
    snprintf(err->ctrl_msg, sizeof(err->ctrl_msg),
             "Invalid or expired rejoin token.");
    return false;
  } else if (in->cmd == CmdType::CREATE_ROOM) {
    RoomMsg *ro = (RoomMsg *)in;

    SLOG("[Lobby] CREATE_ROOM from fd=%d; min=%u max=%u rounds=%u "
           "diff=%d money=%u\n",
           fd, ro->room_set.min_users, ro->room_set.max_users,
           ro->room_set.rounds, ro->room_set.bid_target_amount_diff,
           ro->room_set.money);

    if (!check_room_rule(&ro->room_set)) {
      SLOG_WARN("[Lobby] CREATE_ROOM rejected from fd=%d: invalid room "
             "settings\n",
             fd);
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
    SLOG("[Lobby] creating room_id=%u\n", rid);

    // create a room
    auto rule = std::make_shared<RoomSetting>(ro->room_set);
    auto room = std::make_shared<GameRoom>(rid, rule, ctx_);
    SLOG("[Lobby] registering room_id=%u\n", rid);

    ctx_->session_mgr_->reg_room(rid, room);
    SLOG("[Lobby] starting room_id=%u fd=%d\n", rid, fd);

    // create a game room thread
    room->start();
    SLOG("[Lobby] room_id=%u started; sending transfer packets\n", rid);

    // push the first user
    bool success = room->push_event({RoomEvent::NORMMAL_CONNECTION, fd});

    // remove the user from lobby
    return true;
  }

  // nothing to do
  out->cmd = CmdType::NO_MSG;
  return false;
}

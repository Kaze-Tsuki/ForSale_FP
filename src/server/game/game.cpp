#include "game.hpp"
#include "../lobby/lobby.hpp"
#include "data/command.hpp"
#include "data/packet.hpp"
#include "data/status.hpp"
#include "room.hpp"
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <poll.h>
#include <ranges>
#include <sys/poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

void GameRoomThreadFactory(int owner_fd, std::shared_ptr<RoomSetting> rule,
                           ServerContext *ctx) {
  uint16_t room_id = ctx->session_mgr_->create_room_id();
  std::shared_ptr<GameRoom> gr =
      std::make_shared<GameRoom>(room_id, owner_fd, rule, ctx);
  ctx->session_mgr_->reg_room(room_id, gr);
  std::thread t{&GameRoom::run, gr};
  t.detach();
}

GameRoom::GameRoom(int room_id, int owner_fd, std::shared_ptr<RoomSetting> rule,
                   ServerContext *ctx)
    : config(rule), ctx_(ctx), room_id(room_id), owner_fd_(owner_fd) {
  // Room reg is done by lobby
  printf("[GameRoom][construct] room_id=%d owner_fd=%d\n", room_id, owner_fd);
  fflush(stdout);

  users.reserve(rule->max_users);

  users_size = 0;

  visible.store(config->is_private == 0);
}

GameRoom::~GameRoom() { stop(); }

void GameRoom::start() {
  printf("[GameRoom][start] room_id=%u owner_fd=%d\n", room_id, owner_fd_);
  fflush(stdout);
  auto self = shared_from_this();
  printf("[GameRoom][start] shared_from_this ok\n");
  fflush(stdout);
  register_user(owner_fd_);
  fds.push_back(pollfd{owner_fd_, POLLIN, 0});
  printf("[GameRoom][start] owner registered; poll fd=%d\n", owner_fd_);
  fflush(stdout);
  worker_ = std::thread([self]() { self->run(); });
  printf("[GameRoom][start] worker thread launched\n");
  fflush(stdout);
}

void GameRoom::stop() {
  if (running_.exchange(false)) {
    return;
  }
  if (worker_.joinable()) {
    worker_.join();
  }
}

void GameRoom::close_room() {
  // Deregister from ctx
  // send back to server
  stop();
  for (int i = 0; i < users_size; i++) {
    if (users[i].fd == 0)
      continue;
    ctx_->session_mgr_->deregister_user(users[i].user_id);
    ctx_->lobby_pool_->push_connection(
        RoomComm{RoomEvent::NORMMAL_CONNECTION, users[i].fd});
  }
  // deregister itself by remove from map
  ctx_->session_mgr_->destroy_room(room_id);
}

void GameRoom::handle_rejoin(int fd, int uid) {
  for (auto &status : users) {
    if (status.user_id == uid)
      status.fd = fd;
  }
  fds.push_back({fd, POLLIN, 0});
  // TODO: send current state
}

void GameRoom::run() {
  // handle fds & event queue events
  printf("[GameRoom][run] room_id=%u enter run loop\n", room_id);
  fflush(stdout);

  while (state.stage != GameStage::END && running_.load()) {
    while (!ev_qu_.is_empty()) {
      RoomComm msg = ev_qu_.get();
      printf("[GameRoom][run] room_id=%u event fd=%d type=%d\n", room_id,
             msg.connfd, static_cast<int>(msg.ev));
      fflush(stdout);
      if (msg.ev == RoomEvent::SHUTDOWN) {
        arbitrary_close();
        return;
      } else if (msg.ev == RoomEvent::NORMMAL_CONNECTION) {

        if (users_size >= config->max_users) {
          ctx_->lobby_pool_->push_connection(msg);
        } else {
          fds.push_back(pollfd{msg.connfd, POLLIN, 0});
          register_user(msg.connfd);
          NoteMsg pkt{CmdType::NOTIFY, NoteType::TRANSFER_ROOM, ""};
          send(msg.connfd, &pkt, 256, MSG_NOSIGNAL);
          RoomMsg r;
          r.room_id = room_id;
          r.cmd = CmdType::ENTER_ROOM;
          r.room_set = *config;

          toNetworkMsg((RawPacket *)&r);
          send(msg.connfd, &r, 256, MSG_NOSIGNAL);
        }
      } else if (msg.ev == RoomEvent::REJOIN_CONNECTION) {
        handle_rejoin(msg.connfd, msg.uid);
        // transfer
        NoteMsg pkt{CmdType::NOTIFY, NoteType::TRANSFER_ROOM, ""};
        send(msg.connfd, &pkt, 256, MSG_NOSIGNAL);
        // cur setting
        RoomMsg r;
        r.room_id = room_id;
        r.cmd = CmdType::ENTER_ROOM;
        r.room_set = *config;
        toNetworkMsg((RawPacket *)&r);
        send(msg.connfd, &r, 256, MSG_NOSIGNAL);
      }
    }
    // update every second
    int ret = poll(fds.data(), fds.size(), 1000);
    if (ret < 0) {
      // Record to logger
      break;
    }

    RawPacket pkt_in, pkt_out;
    if (ret == 0)
      if (state.stage == GameStage::END || state.stage == GameStage::WAITING)
        continue;
      else
        game(-1, &pkt_in, &pkt_out);

    for (int i = 0; i < fds.size(); ++i) {
      auto &fd = fds.at(i);
      if (!(fd.revents & (POLLIN | POLLHUP | POLLERR))) {
        continue;
      }

      int valread = recv(fd.fd, &pkt_in, 256, MSG_PEEK);
      if (valread == 0) {
        // User leave
        user_leave(i);
        fds.erase(fds.begin() + i);
        i--;
        continue;
      } else if (valread < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
          user_leave(i);
        }
        continue;
      } else if (valread < 256) {
        // packet fragmented read later
        continue;
      }

      // start to read
      valread = recv(fd.fd, &pkt_in, 256, 0);
      printf("[GameRoom][run] room_id=%u recv fd=%d bytes=%d cmd=%u\n",
             room_id, fd.fd, valread, static_cast<unsigned>(pkt_in.cmd));
      fflush(stdout);

      bool is_broadcast_pkt = false;
      if (pkt_in.cmd == CmdType::LEAVE_ROOM) {
        const int leaving_fd = fd.fd;
        const int user_idx = get_user(leaving_fd);
        if (user_idx >= 0) {
          ctx_->session_mgr_->deregister_user(users[user_idx].user_id);
          users.erase(users.begin() + user_idx);
          --users_size;
        }

        NoteMsg transfer{};
        transfer.cmd = CmdType::NOTIFY;
        transfer.note = NoteType::TRANSFER_LOBBY;
        send(leaving_fd, &transfer, sizeof(transfer), MSG_NOSIGNAL);

        fds.erase(fds.begin() + i);
        --i;
        ctx_->lobby_pool_->push_connection(
            RoomComm{RoomEvent::NORMMAL_CONNECTION, leaving_fd});
        if (fds.empty())
          ev_qu_.put({RoomEvent::SHUTDOWN});
        continue;
      } else if (pkt_in.cmd == CmdType::CHAT) {
        is_broadcast_pkt = true;
        chat_msg(fd.fd, &pkt_in, &pkt_out);
      } else if (state.stage == GameStage::WAITING)
        is_broadcast_pkt = preparing(fd.fd, &pkt_in, &pkt_out);
      else if (state.stage == GameStage::END) {
        // Notice that since thread hold one shared ptr to this obj
        // there is no UAF problem with self destroying
        // And close room should be handle call by game
        close_room();
        return;
      } else {
        is_broadcast_pkt = game(fd.fd, &pkt_in, &pkt_out);
      }

      if (pkt_out.cmd == CmdType::NO_MSG)
        continue;
      // start transitting
      if (is_broadcast_pkt)
        for (auto &x : fds)
          send(x.fd, &pkt_out, 256, MSG_NOSIGNAL);
      else
        send(fd.fd, &pkt_out, 256, MSG_NOSIGNAL);
    }
  }
}

std::shared_ptr<RoomSetting> GameRoom::get_config() { return config; }

bool GameRoom::preparing(int fd, RawPacket *in, RawPacket *out) {
  // 1. collecting ready status
  // 2. tranfer room status
  if (in->cmd == CmdType::ROOM_READY) {
    int idx = get_user(fd);
    if (idx < 0) {
      // log
      NoteMsg *t = (NoteMsg *)out;
      t->cmd = CmdType::NOTIFY;
      t->note = NoteType::PURE_TEXT;
      strcpy(t->ctrl_msg, "Something went wrong.");
      return false;
    }

    users[idx].money = config->money;
    out->cmd = CmdType::NO_MSG;
    bool all_prepared = true;
    for (auto &x : users) {
      all_prepared &= (x.money > 0);
    }
    if (!all_prepared)
      return false;

    init_game();
    out->cmd = CmdType::NO_MSG;
    return false;

  } else if (in->cmd == CmdType::LOGIN) {
    int idx = get_user(fd);
    LoginMsg *l = (LoginMsg *)in;
    l->name[50 - 1] = '\0';
    memcpy(users[idx].name, l->name, 50);
    // return uid
    l = (LoginMsg *)out;
    sprintf(l->uuid, "%d", users[idx].user_id);
    return false;
  }

  else {
    out->cmd = CmdType::ERROR_MSG;
    return false;
  }
}

bool GameRoom::game(int fd, RawPacket *in, RawPacket *out) {
  // TODO:
}

void GameRoom::chat_msg(int fd, RawPacket *in, RawPacket *out) {
  int user_idx = get_user(fd);
  memcpy(out, in, 256);
  ChatMsg *tmp = (ChatMsg *)out;
  memcpy(tmp->name, users[user_idx].name, 50);
}

void GameRoom::register_user(int fd) {
  printf("[GameRoom][register_user] before register fd=%d room_id=%u users=%u\n",
         fd, room_id, users_size);
  fflush(stdout);
  users.push_back({});
  users[users.size() - 1].fd = fd;
  users[users.size() - 1].user_id = ctx_->session_mgr_->create_user_id();
  printf("[GameRoom][register_user] created uid=%u fd=%d\n",
         users[users.size() - 1].user_id, fd);
  fflush(stdout);
  ctx_->session_mgr_->reg_user(users[users.size() - 1].user_id,
                               shared_from_this());
  users_size++;
  printf("[GameRoom][register_user] registered uid=%u; users=%u\n",
         users[users.size() - 1].user_id, users_size);
  fflush(stdout);
}

int16_t GameRoom::get_user(int fd) {
  for (int i = 0; i < users_size; i++) {
    if (users[i].fd == fd)
      return i;
  }
  return -1;
}

void GameRoom::user_leave(int idx) {
  // if in preparing stage, remove the one in users
  if (state.stage == GameStage::WAITING) {
    int user_idx = get_user(fds.at(idx).fd);
    if (user_idx != -1) {
      ctx_->session_mgr_->deregister_user(users[user_idx].user_id);
      users.erase(users.begin() + user_idx);
      users_size--;
    } else {
      // TODO: log
    }
  }
  // reove from fds
  int user_idx = get_user(fds.at(idx).fd);
  if (user_idx != -1)
    users[user_idx].fd = -1;
  fds.erase(fds.begin() + idx);

  if (fds.size() == 0)
    ev_qu_.put({RoomEvent::SHUTDOWN});
}

void GameRoom::arbitrary_close() {
  // inform all users
  RawPacket pkt{CmdType::SERVER_CLOSE, ""};
  for (auto &fd : fds) {
    if (fd.fd > 0)
      send(fd.fd, &pkt, 256, 0);
    close(fd.fd);
  }
}

void GameRoom::lock_queue() {
  is_accepting.store(false);
  // clear the reain item
  while (!ev_qu_.is_empty()) {
    auto x = ev_qu_.get();
    if (x.ev == RoomEvent::NORMMAL_CONNECTION) {
      ctx_->lobby_pool_->push_connection(x);
    } else if (x.ev == RoomEvent::SHUTDOWN) {
      arbitrary_close();
    }
  }
  return;
}

void GameRoom::init_game() {
  // TODO: setup game & users status
  // remember to change game stage
  // visible state should set to false, queue shall be locked
}

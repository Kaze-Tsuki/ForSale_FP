#include "game.hpp"
#include "../lobby/lobby.hpp"
#include "data/command.hpp"
#include "data/packet.hpp"
#include "data/status.hpp"
#include "room.hpp"
#include <arpa/inet.h>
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

namespace {
// local helpers
void send_rule(int fd, std::shared_ptr<RoomSetting> rule, uint16_t r_id) {
  RoomMsg pkt;
  pkt.cmd = CmdType::ENTER_ROOM;
  pkt.room_set = *rule;
  pkt.room_id = r_id;
  toNetworkMsg((RawPacket *)&pkt);
  send(fd, &pkt, 256, MSG_NOSIGNAL);
}
void send_transfer_room(int fd) {
  NoteMsg pkt{CmdType::NOTIFY, NoteType::TRANSFER_ROOM, ""};
  send(fd, &pkt, 256, MSG_NOSIGNAL);
}
// return if game stage startable
bool create_ready_msg(NoteMsg *pkt, int ready_users, int all_users,
                      int user_low_nound) {
  pkt->cmd = CmdType::NOTIFY;
  pkt->note = NoteType::PURE_TEXT;
  char *str = pkt->ctrl_msg;
  str +=
      sprintf(pkt->ctrl_msg, "User prepared: %d/%d\n", ready_users, all_users);
  if (ready_users < all_users) {
    sprintf(str, "Wait for other players to ready\n");
  } else if (ready_users == all_users && all_users < user_low_nound) {
    sprintf(str, "Not enough player to start the game\n");
  } else if (ready_users == all_users && all_users == user_low_nound) {
    // all done
    sprintf(str, "All players are ready, starting game\n");
    return true;
  }
  return false;
}
}; // namespace

void GameRoomThreadFactory(int first_user_fd, std::shared_ptr<RoomSetting> rule,
                           ServerContext *ctx) {
  uint16_t room_id = ctx->session_mgr_->create_room_id();
  std::shared_ptr<GameRoom> gr = std::make_shared<GameRoom>(room_id, rule, ctx);
  ctx->session_mgr_->reg_room(room_id, gr);

  gr->start();
}

GameRoom::GameRoom(int room_id, std::shared_ptr<RoomSetting> rule,
                   ServerContext *ctx)
    : config(rule), ctx_(ctx), room_id(room_id) {
  // Room reg is done by lobby
  printf("[GameRoom][construct] room_id=%d\n", room_id);
  fflush(stdout);

  users.reserve(rule->max_users);

  visible.store(config->is_private == 0);
}

GameRoom::~GameRoom() {
  stop();
  if (worker_.joinable())
    worker_.detach();
}

void GameRoom::start() {
  printf("[GameRoom][start] room_id=%u\n", room_id);
  fflush(stdout);
  auto self = shared_from_this();
  printf("[GameRoom][start] shared_from_this ok\n");
  fflush(stdout);

  // create thread worker
  worker_ = std::thread([self]() { self->run(); });
  printf("[GameRoom][start] worker thread launched\n");
  fflush(stdout);
}

void GameRoom::stop() {
  running_.store(false);
  if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
    worker_.join();
  }
}

void GameRoom::close_room(bool do_wait_thread) {
  // Deregister from ctx
  // send back to server
  if (do_wait_thread)
    stop();
  else
    running_.store(false);
  for (int i = 0; i < users.size(); i++) {
    ctx_->session_mgr_->deregister_user(users[i].user_id);
    if (users[i].fd > 0) {
      ctx_->lobby_pool_->push_connection(
          RoomComm{RoomEvent::NORMMAL_CONNECTION, users[i].fd});
    }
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
      if (msg.ev == RoomEvent::NORMMAL_CONNECTION) {

        if (users.size() >= config->max_users) {
          ctx_->lobby_pool_->push_connection(msg);
        } else {
          fds.push_back(pollfd{msg.connfd, POLLIN, 0});
          register_user(msg.connfd);

          send_transfer_room(msg.connfd);
          send_rule(msg.connfd, config, room_id);

          NoteMsg pkt;
          int prepared_count = 0;
          for (auto &x : users) {
            prepared_count += (x.money > 0);
          }

          create_ready_msg(&pkt, prepared_count, users.size(),
                           config->min_users);
          send(msg.connfd, &pkt, 256, MSG_NOSIGNAL);
        }
      } else if (msg.ev == RoomEvent::REJOIN_CONNECTION) {
        handle_rejoin(msg.connfd, msg.uid);

        send_transfer_room(msg.connfd);
        send_rule(msg.connfd, config, room_id);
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
        --i;
        if (fds.empty()) {
          state.stage = GameStage::END;
          break;
        }
        continue;
      } else if (valread < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
          user_leave(i);
          --i;
          if (fds.empty()) {
            state.stage = GameStage::END;
            break;
          }
        }
        continue;
      } else if (valread < 256) {
        // packet fragmented read later
        continue;
      }

      // start to read
      valread = recv(fd.fd, &pkt_in, 256, 0);
      printf("[GameRoom][run] room_id=%u recv fd=%d bytes=%d cmd=%u\n", room_id,
             fd.fd, valread, static_cast<unsigned>(pkt_in.cmd));
      fflush(stdout);

      bool is_broadcast_pkt = false;
      if (pkt_in.cmd == CmdType::LEAVE_ROOM) {
        const int leaving_fd = fd.fd;
        const int user_idx = get_user(leaving_fd);
        if (user_idx >= 0) {
          ctx_->session_mgr_->deregister_user(users[user_idx].user_id);
          users.erase(users.begin() + user_idx);
        }

        NoteMsg transfer{};
        transfer.cmd = CmdType::NOTIFY;
        transfer.note = NoteType::TRANSFER_LOBBY;
        send(leaving_fd, &transfer, sizeof(transfer), MSG_NOSIGNAL);

        fds.erase(fds.begin() + i);
        --i;
        ctx_->lobby_pool_->push_connection(
            RoomComm{RoomEvent::NORMMAL_CONNECTION, leaving_fd});
        if (fds.empty()) {
          state.stage = GameStage::END;
          break;
        }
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
        close_room(false);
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
  close_room(false);
}

std::shared_ptr<RoomSetting> GameRoom::get_config() { return config; }

bool GameRoom::preparing(int fd, RawPacket *in, RawPacket *out) {
  // 1. collecting ready status
  // 2. tranfer room status
  if (in->cmd == CmdType::ROOM_READY) {

    NoteMsg *t = (NoteMsg *)out;
    int idx = get_user(fd);
    if (idx < 0) {
      // log
      t->cmd = CmdType::NOTIFY;
      t->note = NoteType::PURE_TEXT;
      strcpy(t->ctrl_msg, "Something went wrong.");
      return false;
    }

    users[idx].money = config->money;

    int prepared_count = 0;
    for (auto &x : users) {
      prepared_count += (x.money > 0);
    }

    bool all_ready =
        create_ready_msg(t, prepared_count, users.size(), config->min_users);
    if (all_ready)
      init_game();

    return true;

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
  printf(
      "[GameRoom][register_user] before register fd=%d room_id=%u users=%lu\n",
      fd, room_id, users.size());
  fflush(stdout);
  users.push_back({});
  users[users.size() - 1].fd = fd;
  users[users.size() - 1].user_id = ctx_->session_mgr_->create_user_id();
  printf("[GameRoom][register_user] created uid=%u fd=%d\n",
         users[users.size() - 1].user_id, fd);
  fflush(stdout);
  ctx_->session_mgr_->reg_user(users[users.size() - 1].user_id,
                               shared_from_this());
  printf("[GameRoom][register_user] registered uid=%u; users=%lu\n",
         users[users.size() - 1].user_id, users.size());
  fflush(stdout);
}

int16_t GameRoom::get_user(int fd) {
  for (int i = 0; i < users.size(); i++) {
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
    } else {
      // TODO: log
    }
  }
  // reove from fds
  int user_idx = get_user(fds.at(idx).fd);
  if (user_idx != -1)
    users[user_idx].fd = -1;
  fds.erase(fds.begin() + idx);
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
    }
  }
  return;
}

void GameRoom::init_game() {
  // TODO: setup game & users status
  // remember to change game stage
  // visible state should set to false, queue shall be locked
}

#include "game.hpp"
#include "../lobby/lobby.hpp"
#include "data/command.hpp"
#include "data/packet.hpp"
#include "data/status.hpp"
#include <cerrno>
#include <cstring>
#include <memory>
#include <poll.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

void GameRoomThreadFactory(int owner_fd, std::shared_ptr<RoomSetting> rule,
                           std::shared_ptr<ServerContext> ctx) {
  uint16_t room_id = ctx->session_mgr_->create_room_id();
  std::shared_ptr<GameRoom> gr =
      std::make_shared<GameRoom>(room_id, owner_fd, rule, ctx);
  ctx->session_mgr_->reg_room(room_id, gr);
  std::thread t{&GameRoom::run, gr};
  t.detach();
}

GameRoom::GameRoom(int room_id, int owner_fd, std::shared_ptr<RoomSetting> rule,
                   std::shared_ptr<ServerContext> ctx)
    : config(rule), ctx_(ctx), room_id(room_id) {
  // Room reg is done by lobby

  users.reserve(rule->max_users);

  users_size = 0;
  register_user(owner_fd, 0);
}

GameRoom::~GameRoom() = default;

void GameRoom::close_room() {
  // Deregister from ctx
  // send back to server
  for (int i = 0; i < users_size; i++) {
    if (users[i].fd == 0)
      continue;
    ctx_.lock()->session_mgr_->deregister_user(users[i].user_id);
    ctx_.lock()->lobby_pool_->push_connection(
        RoomComm{RoomEvent::NORMMAL_CONNECTION, users[i].fd});
  }
  // deregister itself by remove from map
  ctx_.lock()->session_mgr_->destroy_room(room_id);
}

void GameRoom::run() {
  // handle fds & event queue events

  while (1) {
    if (!ev_qu_.is_empty()) {
      RoomComm msg = ev_qu_.get();
      if (msg.ev == RoomEvent::SHUTDOWN) {
        arbitrary_close();
        return;
      } else if (msg.ev == RoomEvent::NORMMAL_CONNECTION) {
        fds.push_back(pollfd{msg.connfd, POLLIN, 0});
        // TODO: Register user & send register msg
        // add user to user_state
      }
      // TODO: Rejoin connection handling

      // update every second
      int ret = poll(fds.data(), fds.size(), 1000);
      if (ret < 0) {
        // Record to logger
        break;
      }
      if (ret == 0)
        continue;

      RawPacket pkt_in, pkt_out;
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

        bool is_broadcast_pkt = false;
        if (state.stage == GameStage::WAITING)
          is_broadcast_pkt = preparing(&pkt_in, &pkt_out);
        else if (state.stage == GameStage::END) {
          // Notice that since thread hold one shared ptr to this obj
          // there is no UAF problem with self destroying
          close_room();
          return;
        } else {
          is_broadcast_pkt = game(&pkt_in, &pkt_out);
        }

        // start transitting
        if (is_broadcast_pkt)
          for (auto &x : fds)
            send(x.fd, &pkt_out, 256, MSG_NOSIGNAL);
        else
          send(fd.fd, &pkt_out, 256, MSG_NOSIGNAL);
      }
    }
  }
}

bool GameRoom::preparing(RawPacket *in, RawPacket *out) {
  // TODO:
}

bool GameRoom::game(RawPacket *in, RawPacket *out) {
  // TODO:
}

void GameRoom::chat_msg(RawPacket *in, RawPacket *out) { memcpy(out, in, 256); }

void GameRoom::register_user(int fd, int user_no) {
  users[user_no].fd = fd;
  users[user_no].user_id = ctx_.lock()->session_mgr_->create_user_id();
  ctx_.lock()->session_mgr_->reg_user(users[user_no].user_id,
                                      shared_from_this());
  users_size++;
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
      ctx_.lock()->session_mgr_->deregister_user(users[user_idx].user_id);
      users.erase(users.begin() + user_idx);
      users_size--;
    } else {
      // TODO: log
    }
  }
  // reove from fds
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

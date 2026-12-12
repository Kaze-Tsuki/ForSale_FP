#include "game.hpp"
#include "server_log.hpp"
#include "../lobby/lobby.hpp"
#include "data/command.hpp"
#include "data/packet.hpp"
#include "data/status.hpp"
#include "room.hpp"
#include "rule/rule.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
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
void send_transfer_game(int fd) {
  NoteMsg pkt{CmdType::NOTIFY, NoteType::TRANSFER_GAME, ""};
  send(fd, &pkt, 256, MSG_NOSIGNAL);
}
// Distribute the rejoin token: the user_id assigned at registration,
// sent as a decimal string in LoginMsg::uuid. The client saves it in
// its config and presents it in the lobby to rejoin after disconnecting.
void send_token(int fd, uint16_t user_id) {
  LoginMsg pkt{};
  pkt.cmd = CmdType::LOGIN;
  snprintf(pkt.uuid, sizeof(pkt.uuid), "%u",
           static_cast<unsigned>(user_id));
  send(fd, &pkt, 256, MSG_NOSIGNAL);
}
void send_error_text(int fd, const char *msg) {
  NoteMsg pkt{};
  pkt.cmd = CmdType::ERROR_MSG;
  pkt.note = NoteType::PURE_TEXT;
  snprintf(pkt.ctrl_msg, sizeof(pkt.ctrl_msg), "%s", msg);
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
  } else if (ready_users == all_users && all_users >= user_low_nound) {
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
    : config(rule), ctx_(ctx), room_id(room_id), rng_(std::random_device{}()) {
  // Room reg is done by lobby
  SLOG("[GameRoom][construct] room_id=%d\n", room_id);

  users.reserve(rule->max_users);

  visible.store(config->is_private == 0);
}

GameRoom::~GameRoom() {
  stop();
  if (worker_.joinable())
    worker_.detach();
}

void GameRoom::start() {
  SLOG("[GameRoom][start] room_id=%u\n", room_id);
  auto self = shared_from_this();
  SLOG("[GameRoom][start] shared_from_this ok\n");

  // create thread worker
  worker_ = std::thread([self]() { self->run(); });
  SLOG("[GameRoom][start] worker thread launched\n");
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
  // Connections still queued (e.g. a rejoin that arrived as the game
  // ended) go back to the lobby instead of being stranded. Their
  // tokens were deregistered above, so they cannot rejoin again.
  while (!ev_qu_.is_empty()) {
    RoomComm msg = ev_qu_.get();
    ctx_->lobby_pool_->push_connection(
        RoomComm{RoomEvent::NORMMAL_CONNECTION, msg.connfd});
  }
  // deregister itself by remove from map
  ctx_->session_mgr_->destroy_room(room_id);
}

bool GameRoom::handle_rejoin(int fd, int uid) {
  int idx = -1;
  for (int i = 0; i < static_cast<int>(users.size()); ++i) {
    if (users[i].user_id == uid)
      idx = i;
  }
  if (idx < 0)
    return false;
  // This connection already belongs to a different player in the room.
  const int existing = get_user(fd);
  if (existing >= 0 && existing != idx)
    return false;

  // Replace any previous connection for this player so only the new
  // fd can act as them.
  const int old_fd = users[idx].fd;
  if (old_fd > 0 && old_fd != fd) {
    fds.erase(std::remove_if(fds.begin(), fds.end(),
                             [old_fd](const pollfd &entry) {
                               return entry.fd == old_fd;
                             }),
              fds.end());
    close(old_fd);
  }
  users[idx].fd = fd;
  bool in_poll_list = false;
  for (auto &entry : fds) {
    if (entry.fd == fd)
      in_poll_list = true;
  }
  if (!in_poll_list)
    fds.push_back({fd, POLLIN, 0});
  SLOG("[GameRoom][handle_rejoin] uid=%d rejoined room_id=%u fd=%d\n", uid,
         room_id, fd);
  return true;
}

void GameRoom::run() {
  // handle fds & event queue events
  SLOG("[GameRoom][run] room_id=%u enter run loop\n", room_id);

  while (state.stage != GameStage::END && running_.load()) {
    while (!ev_qu_.is_empty()) {
      RoomComm msg = ev_qu_.get();
      if (msg.ev == RoomEvent::NORMMAL_CONNECTION) {

        if (get_user(msg.connfd) >= 0) {
          // Duplicate ENTER_ROOM for a connection already in this room:
          // ignore it instead of creating a ghost player.
          SLOG_WARN("[GameRoom][run] duplicate connection fd=%d ignored\n",
                 msg.connfd);
        } else if (state.stage != GameStage::WAITING) {
          // ENTER_ROOM after the game has started: new players cannot
          // join mid-game (their index would fall outside the per-game
          // arrays). Send them back to the lobby; only a rejoin token
          // gets a disconnected player back in.
          send_error_text(msg.connfd,
                          "Game already started. Use 'rejoin' with your "
                          "user token if you were in this game.");
          ctx_->lobby_pool_->push_connection(msg);
        } else if (users.size() >= config->max_users) {
          send_error_text(msg.connfd, "Room is full.");
          ctx_->lobby_pool_->push_connection(msg);
        } else {
          fds.push_back(pollfd{msg.connfd, POLLIN, 0});
          register_user(msg.connfd);

          send_transfer_room(msg.connfd);
          send_rule(msg.connfd, config, room_id);
          send_token(msg.connfd, users.back().user_id);

          NoteMsg pkt;
          create_ready_msg(&pkt, prepared_count(), users.size(),
                           config->min_users);
          send(msg.connfd, &pkt, 256, MSG_NOSIGNAL);
        }
      } else if (msg.ev == RoomEvent::REJOIN_CONNECTION) {
        if (handle_rejoin(msg.connfd, msg.uid)) {
          send_transfer_room(msg.connfd);
          send_rule(msg.connfd, config, room_id);
          send_token(msg.connfd, static_cast<uint16_t>(msg.uid));
          if (state.stage == GameStage::BID_PROPERTY ||
              state.stage == GameStage::BID_CHECK) {
            send_transfer_game(msg.connfd);
            char text[254];
            const int idx = get_user(msg.connfd);
            snprintf(text, sizeof(text), "%s rejoined the game.",
                     idx >= 0 ? users[idx].name : "A player");
            broadcast_text(text);
            send_game_state();
          } else if (state.stage == GameStage::WAITING) {
            NoteMsg pkt;
            create_ready_msg(&pkt, prepared_count(), users.size(),
                             config->min_users);
            send(msg.connfd, &pkt, 256, MSG_NOSIGNAL);
          }
        } else {
          send_error_text(msg.connfd,
                          "Invalid or expired rejoin token.");
          ctx_->lobby_pool_->push_connection(
              RoomComm{RoomEvent::NORMMAL_CONNECTION, msg.connfd});
        }
      }
    }
    // Poll players plus the wake fd, so join/rejoin events are handled
    // immediately instead of after the 1s timeout. The wake fd stays
    // out of `fds`, which broadcasts iterate over.
    std::vector<struct pollfd> poll_set = fds;
    poll_set.push_back(wake_pollfd());
    int ret = poll(poll_set.data(), poll_set.size(), 1000);
    if (ret > 0 && (poll_set.back().revents & POLLIN))
      drain_wake();
    if (ret < 0) {
      // Record to logger
      break;
    }

    RawPacket pkt_in{}, pkt_out{};
    if (ret == 0) {
      if (state.stage == GameStage::END || state.stage == GameStage::WAITING)
        continue;
      pkt_out.cmd = CmdType::NO_MSG;
      bool is_broadcast_timeout = game(-1, &pkt_in, &pkt_out);
      if (pkt_out.cmd != CmdType::NO_MSG && is_broadcast_timeout) {
        for (auto &x : fds)
          send(x.fd, &pkt_out, 256, MSG_NOSIGNAL);
      }
      continue;
    }

    // Iterate the poll snapshot; fds itself shrinks as players leave,
    // so the index into fds is looked up by fd value each time
    // (snapshot indices no longer match fds after a removal).
    for (int i = 0; i + 1 < static_cast<int>(poll_set.size()); ++i) {
      if (!(poll_set[i].revents & (POLLIN | POLLHUP | POLLERR))) {
        continue;
      }
      const int connfd = poll_set[i].fd;
      int idx = -1;
      for (int j = 0; j < static_cast<int>(fds.size()); ++j) {
        if (fds[j].fd == connfd) {
          idx = j;
          break;
        }
      }
      if (idx < 0)
        continue; // already removed earlier in this batch

      int valread = recv(connfd, &pkt_in, 256, MSG_PEEK);
      if (valread == 0) {
        // User leave
        user_leave(idx);
        if (fds.empty()) {
          state.stage = GameStage::END;
          break;
        }
        continue;
      } else if (valread < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
          user_leave(idx);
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
      valread = recv(connfd, &pkt_in, 256, 0);
      SLOG("[GameRoom][run] room_id=%u recv fd=%d bytes=%d cmd=%u\n", room_id,
             connfd, valread, static_cast<unsigned>(pkt_in.cmd));

      pkt_out = {};
      pkt_out.cmd = CmdType::NO_MSG;
      bool is_broadcast_pkt = false;
      if (pkt_in.cmd == CmdType::LEAVE_ROOM) {
        const int leaving_fd = connfd;
        user_leave(idx);

        NoteMsg transfer{};
        transfer.cmd = CmdType::NOTIFY;
        transfer.note = NoteType::TRANSFER_LOBBY;
        send(leaving_fd, &transfer, sizeof(transfer), MSG_NOSIGNAL);

        ctx_->lobby_pool_->push_connection(
            RoomComm{RoomEvent::NORMMAL_CONNECTION, leaving_fd});
        if (fds.empty()) {
          state.stage = GameStage::END;
          break;
        }
        continue;
      } else if (pkt_in.cmd == CmdType::CHAT) {
        is_broadcast_pkt = true;
        chat_msg(connfd, &pkt_in, &pkt_out);
      } else if (state.stage == GameStage::WAITING)
        is_broadcast_pkt = preparing(connfd, &pkt_in, &pkt_out);
      else if (state.stage == GameStage::END) {
        // Notice that since thread hold one shared ptr to this obj
        // there is no UAF problem with self destroying
        // And close room should be handle call by game
        close_room(false);
        return;
      } else {
        is_broadcast_pkt = game(connfd, &pkt_in, &pkt_out);
      }

      if (pkt_out.cmd == CmdType::NO_MSG)
        continue;
      // start transitting
      if (is_broadcast_pkt)
        for (auto &x : fds)
          send(x.fd, &pkt_out, 256, MSG_NOSIGNAL);
      else
        send(connfd, &pkt_out, 256, MSG_NOSIGNAL);
    }

    if (running_.load() && (state.stage == GameStage::BID_PROPERTY ||
                            state.stage == GameStage::BID_CHECK)) {
      pkt_out = {};
      pkt_out.cmd = CmdType::NO_MSG;
      bool is_broadcast_timeout = game(-1, &pkt_in, &pkt_out);
      if (pkt_out.cmd != CmdType::NO_MSG && is_broadcast_timeout) {
        for (auto &x : fds)
          send(x.fd, &pkt_out, 256, MSG_NOSIGNAL);
      }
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

    player_ready[idx] = true;

    bool all_ready = create_ready_msg(t, prepared_count(), users.size(),
                                      config->min_users);
    if (all_ready) {
      init_game();
      out->cmd = CmdType::NO_MSG;
    }

    return true;

  } else if (in->cmd == CmdType::LOGIN) {
    int idx = get_user(fd);
    if (idx < 0) {
      set_error(out, "User not registered in room.");
      return false;
    }
    LoginMsg *l = (LoginMsg *)in;
    l->name[50 - 1] = '\0';
    memcpy(users[idx].name, l->name, 50);
    // return uid
    memset(out, 0, sizeof(*out));
    l = (LoginMsg *)out;
    l->cmd = CmdType::LOGIN;
    sprintf(l->uuid, "%d", users[idx].user_id);
    return false;
  }

  else {
    set_error(out, "Invalid command while waiting in room.");
    return false;
  }
}

bool GameRoom::game(int fd, RawPacket *in, RawPacket *out) {
  out->cmd = CmdType::NO_MSG;

  if (fd == -1) {
    if (state.stage == GameStage::BID_PROPERTY) {
      bool changed = false;
      if (state.waiting_user < users.size() &&
          users[state.waiting_user].fd <= 0) {
        skip_disconnected_turns();
        changed = true;
      } else if (std::time(nullptr) - state.start_time >= state.wait_time) {
        if (state.waiting_user < users.size()) {
          pass_one_player(state.waiting_user, true);
          skip_disconnected_turns();
          changed = true;
        }
      }
      if (changed)
        send_game_state();
    } else if (state.stage == GameStage::BID_CHECK) {
      bool changed = false;
      auto_select_disconnected_checks();
      if (std::time(nullptr) - state.start_time >= state.wait_time) {
        for (uint8_t i = 0; i < users.size(); ++i) {
          if (player_chosen_property[i] == -1) {
            int16_t lowest = lowest_owned_property(i);
            if (lowest >= 0) {
              remove_property(users[i].hold_property,
                              static_cast<uint8_t>(lowest));
              player_chosen_property[i] = lowest;
              char msg[254];
              snprintf(msg, sizeof(msg),
                       "%s timed out and auto-played property %d.",
                       users[i].name, static_cast<int>(lowest));
              broadcast_text(msg);
              changed = true;
            }
          }
        }
      }
      if (all_checks_submitted()) {
        resolve_check_round();
        changed = true;
      }
      if (changed)
        send_game_state();
    }
    return false;
  }

  if (state.stage == GameStage::BID_PROPERTY) {
    return handle_bid_property(fd, in, out);
  }
  if (state.stage == GameStage::BID_CHECK) {
    return handle_bid_check(fd, in, out);
  }

  set_error(out, "Game is not in an active bidding stage.");
  return false;
}

void GameRoom::chat_msg(int fd, RawPacket *in, RawPacket *out) {
  int user_idx = get_user(fd);
  memcpy(out, in, 256);
  ChatMsg *tmp = (ChatMsg *)out;
  if (user_idx >= 0)
    memcpy(tmp->name, users[user_idx].name, 50);
  else
    snprintf(tmp->name, sizeof(tmp->name), "unknown");
}

int GameRoom::prepared_count() const {
  int count = 0;
  for (bool ready : player_ready)
    count += ready;
  return count;
}

bool GameRoom::register_user(int fd) {
  if (get_user(fd) >= 0)
    return false;
  SLOG(
      "[GameRoom][register_user] before register fd=%d room_id=%u users=%lu\n",
      fd, room_id, users.size());
  users.push_back({});
  player_ready.push_back(false);
  users[users.size() - 1].fd = fd;
  users[users.size() - 1].user_id = ctx_->session_mgr_->create_user_id();
  SLOG("[GameRoom][register_user] created uid=%u fd=%d\n",
         users[users.size() - 1].user_id, fd);
  ctx_->session_mgr_->reg_user(users[users.size() - 1].user_id,
                               shared_from_this());
  SLOG("[GameRoom][register_user] registered uid=%u; users=%lu\n",
         users[users.size() - 1].user_id, users.size());
  return true;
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
      char msg[150];
      sprintf(msg, "%s leave the room.", users[user_idx].name);
      broadcast_text(msg);

      ctx_->session_mgr_->deregister_user(users[user_idx].user_id);
      users.erase(users.begin() + user_idx);
      player_ready.erase(player_ready.begin() + user_idx);
      // check ready
      NoteMsg t;
      bool all_ready = create_ready_msg(&t, prepared_count(), users.size(),
                                        config->min_users);
      for (auto user : users) {
        send(user.fd, &t, 256, MSG_NOSIGNAL);
      }
      if (all_ready)
        init_game();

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
  const size_t num_users = users.size();
  if (num_users == 0)
    return;

  lock_queue();
  visible.store(false);

  for (auto &user : users) {
    user.money = config->money;
    memset(user.hold_property, 0, sizeof(user.hold_property));
  }

  player_bids.assign(num_users, 0);
  player_passed.assign(num_users, false);
  player_chosen_property.assign(num_users, -1);
  cash_after_phase1.assign(num_users, 0);

  // Build and shuffle property deck (default 1..30, expanded if custom config
  // needs more)
  const int cards_wanted =
      static_cast<int>(num_users) + config->bid_target_amount_diff;
  const size_t prop_per_round = static_cast<size_t>(
      std::clamp(cards_wanted, 1, static_cast<int>(MAX_TABLE_CARDS)));
  const size_t prop_needed = prop_per_round * config->rounds;
  const size_t prop_pool_size =
      std::min<size_t>(256, std::max<size_t>(30, prop_needed));

  property_deck.clear();
  property_deck.reserve(prop_pool_size);
  if (prop_pool_size <= 255) {
    for (size_t v = 1; v <= prop_pool_size; ++v)
      property_deck.push_back(static_cast<uint8_t>(v));
  } else {
    for (size_t v = 0; v < 256; ++v)
      property_deck.push_back(static_cast<uint8_t>(v));
  }
  std::shuffle(property_deck.begin(), property_deck.end(), rng_);
  if (property_deck.size() > prop_needed)
    property_deck.resize(prop_needed);

  // Build and shuffle check deck (custom check_deck[51] if non-zero, else
  // standard 30 cards)
  check_deck.clear();
  bool has_custom_checks = false;
  for (uint8_t count : config->check_deck) {
    if (count > 0) {
      has_custom_checks = true;
      break;
    }
  }

  const size_t check_needed = num_users * config->rounds;
  if (has_custom_checks) {
    for (size_t v = 0; v < sizeof(config->check_deck); ++v) {
      for (uint8_t c = 0; c < config->check_deck[v]; ++c)
        check_deck.push_back(static_cast<uint8_t>(v));
    }
  } else {
    static constexpr uint8_t kStandardChecks[] = {
        0, 0, 2, 2,  3,  3,  4,  4,  5,  5,  6,  6,  7,  7,  8,
        8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15};
    while (check_deck.size() < std::max<size_t>(30, check_needed)) {
      check_deck.insert(check_deck.end(), std::begin(kStandardChecks),
                        std::end(kStandardChecks));
    }
  }
  std::shuffle(check_deck.begin(), check_deck.end(), rng_);
  if (check_deck.size() > check_needed)
    check_deck.resize(check_needed);

  state.stage = GameStage::BID_PROPERTY;
  state.cur_round = 1;
  state.cur_users = static_cast<uint8_t>(num_users);
  state.wait_time = 30;
  std::uniform_int_distribution<int> start_dist(0, static_cast<int>(num_users) -
                                                       1);
  round_start_user = static_cast<uint8_t>(start_dist(rng_));

  deal_property_round();

  NoteMsg start_note{};
  start_note.cmd = CmdType::NOTIFY;
  start_note.note = NoteType::TRANSFER_GAME;
  for (auto &x : fds) {
    if (x.fd > 0)
      send(x.fd, &start_note, sizeof(start_note), MSG_NOSIGNAL);
  }

  char msg[254];
  snprintf(
      msg, sizeof(msg),
      "Game started! Phase 1: Property auction (%u rounds, %llds per turn).",
      static_cast<unsigned>(config->rounds),
      static_cast<long long>(state.wait_time));
  broadcast_text(msg);
  send_game_state();

  SLOG("[GameRoom][init_game] room_id=%u started players=%zu rounds=%u\n",
         room_id, num_users, config->rounds);
}

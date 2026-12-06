#include "game.hpp"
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
    : config(rule), ctx_(ctx), room_id(room_id),
      rng_(std::random_device{}()) {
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

      pkt_out = {};
      pkt_out.cmd = CmdType::NO_MSG;
      bool is_broadcast_pkt = false;
      if (pkt_in.cmd == CmdType::LEAVE_ROOM) {
        const int leaving_fd = fd.fd;
        user_leave(i);
        --i;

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

    if (running_.load() &&
        (state.stage == GameStage::BID_PROPERTY ||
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

    users[idx].money = config->money;

    int prepared_count = 0;
    for (auto &x : users) {
      prepared_count += (x.money > 0);
    }

    bool all_ready =
        create_ready_msg(t, prepared_count, users.size(), config->min_users);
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
          if (player_chosen_property[i] < 0) {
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

uint8_t GameRoom::next_active_player(uint8_t from_idx) const {
  const size_t n = users.size();
  for (size_t offset = 1; offset <= n; ++offset) {
    uint8_t candidate = static_cast<uint8_t>((from_idx + offset) % n);
    if (candidate < player_passed.size() && !player_passed[candidate])
      return candidate;
  }
  return from_idx;
}

size_t GameRoom::count_active_players() const {
  size_t count = 0;
  for (bool passed : player_passed) {
    if (!passed)
      ++count;
  }
  return count;
}

void GameRoom::deal_check_round() {
  table_cards.clear();
  const size_t cards_per_round =
      std::min<size_t>(users.size(), MAX_TABLE_CARDS);
  const size_t deal_count = std::min(cards_per_round, check_deck.size());
  for (size_t i = 0; i < deal_count; ++i) {
    table_cards.push_back(check_deck.back());
    check_deck.pop_back();
  }
  std::sort(table_cards.begin(), table_cards.end());

  std::fill(player_bids.begin(), player_bids.end(), 0);
  std::fill(player_passed.begin(), player_passed.end(), false);
  std::fill(player_chosen_property.begin(), player_chosen_property.end(), -1);
  state.highest_bid = 0;
  state.waiting_user = 0xFF;
  state.start_time = static_cast<int64_t>(std::time(nullptr));
}

void GameRoom::resolve_property_round(uint8_t winner_idx) {
  uint8_t won_card = 0;
  if (!table_cards.empty()) {
    won_card = table_cards.back();
    table_cards.pop_back();
    add_property(users[winner_idx].hold_property, won_card);
  }

  const uint8_t paid = player_bids[winner_idx];
  if (users[winner_idx].money >= paid)
    users[winner_idx].money -= paid;
  else
    users[winner_idx].money = 0;

  round_start_user = winner_idx;

  char msg[254];
  snprintf(msg, sizeof(msg),
           "%s won the round and took property %u (paid %u).",
           users[winner_idx].name, static_cast<unsigned>(won_card),
           static_cast<unsigned>(paid));
  broadcast_text(msg);

  if (state.cur_round < config->rounds) {
    ++state.cur_round;
    deal_property_round();
    snprintf(msg, sizeof(msg), "Phase 1 - Round %u/%u started.",
             static_cast<unsigned>(state.cur_round),
             static_cast<unsigned>(config->rounds));
    broadcast_text(msg);
  } else {
    for (size_t i = 0; i < users.size(); ++i)
      cash_after_phase1[i] = users[i].money;

    state.stage = GameStage::BID_CHECK;
    state.cur_round = 1;
    deal_check_round();
    snprintf(msg, sizeof(msg),
             "Phase 2 started! Sell properties for checks (%u rounds, %llds timeout).",
             static_cast<unsigned>(config->rounds),
             static_cast<long long>(state.wait_time));
    broadcast_text(msg);
  }
}

bool GameRoom::pass_one_player(uint8_t idx, bool is_timeout) {
  uint8_t won_card = 0;
  if (!table_cards.empty()) {
    won_card = table_cards.front();
    table_cards.erase(table_cards.begin());
    add_property(users[idx].hold_property, won_card);
  }

  const uint8_t paid = player_bids[idx] / 2;
  if (users[idx].money >= paid)
    users[idx].money -= paid;
  else
    users[idx].money = 0;

  player_passed[idx] = true;
  player_bids[idx] = 0;

  char msg[254];
  snprintf(msg, sizeof(msg), "%s %s and took property %u (paid %u).",
           users[idx].name, is_timeout ? "timed out (auto-pass)" : "passed",
           static_cast<unsigned>(won_card), static_cast<unsigned>(paid));
  broadcast_text(msg);

  if (count_active_players() <= 1) {
    uint8_t winner_idx = next_active_player(idx);
    resolve_property_round(winner_idx);
    return true;
  }

  state.waiting_user = next_active_player(idx);
  state.start_time = static_cast<int64_t>(std::time(nullptr));
  return false;
}

void GameRoom::skip_disconnected_turns() {
  while (state.stage == GameStage::BID_PROPERTY &&
         state.waiting_user < users.size() &&
         users[state.waiting_user].fd <= 0 && !fds.empty()) {
    pass_one_player(state.waiting_user, true);
  }
}

bool GameRoom::handle_bid_property(int fd, RawPacket *in, RawPacket *out) {
  int16_t idx = get_user(fd);
  if (idx < 0) {
    set_error(out, "Player not found in room.");
    return false;
  }
  if (in->cmd != CmdType::BID_PRICE) {
    set_error(out, "Use 'bid <price>' or 'pass' during property bidding.");
    return false;
  }
  if (static_cast<uint8_t>(idx) != state.waiting_user) {
    set_error(out, "It is not your turn.");
    return false;
  }
  if (player_passed[idx]) {
    set_error(out, "You have already passed this round.");
    return false;
  }

  const BidMsg *bid = reinterpret_cast<const BidMsg *>(in);
  if (bid->bid_result == 1 || bid->money <= 0) {
    pass_one_player(static_cast<uint8_t>(idx), false);
    skip_disconnected_turns();
    send_game_state();
    out->cmd = CmdType::NO_MSG;
    return false;
  }

  const uint32_t amount = static_cast<uint32_t>(bid->money);
  if (amount <= state.highest_bid) {
    set_error(out, "Bid must be higher than the current highest bid.");
    return false;
  }
  if (amount > users[idx].money) {
    set_error(out, "Insufficient money for this bid.");
    return false;
  }

  player_bids[idx] = static_cast<uint8_t>(amount);
  state.highest_bid = static_cast<uint8_t>(amount);
  state.waiting_user = next_active_player(static_cast<uint8_t>(idx));
  state.start_time = static_cast<int64_t>(std::time(nullptr));

  char msg[254];
  snprintf(msg, sizeof(msg), "%s bid %u.", users[idx].name,
           static_cast<unsigned>(amount));
  broadcast_text(msg);

  skip_disconnected_turns();
  send_game_state();
  out->cmd = CmdType::NO_MSG;
  return false;
}

int16_t GameRoom::lowest_owned_property(uint8_t idx) const {
  if (idx >= users.size())
    return -1;
  for (int card = 0; card < 256; ++card) {
    if (has_property(users[idx].hold_property, static_cast<uint8_t>(card)))
      return static_cast<int16_t>(card);
  }
  return -1;
}

void GameRoom::auto_select_disconnected_checks() {
  for (uint8_t i = 0; i < users.size(); ++i) {
    if (users[i].fd <= 0 && player_chosen_property[i] < 0) {
      int16_t lowest = lowest_owned_property(i);
      if (lowest >= 0) {
        remove_property(users[i].hold_property, static_cast<uint8_t>(lowest));
        player_chosen_property[i] = lowest;
      }
    }
  }
}

bool GameRoom::all_checks_submitted() const {
  for (uint8_t i = 0; i < users.size(); ++i) {
    if (player_chosen_property[i] < 0 && lowest_owned_property(i) >= 0)
      return false;
  }
  return true;
}

void GameRoom::resolve_check_round() {
  struct PlayEntry {
    uint8_t player_idx;
    uint8_t property_card;
  };
  std::vector<PlayEntry> entries;
  entries.reserve(users.size());
  for (uint8_t i = 0; i < users.size(); ++i) {
    if (player_chosen_property[i] >= 0) {
      entries.push_back(
          {i, static_cast<uint8_t>(player_chosen_property[i])});
    }
  }

  std::sort(entries.begin(), entries.end(),
            [](const PlayEntry &a, const PlayEntry &b) {
              if (a.property_card != b.property_card)
                return a.property_card > b.property_card;
              return a.player_idx < b.player_idx;
            });

  char msg[254];
  snprintf(msg, sizeof(msg), "Phase 2 - Round %u/%u results:",
           static_cast<unsigned>(state.cur_round),
           static_cast<unsigned>(config->rounds));
  broadcast_text(msg);

  for (size_t rank = 0; rank < entries.size(); ++rank) {
    const uint8_t p_idx = entries[rank].player_idx;
    const uint8_t prop = entries[rank].property_card;
    uint8_t check_val = 0;
    if (rank < table_cards.size()) {
      check_val = table_cards[table_cards.size() - 1 - rank];
    }
    users[p_idx].money += check_val;

    snprintf(msg, sizeof(msg),
             "  %s played property %u -> won check %u (money=%u)",
             users[p_idx].name, static_cast<unsigned>(prop),
             static_cast<unsigned>(check_val),
             static_cast<unsigned>(users[p_idx].money));
    broadcast_text(msg);
  }

  if (state.cur_round < config->rounds) {
    ++state.cur_round;
    deal_check_round();
    snprintf(msg, sizeof(msg),
             "Phase 2 - Round %u/%u started. Submit a property with 'sell <property>'.",
             static_cast<unsigned>(state.cur_round),
             static_cast<unsigned>(config->rounds));
    broadcast_text(msg);
  } else {
    finish_game();
  }
}

void GameRoom::finish_game() {
  table_cards.clear();
  std::fill(player_bids.begin(), player_bids.end(), 0);
  std::fill(player_passed.begin(), player_passed.end(), false);
  std::fill(player_chosen_property.begin(), player_chosen_property.end(), -1);
  state.highest_bid = 0;
  state.waiting_user = 0xFF;
  state.stage = GameStage::END;

  std::vector<uint8_t> ranking(users.size());
  for (size_t i = 0; i < users.size(); ++i)
    ranking[i] = static_cast<uint8_t>(i);

  std::sort(ranking.begin(), ranking.end(), [this](uint8_t a, uint8_t b) {
    if (users[a].money != users[b].money)
      return users[a].money > users[b].money;
    if (cash_after_phase1[a] != cash_after_phase1[b])
      return cash_after_phase1[a] > cash_after_phase1[b];
    return a < b;
  });

  broadcast_text("=== GAME OVER - Final Rankings ===");
  char msg[254];
  for (size_t rank = 0; rank < ranking.size(); ++rank) {
    const uint8_t idx = ranking[rank];
    const uint32_t total = users[idx].money;
    const uint32_t phase1_cash = cash_after_phase1[idx];
    const uint32_t checks_sum =
        (total >= phase1_cash) ? (total - phase1_cash) : 0;
    snprintf(msg, sizeof(msg),
             "  #%zu %s: total=%u (Phase1 cash=%u + checks=%u)", rank + 1,
             users[idx].name, static_cast<unsigned>(total),
             static_cast<unsigned>(phase1_cash),
             static_cast<unsigned>(checks_sum));
    broadcast_text(msg);
  }

  if (!ranking.empty()) {
    const uint8_t winner = ranking.front();
    snprintf(msg, sizeof(msg), "Winner: %s with score %u!",
             users[winner].name, static_cast<unsigned>(users[winner].money));
    broadcast_text(msg);
  }

  printf("[GameRoom][finish_game] room_id=%u transitioned to END\n", room_id);
  fflush(stdout);
}

bool GameRoom::handle_bid_check(int fd, RawPacket *in, RawPacket *out) {
  int16_t idx = get_user(fd);
  if (idx < 0) {
    set_error(out, "Player not found in room.");
    return false;
  }
  if (in->cmd != CmdType::BID_PROPERTY) {
    set_error(out, "Use 'sell <property>' during the check phase.");
    return false;
  }
  if (player_chosen_property[idx] >= 0) {
    set_error(out, "You have already submitted a property this round.");
    return false;
  }

  const BidMsg *bid = reinterpret_cast<const BidMsg *>(in);
  if (bid->property < 0) {
    set_error(out, "Invalid property card.");
    return false;
  }
  const uint8_t card_id = static_cast<uint8_t>(bid->property);
  if (!has_property(users[idx].hold_property, card_id)) {
    set_error(out, "You do not own that property card.");
    return false;
  }

  remove_property(users[idx].hold_property, card_id);
  player_chosen_property[idx] = card_id;

  char msg[254];
  snprintf(msg, sizeof(msg), "%s locked in a property for this round.",
           users[idx].name);
  broadcast_text(msg);

  auto_select_disconnected_checks();
  if (all_checks_submitted()) {
    resolve_check_round();
  }
  send_game_state();
  out->cmd = CmdType::NO_MSG;
  return false;
}

void GameRoom::set_error(RawPacket *out, const char *msg) {
  memset(out, 0, sizeof(*out));
  NoteMsg *err = reinterpret_cast<NoteMsg *>(out);
  err->cmd = CmdType::ERROR_MSG;
  err->note = NoteType::PURE_TEXT;
  snprintf(err->ctrl_msg, sizeof(err->ctrl_msg), "%s", msg);
}

void GameRoom::broadcast_text(const char *msg) {
  NoteMsg note{};
  note.cmd = CmdType::NOTIFY;
  note.note = NoteType::PURE_TEXT;
  snprintf(note.ctrl_msg, sizeof(note.ctrl_msg), "%s", msg);
  for (auto &x : fds) {
    if (x.fd > 0)
      send(x.fd, &note, sizeof(note), MSG_NOSIGNAL);
  }
}

void GameRoom::send_game_state() {
  GameStateMsg base{};
  base.cmd = CmdType::GAME_STATE;
  base.stage = state.stage;
  base.cur_round = state.cur_round;
  base.total_rounds = config->rounds;
  base.cur_users = static_cast<uint8_t>(
      std::min<size_t>(users.size(), MAX_GAME_PLAYERS));
  base.waiting_user =
      (state.stage == GameStage::BID_PROPERTY) ? state.waiting_user : 0xFF;
  base.highest_bid =
      (state.stage == GameStage::BID_PROPERTY) ? state.highest_bid : 0;

  base.table_count =
      static_cast<uint8_t>(std::min<size_t>(table_cards.size(), MAX_TABLE_CARDS));
  for (uint8_t i = 0; i < base.table_count; ++i) {
    base.table_cards[i] = table_cards[i];
  }

  for (uint8_t i = 0; i < base.cur_users; ++i) {
    auto &dst = base.players[i];
    const auto &src = users[i];
    memcpy(dst.name, src.name, sizeof(dst.name) - 1);
    dst.name[sizeof(dst.name) - 1] = '\0';
    dst.money = src.money;
    dst.current_bid =
        (state.stage == GameStage::BID_PROPERTY && i < player_bids.size())
            ? player_bids[i]
            : 0;

    uint8_t flags = 0;
    if (state.stage == GameStage::BID_PROPERTY && i < player_passed.size() &&
        player_passed[i]) {
      flags |= PLAYER_FLAG_DONE;
    } else if (state.stage == GameStage::BID_CHECK &&
               i < player_chosen_property.size() &&
               player_chosen_property[i] >= 0) {
      flags |= PLAYER_FLAG_DONE;
    }
    if (src.fd <= 0) {
      flags |= PLAYER_FLAG_DISCONNECTED;
    }
    dst.state_flags = flags;
  }

  for (uint8_t i = 0; i < base.cur_users; ++i) {
    if (users[i].fd <= 0)
      continue;
    GameStateMsg pkt = base;
    pkt.your_index = i;
    memcpy(pkt.your_properties, users[i].hold_property,
           sizeof(pkt.your_properties));
    toNetworkMsg(reinterpret_cast<RawPacket *>(&pkt));
    send(users[i].fd, &pkt, sizeof(pkt), MSG_NOSIGNAL);
  }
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

void GameRoom::deal_property_round() {
  table_cards.clear();
  const size_t cards_per_round = std::min<size_t>(
      users.size() + config->bid_target_amount_diff, MAX_TABLE_CARDS);
  const size_t deal_count = std::min(cards_per_round, property_deck.size());
  for (size_t i = 0; i < deal_count; ++i) {
    table_cards.push_back(property_deck.back());
    property_deck.pop_back();
  }
  std::sort(table_cards.begin(), table_cards.end());

  std::fill(player_bids.begin(), player_bids.end(), 0);
  std::fill(player_passed.begin(), player_passed.end(), false);
  state.highest_bid = 0;
  state.waiting_user = round_start_user;
  state.start_time = static_cast<int64_t>(std::time(nullptr));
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

  // Build and shuffle property deck (default 1..30, expanded if custom config needs more)
  const size_t prop_per_round = std::min<size_t>(
      num_users + config->bid_target_amount_diff, MAX_TABLE_CARDS);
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

  // Build and shuffle check deck (custom check_deck[51] if non-zero, else standard 30 cards)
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
        0, 0, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8,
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
  std::uniform_int_distribution<int> start_dist(0,
                                                static_cast<int>(num_users) - 1);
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
  snprintf(msg, sizeof(msg),
           "Game started! Phase 1: Property auction (%u rounds, %llds per turn).",
           static_cast<unsigned>(config->rounds),
           static_cast<long long>(state.wait_time));
  broadcast_text(msg);
  send_game_state();

  printf("[GameRoom][init_game] room_id=%u started players=%zu rounds=%u\n",
         room_id, num_users, config->rounds);
  fflush(stdout);
}

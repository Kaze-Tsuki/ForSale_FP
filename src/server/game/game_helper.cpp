// GameRoom helper implementations.
//
// Member functions of GameRoom that implement the bidding phases,
// game state broadcast and error reporting. Split out of game.cpp
// so the main loop and room lifecycle stay in one place.
#include "game.hpp"
#include "server_log.hpp"
#include "data/command.hpp"
#include "data/packet.hpp"
#include "data/status.hpp"
#include "rule/rule.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <poll.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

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

size_t GameRoom::count_property_holders() const {
  size_t count = 0;
  for (uint8_t i = 0; i < users.size(); ++i) {
    if (lowest_owned_property(i) >= 0)
      ++count;
  }
  return count;
}

void GameRoom::deal_check_round() {
  table_cards.clear();
  // Flip only as many checks as there are players who can actually
  // sell this round (hold at least one property). With a negative
  // bid_target_amount_diff some players hold nothing; flipping a
  // check for them would hand sellers the highest checks for free.
  // A holder who passes still wins nothing, leaving the lowest
  // check unclaimed.
  const size_t cards_per_round =
      std::min<size_t>(count_property_holders(), MAX_TABLE_CARDS);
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

    if (count_property_holders() == 0) {
      broadcast_text("No properties remain to sell. Ending the game early.");
      finish_game();
      return;
    }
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
  // With a negative bid_target_amount_diff there are fewer properties
  // than players. A passer may only take the lowest property once the
  // remaining properties cover every still-active player (including
  // the eventual round winner); before that, passing leaves
  // empty-handed and costs nothing, so early passers cannot drain
  // the table and leave the winner paying for no property.
  const bool take_card = table_cards.size() >= count_active_players();

  uint8_t won_card = 0;
  if (take_card) {
    won_card = table_cards.front();
    table_cards.erase(table_cards.begin());
    add_property(users[idx].hold_property, won_card);
  }

  const uint8_t paid = take_card ? player_bids[idx] / 2 : 0;
  if (users[idx].money >= paid)
    users[idx].money -= paid;
  else
    users[idx].money = 0;

  player_passed[idx] = true;
  player_bids[idx] = 0;

  char msg[254];
  if (take_card) {
    snprintf(msg, sizeof(msg), "%s %s and took property %u (paid %u).",
             users[idx].name, is_timeout ? "timed out (auto-pass)" : "passed",
             static_cast<unsigned>(won_card), static_cast<unsigned>(paid));
  } else {
    snprintf(msg, sizeof(msg), "%s %s and took no property (paid 0).",
             users[idx].name, is_timeout ? "timed out (auto-pass)" : "passed");
  }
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
    if (users[i].fd <= 0 && player_chosen_property[i] == -1) {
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
    if (player_chosen_property[i] == -1 && lowest_owned_property(i) >= 0)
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
  // Passers keep their properties and win no check; the lowest
  // check(s) simply go unclaimed this round.
  for (uint8_t i = 0; i < users.size(); ++i) {
    if (player_chosen_property[i] == -2) {
      snprintf(msg, sizeof(msg), "  %s passed -> no check (money=%u)",
               users[i].name, static_cast<unsigned>(users[i].money));
      broadcast_text(msg);
    }
  }

  if (state.cur_round < config->rounds && count_property_holders() > 0) {
    ++state.cur_round;
    deal_check_round();
    snprintf(msg, sizeof(msg),
             "Phase 2 - Round %u/%u started. Submit a property with 'sell <property>' or 'pass'.",
             static_cast<unsigned>(state.cur_round),
             static_cast<unsigned>(config->rounds));
    broadcast_text(msg);
  } else {
    if (state.cur_round < config->rounds)
      broadcast_text("No properties remain to sell. Ending the game early.");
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

  SLOG("[GameRoom][finish_game] room_id=%u transitioned to END\n", room_id);
}

bool GameRoom::handle_bid_check(int fd, RawPacket *in, RawPacket *out) {
  int16_t idx = get_user(fd);
  if (idx < 0) {
    set_error(out, "Player not found in room.");
    return false;
  }
  if (in->cmd != CmdType::BID_PROPERTY) {
    set_error(out, "Use 'sell <property>' or 'pass' during the check phase.");
    return false;
  }
  if (player_chosen_property[idx] != -1) {
    set_error(out, "You have already submitted a property this round.");
    return false;
  }

  const BidMsg *bid = reinterpret_cast<const BidMsg *>(in);
  // Pass: property = -1 (bid_result = 1). The player keeps every
  // property for a later round and wins no check this round. This
  // matters with a negative bid_target_amount_diff, where a player
  // may hold fewer properties than there are Phase 2 rounds.
  if (bid->property == -1 || bid->bid_result == 1) {
    player_chosen_property[idx] = -2;

    char msg[254];
    snprintf(msg, sizeof(msg), "%s passed this round (no property played).",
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
               player_chosen_property[i] != -1) {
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

void GameRoom::deal_property_round() {
  table_cards.clear();
  const int cards_wanted =
      static_cast<int>(users.size()) + config->bid_target_amount_diff;
  const size_t cards_per_round = static_cast<size_t>(
      std::clamp(cards_wanted, 1, static_cast<int>(MAX_TABLE_CARDS)));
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


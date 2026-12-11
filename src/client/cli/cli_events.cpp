#include "cli_events.hpp"

#include "data/status.hpp"
#include "rule/rule.hpp"

#include <arpa/inet.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

void CliEvents::on_text(std::string line) { std::puts(line.c_str()); }

void CliEvents::on_error(std::string line) {
  std::fprintf(stderr, "%s\n", line.c_str());
}

void CliEvents::on_rooms(std::vector<RoomInfoBrief> rooms) {
  std::puts("Rooms");
  std::puts(" ID     Players  Capacity  Rounds");
  std::puts("----------------------------------");
  if (rooms.empty()) {
    std::puts("(none)");
    return;
  }

  for (const auto &room : rooms) {
    std::printf("%5u    %u        %u-%u       %u\n", ntohs(room.room_id),
                static_cast<unsigned>(room.cur_users),
                static_cast<unsigned>(room.min_users),
                static_cast<unsigned>(room.max_users),
                static_cast<unsigned>(room.rounds));
  }
}

void CliEvents::on_room_entered(uint16_t room_id, RoomSetting rule) {
  printf("Room [%u] settings:\n", room_id);
  printf("Users: %d/%d\n", rule.min_users, rule.max_users);
  printf("Private: %c\nRound: %d\nMoney: %d\nBid target diff: %d\n",
         rule.is_private ? 'v' : 'x', rule.rounds, rule.money,
         rule.bid_target_amount_diff);
}

void CliEvents::on_game_state(const GameStateMsg &state) {
  const char *stage_name = "UNKNOWN";
  if (state.stage == GameStage::WAITING)
    stage_name = "WAITING";
  else if (state.stage == GameStage::BID_PROPERTY)
    stage_name = "BID_PROPERTY";
  else if (state.stage == GameStage::BID_CHECK)
    stage_name = "BID_CHECK";
  else if (state.stage == GameStage::END)
    stage_name = "END";

  std::printf("\n=== Game State: %s (Round %u/%u) ===\n", stage_name,
              static_cast<unsigned>(state.cur_round),
              static_cast<unsigned>(state.total_rounds));

  std::printf("Table cards (%u):", static_cast<unsigned>(state.table_count));
  const uint8_t card_limit =
      std::min<uint8_t>(state.table_count, MAX_TABLE_CARDS);
  if (card_limit == 0) {
    std::printf(" (none)");
  } else {
    for (uint8_t i = 0; i < card_limit; ++i) {
      std::printf(" %u", static_cast<unsigned>(state.table_cards[i]));
    }
  }
  std::printf("\n");

  if (state.stage == GameStage::BID_PROPERTY) {
    std::printf("Highest bid: %u", static_cast<unsigned>(state.highest_bid));
    if (state.waiting_user < state.cur_users &&
        state.waiting_user < MAX_GAME_PLAYERS) {
      char turn_name[19]{};
      std::memcpy(turn_name, state.players[state.waiting_user].name, 18);
      std::printf(" | Current turn: %s", turn_name);
    }
    std::printf("\n");
  } else if (state.stage == GameStage::BID_CHECK) {
    std::puts("Submit a property card using: sell <property> (or pass to keep it)");
  }

  std::puts("Players:");
  const uint8_t player_limit =
      std::min<uint8_t>(state.cur_users, MAX_GAME_PLAYERS);
  for (uint8_t i = 0; i < player_limit; ++i) {
    const auto &p = state.players[i];
    char pname[19]{};
    std::memcpy(pname, p.name, 18);
    const char *you_tag = (i == state.your_index) ? " (you)" : "";
    const char *turn_tag =
        (state.stage == GameStage::BID_PROPERTY && i == state.waiting_user)
            ? "*"
            : " ";
    std::printf(" %s[%u] %s%s: money=%u bid=%u%s%s\n", turn_tag,
                static_cast<unsigned>(i), pname, you_tag,
                static_cast<unsigned>(p.money),
                static_cast<unsigned>(p.current_bid),
                (p.state_flags & PLAYER_FLAG_DONE) ? " [done]" : "",
                (p.state_flags & PLAYER_FLAG_DISCONNECTED) ? " [dc]" : "");
  }

  if (state.your_index != 0xFF) {
    std::printf("Your properties:");
    bool any_prop = false;
    for (int card = 0; card < 256; ++card) {
      if (has_property(state.your_properties, static_cast<uint8_t>(card))) {
        std::printf(" %d", card);
        any_prop = true;
      }
    }
    if (!any_prop)
      std::printf(" (none)");
    std::printf("\n");
  }
  std::puts("==========================================");
}

void CliEvents::on_server_closed() {
  std::puts("Server closed the connection.");
}

#include "client_protocol.hpp"

#include "data/command.hpp"
#include "data/packet.hpp"
#include "data/status.hpp"
#include "rule/rule.hpp"

#include <arpa/inet.h>
#include <memory>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

int connect_server(const char *ip, int port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    perror("socket");
    return -1;
  }

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  if (inet_pton(AF_INET, ip, &address.sin_addr) <= 0) {
    std::fprintf(stderr, "Invalid server IP: %s\n", ip);
    close(fd);
    return -1;
  }
  if (connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) <
      0) {
    perror("connect");
    close(fd);
    return -1;
  }
  return fd;
}

bool send_packet(int fd, const void *packet) {
  const char *data = static_cast<const char *>(packet);
  size_t sent = 0;
  while (sent < 256) {
    ssize_t result = send(fd, data + sent, 256 - sent, MSG_NOSIGNAL);
    if (result <= 0) {
      if (result < 0 && (errno == EINTR || errno == EAGAIN))
        continue;
      return false;
    }
    sent += static_cast<size_t>(result);
  }
  return true;
}

void send_login(int fd, const SavedConfig &config) {
  LoginMsg packet{};
  packet.cmd = CmdType::LOGIN;
  std::snprintf(packet.name, sizeof(packet.name), "%s", config.name.c_str());
  std::memcpy(packet.uuid, config.rejoin_token.c_str(),
              std::min(config.rejoin_token.size(), sizeof(packet.uuid) - 1));
  send_packet(fd, &packet);
}

void send_chat(int fd, const std::string &text) {
  ChatMsg packet{};
  packet.cmd = CmdType::CHAT;
  std::snprintf(packet.content, sizeof(packet.content), "%s", text.c_str());
  send_packet(fd, &packet);
}

RoomSetting make_room_setting(const RoomConfig &config) {
  RoomSetting setting{};
  setting.min_users = config.min_users;
  setting.max_users = config.max_users;
  setting.rounds = config.rounds;
  setting.bid_target_amount_diff = config.bid_diff;
  setting.is_private = config.is_private;
  setting.money = config.money;
  std::snprintf(reinterpret_cast<char *>(setting.password),
                sizeof(setting.password), "%s", config.password.c_str());
  return setting;
}

namespace {

void print_rooms(const RawPacket &packet) {
  const auto count = static_cast<uint8_t>(packet.payload[0]);
  const auto max_count = (sizeof(packet.payload) - 1) / sizeof(RoomInfoBrief);
  if (count > max_count) {
    std::puts("Invalid room-list response.");
    return;
  }

  std::puts("Rooms");
  std::puts(" ID     Players  Capacity  Rounds");
  std::puts("----------------------------------");
  if (count == 0) {
    std::puts("(none)");
    return;
  }

  for (uint8_t i = 0; i < count; ++i) {
    RoomInfoBrief room{};
    std::memcpy(&room, packet.payload + 1 + i * sizeof(room), sizeof(room));
    std::printf("%5u    %u        %u-%u       %u\n", ntohs(room.room_id),
                static_cast<unsigned>(room.cur_users),
                static_cast<unsigned>(room.min_users),
                static_cast<unsigned>(room.max_users),
                static_cast<unsigned>(room.rounds));
  }
}

void print_cur_rule(const RawPacket &pkt) {
  const auto room_msg = reinterpret_cast<const RoomMsg &>(pkt);
  if (room_msg.cmd != CmdType::ENTER_ROOM)
    return;

  const auto rule = static_cast<RoomSetting>(room_msg.room_set);
  printf("Room [%u] settings:\n", ntohs(room_msg.room_id));
  printf("Users: %d/%d\n", rule.min_users, rule.max_users);
  printf("Private: %c\nRound: %d\nMoney: %d\nBid target diff: %d\n",
         rule.is_private ? 'v' : 'x', rule.rounds, rule.money,
         rule.bid_target_amount_diff);
}

void print_game_state(const GameStateMsg &state) {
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
    std::puts("Submit a property card using: sell <property>");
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

bool is_my_phase1_turn(const ClientGameState &game_state) {
  const auto &st = game_state.state;
  if (st.stage != GameStage::BID_PROPERTY) {
    std::puts("[Error] It's not the property bidding phase!");
    return false;
  }
  if (st.your_index != 0xFF && st.waiting_user != st.your_index) {
    std::puts("[Error] It's not your turn to bid!");
    return false;
  }
  return true;
}

} // namespace

bool can_submit_bid(const ClientGameState &game_state, long price) {
  if (!game_state.valid)
    return true;
  if (!is_my_phase1_turn(game_state))
    return false;

  const auto &st = game_state.state;
  if (price <= static_cast<long>(st.highest_bid)) {
    std::printf(
        "[Error] Your bid must be higher than the current highest bid (%u)!\n",
        static_cast<unsigned>(st.highest_bid));
    return false;
  }
  if (st.your_index < st.cur_users && st.your_index < MAX_GAME_PLAYERS) {
    const uint32_t my_money = st.players[st.your_index].money;
    if (static_cast<uint32_t>(price) > my_money) {
      std::printf("[Error] You don't have enough money (%u)!\n",
                  static_cast<unsigned>(my_money));
      return false;
    }
  }
  return true;
}

bool can_submit_pass(const ClientGameState &game_state) {
  if (!game_state.valid)
    return true;
  return is_my_phase1_turn(game_state);
}

bool can_submit_sell(const ClientGameState &game_state, long property) {
  if (!game_state.valid)
    return true;
  const auto &st = game_state.state;
  if (st.stage != GameStage::BID_CHECK) {
    std::puts("[Error] Selling is only available during Phase 2 (BID_CHECK)!");
    return false;
  }
  if (st.your_index < st.cur_users && st.your_index < MAX_GAME_PLAYERS &&
      (st.players[st.your_index].state_flags & PLAYER_FLAG_DONE)) {
    std::puts("[Error] You have already submitted a property this round!");
    return false;
  }
  if (st.your_index != 0xFF &&
      !has_property(st.your_properties, static_cast<uint8_t>(property))) {
    std::printf("[Error] You do not own property %ld!\n", property);
    return false;
  }
  return true;
}

void handle_packet(const RawPacket &packet, ClientStage &stage,
                   uint16_t &room_id, SavedConfig &config,
                   const std::filesystem::path &config_file,
                   ClientGameState &game_state) {
  if (packet.cmd == CmdType::NOTIFY) {
    const NoteMsg &note = reinterpret_cast<const NoteMsg &>(packet);
    if (note.note == NoteType::TRANSFER_ROOM) {
      stage = ClientStage::ROOM;
      game_state.valid = false;
    } else if (note.note == NoteType::TRANSFER_GAME) {
      stage = ClientStage::GAME;
      game_state.valid = false;
    } else if (note.note == NoteType::TRANSFER_LOBBY) {
      stage = ClientStage::LOBBY;
      game_state.valid = false;
      std::puts("Returned to lobby.");
    } else if (note.note == NoteType::GAME_END) {
      stage = ClientStage::ROOM;
      game_state.valid = false;
    }
    if (note.note != NoteType::PURE_TEXT) {
      std::printf("Server notification: %u\n",
                  static_cast<unsigned>(note.note));
    } else {
      char message[255];
      std::memcpy(message, note.ctrl_msg, 254);
      message[254] = '\0';
      if (message[0] != '\0')
        std::printf("[Server Message] %s\n", message);
    }
  } else if (packet.cmd == CmdType::CHAT) {
    const ChatMsg &chat = reinterpret_cast<const ChatMsg &>(packet);
    char name[51];
    char content[206];
    std::memcpy(name, chat.name, 50);
    std::memcpy(content, chat.content, 205);
    name[50] = '\0';
    content[205] = '\0';
    std::printf("[%s] %s\n", name, content);
  } else if (packet.cmd == CmdType::LIST_ROOM) {
    print_rooms(packet);
  } else if (packet.cmd == CmdType::ENTER_ROOM) {
    const RoomMsg &room = reinterpret_cast<const RoomMsg &>(packet);
    room_id = ntohs(room.room_id);
    stage = ClientStage::ROOM;
    game_state.valid = false;
    print_cur_rule(packet);
  } else if (packet.cmd == CmdType::LOGIN) {
    const LoginMsg &login = reinterpret_cast<const LoginMsg &>(packet);
    char token[38];
    char name[51];
    std::memcpy(name, login.name, 50);
    std::memcpy(token, login.uuid, 37);
    name[50] = '\0';
    token[37] = '\0';
    if (token[0] != '\0') {
      config.rejoin_token = token;
      save_config(config, config_file);
    }
    if (name[0] != '\0')
      std::printf("Login: %s\n", name);
  } else if (packet.cmd == CmdType::BID_PRICE ||
             packet.cmd == CmdType::BID_PROPERTY) {
    const BidMsg &bid = reinterpret_cast<const BidMsg &>(packet);
    char name[51];
    std::memcpy(name, bid.name, 50);
    name[50] = '\0';
    std::printf("Bid update [%s]: money=%d property=%d result=%d\n", name,
                bid.money, bid.property, bid.bid_result);
  } else if (packet.cmd == CmdType::GAME_STATE) {
    RawPacket copy = packet;
    toHostMsg(&copy);
    game_state.state = reinterpret_cast<const GameStateMsg &>(copy);
    game_state.valid = true;
    print_game_state(game_state.state);
  } else if (packet.cmd == CmdType::ERROR_MSG) {
    const NoteMsg &error = reinterpret_cast<const NoteMsg &>(packet);
    char message[255];
    std::memcpy(message, error.ctrl_msg, 254);
    message[254] = '\0';
    std::fprintf(stderr, "Server error: %s\n", message);
  } else if (packet.cmd == CmdType::SERVER_CLOSE) {
    std::puts("Server closed the connection.");
  }
}

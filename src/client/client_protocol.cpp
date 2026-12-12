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

void send_rejoin(int fd, const SavedConfig &config, const std::string &token) {
  LoginMsg packet{};
  packet.cmd = CmdType::LOGIN;
  std::snprintf(packet.name, sizeof(packet.name), "%s", config.name.c_str());
  std::memcpy(packet.uuid, token.c_str(),
              std::min(token.size(), sizeof(packet.uuid) - 1));
  send_packet(fd, &packet);
}

void send_list_room(int fd, uint32_t page) {
  RawPacket packet{};
  packet.cmd = CmdType::LIST_ROOM;
  uint32_t net_page = htonl(page);
  std::memcpy(packet.payload, &net_page, sizeof(net_page));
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

bool is_my_phase1_turn(const ClientGameState &game_state,
                       std::string &error) {
  const auto &st = game_state.state;
  if (st.stage != GameStage::BID_PROPERTY) {
    error = "[Error] It's not the property bidding phase!";
    return false;
  }
  if (st.your_index != 0xFF && st.waiting_user != st.your_index) {
    error = "[Error] It's not your turn to bid!";
    return false;
  }
  return true;
}

std::string fixed_string(const char *data, std::size_t size) {
  std::string out(data, size);
  const std::size_t end = out.find('\0');
  if (end != std::string::npos)
    out.resize(end);
  return out;
}

} // namespace

bool can_submit_bid(const ClientGameState &game_state, long price,
                    std::string &error) {
  if (!game_state.valid)
    return true;
  if (!is_my_phase1_turn(game_state, error))
    return false;

  const auto &st = game_state.state;
  if (price <= static_cast<long>(st.highest_bid)) {
    char buffer[128];
    std::snprintf(
        buffer, sizeof(buffer),
        "[Error] Your bid must be higher than the current highest bid (%u)!",
        static_cast<unsigned>(st.highest_bid));
    error = buffer;
    return false;
  }
  if (st.your_index < st.cur_users && st.your_index < MAX_GAME_PLAYERS) {
    const uint32_t my_money = st.players[st.your_index].money;
    if (static_cast<uint32_t>(price) > my_money) {
      char buffer[128];
      std::snprintf(buffer, sizeof(buffer),
                    "[Error] You don't have enough money (%u)!",
                    static_cast<unsigned>(my_money));
      error = buffer;
      return false;
    }
  }
  return true;
}

bool can_submit_pass(const ClientGameState &game_state, std::string &error) {
  if (!game_state.valid)
    return true;
  const auto &st = game_state.state;
  if (st.stage == GameStage::BID_CHECK) {
    if (st.your_index < st.cur_users && st.your_index < MAX_GAME_PLAYERS &&
        (st.players[st.your_index].state_flags & PLAYER_FLAG_DONE)) {
      error = "[Error] You have already submitted a property this round!";
      return false;
    }
    // Client-side guard only (the server still accepts the pass):
    // selling is one property per round, so passing while holding at
    // least as many properties as selling rounds left (including
    // this one) would guarantee a property remains unsold at the end.
    int held = 0;
    for (int card = 0; card < 256; ++card) {
      if (has_property(st.your_properties, static_cast<uint8_t>(card)))
        ++held;
    }
    const int rounds_left =
        static_cast<int>(st.total_rounds) - static_cast<int>(st.cur_round) + 1;
    if (held >= rounds_left) {
      char buffer[192];
      std::snprintf(buffer, sizeof(buffer),
                    "[Error] You hold %d properties with only %d selling "
                    "round(s) left; passing would leave a property unsold. "
                    "Sell one instead!",
                    held, rounds_left);
      error = buffer;
      return false;
    }
    return true;
  }
  return is_my_phase1_turn(game_state, error);
}

BidMsg make_pass_packet(const ClientGameState &game_state) {
  BidMsg packet{};
  packet.bid_result = 1;
  if (game_state.valid && game_state.state.stage == GameStage::BID_CHECK) {
    packet.cmd = CmdType::BID_PROPERTY;
    packet.money = 0;
    packet.property = -1;
  } else {
    packet.cmd = CmdType::BID_PRICE;
    packet.money = 0;
    packet.property = 0;
  }
  return packet;
}

bool can_submit_sell(const ClientGameState &game_state, long property,
                     std::string &error) {
  if (!game_state.valid)
    return true;
  const auto &st = game_state.state;
  if (st.stage != GameStage::BID_CHECK) {
    error = "[Error] Selling is only available during Phase 2 (BID_CHECK)!";
    return false;
  }
  if (st.your_index < st.cur_users && st.your_index < MAX_GAME_PLAYERS &&
      (st.players[st.your_index].state_flags & PLAYER_FLAG_DONE)) {
    error = "[Error] You have already submitted a property this round!";
    return false;
  }
  if (st.your_index != 0xFF &&
      !has_property(st.your_properties, static_cast<uint8_t>(property))) {
    char buffer[128];
    std::snprintf(buffer, sizeof(buffer), "[Error] You do not own property %ld!",
                  property);
    error = buffer;
    return false;
  }
  return true;
}

void handle_packet(const RawPacket &packet, ClientStage &stage,
                   uint16_t &room_id, SavedConfig &config,
                   const std::filesystem::path &config_file,
                   ClientGameState &game_state, ClientEvents &events) {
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
      events.on_text("Returned to lobby.");
    } else if (note.note == NoteType::GAME_END) {
      stage = ClientStage::ROOM;
      game_state.valid = false;
    }
    if (note.note != NoteType::PURE_TEXT) {
      char buffer[64];
      std::snprintf(buffer, sizeof(buffer), "Server notification: %u",
                    static_cast<unsigned>(note.note));
      events.on_text(buffer);
    } else {
      std::string message = fixed_string(note.ctrl_msg, 254);
      if (!message.empty())
        events.on_text("[Server Message] " + message);
    }
  } else if (packet.cmd == CmdType::CHAT) {
    const ChatMsg &chat = reinterpret_cast<const ChatMsg &>(packet);
    std::string name = fixed_string(chat.name, 50);
    std::string content = fixed_string(chat.content, 205);
    events.on_text("[" + name + "] " + content);
  } else if (packet.cmd == CmdType::LIST_ROOM) {
    const auto count = static_cast<uint8_t>(packet.payload[0]);
    const auto max_count = (sizeof(packet.payload) - 1) / sizeof(RoomInfoBrief);
    if (count > max_count) {
      events.on_error("Invalid room-list response.");
      return;
    }
    std::vector<RoomInfoBrief> rooms;
    rooms.reserve(count);
    for (uint8_t i = 0; i < count; ++i) {
      RoomInfoBrief room{};
      std::memcpy(&room, packet.payload + 1 + i * sizeof(room), sizeof(room));
      rooms.push_back(room);
    }
    events.on_rooms(std::move(rooms));
  } else if (packet.cmd == CmdType::ENTER_ROOM) {
    const RoomMsg &room = reinterpret_cast<const RoomMsg &>(packet);
    room_id = ntohs(room.room_id);
    stage = ClientStage::ROOM;
    game_state.valid = false;
    events.on_room_entered(room_id, room.room_set);
  } else if (packet.cmd == CmdType::LOGIN) {
    const LoginMsg &login = reinterpret_cast<const LoginMsg &>(packet);
    std::string token = fixed_string(login.uuid, 37);
    std::string name = fixed_string(login.name, 50);
    if (!token.empty()) {
      config.rejoin_token = token;
      save_config(config, config_file);
    }
    if (!name.empty())
      events.on_text("Login: " + name);
  } else if (packet.cmd == CmdType::BID_PRICE ||
             packet.cmd == CmdType::BID_PROPERTY) {
    const BidMsg &bid = reinterpret_cast<const BidMsg &>(packet);
    std::string name = fixed_string(bid.name, 50);
    char buffer[256];
    std::snprintf(buffer, sizeof(buffer),
                  "Bid update [%s]: money=%d property=%d result=%d",
                  name.c_str(), bid.money, bid.property, bid.bid_result);
    events.on_text(buffer);
  } else if (packet.cmd == CmdType::GAME_STATE) {
    RawPacket copy = packet;
    toHostMsg(&copy);
    game_state.state = reinterpret_cast<const GameStateMsg &>(copy);
    game_state.valid = true;
    events.on_game_state(game_state.state);
  } else if (packet.cmd == CmdType::ERROR_MSG) {
    const NoteMsg &error = reinterpret_cast<const NoteMsg &>(packet);
    std::string message = fixed_string(error.ctrl_msg, 254);
    events.on_error("Server error: " + message);
  } else if (packet.cmd == CmdType::SERVER_CLOSE) {
    events.on_server_closed();
  }
}

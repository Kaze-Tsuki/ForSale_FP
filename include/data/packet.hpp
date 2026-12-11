#pragma once

#include "command.hpp"
#include "status.hpp"
#include <cstdint>

#pragma pack(push, 1)

struct RawPacket {
  CmdType cmd;
  char payload[255];
};

struct ChatMsg {
  CmdType cmd;
  char name[50];
  char content[205];
};

struct LoginMsg {
  CmdType cmd;
  char name[50];
  char uuid[38];
  char padding[167];
};

struct NoteMsg {
  CmdType cmd;
  NoteType note;
  char ctrl_msg[254];
};

struct RoomMsg {
  CmdType cmd;
  char : 8;          // alignment
  uint16_t room_id;  // enter room
  char password[25]; // enter room
  // 131 B
  RoomSetting room_set; // create room
  char padding[145];
};

struct BidMsg {
  CmdType cmd;
  char name[50];
  int8_t money;
  int8_t property;
  int8_t bid_result; // 0 = bid/sell, 1 = pass (BID_PROPERTY pass: property = -1)
  char padding[202];
};

struct GamePlayerInfo {
  char name[18];
  uint32_t money;
  uint8_t current_bid;
  uint8_t state_flags; // bit 0: passed/submitted, bit 1: disconnected
};

struct GameStateMsg {
  CmdType cmd;
  GameStage stage;
  uint8_t cur_round;
  uint8_t total_rounds;
  uint8_t cur_users;
  uint8_t waiting_user; // 0xFF if no single active turn
  uint8_t your_index;   // 0xFF if unpersonalized
  uint8_t highest_bid;
  uint8_t table_count;
  uint8_t table_cards[MAX_TABLE_CARDS];
  uint8_t your_properties[32]; // bitmask matching GameUserState::hold_property
  GamePlayerInfo players[MAX_GAME_PLAYERS];
  char padding[7];
};

#pragma pack(pop)

void toNetworkMsg(RawPacket *);
void toHostMsg(RawPacket *);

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
  int8_t bid_result;
  char padding[202];
};

#pragma pack(pop)

void toNetworkMsg(RawPacket *);
void toHostMsg(RawPacket *);

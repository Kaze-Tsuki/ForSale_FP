#pragma once

#include "command.hpp"
#include "room.hpp"
#include <cstdint>

#pragma pack(push, 1)

struct RawPacket {
  CmdType cmd;
  char payload[255];
};

struct ChatMsg {
  CmdType cmd;
  char user[55];
  char content[200];
};

struct LoginMsg {
  CmdType cmd;
  char uuid[50];
  char name[50];
  char padding[155];
};

struct NoteMsg {
  CmdType cmd;
  NoteType note;
  char ctrl_msg[254];
};

struct RoomMsg {
  CmdType cmd;
  uint16_t room_id;  // enter room
  char password[25]; // enter room
  // 105 B
  RoomSetting room_set; // create room
  char padding[122];
};

#pragma pack(pop)

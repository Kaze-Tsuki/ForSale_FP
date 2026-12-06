#pragma once

#include <cstdint>
#include <stdint.h>

// Command type setup
enum class CmdType : uint8_t {
  NO_MSG = 0,

  LOGIN = 1,
  EXIT = 2,
  CHAT = 11,
  BID_PRICE = 12,    // buy property
  BID_PROPERTY = 13, // sell property
  CREATE_ROOM = 21,
  ENTER_ROOM = 22,
  LEAVE_ROOM = 23,
  LIST_ROOM = 24,
  ROOM_READY = 25,
  AUTO_MATCH = 26,

  // Server only
  ERROR_MSG = 100,
  NOTIFY = 101,
  SERVER_CLOSE = 102,
  GAME_STATE = 103
};

enum class NoteType : uint8_t {
  PURE_TEXT = 0,
  GAME_END = 1,
  GAME_START = 2,
  TRANSFER_LOBBY = 3,
  TRANSFER_ROOM = 4,
  TRANSFER_GAME = 5,
};

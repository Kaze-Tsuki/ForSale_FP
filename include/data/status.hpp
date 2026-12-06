#pragma once

#include <cstdint>
#include <ctime>
#include <stdint.h>

constexpr uint8_t MAX_GAME_PLAYERS = 8;
constexpr uint8_t MAX_TABLE_CARDS = 16;

constexpr uint8_t PLAYER_FLAG_DONE = 1 << 0;
constexpr uint8_t PLAYER_FLAG_DISCONNECTED = 1 << 1;

#pragma pack(push, 1)
struct RoomSetting {
  uint8_t min_users, max_users;
  uint8_t rounds;
  uint8_t bid_target_amount_diff;
  uint8_t is_private;
  uint8_t money;
  uint8_t check_deck[51];
  uint8_t password[25];
};

struct RoomInfoBrief {
  uint16_t room_id;
  uint8_t min_users, max_users, cur_users;
  uint8_t rounds;
};

enum class GameStage : uint8_t {
  WAITING = 0,
  BID_PROPERTY = 1,
  BID_CHECK = 2,
  END = 3
};

struct GameBoardState {
  int64_t start_time, wait_time;
  GameStage stage;
  uint8_t cur_round, cur_users;
  uint8_t waiting_user;
  uint8_t highest_bid;
};

struct GameUserState {
  uint32_t money;
  uint16_t user_id;
  int32_t fd;
  uint8_t hold_property[32]; // bit mask repr
  char name[50];
};

#pragma pack(pop)

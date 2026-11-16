#pragma once

#include <cstdint>
#include <stdint.h>

#pragma pack(push, 1)
struct RoomSetting {
  uint8_t min_users, max_users;
  uint8_t rounds;
  uint8_t bid_target_amount_diff;
  uint8_t money;
  uint8_t check_deck[100];
};

#pragma pack(pop)

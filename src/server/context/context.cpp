#include "context.hpp"
#include <cstdint>

static inline uint8_t round_func(uint8_t val, uint8_t key) {
  uint16_t v = (val ^ key) * 0x2Du;
  return static_cast<uint8_t>((v ^ (v >> 5)) & 0xFFu);
}

uint16_t feistel_encode(uint16_t x, const uint8_t keys[4]) {
  uint8_t L = x >> 8;
  uint8_t R = x & 0xFF;

  for (int i = 0; i < 4; ++i) {
    uint8_t next_L = R;
    uint8_t next_R = L ^ round_func(R, keys[i]);
    L = next_L;
    R = next_R;
  }
  return (static_cast<uint16_t>(L) << 8) | R;
}

uint16_t feistel_decode(uint16_t x, const uint8_t keys[4]) {
  uint8_t L = x >> 8;
  uint8_t R = x & 0xFF;

  for (int i = 3; i >= 0; --i) {
    uint8_t prev_R = L;
    uint8_t prev_L = R ^ round_func(L, keys[i]);
    L = prev_L;
    R = prev_R;
  }
  return (static_cast<uint16_t>(L) << 8) | R;
}

SessionManager::SessionManager() : room_id_(0), user_id_(0) {}

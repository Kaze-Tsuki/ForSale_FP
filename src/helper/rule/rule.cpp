#include "rule/rule.hpp"

bool check_room_rule(RoomSetting *setting) {
  if (!setting)
    return false;
  if (setting->min_users < 2 || setting->min_users >= setting->max_users)
    return false;
  if (setting->max_users > MAX_GAME_PLAYERS)
    return false;
  if (setting->rounds == 0 || setting->money == 0)
    return false;

  const uint32_t per_round =
      static_cast<uint32_t>(setting->max_users) + setting->bid_target_amount_diff;
  if (per_round == 0 || per_round > MAX_TABLE_CARDS)
    return false;

  const uint32_t max_house_cards = per_round * setting->rounds;
  if (max_house_cards == 0 || max_house_cards > 256)
    return false;

  uint32_t custom_check_total = 0;
  for (uint8_t count : setting->check_deck)
    custom_check_total += count;
  if (custom_check_total > 0 &&
      custom_check_total <
          static_cast<uint32_t>(setting->max_users) * setting->rounds)
    return false;

  return true;
}

bool has_property(const uint8_t hold_property[32], uint8_t card_id) {
  return (hold_property[card_id >> 3] & (1u << (card_id & 7))) != 0;
}

void add_property(uint8_t hold_property[32], uint8_t card_id) {
  hold_property[card_id >> 3] |= static_cast<uint8_t>(1u << (card_id & 7));
}

void remove_property(uint8_t hold_property[32], uint8_t card_id) {
  hold_property[card_id >> 3] &= static_cast<uint8_t>(~(1u << (card_id & 7)));
}

#pragma once

// Rule that should be enforced for the constraint of data struct design
#include "../data/status.hpp"

// 1. max house cards = (max_users + bid_target_amount_diff) * rounds <= 256
// 2. min_users >= 2 && min_users < max_users <= MAX_GAME_PLAYERS
// 3. initial money != 0 and rounds > 0
// 4. max_users + bid_target_amount_diff <= MAX_TABLE_CARDS
// 5. if check_deck has any non-zero entries, total cards >= max_users * rounds
bool check_room_rule(RoomSetting *);

// Bitmask helpers for GameUserState::hold_property / GameStateMsg::your_properties
bool has_property(const uint8_t hold_property[32], uint8_t card_id);
void add_property(uint8_t hold_property[32], uint8_t card_id);
void remove_property(uint8_t hold_property[32], uint8_t card_id);

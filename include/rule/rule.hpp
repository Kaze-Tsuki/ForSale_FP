// Rule that should be enforced for the constraint of data struct design
#include "../data/status.hpp"

// 1. max house cards = (user + bid_target_diff) * rounds
// Which should <= 256
// 2. min user < max user
// 3. initial money != 0
bool check_room_rule(RoomSetting *);

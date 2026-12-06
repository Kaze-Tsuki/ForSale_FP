// This .cpp is not for executing, used for check packet structure size,
// preventing underlying seg fault.
#include "packet.hpp"
#include <stdio.h>

static_assert(sizeof(RawPacket) == 256, "RawPacket size not 256B");
static_assert(sizeof(ChatMsg) == 256, "ChatMsg size not 256B");
static_assert(sizeof(LoginMsg) == 256, "LoginMsg size not 256B");
static_assert(sizeof(RoomMsg) == 256, "RoomMsg size not 256B");
static_assert(sizeof(BidMsg) == 256, "BidMsg size not 256B");
static_assert(sizeof(NoteMsg) == 256, "NoteMsg size not 256B");
static_assert(sizeof(GameStateMsg) == 256, "GameStateMsg size not 256B");

int main() { printf("Data size test pass\n"); }

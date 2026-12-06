#include "data/packet.hpp"
#include "data/command.hpp"
#include <arpa/inet.h>
#include <cstdint>
#include <netinet/in.h>

// this function should be used as the final step before send
void toNetworkMsg(RawPacket *pkt) {
  if (pkt->cmd == CmdType::CREATE_ROOM ||
      pkt->cmd == CmdType::ENTER_ROOM) {
    RoomMsg *rpkt = (RoomMsg *)pkt;
    rpkt->room_id = htons(rpkt->room_id);
  } else if (pkt->cmd == CmdType::GAME_STATE) {
    GameStateMsg *gpkt = (GameStateMsg *)pkt;
    for (uint8_t i = 0; i < MAX_GAME_PLAYERS; ++i) {
      gpkt->players[i].money = htonl(gpkt->players[i].money);
    }
  }
}

// shall be call on recieve packet
void toHostMsg(RawPacket *pkt) {
  if (pkt->cmd == CmdType::CREATE_ROOM ||
      pkt->cmd == CmdType::ENTER_ROOM) {
    RoomMsg *rpkt = (RoomMsg *)pkt;
    rpkt->room_id = ntohs(rpkt->room_id);
  } else if (pkt->cmd == CmdType::GAME_STATE) {
    GameStateMsg *gpkt = (GameStateMsg *)pkt;
    for (uint8_t i = 0; i < MAX_GAME_PLAYERS; ++i) {
      gpkt->players[i].money = ntohl(gpkt->players[i].money);
    }
  }
}

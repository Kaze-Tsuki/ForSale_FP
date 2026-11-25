#ifndef CLIENT_PROTOCOL_HPP
#define CLIENT_PROTOCOL_HPP

#include "client_config.hpp"
#include "data/packet.hpp"

#include <cstdint>
#include <filesystem>
#include <string>

enum class ClientStage { LOBBY, ROOM, GAME };

int connect_server(const char *ip, int port);
bool send_packet(int fd, const void *packet);
void send_login(int fd, const SavedConfig &config);
void send_chat(int fd, const std::string &text);
RoomSetting make_room_setting(const RoomConfig &config);
void handle_packet(const RawPacket &packet, ClientStage &stage,
                   uint16_t &room_id, SavedConfig &config,
                   const std::filesystem::path &config_file);

#endif

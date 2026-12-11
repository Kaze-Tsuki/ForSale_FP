#ifndef CLIENT_UI_HPP
#define CLIENT_UI_HPP

#include "client_config.hpp"
#include "client_protocol.hpp"

#include <cstdint>
#include <string>

std::string read_line(const char *prompt);
int read_int(const char *prompt, int fallback);
uint8_t read_byte(const char *prompt, uint8_t fallback);
int8_t read_sbyte(const char *prompt, int8_t fallback);

void print_lobby_menu();
void print_room_menu();
void print_game_menu();
void print_settings(const SavedConfig &config);
void print_prompt(ClientStage stage);

#endif

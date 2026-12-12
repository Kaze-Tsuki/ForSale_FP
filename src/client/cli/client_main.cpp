#include "cli_events.hpp"
#include "client_config.hpp"
#include "client_protocol.hpp"
#include "client_ui.hpp"
#include "data/command.hpp"
#include "data/packet.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>

int main(int argc, char **argv) {
  // Unbuffered stdin: fgets() must not read ahead into a stdio buffer,
  // otherwise poll() on the stdin fd can never see the buffered lines and
  // piped input stalls after the first line.
  std::setvbuf(stdin, nullptr, _IONBF, 0);

  if (argc < 3 || argc > 4) {
    std::fprintf(stderr,
                 "Usage: %s <server-ip> <port> [config-file]\n",
                 argv[0]);
    return -1;
  }

  const auto config_file = resolve_config_path(argc, argv);
  SavedConfig config;
  if (!load_config(config, config_file))
    return -1;
  std::printf("Loaded config: %s\n", config_file.c_str());

  int port = std::atoi(argv[2]);
  int fd = connect_server(argv[1], port);
  if (fd < 0)
    return -1;

  ClientStage stage = ClientStage::LOBBY;
  ClientGameState game_state{};
  uint16_t room_id = 0;
  CliEvents events;
  bool running = true;

  std::printf("Connected to %s:%d\n", argv[1], port);
  std::printf("Name: %s\n", config.name.c_str());
  print_lobby_menu();
  print_prompt(stage);

  while (running) {
    pollfd fds[] = {{fd, POLLIN, 0}, {STDIN_FILENO, POLLIN, 0}};
    int ready = poll(fds, 2, -1);
    if (ready < 0) {
      if (errno == EINTR)
        continue;
      perror("poll");
      break;
    }

    if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
      RawPacket packet{};
      ssize_t received = recv(fd, &packet, sizeof(packet), 0);
      if (received == 0) {
        std::puts("Disconnected from server.");
        break;
      }
      if (received < 0) {
        if (errno == EINTR || errno == EAGAIN)
          continue;
        perror("recv");
        break;
      }
      if (received == static_cast<ssize_t>(sizeof(packet))) {
        std::printf("\r\n");
        handle_packet(packet, stage, room_id, config, config_file, game_state,
                      events);
        print_prompt(stage);
      }
    }

    if (fds[1].revents & POLLIN) {
      std::string line = read_line("");
      if (line.empty()) {
        if (std::feof(stdin)) {
          std::puts("Input closed.");
          break;
        }
        print_prompt(stage);
        continue;
      }
      std::size_t split = line.find_first_of(" \t");
      std::string command = line.substr(0, split);
      std::string argument =
          split == std::string::npos ? "" : line.substr(split + 1);

      if (command == "quit" || command == "exit") {
        RawPacket packet{};
        packet.cmd = CmdType::EXIT;
        send_packet(fd, &packet);
        running = false;
      } else if (command == "list") {
        char *end = nullptr;
        unsigned long page =
            argument.empty() ? 1 : std::strtoul(argument.c_str(), &end, 10);
        if ((!argument.empty() &&
             (end == argument.c_str() || *end != '\0')) ||
            page > 0xFFFFFFFFul) {
          std::puts("Usage: list [page]");
        } else {
          send_list_room(fd, static_cast<uint32_t>(page));
        }
      } else if (command == "join" || command == "enter") {
        if (stage != ClientStage::LOBBY) {
          std::puts("You must leave the room before joining another room.");
        } else {
          char *end = nullptr;
          unsigned long id = std::strtoul(argument.c_str(), &end, 10);
          if (end == argument.c_str() || id > 65535 ||
              (*end != '\0' && *end != ' ' && *end != '\t')) {
            std::puts("Usage: join <room-id> [password]");
          } else {
            std::string password = config.settings.front().password;
            while (*end == ' ' || *end == '\t')
              ++end;
            if (*end != '\0')
              password = end;
            RoomMsg packet{};
            packet.cmd = CmdType::ENTER_ROOM;
            packet.room_id = htons(static_cast<uint16_t>(id));
            std::snprintf(packet.password, sizeof(packet.password), "%s",
                          password.c_str());
            send_packet(fd, &packet);
            send_login(fd, config);
          }
        }
      } else if (command == "create") {
        if (stage != ClientStage::LOBBY) {
          std::puts("You must leave the room before creating one.");
        } else {
          char *end = nullptr;
          long profile_number =
              argument.empty() ? 1 : std::strtol(argument.c_str(), &end, 10);
          if ((!argument.empty() &&
               (end == argument.c_str() || *end != '\0')) ||
              profile_number < 1 ||
              static_cast<std::size_t>(profile_number) >
                  config.settings.size()) {
            std::printf("Usage: create <setting-number> (1-%zu)\n",
                        config.settings.size());
          } else {
            RoomMsg packet{};
            packet.cmd = CmdType::CREATE_ROOM;
            packet.room_set =
                make_room_setting(config.settings[profile_number - 1]);
            toNetworkMsg(reinterpret_cast<RawPacket *>(&packet));
            if (send_packet(fd, &packet)) {
              std::printf("Creating room using setting %ld.\n",
                          profile_number);
              send_login(fd, config);
            } else {
              std::puts("Failed to send create-room request.");
            }
          }
        }
      } else if (command == "rejoin") {
        if (stage != ClientStage::LOBBY) {
          std::puts("Rejoin is available only in the lobby.");
        } else {
          std::string token =
              argument.empty() ? config.rejoin_token : argument;
          if (token.empty()) {
            std::puts("No saved rejoin token. Usage: rejoin <token>");
          } else {
            std::printf("Rejoining with token %s...\n", token.c_str());
            send_rejoin(fd, config, token);
          }
        }
      } else if (command == "chat") {
        if (stage == ClientStage::LOBBY) {
          std::puts("Chat is available only in a room.");
        } else if (argument.empty()) {
          std::puts("Usage: chat <message>");
        } else {
          send_chat(fd, argument);
        }
      } else if (command == "ready") {
        if (stage == ClientStage::LOBBY) {
          std::puts("Ready is available only in a room.");
        } else {
          RawPacket packet{};
          packet.cmd = CmdType::ROOM_READY;
          send_packet(fd, &packet);
        }
      } else if (command == "leave") {
        if (stage == ClientStage::LOBBY) {
          std::puts("You are not in a room.");
        } else {
          RawPacket packet{};
          packet.cmd = CmdType::LEAVE_ROOM;
          if (send_packet(fd, &packet))
            std::puts("Leaving room...");
          else
            std::puts("Failed to send leave request.");
        }
      } else if (command == "bid") {
        if (stage != ClientStage::GAME) {
          std::puts("Bidding is available only during a game.");
        } else {
          char *end = nullptr;
          long money = std::strtol(argument.c_str(), &end, 10);
          while (*end == ' ')
            ++end;
          long property = 0;
          bool valid = (end != argument.c_str() && money > 0 && money <= 127);
          if (valid && *end != '\0') {
            char *property_end = nullptr;
            property = std::strtol(end, &property_end, 10);
            if (property_end == end || *property_end != '\0' ||
                property < -128 || property > 127)
              valid = false;
          }
          if (!valid) {
            std::puts("Usage: bid <price> (1-127)");
          } else {
            std::string error;
            if (can_submit_bid(game_state, money, error)) {
              BidMsg packet{};
              packet.cmd = CmdType::BID_PRICE;
              packet.money = static_cast<int8_t>(money);
              packet.property = static_cast<int8_t>(property);
              packet.bid_result = 0;
              send_packet(fd, &packet);
            } else {
              std::puts(error.c_str());
            }
          }
        }
      } else if (command == "pass") {
        if (stage != ClientStage::GAME) {
          std::puts("Pass is available only during a game.");
        } else {
          std::string error;
          if (can_submit_pass(game_state, error)) {
            BidMsg packet = make_pass_packet(game_state);
            send_packet(fd, &packet);
          } else {
            std::puts(error.c_str());
          }
        }
      } else if (command == "sell") {
        if (stage != ClientStage::GAME) {
          std::puts("Selling is available only during a game.");
        } else {
          char *end = nullptr;
          long property = std::strtol(argument.c_str(), &end, 10);
          if (end == argument.c_str() || *end != '\0' || property < 0 ||
              property > 127) {
            std::puts("Usage: sell <property>");
          } else {
            std::string error;
            if (can_submit_sell(game_state, property, error)) {
              BidMsg packet{};
              packet.cmd = CmdType::BID_PROPERTY;
              packet.money = 0;
              packet.property = static_cast<int8_t>(property);
              packet.bid_result = 0;
              send_packet(fd, &packet);
            } else {
              std::puts(error.c_str());
            }
          }
        }
      } else if (command == "settings") {
        print_settings(config);
      } else if (command == "config") {
        char *end = nullptr;
        long profile_number =
            argument.empty() ? 1 : std::strtol(argument.c_str(), &end, 10);
        if ((!argument.empty() &&
             (end == argument.c_str() || *end != '\0')) ||
            profile_number < 1 || profile_number > 32) {
          std::puts("Usage: config [setting-number] (1-32)");
        } else {
          if (static_cast<std::size_t>(profile_number) >
              config.settings.size())
            config.settings.resize(profile_number);

          std::string name_prompt = "Player name [" + config.name + "]: ";
          std::string name = read_line(name_prompt.c_str());
          if (!name.empty())
            config.name = name;

          auto &setting = config.settings[profile_number - 1];
          char prompt[128];
          std::snprintf(prompt, sizeof(prompt),
                        "Setting %ld minimum users [%u]: ", profile_number,
                        static_cast<unsigned>(setting.min_users));
          setting.min_users = read_byte(prompt, setting.min_users);
          std::snprintf(prompt, sizeof(prompt),
                        "Setting %ld maximum users [%u]: ", profile_number,
                        static_cast<unsigned>(setting.max_users));
          setting.max_users = read_byte(prompt, setting.max_users);
          std::snprintf(prompt, sizeof(prompt), "Rounds [%u]: ",
                        static_cast<unsigned>(setting.rounds));
          setting.rounds = read_byte(prompt, setting.rounds);
          std::snprintf(prompt, sizeof(prompt), "Bid target diff [%d]: ",
                        static_cast<int>(setting.bid_diff));
          setting.bid_diff = read_sbyte(prompt, setting.bid_diff);
          std::snprintf(prompt, sizeof(prompt), "Starting money [%u]: ",
                        static_cast<unsigned>(setting.money));
          setting.money = read_byte(prompt, setting.money);
          std::snprintf(prompt, sizeof(prompt), "Private room? (0/1) [%u]: ",
                        static_cast<unsigned>(setting.is_private));
          int is_private = read_int(prompt, setting.is_private);
          if (is_private == 0 || is_private == 1)
            setting.is_private = static_cast<uint8_t>(is_private);
          else
            std::puts("Expected 0 or 1; keeping the previous value.");
          if (setting.is_private) {
            std::string password_prompt =
                "Room password [" + setting.password + "]: ";
            std::string password = read_line(password_prompt.c_str());
            if (!password.empty())
              setting.password = password;
          } else {
            setting.password.clear();
          }

          if (save_config(config, config_file)) {
            std::printf("Saved setting %ld to %s\n", profile_number,
                        config_file.c_str());
            if (stage != ClientStage::LOBBY)
              send_login(fd, config);
          }
        }
      } else if (command == "help") {
        if (stage == ClientStage::LOBBY)
          print_lobby_menu();
        else if (stage == ClientStage::ROOM)
          print_room_menu();
        else
          print_game_menu();
      } else {
        std::puts("Unknown command. Type 'help' for commands.");
      }
      if (running)
        print_prompt(stage);
    }
  }

  close(fd);
  return 0;
}

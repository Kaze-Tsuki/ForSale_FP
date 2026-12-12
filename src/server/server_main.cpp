// network headers
#include <arpa/inet.h>
#include "server_log.hpp"
#include <netinet/in.h>
#include <sys/socket.h>

#include <sys/eventfd.h>
#include <sys/poll.h>

#include <memory>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// my headers
#include "context/context.hpp"
#include "game/game.hpp"
#include "lobby/lobby.hpp"
#include "srv_lib/room.hpp"

#define PORT 8888

int main() {
  SLOG("Program start\n");
  auto context = std::make_shared<ServerContext>();
  SLOG("Data init complete\n");

  int server_fd;
  ssize_t valread;
  struct sockaddr_in address;
  socklen_t addrlen = sizeof(address);

  if ((server_fd = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
    perror("socket failed\n");
    exit(EXIT_FAILURE);
  }

  memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = INADDR_ANY;
  address.sin_port = htons(PORT);

  int opt = 1;
  if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
    perror("setsockopt(SO_REUSEADDR) failed");
    close(server_fd);
    exit(1);
  }

  if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
    perror("bind error");
    exit(EXIT_FAILURE);
  }

  if (listen(server_fd, 100) < 0) {
    perror("listen failed");
    exit(EXIT_FAILURE);
  }

  SLOG("Socket setup ok\n");

  while (1) {
    int connfd = accept(server_fd, (struct sockaddr *)&address, &addrlen);
    if (connfd < 0) {
      perror("Accept failed");
      continue;
    }
    SLOG("Client %d connected\n", connfd);
    context->lobby_pool_->push_connection(
        {RoomEvent::NORMMAL_CONNECTION, connfd});
  }

  close(server_fd);

  return 0;
}

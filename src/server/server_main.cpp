// network headers
#include <arpa/inet.h>
#include "server_log.hpp"
#include <netinet/in.h>
#include <sys/socket.h>

#include <sys/eventfd.h>
#include <sys/poll.h>
#include <sys/resource.h>

#include <errno.h>
#include <time.h>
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

#define DEFAULT_PORT 8888
// Burst connects (e.g. server open) should queue in the kernel
// instead of being refused while the single accept loop hands
// fds to the lobby pool.
#define LISTEN_BACKLOG 4096

int main(int argc, char *argv[]) {
  int port = DEFAULT_PORT;
  if (argc > 2) {
    fprintf(stderr, "Usage: %s [port]\n", argv[0]);
    return EXIT_FAILURE;
  }
  if (argc == 2) {
    char *end = nullptr;
    long parsed = strtol(argv[1], &end, 10);
    if (end == argv[1] || *end != '\0' || parsed < 1 || parsed > 65535) {
      fprintf(stderr, "Usage: %s [port]  (port: 1-65535)\n", argv[0]);
      return EXIT_FAILURE;
    }
    port = static_cast<int>(parsed);
  }
  // Raise the fd soft limit: a default 1024 cap silently strangles
  // accept() at ~1000 clients (EMFILE) while TCP connects still
  // succeed in the backlog, so clients hang without TRANSFER_LOBBY.
  struct rlimit rl;
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
    const rlim_t want = 65536;
    if (rl.rlim_cur < want) {
      rl.rlim_cur = rl.rlim_max < want ? rl.rlim_max : want;
      setrlimit(RLIMIT_NOFILE, &rl);
    }
    if (rl.rlim_cur < 8192)
      SLOG_WARN("fd soft limit is only %lu; many clients will fail\n",
                (unsigned long)rl.rlim_cur);
  }
  SLOG("Program start, listening port %d\n", port);
  auto context = std::make_shared<ServerContext>();
  SLOG("Data init complete\n");

  int server_fd;
  ssize_t valread;
  struct sockaddr_in address;
  socklen_t addrlen = sizeof(address);

  if ((server_fd = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
    SLOG_ERROR("socket failed: %s\n", strerror(errno));
    exit(EXIT_FAILURE);
  }

  memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = INADDR_ANY;
  address.sin_port = htons(static_cast<uint16_t>(port));

  int opt = 1;
  if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
    SLOG_ERROR("setsockopt(SO_REUSEADDR) failed: %s\n", strerror(errno));
    close(server_fd);
    exit(1);
  }

  if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
    SLOG_ERROR("bind error: %s\n", strerror(errno));
    exit(EXIT_FAILURE);
  }

  if (listen(server_fd, LISTEN_BACKLOG) < 0) {
    SLOG_ERROR("listen failed: %s\n", strerror(errno));
    exit(EXIT_FAILURE);
  }

  SLOG("Socket setup ok\n");

  while (1) {
    int connfd = accept(server_fd, (struct sockaddr *)&address, &addrlen);
    if (connfd < 0) {
      // EMFILE/ENFILE: retrying immediately busy-loops and floods
      // the log; back off and log at most once per second.
      static time_t last_accept_log = 0;
      time_t now = time(nullptr);
      if (now != last_accept_log) {
        last_accept_log = now;
        SLOG_ERROR("Accept failed: %s\n", strerror(errno));
      }
      if (errno == EMFILE || errno == ENFILE)
        usleep(100 * 1000);
      continue;
    }
    SLOG("Client %d connected\n", connfd);
    context->lobby_pool_->push_connection(
        {RoomEvent::NORMMAL_CONNECTION, connfd});
  }

  close(server_fd);

  return 0;
}

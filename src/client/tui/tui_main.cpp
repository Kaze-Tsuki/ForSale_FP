#include "client_config.hpp"
#include "client_protocol.hpp"
#include "tui_app.hpp"

#include <cstdio>
#include <cstdlib>

int main(int argc, char **argv) {
  if (argc < 3 || argc > 4) {
    std::fprintf(stderr, "Usage: %s <server-ip> <port> [config-file]\n",
                 argv[0]);
    return -1;
  }

  const auto config_file = resolve_config_path(argc, argv);
  SavedConfig config;
  if (!load_config(config, config_file))
    return -1;

  int port = std::atoi(argv[2]);
  int fd = connect_server(argv[1], port);
  if (fd < 0)
    return -1;

  TuiApp app(fd, config, config_file, argv[1], port);
  return app.run();
}

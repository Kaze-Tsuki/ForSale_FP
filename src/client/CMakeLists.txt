# CLI client: the original line-based interactive client.
add_executable(
  client_app
  cli/client_main.cpp
  cli/client_ui.cpp
  cli/cli_events.cpp
  client_config.cpp
  client_protocol.cpp
)

target_include_directories(
  client_app
  PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_precompile_headers(client_app PRIVATE
  <sys/socket.h>
  <netinet/in.h>
  <arpa/inet.h>
)


target_link_libraries(client_app PRIVATE data ${CURSES_LIBRARIES})
target_include_directories(client_app PRIVATE ${CURSES_INCLUDE_DIRS})

# TUI client: the same game over ncurses.
add_executable(
  client_tui
  tui/tui_main.cpp
  tui/tui_app.cpp
  client_config.cpp
  client_protocol.cpp
)

target_include_directories(
  client_tui
  PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_precompile_headers(client_tui PRIVATE
  <sys/socket.h>
  <netinet/in.h>
  <arpa/inet.h>
)

target_link_libraries(client_tui PRIVATE data ${CURSES_LIBRARIES})
target_include_directories(client_tui PRIVATE ${CURSES_INCLUDE_DIRS})

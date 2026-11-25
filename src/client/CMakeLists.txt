add_executable(
  client_app
  client_main.cpp
  client_config.cpp
  client_protocol.cpp
  client_ui.cpp
)

target_include_directories(
  client_app
  PRIVATE ${CMAKE_SOURCE_DIR}/include
)
target_precompile_headers(client_app PRIVATE
  <sys/socket.h>
  <netinet/in.h>
  <arpa/inet.h>
)


target_link_libraries(client_app PRIVATE data ${CURSES_LIBRARIES})
target_include_directories(client_app PRIVATE ${CURSES_INCLUDE_DIRS})

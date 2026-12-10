add_executable(server_app
  server_main.cpp
  context/context.cpp
  game/game.cpp
  game/game_helper.cpp
  lobby/lobby.cpp
  ../helper/data/packet.cpp
  ../helper/rule/rule.cpp
)

target_include_directories(
  server_app
  PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/srv_lib
)
target_precompile_headers(server_app PRIVATE
  <sys/socket.h>
  <netinet/in.h>
  <arpa/inet.h>
)

target_link_libraries(server_app PRIVATE logger)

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

# Live console logging (SLOG): on by default except in Release, where
# SLOG info lines are compiled out and only SLOG_WARN / SLOG_ERROR
# reach the Logger file, keeping per-packet log cost off the hot path.
if(CMAKE_BUILD_TYPE STREQUAL "Release")
  set(FORSALE_LIVE_LOG_DEFAULT OFF)
else()
  set(FORSALE_LIVE_LOG_DEFAULT ON)
endif()
option(FORSALE_LIVE_LOG "Enable live printf logging in the server"
       ${FORSALE_LIVE_LOG_DEFAULT})
if(FORSALE_LIVE_LOG)
  target_compile_definitions(server_app PRIVATE FORSALE_LIVE_LOG)
endif()
message(STATUS "Server live log: ${FORSALE_LIVE_LOG}")

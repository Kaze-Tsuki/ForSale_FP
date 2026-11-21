add_executable(server_app server_main.cpp)

target_include_directories(
  server_app
  PRIVATE ${CMAKE_SOURCE_DIR}/includes
)
target_precompile_headers(server_app PRIVATE
  <sys/socket.h>
  <netinet/in.h>
  <arpa/inet.h>
)

target_link_libraries(server_app PRIVATE logger)

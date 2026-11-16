add_executable(
  client_app
  client_main.cpp
)

target_include_directories(
  client_app
  PRIVATE ${CMAKE_SOURCE_DIR}/include
)

target_link_libraries(client_app PRIVATE helper logger ${CURSES_LIBRARIES})
target_include_directories(client_app PRIVATE ${CURSES_INCLUDE_DIRS})

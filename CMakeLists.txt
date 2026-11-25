cmake_minimum_required(VERSION 3.16)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STATNDARD_REQUIRED ON)

# project name
project(ForSale CXX)


# ncursees for client
find_package(Curses REQUIRED)

add_subdirectory(src/helper)
add_subdirectory(src/client)
add_subdirectory(src/server)
add_subdirectory(src/logger)

# test
add_subdirectory(src/test)


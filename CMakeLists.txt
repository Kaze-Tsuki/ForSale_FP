cmake_minimum_required(VERSION 3.16)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STATNDARD_REQUIRED ON)

# project name
project(ForSale CXX)


# ncursees for client
find_package(Curses REQUIRED)

add_subdirectory(src/mylib)
add_subdirectory(src/cli)
add_subdirectory(src/srv)
add_subdirectory(src/logger)


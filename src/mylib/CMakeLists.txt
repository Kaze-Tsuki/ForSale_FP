
add_library(mylib packet.cpp)

target_include_directories(mylib PRIVATE ${CMAKE_SOURCE_DIR}/include)


add_library(data data/packet.cpp)

target_include_directories(data PRIVATE ${CMAKE_SOURCE_DIR}/include)

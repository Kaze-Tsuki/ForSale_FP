add_library(logger STATIC logger.cpp)

target_include_directories(
  logger
  PUBLIC ${CMAKE_SOURCE_DIR}/include
)

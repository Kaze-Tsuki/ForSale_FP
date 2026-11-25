add_executable(test_data test_struct.cpp)

target_include_directories(test_data PRIVATE ${CMAKE_SOURCE_DIR}/include/data)

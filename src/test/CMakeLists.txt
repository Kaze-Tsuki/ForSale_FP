add_executable(test_data test_struct.cpp)

target_include_directories(test_data PRIVATE ${CMAKE_SOURCE_DIR}/include/data)

add_executable(stress_test stress_test.cpp)
target_include_directories(stress_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(stress_test PRIVATE data)

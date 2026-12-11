add_executable(test_generator test_generator.cpp)
target_link_libraries(test_generator PRIVATE va_generator)
add_test(NAME generator COMMAND test_generator)

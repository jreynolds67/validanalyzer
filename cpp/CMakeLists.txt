cmake_minimum_required(VERSION 3.20)
project(valid_analyzer LANGUAGES CXX)

# The appliance (spec 5.2c): one C++ application. This file currently
# builds the platform-neutral core library and its tests; the DeckLink
# binding (Windows) and the service executable are added later.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

if(MSVC)
  add_compile_options(/W4 /permissive- /utf-8)
else()
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()
# No -ffast-math / /fp:fast anywhere: the decoder must match the Python
# reference to 1 us, which needs strict IEEE double arithmetic.

add_library(valid_core
  src/dsp.cpp
  src/audio.cpp
  src/video.cpp
  src/analysis.cpp
  src/json.cpp
  src/profile.cpp
  src/live.cpp
)
target_include_directories(valid_core PUBLIC include)

enable_testing()

add_executable(test_gap_edge tests/test_gap_edge.cpp)
target_link_libraries(test_gap_edge PRIVATE valid_core)
add_test(NAME gap_edge COMMAND test_gap_edge)

add_executable(test_vectors tests/test_vectors.cpp)
target_link_libraries(test_vectors PRIVATE valid_core)
set(VALID_VECTORS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../build/vectors" CACHE PATH
    "Vectors exported by tests/export_vectors.py")
add_test(NAME reference_vectors COMMAND test_vectors "${VALID_VECTORS_DIR}")
set_tests_properties(reference_vectors PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_analysis tests/test_analysis.cpp)
target_link_libraries(test_analysis PRIVATE valid_core)
add_test(NAME reference_analysis COMMAND test_analysis "${VALID_VECTORS_DIR}")
set_tests_properties(reference_analysis PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_profile tests/test_profile.cpp)
target_link_libraries(test_profile PRIVATE valid_core)
add_test(NAME profile COMMAND test_profile "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

add_executable(test_live_replay tests/test_live_replay.cpp)
target_link_libraries(test_live_replay PRIVATE valid_core)
add_test(NAME live_replay COMMAND test_live_replay "${VALID_VECTORS_DIR}")
set_tests_properties(live_replay PROPERTIES SKIP_RETURN_CODE 77)

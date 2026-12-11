# C++20 appliance tree (spec section 5.1, layout per section 14).
#
# Only the generator (spec section 15) exists so far. It builds and runs
# without DeckLink hardware: output goes to files, which the Python
# reference decoder in tools/decode measures back. The DeckLink output
# engine (section 15.3) slots in behind the same frame/audio interfaces
# once hardware arrives.

cmake_minimum_required(VERSION 3.20)
project(validanalyzer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

if(MSVC)
  add_compile_options(/W4)
else()
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()

# FreeType renders ident text from an operator-supplied TTF/OTF font.
# Optional: without it the generator still builds, and refuses --font.
find_package(Freetype)

add_subdirectory(src/generator)
add_subdirectory(src/app)

include(CTest)
if(BUILD_TESTING)
  add_subdirectory(tests/cpp)
endif()

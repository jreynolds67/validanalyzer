add_library(va_generator STATIC
  format.cpp
  audio.cpp
  background.cpp
  clock.cpp
  text.cpp
  frame.cpp
  generator.cpp
  file_output.cpp
)
target_include_directories(va_generator PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

if(FREETYPE_FOUND)
  target_link_libraries(va_generator PUBLIC Freetype::Freetype)
  target_compile_definitions(va_generator PUBLIC VA_HAVE_FREETYPE=1)
endif()

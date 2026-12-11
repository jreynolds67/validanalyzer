cmake_minimum_required(VERSION 3.20)
project(valid_analyzer LANGUAGES CXX)

# The appliance (spec 5.2c): one C++ application. This file currently
# builds the platform-neutral core library, the `valid` executable and the
# tests; the DeckLink binding (Windows) is added later.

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

# The web UI page, compiled into the binary (spec 9.1).
set(VALID_WEB_ASSETS "${CMAKE_CURRENT_BINARY_DIR}/web_assets.cpp")
add_custom_command(
  OUTPUT "${VALID_WEB_ASSETS}"
  COMMAND "${CMAKE_COMMAND}" -DIN="${CMAKE_CURRENT_SOURCE_DIR}/web/index.html"
          -DOUT="${VALID_WEB_ASSETS}" -DNAME=kIndexHtml -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/web/index.html" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake"
  COMMENT "Embedding web/index.html")

add_library(valid_core
  src/dsp.cpp
  src/audio.cpp
  src/video.cpp
  src/analysis.cpp
  src/json.cpp
  src/profile.cpp
  src/live.cpp
  src/source.cpp
  src/calibration.cpp
  src/service.cpp
  src/web.cpp
  src/jpeg.cpp
  src/ingest.cpp
  src/idents.cpp
  src/genpanel.cpp
  src/genbridge.cpp
  src/png.cpp
  src/meter.cpp
  "${VALID_WEB_ASSETS}"
)

# The generator (spec 15): sequence synthesis, clock and crosshair, RP 198
# background, ident text (stb_truetype, vendored) and file output.
add_library(valid_gen
  src/gen/format.cpp
  src/gen/audio.cpp
  src/gen/frame.cpp
  src/gen/background.cpp
  src/gen/clock.cpp
  src/gen/text.cpp
  src/gen/generator.cpp
  src/gen/file_output.cpp
  src/gen/cli.cpp
  src/gen/loopback.cpp
)
target_include_directories(valid_gen PUBLIC include PRIVATE third_party)
target_link_libraries(valid_gen PUBLIC Threads::Threads)
target_include_directories(valid_core PUBLIC include)
find_package(Threads REQUIRED)
target_link_libraries(valid_core PUBLIC Threads::Threads valid_gen)
if(WIN32)
  target_link_libraries(valid_core PUBLIC ws2_32)
endif()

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

# The live loop driven from raw pixels: the 720p reference decoded by
# ffmpeg (coded raster restored, as filemode does), natively and upscaled
# to 1080p. Needs ffmpeg, media/ and the exported vectors; skipped otherwise.
find_program(FFMPEG ffmpeg)
set(VALID_REF_MEDIA "${CMAKE_CURRENT_SOURCE_DIR}/../media/valid_ref_720p5994.mov")
set(VALID_REF_VF "scale=in_range=tv:out_range=pc,pad=1280:720:(ow-iw)/2:(oh-ih)/2")
foreach(fmt "720;1280;720;" "1080;1920;1080;,scale=1920:1080:flags=lanczos")
  list(GET fmt 0 tag)
  list(GET fmt 1 w)
  list(GET fmt 2 h)
  list(GET fmt 3 extra)
  add_test(NAME live_frames_${tag}p COMMAND sh -c
    "[ -x '${FFMPEG}' ] && [ -f '${VALID_REF_MEDIA}' ] && [ -d '${VALID_VECTORS_DIR}/reference_720p5994' ] || exit 77; \
'${FFMPEG}' -v error -i '${VALID_REF_MEDIA}' -map 0:v:0 -vf '${VALID_REF_VF}${extra}' -pix_fmt gray -f rawvideo - | \
'$<TARGET_FILE:test_live_replay>' --frames '${VALID_VECTORS_DIR}/reference_720p5994' ${w} ${h} \
'${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles/valid8_${tag}p5994.json'")
  set_tests_properties(live_frames_${tag}p PROPERTIES SKIP_RETURN_CODE 77)
endforeach()

# The appliance executable (spec 9.3): valid run / analyze / profiles.
add_executable(valid app/main.cpp)
target_link_libraries(valid PRIVATE valid_core valid_gen)

add_executable(test_generator tests/test_generator.cpp)
target_link_libraries(test_generator PRIVATE valid_gen)
add_test(NAME generator COMMAND test_generator)

add_executable(test_loopback tests/test_loopback.cpp)
target_link_libraries(test_loopback PRIVATE valid_core valid_gen)
add_test(NAME loopback COMMAND test_loopback "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

# Coherence (sub-sample inter-channel delay) and polarity, read blind
# through the loopback.
add_executable(test_coherence tests/test_coherence.cpp)
target_link_libraries(test_coherence PRIVATE valid_core valid_gen)
add_test(NAME coherence COMMAND test_coherence "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

# Generator -> file -> `valid analyze`, differential to 0.1 ms on all 16
# channels. Needs ffmpeg; skipped otherwise.
add_test(NAME generator_roundtrip COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/generator_roundtrip.sh"
  "$<TARGET_FILE:valid>" "${CMAKE_CURRENT_SOURCE_DIR}/.." "${CMAKE_CURRENT_BINARY_DIR}/gen_roundtrip")
set_tests_properties(generator_roundtrip PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_service tests/test_service.cpp)
target_link_libraries(test_service PRIVATE valid_core)
add_test(NAME service COMMAND test_service "${CMAKE_CURRENT_SOURCE_DIR}/..")

add_executable(test_web tests/test_web.cpp)
target_link_libraries(test_web PRIVATE valid_core)
add_test(NAME web COMMAND test_web)

add_executable(test_meter tests/test_meter.cpp)
target_link_libraries(test_meter PRIVATE valid_core)
add_test(NAME meter COMMAND test_meter)

add_executable(test_idents tests/test_idents.cpp)
target_link_libraries(test_idents PRIVATE valid_core)
add_test(NAME idents COMMAND test_idents)

add_executable(test_jpeg tests/test_jpeg.cpp)
target_link_libraries(test_jpeg PRIVATE valid_core)
add_test(NAME jpeg COMMAND test_jpeg)

cmake_minimum_required(VERSION 3.20)
project(valid_analyzer LANGUAGES CXX)

# The appliance (spec 5.2c): one C++ application. This file currently
# builds the platform-neutral core library, the DeckLink layer (with a
# software mock card everywhere, and the Blackmagic SDK binding when
# VALID_DECKLINK is on), the `valid` executable and the tests.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# windows.h (via winsock2.h) defines min/max macros that break std::max;
# MSVC defines M_PI only with _USE_MATH_DEFINES.
if(WIN32)
  add_compile_definitions(NOMINMAX _USE_MATH_DEFINES)
endif()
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

# The voice-ident word clips (src/gen/voice.cpp), compiled into the binary.
set(VALID_VOICE_ASSETS "${CMAKE_CURRENT_BINARY_DIR}/voice_assets.cpp")
add_custom_command(
  OUTPUT "${VALID_VOICE_ASSETS}"
  COMMAND "${CMAKE_COMMAND}" -DIN="${CMAKE_CURRENT_SOURCE_DIR}/assets/voice/words.bin"
          -DOUT="${VALID_VOICE_ASSETS}" -DNS=valid::gen::assets -DNAME=kVoiceWords
          -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_bin.cmake"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/assets/voice/words.bin" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_bin.cmake"
  COMMENT "Embedding assets/voice/words.bin")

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
  src/logfile.cpp
  src/route_file.cpp
  src/log_writer.cpp
  src/web.cpp
  src/password.cpp
  src/single_instance.cpp
  src/jpeg.cpp
  src/ingest.cpp
  src/idents.cpp
  src/genpanel.cpp
  src/genbridge.cpp
  src/png.cpp
  src/meter.cpp
  src/raster_check.cpp
  src/repeat_repair.cpp
  src/blits.cpp
  src/phone.cpp
  src/auto_reader.cpp
  src/qrmon.cpp
  "${VALID_WEB_ASSETS}"
)

# QR codes (phone app and generator, QR Notes.md): the payload format plus
# vendored quirc (finding and reading, ISC) and qrcodegen (drawing, MIT).
# Used by the reader and the generator.
enable_language(C)
set(VALID_QR_VENDOR
  third_party/quirc/decode.c
  third_party/quirc/identify.c
  third_party/quirc/quirc.c
  third_party/quirc/version_db.c
  third_party/qrcodegen/qrcodegen.cpp)
set_source_files_properties(${VALID_QR_VENDOR} PROPERTIES COMPILE_OPTIONS "$<IF:$<C_COMPILER_ID:MSVC>,/W0,-w>")
add_library(valid_qr src/qr.cpp ${VALID_QR_VENDOR})
target_include_directories(valid_qr PUBLIC include PRIVATE third_party)

# Transport timing against the PTP frame grid (valid/transport.hpp):
# used by every Source and by the DeckLink binding and mock card.
add_library(valid_transport src/transport.cpp)
target_include_directories(valid_transport PUBLIC include)

# Wall-clock time (NTP) for absolute latency, and thread priority: shared by
# reader and generator.
add_library(valid_utc src/utc.cpp src/low_priority.cpp)
target_include_directories(valid_utc PUBLIC include)
find_package(Threads REQUIRED)
target_link_libraries(valid_utc PUBLIC Threads::Threads)
if(WIN32)
  target_link_libraries(valid_utc PUBLIC ws2_32)
endif()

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
  src/gen/qr_beacon.cpp
  src/gen/voice.cpp
  "${VALID_VOICE_ASSETS}"
)
target_include_directories(valid_gen PUBLIC include PRIVATE third_party)
target_link_libraries(valid_gen PUBLIC Threads::Threads valid_qr valid_utc)
target_include_directories(valid_core PUBLIC include)
find_package(Threads REQUIRED)

# DeckLink (spec 5.2, 15.3): capture source, generator playout and the mock
# card are plain C++. Only src/decklink/sdk_card.cpp includes the Blackmagic
# headers (vendored in third_party/decklink, see its README); it is built
# when VALID_DECKLINK is on, the default on Windows. On macOS/Linux it can be
# turned on to build against the vendored .h headers; the driver library
# itself is loaded at run time from Desktop Video.
if(WIN32)
  set(_valid_decklink_default ON)
else()
  set(_valid_decklink_default OFF)
endif()
# ST 2110 diagnostics (build plan item 10): SDP parsing and the PTP /
# audio flow layout line. Plain C++, no SDK types; the cards report into it.
add_library(valid_st2110 src/st2110.cpp)
target_include_directories(valid_st2110 PUBLIC include)

option(VALID_DECKLINK "Build the Blackmagic DeckLink SDK binding" ${_valid_decklink_default})
add_library(valid_decklink
  src/decklink/card.cpp
  src/decklink/v210.cpp
  src/decklink/mock.cpp
  src/decklink/capture.cpp
  src/decklink/playout.cpp
  src/decklink/timed_send.cpp
)
target_include_directories(valid_decklink PUBLIC include)
target_link_libraries(valid_decklink PUBLIC valid_gen valid_transport valid_st2110 Threads::Threads)
if(VALID_DECKLINK)
  set(_dl "${CMAKE_CURRENT_SOURCE_DIR}/third_party/decklink")
  target_sources(valid_decklink PRIVATE src/decklink/sdk_card.cpp)
  target_compile_definitions(valid_decklink PRIVATE VALID_DECKLINK_SDK=1)
  if(WIN32)
    # MIDL turns the SDK's .idl into DeckLinkAPI_h.h + DeckLinkAPI_i.c.
    set(_midl_out "${CMAKE_CURRENT_BINARY_DIR}/decklink_midl")
    file(MAKE_DIRECTORY "${_midl_out}")
    add_custom_command(
      OUTPUT "${_midl_out}/DeckLinkAPI_h.h" "${_midl_out}/DeckLinkAPI_i.c"
      COMMAND midl /nologo /env x64 /h DeckLinkAPI_h.h /iid DeckLinkAPI_i.c /tlb DeckLinkAPI.tlb
              /I "${_dl}/Win/include" /out "${_midl_out}" "${_dl}/Win/include/DeckLinkAPI.idl"
      DEPENDS "${_dl}/Win/include/DeckLinkAPI.idl"
      COMMENT "MIDL: DeckLink SDK interfaces")
    # The GUID definitions are C (as C++ their consts would get internal linkage).
    enable_language(C)
    target_sources(valid_decklink PRIVATE "${_midl_out}/DeckLinkAPI_i.c")
    target_include_directories(valid_decklink PRIVATE "${_midl_out}")
    target_link_libraries(valid_decklink PRIVATE ole32 oleaut32 winmm)
  elseif(APPLE)
    target_sources(valid_decklink PRIVATE "${_dl}/Mac/include/DeckLinkAPIDispatch.cpp")
    target_include_directories(valid_decklink SYSTEM PRIVATE "${_dl}/Mac/include")
    target_link_libraries(valid_decklink PRIVATE "-framework CoreFoundation")
  else()
    target_sources(valid_decklink PRIVATE "${_dl}/Linux/include/DeckLinkAPIDispatch.cpp")
    target_include_directories(valid_decklink SYSTEM PRIVATE "${_dl}/Linux/include")
    target_link_libraries(valid_decklink PRIVATE ${CMAKE_DL_LIBS})
  endif()
endif()

target_link_libraries(valid_core PUBLIC Threads::Threads valid_gen valid_decklink valid_transport valid_st2110 valid_qr valid_utc)
if(WIN32)
  target_link_libraries(valid_core PUBLIC ws2_32)
endif()

enable_testing()

add_executable(test_dsp tests/test_dsp.cpp)
target_link_libraries(test_dsp PRIVATE valid_core)
add_test(NAME dsp COMMAND test_dsp)

add_executable(test_gap_edge tests/test_gap_edge.cpp)
target_link_libraries(test_gap_edge PRIVATE valid_core)
add_test(NAME gap_edge COMMAND test_gap_edge)

add_executable(test_vectors tests/test_vectors.cpp)
target_link_libraries(test_vectors PRIVATE valid_core)
set(VALID_VECTORS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../build/vectors" CACHE PATH
    "Vectors exported by python_deprecated/tests/export_vectors.py")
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
# ffmpeg (coded raster restored, as python_deprecated/filemode does), natively and upscaled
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
add_executable(test_voice tests/test_voice.cpp)
target_link_libraries(test_voice PRIVATE valid_gen)
add_test(NAME voice COMMAND test_voice)

# Phone mode: synthetic camera scenes read blind; and a real recording of
# the app through a camera when media/ has it (skipped otherwise).
add_executable(test_phone tests/test_phone.cpp)
target_link_libraries(test_phone PRIVATE valid_core valid_gen)
add_test(NAME phone COMMAND test_phone --profiles "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")
# Any "... through camera.mov" serves, so a copy under an older name still runs.
file(GLOB VALID_PHONE_MEDIA "${CMAKE_CURRENT_SOURCE_DIR}/../media/*through camera.mov")
list(APPEND VALID_PHONE_MEDIA "${CMAKE_CURRENT_SOURCE_DIR}/../media/Phone through camera.mov")
list(GET VALID_PHONE_MEDIA 0 VALID_PHONE_MEDIA)
add_test(NAME phone_camera COMMAND sh -c
  "[ -f \"$1\" ] && command -v ffmpeg >/dev/null || exit 77; exec \"$0\" \"$1\" 80 4"
  $<TARGET_FILE:test_phone> "${VALID_PHONE_MEDIA}")
set_tests_properties(phone_camera PROPERTIES SKIP_RETURN_CODE 77)
# The app's own screen recording: variable frame rate, read at its own
# frame timestamps (every cycle within ~1 ms of truth +0.6 ms; it was read
# as 120 fps CFR before, which scattered the cycles over 7 ms).
file(GLOB VALID_PHONE_REF "${CMAKE_CURRENT_SOURCE_DIR}/../media/*_ref.mov")
list(APPEND VALID_PHONE_REF "${CMAKE_CURRENT_SOURCE_DIR}/../media/phone_ref.mov")
list(GET VALID_PHONE_REF 0 VALID_PHONE_REF)
add_test(NAME phone_ref COMMAND sh -c
  "[ -f \"$1\" ] && command -v ffmpeg >/dev/null || exit 77; exec \"$0\" \"$1\" 0.6 1"
  $<TARGET_FILE:test_phone> "${VALID_PHONE_REF}")
set_tests_properties(phone_ref PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_loopback tests/test_loopback.cpp)
target_link_libraries(test_loopback PRIVATE valid_core valid_gen)
add_test(NAME loopback COMMAND test_loopback "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

# Live loop robustness: silent low channels, a tone change without
# silence, impulsive audio and a noise floor, through the loopback.
add_executable(test_logfile tests/test_logfile.cpp)
target_link_libraries(test_logfile PRIVATE valid_core)
add_test(NAME logfile COMMAND test_logfile)

add_executable(test_live_robust tests/test_live_robust.cpp)
target_link_libraries(test_live_robust PRIVATE valid_core valid_gen)
# One test per case, so they can run side by side.
foreach(case odd_channels lost_picture dropout_recovery tone_switch voice_idents stream_stops noisy_picture noisy_audio damaged_picture old_rows)
  add_test(NAME live_robust_${case} COMMAND test_live_robust "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" ${case})
endforeach()

add_executable(test_live_early_left tests/test_live_early_left.cpp)
target_link_libraries(test_live_early_left PRIVATE valid_core valid_gen)
add_test(NAME live_early_left COMMAND test_live_early_left "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

add_executable(test_live_cuts tests/test_live_cuts.cpp)
target_link_libraries(test_live_cuts PRIVATE valid_core valid_gen)
add_test(NAME live_cuts COMMAND test_live_cuts "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

add_executable(test_live_dropouts tests/test_live_dropouts.cpp)
target_link_libraries(test_live_dropouts PRIVATE valid_core valid_gen)
# One test per kind of fault, so they can run side by side.
foreach(kind swap mute start black shift)
  add_test(NAME live_dropouts_${kind} COMMAND test_live_dropouts "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" ${kind})
endforeach()

# Tone estimates and QR search on their own threads read what they do on
# the measurement thread.
add_executable(test_background tests/test_background.cpp)
target_link_libraries(test_background PRIVATE valid_core valid_gen)
add_test(NAME background COMMAND test_background "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

add_executable(test_rotation tests/test_rotation.cpp)
target_link_libraries(test_rotation PRIVATE valid_core valid_gen)
# Three parts, so they can run side by side; each reads the upright picture too.
foreach(part gamma large small)
  add_test(NAME rotation_${part} COMMAND test_rotation "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" ${part})
endforeach()

# Reading stability: a one-cycle outlier, a real step, a mono-summed pair,
# and one video epoch per cycle across channels.
add_executable(test_live_stability tests/test_live_stability.cpp)
target_link_libraries(test_live_stability PRIVATE valid_core valid_gen)
add_test(NAME live_stability COMMAND test_live_stability "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

# The rule for "every channel moved at once".
add_executable(test_common_move tests/test_common_move.cpp)
target_link_libraries(test_common_move PRIVATE valid_core)
add_test(NAME common_move COMMAND test_common_move)

# Coherence (sub-sample inter-channel delay) and polarity, read blind
# through the loopback.
add_executable(test_coherence tests/test_coherence.cpp)
target_link_libraries(test_coherence PRIVATE valid_core valid_gen)
add_test(NAME coherence COMMAND test_coherence "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

# BLITS A/V timing (+/-6 s against the ring's BLITS turn) and tone level,
# read blind through the loopback.
add_executable(test_blits_live tests/test_blits_live.cpp)
target_link_libraries(test_blits_live PRIVATE valid_core valid_gen)
add_test(NAME blits_live COMMAND test_blits_live "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

# Generator -> file -> `valid analyze`, differential to 0.1 ms on all 16
# channels. Needs ffmpeg; skipped otherwise.
add_test(NAME generator_roundtrip COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/generator_roundtrip.sh"
  "$<TARGET_FILE:valid>" "${CMAKE_CURRENT_SOURCE_DIR}/.." "${CMAKE_CURRENT_BINARY_DIR}/gen_roundtrip")
set_tests_properties(generator_roundtrip PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_decklink tests/test_decklink.cpp)
target_link_libraries(test_decklink PRIVATE valid_core valid_decklink)
foreach(part stepped realtime)
  add_test(NAME decklink_${part} COMMAND test_decklink "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" ${part})
endforeach()
# Its mock cards run in real time, as service below.
set_tests_properties(decklink_realtime PROPERTIES RUN_SERIAL TRUE)

add_executable(test_timed_send tests/test_timed_send.cpp)
target_link_libraries(test_timed_send PRIVATE valid_decklink)
if(WIN32)
  target_link_libraries(test_timed_send PRIVATE winmm)
endif()
add_test(NAME timed_send COMMAND test_timed_send)
# Times every picture against a real clock, as web below.
set_tests_properties(timed_send PROPERTIES RUN_SERIAL TRUE)
add_executable(test_input_group tests/test_input_group.cpp)
target_link_libraries(test_input_group PRIVATE valid_decklink)
add_test(NAME input_group COMMAND test_input_group)

add_executable(test_format_change tests/test_format_change.cpp)
target_link_libraries(test_format_change PRIVATE valid_core valid_decklink)
add_test(NAME format_change_card COMMAND test_format_change "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" card)
add_test(NAME format_change_service COMMAND test_format_change "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" service)
add_test(NAME format_change_two_inputs COMMAND test_format_change "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" service two)

add_executable(test_source_switch tests/test_source_switch.cpp)
target_link_libraries(test_source_switch PRIVATE valid_core valid_decklink)
add_test(NAME source_switch COMMAND test_source_switch "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")
# Latency and Content need generators that run in real time.
set_tests_properties(source_switch PROPERTIES RUN_SERIAL TRUE)

add_executable(test_missing_sound tests/test_missing_sound.cpp)
target_link_libraries(test_missing_sound PRIVATE valid_core valid_decklink)
add_test(NAME missing_sound COMMAND test_missing_sound "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles")

add_executable(test_interlaced tests/test_interlaced.cpp)
target_link_libraries(test_interlaced PRIVATE valid_core valid_decklink)
add_test(NAME interlaced COMMAND test_interlaced "${CMAKE_CURRENT_SOURCE_DIR}/../docs/profiles" "${CMAKE_CURRENT_SOURCE_DIR}/tests/profiles")

add_executable(test_transport tests/test_transport.cpp)
target_link_libraries(test_transport PRIVATE valid_core valid_decklink)
add_test(NAME transport COMMAND test_transport)

add_executable(test_service tests/test_service.cpp)
target_link_libraries(test_service PRIVATE valid_core valid_gen)
add_test(NAME service COMMAND test_service "${CMAKE_CURRENT_SOURCE_DIR}/..")
# Its mock cards run in real time.
set_tests_properties(service PROPERTIES RUN_SERIAL TRUE)
add_test(NAME service_media COMMAND test_service "${CMAKE_CURRENT_SOURCE_DIR}/.." --media)
set_tests_properties(service_media PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_web tests/test_web.cpp)
target_link_libraries(test_web PRIVATE valid_core)
add_test(NAME web COMMAND test_web)
# Timing checks (preview rate, publish latency): a CPU-starved reader thread
# misses frames the server rightly skips, so never share the CPU with other tests.
set_tests_properties(web PROPERTIES RUN_SERIAL TRUE)

add_executable(test_single_instance tests/test_single_instance.cpp)
target_link_libraries(test_single_instance PRIVATE valid_core)
add_test(NAME single_instance COMMAND test_single_instance)

add_executable(test_flash tests/test_flash.cpp)
target_link_libraries(test_flash PRIVATE valid_core)
add_test(NAME flash COMMAND test_flash)

add_executable(test_meter tests/test_meter.cpp)
target_link_libraries(test_meter PRIVATE valid_core)
add_test(NAME meter COMMAND test_meter)
add_executable(test_repeat_repair tests/test_repeat_repair.cpp)
target_link_libraries(test_repeat_repair PRIVATE valid_core)
add_test(NAME repeat_repair COMMAND test_repeat_repair)
add_executable(test_blits tests/test_blits.cpp)
target_link_libraries(test_blits PRIVATE valid_core)
add_test(NAME blits COMMAND test_blits)

add_executable(test_idents tests/test_idents.cpp)
target_link_libraries(test_idents PRIVATE valid_core)
add_test(NAME idents COMMAND test_idents)

# Phone app and generator QR: the notes' test vectors, build and parse, drawing
# and finding codes in pictures; and, when the capture logs are next to the
# repo (they hold real device IDs, so never in it), every logged code.
add_executable(test_qr tests/test_qr.cpp)
target_link_libraries(test_qr PRIVATE valid_qr)
add_test(NAME qr COMMAND test_qr)
set(VALID_QR_LOGS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../QR Reader/Readouts" CACHE PATH
    "QR Reader capture logs (QR Notes.md part 8)")
add_test(NAME qr_logs COMMAND test_qr --logs "${VALID_QR_LOGS_DIR}")
set_tests_properties(qr_logs PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_qr_beacon tests/test_qr_beacon.cpp)
target_link_libraries(test_qr_beacon PRIVATE valid_core valid_gen)
add_test(NAME qr_beacon COMMAND test_qr_beacon)

add_executable(test_st2110 tests/test_st2110.cpp)
target_link_libraries(test_st2110 PRIVATE valid_core)
add_test(NAME st2110 COMMAND test_st2110)

add_executable(test_utc tests/test_utc.cpp)
target_link_libraries(test_utc PRIVATE valid_utc)
# Alone: beside a test that keeps every core busy, Windows took over 200 ms to
# wake the test's time server.
add_test(NAME utc COMMAND test_utc)
set_tests_properties(utc PROPERTIES RUN_SERIAL TRUE)

add_executable(test_jpeg tests/test_jpeg.cpp)
target_link_libraries(test_jpeg PRIVATE valid_core)
add_test(NAME jpeg COMMAND test_jpeg)

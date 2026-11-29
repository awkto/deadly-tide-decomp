cmake_minimum_required(VERSION 3.16)
project(deadlytide C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(DT_HEADLESS "Build without SDL: headless modes only (platform_null.c)" OFF)

# SDL3 is the only dependency, built from source and linked statically.
# Emscripten ships its own SDL3 port (--use-port=sdl3) -- skip the fetch there.
if(DT_HEADLESS)
  set(DT_SDL_TARGET "")
  set(DT_PLATFORM_SRC src/platform_null.c)
elseif(EMSCRIPTEN)
  set(DT_SDL_TARGET "")
  add_compile_options(--use-port=sdl3)
  add_link_options(--use-port=sdl3)
else()
  include(FetchContent)
  set(SDL_SHARED OFF CACHE BOOL "" FORCE)
  set(SDL_STATIC ON CACHE BOOL "" FORCE)
  set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
  set(SDL_TESTS OFF CACHE BOOL "" FORCE)
  set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(SDL3
    GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
    GIT_TAG        release-3.2.30
    GIT_SHALLOW    TRUE)
  FetchContent_MakeAvailable(SDL3)
  set(DT_SDL_TARGET SDL3::SDL3-static)
endif()
if(NOT DT_PLATFORM_SRC)
  set(DT_PLATFORM_SRC src/platform.c)
endif()

# Portable core: container reader + codec. No SDL, no threads.
# HUD fonts (third_party/fonts, SIL OFL 1.1) embedded as C arrays.
set(DT_FONTS_C ${CMAKE_CURRENT_BINARY_DIR}/fonts_data.c)
set(DT_FONT_FILES ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/ChakraPetch-Bold.ttf
                  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/IBMPlexMono-Medium.ttf)
add_custom_command(OUTPUT ${DT_FONTS_C}
  COMMAND ${CMAKE_COMMAND} -DOUT=${DT_FONTS_C} -DDISPLAY=${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/ChakraPetch-Bold.ttf
          -DMONO=${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/IBMPlexMono-Medium.ttf -P ${CMAKE_CURRENT_SOURCE_DIR}/embed_fonts.cmake
  DEPENDS ${DT_FONT_FILES} ${CMAKE_CURRENT_SOURCE_DIR}/embed_fonts.cmake VERBATIM)

add_library(dtcore STATIC src/l96.c src/cinepak.c src/scene.c src/sprites.c src/chain.c src/game.c src/bot.c src/freelook.c src/save.c src/peres.c src/menu.c src/upscale.c src/smooth.c third_party/tinf/tinflate.c
            src/vg.c src/hud.c ${DT_FONTS_C})
target_include_directories(dtcore PUBLIC src)
set_source_files_properties(third_party/tinf/tinflate.c PROPERTIES COMPILE_OPTIONS "-w")   # vendored (zlib licence)
if(NOT MSVC)
  target_link_libraries(dtcore PUBLIC m)
endif()

# Platform layer (all SDL calls live in platform.c) + front end.
add_executable(deadlytide src/main.c ${DT_PLATFORM_SRC})
if(NOT EMSCRIPTEN)
  target_sources(deadlytide PRIVATE src/packgen.c)   # motion pack generator (starts RIFE processes)
endif()
target_link_libraries(deadlytide PRIVATE dtcore ${DT_SDL_TARGET})

if(MSVC)
  set(DT_WARN /W4)
else()
  set(DT_WARN -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)
endif()
target_compile_options(dtcore PRIVATE ${DT_WARN})
target_compile_options(deadlytide PRIVATE ${DT_WARN})
if(MSVC)   # fopen etc. are fine; the _s variants are not portable C11
  target_compile_definitions(dtcore PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_compile_definitions(deadlytide PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# Dev tool: dump a PE file's RT_BITMAP resources as PPM (not built for the browser).
if(NOT EMSCRIPTEN)
  add_executable(peres_dump tools/peres_dump.c)
  target_link_libraries(peres_dump PRIVATE dtcore)
  target_compile_options(peres_dump PRIVATE ${DT_WARN})
  if(MSVC)
    target_compile_definitions(peres_dump PRIVATE _CRT_SECURE_NO_WARNINGS)
  endif()
endif()

# Dev tool: every decoded video frame of an L96 file, per segment (input for a smooth pack, tools/smooth/).
if(NOT EMSCRIPTEN)
  add_executable(video_dump tools/video_dump.c)
  target_link_libraries(video_dump PRIVATE dtcore)
  target_compile_options(video_dump PRIVATE ${DT_WARN})
  if(MSVC)
    target_compile_definitions(video_dump PRIVATE _CRT_SECURE_NO_WARNINGS)
  endif()
endif()

# Dev tool: dumps ticks and their display-rate in-betweens (chain_draw_between).
if(NOT EMSCRIPTEN)
  add_executable(between_dump tools/between_dump.c)
  target_link_libraries(between_dump PRIVATE dtcore)
  target_compile_options(between_dump PRIVATE ${DT_WARN})
  if(MSVC)
    target_compile_definitions(between_dump PRIVATE _CRT_SECURE_NO_WARNINGS)
  endif()
endif()

# Dev tool: scripted headless run of the launcher screen (menu.c), dumps PPM frames.
if(NOT EMSCRIPTEN)
  add_executable(menu_test tools/menu_test.c)
  target_link_libraries(menu_test PRIVATE dtcore)
  target_compile_options(menu_test PRIVATE ${DT_WARN})
  if(MSVC)
    target_compile_definitions(menu_test PRIVATE _CRT_SECURE_NO_WARNINGS)
  endif()
endif()

# Fuzz harnesses (libFuzzer; configure with CC=clang -DDT_FUZZ=ON). Dev only.
option(DT_FUZZ "Build libFuzzer harnesses (clang)" OFF)
if(DT_FUZZ)
  foreach(t fuzz_l96 fuzz_cinepak fuzz_peres)
    add_executable(${t} tools/${t}.c)
    target_link_libraries(${t} PRIVATE dtcore)
    target_compile_options(${t} PRIVATE ${DT_WARN} -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
    target_link_options(${t} PRIVATE -fsanitize=fuzzer,address,undefined)
  endforeach()
endif()

if(EMSCRIPTEN)
  # Browser build: deadlytide.js + deadlytide.wasm, driven by web/index.html. The user's own
  # .L96 files stay as JS File objects (lazy slice reads); JS calls dt_start() from the Play click.
  set_target_properties(deadlytide PROPERTIES SUFFIX ".js")
  target_link_options(deadlytide PRIVATE
    -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=64MB -sMAXIMUM_MEMORY=2GB
    "-sEXPORTED_FUNCTIONS=_main,_dt_start,_dt_segment_count,_dt_launcher,_dt_frames,_dt_presents,_dt_set_filter,_dt_set_smooth,_dt_smooth_stat,_dt_skip,_dt_can_skip,_dt_set_hud,_dt_set_smooth_src,_dt_set_recording,_malloc,_free"
    "-sEXPORTED_RUNTIME_METHODS=FS,HEAPU8,HEAPU32,ccall,cwrap,UTF8ToString,stringToUTF8,lengthBytesUTF8"
    -sFORCE_FILESYSTEM=1 -sENVIRONMENT=web -sASYNCIFY=1 -sASYNCIFY_STACK_SIZE=65536 -sSTACK_SIZE=1MB -O2)
  add_custom_command(TARGET deadlytide POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/web $<TARGET_FILE_DIR:deadlytide>)
endif()

# =============================================================================
# The Mod Kit: a small program of its own (mod_kit)
# =============================================================================
#
# Makes mods for the game: textures, texts, subtitles (main.cpp; the players'
# guide: docs/07-modding.md). It grew from the subtitle editor, which is its
# Subtitles tab (tools/subtitle_editor/).
#
# A project of its own like the launcher, NOT part of the game's build: the
# SDK's SDL3 is built without SDL's 2D renderer, which this window draws
# with, so SDL3 is compiled here from the SDK submodule's source (as the
# launcher does). ImGui likewise. The one piece taken from the INSTALLED SDK
# is FFmpeg's XMA decoder (its static libavcodec / libavutil), used through
# the port's own decoder core src/audio/xma_stream.cpp, the same as the game.
#
# Build (from the repo root, after the SDK is installed; ~1 min the first time):
#   cmake -S tools/mod_kit -B out/build/mod_kit -G Ninja \
#         -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
#   cmake --build out/build/mod_kit
#   out/build/mod_kit/mod_kit
# It finds the game folder by itself when started from inside it (or pass
# --game_folder=<path>).
# =============================================================================

cmake_minimum_required(VERSION 3.25)
project(mod_kit LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()
# (The SDK's FFmpeg libraries use the DLL runtime; every player has it: the game needs it.)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")

set(REPO ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(SUBTITLES ${REPO}/tools/subtitle_editor)  # the Subtitles tab
set(SDK_THIRDPARTY ${REPO}/thirdparty/rexglue-sdk/thirdparty)
# The installed SDK (its static FFmpeg libraries). Default: the repo's own.
# (Its Release libraries, or the RelWithDebInfo ones with "rd": the build kit has only those.)
set(REXGLUE_INSTALL ${REPO}/thirdparty/rexglue-install CACHE PATH "The installed ReXGlue SDK")
if(NOT EXISTS ${SDK_THIRDPARTY}/sdl3/CMakeLists.txt)
    message(FATAL_ERROR "SDL3's source isn't there (${SDK_THIRDPARTY}/sdl3): "
                        "git submodule update --init --recursive")
endif()
find_library(SE_AVCODEC NAMES libavcodec liblibavcodec libavcodecrd liblibavcodecrd PATHS ${REXGLUE_INSTALL}/lib NO_DEFAULT_PATH)
find_library(SE_AVUTIL NAMES libavutil liblibavutil libavutilrd liblibavutilrd PATHS ${REXGLUE_INSTALL}/lib NO_DEFAULT_PATH)
if(NOT SE_AVCODEC OR NOT SE_AVUTIL)
    message(FATAL_ERROR "The SDK's FFmpeg libraries aren't in ${REXGLUE_INSTALL}/lib: "
                        "build and install the SDK first (docs/01-building.md), or pass "
                        "-DREXGLUE_INSTALL=<its install folder>")
endif()

# --- SDL3, static, with sound (the lines are played) ---------------------------
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
add_subdirectory(${SDK_THIRDPARTY}/sdl3 ${CMAKE_CURRENT_BINARY_DIR}/sdl3 EXCLUDE_FROM_ALL)

# --- ImGui + its SDL3 backends -------------------------------------------------
set(IMGUI_DIR ${SDK_THIRDPARTY}/imgui)
add_library(mod_kit_imgui STATIC
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_sdl3.cpp
    ${IMGUI_DIR}/backends/imgui_impl_sdlrenderer3.cpp
    ${IMGUI_DIR}/misc/cpp/imgui_stdlib.cpp)  # InputText on std::string
target_include_directories(mod_kit_imgui PUBLIC ${IMGUI_DIR} ${IMGUI_DIR}/backends)
target_link_libraries(mod_kit_imgui PUBLIC SDL3::SDL3-static)

# --- FFmpeg's Bink decoders (the cartoons' sound and picture) -----------------
# Left out of the SDK's FFmpeg (its codec list has XMA only). Each file in
# ffmpeg/ compiles ONE of FFmpeg's own files unchanged after
# ffmpeg/config_overrides.h switches the Bink pieces on (and the CPU-specific
# paths off); everything else they call (RDFT, DCT, IDCT, VLC, buffers) is in
# the SDK's libavcodec. Compiled the way the SDK compiles FFmpeg.
set(FFMPEG_DIR ${SDK_THIRDPARTY}/FFmpeg)
add_library(mod_kit_bink STATIC
    ${SUBTITLES}/ffmpeg/binkaudio.c   # Bink audio (RDFT / DCT): the dialogue tracks
    ${SUBTITLES}/ffmpeg/bink.c        # Bink video: watching a cartoon with its subtitles
    ${SUBTITLES}/ffmpeg/binkdsp.c
    ${SUBTITLES}/ffmpeg/blockdsp.c
    ${SUBTITLES}/ffmpeg/hpeldsp.c)
target_include_directories(mod_kit_bink PRIVATE ${SUBTITLES}/ffmpeg ${FFMPEG_DIR})
if(WIN32)
    target_include_directories(mod_kit_bink PRIVATE ${FFMPEG_DIR}/compat/atomics/win32)
else()
    target_include_directories(mod_kit_bink PRIVATE ${FFMPEG_DIR}/compat/atomics/gcc)
endif()
target_compile_definitions(mod_kit_bink PRIVATE HAVE_AV_CONFIG_H _USE_MATH_DEFINES)
if(NOT MSVC)
    target_compile_options(mod_kit_bink PRIVATE -w)
endif()

# --- the kit -------------------------------------------------------------------
# The port's version, for a new mod's "needs" line: numbers only ("0.3.0").
file(STRINGS ${REPO}/VERSION.txt MOR_VERSION_TEXT LIMIT_COUNT 1)
string(REGEX MATCH "^[0-9]+\\.[0-9]+\\.[0-9]+" MOR_VERSION_NUMBERS "${MOR_VERSION_TEXT}")
add_executable(mod_kit WIN32
    main.cpp            # the window: mods, tabs, Try in Game, Export
    mod_project.cpp     # a mod's folder, mod.toml, .zip writing, installing
    disc_index.cpp      # every texture and text on the disc, listed once
    picture_loader.cpp  # pictures read and shrunk beside the window
    texture_page.cpp    # the Textures tab
    text_page.cpp       # the Text tab
    po_file.cpp         # .po files, read and changed in place
    export.cpp          # what goes into the .zip, and what doesn't
    # The Subtitles tab
    ${SUBTITLES}/subtitle_page.cpp    # the list, waveform, pieces
    ${SUBTITLES}/voice_archive.cpp    # a voice archive's lines + decoding one
    ${SUBTITLES}/subtitle_texts.cpp   # the subtitle files the game reads
    ${SUBTITLES}/movie_archive.cpp    # the story cartoons (Bink) and their dialogue tracks
    ${SUBTITLES}/exchange.cpp         # .srt / .wav to and from other subtitle programs
    ${SUBTITLES}/icons.cpp            # the button symbols, drawn (no symbol font needed)
    ${SUBTITLES}/button_pictures.cpp  # the button tags' pictures (Xelu's prompts: assets/prompts)
    ${SUBTITLES}/arabic_text.cpp      # Arabic shown joined and right to left, and typed that way
    # The game's own code, so the kit and the game agree
    ${REPO}/src/language/arabic_rules.cpp  # Arabic's reading order
    ${REPO}/src/mods/game_pictures.cpp   # a texture out of a package, another one in
    ${REPO}/src/mods/zip_reader.cpp      # .zip files, as the game reads them
    ${REPO}/src/data/rcf_archive.cpp     # the disc's archives
    ${REPO}/src/ui/menu_pictures.cpp     # the menus' TGA pictures
    ${REPO}/src/png_writer.cpp
    ${REPO}/src/subtitles/layout.cpp     # the game's own rows: the "too long" warning
    ${REPO}/src/audio/xma_stream.cpp)    # the port's XMA decoder core
target_compile_definitions(mod_kit PRIVATE MOR_VERSION_NUMBERS="${MOR_VERSION_NUMBERS}")
target_include_directories(mod_kit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${SUBTITLES} ${REPO}/src
    ${SDK_THIRDPARTY}/FFmpeg
    ${SDK_THIRDPARTY}/stb                    # stb_image: the PNG pictures
    ${SDK_THIRDPARTY}/tomlplusplus/include)  # mod.toml
target_link_libraries(mod_kit PRIVATE mod_kit_imgui mod_kit_bink ${SE_AVCODEC} ${SE_AVUTIL})
if(NOT WIN32)
    target_link_libraries(mod_kit PRIVATE m)
endif()

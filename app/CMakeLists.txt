cmake_minimum_required(VERSION 3.18)
project(ChrysalisNX LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

option(CHRYSALIS_QLAUNCH "Build as QLaunch LibraryApplet" OFF)

set(DEVKITPRO "/opt/devkitpro" CACHE PATH "devkitPro root")
set(SDL2_AUDOUT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../build/sdl2-audout" CACHE PATH "SDL2 audout backend root")
set(SDL2_AUDOUT_LIB "${SDL2_AUDOUT_DIR}/lib/libSDL2.a")
if(NOT EXISTS "${SDL2_AUDOUT_LIB}")
    message(FATAL_ERROR "Missing audout-backed SDL2 at ${SDL2_AUDOUT_LIB}. Run scripts/prepare_sdl2_audout.sh first.")
endif()
set(THIRD_PARTY_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../third_party")
set(NXUI_ROOT        "${THIRD_PARTY_ROOT}/nxui")
set(HAZE_ROOT        "${THIRD_PARTY_ROOT}/haze")
set(COMMON_INCLUDE   "${THIRD_PARTY_ROOT}/common/include")
set(VAPOURS_INCLUDE  "${THIRD_PARTY_ROOT}/Atmosphere-libs/libvapours/include")

# ── Compile deko3d GLSL shaders from source via uam (GPL-3.0 Corresponding Source) ──
set(SHADER_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/shaders")
set(SHADER_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/compiled_shaders")
file(GLOB VERT_SHADERS "${SHADER_SRC_DIR}/*_vsh.glsl")
file(GLOB FRAG_SHADERS "${SHADER_SRC_DIR}/*_fsh.glsl")

set(COMPILED_SHADERS "")
foreach(SH ${VERT_SHADERS})
    get_filename_component(STEM "${SH}" NAME_WE)
    set(OUT_DKSH "${SHADER_OUT_DIR}/${STEM}.dksh")
    add_custom_command(
        OUTPUT "${OUT_DKSH}"
        DEPENDS "${SH}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SHADER_OUT_DIR}"
        COMMAND ${DEVKITPRO}/tools/bin/uam -s vert -o "${OUT_DKSH}" "${SH}"
        COMMENT "Compiling vertex shader ${STEM}.glsl -> ${STEM}.dksh"
    )
    list(APPEND COMPILED_SHADERS "${OUT_DKSH}")
endforeach()
foreach(SH ${FRAG_SHADERS})
    get_filename_component(STEM "${SH}" NAME_WE)
    set(OUT_DKSH "${SHADER_OUT_DIR}/${STEM}.dksh")
    add_custom_command(
        OUTPUT "${OUT_DKSH}"
        DEPENDS "${SH}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SHADER_OUT_DIR}"
        COMMAND ${DEVKITPRO}/tools/bin/uam -s frag -o "${OUT_DKSH}" "${SH}"
        COMMENT "Compiling fragment shader ${STEM}.glsl -> ${STEM}.dksh"
    )
    list(APPEND COMPILED_SHADERS "${OUT_DKSH}")
endforeach()
add_custom_target(chrysalis_shaders ALL DEPENDS ${COMPILED_SHADERS})

# ── libnxui (deko3d UI engine from PoloNX/SwitchU, GPL-3.0) ──────────────────
add_library(nxui STATIC
    ${NXUI_ROOT}/src/core/Application.cpp
    ${NXUI_ROOT}/src/core/Animation.cpp
    ${NXUI_ROOT}/src/core/I18n.cpp
    ${NXUI_ROOT}/src/core/Input.cpp
    ${NXUI_ROOT}/src/core/Theme.cpp
    ${NXUI_ROOT}/src/core/Font.cpp
    ${NXUI_ROOT}/src/core/SharedFonts.cpp
    ${NXUI_ROOT}/src/core/GpuDevice.cpp
    ${NXUI_ROOT}/src/core/Renderer.cpp
    ${NXUI_ROOT}/src/core/Texture.cpp
    ${NXUI_ROOT}/src/focus/FocusManager.cpp
    ${NXUI_ROOT}/src/widgets/Box.cpp
    ${NXUI_ROOT}/src/widgets/GlassBox.cpp
    ${NXUI_ROOT}/src/widgets/GlassPanel.cpp
    ${NXUI_ROOT}/src/widgets/GlassWidget.cpp
    ${NXUI_ROOT}/src/widgets/Image.cpp
    ${NXUI_ROOT}/src/widgets/Label.cpp
    ${NXUI_ROOT}/src/widgets/Widget.cpp
)

target_compile_definitions(nxui PUBLIC
    NXUI_BACKEND_DEKO3D
    __SWITCH__
    $<$<BOOL:${CHRYSALIS_QLAUNCH}>:CHRYSALIS_QLAUNCH=1>
)
target_include_directories(nxui PUBLIC
    ${NXUI_ROOT}/include
    ${NXUI_ROOT}/include/nxui/third_party/stb
    ${SDL2_AUDOUT_DIR}/include
    ${DEVKITPRO}/libnx/include
    ${DEVKITPRO}/portlibs/switch/include
)
target_compile_options(nxui PRIVATE -O2 -ffast-math -ffunction-sections -fdata-sections -frtti -fexceptions -Wno-unused-parameter -Wno-missing-field-initializers)

# ── libhaze (Atmosphère USB MTP responder, GPLv2) ────────────────────────────
file(GLOB HAZE_SOURCES "${HAZE_ROOT}/source/*.cpp")

add_library(haze STATIC ${HAZE_SOURCES})
target_compile_definitions(haze PUBLIC __SWITCH__)
target_include_directories(haze PUBLIC
    ${HAZE_ROOT}/include
    ${VAPOURS_INCLUDE}
    ${DEVKITPRO}/libnx/include
)
target_compile_options(haze PRIVATE -O2 -ffast-math -ffunction-sections -fdata-sections -frtti -fexceptions -Wno-unused-parameter -Wno-missing-field-initializers -Wno-ignored-qualifiers)

# ── libdiscord_stack (SwitchCord / CardsNX Discord client, GPL-3.0) ──────────
set(DISCORD_STACK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/source/discord_stack")
add_library(discord_stack STATIC
    ${DISCORD_STACK_ROOT}/discord/api.cpp
    ${DISCORD_STACK_ROOT}/discord/gateway.cpp
    ${DISCORD_STACK_ROOT}/discord/parse.cpp
    ${DISCORD_STACK_ROOT}/discord/remote_auth.cpp
    ${DISCORD_STACK_ROOT}/discord/store.cpp
    ${DISCORD_STACK_ROOT}/discord/types.cpp
    ${DISCORD_STACK_ROOT}/net/async.cpp
    ${DISCORD_STACK_ROOT}/net/http.cpp
    ${DISCORD_STACK_ROOT}/net/websocket.cpp
    ${DISCORD_STACK_ROOT}/util/log.cpp
    ${DISCORD_STACK_ROOT}/util/strings.cpp
    ${DISCORD_STACK_ROOT}/platform/platform_homenx.cpp
    ${DISCORD_STACK_ROOT}/social/DiscordService.cpp
    ${DISCORD_STACK_ROOT}/third_party/qrcodegen.cpp
    ${DISCORD_STACK_ROOT}/third_party/yyjson.c
)
target_compile_definitions(discord_stack PUBLIC
    __SWITCH__
    $<$<BOOL:${CHRYSALIS_QLAUNCH}>:CHRYSALIS_QLAUNCH=1>
)
target_include_directories(discord_stack PUBLIC
    ${DISCORD_STACK_ROOT}
    ${COMMON_INCLUDE}
    ${DEVKITPRO}/libnx/include
    ${DEVKITPRO}/portlibs/switch/include
)
target_compile_options(discord_stack PRIVATE
    -O2 -ffast-math -ffunction-sections -fdata-sections -Wno-unused-parameter -Wno-missing-field-initializers -Wno-sign-compare
    $<$<COMPILE_LANGUAGE:CXX>:-frtti -fexceptions>
)

# ── libytmusic_stack (Switube / CardsNX YouTube Music client + FFmpeg decoder, GPL-3.0) ──
set(YTMUSIC_STACK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/source/ytmusic_stack")
add_library(ytmusic_stack STATIC
    ${YTMUSIC_STACK_ROOT}/online/media_transfer.cpp
    ${YTMUSIC_STACK_ROOT}/online/pcm_output.cpp
    ${YTMUSIC_STACK_ROOT}/online/yt_audio_player.cpp
    ${YTMUSIC_STACK_ROOT}/online/yt_music_client.cpp
)
target_compile_definitions(ytmusic_stack PUBLIC
    __SWITCH__
    HOMENX_STREAMING_MODULE=1
    $<$<BOOL:${CHRYSALIS_QLAUNCH}>:CHRYSALIS_QLAUNCH=1>
)
target_include_directories(ytmusic_stack PUBLIC
    ${YTMUSIC_STACK_ROOT}
    ${YTMUSIC_STACK_ROOT}/online
    ${DISCORD_STACK_ROOT}
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
    ${DEVKITPRO}/libnx/include
    ${DEVKITPRO}/portlibs/switch/include
)
target_compile_options(ytmusic_stack PRIVATE -O2 -ffast-math -ffunction-sections -fdata-sections -frtti -fexceptions -Wno-unused-parameter -Wno-missing-field-initializers -Wno-sign-compare -Wno-deprecated-declarations)

# ── ChrysalisNX executable ───────────────────────────────────────────────────
file(GLOB_RECURSE CHRYSALIS_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/source/main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/source/core/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/source/services/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/source/ui/*.cpp"
)

add_executable(ChrysalisNX ${CHRYSALIS_SOURCES})

target_compile_definitions(ChrysalisNX PRIVATE
    __SWITCH__
    CHRYSALIS_VERSION="2.4.0"
    $<$<BOOL:${CHRYSALIS_QLAUNCH}>:CHRYSALIS_QLAUNCH=1>
)

target_include_directories(ChrysalisNX PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/source
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
    ${DISCORD_STACK_ROOT}
    ${COMMON_INCLUDE}
    ${SDL2_AUDOUT_DIR}/include
    ${DEVKITPRO}/libnx/include
    ${DEVKITPRO}/portlibs/switch/include
)

target_compile_options(ChrysalisNX PRIVATE
    -O2 -ffast-math -ffunction-sections -fdata-sections -frtti -fexceptions
    -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
)

target_link_directories(ChrysalisNX PRIVATE
    ${DEVKITPRO}/libnx/lib
    ${DEVKITPRO}/portlibs/switch/lib
)

target_link_options(ChrysalisNX PRIVATE -Wl,--gc-sections -Wl,--wrap=clock_gettime)

target_link_libraries(ChrysalisNX PRIVATE
    nxui
    haze
    discord_stack
    ytmusic_stack
    -Wl,--start-group
    deko3d
    avformat
    avcodec
    dav1d
    swresample
    swscale
    avutil
    SDL2_mixer
    FLAC
    vorbisidec
    ogg
    modplug
    opusfile
    opus
    mpg123
    SDL2_ttf
    harfbuzz
    freetype
    png16
    bz2
    ${SDL2_AUDOUT_LIB}
    expat
    zstd
    webp
    curl
    mbedtls
    mbedx509
    mbedcrypto
    minizip
    z
    nx
    m
    -Wl,--end-group
)

if(CHRYSALIS_QLAUNCH)
    # ── QLaunch ExeFS (main NSO + main.npdm for Atmosphère ECS) ──────────────
    set(MENU_DIR  "${CMAKE_CURRENT_BINARY_DIR}/menu")
    set(MAIN_NSO  "${MENU_DIR}/main")
    set(MAIN_NPDM "${MENU_DIR}/main.npdm")

    add_custom_command(
        OUTPUT ${MAIN_NSO}
        DEPENDS ChrysalisNX
        COMMAND ${CMAKE_COMMAND} -E make_directory ${MENU_DIR}
        COMMAND ${DEVKITPRO}/tools/bin/elf2nso $<TARGET_FILE:ChrysalisNX> ${MAIN_NSO}
        COMMENT "Generating QLaunch ExeFS main (NSO)"
    )

    add_custom_command(
        OUTPUT ${MAIN_NPDM}
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/menu.json
        COMMAND ${CMAKE_COMMAND} -E make_directory ${MENU_DIR}
        COMMAND ${DEVKITPRO}/tools/bin/npdmtool ${CMAKE_CURRENT_SOURCE_DIR}/menu.json ${MAIN_NPDM}
        COMMENT "Generating QLaunch ExeFS main.npdm"
    )

    add_custom_target(qlaunch_menu ALL DEPENDS ${MAIN_NSO} ${MAIN_NPDM} chrysalis_shaders)
else()
    # ── NACP + Staged RomFS (with compiled .dksh shaders) + NRO generation ───
    set(NACP_FILE   "${CMAKE_CURRENT_BINARY_DIR}/ChrysalisNX.nacp")
    set(NRO_FILE    "${CMAKE_CURRENT_BINARY_DIR}/ChrysalisNX.nro")
    set(STAGED_ROMFS "${CMAKE_CURRENT_BINARY_DIR}/staged_romfs")

    add_custom_command(
        OUTPUT ${NACP_FILE}
        COMMAND ${DEVKITPRO}/tools/bin/nacptool --create "Chrysalis" "Chrysalis-NX" "2.4.0" ${NACP_FILE}
        COMMENT "Generating ChrysalisNX.nacp"
    )

    add_custom_command(
        OUTPUT ${NRO_FILE}
        DEPENDS ChrysalisNX ${NACP_FILE} ${COMPILED_SHADERS}
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${STAGED_ROMFS}"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/romfs" "${STAGED_ROMFS}"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${SHADER_OUT_DIR}" "${STAGED_ROMFS}/shaders"
        COMMAND ${DEVKITPRO}/tools/bin/elf2nro
            $<TARGET_FILE:ChrysalisNX>
            ${NRO_FILE}
            --icon=${CMAKE_CURRENT_SOURCE_DIR}/icon.jpg
            --nacp=${NACP_FILE}
            --romfsdir=${STAGED_ROMFS}
        COMMENT "Packaging ChrysalisNX.nro with source-compiled RomFS"
    )

    add_custom_target(nro ALL DEPENDS ${NRO_FILE})
endif()

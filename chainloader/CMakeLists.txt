cmake_minimum_required(VERSION 3.18)
project(ChrysalisChainloader LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(DEVKITPRO "/opt/devkitpro" CACHE PATH "devkitPro root")

add_executable(chainloader src/main.cpp)
target_compile_definitions(chainloader PRIVATE __SWITCH__)
target_include_directories(chainloader PRIVATE ${DEVKITPRO}/libnx/include)
target_compile_options(chainloader PRIVATE -O2 -ffunction-sections -fdata-sections -fno-rtti -fno-exceptions)
target_link_directories(chainloader PRIVATE ${DEVKITPRO}/libnx/lib)
target_link_options(chainloader PRIVATE -Wl,--gc-sections)
target_link_libraries(chainloader PRIVATE nx)

set(NACP "${CMAKE_CURRENT_BINARY_DIR}/chainloader.nacp")
set(NRO  "${CMAKE_CURRENT_BINARY_DIR}/chainloader.nro")

add_custom_command(
    OUTPUT ${NACP}
    COMMAND ${DEVKITPRO}/tools/bin/nacptool --create "Chrysalis Chainloader" "Chrysalis-NX" "2.4.0" ${NACP}
)
add_custom_command(
    OUTPUT ${NRO}
    DEPENDS chainloader ${NACP}
    COMMAND ${DEVKITPRO}/tools/bin/elf2nro $<TARGET_FILE:chainloader> ${NRO} --nacp=${NACP}
)
add_custom_target(chainloader_nro ALL DEPENDS ${NRO})

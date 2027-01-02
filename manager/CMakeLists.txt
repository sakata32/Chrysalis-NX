cmake_minimum_required(VERSION 3.18)
project(ChrysalisManager LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(DEVKITPRO "/opt/devkitpro" CACHE PATH "devkitPro root")

add_executable(ChrysalisManager src/main.cpp)
target_compile_definitions(ChrysalisManager PRIVATE __SWITCH__)
target_include_directories(ChrysalisManager PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/common/include
    ${DEVKITPRO}/libnx/include
)
target_compile_options(ChrysalisManager PRIVATE -O2 -ffunction-sections -fdata-sections -frtti -fexceptions)
target_link_directories(ChrysalisManager PRIVATE ${DEVKITPRO}/libnx/lib)
target_link_options(ChrysalisManager PRIVATE -Wl,--gc-sections)
target_link_libraries(ChrysalisManager PRIVATE nx)

set(NACP "${CMAKE_CURRENT_BINARY_DIR}/ChrysalisManager.nacp")
set(NRO  "${CMAKE_CURRENT_BINARY_DIR}/ChrysalisManager.nro")

add_custom_command(
    OUTPUT ${NACP}
    COMMAND ${DEVKITPRO}/tools/bin/nacptool --create "Chrysalis Manager" "Chrysalis-NX" "2.4.0" ${NACP}
)
add_custom_command(
    OUTPUT ${NRO}
    DEPENDS ChrysalisManager ${NACP}
    COMMAND ${DEVKITPRO}/tools/bin/elf2nro $<TARGET_FILE:ChrysalisManager> ${NRO}
            --icon=${CMAKE_CURRENT_SOURCE_DIR}/icon.jpg
            --nacp=${NACP}
)
add_custom_target(manager_nro ALL DEPENDS ${NRO})

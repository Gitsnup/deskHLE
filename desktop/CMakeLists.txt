cmake_minimum_required(VERSION 3.16)
project(deskhle C)

# DeskHLE for the desktop: the same portable core, with the host runner from
# tools/hostrun.c as the program. It loads a Windows 3.x EXE, runs it, writes
# the screen to a PNG, and takes a small script of clicks and steps.
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(CORE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../core)
file(GLOB CORE_SOURCES CONFIGURE_DEPENDS ${CORE_DIR}/*.c)

add_executable(deskhle ${CMAKE_CURRENT_SOURCE_DIR}/../tools/hostrun.c ${CORE_SOURCES})
target_include_directories(deskhle PRIVATE ${CORE_DIR})

if(MSVC)
    target_compile_options(deskhle PRIVATE /W3)
else()
    target_compile_options(deskhle PRIVATE -O2 -Wall -Wextra)
    # The x87 code uses sin, sqrt, pow and friends from the maths library.
    target_link_libraries(deskhle PRIVATE m)
endif()

install(TARGETS deskhle RUNTIME DESTINATION bin)

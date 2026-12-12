cmake_minimum_required(VERSION 3.22.1)
project(deskhle C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall")

option(USE_REAL_CORE "Link the real emulator core from ../../core" ON)

set(CORE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../core)
file(GLOB CORE_SOURCES CONFIGURE_DEPENDS ${CORE_DIR}/*.c)
include_directories(${CORE_DIR})

add_library(deskhle SHARED bridge.c)

if(USE_REAL_CORE AND CORE_SOURCES)
    message(STATUS "DeskHLE: linking real core: ${CORE_SOURCES}")
    target_sources(deskhle PRIVATE ${CORE_SOURCES})
else()
    message(STATUS "DeskHLE: linking stub core")
    target_sources(deskhle PRIVATE core_stub.c)
    target_compile_definitions(deskhle PRIVATE HLEW_STUB_BUILD=1)
endif()

find_library(log-lib log)
# The x87 code uses sin, sqrt, pow and friends from the maths library.
target_link_libraries(deskhle ${log-lib} m)

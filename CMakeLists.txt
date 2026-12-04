cmake_minimum_required(VERSION 3.16)
project(cf_audio_reroute VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)
find_package(PkgConfig QUIET)

set(SOURCES
    src/main.cpp
    src/vios_server.cpp
)

add_executable(cf-audio-reroute ${SOURCES})
target_include_directories(cf-audio-reroute PRIVATE src)
target_link_libraries(cf-audio-reroute PRIVATE Threads::Threads)
target_compile_options(cf-audio-reroute PRIVATE -Wall -Wextra -Wpedantic -O2)

if(PkgConfig_FOUND)
    pkg_check_modules(PIPEWIRE QUIET libpipewire-0.3)
    if(PIPEWIRE_FOUND)
        message(STATUS "Enabling native PipeWire backend (libpipewire-0.3 ${PIPEWIRE_VERSION})")
        target_sources(cf-audio-reroute PRIVATE src/pipewire_backend.cpp)
        target_compile_definitions(cf-audio-reroute PRIVATE HAVE_PIPEWIRE=1)
        target_include_directories(cf-audio-reroute PRIVATE ${PIPEWIRE_INCLUDE_DIRS})
        target_link_libraries(cf-audio-reroute PRIVATE ${PIPEWIRE_LIBRARIES})
        target_compile_options(cf-audio-reroute PRIVATE ${PIPEWIRE_CFLAGS_OTHER})
    else()
        message(STATUS "libpipewire-0.3 not found — PipeWire backend disabled (install libpipewire-0.3-dev)")
    endif()

    pkg_check_modules(ALSA QUIET alsa)
    if(ALSA_FOUND)
        message(STATUS "Enabling ALSA / snd-aloop backend (alsa ${ALSA_VERSION})")
        target_sources(cf-audio-reroute PRIVATE src/alsa_backend.cpp)
        target_compile_definitions(cf-audio-reroute PRIVATE HAVE_ALSA=1)
        target_include_directories(cf-audio-reroute PRIVATE ${ALSA_INCLUDE_DIRS})
        target_link_libraries(cf-audio-reroute PRIVATE ${ALSA_LIBRARIES})
        target_compile_options(cf-audio-reroute PRIVATE ${ALSA_CFLAGS_OTHER})
    else()
        message(STATUS "alsa not found — ALSA backend disabled (install libasound2-dev)")
    endif()
endif()

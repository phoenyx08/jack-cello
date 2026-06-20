cmake_minimum_required(VERSION 3.21)
project(jack_cello)

set(CMAKE_CXX_STANDARD 14)

find_package(PkgConfig REQUIRED)
pkg_check_modules(JACK    REQUIRED jack)
pkg_check_modules(SNDFILE REQUIRED sndfile)

add_executable(jack_cello main.cpp)

target_include_directories(jack_cello PRIVATE
    ${JACK_INCLUDE_DIRS}
    ${SNDFILE_INCLUDE_DIRS}
)
target_link_libraries(jack_cello PRIVATE
    ${JACK_LIBRARIES}
    ${SNDFILE_LIBRARIES}
)
target_compile_options(jack_cello PRIVATE
    ${JACK_CFLAGS_OTHER}
    ${SNDFILE_CFLAGS_OTHER}
)

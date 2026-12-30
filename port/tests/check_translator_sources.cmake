# SPDX-License-Identifier: GPL-2.0-or-later
# Run by ctest (gpu/CMakeLists.txt): what the game's targets are built from, against the shader translator's sources. None of them may be in
# the game, and the translator's own target may not be linked into it either: only tools/shader-build translates.
#   cmake -DGAME=<file> -DTRANSLATOR_LIST=<file> -P check_translator_sources.cmake
# Script mode sets no policies by itself: without this line CMake 3.x reads IN_LIST below with the old rules and stops (CMake 4 always uses the new ones).
cmake_minimum_required(VERSION 3.24)
file(STRINGS "${GAME}" game)
file(STRINGS "${TRANSLATOR_LIST}" translator)
list(LENGTH translator known)
if (known LESS 50)
    message(FATAL_ERROR "only ${known} translator sources are known")
endif()
foreach(source IN LISTS translator)
    if (source IN_LIST game)
        message(FATAL_ERROR "a translator source in the game: ${source}")
    endif()
endforeach()
foreach(entry IN LISTS game)
    if (entry MATCHES "tlg-translator" OR entry MATCHES "tools/shader-build/.*\\.cpp$")
        message(FATAL_ERROR "the translator in the game: ${entry}")
    endif()
endforeach()
message(STATUS "none of ${known} translator sources in the game")

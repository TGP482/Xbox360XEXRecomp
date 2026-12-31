# One Xbox 360 game, statically recompiled

cmake_minimum_required(VERSION 3.25)
project(game LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# the SDK: sdk/ here, two folders up inside the SDK's templates, a checkout beside this repository, else downloaded
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/sdk/cmake/XexRecomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/sdk)
elseif(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/XexRecomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/../..)
elseif(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../Xbox360XEX-Recomp/cmake/XexRecomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/../Xbox360XEX-Recomp)
elseif(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../Xbox360XEXRecomp/cmake/XexRecomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/../Xbox360XEXRecomp)
else()
    include(FetchContent)
    FetchContent_Declare(xex_sdk GIT_REPOSITORY https://github.com/TGP482/Xbox360XEX-Recomp.git GIT_TAG main)
    FetchContent_MakeAvailable(xex_sdk)
    set(SDK ${xex_sdk_SOURCE_DIR})
endif()
include(${SDK}/cmake/XexRecomp.cmake)

file(GLOB XEX_HOST_SOURCES CONFIGURE_DEPENDS src/*/*.cpp)
list(FILTER XEX_HOST_SOURCES EXCLUDE REGEX "/src/game/")

# build.bat passes GAME_XEX and scans it with the target `symbols`
if(GAME_XEX)
    add_xex_scan(${GAME_XEX} game.toml)
endif()

# no config yet: the scan writes it, the change reconfigures
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS config/game.toml)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/config/game.toml)
    file(STRINGS config/game.toml GAME_SYMBOLS REGEX "^\\[symbols\\]")
endif()
if(NOT GAME_SYMBOLS)
    message(STATUS "config/game.toml is not written yet, run build.bat")
    return()
endif()

# the game's names and partitions, as config/game.toml has them
xex_config_value(GAME_PATH game.toml path)
xex_config_value(GAME_LIBRARY game.toml library)
xex_config_value(GAME_TITLE game.toml title_name)
xex_config_value(GAME_PARTITIONS game.toml partitions)
xex_config_list(GAME_LANGUAGES game.toml languages)
list(TRANSFORM GAME_LANGUAGES PREPEND "app::k")
list(JOIN GAME_LANGUAGES ", " GAME_LANGUAGES)
get_filename_component(GAME_XEX "${GAME_PATH}" NAME)
get_filename_component(GAME_EXE "${GAME_LIBRARY}" NAME_WLE)

# for build.bat and release.bat, and for src/common/game_info.cpp
file(WRITE ${CMAKE_BINARY_DIR}/game_exe.txt "${GAME_EXE}\n")
file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/names/game_names.h @ONLY CONTENT
"#define GAME_TITLE \"${GAME_TITLE}\"
#define GAME_EXE \"${GAME_EXE}\"
#define GAME_XEX \"${GAME_XEX}\"
#define GAME_LANGUAGES ${GAME_LANGUAGES}
")

add_xex_image(${GAME_EXE} ${GAME_XEX} game.toml ${GAME_PARTITIONS} game)
target_include_directories(${GAME_EXE} PRIVATE ${CMAKE_BINARY_DIR}/names)

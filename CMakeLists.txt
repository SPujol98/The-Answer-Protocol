cmake_minimum_required(VERSION 3.20)
project(TheAnswerProtocol LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

option(TAP_BUILD_GUI "Build the graphical client (requires OpenGL and X11)" ON)
option(ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

# --- Dependencies ---
include(FetchContent)
find_package(Threads REQUIRED)

find_package(yaml-cpp 0.8 QUIET)
if(NOT yaml-cpp_FOUND)
    set(YAML_CPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(YAML_CPP_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        yaml-cpp
        GIT_REPOSITORY https://github.com/jbeder/yaml-cpp.git
        GIT_TAG yaml-cpp-0.9.0
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(yaml-cpp)
endif()

if(TAP_BUILD_GUI)
    find_package(OpenGL REQUIRED)

    set(GLFW_BUILD_WAYLAND OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_X11 ON CACHE BOOL "" FORCE)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
    set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(
        glfw
        GIT_REPOSITORY https://github.com/glfw/glfw.git
        GIT_TAG 3.4
        GIT_SHALLOW TRUE
    )
    FetchContent_Declare(
        imgui
        GIT_REPOSITORY https://github.com/ocornut/imgui.git
        GIT_TAG v1.91.5
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(glfw imgui)

    add_library(imgui STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp
        ${imgui_SOURCE_DIR}/imgui_draw.cpp
        ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp
    )
    target_include_directories(imgui SYSTEM PUBLIC
        ${imgui_SOURCE_DIR}
        ${imgui_SOURCE_DIR}/backends
    )
    target_link_libraries(imgui PUBLIC glfw OpenGL::GL)
endif()

# --- Libraries ---
add_library(tap_common
    common/Logger.cpp
    common/Protocol.cpp
    common/Socket.cpp
)
target_include_directories(tap_common PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(tap_common PUBLIC Threads::Threads)

add_library(tap_game
    server/Game.cpp
    server/World.cpp
)
target_link_libraries(tap_game PUBLIC tap_common yaml-cpp::yaml-cpp)

# --- Executables ---
add_executable(tap-server server/server.cpp)
target_link_libraries(tap-server PRIVATE tap_game)

add_executable(tap-cli cli/cli.cpp)
target_link_libraries(tap-cli PRIVATE tap_common)

set(TAP_TARGETS tap_common tap_game tap-server tap-cli)

if(TAP_BUILD_GUI)
    add_executable(tap-gui gui/gui.cpp)
    target_link_libraries(tap-gui PRIVATE tap_common imgui yaml-cpp::yaml-cpp)
    list(APPEND TAP_TARGETS tap-gui)
endif()

# --- Tests ---
include(CTest)
if(BUILD_TESTING)
    add_executable(tap-tests tests/tests.cpp)
    target_link_libraries(tap-tests PRIVATE tap_game)
    target_compile_definitions(tap-tests PRIVATE
        TAP_WORLD_PATH="${CMAKE_CURRENT_SOURCE_DIR}/world.yaml"
    )
    list(APPEND TAP_TARGETS tap-tests)

    set(TAP_TEST_CASES
        command_names_are_case_insensitive
        reply_formatting
        utf8_validation
        framing_recovers_after_long_line
        world_meets_minimums
        move_through_exit
        move_without_exit
        take_multiword_name
        group_create_invite_join_chat
        defeat_quest_completes
        defeated_enemy_respawns
        fetch_quest_completes
        consumed_fetch_item_respawns
        connect_reply_precedes_stats
        connect_notifies_existing_players
        connect_duplicate_name
        connect_name_too_long
        quit_before_connect
        quit_with_arguments_before_connect
        game_command_before_connect
        unknown_or_malformed_before_connect
        move_ends_combat
        death_respawns_and_ends_combat
        combat_defend_and_flee
        who_and_quests_format
        group_events_delivered
        talk_rotates_dialogue
        talk_progress_is_per_player
    )
    foreach(test_case IN LISTS TAP_TEST_CASES)
        add_test(NAME ${test_case} COMMAND tap-tests ${test_case})
    endforeach()
endif()

# --- Warnings & Sanitizers ---
foreach(target IN LISTS TAP_TARGETS)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror)
    if(ENABLE_SANITIZERS)
        target_compile_options(${target} PRIVATE -O0 -g3 -fsanitize=address,undefined)
        target_link_options(${target} PRIVATE -fsanitize=address,undefined)
    endif()
endforeach()

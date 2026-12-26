# tim_coder — минимальный CMake для плагина-агента.
#
# Самодостаточный: НЕ линкуется с wp_coder_core и не зависит от кода хоста,
# кроме SDK-заголовка include/plugins/plugin_api.h.

cmake_minimum_required(VERSION 3.14)
project(tim_coder CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(PROJECT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/plugin.json" TIM_CODER_PLUGIN_JSON)
string(REGEX MATCH "\"version\"[ ]*:[ ]*\"([^\"]+)\""
       TIM_CODER_VERSION_MATCH "${TIM_CODER_PLUGIN_JSON}")
set(TIM_CODER_VERSION "${CMAKE_MATCH_1}")
if(NOT TIM_CODER_VERSION)
    message(FATAL_ERROR "tim_coder: не удалось прочитать version из plugin.json")
endif()
message(STATUS "tim_coder: version ${TIM_CODER_VERSION} (plugin.json)")

# Общее ядро агента: один исходник на все плагины (см. plugins/common/agent_core).
set(AGENT_CORE_DIR "${PROJECT_ROOT}/plugins/common/agent_core")
set(NEWS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/news")

file(GLOB NEWS_SOURCES ${NEWS_DIR}/*.cpp)

set(TIM_CODER_SOURCES
    src/plugin_main.cpp
    ${AGENT_CORE_DIR}/json.cpp
    ${AGENT_CORE_DIR}/llm.cpp
    src/rag_policy.cpp
    src/repomap.cpp
    src/tools.cpp
    ${AGENT_CORE_DIR}/skills.cpp
    ${AGENT_CORE_DIR}/toolcall_text.cpp
    ${AGENT_CORE_DIR}/compaction.cpp
    ${AGENT_CORE_DIR}/agent.cpp
    ${NEWS_SOURCES}
)

add_library(tim_coder SHARED ${TIM_CODER_SOURCES})

target_include_directories(tim_coder PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${AGENT_CORE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src/news
    ${PROJECT_ROOT}/include
    ${PROJECT_ROOT}/external/imgui
    ${PROJECT_ROOT}/external/imgui/backends
    ${PROJECT_ROOT}/libs/headless_browser/include
)

find_package(Threads REQUIRED)
target_link_libraries(tim_coder PRIVATE Threads::Threads)
target_link_libraries(tim_coder PRIVATE headless_browser)

target_compile_definitions(tim_coder PRIVATE
    AGENT_NS=tim
    AGENT_ARCHIVE_DIR="tim_coder/archive"
    AGENT_ARCHIVE_SCOPE="plugin:tim_coder:archive"
    TIM_CODER_VERSION="${TIM_CODER_VERSION}"
    TIM_CODER_SKILLS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/skills"
)

set_target_properties(tim_coder PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins"
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(tim_coder PRIVATE -Wall -Wextra -fvisibility=hidden)

# Манифест рядом с .so ПОД ИМЕНЕ ПЛАГИНА (find_manifest_path ищет <name>.json).
add_custom_command(TARGET tim_coder POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/plugin.json"
        "${CMAKE_BINARY_DIR}/plugins/tim_coder.json"
    COMMENT "tim_coder: манифест в build/plugins/tim_coder.json"
)

# Runtime-деплой: хост грузит плагины из plugins/ относительно рабочего каталога.
if(NOT CMAKE_BINARY_DIR STREQUAL "${PROJECT_ROOT}")
    add_custom_command(TARGET tim_coder POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:tim_coder>"
            "${PROJECT_ROOT}/plugins/libtim_coder.so"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/plugin.json"
            "${PROJECT_ROOT}/plugins/tim_coder.json"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/skills"
            "${PROJECT_ROOT}/plugins/tim_coder/skills"
        COMMENT "tim_coder: свежий .so, манифест и skills в plugins/"
    )
endif()

# Live-харнесс: реальная сеть (kilocode) + dlopen плагина, сквозная проверка.
# Запуск: cd <root> && ./build/tests/tim_coder_live_harness [endpoint] [model]
option(TIM_CODER_BUILD_LIVE_HARNESS "Build tim_coder live lookup harness" ON)
if(TIM_CODER_BUILD_LIVE_HARNESS)
    add_executable(tim_coder_live_harness
        tests/live_harness.cpp
        ${AGENT_CORE_DIR}/json.cpp
    )
    target_include_directories(tim_coder_live_harness PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${AGENT_CORE_DIR}
        ${PROJECT_ROOT}/include
        ${PROJECT_ROOT}/external/imgui
        ${PROJECT_ROOT}/external/imgui/backends
    )
    target_compile_definitions(tim_coder_live_harness PRIVATE AGENT_NS=tim)
    target_link_libraries(tim_coder_live_harness PRIVATE Threads::Threads ${CMAKE_DL_LIBS} imgui_lib)
    find_package(CURL QUIET)
    if(CURL_FOUND)
        target_link_libraries(tim_coder_live_harness PRIVATE CURL::libcurl)
    else()
        find_library(CURL_LIBRARY NAMES curl)
        find_path(CURL_INCLUDE_DIR NAMES curl/curl.h
            PATH_SUFFIXES x86_64-linux-gnu /usr/include)
        if(CURL_INCLUDE_DIR)
            target_include_directories(tim_coder_live_harness PRIVATE ${CURL_INCLUDE_DIR})
        endif()
        target_link_libraries(tim_coder_live_harness PRIVATE ${CURL_LIBRARY})
    endif()
    set_target_properties(tim_coder_live_harness PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests"
    )
endif()

# Офлайн-тесты инструментов (без сети). Запуск: ./build/tests/tim_coder_tests
option(TIM_CODER_BUILD_TESTS "Build tim_coder offline tool tests" ON)
if(TIM_CODER_BUILD_TESTS)
    add_executable(tim_coder_tests
        tests/tools_test.cpp
        ${AGENT_CORE_DIR}/json.cpp
        src/rag_policy.cpp
        src/repomap.cpp
        ${AGENT_CORE_DIR}/skills.cpp
        src/tools.cpp
        ${AGENT_CORE_DIR}/toolcall_text.cpp
        ${AGENT_CORE_DIR}/compaction.cpp
    )
    target_include_directories(tim_coder_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${AGENT_CORE_DIR}
    )
    target_compile_definitions(tim_coder_tests PRIVATE
        AGENT_NS=tim
        AGENT_ARCHIVE_DIR="tim_coder/archive"
        AGENT_ARCHIVE_SCOPE="plugin:tim_coder:archive")
    target_link_libraries(tim_coder_tests PRIVATE Threads::Threads)
    set_target_properties(tim_coder_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests"
    )
endif()
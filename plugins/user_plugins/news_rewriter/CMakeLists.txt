# news_rewriter — плагин-агент: обход адресов, рерайт новостей через LLM,
# локальное сохранение. Разрабатывается независимо от основного проекта.
#
# Структура:
#   news_rewriter_core (STATIC) — чистая логика (json, config, worker, ...),
#                                 без ImGui и без зависимости от хоста.
#   news_rewriter (SHARED)      — .so плагина: точка входа ll_plugin_* + UI.
#   news_rewriter_tests (опц.)  — юнит-тесты, линкуют только core.
#
# Символы ImGui резолвятся из исполняемого файла приложения (-rdynamic),
# поэтому библиотеки ImGui не линкуются.

cmake_minimum_required(VERSION 3.14)
project(news_rewriter CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(PROJECT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)

set(NEWS_REWRITER_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${PROJECT_ROOT}/include
    ${PROJECT_ROOT}/external/imgui
    ${PROJECT_ROOT}/external/imgui/backends
)

# В автономной сборке (build.sh) цель headless_browser не определена (она
# добавляется только из корневого CMakeLists через add_subdirectory). Берём
# уже собранную статическую библиотеку и публичные include-ы из libs/.
if(NOT TARGET headless_browser)
    add_library(headless_browser STATIC IMPORTED)
    find_library(HEADLESS_BROWSER_LIB NAMES headless_browser
        PATHS ${PROJECT_ROOT}/build/libs/headless_browser
              ${PROJECT_ROOT}/libs/headless_browser
        NO_DEFAULT_PATH)
    if(HEADLESS_BROWSER_LIB)
        set_target_properties(headless_browser PROPERTIES
            IMPORTED_LOCATION ${HEADLESS_BROWSER_LIB}
            INTERFACE_INCLUDE_DIRECTORIES ${PROJECT_ROOT}/libs/headless_browser/include)
    endif()
endif()

# --- Ядро (чистая логика, без хоста/ImGui) -------------------------------
set(NEWS_REWRITER_CORE_SOURCES
    src/common.cpp
    src/json.cpp
    src/config.cpp
    src/config_store.cpp
    src/profile.cpp
    src/http.cpp
    src/xml.cpp
    src/fetcher.cpp
    src/html_dom.cpp
    src/extractor.cpp
    src/rewriter.cpp
    src/recon.cpp
    src/scheduler.cpp
    src/storage.cpp
    src/dotenv.cpp
    src/sink.cpp
    src/sink_local_file.cpp
    src/sink_http.cpp
    src/sink_wordpress.cpp
    src/worker.cpp
    src/seo_analyzer.cpp
    src/seo_reformer.cpp
    src/translit.cpp
    src/url_norm.cpp
)

add_library(news_rewriter_core STATIC ${NEWS_REWRITER_CORE_SOURCES})
target_include_directories(news_rewriter_core PUBLIC ${NEWS_REWRITER_INCLUDES})
set_target_properties(news_rewriter_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
find_package(Threads REQUIRED)
target_link_libraries(news_rewriter_core PUBLIC Threads::Threads ${CMAKE_DL_LIBS} headless_browser)
target_compile_options(news_rewriter_core PRIVATE -Wall -Wextra)

# --- Агент в чате (копия ядра tim_coder + предметные инструменты) ----------
# Копия, а не линковка с tim_coder: каждый плагин самодостаточен, оригинал
# tim_coder не трогается. См. docs/PLAN_AGENT.md.
set(NEWS_REWRITER_AGENT_SOURCES
    src/agent_mode.cpp
    src/agent_bridge.cpp
    src/news_tools.cpp
    src/agent_core/json.cpp
    src/agent_core/llm.cpp
    src/agent_core/skills.cpp
    src/agent_core/toolcall_text.cpp
    src/agent_core/compaction.cpp
    src/agent_core/agent.cpp
    src/agent_core/tools.cpp
)

# --- Плагин (.so) ----------------------------------------------------------
add_library(news_rewriter SHARED
    src/plugin_main.cpp
    src/ui.cpp
    ${NEWS_REWRITER_AGENT_SOURCES}
)
target_include_directories(news_rewriter PRIVATE ${NEWS_REWRITER_INCLUDES})
target_link_libraries(news_rewriter PRIVATE news_rewriter_core)
# Скрываем внутренние символы: в плагине живёт КОПИЯ ядра tim_coder
# (namespace tim), и с дефолтной видимостью одинаковые символы двух плагинов
# интерпонировались бы через динамический линкер. Экспортируются только
# ll_plugin_* (у них явный LLAMA_PLUGIN_EXPORT).
target_compile_options(news_rewriter PRIVATE -Wall -Wextra -fvisibility=hidden)
target_compile_definitions(news_rewriter PRIVATE
    NEWS_REWRITER_SKILLS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/skills"
)

set_target_properties(news_rewriter PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins"
)

# Манифест копируется рядом с .so под именем <plugin>.json (ищет PluginManager);
# рядом кладутся навыки агента (<plugins>/news_rewriter/skills).
add_custom_command(TARGET news_rewriter POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/plugin.json"
        "${CMAKE_BINARY_DIR}/plugins/news_rewriter.json"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/skills"
        "${CMAKE_BINARY_DIR}/plugins/news_rewriter/skills"
)

# Runtime-деплой в дерево репозитория: приложение запускается из корня и
# грузит плагины из <root>/plugins (как tim_coder). В автономной сборке
# CMAKE_BINARY_DIR != проектного корня, поэтому копирование выполняется.
if(NOT CMAKE_BINARY_DIR STREQUAL "${PROJECT_ROOT}")
    add_custom_command(TARGET news_rewriter POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:news_rewriter>"
            "${PROJECT_ROOT}/plugins/libnews_rewriter.so"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/plugin.json"
            "${PROJECT_ROOT}/plugins/news_rewriter.json"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/skills"
            "${PROJECT_ROOT}/plugins/news_rewriter/skills"
        COMMENT "news_rewriter: .so, манифест и skills в plugins/"
    )
endif()

# --- Тесты (опционально) ---------------------------------------------------
option(BUILD_NEWS_REWRITER_TESTS "Build news_rewriter unit tests" OFF)
if(BUILD_NEWS_REWRITER_TESTS)
    add_executable(news_rewriter_tests
        tests/test_main.cpp
        tests/test_json.cpp
        tests/test_common.cpp
        tests/test_config.cpp
        tests/test_config_store.cpp
        tests/test_profile.cpp
        tests/test_encoding.cpp
        tests/test_headless.cpp
        tests/test_worker.cpp
        tests/test_http.cpp
        tests/test_xml.cpp
        tests/test_fetcher.cpp
        tests/test_extractor.cpp
        tests/test_html_dom.cpp
        tests/test_recon.cpp
        tests/test_material_author.cpp
        tests/test_rewriter.cpp
        tests/test_scheduler.cpp
        tests/test_storage.cpp
        tests/test_sink_http.cpp
        tests/test_sink_wordpress.cpp
        tests/test_seo_analyzer.cpp
        tests/test_seo_reformer.cpp
        tests/test_translit.cpp
        tests/test_seo_meta.cpp
        tests/test_url_norm.cpp
    )
    target_include_directories(news_rewriter_tests PRIVATE ${NEWS_REWRITER_INCLUDES})
    target_link_libraries(news_rewriter_tests PRIVATE news_rewriter_core)
    target_compile_options(news_rewriter_tests PRIVATE -Wall -Wextra)

    # Инструменты агента (news_tools) живут в .so, а не в core: отдельный
    # офлайн-тест линкует их исходник с заглушкой хоста.
    add_executable(news_rewriter_agent_tests
        tests/test_agent_tools.cpp
        src/agent_bridge.cpp
        src/news_tools.cpp
    )
    target_include_directories(news_rewriter_agent_tests PRIVATE ${NEWS_REWRITER_INCLUDES})
    target_link_libraries(news_rewriter_agent_tests PRIVATE news_rewriter_core)
    target_compile_options(news_rewriter_agent_tests PRIVATE -Wall -Wextra)
endif()

message(STATUS "Building news_rewriter:")
message(STATUS "  Output: ${CMAKE_BINARY_DIR}/plugins/libnews_rewriter.so")

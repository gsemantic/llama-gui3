# libs/site_parser — парсер веб-сайтов (структура + содержание + консоль).
#
# Единый источник правды: приложение, встроенный агент site_parser_agent и
# плагины (через host-API) используют этот же код и общее хранилище Store.
# Загрузка страниц делегируется libs/headless_browser (Chromium).

cmake_minimum_required(VERSION 3.14)

add_library(site_parser STATIC
    src/html_dom.cpp
    src/site_parser.cpp
    src/site_parser_store.cpp
)

target_include_directories(site_parser PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_include_directories(site_parser PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(site_parser PUBLIC
    headless_browser
    nlohmann_json::nlohmann_json
)

set_target_properties(site_parser PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)

target_compile_options(site_parser PRIVATE -Wall -Wextra)

#include "test_framework.h"
#include "test_printers.h"
#include "../core/engine.h"
#include "../core/agent_components.h"
#include "../core/base_tools.h"
#include "../core/git_tools.h"
#include "../core/json.h"
#include "../core/limits.h"
#include "../core/tools_registry.h"
#include "../core/shell.h"
#include "../core/json_utils.h"
#include "../core/prompts.h"   /* kCompactionSystemPrompt: сводщик получает свой промпт */
#include "../core/session_store.h"   /* сжатая история переживает файл сессии */
#include "../core/project.h"         /* project_detect_module: модуль по содержимому */

#include <map>
#include <fstream>
#include <filesystem>
#include <future>
#include <thread>
#include <atomic>
#include <chrono>
#include <unistd.h>

using namespace coder;
namespace fs = std::filesystem;

TEST(engine_parse_action_json) {
    std::string block = "{\"tool\": \"read_file\", \"path\": \"wp-config.php\", \"k\": 10}";
    Engine::Action act;
    bool ok = Engine::parse_action(block, act);

    ASSERT_TRUE(ok);
    ASSERT_EQ(act.tool, std::string("read_file"));
    ASSERT_EQ(act.path, std::string("wp-config.php"));
    ASSERT_EQ(act.k, 10);
}

TEST(engine_parse_action_json_with_content) {
    std::string block = "{\"tool\": \"write_file\", \"path\": \".env\", "
                        "\"content\": \"DB_PASS=\\\"secret\\\\nvalue\\\"\"}";
    Engine::Action act;
    bool ok = Engine::parse_action(block, act);

    ASSERT_TRUE(ok);
    ASSERT_EQ(act.tool, std::string("write_file"));
    ASSERT_TRUE(act.content.find("DB_PASS=") != std::string::npos);
}

TEST(engine_parse_action_defaults_k_to_zero) {
    Engine::Action act;
    bool ok = Engine::parse_action("{\"tool\":\"read_file\",\"path\":\"main.py\"}", act);

    ASSERT_TRUE(ok);
    ASSERT_EQ(act.k, 0);
}

/* И9.8: модуль определяется по содержимому проекта, а не только по
 * настройке. Наблюдение: в профиле остался "wordpress", а открыт
 * каталог с одним calculator.py — агент получил WP-промпт и WP-навыки
 * и написал отчёт про index.php, которого там нет. */
TEST(project_detect_module_reads_the_project_not_the_setting) {
    const std::string root = "/tmp/wp_coder_detect_module";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);

    /* Один .py — уже Python-проект, даже без requirements.txt. */
    { std::ofstream f(root + "/calculator.py"); f << "print(1)\n"; }
    ASSERT_EQ(project_detect_module(root), std::string("python"));

    /* Ядро WordPress узнаётся по wp-config.php. */
    { std::ofstream f(root + "/wp-config.php"); f << "<?php\n"; }
    ASSERT_EQ(project_detect_module(root), std::string("wordpress"));

    /* Каталог wp-content (проект плагина штатно указывает на него) —
     * WordPress, хотя ядра в нём нет. Наблюдение ses_000000000059:
     * такой проект определялся как "generic", активный модуль оставался
     * python, и headless_render/screenshot исчезали из каталога модели. */
    {
        const std::string content = "/tmp/wp_coder_detect_wp_content";
        fs::remove_all(content, ec);
        fs::create_directories(content + "/themes", ec);
        fs::create_directories(content + "/plugins", ec);
        { std::ofstream f(content + "/index.php"); f << "<?php\n"; }
        ASSERT_EQ(project_detect_module(content), std::string("wordpress"));
        /* Один index.php без themes/plugins — не WordPress. */
        fs::remove_all(content, ec);
        fs::create_directories(content, ec);
        { std::ofstream f(content + "/index.php"); f << "<?php\n"; }
        ASSERT_EQ(project_detect_module(content), std::string("generic"));
        fs::remove_all(content, ec);
    }

    /* Dockerfile без языка — devops, а не «ничего». */
    fs::remove(fs::path(root) / "wp-config.php", ec);
    fs::remove(fs::path(root) / "calculator.py", ec);
    { std::ofstream f(root + "/Dockerfile"); f << "FROM scratch\n"; }
    ASSERT_EQ(project_detect_module(root), std::string("devops"));

    /* Пустой каталог — generic: выдумывать модуль нельзя. */
    fs::remove(fs::path(root) / "Dockerfile", ec);
    ASSERT_EQ(project_detect_module(root), std::string("generic"));

    fs::remove_all(root, ec);
    ASSERT_EQ(project_detect_module(""), std::string(""));
}

TEST(json_utf8_prefix_does_not_split_codepoint) {
    std::string value(1499, 'a');
    value += "\xE2\x94\x80";
    value += "tail";
    std::string prefix = text::utf8_prefix(value, 1500);

    ASSERT_EQ(prefix.size(), (size_t)1499);
    ASSERT_TRUE(text::is_valid_utf8(prefix));
}

TEST(json_escape_repairs_invalid_utf8) {
    std::string value = "ok";
    value.push_back(static_cast<char>(0xE2));
    std::string escaped = json::escape(value);

    ASSERT_TRUE(text::is_valid_utf8(escaped));
    ASSERT_TRUE(escaped.find("\xEF\xBF\xBD") != std::string::npos);
}

TEST(json_str_decodes_unicode_escape) {
    std::string block = "{\"content\":\"\\u041f\\u0440\\u0438\\u0432\\u0435\\u0442\"}";
    ASSERT_EQ(json::str(block, "content"), std::string("Привет"));
}

TEST(engine_extract_action_json_fenced) {
    std::string text = "Посмотрю файл.\n```json\n{\"tool\": \"read_file\", \"path\": \"a.txt\"}\n```\nДалее...";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(!block.empty());
    ASSERT_TRUE(block.find("\"tool\"") != std::string::npos);
    ASSERT_TRUE(rest.find("Посмотрю файл.") != std::string::npos);
    ASSERT_TRUE(rest.find("Далее...") != std::string::npos);
}

TEST(engine_parse_action_json_fallback_to_wp_action) {
    std::string block = "TOOL: grep_search\nPATTERN: \\d+\n";
    Engine::Action act;
    bool ok = Engine::parse_action(block, act);

    ASSERT_TRUE(ok);
    ASSERT_EQ(act.tool, std::string("grep_search"));
    ASSERT_EQ(act.pattern, std::string("\\d+"));
}

TEST(engine_extract_action_basic) {
    std::string text = "Some text before\n```\nwp_action\nTOOL: read_file\nPATH: test.php\n```\nText after";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(!block.empty());
    ASSERT_TRUE(block.find("TOOL: read_file") != std::string::npos);
    ASSERT_TRUE(block.find("PATH: test.php") != std::string::npos);
    ASSERT_TRUE(rest.find("Some text before") != std::string::npos);
    ASSERT_TRUE(rest.find("Text after") != std::string::npos);
}

TEST(engine_extract_action_with_fenced) {
    std::string text = "Before\n```wp_action\nTOOL: grep_search\nROOT: /src\nPATTERN: TODO\n```\nAfter";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(!block.empty());
    ASSERT_TRUE(block.find("TOOL: grep_search") != std::string::npos);
}

TEST(engine_extract_action_no_block) {
    std::string text = "Just plain text without any action blocks.";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(block.empty());
}

/* Модель выдала только АРГУМЕНТЫ вызова, без "tool": такой JSON раньше
 * оставался в тексте ответа и уезжал пользователю нечитаемым, а файл не
 * создавался. */
TEST(engine_extract_action_unfenced_json_args_only) {
    std::string text =
        "Создаю файл.\n\n{\"content\":\"print(1)\\n\",\"path\":\"src/a.py\"}";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(!block.empty());
    ASSERT_TRUE(block.find("\"path\"") != std::string::npos);
    ASSERT_TRUE(rest.find("Создаю файл.") != std::string::npos);
    ASSERT_TRUE(rest.find("\"content\"") == std::string::npos);

    Engine::Action act;
    ASSERT_TRUE(Engine::parse_action(block, act));
    ASSERT_EQ(act.tool, std::string("write_file"));
    ASSERT_EQ(act.path, std::string("src/a.py"));
    ASSERT_EQ(act.content, std::string("print(1)\n"));
}

TEST(engine_extract_action_fenced_json_args_only) {
    std::string text =
        "Пишу.\n```json\n{\"content\":\"x\",\"path\":\"b.txt\"}\n```\nГотово.";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);
    ASSERT_TRUE(!block.empty());
    ASSERT_TRUE(rest.find("Готово.") != std::string::npos);

    Engine::Action act;
    ASSERT_TRUE(Engine::parse_action(block, act));
    ASSERT_EQ(act.tool, std::string("write_file"));
}

/* Обычный JSON-ответ не должен приниматься за вызов. */
TEST(engine_extract_action_leaves_plain_json_answer) {
    std::string text = "Вот результат: {\"answer\":42,\"items\":[]}";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);
    ASSERT_TRUE(block.empty());
}

/* Формы из живой сессии: их нельзя путать между собой. */
TEST(engine_infers_tool_by_exact_arg_shape) {
    struct Case { const char* json; const char* tool; };
    const Case cases[] = {
        {"{\"content\":\"x\",\"path\":\"a.py\"}", "write_file"},
        {"{\"content\":\"x\",\"path\":\"a.py\",\"k\":3}", "edit_file"},
        {"{\"content\":\"new\",\"path\":\"a.py\",\"query\":\"old\",\"replace_all\":true}",
         "search_replace"},
        {"{\"path\":\"src/\"}", "list"},
        {"{\"path\":\"src/\",\"depth\":2}", "list"},
        {"{\"path\":\"a.py\",\"limit\":60}", "read_file"},
        {"{\"cli\":\"pip install x\",\"timeout\":120}", "bash"},
        {"{\"query\":\"Pillow>=10.0\"}", "pip_install"},
    };
    for (const Case& c : cases) {
        std::string rest;
        const std::string block = Engine::extract_action(c.json, rest);
        Engine::Action act;
        const bool ok = Engine::parse_action(block, act);
        if (!ok || act.tool != c.tool) {
            std::cerr << "  для " << c.json << " ожидался " << c.tool
                      << ", получено «" << act.tool << "»" << std::endl;
        }
        ASSERT_TRUE(ok);
        ASSERT_EQ(act.tool, std::string(c.tool));
    }
    /* Неоднозначную «query» без версии не угадываем: это может быть
     * skill_detail, а не пакет. */
    std::string rest;
    ASSERT_TRUE(Engine::extract_action("{\"query\":\"python_django\"}", rest).empty());
}

/* Generic ``` fence с JSON (без "json" суффикса) — модель qwen3-30b
 * часто генерирует именно такой формат:
 *   ```{"tool": "read_file", "path": "main.py"}``` */
TEST(engine_extract_action_generic_fence_json_inline) {
    std::string text = "```{\"tool\": \"read_file\", \"path\": \"main.py\"}```";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(!block.empty());
    ASSERT_TRUE(block.find("\"tool\"") != std::string::npos);
    ASSERT_TRUE(block.find("read_file") != std::string::npos);
    ASSERT_TRUE(block.find("main.py") != std::string::npos);
}

TEST(engine_extract_action_generic_fence_json_multiline) {
    std::string text = "```\n{\"tool\": \"grep_search\", \"root\": \"/src\", \"pattern\": \"TODO\"}\n```";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(!block.empty());
    ASSERT_TRUE(block.find("\"tool\"") != std::string::npos);
    ASSERT_TRUE(block.find("grep_search") != std::string::npos);
}

TEST(engine_extract_action_generic_fence_json_with_surrounding_text) {
    std::string text = "Сейчас проверю файл.\n```{\"tool\": \"read_file\", \"path\": \"main.py\"}```\nГотово.";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(!block.empty());
    ASSERT_TRUE(block.find("\"tool\"") != std::string::npos);
    ASSERT_TRUE(rest.find("Сейчас проверю файл.") != std::string::npos);
    ASSERT_TRUE(rest.find("Готово.") != std::string::npos);
}

TEST(engine_extract_action_generic_fence_non_json) {
    /* Generic ``` fence с НЕ-JSON контентом — не должен извлекать инструмент. */
    std::string text = "```\nprint('hello world')\n```";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(block.empty());
}

/* --- И12.х: блок с CONTENT не режется по пустой строке ---
 *
 * Наблюдение (qwen-flash, DashScope, 2026-11): модель написала
 * НЕОГОРОЖЕННЫЙ wp_action с write_file и кодом калькулятора. Блок
 * обрезался по первой пустой строке кода — в файл ушли 2 строки
 * импортов (51 байт), остальные 4190 символов стали текстом ответа, и
 * цикл закрыл задачу как выполненную с файлом из двух строк. Таблица
 * покрывает и огороженные случаи той же ошибки. */

TEST(engine_extract_action_unfenced_content_with_blank_line_no_end) {
    std::string text =
        "wp_action\nTOOL: write_file\nPATH: main.py\nCONTENT_BEGIN\n"
        "import tkinter as tk\nfrom tkinter import messagebox\n"
        "\nclass Calculator:\n    def __init__(self):\n        pass\n";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(!block.empty());
    /* Пустая строка ВНУТРИ кода не отрезала его: класс в блоке. */
    ASSERT_TRUE(block.find("class Calculator:") != std::string::npos);
    Engine::Action act;
    ASSERT_TRUE(Engine::parse_action(block, act));
    ASSERT_EQ(act.tool, std::string("write_file"));
    ASSERT_TRUE(act.content.find("class Calculator:") != std::string::npos);
    /* Блок забрал всё: в тексте ответа кода не осталось. */
    ASSERT_TRUE(rest.find("class Calculator") == std::string::npos);
}

TEST(engine_extract_action_unfenced_content_blank_line_then_end_marker) {
    /* CONTENT_END есть, но ПОСЛЕ пустой строки внутри кода: блок
     * дотягивается до конца строки CONTENT_END, а не до первой пустой. */
    std::string text =
        "wp_action\nTOOL: write_file\nPATH: main.py\nCONTENT_BEGIN\n"
        "import os\n\nclass C:\n    pass\nCONTENT_END\n";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    Engine::Action act;
    ASSERT_TRUE(Engine::parse_action(block, act));
    ASSERT_TRUE(act.content.find("class C:") != std::string::npos);
    /* Маркер в контент не попадает: разбор остановился на нём. */
    ASSERT_TRUE(act.content.find("CONTENT_END") == std::string::npos);
}

TEST(engine_extract_action_unfenced_header_block_keeps_blank_line_cut) {
    /* Блок без CONTENT — прежнее поведение: пустая строка остаётся
     * границей (за ней начинается обычный текст ответа). */
    std::string text =
        "wp_action\nTOOL: read_file\nPATH: main.py\n\nДальше обычный текст.";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(!block.empty());
    ASSERT_TRUE(block.find("TOOL: read_file") != std::string::npos);
    ASSERT_TRUE(rest.find("Дальше обычный текст.") != std::string::npos);
}

TEST(engine_extract_action_fenced_wp_action_without_closing_fence) {
    /* Огороженный wp_action без закрывающего ``` — модель забыла фенс на
     * длинном содержимом. Вызов не должен теряться целиком. */
    std::string text =
        "Записываю.\n```wp_action\nTOOL: write_file\nPATH: main.py\n"
        "CONTENT_BEGIN\nimport os\n\nclass C:\n    pass\n";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(!block.empty());
    Engine::Action act;
    ASSERT_TRUE(Engine::parse_action(block, act));
    ASSERT_EQ(act.tool, std::string("write_file"));
    ASSERT_TRUE(act.content.find("class C:") != std::string::npos);
    ASSERT_TRUE(rest.find("Записываю.") != std::string::npos);
}

TEST(engine_extract_action_unclosed_plain_fence_stays_text) {
    /* Незакрытый БЕЗЫМЯННЫЙ фенс без wp_action — обычный текст с
     * примером кода, а не вызов: протаскивать его в инструмент нельзя. */
    std::string text = "Вот пример:\n```\nprint('hi')\n";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(block.empty());
    ASSERT_TRUE(rest.find("print('hi')") != std::string::npos);
}

/* --- Bare-блок «TOOL: …» вообще без заголовка wp_action ---
 *
 * Наблюдение (qwen-flash, DashScope, ses_000000000166, 2026-11): модель
 * ответила РОВНО двумя строками «TOOL: pip_install\nQUERY: tkinter» —
 * без заголовка wp_action и без фенса. extract_action блок не находил,
 * весь текст становился текстом хода, вызов не выполнялся; на
 * напоминание модель повторяла тот же bare-блок, сработал детектор
 * застревания и задача закрылась принудительным итогом. pip_install не
 * выполнился ни разу, хотя разрешение было получено, — tkinter так и не
 * установился, и задача была провалена разбором, а не моделью. */

TEST(engine_extract_action_bare_tool_block) {
    std::string text = "TOOL: pip_install\nQUERY: tkinter";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(!block.empty());
    Engine::Action act;
    ASSERT_TRUE(Engine::parse_action(block, act));
    ASSERT_EQ(act.tool, std::string("pip_install"));
    ASSERT_EQ(act.query, std::string("tkinter"));
    /* Блок забрал весь ответ: в тексте хода протокола не осталось. */
    ASSERT_TRUE(rest.find("TOOL:") == std::string::npos);
}

TEST(engine_extract_action_bare_tool_after_prose) {
    std::string text = "Установлю библиотеку.\nTOOL: pip_install\nQUERY: tkinter\n";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(!block.empty());
    Engine::Action act;
    ASSERT_TRUE(Engine::parse_action(block, act));
    ASSERT_EQ(act.tool, std::string("pip_install"));
    /* Проза перед блоком осталась текстом хода. */
    ASSERT_TRUE(rest.find("Установлю библиотеку.") != std::string::npos);
}

TEST(engine_extract_action_bare_tool_content_block) {
    /* Bare-блок с CONTENT: пустая строка внутри кода не режет блок —
     * то же правило, что у заголовочного wp_action (И12.х). */
    std::string text =
        "TOOL: write_file\nPATH: main.py\nCONTENT_BEGIN\n"
        "import os\n\nclass C:\n    pass\nCONTENT_END\nХвост ответа.";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    Engine::Action act;
    ASSERT_TRUE(Engine::parse_action(block, act));
    ASSERT_EQ(act.tool, std::string("write_file"));
    ASSERT_TRUE(act.content.find("class C:") != std::string::npos);
    ASSERT_TRUE(act.content.find("CONTENT_END") == std::string::npos);
    ASSERT_TRUE(rest.find("Хвост ответа.") != std::string::npos);
}

TEST(engine_extract_action_bare_tool_russian_prose_stays_text) {
    /* Слово «TOOL:» в начале строки — ещё не вызов: имя не
     * идентификатор, строка не исчерпывается им. Обычный текст не уезжает
     * в инструмент. */
    std::string text = "TOOL: список инструментов:\nPATH не указан.";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(block.empty());
    ASSERT_TRUE(rest.find("список") != std::string::npos);
}

TEST(engine_extract_action_bare_tool_without_key_next_stays_text) {
    /* Имя-идентификатор есть, но следующая строка — не ключ протокола:
     * одиночный «TOOL: bash» — проза, а не вызов. */
    std::string text = "TOOL: bash\nДальше обычный текст ответа.";
    std::string rest;
    std::string block = Engine::extract_action(text, rest);

    ASSERT_TRUE(block.empty());
    ASSERT_TRUE(rest.find("Дальше обычный текст ответа.") != std::string::npos);
}

TEST(engine_parse_action_simple) {
    std::string block = "TOOL: read_file\nPATH: wp-config.php\n";
    Engine::Action act;
    bool ok = Engine::parse_action(block, act);

    ASSERT_TRUE(ok);
    ASSERT_EQ(act.tool, std::string("read_file"));
    ASSERT_EQ(act.path, std::string("wp-config.php"));
}

TEST(engine_parse_action_with_content) {
    std::string block = "TOOL: write_file\nPATH: test.txt\nCONTENT_BEGIN\nHello World\nSecond line\nCONTENT_END\n";
    Engine::Action act;
    bool ok = Engine::parse_action(block, act);

    ASSERT_TRUE(ok);
    ASSERT_EQ(act.tool, std::string("write_file"));
    ASSERT_EQ(act.path, std::string("test.txt"));
    ASSERT_TRUE(act.content.find("Hello World") != std::string::npos);
    ASSERT_TRUE(act.content.find("Second line") != std::string::npos);
}

TEST(engine_parse_action_all_params) {
    std::string block = "TOOL: some_tool\nPATH: /a/b\nROOT: /c\nQUERY: search term\nPATTERN: \\d+\nCLI: --flag\nURL: http://example.com\nK: 10\n";
    Engine::Action act;
    bool ok = Engine::parse_action(block, act);

    ASSERT_TRUE(ok);
    ASSERT_EQ(act.tool, std::string("some_tool"));
    ASSERT_EQ(act.path, std::string("/a/b"));
    ASSERT_EQ(act.root, std::string("/c"));
    ASSERT_EQ(act.query, std::string("search term"));
    ASSERT_EQ(act.pattern, std::string("\\d+"));
    ASSERT_EQ(act.cli, std::string("--flag"));
    ASSERT_EQ(act.url, std::string("http://example.com"));
    ASSERT_EQ(act.k, 10);
}

TEST(engine_parse_action_empty_tool) {
    std::string block = "PATH: some/path\n";
    Engine::Action act;
    bool ok = Engine::parse_action(block, act);

    ASSERT_FALSE(ok);
}

TEST(engine_build_system_prompt) {
    auto& eng = Engine::instance();
    std::string prompt = eng.build_system_prompt();
    ASSERT_TRUE(!prompt.empty());
    ASSERT_TRUE(prompt.find("инструмент") != std::string::npos);
}

TEST(engine_system_prompt_stable_across_steps) {
    auto& eng = Engine::instance();
    /* C1: префикс системного промпта должен оставаться стабильным между шагами
     * (поставщик кэширует его). Повторный вызов без инвалидации — тот же текст. */
    eng.invalidate_prompt_cache();  // сбрасываем кэш
    std::string p1 = eng.build_system_prompt();
    std::string p2 = eng.build_system_prompt();
    ASSERT_TRUE(p1 == p2);
    /* План-режим пометить, что промпт стабилен даже при повторных вызовах. */
    eng.invalidate_prompt_cache();
    std::string p3 = eng.build_system_prompt();
    ASSERT_TRUE(p1 == p3);
}

/* ======================================================================
 * И5.7: сжатие истории сообщений
 *
 * Проверяется не «длина упала», а ЧТО именно упало. Старый код заменял
 * целые сообщения строками-заглушками, а старую реплику ассистента обрубал
 * до 60 символов — вместе с ВЫЗОВОМ, который её породил. Тогда
 * «RESULT [read_file]: …» оставалось в истории без вызова, и модель
 * читала результат, не зная, что его вызвало. Поэтому проверка здесь
 * трёх вещей: объём упал, вызов УЦЕЛ, результат сжат.
 * ====================================================================== */

namespace {

/* Ход с вызовом инструмента и большим результатом. */
Message turn_with_tool_result(const std::string& text,
                              const std::string& result_body) {
    Message m = Message::assistant("msg_parent");
    m.parts.push_back(MessagePart::text(text));
    MessagePart part = MessagePart::tool("call_" + text, "read_file",
                                         json::JsonValue::object());
    ToolOutput out;
    out.title = "read a.txt";
    out.output = result_body;
    part.set_result(out);
    m.parts.push_back(std::move(part));
    return m;
}

/* История, гарантированно превышающая бюджет. */
void fill_over_budget_history(Engine& eng, size_t budget) {
    std::lock_guard<std::mutex> lk(eng.state().mtx);
    eng.state().session_budget = budget;
    eng.state().session.clear();
    eng.state().session.push_back(Message::user("исходная задача"));
    for (int i = 0; i < 60; ++i) {
        eng.state().session.push_back(
            turn_with_tool_result("рассуждение " + std::to_string(i),
                                 std::string(2000, 'y')));
    }
}

}  // namespace

TEST(compress_history_keeps_the_call_and_shrinks_the_result) {
    std::vector<Message> history;
    history.push_back(Message::user("задача"));
    for (int i = 0; i < 60; ++i) {
        history.push_back(turn_with_tool_result("ход " + std::to_string(i),
                                                std::string(2000, 'y')));
    }
    const size_t before = model_history_chars(history);
    ASSERT_TRUE(before > 60000);

    compress_history(history, 60000);
    const size_t after = model_history_chars(history);
    ASSERT_TRUE(after <= 60000);
    ASSERT_TRUE(after < before);

    /* Вызов уцелел: без него результат в транскрипте осиротел бы. */
    const MessagePart* part = nullptr;
    for (const Message& m : history) {
        if (const MessagePart* p = find_tool_part(m, "call_ход 0")) part = p;
    }
    ASSERT_TRUE(part != nullptr);
    ASSERT_EQ(part->tool_name(), std::string("read_file"));
    ASSERT_TRUE(part->has_result());
    /* Результат ПОМЕЧЕН, а не заменён заглушкой: сырой вывод остаётся в
     * сессии и в окне, а модель получает метку, названную в промпте. */
    ASSERT_TRUE(part->output_cleared());
    ASSERT_EQ(part->output().output, std::string(2000, 'y'));
    std::string transcript;
    for (const ModelMessage& mm : to_model_messages(history)) {
        transcript += mm.content;
        transcript += "\n";
    }
    ASSERT_TRUE(transcript.find(limits::kClearedToolOutput) !=
                std::string::npos);
    ASSERT_TRUE(transcript.find("сжат") == std::string::npos);
}

TEST(compress_history_keeps_user_messages_intact) {
    /* Реплика человека — продолжение задания. Раньше она обрезалась до
     * 60 байт, и агент терял уже данное указание. */
    std::vector<Message> history;
    history.push_back(Message::user("задача"));
    for (int i = 0; i < 60; ++i) {
        history.push_back(turn_with_tool_result("ход " + std::to_string(i),
                                                std::string(2000, 'y')));
    }
    Message user = Message::user("сделай проверку сам, две полосы по "
                                 "умолчанию — подтверждаю");
    history.insert(history.begin() + 30, user);
    const std::string expected = user.text();

    compress_history(history, 60000);

    bool found = false;
    for (const Message& m : history) {
        if (m.is_user() && m.text() == expected) found = true;
    }
    ASSERT_TRUE(found);
}

TEST(compress_history_keeps_the_recent_turns_intact) {
    /* Последние keep_recent сообщений — текущий и предыдущий ход. Их
     * результаты нужны модели, чтобы не читать те же файлы заново. */
    std::vector<Message> history;
    history.push_back(Message::user("задача"));
    for (int i = 0; i < 60; ++i) {
        history.push_back(turn_with_tool_result("ход " + std::to_string(i),
                                                std::string(2000, 'y')));
    }
    compress_history(history, 60000, /*keep_recent=*/24);

    /* Последний ход не тронут: его результат — то, над чем модель
     * работает прямо сейчас. */
    const MessagePart* last =
        find_tool_part(history.back(), "call_ход 59");
    ASSERT_TRUE(last != nullptr);
    ASSERT_FALSE(last->output_cleared());
    ASSERT_EQ(last->output().output, std::string(2000, 'y'));
}

TEST(compress_history_keeps_the_first_and_the_last_turn) {
    std::vector<Message> history;
    history.push_back(Message::user(std::string(2000, 'z')));
    for (int i = 0; i < 60; ++i) {
        history.push_back(
            turn_with_tool_result("ход " + std::to_string(i),
                                 std::string(2000, 'y')));
    }
    compress_history(history, 60000);
    /* Задача пользователя и последний ход — то, над чем модель работает
     * прямо сейчас, — не трогаются. Сжатая задача отняла бы у неё цель. */
    ASSERT_EQ(history.front().text().size(), (size_t)2000);
    const size_t last_body =
        find_tool_part(history.back(), "call_ход 59")->output().output.size();
    ASSERT_EQ(last_body, (size_t)2000);
}

TEST(compress_history_under_budget_is_a_no_op) {
    std::vector<Message> history;
    history.push_back(Message::user("маленькая задача"));
    history.push_back(Message::assistant(""));
    history.back().parts.push_back(MessagePart::text("короткий ответ"));
    const std::string before = history.back().text();
    compress_history(history, 60000);
    ASSERT_EQ(history.size(), (size_t)2);
    ASSERT_EQ(history.front().text(), std::string("маленькая задача"));
    ASSERT_EQ(history.back().text(), before);
}

TEST(compress_history_reports_progress_in_the_model_transcript) {
    /* Объём считается по ТРАНСКРИПТУ для модели: именно он уходит
     * провайдеру, и именно он ограничен бюджетом. */
    std::vector<Message> history;
    history.push_back(Message::user("задача"));
    history.push_back(turn_with_tool_result("ход", std::string(500, 'q')));
    /* Заголовок ToolOutput в транскрипт не попадает, а вызов и «RESULT [x]:»
     * попадают — отсюда и неравенство. */
    ASSERT_TRUE(model_history_chars(history) > 500);
}

/* ======================================================================
 * Регрессии: И0.1/D1 — дедлок сжатия истории
 *
 * state_.mtx — нерекурсивный std::mutex. Раньше AgentLoop::run брал его
 * вокруг блока «посчитать размер сессии», а внутри вызывал trim(), который
 * берёт тот же мьютекс. При превышении session_budget воркер-тред вставал
 * намертво, а UI (он читает то же состояние под тем же мьютексом) — зависал.
 *
 * Тесты ниже воспроизводят ровно этот сценарий: история длиннее бюджета +
 * вызов сжатия без внешнего лока. Если логика вернётся к «захватить лок
 * снаружи», тесты провалятся по таймауту. И5.7 класс SessionStore убран,
 * и проверка осталась прежней — суть дедлока не изменилась, изменилось
 * лишь то, что сжимается (сообщения, а не строки).
 * ====================================================================== */

TEST(history_compression_completes_over_budget) {
    auto& eng = Engine::instance();
    const size_t budget = 60000;
    fill_over_budget_history(eng, budget);

    size_t before = 0;
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        before = model_history_chars(eng.state().session);
    }
    ASSERT_TRUE(before > budget);

    /* Тот самый вызов, который раньше вешался. Запускаем в отдельном
     * потоке с таймаутом, чтобы дедлок валил тест, а не весь прогон. */
    auto fut = std::async(std::launch::async, [&eng] {
        eng.trim_history_if_needed();
    });
    ASSERT_TRUE(fut.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    fut.get();

    std::lock_guard<std::mutex> lk(eng.state().mtx);
    ASSERT_TRUE(model_history_chars(eng.state().session) <= budget);
}

TEST(history_compression_is_reentrant_safe_from_loop_pattern) {
    auto& eng = Engine::instance();
    fill_over_budget_history(eng, 40000);

    /* Имитируем точный паттерн AgentLoop::run: сжатие одним вызовом,
     * без захвата state_.mtx снаружи. */
    auto fut = std::async(std::launch::async, [&eng] {
        for (int step = 0; step < 5; ++step) {
            eng.trim_history_if_needed();
        }
    });
    ASSERT_TRUE(fut.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    fut.get();
}

TEST(history_compression_does_not_block_ui_reader) {
    auto& eng = Engine::instance();
    const size_t budget = 60000;
    fill_over_budget_history(eng, budget);

    std::atomic<bool> ui_stuck{false};
    std::atomic<bool> stop{false};

    /* «UI-поток»: читает состояние под state_.mtx каждый кадр. */
    std::thread ui([&] {
        while (!stop.load()) {
            {
                std::lock_guard<std::mutex> lk(eng.state().mtx);
                volatile size_t n = eng.state().session.size();
                (void)n;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    });

    /* «Воркер»: сжимает историю. Если trim() ждёт мьютект, который держит
     * вызывающий код, — воркер зависнет и перестанет освобождать лок,
     * после чего застрянет и «UI». */
    std::atomic<bool> worker_done{false};
    std::thread worker([&] {
        for (int i = 0; i < 20; ++i) eng.trim_history_if_needed();
        worker_done = true;
    });

    auto t0 = std::chrono::steady_clock::now();
    while (!worker_done.load() &&
           std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ui_stuck = !worker_done.load();

    stop = true;
    ui.join();
    if (!worker_done.load()) {
        /* Не держим мёртвый поток — тест просто провалится. */
        worker.detach();
    } else {
        worker.join();
    }
    ASSERT_FALSE(ui_stuck);
}

TEST(history_compression_within_budget_changes_nothing) {
    auto& eng = Engine::instance();
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        eng.state().session_budget = 60000;
        eng.state().session.clear();
        eng.state().session.push_back(Message::user("маленькая задача"));
        Message answer = Message::assistant("msg_0");
        answer.parts.push_back(MessagePart::text("короткий ответ"));
        eng.state().session.push_back(answer);
    }
    size_t before = 0;
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        before = model_history_chars(eng.state().session);
    }

    /* Сжатие в пределах бюджета — no-op, ничего не портит. */
    eng.trim_history_if_needed();
    ASSERT_EQ(eng.session_for_test().size(), (size_t)2);
    ASSERT_EQ(eng.session_for_test()[0].text(), std::string("маленькая задача"));
    std::lock_guard<std::mutex> lk(eng.state().mtx);
    ASSERT_EQ(model_history_chars(eng.state().session), before);
}

/* ======================================================================
 * Автосжатие по порогу окна (И7.10)
 * ======================================================================
 *
 * Проверяется не «вызвался ли сводщик», а ЧТО СТАЛО С ИСТОРИЕЙ и что
 * сказал пользователь. Сводщик приходит снаружи (см. engine.h), поэтому
 * тест кормит его заготовкой и смотрит на три вещи: сколько запросов,
 * какой формы история и какие события ушли в UI.
 *
 * События проверяются не по факту «было что-то», а по смыслу: молчание
 * при сжатии означало бы, что у человека исчезла часть разговора без
 * предупреждения — то есть ровно тот класс, который лечит И7.
 */

namespace {

/* Движок — синглтон, и правило реентерабельности требует вернуть всё,
 * что тест изменил: иначе следующий тест увидит чужие лимиты и историю. */
struct CompactionGuard {
    CompactionGuard()
        : limits(engine().state().model_limits),
          cfg(engine().state().compaction_config),
          budget(engine().state().session_budget),
          measured(engine().state().measured_input_tokens),
          session(engine().state().session),
          session_id(engine().state().session_id),
          callbacks(engine().callbacks()),
          events(engine().state().events.size()) {}
    ~CompactionGuard() {
        /* Колбэки восстанавливаются ТОЖЕ: тест, который зовёт init() со
         * своим каталогом, оставил бы после себя замыкание на локальную
         * переменную уже ушедшего теста, и следующий тест упал бы на
         * мусоре вместо своей ошибки. Первая версия этого теста так и
         * сделала — висячая ссылка, упавшая в СЛЕДУЮЩЕМ тесте. */
        engine().callbacks() = callbacks;
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().model_limits = limits;
        engine().state().compaction_config = cfg;
        engine().state().session_budget = budget;
        engine().state().measured_input_tokens = measured;
        engine().state().session = session;
        engine().state().session_id = session_id;
        if (engine().state().events.size() > events) {
            engine().state().events.resize(events);
        }
    }
    compaction::ModelLimits limits;
    compaction::CompactionConfig cfg;
    size_t budget;
    long long measured;
    std::vector<Message> session;
    std::string session_id;
    HostCallbacks callbacks;
    size_t events;
};

/* История из N ходов, каждый на tokens токенов вывода инструмента, и
 * МАЛЕНЬКИЙ ответ в конце.
 *
 * Маленький хвост здесь не для красоты: аварийная обрезка (compress_history)
 * по своему устройству не трогает первое и последнее сообщения — сжать
 * задачу значит отнять у модели её цель, а сжать ход, который обсуждается
 * прямо сейчас, значит стереть рассуждение. Поэтому сессия, у которой
 * ПОСЛЕДНИЙ ход сам больше бюджета, обрезкой не сжимается в принципе, и
 * проверка «довести до бюджета» на такой фикстуре проверяла бы не
 * обрезку, а её ограничение. */
void fill_window(std::vector<Message>& h, int turns, long long tokens) {
    h.clear();
    for (int i = 0; i < turns; ++i) {
        Message u = Message::user("задача " + std::to_string(i));
        h.push_back(u);
        Message a = Message::assistant(u.id);
        MessagePart p = MessagePart::tool("call_" + std::to_string(i), "bash");
        ToolOutput out;
        out.title = "bash";
        out.output = std::string(tokens * 4, 'o');
        p.set_result(out);
        a.parts.push_back(p);
        h.push_back(a);
    }
    Message last = Message::assistant(h.back().id);
    last.parts.push_back(MessagePart::text("текущий ответ короткий"));
    h.push_back(last);
}

/* Сводщик-заглушка: считает запросы и отдаёт заготовку. */
struct CountingTurn {
    int calls = 0;
    std::string answer = "## Цель\n- починить тест";
    std::string seen_system;

    compaction::SummaryTurn fn() {
        CountingTurn* self = this;
        return [self](const std::string& sys,
                      const std::vector<ModelMessage>& msgs,
                      std::string& text, std::string& error) {
            ++self->calls;
            self->seen_system = sys;
            if (self->answer.empty()) {
                error = "сводщик молчит";
                return false;
            }
            if (self->answer == "compact") {
                text = "compact";
                return true;
            }
            text = self->answer;
            return true;
        };
    }
};

std::vector<std::string> status_events() {
    std::vector<std::string> out;
    for (const AgentEvent& e : engine().state().events) {
        if (e.kind == AgentEvent::Status) out.push_back(e.text);
    }
    return out;
}

bool events_mention(const std::vector<std::string>& v, const std::string& sub) {
    for (const std::string& s : v) {
        if (s.find(sub) != std::string::npos) return true;
    }
    return false;
}

compaction::ModelLimits window_of(long long usable) {
    compaction::ModelLimits l;
    l.context = usable + 1000;
    l.max_output = 1000;
    return l;
}

} // anonymous namespace

TEST(an_intact_window_is_left_alone_and_the_summarizer_is_not_asked) {
    /* Главная проверка «сжатие не стало новым источником расходов»:
     * запрос к модели не должен делаться, пока окно цело. Иначе агент
     * платил бы за сводку на каждом шаге. */
    CompactionGuard guard;
    std::vector<Message> h;
    fill_window(h, 3, 1000);
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().session = h;
        engine().state().model_limits = window_of(200000);
        engine().state().compaction_config = compaction::CompactionConfig();
        engine().state().session_budget = 60000;
        engine().state().measured_input_tokens = 0;
    }
    CountingTurn turn;
    engine().compact_history_if_needed(turn.fn());

    ASSERT_EQ(turn.calls, 0);
    std::lock_guard<std::mutex> lk(engine().state().mtx);
    ASSERT_EQ(engine().state().session.size(), h.size());
    ASSERT_EQ(engine().state().session[0].id, h[0].id);
}

TEST(an_overfull_window_becomes_a_summary_a_tail_and_a_continuation) {
    CompactionGuard guard;
    std::vector<Message> h;
    fill_window(h, 6, 5000);
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().session = h;
        engine().state().model_limits = window_of(4000);
        engine().state().compaction_config = compaction::CompactionConfig();
        engine().state().session_budget = 10000000;
        engine().state().measured_input_tokens = 0;
    }
    CountingTurn turn;
    engine().compact_history_if_needed(turn.fn());

    ASSERT_EQ(turn.calls, 1);
    /* Сводщик получил промпт СВОДЩИКА, а не агентский: иначе он
     * составил бы сводку по правилам работы с инструментами. */
    ASSERT_EQ(turn.seen_system, std::string(kCompactionSystemPrompt));

    std::vector<Message> after;
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        after = engine().state().session;
    }
    /* Форма: сводка впереди, хвост следом, продолжение последним. */
    ASSERT_TRUE(after.size() >= 2);
    ASSERT_TRUE(after.front().parts[0].is(PartKind::Compaction));
    ASSERT_EQ(after.front().parts[0].text(), std::string("## Цель\n- починить тест"));
    ASSERT_TRUE(after.back().parts[0].is(PartKind::CompactionContinue));
    /* Старые сообщения головы больше не в истории — это и есть сжатие. */
    for (const Message& m : after) {
        ASSERT_TRUE(m.id == after.front().id || m.id == after.back().id ||
                    m.id.rfind("msg_user_", 0) != 0);
    }
    /* Измеренные токены сброшены: они относятся к ПРЕЖНЕЙ истории, и без
     * сброса переполнение объявлялось бы снова на каждом шаге — агент
     * сжимал бы историю до конца сессии, платя за запрос к модели. */
    ASSERT_EQ(engine().state().measured_input_tokens, 0LL);

    /* Пользователь узнал: и что сжимаем, и что вышло. */
    const std::vector<std::string> ev = status_events();
    ASSERT_TRUE(events_mention(ev, "Контекст переполнен"));
    ASSERT_TRUE(events_mention(ev, "Сводка готова"));
}

TEST(compaction_does_not_repeat_itself_on_the_next_step) {
    /* Ловушка D2: измеренные токены без сброса держат переполнение
     * включённым, и агент сжимает историю на каждом шаге. Проверка на
     * ВТОРОМ вызове сразу после успешного — ровно тот сценарий. */
    CompactionGuard guard;
    std::vector<Message> h;
    fill_window(h, 6, 5000);
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().session = h;
        engine().state().model_limits = window_of(4000);
        engine().state().compaction_config = compaction::CompactionConfig();
        engine().state().session_budget = 10000000;
        engine().state().measured_input_tokens = 30000;
    }
    CountingTurn turn;
    engine().compact_history_if_needed(turn.fn());
    ASSERT_EQ(turn.calls, 1);
    const size_t after_first = engine().state().session.size();

    engine().compact_history_if_needed(turn.fn());
    /* Второго запроса нет: после сжатия оценка крошечная, а измеренное
     * обнулено. */
    ASSERT_EQ(turn.calls, 1);
    ASSERT_EQ(engine().state().session.size(), after_first);
}

TEST(a_silent_summarizer_falls_back_to_the_line_trim_and_says_why) {
    /* Сводка не вышла — обрезка по строкам всё равно нужна (иначе история
     * продолжит расти в переполненное окно), но пользователь обязан
     * узнать ПОЧЕМУ сообщения исчезают: иначе это выглядит как каприз
     * плагина и портит работу. */
    CompactionGuard guard;
    std::vector<Message> h;
    fill_window(h, 6, 5000);
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().session = h;
        engine().state().model_limits = window_of(4000);
        engine().state().compaction_config = compaction::CompactionConfig();
        engine().state().session_budget = 4000;   /* обрезке есть что делать */
        engine().state().measured_input_tokens = 30000;
    }
    CountingTurn turn;
    turn.answer = "";   /* сводщик не ответил */
    engine().compact_history_if_needed(turn.fn());

    ASSERT_EQ(turn.calls, 1);
    const std::vector<std::string> ev = status_events();
    ASSERT_TRUE(events_mention(ev, "Сводка не получилась"));
    ASSERT_TRUE(events_mention(ev, "сводщик молчит"));
    /* Свёрнутой сводки в истории нет — иначе компакт-обёртка без текста
     * заняла бы место головы, и работа пропала бы целиком. */
    for (const Message& m : engine().state().session) {
        for (const MessagePart& p : m.parts) {
            ASSERT_FALSE(p.is(PartKind::Compaction));
        }
    }
    /* Аварийная обрезка всё же отработала. */
    std::lock_guard<std::mutex> lk(engine().state().mtx);
    ASSERT_TRUE(model_history_chars(engine().state().session) <= 4000);
}

TEST(a_summarizer_that_gives_up_is_told_the_session_keeps_going) {
    /* Слово-выход «compact» от сводщика означает: даже под сводку места
     * не хватило. Это НЕ повод ронять задачу и НЕ повод молчать. */
    CompactionGuard guard;
    std::vector<Message> h;
    fill_window(h, 6, 5000);
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().session = h;
        engine().state().model_limits = window_of(4000);
        engine().state().compaction_config = compaction::CompactionConfig();
        engine().state().session_budget = 10000000;
        engine().state().measured_input_tokens = 30000;
    }
    CountingTurn turn;
    turn.answer = "compact";
    engine().compact_history_if_needed(turn.fn());

    ASSERT_EQ(turn.calls, 1);
    const std::vector<std::string> ev = status_events();
    ASSERT_TRUE(events_mention(ev, "Сводка не получилась"));
    /* История не тронута сжатием, но и задача не помечена проваленной:
     * это решение вызывающего, и оно здесь принималось неверно. */
    ASSERT_TRUE(engine().state().outcome == TaskOutcome::None);
}

TEST(pruning_lands_even_when_the_window_is_intact) {
    /* Прореживание (И7.9) не требует переполнения и не стоит запроса к
     * модели, поэтому его метки обязаны дойти до истории при любом
     * вызове — иначе политика была бы «вызвал и забыл». */
    CompactionGuard guard;
    std::vector<Message> h;
    fill_window(h, 6, 20000);
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().session = h;
        engine().state().model_limits = window_of(100000000);   /* цело */
        engine().state().compaction_config = compaction::CompactionConfig();
        engine().state().session_budget = 10000000;
        engine().state().measured_input_tokens = 0;
    }
    compaction::CompactionConfig cfg;
    cfg.prune = true;
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().compaction_config = cfg;
    }
    CountingTurn turn;
    engine().compact_history_if_needed(turn.fn());

    ASSERT_EQ(turn.calls, 0);
    int cleared = 0;
    for (const Message& m : engine().state().session) {
        for (const MessagePart& p : m.parts) {
            if (p.output_cleared()) ++cleared;
        }
    }
    /* Четыре хода просмотрены, два последних защищены, выгода проходит
     * порог — значит очищены два самых старых вызова. */
    ASSERT_EQ(cleared, 2);

    /* Тот же вызов с выключенным прореживанием не метит НИЧЕГО. Проверка
     * на ту же историю и то же окно: иначе «прореживание не хуже» было бы
     * правдой только потому, что в первом случае оно что-то сделало. */
    CompactionGuard off;
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().session = h;
        engine().state().compaction_config = compaction::CompactionConfig();
        engine().state().measured_input_tokens = 0;
    }
    CountingTurn quiet;
    engine().compact_history_if_needed(quiet.fn());
    int marked = 0;
    for (const Message& m : engine().state().session) {
        for (const MessagePart& p : m.parts) {
            if (p.output_cleared()) ++marked;
        }
    }
    ASSERT_EQ(marked, 0);
}

TEST(compact_under_a_local_budget_alone_never_asks_the_model) {
    /* Локальный бюджет символов ограничивает файл сессии, а не модель.
     * Превышение его без переполнения окна НЕ должно запускать сводку:
     * она стоит запроса к модели ради того, чего модель не заметит. */
    CompactionGuard guard;
    std::vector<Message> h;
    fill_window(h, 4, 3000);
    /* Длинная реплика человека: именно её обрезка до 60 байт и теряла
     * продолжение задания. */
    h.front().parts.clear();
    h.front().parts.push_back(MessagePart::text(std::string(500, 'п')));
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().session = h;
        engine().state().model_limits = window_of(100000000);
        engine().state().compaction_config = compaction::CompactionConfig();
        engine().state().session_budget = 1000;   /* локально мало */
        engine().state().measured_input_tokens = 0;
    }
    CountingTurn turn;
    engine().compact_history_if_needed(turn.fn());

    ASSERT_EQ(turn.calls, 0);
    std::lock_guard<std::mutex> lk(engine().state().mtx);
    /* Аварийная обрезка отработала: локальный предел держится. */
    ASSERT_TRUE(model_history_chars(engine().state().session) <= 1000);
    /* Но реплика человека НЕ обрезана: её потеря и была причиной «агент
     * теряет нить». */
    ASSERT_EQ(engine().state().session.front().text(),
              std::string(500, 'п'));
}

/* Общий помощник фазовых тестов определён ниже по файлу; здесь он нужен
 * раньше, чем там. */
static fs::path make_tmp_project();

TEST(a_compacted_session_is_written_to_disk) {
    /* Свёрнутое состояние обязано пережить перезагрузку: иначе resume
     * вернул бы прежнюю историю, и агент заплатил бы за ту же сводку
     * заново — на следующем же шаге. */
    fs::path tmp = make_tmp_project();
    HostCallbacks cb;
    cb.llm_chat = [](const std::string&, const std::vector<ModelMessage>&,
                     LlmReply&) { return false; };
    cb.llm_complete = [](const std::string&, const std::string&,
                         std::string&) { return false; };
    cb.llm_is_connected = []() { return false; };
    cb.chat_event = [](const std::string&) {};
    /* Захват ЗНАЧЕНИЕМ, а не ссылкой: tmp переживёт сам себя только до
     * конца теста, а замыкание в колбэках движка живёт дольше (синглтон).
     * Guard выше возвращает колбэки, но висячая ссылка успела бы
     * сработать между restore и следующим тестом. */
    const fs::path dir = tmp;
    cb.path_data_dir = [dir]() -> std::string { return dir.string(); };

    CompactionGuard guard;
    engine().init(cb);
    std::vector<Message> h;
    fill_window(h, 6, 5000);
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().session = h;
        engine().state().session_id.clear();
        engine().state().model_limits = window_of(4000);
        engine().state().compaction_config = compaction::CompactionConfig();
        engine().state().session_budget = 10000000;
        engine().state().measured_input_tokens = 30000;
    }
    CountingTurn turn;
    engine().compact_history_if_needed(turn.fn());
    ASSERT_EQ(turn.calls, 1);

    std::vector<Message> in_memory;
    std::string session_id;
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        in_memory = engine().state().session;
        session_id = engine().state().session_id;
    }
    /* Файл существует, и в нём ровно та же история в том же порядке:
     * порядок после сжатия НЕ хронологический (7.8), и именно поэтому
     * файл читается как есть, без сортировки по идентификатору. */
    SessionFile file;
    std::string error;
    std::vector<std::string> warnings;
    const std::string path = SessionArchive::file_path(tmp.string(), session_id);
    ASSERT_TRUE(!path.empty());
    ASSERT_TRUE(SessionArchive::load(path, file, &error, &warnings));
    ASSERT_TRUE(warnings.empty());
    ASSERT_EQ(file.messages.size(), in_memory.size());
    for (size_t i = 0; i < in_memory.size(); ++i) {
        ASSERT_EQ(file.messages[i].id, in_memory[i].id);
    }
    ASSERT_TRUE(file.messages[0].parts[0].is(PartKind::Compaction));
    fs::remove_all(tmp);
}

TEST(compaction_is_safe_from_the_loop_pattern_with_a_model_call_inside) {
    /* Тот же сценарий, что у обрезки (D1), но жёстче: сжатие делает
     * ЗАПРОС К МОДЕЛИ между захватами state_.mtx. Если лок берётся до
     * запроса или не отпускается, тест провалится по таймауту. */
    CompactionGuard guard;
    std::vector<Message> h;
    fill_window(h, 6, 5000);
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().session = h;
        engine().state().model_limits = window_of(4000);
        engine().state().compaction_config = compaction::CompactionConfig();
        engine().state().session_budget = 10000000;
        engine().state().measured_input_tokens = 30000;
    }
    CountingTurn turn;
    auto fut = std::async(std::launch::async, [&turn] {
        for (int step = 0; step < 3; ++step) {
            engine().compact_history_if_needed(turn.fn());
        }
    });
    ASSERT_TRUE(fut.wait_for(std::chrono::seconds(10)) ==
                std::future_status::ready);
    fut.get();
    /* Сводка случилась ровно один раз: три шага подряд не должны были
     * сжимать историю трижды (см. предыдущую проверку). */
    ASSERT_EQ(turn.calls, 1);
}

TEST(engine_settings_deploy_remote_dir_roundtrip) {
    std::map<std::string, std::string> settings;
    HostCallbacks cb;
    cb.llm_chat = [](const std::string&, const std::vector<ModelMessage>&, LlmReply&) { return false; };
    cb.llm_complete = [](const std::string&, const std::string&, std::string&) { return false; };
    cb.llm_is_connected = []() { return false; };
    cb.path_data_dir = []() { return std::string(); };
    cb.path_config_dir = []() { return std::string(); };
    cb.settings_get = [&](const std::string& key, const std::string& def) -> std::string {
        auto it = settings.find(key);
        return it != settings.end() ? it->second : def;
    };
    cb.settings_set = [&](const std::string& key, const std::string& value) {
        settings[key] = value;
    };
    cb.chat_event = [](const std::string&) {};

    auto& eng = Engine::instance();
    eng.init(cb);

    /* Сохраняем путь деплоя. */
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        eng.state().deploy_remote_dir = "/var/www/remote";
    }
    eng.save_settings();

    /* Очищаем поле и перезагружаем настройки. */
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        eng.state().deploy_remote_dir.clear();
    }
    eng.load_settings();

    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        ASSERT_EQ(eng.state().deploy_remote_dir, std::string("/var/www/remote"));
    }
}

TEST(engine_fsm_state_transitions) {
    std::map<std::string, std::string> settings;
    HostCallbacks cb;
    cb.settings_get = [&](const std::string& key, const std::string& def) -> std::string {
        auto it = settings.find(key);
        return it != settings.end() ? it->second : def;
    };
    cb.settings_set = [&](const std::string& key, const std::string& value) {
        settings[key] = value;
    };
    cb.chat_event = [](const std::string&) {};

    auto& eng = Engine::instance();
    eng.init(cb);

    /* По умолчанию — Idle. */
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        ASSERT_EQ((int)eng.state().state, (int)AgentState::Idle);
    }

    /* Каждый реальный переход публикует observer-событие. */
    size_t events_before;
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        events_before = eng.state().events.size();
    }
    eng.set_state(AgentState::Planning);
    eng.set_state(AgentState::Executing);
    eng.set_state(AgentState::WaitingPermission);
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        ASSERT_EQ((int)eng.state().state, (int)AgentState::WaitingPermission);
        ASSERT_TRUE(eng.state().events.size() >= events_before + 3);
    }

    /* Имена состояний (human-readable). */
    ASSERT_EQ(std::string(agent_state_name(AgentState::Idle)), std::string("Idle"));
    ASSERT_EQ(std::string(agent_state_name(AgentState::Planning)), std::string("План"));
    ASSERT_EQ(std::string(agent_state_name(AgentState::WaitingPermission)),
              std::string("Ожидание разрешения"));
    ASSERT_EQ(std::string(agent_state_name(AgentState::Aborted)), std::string("Прервано"));

    /* Повторный переход в то же состояние не спамит событие. */
    size_t events_now;
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        events_now = eng.state().events.size();
    }
    eng.set_state(AgentState::WaitingPermission);
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        ASSERT_EQ(eng.state().events.size(), events_now);
    }
}

/* ======================================================================
 * Фаза 3: list / edit_file / undo_edit / web_fetch / git_*
 * ====================================================================== */

static void init_tools_for_phase3(const fs::path& project) {
    HostCallbacks cb;
    cb.llm_chat = [](const std::string&, const std::vector<ModelMessage>&, LlmReply&) { return false; };
    cb.llm_complete = [](const std::string&, const std::string&, std::string&) { return false; };
    cb.llm_is_connected = []() { return false; };
    cb.chat_event = [](const std::string&) {};
    Engine::instance().init(cb);
    {
        std::lock_guard<std::mutex> lk(engine_state().mtx);
        engine_state().project_dir = project.string();
    }
    register_base_tools();
    register_git_tools();
}

static fs::path make_tmp_project() {
    fs::path tmp = fs::temp_directory_path()
        / ("wp_coder_p3_" + std::to_string(::getpid()) + "_" + std::to_string(std::rand()));
    fs::remove_all(tmp);
    fs::create_directories(tmp);
    /* И11.5: каталог убирается в конце прогона (test_framework.h), а не остаётся в /tmp до следующего. */
    register_tmp_tree(tmp.string());
    return tmp;
}

TEST(read_file_preserves_utf8_at_limit) {
    fs::path tmp = make_tmp_project();
    {
        std::ofstream f(tmp / "boundary.txt", std::ios::binary);
        f << std::string(11999, 'a') << "\xE2\x94\x80" << "tail";
    }
    init_tools_for_phase3(tmp);

    ToolArgs a;
    a.path = "boundary.txt";
    a.k = 0;
    std::string result = ToolsRegistry::instance().run("read_file", a);

    ASSERT_TRUE(text::is_valid_utf8(result));
    fs::remove_all(tmp);
}

TEST(list_lists_files_and_dirs) {
    fs::path tmp = make_tmp_project();
    {
        std::ofstream f(tmp / "alpha.txt"); f << "x";
        std::ofstream f2(tmp / "beta.py");  f2 << "y";
        fs::create_directory(tmp / "subdir");
    }
    init_tools_for_phase3(tmp);

    ToolArgs a;
    a.path = tmp.string();
    std::string r = ToolsRegistry::instance().run("list", a);
    ASSERT_TRUE(r.find("alpha.txt") != std::string::npos);
    ASSERT_TRUE(r.find("beta.py") != std::string::npos);
    ASSERT_TRUE(r.find("subdir/") != std::string::npos);
    fs::remove_all(tmp);
}

TEST(web_fetch_empty_url_rejected) {
    fs::path tmp = make_tmp_project();
    init_tools_for_phase3(tmp);
    /* И1.6: url обязателен — отказ приходит из валидации схемы. */
    ToolArgs a;
    std::string r = ToolsRegistry::instance().run("web_fetch", a);
    ASSERT_TRUE(r.find("invalid arguments") != std::string::npos);
    ASSERT_TRUE(r.find("url") != std::string::npos);
    /* Явно переданный пустой url доходит до обработчика. */
    json::JsonValue args = json::JsonValue::object();
    args.set("url", "");
    std::string r2 = ToolsRegistry::instance().run("web_fetch", args);
    ASSERT_TRUE(r2.find("пустой url") != std::string::npos);
    fs::remove_all(tmp);
}

/* Обобщённый fallback: напечатанные JSON-аргументы без ключа "tool"
 * распознаются как вызов зарегистрированного инструмента по СХЕМЕ
 * (обратное сопоставление через ToolsRegistry). Закрывает системную
 * картину ses_000000000502 (beam/kilo) и ses_000000000435/542
 * (qwen-flash): модель напечатала `{"url":...,"extract":...}` для
 * web_fetch, `{"url":...}` для headless_render, `{"url":...,"path":...}`
 * для download_url — whitelist knew только `url`→web_fetch, и всё
 * остальное уходило в текст.
 *
 * Инструменты регистрируются init_tools_for_phase3 (base + git).
 * headless_render/screenshot — wordpress-модуль, не в base, поэтому
 * проверяем по web_fetch и download_url (оба в base). */
TEST(engine_extract_action_fallback_schema_infer) {
    fs::path tmp = make_tmp_project();
    init_tools_for_phase3(tmp);

    /* download_url: properties = {url(required), path(optional)}.
     * Напечатанный объект с "url" + "path" распознаётся как
     * download_url (write-инструмент, не read-only — иначе навсегда
     * остался бы текстом, как в ses_000000000502). */
    {
        std::string rest;
        const std::string block =
            Engine::extract_action(
                "{\"url\":\"https://x.ru/img.png\",\"path\":\"ref/img.png\"}", rest);
        ASSERT_TRUE(!block.empty());
        Engine::Action act;
        ASSERT_TRUE(Engine::parse_action(block, act));
        ASSERT_EQ(act.tool, std::string("download_url"));
    }
    /* web_fetch (read-only) по-прежнему НЕ захватывается здесь: он
     * остаётся текстом и авто-выполняется через try_infer_readonly_call.
     * `extract` есть только у web_fetch, поэтому download_url на
     * {"url","extract"} не совпадает (все ключи должны входить в схему). */
    {
        std::string rest;
        const std::string block =
            Engine::extract_action(
                "{\"url\":\"https://x.ru\",\"extract\":\"links\"}", rest);
        ASSERT_TRUE(block.empty());
    }
    fs::remove_all(tmp);
}

TEST(edit_file_replaces_line_range) {
    fs::path tmp = make_tmp_project();
    {
        std::ofstream f(tmp / "e.txt");
        f << "alpha\nbeta\ngamma\ndelta\n";
    }
    init_tools_for_phase3(tmp);

    ToolArgs a;
    a.path = "e.txt";
    a.k = 2;      // строка 2 (1-based)
    a.query = "3"; // до строки 3 включительно
    a.content = "BETA2\nGAMMA2";  // две новые строки
    std::string r = ToolsRegistry::instance().run("edit_file", a);
    ASSERT_TRUE(r.find("[edit_file]") != std::string::npos);
    ASSERT_TRUE(r.find("2-3") != std::string::npos);

    std::ifstream fin(tmp / "e.txt");
    std::string content((std::istreambuf_iterator<char>(fin)),
                        std::istreambuf_iterator<char>());
    ASSERT_TRUE(content.find("alpha\nBETA2\nGAMMA2\ndelta\n") != std::string::npos);
    fs::remove_all(tmp);
}

TEST(edit_file_out_of_range_rejected) {
    fs::path tmp = make_tmp_project();
    {
        std::ofstream f(tmp / "e.txt");
        f << "one\ntwo\n";
    }
    init_tools_for_phase3(tmp);

    ToolArgs a;
    a.path = "e.txt";
    a.k = 10;  // за пределами файла
    a.content = "x";  // content обязателен по схеме (И1.6)
    std::string r = ToolsRegistry::instance().run("edit_file", a);
    ASSERT_TRUE(r.find("диапазон строк вне файла") != std::string::npos);
    fs::remove_all(tmp);
}

/* И10.3: `undo_edit` и его .orig-проверка убраны — откатом занимается
 * инструмент `revert` (core/snapshot.h), и write_file больше не оставляет
 * резервных копий. На их месте здесь проверяется, что мусора НЕ
 * появляется: прежняя проверка «.orig есть» была бы на новом коде
 * неправильной, а «.orig нет» ловит возврат backup_file, если его
 * кто-то вернёт ради «отката одного файла». */
TEST(write_file_leaves_no_backup_copies_behind) {
    fs::path tmp = make_tmp_project();
    {
        std::ofstream f(tmp / "u.txt");
        f << "old-content";
    }
    init_tools_for_phase3(tmp);

    ToolArgs w;
    w.path = "u.txt";
    w.content = "new-content";
    std::string wr = ToolsRegistry::instance().run("write_file", w);
    ASSERT_TRUE(wr.find("[записано]") != std::string::npos);
    if (fs::exists(tmp / "u.txt.orig")) {
        std::cerr << "  write_file снова оставил .orig" << std::endl;
    }
    ASSERT_FALSE(fs::exists(tmp / "u.txt.orig"));
    fs::remove_all(tmp);
}

TEST(git_tools_require_project_dir) {
    fs::path tmp = make_tmp_project();
    init_tools_for_phase3(tmp);
    {
        std::lock_guard<std::mutex> lk(engine_state().mtx);
        engine_state().project_dir.clear();
    }
    ToolArgs a;
    std::string r = ToolsRegistry::instance().run("git_add", a);
    ASSERT_TRUE(r.find("не задан project_dir") != std::string::npos);

    ToolArgs b;
    std::string r2 = ToolsRegistry::instance().run("git_branch", b);
    ASSERT_TRUE(r2.find("не задан project_dir") != std::string::npos);
    fs::remove_all(tmp);
}

TEST(git_checkout_requires_branch_name) {
    fs::path tmp = make_tmp_project();
    init_tools_for_phase3(tmp);
    /* И1.6: query обязателен по схеме — пустой вызов отсекается валидацией. */
    ToolArgs a;  // query пуст
    std::string r = ToolsRegistry::instance().run("git_checkout", a);
    ASSERT_TRUE(r.find("invalid arguments") != std::string::npos);
    /* Явно переданный пустой query доходит до обработчика. */
    json::JsonValue args = json::JsonValue::object();
    args.set("query", "");
    std::string r2 = ToolsRegistry::instance().run("git_checkout", args);
    ASSERT_TRUE(r2.find("укажи ветку") != std::string::npos);
    fs::remove_all(tmp);
}

TEST(git_tools_work_in_real_repo) {
    /* Регрессия: git-команды падали с «timeout: failed to run 'cd'»,
     * т.к. команда строилась через «cd ... && git ...», а timeout(1)
     * не понимает встроенные команды shell. Исправлено: git -C <dir>. */
    fs::path tmp = make_tmp_project();
    /* Инициализируем реальный git-репозиторий. */
    {
        std::string out;
        int rc = -1;
        bool ok1 = shell::run_capture_status(
            "git -C " + tmp.string() + " init", out, rc, 30);
        ASSERT_TRUE(ok1 || rc == 0);  // git собран и каталог инициализируется
        /* Identity для commit (в тесте git не знает user). */
        shell::run_capture_status("git -C " + tmp.string() + " config user.email test@example.com", out, rc, 10);
        shell::run_capture_status("git -C " + tmp.string() + " config user.name test", out, rc, 10);
    }
    init_tools_for_phase3(tmp);

    ToolArgs a;
    std::string r = ToolsRegistry::instance().run("git_status", a);
    /* Не должно быть ошибки «cd» — только нормальный git-вывод от состояния.
     * Проверяем САМУ ошибку регрессии, а не подстроку «cd»: git печатает
     * хеш коммита, и примерно в 2 % прогонов он начинается с «cd»
     * (например 3fcd812) — такой тест падал бы по случайной причине и
     * учил бы игнорировать красное. */
    ASSERT_TRUE(r.find("failed to run 'cd'") == std::string::npos);
    ASSERT_TRUE(r.find("git status") != std::string::npos);

    /* git_add + git_commit работают в реальном репо. */
    {
        std::ofstream f(tmp / "a.txt"); f << "x";
    }
    ToolArgs add;
    add.path = "a.txt";
    std::string ra = ToolsRegistry::instance().run("git_add", add);
    ASSERT_TRUE(ra.find("[git add]") != std::string::npos);

    ToolArgs cm;
    cm.query = "test commit";
    std::string rc2 = ToolsRegistry::instance().run("git_commit", cm);
    ASSERT_TRUE(rc2.find("failed to run 'cd'") == std::string::npos);
    ASSERT_TRUE(rc2.find("test commit") != std::string::npos);

    ToolArgs log;
    log.k = 3;
    std::string rl = ToolsRegistry::instance().run("git_log", log);
    ASSERT_TRUE(rl.find("test commit") != std::string::npos);

    fs::remove_all(tmp);
}

/* ======================================================================
 * Фаза 5: resume сессии (5.2), настройки агента (5.3)
 * ====================================================================== */

TEST(save_load_session_roundtrip) {
    fs::path tmp = make_tmp_project();
    HostCallbacks cb;
    cb.llm_chat = [](const std::string&, const std::vector<ModelMessage>&, LlmReply&) { return false; };
    cb.llm_complete = [](const std::string&, const std::string&, std::string&) { return false; };
    cb.llm_is_connected = []() { return false; };
    cb.chat_event = [](const std::string&) {};
    cb.path_data_dir = [&tmp]() -> std::string { return tmp.string(); };

    auto& eng = Engine::instance();
    eng.init(cb);

    {
        /* Синглтон: чистим сессию от предыдущих тестов. */
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        eng.state().session.clear();
        eng.state().session.push_back(Message::user("привет"));
        Message answer = Message::assistant("");
        answer.parts.push_back(MessagePart::text("привет!\n\"quoted\""));
        eng.state().session.push_back(answer);
    }
    eng.save_session();
    /* И5.6: файл теперь <data_dir>/wp_coder/sessions/<session_id>.json.
     * Старый единый session.json больше не читается и не пишется —
     * формат истории изменился целиком (части, parent_id, состояния). */
    {
        std::vector<fs::path> files;
        for (const auto& e : fs::directory_iterator(tmp / "wp_coder" / "sessions")) {
            if (e.path().extension() == ".json") files.push_back(e.path());
        }
        ASSERT_EQ(files.size(), (size_t)1);
        ASSERT_TRUE(files[0].filename().string().rfind("ses_", 0) == 0);
    }

    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        eng.state().session.clear();
    }
    eng.load_session();

    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        ASSERT_EQ(eng.state().session.size(), (size_t)2);
        ASSERT_EQ(eng.state().session[0].role, std::string("user"));
        ASSERT_EQ(eng.state().session[0].text(), std::string("привет"));
        /* Экранирование кавычек/переводов строк переживает roundtrip. */
        ASSERT_EQ(eng.state().session[1].text(), std::string("привет!\n\"quoted\""));
        /* И5.7: round-trip больше не разбирает историю в строки, поэтому
         * переживает и СТРУКТУРА: части, идентификаторы, родитель. */
        ASSERT_TRUE(!eng.state().session[0].id.empty());
        ASSERT_EQ(eng.state().session[1].parts.size(), (size_t)1);
        ASSERT_TRUE(eng.state().session[1].parts[0].is(PartKind::Text));
    }

    /* clear_session удаляет и файл на диске. */
    eng.clear_session();
    {
        std::vector<fs::path> files;
        std::error_code ec;
        if (fs::is_directory(tmp / "wp_coder" / "sessions", ec)) {
            for (const auto& e : fs::directory_iterator(tmp / "wp_coder" / "sessions")) {
                if (e.path().extension() == ".json") files.push_back(e.path());
            }
        }
        ASSERT_EQ(files.size(), (size_t)0);
    }

    fs::remove_all(tmp);
}

TEST(load_session_empty_when_no_file) {
    fs::path tmp = make_tmp_project();
    HostCallbacks cb;
    cb.llm_is_connected = []() { return false; };
    cb.chat_event = [](const std::string&) {};
    cb.path_data_dir = [&tmp]() -> std::string { return tmp.string(); };
    auto& eng = Engine::instance();
    eng.init(cb);

    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        eng.state().session.clear();
    }
    eng.load_session();  // файла нет — ничего не должно сломаться
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        ASSERT_TRUE(eng.state().session.empty());
    }
    fs::remove_all(tmp);
}

/* И0.5 / D10 — сессия с '}' и '\"' внутри содержимого.
 *
 * Старый load_session искал "{\"role\"" и брал содержимое до ПЕРВОГО '}'.
 * В коде '}' встречается на каждой второй строке (function f() {}),
 * поэтому resume молча обрезал сообщения. */
TEST(save_load_session_survives_braces_and_escapes) {
    fs::path tmp = make_tmp_project();
    HostCallbacks cb;
    cb.llm_chat = [](const std::string&, const std::vector<ModelMessage>&, LlmReply&) { return false; };
    cb.llm_is_connected = []() { return false; };
    cb.chat_event = [](const std::string&) {};
    cb.path_data_dir = [&tmp]() -> std::string { return tmp.string(); };

    auto& eng = Engine::instance();
    eng.init(cb);

    const std::string tricky =
        "<?php\n"
        "function wp_demo() {\n"
        "    $obj = ['a' => 1];\n"
        "    if ($x) { return ['ok' => true]; }\n"
        "}\n"
        "/* \"кавычки\" и \\ обратный слэш */\n"
        "wp_json_encode(array(1, 2, 3));\n";
    const std::string plan = "[ПЛАН]\n1. Создать класс\n2. Хук add_action('init', ...)\n";

    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        eng.state().session.clear();
        eng.state().session.push_back(Message::user("напиши функцию"));
        /* Ход с вызовом инструмента: раньше вызов и его результат были
         * двумя СТРОКАМИ, и склейка «RESULT [x]:» была единственным
         * признаком принадлежности (её можно было подделать). */
        Message turn = Message::assistant(eng.state().session.back().id);
        turn.parts.push_back(MessagePart::text(tricky));
        json::JsonValue args = json::JsonValue::object();
        args.set("path", "wp_demo.php");
        args.set("content", tricky);
        MessagePart call = MessagePart::tool(
            "call_0", "write_file", args,
            "{\"tool\": \"write_file\", \"path\": \"wp_demo.php\"}");
        ToolOutput out;
        out.title = "write wp_demo.php";
        out.output = "Записано " + std::to_string(tricky.size()) + " байт";
        call.set_result(out);
        turn.parts.push_back(std::move(call));
        eng.state().session.push_back(turn);

        Message plan_msg = Message::assistant(turn.id);
        plan_msg.parts.push_back(MessagePart::text(plan));
        eng.state().session.push_back(plan_msg);
    }
    eng.save_session();
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        eng.state().session.clear();
    }
    eng.load_session();

    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        const std::vector<Message>& h = eng.state().session;
        ASSERT_EQ(h.size(), (size_t)3);
        ASSERT_EQ(h[1].text(), tricky);
        ASSERT_EQ(h[2].text(), plan);
        /* Вызов пережил round-trip целиком: имя, аргументы, сырой блок и
         * состояние. Раньше всё это терялось — история разбиралась в строки
         * (отклонение 35), и результат возвращался в модель отдельной
         * репликой без единого следа о том, что он вызвал. */
        const MessagePart* call = find_tool_part(h[1], "call_0");
        ASSERT_TRUE(call != nullptr);
        ASSERT_EQ(call->tool_name(), std::string("write_file"));
        ASSERT_EQ(call->args().get_string("content"), tricky);
        ASSERT_EQ(call->state(), ToolState::Completed);
        ASSERT_EQ(call->output().title, std::string("write wp_demo.php"));
        ASSERT_TRUE(call->raw_call().find("wp_demo.php") != std::string::npos);
        /* Идентификаторы и родитель — тоже: по ним UI (И11) строит дерево. */
        ASSERT_EQ(h[1].parent_id, h[0].id);
        ASSERT_EQ(h[2].parent_id, h[1].id);
        /* Транскрипт для модели содержит и вызов, и его результат. */
        const std::vector<ModelMessage> model = to_model_messages(h);
        ASSERT_TRUE(model.size() >= 3);
        std::string transcript;
        for (const ModelMessage& m : model) transcript += m.content + "\n";
        ASSERT_TRUE(transcript.find("RESULT [write_file]:") != std::string::npos);
    }

    eng.clear_session();
    fs::remove_all(tmp);
}

/* Битый файл сессии не должен ронять загрузку — и не должен молча
 * превращаться в пустую сессию с последующей перезаписью. */
TEST(load_session_rejects_corrupt_file) {
    fs::path tmp = make_tmp_project();
    HostCallbacks cb;
    cb.llm_is_connected = []() { return false; };
    cb.chat_event = [](const std::string&) {};
    cb.path_data_dir = [&tmp]() -> std::string { return tmp.string(); };
    auto& eng = Engine::instance();
    eng.init(cb);

    /* И5.6: путь сессии — <data_dir>/wp_coder/sessions/<id>.json, и текущая
     * сессия ищется там по самому свежему файлу. */
    fs::create_directories(tmp / "wp_coder" / "sessions");
    fs::path bad = tmp / "wp_coder" / "sessions" / "ses_000000000099.json";
    {
        /* Обрезанный JSON: строковый литерал не закрыт. */
        std::ofstream f(bad, std::ios::binary | std::ios::trunc);
        f << "{\"version\":1,\"messages\":[{\"role\":\"user\","
             "\"content\":\"незакрытая строка}]";
    }
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        eng.state().session.clear();
    }
    eng.load_session();
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        ASSERT_TRUE(eng.state().session.empty());
    }
    /* Повреждённый файл убран, чтобы он не ломал следующий запуск. */
    ASSERT_FALSE(fs::exists(bad));

    fs::remove_all(tmp);
}

/* Юнит-тесты самого разборщика (core/json_utils.h). */
TEST(json_parse_message_array_handles_braces) {
    std::vector<std::pair<std::string, std::string>> out;
    std::string s =
        R"([{"role":"user","content":"a}b{c"},{"role":"assistant","content":"d\"e\\f\n"}])";
    ASSERT_TRUE(json::parse_message_array(s, out));
    ASSERT_EQ(out.size(), (size_t)2);
    ASSERT_EQ(out[0].first, std::string("user"));
    ASSERT_EQ(out[0].second, std::string("a}b{c"));
    ASSERT_EQ(out[1].first, std::string("assistant"));
    ASSERT_EQ(out[1].second, std::string("d\"e\\f\n"));
}

TEST(json_parse_message_array_empty_and_invalid) {
    std::vector<std::pair<std::string, std::string>> out;
    ASSERT_TRUE(json::parse_message_array("[]", out));
    ASSERT_TRUE(out.empty());
    ASSERT_TRUE(json::parse_message_array("  [ ]  ", out));
    ASSERT_TRUE(out.empty());
    ASSERT_FALSE(json::parse_message_array("", out));
    ASSERT_FALSE(json::parse_message_array("{}", out));
    ASSERT_FALSE(json::parse_message_array(R"([{"role":"user"}])", out));
    ASSERT_FALSE(json::parse_message_array(R"([{"role":1}])", out));
    ASSERT_FALSE(json::parse_message_array(R"([{"role":"user","content":"x")", out));
}

TEST(json_parse_message_array_unicode_escapes) {
    std::vector<std::pair<std::string, std::string>> out;
    /* \uD83D\uDE00 — сурогатная пара эмодзи (обычная запись JSON). */
    std::string s =
        R"([{"role":"user","content":"\u041f\u0440\u0438\u0432\u0435\u0442 \ud83d\ude00"}])";
    ASSERT_TRUE(json::parse_message_array(s, out));
    ASSERT_EQ(out.size(), (size_t)1);
    ASSERT_TRUE(out[0].second.find("Привет") != std::string::npos);
    ASSERT_TRUE(out[0].second.find("\xF0\x9F\x98\x80") != std::string::npos);
    /* Одиночный сурогат не должен ломать разбор — подменяется на U+FFFD. */
    std::vector<std::pair<std::string, std::string>> out2;
    ASSERT_TRUE(json::parse_message_array(
        R"([{"role":"user","content":"\ud83d"}])", out2));
    ASSERT_EQ(out2.size(), (size_t)1);
    ASSERT_TRUE(out2[0].second.find("\xEF\xBF\xBD") != std::string::npos);
}

TEST(agent_settings_max_steps_and_budget) {
    std::map<std::string, std::string> settings;
    settings["wp_coder.max_steps"] = "21";
    settings["wp_coder.session_budget"] = "16384";
    HostCallbacks cb;
    cb.settings_get = [&](const std::string& k, const std::string& d) -> std::string {
        auto it = settings.find(k);
        return it != settings.end() ? it->second : d;
    };
    cb.settings_set = [&](const std::string& k, const std::string& v) { settings[k] = v; };
    cb.chat_event = [](const std::string&) {};

    auto& eng = Engine::instance();
    eng.init(cb);  // вызывает load_settings()

    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        ASSERT_EQ(eng.state().max_steps, 21);
        ASSERT_EQ(eng.state().session_budget, (size_t)16384);
    }
}

TEST(agent_settings_defaults_on_missing) {
    std::map<std::string, std::string> settings;  // пусто
    HostCallbacks cb;
    cb.settings_get = [&](const std::string& k, const std::string& d) -> std::string {
        auto it = settings.find(k);
        return it != settings.end() ? it->second : d;
    };
    cb.settings_set = [&](const std::string& k, const std::string& v) { settings[k] = v; };
    cb.chat_event = [](const std::string&) {};

    auto& eng = Engine::instance();
    eng.init(cb);

    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        ASSERT_EQ(eng.state().max_steps, 20);
        ASSERT_EQ(eng.state().session_budget, (size_t)120000);
    }
}

/* ======================================================================
 * И14.7: различение локальной и облачной модели.
 *
 * Хост отдаёт kind в model_current (plugin_manager.cpp:1704), но плагин его
 * не читал: «120K на любую модель» и одинаковое поведение. Проверяется, что
 * load_settings кладёт kind в host_model_kind, а is_cloud_model() его отражает.
 * ====================================================================== */
TEST(host_model_kind_is_read_from_model_current) {
    /* Облачная модель: kind=cloud, окно известно. */
    {
        std::map<std::string, std::string> settings;
        HostCallbacks cb;
        cb.settings_get = [&](const std::string& k, const std::string& d) -> std::string {
            auto it = settings.find(k);
            return it != settings.end() ? it->second : d;
        };
        cb.settings_set = [&](const std::string& k, const std::string& v) { settings[k] = v; };
        cb.chat_event = [](const std::string&) {};
        cb.model_current = []() -> std::string {
            return R"({"ok":1,"kind":"cloud","model_id":"x","context":131072})";
        };
        auto& eng = Engine::instance();
        eng.init(cb);
        {
            std::lock_guard<std::mutex> lk(eng.state().mtx);
            ASSERT_EQ(eng.state().host_model_kind, std::string("cloud"));
            ASSERT_EQ(eng.state().model_limits.context, 131072);
        }
        ASSERT_TRUE(eng.is_cloud_model());
    }

    /* Локальная модель: kind=local → is_cloud_model() == false. */
    {
        std::map<std::string, std::string> settings;
        HostCallbacks cb;
        cb.settings_get = [&](const std::string& k, const std::string& d) -> std::string {
            auto it = settings.find(k);
            return it != settings.end() ? it->second : d;
        };
        cb.settings_set = [&](const std::string& k, const std::string& v) { settings[k] = v; };
        cb.chat_event = [](const std::string&) {};
        cb.model_current = []() -> std::string {
            return R"({"ok":1,"kind":"local","model_id":"local","context":4096})";
        };
        auto& eng = Engine::instance();
        eng.init(cb);
        {
            std::lock_guard<std::mutex> lk(eng.state().mtx);
            ASSERT_EQ(eng.state().host_model_kind, std::string("local"));
        }
        ASSERT_FALSE(eng.is_cloud_model());
    }

    /* Старый хост без kind: поле пусто → считаем ОБЛАЧНОЙ (облачный путь
     * основной; локальный — явный выбор). */
    {
        std::map<std::string, std::string> settings;
        HostCallbacks cb;
        cb.settings_get = [&](const std::string& k, const std::string& d) -> std::string {
            auto it = settings.find(k);
            return it != settings.end() ? it->second : d;
        };
        cb.settings_set = [&](const std::string& k, const std::string& v) { settings[k] = v; };
        cb.chat_event = [](const std::string&) {};
        /* model_current не задан вовсе. */
        auto& eng = Engine::instance();
        eng.init(cb);
        {
            std::lock_guard<std::mutex> lk(eng.state().mtx);
            ASSERT_EQ(eng.state().host_model_kind, std::string("cloud"));
        }
        ASSERT_TRUE(eng.is_cloud_model());
    }
}

/* ======================================================================
 * Смена модели без перезапуска плагина.
 *
 * Раньше model_current читался только в init: пользователь переключал
 * модель в хосте, а плагин продолжал жить со старым окном (наблюдение
 * «у любой модели 128k»). refresh_model_info обязан перечитать каталог на
 * ближайшем ходе и обновить окно, лимит ответа, kind и семейство.
 * ====================================================================== */
TEST(refresh_model_info_picks_up_a_model_switch) {
    std::map<std::string, std::string> settings;
    HostCallbacks cb;
    cb.settings_get = [&](const std::string& k, const std::string& d) -> std::string {
        auto it = settings.find(k);
        return it != settings.end() ? it->second : d;
    };
    cb.settings_set = [&](const std::string& k, const std::string& v) { settings[k] = v; };
    cb.chat_event = [](const std::string&) {};

    std::string current =
        R"({"ok":1,"kind":"local","model_id":"local-a","context":4096})";
    cb.model_current = [&]() -> std::string { return current; };

    auto& eng = Engine::instance();
    eng.init(cb);
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        ASSERT_EQ(eng.state().model_limits.context, 4096LL);
        ASSERT_EQ(eng.state().host_model_id, std::string("local-a"));
    }
    ASSERT_FALSE(eng.is_cloud_model());

    /* Хост переключился на длиннооконную облачную модель. */
    current =
        R"({"ok":1,"found":true,"kind":"cloud","model_id":"big-cloud",)"
        R"("family":"qwen","context":262144,"max_output":32768})";
    eng.refresh_model_info();
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        ASSERT_EQ(eng.state().model_limits.context, 262144LL);
        ASSERT_EQ(eng.state().model_limits.max_output, 32768LL);
        ASSERT_EQ(eng.state().host_model_id, std::string("big-cloud"));
        ASSERT_EQ(eng.state().host_model_family, std::string("qwen"));
        ASSERT_EQ(eng.state().tool_profile, std::string("basic"));
    }
    ASSERT_TRUE(eng.is_cloud_model());
}

/* ======================================================================
 * И14.7: облачный дефолт профиля инструментов — "basic".
 *
 * 55 схем в каждом запросе — шум для сильной модели. Облако без явной
 * настройки получает "basic"; локаль остаётся "extended"; явный выбор
 * человека важнее дефолта.
 * ====================================================================== */
TEST(cloud_defaults_to_basic_tool_profile) {
    std::map<std::string, std::string> settings;  // tool_profile не задан
    HostCallbacks cb;
    cb.settings_get = [&](const std::string& k, const std::string& d) -> std::string {
        auto it = settings.find(k);
        return it != settings.end() ? it->second : d;
    };
    cb.settings_set = [&](const std::string& k, const std::string& v) { settings[k] = v; };
    cb.chat_event = [](const std::string&) {};
    cb.model_current = []() -> std::string {
        return R"({"ok":1,"kind":"cloud","model_id":"x","context":131072})";
    };
    auto& eng = Engine::instance();
    eng.init(cb);
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        ASSERT_EQ(eng.state().tool_profile, std::string("basic"));
        ASSERT_TRUE(eng.state().has_tool_profile_setting == false);
    }
}

TEST(local_keeps_extended_tool_profile) {
    std::map<std::string, std::string> settings;
    HostCallbacks cb;
    cb.settings_get = [&](const std::string& k, const std::string& d) -> std::string {
        auto it = settings.find(k);
        return it != settings.end() ? it->second : d;
    };
    cb.settings_set = [&](const std::string& k, const std::string& v) { settings[k] = v; };
    cb.chat_event = [](const std::string&) {};
    cb.model_current = []() -> std::string {
        return R"({"ok":1,"kind":"local","model_id":"local","context":4096})";
    };
    auto& eng = Engine::instance();
    eng.init(cb);
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        ASSERT_EQ(eng.state().tool_profile, std::string("extended"));
    }
}

TEST(explicit_tool_profile_setting_wins_over_cloud_default) {
    std::map<std::string, std::string> settings;
    settings["wp_coder.tool_profile"] = "extended";  // человек выбрал явно
    HostCallbacks cb;
    cb.settings_get = [&](const std::string& k, const std::string& d) -> std::string {
        auto it = settings.find(k);
        return it != settings.end() ? it->second : d;
    };
    cb.settings_set = [&](const std::string& k, const std::string& v) { settings[k] = v; };
    cb.chat_event = [](const std::string&) {};
    cb.model_current = []() -> std::string {
        return R"({"ok":1,"kind":"cloud","model_id":"x","context":131072})";
    };
    auto& eng = Engine::instance();
    eng.init(cb);
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        ASSERT_EQ(eng.state().tool_profile, std::string("extended"));
        ASSERT_TRUE(eng.state().has_tool_profile_setting);
    }
}

/* И14.7: структурированная история — только при ПОЛОЖИТЕЛЬНОМ подтверждении
 * каталога (tools_known && tools_supported). «Неизвестно» → false. */
TEST(catalog_supports_tools_requires_positive_evidence) {
    /* tools_known=true, tools_supported=true → true. */
    {
        std::map<std::string, std::string> settings;
        HostCallbacks cb;
        cb.settings_get = [&](const std::string& k, const std::string& d) -> std::string {
            auto it = settings.find(k);
            return it != settings.end() ? it->second : d;
        };
        cb.settings_set = [&](const std::string& k, const std::string& v) { settings[k] = v; };
        cb.chat_event = [](const std::string&) {};
        cb.model_current = []() -> std::string {
            return R"({"ok":1,"kind":"cloud","found":true,"tools_known":true,"tools_supported":true})";
        };
        auto& eng = Engine::instance();
        eng.init(cb);
        ASSERT_TRUE(eng.catalog_supports_tools());
    }
    /* tools_known=false (модель вне каталога) → false, даже если native
     * когда-то подтвердится: структурированная история остаётся выключенной. */
    {
        std::map<std::string, std::string> settings;
        HostCallbacks cb;
        cb.settings_get = [&](const std::string& k, const std::string& d) -> std::string {
            auto it = settings.find(k);
            return it != settings.end() ? it->second : d;
        };
        cb.settings_set = [&](const std::string& k, const std::string& v) { settings[k] = v; };
        cb.chat_event = [](const std::string&) {};
        cb.model_current = []() -> std::string {
            return R"({"ok":1,"kind":"cloud","found":true,"tools_known":false,"tools_supported":false})";
        };
        auto& eng = Engine::instance();
        eng.init(cb);
        ASSERT_FALSE(eng.catalog_supports_tools());
    }
    /* Модель не найдена в каталоге вовсе → false. */
    {
        std::map<std::string, std::string> settings;
        HostCallbacks cb;
        cb.settings_get = [&](const std::string& k, const std::string& d) -> std::string {
            auto it = settings.find(k);
            return it != settings.end() ? it->second : d;
        };
        cb.settings_set = [&](const std::string& k, const std::string& v) { settings[k] = v; };
        cb.chat_event = [](const std::string&) {};
        cb.model_current = []() -> std::string {
            return R"({"ok":1,"kind":"cloud","found":false})";
        };
        auto& eng = Engine::instance();
        eng.init(cb);
        ASSERT_FALSE(eng.catalog_supports_tools());
    }
}

/* И14.7: reasoning_content шлём только reasoning-модели. Каталог (reasoning)
 * или семейство deepseek/particle. Неизвестно → false. */
TEST(model_is_reasoning_follows_the_catalog_and_family) {
    /* reasoning=true из каталога. */
    {
        std::map<std::string, std::string> settings;
        HostCallbacks cb;
        cb.settings_get = [&](const std::string& k, const std::string& d) -> std::string {
            auto it = settings.find(k);
            return it != settings.end() ? it->second : d;
        };
        cb.settings_set = [&](const std::string& k, const std::string& v) { settings[k] = v; };
        cb.chat_event = [](const std::string&) {};
        cb.model_current = []() -> std::string {
            return R"({"ok":1,"kind":"cloud","model_id":"x","reasoning":true})";
        };
        auto& eng = Engine::instance();
        eng.init(cb);
        ASSERT_TRUE(eng.model_is_reasoning());
    }
    /* reasoning=false, но семейство deepseek — всё равно reasoning. */
    {
        std::map<std::string, std::string> settings;
        HostCallbacks cb;
        cb.settings_get = [&](const std::string& k, const std::string& d) -> std::string {
            auto it = settings.find(k);
            return it != settings.end() ? it->second : d;
        };
        cb.settings_set = [&](const std::string& k, const std::string& v) { settings[k] = v; };
        cb.chat_event = [](const std::string&) {};
        cb.model_current = []() -> std::string {
            return R"({"ok":1,"kind":"cloud","model_id":"deepseek-x","family":"deepseek","reasoning":false})";
        };
        auto& eng = Engine::instance();
        eng.init(cb);
        ASSERT_TRUE(eng.model_is_reasoning());
    }
    /* Обычная модель без reasoning — false. */
    {
        std::map<std::string, std::string> settings;
        HostCallbacks cb;
        cb.settings_get = [&](const std::string& k, const std::string& d) -> std::string {
            auto it = settings.find(k);
            return it != settings.end() ? it->second : d;
        };
        cb.settings_set = [&](const std::string& k, const std::string& v) { settings[k] = v; };
        cb.chat_event = [](const std::string&) {};
        cb.model_current = []() -> std::string {
            return R"({"ok":1,"kind":"cloud","model_id":"gpt-4o","reasoning":false})";
        };
        auto& eng = Engine::instance();
        eng.init(cb);
        ASSERT_FALSE(eng.model_is_reasoning());
    }
}

/* ======================================================================
 * И13.9: живые места, до которых не доходил ни один тест
 * ====================================================================== */

/* git_diff — единственный инструмент git, обработчик которого не
 * исполнялся: он был в каталоге модели и в счётчиках, но `git_status`
 * проверяли, а `git_diff` — нет. Разница между ними не косметическая:
 * у diff свой разбор вывода ( hunks, файлы) и свой фильтр, то есть своя
 * логика, которая может сломаться, не тронув ни одну соседнюю проверку.
 *
 * Материал — НАСТОЯЩИЙ репозиторий с одним закоммиченным и одним
 * изменённым файлом: выдуманный вывод git проверял бы автора теста. */
TEST(git_diff_показывает_изменения_а_не_только_считает_файлы) {
    fs::path tmp = make_tmp_project();
    std::string out;
    int rc = -1;
    shell::run_capture_status("git -C " + tmp.string() + " init", out, rc, 30);
    shell::run_capture_status("git -C " + tmp.string() + " config user.email t@e.com", out, rc, 10);
    shell::run_capture_status("git -C " + tmp.string() + " config user.name t", out, rc, 10);
    {
        std::ofstream f(tmp / "file.txt");
        f << "строка до\n";
    }
    shell::run_capture_status(
        "git -C " + tmp.string() + " add file.txt", out, rc, 10);
    shell::run_capture_status(
        "git -C " + tmp.string() + " commit -m основа", out, rc, 30);
    {
        std::ofstream f(tmp / "file.txt");
        f << "строка после\n";
    }
    init_tools_for_phase3(tmp);

    ToolArgs a;
    const std::string diff = ToolsRegistry::instance().run("git_diff", a);
    if (diff.find("строка после") == std::string::npos) {
        std::cerr << "  git_diff не показал правку: " << diff.substr(0, 300)
                  << std::endl;
    }
    ASSERT_TRUE(diff.find("file.txt") != std::string::npos);
    ASSERT_TRUE(diff.find("строка после") != std::string::npos);
    /* И снятая строка видна: diff без «-» был бы пересказом файла, а не
     * изменением. */
    ASSERT_TRUE(diff.find("строка до") != std::string::npos);
    ASSERT_TRUE(diff.find("-строка до") != std::string::npos);
    ASSERT_TRUE(diff.find("+строка после") != std::string::npos);

    std::error_code ec;
    fs::remove_all(tmp, ec);
}

/* Каталог профилей приходит из двух мест: настройка человека, а если она
 * пуста — каталог, который плагин поставил себе сам при загрузке
 * (src/plugin_main.cpp:214). Второй источник жил в src/, то есть ни один
 * тест его не ставил, а выбор между источниками — И9.7 — проверялся только
 * для явной настройки.
 *
 * Проверяется правило выбора, а не «поле записалось»: пустая настройка
 * означает «взять каталог плагина», непустая — «взять настройку». Порядок
 * здесь и есть контракт. */
TEST(каталог_профилей_берётся_из_плагина_когда_настройка_пуста) {
    /* Правила разрешений — в синглтоне, а init() их перечитывает: без
     * сброса по входу и выходу проверка оставила бы чужие правила следующей. */
    engine().permissions().reset();
    const fs::path bundled = make_tmp_project() / "bundled";
    fs::create_directories(bundled);
    const fs::path own = make_tmp_project() / "own";
    fs::create_directories(own);

    HostCallbacks cb;
    cb.llm_is_connected = []() { return false; };
    cb.chat_event = [](const std::string&) {};
    cb.settings_get = [&](const std::string& key, const std::string& def) {
        if (key == "wp_coder.profiles_dir") return std::string("") + own.string();
        return def;
    };
    engine().init(cb);
    engine().set_profiles_bundled_dir(bundled.string());
    {
        std::lock_guard<std::mutex> lk(engine_state().mtx);
        engine_state().profiles_dir = bundled.string();
    }
    /* Каталог из настройки — приоритет: человек указал свой, и подмена его
     * каталогом плагина тихо вернула бы чужие профили. */
    engine().load_settings();
    ASSERT_EQ(engine_state().profiles_dir, own.string());

    /* Пустая настройка — каталог плагина (тот же приём, что у навыков). */
    cb.settings_get = [](const std::string&, const std::string& def) { return def; };
    engine().init(cb);
    engine().set_profiles_bundled_dir(bundled.string());
    engine().load_settings();
    ASSERT_EQ(engine_state().profiles_dir, bundled.string());

    engine().permissions().reset();
    {
        std::lock_guard<std::mutex> lk(engine_state().mtx);
        engine_state().profiles_bundled_dir.clear();
        engine_state().profiles_dir.clear();
    }
    std::error_code ec;
    fs::remove_all(own.parent_path(), ec);
    fs::remove_all(bundled.parent_path(), ec);
}

/* --- И14: финальный ответ не режется при пересылке в чат ---
 *
 * Наблюдение (ses_000000000166): Engine::push_event резал ЛЮБУЮ строку
 * до 300 байт, включая AgentEvent::Assistant. Отчёт ~1300 байт приходил
 * в чат огрызком ~150 символов с «…», полный текст был только в файле
 * сессии — «агент не вывел финальный отчёт». */

TEST(push_event_delivers_the_final_answer_untruncated) {
    HostCallbacks cb;
    cb.llm_is_connected = []() { return false; };
    std::string delivered;
    cb.chat_event = [&delivered](const std::string& e) { delivered = e; };
    engine().init(cb);

    /* Отчёт больше 300 байт (кириллица — 2 байта на букву). */
    const std::string report =
        "Разработан калькулятор. " + std::string(400, 'ж');
    ASSERT_TRUE(report.size() > 300);
    engine().push_event(AgentEvent::Assistant, report);

    /* Дошло целиком: без обреза и без «…». */
    ASSERT_EQ(delivered, report);
}

TEST(push_event_marks_progress_tool_and_error_for_the_chat) {
    /* Хост по этим меткам выбирает роль сообщения: прогресс, инструмент,
     * ошибка. Без них всё ложилось как assistant, и в чате нельзя было
     * отличить ответ от статуса. */
    HostCallbacks cb;
    cb.llm_is_connected = []() { return false; };
    std::string delivered;
    cb.chat_event = [&delivered](const std::string& e) { delivered = e; };
    engine().init(cb);

    engine().push_event(AgentEvent::Status, "шаг 1");
    ASSERT_EQ(delivered, std::string("\x01шаг 1"));

    engine().push_event(AgentEvent::Error, "сбой");
    ASSERT_EQ(delivered, std::string("\x03сбой"));

    engine().push_event(AgentEvent::Tool, "read_file -> ok");
    ASSERT_TRUE(delivered.size() > 2);
    ASSERT_EQ(delivered[0], '\x02');
    ASSERT_TRUE(delivered.find("```text\n") != std::string::npos);

    engine().push_event(AgentEvent::Assistant, "итог");
    ASSERT_EQ(delivered, std::string("итог"));
}

TEST(push_event_still_trims_service_lines) {
    HostCallbacks cb;
    cb.llm_is_connected = []() { return false; };
    std::string delivered;
    cb.chat_event = [&delivered](const std::string& e) { delivered = e; };
    engine().init(cb);

    engine().push_event(AgentEvent::Status, std::string(400, 's'));
    /* Служебная строка по-прежнему обрезана: 300 байт + «…» (3 байта). */
    ASSERT_EQ(delivered.size(), (size_t)303);
    ASSERT_EQ(delivered.substr(delivered.size() - 3), std::string("\xE2\x80\xA6"));
}

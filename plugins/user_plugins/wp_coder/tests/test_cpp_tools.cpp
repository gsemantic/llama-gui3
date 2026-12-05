/*
 * test_cpp_tools.cpp — безопасность и регистрация C++-инструментов.
 *
 * Тестируем ветки, не запускающие реальные команды: обязательные
 * аргументы по схеме и наличие инструментов в реестре. Сами команды
 * (cmake/ctest/cppcheck) выполняются только интеграционно, вручную.
 */

#include "test_framework.h"
#include "test_support.h"
#include "../core/json.h"
#include "../core/tools_registry.h"
#include "../core/engine.h"
#include "../modules/cpp/cpp_tools.h"

using namespace coder;

static void init_engine_and_cpp() {
    HostCallbacks cb;
    cb.llm_chat = [](const std::string&, const std::vector<ModelMessage>&, LlmReply&) { return false; };
    cb.llm_complete = [](const std::string&, const std::string&, std::string&) { return false; };
    cb.llm_is_connected = []() { return false; };
    cb.chat_event = [](const std::string&) {};
    Engine::instance().init(cb);
    test_support::approve_all_permissions();
    cpp::register_cpp_tools();
}

TEST(cpp_tools_registered) {
    init_engine_and_cpp();
    auto& reg = ToolsRegistry::instance();
    ASSERT_TRUE(reg.has("cmake_configure"));
    ASSERT_TRUE(reg.has("cmake_build"));
    ASSERT_TRUE(reg.has("ctest_run"));
    ASSERT_TRUE(reg.has("cpp_lint"));
    ASSERT_TRUE(reg.has("clang_format"));
    ASSERT_TRUE(reg.has("sanitizer_run"));
}

TEST(cpp_lint_requires_path) {
    init_engine_and_cpp();
    /* path обязателен по схеме — пустой вызов отсекается валидацией. */
    ToolArgs a;  // path пуст
    std::string r = ToolsRegistry::instance().run("cpp_lint", a);
    ASSERT_TRUE(r.find("invalid arguments") != std::string::npos);
    ASSERT_TRUE(r.find("path") != std::string::npos);
}

TEST(clang_format_requires_path) {
    init_engine_and_cpp();
    ToolArgs a;
    std::string r = ToolsRegistry::instance().run("clang_format", a);
    ASSERT_TRUE(r.find("invalid arguments") != std::string::npos);
    ASSERT_TRUE(r.find("path") != std::string::npos);
}

TEST(sanitizer_run_requires_path) {
    init_engine_and_cpp();
    ToolArgs a;
    std::string r = ToolsRegistry::instance().run("sanitizer_run", a);
    ASSERT_TRUE(r.find("invalid arguments") != std::string::npos);
    ASSERT_TRUE(r.find("path") != std::string::npos);
}

TEST(cmake_configure_has_no_required_args) {
    init_engine_and_cpp();
    /* Ни path, ни query не обязательны: пустой вызов = разумный дефолт
     * (корень проекта, build/). Смотрим СХЕМУ, а не запускаем cmake:
     * тест не должен реально конфигурировать проект. */
    /* Вектор defs() — ВРЕМЕННЫЙ: указатель на его элемент умирал бы в
     * конце цикла, и разыменование ниже читало бы освобождённую память
     * (висячий указатель — ровно тот класс дефекта, на котором стоит
     * половина разбора в AGENT_PARITY_PLAN). Поэтому копия, а не указатель. */
    ToolDef found;
    bool have = false;
    for (const ToolDef& d : ToolsRegistry::instance().defs()) {
        if (d.name == "cmake_configure") { found = d; have = true; break; }
    }
    ASSERT_TRUE(have);
    /* Массив required либо отсутствует, либо пуст — ни одного обязательного
     * параметра. */
    if (found.parameters.has("required")) {
        ASSERT_EQ(found.parameters.get("required").size(), (size_t)0);
    }
}
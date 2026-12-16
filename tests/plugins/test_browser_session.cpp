// test_browser_session.cpp — интерактивный браузер (CDP over pipe) без сети.
//
// Поднимает настоящий headless Chromium на локальном HTML-файле и проверяет
// клик, ввод, eval, консоль и исключения JS. Если Chromium не установлен,
// тест помечается SKIP (код 77).
#include "plugins/plugin_browser.h"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>

using json = nlohmann::json;
using llama_gui::plugin::BrowserSession;

static int g_failed = 0;
static int g_total = 0;

static void check(bool cond, const std::string& what) {
    ++g_total;
    if (!cond) {
        ++g_failed;
        std::cerr << "FAIL: " << what << "\n";
    }
}

int main() {
    const std::string page = "/tmp/tim_browser_test.html";
    {
        std::ofstream f(page);
        f << "<!doctype html><html><head><title>Browser Test</title></head>"
             "<body><button id='b' onclick=\"window.clicked="
             "(window.clicked||0)+1\">go</button>"
             "<input id='i'><script>console.log('hello-console');"
             "setTimeout(() => { throw new Error('boom'); }, 0);</script>"
             "</body></html>";
    }

    BrowserSession s;
    std::string error;
    if (!s.open("", "", &error)) {
        std::cerr << "SKIP: cannot start chromium: " << error << "\n";
        return 77;
    }

    const json script = json::array({
        {{"action", "goto"}, {"url", "file://" + page}},
        {{"action", "wait_load"}},
        {{"action", "wait_for"}, {"selector", "#b"}, {"timeout_ms", 5000}},
        {{"action", "click"}, {"selector", "#b"}},
        {{"action", "eval"}, {"expr", "window.clicked"}},
        {{"action", "fill"}, {"selector", "#i"}, {"value", "abc"}},
        {{"action", "eval"}, {"expr", "document.getElementById('i').value"}},
        {{"action", "eval"}, {"expr", "document.title"}},
        {{"action", "cookie"}, {"name", "tim_test"}, {"value", "1"},
         {"url", "https://example.com"}},
    });
    const std::string raw = s.run(script.dump(), 30000);
    s.close();

    json out = json::parse(raw, nullptr, false);
    check(!out.is_discarded() && out.value("ok", false),
          "browser script succeeds");
    if (!out.is_discarded() && out.contains("results")) {
        const auto& results = out["results"];
        check(results.size() == 9, "all actions produced results");
        if (results.size() == 9) {
            check(results[4].value("value", json()) == 1, "click ran the handler");
            check(results[6].value("value", json()) == "abc", "fill set the value");
            check(results[7].value("value", json()) == "Browser Test",
                  "eval read document.title");
            check(results[8].value("ok", false), "cookie action succeeded");
        }
    }
    bool console_ok = false;
    bool exception_ok = false;
    if (!out.is_discarded()) {
        for (const auto& c : out.value("console", json::array())) {
            if (c.value("text", "").find("hello-console") != std::string::npos)
                console_ok = true;
        }
        for (const auto& e : out.value("exceptions", json::array())) {
            if (e.value("text", "").find("boom") != std::string::npos)
                exception_ok = true;
        }
    }
    check(console_ok, "browser console captured");
    check(exception_ok, "JS exception captured");

    std::cout << (g_failed == 0 ? "PASS" : "FAIL") << ": "
              << (g_total - g_failed) << "/" << g_total << " checks passed\n";
    return g_failed == 0 ? 0 : 1;
}

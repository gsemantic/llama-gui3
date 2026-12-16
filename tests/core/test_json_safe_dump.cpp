// test_json_safe_dump.cpp — сериализация JSON с невалидным UTF-8.
//
// dump() по умолчанию бросает type_error.316, и это исключение через C-ABI
// плагина роняет приложение (наблюдалось на web_render страницы в битой
// кодировке). dump_json_safe обязан заменять плохие байты на U+FFFD.
#include "plugins/plugin_json_util.h"

#include <iostream>
#include <string>

int main() {
    int failed = 0;
    auto check = [&](bool ok, const char* what) {
        if (!ok) {
            ++failed;
            std::cerr << "FAIL: " << what << "\n";
        }
    };

    nlohmann::json j = {{"text", std::string("ok\xff\xfe tail", 9)}};
    std::string out;
    bool threw = false;
    try {
        out = llama_gui::plugin::dump_json_safe(j);
    } catch (...) {
        threw = true;
    }
    check(!threw, "invalid utf8 does not throw");
    check(out.find("\xEF\xBF\xBD") != std::string::npos,
          "invalid bytes are replaced with U+FFFD");
    check(out.find('\xff') == std::string::npos &&
              out.find('\xfe') == std::string::npos,
          "no raw invalid bytes in the output");
    check(out.find("tail") != std::string::npos, "valid tail is kept");

    nlohmann::json good = {{"s", "привет"}};
    check(llama_gui::plugin::dump_json_safe(good).find("привет") !=
              std::string::npos,
          "valid utf8 is preserved");

    std::cout << (failed == 0 ? "PASS" : "FAIL") << "\n";
    return failed == 0 ? 0 : 1;
}

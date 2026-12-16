// plugin_browser.h — интерактивная сессия headless Chromium для плагинов.
//
// Реализация говорит с браузером по DevTools Protocol через
// --remote-debugging-pipe (fd 3/4), без WebSocket и внешних зависимостей.
// Хост отдаёт её плагинам через LlamaHostApi::browser_open/run/close.
#pragma once

#include <memory>
#include <string>

namespace llama_gui {
namespace plugin {

class BrowserSession {
public:
    BrowserSession();
    ~BrowserSession();

    BrowserSession(const BrowserSession&) = delete;
    BrowserSession& operator=(const BrowserSession&) = delete;

    // Запускает Chromium (url может быть пустым). false + error при отказе.
    bool open(const std::string& url, const std::string& opts_json,
              std::string* error);

    // Выполняет JSON-массив действий и возвращает JSON-ответ (см. plugin_api.h).
    std::string run(const std::string& script_json, int timeout_ms);

    // Завершает браузер. Повторный вызов безопасен.
    void close();

    bool alive() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace plugin
}  // namespace llama_gui

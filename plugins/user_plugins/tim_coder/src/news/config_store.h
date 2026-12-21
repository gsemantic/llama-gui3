#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "config.h"

namespace news_rewriter {

// Единое потокобезопасное хранилище конфигурации плагина.
//
// Один экземпляр используют все три входа:
//   - UI-формы (полная замена через set при «Сохранить»);
//   - агент в чате (частичные правки через patch из инструментов
//     settings_set/sources);
//   - worker (снапшот через get).
//
// Любая запись проходит через config_from_json, поэтому значения
// нормализуются одинаково, независимо от того, кто их ввёл.
class ConfigStore {
public:
    // Куда сохранять после изменения (профиль плагина). Вызывается ВНЕ
    // внутреннего mutex, чтобы колбэк мог свободно звать worker/host.
    using PersistFn = std::function<void(const Config&)>;

    ConfigStore() = default;
    explicit ConfigStore(PersistFn persist) : persist_(std::move(persist)) {}

    void set_persist(PersistFn fn);

    Config get() const;
    void set(const Config& cfg);

    // Частичное обновление: partial — JSON-объект той же формы, что
    // config_to_json (например {"rewrite":{"language":"en"}}). Вложенные
    // объекты сливаются рекурсивно, массивы и скаляры заменяются целиком.
    // changed (если задан) получает имена изменённых top-level ключей.
    // false — partial не объект.
    bool patch(const Json& partial, std::string* error = nullptr,
               std::vector<std::string>* changed = nullptr);

    Json as_json() const;

    // Счётчик изменений: UI сравнивает его со своим и предлагает обновить
    // форму, если конфиг поменял кто-то другой (агент, другой профиль).
    std::uint64_t generation() const;

private:
    mutable std::mutex mtx_;
    Config cfg_ = default_config();
    PersistFn persist_;
    std::uint64_t generation_ = 0;
};

// Рекурсивное слияние JSON-объектов: значения patch перекрывают base,
// вложенные объекты сливаются, массивы и скаляры заменяются целиком.
Json json_deep_merge(const Json& base, const Json& patch);

} // namespace news_rewriter

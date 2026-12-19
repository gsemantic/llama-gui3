#pragma once

#include <string>
#include <cstdint>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

namespace llama_gui {
namespace core {

/**
 * @brief Извлечь хост из URL (scheme://host[:port]/path,UserInfo,IPv6 в скобках)
 */
inline std::string url_host(const std::string& url) {
    std::string rest = url;
    size_t p = rest.find("://");
    if (p != std::string::npos) rest = rest.substr(p + 3);
    size_t end = rest.find_first_of("/?#");
    if (end != std::string::npos) rest = rest.substr(0, end);
    size_t at = rest.rfind('@');
    if (at != std::string::npos) rest = rest.substr(at + 1);
    if (!rest.empty() && rest.front() == '[') {
        size_t rb = rest.find(']');
        return rb == std::string::npos ? rest.substr(1) : rest.substr(1, rb - 1);
    }
    size_t colon = rest.rfind(':');
    if (colon != std::string::npos) rest = rest.substr(0, colon);
    return rest;
}

/**
 * @brief База API из введённого URL.
 *
 * Пользователи вставляют и полный chat-endpoint (`.../v1/chat/completions`),
 * и базу (`.../v1`). Хвост chat/completions к базе не относится: с ним
 * `<endpoint>/models` даёт `.../chat/completions/models` и 404. Функция
 * снимает завершающие `/` и этот хвост, не трогая регистр и хост.
 */
inline std::string normalize_api_base_url(const std::string& url) {
    std::string s = url;
    const char* const ws = " \t\r\n";
    const std::size_t begin = s.find_first_not_of(ws);
    if (begin == std::string::npos) return {};
    const std::size_t end = s.find_last_not_of(ws);
    s = s.substr(begin, end - begin + 1);

    for (;;) {
        while (!s.empty() && s.back() == '/') s.pop_back();
        static const char* const kSuffixes[] = {
            "/chat/completions", "/chat/completion", "/completions"};
        bool stripped = false;
        for (const char* suffix : kSuffixes) {
            const std::size_t n = std::strlen(suffix);
            if (s.size() >= n && s.compare(s.size() - n, n, suffix) == 0) {
                s.erase(s.size() - n);
                stripped = true;
                break;
            }
        }
        if (!stripped) break;
    }
    return s;
}

/**
 * @brief true для endpoint'ов Cloudflare Workers AI (api.cloudflare.com).
 */
inline bool is_cloudflare_ai_url(const std::string& url) {
    std::string host = url_host(url);
    for (auto& c : host) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return host == "api.cloudflare.com";
}

/**
 * @brief ID аккаунта из пути Cloudflare `/accounts/<id>/...`.
 */
inline std::string cloudflare_account_id(const std::string& url) {
    static const char* const kMarker = "/accounts/";
    const std::size_t pos = url.find(kMarker);
    if (pos == std::string::npos) return {};
    const std::size_t begin = pos + std::strlen(kMarker);
    const std::size_t end = url.find_first_of("/?#", begin);
    return url.substr(begin, end == std::string::npos ? std::string::npos
                                                     : end - begin);
}

/**
 * @brief Origin Cloudflare (`https://api.cloudflare.com`) или пустая строка.
 */
inline std::string cloudflare_origin(const std::string& url) {
    const std::size_t scheme = url.find("://");
    if (scheme == std::string::npos) return {};
    const std::size_t host_end = url.find('/', scheme + 3);
    return host_end == std::string::npos ? url : url.substr(0, host_end);
}

/**
 * @brief OpenAI-совместимая база Cloudflare Workers AI.
 *
 * Инференс у Cloudflare живёт только под `/ai/v1`:
 * `.../ai/v1/chat/completions`. Пользователи вставляют и нативный
 * `/ai/run/@cf/...`, и `/ai/v1`, и просто `/ai`; всё это сводится к одной базе.
 * Не-Cloudflare URL возвращается без изменений.
 */
inline std::string cloudflare_api_base(const std::string& url) {
    if (!is_cloudflare_ai_url(url)) return url;
    const std::string account = cloudflare_account_id(url);
    const std::string origin = cloudflare_origin(url);
    if (account.empty() || origin.empty()) return url;
    return origin + "/client/v4/accounts/" + account + "/ai/v1";
}

/**
 * @brief Каталог моделей Cloudflare.
 *
 * `GET /ai/v1/models` у Cloudflare отсутствует (405): каталог отдаёт
 * `/ai/models/search`. Нативный ответ содержит `result[].name` (id модели),
 * `task.name` (Text Generation, Text-to-Image, ...) и `properties`
 * (context_window) — по task загрузчик отличает image-модели от чатовых.
 */
inline std::string cloudflare_models_url(const std::string& url,
                                         int per_page = 100,
                                         int page = 1) {
    if (!is_cloudflare_ai_url(url)) return url;
    const std::string account = cloudflare_account_id(url);
    const std::string origin = cloudflare_origin(url);
    if (account.empty() || origin.empty()) return url;
    return origin + "/client/v4/accounts/" + account +
           "/ai/models/search?per_page=" + std::to_string(per_page) +
           "&page=" + std::to_string(page);
}

/**
 * @brief URL нативного inference Cloudflare для конкретной модели.
 *
 * Нужен там, где OpenAI-совместимого аналога нет (например, генерация
 * изображений): `.../ai/run/<model>`.
 */
inline std::string cloudflare_run_url(const std::string& url,
                                      const std::string& model) {
    if (!is_cloudflare_ai_url(url) || model.empty()) return url;
    const std::string account = cloudflare_account_id(url);
    const std::string origin = cloudflare_origin(url);
    if (account.empty() || origin.empty()) return url;
    std::string name = model;
    while (!name.empty() && name.front() == '/') name.erase(0, 1);
    return origin + "/client/v4/accounts/" + account + "/ai/run/" + name;
}

/**
 * @brief Каноническая база API провайдера для хранения в профиле.
 *
 * Снимает хвост chat/completions и приводит Cloudflare к /ai/v1.
 */
inline std::string normalize_provider_endpoint(const std::string& url) {
    return cloudflare_api_base(normalize_api_base_url(url));
}

/**
 * @brief true если URL указывает на локальный (loopback) адрес.
 *
 * Используется для обхода SOCKS/Tor-прокси: Tor не может (и не должен)
 * ходить в localhost — запросы к локальному прокси-серверу (например,
 * gpt2giga на http://localhost:8090) должны идти напрямую.
 */
inline bool url_is_loopback(const std::string& url) {
    std::string host = url_host(url);
    for (auto& c : host) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (host == "localhost" || host == "::1" || host == "0.0.0.0" ||
        host.rfind("127.", 0) == 0 || host.rfind("::ffff:127.", 0) == 0) {
        return true;
    }
    return false;
}

/**
 * @brief Проверка, свободен ли TCP-порт (bind-тест)
 * @param port Порт для проверки
 * @param host Хост привязки (адрес или имя; для "localhost"/имён используется INADDR_ANY)
 * @return true если порт уже занят
 */
inline bool is_port_in_use(int port, const std::string& host) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    }
    int rc = bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    int saved_errno = errno;
    close(fd);
    if (rc == 0) {
        return false; // порт свободен
    }
    return (saved_errno == EADDRINUSE);
}

/**
 * @brief Найти первый свободный порт, начиная с base
 * @param base Начальный порт
 * @param host Хост привязки
 * @return Свободный порт или -1, если не найден в диапазоне base..base+99
 */
inline int find_free_port(int base, const std::string& host) {
    for (int port = base; port < base + 100; ++port) {
        if (!is_port_in_use(port, host)) {
            return port;
        }
    }
    return -1;
}

} // namespace core
} // namespace llama_gui

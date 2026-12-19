#include "../../include/core/openrouter_http_client.h"
#include "../../include/core/logger.h"
#include "../../include/core/net_utils.h"
#include <chrono>
#include <cstring>
#include <iostream>

namespace llama_gui {
namespace core {

namespace {

std::string utf8_log_prefix(const std::string& value, size_t limit) {
    if (value.size() <= limit) return value;
    size_t end = limit;
    while (end > 0 &&
           (static_cast<unsigned char>(value[end]) & 0xC0) == 0x80)
        --end;
    return value.substr(0, end);
}

/* Монотонные миллисекунды для watchdog'а данных. */
long long steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}

OpenRouterHttpClient::~OpenRouterHttpClient() {
}

void OpenRouterHttpClient::set_base_url(const std::string& url) {
    base_url_ = url;

    auto is_space = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r';
    };
    auto rtrim = [&]() {
        while (!base_url_.empty() && is_space(base_url_.back())) {
            base_url_.pop_back();
        }
    };
    auto strip_trailing = [&]() {
        // Пользователи часто вставляют в настройках полный URL endpoint'а,
        // например ".../v1/chat/completions." — с завершающей точкой из
        // скопированного текста. build_url() добавляет endpoint ещё раз,
        // поэтому такой base_url давал ".../chat/completions./chat/completions"
        // и 404. Здесь оставляем только базовый префикс.
        for (;;) {
            rtrim();
            bool changed = false;
            if (!base_url_.empty() && base_url_.back() == '/') {
                base_url_.pop_back();
                changed = true;
            }
            if (!base_url_.empty() && base_url_.back() == '.') {
                base_url_.pop_back();
                changed = true;
            }
            static const char* const kSuffixes[] = {
                "/chat/completions", "/chat/completion", "/completions"};
            if (!changed) {
                for (const char* suffix : kSuffixes) {
                    const size_t n = std::strlen(suffix);
                    if (base_url_.size() >= n &&
                        base_url_.compare(base_url_.size() - n, n, suffix) == 0) {
                        base_url_.erase(base_url_.size() - n);
                        changed = true;
                        break;
                    }
                }
            }
            if (!changed) break;
        }
    };
    strip_trailing();

    /* Cloudflare: единственная OpenAI-совместимая база — /ai/v1, даже если
     * в настройках сохранён нативный /ai/run/@cf/.... */
    base_url_ = cloudflare_api_base(base_url_);

    if (base_url_.empty()) {
        base_url_ = "https://openrouter.ai/api/v1";
    }
}

void OpenRouterHttpClient::set_api_key(const std::string& api_key) {
    api_key_ = api_key;
}

void OpenRouterHttpClient::set_timeout(int timeout_ms) {
    timeout_ms_ = timeout_ms;
}

void OpenRouterHttpClient::set_proxy(const std::string& proxy_url) {
    proxy_ = proxy_url;
}

std::string OpenRouterHttpClient::build_url(const std::string& endpoint) {
    return base_url_ + "/" + endpoint;
}

std::vector<std::string> OpenRouterHttpClient::get_request_headers() const {
    std::vector<std::string> headers;

    headers.push_back("Content-Type: application/json");

    if (!api_key_.empty()) {
        headers.push_back("Authorization: Bearer " + api_key_);
    }

    headers.push_back("HTTP-Referer: https://github.com/llama-gui");
    headers.push_back("X-Title: llama-gui");

    return headers;
}

size_t OpenRouterHttpClient::write_callback(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t total_size = size * nmemb;
    std::string* response = static_cast<std::string*>(userp);
    response->append(static_cast<char*>(contents), total_size);
    return total_size;
}

size_t OpenRouterHttpClient::stream_write_callback(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t total_size = size * nmemb;
    auto* ctx = static_cast<StreamContext*>(userp);

    // Прерывание по требованию пользователя: возвращаем значение,
    // отличное от total_size, чтобы остановить передачу и генерацию на сервере.
    if (ctx->aborted && ctx->aborted->load()) {
        return 0;
    }

    ctx->buffer.append(static_cast<char*>(contents), total_size);

    // Обрабатываем завершённые SSE-строки
    while (true) {
        size_t pos = ctx->buffer.find('\n');
        if (pos == std::string::npos) break;

        std::string line = ctx->buffer.substr(0, pos);
        ctx->buffer.erase(0, pos + 1);

        // Убираем \r
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }

        // Пропускаем пустые строки и не-data строки (комментарии ": ..." и т.п.)
        if (line.empty()) continue;
        if (line.find("data: ") != 0) continue;
        ctx->last_data_ms = steady_ms();

        std::string data = line.substr(6);
        if (data == "[DONE]") {
            ctx->done = true;
            return 0;  // Останавливаем передачу, curl вернёт CURLE_WRITE_ERROR
        }

        ctx->callback(data, false, false, false);
    }

    return total_size;
}

int OpenRouterHttpClient::xferinfo_callback(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* ctx = static_cast<StreamContext*>(clientp);
    // Возврат ненулевого значения немедленно прерывает transfer (connect/ожидание/данные).
    if (ctx && ctx->aborted && ctx->aborted->load()) {
        return 1;
    }
    /* Keep-alive-строки (": ping") не считаются данными: если data:-чанков
     * нет дольше data_idle_ms, обрываем попытку, чтобы
     * complete_streaming_async сделал повтор/фолбэк, а не ждал до
     * таймаута плагина. */
    if (ctx && ctx->data_idle_ms > 0 && ctx->last_data_ms > 0 &&
        steady_ms() - ctx->last_data_ms > ctx->data_idle_ms) {
        return 1;
    }
    return 0;
}

bool OpenRouterHttpClient::make_streaming_request(const std::string& endpoint, const std::string& body, const StreamCallback& callback, int connect_timeout_ms, int idle_timeout_s) {
    if (!callback) return false;

    aborted_.store(false);

    std::string url = build_url(endpoint);

    CURL* curl = curl_easy_init();
    if (!curl) {
        LOG_ERROR("OpenRouter: Не удалось инициализировать CURL");
        callback("", true, true, false);
        return false;
    }

    struct curl_slist* headers = nullptr;
    auto header_list = get_request_headers();
    for (const auto& h : header_list) {
        headers = curl_slist_append(headers, h.c_str());
    }

    StreamContext ctx;
    ctx.callback = callback;
    ctx.aborted = &aborted_;
    ctx.data_idle_ms = idle_timeout_s > 0 ? static_cast<long long>(idle_timeout_s) * 1000 : 0;
    ctx.last_data_ms = steady_ms();

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    // Стриминг: без общего таймаута - соединение живёт до [DONE] или закрытия сервером
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, connect_timeout_ms);
    /* Контроль тишины: LOW_SPEED считается пойманным, когда скорость ниже
     * LIMIT (1 Б/с) в течение TIME (idle_timeout_s) секунд. Общий
     * CURLOPT_TIMEOUT для SSE невозможен (длинный ответ — норма), а попытка
     * без него, которую сервер принял и молчит, оборвалась бы только вместе
     * с вызывающим, чей собственный таймаут больше всей цепочки попыток. */
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME,
                     idle_timeout_s > 0 ? static_cast<long>(idle_timeout_s) : 0L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);

    // Progress-callback позволяет прервать запрос ДО начала передачи данных
    // (во время установки соединения, DNS, TLS), а не только при приёме чанков.
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xferinfo_callback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, stream_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);

    // SOCKS5-прокси (Tor и т.п.); локальные endpoints — всегда напрямую
    if (!proxy_.empty() && !url_is_loopback(url)) {
        curl_easy_setopt(curl, CURLOPT_PROXY, proxy_.c_str());
        curl_easy_setopt(curl, CURLOPT_PROXYTYPE, CURLPROXY_SOCKS5_HOSTNAME);
    }

    std::cout << "[CloudClient] POST " << url << " (streaming)" << std::endl;

    CURLcode res = curl_easy_perform(curl);

    long response_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
    last_http_code_ = response_code;

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (ctx.done) {
        // Нормальное завершение после маркера [DONE]
        callback("", false, true, false);
        return true;
    }

    if (res != CURLE_OK && res != CURLE_WRITE_ERROR) {
        std::string error_msg = curl_easy_strerror(res);
        LOG_ERROR("CloudClient: Streaming request error: " + error_msg);
        std::cerr << "[CloudClient] CURL Error: " << error_msg << std::endl;
        std::cerr << "[CloudClient] URL: " << url << std::endl;
        // Транспортные ошибки (таймаут, нет соединения, DNS, сброс) транзиентные - ретраим
        callback("", true, true, true);
        return false;
    }

    if (response_code != 200) {
        // Не-SSE тело ошибки (JSON от API) накопилось в buffer
        std::cerr << "[CloudClient] HTTP Error: " << response_code << std::endl;
        std::cerr << "[CloudClient] Response: " << utf8_log_prefix(ctx.buffer, 500) << std::endl;

        static const auto is_retryable_http_code = [](long code) {
            return code == 408 || code == 429 ||
                   code == 500 || code == 502 || code == 503 || code == 504;
        };

        callback(ctx.buffer, true, true, is_retryable_http_code(response_code));
        return false;
    }

    // Нормальное завершение без [DONE] (сервер закрыл соединение)
    callback("", false, true, false);
    return true;
}

std::string OpenRouterHttpClient::make_request(const std::string& endpoint, const std::string& body) {
    std::string response;
    std::string url = build_url(endpoint);

    CURL* curl = curl_easy_init();
    if (!curl) {
        LOG_ERROR("OpenRouter: Не удалось инициализировать CURL");
        return "";
    }

    struct curl_slist* headers = nullptr;
    auto header_list = get_request_headers();
    for (const auto& h : header_list) {
        headers = curl_slist_append(headers, h.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms_);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);

    // SOCKS5-прокси (Tor и т.п.); локальные endpoints — всегда напрямую
    if (!proxy_.empty() && !url_is_loopback(url)) {
        curl_easy_setopt(curl, CURLOPT_PROXY, proxy_.c_str());
        curl_easy_setopt(curl, CURLOPT_PROXYTYPE, CURLPROXY_SOCKS5_HOSTNAME);
    }

    if (!body.empty()) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());

        std::cout << "[CloudClient] POST " << url << std::endl;
        std::cout << "[CloudClient] Request body: " << utf8_log_prefix(body, 200) << "..." << std::endl;
    }

    CURLcode res = curl_easy_perform(curl);

    long response_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
    last_http_code_ = response_code;

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        std::string error_msg = curl_easy_strerror(res);
        LOG_ERROR("CloudClient: Request error: " + error_msg);
        std::cerr << "[CloudClient] CURL Error: " << error_msg << std::endl;
        std::cerr << "[CloudClient] URL: " << url << std::endl;
        std::cerr << "[CloudClient] Response size: " << response.size() << " bytes" << std::endl;
        return "";
    }

    if (response_code != 200) {
        std::cerr << "[CloudClient] HTTP Error: " << response_code << std::endl;
        std::cerr << "[CloudClient] Response: " << utf8_log_prefix(response, 500) << std::endl;
    }

    std::cout << "[CloudClient] Response size: " << response.size() << " bytes, HTTP " << response_code << std::endl;
    return response;
}

} // namespace core
} // namespace llama_gui

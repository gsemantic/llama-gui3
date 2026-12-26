#include "../../include/core/openrouter_client.h"
#include "../../include/core/logger.h"
#include <cmath>
#include <thread>
#include <chrono>
#include <cstdlib>
#include <iostream>

using namespace llama_gui::core;

namespace llama_gui {
namespace core {

/* Ход «состоится» только если в нём есть ЗНАЧИМОЕ содержимое: текст с
 * хотя бы одним непробельным символом или вызов инструмента. Дельта из
 * одних пробелов значимым не считается, но доставляется дальше как есть:
 * вырезать её нельзя — пробельная дельта посреди текста разделяет слова,
 * и её потеря склеила бы «hello» и «world» в «helloworld».
 *
 * Наблюдение (qwen-flash, DashScope, 2026-11): провайдер иногда шлёт
 * дельту "\n\n" (или « ») и закрывает поток с finish_reason="stop".
 * Считать такой ход успешным значило бы отдать плагину пустоту: цикл
 * агента тратил бы шаг на «пустой ход», пользователь видел бы чужое
 * служебное сообщение, а чинил бы это повторный запрос. Теперь ход
 * без значимого содержимого — ретраебельный сбой («Empty response»),
 * и тот же цикл попыток (и фолбэк на не-стриминг), что для сетевых
 * сбоев, повторяет запрос до появления настоящего ответа. */
static bool has_non_space(const std::string& s) {
    for (char c : s) {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') return true;
    }
    return false;
}

/* OpenCode отдаёт на бесплатные модели FreeUsageLimitError: они доступны
 * только в самом клиенте OpenCode, а не через прямой API. Это не короткий
 * rate-limit — retry-after может быть несколько часов, поэтому повторять
 * запрос бессмысленно, а сообщение должно объяснять реальную причину. */
static bool is_free_usage_limit_body(const std::string& body) {
    return body.find("FreeUsageLimitError") != std::string::npos ||
           body.find("Free usage limit reached") != std::string::npos;
}

static const char* free_usage_limit_message() {
    return "Бесплатные модели OpenCode доступны только в приложении OpenCode "
           "(https://opencode.ai). Через сторонние клиенты (llama-gui) они "
           "не работают — используйте платную модель или подписку "
           "OpenCode Go (https://opencode.ai/go).";
}

static bool is_valid_utf8(const std::string& s) {    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = s[i];
        int seq_len = 0;
        if (c <= 0x7F) { i++; continue; }
        else if ((c & 0xE0) == 0xC0) seq_len = 2;
        else if ((c & 0xF0) == 0xE0) seq_len = 3;
        else if ((c & 0xF8) == 0xF0) seq_len = 4;
        else return false;
        if (i + seq_len > s.size()) return false;
        for (int j = 1; j < seq_len; j++)
            if ((s[i + j] & 0xC0) != 0x80) return false;
        i += seq_len;
    }
    return true;
}

static const wchar_t kCp1251ToUtf8[128] = {
    0x0402,0x0403,0x201A,0x0453,0x201E,0x2026,0x2020,0x2021,
    0x20AC,0x2030,0x0409,0x2039,0x040A,0x040C,0x040B,0x040F,
    0x0452,0x2018,0x2019,0x201C,0x201D,0x2022,0x2013,0x2014,
    0x0000,0x2122,0x0459,0x203A,0x045A,0x045C,0x045B,0x045F,
    0x00A0,0x040E,0x045E,0x0408,0x00A4,0x0490,0x00A6,0x00A7,
    0x0401,0x00A9,0x0404,0x00AB,0x00AC,0x00AD,0x00AE,0x0407,
    0x00B0,0x00B1,0x0406,0x0456,0x0491,0x00B5,0x00B6,0x00B7,
    0x0451,0x2116,0x0454,0x00BB,0x0458,0x0405,0x0455,0x0457,
    0x0410,0x0411,0x0412,0x0413,0x0414,0x0415,0x0416,0x0417,
    0x0418,0x0419,0x041A,0x041B,0x041C,0x041D,0x041E,0x041F,
    0x0420,0x0421,0x0422,0x0423,0x0424,0x0425,0x0426,0x0427,
    0x0428,0x0429,0x042A,0x042B,0x042C,0x042D,0x042E,0x042F,
    0x0430,0x0431,0x0432,0x0433,0x0434,0x0435,0x0436,0x0437,
    0x0438,0x0439,0x043A,0x043B,0x043C,0x043D,0x043E,0x043F,
    0x0440,0x0441,0x0442,0x0443,0x0444,0x0445,0x0446,0x0447,
    0x0448,0x0449,0x044A,0x044B,0x044C,0x044D,0x044E,0x044F,
};

static std::string cp1251_to_utf8(const std::string& s) {
    std::string result;
    result.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (c < 0x80) {
            result += (char)c;
        } else {
            wchar_t wc = kCp1251ToUtf8[c - 0x80];
            if (wc == 0) { result += '?'; continue; }
            if (wc < 0x80) { result += (char)wc; }
            else if (wc < 0x800) {
                result += (char)(0xC0 | (wc >> 6));
                result += (char)(0x80 | (wc & 0x3F));
            } else {
                result += (char)(0xE0 | (wc >> 12));
                result += (char)(0x80 | ((wc >> 6) & 0x3F));
                result += (char)(0x80 | (wc & 0x3F));
            }
        }
    }
    return result;
}

static std::string sanitize_utf8(const std::string& s) {
    if (is_valid_utf8(s)) return s;
    return cp1251_to_utf8(s);
}

// ============================================================================
// Конструктор/деструктор
// ============================================================================

OpenRouterClient::OpenRouterClient(const std::string& api_key)
    : rate_limiter_(http_client_) {
    http_client_.set_api_key(api_key);
    curl_global_init(CURL_GLOBAL_DEFAULT);

    std::cout << "[CloudClient] Initialized with key: "
              << (api_key.empty() ? "NONE" : api_key.substr(0, 8) + "...") << std::endl;
}

OpenRouterClient::~OpenRouterClient() {
    curl_global_cleanup();
}

// ============================================================================
// Настройки
// ============================================================================

void OpenRouterClient::set_api_key(const std::string& api_key) {
    http_client_.set_api_key(api_key);
}

void OpenRouterClient::set_base_url(const std::string& url) {
    http_client_.set_base_url(url);
}

void OpenRouterClient::set_timeout(int timeout_ms) {
    http_client_.set_timeout(timeout_ms);
}

void OpenRouterClient::set_proxy(const std::string& proxy_url) {
    http_client_.set_proxy(proxy_url);
}

void OpenRouterClient::abort_stream() {
    aborted_.store(true);
    http_client_.abort_stream();
}

// ============================================================================
// Получение моделей
// ============================================================================

OpenRouterModelsResponse OpenRouterClient::get_models() {
    std::string response = http_client_.make_request("models");
    return model_parser_.parse_models_response(response);
}

bool OpenRouterClient::get_models_async(ModelsCallback callback) {
    if (!callback) return false;

    std::thread([this, callback]() {
        auto response = get_models();
        callback(response);
    }).detach();

    return true;
}

OpenRouterModelsResponse OpenRouterClient::get_free_models() {
    auto response = get_models();

    if (response.success) {
        std::vector<OpenRouterModel> free_models;
        for (const auto& model : response.models) {
            if (model.is_free) {
                free_models.push_back(model);
            }
        }
        response.models = free_models;
    }

    return response;
}

bool OpenRouterClient::get_free_models_async(ModelsCallback callback) {
    if (!callback) return false;

    std::thread([this, callback]() {
        auto response = get_free_models();
        callback(response);
    }).detach();

    return true;
}

// ============================================================================
// Поиск моделей
// ============================================================================

OpenRouterModelsResponse OpenRouterClient::search_models(const std::string& query, bool free_only) {
    auto response = get_models();

    if (response.success) {
        response.models = model_parser_.filter_models(response.models, query, free_only);
    }

    return response;
}

bool OpenRouterClient::search_models_async(const std::string& query, bool free_only, ModelsCallback callback) {
    if (!callback) return false;

    std::thread([this, query, free_only, callback]() {
        auto response = search_models(query, free_only);
        callback(response);
    }).detach();

    return true;
}

// ============================================================================
// Детали модели
// ============================================================================

OpenRouterModelDetails OpenRouterClient::get_model_details(const std::string& model_id) {
    OpenRouterModelDetails details;
    details.id = model_id;

    auto response = get_models();

    if (!response.success) {
        details.error = response.error;
        details.success = false;
        return details;
    }

    for (const auto& model : response.models) {
        if (model.id == model_id) {
            details.name = model.name;
            details.description = model.description;
            details.provider_name = model.provider;
            details.context_length = model.context_length;
            details.prompt_price_usd_per_million = model.prompt_price_usd_per_million;
            details.completion_price_usd_per_million = model.completion_price_usd_per_million;
            details.is_free = model.is_free;
            details.modality = model.modality;
            details.success = true;
            return details;
        }
    }

    details.error = "Модель не найдена";
    details.success = false;
    return details;
}

// ============================================================================
// Генерация текста
// ============================================================================

namespace {

double round_sampling_param(double v) {
    return std::round(v * 100.0) / 100.0;
}

std::string build_completion_body(const OpenRouterRequestParams& params) {
    nlohmann::json request_body;

    request_body["model"] = params.model;
    request_body["messages"] = nlohmann::json::array();

    if (!params.messages.empty()) {
        for (const auto& msg : params.messages) {
            nlohmann::json message;
            message["role"] = msg.role;
            /* Изображения — как у локального пути: непустой список
             * превращает content в массив частей OpenAI-формата. Тело
             * собирается здесь, потому что это ЕДИНСТВЕННОЕ место, где
             * облачный запрос уходит провайдеру; build_chat_body живёт в
             * llama_interface_impl.cpp и про облако не знает.
             *
             * Условие и ветка те же, что там: пустой список — по-прежнему
             * строка. Расхождение двух сборщиков было бы ровно тем классом
             * дефекта, который в И6.2 стоил «вызов приходит текстом и
             * разбирается эвристиками»: один и тот же ход уходил бы в
             * облако и на локальный сервер в разных форматах. */
            if (msg.images.empty()) {
                message["content"] = sanitize_utf8(msg.content);
            } else {
                nlohmann::json parts = nlohmann::json::array();
                if (!msg.content.empty()) {
                    parts.push_back({{"type", "text"},
                                     {"text", sanitize_utf8(msg.content)}});
                }
                for (const auto& img : msg.images) {
                    if (img.url.empty()) continue;
                    parts.push_back({{"type", "image_url"},
                                     {"image_url", {{"url", img.url}}}});
                }
                if (!parts.empty()) message["content"] = std::move(parts);
                else message["content"] = sanitize_utf8(msg.content);
            }
            /* И14.7: «размышление» ассистента уходит в reasoning_content.
             * Только у ассистента (у пользователя/системы его не бывает) и
             * только непустое: провайдеры reasoning-моделей (DeepSeek, GLM,
             * Qwen) ждут его в истории, и без него модель на следующем шаге
             * теряет нить. На локальном пути это поле не собирается вовсе. */
            if (msg.role == "assistant" && !msg.reasoning.empty()) {
                message["reasoning_content"] = sanitize_utf8(msg.reasoning);
            }
            /* И14.7 (структурированная история): нативные вызовы ассистента
             * и привязка результата (role="tool") по tool_call_id. */
            if (!msg.tool_calls.empty()) {
                nlohmann::json calls = nlohmann::json::array();
                for (const auto& c : msg.tool_calls) {
                    calls.push_back({{"id", c.id},
                                     {"type", "function"},
                                     {"function", {{"name", c.name},
                                                   {"arguments", c.arguments}}}});
                }
                message["tool_calls"] = std::move(calls);
            }
            if (msg.role == "tool" && !msg.tool_call_id.empty()) {
                message["tool_call_id"] = msg.tool_call_id;
            }
            request_body["messages"].push_back(message);
        }
    } else if (!params.prompt.empty()) {
        if (!params.system_prompt.empty()) {
            nlohmann::json system_msg;
            system_msg["role"] = "system";
            system_msg["content"] = sanitize_utf8(params.system_prompt);
            request_body["messages"].push_back(system_msg);
        }
        nlohmann::json user_msg;
        user_msg["role"] = "user";
        user_msg["content"] = sanitize_utf8(params.prompt);
        request_body["messages"].push_back(user_msg);
    }

    if (params.max_tokens > 0) {
        request_body["max_tokens"] = params.max_tokens;
    }
    /* Отрицательное значение — «не задано»: шлём только явные настройки,
     * иначе провайдер со строгими ограничениями (SubQ: temperature = 1)
     * отверг бы запрос из-за значения, которого пользователь не выбирал. */
    if (params.temperature >= 0.0f) {
        request_body["temperature"] = round_sampling_param(params.temperature);
    }
    if (params.top_p >= 0.0f) {
        request_body["top_p"] = round_sampling_param(params.top_p);
    }
    if (params.presence_penalty != 0.0f) {
        request_body["presence_penalty"] = round_sampling_param(params.presence_penalty);
    }
    if (params.frequency_penalty != 0.0f) {
        request_body["frequency_penalty"] = round_sampling_param(params.frequency_penalty);
    }

    // Режим размышлений/thinking.
    // - reasoning_enabled = true: включаем thinking для поддерживающих моделей
    //   (GLM, DeepSeek, o-серия OpenAI и т.п.), опционально с бюджетом токенов.
    // - reasoning_enabled = false (по умолчанию): thinking выключен. Это нужно
    //   моделям вроде GLM-4.7, которые включают его автоматически и тратят лимит
    //   токенов на reasoning_content, из-за чего поле content приходит пустым
    //   (finish_reason:"length"). Для них же гарантируем достаточный бюджет
    //   выходных токенов, чтобы ответ поместился целиком.
    if (params.reasoning_enabled) {
        nlohmann::json thinking = nlohmann::json::object({{"type", "enabled"}});
        if (params.reasoning_budget > 0) {
            thinking["budget_tokens"] = params.reasoning_budget;
        }
        request_body["thinking"] = thinking;
    } else if (params.model.find("glm") != std::string::npos ||
               params.model.find("hy3") != std::string::npos) {
        // GLM-4.7 и OpenCode hy3-free по умолчанию включают thinking и тратят
        // лимит на reasoning_content, оставляя content пустым (finish_reason:
        // "length"). Явно отключаем размышления и гарантируем достаточный
        // бюджет выходных токенов, чтобы ответ поместился целиком в content.
        request_body["thinking"] = nlohmann::json::object({{"type", "disabled"}});
        if (params.max_tokens > 0 && params.max_tokens < 8192) {
            request_body["max_tokens"] = 8192;
        }
    }

    /* И12.2: инструменты уходят только когда их наполнили, и в том же
     * OpenAI-совместимом виде, что и локальный путь
     * (llama_interface_impl.cpp:123). Два сборщика одного поля — это
     * дрейф по построению: правка формата в одном месте разошлась бы с
     * другим, и облако отвергло бы то, что локальный сервер принял.
     *
     * Схема параметров приходит строкой и вставляется РАЗОБРАННОЙ: если
     * завернуть её в строку, провайдер получил бы вместо объекта
     * схемы строку со схемой, и tools не сработали бы нигде. */
    if (!params.tools.empty()) {
        nlohmann::json tools = nlohmann::json::array();
        for (const auto& t : params.tools) {
            nlohmann::json fn;
            fn["name"] = t.name;
            if (!t.description.empty()) fn["description"] = t.description;
            if (!t.parameters.empty()) {
                nlohmann::json parsed =
                    nlohmann::json::parse(t.parameters, nullptr, false);
                /* Мусор в схеме — не повод отправлять её как есть: пустой
                 * объект означает «без параметров» и пройдёт у провайдера,
                 * тогда как битая схема отвергла бы весь запрос целиком,
                 * вместе с текстовым режимом. */
                fn["parameters"] = parsed.is_discarded()
                    ? nlohmann::json{{"type", "object"}, {"properties", nlohmann::json::object()}}
                    : parsed;
            }
            tools.push_back(nlohmann::json{{"type", "function"},
                                           {"function", std::move(fn)}});
        }
        request_body["tools"] = std::move(tools);
        if (!params.tool_choice.empty()) request_body["tool_choice"] = params.tool_choice;
    }

    request_body["stream"] = params.stream;
    /* OpenAI-совместимые облака присылают usage в streaming-режиме только
     * по явному запросу. Без него плагин получает нулевые prompt/completion
     * токены и его счётчики выглядят «замершими». */
    if (params.stream) {
        request_body["stream_options"] = {{"include_usage", true}};
    }

    return request_body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

} // namespace

OpenRouterCompletionResponse OpenRouterClient::complete(const OpenRouterRequestParams& params) {
    std::string body = build_completion_body(params);

    const int kMaxAttempts = 3;
    const int kRetryDelaysMs[kMaxAttempts - 1] = {3000, 5000};
    static const auto is_retryable_code = [](long code) {
        return code == 408 || code == 429 ||
               code == 500 || code == 502 || code == 503 || code == 504;
    };

    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        if (aborted_.load()) {
            OpenRouterCompletionResponse resp;
            resp.success = false;
            resp.error = "Прервано пользователем";
            return resp;
        }

        std::string response_str = http_client_.make_request("chat/completions", body);
        long http_code = http_client_.last_http_code();
        OpenRouterCompletionResponse resp = model_parser_.parse_completion_response(response_str);

        /* HTML вместо JSON — не «ошибка парсинга», а страница шлюза
         * (Cloudflare/Astro, 403/429). Она транзиентна чаще, чем кажется,
         * поэтому даём шанс повторить; после попыток вернётся понятное
         * сообщение из парсера. */
        const bool html_body =
            !resp.success &&
            (response_str.find("<html") != std::string::npos ||
             response_str.find("<body") != std::string::npos ||
             response_str.find("<!DOCTYPE") != std::string::npos ||
             response_str.find("</style>") != std::string::npos);
        if (html_body && attempt < kMaxAttempts - 1 && !aborted_.load()) {
            std::cout << "[CloudClient] HTML вместо JSON — попытка "
                      << (attempt + 2) << "/" << kMaxAttempts << " через "
                      << kRetryDelaysMs[attempt] << " мс" << std::endl;
            for (int waited = 0; waited < kRetryDelaysMs[attempt] && !aborted_.load();
                 waited += 100) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }

        if (http_code == 429 && is_free_usage_limit_body(response_str)) {
            resp.success = false;
            resp.content.clear();
            resp.error = free_usage_limit_message();
            return resp;
        }

        if (http_code == 429) {
            resp.success = false;
            resp.content.clear();
            if (attempt < kMaxAttempts - 1) {
                std::cout << "[CloudClient] HTTP 429 — попытка " << (attempt + 2) << "/"
                          << kMaxAttempts << " через " << kRetryDelaysMs[attempt] << " мс" << std::endl;
                for (int waited = 0; waited < kRetryDelaysMs[attempt] && !aborted_.load(); waited += 100) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                continue;
            }
            resp.error = "HTTP 429: лимит запросов провайдера исчерпан — подождите около минуты "
                         "и повторите (анонимный лимит учитывает и max_tokens)";
            return resp;
        }

        if (is_retryable_code(http_code) && attempt < kMaxAttempts - 1) {
            std::cout << "[CloudClient] HTTP " << http_code << " — попытка " << (attempt + 2) << "/"
                      << kMaxAttempts << " через " << kRetryDelaysMs[attempt] << " мс" << std::endl;
            for (int waited = 0; waited < kRetryDelaysMs[attempt] && !aborted_.load(); waited += 100) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }

        // CURL timeout (http_code == 0, пустой ответ) — тоже транзиентная ошибка
        if (http_code == 0 && response_str.empty() && attempt < kMaxAttempts - 1) {
            std::cout << "[CloudClient] Таймаут запроса — попытка " << (attempt + 2) << "/"
                      << kMaxAttempts << " через " << kRetryDelaysMs[attempt] << " мс" << std::endl;
            for (int waited = 0; waited < kRetryDelaysMs[attempt] && !aborted_.load(); waited += 100) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }

        return resp;
    }

    // Все попытки исчерпаны
    OpenRouterCompletionResponse resp;
    resp.success = false;
    resp.error = "Все попытки запроса исчерпаны (429/5xx/таймаут)";
    return resp;
}

bool OpenRouterClient::complete_streaming_async(const OpenRouterRequestParams& params, StreamCallback callback,
                                                OpenRouterCompletionResponse* out_response,
                                                ToolChunkCallback on_tool,
                                                ReasoningCallback on_reasoning) {
    if (!callback) return false;

    OpenRouterCompletionResponse acc_usage;  // Аккумулятор usage (токены) за всю генерацию

    // Метод выполняется синхронно: поток должен предоставить вызывающий код.
    // (Запуск отдельного detached-потока здесь привёл бы к использованию после
    // уничтожения объекта клиента, т.к. поток захватывал бы 'this'.)
    OpenRouterRequestParams stream_params = params;
    stream_params.stream = true;
    std::string body = build_completion_body(stream_params);
    /* Агентский запрос (tools непусты) отличается от обычного чата:
     * размышление здесь — не ответ. Если модель не выдала content и
     * вызовов, reasoning обязан уйти только в reasoning-канал, иначе
     * плагин примет обрывок мысли за итоговый отчёт и закроет задачу. */
    const bool agent_request =
        (!params.tools.empty() || params.agent_mode) && on_reasoning != nullptr;

    // Стратегия ретраев:
    //  - до 3 попыток суммарно;
    //  - каждая попытка с бо́льшим таймаутом соединения (fail fast, затем терпеливее);
    //  - период тишины тоже растёт (20/30/45 с): модель может паузить
    //    размышления, но вечно молчащее соединение — это не пауза, а зависание,
    //    которое раньше обрывалось только таймаутом звонящего (у плагина — 120 с);
    //  - экспоненциальный backoff с джиттером между попытками (1s -> 2s);
    //  - ретраим только транзиентные ошибки (таймаут/сеть, 408/429/5xx, пустой ответ);
    //  - не ретраим, если контент уже начал приходить (задублируется).
    const int kMaxAttempts = 3;
    const int kConnectTimeoutsMs[kMaxAttempts] = {10000, 20000, 30000};
    const int kIdleTimeoutsS[kMaxAttempts] = {20, 30, 45};
    const int kBaseBackoffMs = 1000;

    /* «Доставлено» здесь значит «доставлено ЗНАЧИМОЕ»: текст с
     * непробельным символом или вызов инструмента. Пробельная дельта
     * доставляется, но значимой не считается (has_non_space выше) — ход
     * из одних пробелов с finish=stop это вырожденный ответ провайдера,
     * и по нему запрос повторяется, как по сетевому сбою. */
    bool any_meaningful_delivered = false;
    bool gave_up = false;
    bool free_limit_hit = false;
    std::string last_error_message;

    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        // Прерывание по требованию пользователя — выходим без повторов и фолбэков
        if (aborted_.load()) {
            return false;
        }

        bool delivered_meaningful = false;
        bool failed = false;
        bool retryable = false;
        bool free_limit_error = false;
        std::string error_message;
        /* Размышление приходит отдельным каналом. Модели вроде
         * reflection/beam-free (kilo) кладут в reasoning_content весь
         * ответ, оставляя content пустым: без этого накопления плагин
         * видел пустой ход, а стриминговый запрос повторялся и уходил в
         * дорогой не-стриминговый фолбэк. */
        std::string reasoning_text;
        bool saw_content = false;
        bool saw_tool = false;

        http_client_.make_streaming_request("chat/completions", body,
            [this, &callback, on_tool, on_reasoning, &delivered_meaningful, &any_meaningful_delivered, &failed, &retryable, &error_message, &free_limit_error, &acc_usage, attempt,
             &reasoning_text, &saw_content, &saw_tool, agent_request](
                const std::string& data, bool is_error, bool is_done, bool is_retryable) {
                if (is_done) {
                    if (is_error) {
                        failed = true;
                        retryable = is_retryable;
                        if (is_free_usage_limit_body(data)) {
                            free_limit_error = true;
                        }
                        if (!data.empty()) {
                            OpenRouterCompletionResponse parsed = model_parser_.parse_completion_response(data);
                            error_message = parsed.error.empty() ? data : parsed.error;
                        } else {
                            error_message = "Network error or timeout";
                        }
                    } else if (!delivered_meaningful) {
                        // Сервер ответил, но значимого содержимого нет:
                        // ни текста с непробельными символами, ни вызова
                        // инструмента. Пустой ход (qwen: дельта "\n\n" и
                        // finish=stop) здесь неотличим от сбоя сети — и
                        // повторяется тем же механизмом.
                        failed = true;
                        retryable = true;
                        error_message = "Empty response from server";
                        std::cout << "[CloudClient] ход без значимого содержимого"
                                     " (пусто/пробелы) — попытка "
                                  << (attempt + 1) << "/" << kMaxAttempts
                                  << std::endl;
                    } else {
                        /* Модель ответила только «размышлением» (content
                         * пуст, инструментов нет). Для обычного чата отдаём
                         * накопленный текст как ответ, ровно как это делает
                         * не-стриминговый парсер (openrouter_model_parser.cpp).
                         * Для агентского запроса reasoning уже ушёл в свой
                         * канал, и подмешивать его в content нельзя: плагин
                         * принял бы обрывок мысли за итоговый отчёт. */
                        if (!saw_content && !saw_tool &&
                            !reasoning_text.empty() && !agent_request) {
                            callback(reasoning_text, false);
                        }
                        callback("", true);
                    }
                    return;
                }

                if (is_error) {
                    return;  // Для чанков данных не ожидается
                }

                // Извлекаем контент из OpenAI-совместимого SSE-чанка
                try {
                    nlohmann::json json_chunk = nlohmann::json::parse(data);
                    if (json_chunk.contains("choices") && !json_chunk["choices"].empty()) {
                        const auto& choice = json_chunk["choices"][0];
                        if (choice.contains("delta") && choice["delta"].contains("content") &&
                            choice["delta"]["content"].is_string()) {
                            std::string token = choice["delta"]["content"].get<std::string>();
                            if (!token.empty()) {
                                /* Пробельная дельта уходит модели как есть
                                 * (посреди текста она разделяет слова), но
                                 * значимой не считается. */
                                if (has_non_space(token)) {
                                    delivered_meaningful = true;
                                    any_meaningful_delivered = true;
                                    /* Пробельный контент не считается
                                     * ответом: иначе reasoning-модель,
                                     * приславшая "\n\n" + reasoning_content,
                                     * заблокировала бы подстановку
                                     * размышления как текста. */
                                    saw_content = true;
                                }
                                callback(token, false);
                            }
                        }
                        /* «Размышление»: отдельный канал, не контент.
                         * reflection/beam-free и подобные модели кладут сюда
                         * весь ответ, оставляя content пустым. */
                        if (choice.contains("delta") &&
                            choice["delta"].is_object()) {
                            const auto& delta = choice["delta"];
                            for (const char* key :
                                 {"reasoning_content", "reasoning"}) {
                                if (!delta.contains(key) ||
                                    !delta[key].is_string()) {
                                    continue;
                                }
                                const std::string r =
                                    delta[key].get<std::string>();
                                if (r.empty()) continue;
                                if (has_non_space(r)) {
                                    delivered_meaningful = true;
                                    any_meaningful_delivered = true;
                                }
                                reasoning_text += r;
                                if (on_reasoning) on_reasoning(r);
                            }
                        }
                        /* И12.2: нативный вызов. Ход, состоящий ТОЛЬКО из
                         * вызова, не содержит content вовсе, и без этого
                         * блока «пустой ответ от сервера» (ниже) объявил
                         * бы такой ход сбоем и повторил запрос — то есть
                         * успешный вызов инструмента выглядел бы как
                         * ошибка сети. */
                        if (on_tool && choice.contains("delta") &&
                            choice["delta"].contains("tool_calls") &&
                            choice["delta"]["tool_calls"].is_array()) {
                            for (const auto& call : choice["delta"]["tool_calls"]) {
                                if (!call.is_object()) continue;
                                const int index = call.value("index", 0);
                                std::string name;
                                std::string arguments;
                                if (call.contains("function") && call["function"].is_object()) {
                                    name = call["function"].value("name", "");
                                    if (call["function"].contains("arguments") &&
                                        call["function"]["arguments"].is_string()) {
                                        arguments =
                                            call["function"]["arguments"].get<std::string>();
                                    }
                                }
                                if (name.empty() && arguments.empty()) continue;
                                if (!name.empty() || has_non_space(arguments)) {
                                    delivered_meaningful = true;
                                    any_meaningful_delivered = true;
                                }
                                saw_tool = true;
                                on_tool(index, name, arguments);
                            }
                        }
                    }
                    // Аккумулируем usage (обычно приходит в последнем чанке)
                    if (json_chunk.contains("usage")) {
                        const auto& u = json_chunk["usage"];
                        if (u.contains("prompt_tokens"))     acc_usage.prompt_tokens     = u.value("prompt_tokens", 0);
                        if (u.contains("completion_tokens")) acc_usage.completion_tokens = u.value("completion_tokens", 0);
                        if (u.contains("total_tokens"))      acc_usage.total_tokens      = u.value("total_tokens", 0);
                    }
                    // И12.x: фактическая модель из ответа. У роутеров
                    // (kilo-auto/free) ID запроса не говорит, какая модель
                    // ответила; поле model в чанке — говорит.
                    if (json_chunk.contains("model") && json_chunk["model"].is_string())
                        acc_usage.model = json_chunk["model"].get<std::string>();
                } catch (const std::exception&) {
                    // Пропускаем повреждённый чанк
                }
            },
            kConnectTimeoutsMs[attempt],
            kIdleTimeoutsS[attempt]);

        if (!failed) {
            if (out_response) *out_response = acc_usage;
            return true;
        }

        /* FreeUsageLimitError — политика провайдера, а не временная
         * перегрузка: бесплатные модели OpenCode не обслуживаются вне
         * клиента OpenCode. Не ретраим и не уходим в не-стриминговый
         * фолбэк, иначе пользователь ждёт впустую несколько минут. */
        if (free_limit_error) {
            free_limit_hit = true;
            gave_up = true;
            last_error_message = free_usage_limit_message();
            break;
        }

        // Ошибка не транзиентная или попытки закончились - выходим из цикла,
        // возможно попробуем не-streaming запрос (см. ниже)
        if (!retryable || attempt == kMaxAttempts - 1) {
            gave_up = true;
            last_error_message = error_message;
            break;
        }

        // Экспоненциальный backoff с джиттером перед следующей попыткой
        int backoff_ms = kBaseBackoffMs * (1 << attempt) + (std::rand() % 500);
        std::cout << "[CloudClient] Попытка " << (attempt + 2) << "/" << kMaxAttempts
                  << " через " << backoff_ms << " мс" << std::endl;
        // Прерываемое ожидание: выходим по требованию пользователя ("Стоп")
        for (int waited = 0; waited < backoff_ms && !aborted_.load(); waited += 100) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (aborted_.load()) {
            return false;
        }
    }

    // Фолбэк: некоторые провайдеры (например, OVH AI Endpoints для тяжёлых
    // моделей) отклоняют анонимные streaming-запросы сразу с 429, хотя обычный
    // запрос проходит. Если стриминг так и не дал ЗНАЧИМОГО содержимого
    // (в том числе — дал одни пробелы) — пробуем один раз без stream и
    // отдаём ответ одним куском.
    if (!any_meaningful_delivered && !aborted_.load() && !free_limit_hit) {
        std::cout << "[CloudClient] any_meaningful_delivered=false, fallback to non-streaming" << std::endl;
        std::cout << "[CloudClient] Streaming failed - retrying as non-streaming request" << std::endl;
        OpenRouterRequestParams fb = params;
        fb.stream = false;
        OpenRouterCompletionResponse fallback = complete(fb);
        /* Нативный вызов в фолбэке. Ход, состоящий только из вызова, имеет
         * пустой content, и по условию «не пустой content» такой ход раньше
         * выбрасывался ЦЕЛИКОМ: модель вызывала инструмент, а вызывающий
         * получал ошибку (либо вечное молчание). Вызовы уходят тем же
         * колбэком on_tool с index/имя/кусок аргументов, что и в стриминге —
         * не заводить второй канал доставки: два накопителя разошлись бы
         * при первом же провайдере. Без on_tool (обычный чат) вызовы не
         * доставляются: чат инструментов не просил, и ответа с tool_calls там
         * быть не должно. finish_reason фолбэка («tool_calls» у ход-вызова)
         * доезжает наружу, иначе снаружи ход выглядел бы завершённым текстом. */
        const bool has_native_calls = !fallback.tool_calls.empty() && on_tool != nullptr;
        /* Reasoning-модель без content: для агента (tools слались) это не
         * ответ, а размышление. Отдаём его в reasoning-канал и закрываем
         * ход пустым текстом — плагин попросит модель дать ответ, а не
         * примет обрезок мысли за финал. Для обычного чата (tools нет)
         * поведение прежнее: reasoning подставляется как текст. */
        const bool agent_reasoning_only =
            fallback.content_from_reasoning &&
            (!params.tools.empty() || params.agent_mode) &&
            on_reasoning != nullptr;
        if (fallback.success && agent_reasoning_only) {
            acc_usage.prompt_tokens = fallback.prompt_tokens;
            acc_usage.completion_tokens = fallback.completion_tokens;
            acc_usage.total_tokens = fallback.total_tokens;
            acc_usage.finish_reason = fallback.finish_reason;
            acc_usage.model = fallback.model;
            on_reasoning(fallback.content);
            callback("", true);
            if (out_response) *out_response = acc_usage;
            return true;
        }
        if (fallback.success &&
            (!fallback.content.empty() || has_native_calls)) {
            acc_usage.prompt_tokens = fallback.prompt_tokens;
            acc_usage.completion_tokens = fallback.completion_tokens;
            acc_usage.total_tokens = fallback.total_tokens;
            acc_usage.finish_reason = fallback.finish_reason;
            acc_usage.model = fallback.model;
            if (has_native_calls) {
                for (const auto& call : fallback.tool_calls) {
                    on_tool(call.index, call.name, call.arguments);
                }
            }
            if (!fallback.content.empty()) callback(fallback.content, false);
            callback("", true);
            if (out_response) *out_response = acc_usage;
            return true;
        }
        if (http_client_.last_http_code() == 429) {
            // Не-streaming тоже отклонён по лимиту — понятное сообщение вместо
            // сырого тела ответа
            callback(fallback.error.empty()
                         ? "HTTP 429: лимит запросов провайдера — подождите около минуты"
                         : fallback.error,
                     true);
            return false;
        }
    }

    if (gave_up) {
        if (free_limit_hit) {
            callback(last_error_message, true);
            return false;
        }
        if (http_client_.last_http_code() == 429) {
            last_error_message =
                "HTTP 429: лимит запросов провайдера — подождите около минуты";
        }
        callback(last_error_message, true);
    }
    return false;
}

// ============================================================================
// API
// ============================================================================

bool OpenRouterClient::is_api_available() {
    return rate_limiter_.is_api_available();
}

OpenRouterRateLimit OpenRouterClient::get_rate_limit() {
    return rate_limiter_.get_rate_limit();
}

} // namespace core
} // namespace llama_gui

#include "../../include/core/openrouter_model_parser.h"
#include "../../include/core/logger.h"
#include <algorithm>
#include <cctype>
#include <iostream>
#include <set>
#include <string>

using json = nlohmann::json;

namespace llama_gui {
namespace core {

// ============================================================================
// sanitize_response_text
// ============================================================================

std::string OpenRouterModelParser::sanitize_response_text(const std::string& input) {
    std::string output;
    output.reserve(input.size());

    for (size_t i = 0; i < input.size(); ) {
        unsigned char c = static_cast<unsigned char>(input[i]);

        if (c >= 0x20 && c <= 0x7E) {
            output += c;
            i++;
            continue;
        }

        if (c == '\n' || c == '\r' || c == '\t') {
            output += c;
            i++;
            continue;
        }

        if (c >= 0xC0) {
            int seq_len = 0;

            if ((c & 0xE0) == 0xC0) seq_len = 2;
            else if ((c & 0xF0) == 0xE0) seq_len = 3;
            else if ((c & 0xF8) == 0xF0) seq_len = 4;
            else {
                i++;
                continue;
            }

            bool valid = true;
            if (i + seq_len <= input.size()) {
                for (int j = 1; j < seq_len; j++) {
                    if ((static_cast<unsigned char>(input[i + j]) & 0xC0) != 0x80) {
                        valid = false;
                        break;
                    }
                }
            } else {
                valid = false;
            }

            if (valid) {
                if (seq_len == 1 || (seq_len == 2 && c < 0xC2)) {
                    i += seq_len;
                    continue;
                }
                output += input.substr(i, seq_len);
                i += seq_len;
            } else {
                i++;
            }
            continue;
        }

        i++;
    }

    return output;
}

// ============================================================================
// parse_model
// ============================================================================

OpenRouterModel OpenRouterModelParser::parse_model(const json& j) const {
    OpenRouterModel model;

    model.id = j.value("id", "");
    model.name = j.value("name", model.id);

    if (j.contains("provider")) {
        const auto& provider = j["provider"];
        model.provider = provider.value("name", "");
    }

    model.description = j.value("description", "");
    model.context_length = j.value("context_length", static_cast<int64_t>(0));

    model.is_free = false;

    if (j.contains("top_provider") && j["top_provider"].is_object()) {
        model.is_free = j["top_provider"].value("is_free", false);
    }

    if (j.contains("pricing") && j["pricing"].is_object()) {
        const auto& pricing = j["pricing"];
        std::string prompt_price = pricing.value("prompt", "0");
        if (prompt_price == "0" || prompt_price == "0.0" || prompt_price.empty()) {
            model.is_free = true;
        }
    }

    if (j.contains("pricing")) {
        const auto& pricing = j["pricing"];
        try {
            std::string prompt_price = pricing.value("prompt", "0");
            std::string completion_price = pricing.value("completion", "0");
            model.prompt_price_usd_per_million = std::stod(prompt_price);
            model.completion_price_usd_per_million = std::stod(completion_price);
        } catch (...) {
            model.prompt_price_usd_per_million = 0.0;
            model.completion_price_usd_per_million = 0.0;
        }
    }

    if (j.contains("topology")) {
        const auto& topology = j["topology"];
        model.topology = topology.value("type", "");
    }

    if (j.contains("modality")) {
        const auto& modality = j["modality"];
        if (modality.is_array()) {
            for (const auto& m : modality) {
                model.modality.push_back(m.get<std::string>());
            }
        }
    }

    return model;
}

// ============================================================================
// parse_models_response
// ============================================================================

OpenRouterModelsResponse OpenRouterModelParser::parse_models_response(const std::string& json_str) const {
    OpenRouterModelsResponse response;

    try {
        json data = json::parse(json_str);

        if (data.contains("data") && data["data"].is_array()) {
            for (const auto& model_json : data["data"]) {
                OpenRouterModel model = parse_model(model_json);
                response.models.push_back(model);
            }

            std::sort(response.models.begin(), response.models.end());
            response.success = true;
        } else {
            response.error = "Неверный формат ответа API";
        }

    } catch (const json::parse_error& e) {
        response.error = "Ошибка парсинга JSON: " + std::string(e.what());
    } catch (const std::exception& e) {
        response.error = "Ошибка обработки: " + std::string(e.what());
    }

    return response;
}

// ============================================================================
// filter_models
// ============================================================================

std::vector<OpenRouterModel> OpenRouterModelParser::filter_models(
    const std::vector<OpenRouterModel>& models,
    const std::string& query,
    bool free_only
) const {
    std::vector<OpenRouterModel> result;

    std::string query_lower = query;
    std::transform(query_lower.begin(), query_lower.end(), query_lower.begin(), ::tolower);

    for (const auto& model : models) {
        if (free_only && !model.is_free) {
            continue;
        }

        if (query.empty()) {
            result.push_back(model);
            continue;
        }

        std::string name_lower = model.name;
        std::transform(name_lower.begin(), name_lower.end(), name_lower.begin(), ::tolower);

        std::string id_lower = model.id;
        std::transform(id_lower.begin(), id_lower.end(), id_lower.begin(), ::tolower);

        std::string provider_lower = model.provider;
        std::transform(provider_lower.begin(), provider_lower.end(), provider_lower.begin(), ::tolower);

        if (name_lower.find(query_lower) != std::string::npos ||
            id_lower.find(query_lower) != std::string::npos ||
            provider_lower.find(query_lower) != std::string::npos) {
            result.push_back(model);
        }
    }

    return result;
}

// ============================================================================
// parse_completion_response
// ============================================================================

// Извлекает текст из поля content, которое у разных провайдеров может быть
// строкой либо массивом частей вида [{"type":"text","text":"..."}, ...]
// (Zhipu/GLM возвращают именно массив). Иначе — пусто.
std::string extract_content_text(const json& content) {
    if (content.is_string()) return content.get<std::string>();
    if (content.is_array()) {
        std::string out;
        for (const auto& part : content) {
            if (part.is_string()) {
                out += part.get<std::string>();
                continue;
            }
            if (part.is_object()) {
                const std::string t = part.value("text", "");
                if (!t.empty()) {
                    out += t;
                } else if (part.contains("content") && part["content"].is_string()) {
                    out += part["content"].get<std::string>();
                }
            }
        }
        return out;
    }
    return "";
}

// Безопасное извлечение целого: поле может быть числом ИЛИ строкой с числом.
// Некоторые провайдеры (напр. OpenCode Zen) отдают usage.prompt_tokens как
// СТРОКУ — nlohmann::json при value(..., 0) бросает type_error.302
// («type must be number, but is string»), из-за чего роняется весь ответ.
int safe_int(const json& node, const char* key, int def) {
    if (!node.contains(key)) return def;
    const auto& v = node[key];
    if (v.is_number_integer()) return v.get<int>();
    if (v.is_number_float()) return static_cast<int>(v.get<double>());
    if (v.is_string()) {
        try { return std::stoi(v.get<std::string>()); }
        catch (...) { return def; }
    }
    return def;
}

double safe_double(const json& node, const char* key, double def) {
    if (!node.contains(key)) return def;
    const auto& v = node[key];
    if (v.is_number()) return v.get<double>();
    if (v.is_string()) {
        try { return std::stod(v.get<std::string>()); }
        catch (...) { return def; }
    }
    return def;
}

namespace {
// Извлекает человекочитаемый текст из HTML-страницы провайдера: убирает
// теги, раскрывает базовые HTML-сущности и сжимает пробелы. Нужно, чтобы
// агент видел уведомление провайдера (403/429/Cloudflare), а не сырой код.
std::string html_to_text(const std::string& html) {
    // Защита от OOM/CPU-зависания на гигантских HTML-ответах провайдера:
    // обрабатываем только первые N байт, остальное отбрасываем.
    constexpr size_t kMaxHtmlBytes = 256 * 1024;  // 256 КБ
    // Теги, содержимое которых не нужно человеку (код/разметка/навигация).
    static const std::set<std::string> skip_tags = {
        "script", "style", "svg", "noscript", "iframe", "head", "title",
        "meta", "link", "nav", "footer", "header"
    };

    auto to_lower = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };

    std::string out;
    out.reserve(html.size());

    size_t i = 0;
    const size_t n = std::min(html.size(), kMaxHtmlBytes);
    while (i < n) {
        if (html[i] != '<') {
            out.push_back(html[i]);
            ++i;
            continue;
        }

        // HTML-комментарий: пропускаем целиком.
        if (i + 3 < n && html[i + 1] == '!' && html[i + 2] == '-' && html[i + 3] == '-') {
            size_t end = html.find("-->", i);
            if (end == std::string::npos) break;
            i = end + 3;
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
            continue;
        }

        // Имя тега.
        size_t j = i + 1;
        while (j < n && (html[j] == '/' || std::isspace(static_cast<unsigned char>(html[j])))) ++j;
        std::string tag;
        while (j < n && std::isalnum(static_cast<unsigned char>(html[j]))) {
            tag.push_back(to_lower(html[j]));
            ++j;
        }

        size_t gt = html.find('>', i);
        if (gt == std::string::npos) break;

        const bool skip = skip_tags.count(tag) > 0;

        // Для "пропускаемых" тегов ищем парный закрывающий и вырезаем
        // всё содержимое (код стилей, скрипты, мета и т.п.).
        if (skip && tag != "meta" && tag != "link") {
            std::string close = "</" + tag + ">";
            // регистронезависимый поиск закрывающего тега
            size_t close_pos = std::string::npos;
            if (i + 1 < n && html[i + 1] != '/') {
                // ищем закрывающий тег (без учёта регистра)
                for (size_t k = gt + 1; k + close.size() <= n; ++k) {
                    bool match = true;
                    for (size_t m = 0; m < close.size(); ++m) {
                        if (to_lower(html[k + m]) != to_lower(close[m])) { match = false; break; }
                    }
                    if (match) { close_pos = k; break; }
                }
            }
            if (close_pos != std::string::npos) {
                i = close_pos + close.size();
                if (!out.empty() && out.back() != ' ') out.push_back(' ');
                continue;
            }
        }

        // Обычный тег: убираем его, оставляя пробел-разделитель.
        i = gt + 1;
        if (!out.empty() && out.back() != ' ') out.push_back(' ');
    }

    // базовые сущности
    auto replace = [&out](const std::string& from, const std::string& to) {
        size_t pos = 0;
        while ((pos = out.find(from, pos)) != std::string::npos) {
            out.replace(pos, from.size(), to);
            pos += to.size();
        }
    };
    replace("&nbsp;", " ");
    replace("&amp;", "&");
    replace("&lt;", "<");
    replace("&gt;", ">");
    replace("&quot;", "\"");
    replace("&#39;", "'");
    // числовые сущности &#NNN;
    {
        size_t pos = 0;
        while ((pos = out.find("&#", pos)) != std::string::npos) {
            size_t semi = out.find(';', pos);
            if (semi == std::string::npos || semi - pos > 8) { ++pos; continue; }
            std::string num = out.substr(pos + 2, semi - pos - 2);
            bool hex = false;
            if (!num.empty() && (num[0] == 'x' || num[0] == 'X')) { hex = true; num = num.substr(1); }
            unsigned long code = 0;
            try {
                code = std::stoul(num, nullptr, hex ? 16 : 10);
            } catch (...) { ++pos; continue; }
            std::string ch;
            if (code < 0x80) {
                ch.push_back(static_cast<char>(code));
            } else if (code < 0x800) {
                ch.push_back(static_cast<char>(0xC0 | (code >> 6)));
                ch.push_back(static_cast<char>(0x80 | (code & 0x3F)));
            } else if (code < 0x10000) {
                ch.push_back(static_cast<char>(0xE0 | (code >> 12)));
                ch.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                ch.push_back(static_cast<char>(0x80 | (code & 0x3F)));
            } else {
                ch.push_back(static_cast<char>(0xF0 | (code >> 18)));
                ch.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
                ch.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                ch.push_back(static_cast<char>(0x80 | (code & 0x3F)));
            }
            out.replace(pos, semi - pos + 1, ch);
            pos += ch.size();
        }
    }
    // сжать пробелы
    std::string compact;
    compact.reserve(out.size());
    bool space = true;
    for (char c : out) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            if (!space) compact.push_back(' ');
            space = true;
        } else {
            compact.push_back(c);
            space = false;
        }
    }
    if (!compact.empty() && compact.back() == ' ') compact.pop_back();
    return compact;
}
} // namespace

OpenRouterCompletionResponse OpenRouterModelParser::parse_completion_response(const std::string& json_str) const {
    OpenRouterCompletionResponse response;

    // Handle empty response (timeout, network error, etc.)
    if (json_str.empty()) {
        response.success = false;
        response.error = "Empty response from server (timeout or network error)";
        return response;
    }

    try {
        json data = json::parse(json_str);

        if (!data.is_object()) {
            // Корень ответа — не объект (строка, массив, число). Иначе любое
            // data.value()/contains() ниже бросит type_error.
            std::string head = json_str.substr(0, 200);
            response.success = false;
            response.error = "Ошибка провайдера: получен неожиданный формат ответа.\n\n";
            response.error += "Тело ответа: " + head;
            LOG_ERROR("[CloudParser] Неожиданный тип корня ответа: " + head);
            return response;
        }

        if (data.contains("error")) {
            const auto& error = data["error"];

            // "error" бывает объектом ({"code","message"}) и просто строкой,
            // например {"success":false,"error":"Access denied by security policy."}
            std::string error_msg;
            std::string error_type;
            int error_code = -1;

            if (error.is_string()) {
                error_msg = error.get<std::string>();
            } else if (error.is_object()) {
                if (error.contains("message") && error["message"].is_string()) {
                    error_msg = error["message"].get<std::string>();
                } else if (error.contains("message")) {
                    error_msg = error["message"].dump();
                }
                if (error.contains("type") && error["type"].is_string()) {
                    error_type = error["type"].get<std::string>();
                }

                // Handle both string and number error codes (Zhipu API returns string "1305")
                if (error.contains("code")) {
                    const auto& code_val = error["code"];
                    if (code_val.is_number_integer()) {
                        error_code = code_val.get<int>();
                    } else if (code_val.is_string()) {
                        try {
                            error_code = std::stoi(code_val.get<std::string>());
                        } catch (...) {
                            error_code = -1;
                        }
                    }
                }
            }

            if (error_msg.empty()) {
                error_msg = "Неизвестная ошибка API";
            }

            std::string user_friendly_msg;

            const bool free_usage_limit =
                error_type == "FreeUsageLimitError" ||
                error_msg.find("Free usage limit reached") != std::string::npos;

            if (free_usage_limit) {
                user_friendly_msg =
                    "Бесплатные модели OpenCode доступны только в приложении "
                    "OpenCode (https://opencode.ai).\n\n"
                    "Через сторонние клиенты (llama-gui) они не работают — "
                    "используйте платную модель или подписку OpenCode Go "
                    "(https://opencode.ai/go).\n\n"
                    "Сообщение провайдера: " + error_msg;

                LOG_ERROR("[CloudParser] Free usage limit: " + error_msg);

            } else if (error_code == 429) {
                std::string provider_name = "API";
                std::string model_name = "";

                if (error.is_object() && error.contains("metadata") && error["metadata"].is_object()) {
                    const auto& metadata = error["metadata"];
                    if (metadata.contains("provider_name")) {
                        provider_name = metadata.value("provider_name", "API");
                    }
                    if (metadata.contains("raw")) {
                        std::string raw_msg = metadata.value("raw", "");
                        size_t pos = raw_msg.find(":");
                        if (pos != std::string::npos) {
                            model_name = raw_msg.substr(0, pos);
                        }
                    }
                }

                user_friendly_msg = "Превышен лимит запросов (Rate Limit)\n\n";
                user_friendly_msg += "Модель: " + model_name + "\n";
                user_friendly_msg += "Провайдер: " + provider_name + "\n\n";
                user_friendly_msg += "Причины:\n";
                user_friendly_msg += "- Бесплатные модели имеют ограничения по количеству запросов\n";
                user_friendly_msg += "- Слишком много запросов за короткое время\n\n";
                user_friendly_msg += "Решения:\n";
                user_friendly_msg += "1. Подождите 5-10 минут и попробуйте снова\n";
                user_friendly_msg += "2. Используйте локальную модель (llama-server)\n";
                user_friendly_msg += "3. Добавьте свой API ключ OpenRouter (платно)\n";

                LOG_ERROR("[OpenRouter] Rate limit exceeded: " + error_msg);

            } else if (error_code == 401) {
                user_friendly_msg = "Ошибка авторизации\n\n";
                user_friendly_msg += "Проверьте API ключ OpenRouter:\n";
                user_friendly_msg += "- Настройки -> OpenRouter -> API Key\n";
                user_friendly_msg += "- Или используйте локальную модель";

                LOG_ERROR("[OpenRouter] Authentication failed: " + error_msg);

            } else if (error_code == 403) {
                user_friendly_msg = "Доступ запрещён\n\n";
                user_friendly_msg += "Возможные причины:\n";
                user_friendly_msg += "- Модель недоступна в вашем регионе\n";
                user_friendly_msg += "- Требуется платная подписка\n\n";
                user_friendly_msg += "Попробуйте другую модель или локальную.";

                LOG_ERROR("[OpenRouter] Access forbidden: " + error_msg);

            } else if (error_code == 404) {
                user_friendly_msg = "Модель не найдена\n\n";
                user_friendly_msg += "Проверьте название модели или выберите другую.";

                LOG_ERROR("[OpenRouter] Model not found: " + error_msg);

            } else if (error_code == 1305) {
                // Zhipu-specific: rate limit exceeded ("该模型当前访问量过大")
                user_friendly_msg = "Превышен лимит запросов (Rate Limit)\n\n";
                user_friendly_msg += "Модель временно перегружена.\n\n";
                user_friendly_msg += "Решения:\n";
                user_friendly_msg += "1. Подождите 1-2 минуты и попробуйте снова\n";
                user_friendly_msg += "2. Используйте другую бесплатную модель (GLM-4.7-Flash)\n";
                user_friendly_msg += "3. Используйте локальную модель (llama-server)";

                LOG_ERROR("[CloudProvider] Rate limit (1305): " + error_msg);

            } else if (error_code >= 500) {
                user_friendly_msg = "Ошибка сервера (" + std::to_string(error_code) + ")\n\n";
                user_friendly_msg += "Проблема на стороне провайдера.\n";
                user_friendly_msg += "Попробуйте позже или используйте другую модель.";

                LOG_ERROR("[OpenRouter] Server error " + std::to_string(error_code) + ": " + error_msg);

            } else {
                user_friendly_msg = "Ошибка API (код: " + std::to_string(error_code) + ")\n\n";
                user_friendly_msg += error_msg;

                LOG_ERROR("[OpenRouter] API error " + std::to_string(error_code) + ": " + error_msg);
            }

            response.error = user_friendly_msg;
            response.success = false;
            return response;
        }

        response.id = data.value("id", "");
        response.model = data.value("model", "");

        if (data.contains("choices") && data["choices"].is_array() && !data["choices"].empty() &&
            data["choices"][0].is_object()) {
            const auto& choice = data["choices"][0];

            /* Нативные вызовы в НЕстриминговом ответе (message.tool_calls).
             *
             * Разбор ДО фолбэка на reasoning: у ход-вызова content пустой
             * BY DESIGN (finish_reason: "tool_calls"), и подставлять туда
             * reasoning_content значило бы выдачу рассуждений за ответ там,
             * где ответ — вызов инструмента. */
            auto absorb_tool_calls = [&response](const json& node) {
                if (!node.contains("tool_calls") || !node["tool_calls"].is_array())
                    return;
                for (const auto& call : node["tool_calls"]) {
                    if (!call.is_object()) continue;
                    NativeToolCall tc;
                    /* index может отсутствовать у провайдера, который
                     * нумерует вызовы "id"-строкой или отдаёт по одному:
                     * каждое значение — от локального счётчика размера. */
                    tc.index = call.value("index", static_cast<int>(response.tool_calls.size()));
                    if (call.contains("id") && call["id"].is_string()) {
                        tc.id = call["id"].get<std::string>();
                    }
                    if (call.contains("function") && call["function"].is_object()) {
                        tc.name = call["function"].value("name", "");
                        /* arguments приходит строкой JSON (OpenAI-совместимо),
                         * но отдельные провайдеры отдают объектом — оба вида
                         * выравниваются в строку: вызывающий разбирает один
                         * формат, а не два. */
                        const auto& args = call["function"].value("arguments", json());
                        if (args.is_string()) {
                            tc.arguments = args.get<std::string>();
                        } else if (args.is_object()) {
                            tc.arguments = args.dump();
                        }
                    }
                    if (tc.name.empty() && tc.arguments.empty()) continue;
                    response.tool_calls.push_back(std::move(tc));
                }
            };
            if (choice.contains("message") && choice["message"].is_object())
                absorb_tool_calls(choice["message"]);
            /* "delta" — на случай провайдера, вернувшего стриминговый формат
             * даже для нестримингового запроса (общая причина ниже). */
            if (choice.contains("delta") && choice["delta"].is_object())
                absorb_tool_calls(choice["delta"]);
            const bool native_calls = !response.tool_calls.empty();

            // Контент может быть строкой, массивом частей (Zhipu/GLM:
            // [{"type":"text","text":"..."}]) либо лежать в delta, если
            // провайдер вернул стриминг-формат даже для нестримингового
            // запроса. Собираем текст из любого варианта.
            std::string text;
            if (choice.contains("message") && choice["message"].contains("content")) {
                text = extract_content_text(choice["message"]["content"]);
            } else if (choice.contains("delta") && choice["delta"].contains("content")) {
                text = extract_content_text(choice["delta"]["content"]);
            }
            // GLM/OpenCode-Zen и пр. reasoning-модели кладут ответ в
            // reasoning_content, оставляя content пустым. Используем его как
            // запасной вариант, иначе ответ кажется пустым.
            bool used_reasoning = false;
            if (text.empty() && !native_calls) {
                auto try_reasoning = [&](const json& msg) -> std::string {
                    if (msg.contains("reasoning_content") &&
                        msg["reasoning_content"].is_string()) {
                        std::string r =
                            msg["reasoning_content"].get<std::string>();
                        if (!r.empty()) used_reasoning = true;
                        return r;
                    }
                    if (msg.contains("reasoning") &&
                        msg["reasoning"].is_string()) {
                        std::string r = msg["reasoning"].get<std::string>();
                        if (!r.empty()) used_reasoning = true;
                        return r;
                    }
                    return "";
                };
                if (choice.contains("message")) {
                    text = try_reasoning(choice["message"]);
                } else if (choice.contains("delta")) {
                    text = try_reasoning(choice["delta"]);
                }
            }
            response.finish_reason = choice.value("finish_reason", "");
            // GLM/OpenCode-Zen и пр. reasoning-модели кладут ответ в
            // reasoning_content, оставляя content пустым. Используем его как
            // запасной вариант — НО только если ответ завершён: при
            // finish_reason="length" content пуст из-за нехватки токенов, а
            // reasoning_content в этом случае — обрезанные рассуждения, а не
            // ответ (подставлять их нельзя).
            if (text.empty() && !native_calls && response.finish_reason != "length") {
                auto try_reasoning = [&](const json& msg) -> std::string {
                    if (msg.contains("reasoning_content") &&
                        msg["reasoning_content"].is_string()) {
                        std::string r =
                            msg["reasoning_content"].get<std::string>();
                        if (!r.empty()) used_reasoning = true;
                        return r;
                    }
                    if (msg.contains("reasoning") &&
                        msg["reasoning"].is_string()) {
                        std::string r = msg["reasoning"].get<std::string>();
                        if (!r.empty()) used_reasoning = true;
                        return r;
                    }
                    return "";
                };
                if (choice.contains("message")) {
                    text = try_reasoning(choice["message"]);
                } else if (choice.contains("delta")) {
                    text = try_reasoning(choice["delta"]);
                }
            }
            response.content = sanitize_response_text(text);
            response.content_from_reasoning = used_reasoning;
        }

        if (response.content.empty() && response.tool_calls.empty() && !data.contains("error")) {
            // Нестандартный/неожиданный ответ: нет контента и нет поля error
            // в обычном формате. Например, OpenCode Zen при HTTP 403 Forbidden
            // возвращает просто {"model":"<id>"}. Формируем понятное сообщение
            // вместо сброса сырого JSON пользователю.
            if (!data.contains("choices")) {
                std::string model_hint = data.value("model", "");
                std::string msg = "Ошибка провайдера: ответ не содержит контент и не является "
                                  "ошибкой в стандартном формате.\n\n";
                if (!model_hint.empty()) {
                    msg += "Модель: " + model_hint + "\n";
                }
                msg += "Возможные причины:\n";
                msg += "- HTTP 403 Forbidden: доступ к модели запрещён (требуется API-ключ, "
                       "либо модель недоступна для вашего ключа/тарифа)\n";
                msg += "- Провайдер вернул нестандартный ответ\n\n";
                msg += "Проверьте API-ключ в настройках облачного провайдера и попробуйте "
                       "другую модель.";
                response.success = false;
                response.error = msg;
                LOG_ERROR("[CloudParser] Нестандартный ответ без контента: " +
                          (json_str.size() > 400 ? json_str.substr(0, 400) : json_str));
                return response;
            }
            LOG_WARNING("[CloudParser] content пуст при успешном парсинге; head: " +
                        (json_str.size() > 400 ? json_str.substr(0, 400) : json_str));
        }

        if (data.contains("usage")) {
            const auto& usage = data["usage"];
            response.prompt_tokens = safe_int(usage, "prompt_tokens", 0);
            response.completion_tokens = safe_int(usage, "completion_tokens", 0);
            response.total_tokens = safe_int(usage, "total_tokens", 0);
        }

        if (data.contains("cost")) {
            response.cost_usd = safe_double(data, "cost", 0.0);
        }

        response.success = true;

    } catch (const json::parse_error& e) {
        const std::string head = json_str.substr(0, 200);
        const auto is_html = [&json_str]() {
            const std::string h = json_str.substr(0, 1024);
            return h.find("<!DOCTYPE html") != std::string::npos ||
                   h.find("<!doctype html") != std::string::npos ||
                   h.find("<html") != std::string::npos ||
                   h.find("<body") != std::string::npos ||
                   h.find("</style>") != std::string::npos ||
                   h.find("<head") != std::string::npos;
        };
        if (is_html()) {
            /* Шлюз вернул HTML-страницу (Cloudflare/Astro, 403/429 или
             * неверный endpoint). Пользователю нужен не «парсинг JSON»,
             * а причина и что проверить. */
            std::string readable = html_to_text(json_str);
            if (readable.size() > 500) readable = readable.substr(0, 500) + "…";
            response.error =
                "Провайдер вернул HTML-страницу вместо JSON.\n\n"
                "Обычно это HTTP 403/429, проверка Cloudflare или неверный "
                "endpoint. Проверьте endpoint и API-ключ облачного "
                "провайдера; если это лимит — подождите минуту.\n\n"
                "Содержание страницы: " + (readable.empty() ? std::string("(страница без текста)") : readable);
            LOG_ERROR("[CloudParser] HTML вместо JSON: " +
                      (json_str.size() > 400 ? json_str.substr(0, 400) : json_str));
        } else {
            response.error = "Ошибка парсинга ответа\n\n";
            response.error += "Не удалось обработать ответ от сервера (обычно это ошибка "
                              "провайдера, а не проблема сети).\n\n";
            if (json_str.find('<') != std::string::npos) {
                std::string readable = html_to_text(json_str);
                if (readable.size() > 500) readable = readable.substr(0, 500) + "…";
                response.error += "Содержание ответа: " +
                                 (readable.empty() ? std::string("(пусто)") : readable) + "\n\n";
            } else {
                response.error += "Тело ответа: " + head + "\n\n";
            }
            response.error += "Детали: " + std::string(e.what());
        }
        response.success = false;
    } catch (const std::exception& e) {
        response.error = "Внутренняя ошибка\n\n";
        response.error += "Произошла непредвиденная ошибка.\n\n";
        response.error += "Детали: " + std::string(e.what());
        response.success = false;
    }

    return response;
}

} // namespace core
} // namespace llama_gui

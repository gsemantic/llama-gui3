#pragma once

#include <string>
#include <vector>
#include <optional>
#include <cstdint>
#include <algorithm>
#include <cctype>

#include "image_part.h"

namespace llama_gui {
namespace core {

/**
 * @brief Информация о модели OpenRouter
 */
struct OpenRouterModel {
    std::string id;                    // Уникальный идентификатор модели (например, "meta-llama/llama-3-8b-instruct")
    std::string name;                  // Отображаемое имя
    std::string provider;              // Провайдер модели
    std::string description;           // Описание модели
    int64_t context_length = 0;        // Размер контекстного окна
    bool is_free = false;              // Бесплатная ли модель
    
    // Цены (в долларах за 1M токенов)
    double prompt_price_usd_per_million = 0.0;
    double completion_price_usd_per_million = 0.0;
    
    // Дополнительные параметры
    std::string topology;              // Тип архитектуры (например, "transformer")
    std::vector<std::string> modality; // Модальности (например, ["text", "image"])
    
    // Для сортировки и фильтрации
    bool operator<(const OpenRouterModel& other) const {
        return name < other.name;
    }
};

/**
 * @brief Ответ API OpenRouter со списком моделей
 */
struct OpenRouterModelsResponse {
    std::vector<OpenRouterModel> models;
    std::string error;
    bool success = false;
};

/**
 * @brief Детальная информация о модели
 */
struct OpenRouterModelDetails {
    std::string id;
    std::string name;
    std::string description;
    std::string provider_name;
    int64_t context_length = 0;
    
    // Цены
    double prompt_price_usd_per_million = 0.0;
    double completion_price_usd_per_million = 0.0;
    
    // Параметры
    std::string architecture;
    std::string instruct_type;
    std::vector<std::string> modality;
    std::vector<std::string> tools;
    
    // Токенизация
    std::string tokenizer;
    
    // Статус
    bool is_free = false;
    std::string status;  // "live", "beta", "deprecated"
    
    std::string error;
    bool success = false;
};

/**
 * @brief Параметры для запроса к OpenRouter API
 */
struct OpenRouterRequestParams {
    std::string model;
    std::string prompt;
    int max_tokens = 1024;
    /* < 0 = «не задано»: поле не уходит в тело запроса, действует дефолт
     * провайдера. Облачные модели бывают со строгими ограничениями
     * (SubQ Savant: temperature обязан быть 1), поэтому локальные
     * sampling-настройки сюда не подставляются. */
    float temperature = -1.0f;
    float top_p = -1.0f;
    int top_k = 40;  // Не используется в OpenRouter API
    bool stream = false;

    // Дополнительные параметры (поддерживаются OpenAI-совместимыми API)
    float presence_penalty = 0.0f;
    float frequency_penalty = 0.0f;

    // Режим размышлений/thinking для поддерживающих моделей (GLM, DeepSeek, o-серия)
    bool reasoning_enabled = false;
    int reasoning_budget = 0;  // Бюджет токенов на reasoning (0 = по умолчанию провайдера)

    /* Агентский запрос (плагин). Даже если tools не переданы (финализация),
     * reasoning_content — это не ответ пользователю: его нельзя подставлять
     * в content, иначе рассуждения смешиваются с финальным текстом. */
    bool agent_mode = false;

    // Системный промпт
    std::string system_prompt;

    /*
     * И12.2: инструменты для нативного вызова.
     *
     * Пустой список — поля в тело запроса не уходят: сервер, который их не
     * понимает, отверг бы запрос, и обычный чат (единственный, который
     * этим классом пользовался до И12.2) сломался бы из-за поля, которого
     * никто не просил.
     */
    struct Tool {
        std::string name;
        std::string description;
        std::string parameters;  /* JSON-схема объекта, строка */
    };
    std::vector<Tool> tools;
    /* "", "auto", "none", "required" */
    std::string tool_choice;
    
    // История диалога (для chat completion)
    /* И14.7: нативный вызов инструмента в реплике ассистента (OpenAI
     * tool_calls). arguments — СЫРАЯ строка. */
    struct MessageToolCall {
        std::string id;
        std::string name;
        std::string arguments;
    };
    struct Message {
        std::string role;  // "system", "user", "assistant", "tool"
        std::string content;
        /* И14.7: «размышление» ассистента (reasoning_content). Пусто —
         * реплика без него, тело запроса собирается как прежде. Уходит
         * только у ассистента и только на облачном пути. */
        std::string reasoning;
        /* И14.7: нативные вызовы ассистента и id для реплики-результата. */
        std::vector<MessageToolCall> tool_calls;
        std::string tool_call_id;
        /* Изображения реплики. Пустой список — реплика текстовая, и тело
         * запроса собирается как прежде. Непустой — content уходит
         * массивом частей OpenAI-формата (см. build_completion_body). */
        std::vector<ImagePart> images;
    };
    std::vector<Message> messages;
};

/**
 * @brief Нативный вызов инструмента из НЕстримингового ответа.
 *
 * Ход, состоящий только из вызова, имеет пустой content
 * (finish_reason: "tool_calls") — без отдельного поля такой ход
 * доходил бы как «успех с пустым текстом», и вызывающий не отличил бы
 * его от ошибки провайдера.
 */
struct NativeToolCall {
    int index = 0;
    std::string id;         // идентификатор провайдера ("call_1"...), может быть пустым
    std::string name;       // имя инструмента
    std::string arguments;  // аргументы вызова — JSON-строка
};

/**
 * @brief Ответ от OpenRouter на запрос генерации
 */
struct OpenRouterCompletionResponse {
    std::string id;
    std::string model;
    std::string content;
    std::string finish_reason;
    /* Текст, взятый из reasoning_content/reasoning, а не из content.
     * Для агента это не ответ: reasoning-модель может потратить весь лимит
     * на размышление и не дойти до вывода. Плагин должен попросить ответ,
     * а не принять обрезок мысли за финал. */
    bool content_from_reasoning = false;

    /* message.tool_calls нестримингового ответа. В стриминге куски вызова
     * идут дельтами и там своё накопление; здесь вызов приходит целиком.
     * Раньше поле не разобиралось вовсе — и любой ход-вызов через
     * не-стриминговый запрос (в т.ч. фолбэк) терялся целиком. */
    std::vector<NativeToolCall> tool_calls;
    
    // Статистика использования
    int prompt_tokens = 0;
    int completion_tokens = 0;
    int total_tokens = 0;
    
    // Стоимость (если доступна)
    double cost_usd = 0.0;
    
    std::string error;
    bool success = false;
};

/**
 * @brief Статус операции
 */
enum class OpenRouterStatus {
    Success,
    NetworkError,
    ApiError,
    AuthError,
    RateLimitError,
    InvalidRequest,
    Timeout
};

/**
 * @brief Информация о лимитах OpenRouter
 */
struct OpenRouterRateLimit {
    int total_requests = 0;        // Всего запросов за период
    int remaining_requests = 0;    // Осталось запросов
    int limit = 50;                // Дневной лимит
    std::string reset_time;        // Время сброса
    bool is_free_tier = true;      // Бесплатный тариф
    
    std::string get_status_text() const {
        if (remaining_requests <= 0) {
            return "Лимит исчерпан";
        } else if (remaining_requests <= 10) {
            return "Мало запросов";
        } else {
            return "Нормально";
        }
    }
};

/**
 * @brief Результат операции с OpenRouter
 */
struct OpenRouterResult {
    OpenRouterStatus status;
    std::string message;
    
    static OpenRouterResult success(const std::string& msg = "OK") {
        return {OpenRouterStatus::Success, msg};
    }
    
    static OpenRouterResult error(OpenRouterStatus s, const std::string& msg) {
        return {s, msg};
    }
};

/**
 * @brief Пресеты цен (USD за 1 000 000 токенов) для популярных моделей.
 *
 * Используются при включённом "auto_price", если модель совпадает по имени.
 * Цены ориентировочные (международные тарифы DashScope/DeepSeek) и могут
 * меняться — их всегда можно переопределить вручную в настройках провайдера.
 * Для бесплатных моделей цена = 0 (расход $0.00).
 *
 * @return true, если для model_id найден пресет цены.
 */
inline bool get_preset_price(const std::string& model_id,
                             double& out_prompt_per_1m,
                             double& out_completion_per_1m) {
    struct Preset { std::string key; double in; double out; };
    static const std::vector<Preset> presets = {
        // --- Qwen (DashScope / Alibaba) ---
        {"qwen-max",           1.60, 4.00},
        {"qwen-plus",          0.40, 1.20},
        {"qwen-turbo",         0.05, 0.15},
        {"qwen3-max",          1.60, 4.00},
        {"qwen3-plus",         0.40, 1.20},
        {"qwen3-turbo",        0.05, 0.15},
        {"qwen3-235b",         0.40, 1.20},
        {"qwen3-32b",          0.10, 0.30},
        {"qwen3-30b",          0.10, 0.30},
        {"qwen3-14b",          0.07, 0.21},
        {"qwen3-8b",           0.03, 0.09},
        {"qwen2.5-72b",        0.40, 1.20},
        {"qwen2.5-32b",        0.20, 0.60},
        {"qwen2.5-14b",        0.10, 0.30},
        {"qwen2.5-7b",         0.05, 0.15},
        {"qwen-long",          0.20, 0.60},
        {"qwen-vl",            0.40, 1.20},
        // --- DeepSeek (через DashScope / напрямую) ---
        {"deepseek-v3",        0.27, 1.10},
        {"deepseek-chat",      0.27, 1.10},
        {"deepseek-r1",        0.55, 2.19},
        {"deepseek-reasoner",  0.55, 2.19},
        {"deepseek-v4",        0.27, 1.10},
        {"deepseek-v4-flash",  0.00, 0.00},   // часто бесплатно в рамках free tier
        {"deepseek-lite",      0.07, 0.28},
        // --- OpenRouter (aggregator) ---
        {"openrouter/auto",    0.00, 0.00},
        {"meta-llama/llama-3.1-8b-instruct", 0.05, 0.08},
        {"meta-llama/llama-3.1-70b-instruct", 0.52, 0.75},
        {"meta-llama/llama-3.1-405b-instruct", 2.00, 3.00},
        {"google/gemma-2-9b-it", 0.03, 0.06},
        {"google/gemma-2-27b-it", 0.15, 0.30},
        {"mistralai/mistral-7b-instruct", 0.05, 0.10},
        {"mistralai/mixtral-8x7b-instruct", 0.30, 0.60},
        {"mistralai/mixtral-8x22b-instruct", 0.60, 1.20},
        {"anthropic/claude-3.5-sonnet", 3.00, 15.00},
        {"anthropic/claude-3-haiku", 0.25, 1.25},
        {"openai/gpt-4o-mini", 0.15, 0.60},
        {"openai/gpt-4o", 2.50, 10.00},
        {"nousresearch/hermes-3-llama-3.1-405b", 2.00, 3.00},
        {"cognitivecomputations/dolphin-2.9.1-llama-3-70b", 0.52, 0.75},
        {"qwen/qwen-2.5-72b-instruct", 0.40, 1.20},
        {"qwen/qwen-2-72b-instruct", 0.40, 1.20},
    };
    std::string m = model_id;
    std::transform(m.begin(), m.end(), m.begin(), ::tolower);
    for (const auto& p : presets) {
        std::string key = p.key;
        std::transform(key.begin(), key.end(), key.begin(), ::tolower);
        if (m.find(key) != std::string::npos) {
            out_prompt_per_1m = p.in;
            out_completion_per_1m = p.out;
            return true;
        }
    }
    return false;
}

} // namespace core
} // namespace llama_gui

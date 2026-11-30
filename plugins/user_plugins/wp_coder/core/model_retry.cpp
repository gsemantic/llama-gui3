/*
 * model_retry.cpp — тело политики повторов вызова модели.
 * Обоснование и числа — в model_retry.h; здесь только код.
 */

#include "model_retry.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace coder {
namespace {

/* Приведение к нижнему регистру: ASCII и кириллица А-Я.
 *
 * Кириллица нужна потому, что тексты отказов наполовину наши («Таймаут
 * LLM-вызова», «Сеть недоступна»), и без неё маркер не находился бы:
 * `ascii_lower` оставлял «Таймаут» как есть, и тест поймал это на первом
 * же прогоне. Границы те же, что в llm_error.cpp: только двухбайтные
 * 0xD0/0xD1, U+0410..U+042F. */
std::string ascii_lower(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    size_t i = 0;
    while (i < in.size()) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        if (c < 0x80) {
            out.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c);
            ++i;
            continue;
        }
        if ((c == 0xD0u || c == 0xD1u) && i + 1 < in.size()) {
            const unsigned char lo = static_cast<unsigned char>(in[i + 1]);
            const unsigned int cp =
                (static_cast<unsigned int>(c & 0x1Fu) << 6) |
                static_cast<unsigned int>(lo & 0x3Fu);
            const unsigned int mapped =
                (cp >= 0x0410u && cp <= 0x042Fu) ? cp + 0x20u : cp;
            out.push_back(static_cast<char>(0xC0u | (mapped >> 6)));
            out.push_back(static_cast<char>(0x80u | (mapped & 0x3Fu)));
            i += 2;
            continue;
        }
        out.push_back(static_cast<char>(c));
        ++i;
    }
    return out;
}

bool has_any(const std::string& hay, const char* const* needles, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (hay.find(needles[i]) != std::string::npos) return true;
    }
    return false;
}

/* Экспонента с потолком, без джиттера. Считается в double, чтобы 2^10 не
 * переполняло int и чтобы потолок оставался точным. */
int exponential_ms(int initial_ms, int cap_ms, int attempt) {
    const double scaled = static_cast<double>(initial_ms) *
                          std::pow(2.0, static_cast<double>(std::max(0, attempt)));
    const double capped = std::min(scaled, static_cast<double>(cap_ms));
    return static_cast<int>(capped);
}

/* Джиттер ±jitter. roll из [0, 1): 0 — нижняя граница, 1 — верхняя. */
int jittered_ms(int base_ms, double jitter, double roll) {
    const double r = std::min(1.0, std::max(0.0, roll));
    const double scaled = static_cast<double>(base_ms) *
                          (1.0 - jitter + 2.0 * jitter * r);
    return static_cast<int>(scaled + 0.5);
}

} // namespace

ModelRetryPolicy::ModelRetryPolicy(ModelRetryConfig config)
    : config_(config) {}

void ModelRetryPolicy::reset() {
    started_ms_ = -1;
    retries_ = 0;
    timeout_retries_ = 0;
    unreachable_retries_ = 0;
}

std::optional<ModelRetryDecision> ModelRetryPolicy::next(
    bool retryable, const std::string& error, int retry_after_ms,
    int64_t now_ms, double roll) {
    if (!retryable) return std::nullopt;

    if (started_ms_ < 0) started_ms_ = now_ms;

    /* Таймаут уже стоил минуты ожидания; общий бюджет растянул бы его на
     * час. Считаем отдельно и после третьего больше не повторяем. */
    if (is_timeout_failure(error)) {
        ++timeout_retries_;
        if (timeout_retries_ > config_.max_timeout_retries) return std::nullopt;
    }

    const bool unreachable = is_unreachable_network_failure(error);

    int delay_ms = 0;
    int attempt = 0;
    if (unreachable) {
        /* Свой бюджет до часа. Общий счётчик повторов НЕ трогаем: короткий
         * обрыв сети не должен съедать запас на 429, который придёт после. */
        if (now_ms - started_ms_ > config_.unreachable_window_ms) return std::nullopt;
        const int base = exponential_ms(config_.unreachable_initial_ms,
                                        config_.unreachable_gap_cap_ms,
                                        unreachable_retries_);
        /* После джиттера снова обрезаем: opencode делает так же, потому что
         * джиттер мог поднять промежуток выше объявленного потолка. */
        delay_ms = std::min(jittered_ms(base, config_.jitter, roll),
                            config_.unreachable_gap_cap_ms);
        attempt = unreachable_retries_ + 2;
        ++unreachable_retries_;
    } else {
        if (retries_ >= config_.max_retries) return std::nullopt;
        const int base = exponential_ms(config_.initial_ms, config_.gap_cap_ms,
                                        retries_);
        delay_ms = jittered_ms(base, config_.jitter, roll);
        attempt = retries_ + 2;
        ++retries_;
    }

    /* Сервер назвал своё время — оно выигрывает у расчётного, но не
     * размывается джиттером (то же правило, что в retry.h). Потолок 15
     * минут: «приходи через шесть часов» — это не повтор, а зависание. */
    if (retry_after_ms >= 0) {
        const int server = std::min(retry_after_ms, config_.retry_after_max_ms);
        delay_ms = std::max(delay_ms, server);
    }

    return ModelRetryDecision{attempt, delay_ms};
}

bool is_unreachable_network_failure(const std::string& error) {
    const std::string low = ascii_lower(error);
    static const char* const kNeedles[] = {
        "enotfound", "eai_again", "enetunreach", "ehostunreach", "enetdown",
        "network is unreachable", "no route to host", "could not resolve",
        "getaddrinfo", "temporary failure in name resolution",
        "name or service not known", "сеть недоступна", "нет маршрута",
    };
    return has_any(low, kNeedles, sizeof(kNeedles) / sizeof(*kNeedles));
}

bool is_timeout_failure(const std::string& error) {
    const std::string low = ascii_lower(error);
    static const char* const kNeedles[] = {
        "timeout", "timed out", "etimedout", "таймаут",
    };
    return has_any(low, kNeedles, sizeof(kNeedles) / sizeof(*kNeedles));
}

} // namespace coder

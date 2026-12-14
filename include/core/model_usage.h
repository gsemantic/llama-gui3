#pragma once

/*
 * model_usage.h — журнал текстовых LLM-вызовов по моделям (R3).
 *
 * Зачем: до маршрутизации в состоянии была ОДНА пара счётчиков
 * (prompt/completion) и одно время, поэтому «сколько стоил fast» и
 * «насколько быстр strong» нельзя было даже спросить. Журнал хранит запись
 * на каждый завершённый ход: модель, роль, токены, время, цену.
 *
 * Потокобезопасность: пишет поток агента (внутри finish() стрима), читает
 * UI-поток. Записи живут в памяти и умирают с процессом: «за сессию» =
 * с запуска приложения.
 *
 * Цена НЕ выдумывается: price_known=false означает «неизвестна», и
 * cost_usd=0 в этом случае не значит «бесплатно».
 */

#include <mutex>
#include <string>
#include <vector>

namespace llama_gui {
namespace core {

struct ModelUsageRecord {
    long long timestamp = 0;  // unix seconds; 0 = заполнить при записи
    std::string provider;
    std::string model;
    std::string role;         // роль запроса (fast/strong/...), если была
    long long prompt_tokens = 0;
    long long completion_tokens = 0;
    double seconds = 0.0;
    /* Токены хотя бы одной стороны — оценка (провайдер не прислал usage). */
    bool estimated = false;
    bool price_known = false;
    double price_in_per_1m = 0.0;
    double price_out_per_1m = 0.0;
    double cost_usd = 0.0;
};

/* Сводка по одной модели: то, что показывает UI. */
struct ModelUsageSummary {
    std::string provider;
    std::string model;
    int calls = 0;
    long long prompt_tokens = 0;
    long long completion_tokens = 0;
    double seconds = 0.0;
    double cost_usd = 0.0;
    bool any_estimated = false;
    bool any_unknown_price = false;
};

class ModelUsageLedger {
public:
    static ModelUsageLedger& instance();

    /* Локальный журнал создаётся в тестах: синглтон делить состояние
     * между проверками нельзя. */
    ModelUsageLedger() = default;
    ModelUsageLedger(const ModelUsageLedger&) = delete;
    ModelUsageLedger& operator=(const ModelUsageLedger&) = delete;

    void record(ModelUsageRecord record);
    std::vector<ModelUsageRecord> snapshot() const;
    /* По одной сводке на пару provider+model, по убыванию стоимости,
     * затем по имени модели. */
    std::vector<ModelUsageSummary> summary_by_model() const;

    double session_cost_usd() const;
    long long prompt_tokens() const;
    long long completion_tokens() const;

    void clear();

private:
    mutable std::mutex mutex_;
    std::vector<ModelUsageRecord> records_;
};

} // namespace core
} // namespace llama_gui

// compaction.h — сжатие истории агента tim_coder.
//
// Зачем отдельный модуль: до него «сжатием» был один порог по символам
// (kMaxMessageChars), который молча вычищал старые результаты инструментов.
// Здесь сжатие — это явная операция с тремя шагами:
//
//   1. результаты инструментов, которые уже не нужны в контексте, уходят в
//      RAG-архив, а в истории остаётся короткая ссылка-локатор;
//   2. старая часть диалога сворачивается в компактную сводку, полный
//      транскрипт которой тоже лежит в архиве;
//   3. хвост последних ходов остаётся нетронутым.
//
// Модуль намеренно НЕ ходит в LLM: сводка детерминированная. Это делает
// сжатие дешёвым, предсказуемым и тестируемым без сети. При этом полный
// текст всегда можно достать через archive_search — то есть «обрезано» не
// означает «потеряно».
#pragma once

#include "json.h"

#include <string>

namespace tim {

struct CompactConfig {
    // Размер окна модели (0 — хост не сообщил).
    long long context_tokens = 0;
    // Резерв под ответ модели (0 — неизвестен).
    long long max_output_tokens = 0;
    // Токены на служебную часть запроса, которой нет в messages: JSON
    // инструментов, обёртки провайдера. Без них бюджет окна занижается,
    // и сжатие срабатывает позже реального предела.
    long long overhead_tokens = 0;
    // Порог срабатывания относительно доступного места (0.5…0.95).
    double threshold = 0.75;
    // Сколько последних пользовательских ходов оставить как есть.
    int keep_recent_turns = 4;
    // Сжать даже ниже порога (например, перед жёстким лимитом сообщений).
    bool force = false;
    // Выключено — сжатие не выполняется вообще.
    bool enabled = true;
    // Писать ли архив (если RAG/каталог данных недоступны, файл всё равно
    // пишется под data_dir, но в индекс не попадает).
    bool archive = true;
    // Запасные пороги для случая, когда окно модели неизвестно.
    long long fallback_trigger_chars = 120000;
    long long fallback_keep_chars = 40000;
};

struct CompactStats {
    bool changed = false;
    // Сжатие вообще запускалось (история была выше порога). Нужно, чтобы
    // метрика отличала попытки от результативных сжатий.
    bool attempted = false;
    // После сжатия контекст опустился ниже порога — цель достигнута.
    bool effective = false;
    bool pruned_tool_results = false;
    bool summarized = false;
    int archived_messages = 0;
    long long tokens_before = 0;
    long long tokens_after = 0;
    std::string archive_id;
    std::string archive_path;
    bool archive_indexed = false;
    std::string error;
};

// Оценка токенов тем же способом, что и в ContextMonitor хоста:
// ASCII ≈ 4 символа/токен, не-ASCII ≈ 2 символа/токен.
long long estimate_tokens(const std::string& text);
long long estimate_tokens(const Json& value);

// Пора ли сжимать (по системному промпту и массиву сообщений).
bool needs_compaction(const Json& messages, const std::string& system_prompt,
                      const CompactConfig& cfg);

// Основная операция. Меняет messages на месте (формат — массив сообщений
// OpenAI). Возвращает статистику: что именно было сделано.
CompactStats compact_messages(Json& messages, const std::string& system_prompt,
                              const CompactConfig& cfg);

// Записать произвольный текст в архив. Возвращает локатор вида
// "<session>:<timestamp>-<n>". Если archive_indexed != nullptr, туда
// кладётся признак «документ попал в RAG-индекс».
std::string archive_text(const std::string& text, const std::string& kind,
                         const std::string& tag, bool* archive_indexed = nullptr);

// Имя RAG-скоупа архива (в него пишет archive_text, из него читает
// инструмент archive_search).
extern const char* kArchiveScope;

} // namespace tim

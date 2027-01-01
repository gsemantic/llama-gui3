#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include "common.h"
#include "config.h"
#include "fetcher.h"
#include "rewriter.h"
#include "scheduler.h"
#include "sink.h"
#include "storage.h"

namespace news_rewriter {

// Команды, отправляемые UI в рабочий поток.
enum class CmdType {
    RunNow,          // обойти все включённые источники
    Stop,            // прервать текущий обход
    ReloadConfig,    // arg = JSON-конфигурация (обновить снапшот)
    DebugForceDue    // тесты/отладка: сделать авто-запуск "пора сейчас"
};

struct Command {
    Command() = default;
    Command(CmdType t, std::string a = {}) : type(t), arg(std::move(a)) {}

    CmdType type = CmdType::RunNow;
    std::string arg;
};

// Компактное состояние задачи для UI (без больших текстов).
struct ArticleStatusView {
    std::string url;
    std::string source;
    std::string title;              // извлечённый заголовок (title_original)
    std::string source_image;       // заглавное изображение (URL из статьи)
    std::int64_t published_at = 0;  // время публикации оригинала (Unix UTC)
    TaskStatus status = TaskStatus::Pending;
    std::string error;
    uint32_t retry_count = 0;
    int seo_score = -1;             // итог SEO-скоркарда (0..100), -1 = не считалось
    std::string seo_issues_text;    // перечень POOR-метрик (из SeoReport::summary)
};

// Снимок состояния воркера, читаемый UI каждый кадр.
struct WorkerState {
    bool worker_active = false;   // поток запущен
    bool running = false;         // идёт обход
    bool scheduled = false;       // расписание включено (schedule_minutes > 0)
    int next_run_in_seconds = -1; // до авто-запуска (-1 = расписание выключено)
    int pending_tasks = 0;
    std::uint64_t last_run_unix = 0;
    std::string last_message;
    int done_count = 0;           // статей обработано успешно (последний обход)
    int error_count = 0;          // статей с ошибкой (последний обход)
    int seo_missing = 0;          // опубликовано без SEO-мета (модель не ответила на SEO)
    int seo_issues = 0;            // статей, чей SEO-скоркард ниже порога (последний обход)
    std::vector<ArticleStatusView> articles;

    // Метрики расхода LLM (кумулятивно за время работы воркера). Оценка, т.к.
    // хостовый llm_complete не возвращает usage: токены ≈ размер/4 байт.
    std::uint64_t llm_total_tokens = 0;        // всего токенов (промпт + ответ)
    std::uint64_t llm_prompt_tokens = 0;       // токены промптов
    std::uint64_t llm_completion_tokens = 0;   // токены ответов LLM
    int llm_calls = 0;                         // число вызовов LLM
    double llm_seconds = 0.0;                  // суммарное время вызовов (с)
    double llm_tokens_per_sec = 0.0;           // средняя скорость (ток/с)

    // Режим предпросмотра (разведки): воркер ждёт решения пользователя по
    // извлечённому варианту. UI показывает фото+текст и кнопки «Одобрить» /
    // «Пересчитать».
    bool proposal_active = false;
    struct ProposalView {
        std::string source_url;     // источник (страница для разведки)
        std::string title;          // извлечённый заголовок
        std::string image;          // ссылка на фото (обложка)
        std::string body_preview;   // первые N символов текста
        int candidate_index = 0;    // какой вариант из N
        int candidate_total = 0;
    } proposal;
};

// Рабочий поток: очередь команд + конвейер fetch→extract→rewrite→sink.
// ImGui и host-настройки вызываются ТОЛЬКО в main-потоке; worker работает
// с собственными снапшотами конфига и состояния.
class Worker {
public:
    using LogFn = std::function<void(const std::string&)>;

    // Решение пользователя по предложенному варианту извлечения (режим
    // предпросмотра). Approve — использовать этот вариант; Reject — пересчитать
    // (следующий вариант извлечения).
    enum class ProposalResp { None, Approve, Reject };

    Worker();
    ~Worker();

    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    bool start();
    void post(Command cmd);
    void set_config(const Config& cfg);   // main-поток: обновить снапшот
    Config get_config() const;
    WorkerState snapshot() const;
    // Последние сообщения воркера (кольцевой буфер) — для диагностики
    // из агента/tim_helper: почему источник пропущен, что делал обход.
    std::vector<std::string> recent_logs(std::size_t n = 50) const;
    void set_log_callback(LogFn cb);      // main-поток: перенаправление в host log
    void set_fetcher(std::unique_ptr<IFetch> fetcher);  // тесты: подмена загрузчика
    void set_llm(LlmFn llm);              // main-поток: рерайт (только worker)
    void set_data_dir(const std::string& data_dir);  // main: корень Storage
    void set_cloud_checker(std::function<bool()> cb); // main: определение облачной модели
    void set_retry_policy(const RetryPolicy& retry);  // тесты: ретраи без пауз
    void set_llm_retry_policy(const RetryPolicy& retry);  // тесты: ретраи LLM без пауз
    void debug_force_schedule_due();      // тесты: авто-запуск немедленно
    void stop_and_join();
    void reset_token_metrics();           // сброс метрик расхода LLM (UI)

    // Режим предпросмотра: ответ пользователя на предложенный вариант
    // извлечения (вызывается из main-потока, UI).
    void proposal_reply(ProposalResp r);

private:
    void loop();
    void process_run(const Config& cfg);
    // Возвращает true, если источник обработан до конца (или сбой постоянный);
    // false — повторяемый сбой (сеть/таймаут), caller выполняет retry.
    bool process_source(const Config& cfg, const SourceConfig& src, uint32_t retries);
    // Рерайт статьи через LLM с ретраями (как в чате: до 3 попыток). Возвращает
    // false, если все попытки исчерпаны (a.error — текст последней ошибки).
    bool rewrite(Article& a, const Config& cfg);
    bool export_article(const Config& cfg, Article& a);  // рерайт + Sink
    bool sleep_interruptible(const std::chrono::seconds& delay);
    void remove_stale_source_error(const std::string& url);
    void log(const std::string& msg);
    void set_status(const Article& a, const std::string& msg);

    // Режим предпросмотра (разведки) для type="page": извлекает несколько
    // вариантов текста/фото, предлагает их пользователю по одному; при
    // одобрении — экспортирует выбранный вариант. Возвращает true, если статья
    // успешно одобрена и обработана (или отменено без ошибки); false — не удалось
    // извлечь ни одного варианта / пользователь отклонил все.
    bool recon_and_confirm(const Config& cfg, const SourceConfig& src,
                           const std::string& html);
    // Загрузка/сохранение «обученной» стратегии извлечения по хосту (чтобы
    // повторный предпросмотр для того же сайта сразу предлагал одобренный ранее
    // вариант). Файл: <data_dir>/news_rewriter/preview_schemas.json.
    void load_learned();
    void save_learned();
    std::string truncate(const std::string& s, std::size_t n);

    std::thread thread_;
    mutable std::mutex queue_mutex_;
    std::condition_variable cv_;
    std::queue<Command> queue_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> cancel_{false};
    std::atomic<bool> thread_done_{false};

    mutable std::mutex data_mutex_;
    Config config_;
    std::deque<std::string> recent_logs_;  // кольцевой буфер логов воркера
    WorkerState state_;
    std::vector<Article> pipeline_;       // полные данные конвейера
    LogFn log_callback_;
    std::unique_ptr<IFetch> fetcher_;
    LlmFn llm_;
    std::atomic<bool> is_cloud_model_{false}; // облачная модель => без искусственной обрезки контекста
    std::function<bool()> cloud_checker_;      // определение облачности (из main-потока/хоста)
    // Роли (системные промпты) — собираются ОДИН раз в начале обхода
    // (process_run) и переиспользуются для всех статей, чтобы не пересобирать
    // и не переотправлять модели идентичные инструкции (промпт-роль).
    std::string role_rewrite_;
    std::string role_seo_;
    std::string role_seo_refine_;  // Phase 3: LLM-доводка (фидбек-скоркард)
    std::string role_combined_;
    std::string role_taxonomy_;    // перевод таксономии (рубрики/теги → русский)
    std::chrono::milliseconds llm_call_interval_{1000};  // пауза между вызовами LLM
    RetryPolicy retry_policy_;            // только backoff-задержки (max_retries — из конфига)
    RetryPolicy llm_retry_policy_;        // ретраи рерайта: 1 + max_retries попыток, backoff
    std::string data_dir_;                // корень Storage (из path_data_dir хоста)
    Storage storage_;
    Scheduler scheduler_;                 // только worker-поток
    std::atomic<int> run_seo_missing_{0}; // статей без SEO в текущем обходе
    // SEO-скоркард ниже порога (аналог seo_missing для Phase 6).
    std::atomic<int> run_seo_issues_{0};
    // SEO отключён на остаток обхода из-за rate-limit (чтобы не долбить
    // облако повторными SEO-вызовами и не расходовать квоту).
    std::atomic<bool> seo_skipped_{false};

    // Метрики расхода LLM: накопляются из обёртки llm_ (атомарно, т.к. вызовы
    // идут из рабочего потока, а чтение — из main при snapshot()).
    std::atomic<std::uint64_t> llm_total_tokens_{0};
    std::atomic<std::uint64_t> llm_prompt_tokens_{0};
    std::atomic<std::uint64_t> llm_completion_tokens_{0};
    std::atomic<int> llm_calls_{0};
    std::atomic<std::uint64_t> llm_microseconds_{0};  // суммарное время вызовов (мкс)

    // Канал ответа на предложенный вариант (режим предпросмотра). Отдельный от
    // очереди команд, чтобы не конфликтовать с RunNow/Stop/ReloadConfig.
    std::mutex proposal_mutex_;
    std::condition_variable proposal_cv_;
    ProposalResp proposal_response_ = ProposalResp::None;

    // «Обученная» стратегия извлечения по хосту: host → id стратегии, которую
    // пользователь одобрил в режиме предпросмотра. Позволяет при повторном
    // предпросмотре того же сайта сразу предлагать правильный вариант.
    std::map<std::string, int> learned_strategy_;
};

} // namespace news_rewriter

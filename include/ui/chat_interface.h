#pragma once

#include <memory>
#include <string>
#include <vector>
#include <deque>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include "core/llama_interface.h"
#include "core/openrouter_client.h"
#include "core/state_manager.h"
#include "core/settings.h"
#include "core/rag_manager.h"
#include "core/context_monitor.h"
#include "core/context_compressor.h"

// Forward declarations
struct ImGuiInputTextCallbackData;
namespace llama_gui { namespace core { class ModelManager; } }
namespace llama_gui { namespace ui { class RagInterface; class FileDialogManager; } }
namespace llama_gui { namespace plugin { class PluginManager; } }

namespace llama_gui {
namespace ui {

using llama_gui::core::Settings;
using llama_gui::core::StateManager;
using llama_gui::core::LlamaInterface;
using llama_gui::core::ChatMessage;
using llama_gui::core::RagChunk;

// Forward declarations for types from llama_interface.h
namespace core {
    struct ChatCompletionRequest;
    using StreamCallback = std::function<void(const std::string& content, bool is_final)>;
}

// UTF-8 validation function (used in chat_input_handling.cpp)
std::string validate_and_fix_utf8(const std::string& input);

/**
 * Chat interface component for handling conversations
 * Supports message display, input, streaming responses, and file attachments
 */
class ChatInterface {
public:
    ChatInterface(StateManager& state_manager, Settings& settings, LlamaInterface& llama_interface);
    ~ChatInterface();

    // Main rendering
    void render(bool* visible = nullptr);

    // Message management
    void add_user_message(const std::string& content);
    void add_assistant_message(const std::string& content);
    void update_last_message(const std::string& content);

    // Отправка сообщения программно (как если бы ввёл пользователь).
    // Используется системой плагинов (host API chat_send_message).
    bool submit_message(const std::string& content);

    /* --- Вопрос агента прямо в ленте чата ---
     *
     * host_dialog_input для не-парольных запросов приходит сюда вместо
     * модального окна: вопрос рисуется в чате, нумерованные варианты
     * становятся кнопками, свой ответ набирается в поле под вопросом.
     * callback вызывается РОВНО один раз из UI-потока: с ответом или ""
     * при отмене. Потокобезопасно (зовётся из потока агента). */
    bool show_inline_prompt(const std::string& title,
                            const std::string& message,
                            const std::string& default_value,
                            std::function<void(const std::string&)> callback);
    // Есть ли неотвеченный вопрос (блокирует отправку новых сообщений).
    bool has_inline_prompt() const;
    // Ответить "" на все вопросы (кнопка «Остановить»): агент не должен
    // висеть в ожидании диалога после отмены хода.
    void cancel_inline_prompts();

    // File attachments
    void add_file_attachment(const std::string& file_path);
    void remove_attachment(size_t index);
    const std::vector<std::string>& get_attachments() const { return attachments_; }
    void set_attachments(const std::vector<std::string>& attachments);
    
    // Attachment contents access
    const std::unordered_map<std::string, std::string>& get_attachment_contents() const { return attachment_contents_; }
    void clear_attachment_contents() { attachment_contents_.clear(); }
    std::string build_attachments_context() const;  // Построение контекста из всех файлов

    /* --- Изображения-вложения (мультимодальность) ---
     *
     * Отдельный список, а не ещё одна карта: у текстового вложения есть
     * ОДНО представление для модели — его содержимое внутри промпта, а у
     * изображения ДВА, и они нужны разным адресатам. Локальному серверу и
     * облаку уходит data-URL в структуре реплики, а тексту в промпте
     * остаётся имя файла — иначе бинарный дамп PNG уехал бы модели как
     * текст (ровно то, что делал add_file_attachment до этой правки).
     *
     * Порядок совпадает с attachments_: оба списка наполняются одним
     * проходом add_file_attachment, и рассинхронизация означала бы, что
     * картинка прикрепилась к чужой реплике. */
    /* Собирает изображения В ПОРЯДКЕ attachments_, а не в порядке
     * хранения: карта ключей не упорядочена, и «порядок вложений» иначе
     * означал бы «порядок хешей». Порядок здесь виден человеку (список
     * вложений под полем ввода) и модели (картинки идут в реплике
     * именно в этом порядке). */
    std::vector<llama_gui::core::ImagePart> get_attachment_images() const;
    void clear_attachment_images() { attachment_images_.clear(); }
    /* Есть ли среди вложений хоть одно изображение. Отдельный предикат, а
     * не `!empty()` по месту: решение «уходит ли реплика массивом частей»
     * принимается в трёх местах (локальный чат, облако, агент), и три
     * копии условия разъехались бы на первой же правке. */
    bool has_image_attachments() const { return !attachment_images_.empty(); }

    // Model load callback - вызывается когда модель не загружена при отправке запроса
    using ModelLoadRequestCallback = std::function<void(const std::string& pending_query)>;
    void set_model_load_request_callback(ModelLoadRequestCallback callback);
    
    // Model loading state access
    std::string get_pending_query_for_loading() const { return pending_query_for_loading_; }
    void clear_pending_query_for_loading() { pending_query_for_loading_.clear(); }

    // Input handling
    bool is_input_focused() const { return input_focused_; }
    void focus_input() { input_focused_ = true; }
    void unfocus_input() { input_focused_ = false; }
    void set_input_text(const std::string& text);

    // Перехват команд агентов из поля ввода (текст, начинающийся с '/').
    // Если обработчик возвращает true — сообщение считается обработанным
    // агентом и не отправляется в LLM.
    using AgentCommandHandler = std::function<bool(const std::string&)>;
    void set_agent_command_handler(AgentCommandHandler handler) {
        agent_command_handler_ = std::move(handler);
    }

    // Conversation title generation
    static std::string generate_conversation_title(const std::string& message_content, size_t max_length = 30);

    // Input selection accessors for callback
    int get_input_cursor_pos() const { return input_cursor_pos_; }
    int get_input_selection_start() const { return input_selection_start_; }
    int get_input_selection_end() const { return input_selection_end_; }
    const std::string& get_input_selected_text() const { return input_selected_text_; }
    void set_input_cursor_pos(int pos) { input_cursor_pos_ = pos; }
    void set_input_selection_start(int start) { input_selection_start_ = start; }
    void set_input_selection_end(int end) { input_selection_end_ = end; }
    void set_input_selected_text(const std::string& text) { input_selected_text_ = text; }

    // RAG methods
    void set_rag_manager(llama_gui::core::RagManager* rag_manager) { 
        rag_manager_ = rag_manager;
        context_compressor_.set_rag_manager(rag_manager);
    }
    void enable_rag(bool enable) {
        rag_enabled_ = enable;
        settings_.rag().enable_rag = enable;
    }
    bool is_rag_enabled() const { return rag_enabled_; }
    void set_window_manager(class WindowManager* wm) { window_manager_ = wm; }
    void set_plugin_manager(class llama_gui::plugin::PluginManager* pm) { plugin_manager_ = pm; }
    std::string process_with_rag(const std::string& user_input, bool use_cache = true);
    void cache_current_interaction(const std::string& query, const std::string& response);

    // Context extension methods
    void enable_context_compression(bool enable) { context_compression_enabled_ = enable; }
    bool is_context_compression_enabled() const { return context_compression_enabled_; }
    llama_gui::core::ContextStats get_context_stats() const { return context_monitor_.get_stats(); }
    int get_max_context_size() const { return settings_.chat().n_ctx; }
    
    // RAG Prompt Caching - кэширование на основе полного промпта (вопрос + контекст)
    bool check_rag_prompt_cache(const std::string& rag_prompt, std::string& cached_response);
    void update_rag_prompt_cache(const std::string& rag_prompt, const std::string& response, int tokens);

    // Model manager access
    void set_model_manager(llama_gui::core::ModelManager* model_manager) { model_manager_ = model_manager; }
    void set_is_model_loading(std::atomic<bool>* is_loading) { is_model_loading_ = is_loading; }
    bool is_model_loading() const { return is_model_loading_ && is_model_loading_->load(); }
    void set_server_ready(bool ready) { server_ready_ = ready; }
    bool is_server_ready() const { return server_ready_; }

    // RagInterface access for mini indicator
    void set_rag_interface(RagInterface* rag_interface) { rag_interface_ = rag_interface; }

    // Диалоги выбора файлов идут через FileDialogManager (встроенный пикер — основной путь)
    void set_file_dialog_manager(FileDialogManager* mgr) { file_dialog_manager_ = mgr; }
    
    // Model loading progress access (для отображения в чате)
    void set_model_load_progress(float* progress) { model_load_progress_ = progress; }
    void set_model_load_status(std::string* status) { model_load_status_ = status; }

    // Streaming control
    bool is_streaming() const { return streaming_active_; }
    void start_streaming();
    void stop_streaming();

    // Performance metrics (скорость, токены и т.д.) для отображения в статусной строке
    struct PerformanceMetrics {
        double response_time_seconds = 0.0;
        int tokens_generated = 0;
        double tokens_per_second = 0.0;
        int remaining_context = 0;
        int total_context = 0;
        int context_used = 0;  // Tokens used by conversation history + generated tokens
        std::chrono::steady_clock::time_point start_time;
        std::chrono::steady_clock::time_point end_time;
        bool is_measuring = false;
    };
    const PerformanceMetrics& get_performance_metrics() const { return current_metrics_; }

    /** Сбросить метрики производительности (токены, скорость, время).
     *  Нужен, когда начинается новая сессия или переключается режим:
     *  без сброса строка состояния показывает токены от прошлой генерации,
     *  хотя реальной генерации уже нет. */
    void reset_performance_metrics();

    // Обновить метрики производительности из вызова LLM агента-плагина
    // (Tim Coder и др.), чтобы строка состояния в режиме агента показывала
    // реальные цифры, как в Normal-режиме.
    void update_performance_metrics_from_agent(int prompt_tokens, int completion_tokens, double elapsed_seconds);

    // Settings access
    const Settings& get_settings() const { return settings_; }

    /* Установить режим агента по имени (для команд/CLI без GUI). */
    void set_active_agent_mode(const std::string& name);

    /** Колбэк при смене режима агента. Вызывается из set_active_agent_mode()
     *  и при переключении через комбобокс. */
    using AgentModeCallback = std::function<void(const std::string& mode_name)>;
    void set_agent_mode_changed_callback(AgentModeCallback cb) {
        agent_mode_changed_callback_ = std::move(cb);
    }

    /** Имя активного режима агента. Пустая строка = Normal-режим. */
    std::string get_active_agent_mode_name() const;

    /**
     * @brief Переключить активную беседу в соответствии с текущим режимом агента.
     * Вызывается после смены агента или загрузки сессии.
     * Находит первую беседу, принадлежащую текущему агенту, и делает её активной.
     * Если подходящей беседы нет — создаёт новую.
     */
    void switch_to_agent_conversation();

    /* Состояние активного режима агента-плагина.
     *
     * Нужно и индикатору ожидания в чате, и нижней строке состояния.
     * Плагинный агент работает в своём цикле и не обновляет хостовые
     * метрики (токены/ток-в-секунду), поэтому без этих данных в статусной
     * строке оставались бы цифры прошлой обычной генерации — то есть
     * строка показывала бы не то, что происходит сейчас. */
    struct ActiveAgentInfo {
        bool active = false;
        bool busy = false;
        std::string display_name;
        std::string current_model; /* модель/роль, которую агент использует сейчас */
    };
    ActiveAgentInfo get_active_agent_info() const;

private:
    void render_message_list();
    void render_input_area();
    void render_attachments();
    void render_typing_indicator();
    void render_rag_mini_indicator();
    void render_agent_mode_selector();
    void render_inline_prompt();

    void send_message();
    void send_message_via_openrouter();
    void send_message_to_agent(const std::string& message);
    /* Построить список мета-инструментов handoff: по одному на каждый
     * зарегистрированный агент-режим. Используется Normal-чатом, чтобы
     * модель могла передать управление агенту без дублирования инструментов. */
    std::vector<llama_gui::core::ToolSpec> build_handoff_tools() const;
    /* Выполнить handoff: переключить режим и отправить задачу новому агенту.
     * auto_confirm берётся из настроек (по умолчанию true). */
    void execute_handoff(const std::string& target_mode,
                        const std::string& task,
                        const std::string& reason);
    void clear_input();

    /* Восстановить в поле ввода предыдущее сообщение пользователя и так
     * листать назад по всей беседе. */
    void recall_previous_user_message();
    void process_pending_responses();

public:
    /** Прокрутить ленту чата к последнему сообщению.
     *  Использует deferred-запрос (pending_scroll_), чтобы сработать
     *  внутри MessagesScroll, а не в текущем окне (InputArea). */
    void scroll_to_bottom();
    /** Прокрутить ленту чата к первому сообщению. */
    void scroll_to_top();

    /** Заменить историю активной беседы на переданный JSON-массив.
     *  history_json — строка вида
     *    [{"role":"user","content":"..."},{"role":"assistant","content":"..."}]
     *  Системные сообщения и пустые строки пропускаются.
     *  После замены лента прокручивается к последнему сообщению.
     *  Возвращает true при успехе. */
    bool inject_history(const std::string& history_json);

    /** Потокобезопасная очередь события агента для доставки в UI.
     *  Вызывается из фонового потока агента (host_agent_mode_push_event).
     *  Событие будет обработано на следующем кадре через process_pending_responses(). */
    void enqueue_pending_response(const std::string& content);

    /** То же для сгенерированного изображения: путь к файлу и подпись.
     *  Из фонового потока агента (host_agent_mode_push_image). */
    void enqueue_pending_image(const std::string& path, const std::string& caption);

private:

    // Callback for streaming responses
    void on_stream_chunk(const std::string& chunk, bool is_final);
    static void streaming_callback(void* user_data, const std::string& chunk, bool is_final);

    // UI state
    char input_buffer_[4096];
    bool input_focused_ = false;
    /* Какое сообщение пользователя сейчас восстановлено в поле ввода
     * (индекс в messages активной беседы). -1 — поле не из истории.
     * Вместе с id беседы нужно, чтобы повторное нажатие шло к более
     * раннему сообщению, а смена беседы начинала листание заново. */
    int recalled_user_message_index_ = -1;
    std::string recalled_conversation_id_;
    bool recall_focus_requested_ = false;
    bool streaming_active_ = false;
    bool generation_stopped_ = false;       // Генерация прервана пользователем
    bool processing_rag_document_ = false;  // Флаг обработки RAG документа
    std::string current_stream_content_;
    std::string selected_text_; // For storing selected text from messages
    std::string input_selected_text_; // For storing selected text in input field
    int input_cursor_pos_ = 0;
    int input_selection_start_ = 0;
    int input_selection_end_ = 0;
    std::vector<std::string> attachments_;
    std::unordered_map<std::string, std::string> attachment_contents_;  // Содержимое файлов
    /* Изображения-вложения, ключ — ПУТЬ к файлу.
     *
     * Карта, а не вектор, ровно по одной причине: у вложения есть
     * идентификатор, по которому его снимают («×» рядом с именем файла), и
     * по которому его и надо находить. Вектор заставлял бы искать по
     * несуществующему полю или снимать «последнее добавленное» — то есть
     * работающий только пока вложения снимают с конца.
     *
     * Хранится готовый data-URL: кодирование делается ОДИН раз при
     * прикреплении, а не на каждый запрос. Картинка на 2 МБ — это 2.7 МБ
     * base64, и пересобирать их на каждом шаге агента (десятки шагов на
     * задачу) значило бы платить за одну и ту же работу заново. */
    std::unordered_map<std::string, llama_gui::core::ImagePart> attachment_images_;

    // Thread synchronization
    std::mutex streaming_mutex_;

    // Callbacks
    ModelLoadRequestCallback model_load_request_callback_;

    // Перехватчик команд агентов (текст, начинающийся с '/'). Если возвращает
    // true — сообщение обработано агентом и не отправляется в LLM.
    AgentCommandHandler agent_command_handler_;

    // Pending query during model loading
    std::string pending_query_for_loading_;

    // Async response handling
    struct PendingResponse {
        std::string content;
        std::string conversation_id;
        /* Непусто — это не текст, а картинка: path + caption. Поля
         * добавлены в конец, поэтому старые агрегаты {content, id}
         * продолжают работать. */
        std::string image_path;
        std::string image_caption;
    };
    std::vector<PendingResponse> pending_responses_;
    std::mutex pending_responses_mutex_;

    /* Очередь вопросов агента. Заполняется из потока агента
     * (show_inline_prompt), разбирается в UI-потоке: только он читает
     * active_inline_prompt_ и редактирует буфер ввода. */
    struct InlinePrompt {
        unsigned long long id = 0;
        std::string title;
        std::string message;
        std::vector<std::string> options;
        char input_buf[1024] = {0};
        std::function<void(const std::string&)> callback;
    };
    std::deque<InlinePrompt> inline_prompt_queue_;
    mutable std::mutex inline_prompt_mutex_;
    InlinePrompt active_inline_prompt_;
    bool has_active_inline_prompt_ = false;
    bool inline_prompt_scroll_ = false; // прокрутить к вопросу при появлении
    unsigned long long next_inline_prompt_id_ = 0;

    // References to core components
    StateManager& state_manager_;
    Settings& settings_;
    LlamaInterface& llama_interface_;
    // Активный облачный клиент (для прерывания генерации кнопкой "Стоп").
    // Устанавливается перед началом облачного стриминга, сбрасывается по завершении.
    std::shared_ptr<llama_gui::core::OpenRouterClient> active_cloud_client_;
    llama_gui::core::ModelManager* model_manager_ = nullptr;  // Model manager access
    std::atomic<bool>* is_model_loading_ = nullptr;  // Флаг загрузки модели
    bool server_ready_ = false;  // Сервер готов и модель загружена
    float* model_load_progress_ = nullptr;  // Прогресс загрузки
    std::string* model_load_status_ = nullptr;  // Статус загрузки

    // RAG components
    llama_gui::core::RagManager* rag_manager_ = nullptr;
    RagInterface* rag_interface_ = nullptr;
    bool rag_enabled_ = false;

    // File dialogs
    FileDialogManager* file_dialog_manager_ = nullptr;

    // Window manager for dock support
    class WindowManager* window_manager_ = nullptr;

    // Plugin manager (for agent modes)
    class llama_gui::plugin::PluginManager* plugin_manager_ = nullptr;

    /* Уже сообщали, что модель не поддерживает инструменты (handoff). */
    bool handoff_tools_rejected_noted_ = false;
    int active_agent_mode_index_ = -1;  // -1 = Normal, >=0 = plugin agent mode
    AgentModeCallback agent_mode_changed_callback_;

    // Context extension components
    llama_gui::core::ContextMonitor context_monitor_;
    llama_gui::core::ContextCompressor context_compressor_;
    bool context_compression_enabled_ = true;
    
    // Scroll position tracking
    bool auto_scroll_ = true;
    float scroll_to_message_id_ = -1.0f;

    /* Запрос прокрутки, который выполняется ВНУТРИ дочернего окна
     * MessagesScroll. 0 — ничего, 1 — в начало, 2 — в конец.
     *
     * Отдельная переменная, а не прямой вызов ImGui::SetScrollY() из
     * обработчика кнопки: кнопки рисуются в InputArea (это ДРУГОЕ
     * дочернее окно), и SetScrollY там прокрутил бы поле ввода, а не
     * ленту сообщений. Запрос забирает render_message_list(), у которого
     * MessagesScroll — текущее окно. */
    int pending_scroll_ = 0;
    /* Индекс сообщения, к которому надо прокрутить ленту (>=0).
     * Выполняется в render_message_list() через SetScrollHereY: смещение
     * сообщения известно только после раскладки, а кнопка/хоткей живут в
     * InputArea — там прокручивалось бы поле ввода. */
    int pending_scroll_message_index_ = -1;
    /* Позиции сообщений (Y в документе ленты) и текущая прокрутка,
     * записанные на последнем кадре. Нужны, чтобы кнопка в InputArea
     * нашла предыдущее сообщение пользователя: сама лента уже отрисована
     * и её ScrollY отсюда не прочитать. */
    std::vector<float> message_offsets_;
    float messages_scroll_y_ = 0.0f;
    /* Высота нижней области чата (extras агента + поле ввода), заданная
     * перетаскиванием границы мышью. 0 — автоматически по содержимому.
     *
     * Общий размер окна при этом не меняется: двигается только граница
     * между лентой сообщений и нижней областью. Значение живёт в объекте
     * чата, поэтому перетаскивание переживает перерисовку кадра. */
    float input_region_height_ = 0.0f;
    /* Высота нижней области на текущем кадре и высота extras агента на
     * прошлом. Нужны, чтобы граница стартовала с фактического положения и
     * чтобы лента не залезала под extras. */
    float bottom_region_height_current_ = 0.0f;
    float measured_extras_height_ = 0.0f;
    float chat_content_avail_y_ = 0.0f;
    /* Позиция прокрутки, сохранённая ДО сворачивания окна чата.
     *
     * Когда окно чата сворачивается (или приложение уходит в свёрнутое
     * состояние), ImGui пересчитывает размеры с нулевой областью, и
     * CalcNextScrollFromScrollTargetAndClamp() зажимает Scroll до
     * ScrollMax (то есть до нуля). После разворачивания ползунок
     * оказывался в самом верху. Своё значение переживает кадр с нулевым
     * DisplaySize, потому что мы его сохраняем САМИ, а не полагаемся на
     * состояние окна ImGui. */
    float saved_scroll_y_ = 0.0f;
    bool scroll_restore_pending_ = false;

    // Режим выделения части текста сообщения: сообщение selectable_message_index_
    // из беседы selectable_conversation_id_ рендерится как readonly
    // InputTextMultiline (выделение мышью + Ctrl+C). Остальные — TextWrapped,
    // поэтому нагрузка не растёт: существует максимум один такой виджет.
    int selectable_message_index_ = -1;
    std::string selectable_conversation_id_;
    std::vector<char> selectable_buffer_;  // Копия текста, заполняется при активации
    bool selectable_focus_requested_ = false;  // Автофокус на кадр после активации
    bool select_menu_open_prev_ = false;       // Контекстное меню было открыто в прошлом кадре
    void exit_message_select_mode();

    PerformanceMetrics current_metrics_;
    void update_performance_metrics(const std::string& content, bool is_final);
    void render_performance_metrics();
    void render_model_usage_summary();

    // Prompt Caching - кэширование идентичных запросов
    struct PromptCacheEntry {
        std::string response;
        int tokens_saved = 0;
        std::chrono::steady_clock::time_point created_at;
        int hit_count = 0;  // Сколько раз было использовано
    };

    // Статистика кэширования
    struct TokenCacheStats {
        int total_requests = 0;           // Всего запросов
        int prompt_cache_hits = 0;        // Попаданий в prompt cache
        int rag_cache_hits = 0;           // Попаданий в RAG cache
        int total_tokens_generated = 0;   // Сгенерировано токенов
        int total_tokens_saved = 0;       // Сэкономлено токенов
        std::chrono::steady_clock::time_point session_start;

        // Расход облачного провайдера (USD)
        double total_cost_usd = 0.0;      // Накопленный расход за сессию
        double last_cost_usd = 0.0;       // Расход последнего запроса
        int last_prompt_tokens = 0;       // prompt_tokens последнего запроса
        int last_completion_tokens = 0;   // completion_tokens последнего запроса

        double get_cache_hit_rate() const {
            if (total_requests == 0) return 0.0;
            return 100.0 * (prompt_cache_hits + rag_cache_hits) / total_requests;
        }

        double get_token_savings_rate() const {
            int total = total_tokens_generated + total_tokens_saved;
            if (total == 0) return 0.0;
            return 100.0 * total_tokens_saved / total;
        }
    };

    TokenCacheStats cache_stats_;

    // Prompt cache методы
    std::unordered_map<size_t, PromptCacheEntry> prompt_cache_;  // hash → entry
    mutable std::shared_mutex prompt_cache_mutex_;
    
    bool check_prompt_cache(const std::string& prompt, std::string& cached_response);
    void update_prompt_cache(const std::string& prompt, const std::string& response, int tokens);
    void reset_cache_stats();
    size_t compute_prompt_hash(const std::string& prompt);
    
    // UI methods for cache statistics
    void render_cache_stats(bool* visible);

    // Text formatting cache for performance optimization
    struct CachedMessage {
        std::string original_content;
        std::string* formatted_content_pooled = nullptr;
        size_t content_hash;
        std::chrono::steady_clock::time_point last_used;
    };

    std::unordered_map<std::string, std::vector<CachedMessage>> message_cache_; // conversation_id -> cached messages
    mutable std::shared_mutex cache_mutex_; // OPTIMIZATION: shared_mutex for read/write separation

    // Cache management
    std::string get_cached_formatted_text(const std::string& conversation_id, size_t message_index, const std::string& content);
    void invalidate_cache_for_conversation(const std::string& conversation_id);
    void cleanup_old_cache_entries();
    static size_t compute_content_hash(const std::string& content);

    // Memory pooling for performance optimization
    // OPTIMIZATION: Use shared_mutex and pre-allocated pool
    struct StringPool {
        std::vector<std::string> pool;
        mutable std::shared_mutex pool_mutex;

        StringPool() {
            // OPTIMIZATION: Pre-allocate pool with reasonable size
            pool.reserve(32);
            for (int i = 0; i < 16; ++i) {
                pool.emplace_back();
                pool.back().reserve(256); // Pre-reserve reasonable capacity
            }
        }

        std::string* acquire(size_t min_capacity = 0) {
            // OPTIMIZATION: Try read-only fast path first
            {
                std::shared_lock<std::shared_mutex> read_lock(pool_mutex);
                for (auto& str : pool) {
                    if (str.capacity() >= min_capacity && str.empty()) {
                        return &str;
                    }
                }
            }
            
            // Need to create new string - acquire write lock
            std::unique_lock<std::shared_mutex> write_lock(pool_mutex);
            
            // Double-check after acquiring write lock
            for (auto& str : pool) {
                if (str.capacity() >= min_capacity && str.empty()) {
                    return &str;
                }
            }
            
            // Create new string if none available
            pool.emplace_back();
            pool.back().reserve(min_capacity > 0 ? min_capacity : 256);
            return &pool.back();
        }

        void release(std::string* str) {
            if (str) {
                str->clear();
            }
        }

        void cleanup() {
            std::unique_lock<std::shared_mutex> lock(pool_mutex);
            // OPTIMIZATION: Keep pool size stable, just clear strings
            size_t keep_count = std::min(pool.size(), static_cast<size_t>(32));
            if (pool.size() > keep_count) {
                pool.resize(keep_count);
            }
            // Clear all strings but keep capacity
            for (auto& str : pool) {
                str.clear();
            }
        }
    };

    StringPool string_pool_;
};

} // namespace ui
} // namespace llama_gui
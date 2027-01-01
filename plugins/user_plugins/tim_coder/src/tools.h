// tools.h — базовый набор инструментов tim_coder (по образцу opencode).
//
// Никаких доменов: только файлы, оболочка и поиск. Все пути считаются
// относительно корня проекта (root).
#pragma once

#include "json.h"
#include "plugins/plugin_api.h"
#include "tools_base.h"

#include <functional>
#include <string>
#include <vector>
#include <mutex>
#include <atomic>

namespace tim {

// Спецификации для отправки провайдеру (OpenAI-формат, массив tools).
std::vector<ToolSpec> tool_specs();
// profile: full (все), code (без web/media), minimal (базовые файлы,
// оболочка, план). Неизвестный профиль = full.
bool tool_profile_has(const std::string& profile, const std::string& tool);
std::string build_tools_json(const std::string& profile = "full");

// Выполнить инструмент. name — имя функции, args — разобранные аргументы.
ToolResult execute_tool(const std::string& name, const Json& args,
                        const std::string& root);

// Безопасно ли выполнять инструмент параллельно с другими: он только
// читает проект и не меняет общее состояние (read/list/glob/grep).
bool tool_is_read_only(const std::string& name);

// Запросить пароль sudo у пользователя через host dialog_input (блокирующий).
// Возвращает пароль или "" при отмене/недоступности.
std::string ask_sudo_password(const std::string& command);

// --- Мост к RAG хоста (заполняется plugin_main при init) ---
extern std::function<std::string(const std::string& scope,
                                const std::string& query, int k,
                                const std::string& path_filter)>
    rag_search_ex;
extern std::function<std::string(const std::string& scope,
                                const std::string& path,
                                const std::string& opts_json)>
    rag_index_document_ex;
extern std::function<std::string(const std::string& scope)> rag_scope_info;
extern std::function<int(const std::string& scope)> rag_scope_clear;
extern std::function<std::string(const std::string& scope,
                                const std::string& path)>
    rag_scope_remove_document;
extern std::function<bool(const std::string& path)> rag_process_document;

// Headless-браузер хоста (Chromium): рендер URL с исполнением JS, текст,
// структура и консоль страницы (devtools-подобно). Заполняется
// plugin_main при init; пустая функция = хост не поддерживает.
extern std::function<std::string(const std::string& url,
                                 const std::string& opts_json)> site_parse;

// Web-поиск хоста (единый провайдер/фоллбэк). Заполняется plugin_main при init.
extern std::function<std::string(const std::string& query,
                                 const std::string& opts_json)> web_search;

// Интерактивный браузер хоста (CDP): открыть сессию, выполнить сценарий
// действий (goto/click/fill/eval/screenshot), закрыть. Заполняется
// plugin_main при init; пустые функции = хост не поддерживает.
extern std::function<void*(const std::string& url,
                           const std::string& opts_json)> browser_open;
extern std::function<std::string(void* handle, const std::string& script_json,
                                 int timeout_ms)> browser_run;
extern std::function<void(void* handle)> browser_close;

// Каталог данных хоста (заполняется plugin_main при init).
extern std::string data_dir;

// Мост к метрикам плагина (заполняется plugin_main при init). mode:
//   "" / "current" — текущий режим (g_metrics);
//   имя режима (tim_coder/tim_helper/...) — сохранённые метрики этого режима;
//   "all" — объект со всеми режимами.
// Возвращает JSON со счётчиками токенов/ходов/сжатий.
extern std::function<std::string(const std::string& mode)> metrics_provider;

// Активный режим: пусто или "tim_coder" — базовый каталог плагина,
// иначе <data_dir>/tim_coder/<mode>. У каждого режима своя история,
// сессии и план.
extern std::string mode_name;

// Каталог данных активного режима строкой (для UI плагина).
std::string mode_data_dir();

// Сбросить кэш проектов: при смене режима у него свой реестр проектов.
void reset_project_state();

// Текущая сессия (имя лог-файла без расширения). Нужна архиву, чтобы
// локаторы и очистка были привязаны к сессии, а не ко всему плагину.
extern std::string session_id;

// Запросить у хоста новый лог-файл сессии (кнопка/инструмент «New
// session»). Реализация ставится plugin_main: сам tools.cpp логгером не
// владеет.
extern std::function<void()> request_new_session;

// «Пользователь нажал Стоп» — читается долгими инструментами (генерация
// изображения), чтобы прервать ожидание. Пустая функция = не отменяем.
extern std::function<bool()> is_cancelled;

// Переключиться на ранее сохранённую сессию: plugin_main ротирует лог,
// закрепляет session_id за выбранной сессией и меняет project_root.
extern std::function<void(const std::string& session_name,
                          const std::string& root)>
    request_resume_session;

// Что удалось восстановить из лога сессии.
struct SessionLogInfo {
    std::string root;              // project_root из заголовка (пусто, если не записан)
    std::string first_user_message;
    Json history = Json::array();  // восстановленные сообщения (user/assistant)
};

// Разобрать лог сессии: заголовок (root, первое сообщение) и историю.
// Служебные строки (system_prompt, шаги, сжатие) пропускаются.
SessionLogInfo parse_session_log(const std::string& content);

// Загрузить сессию по имени лог-файла: восстановить историю (из
// сохранённого состояния, иначе из лога) и закрепить её как активную.
// Project root по умолчанию НЕ меняется: работа продолжается в текущем
// проекте, а root из лога только показывается. switch_project=true
// явно переключает корень на записанный в логе (кнопка Resume в окне
// Sessions после подтверждения пользователя).
ToolResult resume_session(const std::string& name, bool switch_project = false);

// Инжектировать g_history в чат хоста (пересоздать активную беседу с историей).
// Вызывается после load_history() при старте и после resume_session().
void inject_history_to_host();

// Хост и API (заполняются plugin_main при init) — для dialog_input и т.п.
extern LlamaPluginHost* g_host;
extern const LlamaHostApi* g_api;

// Доступные роли агентов (заполняется plugin_main в начале хода).
extern std::vector<std::string> g_available_agent_roles;

// Мост к делегированию (A2): реализация в plugin_main. Возвращает JSON
// результата делегированного хода (status/summary/changes/...).
extern std::function<std::string(const std::string& role,
                                const std::string& preset,
                                const std::string& task,
                                const std::string& context_json,
                                const std::string& root)>
    run_delegated_task;

// История диалога (память между запросами) — общая для плагина.
extern Json g_history;

// Мост к предметным инструментам news (заполняется plugin_main при init).
// Нужен, чтобы tools.cpp мог вызывать news-инструменты без жёсткой
// линковки (тесты не тянут весь news-код).
extern std::function<std::string()> news_tools_specs_provider;
extern std::function<std::pair<std::string, bool>(const std::string&, const std::string&)>
    news_tools_executor;
extern std::mutex g_history_mtx;
// Счётчик подмен истории вне агент-цикла (resume / new session / проект).
extern std::atomic<unsigned long long> g_history_generation;

// Сохранить/загрузить историю диалога в локальный файл (session_state.json).
void save_history();
void load_history();

// Обрезать историю до cap сообщений по границе user-хода, не оставляя
// tool-результат без предшествующего tool_call. Возвращает число удалённых
// сообщений (0 — история не изменилась).
size_t trim_history_to_cap(Json& history, size_t cap);

// План текущей задачи (инструмент todo): JSON-массив объектов
// {"text": "...", "status": "pending|in_progress|done"}. Пустой массив —
// плана нет. Потокобезопасно: окно плагина читает его из UI-потока.
Json plan_snapshot();
// Загрузить план с диска (зовётся plugin_main при init).
void load_plan();

// Переключить активный проект: текущая история сохраняется в projects/<id>.json,
// загружается история выбранного проекта. Звать при смене tim_coder.project_root
// (в начале хода и по кнопке в окне плагина).
void switch_project_history(const std::string& root);

// Список проектов для UI: {"active": "...", "projects":[{root,messages,last_used}]}.
Json project_list();

// Удалить проект из списка вместе с его сохранённой историей. Активный
// проект удалить нельзя (сначала переключитесь). false — отказ.
bool remove_project(const std::string& root);

// Удалить все сохранённые сессии: логи, session_state*.json, архив
// контекста и RAG-индекс архива. clear_memory=true дополнительно чистит
// долговременную память (memory_search) — по умолчанию она сохраняется:
// это накопленные знания, а не «список сессий».
// Текущую историю в памяти не трогает. Возвращает число удалённых
// файлов/записей каталогов.
int clear_saved_sessions(bool clear_memory = false);

} // namespace tim
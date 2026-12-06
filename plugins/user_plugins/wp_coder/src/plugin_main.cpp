/*
 * plugin_main.cpp — Точка входа плагина AI Coder (модульная архитектура).
 *
 * Этот плагин является полноценным AI-кодером с модульной архитектурой.
 * WordPress — один из модулей. Другие модули (Python и т.д.) подключаются
 * аналогично.
 *
 * Инициализация:
 *   1. Регистрация модулей (WordPress, Python, ...)
 *   2. Инициализация ядра (Engine + ToolsRegistry + SkillsManager)
 *   3. Регистрация UI (окна, команды, меню)
 *   4. Регистрация agent mode для основного чата
 */

#include "core/engine.h"
#include <cstdlib>
#include "core/tools_registry.h"
#include "core/skills_manager.h"
#include "core/base_tools.h"
#include "core/git_tools.h"
#include "core/github_tools.h"
#include "core/module_api.h"
#include "core/json_utils.h"
#include "core/cancel.h"
#include "ui/coder_window.h"
#include "host_bridge/llm_slots.h"
#include "host_bridge/llm_stream_probe.h"

/* Модули. */
#include "modules/wordpress/wp_module.h"
#include "modules/python/python_module.h"
#include "modules/devops/devops_module.h"
#include "modules/cpp/cpp_module.h"

#include "imgui.h"
#include "plugins/plugin_api.h"

#include <cstdio>
#include <cctype>
#include <cstring>
#include <cstddef>
#include <iostream>

/* Глобальные хендлы хоста. */
LlamaPluginHost* g_host = nullptr;
const LlamaHostApi* g_api = nullptr;

/* --- Agent mode callbacks --- */

/* Ответ подтверждающий доставку. Это НЕ результат агента, а отчёт о приёме:
 * текст каждого хода плагин сам отправляет в чат через
 * AgentEvent::Assistant (agent_mode_push_event), поэтому ждать здесь
 * блокирующе незачем.
 *
 * Раньше было так: on_message звал submit() и ждал wait_response(5 минут).
 * Пока агент стоял на вопросе пользователю, поток отправки чата простаивал
 * всё это время — итоговый ответ в чат не приходил, и это выглядело как
 * «GUI завис на синхронном ожидании». Ожидание лишнее и по устройству:
 * ответ и так уходит в чат событиями, а держать поток ради «финальной
 * строки» значило бы подвешивать отправку каждой задачи на время всей
 * её работы. */
static const char kPromptAck[] =
    "\x01Задача принята агентом. Прогресс и ответ приходят в чат; "
    "окно «Сессия» — Ctrl+Shift+S.";

static char* agent_mode_on_message(LlamaPluginHost* host, const char* user_message, void* user_data) {
    if (!user_message || !user_message[0]) return nullptr;
    std::string message = coder::text::sanitize_utf8(user_message);
    std::cerr << "[wp_coder] agent_mode_on_message: " << message << std::endl;

    auto& eng = coder::engine();
    eng.submit(message);

    /* Не ждём ответа: агент работает в собственном worker-потоке, а
     * wait_response(5 минут) держал бы поток отправки чата до конца задачи —
     * в том числе пока агент ждёт подтверждения, которого без открытого
     * окна «Сессия» пользователь мог и не увидеть. Каждый ход приходит
     * в чат сам (AgentEvent::Assistant), дополнительный канал никто
     * не читает. */
    std::cerr << "[wp_coder] agent_mode_on_message: задача принята, агент"
              << " работает в фоне" << std::endl;

    std::string response = kPromptAck;
    char* out = (char*)malloc(response.size() + 1);
    if (out) memcpy(out, response.c_str(), response.size() + 1);
    return out;
}

/* Разбор attachments_json хоста в изображения.
 *
 * Формат — OpenAI-часть: [{"type":"image_url","image_url":{"url":"…"}}].
 * Разбирается СВОИМ парсером (core/json.h), а не nlohmann: плагин не
 * линкуется с хостом и не имеет доступа к его библиотекам (см. шапку
 * core/json.h, решение D-2).
 *
 * Мусор и неизвестные типы частей','"'"' НЕ ошибка:'"'"' плагин, получивший битую строку,
 * должен отправить задачу текстом, а не потерять её целиком. Но и молча
 * проглотить — нельзя: об этом пишется в лог, иначе «картинка не дошла»
 * осталось бы без причины. */
static std::vector<coder::ImagePart> parse_attachments(const char* json) {
    std::vector<coder::ImagePart> out;
    if (!json || !*json) return out;

    coder::json::JsonValue root;
    std::string err;
    if (!coder::json::JsonValue::parse(json, root, &err) || !root.is_array()) {
        std::cerr << "[wp_coder] attachments: не разобран JSON (" << err << ")"
                  << std::endl;
        return out;
    }
    for (size_t i = 0; i < root.size(); ++i) {
        const coder::json::JsonValue& part = root.at(i);
        if (!part.is_object()) continue;
        if (part.get_string("type", "") != "image_url") continue;

        coder::ImagePart img;
        /* Две формы url: вложенный объект (OpenAI) и просто строка (так
         * пишут некоторые шлюзы). Принимаются обе — отвергнутая картинка
         * выглядела бы как «модель не разглядела», и причину пришлось бы
         * искать в модели. */
        if (part.has("image_url")) {
            const coder::json::JsonValue& iu = part.get("image_url");
            if (iu.is_object()) {
                img.url = iu.get_string("url", "");
                img.media_type = iu.get_string("media_type", "");
            } else if (iu.is_string()) {
                img.url = iu.as_string();
            }
        }
        if (img.url.empty()) {
            std::cerr << "[wp_coder] attachments: часть без url пропущена"
                      << std::endl;
            continue;
        }
        out.push_back(std::move(img));
    }
    return out;
}

/* Вторая точка входа: то же, что agent_mode_on_message, но с вложениями.
 *
 * Хост зовёт ЕЁ, когда указатель непуст (include/plugins/plugin_api.h);
 * старая версия этой функции — agent_mode_on_message — остаётся на месте
 * для плагинов и хостов, собранных до правки. Дублирования логики здесь
 * нет: обе сводятся к одному eng.submit(). */
static char* agent_mode_on_message_ex(LlamaPluginHost* host,
                                      const char* user_message,
                                      const char* attachments_json,
                                      void* user_data) {
    if (!user_message || !user_message[0]) return nullptr;
    std::string message = coder::text::sanitize_utf8(user_message);
    std::vector<coder::ImagePart> images = parse_attachments(attachments_json);
    std::cerr << "[wp_coder] agent_mode_on_message_ex: " << message
              << " (изображений: " << images.size() << ")" << std::endl;

    auto& eng = coder::engine();
    eng.submit(message, std::move(images));

    std::string response = kPromptAck;
    char* out = (char*)malloc(response.size() + 1);
    if (out) memcpy(out, response.c_str(), response.size() + 1);
    return out;
}

static void agent_mode_render_extras(LlamaPluginHost* host, void* user_data) {
    if (!g_api || !g_host) return;
    coder::ui::render_extras();
}

/* Одна кнопка «Остановить» на весь чат (см. plugin_api.h, on_stop).
 *
 * Запрос отмены идёт тем же путём, что и кнопка в окне сессии:
 * Engine::request_abort гасит токен хода, рвёт ожидание провайдера,
 * закрывает вопросы разрешений и ожидающий ввод. Ждать здесь нельзя —
 * кнопка рисуется в UI-потоке, а работа идёт в worker-потоке. */
static void agent_mode_on_stop(LlamaPluginHost* host, void* user_data) {
    (void)host;
    (void)user_data;
    coder::engine().request_abort();
}

/* Занят ли агент — для активности кнопки «Остановить».
 *
 * Считается по тому же признаку, что и панель отмены (cancel::phase_of):
 * «есть что отменять». Иначе кнопка была бы активна на уже законченном
 * ходе (Done/Error/Aborted) и обещала бы отмену того, что не идёт. */
static int agent_mode_is_busy(LlamaPluginHost* host, void* user_data) {
    (void)host;
    (void)user_data;
    auto& st = coder::engine().state();
    std::lock_guard<std::mutex> lk(st.mtx);
    const coder::cancel::Phase phase = coder::cancel::phase_of(st.state);
    return (phase == coder::cancel::Phase::Working ||
            phase == coder::cancel::Phase::Waiting) ? 1 : 0;
}

/* --- Экспортируемые функции плагина --- */

extern "C" {

LLAMA_PLUGIN_EXPORT const char* ll_plugin_api_version(void) {
    return LLAMA_PLUGIN_API_VERSION;
}

namespace {

/* Версия плагина в ОДНОМ месте.
 *
 * Раньше она была продублирована в четырёх файлах (plugin.json,
 * plugins/wp_coder.json, ll_plugin_info(), CHANGELOG.md) и разошлась:
 * 0.3.0 / 0.1.0 / 0.3.0 / 0.4.0. При изменении нужно править все четыре.
 *
 * CMake генерирует WP_CODER_VERSION из plugin.json, чтобы JSON остался
 * единственным источником истины; если макрос не определён (сборка вне
 * CMake) — падаем на значение из манифеста. */
#ifdef WP_CODER_VERSION
const char* kPluginVersion = WP_CODER_VERSION;
#else
const char* kPluginVersion = "0.5.0";
#endif

}  // namespace

LLAMA_PLUGIN_EXPORT const LlamaPluginInfo* ll_plugin_info(void) {
    static const LlamaPluginInfo info = {
        "wp_coder",
        kPluginVersion,
        "AI-кодер: модульная архитектура (WordPress, Python, ...)",
        "llama-gui"
    };
    return &info;
}

LLAMA_PLUGIN_EXPORT int ll_plugin_init(LlamaPluginHost* host, const LlamaHostApi* api) {
    std::cerr << "[wp_coder] ll_plugin_init: host=" << (void*)host
              << " api=" << (void*)api
              << " agent_mode_register=" << (void*)(api ? api->agent_mode_register : nullptr)
              << " llm_chat_messages=" << (void*)(api ? api->llm_chat_messages : nullptr)
              << std::endl;
    if (!host || !api) return 1;
    g_host = host;
    g_api = api;

    /* 1. Регистрируем модули. */
    coder::wp::register_module();
    coder::python::register_module();
    coder::devops::register_module();
    coder::cpp::register_module();

    /* 2. Инициализируем движок.
     *
     * И13.8: слоты LLM и AST ставит мост (host_bridge/llm_slots.cpp) — там
     * же, где живёт проба полей хоста. Здесь осталось только то, что к
     * возможностям хоста не относится: пути, настройки, rag, рассылка
     * событий в чат. Слот, у которого у хоста нет поля, остаётся пустым,
     * и это НЕ недоделка, а ответ: запасной путь выбирает ядро (LlmClient,
     * llm_source, ast_symbols). До И13.8 слоты ставились здесь, а src/ в
     * сборку тестов не входит — то есть весь слой деградации не был
     * проверен ничем. */
    coder::HostCallbacks cb;
    coder::host::install_llm_slots(cb, g_api, g_host);

    /* Прогресс в чат приложения (agent_mode_push_event). */
    cb.chat_event = [](const std::string& event) {
        if (!g_api || !g_host) return;
        g_api->agent_mode_push_event(g_host, event.c_str());
    };
    /* Реплей загруженной сессии в чат (chat_add_message, И16). */
    cb.chat_add_message = [](const std::string& role,
                             const std::string& content) -> int {
        if (!g_api || !g_host || !g_api->chat_add_message) return 0;
        return g_api->chat_add_message(g_host, role.c_str(), content.c_str());
    };
    cb.path_data_dir = []() -> std::string {
        if (!g_api || !g_host) return "";
        const char* d = g_api->path_data_dir(g_host);
        return d ? std::string(d) : "";
    };
    cb.path_config_dir = []() -> std::string {
        if (!g_api || !g_host) return "";
        const char* d = g_api->path_config_dir(g_host);
        return d ? std::string(d) : "";
    };
    cb.settings_get = [](const std::string& key, const std::string& def) -> std::string {
        if (!g_api || !g_host) return def;
        char* s = g_api->settings_get(g_host, key.c_str());
        if (!s) return def;
        std::string v(s);
        g_api->free_string(g_host, s);
        if (v.empty()) return def;
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"')
            v = v.substr(1, v.size() - 2);
        return v;
    };
    cb.settings_set = [](const std::string& key, const std::string& value) {
        if (!g_api || !g_host) return;
        g_api->settings_set(g_host, key.c_str(), value.c_str());
    };
    /* Справочник моделей. Поля в ABI появились позже — на старом хосте
     * слоты остаются пустыми, и ядро берёт лимиты/цены из настроек. */
    {
        auto take = [](char* p) -> std::string {
            if (!p) return "";
            std::string s(p);
            if (g_api && g_host) g_api->free_string(g_host, p);
            return s;
        };
        if (coder::host::has_model_current(g_api)) {
            cb.model_current = [take]() -> std::string {
                if (!g_api || !g_host) return "";
                return take(g_api->model_current(g_host));
            };
        }
        if (coder::host::has_model_info(g_api)) {
            cb.model_info = [take](const std::string& id) -> std::string {
                if (!g_api || !g_host) return "";
                return take(g_api->model_info(g_host, id.c_str()));
            };
        }
    }
    cb.rag_process_document = [](const std::string& path) -> bool {
        if (!g_api || !g_host) return false;
        return g_api->rag_process_document(g_host, path.c_str()) == 1;
    };
    cb.rag_build_prompt = [](const std::string& query, int k,
                             const std::string& path_filter) -> std::string {
        if (!g_api || !g_host) return "";
        char* p = g_api->rag_build_prompt(g_host, query.c_str(), k,
                                          path_filter.empty() ? nullptr : path_filter.c_str());
        if (!p) return "";
        std::string result(p);
        g_api->free_string(g_host, p);
        return result;
    };
    cb.rag_index_count = []() -> int {
        if (!g_api || !g_host) return 0;
        return g_api->rag_index_count(g_host);
    };
    /* RAG v2 (R5.1): скоупы. На старом хосте полей нет — слоты остаются
     * пустыми, и rag_query/rag_index работают по-старому (скоуп app). */
    {
        auto take = [](char* p) -> std::string {
            if (!p) return "";
            std::string s(p);
            if (g_api && g_host) g_api->free_string(g_host, p);
            return s;
        };
        if (coder::host::has_rag_search_ex(g_api)) {
            cb.rag_search_ex = [take](const std::string& scope,
                                      const std::string& query, int k,
                                      const std::string& pf) -> std::string {
                if (!g_api || !g_host) return "";
                return take(g_api->rag_search_ex(
                    g_host, scope.c_str(), query.c_str(), k,
                    pf.empty() ? nullptr : pf.c_str()));
            };
        }
        if (coder::host::has_rag_index_document_ex(g_api)) {
            cb.rag_index_document_ex = [take](const std::string& scope,
                                              const std::string& path,
                                              const std::string& opts) -> std::string {
                if (!g_api || !g_host) return "";
                return take(g_api->rag_index_document_ex(
                    g_host, scope.c_str(), path.c_str(), opts.c_str()));
            };
        }
        if (coder::host::has_rag_scope_info(g_api)) {
            cb.rag_scope_info = [take](const std::string& scope) -> std::string {
                if (!g_api || !g_host) return "";
                return take(g_api->rag_scope_info(g_host, scope.c_str()));
            };
        }
        if (coder::host::has_rag_scope_remove_document(g_api)) {
            cb.rag_scope_remove_document =
                [take](const std::string& scope,
                       const std::string& path) -> std::string {
                if (!g_api || !g_host) return "";
                return take(g_api->rag_scope_remove_document(
                    g_host, scope.c_str(), path.c_str()));
            };
        }
    }

    coder::engine().init(std::move(cb));

    /* 3. Инициализируем модули (регистрация инструментов). */
    coder::ModuleRegistry::instance().init_all();

    /* 4. Регистрируем базовые инструменты. */
    coder::register_base_tools();
    coder::register_git_tools();
    coder::register_github_tools();
    coder::register_rag_tools();

    /* 5. Загружаем навыки (из модулей + .md файлов). */
    coder::SkillsManager::instance().load();
    /* Загружаем .md файлы из каталога плагина (внешние — без привязки к модулю). */
    {
        const char* d = api->path_data_dir(host);
        if (d) {
            std::string skills_dir = std::string(d) + "/wp_coder/skills";
            coder::SkillsManager::instance().load_from_directory(skills_dir);
        }
    }
    /* Каталог плагина (рядом с .so) — WP-навыки. */
    coder::SkillsManager::instance().load_from_directory(
        std::string(WP_CODER_SKILLS_DIR), "wordpress");
    /* Базовые навыки, не привязанные к стеку (github): активны в любом
     * проекте, а не только в WordPress. */
    coder::SkillsManager::instance().load_from_directory(
        std::string(WP_CODER_COMMON_SKILLS_DIR));
    /* P2: навыки ПРОЕКТА, без привязки к типу проекта. Тот же формат, что
     * у OpenCode: `<project>/.wpcode/skills/<id>/SKILL.md`; плоские
     * `<id>.md` тоже поддерживаются. Проект известен из настроек, потому
     * что Engine::init уже их прочитал. */
    {
        const std::string project_dir = coder::engine().state().project_dir;
        if (!project_dir.empty()) {
            coder::SkillsManager::instance().load_from_directory(
                project_dir + "/.wpcode/skills");
        }
    }

    /* И9.7: каталог профилей harness, поставленных с плагином. Строка
     * приходит из CMake (WP_CODER_PROFILES_DIR) — ровно тем же путём, что
     * каталог навыков: путь к дереву плагина известен здесь и больше
     * нигде, а ядро о своём расположении не знает (D-7). Порядок важен
     * только в одном: пусть ДО Engine::init ниже, иначе первый
     * load_settings прочитал бы пустой каталог, и профиль «не нашёлся
     * бы» до первой перезагрузки настроек. */
    coder::engine().set_profiles_bundled_dir(std::string(WP_CODER_PROFILES_DIR));

    /* Активируем навыки выбранного модуля.
     *
     * Раньше здесь стояла проверка «если active_module непустой». На
     * чистой установке настройка пуста, вызов пропускался, и агент
     * оставался вообще без навыков (и без намёка, что skill_detail
     * существует). Теперь set_module/set_active вызывается всегда —
     * refresh_active() сам выберет разумный дефолт. */
    {
        const auto& st = coder::engine().state();
        coder::SkillsManager& sm = coder::SkillsManager::instance();
        if (!st.active_module.empty()) {
            sm.set_module(st.active_module);
        } else {
            /* Модуль не выбран — оставляем active_module_ пустым, чтобы
             * были видны навыки всех модулей. */
            sm.refresh_active();
        }
        /* Ручной выбор навыков (окно «Сессия») переживает перезапуск:
         * set_module выше восстановил набор по модулю, apply_saved_skills
         * накладывает сохранённый точечный выбор. Если его нет — остаётся
         * набор модуля. */
        coder::engine().apply_saved_skills();
        std::cerr << "[wp_coder] skills: загружено " << sm.all_skills().size()
                  << ", активно " << sm.active_skills().size() << std::endl;
    }

    /* 6. Регистрируем UI. */
    coder::ui::init_windows();

    /* 7. Регистрируем agent mode для основного чата. */
    static LlamaPluginAgentMode agent_mode = {};
    agent_mode.name = "ai_coder";
    agent_mode.display_name = "AI Coder";
    agent_mode.on_message = agent_mode_on_message;
    /* Поле добавлено в КОНЕЦ структуры ABI (append-only): старый хост его
     * не читает, новый — читает и зовёт при наличии вложений. Порядок
     * именно такой, потому что структура инициализируется `= {}` и
     * неинициализированных указателей в ней нет. */
    agent_mode.on_message_ex = agent_mode_on_message_ex;
    agent_mode.render_extras = agent_mode_render_extras;
    agent_mode.user_data = nullptr;
    agent_mode.on_stop = agent_mode_on_stop;
    agent_mode.is_busy = agent_mode_is_busy;
    std::cerr << "[wp_coder] registering agent_mode: api=" << (void*)api
              << " agent_mode_register=" << (void*)(api ? api->agent_mode_register : nullptr)
              << " host=" << (void*)host << std::endl;
    api->agent_mode_register(host, &agent_mode);
    std::cerr << "[wp_coder] agent_mode registered: " << agent_mode.name << std::endl;

    /* Resume сессии (5.2): подхватываем сохранённый диалог до старта worker.
     * Делается здесь, на главном потоке, ДО запуска render-цикла: один раз
     * читаем самый свежий файл (Engine::load_session → current_file). Раньше
     * (И16) вместо этого на каждом кадре открывался модал выбора сессии, и
     * он же на каждом кадре сканировал каталог сессий (recent_session_ids —
     * directory_iterator + stat по каждому файлу) прямо в render-потоке; на
     * большом каталоге это и вешало окно на старте. */
    coder::engine().load_session();

    /* 8. Запускаем worker-поток движка. */
    coder::engine().start();

    return 0;
}

LLAMA_PLUGIN_EXPORT void ll_plugin_render(void) {
    if (!g_api || !g_host) return;
    coder::ui::render_all_windows();
}

LLAMA_PLUGIN_EXPORT void ll_plugin_shutdown(void) {
    coder::engine().stop();
    coder::ModuleRegistry::instance().shutdown_all();
    g_host = nullptr;
    g_api = nullptr;
}

} // extern "C"

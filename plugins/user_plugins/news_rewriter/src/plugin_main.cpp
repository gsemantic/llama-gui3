/*
 * plugin_main.cpp — точка входа плагина news_rewriter.
 *
 * Экспортирует обязательные функции SDK (ll_plugin_*) и связывает модули:
 * конфиг (settings_*), worker (фоновый поток), UI (Dear ImGui).
 *
 * Потоковая модель (см. docs/ARCHITECTURE.md):
 *   main-поток  — ll_plugin_init/render/shutdown, host-настройки, ImGui;
 *   worker-поток — конвейер (пока заглушка), llm_complete (с этапа 3).
 */

#include "plugins/plugin_api.h"

#include <memory>
#include <mutex>
#include <string>

#include "agent_bridge.h"
#include "agent_core/tools.h"
#include "agent_mode.h"
#include "config.h"
#include "config_store.h"
#include "profile.h"
#include "sink.h"
#include "ui.h"
#include "worker.h"

using namespace news_rewriter;

static LlamaPluginHost* g_host = nullptr;
static const LlamaHostApi* g_api = nullptr;

static LlamaPluginWindow* g_window = nullptr;
static LlamaPluginMenu* g_menu = nullptr;

static std::unique_ptr<Worker> g_worker;
static UiDeps g_ui_deps;
// Единый конфиг для форм UI, агента в чате и worker (см. config_store.h).
static std::unique_ptr<ConfigStore> g_config_store;

// Каталог данных (data_dir) для автономных профилей настроек и Storage.
static std::string g_profiles_data_dir;
// Имя активного профиля настроек плагина. Читается/меняется и из UI-потока
// (окно), и из потока агента (persist после settings_set) — под мьютексом.
static std::string g_active_profile;
static std::mutex g_profile_mutex;

// ============================================================================
// Конфигурация (persist в профилях плагина, автономно от профилей хоста)
// ============================================================================

static Config load_config() {
    Config cfg = default_config();
    if (g_profiles_data_dir.empty()) return cfg;
    std::string active = active_profile_name(g_profiles_data_dir);
    if (active.empty()) {
        // Миграция со старого хранилища в настройках хоста (если есть).
        if (g_api && g_host) {
            char* raw = g_api->settings_get(g_host, kConfigKey);
            if (raw) {
                bool ok = false;
                std::string error;
                Json j = Json::parse(raw, &ok, &error);
                g_api->free_string(g_host, raw);
                if (ok) {
                    cfg = config_from_json(j);
                } else if (g_api->log) {
                    const std::string msg =
                        "news_rewriter: ошибка парсинга старого конфига: " + error;
                    g_api->log(g_host, LLAMA_LOG_WARNING, msg.c_str());
                }
                save_profile(g_profiles_data_dir, "default", cfg);
                active = "default";
            }
        }
    }
    if (active.empty()) {
        // Первый запуск без профилей — создаём дефолтный.
        save_profile(g_profiles_data_dir, "default", cfg);
        active = "default";
    }
    g_active_profile = active;
    return load_profile(g_profiles_data_dir, active);
}

static void save_config(const Config& cfg) {
    if (g_profiles_data_dir.empty()) return;
    std::string profile;
    {
        std::lock_guard<std::mutex> lk(g_profile_mutex);
        if (g_active_profile.empty()) {
            g_active_profile = active_profile_name(g_profiles_data_dir);
        }
        if (g_active_profile.empty()) g_active_profile = "default";
        profile = g_active_profile;
    }
    save_profile(g_profiles_data_dir, profile, cfg);
}

// ============================================================================
// Команды
// ============================================================================

static void cmd_open_window(void*) {
    if (g_api && g_host && g_window) {
        g_api->window_set_visible(g_host, g_window, 1);
    }
}

static void cmd_run(void*) {
    if (g_worker) {
        g_worker->post(Command{CmdType::RunNow});
    }
}

static void cmd_about(void*) {
    if (g_api && g_host) {
        g_api->dialog_info(g_host, "News Rewriter",
                           "Агент: обход адресов по расписанию, рерайт новостей "
                           "через LLM, сохранение локально. v0.1.0 "
                           "(этап 5: scheduler, retry).");
    }
}

// ============================================================================
// Экспортируемые функции SDK
// ============================================================================

extern "C" {

LLAMA_PLUGIN_EXPORT const char* ll_plugin_api_version(void) {
    return LLAMA_PLUGIN_API_VERSION;
}

LLAMA_PLUGIN_EXPORT const LlamaPluginInfo* ll_plugin_info(void) {
    static const LlamaPluginInfo info = {
        "news_rewriter",
        "0.2.0",
        "Агент: сбор новостей с указанных адресов, рерайт через LLM, "
        "сохранение локально",
        "llama-gui"
    };
    return &info;
}

LLAMA_PLUGIN_EXPORT int ll_plugin_init(LlamaPluginHost* host, const LlamaHostApi* api) {
    if (!host || !api) return 1;
    g_host = host;
    g_api = api;

    if (g_api->log) {
        const std::string msg =
            "news_rewriter: инициализация (host " + std::string(g_api->app_version) + ")";
        g_api->log(g_host, LLAMA_LOG_INFO, msg.c_str());
    }

    // Каталог данных (для Storage/Sink и автономных профилей настроек).
    if (g_api->path_data_dir) {
        const char* data_dir = g_api->path_data_dir(g_host);
        if (data_dir) {
            g_profiles_data_dir = data_dir;
        }
    }

    // Старые профили с кириллическими именами хранились как «______.json»
    // (каждый байт UTF-8 → '_'). Переименовываем до чтения конфига.
    migrate_profile_files(g_profiles_data_dir);

    // Конфигурация (persist в профилях плагина, автономно от профилей хоста).
    // Один ConfigStore на формы UI, агента чата и worker.
    const Config initial_config = load_config();
    g_config_store = std::make_unique<ConfigStore>();
    g_config_store->set(initial_config);
    g_config_store->set_persist([](const Config& cfg) {
        save_config(cfg);
        if (g_worker) {
            g_worker->post(Command{CmdType::ReloadConfig, config_to_json(cfg).dump()});
        }
    });
    if (g_api->log) {
        g_api->log(g_host, LLAMA_LOG_DEBUG,
                   ("news_rewriter: источников: " +
                    std::to_string(initial_config.sources.size())).c_str());
    }

    // Воркер: фоновый поток, очередь команд. Хост-настройки не вызывает.
    g_worker = std::make_unique<Worker>();
    g_worker->set_config(initial_config);

    // Каталог данных (для Storage/Sink). path_data_dir доступен всегда.
    if (g_api->path_data_dir) {
        const char* data_dir = g_api->path_data_dir(g_host);
        if (data_dir) {
            g_worker->set_data_dir(data_dir);
            g_ui_deps.data_dir = data_dir;
        }
    }

    // Реестр sink-ов: v1 — запись на диск; этап 6 — отправка на сервер.
    // Новые sink-ы добавляются здесь без правок ядра конвейера.
    SinkRegistry::instance().register_factory("local_file", make_local_file_sink);
    SinkRegistry::instance().register_factory("http", make_http_sink);
    SinkRegistry::instance().register_factory("wordpress", make_wordpress_sink);

    g_worker->set_log_callback([](const std::string& msg) {
        if (g_api && g_host) {
            g_api->log(g_host, LLAMA_LOG_INFO, msg.c_str());
        }
    });
    g_worker->set_llm([](const std::string& system, const std::string& user,
                          std::string& response, std::string& error) -> bool {
        if (!g_api || !g_host) {
            error = "хост недоступен";
            return false;
        }
        if (g_api->llm_is_connected && g_api->llm_is_connected(g_host) != 1) {
            error = "LLM не подключён (нет активного сервера/облака)";
            return false;
        }
        char* out = nullptr;
        // Промпт-роль: шлём роль (system) и контент статьи (user) раздельно,
        // если хост поддерживает llm_complete_ex. Иначе (старый хост) —
        // объединяем в один промпт для обратной совместимости.
        const int rc = (g_api->llm_complete_ex != nullptr)
            ? g_api->llm_complete_ex(g_host, system.c_str(), user.c_str(), &out)
            : g_api->llm_complete(g_host, (system + "\n\n" + user).c_str(), &out);
        if (rc != 1 || !out) {
            // Хост может вернуть текст ошибки облака в out_response даже при
            // неудаче (rc=0): используем его, чтобы распознать rate-limit.
            if (out) {
                error = out;
                g_api->free_string(g_host, out);
            } else {
                error = "LLM вернул ошибку (код " + std::to_string(rc) + ")";
            }
            return false;
        }
        response = out;
        g_api->free_string(g_host, out);
        return true;
    });
    // Определение облачной модели: для неё не применяем искусственную
    // обрезку контекста (max_input_chars) — действует только лимит провайдера.
    g_worker->set_cloud_checker([]() -> bool {
        if (!g_api || !g_host || !g_api->model_current) return false;
        char* j = g_api->model_current(g_host);
        if (!j) return false;
        std::string s(j);
        g_api->free_string(g_host, j);
        return s.find("\"kind\":\"cloud\"") != std::string::npos;
    });

    g_worker->start();

    g_ui_deps.worker = g_worker.get();
    // Форма сохраняет так же, как агент: через ConfigStore. Persist-колбэк
    // пишет профиль и перезагружает конфиг воркера.
    g_ui_deps.on_save = [](const Config& cfg) {
        if (g_config_store) g_config_store->set(cfg);
    };
    g_ui_deps.on_close = []() {
        if (g_api && g_host && g_window) {
            g_api->window_set_visible(g_host, g_window, 0);
        }
    };

    // Профили настроек плагина (автономны от профилей основного приложения).
    g_ui_deps.active_profile = g_active_profile;
    g_ui_deps.list_profiles = []() {
        return list_profiles(g_profiles_data_dir);
    };
    g_ui_deps.profile_load = [](const std::string& name) -> Config {
        {
            std::lock_guard<std::mutex> lk(g_profile_mutex);
            g_active_profile = name;
        }
        set_active_profile(g_profiles_data_dir, name);
        const Config cfg = load_profile(g_profiles_data_dir, name);
        // Профиль — это и есть конфиг плагина: держим ConfigStore в синхроне,
        // чтобы агент в чате видел те же значения, что и форма. set() зовёт
        // persist → save_config, поэтому мьютекс выше уже отпущен.
        if (g_config_store) g_config_store->set(cfg);
        return cfg;
    };
    g_ui_deps.profile_save = [](const std::string& name, const Config& cfg) {
        {
            std::lock_guard<std::mutex> lk(g_profile_mutex);
            g_active_profile = name;
        }
        save_profile(g_profiles_data_dir, name, cfg);
        if (g_config_store) g_config_store->set(cfg);
    };
    g_ui_deps.profile_delete = [](const std::string& name) {
        delete_profile(g_profiles_data_dir, name);
        std::lock_guard<std::mutex> lk(g_profile_mutex);
        if (name == g_active_profile) {
            const std::vector<std::string> list = list_profiles(g_profiles_data_dir);
            g_active_profile = list.empty() ? "" : list[0];
        }
    };
    g_ui_deps.profile_active = []() {
        std::lock_guard<std::mutex> lk(g_profile_mutex);
        return g_active_profile;
    };
    g_ui_deps.config_generation = []() -> std::uint64_t {
        return g_config_store ? g_config_store->generation() : 0;
    };
    g_ui_deps.config_load = []() -> Config {
        return g_config_store ? g_config_store->get() : default_config();
    };

    // Команды
    g_api->command_register(g_host, "news_rewriter_run", cmd_run, nullptr,
                            "Run News Rewriter crawl", nullptr);
    g_api->command_register(g_host, "news_rewriter_open", cmd_open_window, nullptr,
                            "Open News Rewriter window", nullptr);
    g_api->command_register(g_host, "news_rewriter_about", cmd_about, nullptr,
                            "About News Rewriter", nullptr);

    // Меню
    g_menu = g_api->menu_add(g_host, "Agents");
    if (g_menu) {
        g_api->menu_add_item(g_host, g_menu, "Open News Rewriter",
                             "news_rewriter_open", nullptr);
        g_api->menu_add_item(g_host, g_menu, "Run Crawl Now",
                             "news_rewriter_run", nullptr);
        g_api->menu_add_separator(g_host, g_menu);
        g_api->menu_add_item(g_host, g_menu, "About", "news_rewriter_about", nullptr);
    }

    // Окно (рисуется в ll_plugin_render)
    g_window = g_api->window_register(g_host, "news_rewriter", "News Rewriter");

    // --- Агент в чате (режим News Rewriter) --------------------------------
    // Мост к ядру плагина для предметных инструментов агента.
    agent_bridge::set_config_store(g_config_store.get());
    agent_bridge::set_worker(g_worker.get());
    agent_bridge::set_host(host, api);

    // Глобалы общего ядра агента (namespace news): хост, каталог данных,
    // RAG-мост. Ядро компилируется в этот .so со своим AGENT_NS, поэтому с
    // tim_coder (AGENT_NS=tim) ничего не пересекается.
    news::g_host = host;
    news::g_api = api;
    news::data_dir =
        g_profiles_data_dir.empty() ? std::string(".") : g_profiles_data_dir;
    news::session_id = "default";
    {
        auto take = [host, api](char* p) -> std::string {
            if (!p) return "";
            std::string s(p);
            if (api->free_string) api->free_string(host, p);
            return s;
        };
        if (api->rag_search_ex) {
            news::rag_search_ex = [take](const std::string& scope,
                                        const std::string& query, int k,
                                        const std::string& pf) -> std::string {
                if (!g_api || !g_host) return "";
                return take(g_api->rag_search_ex(
                    g_host, scope.c_str(), query.c_str(), k,
                    pf.empty() ? nullptr : pf.c_str()));
            };
        }
        if (api->rag_index_document_ex) {
            news::rag_index_document_ex =
                [take](const std::string& scope, const std::string& path,
                       const std::string& opts) -> std::string {
                if (!g_api || !g_host) return "";
                return take(g_api->rag_index_document_ex(
                    g_host, scope.c_str(), path.c_str(), opts.c_str()));
            };
        }
        if (api->rag_scope_info) {
            news::rag_scope_info = [take](const std::string& scope) -> std::string {
                if (!g_api || !g_host) return "";
                return take(g_api->rag_scope_info(g_host, scope.c_str()));
            };
        }
        if (api->rag_scope_clear) {
            news::rag_scope_clear = [](const std::string& scope) -> int {
                if (!g_api || !g_host) return 0;
                return g_api->rag_scope_clear(g_host, scope.c_str());
            };
        }
        if (api->rag_process_document) {
            news::rag_process_document = [](const std::string& path) -> bool {
                if (!g_api || !g_host) return false;
                return g_api->rag_process_document(g_host, path.c_str()) == 1;
            };
        }
    }
    news::load_history();

    register_agent_mode(host, api);

    return 0;
}

LLAMA_PLUGIN_EXPORT void ll_plugin_render(void) {
    if (!g_api || !g_host || !g_window) return;
    if (g_api->window_is_visible(g_host, g_window) != 1) return;
    render_news_rewriter_window(g_ui_deps);
}

LLAMA_PLUGIN_EXPORT void ll_plugin_shutdown(void) {
    // Сначала дождаться агентского хода: колбэки llm_chat_stream не должны
    // прийти в выгруженный код.
    shutdown_agent_mode();
    news::save_history();
    if (g_worker) {
        g_worker->stop_and_join();
        g_worker.reset();
    }
    if (g_api && g_host) {
        if (g_config_store) save_config(g_config_store->get());
        g_api->log(g_host, LLAMA_LOG_INFO, "news_rewriter: выгрузка");
    }
    agent_bridge::set_config_store(nullptr);
    agent_bridge::set_worker(nullptr);
    agent_bridge::set_host(nullptr, nullptr);
    g_config_store.reset();
    g_host = nullptr;
    g_api = nullptr;
    g_window = nullptr;
    g_menu = nullptr;
    g_ui_deps.worker = nullptr;
    g_ui_deps.on_save = nullptr;
    g_ui_deps.on_close = nullptr;
}

} // extern "C"

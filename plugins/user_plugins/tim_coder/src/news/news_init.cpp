// news_init.cpp — подсистема news внутри плагина tim_coder.
//
// Содержит всю инициализацию, рантайм и UI, которые раньше жили в
// отдельном плагине news_rewriter. Теперь это часть tim_coder.so,
// а режим "news" регистрируется наравне с tim_coder/tim_helper/assistant.

#include "news_init.h"

#include "agent_bridge.h"
#include "tools.h"
#include "config.h"
#include "config_store.h"
#include "profile.h"
#include "sink.h"
#include "ui.h"
#include "worker.h"

#include "agent.h"  // news::Agent, news::AgentConfig
#include "compaction.h"  // news::save_history
#include "tools.h"  // news::g_history, news::g_history_mtx

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

namespace news_rewriter {

// Глобальное состояние подсистемы news (раньше жило в plugin_main.cpp).
namespace {
LlamaPluginHost* g_host = nullptr;
const LlamaHostApi* g_api = nullptr;
LlamaPluginWindow* g_window = nullptr;
std::unique_ptr<Worker> g_worker;
UiDeps g_ui_deps;
std::unique_ptr<ConfigStore> g_config_store;
std::string g_profiles_data_dir;
std::string g_active_profile;
std::mutex g_profile_mutex;
std::atomic<bool> g_busy{false};
std::atomic<bool> g_cancel{false};
} // namespace

static Config load_config() {
    Config cfg = default_config();
    if (g_profiles_data_dir.empty()) return cfg;
    std::string active = active_profile_name(g_profiles_data_dir);
    if (active.empty()) {
        if (g_api && g_host) {
            char* raw = g_api->settings_get(g_host, "news_rewriter.config");
            if (raw) {
                bool ok = false;
                std::string error;
                Json j = Json::parse(raw, &ok, &error);
                g_api->free_string(g_host, raw);
                if (ok) cfg = config_from_json(j);
                save_profile(g_profiles_data_dir, "default", cfg);
                active = "default";
            }
        }
    }
    if (active.empty()) {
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
        if (g_active_profile.empty())
            g_active_profile = active_profile_name(g_profiles_data_dir);
        if (g_active_profile.empty()) g_active_profile = "default";
        profile = g_active_profile;
    }
    save_profile(g_profiles_data_dir, profile, cfg);
}

bool init_news_subsystem(LlamaPluginHost* host, const LlamaHostApi* api,
                         const std::string& data_dir) {
    g_host = host;
    g_api = api;
    g_profiles_data_dir = data_dir.empty() ? "." : data_dir;

    // Профили: загружаем конфиг, создаём ConfigStore.
    const Config cfg = load_config();
    g_config_store = std::make_unique<ConfigStore>(save_config);
    g_config_store->set(cfg);

    // Регистрируем sink-фабрики.
    SinkRegistry::instance().register_factory("local_file", make_local_file_sink);
    SinkRegistry::instance().register_factory("http", make_http_sink);
    SinkRegistry::instance().register_factory("wordpress", make_wordpress_sink);

    // Создаём и запускаем worker.
    g_worker = std::make_unique<Worker>();
    g_worker->set_config(cfg);
    g_worker->set_data_dir(g_profiles_data_dir);
    g_worker->set_log_callback([](const std::string& msg) {
        if (g_api && g_host) g_api->log(g_host, LLAMA_LOG_INFO, msg.c_str());
    });
    g_worker->set_llm([](const std::string& system, const std::string& user,
                          std::string& response, std::string& error) -> bool {
        if (!g_api || !g_host) { error = "host unavailable"; return false; }
        char* out = nullptr;
        const int rc = (g_api->llm_complete_ex != nullptr)
            ? g_api->llm_complete_ex(g_host, system.c_str(), user.c_str(), &out)
            : g_api->llm_complete(g_host, (system + "\n\n" + user).c_str(), &out);
        if (rc != 1 || !out) {
            if (out) { error = out; g_api->free_string(g_host, out); }
            else { error = "LLM error (code " + std::to_string(rc) + ")"; }
            return false;
        }
        response = out;
        g_api->free_string(g_host, out);
        return true;
    });
    g_worker->set_cloud_checker([]() -> bool {
        if (!g_api || !g_host || !g_api->model_current) return false;
        char* j = g_api->model_current(g_host);
        if (!j) return false;
        std::string s(j);
        g_api->free_string(g_host, j);
        return s.find("\"kind\":\"cloud\"") != std::string::npos;
    });
    g_worker->start();

    // UI-зависимости.
    g_ui_deps.worker = g_worker.get();
    g_ui_deps.data_dir = g_profiles_data_dir;
    g_ui_deps.on_save = [](const Config& c) {
        if (g_config_store) g_config_store->set(c);
        if (g_worker) g_worker->set_config(c);
    };
    g_ui_deps.on_close = []() {
        if (g_api && g_host && g_window)
            g_api->window_set_visible(g_host, g_window, 0);
    };
    g_ui_deps.active_profile = g_active_profile;
    g_ui_deps.list_profiles = []() { return list_profiles(g_profiles_data_dir); };
    g_ui_deps.profile_load = [](const std::string& name) -> Config {
        {
            std::lock_guard<std::mutex> lk(g_profile_mutex);
            g_active_profile = name;
        }
        set_active_profile(g_profiles_data_dir, name);
        const Config c = load_profile(g_profiles_data_dir, name);
        if (g_config_store) g_config_store->set(c);
        if (g_worker) g_worker->set_config(c);
        return c;
    };
    g_ui_deps.profile_save = [](const std::string& name, const Config& c) {
        {
            std::lock_guard<std::mutex> lk(g_profile_mutex);
            g_active_profile = name;
        }
        save_profile(g_profiles_data_dir, name, c);
        if (g_config_store) g_config_store->set(c);
        if (g_worker) g_worker->set_config(c);
    };
    g_ui_deps.profile_delete = [](const std::string& name) {
        delete_profile(g_profiles_data_dir, name);
        std::lock_guard<std::mutex> lk(g_profile_mutex);
        if (name == g_active_profile) {
            auto list = list_profiles(g_profiles_data_dir);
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

    // Мост к ядру агента: news_tools использует ConfigStore и Worker.
    agent_bridge::set_config_store(g_config_store.get());
    agent_bridge::set_worker(g_worker.get());
    agent_bridge::set_host(host, api);

    return true;
}

void shutdown_news_subsystem() {
    if (g_worker) {
        g_worker->stop_and_join();
        g_worker.reset();
    }
    g_config_store.reset();
    g_host = nullptr;
    g_api = nullptr;
}

void register_news_commands(LlamaPluginHost* host, const LlamaHostApi* api,
                            LlamaPluginMenu* parent_menu) {
    if (!host || !api) return;
    g_window = api->window_register(host, "news_rewriter", "News Rewriter");
    api->command_register(host, "news_rewriter_run", [](void*) {
        if (g_worker) g_worker->post(Command{CmdType::RunNow});
    }, nullptr, "Run News Rewriter crawl", nullptr);
    api->command_register(host, "news_rewriter_open", [](void*) {
        if (g_api && g_host && g_window)
            g_api->window_set_visible(g_host, g_window, 1);
    }, nullptr, "Open News Rewriter window", nullptr);
    if (parent_menu) {
        api->menu_add_item(g_host, parent_menu, "Open News Rewriter",
                           "news_rewriter_open", nullptr);
        api->menu_add_item(g_host, parent_menu, "Run Crawl Now",
                           "news_rewriter_run", nullptr);
    }
}

void render_news_ui(LlamaPluginHost* host, const LlamaHostApi* api,
                    LlamaPluginWindow* window) {
    (void)host;
    (void)api;
    if (!g_window) g_window = window;
    if (!g_window) return;
    if (api->window_is_visible && api->window_is_visible(g_host, g_window) != 1)
        return;
    render_news_rewriter_window(g_ui_deps);
}

} // namespace news_rewriter

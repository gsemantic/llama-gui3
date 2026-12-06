// plugin_main.cpp — точка входа плагина tim_coder.
//
// Самодостаточный плагин-агент: экспортирует 5 функций ABI и регистрирует
// режим агента "tim_coder". Вся логика — в agent.cpp/tools.cpp/skills.cpp.
#include "plugins/plugin_api.h"

#include "agent.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace {

LlamaPluginHost* g_host = nullptr;
const LlamaHostApi* g_api = nullptr;

std::mutex g_busy_mutex;
std::atomic<bool> g_busy{false};
std::atomic<bool> g_cancel{false};

std::string get_setting(const std::string& key, const std::string& def) {
    if (!g_api || !g_api->settings_get) return def;
    char* v = g_api->settings_get(g_host, key.c_str());
    if (!v) return def;
    std::string s(v);
    if (g_api->free_string) g_api->free_string(g_host, v);
    return s.empty() ? def : s;
}

std::string resolve_skills_dir() {
    std::string s = get_setting("tim_coder.skills_dir", "");
    if (!s.empty()) return s;
    if (g_api && g_api->path_plugins_dir) {
        const char* pd = g_api->path_plugins_dir(g_host);
        if (pd && *pd) return std::string(pd) + "/tim_coder/skills";
    }
#ifdef TIM_CODER_SKILLS_DIR
    return std::string(TIM_CODER_SKILLS_DIR);
#else
    return std::string("skills");
#endif
}

char* on_message(LlamaPluginHost* host, const char* user_message, void* user_data) {
    (void)host; (void)user_data;
    if (!g_api || !g_host) return strdup("error: plugin not initialized");

    std::lock_guard<std::mutex> lk(g_busy_mutex);
    g_busy.store(true);
    g_cancel.store(false);

    tim::AgentConfig cfg;
    cfg.root = get_setting("tim_coder.project_root", ".");
    cfg.skills_dir = resolve_skills_dir();
    cfg.max_steps = 12;
    // Текстовый fallback вызовов — по умолчанию ВЫКЛ. Быстро включить:
    // настройка tim_coder.textual_tool_calls=1 или env
    // TIM_CODER_TEXTUAL_TOOL_CALLS=1.
    {
        std::string tv = get_setting("tim_coder.textual_tool_calls", "");
        if (tv.empty()) {
            if (const char* e = std::getenv("TIM_CODER_TEXTUAL_TOOL_CALLS")) tv = e;
        }
        cfg.textual_tool_calls = (tv == "1" || tv == "true" || tv == "on");
    }
    cfg.log = [](const std::string& m) {
        if (g_api && g_api->log)
            g_api->log(g_host, LLAMA_LOG_INFO, ("tim_coder: " + m).c_str());
    };

    tim::Agent agent(g_host, g_api, cfg);
    std::string result = agent.run(user_message ? user_message : "", g_cancel);

    g_busy.store(false);
    return strdup(result.c_str());
}

void on_stop(LlamaPluginHost* host, void* user_data) {
    (void)host; (void)user_data;
    g_cancel.store(true);
}

int is_busy(LlamaPluginHost* host, void* user_data) {
    (void)host; (void)user_data;
    return g_busy.load() ? 1 : 0;
}

} // namespace

extern "C" {

LLAMA_PLUGIN_EXPORT const char* ll_plugin_api_version(void) {
    return LLAMA_PLUGIN_API_VERSION;
}

LLAMA_PLUGIN_EXPORT const LlamaPluginInfo* ll_plugin_info(void) {
    static const LlamaPluginInfo info = {
        "tim_coder",
        TIM_CODER_VERSION,
        "Экспериментальный минимальный AI-кодер (bash/read/write/edit/glob/grep/list + навыки)",
        "llama-gui",
    };
    return &info;
}

LLAMA_PLUGIN_EXPORT int ll_plugin_init(LlamaPluginHost* host,
                                       const LlamaHostApi* api) {
    if (!host || !api) return 1;
    g_host = host;
    g_api = api;

    static LlamaPluginAgentMode mode = {};
    mode.name = "tim_coder";
    mode.display_name = "Tim Coder";
    mode.on_message = on_message;
    mode.on_stop = on_stop;
    mode.is_busy = is_busy;
    mode.user_data = nullptr;

    if (api->agent_mode_register) api->agent_mode_register(host, &mode);
    if (api->log) api->log(host, LLAMA_LOG_INFO, "tim_coder: agent mode registered");
    return 0;
}

LLAMA_PLUGIN_EXPORT void ll_plugin_render(void) {
    // Окна не используются: агент работает через основной чат.
}

LLAMA_PLUGIN_EXPORT void ll_plugin_shutdown(void) {
    g_cancel.store(true);
    // Дадим текущему ходу завершиться, чтобы колбэки не пришли в выгруженный код.
    for (int i = 0; i < 100 && g_busy.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    g_host = nullptr;
    g_api = nullptr;
}

} // extern "C"
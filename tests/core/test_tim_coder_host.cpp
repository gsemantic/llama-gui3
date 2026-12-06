// test_tim_coder_host.cpp — интеграционный тест tim_coder на РЕАЛЬНОМ хосте.
//
// Поднимает настоящие llama_gui::plugin::PluginManager + core::Settings +
// OpenRouterClient, грузит libtim_coder.so из build/plugins и вызывает
// agent_mode.on_message() с реальным сетевым запросом (cloud provider из
// настроек). Это проверяет именно хостовый путь llm_chat_stream, а не
// фейковый хост live-харнесса: видно, доезжают ли tools до провайдера и
// приходят ли нативные tool_calls.
//
// Требует сеть и ключ провайдера в profiles/.env (CUSTOM_CLOUD_API_KEY_AGNES).
// Провайдер/модель задаются ниже; при отсутствии ключа тест делает SKIP.

#include "plugins/plugin_manager.h"
#include "core/settings.h"
#include "ui/window_coordinator.h"
#include "imgui.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#ifndef TIM_CODER_SO_PATH
#define TIM_CODER_SO_PATH "build/plugins/libtim_coder.so"
#endif
#ifndef TIM_CODER_SKILLS_DIR
#define TIM_CODER_SKILLS_DIR "plugins/user_plugins/tim_coder/skills"
#endif
#ifndef TIM_CODER_PROFILES_DIR
#define TIM_CODER_PROFILES_DIR "profiles"
#endif

namespace fs = std::filesystem;

static void copy_file(const std::string& from, const std::string& to) {
    std::error_code ec;
    fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec);
}

int main(int argc, char** argv) {
    ImGui::CreateContext();
    llama_gui::ui::WindowCoordinator coordinator;

    // Изолированная папка плагинов: только tim_coder (не грузим wp_coder и пр.).
    const std::string pdir = "/tmp/tim_coder_host_plugins";
    std::error_code ec;
    fs::remove_all(pdir, ec);
    fs::create_directories(pdir, ec);
    copy_file(TIM_CODER_SO_PATH, pdir + "/libtim_coder.so");
    // Манифест лежит рядом с .so в build/plugins.
    const std::string so_dir =
        std::string(TIM_CODER_SO_PATH).substr(0, std::string(TIM_CODER_SO_PATH).find_last_of('/'));
    copy_file(so_dir + "/tim_coder.json", pdir + "/tim_coder.json");

    const std::string proj = "/tmp/tim_coder_host_proj";
    fs::remove_all(proj, ec);
    fs::create_directories(proj, ec);
    { std::ofstream(proj + "/a.txt") << "HELLO_FROM_A_TXT\n"; }

    llama_gui::core::Settings settings;
    settings.set_profiles_directory(TIM_CODER_PROFILES_DIR);
    settings.set_custom_setting("tim_coder.project_root", proj);
    settings.set_custom_setting("tim_coder.skills_dir", TIM_CODER_SKILLS_DIR);
    auto& cp = settings.cloud_provider();
    cp.enabled = true;
    cp.provider_name = "agnes";
    cp.endpoint_url = "https://apihub.agnes-ai.com/v1";
    cp.model_id = "agnes-3.0-flash";
    cp.timeout_ms = 120000;

    llama_gui::plugin::PluginSubsystems sub;
    sub.config_dir = ".";
    sub.data_dir = ".";
    sub.plugins_dir = pdir;
    sub.settings = &settings;
    sub.window_coordinator = &coordinator;

    llama_gui::plugin::PluginManager manager;
    if (!manager.initialize(sub)) {
        std::cerr << "SKIP/FAIL: PluginManager::initialize failed\n";
        return 2;
    }

    auto modes = manager.get_agent_modes();
    const LlamaPluginAgentMode* mode = nullptr;
    LlamaPluginHost* host = nullptr;
    for (const auto& m : modes) {
        if (m.mode && m.mode->name && std::string(m.mode->name) == "tim_coder") {
            mode = m.mode;
            host = m.host;
        }
    }
    if (!mode || !mode->on_message) {
        std::cerr << "FAIL: tim_coder agent mode not registered\n";
        return 1;
    }

    std::cout << "--- calling on_message via REAL host (agnes) ---\n";
    const bool custom_prompt = (argc > 1 && argv[1] && *argv[1]);
    const char* prompt =
        custom_prompt
            ? argv[1]
            : ("List the files in the project root, then read a.txt and show its "
               "exact contents.");
    char* res = mode->on_message(host, prompt, mode->user_data);
    std::string answer = res ? res : "";
    if (res) free(res);

    std::cout << "=== ANSWER ===\n" << answer << "\n=== END ===\n";

    bool ok = custom_prompt
                  ? (!answer.empty() && answer.rfind("error:", 0) != 0)
                  : (answer.find("HELLO_FROM_A_TXT") != std::string::npos);
    if (answer.find("http 401") != std::string::npos ||
        answer.find("no provider") != std::string::npos) {
        std::cerr << "SKIP: no provider key / auth (see answer above)\n";
        manager.shutdown();
        return 3;
    }
    std::cout << (ok ? "PASS: native host path works\n" : "FAIL: no file content\n");
    manager.shutdown();
    return ok ? 0 : 1;
}

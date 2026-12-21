#include "agents/hardware_doctor_agent.h"

#include "agents/agent_context.h"

#include "core/env_manager.h"
#include "core/model_router.h"
#include "core/net_utils.h"
#include "core/openrouter_client.h"
#include "core/system_probe.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iostream>

namespace agents {

namespace {

// Один облачный вызов через OpenAI-совместимый endpoint.
std::string call_cloud(const std::string& endpoint, const std::string& api_key,
                       const std::string& model, int timeout_ms,
                       const std::string& system_prompt,
                       const std::string& user_prompt) {
    if (endpoint.empty() || api_key.empty() || model.empty()) {
        return "";
    }
    try {
        llama_gui::core::OpenRouterClient client(api_key);
        client.set_timeout(timeout_ms);
        client.set_base_url(endpoint);

        llama_gui::core::OpenRouterRequestParams params;
        params.model = model;
        params.max_tokens = 1024;
        params.stream = false;
        params.messages.push_back({"system", system_prompt});
        params.messages.push_back({"user", user_prompt});

        const auto response = client.complete(params);
        return response.content;
    } catch (const std::exception& e) {
        std::cerr << "[hardware_doctor] cloud call failed: " << e.what()
                  << std::endl;
        return "";
    }
}

} // namespace

HardwareDoctorAgent::HardwareDoctorAgent() = default;
HardwareDoctorAgent::~HardwareDoctorAgent() = default;

const char* HardwareDoctorAgent::name() const { return "hardware_doctor"; }

const char* HardwareDoctorAgent::description() const {
    return "Probe hardware, inspect a GGUF model and propose llama-server settings";
}

const char* HardwareDoctorAgent::version() const { return "1.0.0"; }

bool HardwareDoctorAgent::initialize(AgentContext* context) {
    context_ = context;
    initialized_ = context != nullptr;
    return initialized_;
}

void HardwareDoctorAgent::shutdown() {
    context_ = nullptr;
    initialized_ = false;
    has_plan_ = false;
}

AgentCapability HardwareDoctorAgent::capabilities() const {
    return AgentCapability::SETTINGS_READ | AgentCapability::SETTINGS_WRITE |
           AgentCapability::LONG_RUNNING;
}

bool HardwareDoctorAgent::is_ready() const {
    return initialized_ && settings_ != nullptr;
}

AgentResult HardwareDoctorAgent::execute(const AgentRequest& request) {
    if (!initialized_) {
        return AgentResult::error("Agent not initialized");
    }
    if (!settings_) {
        return AgentResult::error("Settings are not attached to the agent");
    }

    std::string action = request.action();
    if (action.empty()) {
        action = "plan";
    }

    if (action == "probe") return handle_probe(request);
    if (action == "inspect") return handle_inspect(request);
    if (action == "plan") return handle_plan(request);
    if (action == "explain") return handle_explain(request);
    if (action == "apply") return handle_apply(request);

    return AgentResult::error(
        "Unknown action: " + action +
        ". Use probe|inspect|plan|explain|apply");
}

AgentResult HardwareDoctorAgent::handle_probe(const AgentRequest&) {
    const auto system = llama_gui::core::SystemProbe::probe(
        settings_->get_model_path(),
        settings_->server_runtime().server_binary_path);
    try {
        return AgentResult::success(nlohmann::json::parse(
            llama_gui::core::SystemProbe::to_json(system)));
    } catch (const std::exception& e) {
        return AgentResult::error(std::string("Failed to serialize probe: ") +
                                  e.what());
    }
}

AgentResult HardwareDoctorAgent::handle_inspect(const AgentRequest& request) {
    std::string path = request.get_param<std::string>("path", "");
    if (path.empty()) {
        path = settings_->get_model_path();
    }
    if (path.empty()) {
        return AgentResult::error(
            "No model path: pass path=... or set a model in Settings");
    }

    const auto model = llama_gui::core::inspect_model(path);
    if (!model.valid()) {
        return AgentResult::error("Cannot read GGUF model: " + path);
    }
    try {
        return AgentResult::success(nlohmann::json::parse(
            llama_gui::core::model_profile_json(model)));
    } catch (const std::exception& e) {
        return AgentResult::error(std::string("Failed to serialize model: ") +
                                  e.what());
    }
}

AgentResult HardwareDoctorAgent::handle_plan(const AgentRequest& request) {
    const bool refresh = request.get_param<bool>("refresh", false);
    if (!ensure_plan(refresh)) {
        return AgentResult::error("Failed to build the hardware plan");
    }
    try {
        auto data = nlohmann::json::parse(
            llama_gui::core::hardware_plan_json(plan_, *settings_));
        data["report"] = llama_gui::core::hardware_plan_report(plan_, *settings_);
        return AgentResult::success(data);
    } catch (const std::exception& e) {
        return AgentResult::error(std::string("Failed to serialize plan: ") +
                                  e.what());
    }
}

AgentResult HardwareDoctorAgent::handle_explain(const AgentRequest& request) {
    const bool refresh = request.get_param<bool>("refresh", false);
    if (!ensure_plan(refresh)) {
        return AgentResult::error("Failed to build the hardware plan");
    }

    std::string question = request.get_param<std::string>("question", "");
    if (question.empty()) {
        question = request.query();
    }

    const std::string system_prompt =
        "You are a hardware doctor for a local LLM running on llama.cpp. "
        "Explain what limits this machine (CPU threads, RAM, VRAM, MoE experts, "
        "mlock) and which recommended settings matter. Be concise and concrete. "
        "Do not invent numbers that are not in the report.";

    std::string user_prompt =
        "Machine and model report:\n\n" +
        llama_gui::core::hardware_plan_report(plan_, *settings_);
    if (!question.empty()) {
        user_prompt += "\nUser question: " + question + "\n";
    }
    user_prompt +=
        "\nAnswer in Russian. Structure: what limits performance, what to "
        "change in llama-server settings, what to fix in the OS.";

    const std::string answer = call_llm(system_prompt, user_prompt);
    if (answer.empty()) {
        return AgentResult::error(
            "LLM did not answer: configure a cloud model or start the local server");
    }
    return AgentResult::success({{"explanation", answer}});
}

AgentResult HardwareDoctorAgent::handle_apply(const AgentRequest& request) {
    if (!request.get_param<bool>("confirm", false)) {
        return AgentResult::error(
            "Refusing to write settings without confirm=true");
    }
    // Перед записью перепроверяем железо: план мог устареть.
    if (!ensure_plan(true)) {
        return AgentResult::error("Failed to build the hardware plan");
    }

    // Резервная копия профиля до применения.
    std::string backup_path;
    if (context_) {
        backup_path = (std::filesystem::path(context_->get_data_dir()) /
                       "hardware_profile_backup.json").string();
        std::error_code ec;
        const auto parent = std::filesystem::path(backup_path).parent_path();
        if (!parent.empty()) {
            std::filesystem::create_directories(parent, ec);
        }
        std::ofstream backup(backup_path);
        if (backup.is_open()) {
            backup << settings_->serialize_to_json();
        }
    }

    llama_gui::core::apply_hardware_recommendation(plan_.recommendation,
                                                   *settings_);

    bool saved = false;
    if (!settings_->get_current_profile_name().empty()) {
        saved = settings_->save_profile(settings_->get_current_profile_name());
    }

    return AgentResult::success({
        {"applied", true},
        {"profile_saved", saved},
        {"backup_path", backup_path},
        {"note", "Restart llama-server to apply the new settings"},
    });
}

bool HardwareDoctorAgent::ensure_plan(bool refresh) {
    if (!settings_) {
        return false;
    }
    if (has_plan_ && !refresh) {
        return true;
    }
    plan_ = llama_gui::core::build_hardware_plan(*settings_);
    has_plan_ = true;
    return true;
}

std::string HardwareDoctorAgent::call_llm(const std::string& system_prompt,
                                          const std::string& user_prompt) {
    if (settings_) {
        // 1) Роль strong из реестра маршрутизации: мощная облачная модель.
        //    При выключенной галочке «Enable cloud provider» удалённую роль
        //    не применяем (loopback-endpoint'ы остаются рабочими).
        const auto route =
            llama_gui::core::resolve_model_route(*settings_, "strong");
        const bool route_allowed =
            route.found && route.error.empty() &&
            (settings_->cloud_provider().enabled ||
             llama_gui::core::url_is_loopback(route.endpoint_url));
        if (route_allowed && !route.api_key.empty()) {
            std::string answer = call_cloud(
                route.endpoint_url, route.api_key, route.model_id,
                route.timeout_ms, system_prompt, user_prompt);
            if (!answer.empty()) {
                return answer;
            }
        }

        // 2) Основное облачное подключение из «Облачных сервисов».
        const auto& cloud = settings_->cloud_provider();
        if (cloud.enabled && !cloud.model_id.empty() &&
            !cloud.endpoint_url.empty()) {
            const std::string key_name =
                llama_gui::core::EnvManager::cloud_provider_api_key_name(
                    cloud.provider_name, cloud.endpoint_url);
            const std::string api_key = llama_gui::core::EnvManager::read_key(
                key_name, settings_->get_profiles_directory());
            std::string answer = call_cloud(
                cloud.endpoint_url, api_key, cloud.model_id, cloud.timeout_ms,
                system_prompt, user_prompt);
            if (!answer.empty()) {
                return answer;
            }
        }
    }

    // 3) Локальная модель через хост-колбэк.
    if (context_ && context_->has_llm()) {
        return context_->llm_complete(system_prompt, user_prompt);
    }
    return "";
}

} // namespace agents

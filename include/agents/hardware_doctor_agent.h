#pragma once

#include "agents/i_agent.h"
#include "core/hardware_profile.h"

#include <string>

namespace agents {

class AgentContext;

/**
 * @brief Агент-доктор: проба железа, план и объяснение моделью.
 *
 * Действия:
 * - `probe`   — снимок системы (CPU/RAM/GPU/диски/mlock);
 * - `inspect` — профиль GGUF-модели (параметр `path` или модель из настроек);
 * - `plan`    — рекомендация llama-server + diff против текущих настроек;
 * - `explain` — план (и вопрос пользователя) уходят в LLM;
 * - `apply`   — применить рекомендацию, только с `confirm=true`, с backup.
 *
 * Никакого shell: только типизированные операции с железом и настройками.
 */
class HardwareDoctorAgent : public IAgent {
public:
    HardwareDoctorAgent();
    ~HardwareDoctorAgent() override;

    const char* name() const override;
    const char* description() const override;
    const char* version() const override;

    bool initialize(AgentContext* context) override;
    AgentResult execute(const AgentRequest& request) override;
    void shutdown() override;
    AgentCapability capabilities() const override;
    bool is_ready() const override;

    /// Настройки приложения: источник пути к модели и приёмник рекомендации.
    void set_settings(llama_gui::core::Settings* settings) {
        settings_ = settings;
    }

private:
    AgentResult handle_probe(const AgentRequest& request);
    AgentResult handle_inspect(const AgentRequest& request);
    AgentResult handle_plan(const AgentRequest& request);
    AgentResult handle_explain(const AgentRequest& request);
    AgentResult handle_apply(const AgentRequest& request);

    /// Собрать план (или взять закэшированный).
    bool ensure_plan(bool refresh);

    /// Облачный маршрут strong → облачное подключение → локальный LLM.
    std::string call_llm(const std::string& system_prompt,
                         const std::string& user_prompt);

    AgentContext* context_ = nullptr;
    llama_gui::core::Settings* settings_ = nullptr;
    llama_gui::core::HardwarePlan plan_;
    bool has_plan_ = false;
    bool initialized_ = false;
};

} // namespace agents

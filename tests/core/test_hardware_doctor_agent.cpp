#include "../../include/agents/agent_context.h"
#include "../../include/agents/hardware_doctor_agent.h"
#include "../test_framework.h"

#include <filesystem>
#include <string>
#include <unistd.h>

using namespace agents;

namespace {

std::string temp_dir() {
    return (std::filesystem::temp_directory_path() /
            ("llama_gui_doctor_" + std::to_string(::getpid()))).string();
}

// Контекст и агент с привязанными настройками.
struct Fixture {
    llama_gui::core::Settings settings;
    AgentContext context;
    HardwareDoctorAgent agent;

    Fixture() {
        agent.set_settings(&settings);
        agent.initialize(&context);
    }
    ~Fixture() = default;
};

} // namespace

void test_metadata() {
    HardwareDoctorAgent agent;
    TEST_ASSERT_EQUAL(std::string(agent.name()), std::string("hardware_doctor"));
    TEST_ASSERT_FALSE(agent.is_ready());

    llama_gui::core::Settings settings;
    agent.set_settings(&settings);
    TEST_ASSERT_FALSE(agent.is_ready()); // без initialize
}

// probe и plan работают на реальной машине и отдают структурированный JSON.
void test_probe_and_plan() {
    Fixture f;

    const AgentResult probe =
        f.agent.execute(AgentRequest("hardware_doctor", "probe"));
    TEST_ASSERT_TRUE(probe.is_ok());
    TEST_ASSERT_TRUE(probe.data().contains("cpu"));
    TEST_ASSERT_TRUE(probe.data().contains("memory"));

    const AgentResult plan =
        f.agent.execute(AgentRequest("hardware_doctor", "plan"));
    TEST_ASSERT_TRUE(plan.is_ok());
    TEST_ASSERT_TRUE(plan.data().contains("recommendation"));
    TEST_ASSERT_TRUE(plan.data().contains("diff"));
    TEST_ASSERT_TRUE(plan.data().contains("report"));

    // План кэшируется: второй вызов не обязан перечитывать железо.
    const AgentResult cached =
        f.agent.execute(AgentRequest("hardware_doctor", "plan"));
    TEST_ASSERT_TRUE(cached.is_ok());
}

void test_inspect_errors() {
    Fixture f;

    // Путь не задан ни параметром, ни в настройках.
    TEST_ASSERT_FALSE(
        f.agent.execute(AgentRequest("hardware_doctor", "inspect")).is_ok());

    // Файла нет / это не GGUF.
    AgentRequest bad("hardware_doctor", "inspect");
    bad.with_param("path", "/nonexistent/model.gguf");
    TEST_ASSERT_FALSE(f.agent.execute(bad).is_ok());
}

// Без LLM и без облака explain честно отказывает.
void test_explain_without_llm() {
    Fixture f;
    const AgentResult result =
        f.agent.execute(AgentRequest("hardware_doctor", "explain"));
    TEST_ASSERT_FALSE(result.is_ok());
    TEST_ASSERT_TRUE(result.message().find("LLM") != std::string::npos);
}

// Локальный хост-колбэк используется, когда облако не настроено.
void test_explain_with_local_llm() {
    Fixture f;
    f.context.set_llm_complete(
        [](const std::string& system_prompt, const std::string& user_prompt) {
            return "sys=" + std::to_string(system_prompt.size()) +
                   " user=" + std::to_string(user_prompt.size());
        });

    AgentRequest request("hardware_doctor", "explain");
    request.with_param("question", "Почему медленно?");
    const AgentResult result = f.agent.execute(request);

    TEST_ASSERT_TRUE(result.is_ok());
    const std::string explanation = result.data().value("explanation", "");
    TEST_ASSERT_TRUE(explanation.find("sys=") == 0);
    TEST_ASSERT_TRUE(explanation.find("user=") != std::string::npos);
}

// Запись настроек запрещена без явного подтверждения.
void test_apply_requires_confirm() {
    Fixture f;
    const AgentResult result =
        f.agent.execute(AgentRequest("hardware_doctor", "apply"));
    TEST_ASSERT_FALSE(result.is_ok());
    TEST_ASSERT_TRUE(result.message().find("confirm") != std::string::npos);
}

// С confirm=true рекомендация применяется, а старая конфигурация
// сохраняется в backup.
void test_apply_writes_backup() {
    Fixture f;
    const std::string dir = temp_dir();
    f.context.set_data_dir(dir);

    AgentRequest request("hardware_doctor", "apply");
    request.with_param("confirm", true);
    const AgentResult result = f.agent.execute(request);

    TEST_ASSERT_TRUE(result.is_ok());
    TEST_ASSERT_TRUE(result.data().value("applied", false));

    const std::string backup = result.data().value("backup_path", "");
    TEST_ASSERT_FALSE(backup.empty());
    TEST_ASSERT_TRUE(std::filesystem::exists(backup));

    // Контекст применён согласованно: [chat].n_ctx == [batch].ctx_size.
    TEST_ASSERT_EQUAL(f.settings.batch().ctx_size, f.settings.chat().n_ctx);
    TEST_ASSERT_TRUE(f.settings.batch().threads >= 1);

    std::filesystem::remove_all(dir);
}

void test_unknown_action() {
    Fixture f;
    const AgentResult result =
        f.agent.execute(AgentRequest("hardware_doctor", "rm -rf"));
    TEST_ASSERT_FALSE(result.is_ok());
    TEST_ASSERT_TRUE(result.message().find("Unknown action") != std::string::npos);
}

int main() {
    REGISTER_TEST(test_metadata);
    REGISTER_TEST(test_probe_and_plan);
    REGISTER_TEST(test_inspect_errors);
    REGISTER_TEST(test_explain_without_llm);
    REGISTER_TEST(test_explain_with_local_llm);
    REGISTER_TEST(test_apply_requires_confirm);
    REGISTER_TEST(test_apply_writes_backup);
    REGISTER_TEST(test_unknown_action);
    return test::TestRunner::instance().run();
}

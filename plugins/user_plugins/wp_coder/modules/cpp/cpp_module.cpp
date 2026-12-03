#include "cpp_module.h"
#include "cpp_tools.h"
#include "cpp_prompts.h"

namespace coder {
namespace cpp {

namespace {

void cpp_init() {
    register_cpp_tools();
}

std::vector<ToolInfo> cpp_get_tools() { return {}; }

std::vector<Skill> cpp_get_skills() {
    return get_cpp_skills();
}

const char* cpp_get_system_prompt() {
    return kCppSystemPrompt;
}

void cpp_render_panel() {}
void cpp_load_settings(const std::string&) {}
void cpp_save_settings() {}
void cpp_shutdown() {}

} // anonymous namespace

static const CoderModule s_cpp_module = {
    "cpp",
    "C++",
    "CMake, ctest, cppcheck, clang-format, sanitizers",
    cpp_init,
    cpp_get_tools,
    cpp_get_skills,
    cpp_get_system_prompt,
    cpp_render_panel,
    cpp_load_settings,
    cpp_save_settings,
    cpp_shutdown
};

void register_module() {
    ModuleRegistry::instance().register_module(&s_cpp_module);
}

} // namespace cpp
} // namespace coder
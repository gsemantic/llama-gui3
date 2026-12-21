// mode_profile.h — профиль режима агента.
//
// Режим — это не отдельный плагин: один .so регистрирует несколько режимов,
// и каждый несёт свой профиль (промпт, группы инструментов, теги навыков,
// роль модели, сессию). Ядро цикла при этом одно.
#pragma once

#include "agent_ns.h"

#include <string>

namespace AGENT_NS {

struct ModeProfile {
    std::string name;          // имя режима в ABI (agent_mode_register)
    std::string display_name;  // человеческое имя в селекторе чата
    // Группы инструментов: "full" или список через запятую (fs.read,
    // fs.write, exec, web, rag, image, memory, session, todo, ask_user,
    // news.domain, settings.domain).
    std::string tool_groups = "full";
    // Тег режима для навыков из front-matter ("Modes: helper").
    std::string skill_tags;
    // Роль модели по умолчанию (пусто — модель сессии).
    std::string model_role;
    // Пространство имён сессии: <data_dir>/<plugin>/<mode>/...
    std::string session_namespace;
    int max_steps = 30;
    bool compact = true;
    // Подсказка о правах режима для промпта/UI.
    std::string permissions_hint;
};

} // namespace AGENT_NS

// tools_base.h — общие типы инструментов агента.
//
// Живут в общем ядре, потому что их используют и цикл агента (AgentHooks),
// и предметные инструменты каждого плагина.
#pragma once

#include "agent_ns.h"

#include <algorithm>
#include <string>
#include <vector>

namespace AGENT_NS {

struct ToolSpec {
    std::string name;
    std::string description;
    std::string parameters_json;  // JSON Schema (объект)
    // Группы возможностей инструмента: fs.read, fs.write, exec, web, rag,
    // image, memory, session, todo, ask_user, news.domain, settings.domain.
    // Профиль режима перечисляет группы, а манифест плагина задаёт верхнюю
    // границу. Инструмент доступен, только если разрешены ВСЕ его группы.
    std::vector<std::string> groups;
};

struct ToolResult {
    std::string text;
    bool is_error = false;
};

// Разрешён ли инструмент с такими группами в профиле.
//
// Алиасы сохраняют прежнее поведение:
//   full/""   — всё;
//   code      — всё, кроме web и image;
//   minimal   — fs.read, fs.write, exec, todo, ask_user.
// Любое другое значение — явный список групп через запятую (профиль режима,
// например "fs.read,rag,news.domain"). Инструмент доступен, только если
// разрешены ВСЕ его группы: орган с побочным доступом не просачивается.
inline bool tool_profile_allows(const std::string& profile,
                                const std::vector<std::string>& groups) {
    auto has = [&groups](const std::string& g) {
        return std::find(groups.begin(), groups.end(), g) != groups.end();
    };
    if (profile.empty() || profile == "full") return true;
    if (profile == "code") return !has("web") && !has("image");
    if (profile == "minimal") {
        static const char* const core[] = {"fs.read", "fs.write", "exec",
                                           "todo", "ask_user"};
        for (const std::string& g : groups) {
            bool ok = false;
            for (const char* c : core) ok = ok || g == c;
            if (!ok) return false;
        }
        return true;
    }

    std::vector<std::string> allowed;
    size_t pos = 0;
    while (pos <= profile.size()) {
        const size_t comma = profile.find(',', pos);
        std::string g = profile.substr(
            pos, comma == std::string::npos ? std::string::npos : comma - pos);
        const size_t b = g.find_first_not_of(" \t");
        const size_t e = g.find_last_not_of(" \t");
        g = (b == std::string::npos) ? std::string() : g.substr(b, e - b + 1);
        if (!g.empty()) allowed.push_back(g);
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    for (const std::string& g : groups) {
        if (std::find(allowed.begin(), allowed.end(), g) == allowed.end())
            return false;
    }
    return true;
}

// Группы базовых инструментов по имени. Предметные инструменты задают
// группы сами (например, news.domain или settings.domain).
inline std::vector<std::string> base_tool_groups(const std::string& name) {
    if (name == "bash") return {"exec"};
    if (name == "read" || name == "list" || name == "glob" ||
        name == "grep")
        return {"fs.read"};
    // Карта проекта и терминал хоста читают, но в minimal их не было:
    // отдельная группа сохраняет прежнее поведение алиаса.
    if (name == "repo_map") return {"fs.read", "project.map"};
    if (name == "terminal_log") return {"fs.read", "host.log"};
    if (name == "write" || name == "edit") return {"fs.write"};
    if (name == "rag_index" || name == "rag_query") return {"rag"};
    if (name == "memory_search" || name == "memory_index" ||
        name == "archive_search")
        return {"memory"};
    if (name == "session_list" || name == "session_resume" ||
        name == "session_new" || name == "metrics")
        return {"session"};
    if (name == "ask_user") return {"ask_user"};
    if (name == "todo") return {"todo"};
    if (name == "switch_mode") return {"mode.switch"};
    if (name == "delegate") return {"agent.delegate"};
    if (name == "review") return {"agent.review"};
    if (name == "review_loop") return {"agent.review"};
    if (name == "role_info") return {"agent.delegate"};
    if (name == "settings_get" || name == "settings_diff" ||
        name == "settings_set")
        return {"settings.domain"};
    if (name == "web_render" || name == "browser" || name == "web_search") return {"web"};
    if (name == "generate_image") return {"image"};
    return {};
}

} // namespace AGENT_NS

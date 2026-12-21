// skills.cpp — загрузка markdown-навыков.
#include "skills.h"

#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace AGENT_NS {

namespace {

std::string read_all(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

Skill parse_skill(const std::string& text) {
    Skill sk;
    sk.body = text;
    std::istringstream in(text);
    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (first) {
            first = false;
            if (t.rfind("# ", 0) == 0) sk.name = trim(t.substr(2));
        }
        if (sk.description.empty() && t.rfind("Description:", 0) == 0)
            sk.description = trim(t.substr(std::string("Description:").size()));
        if (t.rfind("Modes:", 0) == 0) {
            const std::string list = t.substr(std::string("Modes:").size());
            size_t pos = 0;
            while (pos <= list.size()) {
                const size_t comma = list.find(',', pos);
                const std::string m = trim(list.substr(
                    pos, comma == std::string::npos ? std::string::npos
                                                   : comma - pos));
                if (!m.empty()) sk.modes.push_back(m);
                if (comma == std::string::npos) break;
                pos = comma + 1;
            }
        }
    }
    if (sk.name.empty()) sk.name = "skill";
    return sk;
}

} // namespace

std::vector<Skill> load_skills(const std::string& dir) {
    std::vector<Skill> out;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return out;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (!e.is_regular_file()) continue;
        if (e.path().extension() != ".md") continue;
        Skill sk = parse_skill(read_all(e.path()));
        sk.path = e.path().string();
        out.push_back(std::move(sk));
    }
    return out;
}

std::string skills_prompt(const std::vector<Skill>& skills,
                          const std::string& mode,
                          const std::string& tag_filter) {
    if (skills.empty() || mode == "off") return "";

    // Навык с чужими Modes не попадает даже в индекс: режим не должен знать
    // о возможностях, которых у него нет.
    auto matches = [&tag_filter](const Skill& s) {
        if (tag_filter.empty() || s.modes.empty()) return true;
        for (const auto& m : s.modes) {
            if (m == tag_filter) return true;
        }
        return false;
    };
    std::vector<const Skill*> visible;
    for (const auto& s : skills) {
        if (matches(s)) visible.push_back(&s);
    }
    if (visible.empty()) return "";

    std::ostringstream os;
    os << "\n\n## НАВЫКИ\n";
    if (mode == "index") {
        // Прогрессивная выдача: тело навыка не платит токенами на каждом
        // шаге, пока задача действительно не потребует его.
        os << "Доступные навыки (применяй, когда задача подходит под "
              "описание; полное тело читай через read, только если нужно):\n";
        for (const Skill* s : visible) {
            os << "- " << s->name;
            if (!s->description.empty()) os << " — " << s->description;
            if (!s->path.empty()) os << " (read " << s->path << ")";
            os << "\n";
        }
        return os.str();
    }
    os << "Доступные навыки (применяй, когда задача подходит под описание):\n";
    for (const Skill* s : visible) {
        os << "\n### " << s->name;
        if (!s->description.empty()) os << " — " << s->description;
        os << "\n" << s->body << "\n";
    }
    return os.str();
}

} // namespace AGENT_NS
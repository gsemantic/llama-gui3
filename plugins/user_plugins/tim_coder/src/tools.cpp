// tools.cpp — реализация базовых инструментов.
#include "tools.h"

#include <fnmatch.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace tim {

namespace {

std::string read_file(const std::string& path, std::string* err) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { if (err) *err = "cannot open: " + path; return {}; }
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Безопасное соединение root +相对ный путь (без выхода за root).
fs::path resolve(const std::string& root, const std::string& p) {
    fs::path base(root);
    fs::path rel(p);
    if (rel.is_absolute()) return rel;
    return base / rel;
}

std::string rel_to(const std::string& root, const fs::path& p) {
    std::error_code ec;
    fs::path r = fs::relative(p, fs::path(root), ec);
    if (ec) return p.string();
    return r.string();
}

ToolResult tool_bash(const Json& a, const std::string& root) {
    std::string cmd = json_string(a, "command");
    if (cmd.empty()) return {"error: missing command", true};

    // Команды выполняются в корне проекта. popen не умеет менять каталог,
    // поэтому заходим в root внутри самой команды. Кавычки экранируем —
    // путь может содержать пробелы и одинарные кавычки.
    if (!root.empty()) {
        std::string esc;
        esc.reserve(root.size());
        for (char c : root) {
            if (c == '\'') esc += "'\\''";
            else esc += c;
        }
        cmd = "cd '" + esc + "' && (" + cmd + ")";
    }
    std::string out;
    FILE* pipe = ::popen(cmd.c_str(), "r");
    if (!pipe) return {"error: popen failed", true};
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), pipe)) > 0) out.append(buf, n);
    int rc = ::pclose(pipe);
    std::ostringstream os;
    os << out;
    if (rc != 0) os << "\n[exit code " << (rc >> 8) << "]";
    std::string text = os.str();
    if (text.size() > 30000) text = text.substr(0, 30000) + "\n...[truncated]";
    return {text, rc != 0};
}

ToolResult tool_read(const Json& a, const std::string& root) {
    std::string path = json_string(a, "path");
    if (path.empty()) return {"error: missing path", true};
    std::string err;
    std::string content = read_file(resolve(root, path).string(), &err);
    if (!err.empty()) return {err, true};
    long long offset = json_int(a, "offset", 0);
    long long limit = json_int(a, "limit", 0);
    std::istringstream in(content);
    std::string line;
    std::ostringstream os;
    long long idx = 0, printed = 0;
    while (std::getline(in, line)) {
        if (idx < offset) { ++idx; continue; }
        if (limit > 0 && printed >= limit) break;
        os << (idx + 1) << "\t" << line << "\n";
        ++idx; ++printed;
    }
    return {os.str(), false};
}

ToolResult tool_write(const Json& a, const std::string& root) {
    std::string path = json_string(a, "path");
    if (path.empty()) return {"error: missing path", true};
    std::string content = json_string(a, "content");
    fs::path full = resolve(root, path);
    std::error_code ec;
    if (full.has_parent_path()) fs::create_directories(full.parent_path(), ec);
    std::ofstream f(full, std::ios::binary | std::ios::trunc);
    if (!f) return {"error: cannot write: " + full.string(), true};
    f << content;
    return {"wrote " + std::to_string(content.size()) + " bytes to " + path, false};
}

ToolResult tool_edit(const Json& a, const std::string& root) {
    std::string path = json_string(a, "path");
    std::string old_s = json_string(a, "old");
    std::string new_s = json_string(a, "new");
    bool all = a.get("replace_all").as_bool(false);
    if (path.empty()) return {"error: missing path", true};
    std::string content = read_file(resolve(root, path).string(), nullptr);
    if (old_s.empty()) return {"error: old string is empty", true};
    size_t pos = content.find(old_s);
    if (pos == std::string::npos) return {"error: old string not found", true};
    size_t count = 0;
    if (all) {
        std::string out;
        size_t p = 0;
        for (;;) {
            size_t q = content.find(old_s, p);
            if (q == std::string::npos) { out += content.substr(p); break; }
            out += content.substr(p, q - p);
            out += new_s;
            p = q + old_s.size();
            ++count;
        }
        content.swap(out);
    } else {
        content.replace(pos, old_s.size(), new_s);
        count = 1;
    }
    std::ofstream f(resolve(root, path), std::ios::binary | std::ios::trunc);
    if (!f) return {"error: cannot write: " + path, true};
    f << content;
    return {"replaced " + std::to_string(count) + " occurrence(s) in " + path, false};
}

ToolResult tool_list(const Json& a, const std::string& root) {
    std::string path = json_string(a, "path");
    fs::path dir = path.empty() ? fs::path(root) : resolve(root, path);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return {"error: not a directory: " + dir.string(), true};
    std::ostringstream os;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        os << (e.is_directory() ? "d " : "f ") << e.path().filename().string() << "\n";
    }
    return {os.str(), false};
}

ToolResult tool_glob(const Json& a, const std::string& root) {
    std::string pattern = json_string(a, "pattern");
    if (pattern.empty()) return {"error: missing pattern", true};
    fs::path base = json_string(a, "path").empty() ? fs::path(root)
                                                   : resolve(root, json_string(a, "path"));
    std::error_code ec;
    std::ostringstream os;
    size_t count = 0;
    for (const auto& e : fs::recursive_directory_iterator(base, ec)) {
        if (count >= 200) { os << "...[truncated]\n"; break; }
        std::string name = e.path().filename().string();
        if (fnmatch(pattern.c_str(), name.c_str(), 0) == 0) {
            os << rel_to(root, e.path()) << "\n";
            ++count;
        }
    }
    return {os.str(), false};
}

ToolResult tool_grep(const Json& a, const std::string& root) {
    std::string pattern = json_string(a, "pattern");
    if (pattern.empty()) return {"error: missing pattern", true};
    fs::path base = json_string(a, "path").empty() ? fs::path(root)
                                                   : resolve(root, json_string(a, "path"));
    std::string include = json_string(a, "include");
    std::error_code ec;
    std::ostringstream os;
    size_t hits = 0;
    for (const auto& e : fs::recursive_directory_iterator(base, ec)) {
        if (!e.is_regular_file()) continue;
        if (hits >= 100) { os << "...[truncated]\n"; break; }
        if (!include.empty() &&
            fnmatch(include.c_str(), e.path().filename().string().c_str(), 0) != 0)
            continue;
        std::ifstream f(e.path());
        if (!f) continue;
        std::string line;
        long long ln = 0;
        while (std::getline(f, line)) {
            ++ln;
            if (line.find(pattern) != std::string::npos) {
                os << rel_to(root, e.path()) << ":" << ln << ": " << line << "\n";
                ++hits;
                if (hits >= 100) break;
            }
        }
    }
    if (hits == 0) return {"no matches", false};
    return {os.str(), false};
}

} // namespace

std::vector<ToolSpec> tool_specs() {
    return {
        {"bash", "Run a shell command in the project root. Returns stdout+stderr and exit code.",
         R"({"type":"object","properties":{"command":{"type":"string"}},"required":["command"]})"},
        {"read", "Read a file with line numbers. Optional offset/limit (0-based offset).",
         R"({"type":"object","properties":{"path":{"type":"string"},"offset":{"type":"integer"},"limit":{"type":"integer"}},"required":["path"]})"},
        {"write", "Write (overwrite) a file with the given content.",
         R"({"type":"object","properties":{"path":{"type":"string"},"content":{"type":"string"}},"required":["path","content"]})"},
        {"edit", "Replace an exact string in a file. Set replace_all for all occurrences.",
         R"({"type":"object","properties":{"path":{"type":"string"},"old":{"type":"string"},"new":{"type":"string"},"replace_all":{"type":"boolean"}},"required":["path","old","new"]})"},
        {"list", "List directory entries (relative to project root).",
         R"({"type":"object","properties":{"path":{"type":"string"}}})"},
        {"glob", "Find files by name pattern (fnmatch, e.g. *.cpp).",
         R"({"type":"object","properties":{"pattern":{"type":"string"},"path":{"type":"string"}},"required":["pattern"]})"},
        {"grep", "Search file contents for a substring. Optional include glob.",
         R"({"type":"object","properties":{"pattern":{"type":"string"},"path":{"type":"string"},"include":{"type":"string"}},"required":["pattern"]})"},
    };
}

std::string build_tools_json() {
    Json arr = Json::array();
    for (const auto& s : tool_specs()) {
        Json fn = Json::object();
        fn.set("name", Json(s.name));
        fn.set("description", Json(s.description));
        std::string perr;
        Json params;
        if (Json::parse(s.parameters_json, params, &perr)) fn.set("parameters", params);
        else fn.set("parameters", Json::object());
        Json entry = Json::object();
        entry.set("type", Json(std::string("function")));
        entry.set("function", fn);
        arr.push_back(entry);
    }
    return arr.dump();
}

ToolResult execute_tool(const std::string& name, const Json& args,
                        const std::string& root) {
    if (name == "bash") return tool_bash(args, root);
    if (name == "read") return tool_read(args, root);
    if (name == "write") return tool_write(args, root);
    if (name == "edit") return tool_edit(args, root);
    if (name == "list") return tool_list(args, root);
    if (name == "glob") return tool_glob(args, root);
    if (name == "grep") return tool_grep(args, root);
    return {"error: unknown tool: " + name, true};
}

} // namespace tim
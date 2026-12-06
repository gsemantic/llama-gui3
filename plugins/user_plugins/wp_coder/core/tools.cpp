/*
 * tools.cpp — базовый набор инструментов (см. tools.h).
 */
#include "core/tools.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>

namespace coder {

namespace fs = std::filesystem;

namespace {

std::string g_project_dir;

/* Разбор схемы-литерала; при ошибке — пустой объект (схема необязательна). */
Json parse_schema(const char* text) {
    Json j;
    std::string err;
    if (!Json::parse(text, j, &err)) return Json::make_object();
    return j;
}

bool read_file_bytes(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

/* Абсолютный путь: относительный разрешается от корня проекта. */
fs::path resolve(const std::string& path) {
    fs::path p(path);
    if (p.is_relative() && !g_project_dir.empty()) p = fs::path(g_project_dir) / p;
    return p;
}

std::string rel_or_abs(const fs::path& p) {
    std::error_code ec;
    fs::path abs = fs::absolute(p, ec);
    if (ec) return p.string();
    return abs.string();
}

/* Простой glob → regex: ** — любой путь, * — сегмент, ? — символ. */
std::string glob_to_regex(const std::string& glob) {
    std::string re = "^";
    for (size_t i = 0; i < glob.size(); ++i) {
        char c = glob[i];
        if (c == '*') {
            if (i + 1 < glob.size() && glob[i + 1] == '*') {
                ++i;
                if (i + 1 < glob.size() && glob[i + 1] == '/') {
                    ++i;
                    re += "(?:.*/)?";
                } else {
                    re += ".*";
                }
            } else {
                re += "[^/]*";
            }
        } else if (c == '?') {
            re += "[^/]";
        } else if (c == '.') {
            re += "\\.";
        } else if (c == '/' || c == '\\') {
            re += "/";
        } else {
            re += c;
        }
    }
    re += "$";
    return re;
}

std::string tool_read_file(const Json& args) {
    const std::string path = args.get_string("path");
    if (path.empty()) return "Ошибка: не указан path";
    const int offset = args.get_int("offset", 1);
    const int limit = args.get_int("limit", 2000);
    std::string data;
    if (!read_file_bytes(resolve(path), data))
        return "Ошибка: файл не прочитан: " + path;

    std::istringstream in(data);
    std::string line;
    std::ostringstream out;
    int n = 0;
    int idx = 0;
    while (std::getline(in, line)) {
        ++idx;
        if (idx < offset) continue;
        if (n >= limit) {
            out << "... (обрезано, всего строк больше)\n";
            break;
        }
        out << idx << ": " << line << "\n";
        ++n;
    }
    return out.str();
}

std::string tool_write_file(const Json& args) {
    const std::string path = args.get_string("path");
    const std::string content = args.get_string("content");
    if (path.empty()) return "Ошибка: не указан path";
    fs::path p = resolve(path);
    std::error_code ec;
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return "Ошибка: файл не записан: " + path;
    f << content;
    return "Записано: " + rel_or_abs(p) + " (" + std::to_string(content.size()) + " байт)";
}

std::string tool_edit_file(const Json& args) {
    const std::string path = args.get_string("path");
    const std::string old_s = args.get_string("old_string");
    const std::string new_s = args.get_string("new_string");
    const bool replace_all = args.as_bool(false);
    if (path.empty() || old_s.empty()) return "Ошибка: нужны path и old_string";
    std::string data;
    if (!read_file_bytes(resolve(path), data))
        return "Ошибка: файл не прочитан: " + path;

    size_t pos = data.find(old_s);
    if (pos == std::string::npos) return "Ошибка: old_string не найден";
    if (!replace_all && data.find(old_s, pos + old_s.size()) != std::string::npos)
        return "Ошибка: old_string встречается более одного раза (используй replace_all)";

    if (replace_all) {
        std::string out;
        size_t start = 0;
        while ((pos = data.find(old_s, start)) != std::string::npos) {
            out.append(data, start, pos - start);
            out += new_s;
            start = pos + old_s.size();
        }
        out.append(data, start, std::string::npos);
        data.swap(out);
    } else {
        data.replace(pos, old_s.size(), new_s);
    }

    std::ofstream f(resolve(path), std::ios::binary | std::ios::trunc);
    if (!f) return "Ошибка: файл не записан: " + path;
    f << data;
    return "Изменено: " + rel_or_abs(resolve(path));
}

std::string tool_list_dir(const Json& args) {
    const std::string path = args.get_string("path", ".");
    std::error_code ec;
    fs::path p = resolve(path);
    if (!fs::is_directory(p, ec)) return "Ошибка: не каталог: " + path;
    std::ostringstream out;
    int n = 0;
    for (const auto& e : fs::directory_iterator(p, ec)) {
        if (n++ >= 500) { out << "... (обрезано)\n"; break; }
        out << (e.is_directory() ? "[dir] " : "      ") << e.path().filename().string() << "\n";
    }
    return out.str();
}

std::string tool_glob(const Json& args) {
    const std::string pattern = args.get_string("pattern", "**/*");
    const std::string base = args.get_string("path", ".");
    const int limit = args.get_int("limit", 100);
    std::error_code ec;
    fs::path root = resolve(base);
    std::regex re;
    try {
        re = std::regex(glob_to_regex(pattern));
    } catch (const std::exception& e) {
        return std::string("Ошибка: плохой шаблон: ") + e.what();
    }
    std::ostringstream out;
    int n = 0;
    for (const auto& e : fs::recursive_directory_iterator(root, ec)) {
        if (!e.is_regular_file()) continue;
        std::error_code ec2;
        std::string rel = fs::relative(e.path(), root, ec2).generic_string();
        if (ec2) rel = e.path().filename().string();
        if (std::regex_match(rel, re)) {
            out << rel_or_abs(e.path()) << "\n";
            if (++n >= limit) break;
        }
    }
    return out.str();
}

std::string tool_grep(const Json& args) {
    const std::string pattern = args.get_string("pattern");
    const std::string base = args.get_string("path", ".");
    const std::string include = args.get_string("include");
    const int limit = args.get_int("limit", 100);
    if (pattern.empty()) return "Ошибка: не указан pattern";
    std::error_code ec;
    fs::path root = resolve(base);
    std::ostringstream out;
    int n = 0;
    auto want = [&](const fs::path& p) {
        if (include.empty()) return true;
        return p.filename().string().find(include) != std::string::npos;
    };
    for (const auto& e : fs::recursive_directory_iterator(root, ec)) {
        if (!e.is_regular_file() || !want(e.path())) continue;
        std::string data;
        if (!read_file_bytes(e.path(), data)) continue;
        std::istringstream in(data);
        std::string line;
        int ln = 0;
        while (std::getline(in, line)) {
            ++ln;
            if (line.find(pattern) != std::string::npos) {
                out << rel_or_abs(e.path()) << ":" << ln << ": " << line << "\n";
                if (++n >= limit) return out.str();
            }
        }
    }
    return out.str();
}

std::string tool_bash(const Json& args) {
    const std::string cmd = args.get_string("command");
    if (cmd.empty()) return "Ошибка: не указана command";
    std::string full = cmd + " 2>&1";
    FILE* pipe = popen(full.c_str(), "r");
    if (!pipe) return "Ошибка: не удалось запустить команду";
    std::ostringstream out;
    char buf[4096];
    size_t got;
    while ((got = fread(buf, 1, sizeof(buf), pipe)) > 0) out.write(buf, got);
    int rc = pclose(pipe);
    std::string s = out.str();
    if (rc != 0) s += "\n[exit code " + std::to_string(rc) + "]";
    return s;
}

} // namespace

Tools& Tools::instance() {
    static Tools t;
    return t;
}

void Tools::register_tool(ToolDef def) {
    for (auto& t : tools_)
        if (t.name == def.name) { t = std::move(def); return; }
    tools_.push_back(std::move(def));
}

const ToolDef* Tools::find(const std::string& name) const {
    for (const auto& t : tools_)
        if (t.name == name) return &t;
    return nullptr;
}

std::vector<std::string> Tools::names() const {
    std::vector<std::string> out;
    for (const auto& t : tools_) out.push_back(t.name);
    return out;
}

std::string Tools::specs_json() const {
    Json arr = Json::make_array();
    for (const auto& t : tools_) {
        Json fn = Json::make_object();
        fn.set("name", Json::make_string(t.name));
        fn.set("description", Json::make_string(t.description));
        fn.set("parameters", t.parameters.is_object() ? t.parameters : Json::make_object());
        Json entry = Json::make_object();
        entry.set("type", Json::make_string("function"));
        entry.set("function", fn);
        arr.push_back(entry);
    }
    return arr.dump();
}

void set_project_dir(const std::string& dir) { g_project_dir = dir; }
const std::string& project_dir() { return g_project_dir; }

void register_builtin_tools() {
    Tools& t = Tools::instance();

    {
        ToolDef d;
        d.name = "read_file";
        d.description = "Прочитать текстовый файл. Аргументы: path, offset (с 1), limit.";
        d.parameters = parse_schema(R"({"type":"object","properties":{"path":{"type":"string"},"offset":{"type":"integer"},"limit":{"type":"integer"}},"required":["path"]})");
        d.handler = tool_read_file;
        t.register_tool(std::move(d));
    }
    {
        ToolDef d;
        d.name = "write_file";
        d.description = "Создать или полностью перезаписать текстовый файл. Аргументы: path, content.";
        d.parameters = parse_schema(R"({"type":"object","properties":{"path":{"type":"string"},"content":{"type":"string"}},"required":["path","content"]})");
        d.handler = tool_write_file;
        t.register_tool(std::move(d));
    }
    {
        ToolDef d;
        d.name = "edit_file";
        d.description = "Заменить фрагмент в файле. Аргументы: path, old_string, new_string, replace_all.";
        d.parameters = parse_schema(R"({"type":"object","properties":{"path":{"type":"string"},"old_string":{"type":"string"},"new_string":{"type":"string"},"replace_all":{"type":"boolean"}},"required":["path","old_string","new_string"]})");
        d.handler = tool_edit_file;
        t.register_tool(std::move(d));
    }
    {
        ToolDef d;
        d.name = "list_dir";
        d.description = "Список файлов каталога. Аргументы: path.";
        d.parameters = parse_schema(R"({"type":"object","properties":{"path":{"type":"string"}}})");
        d.handler = tool_list_dir;
        t.register_tool(std::move(d));
    }
    {
        ToolDef d;
        d.name = "glob";
        d.description = "Найти файлы по шаблону. Аргументы: pattern (например **/*.ts), path, limit.";
        d.parameters = parse_schema(R"({"type":"object","properties":{"pattern":{"type":"string"},"path":{"type":"string"},"limit":{"type":"integer"}},"required":["pattern"]})");
        d.handler = tool_glob;
        t.register_tool(std::move(d));
    }
    {
        ToolDef d;
        d.name = "grep";
        d.description = "Поиск подстроки в файлах. Аргументы: pattern, path, include, limit.";
        d.parameters = parse_schema(R"({"type":"object","properties":{"pattern":{"type":"string"},"path":{"type":"string"},"include":{"type":"string"},"limit":{"type":"integer"}},"required":["pattern"]})");
        d.handler = tool_grep;
        t.register_tool(std::move(d));
    }
    {
        ToolDef d;
        d.name = "bash";
        d.description = "Выполнить shell-команду и вернуть её вывод. Аргумент: command.";
        d.parameters = parse_schema(R"({"type":"object","properties":{"command":{"type":"string"}},"required":["command"]})");
        d.handler = tool_bash;
        t.register_tool(std::move(d));
    }
}

} // namespace coder
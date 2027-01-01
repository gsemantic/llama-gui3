// repomap.cpp — карта репозитория: файлы + символы, локально и из кэша.
//
// Экономика важнее полноты:
//   - ни одного сетевого вызова: символы берёт хост (tree-sitter уже в
//     процессе) или дешёвый текстовый скан;
//   - файл переразбирается только при смене mtime/size (кэш на диске);
//   - вывод жёстко ограничен max_chars: карта не должна стоить дороже,
//     чем десятки grep/read, которые она заменяет.
#include "repomap.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <numeric>
#include <set>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace tim {
namespace {

constexpr size_t kMaxFileBytes = 2 * 1024 * 1024;
constexpr size_t kMaxSymbolsPerFile = 60;
constexpr size_t kMaxRefsPerFile = 80;
constexpr size_t kMaxWalkEntries = 200000;
constexpr long long kDefaultMaxChars = 5000;
constexpr long long kMaxCharsCap = 20000;
constexpr long long kDefaultMaxFiles = 1000;
constexpr long long kMaxFilesCap = 3000;
// Версия формата кэша и логики разбора. Старый файл не переиспользуется:
// иначе новые символы/импорты/ссылки не появятся до ручного refresh=true.
// v3: ссылки символов из AST (refs в ответе хоста).
constexpr long long kCacheVersion = 3;

unsigned long long fnv1a64(const std::string& s) {
    unsigned long long h = 1469598103934665603ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string key_hex(unsigned long long h) {
    char buf[32] = {0};
    std::snprintf(buf, sizeof(buf), "%016llx", h);
    return std::string(buf);
}

std::string lower_ascii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

bool starts_with(const std::string& s, const char* p) {
    return s.rfind(p, 0) == 0;
}

bool is_ident_char(char c) {
    return std::isalnum((unsigned char)c) || c == '_' || c == ':' || c == '~';
}

struct Sym {
    std::string kind;
    std::string name;
    std::string parent;
    int line = 0;
    int end_line = 0;
};

// Ссылка из AST хоста: вызов или include. Имя короткое (load_settings,
// settings.h), строка 1-based. Текстовый скан ссылок не даёт: догадка не
// должна выглядеть как граф вызовов.
struct SymRef {
    std::string kind;
    std::string name;
    int line = 0;
};

struct FileEntry {
    std::string rel;
    long long mtime = 0;
    long long size = 0;
    bool ast = false;
    std::string lang;
    std::vector<Sym> symbols;
    std::vector<std::string> refs;
    std::vector<SymRef> sym_refs;
};

struct CacheEntry {
    long long mtime = 0;
    long long size = 0;
    bool ast = false;
    std::string lang;
    std::vector<Sym> symbols;
    std::vector<std::string> refs;
    std::vector<SymRef> sym_refs;
};

using Cache = std::map<std::string, CacheEntry>;

struct ScanStats {
    size_t files = 0;
    size_t cache_hits = 0;
    size_t ast_ok = 0;
    size_t text_fallback = 0;
    size_t skipped_big = 0;
    bool file_limit = false;
    // Unix-время генерации кэша (0 — неизвестно, например первый запуск).
    long long cache_generated_at = 0;
};

// Метка свежести кэша: сколько секунд прошло с его генерации.
// -1 — кэш новый/неизвестен (первый запуск).
long long cache_age_seconds(long long generated_at) {
    if (generated_at <= 0) return -1;
    const long long now = (long long)std::time(nullptr);
    if (now < generated_at) return 0;
    return now - generated_at;
}

std::string cache_age_label(long long generated_at) {
    const long long a = cache_age_seconds(generated_at);
    if (a < 0) return "new";
    return std::to_string(a) + "s";
}

bool is_source_name(const std::string& name) {
    const std::string lower = lower_ascii(name);
    const size_t dot = lower.rfind('.');
    const std::string ext =
        dot == std::string::npos ? std::string() : lower.substr(dot);
    static const std::set<std::string> ok = {
        ".c",   ".cc",  ".cpp", ".cxx", ".h",    ".hh",   ".hpp", ".hxx",
        ".py",  ".js",  ".jsx", ".mjs", ".ts",   ".tsx",  ".rs",  ".go",
        ".java", ".php", ".css", ".html", ".htm", ".md",   ".cmake",
        ".sh",  ".bash", ".sql", ".toml", ".yaml", ".yml"};
    if (ok.count(ext) > 0) return true;
    return name == "CMakeLists.txt" || name == "Makefile";
}

bool skip_dir(const std::string& name) {
    if (!name.empty() && name[0] == '.') return true;  // .git, .vscode, ...
    static const std::set<std::string> skip = {
        "build",       "node_modules", "deps",    "external",
        "vendor",      "dist",         "out",     "target",
        "__pycache__", "venv",         "_backups", "backups",
        "bench_results", "kv_cache",   "snapshots"};
    return skip.count(lower_ascii(name)) > 0;
}

// Каталоги, которые проект сам считает мусором: простые имена из
// корневого .gitignore (tim_coder/, sites/, kv_cache/ ...). Карта не должна
// показывать runtime-данные как «структуру проекта». Шаблоны с glob,
// вложенные пути и отрицания намеренно не угадываются: лучше показать
// лишний каталог, чем спрятать исходники.
struct IgnoreDirs {
    std::set<std::string> any_level;  // "logs/" — на любой глубине
    std::set<std::string> root_only;  // "/tim_coder/" — только в корне
};

IgnoreDirs load_ignore_dirs(const std::string& root_abs) {
    IgnoreDirs out;
    std::ifstream f(fs::path(root_abs) / ".gitignore");
    std::string line;
    while (std::getline(f, line)) {
        std::string p = trim(line);
        if (p.empty() || p[0] == '#' || p[0] == '!') continue;
        if (!p.empty() && p.back() == '/') p.pop_back();
        const bool root_only = !p.empty() && p[0] == '/';
        if (root_only) p.erase(0, 1);
        if (p.empty() || p.find('/') != std::string::npos) continue;
        if (p.find_first_of("*?[") != std::string::npos) continue;
        const std::string name = lower_ascii(p);
        (root_only ? out.root_only : out.any_level).insert(name);
    }
    return out;
}

bool read_text_file(const fs::path& p, std::string& out) {
    std::error_code ec;
    const auto sz = fs::file_size(p, ec);
    if (ec || sz > kMaxFileBytes) return false;
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f),
               std::istreambuf_iterator<char>());
    // Бинарный файл: NUL в первых байтах.
    return out.find('\0') == std::string::npos;
}

std::string language_for(const std::string& name) {
    const std::string ext = lower_ascii(fs::path(name).extension().string());
    if (ext == ".c") return "c";
    if (ext == ".h" || ext == ".hpp" || ext == ".hh" || ext == ".hxx" ||
        ext == ".cpp" || ext == ".cc" || ext == ".cxx")
        return "cpp";
    if (ext == ".py") return "python";
    if (ext == ".rs") return "rust";
    if (ext == ".js" || ext == ".jsx" || ext == ".mjs" || ext == ".ts" ||
        ext == ".tsx")
        return "javascript";
    if (ext == ".php") return "php";
    if (ext == ".css") return "css";
    if (ext == ".html" || ext == ".htm") return "html";
    return "";
}

// --- Хост: символы файла через tree-sitter (без сети) ---

bool host_ast_available() {
    if (!g_api || !g_host) return false;
    if (static_cast<size_t>(g_api->size) <
        offsetof(LlamaHostApi, llm_ast_symbols) +
            sizeof(g_api->llm_ast_symbols))
        return false;
    return g_api->llm_ast_symbols != nullptr;
}

// 0 — недоступно/отказ, 1 — хост ответил (ast может быть false).
int host_symbols(const fs::path& abs, const std::string& lang,
                 std::vector<Sym>& out, std::vector<SymRef>& refs_out,
                 bool* ast) {
    if (!host_ast_available()) return 0;
    char* raw = g_api->llm_ast_symbols(
        g_host, abs.string().c_str(), lang.empty() ? nullptr : lang.c_str());
    if (!raw) return 0;
    std::string text(raw);
    if (g_api->free_string) g_api->free_string(g_host, raw);
    Json j;
    std::string err;
    if (!Json::parse(text, j, &err)) return 0;
    const Json& ok = j.get("ok");
    if (!(ok.as_bool(false) || ok.as_int(0) == 1)) return 0;
    *ast = j.get("ast").as_bool(false);
    if (!*ast) return 1;
    const Json& syms = j.get("symbols");
    for (size_t i = 0; i < syms.size() && out.size() < kMaxSymbolsPerFile; ++i) {
        const Json& s = syms.at(i);
        Sym sym;
        sym.kind = s.get("kind").as_string_or("unknown");
        sym.name = s.get("name").as_string_or("");
        sym.parent = s.get("parent").as_string_or("");
        sym.line = static_cast<int>(s.get("line").as_int(0));
        sym.end_line = static_cast<int>(s.get("end_line").as_int(0));
        if (!sym.name.empty()) out.push_back(std::move(sym));
    }
    // refs может отсутствовать: старый хост его не присылает. Это не ошибка,
    // просто графа символов не будет (impact пометит результат приблизительным).
    const Json& refs = j.get("refs");
    for (size_t i = 0; i < refs.size() && refs_out.size() < kMaxRefsPerFile; ++i) {
        const Json& r = refs.at(i);
        SymRef sr;
        sr.kind = r.get("kind").as_string_or("ref");
        sr.name = r.get("name").as_string_or("");
        sr.line = static_cast<int>(r.get("line").as_int(0));
        if (!sr.name.empty() && sr.line > 0) refs_out.push_back(std::move(sr));
    }
    return 1;
}

// --- Текстовый скан (когда AST недоступен) ---

void heuristic_symbols(const std::string& rel, const std::string& text,
                       std::vector<Sym>& out) {
    const std::string ext = lower_ascii(fs::path(rel).extension().string());
    const bool md = ext == ".md";
    const bool py = ext == ".py";
    const bool js = ext == ".js" || ext == ".jsx" || ext == ".mjs" ||
                    ext == ".ts" || ext == ".tsx";
    const bool rs = ext == ".rs";
    const bool go = ext == ".go";

    std::istringstream in(text);
    std::string line;
    int ln = 0;
    while (std::getline(in, line) && out.size() < kMaxSymbolsPerFile) {
        ++ln;
        const std::string t = trim(line);
        if (t.empty()) continue;

        if (md) {
            size_t h = 0;
            while (h < t.size() && t[h] == '#') ++h;
            if (h >= 1 && h <= 3 && h < t.size() && t[h] == ' ')
                out.push_back({"section", trim(t.substr(h + 1)), "", ln, ln});
            continue;
        }
        if (py) {
            bool cls = starts_with(t, "class ");
            const bool fn = starts_with(t, "def ") || starts_with(t, "async def ");
            if (!cls && !fn) continue;
            const std::string rest =
                t.substr(cls ? 6 : (starts_with(t, "async def ") ? 10 : 4));
            std::string name;
            for (char c : rest) {
                if (std::isalnum((unsigned char)c) || c == '_') name += c;
                else break;
            }
            if (!name.empty())
                out.push_back({cls ? "class" : "function", name, "", ln, ln});
            continue;
        }
        if (rs) {
            static const std::pair<const char*, const char*> kw[] = {
                {"fn ", "function"},   {"struct ", "class"},
                {"enum ", "enum"},     {"trait ", "class"},
                {"impl ", "class"},    {"mod ", "namespace"},
                {"macro_rules! ", "macro"}};
            bool hit = false;
            for (const auto& k : kw) {
                if (!starts_with(t, k.first)) continue;
                std::string rest = t.substr(std::strlen(k.first));
                std::string name;
                for (char c : rest) {
                    if (std::isalnum((unsigned char)c) || c == '_') name += c;
                    else break;
                }
                if (!name.empty()) out.push_back({k.second, name, "", ln, ln});
                hit = true;
                break;
            }
            if (hit) continue;
        }
        if (go) {
            if (starts_with(t, "func ")) {
                std::string rest = t.substr(5);
                if (!rest.empty() && rest[0] == '(') {  // receiver
                    size_t p = rest.find(')');
                    if (p != std::string::npos) rest = trim(rest.substr(p + 1));
                }
                std::string name;
                for (char c : rest) {
                    if (std::isalnum((unsigned char)c) || c == '_') name += c;
                    else break;
                }
                if (!name.empty()) out.push_back({"function", name, "", ln, ln});
                continue;
            }
            if (starts_with(t, "type ")) {
                out.push_back({"class", trim(t.substr(5)), "", ln, ln});
                continue;
            }
        }
        if (js) {
            bool hit = false;
            if (starts_with(t, "function ")) {
                std::string rest = t.substr(9);
                std::string name;
                for (char c : rest) {
                    if (std::isalnum((unsigned char)c) || c == '_' || c == '$') name += c;
                    else break;
                }
                if (!name.empty()) {
                    out.push_back({"function", name, "", ln, ln});
                    hit = true;
                }
            } else if (starts_with(t, "class ")) {
                std::string rest = t.substr(6);
                std::string name;
                for (char c : rest) {
                    if (std::isalnum((unsigned char)c) || c == '_' || c == '$') name += c;
                    else break;
                }
                if (!name.empty()) {
                    out.push_back({"class", name, "", ln, ln});
                    hit = true;
                }
            }
            if (hit) continue;
        }

        // C-подобные: контейнеры.
        if (t[0] == '/' || t[0] == '*' || t[0] == '#') continue;
        {
            static const std::pair<const char*, const char*> containers[] = {
                {"namespace ", "namespace"}, {"class ", "class"},
                {"struct ", "class"},        {"union ", "class"},
                {"interface ", "class"},     {"enum class ", "enum"},
                {"enum ", "enum"}};
            bool hit = false;
            for (const auto& k : containers) {
                if (!starts_with(t, k.first)) continue;
                std::string rest = t.substr(std::strlen(k.first));
                std::string name;
                for (char c : rest) {
                    if (std::isalnum((unsigned char)c) || c == '_' || c == ':') name += c;
                    else break;
                }
                if (!name.empty()) out.push_back({k.second, name, "", ln, ln});
                hit = true;
                break;
            }
            if (hit) continue;
        }
        if (starts_with(t, "typedef ")) {
            std::string body = t;
            size_t semi = body.rfind(';');
            if (semi != std::string::npos) body = body.substr(0, semi);
            size_t e = body.size();
            while (e > 0 && std::isspace((unsigned char)body[e - 1])) --e;
            size_t b = e;
            while (b > 0 && (std::isalnum((unsigned char)body[b - 1]) || body[b - 1] == '_')) --b;
            const std::string name = body.substr(b, e - b);
            if (!name.empty()) out.push_back({"typedef", name, "", ln, ln});
            continue;
        }
        // Функции: есть ( ... ) и нет ';' в конце строки (прототип пропускаем).
        static const char* stmt_prefix[] = {
            "return ", "throw ", "delete ", "new ",   "case ",  "else ",
            "if ",     "for ",   "while ",  "switch ", "do ",    "catch ",
            "static_assert", "assert("};
        bool stmt = false;
        for (const char* pre : stmt_prefix)
            if (starts_with(t, pre)) stmt = true;
        if (stmt) continue;
        const size_t p = t.find('(');
        if (p == std::string::npos || t.find(')', p) == std::string::npos) continue;
        if (t.back() == ';' || t.back() == ',') continue;
        const size_t eq = t.find('=');
        if (eq != std::string::npos && eq < p &&
            t.find("operator") == std::string::npos)
            continue;
        size_t e = p;
        while (e > 0 && std::isspace((unsigned char)t[e - 1])) --e;
        size_t b = e;
        while (b > 0 && is_ident_char(t[b - 1])) --b;
        const std::string name = t.substr(b, e - b);
        static const std::set<std::string> noise = {
            "if",     "for",    "while",   "switch", "catch",  "return",
            "sizeof", "else",   "void",    "int",    "char",   "bool",
            "float",  "double", "long",    "short",  "unsigned", "signed",
            "const",  "auto",   "size_t",  "std",    "string", "vector"};
        if (name.empty() || noise.count(name) > 0) continue;
        // Инициализаторы членов (state_(...)) и прочие поля с хвостом '_'.
        if (name.back() == '_' && name.find("::") == std::string::npos) continue;
        out.push_back({"function", name, "", ln, ln});
    }
}

std::string ext_of(const std::string& rel) {
    return lower_ascii(fs::path(rel).extension().string());
}

std::string dir_of(const std::string& rel) {
    const fs::path parent = fs::path(rel).parent_path();
    return parent.empty() ? std::string() : parent.generic_string();
}

std::string parent_dir(const std::string& dir) {
    if (dir.empty()) return "";
    const fs::path parent = fs::path(dir).parent_path();
    return parent.empty() ? std::string() : parent.generic_string();
}

std::string join_rel(const std::string& dir, const std::string& tail) {
    if (dir.empty()) return tail;
    if (tail.empty()) return dir;
    return dir + "/" + tail;
}

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// path == suffix или лежит внутри него по границе компонента пути.
bool path_suffix(const std::string& path, const std::string& suffix) {
    if (path == suffix) return true;
    if (!ends_with(path, suffix)) return false;
    return path.size() > suffix.size() &&
           path[path.size() - suffix.size() - 1] == '/';
}

std::string last_component(const std::string& p) {
    const size_t slash = p.rfind('/');
    return slash == std::string::npos ? p : p.substr(slash + 1);
}

// out=... у repo_map: только относительный путь внутри проекта.
bool safe_out_path(const std::string& root_abs, const std::string& out,
                   fs::path& full) {
    if (out.empty()) return false;
    const fs::path rel(out);
    if (rel.is_absolute()) return false;
    std::error_code ec;
    const fs::path rootp = fs::weakly_canonical(fs::path(root_abs), ec);
    if (ec) return false;
    full = fs::weakly_canonical(rootp / rel, ec);
    if (ec) return false;
    const fs::path r = fs::relative(full, rootp, ec);
    if (ec || r.empty()) return false;
    const std::string rs = r.generic_string();
    return rs != ".." && rs.rfind("../", 0) != 0;
}

// Модуль файла для архитектурного обзора: первые depth каталогов пути.
std::string module_of(const std::string& rel, int depth) {
    const std::string dir = dir_of(rel);
    if (dir.empty()) return ".";
    std::string out;
    int n = 0;
    for (const auto& part : fs::path(dir)) {
        if (n++ >= depth) break;
        if (!out.empty()) out += '/';
        out += part.string();
    }
    return out.empty() ? "." : out;
}

// Тестовый ли это путь: каталог tests/test/__tests__ или имя test_*/ *_test.*.
// Отдельно от repo_path_rank_weight: там вес «не приложение», а сюда нужен
// именно признак теста (скрипт или пример тестом не считаются).
bool is_test_path(const std::string& rel) {
    const std::string lower = lower_ascii(rel);
    for (const auto& part : fs::path(lower)) {
        const std::string s = part.string();
        if (s == "test" || s == "tests" || s == "__tests__") return true;
    }
    const std::string base = fs::path(lower).filename().string();
    if (starts_with(base, "test_")) return true;
    if (base.find("_test.") != std::string::npos) return true;
    if (base.find(".test.") != std::string::npos) return true;
    if (base.find(".spec.") != std::string::npos) return true;
    return false;
}

// Python: import a.b / from a.b import c (в т.ч. относительные from .mod).
void python_imports(const std::string& line, std::vector<std::string>& out) {
    if (out.size() >= kMaxRefsPerFile) return;
    std::string t = line;
    const size_t hash = t.find('#');
    if (hash != std::string::npos) t = t.substr(0, hash);
    t = trim(t);
    auto add_name = [&](const std::string& mod, std::string item) {
        const size_t as = item.find(" as ");
        if (as != std::string::npos) item = trim(item.substr(0, as));
        item = trim(item);
        if (item.empty() || item == "*" || mod.empty()) return;
        if (out.size() >= kMaxRefsPerFile) return;
        if (mod.back() == '.') out.push_back(mod + item);
        else out.push_back(mod + "." + item);
    };
    if (starts_with(t, "import ")) {
        std::istringstream is(t.substr(7));
        std::string item;
        while (std::getline(is, item, ',') && out.size() < kMaxRefsPerFile) {
            const size_t as = item.find(" as ");
            if (as != std::string::npos) item = item.substr(0, as);
            item = trim(item);
            if (!item.empty()) out.push_back(item);
        }
        return;
    }
    if (!starts_with(t, "from ")) return;
    const std::string rest = t.substr(5);
    const size_t imp = rest.find(" import ");
    if (imp == std::string::npos) return;
    const std::string mod = trim(rest.substr(0, imp));
    std::string names = trim(rest.substr(imp + 8));
    names.erase(std::remove(names.begin(), names.end(), '('), names.end());
    names.erase(std::remove(names.begin(), names.end(), ')'), names.end());
    if (!mod.empty() && out.size() < kMaxRefsPerFile) out.push_back(mod);
    std::istringstream is(names);
    std::string item;
    while (std::getline(is, item, ',') && out.size() < kMaxRefsPerFile)
        add_name(mod, item);
}

// Rust: use crate::a::b; mod x; extern crate y; (self/super остаются как есть).
void rust_imports(const std::string& line, std::vector<std::string>& out) {
    if (out.size() >= kMaxRefsPerFile) return;
    const std::string t = trim(line);
    if (starts_with(t, "//")) return;
    auto strip_as = [](std::string s) {
        const size_t as = s.find(" as ");
        if (as != std::string::npos) s = s.substr(0, as);
        return trim(s);
    };
    const bool use = starts_with(t, "use ") || starts_with(t, "pub use ");
    if (use) {
        std::string rest = t.substr(starts_with(t, "pub use ") ? 8 : 4);
        const size_t semi = rest.find(';');
        if (semi != std::string::npos) rest = rest.substr(0, semi);
        const size_t brace = rest.find('{');
        if (brace == std::string::npos) {
            std::istringstream is(rest);
            std::string item;
            while (std::getline(is, item, ',') && out.size() < kMaxRefsPerFile) {
                const std::string p = strip_as(item);
                if (!p.empty()) out.push_back(p);
            }
            return;
        }
        const std::string prefix = trim(rest.substr(0, brace));
        const size_t close = rest.find('}', brace + 1);
        const std::string items = rest.substr(
            brace + 1, close == std::string::npos ? std::string::npos
                                                 : close - brace - 1);
        std::istringstream is(items);
        std::string item;
        while (std::getline(is, item, ',') && out.size() < kMaxRefsPerFile) {
            item = strip_as(item);
            if (item.empty() || item == "self") continue;
            out.push_back(prefix + "::" + item);
        }
        return;
    }
    const bool mod_decl = starts_with(t, "mod ") || starts_with(t, "pub mod ") ||
                          starts_with(t, "pub(crate) mod ");
    if (mod_decl && t.find(';') != std::string::npos) {
        std::string body = t.substr(0, t.find(';'));
        const size_t mod = body.find("mod ");
        const std::string name = trim(body.substr(mod + 4));
        if (!name.empty() && out.size() < kMaxRefsPerFile)
            out.push_back(name);
        return;
    }
    if (starts_with(t, "extern crate ")) {
        std::string name = t.substr(13);
        const size_t semi = name.find(';');
        if (semi != std::string::npos) name = name.substr(0, semi);
        name = trim(name);
        if (!name.empty() && out.size() < kMaxRefsPerFile) out.push_back(name);
    }
}

// Java: import a.b.C; (static-часть отбрасывается).
void java_imports(const std::string& line, std::vector<std::string>& out) {
    if (out.size() >= kMaxRefsPerFile) return;
    const std::string t = trim(line);
    if (!starts_with(t, "import ")) return;
    std::string rest = t.substr(7);
    const size_t semi = rest.find(';');
    if (semi != std::string::npos) rest = rest.substr(0, semi);
    rest = trim(rest);
    if (starts_with(rest, "static ")) {
        rest = trim(rest.substr(7));
        // import static a.b.C.method -> зависимость от класса a.b.C.
        const size_t dot = rest.rfind('.');
        if (dot != std::string::npos) rest = rest.substr(0, dot);
    }
    if (!rest.empty()) out.push_back(rest);
}

void extract_refs(const std::string& rel, const std::string& text,
                  std::vector<std::string>& out) {
    const std::string ext = ext_of(rel);
    std::istringstream in(text);
    std::string line;
    std::set<std::string> seen;
    while (std::getline(in, line) && out.size() < kMaxRefsPerFile) {
        const std::string t = trim(line);
        if (starts_with(t, "#include")) {
            size_t q = t.find('"');
            size_t lt = t.find('<');
            if (q != std::string::npos) {
                size_t e = t.find('"', q + 1);
                if (e != std::string::npos)
                    out.push_back(t.substr(q + 1, e - q - 1));
            } else if (lt != std::string::npos) {
                size_t e = t.find('>', lt + 1);
                if (e != std::string::npos)
                    out.push_back(t.substr(lt + 1, e - lt - 1));
            }
            continue;
        }
        // Импорты без кавычек: у Python/Rust/Java их не поймать общим
        // сканером строк, а именно там граф файлов раньше оставался пустым.
        if (ext == ".py") python_imports(t, out);
        else if (ext == ".rs") rust_imports(t, out);
        else if (ext == ".java") java_imports(t, out);

        const bool looks_import = t.find("import ") != std::string::npos ||
                                  t.find("require(") != std::string::npos ||
                                  t.find("from \"") != std::string::npos ||
                                  t.find("from '") != std::string::npos;
        if (!looks_import) continue;
        size_t q = 0;
        while (q < t.size() && out.size() < kMaxRefsPerFile) {
            q = t.find_first_of("\"'", q);
            if (q == std::string::npos) break;
            const char quote = t[q];
            const size_t e = t.find(quote, q + 1);
            if (e == std::string::npos) break;
            const std::string val = t.substr(q + 1, e - q - 1);
            if ((val.find('/') != std::string::npos ||
                 val.find('.') != std::string::npos) &&
                val.size() < 200)
                out.push_back(val);
            q = e + 1;
        }
    }
    std::vector<std::string> uniq;
    for (auto& r : out)
        if (seen.insert(r).second) uniq.push_back(std::move(r));
    out.swap(uniq);
}

// --- Кэш ---

fs::path cache_path_for(const std::string& root_abs) {
    return fs::path(data_dir) / "tim_coder" / "repomap" /
           (key_hex(fnv1a64(root_abs)) + ".json");
}

void load_cache(const fs::path& p, Cache& out, long long* generated_at) {
    if (generated_at) *generated_at = 0;
    std::ifstream f(p, std::ios::binary);
    if (!f) return;
    std::ostringstream ss;
    ss << f.rdbuf();
    Json j;
    std::string err;
    if (!Json::parse(ss.str(), j, &err)) return;
    if (j.get("version").as_int(0) != kCacheVersion) return;
    if (generated_at)
        *generated_at = j.get("generated_at").as_int(0);
    const Json& files = j.get("files");
    for (size_t i = 0; i < files.size(); ++i) {
        const Json& e = files.at(i);
        const std::string path = e.get("path").as_string_or("");
        if (path.empty()) continue;
        CacheEntry c;
        c.mtime = e.get("mtime").as_int(0);
        c.size = e.get("size").as_int(0);
        c.ast = e.get("ast").as_bool(false);
        c.lang = e.get("lang").as_string_or("");
        const Json& syms = e.get("symbols");
        for (size_t k = 0; k < syms.size(); ++k) {
            const Json& s = syms.at(k);
            Sym sym;
            sym.kind = s.get("k").as_string_or("unknown");
            sym.name = s.get("n").as_string_or("");
            sym.parent = s.get("p").as_string_or("");
            sym.line = static_cast<int>(s.get("l").as_int(0));
            sym.end_line = static_cast<int>(s.get("e").as_int(0));
            if (!sym.name.empty()) c.symbols.push_back(std::move(sym));
        }
        const Json& refs = e.get("refs");
        for (size_t k = 0; k < refs.size(); ++k) {
            const std::string r = refs.at(k).as_string_or("");
            if (!r.empty()) c.refs.push_back(r);
        }
        const Json& srefs = e.get("srefs");
        for (size_t k = 0; k < srefs.size(); ++k) {
            const Json& r = srefs.at(k);
            SymRef sr;
            sr.kind = r.get("k").as_string_or("ref");
            sr.name = r.get("n").as_string_or("");
            sr.line = static_cast<int>(r.get("l").as_int(0));
            if (!sr.name.empty() && sr.line > 0)
                c.sym_refs.push_back(std::move(sr));
        }
        out[path] = std::move(c);
    }
}

void save_cache(const fs::path& p, const Cache& cache) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    Json arr = Json::array();
    for (const auto& kv : cache) {
        const CacheEntry& fe = kv.second;
        Json e = Json::object();
        e.set("path", Json(kv.first));
        e.set("mtime", Json(fe.mtime));
        e.set("size", Json(fe.size));
        e.set("ast", Json(fe.ast));
        e.set("lang", Json(fe.lang));
        Json syms = Json::array();
        for (const auto& s : fe.symbols) {
            Json x = Json::object();
            x.set("k", Json(s.kind));
            x.set("n", Json(s.name));
            x.set("p", Json(s.parent));
            x.set("l", Json((long long)s.line));
            x.set("e", Json((long long)s.end_line));
            syms.push_back(std::move(x));
        }
        e.set("symbols", std::move(syms));
        Json refs = Json::array();
        for (const auto& r : fe.refs) refs.push_back(Json(r));
        e.set("refs", std::move(refs));
        Json srefs = Json::array();
        for (const auto& r : fe.sym_refs) {
            Json x = Json::object();
            x.set("k", Json(r.kind));
            x.set("n", Json(r.name));
            x.set("l", Json((long long)r.line));
            srefs.push_back(std::move(x));
        }
        e.set("srefs", std::move(srefs));
        arr.push_back(std::move(e));
    }
    Json out = Json::object();
    out.set("version", Json(kCacheVersion));
    out.set("generated_at", Json((long long)std::time(nullptr)));
    out.set("files", std::move(arr));
    // Пишем через временный файл: оборванная запись не должна оставить
    // полу-JSON, который следующий запуск молча переразберёт целиком.
    const std::string tmp = p.string() + ".tmp";
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) return;
    f << out.dump();
    f.close();
    std::error_code rec;
    fs::rename(tmp, p, rec);
    if (rec) {
        // Windows не всегда заменяет существующий файл: убираем старый.
        std::error_code rec2;
        fs::remove(p, rec2);
        fs::rename(tmp, p, rec2);
        if (rec2) fs::remove(tmp, rec2);
    }
}

// --- Обход и сбор ---

std::vector<FileEntry> collect(const std::string& root_abs,
                               const std::string& path_filter, size_t max_files,
                               bool refresh, Cache& cache, ScanStats& st) {
    std::vector<FileEntry> out;
    std::error_code ec;
    fs::path base = path_filter.empty() ? fs::path(root_abs)
                                       : fs::path(root_abs) / path_filter;
    // path может указывать на файл: тогда смотрим только его.
    std::string only_rel;
    if (fs::is_regular_file(base, ec)) {
        only_rel = fs::relative(base, fs::path(root_abs), ec).generic_string();
        if (ec) only_rel.clear();
        base = base.parent_path();
    } else if (!fs::is_directory(base, ec)) {
        base = fs::path(root_abs);
    }

    const IgnoreDirs ign = load_ignore_dirs(root_abs);
    size_t walked = 0;
    auto it = fs::recursive_directory_iterator(
        base, fs::directory_options::skip_permission_denied, ec);
    while (!ec && it != fs::recursive_directory_iterator()) {
        ++walked;
        if (walked > kMaxWalkEntries) break;
        const fs::directory_entry& de = *it;
        if (de.is_directory(ec)) {
            const std::string name =
                lower_ascii(de.path().filename().string());
            std::error_code rec;
            const std::string rel =
                fs::relative(de.path(), fs::path(root_abs), rec)
                    .generic_string();
            if (skip_dir(name) || ign.any_level.count(name) > 0 ||
                (rel == name && ign.root_only.count(name) > 0))
                it.disable_recursion_pending();
        } else if (de.is_regular_file(ec)) {
            const std::string name = de.path().filename().string();
            if (!is_source_name(name)) {
                // не исходник
            } else {
                std::error_code fec;
                const auto sz = fs::file_size(de.path(), fec);
                if (fec || sz > kMaxFileBytes) {
                    ++st.skipped_big;
                } else if (out.size() >= max_files) {
                    st.file_limit = true;
                    break;
                } else {
                    std::error_code rec;
                    FileEntry fe;
                    fe.rel = fs::relative(de.path(), fs::path(root_abs), rec)
                                 .generic_string();
                    if (rec) fe.rel = de.path().filename().string();
                    if (!only_rel.empty() && fe.rel != only_rel) {
                        it.increment(ec);
                        continue;
                    }
                    fe.size = (long long)sz;
                    const auto mt = fs::last_write_time(de.path(), rec);
                    fe.mtime = rec ? 0 : (long long)mt.time_since_epoch().count();
                    auto cit = cache.find(fe.rel);
                    if (!refresh && cit != cache.end() &&
                        cit->second.mtime == fe.mtime &&
                        cit->second.size == fe.size) {
                        fe.ast = cit->second.ast;
                        fe.lang = cit->second.lang;
                        fe.symbols = cit->second.symbols;
                        fe.refs = cit->second.refs;
                        fe.sym_refs = cit->second.sym_refs;
                        ++st.cache_hits;
                    } else {
                        std::string text;
                        if (!read_text_file(de.path(), text)) {
                            // Не читается: не втягиваем в карту.
                        } else {
                            fe.lang = language_for(name);
                            std::vector<Sym> syms;
                            bool ast = false;
                            // Языку без грамматики не звоним в хост зря:
                            // markdown/json всё равно уйдут в текстовый скан.
                            const int host =
                                fe.lang.empty()
                                    ? 0
                                    : host_symbols(fs::absolute(de.path()),
                                                   fe.lang, syms, fe.sym_refs,
                                                   &ast);
                            if (host == 1 && ast) {
                                fe.ast = true;
                                fe.symbols = std::move(syms);
                                ++st.ast_ok;
                            } else {
                                heuristic_symbols(fe.rel, text, fe.symbols);
                                fe.ast = false;
                                // Ссылки не угадываются: без AST их нет.
                                fe.sym_refs.clear();
                                ++st.text_fallback;
                            }
                            extract_refs(fe.rel, text, fe.refs);
                        }
                    }
                    CacheEntry ce;
                    ce.mtime = fe.mtime;
                    ce.size = fe.size;
                    ce.ast = fe.ast;
                    ce.lang = fe.lang;
                    ce.symbols = fe.symbols;
                    ce.refs = fe.refs;
                    ce.sym_refs = fe.sym_refs;
                    cache[fe.rel] = std::move(ce);
                    out.push_back(std::move(fe));
                    ++st.files;
                }
            }
        }
        it.increment(ec);
    }
    std::sort(out.begin(), out.end(), [](const FileEntry& a, const FileEntry& b) {
        return a.rel < b.rel;
    });
    return out;
}

// --- Граф ссылок и ранжирование ---

std::string rust_module_key(const std::string& rel) {
    std::string k = rel;
    if (ends_with(k, ".rs")) k.resize(k.size() - 3);
    if (ends_with(k, "/mod")) k.resize(k.size() - 4);
    return k;
}

void add_edge(int j, std::set<int>& seen, std::vector<int>& edges) {
    if (seen.insert(j).second) edges.push_back(j);
}

// Python: a.b -> a/b.py или a/b/__init__.py; ведущие точки относительны
// каталогу текущего файла.
void resolve_python(const FileEntry& src, const std::string& ref,
                    const std::unordered_map<std::string, int>& by_rel,
                    std::set<int>& seen, std::vector<int>& edges) {
    std::string r = ref;
    size_t dots = 0;
    while (dots < r.size() && r[dots] == '.') ++dots;
    std::string base;
    if (dots > 0) {
        base = dir_of(src.rel);
        for (size_t k = 1; k < dots; ++k) base = parent_dir(base);
    }
    std::string tail = r.substr(dots);
    for (char& c : tail)
        if (c == '.') c = '/';
    std::vector<std::string> cands;
    if (tail.empty()) {
        cands.push_back(join_rel(base, "__init__.py"));
    } else {
        cands.push_back(join_rel(base, tail + ".py"));
        cands.push_back(join_rel(base, tail + "/__init__.py"));
    }
    for (const auto& c : cands) {
        auto it = by_rel.find(c);
        if (it != by_rel.end()) add_edge(it->second, seen, edges);
    }
}

// Rust: crate::a::b -> файл модуля a::b; self/super отсчитываются от файла.
void resolve_rust(const FileEntry& src, const std::string& ref,
                  const std::vector<FileEntry>& files,
                  const std::unordered_map<std::string, std::vector<int>>& by_tail,
                  std::set<int>& seen, std::vector<int>& edges) {
    std::string r = ref;
    std::string base = dir_of(src.rel);
    bool local = false;
    for (;;) {
        if (starts_with(r, "crate::")) {
            r = r.substr(7);
            base.clear();
            local = true;
        } else if (starts_with(r, "self::")) {
            r = r.substr(6);
            local = true;
        } else if (starts_with(r, "super::")) {
            r = r.substr(7);
            base = parent_dir(base);
            local = true;
        } else {
            break;
        }
    }
    std::string p;
    std::istringstream is(r);
    std::string part;
    while (std::getline(is, part, ':')) {
        if (part.empty()) continue;
        if (!p.empty()) p += '/';
        p += part;
    }
    if (p.empty()) return;
    std::vector<std::string> cands = {p};
    // use crate::foo::Bar: Bar — элемент модуля foo, а не файл Bar.rs.
    if (local) {
        const std::string parent = dir_of(p);
        if (!parent.empty()) cands.push_back(parent);
    }
    if (!base.empty()) cands.push_back(join_rel(base, p));
    int added = 0;
    for (const auto& c : cands) {
        auto it = by_tail.find(last_component(c));
        if (it == by_tail.end()) continue;
        for (int j : it->second) {
            if (added >= 3) return;
            if (!path_suffix(rust_module_key(files[j].rel), c)) continue;
            const size_t before = edges.size();
            add_edge(j, seen, edges);
            if (edges.size() != before) ++added;
        }
    }
}

// Java: a.b.C -> a/b/C.java (suffix: корень исходников может быть любым).
void resolve_java(const std::string& ref,
                  const std::vector<FileEntry>& files,
                  const std::unordered_map<std::string, std::vector<int>>& by_base,
                  std::set<int>& seen, std::vector<int>& edges) {
    std::string r = ref;
    for (char& c : r)
        if (c == '.') c = '/';
    r += ".java";
    auto it = by_base.find(last_component(r));
    if (it == by_base.end()) return;
    int added = 0;
    for (int j : it->second) {
        if (added >= 3) return;
        if (!path_suffix(files[j].rel, r)) continue;
        const size_t before = edges.size();
        add_edge(j, seen, edges);
        if (edges.size() != before) ++added;
    }
}

// --- compile_commands.json ---
//
// Единственный источник правды о том, какие -I видит компилятор: без него
// #include резолвится эвристикой по basename, и одноимённые заголовки в
// разных каталогах дают ложные рёбра. Файл в проекте, но обычно gitignored:
// читается, если есть, и молча пропускается, если нет.
struct CompileDb {
    // относительный путь исходника -> include-каталоги (отн. корня)
    std::map<std::string, std::vector<std::string>> include_dirs;
};

void add_include_dir(CompileDb& db, const std::string& file_rel,
                     const std::string& dir_abs, const std::string& root_abs) {
    std::error_code ec;
    const std::string from_root =
        fs::relative(fs::path(dir_abs).lexically_normal(),
                     fs::path(root_abs), ec)
            .generic_string();
    // Каталоги вне проекта не помогают: файлы карты тоже внутри корня.
    if (ec || from_root.rfind("..", 0) == 0) return;
    auto& v = db.include_dirs[file_rel];
    for (const auto& d : v)
        if (d == from_root) return;
    v.push_back(from_root);
}

CompileDb load_compile_db(const std::string& root_abs) {
    CompileDb db;
    std::string text;
    if (!read_text_file(fs::path(root_abs) / "compile_commands.json", text))
        return db;
    Json j;
    std::string err;
    if (!Json::parse(text, j, &err) || !j.is_array()) return db;
    constexpr size_t kMaxEntries = 5000;
    for (size_t i = 0; i < j.size() && i < kMaxEntries; ++i) {
        const Json& e = j.at(i);
        const std::string dir = e.get("directory").as_string_or("");
        std::string file = e.get("file").as_string_or("");
        if (file.empty()) continue;
        std::error_code ec;
        fs::path fp(file);
        if (fp.is_relative() && !dir.empty()) fp = fs::path(dir) / fp;
        const std::string file_rel =
            fs::relative(fp, fs::path(root_abs), ec).generic_string();
        if (ec || file_rel.rfind("..", 0) == 0) continue;
        std::vector<std::string> tokens;
        const Json& args = e.get("arguments");
        if (args.is_array()) {
            for (size_t k = 0; k < args.size(); ++k)
                tokens.push_back(args.at(k).as_string_or(""));
        } else {
            std::istringstream is(e.get("command").as_string_or(""));
            std::string t;
            while (is >> t) tokens.push_back(t);
        }
        for (size_t k = 0; k < tokens.size(); ++k) {
            const std::string& t = tokens[k];
            std::string d;
            if (t == "-I" || t == "-isystem" || t == "-iquote") {
                if (k + 1 < tokens.size()) d = tokens[++k];
            } else if (starts_with(t, "-iquote")) {
                d = t.substr(7);
            } else if (starts_with(t, "-isystem")) {
                d = t.substr(8);
            } else if (starts_with(t, "-I")) {
                d = t.substr(2);
            }
            if (d.empty()) continue;
            fs::path dp(d);
            if (dp.is_relative()) dp = fs::path(dir) / dp;
            add_include_dir(db, file_rel, dp.string(), root_abs);
        }
    }
    return db;
}

void build_edges(const std::vector<FileEntry>& files,
                 std::vector<std::vector<int>>& edges,
                 const CompileDb* cdb = nullptr) {
    std::unordered_map<std::string, int> by_rel;
    std::unordered_map<std::string, std::vector<int>> by_base;
    std::unordered_map<std::string, std::vector<int>> by_rust_tail;
    for (int i = 0; i < (int)files.size(); ++i) {
        by_rel[files[i].rel] = i;
        by_base[fs::path(files[i].rel).filename().string()].push_back(i);
        if (ext_of(files[i].rel) == ".rs")
            by_rust_tail[last_component(rust_module_key(files[i].rel))]
                .push_back(i);
    }
    edges.assign(files.size(), {});
    for (int i = 0; i < (int)files.size(); ++i) {
        std::set<int> seen;
        const std::string rel_dir = dir_of(files[i].rel);
        const std::string ext = ext_of(files[i].rel);
        for (const auto& ref : files[i].refs) {
            std::string r = ref;
            std::replace(r.begin(), r.end(), '\\', '/');
            while (starts_with(r, "./")) r = r.substr(2);
            if (r.empty()) continue;
            auto it = by_rel.find(r);
            if (it != by_rel.end()) {
                add_edge(it->second, seen, edges[i]);
                continue;
            }
            // include относительно каталога текущего файла.
            if (!rel_dir.empty()) {
                const std::string near = fs::path(join_rel(rel_dir, r))
                                             .lexically_normal()
                                             .generic_string();
                auto nit = by_rel.find(near);
                if (nit != by_rel.end()) {
                    add_edge(nit->second, seen, edges[i]);
                    continue;
                }
            }
            // Точная резолюция include: каталоги -I из compile_commands.json.
            // Она сильнее эвристики по basename, поэтому идёт раньше неё.
            if (cdb) {
                auto cit = cdb->include_dirs.find(files[i].rel);
                if (cit != cdb->include_dirs.end()) {
                    int hit = -1;
                    for (const auto& d : cit->second) {
                        const std::string cand =
                            fs::path(join_rel(d, r))
                                .lexically_normal()
                                .generic_string();
                        auto dit = by_rel.find(cand);
                        if (dit != by_rel.end()) {
                            hit = dit->second;
                            break;
                        }
                    }
                    if (hit >= 0) {
                        add_edge(hit, seen, edges[i]);
                        continue;
                    }
                }
            }
            if (ext == ".py") {
                resolve_python(files[i], r, by_rel, seen, edges[i]);
                continue;
            }
            if (ext == ".rs") {
                resolve_rust(files[i], r, files, by_rust_tail, seen, edges[i]);
                continue;
            }
            if (ext == ".java") {
                resolve_java(r, files, by_base, seen, edges[i]);
                continue;
            }
            const std::string base = fs::path(r).filename().string();
            auto bit = by_base.find(base);
            if (bit == by_base.end()) continue;
            int n = 0;
            for (int j : bit->second) {
                if (n++ >= 3) break;
                add_edge(j, seen, edges[i]);
            }
        }
    }
}

std::vector<double> rank_files(const std::vector<FileEntry>& files,
                               const std::vector<std::vector<int>>& edges,
                               const std::string& query) {
    const size_t n = files.size();
    std::vector<double> personal(n, 0.0);
    for (size_t i = 0; i < n; ++i) {
        const std::string rel = lower_ascii(files[i].rel);
        // Точка входа приложения, а не smoke-скрипта или теста.
        const bool app_path = repo_path_rank_weight(rel) >= 1.0;
        double w = 0.0;
        if (rel == "readme.md" || rel == "agents.md" || rel == "claude.md")
            w += 1.0;
        if (app_path && rel.find("main.") != std::string::npos) w += 0.8;
        if (app_path)
            for (const auto& s : files[i].symbols)
                if (lower_ascii(s.name) == "main") {
                    w += 3.0;
                    break;
                }
        personal[i] = w;
    }
    if (!query.empty()) {
        std::vector<std::string> terms;
        {
            std::istringstream is(lower_ascii(query));
            std::string t;
            while (is >> t)
                if (t.size() >= 2) terms.push_back(t);
        }
        for (size_t i = 0; i < n; ++i) {
            double w = personal[i];
            const std::string rel = lower_ascii(files[i].rel);
            for (const auto& t : terms) {
                if (rel.find(t) != std::string::npos) {
                    w += 3.0;
                    continue;
                }
                int hits = 0;
                for (const auto& s : files[i].symbols)
                    if (lower_ascii(s.name).find(t) != std::string::npos) {
                        ++hits;
                        if (hits >= 3) break;
                    }
                w += 0.7 * hits;
            }
            personal[i] = w;
        }
    }
    double sum = 0.0;
    for (double w : personal) sum += w;
    if (sum <= 0.0) {
        for (auto& w : personal) w = 1.0 / (double)n;
    } else {
        for (auto& w : personal) w /= sum;
    }
    std::vector<double> rank = personal;
    std::vector<double> next(n);
    std::vector<size_t> outdeg(n);
    for (size_t i = 0; i < n; ++i) outdeg[i] = edges[i].size();
    const double d = 0.85;
    for (int iter = 0; iter < 10; ++iter) {
        std::fill(next.begin(), next.end(), 0.0);
        double dangling = 0.0;
        for (size_t i = 0; i < n; ++i) {
            if (outdeg[i] == 0) {
                dangling += rank[i];
                continue;
            }
            const double share = rank[i] / (double)outdeg[i];
            for (int j : edges[i]) next[j] += share;
        }
        for (size_t i = 0; i < n; ++i)
            next[i] = (1.0 - d) * personal[i] +
                      d * (next[i] + dangling * personal[i]);
        rank.swap(next);
    }
    return rank;
}

// --- Отрисовка ---

char kind_mark(const std::string& kind) {
    if (kind == "function") return 'f';
    if (kind == "class" || kind == "struct" || kind == "interface") return 'c';
    if (kind == "method") return 'm';
    if (kind == "namespace") return 'n';
    if (kind == "enum") return 'e';
    if (kind == "typedef") return 't';
    if (kind == "macro") return 'd';
    if (kind == "section") return 's';
    if (kind == "block") return 'b';
    return '?';
}

int kind_prio(const std::string& kind) {
    if (kind == "class" || kind == "struct" || kind == "interface") return 0;
    if (kind == "namespace") return 1;
    if (kind == "function") return 2;
    if (kind == "method") return 3;
    if (kind == "enum") return 4;
    if (kind == "typedef") return 5;
    if (kind == "macro") return 6;
    if (kind == "section") return 7;
    return 8;
}

std::string render_symbols(const FileEntry& fe, size_t max_syms) {
    std::vector<const Sym*> v;
    for (const auto& s : fe.symbols)
        if (!s.name.empty() && s.line > 0) v.push_back(&s);
    std::sort(v.begin(), v.end(), [](const Sym* a, const Sym* b) {
        const int pa = kind_prio(a->kind);
        const int pb = kind_prio(b->kind);
        if (pa != pb) return pa < pb;
        return a->line < b->line;
    });
    std::string out;
    for (size_t i = 0; i < v.size() && i < max_syms; ++i) {
        if (!out.empty()) out += ' ';
        if (!v[i]->parent.empty() && v[i]->name.find(v[i]->parent) == std::string::npos)
            out += v[i]->parent + "::";
        out += v[i]->name;
        out += ':';
        out += kind_mark(v[i]->kind);
        out += '@';
        out += std::to_string(v[i]->line);
        // Диапазон для функций: по нему видно, какой файл читать целиком,
        // а какой — только длинную функцию.
        if ((v[i]->kind == "function" || v[i]->kind == "method") &&
            v[i]->end_line > v[i]->line) {
            out += '-';
            out += std::to_string(v[i]->end_line);
        }
    }
    return out;
}

// Один файл в машинном формате карты: без абсолютных путей и без
// ранжировочного шума, только то, что нужно схеме проекта и port-map.
Json file_json(const FileEntry& fe, double rank, int fan_in,
               const std::vector<int>& deps,
               const std::vector<FileEntry>& files) {
    Json j = Json::object();
    j.set("path", Json(fe.rel));
    j.set("rank", Json(rank));
    j.set("fan_in", Json((long long)fan_in));
    Json syms = Json::array();
    for (const auto& s : fe.symbols) {
        Json x = Json::object();
        x.set("name", Json(s.name));
        x.set("kind", Json(s.kind));
        x.set("line", Json((long long)s.line));
        if (s.end_line > 0) x.set("end_line", Json((long long)s.end_line));
        if (!s.parent.empty()) x.set("parent", Json(s.parent));
        syms.push_back(std::move(x));
    }
    j.set("symbols", std::move(syms));
    Json refs = Json::array();
    for (const auto& r : fe.refs) refs.push_back(Json(r));
    j.set("refs", std::move(refs));
    Json dep_paths = Json::array();
    for (size_t k = 0; k < deps.size() && k < 20; ++k)
        dep_paths.push_back(Json(files[deps[k]].rel));
    j.set("deps", std::move(dep_paths));
    if (deps.size() > 20)
        j.set("deps_more", Json((long long)(deps.size() - 20)));
    return j;
}

// Сколько сериализованных элементов влезает в бюджет после шапки.
size_t budgeted_count(const std::vector<std::string>& texts, size_t base_len,
                      long long max_chars, size_t reserve) {
    size_t used = base_len;
    size_t n = 0;
    for (const auto& s : texts) {
        const size_t add = s.size() + (n ? 1 : 0);
        if (used + add + reserve > (size_t)max_chars) break;
        used += add;
        ++n;
    }
    return n;
}

// SCC Тарьяна: группы модулей, связанных циклом.
void tarjan_scc(int v, const std::vector<std::vector<int>>& g,
                std::vector<int>& index, std::vector<int>& low,
                std::vector<int>& stack, std::vector<char>& on_stack,
                int& next_index, std::vector<std::vector<int>>& sccs) {
    index[v] = low[v] = next_index++;
    stack.push_back(v);
    on_stack[v] = 1;
    for (int w : g[v]) {
        if (index[w] == -1) {
            tarjan_scc(w, g, index, low, stack, on_stack, next_index, sccs);
            low[v] = std::min(low[v], low[w]);
        } else if (on_stack[w]) {
            low[v] = std::min(low[v], index[w]);
        }
    }
    if (low[v] != index[v]) return;
    std::vector<int> comp;
    for (;;) {
        const int w = stack.back();
        stack.pop_back();
        on_stack[w] = 0;
        comp.push_back(w);
        if (w == v) break;
    }
    if (comp.size() > 1) sccs.push_back(std::move(comp));
}

// Архитектурный обзор: модули по каталогам, связи между ними, циклы,
// точки входа и файлы сборки. Это ответ на вопрос «как проект устроен»,
// который обычная карта файлов даёт только косвенно.
ToolResult arch_result(const std::vector<FileEntry>& files,
                       const std::vector<std::vector<int>>& edges,
                       const ScanStats& st, long long max_chars, int depth,
                       bool json) {
    depth = std::max(1, std::min(3, depth));
    std::map<std::string, int> mod_index;
    std::vector<std::string> mod_names;
    std::vector<int> file_mod(files.size(), 0);
    for (size_t i = 0; i < files.size(); ++i) {
        const std::string name = module_of(files[i].rel, depth);
        auto it = mod_index.find(name);
        if (it == mod_index.end()) {
            const int id = (int)mod_names.size();
            mod_index[name] = id;
            mod_names.push_back(name);
            file_mod[i] = id;
        } else {
            file_mod[i] = it->second;
        }
    }
    const int nmod = (int)mod_names.size();
    std::vector<int> mod_files(nmod, 0);
    for (size_t i = 0; i < files.size(); ++i) ++mod_files[file_mod[i]];
    std::vector<int> mod_tests(nmod, 0);
    for (size_t i = 0; i < files.size(); ++i)
        if (is_test_path(files[i].rel)) ++mod_tests[file_mod[i]];

    std::map<std::pair<int, int>, int> links;
    for (size_t i = 0; i < edges.size(); ++i)
        for (int j : edges[i])
            if (file_mod[i] != file_mod[j])
                ++links[{file_mod[i], file_mod[j]}];
    std::vector<int> fan_out(nmod, 0), fan_in(nmod, 0);
    std::vector<std::vector<int>> mg(nmod);
    for (const auto& kv : links) {
        fan_out[kv.first.first] += kv.second;
        fan_in[kv.first.second] += kv.second;
        mg[kv.first.first].push_back(kv.first.second);
    }

    std::vector<int> index(nmod, -1), low(nmod, 0), stack;
    std::vector<char> on_stack(nmod, 0);
    std::vector<std::vector<int>> sccs;
    int next_index = 0;
    for (int v = 0; v < nmod; ++v)
        if (index[v] == -1)
            tarjan_scc(v, mg, index, low, stack, on_stack, next_index, sccs);
    for (auto& c : sccs)
        std::sort(c.begin(), c.end(),
                  [&](int l, int r) { return mod_names[l] < mod_names[r]; });
    std::sort(sccs.begin(), sccs.end(), [&](const auto& l, const auto& r) {
        return mod_names[l[0]] < mod_names[r[0]];
    });

    std::vector<std::string> entry, build;
    for (const auto& fe : files) {
        const std::string base =
            lower_ascii(fs::path(fe.rel).filename().string());
        const std::string ext = ext_of(fe.rel);
        bool is_entry = starts_with(base, "main.");
        for (const auto& s : fe.symbols)
            if (lower_ascii(s.name) == "main") is_entry = true;
        if (is_entry) entry.push_back(fe.rel);
        if (base == "cmakelists.txt" || base == "makefile" ||
            ext == ".cmake" || base == "meson.build" ||
            base == "cargo.toml" || base == "pyproject.toml" ||
            base == "build.sh")
            build.push_back(fe.rel);
    }
    std::sort(entry.begin(), entry.end());
    std::sort(build.begin(), build.end());

    std::vector<int> mods(nmod);
    std::iota(mods.begin(), mods.end(), 0);
    std::sort(mods.begin(), mods.end(), [&](int l, int r) {
        if (mod_files[l] != mod_files[r]) return mod_files[l] > mod_files[r];
        return mod_names[l] < mod_names[r];
    });
    std::vector<std::pair<std::pair<int, int>, int>> edge_list(
        links.begin(), links.end());
    std::sort(edge_list.begin(), edge_list.end(),
              [&](const auto& l, const auto& r) {
                  if (l.second != r.second) return l.second > r.second;
                  if (l.first.first != r.first.first)
                      return mod_names[l.first.first] <
                             mod_names[r.first.first];
                  return mod_names[l.first.second] < mod_names[r.first.second];
              });

    if (json) {
        std::vector<Json> ments, eents;
        std::vector<std::string> mtexts, etexts;
        for (int m : mods) {
            Json e = Json::object();
            e.set("path", Json(mod_names[m]));
            e.set("files", Json((long long)mod_files[m]));
            e.set("tests", Json((long long)mod_tests[m]));
            e.set("fan_in", Json((long long)fan_in[m]));
            e.set("fan_out", Json((long long)fan_out[m]));
            mtexts.push_back(e.dump());
            ments.push_back(std::move(e));
        }
        for (const auto& kv : edge_list) {
            Json e = Json::object();
            e.set("from", Json(mod_names[kv.first.first]));
            e.set("to", Json(mod_names[kv.first.second]));
            e.set("count", Json((long long)kv.second));
            etexts.push_back(e.dump());
            eents.push_back(std::move(e));
        }
        size_t used = 256;
        size_t shown_m = 0;
        for (const auto& t : mtexts) {
            if (used + t.size() + 1 + 128 > (size_t)max_chars) break;
            used += t.size() + 1;
            ++shown_m;
        }
        size_t shown_e = 0;
        for (const auto& t : etexts) {
            if (used + t.size() + 1 + 128 > (size_t)max_chars) break;
            used += t.size() + 1;
            ++shown_e;
        }
        Json arr_m = Json::array();
        for (size_t k = 0; k < shown_m; ++k)
            arr_m.push_back(std::move(ments[k]));
        Json arr_e = Json::array();
        for (size_t k = 0; k < shown_e; ++k)
            arr_e.push_back(std::move(eents[k]));
        Json cyc = Json::array();
        for (size_t k = 0; k < sccs.size() && k < 8; ++k) {
            Json c = Json::array();
            for (int m : sccs[k]) c.push_back(Json(mod_names[m]));
            cyc.push_back(std::move(c));
        }
        Json ent = Json::array();
        for (size_t k = 0; k < entry.size() && k < 8; ++k)
            ent.push_back(Json(entry[k]));
        Json bld = Json::array();
        for (size_t k = 0; k < build.size() && k < 8; ++k)
            bld.push_back(Json(build[k]));
        Json stats = Json::object();
        stats.set("modules", Json((long long)nmod));
        stats.set("files", Json((long long)files.size()));
        stats.set("links", Json((long long)links.size()));
        stats.set("edges", Json((long long)edge_list.size()));
        stats.set("cycles", Json((long long)sccs.size()));
        stats.set("cache", Json((long long)st.cache_hits));
        stats.set("cache_age_seconds", Json(cache_age_seconds(st.cache_generated_at)));
        stats.set("cache_age", Json(cache_age_seconds(st.cache_generated_at)));
        stats.set("ast", Json((long long)st.ast_ok));
        stats.set("text", Json((long long)st.text_fallback));
        stats.set("truncated",
                  Json(shown_m < ments.size() || shown_e < eents.size()));
        Json root_json = Json::object();
        root_json.set("version", Json(1LL));
        root_json.set("mode", Json(std::string("arch")));
        root_json.set("depth", Json((long long)depth));
        root_json.set("stats", std::move(stats));
        root_json.set("modules", std::move(arr_m));
        root_json.set("edges", std::move(arr_e));
        root_json.set("cycles", std::move(cyc));
        root_json.set("entry", std::move(ent));
        root_json.set("build", std::move(bld));
        return {root_json.dump(), false};
    }

    std::ostringstream head;
    head << "[repo map] arch: modules=" << nmod << " files=" << files.size()
         << " links=" << links.size() << " depth=" << depth
         << " cache=" << st.cache_hits << " ast=" << st.ast_ok
         << " text=" << st.text_fallback
         << " age=" << cache_age_label(st.cache_generated_at) << "\n";
    std::string out = head.str();
    auto add_line = [&](const std::string& l) {
        if (out.size() + l.size() + 120 > (size_t)max_chars) return false;
        out += l;
        return true;
    };
    add_line("modules (files, in/out):\n");
    for (int m : mods) {
        if (!add_line(" " + mod_names[m] + " files=" +
                      std::to_string(mod_files[m]) + " tests=" +
                      std::to_string(mod_tests[m]) + " in=" +
                      std::to_string(fan_in[m]) + " out=" +
                      std::to_string(fan_out[m]) + "\n"))
            break;
    }
    add_line("edges:\n");
    for (const auto& kv : edge_list) {
        if (!add_line(" " + mod_names[kv.first.first] + " -> " +
                      mod_names[kv.first.second] + ": " +
                      std::to_string(kv.second) + "\n"))
            break;
    }
    if (!sccs.empty()) {
        add_line("cycles:\n");
        for (size_t k = 0; k < sccs.size() && k < 8; ++k) {
            std::string line = " ";
            for (size_t x = 0; x < sccs[k].size(); ++x) {
                if (x) line += " <-> ";
                line += mod_names[sccs[k][x]];
            }
            if (!add_line(line + "\n")) break;
        }
    }
    if (!entry.empty()) {
        std::string line = "entry:";
        for (size_t k = 0; k < entry.size() && k < 8; ++k)
            line += " " + entry[k];
        add_line(line + "\n");
    }
    if (!build.empty()) {
        std::string line = "build:";
        for (size_t k = 0; k < build.size() && k < 8; ++k)
            line += " " + build[k];
        add_line(line + "\n");
    }
    return {out, false};
}

// --- Поиск дубликатов ---
//
// Локально и без LLM: строки нормализуются (trim + схлопывание пробелов),
// окна по N строк хешируются, совпавшие окна из РАЗНЫХ файлов расширяются до
// максимального блока и группируются по содержимому. Это кандидаты, а не
// точный клон-детект: комментарии и boilerplate тоже считаются.
constexpr size_t kMaxDupLines = 200000;
constexpr size_t kMaxDupGroups = 50;
constexpr size_t kMaxDupSeedsPerGroup = 20;
constexpr size_t kMaxDupExtend = 400;
constexpr size_t kMaxDupOccurrences = 8;

std::string normalize_line(const std::string& s) {
    std::string out;
    bool space = false;
    for (char c : s) {
        if (c == ' ' || c == '\t' || c == '\r') {
            if (!out.empty()) space = true;
            continue;
        }
        if (space) {
            out += ' ';
            space = false;
        }
        out += c;
    }
    return out;
}

// Строка, в которой есть за что зацепиться. Скобки и пустые строки
// одинаковы во всех файлах и без фильтра дали бы «дубликат» из одного `}`.
bool meaningful_line(const std::string& t) {
    size_t n = 0;
    for (char c : t)
        if (std::isalnum((unsigned char)c) || c == '_') ++n;
    return n >= 3;
}

unsigned long long window_hash(const std::vector<unsigned long long>& lh,
                               size_t start, size_t n) {
    unsigned long long h = 1469598103934665603ULL;
    for (size_t k = 0; k < n; ++k) {
        h ^= lh[start + k];
        h *= 1099511628211ULL;
        h ^= 0x9e3779b97f4a7c15ULL;
        h *= 1099511628211ULL;
    }
    return h;
}

struct DupGroup {
    int len = 0;
    std::vector<std::array<int, 3>> occ;  // файл, первая строка, последняя (0-based)
};

ToolResult dupes_result(const std::vector<FileEntry>& files,
                        const std::string& root_abs, int min_lines,
                        long long max_chars, bool json,
                        long long cache_generated_at = 0) {
    std::vector<std::vector<std::string>> lines(files.size());
    size_t total_lines = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        std::string text;
        if (!read_text_file(fs::path(root_abs) / files[i].rel, text)) continue;
        std::istringstream in(text);
        std::string line;
        while (std::getline(in, line) && total_lines < kMaxDupLines) {
            lines[i].push_back(normalize_line(line));
            ++total_lines;
        }
    }

    std::unordered_map<unsigned long long, std::vector<std::pair<int, int>>>
        windows;
    for (int i = 0; i < (int)lines.size(); ++i) {
        const auto& f = lines[i];
        if ((int)f.size() < min_lines) continue;
        std::vector<unsigned long long> lh(f.size());
        for (size_t k = 0; k < f.size(); ++k) lh[k] = fnv1a64(f[k]);
        for (size_t s = 0; s + (size_t)min_lines <= f.size(); ++s) {
            size_t meaningful = 0;
            for (size_t k = 0; k < (size_t)min_lines; ++k)
                if (meaningful_line(f[s + k])) ++meaningful;
            if (meaningful < 2) continue;
            windows[window_hash(lh, s, (size_t)min_lines)].push_back(
                {i, (int)s});
        }
    }

    auto extend = [&](int fa, size_t sa, int fb, size_t sb) {
        size_t n = 0;
        const auto& a = lines[fa];
        const auto& b = lines[fb];
        while (sa + n < a.size() && sb + n < b.size() &&
               n < kMaxDupExtend && a[sa + n] == b[sb + n])
            ++n;
        return n;
    };

    std::set<std::array<int, 4>> seen;
    std::vector<DupGroup> pairs;
    for (const auto& kv : windows) {
        const auto& occ = kv.second;
        if (occ.size() < 2) continue;
        const auto& o0 = occ[0];
        size_t handled = 0;
        for (size_t j = 1; j < occ.size() && handled < kMaxDupSeedsPerGroup;
             ++j) {
            if (occ[j].first == o0.first) continue;
            int fa = o0.first, sa = o0.second;
            int fb = occ[j].first, sb = occ[j].second;
            if (fb < fa || (fb == fa && sb < sa)) {
                std::swap(fa, fb);
                std::swap(sa, sb);
            }
            const size_t len = extend(fa, sa, fb, sb);
            if ((int)len < min_lines) continue;
            ++handled;
            if (!seen.insert({fa, sa, fb, sb}).second) continue;
            DupGroup g;
            g.len = (int)len;
            g.occ = {{fa, sa, sa + (int)len - 1}, {fb, sb, sb + (int)len - 1}};
            pairs.push_back(std::move(g));
        }
    }

    // Самое длинное первым и без блоков, целиком вложенных в другой блок.
    std::sort(pairs.begin(), pairs.end(),
              [](const DupGroup& l, const DupGroup& r) {
                  if (l.len != r.len) return l.len > r.len;
                  if (l.occ[0][0] != r.occ[0][0])
                      return l.occ[0][0] < r.occ[0][0];
                  return l.occ[0][1] < r.occ[0][1];
              });
    std::vector<DupGroup> kept;
    for (const auto& b : pairs) {
        bool contained = false;
        for (const auto& k : kept) {
            if (k.len < b.len) continue;
            if (k.occ[0][0] != b.occ[0][0] || k.occ[1][0] != b.occ[1][0])
                continue;
            if (k.occ[0][1] <= b.occ[0][1] && b.occ[0][2] <= k.occ[0][2] &&
                k.occ[1][1] <= b.occ[1][1] && b.occ[1][2] <= k.occ[1][2]) {
                contained = true;
                break;
            }
        }
        if (!contained) kept.push_back(b);
    }

    // Одинаковый блок, найденный из разных стартовых окон, сливается по
    // содержимому: пользователю нужны группы файлов, а не пары строк.
    std::map<std::string, DupGroup> grouped;
    for (const auto& b : kept) {
        std::string key;
        for (int l = b.occ[0][1]; l <= b.occ[0][2]; ++l) {
            key += lines[b.occ[0][0]][l];
            key += '\n';
        }
        DupGroup& g = grouped[key];
        if (g.len == 0) g.len = b.len;
        for (const auto& o : b.occ) {
            bool have = false;
            for (const auto& e : g.occ)
                if (e[0] == o[0] && e[1] == o[1]) have = true;
            if (!have) g.occ.push_back(o);
        }
    }
    std::vector<DupGroup> groups;
    for (auto& kv : grouped) groups.push_back(std::move(kv.second));
    std::sort(groups.begin(), groups.end(),
              [](const DupGroup& l, const DupGroup& r) {
                  if (l.len != r.len) return l.len > r.len;
                  return l.occ[0] < r.occ[0];
              });
    std::set<int> dup_files;
    for (const auto& g : groups)
        for (const auto& o : g.occ) dup_files.insert(o[0]);

    if (json) {
        std::vector<Json> entries;
        std::vector<std::string> texts;
        for (const auto& g : groups) {
            Json e = Json::object();
            e.set("lines", Json((long long)g.len));
            Json occ = Json::array();
            for (size_t k = 0;
                 k < g.occ.size() && k < kMaxDupOccurrences; ++k) {
                Json o = Json::object();
                o.set("path", Json(files[g.occ[k][0]].rel));
                o.set("start", Json((long long)g.occ[k][1] + 1));
                o.set("end", Json((long long)g.occ[k][2] + 1));
                occ.push_back(std::move(o));
            }
            if (g.occ.size() > kMaxDupOccurrences)
                e.set("more", Json((long long)(g.occ.size() - kMaxDupOccurrences)));
            e.set("occurrences", std::move(occ));
            texts.push_back(e.dump());
            entries.push_back(std::move(e));
        }
        const size_t shown =
            budgeted_count(texts, 200, max_chars, 128);
        Json arr = Json::array();
        for (size_t k = 0; k < shown; ++k)
            arr.push_back(std::move(entries[k]));
        Json stats = Json::object();
        stats.set("groups", Json((long long)groups.size()));
        stats.set("files", Json((long long)dup_files.size()));
        stats.set("shown", Json((long long)shown));
        stats.set("cache_age_seconds", Json(cache_age_seconds(cache_generated_at)));
        stats.set("cache_age", Json(cache_age_seconds(cache_generated_at)));
        stats.set("truncated", Json(shown < entries.size()));
        Json root_json = Json::object();
        root_json.set("version", Json(1LL));
        root_json.set("mode", Json(std::string("dupes")));
        root_json.set("min_lines", Json((long long)min_lines));
        root_json.set("stats", std::move(stats));
        root_json.set("duplicates", std::move(arr));
        return {root_json.dump(), false};
    }

    std::ostringstream head;
    head << "[repo map] duplicates: min_lines=" << min_lines
         << " groups=" << groups.size() << " files=" << dup_files.size()
         << " age=" << cache_age_label(cache_generated_at) << "\n";
    std::string out = head.str();
    size_t shown = 0;
    for (const auto& g : groups) {
        std::string line = " " + std::to_string(g.len) + " lines:";
        for (size_t k = 0; k < g.occ.size() && k < 3; ++k)
            line += " " + files[g.occ[k][0]].rel + ":" +
                    std::to_string(g.occ[k][1] + 1) + "-" +
                    std::to_string(g.occ[k][2] + 1);
        if (g.occ.size() > 3)
            line += " +" + std::to_string(g.occ.size() - 3);
        line += "\n";
        if (out.size() + line.size() + 120 > (size_t)max_chars) break;
        out += line;
        ++shown;
    }
    if (shown < groups.size()) {
        out += "[truncated " + std::to_string(groups.size() - shown) +
               "; max_chars=" +
               std::to_string(std::min<long long>(kMaxCharsCap, max_chars * 2)) +
               "]\n";
    }
    return {out, false};
}

} // namespace

double repo_path_rank_weight(const std::string& rel) {
    const std::string r = "/" + lower_ascii(rel);
    double w = 1.0;
    if (r.find("/scripts/") != std::string::npos ||
        r.find("/examples/") != std::string::npos ||
        r.find("/bench/") != std::string::npos ||
        r.find("/benchmarks/") != std::string::npos)
        w *= 0.55;
    if (r.find("/tests/") != std::string::npos ||
        r.find("/test/") != std::string::npos)
        w *= 0.70;
    const std::string base = fs::path(r).filename().string();
    if (starts_with(base, "test_") || base.find("_test.") != std::string::npos)
        w *= 0.85;
    return w;
}

ToolResult tool_repo_map(const Json& a, const std::string& root) {
    const std::string path_filter = json_string(a, "path");
    const std::string query = json_string(a, "query");
    long long max_chars = json_int(a, "max_chars", kDefaultMaxChars);
    if (max_chars < 500) max_chars = 500;
    if (max_chars > kMaxCharsCap) max_chars = kMaxCharsCap;
    long long max_files = json_int(a, "max_files", kDefaultMaxFiles);
    if (max_files < 50) max_files = 50;
    if (max_files > kMaxFilesCap) max_files = kMaxFilesCap;
    const bool refresh = a.get("refresh").as_bool(false);
    const bool reverse = a.get("reverse").as_bool(false);
    long long depth = json_int(a, "depth", 2);
    if (depth < 1) depth = 1;
    if (depth > 5) depth = 5;
    const std::string format = lower_ascii(json_string(a, "format", "text"));
    const std::string mode = lower_ascii(json_string(a, "mode", "map"));
    // tests_for=<файл|каталог>: обратные зависимости, оставленные только
    // тестовыми путями. Цель, как и у reverse, а не фильтр обхода.
    const std::string tests_for = json_string(a, "tests_for");
    // Окно поиска дубликатов: 6 строк достаточно, чтобы совпадение было
    // блоком, а не одной общей строкой include.
    int min_lines = (int)json_int(a, "min_lines", 6);
    if (min_lines < 2) min_lines = 2;
    if (min_lines > 50) min_lines = 50;

    std::error_code ec;
    fs::path rootp = fs::weakly_canonical(fs::path(root), ec);
    if (ec) rootp = fs::absolute(root);
    const std::string root_abs = rootp.string();

    // out=... сохраняет полный JSON в проект и возвращает только сводку:
    // схема проекта не должна проходить через контекст модели.
    const std::string out_arg = json_string(a, "out");
    fs::path out_full;
    if (!out_arg.empty() && !safe_out_path(root_abs, out_arg, out_full))
        return {"error: out must be a relative path inside the project", true};
    if (!out_arg.empty() && format != "json")
        return {"error: out requires format=json", true};
    const bool to_file = !out_arg.empty();
    auto finish = [&](const std::string& text) -> ToolResult {
        if (!to_file) return {text, false};
        std::error_code wec;
        if (out_full.has_parent_path())
            fs::create_directories(out_full.parent_path(), wec);
        std::ofstream f(out_full, std::ios::binary | std::ios::trunc);
        if (!f) return {"error: cannot write " + out_arg, true};
        f << text;
        if (!f) return {"error: write failed: " + out_arg, true};
        return {"saved repo map to " + out_arg + " (" +
                    std::to_string(text.size()) + " bytes)",
                false};
    };

    const fs::path cache_p = cache_path_for(root_abs);
    Cache cache;
    long long cache_generated_at = 0;
    load_cache(cache_p, cache, &cache_generated_at);

    ScanStats st;
    st.cache_generated_at = cache_generated_at;
    // Обратным зависимостям нужен весь граф: path там — цель, а не фильтр.
    std::vector<FileEntry> files =
        collect(root_abs,
                (reverse || !tests_for.empty()) ? std::string() : path_filter,
                (size_t)max_files, refresh, cache, st);
    if (files.empty())
        return {"no matching source files in " + root_abs, false};

    std::vector<std::vector<int>> edges;
    // compile_commands.json даёт точные -I, если он есть в проекте.
    const CompileDb cdb = load_compile_db(root_abs);
    build_edges(files, edges, &cdb);
    size_t edge_count = 0;
    std::vector<int> fan_in(files.size(), 0);
    for (const auto& e : edges) {
        edge_count += e.size();
        for (int j : e) ++fan_in[j];
    }

    // Узкий вызов (path=...) не должен стирать кэш остальных файлов:
    // сохраняем объединение, а записи исчезнувших файлов вычищаем. Делаем это
    // до любых ранних выходов, чтобы карта не теряла уже разобранное.
    for (auto it = cache.begin(); it != cache.end();) {
        std::error_code fec;
        if (!fs::exists(fs::path(root_abs) / it->first, fec))
            it = cache.erase(it);
        else
            ++it;
    }
    save_cache(cache_p, cache);

    if (reverse) {
        std::string want = path_filter;
        std::replace(want.begin(), want.end(), '\\', '/');
        while (starts_with(want, "./")) want = want.substr(2);
        while (!want.empty() && want.back() == '/') want.pop_back();
        if (fs::path(want).is_absolute()) {
            std::error_code rec;
            want = fs::relative(fs::path(want), fs::path(root_abs), rec)
                       .generic_string();
        }
        if (want.empty()) return {"reverse needs path=<file|dir>", true};
        std::set<int> targets;
        for (int i = 0; i < (int)files.size(); ++i)
            if (files[i].rel == want) targets.insert(i);
        if (targets.empty())
            for (int i = 0; i < (int)files.size(); ++i)
                if (files[i].rel.rfind(want + "/", 0) == 0) targets.insert(i);
        if (targets.empty())
            return {"reverse: path not found in the map: " + want, true};

        std::vector<std::vector<int>> rev(files.size());
        for (int i = 0; i < (int)edges.size(); ++i)
            for (int j : edges[i]) rev[j].push_back(i);
        std::vector<int> dist(files.size(), -1);
        std::vector<int> queue;
        for (int t : targets) {
            dist[t] = 0;
            queue.push_back(t);
        }
        for (size_t qi = 0; qi < queue.size(); ++qi) {
            const int v = queue[qi];
            if (dist[v] >= depth) continue;
            for (int u : rev[v]) {
                if (dist[u] != -1) continue;
                dist[u] = dist[v] + 1;
                queue.push_back(u);
            }
        }
        std::vector<int> deps;
        for (int i = 0; i < (int)files.size(); ++i)
            if (dist[i] > 0) deps.push_back(i);
        std::sort(deps.begin(), deps.end(), [&](int l, int r) {
            if (dist[l] != dist[r]) return dist[l] < dist[r];
            return files[l].rel < files[r].rel;
        });

        if (format == "json") {
            std::vector<Json> entries;
            std::vector<std::string> texts;
            for (int idx : deps) {
                Json e = Json::object();
                e.set("path", Json(files[idx].rel));
                e.set("depth", Json((long long)dist[idx]));
                texts.push_back(e.dump());
                entries.push_back(std::move(e));
            }
            size_t shown =
                to_file ? entries.size()
                        : budgeted_count(texts, want.size() + 200, max_chars,
                                         128);
            const bool truncated = shown < entries.size();
            Json arr = Json::array();
            for (size_t k = 0; k < shown; ++k)
                arr.push_back(std::move(entries[k]));
            Json stats = Json::object();
            stats.set("targets", Json((long long)targets.size()));
            stats.set("dependents", Json((long long)deps.size()));
            stats.set("shown", Json((long long)shown));
            stats.set("cache", Json((long long)st.cache_hits));
            stats.set("cache_age_seconds", Json(cache_age_seconds(st.cache_generated_at)));
            stats.set("cache_age", Json(cache_age_seconds(st.cache_generated_at)));
            stats.set("truncated", Json(truncated));
            Json root_json = Json::object();
            root_json.set("version", Json(1LL));
            root_json.set("mode", Json(std::string("reverse")));
            root_json.set("target", Json(want));
            root_json.set("depth", Json(depth));
            root_json.set("stats", std::move(stats));
            root_json.set("dependents", std::move(arr));
            return finish(root_json.dump());
        }

        std::ostringstream head;
        head << "[repo map] reverse deps of " << want << " depth=" << depth
             << " targets=" << targets.size() << " dependents=" << deps.size()
             << " age=" << cache_age_label(st.cache_generated_at) << "\n";
        std::string out = head.str();
        size_t shown = 0;
        for (int idx : deps) {
            std::string line = "d=" + std::to_string(dist[idx]) + " " +
                               files[idx].rel + "\n";
            if (out.size() + line.size() + 120 > (size_t)max_chars) break;
            out += line;
            ++shown;
        }
        if (shown < deps.size()) {
            out += "[truncated " + std::to_string(deps.size() - shown) +
                   "; max_chars=" +
                   std::to_string(std::min<long long>(kMaxCharsCap,
                                                     max_chars * 2)) +
                   "]\n";
        }
        return finish(out);
    }

    if (mode == "dupes")
        return finish(dupes_result(files, root_abs, min_lines,
                                   to_file ? (1LL << 40) : max_chars,
                                   format == "json", cache_generated_at)
                          .text);

    if (mode == "arch")
        return finish(arch_result(files, edges, st,
                                  to_file ? (1LL << 40) : max_chars,
                                  (int)depth, format == "json")
                          .text);

    std::vector<double> rank = rank_files(files, edges, query);
    // Прикладной код важнее скриптов/тестов при том же графе ссылок.
    for (size_t i = 0; i < rank.size(); ++i)
        rank[i] *= repo_path_rank_weight(files[i].rel);

    std::vector<int> order(files.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](int l, int r) {
        if (rank[l] != rank[r]) return rank[l] > rank[r];
        return files[l].rel < files[r].rel;
    });

    // impact: кто зовёт символ и где он объявлен. Индекс строится из ссылок
    // AST хоста; без AST ссылок нет, и это честно помечается approximate,
    // а не выдаётся за «никто не зовёт».
    if (mode == "impact") {
        const std::string symbol = json_string(a, "symbol");
        if (symbol.empty()) return {"impact needs symbol=<name>", true};
        struct Hit {
            int file = 0;
            int line = 0;
            std::string kind;
        };
        std::vector<Hit> defs, refs;
        bool approximate = false;
        for (int i = 0; i < (int)files.size(); ++i) {
            const FileEntry& fe = files[i];
            if (!fe.ast && !fe.lang.empty()) approximate = true;
            for (const auto& s : fe.symbols)
                if (s.name == symbol && s.line > 0)
                    defs.push_back({i, s.line, s.kind});
            for (const auto& r : fe.sym_refs)
                if (r.name == symbol) refs.push_back({i, r.line, r.kind});
        }
        auto by_rank = [&](const Hit& l, const Hit& r) {
            if (rank[l.file] != rank[r.file])
                return rank[l.file] > rank[r.file];
            if (files[l.file].rel != files[r.file].rel)
                return files[l.file].rel < files[r.file].rel;
            return l.line < r.line;
        };
        std::sort(defs.begin(), defs.end(), by_rank);
        std::sort(refs.begin(), refs.end(), by_rank);

        if (format == "json") {
            std::vector<Json> dentries, rentries;
            std::vector<std::string> dtexts, rtexts;
            for (const auto& h : defs) {
                Json e = Json::object();
                e.set("path", Json(files[h.file].rel));
                e.set("line", Json((long long)h.line));
                e.set("kind", Json(h.kind));
                dtexts.push_back(e.dump());
                dentries.push_back(std::move(e));
            }
            for (const auto& h : refs) {
                Json e = Json::object();
                e.set("path", Json(files[h.file].rel));
                e.set("line", Json((long long)h.line));
                e.set("kind", Json(h.kind));
                rtexts.push_back(e.dump());
                rentries.push_back(std::move(e));
            }
            size_t base = symbol.size() + 200;
            const size_t shown_d =
                to_file ? dentries.size()
                        : budgeted_count(dtexts, base, max_chars, 128);
            for (size_t k = 0; k < shown_d; ++k) base += dtexts[k].size() + 1;
            const size_t shown_r =
                to_file ? rentries.size()
                        : budgeted_count(rtexts, base, max_chars, 128);
            const bool truncated =
                shown_d < dentries.size() || shown_r < rentries.size();
            Json arr_d = Json::array();
            for (size_t k = 0; k < shown_d; ++k)
                arr_d.push_back(std::move(dentries[k]));
            Json arr_r = Json::array();
            for (size_t k = 0; k < shown_r; ++k)
                arr_r.push_back(std::move(rentries[k]));
            Json stats = Json::object();
            stats.set("files", Json((long long)files.size()));
            stats.set("defs", Json((long long)defs.size()));
            stats.set("refs", Json((long long)refs.size()));
            stats.set("shown", Json((long long)(shown_d + shown_r)));
            stats.set("cache", Json((long long)st.cache_hits));
            stats.set("cache_age_seconds", Json(cache_age_seconds(st.cache_generated_at)));
            stats.set("cache_age", Json(cache_age_seconds(st.cache_generated_at)));
            stats.set("truncated", Json(truncated));
            stats.set("approximate", Json(approximate));
            Json root_json = Json::object();
            root_json.set("version", Json(1LL));
            root_json.set("mode", Json(std::string("impact")));
            root_json.set("symbol", Json(symbol));
            root_json.set("stats", std::move(stats));
            root_json.set("definitions", std::move(arr_d));
            root_json.set("references", std::move(arr_r));
            return finish(root_json.dump());
        }

        std::ostringstream head;
        head << "[repo map] impact of " << symbol << ": defs=" << defs.size()
             << " refs=" << refs.size();
        if (approximate) head << " approximate=1";
        head << " age=" << cache_age_label(st.cache_generated_at) << "\n";
        std::string out = head.str();
        size_t shown = 0;
        bool truncated = false;
        auto add_hit = [&](const char* tag, const Hit& h) {
            const std::string line = std::string(tag) + " " +
                                     files[h.file].rel + ":" +
                                     std::to_string(h.line) + " " + h.kind +
                                     "\n";
            if (out.size() + line.size() + 120 > (size_t)max_chars)
                return false;
            out += line;
            ++shown;
            return true;
        };
        for (const auto& h : defs)
            if (!add_hit("def", h)) {
                truncated = true;
                break;
            }
        if (!truncated)
            for (const auto& h : refs)
                if (!add_hit("ref", h)) {
                    truncated = true;
                    break;
                }
        const size_t total = defs.size() + refs.size();
        if (truncated || shown < total) {
            out += "[truncated " + std::to_string(total - shown) +
                   "; max_chars=" +
                   std::to_string(std::min<long long>(kMaxCharsCap,
                                                     max_chars * 2)) +
                   "]\n";
        }
        return finish(out);
    }

    // tests_for: кто из тестов зависит от цели. Обход как у reverse, но в
    // результат попадают только тестовые пути: перед правкой важно видеть
    // именно проверки, а не все файлы.
    if (!tests_for.empty()) {
        std::string want = tests_for;
        std::replace(want.begin(), want.end(), '\\', '/');
        while (starts_with(want, "./")) want = want.substr(2);
        while (!want.empty() && want.back() == '/') want.pop_back();
        if (fs::path(want).is_absolute()) {
            std::error_code rec;
            want = fs::relative(fs::path(want), fs::path(root_abs), rec)
                       .generic_string();
        }
        std::set<int> targets;
        for (int i = 0; i < (int)files.size(); ++i)
            if (files[i].rel == want) targets.insert(i);
        if (targets.empty())
            for (int i = 0; i < (int)files.size(); ++i)
                if (files[i].rel.rfind(want + "/", 0) == 0) targets.insert(i);
        if (targets.empty())
            return {"tests_for: path not found in the map: " + want, true};

        std::vector<std::vector<int>> rev(files.size());
        for (int i = 0; i < (int)edges.size(); ++i)
            for (int j : edges[i]) rev[j].push_back(i);
        std::vector<int> dist(files.size(), -1);
        std::vector<int> queue;
        for (int t : targets) {
            dist[t] = 0;
            queue.push_back(t);
        }
        for (size_t qi = 0; qi < queue.size(); ++qi) {
            const int v = queue[qi];
            if (dist[v] >= depth) continue;
            for (int u : rev[v]) {
                if (dist[u] != -1) continue;
                dist[u] = dist[v] + 1;
                queue.push_back(u);
            }
        }
        std::vector<int> found;
        for (int i = 0; i < (int)files.size(); ++i)
            if (dist[i] > 0 && is_test_path(files[i].rel)) found.push_back(i);
        std::sort(found.begin(), found.end(), [&](int l, int r) {
            if (dist[l] != dist[r]) return dist[l] < dist[r];
            if (rank[l] != rank[r]) return rank[l] > rank[r];
            return files[l].rel < files[r].rel;
        });

        if (format == "json") {
            std::vector<Json> entries;
            std::vector<std::string> texts;
            for (int idx : found) {
                Json e = Json::object();
                e.set("path", Json(files[idx].rel));
                e.set("depth", Json((long long)dist[idx]));
                texts.push_back(e.dump());
                entries.push_back(std::move(e));
            }
            const size_t shown =
                to_file ? entries.size()
                        : budgeted_count(texts, want.size() + 200, max_chars,
                                         128);
            const bool truncated = shown < entries.size();
            Json arr = Json::array();
            for (size_t k = 0; k < shown; ++k)
                arr.push_back(std::move(entries[k]));
            Json stats = Json::object();
            stats.set("targets", Json((long long)targets.size()));
            stats.set("found", Json((long long)found.size()));
            stats.set("shown", Json((long long)shown));
            stats.set("cache", Json((long long)st.cache_hits));
            stats.set("cache_age_seconds", Json(cache_age_seconds(st.cache_generated_at)));
            stats.set("cache_age", Json(cache_age_seconds(st.cache_generated_at)));
            stats.set("truncated", Json(truncated));
            Json root_json = Json::object();
            root_json.set("version", Json(1LL));
            root_json.set("mode", Json(std::string("tests")));
            root_json.set("target", Json(want));
            root_json.set("depth", Json(depth));
            root_json.set("stats", std::move(stats));
            root_json.set("tests", std::move(arr));
            return finish(root_json.dump());
        }

        std::ostringstream head;
        head << "[repo map] tests for " << want << " depth=" << depth
             << " targets=" << targets.size() << " found=" << found.size()
             << " age=" << cache_age_label(st.cache_generated_at) << "\n";
        std::string out = head.str();
        size_t shown = 0;
        for (int idx : found) {
            const std::string line =
                "d=" + std::to_string(dist[idx]) + " " + files[idx].rel + "\n";
            if (out.size() + line.size() + 120 > (size_t)max_chars) break;
            out += line;
            ++shown;
        }
        if (shown < found.size()) {
            out += "[truncated " + std::to_string(found.size() - shown) +
                   "; max_chars=" +
                   std::to_string(std::min<long long>(kMaxCharsCap,
                                                     max_chars * 2)) +
                   "]\n";
        }
        return finish(out);
    }

    if (format == "json") {
        std::vector<Json> entries;
        std::vector<std::string> texts;
        for (int idx : order) {
            Json e = file_json(files[idx], rank[idx], fan_in[idx], edges[idx],
                               files);
            texts.push_back(e.dump());
            entries.push_back(std::move(e));
        }
        const size_t base_len = query.size() + path_filter.size() + 200;
        size_t shown =
            to_file ? entries.size()
                    : budgeted_count(texts, base_len, max_chars, 128);
        bool truncated = shown < entries.size();
        if (shown == 0 && !entries.empty()) {
            // Даже в жёстком бюджете отдаём хотя бы путь первого файла.
            Json e = Json::object();
            e.set("path", Json(files[order[0]].rel));
            entries[0] = std::move(e);
            shown = 1;
            truncated = true;
        }
        Json arr = Json::array();
        for (size_t k = 0; k < shown; ++k)
            arr.push_back(std::move(entries[k]));
        Json stats = Json::object();
        stats.set("files", Json((long long)files.size()));
        stats.set("shown", Json((long long)shown));
        stats.set("cache", Json((long long)st.cache_hits));
        stats.set("cache_age_seconds", Json(cache_age_seconds(st.cache_generated_at)));
        stats.set("cache_age", Json(cache_age_seconds(st.cache_generated_at)));
        stats.set("ast", Json((long long)st.ast_ok));
        stats.set("text", Json((long long)st.text_fallback));
        stats.set("links", Json((long long)edge_count));
        stats.set("compile_db", Json((long long)cdb.include_dirs.size()));
        stats.set("truncated", Json(truncated));
        Json root_json = Json::object();
        root_json.set("version", Json(1LL));
        root_json.set("query", Json(query));
        root_json.set("path", Json(path_filter));
        root_json.set("stats", std::move(stats));
        root_json.set("files", std::move(arr));
        return finish(root_json.dump());
    }

    const double top_threshold =
        rank[order[std::min<size_t>(9, order.size() - 1)]];

    // Сводка по верхнему уровню дерева.
    std::map<std::string, size_t> top_dirs;
    for (const auto& f : files) {
        const fs::path p(f.rel);
        const std::string d =
            p.has_parent_path() ? p.begin()->string() : std::string(".");
        ++top_dirs[d];
    }
    std::vector<std::pair<size_t, std::string>> dir_list;
    for (const auto& kv : top_dirs) dir_list.emplace_back(kv.second, kv.first);
    std::sort(dir_list.begin(), dir_list.end(),
              [](const auto& x, const auto& y) {
                  if (x.first != y.first) return x.first > y.first;
                  return x.second < y.second;
              });

    std::ostringstream head;
    head << "[repo map] files=" << files.size();
    if (st.file_limit) head << "+";
    head << " cache=" << st.cache_hits << " ast=" << st.ast_ok
         << " text=" << st.text_fallback << " links=" << edge_count;
    if (!cdb.include_dirs.empty()) head << " cdb=" << cdb.include_dirs.size();
    head << " age=" << cache_age_label(st.cache_generated_at);
    head << " budget=" << max_chars << "\n";
    head << "kinds: f=function c=class m=method n=namespace e=enum "
            "t=typedef d=macro s=section b=block\n";
    if (!dir_list.empty()) {
        head << "top:";
        for (size_t i = 0; i < dir_list.size() && i < 8; ++i)
            head << " " << dir_list[i].second << ":" << dir_list[i].first;
        head << "\n";
    }

    std::string out = head.str();
    size_t shown = 0;
    bool truncated = false;
    for (int idx : order) {
        const FileEntry& fe = files[idx];
        const size_t sym_limit = rank[idx] >= top_threshold ? 8 : 3;
        const std::string syms = render_symbols(fe, sym_limit);
        std::string line = fe.rel;
        // Входящие связи: сколько файлов зависят от этого.
        if (fan_in[idx] > 0) line += " <-" + std::to_string(fan_in[idx]);
        if (!syms.empty()) {
            line += ": ";
            line += syms;
        }
        line += '\n';
        // Резерв под хвост-подсказку.
        if (out.size() + line.size() + 200 > (size_t)max_chars) {
            truncated = true;
            break;
        }
        out += line;
        ++shown;
    }
    if (truncated || shown < files.size()) {
        std::ostringstream tail;
        tail << "[truncated " << (files.size() - shown)
             << " files; zoom: repo_map path=<dir> | query=<term> | max_chars="
             << std::min<long long>(kMaxCharsCap, max_chars * 2)
             << " | reverse=1 depth=<n>]\n";
        out += tail.str();
    }
    return finish(out);
}

} // namespace tim

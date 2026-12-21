// json.cpp — реализация крошечного JSON.
#include "json.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace AGENT_NS {

namespace {

struct Parser {
    const std::string& s;
    size_t i = 0;
    std::string err;

    explicit Parser(const std::string& text) : s(text) {}

    void skip_ws() {
        while (i < s.size()) {
            char c = s[i];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++i;
            else break;
        }
    }

    bool fail(const std::string& m) { if (err.empty()) err = m; return false; }

    static void append_utf8(std::string& out, unsigned cp) {
        if (cp <= 0x7F) {
            out += static_cast<char>(cp);
        } else if (cp <= 0x7FF) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp <= 0xFFFF) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    bool parse_hex4(unsigned& v) {
        if (i + 4 > s.size()) return fail("bad \\u escape");
        v = 0;
        for (int k = 0; k < 4; ++k) {
            char c = s[i++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (c - '0');
            else if (c >= 'a' && c <= 'f') v |= (c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (c - 'A' + 10);
            else return fail("bad hex in \\u");
        }
        return true;
    }

    bool parse_string(std::string& out) {
        if (i >= s.size() || s[i] != '"') return fail("expected string");
        ++i;
        out.clear();
        while (i < s.size()) {
            char c = s[i++];
            if (c == '"') return true;
            if (c == '\\') {
                if (i >= s.size()) return fail("bad escape");
                char e = s[i++];
                switch (e) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u': {
                        unsigned cp;
                        if (!parse_hex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (i + 1 < s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                                i += 2;
                                unsigned lo;
                                if (!parse_hex4(lo)) return false;
                                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            }
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: return fail("bad escape char");
                }
            } else {
                out += c;
            }
        }
        return fail("unterminated string");
    }

    bool parse_number(Json& out) {
        size_t start = i;
        if (i < s.size() && (s[i] == '-' || s[i] == '+')) ++i;
        bool is_double = false;
        while (i < s.size()) {
            char c = s[i];
            if (c >= '0' && c <= '9') { ++i; }
            else if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') {
                is_double = true; ++i;
            } else break;
        }
        if (start == i) return fail("bad number");
        std::string tok = s.substr(start, i - start);
        if (is_double) {
            out = Json(std::strtod(tok.c_str(), nullptr));
        } else {
            errno = 0;
            long long v = std::strtoll(tok.c_str(), nullptr, 10);
            out = Json(v);
        }
        return true;
    }

    bool parse_value(Json& out) {
        skip_ws();
        if (i >= s.size()) return fail("unexpected end");
        char c = s[i];
        if (c == '{') return parse_object(out);
        if (c == '[') return parse_array(out);
        if (c == '"') {
            std::string str;
            if (!parse_string(str)) return false;
            out = Json(std::move(str));
            return true;
        }
        if (c == 't' || c == 'f') {
            if (s.compare(i, 4, "true") == 0) { i += 4; out = Json(true); return true; }
            if (s.compare(i, 5, "false") == 0) { i += 5; out = Json(false); return true; }
            return fail("bad literal");
        }
        if (c == 'n') {
            if (s.compare(i, 4, "null") == 0) { i += 4; out = Json(); return true; }
            return fail("bad literal");
        }
        return parse_number(out);
    }

    bool parse_array(Json& out) {
        out = Json::array();
        ++i;  // [
        skip_ws();
        if (i < s.size() && s[i] == ']') { ++i; return true; }
        for (;;) {
            Json v;
            if (!parse_value(v)) return false;
            out.push_back(std::move(v));
            skip_ws();
            if (i >= s.size()) return fail("unterminated array");
            if (s[i] == ',') { ++i; continue; }
            if (s[i] == ']') { ++i; return true; }
            return fail("expected , or ]");
        }
    }

    bool parse_object(Json& out) {
        out = Json::object();
        ++i;  // {
        skip_ws();
        if (i < s.size() && s[i] == '}') { ++i; return true; }
        for (;;) {
            skip_ws();
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (i >= s.size() || s[i] != ':') return fail("expected :");
            ++i;
            Json v;
            if (!parse_value(v)) return false;
            out.set(std::move(key), std::move(v));
            skip_ws();
            if (i >= s.size()) return fail("unterminated object");
            if (s[i] == ',') { ++i; continue; }
            if (s[i] == '}') { ++i; return true; }
            return fail("expected , or }");
        }
    }
};

void dump_string(std::string& out, const std::string& s) {
    out += '"';
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c) {
            case '\\': out += "\\\\"; ++i; continue;
            case '"': out += "\\\""; ++i; continue;
            case '\n': out += "\\n"; ++i; continue;
            case '\r': out += "\\r"; ++i; continue;
            case '\t': out += "\\t"; ++i; continue;
            case '\b': out += "\\b"; ++i; continue;
            case '\f': out += "\\f"; ++i; continue;
            default: break;
        }
        if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
            out += buf;
            ++i;
            continue;
        }
        if (c < 0x80) {
            out += static_cast<char>(c);
            ++i;
            continue;
        }

        /* Проверяем UTF-8 вручную: JSON обязан быть валидным UTF-8.
         * Вывод инструментов может содержать произвольные байты
         * (бинарные файлы, обрезанные символы), и если пропустить их
         * как есть, хост отвергает весь запрос при nlohmann::json::parse. */
        size_t len = 0;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;

        bool ok = (len != 0 && i + len <= s.size());
        if (ok) {
            for (size_t k = 1; k < len; ++k) {
                if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) {
                    ok = false;
                    break;
                }
            }
        }
        if (ok) {
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            if (len == 2) {
                ok = (c >= 0xC2);                      /* без overlong */
            } else if (len == 3) {
                if (c == 0xE0) ok = (c1 >= 0xA0);      /* без overlong */
                else if (c == 0xED) ok = (c1 <= 0x9F); /* без суррогатов */
            } else if (len == 4) {
                if (c == 0xF0) ok = (c1 >= 0x90);      /* без overlong */
                else if (c == 0xF4) ok = (c1 <= 0x8F); /* <= U+10FFFF */
                else ok = (c <= 0xF3);
            }
        }
        if (ok) {
            out.append(s, i, len);
            i += len;
        } else {
            /* Заменяем битый символ и схлопываем весь битый участок в
             * один U+FFFD, чтобы не раздувать сообщение. */
            out += "\\ufffd";
            ++i;
            while (i < s.size() &&
                   (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) {
                ++i;
            }
        }
    }
    out += '"';
}

} // namespace

bool Json::parse(const std::string& text, Json& out, std::string* error) {
    Parser p(text);
    Json v;
    if (!p.parse_value(v)) {
        if (error) *error = p.err.empty() ? "parse error" : p.err;
        return false;
    }
    p.skip_ws();
    if (p.i != text.size()) {
        if (error) *error = "trailing garbage";
        return false;
    }
    out = std::move(v);
    return true;
}

const Json* Json::find(const std::string& key) const {
    if (type_ != Type::Object) return nullptr;
    for (const auto& kv : obj_) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

const Json* Json::find_path(const std::string& path) const {
    const Json* cur = this;
    size_t i = 0;
    while (i < path.size() && cur) {
        if (path[i] == '.') { ++i; continue; }
        if (path[i] == '[') {
            size_t e = path.find(']', i);
            if (e == std::string::npos) return nullptr;
            long long idx = std::strtoll(path.substr(i + 1, e - i - 1).c_str(), nullptr, 10);
            if (!cur->is_array() || idx < 0 || static_cast<size_t>(idx) >= cur->size())
                return nullptr;
            cur = &cur->at(static_cast<size_t>(idx));
            i = e + 1;
        } else {
            size_t e = path.find_first_of(".[", i);
            std::string key = path.substr(i, e == std::string::npos ? e : e - i);
            cur = cur->find(key);
            i = (e == std::string::npos) ? path.size() : e;
        }
    }
    return cur;
}

void Json::dump_into(std::string& out, int indent, int depth) const {
    const bool pretty = indent >= 0;
    auto nl = [&]() {
        if (pretty) {
            out += '\n';
            out.append(static_cast<size_t>(indent) * static_cast<size_t>(depth + 1), ' ');
        }
    };
    switch (type_) {
        case Type::Null: out += "null"; break;
        case Type::Bool: out += bool_ ? "true" : "false"; break;
        case Type::Int: out += std::to_string(int_); break;
        case Type::Double: {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%.17g", num_);
            out += buf;
            break;
        }
        case Type::String: dump_string(out, str_); break;
        case Type::Array: {
            out += '[';
            for (size_t k = 0; k < arr_.size(); ++k) {
                if (k) out += ',';
                nl();
                arr_[k].dump_into(out, indent, depth + 1);
            }
            if (!arr_.empty()) {
                if (pretty) {
                    out += '\n';
                    out.append(static_cast<size_t>(indent) * static_cast<size_t>(depth), ' ');
                }
            }
            out += ']';
            break;
        }
        case Type::Object: {
            out += '{';
            for (size_t k = 0; k < obj_.size(); ++k) {
                if (k) out += ',';
                nl();
                dump_string(out, obj_[k].first);
                out += pretty ? ": " : ":";
                obj_[k].second.dump_into(out, indent, depth + 1);
            }
            if (!obj_.empty()) {
                if (pretty) {
                    out += '\n';
                    out.append(static_cast<size_t>(indent) * static_cast<size_t>(depth), ' ');
                }
            }
            out += '}';
            break;
        }
    }
}

std::string Json::dump(int indent) const {
    std::string out;
    dump_into(out, indent, 0);
    return out;
}

std::string json_string(const Json& j, const std::string& path, const std::string& def) {
    const Json* p = j.find_path(path);
    return (p && p->is_string()) ? p->as_string() : def;
}

long long json_int(const Json& j, const std::string& path, long long def) {
    const Json* p = j.find_path(path);
    return p ? p->as_int(def) : def;
}

} // namespace AGENT_NS
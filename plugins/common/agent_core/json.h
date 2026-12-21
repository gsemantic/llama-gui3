// json.h — крошечный JSON (разбор + сериализация) для общего ядра агента.
//
// Самодостаточный: без внешних зависимостей. Поддерживает ровно то, что
// нужно агенту: объекты, массивы, строки (с \uXXXX → UTF-8), числа,
// true/false/null. Строгий разбор: весь вход — одно значение.
#pragma once

#include "agent_ns.h"

#include <string>
#include <utility>
#include <vector>

namespace AGENT_NS {

class Json {
public:
    enum class Type { Null, Bool, Int, Double, String, Array, Object };

    Json() : type_(Type::Null) {}
    explicit Json(bool b) : type_(Type::Bool), bool_(b) {}
    explicit Json(long long n) : type_(Type::Int), int_(n) {}
    explicit Json(double d) : type_(Type::Double), num_(d) {}
    explicit Json(std::string s) : type_(Type::String), str_(std::move(s)) {}

    static Json array() { Json j; j.type_ = Type::Array; return j; }
    static Json object() { Json j; j.type_ = Type::Object; return j; }

    static bool parse(const std::string& text, Json& out, std::string* error = nullptr);

    Type type() const { return type_; }
    bool is_null() const { return type_ == Type::Null; }
    bool is_bool() const { return type_ == Type::Bool; }
    bool is_number() const { return type_ == Type::Int || type_ == Type::Double; }
    bool is_string() const { return type_ == Type::String; }
    bool is_array() const { return type_ == Type::Array; }
    bool is_object() const { return type_ == Type::Object; }

    bool as_bool(bool def = false) const { return type_ == Type::Bool ? bool_ : def; }
    long long as_int(long long def = 0) const {
        if (type_ == Type::Int) return int_;
        if (type_ == Type::Double) return static_cast<long long>(num_);
        return def;
    }
    double as_double(double def = 0.0) const {
        if (type_ == Type::Double) return num_;
        if (type_ == Type::Int) return static_cast<double>(int_);
        return def;
    }
    const std::string& as_string() const { return str_; }
    std::string as_string_or(const std::string& def) const {
        return type_ == Type::String ? str_ : def;
    }

    // Массив
    size_t size() const { return type_ == Type::Array ? arr_.size() : 0; }
    const Json& at(size_t i) const { return arr_.at(i); }
    Json& at(size_t i) { return arr_.at(i); }
    void push_back(Json v) { type_ = Type::Array; arr_.push_back(std::move(v)); }

    // Объект
    bool has(const std::string& key) const { return find(key) != nullptr; }
    const Json& get(const std::string& key) const {
        static const Json kNull;
        const Json* p = find(key);
        return p ? *p : kNull;
    }
    void set(const std::string& key, Json v) {
        type_ = Type::Object;
        for (auto& kv : obj_) {
            if (kv.first == key) { kv.second = std::move(v); return; }
        }
        obj_.emplace_back(key, std::move(v));
    }

    // Путь "a.b[0].c"
    const Json* find_path(const std::string& path) const;

    std::string dump(int indent = -1) const;

private:
    const Json* find(const std::string& key) const;
    void dump_into(std::string& out, int indent, int depth) const;

    Type type_;
    bool bool_ = false;
    long long int_ = 0;
    double num_ = 0.0;
    std::string str_;
    std::vector<Json> arr_;
    std::vector<std::pair<std::string, Json>> obj_;
};

// Удобные геттеры по пути.
std::string json_string(const Json& j, const std::string& path,
                        const std::string& def = "");
long long json_int(const Json& j, const std::string& path, long long def = 0);

} // namespace AGENT_NS
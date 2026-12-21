#include "config_store.h"

namespace news_rewriter {
namespace {

// Верхний уровень конфига: имена и допустимые типы. Опечатка вроде
// "rewites" иначе молча игнорировалась бы config_from_json, а неверный тип
// sources сбросил бы список к дефолтному источнику.
bool validate_patch(const Json& partial, std::string* error) {
    struct Rule {
        const char* name;
        bool object;
        bool array;
        bool number;
    };
    static const Rule kRules[] = {
        {"sources", false, true, false},
        {"rewrite", true, false, false},
        {"sink", true, false, false},
        {"network", true, false, false},
        {"links", true, false, false},
        {"schedule_minutes", false, false, true},
        {"max_items_per_source", false, false, true},
        {"max_age_hours", false, false, true},
        {"max_retries", false, false, true},
    };
    for (const std::string& k : partial.keys()) {
        const Rule* rule = nullptr;
        for (const Rule& r : kRules) {
            if (k == r.name) {
                rule = &r;
                break;
            }
        }
        if (!rule) {
            if (error) *error = "unknown config section: " + k;
            return false;
        }
        const Json& v = partial.get(k);
        if ((rule->object && !v.is_object()) || (rule->array && !v.is_array()) ||
            (rule->number && !v.is_number())) {
            if (error) *error = "wrong type for config section: " + k;
            return false;
        }
    }
    return true;
}

} // namespace

Json json_deep_merge(const Json& base, const Json& patch) {
    if (!base.is_object() || !patch.is_object()) return patch;
    Json out = base;
    const std::vector<std::string> keys = patch.keys();
    for (const std::string& k : keys) {
        const Json& pv = patch.get(k);
        if (out.contains(k) && out.get(k).is_object() && pv.is_object()) {
            out[k] = json_deep_merge(out.get(k), pv);
        } else {
            out[k] = pv;
        }
    }
    return out;
}

void ConfigStore::set_persist(PersistFn fn) {
    std::lock_guard<std::mutex> lk(mtx_);
    persist_ = std::move(fn);
}

Config ConfigStore::get() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return cfg_;
}

void ConfigStore::set(const Config& cfg) {
    PersistFn persist;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        cfg_ = cfg;
        ++generation_;
        persist = persist_;
    }
    if (persist) persist(cfg);
}

bool ConfigStore::patch(const Json& partial, std::string* error,
                        std::vector<std::string>* changed) {
    if (!partial.is_object()) {
        if (error) *error = "patch must be a JSON object";
        return false;
    }
    if (!validate_patch(partial, error)) return false;

    Config next;
    Json before;
    PersistFn persist;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        before = config_to_json(cfg_);
        const Json merged = json_deep_merge(before, partial);
        next = config_from_json(merged);
        cfg_ = next;
        ++generation_;
        persist = persist_;
    }

    if (changed) {
        const Json after = config_to_json(next);
        for (const std::string& k : partial.keys()) {
            if (before.get(k).dump() != after.get(k).dump()) changed->push_back(k);
        }
    }
    if (persist) persist(next);
    return true;
}

Json ConfigStore::as_json() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return config_to_json(cfg_);
}

std::uint64_t ConfigStore::generation() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return generation_;
}

} // namespace news_rewriter

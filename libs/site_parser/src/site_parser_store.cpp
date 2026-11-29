#include "site_parser/site_parser.h"

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <sstream>

namespace site_parser {

Store& Store::instance() {
    static Store store;
    return store;
}

void Store::set_capacity(std::size_t n) {
    std::lock_guard<std::mutex> lock(mutex_);
    capacity_ = n == 0 ? 1 : n;
    evict_locked();
}

std::string Store::put(ParseResult& result) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++counter_;

    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        now.time_since_epoch())
                        .count();

    std::ostringstream id;
    id << "sp-" << counter_ << "-" << (ms % 100000);
    result.id = id.str();

    nlohmann::json j = result.to_json(/*include_html=*/true, /*include_text=*/true);
    j["id"] = result.id;
    j["created_at_ms"] = static_cast<long long>(ms);

    by_id_[result.id] = j;
    if (!result.url.empty()) url_to_id_[result.url] = result.id;
    order_.push_back(result.id);
    latest_id_ = result.id;

    evict_locked();
    return result.id;
}

nlohmann::json Store::get(const std::string& key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = by_id_.find(key);
    if (it == by_id_.end()) {
        auto uit = url_to_id_.find(key);
        if (uit != url_to_id_.end()) it = by_id_.find(uit->second);
    }
    if (it == by_id_.end()) return nlohmann::json();
    return it->second;
}

nlohmann::json Store::list(int limit) const {
    std::lock_guard<std::mutex> lock(mutex_);
    nlohmann::json arr = nlohmann::json::array();
    if (limit <= 0) return arr;
    for (auto it = order_.rbegin(); it != order_.rend(); ++it) {
        auto found = by_id_.find(*it);
        if (found == by_id_.end()) continue;
        const nlohmann::json& full = found->second;
        nlohmann::json s = nlohmann::json::object();
        for (const char* k : {"id", "url", "final_url", "title", "description",
                              "lang", "created_at_ms", "used_headless",
                              "text_length", "console_count"}) {
            if (full.contains(k)) s[k] = full[k];
        }
        arr.push_back(std::move(s));
        if (static_cast<int>(arr.size()) >= limit) break;
    }
    return arr;
}

nlohmann::json Store::latest() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (latest_id_.empty()) return nlohmann::json();
    auto it = by_id_.find(latest_id_);
    if (it == by_id_.end()) return nlohmann::json();
    return it->second;
}

bool Store::remove(const std::string& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string id = key;
    auto it = by_id_.find(id);
    if (it == by_id_.end()) {
        auto uit = url_to_id_.find(key);
        if (uit == url_to_id_.end()) return false;
        id = uit->second;
        it = by_id_.find(id);
        if (it == by_id_.end()) return false;
    }
    const std::string url = it->second.value("url", "");
    by_id_.erase(it);
    if (!url.empty()) {
        auto uit = url_to_id_.find(url);
        if (uit != url_to_id_.end() && uit->second == id) url_to_id_.erase(uit);
    }
    order_.erase(std::remove(order_.begin(), order_.end(), id), order_.end());
    if (latest_id_ == id) latest_id_ = order_.empty() ? "" : order_.back();
    return true;
}

void Store::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    by_id_.clear();
    url_to_id_.clear();
    order_.clear();
    latest_id_.clear();
}

std::size_t Store::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return by_id_.size();
}

void Store::evict_locked() {
    while (order_.size() > capacity_) {
        const std::string old = order_.front();
        order_.erase(order_.begin());
        auto it = by_id_.find(old);
        if (it != by_id_.end()) {
            const std::string url = it->second.value("url", "");
            by_id_.erase(it);
            if (!url.empty()) {
                auto uit = url_to_id_.find(url);
                if (uit != url_to_id_.end() && uit->second == old) url_to_id_.erase(uit);
            }
        }
        if (latest_id_ == old) latest_id_ = order_.empty() ? "" : order_.back();
    }
}

} // namespace site_parser

#include "../include/core/model_usage.h"

#include <algorithm>
#include <ctime>
#include <map>
#include <utility>

namespace llama_gui {
namespace core {

ModelUsageLedger& ModelUsageLedger::instance() {
    static ModelUsageLedger ledger;
    return ledger;
}

void ModelUsageLedger::record(ModelUsageRecord record) {
    if (record.timestamp == 0) {
        record.timestamp = static_cast<long long>(std::time(nullptr));
    }
    std::lock_guard<std::mutex> lk(mutex_);
    records_.push_back(std::move(record));
}

std::vector<ModelUsageRecord> ModelUsageLedger::snapshot() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return records_;
}

std::vector<ModelUsageSummary> ModelUsageLedger::summary_by_model() const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::map<std::pair<std::string, std::string>, ModelUsageSummary> grouped;
    for (const auto& r : records_) {
        auto& s = grouped[{r.provider, r.model}];
        s.provider = r.provider;
        s.model = r.model;
        ++s.calls;
        s.prompt_tokens += r.prompt_tokens;
        s.completion_tokens += r.completion_tokens;
        s.seconds += r.seconds;
        s.cost_usd += r.cost_usd;
        s.any_estimated = s.any_estimated || r.estimated;
        s.any_unknown_price = s.any_unknown_price || !r.price_known;
    }

    std::vector<ModelUsageSummary> out;
    out.reserve(grouped.size());
    for (auto& [key, summary] : grouped) {
        (void)key;
        out.push_back(std::move(summary));
    }
    std::sort(out.begin(), out.end(),
              [](const ModelUsageSummary& a, const ModelUsageSummary& b) {
                  if (a.cost_usd != b.cost_usd) return a.cost_usd > b.cost_usd;
                  if (a.model != b.model) return a.model < b.model;
                  return a.provider < b.provider;
              });
    return out;
}

double ModelUsageLedger::session_cost_usd() const {
    std::lock_guard<std::mutex> lk(mutex_);
    double total = 0.0;
    for (const auto& r : records_) total += r.cost_usd;
    return total;
}

long long ModelUsageLedger::prompt_tokens() const {
    std::lock_guard<std::mutex> lk(mutex_);
    long long total = 0;
    for (const auto& r : records_) total += r.prompt_tokens;
    return total;
}

long long ModelUsageLedger::completion_tokens() const {
    std::lock_guard<std::mutex> lk(mutex_);
    long long total = 0;
    for (const auto& r : records_) total += r.completion_tokens;
    return total;
}

void ModelUsageLedger::clear() {
    std::lock_guard<std::mutex> lk(mutex_);
    records_.clear();
}

} // namespace core
} // namespace llama_gui

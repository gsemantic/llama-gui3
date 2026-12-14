#include "../include/core/image_usage.h"

namespace llama_gui {
namespace core {

ImageUsageLedger& ImageUsageLedger::instance() {
    static ImageUsageLedger ledger;
    return ledger;
}

void ImageUsageLedger::record(const ImageUsageRecord& record) {
    std::lock_guard<std::mutex> lk(mutex_);
    records_.push_back(record);
}

std::vector<ImageUsageRecord> ImageUsageLedger::snapshot() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return records_;
}

double ImageUsageLedger::session_cost_usd() const {
    std::lock_guard<std::mutex> lk(mutex_);
    double total = 0.0;
    for (const auto& r : records_) total += r.total_cost;
    return total;
}

int ImageUsageLedger::images_generated() const {
    std::lock_guard<std::mutex> lk(mutex_);
    int total = 0;
    for (const auto& r : records_) total += r.count;
    return total;
}

int ImageUsageLedger::unknown_price_calls() const {
    std::lock_guard<std::mutex> lk(mutex_);
    int total = 0;
    for (const auto& r : records_) {
        if (!r.price_known) ++total;
    }
    return total;
}

void ImageUsageLedger::clear() {
    std::lock_guard<std::mutex> lk(mutex_);
    records_.clear();
}

} // namespace core
} // namespace llama_gui

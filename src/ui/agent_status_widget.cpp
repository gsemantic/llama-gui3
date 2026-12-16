/**
 * @file agent_status_widget.cpp
 * @brief Реализация виджета статуса агентов
 */

#include "ui/agent_status_widget.h"

namespace llama_gui {
namespace ui {

// ============================================================================
// AgentStatusWidget implementation
// ============================================================================

AgentStatusWidget::AgentStatusWidget() = default;

AgentStatusWidget::~AgentStatusWidget() = default;

void AgentStatusWidget::initialize(agents::AgentRegistry* registry) {
    registry_ = registry;
    update();
}

void AgentStatusWidget::update() {
    if (!registry_) {
        return;
    }
    
    auto agent_list = registry_->list_agents();
    total_count_ = static_cast<int>(agent_list.size());
    active_count_ = 0;
    
    for (const auto& info : agent_list) {
        if (registry_->is_agent_enabled(info.name)) {
            auto* agent = registry_->get_agent(info.name);
            if (agent && agent->is_ready()) {
                active_count_++;
            }
        }
    }
}

void AgentStatusWidget::set_active_agent(const std::string& name) {
    active_agent_ = name;
}

void AgentStatusWidget::clear_active_agent() {
    active_agent_.clear();
}

int AgentStatusWidget::get_active_count() const {
    return active_count_;
}

int AgentStatusWidget::get_total_count() const {
    return total_count_;
}
} // namespace ui
} // namespace llama_gui

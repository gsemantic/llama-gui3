#include "../include/ui/chat_interface.h"
#include "../include/ui/chat_image_message.h"
#include "../include/core/state_manager.h"
#include "../include/core/logger.h"
#include "../include/core/model_catalog.h"
#include "imgui.h"
#include <iostream>
#include <mutex>
#include <chrono>

namespace llama_gui {
namespace ui {

void ChatInterface::start_streaming() {
    std::lock_guard<std::mutex> lock(streaming_mutex_);

    // Reset streaming state
    streaming_active_ = true;
    generation_stopped_ = false;
    current_stream_content_ = "";

    // Reset performance metrics for new streaming session
    current_metrics_.response_time_seconds = 0.0;
    current_metrics_.tokens_generated = 0;
    current_metrics_.tokens_per_second = 0.0;
    current_metrics_.is_measuring = false;

    LOG_DEBUG("Streaming started - UI ready to display progressive responses");
}

void ChatInterface::stop_streaming() {
    // Сначала останавливаем HTTP запросы (без блокировки streaming_mutex_)
    // Это предотвращает deadlock с callback'ом
    llama_interface_.stop_streaming_requests();

    // Останавливаем облачную генерацию (OpenRouter), если она активна
    if (active_cloud_client_) {
        active_cloud_client_->abort_stream();
    }

    // Теперь обновляем состояние UI
    std::lock_guard<std::mutex> lock(streaming_mutex_);

    // Check if streaming was actually active
    if (!streaming_active_) {
        return; // Nothing to stop
    }

    streaming_active_ = false;
    generation_stopped_ = true;

    // Store the partial content before clearing
    std::string final_content = current_stream_content_;

    // Clear the current stream content
    current_stream_content_ = "";

    // If we have a partial response, add it as a message
    if (!final_content.empty()) {
        // Get active conversation
        std::vector<llama_gui::core::Conversation*> all_conversations = state_manager_.get_all_conversations();
        llama_gui::core::Conversation* active_conv = nullptr;
        for (llama_gui::core::Conversation* conv : all_conversations) {
            if (conv->is_active) {
                active_conv = conv;
                break;
            }
        }

        if (active_conv) {
            // Add the partial response as an assistant message
            std::string final_msg = final_content + "\n\n[Generation stopped by user]";
            pending_responses_.push_back({final_msg, active_conv->id});

            LOG_DEBUG("Added stopped assistant message to conversation " + active_conv->id);
        }
    }

    LOG_DEBUG("Streaming stopped by user");
}

void ChatInterface::process_pending_responses() {
    // Process any pending responses from async operations
    std::lock_guard<std::mutex> lock(pending_responses_mutex_);

    if (pending_responses_.empty()) {
        return;
    }

    // Stop streaming state BEFORE adding messages to avoid duplication
    {
        std::lock_guard<std::mutex> stream_lock(streaming_mutex_);
        streaming_active_ = false;
        current_stream_content_ = "";
    }

    // Process all pending responses
    for (auto& pending_response : pending_responses_) {
        const auto& content = pending_response.content;
        std::string conv_id = pending_response.conversation_id;

        // Если conversation_id пуст (событие от агента), используем активную
        if (conv_id.empty()) {
            if (auto* active = state_manager_.get_active_conversation()) {
                conv_id = active->id;
            }
        }

        if (conv_id.empty()) {
            std::cerr << "[Chat] событие агента отброшено: нет активной "
                         "беседы" << std::endl;
            continue;
        }

        /* Картинка от агента: не текст, а отдельная реплика-артефакт.
         * Хранится обычным Message с ролью agent-image, поэтому переживает
         * сохранение диалога без правки формата истории. */
        if (!pending_response.image_path.empty()) {
            llama_gui::core::Message image_msg(
                "agent-image",
                chat_image_message::encode(pending_response.image_path,
                                           pending_response.image_caption));
            state_manager_.add_message(conv_id, image_msg);
            invalidate_cache_for_conversation(conv_id);
            if (auto_scroll_) scroll_to_bottom();
            continue;
        }

        if (!content.empty()) {
            /* Плагин помечает событие управляющим байтом в начале
             * (Engine::push_event): \x01 — прогресс/рассуждение,
             * \x02 — вывод инструмента, \x03 — ошибка. Хост снимает
             * метку и выбирает роль, чтобы в чате прогресс, инструменты
             * и итоговый ответ не выглядели одинаково. */
            std::string text = content;
            std::string role = "assistant";
            if (text[0] == '\x01') {
                role = "agent-status";
                text.erase(0, 1);
            } else if (text[0] == '\x02') {
                role = "agent-tool";
                text.erase(0, 1);
            } else if (text[0] == '\x03') {
                role = "agent-error";
                text.erase(0, 1);
            } else if (text[0] == '\x04') {
                role = "agent-reasoning";
                text.erase(0, 1);
            }
            if (text.empty()) continue;
            // Add assistant response
            llama_gui::core::Message assistant_msg(role, text);
            state_manager_.add_message(conv_id, assistant_msg);

            // Invalidate cache for this conversation since we added a new message
            invalidate_cache_for_conversation(conv_id);

            // Force scroll to bottom to show the new message (like web chat)
            if (auto_scroll_) {
                scroll_to_bottom();
            }

            LOG_DEBUG("Added assistant message to conversation " + conv_id);
        } else {
            // Error response
            llama_gui::core::Message error_msg("assistant", "Error: No response from model");
            state_manager_.add_message(conv_id, error_msg);

            // Invalidate cache for this conversation since we added a new message
            invalidate_cache_for_conversation(conv_id);

            // Force scroll to bottom to show the error message
            if (auto_scroll_) {
                scroll_to_bottom();
            }

            LOG_ERROR("Added error message to conversation " + conv_id);
        }
    }

    // Clear processed responses
    pending_responses_.clear();
}

void ChatInterface::update_performance_metrics(const std::string& content, bool is_final) {
    // Start measuring on first chunk
    if (!current_metrics_.is_measuring) {
        current_metrics_.start_time = std::chrono::steady_clock::now();
        current_metrics_.is_measuring = true;

        // Initialize context metrics
        // Для облачного провайдера показываем контекстное окно выбранной модели,
        // а не локальный n_ctx llama-server (0 = окно неизвестно).
        const auto& cp = settings_.cloud_provider();
        const bool cloud_mode = cp.enabled && !cp.model_id.empty();
        int total_context = cloud_mode ? cp.context_length
                                       : settings_.chat().n_ctx;
        if (cloud_mode) {
            /* Профиль провайдера (cp.context_length) — окно выбранной
             * модели из его /models. Когда провайдер его не прислал, окно
             * подставляется из каталога, но только если endpoint совпал:
             * совпадение по одному имени у десятка провайдеров уже давало
             * чужое окно (131072 вместо 200000). Порядок тот же, что у
             * host_model_current, — иначе плагин и метрики показывали бы
             * разные числа для одной модели. */
            auto& catalog = llama_gui::core::ModelCatalog::instance();
            catalog.ensure_loaded();
            const llama_gui::core::CatalogModelInfo info =
                catalog.lookup(cp.endpoint_url, cp.model_id);
            total_context = llama_gui::core::resolve_context_window(
                info, cp.context_length, 0);
        }
        current_metrics_.total_context = total_context;
        
        // Calculate context used by conversation history
        int history_tokens = 0;
        std::vector<llama_gui::core::Conversation*> all_conversations = state_manager_.get_all_conversations();
        for (llama_gui::core::Conversation* conv : all_conversations) {
            if (conv->is_active) {
                // Count tokens in all messages except the last one (current user message)
                for (size_t i = 0; i < conv->messages.size(); ++i) {
                    const auto& msg = conv->messages[i];
                    /* agent-image модели не отправляется (см. сборку
                     * истории) — значит и в занятый контекст не входит. */
                    if (msg.role == "agent-image") continue;
                    // Estimate tokens: ~3.5 chars per token for mixed languages
                    history_tokens += std::max(1, static_cast<int>(msg.content.length() / 3.5));
                }
                break;
            }
        }
        current_metrics_.context_used = history_tokens;
        current_metrics_.remaining_context = std::max(0, 
            current_metrics_.total_context - current_metrics_.context_used);
    }

    if (is_final) {
        // Finalize metrics
        current_metrics_.end_time = std::chrono::steady_clock::now();
        auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(
            current_metrics_.end_time - current_metrics_.start_time);
        current_metrics_.response_time_seconds = duration.count() / 1000.0;

        // Estimate tokens using more accurate formula
        // For mixed languages (Russian + English + code): ~3-4 chars per token
        // Use 3.5 as average for better accuracy
        if (!content.empty()) {
            current_metrics_.tokens_generated = std::max(1, static_cast<int>(content.length() / 3.5));
        } else {
            current_metrics_.tokens_generated = 0;
        }

        // Update total context used (history + generated)
        current_metrics_.context_used += current_metrics_.tokens_generated;
        current_metrics_.remaining_context = std::max(0,
            current_metrics_.total_context - current_metrics_.context_used);

        current_metrics_.tokens_per_second = current_metrics_.response_time_seconds > 0 ?
            current_metrics_.tokens_generated / current_metrics_.response_time_seconds : 0.0;

        current_metrics_.is_measuring = false;

        LOG_INFO("Performance: " + std::to_string(current_metrics_.tokens_generated) + " tokens in " +
                  std::to_string(current_metrics_.response_time_seconds) + "s (" +
                  std::to_string(current_metrics_.tokens_per_second) + " tok/s)");

        // Записать статистику производительности модели
        std::string model_path = settings_.model_loading().model_path;
        if (!model_path.empty()) {
            settings_.model_performance().record_generation(
                model_path,
                current_metrics_.tokens_per_second,
                current_metrics_.response_time_seconds * 1000.0,  // конвертируем в мс
                current_metrics_.tokens_generated,
                current_metrics_.context_used,
                current_metrics_.total_context
            );
        }

        // Note: streaming_active_ will be reset in process_pending_responses()
        // to avoid race conditions
    } else {
        // Update real-time metrics for each chunk
        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - current_metrics_.start_time);
        double elapsed_seconds = elapsed.count() / 1000.0;

        // Estimate current tokens using same formula (3.5 chars/token)
        if (!content.empty()) {
            current_metrics_.tokens_generated = std::max(1, static_cast<int>(content.length() / 3.5));
        }

        // Update remaining context (history + current generation)
        int total_used = current_metrics_.context_used + current_metrics_.tokens_generated;
        current_metrics_.remaining_context = std::max(0,
            current_metrics_.total_context - total_used);

        // Update real-time tokens per second
        current_metrics_.tokens_per_second = elapsed_seconds > 0 ?
            current_metrics_.tokens_generated / elapsed_seconds : 0.0;
    }
}

void ChatInterface::reset_performance_metrics() {
    current_metrics_.response_time_seconds = 0.0;
    current_metrics_.tokens_generated = 0;
    current_metrics_.tokens_per_second = 0.0;
    current_metrics_.remaining_context = 0;
    current_metrics_.total_context = 0;
    current_metrics_.context_used = 0;
    current_metrics_.is_measuring = false;
}

void ChatInterface::update_performance_metrics_from_agent(int prompt_tokens, int completion_tokens, double elapsed_seconds) {
    try {
    current_metrics_.is_measuring = false;
    current_metrics_.response_time_seconds = elapsed_seconds > 0 ? elapsed_seconds : current_metrics_.response_time_seconds;
    if (completion_tokens > 0) {
        current_metrics_.tokens_generated = completion_tokens;
    }
    if (elapsed_seconds > 0 && completion_tokens > 0) {
        current_metrics_.tokens_per_second = completion_tokens / elapsed_seconds;
    }

    // Контекстное окно — как в Normal-режиме (облачная модель или локальный n_ctx).
    const auto& cp = settings_.cloud_provider();
    const bool cloud_mode = cp.enabled && !cp.model_id.empty();
    int total_context = cloud_mode ? cp.context_length : settings_.chat().n_ctx;
    if (cloud_mode) {
        auto& catalog = llama_gui::core::ModelCatalog::instance();
        catalog.ensure_loaded();
        const llama_gui::core::CatalogModelInfo info =
            catalog.lookup(cp.endpoint_url, cp.model_id);
        total_context = llama_gui::core::resolve_context_window(
            info, cp.context_length, 0);
    }
    current_metrics_.total_context = total_context;
    if (prompt_tokens > 0) {
        current_metrics_.context_used = prompt_tokens;
    }
    current_metrics_.remaining_context = std::max(0,
        current_metrics_.total_context - current_metrics_.context_used - current_metrics_.tokens_generated);
    } catch (...) {
        current_metrics_.is_measuring = false;
    }
}

} // namespace ui
} // namespace llama_gui

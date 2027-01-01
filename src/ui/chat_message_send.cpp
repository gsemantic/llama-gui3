#include "../include/ui/chat_interface.h"
#include "../include/core/state_manager.h"
#include "../include/core/model_manager.h"
#include "../include/core/logger.h"
#include "../include/core/env_manager.h"
#include "../include/ui/localization_manager.h"
#include "../include/core/openrouter_client.h"
#include "../include/core/model_catalog.h"
#include "imgui.h"
#include <nlohmann/json.hpp>
#include <iostream>
#include <algorithm>

namespace llama_gui {
namespace ui {

bool ChatInterface::submit_message(const std::string& content) {
    if (content.empty()) {
        return false;
    }
    set_input_text(content);
    send_message();
    return true;
}

void ChatInterface::add_user_message(const std::string& content) {
    if (content.empty()) return;

    llama_gui::core::Conversation* active_conv = state_manager_.get_active_conversation();

    if (!active_conv) {
        std::string title = "New Chat";
        std::string agent = get_active_agent_mode_name();
        if (!agent.empty()) title = agent;
        std::string new_conv_id = state_manager_.create_conversation(title);
        active_conv = state_manager_.get_conversation(new_conv_id);
        if (!active_conv) return;
        state_manager_.set_active_conversation(new_conv_id);
        // Помечаем беседу текущим агентом (пусто = Normal)
        active_conv->agent_name = agent;
    }

    llama_gui::core::Message user_msg("user", content);
    state_manager_.add_message(active_conv->id, user_msg);

    if (active_conv->messages.size() == 1 &&
        (active_conv->title == "New Chat" || active_conv->title.empty())) {
        active_conv->title = generate_conversation_title(content);
    }

    invalidate_cache_for_conversation(active_conv->id);
}

void ChatInterface::add_assistant_message(const std::string& content) {
    if (content.empty()) return;

    llama_gui::core::Conversation* active_conv = state_manager_.get_active_conversation();

    if (!active_conv) {
        std::string title = "New Chat";
        std::string agent = get_active_agent_mode_name();
        if (!agent.empty()) title = agent;
        std::string new_conv_id = state_manager_.create_conversation(title);
        active_conv = state_manager_.get_conversation(new_conv_id);
        if (!active_conv) return;
        state_manager_.set_active_conversation(new_conv_id);
        // Помечаем беседу текущим агентом (пусто = Normal)
        active_conv->agent_name = agent;
    }

    llama_gui::core::Message assistant_msg("assistant", content);
    state_manager_.add_message(active_conv->id, assistant_msg);
    invalidate_cache_for_conversation(active_conv->id);
}

bool ChatInterface::inject_history(const std::string& history_json) {
    if (history_json.empty()) return false;

    nlohmann::json msgs;
    try {
        msgs = nlohmann::json::parse(history_json);
    } catch (...) {
        return false;
    }
    if (!msgs.is_array()) return false;

    // Пустой массив — явная просьба очистить экран чата (например, при
    // «Новая сессия» в tim_coder). Раньше такой вызов молча игнорировался,
    // и старые сообщения оставались на экране, хотя сессия уже очищена.
    if (msgs.empty()) {
        llama_gui::core::Conversation* active_conv =
            state_manager_.get_active_conversation();
        if (!active_conv) return true;
        active_conv->messages.clear();
        invalidate_cache_for_conversation(active_conv->id);
        scroll_to_bottom();
        return true;
    }

    // Убеждаемся, что активная беседа существует
    llama_gui::core::Conversation* active_conv = state_manager_.get_active_conversation();
    if (!active_conv) {
        std::string new_conv_id = state_manager_.create_conversation("Tim Coder");
        active_conv = state_manager_.get_conversation(new_conv_id);
        if (!active_conv) return false;
        state_manager_.set_active_conversation(new_conv_id);
    }

    // Помечаем беседу именем агента, которому она принадлежит.
    // Если agent_name уже установлен — сохраняем его (возможно, переключились
    // между агентами). Если пуст — устанавливаем из текущего режима или заголовка.
    if (active_conv->agent_name.empty()) {
        std::string agent_name = get_active_agent_mode_name();
        if (!agent_name.empty()) {
            active_conv->agent_name = agent_name;
        } else {
            // Если режим Normal, используем заголовок беседы как имя агента.
            active_conv->agent_name = active_conv->title;
        }
    }

    // Очищаем старые сообщения и заменяем новыми
    active_conv->messages.clear();

    for (const auto& item : msgs) {
        if (!item.is_object()) continue;
        auto role_it = item.find("role");
        auto content_it = item.find("content");
        if (role_it == item.end() || content_it == item.end()) continue;

        std::string role = role_it->get<std::string>();
        std::string content = content_it->get<std::string>();

        if (content.empty()) continue;
        if (role == "system") continue;  // системные — внутренние

        // Маппинг ролей: "tool" → "assistant" для хоста
        std::string host_role = (role == "user") ? "user" : "assistant";

        llama_gui::core::Message msg(host_role, content);
        active_conv->messages.push_back(std::move(msg));
    }

    invalidate_cache_for_conversation(active_conv->id);

    // Прокручиваем к последнему сообщению
    scroll_to_bottom();

    return true;
}

void ChatInterface::enqueue_pending_response(const std::string& content) {
    if (content.empty()) return;
    std::lock_guard<std::mutex> lk(pending_responses_mutex_);
    pending_responses_.push_back({content, ""});  // пустой conv_id → активная конверсация
}

void ChatInterface::enqueue_pending_image(const std::string& path,
                                          const std::string& caption) {
    if (path.empty()) return;
    std::lock_guard<std::mutex> lk(pending_responses_mutex_);
    PendingResponse pending;
    pending.image_path = path;
    pending.image_caption = caption;
    /* Пустой conv_id → активная конверсация, как у текстового события. */
    pending_responses_.push_back(std::move(pending));
}

void ChatInterface::send_message() {
    std::cerr << "[Chat] send_message: agent_mode=" << active_agent_mode_index_
              << " cloud=" << (settings_.cloud_provider().enabled ? "on" : "off")
              << " model=" << settings_.cloud_provider().model_id << std::endl;
    // Проверка: если активен режим агента плагина — перенаправляем
    // (ДО проверки облачного провайдера, т.к. агент сам вызывает llm_complete_ex,
    //  который автоматически делает cloud fallback через host_llm_complete_local_or_cloud)
    if (active_agent_mode_index_ >= 0) {
        std::cerr << "[Chat] -> agent mode path" << std::endl;
        std::string msg(input_buffer_);
        clear_input();
        send_message_to_agent(msg);
        return;
    }

    // Проверка: если включен облачный провайдер - используем его
    if (settings_.cloud_provider().enabled && !settings_.cloud_provider().model_id.empty()) {
        std::cerr << "[Chat] -> cloud provider path" << std::endl;
        send_message_via_openrouter();
        return;
    }

    // OPTIMIZATION: Work directly with input_buffer_ to avoid unnecessary copies
    // Clean in-place by modifying input_buffer_ directly
    std::string cleaned_content;
    cleaned_content.reserve(strlen(input_buffer_)); // Pre-allocate memory

    for (size_t i = 0; i < strlen(input_buffer_); i++) {
        char c = input_buffer_[i];
        unsigned char uc = static_cast<unsigned char>(c);

        // Разрешаем все печатные символы, включая UTF-8
        if (uc >= 32 || uc == '\n' || uc == '\r' || uc == '\t') {
            cleaned_content += c;
        }
        // Пропускаем нулевые символы и другие проблемные
    }

    // OPTIMIZATION: Use swap instead of assignment to avoid copy
    std::string message_content;
    message_content.swap(cleaned_content);

    // Additional safety check: ensure no control characters remain at the beginning
    size_t start_pos = 0;
    while (start_pos < message_content.length()) {
        unsigned char first_char = static_cast<unsigned char>(message_content[start_pos]);
        if (first_char < 32 || first_char == 127) {
            start_pos++;
        } else {
            break;
        }
    }
    if (start_pos > 0) {
        message_content = message_content.substr(start_pos);
    }

    // Final validation: if message is empty after cleaning, return early
    if (message_content.empty()) {
        std::cerr << "WARNING: Message content is empty after cleaning" << std::endl;
        return;
    }

    // Fix UTF-8 encoding issues
    try {
        bool needs_conversion = false;
        for (char c : message_content) {
            if (static_cast<unsigned char>(c) > 127) {
                needs_conversion = true;
                break;
            }
        }

        if (needs_conversion) {
            std::string validated = validate_and_fix_utf8(message_content);

            if (validated.empty() || validated.find_first_not_of(' ') == std::string::npos) {
                // Try to detect and convert from Windows-1251 (common for Cyrillic)
                std::string temp_content;
                temp_content.reserve(strlen(input_buffer_));

                for (char c : input_buffer_) {
                    unsigned char uc = static_cast<unsigned char>(c);
                    if (uc >= 0xC0 && uc <= 0xFF) {
                        static const unsigned char win1251_to_utf8[][2] = {
                            {0xD0, 0x90}, {0xD0, 0x91}, {0xD0, 0x92}, {0xD0, 0x93}, {0xD0, 0x94}, {0xD0, 0x95}, {0xD0, 0x96}, {0xD0, 0x97},
                            {0xD0, 0x98}, {0xD0, 0x99}, {0xD0, 0x9A}, {0xD0, 0x9B}, {0xD0, 0x9C}, {0xD0, 0x9D}, {0xD0, 0x9E}, {0xD0, 0x9F},
                            {0xD0, 0xA0}, {0xD0, 0xA1}, {0xD0, 0xA2}, {0xD0, 0xA3}, {0xD0, 0xA4}, {0xD0, 0xA5}, {0xD0, 0xA6}, {0xD0, 0xA7},
                            {0xD0, 0xA8}, {0xD0, 0xA9}, {0xD0, 0xAA}, {0xD0, 0xAB}, {0xD0, 0xAC}, {0xD0, 0xAD}, {0xD0, 0xAE}, {0xD0, 0xAF},
                            {0xD0, 0xB0}, {0xD0, 0xB1}, {0xD0, 0xB2}, {0xD0, 0xB3}, {0xD0, 0xB4}, {0xD0, 0xB5}, {0xD0, 0xB6}, {0xD0, 0xB7},
                            {0xD0, 0xB8}, {0xD0, 0xB9}, {0xD0, 0xBA}, {0xD0, 0xBB}, {0xD0, 0xBC}, {0xD0, 0xBD}, {0xD0, 0xBE}, {0xD0, 0xBF},
                            {0xD1, 0x80}, {0xD1, 0x81}, {0xD1, 0x82}, {0xD1, 0x83}, {0xD1, 0x84}, {0xD1, 0x85}, {0xD1, 0x86}, {0xD1, 0x87},
                            {0xD1, 0x88}, {0xD1, 0x89}, {0xD1, 0x8A}, {0xD1, 0x8B}, {0xD1, 0x8C}, {0xD1, 0x8D}, {0xD1, 0x8E}, {0xD1, 0x8F}
                        };

                        if (uc >= 0xC0 && uc <= 0xFF) {
                            size_t idx = uc - 0xC0;
                            if (idx < sizeof(win1251_to_utf8)/sizeof(win1251_to_utf8[0])) {
                                temp_content += static_cast<char>(win1251_to_utf8[idx][0]);
                                temp_content += static_cast<char>(win1251_to_utf8[idx][1]);
                            } else {
                                temp_content += '?';
                            }
                        } else {
                            temp_content += c;
                        }
                    } else {
                        temp_content += c;
                    }
                }
                message_content.swap(temp_content);
            } else {
                message_content.swap(validated);
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "UTF-8 conversion error: " << e.what() << std::endl;
    }

    // Efficient trim
    size_t start = message_content.find_first_not_of(" \n\r\t");
    size_t end = message_content.find_last_not_of(" \n\r\t");

    if (start == std::string::npos) {
        return;
    }

    if (start > 0 || end < message_content.length() - 1) {
        message_content = message_content.substr(start, end - start + 1);
    }

    if (message_content.empty()) {
        return;
    }

    // Перехват команд агентов (например, /agent web_render_agent render url=...).
    // Если обработчик задан и команда обработана агентом — не отправляем в LLM.
    if (agent_command_handler_ && !message_content.empty() &&
            message_content.front() == '/') {
        if (agent_command_handler_(message_content)) {
            input_buffer_[0] = '\0';
            return;
        }
    }

    // ПРОВЕРКА: Загружена ли модель?
    if (!server_ready_) {
        std::cout << "MainWindow: Модель не загружена, показываем диалог загрузки" << std::endl;

        if (model_load_request_callback_) {
            model_load_request_callback_(message_content);
        } else {
            std::cerr << "Ошибка: Модель не загружена. Пожалуйста, выберите модель в настройках." << std::endl;
        }
        return;
    }

    // ПРОВЕРКА: Идет ли загрузка модели?
    if (is_model_loading()) {
        std::cout << "MainWindow: Модель загружается, ждем завершения..." << std::endl;
        pending_query_for_loading_ = message_content;
        return;
    }

    // Get active conversation or create new one
    std::vector<llama_gui::core::Conversation*> all_conversations = state_manager_.get_all_conversations();
    llama_gui::core::Conversation* active_conv = nullptr;

    for (llama_gui::core::Conversation* conv : all_conversations) {
        if (conv->is_active) {
            active_conv = conv;
            break;
        }
    }

    if (!active_conv) {
        std::string new_conv_id = state_manager_.create_conversation("New Chat");
        active_conv = state_manager_.get_conversation(new_conv_id);
        if (!active_conv) {
            std::cerr << "Failed to create new conversation after retry" << std::endl;
            return;
        }
        state_manager_.set_active_conversation(new_conv_id);
    }

    // Проверка чередования ролей: если последнее сообщение от assistant с ошибкой, удаляем его
    if (!active_conv->messages.empty()) {
        const auto& last_msg = active_conv->messages.back();
        if (last_msg.role == "assistant" && 
            (last_msg.content.find("Error:") == 0 || last_msg.content.find("[Generation stopped") != std::string::npos)) {
            // Удаляем сообщение об ошибке или прерывании
            active_conv->messages.pop_back();
            invalidate_cache_for_conversation(active_conv->id);
        }
    }

    // Проверка: если последнее сообщение от user, добавляем assistant ответ-заглушку
    if (!active_conv->messages.empty() && active_conv->messages.back().role == "user") {
        // Последнее сообщение от пользователя, но нет ответа от ассистента
        // Это может произойти после ошибки сервера — добавим пустой ответ
        llama_gui::core::Message placeholder_msg("assistant", "[No response generated]");
        state_manager_.add_message(active_conv->id, placeholder_msg);
        invalidate_cache_for_conversation(active_conv->id);
    }

    // Проверка кэш-истории
    bool use_cache = (settings_.rag().rag_mode == llama_gui::core::RagMode::CacheOnly ||
                      settings_.rag().rag_mode == llama_gui::core::RagMode::Both) &&
                     settings_.rag().enable_caching;

    if (use_cache && rag_enabled_ && rag_manager_ && settings_.rag().enable_rag) {
        std::string cached_response = rag_manager_->find_cached_response(message_content);

        if (!cached_response.empty()) {
            llama_gui::core::Message user_msg("user", message_content);
            state_manager_.add_message(active_conv->id, user_msg);

            llama_gui::core::Message assistant_msg("assistant", cached_response);
            state_manager_.add_message(active_conv->id, assistant_msg);

            if (active_conv->messages.size() == 2 &&
                (active_conv->title == "New Chat" || active_conv->title.empty())) {
                std::string title = generate_conversation_title(message_content);
                active_conv->title = title;
            }

            cache_current_interaction(message_content, cached_response);
            invalidate_cache_for_conversation(active_conv->id);
            clear_input();
            
            // Статистика: RAG cache hit
            cache_stats_.total_requests++;
            cache_stats_.rag_cache_hits++;
            cache_stats_.total_tokens_saved += static_cast<int>(cached_response.length() / 4);
            
            return;
        }
    }
    
    // Prompt Caching - проверка идентичных запросов
    {
        std::string cached_response;
        if (check_prompt_cache(message_content, cached_response)) {
            // Найдено в prompt cache!
            llama_gui::core::Message user_msg("user", message_content);
            state_manager_.add_message(active_conv->id, user_msg);

            llama_gui::core::Message assistant_msg("assistant", cached_response);
            state_manager_.add_message(active_conv->id, assistant_msg);

            if (active_conv->messages.size() == 2 &&
                (active_conv->title == "New Chat" || active_conv->title.empty())) {
                std::string title = generate_conversation_title(message_content);
                active_conv->title = title;
            }

            invalidate_cache_for_conversation(active_conv->id);
            clear_input();
            
            // Статистика уже обновлена в check_prompt_cache, но нужно добавить saved tokens
            cache_stats_.total_tokens_saved += static_cast<int>(cached_response.length() / 4);
            
            return;
        }
    }

    // === SHOW USER MESSAGE IMMEDIATELY (before slow RAG processing) ===
    // This prevents UI freeze - user sees their message right away
    {
        llama_gui::core::Message user_msg("user", message_content);
        state_manager_.add_message(active_conv->id, user_msg);

        // Rename conversation if first message
        if (active_conv->messages.size() == 1 &&
            (active_conv->title == "New Chat" || active_conv->title.empty())) {
            std::string title = generate_conversation_title(message_content);
            active_conv->title = title;
        }

        invalidate_cache_for_conversation(active_conv->id);
        clear_input();
    }
    // =================================================================

    // === BACKGROUND THREAD: RAG + Streaming (non-blocking) ===
    // All heavy work runs in a background thread so the UI stays responsive
    {
        // Capture everything needed by value before spawning the thread
        std::string msg_copy = message_content;
        std::string conv_id = active_conv->id;
        bool rag_enabled = rag_enabled_ && rag_manager_ && settings_.rag().enable_rag;
        bool use_documents = (settings_.rag().rag_mode == llama_gui::core::RagMode::DocumentsOnly ||
                              settings_.rag().rag_mode == llama_gui::core::RagMode::Both);
        bool has_attachments = !attachments_.empty() && !attachment_contents_.empty();
        std::string attachments_ctx;
        if (has_attachments) {
            attachments_ctx = build_attachments_context();
        }
        /* Изображения снимаются КОПИЕЙ до запуска потока, как и текст
         * вложений: поток живёт дольше вызова, и читать из this после
         * clear_input() значило бы взять уже опустошённый список.
         *
         * Копия — это N байт на картинку, и она нужна: без неё в поток
         * ушёл бы указатель на вектор, который владелец окна меняет на
         * следующем же кадре. */
        const std::vector<llama_gui::core::ImagePart> images_ctx =
            get_attachment_images();
        // Copy settings that the background thread needs
        auto* settings_ptr = &settings_;
        auto* rag_mgr = rag_manager_;
        auto* compressor = &context_compressor_;
        auto* monitor = &context_monitor_;
        auto* llama = &llama_interface_;
        auto* state = &state_manager_;
        auto* self = this;

        std::thread([self, msg_copy, conv_id, rag_enabled, use_cache, use_documents, has_attachments, attachments_ctx,
                     images_ctx, settings_ptr, rag_mgr, compressor, monitor, llama, state]() mutable {
            try {
                // --- RAG processing (SLOW - runs in background) ---
                std::string final_content = msg_copy;
                bool has_rag_context = false;
                bool deep_analysis_done = false;

                if (use_documents && rag_enabled && rag_mgr) {
                    self->processing_rag_document_ = true;
                    std::string rag_prompt = self->process_with_rag(msg_copy, use_cache);

                    // Check if deep analysis returned a final answer (not a RAG prompt)
                    // Deep analysis results don't start with "=== КОНТЕКСТ ==="
                    if (rag_prompt != msg_copy &&
                        rag_prompt.find("=== КОНТЕКСТ ===") == std::string::npos) {
                        // Deep analysis already produced the answer - return directly
                        self->processing_rag_document_ = false;
                        self->pending_responses_.push_back({rag_prompt, conv_id});
                        return;  // Skip streaming - we already have the answer
                    } else if (rag_prompt != msg_copy) {
                        final_content = rag_prompt;
                        has_rag_context = true;
                    } else {
                        self->processing_rag_document_ = false;
                    }
                }

                // Attachments
                if (has_attachments && !has_rag_context && !attachments_ctx.empty()) {
                    final_content = msg_copy + attachments_ctx;
                }

                // --- Prepare messages ---
                std::vector<llama_gui::core::ChatMessage> messages;
                messages.reserve(12);

                std::string system_prompt;
                if (has_rag_context) {
                    system_prompt = "Ты - полезный ассистент с доступом к внешним документам. "
                                    "Используй предоставленный контекст для ответа на вопрос. "
                                    "Отвечай кратко и по делу.";
                    messages.push_back(llama_gui::core::ChatMessage(llama_gui::core::MessageRole::System, system_prompt));
                }

                // Get all messages from conversation
                auto all_convs = state->get_all_conversations();
                llama_gui::core::Conversation* active_conv = nullptr;
                for (auto* c : all_convs) {
                    if (c->is_active) { active_conv = c; break; }
                }
                if (!active_conv) return;

                std::vector<llama_gui::core::ChatMessage> all_messages;
                for (const auto& msg : active_conv->messages) {
                    /* Картинка-артефакт в историю модели не идёт: она для
                     * человека, а путь к файлу был бы мусором в контексте. */
                    if (msg.role == "agent-image") continue;
                    if (msg.role == "agent-reasoning") continue;
                    if (msg.content.find("Error:") == std::string::npos) {
                        llama_gui::core::MessageRole role_enum = llama_gui::core::MessageRole::User;
                        if (msg.role == "assistant" || msg.role == "agent-tool")
                            role_enum = llama_gui::core::MessageRole::Assistant;
                        else if (msg.role == "system" || msg.role == "agent-status" ||
                                 msg.role == "agent-error")
                            role_enum = llama_gui::core::MessageRole::System;
                        all_messages.push_back(llama_gui::core::ChatMessage(role_enum, msg.content));
                    }
                }

                for (size_t i = 0; i < all_messages.size(); ++i) {
                    bool is_last = (i == all_messages.size() - 1 &&
                                    all_messages[i].role == llama_gui::core::MessageRole::User);
                    std::string content = all_messages[i].content;
                    if (has_rag_context && is_last) content = final_content;
                    else if (has_attachments && !has_rag_context && is_last) content = final_content;
                    messages.push_back(llama_gui::core::ChatMessage(all_messages[i].role, content));
                    /* Изображения — только ПОСЛЕДНЕЙ реплике пользователя и
                     * только если она вообще есть.
                     *
                     * Почему последней: вложение относится к тому вопросу,
                     * который человек задал сейчас, а не ко всей истории.
                     * Прицепить картинку к каждому ходу значило бы платить
                     * за неё в каждом запросе и, что хуже, отвечать на
                     * вопрос «что на картинке?» спустя десять реплик так,
                     * будто её прислали только что.
                     *
                     * Почему только пользователю: у реплики ассистента
                     * изображений не бывает — их присылает человек, и
                     * обратная пересылка «я видел картинку» не формат
                     * OpenAI, а выдумка (см. ChatMessage::images). */
                    if (is_last && !images_ctx.empty()) {
                        messages.back().images = images_ctx;
                    }
                }

                // --- Context monitoring & compression ---
                {
                    // Устанавливаем порог сжатия из настроек
                    monitor->set_compression_threshold(
                        settings_ptr->rag().context_compression_threshold);

                    // Собираем строки для монитора
                    std::vector<std::string> monitor_texts;
                    monitor_texts.reserve(messages.size());
                    for (const auto& m : messages) {
                        monitor_texts.push_back(m.content);
                    }

                    // Актуальный контекст модели: n_ctx из настроек чата
                    int max_ctx = settings_ptr->chat().n_ctx;
                    if (max_ctx <= 0) max_ctx = 4096;

                    monitor->update(monitor_texts,
                                    system_prompt,
                                    "" /* rag_context */,
                                    max_ctx);

                    if (monitor->needs_compression()) {
                        int to_summarize = monitor->get_messages_to_summarize(
                            settings_ptr->rag().keep_recent_messages);
                        if (to_summarize > 0) {
                            // Конвертируем ChatMessage → pair<role, content>
                            std::vector<std::pair<std::string, std::string>> pairs;
                            pairs.reserve(messages.size());
                            auto role_to_str = [](llama_gui::core::MessageRole r) -> std::string {
                                switch (r) {
                                    case llama_gui::core::MessageRole::User:      return "user";
                                    case llama_gui::core::MessageRole::Assistant: return "assistant";
                                    case llama_gui::core::MessageRole::System:    return "system";
                                    case llama_gui::core::MessageRole::Tool:      return "tool";
                                }
                                return "user";
                            };
                            for (const auto& m : messages) {
                                pairs.emplace_back(role_to_str(m.role), m.content);
                            }
                            compressor->summarize_messages(pairs, conv_id);
                        }
                    }
                }

                // --- Build request ---
                llama_gui::core::ChatCompletionRequest request;
                std::string model_path = settings_ptr->get_model_path();
                size_t last_slash = model_path.find_last_of("/\\");
                std::string filename = (last_slash == std::string::npos) ? model_path : model_path.substr(last_slash + 1);
                size_t last_dot = filename.find_last_of(".");
                request.model = (last_dot == std::string::npos) ? filename : filename.substr(0, last_dot);
                request.messages = messages;
                request.max_tokens = settings_ptr->chat().max_tokens;
                request.temperature = settings_ptr->chat().temperature;
                request.top_p = settings_ptr->chat().top_p;
                request.top_k = settings_ptr->chat().top_k;
                request.min_p = settings_ptr->chat().min_p;
                request.repeat_penalty = settings_ptr->chat().repeat_penalty;
                request.presence_penalty = settings_ptr->chat().presence_penalty;
                request.frequency_penalty = settings_ptr->chat().frequency_penalty;
                request.mirostat_mode = settings_ptr->chat().mirostat_mode;
                request.mirostat_tau = settings_ptr->chat().mirostat_tau;
                request.mirostat_eta = settings_ptr->chat().mirostat_eta;
                request.stop_on_newline = settings_ptr->chat().stop_on_newline;
                request.stream = true;

                // Normal-чат: мета-инструменты handoff (передача управления агентам).
                {
                    auto ht = self->build_handoff_tools();
                    for (const auto& t : ht) {
                        request.tools.push_back(t);
                    }
                    if (!request.tools.empty()) request.tool_choice = "auto";
                }

                // Подсказка модели про handoff (если инструменты доступны).
                if (!request.tools.empty()) {
                    std::string instr =
                        "Если для ответа нужны инструменты (поиск в интернете, "
                        "генерация изображений, работа с файлами, память и т.д.), "
                        "вызови соответствующий инструмент handoff_to_<режим> — "
                        "он передаст управление агенту, у которого эти инструменты есть.";
                    messages.insert(messages.begin(),
                                   llama_gui::core::ChatMessage(
                                       llama_gui::core::MessageRole::System, instr));
                }
                // --- Start streaming (async - callback handles UI updates) ---
                std::string original_prompt = msg_copy;
                std::string rag_prompt_cache = final_content;

                self->start_streaming();
                self->processing_rag_document_ = false;

                std::vector<llama_gui::core::ToolCall> local_tool_calls;

                llama->create_chat_completion_streaming(request,
                    [self, conv_id, original_prompt, rag_prompt_cache, has_rag_context, &local_tool_calls](const std::string& chunk, bool is_final) {
                        try {
                            if (!chunk.empty()) {
                                std::string clean_chunk;
                                if (chunk.find("\"content\"") != std::string::npos ||
                                    chunk.find("\"tool_calls\"") != std::string::npos) {
                                    try {
                                        auto json_chunk = nlohmann::json::parse(chunk);
                                        if (json_chunk.contains("choices") && !json_chunk["choices"].empty()) {
                                            auto& choice = json_chunk["choices"][0];
                                            if (choice.contains("delta") && choice["delta"].contains("content")) {
                                                auto content = choice["delta"]["content"];
                                                if (content.is_string()) clean_chunk = content.get<std::string>();
                                            } else if (choice.contains("message") && choice["message"].contains("content")) {
                                                auto content = choice["message"]["content"];
                                                if (content.is_string()) clean_chunk = content.get<std::string>();
                                            }
                                            // Сбор нативных вызовов (handoff).
                                            if (choice.contains("delta") && choice["delta"].contains("tool_calls") &&
                                                choice["delta"]["tool_calls"].is_array()) {
                                                for (const auto& c : choice["delta"]["tool_calls"]) {
                                                    int index = c.value("index", 0);
                                                    if ((int)local_tool_calls.size() <= index) {
                                                        local_tool_calls.resize(index + 1);
                                                    }
                                                    auto& tc = local_tool_calls[index];
                                                    if (c.contains("id") && c["id"].is_string())
                                                        tc.id = c["id"].get<std::string>();
                                                    if (c.contains("type") && c["type"].is_string())
                                                        tc.type = c["type"].get<std::string>();
                                                    if (c.contains("function") && c["function"].is_object()) {
                                                        if (c["function"].contains("name") &&
                                                            c["function"]["name"].is_string())
                                                            tc.name = c["function"]["name"].get<std::string>();
                                                        if (c["function"].contains("arguments") &&
                                                            c["function"]["arguments"].is_string())
                                                            tc.arguments += c["function"]["arguments"].get<std::string>();
                                                    }
                                                    if (tc.id.empty()) tc.id = std::to_string(index);
                                                    if (tc.type.empty()) tc.type = "function";
                                                }
                                            }
                                        }
                                    } catch (...) {}
                                }
                                if (!clean_chunk.empty()) {
                                    std::lock_guard<std::mutex> lock(self->streaming_mutex_);
                                    self->current_stream_content_ += clean_chunk;
                                    self->update_performance_metrics(self->current_stream_content_, false);
                                }
                            }
                            if (is_final) {
                                // Если генерация была прервана пользователем,
                                // частичный ответ уже добавлен в stop_streaming().
                                // Не дублируем полный ответ.
                                if (self->generation_stopped_) {
                                    return;
                                }
                                std::string final_content;
                                {
                                    std::lock_guard<std::mutex> lock(self->streaming_mutex_);
                                    final_content = self->current_stream_content_;
                                }
                                self->update_performance_metrics(final_content, true);

                                // Handoff для локального Normal-чата.
                                bool did_handoff = false;
                                if (!local_tool_calls.empty()) {
                                    for (const auto& tc : local_tool_calls) {
                                        if (tc.name.rfind("handoff_to_", 0) != 0) continue;
                                        std::string target = tc.name.substr(
                                            std::string("handoff_to_").size());
                                        std::string task, reason;
                                        try {
                                            auto j = nlohmann::json::parse(tc.arguments);
                                            if (j.contains("task") && j["task"].is_string())
                                                task = j["task"].get<std::string>();
                                            if (j.contains("reason") && j["reason"].is_string())
                                                reason = j["reason"].get<std::string>();
                                        } catch (...) {
                                        }
                                        if (task.empty()) task = original_prompt;
                                        if (!final_content.empty()) {
                                            self->pending_responses_.push_back({final_content, conv_id});
                                        }
                                        self->execute_handoff(target, task, reason);
                                        did_handoff = true;
                                        break;
                                    }
                                }
                                if (!did_handoff) {
                                    self->pending_responses_.push_back({final_content, conv_id});
                                    if (!self->handoff_tools_rejected_noted_ &&
                                        self->llama_interface_.tools_support() ==
                                            llama_gui::core::ToolsSupport::Rejected) {
                                        self->handoff_tools_rejected_noted_ = true;
                                        self->pending_responses_.push_back(
                                            {"Примечание: эта модель не поддерживает "
                                             "вызов инструментов, поэтому автоматическая "
                                             "передача управления агентам недоступна. "
                                             "Переключитесь в нужный режим вручную "
                                             "(селектор режимов).",
                                             conv_id});
                                    }
                                }
                                int estimated_tokens = static_cast<int>(final_content.length() / 4);
                                self->update_prompt_cache(original_prompt, final_content, estimated_tokens);
                                if (has_rag_context && rag_prompt_cache != original_prompt) {
                                    self->update_rag_prompt_cache(rag_prompt_cache, final_content, estimated_tokens);
                                }
                                if (self->rag_enabled_ && self->settings_.rag().enable_caching) {
                                    self->cache_current_interaction(original_prompt, final_content);
                                }
                                self->cache_stats_.total_requests++;
                                self->cache_stats_.total_tokens_generated += estimated_tokens;
                            }
                        } catch (const std::exception& e) {
                            std::cerr << "Error in streaming callback: " << e.what() << std::endl;
                            self->pending_responses_.push_back({"Error: " + std::string(e.what()), conv_id});
                        }
                    });

            } catch (const std::exception& e) {
                std::cerr << "Error in background RAG/streaming: " << e.what() << std::endl;
                llama_gui::core::Message error_msg("assistant", "Error: " + std::string(e.what()));
                state->add_message(conv_id, error_msg);
            }
        }).detach();
    }
    // ================================================================
}

void ChatInterface::clear_input() {
    input_buffer_[0] = '\0';
    /* Поле очищено — листание истории начинается заново с самого
     * свежего сообщения. */
    recalled_user_message_index_ = -1;
    recalled_conversation_id_.clear();
    ImGui::SetKeyboardFocusHere();
}

void ChatInterface::set_input_text(const std::string& text) {
    size_t max_len = sizeof(input_buffer_) - 1;
    size_t copy_len = text.length() < max_len ? text.length() : max_len;
    memcpy(input_buffer_, text.c_str(), copy_len);
    input_buffer_[copy_len] = '\0';
    input_focused_ = true;
}

// ============================================================================
// OpenRouter Integration
// ============================================================================

void ChatInterface::send_message_via_openrouter() {
    std::string message_content = input_buffer_;
    
    // Очистка input
    memset(input_buffer_, 0, sizeof(input_buffer_));
    input_focused_ = true;
    
    if (message_content.empty()) {
        return;
    }

    // Перехват команд агентов (даже в облачном режиме)
    if (agent_command_handler_ && !message_content.empty() &&
            message_content.front() == '/') {
        if (agent_command_handler_(message_content)) {
            return;
        }
    }

    // === RAG обработка для облачной модели ===
    std::string final_message_content = message_content;
    bool has_rag_context = false;

    if (rag_enabled_ && rag_manager_ && settings_.rag().enable_rag) {
        std::string rag_prompt = process_with_rag(message_content, false);  // no cache for cloud models
        if (rag_prompt != message_content) {
            final_message_content = rag_prompt;
            has_rag_context = true;
            std::cout << "[CloudProvider] RAG context added for cloud model" << std::endl;
        }
    }

    // === Добавление содержимого прикреплённых файлов (если RAG не нашёл контекст) ===
    bool has_attachments = !attachments_.empty() && !attachment_contents_.empty();
    if (has_attachments && !has_rag_context) {
        std::string attachments_context = build_attachments_context();
        if (!attachments_context.empty()) {
            final_message_content = message_content + attachments_context;
            std::cout << "[CloudProvider] Adding " << attachments_context.size()
                      << " bytes of file content to message" << std::endl;
        }
    }
    // ==========================================================
    
    // Получаем активную конверсацию
    std::vector<llama_gui::core::Conversation*> all_convs = state_manager_.get_all_conversations();
    llama_gui::core::Conversation* active_conv = nullptr;
    for (auto* conv : all_convs) {
        if (conv->is_active) {
            active_conv = conv;
            break;
        }
    }
    
    if (!active_conv) {
        // Создаём новую конверсацию
        std::string new_conv_id = state_manager_.create_conversation("New Chat");
        active_conv = state_manager_.get_conversation(new_conv_id);
        state_manager_.set_active_conversation(new_conv_id);
    }
    
    // Добавляем сообщение пользователя (с RAG-контекстом если есть)
    llama_gui::core::Message user_msg;
    user_msg.role = "user";
    user_msg.content = final_message_content;
    state_manager_.add_message(active_conv->id, user_msg);
    
    // Получаем настройки облачного провайдера
    const auto& cp = settings_.cloud_provider();
    const std::string& model_id = cp.model_id;
    // API ключ читается из .env файла (provider-specific слот: ключ OpenCode Zen
    // хранится отдельно и не конфликтует с ключами других провайдеров)
    std::string key_name = llama_gui::core::EnvManager::cloud_provider_api_key_name(cp.provider_name, cp.endpoint_url);
    const std::string api_key = llama_gui::core::EnvManager::read_key(
        key_name, settings_.get_profiles_directory());
    
    std::cout << "[CloudProvider] Отправка запроса к модели: " << model_id << std::endl;
    std::cout << "[CloudProvider] API ключ: " << (api_key.empty() ? "НЕТ" : api_key.substr(0, 8) + "...") << std::endl;

    // Создаём клиент с настройками провайдера
    llama_gui::core::OpenRouterClient client(api_key);
    client.set_timeout(cp.timeout_ms);
    if (!cp.endpoint_url.empty()) {
        client.set_base_url(cp.endpoint_url);
    }
    if (cp.use_tor && !cp.socks5_proxy_host.empty()) {
        client.set_proxy("socks5h://" + cp.socks5_proxy_host);
    }
    
    // Формируем параметры запроса
    llama_gui::core::OpenRouterRequestParams params;
    params.model = model_id;
    // Лимит токенов вывода берём из настроек облачного соединения.
    // 0 = не ограничено: поле max_tokens не отправляется, и провайдер/модель
    // использует свой максимум (важно для thinking-моделей вроде GLM).
    params.max_tokens = cp.max_output_tokens;
    params.reasoning_enabled = cp.reasoning_enabled;
    params.reasoning_budget = cp.reasoning_budget;
    // Sampling облака берётся из настроек соединения, а не из локальной
    // chat-модели: < 0 означает «дефолт провайдера» (см. CloudProviderSettings).
    params.temperature = cp.temperature;
    params.top_p = cp.top_p;
    params.stream = false;

    // Normal-чат: мета-инструменты handoff (передача управления агентам).
    // Позволяют модели самой решить, что задача требует инструментов, и
    // переключиться в нужный агент-режим, не дублируя инструменты здесь.
    {
        auto ht = build_handoff_tools();
        for (const auto& t : ht) {
            llama_gui::core::OpenRouterRequestParams::Tool tool;
            tool.name = t.name;
            tool.description = t.description;
            tool.parameters = t.parameters.dump();
            params.tools.push_back(tool);
        }
        if (!params.tools.empty()) params.tool_choice = "auto";
    }

    // Дополнительные параметры (поддерживаются не всеми моделями)
    if (settings_.chat().presence_penalty != 0.0f) {
        params.presence_penalty = settings_.chat().presence_penalty;
    }
    if (settings_.chat().frequency_penalty != 0.0f) {
        params.frequency_penalty = settings_.chat().frequency_penalty;
    }
    
    std::cout << "[CloudProvider] Параметры: model=" << model_id 
              << ", max_tokens=" << params.max_tokens 
              << ", temp=" << params.temperature 
              << ", top_p=" << params.top_p;
    if (params.presence_penalty != 0.0f) {
        std::cout << ", presence=" << params.presence_penalty;
    }
    if (params.frequency_penalty != 0.0f) {
        std::cout << ", frequency=" << params.frequency_penalty;
    }
    std::cout << std::endl;
    
    // Добавляем системный промпт
    {
        std::string sys = settings_.chat().default_system_prompt;
        if (!params.tools.empty()) {
            if (!sys.empty()) sys += "\n\n";
            sys += "Если для ответа нужны инструменты (поиск в интернете, "
                   "генерация изображений, работа с файлами, память и т.д.), "
                   "вызови соответствующий инструмент handoff_to_<режим> — "
                   "он передаст управление агенту, у которого эти инструменты есть.";
        }
        if (!sys.empty()) {
            llama_gui::core::OpenRouterRequestParams::Message sys_msg;
            sys_msg.role = "system";
            sys_msg.content = sys;
            params.messages.push_back(sys_msg);
        }
    }

    /* Изображения-вложения: снимаются ОДИН раз и прицепляются к последней
     * реплике пользователя — той, на которую отвечает этот запрос.
     *
     * Список уже содержит только текст (картинки в него не попадают, см.
     * add_file_attachment), поэтому здесь ничего не дублируется: имя файла
     * уезжает текстом, а байты — структурой. */
    const std::vector<llama_gui::core::ImagePart> cloud_images =
        get_attachment_images();

    // Получаем историю диалога из active_conv (объявлена выше)
    if (active_conv) {
        /* Индекс последней реплики пользователя: картинка относится к
         * текущему вопросу, а не ко всей переписке. Если пользовательских
         * реплик нет вовсе (запрос из плагина), вложения не прицепляются
         * никуда — прицепить их к ассистенту значило бы отправить
         * «изображение» в роли, где его никто не ждёт. */
        int last_user_idx = -1;
        for (int k = 0; k < static_cast<int>(active_conv->messages.size()); ++k) {
            if (active_conv->messages[k].role == "user") last_user_idx = k;
        }
        int idx = -1;
        for (const auto& msg : active_conv->messages) {
            ++idx;
            llama_gui::core::OpenRouterRequestParams::Message orch_msg;
            orch_msg.role = msg.role;
            orch_msg.content = msg.content;
            if (idx == last_user_idx) orch_msg.images = cloud_images;
            params.messages.push_back(orch_msg);
        }
    }
    
    // Показываем индикатор загрузки
    start_streaming();

    // Отправляем стриминговый запрос (в отдельном потоке, чтобы не блокировать UI)
    std::string api_key_copy = api_key;
    std::string model_id_copy = model_id;
    std::string endpoint_copy = cp.endpoint_url;
    int timeout_copy = cp.timeout_ms;
    std::string conv_id = active_conv ? active_conv->id : "";
    std::string original_prompt = message_content;
    std::string rag_prompt_cache = final_message_content;
    bool has_rag_ctx = has_rag_context;
    bool use_tor_copy = cp.use_tor;
    std::string socks5_host_copy = cp.socks5_proxy_host;

    // Аккумулятор нативных вызовов инструментов (handoff) из стрима.
    auto handoff_tool_calls =
        std::make_shared<std::vector<llama_gui::core::ToolCall>>();
    params.stream = true;

    std::thread([this, api_key_copy, model_id_copy, endpoint_copy, timeout_copy, params,
                 conv_id, original_prompt, rag_prompt_cache, has_rag_ctx,
                 use_tor_copy, socks5_host_copy, handoff_tool_calls]() {
        auto cloud_client = std::make_shared<llama_gui::core::OpenRouterClient>(api_key_copy);
        cloud_client->set_timeout(timeout_copy);
        if (!endpoint_copy.empty()) {
            cloud_client->set_base_url(endpoint_copy);
        }
        if (use_tor_copy && !socks5_host_copy.empty()) {
            cloud_client->set_proxy("socks5h://" + socks5_host_copy);
        }
        active_cloud_client_ = cloud_client;

        // Аккумулятор usage (реальные токены из ответа провайдера)
        llama_gui::core::OpenRouterCompletionResponse cloud_usage;

        // Стриминговый колбэк: обновляет UI по мере поступления токенов
        cloud_client->complete_streaming_async(params,
            [this, conv_id, original_prompt, rag_prompt_cache, has_rag_ctx, model_id_copy,
             &cloud_usage, handoff_tool_calls](
                const std::string& token, bool is_done) {
                try {
                    if (!token.empty() && !is_done) {
                        // Обычный токен ответа - накапливаем в стриминговый буфер
                        std::lock_guard<std::mutex> lock(streaming_mutex_);
                        current_stream_content_ += token;
                        update_performance_metrics(current_stream_content_, false);
                    }

                    if (is_done) {
                        // Если генерация прервана пользователем — частичный
                        // ответ уже добавлен в stop_streaming(), не дублируем.
                        if (this->generation_stopped_) {
                            return;
                        }
                        std::string final_content;
                        if (!token.empty()) {
                            // Ошибка доставлена вместе с флагом завершения
                            final_content = token;
                            std::cerr << "[CloudProvider] Ошибка: " << token << std::endl;
                        } else {
                            std::lock_guard<std::mutex> lock(streaming_mutex_);
                            final_content = current_stream_content_;
                            std::cout << "[CloudProvider] Ответ получен (модель " << model_id_copy
                                      << "): " << final_content.size() << " символов" << std::endl;
                        }

                        update_performance_metrics(final_content, true);

                        // Handoff: если модель вызвала мета-инструмент передачи
                        // управления, переключаемся в агент-режим и не
                        // дублируем пустой ответ.
                        bool did_handoff = false;
                        if (handoff_tool_calls && !handoff_tool_calls->empty()) {
                            for (const auto& tc : *handoff_tool_calls) {
                                if (tc.name.rfind("handoff_to_", 0) != 0) continue;
                                std::string target = tc.name.substr(
                                    std::string("handoff_to_").size());
                                std::string task, reason;
                                try {
                                    auto j = nlohmann::json::parse(tc.arguments);
                                    if (j.contains("task") && j["task"].is_string())
                                        task = j["task"].get<std::string>();
                                    if (j.contains("reason") && j["reason"].is_string())
                                        reason = j["reason"].get<std::string>();
                                } catch (...) {
                                }
                                if (task.empty()) task = original_prompt;
                                if (!final_content.empty()) {
                                    pending_responses_.push_back({final_content, conv_id});
                                }
                                execute_handoff(target, task, reason);
                                did_handoff = true;
                                break;
                            }
                        }
                        if (!did_handoff) {
                            pending_responses_.push_back({final_content, conv_id});
                            if (!token.empty() && !handoff_tools_rejected_noted_) {
                                handoff_tools_rejected_noted_ = true;
                                pending_responses_.push_back(
                                    {"Примечание: модель/провайдер не поддерживает "
                                     "вызов инструментов, поэтому автоматический "
                                     "handoff недоступен. Переключитесь в нужный "
                                     "режим вручную (селектор режимов).",
                                     conv_id});
                            }
                        }

                        // Расход денег по реальному usage (токены × цена)
                        {
                            const auto& cp = settings_.cloud_provider();
                            double in_price = cp.price_input_per_1m;
                            double out_price = cp.price_output_per_1m;
                            if (cp.auto_price) {
                                double pin = 0.0, pout = 0.0;
                                /* Сначала каталог models.dev (по endpoint+id),
                                 * затем — ручная таблица пресетов как
                                 * офлайн-подстраховка. */
                                auto& catalog =
                                    llama_gui::core::ModelCatalog::instance();
                                catalog.ensure_loaded();
                                if (catalog.lookup_price(cp.endpoint_url, cp.model_id,
                                                         pin, pout) ||
                                    llama_gui::core::get_preset_price(cp.model_id,
                                                                      pin, pout)) {
                                    in_price = pin;
                                    out_price = pout;
                                }
                            }
                            int pt = cloud_usage.prompt_tokens;
                            int ct = cloud_usage.completion_tokens;
                            if (pt == 0 && ct == 0) {
                                // Реальный usage не пришёл — грубая оценка по длине
                                ct = static_cast<int>(final_content.length() / 4);
                            }
                            double cost = (pt / 1e6) * in_price + (ct / 1e6) * out_price;
                            cache_stats_.last_prompt_tokens = pt;
                            cache_stats_.last_completion_tokens = ct;
                            cache_stats_.last_cost_usd = cost;
                            cache_stats_.total_cost_usd += cost;
                            std::cout << "[CloudProvider] Расход: $" << cost
                                      << " (in=" << pt << " out=" << ct
                                      << " @" << in_price << "/" << out_price << " per 1M)" << std::endl;
                        }

                        int estimated_tokens = static_cast<int>(final_content.length() / 4);
                        if (has_rag_ctx && rag_prompt_cache != original_prompt) {
                            update_rag_prompt_cache(rag_prompt_cache, final_content, estimated_tokens);
                        }
                    }
                } catch (const std::exception& e) {
                    std::cerr << "Error in cloud streaming callback: " << e.what() << std::endl;
                    pending_responses_.push_back({"Error: " + std::string(e.what()), conv_id});
                }
                // Завершаем отслеживание облачного клиента (для кнопки "Стоп")
                this->active_cloud_client_.reset();
            }, &cloud_usage,
            [handoff_tool_calls](int index, const std::string& name,
                                const std::string& arguments) {
                // Аккумулируем вызовы по индексу.
                if ((int)handoff_tool_calls->size() <= index) {
                    handoff_tool_calls->resize(index + 1);
                }
                auto& tc = (*handoff_tool_calls)[index];
                if (!name.empty()) tc.name = name;
                tc.arguments += arguments;
                if (tc.id.empty()) tc.id = std::to_string(index);
                tc.type = "function";
            });
    }).detach();
}

} // namespace ui
} // namespace llama_gui

#include "../include/ui/chat_interface.h"
#include "../include/core/state_manager.h"
#include "../include/ui/localization_manager.h"
#include "../include/ui/file_dialog_helper.h"
#include "../include/ui/file_dialog_manager.h"
#include "../include/plugins/plugin_manager.h"

#include <nlohmann/json.hpp>
#include "imgui.h"
#include <iostream>
#include <algorithm>
#include <thread>
#include <functional>

namespace llama_gui {
namespace ui {

static int InputFieldCallback(ImGuiInputTextCallbackData* data) {
    ChatInterface* chat_interface = (ChatInterface*)data->UserData;

    if (data->EventFlag == ImGuiInputTextFlags_CallbackAlways) {
        chat_interface->set_input_cursor_pos(data->CursorPos);
        chat_interface->set_input_selection_start(data->SelectionStart);
        chat_interface->set_input_selection_end(data->SelectionEnd);

        if (data->SelectionStart != data->SelectionEnd) {
            int start = std::min(data->SelectionStart, data->SelectionEnd);
            int end = std::max(data->SelectionStart, data->SelectionEnd);
            chat_interface->set_input_selected_text(std::string(data->Buf + start, end - start));
        } else {
            chat_interface->set_input_selected_text("");
        }
    }

    // Filter control characters (but allow UTF-8 - bytes > 127 are valid)
    if (data->EventFlag == ImGuiInputTextFlags_CallbackCharFilter) {
        unsigned int c = static_cast<unsigned int>(data->EventChar);
        // Allow printable ASCII, whitespace, and all high bytes (UTF-8)
        if (c >= 32 || c == '\n' || c == '\r' || c == '\t' || c > 127) {
            return 0; // Allow
        }
        return 1; // Filter out control characters
    }

    return 0;
}

void ChatInterface::render_input_area() {
    float input_area_height = ImGui::GetTextLineHeight() * 5   // 5 строк текста
                            + ImGui::GetStyle().FramePadding.y * 2
                            + ImGui::GetTextLineHeight()       // кнопки
                            + ImGui::GetStyle().ItemSpacing.y * 3
                            + ImGui::GetStyle().FramePadding.y;

    /* Перетаскиваемая граница «вывод / ввод».
     *
     * Стоит прямо над полем ввода — там, где человек и ждёт границу.
     * Тянем вверх — поле ввода растёт, лента ответа ужимается; вниз —
     * наоборот. Общий размер окна чата не меняется. */
    if (chat_content_avail_y_ > 0.0f) {
        const float split_h = 8.0f;
        ImGui::InvisibleButton("##chat_splitter", ImVec2(-1, split_h));
        const bool split_active = ImGui::IsItemActive();
        const bool split_hovered = ImGui::IsItemHovered();
        if (split_active || split_hovered) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        }
        const ImVec2 r_min = ImGui::GetItemRectMin();
        const ImVec2 r_max = ImGui::GetItemRectMax();
        const float y = (r_min.y + r_max.y) * 0.5f;
        const ImU32 col = ImGui::GetColorU32(
            split_active ? ImGuiCol_SeparatorActive
                         : (split_hovered ? ImGuiCol_SeparatorHovered
                                          : ImGuiCol_Separator));
        ImGui::GetWindowDrawList()->AddLine(ImVec2(r_min.x, y),
                                            ImVec2(r_max.x, y), col,
                                            split_active ? 2.0f : 1.0f);
        /* Ручка: три короткие линии по центру, чтобы границу было видно
         * без наведения. */
        const float cx = (r_min.x + r_max.x) * 0.5f;
        for (int i = -1; i <= 1; ++i) {
            const float gy = y + static_cast<float>(i) * 2.0f;
            ImGui::GetWindowDrawList()->AddLine(ImVec2(cx - 12.0f, gy),
                                                ImVec2(cx + 12.0f, gy), col, 1.0f);
        }
        if (split_hovered && !split_active) {
            ImGui::SetTooltip("%s", TRF("headless.splitter_tooltip",
                                        "Drag to change input area height"));
        }
        if (split_active) {
            const float min_messages = ImGui::GetTextLineHeight() * 3;
            const float min_bottom = ImGui::GetTextLineHeight() * 3;
            const float max_bottom = chat_content_avail_y_ - min_messages;
            float cur_bottom = bottom_region_height_current_;
            if (cur_bottom <= 0.0f) cur_bottom = input_area_height;
            float new_bottom = cur_bottom - ImGui::GetIO().MouseDelta.y;
            if (max_bottom > min_bottom) {
                if (new_bottom < min_bottom) new_bottom = min_bottom;
                if (new_bottom > max_bottom) new_bottom = max_bottom;
            }
            input_region_height_ = new_bottom;
        }
    }

    /* Если границу тянули мышью, поле ввода занимает ВСЮ оставшуюся
     * высоту (0 = «до конца окна»), а не ровно 5 строк: иначе
     * перетаскивание не меняло бы пропорции, а лишь сдвигало блок. */
    const bool user_resized = input_region_height_ > 0.0f;
    ImGui::BeginChild("InputArea", ImVec2(0, user_resized ? 0.0f : input_area_height), false);

    render_attachments();

    /* Состояние агента читаем ДО расчёта высоты: от него зависит,
     * резервировать ли строку статуса под полем ввода. */
    const ActiveAgentInfo agent_info = get_active_agent_info();

    float input_width = ImGui::GetContentRegionAvail().x;

    // Вычисляем высоту поля ввода ТОЧНО по контенту (как в сообщениях)
    float content_height = ImGui::CalcTextSize(input_buffer_, nullptr, true, input_width).y
                           + ImGui::GetStyle().FramePadding.y * 2;
    
    // Минимальная высота - 5 строк
    float min_height = ImGui::GetTextLineHeight() * 5 + ImGui::GetStyle().FramePadding.y * 2;
    if (content_height < min_height) {
        content_height = min_height;
    }

    /* В режиме агента хостовые метрики не обновляются: текущая генерация
     * идёт в цикле плагина, а current_metrics_ хранит цифры прошлой
     * обычной. Показывать их здесь — значит врать о скорости и токенах. */
    const bool show_metrics_line =
        streaming_active_ || processing_rag_document_ || agent_info.busy ||
        (!agent_info.active &&
         (current_metrics_.is_measuring || current_metrics_.response_time_seconds > 0));

    float field_height = content_height;
    if (user_resized) {
        /* Резервируем строку кнопок и (если будет) строку метрик ниже
         * поля: поле заполняет всё остальное. Это и есть смысл
         * перетаскивания — больше ввода / меньше ответа и наоборот. */
        float reserved = ImGui::GetTextLineHeightWithSpacing()
                       + ImGui::GetStyle().ItemSpacing.y * 2;
        if (show_metrics_line) {
            reserved += ImGui::GetTextLineHeightWithSpacing()
                      + ImGui::GetStyle().ItemSpacing.y;
        }
        const float avail = ImGui::GetContentRegionAvail().y;
        const float fill = avail - reserved;
        field_height = (fill > min_height) ? fill : min_height;
    }

    if (recall_focus_requested_) {
        ImGui::SetKeyboardFocusHere();
        recall_focus_requested_ = false;
    }

    ImGui::InputTextMultiline(
        "##chat_input",
        input_buffer_,
        sizeof(input_buffer_),
        ImVec2(input_width, field_height),  // Высота ТОЧНО по контенту (или заполняет область)
        ImGuiInputTextFlags_AllowTabInput |
        // Убрали CtrlEnterForNewLine — теперь Enter добавляет строку, а Ctrl+Enter отправляет
        ImGuiInputTextFlags_CallbackAlways | ImGuiInputTextFlags_WordWrap |
        ImGuiInputTextFlags_CallbackCharFilter |
        ImGuiInputTextFlags_NoHorizontalScroll,  // Убираем горизонтальную прокрутку
        InputFieldCallback,
        this
    );

    if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
        ImGui::OpenPopup("input_context_menu");
    }

    if (ImGui::BeginPopup("input_context_menu")) {
        const std::string& selected = get_input_selected_text();
        bool has_selection = !selected.empty();

        if (ImGui::MenuItem(TRF("context.cut", "Cut"), "Ctrl+X", false, has_selection)) {
            ImGui::SetClipboardText(selected.c_str());
            int start = get_input_selection_start();
            int end = get_input_selection_end();
            std::string current_text = input_buffer_;
            current_text.erase(start, end - start);
            strncpy(input_buffer_, current_text.c_str(), sizeof(input_buffer_) - 1);
            input_buffer_[sizeof(input_buffer_) - 1] = '\0';
            set_input_cursor_pos(start);
            set_input_selection_start(0);
            set_input_selection_end(0);
        }
        if (ImGui::MenuItem(TRF("context.copy", "Copy"), "Ctrl+C", false, has_selection)) {
            ImGui::SetClipboardText(selected.c_str());
        }
        if (ImGui::MenuItem(TRF("context.paste", "Paste"), "Ctrl+V")) {
            const char* clipboard = ImGui::GetClipboardText();
            if (clipboard && strlen(clipboard) > 0) {
                std::string current_text = input_buffer_;
                std::string paste_text = clipboard;

                if (has_selection) {
                    int start = get_input_selection_start();
                    int end = get_input_selection_end();
                    current_text.replace(start, end - start, paste_text);
                } else {
                    int cursor_pos = get_input_cursor_pos();
                    current_text.insert(cursor_pos, paste_text);
                }

                if (current_text.size() >= sizeof(input_buffer_)) {
                    current_text = current_text.substr(0, sizeof(input_buffer_) - 1);
                }

                strncpy(input_buffer_, current_text.c_str(), sizeof(input_buffer_) - 1);
                input_buffer_[sizeof(input_buffer_) - 1] = '\0';
            }
        }
        ImGui::Separator();
        if (ImGui::MenuItem(TRF("context.clear", "Clear"), "Del")) {
            input_buffer_[0] = '\0';
        }
        ImGui::EndPopup();
    }

    if (ImGui::IsItemFocused()) {
        input_focused_ = true;
    } else {
        input_focused_ = false;
    }

    // Enter теперь только переводит строку (в InputTextMultiline)
    // Ctrl+Enter или кнопка "Отправить" для отправки
    bool ctrl_enter_pressed = ImGui::IsKeyPressed(ImGuiKey_Enter) && ImGui::GetIO().KeyCtrl;
    bool numpad_enter_pressed = ImGui::IsKeyPressed(ImGuiKey_KeypadEnter) && ImGui::GetIO().KeyCtrl;

    /* Переход к предыдущему сообщению пользователя — как в терминальном
     * opencode (session.message.user.previous). Читается здесь, а не в
     * ленте: поле ввода тоже должно уметь прыгать по беседе, а Home/End
     * в MessagesScroll для этого не годятся (фокус у поля). */
    const bool prev_user_hotkey =
        (ImGui::IsKeyPressed(ImGuiKey_UpArrow, true) &&
         (ImGui::GetIO().KeyCtrl || ImGui::GetIO().KeyAlt)) ||
        (ImGui::IsKeyPressed(ImGuiKey_PageUp, true) && ImGui::GetIO().KeyCtrl);
    if (prev_user_hotkey && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootWindow)) {
        recall_previous_user_message();
    }

    ImGui::Spacing();

    bool model_loading = is_model_loading_ && is_model_loading_->load();
    if (model_loading && model_load_progress_) {
        ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(1.0f, 0.8f, 0.0f, 1.0f));
        std::string status = model_load_status_ ? *model_load_status_ : TR("general.loading");
        ImGui::ProgressBar(*model_load_progress_, ImVec2(-1, 20), status.c_str());
        ImGui::PopStyleColor();
        ImGui::Spacing();
    }

    bool can_send = strlen(input_buffer_) > 0 && !streaming_active_ &&
                    !model_loading && !has_inline_prompt();

    if (model_loading) {
        ImGui::BeginDisabled();
    }

    // Кнопка "Отправить" — всегда работает
    bool send_button_pressed = ImGui::Button(TRF("chat.send", "Отправить"), ImVec2(100, 0));

    // Ctrl+Enter или Ctrl+NumpadEnter для отправки
    if (send_button_pressed || ctrl_enter_pressed || numpad_enter_pressed) {
        if (can_send) {
            send_message();
        }
    }

    if (model_loading) {
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", TR("chat.model_loading_tooltip"));
        }
    }

    ImGui::SameLine();

    // Кнопка "Остановить" — всегда видима, активна только во время работы.
    //
    // Одна на весь чат: в обычном режиме рвёт стриминг хоста, в режиме
    // агента (кодера) — работу плагина. Признак занятости агента приходит
    // из его режима (is_busy): у агента нет хостового стриминга, и по
    // одному streaming_active_ кнопка оставалась бы неактивной ровно там,
    // где нужна.
    const LlamaPluginAgentMode* agent_mode = nullptr;
    LlamaPluginHost* agent_host = nullptr;
    if (plugin_manager_ && active_agent_mode_index_ >= 0) {
        auto modes = plugin_manager_->get_agent_modes();
        if (active_agent_mode_index_ < static_cast<int>(modes.size())) {
            agent_mode = modes[active_agent_mode_index_].mode;
            agent_host = modes[active_agent_mode_index_].host;
        }
    }
    const bool agent_busy = agent_info.busy;
    const std::string& agent_name = agent_info.display_name;
    bool stop_active = streaming_active_ || processing_rag_document_ || agent_busy;
    if (!stop_active) {
        ImGui::BeginDisabled();
    }
    if (ImGui::Button(TRF("chat.stop", "Остановить"), ImVec2(100, 0))) {
        stop_streaming();
        /* Остановка агента — отдельно от стриминга: агент живёт в своём
         * worker-потоке, и stop_streaming() его не видит. on_stop
         * запрашивает отмену у плагина (он сам решает, что именно
         * прервать). */
        if (agent_mode && agent_mode->on_stop) {
            agent_mode->on_stop(agent_host, agent_mode->user_data);
        }
        /* Отменяем и висящий вопрос агента: иначе поток плагина ждал бы
         * ответа до таймаута, хотя ход уже остановлен. */
        cancel_inline_prompts();
    }
    if (!stop_active) {
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", TRF("headless.stop_tooltip",
                                        "Stop generation (active during model response)"));
        }
    }

    ImGui::SameLine();

    if (ImGui::Button(TRF("chat.attach", "Attach"), ImVec2(100, 0))) {
        auto on_attach = [this](const std::string& file_path) {
            if (!file_path.empty()) {
                add_file_attachment(file_path);
            }
        };
        if (file_dialog_manager_) {
            file_dialog_manager_->pick_file(TRF("headless.attach_title", "Select File to Attach"), std::move(on_attach));
        } else {
            FileDialogHelper dialog_helper;
            dialog_helper.open_file_dialog(TRF("headless.attach_title", "Select File to Attach"), std::move(on_attach));
        }
    }

    ImGui::SameLine();

    if (ImGui::Button(TRF("chat.clear", "Clear"), ImVec2(100, 0))) {
        clear_input();
    }

    ImGui::SameLine();

    /* Навигация по беседе. «К прошлому сообщению» восстанавливает текст
     * в поле ввода (а не прокручивает ленту): повторное нажатие листает
     * всё более ранние сообщения пользователя. */
    if (ImGui::SmallButton(TRF("chat.prev_user", "↑ К прошлому сообщению"))) {
        recall_previous_user_message();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", TRF("chat.prev_user_tip", "Restore previous user message into the input (Ctrl+Up / Alt+Up)"));

    ImGui::SameLine();

    if (ImGui::SmallButton(TRF("chat.scroll_top", "↑ В начало"))) {
        scroll_to_top();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", TRF("chat.scroll_top_tip", "Jump to the beginning of the conversation (Home)"));

    ImGui::SameLine();

    if (ImGui::SmallButton(TRF("chat.scroll_bottom", "↓ В конец"))) {
        scroll_to_bottom();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", TRF("chat.scroll_bottom_tip", "Jump to the end of the conversation (End)"));

    ImGui::SameLine();

    float remaining_width = ImGui::GetContentRegionAvail().x;
    if (remaining_width > 120) {
        ImGui::SetCursorPosX(ImGui::GetWindowWidth() - 120);
        if (ImGui::Checkbox(TRF("chat.auto_scroll", "Auto-scroll"), &auto_scroll_)) {
            if (auto_scroll_) {
                scroll_to_bottom();
            }
        }
    }

    // Render performance metrics line
    if (show_metrics_line) {
        ImGui::Spacing();

        // Агент-плагин работает, но не стримит: без этой строки внизу
        // оставался только активный «Остановить», и было непонятно,
        // размышляет модель или запрос потерялся.
        if (agent_busy && !streaming_active_) {
            ImGui::TextColored(ImVec4(0.65f, 0.65f, 0.65f, 1.0f),
                               "⏳ %s: %s", agent_name.empty() ? "Agent" : agent_name.c_str(),
                               TRF("message.processing", "Processing request..."));
            ImGui::SameLine();
        }

        // Индикатор чтения RAG-документа
        if (processing_rag_document_) {
            ImGui::TextColored(ImVec4(0.0f, 0.8f, 1.0f, 1.0f), "📄 %s",
                TRF("chat.processing_rag", "Reading document..."));
            ImGui::SameLine();
        }

        // Метрики — только вне режима агента: у плагина своих цифр для
        // этой строки нет, а старые показывать нельзя.
        if (!agent_info.active) {
            render_performance_metrics();
        }
    }

    /* Сводка по моделям за сессию: наполняется журналом хоста и полезна
     * именно в режиме агента, поэтому показывается всегда. */
    render_model_usage_summary();

    ImGui::EndChild();
}

void ChatInterface::render_attachments() {
    if (attachments_.empty()) {
        return;
    }

    ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f), "%s",
                      TRF("chat.attachments", "Attachments:"));

    for (size_t i = 0; i < attachments_.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));

        std::string filename = attachments_[i];
        size_t last_slash = filename.find_last_of("/\\");
        if (last_slash != std::string::npos) {
            filename = filename.substr(last_slash + 1);
        }

        ImGui::Text("📎 %s", filename.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("×")) {
            remove_attachment(i);
        }

        ImGui::PopID();
    }

    ImGui::Spacing();
}

void ChatInterface::render_agent_mode_selector() {
    if (!plugin_manager_) return;
    auto modes = plugin_manager_->get_agent_modes();
    if (modes.empty()) return;

    ImGui::Separator();
    ImGui::Text("%s", TRF("headless.mode_label", "Mode:"));
    ImGui::SameLine();

    // Строим список для Combo: "Normal\0WP Agent\0..."
    std::vector<std::string> names;
    names.push_back(TRF("headless.mode_normal", "Normal"));
    for (const auto& m : modes) {
        names.push_back(m.mode->display_name ? m.mode->display_name : m.mode->name);
    }

    // Формируем buffer для ImGui::Combo (разделённый \0)
    std::string combo_buf;
    for (const auto& n : names) {
        combo_buf += n;
        combo_buf += '\0';
    }
    combo_buf += '\0';

    int idx = active_agent_mode_index_ + 1; // 0=Normal, 1+=plugin modes
    if (ImGui::Combo("##agent_mode", &idx, combo_buf.c_str())) {
        const int old_idx = active_agent_mode_index_;
        active_agent_mode_index_ = idx - 1;
        // Переключаемся на беседу, соответствующую выбранному агенту
        switch_to_agent_conversation();
        // Уведомляем MainWindow об изменении режима
        if (agent_mode_changed_callback_) {
            const std::string agent_name = get_active_agent_mode_name();
            agent_mode_changed_callback_(agent_name);
        }
    }
    ImGui::SameLine();
    if (active_agent_mode_index_ >= 0) {
        ImGui::TextColored(ImVec4(0.3f, 0.9f, 0.4f, 1.0f), "%s",
            names[idx].c_str());
    } else {
        ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f), "%s",
            TRF("headless.mode_local_llm", "Local LLM"));
    }
}

void ChatInterface::set_active_agent_mode(const std::string& name) {
    if (!plugin_manager_) return;
    auto modes = plugin_manager_->get_agent_modes();
    for (size_t i = 0; i < modes.size(); ++i) {
        const auto& m = modes[i];
        std::string nm = m.mode->display_name ? m.mode->display_name : m.mode->name;
        if (nm == name || m.mode->name == name) {
            active_agent_mode_index_ = static_cast<int>(i);
            std::cerr << "[Chat] set_active_agent_mode -> " << nm << " (idx=" << i << ")" << std::endl;
            // Переключаемся на беседу этого агента
            switch_to_agent_conversation();
            // Уведомляем MainWindow об изменении режима
            if (agent_mode_changed_callback_) {
                agent_mode_changed_callback_(nm);
            }
            return;
        }
    }
    active_agent_mode_index_ = -1;
    std::cerr << "[Chat] set_active_agent_mode: mode '" << name << "' not found" << std::endl;
    // Сбросили на Normal — переключаемся на Normal-беседу
    switch_to_agent_conversation();
    if (agent_mode_changed_callback_) {
        agent_mode_changed_callback_(std::string());
    }
}

void ChatInterface::switch_to_agent_conversation() {
    const std::string current_agent = get_active_agent_mode_name();
    auto all_convs = state_manager_.get_all_conversations();

    // Ищем первую беседу, принадлежащую текущему агенту (или Normal, если агент не выбран)
    for (auto* conv : all_convs) {
        if (conv && conv->agent_name == current_agent) {
            if (conv->id != state_manager_.get_active_conversation_id()) {
                state_manager_.set_active_conversation(conv->id);
                std::cerr << "[Chat] switched to " << current_agent
                          << " conversation: " << conv->title << std::endl;
            }
            return;
        }
    }

    // Если подходящей беседы нет — создаём новую
    std::string title = current_agent.empty() ? "New Chat" : current_agent;
    std::string new_id = state_manager_.create_conversation(title);
    auto* new_conv = state_manager_.get_conversation(new_id);
    if (new_conv) {
        new_conv->agent_name = current_agent;
        state_manager_.set_active_conversation(new_id);
        std::cerr << "[Chat] created new " << (current_agent.empty() ? "Normal" : current_agent)
                  << " conversation" << std::endl;
    }
}

void ChatInterface::send_message_to_agent(const std::string& message) {
    std::cerr << "[Chat] send_message_to_agent called, agent_mode=" << active_agent_mode_index_ << std::endl;
    if (!plugin_manager_ || active_agent_mode_index_ < 0) return;
    auto modes = plugin_manager_->get_agent_modes();
    if (active_agent_mode_index_ >= (int)modes.size()) return;

    // Сбрасываем метрики: новая генерация агента начнётся с нуля,
    // и строка состояния не будет показывать токены от прошлой сессии.
    reset_performance_metrics();

    const auto& m = modes[active_agent_mode_index_];
    if (!m.mode->on_message) return;

    // Добавляем сообщение пользователя в чат
    add_user_message(message);

    /* Вложения-изображения — JSON-массивом OpenAI-формата.
     *
     * Собирается ЗДЕСЬ, а не внутри плагина, по двум причинам:
     *   - байты уже закодированы при прикреплении (add_file_attachment),
     *     и плагин получил бы вторую копию base64 на каждое сообщение;
     *   - плагин не знает ни путей, ни того, что человек прикрепил: он
     *     видит только аргумент on_message, и без этого канала вложение
     *     для него не существует вовсе (ровно тот дефект, из-за которого
     *     агент «не видел картинку» при исправной модели).
     *
     * Пустая строка, а не nullptr, когда картинок нет: плагин проверяет
     * указатель, и nullptr читался бы как «вложения не поддерживаются». */
    std::string attachments_json = "[]";
    {
        const std::vector<llama_gui::core::ImagePart> imgs = get_attachment_images();
        if (!imgs.empty()) {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& img : imgs) {
                if (img.url.empty()) continue;
                nlohmann::json part;
                part["type"] = "image_url";
                part["image_url"]["url"] = img.url;
                if (!img.media_type.empty()) {
                    part["image_url"]["media_type"] = img.media_type;
                }
                arr.push_back(std::move(part));
            }
            if (!arr.empty()) attachments_json = arr.dump();
        }
    }

    // Получаем ID активной конверсации для доставки ответа агента
    std::string conv_id;
    if (auto* active = state_manager_.get_active_conversation()) {
        conv_id = active->id;
    }

    // Копируем данные для фонового потока (modes — локальный vector)
    LlamaPluginHost* host = m.host;
    std::function<char*(LlamaPluginHost*, const char*, void*)> on_msg = m.mode->on_message;
    void* user_data = m.mode->user_data;
    // free_string ищем через host_api_table() — он доступен из plugin_manager.cpp
    // но здесь используем простой free(), т.к. host_free_string = free(str)
    auto free_fn = [](char* p) { if (p) free(p); };

    /* Обработчик с вложениями выбирается по НАЛИЧИЮ, а не по версии
     * хоста: плагин, собранный до этой правки, оставляет on_message_ex
     * нулевым (структура `= {}`), и тогда зовётся on_message, как зовётся
     * сегодня. Проверка та же, что у llm_chat_stream: несуществующее поле
     * на старом плагине — вызов по мусорному указателю. */
    std::function<char*(LlamaPluginHost*, const char*, const char*, void*)> on_msg_ex =
        m.mode->on_message_ex;

    /* Плагин БЕЗ on_message_ex (собранный до правки) картинок не увидит:
     * его точка входа принимает только текст, и передать ей байты нечем.
     * Молчать об этом нельзя — иначе человек прикрепил скриншот, агент
     * ответил «не вижу картинки», и причина выглядела бы как слепота
     * модели. Поэтому вложения дописываются К ТЕКСТУ задачи: агент,
     * который умеет ходить в файл, по этому пути хотя бы прочитает файл
     * сам, а человек увидит, что картинка доехала не как картинка.
     *
     * Это не «решение» проблемы, а честная деградация: настоящее — в
     * on_message_ex, и путь остаётся только для старых плагинов. */
    const bool has_images = !attachments_json.empty() && attachments_json != "[]";
    /* Текст для старого плагина собирается ЗДЕСЬ, а не в потоке: имя файла
     * и путь, а не base64 (base64 в промпте — мусор, который модель не
     * прочитает и за который заплатит). Путь даёт агенту шанс открыть файл
     * сам.
     *
     * Именно до запуска потока, а не внутри: поток отсоединён и живёт
     * дольше вызова, а attachments_ принадлежит окну и меняется на
     * следующем кадре — чтение оттуда было бы гонкой. */
    std::string legacy_text = message;
    if (!on_msg_ex && has_images) {
        std::cerr << "[Chat] плагин не поддерживает вложения "
                  << "(on_message_ex == nullptr): картинки уедут путём"
                  << std::endl;
        const std::vector<std::string>& paths = get_attachments();
        for (const auto& p : paths) {
            const size_t slash = p.find_last_of("/\\");
            legacy_text += "\n[приложено изображение: " +
                (slash == std::string::npos ? p : p.substr(slash + 1)) + "]";
        }
    }

    std::thread([this, host, on_msg, on_msg_ex, user_data, message,
                 legacy_text, attachments_json, free_fn, conv_id]() {
        char* response = on_msg_ex
            ? on_msg_ex(host, message.c_str(), attachments_json.c_str(), user_data)
            : on_msg(host, legacy_text.c_str(), user_data);
        if (response) {
            std::string resp_str = response;
            free_fn(response);
            {
                std::lock_guard<std::mutex> lk(pending_responses_mutex_);
                pending_responses_.push_back({resp_str, conv_id});
            }
        }

        /* C2.1: после возврата из агента проверяем, не было ли
         * переключения режима с запросом повторной диспетчеризации.
         * Если есть — отправляем сообщение в новый режим. */
        if (plugin_manager_) {
            std::string re_msg = plugin_manager_->consume_re_dispatch_message();
            if (!re_msg.empty()) {
                auto new_modes = plugin_manager_->get_agent_modes();
                const int idx = active_agent_mode_index_;
                if (idx >= 0 && idx < (int)new_modes.size()) {
                    const auto& nm = new_modes[idx];
                    if (nm.mode->on_message) {
                        std::function<char*(LlamaPluginHost*, const char*, void*)>
                            new_on_msg = nm.mode->on_message;
                        std::function<char*(LlamaPluginHost*, const char*,
                                           const char*, void*)>
                            new_on_msg_ex = nm.mode->on_message_ex;
                        void* new_ud = nm.mode->user_data;
                        char* new_resp = new_on_msg_ex
                            ? new_on_msg_ex(host, re_msg.c_str(), "[]", new_ud)
                            : new_on_msg(host, re_msg.c_str(), new_ud);
                        if (new_resp) {
                            std::string new_resp_str = new_resp;
                            free_fn(new_resp);
                            {
                                std::lock_guard<std::mutex> lk(
                                    pending_responses_mutex_);
                                pending_responses_.push_back(
                                    {new_resp_str, conv_id});
                            }
                        }
                    }
                }
            }
        }
    }).detach();
}

std::vector<llama_gui::core::ToolSpec>
ChatInterface::build_handoff_tools() const {
    std::vector<llama_gui::core::ToolSpec> out;
    if (!plugin_manager_) return out;
    auto modes = plugin_manager_->get_agent_modes();
    for (const auto& m : modes) {
        if (!m.mode || !m.mode->name) continue;
        std::string name = m.mode->name;
        std::string display = m.mode->display_name ? m.mode->display_name : name;
        llama_gui::core::ToolSpec t;
        t.type = "function";
        t.name = "handoff_to_" + name;
        t.description = "Передать управление агенту «" + display +
                        "» (" + name + "). Используй, когда для ответа "
                        "нужны инструменты этого агента (веб-поиск, "
                        "генерация изображений, работа с файлами и т.д.). "
                        "После вызова режим чата переключится на этого агента "
                        "и он сам выполнит задачу.";
        nlohmann::json params;
        params["type"] = "object";
        params["properties"] = nlohmann::json::object();
        params["properties"]["task"] = nlohmann::json::object({
            {"type", "string"},
            {"description", "Задача, которую должен выполнить агент."}
        });
        params["properties"]["reason"] = nlohmann::json::object({
            {"type", "string"},
            {"description", "Краткая причина передачи управления."}
        });
        params["required"] = nlohmann::json::array({"task"});
        t.parameters = params;
        out.push_back(std::move(t));
    }
    return out;
}

void ChatInterface::execute_handoff(const std::string& target_mode,
                                  const std::string& task,
                                  const std::string& /*reason*/) {
    if (!plugin_manager_) return;
    bool auto_confirm = settings_.chat().auto_confirm_handoff;
    if (!auto_confirm && plugin_manager_) {
        bool ok = plugin_manager_->request_confirmation(
            "Передача управления",
            "Передать управление режиму «" + target_mode + "»?");
        if (!ok) {
            enqueue_pending_response("Переключение отклонено пользователем.");
            return;
        }
    }
    // Находим индекс режима.
    auto modes = plugin_manager_->get_agent_modes();
    int idx = -1;
    for (size_t i = 0; i < modes.size(); ++i) {
        if (modes[i].mode && modes[i].mode->name &&
            std::string(modes[i].mode->name) == target_mode) {
            idx = (int)i;
            break;
        }
    }
    if (idx < 0) {
        enqueue_pending_response("Не удалось передать управление: неизвестный режим «" +
                                target_mode + "».");
        return;
    }
    // Передаём вложения текстом, а не байтами картинки: агент может
    // работать на немультимодальной модели, которой image_url бесполезен.
    std::string final_task = task;
    std::string att_ctx = build_attachments_context();
    if (!att_ctx.empty()) {
        final_task += "\n\n" + att_ctx;
    }
    // Список путей к вложениям — чтобы агент мог открыть файл
    // (в т.ч. изображение) инструментом read, если понадобится.
    if (!attachments_.empty()) {
        final_task += "\n\nПути к прикреплённым файлам:\n";
        for (const auto& p : attachments_) final_task += "- " + p + "\n";
    }
    // Очищаем список путей после передачи, чтобы вложения не висели в UI.
    attachments_.clear();
    // Текстовый контекст уже перенесён в задачу — очищаем.
    attachment_contents_.clear();
    // Изображения передаём только если включена настройка
    // handoff_pass_images (агент может быть на немультимодальной модели).
    if (!settings_.chat().handoff_pass_images) {
        attachment_images_.clear();
    }

    // Переключаемся на новый режим.
    set_active_agent_mode(target_mode);
    // Отправляем задачу новому агенту.
    if (!final_task.empty()) {
        send_message_to_agent(final_task);
    } else {
        enqueue_pending_response("Управление передано режиму «" + target_mode +
                                "», но задача не указана.");
    }
}

} // namespace ui
} // namespace llama_gui

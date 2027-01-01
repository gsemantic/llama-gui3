#include "../include/ui/chat_interface.h"
#include "../include/ui/rag_interface.h"
#include "../include/ui/window_coordinator.h"
#include "../include/ui/window_manager.h"
#include "../include/plugins/plugin_manager.h"
#include "../include/core/state_manager.h"
#include "../include/core/rag_manager.h"
#include "../include/core/model_usage.h"
#include "../include/ui/localization_manager.h"
#include "../include/ui/markdown_renderer.h"
#include "../include/ui/chat_image_cache.h"
#include "../include/ui/chat_image_message.h"
#include "../external/imgui/imgui_internal.h"
#include "imgui.h"
#include <algorithm>
#include <cstdio>
#include <iostream>
#include <chrono>
#include <string>

namespace llama_gui {
namespace ui {

namespace {
/* Один кэш на процесс: текстуры живут, пока жив GL-контекст, и умирать
 * вместе с объектом ChatInterface не должны. */
ChatImageCache g_chat_image_cache;
}

void ChatInterface::render(bool* visible) {
    // Добавляем флаги для корректного отображения окна
    ImGuiWindowFlags flags = ImGuiWindowFlags_None;
    flags |= ImGuiWindowFlags_NoCollapse;  // Запретить сворачивание

    // Сворачивание ОКНА ПРИЛОЖЕНИЯ (не ImGui-окна): SDL при
    // SDL_WINDOW_MINIMIZED отдаёт DisplaySize 0×0, и ImGui пересчитывает
    // размеры с нулевой областью. На первом же кадре после разворачивания
    // ползунок прокрутки зажимается в самый верх (CalcNextScrollFromScrollTargetAndClamp
    // ограничивает Scroll значением ScrollMax, а он в этот момент нулевой).
    // Сохраняем позицию САМИ и восстанавливаем её, когда окно снова видно.
    {
        static bool was_minimized = false;
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const bool minimized = (display.x < 1.0f || display.y < 1.0f);
        if (minimized && !was_minimized) {
            /* Позиция уже сохранена в конце render_message_list(); здесь
             * только отмечаем, что её надо будет вернуть. */
            scroll_restore_pending_ = true;
        }
        was_minimized = minimized;
        if (minimized) {
            /* Ничего не рисуем: окно невидимо, а любой BeginChild с
             * нулевой высотой схлопнул бы ленту и потерял прокрутку. */
            return;
        }
    }

    // Стандартное окно ImGui с заголовком и кнопками управления
    // Кнопка закрытия (×) и сворачивания (─) рисуются автоматически ImGui
    if (!ImGui::Begin("Chat", visible, flags)) {
        ImGui::End();
        /* Чат свёрнут или скрыт, но вопрос агента (ask_user) ждать не
         * должен: показываем его отдельным окном, пока не ответят.
         * Иначе поток плагина висел бы до таймаута диалога. */
        if (has_inline_prompt()) {
            ImGui::SetNextWindowSize(ImVec2(520, 0), ImGuiCond_Appearing);
            const bool open = ImGui::Begin(
                "Вопрос агента", nullptr,
                ImGuiWindowFlags_AlwaysAutoResize |
                    ImGuiWindowFlags_NoCollapse);
            if (open) render_inline_prompt();
            ImGui::End();
        }
        return;
    }

    // Dock context menu (right-click on title bar)
    if (window_manager_) {
        WindowCoordinator::renderDockMenuStatic("chat", window_manager_);
    }
    
    ImVec2 window_size = ImGui::GetWindowSize();
    ImVec2 window_pos = ImGui::GetWindowPos();

    process_pending_responses();

    static int frame_counter = 0;
    if (++frame_counter % 200 == 0) {
        cleanup_old_cache_entries();
    }

    static bool show_cache_stats = true;  // Показывать статистику кэша
    if (show_cache_stats) {
        render_cache_stats(&show_cache_stats);
    }

    /* Сбрасываем признак «лента нарисована»: если беседы нет,
     * render_message_list выйдет раньше, а ручка изменения высоты не
     * должна рисоваться над пустым окном. */
    chat_content_avail_y_ = 0.0f;
    render_message_list();

    // Agent mode selector (if plugin modes are registered)
    render_agent_mode_selector();

    // Agent mode extras (plan mode, skills, etc.)
    const float extras_start_y = ImGui::GetCursorPosY();
    bool drew_extras = false;
    if (active_agent_mode_index_ >= 0 && plugin_manager_) {
        auto modes = plugin_manager_->get_agent_modes();
        if (active_agent_mode_index_ < (int)modes.size()) {
            const auto& m = modes[active_agent_mode_index_];
            if (m.mode->render_extras) {
                ImGui::Separator();
                m.mode->render_extras(m.host, m.mode->user_data);
                drew_extras = true;
            }
        }
    }
    /* Запоминаем, сколько заняли extras: их высота входит в нижнюю
     * область, которой управляет перетаскиваемая граница. Значение
     * прошлого кадра достаточно — extras меняются не каждый кадр, а
     * ошибка на кадр незаметна. */
    measured_extras_height_ = drew_extras
        ? (ImGui::GetCursorPosY() - extras_start_y)
        : 0.0f;

    render_input_area();

    // Render RAG mini indicator AFTER all content (overlay in top-right corner)
    render_rag_mini_indicator();

    ImGui::End();
}

std::string ChatInterface::get_active_agent_mode_name() const {
    if (!plugin_manager_ || active_agent_mode_index_ < 0) return std::string();
    auto modes = plugin_manager_->get_agent_modes();
    if (active_agent_mode_index_ >= static_cast<int>(modes.size())) return std::string();
    const auto& m = modes[active_agent_mode_index_];
    if (!m.mode) return std::string();
    if (m.mode->display_name && *m.mode->display_name) return m.mode->display_name;
    if (m.mode->name && *m.mode->name) return m.mode->name;
    return std::string();
}

ChatInterface::ActiveAgentInfo ChatInterface::get_active_agent_info() const {
    ActiveAgentInfo info;
    if (!plugin_manager_ || active_agent_mode_index_ < 0) return info;

    auto modes = plugin_manager_->get_agent_modes();
    if (active_agent_mode_index_ >= static_cast<int>(modes.size())) return info;

    const auto& m = modes[active_agent_mode_index_];
    if (!m.mode) return info;

    info.active = true;
    if (m.mode->display_name && *m.mode->display_name) {
        info.display_name = m.mode->display_name;
    } else if (m.mode->name && *m.mode->name) {
        info.display_name = m.mode->name;
    } else {
        info.display_name = "Agent";
    }
    info.busy = m.mode->is_busy &&
                m.mode->is_busy(m.host, m.mode->user_data) != 0;
    if (m.mode->get_current_model) {
        char buf[256] = {0};
        m.mode->get_current_model(m.host, m.mode->user_data, buf,
                                  sizeof(buf));
        if (buf[0]) info.current_model = buf;
    }
    return info;
}

void ChatInterface::render_message_list() {
    // Высота input area = 5 строк текста + кнопки + отступы (должна совпадать с render_input_area)
    // +4px запас на рамку MessagesScroll и padding окна Chat
    float input_area_height = ImGui::GetTextLineHeight() * 5
                            + ImGui::GetStyle().FramePadding.y * 2
                            + ImGui::GetTextLineHeight()
                            + ImGui::GetStyle().ItemSpacing.y * 3
                            + ImGui::GetStyle().FramePadding.y
                            + ImGui::GetStyle().WindowPadding.y * 2
                            + ImGui::GetStyle().FrameBorderSize * 2;
    /* Перетаскиваемая граница между лентой и нижней областью (extras +
     * ввод). Общий размер окна не меняется: сколько отнято у ленты —
     * столько отдано вводу, и наоборот. Когда пользователь ещё не тянул
     * границу (input_region_height_ == 0), нижняя область считается
     * автоматически по содержимому, как раньше. */
    const float kSplitterHeight = 8.0f;
    const float total_avail = ImGui::GetContentRegionAvail().y;
    chat_content_avail_y_ = total_avail;

    float bottom_region = (input_region_height_ > 0.0f)
        ? input_region_height_
        : (input_area_height + measured_extras_height_ + kSplitterHeight);

    // Не отдаём нижней области всё окно: лента должна остаться видимой,
    // и наоборот — поле ввода не должно схлопнуться в ноль.
    const float min_messages = ImGui::GetTextLineHeight() * 3;
    const float min_bottom = ImGui::GetTextLineHeight() * 3;
    const float max_bottom = total_avail - min_messages;
    if (max_bottom > min_bottom) {
        if (bottom_region > max_bottom) bottom_region = max_bottom;
        if (bottom_region < min_bottom) bottom_region = min_bottom;
    } else {
        bottom_region = total_avail * 0.5f;
    }
    bottom_region_height_current_ = bottom_region;

    float available_height = total_avail - bottom_region;
    if (available_height < 50.0f) available_height = 50.0f;

    ImGui::BeginChild("MessagesScroll", ImVec2(0, available_height), true);

    /* Прокрутка, заказанная кнопками «В начало»/«В конец» или
     * восстановлением после сворачивания. Выполняется ЗДЕСЬ, потому что
     * SetScrollY() действует на ТЕКУЩЕЕ окно, а кнопки живут в InputArea —
   * там это прокрутило бы поле ввода. */
    if (pending_scroll_ == 1) {
        ImGui::SetScrollY(0.0f);
        pending_scroll_ = 0;
        auto_scroll_ = false;
    } else if (pending_scroll_ == 2) {
        ImGui::SetScrollY(ImGui::GetScrollMaxY());
        pending_scroll_ = 0;
        auto_scroll_ = true;
    } else if (scroll_restore_pending_) {
        /* Окно вернулось из свёрнутого состояния. Пока ImGui не
         * пересчитал содержимое, ScrollMax может быть нулевым, и любая
         * прокрутка зажмётся в 0 — то есть в тот самый «ползунок вверху»,
         * ради которого всё это и написано. Поэтому ждём кадр, в котором
         * прокручивать уже есть куда. */
        const float max_y = ImGui::GetScrollMaxY();
        const float target = (saved_scroll_y_ > max_y) ? max_y : saved_scroll_y_;
        if (max_y > 0.0f || saved_scroll_y_ <= 0.0f) {
            ImGui::SetScrollY(target);
            scroll_restore_pending_ = false;
        }
    }

    messages_scroll_y_ = ImGui::GetScrollY();

    /* Home / End внутри ленты — «в начало / в конец беседы».
     * Работает, когда фокус в дочернем окне MessagesScroll (клик по
     * ленте, Tab-навигация), и не перехватывает клавиши у поля ввода:
     * там Home/End двигают курсор, и InputTextMultiline их не отдаёт. */
    if (!ImGui::IsAnyItemActive() &&
        ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows)) {
        if (ImGui::IsKeyPressed(ImGuiKey_Home, true)) {
            ImGui::SetScrollY(0.0f);
            auto_scroll_ = false;
        } else if (ImGui::IsKeyPressed(ImGuiKey_End, true)) {
            ImGui::SetScrollY(ImGui::GetScrollMaxY());
            auto_scroll_ = true;
        }
    }

    // Пользователь прямо сейчас взаимодействует с прокруткой (колесо или
    // перетаскивание ползунка/содержимого) — в этом кадре любую
    // программную прокрутку отключаем, иначе лента борется с рукой и
    // «отскакивает» при отпускании кнопки мыши.
    const bool user_scrolling_now =
        ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) &&
        (ImGui::GetIO().MouseWheel != 0.0f ||
         ImGui::IsMouseDown(ImGuiMouseButton_Left));

    // Скролл-детекция ВНУТРИ дочернего окна MessagesScroll.
    // Автопрокрутка включена только тогда, когда лента реально у нижнего
    // края. Любое заметное отлипание от низа (даже на один кадр) её
    // выключает — иначе порог «10 px за кадр» не срабатывал при плавной
    // прокрутке, и лента «отскакивала» обратно к низу при отпускании
    // кнопки мыши.
    {
        float current_scroll_y = ImGui::GetScrollY();
        float max_scroll_y = ImGui::GetScrollMaxY();

        const bool at_bottom = (max_scroll_y <= 0.0f) ||
                               (current_scroll_y >= max_scroll_y - 10.0f);
        // Пока пользователь крутит/тянет — не включаем автопрокрутку
        // принудительно, даже если он у нижнего края: иначе SetScrollHereY
        // в этот же кадр отменит его движение.
        auto_scroll_ = at_bottom && !user_scrolling_now;
    }

    const llama_gui::core::Conversation* active_conversation = state_manager_.get_active_conversation();

    if (!active_conversation) {
        ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f), "%s", TR("chat.no_active_conversation"));
        /* Даже без беседы вопрос агента должен быть виден и отвечаем. */
        render_inline_prompt();
        ImGui::EndChild();
        return;
    }

    std::string formatted_title = TRF("chat.title", "Conversation: %s");
    size_t pos = formatted_title.find("%s");
    if (pos != std::string::npos) {
        formatted_title.replace(pos, 2, active_conversation->title);
    }
    ImGui::TextColored(ImVec4(0.8f, 0.8f, 0.8f, 1.0f), "%s", formatted_title.c_str());
    ImGui::Separator();
    ImGui::Spacing();

    static const ImVec4 USER_COLOR(0.0f, 0.5f, 1.0f, 1.0f);
    static const ImVec4 ASSISTANT_COLOR(0.0f, 0.8f, 0.0f, 1.0f);
    static const ImVec4 SYSTEM_COLOR(0.8f, 0.8f, 0.0f, 1.0f);
    static const ImVec4 DEFAULT_COLOR(0.0f, 0.0f, 0.0f, 1.0f);
    /* Прогресс агента — приглушённый, вывод инструмента — жёлтый.
     * Итоговый ответ остаётся ASSISTANT_COLOR и markdown'ом. */
    static const ImVec4 AGENT_STATUS_COLOR(0.65f, 0.65f, 0.65f, 1.0f);
    static const ImVec4 AGENT_TOOL_COLOR(0.95f, 0.82f, 0.35f, 1.0f);
    static const ImVec4 AGENT_ERROR_COLOR(1.0f, 0.4f, 0.4f, 1.0f);
    static const std::string AGENT_STATUS_ROLE = "Status";
    static const std::string AGENT_TOOL_ROLE = "Tool";
    static const std::string AGENT_ERROR_ROLE = "Error";
     static const ImVec4 AGENT_REASONING_COLOR(0.6f, 0.6f, 0.6f, 1.0f);
     static const std::string AGENT_REASONING_ROLE = "Reasoning";

    // Режим выделения действителен только для активной беседы и существующего индекса
    if (selectable_message_index_ >= 0 &&
        (selectable_conversation_id_ != active_conversation->id ||
         static_cast<size_t>(selectable_message_index_) >= active_conversation->messages.size())) {
        exit_message_select_mode();
    }

    static std::string cached_user_role, cached_assistant_role, cached_system_role;
    static bool roles_cached = false;

    message_offsets_.clear();
    if (pending_scroll_message_index_ >=
        static_cast<int>(active_conversation->messages.size())) {
        pending_scroll_message_index_ = -1;
    }

    for (size_t i = 0; i < active_conversation->messages.size(); ++i) {
        const auto& message = active_conversation->messages[i];

        /* Позиция сообщения в документе ленты. Пишется ДО BeginGroup:
         * курсор стоит на верхней границе сообщения, и ScrollTarget,
         * выставленный SetScrollHereY ниже, целится именно сюда. */
        message_offsets_.push_back(
            ImGui::GetCursorScreenPos().y - ImGui::GetWindowPos().y +
            ImGui::GetScrollY());

        /* У каждого сообщения свой ID-скоуп. MarkdownRenderer сбрасывает
         * счётчик блоков на каждый render(), поэтому code-блоки разных
         * сообщений получали одинаковые ##codeblk_0 и ImGui ругался на
         * дубли ID. PushID(i) делает их уникальными, не меняя разметку. */
        ImGui::PushID(static_cast<int>(i));

        const ImVec4& message_color = (message.role == "user") ? USER_COLOR :
                                       (message.role == "assistant") ? ASSISTANT_COLOR :
                                       (message.role == "system") ? SYSTEM_COLOR :
                                       (message.role == "agent-status") ? AGENT_STATUS_COLOR :
                                       (message.role == "agent-tool") ? AGENT_TOOL_COLOR :
                                       (message.role == "agent-error") ? AGENT_ERROR_COLOR :
                                       (message.role == "agent-reasoning") ? AGENT_REASONING_COLOR :
                                       DEFAULT_COLOR;

        ImGui::BeginGroup();

        if (!roles_cached) {
            cached_user_role = TRF("message.user", "User");
            cached_assistant_role = TRF("message.assistant", "Assistant");
            cached_system_role = TRF("message.system", "System");
            roles_cached = true;
        }

        const std::string& role_text = (message.role == "user") ? cached_user_role :
                                       (message.role == "assistant") ? cached_assistant_role :
                                       (message.role == "system") ? cached_system_role :
                                       (message.role == "agent-status") ? AGENT_STATUS_ROLE :
                                       (message.role == "agent-tool") ? AGENT_TOOL_ROLE :
                                       (message.role == "agent-error") ? AGENT_ERROR_ROLE :
                                       (message.role == "agent-reasoning") ? AGENT_REASONING_ROLE :
                                       message.role;

        ImGui::TextColored(message_color, "%s:", role_text.c_str());

        const bool in_select_mode = (static_cast<int>(i) == selectable_message_index_);
        bool render_as_selectable = in_select_mode;

        if (in_select_mode) {
            // Кнопка выхода из режима выделения на строке заголовка сообщения
            ImGui::SameLine();
            float close_btn_w = ImGui::CalcTextSize("×").x + ImGui::GetStyle().FramePadding.x * 2;
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - close_btn_w);
            if (ImGui::SmallButton(("×##exit_select_" + std::to_string(i)).c_str())) {
                // Выходим ДО рендера поля: буфер будет очищен, поэтому в этом кадре
                // рисуем обычный TextWrapped, а не InputTextMultiline с пустым буфером
                exit_message_select_mode();
                render_as_selectable = false;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", TRF("chat.exit_select_mode", "Exit selection mode"));
            }
        }

        if (render_as_selectable) {
            // Readonly InputTextMultiline: выделение мышью и Ctrl+C работают нативно.
            // Экземпляр существует максимум один — нагрузка сопоставима с TextWrapped.
            float wrap_width = ImGui::GetContentRegionAvail().x;
            float text_height = ImGui::CalcTextSize(selectable_buffer_.data(), nullptr, false, wrap_width).y
                              + ImGui::GetStyle().FramePadding.y * 2;
            if (selectable_focus_requested_) {
                ImGui::SetKeyboardFocusHere();
                selectable_focus_requested_ = false;
            }
            ImGui::PushStyleColor(ImGuiCol_Text, message_color);
            ImGui::InputTextMultiline(
                ("##msg_select_" + std::to_string(i)).c_str(),
                selectable_buffer_.data(),
                selectable_buffer_.size(),
                ImVec2(wrap_width, text_height),
                ImGuiInputTextFlags_ReadOnly | ImGuiInputTextFlags_WordWrap |
                ImGuiInputTextFlags_NoHorizontalScroll);
            ImGui::PopStyleColor();

            // Состояние поля фиксируем ДО меню: после EndPopup LastItemData
            // указывает на последний пункт меню, а не на поле
            const ImGuiID sel_id = ImGui::GetItemID();
            const bool sel_field_active = ImGui::IsItemActive();

            // Контекстное меню с ПРЯМЫМ копированием выделения из состояния поля —
            // без эмуляции клавиш. Выделение читается даже у неактивного поля.
            if (sel_id != 0 && ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                ImGui::OpenPopup("##msg_select_menu");
            }

            // Выход по Esc — только когда контекстное меню не открыто
            if (sel_field_active && !ImGui::IsPopupOpen("##msg_select_menu") &&
                ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                exit_message_select_mode();
            }

            if (ImGui::BeginPopup("##msg_select_menu")) {
                ImGuiInputTextState* sel_state = ImGui::GetInputTextState(sel_id);
                const bool has_selection = sel_state && sel_state->HasSelection();

                if (ImGui::MenuItem(TRF("context.copy", "Copy"), "Ctrl+C", false, has_selection)) {
                    int sel_s = sel_state->GetSelectionStart();
                    int sel_e = sel_state->GetSelectionEnd();
                    if (sel_s > sel_e) { int t = sel_s; sel_s = sel_e; sel_e = t; }
                    std::string selected_text(selectable_buffer_.data() + sel_s,
                                              static_cast<size_t>(sel_e - sel_s));
                    ImGui::SetClipboardText(selected_text.c_str());
                    ImGui::CloseCurrentPopup();
                }
                if (ImGui::MenuItem(TRF("chat.copy_message", "Copy Entire Message"))) {
                    ImGui::SetClipboardText(message.content.c_str());
                    ImGui::CloseCurrentPopup();
                }
                if (ImGui::MenuItem(TRF("context.select_all", "Select All"), "Ctrl+A")) {
                    if (sel_state) sel_state->SelectAll();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::Separator();
                if (ImGui::MenuItem(TRF("chat.exit_select_mode", "Exit selection mode (Esc)"))) {
                    ImGui::CloseCurrentPopup();
                    exit_message_select_mode();
                }
                ImGui::EndPopup();
            }

            // ВАЖНО: пока меню открыто, поле НЕ активируем — активация вызывает
            // FocusWindow() на окне чата, а фокус вне попапа закрывает его
            // (меню «мелькает»). Активность возвращаем полю ПОСЛЕ закрытия меню:
            // TryToPreserveState восстанавливает курсор и выделение, выделение
            // снова видно, работают нативные Ctrl+C / Ctrl+A.
            const bool menu_open_now = ImGui::IsPopupOpen("##msg_select_menu");
            if (select_menu_open_prev_ && !menu_open_now && selectable_message_index_ >= 0 &&
                !selectable_focus_requested_) {
                GImGui->NavNextActivateId = sel_id;
                GImGui->NavNextActivateFlags = ImGuiActivateFlags_TryToPreserveState;
            }
            select_menu_open_prev_ = menu_open_now;
        } else {
            // Рендеринг текста сообщения
            if (message.role == "agent-image") {
                /* Сгенерированное изображение: content — JSON
                 * {"path","caption"}. Путь показывается текстом, если
                 * файл не прочитался (WebP stb_image не умеет, файл мог
                 * быть удалён). */
                std::string path;
                std::string caption;
                if (chat_image_message::decode(message.content, path, caption)) {
                    int image_w = 0;
                    int image_h = 0;
                    const ImTextureID tex =
                        g_chat_image_cache.texture(path, image_w, image_h);
                    if (tex != 0 && image_w > 0 && image_h > 0) {
                        const float avail = ImGui::GetContentRegionAvail().x;
                        const float scale = std::min(
                            1.0f, avail / static_cast<float>(image_w));
                        ImGui::Image(tex, ImVec2(image_w * scale, image_h * scale));
                    } else {
                        ImGui::TextDisabled("[image] %s", path.c_str());
                    }
                    if (!caption.empty()) {
                        ImGui::PushTextWrapPos(0.0f);
                        ImGui::TextWrapped("%s", caption.c_str());
                        ImGui::PopTextWrapPos();
                    }
                } else {
                    ImGui::TextWrapped("%s", message.content.c_str());
                }
            } else if (message.role == "assistant" || message.role == "agent-tool") {
                // Для ассистента и вывода инструмента — markdown с
                // подсветкой кода и thinking-блоками.
                ImGui::BeginGroup();
                MarkdownRenderer::instance().render_with_thinking(
                    message.content, message_color);
                ImGui::EndGroup();
            } else if (message.role == "agent-reasoning") {
                // Рассуждения модели: серым, сворачиваемым блоком.
                ImGui::PushStyleColor(ImGuiCol_Text, AGENT_REASONING_COLOR);
                std::string hid = "Reasoning##" + std::to_string(i);
                if (ImGui::CollapsingHeader(hid.c_str())) {
                    MarkdownRenderer::instance().render_with_thinking(
                        message.content, AGENT_REASONING_COLOR);
                }
                ImGui::PopStyleColor();
            } else {
                // Для user/system — обычный TextWrapped
                ImGui::PushTextWrapPos(0.0f);
                ImGui::PushStyleColor(ImGuiCol_Text, message_color);
                ImGui::TextWrapped("%s", message.content.c_str());
                ImGui::PopStyleColor();
                ImGui::PopTextWrapPos();
            }
        }

        // Контекстное меню + Ctrl+C для копирования
        if (!in_select_mode) {
            // Для ассистентских сообщений: проверяем hover по группе
            bool msg_hovered = false;
            if (message.role == "assistant" || message.role == "agent-tool") {
                // Group rect доступен через GetItemRect — после EndGroup
                ImVec2 r_min = ImGui::GetItemRectMin();
                ImVec2 r_max = ImGui::GetItemRectMax();
                ImVec2 mouse = ImGui::GetIO().MousePos;
                msg_hovered = (mouse.x >= r_min.x && mouse.x <= r_max.x &&
                               mouse.y >= r_min.y && mouse.y <= r_max.y);
            } else {
                msg_hovered = ImGui::IsItemHovered();
            }
            if (msg_hovered) {
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    ImGui::OpenPopup(("copy_menu_" + std::to_string(i)).c_str());
                }
                if (ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_C)) {
                    ImGui::SetClipboardText(message.content.c_str());
                }
            }
        }

        if (!in_select_mode && ImGui::BeginPopup(("copy_menu_" + std::to_string(i)).c_str())) {
            if (ImGui::MenuItem(TRF("chat.copy_message", "Copy Entire Message"), "Ctrl+C")) {
                ImGui::SetClipboardText(message.content.c_str());
            }
            if (ImGui::MenuItem(TRF("chat.select_text", "Select Text"))) {
                selectable_buffer_.assign(message.content.begin(), message.content.end());
                selectable_buffer_.push_back('\0');
                selectable_conversation_id_ = active_conversation->id;
                selectable_message_index_ = static_cast<int>(i);
                selectable_focus_requested_ = true;
            }
            ImGui::EndPopup();
        }

        ImGui::EndGroup();
        ImGui::PopID();

        /* Заказанный переход к сообщению (кнопка/хоткей «предыдущее
         * сообщение пользователя»). После EndGroup CursorPosPrevLine —
         * верхняя граница именно этого сообщения, поэтому 0.0f даёт
         * выравнивание по верху, а не по концу текста. */
        if (pending_scroll_message_index_ == static_cast<int>(i)) {
            ImGui::SetScrollHereY(0.0f);
            pending_scroll_message_index_ = -1;
            auto_scroll_ = false;
        }

        ImGui::Spacing();
        ImGui::Spacing();
    }

    if (auto_scroll_ && !has_inline_prompt() && !user_scrolling_now) {
        // Автопркрутка только если пользователь уже у низа (чтобы не дёргало).
        // Порог согласован с детекцией выше (10 px): иначе в зоне 10–100 px
        // от низа лента «дёргалась» бы к концу при каждом кадре.
        // Когда активен вопрос агента, прокрутка к последнему сообщению
        // уводила бы форму за нижний край — её держит отдельный вызов после
        // render_inline_prompt().
        float scroll_pos = ImGui::GetScrollY();
        float scroll_max = ImGui::GetScrollMaxY();
        if (scroll_max <= 0.0f || scroll_pos >= scroll_max - 10.0f) {
            ImGui::SetScrollHereY(1.0f);
        }
    }

    /* Агент-плагин не пользуется хостовым стримингом: пока он работает,
     * streaming_active_ ложно, и в ленте не появлялось ни строчки — со
     * стороны это выглядело как «запрос ушёл в никуда». Показываем тот же
     * индикатор ожидания, что и при обычной генерации, по признаку is_busy. */
    const ActiveAgentInfo agent_info = get_active_agent_info();
    const bool agent_busy = !streaming_active_ && agent_info.active && agent_info.busy;
    const std::string& agent_name = agent_info.display_name;

    if (streaming_active_) {
        ImGui::BeginGroup();

        if (current_stream_content_.empty()) {
            ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f), "%s", TRF("message.processing", "Processing request..."));
            ImGui::SameLine();

            static float dots_time = 0.0f;
            dots_time += ImGui::GetIO().DeltaTime;
            int dots = static_cast<int>(dots_time * 2.0f) % 3;
            ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f), "%.*s", dots + 1, "...");
        } else {
            ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f), "%s", TRF("message.generating", "Assistant (generating):"));
            ImGui::SameLine();

            static float dots_time = 0.0f;
            dots_time += ImGui::GetIO().DeltaTime;
            int dots = static_cast<int>(dots_time * 2.0f) % 3;
            ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f), "%.*s", dots + 1, "...");

            static std::string stream_display_buffer;
            stream_display_buffer = current_stream_content_;
            const size_t max_display_length = 10000;
            if (stream_display_buffer.length() > max_display_length) {
                stream_display_buffer = stream_display_buffer.substr(0, max_display_length) + "...";
            }

            // Markdown-рендеринг для стримингового контента
            MarkdownRenderer::instance().render(
                stream_display_buffer, ImVec4(0.0f, 0.8f, 0.0f, 1.0f));
        }

        ImGui::EndGroup();

        // Принудительная прокрутка вниз при каждом кадре стриминга.
        // Пока пользователь сам крутит ленту — не перебиваем его движение.
        if (!user_scrolling_now) ImGui::SetScrollHereY(1.0f);
    } else if (agent_busy) {
        ImGui::BeginGroup();

        ImGui::TextColored(AGENT_STATUS_COLOR, "⏳ %s: %s",
                           agent_name.c_str(),
                           TRF("message.processing", "Processing request..."));
        ImGui::SameLine();

        static float agent_dots_time = 0.0f;
        agent_dots_time += ImGui::GetIO().DeltaTime;
        int dots = static_cast<int>(agent_dots_time * 2.0f) % 3;
        ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f), "%.*s", dots + 1, "...");

        ImGui::EndGroup();

        /* Пока человек у низа ленты — держим индикатор в поле зрения.
         * Если он сам ушёл выше, не дёргаем прокрутку (auto_scroll_).
         * Когда активен вопрос агента (форма выбора ответа), индикатор
         * «размышляет» не должен уводить прокрутку выше формы: иначе
         * форма уезжает за нижний край и «прячется» при отпускании мыши. */
        if (auto_scroll_ && !has_inline_prompt() && !user_scrolling_now) ImGui::SetScrollHereY(1.0f);
    }

    /* Вопрос агента (ask_user) живёт в ленте, а не в модальном окне:
     * варианты-кнопки и поле своего ответа видны в контексте беседы. */
    render_inline_prompt();
    /* Держим саму форму в поле зрения, пока пользователь у низа ленты:
     * иначе автопрокрутка к последнему сообщению/индикатору оставляла
     * форму ниже видимой области, и она «отскакивала» при перемотке. */
    if (has_inline_prompt() && auto_scroll_ && !user_scrolling_now) {
        ImGui::SetScrollHereY(1.0f);
    }

    /* Запоминаем позицию для восстановления после сворачивания окна.
     * Делается ПОСЛЕДНИМ, чтобы в saved_scroll_y_ попало то, что
     * человек видит сейчас, а не промежуточное значение. */
    saved_scroll_y_ = ImGui::GetScrollY();

    ImGui::EndChild();
}

void ChatInterface::exit_message_select_mode() {
    selectable_message_index_ = -1;
    selectable_conversation_id_.clear();
    selectable_buffer_.clear();
    selectable_buffer_.shrink_to_fit();
    selectable_focus_requested_ = false;
    select_menu_open_prev_ = false;
}

void ChatInterface::render_typing_indicator() {
    ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f), "Assistant: ");
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(0.0f, 0.8f, 0.0f, 1.0f), "%s", current_stream_content_.c_str());
    ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f), "█");
}

void ChatInterface::render_performance_metrics() {
    // Render metrics in a single compact line
    if (current_metrics_.is_measuring) {
        ImGui::TextColored(ImVec4(0.8f, 0.8f, 0.0f, 1.0f),
                          TRF("performance.generating_short", "Generating: %d tok | %.1f tok/s | %ds | Context: %d/%d"),
                          current_metrics_.tokens_generated,
                          current_metrics_.tokens_per_second,
                          static_cast<int>(current_metrics_.response_time_seconds),
                          current_metrics_.context_used + current_metrics_.tokens_generated,
                          current_metrics_.total_context);
    } else if (current_metrics_.response_time_seconds > 0) {
        if (current_metrics_.total_context > 0) {
            ImGui::TextColored(ImVec4(0.6f, 0.8f, 0.6f, 1.0f),
                              TRF("performance.completed_short", "✓ %d tok | %.1f tok/s | %ds | Context: %d/%d"),
                              current_metrics_.tokens_generated,
                              current_metrics_.tokens_per_second,
                              static_cast<int>(current_metrics_.response_time_seconds),
                              current_metrics_.context_used,
                              current_metrics_.total_context);
        } else {
            ImGui::TextColored(ImVec4(0.6f, 0.8f, 0.6f, 1.0f),
                               TRF("performance.completed_short_noctx", "✓ %d tok | %.1f tok/s | %ds | Context: %d"),
                               current_metrics_.tokens_generated,
                               current_metrics_.tokens_per_second,
                               static_cast<int>(current_metrics_.response_time_seconds),
                               current_metrics_.context_used);
        }
        // Расход облачного провайдера (USD)
        if (settings_.cloud_provider().enabled &&
            (cache_stats_.last_cost_usd > 0 || cache_stats_.total_cost_usd > 0)) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.7f, 0.9f, 1.0f, 1.0f),
                               " | Cost: $%.4f (session: $%.4f)",
                               cache_stats_.last_cost_usd, cache_stats_.total_cost_usd);
        }
    }
}

/*
 * Сводка по моделям за сессию. Свёрнута по умолчанию: в заголовке видны
 * число моделей и итоговая стоимость, таблица раскрывается по клику.
 *
 * «+ ?» в стоимости и «~» у модели — не украшение: провайдер мог не
 * прислать usage или цену, и выдавать оценку за измерение нельзя.
 */
void ChatInterface::render_model_usage_summary() {
    auto& ledger = llama_gui::core::ModelUsageLedger::instance();
    const auto summary = ledger.summary_by_model();
    if (summary.empty()) return;

    char header[192];
    std::snprintf(header, sizeof(header),
                  "Модели за сессию: %d, $%.4f##model_usage",
                  static_cast<int>(summary.size()), ledger.session_cost_usd());

    ImGui::Spacing();
    if (!ImGui::CollapsingHeader(header)) return;

    if (ImGui::BeginTable("##model_usage_table", 5,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Модель", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("Вызовы", ImGuiTableColumnFlags_WidthFixed, 60.0f);
        ImGui::TableSetupColumn("Токены вход/выход",
                                ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::TableSetupColumn("Время", ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableSetupColumn("Стоимость",
                                ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableHeadersRow();

        for (const auto& s : summary) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("%s", s.model.empty() ? s.provider.c_str()
                                             : s.model.c_str());
            if (s.any_estimated) {
                ImGui::SameLine();
                ImGui::TextDisabled("~");
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip(
                        "Часть токенов — оценка: провайдер не прислал usage");
                }
            }
            ImGui::TableNextColumn();
            ImGui::Text("%d", s.calls);
            ImGui::TableNextColumn();
            ImGui::Text("%lld / %lld", s.prompt_tokens, s.completion_tokens);
            ImGui::TableNextColumn();
            ImGui::Text("%.1fs", s.seconds);
            ImGui::TableNextColumn();
            ImGui::Text("$%.4f%s", s.cost_usd,
                        s.any_unknown_price ? " + ?" : "");
            if (s.any_unknown_price && ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "Часть вызовов без известной цены: итог неполный");
            }
        }
        ImGui::EndTable();
    }

    if (ImGui::SmallButton("Очистить журнал моделей##clear_model_usage")) {
        ledger.clear();
    }
}

void ChatInterface::render_cache_stats(bool* visible) {
    if (!visible || !*visible) return;
    
    // Показываем статистику только если были запросы
    if (cache_stats_.total_requests == 0) return;
    
    ImGui::Separator();
    
    // Заголовок с кнопкой закрытия
    if (ImGui::Button("×", ImVec2(20, 0))) {
        *visible = false;
    }
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(0.9f, 0.9f, 0.3f, 1.0f), "Cache Statistics");
    
    ImGui::SameLine();
    if (ImGui::Button("Reset", ImVec2(50, 0))) {
        reset_cache_stats();
    }
    
    // Основная статистика
    ImGui::Separator();
    
    // Процент попаданий в кэш
    double hit_rate = cache_stats_.get_cache_hit_rate();
    ImGui::Text("Cache Hit Rate: %.1f%%", hit_rate);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Percentage of requests served from cache");
    }
    
    // Экономия токенов
    double savings_rate = cache_stats_.get_token_savings_rate();
    ImGui::Text("Token Savings: %.1f%%", savings_rate);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Percentage of tokens saved by caching");
    }
    
    // Детальная статистика
    ImGui::Separator();
    ImGui::Text("Total Requests: %d", cache_stats_.total_requests);
    ImGui::SameLine();
    ImGui::Text(" | Prompt Cache: %d", cache_stats_.prompt_cache_hits);
    ImGui::SameLine();
    ImGui::Text(" | RAG Cache: %d", cache_stats_.rag_cache_hits);
    
    ImGui::Text("Tokens Generated: %d", cache_stats_.total_tokens_generated);
    ImGui::SameLine();
    ImGui::Text(" | Saved: %d", cache_stats_.total_tokens_saved);
    
    // Расход денег (облачный провайдер)
    if (settings_.cloud_provider().enabled) {
        ImGui::Separator();
        ImGui::TextColored(ImVec4(0.7f, 0.9f, 1.0f, 1.0f), "Cost (session): $%.4f", cache_stats_.total_cost_usd);
        ImGui::SameLine();
        ImGui::Text(" | Last: $%.4f", cache_stats_.last_cost_usd);
        if (cache_stats_.last_prompt_tokens > 0 || cache_stats_.last_completion_tokens > 0) {
            ImGui::Text("Last request tokens: in=%d out=%d (total %d)",
                        cache_stats_.last_prompt_tokens,
                        cache_stats_.last_completion_tokens,
                        cache_stats_.last_prompt_tokens + cache_stats_.last_completion_tokens);
        }
    }

    // Время сессии
    auto now = std::chrono::steady_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::minutes>(now - cache_stats_.session_start);
    ImGui::Text("Session Duration: %d min", static_cast<int>(duration.count()));
    
    ImGui::Separator();
}

void ChatInterface::render_rag_mini_indicator() {
    if (!rag_interface_ || !rag_enabled_) return;

    bool is_indexing = rag_interface_->is_indexing();
    float progress = rag_interface_->get_indexing_progress();
    llama_gui::core::IndexingPhase phase = rag_interface_->get_indexing_phase();

    if (!is_indexing && phase != llama_gui::core::IndexingPhase::Complete &&
        phase != llama_gui::core::IndexingPhase::Error) {
        return;
    }

    // Get chat window position for anchoring
    ImVec2 chat_pos = ImGui::GetWindowPos();
    ImVec2 chat_size = ImGui::GetWindowSize();

    float indicator_width = 180.0f;
    float indicator_height = 28.0f;

    // Position in top-right corner of chat window
    ImGui::SetNextWindowPos(ImVec2(
        chat_pos.x + chat_size.x - indicator_width - 8,
        chat_pos.y + 32  // Below title bar
    ), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(indicator_width, indicator_height), ImGuiCond_Always);

    ImGuiWindowFlags win_flags =
        ImGuiWindowFlags_NoDecoration |
        ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoFocusOnAppearing |
        ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoMove;

    if (ImGui::Begin("##rag_mini", nullptr, win_flags)) {
        if (is_indexing) {
            const char* phase_text = "";
            switch (phase) {
                case llama_gui::core::IndexingPhase::Parsing:   phase_text = "PARSE"; break;
                case llama_gui::core::IndexingPhase::Chunking:  phase_text = "CHUNK"; break;
                case llama_gui::core::IndexingPhase::Embedding: phase_text = "EMBED"; break;
                case llama_gui::core::IndexingPhase::Saving:    phase_text = "SAVE"; break;
                default: phase_text = "RAG"; break;
            }

            char label[64];
            snprintf(label, sizeof(label), "%s %d%%", phase_text, static_cast<int>(progress * 100));
            ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.15f, 0.3f, 0.5f, 0.8f));
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(0.2f, 0.7f, 1.0f, 0.9f));
            ImGui::ProgressBar(progress, ImVec2(-1, 0), label);
            ImGui::PopStyleColor(2);
        } else if (phase == llama_gui::core::IndexingPhase::Complete) {
            ImGui::TextColored(ImVec4(0.3f, 1.0f, 0.3f, 1.0f), "RAG Index Ready");
        } else if (phase == llama_gui::core::IndexingPhase::Error) {
            ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f), "RAG Index Error");
        }
    }
    ImGui::End();
}

void ChatInterface::scroll_to_bottom() {
    /* Запрос, а не прямой вызов ImGui: этот метод зовут из
     * process_pending_responses() и из потока стриминга, где текущее окно —
     * InputArea или вообще не окно чата. SetScrollHereY() там прокрутил бы
     * поле ввода (или ничего), а не ленту сообщений. Запрос забирает
     * render_message_list(), у которого MessagesScroll — текущее окно. */
    pending_scroll_ = 2;
    auto_scroll_ = true;
}

void ChatInterface::scroll_to_top() {
    pending_scroll_ = 1;
    auto_scroll_ = false;
    /* Пока пользователь читает начало, автопрокрутка не должна его
     * возвращать вниз на следующем же кадре. */
}

void ChatInterface::recall_previous_user_message() {
    /* Восстановление отправленного сообщения в поле ввода.
     *
     * Первое нажатие — самое свежее сообщение пользователя, каждое
     * следующее — на одно более раннее, так листается вся беседа.
     * Раньше эта кнопка прокручивала ленту: то же действие, но человек
     * чаще хочет ПОВТОРИТЬ/поправить текст, а не перечитать его.
     *
     * Индекс запоминается в recalled_user_message_index_: иначе
     * «предыдущее» пришлось бы угадывать по содержимому поля, а
     * отредактированный текст уже не совпал бы с сообщением в истории. */
    const llama_gui::core::Conversation* conv =
        state_manager_.get_active_conversation();
    if (!conv) return;

    /* Смена беседы начинает листание заново. */
    if (recalled_conversation_id_ != conv->id) {
        recalled_conversation_id_ = conv->id;
        recalled_user_message_index_ = -1;
    }

    /* Индексы пользовательских сообщений, от новых к старым. */
    std::vector<int> user_indices;
    for (int i = static_cast<int>(conv->messages.size()) - 1; i >= 0; --i) {
        if (conv->messages[i].role == "user") user_indices.push_back(i);
    }
    if (user_indices.empty()) return;

    int pos = -1;
    if (recalled_user_message_index_ >= 0) {
        for (size_t k = 0; k < user_indices.size(); ++k) {
            if (user_indices[k] == recalled_user_message_index_) {
                pos = static_cast<int>(k);
                break;
            }
        }
    }

    /* pos < 0 — ещё ничего не восстановлено: начинаем с самого свежего.
     * Иначе — на одно сообщение раньше; на первом остаёмся (без
     * зацикливания, чтобы было видно, что дошли до начала). */
    int next = (pos < 0) ? 0 : pos + 1;
    if (next >= static_cast<int>(user_indices.size())) {
        next = static_cast<int>(user_indices.size()) - 1;
    }

    const int message_index = user_indices[static_cast<size_t>(next)];
    recalled_user_message_index_ = message_index;
    set_input_text(conv->messages[message_index].content);
    recall_focus_requested_ = true;
}

} // namespace ui
} // namespace llama_gui

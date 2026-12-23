#include "headless_browser_panel.h"

#include <imgui.h>
#include <headless_browser/headless_browser.h>

#include "chat_interface.h"
#include "../include/ui/localization_manager.h"

namespace llama_gui {
namespace ui {

HeadlessBrowserPanel::HeadlessBrowserPanel() {
    std::strncpy(browser_path_, "chromium", sizeof(browser_path_) - 1);
    std::strncpy(screenshot_path_, "headless_screenshot.png",
                 sizeof(screenshot_path_) - 1);
}

HeadlessBrowserPanel::~HeadlessBrowserPanel() = default;

void HeadlessBrowserPanel::do_render() {
    std::string url = url_;
    if (url.empty()) {
        status_ = TRF("headless.enter_url", "Enter URL to render.");
        return;
    }

    headless_browser::RenderOptions opts;
    opts.browser_path = browser_path_;
    if (user_agent_[0] != '\0') opts.user_agent = user_agent_;
    opts.timeout_ms = timeout_ms_;
    opts.virtual_time_budget_ms = virtual_time_budget_ms_;

    if (!headless_browser::available(opts)) {
        char buf[512];
        snprintf(buf, sizeof(buf),
                 TRF("headless.browser_not_found",
                     "Browser not found: %s. Install chromium and set path."),
                 opts.browser_path.c_str());
        error_ = buf;
        status_ = error_;
        have_result_ = false;
        return;
    }

    std::string err;
    std::string dom = headless_browser::render_dom(url, opts, &err);
    if (dom.empty()) {
        char buf[512];
        snprintf(buf, sizeof(buf),
                 TRF("headless.render_error", "Render error: %s"), err.c_str());
        error_ = buf;
        status_ = error_;
        have_result_ = false;
        return;
    }

    result_ = dom;
    result_buf_.assign(dom.begin(), dom.end());
    result_buf_.push_back('\0');
    have_result_ = true;
    {
        char buf[512];
        snprintf(buf, sizeof(buf),
                 TRF("headless.dom_received", "DOM received (%zu bytes)."),
                 dom.size());
        status_ = buf;
    }
}

void HeadlessBrowserPanel::do_screenshot() {
    std::string url = url_;
    if (url.empty()) {
        status_ = TRF("headless.enter_url_screenshot",
                      "Enter URL for screenshot.");
        return;
    }

    headless_browser::RenderOptions opts;
    opts.browser_path = browser_path_;
    if (user_agent_[0] != '\0') opts.user_agent = user_agent_;
    opts.timeout_ms = timeout_ms_;

    if (!headless_browser::available(opts)) {
        char buf[512];
        snprintf(buf, sizeof(buf),
                 TRF("headless.browser_not_found",
                     "Browser not found: %s. Install chromium and set path."),
                 opts.browser_path.c_str());
        error_ = buf;
        status_ = error_;
        return;
    }

    std::string err;
    if (headless_browser::screenshot(url, screenshot_path_, opts, &err)) {
        char buf[512];
        snprintf(buf, sizeof(buf),
                 TRF("headless.screenshot_saved", "Screenshot saved: %s"),
                 screenshot_path_);
        status_ = buf;
    } else {
        char buf[512];
        snprintf(buf, sizeof(buf),
                 TRF("headless.screenshot_error", "Screenshot error: %s"),
                 err.c_str());
        error_ = buf;
        status_ = error_;
    }
}

void HeadlessBrowserPanel::render(bool* p_open) {
    if (!ImGui::Begin(TR("headless.title"), p_open)) {
        ImGui::End();
        return;
    }

    ImGui::TextWrapped("%s", TR("headless.desc"));
    ImGui::Separator();

    ImGui::InputText(TR("headless.url"), url_, sizeof(url_));
    ImGui::InputText(TR("headless.browser_path"), browser_path_,
                     sizeof(browser_path_));
    ImGui::InputText(TR("headless.user_agent"), user_agent_,
                     sizeof(user_agent_));
    ImGui::InputInt(TR("headless.timeout_ms"), &timeout_ms_);
    ImGui::InputInt(TR("headless.virtual_time_budget"),
                    &virtual_time_budget_ms_);

    if (ImGui::Button(TR("headless.render_dom"))) do_render();
    ImGui::SameLine();
    if (ImGui::Button(TR("headless.screenshot"))) do_screenshot();

    ImGui::InputText(TR("headless.screenshot_path"), screenshot_path_,
                     sizeof(screenshot_path_));

    if (!status_.empty()) {
        ImGui::TextWrapped("%s", status_.c_str());
    }
    ImGui::Separator();

    // Область вывода: read-only multiline с переносом строк и поддержкой
    // выделения текста мышью и копирования. Конфигурация максимально
    // приближена к чат-вводу (chat_interface_input.cpp), где InputTextMultiline
    // уже корректно работает с мышью в этом приложении: те же флаги
    // (WordWrap, NoHorizontalScroll, CallbackAlways, AllowTabInput) + ReadOnly.
    // Встроенное меню InputText (правый клик → Copy) копирует выделенный
    // фрагмент, плюс работает Ctrl+C.
    if (have_result_ && !result_buf_.empty()) {
        // Явная ширина (как в чат-вводе): InputTextMultiline с width=0 в этом
        // контексте не растягивается и рендерится крошечным, из-за чего в него
        // нельзя кликнуть/выделить текст.
        const float avail_w = ImGui::GetContentRegionAvail().x;
        ImGui::InputTextMultiline(
            "##hb_result",
            result_buf_.data(),
            result_buf_.size(),
            ImVec2(avail_w, -30),
            ImGuiInputTextFlags_ReadOnly |
            ImGuiInputTextFlags_NoHorizontalScroll |
            ImGuiInputTextFlags_WordWrap |
            ImGuiInputTextFlags_AllowTabInput |
            ImGuiInputTextFlags_CallbackAlways,
            [](ImGuiInputTextCallbackData*) { return 0; });
    } else {
        ImGui::BeginChild("##hb_result_empty", ImVec2(0, -30), true);
        ImGui::TextDisabled("%s", TR("headless.empty_dom"));
        ImGui::EndChild();
    }

    if (ImGui::Button(TR("headless.send_to_chat")) && have_result_ && chat_) {
        chat_->set_input_text(result_);
        chat_->focus_input();
    }
    ImGui::SameLine();
    if (ImGui::Button(TR("headless.copy")) && have_result_) {
        ImGui::SetClipboardText(result_.c_str());
    }

    ImGui::End();
}

} // namespace ui
} // namespace llama_gui

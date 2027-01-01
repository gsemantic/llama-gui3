#pragma once

#include "../core/settings.h"
#include "../core/env_manager.h"
#include <imgui.h>
#include <string>
#include <functional>

namespace llama_gui {
namespace ui {

class WebSearchSettingsDialog {
public:
    explicit WebSearchSettingsDialog(llama_gui::core::Settings& settings);
    ~WebSearchSettingsDialog() = default;

    void open();
    void close();
    bool is_open() const { return is_open_; }
    void render();
    bool* open_flag() { return &is_open_; }

private:
    void load_from_env();
    void save_to_env();

    llama_gui::core::Settings& settings_;
    bool is_open_ = false;
    bool loaded_ = false;

    char provider_buf_[64] = "duckduckgo_html";
    char google_key_buf_[512] = "";
    char google_cx_buf_[256] = "";
    char brave_key_buf_[512] = "";
    char bing_key_buf_[512] = "";
    char serpapi_key_buf_[512] = "";
    char yandex_key_buf_[512] = "";
    char yandex_folder_buf_[256] = "";
    char searxng_url_buf_[512] = "";
    bool show_keys_ = false;
};

} // namespace ui
} // namespace llama_gui
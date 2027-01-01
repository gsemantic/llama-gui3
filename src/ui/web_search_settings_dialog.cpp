#include "../include/ui/web_search_settings_dialog.h"
#include "../include/core/env_manager.h"
#include <cstring>
#include <imgui.h>

namespace llama_gui {
namespace ui {

WebSearchSettingsDialog::WebSearchSettingsDialog(llama_gui::core::Settings& settings)
    : settings_(settings) {}

void WebSearchSettingsDialog::open() {
    if (!loaded_) load_from_env();
    loaded_ = true;
    is_open_ = true;
}

void WebSearchSettingsDialog::close() {
    is_open_ = false;
}

void WebSearchSettingsDialog::load_from_env() {
    const std::string dir = settings_.get_profiles_directory();
    auto get = [&](const char* key, char* buf, size_t sz) {
        std::string v = llama_gui::core::EnvManager::read_key(key, dir);
        if (!v.empty()) {
            std::strncpy(buf, v.c_str(), sz - 1);
            buf[sz - 1] = '\0';
        }
    };
    // provider
    std::string p = llama_gui::core::EnvManager::read_key("LLAMA_GUI_SEARCH_PROVIDER", dir);
    if (!p.empty()) {
        std::strncpy(provider_buf_, p.c_str(), sizeof(provider_buf_) - 1);
        provider_buf_[sizeof(provider_buf_) - 1] = '\0';
    }
    get("GOOGLE_CSE_API_KEY", google_key_buf_, sizeof(google_key_buf_));
    get("GOOGLE_CSE_CX", google_cx_buf_, sizeof(google_cx_buf_));
    get("BRAVE_API_KEY", brave_key_buf_, sizeof(brave_key_buf_));
    get("BING_API_KEY", bing_key_buf_, sizeof(bing_key_buf_));
    get("SERPAPI_API_KEY", serpapi_key_buf_, sizeof(serpapi_key_buf_));
    get("YANDEX_API_KEY", yandex_key_buf_, sizeof(yandex_key_buf_));
    get("YANDEX_FOLDER_ID", yandex_folder_buf_, sizeof(yandex_folder_buf_));
    get("SEARXNG_URL", searxng_url_buf_, sizeof(searxng_url_buf_));
}

void WebSearchSettingsDialog::save_to_env() {
    const std::string dir = settings_.get_profiles_directory();
    auto put = [&](const char* key, const char* buf) {
        std::string v = buf;
        if (!v.empty()) llama_gui::core::EnvManager::write_key(key, v, dir);
    };
    put("LLAMA_GUI_SEARCH_PROVIDER", provider_buf_);
    put("GOOGLE_CSE_API_KEY", google_key_buf_);
    put("GOOGLE_CSE_CX", google_cx_buf_);
    put("BRAVE_API_KEY", brave_key_buf_);
    put("BING_API_KEY", bing_key_buf_);
    put("SERPAPI_API_KEY", serpapi_key_buf_);
    put("YANDEX_API_KEY", yandex_key_buf_);
    put("YANDEX_FOLDER_ID", yandex_folder_buf_);
    put("SEARXNG_URL", searxng_url_buf_);
}

void WebSearchSettingsDialog::render() {
    if (!is_open_) return;
    if (!loaded_) { load_from_env(); loaded_ = true; }

    ImGui::SetNextWindowSize(ImVec2(520, 0), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Web Search Settings", &is_open_)) {
        ImGui::Text("Provider:");
        ImGui::SameLine(120);
        const char* providers[] = {"duckduckgo_html", "duckduckgo_instant", "google_cse",
                                   "brave", "bing", "serpapi", "yandex", "searxng"};
        int idx = 0;
        for (int i = 0; i < 8; ++i) {
            if (std::strcmp(provider_buf_, providers[i]) == 0) { idx = i; break; }
        }
        if (ImGui::Combo("##provider", &idx, providers, 8)) {
            std::strncpy(provider_buf_, providers[idx], sizeof(provider_buf_) - 1);
            provider_buf_[sizeof(provider_buf_) - 1] = '\0';
        }

        ImGui::Separator();
        ImGui::Checkbox("Show secrets", &show_keys_);

        auto input_secret = [&](const char* label, char* buf, size_t sz) {
            if (show_keys_) ImGui::InputText(label, buf, sz);
            else ImGui::InputText(label, buf, sz, ImGuiInputTextFlags_Password);
        };

        ImGui::Text("Google CSE API Key:");
        input_secret("##gk", google_key_buf_, sizeof(google_key_buf_));
        ImGui::Text("Google CSE CX:");
        ImGui::InputText("##gcx", google_cx_buf_, sizeof(google_cx_buf_));
        ImGui::Text("Brave API Key:");
        input_secret("##bk", brave_key_buf_, sizeof(brave_key_buf_));
        ImGui::Text("Bing API Key:");
        input_secret("##bingk", bing_key_buf_, sizeof(bing_key_buf_));
        ImGui::Text("SerpAPI Key:");
        input_secret("##sk", serpapi_key_buf_, sizeof(serpapi_key_buf_));
        ImGui::Text("Yandex API Key:");
        input_secret("##yk", yandex_key_buf_, sizeof(yandex_key_buf_));
        ImGui::Text("Yandex Folder ID:");
        ImGui::InputText("##yf", yandex_folder_buf_, sizeof(yandex_folder_buf_));
        ImGui::Text("SearxNG URL:");
        ImGui::InputText("##su", searxng_url_buf_, sizeof(searxng_url_buf_));

        ImGui::Separator();
        if (ImGui::Button("Save")) {
            save_to_env();
            is_open_ = false;
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            is_open_ = false;
        }
    }
    ImGui::End();
}

} // namespace ui
} // namespace llama_gui
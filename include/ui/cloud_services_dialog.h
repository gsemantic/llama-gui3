#pragma once

#include "../core/openrouter_types.h"
#include "../core/openrouter_client.h"
#include "../core/settings.h"
#include "../core/tor_bridge_manager.h"
#include <imgui.h>
#include <functional>
#include <vector>
#include <string>
#include <map>
#include <memory>
#include <atomic>
#include <thread>
#include <mutex>

namespace llama_gui {
namespace ui {

/**
 * @brief Cloud provider settings dialog (single page, no tabs)
 *
 * Configures any OpenAI-compatible endpoint:
 * - Provider name, endpoint URL, API key (stored in .env), model ID
 * - Fetches model list from /v1/models endpoint
 * - API key is read/written to .env file, never stored in profile JSON
 */
class CloudServicesDialog {
public:
    explicit CloudServicesDialog(llama_gui::core::Settings& settings);
    ~CloudServicesDialog();

    void open();
    void close();
    bool is_open() const { return is_open_; }
    void render();

    /* Выбор каталога для вывода изображений: прокидывается из MainWindow
     * (CloudServicesDialog не владеет FileDialogManager). */
    void setDirectoryBrowseCallback(
        std::function<void(std::function<void(const std::string&)>)> cb) {
        directory_browse_callback_ = std::move(cb);
    }

    // Флаг видимости для синхронизации с WindowCoordinator/меню Window
    bool* open_flag() { return &is_open_; }

private:
    llama_gui::core::Settings& settings_;

    bool is_open_ = false;
    bool settings_modified_ = false;

    // Form buffers (copied from settings on open)
    char provider_name_buf_[256] = "";
    char endpoint_url_buf_[512] = "";
    char api_key_buf_[512] = "";
    char model_id_buf_[256] = "";
    int timeout_ms_ = 60000;
    int max_output_tokens_ = 0;   // 0 = не ограничено
    float temperature_ = -1.0f;   // < 0 = дефолт провайдера (поле не отправляется)
    float top_p_ = -1.0f;         // < 0 = дефолт провайдера
    bool reasoning_enabled_ = false;  // Режим размышлений/thinking
    int reasoning_budget_ = 0;       // Бюджет токенов на reasoning (0 = по умолчанию)
    bool show_api_key_ = false;

    // Прокси (Tor / SOCKS5)
    bool use_tor_ = false;
    char socks5_proxy_host_buf_[256] = "127.0.0.1:9050";

    // Tor Bridge Manager
    std::vector<llama_gui::core::TorBridgeManager::BridgeInfo> current_bridges_;
    bool bridges_loading_ = false;
    bool bridges_validating_ = false;
    bool tor_restarting_ = false;
    std::thread bridges_thread_;
    std::thread validate_thread_;
    std::atomic<bool> bridges_cancelled_{false};
    std::string bridge_fetch_status_;
    std::string bridge_validate_status_;
    int bridges_valid_count_ = 0;
    int bridges_total_count_ = 0;

    // Стоимость токенов (USD за 1M)
    bool auto_price_ = true;             // Автоподстановка цены из пресетов по имени модели
    double price_input_per_1m_ = 0.0;    // Цена за 1M входных токенов
    double price_output_per_1m_ = 0.0;   // Цена за 1M выходных токенов

    // Saved state for change detection
    std::string saved_model_id_;

    // Save-As (сохранение Custom-соединения под новым именем)
    char save_as_name_buf_[256] = "";
    std::string save_as_status_;

    // Model list
    std::vector<std::string> model_list_;
    std::vector<std::string> filtered_models_;
    std::map<std::string, int> model_context_map_;
    char model_search_buf_[256] = "";
    bool models_loaded_ = false;
    bool models_loading_ = false;
    std::thread models_load_thread_;
    std::atomic<bool> models_load_cancelled_{false};

    void load_from_settings();
    void save_to_settings();
    void check_model_changed();

    // Saved connections (Custom-провайдеры, сохранённые под именем)
    bool load_saved_provider(const llama_gui::core::CloudSavedProvider& sp);
    void save_provider_as();

    // Model list
    void fetch_models();
    void filter_models();
    void render_model_list();

    // Реестр моделей и ролей (вкладка "Модели"): общий для текста и
    // изображений, с переключателем вида и деталями только выбранной записи.
    void render_model_registry();
    void render_registry_providers();
    void render_registry_roles();
    void render_registry_model_details();
    void render_image_service_settings();

    int registry_mode_ = 0;      // 0 = текстовые, 1 = изображения
    int registry_selected_ = -1; // индекс в model_routing.models
    /* Провайдер, чьи модели показывает реестр. Следует за вкладкой
     * «Подключение», пока пользователь не выберет другого вручную. */
    std::string registry_provider_;
    std::string last_connection_provider_;

    /* Годится ли модель для чата: не image/video/embedding по каталогу,
     * имени и явной настройке [image]. Один предикат на список подключения,
     * проверку доступности и реестр. */
    bool is_chat_model_id(const std::string& id) const;
    std::function<void(std::function<void(const std::string&)>)>
        directory_browse_callback_;

    // Рабочие копии вкладки "Модели": правки применяются к Settings только
    // по Apply/Save, поэтому Cancel и закрытие окна ничего не портят.
    llama_gui::core::ModelRoutingSettings routing_edit_;
    llama_gui::core::ImageSettings image_edit_;

    // Availability check (probe each listed model with a minimal chat request)
    struct ModelCheckResult {
        enum State { None = 0, Checking, Ok, Fail } state = None;
        long latency_ms = 0;
        long http_code = 0;
        std::string error;
        bool anonymous_ok = false;
    };
    void start_model_checks();
    static std::string build_chat_url(const std::string& endpoint_url);
    std::string read_provider_key(const std::string& provider_name,
                                  const std::string& endpoint_url);

    // Provider presets
    struct ProviderPreset {
        const char* name;
        const char* endpoint;
        bool requires_key;   // false = публичный эндпоинт, работает без API-ключа
    };
    static const std::vector<ProviderPreset>& get_presets();

    // Model availability check state
    std::map<std::string, ModelCheckResult> model_check_map_;
    std::mutex model_check_mutex_;
    std::thread check_thread_;
    std::atomic<bool> checking_{false};
    std::atomic<bool> check_cancelled_{false};
};

} // namespace ui
} // namespace llama_gui

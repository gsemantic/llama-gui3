#include "../include/ui/cloud_services_dialog.h"
#include "../include/core/env_manager.h"
#include "../include/core/image_mime.h"
#include "../include/core/openrouter_types.h"
#include "../include/core/model_catalog.h"
#include "../include/core/model_router.h"
#include "../include/ui/localization_manager.h"
#include "../include/ui/input_text_context_menu.h"
#include "../include/core/logger.h"
#include "../include/core/net_utils.h"
#include <imgui.h>
#include <cstring>
#include <iostream>
#include <algorithm>
#include <curl/curl.h>

using namespace llama_gui::core;

namespace llama_gui {
namespace ui {

// ============================================================================
// CURL callback for model list fetch
// ============================================================================
static size_t write_string_callback(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t total = size * nmemb;
    static_cast<std::string*>(userp)->append(static_cast<char*>(contents), total);
    return total;
}

namespace {
std::string trim_copy(const std::string& text) {
    const size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return "";
    const size_t end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

std::string lower_copy(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    return text;
}

/* Cloudflare отдаёт task человеческим именем: Text Generation,
 * Text-to-Image, Image-to-Text, Text Embeddings, ... */
bool task_is_image_generation(const std::string& task) {
    const std::string t = lower_copy(task);
    return t.find("to-image") != std::string::npos ||
           t.find("image generation") != std::string::npos ||
           t.find("inpainting") != std::string::npos;
}

bool task_is_chat(const std::string& task) {
    const std::string t = lower_copy(task);
    return t.find("text generation") != std::string::npos ||
           t.find("image-to-text") != std::string::npos;
}
}  // namespace

// ============================================================================
// Provider presets
// ============================================================================
const std::vector<CloudServicesDialog::ProviderPreset>& CloudServicesDialog::get_presets() {
    static const std::vector<ProviderPreset> presets = {
        // requires_key=false — публичные эндпоинты, проверены и работают без API-ключа
        {"Zhipu (GLM)",      "https://open.bigmodel.cn/api/paas/v4",           true},
        {"OpenRouter",       "https://openrouter.ai/api/v1",                   true},
        {"OpenCode Zen",     "https://opencode.ai/zen/v1",                     false},
        {"Pollinations",     "https://text.pollinations.ai/openai",            false},
        {"OVH AI Endpoints", "https://oai.endpoints.kepler.ai.cloud.ovh.net/v1", false},
        {"Qwen (DashScope)", "https://dashscope-intl.aliyuncs.com/compatible-mode/v1", true},
        {"Alibaba Token Plan", "https://token-plan.ap-southeast-1.maas.aliyuncs.com/compatible-mode/v1", true},
        {"SubQ",             "https://api.subq.ai/v1",                         true},
        {"Beam AI",          "https://app.beam.cloud/v1",                      true},
        {"Custom",           "",                                               true},
    };
    return presets;
}

// ============================================================================
// Constructor / Destructor
// ============================================================================
CloudServicesDialog::CloudServicesDialog(llama_gui::core::Settings& settings)
    : settings_(settings) {
}

CloudServicesDialog::~CloudServicesDialog() {
    models_load_cancelled_ = true;
    bridges_cancelled_ = true;
    if (models_load_thread_.joinable()) {
        models_load_thread_.join();
    }
    if (bridges_thread_.joinable()) {
        bridges_thread_.join();
    }
    if (validate_thread_.joinable()) {
        validate_thread_.join();
    }
    check_cancelled_ = true;
    if (check_thread_.joinable()) {
        check_thread_.join();
    }
}

// ============================================================================
// Open / Close
// ============================================================================
void CloudServicesDialog::open() {
    is_open_ = true;
    load_from_settings();
    /* Вкладка «Модели» правит копии: Apply/Save переносят их в Settings,
     * Cancel и закрытие окна — нет. */
    routing_edit_ = settings_.model_routing();
    image_edit_ = settings_.image();
    registry_selected_ = -1;
    registry_provider_ = settings_.cloud_provider().provider_name;
    last_connection_provider_ = registry_provider_;
    model_list_.clear();
    filtered_models_.clear();
    models_loaded_ = false;
    model_search_buf_[0] = '\0';
    check_cancelled_ = true;
    if (check_thread_.joinable()) {
        check_thread_.join();
    }
    checking_ = false;
    model_check_map_.clear();
}

void CloudServicesDialog::close() {
    is_open_ = false;
    settings_modified_ = false;
}

// ============================================================================
// Load / Save settings
// ============================================================================
void CloudServicesDialog::load_from_settings() {
    auto& cp = settings_.cloud_provider();

    std::strncpy(provider_name_buf_, cp.provider_name.c_str(), sizeof(provider_name_buf_) - 1);
    provider_name_buf_[sizeof(provider_name_buf_) - 1] = '\0';

    /* В профилях мог остаться полный chat-endpoint или нативный путь
     * Cloudflare. Показываем каноническую базу: иначе «Load Models» строит
     * <endpoint>/models и получает 404/405. */
    const std::string endpoint = normalize_provider_endpoint(cp.endpoint_url);
    std::strncpy(endpoint_url_buf_, endpoint.c_str(), sizeof(endpoint_url_buf_) - 1);
    endpoint_url_buf_[sizeof(endpoint_url_buf_) - 1] = '\0';

    std::strncpy(model_id_buf_, cp.model_id.c_str(), sizeof(model_id_buf_) - 1);
    model_id_buf_[sizeof(model_id_buf_) - 1] = '\0';

    // Read API key from .env (provider-specific slot so switching providers
    // never mixes up keys; OpenCode Zen gets its own dedicated slot)
    std::string key = read_provider_key(cp.provider_name, cp.endpoint_url);
    std::strncpy(api_key_buf_, key.c_str(), sizeof(api_key_buf_) - 1);
    api_key_buf_[sizeof(api_key_buf_) - 1] = '\0';

    timeout_ms_ = cp.timeout_ms > 0 ? cp.timeout_ms : 60000;
    max_output_tokens_ = cp.max_output_tokens;
    temperature_ = cp.temperature;
    top_p_ = cp.top_p;
    reasoning_enabled_ = cp.reasoning_enabled;
    reasoning_budget_ = cp.reasoning_budget;
    auto_price_ = cp.auto_price;
    price_input_per_1m_ = cp.price_input_per_1m;
    price_output_per_1m_ = cp.price_output_per_1m;
    use_tor_ = cp.use_tor;
    std::strncpy(socks5_proxy_host_buf_, cp.socks5_proxy_host.c_str(), sizeof(socks5_proxy_host_buf_) - 1);
    socks5_proxy_host_buf_[sizeof(socks5_proxy_host_buf_) - 1] = '\0';
    saved_model_id_ = cp.model_id;
    settings_modified_ = false;
    show_api_key_ = false;
}

void CloudServicesDialog::save_to_settings() {
    auto& cp = settings_.cloud_provider();
    /* Модель в «Подключении» сменилась именно сейчас? Тогда она же
     * становится ролью session. Если модель не трогали, роль session,
     * отредактированную на вкладке «Модели», не перезаписываем. */
    const bool connection_model_changed =
        saved_model_id_ != std::string(model_id_buf_);
    cp.provider_name = provider_name_buf_;
    /* Один раз чистим хвост chat/completions и нативные пути Cloudflare:
     * они не часть базы API и ломали список моделей и image-путь. */
    const std::string endpoint = normalize_provider_endpoint(endpoint_url_buf_);
    std::strncpy(endpoint_url_buf_, endpoint.c_str(), sizeof(endpoint_url_buf_) - 1);
    endpoint_url_buf_[sizeof(endpoint_url_buf_) - 1] = '\0';
    cp.endpoint_url = endpoint;
    cp.model_id = model_id_buf_;
    auto ctx_it = model_context_map_.find(cp.model_id);
    cp.context_length = (ctx_it != model_context_map_.end()) ? ctx_it->second : 0;
    cp.timeout_ms = timeout_ms_;
    cp.max_output_tokens = max_output_tokens_ < 0 ? 0 : max_output_tokens_;
    cp.temperature = temperature_;
    cp.top_p = top_p_;
    cp.reasoning_enabled = reasoning_enabled_;
    cp.reasoning_budget = reasoning_budget_ < 0 ? 0 : reasoning_budget_;
    cp.auto_price = auto_price_;
    cp.price_input_per_1m = price_input_per_1m_ < 0 ? 0 : price_input_per_1m_;
    cp.price_output_per_1m = price_output_per_1m_ < 0 ? 0 : price_output_per_1m_;
    cp.use_tor = use_tor_;
    cp.socks5_proxy_host = socks5_proxy_host_buf_;

    // Обновляем/создаём запись недавней модели с ТЕКУЩИМ провайдером —
    // так старые записи без привязки (мигрированные из строк) получают её
    // после первого же Apply.
    if (!cp.model_id.empty()) {
        auto& recent = cp.recent_models;
        auto r_it = std::find_if(recent.begin(), recent.end(),
            [&cp](const llama_gui::core::CloudRecentModel& r) { return r.id == cp.model_id; });
        if (r_it != recent.end()) {
            r_it->provider_name = cp.provider_name;
            r_it->endpoint_url = cp.endpoint_url;
        } else {
            llama_gui::core::CloudRecentModel entry;
            entry.id = cp.model_id;
            entry.provider_name = cp.provider_name;
            entry.endpoint_url = cp.endpoint_url;
            recent.insert(recent.begin(), entry);
            if (recent.size() > 10) recent.resize(10);
        }
    }

    // Write API key to .env (never to profile JSON).
    // Key is stored per-provider so switching providers never touches other keys.
    std::string key_name = llama_gui::core::EnvManager::cloud_provider_api_key_name(provider_name_buf_, endpoint_url_buf_);
    if (api_key_buf_[0] != '\0') {
        EnvManager::write_key(key_name, api_key_buf_, settings_.get_profiles_directory());
    } else {
        EnvManager::remove_key(key_name, settings_.get_profiles_directory());
    }

    /* Вкладка «Модели»: рабочие копии становятся настоящими настройками
     * только здесь (Apply/Save). */
    if (connection_model_changed) {
        sync_session_role_with_connection();
    }
    settings_.model_routing() = routing_edit_;
    settings_.normalize_model_routing_settings();
    settings_.image() = image_edit_;
}

void CloudServicesDialog::sync_session_role_with_connection() {
    const std::string model_id = model_id_buf_;
    if (model_id.empty() || looks_like_non_chat_model(model_id)) return;

    std::string provider_name = provider_name_buf_;
    if (provider_name.empty()) provider_name = "Custom";
    const std::string endpoint = normalize_provider_endpoint(endpoint_url_buf_);

    /* Провайдер: тот же, что в «Подключении» (по имени). */
    core::RoutingProvider* provider = nullptr;
    for (auto& p : routing_edit_.providers) {
        if (p.name == provider_name) {
            provider = &p;
            break;
        }
    }
    if (!provider) {
        core::RoutingProvider p;
        p.name = provider_name;
        p.endpoint_url = endpoint;
        p.api_key_env = EnvManager::cloud_provider_api_key_name(
            provider_name, endpoint);
        p.timeout_ms = timeout_ms_ > 0 ? timeout_ms_ : 60000;
        routing_edit_.providers.push_back(std::move(p));
        provider = &routing_edit_.providers.back();
    } else if (!endpoint.empty()) {
        provider->endpoint_url = endpoint;
    }

    /* Модель: та же пара провайдер + id, вид text. */
    core::RoutingModel* model = nullptr;
    for (auto& m : routing_edit_.models) {
        if (m.provider == provider->name && m.model_id == model_id &&
            m.kind == "text") {
            model = &m;
            break;
        }
    }
    if (!model) {
        core::RoutingModel m;
        m.provider = provider->name;
        m.model_id = model_id;
        m.kind = "text";
        m.tools = true;
        const auto taken = [this](const std::string& name) {
            for (const auto& existing : routing_edit_.models) {
                if (existing.name == name) return true;
            }
            return false;
        };
        std::string name = model_id;
        int n = 2;
        while (taken(name)) name = model_id + "-" + std::to_string(n++);
        m.name = name;
        routing_edit_.models.push_back(std::move(m));
        model = &routing_edit_.models.back();
    }

    /* Роль session указывает на неё. */
    for (auto& role : routing_edit_.roles) {
        if (role.name == "session") {
            role.model = model->name;
            return;
        }
    }
    core::RoutingRole role;
    role.name = "session";
    role.model = model->name;
    routing_edit_.roles.push_back(std::move(role));
}

void CloudServicesDialog::check_model_changed() {
    std::string current_model = model_id_buf_;
    if (!current_model.empty() && current_model != saved_model_id_) {
        auto& cp = settings_.cloud_provider();
        auto& recent = cp.recent_models;
        recent.erase(
            std::remove_if(recent.begin(), recent.end(),
                [&current_model](const llama_gui::core::CloudRecentModel& m) { return m.id == current_model; }),
            recent.end());
        llama_gui::core::CloudRecentModel entry;
        entry.id = current_model;
        entry.provider_name = provider_name_buf_;
        entry.endpoint_url = normalize_provider_endpoint(endpoint_url_buf_);
        recent.insert(recent.begin(), entry);
        if (recent.size() > 10) recent.resize(10);
        saved_model_id_ = current_model;
    }
}

// ============================================================================
// Saved connections (Custom-провайдеры, сохранённые под именем)
// ============================================================================
bool CloudServicesDialog::load_saved_provider(const llama_gui::core::CloudSavedProvider& sp) {
    if (sp.name.empty() || sp.endpoint_url.empty()) return false;

    std::strncpy(provider_name_buf_, sp.name.c_str(), sizeof(provider_name_buf_) - 1);
    provider_name_buf_[sizeof(provider_name_buf_) - 1] = '\0';
    const std::string saved_endpoint = normalize_provider_endpoint(sp.endpoint_url);
    std::strncpy(endpoint_url_buf_, saved_endpoint.c_str(), sizeof(endpoint_url_buf_) - 1);
    endpoint_url_buf_[sizeof(endpoint_url_buf_) - 1] = '\0';
    std::strncpy(model_id_buf_, sp.model_id.c_str(), sizeof(model_id_buf_) - 1);
    model_id_buf_[sizeof(model_id_buf_) - 1] = '\0';
    timeout_ms_ = sp.timeout_ms > 0 ? sp.timeout_ms : 60000;
    max_output_tokens_ = sp.max_output_tokens;
    temperature_ = sp.temperature;
    top_p_ = sp.top_p;
    use_tor_ = sp.use_tor;
    std::strncpy(socks5_proxy_host_buf_, sp.socks5_proxy_host.c_str(), sizeof(socks5_proxy_host_buf_) - 1);
    socks5_proxy_host_buf_[sizeof(socks5_proxy_host_buf_) - 1] = '\0';

    // Подтягиваем ключ из слота этого соединения
    std::string key = read_provider_key(sp.name, sp.endpoint_url);
    std::strncpy(api_key_buf_, key.c_str(), sizeof(api_key_buf_) - 1);
    api_key_buf_[sizeof(api_key_buf_) - 1] = '\0';

    models_loaded_ = false; // Invalidate model list on provider change
    settings_modified_ = true;
    saved_model_id_ = sp.model_id;
    return true;
}

// ============================================================================
// Fetch models from /v1/models endpoint (async)
// ============================================================================
void CloudServicesDialog::fetch_models() {
    if (models_loading_) return;

    std::string url = normalize_api_base_url(endpoint_url_buf_);
    std::string key = api_key_buf_;
    std::string proxy_url;
    if (use_tor_ && socks5_proxy_host_buf_[0] != '\0') {
        proxy_url = std::string("socks5h://") + socks5_proxy_host_buf_;
    }

    if (url.empty()) return;

    if (is_cloudflare_ai_url(url)) {
        /* У Cloudflare нет GET /ai/v1/models (405): каталог живёт отдельно,
         * в /ai/models/search, и отдаёт task модели. */
        url = cloudflare_models_url(url, 1000, 1);
    } else {
        // Normalize URL
        if (url.back() != '/') url += '/';
        url += "models";
    }

    models_loading_ = true;
    models_load_cancelled_ = false;
    model_list_.clear();
    filtered_models_.clear();
    model_context_map_.clear();
    model_task_map_.clear();

    // Run in background thread
    if (models_load_thread_.joinable()) {
        models_load_thread_.join();
    }

    models_load_thread_ = std::thread([this, url, key, proxy_url]() {
        constexpr int kMaxAttempts = 3;

        std::string response;
        CURLcode res = CURLE_OK;
        long http_code = 0;

        // CDN провайдеров (например, open.bigmodel.cn) отдают несколько A-записей,
        // часть которых может быть недостижима; порядок адресов меняется между
        // DNS-запросами, поэтому при неудаче повторяем с новым резолвом.
        for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
            CURL* curl = curl_easy_init();
            if (!curl) {
                models_loading_ = false;
                return;
            }

            response.clear();
            struct curl_slist* headers = nullptr;
            if (!key.empty()) {
                headers = curl_slist_append(headers, ("Authorization: Bearer " + key).c_str());
            }
            headers = curl_slist_append(headers, "Content-Type: application/json");
            headers = curl_slist_append(headers, "HTTP-Referer: https://github.com/llama-gui");
            headers = curl_slist_append(headers, "X-Title: llama-gui");

            curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_callback);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms_);
            curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                             timeout_ms_ > 0 && timeout_ms_ < 15000 ? timeout_ms_ : 15000);

            // Локальные endpoints — всегда напрямую (Tor не ходит в localhost)
            if (!proxy_url.empty() && !url_is_loopback(url)) {
                curl_easy_setopt(curl, CURLOPT_PROXY, proxy_url.c_str());
                curl_easy_setopt(curl, CURLOPT_PROXYTYPE, CURLPROXY_SOCKS5_HOSTNAME);
            }

            res = curl_easy_perform(curl);
            http_code = 0;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

            curl_slist_free_all(headers);
            curl_easy_cleanup(curl);

            if (res == CURLE_OK && http_code == 200 && !response.empty()) {
                break;
            }
            std::cerr << "[CloudClient] Models fetch attempt " << attempt << "/" << kMaxAttempts
                      << " failed: HTTP " << http_code
                      << ", curl=" << curl_easy_strerror(res) << std::endl;
            if (attempt < kMaxAttempts && !models_load_cancelled_) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
        }

        if (res == CURLE_OK && http_code == 200 && !response.empty()) {
            try {
                auto json = nlohmann::json::parse(response);
                std::vector<std::string> models;
                std::map<std::string, int> ctx_map;
                std::map<std::string, std::string> task_map;

                if (json.contains("data") && json["data"].is_array()) {
                    for (const auto& item : json["data"]) {
                        if (item.contains("id") && item["id"].is_string()) {
                            std::string id = item["id"].get<std::string>();
                            /* Список провайдера хранится ЦЕЛИКОМ, включая
                             * image/video/embedding: вкладке «Модели»
                             * нужны и они. Отсев для чата делает
                             * is_chat_model_id() на UI-потоке. */
                            models.push_back(id);
                            if (item.contains("context_length") && item["context_length"].is_number()) {
                                ctx_map[id] = item["context_length"].get<int>();
                            }
                        }
                    }
                } else if (json.contains("result") && json["result"].is_array()) {
                    /* Нативный каталог Cloudflare: имя модели в name, вид
                     * модели в task.name, контекст в properties. */
                    for (const auto& item : json["result"]) {
                        if (!item.contains("name") || !item["name"].is_string()) {
                            continue;
                        }
                        const std::string id = item["name"].get<std::string>();
                        models.push_back(id);
                        if (item.contains("task") && item["task"].is_object() &&
                            item["task"].contains("name") &&
                            item["task"]["name"].is_string()) {
                            task_map[id] = item["task"]["name"].get<std::string>();
                        }
                        if (!item.contains("properties") ||
                            !item["properties"].is_array()) {
                            continue;
                        }
                        for (const auto& prop : item["properties"]) {
                            if (!prop.contains("property_id") ||
                                prop["property_id"] != "context_window" ||
                                !prop.contains("value")) {
                                continue;
                            }
                            const auto& value = prop["value"];
                            if (value.is_number_integer()) {
                                ctx_map[id] = value.get<int>();
                            } else if (value.is_string()) {
                                try {
                                    ctx_map[id] = std::stoi(value.get<std::string>());
                                } catch (...) {
                                    // Нечисловой context_window пропускаем.
                                }
                            }
                        }
                    }
                }

                std::sort(models.begin(), models.end());

                if (!models_load_cancelled_) {
                    model_list_ = models;
                    model_context_map_ = std::move(ctx_map);
                    model_task_map_ = std::move(task_map);
                    filter_models();
                    models_loaded_ = true;
                    std::cout << "[CloudClient] Loaded " << models.size() << " models from " << url << std::endl;
                }
            } catch (const std::exception& e) {
                std::cerr << "[CloudClient] Failed to parse model list: " << e.what() << std::endl;
            }
        } else {
            std::cerr << "[CloudClient] Failed to fetch models: HTTP " << http_code
                      << ", curl=" << curl_easy_strerror(res)
                      << ", url=" << url << std::endl;
        }

        models_loading_ = false;
    });
}

// ============================================================================
// Availability check: probe each listed model with a minimal chat request
// ============================================================================
std::string CloudServicesDialog::build_chat_url(const std::string& endpoint_url) {
    /* Cloudflare: /ai/run/@cf/... и /ai — не OpenAI-база, чат только /ai/v1. */
    std::string url = cloudflare_api_base(endpoint_url);
    while (!url.empty() && url.back() == '/') url.pop_back();
    url += "/chat/completions";
    return url;
}

std::string CloudServicesDialog::read_provider_key(const std::string& provider_name,
                                                   const std::string& endpoint_url) {
    const std::string dir = settings_.get_profiles_directory();
    /* Хвост chat/completions не влияет на слот ключа, но пусть будет один
     * и тот же нормализованный вид во всех вызовах. */
    const std::string key_name = EnvManager::cloud_provider_api_key_name(
        provider_name, normalize_api_base_url(endpoint_url));
    std::string key = EnvManager::read_key(key_name, dir);

    // Разовая миграция: до появления отдельных слотов ключ Zhipu (GLM) жил в
    // общем CLOUD_PROVIDER_API_KEY. Переносим его в персональный слот.
    if (key.empty() && key_name == "ZHIPU_GLM_API_KEY") {
        std::string legacy = EnvManager::read_key("CLOUD_PROVIDER_API_KEY", dir);
        if (!legacy.empty()) {
            EnvManager::write_key(key_name, legacy, dir);
            key = legacy;
            std::cout << "[CloudProvider] Migrated legacy CLOUD_PROVIDER_API_KEY -> "
                      << key_name << std::endl;
        }
    }
    return key;
}

void CloudServicesDialog::start_model_checks() {
    if (checking_ || model_list_.empty()) return;

    /* Проверяем только чатовые: probe шлёт chat-запрос, и image-модель
     * заведомо ответит отказом, который выглядел бы как «модель мертва». */
    std::vector<std::string> chat_models;
    for (const auto& m : model_list_) {
        if (is_chat_model_id(m)) chat_models.push_back(m);
    }
    if (chat_models.empty()) return;

    check_cancelled_ = true;
    if (check_thread_.joinable()) {
        check_thread_.join();
    }
    check_cancelled_ = false;

    {
        std::lock_guard<std::mutex> lk(model_check_mutex_);
        model_check_map_.clear();
        for (const auto& m : chat_models) {
            model_check_map_[m] = ModelCheckResult{};
        }
    }

    const std::string url = build_chat_url(endpoint_url_buf_);
    const std::string key = api_key_buf_;
    const int timeout = timeout_ms_ > 0 ? timeout_ms_ : 60000;
    const std::vector<std::string> models = chat_models;
    std::string proxy_url;
    if (use_tor_ && socks5_proxy_host_buf_[0] != '\0') {
        proxy_url = std::string("socks5h://") + socks5_proxy_host_buf_;
    }

    checking_ = true;
    check_thread_ = std::thread([this, url, key, timeout, models, proxy_url]() {
        constexpr int kProbeMaxTokens = 8;
        constexpr int kPauseMs = 700;

        auto pause = [&]() {
            for (int waited = 0; waited < kPauseMs && !check_cancelled_; waited += 100) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        };

        for (const auto& model : models) {
            if (check_cancelled_) break;

            {
                std::lock_guard<std::mutex> lk(model_check_mutex_);
                model_check_map_[model].state = ModelCheckResult::Checking;
            }

            nlohmann::json body;
            body["model"] = model;
            body["messages"] = nlohmann::json::array();
            body["messages"].push_back({{"role", "user"}, {"content", "Reply with the single word OK"}});
            body["max_tokens"] = kProbeMaxTokens;
            body["stream"] = false;
            // ВАЖНО: CURLOPT_POSTFIELDS не копирует данные — строка обязана
            // жить до завершения curl_easy_perform.
            const std::string body_str = body.dump();

            // Выполняет POST; with_auth=false — анонимная попытка без ключа
            auto perform_probe = [&](bool with_auth, std::string& resp, long& code, CURLcode& cres) {
                resp.clear();
                CURL* curl = curl_easy_init();
                if (!curl) {
                    cres = CURLE_FAILED_INIT;
                    code = 0;
                    return;
                }
                struct curl_slist* headers = nullptr;
                headers = curl_slist_append(headers, "Content-Type: application/json");
                headers = curl_slist_append(headers, "HTTP-Referer: https://github.com/llama-gui");
                headers = curl_slist_append(headers, "X-Title: llama-gui");
                if (with_auth && !key.empty()) {
                    headers = curl_slist_append(headers, ("Authorization: Bearer " + key).c_str());
                }
                curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
                curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
                curl_easy_setopt(curl, CURLOPT_POST, 1L);
                curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_str.c_str());
                curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_callback);
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
                curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout);
                curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                                 timeout > 0 && timeout < 15000 ? timeout : 15000L);
                curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
                curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

                // Локальные endpoints — всегда напрямую (Tor не ходит в localhost)
                if (!proxy_url.empty() && !url_is_loopback(url)) {
                    curl_easy_setopt(curl, CURLOPT_PROXY, proxy_url.c_str());
                    curl_easy_setopt(curl, CURLOPT_PROXYTYPE, CURLPROXY_SOCKS5_HOSTNAME);
                }

                cres = curl_easy_perform(curl);
                curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
                curl_slist_free_all(headers);
                curl_easy_cleanup(curl);
            };

            std::cout << "[CloudCheck] model=" << model << " key="
                      << (key.empty() ? "none" : ("len " + std::to_string(key.size())))
                      << std::endl;

            std::string response;
            long http_code = 0;
            CURLcode res = CURLE_OK;
            auto t0 = std::chrono::steady_clock::now();
            perform_probe(true, response, http_code, res);

            // Сохранённый ключ может быть протухшим: публичные шлюзы пускают
            // анонимно, поэтому при 401 повторяем попытку без Authorization.
            // Если анонимная попытка удачна — модель доступна и без ключа.
            bool retried_anonymously = false;
            if (res == CURLE_OK && http_code == 401 && !key.empty()) {
                std::cout << "[CloudCheck] 401 with stored key, retrying anonymously" << std::endl;
                perform_probe(false, response, http_code, res);
                retried_anonymously = true;
            }
            long latency_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - t0)
                                  .count();

            ModelCheckResult r;
            r.latency_ms = latency_ms;
            bool alive = false;
            if (res == CURLE_OK && http_code == 200 && !response.empty()) {
                try {
                    auto j = nlohmann::json::parse(response);
                    // Reasoning-модели могут отдать пустой content при обрезанном
                    // бюджете токенов — главное, что choices пришли: модель жива.
                    alive = j.contains("choices") && j["choices"].is_array() && !j["choices"].empty();
                } catch (const std::exception&) {
                    alive = false;
                }
            }
            if (alive) {
                r.state = ModelCheckResult::Ok;
                // [free]: модель ответила без ключа — либо слот пуст, либо
                // сохранённый ключ был отклонён и помог анонимный запрос.
                r.anonymous_ok = retried_anonymously || key.empty();
            } else {
                r.state = ModelCheckResult::Fail;
                r.http_code = (res == CURLE_OK) ? http_code : -1;
                if (res != CURLE_OK) {
                    r.error = curl_easy_strerror(res);
                } else if (http_code == 429) {
                    r.error = "rate limited";
                } else if (http_code == 400 &&
                           response.find("navailable") != std::string::npos) {
                    r.error = "model unavailable upstream";
                } else if (http_code == 401 || http_code == 403) {
                    r.error = "auth/quota/region";
                } else if (http_code == 404) {
                    r.error = "model not supported";
                } else if (!response.empty()) {
                    r.error = response.substr(0, 120);
                } else {
                    r.error = "HTTP " + std::to_string(http_code);
                }
            }

            {
                std::lock_guard<std::mutex> lk(model_check_mutex_);
                model_check_map_[model] = r;
            }

            pause();
        }
        checking_ = false;
    });
}

void CloudServicesDialog::start_image_model_checks() {
    if (checking_) return;

    /* Проверяем все image-модели провайдера: и загруженные из каталога, и уже
     * заведённые в реестре (их может не быть в списке, если добавлены руками). */
    std::vector<std::string> models;
    const auto add_model = [&models](const std::string& id) {
        if (id.empty()) return;
        if (std::find(models.begin(), models.end(), id) != models.end()) return;
        models.push_back(id);
    };
    for (const auto& id : model_list_) {
        if (model_is_image(id)) add_model(id);
    }
    for (const auto& m : routing_edit_.models) {
        if (m.kind == "image" && m.provider == registry_provider_) {
            add_model(m.model_id);
        }
    }
    if (models.empty()) return;

    struct ProbeTarget {
        std::string model;
        std::string endpoint;
        std::string key;
    };
    std::vector<ProbeTarget> targets;
    targets.reserve(models.size());
    for (const auto& id : models) {
        ProbeTarget target;
        target.model = id;
        target.endpoint = endpoint_url_buf_;
        target.key = api_key_buf_;
        /* Модель из реестра: endpoint и ключ берём у её провайдера. */
        for (const auto& m : routing_edit_.models) {
            if (m.model_id != id || m.kind != "image") continue;
            for (const auto& p : routing_edit_.providers) {
                if (p.name != m.provider) continue;
                if (!p.endpoint_url.empty()) target.endpoint = p.endpoint_url;
                if (!p.api_key_env.empty()) {
                    target.key = EnvManager::read_key(
                        p.api_key_env, settings_.get_profiles_directory());
                }
                break;
            }
            break;
        }
        targets.push_back(std::move(target));
    }

    check_cancelled_ = true;
    if (check_thread_.joinable()) check_thread_.join();
    check_cancelled_ = false;
    {
        std::lock_guard<std::mutex> lk(model_check_mutex_);
        model_check_map_.clear();
        for (const auto& t : targets) {
            model_check_map_[t.model] = ModelCheckResult{};
        }
    }

    /* Генерация картинки дольше чата: таймаут берём из настроек image. */
    const int timeout = settings_.image().timeout_ms > 0
                            ? settings_.image().timeout_ms
                            : 180000;
    std::string proxy_url;
    if (use_tor_ && socks5_proxy_host_buf_[0] != '\0') {
        proxy_url = std::string("socks5h://") + socks5_proxy_host_buf_;
    }

    checking_ = true;
    check_thread_ =
        std::thread([this, targets, timeout, proxy_url]() {
            constexpr int kPauseMs = 700;
            auto pause = [&]() {
                for (int waited = 0; waited < kPauseMs && !check_cancelled_;
                     waited += 100) {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(100));
                }
            };

            for (const auto& target : targets) {
                if (check_cancelled_) break;

                {
                    std::lock_guard<std::mutex> lk(model_check_mutex_);
                    model_check_map_[target.model].state =
                        ModelCheckResult::Checking;
                }

                const std::string base =
                    normalize_provider_endpoint(target.endpoint);
                const bool cloudflare_native =
                    is_cloudflare_ai_url(base) &&
                    !cloudflare_account_id(base).empty();

                std::string url;
                nlohmann::json request;
                if (cloudflare_native) {
                    url = cloudflare_run_url(base, target.model);
                    request["prompt"] = "a small red dot";
                } else {
                    std::string u = base;
                    while (!u.empty() && u.back() == '/') u.pop_back();
                    url = u + "/images/generations";
                    request["model"] = target.model;
                    request["prompt"] = "a small red dot";
                    request["n"] = 1;
                    request["response_format"] = "b64_json";
                }
                // CURLOPT_POSTFIELDS не копирует строку: она должна жить
                // до завершения curl_easy_perform.
                const std::string body_str = request.dump();

                auto perform_probe = [&](bool with_auth, std::string& resp,
                                         long& code, CURLcode& cres) {
                    resp.clear();
                    CURL* curl = curl_easy_init();
                    if (!curl) {
                        cres = CURLE_FAILED_INIT;
                        code = 0;
                        return;
                    }
                    struct curl_slist* headers = nullptr;
                    headers = curl_slist_append(
                        headers, "Content-Type: application/json");
                    headers = curl_slist_append(
                        headers, "HTTP-Referer: https://github.com/llama-gui");
                    headers = curl_slist_append(headers, "X-Title: llama-gui");
                    if (with_auth && !target.key.empty()) {
                        headers = curl_slist_append(
                            headers,
                            ("Authorization: Bearer " + target.key).c_str());
                    }
                    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
                    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
                    curl_easy_setopt(curl, CURLOPT_POST, 1L);
                    curl_easy_setopt(curl, CURLOPT_POSTFIELDS,
                                     body_str.c_str());
                    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,
                                     write_string_callback);
                    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
                    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout);
                    curl_easy_setopt(
                        curl, CURLOPT_CONNECTTIMEOUT_MS,
                        timeout > 0 && timeout < 15000 ? timeout : 15000L);
                    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION,
                                     CURL_HTTP_VERSION_1_1);
                    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

                    if (!proxy_url.empty() && !url_is_loopback(url)) {
                        curl_easy_setopt(curl, CURLOPT_PROXY,
                                         proxy_url.c_str());
                        curl_easy_setopt(curl, CURLOPT_PROXYTYPE,
                                         CURLPROXY_SOCKS5_HOSTNAME);
                    }

                    cres = curl_easy_perform(curl);
                    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
                    curl_slist_free_all(headers);
                    curl_easy_cleanup(curl);
                };

                std::string response;
                long http_code = 0;
                CURLcode res = CURLE_OK;
                const auto t0 = std::chrono::steady_clock::now();
                perform_probe(true, response, http_code, res);

                bool retried_anonymously = false;
                if (res == CURLE_OK && http_code == 401 &&
                    !target.key.empty()) {
                    perform_probe(false, response, http_code, res);
                    retried_anonymously = true;
                }
                const long latency_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();

                ModelCheckResult r;
                r.latency_ms = latency_ms;
                bool alive = false;
                if (res == CURLE_OK && http_code == 200 &&
                    !response.empty()) {
                    if (cloudflare_native &&
                        !detect_image_mime(response).empty()) {
                        alive = true;  // модель вернула готовые байты картинки
                    } else {
                        const auto j = nlohmann::json::parse(
                            response, nullptr, false);
                        if (!j.is_discarded() && j.is_object()) {
                            if (cloudflare_native) {
                                if (j.contains("result") &&
                                    j["result"].is_object() &&
                                    j["result"].contains("image") &&
                                    j["result"]["image"].is_string() &&
                                    !j["result"]["image"]
                                         .get<std::string>()
                                         .empty()) {
                                    alive = true;
                                } else if (j.contains("image") &&
                                           j["image"].is_string() &&
                                           !j["image"].get<std::string>().empty()) {
                                    alive = true;
                                } else if (j.contains("result") &&
                                           j["result"].is_string() &&
                                           !j["result"].get<std::string>().empty()) {
                                    alive = true;
                                }
                            } else if (j.contains("data") &&
                                       j["data"].is_array() &&
                                       !j["data"].empty()) {
                                for (const auto& item : j["data"]) {
                                    if (!item.is_object()) continue;
                                    const bool has_b64 =
                                        item.contains("b64_json") &&
                                        item["b64_json"].is_string() &&
                                        !item["b64_json"]
                                             .get<std::string>()
                                             .empty();
                                    const bool has_url =
                                        item.contains("url") &&
                                        item["url"].is_string() &&
                                        !item["url"].get<std::string>().empty();
                                    if (has_b64 || has_url) {
                                        alive = true;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
                if (alive) {
                    r.state = ModelCheckResult::Ok;
                    r.anonymous_ok = retried_anonymously || target.key.empty();
                } else {
                    r.state = ModelCheckResult::Fail;
                    r.http_code = (res == CURLE_OK) ? http_code : -1;
                    if (res != CURLE_OK) {
                        r.error = curl_easy_strerror(res);
                    } else if (http_code == 429) {
                        r.error = "rate limited";
                    } else if (http_code == 401 || http_code == 403) {
                        r.error = "auth/quota/region";
                    } else if (http_code == 404) {
                        r.error = "model not supported";
                    } else if (!response.empty()) {
                        r.error = response.substr(0, 120);
                    } else {
                        r.error = "HTTP " + std::to_string(http_code);
                    }
                }

                {
                    std::lock_guard<std::mutex> lk(model_check_mutex_);
                    model_check_map_[target.model] = r;
                }
                pause();
            }
            checking_ = false;
        });
}

bool CloudServicesDialog::model_is_image(const std::string& id) const {
    if (looks_like_image_model(id)) return true;
    const auto task = model_task_map_.find(id);
    if (task != model_task_map_.end() &&
        task_is_image_generation(task->second)) {
        return true;
    }
    const CatalogModelInfo info =
        ModelCatalog::instance().lookup(endpoint_url_buf_, id);
    return info.found && info.image_output;
}

bool CloudServicesDialog::is_chat_model_id(const std::string& id) const {
    if (looks_like_non_chat_model(id)) return false;
    if (model_is_image(id)) return false;
    if (!settings_.image().model_id.empty() &&
        id == settings_.image().model_id) {
        return false;
    }
    const auto task = model_task_map_.find(id);
    if (task != model_task_map_.end() && !task_is_chat(task->second)) {
        return false;
    }
    return true;
}

void CloudServicesDialog::filter_models() {
    filtered_models_.clear();
    std::string search = model_search_buf_;
    std::transform(search.begin(), search.end(), search.begin(), ::tolower);

    for (const auto& m : model_list_) {
        if (!is_chat_model_id(m)) continue;
        if (search.empty()) {
            filtered_models_.push_back(m);
        } else {
            std::string lower = m;
            std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
            if (lower.find(search) != std::string::npos) {
                filtered_models_.push_back(m);
            }
        }
    }
}

// ============================================================================
// Render model list
// ============================================================================
void CloudServicesDialog::render_model_list() {
    if (model_list_.empty() && !models_loading_) return;

    int total_checked = 0;
    int alive_count = 0;
    {
        std::lock_guard<std::mutex> lk(model_check_mutex_);
        for (const auto& kv : model_check_map_) {
            if (kv.second.state == ModelCheckResult::Ok || kv.second.state == ModelCheckResult::Fail) {
                ++total_checked;
                if (kv.second.state == ModelCheckResult::Ok) ++alive_count;
            }
        }
    }

    ImGui::Separator();
    ImGui::Text(TR("cloud.models_available"), (int)filtered_models_.size());
    /* Знаменатель и счётчик скрытых — только чатовые: список провайдера
     * теперь хранит и image/video, а их chat-probe не проверяет. */
    int chat_total = 0;
    for (const auto& m : model_list_) {
        if (is_chat_model_id(m)) ++chat_total;
    }
    if (total_checked > 0) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "checked %d/%d, alive %d",
                           total_checked, chat_total, alive_count);
    }
    if (static_cast<int>(model_list_.size()) > chat_total) {
        ImGui::TextDisabled(
            "Скрыто не-чатовых моделей: %d (image/video/embedding — они на "
            "вкладке «Модели»)",
            static_cast<int>(model_list_.size()) - chat_total);
    }

    // Search filter
    ImGui::SameLine(ImGui::GetContentRegionAvail().x - 200);
    ImGui::SetNextItemWidth(200);
    if (ImGui::InputTextWithHint("##model_search", "Filter...", model_search_buf_, sizeof(model_search_buf_))) {
        filter_models();
    }
    InputTextContextMenu();

    // Loading indicator
    if (models_loading_) {
        ImGui::TextColored(ImVec4(1.0f, 1.0f, 0.0f, 1.0f), "Loading models...");
    }

    // Model list (scrollable)
    if (ImGui::BeginChild("##model_list", ImVec2(0, 200), ImGuiChildFlags_Borders)) {
        const float status_x = ImGui::GetWindowWidth() - 175;
        for (const auto& model : filtered_models_) {
            bool is_selected = (model == model_id_buf_);
            if (ImGui::Selectable(model.c_str(), is_selected)) {
                std::strncpy(model_id_buf_, model.c_str(), sizeof(model_id_buf_) - 1);
                model_id_buf_[sizeof(model_id_buf_) - 1] = '\0';
                settings_modified_ = true;
            }
            bool row_hovered = ImGui::IsItemHovered();

            ModelCheckResult r;
            {
                std::lock_guard<std::mutex> lk(model_check_mutex_);
                auto it = model_check_map_.find(model);
                if (it != model_check_map_.end()) r = it->second;
            }
            if (r.state == ModelCheckResult::None) continue;

            ImGui::SameLine(status_x);
            char label[64];
            switch (r.state) {
                case ModelCheckResult::Checking:
                    ImGui::TextColored(ImVec4(1.0f, 1.0f, 0.3f, 1.0f), "checking...");
                    break;
                case ModelCheckResult::Ok:
                    if (r.anonymous_ok) {
                        ImGui::TextColored(ImVec4(0.2f, 1.0f, 0.2f, 1.0f), "OK %ld ms [free]", r.latency_ms);
                    } else {
                        ImGui::TextColored(ImVec4(0.4f, 0.85f, 1.0f, 1.0f), "OK %ld ms [key]", r.latency_ms);
                    }
                    break;
                case ModelCheckResult::Fail:
                    if (r.http_code > 0) {
                        snprintf(label, sizeof(label), "HTTP %ld", r.http_code);
                    } else {
                        snprintf(label, sizeof(label), "%.20s", r.error.c_str());
                    }
                    ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", label);
                    break;
                default:
                    break;
            }
            if (row_hovered && (r.state == ModelCheckResult::Ok || !r.error.empty())) {
                if (r.state == ModelCheckResult::Ok) {
                    ImGui::SetTooltip("%s", r.anonymous_ok
                        ? "Модель отвечает без API-ключа (публичный доступ)"
                        : "Модель работает с вашим сохранённым ключом");
                } else {
                    ImGui::SetTooltip("%s", r.error.c_str());
                }
            }
        }
    }
    ImGui::EndChild();
}

// ============================================================================
// Main render
// ============================================================================
void CloudServicesDialog::render() {
    if (!is_open_) return;

    ImGui::SetNextWindowSize(ImVec2(600, 0), ImGuiCond_FirstUseEver);

    if (ImGui::Begin("Cloud Provider Settings", &is_open_)) {
        auto& cp = settings_.cloud_provider();

        if (!ImGui::BeginTabBar("##cloud_tabs")) {
            ImGui::End();
            return;
        }

        if (ImGui::BeginTabItem(TR("cloud.connection_tab"))) {
        // Enable checkbox
        if (ImGui::Checkbox(TR("cloud.enable_cloud"), &cp.enabled)) {
            settings_modified_ = true;
        }

        ImGui::Separator();

        // Provider dropdown (presets + saved Custom-соединения)
        ImGui::Text(TR("cloud.provider_name"));
        ImGui::SameLine(120);
        {
            const auto& presets = get_presets();
            const auto& saved = cp.saved_providers;

            // Combo items: видимые пресеты, затем сохранённые соединения.
            // Скрытые пресеты не показываем; активный провайдер показываем
            // всегда, даже если он оказался скрыт в профиле.
            std::vector<std::string> names;
            for (const auto& p : presets) {
                const bool hidden =
                    std::find(cp.hidden_presets.begin(), cp.hidden_presets.end(),
                              std::string(p.name)) != cp.hidden_presets.end();
                if (!hidden) names.push_back(p.name);
            }
            int saved_base = (int)names.size();
            for (const auto& s : saved) names.push_back(s.name);

            int current_idx = -1;
            std::string cur(provider_name_buf_);
            for (int i = 0; i < (int)names.size(); i++) {
                if (cur == names[i]) { current_idx = i; break; }
            }
            if (current_idx < 0) {
                if (!cur.empty()) {
                    names.push_back(cur);
                    current_idx = (int)names.size() - 1;
                } else if (!names.empty()) {
                    current_idx = 0;
                }
            }

            std::string items;
            for (const auto& n : names) {
                items += n;
                items += '\0';
            }
            items += '\0';

            if (ImGui::Combo("##provider", &current_idx, items.c_str())) {
                if (current_idx >= 0 && current_idx < saved_base) {
                    // Видимый встроенный пресет.
                    int preset_idx = -1;
                    for (int i = 0; i < (int)presets.size(); ++i) {
                        if (names[current_idx] == presets[i].name) {
                            preset_idx = i;
                            break;
                        }
                    }
                    if (preset_idx >= 0) {
                        const auto& preset = presets[preset_idx];
                        std::strncpy(provider_name_buf_, preset.name, sizeof(provider_name_buf_) - 1);
                        provider_name_buf_[sizeof(provider_name_buf_) - 1] = '\0';
                        if (preset.endpoint[0] != '\0') {
                            std::strncpy(endpoint_url_buf_, preset.endpoint, sizeof(endpoint_url_buf_) - 1);
                            endpoint_url_buf_[sizeof(endpoint_url_buf_) - 1] = '\0';
                        }
                        // Reload the API key slot for the newly selected provider
                        // so keys are never mixed up between providers
                        std::string key_name = llama_gui::core::EnvManager::cloud_provider_api_key_name(
                            provider_name_buf_, endpoint_url_buf_);
                        std::string key = read_provider_key(provider_name_buf_, endpoint_url_buf_);
                        std::strncpy(api_key_buf_, key.c_str(), sizeof(api_key_buf_) - 1);
                        api_key_buf_[sizeof(api_key_buf_) - 1] = '\0';
                        // Suggest a default free model for OpenCode Zen if none set
                        if (key_name == "OPENCODE_ZEN_API_KEY" && model_id_buf_[0] == '\0') {
                            std::strncpy(model_id_buf_, "deepseek-v4-flash-free", sizeof(model_id_buf_) - 1);
                            model_id_buf_[sizeof(model_id_buf_) - 1] = '\0';
                        }
                        if (key_name == "POLLINATIONS_API_KEY" && model_id_buf_[0] == '\0') {
                            std::strncpy(model_id_buf_, "openai-fast", sizeof(model_id_buf_) - 1);
                            model_id_buf_[sizeof(model_id_buf_) - 1] = '\0';
                        }
                        if (key_name == "CUSTOM_CLOUD_API_KEY_SUBQ" && model_id_buf_[0] == '\0') {
                            std::strncpy(model_id_buf_, "subq-savant-1.4", sizeof(model_id_buf_) - 1);
                            model_id_buf_[sizeof(model_id_buf_) - 1] = '\0';
                        }
                        models_loaded_ = false; // Invalidate model list on provider change
                        settings_modified_ = true;
                    }
                } else if (current_idx >= saved_base &&
                           current_idx < saved_base + (int)saved.size()) {
                    // Выбрано сохранённое Custom-соединение
                    load_saved_provider(saved[current_idx - saved_base]);
                }
            }
        }

        // Endpoint URL
        ImGui::Text(TR("cloud.endpoint"));
        ImGui::SameLine(120);
        if (ImGui::InputText("##endpoint", endpoint_url_buf_, sizeof(endpoint_url_buf_))) {
            settings_modified_ = true;
            models_loaded_ = false; // Invalidate model list on endpoint change
        }
        InputTextContextMenu();
        ImGui::SameLine();
        if (ImGui::SmallButton((std::string(TR("cloud.btn_paste")) + "##endpoint").c_str())) {
            const char* clip = ImGui::GetClipboardText();
            if (clip) {
                std::strncpy(endpoint_url_buf_, clip, sizeof(endpoint_url_buf_) - 1);
                endpoint_url_buf_[sizeof(endpoint_url_buf_) - 1] = '\0';
                settings_modified_ = true;
                models_loaded_ = false;
            }
        }

        // API Key
        ImGui::Text(TR("cloud.api_key"));
        ImGui::SameLine(120);
        {
            ImGuiInputTextFlags flags = show_api_key_ ? ImGuiInputTextFlags_None : ImGuiInputTextFlags_Password;
            if (ImGui::InputText("##api_key", api_key_buf_, sizeof(api_key_buf_), flags)) {
                settings_modified_ = true;
                models_loaded_ = false; // Invalidate model list on key change
            }
            InputTextContextMenu();
            ImGui::SameLine();
            if (ImGui::SmallButton(show_api_key_ ? TR("cloud.btn_hide") : TR("cloud.btn_show"))) {
                show_api_key_ = !show_api_key_;
            }
            ImGui::SameLine();
            if (ImGui::SmallButton((std::string(TR("cloud.btn_paste")) + "##api_key").c_str())) {
                const char* clip = ImGui::GetClipboardText();
                if (clip) {
                    std::strncpy(api_key_buf_, clip, sizeof(api_key_buf_) - 1);
                    api_key_buf_[sizeof(api_key_buf_) - 1] = '\0';
                    settings_modified_ = true;
                    models_loaded_ = false;
                }
            }
        }

        // Model ID
        ImGui::Text(TR("cloud.model_id"));
        ImGui::SameLine(120);
        if (ImGui::InputText("##model_id", model_id_buf_, sizeof(model_id_buf_))) {
            settings_modified_ = true;
        }
        InputTextContextMenu();
        ImGui::SameLine();
        if (ImGui::SmallButton((std::string(TR("cloud.btn_paste")) + "##model_id").c_str())) {
            const char* clip = ImGui::GetClipboardText();
            if (clip) {
                std::strncpy(model_id_buf_, clip, sizeof(model_id_buf_) - 1);
                model_id_buf_[sizeof(model_id_buf_) - 1] = '\0';
                settings_modified_ = true;
            }
        }

        ImGui::SameLine();
        ImGui::BeginDisabled(model_id_buf_[0] == '\0' ||
                             looks_like_non_chat_model(model_id_buf_));
        if (ImGui::SmallButton(TR("cloud.sync_session"))) {
            sync_session_role_with_connection();
            settings_modified_ = true;
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip(
                "Записать эту модель в роль session реестра моделей.\n"
                "Применяется по Apply/Save. При смене модели в этом поле\n"
                "роль session обновляется автоматически.");
        }

        /* Поле пустое, а реестр моделей уже настроен: показываем, какая
         * модель обслуживает роль по умолчанию, и даём подставить её одним
         * кликом. Иначе «облако пусто» выглядит как потерянная настройка. */
        if (model_id_buf_[0] == '\0') {
            const auto& routing = settings_.model_routing();
            if (routing.enabled && !routing.roles.empty()) {
                const std::string role_name = routing.default_role.empty()
                                                  ? "session"
                                                  : routing.default_role;
                const llama_gui::core::RoutingModel* route_model = nullptr;
                for (const auto& role : routing.roles) {
                    if (role.name != role_name) continue;
                    for (const auto& m : routing.models) {
                        if (m.name == role.model) {
                            route_model = &m;
                            break;
                        }
                    }
                    break;
                }
                if (route_model) {
                    ImGui::TextColored(
                        ImVec4(0.2f, 1.0f, 0.2f, 1.0f),
                        "Модель не выбрана. В реестре роль %s → %s",
                        role_name.c_str(), route_model->model_id.c_str());
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Подставить##from_registry")) {
                        std::strncpy(provider_name_buf_,
                                     route_model->provider.c_str(),
                                     sizeof(provider_name_buf_) - 1);
                        provider_name_buf_[sizeof(provider_name_buf_) - 1] = '\0';
                        for (const auto& p : routing.providers) {
                            if (p.name != route_model->provider) continue;
                            std::strncpy(endpoint_url_buf_,
                                         p.endpoint_url.c_str(),
                                         sizeof(endpoint_url_buf_) - 1);
                            endpoint_url_buf_[sizeof(endpoint_url_buf_) - 1] = '\0';
                            break;
                        }
                        std::strncpy(model_id_buf_,
                                     route_model->model_id.c_str(),
                                     sizeof(model_id_buf_) - 1);
                        model_id_buf_[sizeof(model_id_buf_) - 1] = '\0';
                        settings_modified_ = true;
                    }
                }
            }
        }

        /* Image/video-модель можно ввести руками или получить из старого
         * профиля. Молча оставлять её в чате нельзя: агент упадёт на
         * первом же запросе (провайдер отвечает «Use /v1/images/generations»). */
        if (looks_like_non_chat_model(model_id_buf_) ||
            (!settings_.image().model_id.empty() &&
             settings_.image().model_id == model_id_buf_)) {
            ImGui::TextColored(
                ImVec4(1.0f, 0.7f, 0.0f, 1.0f),
                "Это image/video-модель: для чата не подходит. Добавляйте её "
                "на вкладке «Модели» → «Изображения».");
        }

        // Load models button
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("cloud.load_models")) && !models_loading_) {
            fetch_models();
        }

        // Probe every listed model with a minimal chat request (sequential,
        // with pauses — public endpoints enforce strict per-model rate limits)
        ImGui::SameLine();
        if (ImGui::SmallButton(checking_ ? TR("general.loading") : TR("cloud.check_models")) && !checking_ && models_loaded_) {
            start_model_checks();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Send a tiny test request to each model and show\n"
                              "which ones actually answer (latency / HTTP error).\n"
                              "\"Load Models\" first. Sequential to respect rate limits.");
        }

        /* Провайдеры: ровно две операции — добавить и удалить. Обе через
         * диалоги, без «сохранить под именем» и скрытых списков. */
        ImGui::Separator();
        ImGui::Text(TR("cloud.providers"));
        if (ImGui::Button(TR("cloud.btn_add_provider"))) {
            add_provider_name_buf_[0] = '\0';
            add_provider_endpoint_buf_[0] = '\0';
            add_provider_key_buf_[0] = '\0';
            add_provider_timeout_ms_ = timeout_ms_ > 0 ? timeout_ms_ : 60000;
            add_provider_preset_ = -1;
            add_provider_error_.clear();
            show_add_provider_popup_ = true;
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("cloud.btn_delete_provider"))) {
            pending_delete_saved_.clear();
            show_manage_providers_popup_ = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "Список всех провайдеров: скрыть встроенный пресет,\n"
                "удалить сохранённого или защитить нужного от удаления.");
        }

        // Timeout
        ImGui::Text(TR("cloud.timeout_ms"));
        ImGui::SameLine(120);
        if (ImGui::InputInt("##timeout", &timeout_ms_, 1000, 5000)) {
            if (timeout_ms_ < 1000) timeout_ms_ = 1000;
            settings_modified_ = true;
        }

        // Max output tokens (0 = unlimited)
        ImGui::Text(TR("cloud.max_output_tokens"));
        ImGui::SameLine(120);
        if (ImGui::InputInt("##max_output_tokens", &max_output_tokens_, 256, 2048)) {
            if (max_output_tokens_ < 0) max_output_tokens_ = 0;
            settings_modified_ = true;
        }
        ImGui::SameLine();
        ImGui::TextDisabled(max_output_tokens_ == 0 ? "(unlimited)" : "");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("0 = no limit (the model/provider decides its own maximum)");
        }

        // Sampling облака. По умолчанию поля не отправляются: у моделей
        // бывают жёсткие ограничения (SubQ Savant принимает только
        // temperature = 1), и локальные chat-настройки их ломали.
        ImGui::Separator();
        ImGui::Text(TR("cloud.sampling_overrides"));

        bool temp_override = temperature_ >= 0.0f;
        if (ImGui::Checkbox(TR("cloud.override_temp"), &temp_override)) {
            temperature_ = temp_override ? 1.0f : -1.0f;
            settings_modified_ = true;
        }
        if (temp_override) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(180.0f);
            if (ImGui::SliderFloat("##cloud_temperature", &temperature_, 0.0f, 2.0f, "%.2f")) {
                settings_modified_ = true;
            }
        } else {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", TR("cloud.provider_default"));
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("When off, temperature is not sent at all and the provider/model default applies.\n"
                              "SubQ Savant only accepts temperature = 1, so leave this off for it.");
        }

        bool top_p_override = top_p_ >= 0.0f;
        if (ImGui::Checkbox(TR("cloud.override_top_p"), &top_p_override)) {
            top_p_ = top_p_override ? 1.0f : -1.0f;
            settings_modified_ = true;
        }
        if (top_p_override) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(180.0f);
            if (ImGui::SliderFloat("##cloud_top_p", &top_p_, 0.0f, 1.0f, "%.2f")) {
                settings_modified_ = true;
            }
        } else {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", TR("cloud.provider_default"));
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("When off, top_p is not sent at all and the provider/model default applies.");
        }

        // Reasoning / thinking mode (для поддерживающих моделей: GLM, DeepSeek, o-серия)
        ImGui::Separator();
        if (ImGui::Checkbox(TR("cloud.enable_reasoning"), &reasoning_enabled_)) {
            settings_modified_ = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Enable chain-of-thought for models that support it (GLM, DeepSeek, OpenAI o-series).\n"
                              "When off, thinking is disabled (required for GLM-4.7 to return content).");
        }

        if (ImGui::SliderInt(TR("cloud.reasoning_budget"), &reasoning_budget_, 0, 16384,
                             reasoning_budget_ == 0 ? "provider default" : "%d")) {
            if (reasoning_budget_ < 0) reasoning_budget_ = 0;
            settings_modified_ = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Max tokens spent on reasoning (0 = provider/model default).\n"
                              "Only used when thinking is enabled.");
        }

        // Прокси (Tor / SOCKS5)
        ImGui::Separator();
        ImGui::Text(TR("cloud.proxy_tor"));
        ImGui::SameLine(120);
        if (ImGui::Checkbox(TR("cloud.route_tor"), &use_tor_)) {
            settings_modified_ = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Route all cloud API requests through Tor (SOCKS5 proxy).\n"
                              "Requires Tor running on the specified address (default: 127.0.0.1:9050).\n"
                              "Uses socks5h:// for DNS resolution through Tor as well.");
        }
        if (use_tor_) {
            ImGui::Text(TR("cloud.socks5_host"));
            ImGui::SameLine(120);
            if (ImGui::InputText("##socks5_host", socks5_proxy_host_buf_, sizeof(socks5_proxy_host_buf_))) {
                settings_modified_ = true;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Tor SOCKS5 proxy address (default: 127.0.0.1:9050).\n"
                                  "Change if Tor listens on a different port or address.");
            }

            // Tor Bridge Management
            ImGui::Separator();
            ImGui::Text(TR("cloud.tor_bridges"));

            // Текущие мосты
            if (!current_bridges_.empty()) {
                ImGui::Text(TR("cloud.current_bridges"), (int)current_bridges_.size());
                for (size_t i = 0; i < current_bridges_.size(); i++) {
                    const auto& b = current_bridges_[i];
                    std::string label = b.transport + " " + b.address;
                    if (b.valid) {
                        ImGui::TextColored(ImVec4(0.2f, 1.0f, 0.2f, 1.0f), "%s", label.c_str());
                    } else if (b.latency_ms > 0) {
                        ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", label.c_str());
                    } else {
                        ImGui::Text("  %s", label.c_str());
                    }
                }
            } else if (!bridges_loading_) {
                ImGui::TextDisabled("%s", TR("cloud.no_bridges"));
            }

            // Кнопки управления
            if (bridges_loading_) {
                ImGui::TextColored(ImVec4(1.0f, 1.0f, 0.0f, 1.0f), "Loading bridges...");
                if (ImGui::SmallButton(TR("cloud.btn_cancel_op"))) {
                    bridges_cancelled_ = true;
                }
            } else if (bridges_validating_) {
                ImGui::TextColored(ImVec4(1.0f, 1.0f, 0.0f, 1.0f),
                                   "Validating bridges... %d/%d",
                                   bridges_valid_count_, bridges_total_count_);
                if (ImGui::SmallButton(TR("cloud.btn_cancel_op"))) {
                    bridges_cancelled_ = true;
                }
            } else {
                if (ImGui::SmallButton(TR("cloud.btn_fetch_bridges"))) {
                    bridges_loading_ = true;
                    bridges_cancelled_ = false;
                    bridge_fetch_status_ = "";
                    bridges_thread_ = std::thread([this]() {
                        llama_gui::core::TorBridgeManager mgr;
                        auto new_bridges = mgr.fetch_bridges("obfs4", 5);
                        if (!bridges_cancelled_ && !new_bridges.empty()) {
                            current_bridges_ = std::move(new_bridges);
                            bridge_fetch_status_ = "Fetched " + std::to_string(current_bridges_.size()) + " bridges";
                        } else if (bridges_cancelled_) {
                            bridge_fetch_status_ = "Cancelled";
                        } else {
                            bridge_fetch_status_ = "Failed to fetch bridges (is Tor running?)";
                        }
                        bridges_loading_ = false;
                    });
                }
                ImGui::SameLine();
                if (ImGui::SmallButton(TR("cloud.btn_validate_all")) && !current_bridges_.empty()) {
                    bridges_validating_ = true;
                    bridges_cancelled_ = false;
                    bridges_valid_count_ = 0;
                    bridges_total_count_ = current_bridges_.size();
                    validate_thread_ = std::thread([this]() {
                        llama_gui::core::TorBridgeManager mgr;
                        mgr.validate_all_bridges(current_bridges_, "https://api.ipify.org", 10000,
                            [this](int cur, int total) {
                                bridges_valid_count_ = cur;
                                bridges_total_count_ = total;
                            });
                        bridges_validating_ = false;
                    });
                }
                ImGui::SameLine();
                if (ImGui::SmallButton(TR("cloud.btn_apply_bridges")) && !current_bridges_.empty()) {
                    // Отфильтровываем только валидные мосты
                    std::vector<llama_gui::core::TorBridgeManager::BridgeInfo> valid_bridges;
                    for (const auto& b : current_bridges_) {
                        if (b.valid) valid_bridges.push_back(b);
                    }
                    if (!valid_bridges.empty()) {
                        llama_gui::core::TorBridgeManager mgr;
                        if (mgr.write_bridges_to_torrc(valid_bridges)) {
                            tor_restarting_ = true;
                            std::thread([this]() {
                                llama_gui::core::TorBridgeManager mgr;
                                mgr.restart_tor();
                                tor_restarting_ = false;
                            }).detach();
                        }
                    }
                }
                ImGui::SameLine();
                if (ImGui::SmallButton(TR("cloud.btn_read_current"))) {
                    llama_gui::core::TorBridgeManager mgr;
                    current_bridges_ = mgr.read_bridges_from_torrc();
                }

                if (!bridge_fetch_status_.empty()) {
                    ImGui::TextDisabled("%s", bridge_fetch_status_.c_str());
                }
                if (tor_restarting_) {
                    ImGui::TextColored(ImVec4(1.0f, 1.0f, 0.0f, 1.0f), "Restarting Tor...");
                }
            }
        }

        // Стоимость токенов (расход денег)
        ImGui::Separator();
        ImGui::Text(TR("cloud.cost_title"));
        if (ImGui::Checkbox(TR("cloud.auto_price"), &auto_price_)) {
            settings_modified_ = true;
            // При включении авто — подтягиваем тариф из каталога models.dev,
            // иначе из встроенных пресетов.
            if (auto_price_) {
                double pin = 0.0, pout = 0.0;
                auto& catalog = ModelCatalog::instance();
                catalog.ensure_loaded();
                if (catalog.lookup_price(endpoint_url_buf_, model_id_buf_, pin, pout) ||
                    get_preset_price(model_id_buf_, pin, pout)) {
                    price_input_per_1m_ = pin;
                    price_output_per_1m_ = pout;
                }
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Подставляет цену из каталога models.dev (по endpoint и модели).\n"
                              "Если модели в каталоге нет — из встроенной таблицы.\n"
                              "Для бесплатных моделей цена = 0 (расход $0.00).");
        }

        if (auto_price_) {
            // Показываем цену каталога, иначе — пресетную (только для чтения)
            double pin = 0.0, pout = 0.0;
            auto& catalog = ModelCatalog::instance();
            catalog.ensure_loaded();
            const bool from_catalog =
                catalog.lookup_price(endpoint_url_buf_, model_id_buf_, pin, pout);
            const bool found =
                from_catalog || get_preset_price(model_id_buf_, pin, pout);
            ImGui::Indent();
            if (found) {
                ImGui::Text("Input:  $%.4g / 1M", pin);
                ImGui::Text("Output: $%.4g / 1M", pout);
                if (!from_catalog) {
                    ImGui::TextDisabled("(preset table, no catalog entry)");
                }
            } else {
                ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f),
                                   "No preset for '%s' — set manual price below", model_id_buf_);
                auto_price_ = false;  // Авто не сработало — переключаем на ручной ввод
            }
            ImGui::Unindent();
        } else {
            ImGui::Text(TR("cloud.cost_input_label"));
            ImGui::SameLine(120);
            if (ImGui::InputDouble("##price_in", &price_input_per_1m_, 0.01, 0.5, "%.4f")) {
                if (price_input_per_1m_ < 0) price_input_per_1m_ = 0;
                settings_modified_ = true;
            }
            ImGui::Text(TR("cloud.cost_output_label"));
            ImGui::SameLine(120);
            if (ImGui::InputDouble("##price_out", &price_output_per_1m_, 0.01, 0.5, "%.4f")) {
                if (price_output_per_1m_ < 0) price_output_per_1m_ = 0;
                settings_modified_ = true;
            }
        }

        // Model list (if loaded)
        if (models_loaded_ || models_loading_) {
            render_model_list();
        }

        ImGui::Separator();

        // Recent models
        if (!cp.recent_models.empty()) {
            if (ImGui::CollapsingHeader(TR("cloud.recent_models"))) {
                for (size_t i = 0; i < cp.recent_models.size(); i++) {
                    const auto& rm = cp.recent_models[i];
                    /* Та же причина, что у списка моделей: недавняя
                     * image-модель не должна предлагаться для чата. */
                    if (looks_like_non_chat_model(rm.id)) continue;
                    if (!settings_.image().model_id.empty() &&
                        rm.id == settings_.image().model_id) {
                        continue;
                    }
                    std::string label = rm.id;
                    if (rm.provider_name.empty()) {
                        label += " (?)";
                    }
                    bool is_selected = (rm.id == model_id_buf_);
                    if (ImGui::RadioButton(label.c_str(), is_selected)) {
                        std::strncpy(model_id_buf_, rm.id.c_str(), sizeof(model_id_buf_) - 1);
                        model_id_buf_[sizeof(model_id_buf_) - 1] = '\0';
                        if (!rm.provider_name.empty()) {
                            std::strncpy(provider_name_buf_, rm.provider_name.c_str(), sizeof(provider_name_buf_) - 1);
                            provider_name_buf_[sizeof(provider_name_buf_) - 1] = '\0';
                            if (!rm.endpoint_url.empty()) {
                                const std::string recent_endpoint =
                                    normalize_api_base_url(rm.endpoint_url);
                                std::strncpy(endpoint_url_buf_, recent_endpoint.c_str(), sizeof(endpoint_url_buf_) - 1);
                                endpoint_url_buf_[sizeof(endpoint_url_buf_) - 1] = '\0';
                            }
                            // Ключ хранится по слоту провайдера — подтягиваем его
                            std::string saved_key = read_provider_key(rm.provider_name, rm.endpoint_url);
                            std::strncpy(api_key_buf_, saved_key.c_str(), sizeof(api_key_buf_) - 1);
                            api_key_buf_[sizeof(api_key_buf_) - 1] = '\0';
                        }
                        settings_modified_ = true;
                    }
                    ImGui::SameLine();
                    std::string del_label = "X##del_" + std::to_string(i);
                    if (ImGui::SmallButton(del_label.c_str())) {
                        cp.recent_models.erase(cp.recent_models.begin() + i);
                        if (is_selected) {
                            model_id_buf_[0] = '\0';
                        }
                        settings_modified_ = true;
                        break;
                    }
                }
                ImGui::Separator();
            }
        }

        // Status (провайдер активен при наличии ключа — либо когда ключ не нужен)
        bool preset_requires_key = true;
        for (const auto& p : get_presets()) {
            if (std::string(provider_name_buf_) == p.name) {
                preset_requires_key = p.requires_key;
                break;
            }
        }
        bool has_credentials = (api_key_buf_[0] != '\0') || !preset_requires_key;
        if (cp.enabled && has_credentials && model_id_buf_[0] != '\0') {
            ImGui::TextColored(ImVec4(0.0f, 1.0f, 0.0f, 1.0f), TRF("cloud.status_active", "Cloud provider: active (%s)%s"),
                               model_id_buf_, preset_requires_key ? "" : " [public endpoint]");
        } else if (cp.enabled) {
            ImGui::TextColored(ImVec4(1.0f, 1.0f, 0.0f, 1.0f), "%s",
                               has_credentials
                                   ? TR("cloud.status_no_model")
                                   : TR("cloud.status_no_key"));
        } else {
            ImGui::Text(TR("cloud.using_local"));
        }

        ImGui::Separator();

            ImGui::EndTabItem();
        }

        /* Реестр моделей: общий для текста и изображений, с деталями только
         * выбранной записи. */
        if (ImGui::BeginTabItem(TR("cloud.models_tab"))) {
            render_model_registry();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();

        ImGui::Separator();

        // Buttons
        if (ImGui::Button(TR("cloud.btn_apply"))) {
            save_to_settings();
            check_model_changed();
            settings_modified_ = false;
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("cloud.btn_save"))) {
            save_to_settings();
            check_model_changed();
            std::string profile = settings_.get_current_profile_name();
            if (!profile.empty()) {
                settings_.save_profile(profile);
            }
            settings_modified_ = false;
            is_open_ = false;
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("cloud.btn_cancel"))) {
            is_open_ = false;
            settings_modified_ = false;
        }

        render_provider_dialogs();
    }
    ImGui::End();
}

// ============================================================================
// Диалоги «Добавить провайдера» / «Удалить провайдера»
// ============================================================================
void CloudServicesDialog::render_provider_dialogs() {
    if (show_add_provider_popup_) {
        ImGui::OpenPopup(TR("cloud.add_provider.title_new"));
        show_add_provider_popup_ = false;
    }
    if (ImGui::BeginPopupModal(TR("cloud.add_provider.title_new"), nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        const auto& presets = get_presets();

        ImGui::TextUnformatted(TR("cloud.add_provider.title_new"));
        ImGui::TextDisabled("%s", TR("cloud.add_provider.desc"));
        ImGui::Separator();

        ImGui::Text(TR("cloud.add_provider.preset"));
        ImGui::SameLine(140);
        ImGui::SetNextItemWidth(320.0f);
        const char* preset_preview = "Выберите готовый endpoint...";
        if (add_provider_preset_ >= 0 &&
            add_provider_preset_ < static_cast<int>(presets.size())) {
            preset_preview = presets[add_provider_preset_].name;
        }
        if (ImGui::BeginCombo("##conn_provider_preset", preset_preview)) {
            const auto& hidden = settings_.cloud_provider().hidden_presets;
            for (int i = 0; i < static_cast<int>(presets.size()); ++i) {
                if (std::string(presets[i].name) == "Custom") continue;
                if (std::find(hidden.begin(), hidden.end(),
                              std::string(presets[i].name)) != hidden.end()) {
                    continue;
                }
                if (ImGui::Selectable(presets[i].name, add_provider_preset_ == i)) {
                    add_provider_preset_ = i;
                    std::strncpy(add_provider_name_buf_, presets[i].name,
                                 sizeof(add_provider_name_buf_) - 1);
                    add_provider_name_buf_[sizeof(add_provider_name_buf_) - 1] = '\0';
                    std::strncpy(add_provider_endpoint_buf_, presets[i].endpoint,
                                 sizeof(add_provider_endpoint_buf_) - 1);
                    add_provider_endpoint_buf_[sizeof(add_provider_endpoint_buf_) - 1] = '\0';
                }
            }
            ImGui::EndCombo();
        }

        ImGui::Text(TR("cloud.add_provider.name"));
        ImGui::SameLine(140);
        ImGui::SetNextItemWidth(320.0f);
        ImGui::InputText("##conn_provider_name", add_provider_name_buf_,
                         sizeof(add_provider_name_buf_));
        InputTextContextMenu();

        ImGui::Text(TR("cloud.endpoint"));
        ImGui::SameLine(140);
        ImGui::SetNextItemWidth(320.0f);
        ImGui::InputText("##conn_provider_endpoint", add_provider_endpoint_buf_,
                         sizeof(add_provider_endpoint_buf_));
        InputTextContextMenu();

        ImGui::Text(TR("cloud.api_key"));
        ImGui::SameLine(140);
        ImGui::SetNextItemWidth(270.0f);
        ImGui::InputText("##conn_provider_key", add_provider_key_buf_,
                         sizeof(add_provider_key_buf_),
                         add_provider_show_key_ ? ImGuiInputTextFlags_None
                                                : ImGuiInputTextFlags_Password);
        InputTextContextMenu();
        ImGui::SameLine();
        if (ImGui::SmallButton(add_provider_show_key_ ? "Скрыть" : "Показать")) {
            add_provider_show_key_ = !add_provider_show_key_;
        }

        ImGui::Text(TR("cloud.add_provider.timeout"));
        ImGui::SameLine(140);
        ImGui::SetNextItemWidth(160.0f);
        if (ImGui::InputInt("##conn_provider_timeout", &add_provider_timeout_ms_,
                            1000, 5000)) {
            if (add_provider_timeout_ms_ < 1000) add_provider_timeout_ms_ = 1000;
        }

        if (!add_provider_error_.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s",
                               add_provider_error_.c_str());
        }

        ImGui::Separator();
        if (ImGui::Button(TR("cloud.add_provider.btn_add"), ImVec2(120.0f, 0.0f))) {
            const std::string name = trim_copy(add_provider_name_buf_);
            const std::string endpoint =
                normalize_provider_endpoint(add_provider_endpoint_buf_);
            bool preset_name = false;
            const ProviderPreset* matched_preset = nullptr;
            for (const auto& p : presets) {
                if (name == p.name) {
                    preset_name = true;
                    matched_preset = &p;
                }
            }
            if (name.empty()) {
                add_provider_error_ = "Введите имя провайдера.";
            } else if (preset_name && matched_preset) {
                /* Имя встроенного пресета: это не новый провайдер, а выбор
                 * уже существующего. Переключаем подключение на него. */
                std::strncpy(provider_name_buf_, matched_preset->name,
                             sizeof(provider_name_buf_) - 1);
                provider_name_buf_[sizeof(provider_name_buf_) - 1] = '\0';
                std::strncpy(endpoint_url_buf_, matched_preset->endpoint,
                             sizeof(endpoint_url_buf_) - 1);
                endpoint_url_buf_[sizeof(endpoint_url_buf_) - 1] = '\0';
                const std::string key =
                    read_provider_key(provider_name_buf_, endpoint_url_buf_);
                std::strncpy(api_key_buf_, key.c_str(),
                             sizeof(api_key_buf_) - 1);
                api_key_buf_[sizeof(api_key_buf_) - 1] = '\0';
                models_loaded_ = false;
                settings_modified_ = true;
                ImGui::CloseCurrentPopup();
            } else if (endpoint.empty()) {
                add_provider_error_ = "Введите endpoint.";
            } else {
                auto& cp = settings_.cloud_provider();
                auto it = std::find_if(
                    cp.saved_providers.begin(), cp.saved_providers.end(),
                    [&name](const llama_gui::core::CloudSavedProvider& s) {
                        return s.name == name;
                    });
                llama_gui::core::CloudSavedProvider sp;
                sp.name = name;
                sp.endpoint_url = endpoint;
                sp.timeout_ms = add_provider_timeout_ms_ > 0
                                    ? add_provider_timeout_ms_
                                    : 60000;
                if (it != cp.saved_providers.end()) {
                    it->name = name;
                    it->endpoint_url = endpoint;
                    it->timeout_ms = sp.timeout_ms;
                } else {
                    cp.saved_providers.push_back(sp);
                    it = cp.saved_providers.end() - 1;
                }

                const std::string key_name =
                    EnvManager::cloud_provider_api_key_name(name, endpoint);
                if (add_provider_key_buf_[0] != '\0') {
                    EnvManager::write_key(key_name, add_provider_key_buf_,
                                          settings_.get_profiles_directory());
                }

                model_id_buf_[0] = '\0';
                load_saved_provider(*it);
                settings_modified_ = true;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("cloud.add_provider.btn_cancel"), ImVec2(120.0f, 0.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (show_manage_providers_popup_) {
        ImGui::OpenPopup(TR("cloud.manage_providers.title"));
        show_manage_providers_popup_ = false;
    }
    ImGui::SetNextWindowSize(ImVec2(700.0f, 0.0f), ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal(TR("cloud.manage_providers.title"), nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        auto& cp = settings_.cloud_provider();

        const auto is_hidden = [&cp](const std::string& name) {
            return std::find(cp.hidden_presets.begin(),
                             cp.hidden_presets.end(),
                             name) != cp.hidden_presets.end();
        };
        const auto is_locked = [&cp](const std::string& name) {
            return std::find(cp.locked_providers.begin(),
                             cp.locked_providers.end(),
                             name) != cp.locked_providers.end();
        };
        const auto set_locked = [&cp](const std::string& name, bool locked) {
            auto& list = cp.locked_providers;
            auto it = std::find(list.begin(), list.end(), name);
            if (locked && it == list.end()) {
                list.push_back(name);
            } else if (!locked && it != list.end()) {
                list.erase(it);
            }
        };
        const auto switch_to_custom = [this]() {
            std::strncpy(provider_name_buf_, "Custom",
                         sizeof(provider_name_buf_) - 1);
            provider_name_buf_[sizeof(provider_name_buf_) - 1] = '\0';
            endpoint_url_buf_[0] = '\0';
            const std::string key = read_provider_key("Custom", "");
            std::strncpy(api_key_buf_, key.c_str(), sizeof(api_key_buf_) - 1);
            api_key_buf_[sizeof(api_key_buf_) - 1] = '\0';
            model_id_buf_[0] = '\0';
            models_loaded_ = false;
        };

        ImGui::TextDisabled(
            "«Скрыть» убирает встроенный пресет из списка (вернуть можно "
            "здесь же). «Защищён» запрещает удаление и скрытие.");
        ImGui::Separator();

        ImGui::TextUnformatted(TR("cloud.manage_providers.builtin"));
        ImGui::BeginChild("##manage_presets", ImVec2(0, 190),
                          ImGuiChildFlags_Borders);
        for (const auto& p : get_presets()) {
            ImGui::PushID(p.name);
            const bool hidden = is_hidden(p.name);
            const bool locked = is_locked(p.name);
            const bool active = std::string(provider_name_buf_) == p.name;

            ImGui::TextUnformatted(p.name);
            ImGui::SameLine();
            ImGui::TextDisabled("%s",
                                p.endpoint[0] ? p.endpoint : "(endpoint не нужен)");
            ImGui::SameLine(380.0f);
            if (hidden) {
                if (ImGui::SmallButton(TR("cloud.manage_providers.restore"))) {
                    auto& list = cp.hidden_presets;
                    list.erase(std::remove(list.begin(), list.end(),
                                           std::string(p.name)),
                               list.end());
                }
            } else {
                ImGui::BeginDisabled(locked || active);
                if (ImGui::SmallButton(TR("cloud.manage_providers.hide"))) {
                    cp.hidden_presets.push_back(p.name);
                }
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    if (active) {
                        ImGui::SetTooltip(
                            "Активный провайдер: сначала переключитесь на "
                            "другого.");
                    } else if (locked) {
                        ImGui::SetTooltip("Провайдер защищён от удаления.");
                    }
                }
            }
            if (active) {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(0.2f, 1.0f, 0.2f, 1.0f),
                                   "используется");
            }
            ImGui::SameLine();
            bool lock = locked;
            if (ImGui::Checkbox("защищён", &lock)) set_locked(p.name, lock);
            ImGui::PopID();
        }
        ImGui::EndChild();

        ImGui::TextUnformatted(TR("cloud.manage_providers.saved"));
        ImGui::BeginChild("##manage_saved", ImVec2(0, 200),
                          ImGuiChildFlags_Borders);
        if (cp.saved_providers.empty()) {
            ImGui::TextDisabled("%s", TR("cloud.manage_providers.no_saved"));
        }
        for (std::size_t i = 0; i < cp.saved_providers.size();) {
            const llama_gui::core::CloudSavedProvider& sp =
                cp.saved_providers[i];
            ImGui::PushID(sp.name.c_str());
            const bool locked = is_locked(sp.name);
            const bool active = std::string(provider_name_buf_) == sp.name;

            ImGui::TextUnformatted(sp.name.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("%s", sp.endpoint_url.c_str());
            ImGui::SameLine(420.0f);
            if (pending_delete_saved_ == sp.name) {
                ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.0f, 1.0f), "Удалить?");
                ImGui::SameLine();
                if (ImGui::SmallButton(TR("cloud.manage_providers.yes"))) {
                    if (active) switch_to_custom();
                    cp.saved_providers.erase(
                        cp.saved_providers.begin() +
                        static_cast<std::ptrdiff_t>(i));
                    pending_delete_saved_.clear();
                    ImGui::PopID();
                    continue;
                }
                ImGui::SameLine();
                if (ImGui::SmallButton(TR("cloud.manage_providers.no"))) pending_delete_saved_.clear();
            } else {
                ImGui::BeginDisabled(locked);
                if (ImGui::SmallButton(TR("cloud.manage_providers.delete"))) {
                    pending_delete_saved_ = sp.name;
                }
                ImGui::EndDisabled();
                if (locked &&
                    ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip("Провайдер защищён от удаления.");
                }
            }
            if (active) {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(0.2f, 1.0f, 0.2f, 1.0f),
                                   "используется");
            }
            ImGui::SameLine();
            bool lock = locked;
            if (ImGui::Checkbox("защищён", &lock)) set_locked(sp.name, lock);
            ImGui::PopID();
            ++i;
        }
        ImGui::EndChild();

        ImGui::TextDisabled("%s", TR("cloud.manage_providers.key_note"));

        ImGui::Separator();
        if (!cp.hidden_presets.empty()) {
            if (ImGui::Button(TR("cloud.manage_providers.restore_all"))) {
                cp.hidden_presets.clear();
            }
            ImGui::SameLine();
        }
        if (ImGui::Button(TR("cloud.manage_providers.close"), ImVec2(120.0f, 0.0f))) {
            pending_delete_saved_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

} // namespace ui
} // namespace llama_gui

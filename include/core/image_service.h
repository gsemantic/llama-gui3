#pragma once

/*
 * image_service.h — генерация изображений в хосте (P1).
 *
 * ЧТО ЗДЕСЬ, А ЧЕГО НЕТ
 * --------------------
 * Здесь вся логика, независимая от плагинов: HTTP-вызов провайдера, разбор
 * ответа, выбор цены, запись файла и метаданных. ABI (start/wait/cancel) и
 * показ в чате живут в plugin_manager и UI: сервис ничего не знает про
 * LlamaPluginHost, поэтому проверяется юнит-тестами без плагинной обвязки.
 *
 * ПОЧЕМУ ТРАНСПОРТ И ЦЕНА — ФУНКЦИИ
 * ---------------------------------
 * Сеть и models.dev в тесте должны отсутствовать: HTTP подменяется
 * ImageHttpTransport (локальный fake), цена — ImagePriceLookup. Боевые
 * значения по умолчанию: libcurl и ModelCatalog. Тест, который ходит в сеть
 * или читает пользовательский кэш, проверяет не наш код, а чужую доступность.
 *
 * ENDPOINT И КЛЮЧ НЕ ПРИХОДЯТ ОТ ВЫЗЫВАЮЩЕГО
 * -----------------------------------------
 * В запросе нет ни URL, ни ключа, ни каталога вывода: всё это только из
 * настроек хоста. Иначе плагин мог бы направить запрос на произвольный
 * адрес (SSRF) или записать файл куда угодно.
 */

#include <atomic>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace llama_gui {
namespace core {

class ImageUsageLedger;

/* Референс для image-to-image: одно входное изображение.
 *
 * Почему байты, а не строка URL: хост сам скачивает URL или читает файл и
 * отправляет провайдеру data-URL. Так MIME и размер проверяются ДО платного
 * вызова, а хеш содержимого годится для дедупликации. */
struct ImageReference {
    enum class Source { none, url, path };
    Source source = Source::none;
    std::string url;   // http(s) или data: URL
    std::string path;  // локальный файл
    std::string bytes; // заполняется хостом после проверки
    std::string media_type;

    bool empty() const { return source == Source::none; }
};

struct ImageRequest {
    std::string prompt;
    /* OpenAI-совместимая схема отдельного поля не имеет, поэтому при
     * непустом значении склеивается с prompt как "\n\nAvoid: ...". */
    std::string negative_prompt;
    std::string size;
    std::string model;   // пусто = модель из настроек
    int n = 1;           // v1 поддерживает только 1
    bool force = false;  // перегенерировать даже при готовом файле
    ImageReference reference;
};

struct ImageFileInfo {
    std::string path;
    std::string media_type;
    long long bytes = 0;
    int width = 0;       // 0 = неизвестно (в v1 читается только у PNG)
    int height = 0;
};

struct ImageResult {
    bool ok = false;
    std::string code;
    std::string error;
    std::vector<ImageFileInfo> files;
    std::string model;
    std::string provider;
    /* "generate" или "edit": по этому полю видно, участвовал ли референс.
     * Подмена одного другим запрещена. */
    std::string mode;
    std::string reference_sha256;
    /* nullopt = цена неизвестна. Ноль здесь означал бы «бесплатно»,
     * а это разные утверждения. */
    std::optional<double> cost_usd;
    std::string price_source;  // override | catalog | unknown | cached
};

struct ImageHttpRequest {
    std::string url;
    bool post = false;
    std::string body;
    std::string content_type;
    std::string authorization;  // готовое значение заголовка, без "Bearer "
    int timeout_ms = 180000;
    std::size_t max_bytes = 64u * 1024u * 1024u;
};

struct ImageHttpResponse {
    bool ok = false;
    long status = 0;
    std::string body;
    std::string error;
};

/* cancel проверяется по ходу передачи; nullptr = не отменяем. */
using ImageHttpTransport =
    std::function<ImageHttpResponse(const ImageHttpRequest&, const std::atomic<bool>*)>;

/* Возвращает цену за одно изображение в USD или nullopt, если каталог
 * ничего не знает. Токенные цены models.dev сами по себе НЕ являются ценой
 * изображения и подставляться сюда не должны. */
using ImagePriceLookup =
    std::function<std::optional<double>(const std::string& endpoint_url,
                                       const std::string& model_id)>;

struct ImageServiceConfig {
    bool enabled = false;
    std::string provider_name;
    std::string endpoint_url;  // база, например https://apihub.agnes-ai.com/v1
    std::string model_id;
    std::string api_key;
    std::string data_dir;      // сюда кладётся images/ при пустом output_dir
    std::string output_dir;    // пусто = <data_dir>/images
    int timeout_ms = 180000;
    double price_per_image = -1.0;  // < 0 = спросить каталог
    double max_cost_per_session = 0.0;
    bool require_known_price = false;
};

class ImageService {
public:
    /* usage != nullptr — журнал, в который пишется каждый РЕАЛЬНЫЙ вызов
     * провайдера (кэш-попадания не пишутся: денег они не стоят). */
    ImageService(ImageServiceConfig config,
                 ImageHttpTransport transport = {},
                 ImagePriceLookup price_lookup = {},
                 ImageUsageLedger* usage = nullptr);

    /* Один вызов провайдера. В P2 будет обёрнут в start/wait/cancel;
     * блокирует только вызывающий поток, не UI. */
    ImageResult generate(const ImageRequest& request,
                         const std::atomic<bool>* cancel = nullptr);

    const ImageServiceConfig& config() const { return config_; }
    /* Сменить настройки между вызовами, сохранив накопленную стоимость
     * сессии: лимит `max_cost_per_session` должен переживать правку настроек,
     * иначе он обнулялся бы при каждом изменении конфига. */
    void set_config(const ImageServiceConfig& config) { config_ = config; }
    double session_cost_usd() const { return session_cost_; }
    void reset_session_cost() { session_cost_ = 0.0; }

    // --- Чистые помощники: проверяются без сети и файлов ---
    static bool parse_request_json(const std::string& text, ImageRequest& out,
                                   std::string& error);
    static std::string result_to_json(const ImageResult& result);
    static std::string build_request_body(const ImageRequest& request,
                                         const std::string& model);
    static std::string file_stem(const ImageRequest& request,
                                const std::string& model);
    static std::string images_endpoint(const std::string& base_url);
    static bool is_within_directory(const std::string& root,
                                    const std::string& path);
    static std::string extension_for_mime(const std::string& mime);

    /* Боевой транспорт на libcurl или пустой std::function, если хост
     * собран без CURL. */
    static ImageHttpTransport default_transport();

private:
    std::string resolved_output_dir() const;
    bool resolve_reference(ImageReference& reference,
                           const std::atomic<bool>* cancel,
                           ImageResult& result);
    bool fetch_image(const std::string& url, std::string& out,
                     const std::atomic<bool>* cancel, ImageResult& result);
    bool save_image(const std::string& directory, const std::string& stem,
                    int index, const ImageRequest& request,
                    const std::string& model, const std::string& data,
                    ImageResult& result);

    ImageServiceConfig config_;
    ImageHttpTransport transport_;
    ImagePriceLookup price_lookup_;
    ImageUsageLedger* usage_ = nullptr;
    double session_cost_ = 0.0;
};

} // namespace core
} // namespace llama_gui

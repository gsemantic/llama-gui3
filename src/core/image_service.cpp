#include "../include/core/image_service.h"

#include "../include/core/base64.h"
#include "../include/core/image_mime.h"
#include "../include/core/image_usage.h"
#include "../include/core/net_utils.h"
#include "../include/core/sha256.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>

#ifdef USE_CURL
#include <curl/curl.h>
#endif

namespace llama_gui {
namespace core {

namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;

constexpr std::size_t kMaxImageBytes = 20u * 1024u * 1024u;
constexpr std::size_t kMaxProviderResponseBytes = 64u * 1024u * 1024u;
constexpr std::size_t kMaxErrorBodyChars = 400;

std::string trim(const std::string& text) {
    const char* const ws = " \t\r\n";
    const std::size_t begin = text.find_first_not_of(ws);
    if (begin == std::string::npos) return std::string();
    const std::size_t end = text.find_last_not_of(ws);
    return text.substr(begin, end - begin + 1);
}

std::string truncate(const std::string& text, std::size_t limit) {
    if (text.size() <= limit) return text;
    return text.substr(0, limit) + "...";
}

/* Сообщение провайдера: {"error":{"message":"..."}} или {"message":"..."}.
 * Тело не показывается целиком: туда попадают HTML-страницы ошибок на
 * килобайты, и агент получил бы их вместо причины. */
std::string provider_error_message(const std::string& body) {
    const json j = json::parse(body, nullptr, false);
    if (!j.is_discarded() && j.is_object()) {
        if (j.contains("error")) {
            const auto& e = j["error"];
            if (e.is_object() && e.contains("message") && e["message"].is_string()) {
                return e["message"].get<std::string>();
            }
            if (e.is_string()) return e.get<std::string>();
        }
        if (j.contains("message") && j["message"].is_string()) {
            return j["message"].get<std::string>();
        }
    }
    return truncate(trim(body), kMaxErrorBodyChars);
}

bool write_atomic(const fs::path& target, const std::string& data, std::string* error) {
    static std::atomic<unsigned long long> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmp = target.string() + ".part." + std::to_string(stamp) + "." +
                         std::to_string(counter.fetch_add(1));

    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
        if (error) *error = "cannot open temporary file: " + tmp.string();
        return false;
    }
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.flush();
    if (!out) {
        out.close();
        std::error_code ignored;
        fs::remove(tmp, ignored);
        if (error) *error = "cannot write temporary file: " + tmp.string();
        return false;
    }
    out.close();

    std::error_code ec;
    fs::rename(tmp, target, ec);
    if (ec) {
        std::error_code ignored;
        fs::remove(tmp, ignored);
        if (error) *error = "cannot move into place: " + target.string() + ": " + ec.message();
        return false;
    }
    return true;
}

bool read_file(const fs::path& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return in.good() || in.eof();
}

/* Размеры читаются только у PNG: у него они лежат фиксированным полем
 * IHDR. У JPEG/WebP это разбор маркеров, который в v1 ничего не решает:
 * 0 честно означает «неизвестно». */
void png_dimensions(const std::string& data, int& width, int& height) {
    width = 0;
    height = 0;
    if (data.size() < 24) return;
    const auto be32 = [&data](std::size_t p) {
        return (static_cast<unsigned>(static_cast<unsigned char>(data[p])) << 24) |
               (static_cast<unsigned>(static_cast<unsigned char>(data[p + 1])) << 16) |
               (static_cast<unsigned>(static_cast<unsigned char>(data[p + 2])) << 8) |
               static_cast<unsigned>(static_cast<unsigned char>(data[p + 3]));
    };
    width = static_cast<int>(be32(16));
    height = static_cast<int>(be32(20));
}

std::string iso8601_now() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &now);
#else
    gmtime_r(&now, &tm);
#endif
    char buf[32] = {};
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return std::string(buf);
}

/* data:image/png;base64,... */
bool decode_data_url(const std::string& url, std::string& out) {
    if (url.rfind("data:", 0) != 0) return false;
    const std::size_t comma = url.find(',');
    if (comma == std::string::npos) return false;
    const std::string header = url.substr(0, comma);
    if (header.find(";base64") == std::string::npos) return false;
    return base64_decode(url.substr(comma + 1), out);
}

#ifdef USE_CURL
struct CurlBuffer {
    std::string data;
    std::size_t max_bytes = 0;
    bool overflow = false;
};

std::size_t curl_write(char* ptr, std::size_t size, std::size_t nmemb, void* userdata) {
    auto* buf = static_cast<CurlBuffer*>(userdata);
    const std::size_t total = size * nmemb;
    if (buf->max_bytes && buf->data.size() + total > buf->max_bytes) {
        buf->overflow = true;
        return 0;
    }
    buf->data.append(ptr, total);
    return total;
}

int curl_progress(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* cancel = static_cast<const std::atomic<bool>*>(clientp);
    return (cancel && cancel->load()) ? 1 : 0;
}
#endif

}  // namespace

ImageService::ImageService(ImageServiceConfig config,
                           ImageHttpTransport transport,
                           ImagePriceLookup price_lookup,
                           ImageUsageLedger* usage)
    : config_(std::move(config)),
      transport_(std::move(transport)),
      price_lookup_(std::move(price_lookup)),
      usage_(usage) {
    if (!transport_) transport_ = default_transport();
}

std::string ImageService::resolved_output_dir() const {
    if (!config_.output_dir.empty()) return config_.output_dir;
    if (!config_.data_dir.empty()) {
        return (fs::path(config_.data_dir) / "images").string();
    }
    return std::string();
}

std::string ImageService::images_endpoint(const std::string& base_url) {
    /* Та же нормализация, что у чата: профиль мог хранить полный
     * chat-endpoint, и <он>/images/generations дал бы 404. */
    std::string base = normalize_api_base_url(base_url);
    static const std::string kSuffix = "/images/generations";
    if (base.size() >= kSuffix.size() &&
        base.compare(base.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0) {
        return base;
    }
    return base + kSuffix;
}

bool ImageService::is_within_directory(const std::string& root,
                                       const std::string& path) {
    std::error_code ec;
    const fs::path canonical_root = fs::weakly_canonical(fs::path(root), ec);
    if (ec) return false;
    const fs::path canonical_path = fs::weakly_canonical(fs::path(path), ec);
    if (ec) return false;

    const std::string r = canonical_root.string();
    const std::string p = canonical_path.string();
    if (r.empty()) return false;
    if (p == r) return true;

    std::string prefix = r;
    if (prefix.back() != fs::path::preferred_separator) {
        prefix += fs::path::preferred_separator;
    }
    return p.compare(0, prefix.size(), prefix) == 0;
}

std::string ImageService::extension_for_mime(const std::string& mime) {
    if (mime == "image/png") return ".png";
    if (mime == "image/jpeg") return ".jpg";
    if (mime == "image/webp") return ".webp";
    return std::string();
}

std::string ImageService::file_stem(const ImageRequest& request,
                                    const std::string& model) {
    const std::string sep(1, '\x1f');
    return sha256_hex(request.prompt + sep + model + sep + request.size + sep +
                      request.negative_prompt);
}

std::string ImageService::build_request_body(const ImageRequest& request,
                                             const std::string& model) {
    json body;
    body["model"] = model;
    std::string prompt = request.prompt;
    if (!request.negative_prompt.empty()) {
        prompt += "\n\nAvoid: " + request.negative_prompt;
    }
    body["prompt"] = prompt;
    body["n"] = request.n;
    if (!request.size.empty()) body["size"] = request.size;
    /* Просим картинку в base64, а не ссылкой. Agnes отдаёт url на GCS,
     * который анонимно не читается (403), а с response_format=b64_json
     * изображение приходит прямо в ответе. URL остаётся фолбэком для
     * провайдеров, которые это поле игнорируют. */
    body["response_format"] = "b64_json";
    return body.dump();
}

bool ImageService::parse_request_json(const std::string& text,
                                      ImageRequest& out,
                                      std::string& error) {
    const json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        error = "request is not a JSON object";
        return false;
    }
    try {
        if (!j.contains("prompt") || !j["prompt"].is_string()) {
            error = "prompt is required and must be a string";
            return false;
        }
        out.prompt = j["prompt"].get<std::string>();
        out.negative_prompt = j.value("negative_prompt", std::string());
        out.size = j.value("size", std::string());
        out.model = j.value("model", std::string());
        out.n = j.value("n", 1);
        out.force = j.value("force", false);
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
    if (trim(out.prompt).empty()) {
        error = "prompt is empty";
        return false;
    }
    if (out.n < 1) {
        error = "n must be at least 1";
        return false;
    }
    return true;
}

std::string ImageService::result_to_json(const ImageResult& result) {
    json j;
    j["ok"] = result.ok;
    if (!result.ok) {
        j["code"] = result.code;
        j["error"] = result.error;
    }
    if (!result.model.empty()) j["model"] = result.model;
    if (!result.provider.empty()) j["provider"] = result.provider;
    json files = json::array();
    for (const auto& f : result.files) {
        files.push_back({{"path", f.path},
                         {"media_type", f.media_type},
                         {"bytes", f.bytes},
                         {"width", f.width},
                         {"height", f.height}});
    }
    j["files"] = files;
    j["cost_usd"] = result.cost_usd ? json(*result.cost_usd) : json(nullptr);
    j["price_source"] = result.price_source;
    return j.dump();
}

bool ImageService::fetch_image(const std::string& url, std::string& out,
                               const std::atomic<bool>* cancel,
                               ImageResult& result) {
    if (decode_data_url(url, out)) return true;

    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
        result.ok = false;
        result.code = "provider_error";
        result.error = "image URL is neither http(s) nor data:";
        return false;
    }

    ImageHttpRequest request;
    request.url = url;
    request.post = false;
    request.timeout_ms = config_.timeout_ms;
    request.max_bytes = kMaxImageBytes;
    /* Ключ НЕ отправляется на скачивание: URL изображения принадлежит
     * провайдеру, но хост не обязан верить, что он ведёт на тот же сервер. */
    const ImageHttpResponse response = transport_(request, cancel);
    if (!response.ok) {
        result.ok = false;
        result.code = (cancel && cancel->load()) ? "cancelled" : "provider_error";
        result.error = response.error.empty() ? "image download failed" : response.error;
        return false;
    }
    if (response.status < 200 || response.status >= 300) {
        result.ok = false;
        result.code = "provider_error";
        result.error = "image download HTTP " + std::to_string(response.status);
        return false;
    }
    out = response.body;
    return true;
}

bool ImageService::save_image(const std::string& directory,
                              const std::string& stem,
                              int index,
                              const ImageRequest& request,
                              const std::string& model,
                              const std::string& data,
                              ImageResult& result) {
    const std::string mime = detect_image_mime(data);
    const std::string ext = extension_for_mime(mime);
    if (ext.empty()) {
        result.ok = false;
        result.code = "provider_error";
        result.error = "provider returned data that is not a supported image";
        return false;
    }
    if (data.size() > kMaxImageBytes) {
        result.ok = false;
        result.code = "provider_error";
        result.error = "image exceeds the size limit";
        return false;
    }

    const std::string suffix = index > 0 ? "-" + std::to_string(index) : std::string();
    const fs::path target = fs::path(directory) / (stem + suffix + ext);
    if (!is_within_directory(directory, target.string())) {
        result.ok = false;
        result.code = "io_error";
        result.error = "refusing to write outside the image directory";
        return false;
    }

    std::string error;
    if (!write_atomic(target, data, &error)) {
        result.ok = false;
        result.code = "io_error";
        result.error = error;
        return false;
    }

    json meta;
    meta["prompt"] = request.prompt;
    meta["negative_prompt"] = request.negative_prompt;
    meta["model"] = model;
    meta["provider"] = config_.provider_name;
    meta["size"] = request.size;
    meta["media_type"] = mime;
    meta["bytes"] = data.size();
    meta["created_at"] = iso8601_now();
    if (!write_atomic(target.string() + ".json", meta.dump(2), &error)) {
        std::error_code ignored;
        fs::remove(target, ignored);
        result.ok = false;
        result.code = "io_error";
        result.error = error;
        return false;
    }

    ImageFileInfo info;
    info.path = target.string();
    info.media_type = mime;
    info.bytes = static_cast<long long>(data.size());
    if (mime == "image/png") png_dimensions(data, info.width, info.height);
    result.files.push_back(std::move(info));
    return true;
}

ImageResult ImageService::generate(const ImageRequest& request,
                                   const std::atomic<bool>* cancel) {
    ImageResult result;
    result.provider = config_.provider_name;
    result.model = request.model.empty() ? config_.model_id : request.model;

    const auto fail = [&result](const std::string& code, const std::string& error) {
        result.ok = false;
        result.code = code;
        result.error = error;
        return result;
    };

    if (!config_.enabled) {
        return fail("disabled", "image generation is disabled");
    }
    if (trim(request.prompt).empty()) {
        return fail("bad_request", "prompt is empty");
    }
    if (request.n != 1) {
        return fail("bad_request", "only n = 1 is supported");
    }
    if (!request.model.empty() && request.model != config_.model_id) {
        return fail("bad_model", "unknown model: " + request.model);
    }
    if (config_.api_key.empty()) {
        return fail("disabled", "API key is not configured");
    }
    if (!transport_) {
        return fail("provider_error", "HTTP transport is not available");
    }
    if (cancel && cancel->load()) {
        return fail("cancelled", "cancelled");
    }

    double price = 0.0;
    bool price_known = false;
    std::string price_source = "unknown";
    if (config_.price_per_image >= 0.0) {
        price = config_.price_per_image;
        price_known = true;
        price_source = "override";
    } else if (price_lookup_) {
        try {
            if (const auto found = price_lookup_(config_.endpoint_url, result.model)) {
                price = *found;
                price_known = true;
                price_source = "catalog";
            }
        } catch (const std::exception& e) {
            std::cerr << "[image_service] price lookup failed: " << e.what() << std::endl;
        }
    }

    if (!price_known && config_.require_known_price) {
        return fail("unknown_price", "the price of this image model is unknown");
    }
    if (price_known && config_.max_cost_per_session > 0.0 &&
        session_cost_ + price > config_.max_cost_per_session + 1e-9) {
        return fail("quota", "image generation budget for this session is exhausted");
    }

    const std::string dir_text = resolved_output_dir();
    if (dir_text.empty()) {
        return fail("io_error", "output directory is not configured");
    }
    std::error_code ec;
    fs::create_directories(dir_text, ec);
    if (ec) {
        return fail("io_error", "cannot create output directory: " + ec.message());
    }
    const fs::path dir = fs::weakly_canonical(fs::path(dir_text), ec);
    if (ec) {
        return fail("io_error", "cannot resolve output directory: " + ec.message());
    }

    const std::string stem = file_stem(request, result.model);

    /* Дедупликация: тот же промпт уже сгенерирован — провайдер не зовётся,
     * деньги не тратятся. force=true возвращает платную генерацию. */
    if (!request.force) {
        for (const char* ext : {".png", ".jpg", ".jpeg", ".webp"}) {
            const fs::path candidate = dir / (stem + ext);
            std::error_code exists_ec;
            if (!fs::exists(candidate, exists_ec) || exists_ec) continue;
            std::string data;
            if (!read_file(candidate, data)) continue;
            const std::string mime = detect_image_mime(data);
            if (mime.empty()) continue;
            ImageFileInfo info;
            info.path = candidate.string();
            info.media_type = mime;
            info.bytes = static_cast<long long>(data.size());
            if (mime == "image/png") png_dimensions(data, info.width, info.height);
            result.ok = true;
            result.files.push_back(std::move(info));
            result.cost_usd = 0.0;
            result.price_source = "cached";
            return result;
        }
    }

    ImageHttpRequest http;
    http.url = images_endpoint(config_.endpoint_url);
    http.post = true;
    http.body = build_request_body(request, result.model);
    http.content_type = "application/json";
    http.authorization = "Bearer " + config_.api_key;
    http.timeout_ms = config_.timeout_ms;
    http.max_bytes = kMaxProviderResponseBytes;

    const ImageHttpResponse response = transport_(http, cancel);
    if (!response.ok) {
        if (cancel && cancel->load()) return fail("cancelled", "cancelled");
        return fail("provider_error",
                    response.error.empty() ? "HTTP request failed" : response.error);
    }
    if (response.status < 200 || response.status >= 300) {
        std::string code = "provider_error";
        if (response.status == 401 || response.status == 403) code = "denied";
        else if (response.status == 429) code = "quota";
        else if (response.status == 408) code = "timeout";
        return fail(code, "provider HTTP " + std::to_string(response.status) + ": " +
                              provider_error_message(response.body));
    }

    const json j = json::parse(response.body, nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.contains("data") ||
        !j["data"].is_array() || j["data"].empty()) {
        return fail("provider_error",
                    "unexpected provider response: " +
                        truncate(trim(response.body), kMaxErrorBodyChars));
    }

    int index = 0;
    for (const auto& item : j["data"]) {
        if (cancel && cancel->load()) return fail("cancelled", "cancelled");
        std::string bytes;
        bool have = false;
        /* b64_json проверяется на НЕПУСТОТУ: Agnes присылает ключ со
         * значением "", а настоящий результат кладёт в url. Пустая строка
         * декодируется «успешно» в ноль байт, и без этой проверки валидная
         * ссылка игнорировалась, а наружу выходило «не изображение». */
        if (item.is_object() && item.contains("b64_json") &&
            item["b64_json"].is_string()) {
            const std::string encoded = item["b64_json"].get<std::string>();
            if (!encoded.empty()) {
                if (!base64_decode(encoded, bytes)) {
                    return fail("provider_error", "provider returned invalid base64 image");
                }
                have = true;
            }
        }
        if (!have && item.is_object() && item.contains("url") &&
            item["url"].is_string()) {
            const std::string url = item["url"].get<std::string>();
            if (!url.empty()) {
                if (!fetch_image(url, bytes, cancel, result)) {
                    return result;
                }
                have = true;
            }
        }
        if (!have) continue;
        if (!save_image(dir.string(), stem, index, request, result.model, bytes, result)) {
            return result;
        }
        ++index;
    }

    if (result.files.empty()) {
        return fail("provider_error", "provider returned no image");
    }

    result.ok = true;
    result.price_source = price_source;
    double cost = 0.0;
    if (price_known) {
        cost = price * static_cast<double>(result.files.size());
        result.cost_usd = cost;
        session_cost_ += cost;
    } else {
        result.cost_usd = std::nullopt;
    }

    if (usage_) {
        ImageUsageRecord record;
        record.timestamp = static_cast<long long>(std::time(nullptr));
        record.provider = config_.provider_name;
        record.model = result.model;
        record.count = static_cast<int>(result.files.size());
        record.price_known = price_known;
        record.unit_price = price;
        record.total_cost = cost;
        record.price_source = price_source;
        usage_->record(record);
    }
    return result;
}

ImageHttpTransport ImageService::default_transport() {
#ifdef USE_CURL
    return [](const ImageHttpRequest& req, const std::atomic<bool>* cancel) {
        static std::once_flag once;
        std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });

        ImageHttpResponse out;
        CURL* curl = curl_easy_init();
        if (!curl) {
            out.error = "curl initialization failed";
            return out;
        }

        CurlBuffer buffer;
        buffer.max_bytes = req.max_bytes;

        curl_easy_setopt(curl, CURLOPT_URL, req.url.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(req.timeout_ms));
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                         static_cast<long>(std::min(req.timeout_ms, 30000)));
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, req.post ? 0L : 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "llama-gui/image-service");

        struct curl_slist* headers = nullptr;
        if (!req.content_type.empty()) {
            headers = curl_slist_append(headers, ("Content-Type: " + req.content_type).c_str());
        }
        if (!req.authorization.empty()) {
            headers = curl_slist_append(headers, ("Authorization: " + req.authorization).c_str());
        }
        if (headers) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

        if (req.post) {
            curl_easy_setopt(curl, CURLOPT_POST, 1L);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req.body.data());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE,
                             static_cast<long>(req.body.size()));
        }

        if (cancel) {
            curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_progress);
            curl_easy_setopt(curl, CURLOPT_XFERINFODATA, cancel);
        }

        const CURLcode rc = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out.status);
        if (headers) curl_slist_free_all(headers);
        curl_easy_cleanup(curl);

        if (buffer.overflow) {
            out.error = "response exceeds the size limit";
            return out;
        }
        if (rc != CURLE_OK) {
            out.error = curl_easy_strerror(rc);
            return out;
        }
        out.ok = true;
        out.body = std::move(buffer.data);
        return out;
    };
#else
    return {};
#endif
}

} // namespace core
} // namespace llama_gui

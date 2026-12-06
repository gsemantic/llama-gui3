// live_kilocode_harness.cpp — сквозной тест нативного вызова инструмента.
//
// Реальный код плагина (Engine + LlmClient + ToolsRegistry) + НАСТОЯЩИЙ
// сетевой хост: llm_chat_stream стримит из агрегатора kilocode через curl,
// разбирает SSE и отдаёт плагину on_delta / on_tool_delta / on_done ровно
// так, как это делает хост приложения (src/plugins/plugin_manager.cpp).
//
// Цель: проверить, что модель через kilocode реально присылает нативный
// tool_call, плагин его разбирает и переключает NativeToolSupport в Confirmed.
//
// Сборка (ручной таргет, не в ctest):
//   cmake --build build --target wp_coder_live_harness
// Запуск (из корня проекта, чтобы нашёлся profiles/.env):
//   ./build/tests/wp_coder_live_harness [endpoint] [model]
// Ключ: profiles/.env CUSTOM_CLOUD_API_KEY_KILO_GATEWAY или env KILO_KEY.

#include "core/engine.h"
#include "core/llm_client.h"
#include "core/json.h"
#include "core/message.h"
#include "core/base_tools.h"
#include "test_support.h"

#include <curl/curl.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace coder;

// ------------------------- конфигурация -------------------------
static std::string g_endpoint;  // базовый URL агрегатора
static std::string g_model;     // бесплатная модель с нативными tools
static std::string g_key;       // API-ключ
static std::string g_last_request_json;  // что плагин реально отправил

static std::string read_env_key(const std::string& path, const std::string& name) {
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        if (line.substr(0, eq) == name) return line.substr(eq + 1);
    }
    return {};
}

// ------------------------- JSON-хелперы -------------------------
static std::string jstr(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        switch (c) {
            case '\\': o += "\\\\"; break;
            case '"':  o += "\\\""; break;
            case '\n': o += "\\n";  break;
            case '\r': o += "\\r";  break;
            case '\t': o += "\\t";  break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    o += buf;
                } else {
                    o += c;
                }
        }
    }
    o += "\"";
    return o;
}

static std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// ------------------------- curl -------------------------
static size_t write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    std::string* s = static_cast<std::string*>(userdata);
    s->append(ptr, size * nmemb);
    return size * nmemb;
}

// Собирает тело запроса: request_json от плагина (tools/temperature/max_tokens)
// + модель + messages (system + история).
static std::string build_body(const std::string& sys_prompt,
                              const std::vector<ModelMessage>& messages,
                              const std::string& request_json) {
    std::string messages_json = "[";
    messages_json += "{\"role\":\"system\",\"content\":" + jstr(sys_prompt) + "}";
    for (const auto& m : messages) {
        messages_json += ",{\"role\":" + jstr(m.role.empty() ? "user" : m.role) +
                         ",\"content\":" + jstr(m.content) + "}";
    }
    messages_json += "]";

    std::string body = "{";
    body += "\"model\":" + jstr(g_model);
    body += ",\"stream\":true";
    body += ",\"tool_choice\":\"auto\"";
    body += ",\"messages\":" + messages_json;

    // вливаем поля request_json, снимая внешние скобки
    if (!request_json.empty() && request_json != "{}") {
        size_t b = request_json.find('{');
        size_t e = request_json.rfind('}');
        std::string inner = (b != std::string::npos && e != std::string::npos && e > b)
                                ? request_json.substr(b + 1, e - b - 1)
                                : std::string();
        inner = trim(inner);
        if (!inner.empty()) body += "," + inner;
    }
    body += "}";
    return body;
}

// Разбор SSE-потока: возвращает полный текст и список нативных вызовов.
static void parse_sse(const std::string& resp,
                      std::function<void(const std::string&, int)> on_delta,
                      std::function<void(const std::string&, const std::string&,
                                         const std::string&)> on_tool,
                      std::string& full_text,
                      std::string& finish_reason,
                      std::string& error_out) {
    std::map<long long, std::string> idx_id;  // индекс → call_id
    size_t pos = 0;
    while (pos < resp.size()) {
        size_t nl = resp.find('\n', pos);
        std::string line = (nl == std::string::npos) ? resp.substr(pos)
                                                     : resp.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? resp.size() : nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string prefix = "data:";
        if (line.compare(0, prefix.size(), prefix) != 0) continue;
        std::string payload = trim(line.substr(prefix.size()));
        if (payload.empty()) continue;
        if (payload == "[DONE]") break;

        json::JsonValue chunk;
        std::string perr;
        if (!json::JsonValue::parse(payload, chunk, &perr)) continue;
        if (chunk.has("error")) {
            error_out = chunk.get("error").dump();
            continue;
        }
        const json::JsonValue& choices = chunk.get("choices");
        if (!choices.is_array() || choices.size() == 0) continue;
        const json::JsonValue& ch = choices.at(0);
        const json::JsonValue& delta = ch.get("delta");

        if (delta.has("content") && delta.get("content").is_string()) {
            const std::string& t = delta.get("content").as_string();
            if (!t.empty()) {
                full_text += t;
                on_delta(t, 0);
            }
        }
        if (ch.has("finish_reason") && ch.get("finish_reason").is_string()) {
            finish_reason = ch.get("finish_reason").as_string();
        }
        const json::JsonValue& tcs = delta.get("tool_calls");
        if (tcs.is_array()) {
            for (size_t i = 0; i < tcs.size(); ++i) {
                const json::JsonValue& tc = tcs.at(i);
                long long idx = tc.get_int("index", static_cast<long long>(i));
                std::string id = idx_id.count(idx) ? idx_id[idx] : std::string();
                if (tc.has("id") && tc.get("id").is_string()) {
                    id = tc.get("id").as_string();
                    idx_id[idx] = id;
                }
                const json::JsonValue& fn = tc.get("function");
                std::string name = (fn.has("name") && fn.get("name").is_string())
                                       ? fn.get("name").as_string()
                                       : std::string();
                std::string args = (fn.has("arguments") && fn.get("arguments").is_string())
                                       ? fn.get("arguments").as_string()
                                       : std::string();
                if (id.empty()) id = "call_" + std::to_string(idx);
                on_tool(id, name, args);
            }
        }
    }
}

// ------------------------- реальный хост -------------------------
static HostCallbacks make_real_host() {
    HostCallbacks cb;
    cb.llm_is_connected = []() { return true; };
    cb.path_data_dir = []() { return std::string("."); };
    cb.path_config_dir = []() { return std::string("."); };
    cb.chat_event = [](const std::string&) {};
    cb.settings_get = [](const std::string&, const std::string& d) { return d; };
    cb.settings_set = [](const std::string&, const std::string&) {};
    cb.llm_chat = [](const std::string&, const std::vector<ModelMessage>&,
                     LlmReply&) { return false; };
    cb.llm_complete = [](const std::string&, const std::string&,
                         std::string&) { return false; };

    // Каталог «ничего не знает про tools» → плагин обязан отправить tools.
    cb.model_current = []() {
        return std::string(
            "{\"ok\":1,\"found\":true,\"kind\":\"cloud\",\"source\":\"exact\","
            "\"model_id\":\"" + g_model + "\",\"tools_known\":false,"
            "\"tools_supported\":false}");
    };

    cb.llm_chat_stream = [](const std::string& sys_prompt,
                            const std::vector<ModelMessage>& messages,
                            const std::string& request_json,
                            std::function<void(void*)> on_started,
                            std::function<void(const char*, int)> on_delta,
                            std::function<void(const char*, const char*,
                                               const char*)> on_tool_delta,
                            std::function<void(const std::string&)> on_done) -> bool {
        on_started(nullptr);
        g_last_request_json = request_json;

        const std::string body = build_body(sys_prompt, messages, request_json);
        const std::string url = g_endpoint + "/chat/completions";

        std::string resp;
        CURL* curl = curl_easy_init();
        if (!curl) {
            on_done("{\"ok\":0,\"error\":\"curl init failed\"}");
            return true;
        }
        struct curl_slist* headers = nullptr;
        headers = curl_slist_append(headers, ("Authorization: Bearer " + g_key).c_str());
        headers = curl_slist_append(headers, "Content-Type: application/json");
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
        CURLcode rc = curl_easy_perform(curl);
        long http = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);

        std::string full_text, finish_reason, error_out;
        parse_sse(resp,
                  [&](const std::string& t, int k) { on_delta(t.c_str(), k); },
                  [&](const std::string& id, const std::string& name,
                      const std::string& args) {
                      on_tool_delta(id.c_str(), name.empty() ? nullptr : name.c_str(),
                                    args.empty() ? nullptr : args.c_str());
                  },
                  full_text, finish_reason, error_out);

        std::ostringstream done;
        if (rc != CURLE_OK || http >= 400 || !error_out.empty()) {
            done << "{\"ok\":0,\"error\":";
            done << jstr(!error_out.empty() ? error_out
                                            : ("http " + std::to_string(http) +
                                               " " + resp.substr(0, 300)));
            done << "}";
        } else {
            done << "{\"ok\":1,\"content\":" << jstr(full_text)
                 << ",\"finish_reason\":" << jstr(finish_reason)
                 << ",\"tools_rejected\":0,\"model\":" << jstr(g_model) << "}";
        }
        on_done(done.str());
        return true;
    };
    return cb;
}

int main(int argc, char** argv) {
    g_endpoint = argc > 1 ? argv[1] : "https://api.kilo.ai/api/gateway";
    g_model = argc > 2 ? argv[2] : "scaledown/toolcall:free";
    const char* env_key = std::getenv("KILO_KEY");
    g_key = env_key ? env_key
                    : read_env_key("profiles/.env", "CUSTOM_CLOUD_API_KEY_KILO_GATEWAY");
    if (g_key.empty()) {
        std::cerr << "ERROR: no API key (profiles/.env CUSTOM_CLOUD_API_KEY_KILO_GATEWAY)\n";
        return 2;
    }

    std::cout << "=== live kilocode native-tool harness ===\n"
              << "endpoint: " << g_endpoint << "\n"
              << "model:    " << g_model << "\n"
              << "key:      loaded (" << g_key.size() << " chars)\n\n";

    // Под готовим проект с файлом a.txt.
    const std::string proj = "/tmp/opencode/harness_proj";
    std::string mk = "rm -rf " + proj + " && mkdir -p " + proj;
    if (std::system(mk.c_str()) != 0) { std::cerr << "mkdir failed\n"; return 2; }
    { std::ofstream(proj + "/a.txt") << "HELLO_FROM_A_TXT\n"; }

    register_base_tools();

    Engine& eng = engine();
    HostCallbacks cb = make_real_host();
    eng.init(cb);
    {
        std::lock_guard<std::mutex> lk(eng.state().mtx);
        eng.state().scope = RunScope();
        eng.state().agent_system_prompt.clear();
        eng.state().project_dir = proj;
    }
    eng.invalidate_prompt_cache();
    eng.load_settings();
    test_support::approve_all_permissions();

    std::cout << "visible tools: " << eng.visible_tools().size() << "\n";
    std::cout << "native_tools_blocked (before): "
              << (eng.native_tools_blocked() ? "true" : "false") << "\n\n";

    std::vector<LlmEvent> events;
    const std::string sys = eng.build_system_prompt();
    std::vector<ModelMessage> history;
    ModelMessage u;
    u.role = "user";
    u.content = "Read the file a.txt in the project and tell me its exact contents. "
                "Use the read_file tool.";
    history.push_back(u);

    std::cout << "--- streaming from provider ---\n";
    const bool ok = LlmClient::fetch(cb, sys, history, events, nullptr, 120000, nullptr);
    std::cout << "--- fetch returned " << (ok ? "true" : "false") << " ---\n\n";

    size_t tools_sent = 0;
    {
        json::JsonValue r;
        if (json::JsonValue::parse(g_last_request_json, r)) {
            const json::JsonValue& t = r.get("tools");
            tools_sent = t.is_array() ? t.size() : 0;
        }
    }
    std::cout << "tools actually sent in request: " << tools_sent << "\n";

    int tool_calls = 0;
    for (const auto& e : events) {
        if (e.is(LlmEventKind::ToolCall)) {
            ++tool_calls;
            std::cout << "[ToolCall] name=" << e.tool_name()
                      << " args=" << e.arguments().dump() << "\n";
        } else if (e.is(LlmEventKind::ToolError)) {
            std::cout << "[ToolError] " << e.error() << "\n";
        } else if (e.is(LlmEventKind::ProviderError)) {
            std::cout << "[ProviderError] " << e.error() << "\n";
        } else if (e.is(LlmEventKind::TextDelta)) {
            std::cout << "[Text] " << e.delta();
        }
    }
    std::cout << "\n\n=== RESULT ===\n";
    std::cout << "native tool_calls parsed: " << tool_calls << "\n";
    std::cout << "NativeToolSupport: "
              << (eng.native_tool_support() == NativeToolSupport::Confirmed
                      ? "Confirmed"
                      : eng.native_tool_support() == NativeToolSupport::Rejected
                            ? "Rejected"
                            : "Unknown")
              << "\n";
    std::cout << (tool_calls > 0 ? "PASS: native tool calling works end-to-end\n"
                                 : "FAIL: no native tool call\n");
    return tool_calls > 0 ? 0 : 1;
}
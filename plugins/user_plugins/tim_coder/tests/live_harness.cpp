// live_harness.cpp — end-to-end harness for the tim_coder plugin.
//
// Loads the built plugin with dlopen, wires a REAL streaming LLM (kilocode,
// OpenAI-compatible) into the host ABI, then calls agent_mode.on_message().
// This exercises the whole plugin: Agent + Llm + Tools + Skills.
//
// Usage (from the repo root):
//   ./build/tests/tim_coder_live_harness [endpoint] [model]
//
// The API key is read from $KILO_KEY or from profiles/.env
// (CUSTOM_CLOUD_API_KEY_KILO_GATEWAY). It is never printed.
#include "plugins/plugin_api.h"
#include "json.h"

#include <curl/curl.h>
#include <dlfcn.h>

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

static std::string g_endpoint = "https://api.kilo.ai/api/gateway";
static std::string g_model = "nvidia/nemotron-3-ultra-550b-a55b:free";
static std::string g_key;
static std::string g_plugin = "build/plugins/libtim_coder.so";
static std::string g_skills = "plugins/tim_coder/skills";
static std::string g_project_root;
static int g_tool_calls_seen = 0;

static std::string jstr(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        switch (c) {
            case '\\': o += "\\\\"; break;
            case '"': o += "\\\""; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default: o += c;
        }
    }
    return o + "\"";
}

static std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

static size_t write_cb(char* p, size_t s, size_t n, void* u) {
    static_cast<std::string*>(u)->append(p, s * n);
    return s * n;
}

static std::string read_env_key(const std::string& path, const std::string& name) {
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq != std::string::npos && line.substr(0, eq) == name)
            return line.substr(eq + 1);
    }
    return {};
}

static std::string getenv_str(const char* name) {
    const char* v = std::getenv(name);
    return v ? v : "";
}

// ---------------- real streaming LLM over kilocode ------------------------
struct AccCall {
    std::string id;
    std::string name;
    std::string args;
};

static int real_llm_chat_stream(LlamaPluginHost*, const char* system_prompt,
                                const char* messages_json, const char* request_json,
                                void* user_data,
                                void (*on_delta)(void*, const char*, int),
                                void (*on_tool)(void*, const char*, const char*,
                                                const char*),
                                void (*on_done)(void*, const char*)) {
    // The plugin's extra request fields (tools, tool_choice) are spliced into
    // our body; everything else (model, stream) is host-owned.
    std::string extra;
    if (request_json && std::strcmp(request_json, "{}") != 0) {
        std::string r = request_json ? request_json : "{}";
        size_t b = r.find('{'), e = r.rfind('}');
        if (b != std::string::npos && e != std::string::npos && e > b)
            extra = trim(r.substr(b + 1, e - b - 1));
    }

    std::string body = "{\"model\":" + jstr(g_model) + ",\"stream\":true,";
    if (system_prompt && *system_prompt) {
        body += "\"messages\":[{\"role\":\"system\",\"content\":" +
                jstr(system_prompt) + "}";
        std::string msgs = messages_json ? messages_json : "[]";
        size_t b = msgs.find('['), e = msgs.rfind(']');
        if (b != std::string::npos && e != std::string::npos && e > b) {
            std::string inner = trim(msgs.substr(b + 1, e - b - 1));
            if (!inner.empty()) body += "," + inner;
        }
        body += "]";
    } else {
        body += "\"messages\":" + std::string(messages_json ? messages_json : "[]");
    }
    if (!extra.empty()) body += "," + extra;
    body += "}";

    std::string resp;
    CURL* curl = curl_easy_init();
    if (!curl) { on_done(user_data, "{\"ok\":0,\"error\":\"curl init failed\"}"); return 1; }
    struct curl_slist* h = nullptr;
    h = curl_slist_append(h, ("Authorization: Bearer " + g_key).c_str());
    h = curl_slist_append(h, "Content-Type: application/json");
    h = curl_slist_append(h, "Accept: text/event-stream");
    curl_easy_setopt(curl, CURLOPT_URL, (g_endpoint + "/chat/completions").c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 180L);
    CURLcode rc = curl_easy_perform(curl);
    long http = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
    curl_slist_free_all(h);
    curl_easy_cleanup(curl);

    std::string full, finish, err;
    std::vector<AccCall> calls;
    auto call_at = [&](size_t idx) -> AccCall& {
        while (calls.size() <= idx) calls.push_back(AccCall{});
        return calls[idx];
    };

    size_t pos = 0;
    while (pos < resp.size()) {
        size_t nl = resp.find('\n', pos);
        std::string line = (nl == std::string::npos) ? resp.substr(pos)
                                                     : resp.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? resp.size() : nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("data:", 0) != 0) continue;
        std::string pl = trim(line.substr(5));
        if (pl.empty() || pl == "[DONE]") continue;
        tim::Json j;
        std::string perr;
        if (!tim::Json::parse(pl, j, &perr)) continue;

        const tim::Json& choices = j.get("choices");
        if (choices.is_array() && choices.size() > 0) {
            const tim::Json& choice = choices.at(0);
            if (choice.is_object()) {
                const tim::Json& delta = choice.get("delta");
                if (delta.is_object()) {
                    const tim::Json& c = delta.get("content");
                    if (c.is_string() && !c.as_string().empty()) {
                        full += c.as_string();
                        on_delta(user_data, c.as_string().c_str(), 0);
                    }
                    const tim::Json& tcs = delta.get("tool_calls");
                    for (size_t k = 0; k < tcs.size(); ++k) {
                        const tim::Json& tc = tcs.at(k);
                        size_t idx = static_cast<size_t>(tc.get("index").as_int(k));
                        AccCall& ac = call_at(idx);
                        if (tc.get("id").is_string()) ac.id = tc.get("id").as_string();
                        const tim::Json& fn = tc.get("function");
                        if (fn.is_object()) {
                            if (fn.get("name").is_string()) ac.name = fn.get("name").as_string();
                            if (fn.get("arguments").is_string()) ac.args += fn.get("arguments").as_string();
                        }
                    }
                }
                if (choice.get("finish_reason").is_string())
                    finish = choice.get("finish_reason").as_string();
            }
        }
        if (j.get("error").is_object()) {
            err = j.get("error").get("message").as_string_or("provider error");
        } else if (j.get("error").is_string()) {
            err = j.get("error").as_string();
        }
    }

    if (rc != CURLE_OK || http >= 400 || !err.empty()) {
        std::string msg = !err.empty() ? err : ("http " + std::to_string(http));
        if (http >= 400 && resp.find("challenge") != std::string::npos)
            msg = "http " + std::to_string(http) + " (Vercel security checkpoint)";
        on_done(user_data, ("{\"ok\":0,\"error\":" + jstr(msg) + "}").c_str());
        return 1;
    }

    for (size_t i = 0; i < calls.size(); ++i) {
        if (calls[i].name.empty() && calls[i].args.empty()) continue;
        ++g_tool_calls_seen;
        on_tool(user_data, calls[i].id.empty() ? nullptr : calls[i].id.c_str(),
                calls[i].name.empty() ? nullptr : calls[i].name.c_str(),
                calls[i].args.empty() ? nullptr : calls[i].args.c_str());
    }

    std::string done = "{\"ok\":1,\"content\":" + jstr(full) +
                       ",\"finish_reason\":" + jstr(finish) +
                       ",\"tools_rejected\":0}";
    on_done(user_data, done.c_str());
    return 1;
}

// ---------------- minimal host -------------------------------------------
static char* dupstr(const char* s) { return s ? strdup(s) : nullptr; }

int main(int argc, char** argv) {
    if (argc > 1) g_endpoint = argv[1];
    if (argc > 2) g_model = argv[2];
    if (argc > 3) g_plugin = argv[3];

    g_key = getenv_str("KILO_KEY");
    if (g_key.empty())
        g_key = read_env_key("profiles/.env", "CUSTOM_CLOUD_API_KEY_KILO_GATEWAY");
    if (g_key.empty()) {
        std::cerr << "no API key: set KILO_KEY or profiles/.env\n";
        return 2;
    }

    g_project_root = "/tmp/tim_coder_harness_proj";
    std::system(("rm -rf " + g_project_root + " && mkdir -p " + g_project_root).c_str());
    { std::ofstream(g_project_root + "/a.txt") << "HELLO_FROM_A_TXT\n"; }

    void* h = dlopen(g_plugin.c_str(), RTLD_LAZY | RTLD_GLOBAL);
    if (!h) { std::cerr << "dlopen(" << g_plugin << "): " << dlerror() << "\n"; return 2; }
    auto api_version = reinterpret_cast<const char* (*)()>(dlsym(h, "ll_plugin_api_version"));
    auto info = reinterpret_cast<const LlamaPluginInfo* (*)()>(dlsym(h, "ll_plugin_info"));
    auto init = reinterpret_cast<int (*)(LlamaPluginHost*, const LlamaHostApi*)>(
        dlsym(h, "ll_plugin_init"));
    auto shutdown = reinterpret_cast<void (*)()>(dlsym(h, "ll_plugin_shutdown"));
    if (!api_version || !info || !init) { std::cerr << "missing plugin exports\n"; return 2; }

    std::cout << "plugin=" << info()->name << " version=" << info()->version
              << " api=" << api_version() << "\n";
    std::cout << "endpoint=" << g_endpoint << " model=" << g_model << "\n";

    static LlamaPluginAgentMode g_mode;

    LlamaHostApi api;
    std::memset(&api, 0, sizeof(api));
    api.size = sizeof(api);
    api.app_version = "0.1.x";
    api.log = [](LlamaPluginHost*, int, const char* m) { std::cout << "[host] " << m << "\n"; };
    api.settings_get = [](LlamaPluginHost*, const char* key) -> char* {
        std::string k = key;
        if (k == "tim_coder.project_root") return dupstr(g_project_root.c_str());
        if (k == "tim_coder.skills_dir") return dupstr(g_skills.c_str());
        return nullptr;
    };
    api.settings_set = [](LlamaPluginHost*, const char*, const char*) { return 0; };
    api.path_plugins_dir = [](LlamaPluginHost*) -> const char* { return "plugins"; };
    api.path_config_dir = [](LlamaPluginHost*) -> const char* { return "."; };
    api.path_data_dir = [](LlamaPluginHost*) -> const char* { return "."; };
    api.free_string = [](LlamaPluginHost*, char* s) { free(s); };
    api.agent_mode_register = [](LlamaPluginHost*, const LlamaPluginAgentMode* m) -> LlamaPluginAgentMode* {
        g_mode = *m;
        return &g_mode;
    };
    api.agent_mode_push_event = [](LlamaPluginHost*, const char*) {};
    api.llm_is_connected = [](LlamaPluginHost*) { return 1; };
    api.llm_chat_stream = real_llm_chat_stream;
    api.llm_chat_cancel = [](LlamaPluginHost*, void*) {};

    int dummy = 0;
    LlamaPluginHost* host = reinterpret_cast<LlamaPluginHost*>(&dummy);
    int rc = init(host, &api);
    if (rc != 0 || !g_mode.on_message) {
        std::cerr << "ll_plugin_init failed rc=" << rc << "\n";
        return 2;
    }
    std::cout << "agent_mode=" << (g_mode.name ? g_mode.name : "(null)") << "\n";

    char* res = g_mode.on_message(host,
        "List the files in the project root, then read a.txt and show its exact contents.",
        nullptr);
    std::string answer = res ? res : "";
    if (api.free_string) api.free_string(host, res);

    std::cout << "=== AGENT ANSWER ===\n" << answer << "\n=== END ===\n";
    std::cout << "tool_calls_seen=" << g_tool_calls_seen << "\n";

    if (shutdown) shutdown();
    dlclose(h);

    const bool ok = answer.find("HELLO_FROM_A_TXT") != std::string::npos &&
                    g_tool_calls_seen > 0;
    std::cout << (ok ? "PASS: tim_coder used tools and read the file\n"
                     : "FAIL: tool use or file content missing\n");
    return ok ? 0 : 1;
}

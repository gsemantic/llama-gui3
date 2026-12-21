#include "agent_bridge.h"

namespace news_rewriter {
namespace agent_bridge {
namespace {

ConfigStore* g_store = nullptr;
Worker* g_worker = nullptr;
LlamaPluginHost* g_host = nullptr;
const LlamaHostApi* g_api = nullptr;

} // namespace

void set_config_store(ConfigStore* store) { g_store = store; }
void set_worker(Worker* worker) { g_worker = worker; }
void set_host(LlamaPluginHost* host, const LlamaHostApi* api) {
    g_host = host;
    g_api = api;
}

ConfigStore* config_store() { return g_store; }
Worker* worker() { return g_worker; }
LlamaPluginHost* host() { return g_host; }
const LlamaHostApi* api() { return g_api; }

std::string data_root() {
    std::string dir = ".";
    if (g_host && g_api && g_api->path_data_dir) {
        const char* p = g_api->path_data_dir(g_host);
        if (p && *p) dir = p;
    }
    return dir + "/news_rewriter";
}

std::string agent_root() { return data_root() + "/agent"; }

} // namespace agent_bridge
} // namespace news_rewriter

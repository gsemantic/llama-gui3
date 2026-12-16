// test_agent_tools.cpp — офлайн-проверка publish_article через local_file sink.
//
// Зачем отдельный бинарь: news_tools.cpp живёт в .so плагина, а не в
// news_rewriter_core. Здесь тот же исходник линкуется в тест вместе с
// agent_bridge, а хост подменён заглушкой (path_data_dir/log).
#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>

#include "../src/agent_bridge.h"
#include "../src/config.h"
#include "../src/config_store.h"
#include "../src/json.h"
#include "../src/news_tools.h"
#include "../src/sink.h"
#include "plugins/plugin_api.h"

namespace fs = std::filesystem;
using namespace news_rewriter;

namespace {

int failures = 0;

void check(bool cond, const char* what) {
    if (cond) {
        std::cout << "ok: " << what << "\n";
    } else {
        std::cout << "FAIL: " << what << "\n";
        ++failures;
    }
}

std::string g_data_dir;

LlamaHostApi make_api() {
    LlamaHostApi api{};
    api.size = sizeof(LlamaHostApi);
    api.path_data_dir = [](LlamaPluginHost*) -> const char* {
        return g_data_dir.c_str();
    };
    api.log = [](LlamaPluginHost*, int, const char* message) {
        if (message) std::cout << "[host log] " << message << "\n";
    };
    return api;
}

Json parse_reply(const NewsToolReply& r) {
    bool ok = false;
    std::string err;
    Json j = Json::parse(r.text, &ok, &err);
    return ok ? j : Json::object();
}

std::size_t count_files(const fs::path& dir, const std::string& ext) {
    std::size_t n = 0;
    std::error_code ec;
    if (!fs::exists(dir, ec)) return 0;
    for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
        if (e.is_regular_file() && e.path().extension() == ext) ++n;
    }
    return n;
}

} // namespace

int main(int argc, char** argv) {
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path base = fs::temp_directory_path() /
                          ("news_rewriter_agent_tools_" +
                           std::to_string(stamp));
    const fs::path data = base / "data";
    const fs::path out = base / "out";
    fs::create_directories(data);
    fs::create_directories(out);

    g_data_dir = data.string();
    LlamaHostApi api = make_api();
    agent_bridge::set_host(reinterpret_cast<LlamaPluginHost*>(0x1), &api);

    Config cfg = default_config();
    cfg.sink.type = "local_file";
    cfg.sink.output_dir = out.string();
    ConfigStore store;
    store.set(cfg);
    agent_bridge::set_config_store(&store);
    SinkRegistry::instance().register_factory("local_file", make_local_file_sink);

    // Режим живой проверки source_probe против локального сервера:
    //   news_rewriter_agent_tests probe http://127.0.0.1:PORT/feed.xml
    if (argc > 1 && std::string(argv[1]) == "probe") {
        const std::string url = argc > 2 ? argv[2] : "";
        const NewsToolReply reply = execute_news_tool(
            "source_probe", "{\"url\":\"" + url + "\"}");
        std::cout << reply.text << "\n";
        agent_bridge::set_config_store(nullptr);
        agent_bridge::set_host(nullptr, nullptr);
        std::error_code ec;
        fs::remove_all(base, ec);
        return reply.is_error ? 1 : 0;
    }

    // 1) preview ничего не пишет.
    const NewsToolReply preview = execute_news_tool(
        "publish_article",
        R"({"title":"Тестовая статья","body":"Первый абзац.\n\nВторой абзац.","image":"/tmp/pic.png"})");
    check(preview.handled && !preview.is_error, "preview handled");
    const Json pj = parse_reply(preview);
    check(pj.get("preview").as_bool(false), "preview flag");
    check(count_files(out / "articles", ".json") == 0,
          "preview writes nothing");
    check(!fs::exists(out / "articles"), "preview creates no storage dirs");

    // 2) confirm пишет статью.
    const NewsToolReply written = execute_news_tool(
        "publish_article",
        R"({"title":"Тестовая статья","body":"Первый абзац.\n\nВторой абзац.","image":"/tmp/pic.png","confirm":true})");
    check(written.handled && !written.is_error, "write handled");
    const Json wj = parse_reply(written);
    check(wj.get("written").as_bool(false), "written flag");
    check(count_files(out / "articles", ".json") == 1, "article json written");
    const std::string local = wj.get("local_article_path").as_string();
    check(!local.empty() && fs::exists(local), "reported path exists");

    // 3) повтор без force пропускается дедупом.
    const NewsToolReply dup = execute_news_tool(
        "publish_article",
        R"({"title":"Тестовая статья","body":"Первый абзац.\n\nВторой абзац.","image":"/tmp/pic.png","confirm":true})");
    const Json dj = parse_reply(dup);
    check(!dj.get("skipped").as_string().empty(), "duplicate skipped");
    check(!dj.get("written").as_bool(false), "duplicate not written");

    // 4) force переиздаёт.
    const NewsToolReply forced = execute_news_tool(
        "publish_article",
        R"({"title":"Тестовая статья","body":"Первый абзац.\n\nВторой абзац.","image":"/tmp/pic.png","confirm":true,"force":true})");
    check(parse_reply(forced).get("written").as_bool(false), "force rewrites");

    // 5) секреты не утекают ни при чтении, ни в ответе settings_set.
    const NewsToolReply set_secret = execute_news_tool(
        "settings_set",
        R"({"patch":{"sink":{"params":{"app_password":"SUPER-SECRET","api_key":"API-SECRET","status":"draft"}}}})");
    check(set_secret.handled && !set_secret.is_error, "settings_set secret handled");
    check(set_secret.text.find("SUPER-SECRET") == std::string::npos,
          "app_password redacted in settings_set");
    check(set_secret.text.find("API-SECRET") == std::string::npos,
          "api_key redacted in settings_set");
    check(set_secret.text.find("***") != std::string::npos,
          "redaction marker present");
    const NewsToolReply get_secret = execute_news_tool("settings_get", "{}");
    check(get_secret.text.find("SUPER-SECRET") == std::string::npos,
          "app_password redacted in settings_get");

    agent_bridge::set_config_store(nullptr);
    agent_bridge::set_host(nullptr, nullptr);
    std::error_code ec;
    fs::remove_all(base, ec);

    if (failures == 0) {
        std::cout << "\nALL AGENT TOOL TESTS PASSED\n";
        return 0;
    }
    std::cout << "\n" << failures << " FAILURES\n";
    return 1;
}

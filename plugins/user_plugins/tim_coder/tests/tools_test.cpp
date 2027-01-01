// tools_test.cpp — офлайн-тесты инструментов tim_coder (без сети).
//
// Проверяет write/read/edit/list/glob/grep/bash и обработку ошибок на
// временном каталоге. Запуск: ./build/tests/tim_coder_tests
#include "compaction.h"
#include "escalation.h"
#include "json.h"
#include "llm.h"
#include "rag_policy.h"
#include "repomap.h"
#include "skills.h"
#include "tools.h"
#include "toolcall_text.h"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

static int g_failed = 0;
static int g_total = 0;

static void check(bool cond, const std::string& what) {
    ++g_total;
    if (!cond) {
        ++g_failed;
        std::cerr << "FAIL: " << what << "\n";
    }
}

static tim::Json parse_args(const std::string& s) {
    tim::Json j;
    std::string err;
    if (!tim::Json::parse(s, j, &err)) {
        std::cerr << "bad test args: " << err << "\n";
        std::abort();
    }
    return j;
}

int main() {
    const std::string root = "/tmp/tim_coder_unit_proj";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);

    // write + read
    {
        tim::ToolResult r = tim::execute_tool(
            "write", parse_args(R"({"path":"a.txt","content":"line1\nline2\n"})"), root);
        check(!r.is_error, "write ok");
        check(fs::exists(root + "/a.txt"), "write created file");
    }
    {
        tim::ToolResult r = tim::execute_tool("read", parse_args(R"({"path":"a.txt"})"), root);
        check(!r.is_error, "read ok");
        check(r.text.find("line1") != std::string::npos, "read line1");
        check(r.text.find("line2") != std::string::npos, "read line2");
        check(r.text.find("1\tline1") != std::string::npos, "read line numbers");
    }
    // read offset/limit
    {
        tim::ToolResult r = tim::execute_tool(
            "read", parse_args(R"({"path":"a.txt","offset":1,"limit":1})"), root);
        check(r.text.find("line1") == std::string::npos, "read offset skips");
        check(r.text.find("line2") != std::string::npos, "read offset returns");
    }
    // write guard: фрагмент не должен молча затирать большой файл
    {
        const std::string big(4000, 'x');
        tim::ToolResult w = tim::execute_tool(
            "write", parse_args(R"({"path":"big.txt","content":")" + big + R"("})"),
            root);
        check(!w.is_error, "write big file ok");
        tim::ToolResult small = tim::execute_tool(
            "write", parse_args(R"({"path":"big.txt","content":"tiny"})"), root);
        check(small.is_error, "write refuses drastic shrink");
        check(small.text.find("force=true") != std::string::npos,
              "write guard explains force");
        std::ifstream f(root + "/big.txt");
        std::string content((std::istreambuf_iterator<char>(f)),
                            std::istreambuf_iterator<char>());
        check(content.size() == big.size(), "guarded write leaves file intact");
        tim::ToolResult forced = tim::execute_tool(
            "write",
            parse_args(R"({"path":"big.txt","content":"tiny","force":true})"),
            root);
        check(!forced.is_error, "write force overrides guard");
    }
    // trim_history_to_cap: граница по user-ходу, без висячего tool-результата
    {
        tim::Json h = tim::Json::array();
        auto push = [&](const char* role) {
            tim::Json m = tim::Json::object();
            m.set("role", tim::Json(role));
            m.set("content", tim::Json(std::string(10, 'z')));
            h.push_back(m);
        };
        push("user");
        push("assistant");
        push("tool");
        push("assistant");
        push("tool");
        push("user");
        push("assistant");
        push("tool");
        const size_t removed = tim::trim_history_to_cap(h, 4);
        check(removed == 4, "trim removes the head");
        check(h.size() == 4, "trim keeps the cap");
        check(h.at(0).get("role").as_string_or("") != "tool",
              "trim never starts with a tool result");
    }
    // edit single
    {
        tim::ToolResult r = tim::execute_tool(
            "edit", parse_args(R"({"path":"a.txt","old":"line1","new":"LINE1"})"), root);
        check(!r.is_error, "edit ok");
        std::ifstream f(root + "/a.txt");
        std::string content((std::istreambuf_iterator<char>(f)),
                            std::istreambuf_iterator<char>());
        check(content.find("LINE1") != std::string::npos, "edit replaced");
    }
    // edit missing -> error
    {
        tim::ToolResult r = tim::execute_tool(
            "edit", parse_args(R"({"path":"a.txt","old":"NOPE","new":"x"})"), root);
        check(r.is_error, "edit missing errors");
    }
    // edit replace_all
    {
        tim::execute_tool("write",
                          parse_args(R"({"path":"b.txt","content":"x x x"})"), root);
        tim::ToolResult r = tim::execute_tool(
            "edit",
            parse_args(R"({"path":"b.txt","old":"x","new":"y","replace_all":true})"), root);
        check(!r.is_error, "edit all ok");
        std::ifstream f(root + "/b.txt");
        std::string content((std::istreambuf_iterator<char>(f)),
                            std::istreambuf_iterator<char>());
        check(content == "y y y", "edit all replaced every occurrence");
    }
    // argument aliases: модели из других харнессов шлют file_path/old_string
    {
        tim::ToolResult w = tim::execute_tool(
            "write",
            parse_args(R"({"file_path":"alias.txt","content":"hello old world"})"),
            root);
        check(!w.is_error && fs::exists(root + "/alias.txt"),
              "write accepts file_path");
        tim::ToolResult r =
            tim::execute_tool("read", parse_args(R"({"file_path":"alias.txt"})"),
                              root);
        check(!r.is_error && r.text.find("hello old world") != std::string::npos,
              "read accepts file_path");
        tim::ToolResult e = tim::execute_tool(
            "edit",
            parse_args(R"({"file_path":"alias.txt","old_string":"old","new_string":"new"})"),
            root);
        check(!e.is_error, "edit accepts old_string/new_string");
        tim::ToolResult b = tim::execute_tool(
            "bash", parse_args(R"({"cmd":"echo alias-cmd","timeout_ms":5000})"),
            root);
        check(!b.is_error && b.text.find("alias-cmd") != std::string::npos,
              "bash accepts cmd and timeout_ms");
    }
    // list
    {
        tim::ToolResult r = tim::execute_tool("list", parse_args(R"({})"), root);
        check(!r.is_error, "list ok");
        check(r.text.find("a.txt") != std::string::npos, "list shows a.txt");
        check(r.text.find("b.txt") != std::string::npos, "list shows b.txt");
    }
    // glob
    {
        tim::ToolResult r = tim::execute_tool(
            "glob", parse_args(R"({"pattern":"*.txt"})"), root);
        check(!r.is_error, "glob ok");
        check(r.text.find("a.txt") != std::string::npos, "glob finds a.txt");
        check(r.text.find("b.txt") != std::string::npos, "glob finds b.txt");
    }
    // grep
    {
        tim::ToolResult r = tim::execute_tool(
            "grep", parse_args(R"({"pattern":"LINE1"})"), root);
        check(!r.is_error, "grep ok");
        check(r.text.find("a.txt:1:") != std::string::npos, "grep hit with line");
    }
    // bash stdout + exit code
    {
        tim::ToolResult r = tim::execute_tool(
            "bash", parse_args(R"({"command":"echo hi"})"), root);
        check(!r.is_error, "bash echo ok");
        check(r.text.find("hi") != std::string::npos, "bash stdout");
    }
    {
        tim::ToolResult r = tim::execute_tool(
            "bash", parse_args(R"({"command":"exit 3"})"), root);
        check(r.is_error, "bash nonzero is error");
    }
    {
        tim::ToolResult r = tim::execute_tool(
            "bash", parse_args(R"({"command":"pwd"})"), root);
        check(!r.is_error, "bash pwd ok");
        check(r.text.find(root) != std::string::npos, "bash runs in project root");
    }
    // unknown tool
    {
        tim::ToolResult r = tim::execute_tool("nope", parse_args(R"({})"), root);
        check(r.is_error, "unknown tool errors");
    }
    // generate_image через ABI хоста (фейковый хост, без сети)
    {
        static std::vector<std::string> pushed;
        static std::string last_request;
        static std::string last_edit_request;
        static int generate_calls;
        static int edit_calls;
        pushed.clear();
        last_request.clear();
        last_edit_request.clear();
        generate_calls = 0;
        edit_calls = 0;

        LlamaHostApi api{};
        api.size = sizeof(LlamaHostApi);
        api.free_string = [](LlamaPluginHost*, char* s) { std::free(s); };
        api.image_generate_start = [](LlamaPluginHost*, const char* request) -> void* {
            ++generate_calls;
            last_request = request ? request : "";
            return reinterpret_cast<void*>(0x1);
        };
        api.image_edit_start = [](LlamaPluginHost*, const char* request) -> void* {
            ++edit_calls;
            last_edit_request = request ? request : "";
            return reinterpret_cast<void*>(0x1);
        };
        api.image_generate_wait = [](LlamaPluginHost*, void*, int) -> char* {
            return strdup(
                R"({"ok":true,"files":[{"path":"/tmp/generated.png","media_type":"image/png","bytes":1,"width":1,"height":1}],"model":"fake","provider":"Fake","cost_usd":0.02,"price_source":"override"})");
        };
        api.image_generate_cancel = [](LlamaPluginHost*, void*) {};
        api.agent_mode_push_image = [](LlamaPluginHost*, const char* path,
                                       const char* caption) {
            pushed.push_back(std::string(path) + "|" +
                             (caption ? caption : ""));
        };

        tim::g_host = reinterpret_cast<LlamaPluginHost*>(0x1);
        tim::g_api = &api;

        tim::ToolResult r = tim::execute_tool(
            "generate_image", parse_args(R"({"prompt":"cat","size":"64x64"})"),
            root);
        check(!r.is_error, "generate_image ok");
        check(r.text.find("/tmp/generated.png") != std::string::npos,
              "generate_image reports path");
        check(r.text.find("0.0200") != std::string::npos,
              "generate_image reports cost");
        check(pushed.size() == 1 &&
                  pushed[0].find("/tmp/generated.png|cat") == 0,
              "generate_image pushes image to chat");
        check(last_request.find("\"prompt\":\"cat\"") != std::string::npos,
              "generate_image sends prompt");
        check(last_request.find("\"size\":\"64x64\"") != std::string::npos,
              "generate_image sends size");
        check(generate_calls == 1 && edit_calls == 0,
              "plain generation uses image_generate_start");

        // С референсом: идёт в image_edit_start, а не в generate.
        {
            tim::ToolResult re = tim::execute_tool(
                "generate_image",
                parse_args(R"({"prompt":"make them reptiloids","image":"/tmp/ref.png"})"),
                root);
            check(!re.is_error, "generate_image edit ok");
            check(edit_calls == 1 && generate_calls == 1,
                  "edit uses image_edit_start, not generate");
            check(last_edit_request.find(
                      "\"reference_path\":\"/tmp/ref.png\"") != std::string::npos,
                  "edit sends reference_path");
        }
        {
            tim::ToolResult re = tim::execute_tool(
                "generate_image",
                parse_args(R"({"prompt":"x","image":"https://example.com/a.png"})"),
                root);
            check(!re.is_error && edit_calls == 2, "edit with URL ok");
            check(last_edit_request.find(
                      "\"reference_url\":\"https://example.com/a.png\"") !=
                      std::string::npos,
                  "edit sends reference_url");
        }
        {
            tim::ToolResult re = tim::execute_tool(
                "generate_image",
                parse_args(R"({"prompt":"x","image":"rel/ref.png"})"), root);
            check(!re.is_error && edit_calls == 3, "edit with relative path ok");
            check(last_edit_request.find(
                      "\"reference_path\":\"" + root + "/rel/ref.png\"") !=
                      std::string::npos,
                  "relative reference resolves against the project root");
        }

        // Старый хост без image_edit_start: отказ ДО вызова, и НЕ откат
        // к генерации без референса.
        {
            static int old_generate_calls;
            old_generate_calls = 0;
            LlamaHostApi old_edit_api{};
            old_edit_api.size = offsetof(LlamaHostApi, image_edit_start);
            old_edit_api.image_generate_start =
                [](LlamaPluginHost*, const char*) -> void* {
                ++old_generate_calls;
                return reinterpret_cast<void*>(0x1);
            };
            old_edit_api.image_generate_wait =
                [](LlamaPluginHost*, void*, int) -> char* {
                return strdup(
                    R"({"ok":true,"files":[{"path":"/tmp/x.png"}]})");
            };
            old_edit_api.image_generate_cancel = [](LlamaPluginHost*, void*) {};
            tim::g_api = &old_edit_api;
            tim::ToolResult ro = tim::execute_tool(
                "generate_image",
                parse_args(R"({"prompt":"x","image":"/tmp/ref.png"})"), root);
            check(ro.is_error, "edit on old host errors");
            check(old_generate_calls == 0,
                  "old host does not silently fall back to generate");
        }

        // Старый хост без поля: отказ ДО вызова, а не nullptr-вызов.
        LlamaHostApi old_api{};
        old_api.size = offsetof(LlamaHostApi, image_generate_start);
        tim::g_api = &old_api;
        tim::ToolResult r2 = tim::execute_tool(
            "generate_image", parse_args(R"({"prompt":"cat"})"), root);
        check(r2.is_error, "generate_image without ABI errors");

        tim::g_host = nullptr;
        tim::g_api = nullptr;
    }
    // terminal_log через ABI хоста (фейковый хост, без терминала)
    {
        LlamaHostApi api{};
        api.size = sizeof(LlamaHostApi);
        api.free_string = [](LlamaPluginHost*, char* s) { std::free(s); };
        api.terminal_log_read = [](LlamaPluginHost*, int max_chars) -> char* {
            std::string text =
                "boot ok\nERROR: model failed\n[Plugin:tim_coder] step 1\n";
            if (max_chars > 0 && text.size() > static_cast<size_t>(max_chars))
                text = text.substr(text.size() - max_chars);
            return strdup(text.c_str());
        };
        tim::g_host = reinterpret_cast<LlamaPluginHost*>(0x1);
        tim::g_api = &api;

        tim::ToolResult r =
            tim::execute_tool("terminal_log", parse_args(R"({})"), root);
        check(!r.is_error && r.text.find("model failed") != std::string::npos,
              "terminal_log reads host log");
        tim::ToolResult rf = tim::execute_tool(
            "terminal_log", parse_args(R"({"pattern":"error"})"), root);
        check(!rf.is_error && rf.text.find("ERROR") != std::string::npos &&
                  rf.text.find("boot ok") == std::string::npos,
              "terminal_log filters by pattern");
        tim::ToolResult rm = tim::execute_tool(
            "terminal_log", parse_args(R"({"pattern":"nothing-matches"})"),
            root);
        check(!rm.is_error &&
                  rm.text.find("no terminal log lines match") !=
                      std::string::npos,
              "terminal_log reports empty filter");

        // Старый хост без поля: отказ, а не nullptr-вызов.
        LlamaHostApi old{};
        old.size = offsetof(LlamaHostApi, terminal_log_read);
        tim::g_api = &old;
        tim::ToolResult ro =
            tim::execute_tool("terminal_log", parse_args(R"({})"), root);
        check(ro.is_error, "terminal_log without ABI errors");

        tim::g_host = nullptr;
        tim::g_api = nullptr;
    }
    // repo_map ranking: scripts/tests do not crowd out application code
    {
        check(tim::repo_path_rank_weight("src/core/app.cpp") == 1.0,
              "app code keeps full rank weight");
        check(tim::repo_path_rank_weight("scripts/smoke.py") < 0.7,
              "scripts are demoted in the map");
        check(tim::repo_path_rank_weight("tests/test_app.cpp") < 0.8,
              "tests are demoted in the map");
    }

    // rag_policy: явная политика важнее автоопределения, неизвестность = paid
    {
        using tim::resolve_rag_policy;
        check(resolve_rag_policy("free", 0) == "free", "explicit free wins");
        check(resolve_rag_policy("paid", 1) == "paid", "explicit paid wins");
        check(resolve_rag_policy("off", 1) == "off", "explicit off wins");
        check(resolve_rag_policy("auto", 1) == "free", "local embeddings = free");
        check(resolve_rag_policy("auto", 0) == "paid", "remote embeddings = paid");
        check(resolve_rag_policy("auto", -1) == "paid",
              "unknown embeddings are treated as paid");
        check(resolve_rag_policy("", -1) == "paid", "empty policy = auto");
        check(resolve_rag_policy("bogus", 1) == "free",
              "unknown policy value = auto");
        check(tim::rag_policy_hint("free").find("rag_index") !=
                  std::string::npos,
              "free hint mentions indexing");
        check(tim::rag_policy_hint("paid").find("стоить") != std::string::npos,
              "paid hint warns about cost");
        check(tim::rag_policy_hint("off").find("не зови") != std::string::npos,
              "off hint forbids RAG");
    }

    // repo_map: локальная карта проекта, кэш и жёсткий бюджет символов
    {
        const std::string rroot = root + "/repomap_proj";
        const std::string rdata = root + "/repomap_data";
        fs::remove_all(rroot, ec);
        fs::remove_all(rdata, ec);
        fs::create_directories(rroot + "/src", ec);
        fs::create_directories(rroot + "/include", ec);
        std::ofstream(rroot + "/include/util.h")
            << "#pragma once\nint helper(int x);\n";
        std::ofstream(rroot + "/src/util.cpp")
            << "#include \"util.h\"\nint helper(int x) { return x + 1; }\n";
        std::ofstream(rroot + "/src/main.cpp")
            << "#include \"util.h\"\nint main() { return helper(1); }\n";
        std::ofstream(rroot + "/README.md") << "# demo project\n## build\n";
        for (int i = 0; i < 12; ++i) {
            std::ofstream f(rroot + "/src/mod" + std::to_string(i) + ".cpp");
            f << "#include \"util.h\"\nint mod" << i << "_fn() { return " << i
              << "; }\n";
        }

        tim::data_dir = rdata;

        static int ast_calls = 0;
        ast_calls = 0;
        LlamaHostApi api{};
        api.size = sizeof(LlamaHostApi);
        api.free_string = [](LlamaPluginHost*, char* s) { std::free(s); };
        api.llm_ast_symbols = [](LlamaPluginHost*, const char* path,
                                 const char*) -> char* {
            ++ast_calls;
            const std::string p = path ? path : "";
            std::string name = "declared_helper";
            if (p.find("main.cpp") != std::string::npos) name = "main";
            else if (p.find("util.cpp") != std::string::npos) name = "helper";
            else if (p.find("util.h") == std::string::npos) {
                const size_t pos = p.find("/mod");
                if (pos != std::string::npos) {
                    const size_t e = p.find(".cpp", pos);
                    name = p.substr(pos + 1, e - pos - 1) + "_fn";
                }
            }
            if (p.size() >= 3 && p.compare(p.size() - 3, 3, ".md") == 0) {
                return strdup(
                    R"({"ok":1,"ast":false,"language":"md","symbols":[],"refs":[],"reason":"no grammar"})");
            }
            // Ссылки символов: main.cpp зовёт helper и наследует worker_base,
            // mod3.cpp зовёт helper.
            std::string refs = "[]";
            if (p.find("main.cpp") != std::string::npos)
                refs = R"([{"kind":"call","name":"helper","line":2},{"kind":"inherit","name":"worker_base","line":3}])";
            else if (p.find("mod3.cpp") != std::string::npos)
                refs = R"([{"kind":"call","name":"helper","line":2}])";
            const std::string json =
                R"({"ok":1,"ast":true,"language":"cpp","symbols":[{"kind":"function","name":")" +
                name + R"(","parent":"","line":2,"end_line":4}],"refs":)" +
                refs + "}";
            return strdup(json.c_str());
        };
        tim::g_host = reinterpret_cast<LlamaPluginHost*>(0x1);
        tim::g_api = &api;

        const tim::ToolResult m1 =
            tim::execute_tool("repo_map", parse_args("{}"), rroot);
        check(!m1.is_error, "repo_map ok");
        check(m1.text.find("src/main.cpp") != std::string::npos,
              "repo_map lists main.cpp");
        check(m1.text.find("main:f@2-4") != std::string::npos,
              "repo_map shows the main symbol with its line range");
        check(m1.text.find("helper:f@2") != std::string::npos,
              "repo_map shows helper");
        check(m1.text.find("README.md") != std::string::npos,
              "repo_map lists README");
        check(m1.text.find("include/util.h <-14") != std::string::npos,
              "repo_map shows the incoming link count");
        const int calls_after_first = ast_calls;
        check(calls_after_first == 15,
              "repo_map asks the host AST once per code file");

        const tim::ToolResult m2 =
            tim::execute_tool("repo_map", parse_args("{}"), rroot);
        check(ast_calls == calls_after_first,
              "repo_map does not reparse unchanged files");
        check(m2.text.find("cache=16") != std::string::npos,
              "repo_map reports cache hits");

        const tim::ToolResult zoom = tim::execute_tool(
            "repo_map", parse_args(R"({"path":"src"})"), rroot);
        check(zoom.text.find("src/main.cpp") != std::string::npos &&
                  zoom.text.find("include/util.h") == std::string::npos,
              "repo_map path filter narrows the tree");

        const tim::ToolResult tiny = tim::execute_tool(
            "repo_map", parse_args(R"({"max_chars":500})"), rroot);
        check(tiny.text.find("truncated") != std::string::npos,
              "repo_map marks truncation");
        check(tiny.text.size() < m1.text.size(),
              "repo_map budget shrinks the output");
        check(tiny.text.size() <= 700, "repo_map respects the char budget");
        check(tiny.text.find("cache=16") != std::string::npos,
              "a narrow call does not evict the rest of the cache");

        // impact: обратный индекс symbol -> файлы/строки из ссылок AST.
        const tim::ToolResult im = tim::execute_tool(
            "repo_map", parse_args(R"({"mode":"impact","symbol":"helper"})"),
            rroot);
        check(!im.is_error, "impact ok");
        check(im.text.find("def src/util.cpp:2 function") != std::string::npos,
              "impact finds the definition");
        check(im.text.find("ref src/main.cpp:2 call") != std::string::npos,
              "impact finds a call site");
        check(im.text.find("ref src/mod3.cpp:2 call") != std::string::npos,
              "impact finds every call site");
        const tim::ToolResult imi = tim::execute_tool(
            "repo_map", parse_args(R"({"mode":"impact","symbol":"worker_base"})"),
            rroot);
        check(imi.text.find("ref src/main.cpp:3 inherit") != std::string::npos,
              "impact reports inheritance refs");
        check(im.text.find("approximate") == std::string::npos,
              "impact is exact when every code file has AST");
        const tim::ToolResult ime = tim::execute_tool(
            "repo_map", parse_args(R"({"mode":"impact"})"), rroot);
        check(ime.is_error, "impact without symbol is an error");
        const tim::ToolResult imj = tim::execute_tool(
            "repo_map",
            parse_args(R"({"mode":"impact","symbol":"helper","format":"json"})"),
            rroot);
        tim::Json ij;
        std::string ierr;
        check(tim::Json::parse(imj.text, ij, &ierr), "impact json parses");
        check(ij.get("mode").as_string_or("") == "impact" &&
                  ij.get("stats").get("defs").as_int(0) == 1 &&
                  ij.get("stats").get("refs").as_int(0) == 2,
              "impact json reports definitions and references");
        check(ij.get("stats").get("approximate").as_bool(true) == false,
              "impact json is not approximate with AST");

        // Старый хост без llm_ast_symbols: текстовый скан, без падений.
        LlamaHostApi old_api{};
        old_api.size = offsetof(LlamaHostApi, llm_ast_symbols);
        tim::g_api = &old_api;
        const tim::ToolResult fb = tim::execute_tool(
            "repo_map", parse_args(R"({"refresh":true})"), rroot);
        check(!fb.is_error && fb.text.find("helper:f@2") != std::string::npos,
              "repo_map falls back to a text scan on an old host");
        check(fb.text.find("ast=0") != std::string::npos,
              "repo_map reports the fallback");
        // Без AST ссылок нет: impact обязан сказать «приблизительно»,
        // а не выдать пустоту за «никто не зовёт».
        const tim::ToolResult im_fb = tim::execute_tool(
            "repo_map", parse_args(R"({"mode":"impact","symbol":"helper"})"),
            rroot);
        check(im_fb.text.find("approximate=1") != std::string::npos,
              "impact is marked approximate without AST");
        tim::g_api = &api;  // вернуть полный ABI после проверки старого хоста

        // Импорты без кавычек: Python/Rust/Java тоже дают рёбра графа.
        fs::create_directories(rroot + "/pyapp", ec);
        std::ofstream(rroot + "/pyapp/zcore.py") << "def core():\n    return 1\n";
        for (int i = 1; i <= 5; ++i)
            std::ofstream(rroot + "/pyapp/a" + std::to_string(i) + ".py")
                << "from . import zcore\n";
        // Цепочка a1 -> b1 для проверки глубины обратных зависимостей.
        std::ofstream(rroot + "/pyapp/b1.py") << "from . import a1\n";
        const tim::ToolResult py = tim::execute_tool(
            "repo_map", parse_args(R"({"path":"pyapp"})"), rroot);
        const size_t py_core = py.text.find("zcore.py");
        const size_t py_leaf = py.text.find("a1.py");
        check(py_core != std::string::npos && py_leaf != std::string::npos &&
                  py_core < py_leaf,
              "python imports rank the imported module first");

        fs::create_directories(rroot + "/rsapp", ec);
        std::ofstream(rroot + "/rsapp/zcore.rs") << "pub fn core() {}\n";
        for (int i = 1; i <= 5; ++i)
            std::ofstream(rroot + "/rsapp/a" + std::to_string(i) + ".rs")
                << (i == 1 ? "use crate::zcore::Core;\n"
                           : "use crate::zcore;\n");
        const tim::ToolResult rs = tim::execute_tool(
            "repo_map", parse_args(R"({"path":"rsapp"})"), rroot);
        const size_t rs_core = rs.text.find("zcore.rs");
        const size_t rs_leaf = rs.text.find("a1.rs");
        check(rs_core != std::string::npos && rs_leaf != std::string::npos &&
                  rs_core < rs_leaf,
              "rust use/mod rank the imported module first");

        fs::create_directories(rroot + "/javaapp", ec);
        std::ofstream(rroot + "/javaapp/ZCore.java")
            << "public class ZCore {}\n";
        for (int i = 1; i <= 5; ++i)
            std::ofstream(rroot + "/javaapp/A" + std::to_string(i) + ".java")
                << "import javaapp.ZCore;\n";
        const tim::ToolResult jv = tim::execute_tool(
            "repo_map", parse_args(R"({"path":"javaapp"})"), rroot);
        const size_t jv_core = jv.text.find("ZCore.java");
        const size_t jv_leaf = jv.text.find("A1.java");
        check(jv_core != std::string::npos && jv_leaf != std::string::npos &&
                  jv_core < jv_leaf,
              "java imports rank the imported class first");

        // Обратные зависимости: кто сломается, если править zcore.py.
        const tim::ToolResult rev1 = tim::execute_tool(
            "repo_map",
            parse_args(R"({"path":"pyapp/zcore.py","reverse":true,"depth":1})"),
            rroot);
        check(rev1.text.find("reverse deps of pyapp/zcore.py") !=
                  std::string::npos,
              "reverse mode names the target");
        check(rev1.text.find("d=1 pyapp/a1.py") != std::string::npos,
              "reverse mode lists direct dependents");
        check(rev1.text.find("pyapp/b1.py") == std::string::npos,
              "reverse depth=1 hides transitive dependents");
        const tim::ToolResult rev2 = tim::execute_tool(
            "repo_map",
            parse_args(R"({"path":"pyapp/zcore.py","reverse":true,"depth":2})"),
            rroot);
        check(rev2.text.find("d=2 pyapp/b1.py") != std::string::npos,
              "reverse depth=2 reaches the chain");
        const tim::ToolResult rev_missing = tim::execute_tool(
            "repo_map", parse_args(R"({"path":"nope.cpp","reverse":true})"),
            rroot);
        check(rev_missing.is_error, "reverse mode reports an unknown target");

        // .gitignore чистит карту: runtime-каталоги не выглядят структурой.
        fs::create_directories(rroot + "/junkdir", ec);
        fs::create_directories(rroot + "/rootonly", ec);
        fs::create_directories(rroot + "/src/rootonly", ec);
        std::ofstream(rroot + "/junkdir/junk.cpp") << "int junk();\n";
        std::ofstream(rroot + "/rootonly/top.cpp") << "int top();\n";
        std::ofstream(rroot + "/src/rootonly/nested.cpp") << "int nested();\n";
        std::ofstream(rroot + "/.gitignore") << "junkdir/\n/rootonly/\n";
        const tim::ToolResult clean = tim::execute_tool(
            "repo_map", parse_args(R"({"max_chars":20000})"), rroot);
        check(clean.text.find("junkdir/junk.cpp") == std::string::npos,
              "gitignore hides an unanchored runtime dir");
        check(clean.text.find("rootonly/top.cpp") == std::string::npos,
              "gitignore hides an anchored root dir");
        check(clean.text.find("src/rootonly/nested.cpp") != std::string::npos,
              "an anchored ignore does not hide a nested source dir");

        // JSON-формат: стабильная схема для внешних инструментов и port-map.
        {
            const tim::ToolResult js = tim::execute_tool(
                "repo_map", parse_args(R"({"format":"json","path":"pyapp"})"),
                rroot);
            tim::Json j;
            std::string jerr;
            check(tim::Json::parse(js.text, j, &jerr), "repo_map json parses");
            check(j.get("version").as_int(0) == 1,
                  "repo_map json has a schema version");
            const tim::Json& jf = j.get("files");
            check(jf.size() == 7, "repo_map json lists every file in scope");
            const tim::Json* zcore = nullptr;
            const tim::Json* a1 = nullptr;
            for (size_t k = 0; k < jf.size(); ++k) {
                const std::string p =
                    jf.at(k).get("path").as_string_or("");
                if (p == "pyapp/zcore.py") zcore = &jf.at(k);
                if (p == "pyapp/a1.py") a1 = &jf.at(k);
            }
            check(zcore != nullptr && zcore->get("fan_in").as_int(0) == 5,
                  "repo_map json carries fan-in");
            check(a1 != nullptr && a1->get("deps").size() == 1 &&
                      a1->get("deps").at(0).as_string_or("") ==
                          "pyapp/zcore.py",
                  "repo_map json carries resolved deps");
            check(zcore != nullptr && zcore->get("symbols").size() > 0,
                  "repo_map json carries symbols");
        }
        {
            const tim::ToolResult js = tim::execute_tool(
                "repo_map",
                parse_args(R"({"format":"json","path":"pyapp/zcore.py",)"
                           R"("reverse":true,"depth":2})"),
                rroot);
            tim::Json j;
            std::string jerr;
            check(tim::Json::parse(js.text, j, &jerr),
                  "reverse json parses");
            check(j.get("mode").as_string_or("") == "reverse",
                  "reverse json names the mode");
            bool b1 = false;
            const tim::Json& dep = j.get("dependents");
            for (size_t k = 0; k < dep.size(); ++k)
                if (dep.at(k).get("path").as_string_or("") == "pyapp/b1.py" &&
                    dep.at(k).get("depth").as_int(0) == 2)
                    b1 = true;
            check(b1, "reverse json carries depth");
        }
        {
            const tim::ToolResult js = tim::execute_tool(
                "repo_map", parse_args(R"({"format":"json","max_chars":500})"),
                rroot);
            tim::Json j;
            std::string jerr;
            check(tim::Json::parse(js.text, j, &jerr),
                  "a tight json budget still yields valid json");
            check(j.get("stats").get("truncated").as_bool(false),
                  "a tight json budget marks truncation");
        }

        // Архитектурный режим: модули, связи, точки входа.
        {
            const tim::ToolResult arch = tim::execute_tool(
                "repo_map", parse_args(R"({"mode":"arch"})"), rroot);
            check(arch.text.find("arch: modules=") != std::string::npos,
                  "arch mode has a header");
            check(arch.text.find(" src files=") != std::string::npos,
                  "arch groups files into modules");
            check(arch.text.find("src -> include: 14") != std::string::npos,
                  "arch shows module edges");
            check(arch.text.find("entry: src/main.cpp") != std::string::npos,
                  "arch finds the entry point");
        }
        {
            const tim::ToolResult archj = tim::execute_tool(
                "repo_map",
                parse_args(R"({"mode":"arch","format":"json"})"), rroot);
            tim::Json aj;
            std::string aerr;
            check(tim::Json::parse(archj.text, aj, &aerr),
                  "arch json parses");
            check(aj.get("mode").as_string_or("") == "arch",
                  "arch json names the mode");
            check(aj.get("modules").size() >= 5,
                  "arch json lists modules");
            check(aj.get("edges").size() == 1 &&
                      aj.get("edges").at(0).get("from").as_string_or("") ==
                          "src" &&
                      aj.get("edges").at(0).get("to").as_string_or("") ==
                          "include",
                  "arch json carries module edges");
        }

        // out=: полный JSON пишется в проект, в контекст уходит только сводка.
        {
            const std::string schema_path = rroot + "/docs/schema.json";
            fs::remove(schema_path, ec);
            const tim::ToolResult saved = tim::execute_tool(
                "repo_map",
                parse_args(R"({"format":"json","path":"pyapp",)"
                           R"("max_chars":500,"out":"docs/schema.json"})"),
                rroot);
            check(saved.text.find("saved repo map to docs/schema.json") !=
                      std::string::npos,
                  "repo_map out returns a short summary");
            check(fs::exists(schema_path),
                  "repo_map out writes the schema file");
            std::ifstream sf(schema_path);
            std::ostringstream ss;
            ss << sf.rdbuf();
            tim::Json sj;
            std::string serr;
            check(tim::Json::parse(ss.str(), sj, &serr),
                  "the saved schema is valid json");
            check(sj.get("files").size() == 7,
                  "out= is not clipped by the context budget");
            const tim::ToolResult escaped = tim::execute_tool(
                "repo_map",
                parse_args(R"({"format":"json","out":"../escape.json"})"),
                rroot);
            check(escaped.is_error,
                  "out= rejects a path outside the project");
            const tim::ToolResult wrong = tim::execute_tool(
                "repo_map", parse_args(R"({"out":"docs/x.txt"})"), rroot);
            check(wrong.is_error, "out= requires json format");
        }

        // Кэш другой версии (старый разбор) не переиспользуется.
        std::string cache_file;
        for (const auto& e : fs::directory_iterator(rdata + "/tim_coder/repomap"))
            cache_file = e.path().string();
        check(!cache_file.empty(), "repo_map wrote a cache file");
        if (!cache_file.empty()) {
            std::ifstream cf(cache_file);
            std::ostringstream cs;
            cs << cf.rdbuf();
            std::string text = cs.str();
            // Версию не пинуем числом: каждый bump формата ломал бы тест.
            // Проверяем, что она записана и что чужую версию кэш игнорирует.
            const size_t vp = text.find("\"version\":");
            check(vp != std::string::npos, "cache carries the format version");
            if (vp != std::string::npos) {
                const size_t num = vp + 10;
                const size_t end = text.find_first_of(",}", num);
                const std::string old_ver = text.substr(num, end - num);
                text.replace(num, old_ver.size(),
                             old_ver == "1" ? "999" : "1");
            }
            std::ofstream(cache_file) << text;
            const int calls_before = ast_calls;
            tim::execute_tool("repo_map", parse_args("{}"), rroot);
            check(ast_calls > calls_before,
                  "repo_map rebuilds a cache from another version");
        }

        // tests_for: обратные зависимости, отфильтрованные до тестовых путей.
        fs::create_directories(rroot + "/tests", ec);
        std::ofstream(rroot + "/tests/util_test.cpp")
            << "#include \"util.h\"\nvoid check_helper() { helper(1); }\n";
        const tim::ToolResult tf = tim::execute_tool(
            "repo_map", parse_args(R"({"tests_for":"include/util.h"})"), rroot);
        check(!tf.is_error, "tests_for ok");
        check(tf.text.find("tests/util_test.cpp") != std::string::npos,
              "tests_for finds the test that includes the header");
        check(tf.text.find("src/main.cpp") == std::string::npos,
              "tests_for drops non-test dependents");
        const tim::ToolResult tfj = tim::execute_tool(
            "repo_map",
            parse_args(R"({"tests_for":"include/util.h","format":"json"})"),
            rroot);
        tim::Json tj;
        std::string terr;
        check(tim::Json::parse(tfj.text, tj, &terr), "tests_for json parses");
        check(tj.get("mode").as_string_or("") == "tests" &&
                  tj.get("stats").get("found").as_int(0) >= 1,
              "tests_for json reports found tests");
        const tim::ToolResult arch = tim::execute_tool(
            "repo_map", parse_args(R"({"mode":"arch","depth":1})"), rroot);
        check(arch.text.find("tests files=1 tests=1") != std::string::npos,
              "arch counts test files per module");

        // dupes: одинаковый блок в двух файлах группируется, окно решает.
        fs::create_directories(rroot + "/dup", ec);
        const std::string block =
            "int alpha(int x) {\n"
            "    const int y = x + 1;\n"
            "    if (y > 10) {\n"
            "        return y * 2;\n"
            "    }\n"
            "    return y;\n"
            "}\n";
        std::ofstream(rroot + "/dup/a.cpp") << block;
        std::ofstream(rroot + "/dup/b.cpp") << "#include <x>\n" << block;
        const tim::ToolResult dp = tim::execute_tool(
            "repo_map",
            parse_args(R"({"mode":"dupes","path":"dup","min_lines":5})"),
            rroot);
        check(!dp.is_error, "dupes ok");
        check(dp.text.find("dup/a.cpp:1-7") != std::string::npos &&
                  dp.text.find("dup/b.cpp:2-8") != std::string::npos,
              "dupes groups the copied block in both files");
        const tim::ToolResult dpj = tim::execute_tool(
            "repo_map",
            parse_args(
                R"({"mode":"dupes","path":"dup","min_lines":5,"format":"json"})"),
            rroot);
        tim::Json dj;
        std::string derr;
        check(tim::Json::parse(dpj.text, dj, &derr), "dupes json parses");
        check(dj.get("stats").get("groups").as_int(0) == 1,
              "dupes json reports one group");
        const tim::ToolResult dshort = tim::execute_tool(
            "repo_map",
            parse_args(R"({"mode":"dupes","path":"dup","min_lines":8})"),
            rroot);
        check(dshort.text.find("groups=0") != std::string::npos,
              "min_lines filters short matches");

        // compile_commands.json: -I разрешает include точнее, чем basename.
        fs::create_directories(rroot + "/incA", ec);
        fs::create_directories(rroot + "/incB", ec);
        fs::create_directories(rroot + "/cdbapp", ec);
        std::ofstream(rroot + "/incA/util.h") << "int from_a();\n";
        std::ofstream(rroot + "/incB/util.h") << "int from_b();\n";
        std::ofstream(rroot + "/cdbapp/use.cpp")
            << "#include \"util.h\"\nint use() { return from_a(); }\n";
        std::ofstream(rroot + "/compile_commands.json")
            << R"([{"directory":")" << rroot
            << R"(","file":"cdbapp/use.cpp","arguments":["c++","-IincA","-c","cdbapp/use.cpp"]}])";
        const tim::ToolResult rev_a = tim::execute_tool(
            "repo_map", parse_args(R"({"path":"incA/util.h","reverse":true})"),
            rroot);
        const tim::ToolResult rev_b = tim::execute_tool(
            "repo_map", parse_args(R"({"path":"incB/util.h","reverse":true})"),
            rroot);
        check(rev_a.text.find("cdbapp/use.cpp") != std::string::npos,
              "compile_commands include-dir links the right header");
        check(rev_b.text.find("cdbapp/use.cpp") == std::string::npos,
              "compile_commands stops the basename guess");
        const tim::ToolResult cdbmap = tim::execute_tool(
            "repo_map", parse_args(R"({"max_chars":2000})"), rroot);
        check(cdbmap.text.find("cdb=1") != std::string::npos,
              "repo_map reports the compile db");

        tim::g_host = nullptr;
        tim::g_api = nullptr;
        tim::data_dir = ".";
    }

    // skills: full/index/off
    {
        const std::string sd = root + "/skills_proj";
        fs::create_directories(sd, ec);
        std::ofstream(sd + "/one.md")
            << "# one\nDescription: first skill.\n\nBODY-ONE\n";
        const auto skills = tim::load_skills(sd);
        check(skills.size() == 1 && skills[0].name == "one" &&
                  !skills[0].path.empty(),
              "skills load with their path");
        const std::string full = tim::skills_prompt(skills, "full");
        check(full.find("BODY-ONE") != std::string::npos,
              "full skills inject the body");
        const std::string index = tim::skills_prompt(skills, "index");
        check(index.find("BODY-ONE") == std::string::npos &&
                  index.find("one.md") != std::string::npos,
              "index skills list the path but not the body");
        check(tim::skills_prompt(skills, "off").empty(),
              "off disables skills");

        // Modes: навык чужого режима не попадает в промпт (B2).
        std::ofstream(sd + "/two.md")
            << "# two\nDescription: news only.\nModes: news, helper\n\nBODY-TWO\n";
        const auto tagged = tim::load_skills(sd);
        check(tim::skills_prompt(tagged, "index", "tim_coder")
                      .find("news only.") == std::string::npos,
              "mode filter drops skills with other Modes");
        check(tim::skills_prompt(tagged, "index", "helper")
                      .find("news only.") != std::string::npos,
              "mode filter keeps matching skills");
        check(tim::skills_prompt(tagged, "index").find("news only.") !=
                  std::string::npos,
              "no tag keeps all skills");
    }

    // tool specs / tools json
    {
        check(tim::tool_specs().size() == 28, "twenty eight tools");
        std::string tj = tim::build_tools_json();
        check(tj.find("\"function\"") != std::string::npos, "tools json has function");
        check(tj.find("\"bash\"") != std::string::npos, "tools json has bash");
        check(tj.find("\"terminal_log\"") != std::string::npos,
              "tools json has terminal_log");
        check(tj.find("\"repo_map\"") != std::string::npos,
              "tools json has repo_map");
        check(tj.find("\"archive_search\"") != std::string::npos,
              "tools json has archive_search");
        check(tj.find("\"generate_image\"") != std::string::npos,
              "tools json has generate_image");
        check(tj.find("\"image\":{\"type\":\"string\"}") != std::string::npos,
              "tools json has image parameter");
        check(tj.find("\"web_render\"") != std::string::npos,
              "tools json has web_render");
        check(tj.find("\"ask_user\"") != std::string::npos,
              "tools json has ask_user");
        check(tj.find("\"browser\"") != std::string::npos,
              "tools json has browser");

        // Профили: маленькой задаче не нужны схемы веба/медиа/RAG.
        check(tim::tool_profile_has("minimal", "bash") &&
                  !tim::tool_profile_has("minimal", "repo_map"),
              "minimal profile keeps only core tools");
        check(tim::tool_profile_has("code", "repo_map") &&
                  !tim::tool_profile_has("code", "browser"),
              "code profile drops web and media");
        const std::string tj_min = tim::build_tools_json("minimal");
        check(tj_min.find("\"bash\"") != std::string::npos &&
                  tj_min.find("\"repo_map\"") == std::string::npos,
              "minimal tools json is filtered");
        const std::string tj_code = tim::build_tools_json("code");
        check(tj_code.find("\"repo_map\"") != std::string::npos &&
                  tj_code.find("\"browser\"") == std::string::npos,
              "code tools json is filtered");
        check(tj_code.size() < tj.size(),
              "a narrower profile is a smaller tools json");

        // Групповой профиль режима (B1): инструмент доступен, только если
        // разрешены все его группы.
        check(tim::tool_profile_allows("fs.read,ask_user", {"fs.read"}) &&
                  !tim::tool_profile_allows("fs.read,ask_user",
                                            {"fs.read", "web"}),
              "explicit group profile requires all groups");
        const std::string tj_helper = tim::build_tools_json("fs.read,ask_user");
        check(tj_helper.find("\"read\"") != std::string::npos &&
                  tj_helper.find("\"bash\"") == std::string::npos &&
                  tj_helper.find("\"web_render\"") == std::string::npos,
              "group profile keeps only allowed groups");
        // switch_mode доступен в fs.read,mode.switch, но не в minimal.
        check(tim::tool_profile_allows("fs.read,mode.switch", {"fs.read"}),
              "switch_mode group profile");
        check(tim::tool_profile_allows("fs.read,mode.switch", {"mode.switch"}),
              "switch_mode group profile");
        check(!tim::tool_profile_allows("minimal", {"mode.switch"}),
              "minimal does not have switch_mode");
    }

    // Prompt budget: размер build_tools_json для каждого профиля режима (B1/B3).
    // Лимиты — защита от случайного раздувания промпта. Если тест падает —
    // либо добавился инструмент, либо профиль режима тащит лишнее.
    {
        // tim_coder (full): все 26 инструментов.
        const std::string tj_full = tim::build_tools_json("full");
        check(tj_full.size() > 8000 && tj_full.size() < 14000,
              "full tools json budget: 8-14 KB, got " +
                  std::to_string(tj_full.size()) + " bytes");

        // code: без web и image.
        const std::string tj_code = tim::build_tools_json("code");
        check(tj_code.size() < tj_full.size() && tj_code.size() > 6000,
              "code tools json smaller than full, got " +
                  std::to_string(tj_code.size()) + " bytes");

        // minimal: только fs.read, fs.write, exec, todo, ask_user.
        const std::string tj_min = tim::build_tools_json("minimal");
        check(tj_min.size() > 500 && tj_min.size() < 4000,
              "minimal tools json budget: 0.5-4 KB, got " +
                  std::to_string(tj_min.size()) + " bytes");

        // assistant: fs.read, ask_user, mode.switch.
        const std::string tj_asst = tim::build_tools_json("fs.read,ask_user,mode.switch");
        check(tj_asst.size() > 200 && tj_asst.size() < 3000,
              "assistant tools json budget: 0.2-3 KB, got " +
                  std::to_string(tj_asst.size()) + " bytes");

        // tim_helper: fs.read, fs.write, ask_user, mode.switch, settings.domain.
        const std::string tj_hlp = tim::build_tools_json(
            "fs.read,fs.write,ask_user,mode.switch,settings.domain");
        check(tj_hlp.size() > 500 && tj_hlp.size() < 6000,
              "helper tools json budget: 0.5-6 KB, got " +
                  std::to_string(tj_hlp.size()) + " bytes");

        // news_rewriter: базовые + news.domain.
        const std::string tj_news = tim::build_tools_json("fs.read,rag,memory,image,news.domain");
        check(tj_news.size() > 1000 && tj_news.size() < 10000,
              "news tools json budget: 1-10 KB, got " +
                  std::to_string(tj_news.size()) + " bytes");
    }

    // Prompt budget: размер skills_prompt с разными tag_filter (B2).
    {
        const std::string sd = root + "/budget_skills";
        fs::create_directories(sd);
        std::ofstream(sd + "/coding.md")
            << "# Coding\nDescription: Code editing\nModes: tim_coder\n\n"
            << std::string(500, 'A') << "\n";
        std::ofstream(sd + "/helper.md")
            << "# Helper\nDescription: Settings helper\nModes: helper\n\n"
            << std::string(500, 'B') << "\n";
        std::ofstream(sd + "/common.md")
            << "# Common\nDescription: Available to all\n\n"
            << std::string(500, 'C') << "\n";
        const auto sk = tim::load_skills(sd);

        // Без фильтра — все навыки.
        const std::string all = tim::skills_prompt(sk, "full", "");
        check(all.size() > 1000 && all.size() < 3000,
              "all skills prompt budget: 1-3 KB, got " +
                  std::to_string(all.size()) + " bytes");

        // tim_coder — только coding.md + common.md.
        const std::string coder = tim::skills_prompt(sk, "full", "tim_coder");
        check(coder.size() > 500 && coder.size() < 2000,
              "tim_coder skills prompt budget: 0.5-2 KB, got " +
                  std::to_string(coder.size()) + " bytes");
        check(coder.find("Coding") != std::string::npos &&
                  coder.find("Helper") == std::string::npos,
              "tim_coder gets coding but not helper skills");

        // helper — только helper.md + common.md.
        const std::string helper_sk = tim::skills_prompt(sk, "full", "helper");
        check(helper_sk.size() > 500 && helper_sk.size() < 2000,
              "helper skills prompt budget: 0.5-2 KB, got " +
                  std::to_string(helper_sk.size()) + " bytes");
        check(helper_sk.find("Helper") != std::string::npos &&
                  helper_sk.find("Coding") == std::string::npos,
              "helper gets helper but not coding skills");

        // assistant (skill_tags="") — только common.md.
        const std::string asst = tim::skills_prompt(sk, "full", "");
        check(asst.find("Common") != std::string::npos,
              "untagged skills always available");

        // index mode — меньше full (только имена, не тела).
        const std::string idx = tim::skills_prompt(sk, "index", "");
        check(idx.size() < all.size() && idx.size() > 100,
              "index skills prompt smaller than full, got " +
                  std::to_string(idx.size()) + " bytes");

        fs::remove_all(sd);
    }

    // browser: без хоста честно сообщает, что недоступен
    {
        const tim::ToolResult br = tim::execute_tool(
            "browser", parse_args(R"({"url":"https://example.com"})"), root);
        check(br.is_error && br.text.find("interactive browser") != std::string::npos,
              "browser without host reports unsupported");
    }

    // ask_user: без вопроса ошибка, без хоста — честный отказ
    {
        const tim::ToolResult r = tim::execute_tool(
            "ask_user", parse_args(R"({"question":"which project?"})"), root);
        check(r.is_error && r.text.find("dialog is not available") != std::string::npos,
              "ask_user without host reports unavailable");
    }

    // headless browser tool: без хоста честно сообщает, что недоступен
    {
        const tim::ToolResult wr = tim::execute_tool(
            "web_render", parse_args(R"({"url":"https://example.com"})"), root);
        check(wr.is_error && wr.text.find("headless") != std::string::npos,
              "web_render without host reports unsupported");
    }

    // параллелить можно только чистые чтения
    {
        check(tim::tool_is_read_only("read") &&
                  tim::tool_is_read_only("grep") &&
                  tim::tool_is_read_only("glob") &&
                  tim::tool_is_read_only("list"),
              "read-only tools are marked parallel-safe");
        check(!tim::tool_is_read_only("write") &&
                  !tim::tool_is_read_only("edit") &&
                  !tim::tool_is_read_only("bash"),
              "mutating tools are not parallel-safe");
    }

    // compaction + archive (offline, deterministic)
    {
        const std::string data = root + "/data";
        tim::data_dir = data;
        tim::session_id = "testsession";

        tim::CompactConfig cc;
        cc.enabled = true;
        cc.context_tokens = 0; // окно неизвестно -> запасной порог
        cc.threshold = 0.75;
        cc.keep_recent_turns = 1;
        cc.fallback_trigger_chars = 3000;
        cc.fallback_keep_chars = 800;

        auto msg = [](const std::string& role, const std::string& content) {
            tim::Json m = tim::Json::object();
            m.set("role", tim::Json(role));
            m.set("content", tim::Json(content));
            return m;
        };

        tim::Json hist = tim::Json::array();
        hist.push_back(msg("user", std::string(6000, 'a')));
        hist.push_back(msg("assistant", std::string(6000, 'b')));
        hist.push_back(msg("user", "current task"));

        check(!tim::needs_compaction(hist, "", tim::CompactConfig{}),
              "default limits do not trigger on small history");
        check(tim::needs_compaction(hist, "", cc),
              "compaction triggers above fallback threshold");

        const size_t before = hist.size();
        tim::CompactStats st = tim::compact_messages(hist, "", cc);
        check(st.attempted, "compaction reports the attempt");
        check(st.changed && st.summarized, "compaction summarized the head");
        check(st.effective, "compaction brought context below the trigger");
        check(!tim::needs_compaction(hist, "", cc),
              "effective compaction does not retrigger immediately");
        check(st.archived_messages >= 2, "compaction archived old messages");
        check(hist.size() < before, "compaction reduced message count");
        check(hist.size() > 0 &&
                  hist.at(0).get("role").as_string() == "system",
              "compaction leaves a system summary");
        check(hist.at(hist.size() - 1).get("content").as_string() == "current task",
              "compaction keeps the latest user turn");
        check(!st.archive_id.empty(), "compaction produced an archive id");
        check(fs::exists(tim::data_dir + "/tim_coder/archive/testsession"),
              "archive directory created");

        tim::Json args = tim::Json::object();
        args.set("archive_id", tim::Json(st.archive_id));
        tim::ToolResult ar = tim::execute_tool("archive_search", args, root);
        check(!ar.is_error, "archive_search by id ok");
        check(ar.text.find("aaaa") != std::string::npos,
              "archive_search returns archived transcript");

        // keep_recent_turns=0 не должен выходить за границу массива.
        tim::Json h2 = tim::Json::array();
        h2.push_back(msg("user", std::string(6000, 'x')));
        h2.push_back(msg("assistant", std::string(6000, 'y')));
        h2.push_back(msg("user", "last"));
        tim::CompactConfig cc0 = cc;
        cc0.keep_recent_turns = 0;
        tim::CompactStats st0 = tim::compact_messages(h2, "", cc0);
        check(st0.attempted, "keep_recent_turns=0 reports the attempt");
        check(st0.changed, "keep_recent_turns=0 compacts safely");

        // История выше порога, но сокращать нечего: попытка есть, эффекта нет.
        tim::Json h3 = tim::Json::array();
        h3.push_back(msg("user", std::string(6000, 'x')));
        h3.push_back(msg("assistant", std::string(6000, 'y')));
        h3.push_back(msg("user", "last"));
        tim::CompactConfig ccKeep = cc;
        ccKeep.keep_recent_turns = 10; // не сворачивать голову
        tim::CompactStats stKeep = tim::compact_messages(h3, "", ccKeep);
        check(stKeep.attempted, "over-threshold history reports the attempt");
        check(!stKeep.changed, "nothing to compact safely means no change");
        check(!stKeep.effective, "ineffective attempt is not counted as effective");

        tim::data_dir = ".";
        tim::session_id = "default";
    }

    // compaction: служебные токены в бюджете, force и рабочее состояние в сводке
    {
        const std::string data = root + "/data2";
        tim::data_dir = data;
        tim::session_id = "testsession2";

        auto msg = [](const std::string& role, const std::string& content) {
            tim::Json m = tim::Json::object();
            m.set("role", tim::Json(role));
            m.set("content", tim::Json(content));
            return m;
        };
        auto call = [](const std::string& id, const std::string& name,
                       const std::string& args) {
            tim::Json fn = tim::Json::object();
            fn.set("name", tim::Json(name));
            fn.set("arguments", tim::Json(args));
            tim::Json c = tim::Json::object();
            c.set("id", tim::Json(id));
            c.set("type", tim::Json(std::string("function")));
            c.set("function", fn);
            tim::Json m = tim::Json::object();
            m.set("role", tim::Json(std::string("assistant")));
            m.set("content", tim::Json(std::string()));
            tim::Json calls = tim::Json::array();
            calls.push_back(c);
            m.set("tool_calls", calls);
            return m;
        };

        tim::Json h = tim::Json::array();
        h.push_back(msg("user", "fix the build"));
        h.push_back(call("c1", "edit", R"({"path":"src/main.cpp","old":"a","new":"b"})"));
        h.push_back(msg("tool", "replaced 1 occurrence(s) in src/main.cpp"));
        h.push_back(call("c2", "bash", R"({"command":"cmake --build build -j4"})"));
        h.push_back(msg("tool", "error: build failed\n[exit code 2]"));
        h.push_back(msg("user", "continue"));

        // overhead_tokens учитывается в пороге: tools JSON тоже занимает окно.
        tim::CompactConfig ccOver;
        ccOver.context_tokens = 10000;
        ccOver.threshold = 0.75;
        ccOver.overhead_tokens = 8000;
        check(tim::needs_compaction(h, "", ccOver),
              "overhead tokens count toward the trigger");
        tim::CompactConfig ccNoOver = ccOver;
        ccNoOver.overhead_tokens = 0;
        check(!tim::needs_compaction(h, "", ccNoOver),
              "without overhead the same history is below the trigger");

        // force сжимает даже ниже порога (нужно для лимита сообщений).
        tim::CompactConfig ccForce;
        ccForce.context_tokens = 100000;
        ccForce.keep_recent_turns = 1;
        ccForce.force = true;
        tim::Json hf = h;
        tim::CompactStats stf = tim::compact_messages(hf, "", ccForce);
        check(stf.attempted && stf.changed, "force compacts below the trigger");

        // Сводка сохраняет рабочее состояние, а не только пересказ реплик.
        const std::string summary = hf.at(0).get("content").as_string_or("");
        check(summary.find("Working state") != std::string::npos,
              "summary has a working-state section");
        check(summary.find("src/main.cpp") != std::string::npos,
              "working state keeps changed file paths");
        check(summary.find("cmake --build") != std::string::npos,
              "working state keeps recent commands");
        check(summary.find("error: build failed") != std::string::npos,
              "working state keeps recent errors");

        tim::data_dir = ".";
        tim::session_id = "default";
    }

    // session resume: разбор лога, переключение проекта, отсутствие deadlock
    {
        const std::string data = root + "/data";
        tim::data_dir = data;
        tim::session_id = "default";
        fs::create_directories(data + "/tim_coder/sessions");

        const std::string log =
            "=== tim_coder session ===\n"
            "started: 2026-12-09 16:54:23\n"
            "user_message: first question\n"
            "root: /home/alex/sites/amedia\n"
            "=========================\n\n"
            "[16:54:23] start: root=/home/alex/sites/amedia, skills=2\n"
            "[16:54:23] user_message: first question\n"
            "[16:54:23] system_prompt:\n"
            "line one of the system prompt\n"
            "[16:54:25] assistant content: looking around\n"
            "[16:54:25]   call bash args: {\"command\": \"ls\"}\n"
            "[16:54:26]   result bash (ok): a.txt\n"
            "b.txt\n"
            "[16:54:27] TURN RESULT: done\n";
        {
            std::ofstream f(data + "/tim_coder/sessions/session_20261209_165423_0.log");
            f << log;
        }

        std::string resumed_name, resumed_root;
        tim::request_resume_session =
            [&](const std::string& n, const std::string& r) {
                resumed_name = n;
                resumed_root = r;
            };

        // Разбор лога и отсутствие deadlock. Project root при resume НЕ
        // переключается: в колбэк он приходит пустым.
        const tim::SessionLogInfo info = tim::parse_session_log(log);
        check(info.root == "/home/alex/sites/amedia", "session log root parsed");
        check(info.first_user_message == "first question",
              "session first user message parsed");
        check(info.history.size() >= 3, "session history reconstructed");
        check(info.history.at(0).get("role").as_string() == "user",
              "history starts with a user message");
        bool has_tool = false;
        bool has_system = false;
        for (size_t i = 0; i < info.history.size(); ++i) {
            const tim::Json& m = info.history.at(i);
            const std::string text = m.get("content").as_string();
            if (text.find("bash(") != std::string::npos &&
                text.find("a.txt") != std::string::npos) {
                has_tool = true;
            }
            if (m.get("role").as_string() == "system") has_system = true;
        }
        check(has_tool, "tool call and result replayed");
        check(!has_system, "system prompt is not replayed as a message");

        // Раньше вывод session_list содержал литералы \n вместо переводов строк.
        const tim::ToolResult lr =
            tim::execute_tool("session_list", tim::Json::object(), root);
        check(lr.text.find("\n- ") != std::string::npos,
              "session_list uses real newlines");
        // Проект сессии виден в списке: иначе сессии разных проектов путаются.
        check(lr.text.find("[root: /home/alex/sites/amedia]") != std::string::npos,
              "session_list shows the session root");

        // До фикса resume зависал на повторном захвате g_history_mtx.
        const tim::ToolResult rr =
            tim::resume_session("session_20261209_165423_0.log");
        check(!rr.is_error, "resume_session ok");
        check(resumed_name == "session_20261209_165423_0.log",
              "resume switches the active session");
        check(resumed_root.empty(),
              "resume does not switch the project root by itself");
        check(rr.text.find("/home/alex/sites/amedia") != std::string::npos,
              "resume still reports the session root");
        check(tim::g_history.size() >= 3, "resume loads history into memory");
        check(fs::exists(data + "/tim_coder/session_state.json"),
              "resume persists session state");

        // Явный выбор пользователя (кнопка в окне Sessions) переключает.
        tim::resume_session("session_20261209_165423_0.log", true);
        check(resumed_root == "/home/alex/sites/amedia",
              "resume can switch the project root when asked");

        // Сохранённое состояние сессии точнее реконструкции по логу.
        {
            std::ofstream f(
                data + "/tim_coder/session_state.session_20261209_165423_0.json");
            f << "[{\"role\":\"user\",\"content\":\"saved state marker\"}]";
        }
        tim::g_history = tim::Json::array();
        const tim::ToolResult rr2 =
            tim::resume_session("session_20261209_165423_0.log");
        check(!rr2.is_error && tim::g_history.size() == 1 &&
                  tim::g_history.at(0).get("content").as_string() ==
                      "saved state marker",
              "resume prefers the saved session state");

        tim::request_resume_session = nullptr;
        tim::g_history = tim::Json::array();
        tim::data_dir = ".";
        tim::session_id = "default";
    }

    // todo plan: set / read / clear + snapshot for the UI
    {
        tim::data_dir = root + "/data";
        fs::create_directories(tim::data_dir + "/tim_coder");
        const tim::ToolResult r = tim::execute_tool(
            "todo",
            parse_args(R"({"items":[{"text":"build","status":"done"},{"text":"test","status":"in_progress"},{"text":"fix"}]})"),
            root);
        check(!r.is_error && r.text.find("[x] 1. build") != std::string::npos,
              "todo sets a plan");
        check(r.text.find("[>] 2. test") != std::string::npos,
              "todo shows the current item");
        check(r.text.find("[ ] 3. fix") != std::string::npos,
              "todo shows pending items");
        check(tim::plan_snapshot().size() == 3, "todo snapshot has items");

        const tim::ToolResult r2 =
            tim::execute_tool("todo", parse_args("{}"), root);
        check(r2.text.find("test") != std::string::npos,
              "todo without items reads the plan");

        tim::execute_tool("todo", parse_args(R"({"items":[]})"), root);
        check(tim::plan_snapshot().size() == 0, "todo clears the plan");
        tim::data_dir = ".";
    }

    // per-project history: separate conversations + a persistent project list
    {
        const std::string data = root + "/data_projects";
        fs::remove_all(data, ec);
        fs::create_directories(data + "/tim_coder");
        tim::data_dir = data;
        {
            std::lock_guard<std::mutex> lk(tim::g_history_mtx);
            tim::g_history = tim::Json::array();
        }

        tim::switch_project_history("/proj/a");
        {
            std::lock_guard<std::mutex> lk(tim::g_history_mtx);
            tim::g_history.push_back(tim::make_user_message("A question", "[]"));
        }
        tim::save_history();

        tim::switch_project_history("/proj/b");
        check(tim::g_history.size() == 0,
              "switching to a new project starts an empty history");
        {
            std::lock_guard<std::mutex> lk(tim::g_history_mtx);
            tim::g_history.push_back(tim::make_user_message("B question", "[]"));
        }
        tim::save_history();

        tim::switch_project_history("/proj/a");
        check(tim::g_history.size() == 1 &&
                  tim::g_history.at(0).get("content").as_string() ==
                      "A question",
              "switching back restores the project history");

        const tim::Json list = tim::project_list();
        check(list.get("active").as_string() == "/proj/a",
              "project list marks the active project");
        check(list.get("projects").size() == 2,
              "project list keeps both projects for later selection");

        check(!tim::remove_project("/proj/a"),
              "cannot forget the active project");
        check(tim::remove_project("/proj/b"), "forget removes a project");
        check(tim::project_list().get("projects").size() == 1,
              "forgotten project leaves the list");

        tim::data_dir = ".";
        {
            std::lock_guard<std::mutex> lk(tim::g_history_mtx);
            tim::g_history = tim::Json::array();
        }
    }

    // user cleanup: all saved sessions (logs, states, archive, RAG scopes)
    {
        const std::string data = root + "/data_clear";
        tim::data_dir = data;
        fs::create_directories(data + "/tim_coder/sessions");
        fs::create_directories(data + "/tim_coder/archive/session_x");
        std::ofstream(data + "/tim_coder/sessions/session_a.log") << "x";
        std::ofstream(data + "/tim_coder/sessions/session_b.log") << "y";
        std::ofstream(data + "/tim_coder/session_state.json") << "[]";
        std::ofstream(data + "/tim_coder/session_state.session_a.json") << "[]";
        std::ofstream(data + "/tim_coder/archive/session_x/part_0.txt") << "z";

        // Проект в реестре должен пережить очистку (выбрать его снова можно).
        tim::switch_project_history("/proj/keep");

        int cleared_scopes = 0;
        std::vector<std::string> scopes;
        tim::rag_scope_clear = [&](const std::string& s) {
            ++cleared_scopes;
            scopes.push_back(s);
            return 1;
        };
        const int removed = tim::clear_saved_sessions();
        check(removed >= 5, "clear_saved_sessions removes stored entries");
        check(!fs::exists(data + "/tim_coder/sessions/session_a.log") &&
                  !fs::exists(data + "/tim_coder/sessions/session_b.log"),
              "clear removes session logs");
        check(!fs::exists(data + "/tim_coder/session_state.session_a.json"),
              "clear removes saved session states");
        check(!fs::exists(data + "/tim_coder/archive"),
              "clear removes the context archive");
        check(cleared_scopes == 1 && scopes.at(0) == tim::kArchiveScope,
              "clear resets the archive scope but keeps long-term memory");

        cleared_scopes = 0;
        const int removed2 = tim::clear_saved_sessions(true);
        (void)removed2;
        check(cleared_scopes == 2,
              "clear can also reset memory when explicitly requested");

        const tim::Json kept = tim::project_list();
        check(kept.get("projects").size() == 1,
              "clear keeps the project list");
        check(kept.get("projects").at(0).get("messages").as_int(-1) == 0,
              "clear resets project message counts");

        tim::rag_scope_clear = nullptr;
        tim::data_dir = ".";
    }

    // textual tool-call parsing (models that don't use native tool_calls)
    {
        const std::string xml = R"(text <tool_call>
<function=grep>
<parameter=include>
*.py
</parameter>
<parameter=path>
/home/alex/projects/anna/anna
</parameter>
<parameter=pattern>
doc_
</parameter>
</function>
</tool_call> tail)";
        auto calls = tim::parse_textual_tool_calls(xml);
        check(calls.size() == 1, "xml textual: one call");
        check(!calls.empty() && calls[0].name == "grep", "xml textual: name grep");
        if (!calls.empty()) {
            tim::Json a;
            std::string e;
            bool okj = tim::Json::parse(calls[0].arguments, a, &e);
            check(okj, "xml textual: args parse");
            check(tim::json_string(a, "include") == "*.py", "xml textual: include value");
            check(tim::json_string(a, "pattern") == "doc_", "xml textual: pattern value");
            check(tim::json_string(a, "path") == "/home/alex/projects/anna/anna",
                  "xml textual: path value");
        }
        std::string stripped = tim::strip_tool_call_blocks(xml);
        check(stripped == "text  tail", "strip leaves surrounding text");
    }
    {
        const std::string js = R"(<tool_call>{"name":"read","arguments":{"path":"a.txt","limit":5}}</tool_call>)";
        auto calls = tim::parse_textual_tool_calls(js);
        check(calls.size() == 1, "json textual: one call");
        check(!calls.empty() && calls[0].name == "read", "json textual: name read");
        if (!calls.empty()) {
            tim::Json a;
            std::string e;
            check(tim::Json::parse(calls[0].arguments, a, &e), "json textual args parse");
            check(tim::json_string(a, "path") == "a.txt", "json textual: path");
            check(tim::json_int(a, "limit") == 5, "json textual: limit number");
        }
    }
    {
        const std::string bare = R"(<function=bash><parameter=command>echo hi</parameter></function>)";
        auto calls = tim::parse_textual_tool_calls(bare);
        check(calls.size() == 1, "bare function: one call");
        check(!calls.empty() && calls[0].name == "bash", "bare function: name bash");
    }
    {
        auto calls = tim::parse_textual_tool_calls("just a normal answer");
        check(calls.empty(), "no tool calls in plain text");
    }
    // dump() обязан выдавать валидный UTF-8: вывод инструментов может
    // содержать бинарные/обрезанные байты, иначе хост отвергает запрос.
    {
        const std::string bad =
            std::string("ok\xff\xfe") + "\xE2\x82" + "tail";
        tim::Json o = tim::Json::object();
        o.set("s", tim::Json(bad));
        const std::string dumped = o.dump();
        check(dumped.find("\\ufffd") != std::string::npos,
              "json dump replaces invalid utf8");
        check(dumped.find('\xff') == std::string::npos &&
                  dumped.find('\xfe') == std::string::npos,
              "json dump has no raw invalid bytes");
        tim::Json back;
        std::string err;
        check(tim::Json::parse(dumped, back, &err),
              "json dump round-trips");

        tim::Json ok = tim::Json::object();
        ok.set("s", tim::Json(std::string("привет")));
        check(ok.dump().find("привет") != std::string::npos,
              "json dump keeps valid utf8");
    }

    // truncation continuation: длина ответа не должна обрывать итог
    {
        check(tim::finish_reason_truncated("length"),
              "length finish is truncated");
        check(tim::finish_reason_truncated("max_tokens"),
              "max_tokens finish is truncated");
        check(!tim::finish_reason_truncated("stop"),
              "stop finish is complete");
        check(tim::merge_continuation("abc", "def") == "abcdef",
              "continuation appends without overlap");
        check(tim::merge_continuation("abcdef", "defghi") == "abcdefghi",
              "continuation merges the repeated tail");
        check(tim::merge_continuation("", "x") == "x",
              "continuation handles empty base");
        check(tim::merge_continuation("abc", "") == "abc",
              "continuation handles empty add");
        check(tim::is_retryable_llm_error("http 429 rate limit"),
              "429 is retryable");
        check(tim::is_retryable_llm_error("timeout"),
              "timeout is retryable");
        check(tim::is_retryable_llm_error("empty stream response"),
              "empty stream is retryable");
        check(!tim::is_retryable_llm_error("http 401 unauthorized"),
              "401 is not retryable");
        check(!tim::is_retryable_llm_error("no provider"),
              "no provider is not retryable");
        check(!tim::is_retryable_llm_error(""),
              "empty error is not retryable");

        const std::string pad(200, 'a');
        check(tim::looks_incomplete_answer(pad + " (незакрытая скобка"),
              "unbalanced prose bracket looks incomplete");
        check(!tim::looks_incomplete_answer(pad + " (закрытая)"),
              "balanced prose is complete");
        check(tim::looks_incomplete_answer(pad + " ```cpp\nint x;"),
              "unclosed code fence looks incomplete");
        check(!tim::looks_incomplete_answer(pad + " ```\ncode(\n```"),
              "brackets inside code do not flag the answer");
        check(!tim::looks_incomplete_answer("коротко ("),
              "short text is not flagged");
    }

    // мультимодальность: вложения уходят в запрос, но не в сохраняемую историю
    {
        const std::string att =
            R"([{"type":"image_url","image_url":{"url":"data:image/png;base64,AAAA"}}])";
        tim::Json msg = tim::make_user_message("смотри", att);
        check(msg.get("content").is_array(),
              "attachments make a content array");
        check(msg.get("content").size() == 2, "text + one image part");
        tim::Json h = tim::Json::array();
        h.push_back(msg);
        tim::Json saved = tim::strip_message_attachments(h);
        check(saved.at(0).get("content").is_string(),
              "history keeps only text");
        check(saved.at(0).get("content").as_string().find("смотри") !=
                  std::string::npos,
              "history keeps the text");
        check(saved.at(0).get("content").as_string().find("base64") ==
                  std::string::npos,
              "history drops the image payload");
        tim::Json plain = tim::make_user_message("hi", "[]");
        check(plain.get("content").is_string(),
              "no attachments -> plain string");
        tim::Json broken = tim::make_user_message("hi", "not json");
        check(broken.get("content").is_string(),
              "bad attachments -> plain string");
    }

    // escalation: when to retry and how the role reaches request_json
    {        using tim::decide_escalation;
        using tim::with_model_role;

        const auto failed =
            decide_escalation(false, false, "429", "session", "strong");
        check(failed.retry, "escalates a failed step");
        check(failed.role == "strong", "escalation carries the role");
        check(!decide_escalation(true, false, "", "session", "strong").retry,
              "no escalation after success");
        check(!decide_escalation(false, true, "429", "session", "strong").retry,
              "no escalation after user cancel");
        check(!decide_escalation(false, false, "cancelled", "session", "strong").retry,
              "no escalation on cancelled");
        check(!decide_escalation(false, false, "429", "strong", "strong").retry,
              "no escalation to the same role");
        check(!decide_escalation(false, false, "429", "session", "").retry,
              "no escalation without a role");

        const std::string injected =
            with_model_role(R"({"temperature":0.2})", "fast");
        check(injected.find("\"model\":\"fast\"") != std::string::npos,
              "model role injected into request_json");
        check(with_model_role("{}", "") == "{}",
              "empty role leaves request_json alone");
        check(with_model_role("not json", "fast") == "not json",
              "broken request_json is returned as is");
    }

    // history content: only string/array/null survive to the host
    {
        using tim::Json;
        using tim::sanitize_history_content;

        Json history = Json::array();
        Json tool = Json::object();
        tool.set("role", Json(std::string("tool")));
        tool.set("content", Json(true));
        history.push_back(tool);
        Json user = Json::object();
        user.set("role", Json(std::string("user")));
        user.set("content", Json(std::string("hi")));
        history.push_back(user);

        const Json fixed = sanitize_history_content(history);
        check(fixed.at(0).get("content").is_string(),
              "non-string history content becomes text");
        check(fixed.at(0).get("content").as_string_or("") == "true",
              "original value is preserved as text");
        check(fixed.at(1).get("content").as_string_or("") == "hi",
              "string history content is untouched");
    }

    // switch_mode без хоста (без g_api) сообщает об ограничении.
    {
        const tim::ToolResult sw = tim::execute_tool(
            "switch_mode", parse_args(R"({"mode":"tim_helper","reason":"test"})"), root);
        check(sw.is_error &&
                  sw.text.find("not available") != std::string::npos,
              "switch_mode without host reports unsupported");
    }

    fs::remove_all(root, ec);
    std::cout << (g_failed == 0 ? "PASS" : "FAIL") << ": " << (g_total - g_failed)
              << "/" << g_total << " checks passed\n";
    return g_failed == 0 ? 0 : 1;
}
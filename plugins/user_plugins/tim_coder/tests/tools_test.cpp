// tools_test.cpp — офлайн-тесты инструментов tim_coder (без сети).
//
// Проверяет write/read/edit/list/glob/grep/bash и обработку ошибок на
// временном каталоге. Запуск: ./build/tests/tim_coder_tests
#include "compaction.h"
#include "escalation.h"
#include "json.h"
#include "tools.h"
#include "toolcall_text.h"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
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
        pushed.clear();
        last_request.clear();

        LlamaHostApi api{};
        api.size = sizeof(LlamaHostApi);
        api.free_string = [](LlamaPluginHost*, char* s) { std::free(s); };
        api.image_generate_start = [](LlamaPluginHost*, const char* request) -> void* {
            last_request = request ? request : "";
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
    // tool specs / tools json
    {
        check(tim::tool_specs().size() == 16, "sixteen tools");
        std::string tj = tim::build_tools_json();
        check(tj.find("\"function\"") != std::string::npos, "tools json has function");
        check(tj.find("\"bash\"") != std::string::npos, "tools json has bash");
        check(tj.find("\"archive_search\"") != std::string::npos,
              "tools json has archive_search");
        check(tj.find("\"generate_image\"") != std::string::npos,
              "tools json has generate_image");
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

        // До фикса resume зависал на повторном захвате g_history_mtx.
        const tim::ToolResult rr =
            tim::resume_session("session_20261209_165423_0.log");
        check(!rr.is_error, "resume_session ok");
        check(resumed_name == "session_20261209_165423_0.log",
              "resume switches the active session");
        check(resumed_root == "/home/alex/sites/amedia",
              "resume switches the project root");
        check(tim::g_history.size() >= 3, "resume loads history into memory");
        check(fs::exists(data + "/tim_coder/session_state.json"),
              "resume persists session state");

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

    // escalation: when to retry and how the role reaches request_json
    {
        using tim::decide_escalation;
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

    fs::remove_all(root, ec);
    std::cout << (g_failed == 0 ? "PASS" : "FAIL") << ": " << (g_total - g_failed)
              << "/" << g_total << " checks passed\n";
    return g_failed == 0 ? 0 : 1;
}
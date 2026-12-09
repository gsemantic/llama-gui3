// tools_test.cpp — офлайн-тесты инструментов tim_coder (без сети).
//
// Проверяет write/read/edit/list/glob/grep/bash и обработку ошибок на
// временном каталоге. Запуск: ./build/tests/tim_coder_tests
#include "json.h"
#include "tools.h"
#include "toolcall_text.h"

#include <cstdio>
#include <cstdlib>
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
    // tool specs / tools json
    {
        check(tim::tool_specs().size() == 14, "fourteen tools");
        std::string tj = tim::build_tools_json();
        check(tj.find("\"function\"") != std::string::npos, "tools json has function");
        check(tj.find("\"bash\"") != std::string::npos, "tools json has bash");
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

    fs::remove_all(root, ec);
    std::cout << (g_failed == 0 ? "PASS" : "FAIL") << ": " << (g_total - g_failed)
              << "/" << g_total << " checks passed\n";
    return g_failed == 0 ? 0 : 1;
}
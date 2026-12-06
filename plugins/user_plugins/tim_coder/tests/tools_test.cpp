// tools_test.cpp — офлайн-тесты инструментов tim_coder (без сети).
//
// Проверяет write/read/edit/list/glob/grep/bash и обработку ошибок на
// временном каталоге. Запуск: ./build/tests/tim_coder_tests
#include "json.h"
#include "tools.h"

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
    // unknown tool
    {
        tim::ToolResult r = tim::execute_tool("nope", parse_args(R"({})"), root);
        check(r.is_error, "unknown tool errors");
    }
    // tool specs / tools json
    {
        check(tim::tool_specs().size() == 7, "seven tools");
        std::string tj = tim::build_tools_json();
        check(tj.find("\"function\"") != std::string::npos, "tools json has function");
        check(tj.find("\"bash\"") != std::string::npos, "tools json has bash");
    }

    fs::remove_all(root, ec);
    std::cout << (g_failed == 0 ? "PASS" : "FAIL") << ": " << (g_total - g_failed)
              << "/" << g_total << " checks passed\n";
    return g_failed == 0 ? 0 : 1;
}
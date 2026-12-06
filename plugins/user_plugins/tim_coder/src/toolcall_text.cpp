// toolcall_text.cpp — реализация разбора текстовых вызовов инструментов.
#include "toolcall_text.h"

#include "json.h"

namespace tim {

namespace {

std::string trim_ws(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// <function=NAME> <parameter=KEY>VALUE</parameter> ... </function>
bool parse_xml_function_block(const std::string& block, ToolCall& call) {
    const std::string fn_tag = "<function=";
    size_t fb = block.find(fn_tag);
    if (fb == std::string::npos) return false;
    size_t ne = block.find('>', fb);
    if (ne == std::string::npos) return false;
    call.name = trim_ws(block.substr(fb + fn_tag.size(), ne - fb - fn_tag.size()));
    if (call.name.empty()) return false;

    Json args = Json::object();
    const std::string p_tag = "<parameter=";
    const std::string p_end = "</parameter>";
    size_t p = ne + 1;
    for (;;) {
        size_t pb = block.find(p_tag, p);
        if (pb == std::string::npos) break;
        size_t pne = block.find('>', pb);
        if (pne == std::string::npos) break;
        std::string key = trim_ws(block.substr(pb + p_tag.size(), pne - pb - p_tag.size()));
        size_t vstart = pne + 1;
        size_t pe = block.find(p_end, vstart);
        if (pe == std::string::npos) break;
        std::string val = trim_ws(block.substr(vstart, pe - vstart));
        // JSON-скаляр, если им является (число/bool/объект/массив), иначе строка.
        Json v;
        std::string jerr;
        bool as_json = false;
        if (!val.empty() &&
            (val[0] == '{' || val[0] == '[' || val == "true" ||
             val == "false" || val[0] == '-' ||
             (val[0] >= '0' && val[0] <= '9'))) {
            as_json = Json::parse(val, v, &jerr);
        }
        args.set(key, as_json ? v : Json(val));
        p = pe + p_end.size();
    }
    call.arguments = args.dump();
    return true;
}

// {"name":..,"arguments":{..}} (внутри <tool_call>).
bool parse_json_tool_block(const std::string& block, ToolCall& call) {
    Json j;
    std::string jerr;
    if (!Json::parse(trim_ws(block), j, &jerr) || !j.is_object()) return false;
    std::string name = json_string(j, "name");
    if (name.empty()) name = json_string(j, "tool");
    if (name.empty()) return false;
    Json args = j.get("arguments");
    if (!args.is_object() && j.get("parameters").is_object()) args = j.get("parameters");
    if (args.is_string()) {
        Json tmp;
        std::string e2;
        if (Json::parse(args.as_string(), tmp, &e2) && tmp.is_object()) args = tmp;
    }
    if (!args.is_object()) args = Json::object();
    call.name = name;
    call.arguments = args.dump();
    return true;
}

} // namespace

std::vector<ToolCall> parse_textual_tool_calls(const std::string& text) {
    std::vector<ToolCall> out;
    const std::string open = "<tool_call";
    const std::string close = "</tool_call>";
    size_t pos = 0;
    for (;;) {
        size_t b = text.find(open, pos);
        if (b == std::string::npos) break;
        size_t gt = text.find('>', b);
        if (gt == std::string::npos) break;
        size_t e = text.find(close, gt + 1);
        std::string block = (e == std::string::npos)
                                ? text.substr(gt + 1)
                                : text.substr(gt + 1, e - gt - 1);
        pos = (e == std::string::npos) ? text.size() : e + close.size();
        ToolCall call;
        if (parse_xml_function_block(block, call) || parse_json_tool_block(block, call))
            out.push_back(call);
    }
    if (out.empty()) {
        size_t fb = text.find("<function=");
        if (fb != std::string::npos) {
            size_t fe = text.find("</function>", fb);
            std::string block = (fe == std::string::npos)
                                    ? text.substr(fb)
                                    : text.substr(fb, fe - fb);
            ToolCall call;
            if (parse_xml_function_block(block, call)) out.push_back(call);
        }
    }
    return out;
}

std::string strip_tool_call_blocks(const std::string& text) {
    std::string out;
    size_t pos = 0;
    const std::string open = "<tool_call";
    const std::string close = "</tool_call>";
    for (;;) {
        size_t b = text.find(open, pos);
        if (b == std::string::npos) { out += text.substr(pos); break; }
        out += text.substr(pos, b - pos);
        size_t e = text.find(close, b);
        if (e == std::string::npos) break;
        pos = e + close.size();
    }
    return trim_ws(out);
}

} // namespace tim

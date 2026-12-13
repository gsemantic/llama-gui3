#pragma once

#include <string>

namespace news_rewriter {

// Ответ предметного инструмента агента.
struct NewsToolReply {
    bool handled = false;   // имя принадлежит news_rewriter
    bool is_error = false;
    std::string text;
};

// Выполнить инструмент по имени и сырым JSON-аргументам.
// handled=false — имя не из этого набора (agent_core обработает базовыми).
NewsToolReply execute_news_tool(const std::string& name,
                                const std::string& args_json);

// Спецификации инструментов (JSON-массив объектов
// {"name","description","parameters"}), добавляемые к набору agent_core.
std::string news_tools_specs_json();

} // namespace news_rewriter

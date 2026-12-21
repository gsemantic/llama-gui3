// toolcall_text.h — разбор ТЕКСТОВЫХ вызовов инструментов.
//
// Некоторые модели/провайдеры вместо нативного поля tool_calls пишут вызов
// прямо в текст ответа. Поддерживаем ходовые форматы:
//   <tool_call><function=grep><parameter=path>/x</parameter></function></tool_call>
//   <tool_call>{"name":"grep","arguments":{"path":"/x"}}</tool_call>
//   <function=read><parameter=path>a.txt</parameter></function>  (без обёртки)
#pragma once

#include "agent_ns.h"

#include "llm.h"

#include <string>
#include <vector>

namespace AGENT_NS {

// Извлечь вызовы из текста (пусто, если их нет).
std::vector<ToolCall> parse_textual_tool_calls(const std::string& text);

// Убрать блоки <tool_call>…</tool_call> из текста (чтобы не показывать
// разметку пользователю). Прочий текст сохраняется.
std::string strip_tool_call_blocks(const std::string& text);

} // namespace AGENT_NS

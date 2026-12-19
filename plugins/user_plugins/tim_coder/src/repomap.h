// repomap.h — карта репозитория для tim_coder.
//
// Обзор проекта без сети и без вызовов LLM: обход файлов, символы через
// llm_ast_symbols хоста (tree-sitter) или эвристический текстовый скан,
// ранжирование файлов и компактный вывод в бюджет символов.
//
// Кэш: <data_dir>/tim_coder/repomap/<hash>.json. Файл переразбирается
// только если изменились mtime/size, поэтому повторный вызов почти
// бесплатен и по CPU, и по контексту (вывод ограничен max_chars).
#pragma once

#include "tools.h"

namespace tim {

// Вес файла при ранжировании карты: прикладной код 1.0, скрипты/тесты/
// примеры ниже, чтобы не вытеснять приложение из бюджета.
double repo_path_rank_weight(const std::string& rel);

// Инструмент repo_map.
// Аргументы: path?, query?, max_chars?, max_files?, refresh?
ToolResult tool_repo_map(const Json& args, const std::string& root);

} // namespace tim

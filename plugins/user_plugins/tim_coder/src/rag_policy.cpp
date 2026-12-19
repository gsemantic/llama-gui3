// rag_policy.cpp — чистая логика политики RAG (без хоста и без сети).
#include "rag_policy.h"

#include <algorithm>
#include <cctype>

namespace tim {
namespace {

std::string lower_trim(std::string s) {
    const size_t b = s.find_first_not_of(" \t\r\n");
    const size_t e = s.find_last_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    s = s.substr(b, e - b + 1);
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

} // namespace

std::string normalize_rag_policy(const std::string& requested) {
    const std::string r = lower_trim(requested);
    if (r == "free" || r == "paid" || r == "off") return r;
    return "auto";
}

std::string resolve_rag_policy(const std::string& requested,
                               int embedding_local) {
    const std::string n = normalize_rag_policy(requested);
    if (n != "auto") return n;
    if (embedding_local > 0) return "free";
    // Внешний провайдер И неизвестность: консервативно, чтобы ошибочная
    // индексация не стоила денег.
    return "paid";
}

std::string rag_policy_hint(const std::string& policy) {
    if (policy == "off")
        return "- RAG отключён политикой: не зови rag_index/rag_query, если "
               "пользователь явно не попросил.";
    if (policy == "free")
        return "- Эмбеддинги локальные (бесплатные): для смыслового поиска "
               "можешь ОДИН раз проиндексировать проект rag_index (не на "
               "каждом шаге), дальше искать rag_query; для структуры сначала "
               "repo_map.";
    return "- Эмбеддинги внешние (могут стоить денег): сначала "
           "repo_map/grep/read; rag_index только по явной просьбе или когда "
           "без смыслового поиска не обойтись, с малым max_files.";
}

} // namespace tim

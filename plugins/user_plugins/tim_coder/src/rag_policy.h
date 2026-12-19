// rag_policy.h — насколько активно агенту можно пользоваться RAG.
//
// Локальные эмбеддинги бесплатны (CPU/время, но не деньги), внешний
// провайдер может стоить денег. Политика решает, что писать агенту в
// системный промпт, и не трогает сам RAG-индекс.
#pragma once

#include <string>

namespace tim {

// requested: auto|free|paid|off (пусто/неизвестно = auto).
std::string normalize_rag_policy(const std::string& requested);

// embedding_local: 1 = хост подтвердил локальные/бесплатные эмбеддинги,
// 0 = внешний провайдер, -1 = неизвестно (трактуем консервативно).
std::string resolve_rag_policy(const std::string& requested,
                               int embedding_local);

// Одна строка-подсказка для системного промпта.
std::string rag_policy_hint(const std::string& policy);

} // namespace tim

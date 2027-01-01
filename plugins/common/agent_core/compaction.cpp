// compaction.cpp — сжатие истории агента (общее ядро) с архивом в RAG.
#include "compaction.h"

#include "tools.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace fs = std::filesystem;

namespace AGENT_NS {

const char* kArchiveScope = AGENT_ARCHIVE_SCOPE;

namespace {

std::string safe_component(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        out.push_back(ok ? c : '_');
    }
    if (out.empty()) out = "default";
    return out;
}

std::string now_iso() {
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    localtime_r(&t, &tm);
    std::ostringstream os;
    os << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    return os.str();
}

std::string role_of(const Json& m) {
    return m.get("role").as_string_or("");
}

std::string content_of(const Json& m) {
    return m.get("content").as_string_or("");
}

// Обрезка по символам с сохранением валидного UTF-8. Для сводки этого
// достаточно; полный текст всё равно лежит в архиве.
std::string cut(const std::string& s, size_t limit) {
    if (s.size() <= limit) return s;
    size_t end = limit;
    // Не разрываем многобайтовую последовательность.
    while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80) --end;
    return s.substr(0, end) + "…";
}

std::string one_line(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool last_space = false;
    for (char c : s) {
        char v = (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
        if (v == ' ') {
            if (last_space) continue;
            last_space = true;
        } else {
            last_space = false;
        }
        out.push_back(v);
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string tool_call_text(const Json& call) {
    const std::string name =
        call.get("function").get("name").as_string_or(
            call.get("name").as_string_or("tool"));
    const std::string args =
        call.get("function").get("arguments").as_string_or(
            call.get("arguments").as_string_or(""));
    return name + "(" + cut(one_line(args), 240) + ")";
}

// Полный (для архива) транскрипт головы истории.
std::string serialize_full(const Json& messages) {
    std::ostringstream os;
    for (size_t i = 0; i < messages.size(); ++i) {
        const Json& m = messages.at(i);
        const std::string role = role_of(m);
        if (role.empty()) continue;
        os << "## " << role;
        if (role == "tool") {
            const std::string id = m.get("tool_call_id").as_string_or("");
            if (!id.empty()) os << " (" << id << ")";
        }
        os << "\n";
        const std::string content = content_of(m);
        if (!content.empty()) os << content << "\n";
        const Json& calls = m.get("tool_calls");
        if (calls.is_array()) {
            for (size_t k = 0; k < calls.size(); ++k) {
                os << "tool_call: " << tool_call_text(calls.at(k)) << "\n";
            }
        }
        os << "\n";
    }
    return os.str();
}

// Рабочее состояние, которое нельзя терять при сжатии: какие файлы
// трогали, какие команды запускали и чем они кончались. Сводка-транскрипт
// этого не передаёт, и агент после сжатия начинает заново «восстанавливать»
// проект (в худшем случае — через git).
std::string make_working_state(const Json& head) {
    std::vector<std::string> files;
    std::vector<std::string> commands;
    std::vector<std::string> errors;
    auto add_unique = [](std::vector<std::string>& v, const std::string& s,
                         size_t limit) {
        if (s.empty()) return;
        for (const auto& x : v)
            if (x == s) return;
        v.push_back(s);
        if (v.size() > limit) v.erase(v.begin());
    };
    auto arg = [](const std::string& args, const char* key) -> std::string {
        Json a;
        std::string err;
        if (!Json::parse(args, a, &err) || !a.is_object()) return "";
        return a.get(key).as_string_or("");
    };

    for (size_t i = 0; i < head.size(); ++i) {
        const Json& m = head.at(i);
        const std::string role = role_of(m);
        if (role == "assistant") {
            const Json& calls = m.get("tool_calls");
            if (!calls.is_array()) continue;
            for (size_t k = 0; k < calls.size(); ++k) {
                const Json& call = calls.at(k);
                const std::string name =
                    call.get("function").get("name").as_string_or(
                        call.get("name").as_string_or(""));
                const std::string args =
                    call.get("function").get("arguments").as_string_or(
                        call.get("arguments").as_string_or(""));
                if (name == "edit" || name == "write") {
                    std::string p = arg(args, "path");
                    if (p.empty()) p = arg(args, "file_path");
                    add_unique(files, cut(one_line(p), 160), 12);
                } else if (name == "bash") {
                    std::string cmd = arg(args, "command");
                    if (cmd.empty()) cmd = arg(args, "cmd");
                    add_unique(commands, cut(one_line(cmd), 200), 6);
                }
            }
        } else if (role == "tool") {
            const std::string c = content_of(m);
            if (c.rfind("error:", 0) == 0 ||
                c.find("[exit code") != std::string::npos) {
                add_unique(errors, cut(one_line(c), 240), 3);
            }
        }
    }

    if (files.empty() && commands.empty() && errors.empty()) return "";
    std::ostringstream os;
    os << "Working state (extracted from the compacted part; may be stale):\n";
    if (!files.empty()) {
        os << "- Files touched by edit/write: ";
        for (size_t i = 0; i < files.size(); ++i) {
            if (i) os << ", ";
            os << files[i];
        }
        os << "\n";
    }
    if (!commands.empty()) {
        os << "- Recent commands:\n";
        for (const auto& c : commands) os << "  - " << c << "\n";
    }
    if (!errors.empty()) {
        os << "- Recent errors:\n";
        for (const auto& e : errors) os << "  - " << e << "\n";
    }
    return os.str();
}

// Короткая детерминированная сводка. Не заменяет LLM, но переживает
// отсутствие сети и не тратит токены. Подробности — в архиве.
std::string make_summary(const Json& head, const std::string& prior,
                         const std::string& locator, bool indexed,
                         int* archived_messages) {
    std::ostringstream os;
    if (archived_messages) *archived_messages = static_cast<int>(head.size());
    os << "Previous part of the conversation was compacted to save context.";
    if (!locator.empty()) {
        os << "\nArchive id: " << locator;
        if (indexed) {
            os << "\nThe full transcript is searchable with archive_search.";
        } else {
            os << "\nRAG archive search is unavailable; the summary below is "
                  "the only remaining copy.";
        }
    }
    if (!prior.empty()) {
        os << "\n\nSummary from the previous compaction:\n" << cut(prior, 2000);
    }

    const std::string state = make_working_state(head);
    if (!state.empty()) os << "\n\n" << state;

    os << "\n\nConversation summary:\n";
    int users = 0, assistants = 0, tools = 0;
    size_t approx_chars = 0;
    for (size_t i = 0; i < head.size(); ++i) {
        const Json& m = head.at(i);
        const std::string role = role_of(m);
        const std::string content = content_of(m);
        if (role == "user") {
            ++users;
            os << "- User: " << cut(one_line(content), 600) << "\n";
        } else if (role == "assistant") {
            ++assistants;
            if (!content.empty())
                os << "- Assistant: " << cut(one_line(content), 600) << "\n";
            const Json& calls = m.get("tool_calls");
            if (calls.is_array()) {
                for (size_t k = 0; k < calls.size(); ++k) {
                    os << "- Tool call: " << tool_call_text(calls.at(k)) << "\n";
                }
            }
        } else if (role == "tool") {
            ++tools;
            os << "- Tool result: " << cut(one_line(content), 320) << "\n";
        } else if (role == "system") {
            // Прошлую сводку уже добавили выше; иначе системные сообщения
            // обычно несут инструкции, которые не надо терять.
            if (content.rfind("Previous part of the conversation was compacted",
                              0) != 0) {
                os << "- System: " << cut(one_line(content), 400) << "\n";
            }
        }
        approx_chars += content.size() + 64;
        if (approx_chars > 12000) {
            os << "- … (summary truncated; full text is in the archive)\n";
            break;
        }
    }
    os << "\nCounts: user=" << users << ", assistant=" << assistants
       << ", tool=" << tools << ".\n";
    os << "If you need details that are not in this summary, call "
          "archive_search with a query or the archive id above.\n";
    return os.str();
}

std::string previous_summary(const Json& head) {
    std::string out;
    for (size_t i = 0; i < head.size(); ++i) {
        const Json& m = head.at(i);
        if (role_of(m) != "system") continue;
        const std::string c = content_of(m);
        if (c.rfind("Previous part of the conversation was compacted", 0) == 0) {
            out = c;
        }
    }
    return out;
}

long long usable_budget(const CompactConfig& cfg, long long* trigger,
                        long long* tail_budget) {
    long long reserve = 0;
    if (cfg.context_tokens > 0) {
        if (cfg.max_output_tokens > 0)
            reserve = std::min(cfg.max_output_tokens, cfg.context_tokens / 3);
        else
            reserve = std::min<long long>(4096, cfg.context_tokens / 4);
    }
    long long usable = cfg.context_tokens > 0 ? cfg.context_tokens - reserve : 0;
    if (usable <= 0) usable = cfg.context_tokens > 0 ? cfg.context_tokens / 2 : 0;

    // Порог срабатывания: пользователь может настроить агрессивность
    // сжатия. Раньше нижняя граница жёстко фиксировалась на 0.5 — из-за
    // этого при неизвестном окне (fallback) порог вообще не учитывался, а
    // при известном окне нельзя было выбрать более раннее сжатие. Теперь
    // допускаем 0.1…0.99: нижняя граница — защита от вырожденных значений,
    // а не от осознанной настройки.
    const double th = std::max(0.1, std::min(0.99, cfg.threshold));
    if (usable > 0) {
        if (trigger) *trigger = static_cast<long long>(usable * th);
        if (tail_budget) *tail_budget = std::max<long long>(2000, usable / 4);
    } else {
        // Запасной путь (окно неизвестно): тот же порог применяется к
        // запасному триггеру, иначе ползунок Threshold не влиял бы на
        // поведение при неизвестном окне — именно это приводило к
        // сжатию на каждом шаге независимо от настроек.
        const long long base_trigger =
            static_cast<long long>(cfg.fallback_trigger_chars / 3.5);
        if (trigger) *trigger = static_cast<long long>(base_trigger * th);
        if (tail_budget) {
            *tail_budget = static_cast<long long>(
                cfg.fallback_keep_chars / 3.5);
        }
    }
    return usable;
}

long long history_tokens(const Json& messages, const std::string& system_prompt,
                         const CompactConfig& cfg) {
    long long t = estimate_tokens(system_prompt) + estimate_tokens(messages);
    t += static_cast<long long>(messages.size()) * 4;
    // Служебная часть запроса (JSON инструментов) тоже занимает окно.
    t += std::max<long long>(0, cfg.overhead_tokens);
    return t;
}

void collect_turn_starts(const Json& messages, std::vector<size_t>* starts) {
    for (size_t i = 0; i < messages.size(); ++i) {
        if (role_of(messages.at(i)) == "user") starts->push_back(i);
    }
    // История без user-реплик (например, после ручной правки файла):
    // считаем началом всё, чтобы не потерять единственную реплику.
    if (starts->empty() && messages.size() > 0) starts->push_back(0);
}

} // namespace

long long estimate_tokens(const std::string& text) {
    if (text.empty()) return 0;
    long long ascii = 0;
    long long non_ascii = 0;
    for (unsigned char c : text) {
        if (c < 128) {
            ++ascii;
        } else if (c >= 0xC0) {
            ++non_ascii;
        }
    }
    long long tokens = (ascii / 4) + (non_ascii / 2);
    return std::max<long long>(1, tokens);
}

long long estimate_tokens(const Json& value) {
    return estimate_tokens(value.dump());
}

bool needs_compaction(const Json& messages, const std::string& system_prompt,
                      const CompactConfig& cfg) {
    if (!cfg.enabled) return false;
    long long trigger = 0;
    usable_budget(cfg, &trigger, nullptr);
    if (trigger <= 0) return false;
    return history_tokens(messages, system_prompt, cfg) >= trigger;
}

std::string archive_root() {
    return (fs::path(data_dir) / AGENT_ARCHIVE_DIR).string();
}

std::string archive_session_dir(const std::string& sid_in) {
    const std::string sid = sid_in.empty() ? "default" : sid_in;
    return (fs::path(archive_root()) / safe_component(sid)).string();
}

std::string archive_session_rel(const std::string& sid_in) {
    const std::string sid = sid_in.empty() ? "default" : sid_in;
    return (fs::path(AGENT_ARCHIVE_DIR) / safe_component(sid)).string();
}

std::string archive_text(const std::string& text, const std::string& kind,
                         const std::string& tag, bool* archive_indexed) {
    if (archive_indexed) *archive_indexed = false;

    const std::string sid = session_id.empty() ? "default" : session_id;
    // Детерминированный ключ по содержимому: одинаковый текст не создаёт
    // новый файл и не дублирует чанки в RAG-индексе (R1.6 хоста работает
    // по пути). Это и есть дедуп архива (A1.2).
    std::ostringstream hss;
    hss << std::hex << std::hash<std::string>{}(text);
    const std::string hashhex = hss.str();

    const std::string archive_id = safe_component(sid) + ":" + hashhex;

    fs::path dir = archive_session_dir(sid);
    std::error_code ec;
    fs::create_directories(dir, ec);

    fs::path path = dir / (safe_component(kind) + "_" + hashhex + ".txt");
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (f) {
        f << "# agent archive\n";
        f << "archive_id: " << archive_id << "\n";
        f << "session: " << sid << "\n";
        f << "kind: " << kind << "\n";
        if (!tag.empty()) f << "tag: " << tag << "\n";
        f << "created: " << now_iso() << "\n";
        f << "---\n";
        f << text;
        if (!text.empty() && text.back() != '\n') f << "\n";
    }

    if (!f || f.fail()) return "";

    if (archive_indexed && rag_index_document_ex && f) {
        std::error_code abs_ec;
        std::string abs = fs::absolute(path, abs_ec).string();
        if (!abs.empty() && !abs_ec) {
            const std::string resp = rag_index_document_ex(kArchiveScope, abs, "");
            Json j;
            std::string perr;
            if (Json::parse(resp, j, &perr) && j.get("ok").as_bool(false)) {
                *archive_indexed = true;
            }
        }
    }
    return archive_id;
}

CompactStats compact_messages(Json& messages, const std::string& system_prompt,
                              const CompactConfig& cfg) {
    CompactStats stats;
    if (!cfg.enabled || !messages.is_array() || messages.size() == 0) {
        return stats;
    }

    long long trigger = 0;
    long long tail_budget = 0;
    usable_budget(cfg, &trigger, &tail_budget);
    if (trigger <= 0) return stats;

    long long used = history_tokens(messages, system_prompt, cfg);
    stats.tokens_before = used;
    // force нужен, когда сокращает не окно, а другой жёсткий лимит
    // (например, число сообщений в сохранённой истории).
    if (used < trigger && !cfg.force) return stats;
    stats.attempted = true;

    std::vector<size_t> starts;
    collect_turn_starts(messages, &starts);

    // Оставляем хотя бы один последний ход: с keep_recent_turns=0 индекс
    // starts[size] вышел бы за границу, а последняя задача пользователя
    // должна остаться в контексте в любом случае.
    const int keep_turns = std::max(1, cfg.keep_recent_turns);
    size_t keep_from = 0;
    if (static_cast<int>(starts.size()) > keep_turns) {
        keep_from = starts[starts.size() - static_cast<size_t>(keep_turns)];
    }

    // Если хвост сам не влезает в бюджет, оставляем меньше ходов. Последний
    // ход не режем: в нём текущая задача пользователя.
    while (keep_from > 0 && keep_from + 1 < messages.size()) {
        // Считаем размер хвоста от keep_from. dump() целого массива не даёт
        // среза, поэтому собираем хвост в отдельный массив.
        Json tail = Json::array();
        for (size_t i = keep_from; i < messages.size(); ++i) tail.push_back(messages.at(i));
        if (estimate_tokens(tail) <= tail_budget) break;
        size_t next = messages.size();
        for (size_t s : starts) {
            if (s > keep_from) { next = s; break; }
        }
        if (next >= messages.size()) break;
        keep_from = next;
    }

    // 1. Сворачиваем голову (если она есть). Полный транскрипт — в архив.
    if (keep_from > 0) {
        Json head = Json::array();
        Json tail = Json::array();
        for (size_t i = 0; i < keep_from; ++i) head.push_back(messages.at(i));
        for (size_t i = keep_from; i < messages.size(); ++i)
            tail.push_back(messages.at(i));

        const std::string prior = previous_summary(head);
        const std::string full = serialize_full(head);

        std::string archive_id;
        bool indexed = false;
        if (cfg.archive) {
            archive_id = archive_text(full, "compaction", "context", &indexed);
        }
        stats.archive_id = archive_id;
        stats.archive_indexed = indexed;

        int archived_messages = 0;
        const std::string summary =
            make_summary(head, prior, archive_id, indexed, &archived_messages);
        stats.archived_messages = archived_messages;

        if (!summary.empty()) {
            Json wrapper = Json::object();
            wrapper.set("role", Json(std::string("system")));
            wrapper.set("content", Json(summary));
            Json out = Json::array();
            out.push_back(wrapper);
            for (size_t i = 0; i < tail.size(); ++i) out.push_back(tail.at(i));
            messages = out;
            stats.summarized = true;
            stats.changed = true;
        } else {
            stats.error = "empty summary";
        }
    }

    used = history_tokens(messages, system_prompt, cfg);

    // 2. Если после сводки всё ещё тесно (например, одна длинная задача с
    // десятками tool-результатов), архивируем старые результаты и оставляем
    // ссылки. Последние 4 сообщения не трогаем — это текущий шаг.
    if (used >= trigger && messages.size() > 4) {
        const size_t protect_last = 4;
        for (size_t i = 0; i + protect_last < messages.size(); ++i) {
            if (used < trigger) break;
            Json& m = messages.at(i);
            if (role_of(m) != "tool") continue;
            std::string c = content_of(m);
            if (c.size() < 1500) continue;
            if (c.find("[archived tool result:") != std::string::npos) continue;

            bool indexed = false;
            const std::string id =
                archive_text(c, "tool-result", "pruned", &indexed);
            const std::string preview = cut(one_line(c), 400);
            std::string repl = "[archived tool result: " + id;
            if (!indexed) repl += "; RAG index unavailable";
            repl += "]\n" + preview;
            if (c.size() > preview.size())
                repl += "\n[full output is in the archive; use archive_search]";
            m.set("content", Json(repl));
            stats.pruned_tool_results = true;
            stats.pruned_tool_results_count++;
            stats.changed = true;
            used = history_tokens(messages, system_prompt, cfg);
        }
    }

    stats.tokens_after = used;
    // «Результативно» — не просто что-то изменили, а вернули контекст под
    // порог. Иначе следующая попытка снова сработает на том же месте, и
    // счётчик выглядит так, будто каждый раз начинается заново.
    stats.effective = stats.changed && used < trigger;
    if (!stats.changed) {
        stats.error = "nothing to compact safely";
    }
    return stats;
}

int clear_session_archive(const std::string& sid_in) {
    const std::string sid = sid_in.empty() ? session_id : sid_in;
    if (sid.empty()) return 0;

    fs::path dir = archive_session_dir(sid);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return 0;

    // RAG: убираем каждый файл по пути (идемпотентно). На старом хосте
    // rag_scope_remove_document пуст — файлы всё равно удалятся ниже.
    if (rag_scope_remove_document) {
        for (auto& e : fs::directory_iterator(dir, ec)) {
            if (!e.is_regular_file()) continue;
            std::string abs = fs::absolute(e.path(), ec).string();
            if (abs.empty() || ec) abs = e.path().string();
            if (!abs.empty()) {
                std::string resp = rag_scope_remove_document(kArchiveScope, abs);
                (void)resp;
            }
        }
    }

    int removed = static_cast<int>(fs::remove_all(dir, ec));
    if (removed < 0) removed = 0;
    return removed;
}

} // namespace AGENT_NS

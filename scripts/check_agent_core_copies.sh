#!/usr/bin/env bash
# check_agent_core_copies.sh — защита от повторного копирования ядра агента (A4).
#
# Ядро агента живёт ровно в одном месте: plugins/common/agent_core. Каждый
# плагин компилирует его в свой .so со своим AGENT_NS (см. agent_ns.h), но
# исходников копий быть не должно: именно расходящиеся копии и были причиной
# рефакторинга.
#
# Список файлов ядра растёт по мере переноса (A1: json/llm/toolcall_text,
# A2: skills/compaction, A3: agent/tools_base). Скрипт ловит копию по имени
# файла и содержимому: файл с именем ядра вне core-каталога, объявляющий
# namespace tim/news/AGENT_NS или подключающий agent_ns.h, считается копией.
# Собственные JSON-реализации плагинов (news_rewriter::Json, wp_coder) в своих
# namespace не задеваются.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
core_dir="$root/plugins/common/agent_core"

core_files=(json.h json.cpp llm.h llm.cpp toolcall_text.h toolcall_text.cpp
            skills.h skills.cpp compaction.h compaction.cpp
            agent.h agent.cpp escalation.h tools_base.h mode_profile.h)
find_expr=()
for f in "${core_files[@]}"; do
    if [ ${#find_expr[@]} -gt 0 ]; then find_expr+=(-o); fi
    find_expr+=(-name "$f")
done

fail=0
while IFS= read -r path; do
    case "$path" in
        "$core_dir"/*) continue ;;
    esac
    if grep -qE 'namespace (tim|news|AGENT_NS)\b|agent_ns\.h' "$path"; then
        echo "ERROR: копия ядра агента: ${path#"$root/"}" >&2
        echo "       ядро должно быть одно: plugins/common/agent_core/" >&2
        fail=1
    fi
done < <(find "$root/plugins" -type f \( "${find_expr[@]}" \) | sort)

if [ "$fail" -eq 0 ]; then
    echo "agent core: копий нет (${#core_files[@]} файлов ядра)"
fi
exit "$fail"

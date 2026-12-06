#!/bin/bash
# run_normal.sh — вернуть обычную (не-ASAN) сборку плагина wp_coder.
#
# run_asan.sh подменяет plugins/libwp_coder.so на ASAN-версию (бэкап — в
# ~/.llama-gui/libwp_coder.real.so, ВНЕ plugins/, чтобы хост его не грузил).
# Этот скрипт восстанавливает оригинал. Запускай после отладки.
set -e

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REAL_SO="$PROJECT_DIR/plugins/libwp_coder.so"
BACKUP_SO="$HOME/.llama-gui/libwp_coder.real.so"

if [ ! -f "$BACKUP_SO" ]; then
    echo "ℹ️  Бэкап не найден ($BACKUP_SO) — похоже, ASAN-режим не включали."
    exit 0
fi

cp "$BACKUP_SO" "$REAL_SO"
echo "✓ Восстановлена обычная .so"
echo "  (бэкап $BACKUP_SO можно удалить вручную)"
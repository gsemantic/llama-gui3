#!/bin/bash
# run_asan.sh — запуск llama-gui с ASAN-плагином wp_coder.
#
# Зачем: баг нерегулярный (heap corruption), обычный краш-лог показывает
# только место падения (жертву), а не источник. ASAN ловит corruption
# в момент, когда память портится, и пишет полный отчёт с источником.
#
# Как работает: главный бинарник НЕ под ASAN, но плагин libwp_coder.so —
# под ASAN. LD_PRELOAD=libasan активирует ASAN в процессе, и инструментированный
# код плагина проверяется. При находке отчёт уходит в $ASAN_LOG.
#
# ВАЖНО: бэкап оригинальной .so лежит ВНЕ plugins/ (в ~/.llama-gui/), иначе
# хост загрузит его как второй плагин → двойная регистрация и abort.
#
# После работы вернуть обычную сборку: ./run_normal.sh
set -e

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
GUI_BINARY="$PROJECT_DIR/build/llama-gui-core"
PLUGIN_DIR="$PROJECT_DIR/plugins"
REAL_SO="$PLUGIN_DIR/libwp_coder.so"
ASAN_SO="/tmp/opencode/libwp_coder_asan.so"
BACKUP_DIR="$HOME/.llama-gui"
BACKUP_SO="$BACKUP_DIR/libwp_coder.real.so"
ASAN_LOG="/tmp/opencode/asan_gui"

if [ ! -f "$ASAN_SO" ]; then
    echo "❌ ASAN-плагин не найден: $ASAN_SO"
    echo "   Пересобери ASAN-версию (см. build-asan)."
    exit 1
fi

# Сохраняем оригинальную .so один раз — ВНЕ plugins/, чтобы хост её не грузил.
mkdir -p "$BACKUP_DIR"
if [ ! -f "$BACKUP_SO" ]; then
    cp "$REAL_SO" "$BACKUP_SO"
    echo "✓ Оригинальная .so сохранена в $BACKUP_SO"
fi

# Подменяем плагин на ASAN-версию.
cp "$ASAN_SO" "$REAL_SO"
echo "✓ ASAN-плагин установлен"

# Чистим старый лог, чтобы новый краш был однозначным.
rm -f "${ASAN_LOG}".*

export LD_PRELOAD="$(gcc -print-file-name=libasan.so)"
# detect_stack_use_after_return=1 — ловить обращения к стеку после возврата.
# abort_on_error=1 — при находке СРАЗУ абортнуть и записать отчёт (надёжнее,
# чем halt_on_error=0, который мог молча проглотить находку).
# log_path — отчёт в файл, а не в stderr (иначе потеряется в потоке GUI).
export ASAN_OPTIONS="log_path=${ASAN_LOG}:detect_stack_use_after_return=1:abort_on_error=1:detect_leaks=0:symbolize=1"

echo ""
echo "🚀 Запуск под ASAN. Отчёт при находке: ${ASAN_LOG}.<pid>"
echo "   Для возврата к обычной сборке: ./run_normal.sh"
echo ""

# Аргументы прокидываем как есть (например: ./run_asan.sh -c http://server:port).
exec "$GUI_BINARY" "$@"
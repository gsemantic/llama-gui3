#!/bin/bash

# Llama GUI - Скрипт запуска
# Простой запуск GUI с различными опциями

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="$SCRIPT_DIR/build"
GUI_BINARY="$BUILD_DIR/llama-gui-core"

# Цвета для вывода
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m' # No Color

# Функция для вывода цветного текста
print_colored() {
    local color=$1
    shift
    echo -e "${color}$@${NC}"
}

# Функция справки
show_help() {
    echo "======================================================"
    print_colored $BLUE "     Llama GUI - Скрипт запуска"
    echo "======================================================"
    echo ""
    echo "Использование: $0 [ОПЦИИ]"
    echo ""
    echo "ОПЦИИ:"
    echo "  -h, --help              Показать эту справку"
    echo "  -l, --local             Запустить с локальным сервером (localhost:8081)"
    echo "  -c, --custom URL        Запустить с пользовательским URL сервера"
    echo "  -d, --debug             Запуск в debug режиме"
    echo "  -s, --status            Показать статус серверов"
    echo "  -k, --kill              Остановить все llama-server процессы"
    echo "  -r, --rebuild           Пересобрать проект перед запуском"
    echo ""
    echo "  -b, --headless          Безголовый режим: запуск llama-server без GUI"
    echo "                          (OpenAI-совместимый endpoint для внешних клиентов)"
    echo "  -C, --cloud             Облачный прокси: endpoint пересылает запросы в облачного"
    echo "                          провайдера (OpenRouter и пр.) с настройками профиля + RAG"
    echo "      --proxy             GUI-режим: поднять облачный прокси в фоне на порту из"
    echo "                          настроек (для внешних клиентов, напр. qwen cli)"
    echo "  -H, --host HOST         Адрес привязки в headless/cloud режиме (напр. 0.0.0.0 для LAN)"
    echo "  -p, --port PORT         Порт в headless/cloud режиме (по умолчанию 8081)"
    echo "  -m, --model PATH        Путь к модели в headless режиме"
    echo "  -P, --profile NAME      Профиль настроек для headless/cloud режима"
    echo "      --auto-port         Автоматически выбрать свободный порт, если занят"
    echo ""
    echo "ПРИМЕРЫ:"
    echo "  $0 -l                   # Запуск с локальным сервером"
    echo "  $0 -c http://192.168.1.100:8081  # Запуск с удаленным сервером"
    echo "  $0 -r -l                # Пересборка + запуск с локальным сервером"
    echo "  $0 -b -m /path/to/model.gguf      # Headless endpoint (localhost:8081)"
    echo "  $0 -C -P MiMo1 -p 8082  # Облачный прокси с профилем MiMo1 на порту 8082"
    echo "  $0 -b -H 0.0.0.0 -p 8082 --auto-port  # Headless для LAN на свободном порту"
    echo ""
    echo "СЕРВЕР:"
    echo "  По умолчанию используется: localhost:8081"
    echo "  Путь к llama-server: /home/Alex/projects/llama-b7472-bin-ubuntu-x64/llama-b7472/llama-server"
    echo "======================================================"
}

# Функция проверки сборки
check_build() {
    if [ ! -f "$GUI_BINARY" ]; then
        print_colored $RED "❌ Исполняемый файл не найден: $GUI_BINARY"
        echo ""
        print_colored $YELLOW "🔧 Запускаю пересборку проекта..."
        if ! "$SCRIPT_DIR/build.sh"; then
            print_colored $RED "❌ Сборка не удалась. Проверьте ошибки выше."
            exit 1
        fi
        echo ""
        if [ ! -f "$GUI_BINARY" ]; then
            print_colored $RED "❌ Сборка не удалась. Проверьте ошибки выше."
            exit 1
        fi
    fi
    
    print_colored $GREEN "✅ Исполняемый файл найден: $GUI_BINARY"
}

# Функция показа статуса серверов
show_status() {
    echo "======================================================"
    print_colored $BLUE "     СТАТУС СЕРВЕРОВ"
    echo "======================================================"
    
    # Проверяем процессы llama-server
    if pgrep -f llama-server > /dev/null; then
        print_colored $GREEN "✅ Найдены активные llama-server процессы:"
        ps aux | grep llama-server | grep -v grep
    else
        print_colored $RED "❌ Активные llama-server процессы не найдены"
    fi
    
    echo ""
    
    # Проверяем порты (основной + embedding)
    for port in 8081 8083; do
        if fuser "$port"/tcp > /dev/null 2>&1; then
            print_colored $GREEN "✅ Порт $port занят:"
            fuser "$port"/tcp 2>/dev/null
        else
            print_colored $RED "❌ Порт $port свободен"
        fi
    done
    
    echo ""
    print_colored $BLUE "Путь к llama-server: /home/Alex/projects/llama-b7472-bin-ubuntu-x64/llama-b7472/llama-server"
    
    if [ -f "/home/Alex/projects/llama-b7472-bin-ubuntu-x64/llama-b7472/llama-server" ]; then
        print_colored $GREEN "✅ Файл llama-server существует"
    else
        print_colored $RED "❌ Файл llama-server не найден"
    fi
}

# Функция остановки серверов
kill_servers() {
    echo "======================================================"
    print_colored $BLUE "     ОСТАНОВКА СЕРВЕРОВ"
    echo "======================================================"

    # Останавливаем по портам (безопаснее чем pkill -f, не трогает чужие процессы)
    local ports_stopped=0
    for port in 8081 8083; do
        if fuser "$port"/tcp > /dev/null 2>&1; then
            print_colored $YELLOW "🛑 Останавливаю процесс на порту $port..."
            fuser -k "$port"/tcp 2>/dev/null || true
            sleep 1
            # Проверяем — если жив, SIGKILL
            if fuser "$port"/tcp > /dev/null 2>&1; then
                fuser -k -9 "$port"/tcp 2>/dev/null || true
            fi
            ports_stopped=$((ports_stopped + 1))
        fi
    done

    if [ $ports_stopped -gt 0 ]; then
        print_colored $GREEN "✅ Серверы остановлены ($ports_stopped портов освобождено)"
    else
        # Fallback: pkill если fuser не нашёл, но процессы есть
        if pgrep -f llama-server > /dev/null; then
            print_colored $YELLOW "🛑 fuser не нашёл, использую pkill..."
            pkill -f llama-server
            sleep 2
            if pgrep -f llama-server > /dev/null; then
                pkill -9 -f llama-server
            fi
            print_colored $GREEN "✅ Серверы остановлены (pkill)"
        else
            print_colored $GREEN "✅ Активные серверы не найдены"
        fi
    fi
}

# Функция пересборки
rebuild_project() {
    print_colored $YELLOW "🔧 Пересборка проекта..."
    if ! "$SCRIPT_DIR/build.sh"; then
        print_colored $RED "❌ Сборка не удалась. Проверьте ошибки выше."
        exit 1
    fi
    echo ""
    check_build
}

# Восстанавливает обычную (не-ASAN) libwp_coder.so, если она подменена ASAN-версией.
# ASAN-плагин требует LD_PRELOAD=libasan; без него обычный запуск падает при загрузке.
ensure_normal_plugin() {
    local plugin="$SCRIPT_DIR/plugins/libwp_coder.so"
    local backup="$HOME/.llama-gui/libwp_coder.real.so"

    [ -f "$plugin" ] || return 0
    [ -f "$backup" ] || return 0

    # ASAN-версия содержит символы __asan_*; обычная — нет.
    if nm -D "$plugin" 2>/dev/null | grep -q '__asan_'; then
        print_colored $YELLOW "⚠️  Обнаружена ASAN-версия плагина — восстанавливаю обычную перед запуском"
        cp "$backup" "$plugin"
    fi
}

# Основная логика
main() {
    local server_url=""
    local need_rebuild=false
    local run_mode="local"
    local headless=false
    local cloud=false
    local gui_proxy=false
    local extra_args=()
    
    # Парсинг аргументов
    while [[ $# -gt 0 ]]; do
        case $1 in
            -h|--help)
                show_help
                exit 0
                ;;
            -l|--local)
                run_mode="local"
                shift
                ;;
            -c|--custom)
                run_mode="custom"
                server_url="$2"
                shift 2
                ;;
            -d|--debug)
                print_colored $YELLOW "🔧 Debug режим - пересборка в Debug конфигурации"
                need_rebuild=true
                run_mode="local"
                shift
                ;;
            -s|--status)
                show_status
                exit 0
                ;;
            -k|--kill)
                kill_servers
                exit 0
                ;;
            -r|--rebuild)
                need_rebuild=true
                shift
                ;;
            -b|--headless)
                headless=true
                shift
                ;;
            -C|--cloud)
                cloud=true
                shift
                ;;
            --proxy)
                gui_proxy=true
                shift
                ;;
            -H|--host)
                extra_args+=("--host=$2")
                shift 2
                ;;
            -p|--port)
                extra_args+=("--port=$2")
                shift 2
                ;;
            -m|--model)
                extra_args+=("--model=$2")
                shift 2
                ;;
            -P|--profile)
                extra_args+=("--profile=$2")
                shift 2
                ;;
            --auto-port)
                extra_args+=("--auto-port")
                shift
                ;;
            *)
                print_colored $RED "❌ Неизвестная опция: $1"
                echo "Используйте $0 --help для справки"
                exit 1
                ;;
        esac
    done
    
    echo "======================================================"
    print_colored $BLUE "     Llama GUI - Запуск"
    echo "======================================================"
    echo ""
    
    # Проверка и пересборка если нужно
    if [ "$need_rebuild" = true ]; then
        rebuild_project
    else
        check_build
    fi

    # Ловушка ASAN: run_asan.sh подменяет plugins/libwp_coder.so на ASAN-версию.
    # Если обычный запуск идёт без LD_PRELOAD, ASAN-runtime не первый в списке
    # библиотек → abort ещё при загрузке плагина. Восстанавливаем обычную .so.
    ensure_normal_plugin

    # Подготовка команды запуска
    local run_command="$GUI_BINARY"
    
    case $run_mode in
        "local")
            if [ "$cloud" = true ]; then
                print_colored $GREEN "🚀 Запуск в облачном прокси-режиме (endpoint -> облачный провайдер)"
                run_command="$GUI_BINARY --cloud"
            elif [ "$headless" = true ]; then
                print_colored $GREEN "🚀 Запуск в безголовом режиме (endpoint без GUI)"
                run_command="$GUI_BINARY --headless"
            elif [ "$gui_proxy" = true ]; then
                print_colored $GREEN "🚀 Запуск GUI с фоновым облачным прокси (endpoint для внешних клиентов)"
                run_command="$GUI_BINARY --proxy"
            else
                print_colored $GREEN "🚀 Запуск с локальным сервером (localhost:8081)"
                run_command="$GUI_BINARY"
            fi
            ;;
        "custom")
            if [ -z "$server_url" ]; then
                print_colored $RED "❌ Не указан URL для custom режима"
                echo "Используйте: $0 -c http://server:port"
                exit 1
            fi
            print_colored $GREEN "🚀 Запуск с сервером: $server_url"
            run_command="$GUI_BINARY $server_url"
            ;;
    esac
    
    # Добавляем дополнительные аргументы headless-режима
    if [ ${#extra_args[@]} -gt 0 ]; then
        run_command="$run_command ${extra_args[*]}"
    fi
    
    echo ""
    print_colored $BLUE "Команда запуска: $run_command"
    echo ""
    if [ "$cloud" = true ]; then
        print_colored $YELLOW "💡 Endpoint проксирует запросы в облачного провайдера из профиля. Остановка: Ctrl+C"
    elif [ "$headless" = true ]; then
        print_colored $YELLOW "💡 Endpoint API будет показан после запуска. Остановка: Ctrl+C"
    else
        print_colored $YELLOW "💡 Для остановки серверов используйте: $0 --kill"
    fi
    echo ""
    
    # Запуск
    exec $run_command
}

# Проверка наличия директории сборки
if [ ! -d "$BUILD_DIR" ]; then
    print_colored $RED "❌ Папка сборки не найдена: $BUILD_DIR"
    echo "Запустите сначала: ./build.sh"
    exit 1
fi

# Запуск основной функции
main "$@"

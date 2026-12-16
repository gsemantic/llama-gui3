#include "../include/ui/localization_manager.h"

namespace llama_gui {
namespace ui {

// =========================================================================
// Переводы для меню (Menus)
// =========================================================================

void LocalizationManager::initializeMenuTranslations() {
    // Main Menus
    addTranslation("menu.file", "Файл", "File");
    addTranslation("menu.view", "Вид", "View");
    addTranslation("menu.window", "Окно", "Window");
    addTranslation("menu.help", "Справка", "Help");
    addTranslation("menu.tools", "Инструменты", "Tools");
    addTranslation("menu.performance", "Производительность", "Performance");
    addTranslation("menu.security", "Безопасность", "Security");
    addTranslation("menu.logging", "Логирование", "Logging");

    // File Menu Items
    addTranslation("menu.file.open", "Открыть", "Open");
    addTranslation("menu.file.save", "Сохранить", "Save");
    addTranslation("menu.file.save_as", "Сохранить как", "Save As");
    addTranslation("menu.file.exit", "Выход", "Exit");

    // Edit Menu Items
    addTranslation("menu.edit.preferences", "Параметры", "Preferences");

    // Model Menu Items
    addTranslation("menu.model.server", "Сервер", "Server");
    addTranslation("menu.model.server.start", "Запустить сервер", "Start Server");
    addTranslation("menu.model.server.stop", "Остановить сервер", "Stop Server");
    addTranslation("menu.model.server.restart", "Перезапустить сервер", "Restart Server");
    addTranslation("menu.model.server.status", "Статус сервера", "Server Status");

    // View Menu Items

    // Window Menu Items
    addTranslation("menu.window.workspace", "Рабочая область", "Workspace");
    addTranslation("menu.window.workspace.save", "Сохранить рабочую область", "Save Workspace");
    addTranslation("menu.window.workspace.reset", "Сбросить рабочую область", "Reset Workspace");

    // Help Menu Items
    addTranslation("menu.help.documentation", "Документация", "Documentation");
    addTranslation("menu.help.keyboard_shortcuts", "Горячие клавиши", "Keyboard Shortcuts");
    addTranslation("menu.help.about", "О программе", "About");

    // Tools Menu Items (Developer)
    addTranslation("menu.tools.plugins", "Плагины", "Plugins");
    addTranslation("menu.tools.console", "Консоль", "Console");

    // Debug Menu Items (Developer)

    // Performance Menu Items (Admin)
    addTranslation("menu.performance.overlay", "Оверлей производительности", "Performance Overlay");
    addTranslation("menu.performance.vsync", "V-Sync", "V-Sync");
    addTranslation("menu.performance.fps_limit", "Ограничение FPS", "FPS Limit");
    addTranslation("menu.performance.smart_redraw", "Умная перерисовка", "Smart Redraw");

    // Security Menu Items (Admin)
    addTranslation("menu.security.ssl", "Настройки SSL/TLS", "SSL/TLS Settings");
    addTranslation("menu.security.verify_ssl", "Проверка SSL", "Verify SSL");
    addTranslation("menu.security.audit_log", "Журнал аудита", "Audit Log");

    // Logging Menu Items (Admin)
    addTranslation("menu.logging.view_logs", "Просмотр логов", "View Logs");
    addTranslation("menu.logging.log_level", "Уровень логов", "Log Level");

    // Settings Menu Items - Profiles and Backups
}

} // namespace ui
} // namespace llama_gui

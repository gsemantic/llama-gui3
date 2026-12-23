#include "../include/ui/advanced_menu_system.h"
#include "../include/ui/localization_manager.h"
#include <algorithm>
#include <iostream>
#include <map>

namespace llama_gui {
namespace ui {

// =========================================================================
// Фабричные методы для создания меню
// =========================================================================

std::unique_ptr<AdvancedMenu> AdvancedMenuSystem::createFileMenu() {
    auto menu = std::make_unique<AdvancedMenu>();
    menu->menu_key = "File";
    menu->name = TRF("menu.file", "File");
    std::cout << "  createFileMenu: name = " << menu->name << std::endl;

    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.file.open", "Open"),
        "open_file", "Open a file"));
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.file.save", "Save"),
        "save_file", "Save current conversation"));
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.file.save_as", "Save As"),
        "save_file_as", "Save conversation as..."));

    menu->items.push_back(AdvancedMenuItemFactory::createSeparator());

    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.file.exit", "Exit"),
        "exit_app", "Exit the application"));

    return menu;
}

std::unique_ptr<AdvancedMenu> AdvancedMenuSystem::createSettingsMenu() {
    auto menu = std::make_unique<AdvancedMenu>();
    menu->menu_key = "Settings";
    menu->name = TRF("menu.settings", "Settings");

    // Один вход в диалог настроек: конкретные вкладки открываются внутри него.
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.edit.preferences", "Preferences..."),
        "open_settings", "Open application settings"));

    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.settings.quick", "Quick Settings"),
        "toggle_quick_settings", "Open quick settings"));

    menu->items.push_back(AdvancedMenuItemFactory::createSeparator());

    // Раскладка интерфейса: настройки сетки и состава меню.
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.view.grid_snapping_settings", "Grid Snapping Settings..."),
        "show_grid_snapping_dialog", "Configure window grid snapping"));

    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.view.customize_menu", "Customize Menu..."),
        "show_menu_layout_editor", "Customize menu visibility, order and groups"));

    // Подменю выбора языка интерфейса
    {
        AdvancedMenuItem lang_submenu;
        lang_submenu.name = TRF("settings.language", "Language");
        lang_submenu.type = AdvancedMenuItemType::Submenu;
        lang_submenu.enabled = true;

        auto& loc = getLocalizationManager();
        std::vector<LanguageInfo> languages = loc.getLanguageInfos();
        for (const auto& lang : languages) {
            AdvancedMenuItem lang_item;
            lang_item.name = lang.display_name;
            lang_item.type = AdvancedMenuItemType::Item;
            lang_item.enabled = true;
            lang_item.check_func = [code = lang.code]() -> bool {
                return getLocalizationManager().getCurrentLanguageCode() == code;
            };
            lang_item.callback = [code = lang.code]() {
                getLocalizationManager().setCurrentLanguage(code);
            };
            lang_submenu.submenu_items.push_back(std::move(lang_item));
        }

        menu->items.push_back(std::move(lang_submenu));
    }

    return menu;
}

std::unique_ptr<AdvancedMenu> AdvancedMenuSystem::createViewMenu() {
    auto menu = std::make_unique<AdvancedMenu>();
    menu->menu_key = "View";
    menu->name = TRF("menu.view", "View");

    // Переключатели окон вынесены в меню Window (populateWindowMenu формирует
    // его динамически из WindowManager). Здесь остаются только элементы вида.

    // Подменю "Рабочая область" (перенесено из меню "Окно")
    AdvancedMenuItem workspace_submenu;
    workspace_submenu.name = TRF("menu.window.workspace", "Workspace");
    workspace_submenu.type = AdvancedMenuItemType::Submenu;
    workspace_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.window.workspace.save", "Сохранить"),
        "save_workspace", "Сохранить текущую конфигурацию окон (default)"));
    workspace_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.window.workspace.save_as", "Сохранить как..."),
        "save_workspace_as", "Сохранить с произвольным именем"));
    workspace_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createSeparator());
    workspace_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.window.workspace.load_default", "Загрузить по умолчанию"),
        "load_workspace", "Загрузить конфигурацию default"));
    workspace_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.window.workspace.load_as", "Загрузить другую..."),
        "load_workspace_as", "Выбрать конфигурацию из списка"));
    workspace_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createSeparator());
    workspace_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.window.workspace.reset", "Сбросить"),
        "reset_workspace", "Сбросить к настройкам по умолчанию"));
    menu->items.push_back(workspace_submenu);

    menu->items.push_back(AdvancedMenuItemFactory::createSeparator());

    // Fullscreen toggle
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.view.fullscreen", "Fullscreen"),
        "toggle_fullscreen", "Toggle fullscreen mode"));

    return menu;
}

std::unique_ptr<AdvancedMenu> AdvancedMenuSystem::createWindowMenu() {
    auto menu = std::make_unique<AdvancedMenu>();
    menu->menu_key = "Window";
    menu->name = TRF("menu.window", "Window");

    // Список окон заполняется динамически из WindowManager,
    // чтобы не зависеть от порядка инициализации меню/окон.
    populateWindowMenu(*menu);

    return menu;
}

void AdvancedMenuSystem::populateWindowMenu(AdvancedMenu& menu) {
    menu.items.clear();
    if (!window_manager_) return;

    const auto windows = window_manager_->getAllWindowStates();

    // Сортируем по имени для стабильного порядка (WindowManager хранит окна в unordered_map)
    std::vector<WindowState> sorted = windows;
    std::sort(sorted.begin(), sorted.end(), [this](const WindowState& a, const WindowState& b) {
        std::string na = window_manager_->getImGuiName(a.name);
        std::string nb = window_manager_->getImGuiName(b.name);
        if (na.empty()) na = a.name;
        if (nb.empty()) nb = b.name;
        return na < nb;
    });

    std::map<std::string, std::vector<AdvancedMenuItem>> grouped;

    for (const auto& ws : sorted) {
        // Пропускаем служебные окна (начинаются с "_")
        if (ws.name.empty() || ws.name[0] == '_') continue;

        // Только окна с зарегистрированным переключателем: иначе в меню
        // остаются серые пункты от удалённых плагинов или окон без команды.
        if (command_manager_ &&
            !command_manager_->isCommandAvailable("toggle_window_" + ws.name)) {
            continue;
        }

        std::string display = window_manager_->getImGuiName(ws.name);
        if (display.empty()) display = ws.name;

        auto item = AdvancedMenuItemFactory::createWindowToggleItem(
            display, ws.name,
            "Show/hide window '" + display + "'");

        const std::string group = window_manager_->getWindowMenuGroup(ws.name);
        if (group.empty()) {
            menu.items.push_back(std::move(item));
        } else {
            grouped[group].push_back(std::move(item));
        }
    }

    // Сгруппированные окна — подменю с именем группы (например «AI Coder»).
    if (!grouped.empty() && !menu.items.empty()) {
        menu.items.push_back(AdvancedMenuItemFactory::createSeparator());
    }
    for (auto& entry : grouped) {
        AdvancedMenuItem submenu;
        submenu.name = entry.first;
        submenu.type = AdvancedMenuItemType::Submenu;
        submenu.submenu_items = std::move(entry.second);
        menu.items.push_back(std::move(submenu));
    }
}

void AdvancedMenuSystem::refreshWindowMenu() {
    // Окна могут регистрироваться после построения меню. Пересобираем список
    // только когда изменился состав окон/имена/группы, а не каждый кадр:
    // частая пересборка аллоцирует и ломает указатели на пункты меню.
    if (!window_manager_) return;

    const auto windows = window_manager_->getAllWindowStates();
    std::vector<std::string> signature_parts;
    signature_parts.reserve(windows.size());
    for (const auto& ws : windows) {
        if (ws.name.empty() || ws.name[0] == '_') continue;
        std::string display = window_manager_->getImGuiName(ws.name);
        if (display.empty()) display = ws.name;
        signature_parts.push_back(ws.name + "\x1f" + display + "\x1f" +
                                  window_manager_->getWindowMenuGroup(ws.name));
    }
    std::sort(signature_parts.begin(), signature_parts.end());

    std::string signature;
    for (const auto& part : signature_parts) {
        signature += part;
        signature += '\n';
    }
    if (signature == window_menu_signature_) return;
    window_menu_signature_ = signature;

    // Ищем по menu_key (стабильному), а не по локализованному имени.
    for (auto& menu : menus_ordered_) {
        if (menu && menu->menu_key == "Window") {
            populateWindowMenu(*menu);
            return;
        }
    }
}

std::unique_ptr<AdvancedMenu> AdvancedMenuSystem::createHelpMenu() {
    auto menu = std::make_unique<AdvancedMenu>();
    menu->menu_key = "Help";
    menu->name = TRF("menu.help", "Help");

    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.help.documentation", "Documentation"),
        "show_documentation", "Open documentation"));
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.help.keyboard_shortcuts", "Keyboard Shortcuts"),
        "show_shortcuts", "Show keyboard shortcuts"));

    menu->items.push_back(AdvancedMenuItemFactory::createSeparator());

    // Подменю "About"
    AdvancedMenuItem about_submenu;
    about_submenu.name = TRF("menu.help.about", "About");
    about_submenu.type = AdvancedMenuItemType::Submenu;
    about_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.help.about.app", "About Application"),
        "show_about", "Show information about the application"));
    about_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.help.about.devs", "About Developers"),
        "show_about_devs", "Show information about developers"));
    // "Check for Updates" удалён: система обновлений не реализована,
    // пункт был заглушкой (см. UI-аудит).
    menu->items.push_back(about_submenu);

    return menu;
}

std::unique_ptr<AdvancedMenu> AdvancedMenuSystem::createDeveloperMenu() {
    auto menu = std::make_unique<AdvancedMenu>();
    menu->menu_key = "Developer";
    menu->name = TRF("menu.developer", "Developer");

    // ImGui Tools submenu items
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.developer.tools.metrics", "Metrics/Debugger"),
        "show_metrics", "Show Dear ImGui Metrics/Debugger window"));
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.developer.tools.style_editor", "Style Editor"),
        "show_style_editor", "Show Dear ImGui Style Editor"));
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.developer.tools.font_selector", "Font Selector"),
        "show_font_selector", "Show Dear ImGui Font Selector"));
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.developer.tools.debug_log", "Debug Log"),
        "show_debug_log", "Show Dear ImGui Debug Log"));
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.developer.tools.item_picker", "Item Picker"),
        "start_item_picker", "Start Dear ImGui Item Picker"));

    menu->items.push_back(AdvancedMenuItemFactory::createSeparator());

    // Debug Options submenu items
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.developer.debug.debug_mode", "Debug Mode"),
        "toggle_debug_mode", "Enable/disable debug mode"));
    // "Show Group Rects"/"Flash Style Colors" удалены: инструментов не существует,
    // пункты были заглушками (см. UI-аудит).

    menu->items.push_back(AdvancedMenuItemFactory::createSeparator());

    // Application State submenu items
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.developer.state.command_manager", "Show Command Manager State"),
        "show_command_manager_state", "Show Command Manager state and statistics"));
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.developer.state.window_manager", "Show Window Manager State"),
        "show_window_manager_state", "Show Window Manager state and window positions"));
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.developer.state.logger", "Show Logger Info"),
        "show_logger_info", "Show Logger information and statistics"));
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.developer.state.export_debug", "Export Debug Info"),
        "export_debug_info", "Export debug information to file"));

    menu->items.push_back(AdvancedMenuItemFactory::createSeparator());

    // Utility commands
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.developer.reload_ui", "Reload UI"),
        "reload_ui", "Rebuild menus and reload fonts"));
    // "Clear Cache" удалён: неоднозначная заглушка — очистка KV/чата
    // выполняется из интерфейса чата (см. UI-аудит).

    return menu;
}

// =========================================================================
// Меню инструментов: действия, не являющиеся настройками
// =========================================================================

std::unique_ptr<AdvancedMenu> AdvancedMenuSystem::createToolsMenu() {
    auto menu = std::make_unique<AdvancedMenu>();
    menu->menu_key = "Tools";
    menu->name = TRF("menu.tools", "Tools");

    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.tools.plugins", "Plugins"),
        "open_plugins", "Show loaded plugins"));

#ifdef ENABLE_LLAMA_BENCH
    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.tools.llama_bench", "Llama Bench"),
        "open_llama_bench", "Compare model profiles with llama-bench"));
#endif

    menu->items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.tools.console", "Console"),
        "toggle_console", "Toggle developer console"));

    menu->items.push_back(AdvancedMenuItemFactory::createSeparator());

    // Управление сервером модели (перенесено из меню Settings).
    AdvancedMenuItem server_submenu;
    server_submenu.name = TRF("menu.model.server", "Server");
    server_submenu.type = AdvancedMenuItemType::Submenu;
    server_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.model.server.start", "Start Server"),
        "server_start", "Start the model server"));
    server_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.model.server.stop", "Stop Server"),
        "server_stop", "Stop the model server"));
    server_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.model.server.restart", "Restart Server"),
        "server_restart", "Restart the model server"));
    server_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.model.server.status", "Server Status"),
        "server_status", "Show server status"));
    menu->items.push_back(server_submenu);

    // Действия, ранее разложенные по отдельным меню Performance/Security/Logging.
    // Настройки этих подсистем остаются в меню Settings.
    AdvancedMenuItem performance_submenu;
    performance_submenu.name = TRF("menu.performance", "Performance");
    performance_submenu.type = AdvancedMenuItemType::Submenu;
    performance_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.performance.overlay", "Performance Overlay"),
        "toggle_performance", "Toggle performance overlay"));
    performance_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.performance.vsync", "V-Sync"),
        "toggle_vsync", "Toggle V-Sync"));
    performance_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.performance.fps_limit", "FPS Limit"),
        "toggle_fps_limit", "Toggle FPS limit"));
    performance_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.performance.smart_redraw", "Smart Redraw"),
        "toggle_smart_redraw", "Toggle smart redraw mode"));
    menu->items.push_back(performance_submenu);

    AdvancedMenuItem logging_submenu;
    logging_submenu.name = TRF("menu.logging", "Logging");
    logging_submenu.type = AdvancedMenuItemType::Submenu;
    logging_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.logging.view_logs", "View Logs"),
        "view_logs", "View application logs"));
    logging_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.logging.log_level", "Log Level"),
        "toggle_log_level", "Cycle log level (Error → Warning → Info → Debug)"));
    menu->items.push_back(logging_submenu);

    AdvancedMenuItem security_submenu;
    security_submenu.name = TRF("menu.security", "Security");
    security_submenu.type = AdvancedMenuItemType::Submenu;
    security_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.security.ssl", "SSL/TLS Settings"),
        "open_security_settings", "Configure SSL/TLS and access token"));
    security_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.security.verify_ssl", "Verify SSL"),
        "toggle_verify_ssl", "Toggle SSL certificate verification (applies to new connections)"));
    security_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createSeparator());
    security_submenu.submenu_items.push_back(AdvancedMenuItemFactory::createCommandItem(
        TRF("menu.security.audit_log", "Audit Log"),
        "show_audit_log", "Show security audit log"));
    menu->items.push_back(security_submenu);

    return menu;
}

} // namespace ui
} // namespace llama_gui

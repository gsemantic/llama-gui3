#include "../include/ui/advanced_menu_system.h"
#include "../external/imgui/imgui.h"
#include "../include/ui/localization_manager.h"
// #include "../include/ui/agent_chat_integration.h"  // ОТКЛЮЧЕНО: агенты временно отключены
#include <iostream>
#include <functional>

namespace llama_gui {
namespace ui {

AdvancedMenu* AdvancedMenuSystem::findMenuInternal(const std::string& menu_name) {
    auto it = menus_map_.find(menu_name);
    return (it != menus_map_.end()) ? it->second : nullptr;
}

AdvancedMenu* AdvancedMenuSystem::getMenu(const std::string& menu_name) {
    return findMenuInternal(menu_name);
}

const AdvancedMenu* AdvancedMenuSystem::getMenu(const std::string& menu_name) const {
    return const_cast<AdvancedMenuSystem*>(this)->findMenuInternal(menu_name);
}

AdvancedMenu* AdvancedMenuSystem::getMenuByKey(const std::string& menu_key) {
    for (auto& menu : menus_ordered_) {
        if (menu && menu->menu_key == menu_key) return menu.get();
    }
    return nullptr;
}

const AdvancedMenu* AdvancedMenuSystem::getMenuByKey(const std::string& menu_key) const {
    return const_cast<AdvancedMenuSystem*>(this)->getMenuByKey(menu_key);
}

std::vector<std::string> AdvancedMenuSystem::getAllMenuNames() const {
    std::vector<std::string> keys;
    keys.reserve(menus_ordered_.size());
    for (const auto& menu : menus_ordered_) {
        if (!menu) continue;
        // Возвращаем стабильный ключ меню (не зависит от локали отображаемого имени)
        keys.push_back(!menu->menu_key.empty() ? menu->menu_key : menu->name);
    }
    return keys;
}

AdvancedMenuItem* AdvancedMenuSystem::findMenuItem(const std::string& menu_name,
                                                   const std::string& item_name) {
    AdvancedMenu* menu = findMenuInternal(menu_name);
    if (!menu) return nullptr;
    return const_cast<AdvancedMenuItem*>(
        const_cast<const AdvancedMenuSystem*>(this)->findMenuItem(menu_name, item_name));
}

const AdvancedMenuItem* AdvancedMenuSystem::findMenuItem(const std::string& menu_name,
                                                         const std::string& item_name) const {
    // Поиск по имени меню и по стабильному ключу; рекурсивно в подменю
    const AdvancedMenu* menu = getMenu(menu_name);
    if (!menu) menu = getMenuByKey(menu_name);
    if (!menu) return nullptr;

    std::function<const AdvancedMenuItem*(const std::vector<AdvancedMenuItem>&)> search =
        [&](const std::vector<AdvancedMenuItem>& items) -> const AdvancedMenuItem* {
        for (const auto& item : items) {
            if (item.name == item_name && item.type != AdvancedMenuItemType::Separator) {
                return &item;
            }
            if (item.type == AdvancedMenuItemType::Submenu) {
                if (const auto* found = search(item.submenu_items)) return found;
            }
        }
        return nullptr;
    };

    return search(menu->items);
}

void AdvancedMenuSystem::initialize(CommandManager* command_manager, WindowManager* window_manager) {
    command_manager_ = command_manager;
    window_manager_ = window_manager;

    // Пользовательская раскладка меню: путь как у остальных конфигов,
    // отсутствие файла (первый запуск) — не ошибка
    menu_layout_manager_.setConfigPath(".config/llama-gui/menu_layout.json");
    menu_layout_manager_.load();
}

void AdvancedMenuSystem::buildModernMenu() {
    // Создаем меню в порядке отображения
    auto file_menu = createFileMenu();
    auto settings_menu = createSettingsMenu();
    auto view_menu = createViewMenu();
    auto window_menu = createWindowMenu();
    auto tools_menu = createToolsMenu();

    // Меню Справка (последним)
    auto help_menu = createHelpMenu();

    if (file_menu) addMenu(std::move(file_menu));
    else std::cerr << "Warning: file_menu is null" << std::endl;
    if (settings_menu) addMenu(std::move(settings_menu));
    else std::cerr << "Warning: settings_menu is null" << std::endl;
    if (view_menu) addMenu(std::move(view_menu));
    else std::cerr << "Warning: view_menu is null" << std::endl;
    if (window_menu) addMenu(std::move(window_menu));
    else std::cerr << "Warning: window_menu is null" << std::endl;
    if (tools_menu) addMenu(std::move(tools_menu));
    else std::cerr << "Warning: tools_menu is null" << std::endl;

    // Меню для разработчика собирается только в dev-сборке (Debug).
    // В Release его нет — это инструменты отладки ImGui и состояния подсистем.
#ifndef NDEBUG
    auto developer_menu = createDeveloperMenu();
    if (developer_menu) addMenu(std::move(developer_menu));
    else std::cerr << "Warning: developer_menu is null" << std::endl;
#endif

    // Меню Справка (всегда последнее)
    if (help_menu) addMenu(std::move(help_menu));
    else std::cerr << "Warning: help_menu is null" << std::endl;

    std::cout << "✓ Modern menu built (" << menus_ordered_.size() << " menus)" << std::endl;
}

void AdvancedMenuSystem::rebuildModernMenu() {
    std::cout << "Rebuilding menu for language change..." << std::endl;

    // Очищаем все меню
    menus_ordered_.clear();
    menus_map_.clear();
    window_menu_signature_.clear();

    // Перестраиваем меню с новыми переводами
    buildModernMenu();

    std::cout << "✓ Menu rebuilt for language change" << std::endl;
}

bool AdvancedMenuSystem::addMenu(std::unique_ptr<AdvancedMenu> menu) {
    if (!menu) {
        std::cerr << "Cannot add null menu" << std::endl;
        return false;
    }

    // Ключ карты — стабильный menu_key (не зависит от языка), иначе имя меню.
    // Иначе после локализации getMenu("File") перестаёт находить меню.
    const std::string menu_name = !menu->menu_key.empty() ? menu->menu_key : menu->name;
    menus_map_[menu_name] = menu.get();
    menus_ordered_.push_back(std::move(menu));
    return true;
}

bool AdvancedMenuSystem::addMenu(const std::string& name, std::vector<AdvancedMenuItem> items) {
    auto menu = std::make_unique<AdvancedMenu>();
    menu->name = name;
    menu->items = std::move(items);
    return addMenu(std::move(menu));
}

bool AdvancedMenuSystem::addMenuItem(const std::string& menu_name, const AdvancedMenuItem& item) {
    // Сначала ищем по стабильному ключу (устойчив к локализации имени),
    // затем по локализованному имени.
    AdvancedMenu* menu = getMenuByKey(menu_name);
    if (!menu) {
        auto it = menus_map_.find(menu_name);
        if (it == menus_map_.end()) {
            std::cerr << "Menu not found: " << menu_name << std::endl;
            return false;
        }
        menu = it->second;
    }

    menu->items.push_back(item);
    std::cout << "✓ Added menu item: " << item.name << " to menu: " << menu_name << std::endl;
    return true;
}

bool AdvancedMenuSystem::removeMenu(const std::string& menu_name) {
    auto it = menus_map_.find(menu_name);
    if (it == menus_map_.end()) {
        return false;
    }

    // Удаляем из map
    menus_map_.erase(it);
    
    // Удаляем из ordered списка
    auto ordered_it = std::find_if(menus_ordered_.begin(), menus_ordered_.end(),
        [&menu_name](const std::unique_ptr<AdvancedMenu>& menu) {
            return menu->name == menu_name;
        });
    
    if (ordered_it != menus_ordered_.end()) {
        menus_ordered_.erase(ordered_it);
    }
    
    std::cout << "✓ Removed menu: " << menu_name << std::endl;
    return true;
}

void AdvancedMenuSystem::updateMenuStates() {
    // Update menu states based on current application state
    // Список окон обновляется при изменении состава окон (см. refreshWindowMenu)
    refreshWindowMenu();

    for (auto& menu : menus_ordered_) {
        for (auto& item : menu->items) {
            updateMenuItemState(item);
        }
    }
}

void AdvancedMenuSystem::updateMenuItemState(AdvancedMenuItem& item) {
    // Update window toggle items
    if (item.is_window_toggle && !item.window_name.empty() && window_manager_) {
        item.checked = window_manager_->isWindowVisible(item.window_name);
    }

    // Живое состояние чекбоксов: check_func возвращает актуальное значение
    // настройки (ранее поле check_func не использовалось вовсе)
    if (item.check_func) {
        item.checked = item.check_func();
    }

    // Доступность пересчитывается каждый кадр, а не выставляется один раз:
    // команда может появиться позже (плагины) или исчезнуть при выгрузке.
    // Заглушки отображаются серым (неактивными), но остаются видимыми.
    if (!item.command.empty() && command_manager_) {
        item.enabled = command_manager_->isCommandAvailable(item.command);
    }

    if (item.type == AdvancedMenuItemType::Submenu) {
        for (auto& sub_item : item.submenu_items) {
            updateMenuItemState(sub_item);
        }
    }
}

// Фабричные методы создания меню перенесены в advanced_menu_system_factories.cpp

namespace AdvancedMenuItemFactory {

AdvancedMenuItem createCommandItem(const std::string& name, const std::string& command,
                                  const std::string& shortcut, const std::string& tooltip) {
    AdvancedMenuItem item;
    item.name = name;
    item.command = command;
    item.shortcut = shortcut;
    item.tooltip = tooltip;
    item.enabled = true;
    item.type = AdvancedMenuItemType::Item;
    return item;
}

AdvancedMenuItem createSeparator() {
    AdvancedMenuItem item;
    item.type = AdvancedMenuItemType::Separator;
    return item;
}

AdvancedMenuItem createWindowToggleItem(const std::string& name, const std::string& window_name,
                                       const std::string& shortcut, const std::string& tooltip) {
    AdvancedMenuItem item = createCommandItem(name, "toggle_window_" + window_name, shortcut, tooltip);
    item.window_name = window_name;
    item.is_window_toggle = true;
    return item;
}

} // namespace AdvancedMenuItemFactory

} // namespace ui
} // namespace llama_gui

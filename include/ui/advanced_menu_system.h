#pragma once

#include "command_manager.h"
#include "workspace_manager.h"
#include "window_manager.h"
#include "grid_snapping_system.h"
#include "menu_layout_manager.h"
#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <unordered_map>

namespace llama_gui {
namespace ui {

// Тип элемента меню
enum class AdvancedMenuItemType {
    Item,
    Separator,
    Submenu
};

// Класс для управления окнами

// Структура для описания элемента меню с поддержкой управления окнами
struct AdvancedMenuItem {
    std::string name;                    // Имя элемента меню
    std::string command;                 // Имя команды для выполнения
    std::string shortcut;                // Горячая клавиша
    bool enabled = true;                 // Доступность элемента
    bool checked = false;                // Состояние checkbox/radio
    std::string tooltip;                 // Подсказка
    std::function<bool()> check_func;    // Функция для checkbox/radio
    std::string window_name;             // Имя окна для управления (если применимо)
    bool is_window_toggle = false;       // Является ли элемент переключателем окна
    AdvancedMenuItemType type = AdvancedMenuItemType::Item; // Тип элемента
    std::function<void()> callback;      // Callback функция
    std::vector<AdvancedMenuItem> submenu_items; // Подменю
};

// Структура для описания меню
struct AdvancedMenu {
    std::string name;                    // Имя меню (переводимое, для отображения)
    std::string menu_key;                // Ключ меню (постоянный, для поиска в конфиге)
    std::vector<AdvancedMenuItem> items; // Элементы меню
    bool enabled = true;                 // Доступность меню
};

// Класс для построения и управления современными меню
class AdvancedMenuSystem {
public:
    AdvancedMenuSystem() = default;
    ~AdvancedMenuSystem() = default;

    // Удалить копирование
    AdvancedMenuSystem(const AdvancedMenuSystem&) = delete;
    AdvancedMenuSystem& operator=(const AdvancedMenuSystem&) = delete;

    // Инициализация с менеджером команд и менеджером рабочих пространств
    void initialize(CommandManager* command_manager, WindowManager* window_manager, WorkspaceManager* workspace_manager = nullptr);

    // Построение стандартного современного меню
    void buildModernMenu();
    
    // Перестроение меню (для смены языка)
    void rebuildModernMenu();

    // Добавление меню
    bool addMenu(std::unique_ptr<AdvancedMenu> menu);
    bool addMenu(const std::string& name, std::vector<AdvancedMenuItem> items);
    
    // Добавление элемента в меню
    bool addMenuItem(const std::string& menu_name, const AdvancedMenuItem& item);
    
    // Удаление меню
    bool removeMenu(const std::string& menu_name);
    
    // Получение меню
    AdvancedMenu* getMenu(const std::string& menu_name);
    const AdvancedMenu* getMenu(const std::string& menu_name) const;
    
    // Получение меню по стабильному ключу (не зависит от локали имени)
    AdvancedMenu* getMenuByKey(const std::string& menu_key);
    const AdvancedMenu* getMenuByKey(const std::string& menu_key) const;
    
    // Получение всех меню
    std::vector<std::string> getAllMenuNames() const;
    
    // Обновление состояния меню
    void updateMenuStates();
    
    // Отрисовка главного меню
    void renderMainMenu();

    // Отрисовка переключателя языка
    void renderLanguageSelector();
    
    // Вспомогательный метод для рендеринга элементов меню
    void renderMenuItems(const std::vector<AdvancedMenuItem>& items);
    
    // Поиск элементов меню
    AdvancedMenuItem* findMenuItem(const std::string& menu_name, const std::string& item_name);
    const AdvancedMenuItem* findMenuItem(const std::string& menu_name, const std::string& item_name) const;
    
    // Пользовательская раскладка меню (видимость, порядок, группы)
    MenuLayoutManager& getMenuLayoutManager() { return menu_layout_manager_; }
    const MenuLayoutManager& getMenuLayoutManager() const { return menu_layout_manager_; }

    // Проверка, что меню уже построены
    bool isMenuBuilt() const { return !menus_ordered_.empty(); }
    
private:
    CommandManager* command_manager_ = nullptr;
    WindowManager* window_manager_ = nullptr;
    WorkspaceManager* workspace_manager_ = nullptr;
    std::vector<std::unique_ptr<AdvancedMenu>> menus_ordered_;  // Упорядоченный список меню
    std::unordered_map<std::string, AdvancedMenu*> menus_map_;  // Быстрый поиск по имени
    MenuLayoutManager menu_layout_manager_;  // Пользовательская раскладка (per-workspace)
    std::string window_menu_signature_;      // Состояние списка окон, для которого собрано меню Window
    bool workspace_callback_registered_ = false;

    // Вспомогательные методы
    AdvancedMenu* findMenuInternal(const std::string& menu_name);
    void updateMenuItemState(AdvancedMenuItem& item);

    // Рендер с учётом пользовательской раскладки (видимость, порядок, группы)
    void renderMenuItems(const std::string& menu_key, const std::vector<AdvancedMenuItem>& items);
    
    // Обновление списка окон в меню "Window" (динамически из WindowManager)
    void refreshWindowMenu();
    // Заполнить пункты меню из текущего списка окон
    void populateWindowMenu(AdvancedMenu& menu);
    
    // Обновление видимости меню для workspace
    void updateMenuVisibilityForWorkspace(WorkspaceType type);
    
    // Создание стандартных меню
    std::unique_ptr<AdvancedMenu> createFileMenu();
    std::unique_ptr<AdvancedMenu> createSettingsMenu();
    std::unique_ptr<AdvancedMenu> createViewMenu();
    std::unique_ptr<AdvancedMenu> createWindowMenu();
    std::unique_ptr<AdvancedMenu> createHelpMenu();
    std::unique_ptr<AdvancedMenu> createDeveloperMenu();

    // Новые меню для разных workspace
    std::unique_ptr<AdvancedMenu> createToolsMenu();       // Для Developer
    // createDebugMenu() удалено - дублировало Developer menu
    std::unique_ptr<AdvancedMenu> createPerformanceMenu(); // Для Admin
    std::unique_ptr<AdvancedMenu> createSecurityMenu();    // Для Admin
    std::unique_ptr<AdvancedMenu> createLoggingMenu();     // Для Admin
};

// Вспомогательные функции для создания элементов меню
namespace AdvancedMenuItemFactory {
    
    AdvancedMenuItem createCommandItem(const std::string& name, const std::string& command,
                                      const std::string& shortcut = "", 
                                      const std::string& tooltip = "");
    
    AdvancedMenuItem createSeparator();
    
    AdvancedMenuItem createWindowToggleItem(const std::string& name, const std::string& window_name,
                                           const std::string& shortcut = "", 
                                           const std::string& tooltip = "");
}

} // namespace ui
} // namespace llama_gui
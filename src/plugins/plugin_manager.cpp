#include "plugins/plugin_manager.h"
#include "plugins/plugin_api.h"
#include "plugins/plugin_identity.h"
#include "ast_symbols.h"
#include "llm_stream_bridge.h"

#include "ui/command_manager.h"
#include "ui/window_manager.h"
#include "ui/advanced_menu_system.h"
#include "ui/dialog_manager.h"
#include "ui/file_dialog_manager.h"
#include "ui/chat_interface.h"
#include "ui/window_coordinator.h"
#include "core/state_manager.h"
#include "core/settings.h"
#include "core/llama_interface.h"
#include "core/rag_manager.h"
#include "core/rag_registry.h"
#include "plugins/plugin_rag_api.h"
#include "plugins/plugin_rag_index.h"
#include "plugins/plugin_settings_guard.h"
#include "plugins/plugin_browser.h"
#include "plugins/plugin_json_util.h"
#include "core/version.h"
#include "core/terminal_log.h"
#include "core/openrouter_client.h"
#include "core/env_manager.h"
#include "core/model_catalog.h"
#include "core/model_router.h"
#include "core/net_utils.h"
#include "core/model_usage.h"
#include "core/image_config.h"
#include "core/image_service.h"
#include "core/image_usage.h"
#include "plugins/plugin_image_job.h"
#include "site_parser/site_parser.h"
#include "agents/web_search_agent.h"
#include "agents/agent_context.h"
#include <nlohmann/json.hpp>
#include <chrono>

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <unordered_map>

#ifdef __linux__
#include <unistd.h>
#endif

#ifdef _WIN32
    #include <windows.h>
    #define DL_HANDLE HMODULE
    #define DL_LOAD(name) LoadLibraryA(name)
    #define DL_SYM(handle, name) ((void*)GetProcAddress((HMODULE)(handle), (name)))
    #define DL_CLOSE(handle) FreeLibrary((HMODULE)(handle))
    #define DL_ERR() "Windows error"
#else
    #include <dlfcn.h>
    #define DL_HANDLE void*
    #define DL_LOAD(name) dlopen((name), RTLD_LAZY | RTLD_GLOBAL)
    #define DL_SYM(handle, name) dlsym((handle), (name))
    #define DL_CLOSE(handle) dlclose((handle))
    #define DL_ERR() dlerror()
#endif

namespace llama_gui {
namespace plugin {

// Внутренние структуры хоста (одна единица трансляции — plugin_manager.cpp).

// Первый (закрытый) блок: forward-объявления внутренних структур.
namespace {
    struct PluginHandle;
    struct LoadedPlugin;
    struct PluginHostData;
}

// Полное определение менеджера — требуется функциям хоста ниже.
class PluginImpl {
public:
    PluginSubsystems subsystems;
    std::vector<std::unique_ptr<LoadedPlugin>> plugins;
    std::unordered_map<std::string, std::string> kv_store;
    bool initialized = false;

    /* Зарегистрированные режимы агентов (плагинов). */
    struct RegisteredAgentMode {
        LlamaPluginAgentMode mode;
        LlamaPluginHost* host;
    };
    std::vector<RegisteredAgentMode> agent_modes;

    /* Сообщение для повторной диспетчеризации после переключения режима (C2.1).
     * Заполняется в agent_mode_request_switch_ex, читается и сбрасывается в
     * ChatInterface после возврата из on_message. */
    std::string pending_re_dispatch_message;
    std::mutex re_dispatch_mutex;

    /* D-abi: токен подтверждения для settings_model_set. Генерируется при
     * каждом settings_model_get, сбрасывается после успешного set. */
    std::string settings_confirm_token;
    std::mutex settings_token_mutex;

    /* Генерация изображений: один сервис на процесс (стоимость сессии и
     * лимит бюджета живут в нём) и мьютекс, который сериализует вызовы.
     * Плагины видят только непрозрачные хендлы job'ов. */
    std::mutex image_mutex;
    std::unique_ptr<core::ImageService> image_service;
};

namespace {

/** Общий хендл, хранящий имя сущности (меню/окна/команды). */
struct PluginHandle {
    std::string name;
};

struct LoadedPlugin {
    PluginInfo info;
    DL_HANDLE handle = nullptr;

    const char* (*api_version_fn)() = nullptr;
    const LlamaPluginInfo* (*info_fn)() = nullptr;
    int (*init_fn)(LlamaPluginHost*, const LlamaHostApi*) = nullptr;
    void (*render_fn)() = nullptr;
    void (*shutdown_fn)() = nullptr;

    // Окна плагина отрисовываются через WindowCoordinator хоста (см. ниже).
    // Если true — render_plugins() НЕ вызывает render_fn (во избежание
    // двойной отрисовки), т.к. координатор уже это делает.
    bool rendered_by_coordinator = false;

    PluginHostData* host_data = nullptr;

    // Хендлы, созданные плагином (для корректной выгрузки).
    std::vector<std::string> menu_names;
    std::vector<std::unique_ptr<PluginHandle>> menu_handles;
    std::vector<std::unique_ptr<PluginHandle>> window_handles;
    std::vector<std::unique_ptr<PluginHandle>> command_handles;

    // Пункты меню, добавленные плагином, сгруппированные по ключу меню.
    // Хранятся, чтобы восстановить их после перестройки меню приложением
    // (rebuildModernMenu, например при смене языка), когда пункты плагина
    // пропадают из пересозданных меню.
    std::unordered_map<std::string, std::vector<ui::AdvancedMenuItem>> menu_items;
};

/** Непрозрачный хост-хендл плагина (передаётся как LlamaPluginHost*). */
struct PluginHostData {
    PluginImpl* manager = nullptr;
    LoadedPlugin* plugin = nullptr;
};

const char* log_level_str(int level) {
    switch (level) {
        case LLAMA_LOG_DEBUG:   return "DEBUG";
        case LLAMA_LOG_INFO:    return "INFO";
        case LLAMA_LOG_WARNING: return "WARNING";
        default:                return "ERROR";
    }
}

inline PluginHostData* to_pd(LlamaPluginHost* host) {
    return reinterpret_cast<PluginHostData*>(host);
}

// ============================================================================
// Реализация функций хоста (таблица LlamaHostApi)
// ============================================================================

void host_log(LlamaPluginHost* host, int level, const char* message) {
    auto* pd = to_pd(host);
    const std::string name = (pd && pd->plugin) ? pd->plugin->info.name : "?";
    std::cerr << "[Plugin:" << name << "] " << log_level_str(level)
              << ": " << (message ? message : "") << std::endl;
}

LlamaPluginMenu* host_menu_add(LlamaPluginHost* host, const char* menu_name) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !menu_name) return nullptr;
    auto* ms = pd->manager->subsystems.menu_system;
    if (!ms) return nullptr;

    const std::string name = menu_name;

    auto handle = std::make_unique<PluginHandle>();
    // Пытаемся найти существующее меню: сначала по стабильному ключу
    // (например "Agents"), затем по локализованному имени.
    ui::AdvancedMenu* existing = ms->getMenuByKey(name);
    if (!existing) existing = ms->getMenu(name);
    if (existing) {
        // Плагин добавляет пункты в существующее меню — новое верхнеуровневое
        // меню не создаём. В хендле храним ключ меню для дальнейших вызовов.
        handle->name = existing->menu_key.empty() ? existing->name : existing->menu_key;
    } else {
        // Новое верхнеуровневое меню плагина
        ms->addMenu(name, {});
        handle->name = name;
    }

    LlamaPluginMenu* result = reinterpret_cast<LlamaPluginMenu*>(handle.get());
    if (pd->plugin) {
        pd->plugin->menu_names.push_back(name);
        pd->plugin->menu_handles.push_back(std::move(handle));
    }
    return result;
}

void host_menu_add_item(LlamaPluginHost* host, LlamaPluginMenu* menu,
                        const char* item_name, const char* command_name,
                        const char* shortcut) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !menu || !item_name) return;
    auto* ms = pd->manager->subsystems.menu_system;
    if (!ms) return;

    auto* handle = reinterpret_cast<PluginHandle*>(menu);
    ui::AdvancedMenuItem item;
    item.name = item_name;
    if (command_name) item.command = command_name;
    // shortcut намеренно игнорируется: диспетчера хоткеев сейчас нет,
    // а показывать неработающее сочетание в меню нельзя.
    (void)shortcut;
    item.type = ui::AdvancedMenuItemType::Item;

    // Дедупликация: несколько плагинов добавляют пункты с одинаковыми
    // именами ("About", "Open" и т.п.) в одно меню — уточняем имя плагином.
    if (pd->plugin && ms->findMenuItem(handle->name, item.name)) {
        item.name = pd->plugin->info.name + ": " + item.name;
    }
    ms->addMenuItem(handle->name, item);

    // Сохраняем пункт для восстановления после перестройки меню приложением.
    if (pd->plugin) {
        pd->plugin->menu_items[handle->name].push_back(std::move(item));
    }
}

void host_menu_add_separator(LlamaPluginHost* host, LlamaPluginMenu* menu) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !menu) return;
    auto* ms = pd->manager->subsystems.menu_system;
    if (!ms) return;

    auto* handle = reinterpret_cast<PluginHandle*>(menu);
    // Разделитель помечаем именем-маркером по имени плагина, чтобы при
    // восстановлении/удалении отличать его от разделителей приложения и других
    // плагинов. Маркер не отображается: тип Separator рендерится как
    // ImGui::Separator(), имя игнорируется.
    ui::AdvancedMenuItem separator;
    separator.name = pd->plugin
                         ? ("__plugin_sep__" + pd->plugin->info.name)
                         : "__plugin_sep__";
    separator.type = ui::AdvancedMenuItemType::Separator;
    ms->addMenuItem(handle->name, separator);

    // Сохраняем разделитель для восстановления после перестройки меню приложением.
    if (pd->plugin) {
        pd->plugin->menu_items[handle->name].push_back(std::move(separator));
    }
}

LlamaPluginCommand* host_command_register(LlamaPluginHost* host, const char* name,
                                          LlamaPluginCallback callback,
                                          void* user_data,
                                          const char* description,
                                          const char* shortcut) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !name || !callback) return nullptr;
    auto* cm = pd->manager->subsystems.command_manager;
    if (!cm) return nullptr;

    const std::string cmd_name = name;
    if (cm->isCommandRegistered(cmd_name)) {
        if (pd->manager) host_log(host, LLAMA_LOG_WARNING,
            "command name is already registered, skipping");
        return nullptr;
    }

    auto command = std::make_unique<ui::FunctionalCommand>(
        cmd_name,
        [callback, user_data]() { callback(user_data); },
        description ? description : "",
        shortcut ? shortcut : "");
    if (!cm->registerCommand(cmd_name, std::move(command))) return nullptr;

    auto handle = std::make_unique<PluginHandle>();
    handle->name = cmd_name;
    LlamaPluginCommand* result = reinterpret_cast<LlamaPluginCommand*>(handle.get());
    if (pd->plugin) {
        pd->plugin->command_handles.push_back(std::move(handle));
    }
    return result;
}

int host_command_execute(LlamaPluginHost* host, const char* name) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !name) return 0;
    auto* cm = pd->manager->subsystems.command_manager;
    if (!cm) return 0;
    auto result = cm->executeCommand(name);
    return result.success ? 1 : 0;
}

LlamaPluginWindow* host_window_register(LlamaPluginHost* host,
                                        const char* wm_name,
                                        const char* imgui_title) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !wm_name) return nullptr;
    auto* wm = pd->manager->subsystems.window_manager;
    if (!wm) return nullptr;

    const std::string wname = wm_name;
    // Дефолтная позиция/размер — применяются координатором на первом кадре
    // (аналогично chat/RAG), если workspace ещё не сохранял этой позиции.
    wm->addWindow(wname, false, ImVec2(120, 120), ImVec2(560, 520));
    if (imgui_title && *imgui_title) {
        wm->setImGuiName(wname, imgui_title);
    }

    // Регистрируем команду переключения окна, чтобы пункт в меню Window
    // (автоматически создаваемый из WindowManager) не был неактивным (серым).
    auto* cm = pd->manager->subsystems.command_manager;
    const std::string toggle_cmd = "toggle_window_" + wname;
    if (cm && !cm->isCommandRegistered(toggle_cmd)) {
        auto command = std::make_unique<ui::FunctionalCommand>(
            toggle_cmd,
            [wm, wname]() {
                if (wm) wm->setWindowVisible(wname, !wm->isWindowVisible(wname));
            },
            "Toggle " + wname + " window",
            "");
        cm->registerCommand(toggle_cmd, std::move(command));
        if (pd->plugin) {
            auto ch = std::make_unique<PluginHandle>();
            ch->name = toggle_cmd;
            pd->plugin->command_handles.push_back(std::move(ch));
        }
    }

    auto handle = std::make_unique<PluginHandle>();
    handle->name = wname;
    LlamaPluginWindow* result = reinterpret_cast<LlamaPluginWindow*>(handle.get());
    if (pd->plugin) {
        pd->plugin->window_handles.push_back(std::move(handle));
    }
    return result;
}

void host_window_set_visible(LlamaPluginHost* host, LlamaPluginWindow* window,
                             int visible) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !window) return;
    auto* wm = pd->manager->subsystems.window_manager;
    if (!wm) return;
    auto* handle = reinterpret_cast<PluginHandle*>(window);
    wm->setWindowVisible(handle->name, visible != 0);
}

int host_window_is_visible(LlamaPluginHost* host, LlamaPluginWindow* window) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !window) return 0;
    auto* wm = pd->manager->subsystems.window_manager;
    if (!wm) return 0;
    auto* handle = reinterpret_cast<PluginHandle*>(window);
    return wm->isWindowVisible(handle->name) ? 1 : 0;
}

void host_window_set_menu_group(LlamaPluginHost* host, LlamaPluginWindow* window,
                                const char* group) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !window) return;
    auto* wm = pd->manager->subsystems.window_manager;
    if (!wm) return;
    auto* handle = reinterpret_cast<PluginHandle*>(window);
    wm->setWindowMenuGroup(handle->name, group ? group : "");
}

void host_dialog_info(LlamaPluginHost* host, const char* title, const char* message) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager) return;
    auto* dm = pd->manager->subsystems.dialog_manager;
    if (!dm) return;
    dm->showInfo(title ? title : "", message ? message : "");
}

void host_dialog_warning(LlamaPluginHost* host, const char* title, const char* message) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager) return;
    auto* dm = pd->manager->subsystems.dialog_manager;
    if (!dm) return;
    dm->showWarning(title ? title : "", message ? message : "");
}

void host_dialog_error(LlamaPluginHost* host, const char* title, const char* message) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager) return;
    auto* dm = pd->manager->subsystems.dialog_manager;
    if (!dm) return;
    dm->showError(title ? title : "", message ? message : "");
}

void host_dialog_confirmation(LlamaPluginHost* host, const char* title,
                              const char* message,
                              LlamaPluginCallback callback, void* user_data) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager) return;
    auto* dm = pd->manager->subsystems.dialog_manager;
    if (!dm) return;
    dm->showConfirmation(
        title ? title : "", message ? message : "",
        [callback, user_data](bool) {
            if (callback) callback(user_data);
        });
}

void host_dialog_pick_directory(LlamaPluginHost* host, const char* title,
                                const char* start_dir,
                                LlamaPluginPathCallback callback,
                                void* user_data) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager) return;
    auto* fdm = pd->manager->subsystems.file_dialog_manager;
    if (!fdm) {
        /* Хост без файлового браузера: честно сообщаем отмену, чтобы
         * плагин не ждал выбора, который никогда не придёт. */
        if (callback) callback(user_data, "");
        return;
    }
    fdm->pick_directory(
        title ? title : "",
        [callback, user_data](const std::string& path) {
            if (callback) callback(user_data, path.c_str());
        },
        start_dir ? start_dir : "");
}

void host_dialog_input(LlamaPluginHost* host, const char* title,
                       const char* message, const char* default_value,
                       int password,
                       LlamaPluginPathCallback callback, void* user_data) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager) {
        if (callback) callback(user_data, "");
        return;
    }
    /* Не-парольный ввод (уточняющий вопрос агента) показываем прямо в
     * ленте чата: модальное окно в углу с одной строкой неудобно, а
     * вопрос — часть беседы. Пароль (sudo) остаётся модальным: поле
     * маскируется и уходит из истории чата. */
    if (password == 0) {
        if (auto* ci = pd->manager->subsystems.chat_interface) {
            ci->show_inline_prompt(
                title ? title : "", message ? message : "",
                default_value ? default_value : "",
                [callback, user_data](const std::string& text) {
                    if (callback) callback(user_data, text.c_str());
                });
            return;
        }
    }
    auto* dm = pd->manager->subsystems.dialog_manager;
    if (!dm) {
        if (callback) callback(user_data, "");
        return;
    }
    dm->showInput(
        title ? title : "", message ? message : "",
        default_value ? default_value : "", password != 0,
        [callback, user_data](const std::string& text) {
            if (callback) callback(user_data, text.c_str());
        });
}

char* host_settings_get(LlamaPluginHost* host, const char* key) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !key) return nullptr;
    auto* s = pd->manager->subsystems.settings;
    if (!s) return nullptr;
    if (!s->has_custom_setting(key)) return nullptr;
    return strdup(s->get_custom_setting(key).c_str());
}

int host_settings_set(LlamaPluginHost* host, const char* key, const char* json_value) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !key || !json_value) return 0;
    auto* s = pd->manager->subsystems.settings;
    if (!s) return 0;

    /* R3.2: namespace-гард. Плагин не может писать `plugin.<чужой>.*` и
     * `plugin.<self>.rag.*` (host-owned). Отказ — 0 и запись в лог:
     * молчаливый «успех без записи» заставил бы плагин думать, что
     * настройка применилась. Чтение host-owned не ограничено (см.
     * host_settings_get): плагину нужно ВИДЕТЬ `enabled`/квоты/корни. */
    const std::string self = pd->plugin ? pd->plugin->info.name : std::string();
    if (plugin::check_plugin_settings_write(self, key) ==
        plugin::SettingsWriteDecision::Denied) {
        std::cerr << "[PluginManager] Plugin '" << self
                  << "' denied write to host-owned setting '" << key
                  << "' (only plugin.<self>.* is writable; .rag.* is host-owned)"
                  << std::endl;
        return 0;
    }

    s->set_custom_setting(key, json_value);
    // Custom-настройки плагинов хранятся только в памяти Settings и попадают
    // на диск лишь при сохранении профиля. Чтобы настройки переживали перезапуск
    // приложения, персистим их в текущий профиль сразу после записи.
    const std::string profile = s->get_current_profile_name();
    s->save_profile(profile.empty() ? "default" : profile);
    return 1;
}

char* host_state_get(LlamaPluginHost* host, const char* key) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !key) return nullptr;
    auto it = pd->manager->kv_store.find(key);
    if (it == pd->manager->kv_store.end()) return nullptr;
    return strdup(it->second.c_str());
}

int host_state_set(LlamaPluginHost* host, const char* key, const char* json_value) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !key || !json_value) return 0;
    pd->manager->kv_store[key] = json_value;
    return 1;
}

// ============================================================================
// Парсер сайтов: общий Store + headless-браузер (см. plugin_api.h).
// ============================================================================

namespace {

char* json_to_cstr(const nlohmann::json& j) {
    // Невалидный UTF-8 (текст страницы, вывод команды) не должен бросать
    // исключение через C-ABI плагина: это роняет всё приложение.
    return strdup(plugin::dump_json_safe(j).c_str());
}

template <typename T>
void read_opt(const nlohmann::json& j, const char* key, T& out) {
    if (j.contains(key) && !j[key].is_null()) {
        try {
            out = j[key].get<T>();
        } catch (...) {
            // Неверный тип не должен ронять вызов: оставляем значение по умолчанию.
        }
    }
}

nlohmann::json filter_stored(const nlohmann::json& full, bool text,
                             bool structure, bool console, bool html) {
    nlohmann::json out = nlohmann::json::object();
    for (const char* k : {"ok", "id", "url", "final_url", "title", "description",
                          "lang", "created_at_ms", "used_headless", "text_length",
                          "console_count", "headings_count", "links_count",
                          "images_count", "error"}) {
        if (full.contains(k)) out[k] = full[k];
    }
    if (text && full.contains("text")) out["text"] = full["text"];
    if (structure && full.contains("structure")) out["structure"] = full["structure"];
    if (console && full.contains("console")) out["console"] = full["console"];
    if (html && full.contains("html")) out["html"] = full["html"];
    return out;
}

} // namespace

char* host_site_parse(LlamaPluginHost* host, const char* url,
                      const char* opts_json) {
    // host нужен только для единой проверки валидности (to_pd), сам Store
    // живёт на процесс и не принадлежит конкретному плагину.
    if (!to_pd(host)) return json_to_cstr({{"ok", false}, {"error", "bad host"}});
    if (!url || !*url) return json_to_cstr({{"ok", false}, {"error", "url is empty"}});

    site_parser::ParseOptions opts;
    nlohmann::json o = nlohmann::json::object();
    if (opts_json && *opts_json) {
        try {
            o = nlohmann::json::parse(opts_json);
            if (!o.is_object()) o = nlohmann::json::object();
        } catch (const std::exception& e) {
            return json_to_cstr({{"ok", false}, {"error",
                std::string("bad opts_json: ") + e.what()}});
        }
    }

    read_opt(o, "browser_path", opts.render.browser_path);
    read_opt(o, "user_agent", opts.render.user_agent);
    read_opt(o, "timeout_ms", opts.render.timeout_ms);
    read_opt(o, "virtual_time_budget_ms", opts.render.virtual_time_budget_ms);
    read_opt(o, "window_width", opts.render.window_width);
    read_opt(o, "window_height", opts.render.window_height);
    read_opt(o, "max_tree_depth", opts.max_tree_depth);
    read_opt(o, "max_text_chars", opts.max_text_chars);
    read_opt(o, "keep_html", opts.keep_raw_html);

    site_parser::ParseResult parsed = site_parser::parse_url(url, opts);
    if (!parsed.ok) {
        return json_to_cstr({{"ok", false}, {"url", url}, {"error", parsed.error}});
    }
    const std::string id = site_parser::Store::instance().put(parsed);

    bool include_text = false, include_structure = false, include_console = true;
    read_opt(o, "include_text", include_text);
    read_opt(o, "include_structure", include_structure);
    read_opt(o, "include_console", include_console);

    nlohmann::json out = parsed.summary_json();
    out["id"] = id;
    out["stored"] = true;
    if (include_text) out["text"] = parsed.text;
    if (include_structure) out["structure"] = parsed.structure;
    if (include_console) {
        out["console"] = nlohmann::json::array();
        for (const auto& m : parsed.console) {
            nlohmann::json c = {{"level", m.level}, {"text", m.text}};
            if (!m.source.empty()) c["source"] = m.source;
            if (m.line > 0) c["line"] = m.line;
            out["console"].push_back(std::move(c));
        }
    }
    return json_to_cstr(out);
}

char* host_site_get(LlamaPluginHost* host, const char* key,
                    const char* opts_json) {
    if (!to_pd(host)) return json_to_cstr({{"ok", false}, {"error", "bad host"}});
    if (!key || !*key) return json_to_cstr({{"ok", false}, {"error", "key is empty"}});

    nlohmann::json o = nlohmann::json::object();
    if (opts_json && *opts_json) {
        try {
            o = nlohmann::json::parse(opts_json);
            if (!o.is_object()) o = nlohmann::json::object();
        } catch (...) {
            // Битые опции — используем значения по умолчанию.
        }
    }
    bool include_text = true, include_structure = false;
    bool include_console = true, include_html = false;
    read_opt(o, "include_text", include_text);
    read_opt(o, "include_structure", include_structure);
    read_opt(o, "include_console", include_console);
    read_opt(o, "include_html", include_html);

    nlohmann::json full = site_parser::Store::instance().get(key);
    if (full.is_null() || !full.is_object()) {
        return json_to_cstr({{"ok", false}, {"error", "not found"}, {"key", key}});
    }
    return json_to_cstr(filter_stored(full, include_text, include_structure,
                                      include_console, include_html));
}

char* host_site_list(LlamaPluginHost* host, int limit) {
    if (!to_pd(host)) return json_to_cstr({{"ok", false}, {"error", "bad host"}});
    const int eff = limit <= 0 ? 100 : limit;
    nlohmann::json items = site_parser::Store::instance().list(eff);
    nlohmann::json out = {{"ok", true},
                          {"count", static_cast<int>(items.size())},
                          {"items", std::move(items)}};
    return json_to_cstr(out);
}

char* host_site_latest(LlamaPluginHost* host) {
    if (!to_pd(host)) return json_to_cstr({{"ok", false}, {"error", "bad host"}});
    nlohmann::json latest = site_parser::Store::instance().latest();
    if (latest.is_null()) {
        return json_to_cstr({{"ok", false}, {"error", "no parsed pages yet"}});
    }
    return json_to_cstr(latest);
}

int host_site_parser_clear(LlamaPluginHost* host) {
    if (!to_pd(host)) return 0;
    site_parser::Store::instance().clear();
    return 1;
}

char* host_web_search(LlamaPluginHost* host, const char* query,
                      const char* opts_json) {
    if (!to_pd(host)) return json_to_cstr({{"ok", false}, {"error", "bad host"}});
    if (!query || !*query) return json_to_cstr({{"ok", false}, {"error", "query is empty"}});

    nlohmann::json o = nlohmann::json::object();
    if (opts_json && *opts_json) {
        try {
            o = nlohmann::json::parse(opts_json);
            if (!o.is_object()) o = nlohmann::json::object();
        } catch (const std::exception& e) {
            return json_to_cstr({{"ok", false}, {"error",
                std::string("bad opts_json: ") + e.what()}});
        }
    }

    agents::AgentContext ctx;
    agents::WebSearchAgent agent;
    if (!agent.initialize(&ctx)) {
        return json_to_cstr({{"ok", false}, {"error", "failed to initialize web search agent"}});
    }

    agents::AgentRequest req("web_search_agent", "search");
    req.with_param("query", std::string(query));
    if (o.contains("provider")) req.with_param("provider", o["provider"]);
    if (o.contains("engine")) req.with_param("engine", o["engine"]);
    if (o.contains("max_results")) req.with_param("max_results", o["max_results"]);
    if (o.contains("api_key")) req.with_param("api_key", o["api_key"]);
    if (o.contains("cx")) req.with_param("cx", o["cx"]);
    if (o.contains("base_url")) req.with_param("base_url", o["base_url"]);

    auto result = agent.execute(req);
    agent.shutdown();

    if (!result.is_ok()) {
        return json_to_cstr({{"ok", false}, {"error", result.message()}});
    }
    nlohmann::json out = result.data();
    // Компактный результат: обрезаем сниппеты и ограничиваем число записей,
    // чтобы не раздувать контекст модели.
    if (out.contains("results") && out["results"].is_array()) {
        nlohmann::json compact = nlohmann::json::array();
        int limit = 8;
        if (o.contains("max_results") && o["max_results"].is_number_integer()) {
            limit = std::max(1, std::min(20, o["max_results"].get<int>()));
        }
        int count = 0;
        for (const auto& r : out["results"]) {
            if (count >= limit) break;
            nlohmann::json item;
            std::string title = r.value("title", "");
            std::string url = r.value("url", "");
            std::string snippet = r.value("snippet", "");
            if (title.size() > 160) title.resize(160);
            if (snippet.size() > 280) snippet.resize(280);
            item["title"] = title;
            item["url"] = url;
            item["snippet"] = snippet;
            compact.push_back(item);
            ++count;
        }
        out["results"] = compact;
        out["count"] = static_cast<int>(compact.size());
    }
    out["ok"] = true;
    return json_to_cstr(out);
}

// --- Интерактивный браузер (browser_open/run/close) ---
// Реализация — plugin_browser.cpp (CDP over pipe). Хендл принадлежит плагину:
// он обязан вызвать browser_close до выгрузки библиотеки.

void* host_browser_open(LlamaPluginHost* host, const char* url,
                        const char* opts_json) {
    if (!to_pd(host)) return nullptr;
    auto session = std::make_unique<plugin::BrowserSession>();
    std::string error;
    if (!session->open(url ? url : "", opts_json ? opts_json : "", &error)) {
        std::cerr << "[PluginManager] browser_open failed: " << error
                  << std::endl;
        return nullptr;
    }
    return session.release();
}

char* host_browser_run(LlamaPluginHost* host, void* handle,
                       const char* script_json, int timeout_ms) {
    (void)host;
    if (!handle) {
        return strdup("{\"ok\":false,\"error\":\"bad browser handle\"}");
    }
    auto* session = static_cast<plugin::BrowserSession*>(handle);
    return strdup(
        session->run(script_json ? script_json : "[]", timeout_ms).c_str());
}

void host_browser_close(LlamaPluginHost* host, void* handle) {
    (void)host;
    if (!handle) return;
    auto* session = static_cast<plugin::BrowserSession*>(handle);
    session->close();
    delete session;
}

int host_chat_send_message(LlamaPluginHost* host, const char* message) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !message) return 0;
    auto* ci = pd->manager->subsystems.chat_interface;
    if (!ci) return 0;
    return ci->submit_message(message) ? 1 : 0;
}

int host_chat_add_message(LlamaPluginHost* host, const char* role, const char* content) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !content) return 0;
    auto* ci = pd->manager->subsystems.chat_interface;
    if (!ci) return 0;
    const std::string r = role ? role : "";
    if (r == "assistant") {
        ci->add_assistant_message(content);
    } else {
        ci->add_user_message(content);
    }
    return 1;
}

int host_chat_inject_history(LlamaPluginHost* host, const char* history_json) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !history_json || !*history_json) return 0;
    auto* ci = pd->manager->subsystems.chat_interface;
    if (!ci) return 0;

    return ci->inject_history(std::string(history_json)) ? 1 : 0;
}

void host_chat_scroll_to_bottom(LlamaPluginHost* host) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager) return;
    auto* ci = pd->manager->subsystems.chat_interface;
    if (!ci) return;
    ci->scroll_to_bottom();
}

namespace {

/* Роль по умолчанию для запросов без явной модели.
 *
 * default_role хранится в профиле, но раньше никем не читался: плагин, не
 * указавший модель, уходил в legacy-подключение, даже когда реестр ролей
 * настроен. Возвращаем кандидата, только если он реально есть в реестре,
 * чтобы пустой запрос не превратился в ошибку маршрута. */
std::string default_routing_role(core::Settings* settings) {
    if (!settings) return {};
    const auto& routing = settings->model_routing();
    if (!routing.enabled) return {};
    const std::string candidate =
        routing.default_role.empty() ? "session" : routing.default_role;
    for (const auto& role : routing.roles) {
        if (role.name == candidate) return candidate;
    }
    for (const auto& model : routing.models) {
        if (model.name == candidate) return candidate;
    }
    return {};
}

/* Разрешён ли маршрут сейчас.
 *
 * Галочка «Enable cloud provider» выключена = ходим только на локальный
 * сервер. Реестр ролей живёт в окне облачных сервисов и может указывать на
 * удалённую модель; без этой проверки news_rewriter получал deepseek-flash
 * при снятом чекбоксе. Loopback-endpoint'ы (локальный OpenAI-совместимый
 * прокси) не считаются облаком и работают всегда. */
bool route_is_allowed(const core::Settings* settings,
                      const core::ModelRouteTarget& route) {
    if (!route.found || !settings) return false;
    if (settings->cloud_provider().enabled) return true;
    return core::url_is_loopback(route.endpoint_url);
}


} // namespace

int host_llm_is_connected(LlamaPluginHost* host) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager) return 0;

    // Локальный сервер здоров — LLM доступен.
    auto* li = pd->manager->subsystems.llama_interface;
    if (li && li->is_server_healthy()) return 1;

    // Локальный сервер недоступен — проверяем облачного провайдера
    // (те же условия, что и в host_llm_complete_local_or_cloud).
    auto* settings = pd->manager->subsystems.settings;
    if (settings) {
        // Реестр ролей: запрос без явной модели обслуживает роль по
        // умолчанию, и её ключ может лежать в отдельном слоте.
        const std::string role = default_routing_role(settings);
        if (!role.empty() &&
            route_is_allowed(settings,
                             core::resolve_model_route(*settings, role))) {
            return 1;
        }

        const auto& cp = settings->cloud_provider();
        if (cp.enabled && !cp.model_id.empty()) {
            const std::string key_name =
                core::EnvManager::cloud_provider_api_key_name(cp.provider_name, cp.endpoint_url);
            const std::string api_key =
                core::EnvManager::read_key(key_name, settings->get_profiles_directory());
            if (!api_key.empty()) return 1;
        }
    }
    return 0;
}

namespace {

/* Разбор одной части контента OpenAI-формата: текстовая или изображение.
 *
 * Нераспознанный тип — ОШИБКА, а не пропуск. Соблазн «выбросить непонятную
 * часть и продолжить» выглядит терпимостью, но даёт худший из возможных
 * исходов: ход уходит модели без картинки, провайдер отвечает «не вижу
 * изображения», и причину ищут в модели — а она тут исправна. Отказ же
 * виден вызывающему сразу и называет роль и тип.
 *
 * Поддерживаются ровно два вида, потому что ровно два умеет OpenAI-формат
 * в реплике пользователя: {"type":"text","text":…} и
 * {"type":"image_url","image_url":{"url":…}}. */
bool parse_content_part(const nlohmann::json& part,
                        std::string& text_out,
                        std::vector<core::ImagePart>& images_out,
                        std::string& error) {
    using nlohmann::json;
    if (!part.is_object()) {
        error = "content part is not an object";
        return false;
    }
    const std::string type = part.value("type", "");
    if (type == "text") {
        if (!part.contains("text") || !part["text"].is_string()) {
            error = "text part without text";
            return false;
        }
        /* Склейка, а не присваивание: реплика может содержать НЕСКОЛЬКО
         * текстовых частей (провайдеры, разбивающие ответ на куски, так и
         * делают), и `=` тихо выбросил бы все, кроме последней. Потеря при
         * этом не видна нигде: запрос уходит, модель отвечает, и только
         * сравнение с исходником показало бы, что половина текста пропала. */
        if (!text_out.empty()) text_out += "\n";
        text_out += part["text"].get<std::string>();
        return true;
    }
    if (type == "image_url") {
        /* Проверка «есть image_url» — ДО проверки на объект: иначе вторая
         * поддерживаемая форма (строка) отбраковывалась бы первой, и
         * проверка на is_string() ниже была бы мёртвой. Это и был дефект,
         * найденный тестом: страж стоял до, а не после. */
        if (!part.contains("image_url")) {
            error = "image_url part without image_url";
            return false;
        }
        /* Две формы, и обе приходят от живых провайдеров: {"url": "…"} —
         * OpenAI, и просто строка — так пишут некоторые шлюзы. Принимаем
         * обе, потому что отвергнутая картинка не «откажет в поддержке», а
         * молча доедет до модели как её отсутствие. */
        const json& iu = part["image_url"];
        core::ImagePart img;
        if (iu.is_object() && iu.contains("url") && iu["url"].is_string()) {
            img.url = iu["url"].get<std::string>();
        } else if (iu.is_string()) {
            img.url = iu.get<std::string>();
        } else {
            error = "image_url part without url";
            return false;
        }
        if (img.url.empty()) {
            error = "image_url part without url";
            return false;
        }
        if (iu.contains("media_type") && iu["media_type"].is_string()) {
            img.media_type = iu["media_type"].get<std::string>();
        }
        images_out.push_back(std::move(img));
        return true;
    }
    error = "unknown content part type: " + type;
    return false;
}

/* Разбор messages_json в сообщения для провайдера.
 *
 * Один разбор на оба вызова хоста (llm_chat_messages и llm_chat_stream):
 * раскладка JSON-массива роли одна, и две копии разбора разошлись бы при
 * первом же новом поле — то есть один и тот же ход агента ушёл бы в
 * модель с разной историей в зависимости от того, блокирующий путь или
 * стриминговый. */
bool parse_messages_json_impl(const char* messages_json,
                              std::vector<core::ChatMessage>& out,
                              std::string& error) {
    using nlohmann::json;
    if (!messages_json) {
        error = "messages_json is null";
        return false;
    }
    try {
        const json parsed = json::parse(messages_json);
        if (!parsed.is_array()) {
            error = "messages_json is not an array";
            return false;
        }
        for (const auto& m : parsed) {
            if (!m.is_object()) continue;
            const std::string role = m.value("role", "");
            core::MessageRole mr;
            if (role == "assistant")      mr = core::MessageRole::Assistant;
            else if (role == "system")    mr = core::MessageRole::System;
            else if (role == "tool")      mr = core::MessageRole::Tool;
            else                          mr = core::MessageRole::User;

            core::ChatMessage msg(mr, "");
            /* И14.7: reasoning_content — «размышление» ассистента. На
             * локальном пути поле игнорируется, на облачном уходит провайдеру
             * (build_completion_body). Отсутствие ключа — пустая строка. */
            msg.reasoning = m.value("reasoning_content", "");
            const json& content = m.contains("content") ? m["content"] : json();

            /* Строка — исторический формат и сегодняшний для всего, кроме
             * вложений. Массив — OpenAI-формат с частями. */
            if (content.is_string()) {
                msg.content = content.get<std::string>();
            } else if (content.is_array()) {
                for (const auto& part : content) {
                    if (!parse_content_part(part, msg.content, msg.images,
                                            error)) {
                        /* Ошибка называет роль: без неё «unknown content
                         * part type» не говорит, чей это ход, а ходов в
                         * запросе десятки. */
                        error = "role=" + role + ": " + error;
                        return false;
                    }
                }
            } else if (!content.is_null()) {
                error = "content is neither a string nor an array";
                return false;
            }
            /* И14.7: tool_call_id (role="tool") и tool_calls (assistant) —
             * структурированная история вызовов. */
            msg.tool_call_id = m.value("tool_call_id", "");
            if (m.contains("tool_calls") && m["tool_calls"].is_array()) {
                for (const auto& c : m["tool_calls"]) {
                    if (!c.is_object()) continue;
                    core::ToolCall call;
                    call.id = c.value("id", "");
                    call.type = c.value("type", "function");
                    if (c.contains("function") && c["function"].is_object()) {
                        call.name = c["function"].value("name", "");
                        call.arguments = c["function"].value("arguments", "");
                    }
                    if (!call.name.empty())
                        msg.tool_calls.push_back(std::move(call));
                }
            }
            out.push_back(std::move(msg));
        }
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    } catch (...) {
        error = "unknown exception";
        return false;
    }
    if (out.empty()) {
        error = "messages_json is empty";
        return false;
    }
    return true;
}

} // namespace

namespace {

/*
 * Реестр живых потоков стриминга: user_data плагина → флаг отмены (И6.6).
 *
 * Ключ — тот самый user_data, который плагин передал в llm_chat_stream.
 * Отдельный идентификатор заводить нельзя: второй источник ключей разошёлся
 * бы с первым, и отмена отменяла бы не тот поток — молча и необратимо.
 *
 * Запись снимается на закрытии потока, а не по таймауту: иначе реестр рос бы
 * на каждом ходе, и «отмена» спустя время ругалась бы на живой-живой поток,
 * которого уже нет. Мусор в реестре безвреден (отмена чужого handle — не
 * ошибка, а гонка), но растущий реестр — это уже утечка.
 */
std::mutex g_streams_mutex;
std::map<void*, std::shared_ptr<core::StreamCancel>> g_streams;

void register_stream(void* handle, std::shared_ptr<core::StreamCancel> cancel)
{
    if (!handle || !cancel) return;
    std::lock_guard<std::mutex> lk(g_streams_mutex);
    g_streams[handle] = std::move(cancel);
}

void unregister_stream(void* handle)
{
    if (!handle) return;
    std::lock_guard<std::mutex> lk(g_streams_mutex);
    g_streams.erase(handle);
}

core::StreamCancel* find_stream(void* handle)
{
    if (!handle) return nullptr;
    std::lock_guard<std::mutex> lk(g_streams_mutex);
    const auto it = g_streams.find(handle);
    return it == g_streams.end() ? nullptr : it->second.get();
}

/* Настроен ли облачный провайдер — тогда локальный сервер не трогаем.
 * Правило одно на оба вызова: блокирующий и стриминговый пути обязаны
 * выбирать провайдера одинаково, иначе один и тот же ход агента то уходил
 * бы в облако, то на локальную модель. */
bool cloud_is_configured(core::Settings* settings) {
    if (!settings) return false;
    const auto& cp = settings->cloud_provider();
    return cp.enabled && !cp.model_id.empty();
}

/* Грубая оценка prompt-токенов для строки состояния. Провайдеры (особенно
 * локальный llama-server и часть OpenAI-совместимых облаков) часто не
 * присылают usage в streaming-режиме. Без этой оценки счётчик prompt в
 * строке состояния агента оставался нулевым, хотя контекст реально рос.
 * Точность здесь не важна: это индикатор, а не биллинг. */
int estimate_prompt_tokens(const core::ChatCompletionRequest& req) {
    long long chars = 0;
    for (const auto& m : req.messages) {
        chars += static_cast<long long>(m.content.size());
        chars += static_cast<long long>(m.reasoning.size());
        for (const auto& c : m.tool_calls) {
            chars += static_cast<long long>(c.name.size()) +
                     static_cast<long long>(c.arguments.size());
        }
    }
    for (const auto& t : req.tools) {
        chars += static_cast<long long>(t.name.size()) +
                 static_cast<long long>(t.description.size());
        if (!t.parameters.is_null()) {
            chars += static_cast<long long>(t.parameters.dump().size());
        }
    }
    if (chars <= 0) return 0;
    return static_cast<int>(std::max<long long>(1, chars / 3.5));
}

/* Ключ облачного провайдера из окружения/профилей. Пусто — запрос в
 * облако уйдёт без авторизации и упадёт. */
std::string cloud_api_key(core::Settings* settings) {
    if (!cloud_is_configured(settings)) return std::string();
    const auto& cp = settings->cloud_provider();
    const std::string key_name =
        core::EnvManager::cloud_provider_api_key_name(cp.provider_name, cp.endpoint_url);
    return core::EnvManager::read_key(key_name, settings->get_profiles_directory());
}

/* Единая точка выбора облака для не-стриминговых путей.
 *
 * Роль по умолчанию реестра важнее legacy-подключения — ровно как в
 * llm_chat_stream. Иначе один и тот же ход агента уходил бы в разные места:
 * потоковый через роль, блокирующий через пустой cloud_provider.model_id. */
struct EffectiveCloud {
    std::string endpoint;
    std::string api_key;
    std::string model_id;
    int timeout_ms = 60000;
    int max_output_tokens = 0;
    float temperature = -1.0f;
    float top_p = -1.0f;
    bool from_route = false;
};

EffectiveCloud effective_cloud(core::Settings* settings) {
    EffectiveCloud out;
    if (!settings) return out;

    const auto& cp = settings->cloud_provider();
    /* Выключенный облачный провайдер не должен подставляться даже как
     * fallback: иначе при недоступном локальном сервере запрос всё равно
     * уходил бы в облако при снятой галочке. */
    if (cp.enabled) {
        out.endpoint = cp.endpoint_url;
        out.model_id = cp.model_id;
        out.timeout_ms = cp.timeout_ms;
        out.max_output_tokens = cp.max_output_tokens;
        out.temperature = cp.temperature;
        out.top_p = cp.top_p;
        out.api_key = core::EnvManager::read_key(
            core::EnvManager::cloud_provider_api_key_name(cp.provider_name,
                                                          cp.endpoint_url),
            settings->get_profiles_directory());
    }

    const std::string role = default_routing_role(settings);
    if (!role.empty()) {
        const core::ModelRouteTarget route =
            core::resolve_model_route(*settings, role);
        if (route_is_allowed(settings, route)) {
            out.endpoint = route.endpoint_url;
            out.api_key = route.api_key;
            out.model_id = route.model_id;
            out.timeout_ms = route.timeout_ms;
            out.max_output_tokens = route.max_output;
            /* Sampling чужой модели не подставляем: у неё свой дефолт. */
            out.temperature = -1.0f;
            out.top_p = -1.0f;
            out.from_route = true;
        }
    }
    return out;
}

/* Один инструмент из request_json → ToolSpec.
 *
 * Форма — ровно та, что build_chat_body уводит в тело запроса
 * (llama_interface_impl.cpp:123), то есть OpenAI-совместимая:
 * {"type":"function","function":{name, description, parameters}}.
 * Строгая, как остальной разбор: неизвестный `type`, не-объект
 * `function` или отсутствие `name` — ошибка плагина, а не повод
 * отправить серверу инструмент без имени.
 *
 * Короткая форма {"name":…} принимается: провайдеры её принимают тоже,
 * и принимать её бесплатно — не вводить у плагина второй формат, который
 * придётся поддерживать вечно. */
static bool parse_tool_spec(const nlohmann::json& entry, core::ToolSpec& out,
                            std::string& error) {
    using nlohmann::json;
    if (!entry.is_object()) {
        error = "tools: элемент не объект";
        return false;
    }
    const json& fn = entry.contains("function") ? entry["function"] : entry;
    if (!fn.is_object()) {
        error = "tools: function не объект";
        return false;
    }
    if (!fn.contains("name") || !fn["name"].is_string() ||
        fn["name"].get<std::string>().empty()) {
        error = "tools: нет имени инструмента";
        return false;
    }
    if (entry.contains("type") && entry["type"].is_string()) {
        out.type = entry["type"].get<std::string>();
    }
    out.name = fn["name"].get<std::string>();
    if (fn.contains("description") && fn["description"].is_string()) {
        out.description = fn["description"].get<std::string>();
    }
    if (fn.contains("parameters")) {
        /* parameters — СХЕМА, а не значение: любой JSON здесь допустим,
         * и проверять его нечем. Отсутствующее поле оставляет null, а
         * build_chat_body подставит пустой объект сам. */
        out.parameters = fn["parameters"];
    }
    return true;
}

/* Параметры генерации из request_json.
 *
 * Отсутствующее поле — «как у llm_chat_messages», а не значение по
 * умолчанию отсюда: иначе блокирующий и стриминговый пути считались бы
 * по-разному, и сравнение их событий (И6.9) теряло бы смысл.
 * max_tokens <= 0 не пишется вовсе — локальный сервер истолковал бы ноль
 * как «не сгенерировать ничего», и ход вышел бы пустым.
 *
 * Мусор в request_json — ошибка плагина, и она возвращается вызывающему,
 * а не заменяется молча значениями по умолчанию: иначе модель получила
 * бы чужую температуру, и никто бы об этом не узнал.
 *
 * И12.2. Кроме генерации разбираются `tools`, `tool_choice` и
 * `response_format`. До этой задачи apply_request_json их молча
 * выбрасывал, а сериализация в тело запроса и разбор ответа в
 * llm_stream_bridge уже были — то есть нативный вызов был полностью
 * разобран со стороны ответа и полностью недоступен со стороны запроса,
 * и ничто об этом не говорило.
 *
 * `tool_choice` без `tools` ИГНОРИРУЕТСЯ, а не отвергается: сервер без
 * tools отверг бы такой запрос (400), то есть целиком отключил бы
 * генерацию из-за поля, которое плагин послал вместе с пустым списком. */
static bool apply_request_json(const char* request_json, core::ChatCompletionRequest& req,
                               std::string& error) {
    if (!request_json || !*request_json) return true;
    using nlohmann::json;
    try {
        const json parsed = json::parse(request_json);
        if (!parsed.is_object()) {
            error = "request_json is not an object";
            return false;
        }
        /* И12.7. `grammar` — GBNF-грамматика ограниченной выборки. Поле
         * существовало в ChatCompletionRequest и уходило в тело запроса
         * (llama_interface_impl.cpp), то есть нижняя половина пути была
         * готова, а плагин до неё дотянуться не мог: apply_request_json
         * разбирал перечисленные поля и молча выбрасывал остальные. И то же
         * было с `tools` до И12.2 — нативный вызов был полностью разобран со
         * стороны ответа и полностью недоступен со стороны запроса.
         *
         * Пустая строка означает «не ограничивать» и не пишется: поле,
         * равное пустой строке, сервер истолковал бы как грамматику, которая
         * не описывает ничего. */
        if (parsed.contains("grammar") && parsed["grammar"].is_string()) {
            const std::string g = parsed["grammar"].get<std::string>();
            if (!g.empty()) req.grammar = g;
        }
        if (parsed.contains("max_tokens") && parsed["max_tokens"].is_number_integer()) {
            const int v = parsed["max_tokens"].get<int>();
            if (v > 0) req.max_tokens = v;
        }
        if (parsed.contains("temperature") && parsed["temperature"].is_number()) {
            req.temperature = parsed["temperature"].get<float>();
        }
        if (parsed.contains("top_p") && parsed["top_p"].is_number()) {
            req.top_p = parsed["top_p"].get<float>();
        }
        if (parsed.contains("top_k") && parsed["top_k"].is_number_integer()) {
            req.top_k = parsed["top_k"].get<int>();
        }
        if (parsed.contains("stop") && parsed["stop"].is_array()) {
            req.stop.clear();
            for (const auto& s : parsed["stop"]) {
                if (s.is_string()) req.stop.push_back(s.get<std::string>());
            }
        }
        if (parsed.contains("tools")) {
            if (!parsed["tools"].is_array()) {
                error = "tools is not an array";
                return false;
            }
            req.tools.clear();
            for (const auto& entry : parsed["tools"]) {
                core::ToolSpec spec;
                if (!parse_tool_spec(entry, spec, error)) return false;
                req.tools.push_back(std::move(spec));
            }
        }
        /* Мусор в tool_choice без tools не трогаем: см. шапку. С мусором
         * при непустых tools — отказ, потому что серверу это уйдёт. */
        if (!req.tools.empty() && parsed.contains("tool_choice")) {
            if (!parsed["tool_choice"].is_string()) {
                error = "tool_choice is not a string";
                return false;
            }
            req.tool_choice = parsed["tool_choice"].get<std::string>();
        }
        if (parsed.contains("response_format")) {
            const json& rf = parsed["response_format"];
            if (!rf.is_object() || !rf.contains("type") || !rf["type"].is_string()) {
                error = "response_format has no type";
                return false;
            }
            req.response_format.type = rf["type"].get<std::string>();
            if (rf.contains("json_schema")) {
                req.response_format.schema = rf["json_schema"];
            }
        }
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    } catch (...) {
        error = "unknown exception";
        return false;
    }
    return true;
}

// Если локальный сервер недоступен — пробуем облачного провайдера.
// system_prompt — явная роль/инструкции (промпт-роль). Передаётся как системное
// сообщение РОВНО ОДИН раз; плагин шлёт его один раз на обход, а не дублирует в
// каждом item-запросе. Пустой system_prompt == старое поведение (llm_complete).
// force_cloud — пропустить локальный сервер и сразу идти в облако (когда агент
// работает с облачной моделью и не должен фоллбэкить на локальную).
int host_llm_complete_local_or_cloud(LlamaPluginHost* host, PluginHostData* pd,
                                     const std::string& system_prompt,
                                     const char* prompt, char** out_response,
                                     bool force_cloud = false) {
    auto* li = pd->manager->subsystems.llama_interface;

    if (!force_cloud && li && li->is_server_healthy()) {
        try {
            core::ChatCompletionRequest req;
            req.model = "local";
            if (!system_prompt.empty())
                req.messages.emplace_back(core::MessageRole::System, system_prompt);
            req.messages.emplace_back(core::MessageRole::User, prompt);
            req.stream = false;
            auto future = li->create_chat_completion_async(req);
            auto response = future.get();
            if (!response.choices.empty() &&
                !response.choices[0].message.content.empty()) {
                *out_response = strdup(response.choices[0].message.content.c_str());
                return 1;
            }
        } catch (...) {
            // Локальный сервер упал во время запроса — пробуем облако.
        }
    }

    auto* settings = pd->manager->subsystems.settings;
    if (!settings) return 0;
    const EffectiveCloud cloud = effective_cloud(settings);
    if (cloud.api_key.empty() && !cloud.from_route) {
        host_log(host, LLAMA_LOG_WARNING,
                 "cloud fallback: API key not set for cloud provider");
        return 0;
    }
    if (cloud.model_id.empty()) {
        host_log(host, LLAMA_LOG_WARNING,
                 "cloud fallback: cloud model is not selected");
        return 0;
    }

    core::OpenRouterClient client(cloud.api_key);
    client.set_timeout(cloud.timeout_ms);
    if (!cloud.endpoint.empty()) client.set_base_url(cloud.endpoint);

    core::OpenRouterRequestParams params;
    params.model = cloud.model_id;
    params.max_tokens = cloud.max_output_tokens > 0 ? cloud.max_output_tokens : std::max(settings->chat().max_tokens, 8192);
    params.temperature = cloud.temperature;
    params.top_p = cloud.top_p;
    params.stream = false;

    if (!system_prompt.empty()) {
        // Явная роль от плагина (промпт-роль) — приоритет над системным
        // промптом чата хоста, чтобы не дублировать два системных сообщения.
        core::OpenRouterRequestParams::Message sys;
        sys.role = "system";
        sys.content = system_prompt;
        params.messages.push_back(std::move(sys));
    } else if (!settings->chat().default_system_prompt.empty()) {
        // Совместимость: старое поведение llm_complete без явной роли.
        core::OpenRouterRequestParams::Message sys;
        sys.role = "system";
        sys.content = settings->chat().default_system_prompt;
        params.messages.push_back(std::move(sys));
    }
    core::OpenRouterRequestParams::Message user;
    user.role = "user";
    user.content = prompt;
    params.messages.push_back(std::move(user));

    try {
        auto response = client.complete(params);
        if (response.success && !response.content.empty()) {
            *out_response = strdup(response.content.c_str());
            return 1;
        }
        if (!response.error.empty()) {
            host_log(host, LLAMA_LOG_WARNING,
                      ("cloud fallback failed: " + response.error).c_str());
            // Передаём текст ошибки плагину (через out_response даже при
            // неудаче), чтобы он мог отличить rate-limit от транзиентного сбоя
            // и сделать длинный backoff вместо агрессивного ретрая.
            *out_response = strdup(response.error.c_str());
        }
    } catch (const std::exception& e) {
        host_log(host, LLAMA_LOG_WARNING,
                  ("cloud fallback failed: " + std::string(e.what())).c_str());
        *out_response = strdup(e.what());
    }
    return 0;
}

} // namespace

int host_llm_complete(LlamaPluginHost* host, const char* prompt, char** out_response) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !prompt || !out_response) return 0;

    auto* settings = pd->manager->subsystems.settings;
    const bool force_cloud = cloud_is_configured(settings);

    return host_llm_complete_local_or_cloud(host, pd, std::string(), prompt, out_response, force_cloud);
}

int host_llm_complete_ex(LlamaPluginHost* host, const char* system_prompt,
                         const char* user_prompt, char** out_response) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !user_prompt || !out_response) return 0;

    // Если облачный провайдер настроен — отправляем запрос напрямую в облако,
    // чтобы модель получила system_prompt с описанием инструментов агента,
    // а не шла через локальный сервер (который может не поддерживать протокол).
    auto* settings = pd->manager->subsystems.settings;
    const bool force_cloud = cloud_is_configured(settings);

    return host_llm_complete_local_or_cloud(
        host, pd, system_prompt ? std::string(system_prompt) : std::string(),
        user_prompt, out_response, force_cloud);
}


/*
 * host_llm_chat_messages — multi-turn chat completion.
 *
 * messages_json: JSON-массив [{"role":"system"|"user"|"assistant","content":"..."}].
 * Возвращает malloc'd JSON:
 *   {"ok":1,"content":"...","finish_reason":"stop","prompt_tokens":N,"completion_tokens":N}
 * или nullptr при ошибке.
 *
 * Локальный путь: parse → ChatCompletionRequest → create_chat_completion_async
 *   → response.usage (usage поле уже парсится в llama_interface_impl.cpp).
 * Облачный путь: parse → OpenRouterRequestParams.messages → complete()
 *   → resp.prompt_tokens/completion_tokens.
 *
 * Разбор messages, выбор провайдера и ключ облака — общие функции с
 * host_llm_chat_stream. Блокирующий и стриминговый пути обязаны вести себя
 * одинаково: иначе один и тот же ход агента ушёл бы то в облако, то на
 * локальную модель, а сравнение их событий (И6.9) проверяло бы разные вещи.
 */
char* host_llm_chat_messages(LlamaPluginHost* host, const char* system_prompt,
                             const char* messages_json) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !messages_json) return nullptr;

    std::vector<core::ChatMessage> msgs;
    std::string parse_error;
    if (!parse_messages_json_impl(messages_json, msgs, parse_error)) {
        std::cerr << "[llm_chat_messages] JSON parse error: " << parse_error << std::endl;
        return nullptr;
    }

    auto* li = pd->manager->subsystems.llama_interface;
    auto* settings = pd->manager->subsystems.settings;

    const bool force_cloud = cloud_is_configured(settings);

    int prompt_tokens = 0;
    int completion_tokens = 0;
    std::string content;
    std::string finish_reason = "stop";
    bool ok = false;

    /* --- Локальный сервер --- */
    if (!force_cloud && li && li->is_server_healthy()) {
        try {
            core::ChatCompletionRequest req;
            req.model = "local";
            req.stream = false;
            if (system_prompt && system_prompt[0])
                req.messages.emplace_back(core::MessageRole::System, system_prompt);
            for (const auto& m : msgs) req.messages.push_back(m);
            auto future = li->create_chat_completion_async(req);
            auto response = future.get();
            std::cerr << "[llm_chat_messages] LOCAL model=" << response.model
                      << " choices=" << response.choices.size()
                      << " finish=" << (response.choices.empty() ? "" : response.choices[0].finish_reason)
                      << " content_len=" << (response.choices.empty() ? 0 : (int)response.choices[0].message.content.size())
                      << " usage=" << (response.usage.is_object() ? response.usage.dump() : "none")
                      << std::endl;
            if (!response.choices.empty()) {
                content = response.choices[0].message.content;
                finish_reason = response.choices[0].finish_reason.empty()
                    ? "stop" : response.choices[0].finish_reason;
                ok = !content.empty() || finish_reason == "stop";
                if (response.usage.is_object()) {
                    prompt_tokens = response.usage.value("prompt_tokens", 0);
                    completion_tokens = response.usage.value("completion_tokens", 0);
                }
            }
        } catch (const std::exception& e) {
            std::cerr << "[llm_chat_messages] LOCAL exception: " << e.what() << std::endl;
            ok = false;
        }
    }
    if (!ok && settings) {
        const EffectiveCloud cloud = effective_cloud(settings);
        if ((!cloud.api_key.empty() || cloud.from_route) &&
            !cloud.model_id.empty()) {
                core::OpenRouterClient client(cloud.api_key);
                client.set_timeout(cloud.timeout_ms);
                if (!cloud.endpoint.empty()) client.set_base_url(cloud.endpoint);

                core::OpenRouterRequestParams params;
                params.model = cloud.model_id;
                params.max_tokens = cloud.max_output_tokens > 0 ? cloud.max_output_tokens : std::max(settings->chat().max_tokens, 8192);
                params.temperature = cloud.temperature;
                params.top_p = cloud.top_p;
                params.stream = false;

                if (system_prompt && system_prompt[0]) {
                    core::OpenRouterRequestParams::Message sys;
                    sys.role = "system";
                    sys.content = system_prompt;
                    params.messages.push_back(std::move(sys));
                }
                for (const auto& m : msgs) {
                    core::OpenRouterRequestParams::Message out;
                    switch (m.role) {
                        case core::MessageRole::Assistant: out.role = "assistant"; break;
                        case core::MessageRole::System:   out.role = "system";   break;
                        case core::MessageRole::Tool:     out.role = "tool";     break;
                        default:                          out.role = "user";     break;
                    }
                    out.content = m.content;
                    /* И14.7: размышление ассистента — в облачный запрос. */
                    out.reasoning = m.reasoning;
                    /* И14.7: структурированные вызовы и привязка результата. */
                    out.tool_call_id = m.tool_call_id;
                    for (const auto& c : m.tool_calls) {
                        out.tool_calls.push_back({c.id, c.name, c.arguments});
                    }
                    /* Изображения переезжают вместе с репликой: без них
                     * облачный путь молча терял бы то, что локальный уже
                     * умеет, — и один и тот же ход агента выглядел бы
                     * рабочим на локальной модели и «слепым» в облаке. */
                    out.images = m.images;
                    params.messages.push_back(std::move(out));
                }

                try {
                    auto response = client.complete(params);
                    std::cerr << "[llm_chat_messages] CLOUD success=" << response.success
                              << " model=" << response.model
                              << " content_len=" << response.content.size()
                              << " finish=" << response.finish_reason
                              << " error=" << response.error
                              << std::endl;
                    if (response.success && !response.content.empty()) {
                        content = response.content;
                        finish_reason = response.finish_reason.empty()
                            ? "stop" : response.finish_reason;
                        prompt_tokens = response.prompt_tokens;
                        completion_tokens = response.completion_tokens;
                        ok = true;
                    } else if (!response.error.empty()) {
                        content = response.error;
                        finish_reason = "error";
                    }
                } catch (...) {}
            }
    }

    if (!ok) {
        /* Ошибка: возвращаем JSON с текстом ошибки вместо nullptr, чтобы
         * плагин (wp_coder) мог определить тип (429/5xx/timeout) и ретраить. */
        nlohmann::json err;
        err["ok"] = 0;
        err["error"] = content.empty() ? "LLM-вызов не удался" : content;
        std::string e = plugin::dump_json_safe(err);
        return strdup(e.c_str());
    }

    nlohmann::json out;
    out["ok"] = 1;
    out["content"] = content;
    out["finish_reason"] = finish_reason;
    out["prompt_tokens"] = prompt_tokens;
    out["completion_tokens"] = completion_tokens;
    std::string s = plugin::dump_json_safe(out);
    return strdup(s.c_str());
}

/*
 * host_llm_chat_stream — то же, что host_llm_chat_messages, но дельты
 * приходят по мере поступления.
 *
 * Локальный путь: create_chat_completion_streaming отдаёт сырой JSON чанка,
 * раскладку делает StreamBridge. Облачный путь: OpenRouterClient сам вытащил
 * токен из delta.content и отдаёт готовые куски, поэтому там bridge только
 * копит и закрывает поток.
 *
 * Что bridge не умеет и почему это не порча: облачный клиент отдаёт только
 * delta.content — «размышление» и нативные вызовы инструментов через него
 * не проходят. Для сегодняшнего протокола плагина (блок вызова пишется
 * текстом) этого хватает, а нативный вызов — это И6.2/И12.2.
 *
 * on_done вызывается ровно один раз: локальный путь зовёт колбэк потока
 * всегда, облачный зовёт его и при успехе, и при ошибке, но при отказе
 * запустить поток мы возвращаем 0 и on_done не зовём вовсе — иначе плагин
 * получил бы два закрытия на один вызов.
 */
int host_llm_chat_stream(LlamaPluginHost* host, const char* system_prompt,
                         const char* messages_json, const char* request_json,
                         void* user_data,
                         void (*on_delta)(void*, const char*, int),
                         void (*on_tool_delta)(void*, const char*, const char*, const char*),
                         void (*on_done)(void*, const char*)) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !messages_json) return 0;
    if (!on_delta || !on_done) return 0;

    std::vector<core::ChatMessage> msgs;
    std::string error;
    if (!parse_messages_json_impl(messages_json, msgs, error)) {
        std::cerr << "[llm_chat_stream] JSON parse error: " << error << std::endl;
        return 0;
    }

    auto* li = pd->manager->subsystems.llama_interface;
    auto* settings = pd->manager->subsystems.settings;
    const bool force_cloud = cloud_is_configured(settings);

    /* R2: необязательный "model" в request_json — роль или имя из реестра
     * Settings::model_routing(). Пусто = обычная модель сессии.
     *
     * Разбирается ДО выбора локального пути: маршрут может указывать на
     * облако, и тогда локальный сервер нельзя предпочесть. */
    std::string requested_model;
    bool agent_mode = false;
    if (request_json && request_json[0]) {
        const nlohmann::json req = nlohmann::json::parse(
            request_json, nullptr, /*allow_exceptions=*/false);
        if (!req.is_discarded() && req.is_object()) {
            if (req.contains("model") && req["model"].is_string()) {
                requested_model = req["model"].get<std::string>();
            }
            if (req.contains("agent") && req["agent"].is_boolean()) {
                agent_mode = req["agent"].get<bool>();
            }
        }
    }
    /* Пустая модель при включённом реестре = роль по умолчанию
     * (default_role, обычно session). Иначе настроенный реестр не работал
     * бы для плагинов, которые модель не указывают вовсе. */
    if (requested_model.empty()) {
        requested_model = default_routing_role(settings);
    }
    core::ModelRouteTarget route =
        settings ? core::resolve_model_route(*settings, requested_model)
                 : core::ModelRouteTarget();
    if (settings && !settings->cloud_provider().enabled &&
        !(route.found && core::url_is_loopback(route.endpoint_url))) {
        /* Облачный провайдер выключен галочкой. Реестр ролей применяем только
         * к loopback-моделям; облачную (или битую) роль игнорируем, иначе
         * снятый чекбокс ничего не менял для агентов, а ошибка чужого реестра
         * блокировала бы локальный ход. */
        if (route.found || !route.error.empty()) {
            std::cerr << "[llm_chat_stream] ignoring role '" << requested_model
                      << "' (cloud provider is disabled); using the local model"
                      << std::endl;
        }
        route = core::ModelRouteTarget();
    }
    if (!route.error.empty()) {
        /* Не подставляем модель сессии: плагин просил конкретную, и тихая
         * подмена была бы неотличима от исполнения просьбы. */
        std::cerr << "[llm_chat_stream] model route error: " << route.error
                  << std::endl;
        return 0;
    }
    if (route.found) {
        std::cerr << "[llm_chat_stream] route " << route.model_name << " -> "
                  << route.provider << "/" << route.model_id << std::endl;
    }

    /* Ошибки конфигурации (нечитаемый request_json) — до запуска потока:
     * на них on_done не зовётся, и плагин узнаёт о них по return 0. */
    core::ChatCompletionRequest local_req;
    local_req.model = "local";
    local_req.stream = true;
    if (!apply_request_json(request_json, local_req, error)) {
        std::cerr << "[llm_chat_stream] request_json error: " << error << std::endl;
        return 0;
    }
    if (system_prompt && system_prompt[0]) {
        local_req.messages.emplace_back(core::MessageRole::System, system_prompt);
    }
    for (const auto& m : msgs) local_req.messages.push_back(m);

    /* И12.2: инструменты для ОБЛАЧНОГО пути. Берутся из того же
     * local_req, который наполнил apply_request_json: второй разбор
     * request_json здесь означал бы два места, читающих один формат, а они
     * разошлись бы при первой правке схемы инструмента.
     *
     * Собираются ДО потока, потому что поток здесь чужой, и тащить в его
     * захват ещё и структуру запроса — значит продлить её жизнь на всю
     * генерацию ради копии, которая не меняется. */
    std::vector<core::OpenRouterRequestParams::Tool> cloud_tools;
    cloud_tools.reserve(local_req.tools.size());
    for (const auto& t : local_req.tools) {
        core::OpenRouterRequestParams::Tool out;
        out.name = t.name;
        out.description = t.description;
        if (!t.parameters.is_null()) out.parameters = t.parameters.dump();
        cloud_tools.push_back(std::move(out));
    }
    const std::string cloud_tool_choice = local_req.tool_choice;

    const std::string api_key = cloud_api_key(settings);
    /* У маршрута свой ключ (или его нет вовсе — keyless endpoint), поэтому
     * проверка «нет провайдера» смотрит на эффективный ключ. */
    const std::string effective_api_key = route.found ? route.api_key : api_key;
    const bool local_ok =
        !route.found && !force_cloud && li && li->is_server_healthy();
    if (!local_ok && effective_api_key.empty() && !route.found) {
        std::cerr << "[llm_chat_stream] no provider: local server down and no cloud key"
                  << std::endl;
        return 0;
    }

    /* bridge переживает и поток чанков, и on_done, поэтому хоста держит
     * общий указатель, а в колбэки отдаёт сырой. */
    /* И6.6: флаг отмены живёт в реестре хоста, пока идёт поток. handle —
     * это user_data плагина, и отмена придёт ровно с ним. */
    auto cancel = std::make_shared<core::StreamCancel>();

    /* Кто обслужил ход — для журнала. Локальный сервер не имеет ни id
     * модели, ни цены, поэтому он честно пишется как "local" без стоимости. */
    struct UsageContext {
        bool local = false;
        std::string provider;
        std::string model;
        std::string role;
        double price_in = -1.0;
        double price_out = -1.0;
        bool price_known = false;
    };
    UsageContext usage_ctx;
    usage_ctx.local = local_ok;
    usage_ctx.role = requested_model;
    if (route.found) {
        usage_ctx.provider = route.provider;
        usage_ctx.model = route.model_id;
        usage_ctx.price_in = route.price_in_per_1m;
        usage_ctx.price_out = route.price_out_per_1m;
        /* У реестра -1 = «нет цены», 0 = явно бесплатная. */
        usage_ctx.price_known =
            route.price_in_per_1m >= 0.0 && route.price_out_per_1m >= 0.0;
    } else if (settings) {
        const auto& cp = settings->cloud_provider();
        usage_ctx.provider = cp.provider_name;
        usage_ctx.model = cp.model_id;
        usage_ctx.price_in = cp.price_input_per_1m;
        usage_ctx.price_out = cp.price_output_per_1m;
        /* Ноль у сессии означает «не задано»: объявить модель бесплатной
         * по дефолтному нулю было бы враньём. */
        usage_ctx.price_known =
            cp.price_input_per_1m > 0.0 || cp.price_output_per_1m > 0.0;
    }

    auto bridge = std::make_shared<StreamBridge>(user_data, on_delta, on_tool_delta);
    /* Флаг «on_done уже отправлен» — общий указателем, а не значением:
     * лямбда finish копируется в колбэк провайдера, и её собственная копия
     * сделала бы защиту фиктивной. Второе закрытие на один вызов дало бы
     * плагину два события Finish и два хвоста в истории. */
    auto done_sent = std::make_shared<std::atomic<bool>>(false);
    const auto stream_start = std::chrono::steady_clock::now();
    const int estimated_prompt_tokens = estimate_prompt_tokens(local_req);
    auto finish = [bridge, done_sent, user_data, on_done, stream_start, pd,
                   estimated_prompt_tokens, usage_ctx](const std::string& err) {
        bool expected = false;
        if (!done_sent->compare_exchange_strong(expected, true)) return;
        unregister_stream(user_data);
        const std::string json = bridge->done_json(err);
        // Обновляем хостовые метрики производительности, чтобы строка
        // состояния в режиме агента (Tim Coder) показывала реальные цифры.
        if (auto* ci = pd->manager->subsystems.chat_interface) {
            try {
                auto j = nlohmann::json::parse(json);
                if (j.value("ok", 0) == 1) {
                    int pt = j.value("prompt_tokens", 0);
                    int ct = j.value("completion_tokens", 0);
                    // Если провайдер не прислал usage, оцениваем обе части:
                    // иначе строка состояния замирает на нуле.
                    const bool estimated = pt <= 0 || ct <= 0;
                    if (pt <= 0) pt = estimated_prompt_tokens;
                    if (ct <= 0) {
                        std::string content = j.value("content", std::string());
                        if (!content.empty()) {
                            ct = std::max(1, static_cast<int>(content.length() / 3.5));
                        }
                    }
                    double elapsed = std::chrono::duration<double>(
                        std::chrono::steady_clock::now() - stream_start).count();
                    ci->update_performance_metrics_from_agent(pt, ct, elapsed);

                    /* R3: запись в журнал по моделям. Оценка помечается:
                     * иначе строка «fast: 42 tok/s» выглядела бы измеренной. */
                    core::ModelUsageRecord record;
                    record.provider =
                        usage_ctx.local ? std::string("local") : usage_ctx.provider;
                    record.model = usage_ctx.local
                                       ? std::string("local")
                                       : j.value("model", usage_ctx.model);
                    record.role = usage_ctx.role;
                    record.prompt_tokens = pt;
                    record.completion_tokens = ct;
                    record.seconds = elapsed;
                    record.estimated = estimated;
                    record.price_known = !usage_ctx.local && usage_ctx.price_known;
                    if (record.price_known) {
                        record.price_in_per_1m = usage_ctx.price_in;
                        record.price_out_per_1m = usage_ctx.price_out;
                        record.cost_usd =
                            static_cast<double>(pt) / 1e6 * usage_ctx.price_in +
                            static_cast<double>(ct) / 1e6 * usage_ctx.price_out;
                    }
                    core::ModelUsageLedger::instance().record(std::move(record));
                }
            } catch (...) {
            }
        }
        on_done(user_data, json.c_str());
    };

    if (local_ok) {
        /* И12.2: tools слались? Сервер принял их или отказал?
         *
         * Отказ виден плагину только здесь: реализация интерфейса молча
         * повторяет запрос без инструментов, и без этой пары флагов плагин
         * увидел бы нормальный ответ и решил бы, что модель просто не
         * вызвала инструмент. Значение читается в финальном колбэке,
         * то есть ПОСЛЕ remember_tools_support (строка 500 в
         * llama_interface_impl.cpp) и потому уже актуальное.
         *
         * Unknown (не проверяли / сетевой сбой) отказом НЕ считается:
         * один сбой связи выключил бы нативный вызов навсегда. */
        const bool tools_sent = !local_req.tools.empty();
        register_stream(user_data, cancel);
        li->create_chat_completion_streaming(
            local_req,
            [bridge, finish, li, tools_sent](const std::string& chunk, bool is_final) {
                if (is_final) {
                    bridge->note_tools(tools_sent,
                                       tools_sent && li->tools_support() ==
                                                        core::ToolsSupport::Rejected);
                    finish(std::string());
                    return;
                }
                if (!chunk.empty()) bridge->feed(chunk.c_str());
            },
            cancel.get());
        return 1;
    }

    /* Облако. complete_streaming_async работает синхронно (клиент обязан
     * дожить конца запроса), поэтому поток хоста — наш. */
    /* Плагин вообще прислал max_tokens? ChatCompletionRequest по умолчанию
     * содержит 512, и «не прислал» неотличимо от «прислал 512» по самому
     * числу. Смотрим исходный JSON верхнего уровня, а не подстроку: слово
     * max_tokens может встретиться в описании инструмента. */
    bool agent_max_tokens_sent = false;
    /* И14.7: прислал ли плагин temperature (облачный дефолт 0). По тому же
     * признаку, что и max_tokens: смотрим исходный JSON, а не значение
     * local_req.temperature (у него дефолт, неотличимый от присланного). */
    bool agent_temperature_sent = false;
    float agent_temperature = local_req.temperature;
    if (request_json && request_json[0]) {
        const nlohmann::json req = nlohmann::json::parse(
            request_json, nullptr, /*allow_exceptions=*/false);
        if (!req.is_discarded() && req.is_object()) {
            agent_max_tokens_sent = req.contains("max_tokens");
            if (req.contains("temperature") && req["temperature"].is_number()) {
                agent_temperature_sent = true;
                agent_temperature = req["temperature"].get<float>();
            }
        }
    }

    std::thread([bridge, finish, msgs, effective_api_key, settings, system_prompt,
                 route, cloud_tools, cloud_tool_choice, user_data,
                 agent_max_tokens = local_req.max_tokens,
                 agent_max_tokens_sent,
                 agent_temperature, agent_temperature_sent, agent_mode]() {
        auto client = std::make_shared<core::OpenRouterClient>(effective_api_key);
        const auto& cp = settings->cloud_provider();
        client->set_timeout(route.found ? route.timeout_ms : cp.timeout_ms);
        if (route.found) {
            client->set_base_url(route.endpoint_url);
        } else if (!cp.endpoint_url.empty()) {
            client->set_base_url(cp.endpoint_url);
        }

        core::OpenRouterRequestParams params;
        params.model = route.found ? route.model_id : cp.model_id;
        /* max_tokens: только если его прислал ПЛАГИН (профиль harness).
         *
         * Если ключа нет — поле не отправляется вообще, и действует дефолт
         * провайдера. Это то же, что делает OpenCode: он берёт предел из
         * каталога модели (для particle-1 — 131072), а не подставляет
         * своё маленькое число.
         *
         * Раньше здесь был фолбэк на cp.max_output_tokens (1024) или 8192.
         * Для reasoning-модели это обрывало размышление до ответа:
         * finish_reason=length, content пуст. Пустое значение в
         * OpenRouterRequestParams означает «не слать max_tokens» —
         * OpenRouterHttpClient добавляет поле только при max_tokens > 0. */
        params.max_tokens = agent_max_tokens_sent ? agent_max_tokens : 0;
        /* temperature: явное значение плагина важнее. Без него берём
         * настройку облачного соединения; < 0 означает «не слать» и
         * оставить дефолт провайдера (SubQ принимает только 1). */
        /* У маршрута сэмплирование не берём у модели сессии: это чужие
         * настройки (SubQ требует temperature=1, у другой модели иной
         * дефолт). Явное значение плагина по-прежнему важнее. */
        params.temperature = agent_temperature_sent
                                 ? agent_temperature
                                 : (route.found ? -1.0f : cp.temperature);
        params.top_p = route.found ? -1.0f : cp.top_p;
        params.stream = true;

        if (system_prompt && system_prompt[0]) {
            core::OpenRouterRequestParams::Message sys;
            sys.role = "system";
            sys.content = system_prompt;
            params.messages.push_back(std::move(sys));
        }
        for (const auto& m : msgs) {
            core::OpenRouterRequestParams::Message out;
            switch (m.role) {
                case core::MessageRole::Assistant: out.role = "assistant"; break;
                case core::MessageRole::System:   out.role = "system";   break;
                case core::MessageRole::Tool:     out.role = "tool";     break;
                default:                          out.role = "user";     break;
            }
            out.content = m.content;
            out.images = m.images;
            /* И14.7: размышление ассистента — в облачный запрос. */
            out.reasoning = m.reasoning;
            /* И14.7: структурированные вызовы и привязка результата. */
            out.tool_call_id = m.tool_call_id;
            for (const auto& c : m.tool_calls) {
                out.tool_calls.push_back({c.id, c.name, c.arguments});
            }
            params.messages.push_back(std::move(out));
        }
        params.tools = cloud_tools;
        params.tool_choice = cloud_tool_choice;
        params.agent_mode = agent_mode;

        core::OpenRouterCompletionResponse usage;
        /* Текст ошибки клиента (429/500) сохраняется отдельно: finish()
         * перекрыл бы его общей фразой, а плагин классифицирует ретраи по
         * СТРОКЕ («429 Too Many Requests» → повторяемо), и общая фраза
         * превращает ретраяемую ошибку в неретраяемую. */
        const auto client_error = std::make_shared<std::string>();
        /* Облако отмены не знает (его клиент синхронный), но handle из
         * реестра убрать надо всё равно: иначе запись жила бы до конца
         * сессии. */
        const bool ok = client->complete_streaming_async(
            params,
            [bridge, client_error](const std::string& token, bool is_done) {
                if (is_done) {
                    if (!token.empty()) *client_error = token;
                    bridge->set_error(token);
                    return;
                }
                bridge->push_text(token);
            },
            &usage,
            /* И12.2: куски нативного вызова. Отказ облака от tools молча
             * не отличить от «модель не вызвала инструмент»: облачный
             * клиент не повторяет запрос без них и вердикта не отдаёт, так
             * что плагину здесь сообщается «инструменты были отданы, отказа
             * не было», и он решает по фактическим вызовам. */
            [bridge](int index, const std::string& name,
                     const std::string& arguments) {
                bridge->push_tool_fragment(index, name, arguments);
            },
            /* «Размышление» — отдельный канал: плагин кладёт его в
             * reasoning-часть, а не в ответ. Без этого reasoning-модели
             * (reflection/beam-free и подобные) выглядели пустым ходом. */
            [bridge](const std::string& text) {
                bridge->push_reasoning(text);
            });

        /* И12.x: фактическая модель ответа — в done_json (для роутеров). */
        bridge->set_model(usage.model);

        if (!ok) {
            /* Есть конкретный текст от клиента — он и доходит в done_json
             * (bridge уже держит его в error_); общего текста хватает только
             * когда клиент вообще не успел закрыть поток. */
            finish(client_error->empty() ? std::string("облачный провайдер не ответил")
                                         : *client_error);
            return;
        }
        unregister_stream(user_data);
        bridge->set_usage(usage.prompt_tokens, usage.completion_tokens);
        bridge->set_finish_reason(usage.finish_reason.empty() ? "stop"
                                                              : usage.finish_reason);
        bridge->note_tools(!params.tools.empty(), false);
        finish(std::string());
    }).detach();

    return 1;
}

/*
 * host_llm_chat_cancel — прервать один поток стриминга (И6.6).
 *
 * handle не найден — это НЕ ошибка: гонка «отмена пришла после закрытия
 * потока» совершенно нормальна, и ругаться на неё значило бы заставить
 * вызывающего различать «отменил» и «не успел», что ему не нужно.
 */
void host_llm_chat_cancel(LlamaPluginHost* host, void* handle)
{
    if (core::StreamCancel* cancel = find_stream(handle)) cancel->request();
}

/*
 * host_llm_ast_symbols — символы одного файла (И6.3).
 *
 * Тонкая обёртка: разбор и формат живут в ast_symbols.{h,cpp}, где они
 * проверяются тестом без диска и без грамматик. Здесь только проверка
 * аргументов и strdup по правилам ABI.
 */
char* host_llm_ast_symbols(LlamaPluginHost* host, const char* path,
                           const char* language)
{
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !path) return nullptr;
    const std::string json = plugin::dump_json_safe(
        ast_symbols_for_file(path, language ? std::string(language)
                                            : std::string()));
    return strdup(json.c_str());
}

/*
 * host_rag_embedding_info — локальные ли эмбеддинги (append-only).
 *
 * Плагин не видит `rag.*` через settings_get (там только custom-настройки),
 * поэтому решение о стоимости эмбеддингов принимает хост. Локальная модель
 * или loopback-сервер = бесплатно; внешний сервер = потенциально платно.
 * Неизвестность плагин обязан трактовать консервативно.
 */
char* host_rag_embedding_info(LlamaPluginHost* host)
{
    auto* pd = to_pd(host);
    nlohmann::json out = nlohmann::json::object();
    auto* settings =
        pd && pd->manager ? pd->manager->subsystems.settings : nullptr;
    if (!settings) {
        out["ok"] = false;
        out["error"] = "settings unavailable";
        return strdup(plugin::dump_json_safe(out).c_str());
    }
    const auto& rag = settings->rag();
    const std::string url = rag.embedding_server_url;
    bool loopback = url.empty();  // пусто = локальная модель/сервер
    if (!url.empty()) {
        std::string h = url;
        const auto scheme = h.find("://");
        if (scheme != std::string::npos) h = h.substr(scheme + 3);
        const auto at = h.find('@');
        if (at != std::string::npos) h = h.substr(at + 1);
        if (!h.empty() && h.front() == '[') {  // [::1]:8081
            const auto rb = h.find(']');
            h = h.substr(1, rb == std::string::npos ? std::string::npos
                                                   : rb - 1);
        } else {
            const auto cut = h.find_first_of(":/?#");
            if (cut != std::string::npos) h = h.substr(0, cut);
        }
        std::transform(h.begin(), h.end(), h.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        loopback = h == "localhost" || h == "127.0.0.1" || h == "::1" ||
                   h == "0.0.0.0";
    }
    const bool has_local_model = !rag.embedding_model_path.empty();
    out["ok"] = true;
    out["local"] = has_local_model || loopback;
    out["model"] = has_local_model
        ? std::filesystem::path(rag.embedding_model_path).filename().string()
        : std::string();
    out["server_url"] = url;
    return strdup(plugin::dump_json_safe(out).c_str());
}

/*
 * host_terminal_log_read — хвост перехваченного stdout/stderr процесса
 * (append-only). Плагин не имеет доступа к терминалу хоста, а агенту лог
 * нужен для диагностики: ошибки загрузки, падения сервера, сообщения
 * плагинов. Возвращается копия в malloc'd строке (освободить free_string).
 */
char* host_terminal_log_read(LlamaPluginHost* host, int max_chars)
{
    (void)host;
    const size_t limit = max_chars > 0 ? static_cast<size_t>(max_chars)
                                      : 12000;
    return strdup(core::TerminalLog::instance().tail(limit).c_str());
}

/* Внутренняя реализация переключения режима (C1). */
static int do_agent_mode_switch(PluginImpl* manager,
                                PluginImpl::RegisteredAgentMode& target,
                                const char* reason,
                                const char* re_dispatch_message) {
    auto* ci = manager->subsystems.chat_interface;
    if (!ci) return 0;

    std::mutex mtx;
    std::condition_variable cv;
    int result = 0;
    bool answered = false;

    const std::string display = target.mode.display_name
                                    ? target.mode.display_name
                                    : target.mode.name;
    const std::string title = "Switch to " + display + "?";
    const std::string msg = reason && *reason
                                ? std::string(reason)
                                : std::string("The agent requests switching to ")
                                      + display + " mode.";

    auto* dm = manager->subsystems.dialog_manager;
    if (!dm) return 0;
    dm->showConfirmation(title, msg, [&](bool confirmed) {
        if (confirmed) {
            ci->set_active_agent_mode(target.mode.name);
            result = 1;
            /* Показываем событие переключения в ленте чата (C4). */
            const std::string event = "\x01Режим: " + display +
                " (по запросу агента, подтверждено)";
            ci->enqueue_pending_response(event);

            /* C2.1: сохраняем сообщение для повторной диспетчеризации. */
            if (re_dispatch_message && *re_dispatch_message) {
                std::lock_guard<std::mutex> lk(manager->re_dispatch_mutex);
                manager->pending_re_dispatch_message = re_dispatch_message;
            }
        }
        {
            std::lock_guard<std::mutex> lk(mtx);
            answered = true;
        }
        cv.notify_one();
    });

    {
        std::unique_lock<std::mutex> lk(mtx);
        cv.wait(lk, [&answered] { return answered; });
    }
    return result;
}

int host_agent_mode_request_switch(LlamaPluginHost* host,
                                   const char* mode_name,
                                   const char* reason) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !mode_name || !*mode_name) return 0;

    auto& modes = pd->manager->agent_modes;
    auto it = std::find_if(modes.begin(), modes.end(),
                           [mode_name](const PluginImpl::RegisteredAgentMode& m) {
                               return m.mode.name &&
                                      m.mode.name == std::string(mode_name);
                           });
    if (it == modes.end()) return 0;

    return do_agent_mode_switch(pd->manager, *it, reason, nullptr);
}

/* D-abi: белый список секций настроек модели, доступных плагину. */
static const char* const kModelSettingsSections[] = {
    "model_loading", "gpu", "batch", "chat", "cache", "rope", "sampling",
    "model_routing",
};
static constexpr size_t kNumModelSettingsSections =
    sizeof(kModelSettingsSections) / sizeof(kModelSettingsSections[0]);

static bool is_valid_model_settings_section(const std::string& section) {
    for (size_t i = 0; i < kNumModelSettingsSections; ++i) {
        if (section == kModelSettingsSections[i]) return true;
    }
    return false;
}

static char* serialize_settings_section(
    const llama_gui::core::Settings& settings, const std::string& section) {
    nlohmann::json j;
    if (section == "model_loading") settings.serializeModelLoadingSettings(j);
    else if (section == "gpu") settings.serializeGpuSettings(j);
    else if (section == "batch") settings.serializeBatchSettings(j);
    else if (section == "chat") settings.serializeChatSettings(j);
    else if (section == "cache") settings.serializeCacheSettings(j);
    else if (section == "rope") settings.serializeRopeSettings(j);
    else if (section == "sampling") settings.serializeSamplingSettings(j);
    else if (section == "model_routing") settings.serializeModelRoutingSettings(j);
    else return nullptr;
    return strdup(j.dump().c_str());
}

static void deserialize_settings_section(
    llama_gui::core::Settings& settings, const std::string& section,
    const nlohmann::json& j) {
    if (section == "model_loading") settings.deserializeModelLoadingSettings(j);
    else if (section == "gpu") settings.deserializeGpuSettings(j);
    else if (section == "batch") settings.deserializeBatchSettings(j);
    else if (section == "chat") settings.deserializeChatSettings(j);
    else if (section == "cache") settings.deserializeCacheSettings(j);
    else if (section == "rope") settings.deserializeRopeSettings(j);
    else if (section == "sampling") settings.deserializeSamplingSettings(j);
    else if (section == "model_routing") {
        settings.deserializeModelRoutingSettings(j);
        settings.normalize_model_routing_settings();
    }
}

static std::string generate_confirm_token() {
    static const char chars[] = "abcdef0123456789";
    std::string token;
    token.reserve(32);
    for (int i = 0; i < 32; ++i) {
        token += chars[rand() % (sizeof(chars) - 1)];
    }
    return token;
}

/* Получение секции настроек модели (D-abi). */
char* host_settings_model_get(LlamaPluginHost* host, const char* section) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !section || !*section) {
        return strdup(R"({"ok":0,"error":"invalid arguments"})");
    }
    const std::string sec(section);
    if (!is_valid_model_settings_section(sec)) {
        nlohmann::json err;
        err["ok"] = false;
        err["error"] = "unknown section: " + sec;
        return strdup(err.dump().c_str());
    }
    auto* s = pd->manager->subsystems.settings;
    if (!s) {
        return strdup(R"({"ok":0,"error":"settings not available"})");
    }

    char* values = serialize_settings_section(*s, sec);
    if (!values) {
        return strdup(R"({"ok":0,"error":"serialization failed"})");
    }

    /* Генерируем токен подтверждения. */
    {
        std::lock_guard<std::mutex> lk(pd->manager->settings_token_mutex);
        pd->manager->settings_confirm_token = generate_confirm_token();
    }

    nlohmann::json result;
    result["ok"] = true;
    result["section"] = sec;
    result["values"] = nlohmann::json::parse(values);
    free(values);
    {
        std::lock_guard<std::mutex> lk(pd->manager->settings_token_mutex);
        result["confirm_token"] = pd->manager->settings_confirm_token;
    }
    return strdup(result.dump().c_str());
}

/* Применение изменений к секции настроек модели (D-abi). */
int host_settings_model_set(LlamaPluginHost* host, const char* section,
                             const char* json_patch,
                             const char* confirm_token) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !section || !*section || !json_patch ||
        !confirm_token || !*confirm_token) {
        return 0;
    }
    const std::string sec(section);
    if (!is_valid_model_settings_section(sec)) return 0;

    auto* s = pd->manager->subsystems.settings;
    if (!s) return 0;

    /* Проверяем токен подтверждения. */
    {
        std::lock_guard<std::mutex> lk(pd->manager->settings_token_mutex);
        if (pd->manager->settings_confirm_token.empty() ||
            pd->manager->settings_confirm_token != confirm_token) {
            return 0;
        }
        pd->manager->settings_confirm_token.clear();
    }

    nlohmann::json patch;
    try {
        patch = nlohmann::json::parse(json_patch);
    } catch (...) {
        return 0;
    }
    if (!patch.is_object() || patch.empty()) return 0;

    /* Backup профиля. */
    const std::string profile_path = s->get_ini_file_path();
    if (!profile_path.empty()) {
        std::error_code ec;
        const std::string backup = profile_path + ".bak." +
            std::to_string(std::time(nullptr));
        std::filesystem::copy_file(profile_path, backup,
                                    std::filesystem::copy_options::overwrite_existing,
                                    ec);
    }

    /* Читаем, накладываем патч, пишем. */
    char* current = serialize_settings_section(*s, sec);
    if (!current) return 0;
    nlohmann::json merged;
    try {
        merged = nlohmann::json::parse(current);
    } catch (...) {
        free(current);
        return 0;
    }
    free(current);

    /* Патч может быть задан либо вложенной структурой ({"model_routing":{...}}),
     * либо плоскими ключами, в том числе с точечной нотацией путей
     * ("roles.0.agent.max_delegations_per_turn"). nlohmann::json::update
     * такую нотацию не понимает, поэтому применяем патч вручную. */
    nlohmann::json inner = merged.contains(sec) && merged[sec].is_object()
                               ? merged[sec]
                               : nlohmann::json::object();
    nlohmann::json effective_patch = patch;
    if (effective_patch.contains(sec) && effective_patch[sec].is_object()) {
        effective_patch = effective_patch[sec];
    }
    auto apply_dotted_patch = [](nlohmann::json& target,
                                 const nlohmann::json& p) {
        for (auto it = p.begin(); it != p.end(); ++it) {
            const std::string key = it.key();
            std::vector<std::string> parts;
            size_t start = 0;
            while (true) {
                size_t dot = key.find('.', start);
                if (dot == std::string::npos) {
                    parts.push_back(key.substr(start));
                    break;
                }
                parts.push_back(key.substr(start, dot - start));
                start = dot + 1;
            }
            if (parts.empty()) continue;
            nlohmann::json* cur = &target;
            for (size_t i = 0; i + 1 < parts.size(); ++i) {
                const std::string& part = parts[i];
                const bool next_is_index =
                    !parts[i + 1].empty() &&
                    std::all_of(parts[i + 1].begin(), parts[i + 1].end(),
                                [](unsigned char c) { return std::isdigit(c); });
                if (cur->is_array()) {
                    int idx = 0;
                    try { idx = std::stoi(part); } catch (...) { idx = 0; }
                    if (idx < 0) idx = 0;
                    while (idx >= (int)cur->size()) cur->push_back(nullptr);
                    if (!(*cur)[idx].is_object() && !(*cur)[idx].is_array()) {
                        (*cur)[idx] = next_is_index
                                          ? nlohmann::json::array()
                                          : nlohmann::json::object();
                    }
                    cur = &((*cur)[idx]);
                } else {
                    if (!cur->contains(part) ||
                        (!(*cur)[part].is_object() &&
                         !(*cur)[part].is_array())) {
                        (*cur)[part] = next_is_index
                                           ? nlohmann::json::array()
                                           : nlohmann::json::object();
                    }
                    cur = &((*cur)[part]);
                }
            }
            const std::string& last = parts.back();
            if (cur->is_array()) {
                int idx = 0;
                try { idx = std::stoi(last); } catch (...) { idx = -1; }
                if (idx < 0) continue;
                while (idx >= (int)cur->size()) cur->push_back(nullptr);
                (*cur)[idx] = it.value();
            } else {
                (*cur)[last] = it.value();
            }
        }
    };
    apply_dotted_patch(inner, effective_patch);
    merged[sec] = std::move(inner);
    deserialize_settings_section(*s, sec, merged);

    if (sec == "model_routing") s->normalize_model_routing_settings();

    const std::string profile_name = s->get_current_profile_name();
    s->save_profile(profile_name.empty() ? "default" : profile_name);
    if (!profile_path.empty()) s->save_to_file(profile_path);
    return 1;
}

/* Переключение с перенаправлением сообщения (C2.1). */
int host_agent_mode_request_switch_ex(LlamaPluginHost* host,
                                      const char* mode_name,
                                      const char* reason,
                                      const char* re_dispatch_message) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !mode_name || !*mode_name) return 0;

    auto& modes = pd->manager->agent_modes;
    auto it = std::find_if(modes.begin(), modes.end(),
                           [mode_name](const PluginImpl::RegisteredAgentMode& m) {
                               return m.mode.name &&
                                      m.mode.name == std::string(mode_name);
                           });
    if (it == modes.end()) return 0;

    return do_agent_mode_switch(pd->manager, *it, reason, re_dispatch_message);
}

/*
 * plugin_rag_allowed — единственное место, где решается «отвечать ли на
 * rag_*». Живёт в plugin_rag_gate.cpp, а не здесь: в этом файле host_*
 * находятся внутри анонимного namespace, и функция, объявленная в
 * заголовке, получила бы внутреннюю линковку и была бы недоступна тесту
 * (проверено: `nm` показывал `(anonymous namespace)::plugin_rag_allowed`).
 * Отдельный файл — та же причина, по которой разбор символов живёт в
 * ast_symbols.cpp, а не в plugin_manager.cpp.
 */
/* R3.1: легаси-функции (rag_search/rag_process_document/…) НЕ отказывают
 * без права — они предупреждают. Причина: сторонние плагины собраны под
 * ABI 1.0.0 и не объявляли прав; отказ сломал бы их в одном релизе.
 * Ротация: R3 — предупреждение, M5 — решение об отказе (§3.4). */
void warn_if_missing_rag_permission(PluginHostData* pd, const char* perm,
                                    const char* legacy_fn) {
    if (!pd || !pd->plugin) return;
    const std::string warning = plugin::legacy_rag_permission_warning(
        pd->plugin->info.name, pd->plugin->info.manifest.permissions, perm,
        legacy_fn);
    if (!warning.empty()) {
        std::cerr << "[PluginManager] " << warning << std::endl;
    }
}

char* host_rag_search(LlamaPluginHost* host, const char* query, int k,
                      const char* path_filter) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !query) return nullptr;
    if (!plugin_rag_allowed(pd->manager->subsystems)) return nullptr;
    warn_if_missing_rag_permission(pd, "rag_access", "rag_search");

    auto* rm = pd->manager->subsystems.rag_manager;
    auto chunks = rm->search_hybrid(query, k > 0 ? k : 5, path_filter ? path_filter : "");
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& c : chunks) {
        nlohmann::json j;
        j["content"] = c.content;
        j["document_id"] = c.document_id;
        j["chunk_index"] = c.chunk_index;
        j["file_path"] = c.file_path;
        j["symbol_name"] = c.symbol_name;
        j["start_line"] = c.start_line;
        j["end_line"] = c.end_line;
        arr.push_back(std::move(j));
    }
    return strdup(plugin::dump_json_safe(arr).c_str());
}

int host_rag_process_document(LlamaPluginHost* host, const char* path) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !path) return 0;
    if (!plugin_rag_allowed(pd->manager->subsystems)) return 0;
    warn_if_missing_rag_permission(pd, "rag_write", "rag_process_document");
    auto* rm = pd->manager->subsystems.rag_manager;
    return rm->process_document(path) ? 1 : 0;
}

int host_rag_embedding(LlamaPluginHost* host, const char* text,
                       float* out_vec, int max_dim, int* out_dim) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !text || !out_vec || !out_dim) return 0;
    if (!plugin_rag_allowed(pd->manager->subsystems)) return 0;
    warn_if_missing_rag_permission(pd, "rag_access", "rag_embedding");
    auto* rm = pd->manager->subsystems.rag_manager;
    auto vec = rm->generate_embedding(text);
    if (vec.empty()) return 0;
    int n = static_cast<int>(vec.size());
    if (max_dim < n) n = max_dim;
    std::memcpy(out_vec, vec.data(), static_cast<size_t>(n) * sizeof(float));
    *out_dim = n;
    return 1;
}

int host_rag_index_count(LlamaPluginHost* host) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager) return 0;
    if (!plugin_rag_allowed(pd->manager->subsystems)) return 0;
    warn_if_missing_rag_permission(pd, "rag_access", "rag_index_count");
    auto* rm = pd->manager->subsystems.rag_manager;
    return static_cast<int>(rm->get_external_chunks_count());
}

char* host_rag_build_prompt(LlamaPluginHost* host, const char* query, int k,
                            const char* path_filter) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !query) return nullptr;
    if (!plugin_rag_allowed(pd->manager->subsystems)) return nullptr;
    warn_if_missing_rag_permission(pd, "rag_access", "rag_build_prompt");
    auto* rm = pd->manager->subsystems.rag_manager;

    auto chunks = rm->search_hybrid(query, k > 0 ? k : 5, path_filter ? path_filter : "");
    bool is_cloud = false;
    if (pd->manager->subsystems.settings) {
        is_cloud = pd->manager->subsystems.settings->cloud_provider().enabled;
    }
    auto prompt = rm->build_rag_prompt(query, chunks, is_cloud);
    return strdup(prompt.c_str());
}

/* --- RAG v2: скоупы (R2.2) ---
 *
 * Тонкий слой: собрать контекст и позвать plugin_rag_api.cpp. Никакой
 * бизнес-логики здесь нет — вся в файле выше, потому что отсюда её не
 * увидеть тесту (анонимный namespace).
 *
 * Контекст собирается ДЛЯ КАЖДОГО вызова: плагин может быть выгружен и
 * загружен снова, а имя и реестр — свойства текущего менеджера, а не
 * процесса. */
plugin::RagCallContext rag_call_context(PluginHostData* pd) {
    plugin::RagCallContext ctx;
    if (!pd || !pd->manager) return ctx;
    ctx.registry = pd->manager->subsystems.rag_registry.get();
    ctx.allowed = plugin_rag_allowed(pd->manager->subsystems);
    if (pd->plugin) {
        ctx.plugin_name = pd->plugin->info.name;
        /* R3.1: права берутся из манифеста плагина. Нет манифеста →
         * оба false → `_ex` отвечают `denied`. Это осознанно: доступ к
         * данным пользователя не выдаётся по умолчанию. */
        const auto& perms = pd->plugin->info.manifest.permissions;
        ctx.has_rag_access = plugin::plugin_has_permission(perms, "rag_access");
        ctx.has_rag_write = plugin::plugin_has_permission(perms, "rag_write");
        /* R3.3: per-plugin выключатель читается на КАЖДОМ вызове, поэтому
         * правка `plugin.<name>.rag.enabled` действует без перезапуска.
         * R4.1: оттуда же берётся `scope_suffix` (дописывается к скоупу). */
        const plugin::PluginRagConfig cfg = plugin::plugin_rag_config(
            pd->manager->subsystems.settings, ctx.plugin_name);
        ctx.plugin_enabled = cfg.enabled;
        ctx.scope_suffix = cfg.scope_suffix;
    }
    return ctx;
}

char* host_rag_search_ex(LlamaPluginHost* host, const char* scope,
                         const char* query, int k, const char* path_filter) {
    return plugin::rag_search_ex_impl(rag_call_context(to_pd(host)),
                                      scope ? scope : "", query ? query : "", k,
                                      path_filter ? path_filter : "");
}

char* host_rag_index_document_ex(LlamaPluginHost* host, const char* scope,
                                 const char* path, const char* opts_json) {
    return plugin::rag_index_document_ex_impl(rag_call_context(to_pd(host)),
                                              scope ? scope : "",
                                              path ? path : "",
                                              opts_json ? opts_json : "");
}

char* host_rag_scope_info(LlamaPluginHost* host, const char* scope) {
    return plugin::rag_scope_info_impl(rag_call_context(to_pd(host)),
                                       scope ? scope : "");
}

char* host_rag_scope_remove_document(LlamaPluginHost* host, const char* scope,
                                      const char* path) {
    return plugin::rag_scope_remove_document_impl(rag_call_context(to_pd(host)),
                                                  scope ? scope : "",
                                                  path ? path : "");
}

int host_rag_scope_clear(LlamaPluginHost* host, const char* scope) {
    return plugin::rag_scope_clear_impl(rag_call_context(to_pd(host)),
                                        scope ? scope : "");
}

int host_rag_scope_flush(LlamaPluginHost* host, const char* scope) {
    return plugin::rag_scope_flush_impl(rag_call_context(to_pd(host)),
                                        scope ? scope : "");
}

void host_rag_index_cancel(LlamaPluginHost* host, void* handle) {
    /* R4.3: отмена идущей индексации. Хендл — plugin::RagIndexJob*. */
    (void)host;
    plugin::rag_index_cancel(static_cast<plugin::RagIndexJob*>(handle));
}

void* host_rag_index_start(LlamaPluginHost* host, const char* scope,
                           const char* path, const char* opts_json) {
    std::string error;
    plugin::RagIndexJob* job = plugin::rag_index_start(
        rag_call_context(to_pd(host)), scope ? scope : "", path ? path : "",
        opts_json ? opts_json : "", &error);
    if (!job) {
        std::cerr << "[PluginManager] rag_index_start denied: " << error
                  << std::endl;
    }
    return job;
}

char* host_rag_index_wait(LlamaPluginHost* host, void* handle, int timeout_ms) {
    (void)host;
    return plugin::rag_index_wait(
        static_cast<plugin::RagIndexJob*>(handle), timeout_ms);
}

/* --- Генерация изображений (P2) ---
 *
 * Конфиг собирается на каждый start, поэтому правка [image] действует без
 * перезапуска. Ключ читается из .env по имени переменной (как у облачного
 * провайдера), а не хранится в settings.ini.
 *
 * Цена каталогом НЕ подставляется: models.dev знает цены за токены, а у
 * image-моделей отдельной цены за изображение либо нет, либо она нулевая.
 * Токенная цена, выданная за цену картинки, врала бы в отчёте о деньгах.
 * Поэтому реальный источник цены v1 — price_per_image; ветка каталога в
 * ImageService есть и проверена тестами на инъектированной функции.
 */
core::ImageServiceConfig build_image_config(PluginImpl* manager) {
    if (!manager || !manager->subsystems.settings) {
        return core::ImageServiceConfig();
    }
    const core::Settings& settings = *manager->subsystems.settings;

    /* Роль `image` единого реестра важнее legacy-секции [image]. Битый
     * маршрут не должен выключать генерацию: предупреждаем и работаем по
     * [image], как до появления реестра. */
    core::ModelRouteTarget route =
        core::resolve_model_route(settings, "image");
    if (!route.error.empty()) {
        std::cerr << "[PluginManager] image route error: " << route.error
                  << " (using [image])" << std::endl;
        route = core::ModelRouteTarget();
    } else if (route.found && route.kind != "image") {
        std::cerr << "[PluginManager] role 'image' points to '"
                  << route.model_name << "' of kind '" << route.kind
                  << "' (using [image])" << std::endl;
        route = core::ModelRouteTarget();
    }

    const std::string fallback_key = core::EnvManager::read_key(
        settings.image().api_key_env, settings.get_profiles_directory());
    core::ImageServiceConfig config =
        core::image_config_from_settings(settings.image(), route,
                                         manager->subsystems.data_dir,
                                         fallback_key);
    /* Диагностика: без этой строки 404/таймаут не отличить от неверной
     * модели, endpoint или пустого ключа. */
    std::cerr << "[PluginManager] image: source="
              << (route.found ? "role image" : "[image]")
              << " provider=" << config.provider_name
              << " endpoint=" << config.endpoint_url
              << " model=" << config.model_id
              << " key=" << (config.api_key.empty() ? "none" : "set")
              << std::endl;
    return config;
}

static void* image_start_common(LlamaPluginHost* host,
                                const char* request_json, bool edit) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !request_json) return nullptr;

    core::ImageRequest request;
    std::string error;
    if (!core::ImageService::parse_request_json(request_json, request, error)) {
        std::cerr << "[PluginManager] "
                  << (edit ? "image_edit_start" : "image_generate_start")
                  << ": " << error << std::endl;
        return nullptr;
    }
    /* Режимы не смешиваются: generate не принимает референс (иначе старый
     * хост молча проигнорировал бы его), edit без референса бессмыслен. */
    if (edit && request.reference.empty()) {
        std::cerr << "[PluginManager] image_edit_start: reference_url or "
                     "reference_path is required" << std::endl;
        return nullptr;
    }
    if (!edit && !request.reference.empty()) {
        std::cerr << "[PluginManager] image_generate_start: reference requires "
                     "image_edit_start" << std::endl;
        return nullptr;
    }

    PluginImpl* manager = pd->manager;
    core::ImageService* service = nullptr;
    core::ImageServiceConfig config;
    {
        std::lock_guard<std::mutex> lk(manager->image_mutex);
        if (!manager->image_service) {
            manager->image_service = std::make_unique<core::ImageService>(
                build_image_config(manager),
                core::ImageService::default_transport(), core::ImagePriceLookup(),
                &core::ImageUsageLedger::instance());
        }
        service = manager->image_service.get();
        config = build_image_config(manager);
    }

    /* Мьютекс отпущен: job встанет в очередь и возьмёт его сам на время
     * генерации, чтобы стоимость сессии не гонялась между вызовами. */
    return plugin::image_start(*service, manager->image_mutex, config, request);
}

void* host_image_generate_start(LlamaPluginHost* host, const char* request_json) {
    return image_start_common(host, request_json, false);
}

void* host_image_edit_start(LlamaPluginHost* host, const char* request_json) {
    return image_start_common(host, request_json, true);
}

char* host_image_generate_wait(LlamaPluginHost* host, void* handle,
                               int timeout_ms) {
    (void)host;
    return plugin::image_wait(static_cast<plugin::ImageJob*>(handle),
                              timeout_ms);
}

void host_image_generate_cancel(LlamaPluginHost* host, void* handle) {
    (void)host;
    plugin::image_cancel(static_cast<plugin::ImageJob*>(handle));
}

const char* host_path_config_dir(LlamaPluginHost* host) {
    auto* pd = to_pd(host);
    return (pd && pd->manager) ? pd->manager->subsystems.config_dir.c_str() : "";
}

const char* host_path_data_dir(LlamaPluginHost* host) {
    auto* pd = to_pd(host);
    return (pd && pd->manager) ? pd->manager->subsystems.data_dir.c_str() : "";
}

const char* host_path_plugins_dir(LlamaPluginHost* host) {
    auto* pd = to_pd(host);
    return (pd && pd->manager) ? pd->manager->subsystems.plugins_dir.c_str() : "";
}

void host_free_string(LlamaPluginHost*, char* str) {
    free(str);
}

void host_free_float_array(LlamaPluginHost*, float* arr) {
    free(arr);
}

namespace {

/* Текущая модель хоста: облако — настройки провайдера, иначе путь GGUF. */
bool host_is_cloud_model(core::Settings* settings, std::string& endpoint,
                         std::string& model_id, std::string& local_path) {
    if (!settings) return false;
    const auto& cp = settings->cloud_provider();
    if (cp.enabled && !cp.model_id.empty()) {
        endpoint = cp.endpoint_url;
        model_id = cp.model_id;
        return true;
    }
    local_path = settings->get_model_path();
    return false;
}

} // namespace

/*
 * host_model_info / host_model_current — справочник models.dev (шаг 1).
 *
 * Источник — core::ModelCatalog. Для локальной модели source="local" (в
 * каталоге GGUF обычно нет), но подсказки по имени файла отдаются, если
 * нашлись. Поля добавлены в конец LlamaHostApi; старый плагин их не читает.
 */
char* host_model_info(LlamaPluginHost* host, const char* model_id) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager) {
        return strdup("{\"ok\":0,\"error\":\"host unavailable\"}");
    }
    auto* settings = pd->manager->subsystems.settings;
    auto& catalog = core::ModelCatalog::instance();
    catalog.ensure_loaded();

    std::string endpoint;
    std::string current_id;
    std::string local_path;
    const bool cloud = host_is_cloud_model(settings, endpoint, current_id, local_path);

    const std::string requested =
        (model_id && *model_id) ? std::string(model_id)
                                : (cloud ? current_id : local_path);

    core::CatalogModelInfo info = cloud ? catalog.lookup(endpoint, requested)
                                 : catalog.lookup_local(requested);
    const std::string json = info.to_json();
    return strdup(json.c_str());
}

char* host_model_current(LlamaPluginHost* host) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager) {
        return strdup("{\"ok\":0,\"error\":\"host unavailable\"}");
    }
    auto* settings = pd->manager->subsystems.settings;
    auto& catalog = core::ModelCatalog::instance();
    catalog.ensure_loaded();

    std::string endpoint;
    std::string model_id;
    std::string local_path;
    const bool cloud = host_is_cloud_model(settings, endpoint, model_id, local_path);

    /* Окно и лимит ответа — через общий с каталогом резолвер (И14.6 и
     * правка «неверное окно у известных моделей»).
     *
     * Раньше здесь жил только фолбэк «каталог молчит → профиль», и
     * совпадение по ОДНОМУ имени было бедой: `glm-4.7-flash` есть у
     * десятка провайдеров, endpoint может не совпасть (свой шлюз), и
     * каталог отдавал окно первого попавшегося варианта — 131072 вместо
     * 200000 или 203000. Профиль провайдера знает окно выбранной модели
     * точнее, а локальный n_ctx подставляется только когда каталог молчит.
     * Порядок выбора теперь один на хост и метрики. */
    const core::CatalogModelInfo info =
        catalog.current_info(cloud, endpoint, model_id, local_path);
    nlohmann::json j = nlohmann::json::parse(info.to_json(), nullptr, false);
    if (!j.is_object()) j = nlohmann::json::object();
    if (settings) {
        const auto& cp = settings->cloud_provider();
        const int profile_context = cloud ? cp.context_length : 0;
        const int local_n_ctx = cloud ? 0 : settings->chat().n_ctx;
        const int context =
            core::resolve_context_window(info, profile_context, local_n_ctx);
        if (context > 0) j["context"] = context;
        /* Лимит ответа профиля подставляется только тогда, когда каталог
         * молчит: это потолок ответа, а не окно модели. */
        if (info.context <= 0 && cp.max_output_tokens > 0)
            j["max_output"] = cp.max_output_tokens;
    }
    j["kind"] = cloud ? "cloud" : "local";
    const std::string json = j.dump();
    return strdup(json.c_str());
}

/*
 * host_model_role_info — профиль роли из реестра маршрутизации (A1).
 *
 * Возвращает malloc'd JSON (освобождать free_string):
 *   {"ok":1,"found":true,"name":"fast","model":"fast",
 *    "route":{"found":true,... ModelRouteTarget ...},
 *    "agent":{... AgentRoleProfile ...}}
 *   {"ok":1,"found":false,"error":"..."}
 *   {"ok":0,"error":"host unavailable"}
 *
 * Старый хост поля не имеет; плагин проверяет offsetof(LlamaHostApi,
 * model_role_info) против api->size.
 */
char* host_model_role_info(LlamaPluginHost* host, const char* role_name) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager) {
        return strdup("{\"ok\":0,\"error\":\"host unavailable\"}");
    }
    auto* settings = pd->manager->subsystems.settings;
    if (!settings) {
        return strdup("{\"ok\":0,\"error\":\"settings unavailable\"}");
    }
    const std::string requested = (role_name && *role_name) ? std::string(role_name) : std::string();
    const auto& routing = settings->model_routing();
    if (!routing.enabled) {
        nlohmann::json j;
        j["ok"] = 1;
        j["found"] = false;
        j["error"] = "model routing disabled";
        return strdup(j.dump().c_str());
    }

    const core::RoutingRole* role = nullptr;
    for (const auto& r : routing.roles) {
        if (r.name == requested) {
            role = &r;
            break;
        }
    }
    if (!role) {
        nlohmann::json j;
        j["ok"] = 1;
        j["found"] = false;
        j["error"] = "unknown role: " + requested;
        return strdup(j.dump().c_str());
    }

    nlohmann::json j;
    j["ok"] = 1;
    j["found"] = true;
    j["name"] = role->name;
    j["model"] = role->model;

    const auto route = core::resolve_model_route(*settings, role->name);
    nlohmann::json rj;
    rj["found"] = route.found;
    if (!route.error.empty()) rj["error"] = route.error;
    rj["provider"] = route.provider;
    rj["model_name"] = route.model_name;
    rj["model_id"] = route.model_id;
    rj["kind"] = route.kind;
    rj["endpoint_url"] = route.endpoint_url;
    rj["timeout_ms"] = route.timeout_ms;
    rj["context"] = route.context;
    rj["max_output"] = route.max_output;
    rj["tools"] = route.tools;
    rj["vision"] = route.vision;
    rj["reasoning"] = route.reasoning;
    rj["price_in_per_1m"] = route.price_in_per_1m;
    rj["price_out_per_1m"] = route.price_out_per_1m;
    rj["price_per_image"] = route.price_per_image;
    j["route"] = std::move(rj);

    const auto& a = role->agent;
    nlohmann::json aj;
    aj["behavior"] = a.behavior;
    aj["read_only"] = a.read_only;
    aj["tool_groups"] = a.tool_groups;
    aj["delegate_to"] = a.delegate_to;
    aj["escalate_to"] = a.escalate_to;
    aj["confirm"] = a.confirm.empty() ? "always" : a.confirm;
    aj["max_steps"] = a.max_steps;
    aj["max_depth"] = a.max_depth;
    aj["max_delegations_per_turn"] = a.max_delegations_per_turn;
    nlohmann::json presets = nlohmann::json::array();
    for (const auto& p : a.presets) {
        nlohmann::json pj;
        pj["name"] = p.name;
        pj["reasoning"] = p.reasoning;
        pj["temperature"] = p.temperature;
        pj["max_tokens"] = p.max_tokens;
        pj["max_steps"] = p.max_steps;
        pj["tool_groups"] = p.tool_groups;
        pj["skills_mode"] = p.skills_mode;
        pj["read_only"] = p.read_only;
        presets.push_back(std::move(pj));
    }
    aj["presets"] = std::move(presets);
    j["agent"] = std::move(aj);

    return strdup(j.dump().c_str());
}

char* host_model_roles_list(LlamaPluginHost* host) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager) {
        return strdup("{\"ok\":0,\"error\":\"host unavailable\"}");
    }
    auto* settings = pd->manager->subsystems.settings;
    if (!settings) {
        return strdup("{\"ok\":0,\"error\":\"settings unavailable\"}");
    }
    const auto& routing = settings->model_routing();
    nlohmann::json j;
    j["ok"] = 1;
    nlohmann::json arr = nlohmann::json::array();
    if (routing.enabled) {
        for (const auto& role : routing.roles) {
            if (!role.name.empty()) arr.push_back(role.name);
        }
    }
    j["roles"] = std::move(arr);
    return strdup(j.dump().c_str());
}

LlamaPluginAgentMode* host_agent_mode_register(LlamaPluginHost* host,
                                                const LlamaPluginAgentMode* mode) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !mode || !mode->name || !mode->display_name) return nullptr;
    /* Проверка уникальности имени. */
    for (const auto& am : pd->manager->agent_modes) {
        if (am.mode.name == std::string(mode->name)) return nullptr;
    }
    PluginImpl::RegisteredAgentMode ram;
    ram.mode = *mode;
    ram.host = host;
    pd->manager->agent_modes.push_back(std::move(ram));
    return &pd->manager->agent_modes.back().mode;
}

void host_agent_mode_unregister(LlamaPluginHost* host, LlamaPluginAgentMode* mode) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !mode) return;
    auto& modes = pd->manager->agent_modes;
    for (auto it = modes.begin(); it != modes.end(); ++it) {
        if (&it->mode == mode) {
            modes.erase(it);
            return;
        }
    }
}

void host_agent_mode_push_image(LlamaPluginHost* host, const char* path,
                                const char* caption) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !path || !*path) return;
    auto* ci = pd->manager->subsystems.chat_interface;
    if (!ci) return;
    /* Та же причина, что у push_event: мы в фоновом потоке агента, а
     * состояние чата принадлежит UI-потоку. */
    ci->enqueue_pending_image(std::string(path),
                             caption ? std::string(caption) : std::string());
}

void host_agent_mode_push_event(LlamaPluginHost* host, const char* event_text) {
    auto* pd = to_pd(host);
    if (!pd || !pd->manager || !event_text) return;
    auto* ci = pd->manager->subsystems.chat_interface;
    if (!ci) return;
    /* НЕ вызываем add_assistant_message напрямую — мы в фоновом потоке
     * агента, а add_assistant_message модифицирует UI-состояние (conversations,
     * messages, cache). Прямой вызов вызывает гонку с UI-потоком → deadlock/freeze.
     * Вместо этого ставим в pending_responses_, который обрабатывается
     * на следующем кадре UI-потоком через process_pending_responses(). */
    ci->enqueue_pending_response(std::string(event_text));
}

const char* host_app_version() {
    static const std::string version = core::getVersionFull();
    return version.c_str();
}


} // namespace (host impl)

/* Таблица ABI, которую получает каждый плагин. Живёт ВНЕ анонимного
 * namespace: это публичная точка (объявлена в plugin_manager.h), и
 * тест ABI обязан видеть ту же таблицу, что и плагин, иначе проверка
 * `api.size` проверяла бы копию, а не то, что реально уходит в .so. */

const LlamaHostApi& host_api_table() {
    static const LlamaHostApi api = []() {
        LlamaHostApi a{};
        a.size = sizeof(LlamaHostApi);
        a.app_version = host_app_version();

        a.log = host_log;

        a.menu_add = host_menu_add;
        a.menu_add_item = host_menu_add_item;
        a.menu_add_separator = host_menu_add_separator;

        a.command_register = host_command_register;
        a.command_execute = host_command_execute;

        a.window_register = host_window_register;
        a.window_set_visible = host_window_set_visible;
        a.window_is_visible = host_window_is_visible;

        a.dialog_info = host_dialog_info;
        a.dialog_warning = host_dialog_warning;
        a.dialog_error = host_dialog_error;
        a.dialog_confirmation = host_dialog_confirmation;
        a.settings_get = host_settings_get;
        a.settings_set = host_settings_set;

        a.state_get = host_state_get;
        a.state_set = host_state_set;

        a.chat_send_message = host_chat_send_message;
        a.chat_add_message = host_chat_add_message;
        a.llm_is_connected = host_llm_is_connected;
        a.llm_complete = host_llm_complete;
        a.llm_complete_ex = host_llm_complete_ex;
        a.llm_chat_messages = host_llm_chat_messages;
        a.llm_chat_stream = host_llm_chat_stream;
        a.llm_ast_symbols = host_llm_ast_symbols;
        a.llm_chat_cancel = host_llm_chat_cancel;

        a.rag_search = host_rag_search;
        a.rag_process_document = host_rag_process_document;
        a.rag_embedding = host_rag_embedding;
        a.rag_index_count = host_rag_index_count;
        a.rag_build_prompt = host_rag_build_prompt;

        a.path_config_dir = host_path_config_dir;
        a.path_data_dir = host_path_data_dir;
        a.path_plugins_dir = host_path_plugins_dir;

        a.free_string = host_free_string;
        a.free_float_array = host_free_float_array;

        a.agent_mode_register = host_agent_mode_register;
        a.agent_mode_unregister = host_agent_mode_unregister;
        a.agent_mode_push_event = host_agent_mode_push_event;

        a.model_info = host_model_info;
        a.model_current = host_model_current;

        /* RAG v2 (R2.2). Поля в конце структуры: старый плагин их не
         * читает, новый проверяет offsetof против size. */
        a.rag_search_ex = host_rag_search_ex;
        a.rag_index_document_ex = host_rag_index_document_ex;
        a.rag_scope_info = host_rag_scope_info;
        a.rag_scope_remove_document = host_rag_scope_remove_document;
        a.rag_scope_clear = host_rag_scope_clear;
        a.rag_scope_flush = host_rag_scope_flush;
        a.rag_index_cancel = host_rag_index_cancel;
        a.rag_index_start = host_rag_index_start;
        a.rag_index_wait = host_rag_index_wait;

        /* Парсер сайтов (append-only). Старые плагины не читают эти поля;
         * новые проверяют offsetof(LlamaHostApi, site_parse) против size. */
        a.site_parse = host_site_parse;
        a.site_get = host_site_get;
        a.site_list = host_site_list;
        a.site_latest = host_site_latest;
        a.site_parser_clear = host_site_parser_clear;
        a.dialog_pick_directory = host_dialog_pick_directory;
    a.dialog_input = host_dialog_input;
        a.window_set_menu_group = host_window_set_menu_group;

        /* Генерация изображений (append-only): старый плагин эти поля не
         * читает, новый проверяет offsetof против size. Заполняются ВСЕ
         * три: хендл без wait было бы нечем забрать. */
        a.image_generate_start = host_image_generate_start;
        a.image_generate_wait = host_image_generate_wait;
        a.image_generate_cancel = host_image_generate_cancel;
        a.agent_mode_push_image = host_agent_mode_push_image;

        /* Интерактивный браузер (append-only): старый плагин поля не
         * читает, новый проверяет offsetof против size. */
        a.browser_open = host_browser_open;
        a.browser_run = host_browser_run;
        a.browser_close = host_browser_close;

        /* Редактирование по референсу (append-only): отдельная функция,
         * чтобы старый хост не проигнорировал референс молча. */
        a.image_edit_start = host_image_edit_start;

        /* Сведения об эмбеддере RAG (append-only): плагин не видит rag.*
         * напрямую и строит политику free/paid по ответу хоста. */
        a.rag_embedding_info = host_rag_embedding_info;

        /* Лог терминала (append-only): stdout/stderr процесса, который
         * агент-плагин иначе не видит. */
        a.terminal_log_read = host_terminal_log_read;

        /* Переключение режима агента с согласия пользователя (C1). */
        a.agent_mode_request_switch = host_agent_mode_request_switch;

        /* Переключение с перенаправлением сообщения (C2.1). */
        a.agent_mode_request_switch_ex = host_agent_mode_request_switch_ex;

        /* Доступ к настройкам модели (D-abi). */
        a.settings_model_get = host_settings_model_get;
        a.settings_model_set = host_settings_model_set;

        /* Инжект истории диалога (append-only): старый хост оставляет
         * указатель нулевым; новый плагин проверяет offsetof против size. */
        a.chat_inject_history = host_chat_inject_history;
        a.chat_scroll_to_bottom = host_chat_scroll_to_bottom;

        /* Профиль роли из реестра (append-only): старый плагин поле не
         * читает, новый проверяет offsetof(LlamaHostApi, model_role_info). */
        a.model_role_info = host_model_role_info;

        /* Список ролей из реестра (append-only). */
        a.model_roles_list = host_model_roles_list;

        /* Web-поиск (append-only). */
        a.web_search = host_web_search;
        return a;
    }();
    return api;
}

// ============================================================================
// Внутренняя реализация менеджера
// ============================================================================

namespace {

std::string plugin_extension() {
#ifdef _WIN32
    return ".dll";
#else
    return ".so";
#endif
}

std::vector<std::string> scan_plugin_files(const std::string& dir) {
    std::vector<std::string> result;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
        return result;
    }
    const std::string ext = plugin_extension();
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string filename = entry.path().filename().string();
        if (filename.size() > ext.size() &&
            filename.compare(filename.size() - ext.size(), ext.size(), ext) == 0) {
            result.push_back(entry.path().string());
        }
    }
    std::sort(result.begin(), result.end());
    return result;
}

std::string executable_directory() {
#ifdef __linux__
    char buf[4096];
    ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len > 0) {
        buf[len] = '\0';
        std::string path(buf);
        auto pos = path.find_last_of('/');
        if (pos != std::string::npos) return path.substr(0, pos);
    }
#endif
    return ".";
}

std::string strip_lib_prefix(const std::string& filename) {
    if (filename.size() > 3 && filename.rfind("lib", 0) == 0) {
        return filename.substr(3);
    }
    return filename;
}

// Ищем plugin.json рядом с библиотекой: <name>.json, <name>.plugin.json
std::string find_manifest_path(const std::string& plugin_path) {
    const std::string dir = std::filesystem::path(plugin_path).parent_path().string();
    const std::string stem = std::filesystem::path(plugin_path).stem().string();
    const std::string base = strip_lib_prefix(stem);

    std::vector<std::string> candidates;
    candidates.push_back(dir + "/" + stem + ".json");
    candidates.push_back(dir + "/" + base + ".json");
    candidates.push_back(dir + "/" + base + ".plugin.json");
    candidates.push_back(dir + "/plugin.json");

    std::error_code ec;
    for (const auto& c : candidates) {
        if (std::filesystem::exists(c, ec)) return c;
    }
    return "";
}

PluginManifest parse_manifest(const std::string& path) {
    PluginManifest m;
    std::error_code ec;
    if (path.empty() || !std::filesystem::exists(path, ec)) return m;

    try {
        std::ifstream file(path);
        if (!file.is_open()) return m;

        nlohmann::json j;
        file >> j;

        if (!j.is_object()) {
            std::cerr << "[PluginManager] Invalid manifest (not an object): " << path << std::endl;
            return m;
        }

        m.present = true;
        if (j.contains("name") && j["name"].is_string()) m.name = j["name"].get<std::string>();
        if (j.contains("version") && j["version"].is_string()) m.version = j["version"].get<std::string>();
        if (j.contains("description") && j["description"].is_string()) m.description = j["description"].get<std::string>();
        if (j.contains("author") && j["author"].is_string()) m.author = j["author"].get<std::string>();
        if (j.contains("api_version") && j["api_version"].is_string()) m.api_version = j["api_version"].get<std::string>();

        if (j.contains("permissions") && j["permissions"].is_array()) {
            for (const auto& p : j["permissions"]) {
                if (p.is_string()) m.permissions.push_back(p.get<std::string>());
            }
        }
        if (j.contains("capabilities") && j["capabilities"].is_array()) {
            for (const auto& c : j["capabilities"]) {
                if (c.is_string()) m.capabilities.push_back(c.get<std::string>());
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "[PluginManager] Failed to parse manifest " << path
                  << ": " << e.what() << std::endl;
        return PluginManifest{};
    }

    return m;
}

} // namespace

// ============================================================================
// PluginManager
// ============================================================================

PluginManager::PluginManager() : impl_(std::make_unique<PluginImpl>()) {}

PluginManager::~PluginManager() {
    shutdown();
}

bool PluginManager::initialize(const PluginSubsystems& subsystems) {
    if (impl_->initialized) return true;
    impl_->subsystems = subsystems;

    // Ищем директорию плагинов в нескольких местах (cwd / рядом с exe).
    std::vector<std::string> candidate_dirs;
    if (!subsystems.plugins_dir.empty()) candidate_dirs.push_back(subsystems.plugins_dir);
    candidate_dirs.push_back("plugins");
    candidate_dirs.push_back(executable_directory() + "/plugins");

    std::vector<std::string> files;
    for (const auto& dir : candidate_dirs) {
        auto found = scan_plugin_files(dir);
        if (!found.empty()) {
            files = std::move(found);
            impl_->subsystems.plugins_dir = dir;
            break;
        }
    }

    int loaded = 0;
    int failed = 0;
    for (const auto& path : files) {
        if (load_plugin_file(path)) {
            loaded++;
        } else {
            failed++;
        }
    }

    impl_->initialized = true;
    std::cout << "[PluginManager] Loaded " << loaded << " plugin(s)"
              << (failed ? ", " + std::to_string(failed) + " failed" : "")
              << " from " << impl_->subsystems.plugins_dir << std::endl;
    return true;
}

bool PluginManager::load_plugin_file(const std::string& path) {
    std::cerr << "[PluginManager] Loading " << path << " ..." << std::endl;
    DL_HANDLE handle = DL_LOAD(path.c_str());
    if (!handle) {
        std::cerr << "[PluginManager] Failed to load " << path << ": " << DL_ERR() << std::endl;
        return false;
    }
    std::cerr << "[PluginManager] dlopen OK: " << path << std::endl;

    auto api_version_fn = reinterpret_cast<const char* (*)()>(DL_SYM(handle, "ll_plugin_api_version"));
    auto info_fn = reinterpret_cast<const LlamaPluginInfo* (*)()>(DL_SYM(handle, "ll_plugin_info"));
    auto init_fn = reinterpret_cast<int (*)(LlamaPluginHost*, const LlamaHostApi*)>(DL_SYM(handle, "ll_plugin_init"));
    auto render_fn = reinterpret_cast<void (*)()>(DL_SYM(handle, "ll_plugin_render"));
    auto shutdown_fn = reinterpret_cast<void (*)()>(DL_SYM(handle, "ll_plugin_shutdown"));

    std::cerr << "[PluginManager] exports: api=" << (void*)api_version_fn
              << " info=" << (void*)info_fn
              << " init=" << (void*)init_fn << std::endl;

    if (!api_version_fn || !info_fn || !init_fn) {
        std::cerr << "[PluginManager] Missing required exports in " << path << std::endl;
        DL_CLOSE(handle);
        return false;
    }

    const char* plugin_api_version = api_version_fn();
    std::cerr << "[PluginManager] plugin api_version='" << (plugin_api_version ? plugin_api_version : "null")
              << "' host='" << LLAMA_PLUGIN_API_VERSION << "'" << std::endl;
    if (!plugin_api_version || std::string(plugin_api_version) != LLAMA_PLUGIN_API_VERSION) {
        std::cerr << "[PluginManager] API version mismatch for " << path
                  << " (plugin: " << (plugin_api_version ? plugin_api_version : "?")
                  << ", host: " << LLAMA_PLUGIN_API_VERSION << ")" << std::endl;
        DL_CLOSE(handle);
        return false;
    }

    const LlamaPluginInfo* info = info_fn();
    std::cerr << "[PluginManager] info: name='" << (info ? info->name : "null")
              << "' version='" << (info ? info->version : "null") << "'" << std::endl;
    if (!info || !info->name || !*info->name) {
        std::cerr << "[PluginManager] Invalid plugin info from " << path << std::endl;
        DL_CLOSE(handle);
        return false;
    }

    auto plugin = std::make_unique<LoadedPlugin>();
    /* R0.3: имя плагина — идентификатор, а не подпись. Проверяется и
     * санитизируется ДО того, как оно попадёт в меню, `__plugin_sep__`,
     * имена окон и (с R1) в путь RAG-скоупа. Кривое имя не повод
     * отказать в загрузке: `WP Coder` обязан стать `wp_coder`, иначе
     * пользователь увидит «плагин не загрузился» там, где дело в подписи.
     * Оригинал сохраняется в declared_name — иначе вопрос «почему в меню
     * не то имя, что в исходнике» через месяц некому будет задать. */
    {
        const std::string declared = info->name;
        std::string safe = plugin_name_sanitize(declared);
        if (!plugin_name_is_valid(safe)) {
            /* sanitize не смог (не должен: он гарантирует валидность, а
             * пустое имя подменяет на "plugin"). Выход — отказ, потому
             * что дальше имя нужно как ключ. */
            std::cerr << "[PluginManager] Cannot sanitize plugin name '"
                      << declared << "' from " << path << " — REJECTED"
                      << std::endl;
            DL_CLOSE(handle);
            return false;
        }
        plugin->info.name = safe;
        if (safe != declared) {
            plugin->info.declared_name = declared;
            std::cerr << "[PluginManager] Plugin name '" << declared
                      << "' is not a valid identifier — using '" << safe
                      << "'" << std::endl;
        }
    }
    plugin->info.version = info->version ? info->version : "0.0.0";
    plugin->info.description = info->description ? info->description : "";
    plugin->info.author = info->author ? info->author : "";
    plugin->info.path = path;
    plugin->info.is_loaded = true;
    plugin->handle = handle;
    plugin->api_version_fn = api_version_fn;
    plugin->info_fn = info_fn;
    plugin->init_fn = init_fn;
    plugin->render_fn = render_fn;
    plugin->shutdown_fn = shutdown_fn;

    // Манифест plugin.json рядом с библиотекой (информационный; пермиссии не применяются)
    const std::string manifest_path = find_manifest_path(path);
    if (!manifest_path.empty()) {
        PluginManifest manifest = parse_manifest(manifest_path);
        /* Манифест ЧУЖОГО плагина не применяется.
         *
         * find_manifest_path() заканчивает поиск общим кандидатом
         * `<dir>/plugin.json`. В каталоге, где лежат .so нескольких
         * плагинов, этот файл принадлежит ровно одному из них, а
         * подхватывается всеми остальными, у которых нет манифеста
         * с собственным именем: hello_plugin получал capabilities и
         * версию wp_coder. Пока манифест информационный, это была ложь
         * в диагностике; как только разрешения начнут применяться
         * (итерация И2), это уже дыра в правах.
         *
         * Поэтому несоответствие имени — не предупреждение, а отказ:
         * манифест считается отсутствующим. */
        /* R0.3: манифест сравнивается с ОБЪЯВЛЕННЫМ именем, а не с
         * санитизированным. Плагин, назвавшийся `WP Coder` (и написавший
         * такой же `name` в plugin.json), после санитизации зовётся
         * `wp_coder-<hash>`, и сравнение с ним отвергло бы СВОЙ ЖЕ
         * манифест как чужой — то есть санитизация отключила бы
         * разрешения плагина. Если санитизации не было (declared_name
         * пуст), сравнение идёт как раньше, по info.name. */
        const std::string declared_for_manifest =
            plugin->info.declared_name.empty() ? plugin->info.name
                                               : plugin->info.declared_name;
        if (manifest.present && !manifest.name.empty() &&
            manifest.name != declared_for_manifest) {
            std::cerr << "[PluginManager] Manifest '" << manifest.name
                      << "' does not belong to plugin '" << declared_for_manifest
                      << "' (" << manifest_path << ") — IGNORED"
                      << ". Expected a manifest named after the plugin"
                      << " (" << declared_for_manifest << ".json)." << std::endl;
            manifest = PluginManifest{};
        }
        plugin->info.manifest = manifest;
        if (plugin->info.manifest.present) {
            if (!plugin->info.manifest.api_version.empty() &&
                plugin->info.manifest.api_version != LLAMA_PLUGIN_API_VERSION) {
                std::cerr << "[PluginManager] Manifest API version mismatch for " << path
                          << " (manifest: " << plugin->info.manifest.api_version
                          << ", host: " << LLAMA_PLUGIN_API_VERSION << ")" << std::endl;
            }
            std::cout << "[PluginManager] Manifest: " << plugin->info.manifest.name
                      << " v" << plugin->info.manifest.version
                      << " (api " << plugin->info.manifest.api_version << ")"
                      << " from " << manifest_path << std::endl;
        }
    }

    plugin->host_data = new PluginHostData{impl_.get(), plugin.get()};

    const int rc = plugin->init_fn(
        reinterpret_cast<LlamaPluginHost*>(plugin->host_data), &host_api_table());
    std::cerr << "[PluginManager] init_fn returned " << rc << " for " << plugin->info.name << std::endl;
    if (rc != 0) {
        std::cerr << "[PluginManager] Plugin " << plugin->info.name
                  << " failed to initialize (code " << rc << ")" << std::endl;
        if (plugin->shutdown_fn) plugin->shutdown_fn();
        DL_CLOSE(plugin->handle);
        delete plugin->host_data;
        return false;
    }

    const std::string plugin_name = plugin->info.name;
    const std::string plugin_version = plugin->info.version;

    // Регистрируем окна плагина в WindowCoordinator, чтобы их позиция/размер
    // сохранялись и восстанавливались через workspace так же, как у chat/RAG.
    // Рендер окон плагина (render_fn) теперь идёт через координатор, поэтому в
    // render_plugins() ниже render_fn больше не вызывается — иначе двойной рендер.
    if (impl_->subsystems.window_coordinator && plugin->render_fn) {
        const std::string wm_name = plugin->info.name;
        const std::string imgui_name =
            impl_->subsystems.window_manager
                ? impl_->subsystems.window_manager->getImGuiName(wm_name)
                : std::string();
        // render_always=true: координатор проверяет isWindowVisible(name), но
        // окна плагина зарегистрированы под другими именами (wp_coder_project и т.д.).
        // render_fn сам проверяет видимость каждого окна через window_is_visible.
        impl_->subsystems.window_coordinator->registerWindow(
            wm_name,
            [p = plugin.get()]() {
                if (p && p->render_fn) p->render_fn();
            },
            true, imgui_name, nullptr);
        plugin->rendered_by_coordinator = true;
    }

    impl_->plugins.push_back(std::move(plugin));
    std::cout << "[PluginManager] Loaded plugin: " << plugin_name
              << " v" << plugin_version << " from " << path << std::endl;
    return true;
}

void PluginManager::render_plugins() {
    if (!impl_ || !impl_->initialized) return;

    for (auto& up : impl_->plugins) {
        LoadedPlugin* p = up.get();
        if (!p || !p->render_fn) continue;

        // Перерегистрация меню — идемпотентна, устойчива к перестройке меню
        // приложением (например, при смене языка). Ищем и по ключу, и по имени,
        // чтобы не создавать дубликат существующего меню (например "Agents").
        if (impl_->subsystems.menu_system) {
            auto* ms = impl_->subsystems.menu_system;
            for (const auto& menu_name : p->menu_names) {
                if (!ms->getMenuByKey(menu_name) && !ms->getMenu(menu_name)) {
                    ms->addMenu(menu_name, {});
                }
            }

            // Восстанавливаем пункты меню плагина: после перестройки меню
            // приложением (rebuildModernMenu, например при смене языка) пункты
            // плагина пропадают. В устойчивом состоянии ничего не меняем:
            // иначе каждый кадр шли бы удаление и повторная вставка.
            auto matches = [](const ui::AdvancedMenuItem& existing,
                              const ui::AdvancedMenuItem& item) {
                if (existing.type != item.type) return false;
                if (item.type == ui::AdvancedMenuItemType::Separator) {
                    return existing.name == item.name;
                }
                return existing.name == item.name && existing.command == item.command;
            };

            for (const auto& [menu_key, items] : p->menu_items) {
                if (items.empty()) continue;
                ui::AdvancedMenu* menu = ms->getMenuByKey(menu_key);
                if (!menu) menu = ms->getMenu(menu_key);
                if (!menu) continue;

                bool all_present = true;
                for (const auto& item : items) {
                    bool found = false;
                    for (const auto& existing : menu->items) {
                        if (matches(existing, item)) {
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        all_present = false;
                        break;
                    }
                }
                if (all_present) continue;

                // Пункты пропали или изменились: убираем прежние копии
                // плагина и дозаписываем блок в конец меню.
                for (const auto& item : items) {
                    auto& list = menu->items;
                    for (auto it = list.begin(); it != list.end(); ++it) {
                        if (matches(*it, item)) {
                            list.erase(it);
                            break;
                        }
                    }
                }

                for (const auto& item : items) {
                    menu->items.push_back(item);
                }
            }
        }

        // Окна плагинов, зарегистрированные в WindowCoordinator, уже
        // отрисованы им (см. load_plugin_file) — двойной рендер недопустим.
        // Прочие плагины (без окон) рисуем здесь как раньше.
        if (!p->rendered_by_coordinator) {
            p->render_fn();
        }
    }
}

void PluginManager::shutdown() {
    if (!impl_) return;

    /* R4.4: флаш скоуп-индексов перед выгрузкой плагинов. Реестр живёт
     * дольше плагина (владение — MainWindow), но на выгрузке приложения
     * это последний шанс записать изменённые индексы на диск до того, как
     * процесс завершится. Индексы отдельных плагинов не смешиваются:
     * flush_all() пишет каждый стор в его каталог. */
    if (impl_->subsystems.rag_registry) {
        impl_->subsystems.rag_registry->flush_all();
    }

    for (auto it = impl_->plugins.rbegin(); it != impl_->plugins.rend(); ++it) {
        LoadedPlugin* p = it->get();

        // Убираем команды плагина, чтобы их колбэки не остались висеть.
        if (impl_->subsystems.command_manager) {
            for (auto& h : p->command_handles) {
                impl_->subsystems.command_manager->unregisterCommand(h->name);
            }
        }

        if (p->shutdown_fn) {
            try {
                p->shutdown_fn();
            } catch (...) {}
        }
        if (p->handle) {
            DL_CLOSE(p->handle);
        }
        delete p->host_data;
    }
    impl_->plugins.clear();
    impl_->kv_store.clear();
    impl_->initialized = false;
    std::cout << "[PluginManager] All plugins unloaded" << std::endl;
}

bool PluginManager::is_initialized() const {
    return impl_ && impl_->initialized;
}

std::vector<PluginInfo> PluginManager::list_plugins() const {
    std::vector<PluginInfo> result;
    if (!impl_) return result;
    result.reserve(impl_->plugins.size());
    for (const auto& up : impl_->plugins) {
        result.push_back(up->info);
    }
    return result;
}

bool PluginManager::is_plugin_loaded(const std::string& name) const {
    if (!impl_) return false;
    for (const auto& up : impl_->plugins) {
        if (up->info.name == name) return true;
    }
    return false;
}

bool PluginManager::has_permission(const std::string& name,
                                   const std::string& perm) const {
    if (!impl_) return false;
    for (const auto& up : impl_->plugins) {
        if (up->info.name != name) continue;
        /* Право берётся из манифеста, а не из capabilities: capabilities —
         * «что плагин умеет», permissions — «что ему разрешено». */
        return plugin::plugin_has_permission(up->info.manifest.permissions, perm);
    }
    return false;
}

std::vector<PluginManager::AgentModeInfo> PluginManager::get_agent_modes() const {
    std::vector<AgentModeInfo> result;
    if (!impl_) return result;
    result.reserve(impl_->agent_modes.size());
    for (const auto& am : impl_->agent_modes) {
        result.push_back({&am.mode, am.host});
    }
    return result;
}

bool PluginManager::request_confirmation(const std::string& title,
                                        const std::string& message) {
    if (!impl_ || !impl_->subsystems.dialog_manager) return false;
    std::mutex mtx;
    std::condition_variable cv;
    bool result = false;
    bool done = false;
    impl_->subsystems.dialog_manager->showConfirmation(
        title, message, [&mtx, &cv, &result, &done](bool ok) {
            std::lock_guard<std::mutex> lk(mtx);
            result = ok;
            done = true;
            cv.notify_one();
        });
    std::unique_lock<std::mutex> lk(mtx);
    cv.wait(lk, [&done] { return done; });
    return result;
}

std::string PluginManager::consume_re_dispatch_message() {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lk(impl_->re_dispatch_mutex);
    std::string msg = std::move(impl_->pending_re_dispatch_message);
    impl_->pending_re_dispatch_message.clear();
    return msg;
}

/* Публичная точка входа разбора messages_json (объявлена в
 * plugin_manager.h).
 *
 * Обёртка, а не переименование внутренней: та — деталь, и её помощник
 * parse_content_part тоже. Наружу отдаётся ровно то, что нужно границе ABI,
 * и ровно с той подписью, что объявлена в заголовке.
 *
 * Зачем вообще наружу: это ГРАНИЦА между хостом и плагином, и именно на ней
 * терялись вложения — молча, потому что непроверяемая граница возвращается
 * к состоянию «картинка не доехала, и никто не знает, где». */
bool parse_messages_json(const char* messages_json,
                         std::vector<core::ChatMessage>& out,
                         std::string& error) {
    return parse_messages_json_impl(messages_json, out, error);
}

} // namespace plugin
} // namespace llama_gui

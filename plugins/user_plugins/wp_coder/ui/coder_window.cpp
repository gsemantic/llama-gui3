#include "coder_window.h"
#include "../core/engine.h"
#include "../core/tools_registry.h"
#include "../core/skills_manager.h"
#include "../core/module_api.h"
#include "../core/project.h"
#include "../core/security.h"
#include "../core/session_store.h"
#include "../core/snapshot.h"
#include "../core/timeline.h"
#include "../core/tool_display.h"
#include "../core/stream_panel.h"
#include "../core/todo_panel.h"
#include "../core/permission_panel.h"
#include "../core/token_panel.h"
#include "../core/cancel.h"
#include "../core/hotkeys.h"

#include "imgui.h"
#include "plugins/plugin_api.h"

#include <cstring>
#include <cstddef>
#include <map>
#include <mutex>
#include <algorithm>
#include <chrono>
#include <sstream>

/* Глобальные хендлы хоста (из plugin_main.cpp). */
extern LlamaPluginHost* g_host;
extern const LlamaHostApi* g_api;

namespace coder {
namespace ui {

/* Окна. */
static LlamaPluginWindow* g_win_project = nullptr;
static LlamaPluginWindow* g_win_modules = nullptr;
static LlamaPluginWindow* g_win_tools = nullptr;
static LlamaPluginWindow* g_win_session = nullptr;

/* Буферы ввода. */
static char s_project_dir[512] = "";
static char s_trusted_dir[512] = "";
static char s_php_bin[128] = "";
static char s_site_url[256] = "";
static char s_app_user[128] = "";
static char s_app_password[128] = "";
static char s_deploy_proto[32] = "rsync";
static char s_deploy_host[256] = "";
static char s_deploy_user[128] = "";
static char s_deploy_pass[128] = "";
static char s_deploy_port[16] = "";
static char s_deploy_remote[512] = "";
static char s_local_url[256] = "";
static char s_agent_prompt[8192] = "";

/* Инициализация буферов из состояния. */
void init_buffers() {
    auto& st = engine_state();
    std::snprintf(s_project_dir, sizeof(s_project_dir), "%s", st.project_dir.c_str());
    std::snprintf(s_php_bin, sizeof(s_php_bin), "%s", st.php_bin.c_str());
    std::snprintf(s_site_url, sizeof(s_site_url), "%s", st.wp_site_url.c_str());
    std::snprintf(s_app_user, sizeof(s_app_user), "%s", st.wp_app_user.c_str());
    std::snprintf(s_app_password, sizeof(s_app_password), "%s", st.wp_app_password.c_str());
    std::snprintf(s_deploy_proto, sizeof(s_deploy_proto), "%s", st.deploy_proto.c_str());
    std::snprintf(s_deploy_host, sizeof(s_deploy_host), "%s", st.deploy_host.c_str());
    std::snprintf(s_deploy_user, sizeof(s_deploy_user), "%s", st.deploy_user.c_str());
    std::snprintf(s_deploy_pass, sizeof(s_deploy_pass), "%s", st.deploy_pass.c_str());
    std::snprintf(s_deploy_port, sizeof(s_deploy_port), "%s", st.deploy_port.c_str());
    std::snprintf(s_deploy_remote, sizeof(s_deploy_remote), "%s", st.deploy_remote_dir.c_str());
    std::snprintf(s_local_url, sizeof(s_local_url), "%s", st.wp_local_url.c_str());
    std::snprintf(s_agent_prompt, sizeof(s_agent_prompt), "%s", st.agent_system_prompt.c_str());
}

/* Скопировать UI-буферы в состояние движка и сохранить.
 * Общая реализация для всех кнопок «Сохранить» (Фаза 4.8 — убрано дублирование). */
static void apply_settings_from_buffers() {
    auto& st = engine_state();
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        /* Корень нормализуется при СОХРАНЕНИИ, а не только при загрузке
         * (см. Engine::load_settings): человек мог набрать путь без
         * начального слэша, и промпт тогда строится вокруг несуществующего
         * относительно CWD каталога. Нормализация тут же видна в поле:
         * буфер переписывается значением из состояния. */
        st.project_dir = coder::security::normalize_project_dir(s_project_dir);
        st.php_bin = s_php_bin;
        st.wp_site_url = s_site_url;
        st.wp_app_user = s_app_user;
        st.wp_app_password = s_app_password;
        st.deploy_proto = s_deploy_proto;
        st.deploy_host = s_deploy_host;
        st.deploy_user = s_deploy_user;
        st.deploy_pass = s_deploy_pass;
        st.deploy_port = s_deploy_port;
        st.deploy_remote_dir = s_deploy_remote;
        st.wp_local_url = s_local_url;
    }
    /* Поле показывает то, что реально сохранено. */
    std::snprintf(s_project_dir, sizeof(s_project_dir), "%s", st.project_dir.c_str());
    engine().invalidate_prompt_cache();
    /* И9.1: корень проекта входит в состав инструкций (AGENTS.md /
     * CLAUDE.md лежат именно там), поэтому смена корня обязана
     * перечитать их. Отдельно от invalidate_prompt_cache(): тот зовётся
     * ещё и на каждом todowrite, а перечитывать инструкции посреди хода
     * нельзя — это сетевой запрос к URL из настройки. */
    engine().reload_instructions();
    engine().save_settings();
}

/* Команды. */
static void cmd_open_project(void*) {
    if (g_api && g_win_project) g_api->window_set_visible(g_host, g_win_project, 1);
}
static void cmd_open_modules(void*) {
    if (g_api && g_win_modules) g_api->window_set_visible(g_host, g_win_modules, 1);
}
static void cmd_open_tools(void*) {
    if (g_api && g_win_tools) g_api->window_set_visible(g_host, g_win_tools, 1);
}
static void cmd_open_session(void*) {
    if (g_api && g_win_session) g_api->window_set_visible(g_host, g_win_session, 1);
}

/* Выбор корневого каталога через штатный файловый браузер хоста.
 * Колбэк приходит из UI-потока хоста вне текущего кадра, поэтому только
 * копируем путь в буфер и сохраняем — если он безопасен. */
static void on_project_dir_picked(void* /*user_data*/, const char* path) {
    if (!path || path[0] == '\0') return;
    std::snprintf(s_project_dir, sizeof(s_project_dir), "%s", path);
    if (coder::security::is_project_dir_valid(s_project_dir)) {
        apply_settings_from_buffers();
    }
}

static void on_trusted_dir_picked(void* /*user_data*/, const char* path) {
    if (!path || path[0] == '\0') return;
    std::snprintf(s_trusted_dir, sizeof(s_trusted_dir), "%s", path);
}

/* Доступен ли хостовый выбор каталога (поле добавлено в конец ABI). */
static bool host_can_pick_directory() {
    return g_api && g_api->size >= offsetof(LlamaHostApi, dialog_pick_directory) +
                                      sizeof(g_api->dialog_pick_directory) &&
           g_api->dialog_pick_directory != nullptr;
}

/* Доступна ли группировка окон в меню «Окно» (поле добавлено в конец ABI). */
static bool host_can_group_windows() {
    return g_api && g_api->size >= offsetof(LlamaHostApi, window_set_menu_group) +
                                      sizeof(g_api->window_set_menu_group) &&
           g_api->window_set_menu_group != nullptr;
}

/* --- Окно: Проект --- */
static void render_project() {
    if (!g_api->window_is_visible(g_host, g_win_project)) return;
    ImGui::SetNextWindowSize(ImVec2(520, 420), ImGuiCond_FirstUseEver);
    bool open = true;
    ImGui::Begin("AI Coder — Проект", &open);
    if (!open) g_api->window_set_visible(g_host, g_win_project, 0);

    auto& st = engine_state();

    ImGui::Text("Корневой каталог проекта:");
    ImGui::InputText("##projdir", s_project_dir, sizeof(s_project_dir));
    if (host_can_pick_directory()) {
        ImGui::SameLine();
        if (ImGui::Button("Обзор...##dir")) {
            g_api->dialog_pick_directory(
                g_host, "Выберите корневой каталог проекта",
                s_project_dir[0] != '\0' ? s_project_dir : nullptr,
                on_project_dir_picked, nullptr);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Выбрать каталог в файловом браузере");
    }
    ImGui::SameLine();
    if (ImGui::Button("Сохранить##dir")) {
        if (!coder::security::is_project_dir_valid(s_project_dir)) {
            /* Путь запрещён — не сохраняем. */
        } else {
            apply_settings_from_buffers();
        }
    }
    /* Предупреждение о небезопасном пути. */
    if (!coder::security::is_project_dir_valid(s_project_dir) && s_project_dir[0] != '\0') {
        ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f),
            "! Небезопасный путь — выберите подкаталог проекта");
    }

    ImGui::Text("php-cli:");
    ImGui::InputText("##phpbin", s_php_bin, sizeof(s_php_bin));
    ImGui::SameLine();
    if (ImGui::Button("Авто")) {
        project_detect_php();
        std::snprintf(s_php_bin, sizeof(s_php_bin), "%s", st.php_bin.c_str());
    }

    ImGui::Separator();
    ImGui::Text("Удалённый WP (REST, app_password):");
    ImGui::InputText("Site URL", s_site_url, sizeof(s_site_url));
    ImGui::InputText("Логин", s_app_user, sizeof(s_app_user));
    ImGui::InputText("App password", s_app_password, sizeof(s_app_password));

    ImGui::Separator();
    ImGui::Text("Деплой:");
    ImGui::InputText("Proto", s_deploy_proto, sizeof(s_deploy_proto));
    ImGui::InputText("Host", s_deploy_host, sizeof(s_deploy_host));
    ImGui::InputText("User", s_deploy_user, sizeof(s_deploy_user));
    ImGui::InputText("Pass", s_deploy_pass, sizeof(s_deploy_pass));
    ImGui::InputText("Port", s_deploy_port, sizeof(s_deploy_port));
    ImGui::InputText("Remote dir", s_deploy_remote, sizeof(s_deploy_remote));

    ImGui::Text("Локальный сайт:");
    ImGui::InputText("##local", s_local_url, sizeof(s_local_url));

    ImGui::Separator();
    ImGui::Text("Системный промпт агента:");
    if (ImGui::InputTextMultiline("##agent_prompt", s_agent_prompt, sizeof(s_agent_prompt),
                                  ImVec2(-FLT_MIN, 80))) {
        st.agent_system_prompt = s_agent_prompt;
        engine().invalidate_prompt_cache();
        engine().save_settings();
    }
    if (ImGui::Button("Сбросить промпт")) {
        st.agent_system_prompt.clear();
        s_agent_prompt[0] = '\0';
        engine().invalidate_prompt_cache();
        engine().save_settings();
    }
    {
        /* По умолчанию пользовательский текст — ДОПОЛНИТЕЛЬНЫЙ слой:
         * база с контрактом инструментов остаётся. «Заменять» нужно только
         * тем, кто сознательно пишет протокол сам; даже тогда проект,
         * AGENTS.md и каталог инструментов остаются. */
        bool replace = st.prompt_override_replace;
        if (ImGui::Checkbox("Заменять базовый промпт", &replace)) {
            st.prompt_override_replace = replace;
            engine().invalidate_prompt_cache();
            engine().save_settings();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Снято (по умолчанию): текст добавляется к "
                              "базовому промпту. Включено: заменяет только "
                              "базовый протокол.");
    }

    ImGui::Separator();
    ImGui::Text("Доверенные каталоги (без подтверждения прав):");
    ImGui::InputText("##trusted", s_trusted_dir, sizeof(s_trusted_dir));
    if (host_can_pick_directory()) {
        ImGui::SameLine();
        if (ImGui::Button("Обзор...##trusted")) {
            g_api->dialog_pick_directory(
                g_host, "Выберите доверенный каталог",
                s_trusted_dir[0] != '\0' ? s_trusted_dir : nullptr,
                on_trusted_dir_picked, nullptr);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Выбрать каталог в файловом браузере");
    }
    ImGui::SameLine();
    if (ImGui::Button("Добавить##trusted")) {
        if (s_trusted_dir[0] != '\0') {
            std::string p = s_trusted_dir;
            if (p.back() != '*') p += "/*";
            {
                auto& st2 = engine_state();
                std::lock_guard<std::mutex> lk(st2.mtx);
                st2.allowed_external_paths.push_back(p);
            }
            engine().save_settings();
            s_trusted_dir[0] = '\0';
        }
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Например: /home/user/sites/* или /var/www/*\n"
                          "Подкаталоги такого каталога не будут спрашивать права.");
    {
        auto& st2 = engine_state();
        std::lock_guard<std::mutex> lk(st2.mtx);
        for (size_t i = 0; i < st2.allowed_external_paths.size(); ++i) {
            ImGui::Text("%s", st2.allowed_external_paths[i].c_str());
            ImGui::SameLine();
            std::string btn = "Удалить##trusted" + std::to_string(i);
            if (ImGui::SmallButton(btn.c_str())) {
                st2.allowed_external_paths.erase(st2.allowed_external_paths.begin() + i);
                engine().save_settings();
                break;
            }
        }
    }

    ImGui::Separator();
    ImGui::TextDisabled("Корень: %s", st.project_dir.c_str());

    /* Настройки агента (5.3): лимиты, переопределяют дефолты core/limits.h.
     *
     * И11.12: лок берётся на ЧТЕНИЕ ДВУХ ЧИСЕЛ и отпускается до отрисовки.
     * `ImGui::InputInt` под `st.mtx` означал, что каждое нажатие клавиши в
     * этом поле ждёт, пока агент отпустит мьютекс, — то есть окно,
     * зависшее на чужом локе (D-6/D1). Обратная запись тоже вне лока:
     * `engine().save_settings()` пишет в настройки хоста, и делать это,
     * держа чужой мьютекс, — значит зажать его ещё и на время записи. */
    ImGui::Separator();
    ImGui::Text("Агент:");
    {
        int steps = 0;
        int budget_kb = 0;
        {
            std::lock_guard<std::mutex> lk(st.mtx);
            steps = st.max_steps;
            budget_kb = (int)(st.session_budget / 1024);
        }
        if (ImGui::InputInt("Лимит шагов", &steps, 1, 5)) {
            if (steps < 1) steps = 1;
            if (steps > 100) steps = 100;
            {
                std::lock_guard<std::mutex> lk(st.mtx);
                st.max_steps = steps;
            }
            engine().save_settings();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Максимум шагов ReAct-цикла на задачу (по умолчанию 20)");
        if (ImGui::InputInt("Бюджет сессии (КБ)", &budget_kb, 8, 64)) {
            if (budget_kb < 8) budget_kb = 8;
            {
                std::lock_guard<std::mutex> lk(st.mtx);
                st.session_budget = (size_t)budget_kb * 1024;
            }
            engine().save_settings();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Бюджет символов истории сессии — при превышении старые RESULT помечаются");
    }

    /* Профиль видимости инструментов (И15.2). */
    {
        char buf[32];
        std::string profile;
        {
            std::lock_guard<std::mutex> lk(st.mtx);
            profile = st.tool_profile;
        }
        const char* items[] = {"basic", "extended"};
        int idx = (profile == "basic") ? 0 : 1;
        if (ImGui::Combo("Профиль инструментов", &idx, items, 2)) {
            {
                std::lock_guard<std::mutex> lk(st.mtx);
                st.tool_profile = items[idx];
            }
            engine().save_settings();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("basic — ~15 базовых инструментов; extended — все.\\n"
                              "Для облачных моделей по умолчанию basic.");
    }

    ImGui::Spacing();
    if (ImGui::Button("Сохранить все настройки")) {
        apply_settings_from_buffers();
    }

    ImGui::End();
}

/* --- Окно: Модули --- */
static void render_modules() {
    if (!g_api->window_is_visible(g_host, g_win_modules)) return;
    ImGui::SetNextWindowSize(ImVec2(400, 300), ImGuiCond_FirstUseEver);
    bool open = true;
    ImGui::Begin("AI Coder — Модули", &open);
    if (!open) g_api->window_set_visible(g_host, g_win_modules, 0);

    auto& st = engine_state();
    const auto& modules = ModuleRegistry::instance().modules();

    ImGui::Text("Активный модуль:");
    ImGui::Separator();

    for (const auto* mod : modules) {
        bool active = (st.active_module == mod->name);
        if (ImGui::RadioButton(mod->display_name, active)) {
            st.active_module = mod->name;
            SkillsManager::instance().set_module(mod->name);
            engine().invalidate_prompt_cache();
            /* save_settings() ниже сохранит и модуль, и набор навыков:
             * save_skills_settings() вызывается из него. */
            engine().save_settings();
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", mod->description);
    }

    if (modules.empty()) {
        ImGui::TextDisabled("Нет зарегистрированных модулей");
    }

    ImGui::Separator();
    ImGui::Text("Инструментов: %zu", ToolsRegistry::instance().list_tools().size());
    ImGui::Text("Навыков: %zu", SkillsManager::instance().all_skills().size());

    ImGui::End();
}

/* --- Окно: Инструменты --- */
static void render_tools() {
    if (!g_api->window_is_visible(g_host, g_win_tools)) return;
    ImGui::SetNextWindowSize(ImVec2(400, 400), ImGuiCond_FirstUseEver);
    bool open = true;
    ImGui::Begin("AI Coder — Инструменты", &open);
    if (!open) g_api->window_set_visible(g_host, g_win_tools, 0);

    auto tools = ToolsRegistry::instance().list_tools();
    ImGui::Text("Зарегистрированные инструменты (%zu):", tools.size());
    ImGui::Separator();

    ImGui::BeginChild("tools_list", ImVec2(0, -110), ImGuiChildFlags_Borders);
    for (const auto& t : tools) {
        ImGui::BulletText("%s", t.c_str());
    }
    ImGui::EndChild();

    ImGui::Text("Навыки (включены в промпт):");
    const auto& active = SkillsManager::instance().active_skills();
    for (const auto& name : active) {
        ImGui::BulletText("%s", name.c_str());
    }

    ImGui::End();
}

/* --- Окно: Сессия (5.1) --- */
/* И10.5: diff по уровням стека сессии. И11.1: виджет diff.
 *
 * Задача 10.5 — «diff для каждого снапшота доступен UI», и здесь ровно
 * «доступен»: список уровней, по кнопке — что изменит отмена этого
 * уровня. Дальше И11.1 заменила простой текст на виджет: строки с тематизацией
 * по виду, номера с разной окраской и переключатель переноса.
 *
 * Рисование — тонкий слой. Всё решение (разбор патча на строки с видом и
 * номерами, срезание общего отступа, цвет по виду, ширина колонки номеров и
 * ширина содержимого) лежит в core/diff.h и покрыто проверками, потому что
 * тестового харнесса для ImGui нет, а 11.13 будет сверять именно готовую
 * строку. Здесь остаётся три вещи: позвать core, покрасить и напечатать.
 *
 * Два правила, которые видны в этой функции и обязаны быть названы:
 *   - `state_.mtx` НЕ держится на время подсчёта: снимки читаются под
 *     локом, а diff считает Engine::level_diff уже без него (правило 3
 *     SESSION_START, тот же висящий UI, что закрыл D1);
 *   - отчёт с `truncated` показывается как НЕПОЛНЫЙ, и пропущенные
 *     файлы называются числом. Молчаливое усечение выглядело бы как
 *     «изменилось вот столько», и человек нажал бы «отменить» не
 *     зная, что вернётся. */
static bool s_diff_loaded = false;
static size_t s_diff_index = 0;
static snapshot::DiffReport s_diff_report;
/* Перенос строк в виджете diff. По умолчанию ВКЛЮЧЁН, и это решение, а не
 * умолчание ImGui: без переноса длинная строка обрезается по краю окна, и
 * конец правки не виден вовсе — то есть человек нажимает «отменить», не
 * прочитав того, что отменит. */
static bool s_diff_word_wrap = true;

/* Строки одного файла: тематизация по виду, номера, перенос.
 *
 * Ширина содержимого задаётся по самой широкой строке блока, и это нужно
 * только БЕЗ переноса: строка должна помещаться целиком, иначе полоса
 * прокрутки не появится и конец правки просто пропадёт. */
static void render_diff_rows(const coder::diff::FileDiff& fd) {
    std::vector<coder::diff::DiffRow> rows =
        coder::diff::parse_unified(fd.patch);
    const size_t trimmed = coder::diff::trim_diff(rows);
    const coder::diff::DiffGutter gutter = coder::diff::diff_number_gutter(rows);
    /* И11.2: блоки правки. Их вид («замена», «вставка», «удаление») и полоса
     * под строкой решаются в core: подсветка должна отличать ЗАМЕНУ от
     * удаления, а по роли строки их не отличить — обе Removed. */
    const std::vector<coder::diff::DiffChangeBlock> blocks =
        coder::diff::diff_change_blocks(rows);

    ImGui::Checkbox("Перенос строк##diff_wrap", &s_diff_word_wrap);
    ImGui::SameLine();
    if (trimmed > 0) {
        ImGui::TextDisabled("срезано общих отступов: %zu", trimmed);
    } else {
        ImGui::TextDisabled("общих отступов нет");
    }

    if (!s_diff_word_wrap) {
        const float char_w = ImGui::CalcTextSize("0").x;
        const size_t cols = coder::diff::diff_content_width(rows, gutter);
        ImGui::SetNextWindowContentSize(
            ImVec2(static_cast<float>(cols + 1) * char_w, 0.0f));
    }
    ImGui::BeginChild("##diff_rows", ImVec2(0, 0), ImGuiChildFlags_None,
                      ImGuiWindowFlags_HorizontalScrollbar);
    /* 0.0f — перенос по краю окна; отрицательное — не переносить вовсе. */
    ImGui::PushTextWrapPos(s_diff_word_wrap ? 0.0f : -1.0f);
    size_t block = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        const coder::diff::DiffRow& row = rows[i];
        /* Подпись блока — один раз, на его первой строке. */
        if (block < blocks.size() && blocks[block].first == i) {
            ImGui::TextColored(ImVec4(0.62f, 0.62f, 0.68f, 1.0f), "%s",
                               coder::diff::diff_change_label(blocks[block])
                                   .c_str());
            ++block;
        }
        const coder::diff::DiffColor c = coder::diff::diff_role_color(row.role);
        /* Полоса подсветки «до/после» — ПОД текстом, а не вместо него:
         * текст остаётся тем же цветом, что в 11.1, а полоса показывает,
         * к какой стороне правки строка относится. Рисуется ДО текста, иначе
         * полупрозрачная заливка легла бы поверх букв. */
        const coder::diff::DiffColor band = coder::diff::diff_change_color(
            coder::diff::diff_row_change(blocks, i), row.role);
        if (band.a > 0.0f) {
            const ImVec2 pos = ImGui::GetCursorScreenPos();
            const float width = ImGui::GetContentRegionAvail().x;
            const float pad = ImGui::GetStyle().FramePadding.x;
            auto channel = [](float v) { return static_cast<int>(v * 255.0f + 0.5f); };
            ImGui::GetWindowDrawList()->AddRectFilled(
                ImVec2(pos.x - pad, pos.y),
                ImVec2(pos.x + width + pad,
                       pos.y + ImGui::GetTextLineHeight()),
                IM_COL32(channel(band.r), channel(band.g), channel(band.b),
                         channel(band.a)));
        }
        ImGui::TextColored(ImVec4(c.r, c.g, c.b, c.a), "%s",
                           coder::diff::format_diff_row(row, gutter).c_str());
    }
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
}

static void render_snapshot_diff() {
    size_t levels = 0;
    size_t position = 0;
    {
        auto& st = engine_state();
        std::lock_guard<std::mutex> lk(st.mtx);
        levels = st.undo_stack.size();
        position = st.undo_stack.position();
    }
    /* Позиция могла уехать (агент сделал шаг), и прежний отчёт тогда
     * показывал бы чужой уровень. */
    if (s_diff_loaded && s_diff_index < levels) {
        s_diff_loaded = false;
    }
    if (levels == 0) {
        s_diff_loaded = false;
        return;
    }

    char title[96];
    std::snprintf(title, sizeof(title), "Снапшоты: уровень %zu из %zu",
                  position + 1, levels);
    if (!ImGui::TreeNodeEx(title, ImGuiTreeNodeFlags_DefaultOpen)) return;

    if (ImGui::Button("Что вернёт отмена текущего шага")) {
        s_diff_index = position;
        s_diff_report = engine().level_diff(position);
        s_diff_loaded = true;
    }
    if (!s_diff_loaded) {
        ImGui::TextDisabled("diff считается по кнопке: он читает диск, а окно"
                            " не должно делать это на каждом кадре");
        ImGui::TreePop();
        return;
    }
    if (!s_diff_report.ok) {
        ImGui::TextColored(ImVec4(0.9f, 0.5f, 0.4f, 1.0f), "%s",
                           s_diff_report.reason.c_str());
        ImGui::TreePop();
        return;
    }
    char head[160];
    std::snprintf(head, sizeof(head), "Файлов: %zu, +%zu −%zu", s_diff_report.files.size(),
                  s_diff_report.additions(), s_diff_report.deletions());
    ImGui::Text("%s", head);
    if (s_diff_report.truncated) {
        ImGui::TextColored(ImVec4(0.9f, 0.7f, 0.3f, 1.0f),
                           "Показаны не все файлы: ещё %zu (предел — показывать,"
                           " сколько влезло)", s_diff_report.omitted);
    }
    for (const coder::diff::FileDiff& fd : s_diff_report.files) {
        ImGui::PushID(fd.file.c_str());
        char line[256];
        std::snprintf(line, sizeof(line), "%s  +%zu −%zu", fd.file.c_str(),
                      fd.additions, fd.deletions);
        if (ImGui::TreeNodeEx(line, ImGuiTreeNodeFlags_DefaultOpen)) {
            if (!fd.note.empty()) {
                ImGui::TextColored(ImVec4(0.9f, 0.7f, 0.3f, 1.0f), "%s",
                                   fd.note.c_str());
            }
            /* И11.1: настоящий виджет. Строки, номера, тематизация и
             * перенос решаются в core/diff.h; двоичный файл, изменение
             * прав и обрезанный патч приходят с пустым `patch`, и для них
             * выше сказано почему — здесь строк нет и рисовать нечего. */
            render_diff_rows(fd);
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    ImGui::TreePop();
}

/* --- И11.2: правки по вызовам (`ToolOutput::metadata.filediff`) ---
 *
 * Задача 11.2 — «подсветка diff до/после; diff приходит из
 * `metadata.filediff`». Данные приходят оттуда и разбираются ОДНИМ
 * вызовом `diff::filediff_from_metadata`: форма `filediff` объявлена в
 * core/diff.h и читается там же, и окно не должно знать, что там внутри
 * объекта (Д2, Д12).
 *
 * Правило блокировок — то же, что у diff уровней выше, и по той же
 * причине: `state_.mtx` берётся на КОПИЮ метаданных и отпускается, а
 * разбор патчей идёт уже без него. Разбор держит лок — то же, за что
 * закрыли D1 (окно, ждущее мьютекс агента).
 *
 * Предел — `limits::kMaxToolDiffCalls`, и пропущенное называется числом:
 * панель показывает последние вызовы, и молчаливая часть списка выглядела
 * бы как «агент правил вот столько». */
namespace {

struct ToolDiffEntry {
    std::string tool;
    std::string call_id;
    std::vector<coder::diff::FileDiff> files;
    std::string note;   /* оговорки чтения: счётчики, пропущенные записи */
};

/* Копия метаданных вызова под локом — ровно столько записей, сколько
 * панель покажет. `out` заполняется уже без лока. */
std::vector<ToolDiffEntry> collect_tool_diffs(size_t* omitted_calls) {
    std::vector<ToolDiffEntry> entries;
    size_t kept_calls = 0, kept_files = 0, dropped = 0;
    {
        auto& st = engine_state();
        std::lock_guard<std::mutex> lk(st.mtx);
        for (const Message& m : st.session) {
            for (const MessagePart& p : m.parts) {
                if (!p.is(PartKind::Tool) || !p.has_result()) continue;
                const json::JsonValue& md = p.output().metadata;
                const json::JsonValue* list =
                    md.is_object() ? md.find("filediff") : nullptr;
                if (list == nullptr || !list->is_array()) continue;
                /* Проверка предела — до копии метаданных: копировать всё
                 * содержимое сессии ради десяти показываемых блоков значило
                 * бы платить за невидимое. */
                if (kept_calls >= limits::kMaxToolDiffCalls ||
                    kept_files + list->size() > limits::kMaxDiffFiles) {
                    ++dropped;
                    continue;
                }
                ToolDiffEntry e;
                e.tool = p.tool_name();
                e.call_id = p.call_id();
                coder::json::JsonValue copied = md;
                std::vector<coder::diff::FileDiff> files;
                diff::filediff_from_metadata(copied, &files, &e.note);
                if (files.empty()) continue;
                kept_calls += 1;
                kept_files += list->size();
                e.files = std::move(files);
                entries.push_back(std::move(e));
            }
        }
    }
    *omitted_calls = dropped;
    return entries;
}

} // namespace

/* И11.11: «Правки по вызовам» должны раскрываться по Ctrl+O, а окно Сессии —
 * подниматься. Обе вещи — ВИД, а не свойство сессии, поэтому живут в окне
 * рядом с `s_show_details` и по той же причине. Флаг одноразовый: раскрыв
 * панель один раз, человек дальше открывает и закрывает её сам, и клавиша не
 * должна воевать с ним за узел. */
static bool s_force_open_diffs = false;

/* И11.11: окно Сессии после Ctrl+O. Фокус ставится при отрисовке, а не в
 * обработчике: `window_set_focus` в ABI хоста нет, а окно, которого ещё не
 * видно, нечего фокусировать (ImGui всё равно не знает про окно до
 * `Begin`). Заголовок — тот же, что регистрируется в `init_windows`. */
static bool s_focus_session_window = false;
static const char kSessionTitle[] = "AI Coder — Сессия";

static void render_tool_diffs() {
    size_t omitted = 0;
    const std::vector<ToolDiffEntry> entries = collect_tool_diffs(&omitted);

    char head[96];
    std::snprintf(head, sizeof(head), "Правки по вызовам: %zu вызовов",
                  entries.size());
    /* И11.11: раскрытие по требованию. `ImGuiCond_Always` сбрасывает и
     * состояние узла, поэтому флаг снимается сразу — иначе панель
     * возвращалась бы к закрытой только после щелчка по узлу, то есть
     * Ctrl+O работал бы через раз. */
    if (s_force_open_diffs) {
        ImGui::SetNextItemOpen(true, ImGuiCond_Always);
        s_force_open_diffs = false;
    }
    if (!ImGui::TreeNodeEx(head, ImGuiTreeNodeFlags_DefaultOpen)) return;

    if (entries.empty()) {
        ImGui::TextDisabled("пишущих вызовов с diff в сессии нет");
        ImGui::TreePop();
        return;
    }
    if (omitted > 0) {
        ImGui::TextColored(ImVec4(0.9f, 0.7f, 0.3f, 1.0f),
                           "Показаны последние вызовы: ещё %zu осталось за "
                           "кадром (предел — показывать, сколько влезло)",
                           omitted);
    }
    for (const ToolDiffEntry& e : entries) {
        ImGui::PushID(e.call_id.c_str());
        char line[192];
        std::snprintf(line, sizeof(line), "%s — файлов: %zu", e.tool.c_str(),
                      e.files.size());
        if (ImGui::TreeNodeEx(line, ImGuiTreeNodeFlags_DefaultOpen)) {
            if (!e.note.empty()) {
                ImGui::TextColored(ImVec4(0.9f, 0.7f, 0.3f, 1.0f), "%s",
                                   e.note.c_str());
            }
            for (const coder::diff::FileDiff& fd : e.files) {
                ImGui::PushID(fd.file.c_str());
                char fline[320];
                std::snprintf(fline, sizeof(fline), "%s  +%zu −%zu",
                              fd.file.c_str(), fd.additions, fd.deletions);
                if (ImGui::TreeNodeEx(fline, ImGuiTreeNodeFlags_DefaultOpen)) {
                    /* Двоичный файл, изменение прав, обрезанный патч и
                     * «прав не было» приходят с пустым `patch`: строк нет, и
                     * вместо них показывается причина (граница 2 шапки
                     * core/diff.h). */
                    if (!fd.note.empty()) {
                        ImGui::TextColored(ImVec4(0.9f, 0.7f, 0.3f, 1.0f),
                                           "%s", fd.note.c_str());
                    }
                    render_diff_rows(fd);
                    ImGui::TreePop();
                }
                ImGui::PopID();
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    ImGui::TreePop();
}

/* Диалог Gate определён ниже и вызывается вложенно из ask-попапа. */
static void render_permission_gate_dialog();

/* --- И11.8: диалог разрешения ---
 *
 * Решение — что показать, какие кнопки есть и что будет с остальными
 * вопросами — принимает `core/permission_panel.h`; здесь только отрисовка
 * готовых полей. Обоснование в шапке того файла.
 *
 * И12.х: отрисовка стала МОДАЛЬНЫМ ПОПАПОМ, а не строками в теле окна.
 * Причина — кнопки. У inline-версии диалога движка кнопки получали ID
 * «подпись##perm<id>», а у диалога PermissionGate подписи были БЕЗ
 * суффикса вообще («Отклонить»); при двух ожидающих вопросах (движок +
 * Gate) или при повторном вопросе в том же окне чата ImGui строил
 * элементы с совпадающими ID в одном скоупе, и клик уходил не той
 * кнопке. Модал закрывает весь класс сразу:
 *   - у попапа один стабильный ID (##-суффикс), один на окно;
 *   - кнопки живут в скоупе попапа, где у каждой свой ID, и суффикс
 *     есть у каждой из них;
 *   - вопрос ждёт воркер (спит на condvar), и «утащить» его кликом мимо
 *     нельзя: модал сам по клику вне окна не закрывается (imgui.h:
 *     BeginPopupModal — «cannot be closed by user»), а OpenPopup каждый
 *     кадр держит его открытым, пока вопрос не отвечен (повторный
 *     OpenPopup для уже открытого попапа ImGui обрабатывает без сброса
 *     позиции — imgui.cpp, OpenPopupEx, ветка keep_existing);
 *   - два вопроса одновременно рисуются двумя попапами друг над другом,
 *     а не вперемешку строками в теле окна.
 *
 * ПРАВКА И13.х — ПОЧЕМУ ЕДИНАЯ ТОЧКА ВХОДА И ВЛОЖЕННЫЙ GATE.
 * Первая версия модала рисовалась из ДВУХ мест (окно «Сессия» и чат хоста
 * через render_extras) двумя попапами на УРОВНЕ 0 стека попапов, и на
 * двух ждущих вопросах сразу они стреляли друг в друга: OpenPopup на
 * уровне 0 для уже открытого ЧУЖОГО попапа не берёт ветку keep_existing
 * (импли восстанавливает её только для СЕБЯ), а зовёт ClosePopupToLevel
 * и переоткрывает свой. Каждый кадр попап Gate закрывал попап движка и
 * наоборот — оба были «appearing» каждый кадр: постоянное переоткрытие,
 * прыжки поверх друг друга и пульсация затемнения (DimBgRatio сбрасывался
 * на каждом переоткрытии). Второй дефект той версии: ID попапа скоупится
 * родительским окном (GetID от IDStack), поэтому попап, открытый из окна
 * «Сессия», не был виден как открытый из чата — и ветка закрытия
 * (`BeginPopupModal` + CloseCurrentPopup при пропавшем вопросе) молча
 * промахивалась, оставляя мёртвый модал висеть над всем интерфейсом.
 * Теперь ровно ОДНА точка вызова (render_permission_dialogs, ниже) и
 * РОВНО ОДИН невидимый родительский скоуп, а второй вопрос рисуется
 * ВЛОЖЕННЫМ попапом внутри скоупа первого (уровень 1) — на уровне 0 живёт
 * максимум один попап плагина, дуэль возможна только с чужими попапами
 * хоста, а они закрываются однократно при появлении модала, как и
 * положено модалу.
 *
 * Порядок отрисовки окон (bring-to-front) управляется фокусом: попап
 * поднимается наверх при появлении, и per-frame `SetNextWindowFocus`
 * здесь НЕ ставится: FocusWindow попапа каждый кадр зовёт
 * ClosePopupsOverWindow и закрывает вложенный попап Gate, что возвращает
 * мерцание (проверено на импли 1.92.6).
 *
 * Снимок берётся ДО отрисовки и БЕЗ `st.mtx`: PermissionEngine живёт под
 * своим мьютексом и правилу D-6 не подчиняется — вычисления отдельно,
 * рисование отдельно.
 *
 * Возвращает true, когда вопрос движка ждёт и попап открыт (включая
 * вложенный вопрос Gate); false — когда вопроса нет. */
static void render_sudo_dialog();

static bool render_permission_dialog() {
    static const char* kAskPopup = "Разрешение агенту##wp_perm_ask";
    const coder::permission_panel::Panel panel =
        coder::permission_panel::build(engine().permission_pending());
    if (!panel.visible) {
        /* Вопрос ушёл (ответили/каскад) между кадрами — закрыть попап
         * самим: сам по себе модал не закрывается, и мёртвое окно висело
         * бы над чатом до перезапуска. Скоуп один и тот же каждый кадр
         * (см. render_permission_dialogs), поэтому закрытие всегда
         * находит именно тот попап, что открыт. */
        if (ImGui::BeginPopupModal(kAskPopup, nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        return false;
    }
    /* Вопрос ждёт — попап держим открытым каждый кадр. */
    ImGui::OpenPopup(kAskPopup);
    if (!ImGui::BeginPopupModal(kAskPopup, nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize)) {
        return false;
    }

    ImGui::TextUnformatted(panel.ask.headline.c_str());
    if (!panel.ask.metadata.empty()) {
        ImGui::TextWrapped("%s", panel.ask.metadata.c_str());
    }
    for (const std::string& pat : panel.ask.patterns) {
        ImGui::TextDisabled("шаблон: %s", pat.c_str());
    }
    if (!panel.ask.suggest_line.empty()) {
        ImGui::TextDisabled("%s", panel.ask.suggest_line.c_str());
    }
    /* Каскад назван ДО кнопок, а не после нажатия: «Отклонить» без этой
     * строки тихо убивает ещё N вопросов, которых человек не видел. */
    if (!panel.ask.cascade_line.empty()) {
        ImGui::TextDisabled("%s", panel.ask.cascade_line.c_str());
    }

    /* Ответ идёт по id, а не по позиции: очередь меняется между кадром и
     * кликом (каскад снимает вопросы пачкой), и ответ по позиции ушёл бы
     * не тому. Суффикс ## у каждой кнопки: скоуп попапа один на вопрос,
     * и даже внутри него ID строится из полной подписи. */
    if (ImGui::SmallButton((panel.ask.once_label + "##ask_once").c_str())) {
        engine().permission_reply(panel.ask.id, coder::PermissionReply::Once);
        ImGui::CloseCurrentPopup();
    }
    /* Кнопки «Всегда» нет, когда записывать нечего (пустой suggested):
     * показать её — значит пообещать постоянное разрешение, которого не
     * будет. На doom_loop она была в точности «Разрешить разово». */
    if (panel.ask.can_always) {
        ImGui::SameLine();
        if (ImGui::SmallButton((panel.ask.always_label + "##ask_always").c_str())) {
            engine().permission_reply(panel.ask.id, coder::PermissionReply::Always);
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::SameLine();
    if (ImGui::SmallButton((panel.ask.reject_label + "##ask_reject").c_str())) {
        engine().permission_reply(panel.ask.id, coder::PermissionReply::Reject);
        ImGui::CloseCurrentPopup();
    }
    /* Второй ждущий вопрос (Gate) — ВЛОЖЕННЫМ попапом над этим: его
     * OpenPopup живёт на уровне 1 внутри скоупа ask и не стреляет в
     * чужой попап уровня 0. Когда вопроса движка нет, Gate рисуется
     * отдельно на уровне 0 (см. render_permission_dialogs). */
    render_permission_gate_dialog();
    /* Пароль sudo — тем же модальным стеком: когда вопрос разрешения уже
     * открыт, вложенный попап не воюет с ним за уровень 0. */
    render_sudo_dialog();
    ImGui::EndPopup();
    return true;
}

/* Диалог «Доступ за пределами проекта» (PermissionGate).
 *
 * Вопрос ставится инструментом в `state_.pending_permission_path`, воркер
 * просыпается на permission_cv и без ответа человека ждёт вечно
 * (первая причина «агент завис»). Тело — та же отрисовка, что раньше
 * жила строкой в render_session: решение о кнопках не уехало, а общий
 * вид нужен в двух окнах (см. render_permission_dialogs_extras).
 *
 * И12.х: модальный попап по тем же причинам, что и у диалога движка
 * (см. шапку render_permission_dialog) — у inline-версии кнопки были с
 * фиксированными подписями без ##-суффикса.
 *
 * И13.х: зовётся ИЗ ДВУХ МЕСТ, но никогда не в одном кадре дважды:
 *   - когда вопроса движка нет — отдельно, на уровне 0 стека попапов;
 *   - когда оба вопроса ждут — ВНУТРИ скоупа открытого попапа движка
 *     (уровень 1), из render_permission_dialog: вложенный OpenPopup не
 *     трогает чужой уровень 0 и не закрывает попап движка.
 * Уровень попапа определяется местом вызова, поэтому содержимое (и
 * ##-суффиксы кнопок) не зависит от него. */
static void render_permission_gate_dialog() {
    static const char* kGatePopup =
        "Доступ за пределами проекта##wp_perm_gate";
    auto& st = engine_state();
    std::string perm_path;
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        perm_path = st.pending_permission_path;
    }
    if (perm_path.empty()) {
        if (ImGui::BeginPopupModal(kGatePopup, nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        return;
    }
    ImGui::OpenPopup(kGatePopup);
    if (!ImGui::BeginPopupModal(kGatePopup, nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize)) {
        return;
    }

    ImGui::Text("Доступ за пределами проекта:");
    ImGui::TextWrapped("%s", perm_path.c_str());
    if (ImGui::SmallButton("Разрешить (один раз)##gate_once")) {
        engine().permission_allow_once(perm_path);
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Разрешить (всегда)##gate_always")) {
        engine().permission_allow_always(perm_path);
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Отклонить##gate_reject")) {
        engine().permission_reject(perm_path);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

/* Диалог пароля sudo (И13.10).
 *
 * Почему модал, а не строка в чате: пароль нельзя прогонять через
 * контекст модели и журнал событий. Буфер окна затирается сразу после
 * ответа; в движок уходит только id запроса и сам пароль.
 *
 * Снимок запроса приходит из SudoAuth::pending(), который вырезает
 * password: окно физически не может ни показать пароль, ни записать его
 * в лог — в его копии этого поля нет. */
static void render_sudo_dialog() {
    static const char* kSudoPopup = "Пароль sudo##wp_sudo_pass";
    static char s_pass[128] = "";
    static uint64_t s_shown_id = 0;

    const std::vector<coder::SudoRequest> pending = engine().sudo_pending();
    const coder::SudoRequest* req = nullptr;
    for (const auto& r : pending) {
        if (!r.decided) { req = &r; break; }
    }

    if (!req) {
        /* Буфер живёт между кадрами, поэтому при уходе запроса его надо
         * затирать: иначе пароль остался бы в памяти окна до конца
         * сессии — ровно то, чего обещает не делать. */
        if (s_shown_id != 0) {
            volatile char* p = reinterpret_cast<volatile char*>(s_pass);
            for (size_t i = 0; i < sizeof(s_pass); ++i) p[i] = 0;
            s_shown_id = 0;
        }
        if (ImGui::BeginPopupModal(kSudoPopup, nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        return;
    }
    if (req->id != s_shown_id) {
        volatile char* p = reinterpret_cast<volatile char*>(s_pass);
        for (size_t i = 0; i < sizeof(s_pass); ++i) p[i] = 0;
        s_shown_id = req->id;
    }

    ImGui::OpenPopup(kSudoPopup);
    if (!ImGui::BeginPopupModal(kSudoPopup, nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize)) {
        return;
    }

    ImGui::TextUnformatted("Команде нужны права root.");
    ImGui::TextWrapped("%s", req->command.c_str());
    if (!req->error.empty()) {
        ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.35f, 1.0f), "%s",
                           req->error.c_str());
    }
    ImGui::Spacing();
    ImGui::TextDisabled("Пароль уйдёт только процессу sudo и не попадёт"
                        " в чат, журнал или вывод команды.");
    ImGui::PushItemWidth(280);
    const bool enter = ImGui::InputText(
        "##sudo_password", s_pass, sizeof(s_pass),
        ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::PopItemWidth();

    if (ImGui::SmallButton("Выполнить##sudo_ok") ||
        (enter && s_pass[0] != '\0')) {
        if (s_pass[0] != '\0') {
            engine().sudo_reply(req->id, s_pass);
            volatile char* p = reinterpret_cast<volatile char*>(s_pass);
            for (size_t i = 0; i < sizeof(s_pass); ++i) p[i] = 0;
            s_shown_id = 0;
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Отмена##sudo_cancel")) {
        engine().sudo_reject(req->id);
        volatile char* p = reinterpret_cast<volatile char*>(s_pass);
        for (size_t i = 0; i < sizeof(s_pass); ++i) p[i] = 0;
        s_shown_id = 0;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

/* Единая точка вызова обоих диалогов разрешения (И13.х).
 *
 * Вызывается из render_all_windows() КАЖДЫЙ кадр, независимо от
 * видимости окон плагина: модал — окно верхнего уровня, и видимость
 * «Сессии» на него не влияет. Раньше их звали из render_session и из
 * render_extras (окно чата) по очереди — это давало два дефекта сразу:
 * duel OpenPopup на уровне 0 (постоянное переоткрытие = мерцание, см.
 * шапку render_permission_dialog) и чужой скоуп ID после смены окна-
 * владельца (мёртвый модал, который ветка закрытия не находила).
 *
 * Родительский скоуп — невидимое окно-невидимка: OpenPopup требует
 * текущего окна, а после End() последнего окна плагина текущего окна
 * нет. Ровно один Begin/End на кадр даёт попапам ОДИН скоуп всегда,
 * независимо от того, какое окно открыто: ID стабилен, и ветки
 * закрытия находят свои попапы при любом составе открытых окон.
 * Флаги подобраны так, чтобы окно не существовало для человека:
 * не рисуется (NoBackground/NoDecoration), не берёт мышь и навигацию
 * (NoInputs/NoNav), не поднимается по фокусу (NoBringToFrontOnFocus,
 * NoFocusOnAppearing) и не пишется в ini (NoSavedSettings). */
static void render_permission_dialogs() {
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(1, 1));
    const ImGuiWindowFlags kParentFlags = ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoInputs |
        ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings;
    ImGui::Begin("##wp_perm_parent", nullptr, kParentFlags);
    /* Оба вопроса ждут → Gate рисуется вложенным попапом ИЗ ask-попапа
     * (render_permission_dialog), и второй вызов здесь не нужен: он
     * открыл бы попап Gate на уровне 0 и закрыл бы ask — та дуэль,
     * ради которой единая точка и заведена. */
    if (!render_permission_dialog()) {
        render_permission_gate_dialog();
        /* Если висит вопрос Gate, sudo-модал не открываем: два попапа на
         * уровне 0 закроют друг друга (та же дуэль, что закрыта для
         * разрешений). Вопрос пароля появится сразу после ответа Gate. */
        auto& st = engine_state();
        std::string gate_path;
        {
            std::lock_guard<std::mutex> lk(st.mtx);
            gate_path = st.pending_permission_path;
        }
        if (gate_path.empty()) render_sudo_dialog();
    }
    ImGui::End();
}

/* --- И16: модал развилки решений ---
 *
 * Модель задала вопрос инструментом ask_user и ждёт (QuestionEngine).
 * Здесь — ровно то, что просил opencode CLI: варианты списком, лучший
 * помечен «рекомендуется», выбор ЦИФРОЙ 1–9 (или кликом), плюс свободный
 * ответ. Решение «что показать и что значат кнопки» живёт в core
 * (question_engine.h), здесь только отрисовка — тот же расклад, что у
 * диалога разрешений.
 *
 * ПОЧЕМУ МОДАЛ, А НЕ СТРОКИ В ЧАТЕ. Ответ обязан дойти до СПЯЩЕГО на
 * condvar рабочего потока; модал — окно верхнего уровня, его видно при
 * любом составе окон, и «утащить» вопрос кликом мимо нельзя (см. шапку
 * render_permission_dialog). Текст в чате хоста потребовал бы, чтобы
 * плагин читал поле ввода хоста, — а он его не видит.
 *
 * ЦИФРЫ И ПОЛЕ ВВОДА. Когда активно текстовое поле, цифры идут в него
 * (иначе «1» в ответе не напечатать). Проверка `IsAnyItemActive`
 * делается ДО отрисовки поля — то есть отражает прошлый кадр, — и этого
 * достаточно: в кадре, где поле только появилось, оно ещё не активно. */
static void render_question_dialog() {
    static const char* kPopup = "Вопрос агента##wp_question";
    /* Локальное состояние выбора — ПО id вопроса: когда первый вопрос
     * отвечен и появляется следующий, чекбоксы и поле должны быть пустыми,
     * а не нести выбор от прошлого. */
    static uint64_t s_q_id = 0;
    static std::vector<char> s_q_sel;
    static char s_q_free[1024] = "";

    std::vector<QuestionRequest> pend = engine().question_pending();
    const QuestionRequest* first = nullptr;
    for (const QuestionRequest& r : pend) {
        if (r.decided) continue;
        if (!first) first = &r;
    }
    if (!first) {
        /* Вопрос ушёл между кадрами — закрыть попап самим: модал сам по
         * себе не закрывается, и мёртвое окно висело бы над чатом. */
        if (ImGui::BeginPopupModal(kPopup, nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        return;
    }

    ImGui::OpenPopup(kPopup);
    if (!ImGui::BeginPopupModal(kPopup, nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize)) {
        return;
    }

    const QuestionRequest& r = *first;
    if (r.id != s_q_id) {
        s_q_id = r.id;
        s_q_sel.assign(r.options.size(), 0);
        s_q_free[0] = '\0';
    }

    /* Заголовок и текст — как есть: их собрала модель, окно не решает. */
    if (!r.header.empty()) ImGui::TextUnformatted(r.header.c_str());
    ImGui::TextWrapped("%s", r.question.c_str());
    ImGui::Separator();

    /* Цифровой выбор — только когда поле ввода НЕ активно. */
    int key_choice = 0;
    if (!ImGui::IsAnyItemActive()) {
        const int n = static_cast<int>(r.options.size()) < 9
                          ? static_cast<int>(r.options.size())
                          : 9;
        for (int i = 0; i < n; ++i) {
            if (ImGui::IsKeyPressed(
                    static_cast<ImGuiKey>(ImGuiKey_1 + i))) {
                key_choice = i + 1;
                break;
            }
        }
    }

    bool answered = false;
    std::vector<size_t> chosen;
    std::string custom;

    for (size_t i = 0; i < r.options.size() && i < 9; ++i) {
        ImGui::PushID(static_cast<int>(i));
        const QuestionOption& opt = r.options[i];
        /* Подпись с номером: «1. …» — цифра слева и есть подсказка, что
         * нажать можно её. Рекомендация — словом, а не цветом: цвет
         * слепнет на части экранов, а слово читается. */
        std::string line = std::to_string(i + 1) + ". " + opt.label;
        if (static_cast<int>(i) == r.recommended)
            line += "  (рекомендуется)";
        if (r.multiple) {
            /* bool-ом по значению, а не reinterpret_cast<char*>: приведение
             * char* к bool* — UB, а ImGui::Checkbox пишет bool. */
            bool on = s_q_sel[i] != 0;
            if (ImGui::Checkbox(line.c_str(), &on)) s_q_sel[i] = on ? 1 : 0;
        } else {
            if (ImGui::SmallButton(line.c_str())) {
                chosen.push_back(i);
                answered = true;
            }
        }
        if (!opt.description.empty()) {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", opt.description.c_str());
        }
        ImGui::PopID();
    }

    /* Цифра при multiple — ПЕРЕКЛЮЧАЕТ вариант, а не отвечает сразу:
     * «можно несколько» иначе нельзя было бы набрать. */
    if (r.multiple && key_choice > 0) {
        size_t idx = static_cast<size_t>(key_choice - 1);
        if (idx < s_q_sel.size()) s_q_sel[idx] = s_q_sel[idx] ? 0 : 1;
    } else if (!r.multiple && key_choice > 0) {
        chosen.push_back(static_cast<size_t>(key_choice - 1));
        answered = true;
    }

    /* Свободный ответ — всегда доступен (как в opencode). */
    ImGui::SetNextItemWidth(-90);
    ImGui::InputText("##qfree", s_q_free, sizeof(s_q_free));
    ImGui::SameLine();
    if (ImGui::SmallButton("Ответить##qfree_ok")) {
        if (s_q_free[0] != '\0') {
            custom = s_q_free;
            answered = true;
        }
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Свой вариант ответа (перекрывает выбор из списка).");

    if (r.multiple) {
        if (ImGui::SmallButton("Готово##qmulti_ok")) {
            for (size_t i = 0; i < s_q_sel.size(); ++i)
                if (s_q_sel[i]) chosen.push_back(i);
            /* Пустой выбор при multiple — это «не ответил», а не «выбрал
             * ноль вариантов»: отвечать пустотой значило бы соврать
             * модели, что человек что-то выбрал. */
            answered = !chosen.empty() || !custom.empty();
        }
    }

    ImGui::SameLine();
    if (ImGui::SmallButton("Отмена##qcancel")) {
        engine().question_cancel(r.id);
        ImGui::CloseCurrentPopup();
        return;
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Закрыть вопрос без ответа.");

    if (answered) {
        engine().question_reply(r.id, chosen, custom);
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndPopup();
}

/* --- И16: список последних сессий (до трёх) ---
 *
 * Загрузка прошлой сессии — ДЕШЁВНАЯ подпись кэша плюс разбор только при
 * смене списка: recent_session_ids делает stat (без чтения файлов), и
 * labels перечитываются, лишь когда набор id изменился. Иначе окно
 * парсило бы по 500 КБ на кадр.
 *
 * Кнопка «Загрузить» доступна, только когда агент НЕ работает: замена
 * истории под идущим ходом сбила бы цикл (он читает state_.session на
 * каждом шаге). */
static void render_recent_sessions() {
    static std::vector<SessionInfo> s_recent;
    static std::string s_sig;

    /* Текущий id — чтобы не предлагать загрузить ту же сессию. */
    std::string cur_id;
    {
        auto& st = engine_state();
        std::lock_guard<std::mutex> lk(st.mtx);
        cur_id = st.session_id;
    }

    if (!ImGui::TreeNodeEx("Прошлые диалоги (вернуться к обсуждению)",
                           ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }

    /* Подписи грузим только когда узел раскрыт: иначе на старте
     * читались бы файлы сессий на каждом первом кадре. */
    const std::vector<std::string> ids = engine().recent_session_ids(5);
    std::string sig;
    for (const std::string& id : ids) sig += id + ";";
    if (sig != s_sig) {
        s_sig = sig;
        s_recent = engine().recent_sessions(5);
    }
    bool any = false;
    for (const SessionInfo& info : s_recent) {
        /* Текущую сессию НЕ прячем: при единственном файле это давало
         * ложное «прошлых сессий нет» (сессия сохранена, но её не видно).
         * Помечаем её и не даём «Загрузить» — загружать нечего. */
        const bool is_cur = (info.id == cur_id);
        any = true;
        ImGui::PushID(info.id.c_str());
        std::string label = info.label.empty() ? "(пустая сессия)" : info.label;
        ImGui::Text("%s", label.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("%s", info.id.c_str());
        if (is_cur) {
            ImGui::SameLine();
            ImGui::TextDisabled("(текущая)");
            ImGui::PopID();
            continue;
        }
        ImGui::SameLine();
        /* Кнопка гаснет, если агент занят: подпись «загрузить» без
         * действия хуже отсутствия кнопки. */
        auto& st = engine_state();
        AgentState phase;
        {
            std::lock_guard<std::mutex> lk(st.mtx);
            phase = st.state;
        }
        const bool busy = cancel::phase_of(phase) == cancel::Phase::Working ||
                          cancel::phase_of(phase) == cancel::Phase::Waiting;
        if (busy) ImGui::BeginDisabled();
        if (ImGui::SmallButton("Загрузить")) {
            std::string err;
            if (!engine().load_session_from(info.id, &err) && !err.empty()) {
                engine().push_event(AgentEvent::Error, err);
            }
        }
        if (busy) ImGui::EndDisabled();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(busy
                ? "Дождитесь, пока агент закончит (или нажмите «Стоп»)."
                : "Сохранить текущую и открыть эту сессию.");
        ImGui::PopID();
    }
    ImGui::TextDisabled("Текущий диалог при загрузке прошлого сохранится.");
    if (!any) ImGui::TextDisabled("прошлых сессий нет");
    if (ImGui::SmallButton("Новая сессия")) {
        engine().start_new_session();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Сохранить текущий диалог и начать новый.");
    ImGui::TreePop();
}

/* --- И11.3: дерево вызовов инструментов по ходам ---
 *
 * Задача — «таймлайн/дерево вызовов по ходам, сворачиваемое, с длительностью
 * и статусом каждого хода». Как в 11.1 и 11.2, решение принимает core
 * (core/timeline.h): что является узлом, какие у вызова статус и
 * длительность, как печатается время и как называется ход. Здесь остаётся
 * позвать core, покрасить и напечатать — иначе 11.13 было бы нечего
 * сверять, потому что тестового харнесса для ImGui нет.
 *
 * Правило блокировок — то же, что у панели правок выше, и по той же
 * причине: под `state_.mtx` берётся ТОЛЬКО проекция (шесть полей на вызов),
 * лок отпускается, а дерево и подписи строятся уже без него. Разбор держит
 * лок — то же, за что закрыли D1 (окно, ждущее мьютекс агента).
 *
 * Лента событий ниже остаётся: она несёт события движка, которых нет в
 * сессии (составление плана, ожидание разрешения, ошибки цикла), и таймлайн
 * их не заменяет.
 *
 * И11.4: вызов стал ВЕТКОЙ, а тело ветки рисует виджет по типу инструмента
 * (core/tool_display.h). Здесь по-прежнему только «позвать core, покрасить,
 * напечатать»: вид строки, подписи и числа решаются в core, потому что
 * 11.13 сверяет готовую строку, а собранную в окне сверять нечем.
 */

/* Раскрытые вызовы — ИДЕНТИФИКАТОРЫ, а не снимки и не тела виджетов.
 *
 * Снимок берётся отдельно и под локом (правило 3 SESSION_START, D1), а
 * список раскрытого — это то, чем окно управляет, и живёт он в UI по
 * определению. Держать здесь готовое тело значило бы завести второе место
 * правды о вызове: тело в кэше окна разошлось бы с сессией, и человек
 * увидел бы вывод, которого вызов уже не даёт. */
static std::vector<std::string> s_open_calls;

/* И11.5: режим показа деталей — переключатель ГЛОБАЛЬНЫЙ, то есть один на
 * панель, а не на вызов. Живёт в окне рядом с раскрытыми ветками и по той
 * же причине, почему живут они: это ВИД, а не свойство сессии, и в файл
 * сессии он не пишется.
 *
 * По умолчанию ВКЛЮЧЕНО (`Details::All`): 11.4 только что отдал тела
 * вызовов, и выключенный по умолчанию режим отнял бы их у того, кто
 * переключатель не трогал. Обоснование и границы режима — в шапке
 * core/timeline.h, где решение и живёт. */
static bool s_show_details = true;

static bool call_is_open(const std::string& call_id) {
    return std::find(s_open_calls.begin(), s_open_calls.end(), call_id) !=
           s_open_calls.end();
}

static void toggle_call(const std::string& call_id) {
    const auto it = std::find(s_open_calls.begin(), s_open_calls.end(), call_id);
    if (it != s_open_calls.end()) {
        s_open_calls.erase(it);
    } else {
        s_open_calls.push_back(call_id);
    }
}

/* Дерево ходов субагента: по КНОПКЕ, а не на каждом кадре.
 *
 * Тот же приём и по той же причине, что у diff уровня (10.5) и панели
 * правок: это чтение с диска, а окно не должно делать его на каждом кадре.
 * Кэш keyed по вызову и по идентификатору сессии: перечитывание при смене
 * идентификатора не даёт показать чужое дерево после «продолжить задачу»
 * (И8.9), где тот же вызов `task` уже ведёт другую сессию. */
struct ChildTree {
    std::string session;
    timeline::Timeline tl;
    std::string note;
    bool loaded = false;
};
static std::map<std::string, ChildTree> s_child_trees;

static std::string subagent_data_dir() {
    const HostCallbacks& cb = engine().callbacks();
    if (!cb.path_data_dir) return std::string();
    return cb.path_data_dir();
}

static void render_child_tree(const std::string& call_id,
                             const tool_display::Widget& w) {
    if (w.child_session.empty()) return;
    if (w.child_pending) {
        /* Фоновая постановка: работа ещё идёт, файла ещё нет. Молчаливая
         * пустота читалась бы как «у субагента не было ходов» — то есть как
         * «дерево пустое», а не как «дерева пока нет». */
        ImGui::TextDisabled("вложенное дерево: субагент ещё работает, файл "
                            "появится после");
        return;
    }
    if (!w.child_saved) {
        /* Фоновая постановка и несохранённая сессия: файла нет, и читать
         * нечего. */
        ImGui::TextDisabled("вложенное дерево: сессия субагента не записана");
        return;
    }
    ChildTree& cached = s_child_trees[call_id];
    if (cached.session != w.child_session) {
        /* Смена идентификатора сбрасывает кэш: показывать дерево прошлой
         * сессии под новым вызовом значило бы соврать о том, что делал
         * субагент. */
        cached = ChildTree();
        cached.session = w.child_session;
    }
    if (!cached.loaded) {
        if (ImGui::Button("Прочитать дерево ходов субагента##child")) {
            SessionFile file;
            std::string error;
            const std::string path = SessionArchive::subagent_file_path(
                subagent_data_dir(), w.child_session);
            /* Тот же путь, что читает resume субагента (core/subagent.cpp):
             * второй способ найти файл сессии стал бы вторым местом одного
             * факта. */
            if (SessionArchive::load(path, file, &error)) {
                cached.tl = timeline::build_timeline(timeline::timeline_source(
                    file.messages, limits::kMaxTimelineTurns));
                cached.note.clear();
            } else {
                cached.note = error;
            }
            cached.loaded = true;
        }
        ImGui::TextDisabled("чтение файла — по нажатию: окно не читает диск "
                            "на каждом кадре");
        return;
    }
    if (!cached.note.empty()) {
        ImGui::TextColored(ImVec4(0.9f, 0.7f, 0.3f, 1.0f), "%s",
                           cached.note.c_str());
        return;
    }
    if (cached.tl.turns.empty()) {
        ImGui::TextDisabled("в файле сессии субагента ходов нет");
        return;
    }
    if (cached.tl.omitted_turns > 0) {
        ImGui::TextColored(ImVec4(0.9f, 0.7f, 0.3f, 1.0f),
                           "Показаны последние ходы субагента: ещё %zu за кадром",
                           cached.tl.omitted_turns);
    }
    /* Тем же деревом, что основное (core/timeline.h): второе дерево вызовов
     * разъехалось бы с первым при первом же новом поле. */
    for (const timeline::Turn& turn : cached.tl.turns) {
        ImGui::PushID(("sub_" + turn.id).c_str());
        if (ImGui::TreeNodeEx(timeline::turn_label(turn).c_str())) {
            for (const timeline::Call& call : turn.calls) {
                const timeline::StatusColor c = timeline::status_color(call.status);
                ImGui::TextColored(ImVec4(c.r, c.g, c.b, 1.0f), "%s",
                                   timeline::call_label(call).c_str());
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
}

/* Тело раскрытого вызова: виджет по типу инструмента. */
static void render_call_body(const timeline::Call& call,
                             const tool_display::Snapshots& shots) {
    const tool_display::CallView* view = nullptr;
    for (const tool_display::CallView& v : shots.views) {
        if (v.call_id == call.call_id) {
            view = &v;
            break;
        }
    }
    if (view == nullptr) {
        /* Снимок берётся ДО отрисовки (лок отпускается до любого вызова
         * ImGui), поэтому тело раскрытого вызова появляется на кадр позже
         * самого раскрытия. Если же вызов попал за предел — об этом говорит
         * шапка панели, молчаливую пустоту здесь показывать нельзя. Слова
         * «раскрытых» здесь нет намеренно (11.5): при выключенных деталях
         * тело нужно и вызову, показанному целиком, а не раскрытому. */
        if (shots.omitted > 0) {
            ImGui::TextDisabled(
                "тело вызова появится на следующем кадре: %zu вызовов за кадром "
                "не показано",
                shots.omitted);
        } else {
            ImGui::TextDisabled("тело вызова появится на следующем кадре");
        }
        return;
    }

    const tool_display::Widget w = tool_display::build(*view);
    /* Подпись тела — СВОЯ строка core-формата, а не та, что в дереве: у
     * дерева она про вызов целиком (имя, состояние, время), а здесь — про то,
     * чем закончился вызов (exit, файлов, пунктов). */
    ImGui::TextUnformatted(w.head.c_str());
    if (!w.note.empty()) {
        ImGui::TextColored(ImVec4(0.9f, 0.7f, 0.3f, 1.0f), "%s",
                           w.note.c_str());
    }
    for (const std::string& line : w.lines) {
        ImGui::TextUnformatted(line.c_str());
    }
    /* Виджет diff — УЖЕ НАПИСАННЫЙ (11.1), тот же, что у панели правок по
     * вызовам: два виджета diff рядом разъехались бы номерами строк и
     * цветами (Д2, Д12). */
    for (const coder::diff::FileDiff& fd : w.files) {
        ImGui::PushID(fd.file.c_str());
        char fline[320];
        std::snprintf(fline, sizeof(fline), "%s  +%zu −%zu", fd.file.c_str(),
                      fd.additions, fd.deletions);
        if (ImGui::TreeNodeEx(fline, ImGuiTreeNodeFlags_DefaultOpen)) {
            if (!fd.note.empty()) {
                ImGui::TextColored(ImVec4(0.9f, 0.7f, 0.3f, 1.0f), "%s",
                                   fd.note.c_str());
            }
            render_diff_rows(fd);
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (w.kind == tool_display::Kind::Task) {
        render_child_tree(call.call_id, w);
    }
}

/* --- И11.7: панель плана с чекбоксами ---
 *
 * Окно рисует ГОТОВОЕ и ничего не решает: что показано, что заблокировано
 * и какой статус получит пункт по клику — всё вычислено в
 * core/todo_panel.h.
 *
 * Единственное действие окна — клик, и оно уходит в
 * `Engine::toggle_todo`, а не правит состояние здесь. Причина в том, что
 * правка без сброса кэша промпта осталась бы для модели невидимой: план
 * печатается в системном промпте, и человек увидел бы отмеченную галочку
 * при плане, о котором модель не знал. Сброс внутри той же функции —
 * поэтому забыть его нельзя. */
static void render_todo_panel() {
    coder::todo_panel::Panel panel;
    {
        auto& st = engine_state();
        std::lock_guard<std::mutex> lk(st.mtx);
        /* Копия, а не ссылка: план переписывает инструмент `todowrite` на
         * потоке агента, и ссылка пережила бы освобождение лока (то же, за
         * что закрыли D1). */
        panel = coder::todo_panel::build(st.todos);
    }
    if (!panel.visible) return;

    if (!ImGui::TreeNodeEx("План задачи", ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }
    ImGui::TextDisabled("%s", panel.counter_line.c_str());

    for (size_t i = 0; i < panel.items.size(); ++i) {
        const coder::todo_panel::Item& item = panel.items[i];
        ImGui::PushID(static_cast<int>(i));
        /* Идентификатор уходит в ImGui как ID, чтобы два пункта с
         * одинаковым текстом не делили одно состояние галочки. */
        ImGui::PushID(item.id.c_str());

        if (item.locked) {
            /* Заблокированный пункт рисуется БЕЗ чекбокса, а не
             * неактивным: неактивный чекбокс выглядит как «можно, но
             * нельзя», и человек тратит клик, чтобы выяснить почему. */
            ImGui::TextDisabled("%s %s (без идентификатора — правка невозможна)",
                                item.checked ? "[x]" : "[ ]", item.content.c_str());
        } else {
            bool checked = item.checked;
            /* Ключ ImGui — идентификатор пункта: без него два
             * одинаковых по тексту пункта делили бы одну галочку, и
             * отметка «прыгала» бы между ними. */
            if (ImGui::Checkbox(("##todo" + item.id).c_str(), &checked)) {
                /* Правку просит ДВИЖОК, а не окно: она обязана сбросить
                 * кэш промпта, а окно про кэш не знает. */
                engine().toggle_todo(item.id);
            }
            ImGui::SameLine();
            /* Статус подписан словами, а не только галочкой: у
             * `in_progress` и `pending` галочка одинаковая, а человек
             * должен видеть разницу. */
            ImGui::TextUnformatted(item.content.c_str());
        }
        ImGui::PopID();
        ImGui::PopID();
    }
    ImGui::TreePop();
}

/* --- И11.9: панель токенов и стоимости ---
 *
 * Снимок и сборка панели.
 *
 * Отдельная функция, а не часть `render_token_panel`, потому что панель
 * рисуется в ДВУХ местах (окно сессии и панель агента в главном окне), а
 * снимок с локом должен быть один: две копии разошлись бы по полям при
 * первой же правке счётчика, и одна из них показывала бы не то, что
 * показала бы другая на том же кадре.
 *
 * Лок берётся и отпускается ВНУТРИ: наружу отдаётся готовая панель, то
 * есть ровно то, что ушло в отрисовку. Держать `state_.mtx` под ImGui
 * нельзя (D1, правило 3 SESSION_START) — мьютекс общий с потоком агента
 * и нерекурсивный. */
static coder::token_panel::Panel take_token_panel() {
    auto& st = engine_state();
    std::lock_guard<std::mutex> lk(st.mtx);
    coder::token_panel::Snapshot snap;
    snap.input = st.total_prompt_tokens;
    snap.output = st.total_completion_tokens;
    snap.reasoning = st.total_reasoning_tokens;
    snap.cache_read = st.total_cache_read_tokens;
    snap.cache_write = st.total_cache_write_tokens;
    snap.tokens_per_second = st.last_tokens_per_second;
    snap.tokens_estimated = st.tokens_estimated;
    /* Живая скорость текущего шага: usage ещё не пришёл, а человек уже
     * смотрит на панель. Считается по chars/4 и подписывается оценкой. */
    if (st.stream_step_timing && st.stream_step_chars > 0) {
        const double live_seconds =
            std::chrono::duration<double>(
                std::chrono::steady_clock::now() - st.stream_step_start)
                .count();
        if (live_seconds > 0.05) {
            snap.live_seconds = live_seconds;
            snap.live_tokens_per_second =
                (static_cast<double>(st.stream_step_chars) / 4.0) / live_seconds;
        }
    }
    snap.response_seconds = st.last_response_time;
    snap.llm_seconds = st.llm_total_time;
    snap.steps = st.steps;
    snap.input_price_per_1m = st.price_input_per_1m;
    snap.output_price_per_1m = st.price_output_per_1m;
    /* Источник контекста и порог окна берутся ТЕМИ ЖЕ функциями, что у
     * компакшна: панель не пересчитывает их своими формулами, иначе её
     * «доля контекста» разошлась бы с порогом, по которому агент сжимает
     * историю (token_panel.h, п. 6). */
    snap.context = coder::compaction::context_usage(st.measured_input_tokens,
                                                    st.session);
    /* Знаменатель панели — РАЗМЕР ОКНА, а не порог сжатия. Порог
     * остаётся отдельным полем для пометки «упирается». */
    snap.context_window = st.model_limits.context;
    snap.context_room = coder::compaction::usable(st.model_limits,
                                                  st.compaction_config);
    return coder::token_panel::build(snap);
}

/* Разделительный цвет для контекста: единственное место в панели, где
 * цвет значим, — порог пройден и дальше история начнёт сжиматься сама. */
static void draw_token_lines(const coder::token_panel::Panel& panel) {
    ImGui::TextUnformatted(panel.input_line.c_str());
    ImGui::TextUnformatted(panel.output_line.c_str());
    /* Стоимость и скорость могут объяснять, почему их нет. Такая строка —
     * не ошибка, поэтому она рисуется обычным цветом, а не красным:
     * красным в этом окне помечают отказ, а здесь всё в порядке. */
    ImGui::TextUnformatted(panel.cost_line.c_str());
    ImGui::TextUnformatted(panel.speed_line.c_str());
    if (panel.context_tight) {
        ImGui::TextColored(ImVec4(0.9f, 0.6f, 0.3f, 1.0f), "%s",
                           panel.context_line.c_str());
    } else {
        ImGui::TextUnformatted(panel.context_line.c_str());
    }
    ImGui::TextDisabled("%s", panel.steps_line.c_str());
}

/* Панель токенов в окне сессии. Здесь НЕТ ни одного решения «что
 * показывать»: лок отпущен до отрисовки, и рисуется то, что вернуло
 * `token_panel::build`.
 *
 * Все числа — за ЗАДАЧУ, а не за сессию: `reset_task_metrics` обнуляет их
 * на каждой задаче. Заголовок говорит об этом прямо, потому что «итого»
 * без уточнения читалось бы как сумма за всё время работы. */
static void render_token_panel() {
    const coder::token_panel::Panel panel = take_token_panel();
    if (!panel.visible) return;

    if (!ImGui::TreeNodeEx("Токены и стоимость (за задачу)",
                           ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }
    draw_token_lines(panel);
    ImGui::TreePop();
}

/* --- И11.10: индикатор отменяемости ---
 *
 * Кнопка «Стоп» одна и та же, а означает разное: ожидание модели рвётся
 * мгновенно, `bash` убивается мгновенно, а запись файла нельзя прервать на
 * середине — там отмена сработает после вызова. Без подписи человек
 * нажимал «Стоп» на `write_file` и видел, что ничего не происходит, и
 * заключал, что кнопка сломана (то же, что в И6.7 с командой, которая
 * продолжала работать в фоне).
 *
 * Снимок берётся ПОД ЛОКОМ и отдаётся копией — тот же довод, что у
 * `take_token_panel` и `render_stream_panel`: `state_.mtx` нерекурсивный
 * и общий с UI-потоком, удерживать его под ImGui нельзя (D1). Полное
 * снятие лока из отрисовки — И11.12.
 *
 * Активный инструмент берётся из ИСТОРИИ (вызов в состоянии Running), а не
 * из отдельного поля состояния: второе место правды разъехалось бы при
 * первой же правке (stream_panel.h, п. 3). */
static coder::cancel::Panel take_cancel_panel() {
    auto& st = engine_state();
    coder::cancel::Snapshot snap;
    /* И11.8: вопрос PermissionEngine — отдельный механизм со своим
     * мьютексом, и его ожидание снимает `cancel_all()`, то есть отмена
     * доходит до него мимо хода. Панели об этом сказать надо: иначе
     * «Стоп» выглядел бы неработающим именно там, где человек ждёт его
     * чаще всего.
     *
     * Список снимается ДО лока состояния, а не внутри: у PermissionEngine
     * своя блокировка, и взять её, держа state_.mtx, — значит встать сразу
     * в два мьютекса (тот же порядок блокировок, что в правиле 3: сначала
     * чужой механизм, потом состояние). `PermissionEngine::ask` берёт
     * state_.mtx сам, и обратный порядок — это взаимный дедлок с
     * UI-потоком. */
    snap.waiting_permission = !engine().permission_pending().empty();
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        snap.phase = coder::cancel::phase_of(st.state);
        snap.state_name = coder::agent_state_name(st.state);
        /* PermissionGate (путь за пределами проекта) живёт в состоянии, а
         * не в PermissionEngine, поэтому его состояние — отдельная
         * проверка. */
        if (st.state == coder::AgentState::WaitingPermission)
            snap.waiting_permission = true;
        for (auto it = st.session.rbegin(); it != st.session.rend(); ++it) {
            for (const coder::MessagePart& part : it->parts) {
                if (part.kind() != coder::PartKind::Tool) continue;
                if (part.state() != coder::ToolState::Running) continue;
                snap.tool_name = part.tool_name();
                if (part.has_duration() && part.duration_ms() > 0) {
                    snap.tool_elapsed_ms = part.duration_ms();
                }
                break;
            }
            if (!snap.tool_name.empty()) break;
        }
    }
    /* Флаг читается без лока: он атомарный, и лок под ним брать было бы
     * лишним (D1). */
    snap.cancel_requested = st.abort_requested.load();
    return coder::cancel::build(snap);
}

/* Отрисовка индикатора + кнопки. Окно НИЧЕГО не решает: видно ли панель,
 * что напечатать и каким цветом — всё сказано в core/cancel.h.
 *
 * Две части (строка «что делает» и строка «что сделает Стоп» + кнопка)
 * разведены потому, что окно агента печатает первую строку со своим
 * спиннером: агенту нужно «работает» как признак живости, а «Выполняется
 * bash, 12.0 с» — как ответ на вопрос, что именно он делает. Обе строки
 * приходят из core, окно их только размещает. */
static void draw_cancel_status(const coder::cancel::Panel& panel) {
    if (!panel.visible || panel.head_line.empty()) return;
    ImGui::TextUnformatted(panel.head_line.c_str());
}

/* Пояснение «что именно остановит кнопка». Сама кнопка живёт ОДНА — в поле
 * ввода чата (у агента это on_stop, у хоста — стриминг). Здесь остаётся
 * только строка, чтобы рядом с работой было видно, оборвётся ли вызов
 * мгновенно или после возврата: два экземпляра кнопки (чат и окно сессии)
 * были одним действием в двух местах и путали, какая из них «настоящая». */
static void draw_cancel_hint(const coder::cancel::Panel& panel) {
    if (!panel.visible || panel.stop_line.empty()) return;
    /* Акцентом — только то, что срабатывает сейчас: отличать «остановит
     * мгновенно» от «дождётся конца вызова» иначе пришлось бы читать
     * мелкий шрифт. */
    if (panel.stop_now) {
        ImGui::TextColored(ImVec4(0.6f, 0.9f, 0.6f, 1.0f), "%s",
                           panel.stop_line.c_str());
    } else {
        ImGui::TextDisabled("%s", panel.stop_line.c_str());
    }
}

/* --- И11.11: горячие клавиши ---
 *
 * ЧТО ЗДЕСЬ ЕСТЬ И ЧЕГО НЕТ. Окно НЕ решает, что означает нажатие: перевод
 * состояния ImGui в `Event`, вызов `hotkeys::action_for` и выполнение
 * вернувшегося действия. Смысл каждого сочетания живёт в core/hotkeys.h —
 * иначе его нечем проверять (тот же расклад, что у cancel.h и timeline.h).
 *
 * ПОЧЕМУ НЕ ЧЕРЕЗ `command_register(..., "Ctrl+O")`. Регистрация сочетания
 * хоста выглядит готовым решением и им не является: строка кладётся в
 * `CommandManager::shortcuts_`, а единственный её читатель
 * `executeShortcut` (src/ui/command_manager.cpp:64) не имеет ни одного
 * вызывающего во всём репозитории, и `handleKeyboardShortcuts` хоста —
 * заглушка. Клавиатура плагина поэтому читается здесь, в его же кадре.
 * Разбор — в шапке core/hotkeys.h.
 *
 * ГДЕ ВЫЗЫВАЕТСЯ. Один раз за кадр, из `render_all_windows()` — и именно
 * там, а не в `render_session()`: тот выход начинается с проверки видимости,
 * и в закрытом окне Сессии опрос не дошёл бы, то есть «стоп» был бы мёртв
 * ровно тогда, когда он нужен. `render_extras()` отпадает по другой
 * причине: он зовётся из чата хоста и рисует ту же кнопку «Стоп», а кадр
 * чата с кадром плагина не обязан совпадать — одно нажатие сработало бы
 * дважды.
 *
 * ПРО ПОРЯДОК ОПРОСА. `IsKeyPressed` спрашивает «нажата ли сейчас», и ответ
 * не тратится, поэтому опрос без побочных эффектов безопасен в любом
 * порядке. Но состояние ImGui меняется по ходу кадра (`IsAnyItemActive`
 * становится истинным сразу после отрисовки поля), поэтому контекст
 * собирается ОДИН раз перед решением, а не после каждой проверки.
 */
static void handle_hotkeys() {
    using namespace coder;

    hotkeys::Event ev;
    ev.mods.ctrl = ImGui::GetIO().KeyCtrl;
    ev.mods.shift = ImGui::GetIO().KeyShift;
    ev.mods.alt = ImGui::GetIO().KeyAlt;
    /* KeypadEnter приводится к тому же Enter: иначе «одобрить план» работало
     * бы на одной части клавиатур и молчало на другой. */
    if (ImGui::IsKeyPressed(ImGuiKey_O)) ev.key = hotkeys::Key::O;
    else if (ImGui::IsKeyPressed(ImGuiKey_B)) ev.key = hotkeys::Key::B;
    else if (ImGui::IsKeyPressed(ImGuiKey_Enter) ||
             ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)) ev.key = hotkeys::Key::Enter;
    else if (ImGui::IsKeyPressed(ImGuiKey_Escape)) ev.key = hotkeys::Key::Escape;
    if (ev.key == hotkeys::Key::None) return;

    /* Контекст — копия под локом (D1): `state_.mtx` общий с UI-потоком и
     * нерекурсивный, удерживать его под ImGui нельзя. */
    hotkeys::Context ctx;
    {
        auto& st = engine_state();
        std::lock_guard<std::mutex> lk(st.mtx);
        ctx.phase = cancel::phase_of(st.state);
        ctx.plan_mode = st.plan_mode;
    }
    /* Активный элемент и открытый диалог — вне лока: это состояние ImGui, а
     * не движка. Проверяется ПОСЛЕ освобождения лока. */
    ctx.item_active = ImGui::IsAnyItemActive();
    ctx.popup_open = ImGui::IsPopupOpen(
        nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);

    switch (hotkeys::action_for(ev, ctx)) {
        case hotkeys::Action::None:
            break;
        case hotkeys::Action::OpenEdits:
            s_force_open_diffs = true;
            /* Фокус — через сам ImGui, а не через ABI: `window_set_focus` в
             * `LlamaHostApi` нет, а добавлять поле нельзя (правило 14 —
             * структура append-only, и вставка сдвинула бы всё после себя).
             * Заголовок окна — тот же, что в `init_windows`, и обе строки
             * держатся рядом, чтобы не разъехаться. */
            s_focus_session_window = true;
            if (g_api && g_win_session) {
                g_api->window_set_visible(g_host, g_win_session, 1);
            }
            break;
        case hotkeys::Action::ApprovePlan:
            /* Тот же флаг, что у чекбокса план-режима, и той же функцией:
             * решение «одобрить» уже принято в core (hotkeys.h), здесь
             * только исполнение. Кэш промпта не сбрасывается — план-режим
             * не входит в текст системного промпта, он читается в
             * `check_tool_mode_policy` на каждом вызове (core/tool.cpp:458),
             * и сброс был бы лишним пересчётом. */
            {
                auto& st = engine_state();
                std::lock_guard<std::mutex> lk(st.mtx);
                st.plan_mode = false;
            }
            break;
        case hotkeys::Action::Stop:
            /* Тот же вызов, что у кнопки выше. */
            engine().request_abort();
            break;
        case hotkeys::Action::ToggleDetails:
            /* ТОТ ЖЕ флаг, что у чекбокса в render_timeline(): своя копия
             * разъехалась бы с ним при первом же щелчке мышью. */
            s_show_details = !s_show_details;
            break;
    }
}

static void render_timeline() {
    /* И11.5: одно решение на кадр, и решение — в core. Здесь только флаг из
     * переключателя; что из него следует — договаривается в core/timeline.h
     * (`call_show`), чтобы окно не решало «показан ли вызов» второй раз. */
    const timeline::Details details = s_show_details ? timeline::Details::All
                                                    : timeline::Details::OnlyProblems;
    timeline::Timeline tl;
    tool_display::Snapshots shots;
    {
        auto& st = engine_state();
        std::lock_guard<std::mutex> lk(st.mtx);
        /* И11.4: снимки тел — ПОД ТОТ ЖЕ ЛОК и той же строкой, что проекция
         * дерева. Копия ограничена пределом и берётся только для тех
         * вызовов, тело которых кадр покажет; разбор и подписи идут уже без
         * лока (то же, за что закрыли D1 — окно, ждущее мьютекс агента).
         *
         * И11.5: дерево и список нужных тел собираются ТОЖЕ под этим локом,
         * а не после него. Второе взятие лока ради снимков означало бы, что
         * проекция и снимки взяты из РАЗНЫХ состояний, и подпись разошлась
         * бы с картинкой. Само дерево строк не строит (`build_timeline`
         * копирует мелкие структуры, подписи зовутся при отрисовке), то
         * есть лок удлиняется на копирование, а не на разбор вывода. */
        tl = timeline::build_timeline(
            timeline::timeline_source(st.session, limits::kMaxTimelineTurns));
        shots = tool_display::snapshot_open_calls(
            st.session, timeline::body_call_ids(tl, s_open_calls, details),
            limits::kMaxToolDisplayOpen, limits::kMaxToolDisplayChars);
    }

    if (!ImGui::TreeNodeEx("Таймлайн вызовов",
                           ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }
    if (tl.turns.empty()) {
        ImGui::TextDisabled("ходов агента ещё не было");
        ImGui::TreePop();
        return;
    }
    /* И11.5: переключатель деталей. Подпись под ним собирает core: окно не
     * должно ни считать скрытые вызовы, ни собирать о них строку (11.13
     * сверяет готовую строку, а собранная в окне непроверяема). */
    ImGui::Checkbox("Показывать детали всех вызовов##show_details",
                    &s_show_details);
    ImGui::TextDisabled("%s", timeline::details_line(tl, details).c_str());
    ImGui::TextDisabled("%s", timeline::timeline_head(tl).c_str());
    /* Пропущенное называется числом: молча показанная часть дерева
     * выглядела бы как «агент сделал вот столько вызовов». Тот же вопрос и
     * то же правило, что у панели правок по вызовам. */
    if (tl.omitted_turns > 0) {
        ImGui::TextColored(ImVec4(0.9f, 0.7f, 0.3f, 1.0f),
                           "Показаны последние ходы: ещё %zu осталось за кадром"
                           " (предел — показывать, сколько влезло)",
                           tl.omitted_turns);
    }
    /* И11.4: что панель показывает по типам. Без этой строки человек видел
     * бы серые блоки и не знал бы, что половина инструментов не описана, —
     * а это решение автора панели, а не свойство инструментов. */
    if (!shots.views.empty()) {
        ImGui::TextDisabled("%s", tool_display::panel_head(shots.views.size(),
                                                            shots.omitted).c_str());
        ImGui::TextDisabled("%s", tool_display::kinds_line().c_str());
    }
    for (const timeline::Turn& turn : tl.turns) {
        ImGui::PushID(turn.id.c_str());
        const ImGuiTreeNodeFlags flags = turn.default_open
            ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None;
        if (ImGui::TreeNodeEx(timeline::turn_label(turn).c_str(), flags)) {
            for (const timeline::Call& call : turn.calls) {
                ImGui::PushID(call.call_id.c_str());
                /* И11.4: вызов — ветка, и её тело рисует виджет по типу
                 * инструмента. У 11.3 он был строкой намеренно: пустая ветка
                 * тогда показала бы стрелку, которая ничего не раскрывает.
                 *
                 * И11.5: как именно показан вызов, решает core — тремя
                 * способами, и окно их только рисует:
                 *   Row    — одна строка, стрелки нет: успешный вызов при
                 *            выключенных деталях;
                 *   Branch — как в 11.4, стрелка и тело по раскрытию;
                 *   Body   — строка и тело всегда на экране: неуспешный
                 *            вызов, который иначе спрятался бы под
                 *            раскрытием (шапка core/timeline.h). */
                const timeline::CallShow show = timeline::call_show(call, details);
                const timeline::StatusColor c =
                    timeline::status_color(call.status);
                if (show == timeline::CallShow::Row) {
                    ImGui::PushStyleColor(ImGuiCol_Text,
                                          ImVec4(c.r, c.g, c.b, 1.0f));
                    ImGui::TextUnformatted(timeline::call_label(call).c_str());
                    ImGui::PopStyleColor();
                } else if (show == timeline::CallShow::Body) {
                    /* Отступ — тот же, что у содержимого ветки: показанный
                     * целиком вызов должен читаться как находящийся внутри
                     * хода, а не как соседняя строка того же уровня. */
                    ImGui::Indent();
                    ImGui::PushStyleColor(ImGuiCol_Text,
                                          ImVec4(c.r, c.g, c.b, 1.0f));
                    ImGui::TextUnformatted(timeline::call_label(call).c_str());
                    ImGui::PopStyleColor();
                    render_call_body(call, shots);
                    ImGui::Unindent();
                } else {
                    const bool open = call_is_open(call.call_id);
                    ImGui::PushStyleColor(ImGuiCol_Text,
                                          ImVec4(c.r, c.g, c.b, 1.0f));
                    const bool shown = ImGui::TreeNodeEx(
                        timeline::call_label(call).c_str(),
                        open ? ImGuiTreeNodeFlags_DefaultOpen
                             : ImGuiTreeNodeFlags_None);
                    ImGui::PopStyleColor();
                    if (ImGui::IsItemToggledOpen()) toggle_call(call.call_id);
                    if (shown) {
                        render_call_body(call, shots);
                        ImGui::TreePop();
                    }
                }
                ImGui::PopID();
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    ImGui::TreePop();
}

/* --- И11.6: панель стриминга ---
 *
 * Окно рисует ГОТОВОЕ и ничего не решает: что видно, что скрыто, какой
 * инструмент активен — всё вычислено в core/stream_panel.h. Здесь нет ни
 * одного условия «показывать ли», потому что окно ImGui юнит-тестом не
 * проверяется, и решение здесь было бы непроверяемым (тот же довод, что
 * у 11.1, 11.4, 11.5).
 *
 * Два блока состояния снимаются ОДНИМ взятием `st.mtx`: буфер и активный
 * инструмент. Второе взятие лока дало бы панель, составленную из двух
 * разных моментов времени — например, текст шага и инструмент уже
 * следующего. */
static void render_stream_panel() {
    coder::stream_panel::Panel panel;
    {
        auto& st = engine_state();
        std::lock_guard<std::mutex> lk(st.mtx);
        /* Активный инструмент берётся из ИСТОРИИ, а не из отдельного поля
         * состояния: вызов, помеченный `set_running()`, уже лежит в
         * сессии, и второе место правды «что работает» разъехалось бы при
         * первой же правке (шапка stream_panel.h, п. 3). */
        coder::stream_panel::ActiveTool active;
        for (auto it = st.session.rbegin(); it != st.session.rend(); ++it) {
            for (const coder::MessagePart& part : it->parts) {
                if (part.kind() != coder::PartKind::Tool) continue;
                if (part.state() != coder::ToolState::Running) continue;
                active.call_id = part.call_id();
                active.tool_name = part.tool_name();
                if (part.has_duration()) {
                    active.elapsed_ms = static_cast<std::size_t>(
                        part.duration_ms() < 0 ? 0 : part.duration_ms());
                }
                break;
            }
            if (!active.tool_name.empty()) break;
        }
        panel = coder::stream_panel::build(st.stream, active);
    }

    if (!panel.visible) return;

    if (!ImGui::TreeNodeEx("Стриминг", ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }

    /* Подпись шага — из core, не собирается здесь. */
    if (!panel.step_line.empty()) {
        ImGui::TextDisabled("%s", panel.step_line.c_str());
    }

    /* Размышление идёт ПЕРВЫМ и по времени появления, а не по важности:
     * модель печатает его раньше ответа, и человек ждёт именно его. */
    if (!panel.reasoning.empty()) {
        ImGui::TextDisabled("размышление");
        ImGui::TextWrapped("%s%s", panel.reasoning.c_str(),
                           panel.reasoning_open ? "▌" : "");
        if (panel.reasoning_open) ImGui::SameLine();
        ImGui::Spacing();
    }

    /* Инструмент показывается и когда текста нет: ход, в котором модель
     * молча зовёт `bash`, не печатает ничего, и без этой строки человек
     * видел бы пустую панель при работающем инструменте. */
    if (panel.has_tool) {
        if (panel.tool.elapsed_ms > 0) {
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.4f, 1.0f),
                               "%s... (%.1f с)", panel.tool.tool_name.c_str(),
                               panel.tool.elapsed_ms / 1000.0);
        } else {
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.4f, 1.0f),
                               "%s...", panel.tool.tool_name.c_str());
        }
    }

    /* Пишет аргументы вызова: имя уже есть, а блок ещё не разобран —
     * показывать нечего, и без этой строки человек видел бы паузу без
     * причины. */
    if (panel.tool_open) {
        ImGui::TextDisabled("пишет аргументы вызова %s",
                            panel.tool_call_id.c_str());
    }

    if (!panel.text.empty()) {
        ImGui::TextWrapped("%s%s", panel.text.c_str(),
                           panel.text_open ? "▌" : "");
    }

    /* Отброшенный текст назван ЧИСЛОМ: молча обрезанный текст выглядел бы
     * как «модель так начала», и человек искал бы причину не там. */
    if (panel.dropped_chars > 0) {
        ImGui::TextColored(ImVec4(0.9f, 0.7f, 0.3f, 1.0f),
                           "начало показа скрыто: предел панели, отброшено %zu символов",
                           panel.dropped_chars);
    }

    ImGui::TreePop();
}

static void render_session() {
    if (!g_api->window_is_visible(g_host, g_win_session)) return;
    ImGui::SetNextWindowSize(ImVec2(560, 480), ImGuiCond_FirstUseEver);
    /* И11.11: фокус после Ctrl+O. Ставится ДО `Begin` (у окна, которого ещё
     * нет, нечего фокусировать) и снимается сразу: иначе окно забирало бы
     * фокус у чата на каждом кадре, пока флаг не сброшен. */
    if (s_focus_session_window) {
        ImGui::SetNextWindowFocus();
        s_focus_session_window = false;
    }
    bool open = true;
    ImGui::Begin(kSessionTitle, &open);
    if (!open) g_api->window_set_visible(g_host, g_win_session, 0);

    auto& st = engine_state();

    /* Статус FSM + метрики.
     *
     * И11.12: ЗДЕСЬ БЫЛ ЖИВОЙ ДЕДЛОК, а не «риск». `engine().session_profile`
     * берёт `state_.mtx` САМ (тело `session_profile` в core/engine.cpp), а
     * блок ниже держал тот же нерекурсивный мьютекс и звал его из-под лока —
     * то есть окно Сессии висело НАВСЕГДА при первом же показе профиля.
     * Ровно тот случай, ради которого написано правило 1 SESSION_START: из
     * кода, который уже держит лок, метод `Engine` не звать. Теперь лок и
     * `session_profile` не пересекаются вовсе. */
    {
        std::string state_name;
        {
            std::lock_guard<std::mutex> lk(st.mtx);
            state_name = coder::agent_state_name(st.state);
        }
        ImGui::Text("Состояние: %s", state_name.c_str());
        /* И9.7: активный профиль harness. Показывается, потому что профиль
         * СУЖАЕТ права, и человек, не видя его имени, не может понять,
         * почему агент вдруг не может записать файл. Плюс причина, если
         * профиль назван, но не применился: молча неприменённый профиль
         * выглядел бы как «настройка не работает». */
        {
            coder::harness::Profile p;
            std::string perror_text;
            const bool on = engine().session_profile(&p, &perror_text);
            if (on) {
                ImGui::TextColored(ImVec4(0.8f, 0.8f, 0.6f, 1.0f),
                                   "Профиль: %s", p.name.c_str());
            } else if (!perror_text.empty()) {
                ImGui::TextColored(ImVec4(0.9f, 0.5f, 0.4f, 1.0f),
                                   "Профиль не применён: %s", perror_text.c_str());
            }
        }
        /* И11.10: кнопка «Стоп» уехала из этого блока — в `draw_cancel_stop`,
         * рядом со строкой «что именно она остановит». Здесь она стояла под
         * локом состояния, то есть сама кнопка работала с разблокированным
         * мьютексом (D1); теперь лок здесь не держится вовсе, а условие
         * показания то же — «есть что отменять», его решает `cancel::phase_of`. */
        ImGui::Separator();
    }

    /* И11.10: индикатор отменяемости — НА ТОМ ЖЕ МЕСТЕ, где была кнопка,
     * то есть сразу под состоянием и профилем. Ниже (после диффов) она
     * уехала бы вниз экрана ровно тогда, когда человек ищет «стоп», а под
     * открытым деревом диффов это ещё и несколько экранов вниз. */
    {
        const coder::cancel::Panel panel = take_cancel_panel();
        draw_cancel_status(panel);
        draw_cancel_hint(panel);
    }

    /* И11.11: сочетания названы на экране. Клавиша, о которой не сказано,
     * не существует для человека: он не знает, что `Esc` что-то делает, и
     * не догадается нажать. Строка собирается в core из того же перечня,
     * которым пользуется `action_for`, — перечень один, поэтому подсказка
     * не может перечислить сочетание, которого нет. */
    ImGui::TextDisabled("%s", coder::hotkeys::help_line().c_str());

    /* И16: последние сессии (до трёх) — загрузка прошлого диалога. */
    render_recent_sessions();

    render_snapshot_diff();
    render_tool_diffs();
    /* И11.6: панель стриминга идёт ПЕРЕД таймлайном. Пока ход открыт,
     * человек смотрит на живой текст; таймлайн под ним — уже закрытые
     * ходы. Наоборот (таймлайн выше) панель оказалась бы внизу экрана
     * именно тогда, когда в неё смотрят. */
    render_stream_panel();
    render_todo_panel();
    /* И11.9: панель токенов идёт после плана и перед таймлайном — она про
     * всю задачу целиком, а таймлайн про один ход. */
    render_token_panel();
    render_timeline();

    /* Лента событий (последние 40).
     *
     * И11.12: раньше лок держался на ВСЮ отрисовку ленты, то есть на сорок
     * вызовов `TextColored` подряд. Агент при этом пишет события на каждом
     * шаге, поэтому лок брался постоянно и надолго — окно ждало его, агент
     * ждал окно. Теперь лок берётся на копию последних сорока записей и
     * отпускается: `AgentEvent` — копируемая структура (вид и текст), то
     * есть копия целостна и не требует лока на отрисовку. */
    ImGui::BeginChild("session_events", ImVec2(0, 0), ImGuiChildFlags_Borders);
    {
        std::vector<AgentEvent> events;
        {
            std::lock_guard<std::mutex> lk(st.mtx);
            const size_t from = st.events.size() > 40 ? st.events.size() - 40 : 0;
            events.assign(st.events.begin() + static_cast<long>(from),
                          st.events.end());
        }
        for (const AgentEvent& e : events) {
            switch (e.kind) {
                case AgentEvent::Assistant:
                    ImGui::TextColored(ImVec4(0.8f, 0.8f, 1.0f, 1.0f), "%s", e.text.c_str());
                    break;
                case AgentEvent::Tool:
                    ImGui::TextColored(ImVec4(1.0f, 0.9f, 0.6f, 1.0f), "%s", e.text.c_str());
                    break;
                case AgentEvent::Status:
                    ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f), "%s", e.text.c_str());
                    break;
                case AgentEvent::Error:
                    ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s", e.text.c_str());
                    break;
                /* И12.6. Aborted стоял здесь без дела, и компилятор
                 * предупреждал об этом на каждой сборке: значение объявлено,
                 * но ни один переключатель его не знал. Теперь знают оба.
                 * Если кто-то начнёт слать отмену — она отрисуется, а не
                 * исчезнет, и предупреждение перестанет быть в списке. */
                case AgentEvent::Aborted:
                    ImGui::TextColored(ImVec4(0.8f, 0.7f, 0.7f, 1.0f), "%s", e.text.c_str());
                    break;
                /* Повтор — не ошибка, но и не «просто сообщение»: жёлтый,
                 * как у инструментов, чтобы в ленте читалось «ждём», а не
                 * «сломано». */
                case AgentEvent::Retry:
                    ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.5f, 1.0f), "%s", e.text.c_str());
                    break;
            }
        }
    }
    ImGui::EndChild();

    ImGui::End();
}

/* --- Инициализация --- */
void init_windows() {
    if (!g_api || !g_host) return;

    g_api->command_register(g_host, "ai_coder_open_project", cmd_open_project, nullptr,
                            "AI Coder: Project", "Ctrl+Shift+W");
    g_api->command_register(g_host, "ai_coder_open_modules", cmd_open_modules, nullptr,
                            "AI Coder: Modules", "Ctrl+Shift+M");
    g_api->command_register(g_host, "ai_coder_open_tools", cmd_open_tools, nullptr,
                            "AI Coder: Tools", "Ctrl+Shift+T");
    g_api->command_register(g_host, "ai_coder_open_session", cmd_open_session, nullptr,
                            "AI Coder: Session", "Ctrl+Shift+S");

    g_win_project = g_api->window_register(g_host, "ai_coder_project", "AI Coder — Проект");
    g_win_modules = g_api->window_register(g_host, "ai_coder_modules", "AI Coder — Модули");
    g_win_tools   = g_api->window_register(g_host, "ai_coder_tools", "AI Coder — Инструменты");
    g_win_session = g_api->window_register(g_host, "ai_coder_session", kSessionTitle);

    /* Окна кодера — подменю «AI Coder» в меню «Окно», а не отдельное
     * верхнеуровневое меню: пункты дублировали бы список окон. */
    if (host_can_group_windows()) {
        for (LlamaPluginWindow* win : {g_win_project, g_win_modules, g_win_tools, g_win_session}) {
            if (win) g_api->window_set_menu_group(g_host, win, "AI Coder");
        }
    }

    init_buffers();
}

/* --- Рендер --- */
void render_all_windows() {
    /* При наличии прошлых диалогов один раз открываем окно «Сессия», чтобы
     * список сессий (и способ вернуться к ним) был виден без поиска в меню. */
    static bool s_session_auto_opened = false;
    if (!s_session_auto_opened && g_api && g_host && g_win_session &&
        !engine().recent_session_ids(2).empty()) {
        g_api->window_set_visible(g_host, g_win_session, 1);
        s_session_auto_opened = true;
    }

    /* И11.11: клавиши читаются ОДИН раз за кадр и здесь, а не внутри
     * `render_session()`. Тот выход начинается с `if (!window_is_visible)
     * return;` — то есть в скрытом окне Сессии опрос не дошёл бы и сочетания
     * были бы мертвы ровно тогда, когда окно закрыто, а человек жмёт
     * «стоп». `ll_plugin_render` зовётся каждый кадр (`registerWindow(...,
     * render_always=true)` в plugin_manager.cpp:1581), поэтому здесь опрос
     * не зависит от видимости ничего.
     *
     * Именно поэтому здесь, а не в `render_extras()`: тот рисует ту же
     * кнопку «Стоп», но зовётся из чата хоста, и кадр чата с кадром плагина
     * не обязан совпадать — одно нажатие сработало бы дважды. */
    handle_hotkeys();

    render_project();
    render_modules();
    render_tools();
    render_session();

    /* И13.х: диалоги разрешения — ровно один раз за кадр, независимо от
     * видимости окон. Модал — окно верхнего уровня, видимость «Сессии» и
     * чата на него не влияет; раньше их звали и отсюда, и из чата, и на
     * двух ждущих вопросах попапы стреляли друг в друга (мерцание). */
    render_permission_dialogs();
    /* Вопрос агента — тоже модал верхнего уровня, независимый от видимости
     * окон, по той же причине, что и разрешения. */
    render_question_dialog();
}

void render_extras() {
    auto& st = engine_state();

    /* Диалоги разрешений в чате.
     *
     * Оба вопроса (PermissionEngine и PermissionGate) до этого рисовались
     * ТОЛЬКО в окне «Сессия», а оно может быть закрыто — при старте оно
     * скрыто, и вопрос оставался навсегда без ответа (воркер спит на
     * permission_cv до решения человека), что выглядит как зависание
     * агента.
     *
     * И13.х: с превращением диалогов в МОДАЛЬНЫЕ ПОПАПЫ надобность в
     * дубле в чате отпала — попап это окно верхнего уровня, он виден при
     * любом составе открытых окон плагина. Здесь он больше не рисуется:
     * единственная точка — render_all_windows (см.
     * render_permission_dialogs), иначе попап получил бы второго
     * владельца с другим скоупом ID, и обе дефекта версии И12.х
     * (дуэль OpenPopup и мёртвый модал) вернулись бы. */

    /* Индикатор статуса агента + кнопка Стоп + И11.10: что именно остановит
     * отмена. Лок больше не держится на отрисовке: снимок берётся
     * функцией и отдаётся копией (D1, правило 3 SESSION_START). */
    {
        const coder::cancel::Panel panel = take_cancel_panel();
        if (panel.visible) {
            /* Спиннер — признак живости, а не состояние: состояние и что
             * делает агент приходят из core-панели (И11.10). Раньше здесь
             * печаталось «Агент работает... (Выполнение)» своей строкой,
             * то есть вторая форма одних и тех же данных (Д2). */
            float t = (float)ImGui::GetTime();
            const char spinner[] = "|/-\\";
            int idx = (int)(t * 4.0f) % 4;
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.0f, 1.0f), "%c %s",
                               spinner[idx], panel.head_line.c_str());
            draw_cancel_hint(panel);
        }
        /* И11.9: строка «N tok | X tok/s | …» из этой ветки убрана. Панель
         * токенов ниже показывает те же числа плюс стоимость, кэш и долю
         * контекста, и держать вторую форму тех же данных значило бы
         * получить две правды о расходе: старая строка печатала оценку
         * chars/4 тем же шрифтом, что измерение (Д2, Д12). */
    }

    /* И11.9: панель токенов — в главном окне агента тоже, из того же
     * снимка, что и в окне сессии. Показывается, когда задача что-то
     * измерила; решение «показывать ли» — в core.
     *
     * Метрики сворачиваемые: это справка, а не орган управления, и в
     * режиме кодера они занимали место над полем ввода, отбирая его у
     * ответа. Заголовок помнит состояние между кадрами (ID постоянный),
     * поэтому свёрнутыми они остаются и после перерисовки. */
    {
        const coder::token_panel::Panel tokens = take_token_panel();
        if (tokens.visible) {
            if (ImGui::TreeNodeEx("Метрики (за задачу)",
                                  ImGuiTreeNodeFlags_DefaultOpen)) {
                draw_token_lines(tokens);
                ImGui::TreePop();
            }
        }
    }

    /* План-режим.
     *
     * И11.12: чекбокс рисуется по локальной копии флага, а запись — под
     * коротким локом после него. `ImGui::Checkbox` под `st.mtx` брал чужой
     * мьютекс на всё время отрисовки виджета (D-6). */
    {
        bool pm = false;
        {
            std::lock_guard<std::mutex> lk(st.mtx);
            pm = st.plan_mode;
        }
        if (ImGui::Checkbox("План-режим (правки не применяются сразу)", &pm)) {
            std::lock_guard<std::mutex> lk(st.mtx);
            st.plan_mode = pm;
        }
    }

    /* Продолжение сессии и очистка.
     *
     * И11.12: то же, что выше, и `save_settings()` — уже вне лока: он пишет
     * в настройки хоста, и держать чужой мьютекс на время записи значило бы
     * зажать его ещё дольше. */
    {
        bool cc = false;
        {
            std::lock_guard<std::mutex> lk(st.mtx);
            cc = st.continue_conversation;
        }
        if (ImGui::Checkbox("Продолжать сессию", &cc)) {
            {
                std::lock_guard<std::mutex> lk(st.mtx);
                st.continue_conversation = cc;
            }
            engine().save_settings();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Если включено — план и контекст сохраняются\nмежду сообщениями. Если нет — каждый запрос\nначинается заново.");
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Очистить сессию")) {
        engine().clear_session();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Сбросить план и историю диалога.\nСледующий запрос начнётся с чистого листа.");

    /* Прошлые диалоги — прямо в чате, чтобы было видно, как вернуться. */
    ImGui::Separator();
    ImGui::TextUnformatted("Прошлые диалоги (вернуться к обсуждению):");
    {
        static std::vector<SessionInfo> s_recent_extras;
        static std::string s_sig_extras;
        std::string cur_id;
        {
            auto& st = engine_state();
            std::lock_guard<std::mutex> lk(st.mtx);
            cur_id = st.session_id;
        }
        const std::vector<std::string> ids = engine().recent_session_ids(5);
        std::string sig;
        for (const std::string& id : ids) sig += id + ";";
        if (sig != s_sig_extras) {
            s_sig_extras = sig;
            s_recent_extras = engine().recent_sessions(5);
        }
        bool any = false;
        for (const SessionInfo& info : s_recent_extras) {
            if (info.id == cur_id) continue;
            any = true;
            ImGui::PushID(info.id.c_str());
            std::string label = info.label.empty() ? "(пустая сессия)" : info.label;
            ImGui::Text("%s", label.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("%s", info.id.c_str());
            ImGui::SameLine();
            auto& st = engine_state();
            AgentState phase;
            {
                std::lock_guard<std::mutex> lk(st.mtx);
                phase = st.state;
            }
            const bool busy = cancel::phase_of(phase) == cancel::Phase::Working ||
                              cancel::phase_of(phase) == cancel::Phase::Waiting;
            if (busy) ImGui::BeginDisabled();
            if (ImGui::SmallButton("Загрузить")) {
                std::string err;
                if (!engine().load_session_from(info.id, &err) && !err.empty()) {
                    engine().push_event(AgentEvent::Error, err);
                }
            }
            if (busy) ImGui::EndDisabled();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(busy
                    ? "Дождитесь, пока агент закончит (или нажмите «Стоп»)."
                    : "Сохранить текущий и открыть этот диалог.");
            ImGui::PopID();
        }
        if (!any) ImGui::TextDisabled("прошлых сессий нет");
        ImGui::TextDisabled("Текущий диалог при загрузке прошлого сохранится.");
        if (ImGui::SmallButton("Новая сессия")) {
            engine().start_new_session();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Сохранить текущий диалог и начать новый.");
    }

    /* Размер сессии (И7.2).
     *
     * Показываются ТОКЕНЫ и источник числа, а не символы: сжимать
     * контекст по символам — значит угадывать (chars/4 — оценка, и у
     * кириллицы токен короче, у кода длиннее). Источник назван прямо,
     * потому что «оценка» и «измерено провайдером» выглядели бы
     * одинаково, а значимость у них разная.
     *
     * Порог показывается, только если он известен: без лимимов модели
     * (их берутся из настроек — в ABI хоста их нет) выдуманное число
     * выглядело бы как обещание, и «не влезает» пришлось бы ловить по
     * факту отказа провайдера. Пока порога нет, подпись говорит об
     * этом словами. */
    /* И11.12: под локом считается ТОЛЬКО число — два маленьких значения, а не
     * рисуется виджет. `context_usage` по оценке обходит всю историю, поэтому
     * лок здесь всё равно берётся (снимок должен быть целостным), но
     * отрисовка и подсказка уехали из-под него: именно они держали чужой
     * мьютекс дольше всего. */
    {
        bool has_session = false;
        compaction::ContextUsage used;
        long long room = 0;
        {
            std::lock_guard<std::mutex> lk(st.mtx);
            has_session = !st.session.empty();
            if (has_session) {
                used = compaction::context_usage(st.measured_input_tokens,
                                                 st.session);
                room = compaction::usable(st.model_limits, st.compaction_config);
            }
        }
        if (has_session) {
            ImGui::SameLine();
            if (room > 0) {
                ImGui::TextDisabled("ctx: %lld ток / %lld (%s)",
                                    used.tokens, room,
                                    compaction::token_source_name(used.source));
            } else {
                ImGui::TextDisabled("ctx: %lld ток (%s, лимит не задан)",
                                    used.tokens,
                                    compaction::token_source_name(used.source));
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(
                    "Сколько токенов занял последний запрос к модели.\n"
                    "«измерено» — число от провайдера, «оценка» — chars/4.\n"
                    "Лимит окна берётся из настроек плагина:\n"
                    "wp_coder.context_limit, wp_coder.input_limit,\n"
                    "wp_coder.max_output_tokens, wp_coder.compaction_auto,\n"
                    "wp_coder.compaction_reserved.");
        }
    }

    /* Режим агента. */
    const char* modes[] = {"Code", "Research", "Review"};
    int m = st.mode;
    if (ImGui::Combo("Режим", &m, modes, 3)) {
        st.mode = m;
        engine().invalidate_prompt_cache();
    }

    /* Навыки. */
    {
        const auto& skills = SkillsManager::instance().all_skills();
        if (!skills.empty()) {
            if (ImGui::TreeNode("Навыки")) {
                for (size_t i = 0; i < skills.size(); ++i) {
                    bool on = std::find(SkillsManager::instance().active_skills().begin(),
                                        SkillsManager::instance().active_skills().end(),
                                        skills[i].name) != SkillsManager::instance().active_skills().end();
                    if (ImGui::Checkbox(("##sk" + std::to_string(i)).c_str(), &on)) {
                        SkillsManager::instance().toggle(skills[i].name, on);
                        engine().invalidate_prompt_cache();
                        /* Выбор переживает перезапуск: без записи
                         * set_module() при следующем init вернул бы
                         * набор по модулю. */
                        engine().save_skills_settings();
                    }
                    ImGui::SameLine();
                    ImGui::Text("%s", skills[i].name.c_str());
                    ImGui::SameLine();
                    ImGui::TextDisabled("%s", skills[i].description.c_str());
                }
                ImGui::TreePop();
            }
        }
    }

    /* Предложенные правки. */
    {
        /* Копия под мьютексом: worker-поток может менять st.pending между
         * кадрами — работаем только с целостным снимком (Фаза 4.7). */
        std::vector<coder::PendingWrite> pending_copy;
        {
            std::lock_guard<std::mutex> lk(st.mtx);
            pending_copy = st.pending;
        }
        if (!pending_copy.empty()) {
            ImGui::Text("Предложенные правки (%zu):", pending_copy.size());
            for (size_t i = 0; i < pending_copy.size(); ++i) {
                ImGui::BulletText("%s", pending_copy[i].path.c_str());
                ImGui::SameLine();
                if (ImGui::SmallButton(("OK##a"+std::to_string(i)).c_str())) {
                    engine().pending_apply(i);
                }
                ImGui::SameLine();
                if (ImGui::SmallButton(("X##d"+std::to_string(i)).c_str())) {
                    engine().pending_discard(i);
                }
            }
        }
    }

    /* Запросы системы разрешений И2 больше не рисуются здесь: модал —
     * окно верхнего уровня, и его видимость не привязана к окну «Сессия».
     * Он рисуется ровно один раз за кадр из render_all_windows (см.
     * render_permission_dialogs): два владельца попапа давали дуэль
     * OpenPopup и мёртвые скоупы ID. */
}

} // namespace ui
} // namespace coder

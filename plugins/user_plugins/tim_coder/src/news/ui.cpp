#include "ui.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "imgui.h"

#include "ui/input_text_context_menu.h"

#include "common.h"
#include "dotenv.h"
#include "sink.h"
#include "worker.h"

namespace news_rewriter {

namespace {

std::string format_duration(int seconds) {
    if (seconds < 0) return "-";
    if (seconds < 60) return std::to_string(seconds) + " с";
    return std::to_string(seconds / 60) + " мин";
}

// Текстовое поле для std::string (буфер ограничен, для длинных промптов
// используйте input_text_multiline).
void input_text(const char* label, std::string& value) {
    char buf[2048];
    std::snprintf(buf, sizeof(buf), "%s", value.c_str());
    if (ImGui::InputText(label, buf, sizeof(buf))) value = buf;
    llama_gui::ui::InputTextContextMenu();
}

// Многострочное поле: название — отдельной строкой НАД полем. ImGui рисует
// label справа от виджета, а ширина -1.0f растягивает поле на всю ширину окна —
// длинное название уезжало бы за правую границу. Здесь label в строке сверху.
void input_text_multiline(const char* label, std::string& value, float height) {
    ImGui::TextWrapped("%s", label);
    char buf[16384];
    std::snprintf(buf, sizeof(buf), "%s", value.c_str());
    if (ImGui::InputTextMultiline(("##" + std::string(label)).c_str(),
                                  buf, sizeof(buf), ImVec2(-1.0f, height))) {
        value = buf;
    }
    llama_gui::ui::InputTextContextMenu();
}

void combo_type(const char* label, std::string& type) {
    if (ImGui::BeginCombo(label, type.c_str())) {
        for (const char* t : {"rss", "atom", "page", "article"}) {
            const bool selected = (type == t);
            if (ImGui::Selectable(t, selected)) type = t;
        }
        ImGui::EndCombo();
    }
}

// InputInt с запретом отрицательных значений (0 = выключено/без лимита).
void input_int_min0(const char* label, int& value) {
    if (ImGui::InputInt(label, &value) && value < 0) value = 0;
}

bool has_selector_scheme(const SourceExtract& e) {
    return !e.title_selector.empty() || !e.body_selector.empty() ||
           !e.image_selector.empty() || !e.author_selector.empty() ||
           !e.date_selector.empty();
}

// Попап «Схема источника»: селекторы (точный формат), маркеры и стратегия.
void source_schema_button(SourceConfig& s, std::size_t i) {
    const std::string popup = "Схема источника##schema_" + std::to_string(i);
    const std::string button = "Схема##schema_btn_" + std::to_string(i);
    ImGui::SameLine();
    if (ImGui::Button(button.c_str())) ImGui::OpenPopup(popup.c_str());
    if (!ImGui::BeginPopup(popup.c_str())) return;

    ImGui::TextDisabled("Заполненный CSS-селектор имеет приоритет над маркерами.");
    ImGui::Separator();
    ImGui::TextUnformatted("CSS-селекторы (точный формат):");
    input_text("Контейнер статьи (body_selector)", s.extract.body_selector);
    input_text("Конец тела (body_end_selector)", s.extract.body_end_selector);
    input_text("Заголовок (title_selector)", s.extract.title_selector);
    input_text("Обложка (image_selector)", s.extract.image_selector);
    input_text("Автор (author_selector)", s.extract.author_selector);
    input_text("Дата (date_selector)", s.extract.date_selector);
    input_text("Удалить из тела (CSS через запятую)", s.extract.remove_selectors);

    ImGui::Separator();
    ImGui::TextUnformatted("Старый формат: маркеры и стратегия");
    input_text("title_marker", s.extract.title_marker);
    input_text("body_marker", s.extract.body_marker);
    int strategy = s.extract.strategy;
    if (ImGui::InputInt("strategy (-1 = авто)", &strategy)) {
        s.extract.strategy = strategy < -1 ? -1 : strategy;
    }

    ImGui::Separator();
    if (ImGui::Button("Закрыть")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// Список чисел (id) через запятую <-> JSON-массив (для categories/tags WP).
std::string int_list_to_csv(const Json& arr) {
    std::string out;
    if (arr.is_array()) {
        for (std::size_t i = 0; i < arr.size(); ++i) {
            if (i) out += ",";
            out += std::to_string(static_cast<int>(arr[i].as_int(0)));
        }
    }
    return out;
}

Json csv_to_int_list(const std::string& csv) {
    Json arr = Json::array();
    std::string tok;
    for (char c : csv) {
        if (c == ',') {
            if (!tok.empty()) {
                arr.push(static_cast<int64_t>(std::strtol(tok.c_str(), nullptr, 10)));
                tok.clear();
            }
        } else if (!std::isspace(static_cast<unsigned char>(c))) {
            tok += c;
        }
    }
    if (!tok.empty())
        arr.push(static_cast<int64_t>(std::strtol(tok.c_str(), nullptr, 10)));
    return arr;
}

// Раздел настроек. draft — редактируемая копия конфигурации.
// Содержимое разбито на вкладки; профиль и кнопки действий вынесены в
// постоянные шапку/подвал (render_settings_profile / render_settings_actions).

// Шапка: выбор/создание/удаление профиля настроек (сквозной для всех вкладок).
void render_settings_profile(UiDeps& deps, Config& draft) {
    ImGui::TextUnformatted("Профиль настроек:");
    {
        const std::vector<std::string> profiles = deps.list_profiles();
        if (ImGui::BeginCombo("##profile_combo", deps.active_profile.c_str())) {
            for (const auto& p : profiles) {
                const bool selected = (p == deps.active_profile);
                if (ImGui::Selectable(p.c_str(), selected)) {
                    // Выбор профиля: загружаем его конфиг в черновик и активируем.
                    draft = deps.profile_load(p);
                    deps.active_profile = p;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (ImGui::Button("Новый профиль")) {
            ImGui::OpenPopup("Новый профиль настроек");
        }
        if (ImGui::BeginPopupModal("Новый профиль настроек", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            static char new_name[256] = "";
            ImGui::InputText("Имя профиля", new_name, sizeof(new_name));
            ImGui::TextDisabled("Будет сохранён как копия текущих настроек");
            if (ImGui::Button("Создать")) {
                std::string nm = new_name;
                const std::size_t a = nm.find_first_not_of(" \t");
                const std::size_t b = nm.find_last_not_of(" \t");
                if (a != std::string::npos) nm = nm.substr(a, b - a + 1);
                if (!nm.empty()) {
                    deps.profile_save(nm, draft);
                    deps.active_profile = nm;
                    new_name[0] = '\0';
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Отмена")) {
                new_name[0] = '\0';
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        ImGui::SameLine();
        if (profiles.size() > 1) {
            if (ImGui::Button("Удалить профиль")) {
                deps.profile_delete(deps.active_profile);
                deps.active_profile = deps.profile_active();
                draft = deps.profile_load(deps.active_profile);
            }
        } else {
            ImGui::TextDisabled("удалить нельзя: единственный");
        }
    }
}

// Вкладка «Источники»: сайты для обхода + параметры сбора.
void render_settings_sources([[maybe_unused]] UiDeps& deps, Config& draft) {
    ImGui::TextUnformatted("Источники (сайты для обхода):");
    int remove_index = -1;
    for (std::size_t i = 0; i < draft.sources.size(); i++) {
        SourceConfig& s = draft.sources[i];
        char label[64];
        std::snprintf(label, sizeof(label), "##src_en_%zu", i);
        ImGui::Checkbox(label, &s.enabled);
        ImGui::SameLine();
        // Предпросмотр (разведка) — только для type="page".
        std::snprintf(label, sizeof(label), "##src_preview_%zu", i);
        if (ImGui::Checkbox(label, &s.preview)) {
            if (s.preview && s.type != "page") s.type = "page";
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Предпросмотр (разведка): для страниц — перед "
                              "рерайтом показать текст/фото и дождаться "
                              "подтверждения. Только для type=page.");
        }
        ImGui::SameLine();
        // Per-source headless override.
        bool src_headless = (s.headless_enabled == 1);
        std::snprintf(label, sizeof(label), "HL##src_hl_%zu", i);
        if (ImGui::Checkbox(label, &src_headless)) {
            s.headless_enabled = src_headless ? 1 : 0;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Headless-рендер для этого источника "
                              "(если сайт блокирует HTTP)");
        }
        ImGui::SameLine();
        std::snprintf(label, sizeof(label), "##src_type_%zu", i);
        ImGui::SetNextItemWidth(70.0f);
        combo_type(label, s.type);
        ImGui::SameLine();
        std::snprintf(label, sizeof(label), "##src_url_%zu", i);
        char url[2048];
        std::snprintf(url, sizeof(url), "%s", s.url.c_str());
        ImGui::SetNextItemWidth(-120.0f);
        if (ImGui::InputText(label, url, sizeof(url))) s.url = url;
        ImGui::SameLine();
        llama_gui::ui::InputTextContextMenu();
        std::snprintf(label, sizeof(label), "Удалить##%zu", i);
        if (ImGui::Button(label)) remove_index = static_cast<int>(i);
        source_schema_button(s, i);
        ImGui::SameLine();
        if (has_selector_scheme(s.extract)) {
            ImGui::TextDisabled("схема: селекторы");
        } else if (s.extract.strategy >= 0) {
            ImGui::TextDisabled("схема: %d", s.extract.strategy);
        } else {
            ImGui::TextDisabled("схема: авто");
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Схема выбирается агентом в чате (extraction_save) "
                              "или вручную в режиме предпросмотра. Авто = "
                              "эвристика плотности текста.");
        }
    }
    if (remove_index >= 0) {
        draft.sources.erase(draft.sources.begin() + remove_index);
    }

    // Добавление нового источника.
    static std::string new_type = "rss";
    static std::string new_url;
    ImGui::SetNextItemWidth(70.0f);
    combo_type("##new_type", new_type);
    ImGui::SameLine();
    char new_url_buf[2048];
    std::snprintf(new_url_buf, sizeof(new_url_buf), "%s", new_url.c_str());
    ImGui::SetNextItemWidth(-90.0f);
    if (ImGui::InputText("##new_url", new_url_buf, sizeof(new_url_buf))) {
        new_url = new_url_buf;
    }
    ImGui::SameLine();
    llama_gui::ui::InputTextContextMenu();
    if (ImGui::Button("Добавить источник") && !new_url.empty()) {
        draft.sources.push_back(SourceConfig{new_url, new_type, SourceExtract{}, true, false, -1, "", "", ""});
        new_url.clear();
    }

    ImGui::Separator();

    ImGui::TextUnformatted("Сбор:");
    input_int_min0("Интервал автозапуска, мин (0 = только вручную)",
                   draft.schedule_minutes);
    input_int_min0("Статей с источника (0 = без лимита)",
                   draft.max_items_per_source);
    input_int_min0("Свежесть, часов (0 = без ограничения)",
                   draft.max_age_hours);
}

// Вкладка «Рерайт»: параметры переписывания и SEO.
void render_settings_rewrite([[maybe_unused]] UiDeps& deps, Config& draft) {
    ImGui::TextUnformatted("Рерайт:");
    input_text("Язык", draft.rewrite.language);
    input_text("Тон", draft.rewrite.tone);
    input_int_min0("Примерный объём статьи, слов (0 = без ограничения)",
                   draft.rewrite.max_words);
    input_text_multiline("Промпт ({title} {body} {language} {tone} {max_words})",
                          draft.rewrite.prompt_template, 140.0f);

    ImGui::Checkbox("Авто-SEO (ключевое слово, meta-описание, SEO-заголовок)",
                    &draft.rewrite.seo.enabled);
    if (draft.rewrite.seo.enabled) {
        ImGui::Checkbox("SEO в одном запросе с рерайтом (экономит лимиты облака)",
                        &draft.rewrite.seo.combine_with_rewrite);
        ImGui::TextDisabled("Рерайт и SEO в одном ответе LLM. При сбое разбора "
                            "плагин откатывается к двум отдельным вызовам.");
        ImGui::Checkbox("LLM-доводка по скоркарду (второй проход; медленнее, "
                        "rate-limit-aware)", &draft.rewrite.seo.writing.llm_refine);
        ImGui::TextDisabled("После рерайта модель получает список проблем "
                            "SEO-копирайта и правит только их. Best-effort: при "
                            "сбое статья уходит с механическим приведением.");
    }
    ImGui::TextDisabled("Ключевое слово используется как alt для обложки и "
                         "пишется в meta плагинов (Yoast/RankMath).");

    ImGui::Separator();
    ImGui::Checkbox("Авто-таксономия (рубрики/теги из RSS → перевод → WP)",
                    &draft.rewrite.taxonomy.enabled);
    if (draft.rewrite.taxonomy.enabled) {
        ImGui::Checkbox("Проставлять рубрики/теги в WP (иначе только хранить "
                        "в статье)", &draft.rewrite.taxonomy.auto_assign);
        ImGui::TextDisabled("Рубрики и теги извлекаются из RSS <category>, "
                             "переводятся на русский и создаются в WP при "
                             "необходимости (с соблюдением иерархии). Best-effort: "
                             "сбой таксономии не роняет статью.");
    }

    ImGui::Separator();
    ImGui::TextUnformatted("Ссылки в выходном материале (SEO):");
    ImGui::Checkbox("Сохранять внешние ссылки оригинала (блок «Источники»)",
                    &draft.links.preserve_external);
    ImGui::TextDisabled("Извлекает внешние ссылки исходной статьи. Для "
                        "type=article включено автоматически. Что попадёт в "
                        "пост, задаётся параметром sink «Внешние ссылки "
                        "оригинала» (по умолчанию — только первоисточник).");
    ImGui::Checkbox("Внутренние «похожие материалы» на выходном сайте (WordPress)",
                    &draft.links.internal_related);
    ImGui::TextDisabled("Ищет на сайте WP по сгенерированным тегам похожие "
                        "записи: ссылка встраивается прямо в текст на "
                        "упоминании темы (напр. «скорой помощи»), а если места "
                        "нет — запись остаётся в блоке «Читайте также». "
                        "Только для sink wordpress.");
    int mx = draft.links.internal_related_max;
    if (ImGui::InputInt("Макс. внутренних ссылок (1–2)", &mx)) {
        if (mx < 1) mx = 1;
        if (mx > 2) mx = 2;
        draft.links.internal_related_max = mx;
    }
}

// Вкладка «Выход»: тип приёмника и его параметры (local_file/http/wordpress).
void render_settings_output(UiDeps& deps, Config& draft) {
    ImGui::TextUnformatted("Выход:");
    if (ImGui::BeginCombo("Тип вывода", draft.sink.type.c_str())) {
        for (const char* t : {"local_file", "http", "wordpress"}) {
            const bool selected = (draft.sink.type == t);
            if (ImGui::Selectable(t, selected)) draft.sink.type = t;
        }
        ImGui::EndCombo();
    }
    input_text("Выходная папка (пусто = каталог данных приложения)",
               draft.sink.output_dir);
    if (draft.sink.type == "http") {
        std::string url = draft.sink.params["url"].as_string();
        input_text("URL приёмника", url);
        draft.sink.params["url"] = url;
        std::string api_key = draft.sink.params["api_key"].as_string();
        input_text("API-ключ", api_key);
        draft.sink.params["api_key"] = api_key;
        int timeout = static_cast<int>(draft.sink.params["timeout_seconds"].as_int(20));
        if (ImGui::InputInt("Таймаут отправки, с", &timeout) && timeout < 0) timeout = 0;
        draft.sink.params["timeout_seconds"] = timeout;
    } else if (draft.sink.type == "wordpress") {
        // Путь к .env плагина (секреты вне settings.ini — по конвенции проекта).
        const std::string env_path = deps.data_dir.empty()
            ? std::string(".env")
            : deps.data_dir + "/news_rewriter/.env";

        std::string site_url = draft.sink.params["site_url"].as_string();
        input_text("WP-сайт (site_url)", site_url);
        draft.sink.params["site_url"] = site_url;

        // Тип записи WP (таксономия): стандартные posts/pages + пользовательские.
        std::string post_type = draft.sink.params["post_type"].as_string("posts");
        std::string pt_label = post_type == "posts" ? "posts — Записи"
                             : post_type == "pages" ? "pages — Страницы"
                             : (post_type.empty() ? "(произвольный тип…)" : post_type);
        if (ImGui::BeginCombo("Тип записи WP", pt_label.c_str())) {
            if (ImGui::Selectable("posts — Записи")) post_type = "posts";
            if (ImGui::Selectable("pages — Страницы")) post_type = "pages";
            if (ImGui::Selectable("(произвольный тип…)")) {
                if (post_type != "posts" && post_type != "pages") post_type.clear();
                else post_type = "";
            }
            ImGui::EndCombo();
        }
        if (post_type != "posts" && post_type != "pages") {
            input_text("Произвольный тип (slug, напр. product)", post_type);
        }
        draft.sink.params["post_type"] = post_type;
        if (post_type == "pages") {
            ImGui::TextDisabled("Страницы не поддерживают категории/теги — они игнорируются");
        }

        std::string status = draft.sink.params["status"].as_string("draft");
        if (ImGui::BeginCombo("Статус публикации", status.c_str())) {
            for (const char* s : {"draft", "publish", "pending", "private"}) {
                const bool selected = (status == s);
                if (ImGui::Selectable(s, selected)) status = s;
            }
            ImGui::EndCombo();
        }
        draft.sink.params["status"] = status;

        // Внешние ссылки оригинала: одна строка первоисточника по умолчанию,
        // полный список «Источники» или полностью выключено.
        std::string elinks =
            draft.sink.params["external_links_mode"].as_string("source");
        if (ImGui::BeginCombo("Внешние ссылки оригинала",
                              elinks == "all" ? "все (блок «Источники»)"
                              : elinks == "none" ? "не сохранять"
                                                 : "только первоисточник")) {
            if (ImGui::Selectable("только первоисточник")) elinks = "source";
            if (ImGui::Selectable("все (блок «Источники»)")) elinks = "all";
            if (ImGui::Selectable("не сохранять")) elinks = "none";
            ImGui::EndCombo();
        }
        draft.sink.params["external_links_mode"] = elinks;
        ImGui::TextDisabled("Первоисточник — ссылка оригинала, помеченная "
                            "nofollow/noindex или анкором «по данным…». "
                            "Остаётся также строка «Источник: <домен>».");

        std::string cats = int_list_to_csv(draft.sink.params["categories"]);
        input_text("Категории (id через запятую)", cats);
        draft.sink.params["categories"] = csv_to_int_list(cats);

        std::string tags = int_list_to_csv(draft.sink.params["tags"]);
        input_text("Теги (id через запятую)", tags);
        draft.sink.params["tags"] = csv_to_int_list(tags);

        int author = static_cast<int>(draft.sink.params["author"].as_int(0));
        if (ImGui::InputInt("Автор (id, 0 = по умолчанию)", &author) && author < 0) author = 0;
        draft.sink.params["author"] = static_cast<int64_t>(author);

        std::string excerpt = draft.sink.params["excerpt"].as_string();
        input_text("Excerpt (необязательно)", excerpt);
        draft.sink.params["excerpt"] = excerpt;

        std::string slug = draft.sink.params["slug"].as_string();
        input_text("Slug (необязательно)", slug);
        draft.sink.params["slug"] = slug;

        bool verify = draft.sink.params["verify_site_state"].as_bool(true);
        ImGui::Checkbox("Сверять дедуп с сайтом (не дублировать удалённые)",
                        &verify);
        draft.sink.params["verify_site_state"] = verify;
        ImGui::TextDisabled("Перед публикацией плагин спрашивает WP, есть ли уже "
                            "такой пост. Если черновик удалили на сайте — он "
                            "переиздастся; если сайт недоступен — пропустит.");

        std::string featured = draft.sink.params["featured_image"].as_string();
        input_text("Обложка (URL картинки, необязательно)", featured);
        draft.sink.params["featured_image"] = featured;
        ImGui::TextDisabled("Если URL пуст — подставится заглавное изображение "
                            "из источника (og:image / enclosure), с alt = ключевое слово.");

        // Учётные данные — в параметрах профиля (файлы профилей лежат в
        // data_dir/news_rewriter/profiles, вне git). Пустые значения →
        // fallback к общим ключам .env (старая конвенция).
        std::string wp_user = draft.sink.params["username"].as_string();
        std::string old = wp_user;
        input_text("WP-пользователь", wp_user);
        if (wp_user != old) draft.sink.params["username"] = wp_user;

        std::string wp_pass = draft.sink.params["app_password"].as_string();
        char passbuf[2048];
        std::snprintf(passbuf, sizeof(passbuf), "%s", wp_pass.c_str());
        if (ImGui::InputText("Application Password",
                             passbuf, sizeof(passbuf),
                             ImGuiInputTextFlags_Password)) {
            draft.sink.params["app_password"] = std::string(passbuf);
        }
        ImGui::TextDisabled("Хранятся в JSON профиля (вне git). Если пусто — "
                            "берутся из %s.", env_path.c_str());

        // Проверка связи с WP (аутентификация через /wp-json/wp/v2/users/me).
        static std::string check_result;
        static double check_time = 0.0;
        if (ImGui::Button("Проверить подключение")) {
            // Проверяем теми же creds, что пойдут в публикацию:
            // профиль → fallback на .env.
            const std::string cu = wp_user.empty()
                ? dotenv_read(env_path, kNewsRewriterWpUser) : wp_user;
            const std::string cp = wp_pass.empty()
                ? dotenv_read(env_path, kNewsRewriterWpPass) : wp_pass;
            check_result = wordpress_check_connection(site_url, cu, cp);
            check_time = ImGui::GetTime();
        }
        if (check_time > 0.0) {
            const double elapsed = ImGui::GetTime() - check_time;
            if (elapsed < 12.0) {
                const bool ok = check_result.rfind("OK", 0) == 0;
                ImGui::TextColored(ok ? ImVec4(0.3f, 1.0f, 0.3f, 1.0f)
                                      : ImVec4(1.0f, 0.3f, 0.3f, 1.0f),
                                 "%s", check_result.c_str());
            } else {
                check_time = 0.0;
            }
        }

        int retries = static_cast<int>(draft.sink.params["max_retries"].as_int(0));
        if (ImGui::InputInt("Повторов при сбое сети", &retries) && retries < 0) retries = 0;
        draft.sink.params["max_retries"] = static_cast<int64_t>(retries);
        int rdelay = static_cast<int>(draft.sink.params["retry_delay_ms"].as_int(1000));
        if (ImGui::InputInt("Пауза между повторами, мс", &rdelay) && rdelay < 0) rdelay = 0;
        draft.sink.params["retry_delay_ms"] = static_cast<int64_t>(rdelay);
    }
}

// Вкладка «Сеть»: загрузка, прокси, заголовки и headless-браузер.
void render_settings_network([[maybe_unused]] UiDeps& deps, Config& draft) {
    ImGui::TextUnformatted("Сеть:");
    input_int_min0("Таймаут загрузки, с", draft.network.timeout_seconds);
    input_text("User-Agent", draft.network.user_agent);
    input_text("Прокси (пусто = системный)", draft.network.proxy);
    input_text_multiline("Доп. заголовки (Header: value на строку)",
                         draft.network.extra_headers, 60.0f);

    ImGui::Separator();
    ImGui::TextUnformatted("Headless-браузер (сайты с JS-рендерингом, напр. VK.ru):");
    ImGui::Checkbox("Рендерить ВСЕ страницы через браузер",
                    &draft.network.headless_enabled);
    input_text("Путь к браузеру (chromium)", draft.network.browser_path);
    input_int_min0("Таймаут рендера, мс", draft.network.headless_timeout_ms);
    ImGui::TextDisabled("Если браузер доступен, пустые JS-оболочки автоматически "
                        "дорендериваются даже без этого флага.");
}

// Подвал: сохранение/сброс черновика настроек (всегда виден под вкладками).
void render_settings_actions(UiDeps& deps, Config& draft) {
    static double saved_at = 0.0;   // время последнего нажатия «Сохранить»
    if (ImGui::Button("Сохранить")) {
        if (deps.on_save) deps.on_save(draft);
        saved_at = ImGui::GetTime();
    }
    ImGui::SameLine();
    if (ImGui::Button("Сбросить")) {
        if (deps.worker) draft = deps.worker->get_config();
    }
    if (saved_at > 0.0) {
        const double elapsed = ImGui::GetTime() - saved_at;
        if (elapsed < 5.0) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.3f, 1.0f, 0.3f, 1.0f), "Сохранено");
        } else {
            saved_at = 0.0;
        }
    }
    ImGui::SameLine();
    ImGui::TextDisabled("Настройки сохраняются по кнопке «Сохранить» или при закрытии окна");
}

void render_settings(UiDeps& deps, Config& draft) {
    // Шапка (сквозной профиль) — всегда видна над вкладками.
    render_settings_profile(deps, draft);

    ImGui::Separator();

    // Вкладки по логическим областям настроек.
    if (ImGui::BeginTabBar("##nr_settings_tabs")) {
        if (ImGui::BeginTabItem("Источники")) {
            render_settings_sources(deps, draft);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Рерайт")) {
            render_settings_rewrite(deps, draft);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Выход")) {
            render_settings_output(deps, draft);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Сеть")) {
            render_settings_network(deps, draft);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }

    ImGui::Separator();

    // Подвал (сохранить/сбросить) — всегда виден под вкладками.
    render_settings_actions(deps, draft);
}

const ImVec4 status_color_task(TaskStatus s) {
    switch (s) {
        case TaskStatus::Done:   return ImVec4(0.3f, 1.0f, 0.3f, 1.0f);
        case TaskStatus::Error:  return ImVec4(1.0f, 0.3f, 0.3f, 1.0f);
        case TaskStatus::Pending:
        case TaskStatus::Fetching:
        case TaskStatus::Extracting:
        case TaskStatus::Rewriting:
        case TaskStatus::Exporting: return ImVec4(1.0f, 0.85f, 0.0f, 1.0f);
    }
    return ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
}

} // namespace

void render_news_rewriter_window(UiDeps& deps) {
    if (!deps.worker) return;

    // Крестик в заголовке (p_open): при закрытии скрываем окно в хосте и
    // сбрасываем флаг, чтобы повторное открытие через меню снова показало окно.
    static bool s_window_open = true;
    static bool s_reset_open = false;
    if (s_reset_open) {
        s_window_open = true;
        s_reset_open = false;
    }

    const WorkerState state = deps.worker->snapshot();
    const Config cfg = deps.worker->get_config();

    // Черновик настроек: инициализируется из конфига воркера при первом кадре,
    // дальше редактируется пользователем. «Сбросить» возвращает его из воркера.
    static Config draft;
    static bool draft_loaded = false;
    static std::uint64_t draft_gen = 0;
    const std::uint64_t gen =
        deps.config_generation ? deps.config_generation() : 0;
    if (!draft_loaded) {
        draft = deps.config_load ? deps.config_load() : cfg;
        draft_loaded = true;
        draft_gen = gen;
    }

    // Размер/позиция окна управляются хостом через WindowCoordinator и
    // сохраняются в workspace (как у chat/RAG). Свой SetNextWindowSize здесь
    // конфликтовал бы с восстановлением из workspace, поэтому убран.
    const bool visible = ImGui::Begin("News Rewriter", &s_window_open);
    if (!s_window_open) {
        // Крестик нажат — применяем черновик настроек (автосейв) и скрываем окно.
        ImGui::End();
        if (deps.on_save) deps.on_save(draft);
        if (deps.on_close) deps.on_close();
        s_reset_open = true;
        return;
    }
    if (!visible) {
        // Окно свёрнуто в заголовок — содержимое не рисуем, но не закрываем.
        ImGui::End();
        return;
    }

    // Прокручиваемое содержимое: контент (статус, настройки, задачи) выше
    // дефолтной высоты окна, без скролла нижние поля обрезались бы и не
    // принимали ввод (в т.ч. вставку из буфера обмена).
    ImGui::BeginChild("scroll", ImVec2(0, 0), false);

    ImGui::TextUnformatted("Агент: обход адресов, рерайт новостей через LLM, сохранение локально");

    // Конфиг изменился в обход формы (агент в чате, смена профиля). Молча
    // перезаписывать черновик нельзя — в нём могут быть несохранённые правки;
    // поэтому предлагаем пользователю выбрать.
    if (gen != draft_gen) {
        ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.0f, 1.0f),
                           "Настройки изменены извне (агент или профиль).");
        ImGui::SameLine();
        if (ImGui::Button("Обновить форму##cfg_refresh")) {
            draft = deps.config_load ? deps.config_load() : cfg;
            draft_gen = gen;
        }
        ImGui::SameLine();
        if (ImGui::Button("Оставить мои правки##cfg_keep")) {
            draft_gen = gen;  // решаем сознательно: черновик не трогаем
        }
    }
    ImGui::Separator();

    // Статус воркера
    ImGui::TextColored(state.running ? ImVec4(1.0f, 0.85f, 0.0f, 1.0f)
                                     : ImVec4(0.3f, 1.0f, 0.3f, 1.0f),
                       "Воркер: %s", state.running ? "обход идёт" : "простаивает");
    ImGui::Text("Поток: %s", state.worker_active ? "активен" : "остановлен");
    ImGui::Text("Ожидающих задач: %d", state.pending_tasks);
    if (state.error_count > 0) {
        ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f),
                           "Итог последнего обхода: обработано %d, ОШИБОК: %d",
                           state.done_count, state.error_count);
    } else if (state.done_count > 0) {
        ImGui::TextColored(ImVec4(0.3f, 1.0f, 0.3f, 1.0f),
                           "Итог последнего обхода: обработано %d, ошибок: %d",
                           state.done_count, state.error_count);
    }
    ImGui::TextWrapped("Последнее: %s", state.last_message.c_str());

    // Метрики расхода LLM (оценка, т.к. хост не возвращает usage).
    ImGui::Separator();
    ImGui::TextUnformatted("Расход LLM (оценка):");
    ImGui::Text("Всего токенов: %llu  (промпт %llu / ответ %llu)",
                (unsigned long long)state.llm_total_tokens,
                (unsigned long long)state.llm_prompt_tokens,
                (unsigned long long)state.llm_completion_tokens);
    ImGui::Text("Вызовов: %d   Средняя скорость: %.1f ток/с   (за %.1f с)",
                state.llm_calls, state.llm_tokens_per_sec, state.llm_seconds);
    if (ImGui::Button("Сбросить метрики LLM")) {
        deps.worker->reset_token_metrics();
    }

    if (state.running) {
        if (ImGui::Button("Остановить обход")) {
            deps.worker->post(Command{CmdType::Stop});
        }
    } else {
        if (ImGui::Button("Обойти сейчас")) {
            // Применяем текущие правки из UI к воркеру (иначе несохранённый
            // чекбокс «превью» и пр. не подействовали бы до нажатия «Сохранить»).
            if (deps.on_save) deps.on_save(draft);
            deps.worker->post(Command{CmdType::RunNow});
        }
    }
    ImGui::SameLine();
    if (state.scheduled) {
        if (state.running) {
            ImGui::TextDisabled("расписание: каждые %d мин, следующий — после обхода",
                                cfg.schedule_minutes);
        } else if (state.next_run_in_seconds <= 0) {
            ImGui::TextDisabled("расписание: каждые %d мин, запуск сейчас",
                                cfg.schedule_minutes);
        } else {
            ImGui::TextDisabled("расписание: каждые %d мин, следующий через %s",
                                cfg.schedule_minutes,
                                format_duration(state.next_run_in_seconds).c_str());
        }
    } else {
        ImGui::TextDisabled("расписание выключено (только ручной запуск)");
    }

    ImGui::Separator();

    // Настройки
    if (ImGui::CollapsingHeader("Настройки", ImGuiTreeNodeFlags_DefaultOpen)) {
        render_settings(deps, draft);
        // «Сохранить» сам меняет поколение конфига — не показываем после него
        // предупреждение «изменено извне».
        if (deps.config_generation) draft_gen = deps.config_generation();
        ImGui::Separator();
    }

    // Статусы задач
    if (ImGui::CollapsingHeader("Задачи", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (state.articles.empty()) {
            ImGui::TextDisabled("Нет задач. Нажмите «Обойти сейчас».");
        }
        for (const auto& a : state.articles) {
            const ImVec4 color = status_color_task(a.status);
            ImGui::TextColored(color, "%-10s %s", task_status_name(a.status), a.source.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("%s", a.url.c_str());
            if (!a.error.empty()) {
                ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f), "  %s", a.error.c_str());
            }
            if (a.seo_score >= 0) {
                // Светофор по итоговому SEO-баллу (0..100).
                const float r = a.seo_score >= 80 ? 0.3f : (a.seo_score >= 70 ? 1.0f : 1.0f);
                const float g = a.seo_score >= 80 ? 1.0f : (a.seo_score >= 70 ? 0.85f : 0.3f);
                const float b = a.seo_score >= 70 ? 0.3f : 0.3f;
                ImGui::TextColored(ImVec4(r, g, b, 1.0f),
                                   "  SEO %d/100", a.seo_score);
                if (!a.seo_issues_text.empty()) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("%s", a.seo_issues_text.c_str());
                }
            }
        }
    }

    ImGui::EndChild();
    ImGui::End();

    // Окно предпросмотра (режим разведки): показываем пользователю, что именно
    // пойдёт в рерайт — ссылку на фото и фрагмент текста — и ждём решения.
    // Поля — read-only InputText, чтобы текст можно было выделить и скопировать
    // (Ctrl+C / ПКМ → Copy), в отличие от невыделяемого ImGui::Text.
    if (state.proposal_active && deps.worker) {
        ImGui::SetNextWindowSize(ImVec2(560, 460), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Предпросмотр извлечения##preview",
                         nullptr, ImGuiWindowFlags_NoCollapse)) {
            ImGui::TextDisabled("Источник: %s", state.proposal.source_url.c_str());
            ImGui::Text("Вариант %d из %d", state.proposal.candidate_index,
                        state.proposal.candidate_total);
            ImGui::Separator();

            ImGui::TextUnformatted("Заголовок (выделите и скопируйте, Ctrl+C):");
            {
                char buf[4096];
                std::snprintf(buf, sizeof(buf), "%s", state.proposal.title.c_str());
                ImGui::InputText("##pv_title", buf, sizeof(buf),
                                ImGuiInputTextFlags_ReadOnly);
                llama_gui::ui::InputTextContextMenu();
            }
            ImGui::Separator();

            ImGui::TextUnformatted("Фото (ссылка, выделите и скопируйте, Ctrl+C):");
            {
                char buf[8192];
                std::snprintf(buf, sizeof(buf), "%s", state.proposal.image.c_str());
                ImGui::InputText("##pv_image", buf, sizeof(buf),
                                ImGuiInputTextFlags_ReadOnly);
                llama_gui::ui::InputTextContextMenu();
            }
            ImGui::Separator();

            ImGui::TextUnformatted("Текст (первые 600 символов, выделите и скопируйте):");
            {
                char buf[8192];
                std::snprintf(buf, sizeof(buf), "%s", state.proposal.body_preview.c_str());
                ImGui::InputTextMultiline("##pv_body", buf, sizeof(buf),
                                          ImVec2(-1.0f, 150),
                                          ImGuiInputTextFlags_ReadOnly);
                llama_gui::ui::InputTextContextMenu();
            }
            ImGui::Separator();

            if (ImGui::Button("Одобрить##preview_approve")) {
                deps.worker->proposal_reply(Worker::ProposalResp::Approve);
            }
            ImGui::SameLine();
            if (ImGui::Button("Пересчитать##preview_reject")) {
                deps.worker->proposal_reply(Worker::ProposalResp::Reject);
            }
            ImGui::SameLine();
            ImGui::TextDisabled("Пересчитать — следующий вариант извлечения");
        }
        ImGui::End();
    }
}

} // namespace news_rewriter

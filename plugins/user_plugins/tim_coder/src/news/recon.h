#pragma once

#include <string>

#include "config.h"
#include "nr_json.h"

namespace news_rewriter {

// Снапшот страницы для агентской разведки: HTML на диске + метаданные.
struct ReconMeta {
    std::string id;
    std::string url;
    std::string final_url;
    std::string fetched_at;
    int bytes = 0;
    bool headless = false;  // DOM получен после JS-рендера
    bool thin = false;      // почти нет видимого текста (SPA-оболочка)
    std::string title;
};

// Каталог снапшотов: <agent_root>/recon (создаётся при сохранении).
std::string recon_dir(const std::string& agent_root);

// Сохранить снапшот. id вида "20261211-153000-1a2b3c4d" сортируется по
// времени; старые снапшоты (сверх kReconKeep) удаляются. false — не удалось
// записать.
bool recon_save(const std::string& dir, const std::string& url,
                const std::string& final_url, const std::string& html,
                bool headless, ReconMeta* out_meta);

// Загрузить снапшот по id (пусто или "latest" — самый свежий).
bool recon_load(const std::string& dir, const std::string& id,
                std::string* html, ReconMeta* meta);

// Список снапшотов (новые первыми), кратко: id/url/bytes/headless/title.
Json recon_list(const std::string& dir, int limit = 20);

// Отчёт по странице для модели: заголовок, meta/og, headings, кандидаты
// extractor'а, признаки списка новостей, длины. Без самого HTML.
Json recon_report(const std::string& html, const std::string& url,
                  const SourceExtract& cfg);

// Топ контейнеров DOM с метриками (длина текста, плотность ссылок, число
// абзацев) и готовым CSS-селектором: из них агент выбирает body_selector.
Json recon_container_candidates(const std::string& html, int limit = 15);

// Поиск подстроки по HTML с контекстом. Возвращает массив
// {offset, snippet}; пустой массив + found=false, если не найдено.
Json recon_search(const std::string& html, const std::string& pattern,
                  int context, int limit, bool* found);

// Пробное извлечение: strategy >= 0 — вариант extract_page_candidates,
// иначе extract_page по cfg (маркеры/эвристика). Возвращает поля статьи,
// превью и вердикт с причинами.
Json recon_test_extraction(const std::string& html, const std::string& url,
                           const SourceExtract& cfg, int strategy);

// Диагностика для жалоб вида «неверная обложка / мало текста / рекламный
// мусор»: что извлекается ТЕКУЩЕЙ схемой (полный текст до 6 КБ), кандидаты
// обложки с причинами, качество тела (рекламные/ссылочные строки), сравнение
// стратегий и детерминированные подсказки. Ничего не меняет.
Json recon_diagnose(const std::string& html, const std::string& url,
                    const SourceExtract& cfg);

} // namespace news_rewriter

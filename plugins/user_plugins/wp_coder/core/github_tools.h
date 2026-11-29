#pragma once

/*
 * github_tools.h — инструменты работы с GitHub (через gh CLI).
 *
 * Авторизация НЕ хранится в плагине: gh CLI сам держит OAuth-токен в
 * системном хранилище, а git push/pull идут по уже настроенному SSH-ключу.
 * Поэтому здесь нет ни чтения токена, ни записи его в файлы/argv.
 */

namespace coder {

/* Регистрация GitHub-инструментов в реестре. */
void register_github_tools();

} // namespace coder

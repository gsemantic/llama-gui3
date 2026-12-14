#pragma once

/*
 * settings_portability.h — очистка профиля перед переносом на другую машину.
 *
 * Отдельно от SettingsSnapshot, потому что это ЧИСТАЯ функция над JSON:
 * её можно проверить без ConfigManager, диска и UI. Снимок настроек
 * (settings_snapshot.cpp) только применяет её к текущим настройкам и
 * профилям.
 *
 * Правила (согласованы 2026-12-14):
 *   - один файл — весь переносимый профиль;
 *   - геометрия окна и данные монитора не переносятся: экран определяется
 *     при старте на новой машине;
 *   - локальные модели не переносятся: путь к модели вычищается, сами
 *     файлы огромны;
 *   - runtime-метрики не настройки;
 *   - секреты вычищаются, если include_secrets=false (ключи API, токены,
 *     пароли в custom-настройках плагинов).
 */

#include <string>

namespace llama_gui {
namespace core {

/* Возвращает очищенный JSON-профиль. Битая строка возвращается как есть:
 * чинить чужой JSON здесь нечем. */
std::string portable_profile_json(const std::string& profile_json,
                                  bool include_secrets);

} // namespace core
} // namespace llama_gui

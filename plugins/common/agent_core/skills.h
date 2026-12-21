// skills.h — базовый механизм навыков (markdown), по образцу opencode.
//
// Навык — это .md-файл: первая строка "# Имя" задаёт имя, строка
// "Description: ..." — краткое описание, остальное — тело. Всё подмешивается
// в системный промпт, чтобы модель знала, как действовать в типовых
// ситуациях.
#pragma once

#include "agent_ns.h"

#include <string>
#include <vector>

namespace AGENT_NS {

struct Skill {
    std::string name;
    std::string description;
    std::string body;
    std::string path;  // файл навыка: по нему тело читается инструментом read
    // Теги режимов из строки "Modes: news, helper". Пусто — навык доступен
    // всем режимам.
    std::vector<std::string> modes;
};

std::vector<Skill> load_skills(const std::string& dir);

// Блок для системного промпта (пустая строка, если навыков нет).
// mode: full — тела в промпте; index — только имя/описание/путь (тело
// читается по требованию); off — навыки не подмешиваются.
// tag_filter: режим (helper/news/…); навыки с чужими Modes отбрасываются.
std::string skills_prompt(const std::vector<Skill>& skills,
                          const std::string& mode = "full",
                          const std::string& tag_filter = "");

} // namespace AGENT_NS
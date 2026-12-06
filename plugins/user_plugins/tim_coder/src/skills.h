// skills.h — базовый механизм навыков (markdown), по образцу opencode.
//
// Навык — это .md-файл: первая строка "# Имя" задаёт имя, строка
// "Description: ..." — краткое описание, остальное — тело. Всё подмешивается
// в системный промпт, чтобы модель знала, как действовать в типовых
// ситуациях.
#pragma once

#include <string>
#include <vector>

namespace tim {

struct Skill {
    std::string name;
    std::string description;
    std::string body;
};

std::vector<Skill> load_skills(const std::string& dir);

// Блок для системного промпта (пустая строка, если навыков нет).
std::string skills_prompt(const std::vector<Skill>& skills);

} // namespace tim
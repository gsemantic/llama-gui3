#pragma once

/*
 * chat_image_cache.h — OpenGL-текстуры для изображений в ленте чата.
 *
 * Зачем кэш: лента перерисовывается каждый кадр, а загрузка файла с диска
 * и заливка текстуры в GPU на каждый кадр были бы невидимой, но настоящей
 * ценой на каждое сообщение. Ключ — путь, признак устаревания — mtime:
 * сгенерированное изображение может быть перезаписано (force=true), и
 * старую текстуру тогда показывать нельзя.
 *
 * Только UI-поток: вызовы OpenGL обязаны идти из потока, где живёт
 * контекст. Деструктор НЕ удаляет текстуры: кэш может умереть после
 * уничтожения GL-контекста, и glDeleteTextures тогда был бы вызовом в
 * никуда. Для явной очистки есть clear().
 */

#include "imgui.h"

#include <cstdint>
#include <string>
#include <unordered_map>

namespace llama_gui {
namespace ui {

class ChatImageCache {
public:
    /* Текстура файла или 0 при ошибке (файла нет, формат не поддержан).
     * width/height заполняются в пикселях оригинала. */
    ImTextureID texture(const std::string& path, int& width, int& height);

    /* Удалить все текстуры. Вызывать только при живом GL-контексте. */
    void clear();

private:
    struct Entry {
        unsigned int tex = 0;
        int width = 0;
        int height = 0;
        std::int64_t mtime = 0;
    };
    std::unordered_map<std::string, Entry> entries_;
};

} // namespace ui
} // namespace llama_gui

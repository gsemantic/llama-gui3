/*
 * chat_image_cache.cpp — загрузка изображений в OpenGL-текстуры.
 *
 * stb_image вендорен в external/stb (public domain, header-only): в проекте
 * не было ни одного декодера изображений, а тянуть libpng/libjpeg ради
 * превью дороже одного заголовка. WebP stb_image не умеет: для него
 * превью не будет, и сообщение покажет путь текстом.
 *
 * STB_IMAGE_IMPLEMENTATION определён ровно здесь и только здесь: второй
 * такой define дал бы duplicate symbols.
 */

#define STB_IMAGE_IMPLEMENTATION
#include "../../external/stb/stb_image.h"

#include <GL/glew.h>

#include "../include/ui/chat_image_cache.h"

#include <cstdint>
#include <filesystem>

namespace llama_gui {
namespace ui {

ImTextureID ChatImageCache::texture(const std::string& path, int& width,
                                    int& height) {
    width = 0;
    height = 0;
    if (path.empty()) return static_cast<ImTextureID>(0);

    std::error_code ec;
    const auto file_time = std::filesystem::last_write_time(path, ec);
    if (ec) return static_cast<ImTextureID>(0);
    const std::int64_t mtime =
        static_cast<std::int64_t>(file_time.time_since_epoch().count());

    auto it = entries_.find(path);
    if (it != entries_.end() && it->second.mtime == mtime) {
        width = it->second.width;
        height = it->second.height;
        return static_cast<ImTextureID>(static_cast<std::intptr_t>(it->second.tex));
    }
    if (it != entries_.end()) {
        /* Файл перезаписан (force=true у генерации) — старая текстура
         * больше не соответствует содержимому. */
        glDeleteTextures(1, &it->second.tex);
        entries_.erase(it);
    }

    int w = 0;
    int h = 0;
    int channels = 0;
    unsigned char* data = stbi_load(path.c_str(), &w, &h, &channels, 4);
    if (!data || w <= 0 || h <= 0) {
        if (data) stbi_image_free(data);
        return static_cast<ImTextureID>(0);
    }

    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, data);
    glBindTexture(GL_TEXTURE_2D, 0);
    stbi_image_free(data);

    Entry entry;
    entry.tex = tex;
    entry.width = w;
    entry.height = h;
    entry.mtime = mtime;
    entries_.emplace(path, entry);

    width = w;
    height = h;
    return static_cast<ImTextureID>(static_cast<std::intptr_t>(tex));
}

void ChatImageCache::clear() {
    for (auto& [path, entry] : entries_) {
        (void)path;
        if (entry.tex) glDeleteTextures(1, &entry.tex);
    }
    entries_.clear();
}

} // namespace ui
} // namespace llama_gui

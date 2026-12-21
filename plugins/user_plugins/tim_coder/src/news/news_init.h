#pragma once

#include <string>

#include "plugins/plugin_api.h"

namespace news_rewriter {

// Инициализация подсистемы news: ConfigStore, Worker, sink-фабрики, UI-зависимости.
// Вызывается из ll_plugin_init плагина tim_coder.
bool init_news_subsystem(LlamaPluginHost* host, const LlamaHostApi* api,
                         const std::string& data_dir);

// Остановка worker и освобождение ресурсов.
void shutdown_news_subsystem();

// Отрисовка окна News Rewriter (ImGui). Вызывается из ll_plugin_render.
void render_news_ui(LlamaPluginHost* host, const LlamaHostApi* api,
                    LlamaPluginWindow* window);

// Меню и команды news (регистрируются один раз при init).
void register_news_commands(LlamaPluginHost* host, const LlamaHostApi* api,
                            LlamaPluginMenu* parent_menu);

} // namespace news_rewriter

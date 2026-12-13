#pragma once

#include "plugins/plugin_api.h"

namespace news_rewriter {

// Регистрирует режим агента News Rewriter в основном чате
// (LlamaPluginAgentMode) и панель под лентой сообщений.
// Вызывать после agent_bridge::set_* и после инициализации worker.
void register_agent_mode(LlamaPluginHost* host, const LlamaHostApi* api);

// Отменяет текущий ход и дожидается его завершения перед выгрузкой .so.
void shutdown_agent_mode();

} // namespace news_rewriter

#pragma once

#include <string>

#include "plugins/plugin_api.h"

namespace news_rewriter {

class ConfigStore;
class Worker;

// Мост между предметными инструментами агента (news_tools.cpp) и ядром
// плагина. Указатели ставит plugin_main при инициализации и обнуляет при
// выгрузке; сами инструменты живут в agent_core и ничего не знают о
// деталях реализации.
namespace agent_bridge {

void set_config_store(ConfigStore* store);
void set_worker(Worker* worker);
void set_host(LlamaPluginHost* host, const LlamaHostApi* api);

ConfigStore* config_store();
Worker* worker();
LlamaPluginHost* host();
const LlamaHostApi* api();

// Каталоги плагина в данных приложения: <data_dir>/news_rewriter и её
// подкаталог agent (рабочий корень агента: снапшоты, сессии, архив).
std::string data_root();
std::string agent_root();

} // namespace agent_bridge

} // namespace news_rewriter

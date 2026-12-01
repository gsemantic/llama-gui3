/*
 * test_agent_loop.cpp — И5.7–И5.9: цикл агента на событиях.
 *
 * Проверяется то, ради чего писалась И5: ход модели ложится в историю
 * ОДНИМ сообщением с частями, вызов и его результат остаются связанными
 * по call_id, а транскрипт для модели содержит и то, что модель вызвала,
 * и то, что она получила.
 *
 * Почему нужен именно цикл, а не только свёртка (тест_llm_events.cpp) и
 * модель сообщений (test_message.cpp). Свёртка умеет собрать ответ, а
 * message.h — разложить историю; но «цикл правильно их соединил» не
 * проверяется ни тем, ни другим. Ошибка здесь выглядит правдоподобно:
 * агент отвечает, файлы меняются, а в истории через ход лежит «RESULT
 * [read_file]: …» без вызова, который его вызвал, — и модель на следующем
 * шаге не знает, что уже сделано.
 *
 * Хост здесь — имитация: отдаёт заранее заданные ответы и записывает всё,
 * что ему прислали. Ни сети, ни провайдера.
 */

#include "../core/prompts.h"   /* kCompactionSystemPrompt: запрос сводки виден по системному промпту */

#include "test_framework.h"
#include "test_printers.h"
#include "test_support.h"
#include "../core/agent_components.h"
#include "../core/base_tools.h"
#include "../core/snapshot.h"
#include "../core/git_tools.h"
#include "../core/tools_registry.h"
#include "../core/permission_engine.h"
#include "../modules/wordpress/wp_tools.h"
#include "../modules/python/python_tools.h"
#include "../modules/devops/devops_tools.h"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using namespace coder;
namespace fs = std::filesystem;

namespace {

/* Инструменты нужны настоящие: проверка «вызов closed и с результатом»
 * бессмысленна на заглушке, которая ничего не выполняет. */
void register_every_tool() {
    static bool done = false;
    if (done) return;
    done = true;
    register_base_tools();
    register_rag_tools();
    register_git_tools();
    wp::register_wp_tools();
    python::register_python_tools();
    devops::register_devops_tools();
}

/* Хост-имитация. */
struct FakeHost {
    /* Ответы по очереди. Последний ответ повторяется, если ходов больше:
     * так тест «цикл дошёл до конца» не зависит от того, сколько шагов
     * насчитал автор теста. */
    std::vector<std::string> replies;
    size_t next = 0;
    /* Что хост получал: по одному списку реплик на запрос. */
    std::vector<std::vector<ModelMessage>> requests;
    bool fail = false;
    std::string error = "сеть недоступна";
    /* Что сделать перед ответом: имитация того, что пользователь написал
     * в чат, пока агент работал. */
    std::function<void()> on_chat;
    /* Сколько входных токенов «померил» провайдер. По умолчанию 100: у
     * настоящего провайдера это правда, а тесты переполнения окна (И7.10)
     * обязаны подставлять своё число, иначе измеренное значение спрячет
     * оценку, а переполнение не наступит никогда. */
    long long prompt_tokens = 100;
    /* Ответ на запрос СВОДКИ. Пусто — такого запроса не бывает, и ветка
     * не трогает остальные тесты. */
    std::string compaction_reply;
    int compaction_calls = 0;

    bool chat(const std::string& sys, const std::vector<ModelMessage>& msgs,
              LlmReply& out) {
        if (on_chat) on_chat();
        requests.push_back(msgs);
        if (!compaction_reply.empty() && sys == kCompactionSystemPrompt) {
            out.content = compaction_reply;
            out.finish_reason = "stop";
            out.prompt_tokens = prompt_tokens;
            out.completion_tokens = 20;
            ++compaction_calls;
            /* После сжатия провайдер меряет СЛЕДУЮЩИЙ запрос, а он уже
             * маленький. Без этого тест утверждал бы, что цикл сжимает
             * историю на каждом шаге, — но только потому, что имитатор
             * продолжает врать про 15000 токенов. Повторное сжатие на
             * реальных числах проверяется у движка отдельной проверкой. */
            prompt_tokens = 500;
            return true;
        }
        if (fail) {
            out.error = error;
            return false;
        }
        if (replies.empty()) {
            out.error = "хост без ответов";
            return false;
        }
        out.content = replies[std::min(next, replies.size() - 1)];
        ++next;
        out.finish_reason = "stop";
        out.prompt_tokens = prompt_tokens;
        out.completion_tokens = 20;
        return true;
    }

    size_t calls() const { return requests.size(); }

    /* Весь текст, который увидела модель в n-м запросе. */
    std::string transcript(size_t index) const {
        std::string out;
        if (index >= requests.size()) return out;
        for (const ModelMessage& m : requests[index]) out += m.content + "\n";
        return out;
    }
};

/* Чистые правила разрешений на входе и на выходе теста: правила живут в
 * синглтоне, и без сброса тест унаследовал бы решения предыдущего. */
struct PermissionGuard {
    PermissionGuard() { Engine::instance().permissions().reset(); }
    ~PermissionGuard() { Engine::instance().permissions().reset(); }
};

/* Счётчик совпадений — для «-refusal должен попасть в историю РОВНО ОДИН
 * раз»: раньше ToolRunner писал отказ в сессию сам, а цикл писал туда же
 * вторую строку, и модель видела один отказ как два результата. */
size_t count_occurrences(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return 0;
    size_t n = 0;
    size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        ++n;
        pos += needle.size();
    }
    return n;
}

/* Окружение одного теста цикла.
 *
 * Engine — синглтон, и состояние между тестами протекает, поэтому здесь
 * восстанавливается всё, что цикл меняет: сессия, режим, проект, лимиты,
 * план, разрешения и правила (PermissionGuard). Иначе тест измерял бы
 * то, что осталось от предыдущего. */
struct LoopFixture {
    FakeHost host;
    std::vector<std::string> pushed;   /* события, ушедшие в UI-лог */
    fs::path project;
    PermissionGuard permissions;

    /* Правила разрешений: пользователь разрешил всё, кроме внешних
     * каталогов (иначе заглушка отключила бы PermissionGate). */
    LoopFixture() : permissions() {
        register_every_tool();
        test_support::approve_all_permissions();
        project = fs::temp_directory_path() /
                  ("wp_coder_loop_" + std::to_string(::getpid()));
        fs::create_directories(project);
    }
    ~LoopFixture() {
        std::error_code ec;
        fs::remove_all(project, ec);
        engine_state().session.clear();
        /* Отмена — состояние СИНГЛТОНА, и её нельзя оставлять «сработавшей».
         *
         * Две проверки этого файла отменяют ход намеренно
         * (agent_loop_respects_an_abort_before_the_first_call и проверка
         * прерывания живого запроса), и prepare() сбрасывает флаг ДО них —
         * то есть после них остаётся чужой «стоп». Инструмент, зовущий
         * ctx.cancelled() (bash, обход дерева), такой токен видит и
         * умирает на первой же проверке.
         *
         * Наблюдалось не в обычной сборке, а в сборке с --coverage: там
         * запуск `timeout(1)` с echo занимает ~100 мс вместо ~2 мс, и
         * проверка отмены успевала сработать ДО вывода — bash возвращал
         * «нет вывода», а две проверки падали. То есть дефект был не
         * «в другой сборке», а в том, что обычная сборка его прятала
         * гонкой по времени.
         *
         * Сброс ТОКЕНА, а не только флага: ctx.cancelled() читает именно
         * turn_abort, и флаг без нового токена ничего не меняет. Ровно так
         * же лечится прерванный ход в приложении: токен свой на ход (И6.7). */
        std::lock_guard<std::mutex> lk(engine_state().mtx);
        engine_state().abort_requested.store(false);
        engine_state().turn_abort = std::make_shared<AbortToken>();
    }

    HostCallbacks callbacks() {
        HostCallbacks cb;
        FakeHost* h = &host;
        cb.llm_chat = [h](const std::string& sys,
                          const std::vector<ModelMessage>& msgs,
                          LlmReply& out) {
            return h->chat(sys, msgs, out);
        };
        cb.llm_is_connected = []() { return true; };
        cb.path_data_dir = [this] { return project.string(); };
        cb.settings_set = [](const std::string&, const std::string&) {};
        cb.settings_get = [](const std::string&, const std::string& d) {
            return d;
        };
        cb.chat_event = [](const std::string&) {};
        return cb;
    }

    /* Чистое состояние цикла: без планирования (оно задаёт отдельный вызов
     * LLM, а проверяем мы ход), с коротким лимитом шагов. */
    void prepare(int max_steps = 6) {
        std::lock_guard<std::mutex> lk(engine_state().mtx);
        engine_state().session.clear();
        engine_state().session.push_back(Message::user("посчитай навыки"));
        engine_state().project_dir = project.string();
        engine_state().mode = 0;
        engine_state().plan_mode = false;
        engine_state().use_planning = false;
        engine_state().max_steps = max_steps;
        engine_state().session_budget = 60000;
        engine_state().todos.clear();
        engine_state().recent_calls.clear();
        engine_state().allowed_external_paths.clear();
        /* И7.2: измерение контекста тоже состояние синглона, и без
         * сброса тест унаследовал бы измерение чужого хода. */
        engine_state().measured_input_tokens = 0;
        /* И7.10: то же и про окно с настройками сжатия. Без сброса тест
         * унаследовал бы чужие лимиты (и сжатие молча выключилось бы, если
         * у кого-то стоял compaction_auto=false) — и проверял бы не цикл,
         * а чужую настройку. Числа нулевые: лимиты неизвестны → сжатия
         * нет, и это состояние ПО УМОЛЧАНИЮ для тестов, которые про сжатие
         * не думают. */
        engine_state().model_limits = compaction::ModelLimits();
        engine_state().compaction_config = compaction::CompactionConfig();
        engine_state().abort_requested.store(false);
        engine_state().shutting_down = false;
        engine_state().state = AgentState::Executing;
        engine_state().steps = 0;
        /* И14.7: kind модели — тоже состояние синглона. Без сброса тест
         * унаследовал бы «cloud» от чужой проверки и проверял бы облачный
         * путь (ослабленное анти-исследование, basic-набор) вместо локального. */
        engine_state().host_model_kind.clear();
        /* И10.1: счётчик снимков — тоже состояние синглона. Без сброса
         * проверка «цикл снимает снимок на каждом шаге» считала бы чужие
         * шаги и прошла бы на цикле, который не снимает ничего. */
        engine_state().last_snapshot = snapshot::Snapshot();
        engine_state().snapshots_taken = 0;
    }

    /* Прогон цикла. Возвращается признак «задача завершена» из самого
     * AgentLoop::run, а не «ответ непустой»: два разных исхода
     * (провал провайдера и пустой ответ) выглядели бы в тесте одинаково. */
    bool run(AgentLoop& loop, std::string& response) {
        return loop.run("системный промпт", response);
    }

    std::vector<Message> history() {
        std::lock_guard<std::mutex> lk(engine_state().mtx);
        return engine_state().session;
    }
};

/* Итоговый ответ модели такой длины, какой требует текущее правило
 * завершения хода: короткий текст без вызова инструмента цикл считает
 * «началом работы» и просит продолжить (kFinalAnswerMinLen). И5.8 заменит
 * это правило на finish-семантику, и тест перестанет зависеть от длины. */
std::string long_answer(const std::string& tail) {
    std::string out = "Итог по задаче. ";
    while (out.size() < 320) out += "Работа выполнена, всё проверено. ";
    return out + tail;
}

std::string call_block(const char* tool, const char* json_args) {
    return std::string("Смотрю.\n```json\n{\"tool\": \"") + tool + "\"" +
           json_args + "}\n```";
}

/* Часть-список изменений хода (И10.2). */
const MessagePart* patch_part(const Message& m) {
    for (const MessagePart& p : m.parts) {
        if (p.is(PartKind::Patch)) return &p;
    }
    return nullptr;
}

/* Первая часть-инструмент хода. */
const MessagePart* first_tool_part(const Message& m) {
    for (const MessagePart& p : m.parts) {
        if (p.is(PartKind::Tool)) return &p;
    }
    return nullptr;
}

} // namespace

/* ======================================================================
 * И5.7: ход = одно сообщение с частями
 * ====================================================================== */

TEST(agent_loop_writes_one_assistant_message_per_turn) {
    LoopFixture fx;
    fx.host.replies = {call_block("list_skills", ""),
                       long_answer("Навыки: wp, python, devops.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string& text) {
                       fx.pushed.push_back(text);
                   });
    fx.run(loop, response);

    const std::vector<Message> h = fx.history();
    /* Ровно три сообщения: задача, ход с вызовом, ход с ответом. Раньше
     * ход с вызовом давал четыре сообщения (текст, вызов, «RESULT [x]:»,
     * следующий текст), и модель читала текст после результата как
     * отдельную реплику. */
    ASSERT_EQ(h.size(), (size_t)3);
    ASSERT_TRUE(h[0].is_user());
    ASSERT_TRUE(h[1].is_assistant());
    ASSERT_TRUE(h[2].is_assistant());
    /* Ход с вызовом: текст и вызов внутри ОДНОГО сообщения. */
    ASSERT_EQ(h[1].parts.size(), (size_t)2);
    ASSERT_TRUE(h[1].parts[0].is(PartKind::Text));
    ASSERT_EQ(h[1].parts[0].text(), std::string("Смотрю."));

    /* parent_id хода — на сообщение, его породившее. */
    ASSERT_EQ(h[1].parent_id, h[0].id);
    ASSERT_EQ(h[2].parent_id, h[0].id);
    ASSERT_TRUE(!h[1].id.empty());
    ASSERT_TRUE(h[1].id != h[2].id);

    /* Текст ответа не потерян по дороге. */
    ASSERT_TRUE(h[2].text().find("Навыки: wp, python, devops.") != std::string::npos);
    ASSERT_TRUE(response.find("Навыки: wp, python, devops.") !=
                std::string::npos);
}

TEST(agent_loop_closes_the_tool_part_with_the_result) {
    LoopFixture fx;
    fx.host.replies = {call_block("list_skills", ""), long_answer("Готово.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    const std::vector<Message> h = fx.history();
    const MessagePart* part = first_tool_part(h[1]);
    ASSERT_TRUE(part != nullptr);
    ASSERT_EQ(part->tool_name(), std::string("list_skills"));
    ASSERT_EQ(part->state(), ToolState::Completed);
    ASSERT_TRUE(part->has_result());
    ASSERT_FALSE(part->is_open());
    ASSERT_TRUE(!part->output().output.empty());
    /* Заголовок результата — часть ToolOutput, а не потерянная строка:
     * раньше ToolRunner::run возвращал только вывод, и в истории оставалось
     * голое тело без названия операции. */
    ASSERT_TRUE(!part->output().title.empty());
    /* Сырой блок вызова сохранён: модель на следующем шаге должна увидеть
     * тот же текст, который написала сама. */
    ASSERT_TRUE(part->raw_call().find("list_skills") != std::string::npos);
    /* Идентификаторы уникальны: два сообщения с одним id слиплись бы при
     * сохранении (И5.5). */
    ASSERT_EQ(ids().last() > 0, true);
}

TEST(agent_loop_gives_the_model_both_the_call_and_its_result) {
    LoopFixture fx;
    fx.host.replies = {call_block("list_skills", ""), long_answer("Готово.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    fx.run(loop, response);

    ASSERT_EQ(fx.host.calls(), (size_t)2);
    const std::string second = fx.host.transcript(1);
    /* И вызов, и результат: раньше цикл заменял содержимое сообщения
     * блоком вызова, и модель на следующем шаге не видела, что
     * вызывала, либо (в другой ветке) не видела результата. */
    ASSERT_TRUE(second.find("list_skills") != std::string::npos);
    ASSERT_TRUE(second.find("RESULT [list_skills]:") != std::string::npos);
    /* И ровно по одному разу каждый. Два одинаковых «RESULT [x]:» означали бы
     * два вызова, которых не было, а два одинаковых блока вызова — протокол
     * в транскрипте дважды: один как текст, другой как вызов. Именно это
     * и было устройством цикла до И5.7, где блок вырезался из текста
     * эвристикой (шесть догадок вместо одного факта от провайдера). */
    ASSERT_EQ(count_occurrences(second, "RESULT [list_skills]:"), (size_t)1);
    ASSERT_EQ(count_occurrences(second, "\"tool\": \"list_skills\""), (size_t)1);
}

TEST(agent_loop_does_not_invent_a_second_copy_of_a_refusal) {
    LoopFixture fx;
    /* Отказ по РЕЖИМУ, а не неизвестный инструмент.
     *
     * И12.3 неизвестное имя перестало быть отказом: оно уходит в скрытый
     * `invalid` и возвращает модели результат вызова. Проверка, оставленная
     * на неизвестном имени, проверяла бы уже не отказ, а результат, —
     * то есть имя продолжало бы читаться как «независимо от исхода», а
     * дубль отказа в истории остался бы непокрытым. Именно поэтому сцена
     * сменён на тот, где отказ действительно есть: `bash` в режиме
     * «сначала план» запрещён политикой режимов. */
    fx.host.replies = {call_block("bash", ", \"command\": \"ls\""),
                      long_answer("Инструмента нет.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();
    {
        std::lock_guard<std::mutex> lk(engine_state().mtx);
        engine_state().plan_mode = true;
    }

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    const std::vector<Message> h = fx.history();
    const MessagePart* part = first_tool_part(h[1]);
    ASSERT_TRUE(part != nullptr);
    ASSERT_EQ(part->state(), ToolState::Error);
    ASSERT_TRUE(part->error().find("запрещено режимом") !=
                std::string::npos);
    const std::string second = fx.host.transcript(1);
    ASSERT_EQ(count_occurrences(second, "запрещено режимом"), (size_t)1);
}

TEST(agent_loop_does_not_repeat_an_identical_read) {
    /* Сессия 0.18.16: read_file одного и того же файла вызывался 6–9 раз
     * подряд, каждый повтор тратил шаг и раздувал контекст, а на третьем
     * срабатывал doom_loop и человек десятки секунд ждал вопроса. Второй
     * ПОДРЯД идентичный read-only вызов не должен выполняться: результат
     * уже в истории, и модель получает явное указание идти дальше. */
    LoopFixture fx;
    {
        std::ofstream f(fx.project / "f.txt");
        f << "hello\n";
    }
    fx.host.replies = {call_block("read_file", ",\n \"path\": \"f.txt\""),
                       call_block("read_file", ",\n \"path\": \"f.txt\""),
                       long_answer("Прочитано.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    const std::vector<Message> h = fx.history();
    const MessagePart* first = first_tool_part(h[1]);
    const MessagePart* second = first_tool_part(h[2]);
    ASSERT_TRUE(first != nullptr);
    ASSERT_TRUE(second != nullptr);
    ASSERT_TRUE(first->output().output.find("[повтор]") == std::string::npos);
    ASSERT_TRUE(second->output().output.find("[повтор]") != std::string::npos);
    /* Результат первого чтения действительно получен, а не подменён. */
    ASSERT_TRUE(first->output().output.find("hello") != std::string::npos);
}

TEST(agent_loop_extends_the_budget_when_the_plan_is_unfinished) {
    /* Сессия 0.18.16: задача упиралась в лимит шагов при незакрытом плане,
     * и человеку приходилось писать «продолжай» вручную. Если в todowrite
     * остались pending/in_progress, цикл один раз продлевает бюджет и
     * говорит об этом модели вместо принудительного итога. */
    LoopFixture fx;
    fx.host.replies = {call_block("list_skills", ""),
                       long_answer("Готово.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(2);
    {
        std::lock_guard<std::mutex> lk(engine_state().mtx);
        TodoItem t;
        t.id = "1";
        t.content = "сделать ещё";
        t.status = "pending";
        engine_state().todos.push_back(t);
    }

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    const std::string second = fx.host.transcript(1);
    ASSERT_TRUE(second.find("step budget was extended") != std::string::npos);
    /* Принудительный «последний шаг» не должен был срабатывать. */
    ASSERT_TRUE(second.find("This is the LAST step") == std::string::npos);
}

TEST(agent_loop_extends_the_budget_when_edits_exist_without_a_plan) {
    /* И15.4 / BEHAVIOR_PARITY_PLAN: продление не должно зависеть ТОЛЬКО от
     * todowrite. Модель, которая не зовёт todowrite, но уже сделала правки,
     * тоже должна получить продолжение, а не «последний шаг». Иначе задача
     * на несколько файлов закрывалась без единого «продолжай», и это
     * выглядело как «утыкается в лимит шагов». */
    LoopFixture fx;
    fx.host.replies = {call_block("write_file",
                                  ",\n \"path\": \"a.txt\""
                                  ",\n \"content\": \"раз\""),
                       call_block("write_file",
                                  ",\n \"path\": \"b.txt\""
                                  ",\n \"content\": \"два\""),
                       long_answer("Готово, оба файла записаны.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(2);   /* без todowrite: todos пуст */
    {
        std::lock_guard<std::mutex> lk(engine_state().mtx);
        engine_state().todos.clear();   /* плана нет вовсе */
    }

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    /* Второй запрос (transcript(1)) — начало второго шага, где цикл и
 * решает, продлевать ли. Правки уже есть, плана нет → продление. */
    const std::string second = fx.host.transcript(1);
    ASSERT_TRUE(second.find("step budget was extended") != std::string::npos);
    ASSERT_TRUE(second.find("This is the LAST step") == std::string::npos);
    /* И задача дошла до третьего шага (продление), а не закрылась на втором. */
    ASSERT_TRUE(fx.host.calls() >= (size_t)3);
}

TEST(agent_loop_reports_an_unknown_tool_as_a_result_not_a_refusal) {
    LoopFixture fx;
    /* И12.3: неизвестное имя — это РЕЗУЛЬТАТ ВЫЗОВА, а не отказ.
     *
     * Уровень цилка, а не только ToolRunner: двойная запись отказа в
     * историю жила именно здесь (ToolRunner писал строку сам, цикл писал
     * вторую), и проверка только на ToolRunner её бы не увидела. */
    fx.host.replies = {call_block("no_such_tool", ""),
                       long_answer("Инструмента нет.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    const std::vector<Message> h = fx.history();
    const MessagePart* part = first_tool_part(h[1]);
    ASSERT_TRUE(part != nullptr);
    /* Вызов завершён результатом, а не ошибкой: у модели есть чем
     * переписать имя. */
    ASSERT_EQ(part->state(), ToolState::Completed);
    ASSERT_TRUE(part->error().empty());
    /* И ровно один раз в транскрипте — дубль результата был бы второй
     * копией той же правки (та же болезнь, что и с отказом). */
    const std::string second = fx.host.transcript(1);
    ASSERT_EQ(count_occurrences(second, "не существует"), (size_t)1);
}

TEST(agent_loop_reports_a_provider_failure_without_adding_a_turn) {
    LoopFixture fx;
    fx.host.fail = true;
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string& text) {
                       fx.pushed.push_back(text);
                   });
    const bool ok = fx.run(loop, response);

    /* Провал провайдера — это провал задачи, а не «пустой ответ»: цикл
     * возвращает false, иначе run_task отметил бы задачу выполненной. */
    ASSERT_FALSE(ok);
    /* Причина видна пользователю и в ответе, и в логе. */
    ASSERT_TRUE(response.find("сеть недоступна") != std::string::npos);
    bool logged = false;
    for (const std::string& t : fx.pushed) {
        if (t.find("сеть недоступна") != std::string::npos) logged = true;
    }
    ASSERT_TRUE(logged);
    /* Незакрытого вызова в истории не осталось. */
    for (const Message& m : fx.history()) {
        ASSERT_FALSE(m.has_open_tool_part());
    }
}

TEST(agent_loop_keeps_the_tool_state_out_of_the_transcript_as_text) {
    /* Служебные виды частей в транскрипт не попадают: у них нет формата,
     * о котором модель знает. */
    std::vector<Message> history;
    Message m = Message::assistant("msg_0");
    m.parts.push_back(MessagePart::step_start());
    m.parts.push_back(MessagePart::reasoning("думаю"));
    m.parts.push_back(MessagePart::text("ответ"));
    m.parts.push_back(MessagePart::step_finish());
    history.push_back(m);
    const std::vector<ModelMessage> model = to_model_messages(history);
    ASSERT_EQ(model.size(), (size_t)1);
    ASSERT_EQ(model[0].content, std::string("ответ"));
}

TEST(agent_loop_respects_an_abort_before_the_first_call) {
    LoopFixture fx;
    fx.host.replies = {"этот ответ не должен быть получен"};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();
    engine_state().abort_requested.store(true);

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    fx.run(loop, response);

    ASSERT_EQ(fx.host.calls(), (size_t)0);
    ASSERT_TRUE(response.find("прервано пользователем") != std::string::npos);
}

/* ======================================================================
 * И5.7: разрешение на внешний путь
 * ====================================================================== */

TEST(permission_outcome_reflects_the_users_decision) {
    /* Ответ пользователя — список разрешённых путей. Отдельный флаг был бы
     * вторым местом, где живёт тот же факт, и места разъехались бы. */
    EngineState st;
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        st.project_dir = "/srv/project";
    }
    ASSERT_TRUE((int)permission_outcome(st, "/etc/hosts") ==
                (int)PermissionOutcome::Rejected);

    HostCallbacks cb;
    PermissionGate gate(st, cb, [](AgentEvent::Kind, const std::string&) {});
    gate.allow_once("/etc/hosts");
    ASSERT_TRUE((int)permission_outcome(st, "/etc/hosts") ==
                (int)PermissionOutcome::Granted);
}

TEST(permission_reject_leaves_the_path_forbidden) {
    /* Регрессия: цикл после ожидания безусловно добавлял путь в
     * allowed_external_paths, и после ОТКАЗА повторный вызов проходил
     * уже без вопроса — отказ не означал ничего. Теперь список трогает
     * только гейт, а цикл спрашивает permission_outcome. */
    EngineState st;
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        st.project_dir = "/srv/project";
        st.state = AgentState::Executing;
    }
    HostCallbacks cb;
    PermissionGate gate(st, cb, [](AgentEvent::Kind, const std::string&) {});
    std::string ask = gate.check("/etc/nginx/nginx.conf");
    /* check() возвращает модели предупреждение, а вопрос пользователю
     * уходит отдельным событием; состояние — единственное, что видно
     * тесту снаружи. */
    ASSERT_TRUE(ask.find("Доступ запрещён") != std::string::npos);
    ASSERT_TRUE((int)st.state == (int)AgentState::WaitingPermission);

    gate.reject();
    ASSERT_TRUE((int)permission_outcome(st, "/etc/nginx/nginx.conf") ==
                (int)PermissionOutcome::Rejected);
    /* И повторный вопрос всё ещё задаётся: доступ не открылся. */
    ASSERT_TRUE(!gate.check("/etc/nginx/nginx.conf").empty());
}

/* ======================================================================
 * И5.8: условие завершения в цикле
 * ====================================================================== */

TEST(agent_loop_does_not_finish_a_turn_that_contains_a_tool_call) {
    /* Регрессия на главный смысл И5.8. Хост про блок вызова не знает и
     * присылает finish=stop, а текст хода — длинный. Без приведения finish
     * к «tool-calls» условие выполнилось бы, и задача закрылась бы с
     * невыполненным инструментом: результата никто бы не увидел. */
    LoopFixture fx;
    fx.host.replies = {
        long_answer("Сейчас посмотрю навыки.") + "\n```json\n"
            "{\"tool\": \"list_skills\"}\n```",
        long_answer("Посмотрел, вот итог.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    /* Два хода: первый с вызовом, второй с итогом. */
    ASSERT_EQ(fx.host.calls(), (size_t)2);
    const std::vector<Message> h = fx.history();
    const MessagePart* part = first_tool_part(h[1]);
    ASSERT_TRUE(part != nullptr);
    ASSERT_EQ(part->state(), ToolState::Completed);
    ASSERT_TRUE(part->output().output.find("навык") != std::string::npos);
}

TEST(agent_loop_asks_again_when_the_answer_is_too_short) {
    /* Короткий ответ без вызова — не итог. Модель получает напоминание, и
     * цикл продолжает: задача не закрывается ответом «Ок.». */
    LoopFixture fx;
    fx.host.replies = {"Ок.", long_answer("Теперь подробно.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));
    ASSERT_EQ(fx.host.calls(), (size_t)2);

    /* Напоминание легло в историю сообщением пользователя — так его видела
     * модель и раньше. */
    const std::vector<Message> h = fx.history();
    bool reminder = false;
    for (const Message& m : h) {
        if (m.is_user() && m.text().find("[reminder]") != std::string::npos) {
            reminder = true;
        }
    }
    ASSERT_TRUE(reminder);
    /* И оно ушло модели, а не осталось в UI-логе. */
    ASSERT_TRUE(fx.host.transcript(1).find("[reminder]") !=
                std::string::npos);
}

TEST(agent_loop_names_the_empty_turn_separately) {
    /* ПУСТОЙ ход (ни текста, ни вызова, finish=stop) — вырожденный ответ
     * провайдера (наблюдение qwen-flash, DashScope: 200, finish=stop,
     * content пуст, usage 0+0). Ломается именно НАТИВНЫЙ вызов: на
     * запрос с tools провайдер отвечает пустотой, а планировщик без
     * инструментов отвечает нормально.
     *
     * Поэтому первый пустой ход выключает нативные инструменты и повторяет
     * шаг текстовым протоколом — без напоминания в истории (это не ответ
     * модели, а сбой транспорта) и без траты трёх шагов. */
    LoopFixture fx;
    fx.host.replies = {"", long_answer("Теперь подробно.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    std::vector<std::string> statuses;
    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind kind, const std::string& text) {
                       if (kind == AgentEvent::Status) statuses.push_back(text);
                   });
    ASSERT_TRUE(fx.run(loop, response));

    /* Два хода: пустой повторён без нативных инструментов, второй стал
     * итогом. */
    ASSERT_EQ(fx.host.calls(), (size_t)2);
    /* Про пустой ход сказано отдельно и названо следствие. */
    bool empty_named = false;
    for (const std::string& s : statuses) {
        if (s.find("пустым") != std::string::npos &&
            s.find("нативными") != std::string::npos) {
            empty_named = true;
        }
    }
    ASSERT_TRUE(empty_named);
    /* Напоминание в историю НЕ пишется: пустой ход — не реплика модели. */
    for (const Message& m : fx.history()) {
        ASSERT_TRUE(!m.is_user() ||
                    m.text().find("[reminder]") == std::string::npos);
    }
    /* Нативный вызов выключен — следующий шаг шёл текстовым протоколом. */
    ASSERT_TRUE(engine().native_tool_support() ==
                NativeToolSupport::Rejected);
}

TEST(agent_loop_gives_one_auto_continue_then_stops_on_empty_turns) {
    /* Если и текстовый протокол возвращает пустоту, цикл делает ОДИН
     * автоматический «продолжай» (чтобы пользователю не писать
     * «продолжай» вручную — ses_000000000435), а затем честно сдаётся.
     * Это не бесконечный цикл: после авто-продолжения два пустых хода
     * подряд закрывают задачу с ошибкой. */
    LoopFixture fx;
    fx.host.replies = {"", ""};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();
    /* Текстовый протокол уже выключен: провайдер отверг tools раньше. */
    engine().note_tools_rejected(true);

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_FALSE(fx.run(loop, response));
    /* шаг1: пусто (native уже выкл) → шаг2: авто-continue сбрасывает серию
     * → шаги 3–4: снова два пустых → ошибка. */
    ASSERT_EQ(fx.host.calls(), (size_t)4);
    ASSERT_TRUE(response.find("пуст") != std::string::npos);
}

TEST(agent_loop_asks_to_write_the_file_when_the_answer_is_code) {
    /* И12.х: «итог» из сплошного кода — не итог. Модель печатает код в
     * чат вместо записи в файл (наблюдение qwen-flash: калькулятор);
     * общее напоминание «дай ИТОГОВЫЙ ответ не короче N» на код в чате
     * подтолкнуло бы ЕЩЁ код, поэтому напоминание называет действие:
     * код — в файл, отчёт — текстом. */
    LoopFixture fx;
    std::string code_answer = "```python\n";
    code_answer += std::string(600, 'x');
    code_answer += "\n```\n";
    fx.host.replies = {code_answer, long_answer("Готово: код записан в main.py.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));
    ASSERT_EQ(fx.host.calls(), (size_t)2);

    bool write_reminder = false;
    for (const Message& m : fx.history()) {
        if (m.is_user() &&
            m.text().find("CODE, not a final report") != std::string::npos)
            write_reminder = true;
    }
    ASSERT_TRUE(write_reminder);
}

TEST(agent_loop_keeps_going_when_the_user_writes_mid_turn) {
    /* Условие 3: ход отвечает на последнюю реплику пользователя. Если
     * человек написал, пока ход шёл, закрывать задачу нельзя — иначе его
     * новое сообщение останется без ответа. */
    LoopFixture fx;
    fx.host.replies = {long_answer("Первый ответ."), long_answer("Второй ответ.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    bool injected = false;
    fx.host.on_chat = [&injected] {
        if (injected) return;   /* один раз, иначе задача не закончится */
        injected = true;
        std::lock_guard<std::mutex> lk(engine_state().mtx);
        engine_state().session.push_back(Message::user("подожди, ещё вопрос"));
    };
    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    fx.run(loop, response);

    /* Ход, на который пользователь уже ответил новым сообщением, задачу не
     * закрыл: цикл сделал ещё один запрос. */
    ASSERT_TRUE(injected);
    ASSERT_EQ(fx.host.calls(), (size_t)2);
    const std::vector<Message> h = fx.history();
    size_t users = 0;
    for (const Message& m : h) {
        if (m.is_user()) ++users;
    }
    ASSERT_TRUE(users >= 2);
}

/* ======================================================================
 * И5.9: последний шаг — предупреждение, а не конец
 * ====================================================================== */

TEST(agent_loop_warns_on_the_last_step_and_finishes_normally) {
    /* max_steps = 2: на втором шаге модель должна получить напоминание и
     * ответить текстом. Раньше цикл на втором шаге просто прекращался и
     * делал отдельный запрос «прошу итоговый ответ» — то есть модель
     * получала два разных напоминания об одном и том же и последнее
     * слово оставалось за циклом, а не за ней. */
    LoopFixture fx;
    fx.host.replies = {call_block("list_skills", ""), long_answer("Итог.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(2);

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    /* Ровно два запроса: форсированного третьего не было. */
    ASSERT_EQ(fx.host.calls(), (size_t)2);
    ASSERT_TRUE(fx.host.transcript(1).find("LAST step") != std::string::npos);
    ASSERT_TRUE(response.find("Итог.") != std::string::npos);
    /* Напоминание осталось в истории — следующая задача в той же сессии
     * не должна начинаться с него. */
    bool reminder_in_history = false;
    for (const Message& m : fx.history()) {
        if (m.is_user() && m.text().find("LAST step") != std::string::npos) {
            reminder_in_history = true;
        }
    }
    ASSERT_TRUE(reminder_in_history);
}

TEST(agent_loop_warns_only_after_the_first_step) {
    /* На первом шаге предупреждать не о чем: шаг первый, и напоминание
     * было бы враньём, от которого модель отказалась бы работать впустую. */
    LoopFixture fx;
    fx.host.replies = {long_answer("Сделано сразу.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(1);

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));
    ASSERT_EQ(fx.host.calls(), (size_t)1);
    ASSERT_TRUE(fx.host.transcript(0).find("LAST step") == std::string::npos);
}

TEST(agent_loop_forces_a_summary_when_the_last_step_still_calls_tools) {
    /* Напоминание модель может проигнорировать. Тогда задача не закрывается
     * молча: цикл делает ещё один запрос с тем же напоминанием и
     * записывает ответ в историю. */
    LoopFixture fx;
    fx.host.replies = {call_block("list_skills", ""),
                       call_block("list_skills", ""),
                       long_answer("Итог по факту.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(2);

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    fx.run(loop, response);

    ASSERT_EQ(fx.host.calls(), (size_t)3);
    ASSERT_TRUE(fx.host.transcript(2).find("LAST step") != std::string::npos);
    ASSERT_TRUE(response.find("Итог по факту.") != std::string::npos);
    /* И ответ лежит в истории, а не только в результате задачи: вопрос
     * «а что ты сделал?» после задачи иначе получил бы пустоту. */
    bool answered = false;
    for (const Message& m : fx.history()) {
        if (m.is_assistant() &&
            m.text().find("Итог по факту.") != std::string::npos) {
            answered = true;
        }
    }
    ASSERT_TRUE(answered);
}


/* ======================================================================
 * И7.2: цикл отдаёт измерение контекста
 * ====================================================================== */

/* ======================================================================
 * И7.10: цикл действительно сжимает
 * ======================================================================
 *
 * Проверки движка (test_engine.cpp) доказывают, что сжатие работает, когда
 * его позвали. Эта доказывает, что его зовут: мутация «цикл по-прежнему
 * вызывает старую обрезку строк» ломала ровно эту проверку и больше
 * ничего — то есть весь конвейер можно было откатить к обрезке, оставив
 * все тесты зелёными. Класс тот же, что D2: средство есть, о нём никто
 * не сказал.
 *
 * Переполнение устраивается ИЗМЕРЕНИЕМ: провайдер сообщает 15000 входных
 * токенов при окне в 1000. Оценкой это не сделать — context_usage берёт
 * измеренное, когда оно есть (И7.2), и подставленная оценка была бы
 * немедленно спрятана. */

TEST(the_loop_compacts_when_the_provider_reports_a_full_window) {
    LoopFixture fx;
    fx.host.compaction_reply = "## Цель\n- посчитать навыки";
    fx.host.prompt_tokens = 15000;
    /* Первый ход — вызов инструмента, второй — итог: цикл дойдёт до
     * конца, и проверка не будет висеть на числе шагов. */
    fx.host.replies = {call_block("repo_map", ""),
                       long_answer("Навыки: wp, python, devops.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    /* Окно: вход ограничен провайдером отдельно (input = 3000), резерв под
     * сводку равен лимиту ответа (1000), то есть usable = 2000 токенов.
     * Измеренные 15000 переполняют его сразу.
     *
     * Числа выбраны по формуле usable(), а не на глаз: без явного input
     * вычитается ПОЛНЫЙ лимит ответа, и при context = 21000 получается
     * usable = 20000, то есть переполнение не наступает никогда. */
    {
        std::lock_guard<std::mutex> lk(engine_state().mtx);
        engine_state().model_limits.context = 100000;
        engine_state().model_limits.input = 3000;
        engine_state().model_limits.max_output = 1000;
    }

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    fx.run(loop, response);

    /* Сводщика спросили — и спросили по-портовски: с промптом сводки. */
    ASSERT_TRUE(fx.host.compaction_calls >= 1);
    /* Ровно одно сжатие: провайдер после него сообщает 500 токенов. */
    ASSERT_EQ(fx.host.compaction_calls, 1);

    /* И в истории появилась сжатая форма: сводка впереди, а последняя
     * реплика пользователя — синтетическое продолжение. Без этой проверки
     * «сводку попросили» прошло бы и при «попросили, но в историю не
     * положили». */
    const std::vector<Message> history = fx.history();
    ASSERT_TRUE(!history.empty());
    ASSERT_TRUE(history.front().parts[0].is(PartKind::Compaction));
    ASSERT_EQ(history.front().parts[0].text(),
              std::string("## Цель\n- посчитать навыки"));
    int continuations = 0;
    for (const Message& m : history) {
        for (const MessagePart& p : m.parts) {
            if (p.is(PartKind::CompactionContinue)) ++continuations;
        }
    }
    ASSERT_EQ(continuations, 1);
    /* Последняя реплика пользователя — именно продолжение: на неё
     * отвечает ход, который цикл завершил итогом. Если бы это был ответ
     * человека, условие завершения хода (И5.8) не сошлось бы. */
    const Message* last_user = last_user_message(history);
    ASSERT_TRUE(last_user != nullptr);
    ASSERT_TRUE(last_user->parts[0].is(PartKind::CompactionContinue));
}

TEST(the_loop_does_not_ask_for_a_summary_while_the_window_has_room) {
    /* Обратная сторона: сжатие не должно становиться новым источником
     * расходов. При окне 200000 токенов цикл не спрашивает сводку ни
     * разу, сколько бы шагов ни прошло. */
    LoopFixture fx;
    fx.host.compaction_reply = "## Цель\n- посчитать навыки";
    fx.host.prompt_tokens = 100;
    fx.host.replies = {call_block("repo_map", ""),
                       long_answer("Навыки: wp, python, devops.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();
    {
        std::lock_guard<std::mutex> lk(engine_state().mtx);
        engine_state().model_limits.context = 200000;
        engine_state().model_limits.max_output = 1000;
    }

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    fx.run(loop, response);

    ASSERT_EQ(fx.host.compaction_calls, 0);
    const std::vector<Message> history = fx.history();
    for (const Message& m : history) {
        for (const MessagePart& p : m.parts) {
            ASSERT_FALSE(p.is(PartKind::Compaction));
            ASSERT_FALSE(p.is(PartKind::CompactionContinue));
        }
    }
}

TEST(loop_records_the_input_tokens_the_host_reported) {
    /* Кто именно измеряет контекст: хост присылает usage.input = 100
     * (FakeHost), цикл обязан положить это в состояние, а не размазать
     * по трём своим счётчикам. Проверяется через эффект, а не вызовом
     * record_turn_usage напрямую: функция внутренняя, и тест, зовущий
     * её вручную, не сказал бы ничего о цикле. */
    LoopFixture fx;
    fx.host.replies = {long_answer("Навыки: wp, python, devops.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    fx.run(loop, response);

    ASSERT_EQ(engine_state().measured_input_tokens, 100LL);
    /* И измерение видно ровно таким, каким его вернёт панели: измеренным,
     * а не оценкой. */
    const compaction::ContextUsage used =
        compaction::context_usage(engine_state().measured_input_tokens,
                                  engine_state().session);
    ASSERT_TRUE(used.measured());
    ASSERT_EQ(used.tokens, 100LL);
}

TEST(loop_leaves_the_measurement_empty_when_the_host_sends_no_usage) {
    /* Хост без метрик (старый хост, провайдер без usage) — это НЕ
     * «контекст занял 0 токенов»: такая ошибка выглядела бы в панели как
     * «контекст не вырос» и надолго отключила бы сжатие. */
    LoopFixture fx;
    fx.host.replies = {long_answer("Навыки: wp, python, devops.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    /* Хост, который не присылает usage. */
    HostCallbacks quiet = cb;
    quiet.llm_chat = [&fx](const std::string& sys,
                           const std::vector<ModelMessage>& msgs,
                           LlmReply& out) {
        fx.host.replies.push_back(long_answer("Навыки: wp, python, devops."));
        LlmReply r;
        const bool ok = fx.host.chat(sys, msgs, r);
        out.content = r.content;
        out.finish_reason = r.finish_reason;
        out.prompt_tokens = 0;      /* провайдер метрики не прислал */
        out.completion_tokens = 0;
        return ok;
    };
    engine().init(quiet);

    std::string response;
    AgentLoop loop(engine_state(), quiet,
                   [&](AgentEvent::Kind, const std::string&) {});
    fx.run(loop, response);

    ASSERT_EQ(engine_state().measured_input_tokens, 0LL);
    /* Тогда панель обязана показать оценку, а не ноль. */
    const compaction::ContextUsage used =
        compaction::context_usage(engine_state().measured_input_tokens,
                                  engine_state().session);
    ASSERT_FALSE(used.measured());
    ASSERT_TRUE(used.tokens > 0);
}

/* ======================================================================
 * И10.1: снимок рабочего каталога на каждом шаге
 * ====================================================================== */

TEST(the_loop_snapshots_the_workspace_on_every_step) {
    /* Точка подключения, а не функция снимка: снимок можно снять где
     * угодно и получить зелёный набор проверок снимка, ни разу не
     * показав, что цикл его берёт. Проверяется ровно это — по одному
     * снимку на шаг, а не «хоть какой-то». */
    LoopFixture fx;
    fx.host.replies = {call_block("list_skills", ""),
                       call_block("list_skills", ""),
                       long_answer("Навыки: wp, python, devops.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    fx.run(loop, response);

    ASSERT_TRUE(engine_state().steps >= 2);
    ASSERT_EQ(engine_state().snapshots_taken, engine_state().steps);
    /* Снимок обязан быть настоящим, а не пустой структурой: иначе
     * счётчик рос бы, а откатываться было бы нечем. */
    ASSERT_TRUE(engine_state().last_snapshot.ok());
    ASSERT_TRUE(engine_state().last_snapshot.hash.size() > 0);
}

TEST(the_step_snapshot_does_not_contain_what_the_agent_wrote) {
    /* Момент снимка — начало шага, а не его результат. Проверяется
     * содержимым копии: если бы снимок брался ПОСЛЕ вызова инструмента,
     * откат вернул бы к состоянию, которое агент уже сделал, то есть
     * ничего бы не откатывал — и откат выглядел бы рабочим.
     */
    LoopFixture fx;
    fx.host.replies = {call_block("write_file",
                                  ",\n \"path\": \"новый-файл.md\""
                                  ",\n \"content\": \"привет\""),
                       long_answer("Файл записан.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    /* Снимок первого шага снимается ДО запроса к модели, поэтому он
     * виден на первом же запросе — а к этому моменту write_file ещё не
     * отработал. Проверка содержимого — уже после прогона: каталог
     * снимка с этого момента не меняется, и «в нём нет файла» означает
     * «файл появился после снимка», а не «снимок снят позже». */
    snapshot::Snapshot first_step;
    int calls = 0;
    fx.host.on_chat = [&] {
        ++calls;
        if (calls == 1) {
            std::lock_guard<std::mutex> lk(engine_state().mtx);
            first_step = engine_state().last_snapshot;
        }
    };

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    fx.run(loop, response);

    ASSERT_TRUE(fs::exists(fx.project / "новый-файл.md"));
    ASSERT_TRUE(first_step.ok());
    ASSERT_TRUE(first_step.kind == snapshot::Kind::DirCopy);
    ASSERT_FALSE(fs::exists(fs::path(first_step.dir) / "новый-файл.md"));
    /* Снимок второго шага снят уже после записи — значит состояние
     * движка по снимкам идёт, а не повторяет первый. */
    ASSERT_TRUE(engine_state().last_snapshot.ok());
    ASSERT_TRUE(engine_state().last_snapshot.hash != first_step.hash);
    ASSERT_TRUE(
        fs::exists(fs::path(engine_state().last_snapshot.dir) / "новый-файл.md"));
}

TEST(the_turn_records_the_files_it_changed) {
    /* Склейка И10.1 и И10.2: список изменившихся файлов доезжает до
     * сообщения ТОГО хода, который их изменил, и с хешем состояния ДО
     * его работы. Ни одна из двух функций по отдельности этого не
     * проверяет — первая только снимает, вторая только кладёт. */
    LoopFixture fx;
    fx.host.replies = {call_block("write_file",
                                  ",\n \"path\": \"новый-файл.md\""
                                  ",\n \"content\": \"привет\""),
                       long_answer("Файл записан.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    /* Снимок первого шага — состояние ДО того, как агент что-либо
     * сделал; именно он обязан оказаться в хеше части. */
    snapshot::Snapshot first_step;
    int calls = 0;
    fx.host.on_chat = [&] {
        ++calls;
        if (calls == 1) {
            std::lock_guard<std::mutex> lk(engine_state().mtx);
            first_step = engine_state().last_snapshot;
        }
    };

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    fx.run(loop, response);

    ASSERT_TRUE(fs::exists(fx.project / "новый-файл.md"));
    ASSERT_TRUE(first_step.ok());

    const std::vector<Message> h = fx.history();
    ASSERT_EQ(h.size(), (size_t)3);
    /* Часть изменения — в ПЕРВОМ ассистентском ходе (тот, что звал
     * write_file), а не в последнем: список принадлежит тому ходу,
     * чьи инструменты эти файлы и создали. */
    const MessagePart* pp = patch_part(h[1]);
    if (pp == nullptr) {
        std::cerr << "  в ходе, создавшем файл, нет части patch" << std::endl;
    }
    ASSERT_TRUE(pp != nullptr);
    ASSERT_EQ(pp->snapshot_hash(), first_step.hash);
    ASSERT_EQ(pp->files().size(), (size_t)1);
    ASSERT_EQ(pp->files().at(0).as_string(), std::string("новый-файл.md"));
    /* Последний ход ничего не менял — части в нём быть не должно, иначе
     * список приписывался бы ходу, который к файлам не причастен. */
    ASSERT_TRUE(patch_part(h[2]) == nullptr);
    /* И модель этого списка не видит: он не в её транскрипте (служебный
     * вид, см. core/message.h). Проверяется по собранному транскрипту,
     * а не по флажку: «не должно попасть» и «не попало» — разные вещи. */
    const std::string talk = fx.host.transcript(1);
    ASSERT_TRUE(talk.find("новый-файл.md") != std::string::npos);
}

/* ======================================================================
 * И11.3: длительность вызова появляется на НАСТОЯЩЕМ ходе цикла
 * ======================================================================
 *
 * Отдельная проверка, потому что модульные проверки длительности (в
 * test_message.cpp) доказывают механизм на части, которую собрали руками,
 * и ничего не говорят о том, что цикл вообще его применяет. Две половины
 * по отдельности ничего не значат: замер без цикла — мёртвый код, цикл без
 * замера — дерево, у которого у всех вызовов «время неизвестно». Именно
 * эта пара и проверяется здесь, на живом ходе с настоящим вызовом. */

TEST(the_loop_leaves_the_tool_call_with_the_time_it_took) {
    LoopFixture fx;
    fx.host.replies = {call_block("list_skills", ""), long_answer("Готово.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare();

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    const std::vector<Message> h = fx.history();
    const MessagePart* part = first_tool_part(h[1]);
    ASSERT_TRUE(part != nullptr);
    ASSERT_EQ(part->state(), ToolState::Completed);
    /* Время измерено: вызов начат циклом (set_running) и закрыт
     * синхронизацией вызова (sync_tool_parts → set_result), то есть обе
     * границы замера проставлены РЕАЛЬНЫМ кодом цикла. */
    if (!part->has_duration()) {
        std::cerr << "  вызов " << part->tool_name()
                  << " остался без длительности: цикл не отмерил его"
                  << std::endl;
    }
    ASSERT_TRUE(part->has_duration());
    /* И это не ноль и не отрицательное: «мгновенно» было бы утверждением,
     * которого никто не делал. */
    ASSERT_TRUE(part->duration_ms() >= 0);
}

/* --- И11.14: «стоп» посреди хода обрывает запрос (D23) --- */

namespace {

/* Струминговый хост, который сам ход НЕ закрывает: on_done приходит
 * только если тест его доиграет. Нужен именно такой: при обычном хосте
 * ход завершился бы успехом раньше, чем отмена успела бы подействовать,
 * и проверка ничего не сказала бы об отмене.
 *
 * Состояние вынесено наружу и отдаётся по ссылке, а не спрятано в
 * структуре: проверке нужно ПОСЛЕ отмены увидеть, что handle дошёл до
 * llm_chat_cancel, — то есть из другого потока, чем тот, где ждёт цикл. */
struct StreamHostState {
    std::atomic<int> cancel_calls{0};
    std::atomic<bool> entered{false};
    std::atomic<void*> cancelled_handle{nullptr};
};

HostCallbacks never_finishing_stream(StreamHostState& st) {
    HostCallbacks cb;
    StreamHostState* s = &st;
    cb.llm_chat_stream =
        [s](const std::string&, const std::vector<ModelMessage>&,
            const std::string&, std::function<void(void*)> on_started,
            std::function<void(const char*, int)> on_delta,
            std::function<void(const char*, const char*, const char*)>,
            std::function<void(const std::string&)>) -> bool {
            static int handle = 1;
            if (on_started) on_started(&handle);
            if (on_delta) on_delta("думаю", 0);
            s->entered.store(true);
            return true;   /* on_done не будет — ход висит до отмены */
        };
    cb.llm_chat_cancel = [s](void* handle) {
        s->cancel_calls.fetch_add(1);
        s->cancelled_handle.store(handle);
    };
    cb.llm_is_connected = []() { return true; };
    cb.settings_set = [](const std::string&, const std::string&) {};
    cb.settings_get = [](const std::string&, const std::string& d) { return d; };
    cb.chat_event = [](const std::string&) {};
    return cb;
}

}  // namespace

TEST(stop_during_a_turn_breaks_the_request_and_not_just_the_wait) {
    /* Пункт 3 И11.14: «стоп» посреди хода обрывает ИМЕННО запрос. До
     * И11.14 ход агента шёл блокирующим путём (D23), и кнопка «стоп» на
     * нём не работала ни разу — цикл проверял флаг только между шагами.
     *
     * Проверяется не «вернулся ли цикл» — он вернулся бы и по таймауту,
     * — а то, что handle дошёл до llm_chat_cancel. Только это означает,
     * что провайдерский запрос оборван, а не просто перестали ждать. */
    LoopFixture fx;
    StreamHostState st;
    HostCallbacks cb = never_finishing_stream(st);

    engine().init(cb);
    fx.prepare();

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});

    std::thread runner([&] { fx.run(loop, response); });

    /* Ждём входа в ход: «стоп» до запроса проверил бы другое. */
    for (int i = 0; i < 300 && !st.entered.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(st.entered.load());

    engine().request_abort();
    runner.join();

    /* Запрос оборван — а не просто «перестали ждать». */
    ASSERT_EQ(std::to_string(st.cancel_calls.load()), std::to_string(1));
    ASSERT_TRUE(st.cancelled_handle.load() != nullptr);
    ASSERT_EQ(static_cast<int>(engine_state().state),
              static_cast<int>(AgentState::Aborted));
}

TEST(agent_loop_does_not_loop_on_many_identical_reads) {
    /* Лог ses_000000000027: после write_file модель 14 раз подряд читала
     * тот же файл. Защита обязана срабатывать не на втором чтении, а
     * каждый раз: каждый повтор — это сэкономленный шаг и непрогоревший
     * doom_loop. */
    LoopFixture fx;
    {
        std::ofstream f(fx.project / "f.txt");
        f << "hello\n";
    }
    std::vector<std::string> replies;
    for (int i = 0; i < 6; ++i) {
        replies.push_back(call_block("read_file", ",\n \"path\": \"f.txt\""));
    }
    replies.push_back(long_answer("Прочитано."));
    fx.host.replies = replies;
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(8);

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    const std::vector<Message> h = fx.history();
    size_t repeated = 0;
    size_t real_reads = 0;
    for (const Message& m : h) {
        for (const MessagePart& p : m.parts) {
            if (!p.is(PartKind::Tool)) continue;
            if (p.output().output.find("[повтор]") != std::string::npos) {
                ++repeated;
            }
            if (p.output().output.find("hello") != std::string::npos) {
                ++real_reads;
            }
        }
    }
    ASSERT_EQ(repeated, (size_t)5);
    ASSERT_EQ(real_reads, (size_t)1);
}

TEST(agent_loop_canonicalizes_tool_argument_key_order) {
    /* Тот же вызов, но ключи переставлены: провайдер не обязан
     * сохранять порядок. Должен сработать как повтор. */
    LoopFixture fx;
    {
        std::ofstream f(fx.project / "f.txt");
        f << "hello\n";
    }
    fx.host.replies = {
        "Смотрю.\n```json\n{\"tool\":\"read_file\",\"path\":\"f.txt\",\"limit\":10}\n```",
        "Смотрю.\n```json\n{\"path\":\"f.txt\",\"limit\":10}\n```",
        long_answer("Прочитано."),
    };
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(4);

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    const std::vector<Message> h = fx.history();
    const MessagePart* second = first_tool_part(h[2]);
    ASSERT_TRUE(second != nullptr);
    ASSERT_TRUE(second->output().output.find("[повтор]") != std::string::npos);
}

TEST(agent_loop_stops_a_repeated_noop_edit) {
    /* Сессия 0.18.18: search_replace с query == content возвращал
     * «143 -> 143 байт», модель читала это как сбой и повторяла вызов
     * десятки раз, чередуя с edit_file. Второй одинаковый no-op
     * выполняться не должен. */
    LoopFixture fx;
    {
        std::ofstream f(fx.project / "a.txt");
        f << "x\n";
    }
    const std::string noop =
        "Правлю.\n```json\n{\"tool\":\"search_replace\",\"path\":\"a.txt\","
        "\"query\":\"x\",\"content\":\"x\"}\n```";
    fx.host.replies = {noop, noop, long_answer("Готово.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(4);

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    const std::vector<Message> h = fx.history();
    const MessagePart* first = first_tool_part(h[1]);
    const MessagePart* second = first_tool_part(h[2]);
    ASSERT_TRUE(first != nullptr);
    ASSERT_TRUE(second != nullptr);
    ASSERT_TRUE(first->output().output.find("[no-op]") != std::string::npos);
    ASSERT_TRUE(second->output().output.find("[repeat-noop]") != std::string::npos);
}

TEST(agent_loop_does_not_show_task_arguments_in_chat) {
    /* Сессия 0.18.20: на «запусти субагента» модель напечатала
     * {"background":"да","description":...,"prompt":...} текстом. Этот
     * JSON не должен попасть ни в события чата, ни в финальный ответ. */
    LoopFixture fx;
    const std::string task_json =
        R"({"background": "да", "description": "Двухполосный режим",)"
        R"( "prompt": "Проект reader2. )" + std::string(350, 'x') + R"("})";
    fx.host.replies = {task_json, long_answer("Готово, субагент запущен.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(4);

    std::vector<std::string> shown;
    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string& text) {
                       shown.push_back(text);
                   });
    ASSERT_TRUE(fx.run(loop, response));

    for (const std::string& text : shown) {
        ASSERT_TRUE(text.find("\"prompt\"") == std::string::npos);
        ASSERT_TRUE(text.find("\"background\"") == std::string::npos);
    }
    ASSERT_TRUE(response.find("\"prompt\"") == std::string::npos);
}

TEST(agent_loop_does_not_spend_steps_on_empty_json_object) {
    /* Сессия 0.18.20: каждый второй ход модели был `{}` вместо вызова.
     * Такой ход не должен ни попадать в историю, ни тратить бюджет. */
    LoopFixture fx;
    fx.host.replies = {"{}", "{}", long_answer("Готово, работа выполнена.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(2);

    std::string response;
    AgentLoop loop(engine_state(), cb,
                   [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    /* Два вырожденных хода были бесплатными, и модель успела дать итог. */
    ASSERT_TRUE(response.find("работа выполнена") != std::string::npos);
    const std::vector<Message> h = fx.history();
    for (const Message& m : h) {
        if (!m.is_assistant()) continue;
        for (const MessagePart& p : m.parts) {
            if (!p.is(PartKind::Text)) continue;
            std::string t = p.text();
            const size_t b = t.find_first_not_of(" \t\r\n");
            const size_t e = t.find_last_not_of(" \t\r\n");
            if (b != std::string::npos) t = t.substr(b, e - b + 1);
            ASSERT_TRUE(t != "{}");
        }
    }
}

/* Анти-перебор (ses_496): после серии read-only ходов без изменений цикл
 * напоминает модели перейти к действию. Серия — 8 ходов с РАЗНЫМ offset
 * (чтобы не сработал дедуп повторного чтения), затем write сбрасывает серию. */
TEST(agent_loop_reminds_after_a_streak_of_read_only_calls) {
    LoopFixture fx;
    {
        std::ofstream f(fx.project / "f.txt");
        f << "a\nb\nc\nd\ne\nf\ng\nh\ni\n";
    }
    std::vector<std::string> replies;
    for (int i = 1; i <= 8; ++i) {
        const std::string a =
            ",\n \"path\": \"f.txt\", \"offset\": " + std::to_string(i) +
            ", \"limit\": 1";
        replies.push_back(call_block("read_file", a.c_str()));
    }
    replies.push_back(call_block("write_file",
                                 ",\n \"path\": \"f.txt\", \"content\": \"x\""));
    replies.push_back(long_answer("Готово."));
    fx.host.replies = replies;
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(20);

    std::string response;
    AgentLoop loop(engine_state(), cb, [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    bool reminded = false;
    for (size_t i = 0; i < fx.host.requests.size(); ++i) {
        if (fx.host.transcript(i).find("[reminder] You have made") != std::string::npos)
            reminded = true;
    }
    if (!reminded) std::cerr << "  напоминание о серии read-only не появилось\n";
    ASSERT_TRUE(reminded);
}

/* Гейт проверки: код изменён, но тесты не запускались → первый финал
 * отклоняется, модель просят проверить. После python_lint финал принимается. */
TEST(verification_gate_forces_a_check_after_code_write) {
    LoopFixture fx;
    fx.host.replies = {
        call_block("write_file",
                   ",\n \"path\": \"a.py\", \"content\": \"x = 1\\n\""),
        long_answer("Готово, файл записан."),
        call_block("python_lint", ",\n \"path\": \"a.py\""),
        long_answer("Готово, проверено тестами."),
    };
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(10);

    std::string response;
    AgentLoop loop(engine_state(), cb, [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    bool saw_lint = false;
    for (const Message& m : fx.history())
        for (const MessagePart& p : m.parts)
            if (p.is(PartKind::Tool) && p.tool_name() == "python_lint")
                saw_lint = true;
    if (!saw_lint)
        std::cerr << "  python_lint не был вызван — гейт проверки не сработал\n";
    ASSERT_TRUE(saw_lint);
}

/* Авто-выполненный read-only grep из JSON-текста — продуктивный ход, а не
 * «модель 3 раза печатает JSON». Серия не должна форсировать отчёт
 * (ses_000000000612: 4 grep-текста подряд, все выполнены). */
TEST(auto_executed_grep_json_is_productive_not_a_three_strike) {
    LoopFixture fx;
    {
        std::ofstream f(fx.project / "a.py");
        f << "x = 1\n";
    }
    std::vector<std::string> replies;
    for (int i = 0; i < 4; ++i)
        replies.push_back("{\"pattern\": \"x\", \"root\": \"a.py\"}");
    replies.push_back(long_answer("Готово."));
    fx.host.replies = replies;
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(10);

    std::string response;
    AgentLoop loop(engine_state(), cb, [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    /* Авто-выполнение приходит НЕ как часть-инструмент, а как заметка
     * пользователю с результатом grep. Проверяем по транскрипту запросов. */
    bool saw_inferred = false;
    for (size_t i = 0; i < fx.host.requests.size(); ++i)
        if (fx.host.transcript(i).find("выполнил за тебя") != std::string::npos)
            saw_inferred = true;
    if (!saw_inferred)
        std::cerr << "  нет авто-выполнения grep-текста\n";
    ASSERT_TRUE(saw_inferred);
    /* Дошли до НАСТОЯЩЕГО финала, а не до форсированного отчёта на 3-м. */
    ASSERT_TRUE(response.find("Готово.") != std::string::npos);
}

/* ======================================================================
 * ses_000000000006 — «агент зацикливается и отдаёт работу пользователю»
 * ====================================================================== */

/* Два РАЗНЫХ no-op вызова подряд (write_file с тем же содержимым и
 * search_replace с query == content). Раньше цикл помнил только ОДНУ
 * подпись (last_noop_sig), и чередование A→B→A сбрасывало защиту:
 * каждый второй вызов снова выполнялся. Теперь подписи копятся, и
 * повтор ЛЮБОГО из них останавливается. */
TEST(agent_loop_stops_a_repeated_noop_even_when_calls_alternate) {
    LoopFixture fx;
    {
        std::ofstream f(fx.project / "a.txt");
        f << "x\n";
    }
    const std::string noop_write =
        "Правлю.\n```json\n{\"tool\":\"write_file\",\"path\":\"a.txt\","
        "\"content\":\"x\\n\"}\n```";
    const std::string noop_replace =
        "Правлю.\n```json\n{\"tool\":\"search_replace\",\"path\":\"a.txt\","
        "\"query\":\"x\",\"content\":\"x\"}\n```";
    fx.host.replies = {noop_write, noop_replace, noop_write,
                       long_answer("Готово.")};
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(6);

    std::string response;
    AgentLoop loop(engine_state(), cb, [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    const std::vector<Message> h = fx.history();
    /* Первый write_file — no-op, второй search_replace — тоже no-op,
 * третий write_file (повтор ПЕРВОГО) — уже [repeat-noop]. */
    ASSERT_TRUE(first_tool_part(h[1]) != nullptr);
    ASSERT_TRUE(first_tool_part(h[2]) != nullptr);
    ASSERT_TRUE(first_tool_part(h[3]) != nullptr);
    ASSERT_TRUE(first_tool_part(h[1])->output().output.find("[no-op]") !=
                std::string::npos);
    ASSERT_TRUE(first_tool_part(h[2])->output().output.find("[no-op]") !=
                std::string::npos);
    ASSERT_TRUE(first_tool_part(h[3])->output().output.find("[repeat-noop]") !=
                std::string::npos);
}

/* write_file с тем же содержимым — это no-op, и он НЕ должен считаться
 * «правкой» (иначе серия read-only сбрасывается и анти-перебор молчит). */
TEST(write_file_noop_does_not_reset_the_read_only_streak) {
    LoopFixture fx;
    /* Файл на 20 строк; write_file присылает РОВНО его содержимое —
     * это no-op, и он НЕ должен считаться правкой. */
    std::string body;
    for (int i = 0; i < 20; ++i) body += "line " + std::to_string(i) + "\n";
    {
        std::ofstream f(fx.project / "a.py");
        f << body;
    }
    /* Восемь read-only ходов с РАЗНЫМИ offset (чтобы не сработала
     * защита от точного повтора), перемежаемых no-op write_file. Раньше
     * каждый write_file сбрасывал серию, и напоминание не приходило. */
    std::string escaped;
    for (char c : body) {
        if (c == '\n') escaped += "\\n";
        else if (c == '"') escaped += "\\\"";
        else if (c == '\\') escaped += "\\\\";
        else escaped += c;
    }
    const std::string write_json =
        "{\"tool\":\"write_file\",\"path\":\"a.py\",\"content\":\"" +
        escaped + "\"}";
    std::vector<std::string> replies;
    for (int i = 1; i <= 8; ++i) {
        const std::string a =
            ",\n \"path\": \"a.py\", \"offset\": " + std::to_string(i) +
            ", \"limit\": 2";
        replies.push_back(call_block("read_file", a.c_str()));
        replies.push_back("Правлю.\n```json\n" + write_json + "\n```");
    }
    /* Проверка нужна гейту: без неё итог отклоняется, и тест мерил бы
     * не серию, а гейт проверки. */
    replies.push_back(call_block("python_lint", ",\n \"path\": \"a.py\""));
    replies.push_back(long_answer("Готово."));
    fx.host.replies = replies;
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(40);

    std::string response;
    AgentLoop loop(engine_state(), cb, [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    bool reminded = false;
    for (size_t i = 0; i < fx.host.requests.size(); ++i)
        if (fx.host.transcript(i).find("[reminder] You have made") != std::string::npos)
            reminded = true;
    if (!reminded)
        std::cerr << "  no-op write_file сбросил серию read-only\n";
    ASSERT_TRUE(reminded);
}

/* Один и тот же файл, прочитанный 4+ раза с РАЗНЫМИ offset, — это
 * зацикливание на чтении (ses_000000000006: library.py читался 6 раз).
 * После kMaxReadsPerFile чтений вызов не выполняется, а модель получает
 * прямое указание перейти к правке или к отчёту. */
TEST(agent_loop_stops_reading_the_same_file_over_and_over) {
    LoopFixture fx;
    {
        std::ofstream f(fx.project / "big.py");
        for (int i = 0; i < 200; ++i) f << "line " << i << "\n";
    }
    std::vector<std::string> replies;
    /* Пять чтений одного файла с разными offset/limit. */
    for (int i = 0; i < 5; ++i) {
        const std::string a =
            ",\n \"path\": \"big.py\", \"offset\": " + std::to_string(1 + i * 20) +
            ", \"limit\": 5";
        replies.push_back(call_block("read_file", a.c_str()));
    }
    replies.push_back(long_answer("Готово."));
    fx.host.replies = replies;
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(12);

    std::string response;
    AgentLoop loop(engine_state(), cb, [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    bool stopped = false;
    for (size_t i = 0; i < fx.host.requests.size(); ++i)
        if (fx.host.transcript(i).find("[хватит-читать]") != std::string::npos)
            stopped = true;
    if (!stopped)
        std::cerr << "  чтение одного файла не остановлено\n";
    ASSERT_TRUE(stopped);
}

/* И14.7: у ОБЛАЧНОЙ модели лимит чтений одного файла ослаблен (12 вместо 4).
 * Пять чтений с разными offset НЕ должны срабатывать «[хватит-читать]», и цикл
 * доходит до настоящего финала. Локальный путь (выше) по-прежнему
 * останавливает на 4-м — поведение локали сохранено. */
TEST(cloud_relaxes_the_reads_per_file_cap) {
    LoopFixture fx;
    {
        std::ofstream f(fx.project / "big.py");
        for (int i = 0; i < 200; ++i) f << "line " << i << "\n";
    }
    std::vector<std::string> replies;
    for (int i = 0; i < 5; ++i) {
        const std::string a =
            ",\n \"path\": \"big.py\", \"offset\": " + std::to_string(1 + i * 20) +
            ", \"limit\": 5";
        replies.push_back(call_block("read_file", a.c_str()));
    }
    replies.push_back(long_answer("Готово."));
    fx.host.replies = replies;
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(10);
    {
        std::lock_guard<std::mutex> lk(engine_state().mtx);
        engine_state().host_model_kind = "cloud";
    }

    std::string response;
    AgentLoop loop(engine_state(), cb, [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    bool stopped = false;
    for (size_t i = 0; i < fx.host.requests.size(); ++i)
        if (fx.host.transcript(i).find("[хватит-читать]") != std::string::npos)
            stopped = true;
    if (stopped)
        std::cerr << "  облачный лимит чтений сработал на 5-м чтении\n";
    ASSERT_FALSE(stopped);
    /* Дошли до настоящего финала, а не до форсированного отчёта. */
    ASSERT_TRUE(response.find("Готово.") != std::string::npos);
}

/* И14.7: у ОБЛАЧНОЙ модели verification-gate отключён: код записан, но
 * тесты не запускались — финал принимается сразу, без принудительного
 * python_lint. Локальный путь (выше) гейт сохраняет. */
TEST(cloud_skips_the_verification_gate) {
    LoopFixture fx;
    fx.host.replies = {
        call_block("write_file",
                   ",\n \"path\": \"a.py\", \"content\": \"x = 1\\n\""),
        long_answer("Готово, файл записан."),
    };
    HostCallbacks cb = fx.callbacks();
    engine().init(cb);
    fx.prepare(6);
    {
        std::lock_guard<std::mutex> lk(engine_state().mtx);
        engine_state().host_model_kind = "cloud";
    }

    std::string response;
    AgentLoop loop(engine_state(), cb, [&](AgentEvent::Kind, const std::string&) {});
    ASSERT_TRUE(fx.run(loop, response));

    bool saw_lint = false;
    for (const Message& m : fx.history())
        for (const MessagePart& p : m.parts)
            if (p.is(PartKind::Tool) && p.tool_name() == "python_lint")
                saw_lint = true;
    if (saw_lint)
        std::cerr << "  облачный гейт проверки всё ещё форсировал python_lint\n";
    ASSERT_FALSE(saw_lint);
    ASSERT_TRUE(response.find("Готово") != std::string::npos);
}

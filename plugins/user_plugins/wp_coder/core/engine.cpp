// engine.cpp — AI-кодер с разбиением run_task на компоненты (Фаза D1)

#include "agent_components.h"
#include "agent_registry.h"
#include "command_policy.h"
#include "harness_profile.h"
#include "todo_panel.h"
#include "prompts.h"
#include "prompt_composer.h"
#include "shell.h"
#include "engine.h"
#include "subagent.h"
#include "session_store.h"
#include "file_lock.h"
#include "project.h"
#include "security.h"
#include "limits.h"
#include "json_utils.h"
#include "snapshot.h"

#include <sstream>
#include <vector>
#include <cstring>
#include <cctype>
#include <ctime>
#include <algorithm>
#include <chrono>
#include <iostream>
#include <fstream>
#include <iterator>
#include <filesystem>
#include <limits>

#include "json.h"

namespace coder {

/* Бюджет символов на историю сессии — единый источник: core/limits.h (4.5). */
using limits::kSessionBudget;

namespace fs = std::filesystem;

/* «Это просьба продолжить, а не новая задача».
 *
 * Нужна, чтобы отличить «продолжай» после сорвавшегося хода от новой
 * задачи. Разница видна пользователю: новая задача по построению сбрасывает
 * план и todos (И4.6), и модель, вернувшись к первому шагу, заново
 * осматривает проект — снаружи это выглядит как «агент буксует и каждый
 * раз начинает сначала». После сбоя/«стоп» та же реплика должна ПРОДОЛЖАТЬ:
 * история и результаты инструментов уже в сессии, а план ещё актуален.
 *
 * Сравнение точное и по короткому списку: «Продолжай, но только шапку» —
 * это уже новая постановка, и сбрасывать план там правильно. */
bool is_continuation_prompt(const std::string& prompt) {
    size_t b = 0, e = prompt.size();
    while (b < e && std::isspace(static_cast<unsigned char>(prompt[b]))) ++b;
    while (e > b && (std::isspace(static_cast<unsigned char>(prompt[e - 1])) ||
                     prompt[e - 1] == '.' || prompt[e - 1] == '!' ||
                     prompt[e - 1] == '…')) {
        --e;
    }
    std::string word = prompt.substr(b, e - b);
    for (char& c : word) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u >= 'A' && u <= 'Z') c = static_cast<char>(u + 32);
    }
    /* Кириллица: «Продолжай» приходит с заглавной, а сравниваем с нижним. */
    static const char* const kUpper[] = {"Продолжай", "Продолжи", "Продолжить", "Дальше"};
    static const char* const kLower[] = {"продолжай", "продолжи", "продолжить", "дальше"};
    for (size_t i = 0; i < sizeof(kUpper) / sizeof(*kUpper); ++i) {
        if (word == kUpper[i] || word == kLower[i]) return true;
    }
    return word == "continue" || word == "go on" || word == "keep going" ||
           word == "resume";
}


/* И9.4: env-блок системного промпта (порт opencode session/system.ts:74).
 *
 * Модели полезно знать, где она работает: без этого объяснение «пути
 * относительны» остаётся фразой, а с ним — фактом, который можно
 * проверить. Собирается из того, что плагин действительно знает, и НЕ
 * больше: поле, которого нет, было бы выдумкой.
 *
 * Чего здесь нет и почему:
 *   - МОДЕЛЬ и PROVIDER. Через ABI хост не сообщает ни то, ни другое
 *     (в LlamaHostApi нет ни одного запроса модели), а выдуманная настройка
 *     wp_coder.model стала бы ВТОРЫМ источником истины: человек указал бы
 *     там одно, хот с другим, и env-блок врал бы модели. Поля появятся
 *     вместе с И9.7, который читает профиль harness.
 *   - ЧАСОВОЙ ПОЯС: в хосте его взять неоткуда, а молча ставить системную
 *     зону значило бы печатать время не там, где его читает человек.
 *
 * Дата НЕ инвалидирует кэш промпта: полночь посреди сессии не повод
 * пересобирать промпт ради одной строки, а разница в один день для модели
 * ничего не меняет. */
static std::string build_env_block(const std::string& project_dir) {
    std::string out = "\n\n## ОКРУЖЕНИЕ\n\n";
    if (!project_dir.empty()) {
        /* Working directory и Workspace root folder — одно и то же
         * значение: отдельного «рабочего каталога» у плагина нет, его
         * роль играет wp_coder.project_dir (он же корень worktree и он же
         * cwd). Обе строки оставлены по плану (9.4), и их совпадение —
         * признак того, что второго каталога не появилось. */
        out += "Working directory: " + project_dir + "\n";
        out += "Workspace root folder: " + project_dir + "\n";
        /* .git — каталог у обычного клона и ФАЙЛ у worktree и submodule.
         * Различать обязательно: проверка «каталог существует» сказала бы
         * «нет» в worktree, а это самый вероятный случай у человека,
         * который работает над фича-веткой. */
        std::error_code ec;
        const fs::path git = fs::path(project_dir) / ".git";
        const bool is_repo = fs::exists(git, ec);
        out += std::string("Is directory a git repo: ") +
               (is_repo ? "да" : "нет") + "\n";
    } else {
        out += "Working directory: не задан (wp_coder.project_dir пуст)\n";
        out += "Is directory a git repo: неизвестно\n";
    }
#if defined(__linux__)
    out += "Platform: linux\n";
#elif defined(__APPLE__)
    out += "Platform: macos\n";
#elif defined(_WIN32)
    out += "Platform: windows\n";
#else
    out += "Platform: неизвестно\n";
#endif
    {
        /* Дата — локальная, в формате ISO: модель не должна угадывать
         * формат, а человек читает её в том же календаре, что и модель. */
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        if (localtime_r(&now, &local) != nullptr) {
            char buf[16];
            if (std::strftime(buf, sizeof(buf), "%Y-%m-%d", &local) > 0) {
                out += std::string("Date: ") + buf + "\n";
            }
        }
    }
    return out;
}

/*
 * Engine — глобальный singleton
 * ====================================================================== */

Engine& Engine::instance() {
    static Engine eng;
    return eng;
}

void Engine::init(HostCallbacks callbacks) {
    cb_ = std::move(callbacks);
    /* Мост системы разрешений в состояние и лог: без него PermissionEngine
     * умеет решать, но не умеет спросить (И2.5). */
    permissions_.bind(&state_, [this](const std::string& text) {
        push_event(AgentEvent::Tool, text);
    });
    /* Пароль sudo — тот же мост в состояние и лог, но отдельный объект:
     * у него свой секрет и свой поток ожидания (И13.10). */
    sudo_auth_.bind(&state_, [this](const std::string& text) {
        push_event(AgentEvent::Tool, text);
    });
    /* Развилка решений (И16) — тот же мост в состояние и лог, что у
     * разрешений: вопрос тоже «мир ждёт человека». */
    questions_.bind(&state_, [this](const std::string& text) {
        push_event(AgentEvent::Tool, text);
    });
    questions_.cancel_all();
    questions_.clear_cancel();
    /* Инициализация — новая жизнь движка: старый ожидающий запрос и
     * отмена прошлой сессии не должны ни висеть в окне, ни мгновенно
     * отклонять первый же вопрос пароля. */
    sudo_auth_.cancel_all();
    sudo_auth_.clear_cancel();
    /* И12.2: вывод о нативном вызове НЕ переживает переинициализацию.
     *
     * Он про ПРОВАЙДЕРА, а не про плагин: переинициализация означает, что
     * хост переставил колбэки, то есть речь может идти о другом сервере, у
     * которого отказ от tools держится в сильнейшем месте — в самом хосте.
     * Унаследованный Rejected отключил бы нативный вызов у провайдера,
     * который им умеет, и промпт остался бы текстовым до перезапуска
     * приложения.
     *
     * Сброс — под ЛОКОМ и ДО load_settings(): настройки читают провайдера,
     * и вывод должен быть свежим к моменту, когда их применят. */
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        state_.native_tools = NativeToolSupport::Unknown;
    }
    invalidate_prompt_cache();
    load_settings();
    /* Уборка каталога копий по общему размеру вынесена из запуска:
     * синхронный обход каталога на старте давал «подмораживание» UI.
     * Вызов prune_store остаётся доступным и выполняется лениво. */
}

void Engine::start() {
    state_.worker = std::thread(&Engine::worker_main, this);
}

void Engine::stop() {
    size_t dropped = 0;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        state_.shutting_down = true;
        /* И8.14: поставленные в фон задачи снимаются вместе с движком.
         * Молча сбросить очередь нельзя: человек видел, что задачи
         * запущены, и ждал их итогов, — а они исчезли бы без единого
         * слова. Работы ещё не было (дочерняя сессия пишется в конце хода
         * ребёнка), то есть терять нечего, и событие говорит именно это. */
        dropped = state_.background_tasks.size();
        state_.background_tasks.clear();
        state_.permission_cv.notify_all();
        state_.cv.notify_all();
    }
    if (dropped > 0) {
        push_event(AgentEvent::Status,
                   "Движок остановлен: снято фоновых задач — " +
                       std::to_string(dropped) +
                       ". Они ещё не начинали выполняться, работа по ним не"
                       " потеряна.");
    }
    /* Вне лока: cancel_all() берёт свой mtx_, а брать его поверх
     * state_.mtx здесь нельзя — PermissionEngine ходит в state_.mtx
     * короткими захватами, и обратный порядок означал бы дедлок. */
    permissions_.cancel_all();
    /* Ожидание пароля — тоже ожидание человека: «стоп» обязан разбудить
     * его, иначе поток агента остался бы спать на condvar до ответа. */
    sudo_auth_.cancel_all();
    /* Вопрос с вариантами (И16) — то же ожидание человека. */
    questions_.cancel_all();
    if (state_.worker.joinable()) state_.worker.join();
    /* Resume (5.2): сохраняем последний диалог перед выключением. */
    save_session();
}

void Engine::submit(const std::string& prompt) {
    /* Перегрузка без картинок — ТОНКАЯ обёртка, а не второй набор правил:
     * вся логика живёт в версии с images (см. ниже). Иначе «отправить
     * задачу» и «отправить задачу с картинкой» разошлись бы по поведению, и
     * расхождение было бы видно только на живом агенте. */
    submit(prompt, std::vector<ImagePart>());
}

/* Реализация ОДНА, и она здесь, а не в перегрузке: тело делает примерно
 * шестьдесят строк (снимок отмены, лок, ветки continue/new, очередь), и
 * две копии разъехались бы на первой же правке — ровно тот класс дефекта,
 * на котором стоит половина разбора в AGENT_PARITY_PLAN (D12). */
void Engine::submit(const std::string& prompt, std::vector<ImagePart> images) {
    /* Модель могла смениться в хосте после прошлого хода. Перечитываем её
     * ДО постановки задачи: панель окна, компакшн и бюджеты обязаны видеть
     * окно той модели, которая ответит на ЭТОТ запрос, а не той, что была
     * выбрана при запуске плагина. */
    refresh_model_info();
    /* Новая задача — снимаем отмену разрешений от прошлой. Иначе после
     * «стоп» движок задавал бы мгновенные отказы на любой вопрос до
     * конца сессии. Вне лока: cancel_all/clear_cancel берут свой mtx_,
     * и брать его поверх state_.mtx нельзя (порядок блокировок). */
    permissions_.clear_cancel();
    sudo_auth_.clear_cancel();
    questions_.clear_cancel();
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        bool resume = state_.preserve_session;
        state_.preserve_session = false;
        if (resume) {
            /* Возобновление после паузы на разрешение: не модифицируем сессию. */
        } else {
            /* Новая задача или продолжение текущей — по состоянию движка, а
             * не по одному лишь «Продолжать сессию»: пока задача идёт (или
             * ждёт разрешения), реплика человека — продолжение, и план
             * остаётся. Если предыдущая задача завершилась/упала, это новая
             * задача, и план прошлой в промпте только сбивал бы (И4.6).
             *
             * Именно здесь была причина «агент решает предыдущее задание»:
             * при continue_conversation план не сбрасывался, планировщик
             * видел старый [ПЛАН] в истории и не составлял новый, а в
             * системный промпт уходили чужие пункты. */
            const bool active =
                state_.state == AgentState::Planning ||
                state_.state == AgentState::Executing ||
                state_.state == AgentState::WaitingPermission;
            /* Сорвавшийся ход и следующее за ним «продолжай» — это
             * продолжение той же задачи, а не новая. Иначе сбрасывались
             * план и todos, и модель возвращалась к осмотру проекта; именно
             * так выглядела сессия ses_000000000549 после сбоев связи. */
            const bool resuming_after_failure =
                !active && state_.outcome != TaskOutcome::Completed &&
                state_.outcome != TaskOutcome::None &&
                is_continuation_prompt(prompt);
            const bool new_task = !state_.continue_conversation ||
                                  state_.session.empty() ||
                                  (!active && !resuming_after_failure);
            if (state_.continue_conversation && !state_.session.empty()) {
                /* Контекст сессии сохраняется: новое сообщение добавляется к
                 * существующей истории, а не затирает её. Очистка — только по
                 * явному запросу (clear_session / новая сессия при выключенном
                 * continue_conversation), иначе агент «забывает» предыдущие шаги
                 * и результаты инструментов. */
                state_.session.push_back(Message::user(prompt, std::move(images)));
                std::cerr << "[wp_coder] submit: continue session, msgs="
                          << state_.session.size() << std::endl;
            } else {
                /* Новая задача: очищаем сессию и начинаем заново. */
                state_.session.clear();
                state_.session.push_back(Message::user(prompt, std::move(images)));
                std::cerr << "[wp_coder] submit: new session" << std::endl;
            }
            if (new_task) {
                /* И4.6: план прошлой задачи в промпте новой только сбивает —
                 * модель сверялась бы с чужими пунктами. */
                state_.todos.clear();
                /* [ПЛАН] — обычное сообщение ассистента в истории, и по нему
                 * планировщик решает, что план уже есть. Убираем только планы
                 * прошлой задачи: диалог и результаты инструментов остаются,
                 * иначе агент «забывает» предыдущие шаги. */
                state_.session.erase(
                    std::remove_if(state_.session.begin(), state_.session.end(),
                                   [](const Message& m) {
                                       return message_is_plan(m);
                                   }),
                    state_.session.end());
                /* Кэш структуры проекта относится к задаче, а не к сессии. */
                state_.repo_map_cache_root.clear();
                state_.repo_map_cache_result.clear();
            }
            /* Промпт мог измениться (план), кэш пора пересобрать. */
            state_.prompt_dirty = true;
        }
        state_.last_agent_task = prompt;
        state_.response_ready = false;
        state_.last_response.clear();
        state_.abort_requested.store(false);
        /* И6.7: СВОЙ токен на ход. Переиспользовать общий нельзя: второе
         * нажатие «стоп» отменило бы следующую задачу, и отмену нельзя
         * было бы снять вообще. */
        state_.turn_abort = std::make_shared<AbortToken>();
        /* И8.14: запрос человека обнуляет цепочку автоматических ходов по
         * фоновым результатам. Ответ пользователя всегда разрешает
         * продолжить, и без этого сброса модель, однажды поставившая фоновую
         * задачу на каждом ходу, уже не смогла бы вернуться к обычной работе
         * без вмешательства. */
        state_.background_turns = 0;
        state_.inbox.push(prompt);
        state_.cv.notify_all();
        std::cerr << "[wp_coder] submit: inbox_size=" << state_.inbox.size()
                  << " state=" << agent_state_name(state_.state) << std::endl;
    }
}

void Engine::request_abort() {
    /* ПОРЯДОК ЗДЕСЬ — ЧАСТЬ КАСКАДА, а не оформление (И8.12).
     *
     * Сначала флаг и токен, ПОТОМ освобождение вопросов. Обратный порядок
     * был гонкой, и нашлась она проверкой: освобождённый вопрос отдавал
     * воркеру «пользователь не разрешил», воркер проверял флаг — а он ещё
     * не был выставлен, — и агент продолжал работу после «стоп».
     *
     * Снаружи лока `cancel_all()` — см. комментарий в stop(): PermissionEngine
     * держит свой mtx_ и не берёт state_.mtx, а наоборот брать нельзя
     * (правило 2). */
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        state_.abort_requested.store(true);
        /* Токен отменяется здесь, а не читается инструментами по флагу:
         * отмена должна БУДИТЬ ожидание, а poll каждые 100 мс в цикле
         * команды — это отмена, которой нельзя дождаться. */
        if (state_.turn_abort) state_.turn_abort->abort();
        /* Не переводим FSM здесь: wait()-предикаты включают abort_requested,
         * поток разбудится и AgentLoop/cleanup сам переведёт в Aborted. */
        state_.permission_cv.notify_all();
    }
    /* Именно этот вызов вытаскивает worker из ожидания разрешения: иначе
     * «стоп» работал бы не на том шаге, где агент висит на вопросе
     * пользователю. */
    permissions_.cancel_all();
    sudo_auth_.cancel_all();
    questions_.cancel_all();
}

snapshot::DiffReport Engine::level_diff(size_t index) {
    /* Копия стека под локом, подсчёт вне. Стек меняет только рабочий
     * поток агента, а читает его ещё и окно, поэтому копия нужна:
     * держать `state_.mtx` на git нельзя (правило 3 SESSION_START). */
    snapshot::UndoStack stack;
    std::string project_dir;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        stack = state_.undo_stack;
        project_dir = state_.project_dir;
    }
    const std::string store = snapshot::store_dir(cb_.path_data_dir ? cb_.path_data_dir()
                                                                   : std::string());
    return stack.diff_step(index, project_dir, store);
}

void Engine::clear_session() {
    /* И10.4: уровни сессии обнуляются вместе с ней. «Очистить сессию» —
     * это кнопка «начать с чистого листа», и держать после неё уровни,
     * к которым можно откатиться, значило бы оставить одну из тех вещей,
     * которые человек только что попросил забыть. */
    const std::string dir = cb_.path_data_dir ? cb_.path_data_dir() : "";
    std::vector<snapshot::Snapshot> trash;
    std::string path;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        state_.session.clear();
        state_.recent_calls.clear();
        state_.last_agent_task.clear();
        state_.todos.clear();       /* И4.6: план относится к задаче */
        state_.prompt_dirty = true;
        state_.undo_stack.clear();
        trash = state_.undo_stack.take_trash();
        /* Файл на диске удаляем ТОЛЬКО когда у сессии был СВОЙ id. Пустой
         * id означает, что в памяти ничего не было (например, старт
         * плагина до выбора сессии), а «самый свежий файл» — это правило
         * resume, а не наш файл. Без этой проверки «Новая сессия» при
         * старте молча удаляла бы последнюю сохранённую сессию (И16). */
        if (!dir.empty() && !state_.session_id.empty()) {
            path = SessionArchive::file_path(dir, state_.session_id);
        }
        state_.session_id.clear();
    }  /* mtx отпущен — push_event безопасен */
    /* Копии снимков удаляются ВНЕ лока (правило 3: под state_.mtx не
     * удаляют каталоги — UI ждёт тот же мьютекс). Здесь это делает
     * UI-поток, и это единичная операция по кнопке; в цикле агента то же
     * делает take_step_snapshot на рабочем потоке. */
    snapshot::discard_copies(trash);
    /* Удаляем и сохранённую на диске сессию (resume, 5.2). Идентификатор
     * сбрасываем: следующая запись должна создать НОВЫЙ файл, а не
     * переписать старый (иначе след прежней сессии остался бы на диске
     * и «текущим» считался бы он). */
    if (!path.empty()) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    push_event(AgentEvent::Status, "Сессия очищена — следующий запрос начнётся заново.");
}

void Engine::start_new_session() {
    /* Сначала сохраняем текущую: «новая сессия» не должна терять диалог. */
    save_session();

    std::vector<snapshot::Snapshot> trash;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        state_.session.clear();
        state_.recent_calls.clear();
        state_.last_agent_task.clear();
        state_.todos.clear();
        state_.prompt_dirty = true;
        state_.undo_stack.clear();
        trash = state_.undo_stack.take_trash();
        /* id сбрасываем, чтобы следующая запись создала НОВЫЙ файл, а не
         * переписала сохранённый выше. Сам файл остаётся на диске. */
        state_.session_id.clear();
    }
    snapshot::discard_copies(trash);
    push_event(AgentEvent::Status,
               "Начата новая сессия — прежняя сохранена.");
}

/* Resume сессии (И5.6). Файл определяется идентификатором сессии, а пока
 * он не задан — самым свежим файлом в каталоге (SessionArchive::current_file).
 * Иначе после перезапуска агент не нашёл бы свою же историю. */
std::string Engine::session_file_path() const {
    if (!cb_.path_data_dir) return "";
    const std::string dir = cb_.path_data_dir();
    if (dir.empty()) return "";
    std::string id;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        id = state_.session_id;
    }
    if (!id.empty()) {
        const std::string p = SessionArchive::file_path(dir, id);
        if (!p.empty()) return p;
    }
    return SessionArchive::current_file(dir);
}

void Engine::save_session() {
    const std::string dir = cb_.path_data_dir ? cb_.path_data_dir() : "";
    if (dir.empty()) return;

    std::vector<Message> snap;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        snap = state_.session;
    }
    if (snap.empty()) return;

    /* Идентификатор сессии выдаётся при первом обращении и дальше тот же:
     * новый id означал бы новый файл, то есть потерю resume. Место, где
     * он выдаётся, — ensure_session_id (И8.9), потому что идентификатор
     * нужен и дочерним сессиям субагентов, а не только записи файла. */
    const std::string session_id = ensure_session_id();

    /* И5.7: моста больше нет. Сессия ИСТОРИЯ структуры, и в файл уходит
     * та же структура — с теми же идентификаторами, частями, parent_id и
     * состоянием вызовов. До И5.7 здесь был копирующий мост
     * ChatMsg → Message, который терял всё, чего в строке не было, и
     * выдавал новые идентификаторы при каждом сохранении: два сообщения
     * с одним parent_id в файле выглядели бы валидно и разъехались бы. */
    SessionFile file;
    file.session_id = session_id;
    file.messages = std::move(snap);

    const std::string path = SessionArchive::file_path(dir, session_id);
    std::string error;
    if (!SessionArchive::save(path, file, &error)) {
        std::cerr << "[wp_coder] session: не удалось сохранить сессию: "
                  << error << std::endl;
    }
}

std::string Engine::ensure_session_id() {
    std::lock_guard<std::mutex> lk(state_.mtx);
    if (state_.session_id.empty()) state_.session_id = ids().next_session();
    return state_.session_id;
}

void Engine::load_session() {
    const std::string dir = cb_.path_data_dir ? cb_.path_data_dir() : "";
    if (dir.empty()) return;
    const std::string path = session_file_path();
    if (path.empty()) return;

    SessionFile file;
    std::string error;
    std::vector<std::string> warnings;
    if (!SessionArchive::load(path, file, &error, &warnings)) {
        /* Отказ читается как «сессии нет», но повреждённый файл убираем:
         * иначе следующая запись затрёт его, а пользователь так и не
         * увидит, что история пропала (D19). */
        std::cerr << "[wp_coder] session: " << error << std::endl;
        SessionArchive::remove(path);
        return;
    }
    for (const std::string& w : warnings) {
        std::cerr << "[wp_coder] session: " << w << std::endl;
    }

    /* И5.7: сообщения возвращаются в сессию как есть — с частями,
     * parent_id и состоянием вызовов. Разбирать их в строки (to_model_
     * messages) больше не нужно: результат вызова инструмента,
     * пришедший из resume, обязан остаться результатом, иначе следующий
     * шаг агента не поймёт, что уже сделано. */
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        if (!state_.session.empty()) return;      /* не затираем текущую */
        state_.session = file.messages;
        state_.session_id = file.session_id;
    }
    /* Реплей в чат хоста здесь НЕ делаем: при старте приложения прошлый
     * диалог не должен появляться в чате (история остаётся в движке и
     * доступна через окно «Сессия» → «Загрузить»). Реплей вызывается
     * только в load_session_from() — по явному выбору пользователя. */
}

std::vector<std::string> Engine::recent_session_ids(size_t limit) {
    const std::string dir = cb_.path_data_dir ? cb_.path_data_dir() : "";
    std::vector<std::string> ids;
    if (dir.empty()) return ids;
    for (const std::string& path : SessionArchive::recent_files(dir, limit)) {
        ids.push_back(fs::path(path).stem().string());
    }
    return ids;
}

std::vector<SessionInfo> Engine::recent_sessions(size_t limit) {
    const std::string dir = cb_.path_data_dir ? cb_.path_data_dir() : "";
    std::vector<SessionInfo> out;
    if (dir.empty()) return out;
    for (const std::string& path : SessionArchive::recent_files(dir, limit)) {
        SessionInfo info;
        info.path = path;
        info.id = fs::path(path).stem().string();

        /* Подпись — первая реплика ЧЕЛОВЕКА (не модели и не инструмента):
         * именно она отвечает на вопрос «о чём была та сессия». */
        SessionFile file;
        std::string err;
        std::vector<std::string> warnings;
        if (SessionArchive::load(path, file, &err, &warnings)) {
            for (const Message& m : file.messages) {
                if (m.role != "user") continue;
                for (const MessagePart& p : m.parts) {
                    if (p.kind() == PartKind::Text && !p.text().empty()) {
                        info.label = p.text();
                        break;
                    }
                }
                if (!info.label.empty()) break;
            }
        }
        /* Обрезка по границе UTF-8: список узкий, а резать по байту —
         * значит оставить в подписи пол-символа (та же беда, что у
         * sanitize_utf8, только на выходе). sanitize после обрезки убирает
         * хвост, если 80-й байт пришёлся на середину символа. */
        if (info.label.size() > 80) {
            info.label.resize(80);
            info.label = text::sanitize_utf8(info.label);
            info.label += "…";
        }
        out.push_back(std::move(info));
    }
    return out;
}

bool Engine::load_session_from(const std::string& session_id,
                               std::string* error) {
    const std::string dir = cb_.path_data_dir ? cb_.path_data_dir() : "";
    if (dir.empty()) {
        if (error) *error = "каталог данных не задан";
        return false;
    }
    /* Строгая проверка: id приходит из UI, а file_path склеивает из строки
     * путь — «../../etc/passwd» без проверки стал бы именем файла. */
    if (!SessionArchive::is_session_id(session_id)) {
        if (error) *error = "неверный идентификатор сессии: " + session_id;
        return false;
    }
    /* Текущую сессию сохраняем ПЕРВОЙ: выбор прошлой не должен молча
     * стереть несохранённый диалог (решение «сохранить и загрузить»). */
    save_session();

    const std::string path = SessionArchive::file_path(dir, session_id);
    SessionFile file;
    std::string err;
    std::vector<std::string> warnings;
    if (!SessionArchive::load(path, file, &err, &warnings)) {
        if (error) *error = err;
        return false;
    }
    for (const std::string& w : warnings) {
        std::cerr << "[wp_coder] session: " << w << std::endl;
    }

    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        state_.session = file.messages;
        /* id из файла — источник истины; пустой (старый файл) → берём тот,
         * по которому загрузили, чтобы следующие записи продолжили ЕГО. */
        state_.session_id =
            file.session_id.empty() ? session_id : file.session_id;
        /* Состояние задачи относится к ПРОШЛОЙ сессии, а не к текущей:
         * план и последние вызовы прошлой сессии в новой истории только
         * сбивали бы. */
        state_.recent_calls.clear();
        state_.last_agent_task.clear();
        state_.todos.clear();
        state_.prompt_dirty = true;
    }
    push_event(AgentEvent::Status,
               "Загружена прошлая сессия " + session_id + ".");
    /* Реплей в чат хоста: выбор прошлой сессии должен показать её диалог,
     * а не только загрузить историю в движок (И16). */
    replay_session_to_chat(file.messages);
    return true;
}

void Engine::replay_session_to_chat(const std::vector<Message>& messages) {
    if (!cb_.chat_add_message) return;   /* старый хост — реплея нет */
    for (const Message& m : messages) {
        std::string text;
        for (const MessagePart& p : m.parts) {
            if (p.kind() == PartKind::Text) text += p.text();
        }
        if (text.empty()) continue;      /* реплика только из вызова — пропуск */
        if (m.role == "assistant")
            cb_.chat_add_message("assistant", text);
        else if (m.role == "user")
            cb_.chat_add_message("user", text);
    }
}

std::string Engine::wait_response(int timeout_ms) {
    std::unique_lock<std::mutex> lk(state_.mtx);
    if (timeout_ms > 0) {
        state_.response_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [this] {
            return state_.response_ready || state_.shutting_down;
        });
    } else {
        state_.response_cv.wait(lk, [this] {
            return state_.response_ready || state_.shutting_down;
        });
    }
    if (state_.response_ready) {
        state_.response_ready = false;
        return std::move(state_.last_response);
    }
    request_abort();
    return "[ошибка] таймаут ожидания ответа агента";
}

/* ======================================================================
 * Сборка системного промпта
 * ====================================================================== */

ScopedAgentScope::ScopedAgentScope(Engine& engine, RunScope next)
    : engine_(engine) {
    {
        std::lock_guard<std::mutex> lk(engine_.state().mtx);
        previous_ = engine_.state().scope;
        engine_.state().scope = std::move(next);
    }
    /* Кэш сбрасывается ЗДЕСЬ, а не в compose: собранный промпт уже
     * виден в нём, и пока область меняется, кэш принадлежит прежнему
     * агенту. */
    engine_.invalidate_prompt_cache();
}

ScopedAgentScope::~ScopedAgentScope() {
    {
        std::lock_guard<std::mutex> lk(engine_.state().mtx);
        engine_.state().scope = std::move(previous_);
    }
    engine_.invalidate_prompt_cache();
}

RunScope Engine::scope_snapshot() const {
    std::lock_guard<std::mutex> lk(state_.mtx);
    return state_.scope;
}

void Engine::ensure_instructions() const {
    /* Настройка берётся ИЗ СОСТОЯНИЯ, а не через cb_.settings_get здесь.
     *
     * Так требует сам файл: настройки читает Engine::load_settings
     * (core/project.h, «Про настройки: ЗДЕСЬ их нет»), и ленивая загрузка
     * не должна стать вторым местом, которое ходит к хосту. Практическое
     * следствие оказалось важнее формального: settings_get — это колбэк,
     * который хост ставит на время init, и тест, вызвавший init с локальной
     * таблицей настроек, оставляет в синглтоне висящий на неё указатель.
     * Пока единственным читателем был load_settings (то есть вызов шёл
     * внутри init, пока таблица жива), это было незаметно; первый же
     * вызов settings_get из сборки промпта — это уже произвольный момент
     * времени, и проверка падала с Segmentation fault вместо строки FAIL. */
    std::string project;
    std::string config_text;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        if (state_.instructions_loaded) return;
        project = state_.project_dir;
        config_text = state_.instructions_config;
    }

    std::lock_guard<std::mutex> lk(instructions_mtx_);
    /* Пока ждали лок, инструкции могли прочитать и перечитать
     * (reload_instructions сбрасывает флаг) — тогда наш результат был бы
     * устаревшим, и он молча заменил бы свежий. */
    {
        std::lock_guard<std::mutex> slk(state_.mtx);
        if (state_.instructions_loaded) return;
    }

    std::vector<Instruction> loaded = instruction::load(project, config_text);

    {
        std::lock_guard<std::mutex> slk(state_.mtx);
        state_.instructions = std::move(loaded);
        state_.instructions_loaded = true;
    }
    /* Список изменился — кэш промпта, если он был, больше не верен.
     * Флаг снимается здесь, а не в invalidate_prompt_cache(): этот зовётся
     * на каждом todowrite и к загрузке инструкций отношения не имеет. */
    invalidate_prompt_cache();
}

void Engine::reload_instructions() const {
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        state_.instructions.clear();
        state_.instructions_loaded = false;
    }
    invalidate_prompt_cache();
}

void Engine::attach_instructions(std::vector<Instruction> more) const {
    if (more.empty()) return;
    size_t added = 0;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        added = instruction::append_new(state_.instructions, std::move(more));
    }
    /* Ничего нового — кэш трогать незачем. Иначе сборка промпта на каждом
     * чтении файла пересобирала бы промпт вхолостую. */
    if (added == 0) return;
    invalidate_prompt_cache();
}

/* И12.2: провайдер ОТКАЗАЛ из-за tools.
 *
 * Отказ — единственный вывод, который выключает нативный вызов. Отсутствие
 * вызова доказательством не является: модель может просто ответить текстом,
 * и тогда нативный вызов выключался бы на каждом таком ходу, то есть
 * плагин возвращался бы к текстовому протоколу вслед за любой нетривиальной
 * репликой человека. Именно поэтому вызов приходит отдельным ключом ответа,
 * а не вычисляется по факту отсутствия вызовов.
 *
 * rejected == false ничего не меняет: «не отказали» не равно «умеет», и
 * переключение туда было бы выводом из отсутствия события.
 *
 * Кэш промпта сбрасывается, потому что протокол вызова в промпте меняется:
 * без сброса модель ещё ход получила бы требование писать блок. */
void Engine::note_tools_rejected(bool rejected) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        const NativeToolSupport next = rejected ? NativeToolSupport::Rejected
                                                : NativeToolSupport::Unknown;
        if (state_.native_tools != next) {
            state_.native_tools = next;
            changed = true;
        }
    }
    /* Смена агента или модели сбрасывает вывод: у нового провайдера всё может
     * быть иначе, а унаследованный отказ выключил бы нативный вызов у того,
     * кто его умеет. */
    if (changed) invalidate_prompt_cache();
}

/* И12.2: модель вернула нативный вызов — протокол можно переключать.
 *
 * Единственное ДОКАЗАТЕЛЬСТВО, что нативный вызов работает: не «сервер
 * принял tools» (это он и так делает молча), а то, что модель им
 * воспользовалась. До этого момента промпт требует оба протокола сразу —
 * они не противоречат ничному, пока ни один не подтверждён.
 *
 * Из Rejected тоже выходим: человек мог переключить провайдера, и унаследованный
 * отказ держал бы текстовый протокол у модели, которая нативный вызов уже
 * показала, что умеет. */
void Engine::note_native_tool_seen() {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        if (state_.native_tools != NativeToolSupport::Confirmed) {
            state_.native_tools = NativeToolSupport::Confirmed;
            changed = true;
        }
    }
    if (changed) invalidate_prompt_cache();
}

/* И12.x: узнать реальное семейство из ответа провайдера.
 *
 * Зачем: у роутеров (kilo-auto/free) model_id запроса — это псевдоним,
 * который провайдер сам маршрутизирует к одной из нескольких моделей.
 * family_of(псевдонима) → Default, и модель не получает ни акцента
 * семейства, ни подмены инструментов. Ответ же несёт фактическую модель
 * (response.model), и по ней семейство определяется точно.
 *
 * Меняем host_model_id и host_model_family (имя семейства, как в
 * model_current) и сбрасываем кэш промпта — иначе следующий ход собер
 * промпт по старому семейству. */
void Engine::note_resolved_model(const std::string& resolved) {
    if (resolved.empty()) return;
    const std::string family =
        SystemPrompt::family_name(SystemPrompt::family_of(resolved));
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        if (state_.host_model_id != resolved ||
            state_.host_model_family != family) {
            state_.host_model_id = resolved;
            state_.host_model_family = family;
            changed = true;
        }
    }
    if (changed) {
        std::cout << "[wp_coder] resolved model: " << resolved
                  << " (family " << family << ")" << std::endl;
        invalidate_prompt_cache();
    }
}

NativeToolSupport Engine::native_tool_support() const {
    std::lock_guard<std::mutex> lk(state_.mtx);
    return state_.native_tools;
}

bool Engine::native_tools_blocked() const {
    std::lock_guard<std::mutex> lk(state_.mtx);
    if (state_.native_tools == NativeToolSupport::Confirmed) return false;
    if (state_.native_tools == NativeToolSupport::Rejected) return true;
    return state_.catalog_tools_unsupported;
}

std::vector<std::string> Engine::visible_tools() const {
    /* И8.7: у агента правила СВОИ (agent::Info уже сложил поверх них
     * правила сессии), у хода сессии — правила сессии. Та же функция
     * visible_tool_names на оба ответа. */
    std::shared_ptr<agent::Info> info;
    std::string active_module;
    std::string tool_profile;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        info = state_.scope.info;
        active_module = state_.active_module;
        tool_profile = state_.tool_profile;
    }
    std::vector<ToolDef> all = ToolsRegistry::instance().defs();
    /* Инструменты ЧУЖОГО модуля не показываются.
     *
     * Каталог из 55 инструментов занимал 18 КБ системного промпта: для
     * калькулятора на Python модель читала wp_cli, docker_build и
     * nginx_reload — 5 КБ описаний, к задаче не относящихся. Выбор
     * инструмента на каждом шаге — это тоже стоимость, и не только
     * токенная.
     *
     * Скрытие — не запрет: прямой вызов по имени работает, права
     * проверяются как раньше. Пустой active_module («generic»/не выбран)
     * оставляет поведение прежним — видны все, потому что непонятной
     * задаче может понадобиться любой домен. */
    if (!active_module.empty() && active_module != "generic") {
        std::vector<ToolDef> same_module;
        same_module.reserve(all.size());
        for (ToolDef& d : all) {
            if (d.module.empty() || d.module == active_module) {
                same_module.push_back(std::move(d));
            }
        }
        all.swap(same_module);
    }
    /* И12.4: подмена edit+write → apply_patch для семейства gpt-*.
     *
     * Именно здесь, а не в каталоге и не в LlmClient: это единственная
     * функция, результат которой читают ОБА ответа (каталог в промпте и
     * список tools нативного вызова), и собирать подмену в одном из них
     * означало бы, что модель читает один набор, а звать может другой —
     * ровно тот класс расхождения, ради которого этот список вообще
     * существует (И12.2). */
    const std::string model = info ? info->model() : std::string();
    /* И15.2: профиль видимости применяется ПЕРВЫМ, до подмены и до
 * правил агента. Смысл: "basic" сужает каталог, а всё остальное
 * (подмена gpt-*, правила) работает уже над сужённым набором. Порядок
 * важен: если бы профиль применялся последним, он мог бы вернуть
 * инструмент, убранный правилом, — то есть скрытие перестало бы быть
 * скрытием. */
    std::vector<std::string> visible;
    if (info) {
        visible = visible_tool_names(all, [&info](const std::string& key) {
            return info->denies_whole_key(key);
        });
    } else {
        visible = permissions_.visible_tools(all);
    }
    visible = apply_tool_profile(visible, tool_profile);
    if (SystemPrompt::prefers_patch_editing(model)) {
        return substitute_patch_editors(visible);
    }
    return visible;
}

std::string Engine::build_system_prompt() const {
    /* И9.3: порядок блоков — ПОРЯДОК ПЛАНА (session/llm/request.ts:58),
     * и он проверяется тестом, а не держится на память о том, в каком
     * порядке вызваны += :
     *
     *   базовый промпт → env-блок → AGENTS.md → инструкции модулей →
     *   каталог навыков → переопределение текущего запроса.
     *
     * Смысл порядка один: сначала ПРОТОКОЛ, потом СОДЕРЖИМОЕ, а самое
     * специфичное — в конце, где оно перекрывает общее. Поэтому инструкции
     * проекта идут после объяснения протокола (иначе «сначала осмотрись»
     * читалось бы как часть правил репозитория), а режим запроса — в самом
     * конце (он и есть переопределение).
     *
     * env-блока (И9.4) в этой сборке ещё нет: его содержимое — набор фактов
     * о текущем окружении, а заводить пустой заголовок ради порядка значило
     * бы добавить в промпт блок без содержимого.
     *
     * Два блока, которых в списке плана нет, стоят на своих местах и по
     * названной причине: каталог инструментов — между модулем и навыками
     * (он описывает ЧТО доступно, то есть мост между «как» и «о чём»), а
     * план задачи — после каталога, рядом с состоянием сессии.
     */
    /* И9.1: до проверки кэша — источник инструкций может ещё не быть
     * прочитан, и тогда промпт собрался бы без него и запомнился. */
    ensure_instructions();

    if (!state_.prompt_dirty && !state_.cached_system_prompt.empty())
        return state_.cached_system_prompt;

    /* И8.7: кто выполняет ход. Читается ОДИН раз и до всех блоков, у
     * которых своё представление о наборе инструментов и плане, иначе
     * половина промпта собралась бы по правилам сессии, а половина — по
     * правилам агента. */
    std::shared_ptr<agent::Info> info;
    NativeToolSupport native_tools = NativeToolSupport::Unknown;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        info = state_.scope.info;
        /* И12.2: тот же лок, что и область. Отдельный заход локом здесь
         * стоил бы лишнего захвата на каждой сборке промпта, а взятое
         * значение пережило бы лок — копия, не ссылка. */
        native_tools = state_.native_tools;
    }
    const agent::Info* agent_rules = info.get();

    /* project_dir — ПЕРВЫМ, чтобы модель точно увидела корень проекта.
     * Даже при длинном кастомном промпте эта информация не потеряется.
     *
     * И9.3: это ОСОЗНАННОЕ исключение из порядка плана, где корень проекта
     * жил бы в env-блоке сразу за базовым промптом (И9.4). Причина названа
     * в первой строке: назначение этого блока — выжить при длинном
     * пользовательском промпте, а блок после базового при длинном
     * пользовательском промпте окажется в самом конце. Дублировать его в
     * env-блоке не будем: у И9.4 это задача, и там решается, что из
     * «Workspace root folder» остаётся в плане, а что — уже сказано здесь. */
    /* Единый порядок слоёв: core/prompt_composer.h. Здесь только сборка
     * блоков; сортировку и разделители делает compose_prompt, поэтому
     * следующая правка не может поставить блок «не туда» незаметно. */
    std::vector<PromptBlock> blocks;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        if (!state_.project_dir.empty()) {
            blocks.push_back({PromptLayer::ProjectRoot,
                "## КОРНЕВОЙ КАТАЛОГ ПРОЕКТА\n"
                "Корень: " + state_.project_dir + "\n"
                "Все пути в инструментах — относительно этого каталога."});
        }
    }

    /* И12.1: базовый промпт выбирается по семейству модели.
     *
     * Имя модели берётся у ТЕКУЩЕГО агента (Info::model, поле `model:`
     * во frontmatter) — единственное место в плагине, где имя названо
     * по-настоящему. Хост через ABI его не отдаёт: в LlamaHostApi нет ни
     * одного запроса модели, поэтому выдуманная настройка wp_coder.model
     * стала бы вторым источником истины (отклонение 97). У профиля
     * harness model_hint — не имя модели, а «local»/«cloud» (шапка
     * harness_profile.h), и для выбора семейства он не годится.
     *
     * Отсюда два следствия, и оба — ожидаемое поведение, а не побочный
     * эффект. Ход сессии без агента (и любой агент, не объявивший модель)
     * получает базовый промпт как есть: нечего выбирать по пустому имени.
     * И у вложенного хода своё имя — субагент объявляет модель в своём
     * frontmatter и получает свой промпт, потому что ScopedAgentScope
     * уже сменил область и сбросил кэш. */
    const std::string model_id =
        agent_rules ? agent_rules->model() : std::string();

    /* Шаг 3: если агент модель не объявил — берём ФАКТИЧЕСКУЮ модель хоста
     * из справочника. Семейство каталога уже нормализовано (deepseek-*,
     * qwen, llama…), но family_of принимает и model_id, поэтому сначала
     * пробуем family (он точнее: у local-модели имя файла может не
     * содержать семейства). Пусто в обоих — остаётся прежний Default. */
    std::string family_for_prompt = model_id;
    if (family_for_prompt.empty()) {
        std::lock_guard<std::mutex> lk(state_.mtx);
        family_for_prompt = state_.host_model_family.empty()
                                ? state_.host_model_id
                                : state_.host_model_family;
    }

    /* И12.2: протокол вызова инструмента.
     *
     * Текстовый блок уходит модели ТОЛЬКО пока нет доказательства, что
     * нативный вызов работает. Как только модель хотя бы раз вернула
     * tool_call (note_native_tool_seen), требование писать блок становится
     * указанием сделать то, чего она больше не делает, и модель начинает
     * терять вызовы.
     *
     * Обратный переход — по ОТКАЗУ провайдера, а не по отсутствию вызова:
     * отсутствие вызова не доказательство, и по нему текстовый протокол
     * возвращался бы на каждый ход, где модель просто ответила текстом. */
    const SystemPrompt::Protocol protocol =
        native_tools == NativeToolSupport::Confirmed
            ? SystemPrompt::Protocol::Native
            : SystemPrompt::Protocol::Text;

    /* Пользовательский промпт — СЛОЙ, а не замена всего.
     *
     * Раньше непустой `wp_coder.agent_system_prompt` заменял базу целиком.
     * Одна случайная фраза в нём — и модель теряла контракт вызовов
     * инструментов, что в живых сессиях выглядело как «агент перестал
     * вызывать инструменты». Теперь по умолчанию (`append`) база остаётся,
     * а текст пользователя идёт отдельным слоем. Режим `replace`
     * сохраняется для тех, кто сознательно пишет протокол сам; даже тогда
     * проект, безопасность, AGENTS.md и инструменты остаются ниже. */
    const bool custom_allowed = !state_.agent_system_prompt.empty() &&
                                !state_.agent_system_prompt_blocked;
    const bool custom_replaces = custom_allowed && state_.prompt_override_replace;
    blocks.push_back({PromptLayer::Base,
        custom_replaces
            ? state_.agent_system_prompt
            : SystemPrompt::provider(family_for_prompt, protocol)});
    if (custom_allowed && !custom_replaces) {
        blocks.push_back({PromptLayer::UserInstructions,
            "## ПОЛЬЗОВАТЕЛЬСКИЕ ИНСТРУКЦИИ\n\n" + state_.agent_system_prompt});
    }

    /* И8.7: промпт агента — ДОПОЛНЕНИЕ к базовому, а не замена. Базовый
     * объясняет протокол вызовов инструментов, агентский — роль и
     * требования к результату (у субагента они свои: вернётся только
     * текст). Место — сразу за базовым, до промпта модуля и каталога
     * инструментов. */
    if (agent_rules && !agent_rules->prompt().empty()) {
        blocks.push_back({PromptLayer::AgentRole, agent_rules->prompt()});
    }

    /* Страховка, не зависящая от выбранного промпта. */
    blocks.push_back({PromptLayer::Safety, kProjectSafetyPrompt});

    /* И9.4: env-блок. Место — сразу за базовым промптом и ДО правил
     * проекта: это факты о том, где агент работает, а правила проекта
     * читаются в предположении, что факты уже известны. */
    {
        std::string root;
        {
            std::lock_guard<std::mutex> lk(state_.mtx);
            root = state_.project_dir;
        }
        blocks.push_back({PromptLayer::Environment, build_env_block(root)});
    }

    /* И9.1: инструкции проекта и пользователя.
     *
     * Место — между промптом агента и инструкциями модуля, и это не
     * вкусовое решение, а следствие порядка из плана (9.3): правила
     * проекта идут после базового промпта, но ДО инструкций модуля,
     * потому что модуль описывает работу с доменом, а проект — как
     * именно её делать в этом репозитории.
     *
     * Один текст на все источники не годится: потерялось бы, какой файл
     * что сказал, а при конфликте (проект против модуля) не нашлось бы,
     * что важнее. Блоки собирает instruction::render — по одному на
     * источник, с заголовком, названным в kBaseSystemPrompt. */
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        blocks.push_back({PromptLayer::Instructions,
                          instruction::render(state_.instructions)});
    }

    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        if (!state_.active_module.empty()) {
            const auto& modules = ModuleRegistry::instance().modules();
            for (const auto* mod : modules) {
                if (state_.active_module == mod->name && mod->get_system_prompt) {
                    const char* p = mod->get_system_prompt();
                    if (p && p[0]) {
                        blocks.push_back({PromptLayer::Module, p});
                    }
                    break;
                }
            }
        }
    }

    /* Каталог инструментов, построенный из их JSON-схем (И1.5).
     *
     * Раньше здесь был ручной список базовых инструментов в prompts.h
     * плюс отдельный каталог «инструментов модулей» — два источника
     * истины, оба разошлись с кодом: bash не был описан (D2),
     * а 29 инструментов модулей не были видны модели вообще (D15).
     * Теперь описание, валидация аргументов и этот каталог читают одну
     * схему, поэтому дрейф документации невозможен по построению.
     *
     * И2.8: запрещённые правилами разрешений в каталог не попадают —
     * модель не тратит шаг на вызов, который всё равно отклонят.
     * И8.7: для субагента правила — его СОБСТВЕННЫЕ (agent::Info уже
     * сложил поверх них правила сессии), и фильтр тот же, что у
     * сессии, — одна функция на оба ответа (visible_tool_names). */
    {
        /* И12.2: при подтверждённом нативном вызове каталога в промпте НЕТ.
         *
         * Он был бы второй копией того же, что уже ушло в запрос полем
         * tools: та же схема, те же описания, тот же динамический список
         * субагентов. Платить за него надо на КАЖДОМ ходе, а пользы он не
         * добавляет — при нативном вызове модель читает схему из запроса.
         *
         * До подтверждения каталог остаётся: модель, которая нативный вызов
         * не поддержит (или провайдер, который его отверг), иначе осталась бы
         * без описания инструментов и без единого способа их позвать. */
        if (protocol != SystemPrompt::Protocol::Native) {
            const std::vector<std::string> visible = visible_tools();
            std::string cat =
                ToolsRegistry::instance().build_tool_catalogue(visible);
            if (!cat.empty()) {
                blocks.push_back({PromptLayer::Tools, cat});
            }
        }
    }

    /* И4.6: план задачи — в системный промпт, а не в историю.
     *
     * В истории он жил бы до конца сессии и костенел: агент, дойдя до
     * пункта 4, продолжал бы сверяться с планом из пункта 1. В промпте он
     * один и всегда свежий, а кэш инвалидируется при каждом todowrite.
     *
     * И8.7: агенту, у которого план закрыт целиком (wp_explore —
     * `todo: * → запретить`, 8.6), блок НЕ показывается. В нём прямо
     * сказано «держи план в актуальном состоянии», а инструмента для
     * этого у агента нет: модель тратила бы шаг на вызов, который
     * отклонят. Тот же вопрос о запрете целиком, что и у каталога. */
    if (!agent_rules || !agent_rules->denies_whole_key("todo")) {
        std::string plan;
        {
            std::lock_guard<std::mutex> lk(state_.mtx);
            for (const auto& t : state_.todos) {
                plan += "- [" + t.status + "] " + t.content;
                if (!t.id.empty()) plan += " (id: " + t.id + ")";
                if (t.priority != "medium") plan += " [" + t.priority + "]";
                plan += "\n";
            }
        }
        if (!plan.empty()) {
            blocks.push_back({PromptLayer::Plan,
                "## ПЛАН ЗАДАЧИ (todowrite)\n\n" + plan +
                "\nДержи план в актуальном состоянии: отмечай выполненное"
                " статусом completed, текущий пункт — in_progress. План"
                " показывается пользователю, и он им вмешивается."});
        }
    }

    blocks.push_back({PromptLayer::Skills,
                      SkillsManager::instance().build_skills_prompt()});

    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        if (state_.mode == 1) {
            blocks.push_back({PromptLayer::Mode, kModeResearch});
        } else if (state_.mode == 2) {
            blocks.push_back({PromptLayer::Mode, kModeReview});
        }
    }

    const std::string sys = compose_prompt(std::move(blocks));
    state_.cached_system_prompt = sys;
    state_.prompt_dirty = false;
    return sys;
}

/* ======================================================================
 * Утилиты для Engine (обертки над component классами)
 * ====================================================================== */

void Engine::pending_apply(size_t idx) {
    /* И4.5: содержимое забираем под state_.mtx, а пишем уже БЕЗ него.
     *
     * Порядок блокировок в этом коде — общий, и он не может быть
     * произвольным: инструменты берут сначала файловый семафор
     * (file_lock::Guard), и только потом state_.mtx внутри
     * propose_write. Если бы здесь было наоборот — state_.mtx, а поверх
     * него файловый семафор, — два потока, взявшие по одной блокировке,
     * ждали бы друг друга вечно. А этот метод зовётся из UI-потока, то
     * есть второй поток здесь не теоретический.
     *
     * И13.2 (D7): предложение снимается из списка ПОСЛЕ решения, а не
     * здесь. Раньше оно стиралось до записи, то есть отказ по пути (а он
     * теперь возможен и обязателен) уносил бы правку молча: человек нажал
     * «применить», ничего не произошло, и объяснения ему никто не дал. */
    PendingWrite p;
    std::string project;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        if (idx >= state_.pending.size()) return;
        p = state_.pending[idx];
        project = state_.project_dir;
    }

    /* Разрешение пути — ТО ЖЕ, что у инструментов записи (project.cpp).
     * Своя склейка была второй реализацией одного и того же: она не
     * знала про диск Windows и отдавала иной ответ на пустой путь. */
    const std::string abs = project_resolve(p.path);

    /* Полный путь проверки (D7). Раньше здесь не было НИ ОДНОЙ: путь к
     * файлу приходил от модели, а в режиме плана инструмент отдавал его в
     * propose_write ДО своих проверок, то есть в список попадал путь,
     * которого никто не видел, а кнопка «применить» писала его как есть.
     * Порядок проверок — тот же, что в инструменте записи, чтобы два пути
     * к одному файлу читались одинаково. */
    std::string why;
    if (!security::is_path_safe(p.path)) {
        why = "небезопасный путь: " + p.path;
    } else if (!security::is_path_not_dangerous(abs)) {
        why = "запись запрещена в: " + abs;
    } else if (security::is_path_outside(abs, project)) {
        /* Разрешение спрашивают ПРАВИЛА, а не человек: нажатие «применить» —
         * это и есть разрешение на ЭТУ правку, и второй вопрос был бы
         * подтверждением подтверждения. А PermissionGate::check ждёт
         * ответа на кондиваре, которого из UI-потока не будет никогда, —
         * вызов из окна оставил бы сессию навсегда в WaitingPermission.
         * Поэтому Ask здесь означает отказ с объяснением, а Allow
         * (whitelist /tmp, каталога данных, ответ «всегда») — запись идёт. */
        const PermissionAction action =
            permissions().evaluate("external_directory", abs);
        if (action != PermissionAction::Allow) {
            why = std::string("путь вне проекта: ") + abs +
                  (action == PermissionAction::Deny
                       ? " — запрещён правилом"
                       : " — разрешите его заранее правилом external_directory");
        }
    }

    if (!why.empty()) {
        push_event(AgentEvent::Error,
                   "[применить] правка НЕ применена (" + why +
                       "). Предложение осталось в списке.");
        return;
    }

    file_lock::Guard guard(abs);
    std::ofstream f(abs, std::ios::binary | std::ios::trunc);
    if (!f) {
        push_event(AgentEvent::Error,
                   "[применить] правка НЕ применена: не удалось записать " +
                       abs + ". Предложение осталось в списке.");
        return;
    }
    f << p.content;
    f.close();

    /* Предложение снято ПОСЛЕ записи и только если оно всё ещё то самое.
     *
     * Обоснование здесь НЕ в том, что индекс уезжает: сегодня он не уезжает
     * (единственный стирающий здесь — сам этот метод, а `propose_write`
     * только добавляет в конец и индексы не двигает), и мутация, снимающая
     * сверку, это подтвердила — она выжила. Инвариант оставлен потому, что
     * стирание по индексу вслепую неверно по построению: стоит появиться
     * второму стирающему — и снесётся чужая правка, а это молчаливая
     * потеря работы человека. Подробный разбор — в журнале §4 (И13.2). */
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        if (idx < state_.pending.size() &&
            state_.pending[idx].path == p.path &&
            state_.pending[idx].content == p.content) {
            state_.pending.erase(state_.pending.begin() + idx);
        }
    }
    push_event(AgentEvent::Tool, "[применить] записано " + abs);

    /* И13.2: `.orig`-бэкап из текста задачи НЕ возвращается — их выпилил
     * И10.3 (отклонение 116), и на их месте снимки с уровнями сессии. Чтобы
     * правка по кнопке была таким же уровнем, как правка агента, снимок
     * берётся ЗДЕСЬ и после записи: тогда `undo` уводит ровно к состоянию
     * до нажатия. Тот же вызов, что и на шаге цикла, — вторая копия
     * разошлась бы с первой на первом же изменении правил снимка.
     *
     * Снимок берётся из UI-потока, и на проекте без git это копия каталога,
     * то есть окно на время подвиснет. НОВОГО класса это не делает: окно
     * уже снимает снимки проекта по кнопке просмотра правок
     * (Engine::level_diff), а `state_.mtx` на время снимка НЕ держится —
     * ровно то, из-за чего D1 вешал GUI. */
    take_step_snapshot(state_, cb_,
                       [this](AgentEvent::Kind k, const std::string& t) {
                           push_event(k, t);
                       });
}

void Engine::pending_discard(size_t idx) {
    std::lock_guard<std::mutex> lk(state_.mtx);
    if (idx >= state_.pending.size()) return;
    state_.pending.erase(state_.pending.begin() + idx);
}

/* И11.7: клик по чекбобксу плана. Зовётся с UI-потока. */
bool Engine::toggle_todo(const std::string& id) {
    bool changed = false;
    {
        /* Лок берётся на время ТОЛЬКО правки плана и отпускается до
         * invalidate_prompt_cache(): тот сам ничего под локом не берёт,
         * а держать `state_.mtx` лишний раз нельзя — его ждёт окно. */
        std::lock_guard<std::mutex> lk(state_.mtx);
        changed = todo_panel::apply_toggle(state_.todos, id);
    }
    /* Сброс кэша ВНЕ лока и только при реальном изменении: план печатается
     * в системном промпте, и без этого модель видела бы старый список до
     * конца сессии. Клик по несуществующему пункту (план успел измениться
     * между кадром и кликом) кэша не касается — менять нечего. */
    if (changed) invalidate_prompt_cache();
    return changed;
}

std::string Engine::check_external_permission(const std::string& abs_path) {
    auto push = [this](AgentEvent::Kind k, const std::string& t) { push_event(k, t); };
    PermissionGate gate(state_, cb_, push);
    return gate.check(abs_path);
}

void Engine::permission_allow_once(const std::string& path) {
    auto push = [this](AgentEvent::Kind k, const std::string& t) { push_event(k, t); };
    PermissionGate gate(state_, cb_, push);
    gate.allow_once(path);
}

void Engine::permission_allow_always(const std::string& path) {
    auto push = [this](AgentEvent::Kind k, const std::string& t) { push_event(k, t); };
    PermissionGate gate(state_, cb_, push);
    gate.allow_always(path);
}

void Engine::permission_reject(const std::string& path) {
    auto push = [this](AgentEvent::Kind k, const std::string& t) { push_event(k, t); };
    PermissionGate gate(state_, cb_, push);
    gate.reject();
}

void Engine::permission_reply(uint64_t id, PermissionReply how) {
    permissions_.reply(id, how);
}

std::vector<PermissionRequest> Engine::permission_pending() const {
    return permissions_.pending();
}

void Engine::question_reply(uint64_t id, const std::vector<size_t>& selected,
                            const std::string& custom) {
    questions_.reply(id, selected, custom);
}

bool Engine::question_cancel(uint64_t id) {
    return questions_.cancel(id);
}

std::vector<QuestionRequest> Engine::question_pending() const {
    return questions_.pending();
}

/* FSM (2.3): переход состояния. Observer-событие публикуется только при
 * реальном изменении — не спамим лог повторными переходами. */
void Engine::set_state(AgentState s) {
    AgentState prev;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        prev = state_.state;
        state_.state = s;
    }
    if (prev != s)
        push_event(AgentEvent::Status,
            std::string("state: ") + agent_state_name(s));
    else
        state_.permission_cv.notify_all();
}

/* ======================================================================
 * События
 * ====================================================================== */

namespace {

/* Управляющие байты из вывода команд (apt рисует прогресс через \b/\r)
 * в чате выглядят как мусор/вопросительные знаки. Оставляем перевод
 * строки и табуляцию, \r превращаем в \n; остальные C0 и DEL убираем. */
std::string chat_safe_text(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '\n' || c == '\t') {
            out += static_cast<char>(c);
        } else if (c == '\r') {
            out += '\n';
        } else if (c >= 0x20 && c != 0x7f) {
            out += static_cast<char>(c);
        }
    }
    return out;
}

} // namespace

void Engine::push_event(AgentEvent::Kind k, const std::string& text) {
    bool forward = false;
    std::string chat_line;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        state_.events.push_back({k, text});
        if (state_.events.size() > 500) state_.events.pop_front();
    }
    if (cb_.chat_event) {
        switch (k) {
            /* Маркеры \x01/\x02/\x03 — только для хоста: он снимает их и
             * выбирает роль сообщения (прогресс/инструмент/ошибка). В
             * самом тексте чата их нет, поэтому пользователь видит
             * обычный текст, а не служебные символы. */
            case AgentEvent::Status:
                chat_line = "\x01" + chat_safe_text(text);
                forward = true;
                break;
            case AgentEvent::Error:
                chat_line = "\x03" + chat_safe_text(text);
                forward = true;
                break;
            /* И12.6: повтор виден и в чате приложения. Раньше он шёл
             * Status'ом, и до И12.6 уведомление о повторе слалось только
             * с блокирующего пути — то есть ход агента на стриминге о своём
             * ожидании не говорил вовсе. */
            case AgentEvent::Retry:
                chat_line = "\x01" + chat_safe_text(text);
                forward = true;
                break;
            case AgentEvent::Assistant:
                chat_line = chat_safe_text(text);
                forward = true;
                break;
            case AgentEvent::Tool: {
                /* Инструмент — отдельный визуальный блок, а не строка
                 * того же вида, что статус. MarkdownRenderer рисует
                 * ```text``` как код; заодно это отделяет вывод
                 * инструмента от рассуждений и итогового ответа. */
                std::string safe = chat_safe_text(text);
                for (size_t p = safe.find("```"); p != std::string::npos;
                     p = safe.find("```", p + 3)) {
                    safe.replace(p, 3, "'''");
                }
                if (safe.size() > 300) {
                    safe = text::utf8_prefix(safe, 300);
                    safe += "…";
                }
                chat_line = "\x02```text\n" + safe + "\n```";
                forward = true;
                break;
            }
            default:
                break;
        }
        if (forward && !chat_line.empty()) {
            /* И14: текст хода агента (Assistant — текст модели, включая
             * финальный отчёт) НЕ режется: это результат задачи. Обрезка
             * до 300 байт превращала отчёт в огрызок ~150 символов
             * («…»): пользователь читал в чате четверть отчёта, полный
             * текст был только в файле сессии (ses_000000000166).
             * Остальные события — служебные строки (статусы шагов,
             * инструменты, ошибки), обрез им не вредит. Tool уже обрезан
             * выше — повторный обрез срезал бы закрывающий фенс. */
            if (k != AgentEvent::Assistant && k != AgentEvent::Tool &&
                chat_line.size() > 300) {
                chat_line = text::utf8_prefix(chat_line, 300);
                chat_line += "…";
            }
            cb_.chat_event(chat_line);
        }
    }
}

/* И12.6: повтор как часть истории, а не только событие ленты.
 *
 * Часть Retry прикрепляется к ПОСЛЕДНЕМУ сообщению сессии (обычно это
 * реплика человека, на которую идёт ответ), а не заводит новое. Причина:
 * у Retry нет видимого для модели текста (part_to_model_text её
 * пропускает), и отдельное сообщение без содержимого создало бы пустой
 * «ход» в дереве UI. В файле сессии попытка, пауза и причина остаются на
 * своём месте; контекст модели не растёт. */
void Engine::record_retry(int attempt, int delay_ms, const std::string& reason) {
    std::lock_guard<std::mutex> lk(state_.mtx);
    if (!state_.session.empty()) {
        state_.session.back().parts.push_back(
            MessagePart::retry(attempt, delay_ms, reason));
        return;
    }
    Message m = Message::assistant(std::string());
    m.parts.push_back(MessagePart::retry(attempt, delay_ms, reason));
    state_.session.push_back(std::move(m));
}

/* ======================================================================
 * Настройки (загрузка/сохранение)
 * ====================================================================== */

static std::string setting_get(const HostCallbacks& cb, const std::string& key, const std::string& def) {
    if (!cb.settings_get) return def;
    std::string v = cb.settings_get(key, def);
    if (v.empty()) return def;
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"')
        v = v.substr(1, v.size() - 2);
    return v;
}

static void setting_set(const HostCallbacks& cb, const std::string& key, const std::string& value) {
    if (!cb.settings_set) return;
    cb.settings_set(key, "\"" + value + "\"");
}

/* Навыки хранятся одной строкой в настройке профиля: имена через запятую.
 * JSON-массив здесь был бы честнее, но значение всё равно уходит в
 * settings_set как строка, а разбирать массив пришлось бы вторым
 * парсером рядом с allowed_external_paths. Имена навыков — имена файлов
 * без расширения; запятая в них не встречается, и ограничение названо
 * здесь, а не спрятано. */
static const char kNoSkills[] = "__none__";

static std::vector<std::string> split_skill_names(const std::string& csv) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= csv.size()) {
        const size_t comma = csv.find(',', pos);
        const std::string item = csv.substr(
            pos, comma == std::string::npos ? std::string::npos : comma - pos);
        if (!item.empty()) out.push_back(item);
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return out;
}

static std::string join_skill_names(const std::vector<std::string>& names) {
    if (names.empty()) return kNoSkills;
    std::string out;
    for (size_t i = 0; i < names.size(); ++i) {
        if (i) out += ",";
        out += names[i];
    }
    return out;
}

void Engine::load_model_settings() {
    /* Шаг 3: фактическая модель хоста из справочника models.dev.
     *
     * Порядок источников: явная настройка плагина важнее каталога (человек
     * выставил число осознанно), каталог — важнее «не задано». Модель
     * называется настоящим id: frontmatter агента — это роль, а не модель,
     * и семейство по нему угадывалось мимо.
     *
     * Читается при каждом ходе (refresh_model_info), а не один раз при
     * старте плагина: модель можно сменить без перезапуска приложения.
     *
     * Сначала всё считается в локальные переменные и только потом одним
     * захватом кладётся в state_. Хост-колбэки (model_current/settings_get)
     * зовутся БЕЗ state_.mtx: держать общий лок над вызовом чужого кода —
     * значит оставить место для обратного порядка блокировок. */
    std::string host_model_id;
    std::string host_model_family;
    std::string host_model_kind;
    bool host_model_reasoning = false;
    bool catalog_tools_supported = false;
    bool catalog_tools_unsupported = false;
    long long catalog_context = 0;
    long long catalog_max_output = 0;
    double catalog_price_in = 0.0;
    double catalog_price_out = 0.0;
    if (cb_.model_current) {
        json::JsonValue j;
        const std::string raw = cb_.model_current();
        if (!raw.empty() && json::JsonValue::parse(raw, j)) {
            host_model_id = j.get_string("model_id");
            host_model_family = j.get_string("family");
            /* И14.7: «cloud»/«local» — хост отдаёт его в model_current.kind
             * (plugin_manager.cpp:1704). Пусто → считаем ОБЛАЧНОЙ моделью:
             * облачный путь теперь основной, а локальный — явный выбор. */
            host_model_kind = j.get_string("kind");
            if (host_model_kind.empty()) host_model_kind = "cloud";
            /* И14.7: умеет ли модель reasoning (для возврата reasoning_content). */
            host_model_reasoning = j.get_bool("reasoning");
            /* context/max_output читаем ВСЕГДА, а не только при found: хост
             * отдаёт их и для модели вне каталога — фолбэком на профиль
             * облачного провайдера (И14.6). Раньше модель вроде yenisei-max,
             * которой нет в models.dev, выглядела как «окно неизвестно»:
             * бюджеты оставались минимальными (И14.3, scale=1), и агент сам
             * себе резал контекст длиннооконной модели. */
            catalog_context = j.get_int("context");
            catalog_max_output = j.get_int("max_output");
            if (j.get_bool("found")) {
                catalog_price_in = j.get_double("price_in");
                catalog_price_out = j.get_double("price_out");
                /* Только явное «знаю, что не умеет». Иначе — проба. */
                catalog_tools_unsupported =
                    j.get_bool("tools_known") && !j.get_bool("tools_supported");
                /* И14.7: положительное подтверждение — гейт структурированной
                 * истории. «Неизвестно» остаётся false. */
                catalog_tools_supported =
                    j.get_bool("tools_known") && j.get_bool("tools_supported");
            }
        }
    }
    if (host_model_kind.empty()) host_model_kind = "cloud";
    if (!host_model_id.empty()) {
        std::cout << "[wp_coder] модель хоста: " << host_model_id
                  << (host_model_family.empty()
                          ? std::string()
                          : " (family " + host_model_family + ")")
                  << std::endl;
    }

    /* И7.2: лимиты модели и настройки компакшна.
     *
     * У хоста их взять нечем — в ABI нет ни окна, ни лимита ответа, — а
     * без них сравнивать нечего, и переполнение не объявляется никогда
     * (compaction::is_overflow). Поэтому это настройки плагина, и
     * значение по умолчанию — «не задано» (0), а не догадка: выдуманное
     * окно выглядело бы в панели как настоящее и молча ломало бы
     * компакшн, выкидывая из истории то, что ещё помещалось.
     *
     * Мусор и отрицательные значения → 0 («не задано»), а не дефолт:
     * стойкое неверное значение лимита хуже его отсутствия, потому что
     * отсутствие видно, а неверное число принимается за правду. */
    const auto read_num = [this](const char* key) -> long long {
        const std::string t = setting_get(cb_, key, "");
        if (t.empty()) return 0;
        try { return std::stoll(t); } catch (...) { return 0; }
    };
    long long limit_context = read_num("wp_coder.context_limit");
    long long limit_input = read_num("wp_coder.input_limit");
    long long limit_max_output = read_num("wp_coder.max_output_tokens");
    /* Каталог — резерв, когда настройка не задана. Явный ноль/мусор
     * настройки означает «не задано» (см. выше). */
    if (limit_context == 0 && catalog_context > 0) limit_context = catalog_context;
    if (limit_max_output == 0 && catalog_max_output > 0) {
        limit_max_output = catalog_max_output;
    }
    if (limit_context < 0) limit_context = 0;
    if (limit_input < 0) limit_input = 0;
    if (limit_max_output < 0) limit_max_output = 0;

    const std::string auto_key =
        setting_get(cb_, "wp_coder.compaction_auto", "true");
    const bool compaction_auto = auto_key != "false";
    const long long reserved = read_num("wp_coder.compaction_reserved");
    /* tail_turns: 0 = «хвоста нет» (сжимается всё) — поэтому
     * «не задано» здесь -1, а не 0, и разбирать ключ надо ОТДЕЛЬНО:
     * read_num отдаёт 0 и за отсутствие ключа, и за нечисловую мусор,
     * и за честный ноль, а различать их обязательно. Иначе у любого,
     * кто не трогал настройку, дефолтом было бы «сжимать всё» —
     * то есть переполнение приводило бы к потере всей истории, и
     * выглядело бы это как «компакшн не настроен». */
    const auto read_or_unset = [this](const char* key) -> long long {
        const std::string t = setting_get(cb_, key, "");
        if (t.empty()) return -1;
        try { return std::stoll(t); } catch (...) { return -1; }
    };
    const long long tail_turns =
        read_or_unset("wp_coder.compaction_tail_turns");
    const long long keep = read_num("wp_coder.compaction_preserve_recent_tokens");
    /* Прореживание вывода инструментов (И7.9). Выключено по умолчанию,
     * как и в порте, и по той же причине: оно меняет то, что видит
     * модель, а не то, что видит пользователь. Включает его тот, кто
     * готов, что модель увидит метки вместо старых выводов и, если
     * понадобится, вызовет инструмент заново. */
    const bool prune =
        setting_get(cb_, "wp_coder.compaction_prune", "false") == "true";

    /* И11.9: цены за 1M токенов — панель стоимости. Читаются здесь, а не
     * по месту показа, по той же причине, что лимиты выше: у хоста цену
     * модели взять нечем (`settings_get` отдаёт только custom-настройки
     * плагина), а читать настройку во время рисования — значит показать
     * человеку цифру, посчитанную по значению, которое он уже успел
     * изменить.
     *
     * Разбор СТРОГИЙ, как у лимитов, и по той же причине: мусор и
     * отрицательное значение → 0 → «цена не задана». Стойко неверная цена
     * хуже отсутствующей, потому что отсутствие видно, а неверное число
     * принимается за правду и умножается на все токены сессии. */
    const auto read_price = [this](const char* key) -> double {
        const std::string t = setting_get(cb_, key, "");
        if (t.empty()) return 0.0;
        try {
            const double v = std::stod(t);
            return v > 0.0 ? v : 0.0;
        } catch (...) {
            return 0.0;
        }
    };
    double price_input = read_price("wp_coder.price_input_per_1m");
    double price_output = read_price("wp_coder.price_output_per_1m");
    /* Каталог — только если настройка не задана; явная цена человека
     * важнее ориентировочной из справочника. */
    if (price_input == 0.0 && catalog_price_in > 0.0) price_input = catalog_price_in;
    if (price_output == 0.0 && catalog_price_out > 0.0) {
        price_output = catalog_price_out;
    }

    /* Публикуем снимок одним захватом. */
    std::lock_guard<std::mutex> lk(state_.mtx);
    state_.host_model_id = std::move(host_model_id);
    state_.host_model_family = std::move(host_model_family);
    state_.host_model_kind = std::move(host_model_kind);
    state_.host_model_reasoning = host_model_reasoning;
    state_.catalog_tools_supported = catalog_tools_supported;
    state_.catalog_tools_unsupported = catalog_tools_unsupported;

    /* И14.7: ОБЛАЧНЫЙ дефолт профиля инструментов — "basic".
     *
     * 55 схем в каждом запросе (≈18 КБ) — шум и паралич выбора для сильной
     * модели; базовый набор из ~15 покрывает обычную работу, а прямой вызов
     * по имени работает и в basic (скрытие ≠ запрет). Локальную модель не
     * трогаем: там профиль остаётся "extended", пока над локальным путём
     * идёт работа. Явный выбор человека (has_tool_profile_setting) важнее
     * дефолта — иначе «wp_coder.tool_profile = extended» при облаке молча
     * стало бы basic.
     *
     * При смене модели (refresh_model_info) дефолт пересчитывается: иначе
     * облако, выбранное после локальной модели, осталось бы с extended, а
     * локальная после облака — с basic. */
    if (!state_.has_tool_profile_setting) {
        state_.tool_profile =
            state_.host_model_kind == "cloud" ? "basic" : "extended";
    }

    state_.model_limits.context = limit_context;
    state_.model_limits.input = limit_input;
    state_.model_limits.max_output = limit_max_output;
    state_.compaction_config.auto_compact = compaction_auto;
    state_.compaction_config.reserved = reserved > 0 ? reserved : 0;
    state_.compaction_config.tail_turns = tail_turns < 0 ? -1 : tail_turns;
    state_.compaction_config.preserve_recent_tokens = keep > 0 ? keep : 0;
    state_.compaction_config.prune = prune;
    state_.price_input_per_1m = price_input;
    state_.price_output_per_1m = price_output;
}

void Engine::refresh_model_info() {
    /* Запоминаем, что видит промпт, ДО перечитывания: смена модели меняет
     * акцент семейства и режим инструментов, и кэш промпта обязан
     * сброситься только тогда, когда это действительно произошло. Иначе
     * каждый ход пересобирал бы системный промпт зря. */
    std::string before_id;
    std::string before_family;
    std::string before_kind;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        before_id = state_.host_model_id;
        before_family = state_.host_model_family;
        before_kind = state_.host_model_kind;
    }
    load_model_settings();
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        if (state_.host_model_id == before_id &&
            state_.host_model_family == before_family &&
            state_.host_model_kind == before_kind) {
            return;
        }
    }
    invalidate_prompt_cache();
}

void Engine::load_settings() {
    /* Корень приводится к абсолютному виду ЧЕРЕЗ security::normalize_project_dir:
     * настройка могла быть записана рукой без начального слэша, и тогда
     * project_resolve собирал бы пути вплоть до двойного вида. Нормализацию
     * видно в логе и она пишется ОБРАТНО в настройки: следующий запуск
     * и окно «Проект» увидят то же, что агент. */
    const std::string raw_dir = setting_get(cb_, "wp_coder.project_dir", "");
    state_.project_dir      = security::normalize_project_dir(raw_dir);
    if (!raw_dir.empty() && raw_dir != state_.project_dir) {
        std::cout << "[wp_coder] project_dir: «" << raw_dir
                  << "» сохранён как «" << state_.project_dir << "»" << std::endl;
        setting_set(cb_, "wp_coder.project_dir", state_.project_dir);
    }
    if (state_.project_dir.empty()) {
        std::cout << "[wp_coder] ВНИМАНИЕ: корневой каталог проекта не задан — "
                  << "агент не будет знать, где находится код" << std::endl;
    }
    /* И8.2: конфиг-агенты проекта из `<project>/.wpcode/agent/*.md`.
     *
     * Загрузка живёт здесь, а не в плагине при старте, потому что
     * каталог задаётся НАСТРОЙКОЙ проекта: у двух открытых проектов
     * наборы агентов разные, и агент, загруженный до смены проекта,
     * жил бы в чужом наборе. Отсутствие каталога — не ошибка
     * (load_agents_from_directory молчит о нём), а набор агентов
     * переживает перечитывание настроек: замена по имени сохраняет
     * прежнего агента, если новый файл не прочитался. */
    /* Встроенные агенты — ДО конфиг-агентов: тогда конфиг перекрывает
     * встроенного на его месте, а не сдвигает его в конец списка. */
    register_builtin_agents(AgentRegistry::instance());
    if (!state_.project_dir.empty()) {
        for (const AgentLoadDiag& d : AgentRegistry::instance().load_directory(
                 state_.project_dir + "/.wpcode/agent")) {
            std::cout << "[wp_coder] агент: " << d.path << " — " << d.message
                      << std::endl;
        }
    }
    state_.php_bin          = setting_get(cb_, "wp_coder.php_bin", "");
    state_.wp_site_url      = setting_get(cb_, "wp_coder.site_url", "");
    state_.wp_app_user      = setting_get(cb_, "wp_coder.app_user", "");
    state_.wp_app_password  = setting_get(cb_, "wp_coder.app_password", "");
    state_.deploy_proto     = setting_get(cb_, "wp_coder.deploy_proto", "rsync");
    state_.deploy_host      = setting_get(cb_, "wp_coder.deploy_host", "");
    state_.deploy_user      = setting_get(cb_, "wp_coder.deploy_user", "");
    state_.deploy_pass      = setting_get(cb_, "wp_coder.deploy_pass", "");
    state_.deploy_port      = setting_get(cb_, "wp_coder.deploy_port", "");
    state_.deploy_remote_dir = setting_get(cb_, "wp_coder.deploy_remote_dir", "");
    state_.wp_local_url    = setting_get(cb_, "wp_coder.local_url", "");
    state_.agent_system_prompt = setting_get(cb_, "wp_coder.agent_system_prompt", "");
    state_.prompt_override_replace =
        setting_get(cb_, "wp_coder.prompt_override_mode", "append") == "replace";
    state_.agent_system_prompt_blocked = false;
    const std::string detected_module =
        project_detect_module(state_.project_dir);
    /* Старый WP-промпт в чужом проекте — это не ошибка кода, но причина,
     * по которой агент «не понимает, что перед ним»: пользовательский
     * промпт заменяет базу целиком. Молча исправлять текст человека
     * нельзя, а назвать вслух — можно. */
    if (!state_.agent_system_prompt.empty() &&
        detected_module != "wordpress" && detected_module != "generic") {
        std::string low = state_.agent_system_prompt;
        for (char& c : low) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        if (low.find("wordpress") != std::string::npos ||
            low.find("wp-config") != std::string::npos ||
            low.find("wp_cli") != std::string::npos) {
            state_.agent_system_prompt_blocked = true;
            std::cout << "[wp_coder] ВНИМАНИЕ: пользовательский "
                         "agent_system_prompt выглядит как WordPress, а проект "
                      << state_.project_dir << " определён как «"
                      << detected_module << "». Этот промпт заменяет базовый "
                         "целиком — в этом проекте он НЕ применяется. "
                         "Очистите wp_coder.agent_system_prompt в настройках, "
                         "если он больше не нужен."
                      << std::endl;
        }
    }
    /* И9.1: список источников инструкций из настройки. Читается здесь,
     * вместе со всеми остальными настройками, и по той же причине: это
     * единственное место, где плагин ходит к хосту за настройками.
     * Список разбирается при первой сборке промпта (ensure_instructions),
     * потому что там известен корень проекта, а здесь — нет. */
    state_.instructions_config = setting_get(cb_, "wp_coder.instructions", "");
    /* Перечитывание настроек обязано сбрасывать и ПРОЧИТАННЫЕ инструкции:
     * сменился корень проекта или список источников, а правила прежнего
     * проекта остались бы в промпте. Само значение читается здесь, а
     * разбирается при первой сборке промпта — там известен корень. */
    reload_instructions();
    {
        /* Модуль: настройка важнее, но только пока она не противоречит
         * проекту. Наблюдение (qwen-flash, 2026-11): в профиле остался
         * "wordpress" после работы над WP-сайтом, а открыт проект-калькулятор
         * (/home/alex/projects/calc, один calculator.py). В промпт уходил
         * WP-промпт и семь WP-навыков, агент ни разу не прочитал проект и
         * написал отчёт про index.php/functions.php, которых там нет.
         *
         * Правило: если проект явно узнаётся как другой модуль, настройка
         * проигрывает. "generic" не перебивает явный выбор: на пустом или
         * незнакомом каталоге человек волен оставить WP-модуль. */
        const std::string saved = setting_get(cb_, "wp_coder.active_module", "");
        const std::string detected = detected_module;
        std::string m = saved;
        if (!detected.empty() && detected != "generic" &&
            detected != saved) {
            std::cout << "[wp_coder] модуль «" << (saved.empty() ? "не задан" : saved)
                      << "» не совпадает с проектом " << state_.project_dir
                      << " (определён «" << detected << "») — переключаю на «"
                      << detected << "»" << std::endl;
            m = detected;
            /* Пишем обратно: окно «Модули» и следующий запуск обязаны
             * видеть то же, что агент. */
            setting_set(cb_, "wp_coder.active_module", m);
        }
        if (m.empty()) {
            m = detected.empty() ? "generic" : detected;
        }
        state_.active_module = m;
    }
    state_.continue_conversation = setting_get(cb_, "wp_coder.continue_conversation", "true") != "false";
    {
        /* Таймаут: сначала настройка, потом профиль (И9.7).
         *
         * Порядок — «явное важнее профиля», и он читается в одну строку:
         * пустая настройка означает «человек не задавал», и тогда берётся
         * профиль. Обратный порядок (профиль поверх настройки) сделал бы
         * настройку бесполезной: человек написал бы 60000, а получил бы
         * 300000 из debug_verbose и не понял бы почему.
         *
         * Мусор и НОЛЬ → дефолт 120000, и это ОТДЕЛЬНОЕ решение, а не
         * побочный эффект: раньше неразбираемое значение давало 0, то
         * есть deadline в прошлом и мгновенный таймаут (host_bridge/
         * llm_blocking.cpp:93) — опечатка в настройке обрывала бы работу
         * агента на первом же запросе. Значит читаемое «0» из профиля
         * отвергается (см. parse_profile), а «0» в настройке приводится к
         * дефолту: ноль таймаута не выражает намерения человека, его
         * выражает опечатка.
         *
         * Читать профиль здесь нельзя: к этому месту ещё не прочитаны
         * правила разрешений, а профиль кладёт запреты в них (см.
         * apply_session_profile ниже). */
        const std::string t = setting_get(cb_, "wp_coder.llm_timeout_ms", "");
        state_.llm_timeout_setting = t;   // решает исход vs профиль, И9.7
        int timeout = 0;
        if (!t.empty()) {
            try { timeout = std::stoi(t); } catch (...) {}
        }
        state_.llm_timeout_ms = timeout;
    }
    /* И9.7: профиль harness. Каталог — настройка, а если она пуста, то
     * поставленный каталог плагина (тот же приём, что у навыков). */
    {
        std::string dir = setting_get(cb_, "wp_coder.profiles_dir", "");
        if (dir.empty()) dir = state_.profiles_bundled_dir;
        state_.profiles_dir = dir;
        /* Имя профиля — с приведением регистра, как имена агентов (И8.1):
         * его пишет человек, и «Secure_Audit» в настройке означал бы
         * «профиль не найден» при файле secure_audit.json. */
        std::string name = setting_get(cb_, "wp_coder.profile", "");
        for (char& c : name) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        /* Автовыбор профиля (И13+): если человек не задал профиль явно,
         * пробуем accurate_cloud (большие лимиты, RAG), а при отсутствии
         * файла — fast_local. Это не «по провайдеру» (плагин его не знает),
         * а разумный дефолт для современного железа; явная настройка
         * wp_coder.profile всегда важнее. */
        if (name.empty()) {
            const std::string dir = state_.profiles_dir.empty()
                ? state_.profiles_bundled_dir : state_.profiles_dir;
            if (!dir.empty()) {
                std::ifstream f(dir + "/accurate_cloud.json");
                if (f.good()) name = "accurate_cloud";
                else {
                    std::ifstream f2(dir + "/fast_local.json");
                    if (f2.good()) name = "fast_local";
                }
            }
        }
        state_.profile_name = name;
    }
    {
        int steps = 20;
        /* Пустая строка = человек не задавал: тогда значение может
         * прийти из профиля (apply_session_profile ниже). Раньше здесь
         * стоял дефолт «20», и профиль max_steps молча проигрывал. */
        const std::string t = setting_get(cb_, "wp_coder.max_steps", "");
        state_.has_max_steps_setting = !t.empty();
        if (!t.empty()) {
            try { steps = std::stoi(t); } catch (...) {}
        }
        state_.max_steps = steps > 0 ? steps : 20;
    }
    /* И15.2: профиль видимости инструментов. "basic" сужает каталог до
 * базового набора; "extended"/пусто/неизвестно — все инструменты.
 * Читается здесь, вместе с остальными настройками, и по той же причине:
 * это единственное место, где плагин ходит к хосту за настройками. */
    {
        const std::string raw = setting_get(cb_, "wp_coder.tool_profile", "");
        state_.has_tool_profile_setting = !raw.empty();
        std::string tp = raw.empty() ? "extended" : raw;
        for (char& c : tp) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        state_.tool_profile = tp;
    }
    /* И8.8: предел вложенности субагентов. Рядом с max_steps, потому что
     * это тоже предел хода, а не отдельная подсистема.
     *
     * Мусор и отрицательные значения → дефолт, и это НЕ «предела нет»:
     * настройку, которую не удалось разобрать, прочитать как «вкладывайся
     * сколько хочешь» — значит вернуть ровно то, ради чего предел есть
     * (И8.7, отклонение №78). Обратное тоже верно: 0 — не мусор, а
     * запрет делегирования вообще, и подменять его единицей значило бы
     * сделать «субагентов нет» неотличимым от опечатки.
     *
     * Разбор строгий, как в agent_registry (И8.2): std::stoll берёт
     * ПРЕФИКС, и из «2abc» вышел бы 2 — то есть опечатка стала бы
     * настройкой. Число вне int — тоже не настройка. */
    {
        const std::string t = setting_get(cb_, "wp_coder.subagent_depth", "");
        int depth = limits::kSubagentDepthLimit;
        try {
            size_t used = 0;
            const long long v = std::stoll(t, &used);
            if (used == t.size() && v >= 0 &&
                v <= static_cast<long long>(std::numeric_limits<int>::max())) {
                depth = static_cast<int>(v);
            }
        } catch (...) {}
        state_.subagent_depth = depth;
    }
    {
        int budget = 120000;
        const std::string t = setting_get(cb_, "wp_coder.session_budget", "");
        state_.has_session_budget_setting = !t.empty();
        if (!t.empty()) {
            try { budget = std::stoi(t); } catch (...) {}
        }
        state_.session_budget = budget > 0 ? static_cast<size_t>(budget) : 120000;
    }

    /* Модель, лимиты, цены и настройки компакшна. Вынесено отдельно:
     * те же данные обязаны перечитываться при смене модели, а не только
     * при старте плагина (см. refresh_model_info). */
    load_model_settings();

    state_.allowed_external_paths.clear();
    std::string paths_json = setting_get(cb_, "wp_coder.allowed_external_paths", "[]");
    {
        size_t pos = 0;
        while (pos < paths_json.size()) {
            size_t q1 = paths_json.find('"', pos);
            if (q1 == std::string::npos) break;
            size_t q2 = paths_json.find('"', q1 + 1);
            if (q2 == std::string::npos) break;
            state_.allowed_external_paths.push_back(paths_json.substr(q1 + 1, q2 - q1 - 1));
            pos = q2 + 1;
        }
    }

    /* Дефолты разрешений (И2.4). Ставится здесь, а не в init(): только
     * к этому моменту известны доверенные каталоги — data_dir от хоста
     * и каталоги навыков, загруженные плагином. */
    if (!permissions_.has_agent_defaults()) {
        permissions_.set_on_change([this] { invalidate_prompt_cache(); });
        std::vector<std::string> trusted;
        if (cb_.path_data_dir) {
            std::string data = cb_.path_data_dir();
            if (!data.empty()) trusted.push_back(data);
        }
        std::error_code ec;
        std::string tmp = fs::temp_directory_path(ec);
        if (ec) tmp = "/tmp";
        trusted.push_back(tmp);
        for (const auto& d : SkillsManager::instance().source_dirs()) {
            trusted.push_back(d);
        }
        permissions_.apply_agent_defaults(trusted);
    }
    /* Правила пользователя — после дефолтов, чтобы перекрывали их, и
     * вне блока выше: их должно быть видно и при повторном init, когда
     * база уже стоит. */
    permissions_.load_user_rules(
        setting_get(cb_, "wp_coder.permission_rules", ""));

    /* И9.7: профиль harness. После правил пользователя — запреты профиля
     * кладутся в конец набора. */
    apply_session_profile();

    /* И3.6: доверенные сетевые хосты для curl/wget в bash.
     * Штатно доверен только localhost (задан в конструкторе политики),
     * сюда добавляются адреса сайта из настроек: их плагин и так
     * считает своими и сам по ним ходит при проверке и health check.
     * Доверять произвольный хост по умолчанию нельзя — тогда список
     * разрешённых хостов ничего не разрешает. */
    {
        std::vector<std::string> hosts;
        if (!state_.wp_local_url.empty()) hosts.push_back(state_.wp_local_url);
        if (!state_.wp_site_url.empty()) hosts.push_back(state_.wp_site_url);
        security::trust_command_hosts(hosts);
    }
}

/* И9.7: профиль harness → сессия. Разбор, таймаут, команды, запреты.
 *
 * Что делает и что НЕ делает — по одному правилу: поле применяется, если
 * у плагина есть место, где его применение имеет смысл. Отсюда и список
 * в core/harness_profile.h: temperature/max_tokens ждут И11.14 (D23),
 * model/allowed_extensions/rag_enabled применять нечем.
 *
 * ПОЧЕМУ ЗДЕСЬ, А НЕ В ИНИЦИАЛИЗАТОРЕ ПРОФИЛЯ. Инициализация читала бы
 * файл и молчала; здесь у профиля есть место для ПРИЧИНЫ (profile_error),
 * а профиль, который не применился, обязан быть виден — иначе человек
 * написал бы «secure_audit» и ходил бы с правами обычной сессии, ничего
 * об этом не подозревая.
 *
 * ПОВТОРНЫЙ ВЫЗОВ ИДЕМПОТЕНТЕН. Именно поэтому у политики команд есть
 * reset_allowed_binaries(), а запреты разрешений кладутся по сигнатуре
 * (список ключей): load_settings зовётся на каждом init, и без сброса
 * смена профиля оставила бы границу прежнего. */
void Engine::apply_session_profile() {
    std::string name;
    std::string dir;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        name = state_.profile_name;
        dir = state_.profiles_dir;
    }

    /* Даже без профиля границу команды надо вернуть к дефолту: иначе
     * снятый профиль (или смена на другой) оставил бы прежнее сужение. */
    command_policy().reset_allowed_binaries();

    if (name.empty()) {
        /* Прежние запреты профиля снимаются даже когда профиля больше
         * нет: человек убрал настройку, и его «всегда» из ответа на
         * вопрос не должен упираться в запрет, которого он уже отменил. */
        permissions_.apply_profile_rules("", "", {});
        std::lock_guard<std::mutex> lk(state_.mtx);
        state_.has_profile = false;
        state_.profile = harness::Profile();
        state_.profile_error.clear();
        /* Таймаут: настройки не было, профиля нет — дефолт плагина. */
        if (state_.llm_timeout_ms <= 0) state_.llm_timeout_ms = 120000;
        /* Лимиты: без профиля — дефолты из limits.h. */
        state_.limit_max_steps = 20;
        state_.limit_session_budget_chars = 120000;
        state_.limit_max_tool_output_bytes = 20000;
        state_.limit_shell_timeout_sec = 120;
        state_.limit_min_final_answer_len = 300;
        state_.limit_compaction_buffer_tokens = 20000;
        state_.limit_prune_protect_tokens = 40000;
        state_.limit_prune_minimum_tokens = 20000;
        state_.limit_max_preserve_recent_tokens = 15000;
        state_.limit_max_output_bytes = 50 * 1024;
        state_.limit_max_output_lines = 2000;
        return;
    }

    harness::Profile profile;
    std::string why;
    if (!harness::load_profile(dir, name, &profile, &why)) {
        /* Профиль не применился — значит, прежние его запреты тоже не
         * должны остаться в силе: иначе сессия была бы ограничена
         * настройкой, которой человек больше не задавал. */
        permissions_.apply_profile_rules("", "", {});
        std::lock_guard<std::mutex> lk(state_.mtx);
        state_.has_profile = false;
        state_.profile = harness::Profile();
        state_.profile_error = why;
        if (state_.llm_timeout_ms <= 0) state_.llm_timeout_ms = 120000;
        state_.limit_max_steps = 20;
        state_.limit_session_budget_chars = 120000;
        state_.limit_max_tool_output_bytes = 20000;
        state_.limit_shell_timeout_sec = 120;
        state_.limit_min_final_answer_len = 300;
        state_.limit_compaction_buffer_tokens = 20000;
        state_.limit_prune_protect_tokens = 40000;
        state_.limit_prune_minimum_tokens = 20000;
        state_.limit_max_preserve_recent_tokens = 15000;
        state_.limit_max_output_bytes = 50 * 1024;
        state_.limit_max_output_lines = 2000;
        std::cout << "[wp_coder] профиль harness: " << why << std::endl;
        return;
    }

    /* Таймаут профиля — только если настройка не задана (см. load_settings):
     * явная настройка человека важнее значения из файла. */
    std::string cmd_why;
    std::string keys_why;
    const std::vector<std::string> denied = harness::denied_keys(
        profile.tools_policy, ToolsRegistry::instance().defs(), &keys_why);
    if (!keys_why.empty()) {
        /* tools_policy пустой в файле — это не ошибка разбора: поле
         * необязательное, и профиль без него просто ничего не сужает.
         * Неизвестное значение parse_profile уже отверг. */
        std::cout << "[wp_coder] профиль harness " << profile.name << ": "
                  << keys_why << std::endl;
    }
    if (!harness::apply_allowed_commands(command_policy(),
                                         profile.allowed_commands, &cmd_why)) {
        std::cout << "[wp_coder] профиль harness " << profile.name
                  << ": команды не применены — " << cmd_why << std::endl;
    }

    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        state_.has_profile = true;
        state_.profile = profile;
        state_.profile_error.clear();
        /* Таймаут профиля — только если настройка не задана. Проверка идёт
         * по СЫРОЙ строке настройки, а не по разобранному числу: «0» и мусор
         * — это тоже «человек написал», и молча заменить их значением
         * профиля значило бы стереть его опечатку вместо того, чтобы её
         * показать. Мусор и ноль разбираются в дефолт в load_settings. */
        if (profile.has_timeout_ms && state_.llm_timeout_setting.empty()) {
            state_.llm_timeout_ms = profile.timeout_ms;
        }
        if (profile.has_max_steps) {
            state_.limit_max_steps = profile.max_steps;
            /* Явная настройка человека важнее профиля. */
            if (!state_.has_max_steps_setting)
                state_.max_steps = profile.max_steps;
        }
        if (profile.has_session_budget_chars) {
            state_.limit_session_budget_chars = profile.session_budget_chars;
            if (!state_.has_session_budget_setting)
                state_.session_budget =
                    static_cast<size_t>(profile.session_budget_chars);
        }
        if (profile.has_max_tool_output_bytes) state_.limit_max_tool_output_bytes = profile.max_tool_output_bytes;
        if (profile.has_shell_timeout_sec) state_.limit_shell_timeout_sec = profile.shell_timeout_sec;
        if (profile.has_min_final_answer_len) state_.limit_min_final_answer_len = profile.min_final_answer_len;
        if (profile.has_compaction_buffer_tokens) state_.limit_compaction_buffer_tokens = profile.compaction_buffer_tokens;
        if (profile.has_prune_protect_tokens) state_.limit_prune_protect_tokens = profile.prune_protect_tokens;
        if (profile.has_prune_minimum_tokens) state_.limit_prune_minimum_tokens = profile.prune_minimum_tokens;
        if (profile.has_max_preserve_recent_tokens) state_.limit_max_preserve_recent_tokens = profile.max_preserve_recent_tokens;
        if (profile.has_max_output_bytes) state_.limit_max_output_bytes = profile.max_output_bytes;
        if (profile.has_max_output_lines) state_.limit_max_output_lines = profile.max_output_lines;
        if (state_.llm_timeout_ms <= 0) state_.llm_timeout_ms = 120000;
    }

    /* Профильные лимиты компакшна — в конфиг, который читает цикл.
     * Раньше limit_* выставлялись и НИКТО их не читал: профиль
     * «max_preserve_recent_tokens» был файлом с красивым числом. */
    state_.compaction_config.buffer_tokens =
        static_cast<long long>(state_.limit_compaction_buffer_tokens);
    state_.compaction_config.prune_protect_tokens =
        static_cast<long long>(state_.limit_prune_protect_tokens);
    state_.compaction_config.prune_minimum_tokens =
        static_cast<long long>(state_.limit_prune_minimum_tokens);
    state_.compaction_config.max_preserve_recent_tokens =
        static_cast<long long>(state_.limit_max_preserve_recent_tokens);

    /* Запреты — в конец набора правил, поэтому перекрывают правила
     * пользователя (last match wins, core/permission.h). Человеку при этом
     * остаётся последнее слово: его ответ «всегда» кладётся правилом
     * ПОЗЖЕ (PermissionEngine::approve) и потому побеждает. Профиль —
     * это поза по умолчанию, а не запрет на запрет.
     *
     * apply_profile_rules, а не add_rule в цикле: он ПЕРЕСБИРАЕТ свои
     * правила вместо добавления, иначе повторный init копил бы копии, а
     * смена профиля не отпустила бы то, что сужал прежний. */
    permissions_.apply_profile_rules(profile.name, profile.tools_policy, denied);
    if (!denied.empty()) {
        std::cout << "[wp_coder] профиль harness " << profile.name
                  << ": запрещено " << denied.size() << " ключей инструментов ("
                  << profile.tools_policy << ")" << std::endl;
    }
    for (const std::string& k : profile.unknown_keys) {
        std::cout << "[wp_coder] профиль harness " << profile.name
                  << ": поле «" << k << "» плагину неизвестно" << std::endl;
    }

    /* Набор видимых инструментов мог измениться. */
    invalidate_prompt_cache();
}

void Engine::set_profiles_bundled_dir(std::string dir) {
    std::lock_guard<std::mutex> lk(state_.mtx);
    state_.profiles_bundled_dir = std::move(dir);
}

std::shared_ptr<const harness::Profile> Engine::profile_for_agent(
    const std::string& agent_profile_name, std::string* why) const {
    if (why) why->clear();
    if (agent_profile_name.empty()) return nullptr;
    std::string dir;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        dir = state_.profiles_dir;
    }
    harness::Profile p;
    std::string reason;
    if (!harness::load_profile(dir, agent_profile_name, &p, &reason)) {
        if (why) *why = reason;
        return nullptr;
    }
    return std::make_shared<const harness::Profile>(std::move(p));
}

bool Engine::session_profile(harness::Profile* out, std::string* error) const {
    std::lock_guard<std::mutex> lk(state_.mtx);
    if (out) *out = state_.profile;
    if (error) *error = state_.profile_error;
    return state_.has_profile;
}

void Engine::save_settings() {
    setting_set(cb_, "wp_coder.project_dir", state_.project_dir);
    setting_set(cb_, "wp_coder.php_bin", state_.php_bin);
    setting_set(cb_, "wp_coder.site_url", state_.wp_site_url);
    setting_set(cb_, "wp_coder.app_user", state_.wp_app_user);
    setting_set(cb_, "wp_coder.app_password", state_.wp_app_password);
    setting_set(cb_, "wp_coder.deploy_proto", state_.deploy_proto);
    setting_set(cb_, "wp_coder.deploy_host", state_.deploy_host);
    setting_set(cb_, "wp_coder.deploy_user", state_.deploy_user);
    setting_set(cb_, "wp_coder.deploy_pass", state_.deploy_pass);
    setting_set(cb_, "wp_coder.deploy_port", state_.deploy_port);
    setting_set(cb_, "wp_coder.deploy_remote_dir", state_.deploy_remote_dir);
    setting_set(cb_, "wp_coder.local_url", state_.wp_local_url);
    setting_set(cb_, "wp_coder.agent_system_prompt", state_.agent_system_prompt);
    setting_set(cb_, "wp_coder.prompt_override_mode",
                state_.prompt_override_replace ? "replace" : "append");
    setting_set(cb_, "wp_coder.active_module", state_.active_module);
    setting_set(cb_, "wp_coder.continue_conversation", state_.continue_conversation ? "true" : "false");
    setting_set(cb_, "wp_coder.llm_timeout_ms", std::to_string(state_.llm_timeout_ms));
    setting_set(cb_, "wp_coder.max_steps", std::to_string(state_.max_steps));
    setting_set(cb_, "wp_coder.session_budget", std::to_string(state_.session_budget));
    /* Навыки — часть той же настройки профиля: модуль и точечный выбор
     * сохраняются вместе, иначе после перезапуска set_module() вернул бы
     * набор по модулю и стёр ручную правку. */
    save_skills_settings();
}

void Engine::apply_saved_skills() {
    SkillsManager& sm = SkillsManager::instance();
    std::string module;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        module = state_.active_module;
    }

    const std::string saved = setting_get(cb_, "wp_coder.active_skills", "");
    const std::string saved_module =
        setting_get(cb_, "wp_coder.skills_module", "");

    /* Набор, сохранённый для ДРУГОГО модуля, не применяется: имена
     * навыков глобальны (все модули загружены), и WP-навык нашёлся бы в
     * Python-проекте — ровно та ошибка, из-за которой выбор ломался. */
    if (!saved.empty() && (saved_module.empty() || saved_module == module)) {
        if (saved == kNoSkills) {
            sm.set_active({});
            return;
        }
        std::vector<std::string> names;
        for (const std::string& n : split_skill_names(saved)) {
            const Skill* sk = sm.find(n);
            if (!sk) continue;
            /* Навык чужого модуля не активируем, даже если он есть в
             * глобальном списке: все модули загружены, и WP-навык
             * «нашёлся» бы в Python-проекте. */
            if (!sk->module_name.empty() && sk->module_name != module) {
                continue;
            }
            names.push_back(n);
        }
        if (!names.empty()) {
            sm.set_active(names);
            return;
        }
    }

    if (!module.empty()) sm.set_module(module);
    else sm.refresh_active();
}

void Engine::save_skills_settings() {
    std::string module;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        module = state_.active_module;
    }
    setting_set(cb_, "wp_coder.skills_module", module);
    setting_set(cb_, "wp_coder.active_skills",
                join_skill_names(SkillsManager::instance().active_skills()));
}

/* ======================================================================
 * run_task — разбит на компоненты (Фаза D1)
 * goto устранен: cleanup вынесен в lambda.
 * ====================================================================== */

void reset_task_metrics(EngineState& state) {
    /* Метрики задачи обнуляются на каждом запуске, иначе панель показывала
     * бы метрики ПРОШЛОЙ задачи: счётчики, скорость, число шагов.
     *
     * Отдельная функция, а не строки внутри run_task (И6.8): run_task
     * достижим только через worker синглона, и тест на нём зависает на
     * общей очереди предыдущего теста — то есть проверял бы не своё.
     * Здесь правило видно и его можно проверить, не запуская агента.
     *
     * Лок НЕ берётся: вызывающий (run_task) уже держит state_.mtx, а он
     * нерекурсивный и общий с UI — тот же класс, что в permission_outcome.
     *
     * И7.2: сюда же — измерение контекста. Оно относится к ПОСЛЕДНЕМУ
     * запросу, а тот сделан был другой историей; оставить его — значит
     * показать в панели «измерено 40 000 токенов» для пустой истории, а
     * компакшн позже сравнил бы чужое измерение с новой историей. До
     * первого хода задачи работает оценка chars/4. */
    state.llm_total_time = 0;
    state.total_prompt_tokens = 0;
    state.total_completion_tokens = 0;
    /* И11.9: сбрасываются ВСЕ пять, а не два. Забытый здесь счётчик
     * кэша жил бы в панели следующей задачи как «дешёвый запрос, который
     * тот агент не делал» — и заметить это можно было бы только
     * сравнением с журналом. */
    state.total_reasoning_tokens = 0;
    state.total_cache_read_tokens = 0;
    state.total_cache_write_tokens = 0;
    state.last_tokens_per_second = 0;
    /* И11.9: сбрасывается вместе со скоростью — иначе флаг оценки от
     * прошлой задачи пометил бы оценкой скорость следующей, измеренную
     * по-настоящему (шапка engine.h, поле `tokens_estimated`). */
    state.tokens_estimated = false;
    /* Живой шаг тоже сбрасывается: иначе панель следующей задачи
     * показала бы «скорость по стриму» от предыдущей, ещё до первого
     * запроса. */
    state.stream_step_timing = false;
    state.stream_step_chars = 0;
    state.steps = 0;
    state.measured_input_tokens = 0;
}

void apply_task_speed(EngineState& state, const std::string& response,
                      double llm_seconds) {
    /* Итоговая скорость задачи (И11.9).
     *
     * Когда провайдер не прислал usage, выходных токенов у задачи нет, и
     * вместо них подставляется ОЦЕНКА chars/4. Число после подстановки от
     * измеренного неотличимо, поэтому рядом ставится флаг: панель токенов
     * обязана сказать словами, что это оценка, а не измерение (token_panel.h,
     * п. 5). Пока флага не было, панель показала бы «42 ток/с» тем же
     * шрифтом, что и честную скорость.
     *
     * Отдельная функция — по той же причине, что и `reset_task_metrics`:
     * из лямбды `cleanup()` её не достать, а единственный писатель флага,
     * не покрытый проверкой, — это ровно тот дефект, который искала
     * мутация «флаг оценки не ставится» (выжила, разобрана в журнале).
     *
     * Лок НЕ берётся: вызывающий уже держит `state_.mtx`. */
    int comp_tokens = state.total_completion_tokens;
    state.tokens_estimated = false;
    if (comp_tokens <= 0 && !response.empty()) {
        comp_tokens = std::max(1, static_cast<int>(response.size() / 4));
        state.tokens_estimated = true;
    }
    state.last_tokens_generated = comp_tokens;
    state.last_tokens_per_second =
        (llm_seconds > 0.0) ? (double)comp_tokens / llm_seconds : 0.0;
}

void Engine::run_task(std::string task) {
    task = text::sanitize_utf8(task);
    auto start_time = std::chrono::steady_clock::now();
    std::string full_response;

    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        state_.state = AgentState::Planning;
        state_.last_response.clear();
        state_.response_ready = false;
        state_.abort_requested.store(false);
        /* И6.7: свой токен на ход — см. комментарий в submit(). */
        state_.turn_abort = std::make_shared<AbortToken>();
        /* И6.8: исход сбрасывается на каждый ход, иначе «стоп» прошлой
         * задачи окрашивал бы новую как прерванную. */
        state_.outcome = TaskOutcome::None;
        state_.outcome_reason.clear();
        reset_task_metrics(state_);
        if (state_.session.empty())
            state_.session.push_back(Message::user(task));
        std::cerr << "[wp_coder] run_task: session_msgs=" << state_.session.size()
                  << " continue=" << state_.continue_conversation << std::endl;
    }
    push_event(AgentEvent::Status, "Задача: " + task);

    /* Lambda-очистка — аналог блока done:, вызывается всегда. */
    auto cleanup = [&]() {
        {
            std::lock_guard<std::mutex> lk(state_.mtx);

            /* allow_once: убираем одноразовое разрешение после задачи. */
            if (!state_.once_path.empty()) {
                auto& v = state_.allowed_external_paths;
                auto it = std::find(v.begin(), v.end(), state_.once_path);
                if (it != v.end()) v.erase(it);
                state_.once_path.clear();
            }

            /* И6.8: итоговое состояние выводится из записанного исхода, а
             * не вычисляется здесь заново. Пока исход не задан, задача
             * считается не начатой: иначе ранний выход (LLM не подключён,
             * пустой ход) попадал бы в Done, то есть неудача выглядела бы
             * как успех. */
            state_.state = terminal_state_for(state_.outcome);

            state_.last_response = full_response.empty() ? "(пустой ответ)" : full_response;

            auto end_time = std::chrono::steady_clock::now();
            auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time);
            state_.last_response_time = duration.count() / 1000.0;

            int comp_tokens = state_.total_completion_tokens;
            double llm_t = state_.llm_total_time;
            /* И11.9: подстановка оценки и её опознание — в отдельной функции
             * `apply_task_speed` (рядом, она вынесена по той же причине,
             * что и reset_task_metrics: из cleanup() не достать). */
            apply_task_speed(state_, full_response, llm_t);

            state_.response_ready = true;
        }
        state_.response_cv.notify_all();
        /* Resume (5.2): сохраняем диалог после каждой задачи —
         * при следующем запуске можно продолжить. */
        save_session();
    };

    if (!cb_.llm_is_connected || !cb_.llm_is_connected()) {
        {
            std::lock_guard<std::mutex> lk(state_.mtx);
            /* И6.8: это сбой, а не успех. Раньше здесь был AgentState::Done,
             * и список последних задач показывал выполненную задачу, которой
             * не было. */
            state_.outcome = TaskOutcome::Failed;
            state_.outcome_reason = "LLM не подключён";
        }
        push_event(AgentEvent::Error, "[ошибка] LLM не подключён");
        full_response = "[ошибка] LLM не подключён";
        cleanup();
        return;
    }
    std::cerr << "[wp_coder] run_task: LLM connected, starting plan+loop" << std::endl;

    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        state_.last_agent_task = task;
    }

    {
        std::string sys = build_system_prompt();
        std::cerr << "[wp_coder] run_task: system prompt built, len="
                  << sys.size() << std::endl;

        /* D1: Фаза B1 — планирование (если включен). */
        Planner planner(state_, cb_, [this](AgentEvent::Kind k, const std::string& text) {
            push_event(k, text);
        });
        std::cerr << "[wp_coder] run_task: calling planner.plan()..." << std::endl;
        planner.plan(sys);
        std::cerr << "[wp_coder] run_task: planner.plan() done" << std::endl;

        /* FSM: план готов (или пропущен) — переходим к исполнению. */
        {
            std::lock_guard<std::mutex> lk(state_.mtx);
            state_.state = AgentState::Executing;
        }

        /* D1: Фаза C — основной ReAct-цикл через AgentLoop. */
        AgentLoop agent_loop(state_, cb_, [this](AgentEvent::Kind k, const std::string& text) {
            push_event(k, text);
        });
        std::cerr << "[wp_coder] run_task: calling agent_loop.run()..." << std::endl;
        const bool loop_ok = agent_loop.run(sys, full_response);
        std::cerr << "[wp_coder] run_task: agent_loop.run() done, ok=" << loop_ok
                  << std::endl;

        /*
         * И6.8: исход выводится ЗДЕСЬ, из того, что вернул цикл.
         *
         * Раньше terminus брался из abort_requested, и любой сбой
         * (провайдер не ответил, пустой ход) попадал в Done — то есть в
         * списке последних задач стояла «выполненная» задача, которой не
         * было, а модель повторяла бы тот же запрос, не понимая, что он
         * не сработал.
         */
        {
            std::lock_guard<std::mutex> lk(state_.mtx);
            if (state_.outcome == TaskOutcome::None) {
                if (state_.abort_requested.load()) {
                    state_.outcome = TaskOutcome::Aborted;
                    state_.outcome_reason = "прервано пользователем";
                } else if (loop_ok) {
                    state_.outcome = TaskOutcome::Completed;
                } else {
                    state_.outcome = TaskOutcome::Failed;
                    state_.outcome_reason = "ход агента не состоялся";
                }
            }
        }
    }

    cleanup();
}

/* ======================================================================
 * worker_main
 * ====================================================================== */

void Engine::worker_main() {
    for (;;) {
        std::string task;
        {
            std::unique_lock<std::mutex> lk(state_.mtx);
            state_.cv.wait(lk, [this] {
                return state_.shutting_down || !state_.inbox.empty();
            });
            if (state_.shutting_down) break;
            task = std::move(state_.inbox.front());
            state_.inbox.pop();
        }
        std::cerr << "[wp_coder] worker: picked up task, len=" << task.size() << std::endl;
        run_task(task);
        std::cerr << "[wp_coder] worker: run_task done" << std::endl;
        /* И8.14: ход закончился — выполняем то, что он поставил в фон, и
         * доставляем результаты. Здесь, а не в потоке фоновой задачи:
         * область выполнения одна на весь движок, и второй поток отдал бы
         * родителю enforcement по правилам ребёнка (обоснование — в
         * core/subagent.h). */
        deliver_background_tasks();
    }
}

/* И8.14: разбор очереди фоновых задач и доставка результатов.
 *
 * Результат доставить — значит начать ход: родительский ход к этому
 * моменту закончился, а результат лежит в сессии сообщением, которое
 * без хода никто не прочитает. Такой ход стоит денег, и его никто не
 * заказывал, поэтому цепочка ограничена (limits::kBackgroundTurnLimit), а
 * сбрасывает её любой запрос человека (submit). */
void Engine::deliver_background_tasks() {
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        if (state_.shutting_down) return;
    }
    /* Возвращает false, если задач не было или их остановил пользователь
     * (см. run_background_tasks) — оба случая означают, что читать в
     * ходе нечего. */
    if (!run_background_tasks(*this)) return;

    bool over_limit = false;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        over_limit = state_.background_turns >= limits::kBackgroundTurnLimit;
        if (!over_limit) ++state_.background_turns;
    }
    if (over_limit) {
        push_event(AgentEvent::Status,
                   "Результаты фоновых задач в диалоге, но автоматический ход "
                   "не начат: предел цепочки — " +
                       std::to_string(limits::kBackgroundTurnLimit) +
                       ". Скажите, что с ними делать.");
        return;
    }
    /* Текст задачи — короткая подпись для события и last_agent_task: сами
     * результаты лежат в сессии отдельным сообщением, и повторять их в
     * подписи значило бы показать пользователю дважды. */
    run_task("Фоновые задачи завершены — их результаты в диалоге. "
             "Разберись с ними и продолжи задачу.");
}

void Engine::trim_history_if_needed() {
    /* Снаружи лока НЕ держим: захват state_.mtx — внутри. Именно из-за
     * внешнего лока в AgentLoop раньше был дедлок (D1).
     *
     * keep_recent — текущий и предыдущий ход: их результаты нужны модели,
     * чтобы не читать те же файлы заново. Ход может быть продлён на
     * max_steps (И5.9), поэтому защищаем два бюджета, а не один.
     * Раньше защищался только последний ход, и на старте следующего хода
     * всё прочитанное оказывалось заглушкой. */
    std::lock_guard<std::mutex> lk(state_.mtx);
    const size_t keep_recent =
        state_.max_steps > 0
            ? static_cast<size_t>(state_.max_steps) * 2 + 4
            : 44;
    /* Бюджет сессии — И14.3/И14.7: масштабируется от реального окна модели.
     * Окно неизвестно (0) ИЛИ модель локальная → прежнее значение
     * (state_.session_budget). У облачной модели с известным окном бюджет
     * считается от токенов окна, а не от фиксированных 120000 символов. */
    const size_t budget = limits::session_budget_chars_for(
        state_.model_limits.context, state_.session_budget,
        state_.host_model_kind == "cloud");
    compress_history(state_.session, budget, keep_recent);
}

/* ======================================================================
 * Автосжатие по порогу окна (И7.10)
 * ====================================================================== */

namespace {

/* Снимок того, что нужно решению, и без лока: дальше идёт запрос к
 * модели, а держать state_.mtx на всё время сжатия нельзя (D1). */
struct CompactionSnapshot {
    compaction::ModelLimits limits;
    compaction::CompactionConfig cfg;
    size_t budget = 0;
    long long measured = 0;
    std::vector<Message> history;
};

} // namespace

void Engine::compact_history_if_needed(const compaction::SummaryTurn& turn) {
    CompactionSnapshot snap;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        snap.limits = state_.model_limits;
        snap.cfg = state_.compaction_config;
        snap.budget = state_.session_budget;
        snap.measured = state_.measured_input_tokens;
        snap.history = state_.session;
    }
    if (snap.history.empty()) return;

    /* Записать историю обратно. reset_measured обязателен после сводки:
     * измеренные токены относятся к ПРЕЖНЕЙ истории, и без сброса
     * переполнение объявлялось бы снова и снова, то есть агент сжимал бы
     * историю на каждом шаге, платя за запрос к модели. Молчаливое
     * повторение дороже всего: выглядело бы как «сжатие не помогает». */
    const auto commit = [this](std::vector<Message> next, bool reset_measured) {
        std::lock_guard<std::mutex> lk(state_.mtx);
        state_.session = std::move(next);
        if (reset_measured) state_.measured_input_tokens = 0;
    };

    /* 1. Прореживание вывода (И7.9). Дёшево, без запроса к модели, и
     *    часто одного этого хватает: окно переполнено старыми
     *    результатами grep, а не содержанием разговора. */
    bool pruned = false;
    if (snap.cfg.prune) {
        const std::vector<MessagePart*> parts =
            compaction::prune_candidates(snap.history, snap.cfg);
        if (!parts.empty()) {
            for (MessagePart* p : parts) p->clear_output();
            pruned = true;
            push_event(AgentEvent::Status,
                "Прореживаю вывод старых инструментов: " +
                 std::to_string(parts.size()) + " вызов.");
        }
    }

    /* 2. Переполнение ли окна. Число — измеренное провайдером, если оно
     *    есть, иначе оценка (И7.2); лимиты неизвестны → переполнения
     *    нет, и сжатие не запускается ни при каких символах. */
    const long long used =
        compaction::context_usage(snap.measured, snap.history).tokens;
    if (!compaction::is_overflow(snap.limits, snap.cfg, used)) {
        /* Окно цело, но локальный бюджет символов никуда не делся: он
         * ограничивает файл сессии, а не модель. Сжатие здесь стоило бы
         * запроса к модели ради того, чего модель не заметит, поэтому
         * работает только аварийная обрезка. */
        if (pruned) commit(std::move(snap.history), false);
        if (model_history_chars(snap.history) > snap.budget) {
            trim_history_if_needed();
        }
        return;
    }

    push_event(AgentEvent::Status,
        "Контекст переполнен (" + std::to_string(used) + " токенов) — "
        "составляю сводку истории.");

    const compaction::Selection sel =
        compaction::select_to_compact(snap.history, snap.limits, snap.cfg);
    const compaction::CompactionResult r =
        compaction::summarize(sel.head, turn);

    if (r.outcome != compaction::CompactionOutcome::Continue) {
        /* Сводка не вышла — пользователю говорится ПОЧЕМУ, иначе обрезка
         * выглядела бы капризом: сообщения исчезают, а человек не знает,
         * что сломалось. */
        push_event(AgentEvent::Status,
            "Сводка не получилась (" + r.reason +
            "). Обрезаю вывод по строкам — работа после этого будет "
            "потеряна частично.");
        if (pruned) commit(std::move(snap.history), false);
        trim_history_if_needed();
        return;
    }

    const size_t was = snap.history.size();
    std::vector<Message> next =
        compaction::compacted_history(sel, r.summary, snap.cfg);
    commit(std::move(next), true);
    save_session();

    push_event(AgentEvent::Status,
        "Сводка готова: " + std::to_string(was - sel.tail.size()) +
        " сообщений свёрнуто, в истории осталось " +
        std::to_string(sel.tail.size() + 2) + ".");

    /* 3. Локальный бюджет символов. Сводка может не уложиться в него
     *    сама по себе (например, сводщик ответил длиннее ожидаемого), и
     *    тогда без аварийной обрезки файл сессии продолжит расти. */
    std::vector<Message> current;
    {
        std::lock_guard<std::mutex> lk(state_.mtx);
        current = state_.session;
    }
    if (model_history_chars(current) > snap.budget) {
        push_event(AgentEvent::Status,
            "Сводка не поместилась в локальный бюджет — обрезаю по строкам.");
        trim_history_if_needed();
    }
}

/* ======================================================================
 * Тестовый метод trim_session_test (для unit-тестов).
 * ====================================================================== */

void Engine::trim_session_test() {
    std::lock_guard<std::mutex> lk(state_.mtx);
    compress_history(state_.session, state_.session_budget);
}

/* ======================================================================
 * Парсинг вызова инструмента перенесён в core/tool_protocol.{h,cpp} (Фаза D2).
 * В Engine остались тонкие алиасы Engine::extract_action / Engine::parse_action.
 * ====================================================================== */

/* ======================================================================
 * Предложенные правки
 * ====================================================================== */

} // namespace coder

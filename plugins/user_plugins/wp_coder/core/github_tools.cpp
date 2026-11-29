#include "github_tools.h"
#include "tool.h"
#include "tools_registry.h"
#include "engine.h"
#include "shell.h"

#include <string>

namespace coder {

namespace {

std::string arg_str(const json::JsonValue& a, const char* key) {
    return a.get_string(key);
}

int arg_int(const json::JsonValue& a, const char* key) {
    return static_cast<int>(a.get_int(key, 0));
}

bool arg_bool(const json::JsonValue& a, const char* key, bool def = false) {
    return a.get_bool(key, def);
}

ToolOutput out(std::string title, std::string text) {
    ToolOutput o;
    o.title = std::move(title);
    o.output = std::move(text);
    return o;
}

/* gh печатает «not found» / «не найдена» в разных локалях и оболочках.
 * Отдельная проверка нужна, чтобы модель получила инструкцию, а не
 * невнятное «gh: not found» посреди другой диагностики. */
bool gh_missing(const std::string& s) {
    return s.find("not found") != std::string::npos ||
           s.find("command not found") != std::string::npos ||
           s.find("не найдена") != std::string::npos ||
           s.find("No such file") != std::string::npos;
}

/* Единая точка вызова gh.
 *
 * Сообщение при отсутствии gh объясняет, почему одного SSH-ключа мало:
 * SSH умеет push в СУЩЕСТВУЮЩИЙ репозиторий, но создать новый через него
 * нельзя — для этого нужен API-токен, который хранит сам gh. */
std::string gh_run(const std::string& args, unsigned timeout = 60) {
    std::string r = shell::run_capture("gh " + args, timeout);
    if (gh_missing(r)) {
        return "[github] gh CLI не найден. Установи и войди один раз:\n"
               "  sudo apt install gh\n"
               "  gh auth login\n"
               "SSH-ключа достаточно для git push/pull в существующий"
               " репозиторий, но создать НОВЫЙ репозиторий через SSH нельзя.";
    }
    if (r.size() > 12000) r = shell::cap(r, 12000);
    return r.empty() ? std::string("[github: пустой ответ]") : r;
}

std::string q(const std::string& s) { return shell::shell_quote(s); }

/* Ограничение на список: каталог gh по умолчанию огромный, а вывод
 * уходит в промпт. Верхняя граница — не вежливость, а защита контекста. */
int clamp_limit(int n) {
    if (n <= 0) return 20;
    return n > 100 ? 100 : n;
}

std::string repo_flag(const json::JsonValue& a) {
    const std::string repo = arg_str(a, "repo");
    return repo.empty() ? std::string() : " --repo " + q(repo);
}

/* --- Чтение (безопасно в Research) --- */
std::string do_read(const std::string& action, const json::JsonValue& a) {
    const int limit = clamp_limit(arg_int(a, "limit"));
    const std::string rflag = repo_flag(a);
    const std::string limit_arg = " --limit " + std::to_string(limit);

    if (action == "auth_status") {
        return gh_run("auth status");
    }
    if (action == "repo_list") {
        const std::string owner = arg_str(a, "owner");
        const std::string target = owner.empty() ? std::string() : " " + q(owner);
        return gh_run("repo list" + target + limit_arg +
                      " --json name,visibility,updatedAt,url");
    }
    if (action == "repo_view") {
        const std::string repo = arg_str(a, "repo");
        if (repo.empty()) return "[ошибка] укажи repo (owner/name)";
        return gh_run("repo view " + q(repo) +
                      " --json name,description,url,defaultBranchRef,visibility");
    }
    if (action == "pr_list") {
        return gh_run("pr list" + rflag + limit_arg +
                      " --json number,title,state,headRefName,url");
    }
    if (action == "pr_view") {
        const int number = arg_int(a, "number");
        if (number <= 0) return "[ошибка] укажи number (номер PR)";
        return gh_run("pr view " + std::to_string(number) + rflag +
                      " --json number,title,state,body,headRefName,baseRefName,url");
    }
    if (action == "issue_list") {
        return gh_run("issue list" + rflag + limit_arg +
                      " --json number,title,state,url");
    }
    if (action == "run_list") {
        return gh_run("run list" + rflag + limit_arg +
                      " --json databaseId,name,status,conclusion,headBranch,url");
    }
    return "[github] неизвестное действие: " + action;
}

/* --- Изменения (подтверждение на каждый вызов) --- */
std::string do_write(const std::string& action, const json::JsonValue& a,
                     const std::string& dir) {
    const std::string rflag = repo_flag(a);

    if (action == "repo_create") {
        const std::string name = arg_str(a, "name");
        if (name.empty()) return "[ошибка] укажи name (имя нового репозитория)";
        std::string args = "repo create " + q(name);
        args += arg_bool(a, "private") ? " --private" : " --public";
        const std::string desc = arg_str(a, "description");
        if (!desc.empty()) args += " --description " + q(desc);
        /* Новый независимый проект: берём текущий каталог проекта, ставим
         * remote origin и пушим. Без --source gh работал бы в cwd плагина,
         * а cwd — не проект пользователя. */
        if (!dir.empty()) {
            args += " --source " + q(dir) + " --remote origin --push";
        }
        return gh_run(args, 180);
    }
    if (action == "pr_create") {
        const std::string title = arg_str(a, "title");
        if (title.empty()) return "[ошибка] укажи title";
        /* body передаём ВСЕГДА (даже пустым): без --body gh открыл бы
         * редактор и повис бы — у плагина нет интерактивного терминала. */
        std::string args = "pr create" + rflag + " --title " + q(title) +
                           " --body " + q(arg_str(a, "body"));
        const std::string base = arg_str(a, "base");
        if (!base.empty()) args += " --base " + q(base);
        const std::string head = arg_str(a, "head");
        if (!head.empty()) args += " --head " + q(head);
        return gh_run(args, 120);
    }
    if (action == "issue_create") {
        const std::string title = arg_str(a, "title");
        if (title.empty()) return "[ошибка] укажи title";
        std::string args = "issue create" + rflag + " --title " + q(title) +
                           " --body " + q(arg_str(a, "body"));
        return gh_run(args, 120);
    }
    if (action == "release_create") {
        const std::string tag = arg_str(a, "tag");
        if (tag.empty()) return "[ошибка] укажи tag";
        std::string args = "release create " + q(tag) + rflag;
        const std::string title = arg_str(a, "title");
        if (!title.empty()) args += " --title " + q(title);
        args += " --notes " + q(arg_str(a, "body"));
        return gh_run(args, 120);
    }
    return "[github] неизвестное действие: " + action;
}

const std::vector<std::string>& read_actions() {
    static const std::vector<std::string> v = {
        "auth_status", "repo_list", "repo_view", "pr_list",
        "pr_view", "issue_list", "run_list"};
    return v;
}

const std::vector<std::string>& write_actions() {
    static const std::vector<std::string> v = {
        "repo_create", "pr_create", "issue_create", "release_create"};
    return v;
}

} // anonymous namespace

void register_github_tools() {
    auto& reg = ToolsRegistry::instance();

    /* Чтение GitHub. READ_ONLY + NETWORK: в режиме Research разрешено,
     * потому что ничего не меняет. */
    {
        ToolDef def;
        def.name = "github";
        def.description =
            "Чтение GitHub через gh CLI: auth_status, repo_list, repo_view,"
            " pr_list, pr_view, issue_list, run_list";
        def.flags = TF_READ_ONLY | TF_EXECUTES | TF_NETWORK;
        def.permission_key = "read";
        SchemaBuilder b;
        b.string_enum("action", "что прочитать", read_actions())
         .str("repo", "owner/name (для pr_*/issue_*/repo_view)")
         .str("owner", "владелец для repo_list; пусто = свой аккаунт")
         .integer_range("number", "номер PR (для pr_view)", 1, 1000000)
         .integer_range("limit", "сколько записей (1..100, по умолчанию 20)",
                        1, 100)
         .required("action");
        def.parameters = b.build();
        def.handler = [](const json::JsonValue& a, ToolContext&) -> ToolOutput {
            const std::string action = arg_str(a, "action");
            return out("github " + action, do_read(action, a));
        };
        reg.register_def(std::move(def));
    }

    /* Изменения GitHub. Подтверждение обязательно на КАЖДЫЙ вызов:
     * создание репозитория необратимо, а «Всегда» на пустом паттерне
     * молча разрешило бы все будущие операции с GitHub. */
    {
        ToolDef def;
        def.name = "github_write";
        def.description =
            "Изменения на GitHub через gh CLI: repo_create, pr_create,"
            " issue_create, release_create";
        def.flags = TF_EXECUTES | TF_NETWORK | TF_DESTRUCTIVE |
                    TF_CONFIRM_EVERY_CALL;
        def.permission_key = "git";
        SchemaBuilder b;
        b.string_enum("action", "что сделать", write_actions())
         .str("name", "имя нового репозитория (для repo_create)")
         .str("description", "описание репозитория")
         .str("repo", "owner/name (для pr_*/issue_*/release_*)")
         .str("title", "заголовок PR/issue/релиза")
         .str("body", "текст PR/issue или notes релиза")
         .str("base", "целевая ветка PR (по умолчанию main)")
         .str("head", "ветка-источник PR")
         .str("tag", "тег релиза")
         .boolean("private", "repo_create: true — приватный, иначе публичный")
         .required("action");
        def.parameters = b.build();
        def.handler = [](const json::JsonValue& a, ToolContext& ctx) -> ToolOutput {
            const std::string action = arg_str(a, "action");
            return out("github " + action,
                       do_write(action, a, ctx.project_dir()));
        };
        reg.register_def(std::move(def));
    }
}

} // namespace coder

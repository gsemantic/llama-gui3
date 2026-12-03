#include "cpp_tools.h"
#include "../../core/tool.h"
#include "../../core/tools_registry.h"
#include "../../core/engine.h"
#include "../../core/project.h"
#include "../../core/shell.h"
#include "../../core/security.h"
#include "../../core/limits.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>

#ifdef _WIN32
#include <process.h>
#define WP_CODER_GETPID _getpid
#else
#include <unistd.h>
#define WP_CODER_GETPID getpid
#endif

namespace fs = std::filesystem;
namespace coder {
namespace cpp {

namespace {

using limits::kModuleMaxOutput;

/* И1.3: чтение типизированных аргументов. */
std::string arg_str(const json::JsonValue& a, const char* key) {
    return a.get_string(key);
}

ToolOutput out(std::string title, std::string text) {
    ToolOutput o;
    o.title = std::move(title);
    o.output = std::move(text);
    return o;
}

/* И11.10: долгая команда обязана отменяться, а отмена — быть ВИДНА в
 * ответе: у оборванной команды вывод непустой, и без отметки модель
 * читала бы его как успешный итог. Одна функция, а не три повтора. */
std::string run_cancelable(const std::string& cmd, unsigned timeout_sec,
                           const std::function<bool()>& should_cancel) {
    shell::RunStats stats;
    std::string result =
        shell::run_capture_cancel(cmd, timeout_sec, should_cancel, stats);
    if (stats.cancelled) result += shell::cancelled_note();
    return result;
}

/* Каталог сборки по умолчанию — build/ в корне проекта. Пустой аргумент
 * модели означает «дефолт», а не «текущий каталог»: иначе cmake -B ''
 * собрал бы в корень проекта, то есть в исходники. */
std::string build_dir(const std::string& query) {
    return query.empty() ? std::string("build") : query;
}

/* --- cmake_configure: cmake -S <src> -B <build> --- */
std::string cmake_configure(const std::string& src,
                            const std::string& build,
                            const std::function<bool()>& should_cancel) {
    const std::string source = src.empty() ? "." : project_resolve(src);
    const std::string bdir = project_resolve(build_dir(build));
    std::string cmd = "cmake -S " + shell::shell_quote(source) +
                      " -B " + shell::shell_quote(bdir);
    std::string result = run_cancelable(cmd, 120, should_cancel);
    return result.empty() ? "[cmake configure: нет вывода]"
                          : shell::cap(result, kModuleMaxOutput);
}

/* --- cmake_build: cmake --build <dir> [--target <t>] --- */
std::string cmake_build(const std::string& build, const std::string& target,
                        const std::function<bool()>& should_cancel) {
    const std::string bdir = project_resolve(build_dir(build));
    std::string cmd = "cmake --build " + shell::shell_quote(bdir);
    if (!target.empty())
        cmd += " --target " + shell::shell_quote(target);
    /* Сборка C++ идёт минутами — «стоп» обязан её останавливать. */
    std::string result = run_cancelable(cmd, 300, should_cancel);
    return result.empty() ? "[cmake build: нет вывода]"
                          : shell::cap(result, kModuleMaxOutput);
}

/* --- ctest_run: ctest --test-dir <dir> --output-on-failure --- */
std::string ctest_run(const std::string& build,
                      const std::function<bool()>& should_cancel) {
    const std::string bdir = project_resolve(build_dir(build));
    std::string cmd =
        "ctest --test-dir " + shell::shell_quote(bdir) + " --output-on-failure";
    std::string result = run_cancelable(cmd, 180, should_cancel);
    if (result.find("No tests were found") != std::string::npos) {
        return "[тесты: не найдены] ctest не нашёл тестов в " + bdir +
               ". Зарегистрируй тесты через add_test() в CMakeLists.txt.";
    }
    return result.empty() ? "[ctest: нет вывода]"
                          : shell::cap(result, kModuleMaxOutput);
}

/* --- cpp_lint: cppcheck (статический анализ) --- */
std::string cpp_lint(const std::string& path) {
    const std::string abs = project_resolve(path);
    std::string result =
        shell::run_capture("cppcheck --enable=warning,style --quiet " +
                                 shell::shell_quote(abs),
                             60);
    /* cppcheck может быть не установлен: «command not found» модель читала
     * бы как «ошибок нет». Возвращаем действие, а не сырой шелл. */
    if (result.find("not found") != std::string::npos ||
        result.find("No such file") != std::string::npos) {
        return "[cppcheck] Не установлен. Установи: apt install cppcheck "
               "(или используй clang_tidy / cpp_lint через bash).";
    }
    return result.empty() ? "[cppcheck: замечаний нет]"
                          : shell::cap(result, kModuleMaxOutput);
}

/* --- clang_format: проверка стиля БЕЗ правки файла --- */
std::string clang_format(const std::string& path) {
    const std::string abs = project_resolve(path);
    std::string result = shell::run_capture(
        "clang-format --dry-run --Werror " + shell::shell_quote(abs), 30);
    if (result.find("not found") != std::string::npos ||
        result.find("No such file") != std::string::npos) {
        return "[clang-format] Не установлен. Установи: apt install clang-format.";
    }
    /* --Werror даёт ненулевой код и текст «code=…», когда файл не
     * отформатирован. Это и есть результат проверки, а не поломка. */
    return result.empty() ? "[clang-format: стиль в порядке]"
                          : shell::cap(result, kModuleMaxOutput);
}

/* --- sanitizer_run: собрать с ASan+UBSan и запустить --- */
std::string sanitizer_run(const std::string& path,
                          const std::function<bool()>& should_cancel) {
    const std::string abs = project_resolve(path);
    /* Бинарник кладём в системный /tmp под уникальным именем: сборка
     * идёт из исходника, а не в build/, чтобы не зависеть от CMake. */
    const std::string bin =
        (fs::temp_directory_path() /
         ("wp_coder_san_" + std::to_string(WP_CODER_GETPID()))).string();
    std::string cmd =
        "c++ -std=c++17 -g -fsanitize=address,undefined " +
        shell::shell_quote(abs) + " -o " + shell::shell_quote(bin) +
        " && " + shell::shell_quote(bin) + "; rm -f " + shell::shell_quote(bin);
    std::string result = run_cancelable(cmd, 120, should_cancel);
    if (result.find("not found") != std::string::npos) {
        return "[sanitizer] Компилятор c++ не найден. Установи g++ или clang++.";
    }
    return result.empty() ? "[sanitizer: программа завершилась без вывода]"
                          : shell::cap(result, kModuleMaxOutput);
}

} // anonymous namespace

void register_cpp_tools() {
    auto& reg = ToolsRegistry::instance();

    {
        ToolDef def;
        def.name = "cmake_configure";
        def.description =
            "Конфигурация CMake-проекта (cmake -S <src> -B <build>). "
            "Пустой src = корень проекта, пустой build = build/.";
        /* Пишет в каталог сборки и запускает cmake. */
        def.flags = TF_EXECUTES | TF_WRITES_FILES | TF_SLOW;
        def.permission_key = "bash";
        SchemaBuilder b;
        b.str("path", "каталог с CMakeLists.txt; пусто = корень проекта")
         .str("query", "каталог сборки; пусто = build");
        def.parameters = b.build();
        def.handler = [](const json::JsonValue& a, ToolContext& ctx) -> ToolOutput {
            return out("cmake configure",
                       cmake_configure(arg_str(a, "path"), arg_str(a, "query"),
                                       [&ctx]() { return ctx.cancelled(); }));
        };
        reg.register_def(std::move(def));
    }

    {
        ToolDef def;
        def.name = "cmake_build";
        def.description =
            "Сборка CMake-проекта (cmake --build). Долгая — отменяемая. "
            "Пустой query = build/, пустой cli = все цели.";
        def.flags = TF_EXECUTES | TF_WRITES_FILES | TF_SLOW;
        def.permission_key = "bash";
        SchemaBuilder b;
        b.str("query", "каталог сборки; пусто = build")
         .str("cli", "цель сборки (--target); пусто = все");
        def.parameters = b.build();
        def.handler = [](const json::JsonValue& a, ToolContext& ctx) -> ToolOutput {
            return out("cmake build",
                       cmake_build(arg_str(a, "query"), arg_str(a, "cli"),
                                   [&ctx]() { return ctx.cancelled(); }));
        };
        reg.register_def(std::move(def));
    }

    {
        ToolDef def;
        def.name = "ctest_run";
        def.description =
            "Запуск тестов CMake (ctest --output-on-failure). "
            "Пустой query = build/.";
        /* Тесты пишут кэш и файлы, но исходники не трогают. */
        def.flags = TF_EXECUTES | TF_SLOW;
        def.permission_key = "test";
        SchemaBuilder b;
        b.str("query", "каталог сборки с тестами; пусто = build");
        def.parameters = b.build();
        def.handler = [](const json::JsonValue& a, ToolContext& ctx) -> ToolOutput {
            return out("ctest", ctest_run(arg_str(a, "query"),
                                          [&ctx]() { return ctx.cancelled(); }));
        };
        reg.register_def(std::move(def));
    }

    {
        ToolDef def;
        def.name = "cpp_lint";
        def.description =
            "Статический анализ C++ (cppcheck). Возвращает «не установлен», "
            "если cppcheck нет в системе.";
        def.flags = TF_READ_ONLY | TF_EXECUTES;
        def.permission_key = "read";
        SchemaBuilder b;
        b.str("path", "путь к файлу .cpp/.h").required("path");
        def.parameters = b.build();
        def.handler = [](const json::JsonValue& a, ToolContext&) -> ToolOutput {
            return out("cppcheck", cpp_lint(arg_str(a, "path")));
        };
        reg.register_def(std::move(def));
    }

    {
        ToolDef def;
        def.name = "clang_format";
        def.description =
            "Проверка стиля C++ (clang-format --dry-run --Werror). "
            "Файл НЕ правится — только сообщает о несоответствии.";
        def.flags = TF_READ_ONLY | TF_EXECUTES;
        def.permission_key = "read";
        SchemaBuilder b;
        b.str("path", "путь к файлу .cpp/.h").required("path");
        def.parameters = b.build();
        def.handler = [](const json::JsonValue& a, ToolContext&) -> ToolOutput {
            return out("clang-format", clang_format(arg_str(a, "path")));
        };
        reg.register_def(std::move(def));
    }

    {
        ToolDef def;
        def.name = "sanitizer_run";
        def.description =
            "Сборка и запуск C++-файла с ASan+UBSan. Пишет временный "
            "бинарник в /tmp и удаляет его. Долгая — отменяемая.";
        /* Компилирует и запускает произвольный код — как python_run. */
        def.flags = TF_EXECUTES | TF_DESTRUCTIVE | TF_SLOW;
        def.permission_key = "bash";
        SchemaBuilder b;
        b.str("path", "путь к файлу .cpp с main()").required("path");
        def.parameters = b.build();
        def.handler = [](const json::JsonValue& a, ToolContext& ctx) -> ToolOutput {
            return out("sanitizer", sanitizer_run(arg_str(a, "path"),
                                                  [&ctx]() { return ctx.cancelled(); }));
        };
        reg.register_def(std::move(def));
    }
}

static const char* kCppCmakeSkill =
    "# cpp_cmake\n"
    "Описание: CMake best practices\n"
    "- Корень: cmake_minimum_required(VERSION 3.16) + project(<name> CXX).\n"
    "- Цели: add_library/add_executable, target_link_libraries(<t> PRIVATE …).\n"
    "- Стандарт: set(CMAKE_CXX_STANDARD 17), CMAKE_CXX_STANDARD_REQUIRED ON.\n"
    "- Зависимости: FetchContent / find_package, не вендоринг вручную.\n"
    "- Тесты: enable_testing() + add_test(NAME … COMMAND …).\n"
    "- Сборка: cmake -S . -B build && cmake --build build.";

static const char* kCppModernSkill =
    "# cpp_modern\n"
    "Описание: современный C++ (C++17)\n"
    "- RAII: ресурсы через объекты, а не ручной new/delete.\n"
    "- Умные указатели: unique_ptr по умолчанию, shared_ptr только при общем владении.\n"
    "- STL: vector/map/string, range-for, auto — вместо ручных циклов.\n"
    "- const/constexpr: const-корректность, constexpr для констант.\n"
    "- Передача: const& для чтения, && для переноса, не копируй без нужды.\n"
    "- Ошибки: исключения или expected/optional, не коды возврата.";

static const char* kCppSanitizersSkill =
    "# cpp_sanitizers\n"
    "Описание: sanitizers и отладка памяти\n"
    "- ASan: -fsanitize=address — use-after-free, переполнения.\n"
    "- UBSan: -fsanitize=undefined — UB, сдвиги, переполнения знаковых.\n"
    "- Сборка: c++ -g -fsanitize=address,undefined file.cpp -o a.out && ./a.out.\n"
    "- LeakSanitizer: -fsanitize=leak (входит в address на Linux).\n"
    "- Для CMake: target_compile_options(<t> PRIVATE -fsanitize=address,undefined).\n"
    "- Отладчик: gdb ./a.out, backtrace при падении.";

std::vector<Skill> get_cpp_skills() {
    return {
        {"cpp_cmake", "CMake best practices", kCppCmakeSkill, "cpp"},
        {"cpp_modern", "Современный C++ (C++17)", kCppModernSkill, "cpp"},
        {"cpp_sanitizers", "Sanitizers и отладка памяти", kCppSanitizersSkill, "cpp"}
    };
}

} // namespace cpp
} // namespace coder
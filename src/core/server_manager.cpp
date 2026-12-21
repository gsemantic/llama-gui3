#include "../../include/core/server_manager.h"
#include "../../include/core/settings.h"
#include "../../include/core/chat_template_manager.h"
#include <iostream>
#include <sstream>
#include <cstdio>
#include <thread>
#include <chrono>
#include <csignal>
#include <unistd.h>
#include <fstream>
#include <cstdlib>
#include <sys/wait.h>
#include <cstring>
#include <algorithm>

namespace llama_gui {
namespace core {

// ============================================================================
// ServerManager Public API
// ============================================================================

ServerManager::ServerManager(Settings& settings)
    : settings_(settings)
    , server_running_(false)
    , shutting_down_(false)
    , server_port_(settings.server_runtime().port > 0 ? settings.server_runtime().port : 8081)
    , server_host_(settings.server_runtime().host.empty() ? "127.0.0.1" : settings.server_runtime().host) {
    // Get server binary path from settings, with auto-detect fallback
    server_binary_path_ = settings_.server_runtime().server_binary_path;
    
    // Auto-detect if default value
    if (server_binary_path_ == "llama-server") {
        const char* search_paths[] = {
            "./llama-server",
            "../llama-server",
            "/home/Alex/projects/llama-b7472-bin-ubuntu-x64/llama-b7472/llama-server",
            "/usr/local/bin/llama-server",
            "/usr/bin/llama-server",
            nullptr
        };
        
        for (const char* path : search_paths) {
            if (path && access(path, X_OK) == 0) {
                server_binary_path_ = path;
                break;
            }
        }
    }
}

ServerManager::~ServerManager() {
    /* Аналогично EmbeddingServer: деструктор noexcept, а stop_server может
     * кинуть (join/bad_alloc) — глушим, чтобы выход не падал в std::unexpected. */
    try {
        stop_server(true);
    } catch (const std::exception& e) {
        std::cerr << "ServerManager stop_server в деструкторе: " << e.what()
                  << std::endl;
    } catch (...) {
        std::cerr << "ServerManager stop_server в деструкторе: неизвестное "
                     "исключение"
                  << std::endl;
    }
}

bool ServerManager::start_server() {
    if (server_running_) {
        std::cerr << "Server is already running" << std::endl;
        return false;
    }

    // Набор флагов узнаём до сборки команды: версия сервера живёт отдельно.
    detect_server_capabilities();

    shutting_down_ = false;
    server_running_ = true;

    server_thread_ = std::make_unique<std::thread>(&ServerManager::server_thread_function, this);

    // Non-blocking: return immediately, server will start in background
    // UI can poll is_server_ready() to check status
    return true;
}

bool ServerManager::stop_server(bool blocking) {
    /* РАННИЙ ВЫХОД ПО server_running_ УБРАН (см. EmbeddingServer::stop_server):
     * поток мог завершиться сам, и joinable-поток без join/detach звал бы
     * std::terminate в деструкторе. Обрабатываем поток всегда. */
    shutting_down_ = true;

    // Kill the llama-server process so the pipe breaks and fgets returns
    kill_server_process(false);

    if (server_thread_ && server_thread_->joinable()) {
        if (blocking) {
            server_thread_->join();
        } else {
            server_thread_->detach();
        }
    }

    server_running_ = false;
    return true;
}

bool ServerManager::restart_server() {
    // Kill old server process and wait for it to release the port
    if (server_running_) {
        shutting_down_ = true;
        kill_server_process(false);
        if (server_thread_ && server_thread_->joinable()) {
            server_thread_->detach();
        }
        server_running_ = false;
    }

    // Wait for the old process to fully release the port
    std::this_thread::sleep_for(std::chrono::seconds(1));
    return start_server();
}

bool ServerManager::is_server_running() const {
    return server_running_;
}

void ServerManager::detect_server_capabilities() {
    if (capabilities_detected_) {
        return;
    }
    capabilities_detected_ = true;
    // По умолчанию не отнимаем настройки: помощь может быть недоступна.
    capabilities_ = ServerCapabilities::all();

    const std::string command = "'" + server_binary_path_ + "' --help 2>&1";
    FILE* pipe = popen(command.c_str(), "r");
    if (!pipe) {
        return;
    }
    std::string help;
    char buffer[512];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        help += buffer;
    }
    pclose(pipe);
    if (!help.empty()) {
        capabilities_ = ServerCapabilities::parse_help(help);
    }
}

bool ServerManager::supports(const std::string& flag) const {
    return capabilities_.supports(flag);
}

bool ServerManager::is_server_ready() const {
    return check_http_status(get_server_url()) == "200";
}

std::string ServerManager::get_server_status() const {
    std::lock_guard<std::mutex> lock(settings_mutex_);
    return server_status_;
}

std::string ServerManager::get_server_output() const {
    std::lock_guard<std::mutex> lock(settings_mutex_);
    return server_output_;
}

void ServerManager::clear_server_output() {
    std::lock_guard<std::mutex> lock(settings_mutex_);
    server_output_.clear();
}

void ServerManager::set_model_path(const std::string& model_path) {
    model_path_ = model_path;
}

void ServerManager::set_server_url(const std::string& url) {
    // Strip "http://" or "https://" prefix if present
    std::string clean_url = url;
    std::size_t scheme_end = clean_url.find("://");
    if (scheme_end != std::string::npos) {
        clean_url = clean_url.substr(scheme_end + 3);
    }
    // Strip trailing slash
    if (!clean_url.empty() && clean_url.back() == '/') {
        clean_url.pop_back();
    }
    std::size_t pos = clean_url.find_last_of(':');
    if (pos != std::string::npos) {
        server_host_ = clean_url.substr(0, pos);
        server_port_ = std::stoi(clean_url.substr(pos + 1));
    }
}

void ServerManager::set_host_port(const std::string& host, int port) {
    server_host_ = host;
    server_port_ = port;
}

void ServerManager::set_status_callback(StatusCallback callback) {
    status_callback_ = callback;
}

// ============================================================================
// Thread-safe Settings Update
// ============================================================================

void ServerManager::queue_settings_update(std::function<void(Settings&)> updater) {
    std::lock_guard<std::mutex> lock(settings_mutex_);
    pending_settings_ = updater;
    settings_changed_ = true;
}

bool ServerManager::has_pending_settings() const {
    return settings_changed_;
}

void ServerManager::apply_pending_settings() {
    std::lock_guard<std::mutex> lock(settings_mutex_);
    if (pending_settings_) {
        (*pending_settings_)(settings_);
        pending_settings_.reset();
        settings_changed_ = false;
    }
}

bool ServerManager::restart_with_settings(std::function<void(Settings&)> new_settings) {
    queue_settings_update(new_settings);
    return restart_server();
}

// ============================================================================
// Server Thread
// ============================================================================

void ServerManager::server_thread_function() {
    // -----------------------------------------------------------------------
    // Разбиваем команду на argv[] для execvp (без shell)
    // -----------------------------------------------------------------------
    std::string command = build_server_command();
    std::vector<std::string> args_str;
    std::istringstream iss(command);
    std::string token;
    while (iss >> token) {
        args_str.push_back(token);
    }

    std::vector<char*> argv;
    for (auto& a : args_str) {
        argv.push_back(a.data());
    }
    argv.push_back(nullptr);

    // -----------------------------------------------------------------------
    // pipe: дочерний процесс пишет stdout → parent читает
    // -----------------------------------------------------------------------
    int pipefd[2];
    if (pipe(pipefd) == -1) {
        std::cerr << "[ServerManager] pipe() failed: " << strerror(errno) << std::endl;
        server_running_ = false;
        return;
    }

    std::cerr << "Starting server with command:" << std::endl;
    std::cerr << command << std::endl;

    pid_t pid = fork();
    if (pid == -1) {
        std::cerr << "[ServerManager] fork() failed: " << strerror(errno) << std::endl;
        close(pipefd[0]);
        close(pipefd[1]);
        server_running_ = false;
        return;
    }

    if (pid == 0) {
        // === CHILD ===
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);

        execvp(argv[0], argv.data());

        // execvp returns only on error
        _exit(127);
    }

    // === PARENT ===
    close(pipefd[1]);
    child_stdout_fd_ = pipefd[0];
    child_pid_.store(pid);

    // -----------------------------------------------------------------------
    // Читаем вывод дочернего процесса
    // -----------------------------------------------------------------------
    char buffer[256];
    std::string output;

    while (!shutting_down_) {
        ssize_t n = read(child_stdout_fd_, buffer, sizeof(buffer) - 1);
        if (n <= 0) break;
        buffer[n] = '\0';
        output += buffer;
        {
            /* Читатель (UI) берёт server_output_ под тем же мьютексом:
             * без блокировки здесь это гонка данных. */
            std::lock_guard<std::mutex> lock(settings_mutex_);
            server_output_ = output;
        }

        if (status_callback_) {
            status_callback_(buffer, server_running_);
        }
    }

    close(child_stdout_fd_);
    child_stdout_fd_ = -1;

    // Wait for child to avoid zombie
    int status = 0;
    waitpid(pid, &status, 0);
    child_pid_.store(0);

    server_running_ = false;

    // Cleanup temp chat template file
    std::string temp_template = "/tmp/llama_gui_chat_template_" + std::to_string(getpid()) + ".jinja";
    unlink(temp_template.c_str());
}

// ============================================================================
// Command Builders
// ============================================================================

std::string ServerManager::build_server_command() const {
    std::ostringstream cmd;

    // Get model path from settings if model_path_ is empty
    std::string effective_model_path = model_path_.empty() ? settings_.get_model_path() : model_path_;

    cmd << server_binary_path_ << " --host " << server_host_
        << " --port " << server_port_
        << " --model " << effective_model_path;

    // Model args (alias, lora, mmproj)
    cmd << build_model_args();

    // Auto-detect chat template from GGUF and pass to server
    // This overrides llama-server's auto-detection which may get it wrong
    {
        auto& template_mgr = ChatTemplateManager::instance();
        auto result = template_mgr.extract_from_gguf(effective_model_path);
        if (result.success && !result.template_str.empty()) {
            // Save template to temp file and pass via --chat-template-file
            std::string temp_path = "/tmp/llama_gui_chat_template_" + std::to_string(getpid()) + ".jinja";
            std::ofstream temp_file(temp_path);
            if (temp_file.is_open()) {
                temp_file << result.template_str;
                temp_file.close();
                cmd << " --chat-template-file " << temp_path;
                std::cout << "[ServerManager] Auto-detected chat template from GGUF, saved to: " << temp_path << std::endl;
            }
        } else {
            std::cout << "[ServerManager] No chat template found in GGUF, using server auto-detection" << std::endl;
        }
    }

    // GPU settings
    cmd << build_gpu_args();

    // Batch settings
    cmd << build_batch_args();

    // Sampling settings
    cmd << build_sampling_args();

    // Cache settings
    cmd << build_cache_args();

    // RoPE settings
    cmd << build_rope_args();

    // Server settings
    cmd << build_server_args();

    // Security settings
    cmd << build_security_args();

    // Advanced settings
    cmd << build_advanced_args();

    // Logging settings
    cmd << build_logging_args();

    return cmd.str();
}

std::string ServerManager::build_model_args() const {
    std::ostringstream args;

    // Model alias
    if (!settings_.model_loading().model_alias.empty()) {
        args << " --alias " << settings_.model_loading().model_alias;
    }

    // Model loading settings
    if (!settings_.model_loading().lora_adapters.empty()) {
        args << " --lora-adapters " << settings_.model_loading().lora_adapters[0].path;
    }
    if (!settings_.model_loading().lora_base.empty()) {
        args << " --lora-base " << settings_.model_loading().lora_base;
    }
    if (!settings_.model_loading().mmproj.empty()) {
        args << " --mmproj " << settings_.model_loading().mmproj;
    }
    if (settings_.model_loading().no_mmproj_offload &&
        supports("--no-mmproj-offload")) {
        args << " --no-mmproj-offload";
    }
    if (!settings_.model_loading().device.empty()) {
        args << " --device " << settings_.model_loading().device;
    }

    return args.str();
}

std::string ServerManager::build_gpu_args() const {
    std::ostringstream args;
    const auto& gpu = settings_.gpu();

    if (gpu.n_gpu_layers != 0) {
        args << " --n-gpu-layers " << gpu.n_gpu_layers;
    }
    if (!gpu.tensor_split.empty()) {
        args << " --tensor-split " << gpu.tensor_split;
    }
    // Дефолт llama-server совпадает с дефолтом настроек, поэтому явно
    // передаём только отличие.
    if (gpu.split_mode != GPUSettings::SplitMode::Layer &&
        supports("--split-mode")) {
        args << " --split-mode " << gpu.get_split_mode_string();
    }
    if (gpu.main_gpu != 0 && supports("--main-gpu")) {
        args << " --main-gpu " << gpu.main_gpu;
    }
    if (gpu.no_kv_offload && supports("--no-kv-offload")) {
        args << " --no-kv-offload";
    }
    // Взаимоисключающие флаги: --cpu-moe уже означает «все эксперты на CPU».
    if (gpu.cpu_moe && supports("--cpu-moe")) {
        args << " --cpu-moe";
    } else if (gpu.n_cpu_moe > 0 && supports("--n-cpu-moe")) {
        args << " --n-cpu-moe " << gpu.n_cpu_moe;
    }
    if (gpu.no_op_offload && supports("--no-op-offload")) {
        args << " --no-op-offload";
    }
    if (gpu.no_warmup && supports("--no-warmup")) {
        args << " --no-warmup";
    }
    // Значение -fa зависит от версии llama-server: в b7472 это on|off|auto,
    // в старых сборках это просто флаг.
    if (supports("--flash-attn")) {
        const bool takes_value = capabilities_.flash_attn_takes_value();
        if (gpu.flash_attn == GPUSettings::FlashAttention::Enabled) {
            args << (takes_value ? " --flash-attn on" : " --flash-attn");
        } else if (gpu.flash_attn == GPUSettings::FlashAttention::Disabled &&
                   takes_value) {
            args << " --flash-attn off";
        }
    }
    if (gpu.defrag_thold != 0.1f && supports("--defrag-thold")) {
        args << " --defrag-thold " << gpu.defrag_thold;
    }

    return args.str();
}

std::string ServerManager::build_batch_args() const {
    std::ostringstream args;
    const auto& batch = settings_.batch();

    // Размеры передаём явно: иначе llama-server возьмёт свои дефолты,
    // которые расходятся с профилем.
    args << " --batch-size " << batch.batch_size;
    // Always pass ctx-size to prevent llama-server from using the model's native
    // maximum context length, which can cause OOM on machines with limited RAM
    args << " --ctx-size " << batch.ctx_size;
    if (batch.ubatch_size != 512) {
        args << " --ubatch-size " << batch.ubatch_size;
    }

    // Потоки CPU: -1 = пусть решает llama.cpp, флаг тогда не нужен.
    if (batch.threads != -1 && supports("--threads")) {
        args << " --threads " << batch.threads;
    }
    if (batch.threads_batch != -1 && supports("--threads-batch")) {
        args << " --threads-batch " << batch.threads_batch;
    }

    if (!batch.cpu_mask.empty() && supports("--cpu-mask")) {
        args << " --cpu-mask " << batch.cpu_mask;
    }
    if (!batch.cpu_range.empty() && supports("--cpu-range")) {
        args << " --cpu-range " << batch.cpu_range;
    }
    if (batch.cpu_strict && supports("--cpu-strict")) {
        args << " --cpu-strict 1";
    }
    if (batch.priority != 0 && supports("--prio")) {
        args << " --prio " << batch.priority;
    }
    if (batch.poll_level != 50 && supports("--poll")) {
        args << " --poll " << batch.poll_level;
    }

    if (!batch.cpu_mask_batch.empty() && supports("--cpu-mask-batch")) {
        args << " --cpu-mask-batch " << batch.cpu_mask_batch;
    }
    if (!batch.cpu_range_batch.empty() && supports("--cpu-range-batch")) {
        args << " --cpu-range-batch " << batch.cpu_range_batch;
    }
    if (batch.cpu_strict_batch && supports("--cpu-strict-batch")) {
        args << " --cpu-strict-batch 1";
    }
    if (batch.priority_batch != 0 && supports("--prio-batch")) {
        args << " --prio-batch " << batch.priority_batch;
    }
    if (batch.poll_batch != 50 && supports("--poll-batch")) {
        args << " --poll-batch " << batch.poll_batch;
    }

    // Непрерывный батчинг у сервера включён по умолчанию.
    if (!batch.cont_batching && supports("--no-cont-batching")) {
        args << " --no-cont-batching";
    }
    if (batch.no_perf && supports("--no-perf")) {
        args << " --no-perf";
    }

    return args.str();
}

std::string ServerManager::build_sampling_args() const {
    std::ostringstream args;

    if (settings_.sampling().temperature != 0.7f) {
        args << " --temp " << settings_.sampling().temperature;
    }
    if (settings_.sampling().top_p != 0.9f) {
        args << " --top-p " << settings_.sampling().top_p;
    }
    if (settings_.sampling().top_k != 40) {
        args << " --top-k " << settings_.sampling().top_k;
    }
    if (settings_.sampling().min_p != 0.05f) {
        args << " --min-p " << settings_.sampling().min_p;
    }
    if (settings_.sampling().repeat_penalty != 1.1f) {
        args << " --repeat-penalty " << settings_.sampling().repeat_penalty;
    }
    if (settings_.sampling().presence_penalty != 0.0f) {
        args << " --presence-penalty " << settings_.sampling().presence_penalty;
    }
    if (settings_.sampling().frequency_penalty != 0.0f) {
        args << " --frequency-penalty " << settings_.sampling().frequency_penalty;
    }

    return args.str();
}

std::string ServerManager::build_cache_args() const {
    std::ostringstream args;
    const auto& cache = settings_.cache();
    const auto& runtime = settings_.server_runtime();

    if (cache.cache_type_k != CacheSettings::CacheType::F16) {
        args << " --cache-type-k " << format_cache_type(cache.cache_type_k);
    }
    if (cache.cache_type_v != CacheSettings::CacheType::F16) {
        args << " --cache-type-v " << format_cache_type(cache.cache_type_v);
    }
    if (!cache.cache_prompt && supports("--no-cache-prompt")) {
        args << " --no-cache-prompt";
    }

    // [cache] и [server_runtime] исторически дублируют эти поля. Пока дубли
    // не убраны, отдаём серверу ровно один флаг: приоритет у [cache].
    int cache_reuse = cache.cache_reuse != 0 ? cache.cache_reuse : runtime.cache_reuse;
    if (cache_reuse != 0 && supports("--cache-reuse")) {
        args << " --cache-reuse " << cache_reuse;
    }
    std::string slot_save_path = !cache.slot_save_path.empty()
        ? cache.slot_save_path : runtime.slot_save_path;
    if (!slot_save_path.empty() && supports("--slot-save-path")) {
        args << " --slot-save-path " << slot_save_path;
    }

    if (cache.swa_full && supports("--swa-full")) {
        args << " --swa-full";
    }
    if (cache.no_context_shift && supports("--no-context-shift")) {
        args << " --no-context-shift";
    }
    if (!cache.slots_endpoint_enabled && supports("--no-slots")) {
        args << " --no-slots";
    }
    if (cache.slot_prompt_similarity != 0.5f &&
        supports("--slot-prompt-similarity")) {
        args << " --slot-prompt-similarity " << cache.slot_prompt_similarity;
    }

    return args.str();
}

std::string ServerManager::build_rope_args() const {
    std::ostringstream args;

    if (settings_.rope().rope_scale != 1.0f) {
        args << " --rope-scale " << settings_.rope().rope_scale;
    }

    return args.str();
}

std::string ServerManager::build_server_args() const {
    std::ostringstream args;
    const auto& runtime = settings_.server_runtime();

    // Host and port already in build_server_command
    // Потоки HTTP-обработчика: это НЕ --threads (потоки генерации, они в
    // build_batch_args).
    if (runtime.threads_http != -1 && supports("--threads-http")) {
        args << " --threads-http " << runtime.threads_http;
    }
    if (runtime.n_parallel != -1 && supports("--parallel")) {
        args << " --parallel " << runtime.n_parallel;
    }
    if (runtime.metrics_enabled && supports("--metrics")) {
        args << " --metrics";
    }
    if (runtime.embeddings_mode && supports("--embeddings")) {
        args << " --embeddings";
    }
    if (runtime.reranking_mode && supports("--reranking")) {
        args << " --reranking";
    }

    return args.str();
}
std::string llama_gui::core::ServerManager::build_security_args() const {
    std::ostringstream args;

    // Add API keys from server runtime settings
    for (const auto& key : settings_.server_runtime().api_keys) {
        if (!key.empty()) {
            args << " --api-key " << key;
        }
    }

    // Add SSL configuration if available
    if (!settings_.server_runtime().ssl_key_file.empty() && 
        !settings_.server_runtime().ssl_cert_file.empty()) {
        args << " --ssl-key-file " << settings_.server_runtime().ssl_key_file;
        args << " --ssl-cert-file " << settings_.server_runtime().ssl_cert_file;
    }

    return args.str();
}
std::string ServerManager::build_advanced_args() const {
    std::ostringstream args;

    if (settings_.gpu().mlock) {
        args << " --mlock";
    }
    if (settings_.gpu().no_mmap) {
        args << " --no-mmap";
    }
    // -ot повторяется на каждое переопределение, формат "шаблон=буфер".
    // Пробелы в шаблоне недопустимы: команда режется по пробелам перед execvp.
    if (supports("--override-tensor")) {
        for (const auto& ov : settings_.tensor_override().overrides) {
            args << " -ot " << ov.pattern << "=" << ov.buffer_type;
        }
    }

    return args.str();
}

std::string ServerManager::build_logging_args() const {
    std::ostringstream args;

    if (settings_.server_runtime().log_verbosity > 0) {
        args << " --log-verbosity " << settings_.server_runtime().log_verbosity;
    }

    return args.str();
}

std::string ServerManager::build_grammar_args() const {
    std::ostringstream args;

    if (!settings_.grammar().grammar.empty()) {
        args << " --grammar " << settings_.grammar().grammar;
    }

    return args.str();
}

std::string ServerManager::format_cache_type(llama_gui::core::CacheSettings::CacheType type) const {
    return CacheSettings::cache_type_to_string(type);
}

std::string ServerManager::format_lora_adapters(
    const std::vector<ModelLoadingSettings::LoRAAdapter>& adapters) const {
    std::ostringstream result;
    for (size_t i = 0; i < adapters.size(); i++) {
        if (i > 0) result << ",";
        result << adapters[i].path;
    }
    return result.str();
}

std::string ServerManager::format_control_vectors(
    const std::vector<ControlVectorSettings::ControlVector>& vectors) const {
    std::ostringstream result;
    for (size_t i = 0; i < vectors.size(); i++) {
        if (i > 0) result << ",";
        result << vectors[i].path << ":" << vectors[i].scale;
    }
    return result.str();
}

std::string ServerManager::format_dry_breakers(const std::vector<std::string>& breakers) const {
    std::ostringstream result;
    for (size_t i = 0; i < breakers.size(); i++) {
        if (i > 0) result << ",";
        result << breakers[i];
    }
    return result.str();
}

bool ServerManager::kill_server_process(bool blocking) {
    pid_t pid = child_pid_.load();

    // 1) Убиваем по PID — SIGTERM (graceful), затем SIGKILL
    if (pid > 0) {
        if (kill(pid, 0) == 0) {
            std::cerr << "[ServerManager] Отправляю SIGTERM процессу " << pid << std::endl;
            kill(pid, SIGTERM);

            // Ждём до 3 секунд для graceful shutdown
            for (int i = 0; i < 30; ++i) {
                if (kill(pid, 0) != 0) {
                    std::cerr << "[ServerManager] Процесс " << pid << " завершился" << std::endl;
                    return true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }

            // SIGKILL как last resort
            std::cerr << "[ServerManager] SIGTERM не сработал, отправляю SIGKILL процессу " << pid << std::endl;
            kill(pid, SIGKILL);

            if (blocking) {
                std::this_thread::sleep_for(std::chrono::seconds(2));
            }
            return true;
        }
    }

    // 2) Fallback: fuser -k по порту (безопаснее чем pkill -f llama-server).
    // Только если этот менеджер действительно что-то запускал: иначе
    // деструктор невинного объекта убил бы чужой сервер на том же порту.
    if (!server_running_ && pid <= 0) {
        return false;
    }
    std::string kill_cmd = "fuser -k " + std::to_string(server_port_) + "/tcp 2>/dev/null";
    int result = system(kill_cmd.c_str());
    if (result == 0) {
        std::cerr << "[ServerManager] fuser убил процесс на порту " << server_port_ << std::endl;
        if (blocking) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
        return true;
    }

    std::cerr << "[ServerManager] Не удалось убить процесс на порту " << server_port_
              << " (PID=" << pid << ", fuser вернул " << result << ")" << std::endl;
    return false;
}

std::string ServerManager::check_http_status(const std::string& url) const {
    // Simple HTTP check using curl
    std::string curl_cmd = "curl -s -o /dev/null -w \"%{http_code}\" --max-time 5 " + url;
    FILE* pipe = popen(curl_cmd.c_str(), "r");
    
    if (!pipe) {
        return "000";
    }
    
    char buffer[128];
    std::string http_code;
    
    if (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        http_code = buffer;
    }
    
    pclose(pipe);
    return http_code;
}

std::string ServerManager::get_server_url() const {
    return "http://" + server_host_ + ":" + std::to_string(server_port_);
}

} // namespace core
} // namespace llama_gui

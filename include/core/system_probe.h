#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace llama_gui {
namespace core {

/**
 * @brief Информация о CPU.
 */
struct CpuInfo {
    std::string model;       ///< Модель процессора
    int physical_cores = 0;  ///< Физические ядра (без SMT)
    int logical_cores = 0;   ///< Логические ядра (с SMT)
    int numa_nodes = 0;      ///< Узлы NUMA
    int max_mhz = 0;         ///< Максимальная частота, МГц
};

/**
 * @brief Информация о памяти.
 */
struct MemoryInfo {
    uint64_t total_mb = 0;          ///< Всего RAM
    uint64_t available_mb = 0;      ///< Доступно RAM
    uint64_t swap_total_mb = 0;     ///< Всего swap
    uint64_t swap_free_mb = 0;      ///< Свободно swap
    uint64_t memlock_limit_kb = 0;  ///< RLIMIT_MEMLOCK, КБ (0 при unlimited)
    bool memlock_unlimited = false;

    /// Запас RAM, доступный модели и KV-cache после резерва системе.
    uint64_t usable_mb(uint64_t reserve_mb = 1536) const {
        return available_mb > reserve_mb ? available_mb - reserve_mb : 0;
    }
};

/**
 * @brief Одно устройство ускорения (GPU/ускоритель).
 */
struct GpuInfo {
    std::string backend;        ///< "CUDA0", "Vulkan0", ...
    std::string name;           ///< Человеческое имя устройства
    uint64_t vram_total_mb = 0;  ///< Всего VRAM
    uint64_t vram_free_mb = 0;   ///< Свободно VRAM
    bool shared_memory = false;  ///< VRAM берётся из системной RAM (iGPU/APU)
};

/**
 * @brief Один диск/точка монтирования.
 */
struct DiskInfo {
    std::string path;       ///< Путь, по которому снималась проба
    uint64_t total_gb = 0;   ///< Всего, ГБ
    uint64_t free_gb = 0;    ///< Свободно, ГБ
    bool rotational = false; ///< true = HDD, false = SSD/NVMe/неизвестно
};

/**
 * @brief Снимок состояния железа.
 */
struct SystemProfile {
    int schema_version = 1;
    CpuInfo cpu;
    MemoryInfo memory;
    std::vector<GpuInfo> gpus;
    std::vector<DiskInfo> disks;

    bool has_gpu() const { return !gpus.empty(); }

    /// Есть ли GPU с общей памятью: тогда VRAM и RAM нельзя суммировать.
    bool has_shared_gpu() const;

    uint64_t total_vram_mb() const;
    uint64_t free_vram_mb() const;

    /// Потоки для генерации: физические ядра (SMT обычно вредит), иначе логические.
    int suggested_threads() const;

    /// Потоки для батча/промпта: все логические ядра.
    int suggested_batch_threads() const;
};

/**
 * @brief Сбор состояния железа и (де)сериализация снимка.
 *
 * Парсеры статические и чистые: принимают текст, а не читают файлы, поэтому
 * тестируются на фикстурах. Реальный сбор читает /proc и /sys (Linux) и
 * опрашивает llama-server для точного списка бэкендов.
 */
class SystemProbe {
public:
    // =========================================================================
    // Чистые парсеры (тестируются на фикстурах)
    // =========================================================================

    /// Разбор /proc/cpuinfo: модель, физические/логические ядра, частота.
    static CpuInfo parse_cpuinfo(const std::string& text);

    /// Разбор cpu-листа ядра ("0-3,8-11") в список номеров.
    static std::vector<int> parse_cpu_list(const std::string& list);

    /// Разбор /proc/meminfo (MemTotal, MemAvailable, swap).
    static MemoryInfo parse_meminfo(const std::string& text);

    /// Разбор вывода `llama-server --list-devices`.
    static std::vector<GpuInfo> parse_list_devices(const std::string& output);

    /// Разбор вывода `nvidia-smi --query-gpu=name,memory.total,memory.free`.
    static std::vector<GpuInfo> parse_nvidia_smi(const std::string& output);

    /**
     * @brief Пометить GPU, чья «VRAM» на самом деле лежит в системной RAM.
     *
     * У iGPU/APU (и у Apple с unified memory) отчёт о VRAM не независим от
     * RAM: планировщик обязан считать их одним бюджетом.
     *
     * @param gpus устройства из `--list-devices`/nvidia-smi
     * @param system_ram_mb всего системной памяти
     * @param dedicated_vram_mb выделенная VRAM из sysfs (0 = неизвестно)
     */
    static void mark_shared_memory(std::vector<GpuInfo>& gpus,
                                   uint64_t system_ram_mb,
                                   uint64_t dedicated_vram_mb = 0);

    // =========================================================================
    // Реальная проба
    // =========================================================================

    /**
     * @brief Собрать снимок системы.
     * @param model_path путь к модели: по нему выбирается диск для пробы
     * @param llama_server_path бинарник llama-server для `--list-devices`
     *        (пусто = пробовать nvidia-smi)
     */
    static SystemProfile probe(const std::string& model_path = "",
                               const std::string& llama_server_path = "");

    /// Каталог runtime-кэша (XDG_CACHE_HOME/llama-gui или ~/.cache/llama-gui).
    static std::string default_cache_dir();

    // =========================================================================
    // Сериализация и кэш
    // =========================================================================

    static std::string to_json(const SystemProfile& profile);
    static bool from_json(const std::string& json_str, SystemProfile& profile);

    static bool save(const std::string& path, const SystemProfile& profile);
    static bool load(const std::string& path, SystemProfile& profile);
};

} // namespace core
} // namespace llama_gui

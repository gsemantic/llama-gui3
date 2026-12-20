#include "../../include/core/system_probe.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <thread>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysctl.h>
#include <unistd.h>
#elif defined(__linux__) || defined(__unix__)
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#endif

#if defined(__linux__)
#include <sys/sysmacros.h>
#include <climits>
#endif

namespace llama_gui {
namespace core {

namespace {

std::string trim(const std::string& value) {
    const char* ws = " \t\r\n";
    const size_t begin = value.find_first_not_of(ws);
    if (begin == std::string::npos) {
        return "";
    }
    const size_t end = value.find_last_not_of(ws);
    return value.substr(begin, end - begin + 1);
}

std::string read_file(const std::string& path) {
    std::ifstream file(path);
    if (!file.is_open()) {
        return "";
    }
    std::ostringstream content;
    content << file.rdbuf();
    return content.str();
}

// popen/pclose различаются между Unix и Windows (_popen/_pclose).
FILE* open_pipe(const std::string& command) {
#if defined(_WIN32)
    return _popen(command.c_str(), "r");
#else
    return popen(command.c_str(), "r");
#endif
}

void close_pipe(FILE* pipe) {
#if defined(_WIN32)
    _pclose(pipe);
#else
    pclose(pipe);
#endif
}

std::string run_command(const std::string& command) {
    FILE* pipe = open_pipe(command);
    if (!pipe) {
        return "";
    }
    std::string output;
    char buffer[512];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        output += buffer;
    }
    close_pipe(pipe);
    return output;
}

int to_int(const std::string& value) {
    return static_cast<int>(std::strtol(value.c_str(), nullptr, 10));
}

uint64_t to_u64(const std::string& value) {
    return static_cast<uint64_t>(std::strtoull(value.c_str(), nullptr, 10));
}

#if defined(__linux__)
int count_numa_nodes() {
    int nodes = 0;
    std::error_code ec;
    const std::filesystem::path dir("/sys/devices/system/node");
    if (!std::filesystem::is_directory(dir, ec)) {
        return 0;
    }
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("node", 0) == 0 && name.size() > 4 &&
            std::all_of(name.begin() + 4, name.end(), ::isdigit)) {
            ++nodes;
        }
    }
    return nodes;
}

// SSD/HDD по sysfs: от st_dev до родительского блочного устройства,
// у которого есть queue/rotational (у раздела своего queue нет).
bool is_rotational(const std::string& path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        return false;
    }

    const std::string link = "/sys/dev/block/" +
        std::to_string(major(st.st_dev)) + ":" + std::to_string(minor(st.st_dev));
    char resolved[PATH_MAX];
    if (realpath(link.c_str(), resolved) == nullptr) {
        return false;
    }

    std::string dir(resolved);
    while (!dir.empty() && dir != "/") {
        std::ifstream file(dir + "/queue/rotational");
        if (file.is_open()) {
            int rotational = 0;
            file >> rotational;
            return rotational != 0;
        }
        dir = std::filesystem::path(dir).parent_path().string();
    }
    return false;
}
#endif

DiskInfo probe_disk(const std::string& path) {
    DiskInfo disk;
    disk.path = path;
    const uint64_t gb = 1024ull * 1024ull * 1024ull;

#if defined(_WIN32)
    ULARGE_INTEGER free_bytes;
    ULARGE_INTEGER total_bytes;
    ULARGE_INTEGER total_free;
    if (GetDiskFreeSpaceExA(path.c_str(), &free_bytes, &total_bytes,
                            &total_free)) {
        disk.total_gb = total_bytes.QuadPart / gb;
        disk.free_gb = free_bytes.QuadPart / gb;
    }
#elif defined(__linux__) || defined(__unix__)
    struct statvfs vfs;
    if (statvfs(path.c_str(), &vfs) == 0) {
        const uint64_t block = vfs.f_frsize > 0 ? vfs.f_frsize : vfs.f_bsize;
        disk.total_gb = static_cast<uint64_t>(vfs.f_blocks) * block / gb;
        disk.free_gb = static_cast<uint64_t>(vfs.f_bavail) * block / gb;
    }
#endif
#if defined(__linux__)
    disk.rotational = is_rotational(path);
#endif

    return disk;
}

// ============================================================================
// Платформенные источники CPU и памяти
// ============================================================================

#if defined(_WIN32)

CpuInfo probe_cpu_platform() {
    CpuInfo cpu;
    SYSTEM_INFO info;
    GetNativeSystemInfo(&info);
    cpu.logical_cores = static_cast<int>(info.dwNumberOfProcessors);

    // Физические ядра: по одной записи RelationProcessorCore на ядро.
    DWORD length = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
    if (length > 0) {
        std::vector<char> buffer(length);
        if (GetLogicalProcessorInformationEx(
                RelationProcessorCore,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
                    buffer.data()),
                &length)) {
            DWORD offset = 0;
            while (offset < length) {
                auto* entry =
                    reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
                        buffer.data() + offset);
                if (entry->Relationship == RelationProcessorCore) {
                    ++cpu.physical_cores;
                }
                offset += entry->Size;
            }
        }
    }
    if (cpu.physical_cores <= 0) {
        cpu.physical_cores = cpu.logical_cores;
    }

    ULONG highest = 0;
    cpu.numa_nodes = GetNumaHighestNodeNumber(&highest)
        ? static_cast<int>(highest) + 1 : 1;
    return cpu;
}

MemoryInfo probe_memory_platform() {
    MemoryInfo memory;
    MEMORYSTATUSEX status;
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status)) {
        const uint64_t mb = 1024ull * 1024ull;
        memory.total_mb = status.ullTotalPhys / mb;
        memory.available_mb = status.ullAvailPhys / mb;
        if (status.ullTotalPageFile > status.ullTotalPhys) {
            memory.swap_total_mb =
                (status.ullTotalPageFile - status.ullTotalPhys) / mb;
        }
        if (status.ullAvailPageFile > status.ullAvailPhys) {
            memory.swap_free_mb =
                (status.ullAvailPageFile - status.ullAvailPhys) / mb;
        }
    }
    return memory;
}

#elif defined(__APPLE__)

CpuInfo probe_cpu_platform() {
    CpuInfo cpu;
    int value = 0;
    size_t size = sizeof(value);
    if (sysctlbyname("hw.physicalcpu", &value, &size, nullptr, 0) == 0) {
        cpu.physical_cores = value;
    }
    size = sizeof(value);
    if (sysctlbyname("hw.logicalcpu", &value, &size, nullptr, 0) == 0) {
        cpu.logical_cores = value;
    }
    char brand[256] = {0};
    size = sizeof(brand);
    if (sysctlbyname("machdep.cpu.brand_string", brand, &size, nullptr, 0) == 0) {
        cpu.model = brand;
    }
    cpu.numa_nodes = 1;
    return cpu;
}

MemoryInfo probe_memory_platform() {
    MemoryInfo memory;
    uint64_t bytes = 0;
    size_t size = sizeof(bytes);
    if (sysctlbyname("hw.memsize", &bytes, &size, nullptr, 0) == 0) {
        memory.total_mb = bytes / (1024 * 1024);
    }
    // Доступную RAM и swap у macOS берём через vm.swapusage для swap;
    // available оставляем 0: планировщик тогда использует total.
    struct xsw_usage swap;
    size = sizeof(swap);
    if (sysctlbyname("vm.swapusage", &swap, &size, nullptr, 0) == 0) {
        memory.swap_total_mb = swap.xsu_total / (1024 * 1024);
        memory.swap_free_mb = swap.xsu_avail / (1024 * 1024);
    }
    return memory;
}

#else // Linux и прочие Unix

CpuInfo probe_cpu_platform() {
    CpuInfo cpu = SystemProbe::parse_cpuinfo(read_file("/proc/cpuinfo"));
#if defined(__linux__)
    cpu.numa_nodes = count_numa_nodes();
#endif
    return cpu;
}

MemoryInfo probe_memory_platform() {
    const std::string meminfo = read_file("/proc/meminfo");
    if (!meminfo.empty()) {
        return SystemProbe::parse_meminfo(meminfo);
    }
    // Фолбэк для Unix без /proc: объём физической памяти из sysconf.
    MemoryInfo memory;
    const long page_size = sysconf(_SC_PAGESIZE);
    if (page_size > 0) {
        const long pages = sysconf(_SC_PHYS_PAGES);
        if (pages > 0) {
            memory.total_mb =
                static_cast<uint64_t>(pages) * page_size / (1024 * 1024);
        }
        const long available = sysconf(_SC_AVPHYS_PAGES);
        if (available > 0) {
            memory.available_mb =
                static_cast<uint64_t>(available) * page_size / (1024 * 1024);
        }
    }
    return memory;
}

#endif

MemoryInfo apply_memlock_limit(MemoryInfo memory) {
#if defined(_WIN32)
    // rlimit нет: VirtualLock ограничен рабочим набором процесса.
    memory.memlock_unlimited = true;
#else
    struct rlimit limit;
    if (getrlimit(RLIMIT_MEMLOCK, &limit) == 0) {
        if (limit.rlim_cur == RLIM_INFINITY) {
            memory.memlock_unlimited = true;
        } else {
            memory.memlock_limit_kb =
                static_cast<uint64_t>(limit.rlim_cur) / 1024;
        }
    }
#endif
    return memory;
}

std::vector<GpuInfo> probe_gpus(const std::string& llama_server_path) {
    // 1) Список устройств самой сборки llama-server: точнее вендорных утилит.
    if (!llama_server_path.empty()) {
        const std::string output = run_command(
            "'" + llama_server_path + "' --list-devices 2>/dev/null");
        if (!output.empty()) {
            auto gpus = SystemProbe::parse_list_devices(output);
            if (!gpus.empty()) {
                return gpus;
            }
        }
    }
    // 2) Фолбэк для NVIDIA без llama-server под рукой.
    const std::string output = run_command(
        "nvidia-smi --query-gpu=name,memory.total,memory.free "
        "--format=csv,noheader,nounits 2>/dev/null");
    if (!output.empty()) {
        return SystemProbe::parse_nvidia_smi(output);
    }
    return {};
}

// Выделенная VRAM из sysfs. У APU amdgpu она крошечная (carve-out),
// а основная «видеопамять» приходит из GTT, то есть из системной RAM.
uint64_t probe_dedicated_vram_mb() {
#if defined(__linux__)
    uint64_t best = 0;
    for (int i = 0; i < 16; ++i) {
        const std::string path = "/sys/class/drm/card" + std::to_string(i) +
                                 "/device/mem_info_vram_total";
        const std::string text = read_file(path);
        if (!text.empty()) {
            best = std::max(best, to_u64(trim(text)) / (1024 * 1024));
        }
    }
    return best;
#else
    return 0;
#endif
}

} // namespace

// ============================================================================
// SystemProfile
// ============================================================================

bool SystemProfile::has_shared_gpu() const {
    return std::any_of(gpus.begin(), gpus.end(),
                       [](const GpuInfo& gpu) { return gpu.shared_memory; });
}

uint64_t SystemProfile::total_vram_mb() const {
    uint64_t total = 0;
    for (const auto& gpu : gpus) {
        total += gpu.vram_total_mb;
    }
    return total;
}

uint64_t SystemProfile::free_vram_mb() const {
    uint64_t free = 0;
    for (const auto& gpu : gpus) {
        free += gpu.vram_free_mb;
    }
    return free;
}

int SystemProfile::suggested_threads() const {
    if (cpu.physical_cores > 0) {
        return cpu.physical_cores;
    }
    return cpu.logical_cores > 0 ? cpu.logical_cores : 1;
}

int SystemProfile::suggested_batch_threads() const {
    return cpu.logical_cores > 0 ? cpu.logical_cores : suggested_threads();
}

// ============================================================================
// Чистые парсеры
// ============================================================================

CpuInfo SystemProbe::parse_cpuinfo(const std::string& text) {
    CpuInfo info;
    std::map<std::string, std::string> block;
    std::set<std::pair<int, int>> physical_core_ids;
    int logical_cores = 0;
    int cores_per_socket = 0;
    double max_mhz = 0.0;

    auto flush = [&]() {
        if (block.empty()) {
            return;
        }
        if (block.count("processor")) {
            ++logical_cores;
        }
        if (info.model.empty() && block.count("model name")) {
            info.model = block["model name"];
        }
        if (block.count("core id")) {
            const int package = block.count("physical id")
                ? to_int(block["physical id"]) : 0;
            physical_core_ids.insert({package, to_int(block["core id"])});
        } else if (block.count("cpu cores")) {
            cores_per_socket = std::max(cores_per_socket,
                                        to_int(block["cpu cores"]));
        }
        if (block.count("cpu MHz")) {
            max_mhz = std::max(max_mhz, std::atof(block["cpu MHz"].c_str()));
        }
        block.clear();
    };

    std::istringstream input(text);
    std::string line;
    while (std::getline(input, line)) {
        if (trim(line).empty()) {
            flush();
            continue;
        }
        const size_t colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        const std::string key = trim(line.substr(0, colon));
        const std::string value = trim(line.substr(colon + 1));
        if (key == "processor" && block.count("processor")) {
            flush();
        }
        block[key] = value;
    }
    flush();

    info.logical_cores = logical_cores;
    if (!physical_core_ids.empty()) {
        info.physical_cores = static_cast<int>(physical_core_ids.size());
    } else if (cores_per_socket > 0) {
        info.physical_cores = cores_per_socket;
    }
    if (info.physical_cores <= 0) {
        info.physical_cores = info.logical_cores;
    }
    if (info.logical_cores <= 0) {
        info.logical_cores = info.physical_cores;
    }
    info.max_mhz = static_cast<int>(max_mhz + 0.5);
    return info;
}

std::vector<int> SystemProbe::parse_cpu_list(const std::string& list) {
    std::vector<int> cpus;
    std::istringstream input(list);
    std::string token;
    while (std::getline(input, token, ',')) {
        token = trim(token);
        if (token.empty()) {
            continue;
        }
        const size_t dash = token.find('-');
        if (dash == std::string::npos) {
            cpus.push_back(to_int(token));
            continue;
        }
        const int lo = to_int(token.substr(0, dash));
        const int hi = to_int(token.substr(dash + 1));
        for (int cpu = lo; cpu <= hi; ++cpu) {
            cpus.push_back(cpu);
        }
    }
    return cpus;
}

MemoryInfo SystemProbe::parse_meminfo(const std::string& text) {
    MemoryInfo info;
    uint64_t free_mb = 0;
    uint64_t buffers_mb = 0;
    uint64_t cached_mb = 0;
    bool has_available = false;

    std::istringstream input(text);
    std::string line;
    while (std::getline(input, line)) {
        const size_t colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        const std::string key = trim(line.substr(0, colon));
        // Значения meminfo в КБ, суффикс "kB" отбрасывается strtoull.
        const uint64_t kb = to_u64(trim(line.substr(colon + 1)));
        const uint64_t mb = kb / 1024;

        if (key == "MemTotal") {
            info.total_mb = mb;
        } else if (key == "MemAvailable") {
            info.available_mb = mb;
            has_available = true;
        } else if (key == "MemFree") {
            free_mb = mb;
        } else if (key == "Buffers") {
            buffers_mb = mb;
        } else if (key == "Cached") {
            cached_mb = mb;
        } else if (key == "SwapTotal") {
            info.swap_total_mb = mb;
        } else if (key == "SwapFree") {
            info.swap_free_mb = mb;
        }
    }

    // Старые ядра не знают MemAvailable: приближаемся Free+Buffers+Cached.
    if (!has_available) {
        info.available_mb = free_mb + buffers_mb + cached_mb;
    }
    return info;
}

std::vector<GpuInfo> SystemProbe::parse_list_devices(const std::string& output) {
    std::vector<GpuInfo> gpus;
    std::istringstream input(output);
    std::string line;
    while (std::getline(input, line)) {
        line = trim(line);
        const size_t colon = line.find(':');
        if (colon == std::string::npos) {
            continue; // заголовок "Available devices:"
        }

        GpuInfo gpu;
        gpu.backend = trim(line.substr(0, colon));
        std::string rest = trim(line.substr(colon + 1));
        // Заголовок "Available devices:" тоже содержит двоеточие, но у него
        // нет второй части; CPU в списке — не ускоритель.
        if (gpu.backend.empty() || rest.empty() ||
            gpu.backend.rfind("CPU", 0) == 0) {
            continue;
        }

        // Хвост памяти: "(4211 MiB, 3899 MiB free)". Имя может само
        // содержать скобки ("(RADV STONEY)"), поэтому ищем с конца.
        const size_t mem_pos = rest.rfind(" (");
        if (mem_pos != std::string::npos) {
            unsigned long long total = 0;
            unsigned long long free = 0;
            if (std::sscanf(rest.c_str() + mem_pos, " (%llu MiB, %llu MiB free)",
                           &total, &free) == 2) {
                gpu.vram_total_mb = total;
                gpu.vram_free_mb = free;
                rest = trim(rest.substr(0, mem_pos));
            }
        }
        gpu.name = rest;
        gpus.push_back(gpu);
    }
    return gpus;
}

std::vector<GpuInfo> SystemProbe::parse_nvidia_smi(const std::string& output) {
    std::vector<GpuInfo> gpus;
    std::istringstream input(output);
    std::string line;
    int index = 0;
    while (std::getline(input, line)) {
        line = trim(line);
        if (line.empty()) {
            continue;
        }
        // Формат: "NVIDIA GeForce RTX 4060, 8188, 7000"
        const size_t first = line.find(',');
        if (first == std::string::npos) {
            continue;
        }
        const size_t second = line.find(',', first + 1);
        if (second == std::string::npos) {
            continue;
        }
        GpuInfo gpu;
        gpu.backend = "CUDA" + std::to_string(index++);
        gpu.name = trim(line.substr(0, first));
        gpu.vram_total_mb = to_u64(trim(line.substr(first + 1, second - first - 1)));
        gpu.vram_free_mb = to_u64(trim(line.substr(second + 1)));
        gpus.push_back(gpu);
    }
    return gpus;
}

void SystemProbe::mark_shared_memory(std::vector<GpuInfo>& gpus,
                                     uint64_t system_ram_mb,
                                     uint64_t dedicated_vram_mb) {
    for (auto& gpu : gpus) {
        // Apple: Metal на unified memory, отдельной VRAM нет по определению.
        if (gpu.backend.rfind("Metal", 0) == 0) {
            gpu.shared_memory = true;
            continue;
        }
        if (gpu.vram_total_mb == 0) {
            continue;
        }
        if (dedicated_vram_mb > 0) {
            // Отчёт заметно больше выделенной VRAM: остальное пришло из GTT,
            // то есть из системной памяти.
            gpu.shared_memory = gpu.vram_total_mb > dedicated_vram_mb + 256;
            continue;
        }
        // Без sysfs: VRAM, сопоставимая с RAM, почти наверняка общая.
        gpu.shared_memory =
            system_ram_mb > 0 && gpu.vram_total_mb * 10 >= system_ram_mb * 4;
    }
}

// ============================================================================
// Реальная проба
// ============================================================================

SystemProfile SystemProbe::probe(const std::string& model_path,
                                 const std::string& llama_server_path) {
    SystemProfile profile;

    // --- CPU ---
    profile.cpu = probe_cpu_platform();
    if (profile.cpu.logical_cores <= 0) {
        profile.cpu.logical_cores =
            static_cast<int>(std::thread::hardware_concurrency());
    }
    if (profile.cpu.physical_cores <= 0) {
        profile.cpu.physical_cores = profile.cpu.logical_cores;
    }
    if (profile.cpu.numa_nodes <= 0) {
        profile.cpu.numa_nodes = 1;
    }

    // --- Память ---
    profile.memory = apply_memlock_limit(probe_memory_platform());

    // --- GPU ---
    profile.gpus = probe_gpus(llama_server_path);
    SystemProbe::mark_shared_memory(profile.gpus, profile.memory.total_mb,
                                    probe_dedicated_vram_mb());

    // --- Диск ---
    std::string disk_path = "/";
    if (!model_path.empty()) {
        std::error_code ec;
        const std::filesystem::path model(model_path);
        if (std::filesystem::is_directory(model, ec)) {
            disk_path = model.string();
        } else if (!model.parent_path().empty()) {
            disk_path = model.parent_path().string();
        } else {
            disk_path = ".";
        }
    }
    profile.disks.push_back(probe_disk(disk_path));

    return profile;
}

std::string SystemProbe::default_cache_dir() {
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) {
        return (std::filesystem::path(xdg) / "llama-gui").string();
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return (std::filesystem::path(home) / ".cache" / "llama-gui").string();
    }
    return ".";
}

// ============================================================================
// JSON и кэш
// ============================================================================

std::string SystemProbe::to_json(const SystemProfile& profile) {
    nlohmann::json j;
    j["schema_version"] = profile.schema_version;

    j["cpu"] = {
        {"model", profile.cpu.model},
        {"physical_cores", profile.cpu.physical_cores},
        {"logical_cores", profile.cpu.logical_cores},
        {"numa_nodes", profile.cpu.numa_nodes},
        {"max_mhz", profile.cpu.max_mhz},
    };

    j["memory"] = {
        {"total_mb", profile.memory.total_mb},
        {"available_mb", profile.memory.available_mb},
        {"swap_total_mb", profile.memory.swap_total_mb},
        {"swap_free_mb", profile.memory.swap_free_mb},
        {"memlock_limit_kb", profile.memory.memlock_limit_kb},
        {"memlock_unlimited", profile.memory.memlock_unlimited},
    };

    j["gpus"] = nlohmann::json::array();
    for (const auto& gpu : profile.gpus) {
        j["gpus"].push_back({
            {"backend", gpu.backend},
            {"name", gpu.name},
            {"vram_total_mb", gpu.vram_total_mb},
            {"vram_free_mb", gpu.vram_free_mb},
            {"shared_memory", gpu.shared_memory},
        });
    }

    j["disks"] = nlohmann::json::array();
    for (const auto& disk : profile.disks) {
        j["disks"].push_back({
            {"path", disk.path},
            {"total_gb", disk.total_gb},
            {"free_gb", disk.free_gb},
            {"rotational", disk.rotational},
        });
    }

    return j.dump(2);
}

bool SystemProbe::from_json(const std::string& json_str, SystemProfile& profile) {
    try {
        const auto j = nlohmann::json::parse(json_str);
        if (!j.is_object()) {
            return false;
        }

        SystemProfile parsed;
        parsed.schema_version = j.value("schema_version", 1);

        if (j.contains("cpu") && j["cpu"].is_object()) {
            const auto& c = j["cpu"];
            parsed.cpu.model = c.value("model", std::string());
            parsed.cpu.physical_cores = c.value("physical_cores", 0);
            parsed.cpu.logical_cores = c.value("logical_cores", 0);
            parsed.cpu.numa_nodes = c.value("numa_nodes", 0);
            parsed.cpu.max_mhz = c.value("max_mhz", 0);
        }

        if (j.contains("memory") && j["memory"].is_object()) {
            const auto& m = j["memory"];
            parsed.memory.total_mb = m.value("total_mb", static_cast<uint64_t>(0));
            parsed.memory.available_mb = m.value("available_mb", static_cast<uint64_t>(0));
            parsed.memory.swap_total_mb = m.value("swap_total_mb", static_cast<uint64_t>(0));
            parsed.memory.swap_free_mb = m.value("swap_free_mb", static_cast<uint64_t>(0));
            parsed.memory.memlock_limit_kb = m.value("memlock_limit_kb", static_cast<uint64_t>(0));
            parsed.memory.memlock_unlimited = m.value("memlock_unlimited", false);
        }

        if (j.contains("gpus") && j["gpus"].is_array()) {
            for (const auto& g : j["gpus"]) {
                GpuInfo gpu;
                gpu.backend = g.value("backend", std::string());
                gpu.name = g.value("name", std::string());
                gpu.vram_total_mb = g.value("vram_total_mb", static_cast<uint64_t>(0));
                gpu.vram_free_mb = g.value("vram_free_mb", static_cast<uint64_t>(0));
                gpu.shared_memory = g.value("shared_memory", false);
                parsed.gpus.push_back(gpu);
            }
        }

        if (j.contains("disks") && j["disks"].is_array()) {
            for (const auto& d : j["disks"]) {
                DiskInfo disk;
                disk.path = d.value("path", std::string());
                disk.total_gb = d.value("total_gb", static_cast<uint64_t>(0));
                disk.free_gb = d.value("free_gb", static_cast<uint64_t>(0));
                disk.rotational = d.value("rotational", false);
                parsed.disks.push_back(disk);
            }
        }

        profile = parsed;
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool SystemProbe::save(const std::string& path, const SystemProfile& profile) {
    std::error_code ec;
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }
    std::ofstream file(path);
    if (!file.is_open()) {
        return false;
    }
    file << to_json(profile);
    return file.good();
}

bool SystemProbe::load(const std::string& path, SystemProfile& profile) {
    const std::string content = read_file(path);
    if (content.empty()) {
        return false;
    }
    return from_json(content, profile);
}

} // namespace core
} // namespace llama_gui

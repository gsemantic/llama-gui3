#include "../../include/core/system_probe.h"
#include "../test_framework.h"

#include <filesystem>
#include <sstream>
#include <string>
#include <unistd.h>

using namespace llama_gui::core;

namespace {

// Синтетический /proc/cpuinfo: packages сокетов по cores ядер с threads SMT.
std::string make_cpuinfo(int packages, int cores, int threads) {
    std::ostringstream out;
    int processor = 0;
    for (int pkg = 0; pkg < packages; ++pkg) {
        for (int core = 0; core < cores; ++core) {
            for (int thread = 0; thread < threads; ++thread) {
                out << "processor\t: " << processor++ << "\n"
                    << "vendor_id\t: GenuineIntel\n"
                    << "model name\t: Test CPU @ 3.00GHz\n"
                    << "physical id\t: " << pkg << "\n"
                    << "siblings\t: " << (packages * cores * threads) << "\n"
                    << "core id\t\t: " << core << "\n"
                    << "cpu cores\t: " << cores << "\n"
                    << "cpu MHz\t\t: 3200.000\n"
                    << "\n";
            }
        }
    }
    return out.str();
}

} // namespace

// Физические ядра считаются по парам (physical id, core id), а не по числу
// строк processor: SMT не должен удваивать потоки генерации.
void test_parse_cpuinfo_counts_physical_cores() {
    const CpuInfo cpu = SystemProbe::parse_cpuinfo(make_cpuinfo(2, 4, 2));

    TEST_ASSERT_EQUAL(cpu.model, std::string("Test CPU @ 3.00GHz"));
    TEST_ASSERT_EQUAL(cpu.physical_cores, 8);
    TEST_ASSERT_EQUAL(cpu.logical_cores, 16);
    TEST_ASSERT_EQUAL(cpu.max_mhz, 3200);
}

// Без core id остаётся поле cpu cores.
void test_parse_cpuinfo_falls_back_to_cpu_cores() {
    const std::string text =
        "processor\t: 0\n"
        "model name\t: Fallback CPU\n"
        "cpu cores\t: 6\n"
        "cpu MHz\t\t: 1200.000\n"
        "\n"
        "processor\t: 1\n"
        "model name\t: Fallback CPU\n"
        "cpu cores\t: 6\n"
        "cpu MHz\t\t: 1400.000\n";
    const CpuInfo cpu = SystemProbe::parse_cpuinfo(text);

    TEST_ASSERT_EQUAL(cpu.physical_cores, 6);
    TEST_ASSERT_EQUAL(cpu.logical_cores, 2);
    TEST_ASSERT_EQUAL(cpu.max_mhz, 1400);
}

// Пустой/битый текст не должен давать отрицательных значений.
void test_parse_cpuinfo_empty() {
    const CpuInfo cpu = SystemProbe::parse_cpuinfo("");
    TEST_ASSERT_EQUAL(cpu.physical_cores, 0);
    TEST_ASSERT_EQUAL(cpu.logical_cores, 0);
}

void test_parse_cpu_list() {
    const std::vector<int> cpus = SystemProbe::parse_cpu_list("0-3,8-11,15");
    TEST_ASSERT_EQUAL(cpus.size(), static_cast<size_t>(9));
    TEST_ASSERT_EQUAL(cpus.front(), 0);
    TEST_ASSERT_EQUAL(cpus.at(4), 8);
    TEST_ASSERT_EQUAL(cpus.back(), 15);
    TEST_ASSERT_TRUE(SystemProbe::parse_cpu_list("").empty());
}

void test_parse_meminfo() {
    const std::string text =
        "MemTotal:       16777216 kB\n"
        "MemFree:         1048576 kB\n"
        "MemAvailable:    8388608 kB\n"
        "Buffers:          524288 kB\n"
        "Cached:          2097152 kB\n"
        "SwapTotal:       4194304 kB\n"
        "SwapFree:        2097152 kB\n";
    const MemoryInfo mem = SystemProbe::parse_meminfo(text);

    TEST_ASSERT_EQUAL(mem.total_mb, static_cast<uint64_t>(16384));
    TEST_ASSERT_EQUAL(mem.available_mb, static_cast<uint64_t>(8192));
    TEST_ASSERT_EQUAL(mem.swap_total_mb, static_cast<uint64_t>(4096));
    TEST_ASSERT_EQUAL(mem.swap_free_mb, static_cast<uint64_t>(2048));
}

// Старые ядра не отдают MemAvailable: приближение Free+Buffers+Cached.
void test_parse_meminfo_without_available() {
    const std::string text =
        "MemTotal:       4194304 kB\n"
        "MemFree:         1048576 kB\n"
        "Buffers:          524288 kB\n"
        "Cached:          2097152 kB\n";
    const MemoryInfo mem = SystemProbe::parse_meminfo(text);

    TEST_ASSERT_EQUAL(mem.total_mb, static_cast<uint64_t>(4096));
    TEST_ASSERT_EQUAL(mem.available_mb, static_cast<uint64_t>(3584));
}

// Реальный формат b7472: имя устройства само содержит скобки.
void test_parse_list_devices() {
    const std::string text =
        "Available devices:\n"
        "  Vulkan0: AMD Radeon R5 Graphics (RADV STONEY) (4211 MiB, 3899 MiB free)\n"
        "  CUDA0: NVIDIA GeForce RTX 4060 (8188 MiB, 7000 MiB free)\n"
        "  CPU: Test CPU (16 cores, 32 threads)\n";
    const auto gpus = SystemProbe::parse_list_devices(text);

    TEST_ASSERT_EQUAL(gpus.size(), static_cast<size_t>(2));
    TEST_ASSERT_EQUAL(gpus[0].backend, std::string("Vulkan0"));
    TEST_ASSERT_EQUAL(gpus[0].name, std::string("AMD Radeon R5 Graphics (RADV STONEY)"));
    TEST_ASSERT_EQUAL(gpus[0].vram_total_mb, static_cast<uint64_t>(4211));
    TEST_ASSERT_EQUAL(gpus[0].vram_free_mb, static_cast<uint64_t>(3899));
    TEST_ASSERT_EQUAL(gpus[1].backend, std::string("CUDA0"));
    TEST_ASSERT_EQUAL(gpus[1].vram_total_mb, static_cast<uint64_t>(8188));
}

void test_parse_nvidia_smi() {
    const std::string text =
        "NVIDIA GeForce RTX 4060, 8188, 7000\n"
        "NVIDIA GeForce RTX 3060, 12288, 11000\n";
    const auto gpus = SystemProbe::parse_nvidia_smi(text);

    TEST_ASSERT_EQUAL(gpus.size(), static_cast<size_t>(2));
    TEST_ASSERT_EQUAL(gpus[0].backend, std::string("CUDA0"));
    TEST_ASSERT_EQUAL(gpus[0].name, std::string("NVIDIA GeForce RTX 4060"));
    TEST_ASSERT_EQUAL(gpus[0].vram_total_mb, static_cast<uint64_t>(8188));
    TEST_ASSERT_EQUAL(gpus[1].backend, std::string("CUDA1"));
    TEST_ASSERT_EQUAL(gpus[1].vram_free_mb, static_cast<uint64_t>(11000));
}

// iGPU: отчёт о VRAM больше выделенного carve-out => память общая с RAM.
void test_mark_shared_memory_apu() {
    std::vector<GpuInfo> gpus = {{"Vulkan0", "AMD Radeon R5", 4211, 3927, false}};
    SystemProbe::mark_shared_memory(gpus, 7398, 512);
    TEST_ASSERT_TRUE(gpus[0].shared_memory);

    // Дискретная карта: отчёт совпадает с выделенной VRAM.
    std::vector<GpuInfo> dgpu = {{"CUDA0", "RTX 4060", 8188, 7000, false}};
    SystemProbe::mark_shared_memory(dgpu, 16384, 8188);
    TEST_ASSERT_FALSE(dgpu[0].shared_memory);

    // Apple Silicon: Metal всегда unified memory.
    std::vector<GpuInfo> metal = {{"Metal0", "Apple M2", 8000, 6000, false}};
    SystemProbe::mark_shared_memory(metal, 16384, 0);
    TEST_ASSERT_TRUE(metal[0].shared_memory);

    // Без sysfs остаётся эвристика «VRAM сопоставима с RAM».
    std::vector<GpuInfo> guessed = {{"Vulkan0", "Unknown", 8192, 8192, false}};
    SystemProbe::mark_shared_memory(guessed, 16384, 0);
    TEST_ASSERT_TRUE(guessed[0].shared_memory);
}

// Сводные helpers: потоки и суммарная VRAM.
void test_profile_helpers() {
    SystemProfile profile;
    profile.cpu.physical_cores = 8;
    profile.cpu.logical_cores = 16;
    profile.gpus.push_back({"CUDA0", "GPU A", 8000, 6000});
    profile.gpus.push_back({"CUDA1", "GPU B", 4000, 1000});

    TEST_ASSERT_EQUAL(profile.suggested_threads(), 8);
    TEST_ASSERT_EQUAL(profile.suggested_batch_threads(), 16);
    TEST_ASSERT_EQUAL(profile.total_vram_mb(), static_cast<uint64_t>(12000));
    TEST_ASSERT_EQUAL(profile.free_vram_mb(), static_cast<uint64_t>(7000));
    TEST_ASSERT_TRUE(profile.has_gpu());
    TEST_ASSERT_FALSE(profile.has_shared_gpu());
    profile.gpus[0].shared_memory = true;
    TEST_ASSERT_TRUE(profile.has_shared_gpu());

    // Без физических ядер генерация идёт на логических.
    profile.cpu.physical_cores = 0;
    TEST_ASSERT_EQUAL(profile.suggested_threads(), 16);

    MemoryInfo mem;
    mem.available_mb = 4096;
    TEST_ASSERT_EQUAL(mem.usable_mb(1536), static_cast<uint64_t>(2560));
    TEST_ASSERT_EQUAL(mem.usable_mb(8192), static_cast<uint64_t>(0));
}

void test_json_roundtrip() {
    SystemProfile profile;
    profile.cpu = {"Test CPU", 8, 16, 2, 3200};
    profile.memory = {16384, 8192, 4096, 2048, 64, false};
    profile.gpus.push_back({"Vulkan0", "GPU (RADV)", 4211, 3899, true});
    profile.disks.push_back({"/home", 500, 200, true});

    SystemProfile loaded;
    TEST_ASSERT_TRUE(SystemProbe::from_json(SystemProbe::to_json(profile), loaded));

    TEST_ASSERT_EQUAL(loaded.cpu.model, std::string("Test CPU"));
    TEST_ASSERT_EQUAL(loaded.cpu.physical_cores, 8);
    TEST_ASSERT_EQUAL(loaded.cpu.numa_nodes, 2);
    TEST_ASSERT_EQUAL(loaded.memory.available_mb, static_cast<uint64_t>(8192));
    TEST_ASSERT_EQUAL(loaded.memory.memlock_limit_kb, static_cast<uint64_t>(64));
    TEST_ASSERT_EQUAL(loaded.gpus.size(), static_cast<size_t>(1));
    TEST_ASSERT_EQUAL(loaded.gpus[0].name, std::string("GPU (RADV)"));
    TEST_ASSERT_TRUE(loaded.gpus[0].shared_memory);
    TEST_ASSERT_EQUAL(loaded.disks.size(), static_cast<size_t>(1));
    TEST_ASSERT_TRUE(loaded.disks[0].rotational);
}

void test_invalid_json_is_rejected() {
    SystemProfile profile;
    TEST_ASSERT_FALSE(SystemProbe::from_json("{broken", profile));
    TEST_ASSERT_FALSE(SystemProbe::from_json("[1,2,3]", profile));
}

void test_save_and_load_cache() {
    SystemProfile profile;
    profile.cpu.model = "Cached CPU";
    profile.memory.total_mb = 123;
    profile.gpus.push_back({"CUDA0", "GPU", 100, 50});

    const std::string path = (std::filesystem::temp_directory_path() /
        ("llama_gui_system_probe_" + std::to_string(::getpid()) + ".json")).string();

    TEST_ASSERT_TRUE(SystemProbe::save(path, profile));

    SystemProfile loaded;
    TEST_ASSERT_TRUE(SystemProbe::load(path, loaded));
    TEST_ASSERT_EQUAL(loaded.cpu.model, std::string("Cached CPU"));
    TEST_ASSERT_EQUAL(loaded.memory.total_mb, static_cast<uint64_t>(123));
    TEST_ASSERT_EQUAL(loaded.gpus.size(), static_cast<size_t>(1));

    std::filesystem::remove(path);
    TEST_ASSERT_FALSE(SystemProbe::load(path, loaded));
}

// Реальная проба на текущей машине: значения не фиксируются, проверяется,
// что сбор не падает и даёт осмысленный минимум.
void test_probe_smoke() {
    const SystemProfile profile = SystemProbe::probe();

    TEST_ASSERT_TRUE(profile.cpu.logical_cores >= 1);
    TEST_ASSERT_TRUE(profile.cpu.physical_cores >= 1);
    TEST_ASSERT_TRUE(profile.cpu.numa_nodes >= 1);
#if defined(__linux__)
    TEST_ASSERT_TRUE(profile.memory.total_mb > 0);
    TEST_ASSERT_EQUAL(profile.disks.size(), static_cast<size_t>(1));
#endif
}

int main() {
    REGISTER_TEST(test_parse_cpuinfo_counts_physical_cores);
    REGISTER_TEST(test_parse_cpuinfo_falls_back_to_cpu_cores);
    REGISTER_TEST(test_parse_cpuinfo_empty);
    REGISTER_TEST(test_parse_cpu_list);
    REGISTER_TEST(test_parse_meminfo);
    REGISTER_TEST(test_parse_meminfo_without_available);
    REGISTER_TEST(test_parse_list_devices);
    REGISTER_TEST(test_parse_nvidia_smi);
    REGISTER_TEST(test_mark_shared_memory_apu);
    REGISTER_TEST(test_profile_helpers);
    REGISTER_TEST(test_json_roundtrip);
    REGISTER_TEST(test_invalid_json_is_rejected);
    REGISTER_TEST(test_save_and_load_cache);
    REGISTER_TEST(test_probe_smoke);
    return test::TestRunner::instance().run();
}

#include "../../include/bench/bench_types.h"
#include "../test_framework.h"

#include <string>

using namespace llama_gui::bench;

// Флаги разбираются из справки: MoE-опции есть не в каждой сборке
// llama-bench, а неизвестный флаг завершает прогон ошибкой.
void test_parse_help_flags() {
    const std::string help =
        "  -ngl, --n-gpu-layers <n>                          (default: -1)\n"
        "  -ncmoe, --n-cpu-moe <n>                           (default: 0)\n"
        "  -nkvo, --no-kv-offload <0|1>                      (default: 0)\n"
        "  -lm, --load-mode <auto|none|mmap|mlock>           (default: auto)\n";

    const BenchCapabilities caps = BenchCapabilities::parse_help(help);
    TEST_ASSERT_TRUE(caps.supports("--n-cpu-moe"));
    TEST_ASSERT_TRUE(caps.supports("-ncmoe"));
    TEST_ASSERT_TRUE(caps.supports("--no-kv-offload"));
    TEST_ASSERT_TRUE(caps.supports("-lm"));
    TEST_ASSERT_FALSE(caps.supports("--cpu-moe"));
}

// Помощь недоступна: не отнимаем настройки, которые, возможно, есть.
void test_empty_help_supports_everything() {
    const BenchCapabilities caps;
    TEST_ASSERT_TRUE(caps.supports("--cpu-moe"));
    TEST_ASSERT_TRUE(caps.supports("--n-cpu-moe"));
}

// Неподдерживаемый флаг переводится в эквивалент, а не роняет прогон.
void test_adapt_translates_flags() {
    // Сборка без --cpu-moe, но с -ncmoe: все слои на CPU.
    const BenchCapabilities caps = BenchCapabilities::parse_help(
        "  -ncmoe, --n-cpu-moe <n>\n"
        "  -lm, --load-mode <auto|none|mmap|mlock>\n");
    BenchTestParams params;
    params.cpu_moe = true;
    caps.adapt(params, 32);
    TEST_ASSERT_FALSE(params.cpu_moe);
    TEST_ASSERT_EQUAL(params.n_cpu_moe, 32);

    // Наоборот: сборка без -ncmoe получает --cpu-moe.
    const BenchCapabilities old = BenchCapabilities::parse_help(
        "  --cpu-moe\n");
    BenchTestParams reverse;
    reverse.n_cpu_moe = 8;
    old.adapt(reverse, 32);
    TEST_ASSERT_TRUE(reverse.cpu_moe);
    TEST_ASSERT_EQUAL(reverse.n_cpu_moe, 0);

    // mlock снимается, если -lm этой сборке неизвестен.
    const BenchCapabilities no_lm = BenchCapabilities::parse_help(
        "  -ngl, --n-gpu-layers <n>\n");
    BenchTestParams mlock_params;
    mlock_params.mlock = true;
    no_lm.adapt(mlock_params, 32);
    TEST_ASSERT_FALSE(mlock_params.mlock);
}

int main() {
    REGISTER_TEST(test_parse_help_flags);
    REGISTER_TEST(test_empty_help_supports_everything);
    REGISTER_TEST(test_adapt_translates_flags);
    return test::TestRunner::instance().run();
}

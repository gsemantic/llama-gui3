#include "../../include/core/autotuner.h"
#include "../../include/core/model_performance_stats.h"
#include "../test_framework.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

using namespace llama_gui::core;

namespace {

HardwarePlan make_plan(uint64_t vram_mb = 8192) {
    HardwarePlan plan;

    plan.system.cpu = {"Test CPU", 8, 16, 1, 3200};
    plan.system.memory = {32768, 16384, 0, 0, 0, true};
    plan.system.gpus.push_back({"CUDA0", "Test GPU", vram_mb, vram_mb});
    plan.system.disks.push_back({"/", 2000, 1000, false});

    plan.model.path = "test.gguf";
    plan.model.name = "Tiny MoE";
    plan.model.architecture = "llama";
    plan.model.n_layer = 4;
    plan.model.n_expert = 8;
    plan.model.n_expert_used = 2;
    plan.model.n_embd = 128;
    plan.model.n_head = 4;
    plan.model.n_head_kv = 2;
    plan.model.n_ctx_train = 8192;
    plan.model.file_size = 20ull * 1024 * 1024 * 1024;  // 20 GiB
    plan.model.tensor_bytes = plan.model.file_size;
    plan.model.expert_bytes = 16ull * 1024 * 1024 * 1024;  // 16 GiB
    plan.model.attention_bytes = 2ull * 1024 * 1024 * 1024;

    plan.recommendation = plan_hardware(plan.system, plan.model, PlanOptions{});
    return plan;
}

AutotuneMeasurement measurement(bool success, double gen_tps,
                                double ttft_ms = 100.0) {
    AutotuneMeasurement m;
    m.success = success;
    m.gen_tps = gen_tps;
    m.prompt_tps = 100.0;
    m.ttft_ms = ttft_ms;
    m.tokens_generated = 128;
    m.duration_ms = 1000.0;
    if (!success) {
        m.error = "boom";
    }
    return m;
}

bool has_candidate(const AutotunePlan& plan, const std::string& label) {
    for (const auto& candidate : plan.candidates) {
        if (candidate.label == label) {
            return true;
        }
    }
    return false;
}

} // namespace

void test_candidates_from_plan() {
    const AutotunePlan plan = make_autotune_plan(make_plan());

    TEST_ASSERT_FALSE(plan.candidates.empty());
    TEST_ASSERT_TRUE(plan.candidates.size() <= 5);
    TEST_ASSERT_EQUAL(plan.candidates[0].label, std::string("baseline"));

    // SMT: логических ядер больше, чем физических.
    TEST_ASSERT_TRUE(has_candidate(plan, "threads=logical"));

    // Ограничение размера плана.
    const AutotunePlan short_plan = make_autotune_plan(make_plan(), 2);
    TEST_ASSERT_EQUAL(short_plan.candidates.size(), static_cast<size_t>(2));
    TEST_ASSERT_EQUAL(short_plan.candidates[0].label, std::string("baseline"));

    // Нет дублей по конфигурации.
    for (size_t i = 0; i < plan.candidates.size(); ++i) {
        for (size_t j = i + 1; j < plan.candidates.size(); ++j) {
            const auto& a = plan.candidates[i];
            const auto& b = plan.candidates[j];
            const bool same = a.n_gpu_layers == b.n_gpu_layers &&
                a.threads == b.threads && a.threads_batch == b.threads_batch &&
                a.n_cpu_moe == b.n_cpu_moe && a.cpu_moe == b.cpu_moe &&
                a.mlock == b.mlock && a.cache_type_k == b.cache_type_k;
            TEST_ASSERT_FALSE(same);
        }
    }
}

// Когда VRAM хватает на часть экспертов, есть смысл проверить и «все на CPU».
void test_moe_candidate_when_partial() {
    const AutotunePlan plan = make_autotune_plan(make_plan(24576));
    TEST_ASSERT_FALSE(plan.baseline.cpu_moe);
    TEST_ASSERT_TRUE(has_candidate(plan, "moe=cpu"));
}

void test_scoring_prefers_faster_generation() {
    const AutotuneMeasurement fast = measurement(true, 50.0);
    const AutotuneMeasurement slow = measurement(true, 20.0);
    const AutotuneMeasurement failed = measurement(false, 100.0);

    TEST_ASSERT_TRUE(score_autotune_measurement(fast) >
                     score_autotune_measurement(slow));
    TEST_ASSERT_EQUAL(score_autotune_measurement(failed), 0.0);
    TEST_ASSERT_EQUAL(score_autotune_measurement(AutotuneMeasurement{}), 0.0);

    // При равном TPS выигрывает меньший TTFT.
    const AutotuneMeasurement quick = measurement(true, 30.0, 50.0);
    const AutotuneMeasurement lazy = measurement(true, 30.0, 2000.0);
    TEST_ASSERT_TRUE(score_autotune_measurement(quick) >
                     score_autotune_measurement(lazy));
}

void test_best_result() {
    AutotuneResult first;
    first.measurement = measurement(true, 10.0);
    first.score = score_autotune_measurement(first.measurement);

    AutotuneResult second;
    second.measurement = measurement(true, 40.0);
    second.score = score_autotune_measurement(second.measurement);

    AutotuneResult failed;
    failed.measurement = measurement(false, 99.0);
    failed.score = score_autotune_measurement(failed.measurement);

    const std::vector<AutotuneResult> results = {first, second, failed};
    TEST_ASSERT_EQUAL(best_autotune_result(results), 1);

    const std::vector<AutotuneResult> none = {failed};
    TEST_ASSERT_EQUAL(best_autotune_result(none), -1);
    TEST_ASSERT_EQUAL(best_autotune_result({}), -1);
}

void test_apply_candidate() {
    Settings settings;

    AutotuneCandidate candidate;
    candidate.label = "test";
    candidate.n_gpu_layers = 12;
    candidate.threads = 6;
    candidate.threads_batch = 12;
    candidate.n_cpu_moe = 2;
    candidate.cpu_moe = false;
    candidate.mlock = true;
    candidate.cache_type_k = "q8_0";
    candidate.cache_type_v = "q8_0";

    apply_autotune_candidate(candidate, settings);

    TEST_ASSERT_EQUAL(settings.gpu().n_gpu_layers, 12);
    TEST_ASSERT_EQUAL(settings.gpu().n_cpu_moe, 2);
    TEST_ASSERT_TRUE(settings.gpu().mlock);
    TEST_ASSERT_EQUAL(settings.batch().threads, 6);
    TEST_ASSERT_EQUAL(settings.batch().threads_batch, 12);
    TEST_ASSERT_TRUE(settings.cache().cache_type_k == CacheSettings::CacheType::Q8_0);
}

void test_run_autotune_order_and_scores() {
    AutotunePlan plan;
    plan.candidates = {{"slow"}, {"good"}, {"bad"}};

    int calls = 0;
    const auto runner = [&](const AutotuneCandidate& candidate) {
        ++calls;
        if (candidate.label == "good") return measurement(true, 30.0);
        if (candidate.label == "bad") return measurement(false, 0.0);
        return measurement(true, 10.0);
    };

    const auto results = run_autotune(plan, runner);
    TEST_ASSERT_EQUAL(calls, 3);
    TEST_ASSERT_EQUAL(results.size(), static_cast<size_t>(3));
    TEST_ASSERT_EQUAL(results[0].candidate.label, std::string("slow"));
    TEST_ASSERT_EQUAL(best_autotune_result(results), 1);
}

// Две неудачи подряд останавливают перебор, успех сбрасывает счётчик.
void test_run_autotune_stops_after_failures() {
    AutotunePlan plan;
    plan.candidates = {{"bad1"}, {"bad2"}, {"good"}, {"bad3"}, {"bad4"}};

    const auto runner = [](const AutotuneCandidate& candidate) {
        if (candidate.label.rfind("bad", 0) == 0) return measurement(false, 0.0);
        return measurement(true, 20.0);
    };

    const auto results = run_autotune(plan, runner, 2);
    // bad1, bad2 -> стоп (good не успел).
    TEST_ASSERT_EQUAL(results.size(), static_cast<size_t>(2));

    AutotunePlan plan2;
    plan2.candidates = {{"bad1"}, {"good"}, {"bad2"}, {"bad3"}};
    const auto results2 = run_autotune(plan2, runner, 2);
    // bad1, good, bad2, bad3 -> стоп после второй пары.
    TEST_ASSERT_EQUAL(results2.size(), static_cast<size_t>(4));
}

void test_history_jsonl() {
    AutotuneResult result;
    result.candidate.label = "baseline";
    result.measurement = measurement(true, 42.0);
    result.score = score_autotune_measurement(result.measurement);

    const std::string json = autotune_result_json(result, true);
    TEST_ASSERT_TRUE(json.find("\"label\":\"baseline\"") != std::string::npos);
    TEST_ASSERT_TRUE(json.find("\"best\":true") != std::string::npos);
    TEST_ASSERT_TRUE(json.find("\"gen_tps\":42.0") != std::string::npos);
    TEST_ASSERT_TRUE(json.find("\n") == std::string::npos);  // одна строка

    const std::string dir = (std::filesystem::temp_directory_path() /
        ("llama_gui_autotune_" + std::to_string(::getpid()))).string();
    const std::string path = dir + "/history.jsonl";

    TEST_ASSERT_TRUE(append_autotune_history(path, result, true));
    TEST_ASSERT_TRUE(append_autotune_history(path, result, false));

    std::ifstream file(path);
    std::string line;
    int lines = 0;
    while (std::getline(file, line)) ++lines;
    TEST_ASSERT_EQUAL(lines, 2);

    std::filesystem::remove_all(dir);
}

void test_record_best_in_stats() {
    std::vector<AutotuneResult> results(2);
    results[0].measurement = measurement(true, 10.0);
    results[0].score = score_autotune_measurement(results[0].measurement);
    results[1].measurement = measurement(true, 50.0);
    results[1].score = score_autotune_measurement(results[1].measurement);

    ModelPerformanceManager stats;
    record_autotune_best(stats, "/tmp/autotune-model.gguf", results);

    TEST_ASSERT_EQUAL(stats.get_model_count(), static_cast<size_t>(1));
    const auto model = stats.get_model_stats("/tmp/autotune-model.gguf");
    TEST_ASSERT_EQUAL(model.total_generations, static_cast<size_t>(1));
    TEST_ASSERT_TRUE(model.avg_tokens_per_second > 0.0);
}

// mlock невозможен (RAM/RLIMIT): не генерируем кандидата, который всё равно
// не сможет заблокировать память, чтобы шум не выбрал его «лучшим».
void test_no_mlock_candidate_when_infeasible() {
    HardwarePlan plan = make_plan();
    plan.recommendation.mlock = false;
    plan.recommendation.mlock_feasible = false;
    const AutotunePlan tune = make_autotune_plan(plan);
    TEST_ASSERT_FALSE(has_candidate(tune, "mlock=on"));
}

int main() {
    REGISTER_TEST(test_candidates_from_plan);
    REGISTER_TEST(test_moe_candidate_when_partial);
    REGISTER_TEST(test_no_mlock_candidate_when_infeasible);
    REGISTER_TEST(test_scoring_prefers_faster_generation);
    REGISTER_TEST(test_best_result);
    REGISTER_TEST(test_apply_candidate);
    REGISTER_TEST(test_run_autotune_order_and_scores);
    REGISTER_TEST(test_run_autotune_stops_after_failures);
    REGISTER_TEST(test_history_jsonl);
    REGISTER_TEST(test_record_best_in_stats);
    return test::TestRunner::instance().run();
}

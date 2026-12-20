#include "../../include/core/gguf_inspector.h"
#include "../../include/core/chat_template_manager.h"
#include "../test_framework.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

using namespace llama_gui::core;

namespace {

/**
 * Минимальный писатель GGUF для фикстур: заголовок, KV-пары, оглавление
 * тензоров и секция данных. Данные тензоров не нужны — инспектор считает
 * размеры по offset, а не по содержимому.
 */
class GgufWriter {
public:
    explicit GgufWriter(const std::string& path)
        : out_(path, std::ios::binary) {}

    void raw(const char* data, size_t size) {
        out_.write(data, static_cast<std::streamsize>(size));
    }
    void u32(uint32_t value) { raw(reinterpret_cast<const char*>(&value), sizeof(value)); }
    void u64(uint64_t value) { raw(reinterpret_cast<const char*>(&value), sizeof(value)); }
    void str(const std::string& value) {
        u64(value.size());
        raw(value.data(), value.size());
    }

    void header(uint32_t version, uint64_t tensor_count, uint64_t kv_count) {
        raw("GGUF", 4);
        u32(version);
        u64(tensor_count);
        u64(kv_count);
    }

    void kv_string(const std::string& key, const std::string& value) {
        str(key);
        u32(8); // STRING
        str(value);
    }
    void kv_u32(const std::string& key, uint32_t value) {
        str(key);
        u32(4); // UINT32
        u32(value);
    }
    void kv_array_string(const std::string& key, const std::vector<std::string>& values) {
        str(key);
        u32(9); // ARRAY
        u32(8); // элементы STRING
        u64(values.size());
        for (const auto& value : values) {
            str(value);
        }
    }

    void tensor(const std::string& name, const std::vector<uint64_t>& dims,
                uint32_t type, uint64_t offset) {
        str(name);
        u32(static_cast<uint32_t>(dims.size()));
        for (const uint64_t dim : dims) {
            u64(dim);
        }
        u32(type);
        u64(offset);
    }

    void pad(uint64_t alignment) {
        const uint64_t position = static_cast<uint64_t>(
            static_cast<std::streamoff>(out_.tellp()));
        const uint64_t remainder = position % alignment;
        if (remainder != 0) {
            const std::vector<char> zeros(alignment - remainder, 0);
            raw(zeros.data(), zeros.size());
        }
    }
    void zeros(uint64_t count) {
        const std::vector<char> data(count, 0);
        raw(data.data(), data.size());
    }

    bool good() const { return out_.good(); }

private:
    std::ofstream out_;
};

std::string fixture_path(const std::string& suffix = ".gguf") {
    return (std::filesystem::temp_directory_path() /
        ("llama_gui_gguf_" + std::to_string(::getpid()) + suffix)).string();
}

/**
 * MoE-фикстура: 3 тензора (attention 100 Б, эксперты 200 Б, эмбеддинги
 * 100 Б) и метаданные с общим строковым массивом, чтобы проверить его
 * пропуск.
 */
std::string write_moe_fixture(bool with_metadata = true) {
    const std::string path = fixture_path();
    GgufWriter writer(path);

    const uint64_t kv_count = with_metadata ? 11 : 3;
    writer.header(3, 3, kv_count);

    writer.kv_string("general.name", "Tiny MoE");
    writer.kv_string("general.architecture", "llama");
    if (with_metadata) {
        writer.kv_u32("llama.block_count", 2);
        writer.kv_u32("llama.expert_count", 8);
        writer.kv_u32("llama.expert_used_count", 2);
        writer.kv_u32("llama.embedding_length", 64);
        writer.kv_u32("llama.attention.head_count", 4);
        writer.kv_u32("llama.attention.head_count_kv", 2);
        writer.kv_u32("llama.context_length", 8192);
        writer.kv_string("tokenizer.chat_template", "{{ messages }}");
    }
    // Массив строк в середине: парсер обязан его пропустить и не сбиться.
    writer.kv_array_string("tokenizer.ggml.tokens", {"a", "b", "c"});

    writer.tensor("blk.0.attn_q.weight", {64, 64}, 0, 0);
    writer.tensor("blk.0.ffn_gate_exps.weight", {64, 128, 8}, 0, 100);
    writer.tensor("token_embd.weight", {64, 1000}, 0, 300);

    writer.pad(32);
    writer.zeros(400);
    return path;
}

} // namespace

void test_reader_metadata_and_tensors() {
    const std::string path = write_moe_fixture();
    GgufReader reader;

    TEST_ASSERT_TRUE(reader.open(path));
    TEST_ASSERT_EQUAL(reader.version(), 3u);
    TEST_ASSERT_EQUAL(reader.tensors().size(), static_cast<size_t>(3));

    uint64_t experts = 0;
    TEST_ASSERT_TRUE(reader.get_u64("llama.expert_count", experts));
    TEST_ASSERT_EQUAL(experts, static_cast<uint64_t>(8));

    std::string tmpl;
    TEST_ASSERT_TRUE(reader.get_string("tokenizer.chat_template", tmpl));
    TEST_ASSERT_EQUAL(tmpl, std::string("{{ messages }}"));

    // Массив не материализуется, но его размер известен.
    const GgufValue* tokens = reader.find("tokenizer.ggml.tokens");
    TEST_ASSERT_TRUE(tokens != nullptr);
    TEST_ASSERT_EQUAL(tokens->array_size, static_cast<uint64_t>(3));

    TEST_ASSERT_TRUE(reader.has("general.name"));
    TEST_ASSERT_FALSE(reader.has("missing.key"));

    // Размеры тензоров: 0→100, 100→300, 300→конец данных (400).
    TEST_ASSERT_EQUAL(reader.tensors()[0].size_bytes, static_cast<uint64_t>(100));
    TEST_ASSERT_EQUAL(reader.tensors()[1].size_bytes, static_cast<uint64_t>(200));
    TEST_ASSERT_EQUAL(reader.tensors()[2].size_bytes, static_cast<uint64_t>(100));

    std::filesystem::remove(path);
}

void test_model_profile_moe() {
    clear_model_profile_cache();
    const std::string path = write_moe_fixture();
    const ModelProfile profile = inspect_model(path);

    TEST_ASSERT_TRUE(profile.valid());
    TEST_ASSERT_TRUE(profile.is_moe());
    TEST_ASSERT_EQUAL(profile.name, std::string("Tiny MoE"));
    TEST_ASSERT_EQUAL(profile.architecture, std::string("llama"));
    TEST_ASSERT_EQUAL(profile.n_layer, 2);
    TEST_ASSERT_EQUAL(profile.n_expert, 8);
    TEST_ASSERT_EQUAL(profile.n_expert_used, 2);
    TEST_ASSERT_EQUAL(profile.n_embd, 64);
    TEST_ASSERT_EQUAL(profile.n_head, 4);
    TEST_ASSERT_EQUAL(profile.n_head_kv, 2);
    TEST_ASSERT_EQUAL(profile.n_ctx_train, 8192);

    TEST_ASSERT_EQUAL(profile.attention_bytes, static_cast<uint64_t>(100));
    TEST_ASSERT_EQUAL(profile.expert_bytes, static_cast<uint64_t>(200));
    TEST_ASSERT_EQUAL(profile.embedding_bytes, static_cast<uint64_t>(100));
    TEST_ASSERT_EQUAL(profile.other_bytes, static_cast<uint64_t>(0));
    TEST_ASSERT_EQUAL(profile.tensor_bytes, static_cast<uint64_t>(400));
    TEST_ASSERT_TRUE(profile.expert_share() > 0.49 && profile.expert_share() < 0.51);

    std::filesystem::remove(path);
}

// Без метаданных число экспертов и слоёв выводится из имён и форм тензоров.
void test_model_profile_fallbacks() {
    clear_model_profile_cache();
    const std::string path = fixture_path("_fallback.gguf");
    {
        GgufWriter writer(path);
        writer.header(3, 2, 1);
        writer.kv_string("general.architecture", "llama");
        writer.tensor("blk.0.ffn_gate_exps.weight", {64, 128, 4}, 0, 0);
        writer.tensor("blk.1.attn_q.weight", {64, 64}, 0, 100);
        writer.pad(32);
        writer.zeros(200);
    }

    const ModelProfile profile = inspect_model(path);
    TEST_ASSERT_TRUE(profile.valid());
    TEST_ASSERT_TRUE(profile.is_moe());
    TEST_ASSERT_EQUAL(profile.n_expert, 4);
    TEST_ASSERT_EQUAL(profile.n_layer, 2);

    std::filesystem::remove(path);
}

// Chat template читается тем же инспектором, что и профиль модели.
void test_chat_template_uses_shared_reader() {
    const std::string path = write_moe_fixture();
    ChatTemplateManager::instance().clear_cache();

    const ChatTemplateResult result =
        ChatTemplateManager::instance().extract_from_gguf(path);

    TEST_ASSERT_TRUE(result.success);
    TEST_ASSERT_EQUAL(result.template_str, std::string("{{ messages }}"));
    TEST_ASSERT_EQUAL(result.model_name, std::string("Tiny MoE"));
    TEST_ASSERT_EQUAL(result.source, std::string("gguf"));

    std::filesystem::remove(path);
}

void test_invalid_gguf() {
    const std::string path = fixture_path("_bad.gguf");
    {
        std::ofstream file(path, std::ios::binary);
        file << "NOT A GGUF FILE";
    }

    GgufReader reader;
    TEST_ASSERT_FALSE(reader.open(path));
    TEST_ASSERT_FALSE(inspect_model(path).valid());

    std::filesystem::remove(path);
}

void test_missing_file() {
    GgufReader reader;
    TEST_ASSERT_FALSE(reader.open(fixture_path("_missing.gguf")));
    TEST_ASSERT_FALSE(inspect_model(fixture_path("_missing.gguf")).valid());
}

int main() {
    REGISTER_TEST(test_reader_metadata_and_tensors);
    REGISTER_TEST(test_model_profile_moe);
    REGISTER_TEST(test_model_profile_fallbacks);
    REGISTER_TEST(test_chat_template_uses_shared_reader);
    REGISTER_TEST(test_invalid_gguf);
    REGISTER_TEST(test_missing_file);
    return test::TestRunner::instance().run();
}

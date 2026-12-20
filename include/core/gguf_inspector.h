#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace llama_gui {
namespace core {

/**
 * @brief Типы значений GGUF-метаданных (по спецификации GGUF).
 */
enum class GgufType : uint32_t {
    Uint8 = 0,
    Int8 = 1,
    Uint16 = 2,
    Int16 = 3,
    Uint32 = 4,
    Int32 = 5,
    Float32 = 6,
    Bool = 7,
    String = 8,
    Array = 9,
    Uint64 = 10,
    Int64 = 11,
    Float64 = 12,
};

/**
 * @brief Одно значение метаданных.
 *
 * Массивы не материализуются (в GGUF это многомегабайтные словари
 * токенизатора): хранится только тип и число элементов.
 */
struct GgufValue {
    GgufType type = GgufType::Uint32;
    uint64_t array_size = 0;  ///< Для Array: количество элементов
    uint64_t u64 = 0;         ///< Целые беззнаковые и Bool
    int64_t i64 = 0;          ///< Целые знаковые
    double f64 = 0.0;         ///< Float32/Float64
    bool b = false;          ///< Bool
    std::string str;         ///< String
};

/**
 * @brief Описание тензора из GGUF (без данных).
 */
struct GgufTensorInfo {
    std::string name;
    std::vector<uint64_t> dims;
    uint32_t type = 0;       ///< ggml-тип
    uint64_t offset = 0;     ///< Смещение от начала данных
    uint64_t size_bytes = 0; ///< Вычислено по соседним offset и размеру файла
};

/**
 * @brief Чтение заголовка, метаданных и оглавления тензоров GGUF.
 *
 * Файл не загружается в память: читаются только метаданные и оглавление.
 */
class GgufReader {
public:
    /**
     * @brief Открыть и разобрать GGUF.
     * @return false если файл не GGUF, версия не поддерживается или он битый
     */
    bool open(const std::string& path);

    bool is_open() const { return version_ != 0; }
    uint32_t version() const { return version_; }
    uint64_t file_size() const { return file_size_; }
    uint64_t data_offset() const { return data_offset_; }
    const std::map<std::string, GgufValue>& metadata() const { return metadata_; }
    const std::vector<GgufTensorInfo>& tensors() const { return tensors_; }

    bool has(const std::string& key) const;
    const GgufValue* find(const std::string& key) const;
    bool get_string(const std::string& key, std::string& out) const;
    bool get_u64(const std::string& key, uint64_t& out) const;
    bool get_i64(const std::string& key, int64_t& out) const;
    bool get_f64(const std::string& key, double& out) const;

private:
    std::map<std::string, GgufValue> metadata_;
    std::vector<GgufTensorInfo> tensors_;
    uint32_t version_ = 0;
    uint64_t file_size_ = 0;
    uint64_t data_offset_ = 0;
};

/**
 * @brief Профиль модели, собранный из GGUF без её загрузки.
 *
 * Размеры тензоров сгруппированы по классам: для MoE главное — сколько
 * занимают эксперты по сравнению со вниманием и эмбеддингами.
 */
struct ModelProfile {
    std::string path;
    std::string name;
    std::string architecture;

    int n_layer = 0;
    int n_expert = 0;       ///< Всего экспертов в слое (0 = dense)
    int n_expert_used = 0;  ///< Экспертов на токен
    int n_embd = 0;
    int n_head = 0;
    int n_head_kv = 0;  ///< KV-головы (GQA); 0 = как n_head
    int n_ctx_train = 0;

    uint64_t file_size = 0;
    uint64_t tensor_bytes = 0;
    uint64_t expert_bytes = 0;
    uint64_t attention_bytes = 0;
    uint64_t embedding_bytes = 0;
    uint64_t other_bytes = 0;

    bool is_moe() const { return n_expert > 0; }
    bool valid() const { return file_size > 0; }

    /// Доля экспертов в весах модели (0..1) — основа MoE-политик.
    double expert_share() const {
        return tensor_bytes > 0
            ? static_cast<double>(expert_bytes) / static_cast<double>(tensor_bytes)
            : 0.0;
    }
};

/**
 * @brief Разобрать модель и закэшировать профиль по (path, size, mtime).
 * @return профиль; невалидный (valid() == false), если файл не читается
 */
ModelProfile inspect_model(const std::string& path);

/// Сбросить кэш профилей (нужно тестам и перепроверке после замены модели).
void clear_model_profile_cache();

} // namespace core
} // namespace llama_gui

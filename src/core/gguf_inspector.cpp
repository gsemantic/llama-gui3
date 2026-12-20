#include "../../include/core/gguf_inspector.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <numeric>
#include <system_error>
#include <utility>

namespace llama_gui {
namespace core {

namespace {

// Разумные пределы для защиты от битого/враждебного файла.
constexpr uint64_t kMaxStringBytes = 64ull * 1024 * 1024;
constexpr uint64_t kMaxElements = 1ull << 40;
constexpr uint32_t kMaxTensorDims = 8;

uint64_t align_up(uint64_t value, uint64_t alignment) {
    if (alignment == 0) {
        return value;
    }
    return (value + alignment - 1) / alignment * alignment;
}

bool read_bytes(std::ifstream& file, void* dst, size_t size) {
    file.read(static_cast<char*>(dst), static_cast<std::streamsize>(size));
    return file.good();
}

bool read_u32(std::ifstream& file, uint32_t& value) {
    return read_bytes(file, &value, sizeof(value));
}

bool read_u64(std::ifstream& file, uint64_t& value) {
    return read_bytes(file, &value, sizeof(value));
}

bool read_string(std::ifstream& file, std::string& out) {
    uint64_t length = 0;
    if (!read_u64(file, length) || length > kMaxStringBytes) {
        return false;
    }
    out.resize(length);
    if (length == 0) {
        return true;
    }
    return read_bytes(file, out.data(), length);
}

bool skip_bytes(std::ifstream& file, uint64_t count) {
    if (count > kMaxElements) {
        return false;
    }
    file.seekg(static_cast<std::streamoff>(count), std::ios::cur);
    return file.good();
}

bool skip_array(std::ifstream& file, uint32_t element_type, uint64_t count) {
    if (count > kMaxElements) {
        return false;
    }
    switch (element_type) {
        case 0: case 1: case 7:  // UINT8, INT8, BOOL
            return skip_bytes(file, count);
        case 2: case 3:         // UINT16, INT16
            return skip_bytes(file, count * 2);
        case 4: case 5: case 6:  // UINT32, INT32, FLOAT32
            return skip_bytes(file, count * 4);
        case 10: case 11: case 12:  // UINT64, INT64, FLOAT64
            return skip_bytes(file, count * 8);
        case 8: {  // STRING: каждая строка с длиной
            for (uint64_t i = 0; i < count; ++i) {
                uint64_t length = 0;
                if (!read_u64(file, length) || length > kMaxStringBytes) {
                    return false;
                }
                if (!skip_bytes(file, length)) {
                    return false;
                }
            }
            return true;
        }
        default:
            return false;
    }
}

// Читает значение в GgufValue. Массивы пропускаются, сохраняется их размер.
bool read_value(std::ifstream& file, GgufType type, GgufValue& out) {
    out = GgufValue();
    out.type = type;

    switch (type) {
        case GgufType::Uint8: {
            uint8_t value = 0;
            if (!read_bytes(file, &value, sizeof(value))) return false;
            out.u64 = value;
            return true;
        }
        case GgufType::Int8: {
            int8_t value = 0;
            if (!read_bytes(file, &value, sizeof(value))) return false;
            out.i64 = value;
            return true;
        }
        case GgufType::Uint16: {
            uint16_t value = 0;
            if (!read_bytes(file, &value, sizeof(value))) return false;
            out.u64 = value;
            return true;
        }
        case GgufType::Int16: {
            int16_t value = 0;
            if (!read_bytes(file, &value, sizeof(value))) return false;
            out.i64 = value;
            return true;
        }
        case GgufType::Uint32: {
            uint32_t value = 0;
            if (!read_u32(file, value)) return false;
            out.u64 = value;
            return true;
        }
        case GgufType::Int32: {
            int32_t value = 0;
            if (!read_bytes(file, &value, sizeof(value))) return false;
            out.i64 = value;
            return true;
        }
        case GgufType::Float32: {
            float value = 0.0f;
            if (!read_bytes(file, &value, sizeof(value))) return false;
            out.f64 = value;
            return true;
        }
        case GgufType::Bool: {
            uint8_t value = 0;
            if (!read_bytes(file, &value, sizeof(value))) return false;
            out.b = value != 0;
            out.u64 = value != 0 ? 1 : 0;
            return true;
        }
        case GgufType::String:
            return read_string(file, out.str);
        case GgufType::Array: {
            uint32_t element_type = 0;
            uint64_t count = 0;
            if (!read_u32(file, element_type) || !read_u64(file, count)) {
                return false;
            }
            out.array_size = count;
            return skip_array(file, element_type, count);
        }
        case GgufType::Uint64:
            return read_u64(file, out.u64);
        case GgufType::Int64: {
            int64_t value = 0;
            if (!read_bytes(file, &value, sizeof(value))) return false;
            out.i64 = value;
            return true;
        }
        case GgufType::Float64: {
            double value = 0.0;
            if (!read_bytes(file, &value, sizeof(value))) return false;
            out.f64 = value;
            return true;
        }
    }
    return false;
}

// ============================================================================
// Классификация тензоров для MoE-профиля
// ============================================================================

bool tensor_is_expert(const std::string& name) {
    return name.find("_exps") != std::string::npos ||
           name.find("expert") != std::string::npos;
}

bool tensor_is_attention(const std::string& name) {
    return name.find("attn_") != std::string::npos ||
           name.find("attention") != std::string::npos;
}

bool tensor_is_embedding(const std::string& name) {
    return name.find("token_embd") != std::string::npos ||
           name.find("output") != std::string::npos ||
           name.find("embed") != std::string::npos;
}

ModelProfile inspect_model_uncached(const std::string& path) {
    ModelProfile profile;
    profile.path = path;

    GgufReader reader;
    if (!reader.open(path)) {
        return profile;
    }
    profile.file_size = reader.file_size();
    reader.get_string("general.name", profile.name);
    reader.get_string("general.architecture", profile.architecture);

    // Метаданные архитектуры: {arch}.<suffix>, фолбэк на исторический llama.
    const auto meta_u64 = [&](const std::string& suffix) -> uint64_t {
        uint64_t value = 0;
        if (!profile.architecture.empty() &&
            reader.get_u64(profile.architecture + "." + suffix, value)) {
            return value;
        }
        if (reader.get_u64("llama." + suffix, value)) {
            return value;
        }
        return 0;
    };

    profile.n_layer = static_cast<int>(meta_u64("block_count"));
    profile.n_expert = static_cast<int>(meta_u64("expert_count"));
    profile.n_expert_used = static_cast<int>(meta_u64("expert_used_count"));
    profile.n_embd = static_cast<int>(meta_u64("embedding_length"));
    profile.n_head = static_cast<int>(meta_u64("attention.head_count"));
    profile.n_head_kv = static_cast<int>(meta_u64("attention.head_count_kv"));
    profile.n_ctx_train = static_cast<int>(meta_u64("context_length"));

    int max_block = -1;
    for (const auto& tensor : reader.tensors()) {
        profile.tensor_bytes += tensor.size_bytes;

        if (tensor_is_expert(tensor.name)) {
            profile.expert_bytes += tensor.size_bytes;
            // Фолбэк числа экспертов: форма [n_embd, n_ff, n_expert].
            if (tensor.dims.size() >= 3) {
                profile.n_expert = std::max(profile.n_expert,
                                           static_cast<int>(tensor.dims.back()));
            }
        } else if (tensor_is_attention(tensor.name)) {
            profile.attention_bytes += tensor.size_bytes;
        } else if (tensor_is_embedding(tensor.name)) {
            profile.embedding_bytes += tensor.size_bytes;
        } else {
            profile.other_bytes += tensor.size_bytes;
        }

        if (tensor.name.rfind("blk.", 0) == 0) {
            max_block = std::max(max_block,
                                 std::atoi(tensor.name.c_str() + 4));
        }
    }

    // Число слоёв можно вывести из имён тензоров, даже если метаданных нет.
    if (profile.n_layer == 0 && max_block >= 0) {
        profile.n_layer = max_block + 1;
    }

    return profile;
}

// Кэш профилей: разбор оглавления большого GGUF не бесплатный, а модель
// между вызовами не меняется. Ключ проверяется по size+mtime.
struct CachedProfile {
    uint64_t size = 0;
    std::filesystem::file_time_type mtime{};
    ModelProfile profile;
};

std::mutex g_model_cache_mutex;
std::map<std::string, CachedProfile> g_model_cache;

} // namespace

// ============================================================================
// GgufReader
// ============================================================================

bool GgufReader::open(const std::string& path) {
    metadata_.clear();
    tensors_.clear();
    version_ = 0;
    file_size_ = 0;
    data_offset_ = 0;

    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return false;
    }

    char magic[4] = {0};
    if (!read_bytes(file, magic, sizeof(magic)) ||
        std::memcmp(magic, "GGUF", 4) != 0) {
        return false;
    }

    uint32_t version = 0;
    if (!read_u32(file, version) || version < 2 || version > 3) {
        return false;
    }

    uint64_t tensor_count = 0;
    uint64_t kv_count = 0;
    if (!read_u64(file, tensor_count) || !read_u64(file, kv_count) ||
        tensor_count > kMaxElements || kv_count > kMaxElements) {
        return false;
    }

    for (uint64_t i = 0; i < kv_count; ++i) {
        std::string key;
        uint32_t type = 0;
        if (!read_string(file, key) || !read_u32(file, type) || type > 12) {
            return false;
        }
        GgufValue value;
        if (!read_value(file, static_cast<GgufType>(type), value)) {
            return false;
        }
        metadata_[key] = std::move(value);
    }

    for (uint64_t i = 0; i < tensor_count; ++i) {
        GgufTensorInfo tensor;
        uint32_t n_dims = 0;
        if (!read_string(file, tensor.name) ||
            !read_u32(file, n_dims) || n_dims > kMaxTensorDims) {
            return false;
        }
        tensor.dims.resize(n_dims);
        for (auto& dim : tensor.dims) {
            if (!read_u64(file, dim)) {
                return false;
            }
        }
        if (!read_u32(file, tensor.type) || !read_u64(file, tensor.offset)) {
            return false;
        }
        tensors_.push_back(std::move(tensor));
    }

    uint64_t alignment = 32;
    uint64_t configured = 0;
    if (get_u64("general.alignment", configured) && configured > 0) {
        alignment = configured;
    }

    const std::streampos position = file.tellg();
    if (position < 0) {
        return false;
    }
    data_offset_ = align_up(static_cast<uint64_t>(position), alignment);

    file.seekg(0, std::ios::end);
    const std::streampos end = file.tellg();
    if (end < 0) {
        return false;
    }
    file_size_ = static_cast<uint64_t>(end);

    // Точные размеры тензоров без знания ggml-типов: разница соседних
    // смещений в секции данных, последний тензор считается до конца файла.
    std::vector<size_t> order(tensors_.size());
    std::iota(order.begin(), order.end(), size_t{0});
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return tensors_[a].offset < tensors_[b].offset;
    });
    const uint64_t data_size =
        file_size_ > data_offset_ ? file_size_ - data_offset_ : 0;
    for (size_t i = 0; i < order.size(); ++i) {
        const size_t index = order[i];
        const uint64_t offset = tensors_[index].offset;
        const uint64_t end_offset = (i + 1 < order.size())
            ? tensors_[order[i + 1]].offset
            : data_size;
        tensors_[index].size_bytes =
            end_offset > offset ? end_offset - offset : 0;
    }

    version_ = version;
    return true;
}

bool GgufReader::has(const std::string& key) const {
    return metadata_.count(key) > 0;
}

const GgufValue* GgufReader::find(const std::string& key) const {
    const auto it = metadata_.find(key);
    return it == metadata_.end() ? nullptr : &it->second;
}

bool GgufReader::get_string(const std::string& key, std::string& out) const {
    const GgufValue* value = find(key);
    if (!value || value->type != GgufType::String) {
        return false;
    }
    out = value->str;
    return true;
}

bool GgufReader::get_u64(const std::string& key, uint64_t& out) const {
    const GgufValue* value = find(key);
    if (!value) {
        return false;
    }
    switch (value->type) {
        case GgufType::Uint8:
        case GgufType::Uint16:
        case GgufType::Uint32:
        case GgufType::Uint64:
            out = value->u64;
            return true;
        case GgufType::Int8:
        case GgufType::Int16:
        case GgufType::Int32:
        case GgufType::Int64:
            if (value->i64 < 0) {
                return false;
            }
            out = static_cast<uint64_t>(value->i64);
            return true;
        case GgufType::Bool:
            out = value->b ? 1 : 0;
            return true;
        default:
            return false;
    }
}

bool GgufReader::get_i64(const std::string& key, int64_t& out) const {
    const GgufValue* value = find(key);
    if (!value) {
        return false;
    }
    switch (value->type) {
        case GgufType::Int8:
        case GgufType::Int16:
        case GgufType::Int32:
        case GgufType::Int64:
            out = value->i64;
            return true;
        case GgufType::Uint8:
        case GgufType::Uint16:
        case GgufType::Uint32:
        case GgufType::Uint64:
            out = static_cast<int64_t>(value->u64);
            return true;
        case GgufType::Bool:
            out = value->b ? 1 : 0;
            return true;
        default:
            return false;
    }
}

bool GgufReader::get_f64(const std::string& key, double& out) const {
    const GgufValue* value = find(key);
    if (!value) {
        return false;
    }
    switch (value->type) {
        case GgufType::Float32:
        case GgufType::Float64:
            out = value->f64;
            return true;
        case GgufType::Uint8:
        case GgufType::Uint16:
        case GgufType::Uint32:
        case GgufType::Uint64:
            out = static_cast<double>(value->u64);
            return true;
        case GgufType::Int8:
        case GgufType::Int16:
        case GgufType::Int32:
        case GgufType::Int64:
            out = static_cast<double>(value->i64);
            return true;
        default:
            return false;
    }
}

// ============================================================================
// ModelProfile
// ============================================================================

ModelProfile inspect_model(const std::string& path) {
    std::error_code ec;
    const uint64_t size = std::filesystem::file_size(path, ec);
    if (ec) {
        return ModelProfile{};
    }
    const auto mtime = std::filesystem::last_write_time(path, ec);
    if (ec) {
        return ModelProfile{};
    }

    {
        std::lock_guard<std::mutex> lock(g_model_cache_mutex);
        const auto it = g_model_cache.find(path);
        if (it != g_model_cache.end() && it->second.size == size &&
            it->second.mtime == mtime) {
            return it->second.profile;
        }
    }

    ModelProfile profile = inspect_model_uncached(path);

    {
        std::lock_guard<std::mutex> lock(g_model_cache_mutex);
        g_model_cache[path] = CachedProfile{size, mtime, profile};
    }
    return profile;
}

void clear_model_profile_cache() {
    std::lock_guard<std::mutex> lock(g_model_cache_mutex);
    g_model_cache.clear();
}

} // namespace core
} // namespace llama_gui

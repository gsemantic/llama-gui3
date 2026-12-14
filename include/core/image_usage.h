#pragma once

/*
 * image_usage.h — журнал вызовов генерации изображений (P4b).
 *
 * Зачем отдельно от ImageService: журнал переживает смену конфига (сервис
 * обновляется на каждый вызов) и читается из UI-потока, пока сервис
 * работает в потоке плагина. Поэтому это потокобезопасный синглтон, а не
 * поле сервиса.
 *
 * Записи живут В ПАМЯТИ и умирают с процессом: «за сессию» здесь значит
 * «с запуска приложения», а не «за всё время». Для истории на диске нет
 * ни формата, ни потребителя.
 *
 * Цена может быть неизвестна: тогда total_cost = 0, но price_known=false,
 * и UI обязан показать «неизвестна», а не $0.00.
 */

#include <mutex>
#include <string>
#include <vector>

namespace llama_gui {
namespace core {

struct ImageUsageRecord {
    long long timestamp = 0;   // unix seconds
    std::string provider;
    std::string model;
    int count = 0;             // сколько изображений получено
    bool price_known = false;
    double unit_price = 0.0;    // USD за одно изображение
    double total_cost = 0.0;    // 0 при неизвестной цене
    std::string price_source;  // override | catalog | unknown
};

class ImageUsageLedger {
public:
    /* Боевой журнал процесса. */
    static ImageUsageLedger& instance();

    /* Можно создать и локальный: тесты не должны делить состояние. */
    ImageUsageLedger() = default;
    ImageUsageLedger(const ImageUsageLedger&) = delete;
    ImageUsageLedger& operator=(const ImageUsageLedger&) = delete;

    void record(const ImageUsageRecord& record);
    std::vector<ImageUsageRecord> snapshot() const;

    double session_cost_usd() const;
    int images_generated() const;
    int unknown_price_calls() const;

    void clear();

private:
    mutable std::mutex mutex_;
    std::vector<ImageUsageRecord> records_;
};

} // namespace core
} // namespace llama_gui

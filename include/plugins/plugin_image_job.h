#pragma once

/*
 * plugin_image_job.h — асинхронная генерация изображения с отменой (P2).
 *
 * Форма повторяет plugin_rag_index.h: start отдаёт непрозрачный хендл,
 * wait забирает результат (и освобождает хендл), cancel просит отменить.
 *
 * ЧТО ЗДЕСЬ ЕСТЬ. Чистая логика без LlamaPluginHost*: job, поток, флаг
 * отмены, результат. Хост (plugin_manager.cpp) только собирает конфиг из
 * настроек и зовёт эти функции.
 *
 * СЕРИАЛИЗАЦИЯ. ImageService хранит стоимость сессии, поэтому два
 * одновременных вызова не должны её гонять: рабочий поток каждого job
 * берёт ОДИН мьютекс на время генерации. start при этом не блокируется:
 * job встаёт в очередь, а отмена проверяется до и после входа в мьютекс.
 *
 * ЖИЗНЕННЫЙ ЦИКЛ. start → (wait)*, cancel? → wait(завершение). wait с
 * таймаутом, не дождавшись, возвращает {"code":"timeout"} и job ЖИВ.
 * Память освобождается в wait, когда генерация завершена.
 *
 * ССЫЛКИ. service и service_mutex должны жить дольше job: это члены
 * PluginImpl, который живёт весь процесс, а плагин обязан дождаться wait
 * до выгрузки своей библиотеки.
 */

#include "core/image_service.h"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace llama_gui {
namespace plugin {

struct ImageJob {
    std::atomic<bool> cancel{false};
    std::mutex mtx;
    std::condition_variable cv;
    bool done = false;
    core::ImageResult result;
    std::thread worker;
};

/* Запуск генерации в фоне. Возвращает nullptr, если поток не удалось
 * создать. Конфиг применяется к сервису перед вызовом, под тем же
 * мьютексом, поэтому не гоняется с уже идущей генерацией. */
ImageJob* image_start(core::ImageService& service,
                      std::mutex& service_mutex,
                      const core::ImageServiceConfig& config,
                      const core::ImageRequest& request);

/* Дождаться завершения (timeout_ms <= 0 — бесконечно). Возвращает
 * malloc-строку JSON (освобождает вызывающий, в ABI — free_string). Когда
 * job завершён — освобождает его; при таймауте job остаётся жив. */
char* image_wait(ImageJob* job, int timeout_ms);

/* Попросить отмену (потокобезопасно; job должен быть жив). */
void image_cancel(ImageJob* job);

} // namespace plugin
} // namespace llama_gui

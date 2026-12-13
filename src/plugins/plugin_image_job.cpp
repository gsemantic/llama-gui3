/*
 * plugin_image_job.cpp — асинхронная генерация изображения с отменой (P2).
 *
 * Обоснование и границы — в plugin_image_job.h. Здесь только код.
 */

#include "plugins/plugin_image_job.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace llama_gui {
namespace plugin {

namespace {

char* dup_string(const std::string& s) {
    char* out = static_cast<char*>(std::malloc(s.size() + 1));
    if (!out) return nullptr;
    std::memcpy(out, s.c_str(), s.size() + 1);
    return out;
}

} // namespace

ImageJob* image_start(core::ImageService& service,
                      std::mutex& service_mutex,
                      const core::ImageServiceConfig& config,
                      const core::ImageRequest& request) {
    ImageJob* job = nullptr;
    try {
        job = new ImageJob();
    } catch (...) {
        return nullptr;
    }

    try {
        job->worker = std::thread(
            [job, &service, &service_mutex, config, request]() {
                core::ImageResult result;
                if (job->cancel.load()) {
                    result.ok = false;
                    result.code = "cancelled";
                    result.error = "cancelled";
                } else {
                    /* Один мьютекс на сервис: стоимость сессии и конфиг не
                     * гоняются между параллельными job'ами. */
                    std::lock_guard<std::mutex> lk(service_mutex);
                    if (job->cancel.load()) {
                        result.ok = false;
                        result.code = "cancelled";
                        result.error = "cancelled";
                    } else {
                        service.set_config(config);
                        result = service.generate(request, &job->cancel);
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(job->mtx);
                    job->result = std::move(result);
                    job->done = true;
                }
                job->cv.notify_all();
            });
    } catch (...) {
        delete job;
        return nullptr;
    }
    return job;
}

char* image_wait(ImageJob* job, int timeout_ms) {
    if (!job) {
        return dup_string(
            R"({"ok":false,"code":"bad_request","error":"no job"})");
    }

    bool done = false;
    {
        std::unique_lock<std::mutex> lk(job->mtx);
        if (timeout_ms <= 0) {
            job->cv.wait(lk, [job] { return job->done; });
        } else {
            job->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                             [job] { return job->done; });
        }
        done = job->done;
    }

    if (!done) {
        /* Таймаут: job жив, зовите wait ещё. */
        return dup_string(
            R"({"ok":false,"code":"timeout","error":"still generating"})");
    }

    const std::string out = core::ImageService::result_to_json(job->result);
    if (job->worker.joinable()) job->worker.join();
    delete job;
    return dup_string(out);
}

void image_cancel(ImageJob* job) {
    if (!job) return;
    /* Флаг читает и HTTP-транспорт, и сервис между шагами. */
    job->cancel.store(true);
}

} // namespace plugin
} // namespace llama_gui

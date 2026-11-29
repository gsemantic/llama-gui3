// question_engine.cpp — развилка решений: вопрос с вариантами (И16).
//
// Ожидание человека здесь устроено ровно как в PermissionEngine (тот же
// condvar, та же очередь с id, тот же запрет «mtx_ поверх state_.mtx»),
// и это не совпадение: оба класса ждут одного и того же — ответа
// человека, — а расходиться им некуда, потому что правило блокировок у
// них общее. Отличие только в том, ЧТО кладётся в ответ: у разрешения
// три исхода и запись правила, у вопроса — произвольное число вариантов
// плюс свободный текст.

#include "question_engine.h"
#include "engine.h"
#include "json.h"

#include <algorithm>
#include <chrono>

namespace coder {

QuestionEngine::QuestionEngine() = default;

void QuestionEngine::bind(
        EngineState* state, std::function<void(const std::string&)> push) {
    std::lock_guard<std::mutex> lk(mtx_);
    state_ = state;
    push_ = std::move(push);
}

void QuestionEngine::set_wait_timeout_ms(int ms) {
    std::lock_guard<std::mutex> lk(mtx_);
    wait_timeout_ms_ = ms > 0 ? ms : 0;
}

int QuestionEngine::wait_timeout_ms() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return wait_timeout_ms_;
}

QuestionAnswer QuestionEngine::ask(const std::string& header,
                                   const std::string& question,
                                   const std::vector<QuestionOption>& options,
                                   int recommended,
                                   bool multiple) {
    QuestionRequest req;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (cancelled_) return {std::string(), true};   /* уже отменено */
        req.id = ++next_id_;
        req.header = header;
        req.question = question;
        req.options = options;
        req.recommended = recommended;
        req.multiple = multiple;
        pending_.push_back(req);
    }

    /* Мост в состояние движка: агент официально ждёт человека. Отдельный
     * короткий захват, mtx_ уже отпущен. Прежнее состояние запоминаем,
     * чтобы вернуть как было (агент мог быть в Planning/Executing). */
    AgentState prev = AgentState::Executing;
    if (state_) {
        std::lock_guard<std::mutex> lk(state_->mtx);
        prev = state_->state;
        state_->state = AgentState::WaitingPermission;
    }

    std::string notice = "[question] " + (header.empty() ? question : header);
    if (push_) push_(notice);

    /* Ожидание. Предикат — только по СВОИМ полям: прерывание приходит как
     * cancel_all() из Engine::request_abort/stop, а не чтением state_ под
     * mtx_ (иначе обратный порядок блокировок — дедлок). */
    QuestionAnswer result;
    {
        std::unique_lock<std::mutex> lk(mtx_);
        auto decided = [&] {
            for (const auto& r : pending_) {
                if (r.id == req.id) return r.decided;
            }
            return true;   /* снят из очереди — отвечать нечего */
        };
        auto done = [&] { return decided() || cancelled_; };

        if (wait_timeout_ms_ > 0) {
            auto deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(wait_timeout_ms_);
            while (!done()) {
                if (cv_.wait_until(lk, deadline) == std::cv_status::timeout) break;
            }
        } else {
            cv_.wait(lk, done);
        }

        for (auto& r : pending_) {
            if (r.id != req.id) continue;
            result.text = r.answer;
            /* !decided — это таймаут (мы вышли из ожидания, а ответа не
             * было): «нет ответа» и «пустой ответ» — разные вещи, и первое
             * обязано дойти до модели как cancelled, иначе она прочитала бы
             * пустой RESULT как «человек молча согласился». */
            result.cancelled = r.cancelled || cancelled_ || !r.decided;
            break;
        }
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                      [&req](const QuestionRequest& r) {
                                          return r.id == req.id;
                                      }),
                       pending_.end());
    }

    /* Возврат состояния — тоже отдельным коротким захватом. */
    if (state_) {
        std::lock_guard<std::mutex> lk(state_->mtx);
        if (state_->state == AgentState::WaitingPermission) {
            state_->state = prev;
        }
    }
    if (push_) {
        push_(result.cancelled
                  ? "[question] " + (header.empty() ? question : header) +
                        ": без ответа"
                  : "[question] " + (header.empty() ? question : header) +
                        ": " + result.text);
    }
    return result;
}

bool QuestionEngine::reply(uint64_t id, const std::vector<size_t>& selected,
                           const std::string& custom) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        QuestionRequest* target = nullptr;
        for (auto& r : pending_) {
            if (r.id == id) { target = &r; break; }
        }
        if (!target || target->decided) return false;
        target->decided = true;

        /* Свободный текст перекрывает варианты: «свой вариант» в opencode —
         * это ответ, а не выбор из списка, и он не должен теряться, если
         * модель заодно прислала варианты. */
        if (!custom.empty()) {
            target->answer = custom;
        } else if (target->multiple) {
            /* Несколько — склеиваем подписи в порядке СПИСКА вариантов, а
             * не в порядке кликов: порядок кликов зависит от того, что
             * человек нажал первым, и в ответе модели выглядел бы как смысл,
             * которого нет. Поэтому идём по вариантам и проверяем, выбран ли
             * каждый, а не наоборот. */
            std::string joined;
            for (size_t i = 0; i < target->options.size(); ++i) {
                if (std::find(selected.begin(), selected.end(), i) ==
                    selected.end())
                    continue;
                if (!joined.empty()) joined += ", ";
                joined += target->options[i].label;
            }
            target->answer = joined;
        } else {
            /* Один — берём первый выбранный (UI присылает ровно один). */
            if (!selected.empty() && selected.front() < target->options.size())
                target->answer = target->options[selected.front()].label;
        }
    }
    cv_.notify_all();
    return true;
}

bool QuestionEngine::cancel(uint64_t id) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        QuestionRequest* target = nullptr;
        for (auto& r : pending_) {
            if (r.id == id) { target = &r; break; }
        }
        if (!target || target->decided) return false;
        target->decided = true;
        target->cancelled = true;
    }
    cv_.notify_all();
    return true;
}

std::vector<QuestionRequest> QuestionEngine::pending() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return pending_;
}

size_t QuestionEngine::pending_count() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return pending_.size();
}

void QuestionEngine::cancel_all() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        cancelled_ = true;
    }
    cv_.notify_all();
}

void QuestionEngine::clear_cancel() {
    std::lock_guard<std::mutex> lk(mtx_);
    cancelled_ = false;
}

} // namespace coder
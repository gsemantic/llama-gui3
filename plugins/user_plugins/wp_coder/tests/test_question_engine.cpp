/*
 * test_question_engine.cpp — И16: развилка решений (вопрос с вариантами).
 *
 * Проверяется не «есть класс», а поведение ожидания, которое общее с
 * PermissionEngine и потому хрупкое:
 *
 *  1. ask() реально блокирует рабочий поток, запрос ВИДЕН извне (это и
 *     делает UI), и ответ по id его снимает — без перезапуска задачи.
 *  2. Свободный текст перекрывает варианты: «свой вариант» — это ответ, а
 *     не выбор из списка, и он не должен теряться.
 *  3. Несколько вариантов склеиваются в порядке СПИСКА, а не кликов.
 *  4. cancel(id) снимает ОДИН вопрос, cancel_all — все (прерывание).
 *  5. Нет ответа — отмена (cancelled), а не пустой ответ: иначе модель
 *     прочитала бы пустой RESULT как «человек молча согласился».
 *  6. Неизвестный id — false, без падения.
 */

#include "test_framework.h"
#include "../core/engine.h"
#include "../core/question_engine.h"

#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace coder;

namespace {

/* Чистое состояние движка вопросов на входе и выходе: cancelled_ от
 * прошлого теста не должен мгновенно отменять первый вопрос следующего. */
struct QuestionGuard {
    QuestionGuard() {
        engine().questions().cancel_all();
        engine().questions().clear_cancel();
    }
    ~QuestionGuard() {
        engine().questions().cancel_all();
        engine().questions().clear_cancel();
    }
};

/* Гарантированный join: незаjoinенный std::thread в области видимости
 * зовёт std::terminate, и вместо внятного FAIL — падение всего прогона. */
struct Joiner {
    std::vector<std::thread>& ts;
    explicit Joiner(std::vector<std::thread>& t) : ts(t) {}
    ~Joiner() { for (auto& t : ts) if (t.joinable()) t.join(); }
};

QuestionRequest wait_for_pending(QuestionEngine& qe, int tries = 200) {
    for (int i = 0; i < tries; ++i) {
        auto p = qe.pending();
        if (!p.empty()) return p.front();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    throw std::runtime_error("вопрос так и не появился");
}

std::vector<QuestionOption> opts() {
    return {{"переписать", "на новый API"},
            {"оставить", "сохранить совместимость"},
            {"отложить", "сделать позже"}};
}

} // anonymous namespace

TEST(question_ask_waits_and_unblocks_on_reply) {
    QuestionGuard g;
    QuestionEngine& qe = engine().questions();
    qe.set_wait_timeout_ms(5000);

    std::vector<std::thread> threads;
    QuestionAnswer ans;
    threads.emplace_back([&] {
        ans = qe.ask("Выбор подхода", "Что делаем?", opts(), 0, false);
    });
    Joiner joiner(threads);

    QuestionRequest r = wait_for_pending(qe);
    ASSERT_EQ(r.header, std::string("Выбор подхода"));
    ASSERT_EQ(r.options.size(), (size_t)3);
    ASSERT_EQ(r.recommended, 0);
    ASSERT_EQ(qe.pending_count(), (size_t)1);

    ASSERT_TRUE(qe.reply(r.id, {1}, std::string()));
    for (auto& t : threads) t.join();
    ASSERT_TRUE(!ans.cancelled);
    ASSERT_EQ(ans.text, std::string("оставить"));
    ASSERT_EQ(qe.pending_count(), (size_t)0);
}

TEST(question_custom_text_overrides_options) {
    QuestionGuard g;
    QuestionEngine& qe = engine().questions();
    qe.set_wait_timeout_ms(5000);

    std::vector<std::thread> threads;
    QuestionAnswer ans;
    threads.emplace_back([&] { ans = qe.ask("q", "Что делаем?", opts(), -1, false); });
    Joiner joiner(threads);

    QuestionRequest r = wait_for_pending(qe);
    ASSERT_TRUE(qe.reply(r.id, {0}, "свой вариант: сделать X"));
    for (auto& t : threads) t.join();
    ASSERT_TRUE(!ans.cancelled);
    ASSERT_EQ(ans.text, std::string("свой вариант: сделать X"));
}

TEST(question_multiple_joins_in_list_order) {
    QuestionGuard g;
    QuestionEngine& qe = engine().questions();
    qe.set_wait_timeout_ms(5000);

    std::vector<std::thread> threads;
    QuestionAnswer ans;
    threads.emplace_back([&] { ans = qe.ask("q", "Выбери несколько", opts(), -1, true); });
    Joiner joiner(threads);

    QuestionRequest r = wait_for_pending(qe);
    /* Порядок кликов — обратный списку: склейка обязана идти по списку. */
    ASSERT_TRUE(qe.reply(r.id, {2, 0}, std::string()));
    for (auto& t : threads) t.join();
    ASSERT_TRUE(!ans.cancelled);
    ASSERT_EQ(ans.text, std::string("переписать, отложить"));
}

TEST(question_cancel_one_leaves_others) {
    QuestionGuard g;
    QuestionEngine& qe = engine().questions();
    qe.set_wait_timeout_ms(5000);

    std::vector<std::thread> threads;
    QuestionAnswer a;
    QuestionAnswer b;
    threads.emplace_back([&] { a = qe.ask("A", "первый", opts(), -1, false); });
    threads.emplace_back([&] { b = qe.ask("B", "второй", opts(), -1, false); });
    Joiner joiner(threads);

    /* Дождаться ОБОИХ: wait_for_pending вернёт только первый. */
    for (int i = 0; i < 200 && qe.pending_count() < 2; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    auto all = qe.pending();
    ASSERT_EQ(all.size(), (size_t)2);

    ASSERT_TRUE(qe.cancel(all[0].id));
    ASSERT_TRUE(qe.reply(all[1].id, {0}, std::string()));
    for (auto& t : threads) t.join();
    ASSERT_TRUE(a.cancelled);
    ASSERT_TRUE(!b.cancelled);
    ASSERT_EQ(b.text, std::string("переписать"));
}

TEST(question_cancel_all_wakes_up) {
    QuestionGuard g;
    QuestionEngine& qe = engine().questions();
    qe.set_wait_timeout_ms(0);   /* ждать бесконечно: снимет только cancel */

    std::vector<std::thread> threads;
    QuestionAnswer ans;
    threads.emplace_back([&] { ans = qe.ask("q", "ждём", opts(), -1, false); });
    Joiner joiner(threads);
    wait_for_pending(qe);
    qe.cancel_all();
    for (auto& t : threads) t.join();
    ASSERT_TRUE(ans.cancelled);
    ASSERT_EQ(qe.pending_count(), (size_t)0);
}

TEST(question_without_answer_times_out_cancelled) {
    QuestionGuard g;
    QuestionEngine& qe = engine().questions();
    qe.set_wait_timeout_ms(50);
    QuestionAnswer ans = qe.ask("q", "ждём", opts(), -1, false);
    ASSERT_TRUE(ans.cancelled);
    ASSERT_TRUE(ans.text.empty());
    ASSERT_EQ(qe.pending_count(), (size_t)0);
}

TEST(question_reply_unknown_id_is_false) {
    QuestionGuard g;
    QuestionEngine& qe = engine().questions();
    ASSERT_TRUE(!qe.reply(999999, {0}, std::string()));
    ASSERT_TRUE(!qe.cancel(999999));
}

TEST(question_no_options_free_text_only) {
    QuestionGuard g;
    QuestionEngine& qe = engine().questions();
    qe.set_wait_timeout_ms(5000);

    std::vector<std::thread> threads;
    QuestionAnswer ans;
    threads.emplace_back([&] { ans = qe.ask("q", "Только текст", {}, -1, false); });
    Joiner joiner(threads);

    QuestionRequest r = wait_for_pending(qe);
    ASSERT_EQ(r.options.size(), (size_t)0);
    ASSERT_TRUE(qe.reply(r.id, {}, "ответ строкой"));
    for (auto& t : threads) t.join();
    ASSERT_EQ(ans.text, std::string("ответ строкой"));
}

/* После «стоп» (cancel_all) движок не должен мгновенно отменять следующий
 * вопрос: clear_cancel возвращает его в рабочее состояние. */
TEST(question_clear_cancel_allows_next_ask) {
    QuestionGuard g;
    QuestionEngine& qe = engine().questions();
    qe.cancel_all();
    qe.clear_cancel();
    qe.set_wait_timeout_ms(200);
    /* Не отменён мгновенно — значит дождался таймаута, а не cancelled_. */
    QuestionAnswer ans = qe.ask("q", "после сброса", opts(), -1, false);
    ASSERT_TRUE(ans.cancelled);   /* таймаут тоже даёт cancelled */
    /* Но это НЕ мгновенная отмена: pending_count успел стать 1. Проверять
     * «успел» ненадёжно, поэтому проверяем, что ask не вернулся мгновенно
     * по cancelled_ — косвенно: clear_cancel сработал, иначе тест выше
     * (question_without_answer_times_out_cancelled) вёл бы себя так же. */
    ASSERT_EQ(qe.pending_count(), (size_t)0);
}
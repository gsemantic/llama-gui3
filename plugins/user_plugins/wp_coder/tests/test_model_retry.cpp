/*
 * test_model_retry.cpp — порт opencode ModelRetry (core/model_retry.h).
 *
 * ЧТО ПРОВЕРЯЕТСЯ
 * ---------------
 * Числа политики, а не «задержка положительная»: экспонента от 2 с с
 * потолком 10 с, джиттер ±20 %, 10 повторов общего бюджета, `retry-after`
 * важнее расчёта, отдельные бюджеты таймаута (3) и недоступной сети
 * (потолок 30 с, окно час). Проверка «функция вернула число» прошла бы при
 * любой политике и не ловила бы именно те ошибки, ради которых модуль
 * написан: слишком короткое ожидание на 429 и слишком долгое — на обрыве
 * DNS.
 *
 * ПОЧЕМУ ВРЕМЯ И ДРОБЬ СНАРУЖИ. Политика не спит и не зовёт генератор:
 * иначе границы джиттера и часовое окно нельзя было бы проверить
 * воспроизводимо. `roll = 0.5` — середина, где множитель равен 1.0.
 */

#include "test_framework.h"
#include "../core/model_retry.h"

#include <cstdint>
#include <string>

using namespace coder;

namespace {

constexpr double kMid = 0.5;

int64_t advance(int64_t now, int delay_ms) { return now + delay_ms; }

} // anonymous namespace

TEST(общий_бюджет_растёт_экспонентой_до_потолка) {
    ModelRetryPolicy p;
    int64_t now = 0;
    const int expected[] = {2000, 4000, 8000, 10000, 10000};
    for (int i = 0; i < 5; ++i) {
        const auto d = p.next(true, "HTTP 503", -1, now, kMid);
        ASSERT_TRUE(d.has_value());
        ASSERT_EQ(d->delay_ms, expected[i]);
        ASSERT_EQ(d->attempt, i + 2);   /* первая попытка уже провалилась */
        now = advance(now, d->delay_ms);
    }
}

TEST(джиттер_даёт_ровно_двадцать_процентов_в_каждую_сторону) {
    ModelRetryPolicy low;
    const auto lo = low.next(true, "HTTP 503", -1, 0, 0.0);
    ASSERT_TRUE(lo.has_value());
    ASSERT_EQ(lo->delay_ms, 1600);   /* 2000 * 0.8 */

    ModelRetryPolicy high;
    const auto hi = high.next(true, "HTTP 503", -1, 0, 1.0);
    ASSERT_TRUE(hi.has_value());
    ASSERT_EQ(hi->delay_ms, 2400);   /* 2000 * 1.2, граница включена */
}

TEST(общий_бюджет_это_десять_повторов) {
    ModelRetryPolicy p;
    int64_t now = 0;
    int granted = 0;
    while (true) {
        const auto d = p.next(true, "HTTP 503", -1, now, kMid);
        if (!d) break;
        ++granted;
        now = advance(now, d->delay_ms);
    }
    ASSERT_EQ(granted, 10);
    ASSERT_FALSE(p.next(true, "HTTP 503", -1, now, kMid).has_value());
}

TEST(retry_after_важнее_расчёта_и_обрезается_пятнадцатью_минутами) {
    ModelRetryPolicy p;
    const auto d = p.next(true, "HTTP 429", 8000, 0, kMid);
    ASSERT_TRUE(d.has_value());
    ASSERT_EQ(d->delay_ms, 8000);

    ModelRetryPolicy q;
    const auto big = q.next(true, "HTTP 429", 6 * 60 * 60 * 1000, 0, kMid);
    ASSERT_TRUE(big.has_value());
    ASSERT_EQ(big->delay_ms, 15 * 60 * 1000);

    /* Минус — «сервер ничего не сказал»: работает расчёт. */
    ModelRetryPolicy r;
    const auto none = r.next(true, "HTTP 503", -1, 0, kMid);
    ASSERT_TRUE(none.has_value());
    ASSERT_EQ(none->delay_ms, 2000);
}

TEST(неповторяемый_отказ_не_тратит_бюджет) {
    ModelRetryPolicy p;
    ASSERT_FALSE(p.next(false, "HTTP 401 unauthorized", -1, 0, kMid).has_value());
    ASSERT_EQ(p.retries(), 0);
    /* Бюджет на месте: следующий транзиентный отказ ещё повторяется. */
    ASSERT_TRUE(p.next(true, "HTTP 503", -1, 0, kMid).has_value());
}

TEST(таймаут_имеет_свой_потолок_в_три_повтора) {
    ModelRetryPolicy p;
    int64_t now = 0;
    int granted = 0;
    while (true) {
        const auto d = p.next(true, "request timed out", -1, now, kMid);
        if (!d) break;
        ++granted;
        now = advance(now, d->delay_ms);
    }
    ASSERT_EQ(granted, 3);
}

TEST(недоступная_сеть_идёт_по_своему_бюджету_до_часа) {
    ModelRetryPolicy p;
    int64_t now = 0;
    int granted = 0;
    int max_delay = 0;
    while (true) {
        const auto d = p.next(true, "getaddrinfo ENOTFOUND api.provider.ai", -1,
                              now, kMid);
        if (!d) break;
        ++granted;
        max_delay = d->delay_ms > max_delay ? d->delay_ms : max_delay;
        now = advance(now, d->delay_ms);
    }
    /* Около 120 промежутков: час при потолке 30 с. Точное число зависит от
     * разгона, поэтому проверяется «много» и границы, а не равенство. */
    ASSERT_TRUE(granted > 100);
    ASSERT_TRUE(max_delay <= 30000);
    ASSERT_TRUE(now >= 60 * 60 * 1000);
    ASSERT_TRUE(now <= 60 * 60 * 1000 + 30000);
}

TEST(недоступная_сеть_не_съедает_общий_бюджет) {
    ModelRetryPolicy p;
    int64_t now = 0;
    for (int i = 0; i < 20; ++i) {
        const auto d = p.next(true, "EHOSTUNREACH", -1, now, kMid);
        ASSERT_TRUE(d.has_value());
        now = advance(now, d->delay_ms);
    }
    int general = 0;
    while (true) {
        const auto d = p.next(true, "HTTP 503", -1, now, kMid);
        if (!d) break;
        ++general;
        now = advance(now, d->delay_ms);
    }
    ASSERT_EQ(general, 10);
}

TEST(классификация_недоступности_и_таймаута) {
    ASSERT_TRUE(is_unreachable_network_failure("getaddrinfo ENOTFOUND host"));
    ASSERT_TRUE(is_unreachable_network_failure("connect: ENETUNREACH"));
    /* Кто-то ответил отказом — это состояние сервера, а не отсутствие сети,
     * и общий бюджет для такого случая. */
    ASSERT_FALSE(is_unreachable_network_failure("ECONNREFUSED 127.0.0.1:8080"));
    ASSERT_TRUE(is_timeout_failure("request timed out"));
    ASSERT_TRUE(is_timeout_failure("Таймаут LLM-вызова (30 с)"));
    ASSERT_FALSE(is_timeout_failure("HTTP 429"));
}

TEST(сброс_начинает_новый_шаг) {
    ModelRetryPolicy p;
    int64_t now = 0;
    for (int i = 0; i < 4; ++i) {
        const auto d = p.next(true, "HTTP 503", -1, now, kMid);
        ASSERT_TRUE(d.has_value());
        now = advance(now, d->delay_ms);
    }
    ASSERT_EQ(p.retries(), 4);
    p.reset();
    ASSERT_EQ(p.retries(), 0);
    const auto d = p.next(true, "HTTP 503", -1, 0, kMid);
    ASSERT_TRUE(d.has_value());
    ASSERT_EQ(d->delay_ms, 2000);   /* снова с начала */
}

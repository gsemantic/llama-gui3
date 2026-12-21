// escalation.h — повтор упавшего шага на другой модели.
//
// Вынесено из agent.cpp, чтобы правило проверялось без агента, потока и
// сети: когда повторяем, когда нет и как роль попадает в request_json.
#pragma once

#include "json.h"

#include <string>

namespace AGENT_NS {

struct EscalationDecision {
    bool retry = false;
    std::string role;
};

// Один повтор упавшего шага. Не повторяем:
//  - успех (ok),
//  - отмену пользователем (cancelled),
//  - явный отказ "cancelled" от хоста,
//  - пустую роль эскалации или ту же роль, что уже была.
inline EscalationDecision decide_escalation(bool ok, bool cancelled,
                                            const std::string& error,
                                            const std::string& current_role,
                                            const std::string& escalation_role) {
    EscalationDecision decision;
    if (ok || cancelled || error == "cancelled") return decision;
    if (escalation_role.empty() || escalation_role == current_role) {
        return decision;
    }
    decision.retry = true;
    decision.role = escalation_role;
    return decision;
}

// Подставляет модель в request_json. Битая строка возвращается как есть:
// потерять весь запрос из-за кривого JSON хуже, чем уйти на модель сессии.
inline std::string with_model_role(const std::string& request_json,
                                   const std::string& role) {
    if (role.empty()) return request_json;
    Json request;
    std::string error;
    if (!Json::parse(request_json, request, &error) || !request.is_object()) {
        return request_json;
    }
    request.set("model", Json(role));
    return request.dump();
}

} // namespace AGENT_NS

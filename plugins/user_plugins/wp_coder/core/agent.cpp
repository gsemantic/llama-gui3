/*
 * agent.cpp — цикл агента на нативных инструментах (см. agent.h).
 */
#include "core/agent.h"

#include "core/json.h"
#include "core/tools.h"
#include "plugins/plugin_api.h"

#include <chrono>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>

namespace coder {

namespace {

const char kSystemPrompt[] =
    "Ты — агент-кодер. Ты работаешь, вызывая инструменты, а не описывая "
    "действия словами. Доступные инструменты объявлены в поле tools; вызывай "
    "их, когда нужно прочитать или изменить файлы, выполнить команду или "
    "найти код. Когда задача выполнена, ответь коротким текстом БЕЗ вызова "
    "инструментов. Не выдумывай результаты инструментов — используй их вывод.";

/* Состояние одного стримингового хода. Живёт в shared_ptr: колбэки хоста
 * приходят из его потока и переживают возврат из llm_chat_stream. */
struct CallState {
    std::mutex mtx;
    std::condition_variable cv;
    std::string text;
    std::vector<ToolCall> calls;
    std::map<std::string, size_t> index; // call_id -> индекс в calls
    std::string result_json;
    bool done = false;
};

void agent_on_delta(void* ud, const char* text, int kind) {
    auto* cs = static_cast<CallState*>(ud);
    if (!text) return;
    std::lock_guard<std::mutex> lk(cs->mtx);
    if (kind == 0) cs->text += text; // reasoning (kind==1) не идёт в ответ
}

void agent_on_tool_delta(void* ud, const char* id, const char* name,
                         const char* fragment) {
    auto* cs = static_cast<CallState*>(ud);
    std::lock_guard<std::mutex> lk(cs->mtx);
    const std::string cid = id ? id : "";
    size_t idx;
    auto it = cs->index.find(cid);
    if (it == cs->index.end()) {
        idx = cs->calls.size();
        cs->index[cid] = idx;
        ToolCall c;
        c.id = cid;
        c.name = name ? name : "";
        cs->calls.push_back(std::move(c));
    } else {
        idx = it->second;
    }
    if (name && name[0] && cs->calls[idx].name.empty())
        cs->calls[idx].name = name;
    if (fragment) cs->calls[idx].arguments += fragment;
}

void agent_on_done(void* ud, const char* result) {
    auto* cs = static_cast<CallState*>(ud);
    std::lock_guard<std::mutex> lk(cs->mtx);
    cs->result_json = result ? result : "";
    cs->done = true;
    cs->cv.notify_all();
}

bool has_cancel(const LlamaHostApi* api) {
    return api && api->size >=
                       offsetof(LlamaHostApi, llm_chat_cancel) + sizeof(void*);
}

} // namespace

Agent::~Agent() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void Agent::start(LlamaPluginHost* host, const LlamaHostApi* api) {
    host_ = host;
    api_ = api;
    thread_ = std::thread(&Agent::worker, this);
}

void Agent::submit(const std::string& message) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        queue_.push_back(message);
    }
    cv_.notify_all();
}

void Agent::request_stop() {
    cancel_requested_ = true;
    void* handle = nullptr;
    {
        std::lock_guard<std::mutex> lk(handle_mtx_);
        handle = stream_handle_;
    }
    if (handle && has_cancel(api_)) api_->llm_chat_cancel(host_, handle);
}

bool Agent::is_busy() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return running_ || !queue_.empty();
}

void Agent::push_chat(const std::string& text) {
    if (!api_ || !host_ || !api_->agent_mode_push_event) return;
    api_->agent_mode_push_event(host_, text.c_str());
}

std::string Agent::build_messages_json() const {
    Json arr = Json::make_array();
    for (const auto& m : history_) {
        Json o = Json::make_object();
        o.set("role", Json::make_string(m.role));
        if (m.role == "tool") {
            o.set("tool_call_id", Json::make_string(m.tool_call_id));
            o.set("content", Json::make_string(m.content));
        } else if (m.role == "assistant" && !m.tool_calls.empty()) {
            o.set("content", Json::make_string(m.content));
            Json calls = Json::make_array();
            for (const auto& c : m.tool_calls) {
                Json fn = Json::make_object();
                fn.set("name", Json::make_string(c.name));
                fn.set("arguments", Json::make_string(c.arguments));
                Json call = Json::make_object();
                call.set("id", Json::make_string(c.id));
                call.set("type", Json::make_string("function"));
                call.set("function", fn);
                calls.push_back(call);
            }
            o.set("tool_calls", calls);
        } else {
            o.set("content", Json::make_string(m.content));
        }
        arr.push_back(o);
    }
    return arr.dump();
}

std::string Agent::build_request_json() const {
    Json req = Json::make_object();
    Json tools;
    std::string err;
    if (Json::parse(Tools::instance().specs_json(), tools, &err) && tools.is_array())
        req.set("tools", tools);
    /* Детерминированная температура: код не должен зависеть от случайности. */
    req.set("temperature", Json::make_number(0));
    return req.dump();
}

bool Agent::run_task(const std::string& message) {
    cancel_requested_ = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        Msg u;
        u.role = "user";
        u.content = message;
        history_.push_back(std::move(u));
    }

    const std::string sys = kSystemPrompt;
    const std::string request = build_request_json();

    for (int step = 0; step < 50; ++step) {
        if (cancel_requested_) return false;

        auto cs = std::make_shared<CallState>();
        {
            std::lock_guard<std::mutex> lk(handle_mtx_);
            stream_handle_ = cs.get();
        }

        const std::string messages = build_messages_json();
        const int started = api_->llm_chat_stream(
            host_, sys.c_str(), messages.c_str(), request.c_str(), cs.get(),
            &agent_on_delta, &agent_on_tool_delta, &agent_on_done);
        if (!started) {
            push_chat("\x03Ошибка: хост отклонил стриминговый вызов");
            return false;
        }

        {
            std::unique_lock<std::mutex> lk(cs->mtx);
            cs->cv.wait_for(lk, std::chrono::minutes(15),
                            [&] { return cs->done; });
        }
        {
            std::lock_guard<std::mutex> lk(handle_mtx_);
            stream_handle_ = nullptr;
        }
        if (cancel_requested_) return false;

        Json res;
        std::string err;
        if (!Json::parse(cs->result_json, res, &err) || !res.is_object() ||
            res.get_int("ok", 0) != 1) {
            push_chat("\x03Ошибка провайдера: " +
                      (res.is_object() ? res.get_string("error", "Пустой ответ")
                                       : std::string("не разобран ответ")));
            return false;
        }

        const std::string content = res.get_string("content");
        std::vector<ToolCall> calls;
        {
            std::lock_guard<std::mutex> lk(cs->mtx);
            calls = cs->calls;
        }

        if (!calls.empty()) {
            Msg am;
            am.role = "assistant";
            am.content = content;
            am.tool_calls = calls;

            std::vector<Msg> tool_msgs;
            for (const auto& c : calls) {
                const ToolDef* def = Tools::instance().find(c.name);
                std::string result;
                if (!def) {
                    result = "Ошибка: неизвестный инструмент: " + c.name;
                } else {
                    Json a;
                    std::string aerr;
                    if (!Json::parse(c.arguments, a, &aerr))
                        result = "Ошибка: не разобраны аргументы: " + aerr;
                    else
                        result = def->handler(a);
                }
                std::cerr << "[wp_coder] tool " << c.name << " -> "
                          << result.size() << " байт\n";
                Msg tm;
                tm.role = "tool";
                tm.tool_call_id = c.id;
                tm.content = result;
                tool_msgs.push_back(std::move(tm));
            }

            std::lock_guard<std::mutex> lk(mtx_);
            history_.push_back(std::move(am));
            for (auto& tm : tool_msgs) history_.push_back(std::move(tm));
            continue;
        }

        /* Финал: модель ответила без вызовов инструментов. */
        std::string final = content;
        if (final.empty()) {
            std::lock_guard<std::mutex> lk(cs->mtx);
            final = cs->text;
        }
        {
            std::lock_guard<std::mutex> lk(mtx_);
            Msg a;
            a.role = "assistant";
            a.content = final;
            history_.push_back(std::move(a));
        }
        if (!final.empty()) push_chat(final);
        return true;
    }

    push_chat("Достигнут предел шагов (50)");
    return false;
}

void Agent::worker() {
    for (;;) {
        std::string msg;
        {
            std::unique_lock<std::mutex> lk(mtx_);
            cv_.wait(lk, [&] { return stop_ || !queue_.empty(); });
            if (stop_) return;
            msg = queue_.front();
            queue_.erase(queue_.begin());
            running_ = true;
        }

        run_task(msg);

        {
            std::lock_guard<std::mutex> lk(mtx_);
            running_ = false;
        }
    }
}

} // namespace coder
// chat_interface_prompt.cpp — вопрос агента прямо в ленте чата.
//
// ask_user из плагина раньше открывал модальное окно хоста с однострочным
// полем. Здесь тот же блокирующий диалог живёт в самом чате: вопрос
// виден в контексте беседы, нумерованные варианты становятся кнопками,
// а свой ответ набирается под ними.
#include "../include/ui/chat_interface.h"
#include "../include/ui/inline_prompt.h"
#include "../include/ui/localization_manager.h"

#include "imgui.h"

#include <algorithm>
#include <cfloat>
#include <cstring>

namespace llama_gui {
namespace ui {

bool ChatInterface::show_inline_prompt(
    const std::string& title, const std::string& message,
    const std::string& default_value,
    std::function<void(const std::string&)> callback) {
  const PromptChoices parsed = split_prompt_choices(message);

  InlinePrompt prompt;
  prompt.title = title;
  prompt.message = parsed.intro;
  prompt.options = parsed.options;
  std::strncpy(prompt.input_buf, default_value.c_str(),
               sizeof(prompt.input_buf) - 1);
  prompt.callback = std::move(callback);

  {
    std::lock_guard<std::mutex> lock(inline_prompt_mutex_);
    prompt.id = ++next_inline_prompt_id_;
    inline_prompt_queue_.push_back(std::move(prompt));
  }
  return true;
}

bool ChatInterface::has_inline_prompt() const {
  std::lock_guard<std::mutex> lock(inline_prompt_mutex_);
  return has_active_inline_prompt_ || !inline_prompt_queue_.empty();
}

void ChatInterface::cancel_inline_prompts() {
  InlinePrompt active;
  bool had_active = false;
  std::deque<InlinePrompt> pending;
  {
    std::lock_guard<std::mutex> lock(inline_prompt_mutex_);
    pending.swap(inline_prompt_queue_);
    if (has_active_inline_prompt_) {
      active = std::move(active_inline_prompt_);
      has_active_inline_prompt_ = false;
      had_active = true;
    }
  }
  // Колбэки под замком не зовём: они будят поток агента, и любой его
  // повторный вход в чат не должен упираться в наш мьютекс.
  if (had_active && active.callback) active.callback("");
  for (auto& p : pending) {
    if (p.callback) p.callback("");
  }
}

void ChatInterface::render_inline_prompt() {
  {
    std::lock_guard<std::mutex> lock(inline_prompt_mutex_);
    if (!has_active_inline_prompt_ && !inline_prompt_queue_.empty()) {
      active_inline_prompt_ = std::move(inline_prompt_queue_.front());
      inline_prompt_queue_.pop_front();
      has_active_inline_prompt_ = true;
      inline_prompt_scroll_ = true;
    }
  }
  if (!has_active_inline_prompt_) return;

  InlinePrompt& prompt = active_inline_prompt_;

  ImGui::Separator();
  ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.8f, 1.0f, 1.0f));
  ImGui::TextWrapped("❓ %s",
                    prompt.title.empty()
                        ? TRF("chat.prompt.default_title", "Agent question")
                        : prompt.title.c_str());
  ImGui::PopStyleColor();
  if (!prompt.message.empty()) {
    ImGui::TextWrapped("%s", prompt.message.c_str());
  }
  ImGui::Spacing();

  bool answered = false;
  std::string answer;

  const float row_width = ImGui::GetContentRegionAvail().x;
  for (size_t i = 0; i < prompt.options.size(); ++i) {
    ImGui::PushID(1000 + static_cast<int>(i));
    const std::string label =
        std::to_string(i + 1) + ". " + prompt.options[i];
    if (ImGui::Selectable(label.c_str(), false, 0,
                          ImVec2(row_width, 0))) {
      answer = prompt.options[i];
      answered = true;
    }
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("%s", prompt.options[i].c_str());
    }
    ImGui::PopID();
  }
  if (!prompt.options.empty()) ImGui::Spacing();

  ImGui::SetNextItemWidth(-FLT_MIN);
  const bool entered = ImGui::InputTextWithHint(
      "##inline_prompt_answer",
      TRF("chat.prompt.hint",
          "Option number or your answer (Enter — send)"),
      prompt.input_buf, sizeof(prompt.input_buf),
      ImGuiInputTextFlags_EnterReturnsTrue);

  const bool send = ImGui::Button(TRF("chat.prompt.reply", "Reply"),
                                  ImVec2(100, 0));
  ImGui::SameLine();
  const bool cancel = ImGui::Button(TR("button.cancel"),
                                    ImVec2(80, 0));

  if (!answered && (entered || send)) {
    const std::string typed = prompt.input_buf;
    if (!typed.empty()) {
      answer = resolve_prompt_answer(typed, prompt.options);
      answered = true;
    }
  }
  if (cancel) {
    answer = "";
    answered = true;
  }

  if (answered) {
    auto callback = prompt.callback;
    has_active_inline_prompt_ = false;
    active_inline_prompt_ = InlinePrompt{};
    if (callback) callback(answer);
  }

  if (inline_prompt_scroll_) {
    ImGui::SetScrollHereY(1.0f);
    inline_prompt_scroll_ = false;
  }
}

} // namespace ui
} // namespace llama_gui

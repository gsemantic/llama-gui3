// test_window_pinning.cpp — фиксация окон: состояние pin живёт в WindowState,
// переживает сохранение/загрузку workspace и повторную регистрацию окна.
// Координатор проверяется на минимальном ImGui-кадре (без бэкенда):
// зафиксированное окно не двигается и не ресайзится.

#include "ui/window_manager.h"
#include "ui/window_coordinator.h"
#include "imgui.h"
#include "imgui_internal.h"

#include <cstdio>

using namespace llama_gui;

static int failures = 0;

static void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        failures++;
    }
}

static void test_coordinator_pin_lock() {
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(1280, 720);
    io.DeltaTime = 1.0f / 60.0f;
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    // Без рендер-бэкенда ImGui «блокирует» атлас шрифтов; тесту рендер не нужен,
    // поэтому сообщаем, что текстуры обрабатывает условный рендерер.
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;

    ui::WindowManager wm;
    wm.addWindow("chat", true, ImVec2(10, 20), ImVec2(300, 200));

    ui::WindowCoordinator wc;
    wc.setWindowManager(&wm);
    wc.registerWindow("chat", []() {
        ImGui::Begin("Chat");
        ImGui::End();
    }, true, "Chat");

    auto frame = [&]() {
        ImGui::NewFrame();
        wc.renderAll();
        ImGui::Render();
    };

    frame();  // окно создаётся
    frame();  // стабильный кадр

    ImGuiWindow* w = ImGui::FindWindowByName("Chat");
    check(w != nullptr, "test window exists");
    if (!w) {
        ImGui::DestroyContext();
        return;
    }

    // Фиксируем окно: переходный кадр запоминает геометрию.
    wm.setWindowPinned("chat", true);
    frame();

    const ImVec2 pinned_pos = w->Pos;
    const ImVec2 pinned_size = w->Size;

    // Имитация случайного перетаскивания/ресайза мышью.
    w->Pos = ImVec2(500, 500);
    w->Size = ImVec2(900, 700);
    frame();

    check(w->Pos.x == pinned_pos.x && w->Pos.y == pinned_pos.y,
          "pinned window position is restored before Begin");
    check(w->Size.x == pinned_size.x && w->Size.y == pinned_size.y,
          "pinned window size is restored before Begin");

    // Снятие фиксации: окно снова можно двигать.
    wm.setWindowPinned("chat", false);
    frame();
    w->Pos = ImVec2(400, 300);
    frame();
    check(w->Pos.x == 400.0f && w->Pos.y == 300.0f,
          "unpinned window can move again");

    ImGui::DestroyContext();
}

int main() {
    ui::WindowManager wm;
    wm.addWindow("chat", true, ImVec2(10, 20), ImVec2(300, 200));
    wm.addWindow("files", true, ImVec2(50, 60), ImVec2(400, 300));

    check(!wm.isWindowPinned("chat"), "new window is not pinned by default");
    check(!wm.isWindowPinned("files"), "second window is not pinned by default");
    check(!wm.isWindowPinned("missing"), "unknown window is not pinned");

    // Установка/снятие фиксации
    wm.setWindowPinned("chat", true);
    check(wm.isWindowPinned("chat"), "pin can be set");
    wm.toggleWindowPinned("chat");
    check(!wm.isWindowPinned("chat"), "toggle removes pin");
    wm.toggleWindowPinned("chat");
    check(wm.isWindowPinned("chat"), "toggle sets pin again");

    // Фиксация переживает сохранение/загрузку конфигурации workspace
    ui::WorkspaceConfig config = wm.saveWorkspaceConfig("test");
    ui::WindowManager restored;
    restored.loadWorkspaceConfig(config);
    check(restored.isWindowPinned("chat"), "pin survives workspace save/load");
    check(!restored.isWindowPinned("files"), "unpinned window stays unpinned");

    // Повторная регистрация (addWindow для уже известного окна) не сбрасывает pin
    restored.addWindow("chat", true, ImVec2(0, 0), ImVec2(0, 0));
    check(restored.isWindowPinned("chat"), "pin survives re-registration");
    check(restored.getWindowPosition("chat").x == 10.0f,
          "re-registration keeps saved position");

    // Массовая фиксация/расфиксация
    restored.pinAllWindows(true);
    check(restored.isWindowPinned("chat") && restored.isWindowPinned("files"),
          "pinAll pins every window");
    restored.pinAllWindows(false);
    check(!restored.isWindowPinned("chat") && !restored.isWindowPinned("files"),
          "pinAll(false) unpins every window");

    // Зафиксированное окно не примагничивается (его геометрия не меняется)
    restored.addWindow("fixed", true, ImVec2(13, 17), ImVec2(101, 99));
    restored.getGridSnappingSystem().setEnabled(true);
    restored.setWindowPinned("fixed", true);
    restored.snapWindowToGrid("fixed");
    restored.snapWindowSizeToGrid("fixed");
    check(restored.getWindowPosition("fixed").x == 13.0f &&
          restored.getWindowPosition("fixed").y == 17.0f,
          "pinned window position is not snapped");
    check(restored.getWindowSize("fixed").x == 101.0f &&
          restored.getWindowSize("fixed").y == 99.0f,
          "pinned window size is not snapped");

    test_coordinator_pin_lock();

    if (failures == 0) {
        std::printf("All window pinning tests passed\n");
        return 0;
    }
    std::fprintf(stderr, "%d window pinning test(s) failed\n", failures);
    return 1;
}

#pragma once
#include "../src/frame_timer.h"
#include <stdexcept>

// The built-in test windows have no panel procedure. Route notifications sent
// directly to the window as the real panel would, while the test owns dispatch
// of posted frames and can deliberately discard them.
template<class Timer>
class TestRefreshWindow {
public:
    TestRefreshWindow(HWND window, Timer& timer) : window_(window), timer_(timer) {
        SetWindowLongPtr(window_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        previous_ = reinterpret_cast<WNDPROC>(SetWindowLongPtr(window_, GWLP_WNDPROC,
            reinterpret_cast<LONG_PTR>(procedure)));
    }
    ~TestRefreshWindow() {
        SetWindowLongPtr(window_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(previous_));
        SetWindowLongPtr(window_, GWLP_USERDATA, 0);
    }
private:
    static LRESULT CALLBACK procedure(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<TestRefreshWindow*>(GetWindowLongPtr(window, GWLP_USERDATA));
        if (msg == csp::RefreshMessage::check_message) {
            self->timer_.check_delivery(wp,csp::RefreshMessage::next_queued_timer(window));
            return 0;
        }
        return CallWindowProc(self->previous_, window, msg, wp, lp);
    }
    HWND window_;
    Timer& timer_;
    WNDPROC previous_ = nullptr;
};

// Keep ordinary posted work ahead of system-generated low-priority timers.
inline MSG next_busy_refresh(HWND window, UINT work = WM_APP + 31) {
    constexpr WPARAM peer_id = 31;
    if (!PostMessage(window, work, peer_id, 0)) throw std::runtime_error("queue peer UI work");
    MSG msg{};
    const auto until = GetTickCount64() + 2000;
    bool found = false;
    while (GetTickCount64() < until) {
        if (!PeekMessage(&msg, window, 0, 0, PM_REMOVE)) continue;
        if (msg.message == work && msg.wParam == peer_id) {
            if (!PostMessage(window, work, peer_id, 0)) throw std::runtime_error("continue peer UI work");
            Sleep(1);
        } else if (msg.message == WM_TIMER) {
            found = true;
            break;
        } else DispatchMessage(&msg);
    }
    MSG cleanup{};
    if (!PeekMessage(&cleanup, window, work, work, PM_REMOVE) || cleanup.wParam != peer_id)
        throw std::runtime_error("test peer work missing");
    if (!found) throw std::runtime_error("refresh did not recover while the queue was busy");
    return msg;
}

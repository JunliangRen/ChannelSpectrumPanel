#pragma once
#include <windows.h>
#include <mmsystem.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#pragma comment(lib,"winmm.lib")
namespace csp {
// WM_TIMER is serviced by native interaction loops that can defer WM_APP.
// Small timer IDs are reserved for the panel's ordinary window timers.
inline WPARAM next_refresh_token() noexcept {
    static std::atomic<UINT_PTR> next{0x10000};
    for(;;){const auto token=next.fetch_add(1);if(token>=0x10000)return token;}
}
class RefreshMessage {
public:
    static constexpr UINT message = WM_TIMER;
    static constexpr UINT check_message = WM_APP + 104;

    bool start(HWND window) noexcept {
        if (!window) return false;
        watchdog_ = CreateThreadpoolTimer(check_pending, this, nullptr);
        if (!watchdog_) return false;
        window_ = window;
        // Two timer samples and a confirming UI probe normally take 10-15 ms.
        // A healthy queue needs no probe messages.
        constexpr DWORD interval_ms = 5;
        LARGE_INTEGER relative{};
        relative.QuadPart = -static_cast<LONGLONG>(interval_ms) * 10000;
        FILETIME due{relative.LowPart, static_cast<DWORD>(relative.HighPart)};
        SetThreadpoolTimer(watchdog_, &due, interval_ms, 0);
        return true;
    }

    // The owner synchronously drains the multimedia callbacks before stop().
    void stop() noexcept {
        if (watchdog_) {
            SetThreadpoolTimer(watchdog_, nullptr, 0, 0);
            WaitForThreadpoolTimerCallbacks(watchdog_, TRUE);
            CloseThreadpoolTimer(watchdog_);
            watchdog_ = nullptr;
        }
        window_ = nullptr;
        examined_ = missing_ = 0;
        observed_ = 0;
        checking_ = 0;
        pending_ = 0;
    }

    void post() noexcept {
        if (pending_.load()) return;
        WPARAM empty = 0;
        auto token = next_refresh_token();
        if (!pending_.compare_exchange_strong(empty, token)) return;
        if (!PostMessage(window_, message, token, 0)) consume(token);
    }

    bool consume(WPARAM token) noexcept {
        return token && pending_.compare_exchange_strong(token, 0);
    }

    static MSG next_queued_timer(HWND window) noexcept {
        MSG queued{};
        if (PeekMessage(&queued, window, message, message, PM_NOREMOVE | (QS_POSTMESSAGE << 16)))
            return queued;
        return {};
    }

    void check_delivery(WPARAM token, const MSG& queued) noexcept {
        if (!token || checking_.load() != token) return;
        if (pending_.load() == token) {
            const auto now = GetTickCount64();
            if (examined_ != token) {
                examined_ = token;
                examined_at_ = now;
            }
            // Posted timers are FIFO. A newer front entry proves that this
            // request has already left the queue, even if another component
            // keeps posting WM_TIMER to the same window. Preserve a frame
            // which is still queued during modal or slow UI dispatch.
            const DWORD front_age = static_cast<DWORD>(now) - queued.time;
            const bool absent = !queued.message ||
                (queued.wParam != token && front_age < now - examined_at_);
            // A nested message pump can service a probe after PM_REMOVE but
            // before DispatchMessage. Give that frame a chance to arrive.
            if (absent && missing_ == token) consume(token);
            missing_ = absent ? token : 0;
        }
        checking_.compare_exchange_strong(token, 0);
    }

private:
    static void CALLBACK check_pending(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) noexcept {
        auto& self = *static_cast<RefreshMessage*>(context);
        const WPARAM pending = self.pending_.load();
        if (self.observed_.exchange(pending) != pending || !pending) return;
        WPARAM empty = 0;
        if (!self.checking_.compare_exchange_strong(empty, pending)) return;
        // A cross-thread notification is serviced even by a busy GetMessage
        // loop. Keep only one in flight. Never wait for the UI during teardown.
        if (!SendNotifyMessage(self.window_, check_message, pending, 0)) {
            auto token = pending;
            self.checking_.compare_exchange_strong(token, 0);
        }
    }

    HWND window_ = nullptr;
    WPARAM examined_ = 0, missing_ = 0; // UI thread only
    ULONGLONG examined_at_ = 0;
    PTP_TIMER watchdog_ = nullptr;
    std::atomic<WPARAM> pending_{0}, observed_{0}, checking_{0};
};
inline uint32_t frame_clock_ms() noexcept {
    static const double ticks_per_ms=[] {LARGE_INTEGER f{};QueryPerformanceFrequency(&f);return double(f.QuadPart)/1000;}();
    LARGE_INTEGER now{};QueryPerformanceCounter(&now);
    return static_cast<uint32_t>(static_cast<uint64_t>(double(now.QuadPart)/ticks_per_ms));
}
// Absolute deadlines avoid accumulating callback/work duration into the next frame.
struct FrameDeadline {
    double next=0,period=1;
    void reset(double now,double step) noexcept {period=step;next=now+step;}
    bool due(double now) noexcept {
        if(now<next)return false;
        next+=(std::floor((now-next)/period)+1)*period;
        return true;
    }
};
class FrameTimer {
public:
    static constexpr UINT message=RefreshMessage::message;
    FrameTimer()=default;
    FrameTimer(const FrameTimer&)=delete;
    FrameTimer& operator=(const FrameTimer&)=delete;
    ~FrameTimer(){stop();}
    bool start(HWND window,double fps) noexcept {
        stop();
        LARGE_INTEGER frequency{},now{};
        if(!std::isfinite(fps) || fps<1 || fps>1000 || !QueryPerformanceFrequency(&frequency) || !QueryPerformanceCounter(&now))return false;
        deadline_.reset(double(now.QuadPart),double(frequency.QuadPart)/fps);
        if(!refresh_.start(window))return false;
        period_=timeBeginPeriod(1)==TIMERR_NOERROR;
        timer_=timeSetEvent(1,1,callback,reinterpret_cast<DWORD_PTR>(this),TIME_PERIODIC|TIME_CALLBACK_FUNCTION|TIME_KILL_SYNCHRONOUS);
        if(!timer_){stop();return false;}return true;
    }
    void stop() noexcept {
        if(timer_){timeKillEvent(timer_);timer_=0;}
        if(period_){timeEndPeriod(1);period_=false;}
        refresh_.stop();
    }
    void check_delivery(WPARAM token, const MSG& queued) noexcept {
        refresh_.check_delivery(token, queued);
    }
    bool consume(WPARAM token) noexcept {
        return timer_ && refresh_.consume(token);
    }
private:
    static void CALLBACK callback(UINT,UINT,DWORD_PTR user,DWORD_PTR,DWORD_PTR) noexcept {
        auto* self=reinterpret_cast<FrameTimer*>(user);

        if(self->callback_busy_.test_and_set(std::memory_order_acquire))return;
        LARGE_INTEGER now{};
        if(QueryPerformanceCounter(&now) && self->deadline_.due(double(now.QuadPart)))self->refresh_.post();
        self->callback_busy_.clear(std::memory_order_release);
    }
    MMRESULT timer_=0;
    bool period_=false;
    RefreshMessage refresh_;
    std::atomic_flag callback_busy_=ATOMIC_FLAG_INIT;
    FrameDeadline deadline_;
};
}

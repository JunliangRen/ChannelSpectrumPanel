#pragma once
#include <ddraw.h>
#include <mmsystem.h>
#include <atomic>
#include <memory>
#include <functional>
#include <chrono>
#include <process.h>
#include "frame_timer.h"
#pragma comment(lib,"dxguid.lib")
// DirectDraw is created, queried and released on a single owning thread.
class ScanlineDevice {
public:
    virtual ~ScanlineDevice(){reset();}
    virtual bool initialize(HWND window){
        reset();module_=LoadLibraryExW(L"ddraw.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        if(!module_)return false;
        using Create=HRESULT(WINAPI*)(GUID*,void**,REFIID,IUnknown*);
        auto create=reinterpret_cast<Create>(GetProcAddress(module_,"DirectDrawCreateEx"));
        if(!create || FAILED(create(nullptr,reinterpret_cast<void**>(&draw_),IID_IDirectDraw7,nullptr)) ||
            FAILED(draw_->SetCooperativeLevel(window,DDSCL_NORMAL))){reset();return false;}
        return true;
    }
    virtual void set_active(bool) noexcept {}
    // Called by the multimedia timer. Only signal the worker here.
    virtual void request_sample() noexcept {}
    virtual void reset() noexcept {if(draw_){draw_->Release();draw_=nullptr;}if(module_){FreeLibrary(module_);module_=nullptr;}}
    virtual HRESULT scanline(DWORD& scan) noexcept {return draw_?draw_->GetScanLine(&scan):E_FAIL;}
private:HMODULE module_=nullptr;IDirectDraw7* draw_=nullptr;
};
// The worker never receives a panel pointer or HWND. Cancellation does not wait
// for a driver call. Its shared state and module reference outlive the panel.
class AsyncScanlineDevice final : public ScanlineDevice {
    struct State {
        HANDLE wake=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        std::atomic<bool> cancelled{false};
        // Zero means paused. The UI owns the counter and the worker alone
        // publishes samples, including the activation they came from.
        unsigned serial=0;
        std::atomic<unsigned> active{0},published{0};
        std::atomic<unsigned long long> sample{0};
        std::function<std::unique_ptr<ScanlineDevice>()> factory;
        ~State(){if(wake)CloseHandle(wake);}
    };
    // Shared across all panels in this module, including cancelled workers.
    // The slot remains occupied until all driver calls and cleanup have returned.
    inline static std::atomic<unsigned> workers_{0};
    struct Slot {
        bool acquired=false;
        Slot() noexcept {
            auto count=workers_.load();
            while(count<4){if(workers_.compare_exchange_weak(count,count+1)){acquired=true;break;}}
        }
        ~Slot(){if(acquired)--workers_;}
    };
    struct Job {Slot slot;std::shared_ptr<State> state;};
public:
    using Launch=decltype(&_beginthreadex);
    using Factory=std::function<std::unique_ptr<ScanlineDevice>()>;
    explicit AsyncScanlineDevice(Factory factory=[] {return std::make_unique<ScanlineDevice>();}, Launch launch=_beginthreadex):factory_(std::move(factory)),launch_(launch){}
    ~AsyncScanlineDevice(){reset();}
    AsyncScanlineDevice(const AsyncScanlineDevice&)=delete;
    AsyncScanlineDevice& operator=(const AsyncScanlineDevice&)=delete;
    bool initialize(HWND) override {
        reset();
        try {
            auto job=std::make_unique<Job>();if(!job->slot.acquired)return false;
            auto state=std::make_shared<State>();if(!state->wake)return false;
            state->factory=factory_;job->state=state;
            // The MSVC UCRT pins the entry-point module before starting the
            // thread and releases it after CRT cleanup on normal return.
            auto* context=job.release();
            const auto thread=launch_(nullptr,0,worker,context,0,nullptr);
            if(!thread){delete context;return false;}
            CloseHandle(reinterpret_cast<HANDLE>(thread));state_=std::move(state);return true;
        }catch(...){return false;}
    }
    void set_active(bool active) noexcept override {
        if(!state_)return;
        if(active && ++state_->serial==0)++state_->serial;
        state_->active=active?state_->serial:0;
        SetEvent(state_->wake);
    }
    void reset() noexcept override {
        if(state_){state_->cancelled=true;SetEvent(state_->wake);state_.reset();}
    }
    // The timer is synchronously stopped before state_ can change.
    void request_sample() noexcept override {
        if(state_)SetEvent(state_->wake);
    }
    HRESULT scanline(DWORD& scan) noexcept override {
        if(!state_)return E_FAIL;
        const auto active=state_->active.load();
        if(!active)return E_FAIL;
        request_sample();
        if(state_->published.load()!=active)return E_FAIL;
        const auto sample=state_->sample.load();
        // Reject old samples (including those left over after pause/resume).
        if(!sample || DWORD(milliseconds()-DWORD(sample>>32))>4)return E_FAIL;
        scan=DWORD(sample)-1;return S_OK;
    }
private:
    static DWORD milliseconds() noexcept {
        return DWORD(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    static unsigned __stdcall worker(void* context) noexcept {
        std::unique_ptr<Job> job(static_cast<Job*>(context));
        {
            auto state=std::move(job->state);
            try {
                auto device=state->factory();
                // DDSCL_NORMAL explicitly allows NULL: no panel-window lifetime
                // or cross-thread SetCooperativeLevel dependency.
                const bool initialized=!state->cancelled && device && device->initialize(nullptr);
                if(initialized){
                    while(!state->cancelled){
                        if(WaitForSingleObject(state->wake,INFINITE)!=WAIT_OBJECT_0)break;
                        if(state->cancelled)break;
                        const auto active=state->active.load();
                        if(!active)continue;
                        // Driver time counts against the sample lifetime.
                        const auto started=milliseconds();
                        DWORD scan=0;const auto result=device->scanline(scan);
                        state->sample=SUCCEEDED(result)?(static_cast<unsigned long long>(started)<<32)|(scan+1ULL):0;
                        state->published=active;
                    }
                }
                if(device)device->reset();
            }catch(...){/* Keep the regular cadence active. */}
        }
        // Return through the UCRT trampoline: do not call ExitThread or
        // FreeLibraryAndExitThread and bypass its module/CRT cleanup.
        return 0;
    }
    Factory factory_;Launch launch_;std::shared_ptr<State> state_;
};
// Multimedia timer cancellation is synchronous; driver cancellation is not.

class ScanlineSync {
public:
    static constexpr UINT message=csp::RefreshMessage::message;
    ScanlineSync():device_(system_device_){}
    explicit ScanlineSync(ScanlineDevice& device):device_(device){}
    ~ScanlineSync(){stop();}
    ScanlineSync(const ScanlineSync&)=delete;
    ScanlineSync& operator=(const ScanlineSync&)=delete;
    void pause() noexcept {
        if(timer_){timeKillEvent(timer_);timer_=0;}
        if(period_){timeEndPeriod(1);period_=false;}
        refresh_.stop();device_.set_active(false);
    }
    void stop() noexcept {pause();device_.reset();initialized_=failed_=false;window_=nullptr;}
    bool start(HWND window,double fps=60){
        pause();
        if(!std::isfinite(fps) || fps<1 || fps>1000)return false;
        if(window_!=window){stop();window_=window;}
        // A driver failure must not trigger another costly attempt on every host event.
        if(failed_)return false;
        if(!initialized_){
            if(!device_.initialize(window)){device_.reset();failed_=true;return false;}
            initialized_=true;
        }
        LARGE_INTEGER now{},frequency{};
        if(!QueryPerformanceCounter(&now) || !QueryPerformanceFrequency(&frequency) || !refresh_.start(window))return false;
        frequency_=double(frequency.QuadPart);last_=double(now.QuadPart);deadline_.reset(last_,frequency_/fps);
        next_post_=static_cast<LONGLONG>(std::ceil(deadline_.next));
        device_.set_active(true);
        period_=timeBeginPeriod(1)==TIMERR_NOERROR;
        timer_=timeSetEvent(2,1,callback,reinterpret_cast<DWORD_PTR>(this),TIME_PERIODIC|TIME_CALLBACK_FUNCTION|TIME_KILL_SYNCHRONOUS);
        if(!timer_){pause();return false;}return true;
    }
    void check_delivery(WPARAM token, const MSG& queued) noexcept {
        refresh_.check_delivery(token, queued);
    }
    bool ready(WPARAM token,HWND output=nullptr){
        if(!timer_ || !initialized_ || !refresh_.consume(token))return false;
        LARGE_INTEGER stamp{};QueryPerformanceCounter(&stamp);const double now=double(stamp.QuadPart);
        if(now<deadline_.next)return false;
        DWORD scan=0;
        // Use the same period for the timer gate and the UI's bounded wait.
        if(now-last_<2*deadline_.period && SUCCEEDED(device_.scanline(scan))){
            if(!output)output=window_;
            RECT rect{};
            MONITORINFO monitor{sizeof(monitor)};
            if(GetWindowRect(output,&rect) &&
               GetMonitorInfo(MonitorFromWindow(output,MONITOR_DEFAULTTONEAREST),&monitor) &&
               (monitor.dwFlags&MONITORINFOF_PRIMARY)){
                const auto& screen=monitor.rcMonitor;
                const bool covers=rect.top<=screen.top && rect.bottom>=screen.bottom;
                const int y=screen.top+int(scan);
                if(!covers && y>=rect.top-100 && y<=rect.bottom)return false;
            }
        }
        last_=now;deadline_.due(now);
        next_post_=static_cast<LONGLONG>(std::ceil(deadline_.next));
        return true;
    }
private:
    static void CALLBACK callback(UINT,UINT,DWORD_PTR user,DWORD_PTR,DWORD_PTR){
        auto& self=*reinterpret_cast<ScanlineSync*>(user);
        LARGE_INTEGER stamp{};
        if(!QueryPerformanceCounter(&stamp))return;
        const auto remaining=self.next_post_.load()-stamp.QuadPart;
        if(remaining>0){
            // Prime the driver worker just before the deadline. Its samples
            // expire after 4 ms. No UI dispatch is needed for this work.
            if(remaining<=self.frequency_*0.003)self.device_.request_sample();
            return;
        }
        // While the beam is over the panel, ready() keeps the deadline due.
        self.refresh_.post();
    }
    std::atomic<LONGLONG> next_post_{0};
    AsyncScanlineDevice system_device_;ScanlineDevice& device_;
    HWND window_=nullptr;MMRESULT timer_=0;
    bool initialized_=false,failed_=false;
    csp::RefreshMessage refresh_;
    bool period_=false;double last_=0,frequency_=1;
    csp::FrameDeadline deadline_;
};

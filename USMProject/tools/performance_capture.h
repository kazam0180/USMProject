#pragma once

#include "cost_span.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <string_view>

namespace usm_report {

// One optional rolling capture per game session. The render thread only
// counts samples and copies the bounded snapshot. The writer owns file I/O.
class PerformanceCapture {
    using Clock = std::chrono::steady_clock;
    static constexpr std::size_t kWindows = 32;
    static constexpr double kWindowMs = 8000;
    static constexpr std::array<double,13> kFrameLimits{
        4,8,12,16.67,20,25,33.33,40,50,67,100,200,500};
    static constexpr std::array<const char*,22> kStages{
        "read_pack","districts","compose","apply_scene","wait_for_stream",
        "spawn_actor","scripts","people","traffic","pad_poll","pad_discover","gpu_wait","present",
        "movie_audio","movie_decode","cut_apply","cut_exit","gpu_submit","scene_upload","bounds","hud","volumes"};

public:
    struct Settings {
        const char* scene = "menu";
        const char* mission = "";
        unsigned width = 0, height = 0, picture = 0, scale_pct = 0, msaa = 0, fps_limit = 0;
        bool vsync = false, venom = false, remaster = false;
        bool operator==(const Settings& b) const {
            return scene == b.scene && mission == b.mission && width == b.width && height == b.height &&
                picture == b.picture && scale_pct == b.scale_pct && msaa == b.msaa && fps_limit == b.fps_limit &&
                vsync == b.vsync && venom == b.venom && remaster == b.remaster;
        }
    };
    struct Adapter {
        unsigned vendor = 0, device = 0, driver = 0;
        const char* type = "unknown";
        unsigned count = 0;
        bool fallback = false;
    };

    ~PerformanceCapture() {
        if (!work_) return;
        if (g_cost_parts == &costs_) g_cost_parts = nullptr;
        WaitForThreadpoolWorkCallbacks(work_,FALSE);
        save_window();
        snapshot();
        write();
        CloseThreadpoolWork(work_);
    }
    PerformanceCapture() = default;
    PerformanceCapture(const PerformanceCapture&) = delete;
    PerformanceCapture& operator=(const PerformanceCapture&) = delete;

    void start(const std::filesystem::path& root, bool vulkan, Adapter adapter) {
        if (root.empty()) return;
#ifdef OPENUSM_LINUX_PORT
        path_ = root / "Diagnostics/USMProject-Performance.jsonl"; // [linux-port]
        temporary_ = path_;
        temporary_ += "."+std::to_string(GetCurrentProcessId())+".tmp";
#else
        path_ = root / L"Diagnostics/USMProject-Performance.jsonl";
        temporary_ = path_;
        temporary_ += L"."+std::to_wstring(GetCurrentProcessId())+L".tmp";
#endif
        vulkan_ = vulkan;
        adapter_ = adapter;
        SYSTEM_INFO cpu{};
        GetNativeSystemInfo(&cpu);
        cores_ = cpu.dwNumberOfProcessors;
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof(memory);
        if (GlobalMemoryStatusEx(&memory)) ram_ = memory.ullTotalPhys >> 20;
        started_ = Clock::now();
        work_ = CreateThreadpoolWork(&PerformanceCapture::callback,this,nullptr);
    }
    bool active() const { return work_ != nullptr; }

    void begin(Settings settings, bool foreground, Clock::time_point now) {
        if (sample_.foreground != foreground || !(sample_.settings == settings)) {
            save_window();
            last_present_ = {};
        } else if (sample_.frames && ms(window_start_,now) >= kWindowMs) {
            save_window();
        }
        sample_.settings = settings;
        sample_.foreground = foreground;
        if (!sample_.frames) window_start_ = now;
        // The enhanced pass supplies the previous completed GPU interval,
        // separate from CPU scopes and waits. No query is added to a frame.
        costs_["enhanced_gpu_ms"] = 0;
        g_cost_parts = &costs_;
    }

    void suspend() {
        if (!active()) return;
        save_window();
        last_present_ = {};
    }

    void end(bool presented, Clock::time_point render_started, Clock::time_point now) {
        if (g_cost_parts != &costs_) return;
        g_cost_parts = nullptr;
        for (std::size_t i = 0; i < kStages.size(); ++i) {
            const auto at = costs_.find(kStages[i]);
            if (at != costs_.end()) {
                sample_.stage_peak[i] = std::max(sample_.stage_peak[i],static_cast<unsigned>(std::ceil(at->second)));
                at->second = 0;
            }
        }
        const double gpu=costs_["enhanced_gpu_ms"];
        if (gpu>0 && std::isfinite(gpu)) {
            sample_.gpu_sum+=gpu;
            sample_.gpu_peak=std::max(sample_.gpu_peak,gpu);
            ++sample_.gpu_samples;
        }
        sample_.max_render = std::max(sample_.max_render,static_cast<unsigned>(std::ceil(ms(render_started,now))));
        if (!presented) return;
        if (last_present_ != Clock::time_point{}) {
            const double gap = ms(last_present_,now);
            const auto bin = std::lower_bound(kFrameLimits.begin(),kFrameLimits.end(),gap)-kFrameLimits.begin();
            ++sample_.gaps[static_cast<std::size_t>(bin)];
            sample_.sum += gap;
            sample_.max_gap = std::max(sample_.max_gap,static_cast<unsigned>(std::ceil(gap)));
            sample_.over50 += gap > 50;
            sample_.over100 += gap > 100;
            ++sample_.intervals;
        }
        last_present_ = now;
        ++sample_.frames;
        sample_.offset = static_cast<unsigned>(ms(started_,now));
        if (ms(last_write_,now) >= kWindowMs) submit(now);
    }

private:
    struct Window {
        Settings settings;
        bool foreground = true;
        std::array<unsigned,kFrameLimits.size()+1> gaps{};
        std::array<unsigned,kStages.size()> stage_peak{};
        double sum = 0, gpu_sum = 0, gpu_peak = 0;
        unsigned gpu_samples = 0;
        unsigned frames = 0, intervals = 0, offset = 0, max_gap = 0, max_render = 0, over50 = 0, over100 = 0;
        double percentile95() const {
            const auto rank = (intervals*95+99)/100;
            unsigned seen = 0;
            for (std::size_t i = 0; i < kFrameLimits.size(); ++i) {
                seen += gaps[i];
                if (seen >= rank) return intervals ? kFrameLimits[i] : 0;
            }
            return max_gap;
        }
    };

    static double ms(Clock::time_point first, Clock::time_point last) {
        return std::chrono::duration<double,std::milli>(last-first).count();
    }
    void save_window() {
        if (sample_.frames) {
            windows_[next_] = sample_;
            next_ = (next_+1)%kWindows;
            size_ = std::min(size_+1,kWindows);
        }
        sample_ = {};
        for (auto& entry : costs_) entry.second = 0;
    }
    void snapshot() {
        const auto completed = std::min(size_,kWindows-static_cast<std::size_t>(sample_.frames != 0));
        const auto first = (next_+kWindows-completed)%kWindows;
        for (std::size_t i = 0; i < completed; ++i) writing_[i] = windows_[(first+i)%kWindows];
        writing_size_ = completed;
        if (sample_.frames) writing_[writing_size_++] = sample_;
    }
    void submit(Clock::time_point now) {
        if (busy_.exchange(true,std::memory_order_acq_rel)) return;
        snapshot();
        last_write_ = now;
        SubmitThreadpoolWork(work_);
    }
    static void CALLBACK callback(PTP_CALLBACK_INSTANCE,void* context,PTP_WORK) {
        auto& capture = *static_cast<PerformanceCapture*>(context);
        capture.write();
        capture.busy_.store(false,std::memory_order_release);
    }
    void write() const noexcept {
        if (!writing_size_) return;
        try {
            std::filesystem::create_directories(path_.parent_path());
            std::ofstream out(temporary_,std::ios::binary | std::ios::trunc);
            out.imbue(std::locale::classic());
            out << R"({"schema":1,"build":")" USMPROJECT_VERSION R"(","renderer":")"
                << (vulkan_ ? "Vulkan" : "D3D9") << R"(","gpu_vendor":)" << adapter_.vendor
                << R"(,"gpu_device":)" << adapter_.device << R"(,"gpu_driver_raw":)" << adapter_.driver
                << R"(,"gpu_type":")" << adapter_.type << R"(","gpu_count":)" << adapter_.count
                << R"(,"gpu_preference_fallback":)" << (adapter_.fallback ? "true" : "false")
                << R"(,"logical_cpus":)" << cores_ << R"(,"ram_mib":)" << ram_ << "}\n";
            out << std::fixed << std::setprecision(2);
            for (std::size_t i = 0; i < writing_size_; ++i) {
                const auto& w = writing_[i];
                const auto& s = w.settings;
                out << R"({"scene":")" << s.scene << R"(","mission":")" << s.mission
                    << R"(","edition":")" << (s.remaster ? "remaster" : "original")
                    << R"(","hero":")" << (s.venom ? "venom" : "spider-man")
                    << R"(","ms_since_launch":)" << w.offset << R"(,"width":)" << s.width << R"(,"height":)" << s.height
                    << R"(,"picture":)" << s.picture << R"(,"scale_pct":)" << s.scale_pct
                    << R"(,"msaa":)" << s.msaa << R"(,"fps_limit":)" << s.fps_limit << R"(,"vsync":)" << s.vsync
                    << R"(,"foreground":)" << (w.foreground ? "true" : "false")
                    << R"(,"frames":)" << w.frames << R"(,"intervals":)" << w.intervals
                    << R"(,"mean_ms":)" << (w.intervals ? w.sum/w.intervals : 0)
                    << R"(,"p95_ms_upper":)" << w.percentile95() << R"(,"max_gap_ms":)" << w.max_gap
                    << R"(,"max_render_ms":)" << w.max_render << R"(,"over_50ms":)" << w.over50
                    << R"(,"enhanced_gpu_samples":)" << w.gpu_samples
                    << R"(,"enhanced_gpu_mean_ms":)" << (w.gpu_samples ? w.gpu_sum/w.gpu_samples : 0)
                    << R"(,"enhanced_gpu_peak_ms":)" << w.gpu_peak
                    << R"(,"over_100ms":)" << w.over100 << R"(,"stage_peak_ms":{)";
                for (std::size_t j = 0; j < kStages.size(); ++j) {
                    if (j) out << ',';
                    out << '"' << kStages[j] << "\":" << w.stage_peak[j];
                }
                out << "}}\n";
            }
            out.close();
#ifdef OPENUSM_LINUX_PORT
            if (out) { std::error_code ec_; std::filesystem::rename(temporary_,path_,ec_); if (!ec_) return; } // [linux-port]
#else
            if (out && MoveFileExW(temporary_.c_str(),path_.c_str(),MOVEFILE_REPLACE_EXISTING)) return;
#endif
            std::error_code ignored;
            std::filesystem::remove(temporary_,ignored);
        } catch (...) {} // A read-only installation can still play.
    }

    PTP_WORK work_ = nullptr;
    std::atomic<bool> busy_{false};
    std::filesystem::path path_, temporary_;
    Adapter adapter_;
    unsigned cores_ = 0;
    unsigned long long ram_ = 0;
    bool vulkan_ = false;
    Clock::time_point started_{}, window_start_{}, last_present_{}, last_write_{};
    std::map<std::string,double> costs_;
    Window sample_;
    std::array<Window,kWindows> windows_{}, writing_{};
    std::size_t next_ = 0, size_ = 0, writing_size_ = 0;
};

} // namespace usm_report

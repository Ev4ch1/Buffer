#include "replay.h"
#include <cstdarg>
#include <cstdio>
#include <share.h>
#include <algorithm>

// ---------------------------------------------------------------- time
static LARGE_INTEGER QpcFreq() { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }
static LARGE_INTEGER QpcNow() { LARGE_INTEGER c; QueryPerformanceCounter(&c); return c; }
static const LARGE_INTEGER g_freq = QpcFreq();
static const LARGE_INTEGER g_t0 = QpcNow();

int64_t NowHns() {
    int64_t d = QpcNow().QuadPart - g_t0.QuadPart;
    int64_t f = g_freq.QuadPart;
    return (d / f) * kHnsPerSec + (d % f) * kHnsPerSec / f;
}

// ---------------------------------------------------------------- staying out of the game's way
// On hybrid CPUs (e.g. i7-1255U: 2 P-cores + 8 E-cores) the whole process prefers the E-cores
// (process default CPU sets, so Media Foundation's own worker threads follow too), runs under
// EcoQoS (Windows' efficiency mode: lower clocks, E-core scheduling) and at below-normal priority.
// CPU sets are a soft preference: if every E-core is busy Windows may still borrow a P-core.
static std::vector<ULONG> g_eCores;
static int g_pCount = 0;

void InitBackgroundProcess() {
    ULONG len = 0;
    GetSystemCpuSetInformation(nullptr, 0, &len, GetCurrentProcess(), 0);
    std::vector<uint8_t> buf(len);
    auto* base = (SYSTEM_CPU_SET_INFORMATION*)buf.data();
    if (len && GetSystemCpuSetInformation(base, len, &len, GetCurrentProcess(), 0)) {
        BYTE lo = 255, hi = 0;
        for (ULONG off = 0; off < len;) {
            auto* e = (SYSTEM_CPU_SET_INFORMATION*)(buf.data() + off);
            if (e->Type == CpuSetInformation) { lo = std::min(lo, e->CpuSet.EfficiencyClass); hi = std::max(hi, e->CpuSet.EfficiencyClass); }
            off += e->Size;
        }
        for (ULONG off = 0; off < len && lo != hi;) {
            auto* e = (SYSTEM_CPU_SET_INFORMATION*)(buf.data() + off);
            if (e->Type == CpuSetInformation) {
                if (e->CpuSet.EfficiencyClass == lo) g_eCores.push_back(e->CpuSet.Id);   // lowest class = E-cores
                else g_pCount++;
            }
            off += e->Size;
        }
    }
    const bool hybrid = !g_eCores.empty();
    if (hybrid) SetProcessDefaultCpuSets(GetCurrentProcess(), g_eCores.data(), (ULONG)g_eCores.size());
    PROCESS_POWER_THROTTLING_STATE pt{ PROCESS_POWER_THROTTLING_CURRENT_VERSION, PROCESS_POWER_THROTTLING_EXECUTION_SPEED,
                                       PROCESS_POWER_THROTTLING_EXECUTION_SPEED };
    const bool eco = SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof pt) != FALSE;
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    if (hybrid) Log("CPU: hybrid, recording on %zu E-core threads (leaving %d P-core threads to the game), EcoQoS %s, below-normal priority",
                    g_eCores.size(), g_pCount, eco ? "on" : "unavailable");
    else Log("CPU: not hybrid, EcoQoS %s, below-normal priority", eco ? "on" : "unavailable");
}

void CpuTopology(int& logical, int& pThreads, int& eThreads) {
    logical = (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    eThreads = (int)g_eCores.size();
    pThreads = eThreads ? g_pCount : logical;
}

void MakeBackgroundThread(const wchar_t* name) {
    HANDLE t = GetCurrentThread();
    if (name) SetThreadDescription(t, name);
    SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
    THREAD_POWER_THROTTLING_STATE pt{ THREAD_POWER_THROTTLING_CURRENT_VERSION, THREAD_POWER_THROTTLING_EXECUTION_SPEED,
                                      THREAD_POWER_THROTTLING_EXECUTION_SPEED };
    SetThreadInformation(t, ThreadPowerThrottling, &pt, sizeof pt);
    if (!g_eCores.empty()) SetThreadSelectedCpuSets(t, g_eCores.data(), (ULONG)g_eCores.size());
}

// ---------------------------------------------------------------- log
static std::mutex g_logMutex;
static FILE* g_logFile = nullptr;
static bool g_logConsole = false;

void InitLog(const std::wstring& path, bool console) {
    g_logConsole = console;
    // Readable while running. A GPU-switch relaunch appends, so the reason for the switch stays in the log.
    const bool keep = wcsstr(GetCommandLineW(), L"--gpu-switched") != nullptr;
    g_logFile = _wfsopen(path.c_str(), keep ? L"a" : L"w", _SH_DENYNO);
    if (console) SetConsoleOutputCP(CP_UTF8);
}

void CloseLog() {
    std::lock_guard<std::mutex> l(g_logMutex);
    if (g_logFile) { fclose(g_logFile); g_logFile = nullptr; }
}

void Log(const char* fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[1100];
    snprintf(line, sizeof line, "[%02d:%02d:%02d] %s\n", t.wHour, t.wMinute, t.wSecond, msg);
    std::lock_guard<std::mutex> l(g_logMutex);
    if (g_logConsole) { fputs(line, stdout); fflush(stdout); }
    if (g_logFile) { fputs(line, g_logFile); fflush(g_logFile); }
}

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

// ---------------------------------------------------------------- ring buffer
bool ReplayBuffer::AdjustLocked(int64_t& pts) {
    if (inGap_ && pts >= gapStart_) return false;
    int64_t shift = baseShift_;
    for (auto& g : gaps_) {
        if (pts >= g.end) shift += g.end - g.start;
        else if (pts >= g.start) return false;  // produced while paused
    }
    pts -= shift;
    return true;
}

void ReplayBuffer::BeginGap(int64_t t) {
    std::lock_guard<std::mutex> l(m_);
    if (inGap_) return;
    inGap_ = true;
    gapStart_ = t;
}

void ReplayBuffer::EndGap(int64_t t) {
    std::lock_guard<std::mutex> l(m_);
    if (!inGap_) return;
    inGap_ = false;
    if (t > gapStart_) gaps_.push_back({ gapStart_, t });
    if (gaps_.size() > 32) { baseShift_ += gaps_[0].end - gaps_[0].start; gaps_.erase(gaps_.begin()); }
}

void ReplayBuffer::PushVideo(std::shared_ptr<Packet> p) {
    std::lock_guard<std::mutex> l(m_);
    if (!AdjustLocked(p->pts)) return;
    if (tap_) tap_->OnPacket(p, true);   // Normal Recording: same packet, no copy
    v_.push_back(std::move(p));
    TrimLocked();
}

void ReplayBuffer::PushAudio(std::shared_ptr<Packet> p) {
    std::lock_guard<std::mutex> l(m_);
    if (!AdjustLocked(p->pts)) return;
    if (tap_) tap_->OnPacket(p, false);
    a_.push_back(std::move(p));
    if (v_.empty()) {  // audio-only safety trim
        while (!a_.empty() && a_.front()->pts < a_.back()->pts - window_ - kHnsPerSec) a_.pop_front();
    }
}

double ReplayBuffer::SecondsBuffered() {
    std::lock_guard<std::mutex> l(m_);
    return v_.size() < 2 ? 0.0 : (v_.back()->pts - v_.front()->pts) / (double)kHnsPerSec;
}

void ReplayBuffer::SetParamSets(const std::vector<uint8_t>& sps, const std::vector<uint8_t>& pps) {
    std::lock_guard<std::mutex> l(m_);
    // A restarted pipeline (GPU recovery) with an identical encoder keeps the footage; a different
    // stream (other GPU/encoder/size) can't share a file with the old packets, so drop them.
    if (!sps_.empty() && (sps_ != sps || pps_ != pps) && !v_.empty()) {
        v_.clear();
        Log("Video stream parameters changed: earlier footage dropped from the buffer");
    }
    sps_ = sps;
    pps_ = pps;
    if (tap_) tap_->OnParamSets(sps, pps);
}

void ReplayBuffer::SetTap(std::shared_ptr<PacketTap> tap, bool fromLastKeyframe) {
    std::lock_guard<std::mutex> l(m_);
    if (tap && fromLastKeyframe) {   // hand over what is already buffered from the newest keyframe on (at most one
        size_t k = v_.size();        // GOP), in the same lock as attaching: no gap, no duplicate, no waiting for a keyframe
        while (k > 0 && !v_[k - 1]->key) k--;
        if (k > 0) {
            const int64_t t0 = v_[k - 1]->pts;
            size_t ai = 0;
            for (size_t i = k - 1; i < v_.size(); i++) {
                for (; ai < a_.size() && a_[ai]->pts < v_[i]->pts; ai++) if (a_[ai]->pts >= t0) tap->OnPacket(a_[ai], false);
                tap->OnPacket(v_[i], true);
            }
            for (; ai < a_.size(); ai++) if (a_[ai]->pts >= t0) tap->OnPacket(a_[ai], false);
        }
    }
    tap_ = std::move(tap);
}

void ReplayBuffer::ParamSets(std::vector<uint8_t>& sps, std::vector<uint8_t>& pps) {
    std::lock_guard<std::mutex> l(m_);
    sps = sps_;
    pps = pps_;
}

void ReplayBuffer::TrimLocked() {
    // The buffer must always begin on a keyframe so a save is decodable from frame 0.
    while (!v_.empty() && !v_.front()->key) v_.pop_front();
    if (v_.empty()) return;
    const int64_t cutoff = v_.back()->pts - window_;
    for (;;) {
        size_t j = 1;
        while (j < v_.size() && !v_[j]->key) j++;
        if (j < v_.size() && v_[j]->pts <= cutoff) v_.erase(v_.begin(), v_.begin() + j);
        else break;
    }
    // Hard cap if the encoder ever stops producing IDR frames.
    while (v_.size() > 1 && v_.front()->pts < cutoff - window_) {
        v_.pop_front();
        while (!v_.empty() && !v_.front()->key) v_.pop_front();
    }
    if (!v_.empty()) {
        const int64_t vmin = v_.front()->pts - kHnsPerSec;
        while (!a_.empty() && a_.front()->pts < vmin) a_.pop_front();
    }
}

void ReplayBuffer::Clear() {
    std::lock_guard<std::mutex> l(m_);
    v_.clear();
    a_.clear();
    sps_.clear();
    pps_.clear();
}

ReplayBuffer::Snapshot ReplayBuffer::Take() {
    std::lock_guard<std::mutex> l(m_);
    Snapshot s;
    s.video.assign(v_.begin(), v_.end());
    s.audio.assign(a_.begin(), a_.end());
    s.sps = sps_;
    s.pps = pps_;
    return s;
}

size_t ReplayBuffer::BytesUsed() {
    std::lock_guard<std::mutex> l(m_);
    size_t n = 0;
    for (auto& p : v_) n += p->data.size();
    for (auto& p : a_) n += p->data.size();
    return n;
}

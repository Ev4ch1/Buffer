// Minimal MP4 (ISO BMFF) muxer: one H.264 track (avc1/avcC) + one AAC-LC track (mp4a/esds), or three with
// separate_audio_tracks (1 = game + mic mix, enabled, what players play; 2 = game, 3 = mic: same alternate
// group, not enabled, so editors list them but players don't play them on top of the mix).
// Samples are interleaved by timestamp into a single mdat; moov is written at the end.
#include "replay.h"
#include <algorithm>
#include <condition_variable>
#include <cstdio>

namespace {

struct W {
    std::vector<uint8_t> b;
    void u8(uint32_t v) { b.push_back((uint8_t)v); }
    void u16(uint32_t v) { u8(v >> 8); u8(v); }
    void u24(uint32_t v) { u8(v >> 16); u8(v >> 8); u8(v); }
    void u32(uint32_t v) { u8(v >> 24); u8(v >> 16); u8(v >> 8); u8(v); }
    void str(const char* s) { while (*s) u8(*s++); }
    void bytes(const void* p, size_t n) { auto c = (const uint8_t*)p; b.insert(b.end(), c, c + n); }
    void zeros(size_t n) { b.insert(b.end(), n, 0); }
    size_t box(const char* type) { size_t p = b.size(); u32(0); str(type); return p; }
    size_t full(const char* type, uint8_t ver, uint32_t flags) { size_t p = box(type); u8(ver); u24(flags); return p; }
    void end(size_t p) { uint32_t s = (uint32_t)(b.size() - p); b[p] = s >> 24; b[p + 1] = s >> 16; b[p + 2] = s >> 8; b[p + 3] = (uint8_t)s; }
    void matrix() { u32(0x00010000); u32(0); u32(0); u32(0); u32(0x00010000); u32(0); u32(0); u32(0); u32(0x40000000); }
};

struct Track {
    bool video = false;
    uint32_t id = 0, timescale = 0;
    std::vector<uint32_t> sizes, durations, syncs;  // syncs: 1-based sample numbers
    std::vector<uint64_t> offsets;                    // co64 when any is past 4 GB (long recordings)
    uint64_t mediaDuration = 0;
    uint64_t emptyEditMs = 0;  // leading gap (audio starting after video)
    bool enabled = true;       // tkhd track_enabled
    const char* name = nullptr;   // hdlr name (shown by editors / ffprobe as handler_name)
};

int64_t ToTs(int64_t hns, uint32_t ts) { return (hns * ts + kHnsPerSec / 2) / kHnsPerSec; }

void WriteStts(W& w, const std::vector<uint32_t>& d) {
    size_t p = w.full("stts", 0, 0);
    std::vector<std::pair<uint32_t, uint32_t>> runs;
    for (uint32_t x : d) { if (!runs.empty() && runs.back().second == x) runs.back().first++; else runs.push_back({ 1, x }); }
    w.u32((uint32_t)runs.size());
    for (auto& r : runs) { w.u32(r.first); w.u32(r.second); }
    w.end(p);
}

void WriteTrak(W& w, const Track& t, const VideoInfo& vi, const std::vector<uint8_t>& sps, const std::vector<uint8_t>& pps, int audioKbps) {
    const uint64_t durMs = t.mediaDuration * 1000 / t.timescale;
    size_t trak = w.box("trak");

    size_t tkhd = w.full("tkhd", 0, t.enabled ? 3 : 2);  // (enabled |) in movie
    w.u32(0); w.u32(0); w.u32(t.id); w.u32(0);
    w.u32((uint32_t)(durMs + t.emptyEditMs));
    w.zeros(8);
    w.u16(0); w.u16(t.video ? 0 : 1);  // layer, alternate group
    w.u16(t.video ? 0 : 0x0100); w.u16(0);
    w.matrix();
    w.u32(t.video ? (uint32_t)vi.width << 16 : 0);
    w.u32(t.video ? (uint32_t)vi.height << 16 : 0);
    w.end(tkhd);

    if (t.emptyEditMs > 0) {
        size_t edts = w.box("edts");
        size_t elst = w.full("elst", 0, 0);
        w.u32(2);
        w.u32((uint32_t)t.emptyEditMs); w.u32(0xFFFFFFFF); w.u32(0x00010000);  // empty edit
        w.u32((uint32_t)durMs); w.u32(0); w.u32(0x00010000);
        w.end(elst);
        w.end(edts);
    }

    size_t mdia = w.box("mdia");
    size_t mdhd = w.full("mdhd", 0, 0);
    w.u32(0); w.u32(0); w.u32(t.timescale); w.u32((uint32_t)t.mediaDuration);
    w.u16(0x55C4); w.u16(0);  // 'und'
    w.end(mdhd);
    size_t hdlr = w.full("hdlr", 0, 0);
    w.u32(0); w.str(t.video ? "vide" : "soun"); w.zeros(12);
    w.str(t.name ? t.name : t.video ? "VideoHandler" : "SoundHandler"); w.u8(0);
    w.end(hdlr);

    size_t minf = w.box("minf");
    if (t.video) { size_t v = w.full("vmhd", 0, 1); w.zeros(8); w.end(v); }
    else { size_t sm = w.full("smhd", 0, 0); w.u32(0); w.end(sm); }
    size_t dinf = w.box("dinf");
    size_t dref = w.full("dref", 0, 0);
    w.u32(1);
    size_t url = w.full("url ", 0, 1); w.end(url);
    w.end(dref);
    w.end(dinf);

    size_t stbl = w.box("stbl");
    size_t stsd = w.full("stsd", 0, 0);
    w.u32(1);
    if (t.video) {
        size_t avc1 = w.box("avc1");
        w.zeros(6); w.u16(1);                     // reserved, data_reference_index
        w.zeros(16);                              // pre_defined / reserved
        w.u16(vi.width); w.u16(vi.height);
        w.u32(0x00480000); w.u32(0x00480000);     // 72 dpi
        w.u32(0); w.u16(1);                       // reserved, frame_count
        w.zeros(32);                              // compressorname
        w.u16(0x0018); w.u16(0xFFFF);             // depth, pre_defined
        size_t avcC = w.box("avcC");
        w.u8(1); w.u8(sps[1]); w.u8(sps[2]); w.u8(sps[3]);
        w.u8(0xFF);                               // 4-byte NAL lengths
        w.u8(0xE1); w.u16((uint32_t)sps.size()); w.bytes(sps.data(), sps.size());
        w.u8(1);    w.u16((uint32_t)pps.size()); w.bytes(pps.data(), pps.size());
        w.end(avcC);
        w.end(avc1);
    } else {
        size_t mp4a = w.box("mp4a");
        w.zeros(6); w.u16(1);
        w.zeros(8);
        w.u16(2); w.u16(16);                      // channels, sample size
        w.u16(0); w.u16(0);
        w.u32(48000u << 16);
        size_t esds = w.full("esds", 0, 0);
        const uint32_t br = (uint32_t)audioKbps * 1000;
        w.u8(0x03); w.u8(25); w.u16(0); w.u8(0);  // ES_Descriptor
        w.u8(0x04); w.u8(17);                     // DecoderConfigDescriptor
        w.u8(0x40); w.u8(0x15); w.u24(0); w.u32(br); w.u32(br);
        w.u8(0x05); w.u8(2); w.u8(0x11); w.u8(0x90);  // AudioSpecificConfig: AAC-LC, 48 kHz, stereo
        w.u8(0x06); w.u8(1); w.u8(0x02);          // SLConfig
        w.end(esds);
        w.end(mp4a);
    }
    w.end(stsd);

    WriteStts(w, t.durations);
    if (t.video) {
        size_t stss = w.full("stss", 0, 0);
        w.u32((uint32_t)t.syncs.size());
        for (uint32_t n : t.syncs) w.u32(n);
        w.end(stss);
    }
    size_t stsc = w.full("stsc", 0, 0);
    w.u32(1); w.u32(1); w.u32(1); w.u32(1);     // one sample per chunk
    w.end(stsc);
    size_t stsz = w.full("stsz", 0, 0);
    w.u32(0); w.u32((uint32_t)t.sizes.size());
    for (uint32_t x : t.sizes) w.u32(x);
    w.end(stsz);
    const bool big = !t.offsets.empty() && t.offsets.back() > 0xFFFFFFFFull;
    size_t stco = w.full(big ? "co64" : "stco", 0, 0);
    w.u32((uint32_t)t.offsets.size());
    for (uint64_t x : t.offsets) { if (big) { w.u32((uint32_t)(x >> 32)); } w.u32((uint32_t)x); }
    w.end(stco);
    w.end(stbl);
    w.end(minf);
    w.end(mdia);
    w.end(trak);
}

// Durations (video from timestamps, audio 1024 per AAC frame), edit lists, ids and names, then moov.
std::vector<uint8_t> BuildMoov(Track& vt, const std::vector<int64_t>& vpts, int64_t vbase, Track (&at)[kAudioTracks],
                               const int64_t (&firstAudio)[kAudioTracks], const VideoInfo& vi, const std::vector<uint8_t>& sps,
                               const std::vector<uint8_t>& pps, int audioKbps, uint64_t& movieMs) {
    const int64_t frameHns = kHnsPerSec / std::max(1, vi.fps);
    for (size_t n = 0; n < vpts.size(); n++) {
        int64_t d = n + 1 < vpts.size() ? ToTs(vpts[n + 1] - vbase, 90000) - ToTs(vpts[n] - vbase, 90000) : ToTs(frameHns, 90000);
        if (d < 1) d = 1;
        vt.durations.push_back((uint32_t)d);
        vt.mediaDuration += d;
    }
    movieMs = vt.mediaDuration * 1000 / 90000;
    static const char* const kNames[kAudioTracks] = { "Game + Mic", "Game", "Mic" };
    const bool multi = !at[1].sizes.empty() || !at[2].sizes.empty();
    uint32_t nextId = 2;
    for (int i = 0; i < kAudioTracks; i++) {
        Track& a = at[i];
        if (a.sizes.empty()) continue;
        a.id = nextId++;
        a.timescale = 48000;
        a.enabled = i == 0;
        a.name = multi ? kNames[i] : nullptr;
        for (size_t n = 0; n < a.sizes.size(); n++) { a.durations.push_back(1024); a.mediaDuration += 1024; }
        a.emptyEditMs = (uint64_t)((firstAudio[i] - vbase) / 10000);
        movieMs = std::max(movieMs, a.mediaDuration * 1000 / 48000 + a.emptyEditMs);
    }
    W m;
    size_t moov = m.box("moov");
    size_t mvhd = m.full("mvhd", 0, 0);
    m.u32(0); m.u32(0); m.u32(1000); m.u32((uint32_t)movieMs);
    m.u32(0x00010000); m.u16(0x0100); m.zeros(10);
    m.matrix();
    m.zeros(24);
    m.u32(nextId);   // next_track_ID
    m.end(mvhd);
    WriteTrak(m, vt, vi, sps, pps, audioKbps);
    for (auto& a : at) if (!a.sizes.empty()) WriteTrak(m, a, vi, sps, pps, audioKbps);
    m.end(moov);
    return std::move(m.b);
}

}  // namespace

bool WriteMp4(const std::wstring& path, const ReplayBuffer::Snapshot& s, const VideoInfo& vi,
              int audioKbps, std::string& err, double* seconds, int lastSeconds) {
    size_t k = 0;
    while (k < s.video.size() && !s.video[k]->key) k++;
    if (k >= s.video.size()) { err = "buffer has no keyframe yet"; return false; }
    if (s.sps.size() < 4 || s.pps.empty()) { err = "missing SPS/PPS"; return false; }
    if (lastSeconds > 0) {   // short clip: start at the newest keyframe at or before (end - lastSeconds)
        const int64_t cutoff = s.video.back()->pts - (int64_t)lastSeconds * kHnsPerSec;
        for (size_t i = k; i < s.video.size() && s.video[i]->pts <= cutoff; i++)
            if (s.video[i]->key) k = i;
    }

    std::vector<const Packet*> vid, aud;
    for (size_t i = k; i < s.video.size(); i++) vid.push_back(s.video[i].get());
    const int64_t vbase = vid[0]->pts;
    for (auto& a : s.audio) if (a->pts >= vbase && a->track < kAudioTracks) aud.push_back(a.get());

    Track vt, at[kAudioTracks];
    vt.video = true; vt.id = 1; vt.timescale = 90000;
    std::vector<int64_t> vpts;
    int64_t firstAudio[kAudioTracks] = { -1, -1, -1 };

    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") || !f) { err = "cannot create " + Narrow(path); return false; }

    W h;
    size_t ftyp = h.box("ftyp");
    h.str("isom"); h.u32(0x200); h.str("isom"); h.str("iso2"); h.str("avc1"); h.str("mp41");
    h.end(ftyp);
    const uint64_t mdatPos = h.b.size();
    h.u32(0); h.str("mdat");
    fwrite(h.b.data(), 1, h.b.size(), f);
    uint64_t pos = h.b.size();

    size_t i = 0, j = 0;
    while (i < vid.size() || j < aud.size()) {
        bool takeV = j >= aud.size() || (i < vid.size() && vid[i]->pts <= aud[j]->pts);
        const Packet* p = takeV ? vid[i++] : aud[j++];
        Track& t = takeV ? vt : at[p->track];
        if (pos + p->data.size() > 0xFFFFFFFFull) { fclose(f); err = "replay too large for 32-bit MP4"; return false; }
        t.offsets.push_back(pos);
        t.sizes.push_back((uint32_t)p->data.size());
        if (takeV) {
            if (p->key) t.syncs.push_back((uint32_t)t.sizes.size());
            vpts.push_back(p->pts);
        } else if (firstAudio[p->track] < 0) {
            firstAudio[p->track] = p->pts;
        }
        fwrite(p->data.data(), 1, p->data.size(), f);
        pos += p->data.size();
    }
    // patch mdat size
    uint32_t mdatSize = (uint32_t)(pos - mdatPos);
    uint8_t sz[4] = { (uint8_t)(mdatSize >> 24), (uint8_t)(mdatSize >> 16), (uint8_t)(mdatSize >> 8), (uint8_t)mdatSize };
    _fseeki64(f, (int64_t)mdatPos, SEEK_SET);
    fwrite(sz, 1, 4, f);
    _fseeki64(f, 0, SEEK_END);

    uint64_t movieMs = 0;
    const std::vector<uint8_t> moov = BuildMoov(vt, vpts, vbase, at, firstAudio, vi, s.sps, s.pps, audioKbps, movieMs);
    fwrite(moov.data(), 1, moov.size(), f);
    bool ok = ferror(f) == 0;
    fclose(f);
    if (!ok) { err = "write error (disk full?)"; return false; }
    if (seconds) *seconds = movieMs / 1000.0;
    return true;
}
// ---------------------------------------------------------------- Normal Recording (streaming to disk)
// The same encoded packets the replay buffer receives are handed over by pointer (no copy, no second
// encode) to one below-normal, E-core writer thread that sleeps on a condition variable between packets.
// Samples go straight into the file's mdat; only their sizes/offsets/timestamps stay in RAM (about 20
// bytes a frame), and moov is written when the recording stops.
namespace {

class Recorder : public PacketTap {
public:
    std::wstring path;
    VideoInfo vi;
    int audioKbps = 160;
    void (*onFinished)() = nullptr;
    std::vector<uint8_t> sps, pps;
    std::atomic<double> seconds{ 0 };
    std::atomic<bool> finished{ false }, stopping{ false };
    std::thread th;
    RecordingResult result;

    void OnPacket(const PacketPtr& p, bool video) override {
        std::lock_guard<std::mutex> l(m_);
        if (!accepting_) return;
        q_.push_back({ p, video });
        cv_.notify_one();
    }
    void OnParamSets(const std::vector<uint8_t>& s, const std::vector<uint8_t>& p) override {
        std::lock_guard<std::mutex> l(m_);
        if (sps.empty()) { sps = s; pps = p; return; }
        if (s == sps && p == pps) return;   // pipeline restarted with the same stream: keep going
        if (accepting_) Log("Recording: video stream changed (new GPU/encoder/size); finishing this file");
        accepting_ = false;                 // the old SPS can't describe new frames: close the file
        stop_ = true;
        stopping = true;
        cv_.notify_one();
    }
    void Stop() {
        std::lock_guard<std::mutex> l(m_);
        accepting_ = false;
        stop_ = true;
        stopping = true;
        cv_.notify_one();
    }
    void Run();

private:
    struct Item { PacketPtr p; bool video; };
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<Item> q_;
    bool accepting_ = true, stop_ = false;
};

void Recorder::Run() {
    MakeBackgroundThread(L"RB record writer");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    FILE* f = nullptr;
    std::string& err = result.err;
    Track vt, at[kAudioTracks];
    vt.video = true; vt.id = 1; vt.timescale = 90000;
    std::vector<int64_t> vpts;
    int64_t vbase = 0, firstAudio[kAudioTracks] = { -1, -1, -1 };
    uint64_t pos = 0, mdatPos = 0;
    bool started = false, failed = false;
    if (_wfopen_s(&f, path.c_str(), L"wb") || !f) {
        err = "cannot create " + Narrow(path);
        failed = true;
    } else {
        setvbuf(f, nullptr, _IOFBF, 1 << 20);   // 1 MB writes: few, large, sequential
        W h;
        size_t ftyp = h.box("ftyp");
        h.str("isom"); h.u32(0x200); h.str("isom"); h.str("iso2"); h.str("avc1"); h.str("mp41");
        h.end(ftyp);
        mdatPos = h.b.size();
        h.u32(1); h.str("mdat"); h.u32(0); h.u32(0);   // 64-bit size, patched at the end
        fwrite(h.b.data(), 1, h.b.size(), f);
        pos = h.b.size();
    }
    std::deque<Item> batch;
    for (;;) {
        bool stopping;
        {
            std::unique_lock<std::mutex> l(m_);
            cv_.wait(l, [&] { return !q_.empty() || stop_; });   // no packets: no CPU
            batch.swap(q_);
            stopping = stop_;
            if (failed) { accepting_ = false; q_.clear(); }
        }
        for (auto& it : batch) {
            if (failed) break;
            const Packet& p = *it.p;
            if (it.video) {
                if (!started) {
                    if (!p.key) continue;           // a file starts on a keyframe
                    started = true;
                    vbase = p.pts;
                }
                if (p.pts < vbase) continue;
                vt.offsets.push_back(pos);
                vt.sizes.push_back((uint32_t)p.data.size());
                if (p.key) vt.syncs.push_back((uint32_t)vt.sizes.size());
                vpts.push_back(p.pts);
                seconds = (p.pts - vbase) / (double)kHnsPerSec;
            } else {
                if (!started || p.pts < vbase || p.track >= kAudioTracks) continue;
                if (firstAudio[p.track] < 0) firstAudio[p.track] = p.pts;
                at[p.track].offsets.push_back(pos);
                at[p.track].sizes.push_back((uint32_t)p.data.size());
            }
            if (fwrite(p.data.data(), 1, p.data.size(), f) != p.data.size()) { err = "write error (disk full?)"; failed = true; break; }
            pos += p.data.size();
        }
        batch.clear();
        if (stopping || failed) break;   // a failed file stops at once (the UI shows the error)
    }
    { std::lock_guard<std::mutex> l(m_); accepting_ = false; q_.clear(); }
    if (f && !failed && vt.sizes.empty()) err = "nothing was recorded (capture was paused or waiting for a game)";
    if (f && !failed && !vt.sizes.empty() && (sps.size() < 4 || pps.empty())) err = "missing SPS/PPS";
    if (f && err.empty()) {
        fflush(f);
        const uint64_t mdatSize = pos - mdatPos;
        uint8_t sz[8];
        for (int i = 0; i < 8; i++) sz[i] = (uint8_t)(mdatSize >> (56 - 8 * i));
        _fseeki64(f, (int64_t)mdatPos + 8, SEEK_SET);
        fwrite(sz, 1, 8, f);
        _fseeki64(f, 0, SEEK_END);
        uint64_t movieMs = 0;
        const std::vector<uint8_t> moov = BuildMoov(vt, vpts, vbase, at, firstAudio, vi, sps, pps, audioKbps, movieMs);
        fwrite(moov.data(), 1, moov.size(), f);
        if (ferror(f)) err = "write error (disk full?)";
        result.seconds = movieMs / 1000.0;
        result.bytes = pos + moov.size();
    }
    if (f) fclose(f);
    result.path = path;
    result.ok = err.empty();
    if (!result.ok && vt.sizes.empty()) DeleteFileW(path.c_str());   // don't leave an empty, unplayable file
    finished = true;
    if (onFinished) onFinished();
}

std::mutex g_recMx;
std::shared_ptr<Recorder> g_rec;

}  // namespace

bool StartRecording(ReplayBuffer& rb, const std::wstring& path, const VideoInfo& vi, int audioKbps, void (*onFinished)(), std::string& err) {
    std::lock_guard<std::mutex> l(g_recMx);
    if (g_rec) { err = "already recording"; return false; }
    auto r = std::make_shared<Recorder>();
    r->path = path;
    r->vi = vi;
    r->audioKbps = audioKbps;
    r->onFinished = onFinished;
    rb.ParamSets(r->sps, r->pps);
    g_rec = r;
    r->th = std::thread([r] { r->Run(); });
    rb.SetTap(r, true);   // the current GOP from the buffer, then every new encoded packet as it arrives
    return true;
}

void StopRecording(ReplayBuffer& rb) {
    std::shared_ptr<Recorder> r;
    { std::lock_guard<std::mutex> l(g_recMx); r = g_rec; }
    if (!r) return;
    rb.SetTap(nullptr);
    r->Stop();
}

bool RecordingActive() { std::lock_guard<std::mutex> l(g_recMx); return g_rec && !g_rec->stopping && !g_rec->finished; }
double RecordingSeconds() { std::lock_guard<std::mutex> l(g_recMx); return g_rec ? g_rec->seconds.load() : 0.0; }
std::wstring RecordingPath() { std::lock_guard<std::mutex> l(g_recMx); return g_rec ? g_rec->path : std::wstring(); }

bool FinishRecording(ReplayBuffer& rb, RecordingResult& out) {
    std::shared_ptr<Recorder> r;
    { std::lock_guard<std::mutex> l(g_recMx); r = g_rec; }
    if (!r) return false;
    rb.SetTap(nullptr);
    r->Stop();
    if (r->th.joinable()) r->th.join();
    out = r->result;
    std::lock_guard<std::mutex> l(g_recMx);
    if (g_rec == r) g_rec.reset();
    return true;
}

// ---------------------------------------------------------------- multi-track fix-up after a stream copy
// Media Foundation's MP4 sink marks every track enabled with no alternate group, so some players would
// play the mix, the game and the mic on top of each other. Patch the existing moov in place (same sizes):
// all sound tracks share alternate group 1 and only the first one (the mix) stays enabled.
namespace {
uint32_t Be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
// Child boxes of [p, end): calls fn(type, start, size) for each.
template <class F> void Boxes(std::vector<uint8_t>& b, size_t p, size_t end, F fn) {
    while (p + 8 <= end) {
        uint64_t sz = Be32(&b[p]);
        size_t hdr = 8;
        if (sz == 1 && p + 16 <= end) { sz = (uint64_t)Be32(&b[p + 8]) << 32 | Be32(&b[p + 12]); hdr = 16; }
        else if (sz == 0) sz = end - p;
        if (sz < hdr || p + sz > end) return;
        fn(std::string((const char*)&b[p + 4], 4), p, (size_t)sz, hdr);
        p += (size_t)sz;
    }
}
}  // namespace

void MarkExtraAudioTracks(const std::wstring& path) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"r+b") || !f) return;
    _fseeki64(f, 0, SEEK_END);
    const int64_t fileSize = _ftelli64(f);
    int64_t pos = 0, moovPos = -1;
    uint64_t moovSize = 0;
    while (pos + 8 <= fileSize) {   // top level: find moov
        uint8_t h[16];
        _fseeki64(f, pos, SEEK_SET);
        if (fread(h, 1, 16, f) < 8) break;
        uint64_t sz = Be32(h);
        if (sz == 1) sz = (uint64_t)Be32(h + 8) << 32 | Be32(h + 12);
        else if (sz == 0) sz = (uint64_t)(fileSize - pos);
        if (sz < 8) break;
        if (!memcmp(h + 4, "moov", 4)) { moovPos = pos; moovSize = sz; break; }
        pos += (int64_t)sz;
    }
    if (moovPos < 0 || moovSize > (64u << 20)) { fclose(f); return; }
    std::vector<uint8_t> b((size_t)moovSize);
    _fseeki64(f, moovPos, SEEK_SET);
    if (fread(b.data(), 1, b.size(), f) != b.size()) { fclose(f); return; }
    int sound = 0;
    bool changed = false;
    Boxes(b, 8, b.size(), [&](const std::string& type, size_t tp, size_t tsz, size_t th) {
        if (type != "trak") return;
        size_t tkhd = 0;
        bool isSound = false;
        Boxes(b, tp + th, tp + tsz, [&](const std::string& c, size_t cp, size_t csz, size_t ch) {
            if (c == "tkhd") tkhd = cp;
            if (c == "mdia")
                Boxes(b, cp + ch, cp + csz, [&](const std::string& m, size_t mp, size_t msz, size_t) {
                    if (m == "hdlr" && msz >= 20 && !memcmp(&b[mp + 16], "soun", 4)) isSound = true;
                });
        });
        if (!isSound || !tkhd) return;
        const bool v1 = b[tkhd + 8] == 1;
        const size_t alt = tkhd + (v1 ? 54 : 42);   // header 8 + version/flags 4 + times/ids + reserved 8 + layer 2
        if (alt + 2 > b.size()) return;
        b[tkhd + 11] = sound == 0 ? 3 : 2;           // flags: (enabled |) in movie
        b[alt] = 0; b[alt + 1] = 1;                  // alternate_group 1
        sound++;
        changed = true;
    });
    if (changed && sound > 1) { _fseeki64(f, moovPos, SEEK_SET); fwrite(b.data(), 1, b.size(), f); }
    fclose(f);
}
// Clip editing with Media Foundation:
//  * TrimLossless: stream copy. The source reader hands out the file's existing compressed H.264/AAC
//    samples and the sink writer re-wraps them into a new MP4; nothing is decoded or encoded, so it
//    takes milliseconds. A cut has to begin on a keyframe (one every 3 s in our clips). Every audio track is
//    kept (mix, game, mic with separate_audio_tracks).
//  * TranscodeToFit: GPU decode (DXVA) -> GPU scale -> hardware H.264 encoder (Quick Sync), with a
//    bitrate computed so the file lands under a byte budget (Discord's 20 MB). Audio: the first track (the mix) is copied as-is.
#include "replay.h"
#include <d3d11_4.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <algorithm>
#include <cstdio>

namespace {

#define HR(x) do { HRESULT _hr = (x); if (FAILED(_hr)) { char _b[200]; snprintf(_b, sizeof _b, "%s failed (0x%08X)", #x, (unsigned)_hr); err = _b; return false; } } while (0)

uint64_t FileBytes(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa)) return 0;
    return ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
}

bool Seek(IMFSourceReader* r, int64_t t, std::string& err) {
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_I8;
    pv.hVal.QuadPart = t;
    HR(r->SetCurrentPosition(GUID_NULL, pv));
    return true;
}

struct WriterStream { DWORD reader, writer; bool video; bool done; };

}  // namespace

bool TrimLossless(const std::wstring& in, const std::wstring& out, int64_t start, int64_t end,
                  int64_t* actualStart, std::atomic<bool>* cancel, std::string& err) {
    ComPtr<IMFSourceReader> r;
    HR(MFCreateSourceReaderFromURL(in.c_str(), nullptr, &r));
    ComPtr<IMFAttributes> wa;
    MFCreateAttributes(&wa, 3);
    wa->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    wa->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, TRUE);   // guarantees no transcoding happens
    wa->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
    ComPtr<IMFSinkWriter> w;
    HR(MFCreateSinkWriterFromURL(out.c_str(), nullptr, wa.Get(), &w));

    std::vector<WriterStream> streams;
    bool haveVideo = false;
    for (DWORD i = 0;; i++) {
        BOOL sel = FALSE;
        if (FAILED(r->GetStreamSelection(i, &sel))) break;
        ComPtr<IMFMediaType> t;
        GUID major{};
        if (FAILED(r->GetNativeMediaType(i, 0, &t)) || FAILED(t->GetMajorType(&major)) ||
            (major != MFMediaType_Video && major != MFMediaType_Audio)) { r->SetStreamSelection(i, FALSE); continue; }
        r->SetStreamSelection(i, TRUE);
        HR(r->SetCurrentMediaType(i, nullptr, t.Get()));   // native type = compressed samples
        DWORD wi = 0;
        HR(w->AddStream(t.Get(), &wi));
        HR(w->SetInputMediaType(wi, t.Get(), nullptr));    // same in/out type = passthrough
        streams.push_back({ i, wi, major == MFMediaType_Video, false });
        haveVideo |= major == MFMediaType_Video;
    }
    if (streams.empty()) { err = "no audio or video streams"; return false; }
    if (!Seek(r.Get(), start, err)) return false;         // video lands on the keyframe at or before `start`
    if (haveVideo) {
        // ...but audio only seeks to just before `start`, so with several audio tracks the audio between the
        // keyframe and `start` went missing. Find that keyframe's time, then seek exactly there.
        for (int n = 0; n < 2000; n++) {
            DWORD idx = 0, flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> s;
            if (FAILED(r->ReadSample((DWORD)MF_SOURCE_READER_ANY_STREAM, 0, &idx, &flags, &ts, &s)) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
            bool isVideo = false;
            for (auto& x : streams) if (x.reader == idx) isVideo = x.video;
            if (s && isVideo && MFGetAttributeUINT32(s.Get(), MFSampleExtension_CleanPoint, FALSE)) {
                if (!Seek(r.Get(), ts, err)) return false;
                break;
            }
        }
    }
    HR(w->BeginWriting());

    int64_t base = haveVideo ? -1 : start;
    std::vector<std::pair<WriterStream*, ComPtr<IMFSample>>> early;  // audio read before the first keyframe
    size_t done = 0;
    bool ok = true;
    while (done < streams.size()) {
        if (cancel && *cancel) { err = "cancelled"; ok = false; break; }
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        HRESULT hr = r->ReadSample((DWORD)MF_SOURCE_READER_ANY_STREAM, 0, &idx, &flags, &ts, &s);
        if (FAILED(hr)) { char b[64]; snprintf(b, sizeof b, "ReadSample failed (0x%08X)", (unsigned)hr); err = b; ok = false; break; }
        WriterStream* st = nullptr;
        for (auto& x : streams) if (x.reader == idx) st = &x;
        if (!st) continue;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { if (!st->done) { st->done = true; done++; } continue; }
        if (!s || st->done) continue;
        if (ts >= end) { st->done = true; done++; r->SetStreamSelection(idx, FALSE); continue; }
        if (base < 0) {
            if (!st->video) { early.push_back({ st, s }); continue; }
            if (!MFGetAttributeUINT32(s.Get(), MFSampleExtension_CleanPoint, FALSE)) continue;  // wait for a keyframe
            base = ts;
            for (auto& [es, smp] : early) {
                LONGLONG et = 0;
                smp->GetSampleTime(&et);
                if (et < base) continue;
                smp->SetSampleTime(et - base);
                w->WriteSample(es->writer, smp.Get());
            }
            early.clear();
        }
        if (ts < base) continue;
        s->SetSampleTime(ts - base);
        hr = w->WriteSample(st->writer, s.Get());
        if (FAILED(hr)) { char b[64]; snprintf(b, sizeof b, "WriteSample failed (0x%08X)", (unsigned)hr); err = b; ok = false; break; }
    }
    HRESULT fr = w->Finalize();
    w.Reset();
    r.Reset();
    if (ok && FAILED(fr)) { char b[64]; snprintf(b, sizeof b, "Finalize failed (0x%08X)", (unsigned)fr); err = b; ok = false; }
    if (ok && base < 0) { err = "no keyframe in the selected range"; ok = false; }
    if (!ok) { DeleteFileW(out.c_str()); return false; }
    if (actualStart) *actualStart = base;
    MarkExtraAudioTracks(out);   // multi-track clips: players keep playing just the mix
    return true;
}

namespace {

bool TranscodeOnce(const std::wstring& in, const std::wstring& out, int64_t start, int64_t end, uint64_t targetBytes,
                   bool useGpu, double budgetScale, const std::function<void(float)>& progress,
                   std::atomic<bool>* cancel, std::string& err, std::string& summary) {
    // ---- devices
    ComPtr<ID3D11Device> dev;
    ComPtr<IMFDXGIDeviceManager> mgr;
    UINT token = 0;
    if (useGpu) {
        D3D_FEATURE_LEVEL fl[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        HR(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                             fl, 2, D3D11_SDK_VERSION, &dev, nullptr, nullptr));
        ComPtr<ID3D11Multithread> mt;
        if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);
        HR(MFCreateDXGIDeviceManager(&token, &mgr));
        HR(mgr->ResetDevice(dev.Get(), token));
    }
    // ---- reader: hardware decode, GPU scaling to the chosen size
    ComPtr<IMFAttributes> ra;
    MFCreateAttributes(&ra, 3);
    ra->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    ra->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
    if (mgr) ra->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, mgr.Get());
    ComPtr<IMFSourceReader> r;
    HR(MFCreateSourceReaderFromURL(in.c_str(), ra.Get(), &r));
    const DWORD VS = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, AS = (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM;
    ComPtr<IMFMediaType> vNative, aNative;
    HR(r->GetNativeMediaType(VS, 0, &vNative));
    bool haveAudio = SUCCEEDED(r->GetNativeMediaType(AS, 0, &aNative));
    UINT32 sw = 0, sh = 0, fn = 60, fd = 1;
    MFGetAttributeSize(vNative.Get(), MF_MT_FRAME_SIZE, &sw, &sh);
    MFGetAttributeRatio(vNative.Get(), MF_MT_FRAME_RATE, &fn, &fd);
    const double srcFps = fd ? (double)fn / fd : 60.0;
    const double secs = (end - start) / (double)kHnsPerSec;
    if (secs <= 0.2 || !sw || !sh) { err = "selection too short"; return false; }

    // ---- budget: total bytes -> video bitrate (audio is copied, mp4 overhead ~2.5 %)
    UINT32 aBytesPerSec = 0;
    if (haveAudio) aBytesPerSec = MFGetAttributeUINT32(aNative.Get(), MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 20000);
    const double totalBits = targetBytes * 8.0 * 0.975 * budgetScale;
    const double videoKbps = (totalBits - aBytesPerSec * 8.0 * secs) / secs / 1000.0;
    if (videoKbps < 150) {
        char b[160];
        snprintf(b, sizeof b, "%.0f s is too long to fit %.1f MB at watchable quality; trim it shorter (under ~%.0f s)",
                 secs, targetBytes / 1e6, totalBits / ((aBytesPerSec * 8.0) + 300000.0));
        err = b;
        return false;
    }
    // Lower resolution / frame rate as the budget gets tighter (Discord plays these inline).
    UINT32 oh = sh;
    if (videoKbps < 2200) oh = std::min<UINT32>(oh, 720);
    if (videoKbps < 1100) oh = std::min<UINT32>(oh, 540);
    if (videoKbps < 650) oh = std::min<UINT32>(oh, 432);
    if (videoKbps < 400) oh = std::min<UINT32>(oh, 360);
    oh &= ~1u;
    UINT32 ow = ((UINT32)((double)sw * oh / sh + 1)) & ~1u;
    const int outFps = (srcFps > 31 && videoKbps < 3500) ? (int)std::lround(srcFps / 2) : (int)std::lround(srcFps);
    const UINT32 bitrate = (UINT32)(videoKbps * 1000);

    ComPtr<IMFMediaType> vOut;
    MFCreateMediaType(&vOut);
    vOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    vOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(vOut.Get(), MF_MT_FRAME_SIZE, ow, oh);
    MFSetAttributeRatio(vOut.Get(), MF_MT_FRAME_RATE, fn, fd);
    MFSetAttributeRatio(vOut.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    vOut->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    HR(r->SetCurrentMediaType(VS, nullptr, vOut.Get()));
    if (haveAudio) HR(r->SetCurrentMediaType(AS, nullptr, aNative.Get()));   // copy AAC
    r->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    r->SetStreamSelection(VS, TRUE);
    if (haveAudio) r->SetStreamSelection(AS, TRUE);

    // ---- writer: hardware H.264 encoder fed GPU surfaces
    ComPtr<IMFAttributes> wa;
    MFCreateAttributes(&wa, 4);
    wa->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    wa->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    wa->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
    if (mgr) wa->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, mgr.Get());
    ComPtr<IMFSinkWriter> w;
    HR(MFCreateSinkWriterFromURL(out.c_str(), nullptr, wa.Get(), &w));
    ComPtr<IMFMediaType> enc;
    MFCreateMediaType(&enc);
    enc->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    enc->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    enc->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
    MFSetAttributeSize(enc.Get(), MF_MT_FRAME_SIZE, ow, oh);
    MFSetAttributeRatio(enc.Get(), MF_MT_FRAME_RATE, outFps, 1);
    MFSetAttributeRatio(enc.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    enc->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    enc->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    DWORD vi = 0, ai = 0;
    HR(w->AddStream(enc.Get(), &vi));
    ComPtr<IMFMediaType> encIn;
    MFCreateMediaType(&encIn);
    encIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    encIn->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(encIn.Get(), MF_MT_FRAME_SIZE, ow, oh);
    MFSetAttributeRatio(encIn.Get(), MF_MT_FRAME_RATE, outFps, 1);
    MFSetAttributeRatio(encIn.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    encIn->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    HR(w->SetInputMediaType(vi, encIn.Get(), nullptr));
    if (haveAudio) {
        HR(w->AddStream(aNative.Get(), &ai));
        HR(w->SetInputMediaType(ai, aNative.Get(), nullptr));
    }
    {   // rate control: CBR at the computed rate keeps the size predictable
        ComPtr<ICodecAPI> codec;
        if (SUCCEEDED(w->GetServiceForStream(vi, GUID_NULL, IID_PPV_ARGS(&codec)))) {
            VARIANT v{}; v.vt = VT_UI4;
            v.ulVal = eAVEncCommonRateControlMode_CBR; codec->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
            v.ulVal = bitrate;                         codec->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
            v.ulVal = (ULONG)outFps * 2;               codec->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
        }
    }
    if (!Seek(r.Get(), start, err)) return false;
    HR(w->BeginWriting());

    // Reader stream indices of the selected video/audio streams (ReadSample(ANY) reports these).
    DWORD vIdx = (DWORD)-1, aIdx = (DWORD)-1;
    for (DWORD i = 0;; i++) {
        BOOL sel = FALSE;
        if (FAILED(r->GetStreamSelection(i, &sel))) break;
        if (!sel) continue;
        ComPtr<IMFMediaType> t;
        GUID major{};
        if (FAILED(r->GetCurrentMediaType(i, &t)) || FAILED(t->GetMajorType(&major))) continue;
        if (major == MFMediaType_Video && vIdx == (DWORD)-1) vIdx = i;
        if (major == MFMediaType_Audio && aIdx == (DWORD)-1) aIdx = i;
    }

    const int64_t frameDur = kHnsPerSec / outFps;
    int64_t lastFrame = -1;
    bool vDone = false, aDone = !haveAudio, ok = true;
    float lastProg = -1;
    while (!(vDone && aDone)) {
        if (cancel && *cancel) { err = "cancelled"; ok = false; break; }
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        HRESULT hr = r->ReadSample((DWORD)MF_SOURCE_READER_ANY_STREAM, 0, &idx, &flags, &ts, &s);
        if (FAILED(hr)) { char b[64]; snprintf(b, sizeof b, "ReadSample failed (0x%08X)", (unsigned)hr); err = b; ok = false; break; }
        const bool isV = idx == vIdx;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { (isV ? vDone : aDone) = true; continue; }
        if (!s) continue;
        if (ts >= end) { (isV ? vDone : aDone) = true; r->SetStreamSelection(idx, FALSE); continue; }
        if (ts < start) continue;   // decoded from the keyframe before `start`: exact cut, since we re-encode
        if (isV) {
            const int64_t f = (ts - start) * outFps / kHnsPerSec;   // frame-rate reduction: one frame per output slot
            if (f == lastFrame) continue;
            lastFrame = f;
            s->SetSampleTime(f * frameDur);
            s->SetSampleDuration(frameDur);
            hr = w->WriteSample(vi, s.Get());
            const float p = (float)((ts - start) / (double)(end - start));
            if (progress && p - lastProg >= 0.01f) { progress(p); lastProg = p; }
        } else if (idx == aIdx) {
            s->SetSampleTime(ts - start);
            hr = w->WriteSample(ai, s.Get());
        }
        if (FAILED(hr)) { char b[64]; snprintf(b, sizeof b, "WriteSample failed (0x%08X)", (unsigned)hr); err = b; ok = false; break; }
    }
    HRESULT fr = w->Finalize();
    w.Reset();
    r.Reset();
    if (ok && FAILED(fr)) { char b[64]; snprintf(b, sizeof b, "Finalize failed (0x%08X)", (unsigned)fr); err = b; ok = false; }
    if (!ok) { DeleteFileW(out.c_str()); return false; }
    char b[160];
    snprintf(b, sizeof b, "%ux%u @ %d fps, %.0f kbps video%s", ow, oh, outFps, videoKbps, useGpu ? ", GPU encoder" : ", CPU encoder");
    summary = b;
    return true;
}

}  // namespace

bool TranscodeToFit(const std::wstring& in, const std::wstring& out, int64_t start, int64_t end, uint64_t targetBytes,
                    std::function<void(float)> progress, std::atomic<bool>* cancel, std::string& err, std::string& summary) {
    double scale = 1.0;
    for (int attempt = 0; attempt < 3; attempt++) {
        std::string e;
        bool ok = TranscodeOnce(in, out, start, end, targetBytes, true, scale, progress, cancel, e, summary);
        if (!ok && !(cancel && *cancel) && e.find("too long") == std::string::npos) {
            Log("Discord transcode: GPU path failed (%s), retrying with system-memory frames", e.c_str());
            ok = TranscodeOnce(in, out, start, end, targetBytes, false, scale, progress, cancel, e, summary);
        }
        if (!ok) { err = e; return false; }
        const uint64_t got = FileBytes(out);
        if (got <= targetBytes) return true;
        Log("Discord transcode: %.2f MB is over the %.2f MB budget, retrying smaller", got / 1e6, targetBytes / 1e6);
        scale *= 0.92 * (double)targetBytes / got;   // encoder overshot: shrink the budget and go again
    }
    err = "could not get the clip under the size limit";
    DeleteFileW(out.c_str());
    return false;
}

// WVC: H.264 (Annex-B) -> BGRA with the Media Foundation H.264 decoder MFT (software, low latency).
#include "common.h"

namespace {
// GUIDs written out here so no extra import library is needed
const GUID kCatVideoDecoder = {0xd6c02d4b, 0x6833, 0x45b4, {0x97, 0x1a, 0x05, 0xa4, 0xb0, 0x4b, 0xab, 0x91}};
const GUID kLowLatency = {0x9c27891a, 0xed7a, 0x40e1, {0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee}};
const GUID kMsH264Clsid = {0x62CE7E72, 0x4C71, 0x4d20, {0xB1, 0x5D, 0x45, 0x28, 0x31, 0xA8, 0x7D, 0x9D}};
const GUID kSubH264 = {0x34363248, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
const GUID kSubNV12 = {0x3231564E, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

inline uint8_t Clip(int v) { return static_cast<uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v); }

// NV12 (BT.601, limited range) -> BGRA
[[maybe_unused]] void Nv12ToBgra(const uint8_t* y, int yPitch, const uint8_t* uv, int uvPitch, int w, int h, uint8_t* out) {
    for (int r = 0; r < h; ++r) {
        const uint8_t* yr = y + static_cast<ptrdiff_t>(r) * yPitch;
        const uint8_t* cr = uv + static_cast<ptrdiff_t>(r / 2) * uvPitch;
        uint8_t* o = out + static_cast<size_t>(r) * w * 4;
        for (int c = 0; c < w; c += 2) {
            const int u = cr[c] - 128, v = cr[c + 1] - 128;
            const int ruv = 409 * v + 128, guv = -100 * u - 208 * v + 128, buv = 516 * u + 128;
            for (int k = 0; k < 2 && c + k < w; ++k) {
                const int yy = 298 * (yr[c + k] - 16);
                o[0] = Clip((yy + buv) >> 8);
                o[1] = Clip((yy + guv) >> 8);
                o[2] = Clip((yy + ruv) >> 8);
                o[3] = 255;
                o += 4;
            }
        }
    }
}
}  // namespace

// 0.18.1: the decoder calls are wrapped so an access violation inside msmpeg2vdec.dll does not take WVC down
// (heap corruption is fail-fast and cannot be caught — that is why the sample ownership below must be exact).
// No C++ objects with destructors in these two functions (MSVC: __try needs that).
static HRESULT GuardedProcessOutput(IMFTransform* t, MFT_OUTPUT_DATA_BUFFER* ob, DWORD* status, bool* fault) {
#if defined(_MSC_VER)
    __try {
        return t->ProcessOutput(0, 1, ob, status);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        *fault = true;
        return E_UNEXPECTED;
    }
#else
    (void)fault;
    return t->ProcessOutput(0, 1, ob, status);
#endif
}

static HRESULT GuardedProcessInput(IMFTransform* t, IMFSample* in, bool* fault) {
#if defined(_MSC_VER)
    __try {
        return t->ProcessInput(0, in, 0);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        *fault = true;
        return E_UNEXPECTED;
    }
#else
    (void)fault;
    return t->ProcessInput(0, in, 0);
#endif
}

struct H264Decoder::Impl {
    IMFTransform* t = nullptr;
    UINT32 fw = 0, fh = 0;      // coded frame size (e.g. 1920 x 1088: the height is rounded up to 16)
    UINT32 vw = 0, vh = 0;      // visible size
    LONG stride = 0;
    DWORD outSize = 0;
    bool provides = false;
    bool outSet = false;
    UINT32 lastW = 0, lastH = 0;  // the last picture size logged

    bool SetOutput() {
        outSet = false;
        fw = fh = vw = vh = 0;
        stride = 0;
        for (DWORD i = 0;; ++i) {
            IMFMediaType* mt = nullptr;
            if (FAILED(t->GetOutputAvailableType(0, i, &mt))) break;
            GUID sub{};
            mt->GetGUID(MF_MT_SUBTYPE, &sub);
            if (sub == kSubNV12) {
                const HRESULT hr = t->SetOutputType(0, mt, 0);
                if (SUCCEEDED(hr)) {
                    MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &fw, &fh);
                    vw = fw;
                    vh = fh;
                    MFVideoArea area{};
                    UINT32 got = 0;
                    if (SUCCEEDED(mt->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area),
                                              sizeof(area), &got)) &&
                        got == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0 && area.OffsetX.value == 0 &&
                        area.OffsetY.value == 0 && static_cast<UINT32>(area.Area.cx) <= fw &&
                        static_cast<UINT32>(area.Area.cy) <= fh) {
                        vw = static_cast<UINT32>(area.Area.cx);
                        vh = static_cast<UINT32>(area.Area.cy);
                    }
                    UINT32 st = 0;
                    stride = SUCCEEDED(mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &st)) ? static_cast<LONG>(st)
                                                                                 : static_cast<LONG>(fw);
                    if (stride < static_cast<LONG>(fw)) stride = static_cast<LONG>(fw);
                    outSet = fw >= 2 && fh >= 2 && fw <= 8192 && fh <= 8192;
                }
                mt->Release();
                if (outSet) break;
                continue;
            }
            mt->Release();
        }
        MFT_OUTPUT_STREAM_INFO si{};
        if (SUCCEEDED(t->GetOutputStreamInfo(0, &si))) {
            outSize = si.cbSize;
            provides = (si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        }
        return outSet;
    }

    // NV12 picture of the current output type -> BGRA (visible part). Every size is checked against the buffer.
    bool Copy(IMFSample* res, std::vector<uint8_t>* outPx, int* ow, int* oh) {
        if (!outSet || vw < 2 || vh < 2 || vw > fw || vh > fh) return false;
        IMFMediaBuffer* mb = nullptr;
        if (FAILED(res->ConvertToContiguousBuffer(&mb)) || !mb) return false;
        bool ok = false;
        IMF2DBuffer* b2 = nullptr;
        BYTE* scan0 = nullptr;
        LONG pitch = 0;
        bool l2 = false, l1 = false;
        size_t avail = 0;  // bytes readable from scan0
        if (SUCCEEDED(mb->QueryInterface(IID_PPV_ARGS(&b2))) && b2) {
            DWORD contiguous = 0;
            b2->GetContiguousLength(&contiguous);
            if (SUCCEEDED(b2->Lock2D(&scan0, &pitch))) {
                l2 = true;
                // a 2D buffer holds rows of «pitch» bytes; the contiguous length is width-packed, so the real size is
                // pitch * (coded height * 3 / 2) — as long as the pitch is the plane's, which Lock2D guarantees
                avail = pitch > 0 ? static_cast<size_t>(pitch) * fh * 3 / 2 : 0;
                if (contiguous && static_cast<size_t>(contiguous) < static_cast<size_t>(fw) * fh * 3 / 2) avail = 0;
            }
        }
        if (!l2) {
            BYTE* raw = nullptr;
            DWORD maxLen = 0, len = 0;
            if (SUCCEEDED(mb->Lock(&raw, &maxLen, &len))) {
                l1 = true;
                scan0 = raw;
                pitch = stride > 0 ? stride : static_cast<LONG>(fw);
                avail = (std::min)(len ? len : maxLen, maxLen ? maxLen : len);
            }
        }
        const size_t need = pitch > 0 ? static_cast<size_t>(pitch) * fh + static_cast<size_t>(pitch) * ((vh + 1) / 2) : 0;
        if (scan0 && pitch >= static_cast<LONG>(vw) && need && avail >= need) {
            const int w = static_cast<int>(vw) & ~1, h = static_cast<int>(vh) & ~1;
            outPx->resize(static_cast<size_t>(w) * h * 4);
            Nv12ToBgraFast(scan0, pitch, scan0 + static_cast<size_t>(pitch) * fh, pitch, w, h, outPx->data(), w * 4, false,
                           false);
            *ow = w;
            *oh = h;
            ok = true;
        } else if (scan0 && !badBufLogged) {
            badBufLogged = true;
            LogW(L"Телефон", L"Декодер H.264: кадр пропущен — буфер меньше картинки (кадр " + std::to_wstring(fw) + L"×" +
                                 std::to_wstring(fh) + L", видимая часть " + std::to_wstring(vw) + L"×" +
                                 std::to_wstring(vh) + L", строка " + std::to_wstring(pitch) + L" байт, в буфере " +
                                 std::to_wstring(avail) + L" байт)");
        }
        if (l2) b2->Unlock2D();
        if (l1) mb->Unlock();
        SafeRelease(b2);
        mb->Release();
        return ok;
    }
    bool badBufLogged = false;
};

H264Decoder::H264Decoder() : d(new Impl) {}

H264Decoder::~H264Decoder() {
    if (d->t && !broken) {
        d->t->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        d->t->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    }
    SafeRelease(d->t);
    delete d;
}

bool H264Decoder::Init() {
    MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, kSubH264};
    MFT_REGISTER_TYPE_INFO out{MFMediaType_Video, kSubNV12};
    IMFActivate** acts = nullptr;
    UINT32 n = 0;
    if (SUCCEEDED(MFTEnumEx(kCatVideoDecoder, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                            &in, &out, &acts, &n))) {
        for (UINT32 i = 0; i < n; ++i) {
            if (!d->t) acts[i]->ActivateObject(IID_PPV_ARGS(&d->t));
            acts[i]->Release();
        }
        CoTaskMemFree(acts);
    }
    HRESULT hrCreate = S_OK;
    if (!d->t) hrCreate = CoCreateInstance(kMsH264Clsid, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d->t));
    if (!d->t) {
        LogHr(LV_WARN, L"Телефон", L"Декодер H.264 не найден (найдено MFT: " + std::to_wstring(n) + L")", hrCreate,
              L"в Windows N установите «Media Feature Pack»; телефон будет передавать JPEG");
        return false;
    }
    IMFAttributes* a = nullptr;
    if (SUCCEEDED(d->t->GetAttributes(&a)) && a) {
        a->SetUINT32(kLowLatency, TRUE);
        a->Release();
    }
    IMFMediaType* mt = nullptr;
    bool ok = false;
    if (SUCCEEDED(MFCreateMediaType(&mt))) {
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE, kSubH264);
        mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        const HRESULT hrIn = d->t->SetInputType(0, mt, 0);
        ok = SUCCEEDED(hrIn);
        if (!ok) LogHr(LV_WARN, L"Телефон", L"Декодер H.264 не принял входной формат", hrIn, L"телефон будет передавать JPEG");
        mt->Release();
    }
    if (!ok) {
        SafeRelease(d->t);
        return false;
    }
    d->SetOutput();  // may fail until the first SPS arrives: done again on the stream change
    d->t->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    d->t->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

void H264Decoder::Reset() {
    if (d->t && !broken) d->t->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
}

bool H264Decoder::Decode(const uint8_t* data, size_t n, int64_t pts, std::vector<uint8_t>* outPx, int* ow, int* oh,
                         bool wantPicture) {
    if (!d->t || broken || !data || !n || n > (64u << 20)) return false;
    IMFSample* in = nullptr;
    IMFMediaBuffer* buf = nullptr;
    if (FAILED(MFCreateSample(&in)) || FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(n), &buf))) {
        SafeRelease(in);
        SafeRelease(buf);
        return false;
    }
    BYTE* p = nullptr;
    DWORD maxLen = 0;
    if (FAILED(buf->Lock(&p, &maxLen, nullptr)) || !p || maxLen < n) {
        if (p) buf->Unlock();
        buf->Release();
        in->Release();
        return false;
    }
    std::memcpy(p, data, n);
    buf->Unlock();
    buf->SetCurrentLength(static_cast<DWORD>(n));
    in->AddBuffer(buf);
    in->SetSampleTime(pts);
    in->SetSampleDuration(333333);
    buf->Release();

    bool got = false, fault = false;
    // Sample ownership (0.18.1 — the cause of the 0.18 crash): a sample WVC allocates is released exactly once,
    // here; a sample the decoder allocated (PROVIDES_SAMPLES) comes back in ob.pSample with one reference that is
    // ours. 0.11–0.18 released WVC's own sample twice on «need more input» / «stream change» (after SafeRelease the
    // comparison was with nullptr), so a freed MF sample was touched on every frame: heap corruption inside
    // msmpeg2vdec.dll (0xC0000374) or a hang.
    auto drain = [&]() {
        for (int guard = 0; guard < 8 && !fault; ++guard) {
            if (!d->outSet && !d->SetOutput()) return;
            MFT_OUTPUT_DATA_BUFFER ob{};
            IMFSample* own = nullptr;  // allocated by WVC
            if (!d->provides) {
                IMFMediaBuffer* mb = nullptr;
                const DWORD minSz = static_cast<DWORD>(static_cast<size_t>(d->stride > 0 ? d->stride : d->fw) * d->fh * 3 / 2);
                const DWORD sz = (std::max)(d->outSize, minSz) + 4096;
                if (FAILED(MFCreateSample(&own)) || FAILED(MFCreateMemoryBuffer(sz, &mb))) {
                    SafeRelease(own);
                    SafeRelease(mb);
                    return;
                }
                own->AddBuffer(mb);
                mb->Release();
                ob.pSample = own;
            }
            DWORD status = 0;
            const HRESULT hr = GuardedProcessOutput(d->t, &ob, &status, &fault);
            if (ob.pEvents) {
                ob.pEvents->Release();
                ob.pEvents = nullptr;
            }
            // the decoder's own sample (only when it provides them and gave one back)
            IMFSample* theirs = (ob.pSample && ob.pSample != own) ? ob.pSample : nullptr;
            IMFSample* res = own ? own : theirs;
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT || hr == MF_E_TRANSFORM_STREAM_CHANGE || FAILED(hr) || fault) {
                SafeRelease(theirs);
                SafeRelease(own);
                if (fault) return;
                if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return;
                if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                    ++streamChanges;
                    const UINT32 ow0 = d->vw, oh0 = d->vh;
                    if (!d->SetOutput()) {
                        if (++errors == 1) LogW(L"Телефон", L"Декодер H.264: новый формат кадра не принят (смена разрешения)");
                        return;
                    }
                    if (ow0 && (ow0 != d->vw || oh0 != d->vh))
                        LogI(L"Телефон", L"Телефон: размер кадра H.264 сменился: " + std::to_wstring(ow0) + L"×" +
                                             std::to_wstring(oh0) + L" → " + std::to_wstring(d->vw) + L"×" +
                                             std::to_wstring(d->vh));
                    continue;
                }
                if (++errors == 1) LogHr(LV_WARN, L"Телефон", L"Декодер H.264: кадр не декодирован (ProcessOutput)", hr);
                return;
            }
            errors = 0;
            if (res && wantPicture && d->Copy(res, outPx, ow, oh)) got = true;
            SafeRelease(theirs);
            SafeRelease(own);
        }
    };
    HRESULT hr = GuardedProcessInput(d->t, in, &fault);
    if (hr == MF_E_NOTACCEPTING && !fault) {
        drain();
        if (!fault) hr = GuardedProcessInput(d->t, in, &fault);
    }
    if (FAILED(hr) && !fault && ++errors == 1) LogHr(LV_WARN, L"Телефон", L"Декодер H.264: кадр не принят (ProcessInput)", hr);
    in->Release();
    if (!fault) drain();
    if (fault) {
        broken = true;
        LogE(L"Телефон", L"Декодер H.264 Windows (msmpeg2vdec.dll) сбойнул на кадре — декодер отключён, телефон "
                         L"переключается на JPEG");
    }
    return got;
}

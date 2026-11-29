#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <dshow.h>
#include <dvdmedia.h>
#include <objbase.h>
#include <olectl.h>
#include <strsafe.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "../../shared/vcam_ipc.h"

namespace {

// {7F3C2B10-9E4A-4C61-B2D8-54434843414D}
static const GUID CLSID_TchVirtualCam = {
    0x7f3c2b10, 0x9e4a, 0x4c61, {0xb2, 0xd8, 0x54, 0x43, 0x48, 0x43, 0x41, 0x4d}
};

static const wchar_t FILTER_NAME[] = L"TCH iOS Cam";

HMODULE g_hModule = nullptr;
std::atomic<LONG> g_cObjects{0};

struct PresetFormat {
    int width;
    int height;
    int fps;
};

static const PresetFormat kFormats[] = {
    {1920, 1080, 60},
    {3840, 2160, 60},
    {1280,  720, 60},
    {1920, 1080, 30},
    {1080, 1920, 60},
};
constexpr int kNumFormats = sizeof(kFormats) / sizeof(kFormats[0]);

AM_MEDIA_TYPE* createYuy2MediaType(int width, int height, int fps) {
    auto* pmt = reinterpret_cast<AM_MEDIA_TYPE*>(CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE)));
    if (!pmt) return nullptr;
    std::memset(pmt, 0, sizeof(AM_MEDIA_TYPE));

    auto* pvi = reinterpret_cast<VIDEOINFOHEADER*>(CoTaskMemAlloc(sizeof(VIDEOINFOHEADER)));
    if (!pvi) {
        CoTaskMemFree(pmt);
        return nullptr;
    }
    std::memset(pvi, 0, sizeof(VIDEOINFOHEADER));

    DWORD sampleSize = static_cast<DWORD>(width * height * 2);
    REFERENCE_TIME avgTime = 10000000LL / (fps > 0 ? fps : 60);

    pvi->rcSource = {0, 0, width, height};
    pvi->rcTarget = {0, 0, width, height};
    pvi->dwBitRate = sampleSize * 8 * static_cast<DWORD>(fps);
    pvi->AvgTimePerFrame = avgTime;
    pvi->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    pvi->bmiHeader.biWidth = width;
    pvi->bmiHeader.biHeight = height;
    pvi->bmiHeader.biPlanes = 1;
    pvi->bmiHeader.biBitCount = 16;
    pvi->bmiHeader.biCompression = MAKEFOURCC('Y', 'U', 'Y', '2');
    pvi->bmiHeader.biSizeImage = sampleSize;

    pmt->majortype = MEDIATYPE_Video;
    pmt->subtype = MEDIASUBTYPE_YUY2;
    pmt->bFixedSizeSamples = TRUE;
    pmt->bTemporalCompression = FALSE;
    pmt->lSampleSize = sampleSize;
    pmt->formattype = FORMAT_VideoInfo;
    pmt->cbFormat = sizeof(VIDEOINFOHEADER);
    pmt->pbFormat = reinterpret_cast<BYTE*>(pvi);
    return pmt;
}

void freeMediaTypeFields(AM_MEDIA_TYPE& mt) {
    if (mt.cbFormat != 0 && mt.pbFormat) {
        CoTaskMemFree(mt.pbFormat);
        mt.pbFormat = nullptr;
        mt.cbFormat = 0;
    }
    if (mt.pUnk) {
        mt.pUnk->Release();
        mt.pUnk = nullptr;
    }
}

void deleteMediaType(AM_MEDIA_TYPE* pmt) {
    if (!pmt) return;
    freeMediaTypeFields(*pmt);
    CoTaskMemFree(pmt);
}

HRESULT copyMediaType(AM_MEDIA_TYPE* dst, const AM_MEDIA_TYPE* src) {
    if (!dst || !src) return E_POINTER;
    *dst = *src;
    if (src->cbFormat && src->pbFormat) {
        dst->pbFormat = reinterpret_cast<BYTE*>(CoTaskMemAlloc(src->cbFormat));
        if (!dst->pbFormat) return E_OUTOFMEMORY;
        std::memcpy(dst->pbFormat, src->pbFormat, src->cbFormat);
    }
    if (src->pUnk) src->pUnk->AddRef();
    return S_OK;
}

bool isSupportedYuy2Type(const AM_MEDIA_TYPE* pmt, int* outW = nullptr, int* outH = nullptr, int* outFps = nullptr) {
    if (!pmt) return false;
    if (pmt->majortype != MEDIATYPE_Video || pmt->subtype != MEDIASUBTYPE_YUY2) return false;
    if (pmt->formattype != FORMAT_VideoInfo || !pmt->pbFormat || pmt->cbFormat < sizeof(VIDEOINFOHEADER)) return false;

    const auto* pvi = reinterpret_cast<const VIDEOINFOHEADER*>(pmt->pbFormat);
    int w = pvi->bmiHeader.biWidth;
    int h = std::abs(pvi->bmiHeader.biHeight);
    if (w <= 0 || h <= 0 || w > static_cast<int>(tch::VCAM_MAX_WIDTH) || h > static_cast<int>(tch::VCAM_MAX_HEIGHT)) return false;
    if ((w & 1) != 0) return false; // YUY2 requires even width

    int fps = 60;
    if (pvi->AvgTimePerFrame > 0) {
        fps = static_cast<int>(10000000LL / pvi->AvgTimePerFrame);
        if (fps < 1) fps = 30;
    }
    if (outW) *outW = w;
    if (outH) *outH = h;
    if (outFps) *outFps = fps;
    return true;
}

// Fast nearest-neighbor YUY2 resize by macro-pixels (4 bytes = 2 pixels)
void blitYuy2Resize(const uint8_t* src, int srcW, int srcH, int srcStride,
                    uint8_t* dst, int dstW, int dstH, int dstStride) {
    if (srcW == dstW && srcH == dstH) {
        int rowBytes = dstW * 2;
        if (srcStride == rowBytes && dstStride == rowBytes) {
            std::memcpy(dst, src, static_cast<size_t>(rowBytes) * dstH);
        } else {
            for (int y = 0; y < dstH; ++y) {
                std::memcpy(dst + static_cast<size_t>(y) * dstStride,
                            src + static_cast<size_t>(y) * srcStride,
                            rowBytes);
            }
        }
        return;
    }

    int srcPairs = srcW / 2;
    int dstPairs = dstW / 2;
    for (int y = 0; y < dstH; ++y) {
        int sy = (y * srcH) / dstH;
        const uint32_t* sRow = reinterpret_cast<const uint32_t*>(src + static_cast<size_t>(sy) * srcStride);
        uint32_t* dRow = reinterpret_cast<uint32_t*>(dst + static_cast<size_t>(y) * dstStride);
        for (int x = 0; x < dstPairs; ++x) {
            int sx = (x * srcPairs) / dstPairs;
            dRow[x] = sRow[sx];
        }
    }
}

void fillStandbyYuy2(uint8_t* dst, int w, int h, int stride) {
    // Y=16, U=128, V=128 (black in YUY2: 0x80108010 little-endian)
    uint32_t blackPair = 0x80108010;
    int pairs = w / 2;
    for (int y = 0; y < h; ++y) {
        uint32_t* row = reinterpret_cast<uint32_t*>(dst + static_cast<size_t>(y) * stride);
        for (int x = 0; x < pairs; ++x) {
            row[x] = blackPair;
        }
    }
}

class TchCamFilter;

class EnumMediaTypesImpl final : public IEnumMediaTypes {
public:
    explicit EnumMediaTypesImpl(int pos = 0) : pos_(pos) { g_cObjects++; }
    ~EnumMediaTypesImpl() { g_cObjects--; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumMediaTypes) {
            *ppv = static_cast<IEnumMediaTypes*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE Next(ULONG cMediaTypes, AM_MEDIA_TYPE** ppMediaTypes, ULONG* pcFetched) override {
        if (!ppMediaTypes) return E_POINTER;
        ULONG fetched = 0;
        while (fetched < cMediaTypes && pos_ < kNumFormats) {
            ppMediaTypes[fetched] = createYuy2MediaType(kFormats[pos_].width, kFormats[pos_].height, kFormats[pos_].fps);
            if (!ppMediaTypes[fetched]) return E_OUTOFMEMORY;
            fetched++;
            pos_++;
        }
        if (pcFetched) *pcFetched = fetched;
        return (fetched == cMediaTypes) ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Skip(ULONG cMediaTypes) override {
        pos_ = std::min(kNumFormats, pos_ + static_cast<int>(cMediaTypes));
        return (pos_ < kNumFormats) ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Reset() override {
        pos_ = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Clone(IEnumMediaTypes** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new EnumMediaTypesImpl(pos_);
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_{1};
    int pos_;
};

class TchCamPin final : public IPin, public IAMStreamConfig, public IKsPropertySet {
public:
    explicit TchCamPin(TchCamFilter* filter);
    ~TchCamPin();

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IPin
    HRESULT STDMETHODCALLTYPE Connect(IPin* pReceivePin, const AM_MEDIA_TYPE* pmt) override;
    HRESULT STDMETHODCALLTYPE ReceiveConnection(IPin*, const AM_MEDIA_TYPE*) override { return E_UNEXPECTED; }
    HRESULT STDMETHODCALLTYPE Disconnect() override;
    HRESULT STDMETHODCALLTYPE ConnectedTo(IPin** ppPin) override;
    HRESULT STDMETHODCALLTYPE ConnectionMediaType(AM_MEDIA_TYPE* pmt) override;
    HRESULT STDMETHODCALLTYPE QueryPinInfo(PIN_INFO* pInfo) override;
    HRESULT STDMETHODCALLTYPE QueryDirection(PIN_DIRECTION* pPinDir) override;
    HRESULT STDMETHODCALLTYPE QueryId(LPWSTR* Id) override;
    HRESULT STDMETHODCALLTYPE QueryAccept(const AM_MEDIA_TYPE* pmt) override;
    HRESULT STDMETHODCALLTYPE EnumMediaTypes(IEnumMediaTypes** ppEnum) override;
    HRESULT STDMETHODCALLTYPE QueryInternalConnections(IPin**, ULONG*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EndOfStream() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE BeginFlush() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE EndFlush() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override { return S_OK; }

    // IAMStreamConfig
    HRESULT STDMETHODCALLTYPE SetFormat(AM_MEDIA_TYPE* pmt) override;
    HRESULT STDMETHODCALLTYPE GetFormat(AM_MEDIA_TYPE** ppmt) override;
    HRESULT STDMETHODCALLTYPE GetNumberOfCapabilities(int* piCount, int* piSize) override;
    HRESULT STDMETHODCALLTYPE GetStreamCaps(int iIndex, AM_MEDIA_TYPE** ppmt, BYTE* pSCC) override;

    // IKsPropertySet
    HRESULT STDMETHODCALLTYPE Set(REFGUID, DWORD, LPVOID, DWORD, LPVOID, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Get(REFGUID guidPropSet, DWORD dwPropID, LPVOID, DWORD, LPVOID pPropData, DWORD cbPropData, DWORD* pcbReturned) override;
    HRESULT STDMETHODCALLTYPE QuerySupported(REFGUID guidPropSet, DWORD dwPropID, DWORD* pTypeSupport) override;

    void startStreaming();
    void stopStreaming();

private:
    void streamThreadProc();

    TchCamFilter* filter_;
    std::mutex mu_;
    IPin* connectedPin_ = nullptr;
    IMemInputPin* memInput_ = nullptr;
    IMemAllocator* allocator_ = nullptr;
    AM_MEDIA_TYPE currentMt_{};
    int curW_ = 1920;
    int curH_ = 1080;
    int curFps_ = 60;

    std::atomic<bool> streaming_{false};
    std::thread streamThread_;
};

class EnumPinsImpl final : public IEnumPins {
public:
    EnumPinsImpl(TchCamFilter* filter, TchCamPin* pin, int pos = 0)
        : filter_(filter), pin_(pin), pos_(pos) { g_cObjects++; }
    ~EnumPinsImpl() { g_cObjects--; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumPins) {
            *ppv = static_cast<IEnumPins*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE Next(ULONG cPins, IPin** ppPins, ULONG* pcFetched) override;
    HRESULT STDMETHODCALLTYPE Skip(ULONG cPins) override {
        pos_ = std::min(1, pos_ + static_cast<int>(cPins));
        return (pos_ < 1) ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Reset() override { pos_ = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE Clone(IEnumPins** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new EnumPinsImpl(filter_, pin_, pos_);
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_{1};
    TchCamFilter* filter_;
    TchCamPin* pin_;
    int pos_;
};

class TchCamFilter final : public IBaseFilter, public IAMFilterMiscFlags {
public:
    TchCamFilter() : pin_(this) { g_cObjects++; }
    ~TchCamFilter() {
        pin_.stopStreaming();
        if (clock_) clock_->Release();
        g_cObjects--;
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IPersist || riid == IID_IMediaFilter || riid == IID_IBaseFilter) {
            *ppv = static_cast<IBaseFilter*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == IID_IAMFilterMiscFlags) {
            *ppv = static_cast<IAMFilterMiscFlags*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }

    // IPersist
    HRESULT STDMETHODCALLTYPE GetClassID(CLSID* pClassID) override {
        if (!pClassID) return E_POINTER;
        *pClassID = CLSID_TchVirtualCam;
        return S_OK;
    }

    // IMediaFilter
    HRESULT STDMETHODCALLTYPE Stop() override {
        state_ = State_Stopped;
        pin_.stopStreaming();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Pause() override {
        state_ = State_Paused;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Run(REFERENCE_TIME tStart) override {
        startTime_ = tStart;
        state_ = State_Running;
        pin_.startStreaming();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetState(DWORD, FILTER_STATE* State) override {
        if (!State) return E_POINTER;
        *State = state_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetSyncSource(IReferenceClock* pClock) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (clock_) clock_->Release();
        clock_ = pClock;
        if (clock_) clock_->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSyncSource(IReferenceClock** pClock) override {
        if (!pClock) return E_POINTER;
        std::lock_guard<std::mutex> lock(mu_);
        *pClock = clock_;
        if (clock_) clock_->AddRef();
        return S_OK;
    }

    // IBaseFilter
    HRESULT STDMETHODCALLTYPE EnumPins(IEnumPins** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new EnumPinsImpl(this, &pin_, 0);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE FindPin(LPCWSTR Id, IPin** ppPin) override {
        if (!ppPin) return E_POINTER;
        if (Id && wcscmp(Id, L"Capture") == 0) {
            *ppPin = static_cast<IPin*>(&pin_);
            pin_.AddRef();
            return S_OK;
        }
        *ppPin = nullptr;
        return VFW_E_NOT_FOUND;
    }
    HRESULT STDMETHODCALLTYPE QueryFilterInfo(FILTER_INFO* pInfo) override {
        if (!pInfo) return E_POINTER;
        StringCchCopyW(pInfo->achName, MAX_FILTER_NAME, FILTER_NAME);
        std::lock_guard<std::mutex> lock(mu_);
        pInfo->pGraph = graph_;
        if (graph_) graph_->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE JoinFilterGraph(IFilterGraph* pGraph, LPCWSTR) override {
        std::lock_guard<std::mutex> lock(mu_);
        graph_ = pGraph; // weak ref per DirectShow spec
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE QueryVendorInfo(LPWSTR* pVendorInfo) override {
        if (!pVendorInfo) return E_POINTER;
        const wchar_t vendor[] = L"TCH iOS Cam";
        *pVendorInfo = reinterpret_cast<LPWSTR>(CoTaskMemAlloc(sizeof(vendor)));
        if (!*pVendorInfo) return E_OUTOFMEMORY;
        std::memcpy(*pVendorInfo, vendor, sizeof(vendor));
        return S_OK;
    }

    // IAMFilterMiscFlags
    ULONG STDMETHODCALLTYPE GetMiscFlags() override {
        return AM_FILTER_MISC_FLAGS_IS_SOURCE;
    }

    FILTER_STATE state() const { return state_; }

private:
    std::atomic<ULONG> ref_{1};
    std::mutex mu_;
    FILTER_STATE state_ = State_Stopped;
    REFERENCE_TIME startTime_ = 0;
    IFilterGraph* graph_ = nullptr;
    IReferenceClock* clock_ = nullptr;
    TchCamPin pin_;
};

HRESULT STDMETHODCALLTYPE EnumPinsImpl::Next(ULONG cPins, IPin** ppPins, ULONG* pcFetched) {
    if (!ppPins) return E_POINTER;
    ULONG fetched = 0;
    if (cPins > 0 && pos_ == 0) {
        ppPins[0] = static_cast<IPin*>(pin_);
        ppPins[0]->AddRef();
        fetched = 1;
        pos_ = 1;
    }
    if (pcFetched) *pcFetched = fetched;
    return (fetched == cPins) ? S_OK : S_FALSE;
}

TchCamPin::TchCamPin(TchCamFilter* filter) : filter_(filter) {
    AM_MEDIA_TYPE* def = createYuy2MediaType(curW_, curH_, curFps_);
    if (def) {
        currentMt_ = *def;
        CoTaskMemFree(def); // keep pbFormat ownership in currentMt_
    }
}

TchCamPin::~TchCamPin() {
    stopStreaming();
    Disconnect();
    freeMediaTypeFields(currentMt_);
}

HRESULT STDMETHODCALLTYPE TchCamPin::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IPin) {
        *ppv = static_cast<IPin*>(this);
        AddRef();
        return S_OK;
    }
    if (riid == IID_IAMStreamConfig) {
        *ppv = static_cast<IAMStreamConfig*>(this);
        AddRef();
        return S_OK;
    }
    if (riid == IID_IKsPropertySet) {
        *ppv = static_cast<IKsPropertySet*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE TchCamPin::AddRef() { return filter_->AddRef(); }
ULONG STDMETHODCALLTYPE TchCamPin::Release() { return filter_->Release(); }

HRESULT STDMETHODCALLTYPE TchCamPin::Connect(IPin* pReceivePin, const AM_MEDIA_TYPE* pmt) {
    if (!pReceivePin) return E_POINTER;
    std::lock_guard<std::mutex> lock(mu_);
    if (connectedPin_) return VFW_E_ALREADY_CONNECTED;

    AM_MEDIA_TYPE* chosen = nullptr;
    if (pmt) {
        int w = 0, h = 0, fps = 60;
        if (!isSupportedYuy2Type(pmt, &w, &h, &fps)) return VFW_E_TYPE_NOT_ACCEPTED;
        chosen = createYuy2MediaType(w, h, fps);
    } else {
        chosen = createYuy2MediaType(curW_, curH_, curFps_);
    }
    if (!chosen) return E_OUTOFMEMORY;

    HRESULT hr = pReceivePin->ReceiveConnection(this, chosen);
    if (FAILED(hr)) {
        // Try fallback presets
        deleteMediaType(chosen);
        chosen = nullptr;
        for (int i = 0; i < kNumFormats; ++i) {
            AM_MEDIA_TYPE* cand = createYuy2MediaType(kFormats[i].width, kFormats[i].height, kFormats[i].fps);
            if (!cand) continue;
            if (SUCCEEDED(pReceivePin->ReceiveConnection(this, cand))) {
                chosen = cand;
                hr = S_OK;
                break;
            }
            deleteMediaType(cand);
        }
        if (FAILED(hr) || !chosen) return VFW_E_NO_ACCEPTABLE_TYPES;
    }

    IMemInputPin* memIn = nullptr;
    hr = pReceivePin->QueryInterface(IID_IMemInputPin, reinterpret_cast<void**>(&memIn));
    if (FAILED(hr) || !memIn) {
        pReceivePin->Disconnect();
        deleteMediaType(chosen);
        return E_NOINTERFACE;
    }

    IMemAllocator* alloc = nullptr;
    hr = memIn->GetAllocator(&alloc);
    if (FAILED(hr) || !alloc) {
        hr = CoCreateInstance(CLSID_MemoryAllocator, nullptr, CLSCTX_INPROC_SERVER,
                              IID_IMemAllocator, reinterpret_cast<void**>(&alloc));
        if (FAILED(hr) || !alloc) {
            memIn->Release();
            pReceivePin->Disconnect();
            deleteMediaType(chosen);
            return hr;
        }
    }

    int w = 1920, h = 1080, fps = 60;
    isSupportedYuy2Type(chosen, &w, &h, &fps);
    ALLOCATOR_PROPERTIES props{}, actual{};
    props.cBuffers = 3;
    props.cbBuffer = w * h * 2;
    props.cbAlign = 16;
    alloc->SetProperties(&props, &actual);
    memIn->NotifyAllocator(alloc, FALSE);

    freeMediaTypeFields(currentMt_);
    currentMt_ = *chosen;
    CoTaskMemFree(chosen);
    curW_ = w;
    curH_ = h;
    curFps_ = fps;

    connectedPin_ = pReceivePin;
    connectedPin_->AddRef();
    memInput_ = memIn;
    allocator_ = alloc;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE TchCamPin::Disconnect() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!connectedPin_) return S_FALSE;
    if (allocator_) {
        allocator_->Decommit();
        allocator_->Release();
        allocator_ = nullptr;
    }
    if (memInput_) {
        memInput_->Release();
        memInput_ = nullptr;
    }
    connectedPin_->Release();
    connectedPin_ = nullptr;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE TchCamPin::ConnectedTo(IPin** ppPin) {
    if (!ppPin) return E_POINTER;
    std::lock_guard<std::mutex> lock(mu_);
    *ppPin = connectedPin_;
    if (connectedPin_) {
        connectedPin_->AddRef();
        return S_OK;
    }
    return VFW_E_NOT_CONNECTED;
}

HRESULT STDMETHODCALLTYPE TchCamPin::ConnectionMediaType(AM_MEDIA_TYPE* pmt) {
    if (!pmt) return E_POINTER;
    std::lock_guard<std::mutex> lock(mu_);
    if (!connectedPin_) return VFW_E_NOT_CONNECTED;
    return copyMediaType(pmt, &currentMt_);
}

HRESULT STDMETHODCALLTYPE TchCamPin::QueryPinInfo(PIN_INFO* pInfo) {
    if (!pInfo) return E_POINTER;
    pInfo->pFilter = static_cast<IBaseFilter*>(filter_);
    pInfo->pFilter->AddRef();
    pInfo->dir = PINDIR_OUTPUT;
    StringCchCopyW(pInfo->achName, MAX_PIN_NAME, L"Capture");
    return S_OK;
}

HRESULT STDMETHODCALLTYPE TchCamPin::QueryDirection(PIN_DIRECTION* pPinDir) {
    if (!pPinDir) return E_POINTER;
    *pPinDir = PINDIR_OUTPUT;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE TchCamPin::QueryId(LPWSTR* Id) {
    if (!Id) return E_POINTER;
    const wchar_t name[] = L"Capture";
    *Id = reinterpret_cast<LPWSTR>(CoTaskMemAlloc(sizeof(name)));
    if (!*Id) return E_OUTOFMEMORY;
    std::memcpy(*Id, name, sizeof(name));
    return S_OK;
}

HRESULT STDMETHODCALLTYPE TchCamPin::QueryAccept(const AM_MEDIA_TYPE* pmt) {
    return isSupportedYuy2Type(pmt) ? S_OK : S_FALSE;
}

HRESULT STDMETHODCALLTYPE TchCamPin::EnumMediaTypes(IEnumMediaTypes** ppEnum) {
    if (!ppEnum) return E_POINTER;
    *ppEnum = new EnumMediaTypesImpl(0);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE TchCamPin::SetFormat(AM_MEDIA_TYPE* pmt) {
    if (!pmt) return E_POINTER;
    int w = 0, h = 0, fps = 60;
    if (!isSupportedYuy2Type(pmt, &w, &h, &fps)) return VFW_E_INVALIDMEDIATYPE;

    std::lock_guard<std::mutex> lock(mu_);
    if (connectedPin_) return VFW_E_ALREADY_CONNECTED;
    AM_MEDIA_TYPE* copy = createYuy2MediaType(w, h, fps);
    if (!copy) return E_OUTOFMEMORY;
    freeMediaTypeFields(currentMt_);
    currentMt_ = *copy;
    CoTaskMemFree(copy);
    curW_ = w;
    curH_ = h;
    curFps_ = fps;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE TchCamPin::GetFormat(AM_MEDIA_TYPE** ppmt) {
    if (!ppmt) return E_POINTER;
    std::lock_guard<std::mutex> lock(mu_);
    *ppmt = createYuy2MediaType(curW_, curH_, curFps_);
    return *ppmt ? S_OK : E_OUTOFMEMORY;
}

HRESULT STDMETHODCALLTYPE TchCamPin::GetNumberOfCapabilities(int* piCount, int* piSize) {
    if (!piCount || !piSize) return E_POINTER;
    *piCount = kNumFormats;
    *piSize = sizeof(VIDEO_STREAM_CONFIG_CAPS);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE TchCamPin::GetStreamCaps(int iIndex, AM_MEDIA_TYPE** ppmt, BYTE* pSCC) {
    if (!ppmt || !pSCC) return E_POINTER;
    if (iIndex < 0 || iIndex >= kNumFormats) return S_FALSE;

    const auto& fmt = kFormats[iIndex];
    *ppmt = createYuy2MediaType(fmt.width, fmt.height, fmt.fps);
    if (!*ppmt) return E_OUTOFMEMORY;

    auto* caps = reinterpret_cast<VIDEO_STREAM_CONFIG_CAPS*>(pSCC);
    std::memset(caps, 0, sizeof(VIDEO_STREAM_CONFIG_CAPS));
    caps->guid = FORMAT_VideoInfo;
    caps->VideoStandard = AnalogVideo_None;
    caps->InputSize = {fmt.width, fmt.height};
    caps->MinCroppingSize = {fmt.width, fmt.height};
    caps->MaxCroppingSize = {fmt.width, fmt.height};
    caps->CropGranularityX = 1;
    caps->CropGranularityY = 1;
    caps->MinOutputSize = {320, 240};
    caps->MaxOutputSize = {static_cast<LONG>(tch::VCAM_MAX_WIDTH), static_cast<LONG>(tch::VCAM_MAX_HEIGHT)};
    caps->OutputGranularityX = 2;
    caps->OutputGranularityY = 2;
    caps->StretchTapsX = 1;
    caps->StretchTapsY = 1;
    caps->MinFrameInterval = 10000000LL / 60;
    caps->MaxFrameInterval = 10000000LL / 15;
    caps->MinBitsPerSecond = fmt.width * fmt.height * 16 * 15;
    caps->MaxBitsPerSecond = fmt.width * fmt.height * 16 * 60;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE TchCamPin::Get(REFGUID guidPropSet, DWORD dwPropID, LPVOID, DWORD, LPVOID pPropData, DWORD cbPropData, DWORD* pcbReturned) {
    if (guidPropSet != AMPROPSETID_Pin) return E_PROP_SET_UNSUPPORTED;
    if (dwPropID != AMPROPERTY_PIN_CATEGORY) return E_PROP_ID_UNSUPPORTED;
    if (pcbReturned) *pcbReturned = sizeof(GUID);
    if (!pPropData) return S_OK;
    if (cbPropData < sizeof(GUID)) return E_UNEXPECTED;
    *reinterpret_cast<GUID*>(pPropData) = PIN_CATEGORY_CAPTURE;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE TchCamPin::QuerySupported(REFGUID guidPropSet, DWORD dwPropID, DWORD* pTypeSupport) {
    if (guidPropSet != AMPROPSETID_Pin) return E_PROP_SET_UNSUPPORTED;
    if (dwPropID != AMPROPERTY_PIN_CATEGORY) return E_PROP_ID_UNSUPPORTED;
    if (pTypeSupport) *pTypeSupport = KSPROPERTY_SUPPORT_GET;
    return S_OK;
}

void TchCamPin::startStreaming() {
    if (streaming_.exchange(true)) return;
    streamThread_ = std::thread(&TchCamPin::streamThreadProc, this);
}

void TchCamPin::stopStreaming() {
    if (!streaming_.exchange(false)) return;
    if (streamThread_.joinable()) {
        streamThread_.join();
    }
}

void TchCamPin::streamThreadProc() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    IMemInputPin* memIn = nullptr;
    IMemAllocator* alloc = nullptr;
    int outW = 1920, outH = 1080, outFps = 60;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!memInput_ || !allocator_) {
            CoUninitialize();
            return;
        }
        memIn = memInput_;
        memIn->AddRef();
        alloc = allocator_;
        alloc->AddRef();
        outW = curW_;
        outH = curH_;
        outFps = curFps_;
    }

    if (FAILED(alloc->Commit())) {
        alloc->Release();
        memIn->Release();
        CoUninitialize();
        return;
    }

    HANDLE hMap = nullptr;
    tch::VcamSharedHeader* shm = nullptr;
    HANDLE hEvent = OpenEventW(SYNCHRONIZE, FALSE, tch::VCAM_EVENT_NAME);

    auto ensureShm = [&]() {
        if (shm) return true;
        hMap = OpenFileMappingW(FILE_MAP_READ, FALSE, tch::VCAM_SHM_NAME);
        if (!hMap) return false;
        shm = reinterpret_cast<tch::VcamSharedHeader*>(
            MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, tch::VCAM_SHM_TOTAL_BYTES));
        if (!shm) {
            CloseHandle(hMap);
            hMap = nullptr;
            return false;
        }
        if (!hEvent) hEvent = OpenEventW(SYNCHRONIZE, FALSE, tch::VCAM_EVENT_NAME);
        return true;
    };

    REFERENCE_TIME frameDur = 10000000LL / (outFps > 0 ? outFps : 60);
    DWORD waitMs = static_cast<DWORD>(std::max(8, 1000 / (outFps > 0 ? outFps : 60)));
    REFERENCE_TIME rtStart = 0;
    uint64_t lastSeq = 0;
    std::vector<uint8_t> staging;

    while (streaming_.load(std::memory_order_relaxed)) {
        if (!hEvent) {
            hEvent = OpenEventW(SYNCHRONIZE, FALSE, tch::VCAM_EVENT_NAME);
        }
        if (hEvent) {
            WaitForSingleObject(hEvent, waitMs);
        } else {
            Sleep(waitMs);
        }
        if (!streaming_.load(std::memory_order_relaxed)) break;

        IMediaSample* sample = nullptr;
        if (FAILED(alloc->GetBuffer(&sample, nullptr, nullptr, 0)) || !sample) {
            continue;
        }

        BYTE* dst = nullptr;
        long dstCap = sample->GetSize();
        long needed = outW * outH * 2;
        if (FAILED(sample->GetPointer(&dst)) || !dst || dstCap < needed) {
            sample->Release();
            continue;
        }

        bool copiedLive = false;
        if (ensureShm() && shm->magic == tch::VCAM_SHM_MAGIC && shm->writer_pid.load(std::memory_order_acquire) != 0) {
            uint64_t seqBefore = shm->frame_seq.load(std::memory_order_acquire);
            if (seqBefore > 0) {
                uint32_t slot = shm->active_slot.load(std::memory_order_acquire) & 1u;
                const auto& meta = shm->slots[slot];
                if (meta.width >= 2 && meta.height >= 2 && meta.data_bytes <= tch::VCAM_MAX_SLOT_BYTES) {
                    const uint8_t* src = tch::vcamSlotPtr(shm, slot);
                    if (static_cast<int>(meta.width) == outW && static_cast<int>(meta.height) == outH) {
                        blitYuy2Resize(src, meta.width, meta.height, meta.stride_bytes, dst, outW, outH, outW * 2);
                        copiedLive = true;
                    } else {
                        staging.resize(meta.data_bytes);
                        std::memcpy(staging.data(), src, meta.data_bytes);
                        uint64_t seqAfter = shm->frame_seq.load(std::memory_order_acquire);
                        if (seqBefore == seqAfter || (seqAfter - seqBefore) <= 1) {
                            blitYuy2Resize(staging.data(), meta.width, meta.height, meta.stride_bytes, dst, outW, outH, outW * 2);
                            copiedLive = true;
                        }
                    }
                    lastSeq = seqBefore;
                }
            }
        }

        if (!copiedLive) {
            fillStandbyYuy2(dst, outW, outH, outW * 2);
        }

        REFERENCE_TIME rtEnd = rtStart + frameDur;
        sample->SetTime(&rtStart, &rtEnd);
        sample->SetSyncPoint(TRUE);
        sample->SetActualDataLength(needed);
        rtStart = rtEnd;

        HRESULT hr = memIn->Receive(sample);
        sample->Release();
        if (FAILED(hr)) {
            break;
        }
    }

    if (shm) UnmapViewOfFile(shm);
    if (hMap) CloseHandle(hMap);
    if (hEvent) CloseHandle(hEvent);
    alloc->Release();
    memIn->Release();
    CoUninitialize();
}

class TchClassFactory final : public IClassFactory {
public:
    TchClassFactory() { g_cObjects++; }
    ~TchClassFactory() { g_cObjects--; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override {
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;
        auto* filter = new TchCamFilter();
        HRESULT hr = filter->QueryInterface(riid, ppv);
        filter->Release();
        return hr;
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock) g_cObjects++;
        else g_cObjects--;
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_{1};
};

} // namespace

extern "C" BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_hModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

STDAPI DllCanUnloadNow() {
    return (g_cObjects.load() == 0) ? S_OK : S_FALSE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    if (rclsid != CLSID_TchVirtualCam) return CLASS_E_CLASSNOTAVAILABLE;
    auto* factory = new TchClassFactory();
    HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

STDAPI DllRegisterServer() {
    wchar_t clsidStr[64]{};
    StringFromGUID2(CLSID_TchVirtualCam, clsidStr, 64);

    wchar_t modPath[MAX_PATH]{};
    GetModuleFileNameW(g_hModule, modPath, MAX_PATH);

    wchar_t rootKeyPath[256]{};
    StringCchPrintfW(rootKeyPath, 256, L"CLSID\\%s", clsidStr);
    HKEY hRootKey = nullptr;
    if (RegCreateKeyExW(HKEY_CLASSES_ROOT, rootKeyPath, 0, nullptr, 0, KEY_WRITE, nullptr, &hRootKey, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(hRootKey, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(FILTER_NAME), sizeof(FILTER_NAME));
        RegCloseKey(hRootKey);
    }

    wchar_t keyPath[256]{};
    StringCchPrintfW(keyPath, 256, L"CLSID\\%s\\InprocServer32", clsidStr);

    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_CLASSES_ROOT, keyPath, 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(hKey, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(modPath),
                       static_cast<DWORD>((wcslen(modPath) + 1) * sizeof(wchar_t)));
        const wchar_t tm[] = L"Both";
        RegSetValueExW(hKey, L"ThreadingModel", 0, REG_SZ, reinterpret_cast<const BYTE*>(tm), sizeof(tm));
        RegCloseKey(hKey);
    }

    HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IFilterMapper2* mapper = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FilterMapper2, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IFilterMapper2, reinterpret_cast<void**>(&mapper));
    if (SUCCEEDED(hr) && mapper) {
        REGFILTERPINS2 pinReg{};
        pinReg.dwFlags = REG_PINFLAG_B_OUTPUT;
        pinReg.cInstances = 1;
        REGPINTYPES pinTypes{&MEDIATYPE_Video, &MEDIASUBTYPE_YUY2};
        pinReg.nMediaTypes = 1;
        pinReg.lpMediaType = &pinTypes;
        pinReg.clsPinCategory = &PIN_CATEGORY_CAPTURE;

        REGFILTER2 rf2{};
        rf2.dwVersion = 2;
        rf2.dwMerit = MERIT_DO_NOT_USE;
        rf2.cPins2 = 1;
        rf2.rgPins2 = &pinReg;

        hr = mapper->RegisterFilter(CLSID_TchVirtualCam, FILTER_NAME, nullptr,
                                    &CLSID_VideoInputDeviceCategory, FILTER_NAME, &rf2);
        mapper->Release();
    }
    if (SUCCEEDED(coHr)) CoUninitialize();
    return hr;
}

STDAPI DllUnregisterServer() {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IFilterMapper2* mapper = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FilterMapper2, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_IFilterMapper2, reinterpret_cast<void**>(&mapper))) && mapper) {
        mapper->UnregisterFilter(&CLSID_VideoInputDeviceCategory, FILTER_NAME, CLSID_TchVirtualCam);
        mapper->Release();
    }
    if (SUCCEEDED(coHr)) CoUninitialize();

    wchar_t clsidStr[64]{};
    StringFromGUID2(CLSID_TchVirtualCam, clsidStr, 64);
    wchar_t keyPath[256]{};
    StringCchPrintfW(keyPath, 256, L"CLSID\\%s", clsidStr);
    RegDeleteTreeW(HKEY_CLASSES_ROOT, keyPath);
    return S_OK;
}

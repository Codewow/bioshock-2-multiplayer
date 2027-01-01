// Stand-in DirectInput device (see input_standin.h). Pure: no hooks, no game state, so the offline tests use it too.
#include "input_standin.h"

#include <cstring>
#include <new>
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>

namespace coop {
const GUID kIID_IDirectInput8A = {0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
const GUID kIID_IDirectInput8W = {0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
const GUID kIID_IDirectInputDevice8A = {0x54D41080, 0xDC15, 0x4833, {0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x79}};
const GUID kIID_IDirectInputDevice8W = {0x54D41081, 0xDC15, 0x4833, {0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x79}};

namespace {
const GUID kIID_IUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
const GUID kSysMouse = {0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
const GUID kSysKeyboard = {0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};

StandInStateHook g_afterState = nullptr;
StandInDataHook g_afterData = nullptr;

// DIPROP_* are small integers cast to a GUID reference (MAKEDIPROP).
uintptr_t PropId(REFGUID g) { return reinterpret_cast<uintptr_t>(&g); }

void CopyName(char* dst, size_t n, const char* s) { strncpy_s(dst, n, s, _TRUNCATE); }
void CopyName(wchar_t* dst, size_t n, const char* s) {
    size_t i = 0;
    for (; s[i] && i + 1 < n; ++i) dst[i] = static_cast<wchar_t>(s[i]);
    dst[i] = 0;
}

template <bool W> struct Traits;
template <> struct Traits<true> {
    using Iface = IDirectInputDevice8W;
    using DevInst = DIDEVICEINSTANCEW;
    using ObjInst = DIDEVICEOBJECTINSTANCEW;
    using EnumObjCb = LPDIENUMDEVICEOBJECTSCALLBACKW;
    using EnumEffCb = LPDIENUMEFFECTSCALLBACKW;
    using EffInfo = LPDIEFFECTINFOW;
    using Str = LPCWSTR;
    using ActionFmt = LPDIACTIONFORMATW;
    using ImgHdr = LPDIDEVICEIMAGEINFOHEADERW;
};
template <> struct Traits<false> {
    using Iface = IDirectInputDevice8A;
    using DevInst = DIDEVICEINSTANCEA;
    using ObjInst = DIDEVICEOBJECTINSTANCEA;
    using EnumObjCb = LPDIENUMDEVICEOBJECTSCALLBACKA;
    using EnumEffCb = LPDIENUMEFFECTSCALLBACKA;
    using EffInfo = LPDIEFFECTINFOA;
    using Str = LPCSTR;
    using ActionFmt = LPDIACTIONFORMATA;
    using ImgHdr = LPDIDEVICEIMAGEINFOHEADERA;
};

template <bool W> class StandIn final : public Traits<W>::Iface {
    using T = Traits<W>;

public:
    explicit StandIn(StandInKind k) : kind_(k) {}
    static const void* Vtable() {
        static StandIn probe(StandInKind::Mouse);
        return *reinterpret_cast<void* const*>(&probe);
    }

    // IUnknown
    STDMETHOD(QueryInterface)(REFIID riid, LPVOID* out) override {
        if (!out) return E_POINTER;
        if (IsEqualGUID(riid, kIID_IUnknown) || IsEqualGUID(riid, W ? kIID_IDirectInputDevice8W : kIID_IDirectInputDevice8A)) {
            *out = this;
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHOD_(ULONG, AddRef)() override { return static_cast<ULONG>(InterlockedIncrement(&refs_)); }
    STDMETHOD_(ULONG, Release)() override {
        const LONG n = InterlockedDecrement(&refs_);
        if (n == 0) delete this;
        return static_cast<ULONG>(n < 0 ? 0 : n);
    }

    // IDirectInputDevice8
    STDMETHOD(GetCapabilities)(LPDIDEVCAPS caps) override {
        if (!caps || (caps->dwSize != sizeof(DIDEVCAPS) && caps->dwSize != sizeof(DIDEVCAPS_DX3))) return DIERR_INVALIDPARAM;
        const DWORD size = caps->dwSize;
        memset(caps, 0, size);
        caps->dwSize = size;
        caps->dwFlags = DIDC_ATTACHED;
        caps->dwDevType = DevType();
        caps->dwAxes = Mouse() ? 3 : 0;
        caps->dwButtons = Mouse() ? 4 : 128;
        return DI_OK;
    }
    STDMETHOD(EnumObjects)(typename T::EnumObjCb, LPVOID, DWORD) override { return DI_OK; }  // no objects
    STDMETHOD(GetProperty)(REFGUID prop, LPDIPROPHEADER h) override {
        if (!h || h->dwHeaderSize != sizeof(DIPROPHEADER)) return DIERR_INVALIDPARAM;
        const uintptr_t id = PropId(prop);
        if (id != PropId(DIPROP_BUFFERSIZE) && id != PropId(DIPROP_AXISMODE)) return DIERR_UNSUPPORTED;
        if (h->dwSize < sizeof(DIPROPDWORD)) return DIERR_INVALIDPARAM;
        reinterpret_cast<DIPROPDWORD*>(h)->dwData = id == PropId(DIPROP_BUFFERSIZE) ? bufferSize_ : axisMode_;
        return DI_OK;
    }
    STDMETHOD(SetProperty)(REFGUID prop, LPCDIPROPHEADER h) override {
        if (!h || h->dwHeaderSize != sizeof(DIPROPHEADER)) return DIERR_INVALIDPARAM;
        const uintptr_t id = PropId(prop);
        if ((id == PropId(DIPROP_BUFFERSIZE) || id == PropId(DIPROP_AXISMODE)) && h->dwSize >= sizeof(DIPROPDWORD)) {
            const DWORD v = reinterpret_cast<const DIPROPDWORD*>(h)->dwData;
            (id == PropId(DIPROP_BUFFERSIZE) ? bufferSize_ : axisMode_) = v;
        }
        return DI_OK;  // anything else: accepted and ignored
    }
    STDMETHOD(Acquire)() override { return InterlockedExchange(&acquired_, 1) ? S_FALSE : DI_OK; }
    STDMETHOD(Unacquire)() override { return InterlockedExchange(&acquired_, 0) ? DI_OK : DI_NOEFFECT; }
    STDMETHOD(GetDeviceState)(DWORD cb, LPVOID data) override {
        HRESULT hr = DI_OK;
        if (!data || !cb) hr = DIERR_INVALIDPARAM;
        else memset(data, 0, cb);
        return g_afterState ? g_afterState(this, cb, data, hr) : hr;
    }
    STDMETHOD(GetDeviceData)(DWORD cb, LPDIDEVICEOBJECTDATA buf, LPDWORD inOut, DWORD flags) override {
        const DWORD cap = inOut ? *inOut : 0;
        HRESULT hr = DI_OK;
        if (!inOut) hr = DIERR_INVALIDPARAM;
        else *inOut = 0;  // never any events
        return g_afterData ? g_afterData(this, cb, buf, inOut, flags, cap, hr) : hr;
    }
    STDMETHOD(SetDataFormat)(LPCDIDATAFORMAT f) override { return f ? DI_OK : DIERR_INVALIDPARAM; }
    STDMETHOD(SetEventNotification)(HANDLE) override { return DI_OK; }  // never signalled: no input arrives
    STDMETHOD(SetCooperativeLevel)(HWND, DWORD) override { return DI_OK; }
    STDMETHOD(GetObjectInfo)(typename T::ObjInst*, DWORD, DWORD) override { return DIERR_OBJECTNOTFOUND; }
    STDMETHOD(GetDeviceInfo)(typename T::DevInst* di) override {
        if (!di || di->dwSize != sizeof(typename T::DevInst)) return DIERR_INVALIDPARAM;
        memset(di, 0, sizeof(*di));
        di->dwSize = sizeof(*di);
        di->guidInstance = di->guidProduct = Mouse() ? kSysMouse : kSysKeyboard;
        di->dwDevType = DevType();
        CopyName(di->tszInstanceName, MAX_PATH, Mouse() ? "Stand-in mouse" : "Stand-in keyboard");
        CopyName(di->tszProductName, MAX_PATH, Mouse() ? "Stand-in mouse" : "Stand-in keyboard");
        return DI_OK;
    }
    STDMETHOD(RunControlPanel)(HWND, DWORD) override { return DI_OK; }
    STDMETHOD(Initialize)(HINSTANCE, DWORD, REFGUID) override { return DI_OK; }
    STDMETHOD(CreateEffect)(REFGUID, LPCDIEFFECT, LPDIRECTINPUTEFFECT* out, LPUNKNOWN) override {
        if (out) *out = nullptr;
        return DIERR_UNSUPPORTED;
    }
    STDMETHOD(EnumEffects)(typename T::EnumEffCb, LPVOID, DWORD) override { return DI_OK; }  // no effects
    STDMETHOD(GetEffectInfo)(typename T::EffInfo, REFGUID) override { return DIERR_DEVICENOTREG; }
    STDMETHOD(GetForceFeedbackState)(LPDWORD) override { return DIERR_UNSUPPORTED; }
    STDMETHOD(SendForceFeedbackCommand)(DWORD) override { return DIERR_UNSUPPORTED; }
    STDMETHOD(EnumCreatedEffectObjects)(LPDIENUMCREATEDEFFECTOBJECTSCALLBACK, LPVOID, DWORD) override { return DI_OK; }
    STDMETHOD(Escape)(LPDIEFFESCAPE) override { return DIERR_UNSUPPORTED; }
    STDMETHOD(Poll)() override { return DI_NOEFFECT; }  // nothing to poll, like a real mouse/keyboard
    STDMETHOD(SendDeviceData)(DWORD, LPCDIDEVICEOBJECTDATA, LPDWORD inOut, DWORD) override {
        if (inOut) *inOut = 0;
        return DI_OK;
    }
    STDMETHOD(EnumEffectsInFile)(typename T::Str, LPDIENUMEFFECTSINFILECALLBACK, LPVOID, DWORD) override { return DIERR_UNSUPPORTED; }
    STDMETHOD(WriteEffectToFile)(typename T::Str, DWORD, LPDIFILEEFFECT, DWORD) override { return DIERR_UNSUPPORTED; }
    STDMETHOD(BuildActionMap)(typename T::ActionFmt, typename T::Str, DWORD) override { return DIERR_UNSUPPORTED; }
    STDMETHOD(SetActionMap)(typename T::ActionFmt, typename T::Str, DWORD) override { return DIERR_UNSUPPORTED; }
    STDMETHOD(GetImageInfo)(typename T::ImgHdr) override { return DIERR_UNSUPPORTED; }

private:
    bool Mouse() const { return kind_ == StandInKind::Mouse; }
    DWORD DevType() const {
        return Mouse() ? DI8DEVTYPE_MOUSE | (DI8DEVTYPEMOUSE_UNKNOWN << 8) : DI8DEVTYPE_KEYBOARD | (DI8DEVTYPEKEYBOARD_PCENH << 8);
    }
    ~StandIn() = default;

    volatile LONG refs_ = 1;
    volatile LONG acquired_ = 0;
    StandInKind kind_;
    DWORD bufferSize_ = 0, axisMode_ = DIPROPAXISMODE_REL;
};
}  // namespace

void* CreateStandInDevice(StandInKind kind, bool wide) {
    if (wide) return static_cast<IDirectInputDevice8W*>(new (std::nothrow) StandIn<true>(kind));
    return static_cast<IDirectInputDevice8A*>(new (std::nothrow) StandIn<false>(kind));
}

bool IsStandInDevice(const void* dev) {
    if (!dev) return false;
    const void* vt = *static_cast<void* const*>(dev);
    return vt == StandIn<true>::Vtable() || vt == StandIn<false>::Vtable();
}

void SetStandInReadHooks(StandInStateHook state, StandInDataHook data) {
    g_afterState = state;
    g_afterData = data;
}
}  // namespace coop

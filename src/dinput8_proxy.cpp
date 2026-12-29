// dinput8.dll proxy (x86)
// Reads the active AMS1 car DoR from AMS.exe memory and scales only the configured steering axis.
// dor_scaler.ini retains only [Wheel] Range; no VID/PID or per-car DoR overrides are used.
#define DIRECTINPUT_VERSION 0x0800

#include <windows.h>
#include <dinput.h>
#include <atomic>
#include <cstdint>
#include <cmath>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <fstream>
#include <algorithm>
#include <cctype>

static HMODULE g_self = nullptr;
static std::atomic<float> g_scale{1.0f};
static std::atomic<bool> g_active{false};
static std::atomic<int> g_range{900};
static std::atomic<DWORD> g_lastDorPoll{0};

// Steering assignment parsed from AMS1's Controller.ini.
// Controller 0 is the keyboard; JOY1 is the first DI8DEVCLASS_GAMECTRL item.
static std::atomic<bool> g_steerBindingValid{false};
static std::atomic<DWORD> g_steerAxisOffset{DIJOFS_X};
static std::mutex g_steerConfigMtx;
static int g_steerJoyNumber = 0;
static GUID g_steerGuid = {};
static bool g_steerGuidValid = false;
static std::atomic<bool> g_steerConfigLoaded{false};

// Associate each DirectInput device object with the instance GUID passed to CreateDevice.
static std::mutex g_deviceGuidMtx;
static std::map<void *, GUID> g_deviceGuids;

using EnumDevicesFn = HRESULT(STDMETHODCALLTYPE *)(
    LPDIRECTINPUT8,
    DWORD,
    LPDIENUMDEVICESCALLBACK,
    LPVOID,
    DWORD);

// 複数のVTableと元関数ポインタを管理
struct EnumVtableEntry
{
    void **vtable;
    EnumDevicesFn original;
};

static constexpr unsigned MAX_ENUM_VTABLES = 16;

static EnumVtableEntry g_enumVtables[MAX_ENUM_VTABLES] = {};
static unsigned g_enumVtableCount = 0;

static SRWLOCK g_enumVtableLock = SRWLOCK_INIT;

static HRESULT STDMETHODCALLTYPE HookEnumDevices(
    LPDIRECTINPUT8 self,
    DWORD devType,
    LPDIENUMDEVICESCALLBACK callback,
    LPVOID context,
    DWORD flags);

static std::mutex g_mtx;
static std::mutex g_carMtx;
static std::map<void *, void *> g_orig; // vtable slot -> original function
static std::string g_carClass;
static std::string g_carName;

// Cheat Engine observation: AMS.exe + 0x5D20B8, 4-byte integer.
// This is a module-relative RVA, not a fixed absolute address.
static constexpr uintptr_t kCarDoRRva = static_cast<uintptr_t>(0x5D20B8);
static constexpr int kMinPlausibleDoR = 90;
static constexpr int kMaxPlausibleDoR = 2160;
static constexpr DWORD kDoRPollIntervalMs = 100;

struct EnumCallbackContext
{
    LPDIENUMDEVICESCALLBACK originalCallback;
    LPVOID originalContext;
    unsigned index;
    DWORD devType;
};
static std::string Path(const char *file)
{
    char p[MAX_PATH] = {};
    GetModuleFileNameA(g_self, p, MAX_PATH);
    std::string s(p);
    return s.substr(0, s.find_last_of('\\') + 1) + file;
}

static std::string GamePath(const char *file)
{
    char p[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, p, MAX_PATH);
    std::string s(p);
    const size_t slash = s.find_last_of("\\/");
    return (slash == std::string::npos ? std::string() : s.substr(0, slash + 1)) + file;
}

static std::string Trim(const std::string &value)
{
    size_t first = 0;
    while (first < value.size() && std::isspace(static_cast<unsigned char>(value[first])))
        ++first;

    size_t last = value.size();
    while (last > first && std::isspace(static_cast<unsigned char>(value[last - 1])))
        --last;

    return value.substr(first, last - first);
}

static std::string Lower(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c)
                   { return static_cast<char>(std::tolower(c)); });
    return value;
}

static bool ParseInputPair(const std::string &text, int &joyNumber, int &inputCode)
{
    const char *p = text.c_str();
    while (*p && std::isspace(static_cast<unsigned char>(*p)))
        ++p;
    if (*p++ != '(')
        return false;

    char *end = nullptr;
    long joy = std::strtol(p, &end, 10);
    if (end == p)
        return false;
    p = end;

    while (*p && std::isspace(static_cast<unsigned char>(*p)))
        ++p;
    if (*p++ != ',')
        return false;

    while (*p && std::isspace(static_cast<unsigned char>(*p)))
        ++p;
    long code = std::strtol(p, &end, 10);
    if (end == p)
        return false;
    p = end;

    while (*p && std::isspace(static_cast<unsigned char>(*p)))
        ++p;
    if (*p++ != ')')
        return false;
    while (*p && std::isspace(static_cast<unsigned char>(*p)))
        ++p;

    if (*p != '\0' || joy < 0 || joy > 32 || code < 1 || code > 64)
        return false;

    joyNumber = static_cast<int>(joy);
    inputCode = static_cast<int>(code);
    return true;
}

struct AxisCodeInfo
{
    DWORD offset;
};

// rFactor/AMS input-code order from game.dis: X+/X-, Y+/Y-, Z+/Z-,
// Rx+/Rx-, Ry+/Ry-, Rz+/Rz-, Slider0+/-, Slider1+/-. The Controller.ini
// input code is 1-based, so each adjacent odd/even pair selects one axis.
static bool ResolveSteeringAxis(int leftCode, int rightCode, DWORD &offsetOut)
{
    static const AxisCodeInfo axes[] = {
        {DIJOFS_X},
        {DIJOFS_Y},
        {DIJOFS_Z},
        {DIJOFS_RX},
        {DIJOFS_RY},
        {DIJOFS_RZ},
        {DIJOFS_SLIDER(0)},
        {DIJOFS_SLIDER(1)}};

    const int low = (leftCode < rightCode) ? leftCode : rightCode;
    const int high = (leftCode > rightCode) ? leftCode : rightCode;
    if (low <= 0 || (low % 2) == 0 || high != low + 1)
        return false;

    const size_t axisIndex = static_cast<size_t>((low - 1) / 2);
    if (axisIndex >= sizeof(axes) / sizeof(axes[0]))
        return false;

    offsetOut = axes[axisIndex].offset;
    return true;
}

static bool LoadSteeringBinding()
{
    const std::string iniPath = GamePath("Controller.ini");
    std::ifstream file(iniPath.c_str(), std::ios::in | std::ios::binary);
    if (!file)
    {
        g_steerBindingValid.store(false);
        return false;
    }

    std::string section;
    std::string line;
    std::string steerLeft;
    std::string steerRight;

    while (std::getline(file, line))
    {
        if (!line.empty() && static_cast<unsigned char>(line[0]) == 0xEF &&
            line.size() >= 3 && static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF)
        {
            line.erase(0, 3); // UTF-8 BOM
        }

        line = Trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#')
            continue;

        if (line.front() == '[' && line.back() == ']')
        {
            section = Lower(Trim(line.substr(1, line.size() - 2)));
            continue;
        }

        if (section != "input")
            continue;

        const size_t equal = line.find('=');
        if (equal == std::string::npos)
            continue;

        const std::string key = Lower(Trim(line.substr(0, equal)));
        std::string value = Trim(line.substr(equal + 1));
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
            value = value.substr(1, value.size() - 2);

        if (key == "control - steer left")
            steerLeft = value;
        else if (key == "control - steer right")
            steerRight = value;
    }

    int leftJoy = 0, leftCode = 0;
    int rightJoy = 0, rightCode = 0;
    if (!ParseInputPair(steerLeft, leftJoy, leftCode) ||
        !ParseInputPair(steerRight, rightJoy, rightCode))
    {
        g_steerBindingValid.store(false);
        return false;
    }

    if (leftJoy != rightJoy || leftJoy == 0)
    {
        g_steerBindingValid.store(false);
        return false;
    }

    DWORD axisOffset = 0;
    if (!ResolveSteeringAxis(leftCode, rightCode, axisOffset))
    {
        g_steerBindingValid.store(false);
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_steerConfigMtx);
        g_steerJoyNumber = leftJoy;
        ZeroMemory(&g_steerGuid, sizeof(g_steerGuid));
        g_steerGuidValid = false;
    }
    g_steerAxisOffset.store(axisOffset);
    g_steerBindingValid.store(true);
    return true;
}

static void ClearSelectedSteerGuid()
{
    std::lock_guard<std::mutex> lock(g_steerConfigMtx);
    ZeroMemory(&g_steerGuid, sizeof(g_steerGuid));
    g_steerGuidValid = false;
}

static bool IsSteeringDevice(void *dev)
{
    GUID deviceGuid = {};
    {
        std::lock_guard<std::mutex> lock(g_deviceGuidMtx);
        auto it = g_deviceGuids.find(dev);
        if (it == g_deviceGuids.end())
            return false;
        deviceGuid = it->second;
    }

    std::lock_guard<std::mutex> lock(g_steerConfigMtx);
    return g_steerBindingValid.load() && g_steerGuidValid &&
           IsEqualGUID(deviceGuid, g_steerGuid);
}

static void Hook(void *obj, int index, void *hook)
{
    void **slot = *reinterpret_cast<void ***>(obj) + index;
    std::lock_guard<std::mutex> lock(g_mtx);
    if (g_orig.count(slot))
        return;
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void *), PAGE_EXECUTE_READWRITE, &old))
        return;
    g_orig[slot] = *slot;
    *slot = hook;
    VirtualProtect(slot, sizeof(void *), old, &old);
}

static void *Orig(void *obj, int index)
{
    void **slot = *reinterpret_cast<void ***>(obj) + index;
    std::lock_guard<std::mutex> lock(g_mtx);
    auto it = g_orig.find(slot);
    return it == g_orig.end() ? nullptr : it->second;
}

static bool WheelRange(void *dev, LONG &lo, LONG &hi)
{
    if (!IsSteeringDevice(dev))
        return false;

    DIPROPRANGE r = {};
    r.diph.dwSize = sizeof(r);
    r.diph.dwHeaderSize = sizeof(DIPROPHEADER);
    r.diph.dwHow = DIPH_BYOFFSET;
    r.diph.dwObj = g_steerAxisOffset.load();
    auto p = static_cast<IDirectInputDevice8A *>(dev);
    if (FAILED(p->GetProperty(DIPROP_RANGE, &r.diph)))
        return false;

    lo = r.lMin;
    hi = r.lMax;
    return true;
}

static LONG Scale(LONG v, LONG lo, LONG hi)
{
    const double center = (static_cast<double>(lo) + hi) / 2.0;
    double out = center + (v - center) * g_scale.load();
    if (out < lo)
        out = lo;
    if (out > hi)
        out = hi;
    return static_cast<LONG>(std::lround(out));
}

static bool ReadGameDoR(int &dor)
{
    HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe)
        return false;

    const uintptr_t address = reinterpret_cast<uintptr_t>(exe) + kCarDoRRva;

    int value = 0;
    SIZE_T bytesRead = 0;
    if (!ReadProcessMemory(
            GetCurrentProcess(),
            reinterpret_cast<LPCVOID>(address),
            &value,
            sizeof(value),
            &bytesRead) ||
        bytesRead != sizeof(value))
    {
        return false;
    }

    if (value < kMinPlausibleDoR || value > kMaxPlausibleDoR)
        return false;

    dor = value;
    return true;
}

static void RefreshScaleFromGameMemory(bool forcePoll)
{
    const DWORD now = GetTickCount();
    if (!forcePoll)
    {
        DWORD previous = g_lastDorPoll.load();
        if (static_cast<DWORD>(now - previous) < kDoRPollIntervalMs)
            return;
        if (!g_lastDorPoll.compare_exchange_strong(previous, now))
            return;
    }
    else
    {
        g_lastDorPoll.store(now);
    }

    int dor = 0;
    if (!ReadGameDoR(dor))
    {
        g_scale.store(1.0f);
        return;
    }

    const int range = g_range.load();
    if (range <= 0)
    {
        g_scale.store(1.0f);
        return;
    }

    g_scale.store(static_cast<float>(range) / static_cast<float>(dor));
}

using State_t = HRESULT(__stdcall *)(void *, DWORD, LPVOID);
using Data_t = HRESULT(__stdcall *)(void *, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
using Create_t = HRESULT(__stdcall *)(void *, REFGUID, void **, LPUNKNOWN);

static HRESULT __stdcall HookState(void *dev, DWORD cb, LPVOID data)
{
    auto original = reinterpret_cast<State_t>(Orig(dev, 9));
    if (!original)
        return E_FAIL;
    HRESULT hr = original(dev, cb, data);

    LONG lo, hi;
    if (SUCCEEDED(hr) && g_active.load() && data && WheelRange(dev, lo, hi))
    {
        RefreshScaleFromGameMemory(false);
        const DWORD axisOffset = g_steerAxisOffset.load();
        if ((cb == sizeof(DIJOYSTATE) || cb == sizeof(DIJOYSTATE2)) &&
            axisOffset + sizeof(LONG) <= cb)
        {
            BYTE *state = static_cast<BYTE *>(data);
            LONG *axis = reinterpret_cast<LONG *>(state + axisOffset);
            *axis = Scale(*axis, lo, hi);
        }
    }
    return hr;
}

static HRESULT __stdcall HookData(void *dev, DWORD cbObj, LPDIDEVICEOBJECTDATA od,
                                  LPDWORD count, DWORD flags)
{
    auto original = reinterpret_cast<Data_t>(Orig(dev, 10));
    if (!original)
        return E_FAIL;
    HRESULT hr = original(dev, cbObj, od, count, flags);

    LONG lo, hi;
    if (SUCCEEDED(hr) && g_active.load() && od && count && WheelRange(dev, lo, hi))
    {
        RefreshScaleFromGameMemory(false);
        BYTE *p = reinterpret_cast<BYTE *>(od);
        for (DWORD i = 0; i < *count; ++i, p += cbObj)
        {
            auto e = reinterpret_cast<DIDEVICEOBJECTDATA *>(p);
            if (e->dwOfs == g_steerAxisOffset.load())
            {
                e->dwData = static_cast<DWORD>(Scale(static_cast<LONG>(e->dwData), lo, hi));
            }
        }
    }
    return hr;
}

static BOOL CALLBACK SelectSteeringDeviceCallback(
    LPCDIDEVICEINSTANCE device,
    LPVOID context)
{
    auto *ctx = static_cast<EnumCallbackContext *>(context);
    if (!device)
        return DIENUM_STOP;

    const unsigned index = ctx->index++;

    // JOY1 is the first device returned by EnumDevices(DI8DEVCLASS_GAMECTRL).
    if (ctx->devType == DI8DEVCLASS_GAMECTRL &&
        g_steerBindingValid.load())
    {
        std::lock_guard<std::mutex> lock(g_steerConfigMtx);
        if (static_cast<int>(index + 1) == g_steerJoyNumber)
        {
            g_steerGuid = device->guidInstance;
            g_steerGuidValid = true;
        }
    }

    return ctx->originalCallback(device, ctx->originalContext);
}

static EnumDevicesFn FindEnumOriginal(void **vtable)
{
    EnumDevicesFn result = nullptr;

    AcquireSRWLockShared(&g_enumVtableLock);

    for (unsigned i = 0; i < g_enumVtableCount; ++i)
    {
        if (g_enumVtables[i].vtable == vtable)
        {
            result = g_enumVtables[i].original;
            break;
        }
    }

    ReleaseSRWLockShared(&g_enumVtableLock);

    return result;
}

static bool InstallEnumDevicesHook(LPDIRECTINPUT8 di)
{
    if (!di)
        return false;

    void **vtable =
        *reinterpret_cast<void ***>(di);

    if (!vtable)
        return false;

    void *hookAddress =
        reinterpret_cast<void *>(&HookEnumDevices);

    void *currentAddress = vtable[4];

    AcquireSRWLockExclusive(&g_enumVtableLock);

    int found = -1;

    for (unsigned i = 0; i < g_enumVtableCount; ++i)
    {
        if (g_enumVtables[i].vtable == vtable)
        {
            found = static_cast<int>(i);
            break;
        }
    }

    bool success = false;

    if (found >= 0)
    {
        // 登録済みVTable
        void *originalAddress =
            reinterpret_cast<void *>(
                g_enumVtables[found].original);

        if (currentAddress == hookAddress)
        {
            success = true;
        }
        else if (currentAddress == originalAddress)
        {
            // 元関数が残っている場合は再度フック
            Hook(di, 4, hookAddress);

            success = (vtable[4] == hookAddress);
        }
        else
        {
            success = false;
        }
    }
    else
    {
        // 新しいVTable
        if (currentAddress == hookAddress)
        {
            success = false;
        }
        else if (g_enumVtableCount >= MAX_ENUM_VTABLES)
        {
            success = false;
        }
        else
        {
            unsigned index = g_enumVtableCount++;

            g_enumVtables[index].vtable = vtable;
            g_enumVtables[index].original =
                reinterpret_cast<EnumDevicesFn>(currentAddress);

            Hook(di, 4, hookAddress);

            success = (vtable[4] == hookAddress);
        }
    }

    ReleaseSRWLockExclusive(&g_enumVtableLock);

    return success;
}

static HRESULT STDMETHODCALLTYPE HookEnumDevices(
    LPDIRECTINPUT8 self,
    DWORD devType,
    LPDIENUMDEVICESCALLBACK callback,
    LPVOID context,
    DWORD flags)
{
    void **vtable = *reinterpret_cast<void ***>(self);
    EnumDevicesFn original = FindEnumOriginal(vtable);
    if (!original)
        return E_FAIL;

    if (!callback)
        return original(self, devType, nullptr, context, flags);

    if (devType == DI8DEVCLASS_GAMECTRL && g_steerBindingValid.load())
        ClearSelectedSteerGuid();

    EnumCallbackContext ctx = {
        callback,
        context,
        0,
        devType};

    return original(
        self,
        devType,
        SelectSteeringDeviceCallback,
        &ctx,
        flags);
}

static HRESULT __stdcall HookCreate(void *di, REFGUID rguid, void **out, LPUNKNOWN unk)
{
    auto original = reinterpret_cast<Create_t>(Orig(di, 3));
    if (!original)
        return E_FAIL;

    HRESULT hr = original(di, rguid, out, unk);

    if (SUCCEEDED(hr) && out && *out)
    {
        {
            std::lock_guard<std::mutex> lock(g_deviceGuidMtx);
            g_deviceGuids[*out] = rguid;
        }

        Hook(*out, 9, reinterpret_cast<void *>(&HookState));
        Hook(*out, 10, reinterpret_cast<void *>(&HookData));
    }
    return hr;
}

extern "C" HRESULT WINAPI DirectInput8Create(HINSTANCE inst, DWORD ver, REFIID iid,
                                             LPVOID *out, LPUNKNOWN unk)
{
    using Fn = HRESULT(WINAPI *)(HINSTANCE, DWORD, REFIID, LPVOID *, LPUNKNOWN);
    static Fn real = []() -> Fn
    {
        char p[MAX_PATH] = {};
        GetSystemDirectoryA(p, MAX_PATH);
        HMODULE m = LoadLibraryA((std::string(p) + "\\dinput8.dll").c_str());
        return m ? reinterpret_cast<Fn>(GetProcAddress(m, "DirectInput8Create")) : nullptr;
    }();
    if (!real)
        return E_FAIL;

    HRESULT hr = real(inst, ver, iid, out, unk);
    if (SUCCEEDED(hr) && out && *out)
    {
        if (!g_steerConfigLoaded.exchange(true))
            LoadSteeringBinding();

        Hook(*out, 3, reinterpret_cast<void *>(&HookCreate));

        // EnumDevicesをVTableごとにフック
        InstallEnumDevicesHook(
            reinterpret_cast<LPDIRECTINPUT8>(*out));
    }
    return hr;
}

// Called by DorPlugin when the player vehicle information is updated.
// Vehicle identity is retained only to trigger an immediate memory refresh;
// no per-car DoR values are read from configuration.
extern "C" void __cdecl DorSetCar(const char *cls, const char *name)
{
    bool carChanged = false;
    {
        std::lock_guard<std::mutex> lock(g_carMtx);
        const std::string newClass = cls ? cls : "";
        const std::string newName = name ? name : "";
        carChanged = (newClass != g_carClass || newName != g_carName);
        g_carClass = newClass;
        g_carName = newName;
    }

    const std::string ini = Path("dor_scaler.ini");
    int range = static_cast<int>(GetPrivateProfileIntA("Wheel", "Range", 900, ini.c_str()));
    if (range <= 0 || range > 10000)
        range = 900;
    g_range.store(range);

    // Force a read when vehicle identity changes; normal input polling also checks
    // the memory value every 100 ms to catch the later session-load update.
    RefreshScaleFromGameMemory(carChanged);
}

extern "C" void __cdecl DorSetActive(int on)
{
    g_active.store(on != 0);
    if (on)
        RefreshScaleFromGameMemory(true);
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_self = h;
        DisableThreadLibraryCalls(h);
    }
    return TRUE;
}

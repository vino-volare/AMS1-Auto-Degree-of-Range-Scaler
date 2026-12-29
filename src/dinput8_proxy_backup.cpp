// dinput8.dll proxy (x86)
// Reads the active AMS1 car DoR from AMS.exe memory and scales only the configured steering axis.
// dor_scaler.ini retains only [Wheel] Range; no VID/PID or per-car DoR overrides are used.
#define DIRECTINPUT_VERSION 0x0800

#include <windows.h>
#include <dinput.h>
#include <atomic>
#include <cstdint>
#include <cmath>
#include <cstdarg>
#include <cstdio>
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
static std::atomic<int> g_currentDor{0};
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
static std::atomic<bool> g_steerRangeProbeLogged{false};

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
static LONG g_enumCallId = 0;

static HRESULT STDMETHODCALLTYPE HookEnumDevices(
    LPDIRECTINPUT8 self,
    DWORD devType,
    LPDIENUMDEVICESCALLBACK callback,
    LPVOID context,
    DWORD flags);

static std::mutex g_mtx;
static std::mutex g_logFileMtx;
static std::mutex g_carMtx;
static std::mutex g_logStateMtx;
static std::map<void *, void *> g_orig; // vtable slot -> original function
static std::string g_carClass;
static std::string g_carName;
static std::string g_lastLogKey;
static std::atomic<bool> g_readErrorLogged{false};

// Cheat Engine observation: AMS.exe + 0x5D20B8, 4-byte integer.
// This is a module-relative RVA, not a fixed absolute address.
static constexpr uintptr_t kCarDoRRva = static_cast<uintptr_t>(0x5D20B8);
static constexpr int kMinPlausibleDoR = 90;
static constexpr int kMaxPlausibleDoR = 2160;
static constexpr DWORD kDoRPollIntervalMs = 100;

#ifdef UNICODE
static void DeviceNameToLog(
    const WCHAR *src,
    char *dst,
    size_t dstSize)
{
    if (!src || !dst || dstSize == 0)
        return;

    int result = WideCharToMultiByte(
        CP_UTF8, 0, src, -1,
        dst, static_cast<int>(dstSize),
        nullptr, nullptr);

    if (result == 0)
        dst[0] = '\0';
}
#else
static void DeviceNameToLog(
    const CHAR *src,
    char *dst,
    size_t dstSize)
{
    if (!src || !dst || dstSize == 0)
        return;

    strncpy_s(dst, dstSize, src, _TRUNCATE);
}
#endif

static void Log(const char *fmt, ...);

struct EnumLogContext
{
    LPDIENUMDEVICESCALLBACK originalCallback;
    LPVOID originalContext;
    LONG callId;
    unsigned index; // 列挙されたデバイス数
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
    const char *name;
};

// rFactor/AMS input-code order from game.dis: X+/X-, Y+/Y-, Z+/Z-,
// Rx+/Rx-, Ry+/Ry-, Rz+/Rz-, Slider0+/-, Slider1+/-. The Controller.ini
// input code is 1-based, so each adjacent odd/even pair selects one axis.
static bool ResolveSteeringAxis(int leftCode, int rightCode,
                                DWORD &offsetOut, const char *&nameOut)
{
    static const AxisCodeInfo axes[] = {
        {DIJOFS_X, "X"},
        {DIJOFS_Y, "Y"},
        {DIJOFS_Z, "Z"},
        {DIJOFS_RX, "Rx"},
        {DIJOFS_RY, "Ry"},
        {DIJOFS_RZ, "Rz"},
        {DIJOFS_SLIDER(0), "Slider0"},
        {DIJOFS_SLIDER(1), "Slider1"}};

    const int low = (leftCode < rightCode) ? leftCode : rightCode;
    const int high = (leftCode > rightCode) ? leftCode : rightCode;
    if (low <= 0 || (low % 2) == 0 || high != low + 1)
        return false;

    const size_t axisIndex = static_cast<size_t>((low - 1) / 2);
    if (axisIndex >= sizeof(axes) / sizeof(axes[0]))
        return false;

    offsetOut = axes[axisIndex].offset;
    nameOut = axes[axisIndex].name;
    return true;
}

static bool LoadSteeringBinding()
{
    const std::string iniPath = GamePath("Controller.ini");
    std::ifstream file(iniPath.c_str(), std::ios::in | std::ios::binary);
    if (!file)
    {
        Log("Controller.ini not found: %s; steering scaling disabled", iniPath.c_str());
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
        Log("Controller.ini steering assignments could not be parsed: left=[%s] right=[%s]",
            steerLeft.c_str(), steerRight.c_str());
        g_steerBindingValid.store(false);
        return false;
    }

    if (leftJoy != rightJoy || leftJoy == 0)
    {
        Log("Controller.ini steering device mismatch/keyboard: left=(%d,%d) right=(%d,%d); scaling disabled",
            leftJoy, leftCode, rightJoy, rightCode);
        g_steerBindingValid.store(false);
        return false;
    }

    DWORD axisOffset = 0;
    const char *axisName = nullptr;
    if (!ResolveSteeringAxis(leftCode, rightCode, axisOffset, axisName))
    {
        Log("Controller.ini steering codes are not an opposite-direction axis pair: left=(%d,%d) right=(%d,%d); scaling disabled",
            leftJoy, leftCode, rightJoy, rightCode);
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

    Log("Steering binding: Controller.ini JOY%d leftCode=%d rightCode=%d axis=%s offset=%lu; expecting game-controller enumeration item %d",
        leftJoy, leftCode, rightCode, axisName,
        static_cast<unsigned long>(axisOffset), leftJoy - 1);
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

static void Log(const char *fmt, ...)
{
    std::lock_guard<std::mutex> lock(g_logFileMtx);
    FILE *f = fopen(Path("dor_scaler.log").c_str(), "a");
    if (!f)
        return;
    va_list a;
    va_start(a, fmt);
    vfprintf(f, fmt, a);
    va_end(a);
    fputc('\n', f);
    fclose(f);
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
    const HRESULT rangeHr = p->GetProperty(DIPROP_RANGE, &r.diph);
    if (FAILED(rangeHr))
    {
        if (!g_steerRangeProbeLogged.exchange(true))
        {
            Log("Steering target found, but DIPROP_RANGE failed: axisOffset=%lu hr=%08lX",
                static_cast<unsigned long>(g_steerAxisOffset.load()),
                static_cast<unsigned long>(rangeHr));
        }
        return false;
    }

    lo = r.lMin;
    hi = r.lMax;
    if (!g_steerRangeProbeLogged.exchange(true))
    {
        Log("Steering axis confirmed: offset=%lu range=[%ld,%ld]",
            static_cast<unsigned long>(g_steerAxisOffset.load()), lo, hi);
    }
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

static bool ReadGameDoR(int &dor, uintptr_t &addressOut, uintptr_t &moduleBaseOut)
{
    HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe)
        return false;

    const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(exe);
    const uintptr_t address = moduleBase + kCarDoRRva;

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

    // Reject uninitialized/invalid values rather than applying a dangerous scale.
    if (value < kMinPlausibleDoR || value > kMaxPlausibleDoR)
        return false;

    dor = value;
    addressOut = address;
    moduleBaseOut = moduleBase;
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
    uintptr_t address = 0;
    uintptr_t moduleBase = 0;
    if (!ReadGameDoR(dor, address, moduleBase))
    {
        // Fail closed: do not continue applying the previous car's scale.
        g_currentDor.store(0);
        g_scale.store(1.0f);
        if (!g_readErrorLogged.exchange(true))
        {
            Log("DoR memory read failed: AMS.exe+0x%llX; scaling disabled until a valid value is found",
                static_cast<unsigned long long>(kCarDoRRva));
        }
        return;
    }
    g_readErrorLogged.store(false);

    const int range = g_range.load();
    if (range <= 0)
    {
        g_currentDor.store(dor);
        g_scale.store(1.0f);
        return;
    }

    const float scale = static_cast<float>(range) / static_cast<float>(dor);
    const int previousDor = g_currentDor.exchange(dor);
    g_scale.store(scale);

    std::string cls;
    std::string name;
    {
        std::lock_guard<std::mutex> lock(g_carMtx);
        cls = g_carClass;
        name = g_carName;
    }

    const std::string key = cls + "|" + name + "|" + std::to_string(dor) + "|" +
                            std::to_string(range);
    bool shouldLog = (previousDor != dor);
    {
        std::lock_guard<std::mutex> lock(g_logStateMtx);
        if (key != g_lastLogKey)
        {
            g_lastLogKey = key;
            shouldLog = true;
        }
    }

    if (shouldLog)
    {
        Log("class=[%s] name=[%s] DoR=%d range=%d scale=%.3f source=AMS.exe+0x%llX moduleBase=%p address=%p",
            cls.c_str(), name.c_str(), dor, range, scale,
            static_cast<unsigned long long>(kCarDoRRva),
            reinterpret_cast<void *>(moduleBase), reinterpret_cast<void *>(address));
    }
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
        else
        {
            static std::atomic<bool> once{false};
            if (!once.exchange(true))
                Log("unsupported state size: %lu", cb);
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

static void GuidToText(REFGUID guid, char *out, size_t size)
{
    sprintf_s(out, size,
              "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
              (unsigned long)guid.Data1,
              guid.Data2,
              guid.Data3,
              guid.Data4[0], guid.Data4[1],
              guid.Data4[2], guid.Data4[3],
              guid.Data4[4], guid.Data4[5],
              guid.Data4[6], guid.Data4[7]);
}

static BOOL CALLBACK LogEnumCallback(
    LPCDIDEVICEINSTANCE device,
    LPVOID context)
{
    auto *ctx = static_cast<EnumLogContext *>(context);

    if (!device)
        return DIENUM_STOP;

    char instanceGuid[40] = {};
    char productGuid[40] = {};

    char instanceName[MAX_PATH] = {};
    char productName[MAX_PATH] = {};

    GuidToText(
        device->guidInstance,
        instanceGuid,
        sizeof(instanceGuid));

    GuidToText(
        device->guidProduct,
        productGuid,
        sizeof(productGuid));

    DeviceNameToLog(
        device->tszInstanceName,
        instanceName,
        sizeof(instanceName));

    DeviceNameToLog(
        device->tszProductName,
        productName,
        sizeof(productName));

    unsigned index = ctx->index++;

    // JOY1 is the first device returned by EnumDevices(DI8DEVCLASS_GAMECTRL).
    if (ctx->devType == DI8DEVCLASS_GAMECTRL &&
        g_steerBindingValid.load())
    {
        bool selected = false;
        int configuredJoy = 0;
        {
            std::lock_guard<std::mutex> lock(g_steerConfigMtx);
            configuredJoy = g_steerJoyNumber;
            if (static_cast<int>(index + 1) == configuredJoy)
            {
                const bool guidChanged =
                    !g_steerGuidValid || !IsEqualGUID(g_steerGuid, device->guidInstance);
                g_steerGuid = device->guidInstance;
                g_steerGuidValid = true;
                if (guidChanged)
                    g_steerRangeProbeLogged.store(false);
                selected = true;
            }
        }

        if (selected)
        {
            Log("Steering device selected: JOY%d enumerationIndex=%u instance=%s name=[%s]",
                configuredJoy, index, instanceGuid, instanceName);
        }
    }

    Log(
        "EnumDevices ITEM call=%ld index=%u "
        "type=%08lX instance=%s product=%s "
        "instanceName=[%s] productName=[%s]",
        ctx->callId,
        index,
        device->dwDevType,
        instanceGuid,
        productGuid,
        instanceName,
        productName);

    // AMS本来のコールバックを呼ぶ
    BOOL result = ctx->originalCallback(
        device,
        ctx->originalContext);

    return result;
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
            Log("EnumDevices hook already installed vtable=%p",
                vtable);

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
            Log(
                "WARNING: unexpected EnumDevices pointer "
                "vtable=%p current=%p expected=%p",
                vtable,
                currentAddress,
                originalAddress);
        }
    }
    else
    {
        // 新しいVTable
        if (currentAddress == hookAddress)
        {
            Log(
                "ERROR: EnumDevices hook exists "
                "but original is unknown vtable=%p",
                vtable);
        }
        else if (g_enumVtableCount >= MAX_ENUM_VTABLES)
        {
            Log("ERROR: EnumDevices VTable limit reached");
        }
        else
        {
            unsigned index = g_enumVtableCount++;

            g_enumVtables[index].vtable = vtable;
            g_enumVtables[index].original =
                reinterpret_cast<EnumDevicesFn>(currentAddress);

            Log(
                "EnumDevices original saved "
                "vtable=%p original=%p index=%u",
                vtable,
                currentAddress,
                index);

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
    void **vtable =
        *reinterpret_cast<void ***>(self);

    EnumDevicesFn original =
        FindEnumOriginal(vtable);

    if (!original)
    {
        Log(
            "ERROR: EnumDevices original not found "
            "self=%p vtable=%p",
            self,
            vtable);

        return E_FAIL;
    }

    LONG callId =
        InterlockedIncrement(&g_enumCallId);

    Log(
        "EnumDevices BEGIN call=%ld "
        "self=%p vtable=%p type=%08lX flags=%08lX",
        callId,
        self,
        vtable,
        devType,
        flags);

    HRESULT hr;

    if (callback)
    {
        if (devType == DI8DEVCLASS_GAMECTRL && g_steerBindingValid.load())
            ClearSelectedSteerGuid();

        EnumLogContext ctx = {
            callback,
            context,
            callId,
            0,
            devType};

        hr = original(
            self,
            devType,
            LogEnumCallback,
            &ctx,
            flags);

        if (devType == DI8DEVCLASS_GAMECTRL && g_steerBindingValid.load())
        {
            bool selected = false;
            int configuredJoy = 0;
            {
                std::lock_guard<std::mutex> lock(g_steerConfigMtx);
                selected = g_steerGuidValid;
                configuredJoy = g_steerJoyNumber;
            }
            if (!selected)
                Log("WARNING: Controller.ini JOY%d was not present in this game-controller enumeration (count=%u)",
                    configuredJoy, ctx.index);
        }

        Log(
            "EnumDevices END call=%ld count=%u hr=%08lX",
            callId,
            ctx.index,
            static_cast<unsigned long>(hr));
    }
    else
    {
        hr = original(
            self,
            devType,
            nullptr,
            context,
            flags);

        Log(
            "EnumDevices END call=%ld count=0 hr=%08lX",
            callId,
            static_cast<unsigned long>(hr));
    }

    return hr;
}

static HRESULT __stdcall HookCreate(void *di, REFGUID rguid, void **out, LPUNKNOWN unk)
{
    auto original = reinterpret_cast<Create_t>(Orig(di, 3));
    if (!original)
        return E_FAIL;
    char guid[40];
    GuidToText(rguid, guid, sizeof(guid));

    Log("CreateDevice BEGIN guid=%s", guid);

    HRESULT hr = original(di, rguid, out, unk);

    Log("CreateDevice END guid=%s hr=%08lX", guid, (unsigned long)hr);

    if (SUCCEEDED(hr) && out && *out)
    {
        {
            std::lock_guard<std::mutex> lock(g_deviceGuidMtx);
            g_deviceGuids[*out] = rguid;
        }

        bool currentlySelected = false;
        {
            std::lock_guard<std::mutex> lock(g_steerConfigMtx);
            currentlySelected = g_steerGuidValid && IsEqualGUID(rguid, g_steerGuid);
        }
        if (currentlySelected)
            Log("CreateDevice is configured steering device guid=%s", guid);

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

        Log("proxy loaded; DoR source=AMS.exe+0x%llX",
            static_cast<unsigned long long>(kCarDoRRva));
    }
    return hr;
}

// Called by DorPlugin when the player vehicle information is updated.
// Vehicle identity is retained for logging and to trigger an immediate memory refresh;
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

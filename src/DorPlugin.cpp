// rF1プラグイン(x86)。自車のクラス/車名と走行状態をプロキシに渡す
#include <windows.h>
#include <cstring>
#include <string>
#include "InternalsPlugin.hpp"

class DorPlugin : public InternalsPluginV3
{
    using SetCar_t = void(__cdecl *)(const char *, const char *);
    using SetActive_t = void(__cdecl *)(int);
    SetCar_t setCar = nullptr;
    SetActive_t setActive = nullptr;

    void Connect()
    {
        if (setCar)
            return;
        char p[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, p, MAX_PATH); // AMS.exe
        std::string s(p);
        s = s.substr(0, s.find_last_of('\\') + 1) + "dinput8.dll";
        HMODULE m = GetModuleHandleA(s.c_str()); // フルパスでプロキシ側を指定
        if (!m)
            return;
        setCar = reinterpret_cast<SetCar_t>(GetProcAddress(m, "DorSetCar"));
        setActive = reinterpret_cast<SetActive_t>(GetProcAddress(m, "DorSetActive"));
    }

public:
    // PluginObject 基本インターフェース
    void Destroy() override
    {
        Shutdown();
    }
    PluginObjectInfo *GetInfo() override;
    unsigned int GetPropertyCount() const override
    {
        return 0;
    }
    PluginObjectProperty *GetProperty(const char *) override
    {
        return nullptr;
    }
    PluginObjectProperty *GetProperty(const unsigned int) override
    {
        return nullptr;
    }
    void Startup() override { Connect(); }
    void EnterRealtime() override
    {
        Connect();
        if (setActive)
            setActive(1);
    }
    void ExitRealtime() override
    {
        if (setActive)
            setActive(0);
    }
    bool WantsScoringUpdates() override { return true; }
    void UpdateScoring(const ScoringInfoV2 &info) override
    {
        Connect();
        for (long i = 0; i < info.mNumVehicles; ++i)
        {
            const VehicleScoringInfoV2 &v = info.mVehicle[i];
            if (v.mIsPlayer)
            {
                if (setCar)
                    setCar(v.mVehicleClass, v.mVehicleName);
                break;
            }
        }
    }
};

class DorPluginInfo : public PluginObjectInfo
{
public:
    const char *GetName() const override
    {
        return "DorScaler";
    }

    const char *GetFullName() const override
    {
        return "AMS1 DoR Scaler";
    }

    const char *GetDesc() const override
    {
        return "rFactor 1 steering range scaler";
    }

    const unsigned GetType() const override
    {
        return PO_INTERNALS;
    }

    const char *GetSubType() const override
    {
        return "Internals";
    }

    const unsigned GetVersion() const override
    {
        return 3;
    }

    void *Create() const override
    {
        return new DorPlugin();
    }
};

static DorPluginInfo g_dorPluginInfo;

PluginObjectInfo *DorPlugin::GetInfo()
{
    return &g_dorPluginInfo;
}

// rFactor 1 plugin exports
extern "C" __declspec(dllexport)
const char *__cdecl
GetPluginName()
{
    return "DorScaler";
}

extern "C" __declspec(dllexport) unsigned __cdecl GetPluginVersion()
{
    return 3;
}

extern "C" __declspec(dllexport) unsigned __cdecl GetPluginObjectCount()
{
    return 1;
}

extern "C" __declspec(dllexport)
PluginObjectInfo *__cdecl
GetPluginObjectInfo(const unsigned index)
{
    return index == 0 ? &g_dorPluginInfo : nullptr;
}
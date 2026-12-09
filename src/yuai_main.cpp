#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cmath>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <chrono>

#include "MinHook.h"
#include "audio_player.h"
#include "resource.h"

static HMODULE g_SelfModule = nullptr;

// ============================================================================
// 1. Logging & Optional INI Configuration
// ============================================================================
struct ModConfig {
    std::wstring musicFile = L"low_alcohol_bgm.mp3";
    float volume = 0.5623413f;         // -5.0 dB relative to original track
    float fadeInSeconds = 1.5f;
    float fadeOutSeconds = 1.5f;
    float minRemainingPercent = 0.01f; // > 1%
    float maxRemainingPercent = 0.30f; // < 30%
    int32_t minRemainingAbsolute = 0;  // > 0
    bool muteGameBgm = true;
    bool syncGamePause = true;
    bool enableLog = false;            // Off by default (set EnableLog=1 in ini to debug)
};

static ModConfig g_Config;
static std::wstring g_ModDir;
static std::wstring g_ConfigDir;
static std::mutex g_LogMutex;
static FILE* g_LogFile = nullptr;

static void LogMsg(const char* fmt, ...) {
    if (!g_Config.enableLog) return;
    std::lock_guard<std::mutex> lock(g_LogMutex);
    if (!g_LogFile) {
        std::wstring logPath = g_ConfigDir + L"\\yuai_bgm.log";
        _wfopen_s(&g_LogFile, logPath.c_str(), L"w");
        if (!g_LogFile) return;
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    std::fprintf(g_LogFile, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list args;
    va_start(args, fmt);
    std::vfprintf(g_LogFile, fmt, args);
    va_end(args);
    std::fprintf(g_LogFile, "\n");
    std::fflush(g_LogFile);
}

static std::wstring GetModuleDirectory(HMODULE mod) {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(mod, buf, MAX_PATH);
    std::wstring full(buf);
    size_t pos = full.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : full.substr(0, pos);
}

static std::wstring FindOptionalIniPath() {
    const std::wstring candidates[] = {
        g_ModDir + L"\\yuai.ini",
        g_ModDir + L"\\low_alcohol_bgm.ini",
        GetModuleDirectory(nullptr) + L"\\yuai.ini",
        GetModuleDirectory(nullptr) + L"\\low_alcohol_bgm.ini",
    };
    for (const auto& path : candidates) {
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return path;
        }
    }
    return L"";
}

static float ReadIniFloat(const wchar_t* section, const wchar_t* key, float defVal, const std::wstring& iniPath) {
    wchar_t buf[64]{};
    GetPrivateProfileStringW(section, key, L"", buf, 64, iniPath.c_str());
    if (buf[0] == L'\0') return defVal;
    wchar_t* endPtr = nullptr;
    float v = std::wcstof(buf, &endPtr);
    return (endPtr != buf) ? v : defVal;
}

static void LoadConfig() {
    g_ConfigDir = g_ModDir;
    std::wstring iniPath = FindOptionalIniPath();
    if (iniPath.empty()) {
        return; // Standalone mode: use built-in defaults (-5 dB, 1% < X < 30%, 1.5s fade)
    }
    size_t pos = iniPath.find_last_of(L"\\/");
    if (pos != std::wstring::npos) {
        g_ConfigDir = iniPath.substr(0, pos);
    }

    wchar_t musicBuf[MAX_PATH]{};
    GetPrivateProfileStringW(L"General", L"MusicFile", L"low_alcohol_bgm.mp3", musicBuf, MAX_PATH, iniPath.c_str());
    g_Config.musicFile = musicBuf;
    g_Config.volume = ReadIniFloat(L"General", L"Volume", 0.5623413f, iniPath);
    float volDb = ReadIniFloat(L"General", L"VolumeDb", -999.0f, iniPath);
    if (volDb > -100.0f && volDb <= 12.0f) {
        g_Config.volume = std::pow(10.0f, volDb / 20.0f);
    }
    g_Config.fadeInSeconds = ReadIniFloat(L"General", L"FadeInSeconds", 1.5f, iniPath);
    g_Config.fadeOutSeconds = ReadIniFloat(L"General", L"FadeOutSeconds", 1.5f, iniPath);

    g_Config.minRemainingPercent = ReadIniFloat(L"Threshold", L"MinRemainingPercent", 0.01f, iniPath);
    g_Config.maxRemainingPercent = ReadIniFloat(L"Threshold", L"MaxRemainingPercent", 0.30f, iniPath);
    g_Config.minRemainingAbsolute = GetPrivateProfileIntW(L"Threshold", L"MinRemainingAbsolute", 0, iniPath.c_str());

    g_Config.muteGameBgm = GetPrivateProfileIntW(L"Behavior", L"MuteGameBGM", 1, iniPath.c_str()) != 0;
    g_Config.syncGamePause = GetPrivateProfileIntW(L"Behavior", L"SyncGamePause", 1, iniPath.c_str()) != 0;
    g_Config.enableLog = GetPrivateProfileIntW(L"Behavior", L"EnableLog", 0, iniPath.c_str()) != 0;
}

// ============================================================================
// 2. PUKEY_GODDESS_SHOT_TRICK (UE 5.8 CL-58902052) Verified RVAs & Offsets
// ============================================================================
namespace GameRVA {
    constexpr uintptr_t GUObjectArray_Objects             = 0x8916980;
    constexpr uintptr_t GUObjectArray_NumElements         = 0x8916988;

    constexpr uintptr_t FWeakObjectPtr_Get                = 0x1503B20;
    constexpr uintptr_t ABCS_Drinker_Player_StaticClass   = 0x4CE99E0;

    constexpr uintptr_t DrinkerStatus_SetCurrentAlcohol   = 0x4DA8B30;
    constexpr uintptr_t DrinkerStatus_SetAlcoholMax       = 0x4DA8AC0;
    constexpr uintptr_t DrinkerStatus_Bust                = 0x4DA7380;
    constexpr uintptr_t DrinkerStatus_Reset               = 0x4DA89B0;

    constexpr uintptr_t AudioDirector_RefreshBGM          = 0x4D49B90;

    constexpr uintptr_t AudioSubsystem_SetBGM             = 0x4D4D200;
    constexpr uintptr_t AudioSubsystem_SetBGMPaused       = 0x4D4D480;
    constexpr uintptr_t AudioSubsystem_FadeBGMVolume      = 0x4D4D5E0;
    constexpr uintptr_t AudioSubsystem_StopAllBGM         = 0x4D4D890;
}

namespace Offsets {
    constexpr uintptr_t UObject_InternalIndex    = 0x0C;
    constexpr uintptr_t UObject_ClassPrivate     = 0x10;
    constexpr uintptr_t UStruct_SuperStructArray = 0x30;
    constexpr uintptr_t UStruct_SuperStructDepth = 0x38;

    constexpr uintptr_t Comp_OwnerPrivate        = 0xA8;
    constexpr uintptr_t Status_bBusted           = 0x120;
    constexpr uintptr_t Status_AlcoholCurrent    = 0x124;
    constexpr uintptr_t Status_AlcoholMax        = 0x12C;
    constexpr uintptr_t Status_OwnerDrinkerWeak  = 0x1C8;

    constexpr uintptr_t Director_MainGameWeak    = 0x3B0;
    constexpr uintptr_t Director_SearchModeWeak  = 0x3B8;
    constexpr uintptr_t Director_IsActiveVTable  = 0x2E8;
}

static uintptr_t g_Base = 0;

using FnWeakGet          = void* (__fastcall*)(const void* weakPtr);
using FnStaticClass      = void* (__fastcall*)(bool bCanCreateCDO);
using FnSetCurrentAlco   = void  (__fastcall*)(void* self, int32_t newVal, bool bBroadcast);
using FnSetAlcoMax       = void  (__fastcall*)(void* self, int32_t newMax);
using FnVoidSelf         = void  (__fastcall*)(void* self);
using FnSetBGM           = void  (__fastcall*)(void* self, uint8_t layer, void* sound, const void* params, void* requester);
using FnSetBGMPaused     = void  (__fastcall*)(void* self, bool bPaused);
using FnFadeBGMVolume    = void  (__fastcall*)(void* self, float targetVolume, float duration, void* requester);
using FnStopAllBGM       = void  (__fastcall*)(void* self, float fadeOutTime);
using FnDirectorIsActive = bool  (__fastcall*)(void* director);

static FnWeakGet        g_FnWeakGet = nullptr;
static FnStaticClass    g_FnPlayerStaticClass = nullptr;

static FnSetCurrentAlco g_Orig_SetCurrentAlcohol = nullptr;
static FnSetAlcoMax     g_Orig_SetAlcoholMax = nullptr;
static FnVoidSelf       g_Orig_Bust = nullptr;
static FnVoidSelf       g_Orig_Reset = nullptr;
static FnVoidSelf       g_Orig_RefreshBGM = nullptr;
static FnSetBGM         g_Orig_SetBGM = nullptr;
static FnSetBGMPaused   g_Orig_SetBGMPaused = nullptr;
static FnFadeBGMVolume  g_Orig_FadeBGMVolume = nullptr;
static FnStopAllBGM     g_Orig_StopAllBGM = nullptr;

// ============================================================================
// 3. Runtime State & UE Object Safety Helpers
// ============================================================================
static CustomBgmPlayer g_Player;
static std::atomic<void*> g_AudioSubsystem{ nullptr };
static std::atomic<void*> g_PlayerStatusComp{ nullptr };
static std::atomic<void*> g_AudioDirector{ nullptr };

static std::atomic<bool>  g_InMainGame{ false };
static std::atomic<bool>  g_CustomBgmActive{ false };
static std::atomic<bool>  g_GameBgmMutedByMod{ false };
static std::atomic<float> g_SavedGameBgmVolume{ 1.0f };
static thread_local bool  t_InInternalFadeCall = false;

static std::atomic<bool>  g_WatchdogRunning{ false };
static std::thread        g_WatchdogThread;

static bool IsUObjectAlive(void* obj) {
    if (!obj || g_Base == 0) return false;
    __try {
        int32_t idx = *reinterpret_cast<const int32_t*>(reinterpret_cast<uintptr_t>(obj) + Offsets::UObject_InternalIndex);
        int32_t maxElems = *reinterpret_cast<const int32_t*>(g_Base + GameRVA::GUObjectArray_NumElements);
        if (idx < 0 || idx >= maxElems) return false;

        uintptr_t** chunks = *reinterpret_cast<uintptr_t***>(g_Base + GameRVA::GUObjectArray_Objects);
        if (!chunks) return false;
        uintptr_t* chunk = chunks[static_cast<uint32_t>(idx) >> 16];
        if (!chunk) return false;

        const uint32_t lowIdx = static_cast<uint32_t>(idx) & 0xFFFF;
        const int64_t header = *reinterpret_cast<const int64_t*>(reinterpret_cast<uintptr_t>(chunk) + static_cast<size_t>(lowIdx) * 24);
        const int32_t flags = static_cast<int32_t>(header >> 32);
        return (flags & 0x10200000) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool IsPlayerDrinkerActor(void* actor) {
    if (!actor || !g_FnPlayerStaticClass) return false;
    __try {
        void* playerClass = g_FnPlayerStaticClass(false);
        if (!playerClass) return false;

        uintptr_t actorClass = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(actor) + Offsets::UObject_ClassPrivate);
        if (!actorClass) return false;

        uintptr_t targetBase = reinterpret_cast<uintptr_t>(playerClass) + Offsets::UStruct_SuperStructArray;
        int32_t targetDepth = *reinterpret_cast<const int32_t*>(reinterpret_cast<uintptr_t>(playerClass) + Offsets::UStruct_SuperStructDepth);
        int32_t actorDepth  = *reinterpret_cast<const int32_t*>(actorClass + Offsets::UStruct_SuperStructDepth);
        if (targetDepth > actorDepth || targetDepth < 0) return false;

        uintptr_t* actorChain = *reinterpret_cast<uintptr_t**>(actorClass + Offsets::UStruct_SuperStructArray);
        if (!actorChain) return false;
        return actorChain[targetDepth] == targetBase;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool IsPlayerStatusComponent(void* statusComp) {
    if (!statusComp) return false;
    __try {
        if (g_FnWeakGet) {
            void* owner = g_FnWeakGet(reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(statusComp) + Offsets::Status_OwnerDrinkerWeak));
            if (owner && IsPlayerDrinkerActor(owner)) {
                return true;
            }
        }
        void* ownerRaw = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(statusComp) + Offsets::Comp_OwnerPrivate);
        if (ownerRaw && IsPlayerDrinkerActor(ownerRaw)) {
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void CallGameFadeBGMVolumeOnGameThread(void* audioSub, float targetVol, float duration) {
    if (!audioSub || !g_Orig_FadeBGMVolume || !IsUObjectAlive(audioSub)) return;
    t_InInternalFadeCall = true;
    g_Orig_FadeBGMVolume(audioSub, targetVol, duration, nullptr);
    t_InInternalFadeCall = false;
}

static void ActivateCustomBgmOnGameThread(const char* reason) {
    if (!g_CustomBgmActive.exchange(true)) {
        LogMsg("ACTIVATE custom BGM (%s) | fadeIn=%.2fs", reason, g_Config.fadeInSeconds);
        g_Player.SetActive(true);
    }
    if (g_Config.muteGameBgm) {
        void* sub = g_AudioSubsystem.load();
        if (sub && IsUObjectAlive(sub)) {
            if (!g_GameBgmMutedByMod.exchange(true)) {
                LogMsg("Muting game BGM -> 0.0 over %.2fs", g_Config.fadeOutSeconds);
            }
            CallGameFadeBGMVolumeOnGameThread(sub, 0.0f, g_Config.fadeOutSeconds);
        }
    }
}

static void DeactivateCustomBgmOnGameThread(const char* reason, bool restoreGameBgm) {
    if (g_CustomBgmActive.exchange(false)) {
        LogMsg("DEACTIVATE custom BGM (%s) | fadeOut=%.2fs", reason, g_Config.fadeOutSeconds);
        g_Player.SetActive(false);
    }
    if (restoreGameBgm && g_Config.muteGameBgm && g_GameBgmMutedByMod.exchange(false)) {
        void* sub = g_AudioSubsystem.load();
        if (sub && IsUObjectAlive(sub)) {
            float restoreVol = g_SavedGameBgmVolume.load();
            if (restoreVol <= 0.01f) restoreVol = 1.0f;
            LogMsg("Restoring game BGM -> %.2f over %.2fs", restoreVol, g_Config.fadeInSeconds);
            CallGameFadeBGMVolumeOnGameThread(sub, restoreVol, g_Config.fadeInSeconds);
        }
    }
}

static void EvaluatePlayerStatusOnGameThread(void* statusComp, const char* trigger) {
    if (!statusComp || !IsUObjectAlive(statusComp)) return;

    const uintptr_t base = reinterpret_cast<uintptr_t>(statusComp);
    const uint8_t bBusted = *reinterpret_cast<const uint8_t*>(base + Offsets::Status_bBusted);
    const int32_t cur = *reinterpret_cast<const int32_t*>(base + Offsets::Status_AlcoholCurrent);
    const int32_t maxVal = *reinterpret_cast<const int32_t*>(base + Offsets::Status_AlcoholMax);

    if (maxVal <= 0) {
        DeactivateCustomBgmOnGameThread("InvalidMax", true);
        return;
    }

    const int32_t remaining = maxVal - cur;
    const float remainingPct = static_cast<float>(remaining) / static_cast<float>(maxVal);

    if (cur > 0 && !bBusted) {
        g_InMainGame.store(true);
    }

    const bool inRange =
        g_InMainGame.load() &&
        (bBusted == 0) &&
        (remaining > g_Config.minRemainingAbsolute) &&
        (remainingPct > g_Config.minRemainingPercent) &&
        (remainingPct < g_Config.maxRemainingPercent);

    LogMsg("[%s] Player Alcohol: cur=%d max=%d remaining=%d (%.1f%%) busted=%u inMainGame=%d -> inRange=%d",
        trigger, cur, maxVal, remaining, remainingPct * 100.0f,
        static_cast<unsigned>(bBusted), g_InMainGame.load() ? 1 : 0, inRange ? 1 : 0);

    if (inRange) {
        ActivateCustomBgmOnGameThread(trigger);
    } else {
        DeactivateCustomBgmOnGameThread(trigger, true);
    }
}

// ============================================================================
// 4. Hook Detours
// ============================================================================
static void __fastcall Hook_SetCurrentAlcohol(void* self, int32_t newVal, bool bBroadcast) {
    g_Orig_SetCurrentAlcohol(self, newVal, bBroadcast);
    if (IsPlayerStatusComponent(self)) {
        g_PlayerStatusComp.store(self);
        EvaluatePlayerStatusOnGameThread(self, "SetCurrentAlcohol");
    }
}

static void __fastcall Hook_SetAlcoholMax(void* self, int32_t newMax) {
    g_Orig_SetAlcoholMax(self, newMax);
    if (IsPlayerStatusComponent(self)) {
        g_PlayerStatusComp.store(self);
        EvaluatePlayerStatusOnGameThread(self, "SetAlcoholMax");
    }
}

static void __fastcall Hook_Bust(void* self) {
    g_Orig_Bust(self);
    if (IsPlayerStatusComponent(self)) {
        g_PlayerStatusComp.store(self);
        LogMsg("[Bust] Player busted (vomited/died) -> stopping custom BGM");
        DeactivateCustomBgmOnGameThread("PlayerBusted", true);
    }
}

static void __fastcall Hook_Reset(void* self) {
    g_Orig_Reset(self);
    if (IsPlayerStatusComponent(self)) {
        g_PlayerStatusComp.store(self);
        LogMsg("[Reset] Player alcohol status reset");
        DeactivateCustomBgmOnGameThread("PlayerReset", true);
    }
}

static bool QueryDirectorActive(void* weakPtr) {
    if (!weakPtr || !g_FnWeakGet) return false;
    __try {
        void* dir = g_FnWeakGet(weakPtr);
        if (!dir) return false;
        uintptr_t vtable = *reinterpret_cast<const uintptr_t*>(dir);
        if (!vtable) return false;
        auto fnIsActive = *reinterpret_cast<FnDirectorIsActive*>(vtable + Offsets::Director_IsActiveVTable);
        if (!fnIsActive) return false;
        return fnIsActive(dir);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void __fastcall Hook_RefreshBGM(void* self) {
    g_AudioDirector.store(self);

    const bool searchActive = QueryDirectorActive(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(self) + Offsets::Director_SearchModeWeak));
    const bool mainGameActive = !searchActive && QueryDirectorActive(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(self) + Offsets::Director_MainGameWeak));

    g_InMainGame.store(mainGameActive);

    g_Orig_RefreshBGM(self);

    if (!mainGameActive) {
        if (g_CustomBgmActive.load() || g_GameBgmMutedByMod.load()) {
            LogMsg("[RefreshBGM] Left MainGame (searchActive=%d) -> stopping custom BGM", searchActive ? 1 : 0);
            DeactivateCustomBgmOnGameThread(searchActive ? "SearchMode" : "NotMainGame", true);
        }
    } else {
        if (g_CustomBgmActive.load() && g_Config.muteGameBgm) {
            void* sub = g_AudioSubsystem.load();
            if (sub && IsUObjectAlive(sub)) {
                CallGameFadeBGMVolumeOnGameThread(sub, 0.0f, 0.1f);
            }
        }
    }
}

static void __fastcall Hook_SetBGM(void* self, uint8_t layer, void* sound, const void* params, void* requester) {
    g_AudioSubsystem.store(self);
    g_Orig_SetBGM(self, layer, sound, params, requester);

    if (!g_CustomBgmActive.load() && g_GameBgmMutedByMod.exchange(false)) {
        float restoreVol = g_SavedGameBgmVolume.load();
        if (restoreVol <= 0.01f) restoreVol = 1.0f;
        LogMsg("[SetBGM] Restoring game BGM volume -> %.2f after map transition", restoreVol);
        CallGameFadeBGMVolumeOnGameThread(self, restoreVol, 0.25f);
    } else if (g_CustomBgmActive.load() && g_Config.muteGameBgm) {
        CallGameFadeBGMVolumeOnGameThread(self, 0.0f, 0.05f);
    }
}

static void __fastcall Hook_SetBGMPaused(void* self, bool bPaused) {
    g_AudioSubsystem.store(self);
    g_Orig_SetBGMPaused(self, bPaused);
    if (g_Config.syncGamePause) {
        g_Player.SetPaused(bPaused);
    }
}

static void __fastcall Hook_FadeBGMVolume(void* self, float targetVolume, float duration, void* requester) {
    g_AudioSubsystem.store(self);
    if (t_InInternalFadeCall) {
        g_Orig_FadeBGMVolume(self, targetVolume, duration, requester);
        return;
    }

    g_SavedGameBgmVolume.store(targetVolume);

    if (g_CustomBgmActive.load() && g_Config.muteGameBgm) {
        LogMsg("[FadeBGMVolume] Suppressed game fade to %.2f while custom BGM active", targetVolume);
        return;
    }

    g_Orig_FadeBGMVolume(self, targetVolume, duration, requester);
}

static void __fastcall Hook_StopAllBGM(void* self, float fadeOutTime) {
    g_AudioSubsystem.store(self);
    if (g_CustomBgmActive.load() || g_GameBgmMutedByMod.load()) {
        LogMsg("[StopAllBGM] Game stopped all BGM (fadeOut=%.2f) -> stopping custom BGM", fadeOutTime);
        DeactivateCustomBgmOnGameThread("StopAllBGM", false);
        g_GameBgmMutedByMod.store(false);
        float restoreVol = g_SavedGameBgmVolume.load();
        if (restoreVol <= 0.01f) restoreVol = 1.0f;
        CallGameFadeBGMVolumeOnGameThread(self, restoreVol, 0.0f);
    }
    g_Orig_StopAllBGM(self, fadeOutTime);
}

// ============================================================================
// 5. Watchdog Thread
// ============================================================================
static void WatchdogLoop() {
    while (g_WatchdogRunning.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!g_CustomBgmActive.load()) {
            continue;
        }

        void* comp = g_PlayerStatusComp.load();
        void* dir = g_AudioDirector.load();

        const bool compAlive = (comp != nullptr) && IsUObjectAlive(comp);
        const bool dirAlive  = (dir == nullptr) || IsUObjectAlive(dir);

        if (!compAlive || !dirAlive) {
            LogMsg("[Watchdog] MainGame objects unloaded (compAlive=%d, dirAlive=%d) -> fading out custom BGM",
                compAlive ? 1 : 0, dirAlive ? 1 : 0);
            g_InMainGame.store(false);
            g_CustomBgmActive.store(false);
            g_Player.SetActive(false);
            g_PlayerStatusComp.store(nullptr);
            g_AudioDirector.store(nullptr);
        }
    }
}

// ============================================================================
// 6. Initialization
// ============================================================================
static bool VerifyExpectedBytes(uintptr_t addr, const uint8_t* expected, size_t len) {
    __try {
        const auto* ptr = reinterpret_cast<const uint8_t*>(addr);
        for (size_t i = 0; i < len; ++i) {
            if (ptr[i] != expected[i]) return false;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool IsTargetGameProcess() {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring name(exePath);
    size_t pos = name.find_last_of(L"\\/");
    if (pos != std::wstring::npos) name = name.substr(pos + 1);
    return _wcsicmp(name.c_str(), L"PUKEY_GODDESS_SHOT_TRICK-Win64-Shipping.exe") == 0;
}

static DWORD WINAPI ModInitThread(LPVOID) {
    if (!IsTargetGameProcess()) {
        return 0;
    }

    g_ModDir = GetModuleDirectory(g_SelfModule);
    LoadConfig();
    LogMsg("=== yuai.asi (PUKEY GODDESS SHOT TRICK Low-Alcohol BGM Mod) Starting ===");

    g_Base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!g_Base) {
        LogMsg("ERROR: Failed to get main module base.");
        return 0;
    }

    const uint8_t expectSetBGM[]  = { 0x48, 0x89, 0x5C, 0x24, 0x20, 0x57, 0x48, 0x83, 0xEC, 0x60 };
    const uint8_t expectBust[]    = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18 };
    const uint8_t expectFadeVol[] = { 0x48, 0x8B, 0xC4, 0x53, 0x55, 0x57, 0x41, 0x54 };

    if (!VerifyExpectedBytes(g_Base + GameRVA::AudioSubsystem_SetBGM, expectSetBGM, sizeof(expectSetBGM)) ||
        !VerifyExpectedBytes(g_Base + GameRVA::DrinkerStatus_Bust, expectBust, sizeof(expectBust)) ||
        !VerifyExpectedBytes(g_Base + GameRVA::AudioSubsystem_FadeBGMVolume, expectFadeVol, sizeof(expectFadeVol))) {
        LogMsg("ERROR: Binary prologue mismatch! Game may have updated; aborting hooks safely.");
        return 0;
    }

    std::wstring musicPath = g_Config.musicFile;
    if (musicPath.size() < 2 || musicPath[1] != L':') {
        musicPath = g_ConfigDir + L"\\" + musicPath;
    }

    bool audioReady = false;
    if (GetFileAttributesW(musicPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        audioReady = g_Player.InitializeFromFile(musicPath, g_Config.volume, g_Config.fadeInSeconds, g_Config.fadeOutSeconds);
        LogMsg("Loaded external audio file: %s", audioReady ? "OK" : "FAILED");
    } else {
        HRSRC hRes = FindResourceW(g_SelfModule, MAKEINTRESOURCEW(IDR_EMBEDDED_BGM), RT_RCDATA);
        if (hRes) {
            HGLOBAL hData = LoadResource(g_SelfModule, hRes);
            DWORD resSize = SizeofResource(g_SelfModule, hRes);
            void* pData = hData ? LockResource(hData) : nullptr;
            if (pData && resSize > 0) {
                audioReady = g_Player.InitializeFromMemory(pData, static_cast<size_t>(resSize), g_Config.volume, g_Config.fadeInSeconds, g_Config.fadeOutSeconds);
                LogMsg("Loaded embedded BGM resource (%lu bytes): %s", static_cast<unsigned long>(resSize), audioReady ? "OK" : "FAILED");
            }
        }
        if (!audioReady) {
            LogMsg("ERROR: Failed to initialize embedded BGM resource.");
        }
    }

    if (audioReady) {
        LogMsg("Audio player ready | Vol=%.3f (-5dB default) FadeIn=%.2fs FadeOut=%.2fs Range=(%.1f%%, %.1f%%)",
            g_Config.volume, g_Config.fadeInSeconds, g_Config.fadeOutSeconds,
            g_Config.minRemainingPercent * 100.0f, g_Config.maxRemainingPercent * 100.0f);
    }

    g_FnWeakGet = reinterpret_cast<FnWeakGet>(g_Base + GameRVA::FWeakObjectPtr_Get);
    g_FnPlayerStaticClass = reinterpret_cast<FnStaticClass>(g_Base + GameRVA::ABCS_Drinker_Player_StaticClass);

    if (MH_Initialize() != MH_OK) {
        LogMsg("ERROR: MH_Initialize failed.");
        return 0;
    }

    auto installHook = [](const char* name, uintptr_t rva, void* detour, void** orig) -> bool {
        void* target = reinterpret_cast<void*>(g_Base + rva);
        MH_STATUS st = MH_CreateHook(target, detour, orig);
        if (st != MH_OK) {
            LogMsg("ERROR: MH_CreateHook(%s @ +0x%llX) failed: %d", name, static_cast<unsigned long long>(rva), st);
            return false;
        }
        return true;
    };

    bool ok = true;
    ok &= installHook("SetCurrentAlcohol", GameRVA::DrinkerStatus_SetCurrentAlcohol, &Hook_SetCurrentAlcohol, reinterpret_cast<void**>(&g_Orig_SetCurrentAlcohol));
    ok &= installHook("SetAlcoholMax",     GameRVA::DrinkerStatus_SetAlcoholMax,     &Hook_SetAlcoholMax,     reinterpret_cast<void**>(&g_Orig_SetAlcoholMax));
    ok &= installHook("Bust",              GameRVA::DrinkerStatus_Bust,              &Hook_Bust,              reinterpret_cast<void**>(&g_Orig_Bust));
    ok &= installHook("Reset",             GameRVA::DrinkerStatus_Reset,             &Hook_Reset,             reinterpret_cast<void**>(&g_Orig_Reset));
    ok &= installHook("RefreshBGM",        GameRVA::AudioDirector_RefreshBGM,        &Hook_RefreshBGM,        reinterpret_cast<void**>(&g_Orig_RefreshBGM));
    ok &= installHook("SetBGM",            GameRVA::AudioSubsystem_SetBGM,           &Hook_SetBGM,            reinterpret_cast<void**>(&g_Orig_SetBGM));
    ok &= installHook("SetBGMPaused",      GameRVA::AudioSubsystem_SetBGMPaused,     &Hook_SetBGMPaused,      reinterpret_cast<void**>(&g_Orig_SetBGMPaused));
    ok &= installHook("FadeBGMVolume",     GameRVA::AudioSubsystem_FadeBGMVolume,    &Hook_FadeBGMVolume,     reinterpret_cast<void**>(&g_Orig_FadeBGMVolume));
    ok &= installHook("StopAllBGM",        GameRVA::AudioSubsystem_StopAllBGM,       &Hook_StopAllBGM,        reinterpret_cast<void**>(&g_Orig_StopAllBGM));

    if (ok && MH_EnableHook(MH_ALL_HOOKS) == MH_OK) {
        LogMsg("All 9 hooks enabled successfully!");
        g_WatchdogRunning.store(true);
        g_WatchdogThread = std::thread(WatchdogLoop);
    } else {
        LogMsg("ERROR: Failed to enable hooks.");
    }

    return 0;
}

static void ShutdownMod() {
    g_WatchdogRunning.store(false);
    if (g_WatchdogThread.joinable()) {
        g_WatchdogThread.join();
    }
    g_Player.Shutdown();
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    std::lock_guard<std::mutex> lock(g_LogMutex);
    if (g_LogFile) {
        std::fclose(g_LogFile);
        g_LogFile = nullptr;
    }
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        g_SelfModule = hModule;
        DisableThreadLibraryCalls(hModule);
        HANDLE hThread = CreateThread(nullptr, 0, ModInitThread, nullptr, 0, nullptr);
        if (hThread) {
            CloseHandle(hThread);
        }
    } else if (ul_reason_for_call == DLL_PROCESS_DETACH) {
        if (lpReserved == nullptr) {
            ShutdownMod();
        } else {
            g_WatchdogRunning.store(false);
            g_Player.SetActive(false);
        }
    }
    return TRUE;
}

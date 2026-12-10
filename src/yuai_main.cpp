#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "MinHook.h"
#include "audio_player.h"
#include "mod_config.h"
#include "overlay_ui.h"
#include "resource.h"

static HMODULE g_SelfModule = nullptr;

// ============================================================================
// 1. Settings & Logging
// ============================================================================
static std::mutex g_SettingsMutex;
static ModSettings g_Settings;
static std::wstring g_ModDir;
static std::wstring g_IniPath;

static std::mutex g_LogMutex;
static FILE* g_LogFile = nullptr;

static void LogMsg(const char* fmt, ...) {
    bool enabled = false;
    {
        std::lock_guard<std::mutex> lock(g_SettingsMutex);
        enabled = g_Settings.enableLog;
    }
    if (!enabled) return;

    std::lock_guard<std::mutex> lock(g_LogMutex);
    if (!g_LogFile) {
        std::wstring logPath = g_ModDir + L"\\yuai_bgm.log";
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

static std::wstring ResolveIniPath() {
    const std::wstring candidates[] = {
        g_ModDir + L"\\yuai.ini",
        GetModuleDirectory(nullptr) + L"\\yuai.ini",
    };
    for (const auto& p : candidates) {
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return p;
        }
    }
    return g_ModDir + L"\\yuai.ini";
}

// ============================================================================
// 2. PUKEY_GODDESS_SHOT_TRICK (UE 5.8 CL-58902052) Verified RVAs & Offsets
// ============================================================================
namespace GameRVA {
    // Globals
    constexpr uintptr_t GUObjectArray_Objects             = 0x8916980;
    constexpr uintptr_t GUObjectArray_NumElements         = 0x8916988;

    // Engine Helpers
    constexpr uintptr_t IFileManager_Get                  = 0x11B0620;
    constexpr uintptr_t FWeakObjectPtr_Get                = 0x1503B20;
    constexpr uintptr_t ABCS_Drinker_Player_StaticClass   = 0x4CE99E0;

    // UBCS_DrinkerStatusComponent
    constexpr uintptr_t DrinkerStatus_ConsumeDrinks       = 0x4DA7670; // Inlines SetCurrentAlcohol & Bust!
    constexpr uintptr_t DrinkerStatus_SetCurrentAlcohol   = 0x4DA8B30;
    constexpr uintptr_t DrinkerStatus_SetAlcoholMax       = 0x4DA8AC0;
    constexpr uintptr_t DrinkerStatus_Bust                = 0x4DA7380;
    constexpr uintptr_t DrinkerStatus_Reset               = 0x4DA89B0;

    // UBCS_AudioDirector_MainGame
    constexpr uintptr_t AudioDirector_RefreshBGM          = 0x4D49B90;

    // UBCS_AudioSubsystem
    constexpr uintptr_t AudioSubsystem_ClearBGM           = 0x4D4AB70;
    constexpr uintptr_t AudioSubsystem_SetBGM             = 0x4D4D200;
    constexpr uintptr_t AudioSubsystem_SetBGMPaused       = 0x4D4D480;
    constexpr uintptr_t AudioSubsystem_FadeBGMVolume      = 0x4D4D5E0;
    constexpr uintptr_t AudioSubsystem_StopAllBGM         = 0x4D4D890;

    // UBCS_UserSettingsSubsystem & UBCS_SettingMenuWidget
    constexpr uintptr_t UserSettings_ApplySoundVolumes    = 0x4DBA7E0;
    constexpr uintptr_t SettingMenu_Decide                = 0x4E74410;
    constexpr uintptr_t SettingMenu_GetCurrentTab         = 0x4E745F0;
    constexpr uintptr_t SettingMenu_ResetCurrentTab       = 0x4E77600;
}

namespace Offsets {
    // UObject
    constexpr uintptr_t UObject_InternalIndex             = 0x0C;
    constexpr uintptr_t UObject_ClassPrivate              = 0x10;
    constexpr uintptr_t UStruct_SuperStructArray          = 0x30;
    constexpr uintptr_t UStruct_SuperStructDepth          = 0x38;

    // UBCS_DrinkerStatusComponent
    constexpr uintptr_t Comp_OwnerPrivate                 = 0xA8;
    constexpr uintptr_t Status_bBusted                    = 0x120;
    constexpr uintptr_t Status_AlcoholCurrent             = 0x124;
    constexpr uintptr_t Status_AlcoholMax                 = 0x12C;
    constexpr uintptr_t Status_OwnerDrinkerWeak           = 0x1C8;

    // UBCS_AudioDirector_MainGame (verified in 0x144D49B90..0x144D49E50 & 0x144DA75A0)
    constexpr uintptr_t Director_MainGameWeak             = 0x3B0;
    constexpr uintptr_t Director_SearchModeWeak           = 0x3B8;
    constexpr uintptr_t Director_IsBattleBgmPlaying       = 0x3E0; // 1 = active battle BGM, 0 = SearchMode/lobby/none
    constexpr uintptr_t Director_IsActiveVTable           = 0x2E8;
    constexpr uintptr_t MainGameDir_DrinkerSlot0          = 0xB0;  // ABCS_Drinker_Player* (YOU)
    constexpr uintptr_t MainGameDir_DrinkerSlot1          = 0xB8;  // Opponent Drinker* (FEMME)
    constexpr uintptr_t Drinker_StatusComp                = 0x340; // UBCS_DrinkerStatusComponent*

    // UBCS_AudioSubsystem (verified in SetBGM 0x144D4D200, ClearBGM 0x144D4AB70, StopAllBGM 0x144D4D890)
    constexpr uintptr_t AudioSubsystem_BaseBgm            = 0x48;  // EBCS_BGMLayer::Base (0) USoundBase*
    constexpr uintptr_t AudioSubsystem_EventBgm           = 0x68;  // EBCS_BGMLayer::Event (1) override USoundBase*

    // UBCS_UserSettingsSubsystem
    constexpr uintptr_t UserSettings_SoundVolumes         = 0x58; // {int32 Master, int32 BGM, int32 SE, int32 Voice}
    constexpr uintptr_t UserSettings_ActiveSettingMenu    = 0x78; // FWeakObjectPtr<UBCS_SettingMenuWidget>

    // UBCS_SettingMenuWidget
    constexpr uintptr_t SettingMenu_ConfirmDialog         = 0x418;
    constexpr uintptr_t SettingMenu_TabSwitcher           = 0x430;
    constexpr uintptr_t SettingMenu_bIsClosing            = 0x638;

    // UWidgetSwitcher (verified in 0x143DCB080)
    constexpr uintptr_t WidgetSwitcher_ActiveIndex        = 0x190;
    constexpr uintptr_t WidgetSwitcher_SlatePtr           = 0x198;
    constexpr uintptr_t SWidgetSwitcher_ActiveIndex       = 0x1D8;

    // IFileManager / FArchive vtable offsets (verified in 0x1412B0150..0x1412B0630)
    constexpr uintptr_t FileManager_CreateFileReaderVtbl  = 0x18;
    constexpr uintptr_t Archive_DestructorVtbl            = 0x00;
    constexpr uintptr_t Archive_TotalSizeVtbl             = 0x30;
    constexpr uintptr_t Archive_SerializeVtbl             = 0x178;
    constexpr uintptr_t Archive_CloseVtbl                 = 0x200;
    constexpr uintptr_t Archive_IsErrorByte               = 0x29; // bit 1 (0x02)
}

static uintptr_t g_Base = 0;

using FnGetFileManager   = void*   (__fastcall*)();
using FnWeakGet          = void*   (__fastcall*)(const void* weakPtr);
using FnStaticClass      = void*   (__fastcall*)(bool bCanCreateCDO);
using FnConsumeDrinks    = bool    (__fastcall*)(void* self, const void* arg2, void* arg3, bool arg4);
using FnSetCurrentAlco   = void    (__fastcall*)(void* self, int32_t newVal, bool bBroadcast);
using FnSetAlcoMax       = void    (__fastcall*)(void* self, int32_t newMax);
using FnVoidSelf         = void    (__fastcall*)(void* self);
using FnClearBGM         = void    (__fastcall*)(void* self, uint8_t layer, float fadeOutTime, void* requester);
using FnSetBGM           = void    (__fastcall*)(void* self, uint8_t layer, void* sound, const void* params, void* requester);
using FnSetBGMPaused     = void    (__fastcall*)(void* self, bool bPaused);
using FnFadeBGMVolume    = void    (__fastcall*)(void* self, float targetVolume, float duration, void* requester);
using FnStopAllBGM       = void    (__fastcall*)(void* self, float fadeOutTime);
using FnApplySoundVols   = void    (__fastcall*)(void* self, const int32_t* volumes4);
using FnGetCurrentTab    = uint8_t (__fastcall*)(void* settingMenu);
using FnDirectorIsActive = bool    (__fastcall*)(void* director);

static FnGetFileManager g_FnGetFileManager = nullptr;
static FnWeakGet        g_FnWeakGet = nullptr;
static FnStaticClass    g_FnPlayerStaticClass = nullptr;
static FnGetCurrentTab  g_FnGetCurrentTab = nullptr;

static FnConsumeDrinks  g_Orig_ConsumeDrinks = nullptr;
static FnSetCurrentAlco g_Orig_SetCurrentAlcohol = nullptr;
static FnSetAlcoMax     g_Orig_SetAlcoholMax = nullptr;
static FnVoidSelf       g_Orig_Bust = nullptr;
static FnVoidSelf       g_Orig_Reset = nullptr;
static FnVoidSelf       g_Orig_RefreshBGM = nullptr;
static FnClearBGM       g_Orig_ClearBGM = nullptr;
static FnSetBGM         g_Orig_SetBGM = nullptr;
static FnSetBGMPaused   g_Orig_SetBGMPaused = nullptr;
static FnFadeBGMVolume  g_Orig_FadeBGMVolume = nullptr;
static FnStopAllBGM     g_Orig_StopAllBGM = nullptr;
static FnApplySoundVols g_Orig_ApplySoundVolumes = nullptr;
static FnVoidSelf       g_Orig_SettingResetDefaults = nullptr;

// ============================================================================
// 3. Runtime State & UE Safety Helpers
// ============================================================================
static MultiTrackBgmPlayer g_Player;
static std::atomic<void*> g_AudioSubsystem{ nullptr };
static std::atomic<void*> g_PlayerStatusComp{ nullptr };
static std::atomic<void*> g_OpponentStatusComp{ nullptr };
static std::atomic<void*> g_AudioDirector{ nullptr };
static std::atomic<void*> g_UserSettingsSub{ nullptr };

static std::atomic<bool>  g_InMainGame{ false };
static std::atomic<int>   g_ActiveSlot{ -1 };
static std::atomic<bool>  g_GameBgmMutedByMod{ false };
static std::atomic<float> g_SavedGameBgmVolume{ 1.0f };
static std::atomic<bool>  g_NeedMuteSyncOnGameThread{ false };
static thread_local bool  t_InInternalFadeCall = false;
static thread_local bool  t_InRefreshBGM = false;

static void RequestMuteSyncOnGameThread() {
    g_NeedMuteSyncOnGameThread.store(true);
    OverlayUI::WakeGameThread();
}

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
            if (owner && IsPlayerDrinkerActor(owner)) return true;
        }
        void* ownerRaw = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(statusComp) + Offsets::Comp_OwnerPrivate);
        if (ownerRaw && IsPlayerDrinkerActor(ownerRaw)) return true;
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool IsValidSfntHeaderAt(const uint8_t* p, size_t remain) {
    if (!p || remain < 16) return false;
    auto be16 = [](const uint8_t* b) -> uint16_t { return static_cast<uint16_t>((uint16_t(b[0]) << 8) | b[1]); };
    auto be32 = [](const uint8_t* b) -> uint32_t {
        return (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | uint32_t(b[3]);
    };

    const bool isSfnt =
        (p[0] == 0x00 && p[1] == 0x01 && p[2] == 0x00 && p[3] == 0x00) ||
        (p[0] == 'O'  && p[1] == 'T'  && p[2] == 'T'  && p[3] == 'O')  ||
        (p[0] == 't'  && p[1] == 'r'  && p[2] == 'u'  && p[3] == 'e')  ||
        (p[0] == '1'  && p[1] == 0x00 && p[2] == 0x00 && p[3] == 0x00);

    if (isSfnt) {
        const uint16_t numTables = be16(p + 4);
        return (numTables >= 4 && numTables <= 128 && remain >= 12u + static_cast<size_t>(numTables) * 16u);
    }

    if (p[0] == 't' && p[1] == 't' && p[2] == 'c' && p[3] == 'f') {
        const uint32_t ver = be32(p + 4);
        const uint32_t numFonts = be32(p + 8);
        if ((ver == 0x00010000u || ver == 0x00020000u) && numFonts >= 1 && numFonts <= 64 && remain >= 16u) {
            const uint32_t firstOff = be32(p + 12);
            return (firstOff < remain && IsValidSfntHeaderAt(p + firstOff, remain - firstOff));
        }
    }
    return false;
}

static size_t FindSfntOffsetInBuffer(const std::vector<uint8_t>& buf) {
    if (buf.size() < 64) return std::string::npos;
    if (IsValidSfntHeaderAt(buf.data(), buf.size())) return 0;
    const size_t maxScan = std::min<size_t>(buf.size() - 64, 1024);
    for (size_t off = 1; off <= maxScan; ++off) {
        if (IsValidSfntHeaderAt(buf.data() + off, buf.size() - off)) {
            return off;
        }
    }
    return std::string::npos;
}

static std::mutex g_PakFontCacheMutex;
static std::vector<uint8_t> g_PakFontCache;
static std::atomic<bool> g_PakFontAttempted{ false };

// Reads built-in MiSans-Demibold.ufont directly from the game's mounted PAK using UE5's IFileManager
static bool ReadBuiltInFontFromPakInternal(std::vector<uint8_t>& outBytes) {
    outBytes.clear();
    if (!g_FnGetFileManager) return false;
    __try {
        void* fm = g_FnGetFileManager();
        if (!fm) return false;
        uintptr_t fmVtbl = *reinterpret_cast<const uintptr_t*>(fm);
        if (!fmVtbl) return false;

        using FnCreateReader = void* (__fastcall*)(void* self, const wchar_t* filename, uint32_t flags);
        auto fnCreate = *reinterpret_cast<FnCreateReader*>(fmVtbl + Offsets::FileManager_CreateFileReaderVtbl);
        if (!fnCreate) return false;

        const wchar_t* paths[] = {
            L"../../../PUKEY_GODDESS_SHOT_TRICK/Content/Bacchus/Gameplay/Font/MiSans-Demibold/MiSans-Demibold.ufont",
            L"../../../PUKEY_GODDESS_SHOT_TRICK/Content/Bacchus/Gameplay/Font/MiSans/MiSans-Normal.ufont",
            L"../../../PUKEY_GODDESS_SHOT_TRICK/Content/Bacchus/Gameplay/Font/MiSansTC-Demibold/MiSansTC-Demibold.ufont",
            L"../../../Engine/Content/Slate/Fonts/DroidSansFallback.ufont",
        };

        for (const wchar_t* p : paths) {
            void* ar = fnCreate(fm, p, 0);
            if (!ar) continue;

            uintptr_t arVtbl = *reinterpret_cast<const uintptr_t*>(ar);
            using FnTotalSize = int64_t (__fastcall*)(void* self);
            using FnSerialize = void    (__fastcall*)(void* self, void* buf, int64_t len);
            using FnCloseAr   = bool    (__fastcall*)(void* self);
            using FnDeleteAr  = void    (__fastcall*)(void* self, uint32_t flags);

            auto fnSize  = *reinterpret_cast<FnTotalSize*>(arVtbl + Offsets::Archive_TotalSizeVtbl);
            auto fnSer   = *reinterpret_cast<FnSerialize*>(arVtbl + Offsets::Archive_SerializeVtbl);
            auto fnClose = *reinterpret_cast<FnCloseAr*>(arVtbl + Offsets::Archive_CloseVtbl);
            auto fnDel   = *reinterpret_cast<FnDeleteAr*>(arVtbl + Offsets::Archive_DestructorVtbl);

            int64_t sz = fnSize ? fnSize(ar) : 0;
            bool ok = false;
            if (sz > 1024 && sz < 64 * 1024 * 1024 && fnSer) {
                outBytes.assign(static_cast<size_t>(sz) + 16, 0);
                fnSer(ar, outBytes.data(), sz);
                const bool isErr = ((*reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(ar) + Offsets::Archive_IsErrorByte)) & 0x02) != 0;
                const bool closedOk = fnClose ? fnClose(ar) : true;
                outBytes.resize(static_cast<size_t>(sz));

                if (!isErr && closedOk) {
                    const size_t sfntOff = FindSfntOffsetInBuffer(outBytes);
                    if (sfntOff != std::string::npos) {
                        if (sfntOff > 0) {
                            outBytes.erase(outBytes.begin(), outBytes.begin() + static_cast<ptrdiff_t>(sfntOff));
                        }
                        ok = true;
                        LogMsg("Loaded valid built-in font (%lld bytes, sfntOff=%zu, magic=%02X %02X %02X %02X)",
                               static_cast<long long>(outBytes.size()), sfntOff,
                               outBytes[0], outBytes[1], outBytes[2], outBytes[3]);
                    } else {
                        LogMsg("PAK font candidate rejected (invalid SFNT magic=%02X %02X %02X %02X, size=%lld)",
                               outBytes[0], outBytes[1], outBytes[2], outBytes[3], static_cast<long long>(sz));
                        outBytes.clear();
                    }
                } else {
                    LogMsg("PAK font read failed (isErr=%d, closedOk=%d, size=%lld)",
                           isErr ? 1 : 0, closedOk ? 1 : 0, static_cast<long long>(sz));
                    outBytes.clear();
                }
            }
            if (fnDel) fnDel(ar, 1);
            if (ok) return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outBytes.clear();
        return false;
    }
}

static void TryPreloadPakFontOnGameThread() {
    if (g_PakFontAttempted.exchange(true)) return;
    std::vector<uint8_t> tmp;
    if (ReadBuiltInFontFromPakInternal(tmp) && !tmp.empty()) {
        std::lock_guard<std::mutex> lock(g_PakFontCacheMutex);
        g_PakFontCache = std::move(tmp);
    }
}

static bool ReadBuiltInFontFromPak(std::vector<uint8_t>& outBytes) {
    {
        std::lock_guard<std::mutex> lock(g_PakFontCacheMutex);
        if (!g_PakFontCache.empty()) {
            outBytes = g_PakFontCache;
            return true;
        }
    }
    if (!g_PakFontAttempted.exchange(true)) {
        std::vector<uint8_t> tmp;
        if (ReadBuiltInFontFromPakInternal(tmp) && !tmp.empty()) {
            std::lock_guard<std::mutex> lock(g_PakFontCacheMutex);
            g_PakFontCache = std::move(tmp);
            outBytes = g_PakFontCache;
            return true;
        }
    }
    return false;
}

// Checks whether the game's Sound Settings tab (EBCS_SettingTab::Sound == 1) is currently open
static bool IsSoundSettingsTabVisible() {
    void* userSettings = g_UserSettingsSub.load();
    if (!userSettings || !g_FnWeakGet || !IsUObjectAlive(userSettings)) return false;

    __try {
        void* menu = g_FnWeakGet(reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(userSettings) + Offsets::UserSettings_ActiveSettingMenu));
        if (!menu || !IsUObjectAlive(menu)) return false;

        const uintptr_t mBase = reinterpret_cast<uintptr_t>(menu);
        // Hide while closing
        if (*reinterpret_cast<const uint8_t*>(mBase + Offsets::SettingMenu_bIsClosing) != 0) {
            return false;
        }

        // Hide if ConfirmDialog is visible on top (visibility != Collapsed(2) and != Hidden(1))
        void* confirmDlg = *reinterpret_cast<void**>(mBase + Offsets::SettingMenu_ConfirmDialog);
        if (confirmDlg && IsUObjectAlive(confirmDlg)) {
            uint8_t vis = *reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(confirmDlg) + 0x378);
            if (vis == 0 || vis == 3 || vis == 4) { // Visible / HitTestInvisible / SelfHitTestInvisible
                return false;
            }
        }

        // Read UWidgetSwitcher active index (exact logic from UWidgetSwitcher::GetActiveWidgetIndex)
        void* switcher = *reinterpret_cast<void**>(mBase + Offsets::SettingMenu_TabSwitcher);
        if (!switcher || !IsUObjectAlive(switcher)) return false;

        const uintptr_t sBase = reinterpret_cast<uintptr_t>(switcher);
        void* slatePtr = *reinterpret_cast<void**>(sBase + Offsets::WidgetSwitcher_SlatePtr);
        int32_t tabIdx = slatePtr
            ? *reinterpret_cast<const int32_t*>(reinterpret_cast<uintptr_t>(slatePtr) + Offsets::SWidgetSwitcher_ActiveIndex)
            : *reinterpret_cast<const int32_t*>(sBase + Offsets::WidgetSwitcher_ActiveIndex);

        return (tabIdx == 1); // EBCS_SettingTab::Sound == 1
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ============================================================================
// 4. Three-Tier Slot Selection & Game BGM Coordination
// ============================================================================
static void CallGameFadeBGMVolumeOnGameThread(void* audioSub, float targetVol, float duration) {
    if (!audioSub || !g_Orig_FadeBGMVolume || !IsUObjectAlive(audioSub)) return;
    t_InInternalFadeCall = true;
    g_Orig_FadeBGMVolume(audioSub, targetVol, duration, nullptr);
    t_InInternalFadeCall = false;
}

static int SelectMatchingSlot(float remainingPct, bool bBusted, bool inMainGame, int32_t remainingAbs) {
    ModSettings snap;
    {
        std::lock_guard<std::mutex> lock(g_SettingsMutex);
        snap = g_Settings;
    }

    if (!inMainGame || bBusted || remainingAbs <= 0 || remainingPct <= snap.minRemainingPercent) {
        return -1;
    }

    // Among all enabled threshold tracks (0..2) whose thresholdPercent >= remainingPct*100, choose the lowest threshold (most urgent tier)
    int bestSlot = -1;
    int bestThreshold = 1000;
    for (int i = 0; i < kThresholdTrackCount; ++i) {
        const auto& tr = snap.tracks[i];
        if (!tr.enabled) continue;
        const float threshFrac = static_cast<float>(tr.thresholdPercent) / 100.0f;
        if (remainingPct <= threshFrac + 0.0005f) {
            if (tr.thresholdPercent < bestThreshold) {
                bestThreshold = tr.thresholdPercent;
                bestSlot = i;
            }
        }
    }
    return bestSlot;
}

static void ApplyTargetSlotOnGameThread(int newSlot, const char* reason, bool allowRestoreGameBgm) {
    ModSettings snap;
    {
        std::lock_guard<std::mutex> lock(g_SettingsMutex);
        snap = g_Settings;
    }

    int prevSlot = g_ActiveSlot.exchange(newSlot);
    if (prevSlot != newSlot) {
        LogMsg("[%s] Target BGM slot: %d -> %d", reason, prevSlot, newSlot);
    }
    g_Player.SetTargetSlot(newSlot);

    void* sub = g_AudioSubsystem.load();
    if (!sub || !IsUObjectAlive(sub)) return;

    const bool anyCustomPlaying = (newSlot >= 0) || g_Player.IsDeathTrackActive();
    if (anyCustomPlaying) {
        if (snap.muteGameBgm) {
            g_GameBgmMutedByMod.store(true);
            CallGameFadeBGMVolumeOnGameThread(sub, 0.0f, snap.fadeOutSeconds);
        }
    } else if (allowRestoreGameBgm && g_GameBgmMutedByMod.exchange(false)) {
        float restoreVol = g_SavedGameBgmVolume.load();
        if (restoreVol <= 0.01f) restoreVol = 1.0f;
        CallGameFadeBGMVolumeOnGameThread(sub, restoreVol, snap.fadeInSeconds);
    }
}

static void TriggerDeathBgm(const char* trigger, bool onGameThread) {
    ModSettings snap;
    {
        std::lock_guard<std::mutex> lock(g_SettingsMutex);
        snap = g_Settings;
    }

    g_ActiveSlot.store(-1);
    g_Player.SetTargetSlot(-1);

    const auto& deathCfg = snap.tracks[kDeathTrackIndex];
    if (deathCfg.enabled) {
        const float durSec = static_cast<float>(std::clamp(deathCfg.thresholdPercent, 5, 60));
        LogMsg("[%s] Player died/busted -> starting Death BGM for %.0fs", trigger, durSec);
        g_Player.TriggerDeathTrack(durSec);

        if (snap.muteGameBgm) {
            g_GameBgmMutedByMod.store(true);
            if (onGameThread) {
                void* sub = g_AudioSubsystem.load();
                if (sub && IsUObjectAlive(sub)) {
                    CallGameFadeBGMVolumeOnGameThread(sub, 0.0f, 0.35f);
                }
            } else {
                RequestMuteSyncOnGameThread();
            }
        }
    } else {
        g_Player.CancelDeathTrack();
        if (onGameThread) {
            ApplyTargetSlotOnGameThread(-1, trigger, true);
        } else {
            RequestMuteSyncOnGameThread();
        }
    }
}

static bool QueryDirectorActive(void* weakPtr) {
    if (!weakPtr || !g_FnWeakGet) return false;
    __try {
        void* dir = g_FnWeakGet(weakPtr);
        if (!dir || !IsUObjectAlive(dir)) return false;
        uintptr_t vtable = *reinterpret_cast<const uintptr_t*>(dir);
        if (!vtable) return false;
        auto fnIsActive = *reinterpret_cast<FnDirectorIsActive*>(vtable + Offsets::Director_IsActiveVTable);
        return fnIsActive ? fnIsActive(dir) : false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool ReadDirectorBattleBgmFlagSafe(void* audioDir) {
    if (!audioDir || !IsUObjectAlive(audioDir)) return false;
    __try {
        return (*reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(audioDir) + Offsets::Director_IsBattleBgmPlaying)) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool IsAudioSubsystemPlayingBaseOnly() {
    void* sub = g_AudioSubsystem.load();
    if (!sub || !IsUObjectAlive(sub)) return true;
    __try {
        const uintptr_t base = reinterpret_cast<uintptr_t>(sub);
        void* baseBgm  = *reinterpret_cast<void**>(base + Offsets::AudioSubsystem_BaseBgm);
        void* eventBgm = *reinterpret_cast<void**>(base + Offsets::AudioSubsystem_EventBgm);
        return (baseBgm != nullptr) && (eventBgm == nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool ReadAnyStatusBustedFlagSafe(void* comp) {
    if (!comp || !IsUObjectAlive(comp)) return false;
    __try {
        return (*reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(comp) + Offsets::Status_bBusted)) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool IsCachedOpponentBustedSafe() {
    void* opp = g_OpponentStatusComp.load();
    if (!opp || !IsUObjectAlive(opp) || IsPlayerStatusComponent(opp)) return false;
    return ReadAnyStatusBustedFlagSafe(opp);
}

static void TryCacheDrinkersFromAudioDirector(void* audioDir) {
    if (!audioDir || !g_FnWeakGet || !IsUObjectAlive(audioDir)) return;
    __try {
        void* mgDir = g_FnWeakGet(reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(audioDir) + Offsets::Director_MainGameWeak));
        if (!mgDir || !IsUObjectAlive(mgDir)) return;

        // Check both drinker slots and strictly classify player (ABCS_Drinker_Player) vs opponent (FEMME)
        void* foundPlayerComp = nullptr;
        void* foundOpponentComp = nullptr;
        const uintptr_t slots[] = { Offsets::MainGameDir_DrinkerSlot0, Offsets::MainGameDir_DrinkerSlot1 };
        for (uintptr_t off : slots) {
            void* drinker = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(mgDir) + off);
            if (!drinker || !IsUObjectAlive(drinker)) continue;
            void* statusComp = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(drinker) + Offsets::Drinker_StatusComp);
            if (!statusComp || !IsUObjectAlive(statusComp)) continue;

            if (IsPlayerDrinkerActor(drinker)) {
                foundPlayerComp = statusComp;
            } else {
                foundOpponentComp = statusComp;
            }
        }
        if (foundPlayerComp) {
            g_PlayerStatusComp.store(foundPlayerComp);
        }
        g_OpponentStatusComp.store(foundOpponentComp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// Single source of truth for whether an active drinking duel is actually in progress:
// 1. SearchMode (lobby/exploration) is NOT active
// 2. MainGameDirector IS active
// 3. AudioDirector has resolved an active battle BGM ([AudioDirector + 0x3E0] == 1)
// 4. AudioSubsystem has Layer 0 (Base) playing AND Layer 1 (Event/Victory/Settlement override) is NULL
// 5. Opponent (FEMME) is NOT already busted/defeated (victory ends battle immediately!)
static bool IsStrictlyInActiveBattleOnGameThread(void* audioDir, bool* outSearchActive = nullptr) {
    if (outSearchActive) *outSearchActive = false;
    if (!audioDir || !IsUObjectAlive(audioDir)) return false;

    const uintptr_t base = reinterpret_cast<uintptr_t>(audioDir);
    const bool searchActive = QueryDirectorActive(reinterpret_cast<void*>(base + Offsets::Director_SearchModeWeak));
    if (outSearchActive) *outSearchActive = searchActive;
    if (searchActive) return false;

    const bool mainGameActive = QueryDirectorActive(reinterpret_cast<void*>(base + Offsets::Director_MainGameWeak));
    if (!mainGameActive) return false;

    if (!ReadDirectorBattleBgmFlagSafe(audioDir)) return false;
    if (!IsAudioSubsystemPlayingBaseOnly()) return false;
    if (IsCachedOpponentBustedSafe()) return false;

    return true;
}

static bool ReadPlayerStatusSnapshotSafe(void* comp, int32_t& outCur, int32_t& outMax, bool& outBusted);

static bool ReadBustedFlagSafe(void* comp) {
    if (!comp || !IsUObjectAlive(comp) || !IsPlayerStatusComponent(comp)) return false;
    return ReadAnyStatusBustedFlagSafe(comp);
}

static void EvaluatePlayerStatus(void* statusComp, const char* trigger, bool onGameThread) {
    // Re-verify battle state strictly so lobby/exploration/title/victory/settlement never trigger custom BGM
    void* dir = g_AudioDirector.load();
    bool inBattle = g_InMainGame.load();
    if (onGameThread && dir) {
        if (!statusComp || !IsUObjectAlive(statusComp) || !g_OpponentStatusComp.load()) {
            TryCacheDrinkersFromAudioDirector(dir);
            statusComp = g_PlayerStatusComp.load();
        }
        inBattle = IsStrictlyInActiveBattleOnGameThread(dir);
        g_InMainGame.store(inBattle);
    } else if (!onGameThread && dir) {
        if (!IsUObjectAlive(dir) || !ReadDirectorBattleBgmFlagSafe(dir) ||
            !IsAudioSubsystemPlayingBaseOnly() || IsCachedOpponentBustedSafe()) {
            inBattle = false;
            g_InMainGame.store(false);
        }
    }

    bool bBusted = false;
    int32_t cur = 0;
    int32_t maxVal = 100;
    const bool haveComp = ReadPlayerStatusSnapshotSafe(statusComp, cur, maxVal, bBusted);

    if (g_Player.IsDeathTrackActive()) {
        if (inBattle && haveComp && !bBusted) {
            // Player is alive in a new/restarted battle -> stop Death BGM and resume normal track logic
            LogMsg("[%s] Alive player in active battle -> cancelling Death BGM", trigger);
            g_Player.CancelDeathTrack();
        } else {
            // Still dead / settlement screen -> do not override Death BGM
            return;
        }
    }

    int newSlot = -1;
    if (inBattle) {
        if (haveComp) {
            const int32_t remaining = maxVal - cur;
            const float remainingPct = static_cast<float>(remaining) / static_cast<float>(maxVal);
            newSlot = SelectMatchingSlot(remainingPct, bBusted, true, remaining);
            LogMsg("[%s] Alcohol cur=%d max=%d rem=%d (%.1f%%) busted=%d inBattle=1 -> slot=%d",
                trigger, cur, maxVal, remaining, remainingPct * 100.0f, bBusted ? 1 : 0, newSlot);
        } else {
            // Player status component not ready yet -> keep current slot instead of blindly guessing 100%
            return;
        }
    }

    if (onGameThread) {
        ApplyTargetSlotOnGameThread(newSlot, trigger, true);
    } else {
        g_ActiveSlot.store(newSlot);
        g_Player.SetTargetSlot(newSlot);
        RequestMuteSyncOnGameThread();
    }
}

static void ReevaluateFromUiThread() {
    EvaluatePlayerStatus(g_PlayerStatusComp.load(), "UiChanged", false);
}

// ============================================================================
// 5. Game Function Hooks
// ============================================================================
static bool __fastcall Hook_ConsumeDrinks(void* self, const void* arg2, void* arg3, bool arg4) {
    bool isPlayer = false;
    bool wasBusted = false;
    try {
        isPlayer = IsPlayerStatusComponent(self);
        wasBusted = ReadAnyStatusBustedFlagSafe(self);
    } catch (...) {}

    bool ret = g_Orig_ConsumeDrinks(self, arg2, arg3, arg4);

    if (isPlayer) {
        try {
            g_PlayerStatusComp.store(self);
            bool nowBusted = ReadBustedFlagSafe(self);
            if (!wasBusted && nowBusted) {
                if (!g_Player.IsDeathTrackActive()) {
                    TriggerDeathBgm("ConsumeDrinksBust", true);
                }
            } else {
                EvaluatePlayerStatus(self, "ConsumeDrinks", true);
            }
        } catch (...) {}
    } else if (self && IsUObjectAlive(self)) {
        try {
            g_OpponentStatusComp.store(self);
            bool oppNowBusted = ReadAnyStatusBustedFlagSafe(self);
            if (!wasBusted && oppNowBusted) {
                // Opponent (FEMME) just busted -> player WON! Stop battle BGM cleanly.
                EvaluatePlayerStatus(g_PlayerStatusComp.load(), "OpponentConsumeDrinksBust", true);
            }
        } catch (...) {}
    }
    return ret;
}

static void __fastcall Hook_SetCurrentAlcohol(void* self, int32_t newVal, bool bBroadcast) {
    g_Orig_SetCurrentAlcohol(self, newVal, bBroadcast);
    if (IsPlayerStatusComponent(self)) {
        g_PlayerStatusComp.store(self);
        EvaluatePlayerStatus(self, "SetCurrentAlcohol", true);
    }
}

static void __fastcall Hook_SetAlcoholMax(void* self, int32_t newMax) {
    g_Orig_SetAlcoholMax(self, newMax);
    if (IsPlayerStatusComponent(self)) {
        g_PlayerStatusComp.store(self);
        EvaluatePlayerStatus(self, "SetAlcoholMax", true);
    }
}

static void __fastcall Hook_Bust(void* self) {
    bool isPlayer = false;
    bool wasBusted = false;
    try {
        isPlayer = IsPlayerStatusComponent(self);
        wasBusted = ReadAnyStatusBustedFlagSafe(self);
    } catch (...) {}

    g_Orig_Bust(self);

    if (isPlayer) {
        g_PlayerStatusComp.store(self);
        if (!wasBusted && !g_Player.IsDeathTrackActive()) {
            TriggerDeathBgm("PlayerBusted", true);
        }
    } else if (self && IsUObjectAlive(self)) {
        g_OpponentStatusComp.store(self);
        EvaluatePlayerStatus(g_PlayerStatusComp.load(), "OpponentBusted", true);
    }
}

static void __fastcall Hook_Reset(void* self) {
    g_Orig_Reset(self);
    if (IsPlayerStatusComponent(self)) {
        g_PlayerStatusComp.store(self);
        g_Player.CancelDeathTrack();
        EvaluatePlayerStatus(self, "PlayerReset", true);
    } else if (self && IsUObjectAlive(self)) {
        g_OpponentStatusComp.store(self);
        EvaluatePlayerStatus(g_PlayerStatusComp.load(), "OpponentReset", true);
    }
}

static void __fastcall Hook_RefreshBGM(void* self) {
    g_AudioDirector.store(self);

    // Call original FIRST so directors are bound and [self+0x3E0] (bIsBattleBgmPlaying) is freshly updated!
    // Guard with t_InRefreshBGM so inner SetBGM/ClearBGM calls don't prematurely stop custom BGM before +0x3E0 updates.
    t_InRefreshBGM = true;
    g_Orig_RefreshBGM(self);
    t_InRefreshBGM = false;

    TryCacheDrinkersFromAudioDirector(self);

    bool searchActive = false;
    const bool inBattle = IsStrictlyInActiveBattleOnGameThread(self, &searchActive);
    g_InMainGame.store(inBattle);

    // Keep Death BGM playing uninterrupted through death / settlement screen,
    // EXCEPT cancel immediately if entering SearchMode lobby OR starting a fresh battle with an alive player.
    if (g_Player.IsDeathTrackActive()) {
        if (searchActive) {
            g_Player.CancelDeathTrack();
            ApplyTargetSlotOnGameThread(-1, "RefreshBGM_SearchCancelsDeath", true);
            return;
        }
        bool aliveInNewBattle = false;
        if (inBattle) {
            int32_t cur = 0, maxVal = 0;
            bool busted = false;
            if (ReadPlayerStatusSnapshotSafe(g_PlayerStatusComp.load(), cur, maxVal, busted)) {
                aliveInNewBattle = !busted;
            }
        }
        if (aliveInNewBattle) {
            g_Player.CancelDeathTrack();
            EvaluatePlayerStatus(g_PlayerStatusComp.load(), "RefreshBGM_RetryCancelsDeath", true);
        } else {
            ApplyTargetSlotOnGameThread(-1, "RefreshBGM_DuringDeath", false);
        }
        return;
    }

    if (!inBattle) {
        ApplyTargetSlotOnGameThread(-1, searchActive ? "SearchMode" : "NotInBattle", true);
    } else {
        EvaluatePlayerStatus(g_PlayerStatusComp.load(), "RefreshBGM_Battle", true);
    }
}

static void __fastcall Hook_ClearBGM(void* self, uint8_t layer, float fadeOutTime, void* requester) {
    g_AudioSubsystem.store(self);
    g_Orig_ClearBGM(self, layer, fadeOutTime, requester);

    if (t_InRefreshBGM || g_Player.IsDeathTrackActive()) {
        return;
    }

    if (layer == 0) {
        // EBCS_BGMLayer::Base cleared -> battle BGM stopped
        g_InMainGame.store(false);
        if (g_ActiveSlot.load() >= 0) {
            ApplyTargetSlotOnGameThread(-1, "ClearBGM_Base", true);
        }
    } else if (layer == 1) {
        // EBCS_BGMLayer::Event override ended -> resume battle BGM if still strictly in battle
        EvaluatePlayerStatus(g_PlayerStatusComp.load(), "ClearBGM_EventEnded", true);
    }
}

static void __fastcall Hook_SetBGM(void* self, uint8_t layer, void* sound, const void* params, void* requester) {
    g_AudioSubsystem.store(self);
    g_Orig_SetBGM(self, layer, sound, params, requester);

    // Defer battle-exit check while inside RefreshBGM (it updates [AudioDirector+0x3E0] after calling SetBGM)
    if (!t_InRefreshBGM && !g_Player.IsDeathTrackActive()) {
        void* dir = g_AudioDirector.load();
        if (!dir || !IsStrictlyInActiveBattleOnGameThread(dir)) {
            g_InMainGame.store(false);
            if (g_ActiveSlot.load() >= 0) {
                ApplyTargetSlotOnGameThread(-1, (layer == 1) ? "SetBGM_EventOverride" : "SetBGM_LeftBattle", true);
                return;
            }
        }
    }

    const bool anyCustomPlaying = (g_ActiveSlot.load() >= 0) || g_Player.IsDeathTrackActive();
    bool mute = true;
    {
        std::lock_guard<std::mutex> lock(g_SettingsMutex);
        mute = g_Settings.muteGameBgm;
    }

    if (!anyCustomPlaying && g_GameBgmMutedByMod.exchange(false)) {
        float restoreVol = g_SavedGameBgmVolume.load();
        if (restoreVol <= 0.01f) restoreVol = 1.0f;
        CallGameFadeBGMVolumeOnGameThread(self, restoreVol, 0.25f);
    } else if (anyCustomPlaying && mute) {
        g_GameBgmMutedByMod.store(true);
        CallGameFadeBGMVolumeOnGameThread(self, 0.0f, 0.05f);
    }
}

static void __fastcall Hook_SetBGMPaused(void* self, bool bPaused) {
    g_AudioSubsystem.store(self);
    g_Orig_SetBGMPaused(self, bPaused);

    bool syncPause = true;
    {
        std::lock_guard<std::mutex> lock(g_SettingsMutex);
        syncPause = g_Settings.syncGamePause;
    }
    if (syncPause) {
        g_Player.SetPaused(bPaused);
    }

    // Sync pending game-BGM mute/unmute requested from UI/watchdog thread when unpausing
    if (!bPaused && g_NeedMuteSyncOnGameThread.exchange(false)) {
        ApplyTargetSlotOnGameThread(g_ActiveSlot.load(), "UiMuteSync", true);
    }
}

static void __fastcall Hook_FadeBGMVolume(void* self, float targetVolume, float duration, void* requester) {
    g_AudioSubsystem.store(self);
    if (t_InInternalFadeCall) {
        g_Orig_FadeBGMVolume(self, targetVolume, duration, requester);
        return;
    }

    g_SavedGameBgmVolume.store(targetVolume);

    bool mute = true;
    {
        std::lock_guard<std::mutex> lock(g_SettingsMutex);
        mute = g_Settings.muteGameBgm;
    }
    if ((g_ActiveSlot.load() >= 0 || g_Player.IsDeathTrackActive()) && mute) {
        return;
    }
    g_Orig_FadeBGMVolume(self, targetVolume, duration, requester);
}

static void __fastcall Hook_StopAllBGM(void* self, float fadeOutTime) {
    g_AudioSubsystem.store(self);
    if (g_Player.IsDeathTrackActive()) {
        // Do not cut short the 18s Death BGM when game stops battle BGM on Game Over
        g_InMainGame.store(false);
        g_Orig_StopAllBGM(self, fadeOutTime);
        return;
    }
    // Mid-match quit / level transition: clear battle flag and stop custom BGM immediately
    g_InMainGame.store(false);
    if (g_ActiveSlot.load() >= 0 || g_GameBgmMutedByMod.load()) {
        ApplyTargetSlotOnGameThread(-1, "StopAllBGM", false);
        g_GameBgmMutedByMod.store(false);
        float restoreVol = g_SavedGameBgmVolume.load();
        if (restoreVol <= 0.01f) restoreVol = 1.0f;
        CallGameFadeBGMVolumeOnGameThread(self, restoreVol, 0.0f);
    }
    g_Orig_StopAllBGM(self, fadeOutTime);
}

static void __fastcall Hook_ApplySoundVolumes(void* self, const int32_t* volumes4) {
    g_UserSettingsSub.store(self);
    try {
        TryPreloadPakFontOnGameThread();
    } catch (...) {}
    g_Orig_ApplySoundVolumes(self, volumes4);

    try {
        if (volumes4) {
            // Master = [0], BGM = [1], each 0..100 linear (verified in ConvertVolumeIntToLinear 0x144DB1CC0)
            float master = std::clamp(volumes4[0], 0, 100) * 0.01f;
            float bgm    = std::clamp(volumes4[1], 0, 100) * 0.01f;
            g_Player.SetGameVolumeScale(master * bgm);
        }
        if (g_NeedMuteSyncOnGameThread.exchange(false)) {
            ApplyTargetSlotOnGameThread(g_ActiveSlot.load(), "ApplySoundVolumes", true);
        }
    } catch (...) {}
}

static void __fastcall Hook_SettingResetDefaults(void* self) {
    bool isSoundTab = false;
    try {
        isSoundTab = (g_FnGetCurrentTab && self && g_FnGetCurrentTab(self) == 1);
    } catch (...) {}

    g_Orig_SettingResetDefaults(self);

    if (isSoundTab) {
        try {
            ModSettings snap;
            {
                std::lock_guard<std::mutex> lock(g_SettingsMutex);
                g_Settings.ResetTracksToDefaults();
                snap = g_Settings;
            }
            for (int i = 0; i < kTrackCount; ++i) {
                g_Player.ReloadSlot(i, L"", snap.tracks[i].resourceId);
                g_Player.SetSlotVolumeDb(i, snap.tracks[i].volumeDb);
            }
            SaveSettingsToIni(snap, g_IniPath);
            EvaluatePlayerStatus(g_PlayerStatusComp.load(), "ResetDefaults", true);
        } catch (...) {}
    }
}

// ============================================================================
// 6. Watchdog Thread (Object Liveness + Out-of-Band Alcohol & Death Sync)
// ============================================================================
static bool ReadPlayerStatusSnapshotSafe(void* comp, int32_t& outCur, int32_t& outMax, bool& outBusted) {
    if (!comp || !IsUObjectAlive(comp) || !IsPlayerStatusComponent(comp)) return false;
    __try {
        const uintptr_t base = reinterpret_cast<uintptr_t>(comp);
        outBusted = (*reinterpret_cast<const uint8_t*>(base + Offsets::Status_bBusted)) != 0;
        outCur    = *reinterpret_cast<const int32_t*>(base + Offsets::Status_AlcoholCurrent);
        outMax    = *reinterpret_cast<const int32_t*>(base + Offsets::Status_AlcoholMax);
        return (outMax > 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void WatchdogLoop() {
    void* lastComp = nullptr;
    int32_t lastCur = -1;
    int32_t lastMax = -1;
    bool lastBusted = false;
    bool wasDeathActive = false;

    while (g_WatchdogRunning.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        const bool nowDeathActive = g_Player.IsDeathTrackActive();
        if (wasDeathActive && !nowDeathActive) {
            // 18s Death BGM finished -> request restoring game BGM
            RequestMuteSyncOnGameThread();
        }
        wasDeathActive = nowDeathActive;

        void* comp = g_PlayerStatusComp.load();
        void* dir  = g_AudioDirector.load();

        const bool compAlive = (comp != nullptr) && IsUObjectAlive(comp);
        const bool dirAlive  = (dir == nullptr) || IsUObjectAlive(dir);

        if ((comp != nullptr && !compAlive) || !dirAlive) {
            // Left MainGame level (e.g. mid-match or post-death quit to Title Screen)
            g_InMainGame.store(false);
            g_ActiveSlot.store(-1);
            g_Player.CancelDeathTrack();
            g_Player.SetTargetSlot(-1);
            g_Player.SetPaused(false);
            RequestMuteSyncOnGameThread();
            g_PlayerStatusComp.store(nullptr);
            g_OpponentStatusComp.store(nullptr);
            g_AudioDirector.store(nullptr);
            lastComp = nullptr;
            lastCur = -1;
            lastMax = -1;
            lastBusted = false;
            continue;
        }

        void* opp = g_OpponentStatusComp.load();
        if (opp != nullptr && !IsUObjectAlive(opp)) {
            g_OpponentStatusComp.store(nullptr);
        }

        if (comp != lastComp) {
            lastComp = comp;
            lastCur = -1;
            lastMax = -1;
            lastBusted = false;
        }

        // Check ALL authoritative battle signals:
        // 1. [AudioDirector + 0x3E0] == 1 (active battle BGM)
        // 2. AudioSubsystem Layer 0 (Base) playing AND Layer 1 (Event/Victory/Settlement) NULL
        // 3. Opponent (FEMME) is NOT busted/defeated
        const bool battleFlag = (dir == nullptr) ? g_InMainGame.load() : ReadDirectorBattleBgmFlagSafe(dir);
        const bool battleActiveNow = battleFlag && IsAudioSubsystemPlayingBaseOnly() && !IsCachedOpponentBustedSafe();
        if (dir != nullptr && !battleActiveNow) {
            if (g_InMainGame.exchange(false) || g_ActiveSlot.load() >= 0) {
                g_ActiveSlot.store(-1);
                g_Player.SetTargetSlot(-1);
                RequestMuteSyncOnGameThread();
            }
        }

        // Safety net: catch any out-of-band alcohol/bust change ONLY while strictly in active battle
        if (compAlive && battleActiveNow && g_InMainGame.load()) {
            int32_t cur = 0, maxVal = 0;
            bool busted = false;
            if (ReadPlayerStatusSnapshotSafe(comp, cur, maxVal, busted)) {
                if (cur != lastCur || maxVal != lastMax || busted != lastBusted) {
                    const bool newlyBusted = (!lastBusted && busted);
                    lastCur = cur;
                    lastMax = maxVal;
                    lastBusted = busted;

                    if (newlyBusted && !g_Player.IsDeathTrackActive()) {
                        TriggerDeathBgm("WatchdogBust", false);
                    } else if (!busted) {
                        if (g_Player.IsDeathTrackActive()) {
                            g_Player.CancelDeathTrack();
                        }
                        EvaluatePlayerStatus(comp, "WatchdogSync", false);
                    }
                }
            }
        }
    }
}

// ============================================================================
// 7. Mod Initialization & Lifecycle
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
    g_IniPath = ResolveIniPath();
    {
        std::lock_guard<std::mutex> lock(g_SettingsMutex);
        LoadSettingsFromIni(g_Settings, g_IniPath);
    }

    LogMsg("=== yuai.asi v2.2.4 Starting ===");

    g_Base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!g_Base) return 0;

    // Verify binary prologues safely before hooking
    const uint8_t expectClearBGM[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10 };
    const uint8_t expectSetBGM[]   = { 0x48, 0x89, 0x5C, 0x24, 0x20, 0x57, 0x48, 0x83, 0xEC, 0x60 };
    const uint8_t expectBust[]     = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18 };
    const uint8_t expectConsume[]  = { 0x44, 0x88, 0x4C, 0x24, 0x20, 0x4C, 0x89, 0x44, 0x24, 0x18 };
    const uint8_t expectFadeVol[]  = { 0x48, 0x8B, 0xC4, 0x53, 0x55, 0x57, 0x41, 0x54 };
    const uint8_t expectAppVol[]   = { 0x48, 0x89, 0x5C, 0x24, 0x20, 0x57, 0x48, 0x83, 0xEC, 0x60 };

    if (!VerifyExpectedBytes(g_Base + GameRVA::AudioSubsystem_ClearBGM, expectClearBGM, sizeof(expectClearBGM)) ||
        !VerifyExpectedBytes(g_Base + GameRVA::AudioSubsystem_SetBGM, expectSetBGM, sizeof(expectSetBGM)) ||
        !VerifyExpectedBytes(g_Base + GameRVA::DrinkerStatus_Bust, expectBust, sizeof(expectBust)) ||
        !VerifyExpectedBytes(g_Base + GameRVA::DrinkerStatus_ConsumeDrinks, expectConsume, sizeof(expectConsume)) ||
        !VerifyExpectedBytes(g_Base + GameRVA::AudioSubsystem_FadeBGMVolume, expectFadeVol, sizeof(expectFadeVol)) ||
        !VerifyExpectedBytes(g_Base + GameRVA::UserSettings_ApplySoundVolumes, expectAppVol, sizeof(expectAppVol))) {
        LogMsg("ERROR: Binary prologue mismatch! Game may have updated; aborting hooks safely.");
        return 0;
    }

    g_FnGetFileManager    = reinterpret_cast<FnGetFileManager>(g_Base + GameRVA::IFileManager_Get);
    g_FnWeakGet           = reinterpret_cast<FnWeakGet>(g_Base + GameRVA::FWeakObjectPtr_Get);
    g_FnPlayerStaticClass = reinterpret_cast<FnStaticClass>(g_Base + GameRVA::ABCS_Drinker_Player_StaticClass);
    g_FnGetCurrentTab     = reinterpret_cast<FnGetCurrentTab>(g_Base + GameRVA::SettingMenu_GetCurrentTab);

    {
        ModSettings snap;
        {
            std::lock_guard<std::mutex> lock(g_SettingsMutex);
            snap = g_Settings;
        }
        g_Player.Initialize(g_SelfModule, snap);
    }

    if (MH_Initialize() != MH_OK) {
        return 0;
    }

    auto installHook = [](const char* name, uintptr_t rva, void* detour, void** orig) -> bool {
        void* target = reinterpret_cast<void*>(g_Base + rva);
        MH_STATUS st = MH_CreateHook(target, detour, orig);
        if (st != MH_OK) {
            LogMsg("ERROR: MH_CreateHook(%s) failed: %d", name, st);
            return false;
        }
        return true;
    };

    bool ok = true;
    ok &= installHook("ConsumeDrinks",     GameRVA::DrinkerStatus_ConsumeDrinks,     &Hook_ConsumeDrinks,     reinterpret_cast<void**>(&g_Orig_ConsumeDrinks));
    ok &= installHook("SetCurrentAlcohol", GameRVA::DrinkerStatus_SetCurrentAlcohol, &Hook_SetCurrentAlcohol, reinterpret_cast<void**>(&g_Orig_SetCurrentAlcohol));
    ok &= installHook("SetAlcoholMax",     GameRVA::DrinkerStatus_SetAlcoholMax,     &Hook_SetAlcoholMax,     reinterpret_cast<void**>(&g_Orig_SetAlcoholMax));
    ok &= installHook("Bust",              GameRVA::DrinkerStatus_Bust,              &Hook_Bust,              reinterpret_cast<void**>(&g_Orig_Bust));
    ok &= installHook("Reset",             GameRVA::DrinkerStatus_Reset,             &Hook_Reset,             reinterpret_cast<void**>(&g_Orig_Reset));
    ok &= installHook("RefreshBGM",        GameRVA::AudioDirector_RefreshBGM,        &Hook_RefreshBGM,        reinterpret_cast<void**>(&g_Orig_RefreshBGM));
    ok &= installHook("ClearBGM",          GameRVA::AudioSubsystem_ClearBGM,         &Hook_ClearBGM,          reinterpret_cast<void**>(&g_Orig_ClearBGM));
    ok &= installHook("SetBGM",            GameRVA::AudioSubsystem_SetBGM,           &Hook_SetBGM,            reinterpret_cast<void**>(&g_Orig_SetBGM));
    ok &= installHook("SetBGMPaused",      GameRVA::AudioSubsystem_SetBGMPaused,     &Hook_SetBGMPaused,      reinterpret_cast<void**>(&g_Orig_SetBGMPaused));
    ok &= installHook("FadeBGMVolume",     GameRVA::AudioSubsystem_FadeBGMVolume,    &Hook_FadeBGMVolume,     reinterpret_cast<void**>(&g_Orig_FadeBGMVolume));
    ok &= installHook("StopAllBGM",        GameRVA::AudioSubsystem_StopAllBGM,       &Hook_StopAllBGM,        reinterpret_cast<void**>(&g_Orig_StopAllBGM));
    ok &= installHook("ApplySoundVolumes", GameRVA::UserSettings_ApplySoundVolumes,  &Hook_ApplySoundVolumes, reinterpret_cast<void**>(&g_Orig_ApplySoundVolumes));
    ok &= installHook("SettingResetDef",   GameRVA::SettingMenu_ResetCurrentTab,     &Hook_SettingResetDefaults, reinterpret_cast<void**>(&g_Orig_SettingResetDefaults));

    if (ok && MH_EnableHook(MH_ALL_HOOKS) == MH_OK) {
        LogMsg("All 13 gameplay/settings hooks enabled!");
        g_WatchdogRunning.store(true);
        g_WatchdogThread = std::thread(WatchdogLoop);
    }

    // Initialize in-game Sound Settings UI overlay (DX12 / DX11 auto-detect)
    OverlayCallbacks cb{};
    cb.isSoundTabVisible = []() { return IsSoundSettingsTabVisible(); };
    cb.loadBuiltInFont = [](std::vector<uint8_t>& out) { return ReadBuiltInFontFromPak(out); };
    cb.getSettings = []() {
        std::lock_guard<std::mutex> lock(g_SettingsMutex);
        return g_Settings;
    };
    cb.onTrackFileChanged = [](int slotIdx, const std::wstring& newPath) {
        if (slotIdx < 0 || slotIdx >= kTrackCount) return;
        ModSettings snap;
        {
            std::lock_guard<std::mutex> lock(g_SettingsMutex);
            g_Settings.tracks[slotIdx].customFilePath = newPath;
            snap = g_Settings;
        }
        g_Player.ReloadSlot(slotIdx, newPath, snap.tracks[slotIdx].resourceId);
        SaveSettingsToIni(snap, g_IniPath);
        ReevaluateFromUiThread();
    };
    cb.onTrackThresholdChanged = [](int slotIdx, int newThresh) {
        if (slotIdx < 0 || slotIdx >= kTrackCount) return;
        ModSettings snap;
        {
            std::lock_guard<std::mutex> lock(g_SettingsMutex);
            if (slotIdx == kDeathTrackIndex) {
                g_Settings.tracks[slotIdx].thresholdPercent = std::clamp(newThresh, 5, 60);
            } else {
                g_Settings.tracks[slotIdx].thresholdPercent = std::clamp(newThresh, 5, 100);
            }
            snap = g_Settings;
        }
        SaveSettingsToIni(snap, g_IniPath);
        if (slotIdx != kDeathTrackIndex) {
            ReevaluateFromUiThread();
        }
    };
    cb.onTrackVolumeDbChanged = [](int slotIdx, float newDb) {
        if (slotIdx < 0 || slotIdx >= kTrackCount) return;
        ModSettings snap;
        {
            std::lock_guard<std::mutex> lock(g_SettingsMutex);
            g_Settings.tracks[slotIdx].volumeDb = std::clamp(newDb, -24.0f, 6.0f);
            snap = g_Settings;
        }
        g_Player.SetSlotVolumeDb(slotIdx, snap.tracks[slotIdx].volumeDb);
        SaveSettingsToIni(snap, g_IniPath);
    };
    cb.onTrackEnabledChanged = [](int slotIdx, bool newEnabled) {
        if (slotIdx < 0 || slotIdx >= kTrackCount) return;
        ModSettings snap;
        {
            std::lock_guard<std::mutex> lock(g_SettingsMutex);
            g_Settings.tracks[slotIdx].enabled = newEnabled;
            snap = g_Settings;
        }
        SaveSettingsToIni(snap, g_IniPath);
        if (slotIdx == kDeathTrackIndex) {
            if (!newEnabled) {
                g_Player.CancelDeathTrack();
                RequestMuteSyncOnGameThread();
            }
        } else {
            ReevaluateFromUiThread();
        }
    };
    cb.onGameThreadSync = []() {
        if (g_NeedMuteSyncOnGameThread.exchange(false)) {
            ApplyTargetSlotOnGameThread(g_ActiveSlot.load(), "GameThreadSync", true);
        }
    };
    cb.logInfo = [](const char* msg) { LogMsg("[Overlay] %s", msg); };

    OverlayUI::Initialize(cb);
    return 0;
}

static void ShutdownMod() {
    OverlayUI::Shutdown();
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
            if (g_WatchdogThread.joinable()) {
                g_WatchdogThread.detach();
            }
            g_Player.SetTargetSlot(-1);
            g_Player.DetachForProcessExit();
        }
    }
    return TRUE;
}

#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

#include "resource.h"

static constexpr int kThresholdTrackCount = 3;
static constexpr int kDeathTrackIndex     = 3;
static constexpr int kTrackCount          = 4;

struct TrackSlotConfig {
    int resourceId = IDR_BGM_FULL;
    std::wstring defaultDisplayName;
    std::wstring customFilePath; // Empty = use embedded resource
    int thresholdPercent = 100;  // For slots 0..2: 5..100%; for slot 3 (death): duration in seconds (5..60)
    float volumeDb = -5.0f;      // -24.0 .. +6.0
    bool enabled = true;
};

struct ModSettings {
    TrackSlotConfig tracks[kTrackCount];
    float fadeInSeconds = 1.5f;
    float fadeOutSeconds = 1.5f;
    float minRemainingPercent = 0.0f; // > 0 (remainingAbs >= 1 && !bBusted)
    bool muteGameBgm = true;
    bool syncGamePause = true;
    bool enableLog = false;

    void ResetTracksToDefaults() {
        tracks[0].resourceId = IDR_BGM_FULL;
        tracks[0].defaultDisplayName = L"\u670b\u53cb\u7684\u9152 DJ"; // 朋友的酒 DJ
        tracks[0].customFilePath.clear();
        tracks[0].thresholdPercent = 100;
        tracks[0].volumeDb = -5.0f;
        tracks[0].enabled = true;

        tracks[1].resourceId = IDR_BGM_MID;
        tracks[1].defaultDisplayName = L"AIZO";
        tracks[1].customFilePath.clear();
        tracks[1].thresholdPercent = 50;
        tracks[1].volumeDb = -5.0f;
        tracks[1].enabled = true;

        tracks[2].resourceId = IDR_BGM_LOW;
        tracks[2].defaultDisplayName = L"\u96e8\u7231"; // 雨爱
        tracks[2].customFilePath.clear();
        tracks[2].thresholdPercent = 30;
        tracks[2].volumeDb = -5.0f;
        tracks[2].enabled = true;

        tracks[kDeathTrackIndex].resourceId = IDR_BGM_DEATH;
        tracks[kDeathTrackIndex].defaultDisplayName = L"\u5173\u7fbd\u4e4b\u6b4c"; // 关羽之歌
        tracks[kDeathTrackIndex].customFilePath.clear();
        tracks[kDeathTrackIndex].thresholdPercent = 18; // 18 seconds after death
        tracks[kDeathTrackIndex].volumeDb = -5.0f;
        tracks[kDeathTrackIndex].enabled = true;
    }

    ModSettings() {
        ResetTracksToDefaults();
    }
};

inline std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

inline std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

inline std::wstring GetDisplayNameForTrack(const TrackSlotConfig& t) {
    if (t.customFilePath.empty()) {
        return t.defaultDisplayName;
    }
    size_t slash = t.customFilePath.find_last_of(L"\\/");
    std::wstring fname = (slash == std::wstring::npos) ? t.customFilePath : t.customFilePath.substr(slash + 1);
    size_t dot = fname.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) {
        fname = fname.substr(0, dot);
    }
    return fname.empty() ? t.defaultDisplayName : fname;
}

inline float DbToLinear(float db) {
    return std::pow(10.0f, db / 20.0f);
}

inline float ReadIniFloatSafe(const wchar_t* sec, const wchar_t* key, float defVal, const std::wstring& path) {
    wchar_t buf[64]{};
    GetPrivateProfileStringW(sec, key, L"", buf, 64, path.c_str());
    if (buf[0] == L'\0') return defVal;
    wchar_t* endPtr = nullptr;
    float v = std::wcstof(buf, &endPtr);
    return (endPtr != buf) ? v : defVal;
}

inline void LoadSettingsFromIni(ModSettings& s, const std::wstring& iniPath) {
    s.ResetTracksToDefaults();
    if (iniPath.empty() || GetFileAttributesW(iniPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return;
    }

    s.fadeInSeconds = std::clamp(ReadIniFloatSafe(L"General", L"FadeInSeconds", 1.5f, iniPath), 0.05f, 10.0f);
    s.fadeOutSeconds = std::clamp(ReadIniFloatSafe(L"General", L"FadeOutSeconds", 1.5f, iniPath), 0.05f, 10.0f);
    s.minRemainingPercent = std::clamp(ReadIniFloatSafe(L"General", L"MinRemainingPercent", 0.0f, iniPath), 0.0f, 0.5f);
    s.muteGameBgm = GetPrivateProfileIntW(L"General", L"MuteGameBGM", 1, iniPath.c_str()) != 0;
    s.syncGamePause = GetPrivateProfileIntW(L"General", L"SyncGamePause", 1, iniPath.c_str()) != 0;
    s.enableLog = GetPrivateProfileIntW(L"General", L"EnableLog", 0, iniPath.c_str()) != 0;

    for (int i = 0; i < kThresholdTrackCount; ++i) {
        wchar_t sec[32]{};
        std::swprintf(sec, 32, L"Track%d", i + 1);

        wchar_t fileBuf[MAX_PATH]{};
        GetPrivateProfileStringW(sec, L"File", L"", fileBuf, MAX_PATH, iniPath.c_str());
        s.tracks[i].customFilePath = fileBuf;

        int defThresh = s.tracks[i].thresholdPercent;
        s.tracks[i].thresholdPercent = std::clamp<int>(
            GetPrivateProfileIntW(sec, L"ThresholdPercent", defThresh, iniPath.c_str()), 5, 100);
        s.tracks[i].volumeDb = std::clamp(ReadIniFloatSafe(sec, L"VolumeDb", -5.0f, iniPath), -24.0f, 6.0f);
        s.tracks[i].enabled = GetPrivateProfileIntW(sec, L"Enabled", 1, iniPath.c_str()) != 0;
    }

    // Death track (slot 3) stored in [DeathTrack] for clean backwards compatibility
    {
        auto& dt = s.tracks[kDeathTrackIndex];
        wchar_t fileBuf[MAX_PATH]{};
        GetPrivateProfileStringW(L"DeathTrack", L"File", L"", fileBuf, MAX_PATH, iniPath.c_str());
        dt.customFilePath = fileBuf;
        dt.thresholdPercent = std::clamp<int>(
            GetPrivateProfileIntW(L"DeathTrack", L"DurationSeconds", 18, iniPath.c_str()), 5, 60);
        dt.volumeDb = std::clamp(ReadIniFloatSafe(L"DeathTrack", L"VolumeDb", -5.0f, iniPath), -24.0f, 6.0f);
        dt.enabled = GetPrivateProfileIntW(L"DeathTrack", L"Enabled", 1, iniPath.c_str()) != 0;
    }
}

inline void SaveSettingsToIni(const ModSettings& s, const std::wstring& iniPath) {
    if (iniPath.empty()) return;

    auto writeFloat = [&](const wchar_t* sec, const wchar_t* key, float val) {
        wchar_t buf[64]{};
        std::swprintf(buf, 64, L"%.2f", val);
        WritePrivateProfileStringW(sec, key, buf, iniPath.c_str());
    };
    auto writeInt = [&](const wchar_t* sec, const wchar_t* key, int val) {
        wchar_t buf[32]{};
        std::swprintf(buf, 32, L"%d", val);
        WritePrivateProfileStringW(sec, key, buf, iniPath.c_str());
    };

    writeFloat(L"General", L"FadeInSeconds", s.fadeInSeconds);
    writeFloat(L"General", L"FadeOutSeconds", s.fadeOutSeconds);
    writeFloat(L"General", L"MinRemainingPercent", s.minRemainingPercent);
    writeInt(L"General", L"MuteGameBGM", s.muteGameBgm ? 1 : 0);
    writeInt(L"General", L"SyncGamePause", s.syncGamePause ? 1 : 0);
    writeInt(L"General", L"EnableLog", s.enableLog ? 1 : 0);

    for (int i = 0; i < kThresholdTrackCount; ++i) {
        wchar_t sec[32]{};
        std::swprintf(sec, 32, L"Track%d", i + 1);
        WritePrivateProfileStringW(sec, L"File", s.tracks[i].customFilePath.c_str(), iniPath.c_str());
        writeInt(sec, L"ThresholdPercent", s.tracks[i].thresholdPercent);
        writeFloat(sec, L"VolumeDb", s.tracks[i].volumeDb);
        writeInt(sec, L"Enabled", s.tracks[i].enabled ? 1 : 0);
    }

    {
        const auto& dt = s.tracks[kDeathTrackIndex];
        WritePrivateProfileStringW(L"DeathTrack", L"File", dt.customFilePath.c_str(), iniPath.c_str());
        writeInt(L"DeathTrack", L"DurationSeconds", dt.thresholdPercent);
        writeFloat(L"DeathTrack", L"VolumeDb", dt.volumeDb);
        writeInt(L"DeathTrack", L"Enabled", dt.enabled ? 1 : 0);
    }
}

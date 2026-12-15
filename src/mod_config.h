#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "resource.h"

static constexpr int kThresholdTrackCount = 3;
static constexpr int kDeathTrackIndex     = 3;
static constexpr int kTrackCount          = 4;

struct TrackSlotConfig {
    int resourceId = IDR_BGM_FULL;
    std::wstring defaultDisplayName;
    std::wstring customFilePath; // Empty = use embedded resource
    std::string loadErrorUtf8;   // Runtime-only: non-empty if custom file failed to decode/load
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
        tracks[0].loadErrorUtf8.clear();
        tracks[0].thresholdPercent = 100;
        tracks[0].volumeDb = -5.0f;
        tracks[0].enabled = true;

        tracks[1].resourceId = IDR_BGM_MID;
        tracks[1].defaultDisplayName = L"AIZO";
        tracks[1].customFilePath.clear();
        tracks[1].loadErrorUtf8.clear();
        tracks[1].thresholdPercent = 50;
        tracks[1].volumeDb = -5.0f;
        tracks[1].enabled = true;

        tracks[2].resourceId = IDR_BGM_LOW;
        tracks[2].defaultDisplayName = L"\u96e8\u7231"; // 雨爱
        tracks[2].customFilePath.clear();
        tracks[2].loadErrorUtf8.clear();
        tracks[2].thresholdPercent = 30;
        tracks[2].volumeDb = -5.0f;
        tracks[2].enabled = true;

        tracks[kDeathTrackIndex].resourceId = IDR_BGM_DEATH;
        tracks[kDeathTrackIndex].defaultDisplayName = L"\u5173\u7fbd\u4e4b\u6b4c"; // 关羽之歌
        tracks[kDeathTrackIndex].customFilePath.clear();
        tracks[kDeathTrackIndex].loadErrorUtf8.clear();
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

inline std::wstring TrimWide(const std::wstring& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) --b;
    return s.substr(a, b - a);
}

inline std::wstring StripSurroundingQuotes(const std::wstring& s) {
    std::wstring t = TrimWide(s);
    if (t.size() >= 2 && ((t.front() == L'"' && t.back() == L'"') || (t.front() == L'\'' && t.back() == L'\''))) {
        return t.substr(1, t.size() - 2);
    }
    return t;
}

// Reads entire INI file supporting UTF-16 LE BOM, UTF-8 (with or without BOM), and legacy ANSI (GBK/ACP)
inline bool ReadIniFileToWide(const std::wstring& iniPath, std::wstring& outText) {
    outText.clear();
    if (iniPath.empty()) return false;

    HANDLE hFile = CreateFileW(iniPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart <= 0 || fileSize.QuadPart > 8 * 1024 * 1024) {
        CloseHandle(hFile);
        return false;
    }

    std::vector<uint8_t> raw(static_cast<size_t>(fileSize.QuadPart));
    DWORD bytesRead = 0;
    BOOL ok = ReadFile(hFile, raw.data(), static_cast<DWORD>(raw.size()), &bytesRead, nullptr);
    CloseHandle(hFile);
    if (!ok || bytesRead == 0) return false;
    raw.resize(bytesRead);

    // 1. UTF-16 LE BOM
    if (raw.size() >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) {
        const size_t wchars = (raw.size() - 2) / 2;
        outText.resize(wchars);
        if (wchars > 0) {
            std::memcpy(outText.data(), raw.data() + 2, wchars * 2);
        }
        return true;
    }

    // 2. UTF-8 BOM
    size_t startOff = 0;
    bool hasUtf8Bom = false;
    if (raw.size() >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) {
        startOff = 3;
        hasUtf8Bom = true;
    }

    const char* src = reinterpret_cast<const char*>(raw.data() + startOff);
    const int srcLen = static_cast<int>(raw.size() - startOff);
    if (srcLen <= 0) return true;

    // 3. Try strict UTF-8 first (handles UTF-8 BOM and Windows 11 Notepad UTF-8 without BOM)
    int wlen = MultiByteToWideChar(CP_UTF8, hasUtf8Bom ? 0 : MB_ERR_INVALID_CHARS, src, srcLen, nullptr, 0);
    if (wlen > 0) {
        outText.resize(static_cast<size_t>(wlen));
        MultiByteToWideChar(CP_UTF8, hasUtf8Bom ? 0 : MB_ERR_INVALID_CHARS, src, srcLen, outText.data(), wlen);
        return true;
    }

    // 4. Fallback to system ANSI (legacy WritePrivateProfileStringW files)
    wlen = MultiByteToWideChar(CP_ACP, 0, src, srcLen, nullptr, 0);
    if (wlen > 0) {
        outText.resize(static_cast<size_t>(wlen));
        MultiByteToWideChar(CP_ACP, 0, src, srcLen, outText.data(), wlen);
        return true;
    }
    return false;
}

inline bool ParseWideFloatSafe(const std::wstring& s, float& outVal) {
    if (s.empty()) return false;
    wchar_t* endPtr = nullptr;
    float v = std::wcstof(s.c_str(), &endPtr);
    if (endPtr == s.c_str()) return false;
    outVal = v;
    return true;
}

inline bool ParseWideIntSafe(const std::wstring& s, int& outVal) {
    if (s.empty()) return false;
    wchar_t* endPtr = nullptr;
    long v = std::wcstol(s.c_str(), &endPtr, 10);
    if (endPtr == s.c_str()) return false;
    outVal = static_cast<int>(v);
    return true;
}

inline void LoadSettingsFromIni(ModSettings& s, const std::wstring& iniPath) {
    s.ResetTracksToDefaults();
    std::wstring text;
    if (!ReadIniFileToWide(iniPath, text)) {
        return;
    }

    std::wstring curSec;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find(L'\n', pos);
        std::wstring line = (eol == std::wstring::npos) ? text.substr(pos) : text.substr(pos, eol - pos);
        pos = (eol == std::wstring::npos) ? text.size() : (eol + 1);

        line = TrimWide(line);
        if (line.empty() || line[0] == L';' || line[0] == L'#') continue;

        if (line.front() == L'[' && line.back() == L']' && line.size() >= 2) {
            curSec = TrimWide(line.substr(1, line.size() - 2));
            continue;
        }

        size_t eq = line.find(L'=');
        if (eq == std::wstring::npos) continue;

        std::wstring key = TrimWide(line.substr(0, eq));
        std::wstring val = TrimWide(line.substr(eq + 1));

        if (_wcsicmp(curSec.c_str(), L"General") == 0) {
            float fv = 0.0f;
            int iv = 0;
            if (_wcsicmp(key.c_str(), L"FadeInSeconds") == 0 && ParseWideFloatSafe(val, fv)) {
                s.fadeInSeconds = std::clamp(fv, 0.05f, 10.0f);
            } else if (_wcsicmp(key.c_str(), L"FadeOutSeconds") == 0 && ParseWideFloatSafe(val, fv)) {
                s.fadeOutSeconds = std::clamp(fv, 0.05f, 10.0f);
            } else if (_wcsicmp(key.c_str(), L"MinRemainingPercent") == 0 && ParseWideFloatSafe(val, fv)) {
                s.minRemainingPercent = std::clamp(fv, 0.0f, 0.5f);
            } else if (_wcsicmp(key.c_str(), L"MuteGameBGM") == 0 && ParseWideIntSafe(val, iv)) {
                s.muteGameBgm = (iv != 0);
            } else if (_wcsicmp(key.c_str(), L"SyncGamePause") == 0 && ParseWideIntSafe(val, iv)) {
                s.syncGamePause = (iv != 0);
            } else if (_wcsicmp(key.c_str(), L"EnableLog") == 0 && ParseWideIntSafe(val, iv)) {
                s.enableLog = (iv != 0);
            }
        } else if (_wcsicmp(curSec.c_str(), L"DeathTrack") == 0) {
            auto& dt = s.tracks[kDeathTrackIndex];
            float fv = 0.0f;
            int iv = 0;
            if (_wcsicmp(key.c_str(), L"File") == 0) {
                dt.customFilePath = StripSurroundingQuotes(val);
            } else if (_wcsicmp(key.c_str(), L"DurationSeconds") == 0 && ParseWideIntSafe(val, iv)) {
                dt.thresholdPercent = std::clamp(iv, 5, 60);
            } else if (_wcsicmp(key.c_str(), L"VolumeDb") == 0 && ParseWideFloatSafe(val, fv)) {
                dt.volumeDb = std::clamp(fv, -24.0f, 6.0f);
            } else if (_wcsicmp(key.c_str(), L"Enabled") == 0 && ParseWideIntSafe(val, iv)) {
                dt.enabled = (iv != 0);
            }
        } else {
            for (int i = 0; i < kThresholdTrackCount; ++i) {
                wchar_t secName[32]{};
                std::swprintf(secName, 32, L"Track%d", i + 1);
                if (_wcsicmp(curSec.c_str(), secName) == 0) {
                    auto& tr = s.tracks[i];
                    float fv = 0.0f;
                    int iv = 0;
                    if (_wcsicmp(key.c_str(), L"File") == 0) {
                        tr.customFilePath = StripSurroundingQuotes(val);
                    } else if (_wcsicmp(key.c_str(), L"ThresholdPercent") == 0 && ParseWideIntSafe(val, iv)) {
                        tr.thresholdPercent = std::clamp(iv, 5, 100);
                    } else if (_wcsicmp(key.c_str(), L"VolumeDb") == 0 && ParseWideFloatSafe(val, fv)) {
                        tr.volumeDb = std::clamp(fv, -24.0f, 6.0f);
                    } else if (_wcsicmp(key.c_str(), L"Enabled") == 0 && ParseWideIntSafe(val, iv)) {
                        tr.enabled = (iv != 0);
                    }
                    break;
                }
            }
        }
    }
}

// Writes full-Unicode UTF-8 (with BOM) INI so Chinese / Japanese / Emoji / long paths NEVER corrupt!
inline void SaveSettingsToIni(const ModSettings& s, const std::wstring& iniPath) {
    if (iniPath.empty()) return;

    std::string out;
    out.reserve(2048);
    // UTF-8 BOM
    out.append("\xEF\xBB\xBF", 3);

    char numBuf[64]{};
    auto appendLine = [&](const char* line) {
        out.append(line);
        out.append("\r\n");
    };
    auto appendFloat = [&](const char* key, float val) {
        std::snprintf(numBuf, sizeof(numBuf), "%s=%.2f\r\n", key, val);
        out.append(numBuf);
    };
    auto appendInt = [&](const char* key, int val) {
        std::snprintf(numBuf, sizeof(numBuf), "%s=%d\r\n", key, val);
        out.append(numBuf);
    };
    auto appendPath = [&](const char* key, const std::wstring& path) {
        out.append(key);
        out.append("=");
        out.append(WideToUtf8(path));
        out.append("\r\n");
    };

    appendLine("[General]");
    appendFloat("FadeInSeconds", s.fadeInSeconds);
    appendFloat("FadeOutSeconds", s.fadeOutSeconds);
    appendFloat("MinRemainingPercent", s.minRemainingPercent);
    appendInt("MuteGameBGM", s.muteGameBgm ? 1 : 0);
    appendInt("SyncGamePause", s.syncGamePause ? 1 : 0);
    appendInt("EnableLog", s.enableLog ? 1 : 0);
    out.append("\r\n");

    for (int i = 0; i < kThresholdTrackCount; ++i) {
        std::snprintf(numBuf, sizeof(numBuf), "[Track%d]\r\n", i + 1);
        out.append(numBuf);
        appendPath("File", s.tracks[i].customFilePath);
        appendInt("ThresholdPercent", s.tracks[i].thresholdPercent);
        appendFloat("VolumeDb", s.tracks[i].volumeDb);
        appendInt("Enabled", s.tracks[i].enabled ? 1 : 0);
        out.append("\r\n");
    }

    appendLine("[DeathTrack]");
    const auto& dt = s.tracks[kDeathTrackIndex];
    appendPath("File", dt.customFilePath);
    appendInt("DurationSeconds", dt.thresholdPercent);
    appendFloat("VolumeDb", dt.volumeDb);
    appendInt("Enabled", dt.enabled ? 1 : 0);

    HANDLE hFile = CreateFileW(iniPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                               nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(hFile, out.data(), static_cast<DWORD>(out.size()), &written, nullptr);
        CloseHandle(hFile);
    }
}

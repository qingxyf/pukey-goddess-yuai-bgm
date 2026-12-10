#pragma once

#include "mod_config.h"
#include <functional>
#include <vector>

struct OverlayCallbacks {
    // Returns true ONLY when the game's Sound Settings tab is open & visible
    std::function<bool()> isSoundTabVisible;

    // Loads built-in MiSans-Demibold.ufont bytes from the game's mounted PAK
    std::function<bool(std::vector<uint8_t>& outBytes)> loadBuiltInFont;

    // Read current settings copy for UI display
    std::function<ModSettings()> getSettings;

    // Apply single row updates (live + persist)
    std::function<void(int slotIdx, const std::wstring& newFilePath)> onTrackFileChanged;
    std::function<void(int slotIdx, int newThresholdPercent)> onTrackThresholdChanged;
    std::function<void(int slotIdx, float newVolumeDb)> onTrackVolumeDbChanged;
    std::function<void(int slotIdx, bool newEnabled)> onTrackEnabledChanged;

    // Called opportunistically from WndProc (GameThread) to flush pending audio mute/unmute syncs
    std::function<void()> onGameThreadSync;

    // Optional debug log callback
    std::function<void(const char*)> logInfo;
};

namespace OverlayUI {
    bool Initialize(const OverlayCallbacks& callbacks);
    void WakeGameThread();
    void Shutdown();
}

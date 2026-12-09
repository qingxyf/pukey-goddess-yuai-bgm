#pragma once

#include "mod_config.h"

#include <atomic>
#include <cstddef>
#include <mutex>
#include <string>
#include <thread>

class MultiTrackBgmPlayer {
public:
    MultiTrackBgmPlayer() = default;
    ~MultiTrackBgmPlayer();

    bool Initialize(HMODULE selfModule, const ModSettings& settings);
    void Shutdown();
    void DetachForProcessExit();

    // Hot-reload a single track slot (customFilePath empty => use embedded resource)
    bool ReloadSlot(int slotIdx, const std::wstring& customFilePath, int resourceId);

    // Update live per-slot volume (dB) and global game volume multiplier (Master * BGM)
    void SetSlotVolumeDb(int slotIdx, float volumeDb);
    void SetGameVolumeScale(float scale);
    void SetFadeDurations(float fadeInSec, float fadeOutSec);

    // Target active slot: -1 = none (fade out all), 0..2 = crossfade to threshold slot
    void SetTargetSlot(int slotIdx);
    int  GetTargetSlot() const { return m_TargetSlot.load(); }

    // Timed one-shot Death BGM (slot 3): plays for durationSec with smooth fade-in/out then auto-stops
    void TriggerDeathTrack(float durationSec);
    void CancelDeathTrack();
    bool IsDeathTrackActive() const { return m_DeathActive.load(); }

    void SetPaused(bool paused);

private:
    void WorkerLoop();

    struct Impl;
    Impl* m_Impl = nullptr;

    HMODULE m_SelfModule = nullptr;
    std::mutex m_Mutex;

    std::atomic<bool>  m_Running{ false };
    std::atomic<bool>  m_ProcessExiting{ false };
    std::atomic<int>   m_TargetSlot{ -1 };
    std::atomic<bool>  m_DeathActive{ false };
    std::atomic<bool>  m_DeathRestartPending{ false };
    std::atomic<float> m_DeathDurationSec{ 18.0f };
    float              m_DeathElapsed = 0.0f;
    std::atomic<bool>  m_Paused{ false };
    std::atomic<float> m_GameVolumeScale{ 1.0f };
    std::atomic<float> m_FadeInSec{ 1.5f };
    std::atomic<float> m_FadeOutSec{ 1.5f };
    std::atomic<float> m_SlotLinearVol[kTrackCount];

    std::thread m_Worker;
};

#pragma once

#include <atomic>
#include <cstddef>
#include <mutex>
#include <string>
#include <thread>

class CustomBgmPlayer {
public:
    CustomBgmPlayer() = default;
    ~CustomBgmPlayer();

    bool InitializeFromFile(const std::wstring& musicPath, float maxVolume, float fadeInSec, float fadeOutSec);
    bool InitializeFromMemory(const void* data, size_t size, float maxVolume, float fadeInSec, float fadeOutSec);
    void Shutdown();

    // Thread-safe controls
    void SetActive(bool active);
    void SetPaused(bool paused);
    bool IsActive() const { return m_TargetActive.load(); }

private:
    void WorkerLoop();

    struct Impl;
    Impl* m_Impl = nullptr;

    std::mutex m_Mutex;
    float m_MaxVolume = 0.5623413f; // -5 dB
    float m_FadeInSec = 1.5f;
    float m_FadeOutSec = 1.5f;

    std::atomic<bool> m_Running{ false };
    std::atomic<bool> m_TargetActive{ false };
    std::atomic<bool> m_Paused{ false };
    std::thread m_Worker;
};

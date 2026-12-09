#define NOMINMAX
#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#include "miniaudio.h"

#include "audio_player.h"

#include <algorithm>
#include <chrono>
#include <cmath>

struct CustomBgmPlayer::Impl {
    ma_engine engine{};
    ma_decoder decoder{};
    ma_sound sound{};
    bool engineInit = false;
    bool decoderInit = false;
    bool soundInit = false;
    bool isPlaying = false;
    bool wasPaused = false;
    float currentGain = 0.0f; // 0.0 .. 1.0 normalized fade envelope
};

CustomBgmPlayer::~CustomBgmPlayer() {
    Shutdown();
}

bool CustomBgmPlayer::InitializeFromFile(const std::wstring& musicPath, float maxVolume, float fadeInSec, float fadeOutSec) {
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_Impl != nullptr) {
        return true;
    }

    m_MaxVolume = std::clamp(maxVolume, 0.0f, 4.0f);
    m_FadeInSec = std::max(0.05f, fadeInSec);
    m_FadeOutSec = std::max(0.05f, fadeOutSec);

    auto* impl = new Impl();
    ma_result res = ma_engine_init(nullptr, &impl->engine);
    if (res != MA_SUCCESS) {
        delete impl;
        return false;
    }
    impl->engineInit = true;

    res = ma_sound_init_from_file_w(
        &impl->engine,
        musicPath.c_str(),
        MA_SOUND_FLAG_STREAM | MA_SOUND_FLAG_NO_SPATIALIZATION,
        nullptr,
        nullptr,
        &impl->sound
    );
    if (res != MA_SUCCESS) {
        ma_engine_uninit(&impl->engine);
        delete impl;
        return false;
    }
    impl->soundInit = true;

    ma_sound_set_looping(&impl->sound, MA_TRUE);
    ma_sound_set_volume(&impl->sound, 0.0f);

    m_Impl = impl;
    m_Running.store(true);
    m_Worker = std::thread(&CustomBgmPlayer::WorkerLoop, this);
    return true;
}

bool CustomBgmPlayer::InitializeFromMemory(const void* data, size_t size, float maxVolume, float fadeInSec, float fadeOutSec) {
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_Impl != nullptr) {
        return true;
    }
    if (!data || size == 0) {
        return false;
    }

    m_MaxVolume = std::clamp(maxVolume, 0.0f, 4.0f);
    m_FadeInSec = std::max(0.05f, fadeInSec);
    m_FadeOutSec = std::max(0.05f, fadeOutSec);

    auto* impl = new Impl();
    ma_result res = ma_engine_init(nullptr, &impl->engine);
    if (res != MA_SUCCESS) {
        delete impl;
        return false;
    }
    impl->engineInit = true;

    ma_decoder_config decCfg = ma_decoder_config_init(
        ma_format_f32,
        ma_engine_get_channels(&impl->engine),
        ma_engine_get_sample_rate(&impl->engine)
    );
    res = ma_decoder_init_memory(data, size, &decCfg, &impl->decoder);
    if (res != MA_SUCCESS) {
        ma_engine_uninit(&impl->engine);
        delete impl;
        return false;
    }
    impl->decoderInit = true;

    res = ma_sound_init_from_data_source(
        &impl->engine,
        &impl->decoder,
        MA_SOUND_FLAG_NO_SPATIALIZATION,
        nullptr,
        &impl->sound
    );
    if (res != MA_SUCCESS) {
        ma_decoder_uninit(&impl->decoder);
        ma_engine_uninit(&impl->engine);
        delete impl;
        return false;
    }
    impl->soundInit = true;

    ma_sound_set_looping(&impl->sound, MA_TRUE);
    ma_sound_set_volume(&impl->sound, 0.0f);

    m_Impl = impl;
    m_Running.store(true);
    m_Worker = std::thread(&CustomBgmPlayer::WorkerLoop, this);
    return true;
}

void CustomBgmPlayer::Shutdown() {
    m_Running.store(false);
    if (m_Worker.joinable()) {
        m_Worker.join();
    }

    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_Impl) {
        if (m_Impl->soundInit) {
            ma_sound_stop(&m_Impl->sound);
            ma_sound_uninit(&m_Impl->sound);
        }
        if (m_Impl->decoderInit) {
            ma_decoder_uninit(&m_Impl->decoder);
        }
        if (m_Impl->engineInit) {
            ma_engine_uninit(&m_Impl->engine);
        }
        delete m_Impl;
        m_Impl = nullptr;
    }
}

void CustomBgmPlayer::SetActive(bool active) {
    m_TargetActive.store(active);
}

void CustomBgmPlayer::SetPaused(bool paused) {
    m_Paused.store(paused);
}

void CustomBgmPlayer::WorkerLoop() {
    using clock = std::chrono::steady_clock;
    auto lastTime = clock::now();

    while (m_Running.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        auto now = clock::now();
        float dt = std::chrono::duration<float>(now - lastTime).count();
        lastTime = now;
        if (dt <= 0.0f || dt > 0.25f) {
            dt = 0.015f;
        }

        std::lock_guard<std::mutex> lock(m_Mutex);
        if (!m_Impl || !m_Impl->soundInit) {
            continue;
        }

        const bool wantActive = m_TargetActive.load();
        const bool wantPaused = m_Paused.load();

        // Sync pause state while playing
        if (m_Impl->isPlaying) {
            if (wantPaused && !m_Impl->wasPaused) {
                ma_sound_stop(&m_Impl->sound);
                m_Impl->wasPaused = true;
            } else if (!wantPaused && m_Impl->wasPaused) {
                ma_sound_start(&m_Impl->sound);
                m_Impl->wasPaused = false;
            }
        }

        if (wantPaused && m_Impl->isPlaying) {
            continue;
        }

        if (wantActive) {
            if (!m_Impl->isPlaying) {
                ma_sound_seek_to_pcm_frame(&m_Impl->sound, 0);
                m_Impl->currentGain = 0.0f;
                ma_sound_set_volume(&m_Impl->sound, 0.0f);
                ma_sound_start(&m_Impl->sound);
                m_Impl->isPlaying = true;
                m_Impl->wasPaused = false;
            }
            if (m_Impl->currentGain < 1.0f) {
                m_Impl->currentGain = std::min(1.0f, m_Impl->currentGain + dt / m_FadeInSec);
                ma_sound_set_volume(&m_Impl->sound, m_Impl->currentGain * m_MaxVolume);
            }
        } else {
            if (m_Impl->isPlaying) {
                if (m_Impl->currentGain > 0.0f) {
                    m_Impl->currentGain = std::max(0.0f, m_Impl->currentGain - dt / m_FadeOutSec);
                    ma_sound_set_volume(&m_Impl->sound, m_Impl->currentGain * m_MaxVolume);
                }
                if (m_Impl->currentGain <= 0.0001f) {
                    ma_sound_stop(&m_Impl->sound);
                    ma_sound_seek_to_pcm_frame(&m_Impl->sound, 0);
                    m_Impl->currentGain = 0.0f;
                    m_Impl->isPlaying = false;
                    m_Impl->wasPaused = false;
                }
            }
        }
    }
}

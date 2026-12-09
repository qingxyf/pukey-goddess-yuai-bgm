#define NOMINMAX
#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#include "miniaudio.h"

#include "audio_player.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

struct TrackRuntime {
    ma_decoder decoder{};
    ma_sound sound{};
    bool decoderInit = false;
    bool soundInit = false;
    bool isPlaying = false;
    bool wasPaused = false;
    ma_uint64 startFrame = 0;
    float currentGain = 0.0f; // 0.0 .. 1.0 normalized fade envelope

    void Uninit() {
        if (soundInit) {
            ma_sound_stop(&sound);
            ma_sound_uninit(&sound);
            soundInit = false;
        }
        if (decoderInit) {
            ma_decoder_uninit(&decoder);
            decoderInit = false;
        }
        isPlaying = false;
        wasPaused = false;
        startFrame = 0;
        currentGain = 0.0f;
    }
};

struct MultiTrackBgmPlayer::Impl {
    ma_engine engine{};
    bool engineInit = false;
    TrackRuntime slots[kTrackCount]{};
};

// Scans up to 15 seconds of decoded audio to skip leading silence cleanly without re-encoding
static ma_uint64 DetectLeadingSilenceFrames(ma_decoder* dec, ma_uint32 channels, ma_uint32 sampleRate) {
    if (!dec || channels == 0 || sampleRate == 0) return 0;

    ma_decoder_seek_to_pcm_frame(dec, 0);

    const ma_uint64 maxScanFrames = static_cast<ma_uint64>(sampleRate) * 15ULL;
    const ma_uint64 chunkFrames = std::max<ma_uint64>(256, sampleRate / 100); // ~10ms chunks
    std::vector<float> buf(static_cast<size_t>(chunkFrames * channels));

    const float threshold = 0.01f; // -40 dBFS
    ma_uint64 framePos = 0;
    ma_uint64 firstNonSilent = 0;
    bool found = false;

    while (framePos < maxScanFrames) {
        ma_uint64 read = 0;
        ma_result res = ma_decoder_read_pcm_frames(dec, buf.data(), chunkFrames, &read);
        if (res != MA_SUCCESS || read == 0) break;

        for (ma_uint64 i = 0; i < read; ++i) {
            float peak = 0.0f;
            for (ma_uint32 c = 0; c < channels; ++c) {
                float s = std::fabs(buf[static_cast<size_t>(i * channels + c)]);
                if (s > peak) peak = s;
            }
            if (peak > threshold) {
                firstNonSilent = framePos + i;
                found = true;
                break;
            }
        }
        if (found) break;
        framePos += read;
    }

    ma_uint64 startFrame = 0;
    if (found) {
        // Keep a tiny 5ms pre-roll so the first transient is never clipped
        const ma_uint64 preRoll = sampleRate / 200;
        startFrame = (firstNonSilent > preRoll) ? (firstNonSilent - preRoll) : 0;
    }

    // Apply trimmed range so both initial start and loop wrap-around skip leading silence
    ma_uint64 totalFrames = 0;
    if (ma_decoder_get_length_in_pcm_frames(dec, &totalFrames) == MA_SUCCESS && totalFrames > startFrame + sampleRate) {
        ma_data_source_set_range_in_pcm_frames(dec, startFrame, totalFrames);
    }

    ma_decoder_seek_to_pcm_frame(dec, startFrame);
    return startFrame;
}

static bool InitSlotInternal(ma_engine* engine, HMODULE selfMod, TrackRuntime& slot, const std::wstring& customFilePath, int resourceId) {
    slot.Uninit();

    const ma_uint32 channels = ma_engine_get_channels(engine);
    const ma_uint32 sampleRate = ma_engine_get_sample_rate(engine);
    ma_decoder_config decCfg = ma_decoder_config_init(ma_format_f32, channels, sampleRate);

    ma_result res = MA_ERROR;
    if (!customFilePath.empty() && GetFileAttributesW(customFilePath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        res = ma_decoder_init_file_w(customFilePath.c_str(), &decCfg, &slot.decoder);
    }

    if (res != MA_SUCCESS && selfMod != nullptr) {
        HRSRC hRes = FindResourceW(selfMod, MAKEINTRESOURCEW(resourceId), RT_RCDATA);
        if (hRes) {
            HGLOBAL hData = LoadResource(selfMod, hRes);
            DWORD resSize = SizeofResource(selfMod, hRes);
            void* pData = hData ? LockResource(hData) : nullptr;
            if (pData && resSize > 0) {
                res = ma_decoder_init_memory(pData, static_cast<size_t>(resSize), &decCfg, &slot.decoder);
            }
        }
    }

    if (res != MA_SUCCESS) {
        return false;
    }
    slot.decoderInit = true;

    slot.startFrame = DetectLeadingSilenceFrames(&slot.decoder, channels, sampleRate);

    res = ma_sound_init_from_data_source(
        engine,
        &slot.decoder,
        MA_SOUND_FLAG_NO_SPATIALIZATION,
        nullptr,
        &slot.sound
    );
    if (res != MA_SUCCESS) {
        slot.Uninit();
        return false;
    }
    slot.soundInit = true;

    ma_sound_set_looping(&slot.sound, MA_TRUE);
    ma_sound_set_volume(&slot.sound, 0.0f);
    return true;
}

MultiTrackBgmPlayer::~MultiTrackBgmPlayer() {
    if (m_ProcessExiting.load()) {
        if (m_Worker.joinable()) {
            m_Worker.detach();
        }
        return;
    }
    Shutdown();
}

void MultiTrackBgmPlayer::DetachForProcessExit() {
    m_ProcessExiting.store(true);
    m_Running.store(false);
    if (m_Worker.joinable()) {
        m_Worker.detach();
    }
}

bool MultiTrackBgmPlayer::Initialize(HMODULE selfModule, const ModSettings& settings) {
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_Impl != nullptr) {
        return true;
    }

    m_SelfModule = selfModule;
    m_FadeInSec.store(std::max(0.05f, settings.fadeInSeconds));
    m_FadeOutSec.store(std::max(0.05f, settings.fadeOutSeconds));
    for (int i = 0; i < kTrackCount; ++i) {
        m_SlotLinearVol[i].store(DbToLinear(settings.tracks[i].volumeDb));
    }

    auto* impl = new Impl();
    ma_result res = ma_engine_init(nullptr, &impl->engine);
    if (res != MA_SUCCESS) {
        delete impl;
        return false;
    }
    impl->engineInit = true;

    bool anyOk = false;
    for (int i = 0; i < kTrackCount; ++i) {
        if (InitSlotInternal(&impl->engine, m_SelfModule, impl->slots[i],
                settings.tracks[i].customFilePath, settings.tracks[i].resourceId)) {
            anyOk = true;
        }
    }

    if (!anyOk) {
        ma_engine_uninit(&impl->engine);
        delete impl;
        return false;
    }

    m_Impl = impl;
    m_Running.store(true);
    m_Worker = std::thread(&MultiTrackBgmPlayer::WorkerLoop, this);
    return true;
}

bool MultiTrackBgmPlayer::ReloadSlot(int slotIdx, const std::wstring& customFilePath, int resourceId) {
    if (slotIdx < 0 || slotIdx >= kTrackCount) return false;
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (!m_Impl || !m_Impl->engineInit) return false;
    return InitSlotInternal(&m_Impl->engine, m_SelfModule, m_Impl->slots[slotIdx], customFilePath, resourceId);
}

void MultiTrackBgmPlayer::SetSlotVolumeDb(int slotIdx, float volumeDb) {
    if (slotIdx < 0 || slotIdx >= kTrackCount) return;
    m_SlotLinearVol[slotIdx].store(DbToLinear(std::clamp(volumeDb, -48.0f, 12.0f)));
}

void MultiTrackBgmPlayer::SetGameVolumeScale(float scale) {
    m_GameVolumeScale.store(std::clamp(scale, 0.0f, 2.0f));
}

void MultiTrackBgmPlayer::SetFadeDurations(float fadeInSec, float fadeOutSec) {
    m_FadeInSec.store(std::max(0.05f, fadeInSec));
    m_FadeOutSec.store(std::max(0.05f, fadeOutSec));
}

void MultiTrackBgmPlayer::SetTargetSlot(int slotIdx) {
    if (slotIdx < -1 || slotIdx >= kTrackCount) slotIdx = -1;
    m_TargetSlot.store(slotIdx);
}

void MultiTrackBgmPlayer::SetPaused(bool paused) {
    m_Paused.store(paused);
}

void MultiTrackBgmPlayer::Shutdown() {
    m_Running.store(false);
    if (m_Worker.joinable()) {
        m_Worker.join();
    }

    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_Impl) {
        for (int i = 0; i < kTrackCount; ++i) {
            m_Impl->slots[i].Uninit();
        }
        if (m_Impl->engineInit) {
            ma_engine_uninit(&m_Impl->engine);
        }
        delete m_Impl;
        m_Impl = nullptr;
    }
}

void MultiTrackBgmPlayer::WorkerLoop() {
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
        if (!m_Impl || !m_Impl->engineInit) continue;

        const int targetSlot = m_TargetSlot.load();
        const bool wantPaused = m_Paused.load();
        const float fadeInSec = m_FadeInSec.load();
        const float fadeOutSec = m_FadeOutSec.load();
        const float gameScale = m_GameVolumeScale.load();

        for (int i = 0; i < kTrackCount; ++i) {
            TrackRuntime& slot = m_Impl->slots[i];
            if (!slot.soundInit) continue;

            // Pause sync
            if (slot.isPlaying) {
                if (wantPaused && !slot.wasPaused) {
                    ma_sound_stop(&slot.sound);
                    slot.wasPaused = true;
                } else if (!wantPaused && slot.wasPaused) {
                    ma_sound_start(&slot.sound);
                    slot.wasPaused = false;
                }
            }
            if (wantPaused && slot.isPlaying) {
                continue;
            }

            const float maxVol = m_SlotLinearVol[i].load() * gameScale;
            const bool wantActive = (i == targetSlot);

            if (wantActive) {
                if (!slot.isPlaying) {
                    ma_sound_seek_to_pcm_frame(&slot.sound, slot.startFrame);
                    slot.currentGain = 0.0f;
                    ma_sound_set_volume(&slot.sound, 0.0f);
                    ma_sound_start(&slot.sound);
                    slot.isPlaying = true;
                    slot.wasPaused = false;
                }
                if (slot.currentGain < 1.0f) {
                    slot.currentGain = std::min(1.0f, slot.currentGain + dt / fadeInSec);
                }
                ma_sound_set_volume(&slot.sound, slot.currentGain * maxVol);
            } else {
                if (slot.isPlaying) {
                    if (slot.currentGain > 0.0f) {
                        slot.currentGain = std::max(0.0f, slot.currentGain - dt / fadeOutSec);
                        ma_sound_set_volume(&slot.sound, slot.currentGain * maxVol);
                    }
                    if (slot.currentGain <= 0.0001f) {
                        ma_sound_stop(&slot.sound);
                        ma_sound_seek_to_pcm_frame(&slot.sound, slot.startFrame);
                        slot.currentGain = 0.0f;
                        slot.isPlaying = false;
                        slot.wasPaused = false;
                    }
                }
            }
        }
    }
}

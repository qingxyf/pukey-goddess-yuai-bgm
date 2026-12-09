#define NOMINMAX
#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#include "miniaudio.h"

#include "audio_player.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <vector>

struct TrackRuntime {
    ma_decoder decoder{};
    ma_sound sound{};
    std::vector<uint8_t> decodedWavBuf; // Holds PCM WAV buffer when decoded via Media Foundation fallback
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
        decodedWavBuf.clear();
        decodedWavBuf.shrink_to_fit();
        isPlaying = false;
        wasPaused = false;
        startFrame = 0;
        currentGain = 0.0f;
    }
};

// Decodes Windows-supported formats (.m4a, .aac, .wma, .ogg, etc.) to an in-memory PCM WAV buffer via Media Foundation
static bool DecodeAudioViaMediaFoundationToWav(const std::wstring& path, std::vector<uint8_t>& outWav) {
    outWav.clear();
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool comInit = SUCCEEDED(hrCom);

    HRESULT hrMf = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hrMf)) {
        if (comInit) CoUninitialize();
        return false;
    }

    bool ok = false;
    IMFSourceReader* reader = nullptr;
    if (SUCCEEDED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader)) && reader) {
        IMFMediaType* partial = nullptr;
        if (SUCCEEDED(MFCreateMediaType(&partial)) && partial) {
            partial->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            partial->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            if (SUCCEEDED(reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, partial))) {
                IMFMediaType* outType = nullptr;
                if (SUCCEEDED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &outType)) && outType) {
                    UINT32 numCh = 0, sampleRate = 0, bitsPerSample = 0;
                    outType->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &numCh);
                    outType->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sampleRate);
                    outType->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bitsPerSample);
                    outType->Release();

                    if (numCh >= 1 && numCh <= 8 && sampleRate >= 8000 && sampleRate <= 192000 && (bitsPerSample == 16 || bitsPerSample == 24 || bitsPerSample == 32)) {
                        std::vector<uint8_t> pcm;
                        pcm.reserve(4 * 1024 * 1024);
                        constexpr size_t kMaxPcmBytes = 256ULL * 1024 * 1024; // cap at 256 MB

                        for (;;) {
                            DWORD flags = 0;
                            IMFSample* sample = nullptr;
                            HRESULT hrRead = reader->ReadSample(
                                static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
                                0, nullptr, &flags, nullptr, &sample
                            );
                            if (FAILED(hrRead) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                                if (sample) sample->Release();
                                break;
                            }
                            if (sample) {
                                IMFMediaBuffer* buf = nullptr;
                                if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                                    BYTE* ptr = nullptr;
                                    DWORD curLen = 0;
                                    if (SUCCEEDED(buf->Lock(&ptr, nullptr, &curLen)) && ptr && curLen > 0) {
                                        if (pcm.size() + curLen <= kMaxPcmBytes) {
                                            pcm.insert(pcm.end(), ptr, ptr + curLen);
                                        }
                                        buf->Unlock();
                                    }
                                    buf->Release();
                                }
                                sample->Release();
                            }
                            if (pcm.size() >= kMaxPcmBytes) break;
                        }

                        if (!pcm.empty()) {
                            // Build standard 44-byte RIFF WAVE header
                            const uint32_t dataBytes = static_cast<uint32_t>(pcm.size());
                            const uint32_t riffSize = 36u + dataBytes;
                            const uint16_t audioFmt = 1; // PCM
                            const uint16_t ch16 = static_cast<uint16_t>(numCh);
                            const uint16_t bps16 = static_cast<uint16_t>(bitsPerSample);
                            const uint16_t blockAlign = static_cast<uint16_t>(ch16 * (bps16 / 8));
                            const uint32_t byteRate = sampleRate * blockAlign;

                            outWav.resize(44u + pcm.size());
                            auto w16 = [&](size_t off, uint16_t v) { std::memcpy(outWav.data() + off, &v, 2); };
                            auto w32 = [&](size_t off, uint32_t v) { std::memcpy(outWav.data() + off, &v, 4); };
                            std::memcpy(outWav.data() + 0, "RIFF", 4);
                            w32(4, riffSize);
                            std::memcpy(outWav.data() + 8, "WAVEfmt ", 8);
                            w32(16, 16u);
                            w16(20, audioFmt);
                            w16(22, ch16);
                            w32(24, sampleRate);
                            w32(28, byteRate);
                            w16(32, blockAlign);
                            w16(34, bps16);
                            std::memcpy(outWav.data() + 36, "data", 4);
                            w32(40, dataBytes);
                            std::memcpy(outWav.data() + 44, pcm.data(), pcm.size());
                            ok = true;
                        }
                    }
                }
            }
            partial->Release();
        }
        reader->Release();
    }

    MFShutdown();
    if (comInit) CoUninitialize();
    return ok;
}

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
        if (res != MA_SUCCESS) {
            // Fallback: decode M4A / AAC / WMA / OGG via Windows Media Foundation
            if (DecodeAudioViaMediaFoundationToWav(customFilePath, slot.decodedWavBuf) && !slot.decodedWavBuf.empty()) {
                res = ma_decoder_init_memory(slot.decodedWavBuf.data(), slot.decodedWavBuf.size(), &decCfg, &slot.decoder);
                if (res != MA_SUCCESS) {
                    slot.decodedWavBuf.clear();
                }
            }
        }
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
    if (slotIdx < -1 || slotIdx >= kThresholdTrackCount) slotIdx = -1;
    m_TargetSlot.store(slotIdx);
}

void MultiTrackBgmPlayer::TriggerDeathTrack(float durationSec) {
    m_DeathDurationSec.store(std::clamp(durationSec, 2.0f, 120.0f));
    m_DeathRestartPending.store(true);
    m_DeathActive.store(true);
}

void MultiTrackBgmPlayer::CancelDeathTrack() {
    m_DeathActive.store(false);
    m_DeathRestartPending.store(false);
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

        const bool wantPaused = m_Paused.load();
        const float fadeInSec = m_FadeInSec.load();
        const float fadeOutSec = m_FadeOutSec.load();
        const float gameScale = m_GameVolumeScale.load();

        // Handle fresh death track trigger (seek to trimmed start & reset timer)
        if (m_DeathRestartPending.exchange(false)) {
            m_DeathElapsed = 0.0f;
            TrackRuntime& dSlot = m_Impl->slots[kDeathTrackIndex];
            if (dSlot.soundInit) {
                ma_sound_stop(&dSlot.sound);
                ma_sound_seek_to_pcm_frame(&dSlot.sound, dSlot.startFrame);
                dSlot.currentGain = 0.0f;
                ma_sound_set_volume(&dSlot.sound, 0.0f);
                ma_sound_start(&dSlot.sound);
                dSlot.isPlaying = true;
                dSlot.wasPaused = false;
            } else {
                m_DeathActive.store(false);
            }
        }

        const bool deathActive = m_DeathActive.load();
        const int effectiveTarget = deathActive ? kDeathTrackIndex : m_TargetSlot.load();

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
            const bool wantActive = (i == effectiveTarget);

            if (i == kDeathTrackIndex && deathActive) {
                if (!slot.isPlaying) {
                    ma_sound_seek_to_pcm_frame(&slot.sound, slot.startFrame);
                    slot.currentGain = 0.0f;
                    ma_sound_set_volume(&slot.sound, 0.0f);
                    ma_sound_start(&slot.sound);
                    slot.isPlaying = true;
                    slot.wasPaused = false;
                    m_DeathElapsed = 0.0f;
                }

                m_DeathElapsed += dt;
                const float dur = m_DeathDurationSec.load();
                const float deathFadeIn = 0.45f;
                const float deathFadeOut = std::min(1.5f, dur * 0.25f);
                const float remain = dur - m_DeathElapsed;

                if (remain <= 0.0f) {
                    ma_sound_stop(&slot.sound);
                    ma_sound_seek_to_pcm_frame(&slot.sound, slot.startFrame);
                    slot.currentGain = 0.0f;
                    slot.isPlaying = false;
                    slot.wasPaused = false;
                    m_DeathActive.store(false);
                } else {
                    float env = 1.0f;
                    if (m_DeathElapsed < deathFadeIn) {
                        env = std::clamp(m_DeathElapsed / deathFadeIn, 0.0f, 1.0f);
                    }
                    if (remain < deathFadeOut) {
                        env = std::min(env, std::clamp(remain / deathFadeOut, 0.0f, 1.0f));
                    }
                    slot.currentGain = env;
                    ma_sound_set_volume(&slot.sound, slot.currentGain * maxVol);
                }
            } else if (wantActive) {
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
                    // Fade out normal BGM faster when Death BGM takes over
                    const float effFadeOut = (deathActive && i != kDeathTrackIndex) ? 0.40f : fadeOutSec;
                    if (slot.currentGain > 0.0f) {
                        slot.currentGain = std::max(0.0f, slot.currentGain - dt / effFadeOut);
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

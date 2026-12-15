#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <shlwapi.h>

#include "audio_player.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <vector>

#pragma warning(push, 0)
#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"
#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#include "miniaudio.h"
#pragma warning(pop)

struct TrackRuntime {
    ma_decoder decoder{};
    ma_sound sound{};
    std::vector<uint8_t> rawFileBuf;    // Holds user's audio file bytes for memory decoding (Unicode/long-path safe)
    std::vector<uint8_t> decodedWavBuf; // Holds PCM/Float WAV buffer when decoded via Media Foundation fallback
    bool decoderInit = false;
    bool soundInit = false;
    bool isPlaying = false;
    bool wasPaused = false;
    bool usingCustom = false;
    std::string lastErrorUtf8;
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
        rawFileBuf.clear();
        rawFileBuf.shrink_to_fit();
        decodedWavBuf.clear();
        decodedWavBuf.shrink_to_fit();
        isPlaying = false;
        wasPaused = false;
        usingCustom = false;
        lastErrorUtf8.clear();
        startFrame = 0;
        currentGain = 0.0f;
    }
};

static std::wstring GetLowerExtension(const std::wstring& path) {
    size_t dot = path.find_last_of(L'.');
    size_t slash = path.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) {
        return {};
    }
    std::wstring ext = path.substr(dot);
    for (wchar_t& c : ext) {
        c = static_cast<wchar_t>(std::towlower(c));
    }
    return ext;
}

static bool ReadWholeFileUnicode(const std::wstring& path, std::vector<uint8_t>& outBytes, std::string& outErrUtf8) {
    outBytes.clear();
    outErrUtf8.clear();
    if (path.empty()) return false;

    auto openHandle = [](const std::wstring& p) -> HANDLE {
        return CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    };

    HANDLE hFile = openHandle(path);
    if (hFile == INVALID_HANDLE_VALUE && path.size() >= 240 && path.rfind(L"\\\\?\\", 0) != 0) {
        std::wstring extPath = (path.rfind(L"\\\\", 0) == 0)
            ? (L"\\\\?\\UNC\\" + path.substr(2))
            : (L"\\\\?\\" + path);
        hFile = openHandle(extPath);
    }

    if (hFile == INVALID_HANDLE_VALUE) {
        outErrUtf8 = "\u6587\u4ef6\u4e0d\u5b58\u5728\u6216\u65e0\u6cd5\u8bfb\u53d6"; // 文件不存在或无法读取
        return false;
    }

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart <= 16) {
        CloseHandle(hFile);
        outErrUtf8 = "\u97f3\u9891\u6587\u4ef6\u4e3a\u7a7a\u6216\u5df2\u635f\u574f"; // 音频文件为空或已损坏
        return false;
    }
    constexpr int64_t kMaxFileBytes = 256LL * 1024 * 1024;
    if (fileSize.QuadPart > kMaxFileBytes) {
        CloseHandle(hFile);
        outErrUtf8 = "\u6587\u4ef6\u8fc7\u5927(>256MB)"; // 文件过大(>256MB)
        return false;
    }

    outBytes.resize(static_cast<size_t>(fileSize.QuadPart));
    size_t totalRead = 0;
    while (totalRead < outBytes.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(outBytes.size() - totalRead, 64 * 1024 * 1024));
        DWORD got = 0;
        if (!ReadFile(hFile, outBytes.data() + totalRead, chunk, &got, nullptr) || got == 0) {
            break;
        }
        totalRead += got;
    }
    CloseHandle(hFile);
    outBytes.resize(totalRead);
    if (outBytes.size() <= 16) {
        outBytes.clear();
        outErrUtf8 = "\u8bfb\u53d6\u97f3\u9891\u6587\u4ef6\u5931\u8d25"; // 读取音频文件失败
        return false;
    }
    return true;
}

struct SniffedAudioInfo {
    const wchar_t* mimeType = nullptr;
    std::string encryptedErrorUtf8; // Non-empty if known DRM-encrypted format (NCM/QMC/KGM)
};

static SniffedAudioInfo SniffAudioMagic(const uint8_t* data, size_t size, const std::wstring& path) {
    SniffedAudioInfo info{};
    const std::wstring ext = GetLowerExtension(path);

    // Detect DRM-encrypted Chinese streaming music formats explicitly so users aren't confused!
    if ((size >= 8 && std::memcmp(data, "CTENFDAM", 8) == 0) || ext == L".ncm") {
        info.encryptedErrorUtf8 = "\u7f51\u6613\u4e91\u52a0\u5bc6\u683c\u5f0f(NCM)\uff0c\u8bf7\u5148\u8f6c\u4e3aMP3"; // 网易云加密格式(NCM)，请先转为MP3
        return info;
    }
    if (ext == L".qmc0" || ext == L".qmc3" || ext == L".qmcflac" || ext == L".qmcogg" ||
        ext == L".mgg" || ext == L".mgg1" || ext == L".mflac" || ext == L".mflac0" ||
        ext == L".mmp4" || (size >= 4 && std::memcmp(data, "QTAG", 4) == 0)) {
        info.encryptedErrorUtf8 = "QQ\u97f3\u4e50\u52a0\u5bc6\u683c\u5f0f\uff0c\u8bf7\u5148\u8f6c\u4e3aMP3"; // QQ音乐加密格式，请先转为MP3
        return info;
    }
    if (ext == L".kgm" || ext == L".kgma" || ext == L".vpr" ||
        (size >= 4 && data[0] == 0x7C && data[1] == 0xD5 && data[2] == 0x32 && data[3] == 0xEB)) {
        info.encryptedErrorUtf8 = "\u9177\u72d7\u52a0\u5bc6\u683c\u5f0f\uff0c\u8bf7\u5148\u8f6c\u4e3aMP3"; // 酷狗加密格式，请先转为MP3
        return info;
    }

    // Sniff real container magic bytes (fixes M4A/MP4/FLAC/OGG files that were renamed to .mp3!)
    if (size >= 12 && std::memcmp(data + 4, "ftyp", 4) == 0) {
        info.mimeType = L"audio/mp4";
    } else if (size >= 4 && std::memcmp(data, "fLaC", 4) == 0) {
        info.mimeType = L"audio/flac";
    } else if (size >= 12 && std::memcmp(data, "RIFF", 4) == 0 && std::memcmp(data + 8, "WAVE", 4) == 0) {
        info.mimeType = L"audio/wav";
    } else if (size >= 4 && std::memcmp(data, "OggS", 4) == 0) {
        info.mimeType = L"audio/ogg";
    } else if (size >= 4 && data[0] == 0x1A && data[1] == 0x45 && data[2] == 0xDF && data[3] == 0xA3) {
        info.mimeType = L"audio/webm";
    } else if (size >= 16 && data[0] == 0x30 && data[1] == 0x26 && data[2] == 0xB2 && data[3] == 0x75) {
        info.mimeType = L"audio/x-ms-wma";
    } else if (size >= 3 && std::memcmp(data, "ID3", 3) == 0) {
        info.mimeType = L"audio/mpeg";
    } else if (size >= 2 && data[0] == 0xFF && (data[1] & 0xE0) == 0xE0) {
        // ADTS AAC (0xFFF0..0xFFF9 with layer==00) vs MP3 sync
        const bool isAdtsAac = ((data[1] & 0x06) == 0x00);
        info.mimeType = isAdtsAac ? L"audio/aac" : L"audio/mpeg";
    } else if (ext == L".m4a" || ext == L".mp4") {
        info.mimeType = L"audio/mp4";
    } else if (ext == L".aac") {
        info.mimeType = L"audio/aac";
    } else if (ext == L".wma") {
        info.mimeType = L"audio/x-ms-wma";
    } else if (ext == L".mp3") {
        info.mimeType = L"audio/mpeg";
    }
    return info;
}

static bool ReadSamplesFromMfReader(IMFSourceReader* reader, std::vector<uint8_t>& outWav) {
    outWav.clear();
    if (!reader) return false;

    const DWORD streamIdx = static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    reader->SetStreamSelection(streamIdx, TRUE);

    // Negotiate PCM 16-bit -> PCM any -> IEEE Float 32-bit (fixes AAC/M4A/Opus decoders that refuse bare PCM)
    bool typeSet = false;
    uint16_t audioFmtTag = 1; // 1 = PCM, 3 = IEEE_FLOAT

    struct TypeAttempt {
        GUID subtype;
        UINT32 forceBits;
        uint16_t wavTag;
    };
    const TypeAttempt attempts[] = {
        { MFAudioFormat_PCM,   16, 1 },
        { MFAudioFormat_PCM,    0, 1 },
        { MFAudioFormat_Float, 32, 3 },
        { MFAudioFormat_Float,  0, 3 },
    };

    for (const auto& att : attempts) {
        IMFMediaType* partial = nullptr;
        if (SUCCEEDED(MFCreateMediaType(&partial)) && partial) {
            partial->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            partial->SetGUID(MF_MT_SUBTYPE, att.subtype);
            if (att.forceBits > 0) {
                partial->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, att.forceBits);
            }
            if (SUCCEEDED(reader->SetCurrentMediaType(streamIdx, nullptr, partial))) {
                typeSet = true;
                audioFmtTag = att.wavTag;
            }
            partial->Release();
        }
        if (typeSet) break;
    }
    if (!typeSet) return false;

    UINT32 numCh = 0, sampleRate = 0, bitsPerSample = 0;
    auto refreshOutputType = [&]() {
        IMFMediaType* outType = nullptr;
        if (SUCCEEDED(reader->GetCurrentMediaType(streamIdx, &outType)) && outType) {
            outType->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &numCh);
            outType->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sampleRate);
            outType->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bitsPerSample);
            GUID sub{};
            if (SUCCEEDED(outType->GetGUID(MF_MT_SUBTYPE, &sub))) {
                if (sub == MFAudioFormat_Float) {
                    audioFmtTag = 3;
                    if (bitsPerSample == 0) bitsPerSample = 32;
                } else {
                    audioFmtTag = 1;
                    if (bitsPerSample == 0) bitsPerSample = 16;
                }
            }
            outType->Release();
        }
    };

    refreshOutputType();

    std::vector<uint8_t> pcm;
    pcm.reserve(4 * 1024 * 1024);
    constexpr size_t kMaxPcmBytes = 256ULL * 1024 * 1024;

    for (;;) {
        DWORD flags = 0;
        IMFSample* sample = nullptr;
        HRESULT hrRead = reader->ReadSample(streamIdx, 0, nullptr, &flags, nullptr, &sample);
        if (FAILED(hrRead)) {
            if (sample) sample->Release();
            break;
        }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            refreshOutputType();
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
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            break;
        }
        if (pcm.size() >= kMaxPcmBytes) break;
    }

    if (pcm.empty()) return false;
    if (numCh < 1 || numCh > 8 || sampleRate < 8000 || sampleRate > 192000) return false;
    if (bitsPerSample != 16 && bitsPerSample != 24 && bitsPerSample != 32) return false;

    const uint32_t dataBytes = static_cast<uint32_t>(pcm.size());
    const uint32_t riffSize = 36u + dataBytes;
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
    w16(20, audioFmtTag);
    w16(22, ch16);
    w32(24, sampleRate);
    w32(28, byteRate);
    w16(32, blockAlign);
    w16(34, bps16);
    std::memcpy(outWav.data() + 36, "data", 4);
    w32(40, dataBytes);
    std::memcpy(outWav.data() + 44, pcm.data(), pcm.size());
    return true;
}

// Decodes M4A / AAC / MP4 / WMA / WebM / misnamed MP3 etc. via Windows Media Foundation
static bool DecodeAudioViaMediaFoundationToWav(const uint8_t* fileBytes, size_t fileSize,
                                               const std::wstring& path, const wchar_t* sniffedMime,
                                               std::vector<uint8_t>& outWav) {
    outWav.clear();
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool comInit = SUCCEEDED(hrCom);

    HRESULT hrMf = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hrMf)) {
        hrMf = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    }
    if (FAILED(hrMf)) {
        if (comInit) CoUninitialize();
        return false;
    }

    bool ok = false;

    // Attempt 1: In-memory IMFByteStream with content-sniffed MIME type (handles M4A/MP4 renamed to .mp3 + long Unicode paths!)
    if (fileBytes && fileSize > 16 && fileSize <= 0x7FFFFFFFu) {
        IStream* memStream = SHCreateMemStream(fileBytes, static_cast<UINT>(fileSize));
        if (memStream) {
            IMFByteStream* mfStream = nullptr;
            if (SUCCEEDED(MFCreateMFByteStreamOnStream(memStream, &mfStream)) && mfStream) {
                if (sniffedMime && sniffedMime[0] != L'\0') {
                    IMFAttributes* attrs = nullptr;
                    if (SUCCEEDED(mfStream->QueryInterface(IID_PPV_ARGS(&attrs))) && attrs) {
                        attrs->SetString(MF_BYTESTREAM_CONTENT_TYPE, sniffedMime);
                        attrs->Release();
                    }
                }
                IMFSourceReader* reader = nullptr;
                if (SUCCEEDED(MFCreateSourceReaderFromByteStream(mfStream, nullptr, &reader)) && reader) {
                    ok = ReadSamplesFromMfReader(reader, outWav);
                    reader->Release();
                }
                mfStream->Release();
            }
            memStream->Release();
        }
    }

    // Attempt 2: Direct URL fallback (in case a codec prefers file extension / file-backed byte stream)
    if (!ok && !path.empty()) {
        IMFSourceReader* reader = nullptr;
        if (SUCCEEDED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader)) && reader) {
            ok = ReadSamplesFromMfReader(reader, outWav);
            reader->Release();
        }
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

static bool InitSlotInternal(ma_engine* engine, HMODULE selfMod, TrackRuntime& slot,
                             const std::wstring& customFilePath, int resourceId,
                             bool* outUsedCustom, std::string* outErrorUtf8) {
    slot.Uninit();
    if (outUsedCustom) *outUsedCustom = false;
    if (outErrorUtf8) outErrorUtf8->clear();

    const ma_uint32 channels = ma_engine_get_channels(engine);
    const ma_uint32 sampleRate = ma_engine_get_sample_rate(engine);
    ma_decoder_config decCfg = ma_decoder_config_init(ma_format_f32, channels, sampleRate);

    ma_result res = MA_ERROR;
    std::string customErr;
    bool loadedCustom = false;

    if (!customFilePath.empty()) {
        std::vector<uint8_t> fileBytes;
        if (ReadWholeFileUnicode(customFilePath, fileBytes, customErr)) {
            SniffedAudioInfo sniff = SniffAudioMagic(fileBytes.data(), fileBytes.size(), customFilePath);
            if (!sniff.encryptedErrorUtf8.empty()) {
                customErr = sniff.encryptedErrorUtf8;
            } else {
                // 1. Try miniaudio memory decoder (native MP3, WAV, FLAC, OGG Vorbis — full Unicode safe!)
                slot.rawFileBuf = std::move(fileBytes);
                res = ma_decoder_init_memory(slot.rawFileBuf.data(), slot.rawFileBuf.size(), &decCfg, &slot.decoder);
                if (res == MA_SUCCESS) {
                    loadedCustom = true;
                } else {
                    // 2. Fallback: Windows Media Foundation (M4A, AAC, MP4, WMA, WebM, misnamed MP3, etc.)
                    if (DecodeAudioViaMediaFoundationToWav(slot.rawFileBuf.data(), slot.rawFileBuf.size(),
                                                           customFilePath, sniff.mimeType, slot.decodedWavBuf) &&
                        !slot.decodedWavBuf.empty()) {
                        slot.rawFileBuf.clear();
                        slot.rawFileBuf.shrink_to_fit();
                        res = ma_decoder_init_memory(slot.decodedWavBuf.data(), slot.decodedWavBuf.size(), &decCfg, &slot.decoder);
                        if (res == MA_SUCCESS) {
                            loadedCustom = true;
                        } else {
                            slot.decodedWavBuf.clear();
                            customErr = "\u97f3\u9891\u89e3\u7801\u5931\u8d25\uff0c\u8bf7\u8f6c\u4e3aMP3/WAV"; // 音频解码失败，请转为MP3/WAV
                        }
                    } else {
                        slot.rawFileBuf.clear();
                        slot.rawFileBuf.shrink_to_fit();
                        customErr = "\u4e0d\u652f\u6301\u6b64\u97f3\u9891\u683c\u5f0f\uff0c\u8bf7\u8f6c\u4e3aMP3/WAV"; // 不支持此音频格式，请转为MP3/WAV
                    }
                }
            }
        }
    }

    if (!loadedCustom && selfMod != nullptr) {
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
        slot.lastErrorUtf8 = customErr;
        if (outErrorUtf8) *outErrorUtf8 = customErr;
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
        slot.lastErrorUtf8 = customErr;
        if (outErrorUtf8) *outErrorUtf8 = customErr;
        return false;
    }
    slot.soundInit = true;
    slot.usingCustom = loadedCustom;
    slot.lastErrorUtf8 = loadedCustom ? std::string() : customErr;

    if (outUsedCustom) *outUsedCustom = loadedCustom;
    if (outErrorUtf8) *outErrorUtf8 = slot.lastErrorUtf8;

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
                settings.tracks[i].customFilePath, settings.tracks[i].resourceId,
                nullptr, nullptr)) {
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

bool MultiTrackBgmPlayer::ReloadSlot(int slotIdx, const std::wstring& customFilePath, int resourceId,
                                     bool* outUsedCustom, std::string* outErrorUtf8) {
    if (outUsedCustom) *outUsedCustom = false;
    if (outErrorUtf8) outErrorUtf8->clear();
    if (slotIdx < 0 || slotIdx >= kTrackCount) return false;
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (!m_Impl || !m_Impl->engineInit) return false;
    return InitSlotInternal(&m_Impl->engine, m_SelfModule, m_Impl->slots[slotIdx],
                            customFilePath, resourceId, outUsedCustom, outErrorUtf8);
}

bool MultiTrackBgmPlayer::GetSlotCustomStatus(int slotIdx, bool& outUsingCustom, std::string& outErrorUtf8) {
    outUsingCustom = false;
    outErrorUtf8.clear();
    if (slotIdx < 0 || slotIdx >= kTrackCount) return false;
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (!m_Impl) return false;
    outUsingCustom = m_Impl->slots[slotIdx].usingCustom;
    outErrorUtf8 = m_Impl->slots[slotIdx].lastErrorUtf8;
    return true;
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

#pragma warning(push, 0)
#undef STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"
#pragma warning(pop)

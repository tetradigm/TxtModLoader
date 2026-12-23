#include "audio_engine.h"
#include "audio_config.h"
#include "fs_utils.h"
#include "logger.h"

#include <objbase.h>

#pragma warning(push, 0)
#define STB_VORBIS_HEADER_ONLY
#include "audio/stb_vorbis.c"
#include "audio/miniaudio.h"
#pragma warning(pop)

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

extern "C" int TML_ReadVorbisLoopTagsW(
    const wchar_t* wpath,
    uint32_t* outSampleRate,
    uint64_t* outTotalFrames,
    int* outHasStart,
    uint64_t* outStart,
    int* outHasLength,
    uint64_t* outLength,
    int* outHasEnd,
    uint64_t* outEnd);

namespace tml::audio {

namespace {

constexpr ma_uint32 kOutputSampleRate = 48000;
constexpr ma_uint32 kOutputChannels = 2;
constexpr ma_uint64 kMixChunkFrames = 1024;

struct LoopTagInfo {
    uint32_t sampleRate = 0;
    uint64_t totalFrames = 0;
    bool hasStart = false;
    uint64_t startFrame = 0;
    bool hasLength = false;
    uint64_t lengthFrames = 0;
    bool hasEnd = false;
    uint64_t endFrame = 0;
};

struct ChannelStream {
    ma_decoder decoder{};
    bool decoderInited = false;
    bool loop = false;
    bool hasCustomLoopEnd = false;
    uint64_t loopStartFrame = 0;
    uint64_t loopEndFrame = 0;
    uint64_t cursorFrame = 0;
};

enum class ChannelState : uint8_t {
    Stopped = 0,
    Playing = 1,
    Pausing = 2,
    Paused = 3,
    Stopping = 4,
};

struct ChannelSlot {
    ChannelStream* stream = nullptr;
    ChannelState state = ChannelState::Stopped;
    float targetVolume = 1.0f;
    float currentGain = 0.0f;
    float fadeTargetGain = 0.0f;
    float fadeStepPerFrame = 0.0f;
    uint64_t fadeFramesRemaining = 0;
};

struct AudioEngineState {
    std::mutex mixerMutex;
    std::mutex retiredMutex;
    std::mutex workerInitMutex;

    ChannelSlot channels[kMaxChannels]{};
    std::vector<ChannelStream*> retiredStreams;

    HANDLE wakeEvent = nullptr;
    HANDLE workerThread = nullptr;
    std::atomic<bool> workerStarted{false};
    std::atomic<bool> shuttingDown{false};
};

// Intentionally leaked on process exit so no static destructor runs COM/WASAPI/thread
// teardown under the Windows loader lock (DLL_PROCESS_DETACH).
std::atomic<bool> g_globalShuttingDown{false};
INIT_ONCE g_stateOnce = INIT_ONCE_STATIC_INIT;
AudioEngineState* g_state = nullptr;

BOOL CALLBACK InitAudioStateOnce(PINIT_ONCE, PVOID, PVOID*) {
    g_state = new AudioEngineState();
    return TRUE;
}

AudioEngineState* GetState(bool create) {
    if (!create) return g_state;
    InitOnceExecuteOnce(&g_stateOnce, InitAudioStateOnce, nullptr, nullptr);
    return g_state;
}

bool IsValidChannel(int ch) {
    return ch >= 0 && ch < kMaxChannels;
}

float ClampVolume(double v) {
    if (!std::isfinite(v)) return 0.0f;
    if (v <= 0.0) return 0.0f;
    if (v >= static_cast<double>(kMaxVolume)) return kMaxVolume;
    return static_cast<float>(v);
}

uint64_t MsToFrames(double ms) {
    if (!std::isfinite(ms) || ms <= 0.0) return 0;
    double frames = ms * static_cast<double>(kOutputSampleRate) / 1000.0;
    if (frames <= 0.0) return 0;
    if (frames >= 1.0e15) return static_cast<uint64_t>(1.0e15);
    return static_cast<uint64_t>(std::llround(frames));
}

uint64_t ScaleFrameToOutput(uint64_t nativeFrame, uint32_t nativeRate) {
    if (nativeRate == 0 || nativeRate == kOutputSampleRate) return nativeFrame;
    double scaled = static_cast<double>(nativeFrame) *
                    static_cast<double>(kOutputSampleRate) /
                    static_cast<double>(nativeRate);
    if (!std::isfinite(scaled) || scaled <= 0.0) return 0;
    return static_cast<uint64_t>(std::llround(scaled));
}

void StartFadeLocked(ChannelSlot& ch, float targetGain, double fadeMs) {
    uint64_t fadeFrames = MsToFrames(fadeMs);
    ch.fadeTargetGain = targetGain;
    if (fadeFrames == 0 || std::fabs(targetGain - ch.currentGain) < 1e-6f) {
        ch.currentGain = targetGain;
        ch.fadeStepPerFrame = 0.0f;
        ch.fadeFramesRemaining = 0;
    } else {
        ch.fadeStepPerFrame = (targetGain - ch.currentGain) / static_cast<float>(fadeFrames);
        ch.fadeFramesRemaining = fadeFrames;
    }
}

void DestroyStream(ChannelStream* s) {
    if (!s) return;
    if (s->decoderInited) {
        ma_decoder_uninit(&s->decoder);
        s->decoderInited = false;
    }
    delete s;
}

void QueueRetired(AudioEngineState* st, ChannelStream* s) {
    if (!st || !s) return;
    {
        std::lock_guard<std::mutex> lock(st->retiredMutex);
        st->retiredStreams.push_back(s);
    }
    if (st->wakeEvent) {
        SetEvent(st->wakeEvent);
    }
}

void DrainRetired(AudioEngineState* st) {
    if (!st) return;
    std::vector<ChannelStream*> local;
    {
        std::lock_guard<std::mutex> lock(st->retiredMutex);
        if (st->retiredStreams.empty()) return;
        local.swap(st->retiredStreams);
    }
    for (ChannelStream* s : local) {
        DestroyStream(s);
    }
}

bool ParseLoopTagBytes(const char* data, size_t len, const char* key, uint64_t& outVal) {
    size_t klen = std::strlen(key);
    if (len <= klen + 1) return false;
    for (size_t i = 0; i < klen; ++i) {
        if (std::tolower(static_cast<unsigned char>(data[i])) !=
            std::tolower(static_cast<unsigned char>(key[i]))) {
            return false;
        }
    }
    if (data[klen] != '=') return false;
    size_t p = klen + 1;
    while (p < len && (data[p] == ' ' || data[p] == '\t')) ++p;
    if (p >= len || data[p] < '0' || data[p] > '9') return false;
    uint64_t val = 0;
    while (p < len && data[p] >= '0' && data[p] <= '9') {
        uint64_t d = static_cast<uint64_t>(data[p] - '0');
        if (val > (UINT64_MAX - d) / 10) break;
        val = val * 10 + d;
        ++p;
    }
    outVal = val;
    return true;
}

bool ReadExact(HANDLE h, void* buf, DWORD bytes) {
    auto* p = static_cast<uint8_t*>(buf);
    DWORD total = 0;
    while (total < bytes) {
        DWORD got = 0;
        if (!ReadFile(h, p + total, bytes - total, &got, nullptr) || got == 0) {
            return false;
        }
        total += got;
    }
    return true;
}

bool SkipBytes(HANDLE h, int64_t count) {
    LARGE_INTEGER dist{};
    dist.QuadPart = count;
    return SetFilePointerEx(h, dist, nullptr, FILE_CURRENT) != FALSE;
}

bool ReadFlacLoopTagsW(const std::wstring& wpath, LoopTagInfo& out) {
    out = LoopTagInfo{};
    LastErrorGuard guard;
    HANDLE h = CreateFileW(
        wpath.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    uint8_t head[4] = {};
    if (!ReadExact(h, head, 4)) {
        CloseHandle(h);
        return false;
    }

    // Skip optional ID3v2 header
    if (head[0] == 'I' && head[1] == 'D' && head[2] == '3') {
        uint8_t rest[6] = {};
        if (!ReadExact(h, rest, 6)) {
            CloseHandle(h);
            return false;
        }
        uint8_t id3Flags = rest[1];
        uint32_t id3Size = (static_cast<uint32_t>(rest[2] & 0x7F) << 21) |
                           (static_cast<uint32_t>(rest[3] & 0x7F) << 14) |
                           (static_cast<uint32_t>(rest[4] & 0x7F) << 7) |
                           static_cast<uint32_t>(rest[5] & 0x7F);
        if ((id3Flags & 0x10) != 0) id3Size += 10;
        if (!SkipBytes(h, static_cast<int64_t>(id3Size)) || !ReadExact(h, head, 4)) {
            CloseHandle(h);
            return false;
        }
    }

    if (head[0] != 'f' || head[1] != 'L' || head[2] != 'a' || head[3] != 'C') {
        CloseHandle(h);
        return false;
    }

    constexpr uint32_t kMaxCommentBlockBytes = 2u * 1024u * 1024u;
    for (int blockIter = 0; blockIter < 128; ++blockIter) {
        uint8_t bh[4] = {};
        if (!ReadExact(h, bh, 4)) break;
        bool isLast = (bh[0] & 0x80) != 0;
        uint8_t blockType = bh[0] & 0x7F;
        uint32_t blockLen = (static_cast<uint32_t>(bh[1]) << 16) |
                            (static_cast<uint32_t>(bh[2]) << 8) |
                            static_cast<uint32_t>(bh[3]);

        if (blockType == 0 && blockLen >= 18) {
            uint8_t si[18] = {};
            if (!ReadExact(h, si, 18)) break;
            out.sampleRate = (static_cast<uint32_t>(si[10]) << 12) |
                             (static_cast<uint32_t>(si[11]) << 4) |
                             (static_cast<uint32_t>(si[12]) >> 4);
            out.totalFrames = (static_cast<uint64_t>(si[13] & 0x0F) << 32) |
                              (static_cast<uint64_t>(si[14]) << 24) |
                              (static_cast<uint64_t>(si[15]) << 16) |
                              (static_cast<uint64_t>(si[16]) << 8) |
                              static_cast<uint64_t>(si[17]);
            if (blockLen > 18 && !SkipBytes(h, static_cast<int64_t>(blockLen - 18))) break;
        } else if (blockType == 4 && blockLen >= 8 && blockLen <= kMaxCommentBlockBytes) {
            std::vector<uint8_t> data(blockLen);
            if (!ReadExact(h, data.data(), blockLen)) break;

            auto readU32LE = [&](size_t off) -> uint32_t {
                return static_cast<uint32_t>(data[off]) |
                       (static_cast<uint32_t>(data[off + 1]) << 8) |
                       (static_cast<uint32_t>(data[off + 2]) << 16) |
                       (static_cast<uint32_t>(data[off + 3]) << 24);
            };

            size_t pos = 0;
            if (pos + 4 <= data.size()) {
                uint32_t vendorLen = readU32LE(pos);
                pos += 4;
                if (vendorLen <= data.size() - pos) {
                    pos += vendorLen;
                    if (pos + 4 <= data.size()) {
                        uint32_t count = readU32LE(pos);
                        pos += 4;
                        for (uint32_t i = 0; i < count && pos + 4 <= data.size(); ++i) {
                            uint32_t clen = readU32LE(pos);
                            pos += 4;
                            if (clen > data.size() - pos) break;
                            const char* entry = reinterpret_cast<const char*>(data.data() + pos);
                            uint64_t val = 0;
                            if (ParseLoopTagBytes(entry, clen, "LOOPSTART", val)) {
                                out.hasStart = true;
                                out.startFrame = val;
                            } else if (ParseLoopTagBytes(entry, clen, "LOOPLENGTH", val)) {
                                out.hasLength = true;
                                out.lengthFrames = val;
                            } else if (ParseLoopTagBytes(entry, clen, "LOOPEND", val)) {
                                out.hasEnd = true;
                                out.endFrame = val;
                            }
                            pos += clen;
                        }
                    }
                }
            }
        } else {
            if (blockLen > 0 && !SkipBytes(h, static_cast<int64_t>(blockLen))) break;
        }

        if (isLast) break;
    }

    CloseHandle(h);
    return true;
}

bool HasExtensionIgnoreCase(const std::wstring& wpath, const wchar_t* ext) {
    size_t dot = wpath.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    return _wcsicmp(wpath.c_str() + dot, ext) == 0;
}

void ResolveLoopPoints(
    const std::wstring& wpath,
    ChannelStream* stream,
    bool loop,
    double loopStartMs,
    double loopEndMs) {
    stream->loop = loop;
    stream->loopStartFrame = 0;
    stream->loopEndFrame = 0;
    stream->hasCustomLoopEnd = false;
    if (!loop) return;

    LoopTagInfo tags{};
    bool gotTags = false;
    if (HasExtensionIgnoreCase(wpath, L".ogg")) {
        int hs = 0, hl = 0, he = 0;
        if (TML_ReadVorbisLoopTagsW(
                wpath.c_str(),
                &tags.sampleRate,
                &tags.totalFrames,
                &hs, &tags.startFrame,
                &hl, &tags.lengthFrames,
                &he, &tags.endFrame)) {
            tags.hasStart = (hs != 0);
            tags.hasLength = (hl != 0);
            tags.hasEnd = (he != 0);
            gotTags = true;
        }
    } else if (HasExtensionIgnoreCase(wpath, L".flac")) {
        gotTags = ReadFlacLoopTagsW(wpath, tags);
    }

    ma_uint32 nativeRate = tags.sampleRate;
    if (nativeRate == 0 && stream->decoder.pBackend != nullptr) {
        ma_data_source_get_data_format(stream->decoder.pBackend, nullptr, nullptr, &nativeRate, nullptr, 0);
    }
    if (nativeRate == 0) {
        nativeRate = kOutputSampleRate;
    }

    if (gotTags) {
        if (tags.hasStart && tags.hasLength && tags.lengthFrames > 0) {
            stream->loopStartFrame = ScaleFrameToOutput(tags.startFrame, nativeRate);
            stream->loopEndFrame = ScaleFrameToOutput(tags.startFrame + tags.lengthFrames, nativeRate);
            stream->hasCustomLoopEnd = true;
        } else if (tags.hasStart && tags.hasEnd && tags.endFrame > tags.startFrame) {
            stream->loopStartFrame = ScaleFrameToOutput(tags.startFrame, nativeRate);
            stream->loopEndFrame = ScaleFrameToOutput(tags.endFrame, nativeRate);
            stream->hasCustomLoopEnd = true;
        } else if (tags.hasStart) {
            stream->loopStartFrame = ScaleFrameToOutput(tags.startFrame, nativeRate);
            stream->hasCustomLoopEnd = false;
        } else if (tags.hasEnd && tags.endFrame > 0) {
            stream->loopStartFrame = 0;
            stream->loopEndFrame = ScaleFrameToOutput(tags.endFrame, nativeRate);
            stream->hasCustomLoopEnd = true;
        }
    }

    if (loopStartMs >= 0.0) {
        stream->loopStartFrame = MsToFrames(loopStartMs);
    }
    if (loopEndMs > 0.0) {
        stream->loopEndFrame = MsToFrames(loopEndMs);
        stream->hasCustomLoopEnd = true;
    }

    ma_uint64 totalFrames = 0;
    if (ma_decoder_get_length_in_pcm_frames(&stream->decoder, &totalFrames) != MA_SUCCESS || totalFrames == 0) {
        if (gotTags && tags.totalFrames > 0) {
            totalFrames = ScaleFrameToOutput(tags.totalFrames, nativeRate);
        }
    }

    if (totalFrames > 0) {
        if (stream->loopStartFrame >= totalFrames) {
            stream->loopStartFrame = 0;
        }
        if (stream->hasCustomLoopEnd && stream->loopEndFrame > totalFrames) {
            stream->loopEndFrame = totalFrames;
        }
    }

    if (stream->hasCustomLoopEnd && stream->loopEndFrame <= stream->loopStartFrame) {
        stream->hasCustomLoopEnd = false;
        stream->loopEndFrame = 0;
    }
}

void AudioDataCallback(ma_device* pDevice, void* pOutput, const void* /*pInput*/, ma_uint32 frameCount) {
    auto* out = static_cast<float*>(pOutput);
    if (!out || frameCount == 0) return;

    const size_t totalSamples = static_cast<size_t>(frameCount) * kOutputChannels;
    if (g_globalShuttingDown.load(std::memory_order_acquire)) {
        std::memset(out, 0, totalSamples * sizeof(float));
        return;
    }

    auto* st = static_cast<AudioEngineState*>(pDevice ? pDevice->pUserData : nullptr);
    if (!st || st->shuttingDown.load(std::memory_order_acquire)) {
        std::memset(out, 0, totalSamples * sizeof(float));
        return;
    }

    std::memset(out, 0, totalSamples * sizeof(float));

    float decodeBuf[kMixChunkFrames * kOutputChannels];
    ChannelStream* toRetire[kMaxChannels]{};
    int retireCount = 0;

    ma_uint64 outPos = 0;
    while (outPos < frameCount) {
        ma_uint64 chunkFrames = std::min<ma_uint64>(kMixChunkFrames, static_cast<ma_uint64>(frameCount) - outPos);
        float* mixDst = out + outPos * kOutputChannels;

        {
            std::lock_guard<std::mutex> lock(st->mixerMutex);
            if (g_globalShuttingDown.load(std::memory_order_acquire) ||
                st->shuttingDown.load(std::memory_order_acquire)) {
                break;
            }

            for (int c = 0; c < kMaxChannels; ++c) {
                ChannelSlot& ch = st->channels[c];
                if (!ch.stream || ch.state == ChannelState::Stopped || ch.state == ChannelState::Paused) {
                    continue;
                }

                ma_uint64 filled = 0;
                bool hitEof = false;
                int zeroProgress = 0;

                while (filled < chunkFrames) {
                    ma_uint64 need = chunkFrames - filled;
                    if (ch.stream->loop && ch.stream->hasCustomLoopEnd) {
                        if (ch.stream->cursorFrame >= ch.stream->loopEndFrame) {
                            ma_result sr = ma_decoder_seek_to_pcm_frame(&ch.stream->decoder, ch.stream->loopStartFrame);
                            if (sr != MA_SUCCESS) {
                                hitEof = true;
                                break;
                            }
                            ch.stream->cursorFrame = ch.stream->loopStartFrame;
                            if (++zeroProgress > 4) {
                                hitEof = true;
                                break;
                            }
                            continue;
                        }
                        ma_uint64 untilLoopEnd = ch.stream->loopEndFrame - ch.stream->cursorFrame;
                        if (need > untilLoopEnd) {
                            need = untilLoopEnd;
                        }
                    }

                    ma_uint64 framesRead = 0;
                    ma_decoder_read_pcm_frames(
                        &ch.stream->decoder,
                        decodeBuf + filled * kOutputChannels,
                        need,
                        &framesRead);

                    ch.stream->cursorFrame += framesRead;
                    filled += framesRead;

                    if (framesRead > 0) {
                        zeroProgress = 0;
                    }

                    if (filled < chunkFrames) {
                        if (ch.stream->loop) {
                            bool reachedEnd = (framesRead < need) ||
                                              (ch.stream->hasCustomLoopEnd &&
                                               ch.stream->cursorFrame >= ch.stream->loopEndFrame);
                            if (reachedEnd) {
                                ma_result sr = ma_decoder_seek_to_pcm_frame(&ch.stream->decoder, ch.stream->loopStartFrame);
                                if (sr != MA_SUCCESS) {
                                    hitEof = true;
                                    break;
                                }
                                ch.stream->cursorFrame = ch.stream->loopStartFrame;
                                if (framesRead == 0 && ++zeroProgress > 4) {
                                    hitEof = true;
                                    break;
                                }
                            } else if (framesRead == 0 && ++zeroProgress > 4) {
                                hitEof = true;
                                break;
                            }
                        } else if (framesRead == 0) {
                            hitEof = true;
                            break;
                        }
                    }
                }

                bool retireNow = false;
                if (ch.fadeFramesRemaining == 0 &&
                    (ch.state == ChannelState::Stopping || ch.state == ChannelState::Pausing)) {
                    ch.currentGain = ch.fadeTargetGain;
                    if (ch.state == ChannelState::Stopping) {
                        ch.state = ChannelState::Stopped;
                        retireNow = true;
                    } else {
                        ch.state = ChannelState::Paused;
                    }
                    filled = 0;
                    hitEof = false;
                }
                for (ma_uint64 i = 0; i < filled; ++i) {
                    float g = ch.currentGain;
                    if (ch.fadeFramesRemaining > 0) {
                        ch.currentGain += ch.fadeStepPerFrame;
                        --ch.fadeFramesRemaining;
                        if (ch.fadeFramesRemaining == 0) {
                            ch.currentGain = ch.fadeTargetGain;
                            g = ch.currentGain;
                            mixDst[i * 2 + 0] += decodeBuf[i * 2 + 0] * g;
                            mixDst[i * 2 + 1] += decodeBuf[i * 2 + 1] * g;
                            if (ch.state == ChannelState::Stopping) {
                                ch.state = ChannelState::Stopped;
                                retireNow = true;
                                break;
                            }
                            if (ch.state == ChannelState::Pausing) {
                                ch.state = ChannelState::Paused;
                                break;
                            }
                            continue;
                        }
                    }
                    mixDst[i * 2 + 0] += decodeBuf[i * 2 + 0] * g;
                    mixDst[i * 2 + 1] += decodeBuf[i * 2 + 1] * g;
                }

                if (!retireNow && hitEof) {
                    ch.state = ChannelState::Stopped;
                    ch.currentGain = 0.0f;
                    ch.fadeFramesRemaining = 0;
                    retireNow = true;
                }

                if (retireNow && ch.stream) {
                    toRetire[retireCount++] = ch.stream;
                    ch.stream = nullptr;
                    ch.fadeFramesRemaining = 0;
                    ch.currentGain = 0.0f;
                }
            }
        }

        outPos += chunkFrames;
    }

    for (size_t i = 0; i < totalSamples; ++i) {
        if (out[i] > 1.0f) out[i] = 1.0f;
        else if (out[i] < -1.0f) out[i] = -1.0f;
    }

    if (retireCount > 0) {
        {
            std::lock_guard<std::mutex> lock(st->retiredMutex);
            for (int i = 0; i < retireCount; ++i) {
                st->retiredStreams.push_back(toRetire[i]);
            }
        }
        if (st->wakeEvent) {
            SetEvent(st->wakeEvent);
        }
    }
}

DWORD WINAPI AudioWorkerProc(LPVOID param) {
    auto* st = static_cast<AudioEngineState*>(param);
    if (!st || g_globalShuttingDown.load(std::memory_order_acquire)) {
        return 0;
    }

    (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    ma_context ctx{};
    ma_device dev{};
    bool ctxInited = false;
    bool devInited = false;

    ma_backend backends[] = { ma_backend_wasapi, ma_backend_null };
    if (!g_globalShuttingDown.load(std::memory_order_acquire) &&
        ma_context_init(backends, 2, nullptr, &ctx) == MA_SUCCESS) {
        ctxInited = true;

        ma_device_config dcfg = ma_device_config_init(ma_device_type_playback);
        dcfg.playback.format = ma_format_f32;
        dcfg.playback.channels = kOutputChannels;
        dcfg.sampleRate = kOutputSampleRate;
        dcfg.dataCallback = AudioDataCallback;
        dcfg.pUserData = st;

        if (ma_device_init(&ctx, &dcfg, &dev) == MA_SUCCESS) {
            devInited = true;
            if (ma_device_start(&dev) != MA_SUCCESS) {
                ma_device_uninit(&dev);
                devInited = false;
            }
        }

        // If WASAPI device init/start failed (e.g., headless system), fall back explicitly to null backend.
        if (!devInited && ctx.backend != ma_backend_null &&
            !g_globalShuttingDown.load(std::memory_order_acquire)) {
            ma_context_uninit(&ctx);
            ctxInited = false;
            ma_backend nullOnly[] = { ma_backend_null };
            if (ma_context_init(nullOnly, 1, nullptr, &ctx) == MA_SUCCESS) {
                ctxInited = true;
                if (ma_device_init(&ctx, &dcfg, &dev) == MA_SUCCESS) {
                    devInited = true;
                    if (ma_device_start(&dev) != MA_SUCCESS) {
                        ma_device_uninit(&dev);
                        devInited = false;
                    }
                }
            }
        }
    }

    if (devInited && ctxInited) {
        logger::LogInfo("[Audio] Initialized playback device (backend=%s, %uHz, %uch)",
                        ma_get_backend_name(ctx.backend), kOutputSampleRate, kOutputChannels);
    } else {
        logger::LogWarn("[Audio] Failed initializing playback device (audio output unavailable).");
    }

    while (!g_globalShuttingDown.load(std::memory_order_acquire) &&
           !st->shuttingDown.load(std::memory_order_acquire)) {
        DrainRetired(st);
        if (st->wakeEvent) {
            WaitForSingleObject(st->wakeEvent, 100);
        } else {
            Sleep(100);
        }
    }

    // Intentionally return immediately without calling ma_device_uninit() / ma_context_uninit() /
    // CoUninitialize(), since process exit may be holding the Windows loader lock.
    return 0;
}

void EnsureWorkerStarted(AudioEngineState* st) {
    if (!st || st->workerStarted.load(std::memory_order_acquire)) return;
    if (g_globalShuttingDown.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(st->workerInitMutex);
    if (st->workerStarted.load(std::memory_order_relaxed)) return;
    if (g_globalShuttingDown.load(std::memory_order_acquire)) return;

    if (!st->wakeEvent) {
        st->wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    st->workerThread = CreateThread(nullptr, 0, AudioWorkerProc, st, 0, nullptr);
    if (st->workerThread) {
        st->workerStarted.store(true, std::memory_order_release);
    }
}

} // namespace

bool Play(
    int channel,
    const std::string& path,
    bool loop,
    double fadeMs,
    double volume,
    double loopStartMs,
    double loopEndMs) {
    LastErrorGuard guard;
    if (!IsValidChannel(channel) || g_globalShuttingDown.load(std::memory_order_acquire)) {
        return false;
    }

    std::wstring wpath = fsutil::ResolveModPath(path);
    if (wpath.empty()) return false;

    DWORD attr = GetFileAttributesW(wpath.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }

    auto* stream = new ChannelStream();
    ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, kOutputChannels, kOutputSampleRate);
    ma_result res = ma_decoder_init_file_w(wpath.c_str(), &cfg, &stream->decoder);
    if (res != MA_SUCCESS) {
        delete stream;
        return false;
    }
    stream->decoderInited = true;
    ResolveLoopPoints(wpath, stream, loop, loopStartMs, loopEndMs);

    float clampedVol = ClampVolume(volume);
    AudioEngineState* st = GetState(true);
    if (!st || g_globalShuttingDown.load(std::memory_order_acquire)) {
        DestroyStream(stream);
        return false;
    }

    ChannelStream* oldStream = nullptr;
    {
        std::lock_guard<std::mutex> lock(st->mixerMutex);
        if (g_globalShuttingDown.load(std::memory_order_acquire)) {
            DestroyStream(stream);
            return false;
        }
        ChannelSlot& ch = st->channels[channel];
        oldStream = ch.stream;
        ch.stream = stream;
        ch.state = ChannelState::Playing;
        ch.targetVolume = clampedVol;
        if (MsToFrames(fadeMs) > 0) {
            ch.currentGain = 0.0f;
            StartFadeLocked(ch, clampedVol, fadeMs);
        } else {
            ch.currentGain = clampedVol;
            ch.fadeTargetGain = clampedVol;
            ch.fadeStepPerFrame = 0.0f;
            ch.fadeFramesRemaining = 0;
        }
    }

    if (oldStream) {
        QueueRetired(st, oldStream);
    }

    EnsureWorkerStarted(st);
    if (st->wakeEvent) {
        SetEvent(st->wakeEvent);
    }
    return true;
}

bool Stop(int channel, double fadeMs) {
    if (!IsValidChannel(channel)) return false;
    AudioEngineState* st = GetState(false);
    if (!st) return false;

    ChannelStream* oldStream = nullptr;
    {
        std::lock_guard<std::mutex> lock(st->mixerMutex);
        ChannelSlot& ch = st->channels[channel];
        if (!ch.stream || ch.state == ChannelState::Stopped) {
            return false;
        }
        if (MsToFrames(fadeMs) == 0 || ch.state == ChannelState::Paused || ch.currentGain <= 1e-6f) {
            oldStream = ch.stream;
            ch.stream = nullptr;
            ch.state = ChannelState::Stopped;
            ch.currentGain = 0.0f;
            ch.fadeTargetGain = 0.0f;
            ch.fadeStepPerFrame = 0.0f;
            ch.fadeFramesRemaining = 0;
        } else {
            ch.state = ChannelState::Stopping;
            StartFadeLocked(ch, 0.0f, fadeMs);
        }
    }

    if (oldStream) {
        QueueRetired(st, oldStream);
    }
    return true;
}

bool Pause(int channel, double fadeMs) {
    if (!IsValidChannel(channel)) return false;
    AudioEngineState* st = GetState(false);
    if (!st) return false;

    std::lock_guard<std::mutex> lock(st->mixerMutex);
    ChannelSlot& ch = st->channels[channel];
    if (!ch.stream || ch.state != ChannelState::Playing) {
        return false;
    }
    if (MsToFrames(fadeMs) == 0 || ch.currentGain <= 1e-6f) {
        ch.state = ChannelState::Paused;
        ch.currentGain = 0.0f;
        ch.fadeTargetGain = 0.0f;
        ch.fadeStepPerFrame = 0.0f;
        ch.fadeFramesRemaining = 0;
    } else {
        ch.state = ChannelState::Pausing;
        StartFadeLocked(ch, 0.0f, fadeMs);
    }
    return true;
}

bool Resume(int channel, double fadeMs) {
    if (!IsValidChannel(channel)) return false;
    AudioEngineState* st = GetState(false);
    if (!st) return false;

    std::lock_guard<std::mutex> lock(st->mixerMutex);
    ChannelSlot& ch = st->channels[channel];
    if (!ch.stream || (ch.state != ChannelState::Paused && ch.state != ChannelState::Pausing)) {
        return false;
    }
    ch.state = ChannelState::Playing;
    StartFadeLocked(ch, ch.targetVolume, fadeMs);
    return true;
}

bool SetVolume(int channel, double volume, double fadeMs) {
    if (!IsValidChannel(channel)) return false;
    AudioEngineState* st = GetState(false);
    if (!st) return false;

    float clampedVol = ClampVolume(volume);
    std::lock_guard<std::mutex> lock(st->mixerMutex);
    ChannelSlot& ch = st->channels[channel];
    ch.targetVolume = clampedVol;
    if (ch.stream && ch.state == ChannelState::Playing) {
        StartFadeLocked(ch, clampedVol, fadeMs);
    }
    return true;
}

bool IsPlaying(int channel) {
    if (!IsValidChannel(channel)) return false;
    AudioEngineState* st = GetState(false);
    if (!st) return false;

    std::lock_guard<std::mutex> lock(st->mixerMutex);
    const ChannelSlot& ch = st->channels[channel];
    return ch.stream != nullptr &&
           (ch.state == ChannelState::Playing ||
            ch.state == ChannelState::Pausing ||
            ch.state == ChannelState::Stopping);
}

void StopAllForReload() {
    AudioEngineState* st = GetState(false);
    if (!st) return;

    ChannelStream* extracted[kMaxChannels]{};
    {
        std::lock_guard<std::mutex> lock(st->mixerMutex);
        for (int c = 0; c < kMaxChannels; ++c) {
            ChannelSlot& ch = st->channels[c];
            extracted[c] = ch.stream;
            ch.stream = nullptr;
            ch.state = ChannelState::Stopped;
            ch.currentGain = 0.0f;
            ch.fadeTargetGain = 0.0f;
            ch.fadeStepPerFrame = 0.0f;
            ch.fadeFramesRemaining = 0;
        }
    }

    for (int c = 0; c < kMaxChannels; ++c) {
        if (extracted[c]) {
            DestroyStream(extracted[c]);
        }
    }
    DrainRetired(st);
}

void BeginShutdownFromDllMain() {
    g_globalShuttingDown.store(true, std::memory_order_release);
    if (g_state) {
        g_state->shuttingDown.store(true, std::memory_order_release);
    }
}

} // namespace tml::audio

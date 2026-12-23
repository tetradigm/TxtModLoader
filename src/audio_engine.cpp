#include "audio_engine.h"
#include "fs_utils.h"
#include "logger.h"
#include "ogg_vorbis_decoder.h"

#pragma warning(push)
#pragma warning(disable: 4201)
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <ksmedia.h>
#pragma warning(pop)

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace tml::audio {

namespace {

constexpr uint32_t kOutputSampleRate = 48000;
constexpr uint32_t kOutputChannels = 2;
constexpr size_t kMixChunkFrames = 1024;
constexpr DWORD kSyncWaitTimeoutMs = 5000;

constexpr GUID kGuidNull = {};

// Verified Windows Media Foundation GUIDs (zero static mfuuid.lib dependency).
constexpr GUID kMfMtMajorType = {
    0x48eba18e, 0xf8c9, 0x4687, { 0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f }
};
constexpr GUID kMfMtSubtype = {
    0xf7e34c9a, 0x42e8, 0x4714, { 0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5 }
};
constexpr GUID kMfMtAudioNumChannels = {
    0x37e48bf5, 0x645e, 0x4c5b, { 0x89, 0xde, 0xad, 0xa9, 0xe2, 0x9b, 0x69, 0x6a }
};
constexpr GUID kMfMtAudioSamplesPerSecond = {
    0x5faeeae7, 0x0290, 0x4c31, { 0x9e, 0x8a, 0xc5, 0x34, 0xf6, 0x8d, 0x9d, 0xba }
};
constexpr GUID kMfMtAudioBitsPerSample = {
    0xf2deb57f, 0x40fa, 0x4764, { 0xaa, 0x33, 0xed, 0x4f, 0x2d, 0x1f, 0xf6, 0x69 }
};
constexpr GUID kMfMediaTypeAudio = {
    0x73647561, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 }
};
constexpr GUID kMfAudioFormatPcm = {
    0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 }
};
constexpr GUID kMfAudioFormatFloat = {
    0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 }
};
constexpr GUID kMfPdDuration = {
    0x6c990d33, 0xbb8e, 0x477a, { 0x85, 0x98, 0x0d, 0x5d, 0x96, 0xfc, 0xd8, 0x8a }
};

constexpr DWORD kMfSourceReaderFirstAudioStream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
constexpr DWORD kMfSourceReaderAllStreams = static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS);
constexpr DWORD kMfSourceReaderMediaSource = static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE);

// ============================================================================
// Runtime System DLL Loader (zero static ole32/mfplat/mfreadwrite imports)
// ============================================================================
using PFN_CoInitializeEx = HRESULT(WINAPI*)(LPVOID, DWORD);
using PFN_CoCreateInstance = HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);
using PFN_CoTaskMemFree = void(WINAPI*)(LPVOID);
using PFN_PropVariantClear = HRESULT(WINAPI*)(PROPVARIANT*);
using PFN_MFStartup = HRESULT(WINAPI*)(ULONG, DWORD);
using PFN_MFCreateMediaType = HRESULT(WINAPI*)(IMFMediaType**);
using PFN_MFCreateSourceReaderFromURL = HRESULT(WINAPI*)(LPCWSTR, IMFAttributes*, IMFSourceReader**);

struct SystemAudioApis {
    std::mutex mutex;
    HMODULE ole32 = nullptr;
    HMODULE mfplat = nullptr;
    HMODULE mfreadwrite = nullptr;

    PFN_CoInitializeEx pfnCoInitializeEx = nullptr;
    PFN_CoCreateInstance pfnCoCreateInstance = nullptr;
    PFN_CoTaskMemFree pfnCoTaskMemFree = nullptr;
    PFN_PropVariantClear pfnPropVariantClear = nullptr;

    PFN_MFStartup pfnMFStartup = nullptr;
    PFN_MFCreateMediaType pfnMFCreateMediaType = nullptr;
    PFN_MFCreateSourceReaderFromURL pfnMFCreateSourceReaderFromURL = nullptr;

    bool oleAttempted = false;
    bool mfAttempted = false;
    bool mfStarted = false;

    static HMODULE LoadSystemDll(const wchar_t* name) {
        wchar_t sysDir[MAX_PATH] = {};
        UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) return nullptr;
        std::wstring path(sysDir, len);
        if (path.back() != L'\\') path.push_back(L'\\');
        path += name;
        return LoadLibraryW(path.c_str());
    }

    bool EnsureOle() {
        std::lock_guard<std::mutex> lock(mutex);
        if (oleAttempted) {
            return pfnCoInitializeEx && pfnCoCreateInstance && pfnCoTaskMemFree && pfnPropVariantClear;
        }
        oleAttempted = true;
        ole32 = LoadSystemDll(L"ole32.dll");
        if (!ole32) return false;
        pfnCoInitializeEx = reinterpret_cast<PFN_CoInitializeEx>(
            reinterpret_cast<void*>(GetProcAddress(ole32, "CoInitializeEx")));
        pfnCoCreateInstance = reinterpret_cast<PFN_CoCreateInstance>(
            reinterpret_cast<void*>(GetProcAddress(ole32, "CoCreateInstance")));
        pfnCoTaskMemFree = reinterpret_cast<PFN_CoTaskMemFree>(
            reinterpret_cast<void*>(GetProcAddress(ole32, "CoTaskMemFree")));
        pfnPropVariantClear = reinterpret_cast<PFN_PropVariantClear>(
            reinterpret_cast<void*>(GetProcAddress(ole32, "PropVariantClear")));
        return pfnCoInitializeEx && pfnCoCreateInstance && pfnCoTaskMemFree && pfnPropVariantClear;
    }

    bool EnsureMf() {
        if (!EnsureOle()) return false;
        std::lock_guard<std::mutex> lock(mutex);
        if (mfAttempted) {
            return mfStarted && pfnMFCreateMediaType && pfnMFCreateSourceReaderFromURL;
        }
        mfAttempted = true;
        mfplat = LoadSystemDll(L"mfplat.dll");
        mfreadwrite = LoadSystemDll(L"mfreadwrite.dll");
        if (!mfplat || !mfreadwrite) return false;
        pfnMFStartup = reinterpret_cast<PFN_MFStartup>(
            reinterpret_cast<void*>(GetProcAddress(mfplat, "MFStartup")));
        pfnMFCreateMediaType = reinterpret_cast<PFN_MFCreateMediaType>(
            reinterpret_cast<void*>(GetProcAddress(mfplat, "MFCreateMediaType")));
        pfnMFCreateSourceReaderFromURL = reinterpret_cast<PFN_MFCreateSourceReaderFromURL>(
            reinterpret_cast<void*>(GetProcAddress(mfreadwrite, "MFCreateSourceReaderFromURL")));
        if (!pfnMFStartup || !pfnMFCreateMediaType || !pfnMFCreateSourceReaderFromURL) {
            return false;
        }
        HRESULT hr = pfnMFStartup(MF_VERSION, MFSTARTUP_LITE);
        if (FAILED(hr)) return false;
        mfStarted = true;
        return true;
    }
};

// ============================================================================
// Common Helpers
// ============================================================================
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

uint64_t ScaleOutputToNative(uint64_t outFrame, uint32_t nativeRate) {
    if (nativeRate == 0 || nativeRate == kOutputSampleRate) return outFrame;
    double scaled = static_cast<double>(outFrame) *
                    static_cast<double>(nativeRate) /
                    static_cast<double>(kOutputSampleRate);
    if (!std::isfinite(scaled) || scaled <= 0.0) return 0;
    return static_cast<uint64_t>(std::llround(scaled));
}

bool HasExtensionIgnoreCase(const std::wstring& wpath, const wchar_t* ext) {
    size_t dot = wpath.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    return _wcsicmp(wpath.c_str() + dot, ext) == 0;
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

uint32_t ReadU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t ReadU16LE(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) |
           static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
}

float DecodeSampleToFloat(const uint8_t* p, uint32_t bitsPerSample, bool isFloat) {
    if (isFloat) {
        if (bitsPerSample == 32) {
            float v = 0.0f;
            std::memcpy(&v, p, 4);
            return std::isfinite(v) ? v : 0.0f;
        }
        if (bitsPerSample == 64) {
            double v = 0.0;
            std::memcpy(&v, p, 8);
            return std::isfinite(v) ? static_cast<float>(v) : 0.0f;
        }
        return 0.0f;
    }
    switch (bitsPerSample) {
        case 8:
            return (static_cast<float>(p[0]) - 128.0f) / 128.0f;
        case 16: {
            int16_t s = static_cast<int16_t>(ReadU16LE(p));
            return static_cast<float>(s) / 32768.0f;
        }
        case 24: {
            int32_t s = static_cast<int32_t>(
                static_cast<uint32_t>(p[0]) |
                (static_cast<uint32_t>(p[1]) << 8) |
                (static_cast<uint32_t>(p[2]) << 16));
            if (s & 0x00800000) s |= ~0x00FFFFFF;
            return static_cast<float>(s) / 8388608.0f;
        }
        case 32: {
            int32_t s = static_cast<int32_t>(ReadU32LE(p));
            return static_cast<float>(static_cast<double>(s) / 2147483648.0);
        }
        default:
            return 0.0f;
    }
}

void DecodeFrameToStereo(
    const uint8_t* framePtr,
    uint32_t channels,
    uint32_t bitsPerSample,
    bool isFloat,
    float& outL,
    float& outR) {
    uint32_t bytesPerSample = bitsPerSample / 8;
    if (channels == 0 || bytesPerSample == 0) {
        outL = 0.0f;
        outR = 0.0f;
        return;
    }
    float ch0 = DecodeSampleToFloat(framePtr, bitsPerSample, isFloat);
    if (channels == 1) {
        outL = ch0;
        outR = ch0;
    } else {
        outL = ch0;
        outR = DecodeSampleToFloat(framePtr + bytesPerSample, bitsPerSample, isFloat);
    }
}

// ============================================================================
// Clean-Room Linear Stereo Resampler
// ============================================================================
class StereoLinearResampler {
public:
    void SetRates(uint32_t inRate, uint32_t outRate) {
        inRate_ = (inRate > 0) ? inRate : outRate;
        outRate_ = (outRate > 0) ? outRate : kOutputSampleRate;
        step_ = static_cast<double>(inRate_) / static_cast<double>(outRate_);
    }

    void Reset() {
        inPos_ = 0;
        inCount_ = 0;
        curL_ = curR_ = nextL_ = nextR_ = 0.0f;
        hasCur_ = false;
        hasNext_ = false;
        srcEof_ = false;
        frac_ = 0.0;
    }

    template <typename PullFn>
    size_t Read(float* outStereo, size_t maxFrames, PullFn&& pullNative) {
        if (maxFrames == 0 || !outStereo) return 0;

        if (inRate_ == outRate_) {
            size_t written = 0;
            while (written < maxFrames) {
                if (inPos_ >= inCount_) {
                    inPos_ = 0;
                    inCount_ = pullNative(inBuf_, kInCapFrames);
                    if (inCount_ == 0) break;
                }
                size_t avail = inCount_ - inPos_;
                size_t take = (avail < (maxFrames - written)) ? avail : (maxFrames - written);
                std::memcpy(outStereo + written * 2, inBuf_ + inPos_ * 2, take * 2 * sizeof(float));
                inPos_ += take;
                written += take;
            }
            return written;
        }

        auto pullOne = [&](float& l, float& r) -> bool {
            if (inPos_ >= inCount_) {
                inPos_ = 0;
                inCount_ = pullNative(inBuf_, kInCapFrames);
                if (inCount_ == 0) return false;
            }
            l = inBuf_[inPos_ * 2 + 0];
            r = inBuf_[inPos_ * 2 + 1];
            ++inPos_;
            return true;
        };

        if (!hasCur_) {
            if (!pullOne(curL_, curR_)) {
                srcEof_ = true;
                return 0;
            }
            hasCur_ = true;
        }
        if (!hasNext_) {
            if (pullOne(nextL_, nextR_)) {
                hasNext_ = true;
            } else {
                nextL_ = curL_;
                nextR_ = curR_;
                hasNext_ = true;
                srcEof_ = true;
            }
        }

        size_t written = 0;
        while (written < maxFrames) {
            float t = static_cast<float>(frac_);
            outStereo[written * 2 + 0] = curL_ + (nextL_ - curL_) * t;
            outStereo[written * 2 + 1] = curR_ + (nextR_ - curR_) * t;
            ++written;

            frac_ += step_;
            while (frac_ >= 1.0) {
                frac_ -= 1.0;
                if (srcEof_) {
                    hasCur_ = false;
                    hasNext_ = false;
                    return written;
                }
                curL_ = nextL_;
                curR_ = nextR_;
                if (!pullOne(nextL_, nextR_)) {
                    nextL_ = curL_;
                    nextR_ = curR_;
                    srcEof_ = true;
                }
            }
        }
        return written;
    }

private:
    static constexpr size_t kInCapFrames = 256;
    uint32_t inRate_ = kOutputSampleRate;
    uint32_t outRate_ = kOutputSampleRate;
    double step_ = 1.0;
    double frac_ = 0.0;
    float inBuf_[kInCapFrames * 2]{};
    size_t inPos_ = 0;
    size_t inCount_ = 0;
    float curL_ = 0.0f;
    float curR_ = 0.0f;
    float nextL_ = 0.0f;
    float nextR_ = 0.0f;
    bool hasCur_ = false;
    bool hasNext_ = false;
    bool srcEof_ = false;
};

// ============================================================================
// Decoder Interface
// ============================================================================
class AudioStreamDecoder {
public:
    virtual ~AudioStreamDecoder() = default;
    virtual uint32_t GetNativeSampleRate() const = 0;
    virtual uint64_t GetTotalOutputFrames() const = 0;
    virtual size_t ReadOutputFrames(float* outStereo, size_t maxFrames) = 0;
    virtual bool SeekToOutputFrame(uint64_t outFrame) = 0;
};

// ============================================================================
// From-Scratch Streaming RIFF/WAVE Decoder
// ============================================================================
class WavStreamDecoder final : public AudioStreamDecoder {
public:
    ~WavStreamDecoder() override {
        if (file_ != INVALID_HANDLE_VALUE) {
            CloseHandle(file_);
            file_ = INVALID_HANDLE_VALUE;
        }
    }

    static std::unique_ptr<WavStreamDecoder> Open(const std::wstring& wpath) {
        LastErrorGuard guard;
        HANDLE h = CreateFileW(
            wpath.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) return nullptr;

        uint8_t riff[12] = {};
        if (!ReadExact(h, riff, 12) ||
            std::memcmp(riff, "RIFF", 4) != 0 ||
            std::memcmp(riff + 8, "WAVE", 4) != 0) {
            CloseHandle(h);
            return nullptr;
        }

        bool foundFmt = false;
        bool foundData = false;
        uint32_t channels = 0;
        uint32_t sampleRate = 0;
        uint32_t blockAlign = 0;
        uint32_t bitsPerSample = 0;
        bool isFloat = false;
        uint64_t dataOffset = 0;
        uint64_t dataSize = 0;

        for (int iter = 0; iter < 256; ++iter) {
            uint8_t chdr[8] = {};
            if (!ReadExact(h, chdr, 8)) break;
            uint32_t chunkSize = ReadU32LE(chdr + 4);
            uint64_t paddedSkip = static_cast<uint64_t>(chunkSize) + (chunkSize & 1u);

            if (std::memcmp(chdr, "fmt ", 4) == 0) {
                if (chunkSize < 16 || chunkSize > 1024) {
                    CloseHandle(h);
                    return nullptr;
                }
                std::vector<uint8_t> fmt(chunkSize);
                if (!ReadExact(h, fmt.data(), chunkSize)) {
                    CloseHandle(h);
                    return nullptr;
                }
                if (chunkSize & 1u) SkipBytes(h, 1);

                uint16_t formatTag = ReadU16LE(fmt.data() + 0);
                channels = ReadU16LE(fmt.data() + 2);
                sampleRate = ReadU32LE(fmt.data() + 4);
                blockAlign = ReadU16LE(fmt.data() + 12);
                bitsPerSample = ReadU16LE(fmt.data() + 14);

                if (formatTag == 1) {
                    isFloat = false;
                } else if (formatTag == 3) {
                    isFloat = true;
                } else if (formatTag == 0xFFFE && chunkSize >= 40) {
                    GUID subFmt{};
                    std::memcpy(&subFmt, fmt.data() + 24, sizeof(GUID));
                    if (std::memcmp(&subFmt, &kMfAudioFormatPcm, sizeof(GUID)) == 0) {
                        isFloat = false;
                    } else if (std::memcmp(&subFmt, &kMfAudioFormatFloat, sizeof(GUID)) == 0) {
                        isFloat = true;
                    } else {
                        CloseHandle(h);
                        return nullptr;
                    }
                } else {
                    // Unsupported compressed WAV tag; caller may fall back to Media Foundation.
                    CloseHandle(h);
                    return nullptr;
                }

                bool validBits = isFloat
                    ? (bitsPerSample == 32 || bitsPerSample == 64)
                    : (bitsPerSample == 8 || bitsPerSample == 16 || bitsPerSample == 24 || bitsPerSample == 32);
                if (!validBits || channels == 0 || channels > 32 || sampleRate == 0 ||
                    sampleRate > 384000 || blockAlign < channels * (bitsPerSample / 8)) {
                    CloseHandle(h);
                    return nullptr;
                }
                foundFmt = true;
            } else if (std::memcmp(chdr, "data", 4) == 0) {
                LARGE_INTEGER curPos{};
                LARGE_INTEGER zero{};
                if (!SetFilePointerEx(h, zero, &curPos, FILE_CURRENT)) {
                    CloseHandle(h);
                    return nullptr;
                }
                dataOffset = static_cast<uint64_t>(curPos.QuadPart);
                dataSize = static_cast<uint64_t>(chunkSize);
                foundData = true;
                if (foundFmt) break;
                if (!SkipBytes(h, static_cast<int64_t>(paddedSkip))) break;
            } else {
                if (!SkipBytes(h, static_cast<int64_t>(paddedSkip))) break;
            }
        }

        if (!foundFmt || !foundData || dataSize < blockAlign) {
            CloseHandle(h);
            return nullptr;
        }

        LARGE_INTEGER startPos{};
        startPos.QuadPart = static_cast<LONGLONG>(dataOffset);
        if (!SetFilePointerEx(h, startPos, nullptr, FILE_BEGIN)) {
            CloseHandle(h);
            return nullptr;
        }

        auto dec = std::make_unique<WavStreamDecoder>();
        dec->file_ = h;
        dec->channels_ = channels;
        dec->nativeRate_ = sampleRate;
        dec->blockAlign_ = blockAlign;
        dec->bitsPerSample_ = bitsPerSample;
        dec->isFloat_ = isFloat;
        dec->dataOffset_ = dataOffset;
        dec->totalNativeFrames_ = dataSize / blockAlign;
        dec->nativeFramesRemaining_ = dec->totalNativeFrames_;
        dec->totalOutFrames_ = ScaleFrameToOutput(dec->totalNativeFrames_, sampleRate);
        dec->resampler_.SetRates(sampleRate, kOutputSampleRate);
        dec->rawBuf_.resize(16384);
        return dec;
    }

    uint32_t GetNativeSampleRate() const override { return nativeRate_; }
    uint64_t GetTotalOutputFrames() const override { return totalOutFrames_; }

    size_t ReadOutputFrames(float* outStereo, size_t maxFrames) override {
        return resampler_.Read(outStereo, maxFrames, [this](float* dstStereo, size_t needFrames) {
            return PullNativeStereo(dstStereo, needFrames);
        });
    }

    bool SeekToOutputFrame(uint64_t outFrame) override {
        uint64_t targetNative = ScaleOutputToNative(outFrame, nativeRate_);
        if (targetNative > totalNativeFrames_) {
            targetNative = totalNativeFrames_;
        }
        LARGE_INTEGER pos{};
        pos.QuadPart = static_cast<LONGLONG>(dataOffset_ + targetNative * blockAlign_);
        if (!SetFilePointerEx(file_, pos, nullptr, FILE_BEGIN)) {
            return false;
        }
        nativeFramesRemaining_ = totalNativeFrames_ - targetNative;
        rawPos_ = 0;
        rawLen_ = 0;
        resampler_.Reset();
        return true;
    }

private:
    size_t PullNativeStereo(float* dstStereo, size_t needFrames) {
        size_t produced = 0;
        while (produced < needFrames && nativeFramesRemaining_ > 0) {
            size_t availBytes = rawLen_ - rawPos_;
            if (availBytes < blockAlign_) {
                if (availBytes > 0) {
                    std::memmove(rawBuf_.data(), rawBuf_.data() + rawPos_, availBytes);
                }
                rawPos_ = 0;
                rawLen_ = availBytes;

                uint64_t maxBytesFromData = nativeFramesRemaining_ * blockAlign_;
                size_t space = rawBuf_.size() - rawLen_;
                if (static_cast<uint64_t>(space) > maxBytesFromData) {
                    space = static_cast<size_t>(maxBytesFromData);
                }
                if (space == 0) break;
                DWORD got = 0;
                if (!ReadFile(file_, rawBuf_.data() + rawLen_, static_cast<DWORD>(space), &got, nullptr) || got == 0) {
                    nativeFramesRemaining_ = 0;
                    break;
                }
                rawLen_ += got;
                availBytes = rawLen_;
                if (availBytes < blockAlign_) break;
            }

            size_t availFrames = availBytes / blockAlign_;
            size_t take = availFrames;
            if (take > needFrames - produced) take = needFrames - produced;
            if (take > nativeFramesRemaining_) take = static_cast<size_t>(nativeFramesRemaining_);

            for (size_t i = 0; i < take; ++i) {
                const uint8_t* fp = rawBuf_.data() + rawPos_ + i * blockAlign_;
                float l = 0.0f, r = 0.0f;
                DecodeFrameToStereo(fp, channels_, bitsPerSample_, isFloat_, l, r);
                dstStereo[(produced + i) * 2 + 0] = l;
                dstStereo[(produced + i) * 2 + 1] = r;
            }

            rawPos_ += take * blockAlign_;
            nativeFramesRemaining_ -= take;
            produced += take;
        }
        return produced;
    }

    HANDLE file_ = INVALID_HANDLE_VALUE;
    uint32_t channels_ = 0;
    uint32_t nativeRate_ = 0;
    uint32_t blockAlign_ = 0;
    uint32_t bitsPerSample_ = 0;
    bool isFloat_ = false;
    uint64_t dataOffset_ = 0;
    uint64_t totalNativeFrames_ = 0;
    uint64_t nativeFramesRemaining_ = 0;
    uint64_t totalOutFrames_ = 0;
    std::vector<uint8_t> rawBuf_;
    size_t rawPos_ = 0;
    size_t rawLen_ = 0;
    StereoLinearResampler resampler_;
};

// ============================================================================
// Windows Media Foundation Streaming Decoder (MTA worker thread only)
// ============================================================================
class MfStreamDecoder final : public AudioStreamDecoder {
public:
    MfStreamDecoder(SystemAudioApis* apis) : apis_(apis) {}

    ~MfStreamDecoder() override {
        if (reader_) {
            reader_->Release();
            reader_ = nullptr;
        }
    }

    static std::unique_ptr<MfStreamDecoder> Open(SystemAudioApis* apis, const std::wstring& wpath) {
        if (!apis || !apis->EnsureMf()) return nullptr;
        auto dec = std::make_unique<MfStreamDecoder>(apis);
        dec->path_ = wpath;
        if (!dec->InitReaderFromPath()) {
            return nullptr;
        }
        logger::LogDebug("[Audio] MF opened '%s' (native=%uHz, out=%uch/%uHz/%ub/%s, totalFrames=%llu)",
                         WideToUtf8(wpath).c_str(),
                         dec->nativeRate_,
                         dec->outChannels_,
                         dec->outSampleRate_,
                         dec->outBits_,
                         dec->isFloat_ ? "f32" : "pcm",
                         static_cast<unsigned long long>(dec->totalOutFrames_));
        return dec;
    }

    uint32_t GetNativeSampleRate() const override { return nativeRate_; }
    uint64_t GetTotalOutputFrames() const override { return totalOutFrames_; }

    size_t ReadOutputFrames(float* outStereo, size_t maxFrames) override {
        return resampler_.Read(outStereo, maxFrames, [this](float* dstStereo, size_t needFrames) {
            return PullNativeStereo(dstStereo, needFrames);
        });
    }

    bool SeekToOutputFrame(uint64_t outFrame) override {
        if (!reader_) return false;
        ResetStreamBuffers();

        PROPVARIANT pos{};
        pos.vt = VT_I8;
        pos.hVal.QuadPart = static_cast<LONGLONG>(std::llround(
            static_cast<double>(outFrame) * 10000000.0 / static_cast<double>(kOutputSampleRate)));
        HRESULT hr = reader_->SetCurrentPosition(kGuidNull, pos);
        if (SUCCEEDED(hr) && ReadNextSampleIntoQueue() && !pcmQueue_.empty()) {
            return true;
        }

        if (!loggedSeekFallback_) {
            loggedSeekFallback_ = true;
            logger::LogDebug("[Audio] MF seek(%llu) returned hr=0x%08lX with 0 frames; using rewind/reopen fallback.",
                             static_cast<unsigned long long>(outFrame),
                             static_cast<unsigned long>(hr));
        }

        // Fallback 1: rewind to 0 via SetCurrentPosition and probe.
        ResetStreamBuffers();
        pos.hVal.QuadPart = 0;
        hr = reader_->SetCurrentPosition(kGuidNull, pos);
        bool primed = SUCCEEDED(hr) && ReadNextSampleIntoQueue() && !pcmQueue_.empty();
        if (!primed) {
            // Fallback 2: reopen the IMFSourceReader cleanly at frame 0.
            reader_->Release();
            reader_ = nullptr;
            ResetStreamBuffers();
            if (!InitReaderFromPath()) {
                logger::LogDebug("[Audio] MF reopen fallback failed for '%s'", WideToUtf8(path_).c_str());
                return false;
            }
            if (!ReadNextSampleIntoQueue() || pcmQueue_.empty()) {
                return false;
            }
        }

        if (outFrame > 0) {
            float skipBuf[256 * kOutputChannels];
            uint64_t remaining = outFrame;
            while (remaining > 0) {
                size_t want = (remaining > 256) ? 256 : static_cast<size_t>(remaining);
                size_t got = ReadOutputFrames(skipBuf, want);
                if (got == 0) break;
                remaining -= got;
            }
        }
        return true;
    }

private:
    void ResetStreamBuffers() {
        pcmQueue_.clear();
        queuePos_ = 0;
        streamEof_ = false;
        decodedNativeFrames_ = 0;
        resampler_.Reset();
    }

    bool InitReaderFromPath() {
        if (!apis_ || !apis_->EnsureMf()) return false;

        IMFSourceReader* reader = nullptr;
        HRESULT hr = apis_->pfnMFCreateSourceReaderFromURL(path_.c_str(), nullptr, &reader);
        if (FAILED(hr) || !reader) {
            logger::LogDebug("[Audio] MFCreateSourceReaderFromURL failed (hr=0x%08lX) for '%s'",
                             static_cast<unsigned long>(hr), WideToUtf8(path_).c_str());
            return false;
        }

        reader->SetStreamSelection(kMfSourceReaderAllStreams, FALSE);
        hr = reader->SetStreamSelection(kMfSourceReaderFirstAudioStream, TRUE);
        if (FAILED(hr)) {
            reader->Release();
            return false;
        }

        uint32_t nativeRate = 0;
        IMFMediaType* nativeType = nullptr;
        if (SUCCEEDED(reader->GetNativeMediaType(kMfSourceReaderFirstAudioStream, 0, &nativeType)) && nativeType) {
            UINT32 sr = 0;
            if (SUCCEEDED(nativeType->GetUINT32(kMfMtAudioSamplesPerSecond, &sr))) {
                nativeRate = sr;
            }
            nativeType->Release();
        }

        uint64_t totalOutFrames = 0;
        PROPVARIANT durVar{};
        if (SUCCEEDED(reader->GetPresentationAttribute(kMfSourceReaderMediaSource, kMfPdDuration, &durVar))) {
            int64_t hns = 0;
            if (durVar.vt == VT_UI8) hns = static_cast<int64_t>(durVar.uhVal.QuadPart);
            else if (durVar.vt == VT_I8) hns = durVar.hVal.QuadPart;
            if (hns > 0) {
                totalOutFrames = static_cast<uint64_t>(std::llround(
                    static_cast<double>(hns) * static_cast<double>(kOutputSampleRate) / 10000000.0));
            }
            apis_->pfnPropVariantClear(&durVar);
        }

        auto trySetSubtype = [&](const GUID& subtype, UINT32 bitsIfPcm) -> bool {
            IMFMediaType* reqType = nullptr;
            if (FAILED(apis_->pfnMFCreateMediaType(&reqType)) || !reqType) return false;
            HRESULT shr = reqType->SetGUID(kMfMtMajorType, kMfMediaTypeAudio);
            if (SUCCEEDED(shr)) shr = reqType->SetGUID(kMfMtSubtype, subtype);
            if (SUCCEEDED(shr) && bitsIfPcm > 0) {
                shr = reqType->SetUINT32(kMfMtAudioBitsPerSample, bitsIfPcm);
            }
            if (SUCCEEDED(shr)) {
                shr = reader->SetCurrentMediaType(kMfSourceReaderFirstAudioStream, nullptr, reqType);
            }
            reqType->Release();
            return SUCCEEDED(shr);
        };

        if (!trySetSubtype(kMfAudioFormatFloat, 0) && !trySetSubtype(kMfAudioFormatPcm, 16)) {
            reader->Release();
            return false;
        }

        reader_ = reader;
        nativeRate_ = nativeRate;
        totalOutFrames_ = totalOutFrames;
        ResetStreamBuffers();
        if (!RefreshOutputFormat()) {
            reader_->Release();
            reader_ = nullptr;
            return false;
        }
        if (nativeRate_ == 0) {
            nativeRate_ = outSampleRate_;
        }
        return true;
    }

    bool RefreshOutputFormat() {
        IMFMediaType* curType = nullptr;
        if (FAILED(reader_->GetCurrentMediaType(kMfSourceReaderFirstAudioStream, &curType)) || !curType) {
            return false;
        }
        GUID subtype{};
        UINT32 ch = 0, sr = 0, bits = 0;
        bool ok = SUCCEEDED(curType->GetGUID(kMfMtSubtype, &subtype)) &&
                  SUCCEEDED(curType->GetUINT32(kMfMtAudioNumChannels, &ch)) &&
                  SUCCEEDED(curType->GetUINT32(kMfMtAudioSamplesPerSecond, &sr)) &&
                  SUCCEEDED(curType->GetUINT32(kMfMtAudioBitsPerSample, &bits));
        curType->Release();
        if (!ok || ch == 0 || sr == 0) return false;

        bool isFloat = (std::memcmp(&subtype, &kMfAudioFormatFloat, sizeof(GUID)) == 0);
        bool isPcm = (std::memcmp(&subtype, &kMfAudioFormatPcm, sizeof(GUID)) == 0);
        if (!isFloat && !isPcm) return false;

        bool validBits = isFloat
            ? (bits == 32 || bits == 64)
            : (bits == 8 || bits == 16 || bits == 24 || bits == 32);
        if (!validBits) return false;

        outChannels_ = ch;
        outSampleRate_ = sr;
        outBits_ = bits;
        isFloat_ = isFloat;
        resampler_.SetRates(outSampleRate_, kOutputSampleRate);
        return true;
    }

    bool ReadNextSampleIntoQueue() {
        if (streamEof_ || !reader_) return false;
        int emptyReads = 0;
        while (true) {
            DWORD flags = 0;
            IMFSample* sample = nullptr;
            HRESULT hr = reader_->ReadSample(
                kMfSourceReaderFirstAudioStream, 0, nullptr, &flags, nullptr, &sample);
            if (FAILED(hr)) {
                logger::LogDebug("[Audio] MF ReadSample failed (hr=0x%08lX) for '%s'",
                                 static_cast<unsigned long>(hr), WideToUtf8(path_).c_str());
                streamEof_ = true;
                return false;
            }
            if ((flags & MF_SOURCE_READERF_ERROR) != 0) {
                logger::LogDebug("[Audio] MF ReadSample reported MF_SOURCE_READERF_ERROR (flags=0x%lX) for '%s'",
                                 static_cast<unsigned long>(flags), WideToUtf8(path_).c_str());
                streamEof_ = true;
                if (sample) sample->Release();
                return false;
            }
            if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0) {
                RefreshOutputFormat();
            }
            if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) {
                streamEof_ = true;
                if (decodedNativeFrames_ == 0 && !loggedZeroFrameEof_) {
                    loggedZeroFrameEof_ = true;
                    logger::LogDebug("[Audio] MF ENDOFSTREAM with 0 decoded frames (flags=0x%lX) for '%s'",
                                     static_cast<unsigned long>(flags), WideToUtf8(path_).c_str());
                }
            }
            if (!sample) {
                if (streamEof_) return false;
                if (++emptyReads >= 32) {
                    logger::LogDebug("[Audio] MF ReadSample hit 32 consecutive null samples for '%s'",
                                     WideToUtf8(path_).c_str());
                    streamEof_ = true;
                    return false;
                }
                continue;
            }
            emptyReads = 0;

            size_t frames = 0;
            IMFMediaBuffer* buf = nullptr;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                BYTE* data = nullptr;
                DWORD curLen = 0;
                if (SUCCEEDED(buf->Lock(&data, nullptr, &curLen)) && data && curLen > 0) {
                    uint32_t frameBytes = outChannels_ * (outBits_ / 8);
                    if (frameBytes > 0) {
                        frames = curLen / frameBytes;
                        pcmQueue_.resize(frames * 2);
                        queuePos_ = 0;
                        for (size_t i = 0; i < frames; ++i) {
                            float l = 0.0f, r = 0.0f;
                            DecodeFrameToStereo(data + i * frameBytes, outChannels_, outBits_, isFloat_, l, r);
                            pcmQueue_[i * 2 + 0] = l;
                            pcmQueue_[i * 2 + 1] = r;
                        }
                        decodedNativeFrames_ += frames;
                    }
                    buf->Unlock();
                }
                buf->Release();
            }
            sample->Release();

            if (frames > 0) {
                return true;
            }
            if (streamEof_) {
                return false;
            }
            if (++emptyReads >= 32) {
                logger::LogDebug("[Audio] MF ReadSample hit 32 consecutive empty samples for '%s'",
                                 WideToUtf8(path_).c_str());
                streamEof_ = true;
                return false;
            }
        }
    }

    size_t PullNativeStereo(float* dstStereo, size_t needFrames) {
        size_t produced = 0;
        while (produced < needFrames) {
            size_t availFrames = (pcmQueue_.size() - queuePos_) / 2;
            if (availFrames > 0) {
                size_t take = availFrames;
                if (take > needFrames - produced) take = needFrames - produced;
                std::memcpy(
                    dstStereo + produced * 2,
                    pcmQueue_.data() + queuePos_,
                    take * 2 * sizeof(float));
                queuePos_ += take * 2;
                produced += take;
                if (queuePos_ >= pcmQueue_.size()) {
                    pcmQueue_.clear();
                    queuePos_ = 0;
                }
                continue;
            }

            if (!ReadNextSampleIntoQueue()) {
                break;
            }
        }
        return produced;
    }

    SystemAudioApis* apis_ = nullptr;
    std::wstring path_;
    IMFSourceReader* reader_ = nullptr;
    uint32_t nativeRate_ = 0;
    uint32_t outChannels_ = 0;
    uint32_t outSampleRate_ = kOutputSampleRate;
    uint32_t outBits_ = 0;
    bool isFloat_ = false;
    uint64_t totalOutFrames_ = 0;
    uint64_t decodedNativeFrames_ = 0;
    bool loggedSeekFallback_ = false;
    bool loggedZeroFrameEof_ = false;
    std::vector<float> pcmQueue_;
    size_t queuePos_ = 0;
    bool streamEof_ = false;
    StereoLinearResampler resampler_;
};

// ============================================================================
// Clean-Room Ogg Vorbis I Streaming Decoder Wrapper
// ============================================================================
class OggVorbisStreamDecoder final : public AudioStreamDecoder {
public:
    static std::unique_ptr<OggVorbisStreamDecoder> Open(const std::wstring& wpath, std::string* outError = nullptr) {
        auto stream = ogg::OggVorbisStream::Open(wpath, outError);
        if (!stream) return nullptr;
        auto dec = std::make_unique<OggVorbisStreamDecoder>();
        dec->stream_ = std::move(stream);
        dec->nativeRate_ = dec->stream_->SampleRate();
        dec->totalOutFrames_ = ScaleFrameToOutput(dec->stream_->TotalNativeFrames(), dec->nativeRate_);
        dec->resampler_.SetRates(dec->nativeRate_, kOutputSampleRate);
        return dec;
    }

    uint32_t GetNativeSampleRate() const override { return nativeRate_; }
    uint64_t GetTotalOutputFrames() const override { return totalOutFrames_; }
    const ogg::LoopTags& GetLoopTags() const { return stream_->GetLoopTags(); }

    size_t ReadOutputFrames(float* outStereo, size_t maxFrames) override {
        return resampler_.Read(outStereo, maxFrames, [this](float* dstStereo, size_t needFrames) {
            return stream_->ReadStereoFloat(dstStereo, needFrames);
        });
    }

    bool SeekToOutputFrame(uint64_t outFrame) override {
        uint64_t targetNative = ScaleOutputToNative(outFrame, nativeRate_);
        if (!stream_->SeekToNativeFrame(targetNative)) {
            return false;
        }
        resampler_.Reset();
        return true;
    }

private:
    std::unique_ptr<ogg::OggVorbisStream> stream_;
    uint32_t nativeRate_ = kOutputSampleRate;
    uint64_t totalOutFrames_ = 0;
    StereoLinearResampler resampler_;
};

// ============================================================================
// FLAC Loop Metadata Tag Parser (PCM sample frames)
// ============================================================================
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

bool ReadFlacLoopTagsW(const std::wstring& wpath, LoopTagInfo& out) {
    constexpr uint8_t kFlacBlockStreamInfo = 0;
    constexpr uint8_t kFlacBlockTagComments = 4;
    constexpr uint32_t kMaxTagBlockBytes = 2u * 1024u * 1024u;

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

    for (int blockIter = 0; blockIter < 128; ++blockIter) {
        uint8_t bh[4] = {};
        if (!ReadExact(h, bh, 4)) break;
        bool isLast = (bh[0] & 0x80) != 0;
        uint8_t blockType = bh[0] & 0x7F;
        uint32_t blockLen = (static_cast<uint32_t>(bh[1]) << 16) |
                            (static_cast<uint32_t>(bh[2]) << 8) |
                            static_cast<uint32_t>(bh[3]);

        if (blockType == kFlacBlockStreamInfo && blockLen >= 18) {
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
        } else if (blockType == kFlacBlockTagComments && blockLen >= 8 && blockLen <= kMaxTagBlockBytes) {
            std::vector<uint8_t> data(blockLen);
            if (!ReadExact(h, data.data(), blockLen)) break;

            size_t pos = 0;
            if (pos + 4 <= data.size()) {
                uint32_t vendorLen = ReadU32LE(data.data() + pos);
                pos += 4;
                if (vendorLen <= data.size() - pos) {
                    pos += vendorLen;
                    if (pos + 4 <= data.size()) {
                        uint32_t count = ReadU32LE(data.data() + pos);
                        pos += 4;
                        for (uint32_t i = 0; i < count && pos + 4 <= data.size(); ++i) {
                            uint32_t clen = ReadU32LE(data.data() + pos);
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

// ============================================================================
// Channel State & Engine Structs
// ============================================================================
struct ChannelStream {
    std::unique_ptr<AudioStreamDecoder> decoder;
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

struct OpenMfRequest {
    std::wstring path;
    std::unique_ptr<AudioStreamDecoder> result;
    HANDLE doneEvent = nullptr;
};

struct AudioEngineState {
    SystemAudioApis apis;
    std::mutex mixerMutex;
    std::mutex retiredMutex;
    std::mutex workerInitMutex;
    std::mutex playbackInitMutex;
    std::mutex mfReqMutex;
    std::mutex drainMutex;

    ChannelSlot channels[kMaxChannels]{};
    std::vector<ChannelStream*> retiredStreams;

    // Dedicated MTA worker thread (MF decode open + off-callback decoder teardown)
    HANDLE workerWakeEvent = nullptr;
    HANDLE workerThread = nullptr;
    std::atomic<bool> workerStarted{false};
    OpenMfRequest* pendingMfReq = nullptr;
    HANDLE drainDoneEvent = nullptr;
    std::atomic<bool> drainRequested{false};

    // Dedicated MTA WASAPI / Null playback thread
    HANDLE playbackThread = nullptr;
    std::atomic<bool> playbackStarted{false};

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
    if (!loop || !stream->decoder) return;

    LoopTagInfo tags{};
    bool gotTags = false;
    if (HasExtensionIgnoreCase(wpath, L".flac")) {
        gotTags = ReadFlacLoopTagsW(wpath, tags);
    } else if (HasExtensionIgnoreCase(wpath, L".ogg")) {
        auto* oggDec = static_cast<OggVorbisStreamDecoder*>(stream->decoder.get());
        if (oggDec) {
            const ogg::LoopTags& ot = oggDec->GetLoopTags();
            tags.sampleRate = oggDec->GetNativeSampleRate();
            tags.hasStart = ot.hasStart;
            tags.startFrame = ot.startFrame;
            tags.hasLength = ot.hasLength;
            tags.lengthFrames = ot.lengthFrames;
            tags.hasEnd = ot.hasEnd;
            tags.endFrame = ot.endFrame;
            gotTags = (ot.hasStart || ot.hasLength || ot.hasEnd);
        }
    }

    uint32_t nativeRate = tags.sampleRate;
    if (nativeRate == 0) nativeRate = stream->decoder->GetNativeSampleRate();
    if (nativeRate == 0) nativeRate = kOutputSampleRate;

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

    uint64_t totalFrames = stream->decoder->GetTotalOutputFrames();
    if (totalFrames == 0 && gotTags && tags.totalFrames > 0) {
        totalFrames = ScaleFrameToOutput(tags.totalFrames, nativeRate);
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

void QueueRetired(AudioEngineState* st, ChannelStream* s) {
    if (!st || !s) return;
    {
        std::lock_guard<std::mutex> lock(st->retiredMutex);
        st->retiredStreams.push_back(s);
    }
    if (st->workerWakeEvent) {
        SetEvent(st->workerWakeEvent);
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
        delete s;
    }
}

// ============================================================================
// 8-Channel Mixer
// ============================================================================
void MixFrames(AudioEngineState* st, float* out, uint32_t frameCount) {
    if (!out || frameCount == 0) return;

    const size_t totalSamples = static_cast<size_t>(frameCount) * kOutputChannels;
    if (!st || g_globalShuttingDown.load(std::memory_order_acquire) ||
        st->shuttingDown.load(std::memory_order_acquire)) {
        std::memset(out, 0, totalSamples * sizeof(float));
        return;
    }

    std::memset(out, 0, totalSamples * sizeof(float));

    float decodeBuf[kMixChunkFrames * kOutputChannels];
    ChannelStream* toRetire[kMaxChannels]{};
    int retireCount = 0;

    uint32_t outPos = 0;
    while (outPos < frameCount) {
        size_t chunkFrames = frameCount - outPos;
        if (chunkFrames > kMixChunkFrames) chunkFrames = kMixChunkFrames;
        float* mixDst = out + static_cast<size_t>(outPos) * kOutputChannels;

        {
            std::lock_guard<std::mutex> lock(st->mixerMutex);
            if (g_globalShuttingDown.load(std::memory_order_acquire) ||
                st->shuttingDown.load(std::memory_order_acquire)) {
                break;
            }

            for (int c = 0; c < kMaxChannels; ++c) {
                ChannelSlot& ch = st->channels[c];
                if (!ch.stream || !ch.stream->decoder ||
                    ch.state == ChannelState::Stopped || ch.state == ChannelState::Paused) {
                    continue;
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
                    if (retireNow && ch.stream) {
                        toRetire[retireCount++] = ch.stream;
                        ch.stream = nullptr;
                        ch.currentGain = 0.0f;
                    }
                    continue;
                }

                size_t filled = 0;
                bool hitEof = false;
                int zeroProgress = 0;

                while (filled < chunkFrames) {
                    size_t need = chunkFrames - filled;
                    if (ch.stream->loop && ch.stream->hasCustomLoopEnd) {
                        if (ch.stream->cursorFrame >= ch.stream->loopEndFrame) {
                            if (!ch.stream->decoder->SeekToOutputFrame(ch.stream->loopStartFrame)) {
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
                        uint64_t untilLoopEnd = ch.stream->loopEndFrame - ch.stream->cursorFrame;
                        if (static_cast<uint64_t>(need) > untilLoopEnd) {
                            need = static_cast<size_t>(untilLoopEnd);
                        }
                    }

                    size_t framesRead = ch.stream->decoder->ReadOutputFrames(
                        decodeBuf + filled * kOutputChannels, need);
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
                                if (!ch.stream->decoder->SeekToOutputFrame(ch.stream->loopStartFrame)) {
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

                for (size_t i = 0; i < filled; ++i) {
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

        outPos += static_cast<uint32_t>(chunkFrames);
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
        if (st->workerWakeEvent) {
            SetEvent(st->workerWakeEvent);
        }
    }
}

// ============================================================================
// Dedicated MTA Worker Thread (Media Foundation + Off-Callback Teardown)
// ============================================================================
DWORD WINAPI AudioWorkerProc(LPVOID param) {
    auto* st = static_cast<AudioEngineState*>(param);
    if (!st || g_globalShuttingDown.load(std::memory_order_acquire)) {
        return 0;
    }

    if (st->apis.EnsureOle()) {
        (void)st->apis.pfnCoInitializeEx(nullptr, COINIT_MULTITHREADED);
    }

    while (!g_globalShuttingDown.load(std::memory_order_acquire) &&
           !st->shuttingDown.load(std::memory_order_acquire)) {
        OpenMfRequest* req = nullptr;
        {
            std::lock_guard<std::mutex> lock(st->mfReqMutex);
            req = st->pendingMfReq;
            st->pendingMfReq = nullptr;
        }
        if (req) {
            req->result = MfStreamDecoder::Open(&st->apis, req->path);
            if (req->doneEvent) SetEvent(req->doneEvent);
        }

        DrainRetired(st);

        if (st->drainRequested.exchange(false, std::memory_order_acq_rel)) {
            if (st->drainDoneEvent) SetEvent(st->drainDoneEvent);
        }

        if (st->workerWakeEvent) {
            WaitForSingleObject(st->workerWakeEvent, 100);
        } else {
            Sleep(100);
        }
    }

    // Wake any synchronous caller racing with shutdown so nothing hangs.
    {
        std::lock_guard<std::mutex> lock(st->mfReqMutex);
        if (st->pendingMfReq && st->pendingMfReq->doneEvent) {
            SetEvent(st->pendingMfReq->doneEvent);
            st->pendingMfReq = nullptr;
        }
    }
    if (st->drainDoneEvent) {
        SetEvent(st->drainDoneEvent);
    }
    // Intentionally skip MFShutdown() / CoUninitialize() during process exit.
    return 0;
}

void EnsureWorkerStarted(AudioEngineState* st) {
    if (!st || st->workerStarted.load(std::memory_order_acquire)) return;
    if (g_globalShuttingDown.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(st->workerInitMutex);
    if (st->workerStarted.load(std::memory_order_relaxed)) return;
    if (g_globalShuttingDown.load(std::memory_order_acquire)) return;

    if (!st->workerWakeEvent) {
        st->workerWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (!st->drainDoneEvent) {
        st->drainDoneEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    st->workerThread = CreateThread(nullptr, 0, AudioWorkerProc, st, 0, nullptr);
    if (st->workerThread) {
        st->workerStarted.store(true, std::memory_order_release);
    }
}

// ============================================================================
// Dedicated MTA WASAPI / Null Playback Thread
// ============================================================================
WAVEFORMATEXTENSIBLE MakeFloatFormat() {
    WAVEFORMATEXTENSIBLE wfx{};
    wfx.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wfx.Format.nChannels = static_cast<WORD>(kOutputChannels);
    wfx.Format.nSamplesPerSec = kOutputSampleRate;
    wfx.Format.wBitsPerSample = 32;
    wfx.Format.nBlockAlign = static_cast<WORD>(kOutputChannels * 4);
    wfx.Format.nAvgBytesPerSec = kOutputSampleRate * wfx.Format.nBlockAlign;
    wfx.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wfx.Samples.wValidBitsPerSample = 32;
    wfx.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    wfx.SubFormat = kMfAudioFormatFloat;
    return wfx;
}

bool TryInitWasapi(
    SystemAudioApis& apis,
    bool eventDriven,
    IMMDevice*& outDev,
    IAudioClient*& outClient,
    IAudioRenderClient*& outRender,
    HANDLE& outEvent,
    UINT32& outBufFrames) {
    outDev = nullptr;
    outClient = nullptr;
    outRender = nullptr;
    outEvent = nullptr;
    outBufFrames = 0;

    if (!apis.EnsureOle()) return false;

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = apis.pfnCoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator),
        reinterpret_cast<void**>(&enumerator));
    if (FAILED(hr) || !enumerator) return false;

    hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &outDev);
    enumerator->Release();
    if (FAILED(hr) || !outDev) return false;

    hr = outDev->Activate(
        __uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&outClient));
    if (FAILED(hr) || !outClient) {
        outDev->Release();
        outDev = nullptr;
        return false;
    }

    WAVEFORMATEXTENSIBLE wfxExt = MakeFloatFormat();
    WAVEFORMATEX wfxPlain{};
    wfxPlain.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wfxPlain.nChannels = static_cast<WORD>(kOutputChannels);
    wfxPlain.nSamplesPerSec = kOutputSampleRate;
    wfxPlain.wBitsPerSample = 32;
    wfxPlain.nBlockAlign = static_cast<WORD>(kOutputChannels * 4);
    wfxPlain.nAvgBytesPerSec = kOutputSampleRate * wfxPlain.nBlockAlign;

    DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (eventDriven) flags |= AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    constexpr REFERENCE_TIME kBufferDuration = 400000; // 40 ms in 100ns units

    hr = outClient->Initialize(
        AUDCLNT_SHAREMODE_SHARED, flags, kBufferDuration, 0, &wfxExt.Format, nullptr);
    if (FAILED(hr)) {
        hr = outClient->Initialize(
            AUDCLNT_SHAREMODE_SHARED, flags, kBufferDuration, 0, &wfxPlain, nullptr);
    }
    if (FAILED(hr)) {
        outClient->Release();
        outDev->Release();
        outClient = nullptr;
        outDev = nullptr;
        return false;
    }

    if (eventDriven) {
        outEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!outEvent || FAILED(outClient->SetEventHandle(outEvent))) {
            if (outEvent) { CloseHandle(outEvent); outEvent = nullptr; }
            outClient->Release();
            outDev->Release();
            outClient = nullptr;
            outDev = nullptr;
            return false;
        }
    }

    if (FAILED(outClient->GetBufferSize(&outBufFrames)) || outBufFrames == 0) {
        if (outEvent) { CloseHandle(outEvent); outEvent = nullptr; }
        outClient->Release();
        outDev->Release();
        outClient = nullptr;
        outDev = nullptr;
        return false;
    }

    hr = outClient->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&outRender));
    if (FAILED(hr) || !outRender) {
        if (outEvent) { CloseHandle(outEvent); outEvent = nullptr; }
        outClient->Release();
        outDev->Release();
        outClient = nullptr;
        outDev = nullptr;
        return false;
    }

    // Pre-fill initial buffer with silence before starting.
    BYTE* data = nullptr;
    if (SUCCEEDED(outRender->GetBuffer(outBufFrames, &data)) && data) {
        std::memset(data, 0, static_cast<size_t>(outBufFrames) * kOutputChannels * sizeof(float));
        outRender->ReleaseBuffer(outBufFrames, 0);
    }

    if (FAILED(outClient->Start())) {
        outRender->Release();
        if (outEvent) { CloseHandle(outEvent); outEvent = nullptr; }
        outClient->Release();
        outDev->Release();
        outRender = nullptr;
        outClient = nullptr;
        outDev = nullptr;
        return false;
    }

    return true;
}

DWORD WINAPI PlaybackProc(LPVOID param) {
    auto* st = static_cast<AudioEngineState*>(param);
    if (!st || g_globalShuttingDown.load(std::memory_order_acquire)) {
        return 0;
    }

    if (st->apis.EnsureOle()) {
        (void)st->apis.pfnCoInitializeEx(nullptr, COINIT_MULTITHREADED);
    }

    IMMDevice* dev = nullptr;
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    HANDLE ev = nullptr;
    UINT32 bufFrames = 0;
    bool usingWasapi = false;
    bool eventDriven = false;

    if (!g_globalShuttingDown.load(std::memory_order_acquire)) {
        if (TryInitWasapi(st->apis, true, dev, client, render, ev, bufFrames)) {
            usingWasapi = true;
            eventDriven = true;
            logger::LogInfo("[Audio] Initialized playback device (backend=WASAPI, %uHz, %uch)",
                            kOutputSampleRate, kOutputChannels);
        } else if (TryInitWasapi(st->apis, false, dev, client, render, ev, bufFrames)) {
            usingWasapi = true;
            eventDriven = false;
            logger::LogInfo("[Audio] Initialized playback device (backend=WASAPI-Timer, %uHz, %uch)",
                            kOutputSampleRate, kOutputChannels);
        } else {
            logger::LogInfo("[Audio] Initialized playback device (backend=Null, %uHz, %uch)",
                            kOutputSampleRate, kOutputChannels);
        }
    }

    if (usingWasapi) {
        while (!g_globalShuttingDown.load(std::memory_order_acquire) &&
               !st->shuttingDown.load(std::memory_order_acquire)) {
            if (eventDriven) {
                DWORD wr = WaitForSingleObject(ev, 50);
                if (wr != WAIT_OBJECT_0 && wr != WAIT_TIMEOUT) break;
            } else {
                Sleep(10);
            }
            if (g_globalShuttingDown.load(std::memory_order_acquire) ||
                st->shuttingDown.load(std::memory_order_acquire)) {
                break;
            }

            UINT32 padding = 0;
            HRESULT hr = client->GetCurrentPadding(&padding);
            if (FAILED(hr)) {
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED &&
                    !g_globalShuttingDown.load(std::memory_order_acquire) &&
                    !st->shuttingDown.load(std::memory_order_acquire)) {
                    logger::LogWarn("[Audio] WASAPI device invalidated; falling back to Null output.");
                    client->Stop();
                    render->Release();
                    client->Release();
                    dev->Release();
                    if (ev) { CloseHandle(ev); ev = nullptr; }
                    render = nullptr;
                    client = nullptr;
                    dev = nullptr;
                    usingWasapi = false;
                    break;
                }
                break;
            }

            if (padding >= bufFrames) continue;
            UINT32 avail = bufFrames - padding;
            BYTE* data = nullptr;
            hr = render->GetBuffer(avail, &data);
            if (FAILED(hr) || !data) continue;
            MixFrames(st, reinterpret_cast<float*>(data), avail);
            render->ReleaseBuffer(avail, 0);
        }
    }

    // Null fallback keeps channel states, EOF, fades, and loops advancing when no audio endpoint exists.
    if (!usingWasapi &&
        !g_globalShuttingDown.load(std::memory_order_acquire) &&
        !st->shuttingDown.load(std::memory_order_acquire)) {
        constexpr uint32_t kNullChunk = 480; // 10 ms at 48 kHz
        float nullBuf[kNullChunk * kOutputChannels];
        while (!g_globalShuttingDown.load(std::memory_order_acquire) &&
               !st->shuttingDown.load(std::memory_order_acquire)) {
            MixFrames(st, nullBuf, kNullChunk);
            Sleep(10);
        }
    }

    // Intentionally skip IAudioClient::Stop / Release / CoUninitialize during process exit
    // to avoid deadlocks under the Windows loader lock.
    return 0;
}

void EnsurePlaybackStarted(AudioEngineState* st) {
    if (!st || st->playbackStarted.load(std::memory_order_acquire)) return;
    if (g_globalShuttingDown.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(st->playbackInitMutex);
    if (st->playbackStarted.load(std::memory_order_relaxed)) return;
    if (g_globalShuttingDown.load(std::memory_order_acquire)) return;

    st->playbackThread = CreateThread(nullptr, 0, PlaybackProc, st, 0, nullptr);
    if (st->playbackThread) {
        st->playbackStarted.store(true, std::memory_order_release);
    }
}

std::unique_ptr<AudioStreamDecoder> OpenViaMediaFoundationWorker(
    AudioEngineState* st,
    const std::wstring& wpath) {
    if (!st || g_globalShuttingDown.load(std::memory_order_acquire)) return nullptr;
    EnsureWorkerStarted(st);
    if (!st->workerStarted.load(std::memory_order_acquire) || !st->workerWakeEvent) {
        return nullptr;
    }

    std::lock_guard<std::mutex> callLock(st->drainMutex);
    HANDLE doneEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!doneEv) return nullptr;

    OpenMfRequest req{};
    req.path = wpath;
    req.doneEvent = doneEv;

    {
        std::lock_guard<std::mutex> lock(st->mfReqMutex);
        if (g_globalShuttingDown.load(std::memory_order_acquire)) {
            CloseHandle(doneEv);
            return nullptr;
        }
        st->pendingMfReq = &req;
    }

    SetEvent(st->workerWakeEvent);
    WaitForSingleObject(doneEv, kSyncWaitTimeoutMs);
    CloseHandle(doneEv);

    if (g_globalShuttingDown.load(std::memory_order_acquire)) {
        return nullptr;
    }
    return std::move(req.result);
}

} // namespace

// ============================================================================
// Public API
// ============================================================================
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

    AudioEngineState* st = GetState(true);
    if (!st || g_globalShuttingDown.load(std::memory_order_acquire)) {
        return false;
    }

    std::unique_ptr<AudioStreamDecoder> decoder;
    if (HasExtensionIgnoreCase(wpath, L".wav")) {
        decoder = WavStreamDecoder::Open(wpath);
    } else if (HasExtensionIgnoreCase(wpath, L".ogg")) {
        std::string oggErr;
        decoder = OggVorbisStreamDecoder::Open(wpath, &oggErr);
        if (!decoder) {
            logger::LogWarn("[Audio] Ogg Vorbis decode open failed for '%s': %s",
                            path.c_str(), oggErr.empty() ? "unknown error" : oggErr.c_str());
        }
    }
    if (!decoder) {
        decoder = OpenViaMediaFoundationWorker(st, wpath);
    }
    if (!decoder) {
        return false;
    }

    auto* stream = new ChannelStream();
    stream->decoder = std::move(decoder);
    ResolveLoopPoints(wpath, stream, loop, loopStartMs, loopEndMs);

    float clampedVol = ClampVolume(volume);
    ChannelStream* oldStream = nullptr;
    {
        std::lock_guard<std::mutex> lock(st->mixerMutex);
        if (g_globalShuttingDown.load(std::memory_order_acquire)) {
            delete stream;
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
    EnsurePlaybackStarted(st);
    if (st->workerWakeEvent) {
        SetEvent(st->workerWakeEvent);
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

    {
        std::lock_guard<std::mutex> lock(st->retiredMutex);
        for (int c = 0; c < kMaxChannels; ++c) {
            if (extracted[c]) {
                st->retiredStreams.push_back(extracted[c]);
            }
        }
    }

    if (st->workerStarted.load(std::memory_order_acquire) &&
        st->workerWakeEvent && st->drainDoneEvent &&
        !g_globalShuttingDown.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> callLock(st->drainMutex);
        ResetEvent(st->drainDoneEvent);
        st->drainRequested.store(true, std::memory_order_release);
        SetEvent(st->workerWakeEvent);
        WaitForSingleObject(st->drainDoneEvent, kSyncWaitTimeoutMs);
    } else {
        DrainRetired(st);
    }
}

void BeginShutdownFromDllMain() {
    g_globalShuttingDown.store(true, std::memory_order_release);
    if (g_state) {
        g_state->shuttingDown.store(true, std::memory_order_release);
    }
}

} // namespace tml::audio

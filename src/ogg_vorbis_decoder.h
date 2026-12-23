#pragma once

#include "common.h"

#include <memory>
#include <string>

namespace tml::ogg {

struct LoopTags {
    bool hasStart = false;
    uint64_t startFrame = 0;
    bool hasLength = false;
    uint64_t lengthFrames = 0;
    bool hasEnd = false;
    uint64_t endFrame = 0;
};

// Clean-room C++17 Ogg container (RFC 3533) + Vorbis I streaming decoder.
class OggVorbisStream {
public:
    ~OggVorbisStream();

    OggVorbisStream(const OggVorbisStream&) = delete;
    OggVorbisStream& operator=(const OggVorbisStream&) = delete;

    static std::unique_ptr<OggVorbisStream> Open(const std::wstring& wpath, std::string* outError = nullptr);

    uint32_t SampleRate() const;
    uint32_t Channels() const;
    uint64_t TotalNativeFrames() const;
    const LoopTags& GetLoopTags() const;

    // Reads interleaved stereo float32 PCM frames at native SampleRate().
    size_t ReadStereoFloat(float* outStereo, size_t maxFrames);
    bool SeekToNativeFrame(uint64_t targetNativeFrame);

    // Compares the fast O(N log N) FFT-based IMDCT against the naive O(N^2)
    // Vorbis I cosine definition across N in {64, 128, 256, 512, 1024, 2048}.
    static bool SelfTestImdct();

private:
    struct Impl;
    explicit OggVorbisStream(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace tml::ogg

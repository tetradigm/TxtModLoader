#include "ogg_vorbis_decoder.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <vector>

namespace tml::ogg {

namespace {

constexpr double kPi = 3.1415926535897932384626433832795;

// ============================================================================
// RFC 3533 Ogg CRC-32 (non-reflected, polynomial 0x04C11DB7, init 0, xor 0)
// ============================================================================
struct OggCrcTable {
    uint32_t entries[256]{};
    OggCrcTable() {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t r = i << 24;
            for (int b = 0; b < 8; ++b) {
                r = (r & 0x80000000u) ? ((r << 1) ^ 0x04C11DB7u) : (r << 1);
            }
            entries[i] = r;
        }
    }
};

uint32_t OggCrc32(const uint8_t* data, size_t len) {
    static const OggCrcTable kTable;
    uint32_t crc = 0;
    for (size_t i = 0; i < len; ++i) {
        crc = (crc << 8) ^ kTable.entries[((crc >> 24) ^ data[i]) & 0xFFu];
    }
    return crc;
}

uint16_t ReadU16LE(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) |
           static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
}

uint32_t ReadU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

int64_t ReadI64LE(const uint8_t* p) {
    uint64_t v = static_cast<uint64_t>(ReadU32LE(p)) |
                 (static_cast<uint64_t>(ReadU32LE(p + 4)) << 32);
    int64_t s = 0;
    std::memcpy(&s, &v, sizeof(s));
    return s;
}

int Ilog(int64_t x) {
    int ret = 0;
    while (x > 0) {
        ++ret;
        x >>= 1;
    }
    return ret;
}

bool IsPow2(uint32_t x) {
    return x != 0 && (x & (x - 1)) == 0;
}

double Float32Unpack(uint32_t x) {
    int64_t mant = static_cast<int64_t>(x & 0x1FFFFFu);
    uint32_t sign = x & 0x80000000u;
    int32_t exp = static_cast<int32_t>((x & 0x7FE00000u) >> 21);
    if (sign != 0) mant = -mant;
    return std::ldexp(static_cast<double>(mant), exp - 788);
}

bool PowLe(uint64_t base, uint32_t exp, uint64_t limit) {
    uint64_t acc = 1;
    for (uint32_t i = 0; i < exp; ++i) {
        if (base != 0 && acc > limit / base) return false;
        acc *= base;
    }
    return acc <= limit;
}

uint32_t Lookup1Values(uint32_t entries, uint32_t dims) {
    if (entries == 0 || dims == 0) return 0;
    uint64_t r = static_cast<uint64_t>(std::floor(
        std::pow(static_cast<double>(entries), 1.0 / static_cast<double>(dims))));
    while (PowLe(r + 1, dims, entries)) ++r;
    while (r > 0 && !PowLe(r, dims, entries)) --r;
    return static_cast<uint32_t>(r);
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

// Vorbis I §9.2.5 Floor 1 inverse dB lookup table:
// 0 -> -140 dB (~1.0649863e-07), 255 -> 0 dB (1.0).
struct Floor1DbTable {
    float values[256]{};
    Floor1DbTable() {
        for (int i = 0; i < 255; ++i) {
            values[i] = static_cast<float>(std::pow(10.0, (static_cast<double>(i) - 255.0) * 7.0 / 256.0));
        }
        values[255] = 1.0f;
    }
};

const Floor1DbTable& GetFloor1DbTable() {
    static const Floor1DbTable kTbl;
    return kTbl;
}

// ============================================================================
// LSB-First Bitstream Reader
// ============================================================================
class BitReader {
public:
    BitReader(const uint8_t* data, size_t len) : data_(data), len_(len) {}

    void Refill() {
        while (bitCount_ <= 56 && bytePos_ < len_) {
            bitBuf_ |= static_cast<uint64_t>(data_[bytePos_++]) << bitCount_;
            bitCount_ += 8;
        }
    }

    int AvailableBits() const { return bitCount_; }
    bool Eof() const { return eof_; }

    uint32_t PeekRaw10() {
        Refill();
        return static_cast<uint32_t>(bitBuf_ & 0x3FFu);
    }

    void ConsumeBits(int n) {
        if (n <= 0) return;
        Refill();
        if (bitCount_ < n) {
            bitBuf_ = 0;
            bitCount_ = 0;
            eof_ = true;
            return;
        }
        if (n >= 64) {
            bitBuf_ = 0;
            bitCount_ = 0;
        } else {
            bitBuf_ >>= n;
            bitCount_ -= n;
        }
    }

    uint32_t PeekBits(int n) {
        if (n <= 0) return 0;
        Refill();
        uint64_t mask = (n >= 32) ? 0xFFFFFFFFULL : ((1ULL << n) - 1ULL);
        return static_cast<uint32_t>(bitBuf_ & mask);
    }

    void SkipBits(int n) {
        while (n > 32) {
            ConsumeBits(32);
            if (eof_) return;
            n -= 32;
        }
        ConsumeBits(n);
    }

    uint32_t ReadBits(int n) {
        if (n <= 0) return 0;
        if (n > 32) {
            eof_ = true;
            return 0;
        }
        Refill();
        if (bitCount_ < n) {
            bitBuf_ = 0;
            bitCount_ = 0;
            eof_ = true;
            return 0;
        }
        uint64_t mask = (n == 32) ? 0xFFFFFFFFULL : ((1ULL << n) - 1ULL);
        uint32_t v = static_cast<uint32_t>(bitBuf_ & mask);
        bitBuf_ >>= n;
        bitCount_ -= n;
        return v;
    }

    bool ReadFlag() {
        return ReadBits(1) != 0;
    }

    bool ReadBytes(uint8_t* dst, size_t count) {
        for (size_t i = 0; i < count; ++i) {
            uint32_t b = ReadBits(8);
            if (eof_) return false;
            dst[i] = static_cast<uint8_t>(b);
        }
        return true;
    }

private:
    const uint8_t* data_ = nullptr;
    size_t len_ = 0;
    size_t bytePos_ = 0;
    uint64_t bitBuf_ = 0;
    int bitCount_ = 0;
    bool eof_ = false;
};

// ============================================================================
// RFC 3533 Ogg Page Demuxer
// ============================================================================
struct OggPacket {
    std::vector<uint8_t> data;
    int64_t granulePos = -1;
    bool isEos = false;
};

class OggDemuxer {
public:
    ~OggDemuxer() {
        if (file_ != INVALID_HANDLE_VALUE) {
            CloseHandle(file_);
            file_ = INVALID_HANDLE_VALUE;
        }
    }

    bool Open(const std::wstring& wpath) {
        LastErrorGuard guard;
        file_ = CreateFileW(
            wpath.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (file_ == INVALID_HANDLE_VALUE) return false;

        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(file_, &sz) || sz.QuadPart < 27) {
            CloseHandle(file_);
            file_ = INVALID_HANDLE_VALUE;
            return false;
        }
        fileSize_ = static_cast<uint64_t>(sz.QuadPart);
        buf_.resize(16384);
        bufFileOffset_ = 0;
        bufPos_ = 0;
        bufLen_ = 0;
        return true;
    }

    uint64_t FileSize() const { return fileSize_; }
    uint64_t CurrentPageEndOffset() const { return bufFileOffset_ + bufPos_; }
    uint32_t Serial() const { return serial_; }
    bool HasSerial() const { return hasSerial_; }
    void SetSerial(uint32_t s) { serial_ = s; hasSerial_ = true; }

    bool SeekFile(uint64_t offset) {
        if (offset > fileSize_) offset = fileSize_;
        LARGE_INTEGER pos{};
        pos.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(file_, pos, nullptr, FILE_BEGIN)) return false;
        bufFileOffset_ = offset;
        bufPos_ = 0;
        bufLen_ = 0;
        pendingPacket_.clear();
        packetQueue_.clear();
        return true;
    }

    bool ReadNextPage(
        uint8_t& outHeaderType,
        int64_t& outGranule,
        uint32_t& outSerial,
        std::vector<uint8_t>& outSegTable,
        std::vector<uint8_t>& outBody,
        uint64_t* outPageOffset = nullptr) {
        std::vector<uint8_t> rawPage;
        while (true) {
            uint64_t pageOff = 0;
            if (!SyncToCapturePattern(pageOff)) {
                return false;
            }
            uint8_t hdr[27] = {};
            if (!PeekOrReadAt(pageOff, hdr, 27)) {
                return false;
            }
            if (hdr[4] != 0) {
                AdvanceByte();
                continue;
            }
            uint8_t segCount = hdr[26];
            size_t headerLen = 27 + static_cast<size_t>(segCount);
            rawPage.resize(headerLen);
            if (!PeekOrReadAt(pageOff, rawPage.data(), headerLen)) {
                return false;
            }
            size_t bodyLen = 0;
            for (size_t i = 0; i < segCount; ++i) {
                bodyLen += rawPage[27 + i];
            }
            size_t totalPageLen = headerLen + bodyLen;
            if (pageOff + totalPageLen > fileSize_) {
                return false;
            }
            rawPage.resize(totalPageLen);
            if (!PeekOrReadAt(pageOff, rawPage.data(), totalPageLen)) {
                return false;
            }

            uint32_t storedCrc = ReadU32LE(rawPage.data() + 22);
            rawPage[22] = rawPage[23] = rawPage[24] = rawPage[25] = 0;
            uint32_t calcCrc = OggCrc32(rawPage.data(), totalPageLen);
            if (storedCrc != calcCrc) {
                AdvanceByte();
                continue;
            }

            // Valid page confirmed; consume it from the stream.
            ConsumeBytes(totalPageLen);
            outHeaderType = rawPage[5];
            outGranule = ReadI64LE(rawPage.data() + 6);
            outSerial = ReadU32LE(rawPage.data() + 14);
            outSegTable.assign(rawPage.begin() + 27, rawPage.begin() + static_cast<ptrdiff_t>(headerLen));
            outBody.assign(rawPage.begin() + static_cast<ptrdiff_t>(headerLen), rawPage.end());
            if (outPageOffset) *outPageOffset = pageOff;
            return true;
        }
    }

    bool ReadNextPacket(OggPacket& outPkt, bool filterBySerial = true) {
        while (packetQueue_.empty()) {
            uint8_t headerType = 0;
            int64_t granule = -1;
            uint32_t pageSerial = 0;
            std::vector<uint8_t> segs;
            std::vector<uint8_t> body;
            if (!ReadNextPage(headerType, granule, pageSerial, segs, body)) {
                return false;
            }
            if (filterBySerial && hasSerial_ && pageSerial != serial_) {
                continue;
            }
            if ((headerType & 0x01u) == 0) {
                pendingPacket_.clear();
            }

            size_t bodyPos = 0;
            size_t emittedBefore = packetQueue_.size();
            for (uint8_t lacing : segs) {
                if (bodyPos + lacing > body.size()) return false;
                if (lacing > 0) {
                    pendingPacket_.insert(
                        pendingPacket_.end(),
                        body.begin() + static_cast<ptrdiff_t>(bodyPos),
                        body.begin() + static_cast<ptrdiff_t>(bodyPos + lacing));
                    bodyPos += lacing;
                }
                if (lacing < 255) {
                    OggPacket pkt;
                    pkt.data = std::move(pendingPacket_);
                    pendingPacket_.clear();
                    packetQueue_.push_back(std::move(pkt));
                }
            }

            if (packetQueue_.size() > emittedBefore) {
                packetQueue_.back().granulePos = granule;
                packetQueue_.back().isEos = (headerType & 0x04u) != 0;
            }
        }

        outPkt = std::move(packetQueue_.front());
        packetQueue_.erase(packetQueue_.begin());
        return true;
    }

    uint64_t ScanTotalGranule(uint64_t audioStartOffset) {
        if (!hasSerial_ || fileSize_ <= audioStartOffset) return 0;
        LARGE_INTEGER zero{};
        LARGE_INTEGER savedPos{};
        if (!SetFilePointerEx(file_, zero, &savedPos, FILE_CURRENT)) {
            return 0;
        }
        uint64_t scanSize = std::min<uint64_t>(fileSize_ - audioStartOffset, 131072u);
        uint64_t startOff = fileSize_ - scanSize;

        std::vector<uint8_t> tail(static_cast<size_t>(scanSize));
        LARGE_INTEGER pos{};
        pos.QuadPart = static_cast<LONGLONG>(startOff);
        if (!SetFilePointerEx(file_, pos, nullptr, FILE_BEGIN)) {
            SetFilePointerEx(file_, savedPos, nullptr, FILE_BEGIN);
            return 0;
        }
        DWORD totalRead = 0;
        while (totalRead < tail.size()) {
            DWORD got = 0;
            if (!ReadFile(file_, tail.data() + totalRead, static_cast<DWORD>(tail.size() - totalRead), &got, nullptr) || got == 0) {
                break;
            }
            totalRead += got;
        }
        tail.resize(totalRead);

        int64_t bestGranule = 0;
        for (size_t i = 0; i + 27 <= tail.size(); ++i) {
            if (tail[i] != 'O' || tail[i + 1] != 'g' || tail[i + 2] != 'g' || tail[i + 3] != 'S') {
                continue;
            }
            if (tail[i + 4] != 0) continue;
            uint8_t segCount = tail[i + 26];
            size_t hdrLen = 27 + static_cast<size_t>(segCount);
            if (i + hdrLen > tail.size()) continue;
            size_t bodyLen = 0;
            for (size_t s = 0; s < segCount; ++s) bodyLen += tail[i + 27 + s];
            size_t pageLen = hdrLen + bodyLen;
            if (i + pageLen > tail.size()) continue;

            uint32_t pageSerial = ReadU32LE(tail.data() + i + 14);
            if (pageSerial != serial_) continue;

            uint32_t storedCrc = ReadU32LE(tail.data() + i + 22);
            uint8_t savedCrc[4] = { tail[i + 22], tail[i + 23], tail[i + 24], tail[i + 25] };
            tail[i + 22] = tail[i + 23] = tail[i + 24] = tail[i + 25] = 0;
            uint32_t calcCrc = OggCrc32(tail.data() + i, pageLen);
            tail[i + 22] = savedCrc[0];
            tail[i + 23] = savedCrc[1];
            tail[i + 24] = savedCrc[2];
            tail[i + 25] = savedCrc[3];
            if (calcCrc != storedCrc) continue;

            int64_t gran = ReadI64LE(tail.data() + i + 6);
            if (gran > bestGranule) bestGranule = gran;
            i += pageLen - 1;
        }

        SetFilePointerEx(file_, savedPos, nullptr, FILE_BEGIN);
        return (bestGranule > 0) ? static_cast<uint64_t>(bestGranule) : 0;
    }

    // Finds a page boundary starting at or after audioStartOffset with granule + maxBlockSize < targetFrame.
    uint64_t FindSeekOffset(uint64_t audioStartOffset, uint64_t targetFrame, uint64_t maxBlockSize) {
        if (targetFrame <= maxBlockSize || !hasSerial_ || fileSize_ <= audioStartOffset + 4096) {
            return audioStartOffset;
        }
        uint64_t lo = audioStartOffset;
        uint64_t hi = fileSize_;
        uint64_t bestOff = audioStartOffset;

        for (int iter = 0; iter < 24 && lo + 1024 < hi; ++iter) {
            uint64_t mid = lo + (hi - lo) / 2;
            if (!SeekFile(mid)) break;

            uint8_t ht = 0;
            int64_t gran = -1;
            uint32_t ser = 0;
            std::vector<uint8_t> segs, body;
            uint64_t pageOff = 0;
            bool found = false;
            for (int tries = 0; tries < 8; ++tries) {
                if (!ReadNextPage(ht, gran, ser, segs, body, &pageOff)) break;
                if (ser == serial_ && gran >= 0) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                hi = mid;
                continue;
            }
            if (static_cast<uint64_t>(gran) + maxBlockSize < targetFrame) {
                bestOff = pageOff;
                lo = pageOff + 1;
            } else {
                hi = mid;
            }
        }
        return bestOff;
    }

private:
    bool EnsureBuffered(size_t need) {
        if (bufLen_ - bufPos_ >= need) return true;
        uint64_t curOff = bufFileOffset_ + bufPos_;
        if (curOff >= fileSize_) return false;
        size_t avail = bufLen_ - bufPos_;
        if (avail > 0 && bufPos_ > 0) {
            std::memmove(buf_.data(), buf_.data() + bufPos_, avail);
        }
        bufFileOffset_ = curOff;
        bufPos_ = 0;
        bufLen_ = avail;

        size_t targetCap = std::max<size_t>(buf_.size(), need);
        if (buf_.size() < targetCap) buf_.resize(targetCap);

        while (bufLen_ < need && bufLen_ < buf_.size()) {
            DWORD toRead = static_cast<DWORD>(buf_.size() - bufLen_);
            DWORD got = 0;
            if (!ReadFile(file_, buf_.data() + bufLen_, toRead, &got, nullptr) || got == 0) {
                break;
            }
            bufLen_ += got;
        }
        return (bufLen_ - bufPos_) >= need;
    }

    bool SyncToCapturePattern(uint64_t& outPageOff) {
        while (true) {
            if (!EnsureBuffered(4)) return false;
            if (buf_[bufPos_] == 'O' && buf_[bufPos_ + 1] == 'g' &&
                buf_[bufPos_ + 2] == 'g' && buf_[bufPos_ + 3] == 'S') {
                outPageOff = bufFileOffset_ + bufPos_;
                return true;
            }
            ++bufPos_;
        }
    }

    bool PeekOrReadAt(uint64_t /*pageOff*/, uint8_t* dst, size_t len) {
        if (!EnsureBuffered(len)) return false;
        std::memcpy(dst, buf_.data() + bufPos_, len);
        return true;
    }

    void AdvanceByte() {
        if (bufPos_ < bufLen_) ++bufPos_;
    }

    void ConsumeBytes(size_t len) {
        if (bufPos_ + len <= bufLen_) {
            bufPos_ += len;
        } else {
            SeekFile(bufFileOffset_ + bufPos_ + len);
        }
    }

    HANDLE file_ = INVALID_HANDLE_VALUE;
    uint64_t fileSize_ = 0;
    std::vector<uint8_t> buf_;
    uint64_t bufFileOffset_ = 0;
    size_t bufPos_ = 0;
    size_t bufLen_ = 0;
    bool hasSerial_ = false;
    uint32_t serial_ = 0;
    std::vector<uint8_t> pendingPacket_;
    std::vector<OggPacket> packetQueue_;
};

// ============================================================================
// Fast O(N log N) FFT-Based Vorbis I IMDCT
// ============================================================================
struct ImdctPlan {
    size_t n = 0; // block size (power of 2, >= 64)
    size_t m = 0; // n / 4
    std::vector<std::complex<double>> preTwiddle;
    std::vector<std::complex<double>> postTwiddle;
    std::vector<size_t> bitRev;
    std::vector<std::complex<double>> fftRoots; // size m/2 per stage packed or direct

    void Init(size_t blockSize) {
        n = blockSize;
        m = blockSize / 4;
        preTwiddle.resize(m);
        postTwiddle.resize(m);
        for (size_t j = 0; j < m; ++j) {
            double angPre = 2.0 * kPi * static_cast<double>(j) / static_cast<double>(n);
            preTwiddle[j] = std::complex<double>(std::cos(angPre), std::sin(angPre));

            double angPost = 2.0 * kPi * (static_cast<double>(j) + 0.25) / static_cast<double>(n);
            postTwiddle[j] = std::complex<double>(std::cos(angPost), std::sin(angPost));
        }

        bitRev.assign(m, 0);
        size_t logM = 0;
        while ((static_cast<size_t>(1) << logM) < m) ++logM;
        for (size_t i = 0; i < m; ++i) {
            size_t r = 0;
            size_t x = i;
            for (size_t b = 0; b < logM; ++b) {
                r = (r << 1) | (x & 1u);
                x >>= 1;
            }
            bitRev[i] = r;
        }

        fftRoots.resize(m / 2);
        for (size_t k = 0; k < m / 2; ++k) {
            double ang = 2.0 * kPi * static_cast<double>(k) / static_cast<double>(m);
            fftRoots[k] = std::complex<double>(std::cos(ang), std::sin(ang));
        }
    }

    // Exact Vorbis I IMDCT:
    // y[t] = sum_{k=0}^{N/2 - 1} spec[k] * cos(pi/(2N) * (2t + 1 + N/2) * (2k + 1))
    void Compute(const float* spec, float* outY, std::vector<std::complex<double>>& work) const {
        const size_t half = n / 2;
        if (work.size() < m) work.resize(m);

        // Pre-twiddle directly into bit-reversed slots.
        for (size_t j = 0; j < m; ++j) {
            std::complex<double> val(
                static_cast<double>(spec[2 * j]),
                -static_cast<double>(spec[half - 1 - 2 * j]));
            work[bitRev[j]] = val * preTwiddle[j];
        }

        // Iterative radix-2 positive-exponent complex FFT of length M = N / 4.
        for (size_t len = 2; len <= m; len <<= 1) {
            size_t halfLen = len >> 1;
            size_t stride = m / len;
            for (size_t start = 0; start < m; start += len) {
                for (size_t k = 0; k < halfLen; ++k) {
                    std::complex<double> u = work[start + k];
                    std::complex<double> v = work[start + k + halfLen] * fftRoots[k * stride];
                    work[start + k] = u + v;
                    work[start + k + halfLen] = u - v;
                }
            }
        }

        // Post-twiddle and unfold symmetries into outY[0..N-1].
        const size_t q = n / 4;
        const size_t threeQ = 3 * q;
        for (size_t r = 0; r < m; ++r) {
            std::complex<double> g = work[r] * postTwiddle[r];
            float cEven = static_cast<float>(g.real()); // C(2r)
            float cOdd = static_cast<float>(g.imag());  // C(N/2 - 1 - 2r)

            auto writeC = [&](size_t idx, float val) {
                // C(idx) for idx in [0, N/2 - 1] (where q = N/4):
                //   if idx < q:  y[3q + idx] = -C(idx)   (covers [3q, 4q - 1])
                //   always:      y[3q - 1 - idx] = -C(idx) (covers [q, 3q - 1])
                //   if idx >= q: y[idx - q] = C(idx)     (covers [0, q - 1])
                if (idx < q) {
                    outY[threeQ + idx] = -val;
                }
                outY[threeQ - 1 - idx] = -val;
                if (idx >= q) {
                    outY[idx - q] = val;
                }
            };

            writeC(2 * r, cEven);
            writeC(half - 1 - 2 * r, cOdd);
        }
    }
};

// ============================================================================
// Vorbis I Codebooks (Left-First Huffman Trie + 10-bit Fast Table + VQ)
// ============================================================================
struct Codebook {
    uint32_t dims = 0;
    uint32_t entries = 0;
    uint32_t lookupType = 0;
    bool sequenceP = false;
    double minVal = 0.0;
    double deltaVal = 0.0;
    uint32_t lookupValues = 0;
    std::vector<uint32_t> multiplicands;
    std::vector<float> vqTable; // pre-expanded if entries * dims <= 1M

    static constexpr int kFastBits = 10;
    static constexpr int kFastSize = 1 << kFastBits;
    int32_t fastTable[kFastSize]{};

    struct LsbNode {
        int32_t child[2]{-1, -1};
        int32_t symbol = -1;
    };
    std::vector<LsbNode> lsbTrie;

    bool BuildHuffman(const std::vector<uint8_t>& lengths) {
        std::fill_n(fastTable, kFastSize, -1);
        lsbTrie.clear();
        lsbTrie.push_back(LsbNode{});

        uint32_t usedCount = 0;
        uint32_t lastUsedLen = 0;
        for (uint8_t l : lengths) {
            if (l > 0) {
                ++usedCount;
                lastUsedLen = l;
            }
        }
        if (usedCount == 0) {
            return true;
        }

        auto addLsbCode = [&](int32_t sym, uint32_t codeMsb, int len) {
            uint32_t codeLsb = 0;
            for (int b = 0; b < len; ++b) {
                codeLsb |= ((codeMsb >> (len - 1 - b)) & 1u) << b;
            }
            if (len <= kFastBits) {
                int32_t packed = (sym << 5) | len;
                uint32_t step = 1u << len;
                for (uint32_t idx = codeLsb; idx < static_cast<uint32_t>(kFastSize); idx += step) {
                    fastTable[idx] = packed;
                }
            }
            int32_t cur = 0;
            for (int b = 0; b < len; ++b) {
                int bit = static_cast<int>((codeLsb >> b) & 1u);
                if (lsbTrie[cur].child[bit] == -1) {
                    lsbTrie[cur].child[bit] = static_cast<int32_t>(lsbTrie.size());
                    lsbTrie.push_back(LsbNode{});
                }
                cur = lsbTrie[cur].child[bit];
            }
            lsbTrie[cur].symbol = sym;
        };

        // Vorbis I §3.2.1 O(N) canonical left-first codeword assignment.
        uint64_t marker[33]{};
        for (uint32_t i = 0; i < entries; ++i) {
            uint8_t len = lengths[i];
            if (len == 0) continue;
            if (len > 32) return false;

            uint64_t entry = marker[len];
            if (entry >= (1ULL << len)) {
                return false; // oversubscribed
            }

            // Upward update
            for (int d = static_cast<int>(len); d > 0; --d) {
                if ((marker[d] & 1ULL) != 0) {
                    if (d == 1) {
                        ++marker[1];
                    } else {
                        marker[d] = marker[d - 1] << 1;
                    }
                    break;
                }
                ++marker[d];
            }

            // Downward update
            uint64_t oldPrev = entry;
            for (int d = static_cast<int>(len) + 1; d <= 32; ++d) {
                if ((marker[d] >> 1) == oldPrev) {
                    oldPrev = marker[d];
                    marker[d] = marker[d - 1] << 1;
                } else {
                    break;
                }
            }

            addLsbCode(static_cast<int32_t>(i), static_cast<uint32_t>(entry), static_cast<int>(len));
        }

        // Reject undersubscribed trees except single-entry length-1 codebooks (Vorbis I §3.2.1).
        if (!(usedCount == 1 && lastUsedLen == 1)) {
            for (int d = 1; d <= 32; ++d) {
                if (marker[d] != (1ULL << d)) {
                    return false;
                }
            }
        }
        return true;
    }

    int32_t DecodeSymbol(BitReader& br) const {
        if (entries == 0) return -1;
        uint32_t peek = br.PeekRaw10();
        int32_t packed = fastTable[peek];
        if (packed >= 0) {
            int len = packed & 31;
            if (br.AvailableBits() < len) {
                br.ConsumeBits(len); // sets eof
                return -1;
            }
            br.ConsumeBits(len);
            return packed >> 5;
        }

        int32_t cur = 0;
        while (cur >= 0) {
            if (lsbTrie[cur].symbol >= 0) {
                return lsbTrie[cur].symbol;
            }
            uint32_t bit = br.ReadBits(1);
            if (br.Eof()) return -1;
            cur = lsbTrie[cur].child[bit];
        }
        return -1;
    }

    bool DecodeVqVector(uint32_t sym, float* outVec) const {
        if (lookupType == 0 || sym >= entries || dims == 0) return false;
        if (!vqTable.empty()) {
            std::memcpy(outVec, vqTable.data() + static_cast<size_t>(sym) * dims, dims * sizeof(float));
            return true;
        }
        double last = 0.0;
        if (lookupType == 1) {
            if (lookupValues == 0) return false;
            uint64_t idxDiv = 1;
            for (uint32_t j = 0; j < dims; ++j) {
                uint32_t off = static_cast<uint32_t>((static_cast<uint64_t>(sym) / idxDiv) % lookupValues);
                double v = static_cast<double>(multiplicands[off]) * deltaVal + minVal + last;
                if (sequenceP) last = v;
                outVec[j] = static_cast<float>(v);
                if (j + 1 < dims) idxDiv *= lookupValues;
            }
            return true;
        }
        if (lookupType == 2) {
            size_t off = static_cast<size_t>(sym) * dims;
            for (uint32_t j = 0; j < dims; ++j) {
                double v = static_cast<double>(multiplicands[off + j]) * deltaVal + minVal + last;
                if (sequenceP) last = v;
                outVec[j] = static_cast<float>(v);
            }
            return true;
        }
        return false;
    }
};

// ============================================================================
// Vorbis I Floors (Type 0 & Type 1)
// ============================================================================
struct FloorConfig {
    uint16_t type = 0;

    // Floor 0
    uint32_t f0Order = 0;
    uint32_t f0Rate = 0;
    uint32_t f0BarkMapSize = 0;
    uint32_t f0AmpBits = 0;
    uint32_t f0AmpOffset = 0;
    std::vector<uint32_t> f0Books;
    std::vector<int32_t> f0BarkMap[2]; // [0]=bs0/2, [1]=bs1/2

    // Floor 1
    uint32_t f1Partitions = 0;
    uint8_t f1PartClass[32]{};
    uint32_t f1ClassDims[16]{};
    uint32_t f1ClassSubclasses[16]{};
    int32_t f1ClassMasterbook[16]{};
    int32_t f1ClassSubBooks[16][8]{};
    uint32_t f1Multiplier = 1;
    uint32_t f1RangeBits = 0;
    uint32_t f1Values = 0;
    int32_t f1X[66]{};
    uint8_t f1SortedOrder[66]{};
    uint8_t f1LowNeighbor[66]{};
    uint8_t f1HighNeighbor[66]{};
};

struct FloorPacketData {
    bool nonzero = false;
    // Floor 0
    float f0Amp = 0.0f;
    std::vector<float> f0Lsp;
    // Floor 1
    int32_t f1FinalY[66]{};
    bool f1Step2Flag[66]{};
};

int32_t RenderPoint(int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t x) {
    int32_t dy = y1 - y0;
    int32_t adx = x1 - x0;
    int32_t ady = (dy < 0) ? -dy : dy;
    int32_t err = ady * (x - x0);
    int32_t off = (adx != 0) ? (err / adx) : 0;
    return (dy < 0) ? (y0 - off) : (y0 + off);
}

void RenderLine(int32_t x0, int32_t y0, int32_t x1, int32_t y1, float* outCurve, size_t n) {
    if (x0 >= static_cast<int32_t>(n)) return;
    int32_t dy = y1 - y0;
    int32_t adx = x1 - x0;
    if (adx <= 0) return;
    int32_t ady = (dy < 0) ? -dy : dy;
    int32_t base = dy / adx;
    int32_t sy = (dy < 0) ? (base - 1) : (base + 1);
    int32_t absBase = (base < 0) ? -base : base;
    int32_t y = y0;
    int32_t err = 0;
    ady -= absBase * adx;

    const float* db = GetFloor1DbTable().values;
    if (x0 >= 0 && x0 < static_cast<int32_t>(n)) {
        outCurve[x0] *= db[std::clamp(y, 0, 255)];
    }
    int32_t xEnd = std::min<int32_t>(x1, static_cast<int32_t>(n));
    for (int32_t x = x0 + 1; x < xEnd; ++x) {
        err += ady;
        if (err >= adx) {
            err -= adx;
            y += sy;
        } else {
            y += base;
        }
        if (x >= 0) {
            outCurve[x] *= db[std::clamp(y, 0, 255)];
        }
    }
}

double ToBark(double hz) {
    return 13.1 * std::atan(0.00074 * hz) + 2.24 * std::atan(1.85e-8 * hz * hz) + 1e-4 * hz;
}

// ============================================================================
// Vorbis I Residues (Types 0, 1, 2)
// ============================================================================
struct ResidueConfig {
    uint16_t type = 0;
    uint32_t begin = 0;
    uint32_t end = 0;
    uint32_t partitionSize = 0;
    uint32_t classifications = 0;
    uint32_t classbook = 0;
    uint8_t cascade[64]{};
    int32_t books[64][8]{};
};

// ============================================================================
// Vorbis I Mappings & Modes
// ============================================================================
struct CouplingStep {
    uint32_t magnitude = 0;
    uint32_t angle = 0;
};

struct MappingConfig {
    uint32_t submaps = 1;
    std::vector<CouplingStep> coupling;
    std::vector<uint8_t> mux;
    std::vector<uint8_t> submapFloor;
    std::vector<uint8_t> submapResidue;
};

struct ModeConfig {
    bool blockFlag = false;
    uint16_t windowType = 0;
    uint16_t transformType = 0;
    uint8_t mapping = 0;
};

} // namespace

// ============================================================================
// OggVorbisStream::Impl
// ============================================================================
struct OggVorbisStream::Impl {
    OggDemuxer demux;
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    uint32_t bs0 = 0;
    uint32_t bs1 = 0;
    uint64_t totalNativeFrames = 0;
    uint64_t audioStartOffset = 0;
    LoopTags loopTags;

    std::vector<Codebook> codebooks;
    std::vector<FloorConfig> floors;
    std::vector<ResidueConfig> residues;
    std::vector<MappingConfig> mappings;
    std::vector<ModeConfig> modes;

    ImdctPlan imdct0;
    ImdctPlan imdct1;
    std::vector<float> winShort; // bs0 / 2
    std::vector<float> winLong;  // bs1 / 2
    std::vector<std::complex<double>> fftWork;

    // Decode / overlap-add state
    bool hasPrevBlock = false;
    uint32_t prevBlockSize = 0;
    std::vector<std::vector<float>> prevRight;
    std::vector<float> stereoOutQueue;
    size_t stereoQueuePos = 0;
    uint64_t framesDecoded = 0;
    bool eofReached = false;
    int64_t lastPacketGranule = -1;
    bool lastPacketIsEos = false;

    // Reusable per-packet scratch buffers
    std::vector<std::vector<float>> chBufs;
    std::vector<std::vector<float>> resBufs;
    std::vector<float> imdctOut;
    std::vector<float> type2Interleaved;
    std::vector<float> vqScratch;

    void BuildWindow(std::vector<float>& win, uint32_t halfLen) {
        win.resize(halfLen);
        for (uint32_t i = 0; i < halfLen; ++i) {
            double x = (static_cast<double>(i) + 0.5) / static_cast<double>(halfLen) * (kPi * 0.5);
            double s = std::sin(x);
            win[i] = static_cast<float>(std::sin((kPi * 0.5) * s * s));
        }
    }

    void PrecomputeFloor0BarkMaps(FloorConfig& fc) {
        uint32_t halfSizes[2] = { bs0 / 2, bs1 / 2 };
        double barkMax = ToBark(0.5 * static_cast<double>(fc.f0Rate));
        for (int b = 0; b < 2; ++b) {
            uint32_t n = halfSizes[b];
            fc.f0BarkMap[b].resize(n + 1);
            for (uint32_t i = 0; i < n; ++i) {
                double hz = static_cast<double>(fc.f0Rate) * static_cast<double>(i) / (2.0 * static_cast<double>(n));
                double v = ToBark(hz) * static_cast<double>(fc.f0BarkMapSize) / (barkMax > 0.0 ? barkMax : 1.0);
                int32_t idx = static_cast<int32_t>(std::floor(v));
                if (idx >= static_cast<int32_t>(fc.f0BarkMapSize)) {
                    idx = static_cast<int32_t>(fc.f0BarkMapSize) - 1;
                }
                if (idx < 0) idx = 0;
                fc.f0BarkMap[b][i] = idx;
            }
            fc.f0BarkMap[b][n] = -1;
        }
    }

    bool ParseIdHeader(const std::vector<uint8_t>& pkt, std::string* outError) {
        auto fail = [&](const char* msg) {
            if (outError) *outError = msg;
            return false;
        };
        if (pkt.size() < 30 || pkt[0] != 1 || std::memcmp(pkt.data() + 1, "vorbis", 6) != 0) {
            return fail("IdHeader: invalid signature or size");
        }
        BitReader br(pkt.data() + 7, pkt.size() - 7);
        uint32_t version = br.ReadBits(32);
        channels = br.ReadBits(8);
        sampleRate = br.ReadBits(32);
        (void)br.ReadBits(32); // bitrate max
        (void)br.ReadBits(32); // bitrate nominal
        (void)br.ReadBits(32); // bitrate min
        bs0 = 1u << br.ReadBits(4);
        bs1 = 1u << br.ReadBits(4);
        bool framing = br.ReadFlag();

        if (br.Eof() || version != 0 || channels == 0 || channels > 32 || sampleRate == 0 || !framing) {
            return fail("IdHeader: unsupported version/channels/rate or missing framing");
        }
        if (!IsPow2(bs0) || !IsPow2(bs1) || bs0 < 64 || bs1 > 8192 || bs0 > bs1) {
            return fail("IdHeader: unsupported blocksize");
        }
        return true;
    }

    bool ParseCommentHeader(const std::vector<uint8_t>& pkt, std::string* outError) {
        auto fail = [&](const char* msg) {
            if (outError) *outError = msg;
            return false;
        };
        if (pkt.size() < 16 || pkt[0] != 3 || std::memcmp(pkt.data() + 1, "vorbis", 6) != 0) {
            return fail("CommentHeader: invalid signature or size");
        }
        size_t pos = 7;
        if (pkt.size() - pos < 4) return fail("CommentHeader: truncated vendor length");
        uint32_t vendorLen = ReadU32LE(pkt.data() + pos);
        pos += 4;
        if (vendorLen > pkt.size() - pos) return fail("CommentHeader: truncated vendor string");
        pos += vendorLen;

        if (pkt.size() - pos < 4) return fail("CommentHeader: truncated comment count");
        uint32_t listLen = ReadU32LE(pkt.data() + pos);
        pos += 4;

        for (uint32_t i = 0; i < listLen; ++i) {
            if (pkt.size() - pos < 4) return fail("CommentHeader: truncated comment length");
            uint32_t clen = ReadU32LE(pkt.data() + pos);
            pos += 4;
            if (clen > pkt.size() - pos) return fail("CommentHeader: truncated comment string");
            const char* entry = reinterpret_cast<const char*>(pkt.data() + pos);
            uint64_t val = 0;
            if (ParseLoopTagBytes(entry, clen, "LOOPSTART", val)) {
                loopTags.hasStart = true;
                loopTags.startFrame = val;
            } else if (ParseLoopTagBytes(entry, clen, "LOOPLENGTH", val)) {
                loopTags.hasLength = true;
                loopTags.lengthFrames = val;
            } else if (ParseLoopTagBytes(entry, clen, "LOOPEND", val)) {
                loopTags.hasEnd = true;
                loopTags.endFrame = val;
            }
            pos += clen;
        }
        if (pos >= pkt.size() || (pkt[pos] & 1u) == 0) {
            return fail("CommentHeader: missing framing bit");
        }
        return true;
    }

    bool ParseCodebook(BitReader& br, Codebook& cb, uint32_t cbIndex, std::string* outError) {
        auto fail = [&](const char* stage) {
            if (outError) {
                *outError = "SetupHeader: codebook " + std::to_string(cbIndex) + " " + stage;
            }
            return false;
        };
        uint32_t sync = br.ReadBits(24);
        if (br.Eof() || sync != 0x564342u) return fail("invalid sync");
        cb.dims = br.ReadBits(16);
        cb.entries = br.ReadBits(24);
        if (br.Eof() || cb.entries > (1u << 20)) return fail("invalid entries");

        std::vector<uint8_t> lengths(cb.entries, 0);
        bool ordered = br.ReadFlag();
        if (!ordered) {
            bool sparse = br.ReadFlag();
            for (uint32_t i = 0; i < cb.entries; ++i) {
                if (sparse) {
                    bool present = br.ReadFlag();
                    lengths[i] = present ? static_cast<uint8_t>(br.ReadBits(5) + 1) : 0;
                } else {
                    lengths[i] = static_cast<uint8_t>(br.ReadBits(5) + 1);
                }
                if (br.Eof()) return fail("EOF reading lengths");
            }
        } else {
            uint32_t curLen = br.ReadBits(5) + 1;
            uint32_t curEntry = 0;
            while (curEntry < cb.entries) {
                uint32_t num = br.ReadBits(Ilog(static_cast<int64_t>(cb.entries - curEntry)));
                if (br.Eof() || curEntry + num > cb.entries || (num > 0 && curLen > 32) || curLen > 33) {
                    return fail("invalid ordered lengths");
                }
                for (uint32_t k = 0; k < num; ++k) {
                    lengths[curEntry + k] = static_cast<uint8_t>(curLen);
                }
                curEntry += num;
                ++curLen;
            }
        }

        if (!cb.BuildHuffman(lengths)) return fail("BuildHuffman failed");

        cb.lookupType = br.ReadBits(4);
        if (br.Eof() || cb.lookupType > 2) return fail("invalid lookupType");
        if (cb.lookupType > 0) {
            if (cb.dims == 0) return fail("dims==0 with lookupType>0");
            cb.minVal = Float32Unpack(br.ReadBits(32));
            cb.deltaVal = Float32Unpack(br.ReadBits(32));
            uint32_t valueBits = br.ReadBits(4) + 1;
            cb.sequenceP = br.ReadFlag();
            if (br.Eof()) return fail("EOF reading VQ header");

            if (cb.lookupType == 1) {
                cb.lookupValues = Lookup1Values(cb.entries, cb.dims);
                if (cb.entries > 0 && cb.lookupValues == 0) return fail("lookupValues==0");
            } else {
                uint64_t lv = static_cast<uint64_t>(cb.entries) * static_cast<uint64_t>(cb.dims);
                if (lv > (1u << 22)) return fail("lookupType 2 table too large");
                cb.lookupValues = static_cast<uint32_t>(lv);
            }

            cb.multiplicands.resize(cb.lookupValues);
            for (uint32_t i = 0; i < cb.lookupValues; ++i) {
                cb.multiplicands[i] = br.ReadBits(static_cast<int>(valueBits));
                if (br.Eof()) return fail("EOF reading multiplicands");
            }

            uint64_t expandSize = static_cast<uint64_t>(cb.entries) * static_cast<uint64_t>(cb.dims);
            if (cb.dims > 0 && expandSize <= (1u << 20)) {
                cb.vqTable.resize(static_cast<size_t>(expandSize));
                for (uint32_t sym = 0; sym < cb.entries; ++sym) {
                    double last = 0.0;
                    if (cb.lookupType == 1) {
                        uint64_t idxDiv = 1;
                        for (uint32_t j = 0; j < cb.dims; ++j) {
                            uint32_t off = static_cast<uint32_t>((static_cast<uint64_t>(sym) / idxDiv) % cb.lookupValues);
                            double v = static_cast<double>(cb.multiplicands[off]) * cb.deltaVal + cb.minVal + last;
                            if (cb.sequenceP) last = v;
                            cb.vqTable[static_cast<size_t>(sym) * cb.dims + j] = static_cast<float>(v);
                            if (j + 1 < cb.dims) idxDiv *= cb.lookupValues;
                        }
                    } else {
                        size_t base = static_cast<size_t>(sym) * cb.dims;
                        for (uint32_t j = 0; j < cb.dims; ++j) {
                            double v = static_cast<double>(cb.multiplicands[base + j]) * cb.deltaVal + cb.minVal + last;
                            if (cb.sequenceP) last = v;
                            cb.vqTable[base + j] = static_cast<float>(v);
                        }
                    }
                }
            }
        }
        return true;
    }

    bool ParseSetupHeader(const std::vector<uint8_t>& pkt, std::string* outError) {
        auto fail = [&](const std::string& msg) {
            if (outError) *outError = "SetupHeader: " + msg;
            return false;
        };
        if (pkt.size() < 9 || pkt[0] != 5 || std::memcmp(pkt.data() + 1, "vorbis", 6) != 0) {
            return fail("invalid signature or size");
        }
        BitReader br(pkt.data() + 7, pkt.size() - 7);

        // Codebooks
        uint32_t cbCount = br.ReadBits(8) + 1;
        codebooks.resize(cbCount);
        for (uint32_t i = 0; i < cbCount; ++i) {
            if (!ParseCodebook(br, codebooks[i], i, outError)) return false;
        }

        // Time domain transforms (reserved, must be zero)
        uint32_t timeCount = br.ReadBits(6) + 1;
        for (uint32_t i = 0; i < timeCount; ++i) {
            if (br.ReadBits(16) != 0 || br.Eof()) return fail("invalid time domain transform");
        }

        // Floors
        uint32_t floorCount = br.ReadBits(6) + 1;
        floors.resize(floorCount);
        for (uint32_t i = 0; i < floorCount; ++i) {
            FloorConfig& fc = floors[i];
            fc.type = static_cast<uint16_t>(br.ReadBits(16));
            if (br.Eof()) return fail("floor " + std::to_string(i) + " EOF");
            if (fc.type == 0) {
                fc.f0Order = br.ReadBits(8);
                fc.f0Rate = br.ReadBits(16);
                fc.f0BarkMapSize = br.ReadBits(16);
                fc.f0AmpBits = br.ReadBits(6);
                fc.f0AmpOffset = br.ReadBits(8);
                uint32_t nb = br.ReadBits(4) + 1;
                fc.f0Books.resize(nb);
                for (uint32_t k = 0; k < nb; ++k) {
                    fc.f0Books[k] = br.ReadBits(8);
                    if (fc.f0Books[k] >= cbCount || br.Eof()) return fail("floor0 " + std::to_string(i) + " invalid book");
                }
                PrecomputeFloor0BarkMaps(fc);
            } else if (fc.type == 1) {
                fc.f1Partitions = br.ReadBits(5);
                int32_t maxClass = -1;
                for (uint32_t p = 0; p < fc.f1Partitions; ++p) {
                    fc.f1PartClass[p] = static_cast<uint8_t>(br.ReadBits(4));
                    if (static_cast<int32_t>(fc.f1PartClass[p]) > maxClass) {
                        maxClass = static_cast<int32_t>(fc.f1PartClass[p]);
                    }
                }
                for (int32_t c = 0; c <= maxClass; ++c) {
                    fc.f1ClassDims[c] = br.ReadBits(3) + 1;
                    fc.f1ClassSubclasses[c] = br.ReadBits(2);
                    if (fc.f1ClassSubclasses[c] > 0) {
                        fc.f1ClassMasterbook[c] = static_cast<int32_t>(br.ReadBits(8));
                        if (fc.f1ClassMasterbook[c] >= static_cast<int32_t>(cbCount)) {
                            return fail("floor1 " + std::to_string(i) + " invalid masterbook");
                        }
                    } else {
                        fc.f1ClassMasterbook[c] = -1;
                    }
                    uint32_t subCount = 1u << fc.f1ClassSubclasses[c];
                    for (uint32_t s = 0; s < subCount; ++s) {
                        fc.f1ClassSubBooks[c][s] = static_cast<int32_t>(br.ReadBits(8)) - 1;
                        if (fc.f1ClassSubBooks[c][s] >= static_cast<int32_t>(cbCount)) {
                            return fail("floor1 " + std::to_string(i) + " invalid subbook");
                        }
                    }
                }
                fc.f1Multiplier = br.ReadBits(2) + 1;
                fc.f1RangeBits = br.ReadBits(4);
                fc.f1X[0] = 0;
                fc.f1X[1] = 1 << fc.f1RangeBits;
                uint32_t vals = 2;
                for (uint32_t p = 0; p < fc.f1Partitions; ++p) {
                    uint32_t cls = fc.f1PartClass[p];
                    for (uint32_t j = 0; j < fc.f1ClassDims[cls]; ++j) {
                        if (vals >= 65) return fail("floor1 " + std::to_string(i) + " too many posts");
                        fc.f1X[vals++] = static_cast<int32_t>(br.ReadBits(static_cast<int>(fc.f1RangeBits)));
                    }
                }
                if (br.Eof()) return fail("floor1 " + std::to_string(i) + " EOF reading posts");
                fc.f1Values = vals;

                for (uint32_t k = 0; k < vals; ++k) {
                    fc.f1SortedOrder[k] = static_cast<uint8_t>(k);
                }
                std::sort(fc.f1SortedOrder, fc.f1SortedOrder + vals, [&](uint8_t a, uint8_t b) {
                    return fc.f1X[a] < fc.f1X[b];
                });

                for (uint32_t k = 2; k < vals; ++k) {
                    int32_t xk = fc.f1X[k];
                    int32_t bestLo = -1, loIdx = 0;
                    int32_t bestHi = INT32_MAX, hiIdx = 1;
                    for (uint32_t j = 0; j < k; ++j) {
                        int32_t xj = fc.f1X[j];
                        if (xj < xk && xj > bestLo) {
                            bestLo = xj;
                            loIdx = static_cast<int32_t>(j);
                        }
                        if (xj > xk && xj < bestHi) {
                            bestHi = xj;
                            hiIdx = static_cast<int32_t>(j);
                        }
                    }
                    fc.f1LowNeighbor[k] = static_cast<uint8_t>(loIdx);
                    fc.f1HighNeighbor[k] = static_cast<uint8_t>(hiIdx);
                }
            } else {
                return fail("floor " + std::to_string(i) + " unsupported type " + std::to_string(fc.type));
            }
        }

        // Residues
        uint32_t resCount = br.ReadBits(6) + 1;
        residues.resize(resCount);
        for (uint32_t i = 0; i < resCount; ++i) {
            ResidueConfig& rc = residues[i];
            rc.type = static_cast<uint16_t>(br.ReadBits(16));
            if (rc.type > 2 || br.Eof()) return fail("residue " + std::to_string(i) + " invalid type");
            rc.begin = br.ReadBits(24);
            rc.end = br.ReadBits(24);
            rc.partitionSize = br.ReadBits(24) + 1;
            rc.classifications = br.ReadBits(6) + 1;
            rc.classbook = br.ReadBits(8);
            if (rc.classbook >= cbCount || br.Eof()) return fail("residue " + std::to_string(i) + " invalid classbook");
            for (uint32_t k = 0; k < rc.classifications; ++k) {
                uint32_t lo = br.ReadBits(3);
                uint32_t hi = br.ReadFlag() ? br.ReadBits(5) : 0;
                rc.cascade[k] = static_cast<uint8_t>((hi << 3) | lo);
            }
            for (uint32_t k = 0; k < rc.classifications; ++k) {
                for (uint32_t s = 0; s < 8; ++s) {
                    if ((rc.cascade[k] & (1u << s)) != 0) {
                        int32_t bk = static_cast<int32_t>(br.ReadBits(8));
                        if (bk >= static_cast<int32_t>(cbCount)) {
                            return fail("residue " + std::to_string(i) + " invalid book");
                        }
                        rc.books[k][s] = bk;
                    } else {
                        rc.books[k][s] = -1;
                    }
                }
            }
            if (br.Eof()) return fail("residue " + std::to_string(i) + " EOF");
        }

        // Mappings
        uint32_t mapCount = br.ReadBits(6) + 1;
        mappings.resize(mapCount);
        for (uint32_t i = 0; i < mapCount; ++i) {
            MappingConfig& mc = mappings[i];
            if (br.ReadBits(16) != 0 || br.Eof()) return fail("mapping " + std::to_string(i) + " invalid type");
            mc.submaps = br.ReadFlag() ? (br.ReadBits(4) + 1) : 1;
            if (br.ReadFlag()) {
                uint32_t steps = br.ReadBits(8) + 1;
                mc.coupling.resize(steps);
                int chBits = Ilog(static_cast<int64_t>(channels) - 1);
                for (uint32_t s = 0; s < steps; ++s) {
                    mc.coupling[s].magnitude = br.ReadBits(chBits);
                    mc.coupling[s].angle = br.ReadBits(chBits);
                    if (mc.coupling[s].magnitude >= channels ||
                        mc.coupling[s].angle >= channels ||
                        mc.coupling[s].magnitude == mc.coupling[s].angle) {
                        return fail("mapping " + std::to_string(i) + " invalid coupling");
                    }
                }
            }
            if (br.ReadBits(2) != 0) return fail("mapping " + std::to_string(i) + " nonzero reserved");
            mc.mux.assign(channels, 0);
            if (mc.submaps > 1) {
                for (uint32_t ch = 0; ch < channels; ++ch) {
                    mc.mux[ch] = static_cast<uint8_t>(br.ReadBits(4));
                    if (mc.mux[ch] >= mc.submaps) return fail("mapping " + std::to_string(i) + " invalid mux");
                }
            }
            mc.submapFloor.resize(mc.submaps);
            mc.submapResidue.resize(mc.submaps);
            for (uint32_t s = 0; s < mc.submaps; ++s) {
                (void)br.ReadBits(8); // reserved time config
                mc.submapFloor[s] = static_cast<uint8_t>(br.ReadBits(8));
                mc.submapResidue[s] = static_cast<uint8_t>(br.ReadBits(8));
                if (mc.submapFloor[s] >= floorCount || mc.submapResidue[s] >= resCount) {
                    return fail("mapping " + std::to_string(i) + " invalid submap floor/residue");
                }
            }
            if (br.Eof()) return fail("mapping " + std::to_string(i) + " EOF");
        }

        // Modes
        uint32_t modeCount = br.ReadBits(6) + 1;
        modes.resize(modeCount);
        for (uint32_t i = 0; i < modeCount; ++i) {
            modes[i].blockFlag = br.ReadFlag();
            modes[i].windowType = static_cast<uint16_t>(br.ReadBits(16));
            modes[i].transformType = static_cast<uint16_t>(br.ReadBits(16));
            modes[i].mapping = static_cast<uint8_t>(br.ReadBits(8));
            if (modes[i].windowType != 0 || modes[i].transformType != 0 || modes[i].mapping >= mapCount) {
                return fail("mode " + std::to_string(i) + " invalid fields");
            }
        }
        bool framing = br.ReadFlag();
        if (br.Eof() || !framing) return fail("missing framing bit");

        imdct0.Init(bs0);
        imdct1.Init(bs1);
        BuildWindow(winShort, bs0 / 2);
        BuildWindow(winLong, bs1 / 2);
        prevRight.assign(channels, std::vector<float>(bs1 / 2, 0.0f));
        chBufs.assign(channels, std::vector<float>(bs1 / 2, 0.0f));
        resBufs.assign(channels, std::vector<float>(bs1 / 2, 0.0f));
        imdctOut.assign(bs1, 0.0f);
        type2Interleaved.assign((bs1 / 2) * channels, 0.0f);
        return true;
    }

    bool DecodeFloorPacket(BitReader& br, const FloorConfig& fc, FloorPacketData& out) {
        out.nonzero = false;
        if (fc.type == 0) {
            uint32_t amp = br.ReadBits(static_cast<int>(fc.f0AmpBits));
            if (br.Eof() || amp == 0) return false;
            uint32_t bookIdx = br.ReadBits(Ilog(static_cast<int64_t>(fc.f0Books.size())));
            if (br.Eof() || bookIdx >= fc.f0Books.size()) return false;
            const Codebook& cb = codebooks[fc.f0Books[bookIdx]];
            if (cb.dims == 0) return false;
            out.f0Amp = static_cast<float>(amp) / static_cast<float>((1u << fc.f0AmpBits) - 1u) *
                        static_cast<float>(fc.f0AmpOffset);
            out.f0Lsp.assign(fc.f0Order, 0.0f);
            float last = 0.0f;
            vqScratch.resize(cb.dims);
            for (uint32_t k = 0; k < fc.f0Order; ) {
                int32_t sym = cb.DecodeSymbol(br);
                if (sym < 0 || !cb.DecodeVqVector(static_cast<uint32_t>(sym), vqScratch.data())) {
                    return false;
                }
                for (uint32_t j = 0; j < cb.dims && k < fc.f0Order; ++j, ++k) {
                    out.f0Lsp[k] = vqScratch[j] + last;
                }
                if (k > 0) last = out.f0Lsp[k - 1];
            }
            out.nonzero = true;
            return true;
        }

        // Floor 1 packet decode (Vorbis I §7.2.3)
        if (!br.ReadFlag() || br.Eof()) return false;
        static constexpr int32_t kRangeTable[4] = {256, 128, 86, 64};
        int32_t range = kRangeTable[std::clamp<uint32_t>(fc.f1Multiplier, 1, 4) - 1];
        int yBits = Ilog(range - 1);
        int32_t yList[66]{};
        yList[0] = static_cast<int32_t>(br.ReadBits(yBits));
        yList[1] = static_cast<int32_t>(br.ReadBits(yBits));
        if (br.Eof()) return false;

        uint32_t offset = 2;
        for (uint32_t p = 0; p < fc.f1Partitions; ++p) {
            uint32_t cls = fc.f1PartClass[p];
            uint32_t cdim = fc.f1ClassDims[cls];
            uint32_t cbits = fc.f1ClassSubclasses[cls];
            uint32_t csub = (1u << cbits) - 1u;
            uint32_t cval = 0;
            if (cbits > 0) {
                int32_t mb = fc.f1ClassMasterbook[cls];
                if (mb < 0) return false;
                int32_t sym = codebooks[mb].DecodeSymbol(br);
                if (sym < 0) return false;
                cval = static_cast<uint32_t>(sym);
            }
            for (uint32_t j = 0; j < cdim; ++j) {
                int32_t bk = fc.f1ClassSubBooks[cls][cval & csub];
                cval >>= cbits;
                if (bk >= 0) {
                    int32_t sym = codebooks[bk].DecodeSymbol(br);
                    if (sym < 0) return false;
                    yList[offset + j] = sym;
                } else {
                    yList[offset + j] = 0;
                }
            }
            offset += cdim;
        }
        if (br.Eof()) return false;

        // Vorbis I §7.2.4 Step 1: amplitude value synthesis
        out.f1FinalY[0] = yList[0];
        out.f1FinalY[1] = yList[1];
        out.f1Step2Flag[0] = true;
        out.f1Step2Flag[1] = true;
        for (uint32_t i = 2; i < fc.f1Values; ++i) {
            uint32_t lo = fc.f1LowNeighbor[i];
            uint32_t hi = fc.f1HighNeighbor[i];
            int32_t predicted = RenderPoint(
                fc.f1X[lo], out.f1FinalY[lo], fc.f1X[hi], out.f1FinalY[hi], fc.f1X[i]);
            int32_t val = yList[i];
            int32_t highRoom = range - predicted;
            int32_t lowRoom = predicted;
            int32_t room = (highRoom < lowRoom ? highRoom : lowRoom) * 2;
            if (val != 0) {
                out.f1Step2Flag[lo] = true;
                out.f1Step2Flag[hi] = true;
                out.f1Step2Flag[i] = true;
                if (val >= room) {
                    out.f1FinalY[i] = (highRoom > lowRoom)
                        ? (val - lowRoom + predicted)
                        : (predicted - val + highRoom - 1);
                } else {
                    out.f1FinalY[i] = ((val & 1) != 0)
                        ? (predicted - ((val + 1) >> 1))
                        : (predicted + (val >> 1));
                }
            } else {
                out.f1Step2Flag[i] = false;
                out.f1FinalY[i] = predicted;
            }
        }
        out.nonzero = true;
        return true;
    }

    void ApplyFloorCurve(const FloorConfig& fc, const FloorPacketData& fd, bool isLong, float* curve, size_t n) {
        if (!fd.nonzero) {
            std::memset(curve, 0, n * sizeof(float));
            return;
        }
        if (fc.type == 0) {
            int bIdx = isLong ? 1 : 0;
            const auto& barkMap = fc.f0BarkMap[bIdx];
            uint32_t m = fc.f0Order;
            double ampTerm = static_cast<double>(fd.f0Amp) - static_cast<double>(fc.f0AmpOffset);
            for (size_t i = 0; i < n; ) {
                int32_t curMap = barkMap[i];
                if (curMap < 0) break;
                double omega = kPi * static_cast<double>(curMap) / static_cast<double>(fc.f0BarkMapSize);
                double w = 2.0 * std::cos(omega);
                double p = 1.0, q = 1.0;
                if ((m & 1u) != 0) {
                    for (uint32_t j = 0; j + 1 < m; j += 2) {
                        double c1 = 2.0 * std::cos(fd.f0Lsp[j]);
                        double c2 = 2.0 * std::cos(fd.f0Lsp[j + 1]);
                        p *= (c1 - w) * (c1 - w);
                        q *= (c2 - w) * (c2 - w);
                    }
                    double cLast = 2.0 * std::cos(fd.f0Lsp[m - 1]);
                    p *= (cLast - w) * (cLast - w);
                    p *= (4.0 - w * w);
                    q *= 0.25 * (4.0 - w * w);
                } else {
                    for (uint32_t j = 0; j + 1 < m; j += 2) {
                        double c1 = 2.0 * std::cos(fd.f0Lsp[j]);
                        double c2 = 2.0 * std::cos(fd.f0Lsp[j + 1]);
                        p *= (c1 - w) * (c1 - w);
                        q *= (c2 - w) * (c2 - w);
                    }
                    p *= 0.5 * (2.0 - w);
                    q *= 0.5 * (2.0 + w);
                }
                double denom = std::sqrt(p + q);
                float gain = (denom > 0.0)
                    ? static_cast<float>(std::exp((ampTerm * 0.11512925) / denom))
                    : 0.0f;
                do {
                    curve[i++] *= gain;
                } while (i < n && barkMap[i] == curMap);
            }
            return;
        }

        // Floor 1 Step 2 curve rendering (Vorbis I §7.2.4)
        int32_t hx = 0;
        int32_t lx = 0;
        int32_t ly = fd.f1FinalY[0] * static_cast<int32_t>(fc.f1Multiplier);
        for (uint32_t i = 1; i < fc.f1Values; ++i) {
            uint8_t idx = fc.f1SortedOrder[i];
            if (fd.f1Step2Flag[idx]) {
                int32_t hy = fd.f1FinalY[idx] * static_cast<int32_t>(fc.f1Multiplier);
                hx = fc.f1X[idx];
                RenderLine(lx, ly, hx, hy, curve, n);
                lx = hx;
                ly = hy;
            }
        }
        if (hx < static_cast<int32_t>(n)) {
            RenderLine(hx, ly, static_cast<int32_t>(n), ly, curve, n);
        }
    }

    void DecodeResidue(
        BitReader& br,
        const ResidueConfig& rc,
        const std::vector<uint32_t>& submapChs,
        const std::vector<bool>& chNonzero,
        size_t n) {
        if (submapChs.empty()) return;
        for (uint32_t c : submapChs) {
            std::memset(resBufs[c].data(), 0, n * sizeof(float));
        }

        const Codebook& classbook = codebooks[rc.classbook];
        uint32_t partWords = classbook.dims;
        if (partWords == 0 || rc.partitionSize == 0) return;

        if (rc.type == 2) {
            bool anyNonzero = false;
            for (uint32_t c : submapChs) {
                if (chNonzero[c]) { anyNonzero = true; break; }
            }
            if (!anyNonzero) return;

            size_t chCount = submapChs.size();
            size_t totalN = n * chCount;
            size_t limitBegin = std::min<size_t>(rc.begin, totalN);
            size_t limitEnd = std::min<size_t>(rc.end, totalN);
            if (limitEnd <= limitBegin) return;

            size_t partsToRead = (limitEnd - limitBegin) / rc.partitionSize;
            size_t classSlots = ((partsToRead + partWords - 1) / partWords) * partWords;
            std::vector<uint32_t> classifications(classSlots, 0);
            std::memset(type2Interleaved.data(), 0, totalN * sizeof(float));

            for (int pass = 0; pass < 8; ++pass) {
                size_t pIdx = 0;
                while (pIdx < partsToRead) {
                    if (pass == 0) {
                        int32_t temp = classbook.DecodeSymbol(br);
                        if (temp < 0 || br.Eof()) goto done_type2;
                        uint32_t u = static_cast<uint32_t>(temp);
                        for (int k = static_cast<int>(partWords) - 1; k >= 0; --k) {
                            classifications[pIdx + static_cast<size_t>(k)] = u % rc.classifications;
                            u /= rc.classifications;
                        }
                    }
                    for (uint32_t k = 0; k < partWords && pIdx < partsToRead; ++k, ++pIdx) {
                        uint32_t cls = classifications[pIdx];
                        int32_t bk = rc.books[cls][pass];
                        if (bk < 0) continue;
                        const Codebook& cb = codebooks[bk];
                        if (cb.dims == 0) continue;
                        vqScratch.resize(cb.dims);
                        size_t offset = limitBegin + pIdx * rc.partitionSize;
                        for (uint32_t s = 0; s < rc.partitionSize; s += cb.dims) {
                            int32_t sym = cb.DecodeSymbol(br);
                            if (sym < 0) goto done_type2;
                            if (!cb.DecodeVqVector(static_cast<uint32_t>(sym), vqScratch.data())) goto done_type2;
                            for (uint32_t d = 0; d < cb.dims && (offset + s + d) < totalN; ++d) {
                                type2Interleaved[offset + s + d] += vqScratch[d];
                            }
                        }
                    }
                }
            }
        done_type2:
            for (size_t i = 0; i < n; ++i) {
                for (size_t j = 0; j < chCount; ++j) {
                    resBufs[submapChs[j]][i] = type2Interleaved[i * chCount + j];
                }
            }
            return;
        }

        // Type 0 and Type 1
        std::vector<uint32_t> activeChs;
        for (uint32_t c : submapChs) {
            if (chNonzero[c]) activeChs.push_back(c);
        }
        if (activeChs.empty()) return;

        size_t limitBegin = std::min<size_t>(rc.begin, n);
        size_t limitEnd = std::min<size_t>(rc.end, n);
        if (limitEnd <= limitBegin) return;

        size_t partsToRead = (limitEnd - limitBegin) / rc.partitionSize;
        size_t classSlots = ((partsToRead + partWords - 1) / partWords) * partWords;
        std::vector<std::vector<uint32_t>> classifications(
            activeChs.size(), std::vector<uint32_t>(classSlots, 0));

        for (int pass = 0; pass < 8; ++pass) {
            size_t pIdx = 0;
            while (pIdx < partsToRead) {
                if (pass == 0) {
                    for (size_t j = 0; j < activeChs.size(); ++j) {
                        int32_t temp = classbook.DecodeSymbol(br);
                        if (temp < 0 || br.Eof()) return;
                        uint32_t u = static_cast<uint32_t>(temp);
                        for (int k = static_cast<int>(partWords) - 1; k >= 0; --k) {
                            classifications[j][pIdx + static_cast<size_t>(k)] = u % rc.classifications;
                            u /= rc.classifications;
                        }
                    }
                }
                for (uint32_t k = 0; k < partWords && pIdx < partsToRead; ++k, ++pIdx) {
                    for (size_t j = 0; j < activeChs.size(); ++j) {
                        uint32_t cls = classifications[j][pIdx];
                        int32_t bk = rc.books[cls][pass];
                        if (bk < 0) continue;
                        const Codebook& cb = codebooks[bk];
                        if (cb.dims == 0) continue;
                        vqScratch.resize(cb.dims);
                        float* dst = resBufs[activeChs[j]].data();
                        size_t offset = limitBegin + pIdx * rc.partitionSize;
                        if (rc.type == 0) {
                            uint32_t step = rc.partitionSize / cb.dims;
                            for (uint32_t s = 0; s < step; ++s) {
                                int32_t sym = cb.DecodeSymbol(br);
                                if (sym < 0) return;
                                if (!cb.DecodeVqVector(static_cast<uint32_t>(sym), vqScratch.data())) return;
                                for (uint32_t d = 0; d < cb.dims; ++d) {
                                    size_t idx = offset + s + static_cast<size_t>(d) * step;
                                    if (idx < n) dst[idx] += vqScratch[d];
                                }
                            }
                        } else {
                            for (uint32_t s = 0; s < rc.partitionSize; s += cb.dims) {
                                int32_t sym = cb.DecodeSymbol(br);
                                if (sym < 0) return;
                                if (!cb.DecodeVqVector(static_cast<uint32_t>(sym), vqScratch.data())) return;
                                for (uint32_t d = 0; d < cb.dims; ++d) {
                                    size_t idx = offset + s + d;
                                    if (idx < n) dst[idx] += vqScratch[d];
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    bool DecodeNextAudioPacket() {
        if (eofReached) return false;
        OggPacket pkt;
        while (demux.ReadNextPacket(pkt, true)) {
            if (pkt.data.empty()) continue;
            BitReader br(pkt.data.data(), pkt.data.size());
            // Audio packets have leading packet type bit == 0.
            if (br.ReadFlag()) continue;

            int modeBits = Ilog(static_cast<int64_t>(modes.size()) - 1);
            uint32_t modeIdx = br.ReadBits(modeBits);
            if (br.Eof() || modeIdx >= modes.size()) continue;

            const ModeConfig& mode = modes[modeIdx];
            bool isLong = mode.blockFlag;
            uint32_t n = isLong ? bs1 : bs0;
            uint32_t halfN = n / 2;

            bool prevWinFlag = false;
            bool nextWinFlag = false;
            if (isLong) {
                prevWinFlag = br.ReadFlag();
                nextWinFlag = br.ReadFlag();
                if (br.Eof()) continue;
            }

            const MappingConfig& mc = mappings[mode.mapping];

            // Step 1: floor decode
            std::vector<FloorPacketData> floorData(channels);
            std::vector<bool> chNonzero(channels, false);
            for (uint32_t c = 0; c < channels; ++c) {
                uint32_t sm = mc.mux[c];
                const FloorConfig& fc = floors[mc.submapFloor[sm]];
                if (DecodeFloorPacket(br, fc, floorData[c])) {
                    chNonzero[c] = true;
                }
            }

            // Step 2: nonzero vector propagation across polar coupling pairs
            for (const auto& step : mc.coupling) {
                if (chNonzero[step.magnitude] || chNonzero[step.angle]) {
                    chNonzero[step.magnitude] = true;
                    chNonzero[step.angle] = true;
                }
            }

            // Step 3: residue decode per submap
            for (uint32_t sm = 0; sm < mc.submaps; ++sm) {
                std::vector<uint32_t> smChs;
                for (uint32_t c = 0; c < channels; ++c) {
                    if (mc.mux[c] == sm) smChs.push_back(c);
                }
                DecodeResidue(br, residues[mc.submapResidue[sm]], smChs, chNonzero, halfN);
            }

            // Step 4: inverse polar channel coupling (reverse order)
            for (size_t s = mc.coupling.size(); s > 0; --s) {
                const CouplingStep& step = mc.coupling[s - 1];
                float* mVec = resBufs[step.magnitude].data();
                float* aVec = resBufs[step.angle].data();
                for (size_t i = 0; i < halfN; ++i) {
                    float m = mVec[i];
                    float a = aVec[i];
                    float newM = 0.0f, newA = 0.0f;
                    if (m > 0.0f) {
                        if (a > 0.0f) { newM = m; newA = m - a; }
                        else { newA = m; newM = m + a; }
                    } else {
                        if (a > 0.0f) { newM = m; newA = m + a; }
                        else { newA = m; newM = m - a; }
                    }
                    mVec[i] = newM;
                    aVec[i] = newA;
                }
            }

            // Step 5: dot product with floor curve + IMDCT + windowing
            uint32_t leftN = (isLong && !prevWinFlag) ? (bs0 / 2) : halfN;
            uint32_t leftStart = (isLong && !prevWinFlag) ? (n / 4 - bs0 / 4) : 0;
            uint32_t leftEnd = (isLong && !prevWinFlag) ? (n / 4 + bs0 / 4) : halfN;
            uint32_t rightN = (isLong && !nextWinFlag) ? (bs0 / 2) : halfN;
            uint32_t rightStart = (isLong && !nextWinFlag) ? (3 * n / 4 - bs0 / 4) : halfN;
            uint32_t rightEnd = (isLong && !nextWinFlag) ? (3 * n / 4 + bs0 / 4) : n;

            const std::vector<float>& lWin = (leftN == bs0 / 2) ? winShort : winLong;
            const std::vector<float>& rWin = (rightN == bs0 / 2) ? winShort : winLong;
            const ImdctPlan& plan = isLong ? imdct1 : imdct0;

            uint32_t outFrames = 0;
            if (hasPrevBlock) {
                outFrames = (prevBlockSize + n) / 4;
            }
            size_t basePos = stereoOutQueue.size();
            if (outFrames > 0) {
                stereoOutQueue.resize(basePos + static_cast<size_t>(outFrames) * 2, 0.0f);
            }

            for (uint32_t c = 0; c < channels; ++c) {
                float* spec = resBufs[c].data();
                const FloorConfig& fc = floors[mc.submapFloor[mc.mux[c]]];
                ApplyFloorCurve(fc, floorData[c], isLong, spec, halfN);

                plan.Compute(spec, imdctOut.data(), fftWork);

                // Apply Vorbis window to left and right halves.
                for (uint32_t i = 0; i < leftStart; ++i) imdctOut[i] = 0.0f;
                for (uint32_t i = leftStart; i < leftEnd; ++i) imdctOut[i] *= lWin[i - leftStart];
                for (uint32_t i = rightStart; i < rightEnd; ++i) imdctOut[i] *= rWin[rightEnd - 1 - i];
                for (uint32_t i = rightEnd; i < n; ++i) imdctOut[i] = 0.0f;

                if (hasPrevBlock && outFrames > 0) {
                    const float* prevR = prevRight[c].data();
                    float gainL = 0.0f, gainR = 0.0f;
                    if (channels == 1) { gainL = 1.0f; gainR = 1.0f; }
                    else if (channels == 2) {
                        if (c == 0) gainL = 1.0f;
                        else gainR = 1.0f;
                    } else if (channels == 3 || channels == 5 || channels == 6) {
                        if (c == 0) gainL = 1.0f;
                        else if (c == 1) { gainL = 0.70710678f; gainR = 0.70710678f; }
                        else if (c == 2) gainR = 1.0f;
                    } else {
                        if (c == 0) gainL = 1.0f;
                        else if (c == 1) gainR = 1.0f;
                    }

                    auto addSample = [&](uint32_t idx, float s) {
                        if (!std::isfinite(s)) return;
                        stereoOutQueue[basePos + static_cast<size_t>(idx) * 2 + 0] += s * gainL;
                        stereoOutQueue[basePos + static_cast<size_t>(idx) * 2 + 1] += s * gainR;
                    };

                    if (prevBlockSize == n) {
                        for (uint32_t i = 0; i < halfN; ++i) {
                            addSample(i, prevR[i] + imdctOut[i]);
                        }
                    } else if (prevBlockSize == bs1 && n == bs0) {
                        uint32_t lead = (bs1 - bs0) / 4;
                        for (uint32_t i = 0; i < lead; ++i) {
                            addSample(i, prevR[i]);
                        }
                        for (uint32_t i = 0; i < bs0 / 2; ++i) {
                            addSample(lead + i, prevR[lead + i] + imdctOut[i]);
                        }
                    } else {
                        uint32_t lead = (bs1 - bs0) / 4;
                        for (uint32_t i = 0; i < bs0 / 2; ++i) {
                            addSample(i, prevR[i] + imdctOut[lead + i]);
                        }
                        for (uint32_t i = 0; i < lead; ++i) {
                            addSample(bs0 / 2 + i, imdctOut[lead + bs0 / 2 + i]);
                        }
                    }
                }

                std::memcpy(prevRight[c].data(), imdctOut.data() + halfN, halfN * sizeof(float));
            }

            hasPrevBlock = true;
            prevBlockSize = n;
            lastPacketGranule = pkt.granulePos;
            lastPacketIsEos = pkt.isEos;

            if (outFrames > 0) {
                uint64_t nextDecoded = framesDecoded + outFrames;
                if (pkt.isEos && pkt.granulePos >= 0) {
                    uint64_t limit = static_cast<uint64_t>(pkt.granulePos);
                    if (nextDecoded > limit) {
                        uint64_t keep = (limit > framesDecoded) ? (limit - framesDecoded) : 0;
                        stereoOutQueue.resize(basePos + static_cast<size_t>(keep) * 2);
                        nextDecoded = limit;
                    }
                    eofReached = true;
                }
                framesDecoded = nextDecoded;
                if (stereoOutQueue.size() > basePos) {
                    return true;
                }
            }
            if (pkt.isEos) {
                eofReached = true;
                return false;
            }
        }
        eofReached = true;
        return false;
    }

    void ResetDecodeState() {
        hasPrevBlock = false;
        prevBlockSize = 0;
        for (auto& v : prevRight) {
            std::fill(v.begin(), v.end(), 0.0f);
        }
        stereoOutQueue.clear();
        stereoQueuePos = 0;
        framesDecoded = 0;
        eofReached = false;
        lastPacketGranule = -1;
        lastPacketIsEos = false;
    }
};

// ============================================================================
// Public OggVorbisStream Methods
// ============================================================================
OggVorbisStream::OggVorbisStream(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
OggVorbisStream::~OggVorbisStream() = default;

std::unique_ptr<OggVorbisStream> OggVorbisStream::Open(const std::wstring& wpath, std::string* outError) {
    auto setErr = [&](const std::string& msg) {
        if (outError) *outError = msg;
    };
    auto impl = std::make_unique<Impl>();
    if (!impl->demux.Open(wpath)) {
        setErr("demux.Open failed");
        return nullptr;
    }

    // Locate first BOS logical bitstream starting with "\x01vorbis".
    OggPacket pkt1, pkt2, pkt3;
    bool foundId = false;
    for (int tries = 0; tries < 64; ++tries) {
        uint8_t ht = 0;
        int64_t gran = -1;
        uint32_t ser = 0;
        std::vector<uint8_t> segs, body;
        if (!impl->demux.ReadNextPage(ht, gran, ser, segs, body)) {
            setErr("BOS Vorbis page not found");
            return nullptr;
        }
        if ((ht & 0x02u) == 0) continue;
        if (body.size() >= 7 && body[0] == 1 && std::memcmp(body.data() + 1, "vorbis", 6) == 0) {
            impl->demux.SetSerial(ser);
            pkt1.data = body;
            foundId = true;
            break;
        }
    }
    if (!foundId) {
        setErr("BOS Vorbis ID packet not found");
        return nullptr;
    }
    if (!impl->ParseIdHeader(pkt1.data, outError)) return nullptr;
    if (!impl->demux.ReadNextPacket(pkt2, true)) {
        setErr("CommentHeader: failed reading packet");
        return nullptr;
    }
    if (!impl->ParseCommentHeader(pkt2.data, outError)) return nullptr;
    if (!impl->demux.ReadNextPacket(pkt3, true)) {
        setErr("SetupHeader: failed reading packet");
        return nullptr;
    }
    if (!impl->ParseSetupHeader(pkt3.data, outError)) return nullptr;

    impl->audioStartOffset = impl->demux.CurrentPageEndOffset();
    impl->totalNativeFrames = impl->demux.ScanTotalGranule(impl->audioStartOffset);
    return std::unique_ptr<OggVorbisStream>(new OggVorbisStream(std::move(impl)));
}

uint32_t OggVorbisStream::SampleRate() const { return impl_->sampleRate; }
uint32_t OggVorbisStream::Channels() const { return impl_->channels; }
uint64_t OggVorbisStream::TotalNativeFrames() const { return impl_->totalNativeFrames; }
const LoopTags& OggVorbisStream::GetLoopTags() const { return impl_->loopTags; }

size_t OggVorbisStream::ReadStereoFloat(float* outStereo, size_t maxFrames) {
    if (!outStereo || maxFrames == 0) return 0;
    size_t produced = 0;
    while (produced < maxFrames) {
        size_t avail = (impl_->stereoOutQueue.size() - impl_->stereoQueuePos) / 2;
        if (avail > 0) {
            size_t take = std::min(avail, maxFrames - produced);
            std::memcpy(
                outStereo + produced * 2,
                impl_->stereoOutQueue.data() + impl_->stereoQueuePos,
                take * 2 * sizeof(float));
            impl_->stereoQueuePos += take * 2;
            produced += take;
            if (impl_->stereoQueuePos >= impl_->stereoOutQueue.size()) {
                impl_->stereoOutQueue.clear();
                impl_->stereoQueuePos = 0;
            }
            continue;
        }
        if (!impl_->DecodeNextAudioPacket()) {
            break;
        }
    }
    return produced;
}

bool OggVorbisStream::SeekToNativeFrame(uint64_t targetNativeFrame) {
    impl_->ResetDecodeState();
    if (targetNativeFrame == 0) {
        return impl_->demux.SeekFile(impl_->audioStartOffset);
    }

    // For short/medium seek targets (or single-page/small streams), decode forward from start
    // for guaranteed sample-exact positioning without relying on mid-stream granule hints.
    if (targetNativeFrame <= static_cast<uint64_t>(impl_->sampleRate) * 15u ||
        impl_->demux.FileSize() <= impl_->audioStartOffset + 65536u) {
        if (!impl_->demux.SeekFile(impl_->audioStartOffset)) return false;
        float skipBuf[256 * 2];
        uint64_t rem = targetNativeFrame;
        while (rem > 0) {
            size_t want = (rem > 256) ? 256 : static_cast<size_t>(rem);
            size_t got = ReadStereoFloat(skipBuf, want);
            if (got == 0) break;
            rem -= got;
        }
        return true;
    }

    uint64_t seekOff = impl_->demux.FindSeekOffset(impl_->audioStartOffset, targetNativeFrame, impl_->bs1);
    if (!impl_->demux.SeekFile(seekOff)) return false;

    float skipBuf[256 * 2];
    if (seekOff == impl_->audioStartOffset) {
        uint64_t rem = targetNativeFrame;
        while (rem > 0) {
            size_t want = (rem > 256) ? 256 : static_cast<size_t>(rem);
            size_t got = ReadStereoFloat(skipBuf, want);
            if (got == 0) break;
            rem -= got;
        }
        return true;
    }

    // Advance packet-by-packet until the first page granule anchors framesDecoded.
    while (impl_->DecodeNextAudioPacket()) {
        if (impl_->lastPacketGranule >= 0) {
            impl_->framesDecoded = static_cast<uint64_t>(impl_->lastPacketGranule);
            impl_->stereoOutQueue.clear();
            impl_->stereoQueuePos = 0;
            break;
        }
        impl_->stereoOutQueue.clear();
        impl_->stereoQueuePos = 0;
    }
    if (targetNativeFrame > impl_->framesDecoded && !impl_->eofReached) {
        uint64_t rem = targetNativeFrame - impl_->framesDecoded;
        while (rem > 0) {
            size_t want = (rem > 256) ? 256 : static_cast<size_t>(rem);
            size_t got = ReadStereoFloat(skipBuf, want);
            if (got == 0) break;
            rem -= got;
        }
    }
    return true;
}

bool OggVorbisStream::SelfTestImdct() {
    static constexpr size_t kSizes[] = {64, 128, 256, 512, 1024, 2048};
    std::vector<float> spec;
    std::vector<float> fastY;
    std::vector<std::complex<double>> work;

    for (size_t n : kSizes) {
        size_t half = n / 2;
        spec.resize(half);
        fastY.assign(n, 0.0f);
        for (size_t k = 0; k < half; ++k) {
            // Deterministic pseudo-random spectrum in [-1, 1].
            uint32_t h = static_cast<uint32_t>((k * 2654435761u) ^ (n * 40503u));
            spec[k] = static_cast<float>((static_cast<double>(h & 0xFFFFu) / 32768.0) - 1.0);
        }

        ImdctPlan plan;
        plan.Init(n);
        plan.Compute(spec.data(), fastY.data(), work);

        float maxErr = 0.0f;
        for (size_t t = 0; t < n; ++t) {
            double ref = 0.0;
            double base = (kPi / (2.0 * static_cast<double>(n))) *
                          (2.0 * static_cast<double>(t) + 1.0 + static_cast<double>(half));
            for (size_t k = 0; k < half; ++k) {
                ref += static_cast<double>(spec[k]) *
                       std::cos(base * (2.0 * static_cast<double>(k) + 1.0));
            }
            float err = static_cast<float>(std::fabs(static_cast<double>(fastY[t]) - ref));
            if (err > maxErr) maxErr = err;
        }
        if (!(maxErr < 1e-4f)) {
            return false;
        }
    }
    return true;
}

} // namespace tml::ogg

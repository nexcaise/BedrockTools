#pragma once

// Block Entity (BE) counter for the Debug Menu.
//
// LevelChunk::mBlockEntities is a LevelChunkBlockActorStorage whose first real
// member is an unordered_map<ChunkBlockPos, shared_ptr<BlockActor>> (mMap).
// BE count of a chunk == mMap.size().
//
// The offset of mBlockEntities differs between game versions / platforms and the
// Android (libc++) layout is not the same as the MSVC layout in LeviLamina, so the
// offset is calibrated at runtime by looking for the unmistakable shape of
// LevelChunkBlockActorStorage in a few loaded chunks (see isStorageAt()).

#include <bedrocktools/sdk/Types.hpp>
#include <bedrocktools/sdk/Offsets.hpp>
#include <bedrocktools/sdk/world/Chunk.hpp>
#include <bedrocktools/sdk/world/BlockSource.hpp>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <iterator>
#include <unistd.h>
#include <vector>

namespace bedrocktools::sdk::blockentity {

// Fault-tolerant memory read: write() to a pipe fails with EFAULT instead of
// crashing when the source range is not mapped.
class SafeReader {
public:
    SafeReader() {
        if (pipe(mFds) == 0) {
            mOk = true;
            fcntl(mFds[0], F_SETFL, O_NONBLOCK);
            fcntl(mFds[1], F_SETFL, O_NONBLOCK);
        }
    }
    ~SafeReader() {
        if (mOk) { close(mFds[0]); close(mFds[1]); }
    }
    SafeReader(const SafeReader&) = delete;
    SafeReader& operator=(const SafeReader&) = delete;

    bool read(const void* address, void* out, std::size_t size) {
        if (!mOk || !address || !out || size == 0 || size > kMaxChunk) return false;
        const auto written = ::write(mFds[1], address, size);
        if (written != static_cast<ssize_t>(size)) {
            drain();
            return false;
        }
        std::size_t got = 0;
        auto* dst = static_cast<std::uint8_t*>(out);
        while (got < size) {
            const auto n = ::read(mFds[0], dst + got, size - got);
            if (n <= 0) { drain(); return false; }
            got += static_cast<std::size_t>(n);
        }
        return true;
    }

private:
    static constexpr std::size_t kMaxChunk = 4096;

    void drain() {
        std::uint8_t sink[256];
        while (::read(mFds[0], sink, sizeof(sink)) > 0) {}
    }

    int  mFds[2] = {-1, -1};
    bool mOk = false;
};

class Counter {
public:
    // Android/libc++ layout of LevelChunkBlockActorStorage:
    //   +0   bool const mTrackPermanentlyRendered
    //   +8   unordered_map mMap                         (40 bytes)
    //          +8 buckets, +16 bucketCount, +24 firstNode, +32 size, +40 max_load_factor
    //   +48  vector mVanillaRenderBlockActorComponents  (24 bytes)
    //   +72  unordered_set mPermanentRenderingLocations (40 bytes, max_load_factor @ +104)
    //   +112 vector mVanillaTickBlockActorComponents    (24 bytes)
    static constexpr std::size_t kMapSizeField = 8 + 24;  // mMap +24 = size_
    static constexpr std::size_t kStorageSize  = 136;

    enum class State { Calibrating, Ready, Failed };

    // manualOffset >= 0 forces an offset (config "blockEntityOffset"), -1 = auto.
    void setManualOffset(int manualOffset) {
        if (manualOffset == mManualOffset) return;
        mManualOffset = manualOffset;
        reset();
    }

    void reset() {
        mState = State::Calibrating;
        mOffset = 0;
        mCandidates.clear();
        mHaveCandidates = false;
        mSamples = 0;
        mAttempts = 0;
    }

    State state() const { return mState; }
    std::size_t offset() const { return mOffset; }

    // Number of block entities in one chunk, -1 if unknown.
    int countChunk(LevelChunk* chunk) {
        if (!chunk) return -1;
        if (mManualOffset >= 0 && mState != State::Ready) {
            mOffset = static_cast<std::size_t>(mManualOffset);
            mState = State::Ready;
        }
        if (mState == State::Ready) return readCount(chunk, mOffset);
        calibrate(chunk);
        return mState == State::Ready ? readCount(chunk, mOffset) : -1;
    }

    // Total over a square of chunks around `center`. Returns -1 if not usable (yet).
    int countArea(BlockSource* source, const ChunkPos& center, int radius, int* centerCount = nullptr) {
        if (!source) return -1;
        if (centerCount) *centerCount = -1;
        long total = 0;
        bool any = false;
        for (int dz = -radius; dz <= radius; ++dz) {
            for (int dx = -radius; dx <= radius; ++dx) {
                const ChunkPos pos{center.x + dx, center.z + dz};
                const int n = countChunk(source->chunk(pos));
                if (n < 0) continue;
                any = true;
                total += n;
                if (centerCount && dx == 0 && dz == 0) *centerCount = n;
            }
        }
        return any ? static_cast<int>(std::min<long>(total, 0x7fffffff)) : -1;
    }

private:
    // Window (relative to the chunk object) scanned for the storage.
    static constexpr std::size_t kScanBegin = 0x1000;
    static constexpr std::size_t kScanEnd   = 0x1A00;
    static constexpr int         kSamplesNeeded = 3;
    static constexpr int         kMaxAttempts   = 400;

    static std::uint64_t u64(const std::uint8_t* base, std::size_t off) {
        std::uint64_t v;
        std::memcpy(&v, base + off, sizeof(v));
        return v;
    }
    static bool isPtr(std::uint64_t v) {
        return v >= 0x10000ull && v < (1ull << 48) && (v & 7u) == 0;
    }
    static bool isVector(const std::uint8_t* base, std::size_t off) {
        const auto b = u64(base, off), e = u64(base, off + 8), c = u64(base, off + 16);
        if (b == 0 && e == 0 && c == 0) return true;
        return isPtr(b) && b <= e && e <= c && (e - b) < (1u << 24) && (c - b) < (1u << 24);
    }
    static bool isUnorderedContainer(const std::uint8_t* base, std::size_t off) {
        const auto buckets = u64(base, off);
        const auto bucketCount = u64(base, off + 8);
        const auto first = u64(base, off + 16);
        const auto size = u64(base, off + 24);
        float maxLoad;
        std::memcpy(&maxLoad, base + off + 32, sizeof(maxLoad));
        if (maxLoad != 1.0f) return false;
        if (size > 4'000'000ull || bucketCount > (1ull << 26)) return false;
        if (size == 0) return first == 0 && (buckets == 0 ? bucketCount == 0 : isPtr(buckets));
        return isPtr(buckets) && isPtr(first) && bucketCount > 0;
    }
    // `s` = offset of the storage inside `base` (window buffer).
    static bool isStorageAt(const std::uint8_t* base, std::size_t s) {
        if (base[s] > 1) return false;                       // bool const
        return isUnorderedContainer(base, s + 8)             // mMap
            && isVector(base, s + 48)                        // mVanillaRenderBlockActorComponents
            && isUnorderedContainer(base, s + 72)            // mPermanentRenderingLocations
            && isVector(base, s + 112);                      // mVanillaTickBlockActorComponents
    }

    void calibrate(LevelChunk* chunk) {
        if (++mAttempts > kMaxAttempts) { mState = State::Failed; return; }

        std::vector<std::uint8_t> window(kScanEnd - kScanBegin);
        const auto* base = reinterpret_cast<const std::uint8_t*>(chunk) + kScanBegin;
        // read in blocks so a partially mapped tail does not make the whole scan fail
        std::vector<bool> blockOk(window.size() / kBlock, false);
        for (std::size_t i = 0; i < blockOk.size(); ++i)
            blockOk[i] = mReader.read(base + i * kBlock, window.data() + i * kBlock, kBlock);

        std::vector<std::size_t> found;
        for (std::size_t rel = 0; rel + kStorageSize <= window.size(); rel += 8) {
            const auto first = rel / kBlock, last = (rel + kStorageSize - 1) / kBlock;
            bool ok = true;
            for (auto b = first; b <= last && ok; ++b) ok = blockOk[b];
            if (ok && isStorageAt(window.data(), rel)) found.push_back(kScanBegin + rel);
        }
        if (found.empty()) return;

        if (!mHaveCandidates) {
            mCandidates = found;
            mHaveCandidates = true;
            mSamples = 1;
        } else {
            std::vector<std::size_t> both;
            std::set_intersection(mCandidates.begin(), mCandidates.end(), found.begin(), found.end(),
                                  std::back_inserter(both));
            if (both.empty()) { mCandidates = found; mSamples = 1; }
            else { mCandidates = std::move(both); ++mSamples; }
        }

        if (mSamples >= kSamplesNeeded && mCandidates.size() == 1) {
            mOffset = mCandidates.front();
            mState = State::Ready;
        }
    }

    int readCount(LevelChunk* chunk, std::size_t offset) {
        std::uint64_t size = 0;
        const auto* address = reinterpret_cast<const std::uint8_t*>(chunk) + offset + kMapSizeField;
        if (!mReader.read(address, &size, sizeof(size)) || size > 4'000'000ull) return -1;
        return static_cast<int>(size);
    }

    static constexpr std::size_t kBlock = 256;

    SafeReader               mReader;
    State                    mState = State::Calibrating;
    std::size_t              mOffset = 0;
    int                      mManualOffset = -1;
    std::vector<std::size_t> mCandidates;
    bool                     mHaveCandidates = false;
    int                      mSamples = 0;
    int                      mAttempts = 0;
};

}  // namespace bedrocktools::sdk::blockentity

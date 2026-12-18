#pragma once

// Block Entity (BE) statistics for the Debug Menu: total count around the player,
// count in the current chunk, and the nearest BE (type + position).
//
// LevelChunk::mBlockEntities is a LevelChunkBlockActorStorage whose first real member is an
// unordered_map<ChunkBlockPos, shared_ptr<BlockActor>> (mMap):
//     BE count of a chunk     == mMap.size()
//     key of every BE         == ChunkBlockPos { u8 x, u8 z, i16 y(relative to min height) }
// so the world position of every BE can be derived from the map key alone.
//
// Performance notes
//  * The offset of mBlockEntities is calibrated once at runtime (<= 1 chunk per tick).
//  * Afterwards a sweep over the surrounding chunks is time-sliced (kChunksPerTick per tick),
//    ordered nearest-first, and reads memory directly (no syscalls).
//  * The nearest-BE search only walks chunks that can still contain something closer.
//  * Function pointers are cached by the caller (never resolve per chunk).

#include "safememory.hpp"

#include <bedrocktools/sdk/Types.hpp>
#include <bedrocktools/sdk/Offsets.hpp>
#include <bedrocktools/sdk/render/Block.hpp>
#include <bedrocktools/sdk/world/BlockSource.hpp>
#include <bedrocktools/sdk/world/Chunk.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

namespace bedrocktools::sdk::blockentity {

class Scanner {
public:
    using GetChunkFn = LevelChunk* (*)(void* blockSource, const ChunkPos&);
    using GetBlockFn = void* (*)(void* blockSource, const BlockPos&);

    enum class State { Calibrating, Ready, Failed };

    struct Nearest {
        bool        valid = false;
        BlockPos    pos{};
        std::string name;
    };

    void init(GetChunkFn getChunk, GetBlockFn getBlock) {
        mGetChunk = getChunk;
        mGetBlock = getBlock;
    }

    void setRadius(int radius) {
        radius = std::clamp(radius, 1, 32);
        if (radius == mRadius) return;
        mRadius = radius;
        mOrder.clear();
        mSweepActive = false;
    }

    // Level change: drop results, keep the calibrated offset.
    void reset() {
        mTotal = -1;
        mCenterCount = -1;
        mNearest = {};
        mSweepActive = false;
        mCursor = 0;
    }

    State state() const { return mState; }
    int   total() const { return mTotal; }              // -1 = unknown yet
    int   chunkCount() const { return mCenterCount; }   // -1 = unknown
    const Nearest& nearest() const { return mNearest; }

    // Call once per game tick.
    void update(void* blockSource, const Vec3& playerPos) {
        if (!mGetChunk || !blockSource) return;
        if (mOrder.empty()) buildOrder();

        const ChunkPos center{static_cast<int>(std::floor(playerPos.x / 16.f)),
                              static_cast<int>(std::floor(playerPos.z / 16.f))};

        if (mState == State::Failed) {
            if (++mFailTicks >= 400) { mFailTicks = 0; resetCalibration(); }
            return;
        }
        if (mState == State::Calibrating) {
            calibrateStep(blockSource, center);
            return;
        }

        // keep the "current chunk" number live (single direct read)
        if (auto* chunk = mGetChunk(blockSource, center)) mCenterCount = readCount(chunk);

        if (!mSweepActive) startSweep(center);
        int budget = kChunksPerTick;
        while (budget-- > 0 && mCursor < mOrder.size()) processChunk(blockSource, mOrder[mCursor++], playerPos);
        if (mCursor >= mOrder.size()) finishSweep(blockSource);
    }

private:
    struct Offset { int dx, dz; };

    static constexpr int         kChunksPerTick  = 32;
    static constexpr std::size_t kScanBegin      = 0x1000;
    static constexpr std::size_t kScanEnd        = 0x1A00;
    static constexpr std::size_t kBlock          = 256;
    static constexpr int         kSamplesNeeded  = 3;
    static constexpr int         kMaxCalibTicks  = 300;

    // libc++ layout of LevelChunkBlockActorStorage:
    //   +0   bool const mTrackPermanentlyRendered
    //   +8   unordered_map mMap       { +8 buckets, +16 bucketCount, +24 firstNode, +32 size, +40 maxLoad(float) }
    //   +48  vector  mVanillaRenderBlockActorComponents
    //   +72  unordered_set mPermanentRenderingLocations (maxLoad float at +104)
    //   +112 vector  mVanillaTickBlockActorComponents
    static constexpr std::size_t kStorageSize   = 136;
    static constexpr std::size_t kMapFirstNode  = 8 + 16;
    static constexpr std::size_t kMapSize       = 8 + 24;
    // libc++ hash node: next@0, hash@8, key(ChunkBlockPos)@16, shared_ptr@24
    static constexpr std::size_t kNodeKey       = 16;

    // ---- sweep ---------------------------------------------------------------------------

    void buildOrder() {
        mOrder.clear();
        for (int dz = -mRadius; dz <= mRadius; ++dz)
            for (int dx = -mRadius; dx <= mRadius; ++dx) mOrder.push_back({dx, dz});
        std::sort(mOrder.begin(), mOrder.end(), [](const Offset& a, const Offset& b) {
            return a.dx * a.dx + a.dz * a.dz < b.dx * b.dx + b.dz * b.dz;
        });
    }

    void startSweep(const ChunkPos& center) {
        mSweepActive = true;
        mSweepCenter = center;
        mSweepTotal = 0;
        mSweepAny = false;
        mBest = {};
        mBestD2 = std::numeric_limits<float>::max();
        mCursor = 0;
    }

    void processChunk(void* source, const Offset& off, const Vec3& player) {
        const ChunkPos cp{mSweepCenter.x + off.dx, mSweepCenter.z + off.dz};
        LevelChunk* chunk = mGetChunk(source, cp);
        if (!chunk) return;
        const int n = readCount(chunk);
        if (n < 0) return;
        mSweepAny = true;
        mSweepTotal += n;
        if (n == 0) return;

        // horizontal distance from the player to this chunk's box: a lower bound of the real
        // distance, so chunks that cannot beat the current best are skipped without a walk.
        const float minX = cp.x * 16.f, maxX = minX + 16.f, minZ = cp.z * 16.f, maxZ = minZ + 16.f;
        const float dx = player.x < minX ? minX - player.x : (player.x > maxX ? player.x - maxX : 0.f);
        const float dz = player.z < minZ ? minZ - player.z : (player.z > maxZ ? player.z - maxZ : 0.f);
        if (dx * dx + dz * dz >= mBestD2) return;
        walk(chunk, n, player);
    }

    void walk(LevelChunk* chunk, int count, const Vec3& player) {
        const auto* base = reinterpret_cast<const std::uint8_t*>(chunk);
        auto node = mem::u64(base + mOffset, kMapFirstNode);
        const BlockPos min = chunk->min();
        for (int i = 0; i < count && node; ++i) {
            if (!mem::isPtr(node)) break;
            const auto* p = reinterpret_cast<const std::uint8_t*>(node);
            const int x = min.x + p[kNodeKey];
            const int z = min.z + p[kNodeKey + 1];
            std::int16_t ky;
            std::memcpy(&ky, p + kNodeKey + 2, sizeof(ky));
            const int y = min.y + ky;
            const float ddx = x + 0.5f - player.x, ddy = y + 0.5f - player.y, ddz = z + 0.5f - player.z;
            const float d2 = ddx * ddx + ddy * ddy + ddz * ddz;
            if (d2 < mBestD2) {
                mBestD2 = d2;
                mBest = {true, {x, y, z}, {}};
                mBestMinY = min.y;
                mBestKeyY = ky;
            }
            node = mem::u64(p);
        }
    }

    void finishSweep(void* source) {
        mSweepActive = false;
        mCursor = 0;
        if (mSweepAny) mTotal = mSweepTotal;
        if (mBest.valid) {
            resolveName(source);
            mNearest = mBest;
        } else {
            mNearest = {};
        }
    }

    // Name of the block at the nearest BE. If the key's Y is not what we assumed the block there
    // is air, so a couple of alternatives are tried before giving up.
    void resolveName(void* source) {
        if (!mGetBlock) { mBest.name = "block entity"; return; }
        const int minHeight = static_cast<BlockSource*>(source)->minHeight();
        const int candidates[] = {mBest.pos.y, mBestKeyY, minHeight + mBestKeyY, mBestMinY + mBestKeyY};
        for (const int y : candidates) {
            const BlockPos pos{mBest.pos.x, y, mBest.pos.z};
            const auto* block = static_cast<const Block*>(mGetBlock(source, pos));
            if (!block) continue;
            const auto* full = block->fullName();
            if (!full || full->empty() || *full == "minecraft:air") continue;
            mBest.pos.y = y;
            mBest.name = *full;
            return;
        }
        mBest.name = "block entity";
    }

    int readCount(LevelChunk* chunk) const {
        std::uint64_t size;
        std::memcpy(&size, reinterpret_cast<const std::uint8_t*>(chunk) + mOffset + kMapSize, sizeof(size));
        return size > 1'000'000ull ? -1 : static_cast<int>(size);
    }

    // ---- calibration (once; one chunk per tick) --------------------------------------------

    void resetCalibration() {
        mState = State::Calibrating;
        mCands.clear();
        mHaveCands = false;
        mSamples = 0;
        mCalibTicks = 0;
        mCalibCursor = 0;
    }

    static bool isVector(const std::uint8_t* b, std::size_t off) {
        const auto s = mem::u64(b, off), e = mem::u64(b, off + 8), c = mem::u64(b, off + 16);
        if (!s && !e && !c) return true;
        return mem::isPtr(s) && s <= e && e <= c && (e - s) < (1u << 24) && (c - s) < (1u << 24);
    }
    static bool isUnordered(const std::uint8_t* b, std::size_t off) {
        const auto buckets = mem::u64(b, off), bucketCount = mem::u64(b, off + 8);
        const auto first = mem::u64(b, off + 16), size = mem::u64(b, off + 24);
        float maxLoad;
        std::memcpy(&maxLoad, b + off + 32, sizeof(maxLoad));
        if (maxLoad != 1.0f || size > 4'000'000ull || bucketCount > (1ull << 26)) return false;
        if (size == 0) return first == 0 && (buckets == 0 ? bucketCount == 0 : mem::isPtr(buckets));
        return mem::isPtr(buckets) && mem::isPtr(first) && bucketCount > 0;
    }
    static bool isStorageAt(const std::uint8_t* b, std::size_t s) {
        return b[s] <= 1 && isUnordered(b, s + 8) && isVector(b, s + 48) &&
               isUnordered(b, s + 72) && isVector(b, s + 112);
    }

    void calibrateStep(void* source, const ChunkPos& center) {
        if (++mCalibTicks > kMaxCalibTicks) { mState = State::Failed; return; }
        // first loaded chunk (nearest first) that we have not used yet
        LevelChunk* chunk = nullptr;
        for (int tries = 0; tries < 12 && !chunk; ++tries) {
            const auto& o = mOrder[mCalibCursor++ % mOrder.size()];
            chunk = mGetChunk(source, {center.x + o.dx, center.z + o.dz});
        }
        if (chunk) calibrate(chunk);
    }

    void calibrate(LevelChunk* chunk) {
        std::vector<std::uint8_t> window(kScanEnd - kScanBegin);
        std::vector<bool> blockOk(window.size() / kBlock, false);
        const auto* base = reinterpret_cast<const std::uint8_t*>(chunk) + kScanBegin;
        for (std::size_t i = 0; i < blockOk.size(); ++i)
            blockOk[i] = mem::reader().read(base + i * kBlock, window.data() + i * kBlock, kBlock);

        std::vector<std::size_t> found;
        for (std::size_t rel = 0; rel + kStorageSize <= window.size(); rel += 8) {
            bool ok = true;
            for (auto b = rel / kBlock; b <= (rel + kStorageSize - 1) / kBlock && ok; ++b) ok = blockOk[b];
            if (ok && isStorageAt(window.data(), rel)) found.push_back(kScanBegin + rel);
        }
        if (found.empty()) return;

        if (!mHaveCands) {
            mCands = found; mHaveCands = true; mSamples = 1;
        } else {
            std::vector<std::size_t> both;
            std::set_intersection(mCands.begin(), mCands.end(), found.begin(), found.end(), std::back_inserter(both));
            if (both.empty()) { mCands = found; mSamples = 1; }
            else { mCands = std::move(both); ++mSamples; }
        }
        const bool unique = mCands.size() == 1 && mSamples >= kSamplesNeeded;
        const bool settled = mSamples >= 2 * kSamplesNeeded;   // several candidates: lowest wins
        if (unique || settled) { mOffset = mCands.front(); mState = State::Ready; }
    }

    // ---- data ------------------------------------------------------------------------------

    GetChunkFn mGetChunk = nullptr;
    GetBlockFn mGetBlock = nullptr;

    State       mState = State::Calibrating;
    std::size_t mOffset = 0;
    std::vector<std::size_t> mCands;
    bool        mHaveCands = false;
    int         mSamples = 0, mCalibTicks = 0, mFailTicks = 0;
    std::size_t mCalibCursor = 0;

    int                 mRadius = 16;
    std::vector<Offset> mOrder;

    bool        mSweepActive = false;
    std::size_t mCursor = 0;
    ChunkPos    mSweepCenter{};
    int         mSweepTotal = 0;
    bool        mSweepAny = false;
    Nearest     mBest;
    float       mBestD2 = std::numeric_limits<float>::max();
    int         mBestMinY = 0, mBestKeyY = 0;

    int     mTotal = -1, mCenterCount = -1;
    Nearest mNearest;
};

}  // namespace bedrocktools::sdk::blockentity

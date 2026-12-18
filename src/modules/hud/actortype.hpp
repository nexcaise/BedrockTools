#pragma once

// Resolves the type identifier of an Actor ("minecraft:zombie") for the Debug Menu.
//
// Actor holds an ActorDefinitionPtr { group*, ActorDefinition* } and the ActorDefinition contains
// the identifier string. The Android offsets are not in the SDK, so both hops are calibrated once
// at runtime: for a few actors of *different* types we look for a pair (slot in Actor, offset in
// the object the slot points to) that always holds a "namespace:name" libc++ string which also
// differs between types. Constant strings (same for every actor) are rejected on purpose.
//
// After calibration a lookup is: 1 safe read of the slot + a cache hit per definition pointer.

#include "safememory.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bedrocktools::sdk::actortype {

class Resolver {
public:
    bool ready() const { return mReady; }
    bool failed() const { return mFailed; }

    // Feed an actor to the calibration. Cheap no-op once finished.
    void learn(void* actor) {
        if (mReady || mFailed || !actor) return;
        if (!mSeen.insert(reinterpret_cast<std::uintptr_t>(actor)).second) return;
        if (mSeen.size() > kMaxSamples) { mFailed = true; return; }
        sample(reinterpret_cast<const std::uint8_t*>(actor));
    }

    // "minecraft:zombie", or "" if unknown.
    std::string identifier(void* actor) {
        if (!mReady || !actor) return {};
        std::uint64_t def = 0;
        if (!mem::reader().readValue(reinterpret_cast<const std::uint8_t*>(actor) + mSlot, def) || !mem::isPtr(def))
            return {};
        if (const auto it = mCache.find(def); it != mCache.end()) return it->second;

        std::uint8_t raw[24];
        std::string value;
        if (mem::reader().read(reinterpret_cast<const std::uint8_t*>(def) + mOffset, raw, sizeof(raw)) &&
            mem::parseLibcxxString(raw, value) && mem::looksLikeIdentifier(value)) {
            // ok
        } else {
            value.clear();
        }
        if (mCache.size() > 1024) mCache.clear();
        mCache.emplace(def, value);
        return value;
    }

private:
    static constexpr std::size_t kSlotBegin  = 0x100;
    static constexpr std::size_t kSlotEnd    = 0x500;
    static constexpr std::size_t kObjScan    = 0x800;
    static constexpr std::size_t kBlock      = 256;
    static constexpr std::size_t kMaxSamples = 64;
    static constexpr int         kSamplesNeeded = 3;

    using Found = std::map<std::uint32_t, std::string>;   // (slot << 16 | offset) -> identifier

    void sample(const std::uint8_t* actor) {
        // Actor window
        std::vector<std::uint8_t> win(kSlotEnd - kSlotBegin);
        std::vector<bool> winOk(win.size() / kBlock, false);
        for (std::size_t i = 0; i < winOk.size(); ++i)
            winOk[i] = mem::reader().read(actor + kSlotBegin + i * kBlock, win.data() + i * kBlock, kBlock);

        Found found;
        std::vector<std::uint8_t> obj(kObjScan);
        std::unordered_set<std::uint64_t> visited;
        for (std::size_t s = 0; s + 8 <= win.size(); s += 8) {
            if (!winOk[s / kBlock]) continue;
            const auto target = mem::u64(win.data(), s);
            if (!mem::isPtr(target) || !visited.insert(target).second) continue;

            std::vector<bool> ok(kObjScan / kBlock, false);
            bool any = false;
            for (std::size_t b = 0; b < ok.size(); ++b) {
                ok[b] = mem::reader().read(reinterpret_cast<const void*>(target + b * kBlock),
                                           obj.data() + b * kBlock, kBlock);
                any = any || ok[b];
                if (!ok[b]) break;   // do not run past an unmapped page
            }
            if (!any) continue;
            for (std::size_t off = 0; off + 24 <= kObjScan; off += 8) {
                if (!ok[off / kBlock] || !ok[(off + 23) / kBlock]) continue;
                std::string value;
                if (mem::parseLibcxxString(obj.data() + off, value) && mem::looksLikeIdentifier(value))
                    found[static_cast<std::uint32_t>((kSlotBegin + s) << 16 | off)] = std::move(value);
            }
        }
        merge(found);
    }

    void merge(const Found& found) {
        if (found.empty()) return;
        if (!mHave) {
            for (const auto& [k, v] : found) mCands[k] = {v};
            mHave = true;
            mSamples = 1;
        } else {
            std::map<std::uint32_t, std::vector<std::string>> next;
            for (auto& [k, values] : mCands) {
                const auto it = found.find(k);
                if (it == found.end()) continue;
                auto copy = values;
                if (std::find(copy.begin(), copy.end(), it->second) == copy.end()) copy.push_back(it->second);
                next[k] = std::move(copy);
            }
            if (next.empty()) {
                mCands.clear();
                for (const auto& [k, v] : found) mCands[k] = {v};
                mSamples = 1;
            } else {
                mCands = std::move(next);
                ++mSamples;
            }
        }
        if (mSamples < kSamplesNeeded) return;

        // Must differ between actors of different types; prefer "minecraft:" values, lowest address.
        std::uint32_t best = 0;
        bool haveBest = false, bestVanilla = false;
        for (const auto& [k, values] : mCands) {
            if (values.size() < 2) continue;
            const bool vanilla = std::all_of(values.begin(), values.end(),
                [](const std::string& v) { return v.rfind("minecraft:", 0) == 0; });
            if (!haveBest || (vanilla && !bestVanilla)) { best = k; haveBest = true; bestVanilla = vanilla; }
        }
        if (haveBest) {
            mSlot = best >> 16;
            mOffset = best & 0xFFFF;
            mReady = true;
        }
    }

    bool mReady = false, mFailed = false, mHave = false;
    std::size_t mSlot = 0, mOffset = 0;
    int mSamples = 0;
    std::map<std::uint32_t, std::vector<std::string>> mCands;
    std::unordered_set<std::uintptr_t> mSeen;
    std::unordered_map<std::uint64_t, std::string> mCache;
};

}  // namespace bedrocktools::sdk::actortype

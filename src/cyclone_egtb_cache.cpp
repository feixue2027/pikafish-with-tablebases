/*
  cyclone_egtb_cache.cpp -- Sharded CLOCK L2 + zero-atomic L1 block cache.
*/

#include "cyclone_egtb_cache.h"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <unordered_map>

namespace Stockfish::CycloneEgtb {

namespace {

std::atomic<uint64_t> nextCacheId{1};
thread_local BlockL1Cache tlsL1;

size_t estimate_block_bytes(const Block& block) noexcept {
    // Account for payload capacity plus Block/hash-node metadata overhead so
    // actual RSS tracks the configured byte budget closely.
    return block.bytes.capacity()
         + block.words.capacity() * sizeof(uint16_t)
         + sizeof(Block) + 64;
}

}  // namespace

class alignas(64) BlockCache::Shard {
   public:
    static constexpr size_t MaxFreeBlocks = 16;

    std::mutex              mutex;
    std::condition_variable cv;
    uint32_t                waiters   = 0;
    size_t                  budget    = 0;
    size_t                  bytes     = 0;
    size_t                  clockHand = 0;

    struct Entry {
        std::shared_ptr<Block> block;
        size_t                 bytes      = 0;
        bool                   loading    = false;
        bool                   failed     = false;
        bool                   referenced = true;
        bool                   inRing     = false;
    };

    std::unordered_map<BlockKey, Entry, BlockKeyHash> map;
    std::vector<BlockKey>                             clockRing;
    std::vector<std::shared_ptr<Block>>               freeBlocks;

    void recycle(std::shared_ptr<Block>&& b) noexcept {
        // Only recycle when exclusively owned (not pinned in any thread L1).
        if (b && b.use_count() == 1 && freeBlocks.size() < MaxFreeBlocks)
            freeBlocks.push_back(std::move(b));
    }

    std::shared_ptr<Block> acquire_block() {
        if (!freeBlocks.empty()) {
            auto b = std::move(freeBlocks.back());
            freeBlocks.pop_back();
            return b;
        }
        return std::make_shared<Block>();
    }

    // Evict using CLOCK (second-chance) until bytes <= budget.
    // Must be called with `mutex` held. Keeps at least `keepMin` resident
    // entries so a newly published block larger than one shard's budget is
    // not immediately self-evicted.
    uint64_t evict_to_budget(size_t keepMin) {
        uint64_t evicted = 0;
        if (bytes <= budget || clockRing.size() <= keepMin)
            return 0;

        size_t sweeps = 0;
        const size_t maxSteps = clockRing.size() * 2 + 2;
        while (bytes > budget && clockRing.size() > keepMin && sweeps++ < maxSteps) {
            if (clockHand >= clockRing.size())
                clockHand = 0;

            const BlockKey candidate = clockRing[clockHand];
            auto           it        = map.find(candidate);
            if (it == map.end()) {
                // Stale slot in ring: remove by swap-and-pop.
                clockRing[clockHand] = clockRing.back();
                clockRing.pop_back();
                continue;
            }
            if (it->second.loading) {
                ++clockHand;
                continue;
            }
            if (it->second.referenced) {
                it->second.referenced = false;
                ++clockHand;
                continue;
            }

            // Evict victim and recycle its buffer if exclusively owned.
            bytes -= std::min(bytes, it->second.bytes);
            std::shared_ptr<Block> victim = std::move(it->second.block);
            map.erase(it);
            recycle(std::move(victim));
            clockRing[clockHand] = clockRing.back();
            clockRing.pop_back();
            ++evicted;
        }
        return evicted;
    }
};

BlockCache::BlockCache(size_t byteBudget, unsigned shards) :
    budget_(byteBudget),
    instanceId_(nextCacheId.fetch_add(1, std::memory_order_relaxed)) {
    if (shards == 0)
        shards = 1;
    shards_.reserve(shards);
    for (unsigned i = 0; i < shards; ++i) {
        auto s    = std::make_unique<Shard>();
        s->budget = byteBudget / shards;
        shards_.push_back(std::move(s));
    }
}

BlockCache::~BlockCache() = default;

void BlockCache::set_budget(size_t byteBudget) {
    budget_.store(byteBudget, std::memory_order_relaxed);
    const size_t per = byteBudget / shards_.size();
    uint64_t totalEvicted = 0;
    for (auto& s : shards_) {
        std::lock_guard<std::mutex> lock(s->mutex);
        s->budget = per;
        totalEvicted += s->evict_to_budget(0);
    }
    if (totalEvicted > 0)
        evictions_.fetch_add(totalEvicted, std::memory_order_relaxed);
}

void BlockCache::clear() {
    generation_.fetch_add(1, std::memory_order_acq_rel);
    for (auto& s : shards_) {
        std::lock_guard<std::mutex> lock(s->mutex);
        for (auto& item : s->map)
            item.second.loading = false;
        s->map.clear();
        s->clockRing.clear();
        s->freeBlocks.clear();
        s->clockHand = 0;
        s->bytes     = 0;
        if (s->waiters > 0)
            s->cv.notify_all();
    }
}

size_t BlockCache::bytes() const {
    size_t total = 0;
    for (auto& s : shards_) {
        std::lock_guard<std::mutex> lock(s->mutex);
        total += s->bytes;
    }
    return total;
}

BlockCache::Shard& BlockCache::shard_for(const BlockKey& key) const {
    return *shards_[BlockKeyHash{}(key) % shards_.size()];
}

std::shared_ptr<const Block> BlockCache::get_or_load_l2(
  const BlockKey&                   key,
  const std::function<bool(Block&)>& loader,
  bool*                             outDecompressed,
  size_t*                           outDecompBytes) {
    if (outDecompressed)
        *outDecompressed = false;
    if (outDecompBytes)
        *outDecompBytes = 0;

    Shard&                 shard = shard_for(key);
    std::shared_ptr<Block> block;

    // Fast path: check L2 shard.
    {
        std::unique_lock<std::mutex> lock(shard.mutex);
        auto it = shard.map.find(key);
        if (it != shard.map.end()) {
            if (it->second.block) {
                it->second.referenced = true;
                hits_.fetch_add(1, std::memory_order_relaxed);
                return it->second.block;
            }
            if (it->second.failed) {
                // Corrupt block already detected in this generation; do not
                // waste CPU decompressing it again.
                return nullptr;
            }
            if (it->second.loading) {
                // Single-flight: wait on the shard's shared condition_variable
                // (zero per-miss heap allocation).
                ++shard.waiters;
                shard.cv.wait(lock, [&] {
                    const auto cur = shard.map.find(key);
                    return cur == shard.map.end() || !cur->second.loading;
                });
                --shard.waiters;
                const auto cur = shard.map.find(key);
                if (cur == shard.map.end() || !cur->second.block)
                    return nullptr;
                cur->second.referenced = true;
                hits_.fetch_add(1, std::memory_order_relaxed);
                return cur->second.block;
            }
        }

        // Miss: acquire a recycled block buffer and insert loading placeholder.
        misses_.fetch_add(1, std::memory_order_relaxed);
        block = shard.acquire_block();
        Shard::Entry entry;
        entry.loading = true;
        shard.map.emplace(key, std::move(entry));
    }

    // Decompress outside the shard lock directly into the acquired buffer.
    const bool ok = loader(*block);

    std::unique_lock<std::mutex> lock(shard.mutex);
    auto it = shard.map.find(key);
    if (it == shard.map.end()) {
        // Cache was cleared while we were decompressing.
        if (shard.waiters > 0)
            shard.cv.notify_all();
        return ok ? std::shared_ptr<const Block>(std::move(block)) : nullptr;
    }

    if (!ok) {
        // Negative-cache the failure for the rest of this generation so
        // repeated hits to a corrupt block fail fast without re-decompressing.
        it->second.loading = false;
        it->second.failed  = true;
        shard.recycle(std::move(block));
        if (shard.waiters > 0)
            shard.cv.notify_all();
        return nullptr;
    }

    const size_t payloadBytes = block->bytes.size()
                              + block->words.size() * sizeof(uint16_t);
    const size_t entryBytes   = estimate_block_bytes(*block);

    if (outDecompressed)
        *outDecompressed = true;
    if (outDecompBytes)
        *outDecompBytes = payloadBytes;

    it->second.block      = block;
    it->second.bytes      = entryBytes;
    it->second.loading    = false;
    it->second.failed     = false;
    it->second.referenced = true;
    if (!it->second.inRing) {
        it->second.inRing = true;
        shard.clockRing.push_back(key);
    }
    shard.bytes += entryBytes;

    const uint64_t evicted = shard.evict_to_budget(1);
    if (evicted > 0)
        evictions_.fetch_add(evicted, std::memory_order_relaxed);

    if (shard.waiters > 0)
        shard.cv.notify_all();
    return block;
}

const Block* BlockCache::get_or_load_with_l1(
  BlockL1Cache&                     l1,
  const BlockKey&                   key,
  const std::function<bool(Block&)>& loader,
  bool*                             outL1Hit,
  bool*                             outDecompressed,
  size_t*                           outDecompBytes) {
    const uint64_t gen = generation_.load(std::memory_order_acquire);
    if (const Block* hit = l1.find(instanceId_, gen, key)) {
        if (outL1Hit)
            *outL1Hit = true;
        if (outDecompressed)
            *outDecompressed = false;
        if (outDecompBytes)
            *outDecompBytes = 0;
        return hit;
    }
    if (outL1Hit)
        *outL1Hit = false;

    auto block = get_or_load_l2(key, loader, outDecompressed, outDecompBytes);
    if (!block)
        return nullptr;
    l1.insert(instanceId_, gen, key, block);
    return block.get();
}

std::shared_ptr<const Block> BlockCache::get_or_load(
  const BlockKey&                   key,
  const std::function<bool(Block&)>& loader) {
    const uint64_t gen = generation_.load(std::memory_order_acquire);
    if (tlsL1.cacheId == instanceId_ && tlsL1.generation == gen) {
        const size_t slot = BlockKeyHash{}(key) & (BlockL1Cache::WAYS - 1);
        if (tlsL1.blocks[slot] && tlsL1.keys[slot] == key)
            return tlsL1.blocks[slot];
    }
    auto block = get_or_load_l2(key, loader, nullptr, nullptr);
    if (block)
        tlsL1.insert(instanceId_, gen, key, block);
    return block;
}

}  // namespace Stockfish::CycloneEgtb

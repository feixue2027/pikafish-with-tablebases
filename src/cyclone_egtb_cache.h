/*
  cyclone_egtb_cache.h -- Thread-safe decompressed-block cache.

  Two-level architecture:
    - L1 (BlockL1Cache): 8-way direct-mapped cache owned per SearchProbeSession
      (or thread_local for standalone probes). Returns `const Block*` without
      any lock, atomic counter update, or shared_ptr reference-count traffic.
    - L2 (BlockCache): 16 cache-line-aligned shards using CLOCK (second-chance)
      replacement, single-flight decompression outside the shard lock, and
      negative caching for corrupt blocks within the current cache generation.
*/

#ifndef CYCLONE_EGTB_CACHE_H_INCLUDED
#define CYCLONE_EGTB_CACHE_H_INCLUDED

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace Stockfish::CycloneEgtb {

struct BlockKey {
    uint64_t tableId = 0;
    uint8_t  stream  = 0;
    uint8_t  kind    = 0;  // Mode (0=DTC, 1=DTM, 2=WDL)
    uint32_t blockId = 0;

    bool operator==(const BlockKey& o) const noexcept {
        return tableId == o.tableId && stream == o.stream && kind == o.kind
            && blockId == o.blockId;
    }
    bool operator!=(const BlockKey& o) const noexcept { return !(*this == o); }
};

struct BlockKeyHash {
    size_t operator()(const BlockKey& k) const noexcept {
        uint64_t h = k.tableId * 0x9E3779B97F4A7C15ULL;
        h ^= (uint64_t(k.kind) << 40) | (uint64_t(k.stream) << 32) | k.blockId;
        h ^= h >> 30;
        h *= 0xBF58476D1CE4E5B9ULL;
        h ^= h >> 27;
        h *= 0x94D049BB133111EBULL;
        return size_t(h ^ (h >> 31));
    }
};

struct Block {
    std::vector<uint16_t> words;  // lzdtc/lzdtm: 16-bit entries (only the real length kept)
    std::vector<uint8_t>  bytes;  // lzw: 2-bit packed entries
};

// 8-way direct-mapped L1 block cache. Owned by a single thread/session, so
// lookups require zero locks, zero atomics, and zero shared_ptr copies.
struct BlockL1Cache {
    static constexpr size_t WAYS = 8;

    uint64_t                                       cacheId    = 0;
    uint64_t                                       generation = 0;
    std::array<BlockKey, WAYS>                     keys{};
    std::array<std::shared_ptr<const Block>, WAYS> blocks{};

    const Block* find(uint64_t cid, uint64_t gen, const BlockKey& key) noexcept {
        if (cacheId != cid || generation != gen) {
            cacheId    = cid;
            generation = gen;
            for (auto& b : blocks)
                b.reset();
            return nullptr;
        }
        const size_t slot = BlockKeyHash{}(key) & (WAYS - 1);
        if (blocks[slot] && keys[slot] == key)
            return blocks[slot].get();
        return nullptr;
    }

    void insert(uint64_t cid, uint64_t gen, const BlockKey& key,
                const std::shared_ptr<const Block>& block) noexcept {
        if (cacheId != cid || generation != gen) {
            cacheId    = cid;
            generation = gen;
            for (auto& b : blocks)
                b.reset();
        }
        const size_t slot = BlockKeyHash{}(key) & (WAYS - 1);
        keys[slot]        = key;
        blocks[slot]      = block;
    }

    void clear() noexcept {
        for (auto& b : blocks)
            b.reset();
    }
};

class BlockCache {
   public:
    explicit BlockCache(size_t byteBudget, unsigned shards = 16);
    ~BlockCache();

    BlockCache(const BlockCache&)            = delete;
    BlockCache& operator=(const BlockCache&) = delete;

    void set_budget(size_t byteBudget);
    void clear();

    uint64_t instance_id() const noexcept { return instanceId_; }
    uint64_t generation() const noexcept {
        return generation_.load(std::memory_order_acquire);
    }

    // Look up a block using the caller's thread/session L1 first, falling back
    // to the sharded L2 cache. Returns a raw pointer owned by `l1` on success,
    // or nullptr on error. Sets *outL1Hit / *outDecompressed when provided.
    const Block* get_or_load_with_l1(
      BlockL1Cache&                                        l1,
      const BlockKey&                                      key,
      const std::function<std::shared_ptr<const Block>()>& loader,
      bool*                                                outL1Hit        = nullptr,
      bool*                                                outDecompressed = nullptr,
      size_t*                                              outDecompBytes  = nullptr);

    // Convenience wrapper using a thread-local L1 cache.
    std::shared_ptr<const Block> get_or_load(
      const BlockKey&                                      key,
      const std::function<std::shared_ptr<const Block>()>& loader);

    // L2 statistics (atomic, approximate under concurrency).
    uint64_t hits() const { return hits_.load(std::memory_order_relaxed); }
    uint64_t misses() const { return misses_.load(std::memory_order_relaxed); }
    uint64_t evictions() const { return evictions_.load(std::memory_order_relaxed); }
    size_t   bytes() const;
    size_t   budget() const { return budget_.load(std::memory_order_relaxed); }

   private:
    class Shard;

    std::vector<std::unique_ptr<Shard>> shards_;
    std::atomic<size_t>                 budget_{0};
    const uint64_t                      instanceId_;
    std::atomic<uint64_t>               generation_{1};

    alignas(64) std::atomic<uint64_t> hits_{0};
    alignas(64) std::atomic<uint64_t> misses_{0};
    alignas(64) std::atomic<uint64_t> evictions_{0};

    Shard& shard_for(const BlockKey& key) const;
    std::shared_ptr<const Block> get_or_load_l2(
      const BlockKey&                                      key,
      const std::function<std::shared_ptr<const Block>()>& loader,
      bool*                                                outDecompressed,
      size_t*                                              outDecompBytes);
};

}  // namespace Stockfish::CycloneEgtb

#endif  // CYCLONE_EGTB_CACHE_H_INCLUDED

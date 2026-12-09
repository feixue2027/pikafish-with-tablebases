/*
  cyclone_egtb.cpp -- Native Cyclone lzdtc/lzdtm/lzw tablebase backend.

  Implements the Manager facade: scanning configured directories into an
  immutable CatalogSet of TableMeta, Position probing (packed material key ->
  Session Material L1 / open-addressing FlatMaterialIndex -> locate ->
  Session Block L1 / CLOCK L2 -> decode), conservative root move filtering,
  and bounded L2 forced-entry proofs.
*/

#include "cyclone_egtb.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "cyclone_egtb_cache.h"
#include "cyclone_egtb_file.h"
#include "cyclone_egtb_index.h"
#include "movegen.h"
#include "position.h"
#include "types.h"

namespace Stockfish::CycloneEgtb {
namespace {

// Monotonic counters across catalog reloads.
std::atomic<uint64_t> gNextTableId{1};
std::atomic<uint64_t> gNextCatalogEpoch{1};

uint64_t splitmix64(uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

std::string stem_of(const std::filesystem::path& p) {
    return p.stem().string();
}

}  // namespace

bool is_rule_eligible(const Position& pos) noexcept {
    return pos.rule60_count() == 0;
}

struct Manager::Impl {
    // One cataloged table (opened & mmap'd lazily on first probe unless
    // verifyChecksum is enabled, matching Stockfish Syzygy's zero-cost startup).
    struct TableMeta {
        uint64_t              id = 0;
        std::filesystem::path path;
        std::string           stem;
        Mode                  mode              = Mode::WDL;
        bool                  verifyChecksum    = false;
        MaterialSignature     fileMaterial;
        MaterialSignature     canonicalMaterial;
        bool                  symmetricMaterial = false;
        TableRankConfig       rankConfig;

        mutable std::once_flag                         openOnce;
        mutable std::atomic<const MappedTableFile*>    fastFile{nullptr};
        mutable std::atomic<bool>                      openFailed{false};
        mutable std::shared_ptr<const MappedTableFile> ownedFile;

        const MappedTableFile* ensure_open() const {
            if (const MappedTableFile* f = fastFile.load(std::memory_order_acquire))
                return f;
            if (openFailed.load(std::memory_order_acquire))
                return nullptr;

            std::call_once(openOnce, [this]() {
                auto loaded = MappedTableFile::open(path, mode, verifyChecksum);
                if (!loaded.ok || !loaded.file) {
                    openFailed.store(true, std::memory_order_release);
                    return;
                }
                const MappedTableFile& f     = *loaded.file;
                const bool             isWdl = f.mode() == Mode::WDL;
                for (unsigned s = 0; s < f.stream_count(); ++s) {
                    if (f.stream_absent(s))
                        continue;
                    const StreamInfo& si = f.stream(s);
                    const uint64_t    n  = si.blockCount;
                    if (n == 0) {
                        openFailed.store(true, std::memory_order_release);
                        return;
                    }
                    const uint64_t entriesPer = isWdl
                                                ? uint64_t(si.blockBytes) * 4u
                                                : uint64_t(si.blockBytes) / 2u;
                    const uint64_t lastEntries = isWdl
                                                 ? uint64_t(si.lastBlockBytes) * 4u
                                                 : uint64_t(si.lastBlockBytes) / 2u;
                    const uint64_t phys = entriesPer * (n - 1)
                                        + (si.lastBlockBytes ? lastEntries : entriesPer);
                    const bool ok = isWdl ? (phys >= rankConfig.logicalEntryCount)
                                          : (phys == rankConfig.logicalEntryCount);
                    if (!ok) {
                        std::fprintf(
                          stderr,
                          "[cegtb] size reject '%s': stream%u phys=%llu logical=%llu\n",
                          stem.c_str(), s, (unsigned long long) phys,
                          (unsigned long long) rankConfig.logicalEntryCount);
                        openFailed.store(true, std::memory_order_release);
                        return;
                    }
                }
                ownedFile = std::move(loaded.file);
                fastFile.store(ownedFile.get(), std::memory_order_release);
            });

            return fastFile.load(std::memory_order_acquire);
        }
    };

    struct TableBinding {
        const TableMeta* table        = nullptr;
        bool             materialFlip = false;
    };

    // Read-only open-addressing flat hash table for O(1) material key lookup
    // with zero pointer chasing.
    struct FlatMaterialIndex {
        struct Slot {
            uint64_t     key   = 0;
            TableBinding bind{};
        };

        std::vector<Slot> slots;
        uint32_t          mask = 0;

        void build(const std::unordered_map<uint64_t, TableBinding>& src) {
            if (src.empty()) {
                slots.clear();
                mask = 0;
                return;
            }
            uint32_t cap = 16;
            while (cap < src.size() * 4)
                cap <<= 1;
            slots.assign(cap, Slot{});
            mask = cap - 1;
            for (const auto& [k, b] : src) {
                uint32_t idx = uint32_t(splitmix64(k)) & mask;
                while (slots[idx].bind.table != nullptr)
                    idx = (idx + 1) & mask;
                slots[idx].key  = k;
                slots[idx].bind = b;
            }
        }

        const TableBinding* find(uint64_t key) const noexcept {
            if (slots.empty())
                return nullptr;
            uint32_t idx = uint32_t(splitmix64(key)) & mask;
            for (;;) {
                const Slot& s = slots[idx];
                if (s.bind.table == nullptr)
                    return nullptr;
                if (s.key == key)
                    return &s.bind;
                idx = (idx + 1) & mask;
            }
        }
    };

    // Immutable snapshot of one table slot (WDL or Distance).
    struct Catalog {
        Config config;
        std::unordered_map<MaterialSignature, std::shared_ptr<const TableMeta>> tables;
        FlatMaterialIndex                                                       flatIndex;
    };

    // Immutable dual-slot catalog snapshot published atomically (plan 20.1/20.3).
    struct CatalogSet {
        std::shared_ptr<const Catalog> wdl      = std::make_shared<Catalog>();
        std::shared_ptr<const Catalog> distance = std::make_shared<Catalog>();
        std::shared_ptr<const Catalog> generic  = std::make_shared<Catalog>();
        DistanceKind                   distanceKind = DistanceKind::None;
        uint64_t                       epoch        = 0;
    };

    // 2 MiB lock-free 8-way set-associative position WDL cache
    // (32768 cache-line-aligned buckets x 8 ways = 262,144 entries).
    // Physically isolated from the main TT and keyed by (pos.key() ^ epochSalt)
    // so catalog reloads automatically invalidate stale entries. Every lookup
    // touches exactly one 64-byte CPU cache line with zero locks.
    struct WdlPositionHash {
        static constexpr size_t WAYS        = 8;
        static constexpr size_t NUM_BUCKETS = 1u << 15;  // 32K x 64B = 2 MiB
        static constexpr size_t BUCKET_MASK = NUM_BUCKETS - 1;

        struct alignas(64) Bucket {
            std::array<std::atomic<uint64_t>, WAYS> ways;
            Bucket() {
                for (auto& w : ways)
                    w.store(0, std::memory_order_relaxed);
            }
        };

        std::unique_ptr<Bucket[]> buckets;

        WdlPositionHash() : buckets(new Bucket[NUM_BUCKETS]()) {}

        static uint64_t make_tag(uint64_t posKey, uint64_t epochSalt) noexcept {
            // High 62 bits hold the non-zero tag; low 2 bits hold WDL code
            // (0 = empty, 1 = Loss, 2 = Draw, 3 = Win).
            uint64_t tag = (posKey ^ epochSalt) & ~uint64_t(3);
            if (tag == 0)
                tag = 4;
            return tag;
        }

        static size_t bucket_index(uint64_t posKey) noexcept {
            return size_t((posKey ^ (posKey >> 32)) & BUCKET_MASK);
        }

        bool find(uint64_t posKey, uint64_t epochSalt, WDL& outWdl) const noexcept {
            const uint64_t tag = make_tag(posKey, epochSalt);
            const Bucket&  b   = buckets[bucket_index(posKey)];
            for (size_t i = 0; i < WAYS; ++i) {
                const uint64_t entry = b.ways[i].load(std::memory_order_relaxed);
                if ((entry & ~uint64_t(3)) == tag) {
                    const uint64_t code = entry & 3;
                    if (code == 0)
                        return false;
                    outWdl = code == 3 ? WDL::Win : code == 1 ? WDL::Loss : WDL::Draw;
                    return true;
                }
            }
            return false;
        }

        void insert(uint64_t posKey, uint64_t epochSalt, WDL wdl) noexcept {
            const uint64_t tag    = make_tag(posKey, epochSalt);
            const uint64_t code   = wdl == WDL::Win ? 3 : wdl == WDL::Loss ? 1 : 2;
            const uint64_t packed = tag | code;
            Bucket&        b      = buckets[bucket_index(posKey)];

            size_t emptyWay = WAYS;
            for (size_t i = 0; i < WAYS; ++i) {
                const uint64_t entry = b.ways[i].load(std::memory_order_relaxed);
                if ((entry & ~uint64_t(3)) == tag) {
                    b.ways[i].store(packed, std::memory_order_relaxed);
                    return;
                }
                if (emptyWay == WAYS && entry == 0)
                    emptyWay = i;
            }
            const size_t victim = emptyWay < WAYS ? emptyWay : size_t((posKey >> 16) & (WAYS - 1));
            b.ways[victim].store(packed, std::memory_order_relaxed);
        }
    };

    std::shared_ptr<const CatalogSet> activeSet = std::make_shared<CatalogSet>();
    mutable BlockCache                cache{128ull * 1024 * 1024};
    mutable WdlPositionHash           wdlPosHash;
    std::atomic<bool>                 wdlLoaded{false};
    std::atomic<bool>                 distanceLoaded{false};
    std::atomic<uint64_t>             currentEpoch{0};

    Impl()  = default;
    ~Impl() = default;

    friend class Manager;
    friend class Manager::SearchProbeSession;

    std::shared_ptr<const CatalogSet> catalog_set() const {
        return std::atomic_load_explicit(&activeSet, std::memory_order_acquire);
    }

    std::shared_ptr<const Catalog> wdl_snapshot() const {
        return catalog_set()->wdl;
    }

    std::shared_ptr<const Catalog> distance_snapshot() const {
        return catalog_set()->distance;
    }

    std::shared_ptr<const Catalog> current_catalog() const {
        return catalog_set()->generic;
    }

    ReloadReport configure(const Config& config) {
        ReloadReport report;

        // Apply configured cache byte budget (fixes previous bug where budget
        // stayed hardcoded at 128 MiB regardless of UCI option).
        if (config.cacheBytes > 0)
            cache.set_budget(config.cacheBytes);

        // Resolve legacy single-slot configuration into the two independent slots.
        std::vector<std::filesystem::path> wdlPaths      = config.wdlPaths;
        std::vector<std::filesystem::path> distancePaths = config.distancePaths;
        DistanceKind                       distanceKind  = config.distanceKind;
        if (!config.paths.empty()) {
            if (config.mode == Mode::WDL && wdlPaths.empty())
                wdlPaths = config.paths;
            else if (config.mode != Mode::WDL && distancePaths.empty()) {
                distancePaths = config.paths;
                if (distanceKind == DistanceKind::None)
                    distanceKind = config.mode == Mode::DTC ? DistanceKind::DTC
                                                            : DistanceKind::DTM;
            }
        }

        struct BuildResult {
            std::shared_ptr<Catalog> catalog;
            bool                     accepted = true;
            size_t                   loaded   = 0;
            size_t                   rejected = 0;
        };

        const auto build_catalog = [&](const std::vector<std::filesystem::path>& paths,
                                       Mode                                      mode) {
            BuildResult result;
            result.catalog               = std::make_shared<Catalog>();
            result.catalog->config       = config;
            result.catalog->config.paths = paths;
            result.catalog->config.mode  = mode;
            if (paths.empty())
                return result;

            std::unordered_map<uint64_t, TableBinding> rawBindings;

            for (const auto& dir : paths) {
                std::error_code ec;
                if (!std::filesystem::is_directory(dir, ec)) {
                    ++result.rejected;
                    continue;
                }
                const std::string ext = mode == Mode::DTC ? ".lzdtc"
                                      : mode == Mode::DTM ? ".lzdtm"
                                                          : ".lzw";
                for (auto it = std::filesystem::recursive_directory_iterator(
                       dir, std::filesystem::directory_options::skip_permission_denied, ec);
                     it != std::filesystem::recursive_directory_iterator();
                     it.increment(ec)) {
                    if (ec) {
                        ec.clear();
                        continue;
                    }
                    if (!it->is_regular_file(ec) || it->path().extension() != ext)
                        continue;

                    const std::string stem = stem_of(it->path());
                    auto parsed = parse_material_name(stem);
                    if (!parsed) {
                        ++result.rejected;
                        continue;
                    }

                    const MaterialSignature fileSig  = parsed->signature;
                    const MaterialSignature canonSig = canonical_material(fileSig);
                    // Reject duplicate material (including swapped-side duplicates).
                    if (result.catalog->tables.count(canonSig)) {
                        ++result.rejected;
                        continue;
                    }

                    // Reject obviously truncated files without opening/mmapping.
                    const auto fsize = std::filesystem::file_size(it->path(), ec);
                    if (ec || fsize < 16) {
                        ec.clear();
                        ++result.rejected;
                        continue;
                    }

                    // Build rank config in the FILE's own material orientation
                    // (docs 18.2 fix #4).
                    auto rank = build_rank_config(fileSig);
                    if (!rank) {
                        ++result.rejected;
                        continue;
                    }

                    auto meta               = std::make_shared<TableMeta>();
                    meta->id                = gNextTableId.fetch_add(1, std::memory_order_relaxed);
                    meta->path              = it->path();
                    meta->stem              = stem;
                    meta->mode              = mode;
                    meta->verifyChecksum    = config.verifyChecksum;
                    meta->fileMaterial      = fileSig;
                    meta->canonicalMaterial = canonSig;
                    meta->symmetricMaterial = parsed->symmetric;
                    meta->rankConfig        = *rank;

                    // When checksum verification is explicitly requested, open
                    // and validate eagerly so corrupt files are rejected at load.
                    // Otherwise keep lazy (zero mmap / zero disk read at startup).
                    if (config.verifyChecksum && !meta->ensure_open()) {
                        ++result.rejected;
                        continue;
                    }

                    rawBindings[pack_material_key(fileSig)] = TableBinding{meta.get(), false};
                    if (!meta->symmetricMaterial) {
                        const MaterialSignature swapped{fileSig.black, fileSig.red};
                        rawBindings[pack_material_key(swapped)] = TableBinding{meta.get(), true};
                    }

                    result.catalog->tables.emplace(canonSig, std::move(meta));
                    ++result.loaded;
                }
            }

            result.catalog->flatIndex.build(rawBindings);
            result.accepted = !(result.loaded == 0 && result.rejected > 0);
            return result;
        };

        BuildResult wdl = build_catalog(wdlPaths, Mode::WDL);
        BuildResult distance;
        if (distanceKind != DistanceKind::None)
            distance = build_catalog(
              distancePaths,
              distanceKind == DistanceKind::DTC ? Mode::DTC : Mode::DTM);
        else {
            distance.catalog  = std::make_shared<Catalog>();
            distance.accepted = true;
        }

        const auto oldSet      = catalog_set();
        const auto oldWdl      = oldSet->wdl;
        const auto oldDistance = oldSet->distance;

        auto nextSet          = std::make_shared<CatalogSet>();
        nextSet->epoch        = gNextCatalogEpoch.fetch_add(1, std::memory_order_relaxed);
        nextSet->wdl          = wdl.accepted ? std::move(wdl.catalog) : oldWdl;
        nextSet->distance     = distance.accepted ? std::move(distance.catalog) : oldDistance;
        nextSet->distanceKind = distance.accepted ? distanceKind : oldSet->distanceKind;

        if (!wdl.accepted && oldWdl && !oldWdl->tables.empty())
            report.message += "WDL reload rejected; old catalog kept. ";
        if (!distance.accepted && oldDistance && !oldDistance->tables.empty())
            report.message += "distance reload rejected; old catalog kept. ";

        nextSet->generic = (nextSet->wdl && !nextSet->wdl->tables.empty())
                           ? nextSet->wdl
                           : nextSet->distance;
        if (!nextSet->generic)
            nextSet->generic = std::make_shared<Catalog>();

        report.filesRejected        = wdl.rejected + distance.rejected;
        report.wdlTablesLoaded      = nextSet->wdl ? nextSet->wdl->tables.size() : 0;
        report.distanceTablesLoaded = nextSet->distance ? nextSet->distance->tables.size() : 0;
        report.tablesLoaded         = report.wdlTablesLoaded + report.distanceTablesLoaded;
        report.catalogEpoch         = nextSet->epoch;

        std::atomic_store_explicit(&activeSet,
                                   std::shared_ptr<const CatalogSet>(nextSet),
                                   std::memory_order_release);
        wdlLoaded.store(nextSet->wdl && !nextSet->wdl->tables.empty(),
                        std::memory_order_release);
        distanceLoaded.store(nextSet->distance && !nextSet->distance->tables.empty(),
                             std::memory_order_release);
        currentEpoch.store(nextSet->epoch, std::memory_order_release);

        report.message += std::to_string(report.wdlTablesLoaded) + " WDL table(s), "
                        + std::to_string(report.distanceTablesLoaded)
                        + " distance table(s) loaded";
        return report;
    }

    // Core probe once the TableBinding has already been resolved.
    std::optional<ProbeResult> probe_resolved_binding(
      const Position&     pos,
      const TableBinding& binding,
      BlockL1Cache*       l1              = nullptr,
      bool*               outL1Hit        = nullptr,
      bool*               outDecompressed = nullptr,
      size_t*             outDecompBytes  = nullptr) const {
        const TableMeta&       table = *binding.table;
        const MappedTableFile* file  = table.ensure_open();
        if (!file)
            return std::nullopt;

        const bool materialFlip = binding.materialFlip;
        const bool isWdl        = file->mode() == Mode::WDL;

        auto addr = locate(pos, table.rankConfig, materialFlip, table.symmetricMaterial);
        if (!addr)
            return std::nullopt;

        // Missing stream: lzdtc/lzdtm all-zero implicit data -> draw;
        // lzw constant stream -> constant code (0 draw, 1 loss, 2 win).
        if (file->stream_absent(addr->stream)) {
            if (outL1Hit)
                *outL1Hit = false;
            if (outDecompressed)
                *outDecompressed = false;
            if (outDecompBytes)
                *outDecompBytes = 0;
            if (isWdl) {
                const uint8_t code = file->stream(addr->stream).wdlConstant;
                if (code == 2)
                    return ProbeResult{WDL::Win, 0, 0};
                if (code == 1)
                    return ProbeResult{WDL::Loss, 0, 0};
                if (code == 0)
                    return ProbeResult{WDL::Draw, 0, 0};
                return std::nullopt;  // corrupt constant code
            }
            return ProbeResult{WDL::Draw, 0, 0};
        }

        const StreamInfo& si              = file->stream(addr->stream);
        const uint32_t    entriesPerBlock = isWdl ? si.blockBytes * 4 : si.blockBytes / 2;
        const uint64_t    blockId         = addr->index / entriesPerBlock;
        const uint32_t    inBlock         = uint32_t(addr->index - blockId * entriesPerBlock);
        if (blockId >= si.blockCount)
            return std::nullopt;

        BlockKey key;
        key.tableId = table.id;
        key.stream  = addr->stream;
        key.kind    = uint8_t(file->mode());
        key.blockId = uint32_t(blockId);

        const auto loader = [&](Block& b) -> bool {
            const uint32_t unpackedBytes = si.unpacked_bytes(uint32_t(blockId));
            if (isWdl) {
                if (b.words.capacity() > 0) {
                    b.words.clear();
                    b.words.shrink_to_fit();
                }
                b.bytes.resize(unpackedBytes);
                return file->decode_block(
                         addr->stream, uint32_t(blockId), b.bytes.data(), b.bytes.size())
                    == DecodeStatus::OK;
            } else {
                if (b.bytes.capacity() > 0) {
                    b.bytes.clear();
                    b.bytes.shrink_to_fit();
                }
                b.words.resize(unpackedBytes / 2);
                return file->decode_block(
                         addr->stream, uint32_t(blockId),
                         reinterpret_cast<uint8_t*>(b.words.data()),
                         b.words.size() * sizeof(uint16_t))
                    == DecodeStatus::OK;
            }
        };

        const Block*                 rawBlock = nullptr;
        std::shared_ptr<const Block> pinnedBlock;
        if (l1) {
            rawBlock = cache.get_or_load_with_l1(
              *l1, key, loader, outL1Hit, outDecompressed, outDecompBytes);
        } else {
            pinnedBlock = cache.get_or_load(key, loader);
            rawBlock    = pinnedBlock.get();
        }
        if (!rawBlock)
            return std::nullopt;

        ProbeResult out;
        if (isWdl) {
            const EntryValue ev = file->decode_wdl_value(
              addr->stream, rawBlock->bytes.data(), rawBlock->bytes.size(), inBlock);
            if (ev.state < 0)
                return std::nullopt;  // corrupt / reserved 2-bit code
            out.wdl      = ev.state == 2 ? WDL::Win : ev.state == 0 ? WDL::Loss : WDL::Draw;
            out.ruleLoop = 0;
            out.distance = 0;
            return out;
        }

        if (inBlock >= rawBlock->words.size())
            return std::nullopt;
        const uint16_t   word = rawBlock->words[inBlock];
        const EntryValue ev   = file->decode_word(addr->stream, word);
        out.wdl               = ev.state == 2 ? WDL::Win : ev.state == 0 ? WDL::Loss : WDL::Draw;
        out.ruleLoop          = ev.loop;
        out.distance          = ev.distanceCode;
        return out;
    }

    std::optional<ProbeResult> probe_with_catalog(
      const Position& pos, const std::shared_ptr<const Catalog>& catalog) const {
        if (!catalog)
            return std::nullopt;
        const TableBinding* binding = catalog->flatIndex.find(pos.cyclone_material_key());
        if (!binding)
            return std::nullopt;
        return probe_resolved_binding(pos, *binding);
    }

    std::optional<ProbeResult> probe(const Position& pos) const {
        const auto set = catalog_set();
        if (set->wdl && !set->wdl->tables.empty())
            return probe_with_catalog(pos, set->wdl);
        return probe_with_catalog(pos, set->distance);
    }

    std::optional<ProbeResult> probe_wdl(const Position& pos) const {
        const auto catalog = wdl_snapshot();
        if (!catalog || catalog->tables.empty())
            return std::nullopt;
        return probe_with_catalog(pos, catalog);
    }

    std::optional<ProbeResult> probe_distance(const Position& pos,
                                              DistanceKind    kind) const {
        const auto catalog = distance_snapshot();
        if (!catalog || catalog->tables.empty())
            return std::nullopt;
        const Mode expected = kind == DistanceKind::DTC ? Mode::DTC : Mode::DTM;
        if (kind == DistanceKind::None || catalog->config.mode != expected)
            return std::nullopt;
        return probe_with_catalog(pos, catalog);
    }

    // Evaluate a child position right after `pos.do_move(move)` at root:
    //   1. Engine rule judgment (repetition, perpetual check/chase, 60-move,
    //      insufficient material) ALWAYS takes precedence over static tablebase
    //      values (plan 4.3).
    //   2. No legal moves (checkmate/stalemate) is always Loss in Xiangqi.
    //   3. Otherwise probe the tablebase if rule60 allows a reliable static
    //      lookup.
    std::optional<ProbeResult> probe_child_after_root_move(
      Position&                             pos,
      const std::shared_ptr<const Catalog>& catalog,
      Mode                                  probeMode) const {
        Value ruleResult = VALUE_NONE;
        if (pos.rule_judge(ruleResult, 1)) {
            ProbeResult term;
            term.wdl      = ruleResult >  VALUE_MATE_IN_MAX_PLY ? WDL::Win
                          : ruleResult < -VALUE_MATE_IN_MAX_PLY ? WDL::Loss
                                                                : WDL::Draw;
            term.ruleLoop = 0;
            term.distance = 1;
            return term;
        }

        if (MoveList<ALL>(pos).size() == 0)
            return ProbeResult{WDL::Loss, 0, 1};

        // Note: pos.rule_judge() above already adjudicated rule60 >= 120.
        // Do NOT reject DTM distance > 120 here: DTM is Distance To Mate across
        // future captures/checks that reset the 60-move counter (e.g.
        // KABCPKAABB.lzdtm has DTM = 167).
        (void) probeMode;
        return probe_with_catalog(pos, catalog);
    }

    std::optional<RootProbeResult> probe_root_with_catalog(
      Position&                             pos,
      const std::vector<std::string>&       searchMoves,
      const std::shared_ptr<const Catalog>& catalog,
      Mode                                  probeMode) const {
        std::unordered_set<std::string> allowed(searchMoves.begin(), searchMoves.end());
        std::optional<ProbeValue>       best;
        std::vector<std::string>        bestMoves;
        std::optional<ProbeResult>      rootDirect;
        bool                            rootDirectProbed = false;
        bool                            anyMiss          = false;

        for (const Move move : MoveList<ALL>(pos)) {
            const std::string coordinate = coordinate_move(move);
            if (!allowed.empty() && !allowed.count(coordinate))
                continue;

            pos.do_move(move);
            std::optional<ProbeResult> child =
              probe_child_after_root_move(pos, catalog, probeMode);
            const bool repeatsForbiddenCycle = child && pos.repeats_forbidden_cycle();
            pos.undo_move(move);

            if (!child) {
                if (probeMode != Mode::DTM)
                    return std::nullopt;
                if (!rootDirectProbed) {
                    rootDirectProbed = true;
                    rootDirect       = probe_with_catalog(pos, catalog);
                }
                if (!rootDirect || rootDirect->wdl == WDL::Draw || rootDirect->distance == 0)
                    return std::nullopt;
                anyMiss = true;
                continue;
            }

            const ProbeValue rootValue{static_cast<WDL>(-int(child->wdl)), child->ruleLoop,
                                       child->distance, repeatsForbiddenCycle};

            if (!best || better(rootValue, *best, probeMode)) {
                best      = rootValue;
                bestMoves = {coordinate};
            } else if (rootValue.wdl == best->wdl
                       && rootValue.repeatsForbiddenCycle == best->repeatsForbiddenCycle
                       && (rootValue.wdl == WDL::Draw
                           || (rootValue.distance == best->distance
                               && (probeMode == Mode::DTM
                                   || rootValue.ruleLoop == best->ruleLoop)))) {
                bestMoves.push_back(coordinate);
            }
        }

        // Let search compare the allowed moves if no safe move in the best WDL class is known.
        if (!best || best->repeatsForbiddenCycle)
            return std::nullopt;

        if (anyMiss && (!rootDirect || !dtm_bellman_certified(*rootDirect, *best)))
            return std::nullopt;

        RootProbeResult out;
        out.bestMoves      = std::move(bestMoves);
        out.value.wdl      = best->wdl;
        out.value.ruleLoop = best->ruleLoop;
        out.value.distance = best->distance;
        return out;
    }

    std::optional<RootProbeResult> probe_root(
      Position& pos, const std::vector<std::string>& searchMoves) const {
        const auto catalog = current_catalog();
        if (!catalog || catalog->tables.empty())
            return std::nullopt;
        return probe_root_with_catalog(pos, searchMoves, catalog, catalog->config.mode);
    }

    std::optional<RootProbeResult> probe_root_distance(
      Position&                       pos,
      const std::vector<std::string>& searchMoves,
      DistanceKind                    kind) const {
        const auto catalog = distance_snapshot();
        if (!catalog || catalog->tables.empty() || kind == DistanceKind::None)
            return std::nullopt;
        const Mode expected = kind == DistanceKind::DTC ? Mode::DTC : Mode::DTM;
        if (catalog->config.mode != expected)
            return std::nullopt;
        return probe_root_with_catalog(pos, searchMoves, catalog, expected);
    }

    // Partial per-move probe for WDL guidance using a single pinned WDL catalog
    // snapshot. Also computes `out.coverage` directly so CompleteOnly callers do
    // not need to invoke the L2 solver.
    RootPartialResult probe_root_partial_with_catalog(
      Position&                             pos,
      const std::vector<std::string>&       searchMoves,
      const std::shared_ptr<const Catalog>& catalog) const {
        RootPartialResult out;
        if (!catalog || catalog->tables.empty())
            return out;

        if (pos.rule60_count() <= 80) {
            const auto rootProbe = probe_with_catalog(pos, catalog);
            out.rootResolved     = rootProbe.has_value();
            out.root             = rootProbe.value_or(ProbeResult{WDL::Draw, 0, 0});
        }

        std::unordered_set<std::string> allowed(searchMoves.begin(), searchMoves.end());
        const auto                      legalMoves = MoveList<ALL>(pos);
        out.moves.reserve(legalMoves.size());

        bool allHit = true;
        for (const Move move : legalMoves) {
            const std::string coordinate = coordinate_move(move);
            if (!allowed.empty() && !allowed.count(coordinate))
                continue;

            WdlMoveInfo info;
            info.moveBin = move;
            info.move    = coordinate;
            info.capture = pos.capture(move);

            pos.do_move(move);
            std::optional<ProbeResult> child =
              probe_child_after_root_move(pos, catalog, Mode::WDL);
            pos.undo_move(move);

            if (!child) {
                info.outcome     = ProbeState::Miss;
                info.entersTable = false;
                allHit           = false;
            } else {
                info.outcome     = static_cast<ProbeState>(-int(child->wdl));
                info.entersTable = true;
            }
            out.moves.push_back(std::move(info));
        }

        if (!out.moves.empty())
            out.coverage = allHit ? Coverage::Complete : Coverage::Partial;
        return out;
    }

    RootPartialResult probe_root_partial(
      Position& pos, const std::vector<std::string>& searchMoves) const {
        return probe_root_partial_with_catalog(pos, searchMoves, wdl_snapshot());
    }

    std::vector<std::string> probe_pv_wdl(Position&                  pos,
                                          int                        maxDepth,
                                          const std::string&         firstMove,
                                          std::optional<ProbeResult> firstChild) const {
        std::vector<std::string> line;
        if (maxDepth <= 0)
            return line;

        const auto set = catalog_set();
        const bool useDistance = set->distance && !set->distance->tables.empty()
                              && set->distanceKind != DistanceKind::None;
        const auto catalog = useDistance ? set->distance : set->wdl;
        if (!catalog || catalog->tables.empty())
            return line;
        const Mode probeMode = catalog->config.mode;

        std::vector<Move> playedMoves;
        playedMoves.reserve(static_cast<size_t>(maxDepth));

        std::optional<ProbeResult> curDirect;
        bool                       curDirectProbed = false;
        int                        startPly        = 0;

        // Ply 0 fast path: when the root move is already chosen by the caller,
        // apply it directly without re-probing the child tablebase entry.
        if (!firstMove.empty()) {
            Move found = Move::none();
            for (const Move move : MoveList<ALL>(pos)) {
                if (coordinate_move(move) == firstMove) {
                    found = move;
                    break;
                }
            }
            if (found == Move::none())
                return line;

            line.push_back(firstMove);
            pos.do_move(found);
            playedMoves.push_back(found);
            startPly = 1;

            if (firstChild) {
                curDirect       = *firstChild;
                curDirectProbed = true;
            }

            Value dummy = VALUE_NONE;
            if (maxDepth <= 1 || pos.rule_judge(dummy, 1) || MoveList<ALL>(pos).size() == 0) {
                pos.undo_move(found);
                return line;
            }
        }

        for (int ply = startPly; ply < maxDepth; ++ply) {
            std::optional<ProbeValue>  best;
            std::optional<ProbeResult> bestChild;
            Move                       bestMove = Move::none();
            bool                       anyMiss  = false;

            if (probeMode == Mode::DTM && !curDirectProbed) {
                curDirectProbed = true;
                curDirect       = probe_with_catalog(pos, catalog);
            }

            // In DTM mode, knowing the current position's retrograde distance D
            // lets us stop scanning legal moves the instant we find a safe move
            // achieving the Bellman optimum (D - 1 or mate-in-1), skipping most
            // block decompressions per ply.
            const bool canDtmEarlyExit =
              probeMode == Mode::DTM && curDirect && curDirect->wdl != WDL::Draw
              && curDirect->distance > 0
              && (curDirect->wdl == WDL::Win || pos.rule60_count() < 118);

            for (const Move move : MoveList<ALL>(pos)) {
                pos.do_move(move);
                auto child = probe_child_after_root_move(pos, catalog, probeMode);
                const bool repeatsForbiddenCycle = child && pos.repeats_forbidden_cycle();
                pos.undo_move(move);
                if (!child) {
                    if (probeMode != Mode::DTM || !curDirect || curDirect->wdl == WDL::Draw
                        || curDirect->distance == 0) {
                        bestMove = Move::none();
                        break;
                    }
                    anyMiss = true;
                    continue;
                }

                const ProbeValue rv{static_cast<WDL>(-int(child->wdl)), child->ruleLoop,
                                    child->distance, repeatsForbiddenCycle};
                if (!best || better(rv, *best, probeMode)) {
                    best      = rv;
                    bestChild = *child;
                    bestMove  = move;

                    if (canDtmEarlyExit && !repeatsForbiddenCycle
                        && dtm_bellman_certified(*curDirect, rv))
                        break;
                }
            }

            if (bestMove == Move::none() || best->repeatsForbiddenCycle
                || (anyMiss && (!curDirect || !best || !dtm_bellman_certified(*curDirect, *best))))
                break;

            line.push_back(coordinate_move(bestMove));
            pos.do_move(bestMove);
            playedMoves.push_back(bestMove);

            // Propagate the chosen child's DTM directly to the next ply so we
            // don't re-probe `curDirect` on the next iteration.
            if (probeMode == Mode::DTM && bestChild) {
                curDirect       = *bestChild;
                curDirectProbed = true;
            } else {
                curDirect.reset();
                curDirectProbed = false;
            }

            Value dummy = VALUE_NONE;
            if (pos.rule_judge(dummy, ply + 1) || MoveList<ALL>(pos).size() == 0)
                break;
        }

        for (auto it = playedMoves.rbegin(); it != playedMoves.rend(); ++it)
            pos.undo_move(*it);

        return line;
    }

    bool is_wdl_loaded() const noexcept {
        return wdlLoaded.load(std::memory_order_acquire);
    }

    bool is_distance_loaded() const noexcept {
        return distanceLoaded.load(std::memory_order_acquire);
    }

    uint64_t catalog_epoch() const noexcept {
        return currentEpoch.load(std::memory_order_acquire);
    }

    static std::string coordinate_move(Move move) {
        const Square from = move.from_sq();
        const Square to   = move.to_sq();
        return {char('a' + file_of(from)), char('0' + rank_of(from)),
                char('a' + file_of(to)),   char('0' + rank_of(to))};
    }

   private:
    struct ProbeValue {
        WDL      wdl                   = WDL::Draw;
        uint16_t ruleLoop              = 0;
        uint16_t distance              = 0;
        bool     repeatsForbiddenCycle = false;
    };

    // Verify whether a partial DTM child set (where some capture moves missed
    // unloaded sub-tables) still contains a mathematically proven globally
    // optimal move against the root's own retrograde DTM value:
    //   - Root Win  (D): optimal child has Loss with distance <= D - 1 (or mate-in-1).
    //   - Root Loss (D): optimal child has Win  with distance >= D - 1 (or better WDL).
    // No missing sub-table capture can beat the root's retrograde optimum D.
    static bool dtm_bellman_certified(const ProbeResult& rootDirect,
                                      const ProbeValue&  best) noexcept {
        if (rootDirect.wdl == WDL::Win)
            return best.wdl == WDL::Win
                && (best.distance == 1
                    || uint32_t(best.distance) + 1u <= uint32_t(rootDirect.distance));
        if (rootDirect.wdl == WDL::Loss)
            return int(best.wdl) > int(WDL::Loss)
                || (best.wdl == WDL::Loss
                    && uint32_t(best.distance) + 1u >= uint32_t(rootDirect.distance));
        return false;
    }

    static bool better(const ProbeValue& lhs, const ProbeValue& rhs, Mode mode) noexcept {
        if (lhs.wdl != rhs.wdl)
            return int(lhs.wdl) > int(rhs.wdl);
        // A forbidden check or chase cycle can lose sooner than its static distance.
        if (lhs.repeatsForbiddenCycle != rhs.repeatsForbiddenCycle)
            return !lhs.repeatsForbiddenCycle;
        if (lhs.wdl == WDL::Draw)
            return false;
        if (mode == Mode::DTM) {
            return lhs.wdl == WDL::Win ? lhs.distance < rhs.distance
                                       : lhs.distance > rhs.distance;
        }
        const uint32_t lk = (uint32_t(lhs.ruleLoop) << 9) + lhs.distance;
        const uint32_t rk = (uint32_t(rhs.ruleLoop) << 9) + rhs.distance;
        return lhs.wdl == WDL::Win ? lk < rk : lk > rk;
    }
};

Manager::Manager() : impl_(std::make_unique<Impl>()) {}
Manager::~Manager() = default;

ReloadReport Manager::configure(const Config& config) { return impl_->configure(config); }
void         Manager::set_cache_budget(size_t cacheBytes) { impl_->cache.set_budget(cacheBytes); }
void         Manager::clear_cache() { impl_->cache.clear(); }

bool     Manager::is_wdl_loaded() const { return impl_->is_wdl_loaded(); }
bool     Manager::is_distance_loaded() const { return impl_->is_distance_loaded(); }
uint64_t Manager::catalog_epoch() const { return impl_->catalog_epoch(); }

std::optional<ProbeResult> Manager::probe(const Position& pos) const {
    return impl_->probe(pos);
}

std::optional<ProbeResult> Manager::probe_wdl(const Position& pos) const {
    return impl_->probe_wdl(pos);
}

std::optional<ProbeResult> Manager::probe_distance(const Position& pos,
                                                   DistanceKind    kind) const {
    return impl_->probe_distance(pos, kind);
}

// ---- Per-search probe session (plan 6.2 / 7.3 / 8 / 12.1 / 13.1) ----
struct Manager::SearchProbeSession::SessionImpl {
    static constexpr size_t MAT_L1_WAYS = 8;

    struct MaterialL1Entry {
        uint64_t                   key   = 0;
        Manager::Impl::TableBinding bind{};
        bool                       valid = false;
    };

    std::shared_ptr<const Manager::Impl::Catalog>        catalog;
    const Manager::Impl*                                 owner     = nullptr;
    uint64_t                                             epochSalt = 0;
    std::array<MaterialL1Entry, MAT_L1_WAYS>             materialL1{};
    BlockL1Cache                                         blockL1{};

    const Manager::Impl::TableBinding* lookup_material(uint64_t key) noexcept {
        const size_t     slot = size_t(splitmix64(key)) & (MAT_L1_WAYS - 1);
        MaterialL1Entry& e    = materialL1[slot];
        if (e.valid && e.key == key)
            return e.bind.table ? &e.bind : nullptr;

        const auto* found = catalog ? catalog->flatIndex.find(key) : nullptr;
        e.key             = key;
        e.valid           = true;
        if (found) {
            e.bind = *found;
            return &e.bind;
        }
        e.bind = {};
        return nullptr;
    }
};

Manager::SearchProbeSession::~SearchProbeSession() = default;

std::unique_ptr<Manager::SearchProbeSession>
Manager::begin_search(uint32_t probeBudget) const {
    const auto set              = impl_->catalog_set();
    auto       session          = std::make_unique<SearchProbeSession>();
    session->impl_              = std::make_unique<SearchProbeSession::SessionImpl>();
    session->impl_->catalog     = set->wdl;
    session->impl_->owner       = impl_.get();
    session->impl_->epochSalt   = splitmix64(
      (set->epoch << 32) ^ impl_->cache.generation());
    session->probesLeft_        = probeBudget;
    return session;
}

std::optional<ProbeResult> Manager::SearchProbeSession::probe(const Position& pos) {
    // 1. Unified rule eligibility gate (rule60 == 0).
    if (!is_rule_eligible(pos)) {
        ++stats_.attempts;
        ++stats_.ruleRejected;
        return std::nullopt;
    }

    // 2. When the probe budget is exhausted, still allow free lock-free
    //    WdlPositionHash hits (single 64-byte cache-line lookup) without
    //    spending any material lookup or decompression work.
    if (probesLeft_ == 0) {
        const uint64_t posKey = pos.key();
        WDL            cachedWdl;
        if (impl_->owner->wdlPosHash.find(posKey, impl_->epochSalt, cachedWdl)) {
            ++stats_.attempts;
            ++stats_.posHashHits;
            ++stats_.hits;
            return ProbeResult{cachedWdl, 0, 0};
        }
        ++stats_.budgetRejected;
        return std::nullopt;
    }

    ++stats_.attempts;

    // 3. Fast material reject via Session Material L1 + FlatMaterialIndex.
    //    CRITICAL: Material misses are FREE and must NOT decrement probesLeft_!
    const auto* binding = impl_->lookup_material(pos.cyclone_material_key());
    if (!binding) {
        ++stats_.materialMiss;
        return std::nullopt;
    }

    // 4. Check lock-free 8-way WdlPositionHash (transposition shortcut:
    //    bypasses locate() + block cache + budget consumption on a hit!).
    const uint64_t posKey = pos.key();
    WDL            cachedWdl;
    if (impl_->owner->wdlPosHash.find(posKey, impl_->epochSalt, cachedWdl)) {
        ++stats_.posHashHits;
        ++stats_.hits;
        return ProbeResult{cachedWdl, 0, 0};
    }

    // 5. Deterministic per-search budget gate (only charged on actual locate).
    --probesLeft_;

    // 5. Locate + L1/L2 block lookup + decode.
    bool   l1Hit        = false;
    bool   decompressed = false;
    size_t decompBytes  = 0;
    auto   res          = impl_->owner->probe_resolved_binding(
      pos, *binding, &impl_->blockL1, &l1Hit, &decompressed, &decompBytes);
    if (!res) {
        ++stats_.locateError;
        return std::nullopt;
    }

    impl_->owner->wdlPosHash.insert(posKey, impl_->epochSalt, res->wdl);

    if (l1Hit)
        ++stats_.l1Hits;
    else if (decompressed) {
        ++stats_.decompressions;
        stats_.decompressedBytes += decompBytes;
    } else
        ++stats_.l2Hits;

    ++stats_.hits;
    return res;
}

std::optional<RootProbeResult> Manager::probe_root(
  Position& pos, const std::vector<std::string>& searchMoves) const {
    return impl_->probe_root(pos, searchMoves);
}

std::optional<RootProbeResult> Manager::probe_root_distance(
  Position& pos, const std::vector<std::string>& searchMoves, DistanceKind kind) const {
    return impl_->probe_root_distance(pos, searchMoves, kind);
}

RootPartialResult Manager::probe_root_partial(
  Position& pos, const std::vector<std::string>& searchMoves) const {
    return impl_->probe_root_partial(pos, searchMoves);
}

std::vector<std::string> Manager::probe_pv_wdl(Position&                  pos,
                                               int                        maxDepth,
                                               const std::string&         firstMove,
                                               std::optional<ProbeResult> firstChild) const {
    return impl_->probe_pv_wdl(pos, maxDepth, firstMove, firstChild);
}

}  // namespace Stockfish::CycloneEgtb

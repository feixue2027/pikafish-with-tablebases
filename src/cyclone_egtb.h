/*
  cyclone_egtb.h -- Stable facade for the native Cyclone lzdtc/lzdtm/lzw
  tablebase backend.

  This is the ONLY header engine.cpp / search.cpp may include for tablebase
  probing. The implementation (Manager, catalog, cache, file mapping, LZMA)
  lives behind a PImpl and never leaks platform or format headers to the
  engine.

  Semantics:
    - probe() returns the result for the SIDE TO MOVE of the probed position;
    - std::nullopt means "could not probe reliably", never "draw";
    - a draw is returned as ProbeResult{WDL::Draw, 0, 0};
    - probe_root() returns a result only when EVERY candidate root move was
      resolved; otherwise nullopt so the normal search is never restricted by
      a partial tablebase set.
*/

#ifndef CYCLONE_EGTB_H_INCLUDED
#define CYCLONE_EGTB_H_INCLUDED

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "cyclone_egtb_file.h"  // Mode
#include "types.h"              // Move

namespace Stockfish {

class Position;

namespace CycloneEgtb {

enum class WDL : int8_t { Loss = -1, Draw = 0, Win = 1 };

// A distance catalog is either DTC or DTM. WDL is deliberately not a distance
// kind: the two result channels have different ranking and fast-move rules.
enum class DistanceKind : uint8_t { None, DTC, DTM };

// Explicit probe outcome classification (plan 4.1).
enum class ProbeStatus : uint8_t {
    Hit,
    MaterialMiss,
    RuleRejected,
    Corrupt,
    BudgetExceeded
};

// Internal search probing mode:
//   Off          - no internal tree probing (root probe only)
//   SoftEval     - default: Eval-Aware Soft WDL on PV & NonPV capture boundaries
//                  (blends tactical qsearch eval with WDL Win/Loss bonus, Draw=0)
//   Cutoff       - conservative NonPV hard TB cutoff only
//   ExactOutcome - hard +/-VALUE_TB on PV & NonPV (theoretical forced entry)
enum class InternalMode : uint8_t {
    Off          = 0,
    SoftEval     = 1,
    Cutoff       = 2,
    ExactOutcome = 3
};

struct ProbeResult {
    WDL      wdl      = WDL::Draw;
    uint16_t ruleLoop = 0;  // DTC 原始 loop；DTM/WDL 固定为 0
    uint16_t distance = 0;  // DTC 原始 cov；DTM 为 mate distance；WDL 固定为 0
};

struct RootProbeResult {
    std::vector<std::string> bestMoves;
    ProbeResult              value;
};

// Per-move WDL probe outcome for the ROOT side to move (docs 19.13 / WDL
// guidance design). A move's outcome is the negation of the child position's
// side-to-move result:
//   child Loss  -> root Win
//   child Draw  -> root Draw
//   child Win   -> root Loss
//   child Miss  -> root Miss (no table data for that move)
enum class ProbeState : int8_t { Miss = -2, Loss = -1, Draw = 0, Win = 1 };

struct WdlMoveInfo {
    Move        moveBin     = Move::none();      // binary move (avoids string round-trips)
    std::string move;                            // coordinate string (a0..i9)
    ProbeState  outcome     = ProbeState::Miss;  // root-side view
    bool        entersTable = false;             // current Miss, child Hit
    bool        capture     = false;             // move captures a piece
};

// Root probe coverage (docs 19.24 P1). Complete requires EVERY legal root move
// in the actual candidate set (searchmoves intersection) to be a reliable Hit;
// any Miss / rule rejection / error downgrades to Partial.
enum class Coverage : uint8_t { None = 0, Partial = 1, Complete = 2 };

struct RootPartialResult {
    // True only when the root position itself was resolved (constant stream /
    // active stream hit). When false, the caller should not treat the current
    // position as "known".
    bool                     rootResolved = false;
    ProbeResult              root;  // valid when rootResolved
    // Coverage of the per-move probe set. Complete only when every move in
    // `moves` has outcome != Miss.
    Coverage                 coverage = Coverage::None;
    std::vector<WdlMoveInfo> moves;  // one entry per legal root move
};

// Thread-local probe statistics collected without atomic contention during search
// and aggregated once by the main thread when the search finishes (plan 13.1).
struct ThreadProbeStats {
    uint64_t attempts          = 0;
    uint64_t hits              = 0;
    uint64_t materialMiss      = 0;
    uint64_t ruleRejected      = 0;
    uint64_t locateError       = 0;
    uint64_t posHashHits       = 0;  // 512KB WdlPositionHash hits (skipped locate+block)
    uint64_t l1Hits            = 0;
    uint64_t l2Hits            = 0;
    uint64_t decompressions    = 0;
    uint64_t decompressedBytes = 0;
    uint64_t cutoffHits        = 0;
    uint64_t budgetRejected    = 0;

    void add(const ThreadProbeStats& o) noexcept {
        attempts          += o.attempts;
        hits              += o.hits;
        materialMiss      += o.materialMiss;
        ruleRejected      += o.ruleRejected;
        locateError       += o.locateError;
        posHashHits       += o.posHashHits;
        l1Hits            += o.l1Hits;
        l2Hits            += o.l2Hits;
        decompressions    += o.decompressions;
        decompressedBytes += o.decompressedBytes;
        cutoffHits        += o.cutoffHits;
        budgetRejected    += o.budgetRejected;
    }
};

struct Config {
    // Independent catalogs. Each list may contain multiple directories.
    std::vector<std::filesystem::path> wdlPaths;
    std::vector<std::filesystem::path> distancePaths;
    DistanceKind                       distanceKind = DistanceKind::None;

    // Legacy single-catalog configuration. When any new path is supplied, the
    // new slots take precedence and these fields are used only as fallback.
    std::vector<std::filesystem::path> paths;
    Mode                               mode           = Mode::DTM;
    int                                maxPieces      = 8;
    size_t                             cacheBytes     = 128ull * 1024 * 1024;
    bool                               verifyChecksum = true;
};

struct ReloadReport {
    size_t      tablesLoaded         = 0;
    size_t      filesRejected        = 0;
    size_t      wdlTablesLoaded      = 0;
    size_t      distanceTablesLoaded = 0;
    uint64_t    catalogEpoch         = 0;
    std::string message;
};

// Unified rule eligibility check for internal tree probing (plan 4.3).
bool is_rule_eligible(const Position& pos) noexcept;

class Manager {
   public:
    Manager();
    ~Manager();
    Manager(const Manager&)            = delete;
    Manager& operator=(const Manager&) = delete;

    ReloadReport configure(const Config& config);
    void         set_cache_budget(size_t cacheBytes);
    void         clear_cache();

    bool     is_wdl_loaded() const;
    bool     is_distance_loaded() const;
    uint64_t catalog_epoch() const;

    std::optional<ProbeResult> probe(const Position& pos) const;
    std::optional<ProbeResult> probe_wdl(const Position& pos) const;
    std::optional<ProbeResult> probe_distance(const Position& pos,
                                              DistanceKind    kind) const;

    // ---- Per-search probe session (plan 6.2 / 8 / 12.1 / 13.1) ----
    // A search worker calls begin_search() once per go(); the returned session
    // pins the immutable Catalog snapshot, holds its own 8-way Material L1 and
    // 8-way Block L1 caches, and tracks deterministic budget + thread-local
    // statistics with zero locks or atomic operations on the hot path.
    // Material misses are free and never decrement the probe budget.
    class SearchProbeSession {
       public:
        ~SearchProbeSession();

        bool budget_available() const noexcept { return probesLeft_ > 0; }

        std::optional<ProbeResult> probe(const Position& pos);

        void record_cutoff() noexcept { ++stats_.cutoffHits; }

        uint64_t                attempts() const noexcept { return stats_.attempts; }
        const ThreadProbeStats& stats() const noexcept { return stats_; }

       private:
        friend class Manager;
        struct SessionImpl;
        std::unique_ptr<SessionImpl> impl_;
        uint64_t                     probesLeft_ = 0;
        ThreadProbeStats             stats_{};
    };

    std::unique_ptr<SearchProbeSession> begin_search(uint32_t probeBudget) const;

    std::optional<RootProbeResult>
    probe_root(Position& pos, const std::vector<std::string>& searchMoves) const;

    // All-or-nothing root probe against the configured DTC/DTM catalog. A
    // restricted `searchMoves` set is treated as the candidate set; a missing
    // child returns nullopt and is never promoted to a fast move.
    std::optional<RootProbeResult>
    probe_root_distance(Position&                       pos,
                        const std::vector<std::string>& searchMoves,
                        DistanceKind                    kind) const;

    // Partial per-move probe for WDL guidance: probes every legal root move and
    // reports each move's own outcome, WITHOUT aborting on a miss.
    RootPartialResult probe_root_partial(Position&                       pos,
                                         const std::vector<std::string>& searchMoves) const;

    // Walk a PV line up to `maxDepth` plies, starting with `firstMove` when
    // supplied (passing `firstChild` avoids re-probing ply 0 and seeds DTM
    // Bellman early-exit on ply 1).
    std::vector<std::string>
    probe_pv_wdl(Position&                  pos,
                 int                        maxDepth,
                 const std::string&         firstMove  = {},
                 std::optional<ProbeResult> firstChild = std::nullopt) const;

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace CycloneEgtb
}  // namespace Stockfish

#endif  // CYCLONE_EGTB_H_INCLUDED

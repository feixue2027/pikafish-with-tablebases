/*
  Stockfish, a UCI chess playing engine derived from Glaurung 2.1
  Copyright (C) 2004-2026 The Stockfish developers (see AUTHORS file)

  Stockfish is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Stockfish is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "engine.h"

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>

#include "evaluate.h"
#include "misc.h"
#include "nnue/network.h"
#include "nnue/nnue_common.h"
#include "numa.h"
#include "perft.h"
#include "position.h"
#include "search.h"
#include "shm.h"
#include "types.h"
#include "uci.h"
#include "ucioption.h"
#include "cyclone_egtb.h"

namespace Stockfish {

namespace NN = Eval::NNUE;

int MaxThreads = std::max(1024, 4 * int(get_hardware_concurrency()));

// The default configuration will attempt to group L3 domains up to 32 threads.
// This size was found to be a good balance between the Elo gain of increased
// history sharing and the speed loss from more cross-cache accesses (see
// PR#6526). The user can always explicitly override this behavior.
constexpr NumaAutoPolicy DefaultNumaPolicy = BundledL3Policy{32};

Engine::Engine(std::optional<std::filesystem::path> path) :
    binaryDirectory(path ? CommandLine::get_binary_directory(*path) : std::filesystem::path{}),
    numaContext(NumaConfig::from_system(DefaultNumaPolicy)),
    threads(),
    networkFile{std::nullopt},
    network(load_default_network()) {

    pos.set(StartFEN);

    options.add(  //
      "Debug Log File", Option("", [](const Option& o) {
          start_logger(path_from_utf8(std::string(o)));
          return std::nullopt;
      }));

    options.add(  //
      "NumaPolicy", Option("auto", [this](const Option& o) {
          if (!set_numa_config_from_option(o))
          {
              sync_cout << "info string CRITICAL ERROR: NumaPolicy: invalid value '"
                        << std::string(o) << "'" << sync_endl;
              std::exit(EXIT_FAILURE);
          }
          return numa_config_information_as_string() + "\n"
               + thread_allocation_information_as_string();
      }));

    options.add(  //
      "Threads", Option(1, 1, MaxThreads, [this](const Option& o) {
          if (dirty || threads.num_threads() != usize(o))
              resize_threads();
          return thread_allocation_information_as_string();
      }));

    options.add(  //
      "Hash", Option(16, 1, MaxHashMB, [this](const Option& o) {
          if (dirty || tt.size() != usize(o))
              set_tt_size(o);
          return std::nullopt;
      }));

    options.add(  //
      "Clear Hash", Option([this](const Option&) {
          search_clear();
          return std::nullopt;
      }));

    options.add(  //
      "Ponder", Option(false));

    options.add(  //
      "MultiPV", Option(1, 1, MAX_MOVES));

    options.add("Move Overhead", Option(10, 0, 5000));

    options.add("nodestime", Option(0, 0, 10000));

    options.add("UCI_ShowWDL", Option(false));

    // Cyclone native tablebase options. Directory paths use ';' as separator.
    options.add("Cyclone WDL Path",
                Option("", [this](const Option&) {
                    return reconfigure_cyclone_egtb();
                }));
    options.add("Cyclone Distance Path",
                Option("", [this](const Option&) {
                    return reconfigure_cyclone_egtb();
                }));
    options.add("Cyclone Distance Type",
                Option("Off var DTC var DTM", "Off", [this](const Option&) {
                    return reconfigure_cyclone_egtb();
                }));
    options.add("Cyclone EGTB Pieces", Option(16, 3, 16));
    options.add("Cyclone EGTB Cache", Option(256, 1, 65536, [this](const Option& o) {
                    cycloneEgtb.set_cache_budget(size_t(int(o)) * 1024 * 1024);
                    return std::nullopt;
                }));
    options.add("Cyclone EGTB Verify Checksum",
                Option(false, [this](const Option&) {
                    return reconfigure_cyclone_egtb();
                }));
    options.add("Cyclone EGTB Fast Move", Option(false));
    options.add("Cyclone EGTB Fast PV Plies", Option(0, 0, 100));

    // WDL search guidance:
    //   Root probing : automatic when the WDL catalog and piece count allow it
    //   Internal Mode: Off | SoftEval (default) | Cutoff | ExactOutcome
    options.add("Cyclone WDL Internal Mode",
                Option("Off var SoftEval var Cutoff var ExactOutcome", "SoftEval"));
    options.add("Cyclone WDL Eval Bonus", Option(220, 0, 1000));
    options.add("Cyclone WDL Probe Depth", Option(6, 0, 32));
    options.add("Cyclone WDL Probe Budget", Option(50000, 1000, 2000000));
    options.add("Cyclone WDL Debug Stats", Option(false));

    options.add(  //
      "EvalFile", Option(EvalFileDefaultName, [this](const Option& o) {
          load_network(path_from_utf8(std::string(o)));
          return std::nullopt;
      }));

    resize_threads();
    dirty = false;
}

std::optional<std::string> Engine::reconfigure_cyclone_egtb() {
    CycloneEgtb::Config config;

    const auto split_paths = [](const std::string& raw) {
        std::vector<std::filesystem::path> paths;
        size_t start = 0;
        while (start <= raw.size()) {
            const size_t sep = raw.find(';', start);
            const std::string part =
              raw.substr(start, sep == std::string::npos ? std::string::npos : sep - start);
            if (!part.empty())
              paths.push_back(path_from_utf8(part));
            if (sep == std::string::npos)
                break;
            start = sep + 1;
        }
        return paths;
    };

    config.wdlPaths      = split_paths(std::string(options["Cyclone WDL Path"]));
    config.distancePaths = split_paths(std::string(options["Cyclone Distance Path"]));

    const std::string distanceType = std::string(options["Cyclone Distance Type"]);
    config.distanceKind = distanceType == "DTC" ? CycloneEgtb::DistanceKind::DTC
                        : distanceType == "DTM" ? CycloneEgtb::DistanceKind::DTM
                                                : CycloneEgtb::DistanceKind::None;
    config.mode = config.distanceKind == CycloneEgtb::DistanceKind::DTM ? CycloneEgtb::Mode::DTM
                : config.distanceKind == CycloneEgtb::DistanceKind::DTC ? CycloneEgtb::Mode::DTC
                                                                        : CycloneEgtb::Mode::WDL;
    // A distance path with Distance Type=Off is intentionally ignored.
    if (config.distanceKind == CycloneEgtb::DistanceKind::None)
        config.distancePaths.clear();
    config.maxPieces      = int(options["Cyclone EGTB Pieces"]);
    config.cacheBytes     = size_t(int(options["Cyclone EGTB Cache"])) * 1024 * 1024;
    config.verifyChecksum = bool(options["Cyclone EGTB Verify Checksum"]);

    const auto report = cycloneEgtb.configure(config);
    if (!report.message.empty())
        std::fprintf(stderr, "[cegtb] %s\n", report.message.c_str());
    return report.message;
}

std::optional<std::string> Engine::refresh_cyclone_egtb() {
    return reconfigure_cyclone_egtb();
}

std::variant<u64, PositionSetError> Engine::perft(const std::string& fen, Depth depth) {
    verify_network();

    return Benchmark::perft(fen, depth);
}

void Engine::go(Search::LimitsType& limits) {
    // Some GUIs replace even a timed or fixed-depth analysis without sending
    // stop. Finish it before probing the new root, keeping the TT intact.
    stop();
    wait_for_search_finished();

    dirty = true;
    assert(limits.perft == 0);
    verify_network();

    // 'mate' alone does not end a search, and neither does the opponent's clock
    searchIsBounded =
      !limits.infinite
      && (limits.depth || limits.nodes || limits.movetime || limits.time[pos.side_to_move()]);

    const bool anyCyclonePath = !std::string(options["Cyclone WDL Path"]).empty()
                             || !std::string(options["Cyclone Distance Path"]).empty();
    const int  maxPieces      = int(options["Cyclone EGTB Pieces"]);
    const int  rootPieces     = popcount(pos.pieces());

    if (anyCyclonePath)
    {
        const bool wdlLoaded      = cycloneEgtb.is_wdl_loaded();
        const bool distanceLoaded = cycloneEgtb.is_distance_loaded();

        const int internalMode =
          options["Cyclone WDL Internal Mode"] == "Off"            ? int(CycloneEgtb::InternalMode::Off)
          : options["Cyclone WDL Internal Mode"] == "Cutoff"       ? int(CycloneEgtb::InternalMode::Cutoff)
          : options["Cyclone WDL Internal Mode"] == "ExactOutcome" ? int(CycloneEgtb::InternalMode::ExactOutcome)
                                                                   : int(CycloneEgtb::InternalMode::SoftEval);

        // A root capture can reduce piece count by 1, so allow root probing
        // up to maxPieces + 1.
        const bool rootOn = wdlLoaded && rootPieces <= maxPieces + 1;

        const std::string distanceType = std::string(options["Cyclone Distance Type"]);
        const CycloneEgtb::DistanceKind distanceKind =
          distanceType == "DTC" ? CycloneEgtb::DistanceKind::DTC
          : distanceType == "DTM" ? CycloneEgtb::DistanceKind::DTM
                                  : CycloneEgtb::DistanceKind::None;
        const bool distanceOn = distanceLoaded
                             && distanceKind != CycloneEgtb::DistanceKind::None
                             && rootPieces <= maxPieces + 1;

        // Internal probing is frozen unconditionally based on the options and
        // loaded catalog, NOT gated by rootPieces <= maxPieces: a multi-piece
        // root can reach covered endgames after captures inside the search tree.
        const bool internalOn = wdlLoaded && internalMode != int(CycloneEgtb::InternalMode::Off);

        limits.wdl.rootProbe        = rootOn;
        limits.wdl.internalProbe    = internalOn;
        limits.wdl.internalMode     = internalMode;
        // Convert UCI centipawns to Pikafish internal endgame Value units (~3.5x).
        limits.wdl.evalBonus        = int(options["Cyclone WDL Eval Bonus"]) * 350 / 100;
        limits.wdl.probeDepth       = int(options["Cyclone WDL Probe Depth"]);
        // SoftEval and ExactOutcome probe from ply 1 so 1-ply and multi-ply
        // capture entries use one unified rule; conservative Cutoff keeps ply >= 2.
        limits.wdl.minPly           = (internalMode == int(CycloneEgtb::InternalMode::Cutoff)) ? 2 : 1;
        limits.wdl.maxPieces        = maxPieces;
        limits.wdl.probeBudget      = uint32_t(int(options["Cyclone WDL Probe Budget"]));
        limits.wdl.debugStats       = bool(options["Cyclone WDL Debug Stats"]);
        limits.wdl.rootOutcome.reset();
        limits.wdl.distanceOutcome.reset();
        limits.wdl.dtmMate.reset();
        limits.wdl.coverageComplete = false;
        limits.wdl.rankingActive    = false;
        limits.wdl.rootTbHits       = 0;
        limits.wdl.rootMoveMeta.clear();

        std::optional<CycloneEgtb::RootPartialResult> wdlPartial;
        if (rootOn)
        {
            const CycloneEgtb::RootPartialResult partial =
              cycloneEgtb.probe_root_partial(pos, limits.searchmoves);
            wdlPartial = partial;

            if (partial.rootResolved)
            {
                ++limits.wdl.rootTbHits;
                if (limits.searchmoves.empty())
                    limits.wdl.rootOutcome = partial.root.wdl;
            }

            // Partial-order game-theoretic root ranking:
            //   1. Complete coverage (fullCov): exact WDL tiers Win(2) > Draw(1) > Loss(0).
            //   2. Partial coverage when root itself IS in the table (rootResolved):
            //      - If root == Win: moves proven to drop to Draw(1) or Loss(0) are
            //        certified blunders and demoted below Win/Miss(2). Win and
            //        capture-Miss share tier 2 so a faster sub-table capture is
            //        never suppressed by an in-table shuffle.
            //      - If root == Draw: moves proven to drop to Loss(0) are certified
            //        suicide blunders and demoted below Draw/Miss(1).
            //   3. Partial coverage when root is OUTSIDE the table (!rootResolved):
            //      leave root unranked and let internal SoftEval/ExactOutcome judge
            //      1-ply and multi-ply capture entries uniformly.
            bool anyTopTier = false;
            bool anyDemoted = false;
            const bool fullCov = (partial.coverage == CycloneEgtb::Coverage::Complete);
            const bool rootIsWin =
              partial.rootResolved && partial.root.wdl == CycloneEgtb::WDL::Win;
            const bool rootIsDraw =
              partial.rootResolved && partial.root.wdl == CycloneEgtb::WDL::Draw;

            for (const auto& mi : partial.moves)
            {
                const bool isWin = (mi.outcome == CycloneEgtb::ProbeState::Win);
                if (rootIsWin)
                {
                    if (isWin || mi.outcome == CycloneEgtb::ProbeState::Miss)
                        anyTopTier = true;
                    else
                        anyDemoted = true;
                }
                else if (rootIsDraw)
                {
                    if (mi.outcome != CycloneEgtb::ProbeState::Loss)
                        anyTopTier = true;
                    else
                        anyDemoted = true;
                }
            }

            const bool rootBlunderFilter =
              !fullCov && (rootIsWin || rootIsDraw) && anyTopTier && anyDemoted;

            limits.wdl.coverageComplete = fullCov;
            limits.wdl.rankingActive    = fullCov || rootBlunderFilter;

            limits.wdl.rootMoveMeta.reserve(partial.moves.size());
            for (const auto& mi : partial.moves)
            {
                if (mi.outcome != CycloneEgtb::ProbeState::Miss)
                    ++limits.wdl.rootTbHits;

                const bool isWin = (mi.outcome == CycloneEgtb::ProbeState::Win);
                int        rank  = -1;
                if (fullCov)
                {
                    rank = isWin                                        ? 2
                         : mi.outcome == CycloneEgtb::ProbeState::Draw ? 1
                         : mi.outcome == CycloneEgtb::ProbeState::Loss ? 0
                                                                       : -1;
                }
                else if (rootBlunderFilter)
                {
                    if (rootIsWin)
                    {
                        // Win and capture-Miss share tier 2; Draw(1) and Loss(0)
                        // are certified blunders that throw away the win.
                        rank = (isWin || mi.outcome == CycloneEgtb::ProbeState::Miss) ? 2
                             : mi.outcome == CycloneEgtb::ProbeState::Draw            ? 1
                                                                                      : 0;
                    }
                    else
                    {
                        // rootIsDraw: Draw and Miss share tier 1; Loss(0) is a
                        // certified blunder that throws away the draw.
                        rank = isWin                                        ? 2
                             : mi.outcome == CycloneEgtb::ProbeState::Loss ? 0
                                                                           : 1;
                    }
                }

                Search::LimitsType::WdlSearchConfig::RootMoveTbMeta meta;
                meta.move        = mi.moveBin;
                meta.outcome     = int(mi.outcome);
                meta.entersTable = mi.entersTable;
                meta.tbRank      = rank;
                limits.wdl.rootMoveMeta.push_back(meta);
            }

            // When root candidates are fully covered, root tbRank already
            // decides every move's exact class; disable internal probing for
            // this search so the same fact is not injected twice (plan 9.5).
            if (limits.wdl.coverageComplete)
                limits.wdl.internalProbe = false;

            const char* rootWdl = partial.rootResolved
                                    ? (partial.root.wdl == CycloneEgtb::WDL::Win    ? "win"
                                       : partial.root.wdl == CycloneEgtb::WDL::Loss ? "loss"
                                                                                    : "draw")
                                    : "miss";
            const char* cov = partial.coverage == CycloneEgtb::Coverage::Complete
                                ? "complete"
                                : partial.coverage == CycloneEgtb::Coverage::Partial
                                    ? "partial"
                                    : "none";
            std::ostringstream info;
            info << "info string Cyclone EGTB WDL root " << rootWdl << " coverage " << cov;
            sync_cout << info.str() << sync_endl;
        }

        // Distance is a root-only refinement. When WDL has complete coverage,
        // query DTC/DTM only for the WDL-optimal class. Otherwise a complete
        // distance result may independently serve as the fallback authority.
        if (distanceOn)
        {
            std::vector<std::string> distanceMoves = limits.searchmoves;
            bool                     wdlComplete   = false;
            int                      wdlBestClass  = -2;
            if (wdlPartial && wdlPartial->coverage == CycloneEgtb::Coverage::Complete)
            {
                wdlComplete = true;
                for (const auto& mi : wdlPartial->moves)
                    wdlBestClass = std::max(wdlBestClass, int(mi.outcome));
                distanceMoves.clear();
                for (const auto& mi : wdlPartial->moves)
                    if (int(mi.outcome) == wdlBestClass)
                        distanceMoves.push_back(mi.move);
            }

            auto distanceResult =
              cycloneEgtb.probe_root_distance(pos, distanceMoves, distanceKind);
            bool conflict = false;
            if (distanceResult && wdlComplete
                && int(distanceResult->value.wdl) != wdlBestClass)
                conflict = true;

            if (distanceResult && !conflict)
            {
                limits.wdl.rootTbHits += distanceResult->bestMoves.size();
                const int   wdlInt = int(distanceResult->value.wdl);
                const char* wdl    = wdlInt > 0 ? "win" : wdlInt < 0 ? "loss" : "draw";
                // The stored child code starts at 1 for a terminal position.
                // Removing that offset and counting the root move cancel out.
                if (distanceKind == CycloneEgtb::DistanceKind::DTM && wdlInt
                    && distanceResult->value.distance)
                    limits.wdl.dtmMate = Score::Mate{wdlInt * int(distanceResult->value.distance)};
                std::ostringstream info;
                info << "info string Cyclone EGTB " << distanceType << " " << wdl
                     << " distance " << distanceResult->value.distance << " moves";
                for (const auto& move : distanceResult->bestMoves)
                    info << " " << move;
                sync_cout << info.str() << sync_endl;

                // Protect against blind Draw tie-breaking: when the outcome is
                // Draw and multiple drawing moves exist, distance is 0 for all
                // of them; only short-circuit when there is a single best move
                // or a decisive Win/Loss distance winner.
                const bool decisiveOrUnique =
                  distanceResult->value.wdl != CycloneEgtb::WDL::Draw
                  || distanceResult->bestMoves.size() == 1;

                const bool fastMove = bool(options["Cyclone EGTB Fast Move"])
                                   && decisiveOrUnique
                                   && int(options["MultiPV"]) == 1
                                   && !limits.ponderMode && !limits.infinite
                                   && !limits.perft;
                if (fastMove)
                {
                    const std::string best = distanceResult->bestMoves.front();
                    const int fastPvPlies = int(options["Cyclone EGTB Fast PV Plies"]);
                    std::string ponder;
                    std::string pv = best;
                    usize pvLength = 1;
                    if (fastPvPlies > 1)
                    {
                        CycloneEgtb::ProbeResult firstChild{
                          static_cast<CycloneEgtb::WDL>(-int(distanceResult->value.wdl)),
                          distanceResult->value.ruleLoop,
                          distanceResult->value.distance};
                        const auto pvLine =
                          cycloneEgtb.probe_pv_wdl(pos, fastPvPlies, best, firstChild);
                        if (pvLine.size() > 1)
                            ponder = pvLine[1];
                        for (usize i = 1; i < pvLine.size(); ++i)
                            pv += " " + pvLine[i];
                        pvLength = std::max(pvLength, pvLine.size());
                    }
                    if (updateContext.onStart)
                        updateContext.onStart();
                    if (updateContext.onUpdateFull)
                    {
                        InfoFull tbInfo{};
                        tbInfo.depth    = 1;
                        tbInfo.selDepth = int(pvLength);
                        tbInfo.multiPV  = 1;
                        tbInfo.score    = limits.wdl.dtmMate ? Score{*limits.wdl.dtmMate}
                                                            : Score{wdlInt * VALUE_TB, pos};
                        tbInfo.wdl      = UCIEngine::wdl(distanceResult->value.wdl);
                        tbInfo.tbHits   = limits.wdl.rootTbHits;
                        tbInfo.pv       = pv;
                        updateContext.onUpdateFull(tbInfo);
                    }
                    if (updateContext.onBestmove)
                        updateContext.onBestmove(best, ponder);
                    else if (!ponder.empty())
                        sync_cout << "bestmove " << best << " ponder " << ponder << sync_endl;
                    else
                        sync_cout << "bestmove " << best << sync_endl;
                    return;
                }

                // Exact complete distance ranking is safe even when the fast
                // short-circuit is disabled: search only the tablebase-best
                // moves and let normal search produce the PV/timing output.
                limits.searchmoves = distanceResult->bestMoves;
                limits.wdl.distanceOutcome = distanceResult->value.wdl;
            }
            else if (conflict)
                sync_cout << "info string Cyclone EGTB distance/WDL conflict; "
                             "distance ranking disabled" << sync_endl;
            else if (limits.searchmoves.empty() && pos.rule60_count() <= 80
                     && (!limits.wdl.rootOutcome || distanceKind == CycloneEgtb::DistanceKind::DTM))
            {
                Value ruleResult;
                if (!pos.rule_judge(ruleResult))
                    if (const auto direct = cycloneEgtb.probe_distance(pos, distanceKind))
                    {
                        if (!limits.wdl.rootOutcome || *limits.wdl.rootOutcome == direct->wdl)
                        {
                            limits.wdl.rootOutcome = direct->wdl;
                            ++limits.wdl.rootTbHits;
                            if (distanceKind == CycloneEgtb::DistanceKind::DTM
                                && direct->wdl != CycloneEgtb::WDL::Draw && direct->distance > 1)
                                limits.wdl.dtmMate =
                                  Score::Mate{int(direct->wdl) * (int(direct->distance) - 1)};
                        }
                    }
            }
        }
    }

    threads.start_thinking(pos, limits);
}
void Engine::stop() { threads.stop = true; }

void Engine::search_clear() {
    finish_search();

    if (!dirty)
        return;

    tt.clear(threads);  // initializes TT
    threads.clear();    // initializes histories

    dirty = false;
}

void Engine::set_on_update_no_moves(std::function<void(const Engine::InfoShort&)>&& f) {
    updateContext.onUpdateNoMoves = std::move(f);
}

void Engine::set_on_update_full(std::function<void(const Engine::InfoFull&)>&& f) {
    updateContext.onUpdateFull = std::move(f);
}

void Engine::set_on_iter(std::function<void(const Engine::InfoIter&)>&& f) {
    updateContext.onIter = std::move(f);
}

void Engine::set_on_bestmove(std::function<void(std::string_view, std::string_view)>&& f) {
    updateContext.onBestmove = std::move(f);
}

void Engine::set_on_start(std::function<void()>&& f) { updateContext.onStart = std::move(f); }

void Engine::set_on_verify_network(std::function<void(std::string_view)>&& f) {
    onVerifyNetwork = std::move(f);
}

void Engine::wait_for_search_finished() const { threads.main_thread()->wait_for_search_finished(); }

void Engine::finish_search() {
    if (!searchIsBounded || threads.main_manager()->ponder)
        stop();

    wait_for_search_finished();
}

std::optional<PositionSetError> Engine::set_position(const std::string&              fen,
                                                     const std::vector<std::string>& moves) {
    auto err = pos.set(fen);
    if (err.has_value())
        return err;

    for (const auto& move : moves)
    {
        auto m = UCIEngine::to_move(pos, move);

        if (m == Move::none())
            return PositionSetError("Illegal move: " + move);

        pos.do_move(m);
    }

    return std::nullopt;
}

// modifiers

bool Engine::set_numa_config_from_option(const std::string& o) {
    if (o == "auto" || o == "system")
        numaContext.set_numa_config(NumaConfig::from_system(DefaultNumaPolicy));
    else if (o == "hardware")
        // Don't respect affinity set in the system.
        numaContext.set_numa_config(NumaConfig::from_system(DefaultNumaPolicy, false));
    else if (o == "none")
        numaContext.set_numa_config(NumaConfig{});
    else
    {
        auto parsed = NumaConfig::from_string(o);
        if (!parsed.has_value())
            return false;
        numaContext.set_numa_config(std::move(*parsed));
    }

    // Force reallocation of threads in case affinities need to change.
    resize_threads();
    threads.ensure_network_replicated();
    return true;
}

void Engine::resize_threads() {
    threads.wait_for_search_finished();
    threads.set(numaContext.get_numa_config(),
                {options, threads, tt, sharedHists, network, cycloneEgtb},
                updateContext);

    // Reallocate the hash with the new threadpool size
    set_tt_size(options["Hash"]);
    dirty = false;  // threads.set clears histories, set_tt_size clears tt
    threads.ensure_network_replicated();
}

void Engine::set_tt_size(usize mb) {
    wait_for_search_finished();
    tt.resize(mb, threads);
}

void Engine::set_ponderhit(bool b) { threads.main_manager()->ponder = b; }

// network related

void Engine::verify_network() const {
    const auto file = path_from_utf8(std::string(options["EvalFile"]));
    network->verify(onVerifyNetwork, networkFile, file);

    auto statuses = network.get_status_and_errors();
    for (usize i = 0; i < statuses.size(); ++i)
    {
        const auto [status, error] = statuses[i];
        std::string message        = "Network replica " + std::to_string(i + 1) + ": ";
        if (status == SystemWideSharedConstantAllocationStatus::NoAllocation)
            message += "No allocation.";
        else if (status == SystemWideSharedConstantAllocationStatus::LocalMemory)
            message += "Local memory.";
        else if (status == SystemWideSharedConstantAllocationStatus::SharedMemory)
            message += "Shared memory.";
        else
            message += "Unknown status.";

        if (error.has_value())
            message += " " + *error;

        onVerifyNetwork(message);
    }
}

LazyNumaReplicatedSystemWide<NN::Network> Engine::load_default_network() {
    return {numaContext, get_default_network()};
}

LargePagePtr<Eval::NNUE::Network> Engine::get_default_network() {

    auto network_ = make_unique_large_page<NN::Network>();

    network_->load(binaryDirectory, std::filesystem::path{}, networkFile);

    return network_;
}

void Engine::load_network(const std::filesystem::path& file) {
    network.modify_and_replicate(
      [this, &file](NN::Network& network_) { network_.load(binaryDirectory, file, networkFile); });
    threads.clear();
    threads.ensure_network_replicated();
}

// utility functions

void Engine::trace_eval() const {
    std::unique_ptr<Position> p = std::make_unique<Position>();
    p->set(pos.fen());

    verify_network();

    sync_cout << "\n" << Eval::trace(*p, *network) << sync_endl;
}

void Engine::trace_egtb() {
    auto wdl_str = [](CycloneEgtb::WDL w) {
        return w == CycloneEgtb::WDL::Win ? "Win" : w == CycloneEgtb::WDL::Loss ? "Loss" : "Draw";
    };

    std::ostringstream out;
    out << "FEN: " << pos.fen() << "\n";
    if (auto wdl = cycloneEgtb.probe_wdl(pos))
        out << "Direct WDL: " << wdl_str(wdl->wdl) << "\n";
    else
        out << "Direct WDL: MISS (not found)\n";

    const std::string distanceType = std::string(options["Cyclone Distance Type"]);
    const CycloneEgtb::DistanceKind dkind =
      distanceType == "DTC" ? CycloneEgtb::DistanceKind::DTC
      : distanceType == "DTM" ? CycloneEgtb::DistanceKind::DTM
                              : CycloneEgtb::DistanceKind::None;
    if (dkind != CycloneEgtb::DistanceKind::None)
    {
        if (auto dist = cycloneEgtb.probe_distance(pos, dkind))
            out << "Direct " << distanceType << ": " << wdl_str(dist->wdl)
                << " loop=" << dist->ruleLoop << " distance=" << dist->distance << "\n";
        else
            out << "Direct " << distanceType << ": MISS (not found)\n";
    }

    if (cycloneEgtb.is_wdl_loaded())
    {
        const auto partial = cycloneEgtb.probe_root_partial(pos, {});
        const char* cov = partial.coverage == CycloneEgtb::Coverage::Complete ? "complete"
                        : partial.coverage == CycloneEgtb::Coverage::Partial  ? "partial"
                                                                              : "none";
        int wins = 0, draws = 0, losses = 0, misses = 0;
        for (const auto& mi : partial.moves)
        {
            if (mi.outcome == CycloneEgtb::ProbeState::Win) ++wins;
            else if (mi.outcome == CycloneEgtb::ProbeState::Draw) ++draws;
            else if (mi.outcome == CycloneEgtb::ProbeState::Loss) ++losses;
            else ++misses;
        }
        out << "Root WDL coverage: " << cov
            << " (win=" << wins << " draw=" << draws
            << " loss=" << losses << " miss=" << misses << ")";
    }
    sync_cout << out.str() << sync_endl;
}

const OptionsMap& Engine::get_options() const { return options; }
OptionsMap&       Engine::get_options() { return options; }

std::string Engine::fen() const { return pos.fen(); }

std::optional<PositionSetError> Engine::flip() { return pos.flip(); }

std::string Engine::visualize() const {
    std::stringstream ss;
    ss << pos;
    return ss.str();
}

int Engine::get_hashfull(int maxAge) const { return tt.hashfull(maxAge); }

std::vector<std::pair<usize, usize>> Engine::get_bound_thread_count_by_numa_node() const {
    auto                                 counts = threads.get_bound_thread_count_by_numa_node();
    const NumaConfig&                    cfg    = numaContext.get_numa_config();
    std::vector<std::pair<usize, usize>> ratios;
    NumaIndex                            n = 0;
    for (; n < counts.size(); ++n)
        ratios.emplace_back(counts[n], cfg.num_cpus_in_numa_node(n));
    if (!counts.empty())
        for (; n < cfg.num_numa_nodes(); ++n)
            ratios.emplace_back(0, cfg.num_cpus_in_numa_node(n));
    return ratios;
}

std::string Engine::get_numa_config_as_string() const {
    return numaContext.get_numa_config().to_string();
}

std::string Engine::numa_config_information_as_string() const {
    auto cfgStr = get_numa_config_as_string();
    return "Available processors: " + cfgStr;
}

std::string Engine::thread_binding_information_as_string() const {
    auto              boundThreadsByNode = get_bound_thread_count_by_numa_node();
    std::stringstream ss;
    if (boundThreadsByNode.empty())
        return ss.str();

    bool isFirst = true;

    for (auto&& [current, total] : boundThreadsByNode)
    {
        if (!isFirst)
            ss << ":";
        ss << current << "/" << total;
        isFirst = false;
    }

    return ss.str();
}

std::string Engine::thread_allocation_information_as_string() const {
    std::stringstream ss;

    usize threadsSize = threads.size();
    ss << "Using " << threadsSize << (threadsSize > 1 ? " threads" : " thread");

    auto boundThreadsByNodeStr = thread_binding_information_as_string();
    if (boundThreadsByNodeStr.empty())
        return ss.str();

    ss << " with NUMA node thread binding: ";
    ss << boundThreadsByNodeStr;

    return ss.str();
}
}

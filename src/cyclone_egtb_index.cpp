/*
  cyclone_egtb_index.cpp -- Material parsing, 36 rank descriptors, position
  normalization and combinatorial ranking.

  Descriptor lookup tables are generated at runtime from the documented
  formulas (docs/cyclone_egtb_decoder_analysis.md 11.3) so they can be audited
  and diffed against the reference implementation.

  Coordinate convention: Pikafish uses rank 0 = red's back rank (FEN bottom
  row) and file 0 = left (a-file), square = rank*9+file. This matches the
  legacy queryer's compact-square tables, so no extra flip is needed except
  the documented black-side mirrorTB (top-bottom flip = Pikafish flip_rank)
  when mapping black pieces to the red compact tables. The canonical/mirror
  rank decision inside a descriptor uses mirrorLR (left-right flip).

  normalizeFlip (material flip or symmetric black-to-move) means: exchange
  red<->black roles and mirror every square top-bottom (mirrorTB), then the
  position maps onto the table's canonical orientation.
*/

#include "cyclone_egtb_index.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <functional>
#include <map>
#include <vector>

#include "position.h"
#include "types.h"

namespace Stockfish::CycloneEgtb {
namespace {

// Queryer piece type ids (docs 11.3.1).
constexpr uint8_t PT_K = 1, PT_R = 2, PT_N = 3, PT_C = 4;
constexpr uint8_t PT_A = 5, PT_B = 6, PT_P = 7;
// Black type ids are red + 8.

// Compact-square tables (red orientation). Index by boardSquare, value is the
// compact id (0..legalCount-1); -1 = illegal for that type.
constexpr int kKingSquares[] = {3, 4, 5, 12, 13, 14, 21, 22, 23};
constexpr int kAdvisorSquares[] = {3, 5, 13, 21, 23};
constexpr int kBishopSquares[] = {2, 6, 18, 22, 26, 38, 42};
// Pawn: ranks 3-4 odd files 27,29,... then ranks 5-9 all files 45..89.
constexpr int kPawnSquares[] = {
    27, 29, 31, 33, 35, 36, 38, 40, 42, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53,
    54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72,
    73, 74, 75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 89};

constexpr int kRookSquares[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
                                14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25,
                                26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37,
                                38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49,
                                50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61,
                                62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73,
                                74, 75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85,
                                86, 87, 88, 89};

// Pikafish helpers (types.h).
constexpr int rank_of_sq(int sq) { return sq / 9; }
constexpr int file_of_sq(int sq) { return sq % 9; }
constexpr int mirror_lr(int sq) { return rank_of_sq(sq) * 9 + (8 - file_of_sq(sq)); }
constexpr int mirror_tb(int sq) { return (9 - rank_of_sq(sq)) * 9 + file_of_sq(sq); }

// Compact id of a red piece type on a board square; -1 if illegal.
constexpr int compact_red_slow(uint8_t redType, int square, int* outCount) {
    if (square < 0 || square >= 90)
        return -1;
    switch (redType) {
        case PT_K: {
            if (outCount) *outCount = 9;
            for (int i = 0; i < 9; ++i)
                if (kKingSquares[i] == square) return i;
            return -1;
        }
        case PT_A: {
            if (outCount) *outCount = 5;
            for (int i = 0; i < 5; ++i)
                if (kAdvisorSquares[i] == square) return i;
            return -1;
        }
        case PT_B: {
            if (outCount) *outCount = 7;
            for (int i = 0; i < 7; ++i)
                if (kBishopSquares[i] == square) return i;
            return -1;
        }
        case PT_P: {
            if (outCount) *outCount = 55;
            for (int i = 0; i < 55; ++i)
                if (kPawnSquares[i] == square) return i;
            return -1;
        }
        default: {
            if (outCount) *outCount = 90;
            return square;
        }
    }
}

// Precomputed O(1) compact-square lookup:
//   kCompactSq[tableSideBlack][redPt][sq] -> compact id (0..89) or -1.
// Eliminates the 55-entry linear pawn scan on the probe hot path.
struct CompactLut {
    int8_t table[2][8][90]{};
    int    counts[8]{};

    constexpr CompactLut() {
        for (int pt = 0; pt < 8; ++pt) {
            int cnt = 0;
            compact_red_slow(uint8_t(pt), 0, &cnt);
            counts[pt] = cnt;
            const bool restricted = (pt == PT_K || pt == PT_A || pt == PT_B || pt == PT_P);
            for (int sq = 0; sq < 90; ++sq) {
                table[0][pt][sq] = int8_t(compact_red_slow(uint8_t(pt), sq, nullptr));
                const int bsq    = restricted ? mirror_tb(sq) : sq;
                table[1][pt][sq] = int8_t(compact_red_slow(uint8_t(pt), bsq, nullptr));
            }
        }
    }
};

constexpr CompactLut kCompactLut{};

int compact_red(uint8_t redType, int square, int* outCount) {
    if (outCount)
        *outCount = (redType < 8) ? kCompactLut.counts[redType] : 90;
    if (square < 0 || square >= 90 || redType >= 8)
        return -1;
    return kCompactLut.table[0][redType][square];
}

// Red-equivalent type of a black type id (black ids are red + 8).
uint8_t red_equivalent(uint8_t blackType) { return blackType - 8; }

// Legal board squares of a red piece type, ascending.
std::vector<int> red_legal_squares(uint8_t redType) {
    switch (redType) {
        case PT_K: return std::vector<int>(kKingSquares, kKingSquares + 9);
        case PT_A: return std::vector<int>(kAdvisorSquares, kAdvisorSquares + 5);
        case PT_B: return std::vector<int>(kBishopSquares, kBishopSquares + 7);
        case PT_P: return std::vector<int>(kPawnSquares, kPawnSquares + 55);
        default: return std::vector<int>(kRookSquares, kRookSquares + 90);
    }
}

// Descriptor id for a K+A+B combination (red group 0; black = +20).
uint8_t kab_descriptor_id(uint8_t advisors, uint8_t bishops) {
    static constexpr uint8_t table[3][3] = {
        {1, 3, 6},   // 0A 0B -> K; 0A1B -> K,B; 0A2B -> K,B,B
        {2, 5, 8},   // 1A0B; 1A1B; 1A2B
        {4, 7, 9}};  // 2A0B; 2A1B; 2A2B
    return table[advisors][bishops];
}

// Descriptor id for a single-type group (red R/N/C/P; black = +20).
uint8_t single_descriptor_id(int group, uint8_t count) {
    const bool black = group >= 6;
    const int  g     = black ? group - 5 : group;  // 1..4
    static constexpr uint8_t base[4][4] = {
        {0, 10, 14, 0},    // R: 1->10, 2->14
        {0, 11, 15, 0},    // N
        {0, 12, 16, 0},    // C
        {0, 13, 17, 18}};  // P: 1->13, 2->17, 3->18
    const uint8_t red = base[g - 1][count];
    if (red == 0)
        return 0;
    return black ? uint8_t(red + 20) : red;
}

// Descriptor specs for the 18 red descriptors (black = +20, types +8).
struct DescSpec {
    uint8_t id;
    uint8_t pieceType[5];
    uint8_t pieceCount;
};

constexpr DescSpec kRedSpecs[] = {
    {1, {PT_K}, 1},
    {2, {PT_K, PT_A}, 2},
    {3, {PT_K, PT_B}, 2},
    {4, {PT_K, PT_A, PT_A}, 3},
    {5, {PT_K, PT_A, PT_B}, 3},
    {6, {PT_K, PT_B, PT_B}, 3},
    {7, {PT_K, PT_A, PT_A, PT_B}, 4},
    {8, {PT_K, PT_A, PT_B, PT_B}, 4},
    {9, {PT_K, PT_A, PT_A, PT_B, PT_B}, 5},
    {10, {PT_R}, 1},
    {11, {PT_N}, 1},
    {12, {PT_C}, 1},
    {13, {PT_P}, 1},
    {14, {PT_R, PT_R}, 2},
    {15, {PT_N, PT_N}, 2},
    {16, {PT_C, PT_C}, 2},
    {17, {PT_P, PT_P}, 2},
    {18, {PT_P, PT_P, PT_P}, 3},
};

constexpr uint8_t kBlackOffset = 20;

// One enumerated combination during lookup construction.
struct Combo {
    std::vector<int>  squares;        // board squares in descriptor order
    std::vector<int>  runStart;       // run start index
    std::vector<int>  runLen;         // run lengths
    uint64_t          rawKey = 0;
    uint64_t          mirrorRawKey = 0;
    bool              canonical = false;
};

// Build all legal combinations of a descriptor and rank them.
void build_lookup(RankTables::GroupDesc& d) {
    const uint8_t n = d.pieceCount;

    // Split into runs of equal piece type.
    std::vector<int> runStart, runLen;
    for (uint8_t i = 0; i < n;) {
        const int start = i;
        while (i < n && d.pieceType[i] == d.pieceType[start])
            ++i;
        runStart.push_back(start);
        runLen.push_back(i - start);
    }
    const int numRuns = int(runStart.size());

    // Per-run legal board squares (ascending). Only black K/A/B/P (restricted
    // pieces) use mirrorTB of the red legal set; black R/N/C (unrestricted,
    // covering the whole board) use the board squares directly. Mirroring the
    // unrestricted set would change the sorted order of compact ids and thus
    // the rawKey/rank (docs 18.2 fix #2).
    auto black_needs_mirror = [](uint8_t pt) {
        const uint8_t redPt = red_equivalent(pt);
        return redPt == PT_K || redPt == PT_A || redPt == PT_B || redPt == PT_P;
    };
    std::vector<std::vector<int>> runSquares(numRuns);
    for (int r = 0; r < numRuns; ++r) {
        const uint8_t pt = d.pieceType[runStart[r]];
        if (pt >= 9 && black_needs_mirror(pt)) {
            // 黑方受限棋子（K/A/B/P）：红方合法格上下翻转
            for (int sq : red_legal_squares(red_equivalent(pt)))
                runSquares[r].push_back(mirror_tb(sq));
        } else if (pt >= 9) {
            // 黑方非受限棋子（R/N/C）：直接使用棋盘格（红方等价类型的合法格）
            runSquares[r] = red_legal_squares(red_equivalent(pt));
        } else {
            // 红方棋子：直接使用自身类型的合法格（red_equivalent 只对黑方有效！）
            runSquares[r] = red_legal_squares(pt);
        }
        std::sort(runSquares[r].begin(), runSquares[r].end());
    }

    // Compact id of piece i (position `idx` in descriptor order) on square.
    auto compact_id = [&](int idx, int square) -> int {
        const uint8_t pt = d.pieceType[idx];
        int           cnt = 0;
        if (pt >= 9) {
            // black compact: restricted pieces use red compact of mirrorTB;
            // unrestricted (R/N/C) use the board square directly.
            if (black_needs_mirror(pt))
                return compact_red(red_equivalent(pt), mirror_tb(square), &cnt);
            return compact_red(red_equivalent(pt), square, &cnt);
        }
        return compact_red(pt, square, &cnt);
    };

    std::vector<int> chosen(n);

    // Enumerate combinations: runs combined with the LAST run outermost.
    std::vector<Combo> combos;

    std::function<void(int)> rec = [&](int runPos) {
        if (runPos < 0) {
            // Leaf: reject configurations where two different runs occupy the
            // same board square (same-run squares are strictly ascending so
            // cannot collide).
            for (int i = 0; i < n; ++i)
                for (int j = i + 1; j < n; ++j)
                    if (chosen[i] == chosen[j])
                        return;

            Combo c;
            c.squares.assign(chosen.begin(), chosen.end());
            c.runStart = runStart;
            c.runLen = runLen;

            uint64_t key = 0;
            for (uint8_t i = 0; i < n; ++i) {
                const int id = compact_id(i, chosen[i]);
                key += uint64_t(id) * d.multiplier[i];
            }
            c.rawKey = key;

            // Mirror: mirrorLR every square, re-sort within each run, recompute
            // compact ids, then rawKey.
            std::vector<int> mir(n);
            std::vector<int> mrun(n);
            for (int r = 0; r < numRuns; ++r) {
                std::vector<int> m;
                for (int k = 0; k < runLen[r]; ++k)
                    m.push_back(mirror_lr(chosen[runStart[r] + k]));
                std::sort(m.begin(), m.end());
                for (int k = 0; k < runLen[r]; ++k)
                    mir[runStart[r] + k] = m[k];
            }
            uint64_t mkey = 0;
            for (uint8_t i = 0; i < n; ++i) {
                const int id = compact_id(i, mir[i]);
                mkey += uint64_t(id) * d.multiplier[i];
            }
            c.mirrorRawKey = mkey;

            // canonical = enumKey <= mirrorEnumKey, where enumKey compares runs
            // in reverse order, each run ascending (already sorted).
            c.canonical = true;
            bool decided = false;
            for (int r = numRuns - 1; r >= 0 && !decided; --r) {
                for (int k = 0; k < runLen[r] && !decided; ++k) {
                    const int a = chosen[runStart[r] + k];
                    const int b = mir[runStart[r] + k];
                    if (a != b) {
                        c.canonical = a < b;
                        decided = true;
                    }
                }
            }

            combos.push_back(std::move(c));
            return;
        }

        const int r = runPos;
        const int start = runStart[r];
        const int len = runLen[r];

        // choose len squares from runSquares[r], strictly ascending
        std::vector<int> combo;
        std::function<void(int, int)> pick = [&](int pos, int next) {
            if (pos == len) {
                for (int k = 0; k < len; ++k)
                    chosen[start + k] = combo[k];
                rec(runPos - 1);
                return;
            }
            for (int i = next; i < int(runSquares[r].size()); ++i) {
                const int sq = runSquares[r][i];
                combo.push_back(sq);
                pick(pos + 1, i + 1);
                combo.pop_back();
            }
        };
        pick(0, 0);
    };

    rec(numRuns - 1);

    // Sort: canonical segment first, then non-canonical; each segment in enum
    // order (reversed runs lexicographic).
    auto enumLess = [&](const Combo& a, const Combo& b) {
        for (int r = numRuns - 1; r >= 0; --r) {
            for (int k = 0; k < runLen[r]; ++k) {
                const int aa = a.squares[runStart[r] + k];
                const int bb = b.squares[runStart[r] + k];
                if (aa != bb)
                    return aa < bb;
            }
        }
        return false;
    };

    std::stable_sort(combos.begin(), combos.end(), [&](const Combo& a, const Combo& b) {
        if (a.canonical != b.canonical)
            return a.canonical > b.canonical;
        return enumLess(a, b);
    });

    d.validCount = uint16_t(combos.size());
    d.canonicalCount = 0;
    for (const auto& c : combos)
        if (c.canonical)
            ++d.canonicalCount;

    // Two-pass dense lookup fill (no temporary std::map heap nodes).
    // Pass 1 writes normal rank into low 16 bits; pass 2 packs mirror rank into
    // high 16 bits while preserving low 16 bits intact for subsequent lookups.
    d.lookup.assign(d.rawSpaceSize, kInvalidLookup);
    for (uint16_t i = 0; i < combos.size(); ++i)
        d.lookup[combos[i].rawKey] = uint32_t(i);
    for (const auto& c : combos) {
        const uint32_t normal = d.lookup[c.rawKey] & 0xFFFFu;
        const uint32_t mirror = d.lookup[c.mirrorRawKey] & 0xFFFFu;
        d.lookup[c.rawKey]    = normal | (mirror << 16);
    }
}

}  // namespace

// ---------------- material ----------------

std::optional<ParsedMaterial> parse_material_name(const std::string& baseName) {
    if (baseName.empty())
        return std::nullopt;
    const char first = static_cast<char>(std::toupper(static_cast<unsigned char>(baseName[0])));
    if (first != 'K')
        return std::nullopt;

    ParsedMaterial out;
    auto*          cur = &out.signature.red;

    int kCount = 0;
    for (char raw : baseName) {
        const char c = static_cast<char>(std::toupper(static_cast<unsigned char>(raw)));
        if (c != 'K' && c != 'A' && c != 'B' && c != 'N' && c != 'R' && c != 'C'
            && c != 'P')
            return std::nullopt;

        if (c == 'K') {
            ++kCount;
            if (kCount == 1)
                continue;
            if (kCount == 2) {
                cur = &out.signature.black;
                continue;
            }
            return std::nullopt;  // more than two K's is invalid
        }

        switch (c) {
            case 'A': ++cur->advisor; break;
            case 'B': ++cur->bishop; break;
            case 'N': ++cur->knight; break;
            case 'R': ++cur->rook; break;
            case 'C': ++cur->cannon; break;
            case 'P': ++cur->pawn; break;
        }
    }

    if (kCount != 2)
        return std::nullopt;

    const auto valid = [](const SideMaterial& s) {
        return s.advisor <= 2 && s.bishop <= 2 && s.knight <= 2 && s.rook <= 2
            && s.cannon <= 2 && s.pawn <= 3;
    };
    if (!valid(out.signature.red) || !valid(out.signature.black))
        return std::nullopt;

    out.symmetric = out.signature.red == out.signature.black;
    return out;
}

std::optional<MaterialSignature> material_of_position(const Position& pos, bool& materialFlip) {
    MaterialSignature sig;
    // Iterate the piece bitboards instead of scanning all 90 squares
    // (docs 19.22): only occupied squares are visited.
    for (Bitboard bb = pos.pieces(); bb;)
    {
        const Square s    = pop_lsb(bb);
        const Piece  pc   = pos.piece_on(s);
        const bool   isRed = color_of(pc) == WHITE;
        SideMaterial& side = isRed ? sig.red : sig.black;
        switch (type_of(pc)) {
            case KING: break;
            case ADVISOR: ++side.advisor; break;
            case BISHOP: ++side.bishop; break;
            case KNIGHT: ++side.knight; break;
            case ROOK: ++side.rook; break;
            case CANNON: ++side.cannon; break;
            case PAWN: ++side.pawn; break;
            default: return std::nullopt;
        }
    }
    const auto valid = [](const SideMaterial& s) {
        return s.advisor <= 2 && s.bishop <= 2 && s.knight <= 2 && s.rook <= 2
            && s.cannon <= 2 && s.pawn <= 3;
    };
    if (!valid(sig.red) || !valid(sig.black))
        return std::nullopt;

    // Return the position's own orientation; materialFlip is decided by the
    // caller when it resolves the signature against the catalog.
    materialFlip = false;
    return sig;
}

std::optional<TableRankConfig> build_rank_config(const MaterialSignature& sig) {
    TableRankConfig cfg;
    cfg.descriptorId[0] = kab_descriptor_id(sig.red.advisor, sig.red.bishop);
    // Black K+A+B group uses the black descriptor id range (red + 20).
    cfg.descriptorId[5] = uint8_t(kab_descriptor_id(sig.black.advisor, sig.black.bishop) + 20);
    cfg.descriptorId[1] = single_descriptor_id(1, sig.red.rook);
    cfg.descriptorId[2] = single_descriptor_id(2, sig.red.knight);
    cfg.descriptorId[3] = single_descriptor_id(3, sig.red.cannon);
    cfg.descriptorId[4] = single_descriptor_id(4, sig.red.pawn);
    cfg.descriptorId[6] = single_descriptor_id(6, sig.black.rook);
    cfg.descriptorId[7] = single_descriptor_id(7, sig.black.knight);
    cfg.descriptorId[8] = single_descriptor_id(8, sig.black.cannon);
    cfg.descriptorId[9] = single_descriptor_id(9, sig.black.pawn);

    const RankTables& rt = RankTables::instance();

    int     bestRatio = INT32_MAX;
    uint8_t pivot     = 0;
    uint8_t totalPcs  = 0;
    for (unsigned g = 0; g < 10; ++g) {
        const auto* d = rt.descriptor(cfg.descriptorId[g]);
        cfg.desc[g]   = d;
        if (!d)
            continue;
        cfg.activeGroups[cfg.activeGroupCount++] = uint8_t(g);
        totalPcs += d->pieceCount;
        const int ratio = int(d->canonicalCount) * 10000 / d->validCount;
        if (ratio < bestRatio) {
            bestRatio = ratio;
            pivot     = uint8_t(g);
        }
    }
    cfg.pivotGroup  = pivot;
    cfg.totalPieces = totalPcs;

    uint64_t count = 1;
    for (unsigned g = 0; g < 10; ++g) {
        const auto* d = cfg.desc[g];
        if (!d)
            continue;
        cfg.stride[g] = count;
        const uint64_t radix = (g == pivot) ? d->canonicalCount : d->validCount;
        if (radix != 0 && count > UINT64_MAX / radix)
            return std::nullopt;
        count *= radix;
    }
    cfg.logicalEntryCount = count;
    return cfg;
}

// ---------------- RankTables ----------------

const RankTables::GroupDesc* RankTables::descriptor(uint8_t id) const {
    if (id == 0 || id >= desc_.size() || !desc_[id])
        return nullptr;
    return &*desc_[id];
}

RankTables::RankTables() { build_descriptors(); }

void RankTables::build_descriptors() {
    for (const auto& spec : kRedSpecs) {
        GroupDesc& d = desc_[spec.id].emplace();
        d.id = spec.id;
        d.pieceCount = spec.pieceCount;
        std::fill(d.pieceType.begin(), d.pieceType.end(), 0);
        std::copy(spec.pieceType, spec.pieceType + spec.pieceCount, d.pieceType.begin());
        std::fill(d.multiplier.begin(), d.multiplier.end(), 0);

        std::vector<int> legalCount;
        for (uint8_t i = 0; i < d.pieceCount; ++i) {
            int cnt = 0;
            compact_red(d.pieceType[i], 0, &cnt);
            legalCount.push_back(cnt);
        }
        std::vector<int> multipliers(d.pieceCount);
        multipliers[0] = 1;
        for (uint8_t i = 1; i < d.pieceCount; ++i)
            multipliers[i] = multipliers[i - 1] * legalCount[i - 1];
        d.rawSpaceSize = uint32_t(multipliers[d.pieceCount - 1] * legalCount[d.pieceCount - 1]);
        for (uint8_t i = 0; i < d.pieceCount; ++i)
            d.multiplier[i] = uint16_t(multipliers[i]);

        build_lookup(d);
    }

    for (const auto& spec : kRedSpecs) {
        const uint8_t id = spec.id + kBlackOffset;
        GroupDesc& d = desc_[id].emplace();
        d.id = id;
        d.pieceCount = spec.pieceCount;
        std::fill(d.pieceType.begin(), d.pieceType.end(), 0);
        for (uint8_t i = 0; i < d.pieceCount; ++i)
            d.pieceType[i] = spec.pieceType[i] + 8;

        std::vector<int> legalCount;
        for (uint8_t i = 0; i < d.pieceCount; ++i) {
            // black legal squares = mirrorTB(red legal) -> same count
            legalCount.push_back(int(red_legal_squares(red_equivalent(d.pieceType[i])).size()));
        }
        std::vector<int> multipliers(d.pieceCount);
        multipliers[0] = 1;
        for (uint8_t i = 1; i < d.pieceCount; ++i)
            multipliers[i] = multipliers[i - 1] * legalCount[i - 1];
        d.rawSpaceSize = uint32_t(multipliers[d.pieceCount - 1] * legalCount[d.pieceCount - 1]);
        for (uint8_t i = 0; i < d.pieceCount; ++i)
            d.multiplier[i] = uint16_t(multipliers[i]);

        build_lookup(d);
    }
}

const RankTables& RankTables::instance() {
    static const RankTables instance;
    return instance;
}

void RankTables::init() { (void)instance(); }

// ---------------- locate ----------------

namespace {

struct CompactGroup {
    std::array<uint8_t, 6> square{};
    uint8_t                count = 0;

    bool push_back(uint8_t value) {
        if (count == square.size())
            return false;
        square[count++] = value;
        return true;
    }

    bool empty() const { return count == 0; }
    size_t size() const { return count; }
    uint8_t operator[](size_t i) const { return square[i]; }
};

uint32_t lookup_group(const RankTables::GroupDesc& d, const CompactGroup& compact) {
    if (compact.size() != d.pieceCount)
        return kInvalidLookup;
    uint64_t key = 0;
    for (size_t i = 0; i < compact.size(); ++i)
        key += uint64_t(compact[i]) * d.multiplier[i];
    if (key >= d.lookup.size())
        return kInvalidLookup;
    return d.lookup[key];
}

inline void sort_small_squares(int* sq, int n) {
    if (n == 2) {
        if (sq[0] > sq[1])
            std::swap(sq[0], sq[1]);
    } else if (n > 2) {
        for (int i = 1; i < n; ++i) {
            const int v = sq[i];
            int       j = i - 1;
            while (j >= 0 && sq[j] > v) {
                sq[j + 1] = sq[j];
                --j;
            }
            sq[j + 1] = v;
        }
    }
}

}  // namespace

std::optional<ProbeAddress> locate(const Position& pos, const TableRankConfig& cfg,
                                   bool materialFlip, bool symmetricMaterial) {
    if (cfg.totalPieces != 0 && popcount(pos.pieces()) != cfg.totalPieces)
        return std::nullopt;

    const RankTables& rt = RankTables::instance();

    ProbeAddress addr;
    addr.materialFlip = materialFlip;

    // Stream selection (docs 11.1): side to move, toggled when material flip;
    // fully symmetric material folds black-to-move into stream 0.
    addr.stream = pos.side_to_move() == WHITE ? 0 : 1;
    const bool normalizeFlip = materialFlip
                            || (symmetricMaterial && pos.side_to_move() == BLACK);
    if (materialFlip)
        addr.stream ^= 1;
    if (symmetricMaterial && pos.side_to_move() == BLACK)
        addr.stream = 0;

    // Collect active groups. When normalizeFlip, exchange red<->black roles and
    // mirror squares top-bottom (mirrorTB), mapping the position onto the
    // table's canonical orientation.
    //
    // CRITICAL INVARIANT: build_lookup() enumerates indistinguishable pieces in
    // each run in strictly ASCENDING order of their table-orientation board
    // squares (`sq = normalizeFlip ? mirror_tb(s) : s`), NOT compact ids.
    // Because mirror_tb reverses rank order, any multi-piece run spanning
    // different ranks reverses order when normalizeFlip is true (affecting BOTH
    // red and black groups, and both materialFlip and symmetric black-to-move).
    // We MUST sort the flipped board squares `sq` ascending per run BEFORE
    // mapping them to compact ids.
    std::array<CompactGroup, 10> compact;
    const uint8_t groupLoopCount = cfg.activeGroupCount > 0 ? cfg.activeGroupCount : 10;
    for (uint8_t idx = 0; idx < groupLoopCount; ++idx) {
        const int   tableGroup     = cfg.activeGroupCount > 0 ? cfg.activeGroups[idx] : idx;
        const bool  tableSideBlack = tableGroup >= 5;
        const int   sideIdx        = tableSideBlack ? 1 : 0;
        const Color posSide        = (tableSideBlack ^ normalizeFlip) ? BLACK : WHITE;
        const int   g              = tableSideBlack ? tableGroup - 5 : tableGroup;

        // Group 0 (and 5) is the mixed K+A+B group: three separate runs (K, A, B).
        if (g == 0) {
            static constexpr PieceType order[3] = {KING, ADVISOR, BISHOP};
            static constexpr uint8_t   rpt[3]   = {PT_K, PT_A, PT_B};
            for (int t = 0; t < 3; ++t) {
                Bitboard bb = pos.pieces(posSide, order[t]);
                if (!bb)
                    continue;
                int runSq[6];
                int runCnt = 0;
                while (bb) {
                    if (runCnt >= 6)
                        return std::nullopt;
                    const int s = int(pop_lsb(bb));
                    runSq[runCnt++] = normalizeFlip ? mirror_tb(s) : s;
                }
                if (normalizeFlip && runCnt >= 2)
                    sort_small_squares(runSq, runCnt);
                for (int i = 0; i < runCnt; ++i) {
                    const int8_t c = kCompactLut.table[sideIdx][rpt[t]][runSq[i]];
                    if (c < 0 || !compact[tableGroup].push_back(uint8_t(c)))
                        return std::nullopt;
                }
            }
            continue;
        }

        static constexpr PieceType map[5]   = {NO_PIECE_TYPE, ROOK, KNIGHT, CANNON, PAWN};
        static constexpr uint8_t   redPt[5] = {PT_K, PT_R, PT_N, PT_C, PT_P};
        Bitboard bb = pos.pieces(posSide, map[g]);
        int      runSq[6];
        int      runCnt = 0;
        while (bb) {
            if (runCnt >= 6)
                return std::nullopt;
            const int s = int(pop_lsb(bb));
            runSq[runCnt++] = normalizeFlip ? mirror_tb(s) : s;
        }
        if (normalizeFlip && runCnt >= 2)
            sort_small_squares(runSq, runCnt);
        const uint8_t pt = redPt[g];
        for (int i = 0; i < runCnt; ++i) {
            const int8_t c = kCompactLut.table[sideIdx][pt][runSq[i]];
            if (c < 0 || !compact[tableGroup].push_back(uint8_t(c)))
                return std::nullopt;
        }
    }

    // Pivot decides useMirror (docs 11.3.4): the pivot group's lookup rank
    // selects the global orientation.
    const auto* pd = cfg.desc[cfg.pivotGroup]
                       ? cfg.desc[cfg.pivotGroup]
                       : rt.descriptor(cfg.descriptorId[cfg.pivotGroup]);
    if (!pd)
        return std::nullopt;
    const uint32_t pivotPair = lookup_group(*pd, compact[cfg.pivotGroup]);
    if (pivotPair == kInvalidLookup)
        return std::nullopt;
    const uint16_t normalPivot = uint16_t(pivotPair);
    addr.useMirror = normalPivot >= pd->canonicalCount;

    // Global mixed-radix index using precomputed group strides (or fallback if
    // TableRankConfig was hand-initialized in a unit test).
    uint64_t index = 0;
    if (cfg.activeGroupCount > 0) {
        for (uint8_t idx = 0; idx < cfg.activeGroupCount; ++idx) {
            const unsigned g = cfg.activeGroups[idx];
            const auto*    d = cfg.desc[g];
            const uint32_t pair = (g == cfg.pivotGroup) ? pivotPair : lookup_group(*d, compact[g]);
            if (pair == kInvalidLookup)
                return std::nullopt;
            const uint32_t rank = addr.useMirror ? uint16_t(pair >> 16) : uint16_t(pair);
            index += uint64_t(rank) * cfg.stride[g];
        }
    } else {
        uint64_t stride = 1;
        for (unsigned g = 0; g < 10; ++g) {
            if (compact[g].empty())
                continue;
            const auto* d = rt.descriptor(cfg.descriptorId[g]);
            if (!d)
                return std::nullopt;
            const uint32_t pair = lookup_group(*d, compact[g]);
            if (pair == kInvalidLookup)
                return std::nullopt;
            const uint32_t rank = addr.useMirror ? uint16_t(pair >> 16) : uint16_t(pair);
            index += uint64_t(rank) * stride;
            stride *= (g == cfg.pivotGroup) ? d->canonicalCount : d->validCount;
        }
    }

    if (index >= cfg.logicalEntryCount)
        return std::nullopt;
    addr.index = index;
    return addr;
}

}  // namespace Stockfish::CycloneEgtb

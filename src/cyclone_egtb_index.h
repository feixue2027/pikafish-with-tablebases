/*
  cyclone_egtb_index.h -- Material parsing, the 36 rank descriptors, position
  normalization and combinatorial ranking for Cyclone lzdtc/lzdtm tables.

  The ranking formulas (see docs/cyclone_egtb_decoder_analysis.md section 11.3)
  are reproduced exactly:
    - 36 effective GroupDesc (red 1..18, black 21..38);
    - indistinguishable-piece combinations enumerated in ascending boardSquare
      order per run, runs combined with the LAST run outermost;
    - cross-run square-overlap exclusion;
    - left-right mirror with re-sorting inside each run;
    - canonical/non-canonical two-segment continuous ranking;
    - lookup[rawKey] = normalRank | (mirrorRank << 16);
    - pivot group selection by smallest canonicalCount*10000/validCount;
    - mixed-radix global index over the ten groups.

  This layer does not include LZMA or file-mapping headers.
*/

#ifndef CYCLONE_EGTB_INDEX_H_INCLUDED
#define CYCLONE_EGTB_INDEX_H_INCLUDED

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace Stockfish {

class Position;

namespace CycloneEgtb {

// Material counts of one side, per piece type.
struct SideMaterial {
    uint8_t advisor = 0;
    uint8_t bishop  = 0;
    uint8_t knight  = 0;
    uint8_t rook    = 0;
    uint8_t cannon  = 0;
    uint8_t pawn    = 0;

    bool operator==(const SideMaterial& o) const {
        return advisor == o.advisor && bishop == o.bishop && knight == o.knight
            && rook == o.rook && cannon == o.cannon && pawn == o.pawn;
    }
    bool operator!=(const SideMaterial& o) const { return !(*this == o); }

    friend bool operator<(const SideMaterial& a, const SideMaterial& b) {
        return std::tie(a.advisor, a.bishop, a.knight, a.rook, a.cannon, a.pawn)
             < std::tie(b.advisor, b.bishop, b.knight, b.rook, b.cannon, b.pawn);
    }
};

struct MaterialSignature {
    SideMaterial red;
    SideMaterial black;

    bool operator==(const MaterialSignature& o) const {
        return red == o.red && black == o.black;
    }
    bool operator!=(const MaterialSignature& o) const { return !(*this == o); }

    friend bool operator<(const MaterialSignature& a, const MaterialSignature& b) {
        if (a.red != b.red)
            return a.red < b.red;
        return a.black < b.black;
    }
};

// Parsed material description of one table file.
struct ParsedMaterial {
    MaterialSignature signature;
    bool              symmetric;  // red == black material
};

// Parse a table file name (e.g. "KPK", "KABNCRP") into a material signature.
// Returns nullopt on any invalid material string.
std::optional<ParsedMaterial> parse_material_name(const std::string& baseName);

// Canonicalize a material signature to min(sig, swapped(sig)).
inline MaterialSignature canonical_material(const MaterialSignature& sig,
                                            bool*                    flipped = nullptr) {
    const MaterialSignature swapped{sig.black, sig.red};
    if (swapped < sig) {
        if (flipped)
            *flipped = true;
        return swapped;
    }
    if (flipped)
        *flipped = false;
    return sig;
}

// Material signature of a live Position. materialFlip=true when the position
// is in the non-canonical (red<->black swapped) orientation.
std::optional<MaterialSignature> material_of_position(const Position& pos,
                                                      bool&           materialFlip);

// P3 (docs 19.24): pack a MaterialSignature into the 64-bit Cyclone material
// key layout used by StateInfo::cycloneMaterialKey and the catalog fast-reject
// index: 4 bits per piece type per side (red advisor..pawn at bits 0..23,
// black at 24..47). KING excluded. Returns 0 on empty.
inline uint64_t pack_material_key(const MaterialSignature& sig) {
    uint64_t key = 0;
    const auto put = [&](const SideMaterial& s, int base) {
        key |= uint64_t(s.advisor) << (base + 0);
        key |= uint64_t(s.bishop)  << (base + 4);
        key |= uint64_t(s.knight)  << (base + 8);
        key |= uint64_t(s.rook)    << (base + 12);
        key |= uint64_t(s.cannon)  << (base + 16);
        key |= uint64_t(s.pawn)    << (base + 20);
    };
    put(sig.red, 0);
    put(sig.black, 24);
    return key;
}

// P3: unpack a packed key back into a signature (used to build the catalog
// index entries from table file names).
inline MaterialSignature unpack_material_key(uint64_t key) {
    MaterialSignature sig;
    const auto get = [&](SideMaterial& s, int base) {
        s.advisor = uint8_t((key >> (base + 0)) & 0xF);
        s.bishop  = uint8_t((key >> (base + 4)) & 0xF);
        s.knight  = uint8_t((key >> (base + 8)) & 0xF);
        s.rook    = uint8_t((key >> (base + 12)) & 0xF);
        s.cannon  = uint8_t((key >> (base + 16)) & 0xF);
        s.pawn    = uint8_t((key >> (base + 20)) & 0xF);
    };
    get(sig.red, 0);
    get(sig.black, 24);
    return sig;
}

// One of the ten material groups after normalization.
struct GroupPieces {
    // Compact square ids, ascending per piece type run.
    std::vector<uint8_t> compact;
    uint8_t              descriptorId = 0;
};

// Full normalized piece collection: ten groups, group 0 = red K+A+B,
// 5 = black K+A+B.
struct NormalizedPieces {
    std::array<GroupPieces, 10> group;
};

// Address of one table entry.
struct ProbeAddress {
    uint8_t  stream = 0;       // 0 = side-to-move, 1 = other (after flips)
    uint64_t index  = 0;
    bool     materialFlip = false;
    bool     useMirror    = false;
};

// Sentinel in GroupDesc::lookup for unenumerated / colliding / unsorted keys.
constexpr uint32_t kInvalidLookup = 0xFFFFFFFFu;

// Runtime-generated group descriptors (36 effective). Immutable after init.
class RankTables {
   public:
    static void init();
    static const RankTables& instance();

    // Descriptor id 1..18 (red) / 21..38 (black); returns nullptr if invalid.
    struct GroupDesc {
        uint8_t                 id;
        uint8_t                 pieceCount;
        std::array<uint8_t, 6>  pieceType;   // queryer piece type ids
        uint16_t                validCount;
        uint16_t                canonicalCount;
        std::array<uint16_t, 6> multiplier;
        uint32_t                rawSpaceSize;
        std::vector<uint32_t>   lookup;      // size rawSpaceSize, empty = kInvalidLookup
    };

    const GroupDesc* descriptor(uint8_t id) const;

   private:
    RankTables();
    void build_descriptors();

    std::array<std::optional<GroupDesc>, 40> desc_;
};

// The pivot group, pre-bound descriptors, active group list and radix strides
// of a table, mirroring TableMeta.
struct TableRankConfig {
    uint8_t                                        pivotGroup        = 0;
    uint8_t                                        totalPieces       = 0;
    uint8_t                                        activeGroupCount  = 0;
    std::array<uint8_t, 10>                        activeGroups      = {};
    std::array<uint8_t, 10>                        descriptorId      = {};
    std::array<const RankTables::GroupDesc*, 10>   desc              = {};
    std::array<uint64_t, 10>                       stride            = {};
    uint64_t                                       logicalEntryCount = 0;
};

// Build the rank config (pivot, descriptor ids, logical entry count) for a
// canonical material signature.
std::optional<TableRankConfig> build_rank_config(const MaterialSignature& sig);

// Compute stream + global index for a position against one table's rank
// config. `materialFlip` and the symmetric-material rule select the stream.
std::optional<ProbeAddress> locate(const Position& pos,
                                   const TableRankConfig& cfg,
                                   bool materialFlip,
                                   bool symmetricMaterial);

}  // namespace CycloneEgtb
}  // namespace Stockfish

// std::hash for MaterialSignature so it can key unordered containers.
template <>
struct std::hash<Stockfish::CycloneEgtb::MaterialSignature> {
    size_t operator()(const Stockfish::CycloneEgtb::MaterialSignature& m) const noexcept {
        uint64_t h = 0;
        const auto mix = [&](uint64_t v) {
            h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        };
        const auto side = [&](const Stockfish::CycloneEgtb::SideMaterial& s) {
            mix(s.advisor); mix(s.bishop); mix(s.knight);
            mix(s.rook); mix(s.cannon); mix(s.pawn);
        };
        side(m.red);
        side(m.black);
        return size_t(h);
    }
};

#endif  // CYCLONE_EGTB_INDEX_H_INCLUDED

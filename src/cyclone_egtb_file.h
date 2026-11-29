/*
  cyclone_egtb_file.h -- Format layer for the legacy Cyclone Xiangqi
  lzdtc/lzdtm tablebase files.

  Layout (reverse engineered, see docs/cyclone_egtb_decoder_analysis.md):

    +0x00  uint32 magic                 DTC 0xB19122DE / DTM 0xC7B382A6
    +0x04  uint32 streamCountAndAux     streamCount = v & 3, headerAux = v >> 2
    +0x08  stream headers               absent: 2 bytes; active: 22 bytes
           block directories            u64 packed = (offset << 20) | recordBytes
           padding to 64 bytes
           compressed area 0            [raw LZMA1 payload][5-byte props]
           padding to 64 bytes
           compressed area 1
           padding to 64 bytes
           uint64 XXH64 checksum        seed 0x0000F0F0F0F0F0F0

  This layer:
    - memory-maps the file read-only (no full-file copy);
    - reads every field with explicit little-endian conversion;
    - validates all ranges with checked arithmetic;
    - exposes block records and single-block decompression into a
      caller-provided buffer;
    - is immutable after load and safe for concurrent reads.

  It knows nothing about Position, material names, streams selection or LRU.
*/

#ifndef CYCLONE_EGTB_FILE_H_INCLUDED
#define CYCLONE_EGTB_FILE_H_INCLUDED

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace Stockfish::CycloneEgtb {

enum class Mode : uint8_t { DTC, DTM, WDL };

enum class DecodeStatus : uint8_t {
    OK,
    NotLoaded,
    BadStream,
    BadBlock,
    LzmaError
};

// One compressed block record inside a stream.
struct BlockRecord {
    uint64_t relativeOffset;
    uint32_t recordBytes;    // compressed payload (+ 5-byte props for lzdtc/lzdtm)
    uint32_t unpackedBytes;  // exact decompressed byte count of this block
};

// Parsed header information of one side-to-move stream.
// Block directory records remain in the read-only memory mapping and are read
// on demand via MappedTableFile::block_record(), avoiding multi-megabyte heap
// allocations across large table sets.
struct StreamInfo {
    bool                 absent            = true;   // tag < 0
    bool                 dtcWideHigh       = false;  // lzdtc/lzdtm only
    // WDL (.lzw) only:
    uint8_t              wdlDirOffsetBytes = 4;      // directory entry offset width (4/6)
    uint8_t              wdlConstant       = 0xFF;   // constant stream code (0 draw 1 loss 2 win)
    std::vector<uint8_t> dictionary;                 // per-stream external LZ4 dictionary
    uint32_t             blockBytes        = 0;      // regular block unpacked bytes
    uint32_t             lastBlockBytes    = 0;      // last block unpacked bytes (0 = full)
    uint32_t             blockCount        = 0;      // number of compressed blocks
    uint64_t             compressedAreaBytes = 0;

    uint32_t unpacked_bytes(uint32_t blockId) const {
        if (blockId + 1 == blockCount && lastBlockBytes != 0)
            return lastBlockBytes;
        return blockBytes;
    }
};

struct LoadResult {
    bool         ok = false;
    std::string  error;
    std::shared_ptr<class MappedTableFile> file;
};

// 16-bit table entry interpreted for the side to move of the probed position.
struct EntryValue {
    int      state      = 1;   // 0 loss, 1 draw, 2 win (side-to-move view)
    uint16_t loop       = 0;   // DTC rule-loop (原始名 loop); DTM fixed 0
    uint16_t distanceCode = 0; // DTC conversion-distance (原始名 cov); DTM mate distance
};

class MappedTableFile {
   public:
    ~MappedTableFile();

    MappedTableFile(const MappedTableFile&)            = delete;
    MappedTableFile& operator=(const MappedTableFile&) = delete;

    static LoadResult open(const std::filesystem::path& path, Mode mode,
                           bool verifyChecksum);

    Mode mode() const { return mode_; }
    const std::filesystem::path& path() const { return path_; }

    uint32_t stream_count() const { return streamCount_; }
    bool     stream_absent(unsigned index) const {
        return index >= streamCount_ || streams_[index].absent;
    }
    const StreamInfo& stream(unsigned index) const { return streams_[index]; }

    // Read one block directory record on demand from the memory-mapped table.
    BlockRecord block_record(unsigned stream, uint32_t blockId) const;

    // Decompress one block into `output` (capacity in bytes). Fills exactly
    // block.unpackedBytes. Thread-safe (no mutable state).
    DecodeStatus decode_block(unsigned stream, uint32_t blockId,
                              uint8_t* output, size_t outputBytes) const;

    // Interpret a raw 16-bit word for the file's mode.
    EntryValue decode_word(unsigned stream, uint16_t word) const;

    // WDL (.lzw): read the 2-bit value at logical index (0..entries-1) of a
    // stream. Requires the block bytes to have been decoded by decode_block
    // first (the caller caches the decoded block).
    //   red stream:  2 = side-to-move win, 0/3 = non-win
    //   black stream: 1 = side-to-move win, 0/3 = non-win
    EntryValue decode_wdl_value(unsigned stream, const uint8_t* block,
                                size_t blockBytes, uint64_t index) const;

   private:
    MappedTableFile() = default;

    bool parse_header(bool verifyChecksum);
    void unmap();

    std::filesystem::path path_;
    Mode                  mode_  = Mode::DTC;
    uint32_t              magic_ = 0;
    uint32_t              streamCount_ = 0;
    uint32_t              headerAux_   = 0;

    StreamInfo streams_[2];
    uint32_t   blockCounts_[2] = {0, 0};

    // RAII mapping state.
    void* mapBase_   = nullptr;
    void* mapHandle_ = nullptr;  // Windows mapping handle; unused on POSIX
    size_t mapSize_  = 0;

    // Absolute file offset of each stream's directory and compressed data area.
    uint64_t dirBaseOffset_[2]  = {0, 0};
    uint64_t dataBaseOffset_[2] = {0, 0};
};

// Standalone XXH64 (standard algorithm, seed used by the generator).
uint64_t xxh64(const uint8_t* data, size_t length, uint64_t seed);

}  // namespace Stockfish::CycloneEgtb

#endif  // CYCLONE_EGTB_FILE_H_INCLUDED

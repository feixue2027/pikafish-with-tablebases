/*
  cyclone_egtb_file.cpp -- Format layer implementation.

  The compressed payload of a block record is raw LZMA1 without an end-of-stream
  marker; decoding must stop at the exact unpacked length from the stream
  header. The 5-byte LZMA properties are stored at the END of each record.
*/

#include "cyclone_egtb_file.h"

#include <cstdio>
#include <cstring>

#include "cyclone_egtb_lzma.h"

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#else
    #include <fcntl.h>
    #include <sys/mman.h>
    #include <sys/stat.h>
    #include <unistd.h>
#endif

namespace Stockfish::CycloneEgtb {
namespace {

constexpr uint32_t MagicDtc = 0xB19122DE;
constexpr uint32_t MagicDtm = 0xC7B382A6;
constexpr uint32_t MagicWdl = 0x7550918F;  // 审局库 .lzw
constexpr uint64_t CheckSeed = 0x0000F0F0F0F0F0F0;

uint32_t read_u32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16)
         | (uint32_t(p[3]) << 24);
}

uint64_t read_u64(const uint8_t* p) {
    return uint64_t(read_u32(p)) | (uint64_t(read_u32(p + 4)) << 32);
}

uint64_t align64(uint64_t v) { return (v + 63) & ~uint64_t(63); }

// Checked multiply: returns false on overflow.
bool checked_mul(uint64_t a, uint64_t b, uint64_t& out) {
    if (a != 0 && b > UINT64_MAX / a)
        return false;
    out = a * b;
    return true;
}

// raw LZ4 block with an optional per-stream external dictionary (docs 19.6).
//   token 高 4 位 = literal length；低 4 位 = match length - 4；
//   后续 16 位小端 = match offset；长度达到 15 时继续读取 0..255 扩展字节。
// 外部字典：匹配偏移最大 16 位，因此只使用字典末尾 65535 字节参与回溯；
// 一次匹配可能先复制字典尾部、再跨过块起点继续引用本块已产生的输出。
bool lz4_decompress_raw(const uint8_t* src, size_t srcBytes,
                        const uint8_t* dict, size_t dictBytes,
                        uint8_t* dst, size_t dstBytes) {
    const uint8_t* ip      = src;
    const uint8_t* ipEnd   = src + srcBytes;
    size_t         produced = 0;

    // 虚拟窗口 = [dict 末尾 min(dictBytes,65535) 字节] ++ [dst[0..produced)]
    const size_t dictTail = std::min(dictBytes, size_t(65535));
    const size_t dictBase = dictBytes - dictTail;

    auto extend_len = [&](size_t& len) -> bool {
        for (;;) {
            if (ip >= ipEnd)
                return false;
            const uint8_t e = *ip++;
            len += e;
            if (e != 255)
                break;
        }
        return true;
    };

    while (true) {
        if (ip >= ipEnd)
            return false;                    // 输入耗尽（raw 无 EOS 标记）
        const uint8_t token = *ip++;
        size_t litLen = token >> 4;
        if (litLen == 15 && !extend_len(litLen))
            return false;
        if (litLen > size_t(ipEnd - ip) || litLen > dstBytes - produced)
            return false;
        std::memcpy(dst + produced, ip, litLen);
        ip += litLen;
        produced += litLen;
        if (produced == dstBytes)
            return ip == ipEnd;              // 输出恰好完成，输入必须恰好结束

        if (ip + 2 > ipEnd)
            return false;
        const size_t offset = size_t(ip[0]) | (size_t(ip[1]) << 8);
        ip += 2;
        if (offset == 0)
            return false;
        size_t matchLen = (token & 0xF) + 4;
        if ((token & 0xF) == 15 && !extend_len(matchLen))
            return false;
        if (matchLen > dstBytes - produced)
            return false;

        // 匹配起点在虚拟窗口中的位置（可以为负 = offset 超出窗口 → 失败）
        const int64_t pos = int64_t(dictTail + produced) - int64_t(offset);
        if (pos < 0)
            return false;                    // 回溯超出字典范围

        uint8_t* out = dst + produced;
        size_t   rem = matchLen;

        if (size_t(pos) >= dictTail) {
            // Fast path: match lies entirely inside `dst`.
            const uint8_t* srcPtr = dst + (size_t(pos) - dictTail);
            if (offset >= rem) {
                std::memcpy(out, srcPtr, rem);
            } else if (offset == 1) {
                std::memset(out, *srcPtr, rem);
            } else if (offset >= 8) {
                while (rem >= 8) {
                    std::memcpy(out, srcPtr, 8);
                    out    += 8;
                    srcPtr += 8;
                    rem    -= 8;
                }
                if (rem > 0)
                    std::memcpy(out, srcPtr, rem);
            } else {
                for (size_t i = 0; i < rem; ++i)
                    out[i] = srcPtr[i];
            }
        } else {
            // Match starts in external dictionary and may cross into `dst`.
            const size_t fromDict = std::min(rem, dictTail - size_t(pos));
            std::memcpy(out, dict + dictBase + size_t(pos), fromDict);
            out += fromDict;
            rem -= fromDict;
            if (rem > 0) {
                const uint8_t* srcPtr = dst;
                if (size_t(out - srcPtr) >= rem) {
                    std::memcpy(out, srcPtr, rem);
                } else {
                    for (size_t i = 0; i < rem; ++i)
                        out[i] = srcPtr[i];
                }
            }
        }
        produced += matchLen;
        if (produced == dstBytes)
            return ip == ipEnd;              // 匹配后恰好填满输出
    }
}

}  // namespace

uint64_t xxh64(const uint8_t* data, size_t length, uint64_t seed) {
    constexpr uint64_t P1 = 0x9E3779B185EBCA87ULL;
    constexpr uint64_t P2 = 0xC2B2AE3D27D4EB4FULL;
    constexpr uint64_t P3 = 0x165667B19E3779F9ULL;
    constexpr uint64_t P4 = 0x85EBCA77C2B2AE63ULL;
    constexpr uint64_t P5 = 0x27D4EB2F165667C5ULL;

    auto rotl = [](uint64_t x, unsigned r) {
        return (x << r) | (x >> (64 - r));
    };
    auto round = [&](uint64_t acc, uint64_t input) {
        acc += input * P2;
        acc = rotl(acc, 31);
        acc *= P1;
        return acc;
    };
    auto merge = [&](uint64_t acc, uint64_t val) {
        val = round(0, val);
        acc ^= val;
        acc = acc * P1 + P4;
        return acc;
    };

    const uint8_t* p    = data;
    const uint8_t* bend = data + length;

    uint64_t h;
    if (length >= 32) {
        uint64_t v1 = seed + P1 + P2;
        uint64_t v2 = seed + P2;
        uint64_t v3 = seed + 0;
        uint64_t v4 = seed - P1;
        const uint8_t* limit = bend - 32;
        do {
            v1 = round(v1, read_u64(p));       p += 8;
            v2 = round(v2, read_u64(p));       p += 8;
            v3 = round(v3, read_u64(p));       p += 8;
            v4 = round(v4, read_u64(p));       p += 8;
        } while (p <= limit);
        h = rotl(v1, 1) + rotl(v2, 7) + rotl(v3, 12) + rotl(v4, 18);
        h = merge(h, v1);
        h = merge(h, v2);
        h = merge(h, v3);
        h = merge(h, v4);
    } else {
        h = seed + P5;
    }

    h += uint64_t(length);

    while (p + 8 <= bend) {
        h ^= round(0, read_u64(p));
        h = rotl(h, 27) * P1 + P4;
        p += 8;
    }
    if (p + 4 <= bend) {
        h ^= uint64_t(read_u32(p)) * P1;
        h = rotl(h, 23) * P2 + P3;
        p += 4;
    }
    while (p < bend) {
        h ^= uint64_t(*p) * P5;
        h = rotl(h, 11) * P1;
        ++p;
    }

    h ^= h >> 33;
    h *= P2;
    h ^= h >> 29;
    h *= P3;
    h ^= h >> 32;
    return h;
}

MappedTableFile::~MappedTableFile() { unmap(); }

void MappedTableFile::unmap() {
    if (mapBase_) {
#if defined(_WIN32)
        UnmapViewOfFile(mapBase_);
        if (mapHandle_)
            CloseHandle(mapHandle_);
#else
        ::munmap(mapBase_, mapSize_);
#endif
    }
    mapBase_   = nullptr;
    mapHandle_ = nullptr;
    mapSize_   = 0;
}

LoadResult MappedTableFile::open(const std::filesystem::path& path, Mode mode,
                                 bool verifyChecksum) {
    LoadResult result;

    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        result.error = "cannot stat: " + ec.message();
        return result;
    }
    if (size < 16) {  // 8-byte common header + 8-byte checksum
        result.error = "file too small";
        return result;
    }

    std::shared_ptr<MappedTableFile> table(new MappedTableFile());
    table->path_ = path;
    table->mode_ = mode;

#if defined(_WIN32)
    // FILE_FLAG_RANDOM_ACCESS disables OS sequential read-ahead on multi-GB
    // tablebase files whose combinatorial block accesses are strictly random.
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        result.error = "cannot open";
        return result;
    }
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    CloseHandle(file);
    if (!mapping) {
        result.error = "cannot map";
        return result;
    }
    void* base = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    if (!base) {
        CloseHandle(mapping);
        result.error = "cannot view";
        return result;
    }
    table->mapBase_   = base;
    table->mapHandle_ = mapping;
    table->mapSize_   = static_cast<size_t>(size);
#else
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        result.error = "cannot open";
        return result;
    }
    struct stat st;
    if (::fstat(fd, &st) != 0 || static_cast<uint64_t>(st.st_size) != size) {
        ::close(fd);
        result.error = "cannot stat";
        return result;
    }
    void* base = ::mmap(nullptr, static_cast<size_t>(size), PROT_READ, MAP_SHARED, fd, 0);
    ::close(fd);
    if (base == MAP_FAILED) {
        result.error = "cannot mmap";
        return result;
    }
    #if defined(MADV_RANDOM)
    ::madvise(base, static_cast<size_t>(size), MADV_RANDOM);
    #elif defined(POSIX_MADV_RANDOM)
    ::posix_madvise(base, static_cast<size_t>(size), POSIX_MADV_RANDOM);
    #endif
    table->mapBase_ = base;
    table->mapSize_ = static_cast<size_t>(size);
#endif

    if (!table->parse_header(verifyChecksum)) {
        result.error = "bad header";
        table->unmap();
        return result;
    }

    result.ok   = true;
    result.file = std::move(table);
    return result;
}

bool MappedTableFile::parse_header(bool verifyChecksum) {
    const uint8_t* base = static_cast<const uint8_t*>(mapBase_);
    const uint64_t size = mapSize_;

    // 1. File must hold common header + final checksum.
    if (size < 16) {
        return false;
    }

    magic_ = read_u32(base);
    const uint32_t expected = mode_ == Mode::DTC    ? MagicDtc
                            : mode_ == Mode::DTM    ? MagicDtm
                            : MagicWdl;
    if (magic_ != expected) {
        return false;
    }

    const uint32_t h = read_u32(base + 4);
    streamCount_ = h & 3;
    headerAux_   = h >> 2;
    if (streamCount_ != 1 && streamCount_ != 2) {
        return false;
    }

    const uint8_t* p = base + 8;
    const bool isWdl = mode_ == Mode::WDL;

    // Phase 1: all stream headers come first.
    //   lzdtc/lzdtm active: 22 bytes [tag][wide][last 4][blockBytes 4][count 4][area 8]
    //   lzw active:      20 bytes [tag][dirOffBytes][last 2][blockBytes 4][count 4][area 8]
    //   absent:           2 bytes [tag<0] (+ lzw: [code] constant WDL)
    for (unsigned s = 0; s < streamCount_; ++s) {
        StreamInfo& info = streams_[s];
        if (static_cast<uint64_t>(p - base) + 2 > size - 8) {  // absent header is 2 bytes
            return false;
        }
        const int8_t tag = static_cast<int8_t>(p[0]);
        if (tag < 0) {
            info.absent = true;
            if (isWdl) {
                // WDL constant stream: second byte encodes the result (0=Draw, 1=Loss, 2=Win; 3=reserved).
                const uint8_t code = p[1];
                if (code > 2)
                    return false;
                info.wdlConstant = code;
            }
            p += 2;
            continue;
        }
        const uint32_t hdrBytes = isWdl ? 20u : 22u;
        if (static_cast<uint64_t>(p - base) + hdrBytes > size - 8) {
            return false;
        }

        info.absent           = false;
        if (isWdl) {
            info.wdlDirOffsetBytes   = p[1];           // 4 or 6
            info.lastBlockBytes      = uint16_t(p[2]) | (uint16_t(p[3]) << 8);
            info.blockBytes          = read_u32(p + 4);
            const uint32_t blockCount = read_u32(p + 8);
            info.compressedAreaBytes = read_u64(p + 12);
            p += 20;

            if (info.wdlDirOffsetBytes != 4 && info.wdlDirOffsetBytes != 6)
                return false;
            if (info.blockBytes == 0)
                return false;
            if (info.lastBlockBytes != 0 && info.lastBlockBytes > info.blockBytes)
                return false;
            if (blockCount == 0)
                return false;
            info.blockCount = blockCount;
            blockCounts_[s] = blockCount;
        } else {
            info.dtcWideHigh         = p[1] != 0;
            info.lastBlockBytes      = read_u32(p + 2);
            info.blockBytes          = read_u32(p + 6);
            const uint32_t blockCount = read_u32(p + 10);
            info.compressedAreaBytes = read_u64(p + 14);
            p += 22;

            if (info.blockBytes == 0 || (info.blockBytes & 1))
                return false;
            if (info.lastBlockBytes != 0
                && (info.lastBlockBytes > info.blockBytes || (info.lastBlockBytes & 1)))
                return false;
            if (blockCount == 0)
                return false;
            info.blockCount = blockCount;
            blockCounts_[s] = blockCount;
        }
    }

    // Phase 1b (WDL only): per-stream external LZ4 dictionaries follow the
    // stream headers, in stream order (docs 19.4).
    if (isWdl) {
        for (unsigned s = 0; s < streamCount_; ++s) {
            StreamInfo& info = streams_[s];
            if (info.absent)
                continue;
            if (static_cast<uint64_t>(p - base) + 2 > size - 8)
                return false;
            const uint16_t dictBytes       = uint16_t(p[0]) | (uint16_t(p[1]) << 8);
            const uint64_t paddedDictBytes = uint64_t(dictBytes) + (dictBytes & 1u);
            p += 2;
            if (static_cast<uint64_t>(p - base) + paddedDictBytes > size - 8)
                return false;
            info.dictionary.assign(p, p + dictBytes);
            p += paddedDictBytes;
        }
    }

    // Phase 2: block directories, one per active stream, in stream order.
    // Validate every directory record in place without duplicating it into a
    // heap vector; decode_block() reads the single entry on demand from the
    // read-only memory mapping.
    for (unsigned s = 0; s < streamCount_; ++s) {
        StreamInfo& info = streams_[s];
        if (info.absent)
            continue;
        const uint32_t blockCount = blockCounts_[s];

        // 6-8. Directory bounds.
        const uint32_t entryBytes = isWdl ? 2u + info.wdlDirOffsetBytes : 8u;
        uint64_t dirBytes;
        if (!checked_mul(blockCount, entryBytes, dirBytes))
            return false;
        if (static_cast<uint64_t>(p - base) + dirBytes > size - 8) {
            return false;
        }

        dirBaseOffset_[s] = static_cast<uint64_t>(p - base);
        if (verifyChecksum) {
            const uint8_t* dir = p;
            for (uint32_t b = 0; b < blockCount; ++b) {
                uint64_t relOff;
                uint32_t recBytes;
                if (isWdl) {
                    const uint8_t* e = dir + uint64_t(b) * entryBytes;
                    recBytes = uint16_t(e[0]) | (uint16_t(e[1]) << 8);
                    if (info.wdlDirOffsetBytes == 4)
                        relOff = read_u32(e + 2);
                    else
                        relOff = uint64_t(read_u32(e + 2))
                               | (uint64_t(uint16_t(e[6]) | (uint16_t(e[7]) << 8)) << 32);
                    if (recBytes == 0)
                        return false;
                } else {
                    const uint64_t packed = read_u64(dir + uint64_t(b) * 8);
                    relOff = packed >> 20;
                    recBytes = uint32_t(packed & 0xFFFFF);
                    if (recBytes < 5) {
                        return false;
                    }
                }
                if (relOff > info.compressedAreaBytes
                    || recBytes > info.compressedAreaBytes - relOff) {
                    return false;
                }
            }
        }
        p += dirBytes;
    }

    // 9. Align to 64, verify data areas and checksum. The final stream does
    // NOT need trailing alignment: the generator pads the whole body to
    // (fileSize - 8) before appending the checksum.
    uint64_t cursor = align64(p - base);
    for (unsigned s = 0; s < streamCount_; ++s) {
        const StreamInfo& info = streams_[s];
        if (info.absent)
            continue;
        const bool last = (s + 1 == streamCount_);
        if (cursor > size - 8 || info.compressedAreaBytes > size - 8 - cursor) {
            return false;
        }
        dataBaseOffset_[s] = cursor;
        cursor += info.compressedAreaBytes;
        if (!last)
            cursor = align64(cursor);
    }
    if (cursor > size - 8) {
        return false;
    }

    if (verifyChecksum) {
        const uint64_t stored = read_u64(base + size - 8);
        const uint64_t calc   = xxh64(base, size - 8, CheckSeed);
        if (stored != calc) {
            return false;
        }
    }
    return true;
}

BlockRecord MappedTableFile::block_record(unsigned stream, uint32_t blockId) const {
    BlockRecord rec{};
    if (!mapBase_ || stream >= streamCount_)
        return rec;
    const StreamInfo& info = streams_[stream];
    if (info.absent || blockId >= info.blockCount)
        return rec;

    const uint8_t* base = static_cast<const uint8_t*>(mapBase_);
    if (mode_ == Mode::WDL) {
        const uint32_t entryBytes = 2u + info.wdlDirOffsetBytes;
        const uint8_t* e = base + dirBaseOffset_[stream] + uint64_t(blockId) * entryBytes;
        rec.recordBytes  = uint16_t(e[0]) | (uint16_t(e[1]) << 8);
        if (info.wdlDirOffsetBytes == 4)
            rec.relativeOffset = read_u32(e + 2);
        else
            rec.relativeOffset = uint64_t(read_u32(e + 2))
                               | (uint64_t(uint16_t(e[6]) | (uint16_t(e[7]) << 8)) << 32);
    } else {
        const uint64_t packed = read_u64(base + dirBaseOffset_[stream] + uint64_t(blockId) * 8);
        rec.relativeOffset = packed >> 20;
        rec.recordBytes    = uint32_t(packed & 0xFFFFF);
    }
    rec.unpackedBytes = info.unpacked_bytes(blockId);
    return rec;
}

DecodeStatus MappedTableFile::decode_block(unsigned stream, uint32_t blockId,
                                           uint8_t* output, size_t outputBytes) const {
    if (!mapBase_)
        return DecodeStatus::NotLoaded;
    if (stream >= streamCount_)
        return DecodeStatus::BadStream;
    const StreamInfo& info = streams_[stream];
    if (info.absent || blockId >= info.blockCount)
        return DecodeStatus::BadBlock;

    const BlockRecord rec = block_record(stream, blockId);
    const uint32_t    minRecBytes = (mode_ == Mode::WDL) ? 1u : 5u;
    if (rec.recordBytes < minRecBytes
        || rec.relativeOffset > info.compressedAreaBytes
        || rec.recordBytes > info.compressedAreaBytes - rec.relativeOffset
        || rec.unpackedBytes > outputBytes)
        return DecodeStatus::BadBlock;

    const uint8_t* base = static_cast<const uint8_t*>(mapBase_);

    const uint8_t* record = base + dataBaseOffset_[stream] + rec.relativeOffset;

    if (mode_ == Mode::WDL) {
        // .lzw: raw LZ4 block + per-stream external dictionary (docs 19.6).
        if (!lz4_decompress_raw(record, rec.recordBytes,
                                info.dictionary.data(), info.dictionary.size(),
                                output, rec.unpackedBytes))
            return DecodeStatus::LzmaError;
        return DecodeStatus::OK;
    }

    const uint8_t* props = record + rec.recordBytes - 5;
    if (!decode_raw_lzma1(props, record, rec.recordBytes - 5,
                          output, rec.unpackedBytes))
        return DecodeStatus::LzmaError;

    return DecodeStatus::OK;
}

EntryValue MappedTableFile::decode_word(unsigned stream, uint16_t word) const {
    EntryValue v;
    if (mode_ == Mode::DTC) {
        const bool wideHigh = (stream < streamCount_) && streams_[stream].dtcWideHigh;
        v.loop = word >> 10;
        v.distanceCode = word & 0x01FF;
        if (word & 0x0200) {
            if (wideHigh)
                v.loop += 0x40;
            else
                v.distanceCode += 0x200;
        }
        if (v.distanceCode == 0)
            v.state = 1;
        else
            v.state = ((~v.distanceCode) & 1) * 2;
    } else {
        v.distanceCode = word & 0x07FF;
        if (word == 0)
            v.state = 1;
        else
            v.state = (word >> 10) & 2;
    }
    return v;
}

EntryValue MappedTableFile::decode_wdl_value(unsigned /*stream*/, const uint8_t* block,
                                             size_t blockBytes,
                                             uint64_t index) const {
    // 审局库 .lzw：每位置 2 bit，字节低位在前打包（文档 19.7）。
    // 代码含义（行棋方视角，与常量流一致）：
    //   0 = Draw
    //   1 = Loss（行棋方负）
    //   2 = Win（行棋方胜）
    //   3 = 非法/保留（返回 state = -1 表示数据损坏，严禁伪装成 Draw）
    EntryValue v;
    v.loop         = 0;
    v.distanceCode = 0;

    const uint64_t bit = index * 2;
    if (bit + 1 >= blockBytes * 8) {
        v.state = -1;
        return v;
    }
    const uint8_t code = uint8_t((block[bit / 8] >> (bit % 8)) & 3);

    if (code == 2)
        v.state = 2;   // Win
    else if (code == 1)
        v.state = 0;   // Loss
    else if (code == 0)
        v.state = 1;   // Draw
    else
        v.state = -1;  // Reserved / corrupt
    return v;
}

}  // namespace Stockfish::CycloneEgtb

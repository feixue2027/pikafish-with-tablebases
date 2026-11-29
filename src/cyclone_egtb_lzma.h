/*
  cyclone_egtb_lzma.h -- Sole interface to the embedded LZMA SDK decoder.

  The decoder (lzma/LzmaDec.c, public domain by Igor Pavlov) is compiled in
  exactly one translation unit (cyclone_egtb_lzma.cpp). No other module may
  include the LZMA SDK headers.
*/

#ifndef CYCLONE_EGTB_LZMA_H_INCLUDED
#define CYCLONE_EGTB_LZMA_H_INCLUDED

#include <cstddef>
#include <cstdint>

namespace Stockfish::CycloneEgtb {

// Decode one raw LZMA1 stream. `props` is the 5-byte LZMA properties block
// (lc/lp/pb + dictionary size), as stored at the end of each Cyclone block
// record. The stream has no end-of-stream marker, so decoding must produce
// exactly `targetBytes` bytes. Returns false on any decode failure or on a
// length mismatch.
bool decode_raw_lzma1(const uint8_t props[5],
                      const uint8_t* source,
                      size_t         sourceBytes,
                      uint8_t*       target,
                      size_t         targetBytes);

}  // namespace Stockfish::CycloneEgtb

#endif  // CYCLONE_EGTB_LZMA_H_INCLUDED

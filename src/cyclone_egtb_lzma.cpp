/*
  cyclone_egtb_lzma.cpp -- Compilation unit for the embedded LZMA SDK decoder.

  LzmaDec.c is public-domain code by Igor Pavlov. It is included here only,
  so the engine build gets exactly one object file with the decoder and no
  other translation unit sees the SDK headers.
*/

#include "cyclone_egtb_lzma.h"

#include <cstdlib>
#include <string.h>

// Keep the embedded decoder private to this translation unit so no universal
// ISA slice can accidentally link against another slice's LZMA functions.
#define EXTERN_C_BEGIN
#define EXTERN_C_END
namespace {
#include "lzma/LzmaDec.c"
}  // namespace
#undef EXTERN_C_END
#undef EXTERN_C_BEGIN

namespace Stockfish::CycloneEgtb {
namespace {

void* sdk_alloc(ISzAllocPtr, size_t size) { return ::malloc(size); }
void  sdk_free(ISzAllocPtr, void* address) { ::free(address); }
const ISzAlloc sdkAlloc = {sdk_alloc, sdk_free};

// Thread-local reusable LZMA probability table: avoids per-block heap
// allocation/free of both the dictionary buffer and probability arrays, while
// decoding directly into the caller's target block buffer (zero memcpy).
struct ThreadLzmaDecoder {
    CLzmaDec dec;
    ThreadLzmaDecoder() { LzmaDec_Construct(&dec); }
    ~ThreadLzmaDecoder() {
        dec.dic        = nullptr;
        dec.dicBufSize = 0;
        LzmaDec_FreeProbs(&dec, &sdkAlloc);
    }
};

}  // namespace

bool decode_raw_lzma1(const uint8_t props[5],
                      const uint8_t* source,
                      size_t         sourceBytes,
                      uint8_t*       target,
                      size_t         targetBytes) {
    if (sourceBytes < RC_INIT_SIZE)
        return false;

    thread_local ThreadLzmaDecoder tls;
    CLzmaDec&                      decoder = tls.dec;

    // Reuses tls.dec.probs whenever numProbs matches (common across all blocks).
    if (LzmaDec_AllocateProbs(&decoder, props, 5, &sdkAlloc) != SZ_OK)
        return false;

    decoder.dic        = target;
    decoder.dicBufSize = targetBytes;
    LzmaDec_Init(&decoder);

    SizeT       srcLen = sourceBytes;
    ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
    const SRes  res    = LzmaDec_DecodeToDic(&decoder, targetBytes, source, &srcLen,
                                             LZMA_FINISH_ANY, &status);
    const SizeT outLen = decoder.dicPos;
    decoder.dic        = nullptr;
    decoder.dicBufSize = 0;

    return res == SZ_OK && outLen == targetBytes;
}

}  // namespace Stockfish::CycloneEgtb

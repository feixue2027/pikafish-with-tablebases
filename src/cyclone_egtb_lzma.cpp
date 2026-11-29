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

}  // namespace

bool decode_raw_lzma1(const uint8_t props[5],
                      const uint8_t* source,
                      size_t         sourceBytes,
                      uint8_t*       target,
                      size_t         targetBytes) {
    CLzmaDec decoder;
    LzmaDec_Construct(&decoder);

    if (LzmaDec_Allocate(&decoder, props, 5, &sdkAlloc) != SZ_OK)
        return false;

    LzmaDec_Init(&decoder);

    SizeT      srcLen = sourceBytes;
    SizeT      dstLen = targetBytes;
    ELzmaStatus status;
    const SRes res = LzmaDec_DecodeToBuf(&decoder, target, &dstLen, source,
                                         &srcLen, LZMA_FINISH_ANY, &status);

    LzmaDec_Free(&decoder, &sdkAlloc);

    return res == SZ_OK && dstLen == targetBytes;
}

}  // namespace Stockfish::CycloneEgtb

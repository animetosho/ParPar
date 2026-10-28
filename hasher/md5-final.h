#ifndef __MD5_FINAL
#define __MD5_FINAL

#include "../src/hedley.h"

void md5_final_block(void* state, const void *HEDLEY_RESTRICT data, uint64_t totalLength, uint64_t zeroPad);

#endif

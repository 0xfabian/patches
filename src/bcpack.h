#ifndef LOADER_BCPACK_H
#define LOADER_BCPACK_H
#include <stddef.h>
#include <stdint.h>
/* BC number: 1 through 7 (6 = BC6H). Returns 0 on success;
 * -1 unsupported mode/size, -2 malformed stream, -3 allocation failure,
 * -4 invalid codec tables. Destination is caller-owned staging memory. */
int bcpack_decode(uint8_t mode, const void *input, size_t input_size,
                  void *output, size_t output_size);
/* DirectStorage macro-unshuffle. Nonzero modes require disjoint buffers. */
int bcpack_swizzle(unsigned mode, const void *input, void *output, size_t size);
#endif

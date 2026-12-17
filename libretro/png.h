#ifndef ARQ_NDS_PNG_H
#define ARQ_NDS_PNG_H

#include <stdint.h>

// An 8-bit PNG (grey, grey with alpha, RGB, RGBA or palette, not interlaced) as 0xAARRGGBB words, width a
// row, which the caller frees; NULL if there's no such file, it's another kind, or it's larger than
// 4096 a side.
uint32_t* pngRead(const char* path, int* width, int* height);

#endif

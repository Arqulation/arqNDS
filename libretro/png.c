#include "png.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static uint8_t* readWhole(const char* path, size_t* size) {
	FILE* f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	uint8_t* data = NULL;
	long length = -1;
	if (fseek(f, 0, SEEK_END) == 0 && (length = ftell(f)) > 0 && length < (64 << 20) && fseek(f, 0, SEEK_SET) == 0) {
		data = malloc((size_t) length);
		if (data && fread(data, 1, (size_t) length, f) != (size_t) length) {
			free(data);
			data = NULL;
		}
	}
	fclose(f);
	*size = data ? (size_t) length : 0;
	return data;
}

static uint32_t be32(const uint8_t* p) {
	return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
}

uint32_t* pngRead(const char* path, int* width, int* height) {
	size_t size;
	uint8_t* file = readWhole(path, &size);
	static const uint8_t signature[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
	if (!file || size < 33 || memcmp(file, signature, 8)) {
		free(file);
		return NULL;
	}
	uint32_t w = 0, h = 0;
	int type = -1, channels = 0;
	uint32_t palette[256];
	for (int i = 0; i < 256; ++i) {
		palette[i] = 0xFF000000u;
	}
	uint8_t* packed = NULL;
	size_t packedSize = 0;
	bool ok = true;
	for (size_t at = 8; ok && at + 12 <= size;) {
		uint32_t const length = be32(&file[at]);
		const uint8_t* const kind = &file[at + 4];
		const uint8_t* const data = &file[at + 8];
		if (length > size - at - 12) {
			ok = false;
		} else if (!memcmp(kind, "IHDR", 4) && length >= 13) {
			w = be32(data);
			h = be32(data + 4);
			type = data[9];
			channels = type == 0 ? 1 : type == 2 ? 3 : type == 3 ? 1 : type == 4 ? 2 : type == 6 ? 4 : 0;
			ok = data[8] == 8 && channels && !data[12] && w && h && w <= 4096 && h <= 4096;
		} else if (!memcmp(kind, "PLTE", 4)) {
			for (uint32_t i = 0; i < length / 3 && i < 256; ++i) {
				palette[i] = 0xFF000000u | (uint32_t) data[i * 3] << 16 | (uint32_t) data[i * 3 + 1] << 8 | data[i * 3 + 2];
			}
		} else if (!memcmp(kind, "tRNS", 4) && type == 3) {
			for (uint32_t i = 0; i < length && i < 256; ++i) {
				palette[i] = (palette[i] & 0xFFFFFFu) | (uint32_t) data[i] << 24;
			}
		} else if (!memcmp(kind, "IDAT", 4)) {
			uint8_t* const grown = realloc(packed, packedSize + length);
			ok = grown != NULL;
			if (ok) {
				packed = grown;
				memcpy(packed + packedSize, data, length);
				packedSize += length;
			}
		} else if (!memcmp(kind, "IEND", 4)) {
			break;
		}
		at += 12 + (size_t) length;
	}
	free(file);
	size_t const stride = (size_t) w * (size_t) channels, rawSize = (stride + 1) * h;
	uint8_t* const raw = ok && packed && channels ? malloc(rawSize) : NULL;
	uLongf unpacked = rawSize;
	ok = raw && uncompress(raw, &unpacked, packed, packedSize) == Z_OK && unpacked == rawSize;
	free(packed);
	uint32_t* const pixels = ok ? malloc((size_t) w * h * sizeof(uint32_t)) : NULL;
	if (!pixels) {
		free(raw);
		return NULL;
	}
	// Each row's filter undone against the row above, already undone.
	for (uint32_t y = 0; y < h; ++y) {
		uint8_t* const row = raw + y * (stride + 1) + 1;
		const uint8_t* const above = y ? row - (stride + 1) : NULL;
		int const filter = row[-1];
		for (size_t x = 0; x < stride; ++x) {
			int const a = x >= (size_t) channels ? row[x - channels] : 0, b = above ? above[x] : 0;
			int const c = above && x >= (size_t) channels ? above[x - channels] : 0;
			int const p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
			int const paeth = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
			int const add = filter == 1 ? a : filter == 2 ? b : filter == 3 ? (a + b) / 2 : filter == 4 ? paeth : 0;
			row[x] = (uint8_t) (row[x] + add);
		}
		uint32_t* const to = pixels + (size_t) y * w;
		for (uint32_t x = 0; x < w; ++x) {
			const uint8_t* const p = &row[x * (size_t) channels];
			switch (type) {
			case 0:
				to[x] = 0xFF000000u | (uint32_t) p[0] * 0x010101u;
				break;
			case 2:
				to[x] = 0xFF000000u | (uint32_t) p[0] << 16 | (uint32_t) p[1] << 8 | p[2];
				break;
			case 3:
				to[x] = palette[p[0]];
				break;
			case 4:
				to[x] = (uint32_t) p[1] << 24 | (uint32_t) p[0] * 0x010101u;
				break;
			default:
				to[x] = (uint32_t) p[3] << 24 | (uint32_t) p[0] << 16 | (uint32_t) p[1] << 8 | p[2];
				break;
			}
		}
	}
	free(raw);
	*width = (int) w;
	*height = (int) h;
	return pixels;
}

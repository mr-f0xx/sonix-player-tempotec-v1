#include "src/system/decode/dsd.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FILE_SIZE 100

typedef struct {
	const unsigned char *data;
	size_t size;
	uint64_t position;
	bool allow_header_rewind;
	int rewinds;
} memory_source_t;

static size_t read_memory(void *opaque, void *out, size_t bytes) {
	memory_source_t *source = opaque;
	if (source->position >= source->size) return 0;
	size_t available = source->size - (size_t)source->position;
	if (bytes > available) bytes = available;
	memcpy(out, source->data + source->position, bytes);
	source->position += bytes;
	return bytes;
}

// The bridge can rewind during container detection only while the bytes remain
// in its initial retained header window; after open, the DSD data reader must
// move forward monotonically just like the production ring.
static bool seek_memory(void *opaque, uint64_t offset) {
	memory_source_t *source = opaque;
	if (offset < source->position) {
		if (!source->allow_header_rewind) return false;
		source->rewinds++;
	}
	if (offset > source->size) return false;
	source->position = offset;
	return true;
}

static void put32(unsigned char *p, uint32_t value) {
	p[0] = (unsigned char)value;
	p[1] = (unsigned char)(value >> 8);
	p[2] = (unsigned char)(value >> 16);
	p[3] = (unsigned char)(value >> 24);
}

static void put64(unsigned char *p, uint64_t value) {
	put32(p, (uint32_t)value);
	put32(p + 4, (uint32_t)(value >> 32));
}

static void make_dsf(unsigned char file[FILE_SIZE]) {
	memset(file, 0, FILE_SIZE);
	memcpy(file, "DSD ", 4);
	put64(file + 4, 28);
	put64(file + 12, FILE_SIZE);
	memcpy(file + 28, "fmt ", 4);
	put64(file + 32, 52);
	put32(file + 40, 1);  // version
	put32(file + 44, 0);  // format ID
	put32(file + 48, 2);  // stereo channel type
	put32(file + 52, 2);  // channels
	put32(file + 56, 2822400);
	put32(file + 60, 1);  // DSF least-significant-bit first
	put64(file + 64, 32); // bits per channel
	put32(file + 72, 4);  // block size per channel
	memcpy(file + 80, "data", 4);
	put64(file + 84, 20);
	file[92] = 0x01; file[93] = 0x02; file[94] = 0x03; file[95] = 0x04;
	file[96] = 0x08; file[97] = 0x10; file[98] = 0x20; file[99] = 0x40;
}

static void make_dff(unsigned char file[84]) {
	memset(file, 0, 84);
	memcpy(file, "FRM8", 4);
	file[11] = 72; // FRM8 payload length, including the form type
	memcpy(file + 12, "DSD ", 4);
	memcpy(file + 16, "PROP", 4);
	file[27] = 36; // SND properties: FS (16 bytes) + CHNL (14 bytes)
	memcpy(file + 28, "SND ", 4);
	memcpy(file + 32, "FS  ", 4);
	file[43] = 4;
	file[44] = 0x00; file[45] = 0x2b; file[46] = 0x11; file[47] = 0x00; // 2,822,400 Hz
	memcpy(file + 48, "CHNL", 4);
	file[59] = 2;
	file[60] = 0; file[61] = 2;
	memcpy(file + 64, "DSD ", 4);
	file[75] = 8;
	file[76] = 0x01; file[77] = 0x08; file[78] = 0x02; file[79] = 0x10;
	file[80] = 0x03; file[81] = 0x20; file[82] = 0x04; file[83] = 0x40;
}

static void verify_stream(const unsigned char *bytes, size_t size, bool expect_rewind, bool dsf) {
	memory_source_t source = {.data = bytes, .size = size, .allow_header_rewind = true};
	dsd_file_t *dsd = dsd_open_stream(&source, read_memory, seek_memory);
	assert(dsd);
	assert(dsd_multiple(dsd) == 64);
	assert(dsd_rate(dsd) == 2822400);
	assert(dsd_output_rate(dsd) == 176400);
	assert(dsd_total_frames(dsd) == 2);
	assert(source.rewinds == (expect_rewind ? 1 : 0));

	// Any backward seek after container parsing would be an HTTP range request
	// the bounded bridge cannot provide. Compare both marker and payload bytes
	// to prove container-specific bit order is preserved exactly.
	source.allow_header_rewind = false;
	int32_t frames[4] = {0};
	assert(dsd_read(dsd, 2, frames) == 2);
	const uint32_t expected[4] = {
		dsf ? 0x058040 : 0x050102, dsf ? 0x051008 : 0x050810,
		dsf ? 0xFAC020 : 0xFA0304, dsf ? 0xFA0402 : 0xFA2040,
	};
	for (int i = 0; i < 4; i++) assert(((uint32_t)frames[i] >> 8) == expected[i]);
	assert(dsd_read(dsd, 1, frames) == 0);
	assert(source.rewinds == (expect_rewind ? 1 : 0));
	dsd_close(dsd);
}

int main(void) {
	unsigned char dsf[FILE_SIZE];
	unsigned char dff[84];
	make_dsf(dsf);
	make_dff(dff);
	verify_stream(dsf, sizeof(dsf), false, true);
	verify_stream(dff, sizeof(dff), true, false);
	puts("PASS forward-only DSF/DFF stream parsing and bit-perfect DoP packing");
	return 0;
}

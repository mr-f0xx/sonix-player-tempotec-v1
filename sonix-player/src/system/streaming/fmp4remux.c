/*
 * fmp4remux.c — Convert fragmented MP4 (DASH) to progressive MP4
 *
 * YouTube serves audio-only streams as DASH in fragmented MP4 containers:
 * ftyp + moov (with empty sample tables and mvex) + [moof + mdat] pairs.
 * The device's MP4 decoder (mp4.c) only supports progressive MP4 where all
 * sample metadata lives in moov/trak/mdia/minf/stbl.
 *
 * This remuxer reads a fragmented MP4 and writes a progressive one:
 *   1. Copy ftyp as-is
 *   2. From moov: extract trak (with stsd, mdhd timescale, etc.)
 *   3. From each moof/traf/trun: collect sample sizes and durations
 *   4. Concatenate all mdat payloads into one
 *   5. Rebuild stbl with proper stts, stsz, stsc, stco
 *   6. Write: ftyp + new moov + single mdat
 *
 * Handles single-track audio (AAC-LC / Opus in MP4) as served by YouTube
 * DASH itags 140, 141, 249, 250, 251.
 */

#include <stdbool.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FMP4_MAX_SAMPLES 65536
#define FMP4_MAX_MOOF 256

// Big-endian helpers
static uint32_t r32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static uint16_t r16(const unsigned char *p) {
    return ((uint16_t)p[0] << 8) | (uint16_t)p[1];
}

static void w32(unsigned char *p, uint32_t v) {
    p[0] = (v >> 24) & 0xFF;
    p[1] = (v >> 16) & 0xFF;
    p[2] = (v >> 8) & 0xFF;
    p[3] = v & 0xFF;
}

static void w16(unsigned char *p, uint16_t v) {
    p[0] = (v >> 8) & 0xFF;
    p[1] = v & 0xFF;
}

typedef struct {
    uint32_t size;       // sample size in bytes
    uint32_t duration;   // in timescale units
} fmp4_sample_t;

typedef struct {
    // Raw moov content (everything inside the moov box, excluding the 8-byte header)
    unsigned char *moov_body;
    size_t moov_body_size;

    // Extracted from moov
    uint32_t timescale;           // from mdhd
    unsigned char *trak_body;     // raw trak box body (for rebuilding)
    size_t trak_body_size;
    unsigned char *mvhd_body;     // raw mvhd box body
    size_t mvhd_body_size;

    // Samples collected from all moof/trun
    fmp4_sample_t *samples;
    int sample_count;
    int sample_cap;

    // mdat data offsets in source file and sizes
    struct {
        uint64_t offset;  // offset in source file
        uint64_t size;    // size of mdat payload (excluding box header)
    } mdats[FMP4_MAX_MOOF];
    int mdat_count;
} fmp4_ctx_t;

static bool read_at(FILE *f, uint64_t offset, void *buf, size_t len) {
    if (fseek(f, (long)offset, SEEK_SET) != 0) return false;
    return fread(buf, 1, len, f) == len;
}

// Find a box of given type within [start, end) in the file.
// Returns the offset of the box header, or 0 if not found.
// Sets *box_size to the total box size and *body_offset to where the body starts.
static uint64_t find_box(FILE *f, uint64_t start, uint64_t end, uint32_t type,
                          uint64_t *box_size, uint64_t *body_offset) {
    uint64_t pos = start;
    unsigned char hdr[16];
    while (pos + 8 <= end) {
        if (!read_at(f, pos, hdr, 8)) return 0;
        uint64_t sz = r32(hdr);
        uint32_t tp = r32(hdr + 4);
        if (sz < 8) return 0;
        if (sz == 1) {
            // 64-bit extended size
            if (!read_at(f, pos + 8, hdr + 8, 8)) return 0;
            sz = ((uint64_t)r32(hdr + 8) << 32) | r32(hdr + 12);
            if (tp == type) {
                *box_size = sz;
                *body_offset = pos + 16;
                return pos;
            }
        } else {
            if (tp == type) {
                *box_size = sz;
                *body_offset = pos + 8;
                return pos;
            }
        }
        pos += sz;
    }
    return 0;
}

// Recursively find a box inside a container in memory
static const unsigned char *find_box_mem(const unsigned char *data, size_t len,
                                          uint32_t type, size_t *out_size) {
    size_t pos = 0;
    while (pos + 8 <= len) {
        uint32_t sz = r32(data + pos);
        uint32_t tp = r32(data + pos + 4);
        if (sz < 8 || pos + sz > len) break;
        if (tp == type) {
            *out_size = sz;
            return data + pos;
        }
        pos += sz;
    }
    return NULL;
}

static bool extract_moov_info(fmp4_ctx_t *ctx, FILE *f, uint64_t moov_body, uint64_t moov_end) {
    // Read the entire moov body into memory
    size_t moov_size = (size_t)(moov_end - moov_body);
    ctx->moov_body = malloc(moov_size);
    if (!ctx->moov_body || !read_at(f, moov_body, ctx->moov_body, moov_size)) return false;
    ctx->moov_body_size = moov_size;

    // Find mvhd
    size_t mvhd_sz = 0;
    const unsigned char *mvhd = find_box_mem(ctx->moov_body, moov_size,
                                              0x6D766864 /* mvhd */, &mvhd_sz);
    if (mvhd && mvhd_sz > 24) {
        const unsigned char *body = mvhd + 8; // skip box header
        // version 0: timescale at offset 12; version 1: at offset 20
        if (body[0] == 0) {
            ctx->timescale = r32(body + 12);
        } else {
            ctx->timescale = r32(body + 20);
        }
        ctx->mvhd_body = malloc(mvhd_sz);
        if (ctx->mvhd_body) memcpy(ctx->mvhd_body, mvhd, mvhd_sz);
        ctx->mvhd_body_size = mvhd_sz;
    }

    // Find trak
    size_t trak_sz = 0;
    const unsigned char *trak = find_box_mem(ctx->moov_body, moov_size,
                                              0x7472616B /* trak */, &trak_sz);
    if (!trak || trak_sz < 8) return false;
    ctx->trak_body = malloc(trak_sz);
    if (!ctx->trak_body) return false;
    memcpy(ctx->trak_body, trak, trak_sz);
    ctx->trak_body_size = trak_sz;

    // Extract timescale from trak/mdia/mdhd if not found in mvhd
    if (ctx->timescale == 0) {
        size_t mdia_sz = 0;
        const unsigned char *mdia = find_box_mem(trak + 8, trak_sz - 8,
                                                  0x6D646961 /* mdia */, &mdia_sz);
        if (mdia && mdia_sz > 8) {
            size_t mdhd_sz = 0;
            const unsigned char *mdhd = find_box_mem(mdia + 8, mdia_sz - 8,
                                                      0x6D646864 /* mdhd */, &mdhd_sz);
            if (mdhd && mdhd_sz > 24) {
                const unsigned char *mb = mdhd + 8;
                ctx->timescale = (mb[0] == 0) ? r32(mb + 12) : r32(mb + 20);
            }
        }
    }

    return ctx->timescale > 0;
}

static bool collect_trun_samples(fmp4_ctx_t *ctx, const unsigned char *traf, size_t traf_size,
                                  uint64_t mdat_data_offset) {
    // Find trun box(es) in traf
    size_t pos = 8; // skip traf box header
    while (pos + 8 <= traf_size) {
        uint32_t sz = r32(traf + pos);
        uint32_t tp = r32(traf + pos + 4);
        if (sz < 8 || pos + sz > traf_size) break;

        if (tp == 0x7472756E /* trun */) {
            const unsigned char *tb = traf + pos + 8; // trun body
            size_t body_len = sz - 8;
            if (body_len < 8) { pos += sz; continue; }

            uint8_t version = tb[0];
            uint32_t flags = ((uint32_t)tb[1] << 16) | ((uint32_t)tb[2] << 8) | tb[3];
            uint32_t sample_count = r32(tb + 4);
            size_t off = 8;

            // data-offset (optional)
            int32_t data_offset = 0;
            if (flags & 0x01) {
                if (off + 4 > body_len) break;
                data_offset = (int32_t)r32(tb + off);
                off += 4;
            }
            // first-sample-flags (optional)
            if (flags & 0x04) {
                if (off + 4 > body_len) break;
                off += 4;
            }

            bool has_duration = (flags & 0x100) != 0;
            bool has_size = (flags & 0x200) != 0;
            bool has_flags = (flags & 0x400) != 0;
            bool has_cto = (flags & 0x800) != 0;

            // Ensure we have room for all samples
            while (ctx->sample_count + (int)sample_count > ctx->sample_cap) {
                int new_cap = ctx->sample_cap ? ctx->sample_cap * 2 : 4096;
                if (new_cap > FMP4_MAX_SAMPLES) new_cap = FMP4_MAX_SAMPLES;
                fmp4_sample_t *ns = realloc(ctx->samples, new_cap * sizeof(*ns));
                if (!ns) return false;
                ctx->samples = ns;
                ctx->sample_cap = new_cap;
            }

            uint64_t sample_offset = mdat_data_offset + (uint64_t)data_offset;

            for (uint32_t i = 0; i < sample_count && ctx->sample_count < FMP4_MAX_SAMPLES; i++) {
                uint32_t dur = 0, ssz = 0;
                if (has_duration) {
                    if (off + 4 > body_len) break;
                    dur = r32(tb + off); off += 4;
                }
                if (has_size) {
                    if (off + 4 > body_len) break;
                    ssz = r32(tb + off); off += 4;
                }
                if (has_flags) {
                    if (off + 4 > body_len) break;
                    off += 4;
                }
                if (has_cto) {
                    if (off + 4 > body_len) break;
                    off += 4;
                }

                ctx->samples[ctx->sample_count].size = ssz;
                ctx->samples[ctx->sample_count].duration = dur;
                ctx->sample_count++;
            }
            (void)sample_offset; // offset tracking handled via mdat concatenation
        }
        pos += sz;
    }
    return true;
}

// Check if a file is a fragmented MP4 (has moof boxes)
static bool is_fragmented_mp4(FILE *f, uint64_t file_size) {
    uint64_t sz, body;
    return find_box(f, 0, file_size, 0x6D6F6F66 /* moof */, &sz, &body) != 0;
}

// Main remux function: converts fMP4 at `path` to progressive MP4 in-place.
// Returns true on success, false if the file is not fMP4 or remux failed.
bool fmp4_remux(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;

    fseek(f, 0, SEEK_END);
    uint64_t file_size = (uint64_t)ftell(f);
    if (file_size < 16) { fclose(f); return false; }

    if (!is_fragmented_mp4(f, file_size)) {
        fclose(f);
        return false; // Already progressive, nothing to do
    }

    fmp4_ctx_t ctx = {0};

    // Find and read ftyp
    uint64_t ftyp_sz, ftyp_body;
    uint64_t ftyp_off = find_box(f, 0, file_size, 0x66747970 /* ftyp */, &ftyp_sz, &ftyp_body);
    unsigned char *ftyp_data = NULL;
    if (ftyp_off) {
        ftyp_data = malloc((size_t)ftyp_sz);
        if (ftyp_data) read_at(f, ftyp_off, ftyp_data, (size_t)ftyp_sz);
    }

    // Find and parse moov
    uint64_t moov_sz, moov_body;
    uint64_t moov_off = find_box(f, 0, file_size, 0x6D6F6F76 /* moov */, &moov_sz, &moov_body);
    if (!moov_off || !extract_moov_info(&ctx, f, moov_body, moov_off + moov_sz)) {
        fprintf(stderr, "fmp4remux: cannot parse moov\n");
        goto fail;
    }

    // Collect all moof+mdat pairs
    {
        uint64_t pos = 0;
        unsigned char hdr[16];
        while (pos + 8 < file_size) {
            if (!read_at(f, pos, hdr, 8)) break;
            uint64_t sz = r32(hdr);
            uint32_t tp = r32(hdr + 4);
            int hdr_len = 8;
            if (sz == 1) {
                if (!read_at(f, pos + 8, hdr + 8, 8)) break;
                sz = ((uint64_t)r32(hdr + 8) << 32) | r32(hdr + 12);
                hdr_len = 16;
            }
            if (sz < 8 || pos + sz > file_size) break;

            if (tp == 0x6D6F6F66 /* moof */) {
                // Read moof body to find traf/trun
                size_t moof_body = (size_t)(sz - (uint64_t)hdr_len);
                unsigned char *moof_data = malloc(moof_body);
                if (moof_data && read_at(f, pos + (uint64_t)hdr_len, moof_data, moof_body)) {
                    // Find traf inside moof
                    size_t traf_sz = 0;
                    const unsigned char *traf = find_box_mem(moof_data, moof_body,
                                                              0x74726166 /* traf */, &traf_sz);
                    if (traf) {
                        // The next box after moof should be mdat
                        uint64_t mdat_pos = pos + sz;
                        if (mdat_pos + 8 <= file_size) {
                            unsigned char mhdr[16];
                            if (read_at(f, mdat_pos, mhdr, 8)) {
                                uint64_t msz = r32(mhdr);
                                uint32_t mtp = r32(mhdr + 4);
                                int mhdr_len = 8;
                                if (msz == 1) {
                                    read_at(f, mdat_pos + 8, mhdr + 8, 8);
                                    msz = ((uint64_t)r32(mhdr + 8) << 32) | r32(mhdr + 12);
                                    mhdr_len = 16;
                                }
                                if (mtp == 0x6D646174 /* mdat */ && ctx.mdat_count < FMP4_MAX_MOOF) {
                                    ctx.mdats[ctx.mdat_count].offset = mdat_pos + (uint64_t)mhdr_len;
                                    ctx.mdats[ctx.mdat_count].size = msz - (uint64_t)mhdr_len;
                                    ctx.mdat_count++;
                                    collect_trun_samples(&ctx, traf, traf_sz,
                                                         mdat_pos + (uint64_t)mhdr_len);
                                }
                            }
                        }
                    }
                }
                free(moof_data);
            }
            pos += sz;
        }
    }

    if (ctx.sample_count == 0 || ctx.mdat_count == 0) {
        fprintf(stderr, "fmp4remux: no samples or mdat found\n");
        goto fail;
    }

    fprintf(stderr, "fmp4remux: %d samples, %d fragments, timescale %u\n",
            ctx.sample_count, ctx.mdat_count, ctx.timescale);

    // Calculate total mdat size
    uint64_t total_mdat_data = 0;
    for (int i = 0; i < ctx.mdat_count; i++) {
        total_mdat_data += ctx.mdats[i].size;
    }

    // Build the new progressive MP4
    char tmp_path[540];
    snprintf(tmp_path, sizeof(tmp_path), "%s.remux", path);
    FILE *out = fopen(tmp_path, "wb");
    if (!out) goto fail;

    // 1. Write ftyp
    if (ftyp_data && ftyp_sz > 0) {
        fwrite(ftyp_data, 1, (size_t)ftyp_sz, out);
    } else {
        // Minimal ftyp: isom + iso2 + mp41
        unsigned char ftyp_min[] = {
            0,0,0,20, 'f','t','y','p',
            'i','s','o','m',
            0,0,2,0,
            'i','s','o','m'
        };
        fwrite(ftyp_min, 1, sizeof(ftyp_min), out);
    }

    // 2. Build and write new moov
    // We need to rebuild the trak's stbl with actual sample data.
    // Strategy: copy the original trak but replace stbl contents.

    // Build stts (time-to-sample): run-length encode durations
    // Count runs
    int stts_entries = 0;
    for (int i = 0; i < ctx.sample_count; i++) {
        if (i == 0 || ctx.samples[i].duration != ctx.samples[i-1].duration) {
            stts_entries++;
        }
    }
    size_t stts_size = 8 + 8 + (size_t)stts_entries * 8; // full_box header + entry_count + entries
    unsigned char *stts = calloc(1, stts_size);
    w32(stts, (uint32_t)stts_size);
    memcpy(stts + 4, "stts", 4);
    // version + flags = 0
    w32(stts + 8, 0);
    w32(stts + 12, (uint32_t)stts_entries);
    {
        int entry = 0;
        uint32_t count = 1;
        for (int i = 1; i <= ctx.sample_count; i++) {
            if (i == ctx.sample_count || ctx.samples[i].duration != ctx.samples[i-1].duration) {
                w32(stts + 16 + entry * 8, count);
                w32(stts + 16 + entry * 8 + 4, ctx.samples[i-1].duration);
                entry++;
                count = 1;
            } else {
                count++;
            }
        }
    }

    // Build stsz (sample sizes)
    size_t stsz_size = 12 + 8 + (size_t)ctx.sample_count * 4;
    unsigned char *stsz = calloc(1, stsz_size);
    w32(stsz, (uint32_t)stsz_size);
    memcpy(stsz + 4, "stsz", 4);
    w32(stsz + 8, 0); // version + flags
    w32(stsz + 12, 0); // sample_size (0 = variable)
    w32(stsz + 16, (uint32_t)ctx.sample_count);
    for (int i = 0; i < ctx.sample_count; i++) {
        w32(stsz + 20 + i * 4, ctx.samples[i].size);
    }

    // Build stsc (sample-to-chunk): all samples in one chunk
    size_t stsc_size = 8 + 8 + 12; // box + full_box_header + 1 entry
    unsigned char *stsc = calloc(1, stsc_size);
    w32(stsc, (uint32_t)stsc_size);
    memcpy(stsc + 4, "stsc", 4);
    w32(stsc + 8, 0); // version + flags
    w32(stsc + 12, 1); // entry count
    w32(stsc + 16, 1); // first_chunk
    w32(stsc + 20, (uint32_t)ctx.sample_count); // samples_per_chunk
    w32(stsc + 24, 1); // sample_description_index

    // Build stco (chunk offsets): one chunk, offset = ftyp_size + moov_size_placeholder + 8
    // We'll fix the offset after we know the moov size.
    size_t stco_size = 8 + 8 + 4;
    unsigned char *stco = calloc(1, stco_size);
    w32(stco, (uint32_t)stco_size);
    memcpy(stco + 4, "stco", 4);
    w32(stco + 8, 0); // version + flags
    w32(stco + 12, 1); // entry count
    // stco + 16: the chunk offset — filled in later

    // Build new stbl = stsd (from original) + stts + stsz + stsc + stco
    // Extract stsd from original trak
    unsigned char *stsd_data = NULL;
    size_t stsd_size = 0;
    {
        // Navigate trak → mdia → minf → stbl → stsd
        size_t mdia_sz = 0, minf_sz = 0, stbl_sz = 0;
        const unsigned char *mdia = find_box_mem(ctx.trak_body + 8, ctx.trak_body_size - 8,
                                                  0x6D646961, &mdia_sz);
        if (mdia) {
            const unsigned char *minf = find_box_mem(mdia + 8, mdia_sz - 8,
                                                      0x6D696E66, &minf_sz);
            if (minf) {
                const unsigned char *stbl = find_box_mem(minf + 8, minf_sz - 8,
                                                          0x7374626C, &stbl_sz);
                if (stbl) {
                    const unsigned char *stsd = find_box_mem(stbl + 8, stbl_sz - 8,
                                                              0x73747364, &stsd_size);
                    if (stsd) {
                        stsd_data = malloc(stsd_size);
                        if (stsd_data) memcpy(stsd_data, stsd, stsd_size);
                    }
                }
            }
        }
    }
    if (!stsd_data) {
        fprintf(stderr, "fmp4remux: cannot find stsd in original trak\n");
        fclose(out);
        goto fail;
    }

    // Build new stbl
    size_t new_stbl_size = 8 + stsd_size + stts_size + stsz_size + stsc_size + stco_size;
    unsigned char *new_stbl = calloc(1, new_stbl_size);
    w32(new_stbl, (uint32_t)new_stbl_size);
    memcpy(new_stbl + 4, "stbl", 4);
    size_t wp = 8;
    memcpy(new_stbl + wp, stsd_data, stsd_size); wp += stsd_size;
    memcpy(new_stbl + wp, stts, stts_size); wp += stts_size;
    memcpy(new_stbl + wp, stsz, stsz_size); wp += stsz_size;
    memcpy(new_stbl + wp, stsc, stsc_size); wp += stsc_size;
    memcpy(new_stbl + wp, stco, stco_size); wp += stco_size;

    // Rebuild trak: copy original but replace stbl
    // Find stbl position in original trak and splice
    size_t mdia_sz2 = 0, minf_sz2 = 0, stbl_sz2 = 0;
    const unsigned char *mdia2 = find_box_mem(ctx.trak_body + 8, ctx.trak_body_size - 8,
                                               0x6D646961, &mdia_sz2);
    size_t mdia_hdr = 8;
    size_t minf_hdr = 8;

    const unsigned char *minf2 = NULL;
    const unsigned char *stbl2 = NULL;
    if (mdia2) {
        minf2 = find_box_mem(mdia2 + 8, mdia_sz2 - 8, 0x6D696E66, &minf_sz2);
        if (minf2) {
            stbl2 = find_box_mem(minf2 + 8, minf_sz2 - 8, 0x7374626C, &stbl_sz2);
        }
    }

    // Build new trak by copying parts and replacing stbl
    size_t new_trak_size = ctx.trak_body_size - stbl_sz2 + new_stbl_size;
    unsigned char *new_trak = malloc(new_trak_size);
    if (!new_trak || !stbl2) {
        free(new_trak);
        fclose(out);
        goto fail;
    }

    // Copy everything before stbl
    size_t stbl_offset_in_trak = (size_t)(stbl2 - ctx.trak_body);
    memcpy(new_trak, ctx.trak_body, stbl_offset_in_trak);
    // Write new stbl
    memcpy(new_trak + stbl_offset_in_trak, new_stbl, new_stbl_size);
    // Copy everything after old stbl
    size_t after_stbl = stbl_offset_in_trak + stbl_sz2;
    size_t remaining = ctx.trak_body_size - after_stbl;
    if (remaining > 0) {
        memcpy(new_trak + stbl_offset_in_trak + new_stbl_size,
               ctx.trak_body + after_stbl, remaining);
    }
    // Fix trak box size
    w32(new_trak, (uint32_t)new_trak_size);

    // Fix minf box size (it grew by new_stbl_size - old_stbl_size)
    {
        size_t minf_off_in_trak = (size_t)(minf2 - ctx.trak_body);
        uint32_t old_minf_size = r32(new_trak + minf_off_in_trak);
        uint32_t new_minf_size = old_minf_size - (uint32_t)stbl_sz2 + (uint32_t)new_stbl_size;
        w32(new_trak + minf_off_in_trak, new_minf_size);
    }
    // Fix mdia box size
    {
        size_t mdia_off_in_trak = (size_t)(mdia2 - ctx.trak_body);
        uint32_t old_mdia_size = r32(new_trak + mdia_off_in_trak);
        uint32_t new_mdia_size = old_mdia_size - (uint32_t)stbl_sz2 + (uint32_t)new_stbl_size;
        w32(new_trak + mdia_off_in_trak, new_mdia_size);
    }

    // Build moov = mvhd + new_trak
    size_t moov_body_size = ctx.mvhd_body_size + new_trak_size;
    size_t total_moov_size = 8 + moov_body_size;

    // Now fix stco: chunk offset = ftyp_size + moov_size + 8 (mdat header)
    uint64_t ftyp_written = ftyp_data ? ftyp_sz : 20;
    uint64_t mdat_data_offset = ftyp_written + total_moov_size + 8;

    // Find stco in new_stbl and patch the offset
    {
        size_t off = 8; // skip stbl header
        while (off + 8 <= new_stbl_size) {
            uint32_t bsz = r32(new_stbl + off);
            uint32_t btp = r32(new_stbl + off + 4);
            if (btp == 0x7374636F /* stco */) {
                // offset is at off + 16 (box header 8 + full_box 4 + entry_count 4)
                w32(new_stbl + off + 16, (uint32_t)mdat_data_offset);
                break;
            }
            off += bsz;
        }
    }

    // Re-patch new_trak with fixed stbl
    memcpy(new_trak + stbl_offset_in_trak, new_stbl, new_stbl_size);

    // Write moov
    unsigned char moov_hdr[8];
    w32(moov_hdr, (uint32_t)total_moov_size);
    memcpy(moov_hdr + 4, "moov", 4);
    fwrite(moov_hdr, 1, 8, out);
    if (ctx.mvhd_body) fwrite(ctx.mvhd_body, 1, ctx.mvhd_body_size, out);
    fwrite(new_trak, 1, new_trak_size, out);

    // 3. Write mdat (all audio data concatenated)
    unsigned char mdat_hdr[8];
    uint64_t total_mdat = 8 + total_mdat_data;
    if (total_mdat > 0xFFFFFFFFULL) {
        // 64-bit mdat
        unsigned char mdat_hdr64[16];
        w32(mdat_hdr64, 1);
        memcpy(mdat_hdr64 + 4, "mdat", 4);
        w32(mdat_hdr64 + 8, (uint32_t)(total_mdat >> 32));
        w32(mdat_hdr64 + 12, (uint32_t)(total_mdat & 0xFFFFFFFF));
        fwrite(mdat_hdr64, 1, 16, out);
    } else {
        w32(mdat_hdr, (uint32_t)total_mdat);
        memcpy(mdat_hdr + 4, "mdat", 4);
        fwrite(mdat_hdr, 1, 8, out);
    }

    // Copy mdat data from source
    {
        unsigned char buf[8192];
        for (int i = 0; i < ctx.mdat_count; i++) {
            uint64_t left = ctx.mdats[i].size;
            fseek(f, (long)ctx.mdats[i].offset, SEEK_SET);
            while (left > 0) {
                size_t chunk = left > sizeof(buf) ? sizeof(buf) : (size_t)left;
                size_t got = fread(buf, 1, chunk, f);
                if (got == 0) break;
                fwrite(buf, 1, got, out);
                left -= got;
            }
        }
    }

    fclose(out);
    fclose(f);

    // Replace original with remuxed
    if (rename(tmp_path, path) != 0) {
        // FAT/exFAT: unlink first
        remove(path);
        if (rename(tmp_path, path) != 0) {
            remove(tmp_path);
            fprintf(stderr, "fmp4remux: cannot replace %s: %s\n", path, strerror(errno));
            goto fail_cleanup;
        }
    }

    fprintf(stderr, "fmp4remux: remuxed %d samples → progressive MP4 (%llu bytes mdat)\n",
            ctx.sample_count, (unsigned long long)total_mdat_data);

    // Cleanup
    free(ftyp_data);
    free(ctx.moov_body);
    free(ctx.trak_body);
    free(ctx.mvhd_body);
    free(ctx.samples);
    free(stsd_data);
    free(stts);
    free(stsz);
    free(stsc);
    free(stco);
    free(new_stbl);
    free(new_trak);
    return true;

fail:
    fclose(f);
fail_cleanup:
    free(ftyp_data);
    free(ctx.moov_body);
    free(ctx.trak_body);
    free(ctx.mvhd_body);
    free(ctx.samples);
    return false;
}

#include "streaming_mp4.h"
#include "streaming.h"

#include <string.h>
#include <stdio.h>

#include <esp_heap_caps.h>
#include <storage/storage.h>

#define TAG STREAMING_TAG

#define MP4_FOURCC(a, b, c, d)                                                       \
    (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

#define MP4_BOX_FTYP MP4_FOURCC('f', 't', 'y', 'p')
#define MP4_BOX_MOOV MP4_FOURCC('m', 'o', 'o', 'v')
#define MP4_BOX_MVHD MP4_FOURCC('m', 'v', 'h', 'd')
#define MP4_BOX_TRAK MP4_FOURCC('t', 'r', 'a', 'k')
#define MP4_BOX_TKHD MP4_FOURCC('t', 'k', 'h', 'd')
#define MP4_BOX_MDIA MP4_FOURCC('m', 'd', 'i', 'a')
#define MP4_BOX_MDHD MP4_FOURCC('m', 'd', 'h', 'd')
#define MP4_BOX_HDLR MP4_FOURCC('h', 'd', 'l', 'r')
#define MP4_BOX_MINF MP4_FOURCC('m', 'i', 'n', 'f')
#define MP4_BOX_STBL MP4_FOURCC('s', 't', 'b', 'l')
#define MP4_BOX_STSD MP4_FOURCC('s', 't', 's', 'd')
#define MP4_BOX_STTS MP4_FOURCC('s', 't', 't', 's')
#define MP4_BOX_STSC MP4_FOURCC('s', 't', 's', 'c')
#define MP4_BOX_STSZ MP4_FOURCC('s', 't', 's', 'z')
#define MP4_BOX_STCO MP4_FOURCC('s', 't', 'c', 'o')
#define MP4_BOX_CO64 MP4_FOURCC('c', 'o', '6', '4')
#define MP4_BOX_STSS MP4_FOURCC('s', 't', 's', 's')
#define MP4_BOX_ESDS MP4_FOURCC('e', 's', 'd', 's')
#define MP4_BOX_AVCC MP4_FOURCC('a', 'v', 'c', 'C')
#define MP4_FOURCC_SOUN MP4_FOURCC('s', 'o', 'u', 'n')
#define MP4_FOURCC_VIDE MP4_FOURCC('v', 'i', 'd', 'e')
#define MP4_FOURCC_MP4A MP4_FOURCC('m', 'p', '4', 'a')
#define MP4_FOURCC_MP3SP MP4_FOURCC('m', 'p', '3', ' ')
#define MP4_FOURCC_DOTMP3 MP4_FOURCC('.', 'm', 'p', '3')
#define MP4_FOURCC_AVC1 MP4_FOURCC('a', 'v', 'c', '1')
#define MP4_FOURCC_AVC3 MP4_FOURCC('a', 'v', 'c', '3')

#define MP4_HANDLER_NONE 0
#define MP4_HANDLER_AUDIO 1
#define MP4_HANDLER_VIDEO 2

struct StreamingMp4 {
    char path[STREAMING_PATH_MAX];
    Mp4Track audio;
    Mp4Track video;
    uint32_t duration_ms;
};

typedef struct {
    uint64_t start;
    uint64_t payload;
    uint64_t end;
    uint32_t type;
} Mp4Box;

static void mp4_set_reason(char* reason, size_t reason_size, const char* text) {
    if(reason && reason_size) snprintf(reason, reason_size, "%s", text);
}

static uint16_t mp4_be16(const uint8_t* p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t mp4_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t mp4_be64(const uint8_t* p) {
    uint64_t v = 0;
    for(int i = 0; i < 8; i++) v = (v << 8) | p[i];
    return v;
}

/* ------------------------------------------------------------------------- */
/* Small file reader                                                         */
/* ------------------------------------------------------------------------- */

static bool mp4_file_read_at(File* file, uint64_t off, void* buf, size_t len) {
    if(!file || len == 0) return len == 0;
    if(off > 0xFFFFFFFFu) return false;
    if(!storage_file_seek(file, (uint32_t)off, true)) return false;
    size_t got = 0;
    while(got < len) {
        size_t n = storage_file_read(file, (uint8_t*)buf + got, len - got);
        if(n == 0) return false;
        got += n;
    }
    return true;
}

static bool mp4_file_u32(File* file, uint64_t off, uint32_t* out) {
    uint8_t b[4];
    if(!mp4_file_read_at(file, off, b, sizeof(b))) return false;
    *out = mp4_be32(b);
    return true;
}

static bool mp4_file_u64(File* file, uint64_t off, uint64_t* out) {
    uint8_t b[8];
    if(!mp4_file_read_at(file, off, b, sizeof(b))) return false;
    *out = mp4_be64(b);
    return true;
}

static bool mp4_file_u16(File* file, uint64_t off, uint16_t* out) {
    uint8_t b[2];
    if(!mp4_file_read_at(file, off, b, sizeof(b))) return false;
    *out = mp4_be16(b);
    return true;
}

/* Read a box header at `off` with the enclosing box's end as limit. */
static bool mp4_box_read(File* file, uint64_t off, uint64_t limit, Mp4Box* box) {
    if(off + 8 > limit) return false;
    uint8_t hdr[16];
    if(!mp4_file_read_at(file, off, hdr, 8)) return false;

    uint64_t size = mp4_be32(hdr);
    uint32_t type = mp4_be32(hdr + 4);
    uint64_t payload = off + 8;

    if(size == 1) {
        if(off + 16 > limit) return false;
        if(!mp4_file_read_at(file, off + 8, hdr + 8, 8)) return false;
        size = mp4_be64(hdr + 8);
        payload = off + 16;
    } else if(size == 0) {
        size = limit - off;
    } else if(size < 8) {
        return false;
    }

    if(size > limit - off) size = limit - off;
    if(size < (payload - off)) return false;

    box->start = off;
    box->payload = payload;
    box->end = off + size;
    box->type = type;
    return box->end > off;
}

/* ------------------------------------------------------------------------- */
/* mp4 descriptor helper (esds objectTypeIndication)                          */
/* ------------------------------------------------------------------------- */

static bool mp4_esds_find_oti(const uint8_t* data, size_t len, uint8_t* oti) {
    size_t p = 0;
    while(p + 2 <= len) {
        uint8_t tag = data[p++];
        size_t size = 0;
        int n = 0;
        while(p < len && n < 4) {
            uint8_t b = data[p++];
            size = (size << 7) | (b & 0x7F);
            n++;
            if((b & 0x80) == 0) break;
        }
        (void)size;
        if(tag == 0x03) {
            /* ES_Descriptor: ES_ID(2) + flags(1) + optional fields, then
             * nested descriptors. */
            if(p + 3 > len) return false;
            uint8_t flags = data[p + 2];
            p += 3;
            if(flags & 0x80) {
                if(p + 2 > len) return false;
                p += 2;
            }
            if(flags & 0x40) {
                if(p + 1 > len) return false;
                size_t l = data[p];
                p += 1;
                if(p + l > len) return false;
                p += l;
            }
            if(flags & 0x20) {
                if(p + 2 > len) return false;
                p += 2;
            }
            continue;
        }
        if(tag == 0x04) {
            if(p >= len) return false;
            *oti = data[p];
            return true;
        }
        if(p + size > len) {
            if(p >= len) return false;
            break;
        }
        p += size;
    }
    return false;
}

/* ------------------------------------------------------------------------- */
/* Metadata parsing                                                          */
/* ------------------------------------------------------------------------- */

static void mp4_parse_avcc(File* file, const Mp4Box* box, Mp4Track* track) {
    uint64_t len64 = box->end - box->payload;
    if(len64 < 7 || len64 > 2048) return;
    size_t len = (size_t)len64;
    uint8_t buf[2048];
    if(!mp4_file_read_at(file, box->payload, buf, len)) return;

    uint8_t nal = (uint8_t)((buf[4] & 0x03) + 1);
    if(nal < 1 || nal > 4) return;
    track->nal_length_size = nal;

    size_t p = 6;
    uint8_t num_sps = buf[5] & 0x1F;
    for(uint8_t i = 0; i < num_sps && p + 2 <= len; i++) {
        uint16_t slen = mp4_be16(buf + p);
        p += 2;
        if(p + slen > len) break;
        if(track->sps_len == 0 && slen <= sizeof(track->sps)) {
            memcpy(track->sps, buf + p, slen);
            track->sps_len = slen;
        }
        p += slen;
    }
    if(p < len) {
        uint8_t num_pps = buf[p++];
        for(uint8_t i = 0; i < num_pps && p + 2 <= len; i++) {
            uint16_t plen = mp4_be16(buf + p);
            p += 2;
            if(p + plen > len) break;
            if(track->pps_len == 0 && plen <= sizeof(track->pps)) {
                memcpy(track->pps, buf + p, plen);
                track->pps_len = plen;
            }
            p += plen;
        }
    }
}

static void mp4_parse_stsd(
    File* file,
    const Mp4Box* box,
    Mp4Track* track,
    int handler) {
    uint32_t entry_count = 0;
    if(!mp4_file_u32(file, box->payload + 4, &entry_count)) return;
    if(entry_count == 0) return;

    uint64_t off = box->payload + 8;
    Mp4Box entry;
    if(!mp4_box_read(file, off, box->end, &entry)) return;
    track->present = true;

    if(handler == MP4_HANDLER_AUDIO) {
        if(entry.type == MP4_FOURCC_MP3SP || entry.type == MP4_FOURCC_DOTMP3) {
            track->codec = Mp4CodecMp3;
            return;
        }
        if(entry.type == MP4_FOURCC_MP4A) {
            /* mp4a sample entry: 28-byte header then child boxes (esds) */
            uint64_t child = entry.payload + 28;
            while(child + 8 <= entry.end) {
                Mp4Box c;
                if(!mp4_box_read(file, child, entry.end, &c)) break;
                if(c.type == MP4_BOX_ESDS) {
                    uint64_t len64 = c.end - c.payload;
                    if(len64 >= 5 && len64 <= 512) {
                        uint8_t data[512];
                        size_t len = (size_t)len64;
                        if(mp4_file_read_at(file, c.payload + 4, data, len - 4)) {
                            uint8_t oti = 0;
                            if(mp4_esds_find_oti(data, len - 4, &oti)) {
                                if(oti == 0x6B || oti == 0x69) {
                                    track->codec = Mp4CodecMp3;
                                } else if(
                                    oti == 0x40 || oti == 0x66 || oti == 0x67 || oti == 0x68) {
                                    track->codec = Mp4CodecAac;
                                } else {
                                    track->codec = Mp4CodecNone;
                                }
                            }
                        }
                    }
                    break;
                }
                child = c.end;
            }
            return;
        }
        track->codec = Mp4CodecNone;
    } else if(handler == MP4_HANDLER_VIDEO) {
        if(entry.type == MP4_FOURCC_AVC1 || entry.type == MP4_FOURCC_AVC3) {
            track->codec = Mp4CodecH264;
            /* VisualSampleEntry header is 78 bytes; width/height live at
             * offsets 24/26 inside it. */
            uint16_t w = 0, h = 0;
            if(mp4_file_u16(file, entry.payload + 24, &w) &&
               mp4_file_u16(file, entry.payload + 26, &h)) {
                track->width = w;
                track->height = h;
            }
            if(track->nal_length_size == 0) track->nal_length_size = 4;
            uint64_t child = entry.payload + 78;
            while(child + 8 <= entry.end) {
                Mp4Box c;
                if(!mp4_box_read(file, child, entry.end, &c)) break;
                if(c.type == MP4_BOX_AVCC) {
                    mp4_parse_avcc(file, &c, track);
                    break;
                }
                child = c.end;
            }
        } else {
            track->codec = Mp4CodecNone;
        }
    }
}

static void mp4_parse_stbl(
    File* file,
    const Mp4Box* box,
    Mp4Track* track,
    int handler) {
    uint64_t off = box->payload;
    while(off + 8 <= box->end) {
        Mp4Box child;
        if(!mp4_box_read(file, off, box->end, &child)) break;

        switch(child.type) {
        case MP4_BOX_STSD:
            mp4_parse_stsd(file, &child, track, handler);
            break;
        case MP4_BOX_STTS: {
            uint32_t count = 0;
            if(mp4_file_u32(file, child.payload + 4, &count)) {
                track->stts_offset = child.payload + 8;
                track->stts_count = count;
            }
            break;
        }
        case MP4_BOX_STSC: {
            uint32_t count = 0;
            if(mp4_file_u32(file, child.payload + 4, &count)) {
                track->stsc_offset = child.payload + 8;
                track->stsc_count = count;
            }
            break;
        }
        case MP4_BOX_STSZ: {
            uint32_t sample_size = 0, count = 0;
            if(mp4_file_u32(file, child.payload + 4, &sample_size) &&
               mp4_file_u32(file, child.payload + 8, &count)) {
                track->sample_size = sample_size;
                track->sample_count = count;
                track->stsz_offset = child.payload + 12;
            }
            break;
        }
        case MP4_BOX_STCO: {
            uint32_t count = 0;
            if(mp4_file_u32(file, child.payload + 4, &count)) {
                track->stco_offset = child.payload + 8;
                track->stco_count = count;
                track->co64 = false;
            }
            break;
        }
        case MP4_BOX_CO64: {
            uint32_t count = 0;
            if(mp4_file_u32(file, child.payload + 4, &count)) {
                track->stco_offset = child.payload + 8;
                track->stco_count = count;
                track->co64 = true;
            }
            break;
        }
        case MP4_BOX_STSS: {
            uint32_t count = 0;
            if(mp4_file_u32(file, child.payload + 4, &count)) {
                track->stss_offset = child.payload + 8;
                track->stss_count = count;
            }
            break;
        }
        default:
            break;
        }
        off = child.end;
    }
}

static void mp4_parse_minf(
    File* file,
    const Mp4Box* box,
    Mp4Track* track,
    int handler) {
    uint64_t off = box->payload;
    while(off + 8 <= box->end) {
        Mp4Box child;
        if(!mp4_box_read(file, off, box->end, &child)) break;
        if(child.type == MP4_BOX_STBL) {
            mp4_parse_stbl(file, &child, track, handler);
        }
        off = child.end;
    }
}

static void mp4_parse_mdia(
    File* file,
    const Mp4Box* box,
    Mp4Track* track,
    int* handler) {
    /* First pass: mdhd + hdlr (hdlr can precede or follow minf in odd
     * files, so do not rely on order for the handler type). */
    uint64_t off = box->payload;
    while(off + 8 <= box->end) {
        Mp4Box child;
        if(!mp4_box_read(file, off, box->end, &child)) break;
        if(child.type == MP4_BOX_MDHD) {
            uint8_t version = 0;
            if(mp4_file_read_at(file, child.payload, &version, 1)) {
                uint32_t timescale = 0;
                uint64_t duration = 0;
                if(version == 1) {
                    if(mp4_file_u32(file, child.payload + 20, &timescale) &&
                       mp4_file_u64(file, child.payload + 24, &duration)) {
                        track->timescale = timescale;
                        if(timescale) track->duration_ms = (uint32_t)((duration * 1000) / timescale);
                    }
                } else {
                    uint32_t dur32 = 0;
                    if(mp4_file_u32(file, child.payload + 12, &timescale) &&
                       mp4_file_u32(file, child.payload + 16, &dur32)) {
                        track->timescale = timescale;
                        if(timescale) track->duration_ms = (uint32_t)(((uint64_t)dur32 * 1000) / timescale);
                    }
                }
            }
        } else if(child.type == MP4_BOX_HDLR) {
            uint32_t htype = 0;
            if(mp4_file_u32(file, child.payload + 8, &htype)) {
                if(htype == MP4_FOURCC_SOUN) {
                    *handler = MP4_HANDLER_AUDIO;
                } else if(htype == MP4_FOURCC_VIDE) {
                    *handler = MP4_HANDLER_VIDEO;
                }
            }
        }
        off = child.end;
    }

    if(*handler == MP4_HANDLER_NONE) return;

    off = box->payload;
    while(off + 8 <= box->end) {
        Mp4Box child;
        if(!mp4_box_read(file, off, box->end, &child)) break;
        if(child.type == MP4_BOX_MINF) {
            mp4_parse_minf(file, &child, track, *handler);
        }
        off = child.end;
    }
}

/* Parse one trak box: tkhd display size + mdia handler / sample tables. */
static void mp4_parse_trak_full(
    File* file,
    const Mp4Box* box,
    Mp4Track* track,
    int* handler_out) {
    memset(track, 0, sizeof(*track));
    track->nal_length_size = 4;
    *handler_out = MP4_HANDLER_NONE;

    uint16_t tkhd_w = 0, tkhd_h = 0;
    uint64_t off = box->payload;
    while(off + 8 <= box->end) {
        Mp4Box child;
        if(!mp4_box_read(file, off, box->end, &child)) break;
        if(child.type == MP4_BOX_TKHD && child.end - child.payload >= 8) {
            uint64_t wh_off = child.end - 8;
            /* Width and height are 16.16 fixed at the end of tkhd; the
             * integer part is the first 16 bits of each dword. */
            mp4_file_u16(file, wh_off, &tkhd_w);
            mp4_file_u16(file, wh_off + 4, &tkhd_h);
        }
        off = child.end;
    }

    off = box->payload;
    while(off + 8 <= box->end) {
        Mp4Box child;
        if(!mp4_box_read(file, off, box->end, &child)) break;
        if(child.type == MP4_BOX_MDIA) {
            mp4_parse_mdia(file, &child, track, handler_out);
        }
        off = child.end;
    }

    if(*handler_out == MP4_HANDLER_VIDEO) {
        if(track->width == 0) track->width = tkhd_w;
        if(track->height == 0) track->height = tkhd_h;
    }
}

static void mp4_parse_mvhd(File* file, const Mp4Box* box, StreamingMp4* mp4) {
    uint8_t version = 0;
    if(!mp4_file_read_at(file, box->payload, &version, 1)) return;
    uint32_t timescale = 0;
    uint64_t duration = 0;
    if(version == 1) {
        if(!mp4_file_u32(file, box->payload + 20, &timescale)) return;
        if(!mp4_file_u64(file, box->payload + 24, &duration)) return;
    } else {
        uint32_t dur32 = 0;
        if(!mp4_file_u32(file, box->payload + 12, &timescale)) return;
        if(!mp4_file_u32(file, box->payload + 16, &dur32)) return;
        duration = dur32;
    }
    if(timescale == 0) return;
    uint32_t ms = (uint32_t)((duration * 1000) / timescale);
    if(ms > mp4->duration_ms) mp4->duration_ms = ms;
}

static void mp4_parse_moov(File* file, const Mp4Box* box, StreamingMp4* mp4) {
    uint64_t off = box->payload;
    while(off + 8 <= box->end) {
        Mp4Box child;
        if(!mp4_box_read(file, off, box->end, &child)) break;
        if(child.type == MP4_BOX_MVHD) {
            mp4_parse_mvhd(file, &child, mp4);
        } else if(child.type == MP4_BOX_TRAK) {
            Mp4Track track;
            int handler = MP4_HANDLER_NONE;
            mp4_parse_trak_full(file, &child, &track, &handler);
            if(handler == MP4_HANDLER_AUDIO && !mp4->audio.present) {
                mp4->audio = track;
                mp4->audio.present = true;
            } else if(handler == MP4_HANDLER_VIDEO && !mp4->video.present) {
                mp4->video = track;
                mp4->video.present = true;
                if(mp4->video.width == 0 || mp4->video.height == 0) {
                    mp4->video.width = track.width;
                    mp4->video.height = track.height;
                }
            }
        }
        off = child.end;
    }
}

/* Fill a missing duration from the stts table (walked once at open). */
static void mp4_finalize_duration(File* file, Mp4Track* track) {
    if(!track->present || track->duration_ms != 0 || track->timescale == 0) return;
    if(track->stts_count == 0) return;
    uint64_t ticks = 0;
    for(uint32_t i = 0; i < track->stts_count && i < 65536; i++) {
        uint32_t count = 0, delta = 0;
        if(!mp4_file_u32(file, track->stts_offset + (uint64_t)i * 8, &count)) break;
        if(!mp4_file_u32(file, track->stts_offset + (uint64_t)i * 8 + 4, &delta)) break;
        ticks += (uint64_t)count * delta;
        if(ticks > 0x7FFFFFFF) break;
    }
    track->duration_ms = (uint32_t)((ticks * 1000) / track->timescale);
}

/* ------------------------------------------------------------------------- */
/* Public open/close                                                         */
/* ------------------------------------------------------------------------- */

StreamingMp4* streaming_mp4_open(const char* path, char* reason, size_t reason_size) {
    if(!path) return NULL;

    const uint32_t pref_caps =
        heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0 ?
            (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) :
            (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    StreamingMp4* mp4 = heap_caps_calloc(1, sizeof(StreamingMp4), pref_caps);
    if(!mp4 && pref_caps != (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)) {
        mp4 = heap_caps_calloc(1, sizeof(StreamingMp4), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if(!mp4) {
        mp4_set_reason(reason, reason_size, "Not enough RAM");
        return NULL;
    }
    snprintf(mp4->path, sizeof(mp4->path), "%s", path);

    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    if(!storage_file_open(file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        storage_file_free(file);
        furi_record_close(RECORD_STORAGE);
        heap_caps_free(mp4);
        mp4_set_reason(reason, reason_size, "Cannot open file");
        return NULL;
    }

    uint64_t file_size = storage_file_size(file);
    uint64_t off = 0;
    bool found_moov = false;
    while(off + 8 <= file_size) {
        Mp4Box box;
        if(!mp4_box_read(file, off, file_size, &box)) break;
        if(box.type == MP4_BOX_MOOV) {
            mp4_parse_moov(file, &box, mp4);
            found_moov = true;
            break;
        }
        off = box.end;
    }

    mp4_finalize_duration(file, &mp4->audio);
    mp4_finalize_duration(file, &mp4->video);

    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);

    if(!found_moov || (!mp4->audio.present && !mp4->video.present)) {
        heap_caps_free(mp4);
        mp4_set_reason(reason, reason_size, "Not an MP4 video");
        return NULL;
    }

    if(mp4->duration_ms == 0) {
        if(mp4->video.present && mp4->video.duration_ms) {
            mp4->duration_ms = mp4->video.duration_ms;
        } else if(mp4->audio.present && mp4->audio.duration_ms) {
            mp4->duration_ms = mp4->audio.duration_ms;
        }
    }
    return mp4;
}

void streaming_mp4_close(StreamingMp4* mp4) {
    if(mp4) heap_caps_free(mp4);
}

const char* streaming_mp4_path(const StreamingMp4* mp4) {
    return mp4 ? mp4->path : "";
}

const Mp4Track* streaming_mp4_audio(const StreamingMp4* mp4) {
    return mp4 ? &mp4->audio : NULL;
}

const Mp4Track* streaming_mp4_video(const StreamingMp4* mp4) {
    return mp4 ? &mp4->video : NULL;
}

uint32_t streaming_mp4_duration_ms(const StreamingMp4* mp4) {
    return mp4 ? mp4->duration_ms : 0;
}

/* ------------------------------------------------------------------------- */
/* Reader                                                                    */
/* ------------------------------------------------------------------------- */

static bool reader_read_at(Mp4Reader* r, uint64_t off, void* buf, size_t len) {
    if(len == 0) return true;
    if(len <= sizeof(r->cache)) {
        if(r->cache_len > 0 && off >= r->cache_off && off + len <= r->cache_off + r->cache_len) {
            memcpy(buf, r->cache + (size_t)(off - r->cache_off), len);
            return true;
        }
        if(off > 0xFFFFFFFFu) return false;
        if(!storage_file_seek(r->file, (uint32_t)off, true)) {
            r->cache_len = 0;
            return false;
        }
        size_t got = storage_file_read(r->file, r->cache, sizeof(r->cache));
        if(got < len) {
            r->cache_len = 0;
            return false;
        }
        r->cache_off = off;
        r->cache_len = got;
        memcpy(buf, r->cache, len);
        return true;
    }
    return mp4_file_read_at(r->file, off, buf, len);
}

static bool reader_u32(Mp4Reader* r, uint64_t off, uint32_t* out) {
    uint8_t b[4];
    if(!reader_read_at(r, off, b, sizeof(b))) return false;
    *out = mp4_be32(b);
    return true;
}

static bool reader_u64(Mp4Reader* r, uint64_t off, uint64_t* out) {
    uint8_t b[8];
    if(!reader_read_at(r, off, b, sizeof(b))) return false;
    *out = mp4_be64(b);
    return true;
}

static bool reader_sample_size(Mp4Reader* r, uint32_t sample, uint32_t* out) {
    const Mp4Track* t = r->track;
    if(!t || sample >= t->sample_count) return false;
    if(t->sample_size != 0) {
        *out = t->sample_size;
        return true;
    }
    if(!reader_u32(r, t->stsz_offset + (uint64_t)sample * 4, out)) return false;
    return true;
}

static bool reader_chunk_offset(Mp4Reader* r, uint32_t chunk, uint64_t* out) {
    const Mp4Track* t = r->track;
    if(chunk == 0 || chunk > t->stco_count) return false;
    if(t->co64) {
        return reader_u64(r, t->stco_offset + (uint64_t)(chunk - 1) * 8, out);
    }
    uint32_t v = 0;
    if(!reader_u32(r, t->stco_offset + (uint64_t)(chunk - 1) * 4, &v)) return false;
    *out = v;
    return true;
}

/* Find the chunk that holds `sample` using the stsc mapping. */
static bool reader_map_chunk(
    Mp4Reader* r,
    uint32_t sample,
    uint32_t* chunk_out,
    uint32_t* chunk_base_out,
    uint32_t* chunk_samples_out,
    uint64_t* chunk_offset_out) {
    const Mp4Track* t = r->track;
    if(!t || t->stsc_count == 0 || t->stco_count == 0) return false;

    uint64_t sample_cursor = 0;
    uint32_t prev_first_chunk = 1;
    uint32_t prev_spc = 0;
    bool have_prev = false;

    for(uint32_t i = 0; i < t->stsc_count; i++) {
        uint32_t first_chunk = 0, samples_per_chunk = 0;
        if(!reader_u32(r, t->stsc_offset + (uint64_t)i * 12, &first_chunk)) return false;
        if(!reader_u32(r, t->stsc_offset + (uint64_t)i * 12 + 4, &samples_per_chunk)) return false;
        if(first_chunk == 0) first_chunk = 1;
        if(samples_per_chunk == 0) continue;

        if(have_prev && first_chunk > prev_first_chunk) {
            uint64_t chunks = (uint64_t)(first_chunk - prev_first_chunk);
            uint64_t range_samples = chunks * prev_spc;
            if((uint64_t)sample < sample_cursor + range_samples) {
                uint64_t rel = (uint64_t)sample - sample_cursor;
                uint32_t chunk = prev_first_chunk + (uint32_t)(rel / prev_spc);
                uint32_t base = (uint32_t)(sample - (rel % prev_spc));
                uint64_t chunk_off = 0;
                if(!reader_chunk_offset(r, chunk, &chunk_off)) return false;
                *chunk_out = chunk;
                *chunk_base_out = base;
                *chunk_samples_out = prev_spc;
                *chunk_offset_out = chunk_off;
                return true;
            }
            sample_cursor += range_samples;
        }
        prev_first_chunk = first_chunk;
        prev_spc = samples_per_chunk;
        have_prev = true;
    }

    if(have_prev && prev_first_chunk <= t->stco_count) {
        uint64_t chunks = (uint64_t)(t->stco_count + 1 - prev_first_chunk);
        uint64_t range_samples = chunks * prev_spc;
        if((uint64_t)sample < sample_cursor + range_samples) {
            uint64_t rel = (uint64_t)sample - sample_cursor;
            uint32_t chunk = prev_first_chunk + (uint32_t)(rel / prev_spc);
            uint32_t base = (uint32_t)(sample - (rel % prev_spc));
            uint64_t chunk_off = 0;
            if(!reader_chunk_offset(r, chunk, &chunk_off)) return false;
            *chunk_out = chunk;
            *chunk_base_out = base;
            *chunk_samples_out = prev_spc;
            *chunk_offset_out = chunk_off;
            return true;
        }
    }
    return false;
}

bool streaming_mp4_reader_init(Mp4Reader* reader, StreamingMp4* mp4, const Mp4Track* track) {
    if(!reader || !mp4 || !track) return false;
    memset(reader, 0, sizeof(*reader));
    reader->mp4 = mp4;
    reader->track = track;
    reader->storage = furi_record_open(RECORD_STORAGE);
    reader->file = storage_file_alloc(reader->storage);
    if(!storage_file_open(reader->file, mp4->path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        storage_file_free(reader->file);
        reader->file = NULL;
        furi_record_close(RECORD_STORAGE);
        reader->storage = NULL;
        return false;
    }
    reader->audio_sample = 0;
    reader->audio_offset = 0;
    reader->audio_eof = false;
    reader->chunk_valid = false;
    return true;
}

void streaming_mp4_reader_close(Mp4Reader* reader) {
    if(!reader) return;
    if(reader->file) {
        storage_file_close(reader->file);
        storage_file_free(reader->file);
        reader->file = NULL;
    }
    if(reader->storage) {
        furi_record_close(RECORD_STORAGE);
        reader->storage = NULL;
    }
    reader->cache_len = 0;
    reader->chunk_valid = false;
    reader->track = NULL;
    reader->mp4 = NULL;
}

bool streaming_mp4_reader_sample_info(
    Mp4Reader* reader,
    uint32_t sample,
    uint64_t* offset,
    uint32_t* size) {
    if(!reader || !reader->track || !reader->file) return false;
    const Mp4Track* t = reader->track;
    if(sample >= t->sample_count) return false;

    uint32_t target_size = 0;
    if(!reader_sample_size(reader, sample, &target_size)) return false;
    if(target_size == 0) return false;

    if(!reader->chunk_valid || sample < reader->chunk_base ||
       sample >= reader->chunk_base + reader->chunk_samples) {
        uint32_t chunk = 0, base = 0, spc = 0;
        uint64_t chunk_off = 0;
        if(!reader_map_chunk(reader, sample, &chunk, &base, &spc, &chunk_off)) {
            return false;
        }
        (void)chunk;
        if(spc == 0 || sample < base) return false;
        reader->chunk_valid = true;
        reader->chunk_base = base;
        reader->chunk_samples = spc;
        reader->chunk_offset = chunk_off;

        uint64_t next = chunk_off;
        if(t->sample_size != 0) {
            next += (uint64_t)(sample - base) * t->sample_size;
        } else {
            for(uint32_t s = base; s < sample; s++) {
                uint32_t sz = 0;
                if(!reader_sample_size(reader, s, &sz)) return false;
                next += sz;
            }
        }
        reader->seq_next_sample = sample;
        reader->seq_next_offset = next;
    }

    uint64_t sample_off = 0;
    if(sample == reader->seq_next_sample) {
        sample_off = reader->seq_next_offset;
    } else if(t->sample_size != 0) {
        sample_off =
            reader->chunk_offset + (uint64_t)(sample - reader->chunk_base) * t->sample_size;
    } else {
        sample_off = reader->chunk_offset;
        for(uint32_t s = reader->chunk_base; s < sample; s++) {
            uint32_t sz = 0;
            if(!reader_sample_size(reader, s, &sz)) return false;
            sample_off += sz;
        }
    }

    reader->seq_next_sample = sample + 1;
    reader->seq_next_offset = sample_off + target_size;
    if(offset) *offset = sample_off;
    if(size) *size = target_size;
    return true;
}

bool streaming_mp4_reader_read_at(
    Mp4Reader* reader,
    uint32_t sample,
    uint64_t sample_offset,
    void* buf,
    size_t len) {
    if(!reader || !reader->track || !reader->file || !buf) return false;
    uint64_t base = 0;
    uint32_t size = 0;
    if(!streaming_mp4_reader_sample_info(reader, sample, &base, &size)) return false;
    if(sample_offset >= size) return false;
    size_t avail = size - (size_t)sample_offset;
    if(len > avail) len = avail;
    if(len == 0) return true;
    if(base + sample_offset > 0xFFFFFFFFu) return false;
    if(!storage_file_seek(reader->file, (uint32_t)(base + sample_offset), true)) return false;
    size_t got = 0;
    while(got < len) {
        size_t n = storage_file_read(reader->file, (uint8_t*)buf + got, len - got);
        if(n == 0) return false;
        got += n;
    }
    return true;
}

uint32_t streaming_mp4_sample_time_ms(Mp4Reader* reader, uint32_t sample) {
    if(!reader || !reader->track) return 0;
    const Mp4Track* t = reader->track;
    if(t->timescale == 0 || t->stts_count == 0) return 0;
    uint64_t acc_samples = 0;
    uint64_t acc_ticks = 0;
    for(uint32_t i = 0; i < t->stts_count; i++) {
        uint32_t count = 0, delta = 0;
        if(!reader_u32(reader, t->stts_offset + (uint64_t)i * 8, &count)) break;
        if(!reader_u32(reader, t->stts_offset + (uint64_t)i * 8 + 4, &delta)) break;
        if((uint64_t)sample < acc_samples + count) {
            uint64_t ticks = acc_ticks + (uint64_t)(sample - acc_samples) * delta;
            return (uint32_t)((ticks * 1000) / t->timescale);
        }
        acc_samples += count;
        acc_ticks += (uint64_t)count * delta;
    }
    return t->duration_ms;
}

uint32_t streaming_mp4_sample_for_time_ms(Mp4Reader* reader, uint32_t ms) {
    if(!reader || !reader->track) return 0;
    const Mp4Track* t = reader->track;
    if(t->sample_count == 0) return 0;
    if(t->timescale == 0 || t->stts_count == 0) {
        if(t->duration_ms == 0) return 0;
        uint64_t s = (uint64_t)t->sample_count * ms / t->duration_ms;
        if(s >= t->sample_count) s = t->sample_count - 1;
        return (uint32_t)s;
    }
    uint64_t target_ticks = (uint64_t)ms * t->timescale / 1000;
    uint64_t acc_samples = 0;
    uint64_t acc_ticks = 0;
    for(uint32_t i = 0; i < t->stts_count; i++) {
        uint32_t count = 0, delta = 0;
        if(!reader_u32(reader, t->stts_offset + (uint64_t)i * 8, &count)) break;
        if(!reader_u32(reader, t->stts_offset + (uint64_t)i * 8 + 4, &delta)) break;
        if(delta == 0) {
            acc_samples += count;
            continue;
        }
        uint64_t entry_ticks = (uint64_t)count * delta;
        if(target_ticks < acc_ticks + entry_ticks) {
            uint64_t rel = target_ticks - acc_ticks;
            uint64_t s = acc_samples + rel / delta;
            if(s >= t->sample_count) s = t->sample_count - 1;
            return (uint32_t)s;
        }
        acc_ticks += entry_ticks;
        acc_samples += count;
    }
    return t->sample_count - 1;
}

uint32_t streaming_mp4_sync_sample_before(Mp4Reader* reader, uint32_t sample) {
    if(!reader || !reader->track) return 0;
    const Mp4Track* t = reader->track;
    if(t->stss_count == 0) return 0;
    uint32_t best = 0;
    bool found = false;
    for(uint32_t i = 0; i < t->stss_count && i < 65536; i++) {
        uint32_t sn = 0;
        if(!reader_u32(reader, t->stss_offset + (uint64_t)i * 4, &sn)) break;
        if(sn == 0) continue;
        if(sn - 1 <= sample) {
            best = sn - 1;
            found = true;
        } else {
            break;
        }
    }
    return found ? best : 0;
}

size_t streaming_mp4_audio_read(Mp4Reader* reader, void* buf, size_t len) {
    if(!reader || !reader->track || !buf || len == 0) return 0;
    const Mp4Track* t = reader->track;
    size_t copied = 0;
    uint8_t* out = buf;

    while(copied < len && !reader->audio_eof) {
        if(reader->audio_sample >= t->sample_count) {
            reader->audio_eof = true;
            break;
        }
        uint64_t off = 0;
        uint32_t size = 0;
        if(!streaming_mp4_reader_sample_info(reader, reader->audio_sample, &off, &size)) {
            reader->audio_eof = true;
            break;
        }
        if(reader->audio_offset >= size) {
            reader->audio_sample++;
            reader->audio_offset = 0;
            continue;
        }
        size_t chunk = size - reader->audio_offset;
        if(chunk > len - copied) chunk = len - copied;
        if(!streaming_mp4_reader_read_at(
               reader, reader->audio_sample, reader->audio_offset, out + copied, chunk)) {
            reader->audio_eof = true;
            break;
        }
        copied += chunk;
        reader->audio_offset += (uint32_t)chunk;
        if(reader->audio_offset >= size) {
            reader->audio_sample++;
            reader->audio_offset = 0;
        }
    }
    return copied;
}

bool streaming_mp4_audio_seek_ms(Mp4Reader* reader, uint32_t ms) {
    if(!reader || !reader->track) return false;
    reader->audio_sample = streaming_mp4_sample_for_time_ms(reader, ms);
    reader->audio_offset = 0;
    reader->audio_eof = false;
    reader->chunk_valid = false;
    return true;
}

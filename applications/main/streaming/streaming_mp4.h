#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include <storage/storage.h>

/* Minimal ISO BMFF / MP4 demuxer for local playback.
 *
 * Only the metadata that local playback needs is parsed (moov → mvhd, trak
 * → mdia/hdlr/tkhd/stbl sample tables, stsd sample entry, avcC SPS/PPS).
 * Sample tables are read on demand through a small cached reader, so a
 * long file never allocates a whole per-sample index and media payloads
 * are streamed in bounded chunks straight from the SD card. */

typedef enum {
    Mp4CodecNone = 0,
    Mp4CodecMp3, /* MP3 audio track (mp3/.mp3 or mp4a OTI 0x6B/0x69) */
    Mp4CodecAac, /* AAC audio track (mp4a) */
    Mp4CodecH264, /* H.264 video track (avc1/avc3) */
} Mp4Codec;

typedef struct {
    bool present;
    Mp4Codec codec;
    uint32_t timescale;
    uint32_t duration_ms;
    uint32_t sample_count;
    uint32_t sample_size; /* stsz fixed size; 0 means the size table is used */
    uint64_t stsz_offset; /* offset of the size entries when sample_size == 0 */
    uint64_t stsc_offset;
    uint32_t stsc_count;
    uint64_t stco_offset;
    uint32_t stco_count;
    bool co64;
    uint64_t stts_offset;
    uint32_t stts_count;
    uint64_t stss_offset;
    uint32_t stss_count;

    /* H.264 video */
    uint16_t width;
    uint16_t height;
    uint8_t nal_length_size; /* 1..4, from avcC */
    uint16_t sps_len;
    uint16_t pps_len;
    uint8_t sps[512];
    uint8_t pps[256];
} Mp4Track;

typedef struct StreamingMp4 StreamingMp4;

/* One reader owns its own File handle so audio and video workers can read
 * the same MP4 concurrently. Table lookups go through a 256-byte cache. */
typedef struct {
    StreamingMp4* mp4;
    Storage* storage;
    File* file;
    const Mp4Track* track;
    uint8_t cache[256];
    uint64_t cache_off;
    size_t cache_len;
    uint32_t audio_sample;
    uint32_t audio_offset;
    bool audio_eof;

    /* Sequential chunk cache: avoids walking stsc / summing sample sizes
     * for every sample of a long track. */
    bool chunk_valid;
    uint32_t chunk_base;
    uint32_t chunk_samples;
    uint64_t chunk_offset;
    uint32_t seq_next_sample;
    uint64_t seq_next_offset;
} Mp4Reader;

/* Parse the MP4 metadata (moov) and return a heap-allocated object. On
 * failure returns NULL and fills `reason` with a short explanation. */
StreamingMp4* streaming_mp4_open(const char* path, char* reason, size_t reason_size);
void streaming_mp4_close(StreamingMp4* mp4);

const char* streaming_mp4_path(const StreamingMp4* mp4);
const Mp4Track* streaming_mp4_audio(const StreamingMp4* mp4);
const Mp4Track* streaming_mp4_video(const StreamingMp4* mp4);
uint32_t streaming_mp4_duration_ms(const StreamingMp4* mp4);

/* Open/close a reader for one track (own File handle). */
bool streaming_mp4_reader_init(Mp4Reader* reader, StreamingMp4* mp4, const Mp4Track* track);
void streaming_mp4_reader_close(Mp4Reader* reader);

/* Map a sample index to its absolute file offset and byte size. */
bool streaming_mp4_reader_sample_info(
    Mp4Reader* reader,
    uint32_t sample,
    uint64_t* offset,
    uint32_t* size);

/* Read len bytes at sample_offset inside one sample (bounded read). */
bool streaming_mp4_reader_read_at(
    Mp4Reader* reader,
    uint32_t sample,
    uint64_t sample_offset,
    void* buf,
    size_t len);

/* Timestamp helpers using the track stts table. */
uint32_t streaming_mp4_sample_time_ms(Mp4Reader* reader, uint32_t sample);
uint32_t streaming_mp4_sample_for_time_ms(Mp4Reader* reader, uint32_t ms);
uint32_t streaming_mp4_sync_sample_before(Mp4Reader* reader, uint32_t sample);

/* Sequential audio-track source over the sample table (used by the Helix
 * decoder). Reads keep their cursor and stop at end of track. */
size_t streaming_mp4_audio_read(Mp4Reader* reader, void* buf, size_t len);
bool streaming_mp4_audio_seek_ms(Mp4Reader* reader, uint32_t ms);

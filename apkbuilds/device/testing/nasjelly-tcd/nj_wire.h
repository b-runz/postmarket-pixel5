/* SPDX-License-Identifier: MIT */
/*
 * nj_wire.h — nasjelly USB hardware-transcode appliance wire protocol (v1).
 *
 * DEVICE-SIDE hand-rolled implementation of the FROZEN v1 wire format defined by
 * the shared host crate `nasjelly-tc-proto` (nasjelly repo, proto/src/frame.rs,
 * codec.rs, seq.rs, flow.rs) and plan §4.2 / §11.3 D3.
 *
 * This MUST stay byte-for-byte compatible with the host crate. The constants and
 * encode/decode rules below are a direct transcription of that crate; do not
 * renumber types, change endianness, or touch HEADER_LEN/MAX_PAYLOAD without a
 * coordinated bump on BOTH sides (spec: "keep the wire format frozen at v1").
 *
 * == FRAME LAYOUT (v1) ==
 * All multi-byte integers are BIG-ENDIAN ("network order") on the wire.
 *
 *   off  size  field
 *   0    2     magic      = 0x4E 0x4A  ('N','J'  for  NasJelly)
 *   2    1     version    = 1
 *   3    1     type       (FrameType, see below)
 *   4    2     flags      (v1: MUST be 0; non-zero is rejected)
 *   6    4     seq        (per-direction monotonic u32, wraps mod 2^32)
 *   10   4     len        (payload length, <= MAX_PAYLOAD, BE)
 *   14   len   payload
 *
 * HEADER_LEN = 14 bytes. A single frame's payload is capped at MAX_PAYLOAD
 * (64 KiB); larger payloads are split across frames by the sender (§4.2). The
 * byte stream on a bulk endpoint is framed, but USB transfers are not — so a
 * receiver must reassemble across arbitrary read() boundaries (see NjDecoder).
 *
 * == TYPES (frozen v1 values — do NOT renumber) ==
 *   CTRL_REQ  0x01  host->device  job control request   (payload: JSON)
 *   CTRL_RESP 0x02  device->host  job control response  (payload: JSON)
 *   DATA_IN   0x03  host->device  source bytes          (payload: raw media)
 *   DATA_OUT  0x04  device->host  transcoded bytes      (payload: raw media)
 *   STAT      0x05  device->host  ring-buffer credit    (payload: 4-byte BE u32)
 *   EVENT     0x06  either        async event           (payload: JSON, opaque v1)
 *   SEEK      0x07  host->device  seek in source        (payload: JSON)
 *   FLUSH     0x08  either        discard queued input  (payload: empty)
 *   EOD       0x09  either        end of data for flow  (payload: empty)
 *
 * Defensive parsing (§9): bad magic / unsupported version / non-zero flags /
 * oversized len are rejected and the decoder RESYNCS to the next magic; a
 * well-framed frame whose type byte is outside the frozen set is SKIPPED by its
 * validated length and COUNTED (safer than resyncing, which could land inside a
 * payload). No input path panics.
 */
#ifndef NJ_WIRE_H
#define NJ_WIRE_H

#include <stddef.h>
#include <stdint.h>

/* ---- frozen constants (mirror nasjelly-tc-proto::frame) ---- */
#define NJ_MAGIC0        0x4Eu  /* 'N' */
#define NJ_MAGIC1        0x4Au  /* 'J' */
#define NJ_VERSION       0x01u
#define NJ_HEADER_LEN    14u
#define NJ_MAX_PAYLOAD   (64u * 1024u)   /* 65536 */

/* Decoder flood-guard ceiling (mirror codec::MAX_BUFFERED = 4 MiB). Beyond this
 * the input buffer is discarded and NJ_DEC_OVERFLOW is returned once. */
#define NJ_MAX_BUFFERED  (4u * 1024u * 1024u)

/* Exact STAT payload length (mirror flow::STAT_PAYLOAD_LEN). */
#define NJ_STAT_PAYLOAD_LEN 4u

/* ---- frame types ---- */
typedef enum {
	NJ_TCTRLREQ  = 0x01,
	NJ_TCTRLRESP = 0x02,
	NJ_TDATAIN   = 0x03,
	NJ_TDATAOUT  = 0x04,
	NJ_TSTAT     = 0x05,
	NJ_TEVENT    = 0x06,
	NJ_TSEEK     = 0x07,
	NJ_TFLUSH    = 0x08,
	NJ_TEOD      = 0x09
} nj_type_t;

/* Return the stable protocol name for a type byte, or NULL if not in the
 * frozen v1 set (mirror FrameType::from_u8 -> Option). */
int nj_type_valid(uint8_t t);
const char *nj_type_name(uint8_t t);

/* ---- errors (never fatal to the stream; all recoverable) ---- */
typedef enum {
	NJ_OK            = 0,
	NJ_ERR_TRUNCATED = 1,  /* fewer than HEADER_LEN bytes available */
	NJ_ERR_BADMAGIC  = 2,
	NJ_ERR_VERSION   = 3,  /* version byte != 1 */
	NJ_ERR_FLAGS     = 4,  /* reserved flags bit set */
	NJ_ERR_TOOBIG    = 5,  /* header claims len > MAX_PAYLOAD */
	NJ_ERR_OVERFLOW  = 6   /* decoder buffered > NJ_MAX_BUFFERED (flood guard) */
} nj_err_t;

/* ---- a decoded inbound frame (payload owned by caller after free) ---- */
typedef struct {
	uint8_t         type;   /* validated: always in the frozen v1 set */
	uint16_t        flags;  /* always 0 in v1 */
	uint32_t        seq;
	uint8_t        *payload;/* malloc'd; length = payload_len */
	size_t          payload_len;
} nj_frame_t;

void nj_frame_free(nj_frame_t *f);

/* Parse the fixed header at the front of buf (needs >= HEADER_LEN bytes) and run
 * every structural v1 validation: magic, version, reserved flags, payload bound.
 * Does NOT validate the type byte against the frozen set (returned raw in
 * *ty_raw) and does NOT look at payload bytes. Mirrors frame::parse_header.
 * Returns NJ_OK and fills *flags/*seq/*len, or an nj_err_t. */
nj_err_t nj_parse_header(const uint8_t *buf, size_t buflen,
                         uint8_t *ty_raw, uint16_t *flags,
                         uint32_t *seq, uint32_t *len);

/* Serialise one complete frame into a freshly malloc'd buffer (*out, set to
 * NULL on error). Returns NJ_OK, or NJ_ERR_TOOBIG / NJ_ERR_FLAGS. Mirrors
 * frame::frame_bytes (BE fields). Caller frees *out. */
nj_err_t nj_frame_encode(uint8_t type, uint16_t flags, uint32_t seq,
                         const uint8_t *payload, size_t payload_len,
                         uint8_t **out, size_t *out_len);

/* ---- sequence-managed encoder for ONE direction (mirror codec::Encoder) ----
 * Each push stamps the current seq then advances it (wrapping mod 2^32). One
 * encoder per ordered flow; the device->host flow runs its OWN instance started
 * at 0 (independent of the host's encoder). */
typedef struct {
	uint32_t seq;
} nj_encoder_t;

void nj_encoder_init(nj_encoder_t *e);
uint32_t nj_encoder_next_seq(const nj_encoder_t *e);
/* Build a frame with the current seq then advance. Malloc'd; caller frees. */
nj_err_t nj_encoder_push(nj_encoder_t *e, uint8_t type,
                         const uint8_t *payload, size_t payload_len,
                         uint8_t **out, size_t *out_len);

/* ---- streaming decoder (mirror codec::FrameDecoder) ----
 * Feed transport reads of ANY chunk size (including single bytes / mid-frame
 * splits); pull complete frames with nj_decoder_next. Partial-read safe,
 * resyncs on corruption, bounded buffer, never panics. */
typedef struct {
	uint8_t  *buf;    /* growth buffer */
	size_t    cap;
	size_t    len;    /* valid bytes in buf[0..len] */
	size_t    start;  /* read cursor; everything before is consumed */
	uint64_t  frames;             /* frames handed to consumer */
	uint64_t  resyncs;            /* malformed regions skipped via resync */
	uint64_t  unknown_skipped;    /* well-framed, non-v1-type frames skipped */
	int       overflowed;         /* sticky: NJ_ERR_OVERFLOW reported once/session */
} nj_decoder_t;

void nj_decoder_init(nj_decoder_t *d);
void nj_decoder_free(nj_decoder_t *d);

/* Append newly-read transport bytes. Cheap; does not parse. */
nj_err_t nj_decoder_feed(nj_decoder_t *d, const uint8_t *data, size_t n);

/* Result of nj_decoder_next:
 *   NJ_FRAME   – a complete frame was produced (*frame filled; caller frees payload)
 *   NJ_NEEDMORE– no complete frame yet; feed more data
 *   NJ_ERR_*   – overflow (buffer discarded) or allocation failure */
#define NJ_FRAME     0
#define NJ_NEEDMORE  1

int nj_decoder_next(nj_decoder_t *d, nj_frame_t *frame);

/* Bytes buffered but not yet delivered as frames. */
size_t nj_decoder_buffered(const nj_decoder_t *d);

#endif /* NJ_WIRE_H */

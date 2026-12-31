/* SPDX-License-Identifier: MIT */
/*
 * nj_wire.c — device-side implementation of the frozen v1 wire format declared
 * in nj_wire.h. Every rule below is a direct transcription of the authoritative
 * host crate `nasjelly-tc-proto` (nasjelly repo: proto/src/frame.rs, codec.rs).
 * Do not "improve" anything here without a coordinated change on both sides.
 */
#include "nj_wire.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ types */

int nj_type_valid(uint8_t t)
{
	return t >= NJ_TCTRLREQ && t <= NJ_TEOD; /* frozen contiguous set 0x01..0x09 */
}

const char *nj_type_name(uint8_t t)
{
	switch (t) {
	case NJ_TCTRLREQ:  return "CTRL_REQ";
	case NJ_TCTRLRESP: return "CTRL_RESP";
	case NJ_TDATAIN:   return "DATA_IN";
	case NJ_TDATAOUT:  return "DATA_OUT";
	case NJ_TSTAT:     return "STAT";
	case NJ_TEVENT:    return "EVENT";
	case NJ_TSEEK:     return "SEEK";
	case NJ_TFLUSH:    return "FLUSH";
	case NJ_TEOD:      return "EOD";
	default:           return NULL;
	}
}

/* ---------------------------------------------------------------- frames */

void nj_frame_free(nj_frame_t *f)
{
	if (!f)
		return;
	free(f->payload);
	f->payload = NULL;
	f->payload_len = 0;
}

/* Big-endian accessors (the whole point of §4.2's convention). */
static uint16_t rd_u16_be(const uint8_t *p)
{
	return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t rd_u32_be(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void wr_u16_be(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static void wr_u32_be(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

nj_err_t nj_parse_header(const uint8_t *buf, size_t buflen,
                         uint8_t *ty_raw, uint16_t *flags,
                         uint32_t *seq, uint32_t *len)
{
	if (buflen < NJ_HEADER_LEN)
		return NJ_ERR_TRUNCATED;
	if (buf[0] != NJ_MAGIC0 || buf[1] != NJ_MAGIC1)
		return NJ_ERR_BADMAGIC;
	if (buf[2] != NJ_VERSION)
		return NJ_ERR_VERSION;
	*ty_raw = buf[3]; /* type membership is checked by the CALLER (skip-and-count
			   * semantics live in the decoder, not here — mirrors
			   * frame::parse_header returning the raw type byte) */
	*flags = rd_u16_be(buf + 4);
	if (*flags != 0)
		return NJ_ERR_FLAGS; /* v1 reserves all flag bits to zero */
	*seq = rd_u32_be(buf + 6);
	*len = rd_u32_be(buf + 10);
	if (*len > NJ_MAX_PAYLOAD)
		return NJ_ERR_TOOBIG; /* reject BEFORE waiting for payload bytes */
	return NJ_OK;
}

nj_err_t nj_frame_encode(uint8_t type, uint16_t flags, uint32_t seq,
                         const uint8_t *payload, size_t payload_len,
                         uint8_t **out, size_t *out_len)
{
	uint8_t *b;

	if (out)
		*out = NULL;
	if (flags != 0)
		return NJ_ERR_FLAGS;
	if (payload_len > NJ_MAX_PAYLOAD)
		return NJ_ERR_TOOBIG;
	if (payload_len > 0 && !payload)
		return NJ_ERR_TOOBIG; /* invalid args (NULL payload must mean len 0) */
	b = malloc(NJ_HEADER_LEN + payload_len);
	if (!b)
		return NJ_ERR_TOOBIG; /* allocation failure surfaced as error, never panic */
	b[0] = NJ_MAGIC0;
	b[1] = NJ_MAGIC1;
	b[2] = NJ_VERSION;
	b[3] = type;
	wr_u16_be(b + 4, flags);
	wr_u32_be(b + 6, seq);
	wr_u32_be(b + 10, (uint32_t)payload_len);
	if (payload_len)
		memcpy(b + NJ_HEADER_LEN, payload, payload_len);
	if (out) {
		*out = b;
		if (out_len)
			*out_len = NJ_HEADER_LEN + payload_len;
	} else {
		free(b);
	}
	return NJ_OK;
}

/* --------------------------------------------------------------- encoder */

void nj_encoder_init(nj_encoder_t *e)
{
	e->seq = 0; /* each ordered flow starts at 0 (frozen contract) */
}

uint32_t nj_encoder_next_seq(const nj_encoder_t *e)
{
	return e->seq;
}

nj_err_t nj_encoder_push(nj_encoder_t *e, uint8_t type,
                         const uint8_t *payload, size_t payload_len,
                         uint8_t **out, size_t *out_len)
{
	nj_err_t rc = nj_frame_encode(type, 0, e->seq, payload, payload_len, out, out_len);
	if (rc == NJ_OK)
		e->seq++; /* u32 unsigned increment: wraps mod 2^32 by definition (§4.2) */
	return rc;
}

/* --------------------------------------------------------------- decoder */

#define NJ_DEC_BUF_INIT  (NJ_HEADER_LEN + NJ_MAX_PAYLOAD + 4096)

void nj_decoder_init(nj_decoder_t *d)
{
	d->buf = NULL;
	d->cap = 0;
	d->len = 0;
	d->start = 0;
	d->frames = 0;
	d->resyncs = 0;
	d->unknown_skipped = 0;
	d->overflowed = 0;
}

void nj_decoder_free(nj_decoder_t *d)
{
	free(d->buf);
	d->buf = NULL;
	d->cap = d->len = d->start = 0;
}

size_t nj_decoder_buffered(const nj_decoder_t *d)
{
	return d->len - d->start;
}

/* Ensure room for `need` more bytes beyond current cap. Returns 0 on success. */
static int dec_grow(nj_decoder_t *d, size_t need)
{
	size_t want = d->len + need;
	size_t cap;
	uint8_t *nb;

	if (want <= d->cap)
		return 0;
	cap = d->cap ? d->cap : NJ_DEC_BUF_INIT;
	while (cap < want) {
		if (cap > NJ_MAX_BUFFERED) { /* absurd request: refuse growth */
			cap = want;
			break;
		}
		cap *= 2;
	}
	nb = realloc(d->buf, cap);
	if (!nb)
		return -1;
	d->buf = nb;
	d->cap = cap;
	return 0;
}

nj_err_t nj_decoder_feed(nj_decoder_t *d, const uint8_t *data, size_t n)
{
	if (!n)
		return NJ_OK;
	/* Compact consumed prefix first so the append stays cheap and bounded. */
	if (d->start) {
		if (d->start == d->len) {
			d->len = d->start = 0;
		} else if (d->start >= 8192) {
			memmove(d->buf, d->buf + d->start, d->len - d->start);
			d->len -= d->start;
			d->start = 0;
		}
	}
	if (dec_grow(d, n))
		return NJ_ERR_TOOBIG; /* OOM: caller treats as fatal-ish, we never crash */
	memcpy(d->buf + d->len, data, n);
	d->len += n;
	return NJ_OK;
}

/* Drop bytes up to (and including) the next magic occurrence at offset >= 1,
 * or collapse to the last byte when no magic is present (that byte could still
 * start a magic). Guarantees forward progress. Mirrors codec::FrameDecoder::resync
 * (NOTE: the scan below uses offsets RELATIVE TO `avail`, so the hit index is
 * applied directly — the Rust original indexes a tail slice and adds 1+i). */
static void dec_resync(nj_decoder_t *d)
{
	size_t avail = nj_decoder_buffered(d);
	const uint8_t *base = d->buf + d->start;
	size_t i;
	int keep = 0;
	int found = 0;

	for (i = 1; i + 1 < avail; i++) {
		if (base[i] == NJ_MAGIC0 && base[i + 1] == NJ_MAGIC1) {
			d->start += i; /* absolute index within avail of the magic 'N' */
			found = 1;
			break;
		}
	}
	if (!found) {
		if (base[avail - 1] == NJ_MAGIC0)
			keep = 1; /* could still start a magic */
		d->start += avail - (size_t)keep;
	}
	d->resyncs++;
	if (d->start >= d->len) {
		d->len = d->start = 0;
	}
}

static void dec_consume(nj_decoder_t *d, size_t n)
{
	d->start += n;
	if (d->start && (d->start >= d->len || d->start >= 8192)) {
		memmove(d->buf, d->buf + d->start, d->len - d->start);
		d->len -= d->start;
		d->start = 0;
	}
}

int nj_decoder_next(nj_decoder_t *d, nj_frame_t *frame)
{
	for (;;) {
		const uint8_t *avail;
		size_t avail_len;
		uint8_t ty_raw;
		uint16_t flags;
		uint32_t seq, len;
		nj_err_t herr;
		size_t total;

		if (nj_decoder_buffered(d) == 0) {
			/* compact-on-empty like the Rust impl */
			if (d->start) {
				d->len = d->start = 0;
			}
			return NJ_NEEDMORE;
		}
		if (nj_decoder_buffered(d) > NJ_MAX_BUFFERED) {
			/* adversarial flood or stalled consumer: drop everything, report once */
			d->len = d->start = 0;
			d->overflowed = 1;
			return NJ_ERR_OVERFLOW;
		}
		avail = d->buf + d->start;
		avail_len = nj_decoder_buffered(d);

		herr = nj_parse_header(avail, avail_len, &ty_raw, &flags, &seq, &len);
		if (herr == NJ_ERR_TRUNCATED)
			return NJ_NEEDMORE; /* payload/header still in flight */
		if (herr != NJ_OK) {
			dec_resync(d); /* bad magic/version/flags/oversized-len */
			continue;
		}
		total = (size_t)NJ_HEADER_LEN + len;
		if (avail_len < total)
			return NJ_NEEDMORE; /* complete header, payload in flight */

		{
			size_t off = d->start; /* snapshot before consume moves memory */
			uint8_t *pay = NULL;

			if (len > 0) {
				pay = malloc(len);
				if (!pay) {
					/* OOM on a well-framed frame: skip it defensively,
					 * counting the skip; never crash the daemon. */
					d->unknown_skipped++;
					dec_consume(d, total);
					continue;
				}
				memcpy(pay, d->buf + off + NJ_HEADER_LEN, len);
			}
			dec_consume(d, total);
			if (nj_type_valid(ty_raw)) {
				frame->type = ty_raw;
				frame->flags = flags;
				frame->seq = seq;
				frame->payload = pay;
				frame->payload_len = len;
				d->frames++;
				return NJ_FRAME;
			}
			/* Well-framed but outside the frozen v1 type set: skip by the
			 * validated length (safer than resyncing, whose magic scan could
			 * land inside this frame's payload) and COUNT. */
			free(pay);
			d->unknown_skipped++;
			continue;
		}
	}
}

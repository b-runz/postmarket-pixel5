/* SPDX-License-Identifier: MIT */
/*
 * nasjelly-tcd — USB hardware-transcode daemon for the Pixel 5 (redfin)
 * appliance (postmarketOS, mainline kernel). Plan: nasjelly repo
 * docs/plan-libusb-android-transcoding.md §6.2 + §11.3 D3.
 *
 * Speaks the FROZEN v1 wire format implemented in nj_wire.[ch] (byte-compatible
 * with the host crate nasjelly-tc-proto; host transport src/usb_dev.rs).
 *
 * Topology (full FunctionFS findings + D1 open questions: README.md):
 *
 *   host (libusb)  <-> bulk OUT/IN <->  configfs composite gadget (rndis + ffs.tc)
 *
 * This daemon mounts its own functionfs instance ("tc"), writes the v2
 * descriptor blob + strings blob to ep0 (the kernel then creates ep1/ep2 and
 * flips the configfs `ready` attribute), binds the UDC, and runs the
 * framing/credit protocol:
 *
 *   ep1 (bulk OUT, host->device): CTRL_REQ / DATA_IN / SEEK / FLUSH / EOD in
 *   ep2 (bulk IN,  device->host): CTRL_RESP / DATA_OUT / STAT / EVENT / EOD out
 *   ep0: USB events — kept open + polled permanently (closing ALL functionfs
 *        files disables the function; confirmed in drivers/usb/gadget/function/
 *        f_fs.c @ 1afdfe0ab).
 *
 * Host contract honoured here (gate G3 depends on all four points):
 *   (a) STAT every ~tick-ms (default 15 ms; host polls credit every ~5 ms with
 *       a 10 s starvation deadline and sends NO DATA_IN before the first STAT);
 *   (b) STAT payload = EXACTLY 4 bytes = true free bytes of the input ring,
 *       big-endian u32. The host REPLACES its ledger with our value (it never
 *       accumulates), so every tick advertises ground truth;
 *   (c) FLUSH drops queued input; EOD propagates in both directions;
 *   (d) CTRL {"cmd":"open",...} answered with {"ok":bool,"error":string?}.
 *
 * Modes:
 *   --echo       G3 loopback: DATA_IN -> DATA_OUT passthrough (chunked at
 *                <= NJ_MAX_PAYLOAD), our own device->host seq encoder (0-based,
 *                independent of the host's encoder). Works WITHOUT ffmpeg.
 *   --transcode  M2 engine: spawns ffmpeg (`-c:v h264_v4l2m2m`) reading the
 *                source from a stdin pipe, muxing Matroska to stdout, which is
 *                framed as DATA_OUT. The engine sits behind a vtable
 *                (nj_engine_ops) so an M3+ hand-rolled V4L2 request-API
 *                pipeline can replace it without touching the loop (the spec's
 *                VIDIOC_REQBUFS-reset teardown maps to fd-close/kill for a
 *                subprocess engine — see README "engine teardown mapping").
 *                r7 (§12.4, caps@0.2): profile `video:"copy"` switches the
 *                engine to `-c:v copy` — tier-1 audio-offload jobs feed an
 *                audio-only MPEG-TS slice and no video crosses the USB link;
 *                profile `audio_codec` selects the ENCODE target (aac|ac3,
 *                validated against the advertised `audio_encoders` BEFORE the
 *                engine spawns — an unsupported target is a clean CTRL error
 *                with the session staying IDLE, so the host can fall back
 *                locally without a leak or watchdog noise).
 *
 * Skeleton-grade notes (deliberate; resolved during D1/G1-G3 hardware bring-up):
 *   - Runs as ROOT; priv-drop decision + rationale in README.md.
 *   - ffmpeg argument tuning (MKV probesize, Venus profile/level limits) is
 *     gated on the D2 encoder proof; knobs exposed via CLI/env (conf.d).
 *   - This kernel tree has NO ZLP-enable ioctl (checked against
 *     include/uapi/linux/usb/functionfs.h @ 1afdfe0ab); the STAT cadence
 *     doubles as the packet-boundary terminator that keeps libusb reads from
 *     stalling on exact-multiple-of-maxpacket writes (README: "ZLP note").
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <syslog.h>

#include "nj_wire.h"

#define TCD_NAME    "nasjelly-tcd"
#define TCD_VERSION "0.2.0"

/* Provisional capability-schema marker (TODO(H3): freeze with host side). */
#define CAPS_SCHEMA "nasjelly-tcd/caps@0.2"

/* ------------------------------------------------------------------ utils */

static void log_msg(int prio, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void log_msg(int prio, const char *fmt, ...)
{
	va_list ap;
	char buf[1024];

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	/* Equivalent of `logger -t nasjelly-tcd` without forking per line
	 * (serial-console.sh style tag, in-process syslog(3)), plus an
	 * unconditional stderr echo for captures/journal forwarding. */
	syslog(prio, "%s", buf);
	fprintf(stderr, "%s: %s\n", TCD_NAME, buf);
	fflush(stderr);
}
#define LOGI(...) log_msg(LOG_INFO, __VA_ARGS__)
#define LOGW(...) log_msg(LOG_WARNING, __VA_ARGS__)
#define LOGE(...) log_msg(LOG_ERR, __VA_ARGS__)

static uint64_t mono_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000ull);
}

static void msleep(unsigned ms)
{
	struct timespec ts;
	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (long)(ms % 1000) * 1000000L;
	while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
		; /* ts refreshed by nanosleep with the remainder */
}

/* ------------------------------------------------------------ configuration */

typedef struct {
	int         mode_echo;       /* 0 = transcode, 1 = echo (G3 loopback) */
	unsigned    tick_ms;         /* STAT cadence (host contract: ~5-20 ms) */
	size_t      ring_bytes;      /* input ring capacity */
	unsigned    stall_timeout_ms;/* session watchdog */
	const char *mount_point;     /* functionfs mount dir (daemon-owned) */
	const char *func_name;       /* configfs ffs instance name (ffs.<name>) */
	const char *gadget_dir;      /* NULL => autodiscover */
	const char *udc_name;        /* NULL => autodiscover from /sys/class/udc */
	int         no_bind;         /* skip UDC bind */
	const char *ep_out;          /* NULL => <mount>/ep1 (bulk OUT, we read) */
	const char *ep_in;           /* NULL => <mount>/ep2 (bulk IN, we write) */
	const char *ep_ctl;          /* NULL => <mount>/ep0 (events) */
	const char *ffmpeg_bin;
	const char *input_fmt;       /* ffmpeg -f for pipe:0 (default mpegts) */
	uint32_t    def_bitrate_kbps;
	const char *extra_args;      /* space-separated extra ffmpeg args */
} tcd_config_t;

static tcd_config_t cfg = {
	.mode_echo        = 0,
	.tick_ms          = 15,
	.ring_bytes       = 8ull * 1024 * 1024,
	.stall_timeout_ms = 30000,
	.mount_point      = "/run/nasjelly-tcd/ffs",
	.func_name        = "tc",
	.ffmpeg_bin       = "/usr/bin/ffmpeg",
	.input_fmt        = "mpegts",
	.def_bitrate_kbps = 4000,
};

static const char *env_or(const char *name, const char *dflt)
{
	const char *v = getenv(name);
	return (v && *v) ? v : dflt;
}

static unsigned env_u32(const char *name, unsigned dflt, unsigned max)
{
	const char *v = getenv(name);
	char *end = NULL;
	unsigned long n;
	if (!v || !*v)
		return dflt;
	errno = 0;
	n = strtoul(v, &end, 10);
	if (!end || end == v || *end || n == 0 || n > max) {
		LOGW("ignoring invalid %s='%s'", name, v ? v : "");
		return dflt;
	}
	return (unsigned)n;
}

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s [--echo|--transcode] [options]\n"
		"  --echo               G3 loopback mode (DATA_IN->DATA_OUT passthrough)\n"
		"  --transcode          ffmpeg engine mode (default); profile video:\"copy\" = audio offload (§12.4 r7)\n"
		"  --tick-ms N          STAT cadence ms (default 15; host contract ~5-20)\n"
		"  --ring-mib N         input ring MiB (default 8)\n"
		"  --stall-timeout-ms N session watchdog timeout ms (default 30000)\n"
		"  --mount-point P      functionfs mount dir (default /run/nasjelly-tcd/ffs)\n"
		"  --func-name N        configfs ffs instance name (default tc)\n"
		"  --gadget-dir P       usb_gadget dir (default: autodiscover)\n"
		"  --udc N              UDC name (default: autodiscover /sys/class/udc)\n"
		"  --no-bind            don't bind the UDC (external orchestration)\n"
		"  --ep-out P           bulk OUT ep file (default <mount>/ep1)\n"
		"  --ep-in P            bulk IN ep file  (default <mount>/ep2)\n"
		"  --ep-ctl P           ep0 events file  (default <mount>/ep0)\n"
		"  --ffmpeg-bin P       ffmpeg binary (default /usr/bin/ffmpeg)\n"
		"  --input-fmt F        fallback ffmpeg -f for pipe:0 when the per-session\n"
		"                       input sniff is inconclusive (default mpegts)\n"
		"  --bitrate-kbps N     default bitrate when the profile omits it\n"
		"  --extra-args STR     extra ffmpeg args (space-separated string)\n"
		"\nEnv equivalents (TCD_*): defaults live in /etc/conf.d/nasjelly-tcd.\n"
		"CLI arguments win over environment variables.\n",
		argv0);
}

/* Parse an unsigned CLI/env value with bounds; falls back to `dflt`. */
static unsigned cli_u(const char *s, unsigned dflt, unsigned max)
{
	char *end = NULL;
	unsigned long n;
	if (!s || !*s)
		return dflt;
	errno = 0;
	n = strtoul(s, &end, 10);
	if (!end || end == s || *end || n == 0 || n > max) {
		fprintf(stderr, "%s: invalid number '%s' (using %u)\n", TCD_NAME, s ? s : "", dflt);
		return dflt;
	}
	return (unsigned)n;
}

static void parse_args(int argc, char **argv)
{
	int i;

	/* --- environment layer first (conf.d exports; CLI overrides below) --- */
	cfg.mode_echo = strcmp(env_or("TCD_MODE", "transcode"), "echo") == 0;
	cfg.tick_ms = env_u32("TCD_TICK_MS", cfg.tick_ms, 5000);
	{
		unsigned mib = env_u32("TCD_RING_MIB", (unsigned)(cfg.ring_bytes >> 20), 512);
		cfg.ring_bytes = (size_t)mib * 1024 * 1024;
	}
	cfg.stall_timeout_ms = env_u32("TCD_STALL_TIMEOUT_MS", cfg.stall_timeout_ms, 3600000);
	cfg.mount_point = env_or("TCD_MOUNT_POINT", cfg.mount_point);
	cfg.func_name = env_or("TCD_FUNC_NAME", cfg.func_name);
	{
		const char *v;
		if ((v = getenv("TCD_EP_OUT")) && *v) cfg.ep_out = v;
		if ((v = getenv("TCD_EP_IN")) && *v)  cfg.ep_in = v;
		if ((v = getenv("TCD_EP_CTL")) && *v)  cfg.ep_ctl = v;
		if ((v = getenv("TCD_GADGET_DIR")) && *v) cfg.gadget_dir = v;
		if ((v = getenv("TCD_UDC")) && *v)        cfg.udc_name = v;
	}
	cfg.no_bind = getenv("TCD_NO_BIND") && strcmp(getenv("TCD_NO_BIND"), "0") != 0;
	cfg.ffmpeg_bin = env_or("TCD_FFMPEG_BIN", cfg.ffmpeg_bin);
	cfg.input_fmt = env_or("TCD_INPUT_FMT", cfg.input_fmt);
	cfg.def_bitrate_kbps = env_u32("TCD_BITRATE_KBPS", cfg.def_bitrate_kbps, 1000000);
	cfg.extra_args = getenv("TCD_EXTRA_ARGS");

	/* --- CLI layer --- */
	for (i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "--echo")) { cfg.mode_echo = 1; continue; }
		if (!strcmp(a, "--transcode")) { cfg.mode_echo = 0; continue; }
		if (!strcmp(a, "--no-bind")) { cfg.no_bind = 1; continue; }
		if (!strcmp(a, "--help") || !strcmp(a, "-h")) { usage(argv[0]); exit(0); }
		if (!strcmp(a, "--version")) {
			printf("%s %s (wire protocol v%u)\n", TCD_NAME, TCD_VERSION, NJ_VERSION);
			exit(0);
		}
	#define NEEDVAL(flag) \
		(strcmp(a, flag) == 0 && i + 1 < argc) ? argv[++i] : NULL
	#define ARGV_STR(flag, field) \
		{ const char *_v = NEEDVAL(flag); if (_v || !strcmp(a, flag)) { if (!_v) { fprintf(stderr, "%s: %s needs a value\n", TCD_NAME, flag); exit(2); } field = _v; continue; } }
	#define ARGV_NUM(flag, field, max) \
		{ if (!strcmp(a, flag)) { const char *_v = NEEDVAL(flag); if (!_v) { fprintf(stderr, "%s: %s needs a value\n", TCD_NAME, flag); exit(2); } field = cli_u(_v, field, max); continue; } }
		if (!strcmp(a, "--ring-mib")) {
			const char *_v = NEEDVAL("--ring-mib");
			unsigned mib;
			if (!_v) { fprintf(stderr, "%s: --ring-mib needs a value\n", TCD_NAME); exit(2); }
			mib = cli_u(_v, 8, 512);
			cfg.ring_bytes = (size_t)mib * 1024 * 1024;
			continue;
		}
		ARGV_NUM("--tick-ms", cfg.tick_ms, 5000)
		ARGV_NUM("--stall-timeout-ms", cfg.stall_timeout_ms, 3600000)
		ARGV_NUM("--bitrate-kbps", cfg.def_bitrate_kbps, 1000000)
		ARGV_STR("--mount-point", cfg.mount_point)
		ARGV_STR("--func-name", cfg.func_name)
		ARGV_STR("--gadget-dir", cfg.gadget_dir)
		ARGV_STR("--udc", cfg.udc_name)
		ARGV_STR("--ep-out", cfg.ep_out)
		ARGV_STR("--ep-in", cfg.ep_in)
		ARGV_STR("--ep-ctl", cfg.ep_ctl)
		ARGV_STR("--ffmpeg-bin", cfg.ffmpeg_bin)
		ARGV_STR("--input-fmt", cfg.input_fmt)
		ARGV_STR("--extra-args", cfg.extra_args)
		fprintf(stderr, "%s: unknown argument '%s'\n", TCD_NAME, a);
		usage(argv[0]);
		exit(2);
	#undef NEEDVAL
	#undef ARGV_STR
	#undef ARGV_NUM
	}
	if (cfg.tick_ms < 1)
		cfg.tick_ms = 15;
	if (cfg.ring_bytes < 256 * 1024)
		cfg.ring_bytes = 256 * 1024;
}

/* ---------------------------------------------------------- ring buffer */

/* Fixed-capacity byte ring. Whole-frame granularity push: a DATA_IN frame is
 * accepted whole or rejected whole (matching the host's per-frame credit
 * reservations). Mutex-guarded: the STAT ticker thread reads `free` while the
 * main loop pushes/pops. */
typedef struct {
	uint8_t *buf;
	size_t   cap, head, tail, len;
	pthread_mutex_t lk;
} tcd_ring_t;

static int ring_init(tcd_ring_t *r, size_t cap)
{
	r->buf = calloc(1, cap);
	if (!r->buf)
		return -1;
	r->cap = cap;
	r->head = r->tail = r->len = 0;
	pthread_mutex_init(&r->lk, NULL);
	return 0;
}

static void ring_destroy(tcd_ring_t *r)
{
	free(r->buf);
	r->buf = NULL;
	r->cap = r->head = r->tail = r->len = 0;
}

static size_t ring_free_locked(const tcd_ring_t *r) { return r->cap - r->len; }

static size_t ring_free(tcd_ring_t *r)
{
	size_t f;
	pthread_mutex_lock(&r->lk);
	f = ring_free_locked(r);
	pthread_mutex_unlock(&r->lk);
	return f;
}

static size_t ring_used(tcd_ring_t *r)
{
	size_t u;
	pthread_mutex_lock(&r->lk);
	u = r->len;
	pthread_mutex_unlock(&r->lk);
	return u;
}

/* Whole-or-nothing push; 0 on success, -1 if it would overflow (denied). */
static int ring_push(tcd_ring_t *r, const uint8_t *data, size_t n)
{
	size_t first, second;
	pthread_mutex_lock(&r->lk);
	if (n > ring_free_locked(r)) {
		pthread_mutex_unlock(&r->lk);
		return -1;
	}
	first = n < (r->cap - r->tail) ? n : (r->cap - r->tail);
	memcpy(r->buf + r->tail, data, first);
	second = n - first;
	if (second)
		memcpy(r->buf, data + first, second);
	r->tail = (r->tail + n) % r->cap;
	r->len += n;
	pthread_mutex_unlock(&r->lk);
	return 0;
}

/* Copy up to `max` buffered bytes out WITHOUT consuming (for frame-building
 * under backpressure: consume only after the encode+enqueue succeeded). */
static size_t ring_peek(tcd_ring_t *r, uint8_t *dst, size_t max)
{
	size_t n, first, second;
	pthread_mutex_lock(&r->lk);
	n = max < r->len ? max : r->len;
	if (n) {
		first = n < (r->cap - r->head) ? n : (r->cap - r->head);
		memcpy(dst, r->buf + r->head, first);
		second = n - first;
		if (second)
			memcpy(dst + first, r->buf, second);
	}
	pthread_mutex_unlock(&r->lk);
	return n;
}

static void ring_consume(tcd_ring_t *r, size_t n)
{
	pthread_mutex_lock(&r->lk);
	if (n > r->len)
		n = r->len;
	r->head = (r->head + n) % r->cap;
	r->len -= n;
	pthread_mutex_unlock(&r->lk);
}

static void ring_reset(tcd_ring_t *r)
{
	pthread_mutex_lock(&r->lk);
	r->head = r->tail = r->len = 0;
	pthread_mutex_unlock(&r->lk);
}

/* ------------------------------------------------------- bounded tx queue */

/* Encoded device->host frames awaiting a writable bulk-IN endpoint. Bounded:
 * when full the output pump STOPS, backpressuring ffmpeg through the pipe —
 * the output-side mirror of the STAT credit discipline. STAT/EVENT frames are
 * droppable when saturated (credits re-advertise every tick); DATA_OUT/EOD/
 * CTRL_RESP saturation is a logged anomaly (host stopped reading => H4
 * failover territory). */
#define TXQ_CAP (4u * 1024 * 1024)

typedef struct {
	uint8_t *buf;
	size_t   cap, head, len;
	pthread_mutex_t lk;
} tcd_txq_t;

static int txq_init(tcd_txq_t *q, size_t cap)
{
	q->buf = malloc(cap);
	if (!q->buf)
		return -1;
	q->cap = cap;
	q->head = 0;
	q->len = 0;
	pthread_mutex_init(&q->lk, NULL);
	return 0;
}

static void txq_destroy(tcd_txq_t *q) { free(q->buf); q->buf = NULL; }

static int txq_push(tcd_txq_t *q, const uint8_t *data, size_t n)
{
	size_t endpos, first, second;
	pthread_mutex_lock(&q->lk);
	if (q->len + n > q->cap) {
		pthread_mutex_unlock(&q->lk);
		return 0;
	}
	endpos = (q->head + q->len) % q->cap;
	first = n < (q->cap - endpos) ? n : (q->cap - endpos);
	memcpy(q->buf + endpos, data, first);
	second = n - first;
	if (second)
		memcpy(q->buf + q->head, data + first, second);
	q->len += n;
	pthread_mutex_unlock(&q->lk);
	return 1;
}

static size_t txq_peek(tcd_txq_t *q, uint8_t *dst, size_t max)
{
	size_t n, first, second;
	pthread_mutex_lock(&q->lk);
	n = max < q->len ? max : q->len;
	if (n) {
		first = n < (q->cap - q->head) ? n : (q->cap - q->head);
		memcpy(dst, q->buf + q->head, first);
		second = n - first;
		if (second)
			memcpy(dst + first, q->buf, second);
	}
	pthread_mutex_unlock(&q->lk);
	return n;
}

static void txq_consume(tcd_txq_t *q, size_t n)
{
	pthread_mutex_lock(&q->lk);
	if (n > q->len)
		n = q->len;
	q->head = (q->head + n) % q->cap;
	q->len -= n;
	pthread_mutex_unlock(&q->lk);
}

static size_t txq_len(tcd_txq_t *q)
{
	size_t l;
	pthread_mutex_lock(&q->lk);
	l = q->len;
	pthread_mutex_unlock(&q->lk);
	return l;
}

static void txq_reset(tcd_txq_t *q)
{
	pthread_mutex_lock(&q->lk);
	q->head = 0;
	q->len = 0;
	pthread_mutex_unlock(&q->lk);
}

/* --------------------------------------------------------- capabilities */

/* Provisional schema — TODO(H3): freeze together with the host's `[usb_device]`
 * config before negotiation lands. Emitted (a) as an EVENT frame right after
 * link-up, (b) in reply to CTRL {"cmd":"caps"}, (c) to
 * /run/nasjelly-tcd-caps.json for local inspection. */
#define CAPS_JSON_MAX 12288 /* F2: the enumerated audio_decode list is ~5 KiB (226 decoders on the pinned build) */
static char caps_json[CAPS_JSON_MAX];

/* F2 (dev-pass 2026-12-31): caps audio_decode was a hardcoded literal that
 * drifted from the pinned engine — it claimed no DTS while the deployed
 * ffmpeg-patched build decodes DTS and re-encodes AC3 5.1 live (campaign
 * row H-c). Enumerate the engine's REAL audio decoders once at startup so
 * caps cannot drift from the build again. `ffmpeg -decoders` line shape:
 * " A..... <name>  <description>" — a column-1 'A' marks audio decoders.
 * Host gating matches MediaInfo-style codec names (usb_ctrl::decodes_audio)
 * and ffmpeg calls DTS "dca": when dca enumerates, "dts" is advertised too
 * so both spellings gate correctly. Fallback (engine missing/unparsable):
 * the historic literal extended with dts/dca for the pinned build. */
#define AUDIO_DECODE_FALLBACK \
	"\"aac\",\"ac3\",\"mp3\",\"opus\",\"flac\",\"vorbis\",\"dca\",\"dts\""
#define AUDIO_DECODE_MAX 256 /* pinned ffmpeg-patched enumerates 226 audio decoders */

static char audio_decode_json[8192];

static void caps_enum_audio_decoders(void)
{
	int pfd[2], status = 0;
	pid_t pid;
	static char buf[65536]; /* -decoders output measured 27.5 KB on the pinned build */
	char out[sizeof(audio_decode_json)];
	size_t len = 0, o = 0;
	char *p, *nl, *s;
	int count = 0, have_dca = 0;
	ssize_t n;

	out[0] = '\0';
	if (pipe(pfd))
		goto fallback;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		goto fallback;
	}
	if (pid == 0) {
		close(pfd[0]);
		dup2(pfd[1], STDOUT_FILENO);
		dup2(pfd[1], STDERR_FILENO);
		close(pfd[1]);
		execl(cfg.ffmpeg_bin, "ffmpeg", "-hide_banner", "-decoders", (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	while (len < sizeof(buf) - 1) {
		n = read(pfd[0], buf + len, sizeof(buf) - 1 - len);
		if (n <= 0)
			break;
		len += (size_t)n;
	}
	close(pfd[0]);
	waitpid(pid, &status, 0);
	buf[len] = '\0';
	if (len == 0 || (WIFEXITED(status) && WEXITSTATUS(status) == 127))
		goto fallback;

	p = buf;
	while ((nl = strchr(p, '\n')) != NULL) {
		*nl = '\0';
		s = p;
		while (*s == ' ')
			s++;
		if (*s != 'A') { /* column 1: 'A' = audio decoder */
			p = nl + 1;
			continue;
		}
		s++;                    /* skip the type char ... */
		while (*s && *s != ' ') /* ... and the flag column */
			s++;
		while (*s == ' ')
			s++;
		if (count < AUDIO_DECODE_MAX && o + 40 < sizeof(out)) {
			char nm[32];
			size_t l = 0;
			while (*s && *s != ' ' && l < sizeof(nm) - 1) {
				char ch = *s++;
				if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
				    (ch >= '0' && ch <= '9') || ch == '_')
					nm[l++] = ch;
			}
			nm[l] = '\0';
			if (l) {
				if (count)
					out[o++] = ',';
				out[o++] = '"';
				memcpy(out + o, nm, l);
				o += l;
				out[o++] = '"';
				out[o] = '\0';
				count++;
				if (!strcmp(nm, "dca"))
					have_dca = 1;
			}
		}
		p = nl + 1;
	}
	if (!count)
		goto fallback;
	if (have_dca && o + 8 < sizeof(out)) {
		out[o++] = ',';
		out[o++] = '"';
		memcpy(out + o, "dts", 3);
		o += 3;
		out[o++] = '"';
		out[o] = '\0';
	}
	memcpy(audio_decode_json, out, o + 1);
	LOGI("caps: audio_decode enumerated from %s: [%s]", cfg.ffmpeg_bin, audio_decode_json);
	return;

fallback:
	snprintf(audio_decode_json, sizeof(audio_decode_json), "%s", AUDIO_DECODE_FALLBACK);
	LOGW("caps: engine decoder enumeration failed — fallback audio_decode list [%s]",
	     audio_decode_json);
}

static void caps_build(void)
{
	int n = snprintf(caps_json, sizeof(caps_json),
		"{"
		"\"schema\":\"%s\","
		"\"daemon\":{\"name\":\"%s\",\"version\":\"%s\",\"proto_version\":%u},"
		"\"mode\":\"%s\","
		"\"transport\":{\"interface_class\":255,"
		"\"vid_pid_policy\":\"pinned 0x1234:0x0001 (D1; gadget script step 2b + deviceinfo)\","
		"\"bulk_max_packet\":{\"fs\":64,\"hs\":512,\"ss\":1024}},"
		"\"profiles\":{"
		"\"decode\":["
		"{\"codec\":\"h264\",\"engine\":\"v4l2m2m\",\"device\":\"/dev/video0\"},"
		"{\"codec\":\"hevc\",\"engine\":\"v4l2m2m\",\"device\":\"/dev/video0\",\"note\":\"Main10 TBD @G2\"}"
		"],"
		"\"encode\":["
		"{\"codec\":\"h264\",\"engine\":\"v4l2m2m\",\"device\":\"/dev/video1\",\"note\":\"profiles/levels TBD @G2 (venus-enc untested)\"}"
		"],"
		"\"audio_decode\":[%s],"
		"\"audio_encode\":[\"aac\",\"ac3\"],"
		"\"video_copy\":true,"
		"\"audio_encoders\":[\"aac\",\"ac3\"],"
		"\"audio_note\":\"audio_decode enumerated from the running engine at startup (F2); DTS cores decode and re-encode to the profile audio target (r7: aac|ac3) — sources outside the list are converted host-side (GL4)\""
		"},"
		"\"limits\":{"
		"\"max_width\":1920,\"max_height\":1080,\"max_fps\":30,"
		"\"max_video_bitrate_kbps\":8000,"
		"\"max_audio_channels\":6,\"max_audio_bitrate_kbps\":640,"
		"\"max_sessions\":1,"
		"\"input_ring_bytes\":%zu,"
		"\"stat_tick_ms\":%u"
		"},"
		"\"features\":{\"echo_mode\":true,\"seek\":false,\"flush\":true,\"zlp_auto_append\":false},"
		"\"notes\":\"values PROVISIONAL pending D2 encoder proof + G1 speed evidence; schema TODO(H3)\""
		"}",
		CAPS_SCHEMA, TCD_NAME, TCD_VERSION, NJ_VERSION,
		cfg.mode_echo ? "echo" : "transcode",
		audio_decode_json,
		cfg.ring_bytes, cfg.tick_ms);
	if (n < 0 || (size_t)n >= sizeof(caps_json))
		LOGE("capability JSON truncated (snprintf=%d)", n);
}

static void caps_write_file(void)
{
	FILE *f = fopen("/run/nasjelly-tcd-caps.json", "w");
	if (!f) {
		LOGW("cannot write /run/nasjelly-tcd-caps.json: %s", strerror(errno));
		return;
	}
	fputs(caps_json, f);
	fputc('\n', f);
	fclose(f);
}

/* ----------------------------------------------------- minimal JSON in */

/* Deliberately tiny, defensive extractors for the PROVISIONAL control schema
 * (host opens with {"cmd":"open","path":...,"profile":{...}}). They scan for
 * "\"key\"" then read the value token after ':'. Limitations — fine while the
 * schema is provisional, replaced by a real parser at H3 freeze:
 *   - string values are taken VERBATIM up to the closing quote (no unescaping
 *     of \" \\ \uXXXX; NAS paths in the wild don't contain quotes/backslashes);
 *   - nested objects are searched flat by key name (keys are unique across the
 *     open-request shape: cmd/path at top level, profile fields nested);
 *   - malformed input yields "missing"/defaults, never a crash. Payloads are
 *     <= NJ_MAX_PAYLOAD by contract, so scans are inherently bounded. */

static const char *json_find_key(const char *s, size_t len, const char *key)
{
	size_t klen = strlen(key);
	size_t i;

	if (klen + 3 > len)
		return NULL;
	for (i = 0; i + klen + 2 <= len;) {
		if (s[i] == '"') {
			if (!memcmp(s + i + 1, key, klen) && s[i + klen + 1] == '"')
				return s + i + klen + 2; /* just past "key" */
			i += 2; /* fast-path over string interiors */
			continue;
		}
		i++;
	}
	return NULL;
}

static const char *json_skip_to_value(const char *s, const char *end, const char **vstart)
{
	const char *q = s;
	while (q < end && (*q == ' ' || *q == '\t' || *q == ':' || *q == '\n' || *q == '\r'))
		q++;
	if (q >= end)
		return NULL;
	*vstart = q;
	return q;
}

/* Extract a JSON string value; malloc'd NUL-terminated copy or NULL. */
static char *json_get_string(const char *s, size_t len, const char *key)
{
	const char *p = json_find_key(s, len, key);
	const char *end = s + len, *vs;
	size_t vlen;
	char *out;

	if (!p)
		return NULL;
	if (!json_skip_to_value(p, end, &vs))
		return NULL;
	if (*vs != '"')
		return NULL;
	vs++; /* opening quote */
	{
		const char *q = vs;
		while (q < end && *q != '"') {
			if (*q == '\\' && q + 1 < end)
				q++; /* escaped char: skipped verbatim (see limitations) */
			q++;
		}
		if (q >= end)
			return NULL; /* unterminated string */
		vlen = (size_t)(q - vs);
	}
	out = malloc(vlen + 1);
	if (!out)
		return NULL;
	memcpy(out, vs, vlen);
	out[vlen] = '\0';
	return out;
}

/* Extract a JSON integer value; `dflt` when missing/malformed. */
static uint64_t json_get_u64(const char *s, size_t len, const char *key, uint64_t dflt)
{
	const char *p = json_find_key(s, len, key);
	const char *end = s + len, *vs;
	char tmp[33];
	size_t tlen;
	unsigned long long v;

	if (!p)
		return dflt;
	if (!json_skip_to_value(p, end, &vs))
		return dflt;
	if (*vs != '-' && (*vs < '0' || *vs > '9'))
		return dflt;
	tlen = (size_t)(end - vs);
	if (tlen > sizeof(tmp) - 1)
		tlen = sizeof(tmp) - 1;
	memcpy(tmp, vs, tlen);
	tmp[tlen] = '\0';
	v = strtoull(tmp, NULL, 10);
	return (uint64_t)v;
}

/* ------------------------------------------------------------ f_fs glue */

/* FunctionFS findings baked into this daemon (kernel/linux @ 1afdfe0ab,
 * drivers/usb/gadget/function/f_fs.c + Documentation/usb/functionfs*.rst +
 * include/uapi/linux/usb/functionfs.h — full write-up + D1 open questions in
 * README.md):
 *
 *  - CONFIG_USB_FUNCTIONFS (legacy g_ffs.ko) is NOT set for redfin; what IS
 *    built in: CONFIG_USB_CONFIGFS_F_FS=y, CONFIG_USB_LIBCOMPOSITE=y,
 *    CONFIG_CONFIGFS_FS=y, CONFIG_USB_F_FS=y.
 *  - configfs `mkdir functions/ffs.tc` registers an ffs_dev named "tc";
 *    `mount -t functionfs tc <mnt>` ACQUIRES it by name (ffs_fs_get_tree ->
 *    ffs_acquire_dev(fc->source)): the mount source string MUST equal the
 *    configfs instance suffix. Unknown name -> ENOENT; double mount -> EBUSY.
 *  - Writing the v2 descriptor blob to ep0 moves f_fs READ_DESCRIPTORS ->
 *    READ_STRINGS; the strings blob write creates the endpoint files (index
 *    naming "ep%u" WITHOUT FUNCTIONFS_VIRTUAL_ADDR; hex "ep%02x" with it) and
 *    flips configfs `ready` to 1 (desc_ready set in ffs_ready()).
 *  - The gadget binds only once every linked function is ready
 *    (ffs_do_functionfs_bind -> -ENODEV otherwise). Hence the sequencing:
 *    nasjelly-gadget.service leaves the UDC unbound; THIS daemon binds after
 *    the descriptor writes.
 *  - Closing ALL functionfs files disables the function -> ep0 is kept open
 *    for the daemon's whole lifetime.
 *  - No ZLP-enable ioctl in this tree (uapi offers FIFO_STATUS/FIFO_FLUSH/
 *    CLEAR_HALT/REVMAP/DESC/DMABUF only). FUNCTIONFS_CLEAR_HALT (_IO('g',3))
 *    is used for halt recovery; the 15 ms STAT cadence covers the
 *    exact-multiple-of-maxpacket read-stall case (README "ZLP note").
 */

#ifndef FUNCTIONFS_FIFO_FLUSH
#define FUNCTIONFS_FIFO_FLUSH _IO('g', 2)
#endif
#ifndef FUNCTIONFS_CLEAR_HALT
#define FUNCTIONFS_CLEAR_HALT _IO('g', 3)
#endif

#define FFS_DESC_MAGIC_V2   3u
#define FFS_STRINGS_MAGIC   2u
#define FFS_HAS_FS_DESC     1u
#define FFS_HAS_HS_DESC     2u
#define FFS_HAS_SS_DESC     4u

/* Interface/endpoint declaration ("as if the function were the only one", per
 * Documentation/usb/functionfs.rst; the composite renumbers at bind time):
 * vendor-specific interface class 0xFF, bulk OUT 0x01 declared FIRST (becomes
 * ep1), bulk IN 0x82 declared SECOND (becomes ep2) — matching spec D1/D4
 * wording ("bulk OUT ep1 + bulk IN ep2"). The host discovers endpoints by
 * scanning the active configuration for the bulk pair (src/usb_dev.rs
 * open_appliance_io), so concrete numbers are convention, not contract. */
#define TCD_IFACE_CLASS   0xFFu
#define TCD_EP_OUT_ADDR   0x01u
#define TCD_EP_IN_ADDR    0x82u
#define TCD_BULK_ATTR     0x02u

/* ep0 event types (include/uapi/linux/usb/functionfs.h): */
#define EV_BIND           0
#define EV_UNBIND         1
#define EV_ENABLE         2
#define EV_DISABLE        3
#define EV_SETUP          4
#define EV_SUSPEND        5
#define EV_RESUME         6
#define EV_EVENT_LEN      12 /* sizeof(struct usb_functionfs_event): u.setup(8)+type(1)+pad(3) */

static void put_le16(uint8_t *p, uint16_t v) { p[0] = v & 0xFF; p[1] = v >> 8; }
static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF; p[2] = (v >> 16) & 0xFF; p[3] = v >> 24;
}

/* One per-speed section: interface(9) + bulk OUT ep(7) + bulk IN ep(7) = 23 B.
 * USB descriptors are little-endian BY SPEC — independent of the NJ wire
 * protocol's big-endian convention. Do not conflate the two. */
static size_t ffs_section(uint8_t *dst, uint16_t maxps)
{
	uint8_t *s = dst;
	s[0] = 0x09;                    /* bLength */
	s[1] = 0x04;                    /* bDescriptorType = USB_DT_INTERFACE */
	s[2] = 0x00;                    /* bInterfaceNumber (renumbered by composite) */
	s[3] = 0x00;                    /* bAlternateSetting */
	s[4] = 0x02;                    /* bNumEndpoints */
	s[5] = TCD_IFACE_CLASS;         /* bInterfaceClass = vendor specific */
	s[6] = 0x00;                    /* bInterfaceSubClass */
	s[7] = 0x00;                    /* bInterfaceProtocol */
	s[8] = 0x00;                    /* iInterface = 0 => no strings required */
	/* pkgrel-3: bDescriptorType MUST be USB_DT_ENDPOINT (0x05); r2 wrote
	 * 0x07 (copy of bLength) -> kernel ffs_do_single_desc hit
	 * "default: unknown descriptor: 7" -> -EINVAL on the ep0 desc write. */
	s[9] = 0x07; s[10] = 0x05;      /* endpoint descriptor: len=7/type=0x05 */
	s[11] = TCD_EP_OUT_ADDR;        /* bEndpointAddress: OUT ep1 */
	s[12] = TCD_BULK_ATTR;          /* bmAttributes: bulk */
	put_le16(s + 13, maxps);
	s[15] = 0x00;                   /* bInterval (ignored for bulk) */
	s[16] = 0x07; s[17] = 0x05;     /* len=7/type=0x05 */
	s[18] = TCD_EP_IN_ADDR;         /* bEndpointAddress: IN ep2 */
	s[19] = TCD_BULK_ATTR;
	put_le16(s + 20, maxps);
	s[22] = 0x00;
	return 23;
}

/* Complete descriptors blob — written to ep0 in ONE write (the kernel checks
 * head.length == bytes-written; a split blob is rejected). Layout verified
 * against f_fs.c __ffs_data_got_descs @ 1afdfe0ab:
 *   magic LE32=3 | length LE32 | flags LE32 (FS|HS|SS) | fs_count | hs_count |
 *   ss_count (3 records each: interface + 2 endpoints) | fs/hs/ss sections.
 * No EVENTFD / MS-OS / VIRTUAL_ADDR / RW_PROXY flags => no eventfd field and
 * no os_count field (parser reads counts only for flag bits 0..2). */
static size_t ffs_build_desc_blob(uint8_t *dst)
{
	uint8_t *p = dst;
	put_le32(p, FFS_DESC_MAGIC_V2); p += 4;
	put_le32(p, 12 + 12 + 3 * 23);  p += 4; /* length = whole blob = 93 */
	put_le32(p, FFS_HAS_FS_DESC | FFS_HAS_HS_DESC | FFS_HAS_SS_DESC); p += 4;
	put_le32(p, 3); p += 4; /* fs_count */
	put_le32(p, 3); p += 4; /* hs_count */
	put_le32(p, 3); p += 4; /* ss_count */
	ffs_section(p, 64);   p += 23; /* full speed: bulk MPS 64 */
	ffs_section(p, 512);  p += 23; /* high speed: 512 */
	ffs_section(p, 1024); p += 23; /* super speed: 1024 */
	return 12 + 12 + 3 * 23;
}

/* Empty strings blob (no descriptor references a string index):
 * magic LE32=2 | length=16 | str_count=0 | lang_count=0. */
static size_t ffs_build_strings_blob(uint8_t *dst)
{
	put_le32(dst, FFS_STRINGS_MAGIC);
	put_le32(dst + 4, 16);
	put_le32(dst + 8, 0);
	put_le32(dst + 12, 0);
	return 16;
}

/* Write exactly len bytes (short-write/EINTR loop). Returns 0 on success. */
static int write_full(int fd, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	size_t off = 0;
	while (off < len) {
		ssize_t n = write(fd, p + off, len - off);
		if (n > 0) {
			off += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		return -1;
	}
	return 0;
}

static int path_exists(const char *p)
{
	struct stat st;
	return stat(p, &st) == 0;
}

static int read_first_line(const char *path, char *out, size_t outsz)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = read(fd, out, outsz - 1);
	close(fd);
	if (n < 0)
		return -1;
	out[n] = '\0';
	{
		char *nl = strchr(out, '\n');
		if (nl)
			*nl = '\0';
	}
	return 0;
}

/* Ensure configfs is mounted (serial-console.sh step-1 pattern). */
static void ensure_configfs(void)
{
	if (path_exists("/sys/kernel/config/usb_gadget"))
		return;
	if (mount("none", "/sys/kernel/config", "configfs", 0, NULL) == 0) {
		LOGI("mounted configfs at /sys/kernel/config");
		return;
	}
	LOGW("configfs not present and mount failed: %s", strerror(errno));
}

/* Autodiscovery: find the gadget directory that owns functions/<func_name>.
 * Candidates are logged (D1 spike may pin via TCD_GADGET_DIR); "miss" lines
 * are throttled (~once per 30 polls) so the wait loop can't spam the journal. */
static int discover_gadget(char *out, size_t outsz)
{
	const char *base = "/sys/kernel/config/usb_gadget";
	DIR *d = opendir(base);
	struct dirent *de;
	char cand[512];
	int found = 0;
	static unsigned scans = 0;
	int verbose = (++scans % 30) == 1;

	if (!d)
		return -1;
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.')
			continue;
		/* pkgrel-3: the configfs instance dir is "ffs.<suffix>" (mkdir
		 * functions/ffs.tc registers ffs_dev "tc"); pkgrel-2 fixed the
		 * funcpath/ready/self-disable checks but MISSED this discovery
		 * probe, which therefore looked for functions/<suffix> and could
		 * never see the function nasjelly-gadget.sh created -> the daemon
		 * waited forever in wait_for_function() and never bound. */
		snprintf(cand, sizeof(cand), "%s/%s/functions/ffs.%s", base, de->d_name, cfg.func_name);
		if (path_exists(cand)) {
			snprintf(out, outsz, "%s/%s", base, de->d_name);
			LOGI("gadget candidate HIT: %s (owns functions/ffs.%s)", out, cfg.func_name);
			found = 1;
			break;
		}
		if (verbose)
			LOGI("gadget candidate miss: %s (no functions/ffs.%s)", de->d_name, cfg.func_name);
	}
	closedir(d);
	return found ? 0 : -1;
}

/* Autodiscovery: first UDC under /sys/class/udc (all candidates logged). */
static int discover_udc(char *out, size_t outsz)
{
	DIR *d = opendir("/sys/class/udc");
	struct dirent *de;
	int found = 0;

	if (!d) {
		LOGW("cannot open /sys/class/udc: %s", strerror(errno));
		return -1;
	}
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.')
			continue;
		LOGI("UDC candidate: /sys/class/udc/%s", de->d_name);
		if (!found) {
			snprintf(out, outsz, "%s", de->d_name);
			found = 1;
		}
	}
	closedir(d);
	return found ? 0 : -1;
}

/* Mount our functionfs instance. Source string == configfs instance name.
 * Handles daemon-restart leftovers (stale mount => EBUSY): umount, retry. */
static int ffs_mount(void)
{
	FILE *f;

	if (mkdir("/run/nasjelly-tcd", 0755) != 0 && errno != EEXIST)
		LOGW("mkdir /run/nasjelly-tcd: %s", strerror(errno));
	if (mkdir(cfg.mount_point, 0755) != 0 && errno != EEXIST) {
		LOGE("mkdir %s: %s", cfg.mount_point, strerror(errno));
		return -1;
	}
	/* stale-mount detection via /proc/self/mounts */
	f = fopen("/proc/self/mounts", "r");
	if (f) {
		char line[512];
		int stale = 0;
		while (fgets(line, sizeof(line), f))
			if (strstr(line, cfg.mount_point) && strstr(line, "functionfs"))
				stale = 1;
		fclose(f);
		if (stale) {
			LOGW("stale functionfs mount at %s — detaching", cfg.mount_point);
			umount2(cfg.mount_point, MNT_DETACH);
			msleep(200);
		}
	}
	/* pkgrel-3: mount(2) argument order — the function name is the SOURCE
	 * (kernel ffs_fs_get_tree: ffs_acquire_dev(fc->source)); the DATA string
	 * is parsed as fs parameters (no_disconnect/rmode/fmode/mode/uid/gid per
	 * ffs_fs_fs_parameters[] in 7.3-next f_fs.c). Passing the name as data
	 * yielded "functionfs: Unknown parameter 'tc'" -> EINVAL on every mount.
	 * Correct form: mount(<name>, <mnt>, "functionfs", 0, NULL). */
	if (mount(cfg.func_name, cfg.mount_point, "functionfs", 0, NULL) == 0)
		return 0;
	if (errno == EBUSY) {
		LOGW("mount EBUSY — lazy-detach + retry");
		umount2(cfg.mount_point, MNT_DETACH);
		msleep(200);
		if (mount(cfg.func_name, cfg.mount_point, "functionfs", 0, NULL) == 0)
			return 0;
	}
	LOGE("mount functionfs '%s' at %s failed: %s (does functions/ffs.%s exist?)",
	     cfg.func_name, cfg.mount_point, strerror(errno), cfg.func_name);
	return -1;
}

/* --------------------------------------------------------------- engine */

typedef struct {
	const char *video;           /* jellyfin-style lowercase source codec id */
	uint32_t    width, height, fps;
	uint64_t    bitrate_kbps;
	const char *audio_codec;     /* NULL/absent => default AAC stereo */
	uint32_t    audio_channels;
} nj_profile_t;

/* F1 (dev-pass 2026-12-31): session-scoped open profile + sniffed input
 * format. The engine spawn is deferred to the first buffered input bytes
 * (sess_try_start_engine): sess_input_fmt carries the per-session sniff
 * result (EBML -> matroska, 0x47 sync cadence -> mpegts); NULL => ff_start
 * falls back to cfg.input_fmt (legacy behaviour). Both are reset by
 * session_teardown; the strings inside sess_prof are owned by the session. */
static nj_profile_t sess_prof;
static const char *sess_input_fmt;

/* Pluggable transcode-engine vtable (spec §6.2: ffmpeg stands in for M2; M3+
 * may swap in a hand-rolled V4L2 request-API pipeline implementing the same
 * ops — the spec's VIDIOC_REQBUFS-reset teardown maps to fd-close/kill for a
 * subprocess engine, see README "engine teardown mapping"). */
struct nj_engine;
typedef struct nj_engine_ops {
	int    (*start)(struct nj_engine *e, const nj_profile_t *prof);
ssize_t (*feed)(struct nj_engine *e, const uint8_t *data, size_t len); /* -> stdin; <0 hard error */
	size_t (*drain)(struct nj_engine *e, uint8_t *dst, size_t max);    /* <- stdout; 0 = EOF */
	int    (*eof)(const struct nj_engine *e);                          /* stdout exhausted seen */
	void   (*finish_input)(struct nj_engine *e);                       /* close stdin (host EOD) */
	void   (*stop)(struct nj_engine *e);                               /* teardown: TERM/KILL + close */
	void   (*ctx_free)(struct nj_engine *e);
} nj_engine_ops_t;

typedef struct nj_engine {
	const nj_engine_ops_t *ops;
	void *ctx;
	int   started;
	int   input_closed;
	pid_t pid;
} nj_engine_t;

/* ---- ffmpeg implementation ---- */
typedef struct {
	int stdin_w;   /* -> ffmpeg stdin (pipe:0), nonblocking */
	int stdout_r;  /* <- ffmpeg stdout (pipe:1), nonblocking */
	int stderr_r;  /* <- ffmpeg stderr, pumped into the journal */
	pid_t pid;
	int reaped;
	int eof_seen;
} ff_ctx_t;

static void ff_stop(nj_engine_t *e)
{
	ff_ctx_t *c = e->ctx;
	int i;

	if (!c)
		return;
	if (c->stdin_w >= 0) {
		close(c->stdin_w);
		c->stdin_w = -1;
	}
	if (c->pid > 0 && !c->reaped) {
		kill(c->pid, SIGTERM);
		for (i = 0; i < 10; i++) { /* 500 ms grace, then KILL */
			pid_t r = waitpid(c->pid, NULL, WNOHANG);
			if (r == c->pid || r < 0) {
				c->reaped = 1;
				break;
			}
			msleep(50);
		}
		if (!c->reaped) {
			kill(c->pid, SIGKILL);
			waitpid(c->pid, NULL, 0);
			c->reaped = 1;
		}
	}
	if (c->stdout_r >= 0) { close(c->stdout_r); c->stdout_r = -1; }
	if (c->stderr_r >= 0) { close(c->stderr_r); c->stderr_r = -1; }
	e->started = 0;
}

static void ff_ctx_free(nj_engine_t *e)
{
	free(e->ctx);
	e->ctx = NULL;
}

static ssize_t ff_feed(nj_engine_t *e, const uint8_t *data, size_t len)
{
	ff_ctx_t *c = e->ctx;
	ssize_t n;

	if (!c || c->stdin_w < 0 || !len)
		return 0;
	n = write(c->stdin_w, data, len);
	if (n >= 0)
		return n;
	if (errno == EINTR)
		return ff_feed(e, data, len);
	if (errno == EAGAIN || errno == EWOULDBLOCK)
		return 0; /* pipe full: backpressure — retry next iteration */
	LOGE("ffmpeg stdin write failed: %s", strerror(errno));
	return -1; /* hard error (EPIPE: engine died) */
}

static size_t ff_drain(nj_engine_t *e, uint8_t *dst, size_t max)
{
	ff_ctx_t *c = e->ctx;
	ssize_t n;

	if (!c || c->stdout_r < 0)
		return 0;
	n = read(c->stdout_r, dst, max);
	if (n < 0) {
		if (errno == EINTR)
			return ff_drain(e, dst, max);
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			return 0;
		c->eof_seen = 1; /* read error treated as stream end (fatal-ish) */
		return 0;
	}
	if (n == 0)
		c->eof_seen = 1; /* nonblocking read() == 0 is a definitive EOF */
	return (size_t)n;
}

static int ff_eof(const nj_engine_t *e)
{
	const ff_ctx_t *c = e->ctx;
	return !c || c->eof_seen;
}

static void ff_finish_input(nj_engine_t *e)
{
	ff_ctx_t *c = e->ctx;
	if (c && c->stdin_w >= 0 && !e->input_closed) {
		close(c->stdin_w);
		c->stdin_w = -1;
		e->input_closed = 1; /* ffmpeg sees EOF on pipe:0, finalizes, stdout EOF follows */
	}
}

/* argv template (PROVISIONAL — tuned at the D2/G2 encoder proof; extra knobs
 * via TCD_EXTRA_ARGS):
 *   ffmpeg -hide_banner -loglevel warning [extra...] -f <fmt> -i pipe:0
 *          { -c:v h264_v4l2m2m -b:v <N>k [-s WxH] [-r fps]   (default)
 *          | -c:v copy }                                      (r7: video:"copy")
 *          { -c:a <aac|ac3> -ac N | -an } -f matroska pipe:1
 * <fmt> is the PER-SESSION SNIFF result (F1, sess_input_fmt: EBML ->
 * matroska, 0x47 sync cadence -> mpegts), falling back to cfg.input_fmt —
 * the old hard-forced mpegts returned 0 bytes on Matroska input.
 * Matroska (not MP4) on the stdout pipe: streamable, no end-of-file moov.
 * Audio: re-encode to the profile's target (validated against the advertised
 * audio_encoders in handle_open; absent => AAC, spec §11.7); "-an" only when
 * the profile says none/off. Source-codec gating is host-side and honest:
 * caps audio_decode is enumerated from THIS engine at startup (F2 — the
 * pinned ffmpeg-patched build decodes DTS and converts to the target live,
 * campaign row H-c). The r7 copy branch backs tier-1 audio offload (§12.4):
 * the input is an audio-only MPEG-TS slice, so no video ever crosses the USB
 * link. */
static int ff_start(nj_engine_t *e, const nj_profile_t *prof)
{
	ff_ctx_t *c;
	int in_pipe[2], out_pipe[2], err_pipe[2];
	char brbuf[32], sbuf[48], rbuf[16], abuf[16];
	char *argv[48];
	int na = 0, i, nx = 0;
	char *extra[16];
	pid_t pid;
	int video_copy = prof->video && !strcasecmp(prof->video, "copy");

	c = calloc(1, sizeof(*c));
	if (!c)
		return -1;
	c->stdin_w = c->stdout_r = c->stderr_r = -1;
	e->ctx = c;

	if (pipe(in_pipe) || pipe(out_pipe) || pipe(err_pipe)) {
		LOGE("pipe(): %s", strerror(errno));
		ff_ctx_free(e);
		return -1;
	}
	pid = fork();
	if (pid < 0) {
		LOGE("fork(): %s", strerror(errno));
		close(in_pipe[0]); close(in_pipe[1]);
		close(out_pipe[0]); close(out_pipe[1]);
		close(err_pipe[0]); close(err_pipe[1]);
		ff_ctx_free(e);
		return -1;
	}
	if (pid == 0) {
		/* child: wire the three pipes, exec ffmpeg. stderr goes to a pipe
		 * the daemon pumps into the journal (OpenRC background capture of a
		 * daemon's own stderr is unreliable). */
		close(in_pipe[1]);
		close(out_pipe[0]);
		close(err_pipe[1]);
		dup2(in_pipe[0], STDIN_FILENO);
		dup2(out_pipe[1], STDOUT_FILENO);
		dup2(err_pipe[0], STDERR_FILENO);
		close(in_pipe[0]);
		close(out_pipe[1]);
		close(err_pipe[0]);

		argv[na++] = (char *)cfg.ffmpeg_bin;
		argv[na++] = (char *)"-hide_banner";
		argv[na++] = (char *)"-loglevel";
		argv[na++] = (char *)"warning";
		argv[na++] = (char *)"-f";
		argv[na++] = (char *)(sess_input_fmt ? sess_input_fmt : cfg.input_fmt);
		argv[na++] = (char *)"-i";
		argv[na++] = (char *)"pipe:0";
		if (video_copy) {
			/* r7 tier-1 (§12.4): no video re-encode; scale/fps/rate options
			 * are meaningless for a copy and the input may carry no video
			 * stream at all (audio-only MPEG-TS slice). */
			argv[na++] = (char *)"-c:v";
			argv[na++] = (char *)"copy";
		} else {
			argv[na++] = (char *)"-pix_fmt";
			argv[na++] = (char *)"nv12";
			argv[na++] = (char *)"-c:v";
			argv[na++] = (char *)"h264_v4l2m2m";
			/* NB: suffix MUST be 'k' — "%llum" shipped 4000 MEVAGABIT/s to ffmpeg
			 * (parsed as ~4 bit/s, "extremely low" warning). Unit is kbps. */
			snprintf(brbuf, sizeof(brbuf), "%lluk", (unsigned long long)prof->bitrate_kbps);
			argv[na++] = (char *)"-b:v";
			argv[na++] = brbuf;
			if (prof->width && prof->height) {
				snprintf(sbuf, sizeof(sbuf), "%ux%u", prof->width, prof->height);
				argv[na++] = (char *)"-s";
				argv[na++] = sbuf;
			}
			if (prof->fps) {
				snprintf(rbuf, sizeof(rbuf), "%u", prof->fps);
				argv[na++] = (char *)"-r";
				argv[na++] = rbuf;
			}
		}
		if (prof->audio_codec &&
		    (!strcasecmp(prof->audio_codec, "none") || !strcasecmp(prof->audio_codec, "off"))) {
			argv[na++] = (char *)"-an";
		} else {
			/* r7: the profile's audio_codec is the ENCODE target (aac|ac3,
			 * validated in handle_open); absent => engine default AAC. */
			snprintf(abuf, sizeof(abuf), "%u",
			     prof->audio_channels ? prof->audio_channels : 2u);
			argv[na++] = (char *)"-c:a";
			argv[na++] = (char *)(prof->audio_codec ? prof->audio_codec : "aac");
			argv[na++] = (char *)"-ac";
			argv[na++] = abuf;
		}
		/* TCD_OPTS extras go LAST (before the output spec) on purpose: ffmpeg
		 * applies the last occurrence of an option, so verbatim tunables here
		 * override the built-in defaults above (e.g. TCD_OPTS="-c:a ac3 -ac 6"
		 * turns the DTS-into-AAC-stereo default into AC3 5.1). The old position
		 * (ahead of the codec args) made every override silently lose — found
		 * by the Contact-1997 HEVC/DTS test case, normal-os session
		 * 2026-12-31. Crude space split: documented limitation, no quotes. */
		if (cfg.extra_args && *cfg.extra_args) {
			char *s = (char *)cfg.extra_args;
			while (nx < 15 && *s) {
				while (*s == ' ')
					s++;
				if (!*s)
					break;
				extra[nx++] = s;
				while (*s && *s != ' ')
					s++;
				if (*s)
					*s++ = '\0';
			}
			for (i = 0; i < nx; i++)
				argv[na++] = extra[i];
		}
		argv[na++] = (char *)"-f";
		argv[na++] = (char *)"matroska";
		argv[na++] = (char *)"pipe:1";
		argv[na] = NULL;
		execv(cfg.ffmpeg_bin, argv);
		fprintf(stderr, "nasjelly-tcd: execv(%s) failed: %s\n",
			cfg.ffmpeg_bin, strerror(errno));
		_exit(127);
	}
	/* parent */
	close(in_pipe[0]);
	close(out_pipe[1]);
	close(err_pipe[1]);
	fcntl(in_pipe[1], F_SETFL, O_NONBLOCK);
	fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
	fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);
	c->stdin_w = in_pipe[1];
	c->stdout_r = out_pipe[0];
	c->stderr_r = err_pipe[0];
	c->pid = pid;
	c->reaped = 0;
	c->eof_seen = 0;
	e->pid = pid;
	e->started = 1;
	e->input_closed = 0;
	LOGI("engine started: pid %d, input-fmt=%s, target=h264_v4l2m2m %" PRIu64 "kbps, %ux%u@%u, audio=%s",
	     (int)pid, sess_input_fmt ? sess_input_fmt : cfg.input_fmt,
	     prof->bitrate_kbps, prof->width, prof->height, prof->fps,
	     prof->audio_codec ? prof->audio_codec : "aac(default)");
	return 0;
}

static const nj_engine_ops_t ffmpeg_ops = {
	.start        = ff_start,
	.feed         = ff_feed,
	.drain        = ff_drain,
	.eof          = ff_eof,
	.finish_input = ff_finish_input,
	.stop         = ff_stop,
	.ctx_free     = ff_ctx_free,
};

/* ------------------------------------------------------------ daemon state */

static tcd_ring_t in_ring;  /* DATA_IN staging -> engine stdin (echo: -> DATA_OUT) */
static tcd_ring_t out_ring; /* engine stdout staging -> DATA_OUT frames */
static tcd_txq_t  txq;      /* encoded device->host frames -> ep_in writes */

static nj_encoder_t tx_enc; /* OUR device->host flow encoder: independent, starts at 0 */
static pthread_mutex_t tx_lk = PTHREAD_MUTEX_INITIALIZER; /* serializes encoder + tq pushes */

static int fd_ep0 = -1, fd_ep_out = -1, fd_ep_in = -1;
/* Gadget dir captured at function discovery (set by wait_for_function).
 * ffs_teardown() needs it to undo a half-composed composite. */
static char g_gadget[512];
static int selfpipe[2] = {-1, -1};
static volatile sig_atomic_t g_stop = 0;

static nj_engine_t engine = { .ops = &ffmpeg_ops };

/* single-session v1 state machine (max_sessions=1 advertised in caps) */
enum sess_state_e { SESS_IDLE, SESS_ACTIVE, SESS_DRAINING };
static enum sess_state_e sess_state = SESS_IDLE;
static int host_eod;            /* host finished sending the source */
static int input_close_pending; /* close ffmpeg stdin once in_ring is drained */
static uint64_t last_activity_ms, stall_reported_ms;

/* observability counters (periodically journaled) */
static uint64_t ctr_frames_in, ctr_frames_out, ctr_stat_ticks;
static uint64_t ctr_credit_violations, ctr_flush_events, ctr_ctrl_reqs, ctr_err_resp;
static uint64_t ctr_overflow_events;

static void sig_handler(int sig)
{
	(void)sig;
	g_stop = 1;
	if (selfpipe[1] >= 0) {
		char b = 1;
		ssize_t rc = write(selfpipe[1], &b, 1);
		(void)rc;
	}
}

/* --- ep_out read stall guard ----------------------------------------------
 * On-device observation (2026-12-30/31, pmOS redfin): read() on the bulk-OUT
 * epfile can park inside ffs_epfile_io DESPITE O_NONBLOCK (/proc/<pid>/syscall
 * shows the parked read; State S; stack ffs_epfile_io). The park happens mid
 * poll-pass, so nothing behind it runs: no engine pump, no tx pump, no CTRL
 * responses — the host sees silence and tears the session down. SIGTERM also
 * "refuses to stop" because the signal merely EINTRs the parked read and the
 * loop re-enters it.
 *
 * Guard: arm a one-shot SIGALRM (no-op handler, no SA_RESTART) around every
 * ep_out read. A park is broken with EINTR after RX_ALARM_MS; ep_out reads
 * then skip for RX_COOLDOWN_MS so pumps/STATs keep running meanwhile. A ring
 * trace plus the main-loop heartbeat let stat_thread dump what happened if a
 * pass ever exceeds 3 s.
 * Trace codes: 1=read ok (val=bytes) | 2=read error (val=errno) |
 *              3=alarm broke a park (val=episode #) | 4=setitimer arm failed |
 *              5=ep_in write ok (val=bytes) | 6=ep_in write error (val=errno). */
#define RX_ALARM_MS    50
#define RX_COOLDOWN_MS 200
static uint64_t rx_skip_until_ms;  /* cooldown deadline (mono ms) */
static uint64_t rx_park_episodes;  /* parks broken by the alarm */
static uint64_t main_heartbeat_ms; /* updated once per poll pass */
#define RXTRACE_N 32
struct rxtrace_ent { uint64_t ms; int code; long val; };
static struct rxtrace_ent rxtrace[RXTRACE_N];
static int rxtrace_idx;

static void rxtrace_push(int code, long val)
{
	rxtrace[rxtrace_idx].ms   = mono_ms();
	rxtrace[rxtrace_idx].code = code;
	rxtrace[rxtrace_idx].val  = val;
	rxtrace_idx = (rxtrace_idx + 1) % RXTRACE_N;
}

static void sig_alarm_handler(int sig)
{
	(void)sig; /* deliberately empty: the interruption IS the payload */
}

/* Encode + enqueue one device->host frame. The encoder advances ONLY when the
 * frame landed in the tx queue (no seq gaps on drops). Returns:
 *   0 queued | -1 dropped (queue saturated; STAT/EVENT-class expected) |
 *  -2 encode error (payload too large — must not happen internally). */
static int tx_send(uint8_t type, const uint8_t *payload, size_t len)
{
	uint8_t *frame = NULL;
	size_t fl = 0;
	int rc = -2;

	pthread_mutex_lock(&tx_lk);
	if (nj_frame_encode(type, 0, tx_enc.seq, payload, len, &frame, &fl) == NJ_OK) {
		if (txq_push(&txq, frame, fl)) {
			tx_enc.seq++; /* u32 wrap by definition (§4.2) */
			if (type == NJ_TDATAOUT || type == NJ_TEOD ||
			    type == NJ_TCTRLRESP || type == NJ_TEVENT)
				ctr_frames_out++;
			rc = 0;
		} else if (type == NJ_TSTAT || type == NJ_TEVENT) {
			rc = -1; /* advisory: credits re-advertise every tick */
		} else {
			LOGE("tx queue saturated; DROPPED %s frame (%zu bytes) — host stopped reading?",
			     nj_type_name(type) ? nj_type_name(type) : "?", fl);
			rc = -1;
		}
		free(frame);
	} else {
		LOGE("tx encode failed for type 0x%02x (len %zu)", type, len);
	}
	pthread_mutex_unlock(&tx_lk);
	return rc;
}

static void tx_send_stat(void)
{
	uint8_t pay[NJ_STAT_PAYLOAD_LEN];
	size_t free_b = ring_free(&in_ring);
	uint32_t v = free_b > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)free_b;

	pay[0] = (uint8_t)(v >> 24); /* big-endian u32: EXACTLY 4 bytes, replaces the
				      * host ledger — always advertise ground truth */
	pay[1] = (uint8_t)(v >> 16);
	pay[2] = (uint8_t)(v >> 8);
	pay[3] = (uint8_t)v;
	tx_send(NJ_TSTAT, pay, sizeof(pay));
	ctr_stat_ticks++;
}

/* STAT ticker thread: load-bearing for gate G3 — the host sends NO DATA_IN
 * before the first STAT and polls credit every ~5 ms (10 s starvation
 * deadline), so we advertise every ~tick-ms (default 15). */
static void *stat_thread(void *arg)
{
	(void)arg;
	uint64_t last_dump_ms = 0;
	while (!g_stop) {
		msleep(cfg.tick_ms);
		if (g_stop)
			break;
		tx_send_stat();
		/* Main-loop liveness watchdog: a pass stuck >3 s means an epfile op
		 * parked; dump the read trace so the cause lands on record. */
		uint64_t now = mono_ms();
		if (main_heartbeat_ms && now - main_heartbeat_ms > 3000 &&
		    now - last_dump_ms > 10000) {
			last_dump_ms = now;
			LOGW("MAIN LOOP STALLED (>3 s in one pass) — rx trace (oldest first):");
			for (int k = 0; k < RXTRACE_N; k++) {
				const struct rxtrace_ent *e = &rxtrace[(rxtrace_idx + k) % RXTRACE_N];
				LOGW("  +%7llu ms code=%d val=%ld",
				     (unsigned long long)e->ms, e->code, e->val);
			}
		}
	}
	return NULL;
}

/* -------------------------------------------------------- control plane */

static void send_ok(void)
{
	/* NB: the literal is 11 bytes incl. braces — a hardcoded short length here
	 * truncates the JSON and the host fails the parse (malformed CTRL_RESP). */
	static const char ok_json[] = "{\"ok\":true}";
	tx_send(NJ_TCTRLRESP, (const uint8_t *)ok_json, sizeof(ok_json) - 1);
}

static void send_err(const char *why)
{
	char j[320];
	int n = snprintf(j, sizeof(j), "{\"ok\":false,\"error\":\"%.200s\"}", why);
	if (n > 0 && (size_t)n < sizeof(j)) {
		ctr_err_resp++;
		tx_send(NJ_TCTRLRESP, (const uint8_t *)j, (size_t)n);
	}
}

static void send_event(const char *json_body)
{
	tx_send(NJ_TEVENT, (const uint8_t *)json_body, strlen(json_body));
}

static void session_teardown(const char *reason)
{
	if (sess_state == SESS_IDLE)
		return;
	LOGI("session teardown: %s (rx_frames=%" PRIu64 " tx_frames=%" PRIu64 ")",
	     reason, ctr_frames_in, ctr_frames_out);
	if (engine.started) {
		engine.ops->stop(&engine);
		engine.ops->ctx_free(&engine);
		engine.pid = 0;
	}
	ring_reset(&in_ring);
	ring_reset(&out_ring);
	sess_state = SESS_IDLE;
	host_eod = 0;
	input_close_pending = 0;
	stall_reported_ms = 0;
	free((char *)sess_prof.video);
	free((char *)sess_prof.audio_codec);
	memset(&sess_prof, 0, sizeof(sess_prof));
	sess_input_fmt = NULL;
}

/* caps@0.2 (§12.4): the audio encode targets this engine can produce. The
 * host gates tier-1 appliance use on the advertised `audio_encoders`; anything
 * else is refused HERE, before the engine spawns, so a mismatch can never
 * reach ffmpeg — the session stays IDLE (no leak, no watchdog noise) and the
 * host falls back to local conversion (GL4). */
static int audio_target_ok(const char *codec)
{
	if (!codec)
		return 1; /* absent => engine default AAC */
	if (!strcasecmp(codec, "none") || !strcasecmp(codec, "off"))
		return 1;
	return !strcasecmp(codec, "aac") || !strcasecmp(codec, "ac3");
}

/* F3 contract (dev-pass 2026-12-31): the open payload's "path" is
 * INFORMATIONAL. Source bytes always arrive as DATA_IN frames on the bulk-OUT
 * endpoint; the daemon never stats/opens/probes the path and never passes it
 * to the engine — a path that does not exist ON THE PHONE is the normal case
 * (the file lives on the host). Every open therefore gets a CTRL_RESP within
 * milliseconds (ok, busy, or a clean refusal below), so a source-path-shaped
 * CTRL timeout cannot originate from this daemon. Journaled truncated. */
static void handle_open(const char *payload, size_t len)
{
	char *path_s;
	char pathd[128];
	nj_profile_t *prof = &sess_prof;
	char ev[320];

	if (sess_state != SESS_IDLE) {
		send_err("busy"); /* single session v1 */
		return;
	}
	memset(prof, 0, sizeof(*prof));
	prof->video = json_get_string(payload, len, "video");
	prof->audio_codec = json_get_string(payload, len, "audio_codec");
	prof->width = (uint32_t)json_get_u64(payload, len, "width", 0);
	prof->height = (uint32_t)json_get_u64(payload, len, "height", 0);
	prof->fps = (uint32_t)json_get_u64(payload, len, "fps", 0);
	prof->bitrate_kbps = json_get_u64(payload, len, "video_bitrate_kbps", 0);
	prof->audio_channels = (uint32_t)json_get_u64(payload, len, "audio_channels", 0);
	path_s = json_get_string(payload, len, "path");
	if (path_s)
		snprintf(pathd, sizeof(pathd), "%.120s", path_s);
	else
		snprintf(pathd, sizeof(pathd), "?");

	/* Provisional limit enforcement (advertised maxima; real negotiation is
	 * TODO(H3)). Clamps are logged, never silent. */
	if (prof->width > 1920) { LOGW("clamping width %u -> 1920", prof->width); prof->width = 1920; }
	if (prof->height > 1080) { LOGW("clamping height %u -> 1080", prof->height); prof->height = 1080; }
	if (prof->fps > 30) { LOGW("clamping fps %u -> 30", prof->fps); prof->fps = 30; }
	if (prof->bitrate_kbps == 0)
		prof->bitrate_kbps = cfg.def_bitrate_kbps;
	if (prof->bitrate_kbps > 8000) {
		LOGW("clamping bitrate %" PRIu64 " -> 8000 kbps", prof->bitrate_kbps);
		prof->bitrate_kbps = 8000;
	}

	if (cfg.mode_echo) {
		sess_state = SESS_ACTIVE;
		last_activity_ms = mono_ms();
		send_ok();
		LOGI("echo session opened (path=%s)", pathd);
	} else {
		/* §12.4 r7: unsupported audio target => clean error BEFORE the
		 * engine spawns (session stays IDLE; the host falls back locally). */
		if (!audio_target_ok(prof->audio_codec)) {
			char msg[96];
			snprintf(msg, sizeof(msg), "unsupported audio target '%.32s'",
			     prof->audio_codec ? prof->audio_codec : "?");
			LOGW("open refused: %s", msg);
			send_err(msg);
			goto refuse;
		}
		/* F1 (dev-pass 2026-12-31): the engine spawn is DEFERRED — the
		 * first bytes buffered in in_ring sniff the input container
		 * (sess_try_start_engine) before ffmpeg is spawned, so Matroska
		 * and MPEG-TS both work with one daemon. A missing/unexecutable
		 * engine is still a clean synchronous refusal here (the session
		 * stays IDLE — no leak, no watchdog noise). */
		if (access(cfg.ffmpeg_bin, X_OK) != 0) {
			char msg[160];
			snprintf(msg, sizeof(msg), "engine unavailable: %s (%s)",
			     cfg.ffmpeg_bin, strerror(errno));
			LOGW("open refused: %s", msg);
			send_err(msg);
			goto refuse;
		}
		sess_state = SESS_ACTIVE;
		last_activity_ms = mono_ms();
		send_ok();
		snprintf(ev, sizeof(ev),
			 "{\"event\":\"session\",\"state\":\"started\",\"video\":\"%s\",\"audio\":\"%s\"}",
			 prof->video ? prof->video : "?",
			 prof->audio_codec ? prof->audio_codec : "aac");
		send_event(ev);
		LOGI("transcode session opened: path=%s src-video=%s %ux%u@%u audio=%s "
		     "(engine deferred: input sniff)",
		     pathd, prof->video ? prof->video : "?",
		     prof->width, prof->height, prof->fps,
		     prof->audio_codec ? prof->audio_codec : "aac");
	}
	free(path_s);
	return;
refuse:
	free(path_s);
	free((char *)prof->video);
	free((char *)prof->audio_codec);
	memset(prof, 0, sizeof(*prof));
}

static void handle_ctrl_req(const nj_frame_t *f)
{
	char *cmd;

	ctr_ctrl_reqs++;
	cmd = json_get_string((const char *)f->payload, f->payload_len, "cmd");
	if (!cmd) {
		/* malformed JSON (or missing "cmd"): defensive ok:false per contract */
		LOGW("CTRL_REQ without parsable \"cmd\" (%zu bytes)", f->payload_len);
		send_err("malformed request");
		return;
	}
	if (!strcmp(cmd, "open")) {
		handle_open((const char *)f->payload, f->payload_len);
	} else if (!strcmp(cmd, "close")) {
		send_ok();
		session_teardown("ctrl close");
	} else if (!strcmp(cmd, "ping")) {
		send_ok();
	} else if (!strcmp(cmd, "caps")) {
		char *j = malloc(CAPS_JSON_MAX + 64);
		int n;
		if (!j) {
			send_err("oom");
		} else {
			n = snprintf(j, CAPS_JSON_MAX + 64, "{\"ok\":true,\"caps\":%s}", caps_json);
			if (n > 0 && (size_t)n < CAPS_JSON_MAX + 64)
				tx_send(NJ_TCTRLRESP, (const uint8_t *)j, (size_t)n);
			else
				send_err("caps render failed");
			free(j);
		}
	} else {
		char j[160];
		snprintf(j, sizeof(j), "unsupported cmd '%.40s'", cmd);
		send_err(j);
	}
	free(cmd);
}

/* Dispatch one decoded inbound frame (host->device types). */
static void dispatch_frame(nj_frame_t *f)
{
	ctr_frames_in++;
	last_activity_ms = mono_ms();
	switch (f->type) {
	case NJ_TDATAIN:
		if (sess_state == SESS_IDLE && !cfg.mode_echo) {
			/* data before open: defensive drop (host contract: open first) */
			ctr_credit_violations++;
			break;
		}
		if (ring_push(&in_ring, f->payload, f->payload_len) != 0) {
			/* Only reachable if the host overran its own credit ledger —
			 * whole-frame atomicity preserved, violation counted. */
			ctr_credit_violations++;
			LOGW("input ring full: dropped DATA_IN (%zu bytes) — credit violation?",
			     f->payload_len);
		}
		break;
	case NJ_TCTRLREQ:
		handle_ctrl_req(f);
		break;
	case NJ_TSEEK:
		/* Reserved in v1 (host suggests {"pos":byte-offset}). Accept-and-log:
		 * seeking a pipe-fed engine needs container re-probing — M3+.
		 * No response defined in v1 (TODO(H3)). */
		LOGI("SEEK received (reserved/unsupported in v1): %.*s",
		     (int)(f->payload_len > 120 ? 120 : f->payload_len),
		     f->payload ? (const char *)f->payload : "");
		break;
	case NJ_TFLUSH:
		/* Best-effort on session drop (host Session::Drop): discard QUEUED
		 * INPUT. Already-transcoded output still flows to the host. */
		ring_reset(&in_ring);
		ctr_flush_events++;
		LOGI("FLUSH: input ring cleared");
		break;
	case NJ_TEOD:
		host_eod = 1;
		LOGI("EOD from host: finishing the input side");
		/* NB: do NOT close stdin here — in_ring may still hold unfed bytes
		 * (DATA_IN dispatch only buffers; engine_pump feeds later). Closing now
		 * truncates the source and wedges ffmpeg's finalize (observed: rchar
		 * complete, wchar=0, __futex_wait forever). engine_pump closes the
		 * moment the ring drains. */
		if (!cfg.mode_echo && sess_state != SESS_IDLE)
			input_close_pending = 1;
		/* echo mode answers with our EOD once the ring drains (main loop) */
		break;
	default:
		/* device->host types arriving on the OUT endpoint = peer bug or
		 * attack; framing was valid, drop (mirrors host usb_dev.rs). */
		LOGW("unexpected device->host type 0x%02x on rx endpoint: ignored", f->type);
		break;
	}
}

/* ---------------------------------------------------------------- loops */

/* Drain the tx queue into the bulk IN endpoint while it is writable.
 * Writes are capped at TX_WRITE_CHUNK and alarm-guarded exactly like the rx
 * side: on this kernel an epfile op sized beyond the UDC's posted requests
 * never completes (see RXBUF_SZ note), and idle ops park despite O_NONBLOCK
 * until the one-shot SIGALRM breaks them. EINTR here means "park broken":
 * leave the queue intact and retry on a later poll pass. */
#define TX_WRITE_CHUNK 4096
static void pump_tx(void)
{
	static uint8_t buf[128 * 1024];
	size_t n;

	while ((n = txq_peek(&txq, buf, TX_WRITE_CHUNK)) > 0) {
		struct itimerval itv_on  = { { 0, 0 }, { 0, RX_ALARM_MS * 1000 } };
		struct itimerval itv_off = { { 0, 0 }, { 0, 0 } };
		ssize_t w;
		setitimer(ITIMER_REAL, &itv_on, NULL);
		w = write(fd_ep_in, buf, n);
		setitimer(ITIMER_REAL, &itv_off, NULL);
		rxtrace_push(w >= 0 ? 5 : 6, w >= 0 ? (long)w : (long)errno);
		if (w > 0) {
			txq_consume(&txq, (size_t)w);
			continue;
		}
		if (w < 0 && errno == EINTR)
			break;
		if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			break; /* host not reading right now; retry on POLLOUT */
		if (w < 0 && (errno == EPIPE || errno == ENODEV || errno == ESHUTDOWN)) {
			LOGW("ep_in write error %s — clearing halt, resetting tx queue",
			     strerror(errno));
			if (fd_ep_in >= 0)
				ioctl(fd_ep_in, FUNCTIONFS_CLEAR_HALT, 0);
			txq_reset(&txq);
			break;
		}
		LOGE("ep_in write failed: %s", strerror(errno));
		break;
	}
}

/* Frame whatever sits in the output ring as DATA_OUT (chunks <= MAX_PAYLOAD,
 * stamped by OUR encoder). Backpressure-correct: the ring is consumed ONLY
 * after the frame landed in the tx queue; a saturated queue stops this pump,
 * which stops draining ffmpeg stdout, which blocks the encoder. */
static void pump_out_frames(void)
{
	static uint8_t chunk[NJ_MAX_PAYLOAD];

	for (;;) {
		size_t got = ring_peek(&out_ring, chunk, NJ_MAX_PAYLOAD);
		int rc;
		if (!got)
			return;
		rc = tx_send(NJ_TDATAOUT, chunk, got);
		if (rc != 0) {
			if (rc == -2)
				ring_consume(&out_ring, got); /* encode error: skip bytes, never wedge */
			return; /* -1: queue full, leave data buffered */
		}
		ring_consume(&out_ring, got);
	}
}

/* ------------------------------------------------- input sniff (F1) --------
 * Deferred engine spawn: open buffers input without spawning ffmpeg; the
 * first bytes in in_ring pick the demuxer per session, THEN the engine
 * spawns. The sniff only peeks — every byte stays queued for the pump:
 *   EBML magic 1A 45 DF A3           -> matroska
 *   0x47 sync byte every 188 B (x3)  -> mpegts
 *   EOD with < 3 packets buffered, or no magic in the first 64 KiB
 *                                   -> cfg.input_fmt (legacy behaviour)
 */
#define SNIFF_EBML_LEN 4
/* Three 0x47 sync checks at packet starts 0/188/376 => need byte 376,
 * i.e. 2*188+1 bytes buffered (the old 3*188 threshold exceeded the 512-byte
 * peek window and made the TS branch unreachable — found same-day). */
#define SNIFF_TS_LEN   (2 * 188 + 1)
#define SNIFF_GIVEUP   (64 * 1024) /* no-magic cap: fall back, never wait forever */

static void sess_try_start_engine(void)
{
	static uint8_t head[512];
	size_t used = ring_used(&in_ring);
	const char *fmt = NULL;
	const char *why = NULL;

	if (engine.started)
		return;
	if (used == 0 && !host_eod)
		return; /* wait for the first DATA_IN (or an EOD-only session) */

	if (used >= SNIFF_EBML_LEN) {
		size_t got = ring_peek(&in_ring, head, sizeof(head));
		if (got >= SNIFF_EBML_LEN &&
		    !memcmp(head, "\x1a\x45\xdf\xa3", SNIFF_EBML_LEN)) {
			fmt = "matroska";
			why = "EBML magic";
		} else if (got >= SNIFF_TS_LEN && head[0] == 0x47 &&
			   head[188] == 0x47 && head[376] == 0x47) {
			fmt = "mpegts";
			why = "0x47 sync cadence";
		}
	}
	if (!fmt) {
		if (used >= SNIFF_GIVEUP) {
			fmt = cfg.input_fmt;
			why = "no container magic in first 64 KiB";
		} else if (host_eod) {
			fmt = cfg.input_fmt;
			why = "EOD before the sniff window filled";
		} else {
			return; /* more input expected: keep the ring buffered */
		}
	}

	sess_input_fmt = fmt;
	LOGI("input sniff: %zu bytes buffered -> -f %s (%s); spawning engine",
	     used, fmt, why);
	if (engine.ops->start(&engine, &sess_prof) != 0) {
		LOGE("deferred engine start failed (input-fmt=%s)", fmt);
		send_event("{\"event\":\"session\",\"state\":\"engine_error\","
			  "\"reason\":\"deferred engine start failed\"}");
		session_teardown("deferred engine start failed");
	}
}

static void echo_pump(void); /* G3 loopback passthrough (defined near echo_maybe_finish) */

/* Feed the engine from the input ring; pull engine stdout into the output
 * ring. Returns 1 when a hard engine error occurred (caller tears down). */
static int engine_pump(void)
{
	static uint8_t tmp[64 * 1024];
	size_t n;

	if (!engine.started) {
		if (sess_state == SESS_ACTIVE) {
			if (cfg.mode_echo)
				echo_pump(); /* G3 loopback passthrough */
			else
				sess_try_start_engine(); /* F1: sniff, then spawn */
		}
		return 0;
	}

	/* stdout -> output ring (skip reading while nearly full: backpressure) */
	if (ring_free(&out_ring) >= sizeof(tmp) / 2) {
		n = engine.ops->drain(&engine, tmp, sizeof(tmp));
		if (n > 0) {
			if (ring_push(&out_ring, tmp, n) != 0)
				LOGW("output ring overflow (tx backpressure gap?)");
			else
				last_activity_ms = mono_ms();
		} else if (n == (size_t)-1) {
			LOGE("engine stdout read error");
			return 1;
		}
	}
	/* input ring -> engine stdin (feed what the pipe accepts this iteration) */
	if (!engine.input_closed) {
		while (ring_used(&in_ring) > 0) {
			size_t want = ring_used(&in_ring);
			ssize_t w;
			if (want > sizeof(tmp))
				want = sizeof(tmp);
			n = ring_peek(&in_ring, tmp, want);
			w = engine.ops->feed(&engine, tmp, n);
			if (w < 0)
				return 1; /* EPIPE etc.: engine died mid-feed */
			if ((size_t)w == 0)
				break; /* pipe full: wait for writability */
			ring_consume(&in_ring, (size_t)w);
		}
		/* Host said EOD and every buffered byte reached the pipe: NOW closing
		 * stdin gives ffmpeg complete input + clean EOF (see NJ_TEOD note). */
		if (input_close_pending && ring_used(&in_ring) == 0) {
			engine.ops->finish_input(&engine);
			input_close_pending = 0;
			LOGI("input ring drained — stdin closed (ffmpeg finalizing)");
		}
	}
	return 0;
}

/* True when a transcoded session can be finalized: host EOD seen (or ctrl
 * closed handled elsewhere), engine stdout exhausted, output ring drained. */
static int session_finishable(void)
{
	if (sess_state == SESS_IDLE || cfg.mode_echo)
		return 0;
	if (!host_eod || !engine.input_closed)
		return 0;
	if (!engine.ops->eof(&engine))
		return 0;
	return ring_used(&out_ring) == 0;
}

/* G3 loopback data path (was promised by the header/usage/caps but never
 * implemented — found during the F5 dev-pass 2026-12-31: echo sessions took
 * the input and returned NOTHING). DATA_IN bytes ride straight back as
 * DATA_OUT under the same backpressure discipline as the engine path:
 * out_ring full => pump_out_frames stops consuming => we stop copying. */
static void echo_pump(void)
{
	static uint8_t tmp[16 * 1024];
	size_t n, room, w;

	for (;;) {
		room = ring_free(&out_ring);
		if (room < 1024)
			return; /* output backpressure: resume next pass */
		n = ring_peek(&in_ring, tmp, sizeof(tmp));
		if (!n)
			return; /* input drained */
		w = n < room ? n : room;
		if (ring_push(&out_ring, tmp, w) != 0)
			return; /* raced full: resume next pass */
		ring_consume(&in_ring, w);
		last_activity_ms = mono_ms();
		if (w < n)
			return; /* out_ring filled mid-chunk */
	}
}

/* Echo-mode completion: after host EOD, once BOTH rings are empty, answer
 * with our EOD. in_ring alone is NOT enough: bytes still sitting in out_ring
 * have not been framed into DATA_OUT yet, and an EOD queued now would land
 * in the tx FIFO AHEAD of them (ordering violation the host would see as
 * end-of-stream before the tail of the echoed data). With out_ring empty,
 * every echoed byte is already in the tx queue => our EOD follows them. */
static void echo_maybe_finish(void)
{
	if (!cfg.mode_echo || !host_eod)
		return;
	if (ring_used(&in_ring) != 0 || ring_used(&out_ring) != 0)
		return;
	tx_send(NJ_TEOD, NULL, 0);
	LOGI("echo: EOD sent to host (rx=%" PRIu64 " tx=%" PRIu64 ")", ctr_frames_in, ctr_frames_out);
	sess_state = SESS_IDLE;
	host_eod = 0;
	input_close_pending = 0;
}

/* Pump ffmpeg's stderr lines into the journal (encoder debugging for D2/G2). */
static void pump_engine_stderr(void)
{
	static uint8_t buf[4096];
	ssize_t n;
	ff_ctx_t *c;

	if (!engine.started || !engine.ctx)
		return;
	c = engine.ctx;
	if (c->stderr_r < 0)
		return;
	n = read(c->stderr_r, buf, sizeof(buf) - 1);
	if (n <= 0)
		return;
	buf[n] = '\0';
	{
		char *line, *save = NULL;
		for (line = strtok_r((char *)buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
			LOGW("ffmpeg: %s", line);
	}
}

/* Watchdog (spec §6.2: kill stuck sessions; report events to the host). */
static void watchdog_check(void)
{
	uint64_t now = mono_ms();

	if (sess_state == SESS_IDLE)
		return;
	if (now - last_activity_ms < cfg.stall_timeout_ms)
		return;
	if (!stall_reported_ms || now - stall_reported_ms > 5000) {
		char ev[224];
		stall_reported_ms = now;
		snprintf(ev, sizeof(ev),
			 "{\"event\":\"session\",\"state\":\"stalled\","
			 "\"timeout_ms\":%u,\"idle_ms\":%" PRIu64 "}",
			 cfg.stall_timeout_ms, now - last_activity_ms);
		send_event(ev);
		LOGW("watchdog: session stalled (no progress for %" PRIu64 " ms) — tearing down",
		     now - last_activity_ms);
	}
	session_teardown("watchdog: no progress");
}

/* Read + log ep0 events (BIND/UNBIND/ENABLE/DISABLE/SETUP/SUSPEND/RESUME).
 * ep0 must stay open for the daemon's lifetime (closing ALL functionfs files
 * disables the function). Vendor control requests are not used in v1 — the
 * control plane rides bulk OUT — so SETUP events are informational only. */
static void pump_ep0_events(void)
{
	uint8_t buf[256];
	ssize_t n = read(fd_ep0, buf, sizeof(buf));
	size_t i, full;

	if (n <= 0)
		return;
	full = (size_t)n / EV_EVENT_LEN;
	for (i = 0; i < full; i++) {
		uint8_t ty = buf[i * EV_EVENT_LEN + 8];
		const char *name =
			ty == EV_BIND ? "BIND" :
			ty == EV_UNBIND ? "UNBIND" :
			ty == EV_ENABLE ? "ENABLE" :
			ty == EV_DISABLE ? "DISABLE" :
			ty == EV_SETUP ? "SETUP" :
			ty == EV_SUSPEND ? "SUSPEND" :
			ty == EV_RESUME ? "RESUME" : NULL;
		LOGI("ep0 event: %s (raw %u)%s", name ? name : "?", ty,
		     ty == EV_UNBIND ? " — host released the interface; expect rebind traffic" : "");
	}
	if ((size_t)n % EV_EVENT_LEN)
		LOGW("ep0: %zu trailing partial event bytes (ignored)", (size_t)n % EV_EVENT_LEN);
}

/* ------------------------------------------------------------- ep setup */

static int open_ep(const char *path, const char *what)
{
	int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		LOGE("open %s (%s) failed: %s", path, what, strerror(errno));
	return fd;
}

/* Wait for the configfs function to exist (nasjelly-gadget.service creates
 * it). Patient + verbose: the daemon must survive service-order races and
 * recover whenever the gadget appears. */
static int wait_for_function(char *gadget_out, size_t gosz)
{
	char gpath[512], funcpath[600];
	unsigned tries = 0;

	for (;;) {
		ensure_configfs();
		if (cfg.gadget_dir) {
			snprintf(gpath, sizeof(gpath), "%s", cfg.gadget_dir);
		} else if (discover_gadget(gadget_out, gosz) == 0) {
			snprintf(gpath, sizeof(gpath), "%s", gadget_out);
		} else {
			gpath[0] = '\0';
		}
		if (gpath[0]) {
			/* configfs instance dir is "ffs.<suffix>" (mkdir functions/ffs.tc
			 * registers ffs_dev "tc"; the mount SOURCE stays the bare suffix) */
			snprintf(funcpath, sizeof(funcpath), "%s/functions/ffs.%s", gpath, cfg.func_name);
			if (path_exists(funcpath)) {
				if (gadget_out && gosz)
					snprintf(gadget_out, gosz, "%s", gpath);
				/* remember for ffs_teardown()'s self-disable fallback */
				snprintf(g_gadget, sizeof(g_gadget), "%s", gpath);
				LOGI("function functions/ffs.%s present in %s", cfg.func_name, gpath);
				return 0;
			}
		}
		tries++;
		if (tries % 10 == 1)
			LOGI("waiting for configfs functions/ffs.%s (try %u) — is nasjelly-gadget enabled?",
			     cfg.func_name, tries);
		msleep(tries < 60 ? 1000 : 5000);
	}
}

/* Full FunctionFS bring-up: wait function -> mount -> ep0 -> descriptors ->
 * strings (kernel creates ep1/ep2 + ready=1) -> optional UDC bind. */
static int ffs_setup(void)
{
	char gadget[512] = "";
	uint8_t blob[256];
	size_t n;
	char p_ep0[600], p_out[600], p_in[600];
	int tries;

	if (wait_for_function(gadget, sizeof(gadget)) != 0)
		return -1;
	if (ffs_mount() != 0)
		return -1;

	snprintf(p_ep0, sizeof(p_ep0), "%s/ep0", cfg.mount_point);
	if (cfg.ep_ctl)
		snprintf(p_ep0, sizeof(p_ep0), "%s", cfg.ep_ctl);
	snprintf(p_out, sizeof(p_out), "%s/ep1", cfg.mount_point);
	if (cfg.ep_out)
		snprintf(p_out, sizeof(p_out), "%s", cfg.ep_out);
	snprintf(p_in, sizeof(p_in), "%s/ep2", cfg.mount_point);
	if (cfg.ep_in)
		snprintf(p_in, sizeof(p_in), "%s", cfg.ep_in);

	fd_ep0 = open_ep(p_ep0, "ep0 events/setup");
	if (fd_ep0 < 0)
		return -1;
	/* ep0 stays open permanently (see header comment). */

	/* Descriptor blob + strings blob, each in ONE write (the kernel checks
	 * head.length == bytes-written; a split blob is rejected). */
	n = ffs_build_desc_blob(blob);
	if (write_full(fd_ep0, blob, n) != 0) {
		LOGE("descriptor blob write failed: %s", strerror(errno));
		return -1;
	}
	n = ffs_build_strings_blob(blob);
	if (write_full(fd_ep0, blob, n) != 0) {
		LOGE("strings blob write failed: %s", strerror(errno));
		return -1;
	}
	LOGI("wrote f_fs descriptors (iface class 0x%02x, bulk OUT 0x%02x + bulk IN 0x%02x) + empty strings to ep0",
	     TCD_IFACE_CLASS, TCD_EP_OUT_ADDR, TCD_EP_IN_ADDR);

	/* ep1/ep2 appear as part of the strings write; verify + log every node. */
	for (tries = 0; tries < 50 && !(path_exists(p_out) && path_exists(p_in)); tries++)
		msleep(100);
	{
		DIR *d = opendir(cfg.mount_point);
		struct dirent *de;
		if (d) {
			while ((de = readdir(d)))
				if (de->d_name[0] == 'e' && de->d_name[1] == 'p')
					LOGI("functionfs node: %s/%s", cfg.mount_point, de->d_name);
			closedir(d);
		}
	}

	fd_ep_out = open_ep(p_out, "bulk OUT host->device (we READ)");
	fd_ep_in = open_ep(p_in, "bulk IN device->host (we WRITE)");
	if (fd_ep_out < 0 || fd_ep_in < 0)
		return -1;

	/* configfs `ready` sanity check (informational; desc_ready was set by
	 * ffs_ready() during the strings write). */
	{
		char rpath[600], val[32];
		snprintf(rpath, sizeof(rpath), "%s/functions/ffs.%s/ready", gadget, cfg.func_name);
		if (read_first_line(rpath, val, sizeof(val)) == 0)
			LOGI("configfs functions/%s ready=%s", cfg.func_name, val);
		else
			LOGW("cannot read %s: %s", rpath, strerror(errno));
	}

	/* UDC bind: the composite binds only once ALL linked functions are ready.
	 * ffs became ready above, so bind NOW — nasjelly-gadget deliberately left
	 * the UDC unbound (README: sequencing). Idempotent: skip if already bound. */
	if (!cfg.no_bind) {
		char udc[280] = "", cur[280] = "", udcp[600];

		if (cfg.udc_name) {
			snprintf(udc, sizeof(udc), "%s", cfg.udc_name);
		} else if (discover_udc(udc, sizeof(udc)) != 0) {
			LOGE("no UDC under /sys/class/udc — cannot bind (set TCD_UDC?)");
			return -1;
		}
		snprintf(udcp, sizeof(udcp), "%s/UDC", gadget);
		if (read_first_line(udcp, cur, sizeof(cur)) == 0 && cur[0]) {
			LOGI("UDC already bound to '%s' — leaving as-is", cur);
		} else {
			char bindval[300];
			int fd;
			fd = open(udcp, O_WRONLY | O_CLOEXEC);
			if (fd < 0) {
				LOGE("open %s: %s", udcp, strerror(errno));
				return -1;
			}
			/* ONE write of "name\n" (configfs parses per-write; two writes
			 * would attempt the bind twice). */
			snprintf(bindval, sizeof(bindval), "%s\n", udc);
			if (write_full(fd, bindval, strlen(bindval)) != 0) {
				LOGE("UDC bind write failed: %s", strerror(errno));
				close(fd);
				return -1;
			}
			close(fd);
			LOGI("bound gadget %s to UDC %s — composite (rndis + ffs) enumerating", gadget, udc);
		}
	} else {
		LOGI("--no-bind: skipping UDC bind (external orchestration)");
	}
	return 0;
}

/* Self-disable fallback (follow-up to f5a80b3): when bring-up has failed for
 * good, take OUR function out of the composite so whatever is left (the
 * proven rndis rescue link) can bind again. A configfs composite refuses to
 * bind while ANY linked function is not ready (-ENODEV from
 * ffs_do_functionfs_bind) — a dead ffs.tc must not hold the rescue path
 * hostage. Best-effort throughout: every step logs and continues. Not used
 * on SIGTERM shutdown (there the function stays composed; only a FAILED
 * bring-up self-disables). */
static void ffs_teardown(void)
{
	char p[600], cur[280];
	DIR *cd;
	struct dirent *de;
	int have_mount = 0;

	if (fd_ep0 >= 0) { close(fd_ep0); fd_ep0 = -1; }
	if (fd_ep_out >= 0) { close(fd_ep_out); fd_ep_out = -1; }
	if (fd_ep_in >= 0) { close(fd_ep_in); fd_ep_in = -1; }

	/* 1. detach our mount if one exists (lazy: closing the ep files above
	 *    released the acquisition; MNT_DETACH survives a busy tree). */
	{
		FILE *f = fopen("/proc/self/mounts", "r");
		if (f) {
			char line[512];
			while (fgets(line, sizeof(line), f))
				if (strstr(line, cfg.mount_point) && strstr(line, "functionfs"))
					have_mount = 1;
			fclose(f);
		}
	}
	if (have_mount) {
		if (umount2(cfg.mount_point, MNT_DETACH) == 0)
			LOGI("self-disable: detached %s", cfg.mount_point);
		else
			LOGW("self-disable: cannot detach %s: %s", cfg.mount_point, strerror(errno));
	}

	if (!g_gadget[0]) {
		LOGW("self-disable: gadget dir unknown (never discovered) — nothing to undo");
		return;
	}

	/* 2. unlink functions/ffs.<name> from every configuration first:
	 *    rmdir on a still-linked function fails with EBUSY. */
	if ((cd = opendir(g_gadget))) { /* configs */
		while ((de = readdir(cd))) {
			char cdir[600], link[700];
			if (de->d_name[0] == '.')
				continue;
			snprintf(cdir, sizeof(cdir), "%s/configs/%s", g_gadget, de->d_name);
			snprintf(link, sizeof(link), "%s/ffs.%s", cdir, cfg.func_name);
			if (!path_exists(link))
				continue;
			if (unlink(link) == 0)
				LOGI("self-disable: unlinked ffs.%s from %s", cfg.func_name, cdir);
			else
				LOGW("self-disable: unlink %s: %s", link, strerror(errno));
		}
		closedir(cd);
	}

	/* 3. remove the configfs instance itself. */
	snprintf(p, sizeof(p), "%s/functions/ffs.%s", g_gadget, cfg.func_name);
	if (rmdir(p) == 0)
		LOGI("self-disable: removed configfs functions/ffs.%s", cfg.func_name);
	else
		LOGW("self-disable: rmdir %s: %s", p, strerror(errno));

	/* 4. restore enumeration for what remains: rebind the UDC only when it
	 *    is currently unbound (a healthy bind owns its own lifecycle). */
	snprintf(p, sizeof(p), "%s/UDC", g_gadget);
	if (read_first_line(p, cur, sizeof(cur)) == 0 && cur[0]) {
		LOGI("self-disable: UDC already bound to '%s' — leaving as-is", cur);
	} else {
		char udc[280], bindval[300];
		int fd;
		if (cfg.udc_name)
			snprintf(udc, sizeof(udc), "%s", cfg.udc_name);
		else if (discover_udc(udc, sizeof(udc)) != 0) {
			LOGW("self-disable: no UDC to rebind — rescue composite stays down until manual bind");
			return;
		}
		fd = open(p, O_WRONLY | O_CLOEXEC);
		if (fd < 0) {
			LOGW("self-disable: open %s: %s", p, strerror(errno));
			return;
		}
		snprintf(bindval, sizeof(bindval), "%s\n", udc);
		if (write_full(fd, bindval, strlen(bindval)) == 0)
			LOGI("self-disable: rebound %s to UDC %s — remaining composite enumerating", g_gadget, udc);
		else
			LOGW("self-disable: UDC rebind failed: %s", strerror(errno));
		close(fd);
	}

	/* The host never saw a link, so an EVENT frame cannot ride it — this
	 * syslog line IS the event (journal: `journalctl -t nasjelly-tcd`). */
	LOGE("EVENT self-disable: ffs.%s removed after failed bring-up; rescue path restored (manual rerun: rc-service nasjelly-tcd start)", cfg.func_name);
}

/* ----------------------------------------------------------------- main */

/* Per-read slice for the bulk-OUT endpoint. MUST stay small: the UDC posts
 * endpoint requests in fixed (~4 KiB-class) chunks, and a read larger than a
 * posted request NEVER completes on this kernel (observed: 64 KiB reads park
 * forever with rx_frames=2 while 4 KiB reads drain the whole source). The
 * alarm guard below covers idle parks; do not raise this without re-testing. */
#define RXBUF_SZ 4096

/* ------------------------------------------------------------- engine id */

/* Log the resolved transcode engine (binary path + its first '-version'
 * line) once at daemon startup — plan Phase 2 requirement
 * (docs/PLAN-2026-12-31-normal-os.md): ops debugging always starts with
 * "which ffmpeg did we actually get" (distro ffmpeg vs the packaged
 * ffmpeg-patched is exactly the kind of drift this catches). Cheap
 * and NON-FATAL: a missing/unreadable engine must not stop the daemon
 * (echo mode still works; `apk add` recovery later needs no reflash).
 * Skipped entirely in echo mode, where the engine is never spawned. */
static void log_engine_banner(void)
{
	int pfd[2], status = 0;
	pid_t pid;
	char buf[192];
	char *nl;
	ssize_t n;

	if (cfg.mode_echo)
		return;
	if (pipe(pfd)) {
		LOGW("engine probe: pipe(): %s", strerror(errno));
		return;
	}
	pid = fork();
	if (pid < 0) {
		LOGW("engine probe: fork(): %s", strerror(errno));
		close(pfd[0]);
		close(pfd[1]);
		return;
	}
	if (pid == 0) {
		close(pfd[0]);
		dup2(pfd[1], STDOUT_FILENO);
		dup2(pfd[1], STDERR_FILENO);
		close(pfd[1]);
		execl(cfg.ffmpeg_bin, "ffmpeg", "-version", (char *)NULL);
		_exit(127); /* exec failed: parent sees empty output */
	}
	close(pfd[1]);
	n = read(pfd[0], buf, sizeof(buf) - 1);
	close(pfd[0]);
	waitpid(pid, &status, 0);
	if (n <= 0 || (WIFEXITED(status) && WEXITSTATUS(status) == 127)) {
		LOGW("engine %s: '%s -version' produced no output (missing or not executable?)",
		     cfg.ffmpeg_bin, cfg.ffmpeg_bin);
		return;
	}
	buf[n] = '\0';
	nl = strchr(buf, '\n');
	if (nl)
		*nl = '\0';
	LOGI("engine: %s (%s)", cfg.ffmpeg_bin, buf);
}

int main(int argc, char **argv)
{
	pthread_t stat_tid;
	struct pollfd pfds[8];
	uint8_t *rxbuf;
	nj_decoder_t dec;
	int nfds, i;
	uint64_t last_summary_ms;

	parse_args(argc, argv);
	openlog(TCD_NAME, LOG_PID | LOG_NDELAY, LOG_DAEMON);
	signal(SIGPIPE, SIG_IGN); /* write() to a dead endpoint must return EPIPE, not kill us */

	/* shutdown signalling */
	if (pipe(selfpipe)) {
		LOGE("pipe(selfpipe): %s", strerror(errno));
		return 1;
	}
	fcntl(selfpipe[0], F_SETFL, O_NONBLOCK);
	fcntl(selfpipe[1], F_SETFL, O_NONBLOCK);
	{
		struct sigaction sa;
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = sig_handler;
		sigemptyset(&sa.sa_mask);
		sa.sa_flags = 0; /* no SA_RESTART: interrupt poll() */
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
		sigaction(SIGHUP, &sa, NULL);
		/* NB: separate handler — sig_handler would set g_stop (shutdown)! */
		sa.sa_handler = sig_alarm_handler;
		sigaction(SIGALRM, &sa, NULL);
	}

	caps_enum_audio_decoders(); /* F2: caps audio_decode mirrors the real engine */
	caps_build();
	caps_write_file();
	LOGI("%s %s starting: mode=%s tick=%ums ring=%zuMiB stall=%ums mount=%s func=%s",
	     TCD_NAME, TCD_VERSION, cfg.mode_echo ? "echo" : "transcode",
	     cfg.tick_ms, cfg.ring_bytes >> 20, cfg.stall_timeout_ms,
	     cfg.mount_point, cfg.func_name);
	log_engine_banner();

	if (ring_init(&in_ring, cfg.ring_bytes) || ring_init(&out_ring, 4u * 1024 * 1024) ||
	    txq_init(&txq, TXQ_CAP)) {
		LOGE("ring/txq allocation failed");
		return 1;
	}
	nj_encoder_init(&tx_enc);
	nj_decoder_init(&dec);
	rxbuf = malloc(RXBUF_SZ);
	if (!rxbuf) {
		LOGE("rx buffer alloc failed");
		return 1;
	}

	/* FunctionFS bring-up with bounded retries (function-wait inside is
	 * unbounded on purpose: the gadget service may be enabled late). */
	{
		int attempt;
		for (attempt = 1; ; attempt++) {
			if (ffs_setup() == 0)
				break;
			if (attempt >= 10) {
				LOGE("FunctionFS setup failed %d times — self-disabling", attempt);
				ffs_teardown();
				return 1;
			}
			LOGW("FunctionFS setup failed (attempt %d/10) — retrying in 3 s", attempt);
			msleep(3000);
			/* reset any half-open fds from the failed attempt */
			if (fd_ep0 >= 0) { close(fd_ep0); fd_ep0 = -1; }
			if (fd_ep_out >= 0) { close(fd_ep_out); fd_ep_out = -1; }
			if (fd_ep_in >= 0) { close(fd_ep_in); fd_ep_in = -1; }
		}
	}

	/* Link-up: first STAT immediately (unblocks the host's credit gate) +
	 * capability EVENT (schema TODO(H3)). */
	tx_send_stat();
	{
		char *ev = malloc(strlen(caps_json) + 64);
		if (ev) {
			snprintf(ev, strlen(caps_json) + 64,
				 "{\"event\":\"capabilities\",\"caps\":%s}", caps_json);
			send_event(ev);
			free(ev);
		}
	}

	pthread_create(&stat_tid, NULL, stat_thread, NULL);
	pthread_setname_np(stat_tid, "tcd-stat");
	LOGI("ready: STAT ticker every %u ms; waiting for host CTRL/frames", cfg.tick_ms);

	main_heartbeat_ms = last_summary_ms = mono_ms();
	while (!g_stop) {
		nfds = 0;
		/* shutdown wake-up */
		pfds[nfds].fd = selfpipe[0];
		pfds[nfds].events = POLLIN;
		pfds[nfds].revents = 0;
		nfds++;
		/* ep0 events (kept open; don't stop polling per uapi docs) */
		if (fd_ep0 >= 0) {
			pfds[nfds].fd = fd_ep0;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}
		/* tx: bulk IN writability — registered BEFORE rx on purpose: the revents
		 * scan is linear, so an rx-side stall can never starve device->host
		 * output within a pass. */
		if (fd_ep_in >= 0) {
			pfds[nfds].fd = fd_ep_in;
			pfds[nfds].events = POLLOUT;
			pfds[nfds].revents = 0;
			nfds++;
		}
		/* rx: bulk OUT (host -> device) */
		if (fd_ep_out >= 0) {
			pfds[nfds].fd = fd_ep_out;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}
		/* engine pipes */
		if (engine.started && engine.ctx) {
			ff_ctx_t *c = engine.ctx;
			if (c->stdout_r >= 0) {
				pfds[nfds].fd = c->stdout_r;
				pfds[nfds].events = POLLIN;
				pfds[nfds].revents = 0;
				nfds++;
			}
			if (c->stdin_w >= 0 && !engine.input_closed) {
				pfds[nfds].fd = c->stdin_w;
				pfds[nfds].events = POLLOUT;
				pfds[nfds].revents = 0;
				nfds++;
			}
			if (c->stderr_r >= 0) {
				pfds[nfds].fd = c->stderr_r;
				pfds[nfds].events = POLLIN;
				pfds[nfds].revents = 0;
				nfds++;
			}
		}

		if (poll(pfds, nfds, 100) < 0) {
			if (errno == EINTR)
				continue;
			LOGE("poll(): %s", strerror(errno));
			break;
		}
		main_heartbeat_ms = mono_ms(); /* liveness beat for the stat watchdog */

		for (i = 0; i < nfds; i++) {
			int fd = pfds[i].fd, rv = pfds[i].revents;
			if (!rv)
				continue;
			if (fd == selfpipe[0]) {
				g_stop = 1;
				continue;
			}
			if (fd == fd_ep0) {
				if (rv & POLLIN)
					pump_ep0_events();
				if (rv & (POLLERR | POLLHUP))
					LOGW("ep0 POLLERR/HUP — continuing (event source)");
				continue;
			}
			if (fd == fd_ep_out) {
				if (!(rv & POLLIN)) {
					if (rv & (POLLERR | POLLHUP)) {
						LOGW("ep_out error/halt \u2014 clear_halt + decoder resync");
						ioctl(fd_ep_out, FUNCTIONFS_CLEAR_HALT, 0);
						nj_decoder_init(&dec); /* fresh buffer; resync happens naturally */
					}
					continue;
				}
				if (mono_ms() < rx_skip_until_ms)
					continue; /* park cooldown: keep the other fds flowing */
				/* Alarm-guarded read: a park inside ffs_epfile_io (observed on
				 * this kernel despite O_NONBLOCK) is broken by the one-shot
				 * SIGALRM; see sig_alarm_handler. */
				/* NB field order: itimerval = { it_interval, it_value } — a
			 * one-shot needs value set and interval ZERO (first cut had these
			 * swapped and the alarm never fired). */
				struct itimerval itv_on  = { { 0, 0 }, { 0, RX_ALARM_MS * 1000 } };
				struct itimerval itv_off = { { 0, 0 }, { 0, 0 } };
				if (setitimer(ITIMER_REAL, &itv_on, NULL) < 0)
					rxtrace_push(4, (long)errno); /* arm failed — parks won't break */
				ssize_t n = read(fd_ep_out, rxbuf, RXBUF_SZ);
				setitimer(ITIMER_REAL, &itv_off, NULL);
				rxtrace_push(n >= 0 ? 1 : 2, n >= 0 ? (long)n : (long)errno);
				if (n > 0) {
					nj_decoder_feed(&dec, rxbuf, (size_t)n);
					for (;;) {
						nj_frame_t f;
						int rc = nj_decoder_next(&dec, &f);
						if (rc == NJ_FRAME) {
							dispatch_frame(&f);
							nj_frame_free(&f);
						} else if (rc == NJ_NEEDMORE) {
							break;
						} else if (rc == NJ_ERR_OVERFLOW) {
							ctr_overflow_events++;
							LOGW("decoder flood guard tripped (> %d KiB buffered) \u2014 buffer discarded",
							     NJ_MAX_BUFFERED >> 10);
							break;
						} else {
							LOGE("decoder internal error %d", rc);
							break;
						}
					}
				} else if (n == 0) {
					/* spurious zero read; ignore */
				} else if (errno == EINTR) {
					/* Either the alarm broke a park or a benign signal hit a
					 * pending read \u2014 indistinguishable, both harmless. Cool
					 * down ep_out briefly so pumps/STATs keep running. */
					rx_park_episodes++;
					rx_skip_until_ms = mono_ms() + RX_COOLDOWN_MS;
					rxtrace_push(3, (long)rx_park_episodes);
					if ((rx_park_episodes % 25) == 1)
						LOGW("ep_out read parked \u2014 SIGALRM broke it after %d ms (episode #%llu)",
						     RX_ALARM_MS, (unsigned long long)rx_park_episodes);
				} else if (errno == EAGAIN || errno == EWOULDBLOCK) {
					/* latched POLLIN with nothing buffered: harmless here */
				} else {
					LOGW("ep_out read error: %s", strerror(errno));
					ioctl(fd_ep_out, FUNCTIONFS_CLEAR_HALT, 0);
				}
				continue;
			}
			if (fd == fd_ep_in) {
				if (rv & POLLOUT)
					pump_tx();
				if (rv & (POLLERR | POLLHUP)) {
					LOGW("ep_in error/hup — clear_halt + tx reset");
					ioctl(fd_ep_in, FUNCTIONFS_CLEAR_HALT, 0);
					txq_reset(&txq);
				}
				continue;
			}
			/* engine fds: the generic pump below handles whichever fired */
		}

		/* unconditional pumps (cheap; keep flows moving between events) */
		if (engine_pump()) {
			char ev[192];
			snprintf(ev, sizeof(ev),
				 "{\"event\":\"session\",\"state\":\"engine_error\"}");
			send_event(ev);
			session_teardown("engine hard error");
		}
		pump_engine_stderr();
		pump_out_frames();
		pump_tx();
		echo_maybe_finish();
		/* engine died without the host finishing: abort cleanly (host sees the
		 * stream end without our EOD -> H4 failover territory either way). */
		if (!cfg.mode_echo && sess_state != SESS_IDLE && engine.started && engine.ctx &&
		    engine.ops->eof(&engine) && !host_eod &&
		    ring_used(&out_ring) == 0 && txq_len(&txq) == 0) {
			send_event("{\"event\":\"session\",\"state\":\"engine_error\","
				 "\"reason\":\"stdout EOF before host EOD\"}");
			LOGW("engine exited before host EOD — aborting session");
			session_teardown("engine early exit");
		}
		if (!cfg.mode_echo && session_finishable()) {
			tx_send(NJ_TEOD, NULL, 0); /* ordered after queued DATA_OUT (single FIFO) */
			send_event("{\"event\":\"session\",\"state\":\"finished\"}");
			LOGI("transcode session finished: rx=%" PRIu64 " tx=%" PRIu64 " flush=%" PRIu64,
			     ctr_frames_in, ctr_frames_out, ctr_flush_events);
			session_teardown("natural finish");
		}
		watchdog_check();

		/* periodic journal summary (observability during G3 runs) */
		{
			uint64_t now = mono_ms();
			if (now - last_summary_ms > 60000) {
				last_summary_ms = now;
				LOGI("counters: rx=%" PRIu64 " tx=%" PRIu64 " stat=%" PRIu64
				     " viol=%" PRIu64 " flush=%" PRIu64 " ctrl=%" PRIu64
				     " errresp=%" PRIu64 " resync=%" PRIu64 " unk=%" PRIu64
				     " overflow=%" PRIu64 " txq=%zu ring_free=%zu",
				     ctr_frames_in, ctr_frames_out, ctr_stat_ticks,
				     ctr_credit_violations, ctr_flush_events, ctr_ctrl_reqs,
				     ctr_err_resp, dec.resyncs, dec.unknown_skipped,
				     ctr_overflow_events, txq_len(&txq), ring_free(&in_ring));
			}
		}
	}

	/* ---- clean shutdown ---- */
	LOGI("shutting down");
	session_teardown("shutdown");
	pthread_join(stat_tid, NULL);
	/* Unmounting functionfs (or closing all its fds) disables the function:
	 * the host observes a clean disconnect — the G5 failover trigger. */
	if (fd_ep0 >= 0) close(fd_ep0);
	if (fd_ep_out >= 0) close(fd_ep_out);
	if (fd_ep_in >= 0) close(fd_ep_in);
	if (selfpipe[0] >= 0) close(selfpipe[0]);
	if (selfpipe[1] >= 0) close(selfpipe[1]);
	umount2(cfg.mount_point, MNT_DETACH);
	nj_decoder_free(&dec);
	free(rxbuf);
	ring_destroy(&in_ring);
	ring_destroy(&out_ring);
	txq_destroy(&txq);
	closelog();
	LOGI("bye");
	return 0;
}

/*
 * pcm-meter: frame-aligning jitter buffer between librespot and snapserver, with
 * instrumentation for dropouts.
 *
 *   librespot --backend pipe | pcm-meter | (stdout pipe) snapserver process://
 *
 * Alignment: only whole 3528-byte blocks are written (one 20 ms snapserver chunk at
 * 44100:16:2, under PIPE_BUF so each write is atomic, even non-blocking). snapserver
 * 0.26 zero-pads a partially read chunk, which misaligns every later sample if the
 * partial read ended mid-frame.
 *
 * Priming: after a skip or seek, librespot restarts the stream from the network and,
 * on a Pi Zero, at first delivers it slower than real time (measured: ~0.7 s of audio
 * in 2.7 s). Passed straight through, snapserver pads every gap with silence and the
 * result is a garble of fragments for 1-5 s. So when the pipe into snapserver runs
 * dry, pcm-meter holds the output until PCM_METER_PRIME_MS (default 1000) of audio is
 * buffered and then releases it continuously: one clean pause instead of a garble.
 * In steady playback it passes audio straight through (it reads only while its
 * buffer is nearly empty), so it adds no latency to skips or pauses.
 *
 * Logged as "[meter] ..." lines to the container log (snapserver's stdout, i.e.
 * /proc/1/fd/1, because our own stdout is the PCM pipe). One line per event, not per
 * dry moment: on a Pi Zero, log volume itself costs CPU (containerd copies it).
 *   GAP      the pipe into snapserver ran dry while audio was flowing: snapserver
 *            pads silence. Logged when it ends, with how long and how it resumed.
 *   SILENCE  librespot itself output a run of digital silence inside the stream
 *   START/STOP  audio started or stopped flowing (play, pause)
 *   STATS    summary every STATS_S seconds while audio flows
 *
 * Playback state: "playing" or "idle" is written to $PCM_METER_STATE_FILE (if set) on
 * each START/STOP, for the sound-supervisor's master election. Only on transitions,
 * so it costs nothing while playing. Polling snapserver's JSON-RPC every 4 s for this
 * instead made snapclient hard-resync (audible jumps) on a Pi Zero.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define BLOCK 3528              /* 20 ms at 44100 Hz, 16 bit, stereo */
#define BYTES_PER_MS 176.4
#define RING_BLOCKS 250         /* 5 s: room for any prime */
#define POLL_MS 5
#define IDLE_MS 1500            /* no input for this long (while wanted): stopped */
#define SILENT_LEVEL 4          /* |sample| at or under this is silence */
#define SILENCE_MIN_BLOCKS 3    /* 60 ms */
#define STATS_S 30

static FILE *logf;
static const char *state_file;

static void write_state(const char *state) {
  if (!state_file) return;
  char tmp[512];
  snprintf(tmp, sizeof tmp, "%s.tmp", state_file);
  FILE *f = fopen(tmp, "w");
  if (!f) return;
  fprintf(f, "%s\n", state);
  fclose(f);
  rename(tmp, state_file); /* atomic: readers never see a half-written file */
}

static double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static void logmsg(const char *fmt, ...) {
  struct timespec ts;
  struct tm tm;
  char stamp[32];
  va_list ap;
  clock_gettime(CLOCK_REALTIME, &ts);
  localtime_r(&ts.tv_sec, &tm);
  strftime(stamp, sizeof stamp, "%H:%M:%S", &tm);
  fprintf(logf, "[meter] %s.%03ld ", stamp, ts.tv_nsec / 1000000);
  va_start(ap, fmt);
  vfprintf(logf, fmt, ap);
  va_end(ap);
  fputc('\n', logf);
  fflush(logf);
}

static int out_fill(void) {
  int n = -1;
  if (ioctl(STDOUT_FILENO, FIONREAD, &n) < 0) return -1;
  return n;
}

static int block_silent(const unsigned char *b) {
  const int16_t *s = (const int16_t *)b;
  for (int i = 0; i < BLOCK / 2; i++)
    if (s[i] > SILENT_LEVEL || s[i] < -SILENT_LEVEL) return 0;
  return 1;
}

/* Ring of whole blocks. rd and scan always sit on block boundaries and RING is a
 * multiple of BLOCK, so a block never straddles the wrap. */
#define RING (RING_BLOCKS * BLOCK)
static unsigned char ring[RING];
static size_t rd, wr, len; /* byte offsets / bytes buffered */
static size_t scan;        /* next block to check for silence */
static size_t unscanned;   /* bytes after scan */

int main(void) {
  logf = fopen("/proc/1/fd/1", "w");
  if (!logf) logf = stderr;

  state_file = getenv("PCM_METER_STATE_FILE");
  if (state_file && !*state_file) state_file = NULL;
  write_state("idle");

  const char *pe = getenv("PCM_METER_PRIME_MS");
  long prime_ms = pe && *pe ? strtol(pe, NULL, 10) : 1000;
  if (prime_ms < 0) prime_ms = 0;
  size_t prime_bytes = (size_t)(prime_ms / 20) * BLOCK;
  if (prime_bytes > RING - 2 * BLOCK) prime_bytes = RING - 2 * BLOCK;

  int fl = fcntl(STDOUT_FILENO, F_GETFL);
  fcntl(STDOUT_FILENO, F_SETFL, fl | O_NONBLOCK);
  int pipe_sz = fcntl(STDOUT_FILENO, F_GETPIPE_SZ);
  logmsg("ready: output pipe %.0f ms, prime %ld ms after a gap", pipe_sz / BYTES_PER_MS,
         (long)(prime_bytes / BYTES_PER_MS));

  int in_open = 1;
  int flowing = 0;        /* audio has been arriving */
  int priming = 1;        /* holding output until prime_bytes are buffered */
  double last_in = 0;     /* last input, or last time we were not asking for input */
  double flow_start = 0;
  unsigned long long flow_bytes = 0;

  int gap = 0;            /* pipe to snapserver is empty while flowing */
  double gap_since = 0;
  long silent_run = 0;

  double stats_t = now_ms();
  unsigned long long win_bytes = 0;
  int win_min_fill = 1 << 30;
  long win_gaps = 0, win_silences = 0;
  double win_gap_ms = 0;

  for (;;) {
    double t = now_ms();
    int fill = flowing ? out_fill() : -1;

    /* Gap: the pipe to snapserver is empty while audio flows (and not at a stop). */
    if (flowing && fill >= 0) {
      if (fill < win_min_fill) win_min_fill = fill;
      if (fill == 0 && len < BLOCK && !gap) {
        gap = 1;
        gap_since = t;
        if (prime_bytes && !priming) priming = 1;
      }
    }

    /* Release: enough buffered, or input ended / stopped (play what is left). */
    if (priming && (len >= prime_bytes || len >= RING - 2 * BLOCK ||
                    ((!in_open || !flowing) && len > 0))) {
      priming = 0;
    }

    /* Output: whole blocks while not priming. */
    while (!priming && len >= BLOCK) {
      ssize_t w = write(STDOUT_FILENO, ring + rd, BLOCK);
      if (w < 0) {
        if (errno == EINTR) continue;
        if (errno == EAGAIN) break;
        goto out; /* snapserver went away */
      }
      rd = (rd + BLOCK) % RING;
      len -= BLOCK;
      if (gap) {
        gap = 0;
        win_gaps++;
        win_gap_ms += t - gap_since;
        logmsg("GAP %.0f ms of silence (pipe to snapserver ran dry), resumed with %.0f ms "
               "buffered%s", t - gap_since, (len + BLOCK) / BYTES_PER_MS,
               prime_bytes ? " after priming" : "");
      }
    }

    if (!in_open && len < BLOCK) break; /* drained */

    /* Input: freely while priming (up to the ring), else only to keep a block or two
     * ready, so librespot is held back by the pipe exactly as without pcm-meter. */
    size_t want_max = priming ? RING - BLOCK : 2 * BLOCK;
    int want_in = in_open && len < want_max;
    if (!want_in) last_in = t;

    struct pollfd pfd[2] = {
        {.fd = STDIN_FILENO, .events = want_in ? POLLIN : 0},
        {.fd = STDOUT_FILENO, .events = (!priming && len >= BLOCK) ? POLLOUT : 0},
    };
    int pr = poll(pfd, 2, POLL_MS);
    t = now_ms();
    if (pr < 0 && errno != EINTR) break;

    if (want_in && (pfd[0].revents & (POLLIN | POLLHUP))) {
      size_t room = want_max - len; /* never buffer more than we asked for */
      size_t span = RING - wr;
      if (span > room) span = room;
      ssize_t r = read(STDIN_FILENO, ring + wr, span);
      if (r < 0 && (errno == EINTR || errno == EAGAIN)) continue;
      if (r <= 0) {
        in_open = 0; /* librespot exited: drain what we have, then exit */
        continue;
      }
      if (!flowing) {
        flowing = 1;
        write_state("playing");
        flow_start = t;
        flow_bytes = 0;
        logmsg("START audio flowing%s", last_in > 0 ? "" : " (first)");
      }
      last_in = t;
      wr = (wr + (size_t)r) % RING;
      len += (size_t)r;
      flow_bytes += (unsigned long long)r;
      win_bytes += (unsigned long long)r;

      /* Silence detection on each newly completed block. */
      unscanned += (size_t)r;
      while (unscanned >= BLOCK) {
        if (block_silent(ring + scan)) {
          silent_run++;
        } else {
          if (silent_run >= SILENCE_MIN_BLOCKS) {
            win_silences++;
            logmsg("SILENCE librespot output %ld ms of digital silence, then sound",
                   silent_run * 20);
          }
          silent_run = 0;
        }
        scan = (scan + BLOCK) % RING;
        unscanned -= BLOCK;
      }
    } else if (flowing && t - last_in >= IDLE_MS) {
      flowing = 0;
      gap = 0;
      write_state("idle");
      double secs = (last_in - flow_start) / 1000;
      logmsg("STOP audio stopped (%.1f s flowed, librespot rate %.2fx realtime)", secs,
             secs > 0 ? flow_bytes / BYTES_PER_MS / (last_in - flow_start) : 0.0);
      if (prime_bytes) priming = 1; /* the next start primes too */
    }

    if (t - stats_t >= STATS_S * 1000.0) {
      if (win_bytes > 0)
        logmsg("STATS %ds: in %.1f s audio, min pipe %.0f ms, gaps %ld (%.0f ms silent), "
               "silences %ld",
               STATS_S, win_bytes / BYTES_PER_MS / 1000,
               win_min_fill == (1 << 30) ? -1.0 : win_min_fill / BYTES_PER_MS, win_gaps,
               win_gap_ms, win_silences);
      stats_t = t;
      win_bytes = 0;
      win_min_fill = 1 << 30;
      win_gaps = win_silences = 0;
      win_gap_ms = 0;
    }
  }
out:
  write_state("idle");
  logmsg("exit: input closed or snapserver gone");
  return 0;
}

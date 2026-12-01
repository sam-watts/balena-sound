/*
 * pcm-meter: frame-aligning pass-through between librespot and snapserver, with
 * instrumentation for dropouts.
 *
 *   librespot --backend pipe | pcm-meter | (stdout pipe) snapserver process://
 *
 * Alignment (what `dd bs=3528 iflag=fullblock` did): only whole 3528-byte blocks are
 * written (one 20 ms snapserver chunk at 44100:16:2, under PIPE_BUF so each write is
 * atomic). snapserver 0.26 zero-pads a partially read chunk, which misaligns every
 * later sample if the partial read ended mid-frame.
 *
 * Instrumentation, logged as "[meter] ..." lines to the container log (snapserver's
 * stdout, i.e. /proc/1/fd/1, because our own stdout is the PCM pipe):
 *   STALL    librespot produced nothing for >= STALL_MS while a track was flowing
 *   LOW      the pipe into snapserver fell under LOW_BYTES (40 ms of audio);
 *            logged when it starts and when it recovers
 *   DRY      that pipe was empty: snapserver reads nothing and pads silence there,
 *            which is an audible gap. Normal for a moment after a skip or pause,
 *            a dropout mid-track.
 *   SILENCE  librespot itself output a run of digital silence inside the stream
 *   START/STOP  audio started or stopped flowing (play, pause, skip)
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
#define POLL_MS 5
#define STALL_MS 100
#define LOW_BYTES (2 * BLOCK)   /* 40 ms */
#define IDLE_MS 1500            /* no input for this long: playback stopped */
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

static int write_all(const unsigned char *p, size_t n) {
  while (n > 0) {
    ssize_t w = write(STDOUT_FILENO, p, n);
    if (w < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    p += w;
    n -= (size_t)w;
  }
  return 0;
}

int main(void) {
  logf = fopen("/proc/1/fd/1", "w");
  if (!logf) logf = stderr;

  state_file = getenv("PCM_METER_STATE_FILE");
  if (state_file && !*state_file) state_file = NULL;
  write_state("idle");

  int pipe_sz = fcntl(STDOUT_FILENO, F_GETPIPE_SZ);
  logmsg("ready: block %d bytes, output pipe %d bytes (%.0f ms)", BLOCK, pipe_sz,
         pipe_sz > 0 ? pipe_sz / BYTES_PER_MS : 0.0);

  static unsigned char buf[BLOCK * 16];
  size_t have = 0;

  int flowing = 0;              /* audio has been arriving */
  double last_in = 0;           /* time of last input */
  double flow_start = 0;
  unsigned long long flow_bytes = 0;

  /* pipe-level episodes */
  int low = 0, dry = 0;
  double low_since = 0, dry_since = 0;
  int low_min = 0;

  /* silence run inside the stream */
  long silent_run = 0;

  /* stats window */
  double stats_t = now_ms();
  unsigned long long win_bytes = 0;
  double win_max_gap = 0;
  int win_min_fill = 1 << 30;
  long win_stalls = 0, win_low = 0, win_dry = 0, win_silences = 0;

  struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN};

  for (;;) {
    int pr = poll(&pfd, 1, POLL_MS);
    double t = now_ms();

    /* Pipe into snapserver, sampled every POLL_MS while audio flows. */
    if (flowing) {
      int fill = out_fill();
      if (fill >= 0) {
        if (fill < win_min_fill) win_min_fill = fill;
        if (fill < LOW_BYTES) {
          if (!low) {
            low = 1; low_since = t; low_min = fill;
            logmsg("LOW pipe to snapserver under %.0f ms (%.0f ms queued)",
                   LOW_BYTES / BYTES_PER_MS, fill / BYTES_PER_MS);
          }
          if (fill < low_min) low_min = fill;
        } else if (low && fill >= 2 * LOW_BYTES) { /* hysteresis: no flapping */
          low = 0; win_low++;
          logmsg("LOW ended after %.0f ms (min %.0f ms queued)", t - low_since,
                 low_min / BYTES_PER_MS);
        }
        if (fill == 0) {
          if (!dry) {
            dry = 1; dry_since = t;
            logmsg("DRY pipe to snapserver empty: snapserver pads silence until audio resumes");
          }
        } else if (dry && fill >= LOW_BYTES) {
          dry = 0; win_dry++;
          logmsg("DRY ended: %.0f ms gap in the audio  <-- DROPOUT (unless a skip)", t - dry_since);
        }
      }
    }

    if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
      ssize_t r = read(STDIN_FILENO, buf + have, sizeof buf - have);
      if (r < 0 && errno == EINTR) continue;
      if (r <= 0) break; /* librespot exited */

      double gap = last_in > 0 ? t - last_in : 0;
      if (!flowing) {
        flowing = 1;
        write_state("playing");
        flow_start = t;
        flow_bytes = 0;
        logmsg("START audio flowing%s", last_in > 0 ? "" : " (first)");
        if (last_in > 0) logmsg("      (after %.1f s without input)", gap / 1000);
      } else {
        if (gap > win_max_gap) win_max_gap = gap;
        if (gap >= STALL_MS) {
          int fill = out_fill();
          win_stalls++;
          logmsg("STALL librespot silent for %.0f ms mid-stream (pipe to snapserver then %.0f ms)",
                 gap, fill >= 0 ? fill / BYTES_PER_MS : -1.0);
        }
      }
      last_in = t;
      have += (size_t)r;
      flow_bytes += (unsigned long long)r;
      win_bytes += (unsigned long long)r;

      size_t whole = have - have % BLOCK;
      for (size_t off = 0; off < whole; off += BLOCK) {
        if (block_silent(buf + off)) {
          silent_run++;
        } else {
          if (silent_run >= SILENCE_MIN_BLOCKS) {
            win_silences++;
            logmsg("SILENCE librespot output %ld ms of digital silence, then sound",
                   silent_run * 20);
          }
          silent_run = 0;
        }
      }
      if (whole && write_all(buf, whole) < 0) break; /* snapserver went away */
      memmove(buf, buf + whole, have - whole);
      have -= whole;
      /* Time blocked on a full output pipe is backpressure, not librespot stalling. */
      last_in = now_ms();
    } else if (flowing && t - last_in >= IDLE_MS) {
      flowing = 0;
      write_state("idle");
      double secs = (last_in - flow_start) / 1000;
      logmsg("STOP audio stopped (%.1f s flowed, librespot rate %.2fx realtime)", secs,
             secs > 0 ? flow_bytes / BYTES_PER_MS / (last_in - flow_start) : 0.0);
      low = 0;
      dry = 0;
    }

    if (t - stats_t >= STATS_S * 1000.0) {
      if (win_bytes > 0)
        logmsg("STATS %ds: in %.1f s audio, max input gap %.0f ms, min pipe %.0f ms, "
               "stalls %ld, low %ld, dry %ld, silences %ld",
               STATS_S, win_bytes / BYTES_PER_MS / 1000, win_max_gap,
               win_min_fill == (1 << 30) ? -1.0 : win_min_fill / BYTES_PER_MS,
               win_stalls, win_low, win_dry, win_silences);
      stats_t = t;
      win_bytes = 0; win_max_gap = 0; win_min_fill = 1 << 30;
      win_stalls = win_low = win_dry = win_silences = 0;
    }
  }
  write_state("idle");
  logmsg("exit: input closed or snapserver gone");
  return 0;
}

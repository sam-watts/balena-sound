/*
 * alsa-watch: watch the sound card's playback buffer from the kernel side and log
 * anything that would be an audible dropout, with CPU context.
 *
 * Reads /proc/asound/<card>/pcm0p/sub0/{status,hw_params} every TICK_MS. That is the
 * kernel's view, so it catches underruns even when snapclient recovers from them
 * silently. Logged as "[alsa] ..." lines on stdout (the container log):
 *
 *   OPEN/CLOSE  snapclient opened or closed the card (with buffer/period sizes)
 *   STATE       PCM state changed (XRUN = the card ran out of audio: a dropout)
 *   RESTART     the stream was retriggered while open: an XRUN that snapclient
 *               recovered from faster than one tick (still a dropout)
 *   LOW         queued audio fell under a quarter of the buffer (close to an XRUN)
 *   HWSTALL     the card's hardware pointer stopped moving while RUNNING
 *   LATE        this watcher woke >= LATE_MS late: the CPU is starved, and
 *               snapclient (same priority) is being starved too
 *   STATS       summary every STATS_S seconds while playing
 *
 * Event lines carry CPU busy %, CPU pressure (PSI) and the top processes over the
 * last few seconds when /proc shows host processes (pid: host).
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TICK_MS 10
#define LATE_MS 40
#define HWSTALL_MS 60
#define STATS_S 30
#define MAXPROC 1024
#define SNAP_MS 5000            /* process scan interval, for "top" on events */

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
  printf("[alsa] %s.%03ld ", stamp, ts.tv_nsec / 1000000);
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  putchar('\n');
  fflush(stdout);
}

static int read_file(const char *path, char *buf, size_t n) {
  FILE *f = fopen(path, "r");
  if (!f) return -1;
  size_t r = fread(buf, 1, n - 1, f);
  fclose(f);
  buf[r] = 0;
  return (int)r;
}

static long field(const char *text, const char *key) {
  const char *p = strstr(text, key);
  if (!p) return -1;
  p = strchr(p, ':');
  return p ? strtol(p + 1, NULL, 10) : -1;
}

/* ---- CPU context ---- */
struct cpu { unsigned long long user, nice, sys, idle, iowait, irq, sirq, steal; };
static struct cpu cpu_prev;
static double cpu_busy = -1, cpu_sys = 0, cpu_sirq = 0;

static void cpu_sample(void) {
  char buf[512];
  struct cpu c = {0};
  if (read_file("/proc/stat", buf, sizeof buf) <= 0) return;
  sscanf(buf, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &c.user, &c.nice, &c.sys,
         &c.idle, &c.iowait, &c.irq, &c.sirq, &c.steal);
  unsigned long long tp = cpu_prev.user + cpu_prev.nice + cpu_prev.sys + cpu_prev.idle +
                          cpu_prev.iowait + cpu_prev.irq + cpu_prev.sirq + cpu_prev.steal;
  unsigned long long tc = c.user + c.nice + c.sys + c.idle + c.iowait + c.irq + c.sirq + c.steal;
  if (tp && tc > tp) {
    double d = (double)(tc - tp);
    cpu_busy = 100.0 * (d - (double)(c.idle - cpu_prev.idle) - (double)(c.iowait - cpu_prev.iowait)) / d;
    cpu_sys = 100.0 * (double)(c.sys - cpu_prev.sys) / d;
    cpu_sirq = 100.0 * (double)(c.sirq + c.irq - cpu_prev.sirq - cpu_prev.irq) / d;
  }
  cpu_prev = c;
}

static double psi_avg10(void) {
  char buf[256];
  if (read_file("/proc/pressure/cpu", buf, sizeof buf) <= 0) return -1;
  const char *p = strstr(buf, "avg10=");
  return p ? atof(p + 6) : -1;
}

/* Per-process CPU over the last second, for "who was running" on an event. */
struct proc { int pid; unsigned long long ticks; char name[24]; };
static struct proc snap[MAXPROC];
static int nsnap;
static double snap_t; /* when snap was taken */

static int read_procs(struct proc *out, int max) {
  DIR *d = opendir("/proc");
  if (!d) return 0;
  struct dirent *e;
  int n = 0;
  char path[300], buf[512];
  while ((e = readdir(d)) && n < max) {
    if (!isdigit((unsigned char)e->d_name[0])) continue;
    snprintf(path, sizeof path, "/proc/%s/stat", e->d_name);
    if (read_file(path, buf, sizeof buf) <= 0) continue;
    char *l = strchr(buf, '('), *r = strrchr(buf, ')');
    if (!l || !r) continue;
    unsigned long long ut = 0, st = 0;
    /* after ") " : state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime */
    if (sscanf(r + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2)
      continue;
    out[n].pid = atoi(e->d_name);
    out[n].ticks = ut + st;
    size_t len = (size_t)(r - l - 1);
    if (len >= sizeof out[n].name) len = sizeof out[n].name - 1;
    memcpy(out[n].name, l + 1, len);
    out[n].name[len] = 0;
    n++;
  }
  closedir(d);
  return n;
}

static void top_procs(char *out, size_t n) {
  static struct proc cur[MAXPROC];
  int nc = read_procs(cur, MAXPROC);
  struct { long d; int i; } best[3] = {{-1, -1}, {-1, -1}, {-1, -1}};
  for (int i = 0; i < nc; i++) {
    long d = -1;
    for (int j = 0; j < nsnap; j++)
      if (snap[j].pid == cur[i].pid) { d = (long)(cur[i].ticks - snap[j].ticks); break; }
    if (d <= 0) continue;
    for (int k = 0; k < 3; k++)
      if (d > best[k].d) {
        memmove(&best[k + 1], &best[k], sizeof best[0] * (size_t)(2 - k));
        best[k].d = d; best[k].i = i;
        break;
      }
  }
  out[0] = 0;
  long hz = sysconf(_SC_CLK_TCK);
  double secs = (now_ms() - snap_t) / 1000.0;
  if (secs < 0.1) secs = 0.1;
  for (int k = 0; k < 3 && best[k].i >= 0; k++) {
    char part[64];
    snprintf(part, sizeof part, "%s%s %.0f%%", k ? ", " : "", cur[best[k].i].name,
             best[k].d * 100.0 / (hz > 0 ? hz : 100) / secs);
    strncat(out, part, n - strlen(out) - 1);
  }
}

static double last_ctx = -1e9;
static const char *context(double t, int with_top) {
  static char buf[256];
  char top[160] = "";
  if (with_top && t - last_ctx > SNAP_MS) { top_procs(top, sizeof top); last_ctx = t; }
  char psi[32] = "";
  double p = psi_avg10();
  if (p >= 0) snprintf(psi, sizeof psi, " psi10 %.1f", p);
  snprintf(buf, sizeof buf, "| cpu %.0f%% (sys %.0f%% irq %.0f%%)%s%s%s", cpu_busy, cpu_sys,
           cpu_sirq, psi, top[0] ? " top: " : "", top);
  return buf;
}

int main(int argc, char **argv) {
  const char *dir = argc > 1 ? argv[1] : "/proc/asound/dac/pcm0p/sub0";
  char status_path[384], params_path[384];
  snprintf(status_path, sizeof status_path, "%s/status", dir);
  snprintf(params_path, sizeof params_path, "%s/hw_params", dir);

  char buf[1024], state[32] = "", prev_state[32] = "closed";
  char trigger[64] = "", prev_trigger[64] = "";
  long rate = 44100, buffer = 0, period = 0;
  double fpms = 44.1; /* frames per ms */

  int is_open = 0, have_params = 0;
  long last_hw = -1;
  double hw_moved = 0;
  int hwstall = 0;
  int low = 0;
  double low_since = 0;
  long low_min = 0;

  double stats_t = now_ms(), cpu_t = 0, next = now_ms();
  long win_min_delay = -1, win_xrun = 0, win_restart = 0, win_low = 0, win_late = 0;
  double win_max_late = 0;
  int playing_seen = 0;

  logmsg("watching %s every %d ms", dir, TICK_MS);

  for (;;) {
    next += TICK_MS;
    double t = now_ms();
    double late = 0;
    if (next > t) {
      struct timespec ts = {0, (long)((next - t) * 1e6)};
      nanosleep(&ts, NULL);
      t = now_ms();
      /* Only sleep overshoot counts: the scheduler kept us waiting. Time spent on our
       * own work (e.g. the process scan) is not CPU starvation. */
      late = t - next;
    } else {
      next = t; /* behind because of our own work: resync */
    }
    if (late >= TICK_MS) next = t; /* resync rather than burst-catch-up */

    if (t - cpu_t >= 1000) { cpu_sample(); cpu_t = t; }
    /* The /proc scan is the watcher's main cost on a Pi Zero: every SNAP_MS only. */
    if (t - snap_t >= SNAP_MS) { nsnap = read_procs(snap, MAXPROC); snap_t = now_ms(); }

    if (read_file(status_path, buf, sizeof buf) <= 0) continue;

    if (strncmp(buf, "closed", 6) == 0) {
      if (is_open) {
        is_open = 0;
        if (low) { low = 0; }
        logmsg("CLOSE card closed");
      }
      strcpy(prev_state, "closed");
      continue;
    }

    sscanf(buf, "state: %31s", state);
    const char *tp = strstr(buf, "trigger_time:");
    if (tp) sscanf(tp, "trigger_time: %63s", trigger);
    long delay = field(buf, "delay");
    long hw = field(buf, "hw_ptr");

    if (!is_open) {
      is_open = 1;
      have_params = 0;
      logmsg("OPEN card opened");
      strcpy(prev_trigger, trigger);
      last_hw = hw;
      hw_moved = t;
    }

    /* hw_params are only set once the PCM leaves OPEN (SETUP/PREPARED/RUNNING). */
    if (!have_params && strcmp(state, "OPEN") != 0) {
      char p[512];
      if (read_file(params_path, p, sizeof p) > 0 && field(p, "buffer_size") > 0) {
        have_params = 1;
        rate = field(p, "rate");
        buffer = field(p, "buffer_size");
        period = field(p, "period_size");
        if (rate > 0) fpms = rate / 1000.0;
        logmsg("PARAMS rate %ld, buffer %ld frames (%.0f ms), period %ld frames (%.0f ms)",
               rate, buffer, buffer / fpms, period, period / fpms);
      }
    }

    if (strcmp(state, prev_state) != 0) {
      if (strcmp(state, "XRUN") == 0) win_xrun++;
      logmsg("STATE %s -> %s%s %s", prev_state, state,
             strcmp(state, "XRUN") == 0 ? "  <-- DROPOUT: card ran out of audio" : "",
             strcmp(state, "XRUN") == 0 ? context(t, 1) : "");
      strcpy(prev_state, state);
      hw_moved = t;
      last_hw = hw;
    }

    if (strcmp(trigger, prev_trigger) != 0) {
      if (prev_trigger[0] && playing_seen) {
        win_restart++;
        logmsg("RESTART stream retriggered while open (XRUN recovery or resync)  <-- DROPOUT %s",
               context(t, 1));
      }
      strcpy(prev_trigger, trigger);
    }

    if (strcmp(state, "RUNNING") == 0) {
      playing_seen = 1;
      if (delay >= 0 && (win_min_delay < 0 || delay < win_min_delay)) win_min_delay = delay;

      long low_mark = buffer > 0 ? buffer / 4 : (long)(10 * fpms);
      if (delay >= 0 && delay < low_mark) {
        if (!low) { low = 1; low_since = t; low_min = delay; }
        if (delay < low_min) low_min = delay;
      } else if (low) {
        low = 0;
        win_low++;
        logmsg("LOW card buffer under %.0f ms for %.0f ms (min %.1f ms) %s", low_mark / fpms,
               t - low_since, low_min / fpms, context(t, 1));
      }

      if (hw != last_hw) {
        if (hwstall) {
          logmsg("HWSTALL ended after %.0f ms", t - hw_moved);
          hwstall = 0;
        }
        last_hw = hw;
        hw_moved = t;
      } else if (!hwstall && t - hw_moved >= HWSTALL_MS) {
        hwstall = 1;
        logmsg("HWSTALL hardware pointer stuck for %.0f ms while RUNNING %s", t - hw_moved,
               context(t, 1));
      }

      if (late > win_max_late) win_max_late = late;
      if (late >= LATE_MS && late <= 1000) {
        win_late++;
        logmsg("LATE watcher woke %.0f ms late (card buffer %.1f ms) %s", late,
               delay >= 0 ? delay / fpms : -1.0, context(t, 1));
      }
    }

    if (t - stats_t >= STATS_S * 1000.0) {
      if (playing_seen)
        logmsg("STATS %ds: min card buffer %.1f ms, xruns %ld, restarts %ld, low %ld, "
               "late wakes %ld (max %.0f ms) %s",
               STATS_S, win_min_delay >= 0 ? win_min_delay / fpms : -1.0, win_xrun,
               win_restart, win_low, win_late, win_max_late, context(t, 0));
      stats_t = t;
      win_min_delay = -1;
      win_xrun = win_restart = win_low = win_late = 0;
      win_max_late = 0;
      playing_seen = strcmp(state, "RUNNING") == 0;
    }
  }
}

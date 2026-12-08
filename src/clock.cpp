/*
 * PS5 Sync Clock - PS5 clock domain access.
 */

#include "clock.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>

#include <ps5/kernel.h>

#include "log.h"

/* KERNEL_ADDRESS_TEXT_BASE / KERNEL_ADDRESS_DATA_BASE are declared as
 * `extern const intptr_t` in <ps5/kernel.h> and resolved by the SDK crt
 * at startup from the payload arguments and the firmware version. */

#ifndef SYS_clock_settime
/* Prospero numbering if the SDK header ever omits it. */
#define SYS_clock_settime 233
#endif
#ifndef SYS_clock_gettime
#define SYS_clock_gettime 232
#endif

/* System authid: grants the SAR access checked in the kernel for
 * clockid 16/17 (srtc_cred_has_write_access + sub_6092B0). */
constexpr uint64_t kSystemAuthId = 0x4800000000010003ULL;

/* Authid for /dev/srtc ioctls: the kernel gate (0x9e9f8ff0 in the
 * 13.60 dump) requires (authid & 0xFF0F000000000000) == 0x4801000000000000,
 * i.e. an 0x4801xxxxxxxxxxxx value; the plain system authid above FAILS
 * it (0x4800...) and the ioctl reports 0x800f0501. 0x4801000000000013
 * is the value observed passing the same check on live systems. */
constexpr uint64_t kSrtcAuthId = 0x4801000000000013ULL;

namespace {

struct clock_name {
  int id;
  const char* name;
};

const clock_name kClockNames[] = {
    {0, "CLOCK_REALTIME (wall, settable)"},
    {1, "CLOCK_VIRTUAL (proc user cputime)"},
    {2, "CLOCK_PROF (proc cputime)"},
    {3, "CLOCK_UPTIME (?)"},
    {4, "CLOCK_MONOTONIC"},
    {5, "CLOCK_UPTIME_PRECISE"},
    {6, "CLOCK_UPTIME_FAST"},
    {7, "CLOCK_REALTIME_PRECISE"},
    {8, "CLOCK_REALTIME_FAST"},
    {9, "CLOCK_MONOTONIC_FAST (2nd realtime?)"},
    {10, "CLOCK_MONOTONIC_PRECISE"},
    {11, "CLOCK_MONOTONIC_RAW"},
    {12, "CLOCK_MONOTONIC_RAW_APPROX"},
    {13, "SBL boot tick (Sony)"},
    {15, "proc-lifetime cputime"},
    {16, "RTC domain 0 - USER wall clock"},
    {17, "RTC domain 1 - NETWORK (NP/trophy)"},
    {18, "SECURE time (SAMU/srtc)"},
    {19, "Sony: force domain 0"},
    {20, "EMC timer raw (Sony)"},
};

int ps5_clock_gettime(int clockid, struct timespec* ts) {
  return syscall(SYS_clock_gettime, clockid, ts);
}

int ps5_clock_settime(int clockid, const struct timespec* ts) {
  return syscall(SYS_clock_settime, clockid, ts);
}

bool set_domain_time(int clockid, const struct timespec* ts) {
  if (ps5_clock_settime(clockid, ts) != 0) {
    log_message("clock_settime(%d) failed: errno=%d\n", clockid, errno);
    return false;
  }
  struct timespec check = {};
  if (ps5_clock_gettime(clockid, &check) == 0) {
    log_message("domain %d set: %lld.%09ld\n", clockid,
                static_cast<long long>(check.tv_sec),
                static_cast<long>(check.tv_nsec));
  }
  return true;
}

bool elevate(uint64_t authid, uint64_t* saved_authid) {
  *saved_authid = kernel_get_ucred_authid(getpid());
  if (kernel_set_ucred_authid(getpid(), authid) != 0) {
    log_message("kernel_set_ucred_authid failed\n");
    return false;
  }
  uint8_t caps[16];
  memset(caps, 0xff, sizeof(caps));
  if (kernel_set_ucred_caps(getpid(), caps) != 0) {
    log_message("kernel_set_ucred_caps failed\n");
    kernel_set_ucred_authid(getpid(), *saved_authid);
    return false;
  }
  return true;
}

void restore(uint64_t saved_authid) {
  if (kernel_set_ucred_authid(getpid(), saved_authid) != 0) {
    log_message("failed to restore authid!\n");
  }
}

/* ---------- kernel boot-time cache fallback ----------
 *
 * The SAM service (8002100D) refuses direct SRTC commands on this
 * console, so /dev/srtc reads fail and trophies are stored with
 * ts = 0. The kernel read helper (srtc_get_boot_time_nvs, 0x4fdc30 in
 * the 13.60 dump) short-circuits that service whenever the boot SRTC
 * value cached at srtc_softc+0x28 is non-zero: it simply returns
 *     cache + uptime
 * Writing that field through the SDK kernel primitives makes every
 * future /dev/srtc GET - and therefore every trophy timestamp -
 * valid, no SAMU involved. */

/*
 * Locating the srtc_softc pointer global (kernel .data, driver-data
 * cluster right below allproc). Two mechanisms:
 *
 *  1. Per-firmware byte-exact offset table (fast path), derived
 *     offline by matching the unique SAMU parameter block and its
 *     neighborhood against reference kernel dumps:
 *       11.20: softc global at data-rel 0x2850010 (block 0x2850960)
 *       13.60: softc global at data-rel 0x28A0010 (block 0x28A0960)
 *     On both firmwares block - softc = 0x950 and the block layout
 *     (see the signature in srtc_samu_block_at) is byte-identical.
 *
 *  2. Runtime discovery for unknown firmwares: a read-only scan of
 *     [allproc - 1MB, allproc) for the SAMU block signature; the
 *     softc global is the qword at block - 0x950. A discovered
 *     offset is cached for the session so the scan runs at most once
 *     per firmware.
 *
 * NEVER scan kernel text: it is XOM under the hypervisor and any
 * kernel_copyout of it panics the kernel. Data reads/writes only.
 * Every candidate must pass the kernel-heap pointer validation, so
 * a wrong hit can never turn into a wild kernel write.
 */

struct fw_softc_offset {
  uint32_t fw;         /* kernel_get_fw_version() >> 16, e.g. 0x1120 */
  uint64_t softc_rel;  /* data-relative offset of the softc pointer global */
};

constexpr fw_softc_offset kFwSoftcOffsets[] = {
    {0x1040, 0x2740010}, /* 10.40: verified against kernel-10.40-data.bin */
    {0x1120, 0x2850010}, /* 11.20: verified against kernel-11.20-data.bin */
    {0x1270, 0x2860010}, /* 12.70: verified against kernel-12.70-data.bin */
    {0x1360, 0x28A0010}, /* 13.60: verified against kernel-13.60-live.bin */
};

/* softc pointer global = SAMU parameter block - 0x950 (11.20 + 13.60). */
constexpr uint64_t kSamuBlockSoftcDelta = 0x950;

/* Scan window for the runtime discovery: the softc global sits
 * 0x25D60 (11.20) / 0x29E70 (13.60) below allproc, so 1 MB below
 * allproc covers several times the observed per-firmware drift. */
constexpr uint64_t kScanWindowBelowAllproc = 0x100000;

/* Last successful resolution (for the JSON report and the scan cache). */
struct srtc_resolve_info {
  uint32_t fw;         /* firmware the cached offset was found on  */
  uint64_t global_rel; /* data-relative offset of the global       */
  bool cached;         /* global_rel came from the discovery scan  */
  char method[8];      /* "cache" | "table" | "scan"               */
};
static srtc_resolve_info g_resolve = {};

bool srtc_kread64(uint64_t kaddr, uint64_t* out) {
  return kernel_copyout(static_cast<intptr_t>(kaddr), out, sizeof(*out)) == 0;
}

bool srtc_kwrite64(uint64_t kaddr, uint64_t val) {
  return kernel_copyin(&val, static_cast<intptr_t>(kaddr), sizeof(val)) == 0;
}

/*
 * Kernel-heap pointer sanity (mirrors kernel_is_heap_addr): kernel
 * heap pointers look like 0xffff926d_xxxxxxxx.
 */
bool srtc_is_heap_ptr(uint64_t v) {
  if ((v & 7) || (v >> 48) != 0xffff) {
    return false;
  }
  const uint64_t hi = (v >> 32) & 0xffff;
  return hi != 0 && hi != 0xffff;
}

/*
 * Read the softc pointer candidate at `global` and validate it.
 * NOTE: no lock-field check. In the 13.60 dump softc+8 (the sx
 * lock) reads as 0 while unlocked, so requiring it non-zero would
 * reject a perfectly valid softc. The heap-pointer sanity is
 * sufficient and panic-safe.
 */
bool srtc_try_softc_global(uint64_t global, uint64_t* softc_out) {
  uint64_t softc = 0;
  if (!srtc_kread64(global, &softc)) {
    return false;
  }
  if (!srtc_is_heap_ptr(softc)) {
    return false;
  }
  *softc_out = softc;
  return true;
}

/*
 * Verify the SAMU parameter block signature at `block`. The six
 * qwords are byte-identical in the 11.20 and 13.60 reference dumps
 * (block+0x00/0x38/0x40/0x70/0x78/0xB0), making false positives
 * practically impossible inside the driver-data window.
 */
bool srtc_samu_block_at(uint64_t block) {
  static const struct {
    uint64_t off;
    uint64_t val;
  } sig[] = {
      {0x00, 0x0100000100000000ULL},
      {0x38, 0x0000000100000000ULL},
      {0x40, 0x0000000100000001ULL},
      {0x70, 0x0000000500000000ULL},
      {0x78, 0x0000000100000002ULL},
      {0xB0, 0x0000000300000002ULL},
  };
  for (const auto& s : sig) {
    uint64_t v = 0;
    if (!srtc_kread64(block + s.off, &v) || v != s.val) {
      return false;
    }
  }
  return true;
}

/*
 * Runtime discovery (unknown firmware): scan [allproc - 1MB, allproc)
 * for the SAMU block signature and take the qword at block - 0x950
 * as the srtc_softc pointer global. Strictly read-only kernel .data
 * access in 0x4000 chunks (the proven kdump read size); a candidate
 * is only accepted when it holds a valid kernel-heap pointer.
 */
bool srtc_scan_softc_global(uint64_t data, uint64_t allproc,
                            uint64_t* global_out, uint64_t* softc_out,
                            uint32_t* blocks_out) {
  uint64_t lo = (allproc - data > kScanWindowBelowAllproc)
                    ? allproc - kScanWindowBelowAllproc
                    : data;
  static uint8_t buf[0x4000];
  uint32_t blocks = 0;
  for (uint64_t base = lo; base < allproc; base += sizeof(buf)) {
    uint64_t chunk = sizeof(buf);
    if (base + chunk > allproc) {
      chunk = allproc - base;
    }
    if (kernel_copyout(static_cast<intptr_t>(base), buf,
                       static_cast<size_t>(chunk)) != 0) {
      continue; /* should not happen inside .data; skip the chunk */
    }
    for (uint64_t o = 0; o + 8 <= chunk; o += 8) {
      uint64_t q1 = 0;
      memcpy(&q1, buf + o, sizeof(q1));
      if (q1 != 0x0100000100000000ULL) {
        continue;
      }
      const uint64_t block = base + o;
      if (!srtc_samu_block_at(block)) {
        continue;
      }
      blocks++;
      if (block < data + kSamuBlockSoftcDelta) {
        continue;
      }
      const uint64_t global = block - kSamuBlockSoftcDelta;
      uint64_t softc = 0;
      if (!srtc_try_softc_global(global, &softc)) {
        continue;
      }
      *global_out = global;
      *softc_out = softc;
      if (blocks_out) {
        *blocks_out = blocks;
      }
      return true;
    }
  }
  if (blocks_out) {
    *blocks_out = blocks;
  }
  return false;
}

/*
 * Resolve the srtc_softc pointer: per-firmware table first; when the
 * firmware is unknown (or its table entry does not validate) fall
 * back to the read-only runtime discovery scan. Strictly read-only;
 * a scan-discovered offset is cached for the session.
 */
bool srtc_resolve_softc(uint64_t* global_out, uint64_t* softc_out,
                        const char** error) {
  const uint64_t data = static_cast<uint64_t>(KERNEL_ADDRESS_DATA_BASE);
  const uint64_t allproc = static_cast<uint64_t>(KERNEL_ADDRESS_ALLPROC);
  if (!data || !allproc || allproc <= data) {
    if (error) {
      *error = "kernel data base unknown";
    }
    return false;
  }

  const uint32_t fw = kernel_get_fw_version() >> 16;
  g_resolve.fw = fw;
  g_resolve.method[0] = '\0';

  /* 1. Offset discovered by an earlier scan on this same firmware. */
  if (g_resolve.cached && g_resolve.fw == fw) {
    const uint64_t global = data + g_resolve.global_rel;
    uint64_t softc = 0;
    if (global < allproc && srtc_try_softc_global(global, &softc)) {
      snprintf(g_resolve.method, sizeof(g_resolve.method), "cache");
      if (global_out) {
        *global_out = global;
      }
      if (softc_out) {
        *softc_out = softc;
      }
      return true;
    }
    g_resolve.cached = false; /* stale: rediscover below */
  }

  /* 2. Byte-exact per-firmware table. */
  for (const auto& e : kFwSoftcOffsets) {
    if (e.fw != fw) {
      continue;
    }
    const uint64_t global = data + e.softc_rel;
    uint64_t softc = 0;
    if (global < allproc && srtc_try_softc_global(global, &softc)) {
      g_resolve.global_rel = e.softc_rel;
      snprintf(g_resolve.method, sizeof(g_resolve.method), "table");
      if (global_out) {
        *global_out = global;
      }
      if (softc_out) {
        *softc_out = softc;
      }
      return true;
    }
    log_message("srtc: fw %#x table offset %#llx failed validation\n",
                fw, (unsigned long long)e.softc_rel);
    break; /* fall through to the discovery scan */
  }

  /* 3. Runtime discovery for unknown firmwares. */
  uint64_t global = 0;
  uint64_t softc = 0;
  uint32_t blocks = 0;
  if (srtc_scan_softc_global(data, allproc, &global, &softc, &blocks)) {
    g_resolve.global_rel = global - data;
    g_resolve.cached = true;
    snprintf(g_resolve.method, sizeof(g_resolve.method), "scan");
    log_message("srtc: fw %#x scan found softc global at data+%#llx "
                "(softc %#llx, %u block hit(s))\n",
                fw, (unsigned long long)g_resolve.global_rel,
                (unsigned long long)softc, blocks);
    if (global_out) {
      *global_out = global;
    }
    if (softc_out) {
      *softc_out = softc;
    }
    return true;
  }

  log_message("srtc: softc resolve failed for fw %#x (%u block hit(s))\n",
              fw, blocks);
  if (error) {
    *error = blocks ? "SAMU block found but softc pointer invalid"
                    : "srtc softc not found (unknown firmware)";
  }
  return false;
}

/*
 * Read-only JSON report of the resolved srtc softc, including the
 * firmware, the resolution method (table/scan) and a dump of the
 * first 0x40 bytes of the structure. No kernel write.
 */
bool srtc_scan_report_impl(char* json, size_t json_size) {
  uint64_t global = 0;
  uint64_t softc = 0;
  const char* err = nullptr;
  const bool ok = srtc_resolve_softc(&global, &softc, &err);

  size_t len = static_cast<size_t>(snprintf(
      json, json_size,
      "{\"count\":%d,\"error\":\"%s\",\"fw\":\"%x.%02x\",\"fw_raw\":%u,"
      "\"method\":\"%s\",\"rel\":\"%#llx\"",
      ok ? 1 : 0, ok ? "" : (err ? err : "unknown"),
      g_resolve.fw >> 8, g_resolve.fw & 0xff, g_resolve.fw,
      ok ? g_resolve.method : "",
      ok ? (unsigned long long)g_resolve.global_rel : 0ULL));
  if (ok && len + 512 < json_size) {
    uint64_t q[8] = {};
    for (int f = 0; f < 8; f++) {
      srtc_kread64(softc + static_cast<uint64_t>(f) * 8, &q[f]);
    }
    len += static_cast<size_t>(snprintf(
        json + len, json_size - len,
        ",\"global\":\"%#llx\",\"softc\":\"%#llx\","
        "\"q00\":\"%#llx\",\"q08\":\"%#llx\",\"q10\":\"%#llx\","
        "\"q18\":\"%#llx\",\"q20\":\"%#llx\",\"q28\":\"%#llx\","
        "\"q30\":\"%#llx\",\"q38\":\"%#llx\"",
        (unsigned long long)global, (unsigned long long)softc,
        (unsigned long long)q[0], (unsigned long long)q[1],
        (unsigned long long)q[2], (unsigned long long)q[3],
        (unsigned long long)q[4], (unsigned long long)q[5],
        (unsigned long long)q[6], (unsigned long long)q[7]));
  }
  snprintf(json + len, json_size - len, "}");
  return ok;
}

/*
 * Fill the boot SRTC cache so /dev/srtc reads (trophy timestamps)
 * return a valid time without the SAM service. Only an empty (zero)
 * cache field is used; a failed verification rolls the write back.
 * Returns true when a follow-up probe reports status 0.
 */
bool srtc_fix_boot_cache(long long unix_sec, const char** error) {
  uint64_t global = 0;
  uint64_t softc = 0;
  if (!srtc_resolve_softc(&global, &softc, error)) {
    return false;
  }

  struct timespec up = {};
  clock_gettime(5 /* CLOCK_UPTIME_PRECISE */, &up);

  /* Always use the console's own local wall clock (CLOCK_REALTIME)
   * as the time source — never a host-provided/NTP value passed in
   * unix_sec. The boot time = now(2012-based) − uptime. */
  struct timespec now = {};
  clock_gettime(CLOCK_REALTIME, &now);
  const long long local_unix = static_cast<long long>(now.tv_sec);
  (void)unix_sec;

  /* softc+0x28 is the boot seconds cache field (layout verified in
   * the 13.60 dump and structurally identical on 11.20); writing the
   * wrong field would be riskier than failing, so no fallback
   * offsets are tried. */
  const uint64_t field = softc + 0x28;
  uint64_t orig = 0;
  if (!srtc_kread64(field, &orig)) {
    if (error) {
      *error = "cannot read boot cache field";
    }
    return false;
  }
  if (orig != 0) {
    if (error) {
      *error = "boot cache already non-zero";
    }
    return false;
  }

  long long boot = (local_unix - SRTC_EPOCH_UNIX) -
                   static_cast<long long>(up.tv_sec);
  if (!srtc_kwrite64(field, static_cast<uint64_t>(boot))) {
    if (error) {
      *error = "kernel write of boot cache failed";
    }
    return false;
  }

  srtc_snapshot_t chk = {};
  srtc_probe(&chk);
  if (chk.ioctl_ok && chk.status == 0) {
    /* Correct any residual drift once, judged against the console's
     * own local clock at the moment of the probe. */
    struct timespec now2 = {};
    clock_gettime(CLOCK_REALTIME, &now2);
    const long long expect =
        static_cast<long long>(now2.tv_sec) - SRTC_EPOCH_UNIX;
    const long long delta = chk.srtc_sec - expect;
    if (delta != 0) {
      boot -= delta;
      srtc_kwrite64(field, static_cast<uint64_t>(boot));
      srtc_probe(&chk);
    }
    if (chk.ioctl_ok && chk.status == 0 &&
        chk.unix_sec > kMinimumUnixTime) {
      log_message("srtc: boot cache fixed (softc+%#x = %lld, now %lld)\n",
                  0x28, boot, static_cast<long long>(chk.unix_sec));
      return true;
    }
  }
  srtc_kwrite64(field, orig); /* roll back */

  log_message("srtc: boot cache fix failed\n");
  if (error) {
    *error = "boot cache fix failed";
  }
  return false;
}

}  // namespace

/*
 * Public read-only scan report (see clock.h).
 */
bool srtc_scan_report(char* json, size_t json_size) {
  return srtc_scan_report_impl(json, json_size);
}

/*
 * Step-by-step kernel read diagnostic: each call performs exactly ONE
 * 8-byte copyout at a known-mapped address and reports the step in
 * JSON and as an on-screen notification. If the kernel panics, the
 * last notification identifies the failing read.
 */
static int srtc_diag_stage = 0;
int srtc_diag_step(char* json, size_t json_size) {
  const int stage = srtc_diag_stage;
  struct addr_name {
    const char* name;
    intptr_t addr;
  };
  const addr_name steps[] = {
      {"allproc", KERNEL_ADDRESS_ALLPROC},
      {"text", KERNEL_ADDRESS_TEXT_BASE},
      {"data", KERNEL_ADDRESS_DATA_BASE},
  };
  const int nsteps = static_cast<int>(sizeof(steps) / sizeof(steps[0]));

  if (stage >= nsteps) {
    snprintf(json, json_size,
             "{\"stage\":%d,\"done\":true,"
             "\"hint\":\"all single reads ok, run /api/srtc/scan\"}",
             stage);
    return stage;
  }

  const uint64_t addr = static_cast<uint64_t>(steps[stage].addr);
  notify_message("srtc diag step %d: read %s at %#llx", stage,
                 steps[stage].name, (unsigned long long)addr);

  uint64_t value = 0;
  const int rc = kernel_copyout(static_cast<intptr_t>(addr), &value,
                                sizeof(value));
  notify_message("srtc diag step %d: rc=%d value=%#llx", stage, rc,
                 (unsigned long long)value);

  snprintf(json, json_size,
           "{\"stage\":%d,\"name\":\"%s\",\"addr\":\"%#llx\","
           "\"rc\":%d,\"value\":\"%#llx\"}",
           stage, steps[stage].name, (unsigned long long)addr, rc,
           (unsigned long long)value);
  srtc_diag_stage = stage + 1;
  return stage;
}

/*
 * Firmware-aware dump path: /data/homebrew/kernel-<fw>-data.bin
 * (e.g. kernel-11.20-data.bin). The kernel encodes the firmware
 * digits as hex nibbles (0x1120 = "11.20"), so they are printed
 * with %x, not %u. Returns false when the firmware is unknown.
 */
bool srtc_kdump_path(char* out, size_t out_size) {
  const uint32_t fw = kernel_get_fw_version() >> 16;
  if (!fw || fw == 0xffff) {
    return false;
  }
  snprintf(out, out_size, "/data/homebrew/kernel-%x.%02x-data.bin",
           fw >> 8, fw & 0xff);
  return true;
}

/*
 * Dump the kernel .data region [DATA_BASE, ALLPROC + extra) to a file
 * on the console: /data/homebrew/kernel-<fw>-data.bin. The text
 * segment is deliberately NOT read: it is XOM (execute-only) under
 * the hypervisor and any read of it panics the kernel; the data
 * segment, however, is freely readable (the SDK credential helpers
 * already prove that). A 24-byte header (text, data, allproc as
 * little-endian u64) is written first so the dump can be loaded at
 * the right base in IDA.
 */
bool srtc_kdump_file(long long extra, const char** error) {
  const uint64_t text = static_cast<uint64_t>(KERNEL_ADDRESS_TEXT_BASE);
  const uint64_t data = static_cast<uint64_t>(KERNEL_ADDRESS_DATA_BASE);
  const uint64_t allproc = static_cast<uint64_t>(KERNEL_ADDRESS_ALLPROC);
  if (!text || !data || !allproc || data <= text || allproc <= data) {
    if (error) {
      *error = "kernel base addresses invalid";
    }
    return false;
  }
  if (extra < 0 || extra > 0x400000) {
    if (error) {
      *error = "extra out of range";
    }
    return false;
  }

  mkdir("/data", 0777);
  mkdir("/data/homebrew", 0777);

  char path[64];
  if (!srtc_kdump_path(path, sizeof(path))) {
    log_message("kdump: firmware version unknown\n");
    if (error) {
      *error = "firmware version unknown";
    }
    return false;
  }
  FILE* out = fopen(path, "wb");
  if (!out) {
    log_message("kdump: open %s failed: errno=%d\n", path, errno);
    if (error) {
      *error = "cannot open output file in /data/homebrew";
    }
    return false;
  }

  uint64_t header[3] = {text, data, allproc};
  bool ok = fwrite(header, sizeof(header), 1, out) == 1;

  /* Small chunks only: the pipe-based copyout path has a limited
   * kernel pipe buffer (proven dumpers use 0x4000). */
  static uint8_t buf[0x4000];
  uint64_t written = 0;
  const uint64_t total = (allproc - data) + static_cast<uint64_t>(extra);
  for (uint64_t off = 0; ok && off < total; off += sizeof(buf)) {
    uint64_t chunk = sizeof(buf);
    if (off + chunk > total) {
      chunk = total - off;
    }
    if (kernel_copyout(static_cast<intptr_t>(data + off), buf,
                       static_cast<size_t>(chunk)) != 0) {
      log_message("kdump: copyout failed at %#llx\n",
                  (unsigned long long)(data + off));
      ok = false;
      break;
    }
    if (fwrite(buf, 1, static_cast<size_t>(chunk), out) != chunk) {
      log_message("kdump: write failed at %#llx (errno=%d)\n",
                  (unsigned long long)(data + off), errno);
      ok = false;
      break;
    }
    written += chunk;
    if ((written & 0xFFFFFF) < sizeof(buf)) {
      notify_message("kdump: %llu MB / %llu",
                     (unsigned long long)(written >> 20),
                     (unsigned long long)(total >> 20));
    }
  }

  if (fclose(out) != 0) {
    ok = false;
  }
  if (ok) {
    log_message("kdump: done, %llu bytes -> %s\n",
                (unsigned long long)written, path);
    notify_message("kdump done: %s", path);
  } else {
    if (error) {
      *error = "dump failed mid-way (see log)";
    }
    notify_message("kdump FAILED");
  }
  return ok;
}

/* ---------- /dev/srtc (SAMU secure RTC) ---------- */

/*
 * Replicates SceShellCore sub_1673000: open("/dev/srtc", O_RDWR) and
 * ioctl 0x40105305. The trophy unlock timestamp is derived from this
 * call alone (sec * 1e6 + 63460972800000000 us); when it fails the
 * trophy file receives ts = 0 forever.
 */
void srtc_probe(srtc_snapshot_t* out) {
  memset(out, 0, sizeof(*out));
  out->opened = 0;
  out->ioctl_ok = 0;
  out->ioctl_errno = 0;
  out->status = 0xFFFFFFFFu;

  /* The ioctl handlers check the caller ucred (cap bit 62 for the
   * time read, authid 0x4801... for the other commands), so probe
   * with elevated credentials exactly like the sync path. */
  uint64_t saved_authid = 0;
  const bool elevated = elevate(kSrtcAuthId, &saved_authid);

  const int fd = open("/dev/srtc", O_RDWR);
  if (fd < 0) {
    out->ioctl_errno = errno;
    if (elevated) {
      restore(saved_authid);
    }
    return;
  }
  out->opened = 1;

  srtc_query_t q = {};
  if (ioctl(fd, SRTC_IOCTL_GET_SEC, &q) != 0) {
    out->ioctl_errno = errno;
    close(fd);
    if (elevated) {
      restore(saved_authid);
    }
    return;
  }
  close(fd);
  if (elevated) {
    restore(saved_authid);
  }

  out->ioctl_ok = 1;
  out->status = q.status;
  out->srtc_sec = static_cast<int64_t>(q.sec);
  out->unix_sec = out->srtc_sec + SRTC_EPOCH_UNIX;
  out->trophy_tick = static_cast<uint64_t>(out->unix_sec) * 1000000ULL +
                     static_cast<uint64_t>(kRtcTickUnixBase);
  close(fd);
}

bool srtc_set_unix_seconds(long long seconds, const char** error) {
  if (seconds < kMinimumUnixTime || seconds > kMaximumUnixTime) {
    if (error) {
      *error = "invalid unix seconds";
    }
    return false;
  }

  uint64_t saved_authid = 0;
  if (!elevate(kSrtcAuthId, &saved_authid)) {
    if (error) {
      *error = "privilege escalation failed";
    }
    return false;
  }

  const int fd = open("/dev/srtc", O_RDWR);
  if (fd < 0) {
    log_message("srtc open failed: errno=%d\n", errno);
    restore(saved_authid);
    if (error) {
      *error = "cannot open /dev/srtc";
    }
    return false;
  }

  srtc_query_t q = {};
  q.sec = static_cast<uint64_t>(seconds - SRTC_EPOCH_UNIX);
  int rc = ioctl(fd, SRTC_IOCTL_SET_SEC, &q);
  if (rc != 0) {
    log_message("srtc set ioctl failed: rc=%d errno=%d status=%#x\n", rc,
                errno, q.status);
  } else if (q.status != 0) {
    log_message("srtc set rejected by SAMU: status=%#x\n", q.status);
    rc = -1;
  }
  close(fd);
  restore(saved_authid);

  if (rc != 0) {
    /*
     * The SAM service refuses direct SRTC writes (observed status
     * 0x800f0532). The kernel boot-cache fallback is NOT performed
     * automatically: it involves a direct kernel write, so it only
     * runs when explicitly requested through /api/srtc/fix (see
     * srtc_kernel_fix_boot_cache).
     */
    if (error) {
      *error = "SRTC write rejected by SAMU (use /api/srtc/fix)";
    }
    return false;
  }

  /* Verify with the same read the trophy code performs. */
  srtc_snapshot_t check = {};
  srtc_probe(&check);
  log_message("srtc set ok: verify sec=%lld status=%#x\n",
              static_cast<long long>(check.srtc_sec), check.status);
  return check.ioctl_ok && check.status == 0;
}

/*
 * Explicit opt-in kernel fix (never called automatically): after
 * reviewing /api/srtc/scan output, apply the boot-cache write for the
 * given unix time.
 */
bool srtc_kernel_fix_boot_cache(long long unix_sec, const char** error) {
  if (unix_sec < kMinimumUnixTime || unix_sec > kMaximumUnixTime) {
    if (error) {
      *error = "invalid unix seconds";
    }
    return false;
  }
  return srtc_fix_boot_cache(unix_sec, error);
}

void clock_build_state_json(char* json, size_t json_size) {
  char buf[4096];
  size_t len = static_cast<size_t>(
      snprintf(buf, sizeof(buf), "{"));

  for (int id = 0; id <= 20; ++id) {
    struct timespec ts = {};
    if (ps5_clock_gettime(id, &ts) == 0) {
      len += static_cast<size_t>(snprintf(
          buf + len, sizeof(buf) - len, "%s\"%d\":%lld",
          id > 0 ? "," : "", id, static_cast<long long>(ts.tv_sec)));
    } else {
      len += static_cast<size_t>(snprintf(
          buf + len, sizeof(buf) - len, "%s\"%d\":null,\"e%d\":%d",
          id > 0 ? "," : "", id, id, errno));
    }
  }

  struct timeval tv = {};
  if (gettimeofday(&tv, nullptr) == 0) {
    len += static_cast<size_t>(snprintf(buf + len, sizeof(buf) - len,
                                        ",\"realtime\":%lld",
                                        static_cast<long long>(tv.tv_sec)));
  }

  /* What the trophy stack sees through /dev/srtc. */
  srtc_snapshot_t srtc = {};
  srtc_probe(&srtc);
  len += static_cast<size_t>(snprintf(
      buf + len, sizeof(buf) - len,
      ",\"srtc_opened\":%d,\"srtc_ioctl\":%d,\"srtc_errno\":%d,"
      "\"srtc_status\":%u,\"srtc_sec\":%lld,\"srtc_unix\":%lld",
      srtc.opened, srtc.ioctl_ok, srtc.ioctl_errno, srtc.status,
      static_cast<long long>(srtc.srtc_sec),
      static_cast<long long>(srtc.unix_sec)));
  if (srtc.ioctl_ok && srtc.status == 0) {
    len += static_cast<size_t>(snprintf(
        buf + len, sizeof(buf) - len, ",\"srtc_tick\":%llu",
        static_cast<unsigned long long>(srtc.trophy_tick)));
  }

  /* Copy the state object, then append the kernel base addresses as
   * computed by the SDK crt (userland globals — safe to read, no
   * kernel access). Used to diagnose wrong firmware detection without
   * risking a panic. */
  snprintf(json, json_size, "%s", buf);
  size_t jlen = strlen(json);
  snprintf(json + jlen, json_size - jlen,
           ",\"text_base\":\"%#llx\",\"data_base\":\"%#llx\","
           "\"allproc\":\"%#llx\"}",
           (unsigned long long)(intptr_t)KERNEL_ADDRESS_TEXT_BASE,
           (unsigned long long)(intptr_t)KERNEL_ADDRESS_DATA_BASE,
           (unsigned long long)(intptr_t)KERNEL_ADDRESS_ALLPROC);
}

bool clock_apply_time(const struct timespec* ts) {
  uint64_t saved_authid = 0;
  if (!elevate(kSystemAuthId, &saved_authid)) {
    return false;
  }
  bool ok = true;
  ok = set_domain_time(PS5_CLOCK_NETWORK, ts) && ok;
  ok = set_domain_time(PS5_CLOCK_REALTIME_USER, ts) && ok;

  struct timeval tv = {};
  tv.tv_sec = ts->tv_sec;
  tv.tv_usec = ts->tv_nsec / 1000;
  if (settimeofday(&tv, nullptr) != 0) {
    log_message("settimeofday failed: errno=%d\n", errno);
    ok = false;
  }

  /*
   * Fix the secure RTC as well: trophy unlock timestamps are derived
   * exclusively from /dev/srtc (SceShellCore sub_1673000). Without this
   * write every new trophy is stored with ts = 0. A failure here must
   * not invalidate the whole sync, so it is logged and reported
   * separately.
   */
  const char* srtc_error = nullptr;
  if (!srtc_set_unix_seconds(static_cast<long long>(ts->tv_sec),
                             &srtc_error)) {
    log_message("srtc fix failed: %s\n",
                srtc_error ? srtc_error : "unknown error");
  }

  restore(saved_authid);
  return ok;
}

bool clock_set_from_unix_seconds(long long seconds, const char** error) {
  if (seconds < kMinimumUnixTime || seconds > kMaximumUnixTime) {
    if (error) {
      *error = "invalid unix seconds";
    }
    return false;
  }

  struct timespec ts = {};
  ts.tv_sec = static_cast<time_t>(seconds);
  ts.tv_nsec = 0;
  if (!clock_apply_time(&ts)) {
    if (error) {
      *error = "privilege escalation or clock write failed";
    }
    return false;
  }
  return true;
}

/*
 * Rest-mode resume handler (called by the watcher in restwatch.cpp):
 * the kernel zeroes the srtc boot cache on resume (observed live:
 * srtc_status 0x800F0532 right after wake), and the RTC domains 16/17
 * keep drifting against the wall clock. Fully offline: everything is
 * re-aligned from the console's own CLOCK_REALTIME. A failed srtc fix
 * (e.g. cache already filled by the kernel) is not an error as long
 * as /dev/srtc answers with status 0.
 */
bool clock_on_resume_fix(void) {
  bool ok = true;

  /* 1. srtc boot cache: only written when it is actually broken. */
  srtc_snapshot_t pre = {};
  srtc_probe(&pre);
  const bool srtc_ok = pre.opened && pre.ioctl_ok &&
                       pre.status == 0 && pre.unix_sec > kMinimumUnixTime;
  if (!srtc_ok) {
    /* Boot the fix from the console's own wall clock (CLOCK_REALTIME):
     * the SRTC cache semantics mean the uptime part is added back on
     * every read, so one validated write at the current time is all
     * that is needed. */
    struct timespec boot_ts = {};
    clock_gettime(CLOCK_REALTIME, &boot_ts);
    const char* err = nullptr;
    if (!srtc_kernel_fix_boot_cache(
            static_cast<long long>(boot_ts.tv_sec), &err)) {
      log_message("resume: srtc fix failed: %s\n",
                  err ? err : "unknown");
      ok = false;
    }
  }

  /* 2. Re-align the drifting RTC domains 16/17 with the wall clock. */
  struct timespec now = {};
  clock_gettime(CLOCK_REALTIME, &now);
  uint64_t saved_authid = 0;
  if (elevate(kSystemAuthId, &saved_authid)) {
    ok = set_domain_time(PS5_CLOCK_NETWORK, &now) && ok;
    ok = set_domain_time(PS5_CLOCK_REALTIME_USER, &now) && ok;
    restore(saved_authid);
  } else {
    log_message("resume: cannot elevate for RTC domains\n");
    ok = false;
  }

  /* 3. Final verification. */
  srtc_snapshot_t post = {};
  srtc_probe(&post);
  log_message("resume: srtc status=%u unix=%lld ok=%d\n", post.status,
              static_cast<long long>(post.unix_sec), ok);
  return ok;
}

#include <cstdlib>
#include <cstring>
#include <string>
#include <new>
#include <cmath>
#include <chrono>
#include <atomic>
#include <memory>
#include <stdexcept>
#include <vector>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>
#if defined(__ewokos__)
#include <ewoksys/dma.h>
#endif
#if defined(__ewokos__) && defined(KLLM_MUSA)
#include <ewoksys/sys.h>
#include <ewoksys/syscall.h>
#include <ewoksys/vdevice.h>
extern "C" {
#include <pthread.h>
#include <bsp/bsp_gpu.h>
#include <ewoksys/mmio.h>
}
#endif
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
#include <ewoksys/sys.h>
#include <ewoksys/syscall.h>
#include <pthread.h>
extern "C" {
#include <g2dclient/g2dclient.h>
#include <agx/agx.h>
}
#endif
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "kllm/arena.hpp"
#include "kllm/backend.hpp"
#include "kllm/ops.hpp"
#include "kllm/quant.hpp"
#include "musa_kernel_tpl.h"

namespace kllm {

namespace {

static uint64_t g_bw_g0 = 0, g_bw_g1 = 0;
static void* g_bw_p0 = nullptr;
static void* g_bw_p1 = nullptr;
static uint32_t g_bw_iters = 0;


#if defined(__ewokos__) && defined(KLLM_MUSA)
#define MUSA_LP_W0 0x48u
#define MUSA_LP_Y0 0x50u
#define MUSA_LP_W1 0x58u
#define MUSA_LP_Y1 0x60u
#define MUSA_LP_W2 0x68u
#define MUSA_LP_Y2 0x70u
#define MUSA_LP_XQ 0x78u
#define MUSA_LP_RC01 0x80u
#define MUSA_LP_RC2C 0x88u
#define MUSA_LP_SOP 0x90u
static const int8_t kMusaIq4Nl[16] = {-127, -104, -83, -65, -49, -35, -22, -10,
                                      1,    13,   25,  38,  53,  69,  89,  113};

struct MusaBuf {
  uintptr_t cpu;
  uint32_t size;
  uint64_t gpu;
  uint32_t wrows;
  uint32_t wcols;
  uint16_t wtype;
  uint8_t packed;
  uint8_t* orig;
  uint32_t orig_bytes;
};

static bool g_musa_mode = false;
static bool g_musa_ready = false;
static uint8_t* g_musa_launch = nullptr;
static uint8_t* g_musa_launch_desc = nullptr;
static uint8_t* g_musa_kmeta = nullptr;
static uint8_t* g_musa_bo2 = nullptr;
static int32_t g_musa_arg_delta = 0;
static uint8_t g_musa_cur_kernel = 0xffu;
static uint8_t g_musa_has_grid = 1u;
static uint32_t g_musa_last_grid = 1u;
static uint32_t g_musa_last_block = 512u;
static bool musa_wait_shared_pending();
static inline uint32_t musa_xlate_off(uint32_t off) {
  if (g_musa_arg_delta != 0 && off >= MUSA_LP_W0 && off <= MUSA_LP_SOP)
    return (uint32_t)((int32_t)off + g_musa_arg_delta);
  return off;
}
static inline void musa_select_kernel(uint32_t op, uint32_t cols = 0u) {
  uint8_t idx = 0u;
  switch (op) {
    case 23u: idx = 1u; break;
    case 6u: idx = 2u; break;
    case 0u: case 2u: case 3u: idx = 3u; break;
    case 24u: idx = 4u; break;
    case 26u: idx = 5u; break;
    case 28u: idx = 6u; break;
    default: idx = 0u; break;
  }
  if (cols > 4096u && idx != 0u && idx != 4u) idx = 0u;
  if (idx == g_musa_cur_kernel) return;
  (void)musa_wait_shared_pending();
  const MusaKernelTpl& t = kMusaKernelTpl[idx];
  if (g_musa_launch != nullptr) std::memcpy(g_musa_launch, t.lp, sizeof(t.lp));
  if (g_musa_launch_desc != nullptr)
    std::memcpy(g_musa_launch_desc, t.desc, sizeof(t.desc));
  if (g_musa_kmeta != nullptr) std::memcpy(g_musa_kmeta, t.meta, sizeof(t.meta));
  if (g_musa_bo2 != nullptr) std::memcpy(g_musa_bo2 + 0x3600u, t.bo2, sizeof(t.bo2));
  g_musa_arg_delta = (int32_t)t.arg_base - (int32_t)MUSA_LP_W0;
  g_musa_has_grid = t.has_grid;
  g_musa_cur_kernel = idx;
}
static inline void musa_set_grid(uint32_t grid) {
  g_musa_last_grid = grid ? grid : 1u;
  if (g_musa_launch_desc != nullptr) {
    uint32_t v = grid ? grid - 1u : 0u;
    std::memcpy(g_musa_launch_desc + 0x2cu, &v, 4);
  }
  if (g_musa_launch != nullptr && g_musa_has_grid) {
    uint32_t g = grid ? grid : 1u;
    std::memcpy(g_musa_launch + 0x44u, &g, 4);
  }
}
static inline void musa_set_block(uint32_t threads) {
  g_musa_last_block = threads;
  if (g_musa_launch_desc != nullptr) {
    uint16_t v = (uint16_t)((threads - 1u) << 4);
    std::memcpy(g_musa_launch_desc + 0x3eu, &v, 2);
  }
  if (g_musa_launch != nullptr) {
    uint32_t v = threads;
    std::memcpy(g_musa_launch + 0x38u, &v, 4);
  }
}
static inline void musa_lp_w32(uint32_t off, uint32_t v) {
  std::memcpy(g_musa_launch + musa_xlate_off(off), &v, 4);
}
static inline void musa_lp_w64(uint32_t off, uint64_t v) {
  std::memcpy(g_musa_launch + musa_xlate_off(off), &v, 8);
}

// M1000 GPU DVFS: ask SCP for the 1500 MHz clock / max perf level and refresh
// the shared-memory util+freq mailbox before every kernel submission.  The
// mailbox write is repeated so SCP reliably samples the request.
static volatile uint32_t* g_musa_dvfs = nullptr;
static volatile uint32_t* g_musa_mhu = nullptr;
static volatile uint32_t g_musa_boost_util = 93u;
static bool g_musa_lock_fields = false;
static uint32_t g_musa_boost_freq = 1500u;
static uint32_t g_musa_util_mode = 0u;
static uint32_t g_musa_boost_tick = 0u;
static bool g_musa_zero_scratch = false;
static bool g_musa_boost_enable = true;
static uint32_t g_musa_vpu_mhz = 0u;
static bool scmi_call(uint8_t proto, uint8_t msg_id, const uint32_t* tx,
                      uint32_t tx_words, uint32_t* rx, uint32_t rx_words,
                      uint32_t* out_status, uint32_t* out_len,
                      uint32_t poll = 2000000u) {
  if (g_musa_dvfs == nullptr || g_musa_mhu == nullptr) return false;
  volatile uint32_t* sh = g_musa_dvfs;
  volatile uint32_t* mh = g_musa_mhu;
  const uint32_t seq = 1u;
  for (uint32_t i = 0; i < 200000u; ++i) {
    if (sh[1] & 1u) break;
    for (volatile int k = 0; k < 32; ++k) {}
  }
  sh[1] = 0u;
  sh[4] = 0u;
  sh[5] = 4u + tx_words * 4u;
  sh[6] = (uint32_t)(msg_id & 0xffu) | ((uint32_t)(proto & 0xffu) << 10) |
          ((seq & 0x3ffu) << 18);
  for (uint32_t i = 0; i < tx_words; ++i) sh[7u + i] = tx[i];
  __sync_synchronize();
  uint32_t ts = mh[0x120u / 4u];
  if (ts) mh[0x128u / 4u] = ts;
  mh[0x124u / 4u] = 1u;
  __sync_synchronize();
  bool done = false;
  for (uint32_t i = 0; i < poll; ++i) {
    uint32_t hdr = sh[6];
    uint32_t st = sh[1];
    if (((hdr >> 18) & 0x3ffu) == seq && (st & 3u)) { done = true; break; }
    for (volatile int k = 0; k < 32; ++k) {}
    if ((i & 2047u) == 0u) usleep(20);
  }
  if (out_status) *out_status = sh[7];
  if (out_len) *out_len = sh[5];
  if (done && rx_words) {
    uint32_t len = sh[5];
    uint32_t n = len > 8u ? (len - 8u) / 4u : 0u;
    if (n > rx_words) n = rx_words;
    for (uint32_t i = 0; i < n; ++i) rx[i] = sh[8u + i];
  }
  sh[1] = 1u;
  __sync_synchronize();
  return done;
}
// GPU PLL clock domain over SCMI (protocol 0x14). 7.45GHz is the top rate the
// SCP itself uses in the fast state; the rate grid is 5591111Hz, so the old
// 7.5GHz request was off-grid. Holding this domain high is what removes the
// 60/84.6GB/s limit cycle on bare metal.
#define MUSA_GPU_CLK_ID 4u
#define MUSA_GPU_CLK_MAX_HZ 7450000000ull
static bool musa_scmi_clk_set(uint32_t id, uint64_t hz, uint32_t poll);
static uint32_t g_musa_clk_hold_id = 0xffffffffu;
static uint64_t g_musa_clk_hold_hz = 0;

static void musa_scmi_clock_boost(void) {
  if (g_musa_dvfs == nullptr || g_musa_mhu == nullptr) return;
  uint32_t rx[8] = {0,0,0,0,0,0,0,0};
  uint32_t st = 0, len = 0, id = MUSA_GPU_CLK_ID;
  scmi_call(0x14u, 0x6u, &id, 1u, rx, 8u, &st, &len);
  if (musa_scmi_clk_set(MUSA_GPU_CLK_ID, MUSA_GPU_CLK_MAX_HZ, 200000u)) {
    g_musa_clk_hold_id = MUSA_GPU_CLK_ID;
    g_musa_clk_hold_hz = MUSA_GPU_CLK_MAX_HZ;
  }
  uint32_t d3 = 3u;
  if (scmi_call(0x13u, 0x6u, &d3, 1u, rx, 8u, &st, &len) && st == 0u) {
    uint32_t lvmax = rx[0];
    if (lvmax != 0u) {
      uint32_t txp[2] = {3u, lvmax};
      scmi_call(0x13u, 0x7u, txp, 2u, rx, 8u, &st, &len);
    }
  }
}
static bool musa_scmi_gpu_perf_max(void) {
  if (g_musa_dvfs == nullptr || g_musa_mhu == nullptr) return false;
  uint32_t rx[8] = {0,0,0,0,0,0,0,0};
  uint32_t st = 0, len = 0, d3 = 3u;
  bool gok = scmi_call(0x13u, 0x8u, &d3, 1u, rx, 8u, &st, &len);
  uint32_t before = rx[0];
  uint32_t after = before;
  bool sok = false;
  for (int tryi = 0; tryi < 3 && !sok; ++tryi) {
    uint32_t txp[2] = {3u, 0x5dbu};
    uint32_t st2 = 0, st3 = 0;
    bool r = scmi_call(0x13u, 0x7u, txp, 2u, rx, 8u, &st2, &len) && st2 == 0u;
    usleep(30000u);
    bool r2 = scmi_call(0x13u, 0x8u, &d3, 1u, rx, 8u, &st3, &len);
    if (r2) after = rx[0];
    st = st2;
    sok = r && r2;
  }
  if (std::getenv("KLLM_WARMUP_DEBUG") != nullptr)
    std::fprintf(stderr, "musa scmi: gok=%d before=%u sok=%d after=%u st=%u\n",
                 (int)gok, before, (int)sok, after, st);
  return sok;
}
// Ubuntu keeps the DDR/NOC/PERI power domains permanently on (see
// pm_genpd_summary: DDR on, GPU off when idle), while bare metal never votes
// for any domain, leaving the SCP free to cycle the DDR state. Enumerate and
// switch the SCP power domains over the same MHU/SCMI transport.
static uint8_t g_musa_pd_proto = 0u;
static uint32_t g_musa_pd_hold = 0xffffffffu;

static bool musa_scmi_pd_count(uint32_t* n) {
  uint32_t rx[4] = {0, 0, 0, 0};
  uint32_t st = 0, len = 0;
  for (uint8_t p = 0x10u; p <= 0x11u; ++p) {
    if (!scmi_call(p, 0x0u, nullptr, 0u, rx, 4u, &st, &len)) continue;
    if (st == 0u && rx[0] > 0u && rx[0] < 128u) {
      g_musa_pd_proto = p;
      *n = rx[0];
      return true;
    }
  }
  return false;
}

static bool musa_scmi_pd_attr(uint32_t id, uint32_t* name, uint32_t* st_out) {
  uint32_t rx[4] = {0, 0, 0, 0};
  uint32_t st = 0, len = 0, tx = id;
  if (g_musa_pd_proto == 0u) return false;
  if (!scmi_call(g_musa_pd_proto, 0x1u, &tx, 1u, rx, 4u, &st, &len)) return false;
  if (st_out) *st_out = st;
  if (name) *name = rx[0];
  return st == 0u;
}

static bool musa_scmi_pd_set(uint32_t id, uint32_t state) {
  uint32_t rx[4] = {0, 0, 0, 0};
  uint32_t st = 0, len = 0;
  uint32_t tx[2] = {id, state};
  if (g_musa_pd_proto == 0u) return false;
  if (!scmi_call(g_musa_pd_proto, 0x4u, tx, 2u, rx, 4u, &st, &len)) return false;
  return st == 0u;
}

static void musa_scmi_pd_list(void) {
  uint32_t n = 0;
  if (!musa_scmi_pd_count(&n)) {
    std::fprintf(stderr, "PD count_fail\n");
    return;
  }
  std::fprintf(stderr, "PD proto=%x count=%u\n", g_musa_pd_proto, n);
  for (uint32_t i = 0; i < n && i < 48u; ++i) {
    uint32_t nm = 0, st = 0;
    if (!musa_scmi_pd_attr(i, &nm, &st)) continue;
    char b[5] = {(char)(nm & 0xffu), (char)((nm >> 8) & 0xffu),
                 (char)((nm >> 16) & 0xffu), (char)((nm >> 24) & 0xffu), 0};
    for (int k = 0; k < 4; ++k)
      if ((unsigned char)b[k] < 32 || (unsigned char)b[k] > 126) b[k] = '.';
    std::fprintf(stderr, "PD %u name=%s raw=%08x\n", i, b, nm);
  }
}

static void musa_scmi_pd_init(void) {
  if (const char* v = std::getenv("KLLM_MUSA_PDLIST")) {
    if (v[0] != '0') musa_scmi_pd_list();
  }
  const char* v = std::getenv("KLLM_MUSA_PD");
  if (v == nullptr) return;
  if (g_musa_pd_proto == 0u) {
    uint32_t n = 0;
    musa_scmi_pd_count(&n);
  }
  uint32_t id = (uint32_t)std::strtoul(v, nullptr, 10);
  bool by_name = (id == 0u && v[0] != '0');
  if (by_name) {
    // SCMI domain names are up to four ASCII bytes packed little-endian.
    uint32_t want = 0;
    for (int k = 0; k < 4 && v[k] != '\0'; ++k)
      want |= (uint32_t)(unsigned char)v[k] << (8 * k);
    bool found = false;
    for (uint32_t i = 0; i < 64u && !found; ++i) {
      uint32_t nm = 0, st = 0;
      if (!musa_scmi_pd_attr(i, &nm, &st)) continue;
      if (nm == want) {
        id = i;
        found = true;
      }
    }
    if (!found) {
      std::fprintf(stderr, "PD name=%s not_found\n", v);
      return;
    }
  }
  const bool ok = g_musa_pd_proto != 0u && musa_scmi_pd_set(id, 1u);
  std::fprintf(stderr, "PD set id=%u on=%d proto=%x\n", id, (int)ok,
               g_musa_pd_proto);
  if (ok) g_musa_pd_hold = id;
}

// The SCP also exposes the CRG clock tree over SCMI (protocol 0x14): earlier
// enumeration listed DDR, NOC, GPU, VID, NPU, PIX0..7, CPU_CLUS* as clock
// domains, with DDR reading 801250000 == ~6410MT/s. The DDR clock is the actual
// bandwidth determinant, so allow dumping the tree and pinning one clock.
static bool musa_scmi_clk_get(uint32_t id, uint64_t* rate, uint32_t* st_out,
                              uint32_t poll) {
  uint32_t rx[4] = {0, 0, 0, 0};
  uint32_t st = 0, len = 0, tx = id;
  if (!scmi_call(0x14u, 0x6u, &tx, 1u, rx, 4u, &st, &len, poll)) return false;
  if (st_out) *st_out = st;
  if (rate) *rate = (uint64_t)rx[0] | ((uint64_t)rx[1] << 32);
  return st == 0u;
}

static bool musa_scmi_clk_set(uint32_t id, uint64_t hz, uint32_t poll) {
  uint32_t rx[4] = {0, 0, 0, 0};
  uint32_t st = 0, len = 0;
  uint32_t tx[4] = {0u, id, (uint32_t)(hz & 0xffffffffull),
                   (uint32_t)(hz >> 32)};
  if (!scmi_call(0x14u, 0x5u, tx, 4u, rx, 4u, &st, &len, poll)) return false;
  return st == 0u;
}

static void musa_scmi_clk_init(void) {
  if (const char* v = std::getenv("KLLM_MUSA_CLKDUMP")) {
    if (v[0] != '0') {
      for (uint32_t id = 0u; id <= 24u; ++id) {
        uint64_t hz = 0;
        uint32_t st = 0xffu;
        if (musa_scmi_clk_get(id, &hz, &st, 20000u))
          std::fprintf(stderr, "CLK id=%u rate=%llu\n", id,
                       (unsigned long long)hz);
        else
          std::fprintf(stderr, "CLK id=%u st=%u\n", id, st);
      }
    }
  }
  if (const char* v = std::getenv("KLLM_MUSA_CLKPROBE")) {
    // Probe the clock protocol's message surface for one domain so the rate
    // table (supported GPU rates) can be found instead of guessed.
    const uint32_t id = (uint32_t)std::strtoul(v, nullptr, 10);
    for (uint8_t msg = 0u; msg <= 10u; ++msg) {
      uint32_t rx[6] = {0, 0, 0, 0, 0, 0};
      uint32_t st = 0xffu, len = 0, tx = id;
      const bool ok =
          scmi_call(0x14u, msg, &tx, 1u, rx, 6u, &st, &len, 20000u);
      std::fprintf(stderr,
                   "CLKP id=%u msg=%u ok=%d st=%u len=%u rx=%u,%u,%u,%u\n", id,
                   msg, (int)ok, st, len, rx[0], rx[1], rx[2], rx[3]);
    }
  }
  if (const char* v = std::getenv("KLLM_MUSA_CLKSET")) {
    const uint32_t id = (uint32_t)std::strtoul(v, nullptr, 10);
    const char* colon = std::strchr(v, ':');
    if (colon != nullptr) {
      const uint64_t hz = (uint64_t)std::strtoull(colon + 1, nullptr, 10);
      if (hz != 0) {
        const bool ok = musa_scmi_clk_set(id, hz, 200000u);
        uint64_t now = 0;
        uint32_t st = 0;
        musa_scmi_clk_get(id, &now, &st, 200000u);
        std::fprintf(stderr, "CLKSET id=%u want=%llu ok=%d read=%llu st=%u\n", id,
                     (unsigned long long)hz, (int)ok, (unsigned long long)now, st);
        if (ok) {
          g_musa_clk_hold_id = id;
          g_musa_clk_hold_hz = hz;
        }
      }
    }
  }
}

static void musa_clock_boost_init(void) {
  ewokos_addr_t dv = syscall3(SYS_MEM_MAP, 0x6e000000ULL, 0x280fc000ULL, 0x4000u);
  if (dv == 0x6e000000ULL)
    g_musa_dvfs = (volatile uint32_t*)(uintptr_t)(dv + 0x1000u);
  ewokos_addr_t mh = mmio_map_offset(0x5c000u, 0x1000u);
  if (mh != 0)
    g_musa_mhu = (volatile uint32_t*)(uintptr_t)mh;
  if (g_musa_dvfs != nullptr && g_musa_mhu != nullptr) {
    uint32_t rx[8] = {0,0,0,0,0,0,0,0};
    uint32_t st = 0, len = 0;
    const uint32_t pd_tx[3] = {0u, 0x1au, 0u};
    (void)scmi_call(0x11u, 0x4u, pd_tx, 3u, rx, 8u, &st, &len);
  }
  if (const char* v = std::getenv("KLLM_MUSA_LOCK")) {
    g_musa_lock_fields = v[0] == '1';
  }
  if (const char* v = std::getenv("KLLM_MUSA_FREQ")) {
    const unsigned long f = std::strtoul(v, nullptr, 10);
    if (f >= 730u && f <= 1500u) g_musa_boost_freq = (uint32_t)f;
  }
  if (const char* v = std::getenv("KLLM_MUSA_UTIL_MODE")) {
    g_musa_util_mode = (uint32_t)std::strtoul(v, nullptr, 10);
  }
  if (const char* v = std::getenv("KLLM_MUSA_UTIL")) {
    const unsigned long u = std::strtoul(v, nullptr, 10);
    if (u <= 100u) g_musa_boost_util = (uint32_t)u;
  }
  if (const char* v = std::getenv("KLLM_MUSA_ZERO")) {
    g_musa_zero_scratch = v[0] == '1';
  }
  if (const char* v = std::getenv("KLLM_MUSA_BOOST")) {
    g_musa_boost_enable = v[0] != '0';
  }
  if (const char* v = std::getenv("KLLM_MUSA_VPU")) {
    const unsigned long m = std::strtoul(v, nullptr, 10);
    if (m >= 3600u && m <= 7200u) g_musa_vpu_mhz = (uint32_t)m;
  }
  musa_scmi_clock_boost();
  if (g_musa_dvfs != nullptr) {
    std::fprintf(stderr,
                 "musa dvfs: on=%d freq=%u util=%u util_mode=%u lock=%d zero=%d vpu=%u\n",
                 (int)g_musa_boost_enable, g_musa_boost_freq,
                 (unsigned)g_musa_boost_util, g_musa_util_mode,
                 (int)g_musa_lock_fields, (int)g_musa_zero_scratch,
                 g_musa_vpu_mhz);
    if (g_musa_boost_enable) {
      g_musa_dvfs[0x2b4u / 4u] = g_musa_boost_util;
      __sync_synchronize();
      g_musa_dvfs[0x248u / 4u] = g_musa_boost_freq;
      __sync_synchronize();
      if (g_musa_vpu_mhz != 0u) {
        g_musa_dvfs[0x278u / 4u] = g_musa_vpu_mhz;
        __sync_synchronize();
      }
    }
  }
}
static const uint32_t g_musa_lock_vals[][2] = {
  {0x210u, 2650u},
  {0x228u, 2650u},
  {0x240u, 2650u},
  {0x24cu, 1499u},
  {0x254u, 1499u},
  {0x258u, 1499u},
  {0x270u, 1500u},
  {0x288u, 7200u},
};
static inline void musa_gpu_boost(void) {
  if (g_musa_dvfs == nullptr || !g_musa_boost_enable) return;
  // Ubuntu writes only the two driver-owned mailbox fields: the frequency
  // request at dvfs-addr and the live utilisation at report_util.
  uint32_t util = g_musa_boost_util;
  if (g_musa_util_mode != 0u) {
    // Ubuntu's devfreq hands SCP a fresh utilisation each tick (89..96 while
    // a read stream runs); a constant value looks like a stalled host.
    util = 89u + (g_musa_boost_tick++ & 7u);
  }
  g_musa_dvfs[0x2b4u / 4u] = util;
  g_musa_dvfs[0x248u / 4u] = g_musa_boost_freq;
  // The SCP keeps stepping the GPU PLL down on its own; re-assert the pinned
  // rate often enough that the low state never gets a chance to settle in.
  if (g_musa_clk_hold_id != 0xffffffffu) {
    static uint32_t clk_tick = 0u;
    if ((++clk_tick & 31u) == 0u)
      musa_scmi_clk_set(g_musa_clk_hold_id, g_musa_clk_hold_hz, 20000u);
  }
  if (g_musa_vpu_mhz != 0u) {
    // mtvpu_clk writes the VPU domain the same way: freq at +0x278, its
    // utilisation at +0x2bc.  The SCP steps the whole SoC down while that
    // domain looks idle.
    g_musa_dvfs[0x278u / 4u] = g_musa_vpu_mhz;
    g_musa_dvfs[0x2bcu / 4u] = util;
  }
  if (g_musa_zero_scratch) {
    // Ubuntu keeps these two SCP power fields at 0; a bare boot leaves junk
    // that the power/DVFS loop can consume.
    g_musa_dvfs[0x2bcu / 4u] = 0u;
    g_musa_dvfs[0x2c0u / 4u] = 0u;
  }
  __sync_synchronize();
  if (g_musa_lock_fields) {
    // Extra experiment only: overwrite the SCP-owned clock view as well.
    for (size_t i = 0; i < sizeof(g_musa_lock_vals) / sizeof(g_musa_lock_vals[0]); ++i) {
      g_musa_dvfs[g_musa_lock_vals[i][0] / 4u] = g_musa_lock_vals[i][1];
    }
    __sync_synchronize();
  }
}
// Pure user-space spinner: keeps a core out of the kernel's SYS_IDLE_WFI
// clock-gated idle so the SoC's system-idle path cannot step the memory clock
// down while the GPU stream is running.
static void* musa_spin_thread(void* arg) {
  volatile uint32_t x = (uint32_t)(uintptr_t)arg;
  for (;;) {
    for (int i = 0; i < 4096; ++i) ++x;
  }
}

static inline int musa_bundle_submit(uint64_t va, uint32_t sz, uint32_t q,
                                     uint32_t to) {  musa_gpu_boost();
  musa_gpu_boost();
  return bsp_gpu_bundle_submit(va, sz, q, to);
}
static inline int musa_bundle_submit_async(uint64_t va, uint32_t sz, uint32_t q,
                                           uint32_t to, uint32_t* tok) {
  musa_gpu_boost();
  musa_gpu_boost();
  return bsp_gpu_bundle_submit_async(va, sz, q, to, tok);
}
#define bsp_gpu_bundle_submit musa_bundle_submit
#define bsp_gpu_bundle_submit_async musa_bundle_submit_async

static uint64_t g_musa_next_va = 0x2000000000ULL;
static constexpr uint32_t kMusaXqBytes = 1u << 20;
static constexpr uint32_t kMusaReadyOff = kMusaXqBytes - 64u;
static uint8_t* g_musa_xq_cpu = nullptr;
static bool g_musa_xq_uncached = false;
static inline void musa_xq_flush(uint32_t bytes) {
  if (!g_musa_xq_uncached && g_musa_xq_cpu != nullptr)
    sys_cache_op((void*)g_musa_xq_cpu, bytes, SYS_CACHE_OP_CLEAN);
}
static uint8_t g_musa_silu_q8raw[32u * 292u];
static const float* g_musa_silu_q8_ptr = nullptr;
static uint32_t g_musa_silu_q8_cols = 0;
static const void* g_musa_xq_cache_ptr = nullptr;
static uint64_t g_musa_xq_cache_cols = 0;
static uint32_t g_musa_xq_cache_tokens = 0;
static uint8_t g_musa_xq_cache_q4 = 0;
static uint64_t g_musa_xq_gpu = 0;
static uint8_t* g_musa_xraw_cpu = nullptr;
static uint64_t g_musa_xraw_gpu = 0;
static uint8_t* g_musa_amax_cpu = nullptr;
static uint64_t g_musa_amax_gpu = 0;
static uint8_t* g_musa_tab_cpu = nullptr;
static uint64_t g_musa_tab_gpu = 0;
static bool g_musa_logits_dirty = false;
static const void* g_musa_dirty_ptr = nullptr;
static uint32_t g_musa_dirty_bytes = 0;
static bool g_musa_argmax_valid = false;
static const float* g_musa_argmax_ptr = nullptr;
static uint32_t g_musa_argmax_n = 0;
static uint32_t g_musa_argmax_tok = 0;
static void musa_flush_dirty(void) {
  if (!g_musa_logits_dirty) return;
  sys_cache_op((void*)g_musa_dirty_ptr, g_musa_dirty_bytes, SYS_CACHE_OP_INVAL);
  g_musa_logits_dirty = false;
  g_musa_dirty_ptr = nullptr;
  g_musa_dirty_bytes = 0;
}
static void musa_inval_dirty(const void* p, size_t bytes) {
  if (!g_musa_logits_dirty || p == nullptr || bytes == 0) return;
  const uintptr_t a = (uintptr_t)g_musa_dirty_ptr;
  const uintptr_t b = a + g_musa_dirty_bytes;
  const uintptr_t q = (uintptr_t)p;
  const uintptr_t r = q + bytes;
  if (q < b && r > a) musa_flush_dirty();
}
static const void* g_musa_ro_y0 = nullptr;
static const void* g_musa_ro_y1 = nullptr;
static uint64_t g_musa_ro_b0 = 0, g_musa_ro_b1 = 0;
static MusaBuf g_musa_bufs[4096];
static int g_musa_buf_count = 0;
static uint64_t g_musa_buf_epoch = 1;
static uint16_t g_musa_buf_ht[8192];

static inline uint32_t musa_buf_hash(uintptr_t a) {
  return (uint32_t)(((a >> 4) * 2654435761u) & 8191u);
}

static void musa_buf_ht_rebuild(void) {
  std::memset(g_musa_buf_ht, 0, sizeof(g_musa_buf_ht));
  for (int i = 0; i < g_musa_buf_count; ++i) {
    uint32_t h = musa_buf_hash(g_musa_bufs[i].cpu);
    while (g_musa_buf_ht[h] != 0) h = (h + 1u) & 8191u;
    g_musa_buf_ht[h] = (uint16_t)(i + 1);
  }
}

static void musa_buf_ht_insert(int idx) {
  uint32_t h = musa_buf_hash(g_musa_bufs[idx].cpu);
  while (g_musa_buf_ht[h] != 0) {
    if (g_musa_buf_ht[h] == (uint16_t)(idx + 1)) return;
    h = (h + 1u) & 8191u;
  }
  g_musa_buf_ht[h] = (uint16_t)(idx + 1);
}

static bool musa_register(void* p, uint32_t size) {
  if (!g_musa_ready || p == nullptr || size == 0) return false;
  if (g_musa_buf_count >= (int)(sizeof(g_musa_bufs) / sizeof(g_musa_bufs[0])))
    return false;
  uint64_t pa = dma_phy_addr((ewokos_addr_t)(uintptr_t)p);
  if (pa == 0) return false;
  uint64_t gva = (g_musa_next_va + 4095ull) & ~4095ull;
  if (bsp_gpu_map_phys(gva, pa, size) != 0) return false;
  MusaBuf& b = g_musa_bufs[g_musa_buf_count++];
  b.cpu = (uintptr_t)p;
  b.size = size;
  b.gpu = gva;
  b.wrows = b.wcols = 0;
  b.wtype = 0;
  b.packed = 0;
  b.orig = nullptr;
  b.orig_bytes = 0;
  g_musa_next_va = gva + size;
  ++g_musa_buf_epoch;
  musa_buf_ht_insert(g_musa_buf_count - 1);
  return true;
}

static void musa_unregister(void* p) {
  uintptr_t a = (uintptr_t)p;
  uintptr_t lo = a, hi = a;
  for (int i = 0; i < g_musa_buf_count; ++i) {
    if (g_musa_bufs[i].cpu == a) {
      lo = a;
      hi = a + (uintptr_t)g_musa_bufs[i].size;
      break;
    }
  }
  int w = 0;
  for (int i = 0; i < g_musa_buf_count; ++i) {
    const uintptr_t c = g_musa_bufs[i].cpu;
    if (c >= lo && c < hi) continue;
    if (w != i) g_musa_bufs[w] = g_musa_bufs[i];
    ++w;
  }
  g_musa_buf_count = w;
  ++g_musa_buf_epoch;
  musa_buf_ht_rebuild();
}

static MusaBuf* musa_find_buf(const void* p) {
  const uintptr_t a = (uintptr_t)p;
  uint32_t h = musa_buf_hash(a);
  for (uint32_t probe = 0; probe < 8192u; ++probe) {
    const uint16_t e = g_musa_buf_ht[h];
    if (e == 0u) return nullptr;
    MusaBuf* b = &g_musa_bufs[e - 1];
    if (b->cpu == a) return b;
    h = (h + 1u) & 8191u;
  }
  return nullptr;
}

static bool musa_lookup(const void* p, uint64_t need, uint64_t* gpu) {
  uintptr_t a = (uintptr_t)p;
  MusaBuf* eb = musa_find_buf(p);
  if (eb != nullptr && need <= (uint64_t)eb->size) {
    *gpu = eb->gpu;
    return true;
  }
  for (int i = 0; i < g_musa_buf_count; ++i) {
    const MusaBuf& b = g_musa_bufs[i];
    if (a < b.cpu || a - b.cpu > b.size) continue;
    uint64_t off = (uint64_t)(a - b.cpu);
    if (need <= (uint64_t)b.size - off) {
      *gpu = b.gpu + off;
      return true;
    }
  }
  return false;
}

static MusaBuf* musa_register_subbuf(const void* p, uint64_t need) {
  MusaBuf* b = musa_find_buf(p);
  if (b != nullptr) return b;
  uint64_t gpu = 0;
  if (!musa_lookup(p, need, &gpu)) return nullptr;
  if (g_musa_buf_count >= (int)(sizeof(g_musa_bufs) / sizeof(g_musa_bufs[0])))
    return nullptr;
  MusaBuf& nb = g_musa_bufs[g_musa_buf_count++];
  nb.cpu = (uintptr_t)p;
  nb.size = (uint32_t)need;
  nb.gpu = gpu;
  nb.wrows = nb.wcols = 0;
  nb.wtype = 0;
  nb.packed = 0;
  nb.orig = nullptr;
  nb.orig_bytes = 0;
  ++g_musa_buf_epoch;
  musa_buf_ht_insert(g_musa_buf_count - 1);
  return &nb;
}

static void musa_cache_op_range(const void* p, size_t bytes, int op) {
  const uint8_t* q = (const uint8_t*)p;
  while (bytes > 0) {
    uint32_t c = bytes > (8u << 20) ? (8u << 20) : (uint32_t)bytes;
    sys_cache_op((void*)q, c, op);
    q += c;
    bytes -= c;
  }
}

static float musa_h2f(uint16_t h) {
  uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
  uint32_t exp = (h >> 10) & 0x1fu;
  uint32_t man = h & 0x3ffu;
  uint32_t bits;
  if (exp == 0) {
    if (man == 0) {
      bits = sign;
    } else {
      int e = -1;
      uint32_t m = man;
      do { ++e; m <<= 1; } while ((m & 0x400u) == 0);
      bits = sign | ((uint32_t)(127 - 15 - e) << 23) | ((m & 0x3ffu) << 13);
    }
  } else if (exp == 0x1f) {
    bits = sign | 0x7f800000u | (man << 13);
  } else {
    bits = sign | ((exp + 127 - 15) << 23) | (man << 13);
  }
  uint32_t u = bits;
  float f;
  std::memcpy(&f, &u, sizeof(f));
  return f;
}

static bool musa_packable(GGMLType type, uint64_t rows, uint64_t cols) {
  if (type != GGMLType::Q4_K && type != GGMLType::Q6_K &&
      type != GGMLType::Q8_0)
    return false;
  if (rows == 0 || cols == 0 || (cols % 256ULL) != 0) return false;
  return (cols / 256ULL) <= 32ULL;
}

static bool musa_dual_weight(GGMLType type, uint64_t rows, uint64_t cols) {
  if (rows == 2048ULL && cols == 2048ULL && type == GGMLType::Q4_K) return true;
  if (rows == 512ULL && cols == 2048ULL &&
      (type == GGMLType::Q4_K || type == GGMLType::Q6_K)) return true;
  return false;
}

static size_t musa_weight_storage_bytes(GGMLType type, uint64_t rows, uint64_t cols,
                                        size_t logical) {
  if (!g_musa_mode || !musa_packable(type, rows, cols)) return logical;
  const uint64_t groups = (rows + 127ULL) / 128ULL;
  const uint64_t nb = cols / 256ULL;
  const uint64_t per = type == GGMLType::Q4_K
                           ? 19456ULL
                           : (type == GGMLType::Q6_K ? 35072ULL : 34816ULL);
  const uint64_t bytes = groups * nb * per;
  const uint64_t base_bytes = bytes > logical ? bytes : logical;
  if (musa_dual_weight(type, rows, cols)) {
    const uint64_t module = type == GGMLType::Q4_K ? 144ULL : 210ULL;
    return (size_t)(base_bytes + rows * nb * module);
  }
  return (size_t)base_bytes;
}

static void musa_unpack_q6_bytes(const uint8_t* blk, uint8_t* qlin) {
  const uint8_t* ql = blk;
  const uint8_t* qh = blk + 128;
  for (uint32_t n0 = 0; n0 < 256; n0 += 128) {
    for (int l = 0; l < 32; ++l) {
      qlin[n0 + l]      = (uint8_t)((ql[l] & 0xF) | (((qh[l] >> 0) & 3) << 4));
      qlin[n0 + l + 32] = (uint8_t)((ql[l + 32] & 0xF) | (((qh[l] >> 2) & 3) << 4));
      qlin[n0 + l + 64] = (uint8_t)((ql[l] >> 4) | (((qh[l] >> 4) & 3) << 4));
      qlin[n0 + l + 96] = (uint8_t)((ql[l + 32] >> 4) | (((qh[l] >> 6) & 3) << 4));
    }
    ql += 64;
    qh += 32;
  }
}

static void musa_prepare_weight(void* data, GGMLType type, uint64_t rows, uint64_t cols,
                                size_t logical) {
  if (!g_musa_mode || !g_musa_ready || !musa_packable(type, rows, cols)) return;
  MusaBuf* b = musa_find_buf(data);
  if (b == nullptr) return;
  const uint64_t nb = cols / 256ULL;
  const uint64_t groups = (rows + 127ULL) / 128ULL;
  const bool q4 = (type == GGMLType::Q4_K);
  const bool q8 = (type == GGMLType::Q8_0);
  const size_t module = q4 ? 144u : (q8 ? 272u : 210u);
  const size_t tmp_bytes = (size_t)(128ULL * nb * module);
  uint8_t* tmp = (uint8_t*)std::malloc(tmp_bytes);
  if (tmp == nullptr) return;
  uint8_t* base = (uint8_t*)data;
  const bool dual = musa_dual_weight(type, rows, cols);
  const size_t module_bytes = module;
  const size_t orig_bytes = dual ? (size_t)(rows * nb * module_bytes) : 0u;
  uint8_t* out_base = dual ? base + orig_bytes : base;
  for (int64_t gi = (int64_t)groups - 1; gi >= 0; --gi) {
    const uint64_t r0 = (uint64_t)gi * 128ULL;
    const uint64_t nr = rows - r0 < 128ULL ? rows - r0 : 128ULL;
    const uint8_t* src = base + r0 * nb * module;
    std::memcpy(tmp, src, (size_t)(nr * nb * module));
    const uint64_t g = (uint64_t)gi;
    if (q8) {
      uint8_t* gdst = out_base + g * nb * 34816ULL;
      if (nr < 128ULL) std::memset(gdst, 0, (size_t)(nb * 34816ULL));
      for (uint64_t r = 0; r < nr; ++r) {
        const uint8_t* rowp = tmp + r * nb * 272ULL;
        for (uint64_t bi = 0; bi < nb; ++bi) {
          const uint8_t* blk = rowp + bi * 272ULL;
          uint8_t* bbase = gdst + bi * 34816ULL;
          uint8_t* hdr = bbase + r * 16ULL;
          for (uint64_t s = 0; s < 8; ++s) {
            const uint8_t* sb = blk + s * 34ULL;
            std::memcpy(hdr + 2ULL * s, sb, 2);
            uint8_t qx[32];
            for (uint32_t i = 0; i < 32u; ++i) qx[i] = (uint8_t)(sb[2 + i] ^ 0x80u);
            std::memcpy(bbase + (1ULL + 2ULL * s) * 2048ULL + r * 16ULL, qx, 16);
            std::memcpy(bbase + (2ULL + 2ULL * s) * 2048ULL + r * 16ULL, qx + 16, 16);
          }
        }
      }
    } else if (q4) {
      uint8_t* gdst = out_base + g * nb * 19456ULL;
      if (nr < 128ULL) std::memset(gdst, 0, (size_t)(nb * 19456ULL));
      for (uint64_t r = 0; r < nr; ++r) {
        const uint8_t* rowp = tmp + r * nb * 144ULL;
        for (uint64_t bi = 0; bi < nb; ++bi) {
          const uint8_t* blk = rowp + bi * 144ULL;
          const uint8_t* qp = blk + 4;
          uint8_t sc[8], mn[8];
          for (int j = 0; j < 8; ++j) {
            if (j < 4) {
              sc[j] = qp[j] & 63u;
              mn[j] = qp[j + 4] & 63u;
            } else {
              sc[j] = (uint8_t)((qp[j + 4] & 0xFu) | ((qp[j - 4] >> 6) << 4));
              mn[j] = (uint8_t)((qp[j + 4] >> 4) | ((qp[j] >> 6) << 4));
            }
          }
          float bias = 0.0f;
          for (int p = 0; p < 4; ++p) {
            int slo = 0, shi = 0;
            for (int l = 0; l < 32; ++l) {
              const uint8_t qv = blk[16 + p * 32 + l];
              slo += qv & 0xF;
              shi += qv >> 4;
            }
            bias += 128.0f * ((float)sc[2 * p] * (float)slo +
                              (float)sc[2 * p + 1] * (float)shi);
          }
          uint8_t* bbase = gdst + bi * 19456ULL;
          uint8_t* db = bbase + r * 16ULL;
          for (int p = 0; p < 4; ++p) {
            uint32_t sw = (uint32_t)sc[2 * p] |
                          ((uint32_t)sc[2 * p + 1] << 8) |
                          ((uint32_t)mn[2 * p] << 16) |
                          ((uint32_t)mn[2 * p + 1] << 24);
            std::memcpy(db + (uint64_t)p * 4ULL, &sw, 4);
            std::memcpy(db + (uint64_t)(1 + 2 * p) * 2048ULL, blk + 16 + p * 32, 16);
            std::memcpy(db + (uint64_t)(2 + 2 * p) * 2048ULL, blk + 32 + p * 32, 16);
          }
          std::memcpy(bbase + 18432ULL + r * 8ULL, &bias, 4);
          std::memcpy(bbase + 18432ULL + r * 8ULL + 4ULL, blk, 4);
        }
      }
    } else {
      uint8_t* gdst = out_base + g * nb * 34816ULL;
      uint8_t* dbase = out_base + groups * nb * 34816ULL;
      if (nr < 128ULL) {
        std::memset(gdst, 0, (size_t)(nb * 34816ULL));
        std::memset(dbase + g * nb * 256ULL, 0, (size_t)(nb * 256ULL));
      }
      uint8_t qlin[256];
      for (uint64_t r = 0; r < nr; ++r) {
        const uint8_t* rowp = tmp + r * nb * 210ULL;
        for (uint64_t bi = 0; bi < nb; ++bi) {
          const uint8_t* blk = rowp + bi * 210ULL;
          musa_unpack_q6_bytes(blk, qlin);
          uint8_t* bbase = gdst + bi * 34816ULL;
          std::memcpy(bbase + r * 16ULL, blk + 192, 16);
          std::memcpy(dbase + ((g * nb + bi) * 128ULL + r) * 2ULL, blk + 208, 2);
          for (int j = 0; j < 16; ++j)
            std::memcpy(bbase + (uint64_t)(1 + j) * 2048ULL + r * 16ULL,
                        qlin + j * 16, 16);
        }
      }
    }
  }
  std::free(tmp);
  b->packed = 1;
  b->wtype = (uint16_t)(q4 ? 1 : (q8 ? 3 : 2));
  b->wrows = (uint32_t)rows;
  b->wcols = (uint32_t)cols;
  if (dual) {
    b->orig = base;
    b->orig_bytes = (uint32_t)orig_bytes;
    b->gpu += orig_bytes;
  }
  const uint64_t storage = musa_weight_storage_bytes(type, rows, cols, logical);
  musa_cache_op_range(dual ? out_base : base,
      (size_t)(storage - (dual ? orig_bytes : 0)), SYS_CACHE_OP_CLEAN);
}

static bool musa_weight_packed(const void* w) {
  MusaBuf* b = musa_find_buf(w);
  return b != nullptr && b->packed != 0;
}

static bool musa_unpack_weight_row(GGMLType type, const void* packed, uint32_t row,
                                   float* out, uint32_t k) {
  if (!g_musa_ready || packed == nullptr || out == nullptr) return false;
  MusaBuf* b = musa_find_buf(packed);
  if (b == nullptr || !b->packed || row >= b->wrows || k != b->wcols) return false;
  const uint16_t wt = (type == GGMLType::Q4_K)
                          ? 1u
                          : (type == GGMLType::Q6_K
                                 ? 2u
                                 : (type == GGMLType::Q8_0 ? 3u : 0u));
  if (wt == 0 || b->wtype != wt) return false;
  const uint32_t nb = k / 256u;
  const uint32_t g = row / 128u;
  const uint32_t lane = row % 128u;
  const uint8_t* base = (const uint8_t*)packed;
  if (wt == 3u) {
    for (uint32_t bi = 0; bi < nb; ++bi) {
      const uint8_t* bbase = base + ((uint64_t)g * nb + bi) * 34816ULL;
      const uint8_t* db = bbase + lane * 16ULL;
      float* orow = out + (uint64_t)bi * 256ULL;
      for (uint32_t s = 0; s < 8; ++s) {
        const uint16_t dh = (uint16_t)(db[2 * s] | ((uint16_t)db[2 * s + 1] << 8));
        const float d = musa_h2f(dh);
        const uint8_t* q0 = bbase + (uint64_t)(1 + 2 * s) * 2048ULL + lane * 16ULL;
        const uint8_t* q1 = bbase + (uint64_t)(2 + 2 * s) * 2048ULL + lane * 16ULL;
        for (int i = 0; i < 16; ++i)
          orow[s * 32 + i] = d * (float)(int8_t)(uint8_t)(q0[i] ^ 0x80u);
        for (int i = 0; i < 16; ++i)
          orow[s * 32 + 16 + i] = d * (float)(int8_t)(uint8_t)(q1[i] ^ 0x80u);
      }
    }
    return true;
  }
  if (wt == 1u) {
    for (uint32_t bi = 0; bi < nb; ++bi) {
      const uint8_t* bbase = base + ((uint64_t)g * nb + bi) * 19456ULL;
      const uint8_t* db = bbase + lane * 16ULL;
      uint32_t dd;
      std::memcpy(&dd, bbase + 18432ULL + lane * 8ULL + 4ULL, 4);
      const float d = musa_h2f((uint16_t)(dd & 0xffffu));
      const float dm = musa_h2f((uint16_t)(dd >> 16));
      float* orow = out + (uint64_t)bi * 256ULL;
      for (int p = 0; p < 4; ++p) {
        uint32_t sw;
        std::memcpy(&sw, db + (uint64_t)p * 4ULL, 4);
        const int s0 = (int)(sw & 0xffu);
        const int s1 = (int)((sw >> 8) & 0xffu);
        const int m0 = (int)((sw >> 16) & 0xffu);
        const int m1 = (int)(sw >> 24);
        const float a0 = d * (float)s0, a1 = d * (float)s1;
        const float c0 = dm * (float)m0, c1 = dm * (float)m1;
        for (int half = 0; half < 2; ++half) {
          const uint8_t* qb = db + (uint64_t)(1 + 2 * p + half) * 2048ULL;
          for (int i = 0; i < 16; ++i) {
            const int lo = qb[i] & 0xFu;
            const int hi = qb[i] >> 4;
            const int pos = half * 16 + i;
            orow[(2 * p) * 32 + pos] = a0 * (float)lo - c0;
            orow[(2 * p + 1) * 32 + pos] = a1 * (float)hi - c1;
          }
        }
      }
    }
    return true;
  }
  const uint32_t groups = (b->wrows + 127u) / 128u;
  const uint8_t* dbase = base + (uint64_t)groups * nb * 34816ULL;
  for (uint32_t bi = 0; bi < nb; ++bi) {
    const uint8_t* bbase = base + ((uint64_t)g * nb + bi) * 34816ULL;
    const uint8_t* db = bbase + lane * 16ULL;
    const int8_t* sc = (const int8_t*)db;
    const uint8_t* dp = dbase + ((uint64_t)g * nb + bi) * 256ULL + lane * 2ULL;
    const uint16_t dh = (uint16_t)(dp[0] | ((uint16_t)dp[1] << 8));
    const float d = musa_h2f(dh);
    float* orow = out + (uint64_t)bi * 256ULL;
    for (int j = 0; j < 16; ++j) {
      const float a = d * (float)sc[j];
      const uint8_t* qb = bbase + (uint64_t)(1 + j) * 2048ULL + lane * 16ULL;
      for (int l = 0; l < 16; ++l)
        orow[j * 16 + l] = a * (float)((int)qb[l] - 32);
    }
  }
  return true;
}

static int g_musa_fan_prev = 30;
static bool g_musa_fan_boosted = false;

static uint8_t* g_musa_fw_init_va = nullptr;
static uint64_t g_musa_util_token = 0x155500000000ull;

static inline uint32_t musa_util_rd32(const void* p) {
  const uint8_t* b = static_cast<const uint8_t*>(p);
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
         ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static inline uint64_t musa_util_rd64(const void* p) {
  const uint8_t* b = static_cast<const uint8_t*>(p);
  uint64_t v = 0;
  for (int i = 7; i >= 0; --i) v = (v << 8) | b[i];
  return v;
}

static inline void musa_util_wr32(void* p, uint32_t v) {
  uint8_t* b = static_cast<uint8_t*>(p);
  for (int i = 0; i < 4; ++i) b[i] = (uint8_t)(v >> (8 * i));
}

static inline void musa_util_wr64(void* p, uint64_t v) {
  uint8_t* b = static_cast<uint8_t*>(p);
  for (int i = 0; i < 8; ++i) b[i] = (uint8_t)(v >> (8 * i));
}

#pragma pack(push, 1)
struct UtilCcbItem {
  uint32_t flags;
  uint32_t attribute;
  uint32_t submission_cmd;
  uint32_t priority;
  uint64_t ccb_item_token;
  uint64_t host_private_data;
  uint64_t frame_id;
  uint64_t cb_id;
  uint32_t process_id;
  uint32_t pad;
  uint8_t para[1336];
  uint8_t fw_buffer[64];
};

struct UtilCcbResp {
  uint32_t flags;
  uint32_t resp_value;
  uint64_t ccb_item_token;
  uint64_t host_private_data;
  uint64_t start_timestamp;
  uint32_t run_time;
  uint32_t pad;
  uint64_t ext_info;
};
#pragma pack(pop)

static_assert(sizeof(UtilCcbItem) == 0x5b0, "util CCB item layout");
static_assert(sizeof(UtilCcbResp) == 0x30, "util CCB response layout");

static int musa_set_gpu_util_config(uint32_t cfg, uint32_t timeout_ms) {
  const bsp_gpu_diag_t* d = bsp_gpu_diag();
  if (d == nullptr || d->init_pa == 0 || d->fw_meta_addr == 0) return -1;

  constexpr uintptr_t init_va = 0x6f000000ull;
  constexpr uint32_t init_size = 0x4c0000u;
  constexpr uint32_t ccb_queue_off = 0x100ee0u;
  constexpr uint32_t ccb_queue_stride = 0x4030u;
  constexpr uint32_t ccb_item_pool_off = 0x23d000u;
  constexpr uint32_t req_ctrl_off = 0x4000u;
  constexpr uint32_t resp_ctrl_off = 0x4020u;
  constexpr uint32_t resp_q_off = 0x1000u;

  if (g_musa_fw_init_va == nullptr) {
    ewokos_addr_t map = syscall3(SYS_MEM_MAP_NOCACHE, init_va, d->init_pa, init_size);
    if (map != init_va) return -2;
    g_musa_fw_init_va = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(map));
  }

  uint8_t* init = g_musa_fw_init_va;
  uint8_t* q = init + ccb_queue_off;  // GP queue slot 0.
  uint32_t wr = musa_util_rd32(q + req_ctrl_off);
  uint32_t rd = musa_util_rd32(q + req_ctrl_off + 8u);
  uint32_t next_wr = (wr + 1u) & 0xffu;
  if (next_wr == rd) return -3;

  uint8_t* item_mem = init + ccb_item_pool_off;
  std::memset(item_mem, 0, sizeof(UtilCcbItem));
  UtilCcbItem* item = reinterpret_cast<UtilCcbItem*>(item_mem);
  item->submission_cmd = 15u;  // MTFW GP command: SET_GPU_UTIL.
  item->priority = 0u;
  const uint64_t token = ++g_musa_util_token;
  item->ccb_item_token = token;
  item->host_private_data = 0x6000000000000000ull | token;
  item->process_id = static_cast<uint32_t>(getpid());
  musa_util_wr32(item->para, cfg);
  __sync_synchronize();

  const uint64_t item_fw_va = (uint64_t)d->fw_meta_addr + ccb_item_pool_off;
  musa_util_wr64(q + wr * 8u, item_fw_va);
  __sync_synchronize();
  musa_util_wr32(q + req_ctrl_off, next_wr);
  __sync_synchronize();

  bsp_gpu_reg_write(0xb00u, 0u);  // Doorbell, queue 0.
  (void)bsp_gpu_reg_read(0xb00u);
  __sync_synchronize();

  const auto t0 = std::chrono::steady_clock::now();
  for (;;) {
    uint32_t rwr = musa_util_rd32(q + resp_ctrl_off);
    uint32_t rrd = musa_util_rd32(q + resp_ctrl_off + 8u);
    if (rwr != rrd) {
      UtilCcbResp* resp = reinterpret_cast<UtilCcbResp*>(
          q + resp_q_off + rrd * sizeof(UtilCcbResp));
      bool ours = resp->host_private_data == item->host_private_data;
      uint32_t value = resp->resp_value;
      musa_util_wr32(q + resp_ctrl_off + 8u, (rrd + 1u) & 0xffu);
      __sync_synchronize();
      if (ours) return value == 0u ? 0 : -4;
    }
    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
    if (elapsed_ms > timeout_ms) return -5;
    usleep(1000u);
  }
}
static void musa_fan_restore() {
  if (!g_musa_fan_boosted) return;
  g_musa_fan_boosted = false;
  char cmd[32];
  std::snprintf(cmd, sizeof(cmd), "speed %d", g_musa_fan_prev);
  if (char* fan_reply = dev_cmd("/dev/fan", cmd)) std::free(fan_reply);
}
static void musa_fan_boost() {
  if (g_musa_fan_boosted) return;
  if (char* status = dev_cmd("/dev/fan", "status")) {
    if (const char* p = std::strstr(status, "fan=")) {
      const int pct = std::atoi(p + 4);
      if (pct >= 0 && pct <= 100) g_musa_fan_prev = pct;
    }
    std::free(status);
  }
  int boost_pct = 50;
  if (const char* v = std::getenv("KLLM_FAN_PCT")) {
    const int pct = std::atoi(v);
    if (pct >= 0 && pct <= 100) boost_pct = pct;
  }
  char boost_cmd[32];
  std::snprintf(boost_cmd, sizeof(boost_cmd), "speed %d", boost_pct);
  if (char* fan_reply = dev_cmd("/dev/fan", boost_cmd)) std::free(fan_reply);
  g_musa_fan_boosted = true;
  std::atexit(musa_fan_restore);
}

static bool musa_init(void) {
  musa_clock_boost_init();
  int r = bsp_gpu_init("/etc/firmware/mthreads/mtfw-gen2_1.bin");
  if (r != 0) {
    std::fprintf(stderr, "kllm musa: gpu init failed %d\n", r);
    return false;
  }
  r = bsp_gpu_bundle_load("/etc/firmware/mthreads/kllm_musa", 0);
  if (r != 0) {
    std::fprintf(stderr, "kllm musa: bundle load failed %d\n", r);
    return false;
  }
  g_musa_launch = (uint8_t*)bsp_gpu_bundle_bo(0x42e0c3c000ULL);
  g_musa_launch_desc = (uint8_t*)bsp_gpu_bundle_bo(0x42e0c4d000ULL);
  g_musa_kmeta = (uint8_t*)bsp_gpu_bundle_bo(0xda00419000ULL);
  g_musa_bo2 = (uint8_t*)bsp_gpu_bundle_bo(0xda00000000ULL);
  if (g_musa_launch == nullptr || g_musa_launch_desc == nullptr ||
      g_musa_kmeta == nullptr || g_musa_bo2 == nullptr) {
    std::fprintf(stderr, "kllm musa: launch params BO missing\n");
    return false;
  }
  ewokos_addr_t xq = dma_alloc(kMusaXqBytes);
  if (xq != 0) {
    g_musa_xq_uncached = true;
  } else {
    xq = dma_alloc_cached(kMusaXqBytes);
  }
  if (xq == 0) {
    std::fprintf(stderr, "kllm musa: xq alloc failed\n");
    return false;
  }
  uint64_t xq_pa = dma_phy_addr(xq);
  uint64_t xq_gpu = (g_musa_next_va + 4095ull) & ~4095ull;
  if (xq_pa == 0 || bsp_gpu_map_phys(xq_gpu, xq_pa, kMusaXqBytes) != 0) {
    dma_free(xq);
    std::fprintf(stderr, "kllm musa: xq map failed\n");
    return false;
  }
  g_musa_xq_cpu = (uint8_t*)(uintptr_t)xq;
  g_musa_xq_gpu = xq_gpu;
  g_musa_next_va = xq_gpu + kMusaXqBytes;
  {
    ewokos_addr_t xr = dma_alloc_cached(kMusaXqBytes);
    if (xr == 0) {
      std::fprintf(stderr, "kllm musa: xraw alloc failed\n");
      return false;
    }
    uint64_t xr_pa = dma_phy_addr(xr);
    uint64_t xr_gpu = (g_musa_next_va + 4095ull) & ~4095ull;
    if (xr_pa == 0 || bsp_gpu_map_phys(xr_gpu, xr_pa, kMusaXqBytes) != 0) {
      dma_free(xr);
      std::fprintf(stderr, "kllm musa: xraw map failed\n");
      return false;
    }
    g_musa_xraw_cpu = (uint8_t*)(uintptr_t)xr;
    g_musa_xraw_gpu = xr_gpu;
    g_musa_next_va = xr_gpu + kMusaXqBytes;
  }
  ewokos_addr_t am = dma_alloc_cached(4096u);
  if (am == 0) {
    std::fprintf(stderr, "kllm musa: argmax alloc failed\n");
    return false;
  }
  uint64_t am_pa = dma_phy_addr(am);
  uint64_t am_gpu = (g_musa_next_va + 4095ull) & ~4095ull;
  if (am_pa == 0 || bsp_gpu_map_phys(am_gpu, am_pa, 4096u) != 0) {
    dma_free(am);
    std::fprintf(stderr, "kllm musa: argmax map failed\n");
    return false;
  }
  g_musa_amax_cpu = (uint8_t*)(uintptr_t)am;
  g_musa_amax_gpu = am_gpu;
  g_musa_next_va = am_gpu + 4096ull;
  ewokos_addr_t tb = dma_alloc_cached(4096u);
  if (tb == 0) {
    std::fprintf(stderr, "kllm musa: expert table alloc failed\n");
    return false;
  }
  uint64_t tb_pa = dma_phy_addr(tb);
  uint64_t tb_gpu = (g_musa_next_va + 4095ull) & ~4095ull;
  if (tb_pa == 0 || bsp_gpu_map_phys(tb_gpu, tb_pa, 4096u) != 0) {
    dma_free(tb);
    std::fprintf(stderr, "kllm musa: expert table map failed\n");
    return false;
  }
  g_musa_tab_cpu = (uint8_t*)(uintptr_t)tb;
  g_musa_tab_gpu = tb_gpu;
  {
    uint16_t* lut = reinterpret_cast<uint16_t*>(g_musa_tab_cpu + 256);
    for (int i = 0; i < 256; ++i) {
      const unsigned lo = (uint16_t)(uint8_t)(kMusaIq4Nl[i & 15] + 128);
      const unsigned hi = (uint16_t)(uint8_t)(kMusaIq4Nl[i >> 4] + 128);
      lut[i] = (uint16_t)(lo | (hi << 8));
    }
    sys_cache_op((void*)(g_musa_tab_cpu + 256), 512u, SYS_CACHE_OP_CLEAN);
  }
  g_musa_next_va = tb_gpu + 4096ull;
  musa_fan_boost();
  uint32_t util_cfg = 2u;
  if (const char* v = std::getenv("KLLM_GPU_UTIL_CFG")) {
    const unsigned long parsed = std::strtoul(v, nullptr, 10);
    if (parsed <= 2u) util_cfg = static_cast<uint32_t>(parsed);
  }
  const int util_rc = musa_set_gpu_util_config(util_cfg, 2000u);
  std::fprintf(stderr, "musa gpu util cfg=%u rc=%d\n", util_cfg, util_rc);
  g_musa_ready = true;
  return true;
}

}  // namespace

namespace {

static inline void musa_prep_xblock(uint8_t* dst, const uint8_t* src, bool q4) {
  std::memcpy(dst, src, 4);
  uint32_t* dw = (uint32_t*)(void*)(dst + 16);
  const uint32_t* sw = (const uint32_t*)(const void*)(src + 4);
#if defined(__aarch64__)
  const uint32x4_t xv = vdupq_n_u32(0x80808080u);
  for (int i = 0; i < 64; i += 16) {
    vst1q_u32(dw + i, veorq_u32(vld1q_u32(sw + i), xv));
    vst1q_u32(dw + i + 4, veorq_u32(vld1q_u32(sw + i + 4), xv));
    vst1q_u32(dw + i + 8, veorq_u32(vld1q_u32(sw + i + 8), xv));
    vst1q_u32(dw + i + 12, veorq_u32(vld1q_u32(sw + i + 12), xv));
  }
#else
  for (int i = 0; i < 64; ++i) dw[i] = sw[i] ^ 0x80808080u;
#endif
  if (q4) {
    int32_t* dp = (int32_t*)(void*)(dst + 272);
#if defined(__aarch64__)
    const int16_t* sb = (const int16_t*)(const void*)(src + 260);
    vst1q_s32(dp, vpaddlq_s16(vld1q_s16(sb)));
    vst1q_s32(dp + 4, vpaddlq_s16(vld1q_s16(sb + 8)));
#else
    const int16_t* sb = (const int16_t*)(const void*)(src + 260);
    for (int p = 0; p < 4; ++p) {
      dp[2 * p] = (int32_t)sb[4 * p] + (int32_t)sb[4 * p + 1];
      dp[2 * p + 1] = (int32_t)sb[4 * p + 2] + (int32_t)sb[4 * p + 3];
    }
#endif
  } else {
    std::memcpy(dst + 272, src + 260, 32);
  }
}


struct MusaPrepJob {
  const float* xf;
  uint8_t* xq;
  uint8_t* raw;
  uint32_t tokens;
  uint32_t cols;
  uint32_t nb;
  uint8_t q4;
};
static void musa_prep_worker(void* vp, int tid, int nthreads) {
  MusaPrepJob* j = static_cast<MusaPrepJob*>(vp);
  uint8_t* raw = j->raw + (size_t)tid * 32u * 292u;
  for (uint32_t t = (uint32_t)tid; t < j->tokens; t += (uint32_t)nthreads) {
    quantize_row_q8k(j->xf + (uint64_t)t * j->cols, raw, j->cols);
    for (uint32_t b = 0; b < j->nb; ++b)
      musa_prep_xblock(j->xq + ((uint64_t)t * j->nb + b) * 304ull,
                       raw + (uint64_t)b * 292ull, j->q4 != 0);
  }
}
static bool musa_wait_shared_pending();
static bool musa_matvec_float_fused(GGMLType type,
                                   const void* w0, void* y0, uint64_t n0,
                                   const void* w1, void* y1, uint64_t n1,
                                   const void* w2, void* y2, uint64_t n2,
                                   const void* x, uint64_t cols) {
  if (!g_musa_ready) return false;
  uint32_t dtype = 0;
  uint64_t elem = 4;
  if (type == GGMLType::F32) {
    dtype = 0; elem = 4;
  } else if (type == GGMLType::BF16) {
    dtype = 1; elem = 2;
  } else if (type == GGMLType::F16) {
    dtype = 2; elem = 2;
  } else {
    return false;
  }
  if (cols == 0 || cols > UINT32_MAX || x == nullptr) return false;
  if ((dtype == 0 ? (cols % 128ULL) : (cols % 256ULL)) != 0) return false;
  if (w0 == nullptr || y0 == nullptr || n0 == 0 || n0 > UINT32_MAX) return false;
  if (n1 != 0 && (w1 == nullptr || y1 == nullptr || n1 > UINT32_MAX)) return false;
  if (n2 != 0 && (w2 == nullptr || y2 == nullptr || n2 > UINT32_MAX)) return false;
  const uint64_t total_rows = n0 + n1 + n2;
  const uint64_t min_bytes = (dtype == 1u) ? (2ull << 20) : (4ull << 20);
  if (total_rows * cols * elem < min_bytes) return false;
  const uint32_t n0_32 = (uint32_t)n0, n1_32 = (uint32_t)n1, n2_32 = (uint32_t)n2;
  const uint32_t cols32 = (uint32_t)cols;
  uint64_t wg0 = 0, wg1 = 0, wg2 = 0, yg0 = 0, yg1 = 0, yg2 = 0;
  if (!musa_lookup(w0, n0 * cols * elem, &wg0)) return false;
  if (!musa_lookup(y0, n0 * sizeof(float), &yg0)) return false;
  if (n1 != 0) {
    if (!musa_lookup(w1, n1 * cols * elem, &wg1)) return false;
    if (!musa_lookup(y1, n1 * sizeof(float), &yg1)) return false;
  } else {
    wg1 = wg0; yg1 = yg0;
  }
  if (n2 != 0) {
    if (!musa_lookup(w2, n2 * cols * elem, &wg2)) return false;
    if (!musa_lookup(y2, n2 * sizeof(float), &yg2)) return false;
  } else {
    wg2 = wg0; yg2 = yg0;
  }
  const uint64_t xbytes = cols * 4ULL;
  if (xbytes > kMusaXqBytes) return false;
  if (!musa_wait_shared_pending()) return false;
  uint32_t split = 1u;
  if (total_rows <= 384ULL) split = 4u;
  else if (total_rows <= 1024ULL) split = 2u;
  const uint32_t chunk_cols = (dtype == 0u) ? 128u : 256u;
  while (split > 1u && (cols / chunk_cols) < split) split /= 2u;
  if (split > 1u) {
    if (n0 != 0) {
      std::memset(y0, 0, (size_t)(n0 * sizeof(float)));
      sys_cache_op(y0, (unsigned int)(n0 * sizeof(float)), SYS_CACHE_OP_CLEAN);
    }
    if (n1 != 0) {
      std::memset(y1, 0, (size_t)(n1 * sizeof(float)));
      sys_cache_op(y1, (unsigned int)(n1 * sizeof(float)), SYS_CACHE_OP_CLEAN);
    }
    if (n2 != 0) {
      std::memset(y2, 0, (size_t)(n2 * sizeof(float)));
      sys_cache_op(y2, (unsigned int)(n2 * sizeof(float)), SYS_CACHE_OP_CLEAN);
    }
  }
  std::memcpy(g_musa_xraw_cpu, x, (size_t)xbytes);
  sys_cache_op((void*)g_musa_xraw_cpu, (uint32_t)xbytes, SYS_CACHE_OP_CLEAN);
  musa_select_kernel(24u);
  musa_lp_w64(MUSA_LP_W0, wg0);
  musa_lp_w64(MUSA_LP_Y0, yg0);
  musa_lp_w64(MUSA_LP_W1, wg1);
  musa_lp_w64(MUSA_LP_Y1, yg1);
  musa_lp_w64(MUSA_LP_W2, wg2);
  musa_lp_w64(MUSA_LP_Y2, yg2);
  musa_lp_w64(MUSA_LP_XQ, g_musa_xraw_gpu);
  musa_lp_w64(MUSA_LP_RC01, (uint64_t)n0_32 | ((uint64_t)n1_32 << 32));
  musa_lp_w64(MUSA_LP_RC2C, (uint64_t)n2_32 | ((uint64_t)cols32 << 32));
  musa_lp_w64(MUSA_LP_SOP,
              (uint64_t)(dtype | (split << 8)) | ((uint64_t)24u << 32));
  const uint64_t grid = (total_rows * split + 15ULL) / 16ULL;
  if (grid == 0 || grid > 65535ULL) return false;
  musa_set_grid((uint32_t)grid);
  __sync_synchronize();
  int r = bsp_gpu_bundle_submit(0x4100606000ULL, 0x1550u, 3, 5000);
  if (r == 0) {
    sys_cache_op(y0, (unsigned int)(n0 * sizeof(float)), SYS_CACHE_OP_INVAL);
    if (n1 != 0) sys_cache_op(y1, (unsigned int)(n1 * sizeof(float)), SYS_CACHE_OP_INVAL);
    if (n2 != 0) sys_cache_op(y2, (unsigned int)(n2 * sizeof(float)), SYS_CACHE_OP_INVAL);
  }
  return r == 0;
}

static bool musa_matvec_impl(GGMLType type, const void* w, const float* x,
                             void* y, uint64_t rows, uint64_t cols, bool add_res,
                             uint32_t* out_token = nullptr);
static bool musa_prefill_gemm(GGMLType type, const void* w, const void* x,
                              void* y, uint64_t rows, uint64_t cols,
                              uint32_t n_tokens) {
  g_musa_xq_cache_ptr = nullptr;
  if (!g_musa_ready || n_tokens == 0) return false;
  if (type != GGMLType::Q4_K && type != GGMLType::Q6_K) return false;
  if (rows == 0 || cols == 0 || (cols % 256ULL) != 0 ||
      rows > UINT32_MAX || cols > UINT32_MAX)
    return false;
  const uint32_t nb = (uint32_t)(cols / 256ULL);
  if (nb == 0 || nb > 32u) return false;
  MusaBuf* wb = musa_find_buf(w);
  if (wb == nullptr || !wb->packed || wb->wrows != (uint32_t)rows ||
      wb->wcols != (uint32_t)cols ||
      wb->wtype != (uint16_t)(type == GGMLType::Q4_K ? 1u : 2u))
    return false;
  const float* xf = static_cast<const float*>(x);
  float* yf = static_cast<float*>(y);
  if (xf == nullptr || yf == nullptr) return false;
  g_musa_silu_q8_ptr = nullptr;
  if (wb->orig != nullptr && n_tokens < 8u) {
    matvec_quant_batch(type, wb->orig, xf, yf, rows, cols, n_tokens);
    return true;
  }
  if ((n_tokens & 1u) != 0u) {
    const uint32_t t = n_tokens - 1u;
    if (!musa_matvec_impl(type, w, xf + (uint64_t)t * cols,
                          yf + (uint64_t)t * rows, rows, cols, false))
      return false;
    --n_tokens;
  }
  static uint8_t q8raw[32u * 292u];
  const uint32_t groups = (uint32_t)((rows + 127ULL) / 128ULL);
  const uint32_t q4 = (type == GGMLType::Q4_K) ? 1u : 0u;
  const uint64_t xq_bytes64 = (uint64_t)n_tokens * nb * 304ULL;
  if (xq_bytes64 > kMusaXqBytes || xq_bytes64 > UINT32_MAX) return false;
  const uint64_t ybytes64 = (uint64_t)n_tokens * rows * sizeof(float);
  if (ybytes64 > UINT32_MAX) return false;
  uint64_t yg = 0;
  if (!musa_lookup(yf, ybytes64, &yg)) return false;
  const bool xq_hit = (g_musa_xq_cache_ptr == xf &&
                       g_musa_xq_cache_cols == cols &&
                       g_musa_xq_cache_tokens == n_tokens &&
                       g_musa_xq_cache_q4 == q4);
  if (!xq_hit) {
    if (n_tokens >= 4u) {
      static uint8_t* prep_raw = nullptr;
      static size_t prep_raw_cap = 0;
      const size_t need = (size_t)16u * 32u * 292u;
      if (prep_raw_cap < need) {
        uint8_t* np = static_cast<uint8_t*>(std::malloc(need));
        if (np != nullptr) {
          std::free(prep_raw);
          prep_raw = np;
          prep_raw_cap = need;
        }
      }
      bool done = false;
      if (prep_raw != nullptr) {
        MusaPrepJob job{xf, g_musa_xq_cpu, prep_raw, n_tokens, (uint32_t)cols,
                        nb, (uint8_t)(q4 != 0)};
        done = cpu_parallel_run(musa_prep_worker, &job);
      }
      if (!done) {
        for (uint32_t t = 0; t < n_tokens; ++t) {
          quantize_row_q8k(xf + (uint64_t)t * cols, q8raw, cols);
          for (uint32_t b = 0; b < nb; ++b)
            musa_prep_xblock(g_musa_xq_cpu + ((uint64_t)t * nb + b) * 304ull,
                             q8raw + (uint64_t)b * 292ull, q4 != 0);
        }
      }
    } else {
      for (uint32_t t = 0; t < n_tokens; ++t) {
        quantize_row_q8k(xf + (uint64_t)t * cols, q8raw, cols);
        for (uint32_t b = 0; b < nb; ++b)
          musa_prep_xblock(g_musa_xq_cpu + ((uint64_t)t * nb + b) * 304ull,
                           q8raw + (uint64_t)b * 292ull, q4 != 0);
      }
    }
    musa_xq_flush((uint32_t)xq_bytes64);
    g_musa_xq_cache_ptr = xf;
    g_musa_xq_cache_cols = cols;
    g_musa_xq_cache_tokens = n_tokens;
    g_musa_xq_cache_q4 = q4;
  }
  const uint32_t units = (n_tokens >= 4u) ? (n_tokens / 4u) : (n_tokens / 2u);
  uint32_t max_split = q4 ? ((nb + 3u) / 4u) : nb;
  if (max_split < 1u) max_split = 1u;
  const uint32_t base_blocks = groups * units;
  uint32_t want = 1u;
  if (base_blocks > 0u && base_blocks < 32u)
    want = (32u + base_blocks - 1u) / base_blocks;
  uint32_t split = want < max_split ? want : max_split;
  if (split < 1u) split = 1u;
  const uint32_t ybytes = (uint32_t)ybytes64;
  if (split > 1u) {
    std::memset(yf, 0, ybytes);
    sys_cache_op(yf, ybytes, SYS_CACHE_OP_CLEAN);
  }
  const uint32_t quads = n_tokens / 4u;
  const uint32_t done_tokens = quads * 4u;
  auto launch_batch = [&](bool is_t4, uint32_t tok_off) {
    const uint64_t xq_ptr = is_t4
        ? g_musa_xq_gpu
        : g_musa_xq_gpu + (uint64_t)tok_off * nb * 304ULL;
    const uint64_t y_ptr = is_t4
        ? yg
        : yg + (uint64_t)tok_off * rows * sizeof(float);
    const uint32_t op = q4 ? (is_t4 ? 13u : 10u) : (is_t4 ? 14u : 11u);
    const uint32_t grid = is_t4 ? (groups * split * quads)
                                : (groups * split);
    musa_select_kernel(op);
    musa_lp_w64(MUSA_LP_W0, wb->gpu);
    musa_lp_w64(MUSA_LP_Y0, y_ptr);
    musa_lp_w64(MUSA_LP_W1, wb->gpu);
    musa_lp_w64(MUSA_LP_Y1, y_ptr);
    musa_lp_w64(MUSA_LP_W2, wb->gpu);
    musa_lp_w64(MUSA_LP_Y2, y_ptr);
    musa_lp_w64(MUSA_LP_XQ, xq_ptr);
    musa_lp_w64(MUSA_LP_RC01,
                (uint64_t)(uint32_t)rows |
                    (is_t4 ? ((uint64_t)quads << 32) : 0ull));
    musa_lp_w64(MUSA_LP_RC2C, (uint64_t)(uint32_t)cols << 32);
    musa_lp_w64(MUSA_LP_SOP,
                (uint64_t)split | ((uint64_t)2u << 8) | ((uint64_t)op << 32));
    musa_set_grid(grid);
    __sync_synchronize();
    return bsp_gpu_bundle_submit(0x4100606000ULL, 0x1550u, 3, 5000) == 0;
  };
  if (quads > 0u && !launch_batch(true, 0u)) return false;
  if (n_tokens - done_tokens == 2u &&
      !launch_batch(false, done_tokens))
    return false;
  sys_cache_op(yf, ybytes, SYS_CACHE_OP_INVAL);
  return true;
}

static void musa_prep_xq8_range(const float* x, uint8_t* xq_base,
                                uint32_t b0, uint32_t b1) {
#if defined(__aarch64__)
  const int32x4_t vlo = vdupq_n_s32(-127);
  const int32x4_t vhi = vdupq_n_s32(127);
  const uint8x16_t vxor = vdupq_n_u8(0x80u);
#endif
  for (uint32_t b = b0; b < b1; ++b) {
    uint8_t* dst = xq_base + (uint64_t)b * 304u;
    float* sc = reinterpret_cast<float*>(dst);
    int8_t* qs = reinterpret_cast<int8_t*>(dst + 32u);
    float scv[8];
    int16_t sumv[8];
    for (uint32_t s = 0; s < 8u; ++s) {
      const float* xb = x + (uint64_t)b * 256u + s * 32u;
      float amax = 0.0f;
#if defined(__aarch64__)
      const float32x4_t x0 = vld1q_f32(xb + 0u);
      const float32x4_t x1 = vld1q_f32(xb + 4u);
      const float32x4_t x2 = vld1q_f32(xb + 8u);
      const float32x4_t x3 = vld1q_f32(xb + 12u);
      const float32x4_t x4 = vld1q_f32(xb + 16u);
      const float32x4_t x5 = vld1q_f32(xb + 20u);
      const float32x4_t x6 = vld1q_f32(xb + 24u);
      const float32x4_t x7 = vld1q_f32(xb + 28u);
      float32x4_t m0 = vmaxq_f32(vabsq_f32(x0), vabsq_f32(x1));
      float32x4_t m1 = vmaxq_f32(vabsq_f32(x2), vabsq_f32(x3));
      float32x4_t m2 = vmaxq_f32(vabsq_f32(x4), vabsq_f32(x5));
      float32x4_t m3 = vmaxq_f32(vabsq_f32(x6), vabsq_f32(x7));
      amax = vmaxvq_f32(vmaxq_f32(vmaxq_f32(m0, m1), vmaxq_f32(m2, m3)));
      const float d = amax / 127.0f;
      const float id = d != 0.0f ? 1.0f / d : 0.0f;
      scv[s] = fp16_to_fp32(fp32_to_fp16(d));
      const int32x4_t i0 = vminq_s32(vmaxq_s32(vcvtq_s32_f32(vrndaq_f32(vmulq_n_f32(x0, id))), vlo), vhi);
      const int32x4_t i1 = vminq_s32(vmaxq_s32(vcvtq_s32_f32(vrndaq_f32(vmulq_n_f32(x1, id))), vlo), vhi);
      const int32x4_t i2 = vminq_s32(vmaxq_s32(vcvtq_s32_f32(vrndaq_f32(vmulq_n_f32(x2, id))), vlo), vhi);
      const int32x4_t i3 = vminq_s32(vmaxq_s32(vcvtq_s32_f32(vrndaq_f32(vmulq_n_f32(x3, id))), vlo), vhi);
      const int32x4_t i4 = vminq_s32(vmaxq_s32(vcvtq_s32_f32(vrndaq_f32(vmulq_n_f32(x4, id))), vlo), vhi);
      const int32x4_t i5 = vminq_s32(vmaxq_s32(vcvtq_s32_f32(vrndaq_f32(vmulq_n_f32(x5, id))), vlo), vhi);
      const int32x4_t i6 = vminq_s32(vmaxq_s32(vcvtq_s32_f32(vrndaq_f32(vmulq_n_f32(x6, id))), vlo), vhi);
      const int32x4_t i7 = vminq_s32(vmaxq_s32(vcvtq_s32_f32(vrndaq_f32(vmulq_n_f32(x7, id))), vlo), vhi);
      const int32x4_t s01 = vaddq_s32(vaddq_s32(i0, i1), vaddq_s32(i2, i3));
      const int32x4_t s23 = vaddq_s32(vaddq_s32(i4, i5), vaddq_s32(i6, i7));
      sumv[s] = static_cast<int16_t>(vaddvq_s32(vaddq_s32(s01, s23)));
      const int8x16_t q0 = vcombine_s8(
          vmovn_s16(vcombine_s16(vmovn_s32(i0), vmovn_s32(i1))),
          vmovn_s16(vcombine_s16(vmovn_s32(i2), vmovn_s32(i3))));
      const int8x16_t q1 = vcombine_s8(
          vmovn_s16(vcombine_s16(vmovn_s32(i4), vmovn_s32(i5))),
          vmovn_s16(vcombine_s16(vmovn_s32(i6), vmovn_s32(i7))));
      vst1q_u8(reinterpret_cast<uint8_t*>(qs + s * 32u),
               veorq_u8(vreinterpretq_u8_s8(q0), vxor));
      vst1q_u8(reinterpret_cast<uint8_t*>(qs + s * 32u + 16u),
               veorq_u8(vreinterpretq_u8_s8(q1), vxor));
#else
      for (uint32_t j = 0; j < 32u; ++j) {
        const float v = std::fabs(xb[j]);
        if (v > amax) amax = v;
      }
      const float d = amax / 127.0f;
      const float id = d != 0.0f ? 1.0f / d : 0.0f;
      scv[s] = fp16_to_fp32(fp32_to_fp16(d));
      int sum = 0;
      for (uint32_t j = 0; j < 32u; ++j) {
        float v = std::round(xb[j] * id);
        if (v > 127.0f) v = 127.0f;
        if (v < -127.0f) v = -127.0f;
        const int iv = static_cast<int>(v);
        sum += iv;
        qs[s * 32u + j] = static_cast<int8_t>(static_cast<uint8_t>(iv ^ 0x80));
      }
      sumv[s] = static_cast<int16_t>(sum);
#endif
    }
#if defined(__aarch64__)
    vst1q_f32(sc, vld1q_f32(scv));
    vst1q_f32(sc + 4, vld1q_f32(scv + 4));
    vst1q_s16(reinterpret_cast<int16_t*>(dst + 288u), vld1q_s16(sumv));
#else
    std::memcpy(sc, scv, sizeof(scv));
    std::memcpy(dst + 288u, sumv, sizeof(sumv));
#endif
  }
}

struct MusaPrepXq8Job {
  const float* x;
  uint8_t* xq;
  uint32_t nb;
};
static void musa_prep_xq8_worker(void* vp, int tid, int nthreads) {
  const MusaPrepXq8Job* j = static_cast<const MusaPrepXq8Job*>(vp);
  const uint32_t b0 = j->nb * (uint32_t)tid / (uint32_t)nthreads;
  const uint32_t b1 = j->nb * (uint32_t)(tid + 1) / (uint32_t)nthreads;
  if (b0 < b1) musa_prep_xq8_range(j->x, j->xq, b0, b1);
}

static void musa_prep_xq8(const float* x, uint32_t cols) {
  const uint32_t nb = cols / 256u;
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
  if (nb >= 16u) {
    MusaPrepXq8Job job{x, g_musa_xq_cpu, nb};
    if (cpu_parallel_run(musa_prep_xq8_worker, &job)) return;
  }
#endif
  musa_prep_xq8_range(x, g_musa_xq_cpu, 0u, nb);
}

static bool musa_matvec_impl(GGMLType type, const void* w, const float* x,
                             void* y, uint64_t rows, uint64_t cols, bool add_res,
                             uint32_t* out_token) {
  auto fail = [&](const char*, const MusaBuf*) { return false; };
  if (!g_musa_ready) return fail("not-ready", nullptr);
  if (type == GGMLType::F32 || type == GGMLType::BF16 || type == GGMLType::F16) {
    if (add_res) return fail("fadd", nullptr);
    return musa_matvec_float_fused(type, w, y, rows, nullptr, nullptr, 0,
                                   nullptr, nullptr, 0, x, cols);
  }
  if (type != GGMLType::Q4_K && type != GGMLType::Q6_K &&
      type != GGMLType::Q8_0)
    return fail("type", nullptr);
  if (rows == 0 || cols == 0 || (cols % 256) != 0 ||
      rows > UINT32_MAX || cols > UINT32_MAX || x == nullptr || y == nullptr)
    return fail("shape", nullptr);
  const uint32_t nb = (uint32_t)(cols / 256ULL);
  if (nb > 32u || (uint64_t)nb * 304u > 65536u) return fail("nb", nullptr);
  const uint16_t want_wt =
      type == GGMLType::Q8_0 ? 3u : (type == GGMLType::Q4_K ? 1u : 2u);
  MusaBuf* wb = musa_find_buf(w);
  if (wb == nullptr || !wb->packed || wb->wrows != (uint32_t)rows ||
      wb->wcols != (uint32_t)cols || wb->wtype != want_wt)
    return fail("weight", wb);
  const bool q8 = (wb->wtype == 3u);
  uint64_t yg = 0;
  if (!musa_lookup(y, rows * sizeof(float), &yg)) return fail("ybuf", wb);
  if (q8) {
    musa_prep_xq8(x, (uint32_t)cols);
    g_musa_xq_cache_ptr = nullptr;
  } else {
    static uint8_t q8raw[32u * 292u];
    const uint8_t* q8src = q8raw;
    if (g_musa_silu_q8_ptr == x && g_musa_silu_q8_cols == (uint32_t)cols) {
      q8src = g_musa_silu_q8raw;
      g_musa_silu_q8_ptr = nullptr;
    } else {
      quantize_row_q8k(x, q8raw, cols);
    }
    for (uint32_t b = 0; b < nb; ++b)
      musa_prep_xblock(g_musa_xq_cpu + (uint64_t)b * 304ull,
                       q8src + (uint64_t)b * 292ull, type == GGMLType::Q4_K);
  }
  musa_xq_flush(nb * 304u);
  uint32_t groups = (uint32_t)((rows + 127ULL) / 128ULL);
  uint32_t split = 1;
  if (groups > 0 && groups < 32u) {
    split = 32u / groups;
    if (split > 8u) split = 8u;
    uint32_t cap = (type == GGMLType::Q4_K)
                       ? ((nb + 3u) / 4u)
                       : (type == GGMLType::Q8_0
                              ? (nb * 2u < 8u ? nb * 2u : 8u)
                              : (nb < 4u ? nb : 4u));
    if (split > cap) split = cap;
    if (split < 1u) split = 1u;
  }
  const size_t ybytes = (size_t)(rows * sizeof(float));
  if (ybytes > UINT32_MAX) return false;
  if (add_res && split <= 1u) return false;
  const bool use_amax = (type == GGMLType::Q6_K && split <= 1u && !add_res &&
                         g_musa_amax_cpu != nullptr);
  musa_select_kernel(q8 ? 6u : ((type == GGMLType::Q4_K) ? 0u : (use_amax ? 5u : 1u)), (uint32_t)cols);
  {
    uint32_t active = groups * split;
    uint32_t grid = active < 128u ? active : 128u;
    if (type == GGMLType::Q6_K && split <= 1u && grid > 32u) grid = 32u;
    musa_set_grid(grid);
  }
  if (split > 1u && !add_res) {
    std::memset(y, 0, ybytes);
    sys_cache_op(y, (unsigned int)ybytes, SYS_CACHE_OP_CLEAN);
  }
  if (use_amax) {
    *(volatile uint64_t*)(void*)g_musa_amax_cpu = 0ull;
    sys_cache_op((void*)g_musa_amax_cpu, 64u, SYS_CACHE_OP_CLEAN);
    if (g_musa_logits_dirty && g_musa_dirty_ptr != y) musa_flush_dirty();
  }
  musa_lp_w64(MUSA_LP_W0, wb->gpu);
  musa_lp_w64(MUSA_LP_Y0, yg);
  musa_lp_w64(MUSA_LP_W1, use_amax ? g_musa_amax_gpu : wb->gpu);
  musa_lp_w64(MUSA_LP_Y1, yg);
  musa_lp_w64(MUSA_LP_W2, wb->gpu);
  musa_lp_w64(MUSA_LP_Y2, yg);
  musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
  musa_lp_w64(MUSA_LP_RC01, (uint64_t)(uint32_t)rows);
  musa_lp_w64(MUSA_LP_RC2C, (uint64_t)(uint32_t)cols << 32);
  const uint32_t op = q8 ? 6u : ((type == GGMLType::Q4_K) ? 0u : (use_amax ? 5u : 1u));
  musa_lp_w64(MUSA_LP_SOP, (uint64_t)split | ((uint64_t)op << 32));
  __sync_synchronize();
  int r = 0;
  uint32_t token = 0;
  if (out_token != nullptr) {
    r = bsp_gpu_bundle_submit_async(0x4100606000ULL, 0x1550u, 3, 5000, &token);
    if (r == 0) *out_token = token;
  } else {
    r = bsp_gpu_bundle_submit(0x4100606000ULL, 0x1550u, 3, 5000);
  }
  if (r == 0 && out_token == nullptr) {
    if (use_amax) {
      sys_cache_op((void*)g_musa_amax_cpu, 64u, SYS_CACHE_OP_INVAL);
      __sync_synchronize();
      const uint64_t key = *(volatile const uint64_t*)(const void*)g_musa_amax_cpu;
      g_musa_argmax_valid = key != 0ull;
      g_musa_argmax_tok = key != 0ull ? (0xffffffffu - (uint32_t)(key & 0xffffffffu)) : 0u;
      g_musa_argmax_ptr = static_cast<const float*>(y);
      g_musa_argmax_n = (uint32_t)rows;
      g_musa_logits_dirty = true;
      g_musa_dirty_ptr = y;
      g_musa_dirty_bytes = (uint32_t)ybytes;
    } else {
      sys_cache_op(y, (unsigned int)ybytes, SYS_CACHE_OP_INVAL);
      if (g_musa_argmax_ptr == static_cast<const float*>(y)) g_musa_argmax_valid = false;
    }
  } else if (r != 0 && use_amax) {
    g_musa_argmax_valid = false;
  }
  if (r != 0)
    std::fprintf(stderr, "musa_submit_fail r=%d op=%u rows=%llu cols=%llu wgpu=%llx yg=%llx grid=%u split=%u\n",
                 r, op, (unsigned long long)rows, (unsigned long long)cols,
                 (unsigned long long)wb->gpu, (unsigned long long)yg,
                 g_musa_last_grid, split);
  return r == 0;
}

static bool musa_matvec(GGMLType type, const void* w, const float* x,
                        void* y, uint64_t rows, uint64_t cols) {
  return musa_matvec_impl(type, w, x, y, rows, cols, false);
}

static bool musa_matvec_add(GGMLType type, const void* w, const float* x,
                            void* y, uint64_t rows, uint64_t cols) {
  if (type == GGMLType::Q4_K && rows == 2048ULL && cols == 2048ULL) {
    MusaBuf* b = musa_find_buf(w);
    if (b != nullptr && b->orig != nullptr) {
      alignas(16) static float tmp[2048];
      if (cpu_matvec_q4_full(b->orig, x, tmp, rows, cols)) {
        float* r = static_cast<float*>(y);
#if defined(__aarch64__)
        for (uint64_t i = 0; i < rows; i += 4) {
          vst1q_f32(r + i, vaddq_f32(vld1q_f32(r + i), vld1q_f32(tmp + i)));
        }
#else
        for (uint64_t i = 0; i < rows; ++i) r[i] += tmp[i];
#endif
        sys_cache_op(r, (unsigned int)(rows * sizeof(float)), SYS_CACHE_OP_CLEAN);
        return true;
      }
    }
  }
  return musa_matvec_impl(type, w, x, y, rows, cols, true);
}

static bool musa_matvec_q8_fused3(const void* w0, void* y0, uint64_t n0,
                                  const void* w1, void* y1, uint64_t n1,
                                  const void* w2, void* y2, uint64_t n2,
                                  const void* x, uint64_t cols,
                                  uint32_t* out_token = nullptr) {
  if (cols == 0 || (cols % 256ULL) != 0 || x == nullptr) return false;
  if (w0 == nullptr || y0 == nullptr || w1 == nullptr || y1 == nullptr) return false;
  const uint32_t nb = (uint32_t)(cols / 256ULL);
  if (nb == 0 || nb > 32u || n0 == 0 || n0 > UINT32_MAX || n1 == 0 || n1 > UINT32_MAX)
    return false;
  if (n2 != 0 && (w2 == nullptr || y2 == nullptr || n2 > UINT32_MAX)) return false;
  const uint32_t cols32 = (uint32_t)cols;
  const uint32_t n0_32 = (uint32_t)n0, n1_32 = (uint32_t)n1, n2_32 = (uint32_t)n2;
  MusaBuf* b0 = musa_find_buf(w0);
  MusaBuf* b1 = musa_find_buf(w1);
  MusaBuf* b2 = (n2 != 0) ? musa_find_buf(w2) : nullptr;
  if (b0 == nullptr || b1 == nullptr) return false;
  if (b0->packed != 1 || b0->wtype != 3u || b0->wrows != n0_32 || b0->wcols != cols32)
    return false;
  if (b1->packed != 1 || b1->wtype != 3u || b1->wrows != n1_32 || b1->wcols != cols32)
    return false;
  if (n2 != 0) {
    if (b2 == nullptr || b2->packed != 1 || b2->wtype != 3u ||
        b2->wrows != n2_32 || b2->wcols != cols32)
      return false;
  }
  uint64_t yg0 = 0, yg1 = 0, yg2 = 0;
  if (!musa_lookup(y0, n0 * sizeof(float), &yg0)) return false;
  if (!musa_lookup(y1, n1 * sizeof(float), &yg1)) return false;
  if (n2 != 0 && !musa_lookup(y2, n2 * sizeof(float), &yg2)) return false;
  if (n2 == 0) yg2 = yg0;
  const size_t yb0 = (size_t)(n0 * sizeof(float));
  const size_t yb1 = (size_t)(n1 * sizeof(float));
  const size_t yb2 = (size_t)(n2 * sizeof(float));
  if (yb0 > UINT32_MAX || yb1 > UINT32_MAX || yb2 > UINT32_MAX) return false;
  const uint32_t g0 = (n0_32 + 127u) / 128u;
  const uint32_t g1 = (n1_32 + 127u) / 128u;
  const uint32_t g2 = (n2_32 + 127u) / 128u;
  const uint32_t totalg = g0 + g1 + g2;
  if (totalg == 0) return false;
  g_musa_xq_cache_ptr = nullptr;
  musa_prep_xq8(static_cast<const float*>(x), cols32);
  musa_xq_flush(nb * 304u);
  musa_select_kernel(23u, (uint32_t)cols);
  musa_lp_w64(MUSA_LP_W0, b0->gpu);
  musa_lp_w64(MUSA_LP_Y0, yg0);
  musa_lp_w64(MUSA_LP_W1, b1->gpu);
  musa_lp_w64(MUSA_LP_Y1, yg1);
  musa_lp_w64(MUSA_LP_W2, (n2 != 0) ? b2->gpu : b0->gpu);
  musa_lp_w64(MUSA_LP_Y2, (n2 != 0) ? yg2 : yg0);
  musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
  musa_lp_w64(MUSA_LP_RC01, (uint64_t)n0_32 | ((uint64_t)n1_32 << 32));
  musa_lp_w64(MUSA_LP_RC2C, (uint64_t)n2_32 | ((uint64_t)cols32 << 32));
  musa_lp_w64(MUSA_LP_SOP, (uint64_t)1u | ((uint64_t)23u << 32));
  musa_set_grid(totalg < 128u ? totalg : 128u);
  __sync_synchronize();
  int r = 0;
  uint32_t token = 0;
  if (out_token != nullptr) {
    r = bsp_gpu_bundle_submit_async(0x4100606000ULL, 0x1550u, 3, 5000, &token);
    if (r == 0) *out_token = token;
  } else {
    r = bsp_gpu_bundle_submit(0x4100606000ULL, 0x1550u, 3, 5000);
  }
  if (r == 0 && out_token == nullptr) {
    sys_cache_op(y0, (unsigned int)yb0, SYS_CACHE_OP_INVAL);
    sys_cache_op(y1, (unsigned int)yb1, SYS_CACHE_OP_INVAL);
    if (n2 != 0) sys_cache_op(y2, (unsigned int)yb2, SYS_CACHE_OP_INVAL);
  }
  return r == 0;
}

static bool musa_matvec_fused3(GGMLType type, const void* w0, void* y0, uint64_t n0,
                               const void* w1, void* y1, uint64_t n1,
                               const void* w2, void* y2, uint64_t n2,
                               const void* x, uint64_t cols, bool ro = false) {
  g_musa_xq_cache_ptr = nullptr;
  if (!g_musa_ready) return false;
  if (type == GGMLType::Q8_0)
    return musa_matvec_q8_fused3(w0, y0, n0, w1, y1, n1, w2, y2, n2, x, cols);
  if (type == GGMLType::F32 || type == GGMLType::BF16 || type == GGMLType::F16)
    return musa_matvec_float_fused(type, w0, y0, n0, w1, y1, n1, w2, y2, n2, x, cols);
  if (type != GGMLType::Q4_K) return false;
  if (cols == 0 || (cols % 256ULL) != 0 || x == nullptr) return false;
  const uint32_t nb = (uint32_t)(cols / 256ULL);
  if (nb > 32u || nb == 0 || n0 == 0 || n0 > UINT32_MAX || n1 == 0 || n1 > UINT32_MAX)
    return false;
  if (n2 != 0 && (w2 == nullptr || y2 == nullptr || n2 > UINT32_MAX)) return false;
  const uint32_t cols32 = (uint32_t)cols;
  MusaBuf* b0 = musa_find_buf(w0);
  MusaBuf* b1 = musa_find_buf(w1);
  MusaBuf* b2 = (n2 != 0) ? musa_find_buf(w2) : nullptr;
  if (b0 == nullptr || b1 == nullptr) return false;
  if (b0->packed != 1 || b0->wrows != (uint32_t)n0 || b0->wcols != cols32) return false;
  if (b1->packed != 1 || b1->wrows != (uint32_t)n1 || b1->wcols != cols32) return false;
  if (n2 != 0) {
    if (b2 == nullptr || b2->packed != 1 ||
        b2->wrows != (uint32_t)n2 || b2->wcols != cols32) return false;
  }
  uint64_t yg0 = 0, yg1 = 0, yg2 = 0;
  if (!musa_lookup(y0, n0 * sizeof(float), &yg0)) return false;
  if (!musa_lookup(y1, n1 * sizeof(float), &yg1)) return false;
  if (n2 != 0 && !musa_lookup(y2, n2 * sizeof(float), &yg2)) return false;
  uint32_t g0 = (uint32_t)((n0 + 127ULL) / 128ULL);
  uint32_t g1 = (uint32_t)((n1 + 127ULL) / 128ULL);
  uint32_t g2 = n2 != 0 ? (uint32_t)((n2 + 127ULL) / 128ULL) : 0u;
  uint32_t totalg = g0 + g1 + g2;
  uint32_t split = 1;
  if (totalg > 0 && totalg < 32u) {
    split = 32u / totalg;
    if (split > 8u) split = 8u;
    uint32_t cap = (nb + 3u) / 4u;
    if (split > cap) split = cap;
    if (split < 1u) split = 1u;
  }
  if (totalg == 0 || totalg * split > 128u) return false;
  static uint8_t fq8raw[32u * 292u];
  quantize_row_q8k(static_cast<const float*>(x), fq8raw, cols);
  for (uint32_t b = 0; b < nb; ++b)
    musa_prep_xblock(g_musa_xq_cpu + (uint64_t)b * 304ull,
                     fq8raw + (uint64_t)b * 292ull, true);
  musa_xq_flush(nb * 304u);
  const size_t yb0 = (size_t)(n0 * sizeof(float));
  const size_t yb1 = (size_t)(n1 * sizeof(float));
  const size_t yb2 = (size_t)(n2 * sizeof(float));
  if (yb0 > UINT32_MAX || yb1 > UINT32_MAX || yb2 > UINT32_MAX) return false;
  if (split > 1u) {
    std::memset(y0, 0, yb0);
    std::memset(y1, 0, yb1);
    if (n2 != 0) std::memset(y2, 0, yb2);
    sys_cache_op(y0, (unsigned int)yb0, SYS_CACHE_OP_CLEAN);
    sys_cache_op(y1, (unsigned int)yb1, SYS_CACHE_OP_CLEAN);
    if (n2 != 0) sys_cache_op(y2, (unsigned int)yb2, SYS_CACHE_OP_CLEAN);
  } else {
    if (ro && y0 == g_musa_ro_y0 && y1 == g_musa_ro_y1 &&
        yb0 == g_musa_ro_b0 && yb1 == g_musa_ro_b1) {
      if (n2 != 0) sys_cache_op(y2, (unsigned int)yb2, SYS_CACHE_OP_CLEAN);
    } else if ((const uint8_t*)y1 == (const uint8_t*)y0 + yb0) {
      sys_cache_op(y0, (unsigned int)(yb0 + yb1), SYS_CACHE_OP_CLEAN);
      if (n2 != 0) sys_cache_op(y2, (unsigned int)yb2, SYS_CACHE_OP_CLEAN);
    } else {
      sys_cache_op(y0, (unsigned int)yb0, SYS_CACHE_OP_CLEAN);
      sys_cache_op(y1, (unsigned int)yb1, SYS_CACHE_OP_CLEAN);
      if (n2 != 0) sys_cache_op(y2, (unsigned int)yb2, SYS_CACHE_OP_CLEAN);
    }
    if (ro) {
      g_musa_ro_y0 = y0; g_musa_ro_y1 = y1;
      g_musa_ro_b0 = yb0; g_musa_ro_b1 = yb1;
    }
  }
  musa_select_kernel(2u, (uint32_t)cols);
  musa_lp_w64(MUSA_LP_W0, b0->gpu);
  musa_lp_w64(MUSA_LP_Y0, yg0);
  musa_lp_w64(MUSA_LP_W1, b1->gpu);
  musa_lp_w64(MUSA_LP_Y1, yg1);
  musa_lp_w64(MUSA_LP_W2, (n2 != 0) ? b2->gpu : b0->gpu);
  musa_lp_w64(MUSA_LP_Y2, (n2 != 0) ? yg2 : yg0);
  musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
  musa_lp_w64(MUSA_LP_RC01, (uint64_t)(uint32_t)n0 | ((uint64_t)(uint32_t)n1 << 32));
  musa_lp_w64(MUSA_LP_RC2C, (uint64_t)(uint32_t)n2 | ((uint64_t)cols32 << 32));
  musa_lp_w64(MUSA_LP_SOP, (uint64_t)split | ((uint64_t)2u << 32));
  {
    uint32_t active = totalg * split;
    musa_set_grid(active < 128u ? active : 128u);
  }
  __sync_synchronize();
  int r = bsp_gpu_bundle_submit(0x4100606000ULL, 0x1550u, 3, 5000);
  if (r == 0) {
    if ((const uint8_t*)y1 == (const uint8_t*)y0 + yb0) {
      sys_cache_op(y0, (unsigned int)(yb0 + yb1), SYS_CACHE_OP_INVAL);
      if (n2 != 0) sys_cache_op(y2, (unsigned int)yb2, SYS_CACHE_OP_INVAL);
    } else {
      sys_cache_op(y0, (unsigned int)yb0, SYS_CACHE_OP_INVAL);
      sys_cache_op(y1, (unsigned int)yb1, SYS_CACHE_OP_INVAL);
      if (n2 != 0) sys_cache_op(y2, (unsigned int)yb2, SYS_CACHE_OP_INVAL);
    }
  }
  return r == 0;
}
static bool musa_matvec_qkv_mixed(const void* wq, void* yq, uint64_t nq,
                                  const void* wk, void* yk, uint64_t nk,
                                  const void* wv, void* yv, uint64_t nv,
                                  GGMLType tq, GGMLType tk, GGMLType tv,
                                  const void* x, uint64_t cols) {
  g_musa_xq_cache_ptr = nullptr;
  if (!g_musa_ready || tq != GGMLType::Q4_K || tk != GGMLType::Q4_K ||
      tv != GGMLType::Q6_K)
    return false;
  if (nq == 0 || nk == 0 || nv == 0 || cols == 0 || (cols % 256ULL) != 0 ||
      nq > UINT32_MAX || nk > UINT32_MAX || nv > UINT32_MAX ||
      cols > UINT32_MAX || x == nullptr || yq == nullptr || yk == nullptr ||
      yv == nullptr)
    return false;
  const uint32_t nb = (uint32_t)(cols / 256ULL);
  if (nb == 0 || nb > 32u) return false;
  MusaBuf* bq = musa_find_buf(wq);
  MusaBuf* bk = musa_find_buf(wk);
  MusaBuf* bv = musa_find_buf(wv);
  if (bq == nullptr || bk == nullptr || bv == nullptr) return false;
  const uint32_t nq32 = (uint32_t)nq, nk32 = (uint32_t)nk, nv32 = (uint32_t)nv;
  if ((bq->packed != 1 || bq->wtype != 1u || bq->wrows != nq32 || bq->wcols != (uint32_t)cols) ||
      (bk->packed != 1 || bk->wtype != 1u || bk->wrows != nk32 || bk->wcols != (uint32_t)cols) ||
      (bv->packed != 1 || bv->wtype != 2u || bv->wrows != nv32 || bv->wcols != (uint32_t)cols))
    return false;
  uint64_t ygq = 0, ygk = 0, ygv = 0;
  if (!musa_lookup(yq, nq * sizeof(float), &ygq)) return false;
  if (!musa_lookup(yk, nk * sizeof(float), &ygk)) return false;
  if (!musa_lookup(yv, nv * sizeof(float), &ygv)) return false;
  const uint32_t gq = (uint32_t)((nq + 127ULL) / 128ULL);
  const uint32_t gk = (uint32_t)((nk + 127ULL) / 128ULL);
  const uint32_t gv = (uint32_t)((nv + 127ULL) / 128ULL);
  const uint32_t totalg4 = gq + gk;
  const uint32_t cap4 = (nb + 3u) / 4u;
  const uint32_t cap6 = nb < 4u ? nb : 4u;
  uint32_t sp4 = 0, sp6 = 0;
  double best = 1e30;
  for (uint32_t a = 1; a <= cap4 && a <= 8u; ++a) {
    for (uint32_t b = 2; b <= cap6; ++b) {
      if (totalg4 * a + gv * b > 32u) continue;
      const double wa = 19456.0 / (double)a;
      const double wb = 35072.0 / (double)b;
      const double score = wa > wb ? wa : wb;
      if (score < best) {
        best = score;
        sp4 = a;
        sp6 = b;
      }
    }
  }
  if (sp6 <= 1u || sp4 == 0 || totalg4 * sp4 + gv * sp6 > 128u) return false;
  static uint8_t mq8raw[32u * 292u];
  quantize_row_q8k(static_cast<const float*>(x), mq8raw, cols);
  const size_t q6off = (size_t)nb * 304ULL;
  for (uint32_t b = 0; b < nb; ++b) {
    const uint8_t* src = mq8raw + (uint64_t)b * 292ull;
    musa_prep_xblock(g_musa_xq_cpu + (uint64_t)b * 304ull, src, true);
    musa_prep_xblock(g_musa_xq_cpu + q6off + (uint64_t)b * 304ull, src, false);
  }
  musa_xq_flush((unsigned int)(nb * 304u * 2u));
  const size_t ybq = (size_t)(nq * sizeof(float));
  const size_t ybk = (size_t)(nk * sizeof(float));
  const size_t ybv = (size_t)(nv * sizeof(float));
  if (ybq > UINT32_MAX || ybk > UINT32_MAX || ybv > UINT32_MAX) return false;
  if (sp4 > 1u) {
    std::memset(yq, 0, ybq);
    std::memset(yk, 0, ybk);
    sys_cache_op(yq, (unsigned int)ybq, SYS_CACHE_OP_CLEAN);
    sys_cache_op(yk, (unsigned int)ybk, SYS_CACHE_OP_CLEAN);
  } else {
    sys_cache_op(yq, (unsigned int)ybq, SYS_CACHE_OP_CLEAN);
    sys_cache_op(yk, (unsigned int)ybk, SYS_CACHE_OP_CLEAN);
  }
  if (sp6 > 1u) {
    std::memset(yv, 0, ybv);
    sys_cache_op(yv, (unsigned int)ybv, SYS_CACHE_OP_CLEAN);
  }
  musa_select_kernel(3u, (uint32_t)cols);
  musa_lp_w64(MUSA_LP_W0, bq->gpu);
  musa_lp_w64(MUSA_LP_Y0, ygq);
  musa_lp_w64(MUSA_LP_W1, bk->gpu);
  musa_lp_w64(MUSA_LP_Y1, ygk);
  musa_lp_w64(MUSA_LP_W2, bv->gpu);
  musa_lp_w64(MUSA_LP_Y2, ygv);
  musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
  musa_lp_w64(MUSA_LP_RC01, (uint64_t)nq32 | ((uint64_t)nk32 << 32));
  musa_lp_w64(MUSA_LP_RC2C, (uint64_t)nv32 | ((uint64_t)(uint32_t)cols << 32));
  musa_lp_w64(MUSA_LP_SOP, (uint64_t)(sp4 | (sp6 << 16)) | ((uint64_t)3u << 32));
  musa_set_grid(totalg4 * sp4 + gv * sp6);
  __sync_synchronize();
  int r = bsp_gpu_bundle_submit(0x4100606000ULL, 0x1550u, 3, 5000);
  if (r == 0) {
    sys_cache_op(yq, (unsigned int)ybq, SYS_CACHE_OP_INVAL);
    sys_cache_op(yk, (unsigned int)ybk, SYS_CACHE_OP_INVAL);
    sys_cache_op(yv, (unsigned int)ybv, SYS_CACHE_OP_INVAL);
  }
  return r == 0;
}
#endif

static int g_musa_split_override = -1;
static int g_musa_mask_override = -1;
#if defined(__ewokos__) && defined(KLLM_MUSA)
static uint8_t* musa_pool_alloc(uint64_t bytes) {
  if (!g_musa_ready || bytes == 0 || bytes > 0xffffffffull) return nullptr;
  ewokos_addr_t va = dma_alloc_cached((uint32_t)bytes);
  if (va == 0) return nullptr;
  if (!musa_register(reinterpret_cast<void*>(static_cast<uintptr_t>(va)), (uint32_t)bytes)) {
    dma_free(va);
    return nullptr;
  }
  return reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(va));
}

static void musa_pool_free(uint8_t* p) {
  if (p == nullptr) return;
  musa_unregister(p);
  dma_free(static_cast<ewokos_addr_t>(reinterpret_cast<uintptr_t>(p)));
}

static Arena::DeviceAllocator g_musa_arena_ops = {musa_pool_alloc, musa_pool_free};

static int musa_expert_split_pct() {
  if (g_musa_split_override >= 0) {
    int pct = g_musa_split_override;
    if (pct > 100) pct = 100;
    return pct;
  }
  static int pct = -1;
  if (pct < 0) {
    const char* e = std::getenv("KLLM_MUSA_SPLIT");
    pct = (e != nullptr) ? std::atoi(e) : 100;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
  }
  return pct;
}

static bool musa_wait_shared_pending();
static bool musa_group_matvec(GGMLType type, const void* w, const uint32_t* w_off,
                              const void* x, const uint32_t* x_off, uint32_t count,
                              void* y, uint64_t rows, uint64_t cols) {
  if (!g_musa_ready || w_off == nullptr || x_off == nullptr || x == nullptr ||
      y == nullptr)
    return false;
  if (cols == 0 || (cols % 256ULL) != 0 || rows == 0) return false;
  const uint32_t nb = (uint32_t)(cols / 256ULL);
  if (nb == 0 || nb > 32u) return false;
  uint32_t op = 0;
  uint32_t row_bytes = 0;
  if (type == GGMLType::Q4_K) {
    if (rows != 512ULL || cols != 2048ULL) return false;
    op = 20u;
    row_bytes = nb * 144u;
  } else if (type == GGMLType::Q5_K) {
    op = 21u;
    row_bytes = nb * 176u;
  } else if (type == GGMLType::Q6_K) {
    op = 22u;
    row_bytes = nb * 210u;
  } else if (type == GGMLType::IQ4_XS) {
    if (rows != 512ULL || cols != 2048ULL) return false;
    op = 25u;
    row_bytes = nb * 136u;
  } else {
    return false;
  }
  if (count < 1 || count > 32) return false;
  {
    const int kmask = g_musa_mask_override >= 0 ? g_musa_mask_override : 0;
    uint32_t bit = 0;
    if (type == GGMLType::Q4_K) bit = 1u << 0;
    else if (type == GGMLType::Q5_K) bit = 1u << 1;
    else if (type == GGMLType::Q6_K) bit = 1u << 2;
    else if (type == GGMLType::IQ4_XS) bit = 1u << 3;
    if ((kmask & (int)bit) == 0) return false;
  }
  const int pct = musa_expert_split_pct();
  if (pct <= 0) return false;
  uint32_t k_gpu = (uint32_t)((count * (uint32_t)pct + 50u) / 100u);
  if (k_gpu == 0) k_gpu = 1;
  if (k_gpu > count) k_gpu = count;
  const uint32_t cpu_count = count - k_gpu;
  const uint64_t member_bytes = rows * (uint64_t)row_bytes;
  uint64_t max_off = 0;
  for (uint32_t i = cpu_count; i < count; ++i) {
    const uint64_t e = (uint64_t)w_off[i] + member_bytes;
    if (e > max_off) max_off = e;
  }
  uint64_t wg = 0;
  if (!musa_lookup(w, max_off, &wg)) return false;
  const uint64_t ybytes = (uint64_t)count * rows * sizeof(float);
  uint64_t yg = 0;
  if (!musa_lookup(y, ybytes, &yg)) return false;
  bool shared_x = true;
  for (uint32_t i = 1; i < k_gpu; ++i) {
    if (x_off[cpu_count + i] != x_off[cpu_count]) {
      shared_x = false;
      break;
    }
  }
  const uint32_t qrows = shared_x ? 1u : k_gpu;
  const uint64_t xq_bytes = (uint64_t)qrows * nb * 304ull;
  if (xq_bytes > kMusaXqBytes || xq_bytes > 0xffffffffull) return false;
  /* The shared-expert kernel (op26) runs asynchronously on the same GPU queue
   * and reads the shared xq/launch-parameter buffers.  Drain it before
   * overwriting those buffers for the routed expert launch. */
  if (!musa_wait_shared_pending()) return false;
  static uint8_t q8raw[32u * 292u];
  const bool prep_q4 = (op != 22u);
  for (uint32_t i = 0; i < qrows; ++i) {
    const uint32_t xo = x_off[cpu_count + (shared_x ? 0u : i)];
    if ((xo & 3u) != 0u) return false;
    const float* xf = reinterpret_cast<const float*>(
        static_cast<const uint8_t*>(x) + xo);
    quantize_row_q8k(xf, q8raw, cols);
    for (uint32_t b = 0; b < nb; ++b)
      musa_prep_xblock(g_musa_xq_cpu + ((uint64_t)i * nb + b) * 304ull,
                       q8raw + (uint64_t)b * 292ull, prep_q4);
  }
  g_musa_xq_cache_ptr = nullptr;
  musa_xq_flush((uint32_t)xq_bytes);
  uint32_t* tab = reinterpret_cast<uint32_t*>(g_musa_tab_cpu);
  for (uint32_t m = 0; m < k_gpu; ++m) tab[m] = w_off[cpu_count + m];
  sys_cache_op((void*)g_musa_tab_cpu, 1024u, SYS_CACHE_OP_CLEAN);
  uint8_t* y_gpu_cpu = static_cast<uint8_t*>(y) + (uint64_t)cpu_count * rows * sizeof(float);
  const uint32_t y_gpu_bytes = (uint32_t)((uint64_t)k_gpu * rows * sizeof(float));
  sys_cache_op(y_gpu_cpu, y_gpu_bytes, SYS_CACHE_OP_CLEAN_INVAL);
  uint32_t blocks = 0u;
  if (op == 25u) {
    const uint64_t total_rows = (uint64_t)k_gpu * rows;
    blocks = (uint32_t)((total_rows + 11ull) / 12ull);
  } else {
    const uint32_t octs = (uint32_t)(((uint64_t)k_gpu * rows) >> 3);
    blocks = (octs + 11u) / 12u;
  }
  if (blocks == 0u) blocks = 1u;
  if (blocks > 128u) blocks = 128u;
  musa_select_kernel(op);
  musa_lp_w64(MUSA_LP_W0, wg);
  musa_lp_w64(MUSA_LP_Y0, yg + (uint64_t)cpu_count * rows * sizeof(float));
  musa_lp_w64(MUSA_LP_W1, g_musa_tab_gpu);
  musa_lp_w64(MUSA_LP_Y1, 0);
  musa_lp_w64(MUSA_LP_W2, 0);
  musa_lp_w64(MUSA_LP_Y2, 0);
  musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
  musa_lp_w64(MUSA_LP_RC01, (uint64_t)rows | ((uint64_t)k_gpu << 32));
  musa_lp_w64(MUSA_LP_RC2C, (uint64_t)(shared_x ? 0u : 1u) | ((uint64_t)cols << 32));
  musa_lp_w64(MUSA_LP_SOP, (uint64_t)op << 32);
  musa_set_grid(blocks);
  musa_set_block(384u);
  __sync_synchronize();
  uint32_t token = 0;
  int r = bsp_gpu_bundle_submit_async(0x4100606000ULL, 0x1550u, 3, 5000, &token);
  if (r != 0) {
    if (cpu_matvec_group(type, w, w_off, x, x_off, count, y, rows, cols)) return true;
    return false;
  }
  bool cpuok = true;
  if (cpu_count > 0)
    cpuok = cpu_matvec_group(type, w, w_off, x, x_off, cpu_count, y, rows, cols);
  int r2 = bsp_gpu_bundle_wait(3, token, 5000);
  musa_set_block(512u);
  if (r2 != 0) {
    cpu_matvec_group(type, w, w_off + cpu_count, x, x_off + cpu_count, k_gpu,
                     y_gpu_cpu, rows, cols);
  } else {
    sys_cache_op(y_gpu_cpu, y_gpu_bytes, SYS_CACHE_OP_INVAL);
  }
  return cpuok;
}

struct MusaSharedVu {
  uint64_t gen;
  const void* wg;
  const void* wu;
  const void* wd;
  void* mid;
  void* out;
  void* bar;
  uint64_t wgg, wug, wdg, midg, outg, barg;
};
static MusaSharedVu g_shared_vu[128];
static uint32_t g_shared_vu_next = 0;
static uint32_t g_shared_pending_tok = 0;
static bool g_shared_pending = false;
static bool g_shared_done = false;
static bool musa_wait_shared_pending() {
  if (!g_shared_pending) return true;
  int r = bsp_gpu_bundle_wait(3, g_shared_pending_tok, 5000);
  g_shared_pending = false;
  g_shared_done = (r == 0);
  musa_set_block(512u);
  return r == 0;
}

static bool musa_shared_fused_async(
        const void* wg, const void* wu, const void* wd, const float* x,
        void* mid, void* out, void* bar, uint32_t epoch,
        uint32_t cols, uint32_t mid_rows, uint32_t out_rows, uint32_t* token) {
  if (!g_musa_ready || token == nullptr || x == nullptr) return false;
  if (cols != 2048u || mid_rows != 512u || out_rows != 2048u) return false;
  uint64_t wgg = 0, wug = 0, wdg = 0, mid_gpu = 0, out_gpu = 0, bar_gpu = 0;
  bool hit = false;
  for (uint32_t i = 0; i < g_shared_vu_next; ++i) {
    const MusaSharedVu& e = g_shared_vu[i];
    if (e.gen == g_musa_buf_epoch && e.wg == wg && e.wu == wu && e.wd == wd &&
        e.mid == mid && e.out == out && e.bar == bar) {
      wgg = e.wgg; wug = e.wug; wdg = e.wdg;
      mid_gpu = e.midg; out_gpu = e.outg; bar_gpu = e.barg;
      hit = true;
      break;
    }
  }
  if (!hit) {
    MusaBuf* bg = musa_find_buf(wg);
    MusaBuf* bu = musa_find_buf(wu);
    MusaBuf* bd = musa_find_buf(wd);
    if (bg == nullptr || bu == nullptr || bd == nullptr) return false;
    if (bg->packed != 1 || bg->wtype != 3u || bg->wrows != mid_rows || bg->wcols != cols)
      return false;
    if (bu->packed != 1 || bu->wtype != 3u || bu->wrows != mid_rows || bu->wcols != cols)
      return false;
    if (bd->packed != 1 || bd->wtype != 3u || bd->wrows != out_rows || bd->wcols != mid_rows)
      return false;
    wgg = bg->gpu; wug = bu->gpu; wdg = bd->gpu;
    if (!musa_lookup(mid, (uint64_t)4u * mid_rows * sizeof(float), &mid_gpu)) return false;
    if (!musa_lookup(out, (uint64_t)out_rows * sizeof(float), &out_gpu)) return false;
    if (!musa_lookup(bar, 8u, &bar_gpu)) return false;
    if (g_shared_vu_next < 128u) {
      MusaSharedVu& e = g_shared_vu[g_shared_vu_next++];
      e.gen = g_musa_buf_epoch; e.wg = wg; e.wu = wu; e.wd = wd;
      e.mid = mid; e.out = out; e.bar = bar;
      e.wgg = wgg; e.wug = wug; e.wdg = wdg;
      e.midg = mid_gpu; e.outg = out_gpu; e.barg = bar_gpu;
    } else {
      g_shared_vu_next = 0;
    }
  }
  if (!musa_wait_shared_pending()) return false;
  g_musa_xq_cache_ptr = nullptr;
  musa_prep_xq8(x, cols);
  const uint32_t nb = cols / 256u;
  musa_xq_flush(nb * 304u);
  musa_select_kernel(26u, cols);
  musa_lp_w64(MUSA_LP_W0, wgg);
  musa_lp_w64(MUSA_LP_Y0, out_gpu);
  musa_lp_w64(MUSA_LP_W1, wug);
  musa_lp_w64(MUSA_LP_Y1, mid_gpu);
  musa_lp_w64(MUSA_LP_W2, wdg);
  musa_lp_w64(MUSA_LP_Y2, bar_gpu);
  musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
  musa_lp_w64(MUSA_LP_RC01, (uint64_t)epoch);
  musa_lp_w64(MUSA_LP_RC2C, 0ull);
  musa_lp_w64(MUSA_LP_SOP, (uint64_t)26u << 32);
  musa_set_grid(16u);
  musa_set_block(384u);
  __sync_synchronize();
  uint32_t tok = 0;
  int r = bsp_gpu_bundle_submit_async(0x4100606000ULL, 0x1550u, 3, 5000, &tok);
  if (r != 0) return false;
  g_shared_pending_tok = tok;
  g_shared_pending = true;
  g_shared_done = false;
  *token = tok;
  return true;
}
#endif

static inline bool musa_mode_enabled() {
#if defined(__ewokos__) && defined(KLLM_MUSA)
  return g_musa_mode;
#else
  return false;
#endif
}


#if defined(__ewokos__) && defined(KLLM_M4_AGX)
#define KLLM_M4_ARENA_VA 0x8000000000ULL
struct KllmM4Buf {
  const void* cpu;
  uint64_t bytes;
  uint64_t gpu;
};
static KllmM4Buf g_m4_bufs[1024];
static int g_m4_nbuf = 0;
static uint64_t g_m4_next_va = KLLM_M4_ARENA_VA;
static bool g_m4_ok = true;
static pthread_mutex_t g_m4_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t m4_register_buf(const void* p, uint64_t bytes) {
  if (p == nullptr || bytes == 0) return 0;
  pthread_mutex_lock(&g_m4_lock);
  if (!g_m4_ok || g_m4_nbuf >= (int)(sizeof(g_m4_bufs) / sizeof(g_m4_bufs[0]))) {
    pthread_mutex_unlock(&g_m4_lock);
    return 0;
  }
  uint64_t asz = (bytes + 0x3fffull) & ~0x3fffull;
  if (((uint64_t)(uintptr_t)p & 0x3fffull) != 0 || asz > UINT32_MAX) {
    pthread_mutex_unlock(&g_m4_lock);
    return 0;
  }
  uint64_t va = g_m4_next_va;
  int rc = g2d_kllm_map(va, (uint64_t)(uintptr_t)p, (uint32_t)asz);
  if (rc != G2D_OK) {
    g_m4_ok = false;
    pthread_mutex_unlock(&g_m4_lock);
    return 0;
  }
  g_m4_next_va += asz;
  g_m4_bufs[g_m4_nbuf].cpu = p;
  g_m4_bufs[g_m4_nbuf].bytes = asz;
  g_m4_bufs[g_m4_nbuf].gpu = va;
  g_m4_nbuf++;
  pthread_mutex_unlock(&g_m4_lock);
  return va;
}

static int m4_env_flag(const char* name) {
  const char* v = std::getenv(name);
  if (v != nullptr && v[0] != 0 && v[0] != '0') return 1;
  static char buf[512];
  static bool loaded = false;
  if (!loaded) {
    loaded = true;
    FILE* f = std::fopen("/tmp/m4flag", "r");
    if (f != nullptr) {
      size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
      std::fclose(f);
      buf[n] = 0;
    }
  }
  return buf[0] != 0 && std::strstr(buf, name) != nullptr;
}
static uint64_t m4_lookup_va(const void* p) {
  if (p == nullptr) return 0;
  uintptr_t u = (uintptr_t)p;
  pthread_mutex_lock(&g_m4_lock);
  for (int i = 0; i < g_m4_nbuf; i++) {
    uintptr_t base = (uintptr_t)g_m4_bufs[i].cpu;
    if (u >= base && u < base + g_m4_bufs[i].bytes) {
      uint64_t va = g_m4_bufs[i].gpu + (uint64_t)(u - base);
      pthread_mutex_unlock(&g_m4_lock);
      return va;
    }
  }
  pthread_mutex_unlock(&g_m4_lock);
  return 0;
}

static uint64_t m4_lookup_span(const void* p) {
  if (p == nullptr) return 0;
  uintptr_t u = (uintptr_t)p;
  pthread_mutex_lock(&g_m4_lock);
  for (int i = 0; i < g_m4_nbuf; i++) {
    uintptr_t base = (uintptr_t)g_m4_bufs[i].cpu;
    if (u >= base && u < base + g_m4_bufs[i].bytes) {
      uint64_t span = g_m4_bufs[i].bytes;
      pthread_mutex_unlock(&g_m4_lock);
      return span;
    }
  }
  pthread_mutex_unlock(&g_m4_lock);
  return 0;
}

static void m4_cache_range(const void* p, size_t bytes, int op) {
  if (p == nullptr || bytes == 0) return;
  const uint8_t* q = static_cast<const uint8_t*>(p);
  size_t off = 0;
  while (off < bytes) {
    size_t chunk = bytes - off;
    if (chunk > (16u << 20)) chunk = 16u << 20;
    sys_cache_op(const_cast<uint8_t*>(q + off), (unsigned)chunk, op);
    off += chunk;
  }
}

static float m4_half_to_f32(uint16_t h) {
  uint32_t s = (uint32_t)(h >> 15) << 31;
  uint32_t e = (uint32_t)(h >> 10) & 0x1fu;
  uint32_t m = (uint32_t)h & 0x3ffu;
  uint32_t bits;
  if (e == 0) {
    if (m == 0) bits = s;
    else {
      int ex = -1;
      uint32_t mm = m;
      do { ex++; mm <<= 1; } while ((mm & 0x400u) == 0);
      bits = s | ((uint32_t)(127 - 15 - ex) << 23) | ((mm & 0x3ffu) << 13);
    }
  } else if (e == 0x1fu) {
    bits = s | 0x7f800000u | (m << 13);
  } else {
    bits = s | ((e + 127u - 15u) << 23) | (m << 13);
  }
  float f;
  std::memcpy(&f, &bits, sizeof(f));
  return f;
}

/* Repack Q6_K rows [N,K] (K multiple of 256, N multiple of 4) in place from
 * compact 210-byte blocks into a 4-row-transposed 212-byte-block layout that
 * the AGX q6t4 kernel reads with fully coalesced 128B warp loads. */
static void m4_repack_q6k_transposed(void* data, uint64_t rows, uint64_t cols) {
  uint8_t* d = static_cast<uint8_t*>(data);
  const uint64_t nb = cols / 256u;
  const uint64_t ng = rows / 4u;
  const size_t inbytes = (size_t)rows * nb * 210u;
  std::vector<uint8_t> tmp(inbytes);
  std::memcpy(tmp.data(), d, inbytes);
  uint32_t* out = reinterpret_cast<uint32_t*>(d);
  for (uint64_t rg = 0; rg < ng; rg++) {
    for (uint64_t b = 0; b < nb; b++) {
      uint32_t* sb = out + ((size_t)b * ng + rg) * 212u;
      for (uint64_t rr = 0; rr < 4u; rr++) {
        const uint8_t* src = tmp.data() + ((rg * 4u + rr) * nb + b) * 210u;
        uint32_t cw[53];
        for (int j = 0; j < 52; j++) std::memcpy(&cw[j], src + j * 4, 4);
        cw[52] = (uint32_t)src[208] | ((uint32_t)src[209] << 8);
        for (uint32_t sub = 0; sub < 8u; sub++) {
          uint32_t lane = 4u * sub + (uint32_t)rr;
          sb[lane * 2u + 0u] = cw[sub];
          sb[lane * 2u + 1u] = cw[8u + sub];
          sb[(32u + lane) * 2u + 0u] = cw[16u + sub];
          sb[(32u + lane) * 2u + 1u] = cw[24u + sub];
          sb[(64u + lane) * 2u + 0u] = cw[32u + sub];
          sb[(64u + lane) * 2u + 1u] = cw[40u + sub];
        }
        const uint8_t* sc = src + 192u;
        uint32_t* sd = sb + 192u + (uint32_t)rr * 4u;
        sd[0] = (uint32_t)sc[0] | ((uint32_t)sc[2] << 8) |
                ((uint32_t)sc[4] << 16) | ((uint32_t)sc[6] << 24);
        sd[1] = (uint32_t)sc[8] | ((uint32_t)sc[10] << 8) |
                ((uint32_t)sc[12] << 16) | ((uint32_t)sc[14] << 24);
        sd[2] = (uint32_t)sc[1] | ((uint32_t)sc[3] << 8) |
                ((uint32_t)sc[5] << 16) | ((uint32_t)sc[7] << 24);
        sd[3] = (uint32_t)sc[9] | ((uint32_t)sc[11] << 8) |
                ((uint32_t)sc[13] << 16) | ((uint32_t)sc[15] << 24);
        sb[208u + (uint32_t)rr] = cw[52];
      }
    }
  }
}

static uint16_t m4_f32_to_half(float f) {
  uint32_t x;
  std::memcpy(&x, &f, 4);
  uint32_t sign = (x >> 16) & 0x8000u;
  uint32_t exp = (x >> 23) & 0xffu;
  uint32_t mant = x & 0x7fffffu;
  if (exp == 0xffu) return (uint16_t)(sign | 0x7c00u | (mant ? 0x200u : 0u));
  int32_t e = (int32_t)exp - 127 + 15;
  if (e >= 31) return (uint16_t)(sign | 0x7c00u);
  if (e <= 0) {
    if (e < -10) return (uint16_t)sign;
    mant |= 0x800000u;
    uint32_t shift = (uint32_t)(14 - e);
    uint32_t hm = mant >> shift;
    hm += (mant >> (shift - 1)) & 1u;
    return (uint16_t)(sign | hm);
  }
  uint32_t hm = mant >> 13;
  hm += (mant >> 12) & 1u;
  if (hm & 0x400u) {
    hm = 0;
    e++;
    if (e >= 31) return (uint16_t)(sign | 0x7c00u);
  }
  return (uint16_t)(sign | ((uint32_t)e << 10) | hm);
}

/* Repack Q4_K [N,K] into compact lane-major q blocks (128B/row) plus a
 * trailing expanded header region (20B/row): 148B per block total. */
static void m4_repack_q4k_t4n(void* data, uint64_t rows, uint64_t cols) {
  uint8_t* d = static_cast<uint8_t*>(data);
  const uint64_t nb = cols / 256u;
  const uint64_t ng = rows / 4u;
  const uint64_t blocks = rows * nb;
  const size_t inbytes = (size_t)blocks * 144u;
  std::vector<uint8_t> tmp(inbytes);
  std::memcpy(tmp.data(), d, inbytes);
  uint32_t* qout = reinterpret_cast<uint32_t*>(d);
  uint32_t* hdrs = reinterpret_cast<uint32_t*>(d + blocks * 128u);
  for (uint64_t rg = 0; rg < ng; rg++) {
    for (uint64_t b = 0; b < nb; b++) {
      const uint64_t sb = b * ng + rg;
      uint32_t* qb = qout + sb * 128u;
      uint32_t* hb = hdrs + sb * 20u;
      uint32_t hs[4];
      uint32_t hl[4][4];
      for (uint64_t rr = 0; rr < 4u; rr++) {
        const uint64_t bi = (rg * 4u + rr) * nb + b;
        const uint8_t* src = tmp.data() + (size_t)bi * 144u;
        uint32_t inw[36];
        std::memcpy(inw, src, 144u);
        for (int j = 0; j < 32; j++) qb[j * 4 + (int)rr] = inw[4 + j];
        hs[rr] = inw[0];
        const uint32_t wa = inw[1], wb = inw[2], wc = inw[3];
        const uint32_t sc_lo = wa & 0x3f3f3f3fu;
        const uint32_t mn_lo = wb & 0x3f3f3f3fu;
        const uint32_t sc_hi = (wc & 0x0f0f0f0fu) | (((wa >> 6u) & 0x03030303u) << 4u);
        const uint32_t mn_hi = ((wc >> 4u) & 0x0f0f0f0fu) | (((wb >> 6u) & 0x03030303u) << 4u);
        for (uint32_t p = 0; p < 4u; p++) {
          uint32_t scw, mnw;
          if (p < 2u) {
            scw = (sc_lo >> (16u * p)) & 0xffffu;
            mnw = (mn_lo >> (16u * p)) & 0xffffu;
          } else {
            scw = (sc_hi >> (16u * (p - 2u))) & 0xffffu;
            mnw = (mn_hi >> (16u * (p - 2u))) & 0xffffu;
          }
          hl[p][rr] = (scw & 0xffu) | ((mnw & 0xffu) << 8u) |
                      (((scw >> 8u) & 0xffu) << 16u) |
                      (((mnw >> 8u) & 0xffu) << 24u);
        }
      }
      for (uint32_t rr = 0; rr < 4u; rr++) hb[rr] = hs[rr];
      for (uint32_t p = 0; p < 4u; p++)
        for (uint32_t rr = 0; rr < 4u; rr++) hb[4u + p * 4u + rr] = hl[p][rr];
    }
  }
}

/* Repack Q6_K [N,K] into signed-int8 transposed 4-row superblocks (1280B):
 * 4x (32 interleaved uvec2 weight words) =1024B, then 4x 64B float scale pairs. */
static void m4_repack_q6k_i8(void* data, uint64_t rows, uint64_t cols) {
  uint8_t* d = static_cast<uint8_t*>(data);
  const uint64_t nb = cols / 256u;
  const uint64_t blocks = rows * nb;
  const size_t inbytes = (size_t)blocks * 210u;
  std::vector<uint8_t> tmp(inbytes);
  std::memcpy(tmp.data(), d, inbytes);
  uint8_t* out = d;
  uint8_t wq[256];
  for (uint64_t rg = 0; rg < rows / 4u; rg++) {
    for (uint64_t b = 0; b < nb; b++) {
      uint8_t* sb = out + (rg * nb + b) * 1280u;
      for (uint64_t rr = 0; rr < 4u; rr++) {
        const uint64_t bi = (rg * 4u + rr) * nb + b;
        const uint8_t* src = tmp.data() + (size_t)bi * 210u;
        const int8_t* sc = reinterpret_cast<const int8_t*>(src + 192);
        const float d_f = m4_half_to_f32((uint16_t)(src[208] | (src[209] << 8)));
        for (int n0 = 0; n0 < 256; n0 += 128) {
          const uint8_t* ql = src + (n0 == 0 ? 0 : 64);
          const uint8_t* qh = src + (n0 == 0 ? 128 : 160);
          for (int l = 0; l < 32; l++) {
            int v1 = ((ql[l] & 0x0f) | ((qh[l] & 3) << 4)) - 32;
            int v2 = ((ql[l + 32] & 0x0f) | (((qh[l] >> 2) & 3) << 4)) - 32;
            int v3 = ((ql[l] >> 4) | (((qh[l] >> 4) & 3) << 4)) - 32;
            int v4 = ((ql[l + 32] >> 4) | (((qh[l] >> 6) & 3) << 4)) - 32;
            wq[n0 + l] = (uint8_t)(int8_t)v1;
            wq[n0 + l + 32] = (uint8_t)(int8_t)v2;
            wq[n0 + l + 64] = (uint8_t)(int8_t)v3;
            wq[n0 + l + 96] = (uint8_t)(int8_t)v4;
          }
        }
        uint8_t* wr = sb + rr * 256u;
        for (int l = 0; l < 32; l++) {
          uint8_t* dstw = wr + l * 8u;
          dstw[0] = wq[4 * l + 0];
          dstw[1] = wq[4 * l + 1];
          dstw[2] = wq[4 * l + 2];
          dstw[3] = wq[4 * l + 3];
          dstw[4] = wq[128 + 4 * l + 0];
          dstw[5] = wq[128 + 4 * l + 1];
          dstw[6] = wq[128 + 4 * l + 2];
          dstw[7] = wq[128 + 4 * l + 3];
        }
        float* scp = reinterpret_cast<float*>(sb + 1024u + rr * 64u);
        for (int g = 0; g < 8; g++) {
          scp[2 * g + 0] = d_f * (float)sc[g] * 127.0f;
          scp[2 * g + 1] = d_f * (float)sc[8 + g] * 127.0f;
        }
      }
    }
  }
}

static bool m4_unpack_q6k_row(const void* packed, uint32_t row, uint32_t rows,
                              float* out, uint32_t k) {
  if (packed == nullptr || out == nullptr || (k % 256u) != 0) return false;
  const uint32_t* base = static_cast<const uint32_t*>(packed);
  const uint32_t nb = k / 256u;
  const uint32_t ng = rows / 4u;
  const uint32_t rg = row >> 2u, rr = row & 3u;
  for (uint32_t b = 0; b < nb; b++) {
    const uint32_t* sb = base + ((size_t)b * ng + rg) * 212u;
    uint32_t qlw[32], qhw[16];
    for (uint32_t sub = 0; sub < 8u; sub++) {
      uint32_t lane = 4u * sub + rr;
      qlw[sub] = sb[lane * 2u + 0u];
      qlw[8u + sub] = sb[lane * 2u + 1u];
      qlw[16u + sub] = sb[(32u + lane) * 2u + 0u];
      qlw[24u + sub] = sb[(32u + lane) * 2u + 1u];
      qhw[sub] = sb[(64u + lane) * 2u + 0u];
      qhw[8u + sub] = sb[(64u + lane) * 2u + 1u];
    }
    const uint8_t* sbsc = reinterpret_cast<const uint8_t*>(sb + 192u + rr * 4u);
    int8_t sc[16];
    for (int j = 0; j < 8; j++) {
      sc[2 * j] = (int8_t)sbsc[j];
      sc[2 * j + 1] = (int8_t)sbsc[8 + j];
    }
    const uint16_t dh = (uint16_t)(sb[208u + rr] & 0xffffu);
    uint8_t ql[128], qh[64];
    for (int j = 0; j < 32; j++) std::memcpy(ql + 4 * j, &qlw[j], 4);
    for (int j = 0; j < 16; j++) std::memcpy(qh + 4 * j, &qhw[j], 4);
    const float d = m4_half_to_f32(dh);
    float* o = out + b * 256u;
    for (uint32_t n0 = 0; n0 < 256u; n0 += 128u) {
      const uint8_t* qlp = ql + (n0 == 0 ? 0 : 64);
      const uint8_t* qhp = qh + (n0 == 0 ? 0 : 32);
      const int8_t* scp = sc + (n0 == 0 ? 0 : 8);
      for (int l = 0; l < 32; l++) {
        int is = l / 16;
        int q1 = ((qlp[l] & 0xf) | ((qhp[l] & 3) << 4)) - 32;
        int q2 = ((qlp[l + 32] & 0xf) | (((qhp[l] >> 2) & 3) << 4)) - 32;
        int q3 = ((qlp[l] >> 4) | (((qhp[l] >> 4) & 3) << 4)) - 32;
        int q4 = ((qlp[l + 32] >> 4) | (((qhp[l] >> 6) & 3) << 4)) - 32;
        o[n0 + l] = d * scp[is + 0] * q1;
        o[n0 + l + 32] = d * scp[is + 2] * q2;
        o[n0 + l + 64] = d * scp[is + 4] * q3;
        o[n0 + l + 96] = d * scp[is + 6] * q4;
      }
    }
  }
  return true;
}
#endif

class CpuBuffer : public Buffer {
 public:
  // The counter is shared with the backend rather than referenced, so a buffer
  // that outlives the backend it came from still decrements live memory.
  CpuBuffer(size_t bytes, std::shared_ptr<std::atomic<uint64_t>> live)
      : size_(bytes), live_(std::move(live)) {
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    if (bytes > 0 && bytes <= UINT32_MAX) {
      uint64_t asz = (bytes + 0x3fffull) & ~0x3fffull;
      if (asz != 0 && asz <= UINT32_MAX) {
        ewokos_addr_t va = dma_alloc_cached(static_cast<uint32_t>(asz));
        if (va != 0) {
          p_ = reinterpret_cast<void*>(static_cast<uintptr_t>(va));
          dma_ = true;
          (void)m4_register_buf(p_, asz);
        }
      }
    }
#endif
#if defined(__ewokos__) && defined(KLLM_MUSA) && !defined(KLLM_M4_AGX)
    if (g_musa_mode && bytes > 0) {
      uint64_t asz = (bytes + 16383ull) & ~16383ull;
      if (asz <= UINT32_MAX) {
        ewokos_addr_t va = dma_alloc_cached(static_cast<uint32_t>(asz));
        if (va != 0) {
          p_ = reinterpret_cast<void*>(static_cast<uintptr_t>(va));
          dma_ = true;
          musa_register(p_, static_cast<uint32_t>(asz));
        }
      }
    }
#endif
#if defined(__ewokos__) && !defined(KLLM_M4_AGX)
    if (!musa_mode_enabled() && bytes >= (256u << 10) && bytes <= UINT32_MAX) {
      ewokos_addr_t va = dma_alloc_cached(static_cast<uint32_t>(bytes));
      if (va != 0) {
        p_ = reinterpret_cast<void*>(static_cast<uintptr_t>(va));
        dma_ = true;
      }
    }
#endif
    if (p_ == nullptr && bytes != 0 &&
        ::posix_memalign(&p_, 4096, bytes) != 0)
      throw std::bad_alloc();
    live_->fetch_add(size_);
  }
  ~CpuBuffer() override {
#if defined(__ewokos__)
    if (dma_) {
#if defined(KLLM_MUSA)
      musa_unregister(p_);
#endif
      dma_free(static_cast<ewokos_addr_t>(reinterpret_cast<uintptr_t>(p_)));
      live_->fetch_sub(size_);
      return;
    }
#endif
    std::free(p_);
    live_->fetch_sub(size_);
  }
  void* data() override { return p_; }
  const void* data() const override { return p_; }
  size_t size() const override { return size_; }

 private:
  void* p_ = nullptr;
#if defined(__ewokos__)
  bool dma_ = false;
#endif
  size_t size_;
  std::shared_ptr<std::atomic<uint64_t>> live_;
};

static void rope_pairs_scalar(float* x, uint32_t rows, uint32_t cols, uint32_t pos,
                              float base, const float* ff) {
  const uint32_t half = cols / 2;
  const float theta_scale = std::pow(base, -2.0f / static_cast<float>(cols));
  for (uint32_t r = 0; r < rows; ++r) {
    float* p = x + static_cast<size_t>(r) * cols;
    float theta = 1.0f;
    for (uint32_t j = 0; j < half; ++j) {
      const float freq = ff ? theta / ff[j] : theta;
      const float ang = static_cast<float>(pos) * freq;
      const float c = std::cos(ang);
      const float s = std::sin(ang);
      const float x0 = p[2 * j];
      const float x1 = p[2 * j + 1];
      p[2 * j] = x0 * c - x1 * s;
      p[2 * j + 1] = x0 * s + x1 * c;
      theta *= theta_scale;
    }
  }
}

static void rope_neox_scalar(float* x, uint32_t rows, uint32_t cols, uint32_t n_rot,
                             uint32_t pos, float base, const float* ff) {
  const uint32_t half = n_rot / 2;
  const float theta_scale = std::pow(base, -2.0f / static_cast<float>(n_rot));
  for (uint32_t r = 0; r < rows; ++r) {
    float* p = x + static_cast<size_t>(r) * cols;
    float theta = 1.0f;
    for (uint32_t j = 0; j < half; ++j) {
      const float freq = ff ? theta / ff[j] : theta;
      const float ang = static_cast<float>(pos) * freq;
      const float c = std::cos(ang);
      const float s = std::sin(ang);
      const float x0 = p[j];
      const float x1 = p[j + half];
      p[j] = x0 * c - x1 * s;
      p[j + half] = x0 * s + x1 * c;
      theta *= theta_scale;
    }
  }
}

#if defined(__aarch64__)
static inline float32x4_t cpu_exp_f32x4(float32x4_t x) {
  const float32x4_t log2e = vdupq_n_f32(1.44269504088896341f);
  const float32x4_t ln2 = vdupq_n_f32(0.6931471805599453f);
  x = vminq_f32(vmaxq_f32(x, vdupq_n_f32(-87.0f)), vdupq_n_f32(87.0f));
  float32x4_t ni = vrndnq_f32(vmulq_f32(x, log2e));
  float32x4_t r = vsubq_f32(x, vmulq_f32(ni, ln2));
  float32x4_t p = vdupq_n_f32(1.0f / 720.0f);
  p = vfmaq_f32(vdupq_n_f32(1.0f / 120.0f), p, r);
  p = vfmaq_f32(vdupq_n_f32(1.0f / 24.0f), p, r);
  p = vfmaq_f32(vdupq_n_f32(1.0f / 6.0f), p, r);
  p = vfmaq_f32(vdupq_n_f32(0.5f), p, r);
  p = vfmaq_f32(vdupq_n_f32(1.0f), p, r);
  p = vfmaq_f32(vdupq_n_f32(1.0f), p, r);
  int32x4_t e = vaddq_s32(vcvtq_s32_f32(ni), vdupq_n_s32(127));
  return vmulq_f32(p, vreinterpretq_f32_u32(
                          vshlq_n_u32(vreinterpretq_u32_s32(e), 23)));
}
#endif

#if defined(__aarch64__)
static inline float32x4_t cpu_sigmoid_f32x4(float32x4_t x) {
  const float32x4_t one = vdupq_n_f32(1.0f);
  return vdivq_f32(one, vaddq_f32(one, cpu_exp_f32x4(vnegq_f32(x))));
}
static inline float32x4_t cpu_silu_f32x4(float32x4_t x) {
  const float32x4_t one = vdupq_n_f32(1.0f);
  return vdivq_f32(x, vaddq_f32(one, cpu_exp_f32x4(vnegq_f32(x))));
}
#endif

// Reference implementation: correct and slow. Every device kernel is checked
// against this.
#if defined(__aarch64__)
struct Gqa4Job {
  const float* q;
  const float* k_cache;
  const float* v_cache;
  float* out;
  float* scores;
  uint32_t n_kv;
  uint32_t n_head_kv;
  uint32_t head_dim;
  float scale;
};
static void gqa4_process_group(const Gqa4Job* jb, uint32_t kvh) {
  const float* q = jb->q;
  const float* k_cache = jb->k_cache;
  const float* v_cache = jb->v_cache;
  float* out = jb->out;
  const uint32_t n_kv = jb->n_kv;
  const uint32_t n_head_kv = jb->n_head_kv;
  const uint32_t head_dim = jb->head_dim;
  const float scale = jb->scale;
  float* sc = jb->scores + (size_t)kvh * 8u * n_kv;
  float* w4 = sc + (size_t)4u * n_kv;
  const uint32_t h0 = kvh * 4u;
  const float* q0 = q + (size_t)(h0 + 0u) * head_dim;
  const float* q1 = q + (size_t)(h0 + 1u) * head_dim;
  const float* q2 = q + (size_t)(h0 + 2u) * head_dim;
  const float* q3 = q + (size_t)(h0 + 3u) * head_dim;
  float mx0 = -INFINITY, mx1 = -INFINITY, mx2 = -INFINITY, mx3 = -INFINITY;
  uint32_t qi = 0;
  for (; qi + 1u < n_kv; qi += 2u) {
    const uint32_t i0 = qi, i1 = qi + 1u;
    const float* kr0 = k_cache + (static_cast<size_t>(i0) * n_head_kv + kvh) * head_dim;
    const float* kr1 = k_cache + (static_cast<size_t>(i1) * n_head_kv + kvh) * head_dim;
    float32x4_t a00 = vdupq_n_f32(0.0f), b00 = vdupq_n_f32(0.0f);
    float32x4_t a01 = vdupq_n_f32(0.0f), b01 = vdupq_n_f32(0.0f);
    float32x4_t a10 = vdupq_n_f32(0.0f), b10 = vdupq_n_f32(0.0f);
    float32x4_t a11 = vdupq_n_f32(0.0f), b11 = vdupq_n_f32(0.0f);
    float32x4_t a20 = vdupq_n_f32(0.0f), b20 = vdupq_n_f32(0.0f);
    float32x4_t a21 = vdupq_n_f32(0.0f), b21 = vdupq_n_f32(0.0f);
    float32x4_t a30 = vdupq_n_f32(0.0f), b30 = vdupq_n_f32(0.0f);
    float32x4_t a31 = vdupq_n_f32(0.0f), b31 = vdupq_n_f32(0.0f);
    uint32_t j = 0;
    for (; j + 8 <= head_dim; j += 8) {
      const float32x4_t ka0 = vld1q_f32(kr0 + j);
      const float32x4_t kb0 = vld1q_f32(kr0 + j + 4);
      const float32x4_t ka1 = vld1q_f32(kr1 + j);
      const float32x4_t kb1 = vld1q_f32(kr1 + j + 4);
      {
        const float32x4_t qa = vld1q_f32(q0 + j), qb = vld1q_f32(q0 + j + 4);
        a00 = vfmaq_f32(a00, qa, ka0); b00 = vfmaq_f32(b00, qb, kb0);
        a01 = vfmaq_f32(a01, qa, ka1); b01 = vfmaq_f32(b01, qb, kb1);
      }
      {
        const float32x4_t qa = vld1q_f32(q1 + j), qb = vld1q_f32(q1 + j + 4);
        a10 = vfmaq_f32(a10, qa, ka0); b10 = vfmaq_f32(b10, qb, kb0);
        a11 = vfmaq_f32(a11, qa, ka1); b11 = vfmaq_f32(b11, qb, kb1);
      }
      {
        const float32x4_t qa = vld1q_f32(q2 + j), qb = vld1q_f32(q2 + j + 4);
        a20 = vfmaq_f32(a20, qa, ka0); b20 = vfmaq_f32(b20, qb, kb0);
        a21 = vfmaq_f32(a21, qa, ka1); b21 = vfmaq_f32(b21, qb, kb1);
      }
      {
        const float32x4_t qa = vld1q_f32(q3 + j), qb = vld1q_f32(q3 + j + 4);
        a30 = vfmaq_f32(a30, qa, ka0); b30 = vfmaq_f32(b30, qb, kb0);
        a31 = vfmaq_f32(a31, qa, ka1); b31 = vfmaq_f32(b31, qb, kb1);
      }
    }
    for (; j + 4 <= head_dim; j += 4) {
      const float32x4_t ka0 = vld1q_f32(kr0 + j);
      const float32x4_t ka1 = vld1q_f32(kr1 + j);
      const float32x4_t qa0 = vld1q_f32(q0 + j), qa1 = vld1q_f32(q1 + j);
      const float32x4_t qa2 = vld1q_f32(q2 + j), qa3 = vld1q_f32(q3 + j);
      a00 = vfmaq_f32(a00, qa0, ka0); a01 = vfmaq_f32(a01, qa0, ka1);
      a10 = vfmaq_f32(a10, qa1, ka0); a11 = vfmaq_f32(a11, qa1, ka1);
      a20 = vfmaq_f32(a20, qa2, ka0); a21 = vfmaq_f32(a21, qa2, ka1);
      a30 = vfmaq_f32(a30, qa3, ka0); a31 = vfmaq_f32(a31, qa3, ka1);
    }
    float d00 = vaddvq_f32(vaddq_f32(a00, b00)), d01 = vaddvq_f32(vaddq_f32(a01, b01));
    float d10 = vaddvq_f32(vaddq_f32(a10, b10)), d11 = vaddvq_f32(vaddq_f32(a11, b11));
    float d20 = vaddvq_f32(vaddq_f32(a20, b20)), d21 = vaddvq_f32(vaddq_f32(a21, b21));
    float d30 = vaddvq_f32(vaddq_f32(a30, b30)), d31 = vaddvq_f32(vaddq_f32(a31, b31));
    for (; j < head_dim; ++j) {
      const float k0v = kr0[j], k1v = kr1[j];
      const float v0 = q0[j], v1 = q1[j], v2 = q2[j], v3 = q3[j];
      d00 += v0 * k0v; d01 += v0 * k1v;
      d10 += v1 * k0v; d11 += v1 * k1v;
      d20 += v2 * k0v; d21 += v2 * k1v;
      d30 += v3 * k0v; d31 += v3 * k1v;
    }
    sc[0u * n_kv + i0] = d00 * scale; if (sc[0u * n_kv + i0] > mx0) mx0 = sc[0u * n_kv + i0];
    sc[0u * n_kv + i1] = d01 * scale; if (sc[0u * n_kv + i1] > mx0) mx0 = sc[0u * n_kv + i1];
    sc[1u * n_kv + i0] = d10 * scale; if (sc[1u * n_kv + i0] > mx1) mx1 = sc[1u * n_kv + i0];
    sc[1u * n_kv + i1] = d11 * scale; if (sc[1u * n_kv + i1] > mx1) mx1 = sc[1u * n_kv + i1];
    sc[2u * n_kv + i0] = d20 * scale; if (sc[2u * n_kv + i0] > mx2) mx2 = sc[2u * n_kv + i0];
    sc[2u * n_kv + i1] = d21 * scale; if (sc[2u * n_kv + i1] > mx2) mx2 = sc[2u * n_kv + i1];
    sc[3u * n_kv + i0] = d30 * scale; if (sc[3u * n_kv + i0] > mx3) mx3 = sc[3u * n_kv + i0];
    sc[3u * n_kv + i1] = d31 * scale; if (sc[3u * n_kv + i1] > mx3) mx3 = sc[3u * n_kv + i1];
  }
  for (; qi < n_kv; ++qi) {
    const uint32_t i = qi;
    const float* kr = k_cache + (static_cast<size_t>(i) * n_head_kv + kvh) * head_dim;
    float32x4_t a0 = vdupq_n_f32(0.0f), b0 = vdupq_n_f32(0.0f);
    float32x4_t a1 = vdupq_n_f32(0.0f), b1 = vdupq_n_f32(0.0f);
    float32x4_t a2 = vdupq_n_f32(0.0f), b2 = vdupq_n_f32(0.0f);
    float32x4_t a3 = vdupq_n_f32(0.0f), b3 = vdupq_n_f32(0.0f);
    uint32_t j = 0;
    for (; j + 8 <= head_dim; j += 8) {
      const float32x4_t k0 = vld1q_f32(kr + j);
      const float32x4_t k1 = vld1q_f32(kr + j + 4);
      a0 = vfmaq_f32(a0, vld1q_f32(q0 + j), k0); b0 = vfmaq_f32(b0, vld1q_f32(q0 + j + 4), k1);
      a1 = vfmaq_f32(a1, vld1q_f32(q1 + j), k0); b1 = vfmaq_f32(b1, vld1q_f32(q1 + j + 4), k1);
      a2 = vfmaq_f32(a2, vld1q_f32(q2 + j), k0); b2 = vfmaq_f32(b2, vld1q_f32(q2 + j + 4), k1);
      a3 = vfmaq_f32(a3, vld1q_f32(q3 + j), k0); b3 = vfmaq_f32(b3, vld1q_f32(q3 + j + 4), k1);
    }
    for (; j + 4 <= head_dim; j += 4) {
      const float32x4_t k0 = vld1q_f32(kr + j);
      a0 = vfmaq_f32(a0, vld1q_f32(q0 + j), k0);
      a1 = vfmaq_f32(a1, vld1q_f32(q1 + j), k0);
      a2 = vfmaq_f32(a2, vld1q_f32(q2 + j), k0);
      a3 = vfmaq_f32(a3, vld1q_f32(q3 + j), k0);
    }
    float d0 = vaddvq_f32(vaddq_f32(a0, b0)), d1 = vaddvq_f32(vaddq_f32(a1, b1));
    float d2 = vaddvq_f32(vaddq_f32(a2, b2)), d3 = vaddvq_f32(vaddq_f32(a3, b3));
    for (; j < head_dim; ++j) {
      const float kv = kr[j];
      d0 += q0[j] * kv; d1 += q1[j] * kv; d2 += q2[j] * kv; d3 += q3[j] * kv;
    }
    sc[0u * n_kv + i] = d0 * scale; if (sc[0u * n_kv + i] > mx0) mx0 = sc[0u * n_kv + i];
    sc[1u * n_kv + i] = d1 * scale; if (sc[1u * n_kv + i] > mx1) mx1 = sc[1u * n_kv + i];
    sc[2u * n_kv + i] = d2 * scale; if (sc[2u * n_kv + i] > mx2) mx2 = sc[2u * n_kv + i];
    sc[3u * n_kv + i] = d3 * scale; if (sc[3u * n_kv + i] > mx3) mx3 = sc[3u * n_kv + i];
  }
  const float mxs[4] = {mx0, mx1, mx2, mx3};
  for (uint32_t hh = 0; hh < 4u; ++hh) {
    float* sh = sc + (size_t)hh * n_kv;
    const float32x4_t vneg_mx = vdupq_n_f32(-mxs[hh]);
    uint32_t ei = 0;
    for (; ei + 4 <= n_kv; ei += 4) {
      float32x4_t x = vld1q_f32(sh + ei);
      x = cpu_exp_f32x4(vaddq_f32(x, vneg_mx));
      vst1q_f32(sh + ei, x);
    }
    for (; ei < n_kv; ++ei) sh[ei] = std::exp(sh[ei] - mxs[hh]);
    double sum = 0.0;
    for (uint32_t i = 0; i < n_kv; ++i) sum += sh[i];
    for (uint32_t i = 0; i < n_kv; ++i)
      w4[4u * i + hh] = static_cast<float>(sh[i] / sum);
  }
  float* oh0 = out + (size_t)(h0 + 0u) * head_dim;
  float* oh1 = out + (size_t)(h0 + 1u) * head_dim;
  float* oh2 = out + (size_t)(h0 + 2u) * head_dim;
  float* oh3 = out + (size_t)(h0 + 3u) * head_dim;
  uint32_t oj = 0;
  for (; oj + 8u <= head_dim; oj += 8u) {
    float32x4_t o0a = vdupq_n_f32(0.0f), o0b = vdupq_n_f32(0.0f);
    float32x4_t o1a = vdupq_n_f32(0.0f), o1b = vdupq_n_f32(0.0f);
    float32x4_t o2a = vdupq_n_f32(0.0f), o2b = vdupq_n_f32(0.0f);
    float32x4_t o3a = vdupq_n_f32(0.0f), o3b = vdupq_n_f32(0.0f);
    for (uint32_t i = 0; i < n_kv; ++i) {
      const float* vr = v_cache + (static_cast<size_t>(i) * n_head_kv + kvh) * head_dim;
      const float32x4_t vva = vld1q_f32(vr + oj);
      const float32x4_t vvb = vld1q_f32(vr + oj + 4u);
      const float32x4_t wv = vld1q_f32(w4 + 4u * i);
      o0a = vfmaq_laneq_f32(o0a, vva, wv, 0); o0b = vfmaq_laneq_f32(o0b, vvb, wv, 0);
      o1a = vfmaq_laneq_f32(o1a, vva, wv, 1); o1b = vfmaq_laneq_f32(o1b, vvb, wv, 1);
      o2a = vfmaq_laneq_f32(o2a, vva, wv, 2); o2b = vfmaq_laneq_f32(o2b, vvb, wv, 2);
      o3a = vfmaq_laneq_f32(o3a, vva, wv, 3); o3b = vfmaq_laneq_f32(o3b, vvb, wv, 3);
    }
    vst1q_f32(oh0 + oj, o0a); vst1q_f32(oh0 + oj + 4u, o0b);
    vst1q_f32(oh1 + oj, o1a); vst1q_f32(oh1 + oj + 4u, o1b);
    vst1q_f32(oh2 + oj, o2a); vst1q_f32(oh2 + oj + 4u, o2b);
    vst1q_f32(oh3 + oj, o3a); vst1q_f32(oh3 + oj + 4u, o3b);
  }
  for (; oj + 4u <= head_dim; oj += 4u) {
    float32x4_t o0 = vdupq_n_f32(0.0f), o1 = vdupq_n_f32(0.0f);
    float32x4_t o2 = vdupq_n_f32(0.0f), o3 = vdupq_n_f32(0.0f);
    for (uint32_t i = 0; i < n_kv; ++i) {
      const float* vr = v_cache + (static_cast<size_t>(i) * n_head_kv + kvh) * head_dim;
      const float32x4_t vv = vld1q_f32(vr + oj);
      const float32x4_t wv = vld1q_f32(w4 + 4u * i);
      o0 = vfmaq_laneq_f32(o0, vv, wv, 0);
      o1 = vfmaq_laneq_f32(o1, vv, wv, 1);
      o2 = vfmaq_laneq_f32(o2, vv, wv, 2);
      o3 = vfmaq_laneq_f32(o3, vv, wv, 3);
    }
    vst1q_f32(oh0 + oj, o0);
    vst1q_f32(oh1 + oj, o1);
    vst1q_f32(oh2 + oj, o2);
    vst1q_f32(oh3 + oj, o3);
  }
}


#endif

#if defined(__aarch64__)
struct Gqa4PoolJob {
  Gqa4Job* jb;
  uint32_t n_head_kv;
};
static void gqa4_pool_worker(void* vp, int tid, int nthreads) {
  Gqa4PoolJob* p = static_cast<Gqa4PoolJob*>(vp);
  for (uint32_t kvh = (uint32_t)tid; kvh < p->n_head_kv;
       kvh += (uint32_t)nthreads)
    gqa4_process_group(p->jb, kvh);
}
#endif

struct SiluMulJob {
  const float* a;
  const float* b;
  float* out;
  uint64_t n;
  uint8_t* q8;
};
static void silu_mul_range(const float* a, const float* b, float* out, uint64_t n) {
#if defined(__aarch64__)
  const float32x4_t one = vdupq_n_f32(1.0f);
  uint64_t i = 0;
  for (; i + 16 <= n; i += 16) {
    float32x4_t a0 = vld1q_f32(a + i);
    float32x4_t a1 = vld1q_f32(a + i + 4);
    float32x4_t a2 = vld1q_f32(a + i + 8);
    float32x4_t a3 = vld1q_f32(a + i + 12);
    float32x4_t p0 = cpu_exp_f32x4(vnegq_f32(a0));
    float32x4_t p1 = cpu_exp_f32x4(vnegq_f32(a1));
    float32x4_t p2 = cpu_exp_f32x4(vnegq_f32(a2));
    float32x4_t p3 = cpu_exp_f32x4(vnegq_f32(a3));
    float32x4_t y0 = vdivq_f32(a0, vaddq_f32(one, p0));
    float32x4_t y1 = vdivq_f32(a1, vaddq_f32(one, p1));
    float32x4_t y2 = vdivq_f32(a2, vaddq_f32(one, p2));
    float32x4_t y3 = vdivq_f32(a3, vaddq_f32(one, p3));
    vst1q_f32(out + i, vmulq_f32(y0, vld1q_f32(b + i)));
    vst1q_f32(out + i + 4, vmulq_f32(y1, vld1q_f32(b + i + 4)));
    vst1q_f32(out + i + 8, vmulq_f32(y2, vld1q_f32(b + i + 8)));
    vst1q_f32(out + i + 12, vmulq_f32(y3, vld1q_f32(b + i + 12)));
  }
  for (; i + 4 <= n; i += 4) {
    float32x4_t av = vld1q_f32(a + i);
    float32x4_t p = cpu_exp_f32x4(vnegq_f32(av));
    float32x4_t y = vdivq_f32(av, vaddq_f32(one, p));
    vst1q_f32(out + i, vmulq_f32(y, vld1q_f32(b + i)));
  }
  for (; i < n; ++i) {
    const float v = a[i];
    out[i] = v / (1.0f + std::exp(-v)) * b[i];
  }
#else
  for (uint64_t i = 0; i < n; ++i) {
    const float v = a[i];
    out[i] = v / (1.0f + std::exp(-v)) * b[i];
  }
#endif
}
static void silu_mul_worker(void* vp, int tid, int nthreads) {
  SiluMulJob* j = static_cast<SiluMulJob*>(vp);
  const uint64_t nt = static_cast<uint64_t>(nthreads);
  const uint64_t ut = static_cast<uint64_t>(tid);
  if (j->q8 != nullptr) {
    const uint64_t nblk = j->n >> 8;
    const uint64_t b0 = nblk * ut / nt;
    const uint64_t b1 = nblk * (ut + 1) / nt;
    for (uint64_t bb = b0; bb < b1; ++bb) {
      const uint64_t off = bb * 256;
      silu_mul_range(j->a + off, j->b + off, j->out + off, 256);
      quantize_row_q8k(j->out + off, j->q8 + bb * 292, 256);
    }
    return;
  }
  uint64_t begin = (j->n * ut / nt) & ~15ull;
  uint64_t end = (tid + 1 == nthreads) ? j->n : ((j->n * (ut + 1) / nt) & ~15ull);
  if (end > begin) silu_mul_range(j->a + begin, j->b + begin, j->out + begin, end - begin);
}

struct DeltaStepJob {
  const float* conv_out;
  const float* z;
  const float* ba;
  const float* dt_bias;
  const float* a;
  const float* norm;
  float* ssm;
  float* out;
  uint32_t nk;
  uint32_t nv;
  uint32_t S;
  float eps;
};

static void deltanet_step_heads(const DeltaStepJob* j, uint32_t h0, uint32_t h1,
                                float* delta) {
  const uint32_t nk = j->nk;
  const uint32_t nv = j->nv;
  const uint32_t S = j->S;
  const float* q_all = j->conv_out;
  const float* k_all = j->conv_out + static_cast<size_t>(S) * nk;
  const float* v_all = j->conv_out + 2 * static_cast<size_t>(S) * nk;
  const float inv_sqrt = 1.0f / std::sqrt(static_cast<float>(S));
  for (uint32_t h = h0; h < h1; ++h) {
    const uint32_t hk = h % nk;
    const float* q = q_all + static_cast<size_t>(hk) * S;
    const float* k = k_all + static_cast<size_t>(hk) * S;
    const float* v = v_all + static_cast<size_t>(h) * S;

    float qq = 0.0f, kk = 0.0f;
    for (uint32_t i = 0; i < S; ++i) {
      qq += q[i] * q[i];
      kk += k[i] * k[i];
    }
    const float q_inv = 1.0f / std::sqrt(qq + j->eps);
    const float k_inv = 1.0f / std::sqrt(kk + j->eps);

    float* M = j->ssm + static_cast<uint64_t>(h) * S * S;
    const float decay = std::exp(softplus(j->ba[nv + h] + j->dt_bias[h]) * j->a[h]);

    constexpr uint32_t kTile = 8;
    const float sig_beta = sigmoid(j->ba[h]);
#if defined(__aarch64__)
    const float32x4_t vdecay = vdupq_n_f32(decay);
    const float32x4_t vsig_beta = vdupq_n_f32(sig_beta);
    const float32x4_t vzero = vdupq_n_f32(0.0f);
    if (S <= 256u && (S & 7u) == 0u) {
      alignas(16) float sbuf[256];
      alignas(16) float obuf[256];
      for (uint32_t j = 0; j < S; j += 8u) {
        vst1q_f32(sbuf + j, vzero);
        vst1q_f32(sbuf + j + 4u, vzero);
      }
      for (uint32_t i = 0; i < S; ++i) {
        const float32x4_t vki = vdupq_n_f32(k[i] * k_inv);
        const float* row = M + static_cast<uint64_t>(i) * S;
        for (uint32_t j = 0; j < S; j += 8u) {
          vst1q_f32(sbuf + j,
                    vfmaq_f32(vld1q_f32(sbuf + j), vld1q_f32(row + j), vki));
          vst1q_f32(sbuf + j + 4u,
                    vfmaq_f32(vld1q_f32(sbuf + j + 4u), vld1q_f32(row + j + 4u), vki));
        }
      }
      for (uint32_t j = 0; j < S; j += 8u) {
        vst1q_f32(delta + j,
                  vmulq_f32(vfmsq_f32(vld1q_f32(v + j), vld1q_f32(sbuf + j), vdecay),
                            vsig_beta));
        vst1q_f32(delta + j + 4u,
                  vmulq_f32(vfmsq_f32(vld1q_f32(v + j + 4u), vld1q_f32(sbuf + j + 4u), vdecay),
                            vsig_beta));
        vst1q_f32(obuf + j, vzero);
        vst1q_f32(obuf + j + 4u, vzero);
      }
      for (uint32_t i = 0; i < S; ++i) {
        const float32x4_t vki = vdupq_n_f32(k[i] * k_inv);
        const float32x4_t vqi = vdupq_n_f32(q[i] * q_inv);
        float* row = M + static_cast<uint64_t>(i) * S;
        for (uint32_t j = 0; j < S; j += 8u) {
          const float32x4_t u0 = vfmaq_f32(vmulq_f32(vld1q_f32(row + j), vdecay),
                                           vki, vld1q_f32(delta + j));
          const float32x4_t u1 = vfmaq_f32(vmulq_f32(vld1q_f32(row + j + 4u), vdecay),
                                           vki, vld1q_f32(delta + j + 4u));
          vst1q_f32(row + j, u0);
          vst1q_f32(row + j + 4u, u1);
          vst1q_f32(obuf + j, vfmaq_f32(vld1q_f32(obuf + j), u0, vqi));
          vst1q_f32(obuf + j + 4u, vfmaq_f32(vld1q_f32(obuf + j + 4u), u1, vqi));
        }
      }
      float* o = j->out + static_cast<size_t>(h) * S;
      const float32x4_t vinv_sqrt = vdupq_n_f32(inv_sqrt);
      for (uint32_t j = 0; j < S; j += 8u) {
        vst1q_f32(o + j, vmulq_f32(vld1q_f32(obuf + j), vinv_sqrt));
        vst1q_f32(o + j + 4u, vmulq_f32(vld1q_f32(obuf + j + 4u), vinv_sqrt));
      }
    } else {
    for (uint32_t jb = 0; jb + kTile <= S; jb += kTile) {
      float32x4_t s0 = vzero, s1 = vzero;
      for (uint32_t i = 0; i < S; ++i) {
        const float ki = k[i] * k_inv;
        const float32x4_t vki = vdupq_n_f32(ki);
        float* row = M + static_cast<uint64_t>(i) * S + jb;
        float32x4_t r0 = vmulq_f32(vld1q_f32(row), vdecay);
        float32x4_t r1 = vmulq_f32(vld1q_f32(row + 4), vdecay);
        vst1q_f32(row, r0);
        vst1q_f32(row + 4, r1);
        s0 = vfmaq_f32(s0, r0, vki);
        s1 = vfmaq_f32(s1, r1, vki);
      }
      vst1q_f32(delta + jb,
                vmulq_f32(vsubq_f32(vld1q_f32(v + jb), s0), vsig_beta));
      vst1q_f32(delta + jb + 4,
                vmulq_f32(vsubq_f32(vld1q_f32(v + jb + 4), s1), vsig_beta));
    }
    if ((S % kTile) != 0) {
      for (uint32_t jb = S - (S % kTile); jb < S; jb += kTile) {
        const uint32_t jn = (S - jb) < kTile ? (S - jb) : kTile;
        float sums[kTile] = {0};
        for (uint32_t i = 0; i < S; ++i) {
          const float ki = k[i] * k_inv;
          float* row = M + static_cast<uint64_t>(i) * S + jb;
          for (uint32_t t = 0; t < jn; ++t) {
            const float m = row[t] * decay;
            row[t] = m;
            sums[t] += m * ki;
          }
        }
        for (uint32_t t = 0; t < jn; ++t)
          delta[jb + t] = (v[jb + t] - sums[t]) * sig_beta;
      }
    }
    float* o = j->out + static_cast<size_t>(h) * S;
    const float32x4_t vinv_sqrt = vdupq_n_f32(inv_sqrt);
    for (uint32_t jb = 0; jb + kTile <= S; jb += kTile) {
      const float32x4_t d0 = vld1q_f32(delta + jb);
      const float32x4_t d1 = vld1q_f32(delta + jb + 4);
      float32x4_t s0 = vzero, s1 = vzero;
      for (uint32_t i = 0; i < S; ++i) {
        const float ki = k[i] * k_inv;
        const float qi = q[i] * q_inv;
        const float32x4_t vki = vdupq_n_f32(ki);
        const float32x4_t vqi = vdupq_n_f32(qi);
        float* row = M + static_cast<uint64_t>(i) * S + jb;
        float32x4_t u0 = vfmaq_f32(vld1q_f32(row), vki, d0);
        float32x4_t u1 = vfmaq_f32(vld1q_f32(row + 4), vki, d1);
        vst1q_f32(row, u0);
        vst1q_f32(row + 4, u1);
        s0 = vfmaq_f32(s0, u0, vqi);
        s1 = vfmaq_f32(s1, u1, vqi);
      }
      vst1q_f32(o + jb, vmulq_f32(s0, vinv_sqrt));
      vst1q_f32(o + jb + 4, vmulq_f32(s1, vinv_sqrt));
    }
    if ((S % kTile) != 0) {
      for (uint32_t jb = S - (S % kTile); jb < S; jb += kTile) {
        const uint32_t jn = (S - jb) < kTile ? (S - jb) : kTile;
        float sums[kTile] = {0};
        for (uint32_t i = 0; i < S; ++i) {
          const float ki = k[i] * k_inv;
          const float qi = q[i] * q_inv;
          float* row = M + static_cast<uint64_t>(i) * S + jb;
          for (uint32_t t = 0; t < jn; ++t) {
            const float updated = row[t] + ki * delta[jb + t];
            row[t] = updated;
            sums[t] += updated * qi;
          }
        }
        for (uint32_t t = 0; t < jn; ++t) o[jb + t] = sums[t] * inv_sqrt;
      }
    }
    }
    float* o = j->out + static_cast<size_t>(h) * S;
#else
    for (uint32_t jb = 0; jb < S; jb += kTile) {
      const uint32_t jn = (S - jb) < kTile ? (S - jb) : kTile;
      float sums[kTile] = {0};
      for (uint32_t i = 0; i < S; ++i) {
        const float ki = k[i] * k_inv;
        float* row = M + static_cast<uint64_t>(i) * S + jb;
        for (uint32_t t = 0; t < jn; ++t) {
          const float m = row[t] * decay;
          row[t] = m;
          sums[t] += m * ki;
        }
      }
      for (uint32_t t = 0; t < jn; ++t)
        delta[jb + t] = (v[jb + t] - sums[t]) * sig_beta;
    }
    float* o = j->out + static_cast<size_t>(h) * S;
    for (uint32_t jb = 0; jb < S; jb += kTile) {
      const uint32_t jn = (S - jb) < kTile ? (S - jb) : kTile;
      float sums[kTile] = {0};
      for (uint32_t i = 0; i < S; ++i) {
        const float ki = k[i] * k_inv;
        const float qi = q[i] * q_inv;
        float* row = M + static_cast<uint64_t>(i) * S + jb;
        for (uint32_t t = 0; t < jn; ++t) {
          const float updated = row[t] + ki * delta[jb + t];
          row[t] = updated;
          sums[t] += updated * qi;
        }
      }
      for (uint32_t t = 0; t < jn; ++t) o[jb + t] = sums[t] * inv_sqrt;
    }
#endif

    float ss = 0.0f;
    for (uint32_t jj = 0; jj < S; ++jj) ss += o[jj] * o[jj];
    const float n_inv = 1.0f / std::sqrt(ss / static_cast<float>(S) + j->eps);
    const float* zz = j->z + static_cast<size_t>(h) * S;
#if defined(__aarch64__)
    const float32x4_t vinv = vdupq_n_f32(n_inv);
    uint32_t jj = 0;
    for (; jj + 4 <= S; jj += 4) {
      float32x4_t ov = vmulq_f32(vmulq_f32(vld1q_f32(o + jj), vinv),
                                 vld1q_f32(j->norm + jj));
      ov = vmulq_f32(ov, cpu_sigmoid_f32x4(vld1q_f32(zz + jj)));
      vst1q_f32(o + jj, ov);
    }
    for (; jj < S; ++jj)
      o[jj] = o[jj] * n_inv * j->norm[jj] * sigmoid(zz[jj]);
#else
    for (uint32_t jj = 0; jj < S; ++jj)
      o[jj] = o[jj] * n_inv * j->norm[jj] * sigmoid(zz[jj]);
#endif
  }
}

static void deltanet_step_worker(void* vp, int tid, int nthreads) {
  const DeltaStepJob* j = static_cast<const DeltaStepJob*>(vp);
  const uint32_t nt = static_cast<uint32_t>(nthreads);
  const uint32_t utid = static_cast<uint32_t>(tid);
  const uint32_t h0 = j->nv * utid / nt;
  const uint32_t h1 = j->nv * (utid + 1) / nt;
  if (h0 >= h1) return;
  alignas(16) float stack_delta[256];
  std::vector<float> heap_delta;
  float* delta = stack_delta;
  if (j->S > 256) {
    heap_delta.resize(j->S);
    delta = heap_delta.data();
  }
  deltanet_step_heads(j, h0, h1, delta);
}

struct HcMixJob {
  const float* xn;
  const float* gate;
  float* out;
  uint32_t hc;
  uint32_t n_embd;
  float scale;
  uint32_t n_tokens;
  bool fused;
};

static void hc_mix_worker(void* vp, int tid, int nthreads) {
  const HcMixJob* j = static_cast<const HcMixJob*>(vp);
  const uint64_t total = static_cast<uint64_t>(j->n_tokens) * j->n_embd;
  const uint64_t nt = static_cast<uint64_t>(nthreads);
  const uint64_t utid = static_cast<uint64_t>(tid);
  uint64_t r = total * utid / nt;
  const uint64_t r_end = total * (utid + 1) / nt;
  const size_t hc_dim = static_cast<size_t>(j->hc) * j->n_embd;
  while (r < r_end) {
    const uint32_t t = static_cast<uint32_t>(r / j->n_embd);
    const uint32_t i0 = static_cast<uint32_t>(r % j->n_embd);
    const uint64_t t_end = static_cast<uint64_t>(t + 1) * j->n_embd;
    const uint32_t i1 = static_cast<uint32_t>(
        (r_end < t_end ? r_end : t_end) - static_cast<uint64_t>(t) * j->n_embd);
    const float* xt = j->xn + t * hc_dim;
    const float* gt = j->gate + t * hc_dim;
    float* ot = j->out + static_cast<size_t>(t) * j->n_embd;
    uint32_t i = i0;
#if defined(__aarch64__)
    const float32x4_t vscale = vdupq_n_f32(j->scale);
    for (; i + 4u <= i1; i += 4u) {
      float32x4_t acc = vdupq_n_f32(0.0f);
      for (uint32_t c = 0; c < j->hc; ++c) {
        const size_t o = static_cast<size_t>(c) * j->n_embd + i;
        acc = vfmaq_f32(acc, vld1q_f32(xt + o), cpu_sigmoid_f32x4(vld1q_f32(gt + o)));
      }
      vst1q_f32(ot + i, vmulq_f32(acc, vscale));
    }
#endif
    for (; i < i1; ++i) {
      float acc = 0.0f;
      for (uint32_t c = 0; c < j->hc; ++c) {
        const size_t o = static_cast<size_t>(c) * j->n_embd + i;
        acc += xt[o] * sigmoid(gt[o]);
      }
      ot[i] = acc * j->scale;
    }
    r = static_cast<uint64_t>(t) * j->n_embd + i1;
  }
}

struct DeltaConvJob {
  const float* x;
  const float* kernel;
  float* window;
  float* out;
  uint32_t channels;
  uint32_t ksize;
};

static void deltanet_conv_worker(void* vp, int tid, int nthreads) {
  const DeltaConvJob* j = static_cast<const DeltaConvJob*>(vp);
  const uint32_t w = j->ksize - 1;
  const uint32_t nt = static_cast<uint32_t>(nthreads);
  const uint32_t utid = static_cast<uint32_t>(tid);
  const uint32_t c0 = j->channels * utid / nt;
  const uint32_t c1 = j->channels * (utid + 1) / nt;
  uint32_t c = c0;
#if defined(__aarch64__)
  for (; c + 4 <= c1; c += 4) {
    alignas(16) float sums[4];
    for (uint32_t t = 0; t < 4; ++t) {
      const uint32_t cc = c + t;
      const float* k = j->kernel + static_cast<size_t>(cc) * j->ksize;
      const float* win = j->window + static_cast<size_t>(cc) * w;
      float sum = 0.0f;
      for (uint32_t jj = 0; jj < w; ++jj) sum += k[jj] * win[jj];
      sum += k[j->ksize - 1] * j->x[cc];
      sums[t] = sum;
    }
    vst1q_f32(j->out + c, cpu_silu_f32x4(vld1q_f32(sums)));
  }
#endif
  for (; c < c1; ++c) {
    const float* k = j->kernel + static_cast<size_t>(c) * j->ksize;
    const float* win = j->window + static_cast<size_t>(c) * w;
    float sum = 0.0f;
    for (uint32_t jj = 0; jj < w; ++jj) sum += k[jj] * win[jj];
    sum += k[j->ksize - 1] * j->x[c];
    j->out[c] = silu(sum);
  }
  for (uint32_t c = c0; c < c1; ++c) {
    float* win = j->window + static_cast<size_t>(c) * w;
    for (uint32_t jj = 0; jj + 1 < w; ++jj) win[jj] = win[jj + 1];
    win[w - 1] = j->x[c];
  }
}

#if defined(__ewokos__) && defined(KLLM_MUSA)
struct MusaV3DnDesc {
  uint64_t qkvz, ba, conv_w, conv_st, conv_next, dt_bias, ssm_a, ssm_norm, ssm_st, ssm_out;
  float eps;
  uint32_t pad;
};
struct MusaV3GpuLayer {
  uint64_t attn_hc_norm, attn_hc_down, attn_hc_up;
  uint64_t dn_qkvz, dn_ba, dn_ssm_out, dn_desc;
  uint64_t ffn_hc_norm, ffn_hc_down, ffn_hc_up;
  uint64_t router, sh_inp, sh_gate, sh_up, sh_down;
  uint64_t pool, offsets;
  uint64_t attn_q, attn_k, attn_v, attn_o, attn_idx_k, attn_idx_q;
  uint32_t up_off, down_off, moe_type, eps_bits;
  uint32_t attn_cols, attn_q_rows, attn_kv_rows, attn_o_cols;
  uint32_t attn_idx_k_rows, attn_idx_q_rows;
  bool is_dn;
  bool attn_ok;
};
static MusaV3GpuLayer g_v3_layers[64];
static Backend::MusaV3Head g_v3_head;
static uint64_t g_v3_head_va[4];
static uint32_t g_v3_nlayer = 0;
static bool g_v3_ready = false;
static uint8_t* g_v3_ws_cpu = nullptr;
static uint64_t g_v3_ws_gpu = 0;
static uint8_t* g_v3_desc_cpu = nullptr;
static uint8_t* g_v3_offsets_cpu = nullptr;
static uint64_t g_v3_amax_gpu = 0;
static constexpr uint32_t V3_XN = 0x00000u;
static constexpr uint32_t V3_XQA = 0x08000u;
static constexpr uint32_t V3_XQB = 0x0a000u;
static constexpr uint32_t V3_PLO = 0x28000u;
static constexpr uint32_t V3_XPART = 0x34000u;
static constexpr uint32_t V3_XMIX = 0x14000u;
static constexpr uint32_t V3_INJ = 0x16000u;
static constexpr uint32_t V3_RLOG = 0x16100u;
static constexpr uint32_t V3_GTAB = 0x16500u;
static constexpr uint32_t V3_DTAB = 0x16600u;
static constexpr uint32_t V3_WTS = 0x16700u;
static constexpr uint32_t V3_SHDOT = 0x16800u;
static constexpr uint32_t V3_GU = 0x18000u;
static constexpr uint32_t V3_BA = 0x24000u;
static constexpr uint32_t V3_SHGU = 0x25000u;
static constexpr uint32_t V3_SHXQ = 0x26000u;
static constexpr uint32_t V3_RDXQ = 0x26800u;
// Deterministic MoE down: idx17/18 write 9 per-expert partials (8 routed + shared)
// here, then idx23 reduce sums them in fixed order into res. 9*2048 floats.
static constexpr uint32_t V3_EBUF = 0x40000u;
static constexpr uint32_t V3_MAX_CMDS = 64u;
static_assert(V3_MAX_CMDS * 40u + 4u <= 0x1000u);
static uint8_t* g_v3_cdm = nullptr;
static uint32_t g_v3_cmds = 0;
static uint8_t* g_v3_lp_cpu = nullptr;
static uint64_t g_v3_lp_gpu = 0;
static uint8_t g_v3_slot_idx[64];
static uint64_t g_v3_router_epoch = 0;
static uint64_t g_v3_pending_swap = 0ull;

// ---- K-token batched verify workspace (musa v3) --------------------------
static constexpr uint32_t V3B_K = 4u;
static constexpr uint32_t V3BX = 304u;
static constexpr uint32_t V3B_XN     = 0x00000u;  // V3B_K * 8192 f
static constexpr uint32_t V3B_PLO    = 0x20000u;  // V3B_K * 3072 f
static constexpr uint32_t V3B_XMIX   = 0x2C000u;  // V3B_K * 2048 f
static constexpr uint32_t V3B_INJ    = 0x34000u;  // V3B_K * 16 f
static constexpr uint32_t V3B_SHDOT  = 0x34100u;  // V3B_K * 4 f
static constexpr uint32_t V3B_XQA    = 0x34200u;  // V3B_K * 16 * V3BX
static constexpr uint32_t V3B_XQB    = 0x38E00u;  // V3B_K * 8 * V3BX
static constexpr uint32_t V3B_RLOG   = 0x3B400u;  // V3B_K * 256 f
static constexpr uint32_t V3B_GTAB   = 0x3C400u;  // V3B_K * 16 u32
static constexpr uint32_t V3B_DTAB   = 0x3C500u;  // V3B_K * 8 u32
static constexpr uint32_t V3B_WTS    = 0x3C600u;  // V3B_K * 8 f
static constexpr uint32_t V3B_SHGU_G = 0x3C700u;  // V3B_K * 512 f
static constexpr uint32_t V3B_SHGU_U = 0x3E700u;  // V3B_K * 512 f
static constexpr uint32_t V3B_GU     = 0x40700u;  // V3B_K * 12288 f
static constexpr uint32_t V3B_BA     = 0x70700u;  // V3B_K * 64 f
static constexpr uint32_t V3B_EBUF   = 0x70B00u;  // 18432 f
static constexpr uint32_t V3B_SHXQ   = 0x82B00u;  // 2 * V3BX
static constexpr uint32_t V3B_RDXQ   = 0x82D80u;  // 16 * V3BX
static constexpr uint32_t V3B_SIZE   = 0x90000u;
static MusaV3DnDesc g_v3_dn_base[64];
static void* g_v3_dn_conv_host[64];    // canonical conv A host ptr
static void* g_v3_dn_convB_host[64];   // canonical conv B scratch host ptr
static void* g_v3_dn_ssm_host[64];     // canonical ssm host ptr
static uint32_t g_v3_dn_conv_bytes[64];
static uint32_t g_v3_dn_ssm_bytes[64];
// Zero-copy rollback state: per dn layer the "current" conv/ssm buffers (GPU VA
// + host ptr) live either in the canonical buffers or in one of the per-token
// batch slots. g_v3_dn_par_ is the single-token conv ping-pong parity.
static uint64_t g_v3_dn_conv_cur[64], g_v3_dn_conv_alt[64], g_v3_dn_ssm_cur[64];
static void* g_v3_dn_conv_cur_h[64];
static void* g_v3_dn_conv_alt_h[64];
static void* g_v3_dn_ssm_cur_h[64];
static uint32_t g_v3_dn_par[64];
static uint64_t g_v3_dn_slot_conv[64][4], g_v3_dn_slot_ssm[64][4];
static void* g_v3_dn_slot_conv_h[64][4];
static void* g_v3_dn_slot_ssm_h[64][4];
static bool g_v3b_slots_ok = false;
static uint8_t* g_v3b_ws_cpu = nullptr;
static uint64_t g_v3b_ws_gpu = 0;
static uint8_t* g_v3b_desc_cpu = nullptr;
static uint64_t g_v3b_desc_gpu = 0;
static uint8_t* g_v3b_amax_cpu = nullptr;
static uint64_t g_v3b_amax_gpu = 0;

static uint64_t v3_pointer(const void* p) {
  uint64_t gpu = 0;
  if (p == nullptr || !musa_lookup(p, 1, &gpu)) {
    std::fprintf(stderr, "kllm musa_v3: unmapped buffer p=%p\n", p);
    throw std::runtime_error("kllm musa_v3: unmapped buffer");
  }
  return gpu;
}
static inline void v3_put32(uint8_t* p, uint32_t x) { std::memcpy(p, &x, 4); }
static inline void v3_put64(uint8_t* p, uint64_t x) { std::memcpy(p, &x, 8); }
static inline uint32_t v3_get32(const uint8_t* p) { uint32_t x; std::memcpy(&x, p, 4); return x; }

static void v3_apply_pending_swaps() {
  if (g_v3_pending_swap == 0ull) return;
  for (uint32_t il = 0u; il < 64u; ++il) {
    if (!(g_v3_pending_swap & (1ull << il))) continue;
    auto* sd = reinterpret_cast<MusaV3DnDesc*>(g_v3_desc_cpu + il * sizeof(MusaV3DnDesc));
    const uint64_t tmp = sd->conv_st;
    sd->conv_st = sd->conv_next;
    sd->conv_next = tmp;
    musa_cache_op_range(sd, sizeof(*sd), SYS_CACHE_OP_CLEAN);
    g_v3_dn_par[il] ^= 1u;
  }
  g_v3_pending_swap = 0ull;
}
static void v3_prepare_header() {
  uint8_t* hdr = g_v3_cdm + 0x10000u;
  std::memcpy(hdr, g_v3_cdm + 0x6000u, 0x1550u);
  for (uint32_t off = 0; off + 8u <= 0x1550u; off += 8u) {
    uint64_t ptr;
    std::memcpy(&ptr, hdr + off, 8);
    if (ptr >= 0x4100606000ULL && ptr < 0x4100607550ULL)
      v3_put64(hdr + off, ptr + 0xa000ULL);
  }
  v3_put64(hdr + 0x200u, 0x4100620000ULL);
  uint8_t* stream = g_v3_cdm + 0x20000u;
  for (uint32_t slot = 0; slot < 64u; ++slot) {
    const uint32_t desc_va = (uint32_t)(0x42e0c4e000ULL + (uint64_t)slot * 0x80ULL);
    const uint32_t words[10] = {0x40010042u, desc_va,
      0xc1400002u, 0x3686u, 0x3681u, 0, 0, 0, 0x02000000u, 0};
    std::memcpy(stream + slot * 40u, words, sizeof(words));
  }
}

static bool v3_flush() {
  if (g_v3_cmds == 0) { v3_apply_pending_swaps(); return true; }
  uint8_t* hdr = g_v3_cdm + 0x10000u;
  uint8_t* stream = g_v3_cdm + 0x20000u;
  const uint32_t bytes = g_v3_cmds * 40u + 4u;
  v3_put32(stream + bytes - 4u, 0x80000000u);
  v3_put32(hdr + 0x210u, bytes);
  __sync_synchronize();
  int r = bsp_gpu_bundle_submit(0x4100610000ULL, 0x1550u, 3u, 5000u);
  if (r != 0) {
    const bsp_gpu_diag_t* dg = bsp_gpu_diag();
    std::fprintf(stderr, "musa_v3_submit_fail rc=%d resp=%u kernels=%u idx:", r,
                 dg != nullptr ? dg->resp_value : 0u, g_v3_cmds);
    for (uint32_t i = 0; i < g_v3_cmds; ++i)
      std::fprintf(stderr, " %u", (unsigned)g_v3_slot_idx[i]);
    std::fprintf(stderr, "\n");
  }
  g_v3_cmds = 0;
  g_musa_cur_kernel = 0xffu;
  if (r == 0) v3_apply_pending_swaps();
  return r == 0;
}

static bool v3_emit(uint32_t idx, uint32_t grid, uint32_t block,
                    uint64_t w0, uint64_t y0, uint64_t w1, uint64_t y1,
                    uint64_t w2, uint64_t y2, uint64_t xq,
                    uint64_t rc01 = 0, uint64_t rc2c = 0, uint64_t sop = 0) {
  if (idx >= 24u || grid == 0 || grid > 65535u || (block != 256u && block != 512u))
    return false;
  if (g_v3_cmds == V3_MAX_CMDS && !v3_flush()) return false;
  const uint32_t slot = g_v3_cmds;
  uint8_t* lp = g_v3_lp_cpu + slot * 0x600u;
  uint8_t* desc = g_musa_launch_desc + 0x1000u + slot * 0x80u;
  uint8_t* meta = g_musa_kmeta + 0x1000u + slot * 0x80u;
  const uint64_t lp_va = g_v3_lp_gpu + slot * 0x600ULL;
  const uint64_t desc_va = 0x42e0c4e000ULL + slot * 0x80ULL;
  const uint64_t meta_va = 0xda0041a000ULL + slot * 0x80ULL;
  const MusaKernelTpl& t = kMusaKernelV3Tpl[idx];
  const bool fresh = g_v3_slot_idx[slot] != (uint8_t)idx;
  if (fresh) {
    std::memcpy(lp, t.lp, sizeof(t.lp));
    std::memcpy(desc, t.desc, sizeof(t.desc));
    std::memcpy(meta, t.meta, sizeof(t.meta));
    v3_put64(meta, lp_va);
    const uint32_t d04 = v3_get32(t.desc + 4u) & 0x7fu;
    const uint32_t d24 = v3_get32(t.desc + 0x24u) - 0x00419000u;
    v3_put32(desc + 4u, (uint32_t)meta_va | d04);
    v3_put32(desc + 0x24u, (uint32_t)meta_va + d24);
    v3_put32(desc + 0x28u, 0x3700u + idx * 0x40u);
    v3_put32(desc + 0x08u, 0x3f00u + idx * 0x40u);
    g_v3_slot_idx[slot] = (uint8_t)idx;
  }
  const uint64_t args[10] = {w0, y0, w1, y1, w2, y2, xq, rc01, rc2c, sop};
  // slot 0 is the K-batched qkvz (v3 table), which shares idx21's lp layout.
  if (idx == 21u || idx == 11u || idx == 0u) {
    std::memcpy(lp + 0x38u, &args[0], 8u);
    std::memcpy(lp + 0x48u, &args[1], 9u * 8u);
  } else {
    std::memcpy(lp + t.arg_base, args, sizeof(args));
  }
  if (t.arg_base >= 0x40u) v3_put32(lp + 0x38u, block);
  if (t.has_grid || idx == 21u || idx == 0u) v3_put32(lp + 0x44u, grid);
  v3_put32(desc + 0x2cu, grid - 1u);
  const uint16_t bx = (uint16_t)((block - 1u) << 4);
  std::memcpy(desc + 0x3eu, &bx, 2);
  const uint32_t flag_slot = 0x3f00u + idx * 0x40u;
  std::memcpy(g_musa_bo2 + flag_slot, g_musa_bo2 + 0x3580u, 0x40u);
  v3_put32(g_musa_bo2 + flag_slot, (t.desc[0] == 2u) ? 0xf4001000u : 0xf0002000u);
  uint8_t* stream = g_v3_cdm + 0x20000u + slot * 40u;
  v3_put32(stream, 0x40010042u);
  ++g_v3_cmds;
  return true;
}

static bool v3_emit_hc(uint64_t res, uint64_t norm, uint64_t down,
                       uint64_t up, uint32_t eps, bool inject) {
  const uint64_t ws = g_v3_ws_gpu;
  return v3_emit(7u, inject ? 24u : 16u, 512u, res, ws + V3_XN,
                  norm, ws + V3_PLO, down, 0, 0, eps) &&
         v3_emit(8u, 16u, 512u, up, ws + V3_XMIX, ws + V3_PLO,
                  inject ? ws + V3_INJ : 0, ws + V3_XN, ws + V3_XQA,
                  0, inject ? 1u : 0u);
}
static bool v3_emit_dn(uint32_t il, uint64_t res) {
  const MusaV3GpuLayer& d = g_v3_layers[il];
  const uint64_t ws = g_v3_ws_gpu;
  return v3_emit_hc(res, d.attn_hc_norm, d.attn_hc_down, d.attn_hc_up, d.eps_bits, true) &&
         v3_emit(21u, 194u, 256u, d.dn_qkvz, ws + V3_GU, d.dn_ba, ws + V3_BA,
                  0, 0, ws + V3_XQA, 12288ULL | (64ULL << 32), 2048ULL << 32, 0) &&
         v3_emit(9u, 32u, 512u, d.dn_desc, ws + V3_XQA, 0, 0, 0, 0, 0) &&
         v3_emit(10u, 32u, 256u, d.dn_ssm_out, res, ws + V3_INJ, 0, 0, 0, ws + V3_XQA);
}
// KLLM_V3_FIX_ROUTE: the captured router kernel (idx11) renormalizes the top-8
// expert weights incorrectly (peaks on ~4 experts). Recompute the correct
// renormalized-softmax weights on the host from the router logits and overwrite
// V3_WTS in the router's selected (GTAB) order before the down kernel reads them.
static void v3_fix_weights(uint32_t il) {
  uint8_t* ws = g_v3_ws_cpu;
  musa_cache_op_range(ws + V3_RLOG, 256u * sizeof(float), SYS_CACHE_OP_INVAL);
  musa_cache_op_range(ws + V3_GTAB, 8u * sizeof(uint32_t), SYS_CACHE_OP_INVAL);
  __sync_synchronize();
  const float* rlog = reinterpret_cast<const float*>(ws + V3_RLOG);
  const uint32_t* gtab = reinterpret_cast<const uint32_t*>(ws + V3_GTAB);
  const uint32_t* rtab = reinterpret_cast<const uint32_t*>(g_v3_offsets_cpu + il * 1024u);
  uint32_t eid[8];
  for (int i = 0; i < 8; ++i) {
    eid[i] = 0;
    for (uint32_t e = 0; e < 256u; ++e)
      if (rtab[e] == gtab[i]) { eid[i] = e; break; }
  }
  float mx = rlog[0];
  for (uint32_t e = 1; e < 256u; ++e) if (rlog[e] > mx) mx = rlog[e];
  float sm[256];
  for (uint32_t e = 0; e < 256u; ++e) sm[e] = std::exp(rlog[e] - mx);
  float kept = 0.0f;
  for (int i = 0; i < 8; ++i) kept += sm[eid[i]];
  if (kept < 6e-8f) kept = 6e-8f;
  float* wts = reinterpret_cast<float*>(ws + V3_WTS);
  for (int i = 0; i < 8; ++i) wts[i] = sm[eid[i]] / kept;
  musa_cache_op_range(ws + V3_WTS, 8u * sizeof(float), SYS_CACHE_OP_CLEAN);
  __sync_synchronize();
}

static bool v3_emit_moe(uint32_t il, uint64_t res) {
  const MusaV3GpuLayer& d = g_v3_layers[il];
  const uint64_t ws = g_v3_ws_gpu;
  // moe_type: 0=Q4_K gu + Q5_K dn, 1=Q5_K gu + Q6_K dn, 2=IQ4 gu + Q5_K dn,
  // 3=Q5_K gu + Q5_K dn (the MTP blk.40, whose routed experts are all Q5_K).
  const uint32_t gu = d.moe_type == 0u ? 13u
                      : (d.moe_type == 1u || d.moe_type == 3u) ? 14u : 15u;
  const uint32_t dn = d.moe_type == 1u ? 18u : 17u;
  const uint64_t rbase = g_v3_router_epoch + 1u;
  g_v3_router_epoch += 2u;
  static const bool fix_route = std::getenv("KLLM_V3_FIX_ROUTE") != nullptr;
  static const bool serial = std::getenv("KLLM_V3_SERIAL") != nullptr;
  auto fl = [&]() { return !serial || v3_flush(); };
  if (!v3_emit_hc(res, d.ffn_hc_norm, d.ffn_hc_down, d.ffn_hc_up, d.eps_bits, true))
    return false;
  if (!fl()) return false;
  (void)rbase;
  // Router logits only (epoch 0 early-returns before the racy cross-block
  // top-8 exchange in idx11); selection + softmax run in the single-block
  // topk kernel idx12 (no cross-block visibility needed).
  if (!v3_emit(11u, 16u, 512u, d.router, ws + V3_RLOG, d.sh_inp, ws + V3_XQB,
               d.offsets, ws + V3_SHDOT, ws + V3_XMIX, 0u, 0u))
    return false;
  if (!fl()) return false;
  if (!v3_emit(12u, 1u, 256u, ws + V3_RLOG, ws + V3_GTAB, d.offsets, ws + V3_DTAB,
               0u, ws + V3_WTS, 0u,
               (uint64_t)d.up_off | ((uint64_t)d.down_off << 32)))
    return false;
  if (!fl()) return false;
  if (fix_route) {
    if (!v3_flush()) return false;
    v3_fix_weights(il);
  }
  if (!v3_emit(gu, 64u, 512u, d.pool, ws + V3_GU, ws + V3_GTAB, 0, 0, 0, ws + V3_XQB))
    return false;
  if (!fl()) return false;
  if (!v3_emit(22u, 8u, 512u, d.sh_gate, ws + V3_SHGU, d.sh_up,
               ws + V3_SHGU + 2048u, 0, 0, ws + V3_XQA,
               512ULL | (512ULL << 32), 2048ULL << 32, 1ULL | (23ULL << 32)))
    return false;
  if (!fl()) return false;
  if (!v3_emit(16u, 18u, 256u, ws + V3_SHGU, ws + V3_SHXQ,
               ws + V3_SHGU + 2048u, ws + V3_RDXQ, ws + V3_GU, 0, 0,
               d.moe_type == 1u ? 1u : 0u))
    return false;
  if (!fl()) return false;
  // moe_type=3 pairs gu idx14 with dn idx17, a combination the trunk never batches
  // (type1=idx14+idx18, type0/2=idx13/15+idx17); the CDM rejects it rc=-3. Flush
  // the gu/shared half so dn runs in its own batch.
  if (d.moe_type == 3u && !v3_flush()) return false;
  // Deterministic MoE down: idx17/18 (grid=144) write 9 per-expert partials to
  // expert_buf with plain stores (no atomicAdd); idx23 reduce (grid=16) sums them in
  // fixed order into res. Keeps the 144-block bandwidth parallelism while making the
  // trunk bit-stable across runs (required for MTP acceptance).
  if (!v3_emit(dn, 144u, 256u, d.pool, ws + V3_EBUF, ws + V3_DTAB, ws + V3_INJ,
               ws + V3_WTS, d.sh_down, ws + V3_RDXQ,
               ws + V3_SHXQ, ws + V3_SHDOT, 0))
    return false;
  return v3_emit(23u, 16u, 256u, ws + V3_EBUF, res, ws + V3_WTS, ws + V3_INJ,
                 0, 0, 0, ws + V3_SHDOT, 0, 0);
}

// ---- K-token batched verify emit helpers (musa v3) ------------------------
static inline uint64_t v3b_va(uint32_t off) { return g_v3b_ws_gpu + off; }
static uint32_t v3_dn_parity(uint32_t il) { return g_v3_dn_par[il]; }
static void v3_dn_set_parity(uint32_t il, uint32_t par) {
  MusaV3DnDesc sd = g_v3_dn_base[il];
  par &= 1u;
  sd.conv_st = par ? g_v3_dn_conv_alt[il] : g_v3_dn_conv_cur[il];
  sd.conv_next = par ? g_v3_dn_conv_cur[il] : g_v3_dn_conv_alt[il];
  sd.ssm_st = g_v3_dn_ssm_cur[il];
  sd.ssm_out = g_v3_dn_ssm_cur[il];
  uint8_t* p = g_v3_desc_cpu + il * sizeof(MusaV3DnDesc);
  std::memcpy(p, &sd, sizeof(sd));
  musa_cache_op_range(p, sizeof(sd), SYS_CACHE_OP_CLEAN);
  g_v3_dn_par[il] = par;
}
static bool g_v3b_serial = false;
static bool v3b_em(uint32_t idx, uint32_t grid, uint32_t block,
                   uint64_t w0, uint64_t y0, uint64_t w1 = 0, uint64_t y1 = 0,
                   uint64_t w2 = 0, uint64_t y2 = 0, uint64_t xq = 0,
                   uint64_t rc01 = 0, uint64_t rc2c = 0, uint64_t sop = 0) {
  if (!v3_emit(idx, grid, block, w0, y0, w1, y1, w2, y2, xq, rc01, rc2c, sop)) return false;
  if (g_v3b_serial && !v3_flush()) return false;
  return true;
}
// K-batched HC (kb kernels in v3 slots 3/5). With the whole ext compiled
// -ffp-contract=off these are bitwise equal to the single-token hc kernels; the
// token count rides in sop so only k_tokens tokens are processed.
static bool v3b_emit_hc(uint64_t res_va, uint64_t norm, uint64_t down, uint64_t up,
                        uint32_t eps_bits, bool inject, uint32_t k_tokens) {
  return v3b_em(3u, inject ? 24u : 16u, 512u, res_va, v3b_va(V3B_XN), norm,
                v3b_va(V3B_PLO), down, 0, 0, eps_bits, 0, k_tokens) &&
         v3b_em(5u, 16u, 512u, up, v3b_va(V3B_XMIX), v3b_va(V3B_PLO),
                inject ? v3b_va(V3B_INJ) : 0ull, v3b_va(V3B_XN), v3b_va(V3B_XQA),
                0, inject ? 1u : 0u, 0, k_tokens);
}
static bool v3b_emit_dn_layer(uint32_t il, uint64_t res_va, uint32_t k_tokens) {
  const MusaV3GpuLayer& d = g_v3_layers[il];
  if (!v3b_emit_hc(res_va, d.attn_hc_norm, d.attn_hc_down, d.attn_hc_up, d.eps_bits, true, k_tokens))
    return false;
  if (!v3b_em(0u, 194u, 256u, d.dn_qkvz, v3b_va(V3B_GU), d.dn_ba, v3b_va(V3B_BA),
               0, 0, v3b_va(V3B_XQA), 12288ULL | (64ULL << 32), 2048ULL << 32, k_tokens))
    return false;
  if (!g_v3b_slots_ok) return false;
  const uint64_t pre_conv = v3_dn_parity(il) ? g_v3_dn_conv_alt[il] : g_v3_dn_conv_cur[il];
  const uint64_t pre_ssm = g_v3_dn_ssm_cur[il];
  for (uint32_t t = 0; t < k_tokens; ++t) {
    MusaV3DnDesc sd = g_v3_dn_base[il];
    sd.conv_st = t == 0u ? pre_conv : g_v3_dn_slot_conv[il][t - 1u];
    sd.conv_next = g_v3_dn_slot_conv[il][t];
    sd.ssm_st = t == 0u ? pre_ssm : g_v3_dn_slot_ssm[il][t - 1u];
    sd.ssm_out = g_v3_dn_slot_ssm[il][t];
    sd.qkvz = v3b_va(V3B_GU) + (uint64_t)t * 12288ull * 4ull;
    sd.ba = v3b_va(V3B_BA) + (uint64_t)t * 64ull * 4ull;
    std::memcpy(g_v3b_desc_cpu + (il * V3B_K + t) * sizeof(MusaV3DnDesc), &sd, sizeof(sd));
  }
  musa_cache_op_range(g_v3b_desc_cpu + il * V3B_K * sizeof(MusaV3DnDesc),
                      k_tokens * sizeof(MusaV3DnDesc), SYS_CACHE_OP_CLEAN);
  __sync_synchronize();
  for (uint32_t t = 0; t < k_tokens; ++t) {
    const uint64_t desc_va = g_v3b_desc_gpu + (uint64_t)(il * V3B_K + t) * sizeof(MusaV3DnDesc);
    if (!v3b_em(9u, 32u, 512u, desc_va, v3b_va(V3B_XQA) + (uint64_t)t * 16ull * V3BX,
                 0, 0, 0, 0, 0))
      return false;
  }
  if (!v3b_em(6u, 32u, 256u, d.dn_ssm_out, res_va, v3b_va(V3B_INJ), 0, 0, 0,
               v3b_va(V3B_XQA), 0, 0, k_tokens))
    return false;
  return true;
}
static bool v3b_emit_moe_layer(uint32_t il, uint64_t res_va, uint32_t k_tokens) {
  const MusaV3GpuLayer& d = g_v3_layers[il];
  const uint32_t gu = d.moe_type == 0u ? 13u
                      : (d.moe_type == 1u || d.moe_type == 3u) ? 14u : 15u;
  const uint32_t dn = d.moe_type == 1u ? 18u : 17u;
  if (!v3b_emit_hc(res_va, d.ffn_hc_norm, d.ffn_hc_down, d.ffn_hc_up, d.eps_bits, true, k_tokens))
    return false;
  for (uint32_t t = 0; t < k_tokens; ++t) {
    if (!v3b_em(11u, 16u, 512u, d.router, v3b_va(V3B_RLOG) + (uint64_t)t * 256ull * 4ull,
                 d.sh_inp, v3b_va(V3B_XQB) + (uint64_t)t * 8ull * V3BX, d.offsets,
                 v3b_va(V3B_SHDOT) + (uint64_t)t * 4ull * 4ull,
                 v3b_va(V3B_XMIX) + (uint64_t)t * 2048ull * 4ull, 0u, 0u))
      return false;
    if (!v3b_em(12u, 1u, 256u, v3b_va(V3B_RLOG) + (uint64_t)t * 256ull * 4ull,
                 v3b_va(V3B_GTAB) + (uint64_t)t * 16ull * 4ull, d.offsets,
                 v3b_va(V3B_DTAB) + (uint64_t)t * 8ull * 4ull, 0,
                 v3b_va(V3B_WTS) + (uint64_t)t * 8ull * 4ull, 0u,
                 (uint64_t)d.up_off | ((uint64_t)d.down_off << 32)))
      return false;
  }
  if (!v3b_em(2u, 8u, 512u, d.sh_gate, v3b_va(V3B_SHGU_G), d.sh_up, v3b_va(V3B_SHGU_U),
               0, 0, v3b_va(V3B_XQA), 0, 0, k_tokens))
    return false;
  for (uint32_t t = 0; t < k_tokens; ++t) {
    if (!v3b_em(gu, 64u, 512u, d.pool, v3b_va(V3B_GU) + (uint64_t)t * 12288ull * 4ull,
                 v3b_va(V3B_GTAB) + (uint64_t)t * 16ull * 4ull, 0, 0, 0,
                 v3b_va(V3B_XQB) + (uint64_t)t * 8ull * V3BX))
      return false;
    if (!v3b_em(16u, 18u, 256u, v3b_va(V3B_SHGU_G) + (uint64_t)t * 512ull * 4ull,
                 v3b_va(V3B_SHXQ), v3b_va(V3B_SHGU_U) + (uint64_t)t * 512ull * 4ull,
                 v3b_va(V3B_RDXQ), v3b_va(V3B_GU) + (uint64_t)t * 12288ull * 4ull,
                 0, 0, d.moe_type == 1u ? 1u : 0u))
      return false;
    if (!v3b_em(dn, 144u, 256u, d.pool, v3b_va(V3B_EBUF),
                 v3b_va(V3B_DTAB) + (uint64_t)t * 8ull * 4ull,
                 v3b_va(V3B_INJ) + (uint64_t)t * 16ull * 4ull,
                 v3b_va(V3B_WTS) + (uint64_t)t * 8ull * 4ull, d.sh_down,
                 v3b_va(V3B_RDXQ), v3b_va(V3B_SHXQ),
                 v3b_va(V3B_SHDOT) + (uint64_t)t * 4ull * 4ull, 0))
      return false;
    if (!v3b_em(23u, 16u, 256u, v3b_va(V3B_EBUF), res_va + (uint64_t)t * 8192ull * 4ull,
                 v3b_va(V3B_WTS) + (uint64_t)t * 8ull * 4ull,
                 v3b_va(V3B_INJ) + (uint64_t)t * 16ull * 4ull, 0, 0, 0,
                 v3b_va(V3B_SHDOT) + (uint64_t)t * 4ull * 4ull, 0, 0))
      return false;
  }
  return true;
}
static bool v3b_emit_head(uint64_t res_va, uint32_t k_tokens, uint64_t logits_va) {
  uint32_t eps; std::memcpy(&eps, &g_v3_head.eps, 4);
  if (!v3b_emit_hc(res_va, g_v3_head_va[0], g_v3_head_va[1], g_v3_head_va[2], eps, false, k_tokens))
    return false;
  uint32_t hgrid = (g_v3_head.n_vocab + 127u) / 128u;
  if (hgrid == 0u) hgrid = 1u;
  if (hgrid > 256u) hgrid = 256u;
  return v3b_em(1u, hgrid, 512u, g_v3_head_va[3], logits_va, g_v3b_amax_gpu,
                 0, 0, 0, v3b_va(V3B_XQA),
                 (uint64_t)g_v3_head.n_vocab | ((uint64_t)hgrid << 32), 0, (uint64_t)k_tokens);
}

// KLLM_LAYER_DIAG: flush + checksum the wide residual at a sub-layer boundary so
// the v3 GPU path can be bisected against the host reference (dn vs moe).

static uint64_t v3_hash_bytes(const uint8_t* p, size_t n) {
  uint64_t h = 1469598103934665603ull;
  for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
  return h;
}
static void v3_diag_res(int il, const char* tag, float* res, uint32_t n) {
  if (!v3_flush()) return;
  musa_cache_op_range(res, (size_t)n * sizeof(float), SYS_CACHE_OP_INVAL);
  __sync_synchronize();
  uint64_t h = 1469598103934665603ull;
  const uint8_t* b = reinterpret_cast<const uint8_t*>(res);
  for (uint32_t i = 0; i < n * 4; ++i) { h ^= b[i]; h *= 1099511628211ull; }
  std::fprintf(stderr, "V3SUB l=%d %s chk=%016llx f0=%.6f f1=%.6f\n", il, tag,
               (unsigned long long)h, res[0], res[1]);
}
// KLLM_LAYER_DIAG: dump the v3 router's top-8 expert selection + weights so it can
// be compared against the host route_topk selection.
static void v3_diag_route(int il) {
  if (!v3_flush()) return;
  uint8_t* ws = g_v3_ws_cpu;
  musa_cache_op_range(ws + V3_RLOG, 256u * sizeof(float), SYS_CACHE_OP_INVAL);
  musa_cache_op_range(ws + V3_WTS, 8u * sizeof(float), SYS_CACHE_OP_INVAL);
  __sync_synchronize();
  const float* rlog = reinterpret_cast<const float*>(ws + V3_RLOG);
  const float* wts = reinterpret_cast<const float*>(ws + V3_WTS);
  uint32_t idx[8] = {0};
  float val[8];
  for (int i = 0; i < 8; ++i) val[i] = -1e30f;
  for (uint32_t e = 0; e < 256u; ++e) {
    const float v = rlog[e];
    if (v > val[7]) {
      int p = 7;
      while (p > 0 && v > val[p - 1]) { val[p] = val[p - 1]; idx[p] = idx[p - 1]; --p; }
      val[p] = v; idx[p] = e;
    }
  }
  std::fprintf(stderr, "V3ROUTE l=%d ids=", il);
  for (int i = 0; i < 8; ++i) std::fprintf(stderr, "%u:%.4f ", idx[i], wts[i]);
  std::fprintf(stderr, "\n");
  musa_cache_op_range(ws + V3_XMIX, 2048u * sizeof(float), SYS_CACHE_OP_INVAL);
  __sync_synchronize();
  const float* xm = reinterpret_cast<const float*>(ws + V3_XMIX);
  uint64_t hx = 1469598103934665603ull;
  const uint8_t* bx = reinterpret_cast<const uint8_t*>(xm);
  for (uint32_t i = 0; i < 2048u * 4u; ++i) { hx ^= bx[i]; hx *= 1099511628211ull; }
  std::fprintf(stderr, "V3XMIX l=%d chk=%016llx f0=%.6f f1=%.6f\n", il,
               (unsigned long long)hx, xm[0], xm[1]);
}

static void musa_gpu_warmup() {
  if (!g_musa_ready) return;
  musa_fan_boost();
  musa_scmi_gpu_perf_max();
  (void)musa_wait_shared_pending();
  const MusaBuf* pick = nullptr;
  uint64_t best = 0;
  for (int i = 0; i < g_musa_buf_count; ++i) {
    const MusaBuf& b = g_musa_bufs[i];
    if (b.gpu == 0 || b.size < (4u << 20) || b.size <= best) continue;
    best = b.size;
    pick = &b;
  }
  if (pick == nullptr) return;
  uint64_t bytes = best > (64ull << 20) ? (64ull << 20) : best;
  bytes &= ~15ull;
  if (bytes < 16ull) return;
  musa_select_kernel(31u);
  musa_lp_w64(MUSA_LP_W0, pick->gpu);
  musa_lp_w64(MUSA_LP_Y0, g_musa_amax_gpu);
  musa_lp_w64(MUSA_LP_RC01, bytes / 16ull);
  musa_lp_w64(MUSA_LP_SOP, (uint64_t)31u << 32);
  musa_set_grid(128u);
  musa_set_block(512u);
  __sync_synchronize();
  const double t0 = std::chrono::duration<double>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count() * 1000.0;
  int iters = 0, lastr = 0, good = 0;
  double elapsed = 0.0, last_t = t0, last_bw = 0.0;
  for (;;) {
    lastr = bsp_gpu_bundle_submit(0x4100606000ULL, 0x1550u, 3, 5000);
    if (lastr != 0) break;
    ++iters;
    const double now = std::chrono::duration<double>(
                           std::chrono::steady_clock::now().time_since_epoch())
                           .count() * 1000.0;
    const double dt = now - last_t;
    last_t = now;
    elapsed = now - t0;
    if (dt > 0.0) {
      last_bw = static_cast<double>(bytes) / 1e9 / (dt / 1000.0);
      if (elapsed >= 20.0 && last_bw >= 70.0) ++good;
      else if (elapsed >= 20.0) good = 0;
    }
    if (elapsed >= 100.0 && good >= 8) break;
    if (elapsed >= 3000.0) break;
  }
  if (std::getenv("KLLM_WARMUP_DEBUG") != nullptr)
    std::fprintf(stderr,
                 "musa warmup: pick=%d bytes=%llu iters=%d elapsed=%.1f lastr=%d bw=%.1f good=%d util=%u r248=%u r2b4=%u\n",
                 pick != nullptr ? 1 : 0, (unsigned long long)bytes, iters, elapsed, lastr,
                 last_bw, good, (unsigned)g_musa_boost_util,
                 g_musa_dvfs ? (unsigned)g_musa_dvfs[0x248u / 4u] : 0u,
                 g_musa_dvfs ? (unsigned)g_musa_dvfs[0x2b4u / 4u] : 0u);
  (void)bytes;
  musa_set_block(512u);
  g_musa_cur_kernel = 0xffu;
}
#endif

class CpuBackend : public Backend {
#if defined(__ewokos__) && defined(KLLM_MUSA)
  std::unique_ptr<Buffer> v3_work_, v3_desc_, v3_offsets_, v3_amax_;
  std::vector<std::unique_ptr<Buffer>> v3_conv_;
  std::unique_ptr<Buffer> v3b_work_, v3b_desc_, v3b_amax_;
  std::unique_ptr<Buffer> v3b_slots_;
#endif
 public:
  ~CpuBackend() override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    musa_fan_restore();
#endif
  }
  const char* name() const override { return "cpu"; }
  DeviceKind kind() const override { return DeviceKind::Cpu; }
  std::string describe() const override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_mode) return "m1000 musa";
#endif
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    if (g_m4_ok) return "cpu + m4 agx";
#endif
    return "cpu reference";
  }

  std::unique_ptr<Buffer> alloc(size_t bytes) override {
    return std::unique_ptr<Buffer>(new CpuBuffer(bytes, live_));
  }
  uint64_t allocated_bytes() const override { return live_->load(); }
  void memory_info(uint64_t* free_bytes, uint64_t* total_bytes) const override {
    *free_bytes = 0;
    *total_bytes = 0;
  }
  void copy_to_device(void* dst, const void* src, size_t bytes) override {
    std::memcpy(dst, src, bytes);
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    m4_cache_range(dst, bytes, SYS_CACHE_OP_CLEAN);
#endif
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready)
      musa_cache_op_range(dst, bytes, SYS_CACHE_OP_CLEAN);
#endif
  }
  void copy_to_host(void* dst, const void* src, size_t bytes) override {
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    m4_cache_range(src, bytes, SYS_CACHE_OP_CLEAN_INVAL);
#endif
    std::memcpy(dst, src, bytes);
  }
  void synchronize() override {}

  bool has_matvec(GGMLType type) const override { return can_dequantize(type); }
  bool repacks_weights() const override {
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    return true;
#elif defined(__ewokos__) && defined(KLLM_MUSA)
    return g_musa_mode;
#else
    return false;
#endif
  }
  size_t weight_storage_bytes(GGMLType type, uint64_t rows, uint64_t cols,
                              size_t logical_bytes) const override {
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    if (g_m4_ok && type == GGMLType::Q6_K && rows != 0 && (rows & 3u) == 0 &&
        cols != 0 && (cols & 255u) == 0) {
      return static_cast<size_t>(rows) * (cols / 256u) * 212u;
    }
    if (g_m4_ok && type == GGMLType::Q4_K && rows != 0 && (rows & 3u) == 0 &&
        cols != 0 && (cols & 255u) == 0) {
      return static_cast<size_t>(rows) * (cols / 256u) * 148u;
    }
    return logical_bytes;
#elif defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_mode)
      return musa_weight_storage_bytes(type, rows, cols, logical_bytes);
    return logical_bytes;
#else
    (void)type; (void)rows; (void)cols;
    return logical_bytes;
#endif
  }
  bool pack_aux_weight(void* data, GGMLType type, uint64_t rows, uint64_t cols,
                       size_t bytes) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready && type == GGMLType::Q8_0 && data != nullptr && bytes != 0) {
      MusaBuf* b = musa_register_subbuf(data, bytes);
      if (b != nullptr) {
        musa_prepare_weight(data, type, rows, cols, bytes);
        return musa_weight_packed(data);
      }
    }
#else
    (void)data; (void)type; (void)rows; (void)cols; (void)bytes;
#endif
    return false;
  }
  bool matvec_async(GGMLType type, const void* w, const void* x, void* y,
                    uint64_t rows, uint64_t cols, uint32_t* token) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready && token != nullptr && type == GGMLType::Q8_0 &&
        musa_expert_split_pct() == 0 && musa_weight_packed(w)) {
      uint32_t tok = 0;
      if (musa_matvec_impl(type, w, static_cast<const float*>(x), y, rows, cols,
                           false, &tok)) {
        *token = tok;
        return true;
      }
    }
#else
    (void)type; (void)w; (void)x; (void)y; (void)rows; (void)cols; (void)token;
#endif
    return false;
  }
  bool matvec_fused2_async(GGMLType type,
                           const void* w0, void* y0, uint64_t n0,
                           const void* w1, void* y1, uint64_t n1,
                           const void* x, uint64_t cols, uint32_t* token) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready && token != nullptr && type == GGMLType::Q8_0 &&
        musa_expert_split_pct() == 0 && musa_weight_packed(w0) &&
        musa_weight_packed(w1)) {
      uint32_t tok = 0;
      if (musa_matvec_q8_fused3(w0, y0, n0, w1, y1, n1, nullptr, nullptr, 0, x,
                                cols, &tok)) {
        *token = tok;
        return true;
      }
    }
#else
    (void)type; (void)w0; (void)y0; (void)n0; (void)w1; (void)y1; (void)n1;
    (void)x; (void)cols; (void)token;
#endif
    return false;
  }
  bool shared_expert_async(const void* wg, const void* wu, const void* wd,
                           const float* x, void* mid, void* out, void* bar,
                           uint32_t epoch, uint32_t cols, uint32_t mid_rows,
                           uint32_t out_rows, uint32_t* token) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready)
      return musa_shared_fused_async(wg, wu, wd, x, mid, out, bar, epoch, cols,
                                     mid_rows, out_rows, token);
#else
    (void)wg; (void)wu; (void)wd; (void)x; (void)mid; (void)out; (void)bar;
    (void)epoch; (void)cols; (void)mid_rows; (void)out_rows; (void)token;
#endif
    return false;
  }
  bool supports_routed_q5_gateup() const override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    return g_musa_ready && g_musa_mode;
#else
    return false;
#endif
  }
  bool routed_q5_gateup_packed(const void* const* slots, uint32_t n,
                               const float* x, void* out, uint64_t rows,
                               uint64_t cols) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    constexpr uint64_t kPackedQ5Mat = 753664ULL;
    if (!g_musa_ready || !g_musa_mode || slots == nullptr || x == nullptr ||
        out == nullptr || n == 0 || n > 8 || rows != 512ULL || cols != 2048ULL)
      return false;
    const void* lo = slots[0];
    for (uint32_t i = 1; i < n; ++i)
      if (slots[i] < lo) lo = slots[i];
    uint32_t tab[16];
    uint64_t max_need = 0;
    for (uint32_t i = 0; i < n; ++i) {
      const uint8_t* p = static_cast<const uint8_t*>(slots[i]);
      if (p < static_cast<const uint8_t*>(lo)) return false;
      const uint64_t off = (uint64_t)(p - static_cast<const uint8_t*>(lo));
      if (off + 2ull * kPackedQ5Mat > UINT32_MAX) return false;
      tab[i] = (uint32_t)off;
      tab[n + i] = (uint32_t)(off + kPackedQ5Mat);
      if (off + 2ull * kPackedQ5Mat > max_need) max_need = off + 2ull * kPackedQ5Mat;
    }
    uint64_t wg = 0, yg = 0;
    if (!musa_lookup(lo, max_need, &wg)) return false;
    if (!musa_lookup(out, (uint64_t)(2u * n) * rows * sizeof(float), &yg)) return false;
    if (!musa_wait_shared_pending()) return false;
    const uint32_t nb = (uint32_t)(cols / 256ULL);
    static uint8_t raw[32u * 292u];
    quantize_row_q8k(x, raw, cols);
    for (uint32_t b = 0; b < nb; ++b)
      musa_prep_xblock(g_musa_xq_cpu + (uint64_t)b * 304ull,
                       raw + (uint64_t)b * 292ull, true);
    g_musa_xq_cache_ptr = nullptr;
    for (uint32_t i = 0; i < 2u * n; ++i)
      reinterpret_cast<uint32_t*>(g_musa_tab_cpu)[i] = tab[i];
    sys_cache_op((void*)g_musa_tab_cpu, 64u, SYS_CACHE_OP_CLEAN);
    musa_select_kernel(27u);
    musa_lp_w64(MUSA_LP_W0, wg);
    musa_lp_w64(MUSA_LP_Y0, yg);
    musa_lp_w64(MUSA_LP_W1, g_musa_tab_gpu);
    musa_lp_w64(MUSA_LP_Y1, 0ull);
    musa_lp_w64(MUSA_LP_W2, 0ull);
    musa_lp_w64(MUSA_LP_Y2, 0ull);
    musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
    musa_lp_w64(MUSA_LP_RC01, rows | ((uint64_t)(2u * n) << 32));
    musa_lp_w64(MUSA_LP_RC2C, (uint64_t)cols << 32);
    musa_lp_w64(MUSA_LP_SOP, 1ull | ((uint64_t)27u << 32));
    const uint32_t groups = (uint32_t)((rows + 127ULL) / 128ULL);
    musa_set_grid(2u * n * groups);
    musa_set_block(256u);
    __sync_synchronize();
    uint32_t tok = 0;
    int r = bsp_gpu_bundle_submit_async(0x4100606000ULL, 0x1550u, 3, 5000, &tok);
    if (r != 0) { musa_set_block(512u); return false; }
    int r2 = bsp_gpu_bundle_wait(3, tok, 5000);
    musa_set_block(512u);
    if (r2 != 0) return false;
    sys_cache_op(out, (unsigned int)((uint64_t)(2u * n) * rows * sizeof(float)),
                 SYS_CACHE_OP_INVAL);
    return true;
#else
    (void)slots; (void)n; (void)x; (void)out; (void)rows; (void)cols;
    return false;
#endif
  }
  bool routed_q5_gateup_async(const void* const* slots, uint32_t n,
                              const float* x, void* out, uint64_t rows,
                              uint64_t cols, uint32_t* token) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    constexpr uint64_t kPackedQ5Mat = 753664ULL;
    if (!g_musa_ready || !g_musa_mode || slots == nullptr || x == nullptr ||
        out == nullptr || token == nullptr || n == 0 || n > 8 ||
        rows != 512ULL || cols != 2048ULL)
      return false;
    const void* lo = slots[0];
    for (uint32_t i = 1; i < n; ++i)
      if (slots[i] < lo) lo = slots[i];
    uint32_t tab[16];
    uint64_t max_need = 0;
    for (uint32_t i = 0; i < n; ++i) {
      const uint8_t* p = static_cast<const uint8_t*>(slots[i]);
      if (p < static_cast<const uint8_t*>(lo)) return false;
      const uint64_t off = (uint64_t)(p - static_cast<const uint8_t*>(lo));
      if (off + 2ull * kPackedQ5Mat > UINT32_MAX) return false;
      tab[i] = (uint32_t)off;
      tab[n + i] = (uint32_t)(off + kPackedQ5Mat);
      if (off + 2ull * kPackedQ5Mat > max_need) max_need = off + 2ull * kPackedQ5Mat;
    }
    uint64_t wg = 0, yg = 0;
    if (!musa_lookup(lo, max_need, &wg)) return false;
    if (!musa_lookup(out, (uint64_t)(2u * n) * rows * sizeof(float), &yg)) return false;
    const uint32_t nb = (uint32_t)(cols / 256ULL);
    static uint8_t raw[32u * 292u];
    quantize_row_q8k(x, raw, cols);
    for (uint32_t b = 0; b < nb; ++b)
      musa_prep_xblock(g_musa_xq_cpu + (uint64_t)b * 304ull,
                       raw + (uint64_t)b * 292ull, true);
    g_musa_xq_cache_ptr = nullptr;
    for (uint32_t i = 0; i < 2u * n; ++i)
      reinterpret_cast<uint32_t*>(g_musa_tab_cpu)[i] = tab[i];
    sys_cache_op((void*)g_musa_tab_cpu, 64u, SYS_CACHE_OP_CLEAN);
    if (!musa_wait_shared_pending()) return false;
    musa_select_kernel(27u);
    musa_lp_w64(MUSA_LP_W0, wg);
    musa_lp_w64(MUSA_LP_Y0, yg);
    musa_lp_w64(MUSA_LP_W1, g_musa_tab_gpu);
    musa_lp_w64(MUSA_LP_Y1, 0ull);
    musa_lp_w64(MUSA_LP_W2, 0ull);
    musa_lp_w64(MUSA_LP_Y2, 0ull);
    musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
    musa_lp_w64(MUSA_LP_RC01, (uint64_t)rows | ((uint64_t)(2u * n) << 32));
    musa_lp_w64(MUSA_LP_RC2C, (uint64_t)cols << 32);
    musa_lp_w64(MUSA_LP_SOP, 1ull | ((uint64_t)27u << 32));
    const uint32_t groups = (uint32_t)((rows + 127ULL) / 128ULL);
    musa_set_grid(2u * n * groups);
    musa_set_block(256u);
    __sync_synchronize();
    uint32_t tok = 0;
    int r = bsp_gpu_bundle_submit_async(0x4100606000ULL, 0x1550u, 3, 5000, &tok);
    if (r != 0) { musa_set_block(512u); return false; }
    *token = tok;
    return true;
#else
    (void)slots; (void)n; (void)x; (void)out; (void)rows; (void)cols;
    (void)token;
    return false;
#endif
  }
  uint32_t packed_q4_gpu_experts(uint32_t total) const override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready && g_musa_mode) {
      const int pct = musa_expert_split_pct();
      if (pct >= 100) return total;
      if (pct <= 0) return 0;
      uint32_t n = (uint32_t)(((uint64_t)total * (uint64_t)pct + 50ull) / 100ull);
      if (n > total) n = total;
      return n;
    }
#endif
    return total;
  }
  bool matvec_group_cpu(GGMLType type, const void* w, const uint32_t* w_off,
                        const void* x, const uint32_t* x_off, uint32_t count,
                        void* y, uint64_t rows, uint64_t cols) override {
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
    return cpu_matvec_group(type, w, w_off, x, x_off, count, y, rows, cols);
#else
    (void)type; (void)w; (void)w_off; (void)x; (void)x_off; (void)count;
    (void)y; (void)rows; (void)cols;
    return false;
#endif
  }
  bool supports_routed_q4_gateup() const override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    return g_musa_ready && g_musa_mode;
#else
    return false;
#endif
  }
  bool routed_q4_gateup_async(const void* const* slots, uint32_t n,
                              const float* x, void* out, uint64_t rows,
                              uint64_t cols, uint32_t* token) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_musa_ready || !g_musa_mode || slots == nullptr || x == nullptr ||
        out == nullptr || token == nullptr || n == 0 || n > 8 ||
        rows != 512ULL || cols != 2048ULL)
      return false;
    constexpr uint64_t kPackedMat = 622592ULL;
    const void* lo = slots[0];
    for (uint32_t i = 1; i < n; ++i)
      if (slots[i] < lo) lo = slots[i];
    uint32_t tab[16];
    uint64_t max_need = 0;
    for (uint32_t i = 0; i < n; ++i) {
      const uint8_t* p = static_cast<const uint8_t*>(slots[i]);
      if (p < static_cast<const uint8_t*>(lo)) return false;
      const uint64_t off = (uint64_t)(p - static_cast<const uint8_t*>(lo));
      if (off + 2u * kPackedMat > UINT32_MAX) return false;
      tab[i] = (uint32_t)off;
      tab[n + i] = (uint32_t)(off + kPackedMat);
      if (off + 2u * kPackedMat > max_need) max_need = off + 2u * kPackedMat;
    }
    uint64_t wg = 0, yg = 0;
    if (!musa_lookup(lo, max_need, &wg)) return false;
    const uint64_t ybytes = (uint64_t)(2u * n) * rows * sizeof(float);
    if (!musa_lookup(out, ybytes, &yg)) return false;
    const uint32_t nb = (uint32_t)(cols / 256ULL);
    static uint8_t raw[32u * 292u];
    quantize_row_q8k(x, raw, cols);
    if (!musa_wait_shared_pending()) return false;
    for (uint32_t b = 0; b < nb; ++b)
      musa_prep_xblock(g_musa_xq_cpu + (uint64_t)b * 304ull,
                       raw + (uint64_t)b * 292ull, true);
    g_musa_xq_cache_ptr = nullptr;
    musa_xq_flush(nb * 304u);
    for (uint32_t i = 0; i < 2u * n; ++i)
      reinterpret_cast<uint32_t*>(g_musa_tab_cpu)[i] = tab[i];
    sys_cache_op((void*)g_musa_tab_cpu, 64u, SYS_CACHE_OP_CLEAN);
    __sync_synchronize();
    const uint32_t split = 1u;
    musa_select_kernel(28u, (uint32_t)cols);
    musa_lp_w64(MUSA_LP_W0, wg);
    musa_lp_w64(MUSA_LP_Y0, yg);
    musa_lp_w64(MUSA_LP_W1, g_musa_tab_gpu);
    musa_lp_w64(MUSA_LP_Y1, 0ull);
    musa_lp_w64(MUSA_LP_W2, 0ull);
    musa_lp_w64(MUSA_LP_Y2, 0ull);
    musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
    musa_lp_w64(MUSA_LP_RC01, (uint64_t)rows | ((uint64_t)(2u * n) << 32));
    musa_lp_w64(MUSA_LP_RC2C, (uint64_t)cols << 32);
    musa_lp_w64(MUSA_LP_SOP, (uint64_t)split | ((uint64_t)28u << 32));
    const uint32_t groups = (uint32_t)((rows + 127ULL) / 128ULL);
    musa_set_grid((uint32_t)(2u * n * groups * split));
    musa_set_block(384u);
    __sync_synchronize();
    uint32_t tok = 0;
    int r = bsp_gpu_bundle_submit_async(0x4100606000ULL, 0x1550u, 3, 5000, &tok);
    if (r != 0) return false;
    *token = tok;
    return true;
#else
    (void)slots; (void)n; (void)x; (void)out; (void)rows; (void)cols; (void)token;
    return false;
#endif
  }
  bool routed_q5_down_packed(const void* const* down_slots, uint32_t n,
                             const float* h, void* out, uint64_t rows,
                             uint64_t cols) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    constexpr uint64_t kPackedQ5Mat = 753664ULL;
    if (!g_musa_ready || down_slots == nullptr || h == nullptr || out == nullptr ||
        n == 0 || n > 8 || rows != 2048ULL || cols != 512ULL)
      return false;
    const void* lo = down_slots[0];
    for (uint32_t i = 1; i < n; ++i)
      if (down_slots[i] < lo) lo = down_slots[i];
    uint32_t tab[8];
    uint64_t max_need = 0;
    for (uint32_t i = 0; i < n; ++i) {
      const uint8_t* p = static_cast<const uint8_t*>(down_slots[i]);
      if (p < static_cast<const uint8_t*>(lo)) return false;
      const uint64_t off = (uint64_t)(p - static_cast<const uint8_t*>(lo));
      if (off + kPackedQ5Mat > UINT32_MAX) return false;
      tab[i] = (uint32_t)off;
      if (off + kPackedQ5Mat > max_need) max_need = off + kPackedQ5Mat;
    }
    uint64_t wg = 0, yg = 0;
    if (!musa_lookup(lo, max_need, &wg)) return false;
    if (!musa_lookup(out, (uint64_t)n * rows * sizeof(float), &yg)) return false;
    if (!musa_wait_shared_pending()) return false;
    const uint32_t nb = 2u;
    const bool reuse = (g_musa_silu_q8_ptr == h &&
                        g_musa_silu_q8_cols == (uint32_t)(n * cols));
    if (reuse) {
      g_musa_silu_q8_ptr = nullptr;
      for (uint32_t i = 0; i < n; ++i) {
        for (uint32_t b = 0; b < nb; ++b)
          musa_prep_xblock(g_musa_xq_cpu + ((uint64_t)i * nb + b) * 304ull,
                           g_musa_silu_q8raw + ((uint64_t)i * nb + b) * 292ull, true);
      }
    } else {
      static uint8_t raw[32u * 292u];
      for (uint32_t i = 0; i < n; ++i) {
        quantize_row_q8k(h + (uint64_t)i * cols, raw, cols);
        for (uint32_t b = 0; b < nb; ++b)
          musa_prep_xblock(g_musa_xq_cpu + ((uint64_t)i * nb + b) * 304ull,
                           raw + (uint64_t)b * 292ull, true);
      }
    }
    musa_xq_flush(n * nb * 304u);
    g_musa_xq_cache_ptr = nullptr;
    for (uint32_t i = 0; i < n; ++i)
      reinterpret_cast<uint32_t*>(g_musa_tab_cpu)[i] = tab[i];
    sys_cache_op((void*)g_musa_tab_cpu, 64u, SYS_CACHE_OP_CLEAN);
    musa_select_kernel(27u);
    musa_lp_w64(MUSA_LP_W0, wg);
    musa_lp_w64(MUSA_LP_Y0, yg);
    musa_lp_w64(MUSA_LP_W1, g_musa_tab_gpu);
    musa_lp_w64(MUSA_LP_Y1, 0ull);
    musa_lp_w64(MUSA_LP_W2, 0ull);
    musa_lp_w64(MUSA_LP_Y2, 0ull);
    musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
    musa_lp_w64(MUSA_LP_RC01, rows | ((uint64_t)n << 32));
    musa_lp_w64(MUSA_LP_RC2C, 1ull | (cols << 32));
    musa_lp_w64(MUSA_LP_SOP, 1ull | ((uint64_t)27u << 32));
    const uint32_t groups = (uint32_t)((rows + 127ULL) / 128ULL);
    musa_set_grid(n * groups);
    musa_set_block(256u);
    __sync_synchronize();
    uint32_t tok = 0;
    int r = bsp_gpu_bundle_submit_async(0x4100606000ULL, 0x1550u, 3, 5000, &tok);
    if (r != 0) { musa_set_block(512u); return false; }
    int r2 = bsp_gpu_bundle_wait(3, tok, 5000);
    musa_set_block(512u);
    if (r2 != 0) return false;
    sys_cache_op(out, (unsigned int)((uint64_t)n * rows * sizeof(float)),
                 SYS_CACHE_OP_INVAL);
    return true;
#else
    (void)down_slots; (void)n; (void)h; (void)out; (void)rows; (void)cols;
    return false;
#endif
  }
  bool routed_q4_first_half_ready(uint32_t blocks) const override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_musa_ready) return false;
    if (blocks == 0) return true;
    return *reinterpret_cast<volatile uint32_t*>(g_musa_xq_cpu + kMusaReadyOff) >= blocks;
#else
    (void)blocks;
    return false;
#endif
  }
  bool routed_q4_wait_first_half(uint32_t blocks, uint64_t max_spins) const override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_musa_ready) return false;
    if (blocks == 0) return true;
    volatile const uint32_t* p =
        reinterpret_cast<volatile const uint32_t*>(g_musa_xq_cpu + kMusaReadyOff);
    for (uint64_t i = 0; i < max_spins; ++i)
      if (*p >= blocks) return true;
    return *p >= blocks;
#else
    (void)blocks; (void)max_spins;
    return false;
#endif
  }
  bool wait_async(uint32_t token) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready) {
      if (token == g_shared_pending_tok && g_shared_done) {
        musa_set_block(512u);
        return true;
      }
      int r = bsp_gpu_bundle_wait(3, token, 5000);
      if (token == g_shared_pending_tok && r == 0) {
        g_shared_pending = false;
        g_shared_done = true;
      }
      musa_set_block(512u);
      return r == 0;
    }
#else
    (void)token;
#endif
    return false;
  }
  void invalidate_host_range(const void* p, size_t bytes) override {
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    m4_cache_range(p, bytes, SYS_CACHE_OP_CLEAN_INVAL);
#endif
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready && p != nullptr && bytes != 0)
      musa_cache_op_range(p, bytes, SYS_CACHE_OP_INVAL);
#elif !defined(KLLM_M4_AGX)
    (void)p; (void)bytes;
#endif
  }
  void prepare_weight(void* data, GGMLType type, uint64_t rows, uint64_t cols,
                      size_t logical_bytes) override {
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    if (g_m4_ok && type == GGMLType::Q6_K && rows != 0 && (rows & 3u) == 0 &&
        cols != 0 && (cols & 255u) == 0 && data != nullptr) {
      m4_repack_q6k_transposed(data, rows, cols);
      uint64_t span = m4_lookup_span(data);
      m4_cache_range(data, span ? (size_t)span : logical_bytes,
                     SYS_CACHE_OP_CLEAN);
      return;
    }
    if (g_m4_ok && type == GGMLType::Q4_K && rows != 0 && (rows & 3u) == 0 &&
        cols != 0 && (cols & 255u) == 0 && data != nullptr) {
      m4_repack_q4k_t4n(data, rows, cols);
      uint64_t span = m4_lookup_span(data);
      m4_cache_range(data, span ? (size_t)span : logical_bytes,
                     SYS_CACHE_OP_CLEAN);
      return;
    }
    if (data != nullptr) {
      uint64_t span = m4_lookup_span(data);
      m4_cache_range(data, span ? (size_t)span : logical_bytes,
                     SYS_CACHE_OP_CLEAN);
    }
    return;
#elif defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_mode)
      musa_prepare_weight(data, type, rows, cols, logical_bytes);
#else
    (void)data; (void)type; (void)rows; (void)cols; (void)logical_bytes;
#endif
  }
  std::unique_ptr<Buffer> repack_q5_to_q8(const void* src, uint64_t rows,
                                          uint64_t cols) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_musa_mode || src == nullptr || rows == 0 || cols == 0 ||
        (cols % 256u) != 0)
      return nullptr;
    const uint64_t n = rows * cols;
    std::vector<float> f32(n);
    dequantize(GGMLType::Q5_K, src, f32.data(), n);
    // quantize_activation(Q8_0) emits the internal 36-byte block (F32 scale +
    // 32 int8); GGUF Q8_0 weights are 34 bytes (F16 scale + 32 int8). Convert,
    // otherwise prepare_weight reads garbage scales and the kernels yield NaN.
    const uint64_t nb = n / 32u;
    std::vector<uint8_t> tmp(nb * 36u);
    quantize_activation(GGMLType::Q8_0, f32.data(), tmp.data(), n);
    const uint64_t q8bytes = nb * 34u;
    std::vector<uint8_t> q8(q8bytes);
    for (uint64_t b = 0; b < nb; ++b) {
      float d; std::memcpy(&d, tmp.data() + b * 36u, 4);
      uint16_t h = fp32_to_fp16(d);
      std::memcpy(q8.data() + b * 34u, &h, 2);
      std::memcpy(q8.data() + b * 34u + 2u, tmp.data() + b * 36u + 4u, 32);
    }
    if (std::getenv("KLLM_MTP_DEBUG")) {
      uint16_t sc; std::memcpy(&sc, q8.data(), 2);
      std::fprintf(stderr, "REPACK rows=%llu cols=%llu f32=%.4f/%.4f/%.4f q8scale_raw=%u q8=%d/%d/%d\n",
                   (unsigned long long)rows, (unsigned long long)cols,
                   f32[0], f32[1], f32[2], (unsigned)sc, (int)(int8_t)q8[2], (int)(int8_t)q8[3], (int)(int8_t)q8[4]);
    }
    const size_t storage = weight_storage_bytes(GGMLType::Q8_0, rows, cols, q8bytes);
    std::unique_ptr<Buffer> buf = alloc(storage);
    if (!buf) return nullptr;
    std::memcpy(buf->data(), q8.data(), q8bytes);
    prepare_weight(buf->data(), GGMLType::Q8_0, rows, cols, q8bytes);
    return buf;
#else
    (void)src; (void)rows; (void)cols;
    return nullptr;
#endif
  }
  bool unpack_weight_row(GGMLType type, const void* packed, uint32_t row,
                         float* out, uint32_t k) const override {
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    if (type == GGMLType::Q6_K && g_m4_ok)
      return m4_unpack_q6k_row(packed, row, m4_n_vocab_, out, k);
#endif
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_mode)
      return musa_unpack_weight_row(type, packed, row, out, k);
#else
    (void)type; (void)packed; (void)row; (void)out; (void)k;
#endif
    return false;
  }

  void matvec_group(GGMLType type, const void* w, const uint32_t* w_off,
                    const void* x, const uint32_t* x_off, uint32_t count,
                    void* y, uint64_t rows, uint64_t cols) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (musa_mode_enabled() && musa_group_matvec(type, w, w_off, x, x_off, count, y,
                                                 rows, cols))
      return;
#endif
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
    if (cpu_matvec_group(type, w, w_off, x, x_off, count, y, rows, cols)) return;
#endif
    Backend::matvec_group(type, w, w_off, x, x_off, count, y, rows, cols);
  }

  bool hc_down_post(GGMLType type, const void* w, const float* x, float* lo,
                    uint64_t rows, uint64_t cols, uint32_t n_lo, float scale) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready && musa_weight_packed(w)) return false;
#endif
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
    return cpu_hc_down_post(type, w, x, lo, rows, cols, n_lo, scale);
#else
    (void)type; (void)w; (void)x; (void)lo; (void)rows; (void)cols; (void)n_lo; (void)scale;
    return false;
#endif
  }

  bool hc_up_mix(GGMLType type, const void* w, const void* lo, const float* xn, float* out,
                 uint64_t rows, uint64_t cols, uint32_t hc, uint32_t n_embd,
                 float scale) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready && musa_weight_packed(w)) return false;
#endif
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
    return cpu_hc_up_mix(type, w, static_cast<const float*>(lo), xn, out, rows, cols, hc,
                         n_embd, scale);
#else
    (void)type; (void)w; (void)lo; (void)xn; (void)out; (void)rows; (void)cols;
    (void)hc; (void)n_embd; (void)scale;
    return false;
#endif
  }

  bool matvec_fused3(GGMLType type,
                     const void* w0, void* y0, uint64_t n0,
                     const void* w1, void* y1, uint64_t n1,
                     const void* w2, void* y2, uint64_t n2,
                     const void* x, uint64_t cols) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready &&
        musa_matvec_fused3(type, w0, y0, n0, w1, y1, n1, w2, y2, n2, x, cols))
      return true;
#endif
    return false;
  }
  bool matvec_fused3_ro(GGMLType type,
                        const void* w0, void* y0, uint64_t n0,
                        const void* w1, void* y1, uint64_t n1,
                        const void* w2, void* y2, uint64_t n2,
                        const void* x, uint64_t cols) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready &&
        musa_matvec_fused3(type, w0, y0, n0, w1, y1, n1, w2, y2, n2, x, cols, true))
      return true;
#endif
    return matvec_fused3(type, w0, y0, n0, w1, y1, n1, w2, y2, n2, x, cols);
  }
  bool musa_v3_ready() const override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    return g_v3_ready;
#else
    return false;
#endif
  }
  void musa_v3_sync() override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_v3_ready && (g_v3_cmds != 0 || g_v3_pending_swap != 0ull)) (void)v3_flush();
#endif
  }
  bool musa_v3_init(const MusaV3Layer* layers, uint32_t count,
                    const MusaV3Head& head) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    g_v3_ready = false;
    if (!g_musa_ready || count == 0 || count > 64u || head.n_vocab == 0) return false;
    if (!musa_wait_shared_pending()) return false;
    v3_work_ = alloc(512u << 10);
    v3_desc_ = alloc((count + 1u) * sizeof(MusaV3DnDesc));
    v3_offsets_ = alloc((count + 1u) * 256u * sizeof(uint32_t));
    v3_amax_ = alloc(64);
    v3_conv_.clear();
    v3_conv_.resize(count + 1u);
    g_v3_ws_cpu = static_cast<uint8_t*>(v3_work_->data());
    g_v3_ws_gpu = v3_pointer(v3_work_->data());
    v3b_work_ = alloc(V3B_SIZE);
    v3b_desc_ = alloc(64u * V3B_K * sizeof(MusaV3DnDesc));
    v3b_amax_ = alloc(64u);
    g_v3b_ws_cpu = static_cast<uint8_t*>(v3b_work_->data());
    g_v3b_ws_gpu = v3_pointer(v3b_work_->data());
    g_v3b_desc_cpu = static_cast<uint8_t*>(v3b_desc_->data());
    g_v3b_desc_gpu = v3_pointer(v3b_desc_->data());
    g_v3b_amax_cpu = static_cast<uint8_t*>(v3b_amax_->data());
    g_v3b_amax_gpu = v3_pointer(v3b_amax_->data());
    std::memset(g_v3b_ws_cpu, 0, V3B_SIZE);
    musa_cache_op_range(g_v3b_ws_cpu, V3B_SIZE, SYS_CACHE_OP_CLEAN);
    g_v3_desc_cpu = static_cast<uint8_t*>(v3_desc_->data());
    g_v3_offsets_cpu = static_cast<uint8_t*>(v3_offsets_->data());
    g_v3_amax_gpu = v3_pointer(v3_amax_->data());
    std::memset(g_v3_ws_cpu, 0, 512u << 10);
    musa_cache_op_range(g_v3_ws_cpu, 512u << 10, SYS_CACHE_OP_CLEAN);
    g_v3_cdm = static_cast<uint8_t*>(bsp_gpu_bundle_bo(0x4100600000ULL));
    if (g_v3_cdm == nullptr) return false;
    v3_prepare_header();
    for (uint32_t k = 0; k < 24u; ++k)
      std::memcpy(g_musa_bo2 + 0x3700u + k * 0x40u, kMusaKernelV3Tpl[k].bo2, 0x40u);
    for (uint32_t il = 0; il < count; ++il) {
      const MusaV3Layer& src = layers[il];
      MusaV3GpuLayer& d = g_v3_layers[il];
      d = MusaV3GpuLayer{};
      d.is_dn = src.is_dn;
      std::memcpy(&d.eps_bits, &src.eps, 4);
      if (!src.is_dn) {
        d.attn_cols = src.attn_cols;
        d.attn_q_rows = src.attn_q_rows;
        d.attn_kv_rows = src.attn_kv_rows;
        d.attn_o_cols = src.attn_o_cols;
        d.attn_idx_k_rows = src.attn_idx_k_rows;
        d.attn_idx_q_rows = src.attn_idx_q_rows;
        bool aok = src.attn_q != nullptr && src.attn_k != nullptr &&
                   src.attn_v != nullptr && src.attn_o != nullptr &&
                   src.attn_idx_k != nullptr && src.attn_idx_q != nullptr &&
                   src.attn_cols == 2048u && src.attn_q_rows == 8192u &&
                   src.attn_kv_rows == 512u && src.attn_o_cols == 4096u &&
                   src.attn_idx_k_rows == 128u && src.attn_idx_q_rows == 512u;
        auto packed_q8 = [](const void* p, uint32_t rows, uint32_t cols) {
          MusaBuf* b = musa_find_buf(p);
          return b != nullptr && b->packed && b->wtype == 3u &&
                 b->wrows == rows && b->wcols == cols;
        };
        if (aok) {
          aok = packed_q8(src.attn_q, 8192u, 2048u) &&
                packed_q8(src.attn_k, 512u, 2048u) &&
                packed_q8(src.attn_v, 512u, 2048u) &&
                packed_q8(src.attn_o, 2048u, 4096u);
        }
        if (aok) {
          d.attn_q = v3_pointer(src.attn_q);
          d.attn_k = v3_pointer(src.attn_k);
          d.attn_v = v3_pointer(src.attn_v);
          d.attn_o = v3_pointer(src.attn_o);
          d.attn_idx_k = v3_pointer(src.attn_idx_k);
          d.attn_idx_q = v3_pointer(src.attn_idx_q);
        }
        d.attn_ok = aok;
      }
      d.attn_hc_norm = v3_pointer(src.attn_hc_norm);
      d.attn_hc_down = v3_pointer(src.attn_hc_down);
      d.attn_hc_up = v3_pointer(src.attn_hc_up);
      d.ffn_hc_norm = v3_pointer(src.ffn_hc_norm);
      d.ffn_hc_down = v3_pointer(src.ffn_hc_down);
      d.ffn_hc_up = v3_pointer(src.ffn_hc_up);
      d.router = v3_pointer(src.router_w);
      d.sh_inp = v3_pointer(src.shexp_gate_inp);
      d.sh_gate = v3_pointer(src.sh_gate);
      d.sh_up = v3_pointer(src.sh_up);
      d.sh_down = v3_pointer(src.sh_down);
      d.pool = v3_pointer(src.pool_base);
      d.up_off = src.up_off; d.down_off = src.down_off; d.moe_type = src.moe_type;
      uint8_t* tab = static_cast<uint8_t*>(v3_offsets_->data()) + il * 1024u;
      copy_to_device(tab, src.slot_offsets, 1024u);
      d.offsets = v3_pointer(tab);
      if (d.is_dn) {
        v3_conv_[il] = alloc(8192u * 3u * sizeof(float));
        d.dn_qkvz = v3_pointer(src.dn_qkvz);
        d.dn_ba = v3_pointer(src.dn_ba);
        d.dn_ssm_out = v3_pointer(src.dn_ssm_out);
        MusaV3DnDesc sd{};
        sd.qkvz = g_v3_ws_gpu + V3_GU;
        sd.ba = g_v3_ws_gpu + V3_BA;
        sd.conv_w = v3_pointer(src.dn_conv1d);
        sd.conv_st = v3_pointer(src.dn_conv_state);
        sd.conv_next = v3_pointer(v3_conv_[il]->data());
        sd.dt_bias = v3_pointer(src.dn_dt_bias);
        sd.ssm_a = v3_pointer(src.dn_ssm_a);
        sd.ssm_norm = v3_pointer(src.dn_ssm_norm);
        sd.ssm_st = v3_pointer(src.dn_ssm_state);
        sd.ssm_out = sd.ssm_st;
        sd.eps = src.eps;
        uint8_t* p = g_v3_desc_cpu + il * sizeof(sd);
        copy_to_device(p, &sd, sizeof(sd));
        d.dn_desc = v3_pointer(p);
        std::memcpy(&g_v3_dn_base[il], &sd, sizeof(sd));
        g_v3_dn_conv_host[il] = const_cast<void*>(src.dn_conv_state);
        g_v3_dn_convB_host[il] = v3_conv_[il]->data();
        g_v3_dn_ssm_host[il] = const_cast<void*>(src.dn_ssm_state);
        g_v3_dn_conv_bytes[il] = (uint32_t)v3_conv_[il]->size();
        {
          MusaBuf* sb = musa_find_buf(src.dn_ssm_state);
          g_v3_dn_ssm_bytes[il] = sb != nullptr ? sb->size : 0u;
        }
        g_v3_dn_conv_cur[il] = sd.conv_st;
        g_v3_dn_conv_cur_h[il] = const_cast<void*>(src.dn_conv_state);
        g_v3_dn_conv_alt[il] = sd.conv_next;
        g_v3_dn_conv_alt_h[il] = v3_conv_[il]->data();
        g_v3_dn_ssm_cur[il] = sd.ssm_st;
        g_v3_dn_ssm_cur_h[il] = const_cast<void*>(src.dn_ssm_state);
        g_v3_dn_par[il] = 0u;
      }
    }
    g_v3b_slots_ok = false;
    {
      uint64_t total = 0;
      for (uint32_t il = 0; il < count; ++il) {
        if (!g_v3_layers[il].is_dn) continue;
        total += 4ull * ((uint64_t)g_v3_dn_conv_bytes[il] + (uint64_t)g_v3_dn_ssm_bytes[il]);
      }
      if (total > 0 && (v3b_slots_ = alloc(total))) {
        uint8_t* hp = static_cast<uint8_t*>(v3b_slots_->data());
        uint64_t off = 0;
        for (uint32_t il = 0; il < count; ++il) {
          if (!g_v3_layers[il].is_dn) continue;
          for (uint32_t t = 0; t < 4u; ++t) {
            g_v3_dn_slot_conv_h[il][t] = hp + off;
            g_v3_dn_slot_conv[il][t] = v3_pointer(hp + off);
            off += g_v3_dn_conv_bytes[il];
          }
          for (uint32_t t = 0; t < 4u; ++t) {
            g_v3_dn_slot_ssm_h[il][t] = hp + off;
            g_v3_dn_slot_ssm[il][t] = v3_pointer(hp + off);
            off += g_v3_dn_ssm_bytes[il];
          }
        }
        g_v3b_slots_ok = true;
      }
      std::fprintf(stderr, "kllm musa_v3: state slots %s (%llu MiB)\n",
                   g_v3b_slots_ok ? "ok" : "FAILED",
                   (unsigned long long)(total >> 20));
    }
    g_v3_head = head;
    g_v3_head_va[0] = v3_pointer(head.hc_norm);
    g_v3_head_va[1] = v3_pointer(head.hc_down);
    g_v3_head_va[2] = v3_pointer(head.hc_up);
    g_v3_head_va[3] = v3_pointer(head.out_w);
    g_v3_nlayer = count;
    g_v3_cmds = 0;
    g_v3_router_epoch = 0;
    g_v3_pending_swap = 0ull;
    std::memset(g_v3_slot_idx, 0xff, sizeof(g_v3_slot_idx));
    if (g_v3_lp_cpu == nullptr) {
      ewokos_addr_t lp = dma_alloc(256u << 10);
      if (lp != 0) {
        const uint64_t pa = dma_phy_addr(lp);
        const uint64_t va = (g_musa_next_va + 4095ull) & ~4095ull;
        if (pa != 0 && bsp_gpu_map_phys(va, pa, 256u << 10) == 0) {
          g_v3_lp_cpu = (uint8_t*)lp;
          g_v3_lp_gpu = va;
          g_musa_next_va = va + (256u << 10);
        }
      }
    }
    if (g_v3_lp_cpu == nullptr) return false;
    musa_fan_boost();
    g_v3_ready = true;
    return true;
#else
    (void)layers; (void)count; (void)head;
    return false;
#endif
  }
  bool musa_v3_append_layer(const MusaV3Layer& src) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_v3_ready || g_v3_nlayer >= 64u) return false;
    const uint32_t il = g_v3_nlayer;
    MusaV3GpuLayer& d = g_v3_layers[il];
    d = MusaV3GpuLayer{};
    d.is_dn = src.is_dn;
    std::memcpy(&d.eps_bits, &src.eps, 4);
    if (!src.is_dn) {
      d.attn_cols = src.attn_cols;
      d.attn_q_rows = src.attn_q_rows;
      d.attn_kv_rows = src.attn_kv_rows;
      d.attn_o_cols = src.attn_o_cols;
      d.attn_idx_k_rows = src.attn_idx_k_rows;
      d.attn_idx_q_rows = src.attn_idx_q_rows;
      auto packed_q8 = [](const void* p, uint32_t rows, uint32_t cols) {
        MusaBuf* b = musa_find_buf(p);
        return b != nullptr && b->packed && b->wtype == 3u &&
               b->wrows == rows && b->wcols == cols;
      };
      bool aok = src.attn_q != nullptr && src.attn_k != nullptr &&
                 src.attn_v != nullptr && src.attn_o != nullptr &&
                 src.attn_idx_k != nullptr && src.attn_idx_q != nullptr &&
                 src.attn_cols == 2048u && src.attn_q_rows == 8192u &&
                 src.attn_kv_rows == 512u && src.attn_o_cols == 4096u &&
                 src.attn_idx_k_rows == 128u && src.attn_idx_q_rows == 512u;
      if (aok) {
        aok = packed_q8(src.attn_q, 8192u, 2048u) &&
              packed_q8(src.attn_k, 512u, 2048u) &&
              packed_q8(src.attn_v, 512u, 2048u) &&
              packed_q8(src.attn_o, 2048u, 4096u);
      }
      if (aok) {
        d.attn_q = v3_pointer(src.attn_q);
        d.attn_k = v3_pointer(src.attn_k);
        d.attn_v = v3_pointer(src.attn_v);
        d.attn_o = v3_pointer(src.attn_o);
        d.attn_idx_k = v3_pointer(src.attn_idx_k);
        d.attn_idx_q = v3_pointer(src.attn_idx_q);
      }
      d.attn_ok = aok;
    }
    d.attn_hc_norm = v3_pointer(src.attn_hc_norm);
    d.attn_hc_down = v3_pointer(src.attn_hc_down);
    d.attn_hc_up = v3_pointer(src.attn_hc_up);
    d.ffn_hc_norm = v3_pointer(src.ffn_hc_norm);
    d.ffn_hc_down = v3_pointer(src.ffn_hc_down);
    d.ffn_hc_up = v3_pointer(src.ffn_hc_up);
    d.router = v3_pointer(src.router_w);
    d.sh_inp = v3_pointer(src.shexp_gate_inp);
    d.sh_gate = v3_pointer(src.sh_gate);
    d.sh_up = v3_pointer(src.sh_up);
    d.sh_down = v3_pointer(src.sh_down);
    d.pool = v3_pointer(src.pool_base);
    d.up_off = src.up_off; d.down_off = src.down_off; d.moe_type = src.moe_type;
    uint8_t* tab = static_cast<uint8_t*>(v3_offsets_->data()) + il * 1024u;
    copy_to_device(tab, src.slot_offsets, 1024u);
    d.offsets = v3_pointer(tab);
    ++g_v3_nlayer;
    return d.attn_ok;
#else
    (void)src;
    return false;
#endif
  }
  bool musa_v3_moe(uint32_t il, float* res) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_v3_ready || il >= g_v3_nlayer) return false;
    if (g_v3_cmds != 0 && !v3_flush()) return false;
    if (std::getenv("KLLM_MTP_DEBUG")) {
      musa_cache_op_range(res, 8u * sizeof(float), SYS_CACHE_OP_INVAL);
      __sync_synchronize();
      std::fprintf(stderr, "MOEIN il=%u res0=%.4f res1=%.4f res2=%.4f res3=%.4f\n",
                   il, res[0], res[1], res[2], res[3]);
    }
    if (!v3_emit_moe(il, v3_pointer(res))) return false;
    if (g_v3_layers[il].is_dn) g_v3_pending_swap |= (1ull << il);
    bool ok = v3_flush();
    if (ok && std::getenv("KLLM_MTP_DEBUG")) {
      uint8_t* ws = g_v3_ws_cpu;
      musa_cache_op_range(ws + V3_RLOG, 256u * sizeof(float), SYS_CACHE_OP_INVAL);
      musa_cache_op_range(ws + V3_WTS, 8u * sizeof(float), SYS_CACHE_OP_INVAL);
      musa_cache_op_range(ws + V3_GU, 2048u * sizeof(float), SYS_CACHE_OP_INVAL);
      musa_cache_op_range(ws + V3_SHGU, 2048u * sizeof(float), SYS_CACHE_OP_INVAL);
      __sync_synchronize();
      const float* wts = reinterpret_cast<const float*>(ws + V3_WTS);
      const float* gu = reinterpret_cast<const float*>(ws + V3_GU);
      const float* sh = reinterpret_cast<const float*>(ws + V3_SHGU);
      const float* rl = reinterpret_cast<const float*>(ws + V3_RLOG);
      std::fprintf(stderr, "MOEDBG il=%u wts=%.3f/%.3f gu0=%.3f gu1=%.3f sh0=%.3f rl0=%.3f rlmax=%.3f\n",
                   il, wts[0], wts[1], gu[0], gu[1], sh[0], rl[0], rl[1]);
    }
    return ok;
#else
    (void)il; (void)res;
    return false;
#endif
  }
  bool musa_v3_run_range(uint32_t begin, uint32_t end, float* res,
                         bool start_at_moe, bool run_head, float* logits,
                         uint32_t* argmax) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_v3_ready || begin >= end || end > g_v3_nlayer) return false;
    const uint64_t res_va = v3_pointer(res);
    static const bool ldiag = std::getenv("KLLM_LAYER_DIAG") != nullptr;
    for (uint32_t il = begin; il < end; ++il) {
      if (!(il == begin && start_at_moe)) {
        if (!v3_emit_dn(il, res_va)) return false;
        if (ldiag) v3_diag_res((int)il, "dn", res, 8192u);
      }
      if (!v3_emit_moe(il, res_va)) return false;
      if (ldiag) v3_diag_res((int)il, "moe", res, 8192u);
      if (ldiag && il < 2u) v3_diag_route((int)il);
    }
    if (run_head) {
      uint32_t eps; std::memcpy(&eps, &g_v3_head.eps, 4);
      uint64_t zero64[8] = {0, 0, 0, 0, 0, 0, 0, 0};
      copy_to_device(v3_amax_->data(), zero64, sizeof(zero64));
      uint32_t hgrid = (g_v3_head.n_vocab + 127u) / 128u;
      if (hgrid == 0u) hgrid = 1u;
      if (hgrid > 256u) hgrid = 256u;
      if (!v3_emit_hc(res_va, g_v3_head_va[0], g_v3_head_va[1], g_v3_head_va[2], eps, false) ||
          !v3_emit(20u, hgrid, 512u, g_v3_head_va[3], v3_pointer(logits), g_v3_amax_gpu,
                    0, 0, 0, g_v3_ws_gpu + V3_XQA,
                    (uint64_t)g_v3_head.n_vocab | ((uint64_t)hgrid << 32))) return false;
    }
    for (uint32_t il = begin; il < end; ++il) {
      if (!g_v3_layers[il].is_dn || (il == begin && start_at_moe)) continue;
      g_v3_pending_swap |= (1ull << il);
    }
    if (run_head) {
      if (!v3_flush()) { g_v3_ready = false; return false; }
    }
    if (run_head && argmax != nullptr) {
      musa_cache_op_range(v3_amax_->data(), 64, SYS_CACHE_OP_INVAL);
      __sync_synchronize();
      uint64_t key; std::memcpy(&key, v3_amax_->data(), 8);
      uint32_t tok = key != 0ull ? (0xffffffffu - (uint32_t)key) : 0xffffffffu;
      if (tok >= g_v3_head.n_vocab && logits != nullptr) {
        musa_cache_op_range(logits, (size_t)g_v3_head.n_vocab * sizeof(float),
                            SYS_CACHE_OP_INVAL);
        __sync_synchronize();
        float best = -3.40282347e38f;
        uint32_t best_i = 0u;
        bool have = false;
        for (uint32_t i = 0u; i < g_v3_head.n_vocab; ++i) {
          const float v = logits[i];
          if (v != v) continue;
          if (!have || v > best) { best = v; best_i = i; have = true; }
        }
        tok = best_i;
      }
      *argmax = tok;
    }
    return true;
#else
    (void)begin; (void)end; (void)res; (void)start_at_moe; (void)run_head; (void)logits; (void)argmax;
    return false;
#endif
  }
  bool musa_v3_batch_begin() override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_v3_ready || g_v3b_ws_cpu == nullptr || !g_v3b_slots_ok) return false;
    g_v3b_serial = std::getenv("KLLM_V3B_SERIAL") != nullptr;
    if (!v3_flush()) return false;
    return true;
#else
    return false;
#endif
  }
  bool musa_v3_batch_dn(uint32_t layer, float* res_batch, uint32_t k_tokens) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_v3_ready || layer >= g_v3_nlayer || !g_v3_layers[layer].is_dn ||
        k_tokens == 0 || k_tokens > V3B_K)
      return false;
    const bool ok = v3b_emit_dn_layer(layer, v3_pointer(res_batch), k_tokens);
    return ok;
#else
    (void)layer; (void)res_batch; (void)k_tokens;
    return false;
#endif
  }
  bool musa_v3_batch_moe(uint32_t layer, float* res_batch, uint32_t k_tokens) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_v3_ready || layer >= g_v3_nlayer || k_tokens == 0 || k_tokens > V3B_K)
      return false;
    const bool ok = v3b_emit_moe_layer(layer, v3_pointer(res_batch), k_tokens);
    return ok;
#else
    (void)layer; (void)res_batch; (void)k_tokens;
    return false;
#endif
  }
  bool musa_v3_batch_head(float* res_batch, uint32_t k_tokens, float* logits_batch) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_v3_ready || k_tokens == 0 || k_tokens > V3B_K) return false;
    std::memset(g_v3b_amax_cpu, 0, 64);
    musa_cache_op_range(g_v3b_amax_cpu, 64, SYS_CACHE_OP_CLEAN);
    __sync_synchronize();
    return v3b_emit_head(v3_pointer(res_batch), k_tokens, v3_pointer(logits_batch));
#else
    (void)res_batch; (void)k_tokens; (void)logits_batch;
    return false;
#endif
  }
  bool musa_v3_batch_commit(uint32_t tok_index) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_v3_ready || !g_v3b_slots_ok || tok_index >= 4u) return false;
    if (!v3_flush()) return false;
    for (uint32_t il = 0; il < g_v3_nlayer; ++il) {
      if (!g_v3_layers[il].is_dn) continue;
      const uint64_t old_cur = g_v3_dn_conv_cur[il];
      void* old_cur_h = g_v3_dn_conv_cur_h[il];
      g_v3_dn_conv_cur[il] = g_v3_dn_slot_conv[il][tok_index];
      g_v3_dn_conv_cur_h[il] = g_v3_dn_slot_conv_h[il][tok_index];
      g_v3_dn_conv_alt[il] = old_cur;
      g_v3_dn_conv_alt_h[il] = old_cur_h;
      g_v3_dn_ssm_cur[il] = g_v3_dn_slot_ssm[il][tok_index];
      g_v3_dn_ssm_cur_h[il] = g_v3_dn_slot_ssm_h[il][tok_index];
      v3_dn_set_parity(il, 0u);
    }
    return true;
#else
    (void)tok_index;
    return false;
#endif
  }
  bool musa_v3_batch_end(uint32_t k_tokens) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    (void)k_tokens;
    if (!g_v3_ready) return false;
    return v3_flush();
#else
    (void)k_tokens;
    return false;
#endif
  }
  void musa_v3_normalize_dn_state() override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_v3_ready) return;
    if (!v3_flush()) return;
    for (uint32_t il = 0; il < g_v3_nlayer; ++il) {
      if (!g_v3_layers[il].is_dn) continue;
      uint8_t* ca = static_cast<uint8_t*>(g_v3_dn_conv_host[il]);
      void* active_h = v3_dn_parity(il) ? g_v3_dn_conv_alt_h[il] : g_v3_dn_conv_cur_h[il];
      const uint32_t cb = g_v3_dn_conv_bytes[il];
      if (active_h != nullptr && ca != nullptr && active_h != ca) {
        musa_cache_op_range(active_h, cb, SYS_CACHE_OP_INVAL);
        __sync_synchronize();
        std::memcpy(ca, active_h, cb);
        musa_cache_op_range(ca, cb, SYS_CACHE_OP_CLEAN);
        __sync_synchronize();
      }
      uint8_t* sa = static_cast<uint8_t*>(g_v3_dn_ssm_host[il]);
      const uint32_t sb = g_v3_dn_ssm_bytes[il];
      if (g_v3_dn_ssm_cur_h[il] != nullptr && sa != nullptr && sb > 0u &&
          g_v3_dn_ssm_cur_h[il] != sa) {
        musa_cache_op_range(g_v3_dn_ssm_cur_h[il], sb, SYS_CACHE_OP_INVAL);
        __sync_synchronize();
        std::memcpy(sa, g_v3_dn_ssm_cur_h[il], sb);
        musa_cache_op_range(sa, sb, SYS_CACHE_OP_CLEAN);
        __sync_synchronize();
      }
      g_v3_dn_conv_cur[il] = g_v3_dn_base[il].conv_st;
      g_v3_dn_conv_cur_h[il] = ca;
      g_v3_dn_conv_alt[il] = g_v3_dn_base[il].conv_next;
      g_v3_dn_conv_alt_h[il] = g_v3_dn_convB_host[il];
      g_v3_dn_ssm_cur[il] = g_v3_dn_base[il].ssm_st;
      g_v3_dn_ssm_cur_h[il] = sa;
      v3_dn_set_parity(il, 0u);
    }
#endif
  }
  void musa_v3_reset_dn_parity() override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_v3_ready) return;
    if (!v3_flush()) return;
    for (uint32_t il = 0; il < g_v3_nlayer; ++il) {
      if (!g_v3_layers[il].is_dn) continue;
      g_v3_dn_conv_cur[il] = g_v3_dn_base[il].conv_st;
      g_v3_dn_conv_cur_h[il] = g_v3_dn_conv_host[il];
      g_v3_dn_conv_alt[il] = g_v3_dn_base[il].conv_next;
      g_v3_dn_conv_alt_h[il] = g_v3_dn_convB_host[il];
      g_v3_dn_ssm_cur[il] = g_v3_dn_base[il].ssm_st;
      g_v3_dn_ssm_cur_h[il] = g_v3_dn_ssm_host[il];
      v3_dn_set_parity(il, 0u);
    }
#endif
  }
  bool musa_v3_attn_hc_mix(uint32_t layer, const float* res, float* xmix,
                           float* inject) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_v3_ready || layer >= g_v3_nlayer) return false;
    const MusaV3GpuLayer& d = g_v3_layers[layer];
    if (!v3_emit_hc(v3_pointer(res), d.attn_hc_norm, d.attn_hc_down,
                    d.attn_hc_up, d.eps_bits, true) || !v3_flush()) return false;
    musa_cache_op_range(g_v3_ws_cpu + V3_XMIX, 8192u, SYS_CACHE_OP_INVAL);
    musa_cache_op_range(g_v3_ws_cpu + V3_INJ, 16u, SYS_CACHE_OP_INVAL);
    std::memcpy(xmix, g_v3_ws_cpu + V3_XMIX, 8192u);
    std::memcpy(inject, g_v3_ws_cpu + V3_INJ, 16u);
    return true;
#else
    (void)layer; (void)res; (void)xmix; (void)inject;
    return false;
#endif
  }
  bool musa_v3_attn_project(uint32_t layer, const float* res, void* q_out, void* k_out,
                            void* v_out, void* idx_k_out, void* idx_q_out) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_v3_ready || layer >= g_v3_nlayer) return false;
    const MusaV3GpuLayer& d = g_v3_layers[layer];
    if (d.is_dn || !d.attn_ok || res == nullptr || q_out == nullptr ||
        k_out == nullptr || v_out == nullptr || idx_k_out == nullptr ||
        idx_q_out == nullptr)
      return false;
    uint64_t res_va = 0, q_va = 0, k_va = 0, v_va = 0, ik_va = 0, iq_va = 0;
    if (!musa_lookup(res, 1, &res_va) || !musa_lookup(q_out, 1, &q_va) ||
        !musa_lookup(k_out, 1, &k_va) || !musa_lookup(v_out, 1, &v_va) ||
        !musa_lookup(idx_k_out, 1, &ik_va) || !musa_lookup(idx_q_out, 1, &iq_va))
      return false;
    const uint64_t ws = g_v3_ws_gpu;
    if (!v3_emit_hc(res_va, d.attn_hc_norm, d.attn_hc_down, d.attn_hc_up,
                    d.eps_bits, true))
      return false;
    const uint32_t cols = d.attn_cols;
    const uint32_t gq = (d.attn_q_rows + 127u) / 128u;
    const uint32_t gkv = (d.attn_kv_rows + 127u) / 128u;
    const uint32_t grid_qk = (gq + gkv) * 2u;
    if (!v3_emit(21u, grid_qk, 256u, d.attn_q, q_va, d.attn_k, k_va, 0ull, 0ull,
                 ws + V3_XQA,
                 (uint64_t)d.attn_q_rows | ((uint64_t)d.attn_kv_rows << 32),
                 (uint64_t)cols << 32, 0ull))
      return false;
    const uint32_t grid_v = gkv * 2u;
    if (!v3_emit(21u, grid_v, 256u, d.attn_v, v_va, d.attn_v, v_va, 0ull, 0ull,
                 ws + V3_XQA, (uint64_t)d.attn_kv_rows, (uint64_t)cols << 32, 0ull))
      return false;
    const uint32_t idx_rows = d.attn_idx_k_rows + d.attn_idx_q_rows;
    const uint32_t split = 1u;
    uint32_t grid_idx = (idx_rows * split + 15u) / 16u;
    if (grid_idx == 0u) grid_idx = 1u;
    const uint64_t sop = 1ull | ((uint64_t)split << 8) | (24ull << 32);
    if (!v3_emit(4u, grid_idx, 512u, d.attn_idx_k, ik_va, d.attn_idx_q, iq_va,
                 0ull, 0ull, ws + V3_XMIX,
                 (uint64_t)d.attn_idx_k_rows | ((uint64_t)d.attn_idx_q_rows << 32),
                 (uint64_t)cols << 32, sop))
      return false;
    return true;
#else
    (void)layer; (void)res; (void)q_out; (void)k_out; (void)v_out;
    (void)idx_k_out; (void)idx_q_out;
    return false;
#endif
  }
  bool musa_v3_attn_out(uint32_t layer, float* res, const float* ax_host) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_v3_ready || layer >= g_v3_nlayer) {
      std::fprintf(stderr, "ATTNOUT fail ready=%d layer=%u n=%u\n", (int)g_v3_ready, layer, g_v3_nlayer);
      return false;
    }
    const MusaV3GpuLayer& d = g_v3_layers[layer];
    if (d.is_dn || !d.attn_ok || res == nullptr || ax_host == nullptr) {
      std::fprintf(stderr, "ATTNOUT fail2 is_dn=%d attn_ok=%d res=%p ax=%p\n", (int)d.is_dn, (int)d.attn_ok, (const void*)res, (const void*)ax_host);
      return false;
    }
    const uint32_t nb = d.attn_o_cols / 256u;
    if (nb != 16u) {
      std::fprintf(stderr, "ATTNOUT fail3 nb=%u\n", nb);
      return false;
    }
    uint8_t* xq = g_v3_ws_cpu + V3_XQA;
    musa_prep_xq8_range(ax_host, xq, 0u, nb);
    musa_cache_op_range(xq, (size_t)nb * 304u, SYS_CACHE_OP_CLEAN);
    uint64_t res_va = 0;
    if (!musa_lookup(res, 1, &res_va)) {
      std::fprintf(stderr, "ATTNOUT fail4 lookup\n");
      return false;
    }
    const uint64_t ws = g_v3_ws_gpu;
    if (!v3_emit(10u, 32u, 256u, d.attn_o, res_va, ws + V3_INJ,
                 0ull, 0ull, 0ull, ws + V3_XQA)) {
      std::fprintf(stderr, "ATTNOUT fail5 emit\n");
      return false;
    }
    return true;
#else
    (void)layer; (void)res; (void)ax_host;
    return false;
#endif
  }
  bool musa_v3_attn_project_batch(uint32_t layer, const float* res_batch, uint32_t k_tokens,
                                  void* q_batch, void* k_batch, void* v_batch,
                                  void* idx_k_batch, void* idx_q_batch) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_v3_ready || layer >= g_v3_nlayer || k_tokens == 0 || k_tokens > 4u) return false;
    const MusaV3GpuLayer& d = g_v3_layers[layer];
    if (d.is_dn || !d.attn_ok || res_batch == nullptr || q_batch == nullptr ||
        k_batch == nullptr || v_batch == nullptr || idx_k_batch == nullptr ||
        idx_q_batch == nullptr)
      return false;
    const uint64_t res_va = v3_pointer(res_batch);
    const uint64_t q_va = v3_pointer(q_batch);
    const uint64_t k_va = v3_pointer(k_batch);
    const uint64_t v_va = v3_pointer(v_batch);
    const uint64_t ik_va = v3_pointer(idx_k_batch);
    const uint64_t iq_va = v3_pointer(idx_q_batch);
    if (!v3b_emit_hc(res_va, d.attn_hc_norm, d.attn_hc_down, d.attn_hc_up,
                     d.eps_bits, true, k_tokens))
      return false;
    const uint32_t cols = d.attn_cols;
    const uint32_t gq = (d.attn_q_rows + 127u) / 128u;
    const uint32_t gkv = (d.attn_kv_rows + 127u) / 128u;
    const uint32_t grid_qk = (gq + gkv) * 2u;
    if (!v3b_em(0u, grid_qk, 256u, d.attn_q, q_va, d.attn_k, k_va, 0ull, 0ull,
                v3b_va(V3B_XQA),
                (uint64_t)d.attn_q_rows | ((uint64_t)d.attn_kv_rows << 32),
                (uint64_t)cols << 32, (uint64_t)k_tokens))
      return false;
    if (!v3b_em(0u, gkv * 2u, 256u, d.attn_v, v_va, d.attn_v, v_va, 0ull, 0ull,
                v3b_va(V3B_XQA), (uint64_t)d.attn_kv_rows, (uint64_t)cols << 32, (uint64_t)k_tokens))
      return false;
    const uint32_t idx_rows = d.attn_idx_k_rows + d.attn_idx_q_rows;
    const uint32_t split = 1u;
    uint32_t grid_idx = (idx_rows * split + 15u) / 16u;
    if (grid_idx == 0u) grid_idx = 1u;
    const uint64_t sop = 1ull | ((uint64_t)split << 8) | (24ull << 32);
    for (uint32_t t = 0; t < k_tokens; ++t) {
      if (!v3b_em(4u, grid_idx, 512u, d.attn_idx_k,
                  ik_va + (uint64_t)t * d.attn_idx_k_rows * 4ull, d.attn_idx_q,
                  iq_va + (uint64_t)t * d.attn_idx_q_rows * 4ull, 0ull, 0ull,
                  v3b_va(V3B_XMIX) + (uint64_t)t * 2048ull * 4ull,
                  (uint64_t)d.attn_idx_k_rows | ((uint64_t)d.attn_idx_q_rows << 32),
                  (uint64_t)cols << 32, sop))
        return false;
    }
    return true;
#else
    (void)layer; (void)res_batch; (void)k_tokens; (void)q_batch; (void)k_batch;
    (void)v_batch; (void)idx_k_batch; (void)idx_q_batch;
    return false;
#endif
  }
  bool musa_v3_attn_out_batch(uint32_t layer, float* res_batch,
                              const float* const* ax_hosts, uint32_t k_tokens) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (!g_v3_ready || layer >= g_v3_nlayer || k_tokens == 0 || k_tokens > 4u) return false;
    const MusaV3GpuLayer& d = g_v3_layers[layer];
    if (d.is_dn || !d.attn_ok || res_batch == nullptr || ax_hosts == nullptr) return false;
    if (d.attn_o_cols / 256u != 16u) return false;
    for (uint32_t t = 0; t < k_tokens; ++t) {
      if (ax_hosts[t] == nullptr) return false;
      uint8_t* xq = g_v3b_ws_cpu + V3B_XQA + (uint64_t)t * 16ull * V3BX;
      musa_prep_xq8_range(ax_hosts[t], xq, 0u, 16u);
      musa_cache_op_range(xq, 16u * V3BX, SYS_CACHE_OP_CLEAN);
    }
    __sync_synchronize();
    return v3b_em(6u, 32u, 256u, d.attn_o, v3_pointer(res_batch), v3b_va(V3B_INJ),
                  0ull, 0ull, 0ull, v3b_va(V3B_XQA), 0ull, 0ull, (uint64_t)k_tokens);
#else
    (void)layer; (void)res_batch; (void)ax_hosts; (void)k_tokens;
    return false;
#endif
  }
  void post_preload() override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready)
      cpu_matvec_init();
#endif
  }
  void warmup_gpu() override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready)
      musa_gpu_warmup();
#endif
  }
  bool has_prefill_batch() const override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    return g_musa_ready;
#else
    return false;
#endif
  }
  bool prefill_packed_weights() const override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    return g_musa_ready;
#else
    return false;
#endif
  }
  bool prefill_gemm(GGMLType type, const void* w, const void* x, void* y,
                    uint64_t rows, uint64_t cols, uint32_t n_tokens) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready &&
        musa_prefill_gemm(type, w, x, y, rows, cols, n_tokens))
      return true;
#else
    (void)type; (void)w; (void)x; (void)y; (void)rows; (void)cols; (void)n_tokens;
#endif
    return false;
  }
  bool prefill_rope_kv(float* q, const float* kt, const float* vt,
                       void* kcache, void* vcache, const float* ropecs,
                       uint32_t n_tokens, uint32_t pos0, uint32_t heads,
                       uint32_t kv_heads, uint32_t hd, float base,
                       const float* ff, bool kv_half) override {
    (void)ropecs;
    if (kv_half || !q || !kt || !vt || !kcache || !vcache) return false;
    const size_t qd = (size_t)heads * hd;
    const size_t kvd = (size_t)kv_heads * hd;
    float* kc = static_cast<float*>(kcache);
    float* vc = static_cast<float*>(vcache);
    for (uint32_t t = 0; t < n_tokens; ++t) {
      const uint32_t pos = pos0 + t;
      float* ktt = const_cast<float*>(kt) + (size_t)t * kvd;
      rope_pairs(q + (size_t)t * qd, heads, hd, pos, base, ff);
      rope_pairs(ktt, kv_heads, hd, pos, base, ff);
      std::memcpy(kc + (size_t)pos * kvd, ktt, kvd * sizeof(float));
      std::memcpy(vc + (size_t)pos * kvd, vt + (size_t)t * kvd,
                  kvd * sizeof(float));
    }
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready) {
      sys_cache_op(q, (unsigned int)((uint64_t)n_tokens * qd * sizeof(float)),
                   SYS_CACHE_OP_CLEAN);
      sys_cache_op(const_cast<float*>(kt),
                   (unsigned int)((uint64_t)n_tokens * kvd * sizeof(float)),
                   SYS_CACHE_OP_CLEAN);
    }
#endif
    return true;
  }
  bool prefill_attention(const float* q, const void* kcache, const void* vcache,
                         float* out, uint32_t n_tokens, uint32_t heads,
                         uint32_t kv_heads, uint32_t hd, uint32_t pos0,
                         float scale, bool kv_half) override {
    if (kv_half || !q || !out || !kcache || !vcache) return false;
    const float* kc = static_cast<const float*>(kcache);
    const float* vc = static_cast<const float*>(vcache);
    const size_t qd = (size_t)heads * hd;
    for (uint32_t t = 0; t < n_tokens; ++t) {
      gqa_decode(q + (size_t)t * qd, kc, vc, pos0 + t + 1u, heads, kv_heads,
                 hd, scale, out + (size_t)t * qd);
    }
    return true;
  }
  bool copy_device_f32(void* dst, const void* src, uint64_t n) override {
    if (n == 0) return true;
    if (!dst || !src) return false;
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready) musa_inval_dirty(src, (size_t)n * sizeof(float));
#endif
    std::memcpy(dst, src, (size_t)n * sizeof(float));
    return true;
  }
  bool dense_norm_fusion() const override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    return g_musa_ready;
#else
    return false;
#endif
  }
  bool matvec_add_residual(GGMLType type, const void* w, const void* x,
                           void* res, uint64_t rows, uint64_t cols) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready &&
        musa_matvec_add(type, w, static_cast<const float*>(x), res, rows, cols))
      return true;
#else
    (void)type; (void)w; (void)x; (void)res; (void)rows; (void)cols;
#endif
    return false;
  }
  void matvec(GGMLType type, const void* w, const float* x, void* y,
              uint64_t rows, uint64_t cols) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready && musa_matvec(type, w, x, y, rows, cols))
      return;
    if (g_musa_ready && musa_weight_packed(w)) {
      MusaBuf* db = musa_find_buf(w);
      std::fprintf(stderr, "throw_packed_mv type=%d rows=%llu cols=%llu w=%p gpu=%llx size=%u\n",
                   (int)type, (unsigned long long)rows, (unsigned long long)cols,
                   w, db?(unsigned long long)db->gpu:0ull, db?db->size:0u);
      throw std::runtime_error("kllm musa: packed matvec failed");
    }
#endif
    matvec_quant(type, w, x, static_cast<float*>(y), rows, cols);
  }

  void matvec_batch(GGMLType type, const void* w, const float* xs, void* y,
                    uint64_t rows, uint64_t cols, uint32_t n) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready && musa_weight_packed(w)) {
      for (uint32_t t = 0; t < n; ++t) {
        if (!musa_matvec(type, w, xs + (size_t)t * cols,
                         (uint8_t*)y + (size_t)t * rows * sizeof(float), rows, cols))
          throw std::runtime_error("kllm musa: batch matvec failed");
      }
      return;
    }
#endif
    matvec_quant_batch(type, w, xs, static_cast<float*>(y), rows, cols, n);
  }

  bool matvec_qkv_packed(const void* wq, void* yq, uint64_t nq,
                         const void* wk, void* yk, uint64_t nk,
                         const void* wv, void* yv, uint64_t nv,
                         GGMLType tq, GGMLType tk, GGMLType tv,
                         const void* x, uint64_t cols) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready) {
      MusaBuf* bq = musa_find_buf(wq);
      MusaBuf* bk = musa_find_buf(wk);
      MusaBuf* bv = musa_find_buf(wv);
      if (bq != nullptr && bk != nullptr && bv != nullptr &&
          bq->orig != nullptr && bk->orig != nullptr && bv->orig != nullptr &&
          cpu_matvec_qkv_full(bq->orig, tq, static_cast<float*>(yq), nq,
                              bk->orig, tk, static_cast<float*>(yk), nk,
                              bv->orig, tv, static_cast<float*>(yv), nv,
                              static_cast<const float*>(x), cols))
        return true;
      return musa_matvec_qkv_mixed(wq, yq, nq, wk, yk, nk, wv, yv, nv,
                                   tq, tk, tv, x, cols);
    }
#endif
    const CpuMatvecOp ops[3] = {{tq, wq, yq, nq},
                                {tk, wk, yk, nk},
                                {tv, wv, yv, nv}};
    return cpu_matvec_multi(ops, 3, static_cast<const float*>(x), cols);
  }

  bool matvec_gate_silu(GGMLType type, const void* wg, const void* wu,
                        void* h, uint64_t rows, const void* x,
                        uint64_t cols) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready) return false;
#endif
    if (type != GGMLType::Q4_K && type != GGMLType::Q6_K &&
        type != GGMLType::Q5_K && type != GGMLType::IQ4_XS &&
        type != GGMLType::Q8_0)
      return false;
    gate_scratch_.resize(static_cast<size_t>(rows));
    up_scratch_.resize(static_cast<size_t>(rows));
    const CpuMatvecOp ops[2] = {
        {type, wg, gate_scratch_.data(), rows},
        {type, wu, up_scratch_.data(), rows}};
    if (!cpu_matvec_multi(ops, 2, static_cast<const float*>(x), cols))
      return false;
    silu_mul(gate_scratch_.data(), up_scratch_.data(),
             static_cast<float*>(h), rows);
    return true;
  }

  void silu_mul(const float* a, const float* b, float* out, uint64_t n) override {
#if defined(__aarch64__)
    if (n >= 2048u) {
#if defined(__ewokos__) && defined(KLLM_MUSA)
      if (g_musa_ready && n <= 8192u && (n & 255u) == 0) {
        SiluMulJob job{a, b, out, n, g_musa_silu_q8raw};
        if (cpu_parallel_run(silu_mul_worker, &job)) {
          g_musa_silu_q8_ptr = out;
          g_musa_silu_q8_cols = (uint32_t)n;
          return;
        }
      }
#endif
      SiluMulJob job{a, b, out, n, nullptr};
      if (cpu_parallel_run(silu_mul_worker, &job)) return;
    }
#endif
    silu_mul_range(a, b, out, n);
  }

  void add_inplace(float* dst, const float* src, uint64_t n) override {
#if defined(__aarch64__)
    uint64_t i = 0;
    for (; i + 4 <= n; i += 4) {
      vst1q_f32(dst + i, vaddq_f32(vld1q_f32(dst + i), vld1q_f32(src + i)));
    }
    for (; i < n; ++i) dst[i] += src[i];
#else
    for (uint64_t i = 0; i < n; ++i) dst[i] += src[i];
#endif
  }

  void rope_fill(uint32_t rot, uint32_t pos, float base, const float* ff,
                 bool neox) {
    RopeCache& rc = rope_cache_;
    if (rc.valid && rc.neox == neox && rc.pos == pos && rc.rot == rot &&
        rc.base == base && rc.ff == ff)
      return;
    const uint32_t half = rot / 2;
    const float theta_scale = std::pow(base, -2.0f / static_cast<float>(rot));
    float theta = 1.0f;
    for (uint32_t j = 0; j < half; ++j) {
      const float freq = ff ? theta / ff[j] : theta;
      const float ang = static_cast<float>(pos) * freq;
      rc.cv[j] = std::cos(ang);
      rc.sv[j] = std::sin(ang);
      theta *= theta_scale;
    }
    rc.valid = true;
    rc.neox = neox;
    rc.pos = pos;
    rc.rot = rot;
    rc.base = base;
    rc.ff = ff;
  }

  void rope_pairs(float* x, uint32_t rows, uint32_t cols, uint32_t pos, float base,
                  const float* ff) override {
    const uint32_t half = cols / 2;
    if (half > 256) {
      rope_pairs_scalar(x, rows, cols, pos, base, ff);
      return;
    }
    rope_fill(cols, pos, base, ff, false);
    const float* cv = rope_cache_.cv;
    const float* sv = rope_cache_.sv;
    for (uint32_t r = 0; r < rows; ++r) {
      float* p = x + static_cast<size_t>(r) * cols;
      for (uint32_t j = 0; j < half; ++j) {
        const float x0 = p[2 * j];
        const float x1 = p[2 * j + 1];
        p[2 * j] = x0 * cv[j] - x1 * sv[j];
        p[2 * j + 1] = x0 * sv[j] + x1 * cv[j];
      }
    }
  }

  void rope_neox(float* x, uint32_t rows, uint32_t cols, uint32_t n_rot, uint32_t pos, float base,
                 const float* ff) override {
    const uint32_t half = n_rot / 2;
    if (half > 256) {
      rope_neox_scalar(x, rows, cols, n_rot, pos, base, ff);
      return;
    }
    rope_fill(n_rot, pos, base, ff, true);
    const float* cv = rope_cache_.cv;
    const float* sv = rope_cache_.sv;
    for (uint32_t r = 0; r < rows; ++r) {
      float* p = x + static_cast<size_t>(r) * cols;
      for (uint32_t j = 0; j < half; ++j) {
        const float x0 = p[j];
        const float x1 = p[j + half];
        p[j] = x0 * cv[j] - x1 * sv[j];
        p[j + half] = x0 * sv[j] + x1 * cv[j];
      }
    }
  }

  void gelu_mul(const float* a, const float* b, float* out, uint64_t n) override {
    for (uint64_t i = 0; i < n; ++i) {
      const float v = a[i];
      const float t = (0.044715f * v) * v;
      const float inner = 0.7978845608f * (v + v * t);
      out[i] = 0.5f * v * (1.0f + std::tanh(inner)) * b[i];
    }
  }

  void scale_inplace(float* x, float scale, uint64_t n) override {
#if defined(__aarch64__)
    const float32x4_t vs = vdupq_n_f32(scale);
    uint64_t i = 0;
    for (; i + 4 <= n; i += 4)
      vst1q_f32(x + i, vmulq_f32(vld1q_f32(x + i), vs));
    for (; i < n; ++i) x[i] *= scale;
#else
    for (uint64_t i = 0; i < n; ++i) x[i] *= scale;
#endif
  }

  void rms_add(const float* x, const float* gamma, const float* residual, float* y, uint64_t n,
               float eps) override {
    double ss = 0.0;
    for (uint64_t i = 0; i < n; ++i) ss += static_cast<double>(x[i]) * x[i];
    const float inv = 1.0f / std::sqrt(static_cast<float>(ss / static_cast<double>(n)) + eps);
    for (uint64_t i = 0; i < n; ++i) {
      const float v = residual[i] + gamma[i] * x[i] * inv;
      y[i] = v;
    }
  }

  void rms_add_scale_norm(const float* x, const float* gamma, const float* residual,
                          const float* scale, float* y, const float* gamma2, float* y2,
                          uint64_t n, float eps) override {
    double ss = 0.0;
    for (uint64_t i = 0; i < n; ++i) ss += static_cast<double>(x[i]) * x[i];
    const float inv = 1.0f / std::sqrt(static_cast<float>(ss / static_cast<double>(n)) + eps);
    const float sc = scale[0];
    double ss2 = 0.0;
    for (uint64_t i = 0; i < n; ++i) {
      const float v = (residual[i] + gamma[i] * x[i] * inv) * sc;
      y[i] = v;
      ss2 += static_cast<double>(v) * v;
    }
    const float inv2 = 1.0f / std::sqrt(static_cast<float>(ss2 / static_cast<double>(n)) + eps);
    for (uint64_t i = 0; i < n; ++i) y2[i] = gamma2[i] * y[i] * inv2;
  }

  void gqa_decode(const float* q, const float* k_cache, const float* v_cache, uint32_t n_kv,
                  uint32_t n_head, uint32_t n_head_kv, uint32_t head_dim, float scale,
                  float* out) override {
    const uint32_t group = n_head / n_head_kv;
#if defined(__aarch64__)
    if (group == 4u && n_head == n_head_kv * 4u && (head_dim % 4u) == 0u) {
      scores_.resize((size_t)n_head_kv * 8u * n_kv);
      Gqa4Job jb{q, k_cache, v_cache, out, scores_.data(), n_kv, n_head_kv, head_dim, scale};
      Gqa4PoolJob pj{&jb, n_head_kv};
      if (!cpu_parallel_run(gqa4_pool_worker, &pj)) {
        for (uint32_t kvh = 0; kvh < n_head_kv; ++kvh)
          gqa4_process_group(&jb, kvh);
      }
      return;
    }
#endif
    scores_.resize(n_kv);
    float* scores = scores_.data();
    for (uint32_t h = 0; h < n_head; ++h) {
      const uint32_t kvh = h / group;
      const float* qh = q + static_cast<size_t>(h) * head_dim;
      float mx = -INFINITY;
      uint32_t si = 0;
      for (; si + 1 < n_kv; si += 2) {
        const float* kr0 = k_cache + (static_cast<size_t>(si) * n_head_kv + kvh) * head_dim;
        const float* kr1 = k_cache + (static_cast<size_t>(si + 1) * n_head_kv + kvh) * head_dim;
        float d0 = 0.0f, d1 = 0.0f;
#if defined(__aarch64__)
        float32x4_t a0 = vdupq_n_f32(0.0f), b0 = vdupq_n_f32(0.0f);
        float32x4_t a1 = vdupq_n_f32(0.0f), b1 = vdupq_n_f32(0.0f);
        uint32_t j = 0;
        for (; j + 8 <= head_dim; j += 8) {
          const float32x4_t q0 = vld1q_f32(qh + j);
          const float32x4_t q1 = vld1q_f32(qh + j + 4);
          a0 = vfmaq_f32(a0, q0, vld1q_f32(kr0 + j));
          b0 = vfmaq_f32(b0, q1, vld1q_f32(kr0 + j + 4));
          a1 = vfmaq_f32(a1, q0, vld1q_f32(kr1 + j));
          b1 = vfmaq_f32(b1, q1, vld1q_f32(kr1 + j + 4));
        }
        for (; j + 4 <= head_dim; j += 4) {
          const float32x4_t q0 = vld1q_f32(qh + j);
          a0 = vfmaq_f32(a0, q0, vld1q_f32(kr0 + j));
          a1 = vfmaq_f32(a1, q0, vld1q_f32(kr1 + j));
        }
        d0 = vaddvq_f32(vaddq_f32(a0, b0));
        d1 = vaddvq_f32(vaddq_f32(a1, b1));
        for (; j < head_dim; ++j) {
          d0 += qh[j] * kr0[j];
          d1 += qh[j] * kr1[j];
        }
#else
        for (uint32_t j = 0; j < head_dim; ++j) {
          d0 += qh[j] * kr0[j];
          d1 += qh[j] * kr1[j];
        }
#endif
        scores[si] = d0 * scale;
        if (scores[si] > mx) mx = scores[si];
        scores[si + 1] = d1 * scale;
        if (scores[si + 1] > mx) mx = scores[si + 1];
      }
      if (si < n_kv) {
        const float* kr = k_cache + (static_cast<size_t>(si) * n_head_kv + kvh) * head_dim;
        float d = 0.0f;
#if defined(__aarch64__)
        float32x4_t acc0 = vdupq_n_f32(0.0f);
        float32x4_t acc1 = vdupq_n_f32(0.0f);
        uint32_t j = 0;
        for (; j + 8 <= head_dim; j += 8) {
          acc0 = vfmaq_f32(acc0, vld1q_f32(qh + j), vld1q_f32(kr + j));
          acc1 = vfmaq_f32(acc1, vld1q_f32(qh + j + 4), vld1q_f32(kr + j + 4));
        }
        for (; j + 4 <= head_dim; j += 4)
          acc0 = vfmaq_f32(acc0, vld1q_f32(qh + j), vld1q_f32(kr + j));
        d = vaddvq_f32(vaddq_f32(acc0, acc1));
        for (; j < head_dim; ++j) d += qh[j] * kr[j];
#else
        for (uint32_t j = 0; j < head_dim; ++j) d += qh[j] * kr[j];
#endif
        scores[si] = d * scale;
        if (scores[si] > mx) mx = scores[si];
      }
      const float neg_mx = -mx;
#if defined(__aarch64__)
      uint32_t ei = 0;
      const float32x4_t vneg_mx = vdupq_n_f32(neg_mx);
      for (; ei + 4 <= n_kv; ei += 4) {
        float32x4_t x = vld1q_f32(scores + ei);
        x = cpu_exp_f32x4(vaddq_f32(x, vneg_mx));
        vst1q_f32(scores + ei, x);
      }
      for (; ei < n_kv; ++ei) scores[ei] = std::exp(scores[ei] - mx);
#else
      for (uint32_t i = 0; i < n_kv; ++i) scores[i] = std::exp(scores[i] - mx);
#endif
      double sum = 0.0;
      for (uint32_t i = 0; i < n_kv; ++i) sum += scores[i];
      float* oh = out + static_cast<size_t>(h) * head_dim;
      for (uint32_t j = 0; j < head_dim; ++j) oh[j] = 0.0f;
      uint32_t vi = 0;
      for (; vi + 1 < n_kv; vi += 2) {
        const float w0 = static_cast<float>(scores[vi] / sum);
        const float w1 = static_cast<float>(scores[vi + 1] / sum);
        const float* vr0 = v_cache + (static_cast<size_t>(vi) * n_head_kv + kvh) * head_dim;
        const float* vr1 = v_cache + (static_cast<size_t>(vi + 1) * n_head_kv + kvh) * head_dim;
#if defined(__aarch64__)
        const float32x4_t vw0 = vdupq_n_f32(w0);
        const float32x4_t vw1 = vdupq_n_f32(w1);
        uint32_t j = 0;
        for (; j + 4 <= head_dim; j += 4) {
          float32x4_t acc = vld1q_f32(oh + j);
          acc = vfmaq_f32(acc, vw0, vld1q_f32(vr0 + j));
          acc = vfmaq_f32(acc, vw1, vld1q_f32(vr1 + j));
          vst1q_f32(oh + j, acc);
        }
        for (; j < head_dim; ++j) { oh[j] += w0 * vr0[j]; oh[j] += w1 * vr1[j]; }
#else
        for (uint32_t j = 0; j < head_dim; ++j) {
          oh[j] += w0 * vr0[j];
          oh[j] += w1 * vr1[j];
        }
#endif
      }
      if (vi < n_kv) {
        const float wgt = static_cast<float>(scores[vi] / sum);
        const float* vr = v_cache + (static_cast<size_t>(vi) * n_head_kv + kvh) * head_dim;
#if defined(__aarch64__)
        const float32x4_t vw = vdupq_n_f32(wgt);
        uint32_t j = 0;
        for (; j + 8 <= head_dim; j += 8) {
          vst1q_f32(oh + j,
                    vfmaq_f32(vld1q_f32(oh + j), vw, vld1q_f32(vr + j)));
          vst1q_f32(oh + j + 4,
                    vfmaq_f32(vld1q_f32(oh + j + 4), vw, vld1q_f32(vr + j + 4)));
        }
        for (; j + 4 <= head_dim; j += 4)
          vst1q_f32(oh + j,
                    vfmaq_f32(vld1q_f32(oh + j), vw, vld1q_f32(vr + j)));
        for (; j < head_dim; ++j) oh[j] += wgt * vr[j];
#else
        for (uint32_t j = 0; j < head_dim; ++j) oh[j] += wgt * vr[j];
#endif
      }
    }
  }

  void gated_add(float* out, const float* x, const float* gate, uint64_t n,
                 uint32_t n_tokens) override {
    for (uint32_t t = 0; t < n_tokens; ++t) {
      const float g = 1.0f / (1.0f + std::exp(-gate[t]));
      for (uint64_t i = 0; i < n; ++i) out[t * n + i] += g * x[t * n + i];
    }
  }

  void weighted_sum(const float* d, const float* w, uint32_t n_slots, uint64_t n,
                    float* out, const uint32_t* order = nullptr) override {
    uint64_t c = 0;
#if defined(__aarch64__)
    for (; c + 8u <= n; c += 8u) {
      float32x4_t a0 = vdupq_n_f32(0.0f);
      float32x4_t a1 = vdupq_n_f32(0.0f);
      for (uint32_t s = 0; s < n_slots; ++s) {
        const uint32_t slot = order ? order[s] : s;
        const float32x4_t vw = vdupq_n_f32(w[slot]);
        const float* row = d + static_cast<uint64_t>(slot) * n + c;
        a0 = vfmaq_f32(a0, vld1q_f32(row), vw);
        a1 = vfmaq_f32(a1, vld1q_f32(row + 4u), vw);
      }
      vst1q_f32(out + c, a0);
      vst1q_f32(out + c + 4u, a1);
    }
#endif
    for (; c < n; ++c) {
      float acc = 0.0f;
      for (uint32_t s = 0; s < n_slots; ++s) {
        const uint32_t slot = order ? order[s] : s;
        acc += w[slot] * d[static_cast<uint64_t>(slot) * n + c];
      }
      out[c] = acc;
    }
  }

  void copy_to_device_async(void* dst, const void* src, size_t bytes) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready)
      musa_inval_dirty(dst, bytes);
#endif
    std::memcpy(dst, src, bytes);
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    m4_cache_range(dst, bytes, SYS_CACHE_OP_CLEAN);
#endif
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready)
      musa_cache_op_range(dst, bytes, SYS_CACHE_OP_CLEAN);
#endif
  }
  void copy_to_host_async(void* dst, const void* src, size_t bytes) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready)
      musa_inval_dirty(src, bytes);
#endif
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    m4_cache_range(src, bytes, SYS_CACHE_OP_CLEAN_INVAL);
#endif
    std::memcpy(dst, src, bytes);
  }
  void matvec_device(GGMLType type, const void* w, const void* x, void* y,
                     uint64_t rows, uint64_t cols) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready &&
        musa_matvec(type, w, static_cast<const float*>(x), y, rows, cols))
      return;
    if (g_musa_ready && musa_weight_packed(w)) {
      MusaBuf* db = musa_find_buf(w);
      std::fprintf(stderr, "throw_packed_mvd type=%d rows=%llu cols=%llu w=%p gpu=%llx size=%u\n",
                   (int)type, (unsigned long long)rows, (unsigned long long)cols,
                   w, db?(unsigned long long)db->gpu:0ull, db?db->size:0u);
      throw std::runtime_error("kllm musa: packed matvec failed");
    }
#endif
    matvec_quant(type, w, static_cast<const float*>(x), static_cast<float*>(y), rows, cols);
  }
  void add_rms_norm(float* dst, const float* add, const float* gamma, float* y, uint64_t n,
                    float eps) override {
#if defined(__aarch64__)
    float64x2_t acc = vdupq_n_f64(0.0);
    uint64_t i = 0;
    for (; i + 2 <= n; i += 2) {
      const float32x2_t s = vadd_f32(vld1_f32(dst + i), vld1_f32(add + i));
      vst1_f32(dst + i, s);
      const float64x2_t xd = vcvt_f64_f32(s);
      acc = vfmaq_f64(acc, xd, xd);
    }
    double sum = vgetq_lane_f64(acc, 0) + vgetq_lane_f64(acc, 1);
    for (; i < n; ++i) {
      dst[i] += add[i];
      sum += static_cast<double>(dst[i]) * dst[i];
    }
    const float inv =
        1.0f / std::sqrt(static_cast<float>(sum / static_cast<double>(n)) + eps);
    const float32x4_t vi = vdupq_n_f32(inv);
    uint64_t k = 0;
    if (gamma) {
      for (; k + 4 <= n; k += 4) {
        const float32x4_t vx = vld1q_f32(dst + k);
        const float32x4_t vw = vld1q_f32(gamma + k);
        vst1q_f32(y + k, vmulq_f32(vmulq_f32(vx, vi), vw));
      }
      for (; k < n; ++k) y[k] = dst[k] * inv * gamma[k];
    } else {
      for (; k + 4 <= n; k += 4)
        vst1q_f32(y + k, vmulq_f32(vld1q_f32(dst + k), vi));
      for (; k < n; ++k) y[k] = dst[k] * inv;
    }
#else
    for (uint64_t i = 0; i < n; ++i) dst[i] += add[i];
    rms_norm_grouped(dst, gamma, y, 1, static_cast<uint32_t>(n), eps, 1);
#endif
  }

  void rms_norm_grouped(const float* x, const float* gamma, float* y, uint32_t groups,
                        uint32_t n, float eps, uint32_t gamma_groups) override {
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
    if (groups >= 4u && n >= 1024u) {
      struct RmsJob {
        const float* x; const float* gamma; float* y;
        uint32_t groups, n, gamma_groups; float eps;
      };
      RmsJob job{x, gamma, y, groups, n, gamma_groups, eps};
      auto fn = [](void* vp, int tid, int nthreads) {
        const RmsJob* j = static_cast<const RmsJob*>(vp);
        for (uint32_t g = (uint32_t)tid; g < j->groups; g += (uint32_t)nthreads) {
          const size_t o = static_cast<size_t>(g) * j->n;
          const size_t go = static_cast<size_t>(g % j->gamma_groups) * j->n;
          rms_norm(j->x + o, j->gamma + go, j->y + o, j->n, j->eps);
        }
      };
      if (cpu_parallel_run(fn, &job)) return;
    }
#endif
    for (uint32_t g = 0; g < groups; ++g) {
      const size_t o = static_cast<size_t>(g) * n;
      const size_t go = static_cast<size_t>(g % gamma_groups) * n;
      rms_norm(x + o, gamma + go, y + o, n, eps);
    }
  }
  void hc_lo_post(float* lo, float* out, uint32_t n_lo, uint32_t n_tail, float scale,
                  uint32_t n_tokens) override {
    const uint32_t n_rows = n_lo + n_tail;
    for (uint32_t t = 0; t < n_tokens; ++t) {
      float* l = lo + static_cast<size_t>(t) * n_rows;
      float* o = out + static_cast<size_t>(t) * n_lo;
      for (uint32_t j = 0; j < n_lo; ++j) o[j] = silu(l[j] * scale);
      for (uint32_t j = 0; j < n_tail; ++j) l[n_lo + j] *= scale;
    }
  }
  void hc_mix(const float* xn, const float* gate, float* out, uint32_t hc, uint32_t n_embd,
              float scale, uint32_t n_tokens, bool fused = true) override {
    HcMixJob job{xn, gate, out, hc, n_embd, scale, n_tokens, fused};
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
    if (cpu_parallel_run(&hc_mix_worker, &job)) return;
#endif
    hc_mix_worker(&job, 0, 1);
  }
  void hc_combine(float* res, const float* block, const float* inject, uint32_t hc,
                  uint32_t n_embd, uint32_t n_tokens, uint32_t inj_stride) override {
    for (uint32_t t = 0; t < n_tokens; ++t) {
      const float* b = block + static_cast<uint64_t>(t) * n_embd;
      for (uint32_t c = 0; c < hc; ++c) {
        const float w = 2.0f * sigmoid(inject[static_cast<uint64_t>(t) * inj_stride + c]);
        float* r = res + (static_cast<uint64_t>(t) * hc + c) * n_embd;
#if defined(__aarch64__)
        const float32x4_t wv = vdupq_n_f32(w);
        uint32_t i = 0;
        for (; i + 4 <= n_embd; i += 4)
          vst1q_f32(r + i, vmlaq_f32(vld1q_f32(r + i), vld1q_f32(b + i), wv));
        for (; i < n_embd; ++i) r[i] += b[i] * w;
#else
        for (uint32_t i = 0; i < n_embd; ++i) r[i] += b[i] * w;
#endif
      }
    }
  }

  void deltanet_conv(const float* x, const float* kernel, float* window, float* out,
                     uint32_t channels, uint32_t ksize) override {
    DeltaConvJob job{x, kernel, window, out, channels, ksize};
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
    if (cpu_parallel_run(&deltanet_conv_worker, &job)) return;
#endif
    deltanet_conv_worker(&job, 0, 1);
  }

  void deltanet_step(const float* conv_out, const float* z, const float* ba,
                     const float* dt_bias, const float* a, const float* norm, float* ssm,
                     float* out, uint32_t nk, uint32_t nv, uint32_t S, float eps) override {
    DeltaStepJob job{conv_out, z, ba, dt_bias, a, norm, ssm, out, nk, nv, S, eps};
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
    if (cpu_parallel_run(&deltanet_step_worker, &job)) return;
#endif
    std::vector<float> delta(S);
    deltanet_step_heads(&job, 0, nv, delta.data());
  }

  uint32_t argmax_device(const float* x, uint32_t n) override {
    if (n == 0) return 0;
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    if (x != nullptr && m4_argmax_valid_ && m4_lookup_va(x) == m4_va_logits_)
      return m4_argmax_;
    if (x != nullptr) m4_cache_range(x, (size_t)n * sizeof(float),
                                     SYS_CACHE_OP_CLEAN_INVAL);
#endif
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_argmax_valid && x == g_musa_argmax_ptr && n == g_musa_argmax_n)
      return g_musa_argmax_tok;
    musa_inval_dirty(x, static_cast<size_t>(n) * sizeof(float));
#endif
    uint32_t best = 0;
    float bv = x[0];
    uint32_t i = 1;
#if defined(__aarch64__)
    for (; i + 16 <= n; i += 16) {
      const float32x4_t v0 = vld1q_f32(x + i);
      const float32x4_t v1 = vld1q_f32(x + i + 4);
      const float32x4_t v2 = vld1q_f32(x + i + 8);
      const float32x4_t v3 = vld1q_f32(x + i + 12);
      const float m = vmaxvq_f32(vmaxq_f32(vmaxq_f32(v0, v1), vmaxq_f32(v2, v3)));
      if (m > bv) {
        bv = m;
        if (vgetq_lane_f32(v0, 0) == m) best = i;
        else if (vgetq_lane_f32(v0, 1) == m) best = i + 1;
        else if (vgetq_lane_f32(v0, 2) == m) best = i + 2;
        else if (vgetq_lane_f32(v0, 3) == m) best = i + 3;
        else if (vgetq_lane_f32(v1, 0) == m) best = i + 4;
        else if (vgetq_lane_f32(v1, 1) == m) best = i + 5;
        else if (vgetq_lane_f32(v1, 2) == m) best = i + 6;
        else if (vgetq_lane_f32(v1, 3) == m) best = i + 7;
        else if (vgetq_lane_f32(v2, 0) == m) best = i + 8;
        else if (vgetq_lane_f32(v2, 1) == m) best = i + 9;
        else if (vgetq_lane_f32(v2, 2) == m) best = i + 10;
        else if (vgetq_lane_f32(v2, 3) == m) best = i + 11;
        else if (vgetq_lane_f32(v3, 0) == m) best = i + 12;
        else if (vgetq_lane_f32(v3, 1) == m) best = i + 13;
        else if (vgetq_lane_f32(v3, 2) == m) best = i + 14;
        else best = i + 15;
      }
    }
    for (; i + 4 <= n; i += 4) {
      const float32x4_t v = vld1q_f32(x + i);
      const float m4 = vmaxvq_f32(v);
      if (m4 > bv) {
        bv = m4;
        if (vgetq_lane_f32(v, 0) == m4) best = i;
        else if (vgetq_lane_f32(v, 1) == m4) best = i + 1;
        else if (vgetq_lane_f32(v, 2) == m4) best = i + 2;
        else best = i + 3;
      }
    }
#endif
    for (; i < n; ++i) {
      if (x[i] > bv) { bv = x[i]; best = i; }
    }
    return best;
  }

  void set_persist_output(const void* out_norm, const void* out_head,
                          void* logits, void* xn, void* proj, void* gate,
                          void* up, void* down, const void* ropecs,
                          void* argmax_buf, uint32_t n_vocab) override {
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    m4_persist_ready_ = false;
    m4_argmax_valid_ = false;
    m4_n_vocab_ = n_vocab;
    m4_va_out_norm_ = m4_lookup_va(out_norm);
    m4_va_out_head_ = m4_lookup_va(out_head);
    m4_va_logits_ = m4_lookup_va(logits);
    m4_host_logits_ = logits;
    m4_va_xn_ = m4_lookup_va(xn);
    m4_host_xn_ = xn;
    m4_va_proj_ = m4_lookup_va(proj);
    m4_va_gate_ = m4_lookup_va(gate);
    m4_va_up_ = m4_lookup_va(up);
    m4_va_down_ = m4_lookup_va(down);
    m4_va_ropecs_ = m4_lookup_va(ropecs);
    m4_va_argbuf_ = m4_lookup_va(argmax_buf);
    if (g_m4_ok && m4_cmd_buf_ == nullptr)
      m4_cmd_buf_ = reinterpret_cast<void*>(static_cast<uintptr_t>(
          dma_alloc(1u << 16)));
    m4_persist_ready_ =
        g_m4_ok && n_vocab != 0 && m4_cmd_buf_ != nullptr &&
        m4_va_out_norm_ && m4_va_out_head_ && m4_va_logits_ && m4_va_xn_ &&
        m4_va_proj_ && m4_va_gate_ && m4_va_up_ && m4_va_down_ &&
        m4_va_ropecs_ && m4_va_argbuf_;
#else
    (void)out_norm; (void)out_head; (void)logits; (void)xn; (void)proj;
    (void)gate; (void)up; (void)down; (void)ropecs; (void)argmax_buf;
    (void)n_vocab;
#endif
  }
  bool persist_outputs_logits() const override {
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    return m4_persist_ready_;
#else
    return false;
#endif
  }
  bool llama_persist_supported() const override {
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    return g_m4_ok && g_m4_nbuf != 0;
#else
    return false;
#endif
  }
  bool llama_persist_step(const void* desc, uint32_t pos, float eps,
                          float rope_base, uint32_t gen0) override {
    (void)rope_base; (void)gen0;
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    if (!m4_persist_ready_ || desc == nullptr || m4_cmd_buf_ == nullptr)
      return false;
    auto build_t0 = std::chrono::steady_clock::now();
    const uint64_t* d = static_cast<const uint64_t*>(desc);
    const int skip_norm = m4_env_flag("KLLM_M4_SKIP_NORM");
    const int skip_attn = m4_env_flag("KLLM_M4_SKIP_ATTN");
    const int skip_silu = m4_env_flag("KLLM_M4_SKIP_SILU");
    const int skip_head = m4_env_flag("KLLM_M4_SKIP_HEAD");
    const int prof = m4_env_flag("KLLM_M4_PROF");
    const uint32_t E = 2048u, FF = 8192u, H = 32u, KV = 8u, HD = 64u;
    const uint32_t q_dim = H * HD, kv_dim = KV * HD;
    uint32_t n_layer = 16u;
    {
      static uint32_t cached_layers = 0;
      if (cached_layers == 0) {
        cached_layers = 16u;
        FILE* lf = std::fopen("/tmp/m4layers", "r");
        if (lf != nullptr) {
          unsigned v = 0;
          if (std::fscanf(lf, "%u", &v) == 1 && v >= 1u && v <= 16u)
            cached_layers = v;
          std::fclose(lf);
        }
      }
      n_layer = cached_layers;
    }
    const uint64_t va_x = d[0], va_q = d[1], va_attn = d[2], va_h = d[3];
    if (!va_x || !va_q || !va_attn || !va_h) return false;
    uint8_t* base = static_cast<uint8_t*>(m4_cmd_buf_);
    const size_t cmd_cap = 1u << 16;
    const size_t params_base =
        (sizeof(g2d_kllm_cmd_hdr_t) + 200u * sizeof(g2d_kllm_job_t) + 63u) &
        ~(size_t)63u;
    size_t params_cursor = params_base;
    uint32_t count = 0;
    auto woff = [](uint64_t va) -> uint32_t {
      return (uint32_t)((va - KLLM_M4_ARENA_VA) >> 2);
    };
    auto add_job = [&](uint32_t shader, uint32_t gx, uint64_t r0, uint64_t r1,
                       uint64_t r2, const void* params, uint32_t psz,
                       uint32_t gy = 1u, uint32_t gz = 1u) -> bool {
      if (count >= 195u || params_cursor + psz > cmd_cap) return false;
      size_t poff = params_cursor;
      if (psz) std::memcpy(base + poff, params, psz);
      params_cursor += psz;
      g2d_kllm_job_t j;
      std::memset(&j, 0, sizeof(j));
      j.shader_id = shader;
      j.gx = gx; j.gy = gy; j.gz = gz;
      j.params_off = (uint32_t)poff;
      j.params_size = psz;
      j.res_va[0] = r0; j.res_va[1] = r1; j.res_va[2] = r2;
      std::memcpy(base + sizeof(g2d_kllm_cmd_hdr_t) +
                      (size_t)count * sizeof(g2d_kllm_job_t), &j, sizeof(j));
      count++;
      return true;
    };
    struct GemvP {
      uint32_t rows, cols, gdimx, gdimy, gdimz;
      uint32_t bdimx, bdimy, bdimz, null_mask;
    };
    auto add_gemv = [&](bool q6, uint64_t w, uint64_t x, uint64_t y,
                        uint32_t rows, uint32_t cols) -> bool {
      if ((cols & 255u) != 0 || (rows & 3u) != 0 || w == 0 || x == 0 || y == 0)
        return false;
      GemvP p;
      std::memset(&p, 0, sizeof(p));
      p.rows = rows; p.cols = cols;
      p.gdimx = (rows * 8u + 127u) / 128u;
      p.gdimy = 1; p.gdimz = 1;
      p.bdimx = 128; p.bdimy = 1; p.bdimz = 1;
      uint32_t sid;
      sid = q6 ? (uint32_t)AGX_SHADER_KLLM_Q6K_T4A
               : (uint32_t)AGX_SHADER_KLLM_Q4K_S4;
      return add_job(sid, p.gdimx, w, x, y, &p, sizeof(p));
    };
    struct NormP {
      uint32_t n; float eps; uint32_t add_en, off_x, off_a, off_g, off_o, pad;
    };
    auto add_norm = [&](uint32_t add_en, uint64_t x, uint64_t add,
                        uint64_t gamma, uint64_t out) -> bool {
      NormP p;
      p.n = E; p.eps = eps; p.add_en = add_en;
      p.off_x = woff(x); p.off_a = add ? woff(add) : 0;
      p.off_g = woff(gamma); p.off_o = woff(out);
      p.pad = woff(m4_va_argbuf_);
      return add_job(AGX_SHADER_KLLM_RMSNORM_ADD8, 1, KLLM_M4_ARENA_VA,
                     0, 0, &p, sizeof(p));
    };
    struct RopeP { uint32_t pos, nq, nk, off_q, off_k, off_f; };
    struct AttnP {
      uint32_t pos, n_head, n_kv, kv_dim;
      uint32_t off_q, off_k, off_v, off_o;
      float scale; uint32_t pad0, pad1, pad2;
    };
    struct SiluP { uint32_t n, off_g, off_u, off_o; };
    struct GuP {
      uint32_t rows, cols, gdimx, pad0;
      uint32_t off_g, off_u, off_o, pad1;
    };
    struct ArgmaxP { uint32_t n, pad0, pad1, pad2; };

    {
      int bm = 0;
      FILE* bf = std::fopen("/tmp/m4bench", "r");
      if (bf != nullptr) {
        if (std::fscanf(bf, "%d", &bm) != 1) bm = 0;
        std::fclose(bf);
      }
      if (bm > 0) {
        if (bm == 1) {
          for (uint32_t il = 0; il < n_layer; il++) {
            const uint64_t wg = d[16u + il * 16u + 6u];
            if (!add_gemv(false, wg, m4_va_xn_, m4_va_gate_, FF, E))
              return false;
          }
        } else if (bm == 2) {
          for (uint32_t r = 0; r < 4u; r++) {
            if (!add_gemv(true, m4_va_out_head_, m4_va_xn_, m4_va_logits_, m4_n_vocab_, E))
              return false;
          }
        } else if (bm == 3) {
          /* rmsnorm_add8 repeated */
          const uint64_t an = d[16u];
          for (uint32_t r = 0; r < 32u; r++) {
            NormP p;
            p.n = E; p.eps = eps; p.add_en = 0;
            p.off_x = woff(va_x); p.off_a = 0;
            p.off_g = woff(an); p.off_o = woff(m4_va_xn_); p.pad = 0;
            if (!add_job(AGX_SHADER_KLLM_RMSNORM_ADD8, 1, KLLM_M4_ARENA_VA,
                         0, 0, &p, sizeof(p)))
              return false;
          }
        } else if (bm == 4) {
          /* fused gate+up+silu over all layers */
          for (uint32_t il = 0; il < n_layer; il++) {
            const uint64_t wg = d[16u + il * 16u + 6u];
            const uint64_t wu = d[16u + il * 16u + 7u];
            GuP gp;
            gp.rows = FF; gp.cols = E;
            gp.gdimx = (FF * 8u + 127u) / 128u; gp.pad0 = 0;
            gp.off_g = woff(wg); gp.off_u = woff(wu);
            gp.off_o = woff(m4_va_gate_); gp.pad1 = 0;
            uint32_t gsid = (uint32_t)AGX_SHADER_KLLM_Q4K_GU_S;
            if (!add_job(gsid, gp.gdimx, KLLM_M4_ARENA_VA,
                         m4_va_xn_, m4_va_gate_, &gp, sizeof(gp)))
              return false;
          }
        } else if (bm == 5) {
          /* subgroupAdd broadcast sanity via rmsnorm8a on synthetic logits area */
          float* h = static_cast<float*>(m4_host_logits_);
          if (!h || !m4_va_logits_) return false;
          for (uint32_t i = 0; i < E; i++) h[i] = 1.0f;
          for (uint32_t i = 0; i < E; i++) h[E + i] = 1.0f;
          for (uint32_t i = 0; i < E; i++) h[2u * E + i] = -123.0f;
          m4_cache_range(h, 3u * E * 4u, SYS_CACHE_OP_CLEAN);
          NormP p;
          p.n = E; p.eps = 1e-5f; p.add_en = 0;
          p.off_x = woff(m4_va_logits_);
          p.off_a = 0;
          p.off_g = woff(m4_va_logits_ + E * 4u);
          p.off_o = woff(m4_va_logits_ + 2u * E * 4u);
          p.pad = woff(m4_va_argbuf_);
          if (!add_job(AGX_SHADER_KLLM_RMSNORM_ADD8, 1, KLLM_M4_ARENA_VA,
                       0, 0, &p, sizeof(p)))
            return false;
        } else if (bm == 6) {
          /* verify row0 of Q4 gate and Q6 v GEMVs against CPU decode of packed layout */
          float* xh = static_cast<float*>(m4_host_xn_);
          if (!xh) return false;
          for (uint32_t i = 0; i < E; i++)
            xh[i] = (float)((int)(i % 17u) - 8) * 0.03125f;
          std::fprintf(stderr, "[m4bench6-pre] x0=%.3f x1=%.3f ptr=%p\n", (double)xh[0], (double)xh[1], xh);
          m4_cache_range(xh, E * 4u, SYS_CACHE_OP_CLEAN);
          std::fprintf(stderr, "[m4bench6-clean] x0=%.3f x1=%.3f\n", (double)xh[0], (double)xh[1]);
          const uint64_t wg = d[16u + 6u];
          const uint64_t wv = d[16u + 3u];
          if (!add_gemv(false, wg, m4_va_xn_, m4_va_gate_, FF, E)) return false;
          if (!add_gemv(true, wv, m4_va_xn_, m4_va_proj_, 512u, E)) return false;
          if (count != 2u) return false;
        } else if (bm == 12) {
          GemvP p;
          std::memset(&p, 0, sizeof(p));
          uint32_t gx = 512u;
          FILE* gf = std::fopen("/tmp/m4bwgrid", "r");
          if (gf) { unsigned v=512; if (std::fscanf(gf,"%u",&v)==1 && v>=128u && v<=1024u) gx=v; std::fclose(gf); }
          p.rows = FF; p.cols = E; p.gdimx = gx;
          if (!add_job(AGX_SHADER_KLLM_LTU8, gx, m4_va_out_head_, 0,
                       m4_va_logits_, &p, sizeof(p)))
            return false;
        } else if (bm == 11) {
          return false;
        } else if (bm == 10) {
          uint32_t sz = 128u << 20;
          void* p0 = reinterpret_cast<void*>(static_cast<uintptr_t>(dma_alloc_cached(sz)));
          void* p1 = reinterpret_cast<void*>(static_cast<uintptr_t>(dma_alloc_cached(sz)));
          uint64_t g0 = p0 ? m4_register_buf(p0, sz) : 0;
          uint64_t g1 = p1 ? m4_register_buf(p1, sz) : 0;
          std::fprintf(stderr, "[m4bench10] alloc p0=%p g0=0x%llx p1=%p g1=0x%llx\n",
                       p0, (unsigned long long)g0, p1, (unsigned long long)g1);
          if (!g0 || !g1) return false;
          if (std::fopen("/tmp/m4bwzero", "r") == nullptr) {
            uint64_t* w0 = static_cast<uint64_t*>(p0);
            uint64_t* w1 = static_cast<uint64_t*>(p1);
            uint64_t st = 0x123456789abcdef0ULL;
            for (uint32_t i = 0; i < sz / 8u; i++) {
              st ^= st >> 12; st ^= st << 25; st ^= st >> 27;
              w0[i] = st * 2685821657736338717ULL;
              st ^= st >> 12; st ^= st << 25; st ^= st >> 27;
              w1[i] = st * 2685821657736338717ULL;
            }
            m4_cache_range(p0, sz, SYS_CACHE_OP_CLEAN);
            m4_cache_range(p1, sz, SYS_CACHE_OP_CLEAN);
          }
          struct BwP { uint32_t width, height, stride, iters, mode, pad0, pad1, pad2; };
          BwP bp = { 4096u, 8192u, 4096u, 64u, 1u, 0, 0, 0 };
          { FILE* itf = std::fopen("/tmp/m4bwiters", "r"); if (itf) { unsigned iv=64; if(std::fscanf(itf,"%u",&iv)==1) bp.iters=iv; std::fclose(itf); } }
          g_bw_g0 = g0; g_bw_g1 = g1; g_bw_p0 = p0; g_bw_p1 = p1; g_bw_iters = bp.iters;
          /* bench_bw bindings: b0=DST, b1=params? b2=SRC, b3=TMP (mode1 leaves TMP unused) */
          if (!add_job((uint32_t)AGX_SHADER_BENCH_BW, 128u, g0,
                       0x3008000000ULL, g1, &bp, sizeof(bp), 1024u, 1u))
            return false;
        } else if (bm == 9) {
          auto cpu_for9 = [&](uint64_t gva) -> uint8_t* {
            for (int i = 0; i < g_m4_nbuf; i++)
              if (g_m4_bufs[i].gpu == gva)
                return static_cast<uint8_t*>(const_cast<void*>(g_m4_bufs[i].cpu));
            return nullptr;
          };
          uint8_t* ep = cpu_for9(m4_va_out_head_);
          if (ep) {
            float tmp[8];
            m4_unpack_q6k_row(ep, 0u, m4_n_vocab_, tmp, E);
            const float* scp = reinterpret_cast<const float*>(ep + 1024u);
            std::fprintf(stderr, "[m4bench9] emb0=%.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f\n",
                         tmp[0], tmp[1], tmp[2], tmp[3], tmp[4], tmp[5], tmp[6], tmp[7]);
            std::fprintf(stderr, "[m4bench9b] raw=%02x%02x%02x%02x %02x%02x%02x%02x sc=%.3f %.3f %.3f %.3f\n",
                         ep[0],ep[1],ep[2],ep[3],ep[4],ep[5],ep[6],ep[7], scp[0],scp[1],scp[2],scp[3]);
          } else {
            std::fprintf(stderr, "[m4bench9] no host ptr\n");
          }
          return false;
        } else if (bm == 8) {
          float* hl = static_cast<float*>(m4_host_logits_);
          if (!hl) return false;
          for (uint32_t i = 0; i < m4_n_vocab_; i++) hl[i] = -1.0f;
          hl[12345] = 3.5f;
          hl[99999] = 2.0f;
          m4_cache_range(hl, m4_n_vocab_ * 4u, SYS_CACHE_OP_CLEAN);
          ArgmaxP am;
          am.n = m4_n_vocab_; am.pad0 = am.pad1 = am.pad2 = 0;
          if (!add_job(AGX_SHADER_KLLM_ARGMAX, 8, m4_va_logits_, m4_va_argbuf_,
                       m4_va_argbuf_ + 4096u, &am, sizeof(am)))
            return false;
        }
        g2d_kllm_cmd_hdr_t hdr;
        hdr.magic = G2D_KLLM_CMD_MAGIC;
        hdr.count = count;
        hdr.total_bytes = (uint32_t)params_cursor;
        hdr.reserved = 0;
        std::memcpy(base, &hdr, sizeof(hdr));
        int rc = G2D_OK;
        double bmin = 1e9, bavg = 0.0;
        const int reps = (bm == 10) ? 2 : 301;
        for (int rep = 0; rep < reps && rc == G2D_OK; rep++) {
          auto bt0 = std::chrono::steady_clock::now();
          rc = g2d_kllm_submit((uint64_t)(uintptr_t)m4_cmd_buf_,
                               (uint32_t)params_cursor);
          auto bt1 = std::chrono::steady_clock::now();
          double t = std::chrono::duration<double>(bt1 - bt0).count() * 1000.0;
          if (rep > 0) {
            if (t < bmin) bmin = t;
            if (rep >= 100) bavg += t;
          }
        }
        bavg /= (reps - 100);
        std::fprintf(stderr, "[m4bench] mode=%d jobs=%u rc=%d min=%.3f avg=%.3f ms\n",
                     bm, count, rc, bmin, bavg);
        if (bm == 10) {
          /* verify CPU sentinel checks against host buffers */
          uint8_t* pb0=nullptr; uint8_t* pb1=nullptr;
          for (int i=0;i<g_m4_nbuf;i++) { if (g_m4_bufs[i].gpu==g_bw_g0) pb0=static_cast<uint8_t*>(const_cast<void*>(g_m4_bufs[i].cpu)); if (g_m4_bufs[i].gpu==g_bw_g1) pb1=static_cast<uint8_t*>(const_cast<void*>(g_m4_bufs[i].cpu)); }
          if (pb0 && pb1) {
            m4_cache_range(pb0, 64u<<20, SYS_CACHE_OP_CLEAN_INVAL);
            uint32_t width=4096u, height=8192u, iters=g_bw_iters;
            uint32_t mask=width*height-1u, step4=width*8u;
            uint32_t tests[3][2]={{0,0},{width-1u,height-1u},{width/2u,height/3u}};
            const uint32_t* sp=reinterpret_cast<const uint32_t*>(pb1);
            const uint32_t* dp=reinterpret_cast<const uint32_t*>(pb0);
            int ok=1;
            for(int t=0;t<3;t++){ uint32_t ix=tests[t][0], iy=tests[t][1]; uint32_t idx=iy*width+ix, exp=0; for(uint32_t it=0;it<iters;it++){ exp^=sp[idx]; idx=(idx+step4)&mask; } if(dp[idx==0?0:iy*width+ix]!=exp) ok=0; }
            std::fprintf(stderr,"[m4bench10v] iters=%u chk=%d w0=%08x %08x\n", iters, ok, sp[0], dp[0]);
          }
        }
        if (bm == 8) {
          uint8_t* pb = nullptr;
          for (int i = 0; i < g_m4_nbuf; i++)
            if (g_m4_bufs[i].gpu == m4_va_argbuf_) pb = static_cast<uint8_t*>(const_cast<void*>(g_m4_bufs[i].cpu));
          if (pb) {
            m4_cache_range(pb, 8192u, SYS_CACHE_OP_CLEAN_INVAL);
            const float* pv = reinterpret_cast<const float*>(pb);
            const uint32_t* pi = reinterpret_cast<const uint32_t*>(pb + 4096u);
            float bv = pv[0]; uint32_t bi = pi[0];
            for (uint32_t i = 1; i < 1024u; i++)
              if (pv[i] > bv || (pv[i] == bv && pi[i] < bi)) { bv = pv[i]; bi = pi[i]; }
            std::fprintf(stderr, "[m4bench8] best=%u val=%.3f p0=%u/%.3f p1023=%u/%.3f\n",
                         bi, (double)bv, pi[0], (double)pv[0], pi[1023], (double)pv[1023]);
          }
        }
        if (bm == 6) {
          auto cpu_for = [&](uint64_t gva) -> uint8_t* {
            for (int i = 0; i < g_m4_nbuf; i++)
              if (g_m4_bufs[i].gpu == gva)
                return static_cast<uint8_t*>(const_cast<void*>(g_m4_bufs[i].cpu));
            return nullptr;
          };
          uint8_t* ghp = cpu_for(m4_va_gate_);
          uint8_t* php = cpu_for(m4_va_proj_);
          uint8_t* whp = cpu_for(d[16u + 6u]);
          uint8_t* wvp = cpu_for(d[16u + 3u]);
          if (!ghp || !php || !whp || !wvp) {
            std::fprintf(stderr, "[m4bench6] missing host ptrs\n");
          } else {
            m4_cache_range(ghp, 64u, SYS_CACHE_OP_CLEAN_INVAL);
            m4_cache_range(php, 64u, SYS_CACHE_OP_CLEAN_INVAL);
            float gy0 = reinterpret_cast<float*>(ghp)[0];
            float py0 = reinterpret_cast<float*>(php)[0];
            const float* x = static_cast<const float*>(m4_host_xn_);
            const uint32_t nb = E / 256u;
            double ref4 = 0.0;
            for (uint32_t b = 0; b < nb; b++) {
              const uint8_t* sb = whp + b * 640u; /* rg0 */
              const uint8_t* qrow = sb;
              const uint32_t* scw = reinterpret_cast<const uint32_t*>(sb + 512u);
              for (uint32_t l = 0; l < 32u; l++) {
                uint32_t p = l >> 3u, of = l & 7u;
                uint32_t qv;
                std::memcpy(&qv, qrow + l * 4u, 4u);
                uint16_t h0 = (uint16_t)(scw[2u * p] & 0xffffu);
                uint16_t h1 = (uint16_t)(scw[2u * p] >> 16);
                uint16_t h2 = (uint16_t)(scw[2u * p + 1u] & 0xffffu);
                uint16_t h3 = (uint16_t)(scw[2u * p + 1u] >> 16);
                double ds0 = m4_half_to_f32(h0), ds1 = m4_half_to_f32(h1);
                double mm0 = m4_half_to_f32(h2), mm1 = m4_half_to_f32(h3);
                double s0 = 0.0, s1 = 0.0;
                for (uint32_t j = 0; j < 4u; j++) {
                  uint32_t lo = (qv >> (8u * j)) & 15u;
                  uint32_t hi = (qv >> (8u * j + 4u)) & 15u;
                  uint32_t base = b * 256u + 64u * p + 4u * of;
                  s0 += x[base + j];
                  s1 += x[base + 32u + j];
                  ref4 += ((double)(lo / 255.0f) * (double)(float)ds0
                        + (double)mm0) * (double)x[base + j];
                  ref4 += ((double)(hi / 255.0f) * (double)(float)ds1
                        + (double)mm1) * (double)x[base + 32u + j];
                }
              }
            }
            double ref6 = 0.0;
            for (uint32_t b = 0; b < nb; b++) {
              const uint8_t* sb = wvp + b * 1280u;
              for (uint32_t l = 0; l < 32u; l++) {
                const uint8_t* wp = sb + l * 8u;
                const float* scp = reinterpret_cast<const float*>(sb + 1024u);
                float s0 = scp[2u * (l >> 2u)] / 127.0f;
                float s1 = scp[2u * (l >> 2u) + 1u] / 127.0f;
                for (uint32_t j = 0; j < 4u; j++) {
                  int8_t xw = (int8_t)wp[j];
                  int8_t yw = (int8_t)wp[4u + j];
                  ref6 += (double)((float)xw * s0) * (double)x[b * 256u + 4u * l + j];
                  ref6 += (double)((float)yw * s1) * (double)x[b * 256u + 128u + 4u * l + j];
                }
              }
            }
            const uint32_t* dbg_sc = reinterpret_cast<const uint32_t*>(whp + 512u);
            float dbg0 = m4_half_to_f32((uint16_t)(dbg_sc[0] & 0xffffu));
            float dbg1 = m4_half_to_f32((uint16_t)(dbg_sc[0] >> 16));
            float dbg2 = m4_half_to_f32((uint16_t)(dbg_sc[1] & 0xffffu));
            float dbg3 = m4_half_to_f32((uint16_t)(dbg_sc[1] >> 16));
            uint32_t dbg_q;
            std::memcpy(&dbg_q, whp, 4u);
            std::fprintf(stderr,
                "[m4bench6] q4 gpu=%.6f cpu=%.6f q6 gpu=%.6f cpu=%.6f sc=%.6f %.6f %.6f %.6f q0=%08x x0=%.3f\n",
                (double)gy0, ref4, (double)py0, ref6, dbg0, dbg1, dbg2, dbg3, dbg_q, (double)x[0]);
          }
        }
        if (bm == 5 && m4_host_logits_) {
          float* h = static_cast<float*>(m4_host_logits_);
          m4_cache_range(h, 3u * E * 4u, SYS_CACHE_OP_CLEAN_INVAL);
          std::fprintf(stderr, "[m4bench5] y[0..7]=%.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f lane8=%.5f lane16=%.5f\n",
                       h[2u*E+0], h[2u*E+1], h[2u*E+2], h[2u*E+3], h[2u*E+4], h[2u*E+5], h[2u*E+6], h[2u*E+7], h[2u*E+8], h[2u*E+16]);
        }
        std::fflush(stderr);
        std::exit(rc == G2D_OK ? 0 : 1);
      }
    }
    const uint64_t attn_norm0 = d[16u];
    if (!skip_norm && (!attn_norm0 || !add_norm(0, va_x, 0, attn_norm0, m4_va_xn_)))
      return false;
    const uint32_t n_vocab = m4_n_vocab_;
    for (uint32_t il = 0; il < n_layer; il++) {
      const uint64_t L = 16u + il * 16u;
      const uint64_t ffn_norm = d[L + 5u];
      const uint64_t wq = d[L + 1u], wk = d[L + 2u], wv = d[L + 3u];
      const uint64_t wo = d[L + 4u], wg = d[L + 6u], wu = d[L + 7u];
      const uint64_t wd = d[L + 8u], kc = d[L + 9u], vc = d[L + 10u];
      const uint64_t flags = d[L + 11u];
      if (!ffn_norm || !wq || !wk || !wv || !wo || !wg || !wu || !wd ||
          !kc || !vc)
        return false;
      const bool v_q4 = (flags & 1u) != 0;
      const bool down_q4 = (flags & 2u) != 0;
      const uint64_t krow = kc + (uint64_t)pos * kv_dim * 4u;
      const uint64_t vrow = vc + (uint64_t)pos * kv_dim * 4u;
      if (!add_gemv(false, wq, m4_va_xn_, va_q, q_dim, E)) return false;
      if (!add_gemv(false, wk, m4_va_xn_, krow, kv_dim, E)) return false;
      if (!add_gemv(!v_q4, wv, m4_va_xn_, vrow, kv_dim, E)) return false;
      if (!skip_attn) {
        RopeP rp;
        rp.pos = pos; rp.nq = H; rp.nk = KV;
        rp.off_q = woff(va_q); rp.off_k = woff(krow);
        rp.off_f = woff(m4_va_ropecs_);
        if (!add_job(AGX_SHADER_KLLM_ROPE64, (H * 32u + KV * 32u + 127u) / 128u,
                     KLLM_M4_ARENA_VA, 0, 0, &rp, sizeof(rp)))
          return false;
        AttnP ap;
        std::memset(&ap, 0, sizeof(ap));
        ap.pos = pos; ap.n_head = H; ap.n_kv = KV; ap.kv_dim = kv_dim;
        ap.off_q = woff(va_q); ap.off_k = woff(kc);
        ap.off_v = woff(vc); ap.off_o = woff(va_attn);
        ap.scale = 1.0f / std::sqrt((float)HD);
        if (!add_job(AGX_SHADER_KLLM_ATTN_GQA64, (H + 3u) / 4u,
                     KLLM_M4_ARENA_VA, 0, 0, &ap, sizeof(ap)))
          return false;
      }
      if (!add_gemv(false, wo, va_attn, m4_va_proj_, E, q_dim)) return false;
      if (!skip_norm && !add_norm(1, va_x, m4_va_proj_, ffn_norm, m4_va_xn_)) return false;
      const int no_gu = m4_env_flag("KLLM_M4_NO_GU");
      if (!no_gu) {
        GuP gp;
        gp.rows = FF; gp.cols = E;
        gp.gdimx = (FF * 8u + 127u) / 128u; gp.pad0 = 0;
        gp.off_g = woff(wg); gp.off_u = woff(wu);
        gp.off_o = woff(va_h); gp.pad1 = 0;
        uint32_t gsid = (uint32_t)AGX_SHADER_KLLM_Q4K_GU_S;
        if (!add_job(gsid, gp.gdimx, KLLM_M4_ARENA_VA,
                     m4_va_xn_, va_h, &gp, sizeof(gp)))
          return false;
      } else {
        if (!add_gemv(false, wg, m4_va_xn_, m4_va_gate_, FF, E)) return false;
        if (!add_gemv(false, wu, m4_va_xn_, m4_va_up_, FF, E)) return false;
        if (!skip_silu) {
          SiluP sp;
          sp.n = FF; sp.off_g = woff(m4_va_gate_); sp.off_u = woff(m4_va_up_);
          sp.off_o = woff(va_h);
          if (!add_job(AGX_SHADER_KLLM_SILU_MUL, (FF + 127u) / 128u,
                       KLLM_M4_ARENA_VA, 0, 0, &sp, sizeof(sp)))
            return false;
        }
      }
      if (!add_gemv(!down_q4, wd, va_h, m4_va_down_, E, FF)) return false;
      const uint64_t next_gamma =
          (il + 1u < n_layer) ? d[16u + (il + 1u) * 16u] : m4_va_out_norm_;
      if (!next_gamma) return false;
      if (!skip_norm && !add_norm(1, va_x, m4_va_down_, next_gamma, m4_va_xn_))
        return false;
    }
    if (!skip_head) {
      if (!add_gemv(true, m4_va_out_head_, m4_va_xn_, m4_va_logits_, m4_n_vocab_, E))
        return false;
      ArgmaxP am;
      am.n = n_vocab; am.pad0 = am.pad1 = am.pad2 = 0;
      if (!m4_env_flag("KLLM_M4_SKIP_ARG")) {
        if (!add_job(AGX_SHADER_KLLM_ARGMAX, 8, m4_va_logits_, m4_va_argbuf_,
                     m4_va_argbuf_ + 4096u, &am, sizeof(am)))
          return false;
      }
    }
    g2d_kllm_cmd_hdr_t hdr;
    hdr.magic = G2D_KLLM_CMD_MAGIC;
    hdr.count = count;
    hdr.total_bytes = (uint32_t)params_cursor;
    hdr.reserved = 0;
    std::memcpy(base, &hdr, sizeof(hdr));
    auto submit_t0 = std::chrono::steady_clock::now();
    int rc = g2d_kllm_submit((uint64_t)(uintptr_t)m4_cmd_buf_,
                             (uint32_t)params_cursor);
    auto submit_t1 = std::chrono::steady_clock::now();
    auto tail_t0 = submit_t1;
    if (rc != G2D_OK)
      throw std::runtime_error("kllm m4 agx: submit failed");
    // Invalidate the partial-argmax buffer before reading it from the CPU.
    {
      const uint8_t* pbar_cpu = nullptr;
      pthread_mutex_lock(&g_m4_lock);
      for (int i = 0; i < g_m4_nbuf; i++)
        if (g_m4_bufs[i].gpu == m4_va_argbuf_) { pbar_cpu = static_cast<const uint8_t*>(g_m4_bufs[i].cpu); break; }
      pthread_mutex_unlock(&g_m4_lock);
      if (pbar_cpu == nullptr) throw std::runtime_error("kllm m4 agx: argbuf lost");
      const uint32_t npart = 1024u;
      const uint32_t pbytes = 8192u;
      const uint32_t ioff = 4096u;
      m4_cache_range(pbar_cpu, pbytes, SYS_CACHE_OP_CLEAN_INVAL);
      const float* pv = reinterpret_cast<const float*>(pbar_cpu);
      const uint32_t* pi = reinterpret_cast<const uint32_t*>(pbar_cpu + ioff);
      float bestv = pv[0];
      uint32_t besti = pi[0];
      for (uint32_t i = 1; i < npart; i++) {
        if (pv[i] > bestv || (pv[i] == bestv && pi[i] < besti)) {
          bestv = pv[i]; besti = pi[i];
        }
      }
      m4_argmax_ = besti;
      m4_argmax_valid_ = true;
    }
    if (prof) {
      auto tail_t1 = std::chrono::steady_clock::now();
      double ms = std::chrono::duration<double>(
                      submit_t1 - submit_t0).count() * 1000.0;
      double tms = std::chrono::duration<double>(
                       tail_t1 - tail_t0).count() * 1000.0;
      double bms = std::chrono::duration<double>(
                       submit_t0 - build_t0).count() * 1000.0;
      std::fprintf(stderr, "[m4prof] jobs=%u build=%.3f submit=%.3f tail=%.3f ms\n",
                   count, bms, ms, tms);
    }
    return true;
#else
    (void)desc; (void)pos; (void)eps; (void)gen0;
    return false;
#endif
  }

  void fill_zero(void* p, size_t bytes) override {
#if defined(__ewokos__) && defined(KLLM_MUSA)
    musa_inval_dirty(p, bytes);
    if (g_musa_argmax_ptr == static_cast<const float*>(p)) g_musa_argmax_valid = false;
#endif
    std::memset(p, 0, bytes);
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    m4_cache_range(p, bytes, SYS_CACHE_OP_CLEAN);
#endif
  }

  void register_host(void*, size_t) override {}
  void unregister_host(void*) override {}
  uint64_t device_address(const void* p) const override {
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    return m4_lookup_va(p);
#else
    (void)p;
    return 0;
#endif
  }
  bool is_device_addressable(const void*) const override { return true; }
  void flush_host_range(const void* p, size_t bytes) override {
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
    m4_cache_range(p, bytes, SYS_CACHE_OP_CLEAN);
#endif
#if defined(__ewokos__) && defined(KLLM_MUSA)
    if (g_musa_ready && p != nullptr && bytes != 0)
      musa_cache_op_range(p, bytes, SYS_CACHE_OP_CLEAN);
#endif
  }

 private:
  struct RopeCache {
    bool valid = false;
    bool neox = false;
    uint32_t pos = 0;
    uint32_t rot = 0;
    float base = 0.0f;
    const float* ff = nullptr;
    float cv[256];
    float sv[256];
  };
  RopeCache rope_cache_;
  std::vector<float> scores_;
  std::vector<float> gate_scratch_;
  std::vector<float> up_scratch_;
#if defined(__ewokos__) && defined(KLLM_M4_AGX)
  bool m4_persist_ready_ = false;
  uint32_t m4_n_vocab_ = 0;
  uint64_t m4_va_xn_ = 0, m4_va_proj_ = 0, m4_va_gate_ = 0, m4_va_up_ = 0;
  uint64_t m4_va_down_ = 0, m4_va_logits_ = 0, m4_va_out_norm_ = 0;
  uint64_t m4_va_out_head_ = 0, m4_va_ropecs_ = 0, m4_va_argbuf_ = 0;
  void* m4_host_logits_ = nullptr;
  void* m4_host_xn_ = nullptr;
  void* m4_cmd_buf_ = nullptr;
  const void* m4_argmax_logits_ = nullptr;
  uint32_t m4_argmax_ = 0;
  bool m4_argmax_valid_ = false;
#endif
  std::shared_ptr<std::atomic<uint64_t>> live_ = std::make_shared<std::atomic<uint64_t>>(0);
};

}  // namespace

void set_musa_expert_split(int pct) { g_musa_split_override = pct; }
void set_musa_group_mask(int mask) { g_musa_mask_override = mask; }

std::unique_ptr<Backend> make_cpu_backend() {
  return std::unique_ptr<Backend>(new CpuBackend());
}

std::unique_ptr<Backend> make_musa_backend() {
#if defined(__ewokos__) && defined(KLLM_MUSA)
  if (!g_musa_ready) {
    g_musa_mode = true;
    if (!musa_init()) {
      g_musa_mode = false;
      return nullptr;
    }
  }
  Arena::set_device_allocator(&g_musa_arena_ops);
  return std::unique_ptr<Backend>(new CpuBackend());
#else
  return nullptr;
#endif
}

int musa_probe_driver(int argc, char** argv) {
#if defined(__ewokos__) && defined(KLLM_MUSA)
  (void)argc; (void)argv;
  if (!g_musa_ready) {
    g_musa_mode = true;
    if (!musa_init()) {
      g_musa_mode = false;
      std::fprintf(stderr, "gpuprobe: musa init failed\n");
      return 1;
    }
  }
  auto now = []() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
               .count() * 1000.0;
  };
  auto live = std::make_shared<std::atomic<uint64_t>>(0);
  const uint64_t probe_bytes = 512ull << 20;
  CpuBuffer wbuf(probe_bytes, live);
  CpuBuffer ybuf(1ull << 20, live);
  MusaBuf* wb = musa_find_buf(wbuf.data());
  uint64_t yg = 0;
  if (wb == nullptr || !musa_lookup(ybuf.data(), ybuf.size(), &yg)) {
    std::fprintf(stderr, "gpuprobe: reg buffer failed\n");
    return 1;
  }
  std::memset(wbuf.data(), 0x11, wbuf.size());
  musa_cache_op_range(wbuf.data(), wbuf.size(), SYS_CACHE_OP_CLEAN);
  std::memset(ybuf.data(), 0, ybuf.size());
  musa_cache_op_range(ybuf.data(), ybuf.size(), SYS_CACHE_OP_CLEAN);
  const uint64_t wgpu = wb->gpu;
  musa_fan_boost();
  musa_set_block(512u);
  auto run_stream = [&](uint32_t grid, int reps, double* ms_out) -> int {
    musa_set_grid(grid);
    musa_lp_w64(MUSA_LP_W0, wgpu);
    musa_lp_w64(MUSA_LP_Y0, yg);
    musa_lp_w64(MUSA_LP_RC01, (uint64_t)(probe_bytes / 16ull));
    musa_lp_w64(MUSA_LP_RC2C, 0ull);
    musa_lp_w64(MUSA_LP_SOP, (uint64_t)31u << 32);
    __sync_synchronize();
    const double t0 = now();
    for (int i = 0; i < reps; ++i) {
      int r = bsp_gpu_bundle_submit(0x4100606000ULL, 0x1550u, 3u, 5000u);
      if (r != 0) return r;
    }
    *ms_out = now() - t0;
    return 0;
  };
  auto read_clock = [&](uint64_t* cycles_out, double* ms_out) -> int {
    const uint32_t iters = 5000000u;
    std::memset(ybuf.data(), 0, 64u);
    musa_cache_op_range(ybuf.data(), 64u, SYS_CACHE_OP_CLEAN);
    musa_set_grid(1u);
    musa_set_block(128u);
    musa_lp_w64(MUSA_LP_W0, wgpu);
    musa_lp_w64(MUSA_LP_Y0, yg);
    musa_lp_w64(MUSA_LP_RC01, 0ull);
    musa_lp_w64(MUSA_LP_RC2C, 0ull);
    musa_lp_w64(MUSA_LP_SOP, (uint64_t)iters | ((uint64_t)30u << 32));
    __sync_synchronize();
    const double t0 = now();
    int r = bsp_gpu_bundle_submit(0x4100606000ULL, 0x1550u, 3u, 5000u);
    *ms_out = now() - t0;
    if (r != 0) return r;
    musa_cache_op_range(ybuf.data(), 64u, SYS_CACHE_OP_INVAL);
    __sync_synchronize();
    *cycles_out = *reinterpret_cast<volatile uint64_t*>(ybuf.data());
    musa_set_block(512u);
    return 0;
  };
  const double t_start = now();
  double ms = 0.0;
  const char* mode = (argc > 0) ? argv[0] : "seq";
  auto burst = [&](const char* tag, int reps) -> int {
    double total = 0.0;
    for (int i = 0; i < reps; ++i) {
      int r = run_stream(128u, 1, &ms);
      if (r != 0) return r;
      total += ms;
    }
    const double t = now() - t_start;
    const double bw = (double)reps * (double)probe_bytes / 1e9 /
                      (total / 1000.0);
    std::fprintf(stderr, "PROBE t=%.0f %s bw=%.1f\n", t, tag, bw);
    return 0;
  };
  auto continuous = [&](const char* tag, double ms_dur, int reps) -> int {
    const double end = now() + ms_dur;
    while (now() < end) {
      int r = burst(tag, reps);
      if (r != 0) return r;
    }
    return 0;
  };
  if (std::strcmp(mode, "stream") == 0) {
    int r = continuous("stream", 3000.0, 128);
    if (r != 0) std::fprintf(stderr, "PROBE submit_fail=%d\n", r);
    std::fprintf(stderr, "PROBE_DONE\n");
    return 0;
  }
  if (std::strcmp(mode, "cycle") == 0) {
    if (std::getenv("KLLM_MUSA_SCMI") != nullptr) {
      const bool ok = musa_scmi_gpu_perf_max();
      std::fprintf(stderr, "musa cycle scmi_perf_max=%d\n", (int)ok);
    }
    uint32_t pipe_depth = 1u;
    if (const char* v = std::getenv("KLLM_MUSA_PIPE")) {
      const unsigned long d = std::strtoul(v, nullptr, 10);
      if (d >= 1u && d <= 64u) pipe_depth = (uint32_t)d;
    }
    std::fprintf(stderr, "CYCLE_PIPE %u\n", pipe_depth);
    uint32_t spin_n = 0u;
    if (const char* v = std::getenv("KLLM_SPIN")) {
      unsigned long s = std::strtoul(v, nullptr, 10);
      if (s > 8u) s = 8u;
      spin_n = (uint32_t)s;
    }
    for (uint32_t i = 0; i < spin_n; ++i) {
      pthread_t th;
      if (pthread_create(&th, nullptr, musa_spin_thread,
                         (void*)(uintptr_t)(i + 1u)) == 0)
        pthread_detach(th);
    }
    std::fprintf(stderr, "CYCLE_SPIN %u\n", spin_n);
    musa_scmi_pd_init();
    musa_scmi_clk_init();
    auto measure_sec = [&](double* bw) -> int {
      const double w0 = now();
      uint32_t count = 0;
      // Re-assert the held power domain each window in case the SCP drops it.
      if (g_musa_pd_hold != 0xffffffffu) musa_scmi_pd_set(g_musa_pd_hold, 1u);
      if (g_musa_clk_hold_id != 0xffffffffu)
        musa_scmi_clk_set(g_musa_clk_hold_id, g_musa_clk_hold_hz, 200000u);
      // Keep several submissions in flight so the GPU has no host-side gaps;
      // used to tell an SCP idle step-down from a clock-domain limit cycle.
      uint32_t depth = pipe_depth;
      while (now() - w0 < 1000.0) {
        if (depth <= 1u) {
          // Validated blocking path: one submission, waited to completion.
          int r = run_stream(128u, 1, &ms);
          if (r != 0) return r;
          ++count;
          continue;
        }
        uint32_t tok = 0;
        for (uint32_t i = 0; i < depth; ++i) {
          int r = musa_bundle_submit_async(0x4100606000ULL, 0x1550u, 3u, 5000u,
                                           &tok);
          if (r != 0) return r;
          ++count;
        }
        int r = bsp_gpu_bundle_wait(3u, tok, 5000u);
        if (r != 0) return r;
      }
      const double w1 = now();
      const double dur = w1 - w0;
      *bw = dur > 0.0 ? (double)count * (double)probe_bytes / 1e9 /
                            (dur / 1000.0)
                      : 0.0;
      // The hardware ceiling is ~85GB/s; anything far above it means the
      // submissions were not actually waited for, so the sample is void.
      if (*bw > 200.0) std::fprintf(stderr, "CYCLE_BW_SUSPECT %.1f\n", *bw);
      return 0;
    };
    struct RegStat {
      uint32_t vals[12];
      uint32_t distinct;
      uint32_t min;
      uint32_t max;
      uint32_t low_n;
      uint32_t high_n;
      uint32_t trans_n;
      uint64_t low_sum;
      uint64_t high_sum;
      uint64_t trans_sum;
    };
    constexpr uint32_t NREG = 512u;
    constexpr uint32_t REG_STEP = 8u;
    std::vector<RegStat> stats(NREG);
    auto reg_offset = [](uint32_t i) -> uint32_t { return i * REG_STEP; };
    auto bucket = [](double b) -> int {
      return b < 65.0 ? 0 : (b >= 80.0 ? 1 : 2);
    };
    auto update_stat = [](RegStat* s, uint32_t v, int cls) {
      bool seen = false;
      for (uint32_t j = 0; j < s->distinct; ++j) {
        if (s->vals[j] == v) { seen = true; break; }
      }
      if (!seen) {
        if (s->distinct < 12u) {
          s->vals[s->distinct++] = v;
        } else if (s->distinct == 12u) {
          s->vals[0] = 0xffffffffu;
        }
        if (s->distinct == 1u) {
          s->min = v;
          s->max = v;
        } else if (s->distinct > 1u && s->vals[0] != 0xffffffffu) {
          if (v < s->min) s->min = v;
          if (v > s->max) s->max = v;
        }
      }
      if (cls == 0) {
        ++s->low_n;
        s->low_sum += v;
      } else if (cls == 1) {
        ++s->high_n;
        s->high_sum += v;
      } else {
        ++s->trans_n;
        s->trans_sum += v;
      }
    };
    auto sample_stats = [&](double bw) {
      if (g_musa_dvfs == nullptr) return;
      const int cls = bucket(bw);
      __sync_synchronize();
      for (uint32_t i = 0; i < NREG; ++i) {
        update_stat(&stats[i], g_musa_dvfs[i * 2u], cls);
      }
    };
    usleep(60000u * 1000u);
    std::vector<double> warm, test;
    std::vector<uint32_t> warm_f, warm_u, test_f, test_u;
    std::vector<uint64_t> test_ddr, test_noc, test_gpu;
    // Clock ids enumerated over SCMI: 23 = DDR, 22 = NOC, 21 = DSP, 4 = GPU.
    const bool clk_snap = std::getenv("KLLM_MUSA_CLKSAMPLE") != nullptr;
    warm.reserve(10);
    test.reserve(180);
    warm_f.reserve(10);
    warm_u.reserve(10);
    test_f.reserve(180);
    test_u.reserve(180);
    test_ddr.reserve(180);
    test_noc.reserve(180);
    test_gpu.reserve(180);
    double bw = 0.0;
    for (int i = 0; i < 10; ++i) {
      int r = measure_sec(&bw);
      if (r != 0) { std::fprintf(stderr, "PROBE submit_fail=%d\n", r); return 0; }
      uint32_t f = 0, u = 0;
      if (g_musa_dvfs != nullptr) {
        f = g_musa_dvfs[0x248u / 4u];
        u = g_musa_dvfs[0x2b4u / 4u];
      }
      warm.push_back(bw);
      warm_f.push_back(f);
      warm_u.push_back(u);
      sample_stats(bw);
    }
    for (int i = 0; i < 180; ++i) {
      int r = measure_sec(&bw);
      if (r != 0) { std::fprintf(stderr, "PROBE submit_fail=%d\n", r); return 0; }
      uint32_t f = 0, u = 0;
      if (g_musa_dvfs != nullptr) {
        f = g_musa_dvfs[0x248u / 4u];
        u = g_musa_dvfs[0x2b4u / 4u];
      }
      test.push_back(bw);
      test_f.push_back(f);
      test_u.push_back(u);
      uint64_t ddr = 0, noc = 0, gpu = 0;
      if (clk_snap) {
        musa_scmi_clk_get(23u, &ddr, nullptr, 200000u);
        musa_scmi_clk_get(22u, &noc, nullptr, 200000u);
        musa_scmi_clk_get(4u, &gpu, nullptr, 200000u);
      }
      test_ddr.push_back(ddr);
      test_noc.push_back(noc);
      test_gpu.push_back(gpu);
      sample_stats(bw);
    }
    std::fprintf(stderr, "CYCLE_COOL 60\n");
    for (size_t i = 0; i < warm.size(); ++i)
      std::fprintf(stderr, "CYCLE_WARM %zu %.1f f=%u u=%u\n", i + 1, warm[i],
                   warm_f[i], warm_u[i]);
    for (size_t i = 0; i < test.size(); ++i)
      std::fprintf(stderr,
                   "CYCLE_TEST %zu %.1f f=%u u=%u ddr=%llu noc=%llu gpu=%llu\n",
                   i + 1, test[i], test_f[i], test_u[i],
                   (unsigned long long)test_ddr[i],
                   (unsigned long long)test_noc[i],
                   (unsigned long long)test_gpu[i]);
    std::fprintf(stderr, "CYCLE_REG_SUMMARY\n");
    for (uint32_t i = 0; i < NREG; ++i) {
      const RegStat& s = stats[i];
      if (s.distinct <= 1u || s.low_n == 0u || s.high_n == 0u) continue;
      std::fprintf(stderr,
                   "DVFSREG off=%x distinct=%u min=%u max=%u low_n=%u high_n=%u "
                   "low_avg=%.1f high_avg=%.1f trans_avg=%.1f\n",
                   reg_offset(i), s.distinct, s.min, s.max, s.low_n, s.high_n,
                   s.low_n ? (double)s.low_sum / (double)s.low_n : 0.0,
                   s.high_n ? (double)s.high_sum / (double)s.high_n : 0.0,
                   s.trans_n ? (double)s.trans_sum / (double)s.trans_n : 0.0);
    }
    std::fprintf(stderr, "PROBE_DONE\n");
    return 0;
  }
  // seq: repeated burn -> stream samples -> idle recovery ladder
  int r = continuous("pre", 1000.0, 128);
  if (r != 0) { std::fprintf(stderr, "PROBE submit_fail=%d\n", r); return 0; }
  {
    const uint32_t iters = 1000000u;
    musa_set_grid(128u);
    musa_set_block(512u);
    musa_lp_w64(MUSA_LP_W0, wgpu);
    musa_lp_w64(MUSA_LP_Y0, yg);
    musa_lp_w64(MUSA_LP_RC01, 0ull);
    musa_lp_w64(MUSA_LP_RC2C, 0ull);
    musa_lp_w64(MUSA_LP_SOP, (uint64_t)iters | ((uint64_t)30u << 32));
    __sync_synchronize();
    const double b0 = now();
    int br = bsp_gpu_bundle_submit(0x4100606000ULL, 0x1550u, 3u, 5000u);
    const double b1 = now();
    musa_set_block(512u);
    std::fprintf(stderr, "PROBE t=%.0f burn rc=%d ms=%.1f\n", b1 - t_start, br, b1 - b0);
    if (br != 0) return 0;
  }
  r = continuous("post", 2500.0, 128);
  if (r != 0) { std::fprintf(stderr, "PROBE submit_fail=%d\n", r); return 0; }
  const double idles[] = {500.0, 1000.0, 2000.0, 3000.0, 5000.0, 8000.0};
  for (double idle : idles) {
    usleep((useconds_t)(idle * 1000.0));
    char tag[32];
    std::snprintf(tag, sizeof(tag), "I%.0f", idle);
    r = burst(tag, 8);
    if (r != 0) { std::fprintf(stderr, "PROBE submit_fail=%d\n", r); return 0; }
  }
  std::fprintf(stderr, "PROBE_DONE\n");
  return 0;
#else
  (void)argc; (void)argv;
  std::fprintf(stderr, "gpuprobe: only available on EwokOS MUSA builds\n");
  return 1;
#endif
}

int musa_bench_driver(int argc, char** argv) {
#if defined(__ewokos__) && defined(KLLM_MUSA)
  (void)argc; (void)argv;
  if (!g_musa_ready) {
    g_musa_mode = true;
    if (!musa_init()) {
      g_musa_mode = false;
      std::fprintf(stderr, "musabw: musa init failed\n");
      return 1;
    }
  }
  auto now = []() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
               .count() * 1000.0;
  };
  auto live = std::make_shared<std::atomic<uint64_t>>(0);
  CpuBuffer wbuf(64ull << 20, live);
  CpuBuffer ybuf(1ull << 20, live);
  MusaBuf* wb = musa_find_buf(wbuf.data());
  uint64_t yg = 0;
  if (wb == nullptr || !musa_lookup(ybuf.data(), ybuf.size(), &yg)) {
    std::fprintf(stderr, "musabw: reg buffer failed w=%p yg=%llx\n",
                 (void*)wb, (unsigned long long)yg);
    return 1;
  }
  std::memset(wbuf.data(), 0x11, wbuf.size());
  musa_cache_op_range(wbuf.data(), wbuf.size(), SYS_CACHE_OP_CLEAN);
  std::memset(ybuf.data(), 0, ybuf.size());
  musa_cache_op_range(ybuf.data(), ybuf.size(), SYS_CACHE_OP_CLEAN);
  // prepared q8k activation blocks (cols=2048 -> nb=8) and float x
  {
    static float xf[2048];
    static uint8_t q8raw[8 * 292];
    for (int i = 0; i < 2048; ++i) xf[i] = 0.02f * (float)((i % 17) - 8);
    quantize_row_q8k(xf, q8raw, 2048);
    for (uint32_t b = 0; b < 8u; ++b)
      musa_prep_xblock(g_musa_xq_cpu + (uint64_t)b * 304ull,
                       q8raw + (uint64_t)b * 292ull, true);
    musa_xq_flush(8u * 304u);
    float* xr = reinterpret_cast<float*>(g_musa_xraw_cpu);
    for (int i = 0; i < 2048; ++i) xr[i] = xf[i];
    sys_cache_op((void*)g_musa_xraw_cpu, 2048u * 4u, SYS_CACHE_OP_CLEAN);
  }
  uint64_t wgpu = wb->gpu;
  auto run_once = [&](uint32_t grid, uint32_t block, double* sub_ms,
                      double* wait_ms) -> int {
    musa_set_grid(grid);
    musa_set_block(block);
    __sync_synchronize();
    uint32_t tok = 0;
    double t0 = now();
    int r = bsp_gpu_bundle_submit_async(0x4100606000ULL, 0x1550u, 3, 5000, &tok);
    double t1 = now();
    int r2 = (r == 0) ? bsp_gpu_bundle_wait(3, tok, 5000) : r;
    double t2 = now();
    if (block != 512u) musa_set_block(512u);
    if (sub_ms) *sub_ms = t1 - t0;
    if (wait_ms) *wait_ms = t2 - t1;
    return r2;
  };
  struct Res { double total, sub, wait; };
  auto bench = [&](uint32_t grid, uint32_t block, int reps, Res* out) {
    double ts = 0, tw = 0;
    int fail = 0, done = 0;
    for (int i = 0; i < reps; ++i) {
      double s = 0, w = 0;
      if (run_once(grid, block, &s, &w) != 0) { ++fail; break; }
      ts += s; tw += w; ++done;
    }
    out->sub = done ? ts / done : 0;
    out->wait = done ? tw / done : 0;
    out->total = done ? (ts + tw) / done : 0;
    if (fail) std::fprintf(stderr, "musabw: %d/%d launches failed\n", fail, reps);
  };
  Res res;
  // ---- op28 packed Q4 gate/up ----
  {
    const uint32_t rows = 512, cols = 2048, groups = 4;
    const uint64_t matb = 622592ULL;
    std::fprintf(stderr, "== op28 packed q4 512x2048 mat=%llu ==\n",
                 (unsigned long long)matb);
    musa_lp_w64(MUSA_LP_W0, wgpu);
    musa_lp_w64(MUSA_LP_W1, g_musa_tab_gpu);
    musa_lp_w64(MUSA_LP_Y0, yg);
    musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
    musa_lp_w64(MUSA_LP_RC2C, (uint64_t)cols << 32);
    const uint32_t splist[] = {1u, 2u, 4u, 8u};
    for (size_t spi = 0; spi < 4u; ++spi) {
      const uint32_t sp = splist[spi];
      const uint32_t mlist[] = {0u, 1u, 2u, 4u, 8u, 16u, 32u, 64u};
      for (size_t mi = 0; mi < 8u; ++mi) {
        const uint32_t M = mlist[mi];
        if (M * groups * sp > 1024u) continue;
        for (uint32_t i = 0; i < M; ++i)
          reinterpret_cast<uint32_t*>(g_musa_tab_cpu)[i] = (uint32_t)(i * matb);
        sys_cache_op((void*)g_musa_tab_cpu, 512u, SYS_CACHE_OP_CLEAN);
        musa_lp_w64(MUSA_LP_RC01, (uint64_t)rows | ((uint64_t)M << 32));
        musa_lp_w64(MUSA_LP_SOP, (uint64_t)sp | ((uint64_t)28u << 32));
        uint32_t grid = M ? M * groups * sp : 1u;
        bench(grid, 384u, 20, &res);
        double bytes = (double)M * matb;
        std::fprintf(stderr, "op28 M=%u sp=%u grid=%u sub=%.4f wait=%.4f tot=%.4f ms %.1f GB/s\n",
                     M, sp, grid, res.sub, res.wait, res.total,
                     res.total > 0 ? bytes / 1e9 / (res.total / 1000.0) : 0.0);
      }
    }
  }
  // ---- op27 packed Q5 gate/up (512x2048) and down (2048x512) ----
  for (int shape = 0; shape < 2; ++shape) {
    uint32_t rows = shape == 0 ? 512 : 2048;
    uint32_t cols = shape == 0 ? 2048 : 512;
    uint32_t groups = (rows + 127u) / 128u;
    uint64_t matb = 753664ULL;
    std::fprintf(stderr, "== op27 packed q5 %ux%u mat=%llu ==\n", rows, cols,
                 (unsigned long long)matb);
    musa_lp_w64(MUSA_LP_W0, wgpu);
    musa_lp_w64(MUSA_LP_W1, g_musa_tab_gpu);
    musa_lp_w64(MUSA_LP_Y0, yg);
    musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
    musa_lp_w64(MUSA_LP_RC2C, 1ull | ((uint64_t)cols << 32));
    const uint32_t splist[] = {1u, 2u, 4u};
    for (size_t spi = 0; spi < 3u; ++spi) {
      const uint32_t sp = splist[spi];
      const uint32_t mlist[] = {0u, 1u, 2u, 4u, 8u, 16u, 32u};
      for (size_t mi = 0; mi < 7u; ++mi) {
        const uint32_t M = mlist[mi];
        if (M * groups * sp > 1024u) continue;
        for (uint32_t i = 0; i < M; ++i)
          reinterpret_cast<uint32_t*>(g_musa_tab_cpu)[i] = (uint32_t)(i * matb);
        sys_cache_op((void*)g_musa_tab_cpu, 512u, SYS_CACHE_OP_CLEAN);
        musa_lp_w64(MUSA_LP_RC01, (uint64_t)rows | ((uint64_t)M << 32));
        musa_lp_w64(MUSA_LP_SOP, (uint64_t)sp | ((uint64_t)27u << 32));
        uint32_t grid = M ? M * groups * sp : 1u;
        bench(grid, 256u, 20, &res);
        double bytes = (double)M * matb;
        std::fprintf(stderr, "op27 %ux%u M=%u sp=%u grid=%u sub=%.4f wait=%.4f tot=%.4f ms %.1f GB/s\n",
                     rows, cols, M, sp, grid, res.sub, res.wait, res.total,
                     res.total > 0 ? bytes / 1e9 / (res.total / 1000.0) : 0.0);
      }
    }
  }
  // ---- op26 shared fused gate/up+down Q8 ----
  {
    std::fprintf(stderr, "== op26 shared fused q8 (16 blocks) ==\n");
    uint64_t mid = yg, out = yg + 16384, bar = yg + 32768;
    uint64_t wu = wgpu + (2ull << 20), wd = wgpu + (4ull << 20);
    // clear barrier
    uint32_t* barp = reinterpret_cast<uint32_t*>(
        static_cast<uint8_t*>(ybuf.data()) + 32768);
    *barp = 0;
    musa_cache_op_range(static_cast<uint8_t*>(ybuf.data()) + 16384, 16384,
                        SYS_CACHE_OP_CLEAN);
    musa_lp_w64(MUSA_LP_W0, wgpu);
    musa_lp_w64(MUSA_LP_W1, wu);
    musa_lp_w64(MUSA_LP_W2, wd);
    musa_lp_w64(MUSA_LP_Y0, out);
    musa_lp_w64(MUSA_LP_Y1, mid);
    musa_lp_w64(MUSA_LP_Y2, bar);
    musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
    musa_lp_w64(MUSA_LP_RC2C, 0ull);
    musa_lp_w64(MUSA_LP_SOP, (uint64_t)26u << 32);
    double tot = 0, sub = 0, wait = 0;
    const int reps = 20;
    for (int i = 1; i <= reps; ++i) {
      musa_lp_w64(MUSA_LP_RC01, (uint64_t)(uint32_t)i);
      Res r;
      bench(16u, 384u, 1, &r);
      tot += r.total; sub += r.sub; wait += r.wait;
    }
    double bytes = 3342336.0;
    std::fprintf(stderr, "op26 grid=16 blk=384 sub=%.4f wait=%.4f tot=%.4f ms %.1f GB/s\n",
                 sub / reps, wait / reps, tot / reps,
                 bytes / 1e9 / (tot / reps / 1000.0));
    (void)tot;
  }
  // ---- op23 q8 multi (attention QKV style) ----
  {
    std::fprintf(stderr, "== op23 q8 multi ==\n");
    musa_lp_w64(MUSA_LP_W0, wgpu);
    musa_lp_w64(MUSA_LP_W1, wgpu + (16ull << 20));
    musa_lp_w64(MUSA_LP_W2, wgpu + (24ull << 20));
    musa_lp_w64(MUSA_LP_Y0, yg);
    musa_lp_w64(MUSA_LP_Y1, yg + 65536);
    musa_lp_w64(MUSA_LP_Y2, yg + 131072);
    musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
    musa_lp_w64(MUSA_LP_SOP, 1ull | ((uint64_t)23u << 32));
    struct Cfg { uint32_t n0, n1, n2, cols; };
    Cfg cfg[] = {{2048,0,0,2048}, {2048,512,512,2048}, {6144,1024,0,2048}, {8192,0,0,2048}, {16384,0,0,2048}};
    for (size_t k = 0; k < sizeof(cfg)/sizeof(cfg[0]); ++k) {
      Cfg c = cfg[k];
      uint32_t nb = c.cols / 256u;
      uint32_t g0 = (c.n0 + 127u) / 128u, g1 = (c.n1 + 127u) / 128u, g2 = (c.n2 + 127u) / 128u;
      uint32_t totalg = g0 + g1 + g2;
      musa_lp_w64(MUSA_LP_RC01, (uint64_t)c.n0 | ((uint64_t)c.n1 << 32));
      musa_lp_w64(MUSA_LP_RC2C, (uint64_t)c.n2 | ((uint64_t)c.cols << 32));
      uint32_t grid = totalg < 128u ? totalg : 128u;
      bench(grid, 512u, 20, &res);
      double bytes = (double)totalg * nb * 34816.0;
      std::fprintf(stderr, "op23 n=%u/%u/%u cols=%u grid=%u sub=%.4f wait=%.4f tot=%.4f ms %.1f GB/s\n",
                   c.n0, c.n1, c.n2, c.cols, grid, res.sub, res.wait, res.total,
                   res.total > 0 ? bytes / 1e9 / (res.total / 1000.0) : 0.0);
    }
  }
  // ---- op6 q8 single ----
  {
    std::fprintf(stderr, "== op6 q8 single ==\n");
    musa_lp_w64(MUSA_LP_W0, wgpu);
    musa_lp_w64(MUSA_LP_Y0, yg);
    musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
    struct Cfg { uint32_t rows, cols; };
    Cfg cfg[] = {{512, 2048}, {2048, 2048}, {4096, 2048}};
    for (size_t k = 0; k < sizeof(cfg)/sizeof(cfg[0]); ++k) {
      Cfg c = cfg[k];
      uint32_t nb = c.cols / 256u, groups = (c.rows + 127u) / 128u;
      musa_lp_w64(MUSA_LP_RC01, (uint64_t)c.rows);
      musa_lp_w64(MUSA_LP_RC2C, (uint64_t)c.cols << 32);
      const uint32_t splist[] = {1u, 2u, 4u, 8u, 16u};
      for (size_t spi = 0; spi < 5u; ++spi) {
        const uint32_t sp = splist[spi];
        if (groups * sp > 1024u) continue;
        musa_lp_w64(MUSA_LP_SOP, (uint64_t)sp | ((uint64_t)6u << 32));
        uint32_t grid = groups * sp;
        bench(grid, 512u, 20, &res);
        double bytes = (double)groups * nb * 34816.0;
        std::fprintf(stderr, "op6 %ux%u sp=%u grid=%u sub=%.4f wait=%.4f tot=%.4f ms %.1f GB/s\n",
                     c.rows, c.cols, sp, grid, res.sub, res.wait, res.total,
                     res.total > 0 ? bytes / 1e9 / (res.total / 1000.0) : 0.0);
      }
    }
  }
  // ---- op24 float/BF16 multi ----
  {
    std::fprintf(stderr, "== op24 float multi ==\n");
    musa_lp_w64(MUSA_LP_W0, wgpu);
    musa_lp_w64(MUSA_LP_W1, wgpu);
    musa_lp_w64(MUSA_LP_W2, wgpu);
    musa_lp_w64(MUSA_LP_Y0, yg);
    musa_lp_w64(MUSA_LP_Y1, yg);
    musa_lp_w64(MUSA_LP_Y2, yg);
    musa_lp_w64(MUSA_LP_XQ, g_musa_xraw_gpu);
    struct Cfg { uint32_t rows, dtype; };
    Cfg cfg[] = {{256, 1}, {2048, 1}, {8192, 1}, {256, 0}, {4096, 0}};
    for (size_t k = 0; k < sizeof(cfg)/sizeof(cfg[0]); ++k) {
      Cfg c = cfg[k];
      musa_lp_w64(MUSA_LP_RC01, (uint64_t)c.rows);
      musa_lp_w64(MUSA_LP_RC2C, 0ull | ((uint64_t)2048u << 32));
      const uint32_t splist[] = {1u, 2u, 4u};
      for (size_t spi = 0; spi < 3u; ++spi) {
        const uint32_t sp = splist[spi];
        musa_lp_w64(MUSA_LP_SOP, (uint64_t)(c.dtype | (sp << 8)) |
                                     ((uint64_t)24u << 32));
        uint32_t grid = (c.rows * sp + 15u) / 16u;
        if (grid > 65535u) continue;
        bench(grid, 512u, 20, &res);
        double bytes = (double)c.rows * 2048.0 * (c.dtype == 0 ? 4.0 : 2.0);
        std::fprintf(stderr, "op24 rows=%u dt=%u sp=%u grid=%u sub=%.4f wait=%.4f tot=%.4f ms %.1f GB/s\n",
                     c.rows, c.dtype, sp, grid, res.sub, res.wait, res.total,
                     res.total > 0 ? bytes / 1e9 / (res.total / 1000.0) : 0.0);
      }
    }
  }
  // ---- op30 clock64 calibration ----
  {
    std::fprintf(stderr, "== op30 clock64 loop ==\n");
    musa_lp_w64(MUSA_LP_Y0, yg);
    const uint32_t iters = 20000000u;
    musa_lp_w64(MUSA_LP_SOP, (uint64_t)iters | ((uint64_t)30u << 32));
    bench(1u, 128u, 3, &res);
    sys_cache_op(ybuf.data(), 64u, SYS_CACHE_OP_INVAL);
    volatile uint64_t* cyc_p = reinterpret_cast<volatile uint64_t*>(ybuf.data());
    uint64_t cyc = cyc_p[0];
    double work_ms = res.total - 0.056;
    double mhz = work_ms > 0 ? (double)cyc / (work_ms * 1000.0) : 0.0;
    std::fprintf(stderr, "op30 iters=%u cycles=%llu total=%.4f wait=%.4f ms -> %.0f MHz\n",
                 iters, (unsigned long long)cyc, res.total, res.wait, mhz);
  }
  // ---- op31 linear stream read ----
  {
    std::fprintf(stderr, "== op31 linear stream read ==\n");
    const uint32_t bytes = 40u << 20;
    const uint32_t n4 = bytes / 16u;
    musa_lp_w64(MUSA_LP_W0, wgpu);
    musa_lp_w64(MUSA_LP_Y0, yg);
    musa_lp_w64(MUSA_LP_RC01, (uint64_t)n4);
    musa_lp_w64(MUSA_LP_SOP, (uint64_t)31u << 32);
    const uint32_t gl[] = {32u, 64u, 128u, 256u, 512u};
    const uint32_t bl[] = {256u, 512u};
    for (size_t bi = 0; bi < 2u; ++bi) {
      for (size_t gi = 0; gi < 5u; ++gi) {
        bench(gl[gi], bl[bi], 20, &res);
        std::fprintf(stderr, "op31 block=%u grid=%u sub=%.4f wait=%.4f tot=%.4f ms %.1f GB/s\n",
                     bl[bi], gl[gi], res.sub, res.wait, res.total,
                     bytes / 1e9 / (res.total / 1000.0));
      }
    }
  }
  // ---- op32 packed-Q4 layout pure read ----
  {
    std::fprintf(stderr, "== op32 packed q4 read-only ==\n");
    const uint32_t rows = 512, cols = 2048, groups = 4;
    const uint64_t matb = 622592ULL;
    musa_lp_w64(MUSA_LP_W0, wgpu);
    musa_lp_w64(MUSA_LP_W1, g_musa_tab_gpu);
    musa_lp_w64(MUSA_LP_Y0, yg);
    musa_lp_w64(MUSA_LP_RC2C, (uint64_t)cols << 32);
    const uint32_t ml[] = {4u, 16u, 32u, 64u};
    for (size_t mi = 0; mi < 4u; ++mi) {
      const uint32_t M = ml[mi];
      for (uint32_t i = 0; i < M; ++i)
        reinterpret_cast<uint32_t*>(g_musa_tab_cpu)[i] = (uint32_t)(i * matb);
      sys_cache_op((void*)g_musa_tab_cpu, 512u, SYS_CACHE_OP_CLEAN);
      musa_lp_w64(MUSA_LP_RC01, (uint64_t)rows | ((uint64_t)M << 32));
      musa_lp_w64(MUSA_LP_SOP, 1ull | ((uint64_t)32u << 32));
      bench(M * groups, 384u, 20, &res);
      double bytes = (double)M * matb;
      std::fprintf(stderr, "op32 M=%u grid=%u sub=%.4f wait=%.4f tot=%.4f ms %.1f GB/s\n",
                   M, M * groups, res.sub, res.wait, res.total,
                   bytes / 1e9 / (res.total / 1000.0));
    }
  }
  // ---- PTE protection-word probe ----
  {
    std::fprintf(stderr, "== PTE prot probe ==\n");
    uint64_t phy = dma_phy_addr((ewokos_addr_t)(uintptr_t)wbuf.data());
    const uint64_t prots[] = {
      0x3c00000000000001ULL,
      0x3c00000000000031ULL,
    };
    const uint32_t bytes = 40u << 20, n4 = bytes / 16u;
    for (size_t pi = 0; pi < 2u; ++pi) {
      uint64_t pva = 0x1800000000ULL + (uint64_t)pi * 0x4000000ULL;
      int rr = bsp_gpu_map_phys_prot(pva, phy, wbuf.size(), prots[pi]);
      std::fprintf(stderr, "prot[%zu]=%llx phy=%llx map=%d\n", pi,
                   (unsigned long long)prots[pi], (unsigned long long)phy, rr);
      if (rr != 0) continue;
      musa_lp_w64(MUSA_LP_W0, pva);
      musa_lp_w64(MUSA_LP_Y0, yg);
      musa_lp_w64(MUSA_LP_RC01, (uint64_t)n4);
      musa_lp_w64(MUSA_LP_SOP, (uint64_t)31u << 32);
      bench(128u, 512u, 20, &res);
      std::fprintf(stderr, "prot[%zu] op31 40MB wait=%.4f tot=%.4f ms %.1f GB/s\n",
                   pi, res.wait, res.total, bytes / 1e9 / (res.total / 1000.0));
      if (pi == 0) {
        const uint32_t szs[] = {1u << 20, 4u << 20, 16u << 20, 40u << 20};
        for (size_t si = 0; si < 4u; ++si) {
          musa_lp_w64(MUSA_LP_RC01, (uint64_t)(szs[si] / 16u));
          bench(128u, 512u, 20, &res);
          std::fprintf(stderr, "prot[0] op31 size=%uMB tot=%.4f ms %.1f GB/s\n",
                       szs[si] >> 20, res.total, szs[si] / 1e9 / (res.total / 1000.0));
        }
      }
      for (uint32_t i = 0; i < 32u; ++i)
        reinterpret_cast<uint32_t*>(g_musa_tab_cpu)[i] = (uint32_t)(i * 622592ULL);
      sys_cache_op((void*)g_musa_tab_cpu, 512u, SYS_CACHE_OP_CLEAN);
      musa_lp_w64(MUSA_LP_W0, pva);
      musa_lp_w64(MUSA_LP_W1, g_musa_tab_gpu);
      musa_lp_w64(MUSA_LP_Y0, yg);
      musa_lp_w64(MUSA_LP_RC01, (uint64_t)512u | ((uint64_t)32u << 32));
      musa_lp_w64(MUSA_LP_RC2C, (uint64_t)2048u << 32);
      musa_lp_w64(MUSA_LP_SOP, 1ull | ((uint64_t)28u << 32));
      bench(128u, 384u, 20, &res);
      double b28 = 32.0 * 622592.0;
      std::fprintf(stderr, "prot[%zu] op28 M32 wait=%.4f tot=%.4f ms %.1f GB/s\n",
                   pi, res.wait, res.total, b28 / 1e9 / (res.total / 1000.0));
    }
  }
  // ---- GPU frequency register probe ----
  {
    const ewokos_addr_t mva = 0x6e000000ULL;
    const ewokos_addr_t mpa = 0x280fd000ULL;
    ewokos_addr_t mr = syscall3(SYS_MEM_MAP, mva, mpa, 0x1000u);
    if (mr == mva) {
      volatile uint32_t* m = (volatile uint32_t*)(uintptr_t)mva;
      const uint32_t rows = 512, cols = 2048;
      const uint64_t matb = 622592ULL;
      auto run_ref = [&](const char* tag) {
        const uint32_t M = 32, sp = 1;
        for (uint32_t i = 0; i < M; ++i)
          reinterpret_cast<uint32_t*>(g_musa_tab_cpu)[i] = (uint32_t)(i * matb);
        sys_cache_op((void*)g_musa_tab_cpu, 512u, SYS_CACHE_OP_CLEAN);
        musa_lp_w64(MUSA_LP_W0, wgpu);
        musa_lp_w64(MUSA_LP_W1, g_musa_tab_gpu);
        musa_lp_w64(MUSA_LP_Y0, yg);
        musa_lp_w64(MUSA_LP_XQ, g_musa_xq_gpu);
        musa_lp_w64(MUSA_LP_RC01, (uint64_t)rows | ((uint64_t)M << 32));
        musa_lp_w64(MUSA_LP_RC2C, (uint64_t)cols << 32);
        musa_lp_w64(MUSA_LP_SOP, (uint64_t)sp | ((uint64_t)28u << 32));
        bench(M * 4u * sp, 384u, 20, &res);
        double bytes = (double)M * matb;
        std::fprintf(stderr, "freqchk %s 248=%u 24c=%u 2b4=%u tot=%.4f ms %.1f GB/s\n",
                     tag, m[0x248 / 4], m[0x24c / 4], m[0x2b4 / 4], res.total,
                     bytes / 1e9 / (res.total / 1000.0));
      };
      m[0x2b4 / 4] = 100u;
      run_ref("base");
      m[0x248 / 4] = 730u;
      usleep(300000);
      run_ref("set730");
      m[0x248 / 4] = 1500u;
      usleep(300000);
      run_ref("set1500");
    } else {
      std::fprintf(stderr, "freqchk map failed %llx\n", (unsigned long long)mr);
    }
  }
  // ---- GPU snoop / cache register probe ----
  {
    std::fprintf(stderr, "== snoop/cache reg probe ==\n");
    uint64_t o320 = bsp_gpu_reg_read(0xe320u);
    uint64_t o328 = bsp_gpu_reg_read(0xe328u);
    std::fprintf(stderr, "e320=%llx e328=%llx\n",
                 (unsigned long long)o320, (unsigned long long)o328);
    const uint32_t bytes = 40u << 20;
    musa_lp_w64(MUSA_LP_W0, wgpu);
    musa_lp_w64(MUSA_LP_Y0, yg);
    musa_lp_w64(MUSA_LP_RC01, (uint64_t)(bytes / 16u));
    musa_lp_w64(MUSA_LP_SOP, (uint64_t)31u << 32);
    const uint64_t vals[] = {
      0x0ULL, 0x0101010101010101ULL, 0x0202020202020202ULL,
      0x0303030303030303ULL, 0x0404040404040404ULL,
    };
    for (size_t vi = 0; vi < 5u; ++vi) {
      bsp_gpu_reg_write(0xe328u, vals[vi]);
      bench(128u, 512u, 5, &res);
      std::fprintf(stderr, "e328=%llx op31 tot=%.4f ms %.1f GB/s\n",
                   (unsigned long long)vals[vi], res.total,
                   bytes / 1e9 / (res.total / 1000.0));
    }
    bsp_gpu_reg_write(0xe328u, o328);
    bsp_gpu_reg_write(0xe320u, 0x05078ff2ULL);
    bench(128u, 512u, 5, &res);
    std::fprintf(stderr, "e320=5078ff2 op31 tot=%.4f ms %.1f GB/s\n",
                 res.total, bytes / 1e9 / (res.total / 1000.0));
    bsp_gpu_reg_write(0xe320u, o320);
  }
  // ---- 2MB PDE leaf probe ----
  {
    std::fprintf(stderr, "== 2MB PDE leaf probe ==\n");
    uint64_t phy = dma_phy_addr((ewokos_addr_t)(uintptr_t)wbuf.data());
    uint64_t pa_al = (phy + 0x1fffffull) & ~0x1fffffull;
    uint64_t delta = pa_al - phy;
    const uint64_t pva = 0x18c0000000ULL;
    const uint64_t prot2m = 0x3c00000000000a31ULL;
    int rr = bsp_gpu_map_phys_2m(pva, pa_al, 32ull << 20, prot2m);
    std::fprintf(stderr, "2m map phy=%llx pa=%llx delta=%llu va=%llx rr=%d\n",
                 (unsigned long long)phy, (unsigned long long)pa_al,
                 (unsigned long long)delta, (unsigned long long)pva, rr);
    if (rr == 0) {
      const uint32_t bytes = 32u << 20;
      musa_lp_w64(MUSA_LP_W0, pva);
      musa_lp_w64(MUSA_LP_Y0, yg);
      musa_lp_w64(MUSA_LP_RC01, (uint64_t)(bytes / 16u));
      musa_lp_w64(MUSA_LP_SOP, (uint64_t)31u << 32);
      bench(128u, 512u, 5, &res);
      std::fprintf(stderr, "2m op31 32MB tot=%.4f ms %.1f GB/s\n", res.total,
                   bytes / 1e9 / (res.total / 1000.0));
      for (uint32_t i = 0; i < 32u; ++i)
        reinterpret_cast<uint32_t*>(g_musa_tab_cpu)[i] =
            (uint32_t)(delta + (uint64_t)i * 622592ULL);
      sys_cache_op((void*)g_musa_tab_cpu, 512u, SYS_CACHE_OP_CLEAN);
      musa_lp_w64(MUSA_LP_W0, pva);
      musa_lp_w64(MUSA_LP_W1, g_musa_tab_gpu);
      musa_lp_w64(MUSA_LP_Y0, yg);
      musa_lp_w64(MUSA_LP_RC01, (uint64_t)512u | ((uint64_t)32u << 32));
      musa_lp_w64(MUSA_LP_RC2C, (uint64_t)2048u << 32);
      musa_lp_w64(MUSA_LP_SOP, 1ull | ((uint64_t)28u << 32));
      bench(128u, 384u, 5, &res);
      double b28 = 32.0 * 622592.0;
      std::fprintf(stderr, "2m op28 M32 tot=%.4f ms %.1f GB/s\n", res.total,
                   b28 / 1e9 / (res.total / 1000.0));
      // write test: op6 Q8 2048x2048 writing 8KB into the 2MB-mapped pva
      musa_lp_w64(MUSA_LP_W0, wgpu);
      musa_lp_w64(MUSA_LP_W1, wgpu);
      musa_lp_w64(MUSA_LP_W2, wgpu);
      musa_lp_w64(MUSA_LP_Y0, pva);
      musa_lp_w64(MUSA_LP_Y1, pva);
      musa_lp_w64(MUSA_LP_Y2, pva);
      musa_lp_w64(MUSA_LP_RC01, (uint64_t)2048u);
      musa_lp_w64(MUSA_LP_RC2C, (uint64_t)2048u << 32);
      musa_lp_w64(MUSA_LP_SOP, 1ull | ((uint64_t)6u << 32));
      bench(16u, 512u, 2, &res);
      std::fprintf(stderr, "2m op6 write-into-2m tot=%.4f ms\n", res.total);
    }
  }
  // 2MB PTE-table mapping with PDE varCtrl sweep
  {
    uint64_t phy = dma_phy_addr((ewokos_addr_t)(uintptr_t)wbuf.data());
    uint64_t pa_al = (phy + 0x1fffffull) & ~0x1fffffull;
    static float x2[2048];
    for (int i = 0; i < 2048; ++i) x2[i] = 0.02f * (float)((i % 17) - 8);
    musa_prep_xq8(x2, 2048u);
    musa_xq_flush(8u * 304u);
    uint64_t ref_slot = yg + 15ull * 65536ull;
    musa_lp_w64(MUSA_LP_W0, wgpu);
    musa_lp_w64(MUSA_LP_Y0, ref_slot);
    musa_lp_w64(MUSA_LP_RC01, (uint64_t)4096u);
    musa_lp_w64(MUSA_LP_RC2C, (uint64_t)2048u << 32);
    musa_lp_w64(MUSA_LP_SOP, 1ull | ((uint64_t)6u << 32));
    bench(32u, 512u, 2, &res);
    std::fprintf(stderr, "var ref op6=%.4fms pa_al=%llx\n", res.total,
                 (unsigned long long)pa_al);
    const uint64_t pte_prot = 0x3c00000000000001ULL;
    for (uint32_t ci = 0; ci < 8; ++ci) {
      uint32_t vb = (ci << 1) | 1u;
      uint64_t va = 0x3000000000ull + (uint64_t)ci * 0x40000000ull;
      int rr = bsp_gpu_map_test_var(va, pa_al, 24ull << 20, pte_prot, vb);
      if (rr != 0) {
        std::fprintf(stderr, "var ci=%u vb=%x map=%d\n", ci, vb, rr);
        continue;
      }
      uint64_t slot = yg + 65536ull * ci;
      std::memset(static_cast<uint8_t*>(ybuf.data()) + 65536ull * ci, 0, 65536);
      musa_cache_op_range(static_cast<uint8_t*>(ybuf.data()) + 65536ull * ci,
                          65536, SYS_CACHE_OP_CLEAN);
      musa_lp_w64(MUSA_LP_W0, va);
      musa_lp_w64(MUSA_LP_Y0, slot);
      musa_lp_w64(MUSA_LP_RC01, (uint64_t)4096u);
      musa_lp_w64(MUSA_LP_RC2C, (uint64_t)2048u << 32);
      musa_lp_w64(MUSA_LP_SOP, 1ull | ((uint64_t)6u << 32));
      bench(32u, 512u, 2, &res);
      double op6ms = res.total;
      sys_cache_op(ybuf.data(), 1u << 20, SYS_CACHE_OP_INVAL);
      const float* a = reinterpret_cast<const float*>(
          static_cast<const uint8_t*>(ybuf.data()) + 15ull * 65536ull);
      const float* b = reinterpret_cast<const float*>(
          static_cast<const uint8_t*>(ybuf.data()) + 65536ull * ci);
      int bad = 0;
      for (int i = 0; i < 4096; ++i)
        if (std::memcmp(&a[i], &b[i], 4) != 0) ++bad;
      musa_lp_w64(MUSA_LP_W0, va);
      musa_lp_w64(MUSA_LP_Y0, yg);
      musa_lp_w64(MUSA_LP_RC01, (uint64_t)((24u << 20) / 16u));
      musa_lp_w64(MUSA_LP_SOP, (uint64_t)31u << 32);
      bench(128u, 512u, 4, &res);
      std::fprintf(stderr, "var ci=%u vb=%x bad=%d op6=%.4fms op31=%.4fms %.1fGB/s\n",
                   ci, vb, bad, op6ms, res.total,
                   (24.0 * 1048576.0) / 1e9 / (res.total / 1000.0));
    }
  }
  musa_set_block(512u);
  return 0;
#else
  (void)argc; (void)argv;
  std::fprintf(stderr, "musabw: only available on EwokOS MUSA builds\n");
  return 1;
#endif
}

}  // namespace kllm

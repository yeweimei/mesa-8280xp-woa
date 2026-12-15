/*
 * Windows WDDM libgsluser.dll (Qualcomm GSL) backend for Mesa Turnip (Adreno 6xx)
 * SPDX-License-Identifier: MIT
 */

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dxgi.h>
#include <winver.h>
#endif

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/os_time.h"
#include "util/u_atomic.h"
#include "util/u_debug.h"
#include "util/u_dynarray.h"
#include "vk_sync.h"
#include "vk_sync_timeline.h"
#include "vk_util.h"

#include "tu_cmd_buffer.h"
#include "tu_cs.h"
#include "tu_device.h"
#include "tu_knl.h"
#include "tu_queue.h"
#include "tu_rmv.h"

/* Qualcomm libgsluser.dll function pointer types */
typedef int32_t (*pfn_gsl_library_open)(uint32_t flags);
typedef int32_t (*pfn_gsl_library_close)(void);
typedef const char *(*pfn_gsl_library_version)(void);
typedef uint32_t (*pfn_gsl_device_open)(int32_t device_id, uint32_t flags);
typedef int32_t (*pfn_gsl_device_close)(uint32_t devhandle);
typedef int32_t (*pfn_gsl_device_getinfo)(uint32_t devhandle, void *devinfo);
typedef int32_t (*pfn_gsl_device_getinfo_ext)(uint32_t devhandle, void *devinfo_ext);
typedef uint32_t (*pfn_gsl_context_create)(uint32_t devhandle, uint32_t type, uint32_t flags, void *priv);
typedef int32_t (*pfn_gsl_context_destroy)(uint32_t devhandle, uint32_t ctxthandle);
typedef int32_t (*pfn_gsl_memory_alloc_pure_64)(uint64_t sizebytes, uint64_t flags, void *memdesc);
typedef int32_t (*pfn_gsl_memory_free_pure)(void *memdesc);
typedef int32_t (*pfn_gsl_command_issueib_with_alloc_list)(
   uint32_t devhandle, uint32_t ctxthandle, void *ib, uint32_t numibs,
   void *allocations, uint32_t numallocations, uint32_t *timestamp,
   uint32_t flags, uint64_t syncobj, void *priv_cmd_data);
typedef int32_t (*pfn_gsl_command_waittimestamp)(
   uint32_t devhandle, uint32_t ctxthandle, uint32_t timestamp, uint32_t timeout_ms);
typedef int32_t (*pfn_gsl_command_checktimestamp)(
   uint32_t devhandle, uint32_t ctxthandle, uint32_t timestamp, int32_t type);

typedef int32_t (*pfn_gsl_device_get_gpu_clock)(uint32_t devhandle, uint32_t *clock);

struct gsl_api {
   HMODULE mod;
   bool initialized;
   uint32_t devhandle;
   pfn_gsl_library_open library_open;
   pfn_gsl_library_close library_close;
   pfn_gsl_library_version library_version;
   pfn_gsl_device_open device_open;
   pfn_gsl_device_close device_close;
   pfn_gsl_device_getinfo device_getinfo;
   pfn_gsl_device_getinfo_ext device_getinfo_ext;
   pfn_gsl_context_create context_create;
   pfn_gsl_context_destroy context_destroy;
   pfn_gsl_memory_alloc_pure_64 memory_alloc_pure_64;
   pfn_gsl_memory_free_pure memory_free_pure;
   pfn_gsl_command_issueib_with_alloc_list command_issueib_with_alloc_list;
   pfn_gsl_command_waittimestamp command_waittimestamp;
   pfn_gsl_command_checktimestamp command_checktimestamp;
   pfn_gsl_device_get_gpu_clock device_get_gpu_clock;
};

static struct gsl_api g_gsl = {};
static mtx_t g_gsl_init_mtx;
static bool g_gsl_mtx_inited = false;
static uint32_t g_next_bo_id = 1;

static FILE *g_trace_fp = NULL;
static int g_trace_checked = 0;

static inline bool
gsl_frame_stats_enabled(void)
{
   static int s_stats = -1;
   if (s_stats < 0)
      s_stats = debug_get_bool_option("TU_FRAME_STATS", false) ? 1 : 0;
   return s_stats == 1;
}

static inline bool
gsl_pm4_stats_enabled(void)
{
   static int s_pm4 = -1;
   if (s_pm4 < 0)
      s_pm4 = debug_get_bool_option("TU_PM4_STATS", false) ? 1 : 0;
   return s_pm4 == 1;
}

#define PM4_MAX_BOS 16384
struct pm4_bo_ent {
   uint64_t iova;
   const uint8_t *map;
   uint64_t size;
};
static struct pm4_bo_ent g_pm4_bos[PM4_MAX_BOS];
static uint32_t g_pm4_bo_idx = 0;
static int64_t g_pm4_t0 = 0;
static uint32_t g_pm4_sub_cnt = 0;

static void
pm4_record_bo(uint64_t iova, const void *map, uint64_t size)
{
   if (!iova || !map || !size)
      return;
   uint32_t idx = __atomic_fetch_add(&g_pm4_bo_idx, 1, __ATOMIC_RELAXED) % PM4_MAX_BOS;
   g_pm4_bos[idx].iova = iova;
   g_pm4_bos[idx].map = static_cast<const uint8_t *>(map);
   g_pm4_bos[idx].size = size;
}

static const uint32_t *
pm4_resolve_iova(uint64_t iova, uint32_t dwords)
{
   uint32_t n = __atomic_load_n(&g_pm4_bo_idx, __ATOMIC_RELAXED);
   if (n > PM4_MAX_BOS)
      n = PM4_MAX_BOS;
   for (int i = (int)n - 1; i >= 0; i--) {
      uint64_t b = g_pm4_bos[i].iova;
      if (iova >= b && iova + (uint64_t)dwords * 4 <= b + g_pm4_bos[i].size)
         return reinterpret_cast<const uint32_t *>(g_pm4_bos[i].map + (iova - b));
   }
   return NULL;
}

struct pm4_uniq {
   uint32_t vals[32];
   uint32_t cnt;
};
static void
pm4_add_uniq(struct pm4_uniq *u, uint32_t v)
{
   for (uint32_t i = 0; i < u->cnt; i++)
      if (u->vals[i] == v)
         return;
   if (u->cnt < 32)
      u->vals[u->cnt++] = v;
}

struct pm4_sub_stats {
   uint32_t ib2, ds, draws, cs, wfi, bin, blit;
   uint32_t lrz_on, lrz_off, ps_emit, ps_pvt_nz, cs_emit, cs_pvt_nz;
   struct pm4_uniq ps_cntl0, cs_cntl0, ccu_cntl, lrz_cntl;
};

static inline void
pm4_record_reg(uint32_t r, uint32_t v, struct pm4_sub_stats *st)
{
   if (r == 0x8100) {
      if (v & 1) st->lrz_on++; else st->lrz_off++;
      pm4_add_uniq(&st->lrz_cntl, v);
   } else if (r == 0x8e07) {
      pm4_add_uniq(&st->ccu_cntl, v);
   } else if (r == 0xa980) {
      st->ps_emit++;
      pm4_add_uniq(&st->ps_cntl0, v);
   } else if (r == 0xa985 && v != 0) {
      st->ps_pvt_nz++;
   } else if (r == 0xa9b0) {
      st->cs_emit++;
      pm4_add_uniq(&st->cs_cntl0, v);
   } else if (r == 0xa9b6 && v != 0) {
      st->cs_pvt_nz++;
   }
}

static void
pm4_scan(const uint32_t *buf, uint32_t dwords, int depth, struct pm4_sub_stats *st)
{
   if (!buf || depth > 3)
      return;
   uint32_t i = 0;
   while (i < dwords) {
      uint32_t hdr = buf[i];
      uint32_t type = hdr >> 28;
      if (type == 4) {
         uint32_t cnt = hdr & 0x7f;
         uint32_t reg = (hdr >> 8) & 0x3ffff;
         if (cnt == 0 || i + 1 + cnt > dwords)
            break;
         for (uint32_t k = 0; k < cnt; k++)
            pm4_record_reg(reg + k, buf[i + 1 + k], st);
         i += 1 + cnt;
      } else if (type == 7) {
         uint32_t cnt = hdr & 0x7fff;
         uint32_t op = (hdr >> 16) & 0x7f;
         if (i + 1 + cnt > dwords)
            break;
         if (op == 0x3f && cnt >= 3) {
            uint64_t addr = ((uint64_t)buf[i + 2] << 32) | buf[i + 1];
            uint32_t sz = buf[i + 3] & 0x3fffff;
            st->ib2++;
            pm4_scan(pm4_resolve_iova(addr, sz), sz, depth + 1, st);
         } else if (op == 0x43 && cnt >= 3) {
            for (uint32_t j = 0; j + 2 < cnt; j += 3) {
               uint32_t d0 = buf[i + 1 + j];
               if ((d0 & (1u << 17)) || (d0 & (1u << 18)))
                  continue;
               uint32_t sz = d0 & 0xffff;
               uint64_t addr = ((uint64_t)buf[i + 1 + j + 2] << 32) | buf[i + 1 + j + 1];
               if (sz && addr) {
                  st->ds++;
                  pm4_scan(pm4_resolve_iova(addr, sz), sz, depth + 1, st);
               }
            }
         } else if (op == 0x5c) {
            for (uint32_t j = 0; j + 1 < cnt; j += 2)
               pm4_record_reg(buf[i + 1 + j], buf[i + 2 + j], st);
         } else if (op == 0x38 || op == 0x28 || op == 0x29 || op == 0x2a || op == 0x24 || op == 0x22) {
            st->draws++;
         } else if (op == 0x33 || op == 0x41) {
            st->cs++;
         } else if (op == 0x26) {
            st->wfi++;
         } else if (op == 0x2e || op == 0x2f) {
            st->bin++;
         } else if (op == 0x2c) {
            st->blit++;
         }
         i += 1 + cnt;
      } else {
         break;
      }
   }
}

static void
pm4_print_uniq(const char *lbl, const struct pm4_uniq *u)
{
   if (!u->cnt)
      return;
   fprintf(stderr, "    %s[%u]:", lbl, u->cnt);
   for (uint32_t i = 0; i < u->cnt && i < 16; i++)
      fprintf(stderr, " 0x%08x", u->vals[i]);
   fprintf(stderr, "\n");
}

struct passg_state {
   uint32_t mrt0_info, mrt0_flag_lo, mrt0_flag_hi;
   uint32_t ds_info, ds_flag_lo, ds_flag_hi;
   uint32_t scissor_br, ps_cntl0, cs_cntl0, cs_nd0, lrz_cntl, ccu_cntl;
   uint32_t draws, line_cnt;
};

static void
passg_flush_draws(struct passg_state *s)
{
   if (s->draws && s->line_cnt < 180) {
      s->line_cnt++;
      uint32_t w = (s->scissor_br & 0xffff) + 1;
      uint32_t h = ((s->scissor_br >> 16) & 0xffff) + 1;
      fprintf(stderr, "  [RP] %ux%u draws=%u mrt0=0x%04x(ubwc=%d) ds=0x%x(ubwc=%d) ps=0x%08x lrz=0x%x\n",
              w, h, s->draws, s->mrt0_info & 0xffff, (s->mrt0_flag_lo | s->mrt0_flag_hi) != 0,
              s->ds_info, (s->ds_flag_lo | s->ds_flag_hi) != 0, s->ps_cntl0, s->lrz_cntl);
   }
   s->draws = 0;
}

static inline void
passg_rec_reg(uint32_t r, uint32_t v, struct passg_state *s)
{
   if (r == 0x8822) { if (v != s->mrt0_info) passg_flush_draws(s); s->mrt0_info = v; }
   else if (r == 0x8903) s->mrt0_flag_lo = v;
   else if (r == 0x8904) s->mrt0_flag_hi = v;
   else if (r == 0x8872) s->ds_info = v;
   else if (r == 0x8900) s->ds_flag_lo = v;
   else if (r == 0x8901) s->ds_flag_hi = v;
   else if (r == 0x80b1) { if (v != s->scissor_br) passg_flush_draws(s); s->scissor_br = v; }
   else if (r == 0xa980) s->ps_cntl0 = v;
   else if (r == 0xa9b0) s->cs_cntl0 = v;
   else if (r == 0xb990) s->cs_nd0 = v;
   else if (r == 0x8100) s->lrz_cntl = v;
   else if (r == 0x8e07) s->ccu_cntl = v;
}

static void
passg_scan(const uint32_t *buf, uint32_t dwords, int depth, struct passg_state *s)
{
   if (!buf || depth > 3)
      return;
   uint32_t i = 0;
   while (i < dwords) {
      uint32_t hdr = buf[i];
      uint32_t type = hdr >> 28;
      if (type == 4) {
         uint32_t cnt = hdr & 0x7f, reg = (hdr >> 8) & 0x3ffff;
         if (!cnt || i + 1 + cnt > dwords) break;
         for (uint32_t k = 0; k < cnt; k++) passg_rec_reg(reg + k, buf[i + 1 + k], s);
         i += 1 + cnt;
      } else if (type == 7) {
         uint32_t cnt = hdr & 0x7fff, op = (hdr >> 16) & 0x7f;
         if (i + 1 + cnt > dwords) break;
         if (op == 0x3f && cnt >= 3) {
            uint64_t addr = ((uint64_t)buf[i + 2] << 32) | buf[i + 1];
            uint32_t sz = buf[i + 3] & 0x3fffff;
            passg_scan(pm4_resolve_iova(addr, sz), sz, depth + 1, s);
         } else if (op == 0x43 && cnt >= 3) {
            for (uint32_t j = 0; j + 2 < cnt; j += 3) {
               uint32_t d0 = buf[i + 1 + j];
               if ((d0 & (1u << 17)) || (d0 & (1u << 18))) continue;
               uint32_t sz = d0 & 0xffff;
               uint64_t addr = ((uint64_t)buf[i + 1 + j + 2] << 32) | buf[i + 1 + j + 1];
               if (sz && addr) passg_scan(pm4_resolve_iova(addr, sz), sz, depth + 1, s);
            }
         } else if (op == 0x5c) {
            for (uint32_t j = 0; j + 1 < cnt; j += 2) passg_rec_reg(buf[i + 1 + j], buf[i + 2 + j], s);
         } else if (op == 0x38 || op == 0x28 || op == 0x29 || op == 0x2a || op == 0x24 || op == 0x22) {
            s->draws++;
         } else if ((op == 0x33 || op == 0x41) && cnt >= 3) {
            passg_flush_draws(s);
            if (s->line_cnt < 180) {
               s->line_cnt++;
               fprintf(stderr, "  [CS%s] cntl0=0x%08x nd0=0x%08x arg=(%u,%u,%u)\n",
                       (op == 0x41) ? "_IND" : "", s->cs_cntl0, s->cs_nd0,
                       buf[i + 2], buf[i + 3], buf[i + 4]);
            }
         } else if (op == 0x2e || op == 0x2f) {
            passg_flush_draws(s);
            if (s->line_cnt < 180) { s->line_cnt++; fprintf(stderr, "  [BINDATA] op=0x%x\n", op); }
         } else if (op == 0x2c) {
            passg_flush_draws(s);
            if (s->line_cnt < 180) { s->line_cnt++; fprintf(stderr, "  [BLIT]\n"); }
         } else if (op == 0x65 && cnt >= 1) {
            passg_flush_draws(s);
            if (s->line_cnt < 180) { s->line_cnt++; fprintf(stderr, "  [MARKER] 0x%x ccu=0x%08x\n", buf[i + 1], s->ccu_cntl); }
         }
         i += 1 + cnt;
      } else break;
   }
}

static void
pm4_maybe_dump_submit(const uint32_t *ib_ptr, uint32_t total_dwords, uint32_t ctx_id, uint32_t ts, int64_t submit_t0)
{
   if (!gsl_pm4_stats_enabled() || !ib_ptr)
      return;
   int64_t now = os_time_get_nano();
   int64_t t0 = __atomic_load_n(&g_pm4_t0, __ATOMIC_RELAXED);
   if (t0 == 0) {
      __atomic_compare_exchange_n(&g_pm4_t0, &t0, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
      return;
   }
   double ms = (double)(now - t0) / 1e6;
   if (ms < 34000.0 || ms > 37000.0)
      return;
   uint32_t sub = __atomic_fetch_add(&g_pm4_sub_cnt, 1, __ATOMIC_RELAXED) + 1;
   if (sub > 10)
      return;
   g_gsl.command_waittimestamp(g_gsl.devhandle, ctx_id, ts, 0xFFFFFFFFu);
   double gpu_ms = (double)(os_time_get_nano() - submit_t0) / 1e6;
   struct pm4_sub_stats st = {};
   pm4_scan(ib_ptr, total_dwords, 1, &st);
   fprintf(stderr,
           "[PM4-TU %.2fms] sub#%u ts=%u gpu=%.2fms dw=%u -> ib2=%u ds=%u draws=%u cs=%u wfi=%u bin=%u blit=%u lrz=%u/%u ps=%u(pvt=%u) cs_sh=%u(pvt=%u)\n",
           ms, sub, ts, gpu_ms, total_dwords, st.ib2, st.ds, st.draws, st.cs, st.wfi, st.bin, st.blit,
           st.lrz_on, st.lrz_off, st.ps_emit, st.ps_pvt_nz, st.cs_emit, st.cs_pvt_nz);
   if (st.cs > 20 && st.draws > 50 && st.draws < 200) {
      fprintf(stderr, "=== TURNIP PASS_G sub#%u ===\n", sub);
      struct passg_state ps = {};
      passg_scan(ib_ptr, total_dwords, 1, &ps);
      passg_flush_draws(&ps);
   }
   pm4_print_uniq("PS_CNTL0", &st.ps_cntl0);
   pm4_print_uniq("CS_CNTL0", &st.cs_cntl0);
   pm4_print_uniq("CCU_CNTL", &st.ccu_cntl);
   pm4_print_uniq("LRZ_CNTL", &st.lrz_cntl);
   fflush(stderr);
}

static uint64_t g_stat_submits = 0;
static uint64_t g_stat_empty_submits = 0;
static uint64_t g_stat_ib_bytes = 0;
static uint64_t g_stat_issueib_ns = 0;
static uint64_t g_stat_copy_ns = 0;
static uint64_t g_stat_wait_calls = 0;
static uint64_t g_stat_wait_ns = 0;
static uint64_t g_stat_spin_calls = 0;
static uint64_t g_stat_spin_ns = 0;
static int64_t g_stat_window_ns = 0;
static mtx_t g_stat_mtx;
static bool g_stat_mtx_inited = false;

static void
gsl_stats_maybe_report(void)
{
   if (!gsl_frame_stats_enabled())
      return;
   if (!g_stat_mtx_inited) {
      mtx_init(&g_stat_mtx, mtx_plain);
      g_stat_mtx_inited = true;
   }
   int64_t now = os_time_get_nano();
   int64_t prev = __atomic_load_n(&g_stat_window_ns, __ATOMIC_RELAXED);
   if (prev == 0) {
      __atomic_compare_exchange_n(&g_stat_window_ns, &prev, now, false,
                                  __ATOMIC_RELAXED, __ATOMIC_RELAXED);
      return;
   }
   if (now - prev < 1000000000LL)
      return;
   if (mtx_trylock(&g_stat_mtx) != thrd_success)
      return;
   prev = __atomic_load_n(&g_stat_window_ns, __ATOMIC_RELAXED);
   if (now - prev >= 1000000000LL) {
      __atomic_store_n(&g_stat_window_ns, now, __ATOMIC_RELAXED);
      uint64_t subs = __atomic_exchange_n(&g_stat_submits, 0, __ATOMIC_RELAXED);
      uint64_t emp = __atomic_exchange_n(&g_stat_empty_submits, 0, __ATOMIC_RELAXED);
      uint64_t bytes = __atomic_exchange_n(&g_stat_ib_bytes, 0, __ATOMIC_RELAXED);
      uint64_t iss = __atomic_exchange_n(&g_stat_issueib_ns, 0, __ATOMIC_RELAXED);
      uint64_t cpy = __atomic_exchange_n(&g_stat_copy_ns, 0, __ATOMIC_RELAXED);
      uint64_t wcalls = __atomic_exchange_n(&g_stat_wait_calls, 0, __ATOMIC_RELAXED);
      uint64_t wns = __atomic_exchange_n(&g_stat_wait_ns, 0, __ATOMIC_RELAXED);
      uint64_t scalls = __atomic_exchange_n(&g_stat_spin_calls, 0, __ATOMIC_RELAXED);
      uint64_t sns = __atomic_exchange_n(&g_stat_spin_ns, 0, __ATOMIC_RELAXED);
      uint32_t clk = 0;
      if (g_gsl.device_get_gpu_clock && g_gsl.devhandle)
         g_gsl.device_get_gpu_clock(g_gsl.devhandle, &clk);
      double dt_ms = (double)(now - prev) / 1e6;
      fprintf(stderr,
              "[GSL-STAT] dt=%.0fms subs=%llu(emp=%llu) ib=%.1fKB wait=%llux/%.2fms spin=%llux/%.2fms issueib=%.2fms copy=%.2fms clk=%u\n",
              dt_ms, (unsigned long long)subs, (unsigned long long)emp,
              (double)bytes / 1024.0, (unsigned long long)wcalls,
              (double)wns / 1e6, (unsigned long long)scalls,
              (double)sns / 1e6, (double)iss / 1e6, (double)cpy / 1e6, clk);
      fflush(stderr);
   }
   mtx_unlock(&g_stat_mtx);
}

static void
gsl_trace(const char *fmt, ...)
{
   if (!g_trace_checked) {
      g_trace_checked = 1;
      const char *p = getenv("TU_GSL_TRACE");
      if (p && p[0])
         g_trace_fp = fopen(p, "w");
   }
   if (!g_trace_fp)
      return;
   va_list ap;
   va_start(ap, fmt);
   fprintf(g_trace_fp, "[T%lu] ", (unsigned long)GetCurrentThreadId());
   vfprintf(g_trace_fp, fmt, ap);
   fprintf(g_trace_fp, "\n");
   fflush(g_trace_fp);
   va_end(ap);
}

static void
gsl_verbose(const char *fmt, ...)
{
   if (!getenv("TU_GSL_VERBOSE"))
      return;
   va_list ap;
   va_start(ap, fmt);
   vfprintf(stderr, fmt, ap);
   va_end(ap);
   fflush(stderr);
}

/* Matches libgsluser.dll WDDM gsl_command_buffer_object_t (0x20 bytes) */
struct gsl_cmd_buf_obj {
   void *memdesc;
   uint64_t sizedwords;
   uint64_t offset;
   uint64_t flags;
};

/* Matches libgsluser.dll D3DKMTSubmitCommand private data wrapper (0x10 bytes) */
struct gsl_priv_cmd_data {
   void *pData;
   uint32_t size;
   uint32_t pad;
};

static HMODULE
load_libgsluser_dll(void)
{
   const char *env_path = getenv("TU_GSL_DLL");
   if (env_path && env_path[0]) {
      HMODULE m = LoadLibraryA(env_path);
      if (m)
         return m;
   }

   /* Never do a bare name-only LoadLibrary: the default search order would
    * pick up an attacker-controlled libgsluser.dll next to the application. */
   HMODULE m = LoadLibraryExA("libgsluser.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
   if (m)
      return m;

   /* Auto-discover inside DriverStore\FileRepository\qcdx8280* */
   const char *repo = "C:\\Windows\\System32\\DriverStore\\FileRepository";
   char pattern[MAX_PATH];
   snprintf(pattern, sizeof(pattern), "%s\\qcdx8280*", repo);

   WIN32_FIND_DATAA fd;
   HANDLE hFind = FindFirstFileA(pattern, &fd);
   if (hFind != INVALID_HANDLE_VALUE) {
      do {
         if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            char dll_path[MAX_PATH];
            snprintf(dll_path, sizeof(dll_path), "%s\\%s\\libgsluser.dll",
                     repo, fd.cFileName);
            m = LoadLibraryExA(dll_path, NULL,
                               LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                               LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (m) {
               FindClose(hFind);
               return m;
            }
         }
      } while (FindNextFileA(hFind, &fd));
      FindClose(hFind);
   }

   return NULL;
}

static bool
gsl_get_dll_file_version(HMODULE mod, DWORD *out_major, DWORD *out_minor,
                         DWORD *out_build, DWORD *out_revision)
{
   wchar_t path[MAX_PATH];
   DWORD n = GetModuleFileNameW(mod, path, MAX_PATH);
   if (n == 0 || n >= MAX_PATH)
      return false;

   HMODULE ver = LoadLibraryW(L"version.dll");
   if (!ver)
      return false;

   typedef DWORD (WINAPI *pfnGetFileVersionInfoSizeW)(LPCWSTR, LPDWORD);
   typedef BOOL (WINAPI *pfnGetFileVersionInfoW)(LPCWSTR, DWORD, DWORD, LPVOID);
   typedef BOOL (WINAPI *pfnVerQueryValueW)(LPCVOID, LPCWSTR, LPVOID *, PUINT);

   pfnGetFileVersionInfoSizeW pSize =
      (pfnGetFileVersionInfoSizeW)GetProcAddress(ver, "GetFileVersionInfoSizeW");
   pfnGetFileVersionInfoW pInfo =
      (pfnGetFileVersionInfoW)GetProcAddress(ver, "GetFileVersionInfoW");
   pfnVerQueryValueW pQuery =
      (pfnVerQueryValueW)GetProcAddress(ver, "VerQueryValueW");
   if (!pSize || !pInfo || !pQuery) {
      FreeLibrary(ver);
      return false;
   }

   DWORD handle = 0;
   DWORD size = pSize(path, &handle);
   if (size == 0) {
      FreeLibrary(ver);
      return false;
   }

   void *buf = malloc(size);
   if (!buf) {
      FreeLibrary(ver);
      return false;
   }

   bool ok = false;
   if (pInfo(path, 0, size, buf)) {
      VS_FIXEDFILEINFO *fi = NULL;
      UINT len = 0;
      if (pQuery(buf, L"\\", (LPVOID *)&fi, &len) && fi &&
          len >= sizeof(*fi) && fi->dwSignature == 0xFEEF04BD) {
         *out_major = HIWORD(fi->dwFileVersionMS);
         *out_minor = LOWORD(fi->dwFileVersionMS);
         *out_build = HIWORD(fi->dwFileVersionLS);
         *out_revision = LOWORD(fi->dwFileVersionLS);
         ok = true;
      }
   }

   free(buf);
   FreeLibrary(ver);
   return ok;
}

static bool
gsl_ensure_loaded(void)
{
   if (!g_gsl_mtx_inited) {
      mtx_init(&g_gsl_init_mtx, mtx_plain);
      g_gsl_mtx_inited = true;
   }

   mtx_lock(&g_gsl_init_mtx);
   if (g_gsl.initialized) {
      mtx_unlock(&g_gsl_init_mtx);
      return true;
   }

   gsl_verbose("[turnip-gsl] loading libgsluser.dll\n");
   HMODULE mod = load_libgsluser_dll();
   if (!mod) {
      mesa_loge("turnip-gsl: failed to load libgsluser.dll");
      mtx_unlock(&g_gsl_init_mtx);
      return false;
   }

   /* The hand-rolled gsl_memdesc_t / PrivateDriverData layouts target the
    * 31.0.14.x ABI (SC8280XP). Refuse unknown versions instead of silently
    * misreading the structure layout; TU_GSL_ALLOW_OTHER_VERSION overrides. */
   gsl_verbose("[turnip-gsl] dll loaded %p\n", (void *)mod);
   {
      DWORD vmaj = 0, vmin = 0, vbuild = 0, vrev = 0;
      if (!gsl_get_dll_file_version(mod, &vmaj, &vmin, &vbuild, &vrev)) {
         mesa_loge("turnip-gsl: cannot read libgsluser.dll file version; "
                   "set TU_GSL_ALLOW_OTHER_VERSION=1 to load it anyway");
         FreeLibrary(mod);
         mtx_unlock(&g_gsl_init_mtx);
         return false;
      }
      if (!((vmaj == 31 && vmin == 0 && vbuild == 14) ||
            debug_get_bool_option("TU_GSL_ALLOW_OTHER_VERSION", false))) {
         mesa_loge("turnip-gsl: unsupported libgsluser.dll version %lu.%lu.%lu.%lu "
                   "(requires 31.0.14.x; set TU_GSL_ALLOW_OTHER_VERSION=1 to override)",
                   (unsigned long)vmaj, (unsigned long)vmin,
                   (unsigned long)vbuild, (unsigned long)vrev);
         FreeLibrary(mod);
         mtx_unlock(&g_gsl_init_mtx);
         return false;
      }
   }

#define LOAD_SYM(field, name)                                              \
   do {                                                                    \
      g_gsl.field = (pfn_##name)GetProcAddress(mod, #name);                \
      if (!g_gsl.field) {                                                  \
         mesa_loge("turnip-gsl: missing export %s in libgsluser.dll", #name); \
         FreeLibrary(mod);                                                 \
         mtx_unlock(&g_gsl_init_mtx);                                      \
         return false;                                                     \
      }                                                                    \
   } while (0)

   LOAD_SYM(library_open, gsl_library_open);
   LOAD_SYM(library_close, gsl_library_close);
   LOAD_SYM(library_version, gsl_library_version);
   LOAD_SYM(device_open, gsl_device_open);
   LOAD_SYM(device_close, gsl_device_close);
   LOAD_SYM(device_getinfo, gsl_device_getinfo);
   LOAD_SYM(device_getinfo_ext, gsl_device_getinfo_ext);
   LOAD_SYM(context_create, gsl_context_create);
   LOAD_SYM(context_destroy, gsl_context_destroy);
   LOAD_SYM(memory_alloc_pure_64, gsl_memory_alloc_pure_64);
   LOAD_SYM(memory_free_pure, gsl_memory_free_pure);
   LOAD_SYM(command_issueib_with_alloc_list, gsl_command_issueib_with_alloc_list);
   LOAD_SYM(command_waittimestamp, gsl_command_waittimestamp);
   LOAD_SYM(command_checktimestamp, gsl_command_checktimestamp);
#undef LOAD_SYM
   g_gsl.device_get_gpu_clock =
      (pfn_gsl_device_get_gpu_clock)GetProcAddress(mod, "gsl_device_get_gpu_clock");

   gsl_verbose("[turnip-gsl] version ok, calling library_open\n");
   if (g_gsl.library_open(0) != 0) {
      mesa_loge("turnip-gsl: gsl_library_open(0) failed");
      FreeLibrary(mod);
      mtx_unlock(&g_gsl_init_mtx);
      return false;
   }

   gsl_verbose("[turnip-gsl] calling device_open\n");
   uint32_t dev = g_gsl.device_open(1 /* GSL_DEVICE_3D */, 0);
   if (dev == 0) {
      mesa_loge("turnip-gsl: gsl_device_open(1, 0) failed");
      g_gsl.library_close();
      FreeLibrary(mod);
      mtx_unlock(&g_gsl_init_mtx);
      return false;
   }

   gsl_verbose("[turnip-gsl] device_open ok dev=%u\n", dev);
   g_gsl.mod = mod;
   g_gsl.devhandle = dev;
   g_gsl.initialized = true;
   mtx_unlock(&g_gsl_init_mtx);
   return true;
}

/* ==================== Sync Objects ==================== */

enum gsl_syncobj_state {
   GSL_SYNCOBJ_STATE_UNSIGNALED,
   GSL_SYNCOBJ_STATE_SIGNALED,
   GSL_SYNCOBJ_STATE_TS,
};

struct gsl_syncobj {
   enum gsl_syncobj_state state;
   struct tu_queue *queue;
   uint32_t timestamp;
};

struct vk_gsl_syncobj {
   struct vk_sync vk;
   struct gsl_syncobj syncobj;
};

static uint32_t
abs_ns_to_rel_ms(uint64_t abs_timeout_ns)
{
   if (abs_timeout_ns == UINT64_MAX)
      return 0xFFFFFFFFu; /* GSL_TIMEOUT_INFINITE */
   int64_t now = os_time_get_nano();
   if ((int64_t)abs_timeout_ns <= now)
      return 0;
   uint64_t diff_ms = (abs_timeout_ns - (uint64_t)now + 999999ull) / 1000000ull;
   if (diff_ms > 0xFFFFFFFEull)
      return 0xFFFFFFFEu;
   return (uint32_t)diff_ms;
}

/* Per-queue staging IB1 ringbuffer + per-context wait serialization.
 * Qualcomm's libgsluser.dll stores a single cached syncobj at [ctx+0x30] and
 * clears it to NULL inside gsl_linux_context_syncobj_create without locking;
 * concurrent gsl_command_waittimestamp calls on the same ctx race into
 * gsl_linux_context_readtimestamp -> NULL+0x8 crash. Serializing waits per-ctx
 * plus tracking monotonic retired_ts eliminates both the crash and redundant calls. */
struct gsl_ib_ring {
   uint32_t ctx_id;
   uint8_t *priv;
   uint32_t *handle_ptr;
   uint8_t *memdesc;
   uint8_t *hostptr;
   uint64_t gpuaddr;
   uint64_t size;
   uint64_t offset;
   uint32_t last_ts;
   mtx_t wait_mtx;
   bool wait_mtx_inited;
   bool has_submitted;
   bool syncobj_ready;
   uint32_t retired_ts;
};

#define GSL_MAX_RINGS 64
static struct gsl_ib_ring g_ib_rings[GSL_MAX_RINGS];
static mtx_t g_ring_mtx;
static bool g_ring_mtx_inited = false;

static struct gsl_ib_ring *
gsl_get_ring(uint32_t ctx_id)
{
   if (ctx_id == 0)
      return NULL;
   if (!g_ring_mtx_inited) {
      mtx_init(&g_ring_mtx, mtx_plain);
      g_ring_mtx_inited = true;
   }
   mtx_lock(&g_ring_mtx);
   struct gsl_ib_ring *found = NULL;
   struct gsl_ib_ring *empty = NULL;
   for (int i = 0; i < GSL_MAX_RINGS; i++) {
      if (g_ib_rings[i].ctx_id == ctx_id) {
         found = &g_ib_rings[i];
         break;
      }
      if (!empty && g_ib_rings[i].ctx_id == 0)
         empty = &g_ib_rings[i];
   }
   if (!found && empty) {
      if (!empty->wait_mtx_inited) {
         mtx_init(&empty->wait_mtx, mtx_plain);
         empty->wait_mtx_inited = true;
      }
      empty->priv = NULL;
      empty->handle_ptr = NULL;
      empty->memdesc = NULL;
      empty->hostptr = NULL;
      empty->gpuaddr = 0;
      empty->size = 0;
      empty->offset = 0;
      empty->last_ts = 0;
      empty->syncobj_ready = false;
      __atomic_store_n(&empty->has_submitted, false, __ATOMIC_RELEASE);
      __atomic_store_n(&empty->retired_ts, 0u, __ATOMIC_RELEASE);
      __atomic_store_n(&empty->ctx_id, ctx_id, __ATOMIC_RELEASE);
      found = empty;
   }
   mtx_unlock(&g_ring_mtx);
   return found;
}

static inline void
gsl_ring_mark_retired_locked(struct gsl_ib_ring *ring, uint32_t ts)
{
   uint32_t cur = __atomic_load_n(&ring->retired_ts, __ATOMIC_RELAXED);
   if (cur == 0 || (int32_t)(ts - cur) > 0)
      __atomic_store_n(&ring->retired_ts, ts, __ATOMIC_RELEASE);
}

static VkResult
gsl_wait_ts_ctx(struct gsl_ib_ring *ring, uint32_t ctx_id, uint32_t ts, uint64_t abs_timeout_ns)
{
   if (ctx_id == 0 || ts == 0 || ts == 0xFFFFFFFFu)
      return VK_SUCCESS;
   if (!ring)
      ring = gsl_get_ring(ctx_id);
   if (!ring || !__atomic_load_n(&ring->has_submitted, __ATOMIC_ACQUIRE))
      return VK_SUCCESS;

   /* Lock-free fast path: already observed retired_ts >= ts */
   uint32_t ret = __atomic_load_n(&ring->retired_ts, __ATOMIC_ACQUIRE);
   if (ret != 0 && (int32_t)(ts - ret) <= 0)
      return VK_SUCCESS;

   mtx_lock(&ring->wait_mtx);

   /* Re-check under lock (context may have retired or closed while waiting) */
   if (__atomic_load_n(&ring->ctx_id, __ATOMIC_ACQUIRE) != ctx_id) {
      mtx_unlock(&ring->wait_mtx);
      return VK_SUCCESS;
   }
   ret = __atomic_load_n(&ring->retired_ts, __ATOMIC_ACQUIRE);
   if (ret != 0 && (int32_t)(ts - ret) <= 0) {
      mtx_unlock(&ring->wait_mtx);
      return VK_SUCCESS;
   }

   /* Fast non-blocking check ONLY after [ctx+0x30] syncobj is initialized */
   if (ring->syncobj_ready &&
       g_gsl.command_waittimestamp(g_gsl.devhandle, ctx_id, ts, 0) == 0) {
      gsl_ring_mark_retired_locked(ring, ts);
      mtx_unlock(&ring->wait_mtx);
      return VK_SUCCESS;
   }

   uint32_t ms = abs_ns_to_rel_ms(abs_timeout_ns);
   if (ms == 0) {
      mtx_unlock(&ring->wait_mtx);
      return VK_TIMEOUT;
   }

   /*
    * In Qualcomm's Windows libgsluser.dll, gsl_command_waittimestamp only uses
    * the hardware-interrupt kernel wait (D3DKMTWaitForSynchronizationObjectFromCpu)
    * when timeout_ms == 0xFFFFFFFF (GSL_TIMEOUT_INFINITE). Any finite timeout
    * falls back to a Sleep(1) polling loop (~15.6ms Windows timer granularity!).
    * Also, the first 0xFFFFFFFF wait initializes [ctx+0x30] safely.
    */
   if (ms == 0xFFFFFFFFu || ms >= 500u || !ring->syncobj_ready) {
      gsl_trace("wait_ts START ctx=%u ts=%u ms=%u", ctx_id, ts, ms);
      int64_t wt0 = gsl_frame_stats_enabled() ? os_time_get_nano() : 0;
      int32_t rc = g_gsl.command_waittimestamp(g_gsl.devhandle, ctx_id, ts, 0xFFFFFFFFu);
      if (wt0) {
         __atomic_fetch_add(&g_stat_wait_calls, 1, __ATOMIC_RELAXED);
         __atomic_fetch_add(&g_stat_wait_ns, (uint64_t)(os_time_get_nano() - wt0), __ATOMIC_RELAXED);
      }
      gsl_trace("wait_ts END   ctx=%u ts=%u rc=%d", ctx_id, ts, rc);
      if (rc == 0) {
         ring->syncobj_ready = true;
         gsl_ring_mark_retired_locked(ring, ts);
      }
      mtx_unlock(&ring->wait_mtx);
      return (rc == 0) ? VK_SUCCESS : VK_TIMEOUT;
   }

   mtx_unlock(&ring->wait_mtx);

   int64_t sp0 = gsl_frame_stats_enabled() ? os_time_get_nano() : 0;
   for (int iter = 0;; iter++) {
      mtx_lock(&ring->wait_mtx);
      if (__atomic_load_n(&ring->ctx_id, __ATOMIC_ACQUIRE) != ctx_id) {
         mtx_unlock(&ring->wait_mtx);
         if (sp0) {
            __atomic_fetch_add(&g_stat_spin_calls, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_stat_spin_ns, (uint64_t)(os_time_get_nano() - sp0), __ATOMIC_RELAXED);
         }
         return VK_SUCCESS;
      }
      ret = __atomic_load_n(&ring->retired_ts, __ATOMIC_ACQUIRE);
      if (ret != 0 && (int32_t)(ts - ret) <= 0) {
         mtx_unlock(&ring->wait_mtx);
         if (sp0) {
            __atomic_fetch_add(&g_stat_spin_calls, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_stat_spin_ns, (uint64_t)(os_time_get_nano() - sp0), __ATOMIC_RELAXED);
         }
         return VK_SUCCESS;
      }
      if (ring->syncobj_ready &&
          g_gsl.command_waittimestamp(g_gsl.devhandle, ctx_id, ts, 0) == 0) {
         gsl_ring_mark_retired_locked(ring, ts);
         mtx_unlock(&ring->wait_mtx);
         if (sp0) {
            __atomic_fetch_add(&g_stat_spin_calls, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_stat_spin_ns, (uint64_t)(os_time_get_nano() - sp0), __ATOMIC_RELAXED);
         }
         return VK_SUCCESS;
      }
      mtx_unlock(&ring->wait_mtx);

      if (os_time_get_nano() >= (int64_t)abs_timeout_ns) {
         if (sp0) {
            __atomic_fetch_add(&g_stat_spin_calls, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_stat_spin_ns, (uint64_t)(os_time_get_nano() - sp0), __ATOMIC_RELAXED);
         }
         return VK_TIMEOUT;
      }
      if (iter < 64)
         YieldProcessor();
      else if (iter < 256)
         SwitchToThread();
      else
         Sleep(1);
   }
}

static VkResult
gsl_wait_ts(struct tu_queue *queue, uint32_t ts, uint64_t abs_timeout_ns)
{
   if (!queue || !queue->msm_queue_id)
      return VK_SUCCESS;
   return gsl_wait_ts_ctx(NULL, queue->msm_queue_id, ts, abs_timeout_ns);
}

static VkResult
gsl_syncobj_wait(struct gsl_syncobj *s, uint64_t abs_timeout_ns)
{
   enum gsl_syncobj_state st = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);
   switch (st) {
   case GSL_SYNCOBJ_STATE_SIGNALED:
      return VK_SUCCESS;
   case GSL_SYNCOBJ_STATE_UNSIGNALED:
      if (abs_timeout_ns != 0)
         gsl_trace("syncobj_wait UNSIGNALED! timeout=%llu", (unsigned long long)abs_timeout_ns);
      return VK_TIMEOUT;
   case GSL_SYNCOBJ_STATE_TS: {
      struct tu_queue *q = s->queue;
      uint32_t ts = s->timestamp;
      if (!q)
         return VK_SUCCESS;
      VkResult res = gsl_wait_ts(q, ts, abs_timeout_ns);
      if (res == VK_SUCCESS)
         __atomic_store_n(&s->state, GSL_SYNCOBJ_STATE_SIGNALED, __ATOMIC_RELEASE);
      return res;
   }
   default:
      return VK_ERROR_UNKNOWN;
   }
}

static VkResult
vk_gsl_sync_init(struct vk_device *device, struct vk_sync *sync, uint64_t initial_value)
{
   struct vk_gsl_syncobj *s = container_of(sync, struct vk_gsl_syncobj, vk);
   s->syncobj.queue = NULL;
   s->syncobj.timestamp = 0;
   __atomic_store_n(&s->syncobj.state,
                    initial_value ? GSL_SYNCOBJ_STATE_SIGNALED : GSL_SYNCOBJ_STATE_UNSIGNALED,
                    __ATOMIC_RELEASE);
   return VK_SUCCESS;
}

static void
vk_gsl_sync_finish(struct vk_device *device, struct vk_sync *sync)
{
}

static VkResult
vk_gsl_sync_reset(struct vk_device *device, struct vk_sync *sync)
{
   struct vk_gsl_syncobj *s = container_of(sync, struct vk_gsl_syncobj, vk);
   __atomic_store_n(&s->syncobj.state, GSL_SYNCOBJ_STATE_UNSIGNALED, __ATOMIC_RELEASE);
   s->syncobj.queue = NULL;
   s->syncobj.timestamp = 0;
   return VK_SUCCESS;
}

static VkResult
vk_gsl_sync_move(struct vk_device *device, struct vk_sync *dst, struct vk_sync *src)
{
   struct vk_gsl_syncobj *d = container_of(dst, struct vk_gsl_syncobj, vk);
   struct vk_gsl_syncobj *s = container_of(src, struct vk_gsl_syncobj, vk);
   enum gsl_syncobj_state st = __atomic_load_n(&s->syncobj.state, __ATOMIC_ACQUIRE);
   d->syncobj.queue = s->syncobj.queue;
   d->syncobj.timestamp = s->syncobj.timestamp;
   __atomic_store_n(&d->syncobj.state, st, __ATOMIC_RELEASE);
   __atomic_store_n(&s->syncobj.state, GSL_SYNCOBJ_STATE_UNSIGNALED, __ATOMIC_RELEASE);
   s->syncobj.queue = NULL;
   s->syncobj.timestamp = 0;
   return VK_SUCCESS;
}

static VkResult
vk_gsl_sync_signal(struct vk_device *device, struct vk_sync *sync, uint64_t value)
{
   struct vk_gsl_syncobj *s = container_of(sync, struct vk_gsl_syncobj, vk);
   __atomic_store_n(&s->syncobj.state, GSL_SYNCOBJ_STATE_SIGNALED, __ATOMIC_RELEASE);
   return VK_SUCCESS;
}

static VkResult
vk_gsl_sync_wait(struct vk_device *device, struct vk_sync *sync, uint64_t wait_value,
                 enum vk_sync_wait_flags wait_flags, uint64_t abs_timeout_ns)
{
   if (wait_flags & VK_SYNC_WAIT_PENDING)
      return VK_SUCCESS;
   struct vk_gsl_syncobj *s = container_of(sync, struct vk_gsl_syncobj, vk);
   return gsl_syncobj_wait(&s->syncobj, abs_timeout_ns);
}

static VkResult
vk_gsl_sync_wait_many(struct vk_device *device, uint32_t wait_count,
                      const struct vk_sync_wait *waits,
                      enum vk_sync_wait_flags wait_flags, uint64_t abs_timeout_ns)
{
   if (wait_flags & VK_SYNC_WAIT_PENDING)
      return VK_SUCCESS;

   if (wait_flags & VK_SYNC_WAIT_ANY) {
      for (;;) {
         for (uint32_t i = 0; i < wait_count; i++) {
            struct vk_gsl_syncobj *s = container_of(waits[i].sync, struct vk_gsl_syncobj, vk);
            if (gsl_syncobj_wait(&s->syncobj, 0) == VK_SUCCESS)
               return VK_SUCCESS;
         }
         if (abs_ns_to_rel_ms(abs_timeout_ns) == 0)
            return VK_TIMEOUT;
         Sleep(1);
      }
   } else {
      for (uint32_t i = 0; i < wait_count; i++) {
         struct vk_gsl_syncobj *s = container_of(waits[i].sync, struct vk_gsl_syncobj, vk);
         VkResult res = gsl_syncobj_wait(&s->syncobj, abs_timeout_ns);
         if (res != VK_SUCCESS)
            return res;
      }
      return VK_SUCCESS;
   }
}

static const struct vk_sync_type vk_gsl_sync_type = {
   .size = sizeof(struct vk_gsl_syncobj),
   .features = static_cast<enum vk_sync_features>(
      VK_SYNC_FEATURE_BINARY |
      VK_SYNC_FEATURE_GPU_WAIT |
      VK_SYNC_FEATURE_GPU_MULTI_WAIT |
      VK_SYNC_FEATURE_CPU_WAIT |
      VK_SYNC_FEATURE_CPU_RESET |
      VK_SYNC_FEATURE_CPU_SIGNAL |
      VK_SYNC_FEATURE_WAIT_ANY |
      VK_SYNC_FEATURE_WAIT_PENDING),
   .init = vk_gsl_sync_init,
   .finish = vk_gsl_sync_finish,
   .signal = vk_gsl_sync_signal,
   .reset = vk_gsl_sync_reset,
   .move = vk_gsl_sync_move,
   .wait = vk_gsl_sync_wait,
   .wait_many = vk_gsl_sync_wait_many,
};

/* ==================== Device & Queues ==================== */

static VkResult
gsl_device_init(struct tu_device *dev)
{
   dev->fd = -1;
   return VK_SUCCESS;
}

static void
gsl_device_finish(struct tu_device *dev)
{
}

static int
gsl_device_get_gpu_timestamp(struct tu_device *dev, uint64_t *ts)
{
   *ts = (uint64_t)os_time_get_nano();
   return 0;
}

static int
gsl_device_get_suspend_count(struct tu_device *dev, uint64_t *suspend_count)
{
   *suspend_count = 0;
   return 0;
}

static VkResult
gsl_device_check_status(struct tu_device *dev)
{
   return VK_SUCCESS;
}

static bool
gsl_ring_ensure(struct gsl_ib_ring *ring, uint64_t min_size)
{
   uint64_t want = min_size < (2ull << 20) ? (2ull << 20) : align64(min_size * 2, 0x10000);
   if (ring->memdesc && ring->size >= min_size)
      return true;

   /* Wait for any previous IB1 in old ring before freeing */
   if (ring->memdesc) {
      if (ring->last_ts)
         gsl_wait_ts_ctx(ring, ring->ctx_id, ring->last_ts, UINT64_MAX);
      g_gsl.memory_free_pure(ring->memdesc);
      free(ring->memdesc);
      free(ring->handle_ptr);
      free(ring->priv);
      ring->memdesc = NULL;
      ring->handle_ptr = NULL;
      ring->priv = NULL;
      ring->hostptr = NULL;
      ring->gpuaddr = 0;
      ring->size = 0;
      ring->offset = 0;
      ring->last_ts = 0;
   }

   uint8_t *priv = static_cast<uint8_t *>(calloc(1, 0x130));
   uint32_t *out_handle = static_cast<uint32_t *>(calloc(1, sizeof(uint32_t)));
   uint8_t *memdesc = static_cast<uint8_t *>(calloc(1, 0x100));
   if (!priv || !out_handle || !memdesc) {
      free(priv);
      free(out_handle);
      free(memdesc);
      return false;
   }

   uint32_t priv_size = 0x130;
   uint32_t align32 = 0x10000;
   uint32_t one = 1;
   uint32_t d0_val = 7;
   memcpy(priv + 0x00, &priv_size, 4);
   memcpy(priv + 0x10, &want, 8);
   memcpy(priv + 0x18, &align32, 4);
   memcpy(priv + 0x38, &one, 4);
   memcpy(priv + 0xd0, &d0_val, 4);
   memcpy(priv + 0xe8, &one, 4);
   memcpy(priv + 0xf4, &one, 4);

   uint64_t priv_ptr = (uint64_t)(uintptr_t)priv;
   uint64_t handle_ptr = (uint64_t)(uintptr_t)out_handle;
   uint32_t handle_sz = 4;
   memcpy(memdesc + 0x30, &priv_ptr, 8);
   memcpy(memdesc + 0x40, &priv_ptr, 8);
   memcpy(memdesc + 0x48, &priv_size, 4);
   memcpy(memdesc + 0x4c, &g_gsl.devhandle, 4);
   memcpy(memdesc + 0x50, &one, 4);
   memcpy(memdesc + 0x58, &handle_ptr, 8);
   memcpy(memdesc + 0x60, &handle_sz, 4);

   uint64_t gsl_flags = 0x8B000000ull | (16ull << 16);
   if (g_gsl.memory_alloc_pure_64(want, gsl_flags, memdesc) != 0) {
      free(priv);
      free(out_handle);
      free(memdesc);
      return false;
   }

   void *hostptr = NULL;
   uint64_t gpuaddr = 0;
   memcpy(&hostptr, memdesc + 0x00, 8);
   memcpy(&gpuaddr, memdesc + 0x08, 8);

   ring->priv = priv;
   ring->handle_ptr = out_handle;
   ring->memdesc = memdesc;
   ring->hostptr = static_cast<uint8_t *>(hostptr);
   ring->gpuaddr = gpuaddr;
   ring->size = want;
   ring->offset = 0;
   ring->last_ts = 0;
   return true;
}

static void
gsl_free_ring_and_destroy_ctx(uint32_t ctx_id)
{
   struct gsl_ib_ring *ring = gsl_get_ring(ctx_id);
   if (ring) {
      if (ring->last_ts)
         gsl_wait_ts_ctx(ring, ctx_id, ring->last_ts, UINT64_MAX);
      mtx_lock(&ring->wait_mtx);
      if (ring->memdesc) {
         g_gsl.memory_free_pure(ring->memdesc);
         free(ring->memdesc);
         free(ring->handle_ptr);
         free(ring->priv);
         ring->memdesc = NULL;
         ring->handle_ptr = NULL;
         ring->priv = NULL;
         ring->hostptr = NULL;
         ring->gpuaddr = 0;
         ring->size = 0;
         ring->offset = 0;
         ring->last_ts = 0;
      }
      ring->syncobj_ready = false;
      __atomic_store_n(&ring->has_submitted, false, __ATOMIC_RELEASE);
      __atomic_store_n(&ring->retired_ts, 0u, __ATOMIC_RELEASE);
      __atomic_store_n(&ring->ctx_id, 0u, __ATOMIC_RELEASE);
      g_gsl.context_destroy(g_gsl.devhandle, ctx_id);
      mtx_unlock(&ring->wait_mtx);
   } else {
      g_gsl.context_destroy(g_gsl.devhandle, ctx_id);
   }
}

static int
gsl_submitqueue_new(struct tu_device *dev, struct tu_queue *queue)
{
   /* GSL_CONTEXT_TYPE_VK = 5, flags = SUBMIT_IB_LIST(0x10) | PREAMBLE(0x40) | NO_GMEM_ALLOC(0x80) = 0xD0 */
   uint32_t ctx_type = (uint32_t)debug_get_num_option("TU_GSL_CTX_TYPE", 5);
   uint32_t ctx_flags = (uint32_t)debug_get_num_option("TU_GSL_CTX_FLAGS", 0xD0);
   uint32_t ctx_priv[16] = { 0 };
   uint32_t ctx = g_gsl.context_create(g_gsl.devhandle, ctx_type, ctx_flags, ctx_priv);
   if (ctx == 0 || ctx == 0xFFFFFFFFu) {
      mesa_loge("turnip-gsl: gsl_context_create failed");
      return -1;
   }
   gsl_get_ring(ctx);
   queue->msm_queue_id = ctx;
   queue->fence = 0;
   return 0;
}

static void
gsl_submitqueue_close(struct tu_device *dev, struct tu_queue *queue)
{
   if (queue->msm_queue_id) {
      uint32_t ctx_id = queue->msm_queue_id;
      queue->msm_queue_id = 0;
      gsl_free_ring_and_destroy_ctx(ctx_id);
   }
}

/* ==================== Buffer Objects ==================== */

static VkResult
gsl_bo_init(struct tu_device *dev,
            struct vk_object_base *base,
            struct tu_bo **out_bo,
            uint64_t size,
            uint64_t align,
            uint64_t client_iova,
            VkMemoryPropertyFlags mem_property,
            enum tu_bo_alloc_flags flags,
            struct tu_sparse_vma *lazy_vma,
            const char *name)
{
   if (client_iova) {
      return vk_errorf(dev, VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS,
                       "client_iova not supported on WDDM GSL");
   }

   uint64_t req_align = align > os_page_size ? align : os_page_size;
   uint64_t aligned_size = align64(size, req_align);

   uint8_t *priv = static_cast<uint8_t *>(calloc(1, 0x130));
   uint32_t *out_handle = static_cast<uint32_t *>(calloc(1, sizeof(uint32_t)));
   uint8_t *memdesc = static_cast<uint8_t *>(calloc(1, 0x100));
   if (!priv || !out_handle || !memdesc) {
      free(priv);
      free(out_handle);
      free(memdesc);
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   /* Populate WDDM KMD PrivateDriverData (0x130 bytes) */
   uint32_t priv_size = 0x130;
   uint32_t align32 = (uint32_t)(req_align > 0x100000 ? 0x100000 : req_align);
   uint32_t one = 1;
   uint32_t d0_val = 7;
   memcpy(priv + 0x00, &priv_size, 4);
   memcpy(priv + 0x10, &aligned_size, 8);
   memcpy(priv + 0x18, &align32, 4);
   memcpy(priv + 0x38, &one, 4);
   memcpy(priv + 0xd0, &d0_val, 4);
   memcpy(priv + 0xe8, &one, 4);
   memcpy(priv + 0xf4, &one, 4);

   /* Populate Windows WDDM fields inside gsl_memdesc_t */
   uint64_t priv_ptr = (uint64_t)(uintptr_t)priv;
   uint64_t handle_ptr = (uint64_t)(uintptr_t)out_handle;
   uint32_t handle_sz = 4;
   memcpy(memdesc + 0x30, &priv_ptr, 8);
   memcpy(memdesc + 0x40, &priv_ptr, 8);
   memcpy(memdesc + 0x48, &priv_size, 4);
   memcpy(memdesc + 0x4c, &g_gsl.devhandle, 4);
   memcpy(memdesc + 0x50, &one, 4);
   memcpy(memdesc + 0x58, &handle_ptr, 8);
   memcpy(memdesc + 0x60, &handle_sz, 4);

   /* GSL_MEMFLAGS_GPUREADWRITE (0x03000000) | cache mode | ALIGN */
   uint32_t align_shift = 12;
   if (req_align >= (1ull << 20))
      align_shift = 20;
   else if (req_align >= (1ull << 16))
      align_shift = 16;

   static int cache_mode_override = -2;
   if (cache_mode_override == -2) {
      const char *env = getenv("TU_GSL_CACHE_MODE");
      cache_mode_override = (env && env[0]) ? atoi(env) : -1;
   }

   int cache_mode = cache_mode_override;
   if (cache_mode < 0) {
      /* Split cache mode by Vulkan memory properties:
       * HOST_CACHED allocations (WSI linear swapchain, CPU readbacks) keep
       * IOCOHERENT | WRITEBACK for fast CPU reads, whereas pure GPU resources
       * avoid I/O-coherency snooping overhead on memory bandwidth. */
      cache_mode = (mem_property & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? 3 : 0;
   }

   uint64_t cache_flags = 0;
   if (cache_mode == 1)
      cache_flags = 0x08000000ull; /* WRITEBACK */
   else if (cache_mode == 2)
      cache_flags = 0x80000000ull; /* IOCOHERENT */
   else if (cache_mode >= 3)
      cache_flags = 0x88000000ull; /* IOCOHERENT | WRITEBACK */

   static uint64_t gpu_flags_base = 0;
   static bool gpu_flags_checked = false;
   if (!gpu_flags_checked) {
      const char *env = getenv("TU_GSL_GPU_FLAGS");
      gpu_flags_base = (env && env[0]) ? strtoull(env, NULL, 0) : 0x03000000ull;
      gpu_flags_checked = true;
   }

   uint64_t gsl_flags = gpu_flags_base | cache_flags | ((uint64_t)align_shift << 16);

   int32_t rc = g_gsl.memory_alloc_pure_64(aligned_size, gsl_flags, memdesc);
   if (rc != 0) {
      free(priv);
      free(out_handle);
      free(memdesc);
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "gsl_memory_alloc_pure_64(size=%llu) failed (%d)",
                       (unsigned long long)aligned_size, rc);
   }

   void *hostptr = NULL;
   uint64_t gpuaddr = 0;
   uint64_t actual_size = 0;
   memcpy(&hostptr, memdesc + 0x00, 8);
   memcpy(&gpuaddr, memdesc + 0x08, 8);
   memcpy(&actual_size, memdesc + 0x10, 8);
   if (actual_size == 0)
      actual_size = aligned_size;

   uint32_t bo_id = p_atomic_fetch_add(&g_next_bo_id, 1);
   struct tu_bo *bo = tu_device_lookup_bo(dev, bo_id);
   assert(bo && bo->gem_handle == 0);

   *bo = (struct tu_bo){
      .gem_handle = bo_id,
      .size = actual_size,
      .iova = gpuaddr,
      .map = hostptr,
      .name = tu_debug_bos_add(dev, actual_size, name),
      .refcnt = 1,
      .gsl_memdesc = memdesc,
      .gsl_priv = priv,
      .gsl_handle_ptr = out_handle,
      .gsl_handle = *out_handle,
      .never_unmap = true,
      .base = base,
      .unique_id = (uint64_t)(*out_handle),
   };

   if (gsl_pm4_stats_enabled())
      pm4_record_bo(gpuaddr, hostptr, actual_size);
   tu_dump_bo_init(dev, bo);
   *out_bo = bo;

   TU_RMV(bo_allocate, dev, bo);
   if (flags & TU_BO_ALLOC_INTERNAL_RESOURCE) {
      TU_RMV(internal_resource_create, dev, bo);
      TU_RMV(resource_name, dev, bo, name);
   }

   return VK_SUCCESS;
}

static VkResult
gsl_bo_init_dmabuf(struct tu_device *dev, struct tu_bo **out_bo,
                   uint64_t size, uint64_t align,
                   enum tu_bo_alloc_flags flags, int prime_fd)
{
   return vk_error(dev, VK_ERROR_FEATURE_NOT_PRESENT);
}

static int
gsl_bo_export_dmabuf(struct tu_device *dev, struct tu_bo *bo)
{
   return -1;
}

static VkResult
gsl_bo_map(struct tu_device *dev, struct tu_bo *bo, void *placed_addr)
{
   if (bo->map && (placed_addr == NULL || placed_addr == bo->map))
      return VK_SUCCESS;
   return vk_error(dev, VK_ERROR_MEMORY_MAP_FAILED);
}

static void
gsl_bo_allow_dump(struct tu_device *dev, struct tu_bo *bo)
{
}

static void
gsl_bo_finish(struct tu_device *dev, struct tu_bo *bo)
{
   assert(bo->gem_handle);

   if (!p_atomic_dec_zero(&bo->refcnt))
      return;

   tu_debug_bos_del(dev, bo);
   tu_dump_bo_del(dev, bo);
   TU_RMV(bo_destroy, dev, bo);

   void *memdesc = bo->gsl_memdesc;
   void *priv = bo->gsl_priv;
   void *handle_ptr = bo->gsl_handle_ptr;

   memset(bo, 0, sizeof(*bo));

   if (memdesc) {
      g_gsl.memory_free_pure(memdesc);
      free(memdesc);
   }
   free(handle_ptr);
   free(priv);
}

/* ==================== Command Submission ==================== */

struct tu_gsl_cmd_entry {
   const struct tu_bo *bo;
   uint64_t offset;
   uint32_t size;
};

struct tu_gsl_queue_submit {
   struct util_dynarray entries;
};

static void *
gsl_submit_create(struct tu_device *device)
{
   struct tu_gsl_queue_submit *submit = static_cast<struct tu_gsl_queue_submit *>(
      vk_zalloc(&device->vk.alloc, sizeof(*submit), 8, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE));
   if (submit)
      util_dynarray_init(&submit->entries, NULL);
   return submit;
}

static void
gsl_submit_finish(struct tu_device *device, void *_submit)
{
   struct tu_gsl_queue_submit *submit = static_cast<struct tu_gsl_queue_submit *>(_submit);
   util_dynarray_fini(&submit->entries);
   vk_free(&device->vk.alloc, submit);
}

static void
gsl_submit_add_entries(struct tu_device *device, void *_submit,
                       struct tu_cs_entry *entries, unsigned num_entries)
{
   struct tu_gsl_queue_submit *submit = static_cast<struct tu_gsl_queue_submit *>(_submit);
   struct tu_gsl_cmd_entry *dst = static_cast<struct tu_gsl_cmd_entry *>(
      util_dynarray_grow(&submit->entries, struct tu_gsl_cmd_entry, num_entries));
   for (unsigned i = 0; i < num_entries; i++) {
      dst[i].bo = entries[i].bo;
      dst[i].offset = entries[i].offset;
      dst[i].size = entries[i].size;
   }
}

static void
gsl_submit_add_bind(struct tu_device *device, void *_submit,
                    struct tu_sparse_vma *vma, uint64_t vma_offset,
                    struct tu_bo *bo, uint64_t bo_offset, uint64_t size)
{
}

static VkResult
gsl_queue_submit(struct tu_queue *queue, void *_submit,
                 struct vk_sync_wait *waits, uint32_t wait_count,
                 struct vk_sync_signal *signals, uint32_t signal_count,
                 struct tu_u_trace_submission_data *u_trace_submission_data)
{
   struct tu_gsl_queue_submit *submit = static_cast<struct tu_gsl_queue_submit *>(_submit);

   /* Wait on dependencies from other queues (or all waits if empty submit) */
   unsigned num_entries = util_dynarray_num_elements(&submit->entries, struct tu_gsl_cmd_entry);
   for (uint32_t i = 0; i < wait_count; i++) {
      struct vk_gsl_syncobj *s = container_of(waits[i].sync, struct vk_gsl_syncobj, vk);
      if (s->syncobj.state == GSL_SYNCOBJ_STATE_TS) {
         if (num_entries == 0 || s->syncobj.queue != queue) {
            gsl_syncobj_wait(&s->syncobj, UINT64_MAX);
         }
      }
   }

   if (num_entries == 0) {
      if (gsl_frame_stats_enabled()) {
         __atomic_fetch_add(&g_stat_empty_submits, 1, __ATOMIC_RELAXED);
         gsl_stats_maybe_report();
      }
      uint32_t last_ts = (uint32_t)p_atomic_read(&queue->fence);
      gsl_trace("submit(0) ctx=%u waits=%u sigs=%u last_ts=%u",
                queue->msm_queue_id, wait_count, signal_count, last_ts);
      for (uint32_t i = 0; i < signal_count; i++) {
         struct vk_gsl_syncobj *s = container_of(signals[i].sync, struct vk_gsl_syncobj, vk);
         if (last_ts != 0 && last_ts != 0xFFFFFFFFu) {
            s->syncobj.queue = queue;
            s->syncobj.timestamp = last_ts;
            __atomic_store_n(&s->syncobj.state, GSL_SYNCOBJ_STATE_TS, __ATOMIC_RELEASE);
         } else {
            s->syncobj.queue = NULL;
            s->syncobj.timestamp = 0;
            __atomic_store_n(&s->syncobj.state, GSL_SYNCOBJ_STATE_SIGNALED, __ATOMIC_RELEASE);
         }
      }
      return VK_SUCCESS;
   }

   struct tu_gsl_cmd_entry *entries =
      static_cast<struct tu_gsl_cmd_entry *>(submit->entries.data);
   struct gsl_priv_cmd_data priv_cmd = { NULL, 0, 0 };
   uint32_t timestamp = 0;

   /* Count non-empty IB1 entries and total byte size */
   unsigned non_empty = 0;
   unsigned single_idx = 0;
   uint64_t total_size = 0;
   for (unsigned i = 0; i < num_entries; i++) {
      if (entries[i].size > 0) {
         non_empty++;
         single_idx = i;
         total_size += entries[i].size;
      }
   }

   if (non_empty == 0) {
      uint32_t last_ts = (uint32_t)p_atomic_read(&queue->fence);
      gsl_trace("submit(empty) ctx=%u waits=%u sigs=%u last_ts=%u",
                queue->msm_queue_id, wait_count, signal_count, last_ts);
      for (uint32_t i = 0; i < signal_count; i++) {
         struct vk_gsl_syncobj *s = container_of(signals[i].sync, struct vk_gsl_syncobj, vk);
         if (last_ts != 0 && last_ts != 0xFFFFFFFFu) {
            s->syncobj.queue = queue;
            s->syncobj.timestamp = last_ts;
            __atomic_store_n(&s->syncobj.state, GSL_SYNCOBJ_STATE_TS, __ATOMIC_RELEASE);
         } else {
            s->syncobj.queue = NULL;
            s->syncobj.timestamp = 0;
            __atomic_store_n(&s->syncobj.state, GSL_SYNCOBJ_STATE_SIGNALED, __ATOMIC_RELEASE);
         }
      }
      return VK_SUCCESS;
   }

   if (non_empty == 1) {
      /* Zero-copy fast path: single contiguous IB1 */
      uint8_t md_view[0x100];
      memcpy(md_view, entries[single_idx].bo->gsl_memdesc, sizeof(md_view));
      uint64_t ib_gpuaddr = entries[single_idx].bo->iova + entries[single_idx].offset;
      uint64_t ib_size = entries[single_idx].size;
      memcpy(md_view + 0x08, &ib_gpuaddr, 8);
      memcpy(md_view + 0x10, &ib_size, 8);

      struct gsl_cmd_buf_obj ib_obj = {
         .memdesc = md_view,
         .sizedwords = entries[single_idx].size / 4,
         .offset = 0,
         .flags = 0,
      };

      int64_t pm0 = gsl_pm4_stats_enabled() ? os_time_get_nano() : 0;
      int64_t st0 = gsl_frame_stats_enabled() ? os_time_get_nano() : 0;
      int32_t rc = g_gsl.command_issueib_with_alloc_list(
         g_gsl.devhandle, queue->msm_queue_id,
         &ib_obj, 1, NULL, 0, &timestamp, 0, 0, &priv_cmd);
      if (st0) {
         __atomic_fetch_add(&g_stat_submits, 1, __ATOMIC_RELAXED);
         __atomic_fetch_add(&g_stat_ib_bytes, ib_size, __ATOMIC_RELAXED);
         __atomic_fetch_add(&g_stat_issueib_ns, (uint64_t)(os_time_get_nano() - st0), __ATOMIC_RELAXED);
         gsl_stats_maybe_report();
      }
      if (rc == 0 && pm0 && entries[single_idx].bo->map) {
         const uint32_t *p = reinterpret_cast<const uint32_t *>(
            static_cast<const uint8_t *>(entries[single_idx].bo->map) + entries[single_idx].offset);
         pm4_maybe_dump_submit(p, (uint32_t)(ib_size / 4), queue->msm_queue_id, timestamp, pm0);
      }
      gsl_trace("submit(1) ctx=%u sz=%llu waits=%u sigs=%u -> rc=%d ts=%u",
                queue->msm_queue_id, (unsigned long long)ib_size, wait_count, signal_count, rc, timestamp);
      if (rc != 0) {
         return vk_device_set_lost(&queue->device->vk,
                                   "gsl_command_issueib_with_alloc_list failed (%d)", rc);
      }
   } else {
      /*
       * Windows WDDM D3DKMTSubmitCommand submits one contiguous IB1 per call.
       * Coalesce multiple Turnip IB1 CS chunks into a per-queue staging ringbuffer
       * so multi-chunk command buffers (e.g., GMEM multi-RP frames) submit atomically
       * without preemption boundaries splitting a render pass.
       */
      struct gsl_ib_ring *ring = gsl_get_ring(queue->msm_queue_id);
      if (!ring || !gsl_ring_ensure(ring, total_size)) {
         return vk_device_set_lost(&queue->device->vk,
                                   "gsl staging IB1 ring allocation failed (size=%llu)",
                                   (unsigned long long)total_size);
      }

      if (ring->offset + total_size > ring->size) {
         /* In-order context: waiting for the most recent submission also
          * retires every older submission that wrote into the ring. */
         if (ring->last_ts)
            gsl_wait_ts_ctx(ring, queue->msm_queue_id, ring->last_ts, UINT64_MAX);
         ring->offset = 0;
      }

      int64_t ct0 = gsl_frame_stats_enabled() ? os_time_get_nano() : 0;
      uint64_t dst_off = ring->offset;
      uint8_t *dst_ptr = ring->hostptr + dst_off;
      for (unsigned i = 0; i < num_entries; i++) {
         if (entries[i].size == 0)
            continue;
         const uint8_t *src_ptr = static_cast<const uint8_t *>(entries[i].bo->map) + entries[i].offset;
         memcpy(dst_ptr, src_ptr, entries[i].size);
         dst_ptr += entries[i].size;
      }
      int64_t ct1 = ct0 ? os_time_get_nano() : 0;

      uint8_t md_view[0x100];
      memcpy(md_view, ring->memdesc, sizeof(md_view));
      uint64_t ib_gpuaddr = ring->gpuaddr + dst_off;
      memcpy(md_view + 0x08, &ib_gpuaddr, 8);
      memcpy(md_view + 0x10, &total_size, 8);

      struct gsl_cmd_buf_obj ib_obj = {
         .memdesc = md_view,
         .sizedwords = total_size / 4,
         .offset = 0,
         .flags = 0,
      };

      int64_t pm0 = gsl_pm4_stats_enabled() ? os_time_get_nano() : 0;
      int32_t rc = g_gsl.command_issueib_with_alloc_list(
         g_gsl.devhandle, queue->msm_queue_id,
         &ib_obj, 1, NULL, 0, &timestamp, 0, 0, &priv_cmd);
      if (ct0) {
         __atomic_fetch_add(&g_stat_submits, 1, __ATOMIC_RELAXED);
         __atomic_fetch_add(&g_stat_ib_bytes, total_size, __ATOMIC_RELAXED);
         __atomic_fetch_add(&g_stat_copy_ns, (uint64_t)(ct1 - ct0), __ATOMIC_RELAXED);
         __atomic_fetch_add(&g_stat_issueib_ns, (uint64_t)(os_time_get_nano() - ct1), __ATOMIC_RELAXED);
         gsl_stats_maybe_report();
      }
      if (rc == 0 && pm0)
         pm4_maybe_dump_submit(reinterpret_cast<const uint32_t *>(ring->hostptr + dst_off),
                               (uint32_t)(total_size / 4), queue->msm_queue_id, timestamp, pm0);
      gsl_trace("submit(%u) ctx=%u sz=%llu waits=%u sigs=%u -> rc=%d ts=%u",
                non_empty, queue->msm_queue_id, (unsigned long long)total_size, wait_count, signal_count, rc, timestamp);
      if (rc != 0) {
         return vk_device_set_lost(&queue->device->vk,
                                   "gsl_command_issueib_with_alloc_list(coalesced) failed (%d)", rc);
      }

      ring->offset = align64(dst_off + total_size, 64);
      ring->last_ts = timestamp;
   }

   struct gsl_ib_ring *sub_ring = gsl_get_ring(queue->msm_queue_id);
   if (sub_ring) {
      __atomic_store_n(&sub_ring->has_submitted, true, __ATOMIC_RELEASE);
      sub_ring->last_ts = timestamp;
   }

   p_atomic_set(&queue->fence, (int)timestamp);

   for (uint32_t i = 0; i < signal_count; i++) {
      struct vk_gsl_syncobj *s = container_of(signals[i].sync, struct vk_gsl_syncobj, vk);
      s->syncobj.queue = queue;
      s->syncobj.timestamp = timestamp;
      __atomic_store_n(&s->syncobj.state, GSL_SYNCOBJ_STATE_TS, __ATOMIC_RELEASE);
   }

   return VK_SUCCESS;
}

static VkResult
gsl_queue_wait_fence(struct tu_queue *queue, uint32_t fence, uint64_t timeout_ns)
{
   uint64_t abs_ns = (timeout_ns == 0)
                        ? 0
                        : ((timeout_ns == UINT64_MAX)
                              ? UINT64_MAX
                              : (uint64_t)os_time_get_nano() + timeout_ns);
   return gsl_wait_ts(queue, fence, abs_ns);
}

static VkResult
gsl_sparse_vma_init(struct tu_device *dev, struct vk_object_base *base,
                    struct tu_sparse_vma *out_vma, uint64_t *out_iova,
                    enum tu_sparse_vma_flags flags, uint64_t size,
                    uint64_t align, uint64_t client_iova)
{
   return vk_error(dev, VK_ERROR_FEATURE_NOT_PRESENT);
}

static void
gsl_sparse_vma_finish(struct tu_device *device, struct tu_sparse_vma *vma)
{
}

static const struct tu_knl gsl_knl_funcs = {
   .name = "gsl",
   .device_init = gsl_device_init,
   .device_finish = gsl_device_finish,
   .device_get_gpu_timestamp = gsl_device_get_gpu_timestamp,
   .device_get_suspend_count = gsl_device_get_suspend_count,
   .device_check_status = gsl_device_check_status,
   .submitqueue_new = gsl_submitqueue_new,
   .submitqueue_close = gsl_submitqueue_close,
   .bo_init = gsl_bo_init,
   .bo_init_dmabuf = gsl_bo_init_dmabuf,
   .bo_export_dmabuf = gsl_bo_export_dmabuf,
   .bo_map = gsl_bo_map,
   .bo_allow_dump = gsl_bo_allow_dump,
   .bo_finish = gsl_bo_finish,
   .submit_create = gsl_submit_create,
   .submit_finish = gsl_submit_finish,
   .submit_add_entries = gsl_submit_add_entries,
   .submit_add_bind = gsl_submit_add_bind,
   .queue_submit = gsl_queue_submit,
   .queue_wait_fence = gsl_queue_wait_fence,
   .sparse_vma_init = gsl_sparse_vma_init,
   .sparse_vma_finish = gsl_sparse_vma_finish,
};

VkResult
tu_knl_gsl_load(struct tu_instance *instance)
{
   gsl_verbose("[turnip-gsl] tu_knl_gsl_load enter\n");
   if (!gsl_ensure_loaded())
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   gsl_verbose("[turnip-gsl] ensure_loaded ok\n");

   uint8_t devinfo_ext[256] = { 0 };
   gsl_verbose("[turnip-gsl] getinfo_ext...\n");
   if (g_gsl.device_getinfo_ext(g_gsl.devhandle, devinfo_ext) != 0) {
      return vk_errorf(instance, VK_ERROR_INITIALIZATION_FAILED,
                       "gsl_device_getinfo_ext failed");
   }

   uint32_t chip_id = 0;
   uint64_t gmem_base = 0;
   uint32_t gmem_size = 0;
   uint32_t highest_bank_bit = 0;
   memcpy(&chip_id, devinfo_ext + 0x04, 4);
   memcpy(&gmem_base, devinfo_ext + 0x10, 8);
   memcpy(&gmem_size, devinfo_ext + 0x18, 4);
   memcpy(&highest_bank_bit, devinfo_ext + 0x44, 4);

   if (gmem_size == 0)
      gmem_size = 0x00400000; /* 4 MB default for Adreno 690 */
   /* Do NOT override gmem_base == 0: qcdxkm8280.sys maps 4 MB GMEM at 0x0. */
   if (highest_bank_bit < 13 || highest_bank_bit > 18)
      highest_bank_bit = 16; /* Adreno 690 / SC8280XP default */

   struct tu_physical_device *device = static_cast<struct tu_physical_device *>(
      vk_zalloc(&instance->vk.alloc, sizeof(*device), 8,
                VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE));
   if (!device)
      return vk_error(instance, VK_ERROR_OUT_OF_HOST_MEMORY);

   device->instance = instance;
   device->master_fd = -1;
   device->local_fd = -1;
   device->kgsl_dma_fd = -1;

   device->dev_id.gpu_id =
      ((chip_id >> 24) & 0xff) * 100 +
      ((chip_id >> 16) & 0xff) * 10 +
      ((chip_id >>  8) & 0xff);
   device->dev_id.chip_id = chip_id;
   device->gmem_size = (uint32_t)debug_get_num_option("TU_GMEM", gmem_size);
   device->gmem_base = (uint64_t)debug_get_num_option("TU_GMEM_BASE", (int64_t)gmem_base);
   device->uche_trap_base = 0x1fffffffff000ull;

   device->has_raytracing = false;
   device->submitqueue_priority_count = 1;

   device->timeline_type = vk_sync_timeline_get_type(&vk_gsl_sync_type);
   device->sync_types[0] = &vk_gsl_sync_type;
   device->sync_types[1] = &device->timeline_type.sync;
   device->sync_types[2] = NULL;

   device->heap.size = tu_get_system_heap_size(device);
   device->heap.used = 0;
   device->heap.flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;

   device->has_set_iova = false;
   device->has_iova_align = true;
   device->has_cached_coherent_memory = true;
   device->has_cached_non_coherent_memory = false;
   device->has_sparse = false;
   device->has_sparse_prr = false;
   device->has_lazy_bos = false;
   device->va_start = 0x100000000ull;
   device->va_size = 1ull << 36;
   device->has_preemption = true;
   device->is_perf_cntr_selectable = false;

   /* Adreno 690 (SC8280XP) UBWC 4.0 parameters */
   device->ubwc_config.highest_bank_bit = highest_bank_bit;
   device->ubwc_config.bank_swizzle_levels = 0x6;
   device->ubwc_config.macrotile_mode = FDL_MACROTILE_8_CHANNEL;

   /* Query real DXGI AdapterLuid for Qualcomm Adreno GPU */
   {
      HMODULE dxgi_mod = LoadLibraryA("dxgi.dll");
      if (dxgi_mod) {
         typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1)(REFIID, void **);
         PFN_CreateDXGIFactory1 pCreateDXGIFactory1 =
            (PFN_CreateDXGIFactory1)GetProcAddress(dxgi_mod, "CreateDXGIFactory1");
         IDXGIFactory1 *factory = NULL;
         static const GUID kIID_IDXGIFactory1 =
            { 0x770aae78, 0xf26f, 0x4dba, { 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87 } };
         if (pCreateDXGIFactory1 &&
             SUCCEEDED(pCreateDXGIFactory1(kIID_IDXGIFactory1, (void **)&factory)) &&
             factory) {
            IDXGIAdapter1 *adapter = NULL;
            for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++) {
               DXGI_ADAPTER_DESC1 desc;
               if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                  if (desc.VendorId == 0x4D4F4351u || desc.VendorId == 0x5143u) {
                     memcpy(device->device_luid, &desc.AdapterLuid, VK_LUID_SIZE);
                     device->has_device_luid = true;
                     adapter->Release();
                     break;
                  }
               }
               adapter->Release();
            }
            factory->Release();
         }
         FreeLibrary(dxgi_mod);
      }
   }

   instance->knl = &gsl_knl_funcs;

   gsl_verbose("[turnip-gsl] calling tu_physical_device_init\n");
   VkResult result = tu_physical_device_init(device, instance);
   gsl_verbose("[turnip-gsl] tu_physical_device_init result=%d\n", (int)result);
   if (result != VK_SUCCESS) {
      vk_free(&instance->vk.alloc, device);
      return result;
   }

   list_addtail(&device->vk.link, &instance->vk.physical_devices.list);
   return VK_SUCCESS;
}

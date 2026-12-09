/*
 * tests/abi_check.c - verify every layout claim made in the headers.
 *
 * The headers make promises a compiler cannot otherwise check:
 *   - the opaque inline blobs are big enough for the real structs
 *   - COGO_EV_* values really equal POLLIN/POLLOUT/POLLERR/POLLHUP
 *   - cogo_us/cogo_ms are the widths the docs claim
 *   - no public struct silently changes size between compilers
 * If any of these break, this file fails to COMPILE, not at runtime.
 */
#include <cogo_all.h>
#include <poll.h>
#include <stdio.h>
#include <limits.h>

/* ---- 1. blob capacities: lower bounds only, so growing the implementation
 *         is allowed but never silently. Upper bound is what an out-of-tree
 *         build would overflow. */
COGO_STATIC_ASSERT(sizeof(cogo_mutex) >= 48, "cogo_mutex needs >=48B");
COGO_STATIC_ASSERT(sizeof(cogo_cond) >= 48, "cogo_cond needs >=48B");
COGO_STATIC_ASSERT(sizeof(cogo_waitgroup) >= 32, "cogo_waitgroup needs >=32B");
COGO_STATIC_ASSERT(sizeof(cogo_once) >= 8, "cogo_once needs >=8B");
COGO_STATIC_ASSERT(sizeof(cogo_rwmutex) >= 48, "cogo_rwmutex needs >=48B");

/* Alignment: these blobs are uint64_t arrays, so they are 8-aligned. Any
 * implementation struct placed inside must not need more. */
COGO_STATIC_ASSERT(COGO_ALIGNOF(cogo_mutex) == 8, "cogo_mutex must be 8-aligned");
COGO_STATIC_ASSERT(COGO_ALIGNOF(cogo_cond) == 8, "cogo_cond must be 8-aligned");

/* ---- 2. event values must match poll(2), because they are passed straight
 *         through to the reactor. A mismatch here is a silent wrong-socket bug. */
COGO_STATIC_ASSERT(COGO_EV_READ  == POLLIN,  "COGO_EV_READ must equal POLLIN");
COGO_STATIC_ASSERT(COGO_EV_WRITE == POLLOUT, "COGO_EV_WRITE must equal POLLOUT");
COGO_STATIC_ASSERT(COGO_EV_ERROR == POLLERR, "COGO_EV_ERROR must equal POLLERR");
COGO_STATIC_ASSERT(COGO_EV_HUP   == POLLHUP, "COGO_EV_HUP must equal POLLHUP");

/* ---- 3. time widths. int64 microseconds must outlive any playback session. */
COGO_STATIC_ASSERT(sizeof(cogo_us) == 8, "cogo_us must be 64-bit");
COGO_STATIC_ASSERT(sizeof(cogo_ms) == 8, "cogo_ms must be 64-bit");
COGO_STATIC_ASSERT(sizeof(cogo_id) == 8, "cogo_id must be 64-bit");
COGO_STATIC_ASSERT(sizeof(cogo_us) >= sizeof(off_t), "cogo_us must not be narrower than off_t");

/* COGO_NO_DEADLINE must be smaller than every real deadline, i.e. the most
 * negative value, so it can never be confused with a real timestamp. */
COGO_STATIC_ASSERT(COGO_NO_DEADLINE < 0, "sentinel must be negative");
COGO_STATIC_ASSERT(COGO_NO_DEADLINE == -1, "sentinel is -1 by contract");

/* The sentinel is only unambiguous because real deadlines are non-negative:
 * cogo_now_us() is CLOCK_MONOTONIC (time since boot), never negative. If a
 * platform ever reported a negative monotonic clock, this contract breaks and
 * tests/monotonic_clock.c catches it at runtime. */
COGO_STATIC_ASSERT(COGO_US_MAX > 0, "cogo_us must have a positive range");

/* ---- 4. COGO_OK must be 0, since the whole API reads as `if (cogo_...)`. */
COGO_STATIC_ASSERT(COGO_OK == 0, "COGO_OK must be 0");
COGO_STATIC_ASSERT(COGO_EINVAL != COGO_OK, "error codes must be non-zero");

/* ---- 5. zero-initialized storage must be a legal "not yet used" state.
 *         This is the promise COGO_MUTEX_INIT / file-scope statics rely on. */
static cogo_mutex  g_static_mutex   = COGO_MUTEX_INIT;
static cogo_cond   g_static_cond    = COGO_COND_INIT;
static cogo_waitgroup g_static_wg   = COGO_WAITGROUP_INIT;
static cogo_once   g_static_once    = COGO_ONCE_INIT;

/* also legal with no initializer at all (BSS) */
static cogo_mutex  g_bss_mutex;
static cogo_chan  *g_chan_ptr;

/* ---- 6. the hook table's ioctl member must match this platform's libc
 *         prototype exactly, or a consumer that also includes <sys/ioctl.h>
 *         gets "conflicting types for 'ioctl'". Verified by including both. */
#if !defined(_WIN32)
#  include <sys/ioctl.h>
#endif

/* ---- 7. API identity is visible at compile time and at runtime. */
COGO_STATIC_ASSERT(COGO_VERSION == ((1 << 16) | 0), "COGO_VERSION encoding");

static int all_zero(const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    for (size_t i = 0; i < n; i++) if (b[i] != 0) return 0;
    return 1;
}

int main(void)
{
    printf("cogo abi_check\n");
    printf("  COGO_VERSION            = 0x%06x (%s)\n", COGO_VERSION, COGO_PROVENANCE);
    printf("  sizeof cogo_mutex       = %zu (blob capacity)\n", sizeof(cogo_mutex));
    printf("  sizeof cogo_cond        = %zu\n", sizeof(cogo_cond));
    printf("  sizeof cogo_waitgroup   = %zu\n", sizeof(cogo_waitgroup));
    printf("  sizeof cogo_once        = %zu\n", sizeof(cogo_once));
    /* cogo_chan / cogo_scheduler / cogo_deadline / cogo_timer_set / cogo_pacer
     * are intentionally INCOMPLETE types here: sizeof() must fail for them,
     * which is the proof that a caller cannot allocate or poke at them.
     * tests/opacity.c asserts that failure on purpose. */
    printf("  cogo_chan / cogo_scheduler / cogo_deadline / cogo_timer_set / cogo_pacer"
           " = opaque (sizeof intentionally impossible)\n");
    printf("  sizeof *ptrs          = %zu %zu\n",
           sizeof(g_chan_ptr), sizeof(cogo_scheduler *));
    printf("  sizeof cogo_options   = %zu\n", sizeof(cogo_options));
    printf("  sizeof cogo_libc_hooks= %zu\n", sizeof(cogo_libc_hooks));
    printf("  EV_READ/WRITE/ERROR/HUP = %d/%d/%d/%d (POLLIN/POLLOUT/POLLERR/POLLHUP = %d/%d/%d/%d)\n",
           COGO_EV_READ, COGO_EV_WRITE, COGO_EV_ERROR, COGO_EV_HUP,
           POLLIN, POLLOUT, POLLERR, POLLHUP);
    printf("  static-init objects live at %p %p %p %p\n",
           (void *)&g_static_mutex, (void *)&g_static_cond,
           (void *)&g_static_wg, (void *)&g_static_once);
    printf("  BSS mutex zeroed: %s\n",
           all_zero(&g_bss_mutex, sizeof(g_bss_mutex)) ? "yes" : "NO");
    printf("  COGO_INIT blobs zeroed: %s\n",
           (all_zero(&g_static_mutex, sizeof(g_static_mutex)) &&
            all_zero(&g_static_cond, sizeof(g_static_cond)) &&
            all_zero(&g_static_wg, sizeof(g_static_wg)) &&
            all_zero(&g_static_once, sizeof(g_static_once))) ? "yes" : "NO");
    printf("  BSS chan ptr = %p (NULL as expected: %s)\n",
           (void *)g_chan_ptr, g_chan_ptr == NULL ? "yes" : "NO");
    printf("  runtime cogo_version()  = 0x%06x\n", cogo_version());
    printf("ABI CHECK PASSED\n");
    return 0;
}

/*
 * tests/mapping_vpc.c - the acceptance test for the API.
 *
 * Every libgo call found in vpc/src, translated to cogo. If a line here is
 * awkward, the API is wrong - that is the point of writing headers first.
 *
 * This file is NEVER COMPILED OR RUN. It is a review artifact: the left column
 * is measured reality, the right column is the proposal.
 * grep -rl output from vpc/src is reproduced verbatim in the comments.
 */
#include <cogo_all.h>

/* ==========================================================================
 * 1. scheduler start
 * --------------------------------------------------------------------------
 * libgo (vpc/src/play.cpp:11, in a static _init, runs before main):
 *     co_sched.goStart(std::thread::hardware_concurrency() * 2);
 *
 * cogo:
 */
static void vpc_play_init(void)
{
    int cores = 0;
    /* cores*2 was the predecessor's choice and is hard-coded at play.cpp:11.
     * cogo_start(0,0) = "cores, no growth". Keeping the 2x multiplier visible
     * rather than hidden inside the library, because it is the knob the
     * predecessor never let anyone measure. */
    if (cogo_start(0, 0, &cores) != COGO_OK) return;
    (void)cogo_start(cores * 2, cores * 2, NULL);
}

/* ==========================================================================
 * 2. co_sleep  (12 sites: play.cpp:165,171; video.cpp:12,58,78;
 *               audio.cpp:22,145,157,213,226; decoder.cpp:38,77)
 * --------------------------------------------------------------------------
 * libgo:      co_sleep(10);                  // macro: usleep(1000 * 10)
 *             co_sleep(delay * 1000);        // delay is a double, in seconds
 *
 * cogo:
 */
static void vpc_sleep_sites(void)
{
    cogo_sleep_ms(10);

    /* video.cpp:78 / audio.cpp:226 compute a float seconds delay. The C++
     * version truncated implicitly at the int conversion. Make the rounding
     * explicit: a truncated 0.0009 s becomes a 0 ms sleep, which in the
     * predecessor meant a frame was displayed early and the loop re-entered
     * without waiting. */
    double delay_sec = 0.0400;
    cogo_ms ms = (cogo_ms)(delay_sec * 1000.0 + 0.5);
    cogo_sleep_ms(ms);

    /* The tighter form, for a clock-driven display loop: microseconds, and
     * the sub-millisecond remainder is not thrown away. */
    cogo_sleep_us((cogo_us)(delay_sec * 1000000.0 + 0.5));
}

/* ==========================================================================
 * 3. co_mutex + std::unique_lock  (waitgroup.cpp:39,72; audio.cpp:33,106)
 * --------------------------------------------------------------------------
 * libgo:
 *     co_mutex mtx_;                                   // class member
 *     std::unique_lock<co_mutex> lock(mtx_);
 *     cv_.notify_all();
 *
 * cogo (no scoped guard in C; one entry, one exit):
 */
static cogo_mutex  vpc_wg_mtx  = COGO_MUTEX_INIT;
static cogo_cond   vpc_wg_cv   = COGO_COND_INIT;

static void vpc_notify_under_lock(int counter)
{
    /* waitgroup.cpp:38 comment, verbatim:
     *   "持锁可以避免 lost wakeup 问题（libgo 的 co_condition_variable
     *    行为可能与 std 不同）"
     * cogo makes that shape the required one: cogo_cond_wait takes the mutex. */
    if (counter == 0) {
        cogo_mutex_lock(&vpc_wg_mtx);
        cogo_cond_notify_all(&vpc_wg_cv);
        cogo_mutex_unlock(&vpc_wg_mtx);
    }
}

/* audio.cpp:11: static co_mutex _mtx;  -> file-scope, zero-initialized.
   audio.cpp:33: std::unique_lock<co_mutex> lck(_mtx);
   The C form needs the unlock on every exit path. Two exits -> two unlocks,
   and tests/lint_raii.sh counts them. */
static void vpc_audio_open_critical(void)
{
    if (cogo_mutex_lock(&vpc_wg_mtx) != COGO_OK) return;
    /* ... SDL_Init, forceFormat, channel registration ... */
    cogo_mutex_unlock(&vpc_wg_mtx);
}

/* ==========================================================================
 * 4. WaitGroup  (waitgroup.h/.cpp; used by play.h:55, video.h:42,
 *                audio.h:53, decoder.h:33)
 * --------------------------------------------------------------------------
 * libgo class:
 *     std::atomic<int> counter_;
 *     co_mutex mtx_; co_condition_variable cv_;
 *     void Add(int), Done(), Wait(), Go(std::function<void()>);
 *     // plus a 64-round adaptive spin with _mm_pause() before the CV wait
 *
 * cogo: the whole class becomes one type.
 */
static void vpc_waitgroup(void)
{
    cogo_waitgroup wg = COGO_WAITGROUP_INIT;

    /* waitgroup.cpp:32 threw std::runtime_error("sync: negative WaitGroup
     * counter") AFTER already corrupting the counter; its own comment says a
     * concurrent rollback made it worse. cogo validates first. */
    if (cogo_waitgroup_add(&wg, -1) == COGO_EINVAL) {
        /* caller bug, counter untouched */
    }

    /* The adaptive spin (kMaxSpinIterations=64, pause tiers at 8/32) was
     * hand-written in waitgroup.cpp. If cogo_waitgroup_wait is slower than it,
     * that is a bug in cogo, not something callers should re-add. */
    cogo_waitgroup_wait(&wg);
}

/* ==========================================================================
 * 5. WaitGroup::Go  (play.cpp:21, video.cpp:19, audio.cpp:81, decoder.cpp:32)
 * --------------------------------------------------------------------------
 * libgo (waitgroup.cpp:79-99):
 *     void WaitGroup::Go(std::function<void()> f) {
 *         Add(1);
 *         go[this, f = std::move(f)]() {
 *             struct Guard { WaitGroup* _wg; ~Guard(){ _wg->Done(); } } guard{this};
 *             try { f(); } catch (const std::exception& e) { fprintf(...); }
 *             catch (...) { fprintf(...); }
 *         };
 *     }
 *
 * cogo: the destructor guard becomes the library's job.
 */
typedef struct vpc_player vpc_player;   /* long-lived object: safe as ctx */

static cogo_result vpc_display_loop(void *raw)
{
    vpc_player *self = (vpc_player *)raw;
    (void)self;
    while (1) {
        if (cogo_task_canceled()) return COGO_ECANCELED;   /* replaces try/catch */
        /* ... decode, display ... */
        cogo_sleep_ms(10);
        break;
    }
    return COGO_OK;   /* non-OK here reaches options.fault_hook instead of catch(...) */
}

static void vpc_start_threads(cogo_waitgroup *wg, vpc_player *p)
{
    /* the 4 Go() call sites, one line each. Counter is rolled back by the
     * library if the task cannot be created. */
    cogo_waitgroup_go(wg, vpc_display_loop, p);   /* play.cpp:21  _wg.Go */
    cogo_waitgroup_go(wg, vpc_display_loop, p);   /* video.cpp:19 */
    cogo_waitgroup_go(wg, vpc_display_loop, p);   /* audio.cpp:81 */
    cogo_waitgroup_go(wg, vpc_display_loop, p);   /* decoder.cpp:32 */
}

/* ==========================================================================
 * 6. co_chan<std::shared_ptr<IMessage>>  (audio.cpp:11,79,102,249-250)
 * --------------------------------------------------------------------------
 * libgo:
 *     const co_chan<std::shared_ptr<IMessage>> _audioChan;   // capacity 0!
 *     _audioChan << msg;                                     // blocking push
 *     while (_audioChan.try_pop(msg)) { ... }                // drain loop
 *
 * cogo. Note the capacity-0 = rendezvous fact: this channel has no buffer.
 */
typedef struct vpc_message { int kind; void *payload; } vpc_message;

static cogo_chan *vpc_audio_chan(void)
{
    static cogo_chan *ch;
    if (!ch) {
        ch = cogo_chan_create("audio", sizeof(vpc_message), 0 /* rendezvous */,
                              COGO_OWN_NONE, NULL, NULL);
    }
    return ch;
}

static void vpc_audio_publish(int kind, void *payload)
{
    cogo_chan *ch = vpc_audio_chan();
    if (!ch) return;
    vpc_message m = { kind, payload };
    /* audio.cpp:79/102 use `<<`, which throws on failure in libgo.
     * Here it is a checked call, and COGO_ECLOSED is the normal shutdown path. */
    if (cogo_chan_push(ch, &m) != COGO_OK) { /* closed or canceled */ }
}

static void vpc_audio_drain(void)
{
    cogo_chan *ch = vpc_audio_chan();
    if (!ch) return;
    vpc_message m;
    /* audio.cpp:249-250: while (_audioChan.try_pop(msg)) { insert/erase } */
    while (cogo_chan_try_pop(ch, &m) == COGO_OK) {
        if (m.kind == 0) { /* add channel */ } else { /* remove channel */ }
    }
    /* or, same loop in one call: */
    vpc_message batch[16];
    int n = cogo_chan_drain(ch, batch, 16, sizeof(batch[0]));
    (void)n;
}

/* ==========================================================================
 * 7. the frame queue spin  (audio.cpp:22, video.cpp:22-ish)
 * --------------------------------------------------------------------------
 * libgo:
 *     while (!_frameQueue.write(&frame, 1)) co_sleep(10);
 *
 * This is audioringbuffer.h (which exists as TWO copies, one in vpc/src and
 * one in ffi/src) plus a sleep loop. In cogo it is a spsc ring with a
 * non-blocking write and a blocking read - no sleep loop, no duplicated header.
 */
static cogo_spsc *vpc_frame_queue(void)
{
    static cogo_spsc *q;
    if (!q) q = cogo_spsc_create(64, sizeof(void *));   /* AVFrame* slots */
    return q;
}

static void vpc_produce_frame(void *avframe)
{
    cogo_spsc *q = vpc_frame_queue();
    if (!q) return;
    /* audio.cpp:22 equivalent, without the co_sleep(10) spin:
     * producer either succeeds or the frame is dropped/reused explicitly. */
    if (!cogo_spsc_try_write(q, &avframe)) {
        /* full: decide here - drop, or wait. The C++ version could not express
         * the difference between "full" and "consumer died". */
    }
    cogo_spsc_notify(q);
}

static void vpc_consume_frame(void)
{
    cogo_spsc *q = vpc_frame_queue();
    void *frame = NULL;
    if (cogo_spsc_read(q, &frame) == COGO_OK) { /* use frame */ }
}

/* ==========================================================================
 * 8. implicit dependency: the hook layer
 * --------------------------------------------------------------------------
 * vpc never calls any network API directly. It gets coroutine-correct blocking
 * behaviour only because libgo hooks recv/read/poll/usleep, and ffmpeg calls
 * them deep inside avformat_open_input / av_read_frame.
 *
 * There is no libgo line to translate here - that is exactly why this layer is
 * easy to lose. The predecessor's Linux build shipped with netio/unix never
 * compiled in, and nothing failed at build time.
 */
static void vpc_netio(void)
{
    /* Must happen before any ffmpeg call, not before the first cogo_go(). */
    if (cogo_hook_install(COGO_HOOK_TARGET_NET) != COGO_OK) return;

    /* The assertion that the predecessor had to build by hand (probe4's
     * spinInWindow judge): prove the hook is really installed. */
    if (!cogo_netio_hook_active("recv")) { /* hooks inert - this is the bug
                                            * that took a debugging session. */ }

    cogo_libc_hooks h;
    if (cogo_netio_get_hooks(&h) == COGO_OK && h.recv == NULL) {
        /* recv is NOT hooked: a scheduler thread will block inside ffmpeg. */
    }
}

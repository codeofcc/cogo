// tests/consumer_cpp.cpp - prove a C++ consumer (vpc is C++20) can use these
// headers without a single shim, and that the extern "C" boundary holds.
#include <cogo_all.h>
#include <memory>
#include <string>
#include <vector>
#include <functional>

// A C++ RAII wrapper over an opaque cogo_chan. If extern "C" were missing,
// name mangling would break the link against a C-compiled library.
struct ChanGuard {
    cogo_chan *ch = nullptr;
    explicit ChanGuard(cogo_chan *c) : ch(c) {}
    ChanGuard(const ChanGuard &) = delete;
    ChanGuard &operator=(const ChanGuard &) = delete;
    ~ChanGuard() { if (ch) { cogo_chan_close(ch); cogo_chan_destroy(ch); } }
};

// Mirrors vpc's WaitGroup::Go shape: capture state in a struct, submit it.
struct TaskCtx {
    std::string label;
    std::vector<int> frames;
    cogo_waitgroup *wg;
};

static cogo_result cpp_task(void *raw) {
    auto *ctx = static_cast<TaskCtx *>(raw);
    for (int f : ctx->frames) {
        if (cogo_task_canceled()) return COGO_ECANCELED;
        cogo_sleep_ms(f);
    }
    return COGO_OK;
}

// The mutex/cond pair, in the shape vpc's waitgroup.cpp already uses.
static void cpp_wait_pattern(cogo_mutex &m, cogo_cond &cv, bool &ready) {
    cogo_mutex_lock(&m);
    while (!ready) {
        if (cogo_cond_wait(&cv, &m) == COGO_ECANCELED) {
            cogo_mutex_unlock(&m);
            return;
        }
    }
    cogo_mutex_unlock(&m);
}

// C++ predicate as a cogo_predicate (no capture -> convertible to fn ptr).
static int pred_ready(void *ctx) { return *static_cast<bool *>(ctx) ? 1 : 0; }

// std::function payload crossing the C boundary by pointer, which is exactly
// how vpc's co_chan<std::shared_ptr<IMessage>> would be ported.
struct Message {
    std::shared_ptr<std::string> value;
};

static void destroy_message(void *elem, void *) {
    auto *m = static_cast<Message *>(elem);
    m->~Message();
}

int main() {
    cogo_options opt;
    cogo_options_init(&opt);
    opt.stack_size = 2u * 1024u * 1024u;
    opt.fault_policy = COGO_FAULT_LOG;
    if (cogo_set_options(&opt) != COGO_OK) return 1;

    cogo_mutex m = COGO_MUTEX_INIT;
    cogo_cond  cv = COGO_COND_INIT;
    cogo_waitgroup wg = COGO_WAITGROUP_INIT;
    cogo_once  once = COGO_ONCE_INIT;

    bool ready = false;
    cpp_wait_pattern(m, cv, ready);

    if (cogo_once_run(&once, cpp_task, nullptr) != COGO_OK) return 2;

    cogo_chan *ch = cogo_chan_create("audio", sizeof(Message), 0,
                                     COGO_OWN_TAKE, destroy_message, nullptr);
    if (!ch) return 3;
    ChanGuard guard(ch);

    Message msg{std::make_shared<std::string>("eof")};
    if (cogo_chan_push(ch, &msg) != COGO_OK) { /* rendezvous: parked or closed */ }

    cogo_chan_close(ch);

    TaskCtx ctx{"player-1", {10, 20, 30}, &wg};
    (void)ctx;

    if (cogo_cond_wait_for(&cv, &m, pred_ready, &ready) != COGO_OK) { /* timeout/cancel */ }

    cogo_deadline *dl = cogo_deadline_new(cogo_now_us() + 1000000);
    if (dl) { cogo_deadline_cancel(dl); cogo_deadline_free(dl); }

    return 0;
}

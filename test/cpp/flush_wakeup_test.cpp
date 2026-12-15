#include "zcm/blocking.h"
#include "zcm/transport.h"
#include "zcm/zcm.h"
#include "zcm/zcm_private.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

using ms = std::chrono::milliseconds;

static void check(bool ok, const char* msg) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        std::exit(1);
    }
}

struct MockTransport : zcm_trans_t {
    std::mutex mu;
    std::condition_variable cv;
    int sent = 0, pending_in = 0, recv_delivered = 0, received = 0;
    uint64_t notify_seq = 0;
    bool hold_send = false, in_send = false;
    bool hold_recv = false, in_recv = false;
    bool hold_cb = false, in_cb = false;
    uint8_t byte = 42;

    template <typename Pred>
    bool wait(Pred pred, ms timeout = ms(500)) {
        std::unique_lock<std::mutex> lk(mu);
        return cv.wait_for(lk, timeout, pred);
    }
    void inject(int n = 1) {
        { std::lock_guard<std::mutex> lk(mu); pending_in += n; }
        cv.notify_all();
    }
    void set_hold(bool& flag, bool val) {
        { std::lock_guard<std::mutex> lk(mu); flag = val; }
        cv.notify_all();
    }
};

static size_t trans_mtu(zcm_trans_t*) { return 4096; }
static int trans_enable(zcm_trans_t*, const char*, bool) { return ZCM_EOK; }
static void trans_destroy(zcm_trans_t*) {}

static int trans_send(zcm_trans_t* trans, zcm_msg_t) {
    auto& t = *static_cast<MockTransport*>(trans);
    {
        std::unique_lock<std::mutex> lk(t.mu);
        if (t.hold_send) {
            t.in_send = true;
            t.cv.notify_all();
            t.cv.wait(lk, [&] { return !t.hold_send; });
            t.in_send = false;
        }
        ++t.sent;
    }
    t.cv.notify_all();
    return ZCM_EOK;
}

static int trans_recv(zcm_trans_t* trans, zcm_msg_t* msg, unsigned timeout_ms) {
    auto& t = *static_cast<MockTransport*>(trans);
    std::unique_lock<std::mutex> lk(t.mu);
    if (t.hold_recv) {
        t.in_recv = true;
        t.cv.notify_all();
        t.cv.wait(lk, [&] { return !t.hold_recv; });
        t.in_recv = false;
    }
    if (!t.cv.wait_for(lk, ms(timeout_ms < 5 ? timeout_ms : 5), [&] { return t.pending_in > 0; }))
        return ZCM_EAGAIN;
    --t.pending_in;
    ++t.recv_delivered;
    t.cv.notify_all();
    msg->utime = 1;
    msg->channel = "ch";
    msg->buf = &t.byte;
    msg->len = 1;
    return ZCM_EOK;
}

static void on_recv(const zcm_recv_buf_t*, const char*, void* usr) {
    auto& t = *static_cast<MockTransport*>(usr);
    {
        std::unique_lock<std::mutex> lk(t.mu);
        if (t.hold_cb) {
            t.in_cb = true;
            t.cv.notify_all();
            t.cv.wait(lk, [&] { return !t.hold_cb; });
            t.in_cb = false;
        }
        ++t.received;
    }
    t.cv.notify_all();
}

static void on_notify(void* usr) {
    auto& t = *static_cast<MockTransport*>(usr);
    { std::lock_guard<std::mutex> lk(t.mu); ++t.notify_seq; }
    t.cv.notify_all();
}

static zcm_trans_methods_t kMethods{
    trans_mtu, trans_send, trans_enable, trans_recv, nullptr, nullptr, trans_destroy,
};

static zcm_t* make_bus(MockTransport& t, bool with_notify = false) {
    t.trans_type = ZCM_BLOCKING;
    t.vtbl = &kMethods;
    zcm_t* bus = zcm_create_from_trans(&t);
    check(bus != nullptr, "zcm_create_from_trans failed");
    if (with_notify) {
        zcm_blocking_set_recv_notify(static_cast<zcm_blocking_t*>(bus->impl), on_notify, &t);
    }
    return bus;
}

template <typename Fn>
static bool retry_until(Fn fn, ms timeout = ms(5000)) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (fn() == ZCM_EAGAIN) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::yield();
    }
    return true;
}

static void do_flush(zcm_t* bus, bool nonblocking) {
    if (!nonblocking) zcm_flush(bus);
    else check(retry_until([&] { return zcm_try_flush(bus); }), "zcm_try_flush timed out");
}

static void do_resize(zcm_t* bus, uint32_t sz, bool nonblocking) {
    if (!nonblocking) zcm_set_queue_size(bus, sz);
    else check(retry_until([&] { return zcm_try_set_queue_size(bus, sz); }), "try_set_queue_size timed out");
}

static void test_send_after_flush(bool nonblocking) {
    MockTransport t;
    zcm_t* bus = make_bus(t);
    uint8_t b = 1;
    int exp = 0;
    for (int i = 0; i < 2000; ++i) {
        check(zcm_publish(bus, "ch", &b, 1) == ZCM_EOK, "pub before flush");
        ++exp;
        do_flush(bus, nonblocking);
        check(t.wait([&] { return t.sent >= exp; }), "flushed msg not sent");
        check(zcm_publish(bus, "ch", &b, 1) == ZCM_EOK, "pub after flush");
        ++exp;
        check(t.wait([&] { return t.sent >= exp; }), "sender stayed parked after flush");
    }
    zcm_destroy(bus);
}

static void test_send_after_flush_send() {
    MockTransport t;
    zcm_t* bus = make_bus(t);
    auto* blocking = static_cast<zcm_blocking_t*>(bus->impl);
    uint8_t b = 1;
    int exp = 0;
    // Exercise both n=1 and n=0 (empty-queue) flushSend(), matching routed lanes.
    for (int i = 0; i < 2000; ++i) {
        if (i % 2 == 0) {
            check(zcm_publish(bus, "ch", &b, 1) == ZCM_EOK, "pub before flushSend");
            ++exp;
        }
        zcm_blocking_flush_send(blocking);
        if (exp > 0) check(t.wait([&] { return t.sent >= exp; }), "flushSend did not drain");
        check(zcm_publish(bus, "ch", &b, 1) == ZCM_EOK, "pub after flushSend");
        ++exp;
        check(t.wait([&] { return t.sent >= exp; }), "sender stayed parked after flushSend");
    }
    zcm_destroy(bus);
}

static void test_recv_after_flush(bool nonblocking) {
    MockTransport t;
    zcm_t* bus = make_bus(t);
    check(zcm_subscribe(bus, "ch", on_recv, &t) != nullptr, "subscribe");
    zcm_start(bus);
    int exp = 0;
    for (int i = 0; i < 1000; ++i) {
        t.inject();
        ++exp;
        do_flush(bus, nonblocking);
        check(t.wait([&] { return t.received >= exp; }), "msg during flush not received");
        t.inject();
        ++exp;
        check(t.wait([&] { return t.received >= exp; }), "handler stayed parked after flush");
    }
    zcm_stop(bus);
    zcm_destroy(bus);
}

static void test_after_set_queue_size(bool nonblocking) {
    MockTransport t;
    zcm_t* bus = make_bus(t);
    check(zcm_subscribe(bus, "ch", on_recv, &t) != nullptr, "subscribe");
    zcm_start(bus);
    uint8_t b = 1;
    check(zcm_publish(bus, "ch", &b, 1) == ZCM_EOK, "init pub");
    t.inject();
    check(t.wait([&] { return t.sent >= 1 && t.received >= 1; }), "init send/recv");
    int exp = 1;
    for (int i = 0; i < 400; ++i) {
        do_resize(bus, (i % 2 == 0) ? 32 : 16, nonblocking);
        check(zcm_publish(bus, "ch", &b, 1) == ZCM_EOK, "pub after resize");
        t.inject();
        ++exp;
        check(t.wait([&] { return t.sent >= exp && t.received >= exp; }),
              "sender or handler stayed parked after setQueueSize");
    }
    zcm_stop(bus);
    zcm_destroy(bus);
}

static void test_pause_stop_and_restart() {
    MockTransport t;
    zcm_t* bus = make_bus(t);
    uint8_t b = 1;
    check(zcm_publish(bus, "ch", &b, 1) == ZCM_EOK, "warmup");
    check(t.wait([&] { return t.sent >= 1; }), "warmup send");

    zcm_pause(bus);
    check(zcm_publish(bus, "ch", &b, 1) == ZCM_EOK, "pub while paused");
    zcm_flush(bus);
    check(t.wait([&] { return t.sent >= 2; }), "flush while paused");
    check(zcm_publish(bus, "ch", &b, 1) == ZCM_EOK, "pub after paused flush");
    check(!t.wait([&] { return t.sent >= 3; }, ms(30)), "sent while still paused");
    zcm_resume(bus);
    check(t.wait([&] { return t.sent >= 3; }), "resume wakeup");

    // Flush after stop drains paused messages; publish after stop restarts sender.
    zcm_pause(bus);
    check(zcm_publish(bus, "ch", &b, 1) == ZCM_EOK, "pub before stop");
    zcm_stop(bus);
    zcm_flush(bus);
    check(t.wait([&] { return t.sent >= 4; }), "flush after stop");
    zcm_resume(bus);
    check(zcm_publish(bus, "ch", &b, 1) == ZCM_EOK, "pub after stop");
    check(t.wait([&] { return t.sent >= 5; }), "restarted sender stayed parked");
    zcm_destroy(bus);
}

static void test_concurrent_disable_and_flush() {
    // 1. Concurrent resize mid-flush must not abort flush() before draining all msgs.
    {
        MockTransport t;
        zcm_t* bus = make_bus(t);
        uint8_t b = 1;
        zcm_pause(bus);
        for (int i = 0; i < 4; ++i) check(zcm_publish(bus, "ch", &b, 1) == ZCM_EOK, "pub");
        t.set_hold(t.hold_send, true);
        std::thread flusher([&] { zcm_flush(bus); });
        check(t.wait([&] { return t.in_send; }), "flush entered trans_send");
        std::thread resizer([&] { zcm_set_queue_size(bus, 32); });
        std::this_thread::sleep_for(ms(20));
        t.set_hold(t.hold_send, false);
        flusher.join();
        check(t.wait([&] { return t.sent == 4; }, ms(0)), "flush returned with msgs still queued");
        resizer.join();
        zcm_resume(bus);
        zcm_destroy(bus);
    }

    // 2. Concurrent blocking flush and try_flush/try_set_queue_size must not deadlock.
    {
        MockTransport t;
        zcm_t* bus = make_bus(t);
        uint8_t b = 1;
        check(zcm_publish(bus, "ch", &b, 1) == ZCM_EOK, "warmup");
        check(t.wait([&] { return t.sent >= 1; }), "warmup send");
        std::atomic<bool> stop_w{false}, done{false};
        std::thread contender([&] {
            uint32_t sz = 32;
            while (!stop_w.load()) {
                zcm_try_set_queue_size(bus, sz);
                sz = (sz == 32) ? 16 : 32;
                zcm_try_flush(bus);
            }
        });
        std::thread flusher([&] {
            for (int i = 0; i < 400; ++i) zcm_flush(bus);
            done.store(true);
        });
        check(retry_until([&] { return done.load() ? ZCM_EOK : ZCM_EAGAIN; }), "flush hung");
        stop_w.store(true);
        flusher.join();
        contender.join();
        check(zcm_publish(bus, "ch", &b, 1) == ZCM_EOK, "post-stress pub");
        check(t.wait([&] { return t.sent >= 2; }), "sender parked after concurrent stress");
        zcm_destroy(bus);
    }

    // 3. publish() restarting a stopped sender concurrently with flush/resize.
    {
        MockTransport t;
        zcm_t* bus = make_bus(t);
        uint8_t b = 1;
        int exp = 0;
        for (int i = 0; i < 150; ++i) {
            std::atomic<bool> go{false};
            std::thread flusher([&] {
                while (!go.load()) {}
                zcm_flush(bus);
                zcm_set_queue_size(bus, (i % 2 == 0) ? 32 : 16);
            });
            std::thread pub([&] {
                while (!go.load()) {}
                check(zcm_publish(bus, "ch", &b, 1) == ZCM_EOK, "racing pub");
            });
            go.store(true);
            flusher.join();
            pub.join();
            ++exp;
            check(t.wait([&] { return t.sent >= exp; }), "racing pub not sent");
            zcm_stop(bus);
        }
        zcm_destroy(bus);
    }
}

static void test_stop_during_flush() {
    // 1. flush() during THREAD_STATE_HALTING still drains queued recv messages.
    {
        MockTransport t;
        zcm_t* bus = make_bus(t, /*with_notify=*/true);
        check(zcm_subscribe(bus, "ch", on_recv, &t) != nullptr, "subscribe");
        zcm_pause(bus);
        zcm_start(bus);
        t.inject(2);
        check(t.wait([&] { return t.notify_seq >= 2; }), "2 msgs queued");
        t.set_hold(t.hold_recv, true);
        check(t.wait([&] { return t.in_recv; }), "recv held");
        check(zcm_try_stop(bus) == ZCM_EAGAIN, "expected try_stop EAGAIN");
        std::this_thread::sleep_for(ms(20));
        zcm_flush(bus);
        check(t.wait([&] { return t.received == 2; }, ms(0)), "flush during halting skipped msgs");
        t.set_hold(t.hold_recv, false);
        check(retry_until([&] { return zcm_try_stop(bus); }, ms(2000)), "try_stop did not finish");
        zcm_destroy(bus);
    }

    // 2. RECV_MODE_HANDLE: failed try_flush during try_stop must not re-enable push().
    {
        MockTransport t;
        zcm_t* bus = make_bus(t, /*with_notify=*/true);
        check(zcm_subscribe(bus, "ch", on_recv, &t) != nullptr, "subscribe");
        zcm_set_queue_size(bus, 4);  // 3 usable slots
        check(zcm_handle_nonblock(bus) == ZCM_EAGAIN, "enter handle mode");
        t.set_hold(t.hold_cb, true);
        t.inject(1);
        std::thread handler([&] { check(zcm_handle(bus) == ZCM_EOK, "zcm_handle"); });
        check(t.wait([&] { return t.in_cb; }), "entered cb");
        t.inject(2);
        check(t.wait([&] { return t.notify_seq >= 3; }), "filled queue");
        t.set_hold(t.hold_recv, true);
        check(t.wait([&] { return t.in_recv; }), "recv held");
        t.inject(1);
        check(zcm_try_stop(bus) == ZCM_EAGAIN, "try_stop EAGAIN in handle mode");
        check(zcm_try_flush(bus) == ZCM_EAGAIN, "try_flush EAGAIN while in cb");
        t.set_hold(t.hold_recv, false);
        bool stopped = retry_until([&] { return zcm_try_stop(bus); }, ms(500));
        t.set_hold(t.hold_cb, false);
        handler.join();
        check(stopped, "try_flush re-enabled push during handle-mode stop");
        zcm_flush(bus);
        check(t.wait([&] { return t.received >= 3; }), "post-stop flush did not drain");
        zcm_destroy(bus);
    }
}

static void test_flush_slow_callback_no_drop_and_recv_notify() {
    // 1. Consumer-only disable preserves recvQueue.push() backpressure during slow flush callback.
    {
        MockTransport t;
        zcm_t* bus = make_bus(t, /*with_notify=*/true);
        check(zcm_subscribe(bus, "ch", on_recv, &t) != nullptr, "subscribe");
        zcm_set_queue_size(bus, 2);  // 1 usable slot
        zcm_pause(bus);
        zcm_start(bus);
        t.inject(1);
        check(t.wait([&] { return t.notify_seq >= 1; }), "msg #1 pushed");
        t.set_hold(t.hold_cb, true);
        std::thread flusher([&] { zcm_flush(bus); });
        check(t.wait([&] { return t.in_cb; }), "flush entered cb");
        t.inject(2);
        check(t.wait([&] { return t.recv_delivered >= 2; }), "recvThread read msg #2");
        std::this_thread::sleep_for(ms(20));
        check(t.wait([&] { return t.recv_delivered == 2; }, ms(0)),
              "recvThread dropped msg #2 while queue was full during flush callback");
        zcm_resume(bus);
        t.set_hold(t.hold_cb, false);
        flusher.join();
        check(t.wait([&] { return t.received >= 3; }), "all 3 msgs must be delivered");
        zcm_stop(bus);
        zcm_destroy(bus);
    }

    // 2. Releasing consumer disable re-fires recvNotifyCb when post-snapshot msgs remain queued.
    {
        MockTransport t;
        zcm_t* bus = make_bus(t, /*with_notify=*/true);
        check(zcm_subscribe(bus, "ch", on_recv, &t) != nullptr, "subscribe");
        check(zcm_handle_nonblock(bus) == ZCM_EAGAIN, "enter handle mode");
        t.inject(1);
        check(t.wait([&] { return t.notify_seq >= 1; }), "msg #1 pushed");
        t.set_hold(t.hold_cb, true);
        std::thread flusher([&] { zcm_flush(bus); });
        check(t.wait([&] { return t.in_cb; }), "flush entered cb");
        t.inject(1);
        check(t.wait([&] { return t.notify_seq >= 2; }), "post-snapshot msg #2 pushed");
        uint64_t seq_after_push = 0;
        { std::lock_guard<std::mutex> lk(t.mu); seq_after_push = t.notify_seq; }
        t.set_hold(t.hold_cb, false);
        flusher.join();
        check(t.wait([&] { return t.notify_seq > seq_after_push; }, ms(0)),
              "release did not re-notify router for queued post-snapshot msg");
        check(zcm_handle_nonblock(bus) == ZCM_EOK, "post-snapshot msg dispatchable");
        check(t.wait([&] { return t.received >= 2; }), "msg #2 delivered");
        zcm_stop(bus);
        zcm_destroy(bus);
    }
}

int main() {
    test_send_after_flush(true);
    test_send_after_flush(false);
    test_send_after_flush_send();
    test_recv_after_flush(true);
    test_recv_after_flush(false);
    test_after_set_queue_size(true);
    test_after_set_queue_size(false);
    test_pause_stop_and_restart();
    test_concurrent_disable_and_flush();
    test_stop_during_flush();
    test_flush_slow_callback_no_drop_and_recv_notify();
    std::puts("Blocking flush, setQueueSize, pause/resume, restart, and concurrency checks passed");
    return 0;
}

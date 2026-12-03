#include "zcm/transport.h"
#include "zcm/zcm.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

static void check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

struct MockTransport : zcm_trans_t {
    std::mutex mu;
    std::condition_variable send_cv;
    std::condition_variable recv_cv;
    std::condition_variable cb_cv;
    std::condition_variable gate_cv;
    int sent = 0;
    int pending_incoming = 0;
    int recv_delivered = 0;
    int received = 0;
    bool hold_send = false;
    bool in_send = false;
    bool hold_recv = false;
    bool in_recv = false;
    bool hold_cb = false;
    bool in_cb = false;
    uint8_t byte = 42;

    void inject_incoming(int count = 1) {
        {
            std::lock_guard<std::mutex> lk(mu);
            pending_incoming += count;
        }
        recv_cv.notify_all();
    }

    bool wait_sent(int target, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lk(mu);
        return send_cv.wait_for(lk, timeout, [&] { return sent >= target; });
    }

    bool wait_recv_delivered(int target, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lk(mu);
        return recv_cv.wait_for(lk, timeout, [&] { return recv_delivered >= target; });
    }

    bool wait_received(int target, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lk(mu);
        return cb_cv.wait_for(lk, timeout, [&] { return received >= target; });
    }

    bool wait_in_send(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lk(mu);
        return gate_cv.wait_for(lk, timeout, [&] { return in_send; });
    }

    bool wait_in_recv(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lk(mu);
        return gate_cv.wait_for(lk, timeout, [&] { return in_recv; });
    }

    bool wait_in_cb(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lk(mu);
        return gate_cv.wait_for(lk, timeout, [&] { return in_cb; });
    }

    void release_send() {
        {
            std::lock_guard<std::mutex> lk(mu);
            hold_send = false;
        }
        gate_cv.notify_all();
    }

    void release_recv() {
        {
            std::lock_guard<std::mutex> lk(mu);
            hold_recv = false;
        }
        gate_cv.notify_all();
    }

    void release_cb() {
        {
            std::lock_guard<std::mutex> lk(mu);
            hold_cb = false;
        }
        gate_cv.notify_all();
    }
};

static MockTransport& state(zcm_trans_t* trans) {
    return *static_cast<MockTransport*>(trans);
}
static size_t trans_mtu(zcm_trans_t*) { return 4096; }
static int trans_send(zcm_trans_t* trans, zcm_msg_t) {
    auto& t = state(trans);
    {
        std::unique_lock<std::mutex> lk(t.mu);
        if (t.hold_send) {
            t.in_send = true;
            t.gate_cv.notify_all();
            t.gate_cv.wait(lk, [&] { return !t.hold_send; });
            t.in_send = false;
        }
        ++t.sent;
    }
    t.send_cv.notify_all();
    return ZCM_EOK;
}
static int trans_enable(zcm_trans_t*, const char*, bool) { return ZCM_EOK; }
static int trans_recv(zcm_trans_t* trans, zcm_msg_t* msg, unsigned timeout_ms) {
    auto& t = state(trans);
    std::unique_lock<std::mutex> lk(t.mu);
    if (t.hold_recv) {
        t.in_recv = true;
        t.gate_cv.notify_all();
        t.gate_cv.wait(lk, [&] { return !t.hold_recv; });
        t.in_recv = false;
    }
    unsigned wait_ms = timeout_ms < 5 ? timeout_ms : 5;
    if (!t.recv_cv.wait_for(lk, std::chrono::milliseconds(wait_ms),
                            [&] { return t.pending_incoming > 0; })) {
        return ZCM_EAGAIN;
    }
    --t.pending_incoming;
    ++t.recv_delivered;
    t.recv_cv.notify_all();
    msg->utime = 1;
    msg->channel = "ch";
    msg->buf = &t.byte;
    msg->len = 1;
    return ZCM_EOK;
}
static void trans_destroy(zcm_trans_t*) {}

static void recv_callback(const zcm_recv_buf_t*, const char*, void* usr) {
    auto& t = *static_cast<MockTransport*>(usr);
    {
        std::unique_lock<std::mutex> lk(t.mu);
        if (t.hold_cb) {
            t.in_cb = true;
            t.gate_cv.notify_all();
            t.gate_cv.wait(lk, [&] { return !t.hold_cb; });
            t.in_cb = false;
        }
        ++t.received;
    }
    t.cb_cv.notify_all();
}

static zcm_trans_methods_t kMethods{
    trans_mtu, trans_send, trans_enable, trans_recv, nullptr, nullptr, trans_destroy,
};

static void do_flush(zcm_t* bus, bool nonblocking) {
    if (!nonblocking) {
        zcm_flush(bus);
        return;
    }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (zcm_try_flush(bus) == ZCM_EAGAIN) {
        check(std::chrono::steady_clock::now() < deadline,
              "zcm_try_flush timed out with persistent ZCM_EAGAIN");
        std::this_thread::yield();
    }
}

static void do_set_queue_size(zcm_t* bus, uint32_t sz, bool nonblocking) {
    if (!nonblocking) {
        zcm_set_queue_size(bus, sz);
        return;
    }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (zcm_try_set_queue_size(bus, sz) == ZCM_EAGAIN) {
        check(std::chrono::steady_clock::now() < deadline,
              "zcm_try_set_queue_size timed out with persistent ZCM_EAGAIN");
        std::this_thread::yield();
    }
}

static bool try_stop_until(zcm_t* bus, std::chrono::milliseconds timeout) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (zcm_try_stop(bus) == ZCM_EAGAIN) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

static void test_send_after_flush(bool nonblocking) {
    MockTransport t;
    t.trans_type = ZCM_BLOCKING;
    t.vtbl = &kMethods;
    zcm_t* bus = zcm_create_from_trans(&t);
    check(bus != nullptr, "create bus for send_after_flush");

    uint8_t byte = 1;
    int expected = 0;
    for (int i = 0; i < 2000; ++i) {
        check(zcm_publish(bus, "ch", &byte, 1) == ZCM_EOK, "publish before flush");
        ++expected;
        do_flush(bus, nonblocking);
        check(t.wait_sent(expected, std::chrono::milliseconds(500)), "flushed message not sent");

        check(zcm_publish(bus, "ch", &byte, 1) == ZCM_EOK, "publish after flush");
        ++expected;
        if (!t.wait_sent(expected, std::chrono::milliseconds(500))) {
            std::fprintf(stderr,
                         "FAIL: sender thread stayed parked after %s flush on iteration %d\n",
                         nonblocking ? "try" : "blocking", i);
            std::exit(1);
        }
    }

    zcm_destroy(bus);
}

static void test_recv_after_flush(bool nonblocking) {
    MockTransport t;
    t.trans_type = ZCM_BLOCKING;
    t.vtbl = &kMethods;
    zcm_t* bus = zcm_create_from_trans(&t);
    check(bus != nullptr, "create bus for recv_after_flush");
    check(zcm_subscribe(bus, "ch", recv_callback, &t) != nullptr, "subscribe");
    zcm_start(bus);

    int expected = 0;
    for (int i = 0; i < 1000; ++i) {
        t.inject_incoming();
        ++expected;
        do_flush(bus, nonblocking);
        check(t.wait_received(expected, std::chrono::milliseconds(500)),
              "message before/during flush not received");

        t.inject_incoming();
        ++expected;
        if (!t.wait_received(expected, std::chrono::milliseconds(500))) {
            std::fprintf(stderr,
                         "FAIL: handler thread stayed parked after %s flush on iteration %d\n",
                         nonblocking ? "try" : "blocking", i);
            std::exit(1);
        }
    }

    zcm_stop(bus);
    zcm_destroy(bus);
}

static void test_send_after_set_queue_size(bool nonblocking) {
    MockTransport t;
    t.trans_type = ZCM_BLOCKING;
    t.vtbl = &kMethods;
    zcm_t* bus = zcm_create_from_trans(&t);
    check(bus != nullptr, "create bus for send_after_set_queue_size");

    uint8_t byte = 1;
    int expected = 0;
    check(zcm_publish(bus, "ch", &byte, 1) == ZCM_EOK, "initial publish");
    ++expected;
    check(t.wait_sent(expected, std::chrono::milliseconds(500)), "initial send");

    for (int i = 0; i < 500; ++i) {
        do_set_queue_size(bus, (i % 2 == 0) ? 32 : 16, nonblocking);
        check(zcm_publish(bus, "ch", &byte, 1) == ZCM_EOK, "publish after setQueueSize");
        ++expected;
        if (!t.wait_sent(expected, std::chrono::milliseconds(500))) {
            std::fprintf(stderr,
                         "FAIL: sender thread stayed parked after %s setQueueSize on iteration %d\n",
                         nonblocking ? "try" : "blocking", i);
            std::exit(1);
        }
    }

    zcm_destroy(bus);
}

static void test_recv_after_set_queue_size(bool nonblocking) {
    MockTransport t;
    t.trans_type = ZCM_BLOCKING;
    t.vtbl = &kMethods;
    zcm_t* bus = zcm_create_from_trans(&t);
    check(bus != nullptr, "create bus for recv_after_set_queue_size");
    check(zcm_subscribe(bus, "ch", recv_callback, &t) != nullptr, "subscribe");
    zcm_start(bus);

    int expected = 0;
    t.inject_incoming();
    ++expected;
    check(t.wait_received(expected, std::chrono::milliseconds(500)), "initial recv");

    for (int i = 0; i < 500; ++i) {
        do_set_queue_size(bus, (i % 2 == 0) ? 32 : 16, nonblocking);
        t.inject_incoming();
        ++expected;
        if (!t.wait_received(expected, std::chrono::milliseconds(500))) {
            std::fprintf(stderr,
                         "FAIL: handler thread stayed parked after %s setQueueSize on iteration %d\n",
                         nonblocking ? "try" : "blocking", i);
            std::exit(1);
        }
    }

    zcm_stop(bus);
    zcm_destroy(bus);
}

static void test_pause_flush_resume() {
    MockTransport t;
    t.trans_type = ZCM_BLOCKING;
    t.vtbl = &kMethods;
    zcm_t* bus = zcm_create_from_trans(&t);
    check(bus != nullptr, "create bus for pause_flush_resume");

    uint8_t byte = 1;
    check(zcm_publish(bus, "ch", &byte, 1) == ZCM_EOK, "warmup publish");
    check(t.wait_sent(1, std::chrono::milliseconds(500)), "warmup send");

    zcm_pause(bus);
    check(zcm_publish(bus, "ch", &byte, 1) == ZCM_EOK, "publish while paused");
    zcm_flush(bus);
    check(t.wait_sent(2, std::chrono::milliseconds(500)), "flush while paused did not send");

    check(zcm_publish(bus, "ch", &byte, 1) == ZCM_EOK, "publish after flush while paused");
    check(!t.wait_sent(3, std::chrono::milliseconds(30)),
          "sender delivered message while still paused");

    zcm_resume(bus);
    check(t.wait_sent(3, std::chrono::milliseconds(500)), "resume did not wake sender");

    zcm_destroy(bus);
}

static void test_publish_after_stop() {
    MockTransport t;
    t.trans_type = ZCM_BLOCKING;
    t.vtbl = &kMethods;
    zcm_t* bus = zcm_create_from_trans(&t);
    check(bus != nullptr, "create bus for publish_after_stop");

    uint8_t byte = 1;
    check(zcm_publish(bus, "ch", &byte, 1) == ZCM_EOK, "first publish");
    check(t.wait_sent(1, std::chrono::milliseconds(500)), "first send");

    zcm_stop(bus);

    check(zcm_publish(bus, "ch", &byte, 1) == ZCM_EOK, "publish after stop");
    check(t.wait_sent(2, std::chrono::milliseconds(500)),
          "restarted sender thread stayed parked after zcm_stop");

    zcm_destroy(bus);
}

static void test_flush_after_stop() {
    MockTransport t;
    t.trans_type = ZCM_BLOCKING;
    t.vtbl = &kMethods;
    zcm_t* bus = zcm_create_from_trans(&t);
    check(bus != nullptr, "create bus for flush_after_stop");

    uint8_t byte = 1;
    zcm_pause(bus);
    check(zcm_publish(bus, "ch", &byte, 1) == ZCM_EOK, "publish while paused before stop");
    zcm_stop(bus);
    zcm_flush(bus);
    check(t.wait_sent(1, std::chrono::milliseconds(500)),
          "zcm_flush after zcm_stop did not drain queued message");

    zcm_destroy(bus);
}

// Regression: concurrent try_set_queue_size disabling the queue mid-drain must not
// cause an in-progress flush() to skip queued messages and return early.
static void test_concurrent_disable_mid_flush_drains_all() {
    MockTransport t;
    t.trans_type = ZCM_BLOCKING;
    t.vtbl = &kMethods;
    zcm_t* bus = zcm_create_from_trans(&t);
    check(bus != nullptr, "create bus for concurrent_disable_mid_flush");

    uint8_t byte = 1;
    zcm_pause(bus);
    for (int i = 0; i < 4; ++i) {
        check(zcm_publish(bus, "ch", &byte, 1) == ZCM_EOK, "publish queued msg");
    }

    {
        std::lock_guard<std::mutex> lk(t.mu);
        t.hold_send = true;
    }

    std::thread flusher([&] { zcm_flush(bus); });

    check(t.wait_in_send(std::chrono::milliseconds(500)), "flush did not enter trans_send");

    // While flusher holds sendOneMutex in trans_send on msg 1, a concurrent
    // blocking setQueueSize disables sendQueue and waits on sendOneMutex.
    std::thread resizer([&] { zcm_set_queue_size(bus, 32); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    t.release_send();
    flusher.join();

    {
        std::lock_guard<std::mutex> lk(t.mu);
        check(t.sent == 4,
              "zcm_flush returned with messages still queued after concurrent disable");
    }

    resizer.join();
    zcm_resume(bus);
    zcm_destroy(bus);
}

// Regression: concurrent zcm_flush() and zcm_try_set_queue_size()/zcm_try_flush()
// must not clobber each other's queue disable state and hang blocking flush().
static void test_concurrent_flush_and_try_resize() {
    MockTransport t;
    t.trans_type = ZCM_BLOCKING;
    t.vtbl = &kMethods;
    zcm_t* bus = zcm_create_from_trans(&t);
    check(bus != nullptr, "create bus for concurrent_flush_and_try_resize");

    uint8_t byte = 1;
    check(zcm_publish(bus, "ch", &byte, 1) == ZCM_EOK, "warmup publish");
    check(t.wait_sent(1, std::chrono::milliseconds(500)), "warmup send");

    std::atomic<bool> stop_worker{false};
    std::thread contender([&] {
        uint32_t sz = 32;
        while (!stop_worker.load()) {
            zcm_try_set_queue_size(bus, sz);
            sz = (sz == 32) ? 16 : 32;
            zcm_try_flush(bus);
        }
    });

    std::atomic<bool> flushes_done{false};
    std::thread flusher([&] {
        for (int i = 0; i < 400; ++i) {
            zcm_flush(bus);
        }
        flushes_done.store(true);
    });

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!flushes_done.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(flushes_done.load(), "blocking zcm_flush hung under concurrent try_set_queue_size");

    stop_worker.store(true);
    flusher.join();
    contender.join();

    check(zcm_publish(bus, "ch", &byte, 1) == ZCM_EOK, "post-stress publish");
    check(t.wait_sent(2, std::chrono::milliseconds(500)),
          "sender stayed parked after concurrent flush/resize stress");

    zcm_destroy(bus);
}

// Regression: publish() restarting a stopped sender concurrently with blocking
// flush()/setQueueSize() must not prematurely re-enable sendQueue and hang them.
static void test_publish_racing_flush_after_stop() {
    MockTransport t;
    t.trans_type = ZCM_BLOCKING;
    t.vtbl = &kMethods;
    zcm_t* bus = zcm_create_from_trans(&t);
    check(bus != nullptr, "create bus for publish_racing_flush_after_stop");

    uint8_t byte = 1;
    int expected = 0;
    for (int i = 0; i < 200; ++i) {
        std::atomic<bool> start_go{false};
        std::atomic<bool> flush_done{false};
        std::thread flusher([&] {
            while (!start_go.load()) {}
            zcm_flush(bus);
            zcm_set_queue_size(bus, (i % 2 == 0) ? 32 : 16);
            flush_done.store(true);
        });
        std::thread publisher([&] {
            while (!start_go.load()) {}
            check(zcm_publish(bus, "ch", &byte, 1) == ZCM_EOK, "racing publish");
        });
        start_go.store(true);

        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!flush_done.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(flush_done.load(), "blocking flush/setQueueSize hung racing publish()");

        flusher.join();
        publisher.join();
        ++expected;
        check(t.wait_sent(expected, std::chrono::milliseconds(500)),
              "message from racing publish not sent");
        zcm_stop(bus);
    }

    zcm_destroy(bus);
}

// Regression: flush() called while a worker is THREAD_STATE_HALTING (after
// zcm_try_stop returned ZCM_EAGAIN) must still drain queued messages before
// returning ZCM_EOK and must not re-enable the stopping queue.
static void test_flush_during_halting_drains_recv() {
    MockTransport t;
    t.trans_type = ZCM_BLOCKING;
    t.vtbl = &kMethods;
    zcm_t* bus = zcm_create_from_trans(&t);
    check(bus != nullptr, "create bus for flush_during_halting_drains_recv");
    check(zcm_subscribe(bus, "ch", recv_callback, &t) != nullptr, "subscribe");

    zcm_pause(bus);
    zcm_start(bus);

    t.inject_incoming(2);
    check(t.wait_recv_delivered(2, std::chrono::milliseconds(500)),
          "recv thread did not queue 2 messages");

    // Hold recvThread in trans_recv so hndlThread stays in THREAD_STATE_HALTING
    // while waiting to join recvThread.
    {
        std::lock_guard<std::mutex> lk(t.mu);
        t.hold_recv = true;
    }
    check(t.wait_in_recv(std::chrono::milliseconds(500)), "recv thread did not enter hold_recv");

    check(zcm_try_stop(bus) == ZCM_EAGAIN, "expected zcm_try_stop to return ZCM_EAGAIN");
    // Give hndlThread a moment to exit its loop and block on recvThread.join().
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // hndlThreadState is now THREAD_STATE_HALTING and dispOneMutex is free.
    zcm_flush(bus);
    {
        std::lock_guard<std::mutex> lk(t.mu);
        check(t.received == 2,
              "zcm_flush during THREAD_STATE_HALTING returned without draining queued messages");
    }

    t.release_recv();
    check(try_stop_until(bus, std::chrono::seconds(2)),
          "zcm_try_stop did not complete after releasing recv");

    zcm_destroy(bus);
}

// Regression: in RECV_MODE_HANDLE (zcm_handle / zcm_handle_nonblock), flush()
// during zcm_try_stop() must not re-enable recvQueue (hndlThreadState is
// THREAD_STATE_STOPPED in this mode, only recvThreadState is HALTING).
static void test_handle_mode_stop_not_reenabled_by_flush() {
    MockTransport t;
    t.trans_type = ZCM_BLOCKING;
    t.vtbl = &kMethods;
    zcm_t* bus = zcm_create_from_trans(&t);
    check(bus != nullptr, "create bus for handle_mode_stop");
    check(zcm_subscribe(bus, "ch", recv_callback, &t) != nullptr, "subscribe");

    // Capacity 4 holds 3 messages (ring buffer keeps 1 sentinel slot).
    zcm_set_queue_size(bus, 4);
    check(zcm_handle_nonblock(bus) == ZCM_EAGAIN, "enter RECV_MODE_HANDLE");

    // Block callback #1 while holding dispOneMutex (msg #1 stays at front of recvQueue).
    {
        std::lock_guard<std::mutex> lk(t.mu);
        t.hold_cb = true;
    }
    t.inject_incoming(1);
    std::thread handler([&] { check(zcm_handle(bus) == ZCM_EOK, "zcm_handle failed"); });
    check(t.wait_in_cb(std::chrono::milliseconds(500)), "handler did not enter callback");

    // Fill the remaining 2 slots so recvQueue is completely full (3/3), then hold
    // trans_recv before delivering message #4.
    t.inject_incoming(2);
    check(t.wait_recv_delivered(3, std::chrono::milliseconds(500)),
          "recv thread did not fill recvQueue");
    {
        std::lock_guard<std::mutex> lk(t.mu);
        t.hold_recv = true;
    }
    check(t.wait_in_recv(std::chrono::milliseconds(500)), "recv thread did not reach hold_recv");
    t.inject_incoming(1);

    // Initiate nonblocking stop: sets recvThreadState = HALTING and disables recvQueue.
    check(zcm_try_stop(bus) == ZCM_EAGAIN, "expected zcm_try_stop ZCM_EAGAIN in handle mode");

    // Failed try_flush while dispOneMutex is held must NOT re-enable recvQueue.
    check(zcm_try_flush(bus) == ZCM_EAGAIN, "expected zcm_try_flush ZCM_EAGAIN while in cb");

    // Release trans_recv so recvThread tries recvQueue.push() on the full queue.
    // If recvQueue remained disabled, push() returns immediately and recvThread exits.
    t.release_recv();
    bool stopped = try_stop_until(bus, std::chrono::milliseconds(500));

    // Unblock callback before checking so handler thread always joins cleanly.
    t.release_cb();
    handler.join();
    check(stopped,
          "zcm_try_flush in RECV_MODE_HANDLE re-enabled recvQueue during stop and hung recvThread");

    // Remaining queued messages can still be drained via flush after stop.
    zcm_flush(bus);
    check(t.wait_received(3, std::chrono::milliseconds(500)),
          "flush after handle-mode stop did not drain remaining queued messages");

    zcm_destroy(bus);
}

int main() {
    test_send_after_flush(true);
    test_send_after_flush(false);
    test_recv_after_flush(true);
    test_recv_after_flush(false);
    test_send_after_set_queue_size(true);
    test_send_after_set_queue_size(false);
    test_recv_after_set_queue_size(true);
    test_recv_after_set_queue_size(false);
    test_pause_flush_resume();
    test_publish_after_stop();
    test_flush_after_stop();
    test_concurrent_disable_mid_flush_drains_all();
    test_concurrent_flush_and_try_resize();
    test_publish_racing_flush_after_stop();
    test_flush_during_halting_drains_recv();
    test_handle_mode_stop_not_reenabled_by_flush();
    std::puts("Blocking flush, setQueueSize, pause/resume, restart, and concurrency checks passed");
    return 0;
}

#include "zcm/transport.h"
#include "zcm/zcm.h"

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
    int sent = 0;
    int pending_incoming = 0;
    int received = 0;
    uint8_t byte = 42;

    void inject_incoming() {
        {
            std::lock_guard<std::mutex> lk(mu);
            ++pending_incoming;
        }
        recv_cv.notify_one();
    }

    bool wait_sent(int target, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lk(mu);
        return send_cv.wait_for(lk, timeout, [&] { return sent >= target; });
    }

    bool wait_received(int target, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lk(mu);
        return cb_cv.wait_for(lk, timeout, [&] { return received >= target; });
    }
};

static MockTransport& state(zcm_trans_t* trans) {
    return *static_cast<MockTransport*>(trans);
}
static size_t trans_mtu(zcm_trans_t*) { return 4096; }
static int trans_send(zcm_trans_t* trans, zcm_msg_t) {
    auto& t = state(trans);
    {
        std::lock_guard<std::mutex> lk(t.mu);
        ++t.sent;
    }
    t.send_cv.notify_all();
    return ZCM_EOK;
}
static int trans_enable(zcm_trans_t*, const char*, bool) { return ZCM_EOK; }
static int trans_recv(zcm_trans_t* trans, zcm_msg_t* msg, unsigned timeout_ms) {
    auto& t = state(trans);
    std::unique_lock<std::mutex> lk(t.mu);
    unsigned wait_ms = timeout_ms < 5 ? timeout_ms : 5;
    if (!t.recv_cv.wait_for(lk, std::chrono::milliseconds(wait_ms),
                            [&] { return t.pending_incoming > 0; })) {
        return ZCM_EAGAIN;
    }
    --t.pending_incoming;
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
        std::lock_guard<std::mutex> lk(t.mu);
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
    while (zcm_try_flush(bus) == ZCM_EAGAIN) {
        std::this_thread::yield();
    }
}

static void do_set_queue_size(zcm_t* bus, uint32_t sz, bool nonblocking) {
    if (!nonblocking) {
        zcm_set_queue_size(bus, sz);
        return;
    }
    while (zcm_try_set_queue_size(bus, sz) == ZCM_EAGAIN) {
        std::this_thread::yield();
    }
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
    std::puts("Blocking flush, setQueueSize, pause/resume, and restart wakeup checks passed");
    return 0;
}

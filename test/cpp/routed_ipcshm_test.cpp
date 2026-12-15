#include "zcm/zcm.h"
#include "zcm/zcm-cpp.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>
#ifdef __linux__
#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#endif

static void require(bool ok, const char* msg)
{
    if (!ok) throw std::runtime_error(std::string("routed_ipcshm_test failed: ") + msg);
}

static bool ringExists(const std::string& ring, const char* suffix = "")
{
    struct stat st{};
    return stat(("/dev/shm/zcm/ipcshm/" + ring + suffix).c_str(), &st) == 0;
}

struct ScopedRing {
    std::string name;
    explicit ScopedRing(const std::string& prefix) : name(prefix + "_" + std::to_string(getpid())) { clean(); }
    ~ScopedRing() { clean(); }
    void clean() const
    {
        for (const char* s : {"", "_images", "_critical", "_actuation", "_diagnostics"}) {
            unlink(("/dev/shm/zcm/ipcshm/" + name + s).c_str());
        }
    }
    std::string url(const std::string& cfg, int mtu = 65536, int depth = 16) const
    {
        return "ipcshm://" + name + "?mtu=" + std::to_string(mtu) + "&depth=" +
               std::to_string(depth) + "&mlock=0&bus_config=" + cfg;
    }
};

static std::string writeConfig(const std::string& dir)
{
    std::string path = dir + "/test_buses.conf";
    std::ofstream(path)
        << "barrier_channel = logger_control_v1\n\n"
        << "[lane:images]\ninherit_primary = true\nqueue_size = 64\n"
        << "match_prefix = camera_\nmatch_prefix = gen_camera_obs_\n\n"
        << "[lane:critical]\ndefault = true\nmtu = 8192\ndepth = 256\nqueue_size = 512\n\n"
        << "[lane:actuation]\nmtu = 4096\ndepth = 512\nqueue_size = 512\nreliable_send = true\n"
        << "match_prefix = joint_command_raw_\nmatch_prefix = gripper_command_\nmatch_prefix = gen_gripper_cmd_\n\n"
        << "[lane:diagnostics]\nmtu = 8192\ndepth = 512\nqueue_size = 512\n"
        << "match_prefix = joint_spline_eval_\nmatch_prefix = arm_feedback_\nmatch_prefix = gripper_telemetry_\n"
        << "match_channel = demo_metrics\nmatch_channel = text_log\n";
    return path;
}

static void testConfigValidation(const std::string& dir, const std::string& good_cfg)
{
    auto expectFail = [](const std::string& url, const char* msg) {
        zcm_t* z = nullptr;
        char* err = nullptr;
        int rc = zcm_try_create(&z, url.c_str(), &err);
        require(rc != ZCM_EOK && !z && err != nullptr, msg);
        free(err);
    };

    expectFail("ipcshm://bad?mlock=0&bus_config=/nonexistent/path.conf", "missing bus_config must fail");

    std::string bad = dir + "/bad_depth.conf";
    std::ofstream(bad) << "[lane:critical]\ndefault = true\nmtu = 4096\ndepth = 100\n";
    expectFail("ipcshm://bad2?mlock=0&bus_config=" + bad, "non-power-of-2 depth must fail");

    std::string bad_q = dir + "/bad_q.conf";
    std::ofstream(bad_q) << "[lane:critical]\ndefault = true\nmtu = 4096\ndepth = 16\nqueue_size = 1\n";
    expectFail("ipcshm://bad3?mlock=0&bus_config=" + bad_q, "queue_size=1 must fail");

    std::string dup_ch = dir + "/dup_ch.conf";
    std::ofstream(dup_ch) << "[lane:a]\ndefault = true\nmtu = 4096\ndepth = 16\nmatch_channel = foo\n"
                          << "[lane:b]\nmtu = 4096\ndepth = 16\nmatch_channel = foo\n";
    expectFail("ipcshm://bad4?mlock=0&bus_config=" + dup_ch, "duplicate match_channel must fail");

    std::string dup_pfx = dir + "/dup_pfx.conf";
    std::ofstream(dup_pfx) << "[lane:a]\ndefault = true\nmtu = 4096\ndepth = 16\nmatch_prefix = bar_\n"
                           << "[lane:b]\nmtu = 4096\ndepth = 16\nmatch_prefix = bar_\n";
    expectFail("ipcshm://bad5?mlock=0&bus_config=" + dup_pfx, "duplicate match_prefix must fail");

    // Stale existing lane ring with wrong MTU must fail immediately at zcm_try_create().
    ScopedRing stale("zcm_routed_stale_geo");
    zcm_t* old_ring = zcm_create(("ipcshm://" + stale.name + "_critical?mtu=1024&depth=16&mlock=0").c_str());
    require(old_ring != nullptr, "create stale plain ring");
    zcm_destroy(old_ring);
    expectFail(stale.url(good_cfg), "stale lane ring size mismatch must fail at create");
}

static void testLegacyCompatibility()
{
    ScopedRing ring("zcm_legacy_test");
    std::string url = "ipcshm://" + ring.name + "?mtu=4096&depth=16&mlock=0";
    zcm_t* pub = zcm_create(url.c_str());
    zcm_t* sub_z = zcm_create(url.c_str());
    require(pub && pub->type == ZCM_BLOCKING && sub_z && sub_z->type == ZCM_BLOCKING,
            "plain ipcshm stays ZCM_BLOCKING");
    require(ringExists(ring.name) && !ringExists(ring.name, "_critical"), "plain ipcshm single file");

    // Base behavior: messages published between zcm_create() and first zcm_subscribe()
    // must still be delivered on plain ipcshm URLs.
    const uint8_t b = 42;
    for (int i = 0; i < 3; ++i) require(zcm_publish(pub, "plain_ch", &b, 1) == ZCM_EOK, "plain pub");
    zcm_flush(pub);
    std::atomic<int> got{0};
    zcm_sub_t* sub = zcm_subscribe(sub_z, "plain_ch",
        [](const zcm_recv_buf_t*, const char*, void* u) { static_cast<std::atomic<int>*>(u)->fetch_add(1); }, &got);
    require(sub != nullptr, "plain sub");
    zcm_start(sub_z);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (got.load() < 3 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    require(got.load() == 3, "plain ipcshm must preserve base pre-subscribe cursor behavior");
    zcm_unsubscribe(sub_z, sub);
    zcm_stop(sub_z); zcm_stop(pub);
    zcm_destroy(sub_z); zcm_destroy(pub);
}

static void testLazyOpenRoutingAndIsolation(const std::string& cfg)
{
    ScopedRing ring("zcm_routed_iso");
    std::string url = ring.url(cfg);
    zcm_t* pub = zcm_create(url.c_str());
    zcm_t* sub_z = zcm_create(url.c_str());
    require(pub && pub->type == ZCM_ROUTED && sub_z && sub_z->type == ZCM_ROUTED, "ZCM_ROUTED type");

    auto assertUnopened = [&](const char* msg) {
        for (const char* s : {"_images", "_critical", "_actuation", "_diagnostics"}) {
            require(!ringExists(ring.name, s), msg);
        }
    };
    assertUnopened("no rings exist before first use");

    // Match-nothing dummy regexes used by zcm-bridge / bridge launchers must open zero lanes.
    auto noop = [](const zcm_recv_buf_t*, const char*, void*) {};
    zcm_sub_t* d1 = zcm_subscribe(sub_z, "(a^)", noop, nullptr);
    zcm_sub_t* d2 = zcm_subscribe(sub_z, "(^$)", noop, nullptr);
    require(d1 && d2, "dummy regex subs");
    assertUnopened("dummy regexes must not open lanes");
    require(zcm_unsubscribe(sub_z, d1) == ZCM_EOK && zcm_unsubscribe(sub_z, d2) == ZCM_EOK, "unsub dummies");

    struct State {
        std::mutex mu;
        std::condition_variable cv;
        int count = 0;
        bool bad_ptr = false;
        zcm_t* expected = nullptr;
    } st;
    st.expected = sub_z;
    auto cb = [](const zcm_recv_buf_t* rbuf, const char*, void* usr) {
        State* s = static_cast<State*>(usr);
        std::lock_guard<std::mutex> lk(s->mu);
        if (rbuf->zcm != s->expected) s->bad_ptr = true;
        s->count++;
        s->cv.notify_all();
    };

    zcm_sub_t* s = zcm_try_subscribe(sub_z, "robot_state_left", cb, &st);
    require(s != nullptr, "subscribe robot_state_left");
    require(ringExists(ring.name, "_critical") && !ringExists(ring.name, "_images")
            && !ringExists(ring.name, "_actuation") && !ringExists(ring.name, "_diagnostics"),
            "only critical ring opened lazily");
    zcm_start(sub_z);

    uint8_t small[64];
    std::memset(small, 0x5A, sizeof(small));
    for (int i = 0; i < 3000; ++i) {
        // Actuation has reliable_send=true so every publish must succeed.
        for (const char* ch : {"joint_command_raw_left1", "gen_gripper_cmd_gripper_left"}) {
            require(zcm_publish(pub, ch, small, sizeof(small)) == ZCM_EOK, "reliable flood pub");
        }
        // Diagnostics is non-reliable; EAGAIN is expected if the sender thread lags on 1-2 CPUs.
        for (const char* ch : {"joint_spline_eval_left1", "arm_feedback_left", "gripper_telemetry_left"}) {
            int rc = zcm_publish(pub, ch, small, sizeof(small));
            require(rc == ZCM_EOK || rc == ZCM_EAGAIN, "diag flood pub");
        }
    }
    for (int i = 0; i < 50; ++i) {
        require(zcm_publish(pub, "robot_state_left", small, sizeof(small)) == ZCM_EOK, "critical pub");
    }
    zcm_flush(pub);

    {
        std::unique_lock<std::mutex> lk(st.mu);
        require(st.cv.wait_for(lk, std::chrono::seconds(5), [&]() { return st.count >= 50; })
                && st.count == 50 && !st.bad_ptr, "50 critical msgs with parent rbuf->zcm");
    }
    uint64_t drops = 999;
    require(zcm_query_drops(sub_z, &drops) == ZCM_EOK && drops == 0, "zero drops on critical lane");
    require(!ringExists(ring.name, "_images"), "images ring never opened");

    while (zcm_try_unsubscribe(sub_z, s) == ZCM_EAGAIN) std::this_thread::yield();
    while (zcm_try_stop(sub_z) == ZCM_EAGAIN) std::this_thread::yield();
    while (zcm_try_stop(pub) == ZCM_EAGAIN) std::this_thread::yield();
    zcm_destroy(sub_z);
    zcm_destroy(pub);
}

static void testBarrierFencingAcrossAllLanes(const std::string& cfg)
{
    ScopedRing ring("zcm_routed_barrier");
    std::string url = ring.url(cfg, 65536, 32);
    zcm_t* logger = zcm_create(url.c_str());
    zcm_t* pub = zcm_create(url.c_str());
    require(logger && pub, "create barrier handles");

    struct LogState {
        std::mutex mu;
        std::condition_variable cv;
        int img = 0, crit = 0, act = 0, diag = 0, barriers = 0;
        bool pre_complete = false;
    } st;
    auto cb = [](const zcm_recv_buf_t*, const char* ch, void* usr) {
        LogState* s = static_cast<LogState*>(usr);
        std::lock_guard<std::mutex> lk(s->mu);
        if (std::strcmp(ch, "camera_jpg_left") == 0) s->img++;
        else if (std::strcmp(ch, "robot_state_left") == 0) s->crit++;
        else if (std::strcmp(ch, "joint_command_raw_left1") == 0) s->act++;
        else if (std::strcmp(ch, "demo_metrics") == 0) s->diag++;
        else if (std::strcmp(ch, "logger_control_v1") == 0) {
            s->barriers++;
            if (s->img == 20 && s->crit == 20 && s->act == 20 && s->diag == 20) s->pre_complete = true;
            s->cv.notify_all();
        }
    };

    zcm_sub_t* sub = zcm_subscribe(logger, "^(?!camera_raw).*$", cb, &st);
    require(sub != nullptr, "regex subscribe");
    zcm_start(logger);

    const uint8_t payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    for (int i = 0; i < 20; ++i) {
        for (const char* ch : {"camera_jpg_left", "robot_state_left", "joint_command_raw_left1", "demo_metrics"}) {
            require(zcm_publish(pub, ch, payload, sizeof(payload)) == ZCM_EOK, "pre-barrier pub");
        }
    }
    const char* marker = "LGCP_CYCLE_SEQ_1";
    require(zcm_publish(pub, "logger_control_v1", reinterpret_cast<const uint8_t*>(marker), std::strlen(marker)) == ZCM_EOK,
            "barrier pub");
    zcm_flush(pub);

    {
        std::unique_lock<std::mutex> lk(st.mu);
        require(st.cv.wait_for(lk, std::chrono::seconds(5), [&]() { return st.barriers >= 1; })
                && st.pre_complete, "all 4 lanes must arrive before barrier");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
        std::lock_guard<std::mutex> lk(st.mu);
        require(st.barriers == 1, "barrier delivered exactly once");
    }
    require(zcm_unsubscribe(logger, sub) == ZCM_EOK, "unsub");
    zcm_stop(logger); zcm_stop(pub);
    zcm_destroy(logger); zcm_destroy(pub);
}

static void testConcurrentLazyCreateRace(const std::string& cfg)
{
    ScopedRing ring("zcm_routed_race");
    std::string url = ring.url(cfg);
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&]() {
            zcm_t* z = zcm_create(url.c_str());
            if (!z) { failures++; return; }
            const uint8_t b = 1;
            if (zcm_publish(z, "robot_state_left", &b, 1) != ZCM_EOK) failures++;
            if (zcm_publish(z, "joint_command_raw_left1", &b, 1) != ZCM_EOK) failures++;
            zcm_flush(z); zcm_stop(z); zcm_destroy(z);
        });
    }
    for (std::thread& th : threads) th.join();
    require(failures.load() == 0, "concurrent lazy lane opens must not race");
}

static void testNoStaleDropsOnPublishBeforeSubscribe(const std::string& cfg)
{
    ScopedRing ring("zcm_routed_stale");
    std::string url = ring.url(cfg);
    zcm_t* peer = zcm_create(url.c_str());
    zcm_t* node = zcm_create(url.c_str());
    require(peer && node, "create handles");
    zcm_start(node);

    const uint8_t b = 1;
    require(zcm_publish(node, "demo_script_startup", &b, 1) == ZCM_EOK, "pre-sub pub");
    zcm_flush(node);
    for (int i = 0; i < 400; ++i) require(zcm_publish(peer, "robot_state_left", &b, 1) == ZCM_EOK, "flood");
    zcm_flush(peer);

    std::atomic<int> got{0};
    zcm_sub_t* sub = zcm_subscribe(node, "robot_state_left",
        [](const zcm_recv_buf_t*, const char*, void* u) { static_cast<std::atomic<int>*>(u)->fetch_add(1); }, &got);
    require(sub != nullptr, "late subscribe");
    for (int i = 0; i < 10; ++i) require(zcm_publish(peer, "robot_state_left", &b, 1) == ZCM_EOK, "post-sub pub");
    zcm_flush(peer);

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (got.load() < 10 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    uint64_t drops = 999;
    require(got.load() == 10 && zcm_query_drops(node, &drops) == ZCM_EOK && drops == 0,
            "pre-subscription traffic must not count as drops");
    zcm_unsubscribe(node, sub);
    zcm_stop(node); zcm_stop(peer);
    zcm_destroy(node); zcm_destroy(peer);
}

#ifdef __linux__
static std::vector<std::pair<pid_t, cpu_set_t>> findZcmThreads(const char* name_prefix, bool wait_for_one)
{
    for (int attempt = 0; attempt < (wait_for_one ? 200 : 1); ++attempt) {
        std::vector<std::pair<pid_t, cpu_set_t>> found;
        DIR* dir = opendir("/proc/self/task");
        require(dir != nullptr, "opendir /proc/self/task");
        while (struct dirent* ent = readdir(dir)) {
            if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
            std::string name;
            std::getline(std::ifstream(std::string("/proc/self/task/") + ent->d_name + "/comm"), name);
            if (name.rfind(name_prefix, 0) == 0) {
                pid_t tid = static_cast<pid_t>(std::stoi(ent->d_name));
                cpu_set_t aff{};
                if (sched_getaffinity(tid, sizeof(aff), &aff) == 0) found.emplace_back(tid, aff);
            }
        }
        closedir(dir);
        if (!wait_for_one || !found.empty()) return found;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return {};
}

static void testLazySenderInheritsStartAffinity(const std::string& cfg)
{
    cpu_set_t original{};
    require(pthread_getaffinity_np(pthread_self(), sizeof(original), &original) == 0, "getaffinity");
    std::vector<int> cpus;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) if (CPU_ISSET(cpu, &original)) cpus.push_back(cpu);
    if (cpus.size() < 2) return;
    int control_cpu = cpus.front(), worker_cpu = cpus.back();

    cpu_set_t control_mask{}, worker_mask{};
    CPU_ZERO(&control_mask); CPU_SET(control_cpu, &control_mask);
    CPU_ZERO(&worker_mask); CPU_SET(worker_cpu, &worker_mask);

    ScopedRing ring("zcm_routed_aff");
    std::string url = ring.url(cfg);
    const uint8_t b = 7;

    // Case 1: start() inside ScopedThreadAffinity(worker_cpu), lazy publish from control_cpu.
    require(pthread_setaffinity_np(pthread_self(), sizeof(control_mask), &control_mask) == 0, "set control");
    zcm_t* z = zcm_create(url.c_str());
    require(pthread_setaffinity_np(pthread_self(), sizeof(worker_mask), &worker_mask) == 0, "set worker");
    zcm_start(z);
    require(pthread_setaffinity_np(pthread_self(), sizeof(control_mask), &control_mask) == 0, "restore control");
    require(zcm_publish(z, "joint_command_raw_left1", &b, 1) == ZCM_EOK, "lazy pub");
    zcm_flush(z);

    cpu_set_t cur{};
    require(pthread_getaffinity_np(pthread_self(), sizeof(cur), &cur) == 0
            && CPU_COUNT(&cur) == 1 && CPU_ISSET(control_cpu, &cur), "caller stayed on control_cpu");
    auto senders = findZcmThreads("ZeroCM_sender", true);
    require(senders.size() == 1 && CPU_COUNT(&senders[0].second) == 1 && CPU_ISSET(worker_cpu, &senders[0].second),
            "lazy ZeroCM_sender inherits zcm_start() affinity");
    zcm_stop(z); zcm_destroy(z);

    // Case 2: start() with wide mask, then caller narrows to worker_cpu before lazy publish.
    require(pthread_setaffinity_np(pthread_self(), sizeof(original), &original) == 0, "restore original");
    zcm_t* z2 = zcm_create(url.c_str());
    zcm_start(z2);
    require(pthread_setaffinity_np(pthread_self(), sizeof(worker_mask), &worker_mask) == 0, "narrow");
    require(zcm_publish(z2, "joint_command_raw_left1", &b, 1) == ZCM_EOK, "case 2 pub");
    zcm_flush(z2);
    senders = findZcmThreads("ZeroCM_sender", true);
    require(senders.size() == 1 && CPU_COUNT(&senders[0].second) == 1 && CPU_ISSET(worker_cpu, &senders[0].second),
            "narrowed caller must not widen ZeroCM_sender");
    zcm_stop(z2); zcm_destroy(z2);
    require(pthread_setaffinity_np(pthread_self(), sizeof(original), &original) == 0, "restore original");
}
#endif

static void testPreopenLaneInStart(const std::string& dir)
{
    std::string cfg = dir + "/preopen.conf";
    std::ofstream(cfg)
        << "[lane:images]\ninherit_primary = true\nmatch_prefix = camera_\n\n"
        << "[lane:critical]\ndefault = true\nmtu = 4096\ndepth = 32\n\n"
        << "[lane:actuation]\nmtu = 4096\ndepth = 32\npreopen = true\nmatch_prefix = joint_command_raw_\n";

    ScopedRing ring("zcm_routed_preopen");
    std::string url = ring.url(cfg);

    // Publish-only helper (no zcm_start) must not open preopen lane.
    zcm_t* pub_only = zcm_create(url.c_str());
    const uint8_t b = 9;
    require(pub_only && !ringExists(ring.name, "_actuation"), "create must not preopen");
    require(zcm_publish(pub_only, "text_log", &b, 1) == ZCM_EOK, "pub_only critical");
    zcm_flush(pub_only);
    require(!ringExists(ring.name, "_actuation"), "publish-only must not open preopen lane");
    zcm_stop(pub_only); zcm_destroy(pub_only);

    // zcm_start() preopens actuation without spawning any new threads or touching images.
#ifdef __linux__
    auto before = findZcmThreads("ZeroCM_", false);
#endif
    zcm_t* ctrl = zcm_create(url.c_str());
    zcm_start(ctrl);
    require(ringExists(ring.name, "_actuation") && !ringExists(ring.name, "_images"),
            "zcm_start preopens only preopen lanes");
#ifdef __linux__
    auto after = findZcmThreads("ZeroCM_", false);
    for (const auto& entry : after) {
        bool existed = false;
        for (const auto& prev : before) if (prev.first == entry.first) existed = true;
        require(existed, "preopen must not spawn new ZeroCM threads");
    }
#endif
    zcm_stop(ctrl); zcm_destroy(ctrl);
}

static void testHandleAndRunAcrossLanes(const std::string& cfg)
{
    ScopedRing ring("zcm_routed_handle");
    std::string url = ring.url(cfg, 65536, 32);
    zcm_t* rx = zcm_create(url.c_str());
    zcm_t* tx = zcm_create(url.c_str());
    require(rx && tx, "create handle test endpoints");

    struct HState {
        std::thread::id caller_tid;
        std::atomic<int> crit{0}, act{0}, diag{0};
        std::atomic<bool> wrong_thread{false};
    } st;
    auto cb = [](const zcm_recv_buf_t*, const char* ch, void* usr) {
        HState* s = static_cast<HState*>(usr);
        if (std::this_thread::get_id() != s->caller_tid) s->wrong_thread.store(true);
        if (std::strcmp(ch, "robot_state_left") == 0) s->crit++;
        else if (std::strcmp(ch, "joint_command_raw_left1") == 0) s->act++;
        else if (std::strcmp(ch, "demo_metrics") == 0) s->diag++;
    };
    zcm_sub_t* s1 = zcm_subscribe(rx, "robot_state_left", cb, &st);
    zcm_sub_t* s2 = zcm_subscribe(rx, "joint_command_raw_left1", cb, &st);
    zcm_sub_t* s3 = zcm_subscribe(rx, "demo_metrics", cb, &st);
    require(s1 && s2 && s3, "3-lane subscribe for handle/run");

    // 1. Multi-lane zcm_handle() dispatches on caller thread across all 3 lanes.
    st.caller_tid = std::this_thread::get_id();
    require(zcm_handle_nonblock(rx) == ZCM_EAGAIN, "prime recv threads");
    const uint8_t b = 3;
    for (int i = 0; i < 5; ++i) {
        require(zcm_publish(tx, "robot_state_left", &b, 1) == ZCM_EOK, "h pub crit");
        require(zcm_publish(tx, "joint_command_raw_left1", &b, 1) == ZCM_EOK, "h pub act");
        require(zcm_publish(tx, "demo_metrics", &b, 1) == ZCM_EOK, "h pub diag");
    }
    zcm_flush(tx);
    for (int i = 0; i < 15; ++i) require(zcm_handle(rx) == ZCM_EOK, "zcm_handle across 3 lanes");
    require(st.crit == 5 && st.act == 5 && st.diag == 5 && !st.wrong_thread,
            "zcm_handle delivered all 15 msgs on calling thread");

    // 2. Multi-lane zcm_run() dispatches on runner thread and exits cleanly on zcm_stop().
    std::thread runner([&]() {
        st.caller_tid = std::this_thread::get_id();
        zcm_run(rx);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    for (int i = 0; i < 5; ++i) {
        require(zcm_publish(tx, "robot_state_left", &b, 1) == ZCM_EOK, "r pub crit");
        require(zcm_publish(tx, "joint_command_raw_left1", &b, 1) == ZCM_EOK, "r pub act");
        require(zcm_publish(tx, "demo_metrics", &b, 1) == ZCM_EOK, "r pub diag");
    }
    zcm_flush(tx);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while ((st.crit < 10 || st.act < 10 || st.diag < 10) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    zcm_stop(rx);
    runner.join();
    require(st.crit == 10 && st.act == 10 && st.diag == 10 && !st.wrong_thread,
            "zcm_run delivered all 15 msgs on calling thread");

    zcm_unsubscribe(rx, s1); zcm_unsubscribe(rx, s2); zcm_unsubscribe(rx, s3);
    zcm_stop(tx);
    zcm_destroy(rx); zcm_destroy(tx);
}

static void testCallbackPublishDuringBlockingSubscribeAndMultiLaneTryFlush(const std::string& cfg)
{
    ScopedRing ring("zcm_routed_reent");
    std::string url = ring.url(cfg, 65536, 32);
    zcm_t* node = zcm_create(url.c_str());
    zcm_t* peer = zcm_create(url.c_str());
    require(node && peer, "create reentrancy endpoints");

    struct RState {
        zcm_t* node = nullptr;
        std::atomic<int> calls{0};
        std::atomic<bool> saw_error{false};
    } st;
    st.node = node;

    auto cb = [](const zcm_recv_buf_t*, const char*, void* usr) {
        RState* s = static_cast<RState*>(usr);
        const uint8_t b = 1;
        // First publish to actuation lane + query_drops from inside a critical-lane callback.
        if (zcm_publish(s->node, "joint_command_raw_left1", &b, 1) != ZCM_EOK) s->saw_error = true;
        uint64_t drops = 0;
        if (zcm_query_drops(s->node, &drops) != ZCM_EOK) s->saw_error = true;
        s->calls++;
    };
    zcm_sub_t* s1 = zcm_subscribe(node, "robot_state_left", cb, &st);
    require(s1 != nullptr, "sub1");
    zcm_start(node);

    // Continuously fire critical messages while concurrently adding blocking subscriptions
    // on the same lane + two additional lanes (must never deadlock on lanes_mutex).
    std::atomic<bool> done{false};
    std::thread sender([&]() {
        const uint8_t b = 2;
        while (!done.load()) {
            zcm_publish(peer, "robot_state_left", &b, 1);
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    });
    auto noop = [](const zcm_recv_buf_t*, const char*, void*) {};
    zcm_sub_t* s2 = zcm_subscribe(node, "robot_state_right", noop, nullptr);
    zcm_sub_t* s3 = zcm_subscribe(node, "joint_command_raw_left1", noop, nullptr);
    zcm_sub_t* s4 = zcm_subscribe(node, "demo_metrics", noop, nullptr);
    require(s2 && s3 && s4, "concurrent blocking subscribes succeeded without deadlock");

    // Multi-lane zcm_try_flush across 3 active receiving lanes must converge quickly.
    int tries = 0;
    while (zcm_try_flush(node) != ZCM_EOK) {
        require(++tries < 100000, "3-lane zcm_try_flush must converge");
        std::this_thread::yield();
    }
    done = true;
    sender.join();
    require(st.calls > 0 && !st.saw_error, "callback publish + query_drops succeeded");

    zcm_unsubscribe(node, s1); zcm_unsubscribe(node, s2);
    zcm_unsubscribe(node, s3); zcm_unsubscribe(node, s4);
    zcm_stop(node); zcm_stop(peer);
    zcm_destroy(node); zcm_destroy(peer);
}

static void testRoutedFlushWakeupAndStopDrain(const std::string& dir)
{
    std::string cfg = dir + "/preopen_flush.conf";
    std::ofstream(cfg)
        << "[lane:images]\ninherit_primary = true\nqueue_size = 64\npreopen = true\n"
        << "match_prefix = camera_\n\n"
        << "[lane:critical]\ndefault = true\nmtu = 8192\ndepth = 256\nqueue_size = 512\npreopen = true\n\n"
        << "[lane:actuation]\nmtu = 4096\ndepth = 512\nqueue_size = 512\nreliable_send = true\npreopen = true\n"
        << "match_prefix = gripper_command_\n\n"
        << "[lane:diagnostics]\nmtu = 8192\ndepth = 512\nqueue_size = 512\npreopen = true\n"
        << "match_prefix = gripper_telemetry_\n";

    ScopedRing ring("routed_flush_wakeup");
    std::string url = ring.url(cfg);
    zcm_t* rx = zcm_create(url.c_str());
    zcm_t* tx = zcm_create(url.c_str());
    require(rx && tx, "routed flush wakeup create");

    struct State {
        std::mutex mu;
        std::condition_variable cv;
        int crit = 0;
        int diag = 0;
        int tx_robot_state = 0;
        int tx_cmd = 0;
    } st;

    auto on_crit = [](const zcm_recv_buf_t*, const char*, void* u) {
        auto* s = static_cast<State*>(u);
        { std::lock_guard<std::mutex> lk(s->mu); ++s->crit; }
        s->cv.notify_all();
    };
    auto on_diag = [](const zcm_recv_buf_t*, const char*, void* u) {
        auto* s = static_cast<State*>(u);
        { std::lock_guard<std::mutex> lk(s->mu); ++s->diag; }
        s->cv.notify_all();
    };
    auto on_tx_robot_state = [](const zcm_recv_buf_t*, const char*, void* u) {
        auto* s = static_cast<State*>(u);
        { std::lock_guard<std::mutex> lk(s->mu); ++s->tx_robot_state; }
        s->cv.notify_all();
    };
    auto on_tx_cmd = [](const zcm_recv_buf_t*, const char*, void* u) {
        auto* s = static_cast<State*>(u);
        { std::lock_guard<std::mutex> lk(s->mu); ++s->tx_cmd; }
        s->cv.notify_all();
    };

    zcm_sub_t* sc = zcm_subscribe(rx, "gripper_state_right", on_crit, &st);
    zcm_sub_t* sd = zcm_subscribe(rx, "gripper_telemetry_right", on_diag, &st);
    // Mirror production gripper_driver_dynamixel: tx also subscribes on critical
    // (robot_state_right) and actuation (gripper_command_right) while publishing
    // on critical and publish-only diagnostics.
    zcm_sub_t* str = zcm_subscribe(tx, "robot_state_right", on_tx_robot_state, &st);
    zcm_sub_t* stc = zcm_subscribe(tx, "gripper_command_right", on_tx_cmd, &st);
    require(sc && sd && str && stc, "routed flush wakeup subscribe");
    zcm_start(rx);
    zcm_start(tx);

    const uint8_t b = 7;
    int expected_crit = 0;
    int expected_diag = 0;
    int expected_rs = 0;
    int expected_cmd = 0;
    for (int i = 0; i < 400; ++i) {
        require(zcm_publish(tx, "gripper_connection_status_right", &b, 1) == ZCM_EOK, "pub conn");
        zcm_flush(tx);
        require(zcm_publish(tx, "gripper_state_right", &b, 1) == ZCM_EOK, "pub state");
        require(zcm_publish(tx, "gripper_telemetry_right", &b, 1) == ZCM_EOK, "pub telem");
        require(zcm_publish(rx, "robot_state_right", &b, 1) == ZCM_EOK, "pub robot_state");
        require(zcm_publish(rx, "gripper_command_right", &b, 1) == ZCM_EOK, "pub cmd");
        ++expected_crit;
        ++expected_diag;
        ++expected_rs;
        ++expected_cmd;
        std::unique_lock<std::mutex> lk(st.mu);
        require(st.cv.wait_for(lk, std::chrono::milliseconds(500), [&] {
                    return st.crit >= expected_crit && st.diag >= expected_diag &&
                           st.tx_robot_state >= expected_rs && st.tx_cmd >= expected_cmd;
                }),
                "sender or handler thread stayed parked after routed zcm_flush");
    }

    // Verify zcm_flush() after zcm_stop() still drains paused messages on both a
    // receiving+publishing lane (critical) and a publish-only lane (diagnostics,
    // exercising has_published).
    zcm_pause(tx);
    require(zcm_publish(tx, "gripper_state_right", &b, 1) == ZCM_EOK, "pub paused crit before stop");
    require(zcm_publish(tx, "gripper_telemetry_right", &b, 1) == ZCM_EOK, "pub paused diag before stop");
    ++expected_crit;
    ++expected_diag;
    zcm_stop(tx);
    zcm_flush(tx);
    {
        std::unique_lock<std::mutex> lk(st.mu);
        require(st.cv.wait_for(lk, std::chrono::milliseconds(500),
                               [&] { return st.crit >= expected_crit && st.diag >= expected_diag; }),
                "routed zcm_flush after zcm_stop did not drain both critical and publish-only lanes");
    }

    zcm_unsubscribe(tx, str); zcm_unsubscribe(tx, stc);
    zcm_unsubscribe(rx, sc); zcm_unsubscribe(rx, sd);
    zcm_stop(rx);
    zcm_destroy(tx); zcm_destroy(rx);
}

static void testRoutedHandleWakeupDuringFlushAndResize(const std::string& cfg)
{
    ScopedRing ring("routed_handle_flush");
    std::string url = ring.url(cfg);
    zcm_t* rx = zcm_create(url.c_str());
    zcm_t* tx = zcm_create(url.c_str());
    require(rx && tx, "routed handle flush create");

    struct HandleState {
        std::mutex mu;
        std::condition_variable cv;
        std::thread::id handler_tid;
        int total = 0;
        int on_handler_thread = 0;
    } st;
    auto on_msg = [](const zcm_recv_buf_t*, const char*, void* u) {
        auto* s = static_cast<HandleState*>(u);
        {
            std::lock_guard<std::mutex> lk(s->mu);
            ++s->total;
            if (std::this_thread::get_id() == s->handler_tid) ++s->on_handler_thread;
        }
        s->cv.notify_all();
    };
    zcm_sub_t* sub = zcm_subscribe(rx, "robot_state_left", on_msg, &st);
    require(sub != nullptr, "routed handle flush sub");

    // Enter RECV_MODE_HANDLE via handle_nonblock, then pump zcm_handle() on a thread
    // while another thread repeatedly calls zcm_flush() and zcm_set_queue_size().
    require(zcm_handle_nonblock(rx) == ZCM_EAGAIN, "enter handle mode");

    // Keep total publications strictly below the critical ring depth (256) so
    // IPCSHM cannot overwrite unread messages even under heavy scheduling jitter.
    constexpr int kStressCount = 150;
    constexpr int kSentinelCount = 20;
    std::atomic<bool> handler_ready{false};
    std::atomic<bool> stop_contender{false};
    std::thread handler([&]() {
        {
            std::lock_guard<std::mutex> lk(st.mu);
            st.handler_tid = std::this_thread::get_id();
        }
        handler_ready.store(true, std::memory_order_release);
        while (true) {
            if (zcm_handle(rx) == ZCM_EAGAIN) break;
        }
    });
    while (!handler_ready.load(std::memory_order_acquire)) std::this_thread::yield();

    std::thread contender([&]() {
        int i = 0;
        while (!stop_contender.load(std::memory_order_acquire)) {
            zcm_flush(rx);
            zcm_set_queue_size(rx, (i++ % 2 == 0) ? 512 : 600);
        }
    });

    const uint8_t b = 3;
    for (int i = 0; i < kStressCount; ++i) {
        require(zcm_publish(tx, "robot_state_left", &b, 1) == ZCM_EOK, "pub handle stress");
        if (i % 10 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    zcm_flush(tx);

    // Stop the contender so NO further zcm_flush(rx) calls can mask a parked zcm_handle().
    stop_contender.store(true, std::memory_order_release);
    contender.join();

    // First verify any remaining messages from the stress burst drain via zcm_handle() alone.
    {
        std::unique_lock<std::mutex> lk(st.mu);
        if (!st.cv.wait_for(lk, std::chrono::seconds(2),
                            [&] { return st.total >= kStressCount; })) {
            lk.unlock();
            zcm_stop(rx);
            handler.join();
            require(false, "routed zcm_handle() stayed parked with queued stress messages");
        }
    }

    // Now publish a fresh sentinel batch with no contender running and verify every
    // single sentinel message is delivered strictly on the handler thread.
    int handler_before = 0;
    {
        std::lock_guard<std::mutex> lk(st.mu);
        handler_before = st.on_handler_thread;
    }
    for (int i = 0; i < kSentinelCount; ++i) {
        require(zcm_publish(tx, "robot_state_left", &b, 1) == ZCM_EOK, "pub handle sentinel");
    }
    zcm_flush(tx);

    {
        std::unique_lock<std::mutex> lk(st.mu);
        if (!st.cv.wait_for(lk, std::chrono::seconds(2), [&] {
                return st.total >= kStressCount + kSentinelCount &&
                       st.on_handler_thread >= handler_before + kSentinelCount;
            })) {
            lk.unlock();
            zcm_stop(rx);
            handler.join();
            require(false, "routed zcm_handle() did not wake to deliver sentinel batch");
        }
    }

    zcm_stop(rx);
    handler.join();

    zcm_unsubscribe(rx, sub);
    zcm_stop(tx);
    zcm_destroy(tx); zcm_destroy(rx);
}

int main()
{
    char tmpl[] = "/tmp/zcm-routed-test-XXXXXX";
    char* dir = mkdtemp(tmpl);
    require(dir != nullptr, "mkdtemp");
    std::string cfg = writeConfig(dir);

    testConfigValidation(dir, cfg);
    testLegacyCompatibility();
    testLazyOpenRoutingAndIsolation(cfg);
    testBarrierFencingAcrossAllLanes(cfg);
    testConcurrentLazyCreateRace(cfg);
    testNoStaleDropsOnPublishBeforeSubscribe(cfg);
    testPreopenLaneInStart(dir);
    testHandleAndRunAcrossLanes(cfg);
    testCallbackPublishDuringBlockingSubscribeAndMultiLaneTryFlush(cfg);
    testRoutedFlushWakeupAndStopDrain(dir);
    testRoutedHandleWakeupDuringFlushAndResize(cfg);
#ifdef __linux__
    testLazySenderInheritsStartAffinity(cfg);
#endif
    std::cout << "ALL routed_ipcshm_test CHECKS PASSED!\n";
    return 0;
}

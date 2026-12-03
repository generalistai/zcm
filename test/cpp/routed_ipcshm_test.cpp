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

static void testConfigValidation(const std::string& dir)
{
    zcm_t* z = nullptr;
    char* err = nullptr;
    require(zcm_try_create(&z, "ipcshm://bad?mlock=0&bus_config=/nonexistent/path.conf", &err) != ZCM_EOK
            && !z && err != nullptr, "missing bus_config must fail");
    free(err);

    std::string bad = dir + "/bad_depth.conf";
    std::ofstream(bad) << "[lane:critical]\ndefault = true\nmtu = 4096\ndepth = 100\n";
    err = nullptr;
    require(zcm_try_create(&z, ("ipcshm://bad2?mlock=0&bus_config=" + bad).c_str(), &err) != ZCM_EOK
            && !z && err != nullptr, "non-power-of-2 depth must fail");
    free(err);
}

static void testLegacyCompatibility()
{
    ScopedRing ring("zcm_legacy_test");
    zcm_t* pub = zcm_create(("ipcshm://" + ring.name + "?mtu=4096&depth=16&mlock=0").c_str());
    require(pub && pub->type == ZCM_BLOCKING, "plain ipcshm stays ZCM_BLOCKING");
    require(ringExists(ring.name) && !ringExists(ring.name, "_critical"), "plain ipcshm single file");
    zcm_destroy(pub);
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
        for (const char* ch : {"joint_command_raw_left1", "gen_gripper_cmd_gripper_left",
                               "joint_spline_eval_left1", "arm_feedback_left", "gripper_telemetry_left"}) {
            require(zcm_publish(pub, ch, small, sizeof(small)) == ZCM_EOK, "flood pub");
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
static std::vector<cpu_set_t> findZcmThreads(const char* name_prefix, bool wait_for_one)
{
    for (int attempt = 0; attempt < (wait_for_one ? 200 : 1); ++attempt) {
        std::vector<cpu_set_t> found;
        DIR* dir = opendir("/proc/self/task");
        require(dir != nullptr, "opendir /proc/self/task");
        while (struct dirent* ent = readdir(dir)) {
            if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
            std::string name;
            std::getline(std::ifstream(std::string("/proc/self/task/") + ent->d_name + "/comm"), name);
            if (name.rfind(name_prefix, 0) == 0) {
                cpu_set_t aff{};
                require(sched_getaffinity(std::stoi(ent->d_name), sizeof(aff), &aff) == 0, "sched_getaffinity");
                found.push_back(aff);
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
    require(senders.size() == 1 && CPU_COUNT(&senders[0]) == 1 && CPU_ISSET(worker_cpu, &senders[0]),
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
    require(senders.size() == 1 && CPU_COUNT(&senders[0]) == 1 && CPU_ISSET(worker_cpu, &senders[0]),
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

    // zcm_start() preopens actuation without spawning threads or touching images.
    zcm_t* ctrl = zcm_create(url.c_str());
    zcm_start(ctrl);
    require(ringExists(ring.name, "_actuation") && !ringExists(ring.name, "_images"),
            "zcm_start preopens only preopen lanes");
#ifdef __linux__
    require(findZcmThreads("ZeroCM_", false).empty(), "preopen spawns zero ZeroCM threads");
#endif
    zcm_stop(ctrl); zcm_destroy(ctrl);
}

int main()
{
    char tmpl[] = "/tmp/zcm-routed-test-XXXXXX";
    char* dir = mkdtemp(tmpl);
    require(dir != nullptr, "mkdtemp");
    std::string cfg = writeConfig(dir);

    testConfigValidation(dir);
    testLegacyCompatibility();
    testLazyOpenRoutingAndIsolation(cfg);
    testBarrierFencingAcrossAllLanes(cfg);
    testConcurrentLazyCreateRace(cfg);
    testNoStaleDropsOnPublishBeforeSubscribe(cfg);
    testPreopenLaneInStart(dir);
#ifdef __linux__
    testLazySenderInheritsStartAffinity(cfg);
#endif
    std::cout << "ALL routed_ipcshm_test CHECKS PASSED!\n";
    return 0;
}

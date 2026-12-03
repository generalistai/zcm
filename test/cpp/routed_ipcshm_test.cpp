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

static bool fileExists(const std::string& path)
{
    struct stat st{};
    return stat(path.c_str(), &st) == 0;
}

static void unlinkRing(const std::string& ring)
{
    const char* suffixes[] = {"", "_images", "_critical", "_actuation", "_diagnostics"};
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); ++i) {
        std::string p = "/dev/shm/zcm/ipcshm/" + ring + suffixes[i];
        unlink(p.c_str());
    }
}

static std::string writeConfig(const std::string& dir)
{
    std::string path = dir + "/test_buses.conf";
    std::ofstream out(path.c_str());
    out << "barrier_channel = logger_control_v1\n\n"
        << "[lane:images]\n"
        << "inherit_primary = true\n"
        << "queue_size = 64\n"
        << "match_prefix = camera_\n"
        << "match_prefix = gen_camera_obs_\n\n"
        << "[lane:critical]\n"
        << "default = true\n"
        << "mtu = 8192\n"
        << "depth = 256\n"
        << "queue_size = 512\n\n"
        << "[lane:actuation]\n"
        << "mtu = 4096\n"
        << "depth = 512\n"
        << "queue_size = 512\n"
        << "reliable_send = true\n"
        << "match_prefix = joint_command_raw_\n"
        << "match_prefix = gripper_command_\n"
        << "match_prefix = gen_gripper_cmd_\n\n"
        << "[lane:diagnostics]\n"
        << "mtu = 8192\n"
        << "depth = 512\n"
        << "queue_size = 512\n"
        << "match_prefix = joint_spline_eval_\n"
        << "match_prefix = arm_feedback_\n"
        << "match_prefix = gripper_telemetry_\n"
        << "match_channel = demo_metrics\n"
        << "match_channel = text_log\n";
    out.close();
    return path;
}

static void testConfigValidation(const std::string& dir)
{
    // Missing file
    zcm_t* z = nullptr;
    char* err = nullptr;
    int rc = zcm_try_create(&z, "ipcshm://bad?mlock=0&bus_config=/nonexistent/path.conf", &err);
    require(rc != ZCM_EOK && !z && err != nullptr, "missing bus_config must fail with error");
    free(err);

    // Non-power-of-2 depth
    std::string bad_depth = dir + "/bad_depth.conf";
    {
        std::ofstream out(bad_depth.c_str());
        out << "[lane:critical]\ndefault = true\nmtu = 4096\ndepth = 100\n";
    }
    err = nullptr;
    std::string url = "ipcshm://bad2?mlock=0&bus_config=" + bad_depth;
    rc = zcm_try_create(&z, url.c_str(), &err);
    require(rc != ZCM_EOK && !z && err != nullptr, "non-power-of-2 depth must fail");
    free(err);
}

static void testLegacyCompatibility()
{
    std::string ring = "zcm_legacy_test_" + std::to_string(getpid());
    unlinkRing(ring);
    std::string url = "ipcshm://" + ring + "?mtu=4096&depth=16&mlock=0";
    zcm_t* pub = zcm_create(url.c_str());
    require(pub != nullptr && pub->type == ZCM_BLOCKING, "plain ipcshm must stay ZCM_BLOCKING");
    require(fileExists("/dev/shm/zcm/ipcshm/" + ring), "plain ipcshm file must exist");
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_critical"), "no companion rings for plain ipcshm");
    zcm_destroy(pub);
    unlinkRing(ring);
}

static void testLazyOpenRoutingAndIsolation(const std::string& cfg_path)
{
    std::string ring = "zcm_routed_iso_" + std::to_string(getpid());
    unlinkRing(ring);
    std::string url = "ipcshm://" + ring + "?mtu=65536&depth=16&mlock=0&bus_config=" + cfg_path;

    zcm_t* pub = zcm_create(url.c_str());
    zcm_t* crit_sub = zcm_create(url.c_str());
    require(pub != nullptr && pub->type == ZCM_ROUTED, "routed pub type");
    require(crit_sub != nullptr && crit_sub->type == ZCM_ROUTED, "routed sub type");

    // Lazy creation: no SHM rings exist until publish/subscribe!
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_images"), "images ring should not exist before use");
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_critical"), "critical ring should not exist before use");
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_actuation"), "actuation ring should not exist before use");
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_diagnostics"), "diagnostics ring should not exist before use");

    // Match-nothing dummy regexes used by zcm-bridge / bridge launchers must open zero lanes.
    auto noop_cb = [](const zcm_recv_buf_t*, const char*, void*) {};
    zcm_sub_t* dummy1 = zcm_subscribe(crit_sub, "(a^)", noop_cb, nullptr);
    zcm_sub_t* dummy2 = zcm_subscribe(crit_sub, "(^$)", noop_cb, nullptr);
    require(dummy1 != nullptr && dummy2 != nullptr, "match-nothing dummy subs");
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_images"), "dummy regex must not open images");
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_critical"), "dummy regex must not open critical");
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_actuation"), "dummy regex must not open actuation");
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_diagnostics"), "dummy regex must not open diagnostics");
    require(zcm_unsubscribe(crit_sub, dummy1) == ZCM_EOK, "unsub dummy1");
    require(zcm_unsubscribe(crit_sub, dummy2) == ZCM_EOK, "unsub dummy2");

    struct State {
        std::mutex mu;
        std::condition_variable cv;
        int count = 0;
        bool bad_zcm_ptr = false;
        zcm_t* expected_parent = nullptr;
    } state;
    state.expected_parent = crit_sub;

    auto cb = [](const zcm_recv_buf_t* rbuf, const char*, void* usr) {
        State* st = static_cast<State*>(usr);
        std::lock_guard<std::mutex> lk(st->mu);
        if (rbuf->zcm != st->expected_parent) st->bad_zcm_ptr = true;
        st->count++;
        st->cv.notify_all();
    };

    zcm_sub_t* s = zcm_try_subscribe(crit_sub, "robot_state_left", cb, &state);
    require(s != nullptr, "subscribe robot_state_left");
    require(fileExists("/dev/shm/zcm/ipcshm/" + ring + "_critical"), "critical ring opened lazily");
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_images"), "images still unopened");
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_actuation"), "actuation still unopened");
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_diagnostics"), "diagnostics still unopened");

    zcm_start(crit_sub);

    // Flood actuation and diagnostics heavily; critical subscriber must see 0 drops and 0 stray messages.
    uint8_t small[64];
    std::memset(small, 0x5A, sizeof(small));
    for (int i = 0; i < 3000; ++i) {
        require(zcm_publish(pub, "joint_command_raw_left1", small, sizeof(small)) == ZCM_EOK, "actuation pub");
        require(zcm_publish(pub, "gen_gripper_cmd_gripper_left", small, sizeof(small)) == ZCM_EOK, "sdk gripper pub");
        require(zcm_publish(pub, "joint_spline_eval_left1", small, sizeof(small)) == ZCM_EOK, "diag pub");
        require(zcm_publish(pub, "arm_feedback_left", small, sizeof(small)) == ZCM_EOK, "arm_feedback pub");
        require(zcm_publish(pub, "gripper_telemetry_left", small, sizeof(small)) == ZCM_EOK, "gripper_telemetry pub");
    }
    for (int i = 0; i < 50; ++i) {
        require(zcm_publish(pub, "robot_state_left", small, sizeof(small)) == ZCM_EOK, "critical pub");
    }
    zcm_flush(pub);

    {
        std::unique_lock<std::mutex> lk(state.mu);
        bool ok = state.cv.wait_for(lk, std::chrono::seconds(5), [&]() { return state.count >= 50; });
        require(ok && state.count == 50, "expected exactly 50 critical messages");
        require(!state.bad_zcm_ptr, "rbuf->zcm must equal parent routed zcm_t*");
    }

    uint64_t drops = 999;
    require(zcm_query_drops(crit_sub, &drops) == ZCM_EOK && drops == 0, "zero drops on critical lane");
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_images"), "images ring still never opened");

    while (zcm_try_unsubscribe(crit_sub, s) == ZCM_EAGAIN) std::this_thread::yield();
    while (zcm_try_stop(crit_sub) == ZCM_EAGAIN) std::this_thread::yield();
    while (zcm_try_stop(pub) == ZCM_EAGAIN) std::this_thread::yield();
    zcm_destroy(crit_sub);
    zcm_destroy(pub);
    unlinkRing(ring);
}

static void testBarrierFencingAcrossAllLanes(const std::string& cfg_path)
{
    std::string ring = "zcm_routed_barrier_" + std::to_string(getpid());
    unlinkRing(ring);
    std::string url = "ipcshm://" + ring + "?mtu=65536&depth=32&mlock=0&bus_config=" + cfg_path;

    zcm_t* logger = zcm_create(url.c_str());
    zcm_t* pub = zcm_create(url.c_str());
    require(logger && pub, "create barrier endpoints");

    struct LogState {
        std::mutex mu;
        std::condition_variable cv;
        int img = 0, crit = 0, act = 0, diag = 0;
        int barrier_deliveries = 0;
        bool pre_complete_at_barrier = false;
    } st;

    auto cb = [](const zcm_recv_buf_t*, const char* channel, void* usr) {
        LogState* s = static_cast<LogState*>(usr);
        std::lock_guard<std::mutex> lk(s->mu);
        if (std::strcmp(channel, "camera_jpg_left") == 0) s->img++;
        else if (std::strcmp(channel, "robot_state_left") == 0) s->crit++;
        else if (std::strcmp(channel, "joint_command_raw_left1") == 0) s->act++;
        else if (std::strcmp(channel, "demo_metrics") == 0) s->diag++;
        else if (std::strcmp(channel, "logger_control_v1") == 0) {
            s->barrier_deliveries++;
            if (s->img == 20 && s->crit == 20 && s->act == 20 && s->diag == 20) {
                s->pre_complete_at_barrier = true;
            }
            s->cv.notify_all();
        }
    };

    // Negative lookahead regex like autologger uses.
    zcm_sub_t* sub = zcm_subscribe(logger, "^(?!camera_raw).*$", cb, &st);
    require(sub != nullptr, "regex subscribe");
    zcm_start(logger);

    const uint8_t payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    for (int i = 0; i < 20; ++i) {
        require(zcm_publish(pub, "camera_jpg_left", payload, sizeof(payload)) == ZCM_EOK, "img");
        require(zcm_publish(pub, "robot_state_left", payload, sizeof(payload)) == ZCM_EOK, "crit");
        require(zcm_publish(pub, "joint_command_raw_left1", payload, sizeof(payload)) == ZCM_EOK, "act");
        require(zcm_publish(pub, "demo_metrics", payload, sizeof(payload)) == ZCM_EOK, "diag");
    }
    const char* marker = "LGCP_CYCLE_SEQ_1";
    require(zcm_publish(pub, "logger_control_v1", reinterpret_cast<const uint8_t*>(marker), std::strlen(marker)) == ZCM_EOK, "barrier pub");
    zcm_flush(pub);

    {
        std::unique_lock<std::mutex> lk(st.mu);
        bool ok = st.cv.wait_for(lk, std::chrono::seconds(5), [&]() { return st.barrier_deliveries >= 1; });
        require(ok, "barrier never arrived");
        require(st.pre_complete_at_barrier, "all 4 lanes must arrive BEFORE barrier delivery");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
        std::lock_guard<std::mutex> lk(st.mu);
        require(st.barrier_deliveries == 1, "barrier must be delivered exactly once");
    }

    require(zcm_unsubscribe(logger, sub) == ZCM_EOK, "unsub");
    zcm_stop(logger);
    zcm_stop(pub);
    zcm_destroy(logger);
    zcm_destroy(pub);
    unlinkRing(ring);
}

static void testConcurrentLazyCreateRace(const std::string& cfg_path)
{
    std::string ring = "zcm_routed_race_" + std::to_string(getpid());
    unlinkRing(ring);
    std::string url = "ipcshm://" + ring + "?mtu=65536&depth=16&mlock=0&bus_config=" + cfg_path;

    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&]() {
            zcm_t* z = zcm_create(url.c_str());
            if (!z) {
                failures++;
                return;
            }
            const uint8_t b = 1;
            if (zcm_publish(z, "robot_state_left", &b, 1) != ZCM_EOK) failures++;
            if (zcm_publish(z, "joint_command_raw_left1", &b, 1) != ZCM_EOK) failures++;
            zcm_flush(z);
            zcm_stop(z);
            zcm_destroy(z);
        });
    }
    for (size_t i = 0; i < threads.size(); ++i) threads[i].join();
    require(failures.load() == 0, "concurrent lazy lane opens must never race/fail");
    unlinkRing(ring);
}

#ifdef __linux__
static void testLazySenderInheritsStartAffinity(const std::string& cfg_path)
{
    cpu_set_t original{};
    require(pthread_getaffinity_np(pthread_self(), sizeof(original), &original) == 0,
            "getaffinity original");
    std::vector<int> cpus;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &original)) cpus.push_back(cpu);
    }
    if (cpus.size() < 2) return;
    int control_cpu = cpus.front();
    int worker_cpu = cpus.back();

    cpu_set_t control_mask{}, worker_mask{};
    CPU_ZERO(&control_mask);
    CPU_SET(control_cpu, &control_mask);
    CPU_ZERO(&worker_mask);
    CPU_SET(worker_cpu, &worker_mask);

    std::string ring = "zcm_routed_aff_" + std::to_string(getpid());
    unlinkRing(ring);
    std::string url = "ipcshm://" + ring + "?mtu=65536&depth=16&mlock=0&bus_config=" + cfg_path;

    // Case 1: start() inside ScopedThreadAffinity(worker_cpu), then lazy publish from control_cpu.
    require(pthread_setaffinity_np(pthread_self(), sizeof(control_mask), &control_mask) == 0,
            "set control_mask");
    zcm_t* z = zcm_create(url.c_str());
    require(z != nullptr, "create for affinity test");
    require(pthread_setaffinity_np(pthread_self(), sizeof(worker_mask), &worker_mask) == 0,
            "set worker_mask");
    zcm_start(z);
    require(pthread_setaffinity_np(pthread_self(), sizeof(control_mask), &control_mask) == 0,
            "restore control_mask");

    const uint8_t payload = 7;
    require(zcm_publish(z, "joint_command_raw_left1", &payload, 1) == ZCM_EOK,
            "lazy publish actuation");
    zcm_flush(z);

    // Caller must remain on control_cpu; ZeroCM_sender must inherit worker_cpu.
    cpu_set_t cur{};
    require(pthread_getaffinity_np(pthread_self(), sizeof(cur), &cur) == 0, "get cur");
    require(CPU_COUNT(&cur) == 1 && CPU_ISSET(control_cpu, &cur), "caller stayed on control_cpu");

    int found_sender = 0;
    for (int attempt = 0; attempt < 200 && found_sender == 0; ++attempt) {
        DIR* dir = opendir("/proc/self/task");
        require(dir != nullptr, "opendir /proc/self/task");
        while (struct dirent* ent = readdir(dir)) {
            if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
            std::ifstream comm(std::string("/proc/self/task/") + ent->d_name + "/comm");
            std::string name;
            std::getline(comm, name);
            if (name == "ZeroCM_sender") {
                pid_t tid = static_cast<pid_t>(std::stoi(ent->d_name));
                cpu_set_t aff{};
                require(sched_getaffinity(tid, sizeof(aff), &aff) == 0, "get sender affinity");
                require(CPU_COUNT(&aff) == 1 && CPU_ISSET(worker_cpu, &aff),
                        "lazy ZeroCM_sender must inherit zcm_start() affinity");
                found_sender++;
            }
        }
        closedir(dir);
        if (found_sender == 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    require(found_sender == 1, "expected 1 lazy ZeroCM_sender thread");

    zcm_stop(z);
    zcm_destroy(z);

    // Case 2: start() with wide mask, then caller narrows to worker_cpu before lazy publish.
    // Lazy sender must NOT widen back out to original mask.
    require(pthread_setaffinity_np(pthread_self(), sizeof(original), &original) == 0,
            "restore original for case 2");
    zcm_t* z2 = zcm_create(url.c_str());
    require(z2 != nullptr, "create case 2");
    zcm_start(z2);
    require(pthread_setaffinity_np(pthread_self(), sizeof(worker_mask), &worker_mask) == 0,
            "narrow to worker_mask");
    require(zcm_publish(z2, "joint_command_raw_left1", &payload, 1) == ZCM_EOK,
            "case 2 lazy publish");
    zcm_flush(z2);

    found_sender = 0;
    for (int attempt = 0; attempt < 200 && found_sender == 0; ++attempt) {
        DIR* dir = opendir("/proc/self/task");
        require(dir != nullptr, "opendir case 2");
        while (struct dirent* ent = readdir(dir)) {
            if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
            std::ifstream comm(std::string("/proc/self/task/") + ent->d_name + "/comm");
            std::string name;
            std::getline(comm, name);
            if (name == "ZeroCM_sender") {
                pid_t tid = static_cast<pid_t>(std::stoi(ent->d_name));
                cpu_set_t aff{};
                require(sched_getaffinity(tid, sizeof(aff), &aff) == 0, "get sender affinity 2");
                require(CPU_COUNT(&aff) == 1 && CPU_ISSET(worker_cpu, &aff),
                        "narrowed caller must not widen ZeroCM_sender");
                found_sender++;
            }
        }
        closedir(dir);
        if (found_sender == 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    require(found_sender == 1, "expected 1 lazy ZeroCM_sender thread in case 2");

    zcm_stop(z2);
    zcm_destroy(z2);
    require(pthread_setaffinity_np(pthread_self(), sizeof(original), &original) == 0,
            "restore original");
    unlinkRing(ring);
}
#endif

static void testNoStaleDropsOnPublishBeforeSubscribe(const std::string& cfg_path)
{
    std::string ring = "zcm_routed_stale_" + std::to_string(getpid());
    unlinkRing(ring);
    std::string url = "ipcshm://" + ring + "?mtu=65536&depth=16&mlock=0&bus_config=" + cfg_path;

    zcm_t* peer = zcm_create(url.c_str());
    zcm_t* node = zcm_create(url.c_str());
    require(peer && node, "create stale drop test handles");
    zcm_start(node);

    // Publish on critical lane before subscribing (like model_runner publishing demo_script_startup).
    const uint8_t b = 1;
    require(zcm_publish(node, "demo_script_startup", &b, 1) == ZCM_EOK, "pre-sub publish");
    zcm_flush(node);

    // Another process floods critical lane past its ring depth (64) while node is not subscribed.
    for (int i = 0; i < 400; ++i) {
        require(zcm_publish(peer, "robot_state_left", &b, 1) == ZCM_EOK, "flood pre-sub");
    }
    zcm_flush(peer);

    // Now node subscribes on critical lane and receives new messages.
    std::atomic<int> got{0};
    auto cb = [](const zcm_recv_buf_t*, const char*, void* usr) {
        static_cast<std::atomic<int>*>(usr)->fetch_add(1);
    };
    zcm_sub_t* sub = zcm_subscribe(node, "robot_state_left", cb, &got);
    require(sub != nullptr, "late subscribe");

    for (int i = 0; i < 10; ++i) {
        require(zcm_publish(peer, "robot_state_left", &b, 1) == ZCM_EOK, "post-sub publish");
    }
    zcm_flush(peer);

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (got.load() < 10 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    require(got.load() == 10, "received all post-sub messages");
    uint64_t drops = 999;
    require(zcm_query_drops(node, &drops) == ZCM_EOK, "query drops");
    require(drops == 0, "pre-subscription traffic must not count as drops");

    zcm_unsubscribe(node, sub);
    zcm_stop(node);
    zcm_stop(peer);
    zcm_destroy(node);
    zcm_destroy(peer);
    unlinkRing(ring);
}

static void testPreopenLaneInStart(const std::string& dir)
{
    std::string cfg_path = dir + "/preopen.conf";
    {
        std::ofstream f(cfg_path);
        f << "[lane:images]\n"
          << "inherit_primary = true\n"
          << "match_prefix = camera_\n\n"
          << "[lane:critical]\n"
          << "default = true\n"
          << "mtu = 4096\n"
          << "depth = 32\n\n"
          << "[lane:actuation]\n"
          << "mtu = 4096\n"
          << "depth = 32\n"
          << "preopen = true\n"
          << "match_prefix = joint_command_raw_\n";
    }
    std::string ring = "zcm_routed_preopen_" + std::to_string(getpid());
    unlinkRing(ring);
    std::string url = "ipcshm://" + ring + "?mtu=65536&depth=16&mlock=0&bus_config=" + cfg_path;

    // Publish-only helper (never calls zcm_start) must not open preopen lane.
    zcm_t* pub_only = zcm_create(url.c_str());
    require(pub_only != nullptr, "create pub_only");
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_actuation"),
            "zcm_create must not open preopen lane");
    const uint8_t b = 9;
    require(zcm_publish(pub_only, "text_log", &b, 1) == ZCM_EOK, "pub_only critical");
    zcm_flush(pub_only);
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_actuation"),
            "publish-only handle must not open preopen lane");
    zcm_stop(pub_only);
    zcm_destroy(pub_only);

    // Process calling zcm_start() opens preopen lane (without spawning ZeroCM threads)
    // while keeping non-preopen lanes like images unopened.
    zcm_t* ctrl = zcm_create(url.c_str());
    require(ctrl != nullptr, "create ctrl");
    zcm_start(ctrl);
    require(fileExists("/dev/shm/zcm/ipcshm/" + ring + "_actuation"),
            "zcm_start must preopen actuation lane");
    require(!fileExists("/dev/shm/zcm/ipcshm/" + ring + "_images"),
            "zcm_start must not open non-preopen images lane");
#ifdef __linux__
    DIR* proc = opendir("/proc/self/task");
    require(proc != nullptr, "opendir /proc/self/task in preopen test");
    int zcm_threads = 0;
    while (struct dirent* ent = readdir(proc)) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        std::ifstream comm(std::string("/proc/self/task/") + ent->d_name + "/comm");
        std::string name;
        std::getline(comm, name);
        if (name.rfind("ZeroCM_", 0) == 0) zcm_threads++;
    }
    closedir(proc);
    require(zcm_threads == 0, "preopen must not spawn receiver/handler/sender threads");
#endif
    zcm_stop(ctrl);
    zcm_destroy(ctrl);
    unlinkRing(ring);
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

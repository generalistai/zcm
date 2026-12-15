#include "zcm/routed.h"
#include "zcm/blocking.h"
#include "zcm/zcm_private.h"
#include "zcm/util/debug.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
extern "C" __attribute__((weak)) size_t zcm_ipcshm_expected_region_size(uint64_t mtu, uint64_t depth);
#else
extern "C" size_t zcm_ipcshm_expected_region_size(uint64_t mtu, uint64_t depth);
#endif

namespace {

#ifdef __linux__
// Temporarily applies start()'s CPU affinity only when the caller is NOT already
// a subset of start()'s mask. This preserves ScopedThreadAffinity around start()
// (e.g. --zcm-cpus, FLIGHTDECK_ZCM_CPUS) without widening processes that narrow
// their own affinity later (e.g. pin_harness_threads, pin_model_runner).
class ScopedStartAffinity {
    cpu_set_t saved_{};
    bool restored_ = false;

  public:
    ScopedStartAffinity(bool has_target, const cpu_set_t& target)
    {
        if (!has_target || pthread_getaffinity_np(pthread_self(), sizeof(saved_), &saved_) != 0) {
            return;
        }
        bool is_subset = true;
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (CPU_ISSET(cpu, &saved_) && !CPU_ISSET(cpu, &target)) {
                is_subset = false;
                break;
            }
        }
        if (!is_subset && pthread_setaffinity_np(pthread_self(), sizeof(target), &target) == 0) {
            restored_ = true;
        }
    }

    ~ScopedStartAffinity()
    {
        if (restored_) pthread_setaffinity_np(pthread_self(), sizeof(saved_), &saved_);
    }
};
#endif

static std::string trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

static bool parseU64(const std::string& s, uint64_t* out)
{
    if (s.empty()) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        uint64_t next = v * 10 + static_cast<uint64_t>(c - '0');
        if (next < v) return false;
        v = next;
    }
    *out = v;
    return true;
}

static bool parseBool(const std::string& s, bool* out)
{
    if (s == "true" || s == "1" || s == "yes") { *out = true; return true; }
    if (s == "false" || s == "0" || s == "no") { *out = false; return true; }
    return false;
}

static bool isPow2(uint64_t v) { return v != 0 && (v & (v - 1)) == 0; }

static bool isValidLaneName(const std::string& name)
{
    if (name.empty()) return false;
    for (char c : name) {
        unsigned char u = static_cast<unsigned char>(c);
        if (!std::isalnum(u) && u != '_' && u != '-') return false;
    }
    return true;
}

static bool isLiteralChannel(const std::string& channel)
{
    return channel.find_first_of(".^$|()[]{}*+?\\") == std::string::npos;
}

static void setErrmsg(char** opt_errmsg, const std::string& msg)
{
    if (!opt_errmsg) return;
    char* copy = static_cast<char*>(std::malloc(msg.size() + 1));
    if (copy) std::memcpy(copy, msg.c_str(), msg.size() + 1);
    *opt_errmsg = copy;
}

struct CStrHash {
    size_t operator()(const char* s) const noexcept
    {
        size_t h = 14695981039346656037ULL;
        while (*s) {
            h ^= static_cast<unsigned char>(*s++);
            h *= 1099511628211ULL;
        }
        return h;
    }
};

struct CStrEq {
    bool operator()(const char* a, const char* b) const noexcept
    {
        return std::strcmp(a, b) == 0;
    }
};

struct LaneConfig {
    std::string name;
    bool is_default = false;
    bool inherit_primary = false;
    bool preopen = false;
    bool reliable_send = false;
    uint64_t mtu = 0;
    uint64_t depth = 0;
    uint32_t min_queue_size = 16;
    std::vector<std::string> channels;
    std::vector<std::string> prefixes;
};

struct RoutedConfig {
    std::vector<LaneConfig> lanes;
    size_t default_lane = 0;
    std::vector<std::string> barrier_channels;
};

static bool parseConfigFile(const std::string& path,
                            uint64_t primary_mtu,
                            uint64_t primary_depth,
                            RoutedConfig* out,
                            std::string* err)
{
    std::ifstream in(path.c_str());
    if (!in.is_open()) {
        *err = "Cannot open ZCM bus_config file: " + path;
        return false;
    }

    LaneConfig* cur = nullptr;
    std::unordered_set<std::string> seen, seen_channels, seen_prefixes;
    std::string raw;
    size_t line_no = 0;
    auto fail = [&](const std::string& msg) {
        *err = path + ":" + std::to_string(line_no) + ": " + msg;
        return false;
    };

    while (std::getline(in, raw)) {
        ++line_no;
        size_t comment = raw.find_first_of("#;");
        if (comment != std::string::npos) raw.erase(comment);
        std::string line = trim(raw);
        if (line.empty()) continue;

        if (line.front() == '[' && line.back() == ']') {
            std::string hdr = trim(line.substr(1, line.size() - 2));
            if (hdr.compare(0, 5, "lane:") != 0) return fail("invalid section [" + hdr + "]");
            std::string name = trim(hdr.substr(5));
            if (!isValidLaneName(name)) return fail("invalid lane name '" + name + "'");
            if (!seen.insert(name).second) return fail("duplicate lane '" + name + "'");
            if (out->lanes.size() >= 64) return fail("at most 64 lanes are supported");
            out->lanes.push_back(LaneConfig{});
            cur = &out->lanes.back();
            cur->name = name;
            continue;
        }

        size_t eq = line.find('=');
        if (eq == std::string::npos) return fail("expected key = value");
        std::string key = trim(line.substr(0, eq));
        std::string val = trim(line.substr(eq + 1));

        if (!cur) {
            if (key == "barrier_channel" && !val.empty()) {
                if (std::find(out->barrier_channels.begin(), out->barrier_channels.end(), val) ==
                    out->barrier_channels.end()) {
                    out->barrier_channels.push_back(val);
                }
                continue;
            }
            return fail("invalid global entry '" + key + "'");
        }

        if (key == "default") {
            if (!parseBool(val, &cur->is_default)) return fail("invalid bool for default");
        } else if (key == "inherit_primary") {
            if (!parseBool(val, &cur->inherit_primary)) return fail("invalid bool for inherit_primary");
        } else if (key == "preopen") {
            if (!parseBool(val, &cur->preopen)) return fail("invalid bool for preopen");
        } else if (key == "reliable_send") {
            if (!parseBool(val, &cur->reliable_send)) return fail("invalid bool for reliable_send");
        } else if (key == "mtu") {
            if (!parseU64(val, &cur->mtu) || cur->mtu == 0) return fail("invalid mtu");
        } else if (key == "depth") {
            if (!parseU64(val, &cur->depth) || !isPow2(cur->depth)) return fail("depth must be a power of 2");
        } else if (key == "queue_size") {
            uint64_t q = 0;
            if (!parseU64(val, &q) || q < 2 || q > 1000000) return fail("queue_size must be in [2, 1000000]");
            cur->min_queue_size = static_cast<uint32_t>(q);
        } else if (key == "match_channel") {
            if (val.empty()) return fail("empty match_channel");
            if (!seen_channels.insert(val).second) return fail("duplicate match_channel '" + val + "'");
            cur->channels.push_back(val);
        } else if (key == "match_prefix") {
            if (val.empty()) return fail("empty match_prefix");
            if (!seen_prefixes.insert(val).second) return fail("duplicate match_prefix '" + val + "'");
            cur->prefixes.push_back(val);
        } else {
            return fail("unknown lane key '" + key + "'");
        }
    }

    if (out->lanes.empty()) {
        *err = path + ": bus_config must declare at least one [lane:<name>] section";
        return false;
    }

    size_t defaults = 0;
    for (size_t i = 0; i < out->lanes.size(); ++i) {
        LaneConfig& lane = out->lanes[i];
        if (lane.is_default) { out->default_lane = i; ++defaults; }
        if (lane.inherit_primary || lane.mtu == 0) lane.mtu = primary_mtu;
        if (lane.inherit_primary || lane.depth == 0) lane.depth = primary_depth;
        if (!isPow2(lane.depth)) {
            *err = path + ": lane '" + lane.name + "' resolved depth is not a power of 2";
            return false;
        }
    }
    if (defaults != 1) {
        *err = path + ": bus_config must declare exactly one lane with default = true";
        return false;
    }
    return true;
}

}  // namespace

struct zcm_routed {
    struct Lane {
        LaneConfig cfg;
        std::string url;
        zcm_t* zcm = nullptr;
        std::atomic<zcm_t*> fast_zcm{nullptr};
        std::atomic<bool> receiving{false};
        bool started = false;
        std::atomic<bool> has_activity{false};
        std::atomic<bool> has_published{false};
        std::atomic<bool> sender_started{false};
        std::mutex send_mutex;
    };

    struct RoutedSub;
    struct LaneBinding {
        RoutedSub* owner_sub;
        size_t lane_idx;
        zcm_t* lane_zcm;
        zcm_sub_t* lane_sub;
    };

    struct PendingBarrier {
        std::string payload;
        uint64_t mask;
    };

    struct RoutedSub {
        zcm_sub_t base;  // Must be first so &base casts cleanly to/from RoutedSub*
        zcm_routed* router = nullptr;
        zcm_t* parent_zcm = nullptr;
        bool multi_lane = false;
        std::atomic<bool> cancelled{false};
        uint64_t subscribed_mask = 0;
        std::vector<LaneBinding> bindings;
        std::mutex cb_mutex;
        std::mutex barrier_mutex;
        std::deque<PendingBarrier> pending_barriers;
    };

    struct PrefixRoute {
        const char* ptr;
        size_t len;
        size_t lane;
    };

    zcm_t* parent_zcm = nullptr;
    // Storage declared before const char* lookup tables so strings outlive tables
    // during destruction. Both are immutable after zcm_routed_try_create().
    std::vector<std::unique_ptr<Lane>> lanes;
    std::vector<std::string> barrier_channels;
    size_t default_lane = 0;
    std::unordered_map<const char*, size_t, CStrHash, CStrEq> exact_routes;
    std::vector<PrefixRoute> prefix_routes;

    std::mutex lanes_mutex;
    bool started = false;
    std::atomic<bool> paused{false};
    uint32_t user_queue_size = 0;
    std::unordered_set<RoutedSub*> active_subs;
    std::vector<RoutedSub*> orphan_subs;
    std::atomic<uint64_t> flush_done_mask{0};
#ifdef __linux__
    bool has_start_affinity = false;
    cpu_set_t start_affinity{};
#endif

    std::mutex handle_mutex;
    std::condition_variable handle_cv;
    uint64_t handle_seq = 0;
    bool handle_stopping = false;
    size_t handle_cursor = 0;

    void notifyRecv()
    {
        {
            std::lock_guard<std::mutex> hlk(handle_mutex);
            ++handle_seq;
        }
        handle_cv.notify_all();
    }

    static void onLaneRecvNotify(void* usr)
    {
        static_cast<zcm_routed*>(usr)->notifyRecv();
    }

    bool isBarrierChannel(const char* ch) const
    {
        for (const std::string& b : barrier_channels) {
            if (b[0] == ch[0] && std::strcmp(ch, b.c_str()) == 0) return true;
        }
        return false;
    }

    size_t routeChannel(const char* ch) const
    {
        auto it = exact_routes.find(ch);
        if (it != exact_routes.end()) return it->second;
        const char c0 = ch[0];
        for (const PrefixRoute& p : prefix_routes) {
            if (p.ptr[0] == c0 && std::strncmp(ch, p.ptr, p.len) == 0) return p.lane;
        }
        return default_lane;
    }

    // Caller must hold lanes_mutex.
    zcm_t* ensureLaneLocked(size_t idx, bool for_recv)
    {
        Lane& lane = *lanes[idx];
        if (!lane.zcm) {
            char* err = nullptr;
            int rc = zcm_try_create(&lane.zcm, lane.url.c_str(), &err);
            if (rc != ZCM_EOK || !lane.zcm) {
                // Match stock zcm_create() loud abort on fatal ipcshm errors (e.g.
                // mlock ENOMEM or recreated stale ring) so callers never spin silently.
                std::fprintf(stderr, "zcm_routed: fatal: failed to open lane '%s' (%s): %s\n",
                             lane.cfg.name.c_str(), lane.url.c_str(),
                             err ? err : zcm_strerrno(rc));
                std::free(err);
                std::abort();
            }
            zcm_blocking_set_recv_notify(static_cast<zcm_blocking_t*>(lane.zcm->impl),
                                         &onLaneRecvNotify, this);
            zcm_set_queue_size(lane.zcm, std::max(user_queue_size, lane.cfg.min_queue_size));
            if (paused.load(std::memory_order_acquire)) zcm_pause(lane.zcm);
            lane.fast_zcm.store(lane.zcm, std::memory_order_release);
        }
        if (for_recv) {
            lane.receiving.store(true, std::memory_order_release);
            if (started && !lane.started) {
#ifdef __linux__
                ScopedStartAffinity guard(has_start_affinity, start_affinity);
#endif
                zcm_start(lane.zcm);
                lane.started = true;
                lane.has_activity.store(true, std::memory_order_release);
            }
        }
        return lane.zcm;
    }

    static void onLaneMessage(const zcm_recv_buf_t* rbuf, const char* channel, void* usr)
    {
        LaneBinding* binding = static_cast<LaneBinding*>(usr);
        RoutedSub* rsub = binding->owner_sub;
        if (rsub->cancelled.load(std::memory_order_acquire)) return;

        zcm_recv_buf_t forwarded = *rbuf;
        forwarded.zcm = rsub->parent_zcm;
        if (!rsub->multi_lane) {
            rsub->base.callback(&forwarded, channel, rsub->base.usr);
            return;
        }

        if (rsub->router->isBarrierChannel(channel)) {
            std::string payload(reinterpret_cast<const char*>(rbuf->data), rbuf->data_size);
            bool ready = false;
            {
                std::lock_guard<std::mutex> lk(rsub->barrier_mutex);
                auto it = rsub->pending_barriers.begin();
                for (; it != rsub->pending_barriers.end(); ++it) {
                    if (it->payload == payload) break;
                }
                if (it == rsub->pending_barriers.end()) {
                    if (rsub->pending_barriers.size() >= 64) rsub->pending_barriers.pop_front();
                    rsub->pending_barriers.push_back(PendingBarrier{std::move(payload), 0});
                    it = rsub->pending_barriers.end() - 1;
                }
                it->mask |= (uint64_t(1) << binding->lane_idx);
                if (it->mask == rsub->subscribed_mask) {
                    rsub->pending_barriers.erase(it);
                    ready = true;
                }
            }
            if (!ready) return;
        }

        std::lock_guard<std::mutex> lk(rsub->cb_mutex);
        rsub->base.callback(&forwarded, channel, rsub->base.usr);
    }

    static int publishOnce(Lane& lane, zcm_t* lz, const char* ch, const uint8_t* data, uint32_t len)
    {
        int rc = zcm_publish(lz, ch, data, len);
        if (rc == ZCM_EAGAIN && lane.cfg.reliable_send) {
            // Drain only sendQueue (never touches recv/dispatch or Python GIL).
            zcm_blocking_flush_send(static_cast<zcm_blocking_t*>(lz->impl));
            rc = zcm_publish(lz, ch, data, len);
        }
        return rc;
    }

    int publishToLane(size_t idx, const char* channel, const uint8_t* data, uint32_t len)
    {
        Lane& lane = *lanes[idx];
        // Lock-free steady-state path: avoids blocking on lanes_mutex if another
        // thread is lazily opening/mlocking a different lane in subscribe().
        zcm_t* lz = lane.fast_zcm.load(std::memory_order_acquire);
        if (lz && lane.sender_started.load(std::memory_order_acquire)) {
            lane.has_activity.store(true, std::memory_order_relaxed);
            if (!lane.cfg.reliable_send) return zcm_publish(lz, channel, data, len);
            std::lock_guard<std::mutex> slk(lane.send_mutex);
            return publishOnce(lane, lz, channel, data, len);
        }

#ifdef __linux__
        bool apply_start_aff = false;
        cpu_set_t start_aff{};
#endif
        {
            std::lock_guard<std::mutex> lk(lanes_mutex);
            lz = ensureLaneLocked(idx, false);
            if (!lz) return ZCM_ECONNECT;
            lane.has_activity.store(true, std::memory_order_release);
            lane.has_published.store(true, std::memory_order_release);
#ifdef __linux__
            if (has_start_affinity && !lane.sender_started.load(std::memory_order_acquire)) {
                apply_start_aff = true;
                start_aff = start_affinity;
            }
#endif
        }
        std::lock_guard<std::mutex> slk(lane.send_mutex);
        if (!lane.sender_started.load(std::memory_order_relaxed)) {
#ifdef __linux__
            ScopedStartAffinity guard(apply_start_aff, start_aff);
#endif
            int rc = publishOnce(lane, lz, channel, data, len);
            if (rc == ZCM_EOK) lane.sender_started.store(true, std::memory_order_release);
            return rc;
        }
        return publishOnce(lane, lz, channel, data, len);
    }

    int publish(const char* channel, const uint8_t* data, uint32_t len)
    {
        if (!channel) return ZCM_EINVALID;
        if (isBarrierChannel(channel)) {
            int first_err = ZCM_EOK;
            for (size_t i = 0; i < lanes.size(); ++i) {
                int rc = publishToLane(i, channel, data, len);
                if (rc != ZCM_EOK && first_err == ZCM_EOK) first_err = rc;
            }
            return first_err;
        }
        return publishToLane(routeChannel(channel), channel, data, len);
    }

    // Unsubscribes remaining lane bindings; returns ZCM_EOK when all are done,
    // ZCM_EAGAIN if nonblocking and a lane is busy, or first hard error.
    static int tryUnsubscribeBindings(RoutedSub* rsub, bool blocking)
    {
        int first_err = ZCM_EOK;
        for (LaneBinding& b : rsub->bindings) {
            if (!b.lane_sub) continue;
            int rc = blocking
                ? zcm_unsubscribe(b.lane_zcm, b.lane_sub)
                : zcm_try_unsubscribe(b.lane_zcm, b.lane_sub);
            if (!blocking && rc == ZCM_EAGAIN) return ZCM_EAGAIN;
            if (rc != ZCM_EOK && first_err == ZCM_EOK) first_err = rc;
            b.lane_sub = nullptr;
        }
        return first_err;
    }

    // Caller must hold lanes_mutex.
    void drainOrphansLocked(bool blocking)
    {
        size_t keep = 0;
        for (RoutedSub* rsub : orphan_subs) {
            if (tryUnsubscribeBindings(rsub, blocking) == ZCM_EAGAIN) {
                orphan_subs[keep++] = rsub;
            } else {
                delete rsub;
            }
        }
        orphan_subs.resize(keep);
    }

    zcm_sub_t* subscribe(const char* channel, zcm_msg_handler_t cb, void* usr, bool blocking)
    {
        if (!channel || !cb) return nullptr;
        std::string ch(channel);

        std::unique_lock<std::mutex> lk(lanes_mutex, std::defer_lock);
        if (blocking) lk.lock();
        else if (!lk.try_lock()) return nullptr;
        if (!orphan_subs.empty()) drainOrphansLocked(blocking);

        std::unique_ptr<RoutedSub> rsub(new RoutedSub());
        std::memset(&rsub->base, 0, sizeof(rsub->base));
        std::strncpy(rsub->base.channel, channel, ZCM_CHANNEL_MAXLEN);
        rsub->base.channel[ZCM_CHANNEL_MAXLEN] = '\0';
        rsub->base.callback = cb;
        rsub->base.usr = usr;
        rsub->router = this;
        rsub->parent_zcm = parent_zcm;

        // Match-nothing regexes used by zcm-bridge / bridge launchers for disabled directions.
        if (ch == "(a^)" || ch == "(^$)") {
            rsub->base.regex = 1;
            RoutedSub* raw = rsub.release();
            active_subs.insert(raw);
            return &raw->base;
        }

        const bool literal = isLiteralChannel(ch) && !isBarrierChannel(channel);
        rsub->base.regex = literal ? 0 : 1;

        std::vector<size_t> target_lanes;
        if (literal) target_lanes.push_back(routeChannel(channel));
        else for (size_t i = 0; i < lanes.size(); ++i) target_lanes.push_back(i);

        rsub->multi_lane = target_lanes.size() > 1;
        rsub->bindings.reserve(target_lanes.size());
        for (size_t idx : target_lanes) {
            // Open without starting recv threads yet so zcm_subscribe() calls
            // recvmsg_enable() (snapping the ipcshm reader cursor) before reading.
            zcm_t* lz = ensureLaneLocked(idx, false);
            if (!lz) return nullptr;
            rsub->bindings.push_back(LaneBinding{rsub.get(), idx, lz, nullptr});
            rsub->subscribed_mask |= (uint64_t(1) << idx);
        }

        if (blocking) {
            // Release lanes_mutex before calling blocking zcm_subscribe() so an
            // active callback that lazily publishes to another lane cannot deadlock.
            lk.unlock();
            for (LaneBinding& b : rsub->bindings) {
                zcm_sub_t* sub = zcm_subscribe(b.lane_zcm, channel, &onLaneMessage, &b);
                if (!sub) {
                    rsub->cancelled.store(true, std::memory_order_release);
                    tryUnsubscribeBindings(rsub.get(), true);
                    return nullptr;
                }
                b.lane_sub = sub;
            }
            lk.lock();
        } else {
            for (LaneBinding& b : rsub->bindings) {
                zcm_sub_t* sub = zcm_try_subscribe(b.lane_zcm, channel, &onLaneMessage, &b);
                if (!sub) {
                    rsub->cancelled.store(true, std::memory_order_release);
                    if (tryUnsubscribeBindings(rsub.get(), false) == ZCM_EAGAIN) {
                        orphan_subs.push_back(rsub.release());
                    }
                    return nullptr;
                }
                b.lane_sub = sub;
            }
        }

        for (const LaneBinding& b : rsub->bindings) ensureLaneLocked(b.lane_idx, true);

        RoutedSub* raw = rsub.release();
        active_subs.insert(raw);
        lk.unlock();
        notifyRecv();
        return &raw->base;
    }

    int unsubscribe(zcm_sub_t* sub, bool blocking)
    {
        if (!sub) return ZCM_EINVALID;
        RoutedSub* rsub = reinterpret_cast<RoutedSub*>(sub);

        std::unique_lock<std::mutex> lk(lanes_mutex, std::defer_lock);
        if (blocking) lk.lock();
        else if (!lk.try_lock()) return ZCM_EAGAIN;
        if (!orphan_subs.empty()) drainOrphansLocked(blocking);
        if (active_subs.find(rsub) == active_subs.end()) return ZCM_EINVALID;

        if (blocking) {
            active_subs.erase(rsub);
            lk.unlock();
            int rc = tryUnsubscribeBindings(rsub, true);
            delete rsub;
            return rc;
        }
        int rc = tryUnsubscribeBindings(rsub, false);
        if (rc == ZCM_EAGAIN) return ZCM_EAGAIN;
        active_subs.erase(rsub);
        delete rsub;
        return rc;
    }

    void start()
    {
        {
            std::lock_guard<std::mutex> hlk(handle_mutex);
            handle_stopping = false;
        }
        std::lock_guard<std::mutex> lk(lanes_mutex);
#ifdef __linux__
        if (pthread_getaffinity_np(pthread_self(), sizeof(start_affinity), &start_affinity) == 0) {
            has_start_affinity = true;
        }
#endif
        started = true;
        for (size_t i = 0; i < lanes.size(); ++i) {
            Lane& lane = *lanes[i];
            if (lane.cfg.preopen && !lane.zcm) ensureLaneLocked(i, false);
            if (lane.zcm && lane.receiving.load(std::memory_order_acquire) && !lane.started) {
                zcm_start(lane.zcm);
                lane.started = true;
                lane.has_activity.store(true, std::memory_order_release);
            }
        }
    }

    void run()
    {
        {
            std::lock_guard<std::mutex> hlk(handle_mutex);
            handle_stopping = false;
        }
        {
            std::lock_guard<std::mutex> lk(lanes_mutex);
            for (size_t i = 0; i < lanes.size(); ++i) {
                if (lanes[i]->cfg.preopen && !lanes[i]->zcm) ensureLaneLocked(i, false);
            }
        }
        // Dispatch on the calling thread across all receiving lanes, matching
        // stock zcm_run() (so Python ZCM.run() works while holding the GIL).
        while (true) {
            if (handle() == ZCM_EAGAIN) {
                std::lock_guard<std::mutex> hlk(handle_mutex);
                if (handle_stopping) break;
            }
        }
    }

    int stop(bool blocking)
    {
        {
            std::lock_guard<std::mutex> hlk(handle_mutex);
            handle_stopping = true;
        }
        handle_cv.notify_all();

        std::vector<zcm_t*> to_stop;
        {
            std::unique_lock<std::mutex> lk(lanes_mutex, std::defer_lock);
            if (blocking) lk.lock();
            else if (!lk.try_lock()) return ZCM_EAGAIN;
            if (!orphan_subs.empty()) drainOrphansLocked(blocking);

            for (auto& lp : lanes) {
                Lane& lane = *lp;
                if (!lane.zcm || (!lane.started && !lane.has_activity.load(std::memory_order_acquire))) {
                    continue;
                }
                if (!blocking) {
                    if (zcm_try_stop(lane.zcm) == ZCM_EAGAIN) return ZCM_EAGAIN;
                } else {
                    to_stop.push_back(lane.zcm);
                }
                lane.started = false;
                lane.has_activity.store(false, std::memory_order_release);
                lane.sender_started.store(false, std::memory_order_release);
            }
            started = false;
        }
        for (zcm_t* lz : to_stop) zcm_stop(lz);
        return ZCM_EOK;
    }

    void pause()
    {
        {
            std::lock_guard<std::mutex> hlk(handle_mutex);
            paused.store(true, std::memory_order_release);
        }
        std::lock_guard<std::mutex> lk(lanes_mutex);
        for (auto& lp : lanes) if (lp->zcm) zcm_pause(lp->zcm);
    }

    void resume()
    {
        {
            std::lock_guard<std::mutex> hlk(handle_mutex);
            paused.store(false, std::memory_order_release);
        }
        handle_cv.notify_all();
        std::lock_guard<std::mutex> lk(lanes_mutex);
        for (auto& lp : lanes) if (lp->zcm) zcm_resume(lp->zcm);
    }

    int flush(bool blocking)
    {
        struct ActiveLane { size_t idx; zcm_t* zcm; bool receiving; };
        std::vector<ActiveLane> active;
        {
            std::unique_lock<std::mutex> lk(lanes_mutex, std::defer_lock);
            if (blocking) lk.lock();
            else if (!lk.try_lock()) return ZCM_EAGAIN;
            for (size_t i = 0; i < lanes.size(); ++i) {
                if (!lanes[i]->zcm) continue;
                bool receiving = lanes[i]->receiving.load(std::memory_order_acquire);
                bool published = lanes[i]->has_published.load(std::memory_order_acquire);
                if (!receiving && !published) continue;
                active.push_back(ActiveLane{i, lanes[i]->zcm, receiving});
            }
        }
        uint64_t done = blocking ? 0 : flush_done_mask.load(std::memory_order_acquire);
        for (const ActiveLane& entry : active) {
            uint64_t bit = uint64_t(1) << entry.idx;
            if (!blocking && (done & bit)) continue;
            if (!entry.receiving) {
                zcm_blocking_flush_send(static_cast<zcm_blocking_t*>(entry.zcm->impl));
            } else if (blocking) {
                zcm_flush(entry.zcm);
            } else {
                int rc = zcm_try_flush(entry.zcm);
                if (rc != ZCM_EOK) {
                    flush_done_mask.store(done, std::memory_order_release);
                    return rc;
                }
            }
            done |= bit;
        }
        if (!blocking) flush_done_mask.store(0, std::memory_order_release);
        return ZCM_EOK;
    }

    int setQueueSize(uint32_t numMsgs, bool blocking)
    {
        std::vector<std::pair<zcm_t*, uint32_t>> targets;
        {
            std::unique_lock<std::mutex> lk(lanes_mutex, std::defer_lock);
            if (blocking) lk.lock();
            else if (!lk.try_lock()) return ZCM_EAGAIN;
            for (auto& lp : lanes) {
                if (!lp->zcm) continue;
                uint32_t eff = std::max(numMsgs, lp->cfg.min_queue_size);
                if (!blocking) {
                    int rc = zcm_try_set_queue_size(lp->zcm, eff);
                    if (rc != ZCM_EOK) return rc;
                } else {
                    targets.emplace_back(lp->zcm, eff);
                }
            }
            user_queue_size = numMsgs;
        }
        for (const auto& t : targets) zcm_set_queue_size(t.first, t.second);
        return ZCM_EOK;
    }

    // Lock-free snapshot of opened receiving lanes (safe from callbacks).
    std::vector<Lane*> receivingLanes()
    {
        std::vector<Lane*> out;
        for (auto& lp : lanes) {
            if (lp->fast_zcm.load(std::memory_order_acquire) &&
                lp->receiving.load(std::memory_order_acquire)) {
                out.push_back(lp.get());
            }
        }
        return out;
    }

    int handleNonblock()
    {
        auto receivers = receivingLanes();
        if (receivers.empty()) return ZCM_EAGAIN;
        size_t n = receivers.size();
        size_t start_idx = handle_cursor % n;
        int best = ZCM_EAGAIN;
        for (size_t i = 0; i < n; ++i) {
            Lane* lane = receivers[(start_idx + i) % n];
            zcm_t* lz = lane->fast_zcm.load(std::memory_order_acquire);
            lane->has_activity.store(true, std::memory_order_release);
            int rc = zcm_handle_nonblock(lz);
            if (rc == ZCM_EOK) {
                handle_cursor = (start_idx + i + 1) % n;
                return ZCM_EOK;
            }
            if (rc != ZCM_EAGAIN && best == ZCM_EAGAIN) best = rc;
        }
        return best;
    }

    int handle()
    {
        while (true) {
            uint64_t seq = 0;
            {
                std::unique_lock<std::mutex> hlk(handle_mutex);
                if (handle_stopping) return ZCM_EAGAIN;
                if (paused.load(std::memory_order_acquire)) {
                    handle_cv.wait(hlk, [this]() {
                        return !paused.load(std::memory_order_acquire) || handle_stopping;
                    });
                    if (handle_stopping) return ZCM_EAGAIN;
                }
                seq = handle_seq;
            }
            int rc = handleNonblock();
            if (rc != ZCM_EAGAIN) return rc;
            std::unique_lock<std::mutex> hlk(handle_mutex);
            handle_cv.wait(hlk, [this, seq]() { return handle_seq != seq || handle_stopping; });
            if (handle_stopping) return ZCM_EAGAIN;
        }
    }

    int queryDrops(uint64_t* out_drops)
    {
        if (!out_drops) return ZCM_EINVALID;
        uint64_t total = 0;
        for (Lane* lane : receivingLanes()) {
            uint64_t d = 0;
            int rc = zcm_query_drops(lane->fast_zcm.load(std::memory_order_acquire), &d);
            if (rc != ZCM_EOK) return rc;
            total += d;
        }
        *out_drops = total;
        return ZCM_EOK;
    }

    int writeTopology(const char* name)
    {
        if (!name) return ZCM_EINVALID;
        std::lock_guard<std::mutex> lk(lanes_mutex);
        int rc = ZCM_EOK;
        for (auto& lp : lanes) {
            if (!lp->zcm) continue;
            int r = zcm_write_topology(lp->zcm, (std::string(name) + "_" + lp->cfg.name).c_str());
            if (r != ZCM_EOK) rc = r;
        }
        return rc;
    }

    ~zcm_routed()
    {
        stop(true);
        drainOrphansLocked(true);
        for (RoutedSub* rsub : active_subs) {
            tryUnsubscribeBindings(rsub, true);
            delete rsub;
        }
        active_subs.clear();
        for (auto& lp : lanes) {
            if (lp->zcm) {
                zcm_destroy(lp->zcm);
                lp->zcm = nullptr;
            }
        }
    }
};

extern "C" {

int zcm_routed_try_create(zcm_routed_t** zcm, zcm_t* z, zcm_url_t* url, char** opt_errmsg)
{
    if (!zcm || !z || !url) return ZCM_EINVALID;

    const char* addr = zcm_url_address(url);
    std::string base_ring = (addr && addr[0]) ? addr : "default";
    uint64_t primary_mtu = 4096, primary_depth = 128;
    bool unlocked = false;
    std::string config_path;

    zcm_url_opts_t* opts = zcm_url_opts(url);
    for (size_t i = 0; i < opts->numopts; ++i) {
        const char* k = opts->name[i];
        const char* v = opts->value[i];
        if (!k || !v) continue;
        uint64_t tmp = 0;
        if (std::strcmp(k, "bus_config") == 0) config_path = v;
        else if (std::strcmp(k, "mtu") == 0 && parseU64(v, &tmp) && tmp > 0) primary_mtu = tmp;
        else if (std::strcmp(k, "depth") == 0 && parseU64(v, &tmp) && tmp > 0) primary_depth = tmp;
        else if (std::strcmp(k, "mlock") == 0 && parseU64(v, &tmp) && tmp == 0) unlocked = true;
    }

    if (config_path.empty()) {
        setErrmsg(opt_errmsg, "zcm_routed requires bus_config=<path> in URL");
        return ZCM_EINVALID;
    }

    RoutedConfig cfg;
    std::string parse_err;
    if (!parseConfigFile(config_path, primary_mtu, primary_depth, &cfg, &parse_err)) {
        ZCM_DEBUG("zcm_routed config error: %s", parse_err.c_str());
        setErrmsg(opt_errmsg, parse_err);
        return ZCM_EINVALID;
    }

    // Warn if an unrouted plain ring exists for the same base name (helps catch
    // mixed routed / unrouted peers before they silently partition).
    {
        struct stat st{};
        std::string plain_path = "/dev/shm/zcm/ipcshm/" + base_ring;
        if (stat(plain_path.c_str(), &st) == 0) {
            std::fprintf(stderr,
                         "zcm_routed: warning: plain ipcshm ring '%s' exists alongside routed "
                         "bus_config; unrouted peers will not communicate with routed lanes\n",
                         plain_path.c_str());
        }
    }

    // Fail loudly at create time if any existing lane ring has stale geometry
    // (without eagerly mapping/mlocking lanes this process may never touch).
    for (const LaneConfig& lc : cfg.lanes) {
        std::string lane_path = "/dev/shm/zcm/ipcshm/" + base_ring + "_" + lc.name;
        struct stat st{};
        if (stat(lane_path.c_str(), &st) == 0 && zcm_ipcshm_expected_region_size) {
            size_t expected = zcm_ipcshm_expected_region_size(lc.mtu, lc.depth);
            if (expected == 0 || static_cast<size_t>(st.st_size) != expected) {
                std::ostringstream oss;
                oss << "IPCSHM lane '" << lc.name << "' size mismatch for '" << lane_path
                    << "': expected " << expected << ", got " << st.st_size
                    << " (remove stale ring with 'rm " << lane_path << "')";
                setErrmsg(opt_errmsg, oss.str());
                return ZCM_ECONNECT;
            }
        }
    }

    std::unique_ptr<zcm_routed> impl(new zcm_routed());
    impl->parent_zcm = z;
    impl->default_lane = cfg.default_lane;
    impl->barrier_channels = std::move(cfg.barrier_channels);

    const std::string mlock_str = unlocked ? "0" : "1";
    for (size_t i = 0; i < cfg.lanes.size(); ++i) {
        std::unique_ptr<zcm_routed::Lane> lane(new zcm_routed::Lane());
        lane->cfg = std::move(cfg.lanes[i]);
        std::ostringstream oss;
        oss << "ipcshm://" << base_ring << "_" << lane->cfg.name
            << "?mtu=" << lane->cfg.mtu << "&depth=" << lane->cfg.depth
            << "&mlock=" << mlock_str << "&lazy_sub_init=1";
        lane->url = oss.str();

        for (const std::string& ch : lane->cfg.channels) impl->exact_routes[ch.c_str()] = i;
        for (const std::string& p : lane->cfg.prefixes) {
            impl->prefix_routes.push_back(zcm_routed::PrefixRoute{p.c_str(), p.size(), i});
        }
        impl->lanes.push_back(std::move(lane));
    }

    *zcm = impl.release();
    return ZCM_EOK;
}

void zcm_routed_destroy(zcm_routed_t* zcm) { delete zcm; }
int zcm_routed_publish(zcm_routed_t* zcm, const char* ch, const uint8_t* data, uint32_t len) { return zcm->publish(ch, data, len); }
zcm_sub_t* zcm_routed_subscribe(zcm_routed_t* zcm, const char* ch, zcm_msg_handler_t cb, void* usr) { return zcm->subscribe(ch, cb, usr, true); }
int zcm_routed_unsubscribe(zcm_routed_t* zcm, zcm_sub_t* sub) { return zcm->unsubscribe(sub, true); }
void zcm_routed_flush(zcm_routed_t* zcm) { zcm->flush(true); }
void zcm_routed_run(zcm_routed_t* zcm) { zcm->run(); }
void zcm_routed_start(zcm_routed_t* zcm) { zcm->start(); }
void zcm_routed_stop(zcm_routed_t* zcm) { zcm->stop(true); }
void zcm_routed_pause(zcm_routed_t* zcm) { zcm->pause(); }
void zcm_routed_resume(zcm_routed_t* zcm) { zcm->resume(); }
int zcm_routed_handle(zcm_routed_t* zcm) { return zcm->handle(); }
int zcm_routed_handle_nonblock(zcm_routed_t* zcm) { return zcm->handleNonblock(); }
void zcm_routed_set_queue_size(zcm_routed_t* zcm, uint32_t n) { zcm->setQueueSize(n, true); }
int zcm_routed_query_drops(zcm_routed_t* zcm, uint64_t* out) { return zcm->queryDrops(out); }
int zcm_routed_write_topology(zcm_routed_t* zcm, const char* name) { return zcm->writeTopology(name); }
zcm_sub_t* zcm_routed_try_subscribe(zcm_routed_t* zcm, const char* ch, zcm_msg_handler_t cb, void* usr) { return zcm->subscribe(ch, cb, usr, false); }
int zcm_routed_try_unsubscribe(zcm_routed_t* zcm, zcm_sub_t* sub) { return zcm->unsubscribe(sub, false); }
int zcm_routed_try_flush(zcm_routed_t* zcm) { return zcm->flush(false); }
int zcm_routed_try_stop(zcm_routed_t* zcm) { return zcm->stop(false); }
int zcm_routed_try_set_queue_size(zcm_routed_t* zcm, uint32_t n) { return zcm->setQueueSize(n, false); }

}  // extern "C"

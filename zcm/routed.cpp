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
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#endif

namespace {

#ifdef __linux__
class ScopedStartAffinity {
    cpu_set_t saved_{};
    bool restored_ = false;

  public:
    ScopedStartAffinity(bool has_target, const cpu_set_t& target)
    {
        if (!has_target) return;
        if (pthread_getaffinity_np(pthread_self(), sizeof(saved_), &saved_) != 0) return;
        bool caller_is_subset = true;
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (CPU_ISSET(cpu, &saved_) && !CPU_ISSET(cpu, &target)) {
                caller_is_subset = false;
                break;
            }
        }
        if (caller_is_subset) return;
        if (pthread_setaffinity_np(pthread_self(), sizeof(target), &target) == 0) {
            restored_ = true;
        }
    }

    ~ScopedStartAffinity()
    {
        if (restored_) {
            pthread_setaffinity_np(pthread_self(), sizeof(saved_), &saved_);
        }
    }
};
#endif

static std::string trim(const std::string& s)
{
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

static bool parseU64(const std::string& s, uint64_t* out)
{
    if (s.empty()) return false;
    uint64_t val = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c < '0' || c > '9') return false;
        uint64_t next = val * 10 + static_cast<uint64_t>(c - '0');
        if (next < val) return false;
        val = next;
    }
    *out = val;
    return true;
}

static bool parseBool(const std::string& s, bool* out)
{
    if (s == "true" || s == "1" || s == "yes") {
        *out = true;
        return true;
    }
    if (s == "false" || s == "0" || s == "no") {
        *out = false;
        return true;
    }
    return false;
}

static bool isPow2(uint64_t v)
{
    return v != 0 && (v & (v - 1)) == 0;
}

static bool isValidLaneName(const std::string& name)
{
    if (name.empty()) return false;
    for (size_t i = 0; i < name.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(name[i]);
        if (!std::isalnum(c) && c != '_' && c != '-') return false;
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
    if (copy) {
        std::memcpy(copy, msg.c_str(), msg.size() + 1);
    }
    *opt_errmsg = copy;
}

struct CStrHash {
    size_t operator()(const char* s) const noexcept
    {
        // FNV-1a 64-bit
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
    bool has_mtu = false;
    bool has_depth = false;
    uint64_t mtu = 0;
    uint64_t depth = 0;
    uint32_t min_queue_size = 256;
    bool reliable_send = false;
    std::vector<std::string> channels;
    std::vector<std::string> prefixes;
};

struct RoutedConfig {
    std::vector<LaneConfig> lanes;
    size_t default_lane = 0;
    std::unordered_set<std::string> barrier_channels;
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

    LaneConfig* current = nullptr;
    std::unordered_set<std::string> seen_names;
    std::string raw_line;
    size_t line_no = 0;

    while (std::getline(in, raw_line)) {
        ++line_no;
        size_t comment = raw_line.find_first_of("#;");
        if (comment != std::string::npos) raw_line.erase(comment);
        std::string line = trim(raw_line);
        if (line.empty()) continue;

        if (line.front() == '[' && line.back() == ']') {
            std::string header = trim(line.substr(1, line.size() - 2));
            const std::string prefix = "lane:";
            if (header.compare(0, prefix.size(), prefix) != 0) {
                *err = path + ":" + std::to_string(line_no) + ": invalid section [" + header + "]";
                return false;
            }
            std::string lane_name = trim(header.substr(prefix.size()));
            if (!isValidLaneName(lane_name)) {
                *err = path + ":" + std::to_string(line_no) + ": invalid lane name '" + lane_name + "'";
                return false;
            }
            if (!seen_names.insert(lane_name).second) {
                *err = path + ":" + std::to_string(line_no) + ": duplicate lane '" + lane_name + "'";
                return false;
            }
            if (out->lanes.size() >= 64) {
                *err = path + ":" + std::to_string(line_no) + ": at most 64 lanes are supported";
                return false;
            }
            LaneConfig cfg;
            cfg.name = lane_name;
            out->lanes.push_back(cfg);
            current = &out->lanes.back();
            continue;
        }

        size_t eq = line.find('=');
        if (eq == std::string::npos) {
            *err = path + ":" + std::to_string(line_no) + ": expected key = value";
            return false;
        }
        std::string key = trim(line.substr(0, eq));
        std::string val = trim(line.substr(eq + 1));

        if (!current) {
            if (key == "barrier_channel") {
                if (val.empty()) {
                    *err = path + ":" + std::to_string(line_no) + ": empty barrier_channel";
                    return false;
                }
                out->barrier_channels.insert(val);
            } else {
                *err = path + ":" + std::to_string(line_no) + ": unknown global key '" + key + "'";
                return false;
            }
            continue;
        }

        if (key == "default") {
            if (!parseBool(val, &current->is_default)) {
                *err = path + ":" + std::to_string(line_no) + ": invalid bool for default";
                return false;
            }
        } else if (key == "inherit_primary") {
            if (!parseBool(val, &current->inherit_primary)) {
                *err = path + ":" + std::to_string(line_no) + ": invalid bool for inherit_primary";
                return false;
            }
        } else if (key == "preopen") {
            if (!parseBool(val, &current->preopen)) {
                *err = path + ":" + std::to_string(line_no) + ": invalid bool for preopen";
                return false;
            }
        } else if (key == "mtu") {
            if (!parseU64(val, &current->mtu) || current->mtu == 0) {
                *err = path + ":" + std::to_string(line_no) + ": invalid mtu";
                return false;
            }
            current->has_mtu = true;
        } else if (key == "depth") {
            if (!parseU64(val, &current->depth) || !isPow2(current->depth)) {
                *err = path + ":" + std::to_string(line_no) + ": depth must be a power of 2";
                return false;
            }
            current->has_depth = true;
        } else if (key == "queue_size") {
            uint64_t q = 0;
            if (!parseU64(val, &q) || q == 0 || q > 1000000) {
                *err = path + ":" + std::to_string(line_no) + ": invalid queue_size";
                return false;
            }
            current->min_queue_size = static_cast<uint32_t>(q);
        } else if (key == "reliable_send") {
            if (!parseBool(val, &current->reliable_send)) {
                *err = path + ":" + std::to_string(line_no) + ": invalid bool for reliable_send";
                return false;
            }
        } else if (key == "match_channel") {
            if (val.empty()) {
                *err = path + ":" + std::to_string(line_no) + ": empty match_channel";
                return false;
            }
            current->channels.push_back(val);
        } else if (key == "match_prefix") {
            if (val.empty()) {
                *err = path + ":" + std::to_string(line_no) + ": empty match_prefix";
                return false;
            }
            current->prefixes.push_back(val);
        } else {
            *err = path + ":" + std::to_string(line_no) + ": unknown lane key '" + key + "'";
            return false;
        }
    }

    if (out->lanes.empty()) {
        *err = path + ": bus_config must declare at least one [lane:<name>] section";
        return false;
    }

    size_t default_count = 0;
    for (size_t i = 0; i < out->lanes.size(); ++i) {
        LaneConfig& lane = out->lanes[i];
        if (lane.is_default) {
            out->default_lane = i;
            ++default_count;
        }
        if (lane.inherit_primary || !lane.has_mtu) lane.mtu = primary_mtu;
        if (lane.inherit_primary || !lane.has_depth) lane.depth = primary_depth;
        if (!isPow2(lane.depth)) {
            *err = path + ": lane '" + lane.name + "' resolved depth is not a power of 2";
            return false;
        }
    }
    if (default_count != 1) {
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
        bool receiving = false;
        bool started = false;
        std::atomic<bool> has_activity{false};
        std::atomic<bool> sender_started{false};
        std::mutex send_mutex;
    };

    struct RoutedSub;
    struct LaneBinding {
        RoutedSub* owner_sub = nullptr;
        size_t lane_idx = 0;
        zcm_t* lane_zcm = nullptr;
        zcm_sub_t* lane_sub = nullptr;
    };

    struct PendingBarrier {
        std::string payload;
        uint64_t mask;
        PendingBarrier(std::string p, uint64_t m) : payload(std::move(p)), mask(m) {}
    };

    struct RoutedSub {
        zcm_sub_t base;  // Must be first so &base casts cleanly to/from RoutedSub*
        zcm_routed* router = nullptr;
        zcm_t* parent_zcm = nullptr;
        zcm_msg_handler_t user_cb = nullptr;
        void* user_usr = nullptr;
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
    // Owned string storage declared before const char* lookup maps/sets so it
    // outlives them during destruction. Immutable after zcm_routed_try_create().
    std::vector<std::unique_ptr<Lane>> lanes;
    std::vector<std::string> barrier_storage;
    size_t default_lane = 0;
    std::unordered_map<const char*, size_t, CStrHash, CStrEq> exact_routes;
    std::vector<PrefixRoute> prefix_routes;
    std::unordered_set<const char*, CStrHash, CStrEq> barrier_channels;

    std::mutex lanes_mutex;
    bool started = false;
    bool paused = false;
    uint32_t user_queue_size = 0;
    std::unordered_set<RoutedSub*> active_subs;
    std::vector<RoutedSub*> orphan_subs;
#ifdef __linux__
    bool has_start_affinity = false;
    cpu_set_t start_affinity{};
#endif

    std::mutex run_mutex;
    std::condition_variable run_cv;
    bool running = false;

    bool isBarrierChannel(const char* channel) const
    {
        return !barrier_channels.empty() && barrier_channels.count(channel) > 0;
    }

    size_t routeChannel(const char* channel) const
    {
        auto it = exact_routes.find(channel);
        if (it != exact_routes.end()) return it->second;
        const char c0 = channel[0];
        for (size_t i = 0; i < prefix_routes.size(); ++i) {
            const PrefixRoute& pfx = prefix_routes[i];
            if (pfx.ptr[0] == c0 && std::strncmp(channel, pfx.ptr, pfx.len) == 0) {
                return pfx.lane;
            }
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
                ZCM_DEBUG("zcm_routed: failed to open lane '%s' (%s): %s",
                          lane.cfg.name.c_str(), lane.url.c_str(), err ? err : zcm_strerrno(rc));
                if (err) std::free(err);
                lane.zcm = nullptr;
                return nullptr;
            }
            uint32_t q = std::max(user_queue_size, lane.cfg.min_queue_size);
            zcm_set_queue_size(lane.zcm, q);
            if (paused) zcm_pause(lane.zcm);
            lane.fast_zcm.store(lane.zcm, std::memory_order_release);
        }
        if (for_recv) {
            lane.receiving = true;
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

        if (!rsub->multi_lane) {
            zcm_recv_buf_t forwarded = *rbuf;
            forwarded.zcm = rsub->parent_zcm;
            rsub->user_cb(&forwarded, channel, rsub->user_usr);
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
                    if (rsub->pending_barriers.size() >= 64) {
                        rsub->pending_barriers.pop_front();
                    }
                    rsub->pending_barriers.push_back(PendingBarrier{payload, 0});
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
        zcm_recv_buf_t forwarded = *rbuf;
        forwarded.zcm = rsub->parent_zcm;
        rsub->user_cb(&forwarded, channel, rsub->user_usr);
    }

    int publishToLane(size_t idx, const char* channel, const uint8_t* data, uint32_t len)
    {
        Lane& lane = *lanes[idx];
        auto publish_with_reliability = [&](zcm_t* lz) -> int {
            if (!lane.cfg.reliable_send) {
                return zcm_publish(lz, channel, data, len);
            }
            std::lock_guard<std::mutex> slk(lane.send_mutex);
            int rc = zcm_publish(lz, channel, data, len);
            if (rc == ZCM_EAGAIN) {
                // Drain only the send queue (never touches recv/dispatch or Python GIL).
                zcm_blocking_flush_send(static_cast<zcm_blocking_t*>(lz->impl));
                rc = zcm_publish(lz, channel, data, len);
            }
            return rc;
        };

        // Steady-state fast path: lane is already open and ZeroCM_sender is running,
        // so publishing avoids lanes_mutex entirely (never blocked by a concurrent
        // subscribe() opening/mlocking another lane).
        zcm_t* fast = lane.fast_zcm.load(std::memory_order_acquire);
        if (fast && lane.sender_started.load(std::memory_order_acquire)) {
            lane.has_activity.store(true, std::memory_order_relaxed);
            return publish_with_reliability(fast);
        }

        zcm_t* lane_zcm = nullptr;
#ifdef __linux__
        bool apply_start_aff = false;
        cpu_set_t start_aff{};
#endif
        {
            std::lock_guard<std::mutex> lk(lanes_mutex);
            lane_zcm = ensureLaneLocked(idx, false);
            if (!lane_zcm) return ZCM_ECONNECT;
            lane.has_activity.store(true, std::memory_order_release);
#ifdef __linux__
            if (has_start_affinity && !lane.sender_started.load(std::memory_order_acquire)) {
                apply_start_aff = true;
                start_aff = start_affinity;
            }
#endif
        }
        if (!lane.sender_started.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> slk(lane.send_mutex);
            if (!lane.sender_started.load(std::memory_order_relaxed)) {
#ifdef __linux__
                ScopedStartAffinity guard(apply_start_aff, start_aff);
#endif
                int rc = zcm_publish(lane_zcm, channel, data, len);
                if (rc == ZCM_EAGAIN && lane.cfg.reliable_send) {
                    zcm_blocking_flush_send(static_cast<zcm_blocking_t*>(lane_zcm->impl));
                    rc = zcm_publish(lane_zcm, channel, data, len);
                }
                if (rc == ZCM_EOK) {
                    lane.sender_started.store(true, std::memory_order_release);
                }
                return rc;
            }
        }
        return publish_with_reliability(lane_zcm);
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

    // Reap any partially-subscribed RoutedSubs whose nonblocking rollback got EAGAIN.
    // Caller must hold lanes_mutex.
    void drainOrphansLocked(bool blocking)
    {
        size_t write_idx = 0;
        for (size_t i = 0; i < orphan_subs.size(); ++i) {
            RoutedSub* rsub = orphan_subs[i];
            bool all_done = true;
            for (size_t j = 0; j < rsub->bindings.size(); ++j) {
                LaneBinding& b = rsub->bindings[j];
                if (!b.lane_sub) continue;
                int rc = blocking
                    ? zcm_unsubscribe(b.lane_zcm, b.lane_sub)
                    : zcm_try_unsubscribe(b.lane_zcm, b.lane_sub);
                if (rc == ZCM_EAGAIN) {
                    all_done = false;
                } else {
                    b.lane_sub = nullptr;
                }
            }
            if (all_done) {
                delete rsub;
            } else {
                orphan_subs[write_idx++] = rsub;
            }
        }
        orphan_subs.resize(write_idx);
    }

    zcm_sub_t* subscribe(const char* channel, zcm_msg_handler_t cb, void* usr, bool blocking)
    {
        if (!channel || !cb) return nullptr;
        std::string ch(channel);

        std::unique_lock<std::mutex> lk(lanes_mutex, std::defer_lock);
        if (blocking) {
            lk.lock();
        } else if (!lk.try_lock()) {
            return nullptr;
        }
        if (!orphan_subs.empty()) drainOrphansLocked(blocking);

        std::unique_ptr<RoutedSub> rsub(new RoutedSub());
        std::memset(&rsub->base, 0, sizeof(rsub->base));
        std::strncpy(rsub->base.channel, channel, ZCM_CHANNEL_MAXLEN);
        rsub->base.channel[ZCM_CHANNEL_MAXLEN] = '\0';
        rsub->base.callback = cb;
        rsub->base.usr = usr;
        rsub->router = this;
        rsub->parent_zcm = parent_zcm;
        rsub->user_cb = cb;
        rsub->user_usr = usr;

        // Match-nothing regexes used by zcm-bridge / bridge launchers when one direction is disabled.
        if (ch == "(a^)" || ch == "(^$)") {
            rsub->base.regex = 1;
            RoutedSub* raw = rsub.release();
            active_subs.insert(raw);
            return &raw->base;
        }

        const bool literal = isLiteralChannel(ch) && !isBarrierChannel(channel);
        rsub->base.regex = literal ? 0 : 1;

        std::vector<size_t> target_lanes;
        if (literal) {
            target_lanes.push_back(routeChannel(channel));
        } else {
            for (size_t i = 0; i < lanes.size(); ++i) target_lanes.push_back(i);
        }

        rsub->multi_lane = target_lanes.size() > 1;
        rsub->bindings.resize(target_lanes.size());
        for (size_t k = 0; k < target_lanes.size(); ++k) {
            size_t idx = target_lanes[k];
            // Open without starting recv threads yet so zcm_subscribe() invokes
            // recvmsg_enable() (snapping the ipcshm reader cursor to head) before
            // the receiver thread begins consuming messages.
            zcm_t* lz = ensureLaneLocked(idx, false);
            if (!lz) {
                return nullptr;
            }
            rsub->bindings[k].owner_sub = rsub.get();
            rsub->bindings[k].lane_idx = idx;
            rsub->bindings[k].lane_zcm = lz;
            rsub->subscribed_mask |= (uint64_t(1) << idx);
        }

        for (size_t k = 0; k < rsub->bindings.size(); ++k) {
            LaneBinding& b = rsub->bindings[k];
            zcm_sub_t* sub = blocking
                ? zcm_subscribe(b.lane_zcm, channel, &onLaneMessage, &b)
                : zcm_try_subscribe(b.lane_zcm, channel, &onLaneMessage, &b);
            if (!sub) {
                // Roll back any subscriptions registered so far without spinning on EAGAIN
                // (spinning while holding Python's GIL would deadlock a lane handler waiting on GIL).
                rsub->cancelled.store(true, std::memory_order_release);
                bool all_unsub = true;
                for (size_t j = 0; j < k; ++j) {
                    LaneBinding& prev = rsub->bindings[j];
                    if (!prev.lane_sub) continue;
                    int rc = blocking
                        ? zcm_unsubscribe(prev.lane_zcm, prev.lane_sub)
                        : zcm_try_unsubscribe(prev.lane_zcm, prev.lane_sub);
                    if (rc == ZCM_EAGAIN) {
                        all_unsub = false;
                    } else {
                        prev.lane_sub = nullptr;
                    }
                }
                if (!all_unsub) {
                    orphan_subs.push_back(rsub.release());
                }
                return nullptr;
            }
            b.lane_sub = sub;
        }

        for (size_t k = 0; k < rsub->bindings.size(); ++k) {
            ensureLaneLocked(rsub->bindings[k].lane_idx, true);
        }

        RoutedSub* raw = rsub.release();
        active_subs.insert(raw);
        return &raw->base;
    }

    int unsubscribe(zcm_sub_t* sub, bool blocking)
    {
        if (!sub) return ZCM_EINVALID;
        RoutedSub* rsub = reinterpret_cast<RoutedSub*>(sub);

        std::unique_lock<std::mutex> lk(lanes_mutex, std::defer_lock);
        if (blocking) {
            lk.lock();
        } else if (!lk.try_lock()) {
            return ZCM_EAGAIN;
        }
        if (!orphan_subs.empty()) drainOrphansLocked(blocking);

        if (active_subs.find(rsub) == active_subs.end()) {
            return ZCM_EINVALID;
        }

        if (blocking) {
            active_subs.erase(rsub);
            lk.unlock();
            int first_err = ZCM_EOK;
            for (size_t i = 0; i < rsub->bindings.size(); ++i) {
                LaneBinding& b = rsub->bindings[i];
                if (b.lane_sub) {
                    int rc = zcm_unsubscribe(b.lane_zcm, b.lane_sub);
                    if (rc != ZCM_EOK && first_err == ZCM_EOK) first_err = rc;
                    b.lane_sub = nullptr;
                }
            }
            delete rsub;
            return first_err;
        }

        // Nonblocking path (Cython GIL): unsubscribe incrementally so partial
        // progress is preserved if another lane returns ZCM_EAGAIN.
        for (size_t i = 0; i < rsub->bindings.size(); ++i) {
            LaneBinding& b = rsub->bindings[i];
            if (!b.lane_sub) continue;
            int rc = zcm_try_unsubscribe(b.lane_zcm, b.lane_sub);
            if (rc == ZCM_EAGAIN) return ZCM_EAGAIN;
            if (rc != ZCM_EOK) return rc;
            b.lane_sub = nullptr;
        }
        active_subs.erase(rsub);
        delete rsub;
        return ZCM_EOK;
    }

    void start()
    {
        std::lock_guard<std::mutex> lk(lanes_mutex);
#ifdef __linux__
        if (pthread_getaffinity_np(pthread_self(), sizeof(start_affinity), &start_affinity) == 0) {
            has_start_affinity = true;
        }
#endif
        started = true;
        for (size_t i = 0; i < lanes.size(); ++i) {
            Lane& lane = *lanes[i];
            if (lane.cfg.preopen && !lane.zcm) {
                // Map/mlock real-time lanes during startup without starting any
                // receiver or sender threads, eliminating first-publish page faults.
                ensureLaneLocked(i, false);
            }
            if (lane.zcm && lane.receiving && !lane.started) {
                zcm_start(lane.zcm);
                lane.started = true;
                lane.has_activity.store(true, std::memory_order_release);
            }
        }
    }

    void run()
    {
        {
            std::lock_guard<std::mutex> rlk(run_mutex);
            running = true;
        }
        start();
        std::unique_lock<std::mutex> rlk(run_mutex);
        run_cv.wait(rlk, [this]() { return !running; });
    }

    int stop(bool blocking)
    {
        std::vector<zcm_t*> to_stop;
        {
            std::unique_lock<std::mutex> lk(lanes_mutex, std::defer_lock);
            if (blocking) {
                lk.lock();
            } else if (!lk.try_lock()) {
                return ZCM_EAGAIN;
            }
            if (!orphan_subs.empty()) drainOrphansLocked(blocking);

            if (!blocking) {
                for (size_t i = 0; i < lanes.size(); ++i) {
                    Lane& lane = *lanes[i];
                    if (lane.zcm && (lane.started || lane.has_activity.load(std::memory_order_acquire))) {
                        int rc = zcm_try_stop(lane.zcm);
                        if (rc == ZCM_EAGAIN) return ZCM_EAGAIN;
                        lane.started = false;
                        lane.has_activity.store(false, std::memory_order_release);
                        lane.sender_started.store(false, std::memory_order_release);
                    }
                }
                started = false;
            } else {
                started = false;
                for (size_t i = 0; i < lanes.size(); ++i) {
                    Lane& lane = *lanes[i];
                    if (lane.zcm && (lane.started || lane.has_activity.load(std::memory_order_acquire))) {
                        to_stop.push_back(lane.zcm);
                        lane.started = false;
                        lane.has_activity.store(false, std::memory_order_release);
                        lane.sender_started.store(false, std::memory_order_release);
                    }
                }
            }
        }

        if (blocking) {
            for (size_t i = 0; i < to_stop.size(); ++i) {
                zcm_stop(to_stop[i]);
            }
        }

        {
            std::lock_guard<std::mutex> rlk(run_mutex);
            running = false;
        }
        run_cv.notify_all();
        return ZCM_EOK;
    }

    void pause()
    {
        std::lock_guard<std::mutex> lk(lanes_mutex);
        paused = true;
        for (size_t i = 0; i < lanes.size(); ++i) {
            if (lanes[i]->zcm) zcm_pause(lanes[i]->zcm);
        }
    }

    void resume()
    {
        std::lock_guard<std::mutex> lk(lanes_mutex);
        paused = false;
        for (size_t i = 0; i < lanes.size(); ++i) {
            if (lanes[i]->zcm) zcm_resume(lanes[i]->zcm);
        }
    }

    int flush(bool blocking)
    {
        std::vector<std::pair<zcm_t*, bool>> active;
        {
            std::unique_lock<std::mutex> lk(lanes_mutex, std::defer_lock);
            if (blocking) {
                lk.lock();
            } else if (!lk.try_lock()) {
                return ZCM_EAGAIN;
            }
            for (size_t i = 0; i < lanes.size(); ++i) {
                if (lanes[i]->zcm) {
                    active.push_back(std::make_pair(lanes[i]->zcm, lanes[i]->receiving));
                }
            }
        }
        for (size_t i = 0; i < active.size(); ++i) {
            if (blocking) {
                zcm_flush(active[i].first);
            } else if (!active[i].second) {
                zcm_blocking_flush_send(static_cast<zcm_blocking_t*>(active[i].first->impl));
            } else {
                int rc = zcm_try_flush(active[i].first);
                if (rc != ZCM_EOK) return rc;
            }
        }
        return ZCM_EOK;
    }

    int setQueueSize(uint32_t numMsgs, bool blocking)
    {
        std::vector<std::pair<zcm_t*, uint32_t>> targets;
        {
            std::unique_lock<std::mutex> lk(lanes_mutex, std::defer_lock);
            if (blocking) {
                lk.lock();
            } else if (!lk.try_lock()) {
                return ZCM_EAGAIN;
            }
            if (!blocking) {
                for (size_t i = 0; i < lanes.size(); ++i) {
                    Lane& lane = *lanes[i];
                    if (lane.zcm) {
                        uint32_t eff = std::max(numMsgs, lane.cfg.min_queue_size);
                        int rc = zcm_try_set_queue_size(lane.zcm, eff);
                        if (rc != ZCM_EOK) return rc;
                    }
                }
                user_queue_size = numMsgs;
                return ZCM_EOK;
            }
            user_queue_size = numMsgs;
            for (size_t i = 0; i < lanes.size(); ++i) {
                Lane& lane = *lanes[i];
                if (lane.zcm) {
                    targets.push_back(std::make_pair(lane.zcm, std::max(numMsgs, lane.cfg.min_queue_size)));
                }
            }
        }
        for (size_t i = 0; i < targets.size(); ++i) {
            zcm_set_queue_size(targets[i].first, targets[i].second);
        }
        return ZCM_EOK;
    }

    int handle()
    {
        zcm_t* single = nullptr;
        {
            std::lock_guard<std::mutex> lk(lanes_mutex);
            for (size_t i = 0; i < lanes.size(); ++i) {
                if (lanes[i]->zcm && lanes[i]->receiving) {
                    if (single) return ZCM_EUNIMPL;
                    single = lanes[i]->zcm;
                }
            }
        }
        if (!single) return ZCM_EAGAIN;
        return zcm_handle(single);
    }

    int handleNonblock()
    {
        std::vector<zcm_t*> receivers;
        {
            std::lock_guard<std::mutex> lk(lanes_mutex);
            for (size_t i = 0; i < lanes.size(); ++i) {
                if (lanes[i]->zcm && lanes[i]->receiving) {
                    receivers.push_back(lanes[i]->zcm);
                }
            }
        }
        int best = ZCM_EAGAIN;
        for (size_t i = 0; i < receivers.size(); ++i) {
            int rc = zcm_handle_nonblock(receivers[i]);
            if (rc == ZCM_EOK) best = ZCM_EOK;
            else if (rc != ZCM_EAGAIN && best != ZCM_EOK) best = rc;
        }
        return best;
    }

    int queryDrops(uint64_t* out_drops)
    {
        if (!out_drops) return ZCM_EINVALID;
        std::vector<zcm_t*> receivers;
        {
            std::lock_guard<std::mutex> lk(lanes_mutex);
            for (size_t i = 0; i < lanes.size(); ++i) {
                if (lanes[i]->zcm && lanes[i]->receiving) {
                    receivers.push_back(lanes[i]->zcm);
                }
            }
        }
        uint64_t total = 0;
        for (size_t i = 0; i < receivers.size(); ++i) {
            uint64_t d = 0;
            int rc = zcm_query_drops(receivers[i], &d);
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
        for (size_t i = 0; i < lanes.size(); ++i) {
            if (lanes[i]->zcm) {
                std::string lane_name = std::string(name) + "_" + lanes[i]->cfg.name;
                int r = zcm_write_topology(lanes[i]->zcm, lane_name.c_str());
                if (r != ZCM_EOK) rc = r;
            }
        }
        return rc;
    }

    ~zcm_routed()
    {
        stop(true);
        drainOrphansLocked(true);
        for (auto it = active_subs.begin(); it != active_subs.end(); ++it) {
            RoutedSub* rsub = *it;
            for (size_t i = 0; i < rsub->bindings.size(); ++i) {
                if (rsub->bindings[i].lane_sub) {
                    zcm_unsubscribe(rsub->bindings[i].lane_zcm, rsub->bindings[i].lane_sub);
                }
            }
            delete rsub;
        }
        active_subs.clear();
        for (size_t i = 0; i < lanes.size(); ++i) {
            if (lanes[i]->zcm) {
                zcm_destroy(lanes[i]->zcm);
                lanes[i]->zcm = nullptr;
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

    uint64_t primary_mtu = 4096;
    uint64_t primary_depth = 128;
    bool unlocked = false;
    std::string config_path;

    zcm_url_opts_t* opts = zcm_url_opts(url);
    for (size_t i = 0; i < opts->numopts; ++i) {
        const char* k = opts->name[i];
        const char* v = opts->value[i];
        if (!k || !v) continue;
        if (std::strcmp(k, "bus_config") == 0) {
            config_path = v;
        } else if (std::strcmp(k, "mtu") == 0) {
            uint64_t tmp = 0;
            if (parseU64(v, &tmp) && tmp > 0) primary_mtu = tmp;
        } else if (std::strcmp(k, "depth") == 0) {
            uint64_t tmp = 0;
            if (parseU64(v, &tmp) && tmp > 0) primary_depth = tmp;
        } else if (std::strcmp(k, "mlock") == 0) {
            uint64_t tmp = 1;
            if (parseU64(v, &tmp) && tmp == 0) unlocked = true;
        }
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

    std::unique_ptr<zcm_routed> impl(new zcm_routed());
    impl->parent_zcm = z;
    impl->default_lane = cfg.default_lane;
    impl->barrier_storage.reserve(cfg.barrier_channels.size());
    for (auto it = cfg.barrier_channels.begin(); it != cfg.barrier_channels.end(); ++it) {
        impl->barrier_storage.push_back(*it);
    }
    for (size_t i = 0; i < impl->barrier_storage.size(); ++i) {
        impl->barrier_channels.insert(impl->barrier_storage[i].c_str());
    }

    const std::string mlock_str = unlocked ? "0" : "1";
    for (size_t i = 0; i < cfg.lanes.size(); ++i) {
        std::unique_ptr<zcm_routed::Lane> lane(new zcm_routed::Lane());
        lane->cfg = cfg.lanes[i];
        std::ostringstream oss;
        oss << "ipcshm://" << base_ring << "_" << lane->cfg.name
            << "?mtu=" << lane->cfg.mtu
            << "&depth=" << lane->cfg.depth
            << "&mlock=" << mlock_str;
        lane->url = oss.str();

        for (size_t j = 0; j < lane->cfg.channels.size(); ++j) {
            impl->exact_routes[lane->cfg.channels[j].c_str()] = i;
        }
        for (size_t j = 0; j < lane->cfg.prefixes.size(); ++j) {
            const std::string& p = lane->cfg.prefixes[j];
            impl->prefix_routes.push_back(zcm_routed::PrefixRoute{p.c_str(), p.size(), i});
        }
        impl->lanes.push_back(std::move(lane));
    }

    *zcm = impl.release();
    return ZCM_EOK;
}

void zcm_routed_destroy(zcm_routed_t* zcm) { delete zcm; }

int zcm_routed_publish(zcm_routed_t* zcm, const char* channel, const uint8_t* data, uint32_t len)
{ return zcm->publish(channel, data, len); }

zcm_sub_t* zcm_routed_subscribe(zcm_routed_t* zcm, const char* channel, zcm_msg_handler_t cb, void* usr)
{ return zcm->subscribe(channel, cb, usr, true); }

int zcm_routed_unsubscribe(zcm_routed_t* zcm, zcm_sub_t* sub)
{ return zcm->unsubscribe(sub, true); }

void zcm_routed_flush(zcm_routed_t* zcm) { zcm->flush(true); }
void zcm_routed_run(zcm_routed_t* zcm) { zcm->run(); }
void zcm_routed_start(zcm_routed_t* zcm) { zcm->start(); }
void zcm_routed_stop(zcm_routed_t* zcm) { zcm->stop(true); }
void zcm_routed_pause(zcm_routed_t* zcm) { zcm->pause(); }
void zcm_routed_resume(zcm_routed_t* zcm) { zcm->resume(); }
int  zcm_routed_handle(zcm_routed_t* zcm) { return zcm->handle(); }
int  zcm_routed_handle_nonblock(zcm_routed_t* zcm) { return zcm->handleNonblock(); }
void zcm_routed_set_queue_size(zcm_routed_t* zcm, uint32_t numMsgs) { zcm->setQueueSize(numMsgs, true); }
int  zcm_routed_query_drops(zcm_routed_t* zcm, uint64_t* out_drops) { return zcm->queryDrops(out_drops); }
int  zcm_routed_write_topology(zcm_routed_t* zcm, const char* name) { return zcm->writeTopology(name); }

zcm_sub_t* zcm_routed_try_subscribe(zcm_routed_t* zcm, const char* channel, zcm_msg_handler_t cb, void* usr)
{ return zcm->subscribe(channel, cb, usr, false); }

int zcm_routed_try_unsubscribe(zcm_routed_t* zcm, zcm_sub_t* sub)
{ return zcm->unsubscribe(sub, false); }

int zcm_routed_try_flush(zcm_routed_t* zcm)
{ return zcm->flush(false); }

int zcm_routed_try_stop(zcm_routed_t* zcm)
{ return zcm->stop(false); }

int zcm_routed_try_set_queue_size(zcm_routed_t* zcm, uint32_t numMsgs)
{ return zcm->setQueueSize(numMsgs, false); }

}  // extern "C"

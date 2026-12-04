#include <atomic>
#include <mutex>

#include "zcm/transport.h"
#include "zcm/transport_registrar.h"
#include "zcm/transport_register.hpp"
#include "zcm/transport/lockfree/lf_bcast.h"
#include "zcm/transport/lockfree/lf_shm.h"
#include "zcm/transport/lockfree/lf_util.h"
#include "zcm/util/debug.h"
#include "util/TimeUtil.hpp"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cinttypes>
#include <cassert>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <stdarg.h>

#define ZCM_TRANS_NAME TransportIpcShm
#define DEFAULT_MSG_PAYLOAD_SZ 4096
#define DEFAULT_DEPTH 128

typedef struct Msg Msg;
struct __attribute__((aligned(256))) Msg
{
    u64  size;
    char channel[ZCM_CHANNEL_MAXLEN+1];

    __attribute__((aligned(256))) u8 payload[];
};
static_assert(alignof(Msg) == 256, "");
static_assert(sizeof(Msg) == 256, "");

static inline bool parse_u64(const char *s, uint64_t *_num)
{
    uint64_t num = 0;
    while (1) {
        char c = *s++;
        if (!c) break;
        if (!('0' <= c && c <= '9')) return false; // not a decimal digit

        uint64_t next_num = 10*num + (uint64_t)(c-'0');
        if (next_num < num) return false; // overflow!
        num = next_num;
    }

    *_num = num;
    return true;
}

static inline char *sprintf_alloc(const char *fmt, ...)
{
    va_list va1, va2;
    va_start(va1, fmt);
    va_copy(va2, va1);

    size_t n = vsnprintf(NULL, 0, fmt, va1);
    char  *buf = (char*)malloc(n+1);
    vsprintf(buf, fmt, va2);

    va_end(va2);
    va_end(va1);
    return buf;
}

static inline uint64_t ipcshm_random_nonce(void)
{
    uint64_t r = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = read(fd, &r, sizeof(r));
        close(fd);
        if (n == (ssize_t)sizeof(r)) return r;
    }
    return (uint64_t)TimeUtil::utime() ^ ((uint64_t)(uintptr_t)&r << 12) ^ (uint64_t)getpid();
}

extern "C" size_t zcm_ipcshm_expected_region_size(uint64_t mtu, uint64_t depth)
{
    size_t msg_maxsz = LF_ALIGN_UP(sizeof(Msg) + (size_t)mtu, alignof(Msg));
    size_t region_size = 0, region_align = 0;
    if (!lf_bcast_footprint((size_t)depth, msg_maxsz, alignof(Msg), &region_size, &region_align)) {
        return 0;
    }
    size_t page_size = (size_t)getpagesize();
    return LF_ALIGN_UP(region_size, page_size);
}

struct ZCM_TRANS_CLASSNAME : public zcm_trans_t
{
    lf_bcast_t *bcast = nullptr;
    lf_bcast_sub_t sub[1] = {{}};
    bool lazy_sub_init = false;
    std::atomic<int> sub_state{0};
    std::mutex sub_init_mutex;

    Msg *recv = nullptr;

    size_t msg_payload_sz = DEFAULT_MSG_PAYLOAD_SZ;
    size_t msg_align = alignof(Msg);
    size_t queue_depth = DEFAULT_DEPTH;

    void *mem = nullptr;
    size_t shm_size = 0;

    ZCM_TRANS_CLASSNAME(zcm_url_t *url, char **errmsg)
    {
        // Base class properties we're required to set
        trans_type = ZCM_BLOCKING;
        vtbl = &methods;

        ZCM_DEBUG("Init ipcshm:");

        const char *region_name = zcm_url_address(url);
        if (!region_name[0]) region_name = "default";

        ZCM_DEBUG("  address='%s'", region_name);

        // Process any url options
        zcm_url_opts_t *opts = zcm_url_opts(url);
        for (size_t i = 0; i < opts->numopts; i++) {
            ZCM_DEBUG("  %s='%s'", opts->name[i], opts->value[i]);
        }

        int shm_open_flags = LF_SHM_FLAG_MLOCK; // mlock by default unless explicitly disabled
        for (size_t i = 0; i < opts->numopts; i++) {
            u64 tmp;
            if (0 == strcmp(opts->name[i], "mtu")) {
                if (parse_u64(opts->value[i], &tmp)) {
                    ZCM_DEBUG("Setting mtu=%" PRIu64, tmp);
                    msg_payload_sz = tmp;
                }
            }
            if (0 == strcmp(opts->name[i], "depth")) {
                if (parse_u64(opts->value[i], &tmp)) {
                    ZCM_DEBUG("Setting queue_depth=%" PRIu64, tmp);
                    queue_depth = tmp;
                }
            }
            if (0 == strcmp(opts->name[i], "mlock")) {
                if (parse_u64(opts->value[i], &tmp)) {
                    if (tmp == 0) {
                        ZCM_DEBUG("Disabling mlock");
                        shm_open_flags &= ~LF_SHM_FLAG_MLOCK;
                    }
                }
            }
            if (0 == strcmp(opts->name[i], "lazy_sub_init")) {
                if (parse_u64(opts->value[i], &tmp) && tmp != 0) {
                    lazy_sub_init = true;
                }
            }
        }

        // Create or join the shm region
        size_t msg_maxsz = sizeof(Msg) + msg_payload_sz;
        msg_maxsz = LF_ALIGN_UP(msg_maxsz, msg_align);

        size_t region_size, region_align;
        if (!lf_bcast_footprint(queue_depth, msg_maxsz, msg_align, &region_size, &region_align)) {
            *errmsg = sprintf_alloc("IPCSHM invalid parameters (depth=%zu must be a power of 2, mtu=%zu)",
                                    queue_depth, msg_payload_sz);
            return;
        }

        size_t page_size = getpagesize();
        assert(LF_IS_POW2(page_size)); // Sanity or paranoia..
        region_size = LF_ALIGN_UP(region_size, page_size);

        char region_path[PATH_MAX+1];
        snprintf(region_path, sizeof(region_path), "/dev/shm/zcm/ipcshm/%s", region_name);
        region_path[PATH_MAX] = 0;

        // Fast path: join an already-published, fully initialized region.
        // Slow path: initialize a private temp file and publish it atomically via
        // link(2) so concurrent openers never observe a zero-sized or half-init segment.
        int errcode = 0;
        mem = lf_shm_open(region_path, shm_open_flags, &shm_size, &errcode);
        if (!mem && errcode == LF_SHM_ERR_OPEN) {
            static uint64_t tmp_seq = 0;
            uint64_t seq = __sync_fetch_and_add(&tmp_seq, 1);
            uint64_t nonce = ipcshm_random_nonce();
            const char *slash = strrchr(region_path, '/');
            char *tmp_path = slash
                ? sprintf_alloc("%.*s/.tmp.%s.%ld.%" PRIu64 ".%016" PRIx64,
                                (int)(slash - region_path), region_path,
                                slash + 1, (long)getpid(), seq, nonce)
                : sprintf_alloc(".tmp.%s.%ld.%" PRIu64 ".%016" PRIx64,
                                region_path, (long)getpid(), seq, nonce);

            if (lf_shm_create(tmp_path, region_size)) {
                size_t tmp_size = 0;
                int tmp_err = 0;
                void *tmp_mem = lf_shm_open(tmp_path, 0, &tmp_size, &tmp_err);
                if (tmp_mem && tmp_size == region_size) {
                    lf_bcast_t *tmp_bcast = lf_bcast_mem_init(tmp_mem, queue_depth, msg_maxsz, msg_align);
                    if (tmp_bcast) {
                        lf_bcast_mem_leave(tmp_bcast);
                        // Ensure initialization stores are visible before publishing the link.
                        __sync_synchronize();
                        if (link(tmp_path, region_path) != 0 && errno != EEXIST) {
                            ZCM_DEBUG("IPCSHM link failed: %s", strerror(errno));
                        }
                    }
                    lf_shm_close(tmp_mem, tmp_size);
                } else if (tmp_mem) {
                    lf_shm_close(tmp_mem, tmp_size);
                }
                lf_shm_remove(tmp_path);
            }
            free(tmp_path);
            errcode = 0;
            mem = lf_shm_open(region_path, shm_open_flags, &shm_size, &errcode);
        }

        if (!mem) {
            char *err;
            if (errcode == LF_SHM_ERR_MLOCK) {
                err = sprintf_alloc("IPCSHM Region mlock failed\n"
                                    "NOTE: This usually happens because ulimit is misconfigured and the kernel "
                                    "is limiting the amount of memory that can be locked resident.\n"
                                    "Try running 'ulimit -l' to review and adjust your settings");

            } else {
                // generic failure
                err = sprintf_alloc("IPCSHM Region open failed with %s (%d)", lf_shm_errstr(errcode), errcode);
            }
            ZCM_DEBUG("%s", err);
            *errmsg = err;
            return;
        }
        if (shm_size != region_size) {
            char *err = sprintf_alloc("IPCSHM Region size mismatch for '%s': "
                                      "expected %zu, got %zu\n"
                                      "NOTE: IPCSHM does not auto-resize because "
                                      "other process might be actively using it.\n      "
                                      "If you have recently changed the URL parameters "
                                      "and you're certain the\n      old segment "
                                      "is unused, then you can simply remove it "
                                      "with 'rm %s'",
                                      region_name, region_size, shm_size, region_path);
            ZCM_DEBUG("%s", err);
            lf_shm_close(mem, shm_size);
            mem = nullptr;
            *errmsg = err;
            return;
        }

        bcast = lf_bcast_mem_join(mem, queue_depth, msg_maxsz, msg_align);

        if (!bcast) {
            ZCM_DEBUG("Failed to init or join shm region");
            lf_shm_close(mem, shm_size);
            mem = nullptr;
            return;
        }

        // Init the subscriber tracking struct
        lf_bcast_sub_init(sub, bcast);

        // Allocate a message element for copying received data into
        int ret = posix_memalign((void**)&recv, msg_align, msg_maxsz);
        if (ret != 0) {
            ZCM_DEBUG("Failed allocate recvbuf");
            lf_bcast_mem_leave(bcast);
            lf_shm_close(mem, shm_size);
            bcast = nullptr;
            mem = nullptr;
            return;
        }

        ZCM_DEBUG("Created ipcshm transport");
    }

    ~ZCM_TRANS_CLASSNAME()
    {
        if (recv) free(recv);
        if (bcast) lf_bcast_mem_leave(bcast);
        if (mem) lf_shm_close(mem, shm_size);
    }

    bool good()
    {
        return !!bcast;
    }

    /********************** METHODS **********************/
    size_t get_mtu()
    {
        return msg_payload_sz;
    }

    int sendmsg(zcm_msg_t msg)
    {
        if (msg.len > msg_payload_sz) {
            ZCM_DEBUG("Message length: %zu", msg.len);
            ZCM_DEBUG("MTU Limit: %zu", msg_payload_sz);
            return ZCM_EINVALID;
        }

        size_t channel_len = strlen(msg.channel);
        if (channel_len >= sizeof(Msg::channel)) {
            return ZCM_EINVALID;
        }

        Msg *m = (Msg*)lf_bcast_buf_acquire(bcast);
        if (!m) {
            fprintf(stderr, "IPCSHM Queue and Pool are both empty: "
                    "this shouldn't happen if sized correctly");
            abort(); // FIXME?
        }

        m->size = msg.len;
        memcpy(m->channel, msg.channel, channel_len+1); // Checked above
        memcpy(m->payload, msg.buf, msg.len); // Checked above

        lf_bcast_pub(bcast, m);
        return ZCM_EOK;
    }

    int recvmsg_enable(const char *channel, bool enable)
    {
        // When opted in by zcm_routed (lazy_sub_init=1), snap the reader cursor
        // to the current ring head on the first subscription so traffic published
        // while the lane was publish-only is not counted as dropped. Plain URLs
        // keep exact base behavior.
        if (lazy_sub_init && enable && sub_state.load(std::memory_order_acquire) == 0) {
            std::lock_guard<std::mutex> lk(sub_init_mutex);
            if (sub_state.load(std::memory_order_relaxed) == 0) {
                lf_bcast_sub_init(sub, bcast);
                sub_state.store(2, std::memory_order_release);
            }
        }
        return ZCM_EOK;
    }

    int recvmsg(zcm_msg_t *msg, int timeout_millis)
    {
        if (lazy_sub_init && sub_state.load(std::memory_order_acquire) != 2) {
            std::lock_guard<std::mutex> lk(sub_init_mutex);
            sub_state.store(2, std::memory_order_release);
        }
        i64 timeout_nanos = (i64)timeout_millis * 1000000;

        // Try to get the next message in the queue
        const Msg *m = (const Msg*)lf_bcast_sub_consume_begin(sub, timeout_nanos);
        if (!m) return ZCM_EAGAIN;

        /////////////////////////////////////////////////////////////////////////
        // BEGIN VOLATILE REGION
        /////////////////////////////////////////////////////////////////////////

        // Copy it very defensively: the memory is shared and may be invalidated
        // at any time while we copy

        // Sanity check the payload size. This is NOT redundant. It's very important.
        // Data is in a volatile region so it could have a transient state where
        // the size could trigger a buffer overrun!
        size_t size = m->size;
        if (size > msg_payload_sz) { // Weird size.. drop it
            lf_bcast_sub_consume_end(sub);
            return ZCM_EAGAIN;
        }

        // Copy everything
        memcpy(recv->channel, m->channel, sizeof(recv->channel));
        memcpy(recv->payload, m->payload, size);

        // Finish consuming and verify it remained valid while we consumed it
        bool ref_valid = lf_bcast_sub_consume_end(sub);

        /////////////////////////////////////////////////////////////////////////
        // END VOLATILE REGION
        /////////////////////////////////////////////////////////////////////////

        // We copied the channel without verifying it was null-terminated.
        // We do that now.
        bool channel_valid = !!memchr(recv->channel, 0, sizeof(recv->channel));

        // If message was invalidated.. treat as drop
        bool valid = ref_valid && channel_valid;
        if (!valid) return ZCM_EAGAIN;

        // All good, prepare the result struct
        msg->utime = TimeUtil::utime();
        msg->channel = recv->channel;
        msg->len = size;
        msg->buf = (uint8_t*)recv->payload;
        return ZCM_EOK;
    }

    int query_drops(uint64_t *out_drops)
    {
        if (!out_drops) return ZCM_EINVALID;
        uint64_t drops = lf_bcast_sub_drops(sub);
        *out_drops = drops;
        return ZCM_EOK;
    }

    /********************** STATICS **********************/
    static zcm_trans_methods_t methods;
    static ZCM_TRANS_CLASSNAME *cast(zcm_trans_t *zt)
    {
        assert(zt->vtbl == &methods);
        return (ZCM_TRANS_CLASSNAME*)zt;
    }

    static size_t _get_mtu(zcm_trans_t *zt)
    { return cast(zt)->get_mtu(); }

    static int _sendmsg(zcm_trans_t *zt, zcm_msg_t msg)
    { return cast(zt)->sendmsg(msg); }

    static int _recvmsg_enable(zcm_trans_t *zt, const char *channel, bool enable)
    { return cast(zt)->recvmsg_enable(channel, enable); }

    static int _recvmsg(zcm_trans_t *zt, zcm_msg_t *msg, unsigned timeout)
    { return cast(zt)->recvmsg(msg, timeout); }

    static int _query_drops(zcm_trans_t *zt, uint64_t *out_drops)
    { return cast(zt)->query_drops(out_drops); }

    static void _destroy(zcm_trans_t *zt)
    { delete cast(zt); }

    /** If you choose to use the registrar, use a static registration member **/
    static const TransportRegister reg;
};

zcm_trans_methods_t ZCM_TRANS_CLASSNAME::methods = {
    &ZCM_TRANS_CLASSNAME::_get_mtu,
    &ZCM_TRANS_CLASSNAME::_sendmsg,
    &ZCM_TRANS_CLASSNAME::_recvmsg_enable,
    &ZCM_TRANS_CLASSNAME::_recvmsg,
    &ZCM_TRANS_CLASSNAME::_query_drops,
    NULL, // update
    &ZCM_TRANS_CLASSNAME::_destroy,
};

static zcm_trans_t *create(zcm_url_t *url, char **opt_errmsg)
{
    char *errmsg = NULL;
    auto *trans = new ZCM_TRANS_CLASSNAME(url, &errmsg);
    if (opt_errmsg) *opt_errmsg = errmsg;
    else free(errmsg);

    if (trans->good())
        return trans;
    delete trans;
    return nullptr;
}

const TransportRegister ZCM_TRANS_CLASSNAME::reg(
    "ipcshm", "Transfer data using IPC through SHM", create);

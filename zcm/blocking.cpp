#include "zcm/zcm.h"
#include "zcm/zcm_private.h"
#include "zcm/blocking.h"
#include "zcm/transport.h"
#include "zcm/zcm_coretypes.h"
#include "zcm/util/threadsafe_queue.hpp"
#include "zcm/util/message_buffer_pool.hpp"
#include "zcm/util/topology.hpp"

#include "util/TimeUtil.hpp"
#include "util/debug.h"

#include <cassert>
#include <cstring>
#include <utility>

#include <unordered_map>
#include <vector>
#include <string>
#include <iostream>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <regex>
#include <memory>
using namespace std;

#define RECV_TIMEOUT 100

// Define a macro to set thread names. The function call is
// different for some operating systems
#ifdef __linux__
    #define SET_THREAD_NAME(name) pthread_setname_np(pthread_self(),name)
#elif __FreeBSD__ || __OpenBSD__
    #include <pthread_np.h>
    #define SET_THREAD_NAME(name) pthread_set_name_np(pthread_self(),name)
#elif __APPLE__ || __MACH__
    #define SET_THREAD_NAME(name) pthread_setname_np(name)
#else
    // If the OS is not in this list, don't call anything
    #define SET_THREAD_NAME(name)
#endif

// A C++ class that manages a zcm_msg_t*
struct Msg
{
    zcm_msg_t msg;

    // The lease survives until the queue pops this message, including while a
    // transport or subscriber is reading it. Its storage is then reusable.
    Msg(MessageBufferPool& pool, uint64_t utime, const char* channel,
        size_t len, const uint8_t* buf) : pool(&pool)
    {
        auto owned = pool.acquire(len);
        owned->channel.assign(channel);
        if (len) memcpy(owned->payload.data(), buf, len);
        msg.utime = utime;
        msg.channel = owned->channel.c_str();
        msg.len = len;
        msg.buf = owned->payload.data();
        buffer = owned.release();
    }

    Msg(MessageBufferPool& pool, zcm_msg_t* msg)
        : Msg(pool, msg->utime, msg->channel, msg->len, msg->buf) {}

    ~Msg() { pool->release(unique_ptr<MessageBufferPool::Buffer>(buffer)); }

    zcm_msg_t* get()
    {
        return &msg;
    }

  private:
    MessageBufferPool* pool;
    MessageBufferPool::Buffer* buffer;

    // Disable all copying and moving
    Msg(const Msg& other) = delete;
    Msg(Msg&& other) = delete;
    Msg& operator=(const Msg& other) = delete;
    Msg& operator=(Msg&& other) = delete;
};

struct zcm_blocking
{
  private:
    struct Subscription : zcm_sub_t
    {
        // Nonblocking subscriptions use the fixed buffer in zcm_sub_t.
        // Blocking regexes need their full pattern for lookup and transport cleanup.
        string pattern;
    };

    // XXX If we change this to a linked list implementation, we can probably
    //     support subscribing/unsubscribing from within subscription callback handlers
    using SubList = vector<Subscription*>;

  public:
    zcm_blocking(zcm_t* z, zcm_trans_t* zt_);
    ~zcm_blocking();

    void run();
    void start();
    int stop(bool block);
    int handle();
    int handle_nonblock();


    void pause();
    void resume();

    int publish(const char* channel, const uint8_t* data, uint32_t len);
    int subscribe(const string& channel, zcm_msg_handler_t cb, void* usr, zcm_sub_t** out, bool block);
    int unsubscribe(zcm_sub_t* sub, bool block);
    int flush(bool block);
    void flushSend();
    void setRecvNotify(void (*cb)(void*), void* usr);

    int setQueueSize(uint32_t numMsgs, bool block);
    int queryDrops(uint64_t *out_drops);
    int writeTopology(string name);

  private:
    void sendThreadFunc();
    void recvThreadFunc();
    void hndlThreadFunc();

    bool startRecvThread();

    void dispatchMsg(zcm_msg_t* msg);
    bool dispatchOneMessage(bool returnIfPaused);
    bool sendOneMessage(bool returnIfPaused);

    // Mutexes protecting the ...OneMessage() functions
    mutex dispOneMutex;
    mutex sendOneMutex;

    bool deleteSubEntry(Subscription* sub, size_t nentriesleft);
    bool deleteFromSubList(SubList& slist, Subscription* sub);

    zcm_t* z;
    zcm_trans_t* zt;
    unordered_map<string, SubList> subs;
    unordered_map<string, SubList> subsRegex;
    size_t mtu;
    void (*recvNotifyCb)(void*) = nullptr;
    void* recvNotifyUsr = nullptr;

    mutex receivedTopologyMutex;
    zcm::TopologyMap receivedTopologyMap;
    mutex sentTopologyMutex;
    zcm::TopologyMap sentTopologyMap;

    // These 2 mutexes used to implement a read-write style infrastructure on the subscription
    // lists. Both the recvThread and the message dispatch may read the subscriptions
    // concurrently, but subscribe() and unsubscribe() need both locks in order to write to it.
    mutex subDispMutex;
    mutex subRecvMutex;

    static constexpr size_t QUEUE_SIZE = 16;
    // Pools outlive the queues, whose destructors return outstanding leases.
    MessageBufferPool sendBuffers;
    MessageBufferPool recvBuffers;
    ThreadsafeQueue<Msg> sendQueue {QUEUE_SIZE};
    ThreadsafeQueue<Msg> recvQueue {QUEUE_SIZE};

    typedef enum {
        RECV_MODE_NONE = 0,
        RECV_MODE_RUN,
        RECV_MODE_SPAWN,
        RECV_MODE_HANDLE
    } RecvMode_t;
    RecvMode_t recvMode {RECV_MODE_NONE};

    // This mutex protects read and write access to the recv mode flag
    mutex recvModeMutex;

    thread sendThread;
    thread recvThread;
    thread hndlThread;

    typedef enum {
        THREAD_STATE_STOPPED = 0,
        THREAD_STATE_RUNNING,
        THREAD_STATE_HALTING,
        THREAD_STATE_HALTED,
    } ThreadState_t;

    ThreadState_t sendThreadState {THREAD_STATE_STOPPED};
    ThreadState_t recvThreadState {THREAD_STATE_STOPPED};
    ThreadState_t hndlThreadState {THREAD_STATE_STOPPED};

    // These mutexes protect read and write access to the ThreadState flags
    // (if you also want to hold the dispOneMutex or sendOneMutex, those mutexes must be locked
    // before these ones)
    mutex sendStateMutex;
    mutex recvStateMutex;
    mutex hndlStateMutex;

    // Flag and condition variables used to pause the sendThread (use sendStateMutex)
    // and hndlThread (use hndlStateMutex)
    bool               paused {false};
    condition_variable sendPauseCond;
    condition_variable hndlPauseCond;

    // Consumer-disable refcounts for flush() and setQueueSize(), orthogonal to
    // stop-time pushDisabled. Protected by sendStateMutex / hndlStateMutex.
    size_t sendDisableCount {0};
    size_t recvDisableCount {0};

    struct QueueDisableGuard {
        mutex& stateMutex;
        condition_variable& pauseCond;
        size_t& disableCount;
        ThreadsafeQueue<Msg>& queue;
        void (*notifyCb)(void*);
        void* notifyUsr;

        QueueDisableGuard(mutex& sm, condition_variable& pc, size_t& dc,
                          ThreadsafeQueue<Msg>& q,
                          void (*cb)(void*) = nullptr, void* usr = nullptr)
            : stateMutex(sm), pauseCond(pc), disableCount(dc), queue(q),
              notifyCb(cb), notifyUsr(usr)
        {
            lock_guard<mutex> lk(stateMutex);
            ++disableCount;
            queue.disableConsumers();
        }

        ~QueueDisableGuard()
        {
            bool notify = false;
            {
                lock_guard<mutex> lk(stateMutex);
                ZCM_ASSERT(disableCount > 0);
                --disableCount;
                if (disableCount == 0) {
                    queue.enableConsumers();
                    notify = notifyCb && queue.isEnabled() && queue.hasMessage();
                }
            }
            pauseCond.notify_all();
            if (notify) notifyCb(notifyUsr);
        }

        QueueDisableGuard(const QueueDisableGuard&) = delete;
        QueueDisableGuard& operator=(const QueueDisableGuard&) = delete;
    };
};

zcm_blocking_t::zcm_blocking(zcm_t* z_, zcm_trans_t* zt_)
{
    ZCM_ASSERT(z_->type == ZCM_BLOCKING);
    z = z_;
    zt = zt_;
    mtu = zcm_trans_get_mtu(zt);
}

zcm_blocking_t::~zcm_blocking()
{
    // Shutdown all threads
    stop(true);

    // Destroy the transport
    zcm_trans_destroy(zt);

    // Need to delete all subs
    for (auto& it : subs) {
        for (auto& sub : it.second) {
            delete sub;
        }
    }
    for (auto& it : subsRegex) {
        for (auto& sub : it.second) {
            delete (regex*) sub->regexobj;
            delete sub;
        }
    }
}

void zcm_blocking_t::run()
{
    unique_lock<mutex> lk1(recvModeMutex);
    if (recvMode != RECV_MODE_NONE) {
        ZCM_DEBUG("Err: call to run() when 'recvMode != RECV_MODE_NONE'");
        return;
    }
    recvMode = RECV_MODE_RUN;

    // Run it!
    {
        unique_lock<mutex> lk2(hndlStateMutex);
        lk1.unlock();
        hndlThreadState = THREAD_STATE_RUNNING;
        recvQueue.enablePush();
    }
    hndlThreadFunc();

    // Restore the "non-running" state
    lk1.lock();
    recvMode = RECV_MODE_NONE;
}

// TODO: should this call be thread safe?
void zcm_blocking_t::start()
{
    unique_lock<mutex> lk1(recvModeMutex);
    if (recvMode != RECV_MODE_NONE) {
        ZCM_DEBUG("Err: call to start() when 'recvMode != RECV_MODE_NONE'");
        return;
    }
    recvMode = RECV_MODE_SPAWN;

    unique_lock<mutex> lk2(hndlStateMutex);
    lk1.unlock();
    // Start the hndl thread
    hndlThreadState = THREAD_STATE_RUNNING;
    recvQueue.enablePush();
    hndlThread = thread{&zcm_blocking::hndlThreadFunc, this};
}

int zcm_blocking_t::stop(bool block)
{
    unique_lock<mutex> lk1(recvModeMutex);

    // Shutdown recv and hndl threads
    if (recvMode == RECV_MODE_RUN || recvMode == RECV_MODE_SPAWN) {
        unique_lock<mutex> lk2(hndlStateMutex);
        if (hndlThreadState == THREAD_STATE_RUNNING) {
            hndlThreadState = THREAD_STATE_HALTING;
            recvQueue.disablePush();
            lk2.unlock();
            hndlPauseCond.notify_all();
            if (block && recvMode == RECV_MODE_SPAWN) {
                hndlThread.join();
                lk2.lock();
                hndlThreadState = THREAD_STATE_STOPPED;
            }
        }

    // Shutdown recv thread
    } else if (recvMode == RECV_MODE_HANDLE) {
        bool initiatedStop = false;
        {
            unique_lock<mutex> lk2(recvStateMutex);
            if (recvThreadState == THREAD_STATE_RUNNING) {
                recvThreadState = THREAD_STATE_HALTING;
                initiatedStop = true;
            }
        }
        if (initiatedStop) {
            {
                lock_guard<mutex> lk2(hndlStateMutex);
                recvQueue.disablePush();
            }
            if (block) {
                recvThread.join();
                unique_lock<mutex> lk2(recvStateMutex);
                recvThreadState = THREAD_STATE_STOPPED;
            }
        }
    }

    // Shutdown send thread
    {
        unique_lock<mutex> lk2(sendStateMutex);
        if (sendThreadState == THREAD_STATE_RUNNING) {
            sendThreadState = THREAD_STATE_HALTING;
            sendQueue.disablePush();
            lk2.unlock();
            sendPauseCond.notify_all();
            if (block) {
                sendThread.join();
                lk2.lock();
                sendThreadState = THREAD_STATE_STOPPED;
            }
        }
    }

    if (!block) {
        switch (recvMode) {
            case RECV_MODE_SPAWN:
                {
                    unique_lock<mutex> lk2(hndlStateMutex);
                    if (hndlThreadState == THREAD_STATE_HALTING) return ZCM_EAGAIN;
                    if (hndlThreadState == THREAD_STATE_HALTED) {
                        hndlThread.join();
                        hndlThreadState = THREAD_STATE_STOPPED;
                    }
                }
                break;
            case RECV_MODE_HANDLE:
                {
                    unique_lock<mutex> lk2(recvStateMutex);
                    if (recvThreadState == THREAD_STATE_HALTING) return ZCM_EAGAIN;
                    if (recvThreadState == THREAD_STATE_HALTED) {
                        recvThread.join();
                        recvThreadState = THREAD_STATE_STOPPED;
                    }
                }
                break;
            default: break;
        }

        unique_lock<mutex> lk2(sendStateMutex);
        if (sendThreadState == THREAD_STATE_HALTING) return ZCM_EAGAIN;
        if (sendThreadState == THREAD_STATE_HALTED) {
            sendThread.join();
            sendThreadState = THREAD_STATE_STOPPED;
        }
    }

    // Restore the "non-running" state
    recvMode = RECV_MODE_NONE;
    return ZCM_EOK;
}

bool zcm_blocking_t::startRecvThread()
{
    unique_lock<mutex> lk1(recvModeMutex);
    if (recvMode != RECV_MODE_NONE && recvMode != RECV_MODE_HANDLE) {
        ZCM_DEBUG("Err: call to handle() or handle_nonblock() "
                  "when 'recvMode != RECV_MODE_NONE && recvMode != RECV_MODE_HANDLE'");
        return false;
    }

    // If this is the first time handle() is called, we need to start the recv thread
    if (recvMode == RECV_MODE_NONE) {
        recvMode = RECV_MODE_HANDLE;

        {
            unique_lock<mutex> lk2(hndlStateMutex);
            recvQueue.enablePush();
        }
        unique_lock<mutex> lk2(recvStateMutex);
        lk1.unlock();
        // Spawn the recv thread
        recvThreadState = THREAD_STATE_RUNNING;
        recvThread = thread{&zcm_blocking::recvThreadFunc, this};
    }

    return true;
}

int zcm_blocking_t::handle()
{
    if (!startRecvThread()) return ZCM_EINVALID;

    unique_lock<mutex> lk(dispOneMutex);
    return dispatchOneMessage(true) ? ZCM_EOK : ZCM_EAGAIN;
}

int zcm_blocking_t::handle_nonblock()
{
    if (!startRecvThread()) return ZCM_EINVALID;

    unique_lock<mutex> lk(dispOneMutex);
    if (!recvQueue.hasMessage()) return ZCM_EAGAIN;
    return dispatchOneMessage(true) ? ZCM_EOK : ZCM_EAGAIN;
}

void zcm_blocking_t::pause()
{
    unique_lock<mutex> lk1(sendStateMutex);
    unique_lock<mutex> lk2(hndlStateMutex);
    paused = true;
}

void zcm_blocking_t::resume()
{
    unique_lock<mutex> lk1(sendStateMutex);
    unique_lock<mutex> lk2(hndlStateMutex);
    paused = false;
    // Intentionally unlocking in this order
    lk2.unlock();
    lk1.unlock();
    sendPauseCond.notify_all();
    hndlPauseCond.notify_all();
}

int zcm_blocking_t::publish(const char* channel, const uint8_t* data, uint32_t len)
{
    // Check the validity of the request
    if (len > mtu) return ZCM_EINVALID;
    if (strlen(channel) > ZCM_CHANNEL_MAXLEN) return ZCM_EINVALID;

    // If needed: spawn the send thread
    {
        unique_lock<mutex> lk(sendStateMutex);
        if (sendThreadState == THREAD_STATE_STOPPED) {
            sendThreadState = THREAD_STATE_RUNNING;
            sendQueue.enablePush();
            sendThread = thread{&zcm_blocking::sendThreadFunc, this};
        }
    }

    bool success = sendQueue.pushIfRoom(sendBuffers, TimeUtil::utime(), channel, len, data);
    if (!success) {
        ZCM_DEBUG("sendQueue has no free space");
        return ZCM_EAGAIN;
    }

#ifdef TRACK_TRAFFIC_TOPOLOGY
    int64_t hashBE = 0, hashLE = 0;
    if (__int64_t_decode_array(data, 0, len, &hashBE, 1) == 8 &&
        __int64_t_decode_little_endian_array(data, 0, len, &hashLE, 1) == 8) {
        unique_lock<mutex> lk(sentTopologyMutex, defer_lock);
        if (lk.try_lock()) {
            sentTopologyMap[channel].emplace(hashBE, hashLE);
        }
    }
#endif

    return ZCM_EOK;
}

// Note: We use a lock on subscribe() to make sure it can be
// called concurrently. Without the lock, there is a race
// on modifying and reading the 'subs' and 'subsRegex' containers
int zcm_blocking_t::subscribe(const string& channel,
                               zcm_msg_handler_t cb, void* usr, zcm_sub_t** out,
                               bool block)
{
    *out = nullptr;
    unique_lock<mutex> lk1(subDispMutex, std::defer_lock);
    unique_lock<mutex> lk2(subRecvMutex, std::defer_lock);
    if (block) {
        // Intentionally locking in this order
        lk1.lock();
        lk2.lock();
    } else if (!lk1.try_lock() || !lk2.try_lock()) {
        return ZCM_EAGAIN;
    }

    std::unique_ptr<Subscription> sub(new Subscription());
    sub->pattern = channel;
    strncpy(sub->channel, channel.c_str(), ZCM_CHANNEL_MAXLEN);
    sub->channel[ZCM_CHANNEL_MAXLEN] = '\0';
    sub->callback = cb;
    sub->usr = usr;
    sub->regex = zcm_subscription_channel_limit(z, channel.c_str()) == 0;
    std::unique_ptr<std::regex> pattern;
    if (sub->regex) {
        try {
            pattern.reset(new std::regex(channel));
        } catch (const std::regex_error&) {
            return ZCM_EINVALID;
        }
    }
    int rc = zcm_trans_recvmsg_enable(zt, channel.c_str(), true);
    if (rc != ZCM_EOK) return rc;

    sub->regexobj = pattern.get();
    auto& selected = sub->regex ? subsRegex : subs;
    selected[channel].push_back(sub.get());
    pattern.release();
    *out = sub.release();
    return ZCM_EOK;
}

// Note: We use a lock on unsubscribe() to make sure it can be
// called concurrently. Without the lock, there is a race
// on modifying and reading the 'subs' and 'subsRegex' containers
int zcm_blocking_t::unsubscribe(zcm_sub_t* subscription, bool block)
{
    unique_lock<mutex> lk1(subDispMutex, std::defer_lock);
    unique_lock<mutex> lk2(subRecvMutex, std::defer_lock);
    if (block) {
        // Intentionally locking in this order
        lk1.lock();
        lk2.lock();
    } else if (!lk1.try_lock() || !lk2.try_lock()) {
        return ZCM_EAGAIN;
    }

    auto* sub = static_cast<Subscription*>(subscription);
    auto& subsSelected = sub->regex ? subsRegex : subs;

    auto it = subsSelected.find(sub->pattern);
    if (it == subsSelected.end()) {
        ZCM_DEBUG("failed to find the subscription channel in unsubscribe()");
        return ZCM_EINVALID;
    }

    bool success = deleteFromSubList(it->second, sub);
    if (!success) {
        ZCM_DEBUG("failed to find the subscription entry in unsubscribe()");
        return ZCM_EINVALID;
    }

    return ZCM_EOK;
}

int zcm_blocking_t::flush(bool block)
{
    // sendOneMutex only guards transport transmission (never user callbacks or
    // language-binding locks like Python's GIL), so draining sendQueue directly
    // cannot deadlock and avoids sendThread wakeup livelock in zcm_try_flush().
    flushSend();

    {
        QueueDisableGuard disableGuard(hndlStateMutex, hndlPauseCond, recvDisableCount,
                                       recvQueue, recvNotifyCb, recvNotifyUsr);
        unique_lock<mutex> lk(dispOneMutex, defer_lock);

        if (block) lk.lock();
        else if (!lk.try_lock()) return ZCM_EAGAIN;

        size_t n = recvQueue.numMessages();
        for (size_t i = 0; i < n; ++i) dispatchOneMessage(false);
    }

    return ZCM_EOK;
}

void zcm_blocking_t::flushSend()
{
    QueueDisableGuard disableGuard(sendStateMutex, sendPauseCond, sendDisableCount, sendQueue);
    unique_lock<mutex> lk(sendOneMutex);
    size_t n = sendQueue.numMessages();
    for (size_t i = 0; i < n; ++i) sendOneMessage(false);
}

void zcm_blocking_t::setRecvNotify(void (*cb)(void*), void* usr)
{
    recvNotifyCb = cb;
    recvNotifyUsr = usr;
}

int zcm_blocking_t::setQueueSize(uint32_t numMsgs, bool block)
{
    if (sendQueue.getCapacity() != numMsgs) {
        QueueDisableGuard disableGuard(sendStateMutex, sendPauseCond, sendDisableCount, sendQueue);
        unique_lock<mutex> lk(sendOneMutex, defer_lock);

        if (block) lk.lock();
        else if (!lk.try_lock()) return ZCM_EAGAIN;

        sendQueue.setCapacity(numMsgs);
    }

    if (recvQueue.getCapacity() != numMsgs) {
        QueueDisableGuard disableGuard(hndlStateMutex, hndlPauseCond, recvDisableCount,
                                       recvQueue, recvNotifyCb, recvNotifyUsr);
        unique_lock<mutex> lk(dispOneMutex, defer_lock);

        if (block) lk.lock();
        else if (!lk.try_lock()) return ZCM_EAGAIN;

        recvQueue.setCapacity(numMsgs);
    }

    return ZCM_EOK;
}

int zcm_blocking_t::queryDrops(uint64_t *out_drops)
{
    return zcm_trans_query_drops(zt, out_drops);
}

void zcm_blocking_t::sendThreadFunc()
{
    // Name the send thread
    SET_THREAD_NAME("ZeroCM_sender");

    while (true) {
        {
            unique_lock<mutex> lk(sendStateMutex);
            sendPauseCond.wait(lk, [&]{
                    return (!paused && sendQueue.isEnabled()) ||
                           sendThreadState == THREAD_STATE_HALTING;
            });
            if (sendThreadState == THREAD_STATE_HALTING) break;
        }
        unique_lock<mutex> lk(sendOneMutex);
        sendOneMessage(true);
    }

    unique_lock<mutex> lk(sendStateMutex);
    sendThreadState = THREAD_STATE_HALTED;
}

void zcm_blocking_t::recvThreadFunc()
{
    // Name the recv thread
    SET_THREAD_NAME("ZeroCM_receiver");

    // ipcshm also delivers unsubscribed channels. Reuse lookup storage instead
    // of constructing an owning string for every message on the bus.
    string channel;
    channel.reserve(ZCM_CHANNEL_MAXLEN);
    while (true) {
        {
            unique_lock<mutex> lk(recvStateMutex);
            if (recvThreadState == THREAD_STATE_HALTING) break;
        }
        zcm_msg_t msg;
        int rc = zcm_trans_recvmsg(zt, &msg, RECV_TIMEOUT);
        if (rc == ZCM_EOK) {
            {
                unique_lock<mutex> lk(subRecvMutex);

                // Check if message matches a non regex channel
                channel.assign(msg.channel);
                auto it = subs.find(channel);
                if (it == subs.end()) {
                    // Check if message matches a regex channel
                    bool foundRegex = false;
                    for (auto& it : subsRegex) {
                        for (auto& sub : it.second) {
                            regex* r = (regex*)sub->regexobj;
                            if (regex_match(msg.channel, *r)) {
                                foundRegex = true;
                                break;
                            }
                        }
                        if (foundRegex) break;
                    }
                    // No subscription actually wants the message
                    if (!foundRegex) continue;
                }
            }

            // Note: After this returns, you have either successfully pushed a message
            //       into the queue, or the queue was disabled and you will quit out of
            //       this loop when you re-check the running condition
            recvQueue.push(recvBuffers, &msg);
            if (recvNotifyCb) recvNotifyCb(recvNotifyUsr);
        }
    }
    unique_lock<mutex> lk(recvStateMutex);
    recvThreadState = THREAD_STATE_HALTED;
}

void zcm_blocking_t::hndlThreadFunc()
{
    // Name the handle thread
    SET_THREAD_NAME("ZeroCM_handler");

    {
        // Spawn the recv thread
        unique_lock<mutex> lk(recvStateMutex);
        recvThreadState = THREAD_STATE_RUNNING;
        recvThread = thread{&zcm_blocking::recvThreadFunc, this};
    }

    // Become the handle thread
    while (true) {
        {
            unique_lock<mutex> lk(hndlStateMutex);
            hndlPauseCond.wait(lk, [&]{
                return (!paused && recvQueue.isEnabled()) ||
                       hndlThreadState == THREAD_STATE_HALTING;
            });
            if (hndlThreadState == THREAD_STATE_HALTING) break;
        }
        unique_lock<mutex> lk(dispOneMutex);
        dispatchOneMessage(true);
    }

    {
        // Shutdown recv thread
        unique_lock<mutex> lk(recvStateMutex);
        recvThreadState = THREAD_STATE_HALTING;
        recvQueue.disablePush();
        lk.unlock();
        recvThread.join();
    }

    unique_lock<mutex> lk(hndlStateMutex);
    hndlThreadState = THREAD_STATE_HALTED;
}

void zcm_blocking_t::dispatchMsg(zcm_msg_t* msg)
{
    zcm_recv_buf_t rbuf;
    rbuf.recv_utime = msg->utime;
    rbuf.zcm = z;
    rbuf.data = msg->buf;
    rbuf.data_size = msg->len;

    // Note: We use a lock on dispatch to ensure there is not
    // a race on modifying and reading the 'subs' container.
    // This means users cannot call zcm_subscribe or
    // zcm_unsubscribe from a callback without deadlocking.
    bool wasDispatched = false;
    {
        unique_lock<mutex> lk(subDispMutex);

        // dispatch to a non regex channel
        auto it = subs.find(msg->channel);
        if (it != subs.end()) {
            for (zcm_sub_t* sub : it->second) {
                sub->callback(&rbuf, msg->channel, sub->usr);
                wasDispatched = true;
            }
        }

        // dispatch to any regex channels
        for (auto& it : subsRegex) {
            for (auto& sub : it.second) {
                regex* r = (regex*)sub->regexobj;
                if (regex_match(msg->channel, *r)) {
                    sub->callback(&rbuf, msg->channel, sub->usr);
                    wasDispatched = true;
                }
            }
        }
    }

#ifdef TRACK_TRAFFIC_TOPOLOGY
    if (wasDispatched) {
        int64_t hashBE = 0, hashLE = 0;
        if (__int64_t_decode_array(msg->buf, 0, msg->len, &hashBE, 1) == 8 &&
            __int64_t_decode_little_endian_array(msg->buf, 0, msg->len, &hashLE, 1) == 8) {
            unique_lock<mutex> lk(receivedTopologyMutex, defer_lock);
            if (lk.try_lock()) {
                receivedTopologyMap[msg->channel].emplace(hashBE, hashLE);
            }
        }
    }
#else
    (void)wasDispatched; // get rid of compiler warning
#endif
}

bool zcm_blocking_t::dispatchOneMessage(bool returnIfPaused)
{
    Msg* m = returnIfPaused ? recvQueue.top() : recvQueue.tryTop();
    // If the Queue was forcibly woken-up, recheck the
    // running condition, and then retry.
    if (m == nullptr) return false;

    if (returnIfPaused) {
        unique_lock<mutex> lk(hndlStateMutex);
        if (paused || hndlThreadState == THREAD_STATE_HALTING) return false;
    }

    dispatchMsg(m->get());
    recvQueue.pop();
    return true;
}

bool zcm_blocking_t::sendOneMessage(bool returnIfPaused)
{
    Msg* m = returnIfPaused ? sendQueue.top() : sendQueue.tryTop();
    // If the Queue was forcibly woken-up, recheck the
    // running condition, and then retry.
    if (m == nullptr) return false;

    if (returnIfPaused) {
        unique_lock<mutex> lk(sendStateMutex);
        if (paused || sendThreadState == THREAD_STATE_HALTING) return false;
    }

    zcm_msg_t* msg = m->get();
    int ret = zcm_trans_sendmsg(zt, *msg);
    if (ret != ZCM_EOK) ZCM_DEBUG("zcm_trans_sendmsg() returned error, dropping the msg!");
    sendQueue.pop();
    return true;
}

bool zcm_blocking_t::deleteSubEntry(Subscription* sub, size_t nentriesleft)
{
    int rc = ZCM_EOK;
    if (sub->regex) {
        delete (std::regex*) sub->regexobj;
    }
    if (nentriesleft == 0) {
        rc = zcm_trans_recvmsg_enable(zt, sub->pattern.c_str(), false);
    }
    delete sub;
    return rc == ZCM_EOK;
}

bool zcm_blocking_t::deleteFromSubList(SubList& slist, Subscription* sub)
{
    for (size_t i = 0; i < slist.size(); i++) {
        if (slist[i] == sub) {
            // shrink the array by moving the last element
            size_t last = slist.size() - 1;
            slist[i] = slist[last];
            slist.resize(last);
            // delete the element
            return deleteSubEntry(sub, slist.size());
        }
    }
    return false;
}

int zcm_blocking_t::writeTopology(string name)
{
    decltype(receivedTopologyMap) _receivedTopologyMap;
    {
        unique_lock<mutex> lk(receivedTopologyMutex);
        _receivedTopologyMap = receivedTopologyMap;
    }
    decltype(sentTopologyMap) _sentTopologyMap;
    {
        unique_lock<mutex> lk(sentTopologyMutex);
        _sentTopologyMap = sentTopologyMap;
    }
    return zcm::writeTopology(name, _receivedTopologyMap, _sentTopologyMap);
}

/////////////// C Interface Functions ////////////////
extern "C" {

int zcm_blocking_try_create(zcm_blocking_t** zcm, zcm_t* z, zcm_trans_t* trans)
{
    if (z->type != ZCM_BLOCKING) return ZCM_EINVALID;

    *zcm = new zcm_blocking_t(z, trans);
    if (!*zcm) return ZCM_EMEMORY;

    return ZCM_EOK;
}

void zcm_blocking_destroy(zcm_blocking_t* zcm)
{
    if (zcm) delete zcm;
}

int zcm_blocking_publish(zcm_blocking_t* zcm, const char* channel, const uint8_t* data, uint32_t len)
{
    return zcm->publish(channel, data, len);
}

zcm_sub_t* zcm_blocking_subscribe(zcm_blocking_t* zcm, const char* channel,
                                  zcm_msg_handler_t cb, void* usr)
{
    zcm_sub_t* sub = nullptr;
    zcm->subscribe(channel, cb, usr, &sub, true);
    return sub;
}

int zcm_blocking_subscribe_ex(zcm_blocking_t* zcm, const char* channel,
                              zcm_msg_handler_t cb, void* usr, zcm_sub_t** sub, bool block)
{
    return zcm->subscribe(channel, cb, usr, sub, block);
}

int zcm_blocking_unsubscribe(zcm_blocking_t* zcm, zcm_sub_t* sub)
{
    return zcm->unsubscribe(sub, true);
}

void zcm_blocking_flush(zcm_blocking_t* zcm)
{
    zcm->flush(true);
}

void zcm_blocking_flush_send(zcm_blocking_t* zcm)
{
    zcm->flushSend();
}

void zcm_blocking_set_recv_notify(zcm_blocking_t* zcm, void (*cb)(void*), void* usr)
{
    zcm->setRecvNotify(cb, usr);
}

void zcm_blocking_run(zcm_blocking_t* zcm)
{
    return zcm->run();
}

void zcm_blocking_start(zcm_blocking_t* zcm)
{
    return zcm->start();
}

void zcm_blocking_pause(zcm_blocking_t* zcm)
{
    return zcm->pause();
}

void zcm_blocking_resume(zcm_blocking_t* zcm)
{
    return zcm->resume();
}

void zcm_blocking_stop(zcm_blocking_t* zcm)
{
    zcm->stop(true);
}

int zcm_blocking_handle(zcm_blocking_t* zcm)
{
    return zcm->handle();
}

int zcm_blocking_handle_nonblock(zcm_blocking_t* zcm)
{
    return zcm->handle_nonblock();
}

void zcm_blocking_set_queue_size(zcm_blocking_t* zcm, uint32_t sz)
{
    zcm->setQueueSize(sz, true);
}

int  zcm_blocking_query_drops(zcm_blocking_t *zcm, uint64_t *out_drops)
{
    return zcm->queryDrops(out_drops);
}

int zcm_blocking_write_topology(zcm_blocking_t* zcm, const char* name)
{
#ifdef TRACK_TRAFFIC_TOPOLOGY
    return zcm->writeTopology(string(name));
#endif
    return ZCM_EINVALID;
}



/****************************************************************************/
/*    NOT FOR GENERAL USE. USED FOR LANGUAGE-SPECIFIC BINDINGS WITH VERY    */
/*                     SPECIFIC THREADING CONSTRAINTS                       */
/****************************************************************************/
zcm_sub_t* zcm_blocking_try_subscribe(zcm_blocking_t* zcm, const char* channel,
                                      zcm_msg_handler_t cb, void* usr)
{
    zcm_sub_t* sub = nullptr;
    zcm->subscribe(channel, cb, usr, &sub, false);
    return sub;
}

int zcm_blocking_try_unsubscribe(zcm_blocking_t* zcm, zcm_sub_t* sub)
{
    return zcm->unsubscribe(sub, false);
}

int zcm_blocking_try_flush(zcm_blocking_t* zcm)
{
    return zcm->flush(false);
}

int zcm_blocking_try_stop(zcm_blocking_t* zcm)
{
    return zcm->stop(false);
}

int zcm_blocking_try_set_queue_size(zcm_blocking_t* zcm, uint32_t sz)
{
    return zcm->setQueueSize(sz, false);
}
/****************************************************************************/

}

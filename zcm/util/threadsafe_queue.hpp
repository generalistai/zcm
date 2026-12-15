#pragma once

#include "zcm/util/queue.hpp"

#include <mutex>
#include <condition_variable>
#include <atomic>

// A thread-safe C++ queue implementation designed for efficiency.
// No unneeded copies or initializations.
// Note: we wrap the Queue implementation
template<class Element>
class ThreadsafeQueue
{
    Queue<Element> queue;

    std::mutex mut;
    std::condition_variable cond;
    bool pushDisabled = false;
    bool topDisabled = false;

  public:
    ThreadsafeQueue(size_t size) : queue(size) {}
    ~ThreadsafeQueue() {}

    size_t getCapacity()
    {
        std::unique_lock<std::mutex> lk(mut);
        return queue.getCapacity();
    }

    void setCapacity(size_t capacity)
    {
        std::unique_lock<std::mutex> lk(mut);
        const bool grew = capacity > queue.getCapacity();
        queue.setCapacity(capacity);
        if (grew) cond.notify_all();
    }

    bool hasFreeSpace()
    {
        std::unique_lock<std::mutex> lk(mut);
        return queue.hasFreeSpace();
    }

    bool hasMessage()
    {
        std::unique_lock<std::mutex> lk(mut);
        return queue.hasMessage();
    }

    size_t numMessages()
    {
        std::unique_lock<std::mutex> lk(mut);
        return queue.numMessages();
    }

    // Wait for hasFreeSpace() and then push the new element
    // Returns true if the value was pushed, otherwise it
    // was forcibly awoken by disablePush()
    template<class... Args>
    bool push(Args&&... args)
    {
        std::unique_lock<std::mutex> lk(mut);
        cond.wait(lk, [&](){ return pushDisabled || queue.hasFreeSpace(); });
        if (!queue.hasFreeSpace()) return false;

        queue.push(std::forward<Args>(args)...);
        cond.notify_all();
        return true;
    }

    // Check for hasFreeSpace() and if so, push the new element
    // Returns true if the value was pushed, returns false if no room
    template<class... Args>
    bool pushIfRoom(Args&&... args)
    {
        std::unique_lock<std::mutex> lk(mut);
        if (!queue.hasFreeSpace()) return false;

        queue.push(std::forward<Args>(args)...);
        cond.notify_all();
        return true;
    }

    // Wait for hasMessage() and then return the top element
    // Always returns a valid Element* except when it was
    // forcibly awoken by disablePush() or disableConsumers().
    // In such a case nullptr is returned to the user.
    Element* top()
    {
        std::unique_lock<std::mutex> lk(mut);
        cond.wait(lk, [&](){ return topDisabled || pushDisabled || queue.hasMessage(); });
        if (topDisabled || pushDisabled) return nullptr;

        Element& elt = queue.top();
        return &elt;
    }

    // Return the top element without blocking, even while disabled,
    // or nullptr if the queue is currently empty.
    Element* tryTop()
    {
        std::unique_lock<std::mutex> lk(mut);
        if (!queue.hasMessage()) return nullptr;

        Element& elt = queue.top();
        return &elt;
    }

    // Requires that hasMessage() == true
    void pop()
    {
        std::unique_lock<std::mutex> lk(mut);
        queue.pop();
        cond.notify_all();
    }

    // Stop-time disable: forcibly wakes both push() and top().
    void disablePush()
    {
        std::unique_lock<std::mutex> lk(mut);
        pushDisabled = true;
        cond.notify_all();
    }

    void enablePush()
    {
        std::unique_lock<std::mutex> lk(mut);
        pushDisabled = false;
    }

    // Consumer-only disable (flush / resize): wakes top() without cancelling
    // blocking push() backpressure.
    void disableConsumers()
    {
        std::unique_lock<std::mutex> lk(mut);
        topDisabled = true;
        cond.notify_all();
    }

    void enableConsumers()
    {
        std::unique_lock<std::mutex> lk(mut);
        topDisabled = false;
    }

    bool isEnabled()
    {
        std::unique_lock<std::mutex> lk(mut);
        return !topDisabled && !pushDisabled;
    }
};

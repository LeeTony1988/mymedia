#ifndef MYMEDIA_BASE_BOUNDED_QUEUE_H
#define MYMEDIA_BASE_BOUNDED_QUEUE_H

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace mymedia::base
{

template <typename T>
class BoundedQueue
{
public:
    explicit BoundedQueue(std::size_t maxItems)
        : m_maxItems(maxItems)
    {
        if (!maxItems)
            throw std::invalid_argument("Queue capacity must be positive");
    }

    bool push(T item)
    {
        std::unique_lock lock(m_mutex);
        m_writable.wait(lock,
            [this] { return m_aborted || m_flushing || m_eof || m_items.size() < m_maxItems; });
        if (m_aborted || m_flushing || m_eof)
            return false;
        m_items.push_back(std::move(item));
        m_readable.notify_one();
        return true;
    }

    bool pop(T& item)
    {
        std::unique_lock lock(m_mutex);
        m_readable.wait(lock,
            [this] { return m_aborted || m_flushing || m_eof || !m_items.empty(); });
        if (m_aborted || m_flushing || m_items.empty())
            return false;
        item = std::move(m_items.front());
        m_items.pop_front();
        m_writable.notify_one();
        return true;
    }

    void setEof()
    {
        std::lock_guard lock{m_mutex};
        if (m_flushing)
            return;
        m_eof = true;
        wakeAll();
    }

    void abort()
    {
        std::lock_guard lock(m_mutex);
        m_aborted = true;
        wakeAll();
    }

    void clear()
    {
        std::lock_guard lock(m_mutex);
        m_items.clear();
        m_writable.notify_all();
    }

    void beginFlush()
    {
        // Flush is an idempotent operation owned by one coordinator. The coordinator may
        // call beginFlush from both the wake-up path and the seek path before one endFlush.
        // setEof is intentionally ignored while this single flush is active.
        std::lock_guard lock{m_mutex};
        m_flushing = true;
        m_items.clear();
        m_eof = false;
        wakeAll();
    }

    void endFlush()
    {
        // This closes the single coordinator flush begun by beginFlush. Repeated calls are
        // harmless so callers can safely finish cleanup after an interrupted seek.
        std::lock_guard lock{m_mutex};
        if (!m_flushing)
            return;
        m_items.clear();
        m_eof = false;
        m_flushing = false;
        wakeAll();
    }

    // Start another run only after producers and consumers of the previous run have joined.
    void reset()
    {
        std::lock_guard lock{m_mutex};
        m_items.clear();
        m_aborted = false;
        m_eof = false;
        m_flushing = false;
        wakeAll();
    }

    std::size_t size() const
    {
        std::lock_guard lock(m_mutex);
        return m_items.size();
    }

    bool isAborted() const
    {
        std::lock_guard lock(m_mutex);
        return m_aborted;
    }

    bool isEof() const
    {
        std::lock_guard lock(m_mutex);
        return m_eof;
    }

    bool isFlushing() const
    {
        std::lock_guard lock{m_mutex};
        return m_flushing;
    }

private:
    void wakeAll()
    {
        m_readable.notify_all();
        m_writable.notify_all();
    }

    const std::size_t m_maxItems;
    mutable std::mutex m_mutex;
    std::condition_variable m_readable, m_writable;
    std::deque<T> m_items;
    bool m_aborted{false};
    bool m_eof{false};
    bool m_flushing{false};
};
} // namespace mymedia::base

#endif // MYMEDIA_BASE_BOUNDED_QUEUE_H

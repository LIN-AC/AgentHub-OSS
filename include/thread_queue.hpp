#ifndef THREAD_QUEUE_HPP
#define THREAD_QUEUE_HPP

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <queue>
#include <utility>

/** @brief 跨线程传值。队列非空时持续就绪，关闭后允许取完已提交的消息。 */
template <typename T>
class ThreadQueue
{
public:
    bool push(T value)
    {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (closed_)
                return false;
            queue_.push(std::move(value));
        }
        ready_.notify_one();
        return true;
    }

    std::optional<T> pop()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        ready_.wait(lock, [this] { return closed_ || !queue_.empty(); });
        return take_front();
    }

    std::optional<T> pop_until(std::chrono::steady_clock::time_point deadline)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        ready_.wait_until(lock, deadline, [this] { return closed_ || !queue_.empty(); });
        return take_front();
    }

    void close()
    {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
        }
        ready_.notify_all();
    }

private:
    std::optional<T> take_front()
    {
        if (queue_.empty())
            return std::nullopt;
        T value = std::move(queue_.front());
        queue_.pop();
        return value;
    }

    std::mutex mutex_;
    std::condition_variable ready_;
    std::queue<T> queue_;
    bool closed_ = false;
};

#endif

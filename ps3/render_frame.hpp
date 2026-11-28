#pragma once

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

struct RenderFrame {
    std::uint32_t clearColor;
    std::vector<std::byte> commands;
    std::shared_ptr<const std::vector<std::byte>> positionArray;
};

// One producer and one consumer. Closing drains any published frame and wakes both ends.
class RenderFrameMailbox {
public:
    bool publish(RenderFrame frame) {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [this] { return closed_ || !pending_; });
        if (closed_) {
            return false;
        }
        pending_ = std::move(frame);
        changed_.notify_one();
        return true;
    }

    std::optional<RenderFrame> take() {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [this] { return closed_ || pending_.has_value(); });
        auto frame = std::move(pending_);
        pending_.reset();
        changed_.notify_one();
        return frame;
    }

    void close() {
        std::lock_guard lock(mutex_);
        closed_ = true;
        changed_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<RenderFrame> pending_;
    bool closed_ = false;
};

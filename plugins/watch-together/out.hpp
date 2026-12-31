#pragma once
// What the Watch Together plugin says to the player (docs/WATCH_TOGETHER.md).

#include "../sdk/pvr_plugin.hpp"

#include <cerrno>
#include <cstddef>
#include <deque>
#include <string>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

namespace watchtogether {

// Lines to the player, written non-blocking. With the headset off the player may
// stop reading; a full pipe must never block this program (the server would drop
// us). Status lines are sent only when they change.
class Out {
public:
    explicit Out(int fd = STDOUT_FILENO) : fd_(fd) {
        const int flags = fcntl(fd_, F_GETFL, 0);
        if (flags >= 0) fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
    }

    void line(const std::string& json) {
        std::string l = json;
        l += '\n';
        if (l.size() > kCap) return;
        // Too much waits: the oldest lines go, but never one the player has the beginning of. It would
        // read the next line as the rest of it.
        const size_t keep = started_ ? 1 : 0;
        while (q_.size() > keep && bytes_ + l.size() > kCap) {
            const auto oldest = q_.begin() + static_cast<std::ptrdiff_t>(keep);
            bytes_ -= oldest->size();
            q_.erase(oldest);
        }
        q_.push_back(std::move(l));
        bytes_ += q_.back().size();
    }

    void status(const std::string& text, const char* level = "ok") {
        if (text == lastStatus_ && level == lastLevel_) return;
        lastStatus_ = text;
        lastLevel_ = level;
        line("{\"type\":\"status\",\"text\":" + pvrjson::quote(text) + ",\"level\":\"" + level + "\"}");
    }

    void notice(const std::string& text) { line("{\"type\":\"notice\",\"text\":" + pvrjson::quote(text) + "}"); }
    void log(const std::string& text) {
        line("{\"type\":\"log\",\"level\":\"info\",\"text\":" + pvrjson::quote(text) + "}");
    }
    void setSetting(const std::string& key, const std::string& value) {
        line("{\"type\":\"settings.set\",\"key\":" + pvrjson::quote(key) + ",\"value\":" + pvrjson::quote(value) + "}");
    }

    // Writes what it can. Returns false when the player is gone.
    bool flush() {
        while (!q_.empty()) {
            const std::string& front = q_.front();
            const ssize_t n = ::write(fd_, front.data(), front.size());
            if (n > 0) {
                if (static_cast<size_t>(n) < front.size()) {
                    q_.front() = front.substr(static_cast<size_t>(n));
                    bytes_ -= static_cast<size_t>(n);
                    started_ = true;
                    return true;
                }
                bytes_ -= front.size();
                q_.pop_front();
                started_ = false;
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
            return false;  // EPIPE: the player is gone
        }
        return true;
    }

    // Best effort for the last line before exit (the play that ends our wait).
    void flushUntil(long long deadlineMs) {
        while (!q_.empty() && pvrplugin::monoMs() < deadlineMs) {
            pollfd pfd{fd_, POLLOUT, 0};
            if (poll(&pfd, 1, 50) <= 0) continue;
            if (!flush()) return;
        }
    }

private:
    static constexpr size_t kCap = 64u * 1024;  // (and the rest of a started line)
    int fd_;
    std::deque<std::string> q_;
    size_t bytes_ = 0;
    bool started_ = false;  // the front is the rest of a line that is partly written
    std::string lastStatus_;
    std::string lastLevel_;
};

}  // namespace watchtogether

// unisip - lock-free single-producer / single-consumer ring buffer.
//
// Used for both directions of the media path:
//   producer = application thread (file / socket reader)
//   consumer = pjmedia media thread (conference bridge clock)
//
// Design rules (see docs/architecture.md §5.1):
//   - never block the media thread; when full, drop the OLDEST data because
//     for a live meeting fresh audio/video matters more than completeness;
//   - video is queued as WHOLE frames, never as a byte stream, because the
//     video conference bridge requires frame->size to exactly match the
//     preallocated get_frm_size (architecture.md §4.2).
#ifndef UNISIP_RING_BUFFER_HPP
#define UNISIP_RING_BUFFER_HPP

#include <atomic>
#include <cstddef>
#include <cstring>
#include <vector>

namespace unisip {

// ---------------------------------------------------------------------------
// Byte ring buffer for PCM audio.
// ---------------------------------------------------------------------------
class AudioRing {
public:
    explicit AudioRing(std::size_t capacity_bytes = 8192)
        : buf_(capacity_bytes), head_(0), tail_(0) {}

    // Producer: append samples. Drops the oldest audio if the buffer is full
    // so that latency stays bounded.
    void write(const void* data, std::size_t bytes) {
        const std::size_t cap = buf_.size();
        if (bytes >= cap) {
            // Payload larger than the whole buffer: keep only the tail.
            data = static_cast<const unsigned char*>(data) + (bytes - cap);
            bytes = cap;
        }
        std::size_t head = head_.load(std::memory_order_relaxed);
        std::size_t tail = tail_.load(std::memory_order_acquire);

        std::size_t used = (head + cap - tail) % cap;
        if (used + bytes > cap) {
            // Advance tail (consumer side) to make room; oldest data is lost.
            std::size_t drop = used + bytes - cap;
            tail_.store((tail + drop) % cap, std::memory_order_release);
        }

        std::size_t first = cap - head;
        if (first > bytes) first = bytes;
        std::memcpy(&buf_[head], data, first);
        if (bytes > first) {
            std::memcpy(&buf_[0],
                        static_cast<const unsigned char*>(data) + first,
                        bytes - first);
        }
        head_.store((head + bytes) % cap, std::memory_order_release);
    }

    // Consumer: fill `bytes` bytes. Missing data is filled with silence
    // (zero) so the media thread always gets a full frame.
    std::size_t read(void* data, std::size_t bytes) {
        const std::size_t cap = buf_.size();
        std::size_t head = head_.load(std::memory_order_acquire);
        std::size_t tail = tail_.load(std::memory_order_relaxed);

        std::size_t avail = (head + cap - tail) % cap;
        std::size_t take = avail < bytes ? avail : bytes;

        std::size_t first = cap - tail;
        if (first > take) first = take;
        std::memcpy(data, &buf_[tail], first);
        if (take > first) {
            std::memcpy(static_cast<unsigned char*>(data) + first, &buf_[0],
                        take - first);
        }
        tail_.store((tail + take) % cap, std::memory_order_release);

        if (take < bytes) {
            std::memset(static_cast<unsigned char*>(data) + take, 0,
                        bytes - take);
        }
        return take;
    }

    void clear() {
        tail_.store(head_.load(std::memory_order_acquire),
                    std::memory_order_release);
    }

private:
    std::vector<unsigned char> buf_;
    std::atomic<std::size_t> head_;
    std::atomic<std::size_t> tail_;
};

// ---------------------------------------------------------------------------
// Whole-frame queue for raw I420 video.
//
// Deliberately copies frames: a meeting may run 25 fps at 720p (~1.4 MB per
// frame) and the producer buffer must stay valid after write() returns.
// Depth is small on purpose - a deep queue only adds latency.
// ---------------------------------------------------------------------------
class VideoFrameQueue {
public:
    VideoFrameQueue(std::size_t frame_bytes, std::size_t depth = 4)
        : frame_bytes_(frame_bytes),
          depth_(depth),
          slots_(depth * frame_bytes),
          seq_(depth, 0),
          write_seq_(0),
          read_seq_(0) {}

    std::size_t frame_bytes() const { return frame_bytes_; }

    // Producer: enqueue one complete frame. When the queue is full the oldest
    // frame is overwritten (newest wins).
    bool write(const void* frame) {
        const std::size_t w = write_seq_.load(std::memory_order_relaxed);
        const std::size_t slot = w % depth_;
        std::memcpy(&slots_[slot * frame_bytes_], frame, frame_bytes_);
        seq_[slot] = w + 1;  // publish after the payload is visible
        write_seq_.store(w + 1, std::memory_order_release);
        return true;
    }

    // Consumer: copy the newest not-yet-consumed frame into `dst`.
    // Returns false when there is nothing new (caller decides whether to
    // repeat the previous frame or emit black).
    bool read(void* dst) {
        const std::size_t w = write_seq_.load(std::memory_order_acquire);
        const std::size_t r = read_seq_.load(std::memory_order_relaxed);
        if (w == r) return false;

        // Skip to the newest available frame; older ones are stale.
        const std::size_t newest = w - 1;
        const std::size_t slot = newest % depth_;
        if (seq_[slot] != newest + 1) return false;

        std::memcpy(dst, &slots_[slot * frame_bytes_], frame_bytes_);
        read_seq_.store(w, std::memory_order_release);
        return true;
    }

    // Peek the latest frame without consuming it (used to repeat the last
    // picture when the producer is slower than the bridge clock).
    bool peek_latest(void* dst) {
        const std::size_t w = write_seq_.load(std::memory_order_acquire);
        if (w == 0) return false;
        const std::size_t slot = (w - 1) % depth_;
        if (seq_[slot] != w) return false;
        std::memcpy(dst, &slots_[slot * frame_bytes_], frame_bytes_);
        return true;
    }

private:
    std::size_t frame_bytes_;
    std::size_t depth_;
    std::vector<unsigned char> slots_;
    std::vector<std::size_t> seq_;
    std::atomic<std::size_t> write_seq_;
    std::atomic<std::size_t> read_seq_;
};

}  // namespace unisip

#endif  // UNISIP_RING_BUFFER_HPP
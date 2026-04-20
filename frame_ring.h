// Signo: FFmpeg + Raylib Video Player (C++)
// Multi-layer alpha compositing, YUV→GPU pipeline, lock-free ring buffer
// Spartan architecture: decode on threads, convert on GPU, zero copies where possible
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>

// ── Lock-free SPSC ring buffer for decoded video frames ──────────────
// Single-producer (decoder thread), single-consumer (render thread).
// Each slot holds a complete YUV(A) frame as flat byte arrays.

struct VideoFrame {
    uint8_t* data[4];     // Y, U, V, A planes (A may be null)
    int      linesize[4]; // stride per plane
    int      width;
    int      height;
    int64_t  pts_us;      // presentation timestamp in microseconds
    bool     has_alpha;

    VideoFrame() : data{}, linesize{}, width(0), height(0), pts_us(0), has_alpha(false) {}

    void alloc(int w, int h, bool alpha) {
        free();
        width = w;
        height = h;
        has_alpha = alpha;
        int uv_w = (w + 1) / 2;
        int uv_h = (h + 1) / 2;
        data[0] = new uint8_t[w * h];         // Y
        data[1] = new uint8_t[uv_w * uv_h];   // U
        data[2] = new uint8_t[uv_w * uv_h];   // V
        linesize[0] = w;
        linesize[1] = uv_w;
        linesize[2] = uv_w;
        if (alpha) {
            data[3] = new uint8_t[w * h];     // A
            linesize[3] = w;
        }
    }

    void free() {
        for (int i = 0; i < 4; i++) {
            delete[] data[i];
            data[i] = nullptr;
            linesize[i] = 0;
        }
    }

    void copy_from(const uint8_t* const src[], const int src_linesize[], int w, int h, bool alpha) {
        if (width != w || height != h || has_alpha != alpha) {
            alloc(w, h, alpha);
        }
        // Copy Y
        for (int y = 0; y < h; y++)
            std::memcpy(data[0] + y * linesize[0], src[0] + y * src_linesize[0], w);
        // Copy U, V
        int uv_h = (h + 1) / 2;
        int uv_w = (w + 1) / 2;
        for (int y = 0; y < uv_h; y++) {
            std::memcpy(data[1] + y * linesize[1], src[1] + y * src_linesize[1], uv_w);
            std::memcpy(data[2] + y * linesize[2], src[2] + y * src_linesize[2], uv_w);
        }
        if (alpha && src[3]) {
            for (int y = 0; y < h; y++)
                std::memcpy(data[3] + y * linesize[3], src[3] + y * src_linesize[3], w);
        }
    }

    ~VideoFrame() { free(); }
    VideoFrame(const VideoFrame&) = delete;
    VideoFrame& operator=(const VideoFrame&) = delete;
    VideoFrame(VideoFrame&& o) noexcept
        : width(o.width), height(o.height), pts_us(o.pts_us), has_alpha(o.has_alpha) {
        for (int i = 0; i < 4; i++) {
            data[i] = o.data[i]; o.data[i] = nullptr;
            linesize[i] = o.linesize[i]; o.linesize[i] = 0;
        }
        o.width = 0; o.height = 0;
    }
    VideoFrame& operator=(VideoFrame&& o) noexcept {
        if (this != &o) {
            free();
            for (int i = 0; i < 4; i++) {
                data[i] = o.data[i]; o.data[i] = nullptr;
                linesize[i] = o.linesize[i]; o.linesize[i] = 0;
            }
            width = o.width; height = o.height;
            pts_us = o.pts_us; has_alpha = o.has_alpha;
            o.width = 0; o.height = 0;
        }
        return *this;
    }
};

// SPSC ring: power-of-2 capacity, atomic indices, no locks
template <int N>
struct FrameRing {
    static_assert((N & (N - 1)) == 0, "N must be power of 2");
    VideoFrame       slots[N];
    std::atomic<int> head{0}; // producer writes here
    std::atomic<int> tail{0}; // consumer reads here

    bool push(const uint8_t* const src[], const int linesize[], int w, int h, int64_t pts, bool alpha) {
        int h_val = head.load(std::memory_order_relaxed);
        int t_val = tail.load(std::memory_order_acquire);
        if (((h_val + 1) & (N - 1)) == t_val) return false; // full
        slots[h_val].copy_from(src, linesize, w, h, alpha);
        slots[h_val].pts_us = pts;
        head.store((h_val + 1) & (N - 1), std::memory_order_release);
        return true;
    }

    VideoFrame* peek() {
        int t_val = tail.load(std::memory_order_relaxed);
        int h_val = head.load(std::memory_order_acquire);
        if (t_val == h_val) return nullptr; // empty
        return &slots[t_val];
    }

    void pop() {
        int t_val = tail.load(std::memory_order_relaxed);
        tail.store((t_val + 1) & (N - 1), std::memory_order_release);
    }

    int size() const {
        int h = head.load(std::memory_order_acquire);
        int t = tail.load(std::memory_order_acquire);
        return (h - t + N) & (N - 1);
    }

    void clear() {
        head.store(0, std::memory_order_relaxed);
        tail.store(0, std::memory_order_relaxed);
    }
};

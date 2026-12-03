#pragma once

#include <Geode/Geode.hpp>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

// Ring buffer SPSC lock-free cho mẫu float. Bộ nhớ cấp phát sẵn một lần.
class SpscFloatRing {
public:
    explicit SpscFloatRing(size_t capacityPow2) : m_buf(capacityPow2), m_mask(capacityPow2 - 1) {}

    // Producer (audio thread của FMOD).
    size_t write(float const* src, size_t n) noexcept {
        uint64_t h = m_head.load(std::memory_order_relaxed);
        uint64_t t = m_tail.load(std::memory_order_acquire);
        size_t freeN = m_buf.size() - static_cast<size_t>(h - t);
        if (n > freeN) n = freeN;
        for (size_t i = 0; i < n; ++i) m_buf[(h + i) & m_mask] = src[i];
        m_head.store(h + n, std::memory_order_release);
        return n;
    }

    // Consumer (writer thread).
    size_t read(float* dst, size_t n) noexcept {
        uint64_t t = m_tail.load(std::memory_order_relaxed);
        uint64_t h = m_head.load(std::memory_order_acquire);
        size_t avail = static_cast<size_t>(h - t);
        if (n > avail) n = avail;
        for (size_t i = 0; i < n; ++i) dst[i] = m_buf[(t + i) & m_mask];
        m_tail.store(t + n, std::memory_order_release);
        return n;
    }

    // Phía consumer: bỏ toàn bộ dữ liệu đang chờ (an toàn khi producer vẫn chạy).
    void clear() noexcept {
        m_tail.store(m_head.load(std::memory_order_acquire), std::memory_order_release);
    }

private:
    std::vector<float> m_buf;
    size_t m_mask;
    alignas(64) std::atomic<uint64_t> m_head{0};
    alignas(64) std::atomic<uint64_t> m_tail{0};
};

class AudioCapture {
public:
    AudioCapture() = default;
    ~AudioCapture();

    // Tạo DSP tùy chỉnh gắn vào Master ChannelGroup. Idempotent.
    bool initDSP();
    void shutdownDSP();

    // Bật/tắt việc sao chép mẫu vào ring (âm thanh vẫn phát ra loa bình thường).
    void setCapturing(bool on) noexcept { m_capturing.store(on, std::memory_order_relaxed); }

    int sampleRate() const noexcept { return m_sampleRate; }
    static constexpr int kChannels = 2;

    // Nhận quyền sở hữu HANDLE của named pipe (đã connect) và khởi động thread ghi.
    bool startWriter(void* pipeHandle);
    // flush=true: ghi nốt phần còn lại rồi đóng pipe. flush=false: bỏ hết và đóng ngay.
    void stopWriter(bool flush);

    bool hasFailed() const noexcept { return m_failed.load(); }
    uint64_t droppedSamples() const noexcept { return m_dropped.load(); }

    // Được gọi từ callback của FMOD (audio thread). Không cấp phát, không khóa.
    void process(float const* in, float* out, unsigned int frames, int inChannels) noexcept;

private:
    void writerLoop(std::stop_token st);

    SpscFloatRing m_ring{1u << 19}; // 524288 float ≈ 5.4s stereo 48kHz (2 MB)
    std::atomic<bool> m_capturing{false};
    std::atomic<bool> m_failed{false};
    std::atomic<bool> m_discard{false};
    std::atomic<uint64_t> m_dropped{0};

    FMOD::DSP* m_dsp = nullptr;
    FMOD::ChannelGroup* m_master = nullptr;
    int m_sampleRate = 48000;

    void* m_pipe = nullptr;
    std::jthread m_writer;
};

#pragma once

#include "AudioCapture.hpp"
#include "RecorderConfig.hpp"

#include <Geode/Geode.hpp>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

class VideoCapture {
public:
    enum class FrameResult { Idle, Captured, Resized, Failed };

    VideoCapture() = default;
    ~VideoCapture();

    // Phải gọi trên luồng render (có GL context).
    bool start(RecorderConfig const& cfg, int width, int height,
               std::filesystem::path const& output, AudioCapture* audio);

    // Gọi ngay TRƯỚC swapBuffers mỗi frame (luồng render).
    FrameResult captureFrame(int currentWidth, int currentHeight, bool paused);

    // graceful=true: đẩy nốt buffer, đóng pipe và chờ FFmpeg ghi xong moov atom.
    // graceful=false: hủy ngay (kill FFmpeg), file tạm có thể hỏng.
    void stop(bool graceful);

    bool isRunning() const noexcept { return m_running; }
    bool hasFailed() const noexcept { return m_failed.load(); }
    bool audioEnabled() const noexcept { return m_audioOn; }
    double capturedSeconds() const noexcept {
        return m_fps > 0 ? static_cast<double>(m_framesQueued.load()) / m_fps : 0.0;
    }

private:
    static constexpr size_t kSlots = 3;

    struct Slot {
        std::vector<uint8_t> data;
        uint32_t repeat = 1;
    };

    bool launchProcess(RecorderConfig const& cfg, std::filesystem::path const& out, bool withAudio);
    void encoderLoop(std::stop_token st);
    bool pushFrame(uint8_t const* src, uint32_t repeat);
    void pushPendingFrom(int pboIndex, uint32_t repeat);
    void flushPending();
    void releaseGL();

    // Cấu hình phiên
    int m_w = 0, m_h = 0, m_fps = 60;
    size_t m_frameBytes = 0;
    bool m_running = false;
    bool m_audioOn = false;
    AudioCapture* m_audio = nullptr;

    // Double PBO
    unsigned int m_pbo[2] = {0, 0};
    int m_pboIndex = 0;
    bool m_hasPending = false;
    uint32_t m_pendingRepeat[2] = {1, 1};

    // Nhịp thời gian
    std::chrono::steady_clock::time_point m_last{};
    double m_acc = 0.0;
    uint32_t m_carry = 0; // số lần lặp bù cho các frame bị rơi

    // Ring buffer cố định 3 slot (cấp phát một lần lúc start)
    std::array<Slot, kSlots> m_slots;
    size_t m_head = 0, m_tail = 0; // đếm đơn điệu, bảo vệ bởi m_mutex
    std::mutex m_mutex;
    std::condition_variable_any m_cv;
    std::jthread m_encoder;
    std::atomic<bool> m_discard{false};
    std::atomic<bool> m_failed{false};
    std::atomic<uint64_t> m_framesQueued{0};

    // Windows handles (void* để header không kéo windows.h)
    void* m_process = nullptr;
    void* m_stdinWrite = nullptr;
};

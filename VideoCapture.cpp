#include "VideoCapture.hpp"
#include "FsCompat.hpp"

#include <algorithm>
#include <cstring>
#include <string>

#ifdef GEODE_IS_WINDOWS
#include <windows.h>
#endif

using namespace geode::prelude;
using Clock = std::chrono::steady_clock;

namespace {
#ifdef GEODE_IS_WINDOWS
    bool writeAll(HANDLE h, uint8_t const* data, size_t n) {
        while (n > 0) {
            DWORD written = 0;
            DWORD chunk = static_cast<DWORD>(std::min<size_t>(n, 1u << 20));
            if (!WriteFile(h, data, chunk, &written, nullptr) || written == 0) return false;
            data += written;
            n -= written;
        }
        return true;
    }

    std::filesystem::path resolveFfmpeg(std::filesystem::path const& configured) {
        if (configured.is_absolute() && fsx::exists(configured)) return configured;
        auto* mod = Mod::get();
        for (auto const& dir : {mod->getSaveDir(), mod->getConfigDir()}) {
            std::filesystem::path candidate = dir; candidate /= configured;
            if (fsx::exists(candidate)) return candidate;
        }
        return configured; // CreateProcess sẽ tìm trong thư mục exe game và PATH
    }

    // Mỗi encoder có tham số chất lượng riêng (nvenc/amf/qsv không nhận -crf).
    std::wstring encoderArgs(RecorderConfig const& c) {
        std::wstring q = std::to_wstring(c.crf);
        if (c.encoder == "h264_nvenc")
            return L" -c:v h264_nvenc -preset p1 -tune ll -rc vbr -cq " + q + L" -b:v 0";
        if (c.encoder == "h264_amf")
            return L" -c:v h264_amf -quality speed -rc cqp -qp_i " + q + L" -qp_p " + q + L" -qp_b " + q;
        if (c.encoder == "h264_qsv")
            return L" -c:v h264_qsv -preset veryfast -global_quality " + q;
        return L" -c:v libx264 -preset ultrafast -tune zerolatency -crf " + q;
    }
#endif
}

VideoCapture::~VideoCapture() {
    stop(false);
}

// ---------------------------------------------------------------- start

bool VideoCapture::start(RecorderConfig const& cfg, int width, int height,
                         std::filesystem::path const& output, AudioCapture* audio) {
#ifndef GEODE_IS_WINDOWS
    log::warn("VideoCapture: chỉ hỗ trợ Windows");
    return false;
#else
    if (m_running) return false;
    if (width < 16 || height < 16 || width > 16384 || height > 16384) {
        log::warn("VideoCapture: kích thước khung hình không hợp lệ {}x{}", width, height);
        return false;
    }

    m_w = width;
    m_h = height;
    m_fps = cfg.fps;
    m_frameBytes = static_cast<size_t>(width) * height * 4;
    m_audio = audio;
    m_head = m_tail = 0;
    m_carry = 0;
    m_acc = 0.0;
    m_hasPending = false;
    m_pboIndex = 0;
    m_discard = false;
    m_failed = false;
    m_framesQueued = 0;

    // Ring buffer cố định: 3 slot cấp phát sẵn, RAM không đổi dù quay bao lâu.
    for (auto& s : m_slots) {
        s.data.assign(m_frameBytes, 0);
        s.repeat = 1;
    }

    // 2 PBO cho DMA bất đồng bộ.
    glGenBuffers(2, m_pbo);
    for (int i = 0; i < 2; ++i) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, m_pbo[i]);
        glBufferData(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(m_frameBytes), nullptr, GL_STREAM_READ);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);

    if (!launchProcess(cfg, output, audio != nullptr)) {
        releaseGL();
        for (auto& s : m_slots) { s.data.clear(); s.data.shrink_to_fit(); }
        return false;
    }

    m_running = true;
    m_last = Clock::now();
    m_encoder = std::jthread([this](std::stop_token st) { encoderLoop(st); });

    if (m_audioOn) m_audio->setCapturing(true);
    log::info("VideoCapture: bắt đầu quay {}x{} @ {} FPS, encoder {}, audio {}",
              m_w, m_h, m_fps, cfg.encoder, m_audioOn ? "bật" : "tắt");
    return true;
#endif
}

// ----------------------------------------------------- tiến trình FFmpeg

bool VideoCapture::launchProcess(RecorderConfig const& cfg, std::filesystem::path const& out, bool withAudio) {
#ifndef GEODE_IS_WINDOWS
    return false;
#else
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE inRead = nullptr, inWrite = nullptr;
    if (!CreatePipe(&inRead, &inWrite, &sa, 4u << 20)) {
        log::error("VideoCapture: CreatePipe thất bại ({})", GetLastError());
        return false;
    }
    SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0); // chỉ đầu đọc được kế thừa

    // stdout/stderr của FFmpeg → file log để chẩn đoán lỗi.
    auto logPath = Mod::get()->getSaveDir() / "ffmpeg_log.txt";
    HANDLE logH = CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (logH == INVALID_HANDLE_VALUE) {
        logH = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    }

    // Named pipe cho audio (server là mod, FFmpeg là client).
    HANDLE audioPipe = INVALID_HANDLE_VALUE;
    std::wstring pipeName;
    if (withAudio) {
        pipeName = L"\\\\.\\pipe\\gd_geode_rec_audio_" + std::to_wstring(GetCurrentProcessId());
        audioPipe = CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_OUTBOUND,
                                     PIPE_TYPE_BYTE | PIPE_WAIT, 1, 1u << 20, 0, 0, nullptr);
        if (audioPipe == INVALID_HANDLE_VALUE) {
            log::warn("VideoCapture: không tạo được named pipe audio ({}), chuyển sang chỉ video", GetLastError());
            withAudio = false;
        }
    }

    // Input audio đặt TRƯỚC để FFmpeg mở (connect) pipe audio ngay,
    // tránh deadlock khi nó chờ dữ liệu probe video.
    auto ffmpeg = resolveFfmpeg(cfg.ffmpegPath);
    std::wstring cmd = L"\"" + ffmpeg.wstring() + L"\" -hide_banner -loglevel warning -nostats -y";
    if (withAudio) {
        cmd += L" -thread_queue_size 1024 -f f32le -ar " + std::to_wstring(m_audio->sampleRate()) +
               L" -ac " + std::to_wstring(AudioCapture::kChannels) + L" -i " + pipeName;
    }
    cmd += L" -thread_queue_size 512 -f rawvideo -pix_fmt rgba -s " + std::to_wstring(m_w) + L"x" +
           std::to_wstring(m_h) + L" -r " + std::to_wstring(m_fps) + L" -i -";
    cmd += L" -vf \"vflip,crop=trunc(iw/2)*2:trunc(ih/2)*2:0:0\"";
    cmd += withAudio ? L" -map 1:v:0 -map 0:a:0" : L" -map 0:v:0";
    cmd += encoderArgs(cfg);
    cmd += L" -pix_fmt yuv420p";
    if (withAudio) cmd += L" -c:a aac -b:a 192k";
    cmd += L" -movflags +faststart \"" + out.wstring() + L"\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = inRead;
    si.hStdOutput = logH;
    si.hStdError = logH;
    PROCESS_INFORMATION pi{};

    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    auto workDir = Mod::get()->getSaveDir().wstring();

    BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                             nullptr, workDir.c_str(), &si, &pi);
    DWORD createErr = ok ? 0 : GetLastError();

    CloseHandle(inRead);
    if (logH != INVALID_HANDLE_VALUE) CloseHandle(logH);

    if (!ok) {
        log::error("VideoCapture: không chạy được FFmpeg '{}' (lỗi {})", utils::string::pathToString(ffmpeg), createErr);
        CloseHandle(inWrite);
        if (audioPipe != INVALID_HANDLE_VALUE) CloseHandle(audioPipe);
        return false;
    }
    CloseHandle(pi.hThread);

    if (withAudio) {
        // Chờ FFmpeg connect vào pipe audio (tối đa 5 giây).
        std::atomic<int> state{0}; // 0 = đang chờ, 1 = ok, 2 = lỗi
        std::thread connector([&] {
            BOOL c = ConnectNamedPipe(audioPipe, nullptr);
            state.store((c || GetLastError() == ERROR_PIPE_CONNECTED) ? 1 : 2);
        });
        auto deadline = Clock::now() + std::chrono::seconds(5);
        while (state.load() == 0 && Clock::now() < deadline) {
            if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) break; // FFmpeg đã chết
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        while (state.load() == 0) { // hủy ConnectNamedPipe đang block
            CancelSynchronousIo(connector.native_handle());
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        connector.join();

        if (state.load() != 1) {
            log::warn("VideoCapture: FFmpeg không nhận luồng audio, tự động chuyển sang chỉ video (xem ffmpeg_log.txt)");
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 2000);
            CloseHandle(pi.hProcess);
            CloseHandle(inWrite);
            CloseHandle(audioPipe);
            return launchProcess(cfg, out, false);
        }

        if (!m_audio->startWriter(audioPipe)) {
            log::warn("VideoCapture: không khởi động được writer audio, chuyển sang chỉ video");
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 2000);
            CloseHandle(pi.hProcess);
            CloseHandle(inWrite);
            CloseHandle(audioPipe);
            return launchProcess(cfg, out, false);
        }
        m_audioOn = true;
    } else {
        m_audioOn = false;
    }

    m_process = pi.hProcess;
    m_stdinWrite = inWrite;
    return true;
#endif
}

// ------------------------------------------------------------ encoder

void VideoCapture::encoderLoop(std::stop_token st) {
#ifdef GEODE_IS_WINDOWS
    HANDLE pipe = static_cast<HANDLE>(m_stdinWrite);
    for (;;) {
        size_t idx;
        uint32_t repeat;
        {
            std::unique_lock lock(m_mutex);
            m_cv.wait(lock, st, [&] { return m_head != m_tail; });
            if (m_head == m_tail) break; // có yêu cầu dừng và ring đã rỗng
            idx = m_tail % kSlots;
            repeat = m_slots[idx].repeat;
        }
        if (m_discard.load(std::memory_order_acquire)) break;

        auto const& data = m_slots[idx].data;
        for (uint32_t r = 0; r < repeat; ++r) {
            if (!writeAll(pipe, data.data(), m_frameBytes)) {
                m_failed.store(true);
                return;
            }
        }
        {
            std::lock_guard lock(m_mutex);
            ++m_tail;
        }
    }
#endif
}

bool VideoCapture::pushFrame(uint8_t const* src, uint32_t repeat) {
    size_t idx;
    {
        std::lock_guard lock(m_mutex);
        if (m_head - m_tail >= kSlots) {
            // Ring đầy: rơi frame này nhưng cộng bù thời lượng vào frame kế tiếp.
            m_carry = std::min<uint32_t>(m_carry + repeat, static_cast<uint32_t>(m_fps) * 2);
            return false;
        }
        idx = m_head % kSlots;
    }
    std::memcpy(m_slots[idx].data.data(), src, m_frameBytes);
    m_slots[idx].repeat = repeat + m_carry;
    m_framesQueued.fetch_add(repeat + m_carry, std::memory_order_relaxed);
    m_carry = 0;
    {
        std::lock_guard lock(m_mutex);
        ++m_head;
    }
    m_cv.notify_one();
    return true;
}

void VideoCapture::pushPendingFrom(int pboIndex, uint32_t repeat) {
    glBindBuffer(GL_PIXEL_PACK_BUFFER, m_pbo[pboIndex]);
    void* ptr = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, static_cast<GLsizeiptr>(m_frameBytes), GL_MAP_READ_BIT);
    if (ptr) {
        pushFrame(static_cast<uint8_t const*>(ptr), repeat);
        glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    }
}

void VideoCapture::flushPending() {
    if (!m_hasPending) return;
    int prev = 1 - m_pboIndex; // PBO đã được ghi ở lần capture gần nhất
    GLint oldBinding = 0;
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &oldBinding);
    pushPendingFrom(prev, m_pendingRepeat[prev]);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(oldBinding));
    m_hasPending = false;
}

// ------------------------------------------------------------ capture

VideoCapture::FrameResult VideoCapture::captureFrame(int curW, int curH, bool paused) {
    if (!m_running) return FrameResult::Idle;
    if (m_failed.load()) return FrameResult::Failed;

    auto now = Clock::now();
    if (paused) {
        m_last = now; // không tích lũy thời gian khi pause
        m_acc = 0.0;
        return FrameResult::Idle;
    }
    if (curW != m_w || curH != m_h) return FrameResult::Resized;

    double dt = std::chrono::duration<double>(now - m_last).count();
    m_last = now;
    m_acc += std::min(dt, 0.25); // chặn hitch lớn làm tràn bộ đếm

    double const step = 1.0 / m_fps;
    if (m_acc < step) return FrameResult::Idle;

    uint32_t due = static_cast<uint32_t>(m_acc / step);
    m_acc -= due * step;
    due = std::clamp<uint32_t>(due, 1, 8); // game chậm hơn FPS quay → lặp frame để giữ đúng tốc độ

    GLint oldBinding = 0;
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &oldBinding);

    int cur = m_pboIndex;
    int prev = 1 - cur;

    // 1) Yêu cầu GPU chép framebuffer vào PBO hiện tại (DMA bất đồng bộ).
    glBindBuffer(GL_PIXEL_PACK_BUFFER, m_pbo[cur]);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadBuffer(GL_BACK);
    glReadPixels(0, 0, m_w, m_h, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

    // 2) Lấy PBO của lần trước (đã xong DMA) → ring buffer.
    if (m_hasPending) {
        pushPendingFrom(prev, m_pendingRepeat[prev]);
    }

    glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(oldBinding));

    m_pendingRepeat[cur] = due;
    m_hasPending = true;
    m_pboIndex = prev;
    return FrameResult::Captured;
}

// --------------------------------------------------------------- stop

void VideoCapture::releaseGL() {
    if (m_pbo[0] || m_pbo[1]) {
        glDeleteBuffers(2, m_pbo);
        m_pbo[0] = m_pbo[1] = 0;
    }
}

void VideoCapture::stop(bool graceful) {
    if (!m_running) return;
    m_running = false;
    if (m_audio) m_audio->setCapturing(false);

#ifdef GEODE_IS_WINDOWS
    HANDLE proc = static_cast<HANDLE>(m_process);

    if (!graceful) {
        if (proc) TerminateProcess(proc, 1); // mở khóa các WriteFile đang chờ
    } else if (!m_failed.load()) {
        flushPending();
    }

    m_discard.store(!graceful, std::memory_order_release);
    m_encoder.request_stop();
    if (m_encoder.joinable()) m_encoder.join();

    if (m_stdinWrite) {
        CloseHandle(static_cast<HANDLE>(m_stdinWrite)); // EOF cho luồng video
        m_stdinWrite = nullptr;
    }
    if (m_audioOn && m_audio) m_audio->stopWriter(graceful); // flush + EOF cho audio

    if (proc) {
        if (graceful) {
            if (WaitForSingleObject(proc, 20000) == WAIT_TIMEOUT) {
                log::warn("VideoCapture: FFmpeg không kết thúc sau 20s, buộc dừng");
                TerminateProcess(proc, 1);
                WaitForSingleObject(proc, 2000);
            }
        } else {
            WaitForSingleObject(proc, 2000);
        }
        CloseHandle(proc);
        m_process = nullptr;
    }
#endif

    releaseGL();
    for (auto& s : m_slots) { s.data.clear(); s.data.shrink_to_fit(); }
    m_hasPending = false;
    m_audioOn = false;
    m_audio = nullptr;
    log::info("VideoCapture: đã dừng ({})", graceful ? "hoàn tất" : "hủy");
}

#include "RecorderManager.hpp"
#include "FsCompat.hpp"

using namespace geode::prelude;

RecorderManager& RecorderManager::get() {
    // Cố ý không hủy lúc thoát process (tránh gọi GL sau khi context đã chết).
    static RecorderManager* instance = new RecorderManager();
    return *instance;
}

std::filesystem::path RecorderManager::tempPath() {
    return Mod::get()->getSaveDir() / "temp_recording.mp4";
}

void RecorderManager::notify(std::string const& text, bool success) {
    Loader::get()->queueInMainThread([text, success] {
        Notification::create(text, success ? NotificationIcon::Success : NotificationIcon::Error)->show();
    });
}

static bool isGamePaused() {
    auto* scene = CCDirector::get()->getRunningScene();
    if (!scene) return false;
    return scene->getChildByType<PauseLayer>(0) != nullptr;
}

static std::string sanitizeFileName(std::string s) {
    std::string out;
    for (unsigned char c : s) {
        if (c < 0x20 || std::string_view("<>:\"/\\|?*").find(static_cast<char>(c)) != std::string_view::npos) continue;
        out.push_back(static_cast<char>(c));
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    if (out.empty()) out = "Level";
    return out;
}

// ------------------------------------------------------------- phiên quay

bool RecorderManager::startSession() {
    stopSession(false);
    deleteTemp();

    auto cfg = RecorderConfig::load();
    auto* view = CCDirector::get()->getOpenGLView();
    if (!view) return false;
    auto size = view->getFrameSize();

    fsx::createDirs(Mod::get()->getSaveDir());

    bool wantAudio = cfg.recordAudio && m_audio.initDSP();
    if (cfg.recordAudio && !wantAudio) {
        log::warn("RecorderManager: không khởi tạo được audio capture, quay chỉ video");
    }

    if (!m_video.start(cfg, static_cast<int>(size.width), static_cast<int>(size.height),
                       tempPath(), wantAudio ? &m_audio : nullptr)) {
        m_state = State::Idle;
        if (!m_warnedStartFail) {
            m_warnedStartFail = true;
            notify("Không thể khởi động FFmpeg. Kiểm tra cài đặt ffmpeg-path và ffmpeg_log.txt", false);
        }
        return false;
    }
    m_state = State::Recording;
    return true;
}

void RecorderManager::stopSession(bool graceful) {
    if (m_video.isRunning()) {
        m_audio.setCapturing(false);
        m_video.stop(graceful);
    }
    if (m_state == State::Recording) {
        m_state = graceful ? State::Finalized : State::Idle;
    }
}

void RecorderManager::deleteTemp() {
    auto p = tempPath();
    if (fsx::exists(p)) fsx::remove(p);
}

// ------------------------------------------------------------ vòng đời

void RecorderManager::onLevelEnter() {
    m_warnedStartFail = false;
    if (m_state == State::Recording) return; // resetLevel trong init đã khởi động rồi
    if (RecorderConfig::load().autoRecord) startSession();
}

void RecorderManager::onReset() {
    auto cfg = RecorderConfig::load();
    if (!cfg.autoRecord) return;

    if (m_state == State::Recording) {
        if (!cfg.attemptOnly) return; // quay liền mạch qua các lần thử
        stopSession(false);
        deleteTemp();
        startSession();
    } else {
        startSession(); // Idle/Finalized: lần thử mới
    }
}

void RecorderManager::onQuit() {
    stopSession(false);
    if (!RecorderConfig::load().keepTemp) deleteTemp();
    m_state = State::Idle;
}

void RecorderManager::onFrame(int width, int height) {
    if (m_state != State::Recording) return;

    if (!PlayLayer::get()) { // đã rời level mà không qua onQuit
        onQuit();
        return;
    }

    bool paused = isGamePaused();
    if (m_video.audioEnabled()) m_audio.setCapturing(!paused);

    switch (m_video.captureFrame(width, height, paused)) {
        case VideoCapture::FrameResult::Resized:
            log::info("RecorderManager: cửa sổ đổi kích thước, khởi động lại phiên quay");
            stopSession(false);
            deleteTemp();
            startSession();
            break;
        case VideoCapture::FrameResult::Failed:
            log::error("RecorderManager: FFmpeg ngừng nhận dữ liệu, dừng quay");
            stopSession(false);
            deleteTemp();
            m_state = State::Idle;
            notify("Quay video thất bại: FFmpeg đã dừng. Xem ffmpeg_log.txt", false);
            break;
        default:
            break;
    }
}

// -------------------------------------------------------------- export

void RecorderManager::requestExport(std::string levelName, int percent) {
    if (m_exportDialogOpen) return;

    if (m_state == State::Recording) {
        stopSession(true); // đóng pipe, FFmpeg ghi moov atom
    }
    if (m_state != State::Finalized || !fsx::exists(tempPath())) {
        notify("Chưa có video nào để xuất.", false);
        return;
    }

    std::string name = sanitizeFileName(levelName) + "_" + std::to_string(percent) + "%.mp4";

    file::FilePickOptions options;
    options.defaultPath = std::filesystem::path(name);
    options.filters = {{"MP4 video", {"*.mp4"}}};

    m_exportDialogOpen = true;
    m_pickListener.bind([this](PickTask::Event* event) {
        if (auto* result = event->getValue()) {
            m_exportDialogOpen = false;
            if (result->isOk()) {
                finishExport(result->unwrap());
            } else {
                notify("Không thể mở hộp thoại lưu file.", false);
            }
        } else if (event->isCancelled()) {
            m_exportDialogOpen = false;
            notify("Đã hủy xuất video (file tạm vẫn được giữ, bấm Export lại để thử).", false);
        }
    });
    m_pickListener.setFilter(file::pick(file::PickMode::SaveFile, options));
}

void RecorderManager::finishExport(std::filesystem::path dest) {
    if (dest.extension() != ".mp4") dest += ".mp4";

    if (!fsx::copyOverwrite(tempPath(), dest)) {
        notify("Xuất video thất bại: không ghi được file đích.", false);
        return;
    }
    if (!RecorderConfig::load().keepTemp) deleteTemp();
    m_state = State::Idle;
    notify("Đã xuất video thành công!", true);
}

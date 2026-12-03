#pragma once

#include "AudioCapture.hpp"
#include "RecorderConfig.hpp"
#include "VideoCapture.hpp"

#include <Geode/Geode.hpp>
#include <filesystem>
#include <string>

class RecorderManager {
public:
    enum class State { Idle, Recording, Finalized };

    static RecorderManager& get();

    // Vòng đời (gọi từ Hooks, luồng chính)
    void onLevelEnter();
    void onReset();
    void onQuit();
    void onFrame(int width, int height); // ngay trước swapBuffers

    // Export Video: levelName/percent do UI lấy từ PlayLayer.
    void requestExport(std::string levelName, int percent);

    bool isRecording() const { return m_state == State::Recording; }
    double elapsedSeconds() const { return m_video.capturedSeconds(); }

private:
    RecorderManager() = default;

    using PickTask = geode::Task<geode::Result<std::filesystem::path>>;

    bool startSession();
    void stopSession(bool graceful);
    void deleteTemp();
    void finishExport(std::filesystem::path dest);
    static void notify(std::string const& text, bool success);
    static std::filesystem::path tempPath();

    State m_state = State::Idle;
    VideoCapture m_video;
    AudioCapture m_audio;
    bool m_warnedStartFail = false;
    bool m_exportDialogOpen = false;
    geode::EventListener<PickTask> m_pickListener;
};

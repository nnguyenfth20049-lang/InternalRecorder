#pragma once

#include <Geode/Geode.hpp>
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>

struct RecorderConfig {
    bool autoRecord = true;
    bool attemptOnly = true;
    bool recordAudio = true;
    int fps = 60;
    std::string encoder = "libx264";
    int crf = 20;
    std::filesystem::path ffmpegPath = "ffmpeg.exe";
    bool showIndicator = true;
    bool keepTemp = false;

    static RecorderConfig load() {
        auto* mod = geode::Mod::get();
        RecorderConfig c;
        c.autoRecord = mod->getSettingValue<bool>("auto-record");
        c.attemptOnly = mod->getSettingValue<bool>("record-current-attempt-only");
        c.recordAudio = mod->getSettingValue<bool>("record-audio");
        c.fps = static_cast<int>(std::clamp<int64_t>(mod->getSettingValue<int64_t>("fps"), 30, 240));
        c.encoder = mod->getSettingValue<std::string>("encoder");
        c.crf = static_cast<int>(std::clamp<int64_t>(mod->getSettingValue<int64_t>("crf"), 12, 32));
        c.ffmpegPath = std::filesystem::path(mod->getSettingValue<std::string>("ffmpeg-path"));
        c.showIndicator = mod->getSettingValue<bool>("show-indicator");
        c.keepTemp = mod->getSettingValue<bool>("keep-temp-file");
        return c;
    }
};

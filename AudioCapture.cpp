#include "AudioCapture.hpp"

#include <chrono>
#include <cstring>

#ifdef GEODE_IS_WINDOWS
#include <windows.h>
#endif

using namespace geode::prelude;

namespace {
    std::atomic<AudioCapture*> s_instance{nullptr};

    FMOD_RESULT F_CALL dspReadCallback(
        FMOD_DSP_STATE*, float* inBuffer, float* outBuffer,
        unsigned int length, int inChannels, int* outChannels
    ) {
        if (outChannels) *outChannels = inChannels;
        if (auto* self = s_instance.load(std::memory_order_acquire)) {
            self->process(inBuffer, outBuffer, length, inChannels);
        } else if (inBuffer != outBuffer) {
            std::memcpy(outBuffer, inBuffer, sizeof(float) * length * static_cast<size_t>(inChannels));
        }
        return FMOD_OK;
    }
}

AudioCapture::~AudioCapture() {
    stopWriter(false);
    shutdownDSP();
}

bool AudioCapture::initDSP() {
    if (m_dsp) return true;

    auto* engine = FMODAudioEngine::sharedEngine();
    if (!engine || !engine->m_system) {
        log::warn("AudioCapture: FMODAudioEngine chưa sẵn sàng");
        return false;
    }
    FMOD::System* sys = engine->m_system;

    FMOD::ChannelGroup* master = nullptr;
    if (sys->getMasterChannelGroup(&master) != FMOD_OK || !master) {
        log::warn("AudioCapture: không lấy được master ChannelGroup");
        return false;
    }

    int rate = 0, rawChannels = 0;
    FMOD_SPEAKERMODE speakerMode;
    if (sys->getSoftwareFormat(&rate, &speakerMode, &rawChannels) == FMOD_OK && rate > 0) {
        m_sampleRate = rate;
    }

    FMOD_DSP_DESCRIPTION desc;
    std::memset(&desc, 0, sizeof(desc));
    desc.pluginsdkversion = FMOD_PLUGIN_SDK_VERSION;
    std::strncpy(desc.name, "GeodeRecorderTap", sizeof(desc.name) - 1);
    desc.version = 0x00010000;
    desc.numinputbuffers = 1;
    desc.numoutputbuffers = 1;
    desc.read = dspReadCallback;

    FMOD::DSP* dsp = nullptr;
    if (sys->createDSP(&desc, &dsp) != FMOD_OK || !dsp) {
        log::warn("AudioCapture: createDSP thất bại");
        return false;
    }

    s_instance.store(this, std::memory_order_release);
    if (master->addDSP(FMOD_CHANNELCONTROL_DSP_TAIL, dsp) != FMOD_OK) {
        s_instance.store(nullptr, std::memory_order_release);
        dsp->release();
        log::warn("AudioCapture: addDSP thất bại");
        return false;
    }

    m_dsp = dsp;
    m_master = master;
    log::info("AudioCapture: DSP đã gắn vào master bus ({} Hz)", m_sampleRate);
    return true;
}

void AudioCapture::shutdownDSP() {
    setCapturing(false);
    if (m_dsp) {
        if (m_master) m_master->removeDSP(m_dsp);
        m_dsp->release();
        m_dsp = nullptr;
        m_master = nullptr;
    }
    s_instance.store(nullptr, std::memory_order_release);
}

void AudioCapture::process(float const* in, float* out, unsigned int frames, int inChannels) noexcept {
    // 1) Pass-through: âm thanh vẫn ra loa bình thường.
    if (in != out) {
        std::memcpy(out, in, sizeof(float) * frames * static_cast<size_t>(inChannels));
    }
    if (!m_capturing.load(std::memory_order_relaxed) || inChannels <= 0) return;

    // 2) Sao chép sang ring dưới dạng float32 stereo interleaved.
    if (inChannels == 2) {
        size_t want = static_cast<size_t>(frames) * 2;
        size_t wrote = m_ring.write(in, want);
        if (wrote < want) m_dropped.fetch_add(want - wrote, std::memory_order_relaxed);
        return;
    }

    float tmp[1024];
    unsigned int done = 0;
    while (done < frames) {
        unsigned int n = frames - done;
        if (n > 512) n = 512;
        for (unsigned int i = 0; i < n; ++i) {
            float l = in[(done + i) * inChannels];
            float r = inChannels > 1 ? in[(done + i) * inChannels + 1] : l;
            tmp[i * 2] = l;
            tmp[i * 2 + 1] = r;
        }
        size_t want = static_cast<size_t>(n) * 2;
        size_t wrote = m_ring.write(tmp, want);
        if (wrote < want) m_dropped.fetch_add(want - wrote, std::memory_order_relaxed);
        done += n;
    }
}

#ifdef GEODE_IS_WINDOWS

bool AudioCapture::startWriter(void* pipeHandle) {
    stopWriter(false);
    if (!pipeHandle) return false;
    m_pipe = pipeHandle;
    m_failed.store(false);
    m_discard.store(false);
    m_dropped.store(0);
    m_ring.clear();
    m_writer = std::jthread([this](std::stop_token st) { writerLoop(st); });
    return true;
}

void AudioCapture::writerLoop(std::stop_token st) {
    std::vector<float> chunk(8192);
    HANDLE pipe = static_cast<HANDLE>(m_pipe);

    while (!m_discard.load(std::memory_order_acquire)) {
        size_t n = m_ring.read(chunk.data(), chunk.size());
        if (n == 0) {
            if (st.stop_requested()) break; // ring đã rỗng và có yêu cầu dừng
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        auto const* bytes = reinterpret_cast<uint8_t const*>(chunk.data());
        size_t remaining = n * sizeof(float);
        while (remaining > 0) {
            DWORD written = 0;
            if (!WriteFile(pipe, bytes, static_cast<DWORD>(remaining), &written, nullptr) || written == 0) {
                m_failed.store(true);
                return;
            }
            bytes += written;
            remaining -= written;
        }
    }
}

void AudioCapture::stopWriter(bool flush) {
    if (m_writer.joinable()) {
        m_discard.store(!flush, std::memory_order_release);
        m_writer.request_stop();
        m_writer.join();
    }
    if (m_pipe) {
        CloseHandle(static_cast<HANDLE>(m_pipe)); // FFmpeg nhận EOF cho luồng audio
        m_pipe = nullptr;
    }
}

#else

bool AudioCapture::startWriter(void*) {
    log::warn("AudioCapture: pipe audio chỉ hỗ trợ Windows");
    return false;
}
void AudioCapture::writerLoop(std::stop_token) {}
void AudioCapture::stopWriter(bool) {}

#endif

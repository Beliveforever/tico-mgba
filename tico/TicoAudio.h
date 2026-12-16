/// @file TicoAudio.h
/// @brief Reusable audio manager for Tico libretro frontend
/// Uses callback-based audio with ring buffer and resampling

#pragma once

#include <SDL.h>
#include <SDL_mixer.h>
#include <algorithm>
#include <atomic>
#include <numeric>
#include <cstdint>
#include <cstring>
#include <vector>
#ifdef __SWITCH__
#include <switch.h>
#include <switch/kernel/mutex.h>
#include <switch/kernel/condvar.h>
extern "C" {

}
#endif
#include "TicoLogger.h"

/// @brief Thread-safe lock-free SPSC ring buffer for audio samples
template <typename T>
class TicoRingBuffer
{
public:
    explicit TicoRingBuffer(size_t size) : m_buffer(size), m_head(0), m_tail(0) {}

    void Write(const T *data, size_t count)
    {
        size_t currentTail = m_tail.load(std::memory_order_relaxed);
        size_t currentHead = m_head.load(std::memory_order_acquire);
        size_t capacity = m_buffer.size();

        size_t freeSpace = (capacity + currentHead - currentTail - 1) % capacity;
        size_t toWrite = (count < freeSpace) ? count : freeSpace;

        if (toWrite == 0)
            return;

        size_t part1 = std::min(toWrite, capacity - currentTail);
        std::copy(data, data + part1, m_buffer.begin() + currentTail);

        if (part1 < toWrite)
        {
            std::copy(data + part1, data + toWrite, m_buffer.begin());
        }

        m_tail.store((currentTail + toWrite) % capacity, std::memory_order_release);
    }

    size_t Read(T *data, size_t count)
    {
        size_t currentHead = m_head.load(std::memory_order_relaxed);
        size_t currentTail = m_tail.load(std::memory_order_acquire);
        size_t capacity = m_buffer.size();

        size_t available = (capacity + currentTail - currentHead) % capacity;
        size_t toRead = (count < available) ? count : available;

        if (toRead == 0)
            return 0;

        size_t part1 = std::min(toRead, capacity - currentHead);
        std::copy(m_buffer.begin() + currentHead,
                  m_buffer.begin() + currentHead + part1, data);

        if (part1 < toRead)
        {
            size_t part2 = toRead - part1;
            std::copy(m_buffer.begin(), m_buffer.begin() + part2, data + part1);
        }

        m_head.store((currentHead + toRead) % capacity, std::memory_order_release);
        return toRead;
    }

    size_t Available() const
    {
        size_t currentHead = m_head.load(std::memory_order_relaxed);
        size_t currentTail = m_tail.load(std::memory_order_relaxed);
        size_t capacity = m_buffer.size();
        return (capacity + currentTail - currentHead) % capacity;
    }

    size_t GetAvailableWrite() const
    {
        size_t currentHead = m_head.load(std::memory_order_relaxed);
        size_t currentTail = m_tail.load(std::memory_order_relaxed);
        size_t capacity = m_buffer.size();
        size_t used = (capacity + currentTail - currentHead) % capacity;
        return (capacity - 1) - used;
    }

    void Clear()
    {
        m_head.store(0, std::memory_order_release);
        m_tail.store(0, std::memory_order_release);
    }

private:
    std::vector<T> m_buffer;
    std::atomic<size_t> m_head;
    std::atomic<size_t> m_tail;
};

/// @brief Audio manager for libretro cores
/// @details Uses Mix_HookMusic callback with ring buffer and optional resampling
class TicoAudio
{
public:
    static constexpr int SAMPLE_RATE = 48000;
    static constexpr int CHANNELS = 2;
    // Allow a pair of core batches to arrive between mixer callbacks without
    // clipping either one. Startup only waits for the first read plus one frame.
    static constexpr size_t MAX_BUFFERED_SAMPLES = (SAMPLE_RATE * 80 / 1000) * CHANNELS;
    static constexpr size_t BUFFER_SIZE = MAX_BUFFERED_SAMPLES + CHANNELS;

    TicoAudio() : m_buffer(BUFFER_SIZE), m_resampler(nullptr), m_deviceId(0),
                  m_initialized(false), m_paused(false), m_fastForward(false), m_coreSampleRate(SAMPLE_RATE) {
#ifdef __SWITCH__
        mutexInit(&m_audioMutex);
        condvarInit(&m_audioCond);
#endif
    }

    ~TicoAudio()
    {
        Shutdown();
    }

    /// Initialize audio system
    bool Init(SDL_AudioDeviceID deviceId = 0)
    {
        if (m_initialized)
            return true;

        if (TicoConfig::USE_SDLQUEUEAUDIO)
        {
            if (deviceId == 0)
            {
                LOG_ERROR("AUDIO", "SDL_QueueAudio mode requires a valid device ID");
                return false;
            }
            m_deviceId = deviceId;
            SDL_PauseAudioDevice(m_deviceId, 0);
            LOG_AUDIO("Initialized with SDL_QueueAudio (Push)");
        }
        else
        {
            Mix_HookMusic(AudioCallback, this);
            LOG_AUDIO("Initialized with callback-based audio");
        }

        m_initialized = true;
        return true;
    }

    /// Shutdown audio system
    void Shutdown()
    {
        if (!m_initialized)
            return;

        if (TicoConfig::USE_SDLQUEUEAUDIO)
        {
            SDL_PauseAudioDevice(m_deviceId, 1);
            SDL_CloseAudioDevice(m_deviceId);
            m_deviceId = 0;
        }
        else
        {
            Mix_HookMusic(nullptr, nullptr);
        }

        if (m_resampler)
        {
            SDL_FreeAudioStream(m_resampler);
            m_resampler = nullptr;
        }

        m_coreSampleRate = SAMPLE_RATE;
        m_fastAudio=false;
        m_priming = true;
        m_buffer.Clear();
        m_initialized = false;
        LOG_AUDIO("Shutdown complete");
    }

    /// Set the core's sample rate for resampling
    void SetCoreSampleRate(double sampleRate)
    {
        if (sampleRate <= 0)
            sampleRate = SAMPLE_RATE;

        int coreSR = static_cast<int>(sampleRate);
        if (coreSR == m_coreSampleRate)
        {
            return;
        }

        Flush();
        m_coreSampleRate = coreSR;

        if (m_resampler)
        {
            SDL_FreeAudioStream(m_resampler);
            m_resampler = nullptr;
        }

        if (coreSR != SAMPLE_RATE)
        {
            // SDL2 rounds down fractional output frames per conversion. Group
            // mGBA's variable batches into whole input/output periods (~16 ms).
            const int period = coreSR / std::gcd(coreSR, SAMPLE_RATE);
            const int target = std::max(1, coreSR / 60);
            const int frames = period <= target ? target - target % period : target;
            m_inputBlock.resize(frames * CHANNELS);
            m_resampler = SDL_NewAudioStream(
                AUDIO_S16SYS, CHANNELS, coreSR,
                AUDIO_S16SYS, CHANNELS, SAMPLE_RATE);
            if (m_resampler)
            {
                LOG_AUDIO("Resampler created: %d -> %d Hz", coreSR, SAMPLE_RATE);
            } else {
                LOG_ERROR("AUDIO", "Cannot create resampler: %s", SDL_GetError());
            }
        }
    }

    /// Push a single audio sample (left, right)
    void PushSample(int16_t left, int16_t right)
    {
        const int16_t samples[CHANNELS] = {left, right};
        PushSamples(samples, 1);
    }

    size_t PushSamples(const int16_t *data, size_t frames)
    {
        if (!m_initialized || !data || !frames) return 0;
        if (m_fastForward && !m_fastAudio) return frames;

        if (m_coreSampleRate == SAMPLE_RATE) {
            WriteOutput(data, frames);
            return frames;
        }
        // The producer owns the converter. Both SDL playback paths buffer
        // stereo frames at the device rate, regardless of the core clock.
        if (!m_resampler) return 0;
        size_t consumed = 0;
        while (consumed < frames) {
            const size_t count = std::min(frames - consumed, m_inputBlock.size() / CHANNELS - m_pendingFrames);
            std::copy_n(data + consumed * CHANNELS, count * CHANNELS, m_inputBlock.data() + m_pendingFrames * CHANNELS);
            consumed += count;
            m_pendingFrames += count;
            if (m_pendingFrames * CHANNELS == m_inputBlock.size()) {
                m_pendingFrames = 0;
                if (!ConvertBlock()) return 0;
            }
        }
        return consumed;
    }

    /// Flush/clear the audio buffer
    void Flush()
    {
        m_pendingFrames = 0;
        if (!m_initialized) return;
        if (m_resampler) SDL_AudioStreamClear(m_resampler);
        if (TicoConfig::USE_SDLQUEUEAUDIO) {
            SDL_ClearQueuedAudio(m_deviceId);
        } else {
            // Unhooking takes the mixer device lock and waits for any active read.
            Mix_HookMusic(nullptr, nullptr);
            m_buffer.Clear();
            m_priming = true;
            Mix_HookMusic(AudioCallback, this);
        }
        LOG_AUDIO("Buffer flushed");
    }

    /// Pause/unpause
    void SetPaused(bool paused) { m_paused = paused; }
    bool IsPaused() const { return m_paused; }

    /// Enable/disable fast forward
    void SetFastForward(bool ff) {
        if(!ff&&m_fastAudio){m_fastAudio=false;Flush();}
        m_fastForward=ff;
    }
    void SetFastAudio(bool audible,bool changed,double sampleRate){
        if(m_fastAudio!=audible||changed)Flush();
        m_fastAudio=audible;
        SetCoreSampleRate(sampleRate);
    }
    bool IsFastForwarding() const { return m_fastForward; }
#ifdef WOPLAY_PSP
    void SetFastVolume(int percent) { m_fastVolume=std::clamp(percent,0,100); }
#endif

private:
    bool ConvertBlock()
    {
        if (SDL_AudioStreamPut(m_resampler, m_inputBlock.data(), m_inputBlock.size() * sizeof(int16_t)) < 0) return false;
        int16_t output[1024 * CHANNELS];
        int bytes;
        while ((bytes = SDL_AudioStreamGet(m_resampler, output, sizeof(output))) > 0)
            WriteOutput(output, bytes / (CHANNELS * sizeof(int16_t)));
        return bytes == 0;
    }

    void WriteOutput(const int16_t* data, size_t frames)
    {
        constexpr size_t frameBytes = CHANNELS * sizeof(int16_t);
        constexpr size_t maxFrames = MAX_BUFFERED_SAMPLES / CHANNELS;
        const size_t buffered = TicoConfig::USE_SDLQUEUEAUDIO
            ? SDL_GetQueuedAudioSize(m_deviceId) / frameBytes : m_buffer.Available() / CHANNELS;
        if (buffered >= maxFrames) return;
        const size_t count = std::min(frames, maxFrames - buffered);
#ifdef WOPLAY_PSP
        if (m_fastForward && m_fastVolume<100) {
            m_fastOutput.resize(count * CHANNELS);
            for (size_t i=0; i<m_fastOutput.size(); ++i)
                m_fastOutput[i]=static_cast<int16_t>(int(data[i])*m_fastVolume/100);
            data=m_fastOutput.data();
        }
#endif
        if (TicoConfig::USE_SDLQUEUEAUDIO)
            SDL_QueueAudio(m_deviceId, data, count * frameBytes);
        else
            m_buffer.Write(data, count * CHANNELS);
    }

    static void AudioCallback(void *userdata, uint8_t *stream, int len)
    {
        TicoAudio *self = static_cast<TicoAudio *>(userdata);
        if (!self)
        {
            memset(stream, 0, len);
            return;
        }

#ifdef __SWITCH__
        static thread_local bool s_audioThreadPinned = false;
        if (!s_audioThreadPinned)
        {
            const int preferredCore = 1;
            Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, preferredCore, 1u << preferredCore);
            if (R_SUCCEEDED(rc))
                LOG_AUDIO("Pinned audio callback thread to core %d", preferredCore);
            s_audioThreadPinned = true;
        }
#endif

        memset(stream, 0, len);

        const size_t requestedSamples = static_cast<size_t>(len) / sizeof(int16_t);
        if (self->m_priming) {
            // Leave one emulated frame of headroom after the first device read.
            const size_t startSamples = std::min(MAX_BUFFERED_SAMPLES, requestedSamples + SAMPLE_RATE / 60 * CHANNELS);
            if (self->m_buffer.Available() < startSamples) return;
            self->m_priming = false;
        }
        const size_t bytesRead = self->m_buffer.Read(reinterpret_cast<int16_t*>(stream), requestedSamples) * sizeof(int16_t);

        if (bytesRead < static_cast<size_t>(len) && !self->m_paused)
        {
            uint32_t underrunCount = self->m_underrunCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if ((underrunCount % 120) == 1)
            {
                LOG_WARN("AUDIO", "Audio underrun #%u (requested=%d bytes, provided=%zu bytes, buffered=%zu samples)",
                         underrunCount, len, bytesRead, self->m_buffer.Available());
            }
        }

#ifdef __SWITCH__
        condvarWakeAll(&self->m_audioCond);
#endif
    }

    TicoRingBuffer<int16_t> m_buffer;
    std::vector<int16_t> m_inputBlock;
    size_t m_pendingFrames = 0;
    SDL_AudioStream *m_resampler;
    SDL_AudioDeviceID m_deviceId;
    bool m_priming = true;
    bool m_initialized;
    std::atomic_bool m_paused;
    bool m_fastForward;
    bool m_fastAudio=false;
#ifdef WOPLAY_PSP
    int m_fastVolume=100;
    std::vector<int16_t> m_fastOutput;
#endif
    int m_coreSampleRate;
    std::atomic<uint32_t> m_underrunCount{0};

#ifdef __SWITCH__
    Mutex m_audioMutex;
    CondVar m_audioCond;
#endif
};

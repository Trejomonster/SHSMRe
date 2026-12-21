#include "runtime/ps2_audio.h"
#include "runtime/ps2_memory.h"
#include "ps2_host_backend.h"
#if defined(_WIN32)
#include "ps2_dualsense_rumble.h"
#endif
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" void ps2Spu2MixInto(int16_t *outStereo, unsigned int frames);
extern "C" void ps2Spu2MixIntoSplit(int16_t *outMainStereo, int16_t *outDualSenseStereo, unsigned int frames);
extern "C" void ps2Spu2MixIntoSplit3(int16_t *outMainStereo, int16_t *outPhoneStereo, int16_t *outVoiceNoteStereo, unsigned int frames);

namespace
{
    std::atomic<int> g_masterVolumeLevel{10};
    std::atomic<bool> g_audioMuted{false};
}

extern "C" void ps2AudioSetMasterVolume(int level0to10)
{
    g_masterVolumeLevel.store(std::clamp(level0to10, 0, 10), std::memory_order_relaxed);
}

extern "C" void ps2AudioSetMuted(bool muted)
{
    g_audioMuted.store(muted, std::memory_order_relaxed);
}

namespace
{
    std::vector<uint8_t> buildWavFromPcm(const int16_t *pcm, size_t sampleCount, uint32_t sampleRate)
    {
        const uint32_t dataSize = static_cast<uint32_t>(sampleCount * 2);
        const uint32_t fileSize = 36 + dataSize;
        std::vector<uint8_t> wav(8 + fileSize);

        uint8_t *p = wav.data();
        p[0] = 'R';
        p[1] = 'I';
        p[2] = 'F';
        p[3] = 'F';
        p[4] = static_cast<uint8_t>(fileSize);
        p[5] = static_cast<uint8_t>(fileSize >> 8);
        p[6] = static_cast<uint8_t>(fileSize >> 16);
        p[7] = static_cast<uint8_t>(fileSize >> 24);
        p[8] = 'W';
        p[9] = 'A';
        p[10] = 'V';
        p[11] = 'E';
        p[12] = 'f';
        p[13] = 'm';
        p[14] = 't';
        p[15] = ' ';
        p[16] = 16;
        p[17] = 0;
        p[18] = 0;
        p[19] = 0;
        p[20] = 1;
        p[21] = 0;
        p[22] = 1;
        p[23] = 0;
        p[24] = static_cast<uint8_t>(sampleRate);
        p[25] = static_cast<uint8_t>(sampleRate >> 8);
        p[26] = static_cast<uint8_t>(sampleRate >> 16);
        p[27] = static_cast<uint8_t>(sampleRate >> 24);
        const uint32_t byteRate = sampleRate * 2;
        p[28] = static_cast<uint8_t>(byteRate);
        p[29] = static_cast<uint8_t>(byteRate >> 8);
        p[30] = static_cast<uint8_t>(byteRate >> 16);
        p[31] = static_cast<uint8_t>(byteRate >> 24);
        p[32] = 2;
        p[33] = 0;
        p[34] = 16;
        p[35] = 0;
        p[36] = 'd';
        p[37] = 'a';
        p[38] = 't';
        p[39] = 'a';
        p[40] = static_cast<uint8_t>(dataSize);
        p[41] = static_cast<uint8_t>(dataSize >> 8);
        p[42] = static_cast<uint8_t>(dataSize >> 16);
        p[43] = static_cast<uint8_t>(dataSize >> 24);
        std::memcpy(p + 44, pcm, dataSize);
        return wav;
    }
}

namespace ps2_vag
{
    bool decode(const uint8_t *data, uint32_t sizeBytes,
                std::vector<int16_t> &outPcm, uint32_t &outSampleRate);
}

struct PS2AudioBackend::Impl
{
    struct TrackedSound
    {
        Sound snd;
        uint32_t sampleKey;
    };
    std::vector<TrackedSound> activeSounds;

#if !defined(PLATFORM_VITA)
    static constexpr size_t kPcmRingCapacitySamples = 48000u * 2u * 30u; // 30s stereo @ 48kHz
    std::mutex pcmMutex;
    std::vector<int16_t> pcmRing;
    size_t pcmReadPos = 0u;
    size_t pcmWritePos = 0u;
    size_t pcmCount = 0u;
    AudioStream pcmStream{};
    bool pcmStreamOpen = false;
    uint32_t pcmSampleRate = 0u;

    static std::mutex &activeMutex()
    {
        static std::mutex m;
        return m;
    }

    static Impl *&activeInstance()
    {
        static Impl *inst = nullptr;
        return inst;
    }

    static void pcmStreamCallback(void *bufferData, unsigned int frames)
    {
        int16_t *out = static_cast<int16_t *>(bufferData);
        const size_t wantedSamples = static_cast<size_t>(frames) * 2u;
        std::lock_guard<std::mutex> activeLock(activeMutex());
        Impl *impl = activeInstance();
        if (!impl)
        {
            std::memset(out, 0, wantedSamples * sizeof(int16_t));
            return;
        }
        std::lock_guard<std::mutex> lock(impl->pcmMutex);
        const size_t cap = impl->pcmRing.size();
        const size_t avail = std::min(wantedSamples, impl->pcmCount);
        for (size_t i = 0; i < avail; ++i)
        {
            out[i] = impl->pcmRing[impl->pcmReadPos];
            impl->pcmReadPos = (impl->pcmReadPos + 1u) % cap;
        }
        impl->pcmCount -= avail;
        if (avail < wantedSamples)
        {
            std::memset(out + avail, 0, (wantedSamples - avail) * sizeof(int16_t));
        }
#if defined(_WIN32)
        const bool mutedNow = g_audioMuted.load(std::memory_order_relaxed);
        const int masterLvl = g_masterVolumeLevel.load(std::memory_order_relaxed);
        const bool phoneReady = ps2_host::isDualSenseSpeakerAudioReady();
        const bool vnReady = ps2_host::isVoiceNoteSpeakerAudioReady();
        if (phoneReady || vnReady)
        {
            static thread_local std::vector<int16_t> s_dsBuf;
            static thread_local std::vector<int16_t> s_vnBuf;
            if (phoneReady) s_dsBuf.resize(wantedSamples);
            if (vnReady) s_vnBuf.resize(wantedSamples);
            ps2Spu2MixIntoSplit3(out,
                                 phoneReady ? s_dsBuf.data() : nullptr,
                                 vnReady ? s_vnBuf.data() : nullptr,
                                 frames);
            if (mutedNow)
            {
                std::memset(out, 0, wantedSamples * sizeof(int16_t));
            }
            else
            {
                if (masterLvl < 10)
                {
                    const float gain = static_cast<float>(masterLvl) * 0.1f;
                    for (size_t i = 0; i < wantedSamples; ++i)
                        out[i] = static_cast<int16_t>(static_cast<float>(out[i]) * gain);
                }
                if (phoneReady) ps2_host::pushDualSenseSpeakerStereo(s_dsBuf.data(), frames);
                if (vnReady) ps2_host::pushVoiceNoteSpeakerStereo(s_vnBuf.data(), frames);
            }
        }
        else
        {
            ps2Spu2MixInto(out, frames);
            if (mutedNow)
            {
                std::memset(out, 0, wantedSamples * sizeof(int16_t));
            }
            else if (masterLvl < 10)
            {
                const float gain = static_cast<float>(masterLvl) * 0.1f;
                for (size_t i = 0; i < wantedSamples; ++i)
                    out[i] = static_cast<int16_t>(static_cast<float>(out[i]) * gain);
            }
        }
#else
        ps2Spu2MixInto(out, frames);
#endif
    }
#endif
};

PS2AudioBackend::PS2AudioBackend() : m_impl(std::make_unique<Impl>())
{
}

PS2AudioBackend::~PS2AudioBackend()
{
    if (m_impl)
        stopAll();
}

void PS2AudioBackend::onVagTransfer(const uint8_t *rdram, uint32_t srcAddr, uint32_t sizeBytes)
{
    if (!rdram || sizeBytes < 48)
        return;

    const uint32_t physAddr = srcAddr & PS2_RAM_MASK;
    if (physAddr + sizeBytes > PS2_RAM_SIZE)
        return;

    std::vector<int16_t> pcm;
    uint32_t sampleRate = 44100;
    if (!ps2_vag::decode(rdram + physAddr, sizeBytes, pcm, sampleRate))
        return;

    std::lock_guard<std::mutex> lock(m_mutex);
    DecodedSample sample;
    sample.pcm = std::move(pcm);
    sample.sampleRate = sampleRate;
    m_sampleBank[physAddr] = std::move(sample);
    m_mostRecentSampleKey = physAddr;
}

void PS2AudioBackend::onVagTransferFromBuffer(const uint8_t *data, uint32_t sizeBytes, uint32_t keyAddr)
{
    if (!data || sizeBytes < 48)
        return;

    std::vector<int16_t> pcm;
    uint32_t sampleRate = 44100;
    if (!ps2_vag::decode(data, sizeBytes, pcm, sampleRate))
        return;

    const uint32_t physAddr = keyAddr & PS2_RAM_MASK;
    std::lock_guard<std::mutex> lock(m_mutex);
    DecodedSample sample;
    sample.pcm = std::move(pcm);
    sample.sampleRate = sampleRate;
    m_sampleBank[physAddr] = sample;
    m_mostRecentSampleKey = physAddr;
    m_loadOrderSamples.push_back(std::move(sample));
    m_loadOrderSampleKeys.push_back(physAddr);
    constexpr size_t kMaxLoadOrderSamples = 32;
    if (m_loadOrderSamples.size() > kMaxLoadOrderSamples)
    {
        m_loadOrderSamples.erase(m_loadOrderSamples.begin());
        m_loadOrderSampleKeys.erase(m_loadOrderSampleKeys.begin());
    }
}

namespace
{
    constexpr uint32_t LIBSD_CMD_SET_VOICE = 0x8010u;
}

void PS2AudioBackend::onSoundCommand(uint32_t sid, uint32_t rpcNum,
                                     const uint8_t *sendBuf, uint32_t sendSize,
                                     uint8_t *recvBuf, uint32_t recvSize)
{
    if (sid != 0x80000701u)
        return;

    if ((rpcNum == LIBSD_CMD_SET_VOICE || (rpcNum & 0xFF00u) == 0x8100u) &&
        sendBuf && sendSize >= 20)
    {
        uint32_t sampleAddr = 0;
        uint32_t voiceIndex = 0xFFFFFFFFu;
        for (int vo = 4; vo >= 0 && voiceIndex == 0xFFFFFFFFu; vo -= 4)
        {
            if (vo < static_cast<int>(sendSize))
            {
                uint32_t v = 0;
                std::memcpy(&v, sendBuf + vo, sizeof(v));
                if (v < 24u)
                    voiceIndex = v;
            }
        }

        constexpr uint32_t kMinPlausibleAddr = 0x1000u;
        for (int off = 12; off <= 24 && sampleAddr == 0; off += 4)
        {
            if (sendSize >= static_cast<uint32_t>(off + 4))
            {
                uint32_t cand = 0;
                std::memcpy(&cand, sendBuf + off, sizeof(cand));
                if (cand >= kMinPlausibleAddr && (cand <= PS2_RAM_MASK || (cand & ~PS2_RAM_MASK) == 0))
                    sampleAddr = cand;
            }
        }
        if (sampleAddr == 0)
            sampleAddr = m_mostRecentSampleKey;

        float pitch = 1.0f;
        if (sendSize >= 12)
        {
            uint16_t pitchHalf = 0;
            std::memcpy(&pitchHalf, sendBuf + 8, sizeof(pitchHalf));
            if (pitchHalf != 0)
                pitch = 4096.0f / static_cast<float>(pitchHalf);
        }
        play(sampleAddr, pitch, 1.0f, voiceIndex);
    }
}

void PS2AudioBackend::play(uint32_t sampleAddr, float pitch, float volume, uint32_t voiceIndex)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    DecodedSample *sampleToPlay = nullptr;
    uint32_t sampleKey = 0;

    auto it = m_sampleBank.find(sampleAddr & PS2_RAM_MASK);
    if (it != m_sampleBank.end())
    {
        sampleToPlay = &it->second;
        sampleKey = it->first;
    }
    else if (voiceIndex != 0xFFFFFFFFu &&
             voiceIndex < m_loadOrderSamples.size() &&
             voiceIndex < m_loadOrderSampleKeys.size())
    {
        sampleToPlay = &m_loadOrderSamples[voiceIndex];
        sampleKey = m_loadOrderSampleKeys[voiceIndex];
    }
    else
    {
        it = m_sampleBank.find(m_mostRecentSampleKey);
        if (it == m_sampleBank.end())
            return;
        sampleToPlay = &it->second;
        sampleKey = it->first;
    }
    if (!sampleToPlay || sampleToPlay->pcm.empty())
        return;

    const bool isBgm = (sampleToPlay->pcm.size() > static_cast<size_t>(sampleToPlay->sampleRate * 5));
    playDecodedSample(sampleKey, *sampleToPlay, pitch, volume, isBgm);
}

void PS2AudioBackend::pruneFinishedSounds()
{
#if defined(PLATFORM_VITA)
    return;
#else
    auto &sounds = m_impl->activeSounds;
    auto it = sounds.begin();
    while (it != sounds.end())
    {
        if (!IsSoundPlaying(it->snd))
        {
            UnloadSound(it->snd);
            it = sounds.erase(it);
        }
        else
        {
            ++it;
        }
    }
#endif
}

void PS2AudioBackend::playDecodedSample(uint32_t sampleKey, DecodedSample &sample, float pitch, float volume,
                                        bool isBgm)
{
#if defined(PLATFORM_VITA)
    (void)sampleKey;
    (void)sample;
    (void)pitch;
    (void)volume;
    (void)isBgm;
    return;
#else
    if (!m_audioReady || sample.pcm.empty())
        return;

    pruneFinishedSounds();

    for (const auto &t : m_impl->activeSounds)
    {
        if (t.sampleKey == sampleKey && IsSoundPlaying(t.snd))
            return;
    }

    auto &sounds = m_impl->activeSounds;
    if (isBgm)
    {
        for (auto it = sounds.begin(); it != sounds.end();)
        {
            if (IsSoundPlaying(it->snd))
            {
                StopSound(it->snd);
                UnloadSound(it->snd);
                it = sounds.erase(it);
            }
            else
                ++it;
        }
    }

    constexpr int kMaxConcurrentSounds = 4;
    while (static_cast<int>(sounds.size()) >= kMaxConcurrentSounds)
    {
        StopSound(sounds.front().snd);
        UnloadSound(sounds.front().snd);
        sounds.erase(sounds.begin());
    }

    std::vector<uint8_t> wav = buildWavFromPcm(sample.pcm.data(), sample.pcm.size(), sample.sampleRate);
    Wave wave = LoadWaveFromMemory(".wav", wav.data(), static_cast<int>(wav.size()));
    if (wave.frameCount <= 0)
        return;
    Sound snd = LoadSoundFromWave(wave);
    UnloadWave(wave);
    SetSoundPitch(snd, pitch);
    SetSoundVolume(snd, volume);
    m_impl->activeSounds.push_back({snd, sampleKey});
    PlaySound(snd);
#endif
}

void PS2AudioBackend::stop(uint32_t voiceId)
{
    (void)voiceId;
}

void PS2AudioBackend::stopAll()
{
    std::lock_guard<std::mutex> lock(m_mutex);
#if defined(PLATFORM_VITA)
    return;
#else
    for (auto &t : m_impl->activeSounds)
    {
        StopSound(t.snd);
        UnloadSound(t.snd);
    }
    m_impl->activeSounds.clear();

    if (m_impl->pcmStreamOpen)
    {
        {
            std::lock_guard<std::mutex> activeLock(Impl::activeMutex());
            if (Impl::activeInstance() == m_impl.get())
                Impl::activeInstance() = nullptr;
        }
        StopAudioStream(m_impl->pcmStream);
        UnloadAudioStream(m_impl->pcmStream);
        m_impl->pcmStreamOpen = false;
        m_impl->pcmSampleRate = 0u;
    }
    {
        std::lock_guard<std::mutex> pcmLock(m_impl->pcmMutex);
        m_impl->pcmReadPos = 0u;
        m_impl->pcmWritePos = 0u;
        m_impl->pcmCount = 0u;
    }
#endif
}

void PS2AudioBackend::pushPcmStereo(const int16_t *interleavedSamples, size_t frameCount, uint32_t sampleRate)
{
#if defined(PLATFORM_VITA)
    (void)interleavedSamples;
    (void)frameCount;
    (void)sampleRate;
    return;
#else
    if (!m_audioReady || !interleavedSamples || frameCount == 0u || sampleRate == 0u)
        return;

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_impl->pcmStreamOpen || m_impl->pcmSampleRate != sampleRate)
    {
        if (m_impl->pcmStreamOpen)
        {
            {
                std::lock_guard<std::mutex> activeLock(Impl::activeMutex());
                if (Impl::activeInstance() == m_impl.get())
                    Impl::activeInstance() = nullptr;
            }
            StopAudioStream(m_impl->pcmStream);
            UnloadAudioStream(m_impl->pcmStream);
            m_impl->pcmStreamOpen = false;
        }
        {
            std::lock_guard<std::mutex> pcmLock(m_impl->pcmMutex);
            if (m_impl->pcmRing.size() != Impl::kPcmRingCapacitySamples)
                m_impl->pcmRing.assign(Impl::kPcmRingCapacitySamples, 0);
            m_impl->pcmReadPos = 0u;
            m_impl->pcmWritePos = 0u;
            m_impl->pcmCount = 0u;
        }
        m_impl->pcmStream = LoadAudioStream(sampleRate, 16, 2);
        if (IsAudioStreamValid(m_impl->pcmStream))
        {
            {
                std::lock_guard<std::mutex> activeLock(Impl::activeMutex());
                Impl::activeInstance() = m_impl.get();
            }
            SetAudioStreamCallback(m_impl->pcmStream, Impl::pcmStreamCallback);
            PlayAudioStream(m_impl->pcmStream);
            m_impl->pcmStreamOpen = true;
            m_impl->pcmSampleRate = sampleRate;
            std::printf("[AUDIO] PCM stream opened: %u Hz 16-bit stereo\n", sampleRate);
#if defined(_WIN32)
            ps2_host::initDualSenseSpeakerAudio();
            ps2_host::initVoiceNoteSpeakerAudio();
#endif
        }
        else
        {
            return;
        }
    }

    const size_t totalSamples = frameCount * 2u;
    std::lock_guard<std::mutex> pcmLock(m_impl->pcmMutex);
    const size_t cap = m_impl->pcmRing.size();
    if (cap == 0u)
        return;
    for (size_t i = 0; i < totalSamples; ++i)
    {
        if (m_impl->pcmCount == cap)
        {
            // Drop oldest sample if ring buffer overflows.
            m_impl->pcmReadPos = (m_impl->pcmReadPos + 1u) % cap;
            --m_impl->pcmCount;
        }
        m_impl->pcmRing[m_impl->pcmWritePos] = interleavedSamples[i];
        m_impl->pcmWritePos = (m_impl->pcmWritePos + 1u) % cap;
        ++m_impl->pcmCount;
    }
#endif
}

void PS2AudioBackend::resetPcmStream()
{
#if defined(PLATFORM_VITA)
    return;
#else
    if (!m_impl)
        return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto &t : m_impl->activeSounds)
        {
            StopSound(t.snd);
            UnloadSound(t.snd);
        }
        m_impl->activeSounds.clear();
    }
    std::lock_guard<std::mutex> pcmLock(m_impl->pcmMutex);
    m_impl->pcmReadPos = 0u;
    m_impl->pcmWritePos = 0u;
    m_impl->pcmCount = 0u;
#endif
}

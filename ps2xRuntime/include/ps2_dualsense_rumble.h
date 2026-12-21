#pragma once

#include <cstdint>
#include <string>
#include <vector>

#if defined(_WIN32)
namespace ps2_host
{
    void applySonyHidRumble(int port, float leftMotor, float rightMotor);
    void setDualSenseLightbarEnabled(bool enabled);
    void setDualSenseLightbarColor(uint8_t r, uint8_t g, uint8_t b);
    bool setDualSenseSpeakerEnabled(bool enabled, uint8_t speakerVol = 0x64u, uint8_t preampGain = 0u);
    std::vector<std::string> listAudioOutputDevicesUtf8();
    std::string getDefaultWindowsAudioDeviceNameUtf8();
    bool isDualSenseAudioConnected();
    void setPhoneAudioOutputDevice(const std::string &deviceNameUtf8);
    void setPhoneCallVolumeLevel(int level0to10);
    void setVoiceNoteAudioOutputDevice(const std::string &deviceNameUtf8);
    void setVoiceNoteVolumeLevel(int level0to10);
    bool initDualSenseSpeakerAudio();
    bool isDualSenseSpeakerAudioReady();
    void pushDualSenseSpeakerStereo(const int16_t *stereo48k, unsigned int frames);
    void shutdownDualSenseSpeakerAudio();
    bool initVoiceNoteSpeakerAudio();
    bool isVoiceNoteSpeakerAudioReady();
    void pushVoiceNoteSpeakerStereo(const int16_t *stereo48k, unsigned int frames);
    void shutdownVoiceNoteSpeakerAudio();
    struct HostSysPerfSample
    {
        float cpuPercent = 0.0f;
        uint32_t ramMb = 0u;
    };
    void sampleProcessPerf(HostSysPerfSample &out);
    void shutdownSonyHidRumble();
}
#endif

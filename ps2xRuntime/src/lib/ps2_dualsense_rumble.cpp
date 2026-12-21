#if defined(_WIN32)

#include "ps2_dualsense_rumble.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propsys.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" void ps2Spu2SetDualSenseVolume(float gain);
extern "C" void ps2Spu2SetVoiceNoteVolume(float gain);

namespace ps2_host
{
    namespace
    {
        constexpr uint16_t kSonyVid = 0x054Cu;
        constexpr uint16_t kPidDualSense = 0x0CE6u;
        constexpr uint16_t kPidDualSenseEdge = 0x0DF2u;
        constexpr uint16_t kPidDs4V1 = 0x05C4u;
        constexpr uint16_t kPidDs4V2 = 0x09CCu;
        constexpr uint16_t kPidDs4Dongle = 0x0BA0u;

        enum class SonyPadKind : uint8_t
        {
            Unknown = 0,
            DualSense,
            DualShock4
        };

        struct SonyHidDevice
        {
            HANDLE handle = INVALID_HANDLE_VALUE;
            std::wstring path;
            SonyPadKind kind = SonyPadKind::Unknown;
            uint16_t pid = 0u;
            USHORT outReportLen = 0u;
            bool isBluetooth = false;
            uint8_t btSeq = 0u;
            uint8_t lastLeft = 0u;
            uint8_t lastRight = 0u;
            std::chrono::steady_clock::time_point lastSend{};
        };

        std::mutex g_hidMutex;
        std::vector<SonyHidDevice> g_devices;
        std::chrono::steady_clock::time_point g_lastEnumAttempt{};
        bool g_exitRegistered = false;
        bool g_dsSpeakerEnabled = false;
        uint8_t g_dsSpeakerVol = 0x64u;
        uint8_t g_dsSpeakerPreamp = 0u;
        bool g_dsLightbarEnabled = true;
        uint8_t g_dsLedR = 16u;
        uint8_t g_dsLedG = 48u;
        uint8_t g_dsLedB = 96u;
        std::chrono::steady_clock::time_point g_lastLedSend{};

        uint32_t crc32WithSeed(uint8_t seedByte, const uint8_t *data, size_t len)
        {
            auto step = [](uint32_t crc, uint8_t byte) -> uint32_t {
                crc ^= byte;
                for (int i = 0; i < 8; ++i)
                    crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
                return crc;
            };
            uint32_t crc = 0xFFFFFFFFu;
            crc = step(crc, seedByte);
            for (size_t i = 0; i < len; ++i)
                crc = step(crc, data[i]);
            return ~crc;
        }

        SonyPadKind classifySonyPid(uint16_t pid)
        {
            if (pid == kPidDualSense || pid == kPidDualSenseEdge)
                return SonyPadKind::DualSense;
            if (pid == kPidDs4V1 || pid == kPidDs4V2 || pid == kPidDs4Dongle)
                return SonyPadKind::DualShock4;
            return SonyPadKind::Unknown;
        }

        void closeAllDevicesLocked()
        {
            for (auto &d : g_devices)
            {
                if (d.handle != INVALID_HANDLE_VALUE)
                {
                    CloseHandle(d.handle);
                    d.handle = INVALID_HANDLE_VALUE;
                }
            }
            g_devices.clear();
        }

        void enumerateDevicesLocked()
        {
            closeAllDevicesLocked();

            GUID hidGuid{};
            HidD_GetHidGuid(&hidGuid);

            HDEVINFO devInfo = SetupDiGetClassDevsW(&hidGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
            if (devInfo == INVALID_HANDLE_VALUE)
                return;

            SP_DEVICE_INTERFACE_DATA ifData{};
            ifData.cbSize = sizeof(SP_DEVICE_INTERFACE_DATA);

            for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(devInfo, nullptr, &hidGuid, idx, &ifData); ++idx)
            {
                DWORD reqSize = 0;
                SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, nullptr, 0, &reqSize, nullptr);
                if (reqSize == 0)
                    continue;

                std::vector<uint8_t> detailBuf(reqSize, 0u);
                auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(detailBuf.data());
                detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
                if (!SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, detail, reqSize, nullptr, nullptr))
                    continue;

                HANDLE h = CreateFileW(detail->DevicePath,
                                       GENERIC_READ | GENERIC_WRITE,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       nullptr, OPEN_EXISTING, 0, nullptr);
                if (h == INVALID_HANDLE_VALUE)
                {
                    h = CreateFileW(detail->DevicePath,
                                    GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, 0, nullptr);
                }
                if (h == INVALID_HANDLE_VALUE)
                    continue;

                HIDD_ATTRIBUTES attrs{};
                attrs.Size = sizeof(HIDD_ATTRIBUTES);
                if (!HidD_GetAttributes(h, &attrs) || attrs.VendorID != kSonyVid)
                {
                    CloseHandle(h);
                    continue;
                }
                const SonyPadKind kind = classifySonyPid(attrs.ProductID);
                if (kind == SonyPadKind::Unknown)
                {
                    CloseHandle(h);
                    continue;
                }

                PHIDP_PREPARSED_DATA preparsed = nullptr;
                HIDP_CAPS caps{};
                if (!HidD_GetPreparsedData(h, &preparsed))
                {
                    CloseHandle(h);
                    continue;
                }
                const NTSTATUS capStatus = HidP_GetCaps(preparsed, &caps);
                HidD_FreePreparsedData(preparsed);

                if (capStatus != HIDP_STATUS_SUCCESS ||
                    caps.UsagePage != 0x01u ||
                    (caps.Usage != 0x05u && caps.Usage != 0x04u) ||
                    caps.OutputReportByteLength < 32u)
                {
                    CloseHandle(h);
                    continue;
                }

                SonyHidDevice dev{};
                dev.handle = h;
                dev.path = detail->DevicePath;
                dev.kind = kind;
                dev.pid = attrs.ProductID;
                dev.outReportLen = caps.OutputReportByteLength;
                dev.isBluetooth = (caps.OutputReportByteLength >= 78u);

                if (dev.kind == SonyPadKind::DualSense && dev.isBluetooth)
                {
                    // Reading Feature Report 0x05 triggers full DualSense Bluetooth 0x31 report mode
                    uint8_t feat05[41]{};
                    feat05[0] = 0x05u;
                    HidD_GetFeature(dev.handle, feat05, sizeof(feat05));
                }

                std::printf("[PAD:HID] Connected Sony %s (PID=0x%04X, %s, outReport=%uB)\n",
                            (kind == SonyPadKind::DualSense) ? "DualSense" : "DualShock4",
                            static_cast<unsigned>(dev.pid),
                            dev.isBluetooth ? "Bluetooth" : "USB",
                            static_cast<unsigned>(dev.outReportLen));
                g_devices.push_back(std::move(dev));
            }

            SetupDiDestroyDeviceInfoList(devInfo);
        }

        bool sendRumblePacket(SonyHidDevice &dev, uint8_t leftMotor, uint8_t rightMotor)
        {
            if (dev.handle == INVALID_HANDLE_VALUE || dev.outReportLen < 32u)
                return false;

            std::vector<uint8_t> report(dev.outReportLen, 0u);
            if (dev.kind == SonyPadKind::DualSense)
            {
                if (!dev.isBluetooth)
                {
                    report[0] = 0x02u; // USB output report
                    report[1] = 0x03u; // COMPATIBLE_VIBRATION | HAPTICS_SELECT
                    report[2] = 0x00u;
                    report[3] = rightMotor;
                    report[4] = leftMotor;
                    if (g_dsSpeakerEnabled && report.size() >= 48u)
                    {
                        // Enable DualSense internal mono speaker & route USB L/R audio to it
                        report[1] |= 0x20u | 0x80u; // SPEAKER_VOLUME_ENABLE | AUDIO_CONTROL_ENABLE
                        report[6] = g_dsSpeakerVol; // speaker_volume (0x3D..0x64 = 0..100%, up to 0x7F)
                        report[8] = 0x30u;          // audio_control: path=3 (internal speaker only)
                        if (g_dsSpeakerPreamp > 0u)
                        {
                            report[2] |= 0x80u; // AUDIO_CONTROL2_ENABLE
                            // bits 0..2 = speaker_comp_pre_gain (0..7)
                            report[38] = static_cast<uint8_t>(g_dsSpeakerPreamp & 0x07u);
                        }
                    }
                    if (g_dsLightbarEnabled && report.size() >= 48u)
                    {
                        report[2] |= 0x04u; // ALLOW_LED_COLOR
                        report[45] = g_dsLedR;
                        report[46] = g_dsLedG;
                        report[47] = g_dsLedB;
                    }
                }
                else
                {
                    if (report.size() < 78u)
                        report.resize(78u, 0u);
                    report[0] = 0x31u; // BT output report
                    report[1] = static_cast<uint8_t>(((dev.btSeq++) & 0x0Fu) << 4u);
                    report[2] = 0x10u; // DS_OUTPUT_TAG
                    report[3] = 0x03u; // COMPATIBLE_VIBRATION | HAPTICS_SELECT
                    report[4] = 0x00u;
                    report[5] = rightMotor;
                    report[6] = leftMotor;
                    const uint32_t crc = crc32WithSeed(0xA2u, report.data(), 74u);
                    report[74] = static_cast<uint8_t>(crc & 0xFFu);
                    report[75] = static_cast<uint8_t>((crc >> 8u) & 0xFFu);
                    report[76] = static_cast<uint8_t>((crc >> 16u) & 0xFFu);
                    report[77] = static_cast<uint8_t>((crc >> 24u) & 0xFFu);
                }
            }
            else // DualShock4
            {
                if (!dev.isBluetooth)
                {
                    report[0] = 0x05u;
                    report[1] = 0x01u;
                    report[4] = rightMotor;
                    report[5] = leftMotor;
                }
                else
                {
                    if (report.size() < 78u)
                        report.resize(78u, 0u);
                    report[0] = 0x11u;
                    report[1] = 0xC0u;
                    report[2] = 0x00u;
                    report[3] = 0x01u;
                    report[6] = rightMotor;
                    report[7] = leftMotor;
                    const uint32_t crc = crc32WithSeed(0xA2u, report.data(), 74u);
                    report[74] = static_cast<uint8_t>(crc & 0xFFu);
                    report[75] = static_cast<uint8_t>((crc >> 8u) & 0xFFu);
                    report[76] = static_cast<uint8_t>((crc >> 16u) & 0xFFu);
                    report[77] = static_cast<uint8_t>((crc >> 24u) & 0xFFu);
                }
            }

            DWORD written = 0;
            BOOL ok = WriteFile(dev.handle, report.data(), static_cast<DWORD>(report.size()), &written, nullptr);
            if (!ok)
                return false;

            dev.lastLeft = leftMotor;
            dev.lastRight = rightMotor;
            dev.lastSend = std::chrono::steady_clock::now();
            return true;
        }
    } // namespace

    void applySonyHidRumble(int port, float leftMotor, float rightMotor)
    {
        if (port < 0 || port > 1)
            return;

        leftMotor = std::clamp(leftMotor, 0.0f, 1.0f);
        rightMotor = std::clamp(rightMotor, 0.0f, 1.0f);
        const uint8_t leftByte = static_cast<uint8_t>(std::lround(leftMotor * 255.0f));
        const uint8_t rightByte = static_cast<uint8_t>(std::lround(rightMotor * 255.0f));

        std::lock_guard<std::mutex> lock(g_hidMutex);
        if (!g_exitRegistered)
        {
            g_exitRegistered = true;
            std::atexit(shutdownSonyHidRumble);
        }

        const auto now = std::chrono::steady_clock::now();
        if (g_devices.empty())
        {
            if (g_lastEnumAttempt.time_since_epoch().count() == 0 ||
                (now - g_lastEnumAttempt) >= std::chrono::seconds(2))
            {
                g_lastEnumAttempt = now;
                enumerateDevicesLocked();
            }
        }
        if (g_devices.empty())
            return;

        size_t idx = static_cast<size_t>(port);
        if (idx >= g_devices.size())
        {
            if (port == 0)
                idx = 0;
            else
                return;
        }

        SonyHidDevice &dev = g_devices[idx];
        const bool changed = (dev.lastLeft != leftByte || dev.lastRight != rightByte);
        const bool keepAliveDue = ((leftByte > 0u || rightByte > 0u) &&
                                   (now - dev.lastSend) >= std::chrono::milliseconds(100));
        if (!changed && !keepAliveDue)
            return;

        if (!sendRumblePacket(dev, leftByte, rightByte))
        {
            // Device likely unplugged or switched transport; re-enumerate next cycle
            closeAllDevicesLocked();
            g_lastEnumAttempt = std::chrono::steady_clock::time_point{};
        }
    }

    void setDualSenseLightbarEnabled(bool enabled)
    {
        std::lock_guard<std::mutex> lock(g_hidMutex);
        if (g_dsLightbarEnabled == enabled)
            return;
        g_dsLightbarEnabled = enabled;
        if (!enabled)
        {
            g_dsLedR = 0u;
            g_dsLedG = 0u;
            g_dsLedB = 40u;
        }
        for (auto &d : g_devices)
        {
            if (d.kind == SonyPadKind::DualSense && !d.isBluetooth && d.handle != INVALID_HANDLE_VALUE)
            {
                sendRumblePacket(d, d.lastLeft, d.lastRight);
            }
        }
    }

    void setDualSenseLightbarColor(uint8_t r, uint8_t g, uint8_t b)
    {
        std::lock_guard<std::mutex> lock(g_hidMutex);
        if (!g_dsLightbarEnabled)
            return;
        const int dr = std::abs(static_cast<int>(r) - static_cast<int>(g_dsLedR));
        const int dg = std::abs(static_cast<int>(g) - static_cast<int>(g_dsLedG));
        const int db = std::abs(static_cast<int>(b) - static_cast<int>(g_dsLedB));
        if (dr < 4 && dg < 4 && db < 4)
            return;
        const auto now = std::chrono::steady_clock::now();
        if (g_lastLedSend.time_since_epoch().count() != 0 &&
            (now - g_lastLedSend) < std::chrono::milliseconds(50))
            return;
        g_dsLedR = r;
        g_dsLedG = g;
        g_dsLedB = b;
        g_lastLedSend = now;
        if (g_devices.empty())
        {
            if (g_lastEnumAttempt.time_since_epoch().count() == 0 ||
                (now - g_lastEnumAttempt) >= std::chrono::seconds(3))
            {
                g_lastEnumAttempt = now;
                enumerateDevicesLocked();
            }
        }
        for (auto &d : g_devices)
        {
            if (d.kind == SonyPadKind::DualSense && !d.isBluetooth && d.handle != INVALID_HANDLE_VALUE)
            {
                sendRumblePacket(d, d.lastLeft, d.lastRight);
            }
        }
    }

    bool setDualSenseSpeakerEnabled(bool enabled, uint8_t speakerVol, uint8_t preampGain)
    {
        std::lock_guard<std::mutex> lock(g_hidMutex);
        if (!g_exitRegistered)
        {
            g_exitRegistered = true;
            std::atexit(shutdownSonyHidRumble);
        }
        g_dsSpeakerEnabled = enabled;
        g_dsSpeakerVol = speakerVol;
        g_dsSpeakerPreamp = preampGain;

        if (g_devices.empty())
        {
            g_lastEnumAttempt = std::chrono::steady_clock::now();
            enumerateDevicesLocked();
        }
        bool anyUsbDs = false;
        for (auto &d : g_devices)
        {
            if (d.kind == SonyPadKind::DualSense && !d.isBluetooth && d.handle != INVALID_HANDLE_VALUE)
            {
                if (enabled)
                {
                    if (sendRumblePacket(d, d.lastLeft, d.lastRight))
                        anyUsbDs = true;
                }
                else
                {
                    std::vector<uint8_t> report(std::max<size_t>(d.outReportLen, 48u), 0u);
                    report[0] = 0x02u;
                    report[1] = 0x03u | 0x20u | 0x80u;
                    report[3] = d.lastRight;
                    report[4] = d.lastLeft;
                    report[6] = 0x00u;
                    report[8] = 0x00u;
                    DWORD written = 0;
                    WriteFile(d.handle, report.data(), static_cast<DWORD>(report.size()), &written, nullptr);
                    anyUsbDs = true;
                }
            }
        }
        return anyUsbDs;
    }

    namespace
    {
        struct AuxWasapiState
        {
            std::atomic<bool> ready{false};
            std::atomic<bool> stopFlag{false};
            std::atomic<bool> usingDualSenseHw{false};
            std::atomic<int> volLevel{5};
            std::thread worker;
            std::mutex ringMutex;
            std::vector<int16_t> ring; // interleaved stereo 48kHz
            size_t readPos = 0u;
            size_t writePos = 0u;
            size_t count = 0u;
            static constexpr size_t kRingCapSamples = 48000u * 2u * 2u; // 2 seconds stereo
            std::string selectedDeviceUtf8; // "" or "AUTO" = auto DualSense, "MAIN" = main speakers, else device name
        };

        // 0 = Phone Calls, 1 = Voice Notes / Recorder
        AuxWasapiState g_auxAudio[2];
        std::mutex g_auxAudioCtrlMutex[2];

        std::string dsWideToUtf8(const std::wstring &w)
        {
            if (w.empty())
                return {};
            const int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
            if (len <= 0)
                return {};
            std::string out(static_cast<size_t>(len), '\0');
            WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
            return out;
        }

        std::wstring dsUtf8ToWide(const std::string &s)
        {
            if (s.empty())
                return {};
            const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
            if (len <= 0)
                return {};
            std::wstring out(static_cast<size_t>(len), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
            return out;
        }

        bool wstringContainsIgnoreCase(const std::wstring &haystack, const wchar_t *needle)
        {
            if (!needle || !*needle)
                return false;
            std::wstring h = haystack;
            std::wstring n(needle);
            for (wchar_t &c : h) c = static_cast<wchar_t>(std::towlower(c));
            for (wchar_t &c : n) c = static_cast<wchar_t>(std::towlower(c));
            return h.find(n) != std::wstring::npos;
        }

        bool wstringEqualsIgnoreCase(const std::wstring &a, const std::wstring &b)
        {
            if (a.size() != b.size())
                return false;
            for (size_t i = 0; i < a.size(); ++i)
            {
                if (std::towlower(a[i]) != std::towlower(b[i]))
                    return false;
            }
            return true;
        }

        bool isDualSenseEndpointName(const std::wstring &name)
        {
            return wstringContainsIgnoreCase(name, L"DualSense") ||
                   wstringContainsIgnoreCase(name, L"Wireless Controller");
        }

        void syncDualSenseHwSpeakerVolume()
        {
            // Level 5 = previous max (3.70x + full DualSense DAC), levels 6..10 = 5 extra boost tiers
            static constexpr float kSpu2Gains[11] = {
                0.00f, 0.75f, 1.40f, 2.15f, 2.90f,
                3.70f, // level 5 = baseline
                4.80f, 6.20f, 8.00f, 10.50f, 14.00f
            };
            static constexpr uint8_t kDsVols[11] = {
                0x00u, 0x52u, 0x5Cu, 0x64u, 0x70u,
                0x7Fu, // level 5 = max DAC
                0x7Fu, 0x7Fu, 0x7Fu, 0x7Fu, 0x7Fu
            };
            static constexpr uint8_t kDsPreamps[11] = {
                0u, 0u, 0u, 1u, 2u,
                3u, // level 5 = baseline preamp
                4u, 5u, 6u, 7u, 7u
            };

            const int pLvl = std::clamp(g_auxAudio[0].volLevel.load(std::memory_order_relaxed), 0, 10);
            const int vLvl = std::clamp(g_auxAudio[1].volLevel.load(std::memory_order_relaxed), 0, 10);
            ps2Spu2SetDualSenseVolume(kSpu2Gains[pLvl]);
            ps2Spu2SetVoiceNoteVolume(kSpu2Gains[vLvl]);

            const bool pDs = g_auxAudio[0].usingDualSenseHw.load(std::memory_order_acquire);
            const bool vDs = g_auxAudio[1].usingDualSenseHw.load(std::memory_order_acquire);
            if (!pDs && !vDs)
            {
                if (g_dsSpeakerEnabled)
                    setDualSenseSpeakerEnabled(false, 0x00u, 0u);
                return;
            }
            int effLvl = 0;
            if (pDs && vDs) effLvl = std::max(pLvl, vLvl);
            else if (pDs) effLvl = pLvl;
            else effLvl = vLvl;
            setDualSenseSpeakerEnabled(effLvl > 0, kDsVols[effLvl], kDsPreamps[effLvl]);
        }

        IMMDevice *findPhoneAudioEndpoint(IMMDeviceEnumerator *enumerator, const std::string &targetUtf8, std::wstring &outName)
        {
            if (targetUtf8 == "MAIN")
                return nullptr;

            IMMDeviceCollection *coll = nullptr;
            if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &coll)) || !coll)
                return nullptr;

            const bool autoDualSense = targetUtf8.empty() || targetUtf8 == "AUTO";
            const std::wstring targetW = autoDualSense ? L"" : dsUtf8ToWide(targetUtf8);

            UINT count = 0;
            coll->GetCount(&count);
            IMMDevice *found = nullptr;
            for (UINT i = 0; i < count; ++i)
            {
                IMMDevice *dev = nullptr;
                if (FAILED(coll->Item(i, &dev)) || !dev)
                    continue;
                IPropertyStore *props = nullptr;
                if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props)
                {
                    PROPVARIANT varName;
                    PropVariantInit(&varName);
                    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &varName)) &&
                        varName.vt == VT_LPWSTR && varName.pwszVal)
                    {
                        std::wstring name(varName.pwszVal);
                        const bool match = autoDualSense
                                               ? isDualSenseEndpointName(name)
                                               : (wstringEqualsIgnoreCase(name, targetW) || wstringContainsIgnoreCase(name, targetW.c_str()));
                        if (match)
                        {
                            outName = name;
                            found = dev;
                            PropVariantClear(&varName);
                            props->Release();
                            break;
                        }
                    }
                    PropVariantClear(&varName);
                    props->Release();
                }
                dev->Release();
            }
            coll->Release();
            return found;
        }

        void auxWasapiThreadMain(int busIdx, std::string targetDeviceUtf8)
        {
            AuxWasapiState &st = g_auxAudio[busIdx];
            const char *tag = (busIdx == 0) ? "PHONE:AUDIO" : "VOICENOTE:AUDIO";
            const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            IMMDeviceEnumerator *enumerator = nullptr;
            IMMDevice *device = nullptr;
            IAudioClient *audioClient = nullptr;
            IAudioRenderClient *renderClient = nullptr;
            WAVEFORMATEX *mixFmt = nullptr;
            bool isDsHw = false;

            auto cleanup = [&]()
            {
                st.ready.store(false, std::memory_order_release);
                st.usingDualSenseHw.store(false, std::memory_order_release);
                if (isDsHw)
                    syncDualSenseHwSpeakerVolume();
                if (audioClient)
                {
                    audioClient->Stop();
                    audioClient->Release();
                }
                if (renderClient) renderClient->Release();
                if (mixFmt) CoTaskMemFree(mixFmt);
                if (device) device->Release();
                if (enumerator) enumerator->Release();
                if (SUCCEEDED(hrCom)) CoUninitialize();
            };

            if (targetDeviceUtf8 == "MAIN")
            {
                cleanup();
                return;
            }

            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                        __uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(&enumerator))) || !enumerator)
            {
                cleanup();
                return;
            }

            std::wstring devName;
            device = findPhoneAudioEndpoint(enumerator, targetDeviceUtf8, devName);
            if (!device)
            {
                cleanup();
                return;
            }

            isDsHw = isDualSenseEndpointName(devName);
            if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void **>(&audioClient))) || !audioClient)
            {
                cleanup();
                return;
            }

            if (FAILED(audioClient->GetMixFormat(&mixFmt)) || !mixFmt)
            {
                cleanup();
                return;
            }

            const REFERENCE_TIME bufDuration = 500000; // 50 ms
            if (FAILED(audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, bufDuration, 0, mixFmt, nullptr)))
            {
                cleanup();
                return;
            }

            UINT32 bufferFrames = 0;
            if (FAILED(audioClient->GetBufferSize(&bufferFrames)) || bufferFrames == 0)
            {
                cleanup();
                return;
            }

            if (FAILED(audioClient->GetService(__uuidof(IAudioRenderClient),
                                               reinterpret_cast<void **>(&renderClient))) || !renderClient)
            {
                cleanup();
                return;
            }

            bool isFloat = (mixFmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
            if (mixFmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mixFmt->cbSize >= 22)
            {
                const auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(mixFmt);
                static constexpr GUID kShsmSubtypeIeeeFloat = {
                    0x00000003u, 0x0000u, 0x0010u,
                    {0x80u, 0x00u, 0x00u, 0xaau, 0x00u, 0x38u, 0x9bu, 0x71u}};
                if (IsEqualGUID(ext->SubFormat, kShsmSubtypeIeeeFloat))
                    isFloat = true;
            }
            const UINT32 channels = mixFmt->nChannels;
            const UINT32 bitsPerSample = mixFmt->wBitsPerSample;

            // Pre-fill silence and start
            BYTE *initBuf = nullptr;
            if (SUCCEEDED(renderClient->GetBuffer(bufferFrames, &initBuf)) && initBuf)
            {
                std::memset(initBuf, 0, static_cast<size_t>(bufferFrames) * mixFmt->nBlockAlign);
                renderClient->ReleaseBuffer(bufferFrames, 0);
            }
            if (FAILED(audioClient->Start()))
            {
                cleanup();
                return;
            }

            st.usingDualSenseHw.store(isDsHw, std::memory_order_release);
            syncDualSenseHwSpeakerVolume();
            st.ready.store(true, std::memory_order_release);
            std::printf("[%s] Output active: \"%s\" (%u Hz, %u ch, %u-bit %s, dsHw=%d)\n",
                        tag,
                        dsWideToUtf8(devName).c_str(),
                        static_cast<unsigned>(mixFmt->nSamplesPerSec),
                        static_cast<unsigned>(channels),
                        static_cast<unsigned>(bitsPerSample),
                        isFloat ? "float32" : "pcm",
                        isDsHw ? 1 : 0);

            std::vector<int16_t> tempStereo;
            while (!st.stopFlag.load(std::memory_order_acquire))
            {
                UINT32 padding = 0;
                if (FAILED(audioClient->GetCurrentPadding(&padding)))
                    break;

                const UINT32 availFrames = (bufferFrames > padding) ? (bufferFrames - padding) : 0u;
                if (availFrames > 0u)
                {
                    BYTE *dst = nullptr;
                    if (SUCCEEDED(renderClient->GetBuffer(availFrames, &dst)) && dst)
                    {
                        const size_t wantedSamples = static_cast<size_t>(availFrames) * 2u;
                        tempStereo.resize(wantedSamples);
                        {
                            std::lock_guard<std::mutex> lock(st.ringMutex);
                            const size_t cap = st.ring.size();
                            const size_t take = std::min(wantedSamples, st.count);
                            for (size_t i = 0; i < take; ++i)
                            {
                                tempStereo[i] = st.ring[st.readPos];
                                st.readPos = (st.readPos + 1u) % cap;
                            }
                            st.count -= take;
                            if (take < wantedSamples)
                                std::memset(tempStereo.data() + take, 0, (wantedSamples - take) * sizeof(int16_t));
                        }

                        if (isFloat && bitsPerSample == 32u)
                        {
                            float *outF = reinterpret_cast<float *>(dst);
                            for (UINT32 f = 0; f < availFrames; ++f)
                            {
                                const float l = static_cast<float>(tempStereo[f * 2u]) / 32768.0f;
                                const float r = static_cast<float>(tempStereo[f * 2u + 1u]) / 32768.0f;
                                const float mono = 0.5f * (l + r);
                                if (channels >= 4u)
                                {
                                    // DualSense USB Audio: ch0/ch1 = speaker/headphone, ch2/ch3 = haptics (keep silent)
                                    outF[f * channels + 0u] = mono;
                                    outF[f * channels + 1u] = mono;
                                    for (UINT32 c = 2u; c < channels; ++c)
                                        outF[f * channels + c] = 0.0f;
                                }
                                else if (channels == 2u)
                                {
                                    outF[f * 2u + 0u] = l;
                                    outF[f * 2u + 1u] = r;
                                }
                                else if (channels == 1u)
                                {
                                    outF[f] = mono;
                                }
                            }
                        }
                        else if (!isFloat && bitsPerSample == 16u)
                        {
                            int16_t *outS = reinterpret_cast<int16_t *>(dst);
                            for (UINT32 f = 0; f < availFrames; ++f)
                            {
                                const int16_t l = tempStereo[f * 2u];
                                const int16_t r = tempStereo[f * 2u + 1u];
                                const int16_t mono = static_cast<int16_t>((static_cast<int32_t>(l) + static_cast<int32_t>(r)) / 2);
                                if (channels >= 4u)
                                {
                                    outS[f * channels + 0u] = mono;
                                    outS[f * channels + 1u] = mono;
                                    for (UINT32 c = 2u; c < channels; ++c)
                                        outS[f * channels + c] = 0;
                                }
                                else if (channels == 2u)
                                {
                                    outS[f * 2u + 0u] = l;
                                    outS[f * 2u + 1u] = r;
                                }
                                else if (channels == 1u)
                                {
                                    outS[f] = mono;
                                }
                            }
                        }
                        else
                        {
                            std::memset(dst, 0, static_cast<size_t>(availFrames) * mixFmt->nBlockAlign);
                        }

                        renderClient->ReleaseBuffer(availFrames, 0);
                    }
                }
                Sleep(5);
            }

            cleanup();
        }
    } // namespace

    std::vector<std::string> listAudioOutputDevicesUtf8()
    {
        std::vector<std::string> out;
        const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IMMDeviceEnumerator *enumerator = nullptr;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                       __uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(&enumerator))) && enumerator)
        {
            IMMDeviceCollection *coll = nullptr;
            if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &coll)) && coll)
            {
                UINT count = 0;
                coll->GetCount(&count);
                for (UINT i = 0; i < count; ++i)
                {
                    IMMDevice *dev = nullptr;
                    if (FAILED(coll->Item(i, &dev)) || !dev)
                        continue;
                    IPropertyStore *props = nullptr;
                    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props)
                    {
                        PROPVARIANT varName;
                        PropVariantInit(&varName);
                        if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &varName)) &&
                            varName.vt == VT_LPWSTR && varName.pwszVal)
                        {
                            std::string u8 = dsWideToUtf8(varName.pwszVal);
                            if (!u8.empty())
                                out.push_back(std::move(u8));
                        }
                        PropVariantClear(&varName);
                        props->Release();
                    }
                    dev->Release();
                }
                coll->Release();
            }
            enumerator->Release();
        }
        if (SUCCEEDED(hrCom))
            CoUninitialize();
        return out;
    }

    std::string getDefaultWindowsAudioDeviceNameUtf8()
    {
        std::string out;
        const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IMMDeviceEnumerator *enumerator = nullptr;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                       __uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(&enumerator))) && enumerator)
        {
            IMMDevice *dev = nullptr;
            if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) && dev)
            {
                IPropertyStore *props = nullptr;
                if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props)
                {
                    PROPVARIANT varName;
                    PropVariantInit(&varName);
                    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &varName)) &&
                        varName.vt == VT_LPWSTR && varName.pwszVal)
                    {
                        out = dsWideToUtf8(varName.pwszVal);
                    }
                    PropVariantClear(&varName);
                    props->Release();
                }
                dev->Release();
            }
            enumerator->Release();
        }
        if (SUCCEEDED(hrCom))
            CoUninitialize();
        return out;
    }

    bool isDualSenseAudioConnected()
    {
        const auto devs = listAudioOutputDevicesUtf8();
        for (const auto &d : devs)
        {
            const std::wstring w = dsUtf8ToWide(d);
            if (isDualSenseEndpointName(w))
                return true;
        }
        return false;
    }

    namespace
    {
        void setAuxOutputDevice(int busIdx, const std::string &deviceNameUtf8)
        {
            std::lock_guard<std::mutex> ctrlLock(g_auxAudioCtrlMutex[busIdx]);
            AuxWasapiState &st = g_auxAudio[busIdx];
            st.selectedDeviceUtf8 = deviceNameUtf8;

            st.stopFlag.store(true, std::memory_order_release);
            if (st.worker.joinable())
                st.worker.join();

            if (deviceNameUtf8 == "MAIN")
                return;

            {
                std::lock_guard<std::mutex> lock(st.ringMutex);
                st.ring.assign(AuxWasapiState::kRingCapSamples, 0);
                st.readPos = 0u;
                st.writePos = 0u;
                st.count = 0u;
            }
            st.stopFlag.store(false, std::memory_order_release);
            st.worker = std::thread(auxWasapiThreadMain, busIdx, deviceNameUtf8);
        }

        bool initAuxAudio(int busIdx)
        {
            std::lock_guard<std::mutex> ctrlLock(g_auxAudioCtrlMutex[busIdx]);
            AuxWasapiState &st = g_auxAudio[busIdx];
            if (st.worker.joinable())
                return st.ready.load(std::memory_order_acquire);
            const std::string target = st.selectedDeviceUtf8;
            if (target == "MAIN")
                return false;
            {
                std::lock_guard<std::mutex> lock(st.ringMutex);
                st.ring.assign(AuxWasapiState::kRingCapSamples, 0);
                st.readPos = 0u;
                st.writePos = 0u;
                st.count = 0u;
            }
            st.stopFlag.store(false, std::memory_order_release);
            st.worker = std::thread(auxWasapiThreadMain, busIdx, target);
            return true;
        }

        void pushAuxStereo(int busIdx, const int16_t *stereo48k, unsigned int frames)
        {
            AuxWasapiState &st = g_auxAudio[busIdx];
            if (!stereo48k || frames == 0u || !st.ready.load(std::memory_order_acquire))
                return;
            const size_t total = static_cast<size_t>(frames) * 2u;
            std::lock_guard<std::mutex> lock(st.ringMutex);
            const size_t cap = st.ring.size();
            if (cap == 0u)
                return;
            for (size_t i = 0; i < total; ++i)
            {
                if (st.count == cap)
                {
                    st.readPos = (st.readPos + 1u) % cap;
                    --st.count;
                }
                st.ring[st.writePos] = stereo48k[i];
                st.writePos = (st.writePos + 1u) % cap;
                ++st.count;
            }
        }

        void shutdownAuxAudio(int busIdx)
        {
            std::lock_guard<std::mutex> ctrlLock(g_auxAudioCtrlMutex[busIdx]);
            AuxWasapiState &st = g_auxAudio[busIdx];
            st.stopFlag.store(true, std::memory_order_release);
            if (st.worker.joinable())
                st.worker.join();
        }
    }

    void setPhoneCallVolumeLevel(int level0to10)
    {
        g_auxAudio[0].volLevel.store(std::clamp(level0to10, 0, 10), std::memory_order_relaxed);
        syncDualSenseHwSpeakerVolume();
    }

    void setPhoneAudioOutputDevice(const std::string &deviceNameUtf8)
    {
        setAuxOutputDevice(0, deviceNameUtf8);
    }

    void setVoiceNoteVolumeLevel(int level0to10)
    {
        g_auxAudio[1].volLevel.store(std::clamp(level0to10, 0, 10), std::memory_order_relaxed);
        syncDualSenseHwSpeakerVolume();
    }

    void setVoiceNoteAudioOutputDevice(const std::string &deviceNameUtf8)
    {
        setAuxOutputDevice(1, deviceNameUtf8);
    }

    bool initDualSenseSpeakerAudio()
    {
        return initAuxAudio(0);
    }

    bool isDualSenseSpeakerAudioReady()
    {
        return g_auxAudio[0].ready.load(std::memory_order_acquire);
    }

    void pushDualSenseSpeakerStereo(const int16_t *stereo48k, unsigned int frames)
    {
        pushAuxStereo(0, stereo48k, frames);
    }

    void shutdownDualSenseSpeakerAudio()
    {
        shutdownAuxAudio(0);
    }

    bool initVoiceNoteSpeakerAudio()
    {
        return initAuxAudio(1);
    }

    bool isVoiceNoteSpeakerAudioReady()
    {
        return g_auxAudio[1].ready.load(std::memory_order_acquire);
    }

    void pushVoiceNoteSpeakerStereo(const int16_t *stereo48k, unsigned int frames)
    {
        pushAuxStereo(1, stereo48k, frames);
    }

    void shutdownVoiceNoteSpeakerAudio()
    {
        shutdownAuxAudio(1);
    }

    void sampleProcessPerf(HostSysPerfSample &out)
    {
        static uint64_t s_prevProcTicks = 0ull;
        static std::chrono::steady_clock::time_point s_prevWallTp{};
        static bool s_hasPrev = false;

        FILETIME ftCreate{}, ftExit{}, ftKernel{}, ftUser{};
        if (GetProcessTimes(GetCurrentProcess(), &ftCreate, &ftExit, &ftKernel, &ftUser))
        {
            const uint64_t kTicks = (static_cast<uint64_t>(ftKernel.dwHighDateTime) << 32) | ftKernel.dwLowDateTime;
            const uint64_t uTicks = (static_cast<uint64_t>(ftUser.dwHighDateTime) << 32) | ftUser.dwLowDateTime;
            const uint64_t totalTicks = kTicks + uTicks;
            const auto nowTp = std::chrono::steady_clock::now();
            if (s_hasPrev)
            {
                const double wallSec = std::chrono::duration<double>(nowTp - s_prevWallTp).count();
                if (wallSec >= 0.05 && totalTicks >= s_prevProcTicks)
                {
                    const double procSec = static_cast<double>(totalTicks - s_prevProcTicks) * 1e-7; // 100ns units
                    const double nCores = static_cast<double>(std::max<unsigned int>(1u, std::thread::hardware_concurrency()));
                    out.cpuPercent = static_cast<float>(std::clamp((procSec / (wallSec * nCores)) * 100.0, 0.0, 100.0));
                }
            }
            s_prevProcTicks = totalTicks;
            s_prevWallTp = nowTp;
            s_hasPrev = true;
        }

        PROCESS_MEMORY_COUNTERS pmc{};
        pmc.cb = sizeof(pmc);
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
        {
            out.ramMb = static_cast<uint32_t>(pmc.WorkingSetSize / (1024ull * 1024ull));
        }
    }

    void shutdownSonyHidRumble()
    {
        shutdownDualSenseSpeakerAudio();
        shutdownVoiceNoteSpeakerAudio();
        std::lock_guard<std::mutex> lock(g_hidMutex);
        g_dsSpeakerEnabled = false;
        for (auto &d : g_devices)
        {
            if (d.handle != INVALID_HANDLE_VALUE)
                sendRumblePacket(d, 0u, 0u);
        }
        closeAllDevicesLocked();
    }
} // namespace ps2_host

#endif // _WIN32

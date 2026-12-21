#pragma once

#include <cstdint>
#include <vector>

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopMemory;

    void resetSpu2();
    void saveSpu2State(std::vector<uint8_t> &out);
    [[nodiscard]] bool loadSpu2State(const uint8_t *&cur, const uint8_t *end, const uint8_t *iopRam);
    void muteSpu2OnLegacyLoad(const uint8_t *iopRam);
    [[nodiscard]] bool dispatchLibSdImport(uint16_t ordinal, IopCpuState &cpu, IopMemory &memory);
    [[nodiscard]] bool pollSpu2AutoDmaIrq(uint32_t channel);
}

extern "C" void ps2Spu2MixInto(int16_t *outStereo, unsigned int frames);
extern "C" void ps2Spu2SetDualSenseVoiceMask(uint64_t mask);
extern "C" void ps2Spu2SetDualSenseVolume(float gain);
extern "C" void ps2Spu2SetVoiceNoteVoiceMask(uint64_t mask);
extern "C" void ps2Spu2SetVoiceNoteVolume(float gain);
extern "C" void ps2Spu2MixIntoSplit(int16_t *outMainStereo, int16_t *outDualSenseStereo, unsigned int frames);
extern "C" void ps2Spu2MixIntoSplit3(int16_t *outMainStereo, int16_t *outPhoneStereo, int16_t *outVoiceNoteStereo, unsigned int frames);

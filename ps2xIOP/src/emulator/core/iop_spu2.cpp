#include "ps2x/iop/state_archive.h"
#include "iop_spu2.h"

#include "ps2x/iop/spu2_output.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ps2x::iop
{
    namespace
    {
        // Single-producer (IOP thread) / single-consumer (audio callback) ring of stereo frames.
        constexpr size_t kRingFrames = 16384u;
        constexpr size_t kMaxLatencyFrames = 9600u;   // 200 ms: drop older audio beyond this
        constexpr size_t kTrimLatencyFrames = 4800u;  // keep 100 ms after a drop
        int16_t g_ring[kRingFrames * 2];
        std::atomic<size_t> g_ringWrite{0};
        std::atomic<size_t> g_ringRead{0};

        // Optional capture of the mixed output (DHP1_SPU2_WAV=<path>) for offline inspection.
        struct WavCapture
        {
            std::FILE *file = nullptr;
            uint32_t frames = 0;
            WavCapture()
            {
                const char *path = std::getenv("DHP1_SPU2_WAV");
                if (!path || !*path)
                    return;
                file = std::fopen(path, "wb");
                if (file)
                    writeHeader();
            }
            ~WavCapture()
            {
                if (!file)
                    return;
                std::fseek(file, 0, SEEK_SET);
                writeHeader();
                std::fclose(file);
            }
            void writeHeader()
            {
                const uint32_t dataBytes = frames * 4u;
                const uint32_t riffBytes = 36u + dataBytes;
                const uint32_t rate = 48000u, byteRate = 48000u * 4u, fmtBytes = 16u;
                const uint16_t pcm = 1u, channels = 2u, align = 4u, bits = 16u;
                std::fwrite("RIFF", 1, 4, file);
                std::fwrite(&riffBytes, 4, 1, file);
                std::fwrite("WAVEfmt ", 1, 8, file);
                std::fwrite(&fmtBytes, 4, 1, file);
                std::fwrite(&pcm, 2, 1, file);
                std::fwrite(&channels, 2, 1, file);
                std::fwrite(&rate, 4, 1, file);
                std::fwrite(&byteRate, 4, 1, file);
                std::fwrite(&align, 2, 1, file);
                std::fwrite(&bits, 2, 1, file);
                std::fwrite("data", 1, 4, file);
                std::fwrite(&dataBytes, 4, 1, file);
            }
            void write(int16_t left, int16_t right)
            {
                if (!file)
                    return;
                const int16_t frame[2] = {left, right};
                std::fwrite(frame, sizeof(frame), 1, file);
                if ((++frames % 48000u) == 0u)
                {
                    // Keep the header valid even if the process is killed.
                    const long position = std::ftell(file);
                    std::fseek(file, 0, SEEK_SET);
                    writeHeader();
                    std::fseek(file, position, SEEK_SET);
                    std::fflush(file);
                }
            }
        };
        WavCapture g_wavCapture;

        void pushFrame(int16_t left, int16_t right)
        {
            g_wavCapture.write(left, right);
            const size_t write = g_ringWrite.load(std::memory_order_relaxed);
            const size_t read = g_ringRead.load(std::memory_order_acquire);
            if (write - read >= kRingFrames)
                return; // nobody is consuming (no audio device): drop
            const size_t slot = (write % kRingFrames) * 2u;
            g_ring[slot] = left;
            g_ring[slot + 1u] = right;
            g_ringWrite.store(write + 1u, std::memory_order_release);
        }
    }

    size_t readSpu2Frames(int16_t *destination, size_t frames)
    {
        size_t read = g_ringRead.load(std::memory_order_relaxed);
        const size_t write = g_ringWrite.load(std::memory_order_acquire);
        if (write - read > kMaxLatencyFrames)
            read = write - kTrimLatencyFrames;
        const size_t available = std::min(frames, write - read);
        for (size_t i = 0; i < available; ++i)
        {
            const size_t slot = ((read + i) % kRingFrames) * 2u;
            destination[i * 2u] = g_ring[slot];
            destination[i * 2u + 1u] = g_ring[slot + 1u];
        }
        g_ringRead.store(read + available, std::memory_order_release);
        return available;
    }
}

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr size_t kMemInFrames = 512u; // the core's own auto-DMA input buffer
        constexpr uint32_t kAddressMask = IopSpu2::RamHalfwords - 1u;
        constexpr uint32_t kCoreStride = 0x400u;
        constexpr uint32_t kVoiceAddrBase = 0x1C0u;
        constexpr uint32_t kSharedVolBase = 0x760u;
        constexpr uint32_t kSharedVolStride = 0x28u;
        constexpr uint32_t kIrqInfo = 0x7C2u;

        // Core-local register offsets.
        constexpr uint32_t kPmon = 0x180u, kNon = 0x184u, kVmixl = 0x188u, kVmixel = 0x18Cu,
                           kVmixr = 0x190u, kVmixer = 0x194u, kMmix = 0x198u, kAttr = 0x19Au,
                           kIrqa = 0x19Cu, kKon = 0x1A0u, kKoff = 0x1A4u, kTsa = 0x1A8u,
                           kData = 0x1ACu, kAdmas = 0x1B0u, kEndx = 0x340u, kStatx = 0x344u;

        // Reverb registers (core-local): ESA, the work-area address offsets and EEA.
        constexpr uint32_t kEsa = 0x2E0u, kFbSrcA = 0x2E4u, kFbSrcB = 0x2E8u, kIirDestA0 = 0x2ECu,
                           kIirDestA1 = 0x2F0u, kAccSrcA0 = 0x2F4u, kAccSrcA1 = 0x2F8u, kAccSrcB0 = 0x2FCu,
                           kAccSrcB1 = 0x300u, kIirSrcA0 = 0x304u, kIirSrcA1 = 0x308u, kIirDestB0 = 0x30Cu,
                           kIirDestB1 = 0x310u, kAccSrcC0 = 0x314u, kAccSrcC1 = 0x318u, kAccSrcD0 = 0x31Cu,
                           kAccSrcD1 = 0x320u, kIirSrcB1 = 0x324u, kIirSrcB0 = 0x328u, kMixDestA0 = 0x32Cu,
                           kMixDestA1 = 0x330u, kMixDestB0 = 0x334u, kMixDestB1 = 0x338u, kEea = 0x33Cu;
        // Reverb coefficients: offsets in the core's shared block (after MVOL, EVOL, AVOL, BVOL, MVOLX).
        constexpr uint32_t kEvol = 0x4u, kIirAlpha = 0x14u, kAccCoefA = 0x16u, kAccCoefB = 0x18u,
                           kAccCoefC = 0x1Au, kAccCoefD = 0x1Cu, kIirCoef = 0x1Eu, kFbAlpha = 0x20u,
                           kFbX = 0x22u, kInCoefL = 0x24u, kInCoefR = 0x26u;

        // Half-band low-pass (cutoff at a quarter of 48 kHz) for the reverb's 2:1 decimation and
        // interpolation: windowed sinc, Blackman window, unity DC gain.
        constexpr int kReverbTaps = 39;
        struct HalfBand
        {
            float taps[kReverbTaps];
            HalfBand()
            {
                constexpr double pi = 3.14159265358979323846;
                const int middle = kReverbTaps / 2;
                double sum = 0.0;
                for (int i = 0; i < kReverbTaps; ++i)
                {
                    const int n = i - middle;
                    const double sinc = n == 0 ? 0.5 : std::sin(pi * n * 0.5) / (pi * n);
                    const double w = 0.42 - 0.5 * std::cos(2.0 * pi * i / (kReverbTaps - 1)) +
                                     0.08 * std::cos(4.0 * pi * i / (kReverbTaps - 1));
                    taps[i] = static_cast<float>(sinc * w);
                    sum += sinc * w;
                }
                for (float &tap : taps)
                    tap = static_cast<float>(tap / sum);
            }
            // Filters a 64-entry history ring whose newest sample is at 'newest'.
            [[nodiscard]] float apply(const std::array<int32_t, 64> &ring, uint32_t newest) const
            {
                float acc = 0.0f;
                for (int i = 0; i < kReverbTaps; ++i)
                    acc += taps[i] * static_cast<float>(ring[(newest - static_cast<uint32_t>(i)) & 63u]);
                return acc;
            }
        };
        const HalfBand g_halfBand;

        bool reverbEnabled()
        {
            static const bool enabled = []
            {
                const char *env = std::getenv("PS2X_SPU2_REVERB");
                return env == nullptr || env[0] != '0';
            }();
            return enabled;
        }

        constexpr int32_t kFilterPos[5] = {0, 60, 115, 98, 122};
        constexpr int32_t kFilterNeg[5] = {0, 0, -52, -55, -60};

        int32_t clamp16(int32_t value)
        {
            return std::clamp(value, -32768, 32767);
        }

        bool logEnabled()
        {
            static const bool enabled = std::getenv("DHP1_SPU2_LOG") != nullptr || std::getenv("PS2X_SPU2_LOG") != nullptr;
            return enabled;
        }
    }

    void IopSpu2::Envelope::reset(uint8_t newRate, bool newDecreasing, bool newExponential)
    {
        rate = static_cast<uint8_t>(newRate & 0x7Fu);
        decreasing = newDecreasing;
        exponential = newExponential;
        counter = 0;
    }

    int32_t IopSpu2::Envelope::tick(int32_t level)
    {
        // PSX/SPU2 envelope: rate = (shift << 2) | step. Each tick adds 'increment' to a 15-bit
        // counter; on overflow the level moves by 'step'.
        const int32_t shift = rate >> 2;
        const int32_t baseStep = 7 - (rate & 3);
        int32_t step = decreasing ? -(baseStep + 1) : baseStep;
        if (shift < 11)
            step *= 1 << (11 - shift);
        uint32_t increment = shift > 11 ? (shift - 11 >= 16 ? 0u : (0x8000u >> (shift - 11))) : 0x8000u;
        if (exponential)
        {
            if (decreasing)
                step = (step * level) >> 15;
            else if (level >= 0x6000)
            {
                if (rate < 40)
                    step >>= 2;
                else if (rate >= 44)
                    increment >>= 2;
                else
                {
                    step >>= 1;
                    increment >>= 1;
                }
            }
        }
        counter += increment;
        if (counter < 0x8000u)
            return level;
        counter = 0;
        return std::clamp(level + step, 0, 0x7FFF);
    }

    IopSpu2::IopSpu2()
        : m_ram(RamHalfwords)
    {
        reset();
    }

    void IopSpu2::reset()
    {
        std::fill(m_ram.begin(), m_ram.end(), uint16_t{0});
        m_regs.fill(0);
        for (Core &core : m_cores)
            core = Core{};
        m_cycle = 0;
        m_cycleValid = false;
        m_irq = false;
    }

    uint32_t IopSpu2::addressPair(uint32_t hiOffset) const
    {
        return ((static_cast<uint32_t>(regValue(hiOffset) & 0xFu) << 16) | regValue(hiOffset + 2u)) & kAddressMask;
    }

    void IopSpu2::setAddressPair(uint32_t hiOffset, uint32_t address)
    {
        reg(hiOffset) = static_cast<uint16_t>((address >> 16) & 0xFu);
        reg(hiOffset + 2u) = static_cast<uint16_t>(address & 0xFFFFu);
    }

    uint32_t IopSpu2::voiceMask(int core, uint32_t lowOffset) const
    {
        const uint32_t base = static_cast<uint32_t>(core) * kCoreStride + lowOffset;
        return (static_cast<uint32_t>(regValue(base)) | (static_cast<uint32_t>(regValue(base + 2u) & 0xFFu) << 16)) & 0xFFFFFFu;
    }

    void IopSpu2::checkIrq(uint32_t address, uint32_t count)
    {
        for (int c = 0; c < 2; ++c)
        {
            const uint32_t base = static_cast<uint32_t>(c) * kCoreStride;
            if ((regValue(base + kAttr) & 0x40u) == 0u)
                continue;
            const uint32_t irqa = addressPair(base + kIrqa);
            if (((irqa - address) & kAddressMask) < count)
            {
                reg(kIrqInfo) = static_cast<uint16_t>(reg(kIrqInfo) | (4u << c));
                m_irq = true;
                ++m_statIrq;
            }
        }
    }

    bool IopSpu2::takeIrq()
    {
        const bool irq = m_irq;
        m_irq = false;
        return irq;
    }

    uint32_t IopSpu2::dmaAddress(int c) const
    {
        const Core &core = m_cores[c & 1];
        if (!core.dmaAuto || core.memIn.size() <= kMemInFrames)
            return core.dmaEnd;
        // Frames still to be fetched, 4 bytes each, in the bus's 64-byte bursts.
        const uint32_t left = static_cast<uint32_t>(core.memIn.size() - kMemInFrames) * 4u;
        return core.dmaEnd - ((left + 63u) & ~63u);
    }

    void IopSpu2::setDmaReady(int core, bool ready)
    {
        uint16_t &statx = m_cores[core & 1].statx;
        statx = ready ? static_cast<uint16_t>(statx | 0x80u) : static_cast<uint16_t>(statx & ~0x80u);
    }

    uint16_t IopSpu2::read16(uint32_t address)
    {
        const uint32_t offset = (address - RegisterBase) & 0x7FFu;
        if (offset == kIrqInfo)
        {
            const uint16_t value = reg(kIrqInfo);
            reg(kIrqInfo) = 0;
            return value;
        }
        if (offset >= kSharedVolBase)
            return regValue(offset);

        const int c = offset >= kCoreStride ? 1 : 0;
        const uint32_t local = offset & (kCoreStride - 1u);
        Core &core = m_cores[c];
        if (local < 0x180u)
        {
            const Voice &voice = core.voices[local >> 4];
            switch (local & 0xFu)
            {
            case 0xA:
                return static_cast<uint16_t>(voice.level);
            case 0xC:
                return static_cast<uint16_t>(voice.volX[0]);
            case 0xE:
                return static_cast<uint16_t>(voice.volX[1]);
            default:
                return regValue(offset);
            }
        }
        if (local >= kVoiceAddrBase && local < kVoiceAddrBase + 24u * 0xCu)
        {
            const uint32_t rel = local - kVoiceAddrBase;
            const Voice &voice = core.voices[rel / 0xCu];
            if (rel % 0xCu == 8u)
                return static_cast<uint16_t>((voice.blockAddr >> 16) & 0xFu);
            if (rel % 0xCu == 0xAu)
                return static_cast<uint16_t>(voice.blockAddr & 0xFFFFu);
            return regValue(offset);
        }
        switch (local)
        {
        case kEndx:
            return static_cast<uint16_t>(core.endx & 0xFFFFu);
        case kEndx + 2u:
            return static_cast<uint16_t>(core.endx >> 16);
        case kStatx:
            return core.statx;
        case kKon:
        case kKon + 2u:
        case kKoff:
        case kKoff + 2u:
            return 0;
        default:
            return regValue(offset);
        }
    }

    void IopSpu2::write16(uint32_t address, uint16_t value)
    {
        const uint32_t offset = (address - RegisterBase) & 0x7FFu;
        if (offset >= kSharedVolBase)
        {
            reg(offset) = value;
            return;
        }
        const int c = offset >= kCoreStride ? 1 : 0;
        const uint32_t local = offset & (kCoreStride - 1u);
        Core &core = m_cores[c];

        if (local >= kVoiceAddrBase && local < kVoiceAddrBase + 24u * 0xCu)
        {
            reg(offset) = value;
            const uint32_t rel = local - kVoiceAddrBase;
            Voice &voice = core.voices[rel / 0xCu];
            const uint32_t pairHi = offset - ((rel % 0xCu) & 2u);
            switch (rel % 0xCu)
            {
            case 4u:
            case 6u:
                voice.loopAddr = addressPair(pairHi);
                if (voice.phase != AdsrPhase::Off)
                    voice.loopLocked = true;
                break;
            case 8u:
            case 0xAu:
                voice.blockAddr = addressPair(pairHi);
                voice.decodedPos = 28;
                voice.firstBlock = true;
                break;
            default:
                break;
            }
            return;
        }

        switch (local)
        {
        case kKon:
            keyOn(c, value);
            return;
        case kKon + 2u:
            keyOn(c, static_cast<uint32_t>(value & 0xFFu) << 16);
            return;
        case kKoff:
            keyOff(c, value);
            return;
        case kKoff + 2u:
            keyOff(c, static_cast<uint32_t>(value & 0xFFu) << 16);
            return;
        case kTsa:
        case kTsa + 2u:
            reg(offset) = value;
            core.tsa = addressPair(static_cast<uint32_t>(c) * kCoreStride + kTsa);
            return;
        case kData:
            m_ram[core.tsa] = value;
            checkIrq(core.tsa, 1u);
            core.tsa = (core.tsa + 1u) & kAddressMask;
            setAddressPair(static_cast<uint32_t>(c) * kCoreStride + kTsa, core.tsa);
            return;
        case kAdmas:
            reg(offset) = value;
            if ((value & (1u << c)) == 0u)
            {
                core.memIn.clear();
                core.memInPos = 0;
            }
            return;
        case kEndx:
            core.endx &= 0xFF0000u;
            return;
        case kEndx + 2u:
            core.endx &= 0xFFFFu;
            return;
        case kStatx:
            return;
        case kEsa:
        case kEsa + 2u:
            reg(offset) = value;
            core.reverbPos = 0;
            return;
        default:
            reg(offset) = value;
            if (local < 0x180u)
            {
                Voice &voice = core.voices[local >> 4];
                if ((local & 0xFu) == 0xAu)
                    voice.level = value & 0x7FFF;
            }
            return;
        }
    }

    void IopSpu2::keyOn(int c, uint32_t mask)
    {
        Core &core = m_cores[c];
        const uint32_t base = static_cast<uint32_t>(c) * kCoreStride;
        for (int v = 0; v < 24; ++v)
        {
            if ((mask & (1u << v)) == 0u)
                continue;
            Voice &voice = core.voices[v];
            const uint32_t addrRegs = base + kVoiceAddrBase + static_cast<uint32_t>(v) * 0xCu;
            voice.blockAddr = addressPair(addrRegs);
            voice.loopAddr = addressPair(addrRegs + 4u);
            voice.loopLocked = false;
            voice.decodedPos = 28;
            voice.firstBlock = true;
            voice.hist1 = voice.hist2 = 0;
            voice.window.fill(0);
            voice.counter = 0;
            voice.phase = AdsrPhase::Attack;
            voice.level = 0;
            const uint16_t adsr1 = regValue(base + static_cast<uint32_t>(v) * 0x10u + 6u);
            voice.adsr.reset(static_cast<uint8_t>((adsr1 >> 8) & 0x7Fu), false, (adsr1 & 0x8000u) != 0u);
            core.endx &= ~(1u << v);
            ++m_statKeyOn;
        }
    }

    void IopSpu2::keyOff(int c, uint32_t mask)
    {
        Core &core = m_cores[c];
        const uint32_t base = static_cast<uint32_t>(c) * kCoreStride;
        for (int v = 0; v < 24; ++v)
        {
            if ((mask & (1u << v)) == 0u)
                continue;
            Voice &voice = core.voices[v];
            if (voice.phase == AdsrPhase::Off)
                continue;
            const uint16_t adsr2 = regValue(base + static_cast<uint32_t>(v) * 0x10u + 8u);
            voice.phase = AdsrPhase::Release;
            voice.adsr.reset(static_cast<uint8_t>((adsr2 & 0x1Fu) << 2), true, (adsr2 & 0x20u) != 0u);
        }
    }

    void IopSpu2::decodeBlock(int c, int v)
    {
        Voice &voice = m_cores[c].voices[v];
        const uint32_t addr = voice.blockAddr & ~7u;
        checkIrq(addr, 8u);
        const uint16_t header = m_ram[addr];
        int shift = header & 0xF;
        if (shift > 12)
            shift = 9;
        const int filter = std::min<int>((header >> 4) & 0x7, 4);
        const uint8_t flags = static_cast<uint8_t>(header >> 8);
        if ((flags & 4u) != 0u && !voice.loopLocked)
            voice.loopAddr = addr;

        for (int i = 0; i < 28; ++i)
        {
            const uint16_t word = m_ram[(addr + 1u + static_cast<uint32_t>(i >> 2)) & kAddressMask];
            const int32_t nibble = (word >> ((i & 3) * 4)) & 0xF;
            int32_t sample = static_cast<int16_t>(static_cast<uint16_t>(nibble << 12)) >> shift;
            sample += (voice.hist1 * kFilterPos[filter] + voice.hist2 * kFilterNeg[filter] + 32) >> 6;
            sample = clamp16(sample);
            voice.hist2 = voice.hist1;
            voice.hist1 = sample;
            voice.decoded[i] = static_cast<int16_t>(sample);
        }
        voice.decodedFlags = flags;
        voice.decodedPos = 0;
    }

    int16_t IopSpu2::nextSample(int c, int v)
    {
        Voice &voice = m_cores[c].voices[v];
        if (voice.decodedPos >= 28)
        {
            if (!voice.firstBlock)
            {
                const uint8_t flags = voice.decodedFlags;
                if ((flags & 1u) != 0u)
                {
                    m_cores[c].endx |= 1u << v;
                    voice.blockAddr = voice.loopAddr;
                    if ((flags & 2u) == 0u)
                    {
                        voice.phase = AdsrPhase::Off;
                        voice.level = 0;
                    }
                }
                else
                {
                    voice.blockAddr = (voice.blockAddr + 8u) & kAddressMask;
                }
            }
            voice.firstBlock = false;
            decodeBlock(c, v);
        }
        return voice.decoded[voice.decodedPos++];
    }

    void IopSpu2::stepAdsr(Voice &voice, int c, int v)
    {
        const uint32_t regs = static_cast<uint32_t>(c) * kCoreStride + static_cast<uint32_t>(v) * 0x10u;
        const uint16_t adsr1 = regValue(regs + 6u);
        const uint16_t adsr2 = regValue(regs + 8u);
        switch (voice.phase)
        {
        case AdsrPhase::Attack:
            voice.level = voice.adsr.tick(voice.level);
            if (voice.level >= 0x7FFF)
            {
                voice.level = 0x7FFF;
                voice.phase = AdsrPhase::Decay;
                voice.adsr.reset(static_cast<uint8_t>(((adsr1 >> 4) & 0xFu) << 2), true, true);
            }
            break;
        case AdsrPhase::Decay:
        {
            voice.level = voice.adsr.tick(voice.level);
            const int32_t sustain = std::min<int32_t>(((adsr1 & 0xF) + 1) * 0x800, 0x7FFF);
            if (voice.level <= sustain)
            {
                voice.level = std::max(voice.level, 0);
                voice.phase = AdsrPhase::Sustain;
                voice.adsr.reset(static_cast<uint8_t>((adsr2 >> 6) & 0x7Fu), (adsr2 & 0x4000u) != 0u, (adsr2 & 0x8000u) != 0u);
            }
            break;
        }
        case AdsrPhase::Sustain:
            voice.level = voice.adsr.tick(voice.level);
            break;
        case AdsrPhase::Release:
            voice.level = voice.adsr.tick(voice.level);
            if (voice.level <= 0)
            {
                voice.level = 0;
                voice.phase = AdsrPhase::Off;
            }
            break;
        case AdsrPhase::Off:
            break;
        }
    }

    int32_t IopSpu2::applyVolume(uint16_t value, int32_t &current, Envelope &envelope, uint16_t &lastReg)
    {
        if ((value & 0x8000u) == 0u)
        {
            current = static_cast<int16_t>(static_cast<uint16_t>(value << 1));
            lastReg = value;
            return current;
        }
        // Sweep: bit 14 exponential, bit 13 decreasing, bit 12 inverted phase, bits 6-0 rate.
        if (value != lastReg)
        {
            envelope.reset(static_cast<uint8_t>(value & 0x7Fu), (value & 0x2000u) != 0u, (value & 0x4000u) != 0u);
            lastReg = value;
        }
        const int32_t magnitude = envelope.tick(std::abs(current));
        current = (value & 0x1000u) != 0u ? -magnitude : magnitude;
        return current;
    }

    void IopSpu2::mixSample(int32_t &finalL, int32_t &finalR)
    {
        for (int c = 0; c < 2; ++c)
        {
            Core &core = m_cores[c];
            const uint32_t base = static_cast<uint32_t>(c) * kCoreStride;
            const uint32_t pmon = voiceMask(c, kPmon);
            const uint32_t non = voiceMask(c, kNon);
            const uint32_t vmixl = voiceMask(c, kVmixl);
            const uint32_t vmixr = voiceMask(c, kVmixr);
            const uint16_t attr = regValue(base + kAttr);

            // Noise generator (shared by the core's voices with NON set).
            const uint32_t noiseClock = (attr >> 8) & 0x3Fu;
            const uint32_t noiseShift = noiseClock >> 2;
            core.noiseCounter += (noiseClock & 3u) + 4u;
            const uint32_t noiseThreshold = 0x20000u >> noiseShift;
            while (core.noiseCounter >= noiseThreshold)
            {
                core.noiseCounter -= noiseThreshold;
                const int32_t l = core.noiseLevel;
                const int32_t parity = ((l >> 15) ^ (l >> 12) ^ (l >> 11) ^ (l >> 10) ^ 1) & 1;
                core.noiseLevel = ((l << 1) | parity) & 0xFFFF;
            }

            const uint32_t vmixel = voiceMask(c, kVmixel);
            const uint32_t vmixer = voiceMask(c, kVmixer);
            int32_t dryL = 0, dryR = 0, wetL = 0, wetR = 0;
            int32_t previousOut = 0;
            for (int v = 0; v < 24; ++v)
            {
                Voice &voice = core.voices[v];
                const uint32_t bit = 1u << v;
                if (voice.phase == AdsrPhase::Off && voice.level == 0)
                {
                    voice.lastOut = 0;
                    previousOut = 0;
                    continue;
                }
                const uint32_t regs = base + static_cast<uint32_t>(v) * 0x10u;
                int32_t pitch = std::min<int32_t>(regValue(regs + 4u), 0x3FFF);
                if ((pmon & bit) != 0u && v > 0)
                    pitch = std::clamp((pitch * (previousOut + 0x8000)) >> 15, 0, 0x3FFF);

                voice.counter += static_cast<uint32_t>(pitch);
                while (voice.counter >= 0x1000u)
                {
                    voice.counter -= 0x1000u;
                    voice.window[0] = voice.window[1];
                    voice.window[1] = voice.window[2];
                    voice.window[2] = voice.window[3];
                    voice.window[3] = nextSample(c, v);
                }

                int32_t sample;
                if ((non & bit) != 0u)
                {
                    sample = static_cast<int16_t>(static_cast<uint16_t>(core.noiseLevel));
                }
                else
                {
                    // 4-point cubic (Catmull-Rom) between window[1] and window[2].
                    const float t = static_cast<float>(voice.counter) * (1.0f / 4096.0f);
                    const float p0 = voice.window[0], p1 = voice.window[1], p2 = voice.window[2], p3 = voice.window[3];
                    const float value = p1 + 0.5f * t * (p2 - p0 + t * (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3 + t * (3.0f * (p1 - p2) + p3 - p0)));
                    sample = clamp16(static_cast<int32_t>(value));
                }

                const int32_t out = (sample * voice.level) >> 15;
                stepAdsr(voice, c, v);
                voice.lastOut = out;
                previousOut = out;

                const int32_t volL = applyVolume(regValue(regs + 0u), voice.volX[0], voice.sweep[0], voice.sweepReg[0]);
                const int32_t volR = applyVolume(regValue(regs + 2u), voice.volX[1], voice.sweep[1], voice.sweepReg[1]);
                const int32_t sendL = (out * volL) >> 15;
                const int32_t sendR = (out * volR) >> 15;
                if ((vmixl & bit) != 0u)
                    dryL += sendL;
                if ((vmixr & bit) != 0u)
                    dryR += sendR;
                if ((vmixel & bit) != 0u)
                    wetL += sendL;
                if ((vmixer & bit) != 0u)
                    wetR += sendR;
            }

            // ADMA PCM input ("memory in"): one frame per sample while auto-DMA is enabled.
            int32_t inL = 0, inR = 0;
            if ((regValue(base + kAdmas) & (1u << c)) != 0u && !core.memIn.empty())
            {
                const auto frame = core.memIn.front();
                core.memIn.pop_front();
                const uint32_t inputBase = 0x2000u + static_cast<uint32_t>(c) * 0x400u;
                checkIrq(inputBase + core.memInPos, 1u);
                checkIrq(inputBase + 0x200u + core.memInPos, 1u);
                core.memInPos = (core.memInPos + 1u) & 0x1FFu;
                const uint32_t shared = kSharedVolBase + static_cast<uint32_t>(c) * kSharedVolStride;
                // BVOL (like AVOL and EVOL) is a plain signed 16-bit volume, not the fixed/sweep format.
                inL = (frame[0] * static_cast<int16_t>(regValue(shared + 0xCu))) >> 15;
                inR = (frame[1] * static_cast<int16_t>(regValue(shared + 0xEu))) >> 15;
            }

            // Core 1's external input is core 0's output, scaled by core 1's AVOL.
            int32_t extL = 0, extR = 0;
            if (c == 1)
            {
                const uint32_t shared = kSharedVolBase + kSharedVolStride;
                extL = (m_cores[0].out[0] * static_cast<int16_t>(regValue(shared + 8u))) >> 15;
                extR = (m_cores[0].out[1] * static_cast<int16_t>(regValue(shared + 0xAu))) >> 15;
            }

            // MMIX: bit 11/10 voice dry L/R, 9/8 voice wet L/R, 7/6 memory-in dry L/R, 5/4
            // memory-in wet L/R, 3/2 external dry L/R, 1/0 external wet L/R.
            const uint16_t mmix = regValue(base + kMmix);
            int32_t outL = ((mmix & 0x800u) ? dryL : 0) + ((mmix & 0x80u) ? inL : 0) + ((mmix & 0x8u) ? extL : 0);
            int32_t outR = ((mmix & 0x400u) ? dryR : 0) + ((mmix & 0x40u) ? inR : 0) + ((mmix & 0x4u) ? extR : 0);

            // Effects (ATTR bit 7): the wet sum goes through the reverb, scaled by EVOL.
            // An empty or inverted work area (EEA below ESA) means the core has no reverb set up.
            if ((attr & 0x80u) != 0u && reverbEnabled() && reverbSize(c) > 1u)
            {
                const int32_t sendL = clamp16(((mmix & 0x200u) ? wetL : 0) + ((mmix & 0x20u) ? inL : 0) + ((mmix & 0x2u) ? extL : 0));
                const int32_t sendR = clamp16(((mmix & 0x100u) ? wetR : 0) + ((mmix & 0x10u) ? inR : 0) + ((mmix & 0x1u) ? extR : 0));
                int32_t revL = 0, revR = 0;
                reverb(c, sendL, sendR, revL, revR);
                m_statReverbPeak[c] = std::max({m_statReverbPeak[c], std::abs(revL), std::abs(revR)});
                const uint32_t sharedFx = kSharedVolBase + static_cast<uint32_t>(c) * kSharedVolStride;
                outL += (revL * static_cast<int16_t>(regValue(sharedFx + kEvol))) >> 15;
                outR += (revR * static_cast<int16_t>(regValue(sharedFx + kEvol + 2u))) >> 15;
            }
            outL = clamp16(outL);
            outR = clamp16(outR);

            const uint32_t shared = kSharedVolBase + static_cast<uint32_t>(c) * kSharedVolStride;
            const int32_t mvolL = applyVolume(regValue(shared + 0u), core.mvolX[0], core.mvolSweep[0], core.mvolSweepReg[0]);
            const int32_t mvolR = applyVolume(regValue(shared + 2u), core.mvolX[1], core.mvolSweep[1], core.mvolSweepReg[1]);
            core.out[0] = clamp16((outL * mvolL) >> 15);
            core.out[1] = clamp16((outR * mvolR) >> 15);
        }
        finalL = m_cores[1].out[0];
        finalR = m_cores[1].out[1];
    }

    uint32_t IopSpu2::reverbSize(int c) const
    {
        const uint32_t base = static_cast<uint32_t>(c) * kCoreStride;
        const uint32_t start = addressPair(base + kEsa);
        const uint32_t end = ((static_cast<uint32_t>(regValue(base + kEea) & 0xFu) << 16) | 0xFFFFu) & kAddressMask;
        return end > start ? end - start + 1u : 1u;
    }

    // Sound RAM address of a work-area offset (halfwords from the current position, minus 'back'
    // samples), wrapped inside ESA..EEA.
    uint32_t IopSpu2::reverbAddress(int c, uint32_t offset, uint32_t back) const
    {
        const uint32_t start = addressPair(static_cast<uint32_t>(c) * kCoreStride + kEsa);
        const uint64_t size = reverbSize(c);
        const uint64_t index = (static_cast<uint64_t>(m_cores[c].reverbPos) + offset + size - (back % size)) % size;
        return (start + static_cast<uint32_t>(index)) & kAddressMask;
    }

    // PSX-style reverb on the core's work area (ESA..EEA). It runs at 24 kHz, one channel per
    // 48 kHz sample (left on even, right on odd), like the hardware: the input is decimated by a
    // half-band filter and the output interpolated back to 48 kHz.
    void IopSpu2::reverb(int c, int32_t wetL, int32_t wetR, int32_t &outL, int32_t &outR)
    {
        Core &core = m_cores[c];
        const uint32_t base = static_cast<uint32_t>(c) * kCoreStride;
        const uint32_t shared = kSharedVolBase + static_cast<uint32_t>(c) * kSharedVolStride;
        const uint32_t pos = core.reverbHistPos;
        core.reverbIn[0][pos] = wetL;
        core.reverbIn[1][pos] = wetR;

        const int ch = static_cast<int>(core.reverbPhase & 1u);
        const bool right = ch == 1;
        auto addr = [&](uint32_t offset) { return addressPair(base + offset); };
        auto coef = [&](uint32_t offset) { return static_cast<int32_t>(static_cast<int16_t>(regValue(shared + offset))); };
        auto load = [&](uint32_t offset, uint32_t back = 0u)
        { return static_cast<int32_t>(static_cast<int16_t>(m_ram[reverbAddress(c, offset, back)])); };
        auto store = [&](uint32_t offset, int32_t value) { m_ram[reverbAddress(c, offset, 0u)] = static_cast<uint16_t>(clamp16(value)); };
        auto mul = [](int32_t a, int32_t b) { return (a * b) >> 15; };

        const int32_t decimated = clamp16(static_cast<int32_t>(std::lround(g_halfBand.apply(core.reverbIn[ch], pos))));
        const int32_t input = mul(decimated, coef(right ? kInCoefR : kInCoefL));
        const int32_t iirAlpha = coef(kIirAlpha);
        const int32_t iirCoef = coef(kIirCoef);

        // Same-side and cross-side reflections: first-order IIR written into the work area.
        const uint32_t sameDest = addr(right ? kIirDestA1 : kIirDestA0);
        const uint32_t diffDest = addr(right ? kIirDestB1 : kIirDestB0);
        const int32_t sameIn = input + mul(load(addr(right ? kIirSrcA1 : kIirSrcA0)), iirCoef);
        const int32_t samePrev = load(sameDest, 1u);
        store(sameDest, mul(sameIn - samePrev, iirAlpha) + samePrev);
        const int32_t diffIn = input + mul(load(addr(right ? kIirSrcB1 : kIirSrcB0)), iirCoef);
        const int32_t diffPrev = load(diffDest, 1u);
        store(diffDest, mul(diffIn - diffPrev, iirAlpha) + diffPrev);

        // Four comb taps, then two all-pass stages.
        int32_t acc = mul(load(addr(right ? kAccSrcA1 : kAccSrcA0)), coef(kAccCoefA)) +
                      mul(load(addr(right ? kAccSrcB1 : kAccSrcB0)), coef(kAccCoefB)) +
                      mul(load(addr(right ? kAccSrcC1 : kAccSrcC0)), coef(kAccCoefC)) +
                      mul(load(addr(right ? kAccSrcD1 : kAccSrcD0)), coef(kAccCoefD));
        const int32_t fbAlpha = coef(kFbAlpha);
        const int32_t fbX = coef(kFbX);
        const uint32_t apf1 = addr(right ? kMixDestA1 : kMixDestA0);
        const uint32_t apf2 = addr(right ? kMixDestB1 : kMixDestB0);
        const int32_t apf1Old = load(apf1, addr(kFbSrcA));
        acc = clamp16(acc - mul(apf1Old, fbAlpha));
        store(apf1, acc);
        acc = clamp16(mul(acc, fbAlpha) + apf1Old);
        const int32_t apf2Old = load(apf2, addr(kFbSrcB));
        acc = clamp16(acc - mul(apf2Old, fbX));
        store(apf2, acc);
        acc = clamp16(mul(acc, fbX) + apf2Old);

        core.reverbOut[ch][pos] = acc;
        core.reverbOut[ch ^ 1][pos] = 0;
        // Zero-stuffed 24 kHz output: twice the filtered value restores the level.
        outL = clamp16(static_cast<int32_t>(std::lround(2.0f * g_halfBand.apply(core.reverbOut[0], pos))));
        outR = clamp16(static_cast<int32_t>(std::lround(2.0f * g_halfBand.apply(core.reverbOut[1], pos))));

        core.reverbHistPos = (pos + 1u) & 63u;
        if (right)
            core.reverbPos = (core.reverbPos + 1u) % reverbSize(c);
        ++core.reverbPhase;
    }

    void IopSpu2::advanceTo(uint64_t iopCycle)
    {
        if (!m_cycleValid)
        {
            m_cycle = iopCycle;
            m_cycleValid = true;
            return;
        }
        if (iopCycle <= m_cycle)
            return;
        uint64_t samples = (iopCycle - m_cycle) / IopCyclesPerSample;
        // Never try to catch up more than a second at once (e.g. after a long stall).
        if (samples > 48000u)
        {
            m_cycle = iopCycle - 48000u * IopCyclesPerSample;
            samples = 48000u;
        }
        for (uint64_t i = 0; i < samples; ++i)
        {
            int32_t left = 0, right = 0;
            mixSample(left, right);
            ps2x::iop::pushFrame(static_cast<int16_t>(left), static_cast<int16_t>(right));
            m_statPeak = std::max({m_statPeak, std::abs(left), std::abs(right)});
            if (++m_statSamples % 48000u == 0u && logEnabled())
            {
                int active = 0;
                for (const Core &core : m_cores)
                    for (const Voice &voice : core.voices)
                        active += voice.phase != AdsrPhase::Off ? 1 : 0;
                std::fprintf(stderr,
                             "[spu2] t=%llus keyon=%llu active=%d dma=%llu admaFrames=%llu irq=%llu peak=%d "
                             "mmix=%04x/%04x attr=%04x/%04x admas=%x/%x mvol=%04x,%04x/%04x,%04x\n",
                             static_cast<unsigned long long>(m_statSamples / 48000u),
                             static_cast<unsigned long long>(m_statKeyOn), active,
                             static_cast<unsigned long long>(m_statDma),
                             static_cast<unsigned long long>(m_statAdmaFrames),
                             static_cast<unsigned long long>(m_statIrq), m_statPeak,
                             regValue(kMmix), regValue(kCoreStride + kMmix), regValue(kAttr), regValue(kCoreStride + kAttr),
                             regValue(kAdmas), regValue(kCoreStride + kAdmas),
                             regValue(kSharedVolBase), regValue(kSharedVolBase + 2u),
                             regValue(kSharedVolBase + kSharedVolStride), regValue(kSharedVolBase + kSharedVolStride + 2u));
                m_statPeak = 0;
                for (int c = 0; c < 2; ++c)
                {
                    const uint32_t base = static_cast<uint32_t>(c) * kCoreStride;
                    const uint32_t shared = kSharedVolBase + static_cast<uint32_t>(c) * kSharedVolStride;
                    std::fprintf(stderr, "[spu2] core%d fx: esa=%05x eea=%x evol=%04x,%04x in=%04x,%04x wet=%06x/%06x reverbPeak=%d\n", c,
                                 addressPair(base + kEsa), regValue(base + kEea), regValue(shared + kEvol), regValue(shared + kEvol + 2u),
                                 regValue(shared + kInCoefL), regValue(shared + kInCoefR), voiceMask(c, kVmixel), voiceMask(c, kVmixer),
                                 m_statReverbPeak[c]);
                    m_statReverbPeak[c] = 0;
                }
            }
        }
        m_cycle += samples * IopCyclesPerSample;
    }

    uint64_t IopSpu2::startDma(int c, uint8_t *iopRam, uint32_t iopRamSize, uint32_t madr, uint32_t bytes, bool toSpu)
    {
        c &= 1;
        Core &core = m_cores[c];
        madr &= 0x1FFFFFu;
        if (madr >= iopRamSize)
            return 64u;
        bytes = std::min(bytes, iopRamSize - madr);
        ++m_statDma;

        const uint32_t base = static_cast<uint32_t>(c) * kCoreStride;
        core.dmaEnd = madr + bytes;
        core.dmaAuto = toSpu && (regValue(base + kAdmas) & (1u << c)) != 0u;
        if (core.dmaAuto)
        {
            // Auto-DMA: 1 KB blocks of 256 left samples followed by 256 right samples.
            const uint32_t blocks = bytes / 1024u;
            for (uint32_t b = 0; b < blocks; ++b)
            {
                const uint8_t *block = iopRam + madr + b * 1024u;
                for (uint32_t i = 0; i < 256u; ++i)
                {
                    int16_t left, right;
                    std::memcpy(&left, block + i * 2u, sizeof(left));
                    std::memcpy(&right, block + 512u + i * 2u, sizeof(right));
                    core.memIn.push_back({left, right});
                }
            }
            m_statAdmaFrames += static_cast<uint64_t>(blocks) * 256u;
            // The SPU2 double-buffers 512 frames; the transfer ends once its data is buffered.
            const uint64_t queued = core.memIn.size();
            return queued > kMemInFrames ? (queued - kMemInFrames) * IopCyclesPerSample : 64u;
        }

        const uint32_t halfwords = bytes / 2u;
        if (toSpu)
        {
            for (uint32_t i = 0; i < halfwords; ++i)
            {
                uint16_t value;
                std::memcpy(&value, iopRam + madr + i * 2u, sizeof(value));
                m_ram[(core.tsa + i) & kAddressMask] = value;
            }
        }
        else
        {
            for (uint32_t i = 0; i < halfwords; ++i)
            {
                const uint16_t value = m_ram[(core.tsa + i) & kAddressMask];
                std::memcpy(iopRam + madr + i * 2u, &value, sizeof(value));
            }
        }
        checkIrq(core.tsa, halfwords);
        core.tsa = (core.tsa + halfwords) & kAddressMask;
        setAddressPair(base + kTsa, core.tsa);
        return std::max<uint64_t>(halfwords, 64u);
    }

    void IopSpu2::Core::serialize(StateArchive &state)
    {
        state(voices, endx, statx, tsa, irqPending, noiseCounter, noiseLevel, mvolX, mvolSweep, mvolSweepReg,
              memInPos, out, memIn, dmaEnd, dmaAuto, reverbPos, reverbPhase, reverbIn, reverbOut, reverbHistPos);
    }

    void IopSpu2::serialize(StateArchive &state)
    {
        state.section("spu2");
        state(m_ram, m_regs, m_cores, m_cycle, m_cycleValid, m_irq);
    }
}

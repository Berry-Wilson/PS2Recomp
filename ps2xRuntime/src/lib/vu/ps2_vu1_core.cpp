#include "runtime/ps2_vu1.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "ps2_vu1_detail.h"
#include "runtime/ps2_vu1_options.h"
#include "runtime/ps2_vu1_compiled.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <vector>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <bit>
#include <cfenv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <ps2_log.h>

namespace
{
    // Lowest free slot of a queue with `size` entries, or -1 when full.
    inline int freeSlot(uint32_t validMask, uint32_t size)
    {
        const uint32_t freeMask = ~validMask & ((size >= 32u) ? ~0u : ((1u << size) - 1u));
        return freeMask == 0u ? -1 : std::countr_zero(freeMask);
    }

    constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }
}

void VU1Interpreter::addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (lanes == 0u)
        return;
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
        {
            usage.vfRead[index].lanes |= lanes;
            return;
        }
    }
    if (usage.vfReadCount < usage.vfRead.size())
        usage.vfRead[usage.vfReadCount++] = {reg, lanes};
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}

namespace
{
    bool g_vu1ImmediateWriteback = false;
}

void setVu1ImmediateWriteback(bool enabled)
{
    g_vu1ImmediateWriteback = enabled;
}

namespace
{
    struct CompiledImage
    {
        Vu1CompiledFn fn = nullptr;
        uint32_t statusVerifyMask = 0xFFFu;
        Vu1CompiledFn fastFn = nullptr;
    };

    std::unordered_map<uint64_t, CompiledImage> &compiledImages()
    {
        static std::unordered_map<uint64_t, CompiledImage> images;
        return images;
    }
    bool g_vu1CompiledEnabled = true;
    std::string g_vu1ImageDumpDir;
    std::mutex g_vu1ImageDumpMutex;
    std::set<std::pair<uint64_t, uint32_t>> g_vu1DumpedEntries;
    std::set<uint64_t> g_vu1DumpedImages;

    void dumpVu1Entry(uint64_t hash, const uint8_t *code, uint32_t size, uint32_t pc)
    {
        std::lock_guard<std::mutex> lock(g_vu1ImageDumpMutex);
        if (g_vu1ImageDumpDir.empty() || !g_vu1DumpedEntries.insert({hash, pc}).second)
            return;
        char name[32];
        std::snprintf(name, sizeof(name), "%016llx", static_cast<unsigned long long>(hash));
        const std::filesystem::path base = std::filesystem::path(g_vu1ImageDumpDir) / name;
        if (g_vu1DumpedImages.insert(hash).second)
        {
            std::error_code ec;
            std::filesystem::create_directories(g_vu1ImageDumpDir, ec);
            if (!std::filesystem::exists(base.string() + ".bin"))
            {
                std::ofstream out(base.string() + ".bin", std::ios::binary);
                out.write(reinterpret_cast<const char *>(code), size);
            }
        }
        std::ofstream entries(base.string() + ".entries", std::ios::app);
        entries << std::hex << pc << "\n";
    }
}

void registerVu1CompiledImage(uint64_t imageHash, Vu1CompiledFn fn, uint32_t statusVerifyMask, Vu1CompiledFn fastFn)
{
    compiledImages()[imageHash] = CompiledImage{fn, statusVerifyMask, fastFn};
}

void setVu1ImageDumpDir(const char *directory)
{
    std::lock_guard<std::mutex> lock(g_vu1ImageDumpMutex);
    g_vu1ImageDumpDir = directory ? directory : "";
}

void setVu1CompiledImagesEnabled(bool enabled)
{
    g_vu1CompiledEnabled = enabled;
}

namespace
{
    bool g_vu1CompiledVerify = false;
    // Per thread: VU0 (EE thread) and VU1 (VIF1 worker) can be verified at the same time.
    thread_local bool g_vu1InVerifyShadow = false; // shadow interpreter run: no compiled code, no XGKICK output
    // Verify mode: hashes of the XGKICK packets the compiled run and the interpreter shadow send.
    thread_local std::vector<uint64_t> t_verifyPacketsCompiled, t_verifyPacketsShadow;
    // Verify mode: the shadow interpreter's last FMAC flag writes (pc, MAC), printed on a flag mismatch.
    thread_local uint32_t t_shadowFlagLog[8][2];
    thread_local uint32_t t_shadowFlagCount = 0;
    // PS2X_VU1_STEP_CYCLES=1: advanceTo/flushPipelines step one cycle at a time (as before the
    // event skipping), for comparisons.
    const bool g_vu1StepCycles = []
    {
        const char *env = std::getenv("PS2X_VU1_STEP_CYCLES");
        return env && env[0] == '1';
    }();
    std::atomic<uint32_t> g_vu1VerifyMismatches{0};
    std::atomic<uint64_t> g_vu1VerifiedRuns{0};
}

void setVu1CompiledVerify(bool enabled)
{
    g_vu1CompiledVerify = enabled;
}

bool vu1CompiledFastFloat()
{
    static const bool s_requested = []
    {
        const char *env = std::getenv("PS2X_VU1_FAST_FLOAT");
        const bool on = env && env[0] == '1';
        if (on)
            std::fprintf(stderr, "[vu1] fast float: compiled microprograms skip exact PS2 float handling\n");
        return on;
    }();
    return s_requested && !g_vu1CompiledVerify;
}

namespace
{
    bool g_vu1VerifyIgnoresCycles = false;
}

void setVu1CompiledVerifyIgnoresCycles(bool ignore)
{
    g_vu1VerifyIgnoresCycles = ignore;
}

uint64_t hashVu1CodeImage(const uint8_t *code, uint32_t size)
{
    // FNV-1a over 64-bit words (the image size is a multiple of 8).
    uint64_t hash = 0xCBF29CE484222325ull;
    for (uint32_t offset = 0; offset + 8u <= size; offset += 8u)
    {
        uint64_t word = 0;
        std::memcpy(&word, code + offset, sizeof(word));
        hash ^= word;
        hash *= 0x100000001B3ull;
    }
    return hash;
}

// Whether vuCode is this unit's own micro memory (images are compiled and dumped for those only).
bool VU1Interpreter::runsOwnMicroMemory(const uint8_t *vuCode, uint32_t codeSize, const PS2Memory *memory) const
{
    if (memory == nullptr)
        return false;
    if (m_unit == Unit::VU1)
        return vuCode == memory->getVU1Code() && codeSize == PS2_VU1_CODE_SIZE;
    return vuCode == memory->getVU0Code() && codeSize == PS2_VU0_CODE_SIZE;
}

void VU1Interpreter::refreshCompiledImage(const uint8_t *vuCode, uint32_t codeSize, const PS2Memory *memory)
{
    // VU0 and VU1 images differ in size, so their hashes never collide in the shared registry.
    const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
    if (generation == m_imageGeneration)
        return;
    m_imageGeneration = generation;
    m_imageHash = hashVu1CodeImage(vuCode, codeSize);
    const auto &images = compiledImages();
    const auto image = images.find(m_imageHash);
    m_compiledImage = nullptr;
    if (image != images.end())
        m_compiledImage = reinterpret_cast<const void *>(
            image->second.fastFn && vu1CompiledFastFloat() ? image->second.fastFn : image->second.fn);
}

VU1Interpreter::VU1Interpreter(Unit unit)
    : m_unit(unit)
{
    reset();
}

void VU1Interpreter::resetScheduler()
{
    // Entries outside a pipeline's valid mask already have valid == false (commit clears both),
    // so only pipelines with live entries need clearing; this runs on every program start.
    if (m_flagValidMask != 0u)
        m_flagPipeline = {};
    // Latest-write sequences are only read for the lanes a pending write set when it was
    // queued, so without pending writes the old values are never observed.
    if (m_vfWriteValidMask != 0u)
        m_vfLatestWrite = {};
    if (m_viWriteValidMask != 0u)
        m_viLatestWrite = {};
    if (m_accWriteValidMask != 0u)
        m_accLatestWrite = {};
    m_fdiv = {};
    m_efu = {};
    if (m_storeValidMask != 0u)
        m_storePipeline = {};
    if (m_vfWriteValidMask != 0u)
        m_vfWritePipeline = {};
    if (m_viWriteValidMask != 0u)
        m_viWritePipeline = {};
    if (m_accWriteValidMask != 0u)
        m_accWritePipeline = {};
    m_flagValidMask = 0u;
    m_storeValidMask = 0u;
    m_vfWriteValidMask = 0u;
    m_viWriteValidMask = 0u;
    m_accWriteValidMask = 0u;
    m_nextCommitCycle = ~0ull;
    // Not m_xgkick = {}: that zeroes the 64 KiB packet buffer at every program start, and its
    // bytes are always written before they are read (up to copiedBytes / totalBytes).
    m_xgkick.sourceAddress = 0u;
    m_xgkick.totalBytes = 0u;
    m_xgkick.copiedBytes = 0u;
    m_xgkick.currentTagEnd = 0u;
    m_xgkick.cycleCredit = 0u;
    m_xgkick.issueCycle = 0u;
    m_xgkick.progressCycle = 0u;
    m_xgkick.active = false;
    m_xgkick.currentTagEop = false;
    m_vfReady = {};
    m_viReady = {};
    m_accReady = {};
    m_nextWriteSequence = 0;
    m_efuResourceReady = 0;
    m_workingClip = m_state.clip;
    m_viBranchBackupValue = 0;
    m_viBranchBackupReg = 0;
    m_viBranchBackupValid = false;
    m_stopRequested = false;
    m_pendingHaltD = false;
    m_pendingHaltT = false;
}

void VU1Interpreter::reset()
{
    std::memset(&m_state, 0, sizeof(m_state));
    m_state.vf[0][3] = 1.0f;
    m_state.q = 1.0f;
    m_state.r = 0x3F800000u;
    m_cycle = 0;
    resetScheduler();
}

float VU1Interpreter::broadcast(const float *vf, uint8_t bc)
{
    return normalizeOperand(vf[bc & 3u]);
}

float VU1Interpreter::normalizeOperand(float value) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t exponent = (bits >> 23) & 0xFFu;
    if (exponent == 0u)
    {
        bits &= 0x80000000u;
    }
    else if (exponent == 0xFFu)
    {
        bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
    }
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

float VU1Interpreter::normalizeResult(float value, uint32_t &laneFlags) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    const uint32_t exponent = (bits >> 23) & 0xFFu;

    laneFlags = sign != 0u ? 0x2u : 0u;
    if (magnitude == 0u)
    {
        laneFlags |= 0x1u;
    }
    else if (exponent == 0u)
    {
        laneFlags |= 0x5u;
        bits = sign;
    }
    else if (exponent == 0xFFu)
    {
        laneFlags |= 0x8u;
        bits = sign | 0x7F7FFFFFu;
    }

    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t VU1Interpreter::microAddressMask() const
{
    return m_unit == Unit::VU1 ? 0x3FFFu : 0x0FFFu;
}

int32_t VU1Interpreter::readBranchVi(uint8_t reg) const
{
    if (reg == 0u)
        return 0;
    if (m_viBranchBackupValid &&
        m_viBranchBackupReg == reg)
    {
        return m_viBranchBackupValue;
    }
    return m_state.vi[reg];
}

void VU1Interpreter::recordViWriteForBranch(uint8_t reg, int32_t oldValue)
{
    if (reg == 0u)
        return;
    m_viBranchBackupValue = oldValue;
    m_viBranchBackupReg = reg;
    m_viBranchBackupValid = true;
}

void VU1Interpreter::applyDest(float *dst, const float *result, uint8_t dest)
{
    if (dest & 0x8u)
        dst[0] = result[0];
    if (dest & 0x4u)
        dst[1] = result[1];
    if (dest & 0x2u)
        dst[2] = result[2];
    if (dest & 0x1u)
        dst[3] = result[3];
}

void VU1Interpreter::applyDestAcc(const float *result, uint8_t dest)
{
    applyDest(m_state.acc, result, dest);
}

void VU1Interpreter::normalizeFmacResult(float *result, uint8_t dest,
                                         uint8_t laneFlags[4])
{
    // Single-rounding ops (everything but multiply-accumulate) round toward zero, so a float
    // result that is normal and below FLT_MAX in magnitude means the exact result is in range
    // too: the exact recomputation below would leave the value alone and only report the sign.
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu)) : 0xFFu;
    const bool productSum =
        (op >= 0x08u && op <= 0x0Fu) ||
        op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
        op == 0x29u || op == 0x2Du || op == 0x2Eu ||
        (special >= 0x08u && special <= 0x0Fu) ||
        special == 0x21u || special == 0x23u || special == 0x25u ||
        special == 0x27u || special == 0x29u || special == 0x2Du || special == 0x2Eu;

    for (uint32_t component = 0; component < 4u; ++component)
    {
        laneFlags[component] = 0u;
        if ((dest & laneForComponent(component)) == 0u)
            continue;

        if (!productSum)
        {
            uint32_t bits = 0u;
            std::memcpy(&bits, &result[component], sizeof(bits));
            const uint32_t exponent = (bits >> 23) & 0xFFu;
            if (exponent != 0u && exponent != 0xFFu && (bits & 0x7FFFFFFFu) != 0x7F7FFFFFu)
            {
                laneFlags[component] = (bits & 0x80000000u) != 0u ? 0x2u : 0u;
                continue;
            }
        }

        long double exactResult = 0.0L;
        if (calculateFmacExactResult(component, exactResult))
        {
            laneFlags[component] = normalizeFmacExactResult(result[component], exactResult);
            continue;
        }

        uint32_t flags = 0u;
        result[component] = normalizeResult(result[component], flags);
        laneFlags[component] = static_cast<uint8_t>(flags);
    }
}

bool VU1Interpreter::calculateFmacExactResult(uint32_t component,
                                               long double &result) const
{
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu
                                ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu))
                                : 0xFFu;
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);

    const auto operand = [this](float value)
    {
        return static_cast<long double>(normalizeOperand(value));
    };
    const auto vs = [&](uint32_t lane)
    {
        return operand(m_state.vf[fs][lane]);
    };
    const auto vt = [&](uint32_t lane)
    {
        return operand(m_state.vf[ft][lane]);
    };
    const auto acc = [&](uint32_t lane)
    {
        return operand(m_state.acc[lane]);
    };

    const long double q = operand(m_state.q);
    const long double i = operand(m_state.i);

    if (op < 0x3Cu)
    {
        if (op <= 0x03u)
            result = vs(component) + vt(op & 3u);
        else if (op <= 0x07u)
            result = vs(component) - vt(op & 3u);
        else if (op <= 0x0Bu)
            result = acc(component) + vs(component) * vt(op & 3u);
        else if (op <= 0x0Fu)
            result = acc(component) - vs(component) * vt(op & 3u);
        else if (op >= 0x18u && op <= 0x1Bu)
            result = vs(component) * vt(op & 3u);
        else
        {
            switch (op)
            {
            case 0x1Cu:
                result = vs(component) * q;
                break;
            case 0x1Eu:
                result = vs(component) * i;
                break;
            case 0x20u:
                result = vs(component) + q;
                break;
            case 0x21u:
                result = acc(component) + vs(component) * q;
                break;
            case 0x22u:
                result = vs(component) + i;
                break;
            case 0x23u:
                result = acc(component) + vs(component) * i;
                break;
            case 0x24u:
                result = vs(component) - q;
                break;
            case 0x25u:
                result = acc(component) - vs(component) * q;
                break;
            case 0x26u:
                result = vs(component) - i;
                break;
            case 0x27u:
                result = acc(component) - vs(component) * i;
                break;
            case 0x28u:
                result = vs(component) + vt(component);
                break;
            case 0x29u:
                result = acc(component) + vs(component) * vt(component);
                break;
            case 0x2Au:
                result = vs(component) * vt(component);
                break;
            case 0x2Cu:
                result = vs(component) - vt(component);
                break;
            case 0x2Du:
                result = acc(component) - vs(component) * vt(component);
                break;
            case 0x2Eu:
            {
                static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
                static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
                result = component == 3u
                             ? 0.0L
                             : acc(component) - vs(left[component]) * vt(right[component]);
                break;
            }
            default:
                return false;
            }
        }
        return true;
    }

    if (special <= 0x03u)
        result = vs(component) + vt(special & 3u);
    else if (special <= 0x07u)
        result = vs(component) - vt(special & 3u);
    else if (special <= 0x0Bu)
        result = acc(component) + vs(component) * vt(special & 3u);
    else if (special <= 0x0Fu)
        result = acc(component) - vs(component) * vt(special & 3u);
    else if (special >= 0x18u && special <= 0x1Bu)
        result = vs(component) * vt(special & 3u);
    else
    {
        switch (special)
        {
        case 0x1Cu:
            result = vs(component) * q;
            break;
        case 0x1Eu:
            result = vs(component) * i;
            break;
        case 0x20u:
            result = vs(component) + q;
            break;
        case 0x21u:
            result = acc(component) + vs(component) * q;
            break;
        case 0x22u:
            result = vs(component) + i;
            break;
        case 0x23u:
            result = acc(component) + vs(component) * i;
            break;
        case 0x24u:
            result = vs(component) - q;
            break;
        case 0x25u:
            result = acc(component) - vs(component) * q;
            break;
        case 0x26u:
            result = vs(component) - i;
            break;
        case 0x27u:
            result = acc(component) - vs(component) * i;
            break;
        case 0x28u:
            result = vs(component) + vt(component);
            break;
        case 0x29u:
            result = acc(component) + vs(component) * vt(component);
            break;
        case 0x2Au:
            result = vs(component) * vt(component);
            break;
        case 0x2Cu:
            result = vs(component) - vt(component);
            break;
        case 0x2Du:
            result = acc(component) - vs(component) * vt(component);
            break;
        case 0x2Eu:
        {
            static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
            result = component == 3u
                         ? 0.0L
                         : vs(left[component]) * vt(right[component]);
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

uint8_t VU1Interpreter::normalizeFmacExactResult(float &value,
                                                  long double exactResult) const
{
    const bool negative = std::signbit(exactResult);
    const long double magnitude = std::fabs(exactResult);
    const long double maximum = static_cast<long double>(std::numeric_limits<float>::max());
    const long double minimum = static_cast<long double>(std::numeric_limits<float>::min());
    uint8_t flags = negative ? 0x2u : 0u;

    uint32_t bits = negative ? 0x80000000u : 0u;
    if (magnitude == 0.0L)
    {
        flags |= 0x1u;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude > maximum)
    {
        flags |= 0x8u;
        bits |= 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude < minimum)
    {
        flags |= 0x5u;
        std::memcpy(&value, &bits, sizeof(value));
    }

    return flags;
}

uint32_t VU1Interpreter::calculateFmacProductSticky(uint8_t dest) const
{
    uint32_t extraSticky = 0u;
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu)) : 0xFFu;
    const bool productSum =
        (op >= 0x08u && op <= 0x0Fu) ||
        op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
        op == 0x29u || op == 0x2Du || op == 0x2Eu ||
        (special >= 0x08u && special <= 0x0Fu) ||
        special == 0x21u || special == 0x23u || special == 0x25u ||
        special == 0x27u || special == 0x29u || special == 0x2Du;
    if (!productSum)
        return 0u;

    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;
        static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
        static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
        const uint8_t leftComponent = op == 0x2Eu ? crossLeft[component] : static_cast<uint8_t>(component);
        const float left = normalizeOperand(m_state.vf[fs][leftComponent]);
        float right = 0.0f;
        if ((op >= 0x08u && op <= 0x0Fu) || (special >= 0x08u && special <= 0x0Fu))
        {
            right = normalizeOperand(m_state.vf[ft][(op >= 0x08u && op <= 0x0Fu ? op : special) & 3u]);
        }
        else if (op == 0x21u || op == 0x25u || special == 0x21u || special == 0x25u)
        {
            right = normalizeOperand(m_state.q);
        }
        else if (op == 0x23u || op == 0x27u || special == 0x23u || special == 0x27u)
        {
            right = normalizeOperand(m_state.i);
        }
        else if (op == 0x2Eu)
        {
            right = normalizeOperand(m_state.vf[ft][crossRight[component]]);
        }
        else
        {
            right = normalizeOperand(m_state.vf[ft][component]);
        }

        float product = left * right;
        const long double exactProduct = static_cast<long double>(left) * static_cast<long double>(right);
        const uint8_t productFlags = normalizeFmacExactResult(product, exactProduct);
        // Product-sum instructions report Z/S/U/O from the add/subtract result
        // as current flags, while every product condition accumulates into the
        // corresponding sticky flag.
        extraSticky |= productFlags & 0xFu;
    }
    return extraSticky;
}

void VU1Interpreter::updateFmacFlags(const uint8_t laneFlags[4], uint8_t dest,
                                     uint32_t extraSticky)
{
    if (dest == 0u)
        return;
    if (g_vu1InVerifyShadow)
    {
        uint32_t lane0 = 0u;
        for (uint32_t component = 0; component < 4u; ++component)
            if ((dest & laneForComponent(component)) != 0u && (laneFlags[component] & 1u) != 0u)
                lane0 |= laneForComponent(component);
        t_shadowFlagLog[t_shadowFlagCount & 7u][0] = m_state.pc;
        t_shadowFlagLog[t_shadowFlagCount & 7u][1] = lane0;
        ++t_shadowFlagCount;
    }

    uint32_t mac = 0u;
    uint32_t status = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        const uint8_t lane = laneForComponent(component);
        if ((dest & lane) == 0u)
            continue;

        const uint32_t flags = laneFlags[component];
        if ((flags & 0x1u) != 0u)
            mac |= lane;
        if ((flags & 0x2u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 4;
        if ((flags & 0x4u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 8;
        if ((flags & 0x8u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 12;
        status |= flags;
    }

    const int slot = freeFlagSlot();
    if (slot < 0)
    {
        reportReservedInstruction(true, 0xFFFFFFFFu);
        return;
    }
    m_flagValidMask |= 1u << slot;
    FlagPipelineEntry *entry = &m_flagPipeline[static_cast<size_t>(slot)];
    *entry = {};
    entry->valid = true;
    entry->issueCycle = m_cycle;
    entry->readyCycle = m_cycle + kFmacLatency;
    m_nextCommitCycle = std::min(m_nextCommitCycle, entry->readyCycle);
    entry->mac = mac;
    entry->status = status;
    entry->extraSticky = extraSticky;
    entry->writesMac = true;
    entry->writesStatus = true;
}

void VU1Interpreter::applyFmacDest(float *dst, float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDest(dst, result, dest);
}

void VU1Interpreter::applyFmacDestAcc(float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDestAcc(result, dest);
}

void VU1Interpreter::queueFsset(uint16_t immediate)
{
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (entry.valid && entry.issueCycle == m_cycle)
            entry.writesStatus = false;
    }

    if (const int slot = freeFlagSlot(); slot >= 0)
    {
        m_flagValidMask |= 1u << slot;
        FlagPipelineEntry &entry = m_flagPipeline[static_cast<size_t>(slot)];
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            m_nextCommitCycle = std::min(m_nextCommitCycle, entry.readyCycle);
            entry.status = static_cast<uint32_t>(immediate) & 0xFC0u;
            entry.writesSticky = true;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFEu);
}

void VU1Interpreter::queueClip(uint32_t clip)
{
    m_workingClip = ((m_workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
    if (const int slot = freeFlagSlot(); slot >= 0)
    {
        m_flagValidMask |= 1u << slot;
        FlagPipelineEntry &entry = m_flagPipeline[static_cast<size_t>(slot)];
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            m_nextCommitCycle = std::min(m_nextCommitCycle, entry.readyCycle);
            entry.clip = m_workingClip;
            entry.writesClip = true;
            return;
        }
    }
    reportReservedInstruction(true, 0xFFFFFFFDu);
}

void VU1Interpreter::queueFcset(uint32_t clip)
{
    m_workingClip = clip & 0xFFFFFFu;
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (entry.valid && entry.issueCycle == m_cycle)
            entry.writesClip = false;
    }
    if (const int slot = freeFlagSlot(); slot >= 0)
    {
        m_flagValidMask |= 1u << slot;
        FlagPipelineEntry &entry = m_flagPipeline[static_cast<size_t>(slot)];
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            m_nextCommitCycle = std::min(m_nextCommitCycle, entry.readyCycle);
            entry.clip = m_workingClip;
            entry.writesClip = true;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFAu);
}

void VU1Interpreter::queueQ(float value, uint32_t latency, uint32_t statusDi)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    m_fdiv.valid = true;
    m_fdiv.readyCycle = m_cycle + latency;
    m_nextCommitCycle = std::min(m_nextCommitCycle, m_fdiv.readyCycle);
    m_fdiv.value = value;
    m_fdiv.statusDi = statusDi & 0x30u;
}

void VU1Interpreter::queueP(float value, uint32_t latency)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    for (ScalarPipelineEntry &entry : m_efu)
    {
        if (!entry.valid)
        {
            entry.valid = true;
            entry.readyCycle = m_cycle + latency;
            m_nextCommitCycle = std::min(m_nextCommitCycle, entry.readyCycle);
            entry.value = value;
            // EFU throughput is one cycle shorter than result visibility.
            m_efuResourceReady = m_cycle + (latency > 0u ? latency - 1u : 0u);
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF9u);
}

void VU1Interpreter::queueStore(uint32_t address, const uint32_t words[4], uint8_t laneMask)
{
    if (const int slot = freeSlot(m_storeValidMask, kMaxPendingStores); slot >= 0)
    {
        m_storeValidMask |= 1u << slot;
        PendingStore &store = m_storePipeline[static_cast<size_t>(slot)];
        {
            store.valid = true;
            store.readyCycle = m_cycle + 1u;
            m_nextCommitCycle = std::min(m_nextCommitCycle, store.readyCycle);
            store.address = address;
            store.laneMask = laneMask;
            std::copy(words, words + 4, store.words.begin());
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFCu);
}

void VU1Interpreter::queueVfWrite(uint8_t reg, uint8_t laneMask,
                                  const float value[4], uint32_t latency)
{
    if (reg == 0u || laneMask == 0u)
        return;
    if (const int slot = freeSlot(m_vfWriteValidMask, kMaxPendingVfWrites); slot >= 0)
    {
        m_vfWriteValidMask |= 1u << slot;
        PendingVfWrite &write = m_vfWritePipeline[static_cast<size_t>(slot)];
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            m_nextCommitCycle = std::min(m_nextCommitCycle, write.readyCycle);
            write.sequence = ++m_nextWriteSequence;
            write.reg = reg;
            write.laneMask = laneMask;
            std::copy(value, value + 4, write.value.begin());
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((laneMask & laneForComponent(component)) != 0u)
                    m_vfLatestWrite[reg][component] = write.sequence;
            }
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF7u);
}

void VU1Interpreter::queueViWrite(uint8_t reg, int32_t value, uint32_t latency)
{
    if (reg == 0u)
        return;
    if (const int slot = freeSlot(m_viWriteValidMask, kMaxPendingViWrites); slot >= 0)
    {
        m_viWriteValidMask |= 1u << slot;
        PendingViWrite &write = m_viWritePipeline[static_cast<size_t>(slot)];
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            m_nextCommitCycle = std::min(m_nextCommitCycle, write.readyCycle);
            write.sequence = ++m_nextWriteSequence;
            write.reg = reg;
            write.value = value;
            m_viLatestWrite[reg] = write.sequence;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF6u);
}

void VU1Interpreter::queueAccWrite(uint8_t laneMask, const float value[4], uint32_t latency)
{
    if (laneMask == 0u)
        return;
    if (const int slot = freeSlot(m_accWriteValidMask, kMaxPendingAccWrites); slot >= 0)
    {
        m_accWriteValidMask |= 1u << slot;
        PendingAccWrite &write = m_accWritePipeline[static_cast<size_t>(slot)];
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            m_nextCommitCycle = std::min(m_nextCommitCycle, write.readyCycle);
            write.sequence = ++m_nextWriteSequence;
            write.laneMask = laneMask;
            std::copy(value, value + 4, write.value.begin());
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((laneMask & laneForComponent(component)) != 0u)
                    m_accLatestWrite[component] = write.sequence;
            }
            return;
        }
    }
    reportReservedInstruction(true, 0xFFFFFFF5u);
}

int VU1Interpreter::freeFlagSlot()
{
    int slot = freeSlot(m_flagValidMask, kMaxFlagEntries);
    if (slot < 0 && m_cycle >= m_nextCommitCycle)
    {
        commitReadyPipelinesNow();
        slot = freeSlot(m_flagValidMask, kMaxFlagEntries);
    }
    return slot;
}

void VU1Interpreter::commitReadyPipelines()
{
    if (m_cycle < m_nextCommitCycle)
        return;
    commitReadyPipelinesNow();
}

// Commits every queued entry whose readyCycle has been reached and recomputes
// m_nextCommitCycle from what remains. Flags, Q and P commit in the order they became ready:
// compiled code commits lazily (only before something can read them), so entries from several
// cycles can be due at once. Entries due in the same cycle keep the fixed order (flags by slot,
// then Q, then P); the other queues follow.
void VU1Interpreter::commitReadyPipelinesNow()
{
    uint64_t next = ~0ull;

    // Due flag entries, sorted once by (readyCycle, slot): the same order as picking the
    // earliest (lowest slot on ties) again before every commit, without rescanning the queue.
    int dueFlags[kMaxFlagEntries];
    uint32_t dueCount = 0u;
    for (uint32_t mask = m_flagValidMask; mask != 0u; mask &= mask - 1u)
    {
        const int slot = std::countr_zero(mask);
        const uint64_t ready = m_flagPipeline[static_cast<size_t>(slot)].readyCycle;
        if (ready > m_cycle)
            continue;
        uint32_t at = dueCount++;
        while (at > 0u && m_flagPipeline[static_cast<size_t>(dueFlags[at - 1u])].readyCycle > ready)
        {
            dueFlags[at] = dueFlags[at - 1u];
            --at;
        }
        dueFlags[at] = slot;
    }
    uint32_t nextDue = 0u;

    for (;;)
    {
        uint64_t best = ~0ull;
        int kind = -1;
        int index = -1;
        if (nextDue < dueCount)
        {
            index = dueFlags[nextDue];
            best = m_flagPipeline[static_cast<size_t>(index)].readyCycle;
            kind = 0;
        }
        if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle && m_fdiv.readyCycle < best)
        {
            best = m_fdiv.readyCycle;
            kind = 1;
        }
        for (size_t i = 0; i < m_efu.size(); ++i)
        {
            if (m_efu[i].valid && m_efu[i].readyCycle <= m_cycle && m_efu[i].readyCycle < best)
            {
                best = m_efu[i].readyCycle;
                kind = 2;
                index = static_cast<int>(i);
            }
        }
        if (kind < 0)
            break;
        if (kind == 1)
        {
            m_state.q = m_fdiv.value;
            const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
            m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
            m_fdiv = {};
            continue;
        }
        if (kind == 2)
        {
            m_state.p = m_efu[static_cast<size_t>(index)].value;
            m_efu[static_cast<size_t>(index)] = {};
            continue;
        }
        const int slot = index;
        ++nextDue;
        FlagPipelineEntry &entry = m_flagPipeline[static_cast<size_t>(slot)];

        if (entry.writesMac)
            m_state.mac = entry.mac;
        if (entry.writesStatus)
        {
            const uint32_t current = entry.status & 0xFu;
            m_state.status = (m_state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
        }
        if (entry.writesSticky)
        {
            m_state.status = (m_state.status & 0x03Fu) | (entry.status & 0xFC0u);
        }
        if (entry.writesClip)
            m_state.clip = entry.clip;
        entry.valid = false;
        m_flagValidMask &= ~(1u << slot);
    }
    for (uint32_t mask = m_flagValidMask; mask != 0u; mask &= mask - 1u)
        next = std::min(next, m_flagPipeline[static_cast<size_t>(std::countr_zero(mask))].readyCycle);
    if (m_fdiv.valid)
        next = std::min(next, m_fdiv.readyCycle);
    for (const ScalarPipelineEntry &entry : m_efu)
        if (entry.valid)
            next = std::min(next, entry.readyCycle);

    for (uint32_t mask = m_storeValidMask; mask != 0u; mask &= mask - 1u)
    {
        const int slot = std::countr_zero(mask);
        PendingStore &store = m_storePipeline[static_cast<size_t>(slot)];
        if (store.readyCycle > m_cycle)
        {
            next = std::min(next, store.readyCycle);
            continue;
        }
        if (m_activeVuData && store.address + 16u <= m_activeVuDataSize)
        {
            // Stores land at the start of a cycle, before PATH1 reads its qword for that cycle.
            if (m_xgkick.active && m_cycle > 0u)
            {
                catchUpXgkick(m_cycle - 1u);
                m_xgkick.extentValid = false;
            }
            uint32_t oldWords[4]{};
            std::memcpy(oldWords, m_activeVuData + store.address, sizeof(oldWords));
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((store.laneMask & laneForComponent(component)) != 0u)
                    oldWords[component] = store.words[component];
            }
            std::memcpy(m_activeVuData + store.address, oldWords, sizeof(oldWords));
        }
        store.valid = false;
        m_storeValidMask &= ~(1u << slot);
    }

    for (uint32_t mask = m_vfWriteValidMask; mask != 0u; mask &= mask - 1u)
    {
        const int slot = std::countr_zero(mask);
        PendingVfWrite &write = m_vfWritePipeline[static_cast<size_t>(slot)];
        if (write.readyCycle > m_cycle)
        {
            next = std::min(next, write.readyCycle);
            continue;
        }
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((write.laneMask & laneForComponent(component)) != 0u &&
                m_vfLatestWrite[write.reg][component] == write.sequence)
            {
                m_state.vf[write.reg][component] = write.value[component];
            }
        }
        write.valid = false;
        m_vfWriteValidMask &= ~(1u << slot);
    }

    for (uint32_t mask = m_viWriteValidMask; mask != 0u; mask &= mask - 1u)
    {
        const int slot = std::countr_zero(mask);
        PendingViWrite &write = m_viWritePipeline[static_cast<size_t>(slot)];
        if (write.readyCycle > m_cycle)
        {
            next = std::min(next, write.readyCycle);
            continue;
        }
        if (m_viLatestWrite[write.reg] == write.sequence)
            m_state.vi[write.reg] = static_cast<int16_t>(write.value);
        write.valid = false;
        m_viWriteValidMask &= ~(1u << slot);
    }

    for (uint32_t mask = m_accWriteValidMask; mask != 0u; mask &= mask - 1u)
    {
        const int slot = std::countr_zero(mask);
        PendingAccWrite &write = m_accWritePipeline[static_cast<size_t>(slot)];
        if (write.readyCycle > m_cycle)
        {
            next = std::min(next, write.readyCycle);
            continue;
        }
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((write.laneMask & laneForComponent(component)) != 0u &&
                m_accLatestWrite[component] == write.sequence)
            {
                m_state.acc[component] = write.value[component];
            }
        }
        write.valid = false;
        m_accWriteValidMask &= ~(1u << slot);
    }

    m_nextCommitCycle = next;
}

void VU1Interpreter::progressXgkick()
{
    catchUpXgkick(m_cycle);
}

// PATH1 moves one qword every two cycles. Applying several cycles at once gives the same packet
// as stepping them one by one as long as nothing writes VU data memory in between: callers catch
// up before a store becomes visible (commitReadyPipelinesNow, compiled stores), before asking
// whether PATH1 is still busy, and when a run returns.
void VU1Interpreter::catchUpXgkick(uint64_t targetCycle)
{
    if (!m_xgkick.active || !m_activeVuData || m_activeVuDataSize == 0u)
        return;
    if (targetCycle <= m_xgkick.progressCycle)
        return;

    const uint64_t elapsed = targetCycle - m_xgkick.progressCycle;
    m_xgkick.progressCycle = targetCycle;
    // More credit than a whole packet buffer needs is never used.
    constexpr uint64_t kMaxCredit = 2ull * (XgkickPipeline::kBufferSize / 16u) + 2u;
    m_xgkick.cycleCredit = static_cast<uint32_t>(std::min<uint64_t>(m_xgkick.cycleCredit + elapsed, kMaxCredit));

    // VU data memory sizes are powers of two; wrap with a mask instead of a division per qword.
    const uint32_t size = m_activeVuDataSize;
    const bool pow2 = (size & (size - 1u)) == 0u;
    auto wrap = [&](uint32_t address) { return pow2 ? (address & (size - 1u)) : (address % size); };
    // Copies `bytes` (a multiple of 16) from the packet's source in VU memory.
    auto copy = [&](uint32_t bytes)
    {
        while (bytes != 0u)
        {
            const uint32_t source = wrap(m_xgkick.sourceAddress + m_xgkick.copiedBytes);
            const uint32_t chunk = std::min(bytes, size - source);
            std::memcpy(m_xgkick.packet.data() + m_xgkick.copiedBytes, m_activeVuData + source, chunk);
            m_xgkick.copiedBytes += chunk;
            bytes -= chunk;
        }
    };

    // One qword per two cycles: one step per GIFtag (the tag, then as much of its data as is due).
    while (m_xgkick.active && m_xgkick.cycleCredit >= 2u)
    {
        if (m_xgkick.currentTagEnd == 0u)
        {
            if (m_xgkick.copiedBytes > XgkickPipeline::kBufferSize - 16u)
            {
                reportReservedInstruction(false, 0xFFFFFFFBu);
                m_xgkick.active = false;
                return;
            }
            const uint32_t qwordOffset = m_xgkick.copiedBytes;
            m_xgkick.cycleCredit -= 2u;
            copy(16u);

            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data() + qwordOffset, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else if (format == 2u)
                tagBytes += static_cast<uint64_t>(nloop) * 16u;
            else
            {
                reportReservedInstruction(false, 0xFFFFFFF8u);
                m_xgkick.active = false;
                return;
            }

            if (tagBytes > XgkickPipeline::kBufferSize - qwordOffset)
            {
                reportReservedInstruction(false, 0xFFFFFFFBu);
                m_xgkick.active = false;
                return;
            }
            m_xgkick.currentTagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
            m_xgkick.currentTagEop = ((tagLo >> 15) & 1u) != 0u;
            if (m_xgkick.currentTagEop)
                m_xgkick.totalBytes = m_xgkick.currentTagEnd;
        }
        else
        {
            // currentTagEnd was bounds-checked against the packet buffer when the tag was read.
            const uint32_t remainingQw = (m_xgkick.currentTagEnd - m_xgkick.copiedBytes) / 16u;
            const uint32_t qwords = std::min(m_xgkick.cycleCredit / 2u, remainingQw);
            m_xgkick.cycleCredit -= qwords * 2u;
            copy(qwords * 16u);
        }

        if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
        {
            if (m_xgkick.currentTagEop)
                finishXgkick();
            else
            {
                // The next transferred qword is another GIFtag.
                m_xgkick.currentTagEnd = 0u;
                m_xgkick.currentTagEop = false;
            }
        }
    }
}

void VU1Interpreter::finishXgkick()
{
    if (!m_xgkick.active)
        return;
    if (g_vu1CompiledVerify)
    {
        uint64_t hash = 1469598103934665603ull ^ m_xgkick.totalBytes; // FNV-1a
        for (uint32_t i = 0; i < m_xgkick.totalBytes; ++i)
            hash = (hash ^ m_xgkick.packet[i]) * 1099511628211ull;
        (g_vu1InVerifyShadow ? t_verifyPacketsShadow : t_verifyPacketsCompiled).push_back(hash);
    }
    if (g_vu1InVerifyShadow)
    {
        m_xgkick.active = false;
        return;
    }

    if (m_activeMemory)
        m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), m_xgkick.totalBytes);
    else if (m_activeGs)
        m_activeGs->processGIFPacket(m_xgkick.packet.data(), m_xgkick.totalBytes);
    m_xgkick.active = false;
}

void VU1Interpreter::startXgkick(uint32_t qwordAddress)
{
    if (m_unit != Unit::VU1 || !m_activeVuData || m_activeVuDataSize < 16u)
        return;

    const uint32_t sourceAddress = (qwordAddress * 16u) % m_activeVuDataSize;
    // Reset the bookkeeping only: clearing the 64 KiB packet buffer on every XGKICK is
    // expensive, and only bytes copied by this kick are ever read back.
    m_xgkick.totalBytes = 0u;
    m_xgkick.copiedBytes = 0u;
    m_xgkick.currentTagEnd = 0u;
    m_xgkick.currentTagEop = false;
    m_xgkick.active = true;
    m_xgkick.sourceAddress = sourceAddress;
    m_xgkick.cycleCredit = 1u; // XGKICK's issue cycle counts toward PATH1.
    m_xgkick.issueCycle = m_cycle;
    m_xgkick.progressCycle = m_cycle;
    m_xgkick.extentValid = false;
}

void VU1Interpreter::computeXgkickExtent()
{
    m_xgkick.extentValid = true;
    m_xgkick.extentEop = false;
    m_xgkick.extentBytes = XgkickPipeline::kBufferSize; // conservative unless an EOP tag is found
    uint32_t offset = 0u;
    while (offset + 16u <= XgkickPipeline::kBufferSize)
    {
        uint64_t tagLo = 0;
        if (offset + 16u <= m_xgkick.copiedBytes)
            std::memcpy(&tagLo, m_xgkick.packet.data() + offset, sizeof(tagLo));
        else
            std::memcpy(&tagLo, m_activeVuData + (m_xgkick.sourceAddress + offset) % m_activeVuDataSize, sizeof(tagLo));
        const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
        const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
        if (nreg == 0u)
            nreg = 16u;
        uint64_t tagBytes = 16u;
        if (format == 0u)
            tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
        else if (format == 1u)
            tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
        else if (format == 2u)
            tagBytes += static_cast<uint64_t>(nloop) * 16u;
        else
            return;
        if (tagBytes > XgkickPipeline::kBufferSize - offset)
            return;
        offset += static_cast<uint32_t>(tagBytes);
        if (((tagLo >> 15) & 1u) != 0u)
        {
            m_xgkick.extentBytes = offset;
            m_xgkick.extentEop = true;
            return;
        }
    }
}

void VU1Interpreter::advanceOneCycle()
{
    ++m_cycle;
    m_state.cycles = m_cycle;
    // LSU commits become visible at the cycle boundary before PATH1 consumes
    // its next qword from VU memory.
    commitReadyPipelines();
    progressXgkick();
}

// Same as calling advanceOneCycle until targetCycle: between two pipeline events
// (m_nextCommitCycle) nothing commits, and PATH1 progress is caught up lazily (stores that hit
// the unread packet catch it up first, see commitReadyPipelinesNow).
void VU1Interpreter::advanceTo(uint64_t targetCycle)
{
    // The verify shadow keeps stepping cycle by cycle, so verify mode checks the skipping too.
    if (g_vu1InVerifyShadow || g_vu1StepCycles)
    {
        while (m_cycle < targetCycle)
            advanceOneCycle();
        return;
    }
    while (m_cycle < targetCycle)
    {
        m_cycle = std::min(targetCycle, std::max(m_cycle + 1u, m_nextCommitCycle));
        m_state.cycles = m_cycle;
        commitReadyPipelines();
    }
    progressXgkick();
}

// The cycle at which PATH1 finishes the current packet, as stepping it would reach: the issue
// cycle counts as one credit and each qword takes two, so qword k arrives at issue + 2k - 1.
// Falls back to the next cycle while the packet's length is not known.
uint64_t VU1Interpreter::xgkickDoneCycle()
{
    catchUpXgkick(m_cycle);
    if (!m_xgkick.active)
        return m_cycle;
    if (!m_xgkick.extentValid)
        computeXgkickExtent();
    if (!m_xgkick.extentEop)
        return m_cycle + 1u;
    const uint64_t done = m_xgkick.issueCycle + 2ull * (m_xgkick.extentBytes / 16u) - 1u;
    return std::max(done, m_cycle + 1u);
}

bool VU1Interpreter::pipelinesPending() const
{
    if (m_fdiv.valid || m_xgkick.active)
        return true;
    for (const ScalarPipelineEntry &entry : m_efu)
        if (entry.valid)
            return true;
    return (m_flagValidMask | m_storeValidMask | m_vfWriteValidMask | m_viWriteValidMask | m_accWriteValidMask) != 0u;
}

void VU1Interpreter::flushPipelines()
{
    while (pipelinesPending())
    {
        if (g_vu1InVerifyShadow || g_vu1StepCycles)
            advanceOneCycle();
        else
            advanceTo(m_xgkick.active ? xgkickDoneCycle() : m_cycle + 1u);
    }
}

uint64_t VU1Interpreter::calculatePairReadyCycle(const DecodedInstructionPair &decoded) const
{
    uint64_t ready = m_cycle;
    const InstructionUsage *usages[2] = {
        &decoded.upperUsage,
        &decoded.lowerUsage};
    for (const InstructionUsage *usage : usages)
    {
        if (!usage)
            continue;
        for (uint32_t index = 0; index < usage->vfReadCount; ++index)
        {
            const VfAccess &access = usage->vfRead[index];
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((access.lanes & laneForComponent(component)) != 0u)
                    ready = std::max(ready, m_vfReady[access.reg][component]);
            }
        }
        for (uint32_t viMask = usage->viRead & 0xFFFEu; viMask != 0u; viMask &= viMask - 1u)
            ready = std::max(ready, m_viReady[static_cast<size_t>(std::countr_zero(viMask))]);
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((usage->accRead & laneForComponent(component)) != 0u)
                ready = std::max(ready, m_accReady[component]);
        }
    }

    if (decoded.lowerUsage.pipeline == PipelineFdiv && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.pipeline == PipelineEfu)
        ready = std::max(ready, m_efuResourceReady);
    if (decoded.lowerUsage.waitQ && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.waitP)
    {
        for (const ScalarPipelineEntry &entry : m_efu)
            if (entry.valid)
                ready = std::max(ready, entry.readyCycle);
    }
    if (decoded.lowerUsage.pipeline == PipelineXgkick && m_xgkick.active)
        ready = std::max(ready, m_cycle + 1u);
    return ready;
}

void VU1Interpreter::markPairWrites(const DecodedInstructionPair &decoded)
{
    const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
    if (lowerWrite.reg != 0u &&
        decoded.suppressedLowerVf != lowerWrite.reg)
    {
        const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                     ? decoded.lowerUsage.vfLatency
                                     : decoded.lowerUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((lowerWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[lowerWrite.reg][component] = m_cycle + latency;
        }
    }

    const VfAccess upperWrite = decoded.upperUsage.vfWrite;
    if (upperWrite.reg != 0u)
    {
        const uint32_t latency = decoded.upperUsage.vfLatency != 0u
                                     ? decoded.upperUsage.vfLatency
                                     : decoded.upperUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((upperWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[upperWrite.reg][component] = m_cycle + latency;
        }
    }

    for (uint32_t reg = 1; reg < m_viReady.size(); ++reg)
    {
        if ((decoded.lowerUsage.viWrite & (1u << reg)) != 0u)
            m_viReady[reg] = m_cycle + (decoded.lowerUsage.viLatency != 0u ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency);
    }
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((decoded.upperUsage.accWrite & laneForComponent(component)) != 0u)
            m_accReady[component] = m_cycle + kAccForwardLatency;
    }
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    InstructionUsage usage;
    usage.pipeline = PipelineFmac;
    usage.latency = kFmacLatency;

    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t dest = DEST(upper);
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const uint8_t fd = FD(upper);

    if (op <= 0x2Fu)
    {
        addVfRead(usage, fs, dest);
        addVfWrite(usage, fd, dest);
        if (op <= 0x1Bu)
            addVfRead(usage, ft, laneForComponent(op & 3u));
        else if (op >= 0x28u)
            addVfRead(usage, ft, op == 0x2Eu ? 0xEu : dest);
        if (op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
            op == 0x0Cu || op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
            op == 0x29u || op == 0x2Du || op == 0x2Eu)
        {
            usage.accRead = dest;
        }
        return usage;
    }

    if (op >= 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        const bool writesAcc =
            special <= 0x0Fu ||
            (special >= 0x18u && special <= 0x1Cu) ||
            special == 0x1Eu ||
            (special >= 0x20u && special <= 0x2Au) ||
            (special >= 0x2Cu && special <= 0x2Eu);
        if (writesAcc)
        {
            addVfRead(usage, fs, dest);
            if (special <= 0x1Bu)
                addVfRead(usage, ft, laneForComponent(special & 3u));
            else if ((special >= 0x28u && special <= 0x2Eu))
                addVfRead(usage, ft, special == 0x2Eu ? 0xEu : dest);
            usage.accWrite = dest;
            if ((special >= 0x08u && special <= 0x0Fu) ||
                special == 0x21u || special == 0x23u || special == 0x25u ||
                special == 0x27u || special == 0x29u || special == 0x2Du)
            {
                usage.accRead = dest;
            }
        }
        else if (special >= 0x10u && special <= 0x17u)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Du)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Fu)
        {
            addVfRead(usage, fs, 0xEu);
            addVfRead(usage, ft, 0x1u);
            usage.writesClip = true;
        }
        else if (special != 0x2Fu && special != 0x30u)
        {
            usage.reserved = true;
        }
        return usage;
    }

    usage.reserved = true;
    return usage;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    InstructionUsage usage;
    if (lower == 0u || lower == 0x8000033Cu)
        return usage;

    const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
    const uint8_t vfT = FT(lower);
    const uint8_t vfS = FS(lower);
    const uint8_t viT = VIT(lower);
    const uint8_t viS = VIS(lower);
    const uint8_t viD = VID(lower);
    const uint8_t dest = DEST(lower);
    auto readVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viRead |= static_cast<uint16_t>(1u << reg);
    };
    auto writeVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viWrite |= static_cast<uint16_t>(1u << reg);
    };

    switch (opHi)
    {
    case 0x00:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        return usage;
    case 0x01:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viT);
        addVfRead(usage, vfS, dest);
        return usage;
    case 0x04:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x05:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x08:
    case 0x09:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x10:
    case 0x12:
    case 0x13:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(1u);
        return usage;
    case 0x11:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        usage.writesClip = true;
        return usage;
    case 0x14:
    case 0x16:
    case 0x17:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x15:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        return usage;
    case 0x18:
    case 0x1A:
    case 0x1B:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x1C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(viT);
        return usage;
    case 0x20:
        usage.pipeline = PipelineBranch;
        return usage;
    case 0x21:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x24:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x25:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x28:
    case 0x29:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x2F:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x40:
        break;
    default:
        usage.reserved = true;
        return usage;
    }

    const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        readVi(viT);
        writeVi(viD);
        return usage;
    }
    if (direct == 0x32u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    }
    if (direct < 0x3Cu)
    {
        usage.reserved = true;
        return usage;
    }

    const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
    switch (special)
    {
    case 0x30:
    case 0x31:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfRead(usage, vfS, special == 0x31u ? 0xFu : dest);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x34:
    case 0x36:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        usage.viLatency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x35:
    case 0x37:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viT);
        writeVi(viT);
        addVfRead(usage, vfS, dest);
        break;
    case 0x38:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x39:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3A:
        usage.pipeline = PipelineFdiv;
        usage.latency = 13u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3B:
        usage.pipeline = PipelineFdiv;
        usage.waitQ = true;
        break;
    case 0x3C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        writeVi(viT);
        break;
    case 0x3D:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x3E:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        break;
    case 0x3F:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        break;
    case 0x40:
    case 0x41:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x42:
    case 0x43:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x64:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x68:
    case 0x69:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        break;
    case 0x6C:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineXgkick;
        usage.latency = 2u;
        readVi(viS);
        break;
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:
    case 0x7E:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        switch (special)
        {
        case 0x70:
            usage.latency = 11u;
            break;
        case 0x71:
        case 0x72:
        case 0x79:
            usage.latency = 18u;
            break;
        case 0x73:
            usage.latency = 24u;
            break;
        case 0x74:
        case 0x75:
        case 0x7D:
            usage.latency = 54u;
            break;
        case 0x76:
        case 0x78:
        case 0x7A:
            usage.latency = 12u;
            break;
        case 0x7C:
            usage.latency = 29u;
            break;
        case 0x7E:
            usage.latency = 44u;
            break;
        default:
            break;
        }
        if (special >= 0x70u && special <= 0x73u)
            addVfRead(usage, vfS, 0xEu);
        else if (special == 0x74u)
            addVfRead(usage, vfS, 0xCu);
        else if (special == 0x75u)
            addVfRead(usage, vfS, 0xAu);
        else if (special == 0x76u)
            addVfRead(usage, vfS, 0xFu);
        else
            addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x7B:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        usage.waitP = true;
        break;
    default:
        usage.reserved = true;
        break;
    }
    return usage;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    DecodedInstructionPair decoded;
    std::memcpy(&decoded.lower, vuCode + pc, sizeof(decoded.lower));
    std::memcpy(&decoded.upper, vuCode + pc + sizeof(decoded.lower), sizeof(decoded.upper));
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower);

    const uint8_t upperWriteReg = decoded.upperUsage.vfWrite.reg;
    if (upperWriteReg != 0u && (vfReadLanes(decoded.lowerUsage, upperWriteReg) != 0u || decoded.lowerUsage.vfWrite.reg == upperWriteReg))
    {
        decoded.upperVfShadowReg = upperWriteReg;
        if (decoded.lowerUsage.vfWrite.reg == upperWriteReg)
            decoded.suppressedLowerVf = upperWriteReg;
    }
    return decoded;
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    for (uint32_t i = 0; i < pairCount; ++i)
        m_decodedCodeCache[i] = decodeInstructionPair(vuCode, i * 8u);

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_decodedCodeCacheValid = true;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::getDecodedInstructionPairForPc(
    const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory, uint32_t pc)
{
    if ((pc & 7u) != 0u)
        return decodeInstructionPair(vuCode, pc);

    const bool trackedVu1Code = memory != nullptr &&
                                ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                 (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (!trackedVu1Code)
        return decodeInstructionPair(vuCode, pc);

    const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
    if (!m_decodedCodeCacheValid ||
        m_cachedVuCode != vuCode ||
        m_cachedMemory != memory ||
        m_cachedCodeSize != codeSize ||
        m_cachedCodeGeneration != generation)
    {
        rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
    }
    const uint32_t pairIndex = pc / 8u;
    if (pairIndex >= kMaxDecodedPairs)
        return decodeInstructionPair(vuCode, pc);
    return m_decodedCodeCache[pairIndex];
}

void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instruction)
{
    RUNTIME_ERROR(
        "[VU" << (m_unit == Unit::VU1 ? "1" : "0")
              << " reserved " << (upper ? "upper" : "lower")
              << "] cycle=" << m_cycle
              << " pc=0x" << std::hex << m_state.pc
              << " instruction=0x" << instruction
              << std::dec << '\n');
    m_stopRequested = true;
}

void VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,
                             uint8_t *vuData, uint32_t dataSize,
                             GS &gs, PS2Memory *memory,
                             uint32_t startPC, uint32_t top, uint32_t itop,
                             uint32_t maxCycles)
{
    resetScheduler();
    m_state.pc = startPC & microAddressMask();
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    if (!g_vu1ImageDumpDir.empty() && runsOwnMicroMemory(vuCode, codeSize, memory))
    {
        refreshCompiledImage(vuCode, codeSize, memory);
        dumpVu1Entry(m_imageHash, vuCode, codeSize, m_state.pc);
    }
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::resume(uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize,
                            GS &gs, PS2Memory *memory,
                            uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    m_state.top = top;
    m_state.itop = itop;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,
                         uint8_t *vuData, uint32_t dataSize,
                         GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;

    const int previousRoundingMode = std::fegetround();
    const bool useVuRounding = std::fesetround(FE_TOWARDZERO) == 0;
    const uint64_t budgetEnd = m_cycle + maxCycles;
    bool programEnded = false;
    // VU0 microprograms run to completion inside the EE's VCALLMS, so like VU1 only their final
    // state is observable and immediate writeback applies to both units.
    const bool immediateWriteback = g_vu1ImmediateWriteback;
    bool compiledStopped = false;
    std::unique_ptr<VU1Interpreter> verifyShadow;
    std::vector<uint8_t> verifyDataBefore;
    if (immediateWriteback && g_vu1CompiledEnabled && !g_vu1InVerifyShadow && runsOwnMicroMemory(vuCode, codeSize, memory) &&
        !compiledImages().empty())
    {
        refreshCompiledImage(vuCode, codeSize, memory);
        if (m_compiledImage != nullptr && m_cycle < budgetEnd && !m_stopRequested)
        {
            // PS2X_VU1_VERIFY_EVERY=N checks only every Nth run, so verify mode keeps near full speed.
            static const uint32_t s_verifyEvery = []
            {
                const char *env = std::getenv("PS2X_VU1_VERIFY_EVERY");
                const long every = env ? std::strtol(env, nullptr, 10) : 1;
                return static_cast<uint32_t>(every > 1 ? every : 1);
            }();
            static std::atomic<uint32_t> s_verifyCountdown{0};
            if (g_vu1CompiledVerify && (s_verifyEvery == 1u || s_verifyCountdown.fetch_add(1u) % s_verifyEvery == 0u))
            {
                verifyShadow = std::make_unique<VU1Interpreter>(*this);
                t_verifyPacketsCompiled.clear();
                t_verifyPacketsShadow.clear();
                verifyDataBefore.assign(vuData, vuData + dataSize);
            }
            const auto fn = reinterpret_cast<Vu1CompiledFn>(const_cast<void *>(m_compiledImage));
            switch (fn(*this, budgetEnd))
            {
            case Vu1CompiledResult::Ended:
                programEnded = true;
                break;
            case Vu1CompiledResult::Budget:
                compiledStopped = true;
                break;
            case Vu1CompiledResult::Fallback:
                // Record PCs the translation does not cover (e.g. JR targets) as extra entries.
                if (!g_vu1ImageDumpDir.empty())
                    dumpVu1Entry(m_imageHash, vuCode, codeSize, m_state.pc);
                break;
            }
            // Compiled code advances PATH1 lazily; bring it up to date for everything after.
            catchUpXgkick(m_cycle);
        }
    }
    while (!programEnded && !compiledStopped && m_cycle < budgetEnd && !m_stopRequested)
    {
        commitReadyPipelines();
        if (m_state.pc + 8u > codeSize)
            break;

        // Read the decoded-pair cache in place while it is valid for this code generation; the
        // copying lookup below also (re)builds it.
        DecodedInstructionPair decodedCopy;
        const DecodedInstructionPair *decodedPtr = nullptr;
        const uint32_t pairIndex = m_state.pc / 8u;
        if ((m_state.pc & 7u) == 0u && pairIndex < kMaxDecodedPairs && m_decodedCodeCacheValid &&
            memory != nullptr && m_cachedVuCode == vuCode && m_cachedMemory == memory && m_cachedCodeSize == codeSize &&
            ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code() && m_cachedCodeGeneration == memory->getVU1CodeGeneration()) ||
             (m_unit == Unit::VU0 && vuCode == memory->getVU0Code() && m_cachedCodeGeneration == memory->getVU0CodeGeneration())))
        {
            decodedPtr = &m_decodedCodeCache[pairIndex];
        }
        else
        {
            decodedCopy = getDecodedInstructionPairForPc(vuCode, codeSize, memory, m_state.pc);
            decodedPtr = &decodedCopy;
        }
        const DecodedInstructionPair &decoded = *decodedPtr;
        if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
        {
            reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
            break;
        }

        uint64_t readyCycle = calculatePairReadyCycle(decoded);
        while (readyCycle > m_cycle)
        {
            if (readyCycle >= budgetEnd)
            {
                advanceTo(budgetEnd);
                break;
            }
            advanceTo(readyCycle);
            readyCycle = calculatePairReadyCycle(decoded);
        }
        if (m_cycle >= budgetEnd)
            break;

        uint8_t writtenVi = 0u;
        int32_t oldVi = 0;
        if (const uint32_t viWrites = decoded.lowerUsage.viWrite & 0xFFFEu; viWrites != 0u)
        {
            writtenVi = static_cast<uint8_t>(std::countr_zero(viWrites));
            oldVi = m_state.vi[writtenVi];
        }

        const VfAccess upperWrite = decoded.upperUsage.vfWrite;
        const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
        const bool hasUpperWrite = upperWrite.reg != 0u;
        const bool hasLowerWrite = lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg;
        const bool hasDistinctLowerWrite = hasLowerWrite && (!hasUpperWrite || lowerWrite.reg != upperWrite.reg);
        float oldUpperVf[4]{};
        float newUpperVf[4]{};
        float oldLowerVf[4]{};
        float newLowerVf[4]{};
        float oldAcc[4]{};
        float newAcc[4]{};
        if (hasUpperWrite)
            std::memcpy(oldUpperVf, m_state.vf[upperWrite.reg], sizeof(oldUpperVf));
        if (hasDistinctLowerWrite)
            std::memcpy(oldLowerVf, m_state.vf[lowerWrite.reg], sizeof(oldLowerVf));
        if (decoded.upperUsage.accWrite != 0u)
            std::memcpy(oldAcc, m_state.acc, sizeof(oldAcc));

        if (decoded.iBit)
        {
            execUpper(decoded.upper);
            float immediate = 0.0f;
            std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
            m_state.i = normalizeOperand(immediate);
        }
        else if (decoded.upperVfShadowReg != 0u)
        {
            float oldVf[4]{};
            float upperVf[4]{};
            std::memcpy(oldVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(oldVf));
            execUpper(decoded.upper);
            std::memcpy(upperVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(upperVf));
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        oldVf,
                        sizeof(oldVf));
            execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        upperVf,
                        sizeof(upperVf));
        }
        else
        {
            execUpper(decoded.upper);
            execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
        }

        m_viBranchBackupValid = false;

        if (!immediateWriteback && hasUpperWrite)
        {
            std::memcpy(newUpperVf, m_state.vf[upperWrite.reg], sizeof(newUpperVf));
            std::memcpy(m_state.vf[upperWrite.reg], oldUpperVf, sizeof(oldUpperVf));
            const uint32_t latency =
                decoded.upperUsage.vfLatency != 0u
                    ? decoded.upperUsage.vfLatency
                    : decoded.upperUsage.latency;
            queueVfWrite(upperWrite.reg, upperWrite.lanes, newUpperVf, latency);
        }
        if (!immediateWriteback && hasDistinctLowerWrite)
        {
            std::memcpy(newLowerVf, m_state.vf[lowerWrite.reg], sizeof(newLowerVf));
            std::memcpy(m_state.vf[lowerWrite.reg], oldLowerVf, sizeof(oldLowerVf));
            const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                         ? decoded.lowerUsage.vfLatency
                                         : decoded.lowerUsage.latency;
            queueVfWrite(lowerWrite.reg, lowerWrite.lanes, newLowerVf, latency);
        }
        if (!immediateWriteback && decoded.upperUsage.accWrite != 0u)
        {
            std::memcpy(newAcc, m_state.acc, sizeof(newAcc));
            std::memcpy(m_state.acc, oldAcc, sizeof(oldAcc));
            // ACC is forwarded to the next upper instruction. Its arithmetic
            // flags still use the normal four-cycle FMAC timeline.
            queueAccWrite(decoded.upperUsage.accWrite, newAcc,
                          kAccForwardLatency);
        }
        if (!immediateWriteback && writtenVi != 0u)
        {
            const int32_t newVi = m_state.vi[writtenVi];
            m_state.vi[writtenVi] = oldVi;
            const uint32_t latency =
                decoded.lowerUsage.viLatency != 0u
                    ? decoded.lowerUsage.viLatency
                    : decoded.lowerUsage.latency;
            queueViWrite(writtenVi, newVi, latency);
        }
        if (immediateWriteback)
        {
            // Immediate writeback (opt-in, VU1 only, see setVu1ImmediateWriteback): VF/VI/ACC
            // results are applied now instead of being queued for their latency: every
            // reader stalls in calculatePairReadyCycle() until the latest write to the lanes it reads
            // is ready (markPairWrites below keeps those ready cycles), so no instruction can observe
            // the difference, and timing is unchanged. Only the written lanes take the new value,
            // exactly as the delayed commit did. Flags, Q, P and stores keep their real pipelines
            // because they are read without stalls.
            if (hasUpperWrite)
            {
                std::memcpy(newUpperVf, m_state.vf[upperWrite.reg], sizeof(newUpperVf));
                std::memcpy(m_state.vf[upperWrite.reg], oldUpperVf, sizeof(oldUpperVf));
            }
            if (hasDistinctLowerWrite)
            {
                std::memcpy(newLowerVf, m_state.vf[lowerWrite.reg], sizeof(newLowerVf));
                std::memcpy(m_state.vf[lowerWrite.reg], oldLowerVf, sizeof(oldLowerVf));
            }
            for (uint32_t component = 0; component < 4u; ++component)
            {
                const uint8_t lane = laneForComponent(component);
                if (hasUpperWrite && (upperWrite.lanes & lane) != 0u)
                    m_state.vf[upperWrite.reg][component] = newUpperVf[component];
                if (hasDistinctLowerWrite && (lowerWrite.lanes & lane) != 0u)
                    m_state.vf[lowerWrite.reg][component] = newLowerVf[component];
            }
            if (decoded.upperUsage.accWrite != 0u)
            {
                std::memcpy(newAcc, m_state.acc, sizeof(newAcc));
                for (uint32_t component = 0; component < 4u; ++component)
                {
                    if ((decoded.upperUsage.accWrite & laneForComponent(component)) == 0u)
                        m_state.acc[component] = oldAcc[component];
                }
            }
            if (writtenVi != 0u)
                m_state.vi[writtenVi] = static_cast<int16_t>(m_state.vi[writtenVi]);
        }
        markPairWrites(decoded);
        if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)
            recordViWriteForBranch(writtenVi, oldVi);

        m_state.vf[0][0] = 0.0f;
        m_state.vf[0][1] = 0.0f;
        m_state.vf[0][2] = 0.0f;
        m_state.vf[0][3] = 1.0f;
        m_state.vi[0] = 0;

        uint32_t nextPc = m_state.pc + 8u;
        if (nextPc >= codeSize)
            nextPc = 0u;
        m_state.pc = nextPc;

        if (m_state.branchPending)
        {
            if (m_state.branchDelay == 0u)
            {
                m_state.pc = m_state.branchTarget & microAddressMask();
                m_state.branchPending = false;
            }
            else
            {
                --m_state.branchDelay;
            }
        }

        const bool dHalt = decoded.dBit && m_state.dBitEnabled;
        const bool tHalt = decoded.tBit && m_state.tBitEnabled;
        const bool haltBit = dHalt || tHalt;
        const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

        if (m_state.haltAfterDelaySlot)
        {
            m_state.stoppedByD = m_pendingHaltD;
            m_state.stoppedByT = m_pendingHaltT;
            programEnded = true;
        }
        else if (m_state.ebit)
            programEnded = true;
        else if (haltBit && !haltBranch)
        {
            m_state.stoppedByD = dHalt;
            m_state.stoppedByT = tHalt;
            programEnded = true;
        }
        else if (decoded.eBit)
            m_state.ebit = true;
        else if (haltBranch)
        {
            m_state.haltAfterDelaySlot = true;
            m_pendingHaltD = dHalt;
            m_pendingHaltT = tHalt;
        }

        advanceOneCycle();
        if (programEnded)
            break;
    }

    if (programEnded)
    {
        flushPipelines();
        m_state.ebit = false;
        m_state.haltAfterDelaySlot = false;
        m_pendingHaltD = false;
        m_pendingHaltT = false;
    }
    m_state.cycles = m_cycle;
    if (verifyShadow)
    {
        // Re-run the same program on the pre-run copy with the interpreter and compare.
        std::vector<uint8_t> dataAfter(vuData, vuData + dataSize);
        std::memcpy(vuData, verifyDataBefore.data(), dataSize);
        g_vu1InVerifyShadow = true;
        t_shadowFlagCount = 0u;
        verifyShadow->run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
        g_vu1InVerifyShadow = false;
        const VU1State &a = m_state;
        const VU1State &b = verifyShadow->m_state;
        std::string diff;
        auto check = [&](bool same, const char *what) { if (!same && diff.size() < 400) { diff += ' '; diff += what; } };
        check(std::memcmp(a.vf, b.vf, sizeof(a.vf)) == 0, "vf");
        check(std::memcmp(a.vi, b.vi, sizeof(a.vi)) == 0, "vi");
        check(std::memcmp(a.acc, b.acc, sizeof(a.acc)) == 0, "acc");
        check(std::memcmp(&a.q, &b.q, 4) == 0 && std::memcmp(&a.p, &b.p, 4) == 0 && std::memcmp(&a.i, &b.i, 4) == 0, "q/p/i");
        check(a.pc == b.pc, "pc");
        // Flags are compared when the program ended: a compiled program may skip flag updates
        // the translator proved unobservable, which a mid-program snapshot could still show.
        if (programEnded)
        {
            const auto image = compiledImages().find(m_imageHash);
            const uint32_t statusMask = image != compiledImages().end() ? image->second.statusVerifyMask : 0xFFFu;
            if (a.mac != b.mac || (a.status & statusMask) != (b.status & statusMask))
            {
                std::string log;
                for (uint32_t i = t_shadowFlagCount > 8u ? t_shadowFlagCount - 8u : 0u; i < t_shadowFlagCount; ++i)
                {
                    char item[32];
                    std::snprintf(item, sizeof(item), " %x:z%x", t_shadowFlagLog[i & 7u][0], t_shadowFlagLog[i & 7u][1]);
                    log += item;
                }
                std::fprintf(stderr, "[vu1-verify] shadow flag writes (pc:zero lanes):%s\n", log.c_str());
                char text[96];
                std::snprintf(text, sizeof(text), "flags(mac %04x/%04x status %03x/%03x)", a.mac & 0xFFFFu, b.mac & 0xFFFFu,
                              a.status & 0xFFFu, b.status & 0xFFFu);
                check(false, text);
            }
        }
        check(a.clip == b.clip, "clip");
        check(g_vu1VerifyIgnoresCycles || a.cycles == b.cycles, "cycles");
        check(a.ebit == b.ebit && a.branchPending == b.branchPending, "control");
        check(std::memcmp(dataAfter.data(), vuData, dataSize) == 0, "data");
        check(t_verifyPacketsCompiled == t_verifyPacketsShadow, "packets");
        std::memcpy(vuData, dataAfter.data(), dataSize);
        const uint64_t verifiedRuns = ++g_vu1VerifiedRuns;
        if (!diff.empty() && g_vu1VerifyMismatches++ < 50)
            std::fprintf(stderr, "[vu1-verify] image %016llx mismatch:%s (pc %x/%x cycles %llu/%llu)\n",
                         static_cast<unsigned long long>(m_imageHash), diff.c_str(), a.pc, b.pc,
                         static_cast<unsigned long long>(a.cycles), static_cast<unsigned long long>(b.cycles));
        if ((verifiedRuns & 0xFFFu) == 0u)
            std::fprintf(stderr, "[vu1-verify] %llu compiled runs checked, %u mismatches\n",
                         static_cast<unsigned long long>(verifiedRuns), g_vu1VerifyMismatches.load());
    }
    if (useVuRounding && previousRoundingMode != -1)
        std::fesetround(previousRoundingMode);
}

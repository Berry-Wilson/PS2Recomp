#include "runtime/ps2_vu1_native.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>
#include <xmmintrin.h>

namespace vu1n
{
    namespace
    {
        std::vector<const BlockDesc *> &registry(Unit unit)
        {
            static std::vector<const BlockDesc *> blocks[2];
            return blocks[static_cast<int>(unit)];
        }

        // Micro memory is compared with the copy the table was built from in chunks of this size;
        // only the slots whose blocks overlap a changed chunk are matched again.
        constexpr uint32_t kChunk = 64u;

        struct Table
        {
            BlockFn fns[kDataSize / 8u]{};
            const uint8_t *code = nullptr;
            uint64_t generation = 0;
            bool valid = false;
            uint32_t codeSize = 0;
            uint8_t built[kDataSize]{};                    // micro memory the slots were matched against
            std::vector<std::vector<const BlockDesc *>> byPc; // per slot, its blocks in registration order
            std::vector<std::vector<uint16_t>> chunkSlots;    // per chunk, the slots with a block over it
            std::vector<uint16_t> dirty;
            std::vector<uint8_t> isDirty;
        };

        Table &table(Unit unit)
        {
            static Table t[2];
            return t[static_cast<int>(unit)];
        }

        void indexBlocks(Unit unit, Table &t)
        {
            t.codeSize = unit == Unit::VU1 ? kDataSize : 0x1000u;
            t.byPc.assign(kDataSize / 8u, {});
            t.chunkSlots.assign(kDataSize / kChunk, {});
            t.isDirty.assign(kDataSize / 8u, 0);
            for (const BlockDesc *block : registry(unit))
            {
                const uint32_t slot = block->pc >> 3;
                t.byPc[slot].push_back(block);
                const uint32_t last = std::min(block->pc + block->pairs * 8u, t.codeSize) - 1u;
                for (uint32_t chunk = block->pc / kChunk; chunk <= last / kChunk; ++chunk)
                {
                    std::vector<uint16_t> &slots = t.chunkSlots[chunk];
                    if (slots.empty() || slots.back() != slot)
                        slots.push_back(static_cast<uint16_t>(slot));
                }
            }
        }

        // The first registered block at this slot that matches micro memory, as a full rebuild picks.
        void matchSlot(Table &t, const uint8_t *code, uint32_t slot)
        {
            t.fns[slot] = nullptr;
            for (const BlockDesc *block : t.byPc[slot])
            {
                if (std::memcmp(code + block->pc, block->words, block->pairs * 8u) == 0)
                {
                    t.fns[slot] = block->fn;
                    return;
                }
            }
        }

        // Each new microprogram upload bumps the code generation. Matching every registered block
        // again on each upload cost about a tenth of the VIF1 thread; now only the slots whose
        // blocks cover bytes that differ from the last build are matched again.
        void rebuild(Unit unit, Table &t, const uint8_t *code, uint64_t generation)
        {
            if (!t.valid || t.code != code)
            {
                indexBlocks(unit, t);
                for (uint32_t slot = 0; slot < kDataSize / 8u; ++slot)
                    matchSlot(t, code, slot);
                std::memcpy(t.built, code, t.codeSize);
            }
            else
            {
                for (uint32_t offset = 0; offset < t.codeSize; offset += kChunk)
                {
                    if (std::memcmp(code + offset, t.built + offset, kChunk) == 0)
                        continue;
                    std::memcpy(t.built + offset, code + offset, kChunk);
                    for (uint16_t slot : t.chunkSlots[offset / kChunk])
                    {
                        if (!t.isDirty[slot])
                        {
                            t.isDirty[slot] = 1;
                            t.dirty.push_back(slot);
                        }
                    }
                }
                for (uint16_t slot : t.dirty)
                {
                    t.isDirty[slot] = 0;
                    matchSlot(t, code, slot);
                }
                t.dirty.clear();
            }
            t.code = code;
            t.generation = generation;
            t.valid = true;
        }

        Ctx &context(Unit unit)
        {
            static Ctx *c[2] = {new Ctx(), new Ctx()};
            return *c[static_cast<int>(unit)];
        }

        // VU1 registers held by context(VU1) are exactly what the last run copied out to this
        // state, so the next run can skip copying them back in (see invalidateRegisters).
        const VU1State *g_registersOf[2] = {nullptr, nullptr};

        void flush(Ctx &c)
        {
            if (c.qPending)
            {
                c.q = c.qVal;
                c.qPending = false;
            }
            c.cyc = ~0u;
            commitP(c);
            if (c.kickActive)
                kickSubmit(c);
        }

        void logOnce(Unit unit, const char *what, uint32_t pc)
        {
            static uint8_t seen[2][2][kDataSize / 8u]{};
            const int kind = what[0] == 'b' ? 0 : 1;
            if (seen[static_cast<int>(unit)][kind][(pc & kPcMask) >> 3]++ == 0)
                std::fprintf(stderr, "[VU%dN] %s at pc=0x%04x; continuing in the interpreter\n",
                             unit == Unit::VU1 ? 1 : 0, what, pc);
        }
    }

    void registerBlocks(Unit unit, const BlockDesc *blocks, size_t count)
    {
        for (size_t i = 0; i < count; ++i)
            registry(unit).push_back(&blocks[i]);
        table(unit).valid = false;
    }

    void kickStorePatch(Ctx &c, uint32_t addr, const uint32_t *words, int sseLaneMask)
    {
        const uint32_t offset = (addr - c.kickSrc) & (kDataSize - 1u);
        if (offset >= c.kickBytes)
            return;
        // PATH1 reads qword i at kickIssue + 1 + 2i; a store issued at cycle s is visible from s + 1.
        if (c.cyc > c.kickIssue + 2u * (offset / 16u))
            return;
        uint32_t *dst = reinterpret_cast<uint32_t *>(c.kickBuf + offset);
        for (int lane = 0; lane < 4; ++lane)
            if ((sseLaneMask >> lane) & 1)
                dst[lane] = words[lane];
    }

    void kickSubmit(Ctx &c)
    {
        c.kickActive = false;
        if (c.kickSink)
            c.kickSink(c.kickUser, c.kickBuf, c.kickBytes);
    }

    void xgkick(Ctx &c, int32_t vi)
    {
        if (c.kickActive)
            kickSubmit(c);

        // Same packet walk as VU1Interpreter::progressXgkick, done at issue time.
        const uint32_t src = (static_cast<uint32_t>(static_cast<uint16_t>(vi)) * 16u) % kDataSize;
        uint32_t copied = 0u;
        uint32_t tagEnd = 0u;
        bool eop = false;
        for (;;)
        {
            if (copied > sizeof(c.kickBuf) - 16u)
            {
                std::fprintf(stderr, "[VU1N] XGKICK packet from 0x%04x exceeds 64KB; dropped\n", src);
                return;
            }
            const uint32_t qwordOffset = copied;
            // src and copied are qword aligned and kDataSize is a multiple of 16, so a qword never wraps.
            std::memcpy(c.kickBuf + copied, c.mem + (src + copied) % kDataSize, 16u);
            copied += 16u;

            if (tagEnd == 0u)
            {
                uint64_t tagLo = 0;
                std::memcpy(&tagLo, c.kickBuf + qwordOffset, sizeof(tagLo));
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
                else
                    tagBytes += static_cast<uint64_t>(nloop) * 16u;
                if (tagBytes > sizeof(c.kickBuf) - qwordOffset)
                {
                    std::fprintf(stderr, "[VU1N] XGKICK packet from 0x%04x exceeds 64KB; dropped\n", src);
                    return;
                }
                tagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
                eop = ((tagLo >> 15) & 1u) != 0u;
            }
            if (copied >= tagEnd)
            {
                if (eop)
                    break;
                tagEnd = 0u;
            }
        }

        c.kickActive = true;
        c.kickIssue = c.cyc;
        c.kickSrc = src;
        c.kickBytes = copied;
        c.kickDone = c.cyc + 2u * (copied / 16u) - 1u;
    }

    RunResult run(Unit unit, VU1State &state, const uint8_t *code, uint64_t codeGeneration, uint8_t *data,
                  uint32_t startPc, uint32_t top, uint32_t itop, uint32_t maxCycles, KickSink sink, void *sinkUser)
    {
        Table &t = table(unit);
        if (!t.valid || t.code != code || t.generation != codeGeneration)
            rebuild(unit, t, code, codeGeneration);

        const uint32_t pcMask = unit == Unit::VU1 ? kPcMask : 0x0FFFu;
        startPc &= pcMask;
        BlockFn fn = t.fns[startPc >> 3];
        if (fn == nullptr || (startPc & 7u) != 0u)
            return RunResult::NotTranslated;

        Ctx &c = context(unit);
        const int u = static_cast<int>(unit);
        // VU0's state is rebuilt from the EE context on every call, so only VU1 can reuse registers.
        if (unit == Unit::VU0 || g_registersOf[u] != &state)
        {
            std::memcpy(c.vf, state.vf, sizeof(c.vf));
            c.vf[0][0] = c.vf[0][1] = c.vf[0][2] = 0.0f;
            c.vf[0][3] = 1.0f;
            std::memcpy(c.acc, state.acc, sizeof(c.acc));
            std::memcpy(c.vi, state.vi, sizeof(c.vi));
            c.vi[0] = 0;
            c.q = state.q;
            c.p = state.p;
            c.i = state.i;
        }
        g_registersOf[u] = nullptr; // until this run's results are copied out below
        c.mem = data;
        c.top = top;
        // Every run used to start at cycle 0 with all registers ready. Starting each run past the
        // previous one's last ready time is equivalent and avoids clearing vfReady/viReady per call.
        uint32_t start = c.cycBase;
        if (start > 0xF0000000u)
        {
            start = 0u;
            std::memset(c.vfReady, 0, sizeof(c.vfReady));
            std::memset(c.viReady, 0, sizeof(c.viReady));
        }
        c.cyc = start;
        c.endPc = 0u;
        c.macHead = c.macCount = 0u;
        c.macBase = state.mac;
        c.clipHead = c.clipCount = 0u;
        c.clipBase = state.clip;
        c.workingClip = state.clip;
        c.qPending = false;
        c.pPending[0] = c.pPending[1] = false;
        c.efuReady = 0u;
        c.kickActive = false;
        c.kickDone = 0u;
        c.kickSink = sink;
        c.kickUser = sinkUser;
        c.bkReg = 0u;
        c.bkVal = 0;

        // Match the interpreter's FE_TOWARDZERO; leave DAZ/FTZ as they are.
        const unsigned int savedCsr = _mm_getcsr();
        _mm_setcsr((savedCsr & ~0x6000u) | 0x6000u);

        RunResult result = RunResult::Done;
        bool ended = true;
        uint32_t pc = startPc;
        for (;;)
        {
            const uint32_t ret = fn(c);
            if (ret == kEnd)
            {
                pc = c.endPc & pcMask;
                break;
            }
            pc = ret & pcMask;
            if ((ret & kBailFlag) != 0u)
            {
                logOnce(unit, "block not translatable", pc);
                result = RunResult::Bailed;
                break;
            }
            fn = t.fns[pc >> 3];
            if (fn == nullptr)
            {
                logOnce(unit, "no translated block", pc);
                result = RunResult::Bailed;
                break;
            }
            if (c.cyc - start >= maxCycles)
            {
                static bool warned[2] = {};
                if (!warned[static_cast<int>(unit)])
                {
                    warned[static_cast<int>(unit)] = true;
                    std::fprintf(stderr, "[VU%dN] program from 0x%04x ran past its %u-cycle budget; stopping at 0x%04x\n",
                                 unit == Unit::VU1 ? 1 : 0, startPc, maxCycles, pc);
                }
                ended = false;
                break;
            }
        }

        const uint32_t cycles = c.cyc - start;
        // Latencies are at most a few dozen cycles, so nothing issued in this run is pending past this.
        c.cycBase = c.cyc + 256u;
        if (ended)
            flush(c);
        _mm_setcsr(savedCsr);

        std::memcpy(state.vf, c.vf, sizeof(c.vf));
        std::memcpy(state.acc, c.acc, sizeof(c.acc));
        std::memcpy(state.vi, c.vi, sizeof(c.vi));
        state.q = c.q;
        state.p = c.p;
        state.i = c.i;
        state.mac = c.macCount ? c.macVal[c.macHead] : c.macBase;
        state.clip = c.clipCount ? c.clipVal[c.clipHead] : c.clipBase;
        state.pc = pc;
        state.top = top;
        state.itop = itop;
        state.ebit = false;
        state.haltAfterDelaySlot = false;
        state.stoppedByD = false;
        state.stoppedByT = false;
        state.branchPending = false;
        state.cycles += cycles;
        g_registersOf[u] = &state;
        return result;
    }

    void invalidateRegisters(Unit unit)
    {
        g_registersOf[static_cast<int>(unit)] = nullptr;
    }
}

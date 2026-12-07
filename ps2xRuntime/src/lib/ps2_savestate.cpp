// Save states: the whole machine, saved and loaded between two frames.
//
// The game's threads keep all their state in data (see EeScheduler), so between frames, with no guest
// code running and nothing holding a C++ callback, the machine is fully described by the parts below.
// The scheduler calls onSaveStateSafePoint there; anything that is not plain data at that moment (a
// disc read, a movie, the memory card in use) makes the save wait for a later frame.

#include "ps2_runtime.h"

#include "Kernel/Stubs/SaveState.h"
#include "ps2x/iop/iop_subsystem.h"
#include "runtime/ee_scheduler.h"
#include "runtime/gs/gs_pcsx2_backend.h"
#include "runtime/notice.h"
#include "runtime/ps2_vu1_native.h"
#include "runtime/savestate_parts.h"

#include <zstd.h>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iostream>

#if defined(_WIN32)
extern "C" __declspec(dllimport) unsigned long __stdcall GetModuleFileNameW(void *, wchar_t *, unsigned long);
#endif

namespace ps2x::savestate
{
    std::vector<std::pair<std::string, PartFn>> &parts()
    {
        static std::vector<std::pair<std::string, PartFn>> list;
        return list;
    }
}

namespace
{
    using ps2x::savestate::Archive;

    constexpr char kMagic[8] = {'P', 'S', '2', 'X', 'S', 'T', 'A', 'T'};
    // 2: the body after the header is one zstd frame; bodySize is its size uncompressed.
    constexpr uint32_t kFormatVersion = 2u;
    constexpr int64_t kGiveUpAfterNs = 2'000'000'000; // a save or load waits up to 2 s for a safe frame

    int64_t nowNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    // A state only fits the build that made it: function addresses and the layout of everything saved
    // change with the code. The build is told apart by a hash of the running program.
    uint64_t buildId()
    {
        static const uint64_t id = []
        {
            std::filesystem::path exe;
#if defined(_WIN32)
            wchar_t buffer[4096] = {};
            if (GetModuleFileNameW(nullptr, buffer, 4096) != 0)
                exe = buffer;
#else
            std::error_code error;
            exe = std::filesystem::read_symlink("/proc/self/exe", error);
#endif
            uint64_t hash = 0xcbf29ce484222325ull;
            std::ifstream in(exe, std::ios::binary);
            std::vector<char> chunk(1u << 20);
            while (in)
            {
                in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
                const size_t got = static_cast<size_t>(in.gcount());
                size_t i = 0;
                for (; i + 8u <= got; i += 8u)
                {
                    uint64_t word;
                    std::memcpy(&word, chunk.data() + i, 8u);
                    hash = (hash ^ word) * 0x100000001b3ull;
                    hash ^= hash >> 29;
                }
                for (; i < got; ++i)
                    hash = (hash ^ static_cast<uint8_t>(chunk[i])) * 0x100000001b3ull;
            }
            return hash;
        }();
        return id;
    }

    std::filesystem::path slotPath(int slot)
    {
        return PS2Runtime::getIoPaths().mcRoot.parent_path() / "savestates" /
               ("slot" + std::to_string(slot) + ".state");
    }

    struct Header
    {
        uint32_t version = kFormatVersion;
        uint64_t build = 0;
        int64_t savedAt = 0; // seconds since 1970
        uint64_t bodySize = 0;
    };

    std::vector<uint8_t> encodeFile(const std::vector<uint8_t> &body)
    {
        Header header;
        header.build = buildId();
        header.savedAt = static_cast<int64_t>(std::time(nullptr));
        header.bodySize = body.size();
        const size_t headerSize = sizeof(kMagic) + sizeof(header.version) + sizeof(header.build) +
                                  sizeof(header.savedAt) + sizeof(header.bodySize);
        std::vector<uint8_t> file(headerSize + ZSTD_compressBound(body.size()));
        uint8_t *p = file.data();
        std::memcpy(p, kMagic, sizeof(kMagic));
        p += sizeof(kMagic);
        std::memcpy(p, &header.version, sizeof(header.version));
        p += sizeof(header.version);
        std::memcpy(p, &header.build, sizeof(header.build));
        p += sizeof(header.build);
        std::memcpy(p, &header.savedAt, sizeof(header.savedAt));
        p += sizeof(header.savedAt);
        std::memcpy(p, &header.bodySize, sizeof(header.bodySize));
        // Mostly memory that is zero or repeats: level 3 shrinks it several times over in a fraction of a
        // second, on the writer thread.
        const size_t packed = ZSTD_compress(file.data() + headerSize, file.size() - headerSize, body.data(),
                                            body.size(), 3);
        if (ZSTD_isError(packed))
            throw std::runtime_error(std::string("compressing failed: ") + ZSTD_getErrorName(packed));
        file.resize(headerSize + packed);
        return file;
    }

    // The body of a state file, or an error a player can act on.
    bool decodeFile(const std::vector<uint8_t> &file, std::vector<uint8_t> &body, std::string &error)
    {
        const size_t headerSize = sizeof(kMagic) + 4u + 8u + 8u + 8u;
        if (file.size() < headerSize || std::memcmp(file.data(), kMagic, sizeof(kMagic)) != 0)
        {
            error = "not a save state";
            return false;
        }
        Header header;
        const uint8_t *p = file.data() + sizeof(kMagic);
        std::memcpy(&header.version, p, 4u);
        std::memcpy(&header.build, p + 4u, 8u);
        std::memcpy(&header.savedAt, p + 12u, 8u);
        std::memcpy(&header.bodySize, p + 20u, 8u);
        if (header.version != kFormatVersion || header.build != buildId())
        {
            error = "made by another version of the game";
            return false;
        }
        const unsigned long long frameSize =
            ZSTD_getFrameContentSize(file.data() + headerSize, file.size() - headerSize);
        if (frameSize != header.bodySize)
        {
            error = "the file is damaged";
            return false;
        }
        body.resize(static_cast<size_t>(header.bodySize));
        const size_t unpacked =
            ZSTD_decompress(body.data(), body.size(), file.data() + headerSize, file.size() - headerSize);
        if (ZSTD_isError(unpacked) || unpacked != body.size())
        {
            error = "the file is damaged";
            return false;
        }
        return true;
    }

    void writeFile(const std::filesystem::path &path, const std::vector<uint8_t> &data)
    {
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        std::filesystem::path partial = path;
        partial += ".partial";
        {
            std::ofstream out(partial, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
            if (!out)
                throw std::runtime_error("could not write " + partial.string());
        }
        std::filesystem::rename(partial, path, error);
        if (error)
        {
            std::filesystem::remove(path, error);
            std::filesystem::rename(partial, path, error);
            if (error)
                throw std::runtime_error("could not replace " + path.string());
        }
    }

    bool readFile(const std::filesystem::path &path, std::vector<uint8_t> &data)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in)
            return false;
        in.seekg(0, std::ios::end);
        const std::streamoff size = in.tellg();
        if (size <= 0)
            return false;
        in.seekg(0, std::ios::beg);
        data.resize(static_cast<size_t>(size));
        in.read(reinterpret_cast<char *>(data.data()), size);
        return static_cast<bool>(in);
    }
}

void PS2Runtime::requestSaveState(int slot)
{
    m_saveStateSlot.store(slot, std::memory_order_relaxed);
    m_saveStateGiveUpNs.store(nowNs() + kGiveUpAfterNs, std::memory_order_relaxed);
    m_saveStateAction.store(1, std::memory_order_release);
    if (m_eeScheduler)
        m_eeScheduler->requestSafePoint();
}

void PS2Runtime::requestLoadState(int slot)
{
    std::error_code error;
    if (!std::filesystem::exists(slotPath(slot), error))
    {
        ps2x::notice::show("Slot " + std::to_string(slot) + " is empty");
        return;
    }
    m_saveStateSlot.store(slot, std::memory_order_relaxed);
    m_saveStateGiveUpNs.store(nowNs() + kGiveUpAfterNs, std::memory_order_relaxed);
    m_saveStateAction.store(2, std::memory_order_release);
    if (m_eeScheduler)
        m_eeScheduler->requestSafePoint();
}

std::string PS2Runtime::whyNotSaveable()
{
    if (!ps2xPcsx2CanSaveState())
        return "the renderer can't save its state (rebuild ps2x-gs.dll)";
    if (ps2xPcsx2MoviePlaying())
        return "a movie is playing";
    if (!m_gifArbiter.empty())
        return "the GS is busy";
    for (const std::string &reason : {m_eeScheduler->whyNotSaveable(), ps2_stubs::mpegWhyNotSaveable(),
                                      ps2_stubs::memoryCardWhyNotSaveable(), ps2_stubs::libcWhyNotSaveable()})
    {
        if (!reason.empty())
            return reason;
    }
    return {};
}

void PS2Runtime::serializeMachine(Archive &a)
{
    a.section("EE.MEMORY", [&] { m_memory.serialize(a); });
    a.section("EE.SCHEDULER", [&] { m_eeScheduler->serialize(a); });
    a.section("EE.RUNTIME", [&] {
        {
            std::lock_guard<std::mutex> lock(m_eeKernelStateMutex);
            uint64_t count = m_eeExitHandlers.size();
            a(count);
            std::vector<int> keys;
            if (a.saving())
            {
                for (const auto &entry : m_eeExitHandlers)
                    keys.push_back(entry.first);
                std::sort(keys.begin(), keys.end());
            }
            else
            {
                m_eeExitHandlers.clear();
                keys.resize(static_cast<size_t>(count));
            }
            for (int &key : keys)
            {
                a(key);
                std::vector<EeExitHandlerRegistration> &list = m_eeExitHandlers[key];
                uint64_t size = list.size();
                a(size);
                list.resize(static_cast<size_t>(size));
                for (EeExitHandlerRegistration &item : list)
                    a(item.function, item.argument);
            }
            a(m_eeSyscallOverrides, m_eeSyscallMirrorAddresses);
        }
        {
            std::lock_guard<std::mutex> lock(m_guestHeapMutex);
            uint64_t count = m_guestHeapBlocks.size();
            a(count);
            if (a.loading())
                m_guestHeapBlocks.resize(static_cast<size_t>(count));
            for (GuestHeapBlock &block : m_guestHeapBlocks)
                a(block.addr, block.size, block.free);
            a(m_guestHeapBase, m_guestHeapEnd, m_guestHeapLimit, m_guestHeapSuggestedBase, m_guestHeapConfigured);
        }
        {
            std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
            a(m_asyncCallbackStackFloor, m_asyncCallbackStackTop);
        }
        a(m_gsFinishIrqRaised);
    });
    a.section("PAD", [&] { m_padBackend.serialize(a); });
    a.section("EE.VU0", [&] { m_vu0.serialize(a); });
    a.section("EE.VU1", [&] { m_vu1.serialize(a); });
    a.section("GS.REGS", [&] { m_gs.serialize(a); });
    a.section("STUBS", [&] {
        ps2_stubs::serializePadState(a);
        ps2_stubs::serializeCdState(a);
        ps2_stubs::serializeMemoryCardState(a);
        ps2_stubs::serializeSifState(a);
        ps2_stubs::serializeAudioStubState(a);
        ps2_stubs::serializeDmaStubState(a);
        ps2_stubs::serializeMpegState(a);
        ps2_stubs::serializeGsStubState(a);
    });
    a.section("IOP", [&] { m_iopSubsystem->serialize(a); });
    for (const auto &[name, part] : ps2x::savestate::parts())
    {
        a.section(("GAME." + name).c_str(), [&] { part(a); });
    }
    // Last: PCSX2's GS, which must see everything the EE sent before the save (it is flushed first).
    a.section("GS.PCSX2", [&] {
        std::vector<uint8_t> gs;
        if (a.saving())
        {
            gs = ps2xPcsx2SaveState();
            if (gs.empty())
                throw ps2x::savestate::Error("the renderer did not save its state");
        }
        a(gs);
        if (a.loading() && !ps2xPcsx2LoadState(gs))
            throw ps2x::savestate::Error("the renderer did not take the saved state");
    });
    if (a.loading())
    {
        vu1n::invalidateRegisters(vu1n::Unit::VU0);
        vu1n::invalidateRegisters(vu1n::Unit::VU1);
        m_cpuContext = m_eeScheduler->thread(EeScheduler::kMainThreadId)
                           ? m_eeScheduler->thread(EeScheduler::kMainThreadId)->context
                           : m_cpuContext;
    }
}

bool PS2Runtime::onSaveStateSafePoint()
{
    const int action = m_saveStateAction.exchange(0, std::memory_order_acq_rel);
    if (action == 0)
        return false;
    const int slot = m_saveStateSlot.load(std::memory_order_relaxed);
    const std::string slotName = "slot " + std::to_string(slot);

    if (const std::string reason = whyNotSaveable(); !reason.empty())
    {
        if (nowNs() < m_saveStateGiveUpNs.load(std::memory_order_relaxed))
        {
            // Not now: try again at a later frame, unless a newer request came in meanwhile.
            int expected = 0;
            m_saveStateAction.compare_exchange_strong(expected, action, std::memory_order_acq_rel);
            m_eeScheduler->requestSafePoint();
        }
        else
        {
            ps2x::notice::show(std::string(action == 1 ? "Can't save now: " : "Can't load now: ") + reason, 3.0);
            std::cerr << "[savestate] " << (action == 1 ? "save to " : "load from ") << slotName
                      << " gave up: " << reason << std::endl;
        }
        return false;
    }

    if (action == 1)
    {
        const auto started = std::chrono::steady_clock::now();
        std::vector<uint8_t> body;
        try
        {
            Archive archive;
            serializeMachine(archive);
            body = std::move(archive.buffer());
        }
        catch (const std::exception &e)
        {
            ps2x::notice::show("Couldn't save: " + std::string(e.what()), 3.0);
            std::cerr << "[savestate] save to " << slotName << " failed: " << e.what() << std::endl;
            return false;
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        // Written on another thread so the game doesn't wait for the disk.
        if (m_saveStateWriter.joinable())
            m_saveStateWriter.join();
        m_saveStateWriter = std::thread(
            [slot, slotName, ms, body = std::move(body)]()
            {
                try
                {
                    const auto started = std::chrono::steady_clock::now();
                    const std::vector<uint8_t> data = encodeFile(body);
                    writeFile(slotPath(slot), data);
                    const double writeMs =
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
                    ps2x::notice::show("Saved to " + slotName);
                    std::cerr << "[savestate] saved " << slotName << " (" << body.size() / 1024u << " KB, "
                              << static_cast<int>(ms) << " ms; " << data.size() / 1024u << " KB on disk, written in "
                              << static_cast<int>(writeMs) << " ms)" << std::endl;
                }
                catch (const std::exception &e)
                {
                    ps2x::notice::show("Couldn't save: " + std::string(e.what()), 3.0);
                    std::cerr << "[savestate] writing " << slotName << " failed: " << e.what() << std::endl;
                }
            });
        return false;
    }

    // Load.
    std::vector<uint8_t> file;
    if (m_saveStateWriter.joinable())
        m_saveStateWriter.join(); // a save to the same slot may still be on its way to the disk
    if (!readFile(slotPath(slot), file))
    {
        ps2x::notice::show(slotName + " couldn't be read", 3.0);
        return false;
    }
    std::vector<uint8_t> body;
    std::string error;
    if (!decodeFile(file, body, error))
    {
        ps2x::notice::show("Can't load " + slotName + ": " + error, 3.0);
        std::cerr << "[savestate] " << slotName << ": " << error << std::endl;
        return false;
    }

    // Keep the machine as it is now, to put back if the state turns out not to fit.
    Archive backup;
    try
    {
        serializeMachine(backup);
    }
    catch (const std::exception &e)
    {
        ps2x::notice::show("Couldn't load: " + std::string(e.what()), 3.0);
        return false;
    }
    try
    {
        Archive archive(body.data(), body.size());
        serializeMachine(archive);
    }
    catch (const std::exception &e)
    {
        std::cerr << "[savestate] loading " << slotName << " failed: " << e.what() << "; putting the game back"
                  << std::endl;
        try
        {
            Archive restore(backup.buffer().data(), backup.buffer().size());
            serializeMachine(restore);
        }
        catch (const std::exception &again)
        {
            std::cerr << "[savestate] putting the game back failed too: " << again.what() << std::endl;
        }
        ps2x::notice::show("Couldn't load " + slotName + ": " + std::string(e.what()), 3.0);
        return true;
    }
    ps2x::notice::show("Loaded " + slotName);
    std::cerr << "[savestate] loaded " << slotName << std::endl;
    return true;
}

#include "runtime/save_state.h"

#include "ps2x/iop/state_archive.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
extern "C" __declspec(dllimport) unsigned long __stdcall GetModuleFileNameW(void *, wchar_t *, unsigned long);
#endif

namespace ps2x::save_state
{
    namespace
    {
        // Raise this whenever what is saved changes: older files are then refused instead of misread.
        constexpr uint32_t kVersion = 1u;
        constexpr std::array<char, 8> kMagic = {'P', 'S', '2', 'X', 'S', 'A', 'V', 'E'};
        constexpr size_t kPage = 4096u;
        constexpr auto kPatience = std::chrono::seconds(4);

        struct Header
        {
            std::array<char, 8> magic = kMagic;
            uint32_t version = kVersion;
            uint32_t reserved = 0u;
            uint64_t size = 0u; // of the state, unpacked
            uint64_t hash = 0u; // of the state, unpacked
        };

        std::mutex g_mutex;
        std::atomic<bool> g_pending{false};
        Request g_request = Request::None;
        int g_slot = 1;
        std::chrono::steady_clock::time_point g_deadline;
        std::vector<std::string> g_messages;
        std::vector<std::function<void(iop::StateArchive &)>> g_extras;
        std::thread g_writer; // EE thread only

        void say(std::string text)
        {
            std::cerr << "[save-state] " << text << std::endl;
            std::lock_guard<std::mutex> lock(g_mutex);
            g_messages.push_back(std::move(text));
        }

        std::string slotName(int slot)
        {
            return "slot " + std::to_string(slot);
        }

        std::filesystem::path slotPath(int slot)
        {
            static const std::filesystem::path directory = []
            {
                if (const char *value = std::getenv("PS2X_SAVESTATE_DIR"); value && value[0])
                    return std::filesystem::path(value);
                std::filesystem::path base = std::filesystem::current_path();
#if defined(_WIN32)
                wchar_t exe[1024] = {};
                if (GetModuleFileNameW(nullptr, exe, 1024) != 0u)
                    base = std::filesystem::path(exe).parent_path();
#endif
                return base / "savestates";
            }();
            return directory / ("slot" + std::to_string(slot) + ".state");
        }

        uint64_t hashOf(const std::vector<uint8_t> &data)
        {
            uint64_t hash = 0xCBF29CE484222325ull ^ data.size();
            size_t i = 0;
            for (; i + 8u <= data.size(); i += 8u)
            {
                uint64_t word;
                std::memcpy(&word, data.data() + i, sizeof(word));
                hash = (hash ^ word) * 0x100000001B3ull;
                hash ^= hash >> 32u;
            }
            for (; i < data.size(); ++i)
                hash = (hash ^ data[i]) * 0x100000001B3ull;
            return hash;
        }

        // The state goes out page by page, a page of zeros as a single byte: most of a PS2's memory
        // is empty or repeats, and this costs no time.
        bool writeFile(const std::filesystem::path &path, const std::vector<uint8_t> &data)
        {
            std::error_code ec;
            std::filesystem::create_directories(path.parent_path(), ec);
            const std::filesystem::path partial = std::filesystem::path(path).concat(".tmp");
            {
                std::ofstream file(partial, std::ios::binary | std::ios::trunc);
                Header header;
                header.size = data.size();
                header.hash = hashOf(data);
                file.write(reinterpret_cast<const char *>(&header), sizeof(header));
                static constexpr std::array<uint8_t, kPage> zeros{};
                for (size_t at = 0; at < data.size() && file; at += kPage)
                {
                    const size_t size = std::min(kPage, data.size() - at);
                    const bool empty = std::memcmp(data.data() + at, zeros.data(), size) == 0;
                    file.put(empty ? 0 : 1);
                    if (!empty)
                        file.write(reinterpret_cast<const char *>(data.data() + at), static_cast<std::streamsize>(size));
                }
                file.flush();
                if (!file)
                {
                    file.close();
                    std::filesystem::remove(partial, ec);
                    return false;
                }
            }
            // Only a complete file takes the slot's name.
            std::filesystem::rename(partial, path, ec);
            return !ec;
        }

        // Empty text on success, otherwise what is wrong with the file.
        std::string readFile(const std::filesystem::path &path, std::vector<uint8_t> &data)
        {
            std::ifstream file(path, std::ios::binary);
            if (!file)
                return "is empty";
            Header header;
            header.magic = {};
            file.read(reinterpret_cast<char *>(&header), sizeof(header));
            if (!file || header.magic != kMagic || header.size > (1ull << 30u))
                return "is damaged";
            if (header.version != kVersion)
                return "was made by another version of the game";
            data.assign(static_cast<size_t>(header.size), 0u);
            for (size_t at = 0; at < data.size(); at += kPage)
            {
                const size_t size = std::min(kPage, data.size() - at);
                if (file.get() == 1)
                    file.read(reinterpret_cast<char *>(data.data() + at), static_cast<std::streamsize>(size));
                if (!file)
                    return "is damaged";
            }
            return hashOf(data) == header.hash ? std::string() : "is damaged";
        }

        void finish()
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_request = Request::None;
            g_pending.store(false, std::memory_order_release);
        }
    }

    void request(Request what, int slot)
    {
        if (what == Request::None || slot < 1 || slot > kSlotCount)
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_request != Request::None)
            return;
        g_request = what;
        g_slot = slot;
        g_deadline = std::chrono::steady_clock::now() + kPatience;
        g_pending.store(true, std::memory_order_release);
    }

    bool takeMessage(std::string &text)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_messages.empty())
            return false;
        text = std::move(g_messages.front());
        g_messages.erase(g_messages.begin());
        return true;
    }

    std::string describeSlot(int slot)
    {
        const std::string name = "Slot " + std::to_string(slot) + ": ";
        std::error_code ec;
        const auto written = std::filesystem::last_write_time(slotPath(slot), ec);
        if (ec)
            return name + "empty";
        const auto age = std::filesystem::file_time_type::clock::now() - written;
        const std::time_t when = std::chrono::system_clock::to_time_t(
            std::chrono::system_clock::now() - std::chrono::duration_cast<std::chrono::system_clock::duration>(age));
        char text[32] = {};
        std::strftime(text, sizeof(text), "%d %b %H:%M", std::localtime(&when));
        return name + text;
    }

    void registerExtra(std::function<void(iop::StateArchive &)> serialize)
    {
        g_extras.push_back(std::move(serialize));
    }

    bool pending() noexcept
    {
        return g_pending.load(std::memory_order_acquire);
    }

    void serializeExtras(iop::StateArchive &state)
    {
        state.section("port");
        for (const auto &extra : g_extras)
            extra(state);
    }

    void finishWriting()
    {
        if (g_writer.joinable())
            g_writer.join();
    }

    bool service(const BusyCheck &busy, const Serialize &serialize)
    {
        Request what;
        int slot;
        std::chrono::steady_clock::time_point deadline;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            what = g_request;
            slot = g_slot;
            deadline = g_deadline;
        }
        if (what == Request::None)
            return false;

        const std::string reason = busy(what == Request::Save);
        if (!reason.empty())
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                say((what == Request::Save ? "Can't save a state now: " : "Can't load a state now: ") + reason);
                finish();
            }
            return false;
        }

        finishWriting();
        if (what == Request::Save)
        {
            iop::StateArchive state;
            state.data().reserve(48u << 20u);
            if (!serialize(state) || !state.ok())
                say("The state could not be saved");
            else
            {
                // The game goes on while the file is written.
                g_writer = std::thread([slot, data = std::move(state.data())]()
                                       { say(writeFile(slotPath(slot), data) ? "Saved to " + slotName(slot)
                                                                             : "The state could not be written to " + slotName(slot)); });
            }
            finish();
            return false;
        }

        std::vector<uint8_t> data;
        const std::string problem = readFile(slotPath(slot), data);
        bool loaded = false;
        if (!problem.empty())
            say("Slot " + std::to_string(slot) + " " + problem);
        else
        {
            iop::StateArchive state(std::move(data));
            loaded = true;
            const bool accepted = serialize(state);
            if (accepted && state.ok() && state.atEnd())
                say("Loaded " + slotName(slot));
            else if (!accepted && state.ok())
            {
                loaded = false; // refused before anything was replaced
                say("Slot " + std::to_string(slot) + " was made by another version or at another aspect ratio");
            }
            else
                say("Slot " + std::to_string(slot) + " did not load completely: restart the game");
        }
        finish();
        return loaded;
    }
}

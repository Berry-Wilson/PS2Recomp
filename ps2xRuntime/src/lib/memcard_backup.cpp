#include "runtime/memcard_backup.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    // Backups are named by time, so names sort oldest first. Only folders named this way are ever
    // deleted, never anything else a player puts there.
    constexpr const char *kNamePattern = "YYYY-MM-DD_HHMMSS";

    bool isBackupName(const std::string &name)
    {
        if (name.size() != std::char_traits<char>::length(kNamePattern))
            return false;
        for (size_t i = 0; i < name.size(); ++i)
        {
            const char p = kNamePattern[i];
            const char c = name[i];
            if ((p == '-' || p == '_') ? c != p : (c < '0' || c > '9'))
                return false;
        }
        return true;
    }

    int envInt(const char *name, int fallback)
    {
        const char *value = std::getenv(name);
        return value && *value ? std::atoi(value) : fallback;
    }

    // The card's files by path relative to the card folder, with their contents.
    using Contents = std::map<std::string, std::string>;

    bool readTree(const fs::path &root, Contents &out)
    {
        out.clear();
        std::error_code ec;
        if (!fs::is_directory(root, ec))
            return false;
        for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
        {
            if (!it->is_regular_file(ec))
                continue;
            std::ifstream file(it->path(), std::ios::binary);
            if (!file)
                return false;
            out[fs::relative(it->path(), root, ec).generic_string()] =
                std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        }
        return !ec;
    }

    std::vector<fs::path> backupsOldestFirst(const fs::path &folder)
    {
        std::vector<fs::path> found;
        std::error_code ec;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        {
            if (it->is_directory(ec) && isBackupName(it->path().filename().string()))
                found.push_back(it->path());
        }
        std::sort(found.begin(), found.end());
        return found;
    }

    std::string timestampName()
    {
        const std::time_t now = std::time(nullptr);
        std::tm local{};
#if defined(_WIN32)
        localtime_s(&local, &now);
#else
        localtime_r(&now, &local);
#endif
        char name[32];
        std::strftime(name, sizeof(name), "%Y-%m-%d_%H%M%S", &local);
        return name;
    }

    class Backups
    {
    public:
        void start(const fs::path &card)
        {
            m_card = card;
            m_folder = card.parent_path() / (card.filename().string() + "-backups");
            m_interval = std::chrono::minutes(std::max(0, envInt("PS2X_MEMCARD_BACKUP_MINUTES", 15)));
            m_keep = std::max(0, envInt("PS2X_MEMCARD_BACKUPS", 3));
            if (m_interval.count() == 0 || m_keep == 0 || m_thread.joinable())
                return;
            m_thread = std::thread([this] { run(); });
        }

        void stop()
        {
            if (!m_thread.joinable())
                return;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_stopping = true;
            }
            m_wake.notify_all();
            m_thread.join();
        }

    private:
        void run()
        {
            backUpIfChanged();
            std::unique_lock<std::mutex> lock(m_mutex);
            while (!m_wake.wait_for(lock, m_interval, [this] { return m_stopping; }))
            {
                lock.unlock();
                backUpIfChanged();
                lock.lock();
            }
            lock.unlock();
            backUpIfChanged();
        }

        void backUpIfChanged()
        {
            // The game may be saving while the card is read: read it until two reads in a row agree.
            Contents card;
            Contents again;
            for (int attempt = 0;; ++attempt)
            {
                if (!readTree(m_card, card) || card.empty())
                    return;
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                if (readTree(m_card, again) && again == card)
                    break;
                if (attempt == 4)
                    return; // still changing: try again next time
            }

            std::vector<fs::path> existing = backupsOldestFirst(m_folder);
            Contents newest;
            if (!existing.empty() && readTree(existing.back(), newest) && newest == card)
                return;

            const fs::path target = m_folder / timestampName();
            const fs::path partial = m_folder / (target.filename().string() + ".partial");
            std::error_code ec;
            fs::remove_all(partial, ec);
            for (const auto &[relative, bytes] : card)
            {
                const fs::path file = partial / fs::path(relative);
                fs::create_directories(file.parent_path(), ec);
                std::ofstream out(file, std::ios::binary);
                out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                if (!out)
                {
                    std::fprintf(stderr, "[memcard] backup failed writing %s\n", file.string().c_str());
                    fs::remove_all(partial, ec);
                    return;
                }
            }
            fs::rename(partial, target, ec);
            if (ec)
            {
                std::fprintf(stderr, "[memcard] backup failed: %s\n", ec.message().c_str());
                fs::remove_all(partial, ec);
                return;
            }
            std::fprintf(stderr, "[memcard] backed up the memory card to %s\n", target.string().c_str());

            existing = backupsOldestFirst(m_folder);
            for (size_t i = 0; i + static_cast<size_t>(m_keep) < existing.size(); ++i)
                fs::remove_all(existing[i], ec);
        }

        fs::path m_card;
        fs::path m_folder;
        std::chrono::minutes m_interval{15};
        int m_keep = 3;
        std::thread m_thread;
        std::mutex m_mutex;
        std::condition_variable m_wake;
        bool m_stopping = false;
    };

    Backups &backups()
    {
        static Backups instance;
        return instance;
    }
}

namespace ps2x::memcard_backup
{
    void start(const fs::path &cardFolder)
    {
        backups().start(cardFolder);
    }

    void stop()
    {
        backups().stop();
    }
}

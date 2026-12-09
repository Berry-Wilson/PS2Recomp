#pragma once

#include <filesystem>

// Automatic memory card backups. The card is a folder (mc0); copies of it go to a folder beside it,
// "<card>-backups/<date>_<time>", never inside it, where the game would see them. One is made when
// the game starts and then every PS2X_MEMCARD_BACKUP_MINUTES (default 15; 0 turns backups off), but
// only when the card has changed since the newest backup. The newest PS2X_MEMCARD_BACKUPS (default 3)
// are kept (0 also turns backups off); older automatic ones are deleted. Runs on a thread of its own.
namespace ps2x::memcard_backup
{
    void start(const std::filesystem::path &cardFolder);
    void stop(); // makes a last backup if the card changed, then ends the thread
}

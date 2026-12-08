// RL-NX: Preserve the preceding session before opening a new log with its own first-line build stamp.
#pragma once
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <fcntl.h>
#include <sys/stat.h>

namespace rlnx {
inline int open_session_log(const char* path, char* archived, size_t capacity) {
    if (!path || !archived || !capacity) { errno = EINVAL; return -1; }
    archived[0] = 0;
    struct stat status{};
    if (stat(path, &status) == 0) {
        // RL-NX: Never truncate the previous log if archiving cannot complete.
        if ((status.st_mode & S_IFMT) != S_IFREG) { errno = EINVAL; return -1; }
        const char* slash = std::strrchr(path, '/');
        const int prefix = slash ? int(slash + 1 - path) : 0;
        for (uint32_t index = 1; ; ++index) {
            const int length = std::snprintf(archived, capacity, "%.*slog-%06u.txt", prefix, path, unsigned(index));
            if (length < 0 || size_t(length) >= capacity) { errno = ENAMETOOLONG; return -1; }
            if (stat(archived, &status) == 0) {
                if (index == UINT32_MAX) { errno = EOVERFLOW; return -1; }
                continue;
            }
            if (errno != ENOENT || std::rename(path, archived) != 0) return -1;
            break;
        }
    } else if (errno != ENOENT) {
        return -1;
    }
    // RL-NX: Exclusive creation protects existing evidence even if another launcher creates log.txt concurrently.
    return open(path, O_WRONLY | O_CREAT | O_EXCL, 0666);
}
} // namespace rlnx

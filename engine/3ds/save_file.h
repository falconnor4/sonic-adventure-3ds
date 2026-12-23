/* The 3DS SD filesystem can refuse a rename onto an existing file.
 * Keep the last complete save until the new one has its final name. */
#pragma once

#include <errno.h>
#include <stdio.h>
#include <string>
#include <sys/stat.h>

namespace sa3ds_save {

/* A missing destination with a previous file means the second rename
 * never completed. Restore it before the loader can format a new card. */
inline bool recover(const char *name)
{
    struct stat st;

    if (stat(name, &st) == 0) {
        return S_ISREG(st.st_mode);
    }
    if (errno != ENOENT) {
        return false;
    }
    std::string previous = std::string(name) + ".sa3ds-prev";

    if (stat(previous.c_str(), &st) != 0) {
        return errno == ENOENT;
    }
    return S_ISREG(st.st_mode) && rename(previous.c_str(), name) == 0;
}

/* fresh has already been written and closed successfully. */
inline bool install(const char *name, const char *fresh)
{
    if (!recover(name)) {
        return false;
    }
    struct stat st;
    if (stat(name, &st) != 0) {
        return errno == ENOENT && rename(fresh, name) == 0;
    }
    std::string previous = std::string(name) + ".sa3ds-prev";

    /* A completed save can leave the previous file behind on power loss. */
    if (stat(previous.c_str(), &st) == 0) {
        if (!S_ISREG(st.st_mode) || remove(previous.c_str()) != 0) {
            return false;
        }
    } else if (errno != ENOENT) {
        return false;
    }
    if (rename(name, previous.c_str()) != 0) {
        return false;
    }
    if (rename(fresh, name) != 0) {
        /* If this too fails, recover() will try again on the next read. */
        rename(previous.c_str(), name);
        return false;
    }
    remove(previous.c_str());
    return true;
}

} // namespace sa3ds_save

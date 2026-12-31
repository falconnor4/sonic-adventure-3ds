/* The 3DS SD filesystem can refuse a rename onto an existing file.
 * Keep the last complete save until the new one has its final name. */
#pragma once

#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>

namespace sa3ds_save {

inline bool make_path(char *out, size_t cap, const char *name, const char *suffix)
{
    int n = snprintf(out, cap, "%s%s", name, suffix);
    return n > 0 && static_cast<size_t>(n) < cap;
}

/* A missing or zero-byte destination with a non-empty previous file means the
 * last save was interrupted before rename/flush completed. Restore it before
 * the loader can treat the card as corrupt or format a new card. */
inline bool recover(const char *name)
{
    struct stat st, prev_st;
    char previous[320];
    bool has_prev = make_path(previous, sizeof previous, name, ".sa3ds-prev") &&
                    stat(previous, &prev_st) == 0 && S_ISREG(prev_st.st_mode) &&
                    prev_st.st_size > 0;

    if (stat(name, &st) == 0) {
        if (!S_ISREG(st.st_mode)) {
            return false;
        }
        if (st.st_size == 0 && has_prev) {
            remove(name);
            return rename(previous, name) == 0;
        }
        return true;
    }
    if (errno != ENOENT) {
        return false;
    }
    if (!has_prev) {
        return true;
    }
    return rename(previous, name) == 0;
}

/* fresh has already been written, fsynced, and closed successfully. */
inline bool install(const char *name, const char *fresh)
{
    if (!recover(name)) {
        remove(fresh);
        return false;
    }
    struct stat st;
    if (stat(name, &st) != 0) {
        if (errno == ENOENT && rename(fresh, name) == 0) {
            return true;
        }
        remove(fresh);
        return false;
    }
    char previous[320];
    if (!make_path(previous, sizeof previous, name, ".sa3ds-prev")) {
        remove(fresh);
        return false;
    }

    /* A completed save can leave the previous file behind on power loss. */
    if (stat(previous, &st) == 0) {
        if (!S_ISREG(st.st_mode) || remove(previous) != 0) {
            remove(fresh);
            return false;
        }
    } else if (errno != ENOENT) {
        remove(fresh);
        return false;
    }
    if (rename(name, previous) != 0) {
        remove(fresh);
        return false;
    }
    if (rename(fresh, name) != 0) {
        /* If this too fails, recover() will try again on the next read. */
        rename(previous, name);
        remove(fresh);
        return false;
    }
    remove(previous);
    return true;
}

} // namespace sa3ds_save

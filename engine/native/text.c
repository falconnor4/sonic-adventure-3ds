/* the US release's English in place of the game's Japanese lines, where
 * engine/tools/usdisc.py found the line the US build shows in a Japanese
 * line's place: TEXT_EN.BIN in the US files' directory, as usdisc.py's
 * docstring lays it out. bitmap_print asks for each line it prints */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "native.h"

/* the table's bytes, its rows' count, and its rows */
static uint8_t *table;
static uint32_t rows;
static const uint8_t *row_bytes;
/* nonzero once the table was looked for */
static int looked;
/* the event's module and the stage's or field's that the game last read, by
 * the disc's names, which the table's lines pair within */
static char event_module[16], stage_module[16];
/* the lines given with their layout byte, which the table holds without */
static char lines[4][1024];
static unsigned next_line;

static uint32_t read32(const uint8_t *at)
{
    return (uint32_t)at[0] | (uint32_t)at[1] << 8 | (uint32_t)at[2] << 16 |
           (uint32_t)at[3] << 24;
}

/* the 32-bit FNV-1a hash of module, a zero, and line */
static uint32_t line_hash(const char *module, const char *line)
{
    uint32_t h = 0x811c9dc5U;

    for (const char *c = module; *c; c++) {
        h = (h ^ (uint8_t)*c) * 0x01000193U;
    }
    h *= 0x01000193U;
    for (const char *c = line; *c; c++) {
        h = (h ^ (uint8_t)*c) * 0x01000193U;
    }
    return h;
}

static void load(void)
{
    char path[1024];
    FILE *file;
    long size;

    looked = 1;
    if (!native_disc_extra) {
        return;
    }
    snprintf(path, sizeof path, "%s/TEXT_EN.BIN", native_disc_extra);
    if (!(file = fopen(path, "rb"))) {
        return;
    }
    if (fseek(file, 0, SEEK_END) == 0 && (size = ftell(file)) >= 12 &&
        fseek(file, 0, SEEK_SET) == 0 && (table = malloc((size_t)size + 1)) &&
        fread(table, 1, (size_t)size, file) == (size_t)size &&
        !memcmp(table, "SATEXT1", 8) &&
        12 + 12 * (uint64_t)read32(table + 8) <= (uint64_t)size) {
        table[size] = 0;
        rows = read32(table + 8);
        row_bytes = table + 12;
        fprintf(stderr, "sa1: the US release's English text, %lu lines\n",
                (unsigned long)rows);
    } else {
        free(table);
        table = NULL;
    }
    fclose(file);
}

/* the English that pairs with line within module, or NULL */
static const char *english(const char *module, const char *line)
{
    uint32_t hash = line_hash(module, line);
    uint32_t low = 0, high = rows;

    while (low < high) {
        uint32_t mid = low + (high - low) / 2;

        if (read32(row_bytes + 12 * mid) < hash) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    for (; low < rows && read32(row_bytes + 12 * low) == hash; low++) {
        const char *key = (const char *)table + read32(row_bytes + 12 * low + 4);

        if (!strcmp(key, module) && !strcmp(key + strlen(key) + 1, line)) {
            return (const char *)table + read32(row_bytes + 12 * low + 8);
        }
    }
    return NULL;
}

/* whether upper, a name in capitals, names a module of the game's code
 * that holds lines, past an event's: a field's, a stage's, a boss's, a
 * garden's, or another's of its own */
static int lines_module(const char *upper)
{
    static const char *const starts[] = {"ADV", "STG", "B_", "AL_"};
    static const char *const whole[] = {"SUMMARY.PRS", "ADVERTISE.PRS", "MINICART.PRS",
                                        "SBOARD.PRS", "SHOOTING.PRS", "TIKAL_PROG.PRS"};

    for (size_t i = 0; i < sizeof starts / sizeof *starts; i++) {
        if (!strncmp(upper, starts[i], strlen(starts[i]))) {
            return 1;
        }
    }
    for (size_t i = 0; i < sizeof whole / sizeof *whole; i++) {
        if (!strcmp(upper, whole[i])) {
            return 1;
        }
    }
    return 0;
}

void native_text_read(const char *name)
{
    char upper[16];
    size_t i;

    for (i = 0; name[i] && i + 1 < sizeof upper; i++) {
        upper[i] = (char)toupper((unsigned char)name[i]);
    }
    upper[i] = 0;
    if (name[i] || i < 5 || strcmp(upper + i - 4, ".PRS")) {
        return;
    }
    if (upper[0] == 'E' && upper[1] == 'V' && i == 10) {
        memcpy(event_module, upper, i + 1);
    } else if (lines_module(upper)) {
        memcpy(stage_module, upper, i + 1);
    }
}

const char *native_text(const char *text)
{
    const char *line = text, *found;
    char *out;

    if (!native_text_english || !text) {
        return text;
    }
    if (!looked) {
        load();
    }
    if (!table) {
        return text;
    }
    if (*line == '\a' || *line == '\t') {
        line++;
    }
    if (!*line || !(found = event_module[0] ? english(event_module, line) : NULL)) {
        if (!*line || !(found = stage_module[0] ? english(stage_module, line) : NULL)) {
            if (!*line || !(found = english("", line))) {
                return text;
            }
        }
    }
    if (line == text) {
        return found;
    }
    out = lines[next_line++ % 4];
    out[0] = text[0];
    snprintf(out + 1, sizeof lines[0] - 1, "%s", found);
    return out;
}

/* the PC backend's sound, as sound.h says. a program bank is SEGA's SMPB as
 * the driver reads it. it holds a header, programs of up to four layers, and
 * in each layer splits of 48 bytes. a split holds the AICA's channel
 * registers, then its key range, its own note and its fine tune. the backend
 * plays a split from those registers as the AICA plays a channel. a split's
 * sample address counts from the bank's start. the DSP runs an fx program.
 * the mix adds its outputs at the levels and pans of an fx output set.
 * qsound places a channel by rewriting the program's coefficients as the
 * driver does */
#include "sound.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace pc {
namespace {

enum { ENTRY_COMMAND = 1, ENTRY_BANK = 2, ENTRY_STREAM = 3 };
enum { PHASE_ATTACK, PHASE_DECAY1, PHASE_DECAY2, PHASE_RELEASE };
enum { FORMAT_PCM16 = 0, FORMAT_PCM8 = 1, FORMAT_ADPCM = 2 };

constexpr uint32_t QUEUE = SA_PC_SOUND_QUEUE;
/* the mix's rate: SA_PC_SOUND_RATE, the AICA's, but where Sound::set_rate
 * chose another before the first note. RATE_SCALE carries a voice's step,
 * which is the AICA's, to it */
double RATE = SA_PC_SOUND_RATE;
double RATE_SCALE = 1.0;
/* 1 / RATE, so a stream's step multiplies where the ARM11's double divide
 * took dozens of cycles each frame */
double RATE_PER = 1.0 / SA_PC_SOUND_RATE;
constexpr double LEVELS = 1024.0;
constexpr double TL_DB = 0.375; /* a total level's step, in dB */
/* the mix's scale: a voice or a stream at its loudest takes full scale, and
 * the sum clamps */
constexpr float MASTER = 1.0F;

/* the time in ms an envelope's rate of 0 to 63 takes over the whole range.
 * ATTACK_MS serves attack, and DECAY_MS decay and release. a time of 0
 * holds, and -1 is at once. the times are MAME's aica.cpp's ARTimes and
 * DRTimes, under its BSD-3-Clause licence:
 *
 * Copyright (c) ElSemi, Deunan Knute, R. Belmont
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS
 * IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 * LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 * NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. */
constexpr double ATTACK_MS[64] = {
    0,    0,    8100, 6900, 6000, 4800, 4000, 3400, 3000, 2400, 2000,
    1700, 1500, 1200, 1000, 860,  760,  600,  500,  430,  380,  300,
    250,  220,  190,  150,  130,  110,  95,   76,   63,   55,   47,
    38,   31,   27,   24,   19,   15,   13,   12,   9.4,  7.9,  6.8,
    6.0,  4.7,  3.8,  3.4,  3.0,  2.4,  2.0,  1.8,  1.6,  1.3,  1.1,
    0.93, 0.85, 0.65, 0.53, 0.44, 0.40, 0.35, -1,   -1};
constexpr double DECAY_MS[64] = {
    0,     0,     118200, 101300, 88600, 70900, 59100, 50700, 44300, 35500,
    29600, 25300, 22200,  17700,  14800, 12700, 11100, 8900,  7400,  6300,
    5500,  4400,  3700,   3200,   2800,  2200,  1800,  1600,  1400,  1100,
    920,   790,   690,    550,    460,   390,   340,   270,   230,   200,
    170,   140,   110,    98,     85,    68,    57,    49,    43,    34,
    28,    25,    22,     18,     14,    12,    11,    8.5,   7.1,   6.1,
    5.4,   4.3,   3.6,    3.1};

/* LFO_HZ is the LFO's frequency by its LFOF of 0 to 31. PITCH_CENTS and
 * LEVEL_DB are its depths by PLFOS and ALFOS. MAME's aica.cpp gives them,
 * under the licence above */
constexpr double LFO_HZ[32] = {0.17, 0.19, 0.23, 0.27, 0.34, 0.39, 0.45, 0.55,
                               0.68, 0.78, 0.92, 1.10, 1.39, 1.60, 1.87, 2.27,
                               2.87, 3.31, 3.92, 4.79, 6.15, 7.18, 8.60, 10.8,
                               14.4, 17.2, 21.5, 28.7, 43.1, 57.4, 86.1, 172.3};
constexpr double PITCH_CENTS[8] = {0,    7.0,   13.5,  27.0,
                                   55.0, 112.0, 230.0, 494.0};
constexpr double LEVEL_DB[8] = {0, 0.4, 0.8, 1.5, 3.0, 6.0, 12.0, 24.0};
enum { WAVE_SAW, WAVE_SQUARE, WAVE_TRIANGLE, WAVE_NOISE };
/* where the game's driver keeps qsound's table in sound memory. qsound
 * places QSOUND_CHANNELS channels. each has a send to each of the program's
 * QSOUND_MIXES mixes. the sends are the program's coefficients from
 * QSOUND_SENDS on, a mix's channels together */
constexpr uint32_t QSOUND_TABLE = 0x3bf0;
constexpr uint32_t QSOUND_CHANNELS = 4;
constexpr uint32_t QSOUND_MIXES = 4;
constexpr uint32_t QSOUND_SENDS = 84;
/* a program bank's split, in bytes */
constexpr uint32_t SPLIT = 0x30;
/* a sequence's events that are neither a note nor midi: one whose next byte
 * goes unread, the sequence's end, and a tempo */
constexpr uint32_t EVENT_UNREAD = 0x82, EVENT_END = 0x83, EVENT_TEMPO = 0x84;

/* the AICA's ADPCM: a code is a sign bit over a 3-bit size. ADPCM_SIZE
 * gives the change by the size, in eighths of the step. ADPCM_SCALE scales
 * the step for the next code, in 256ths. the step stays from ADPCM_LEAST to
 * ADPCM_MOST */
constexpr int ADPCM_SIZE[8] = {1, 3, 5, 7, 9, 11, 13, 15};
constexpr int ADPCM_SCALE[8] = {230, 230, 230, 230, 307, 409, 512, 614};
constexpr int ADPCM_LEAST = 0x7f, ADPCM_MOST = 0x6000;

/* an ADX block holds a 2-byte scale, then 4-bit codes, a byte's high code
 * first. ADX_STEP gives a low code's signed value */
constexpr int ADX_STEP[16] = {0,  1,  2,  3,  4,  5,  6,  7,
                              -8, -7, -6, -5, -4, -3, -2, -1};
constexpr uint32_t ADX_BLOCK = 18;
/* an ADX header's loop, as sa_audio_stream says a file holds one: the count
 * of loops, the loop's first sample and the sample it ends before. a header
 * that holds them has ADX_LOOP_HEADER bytes or more */
constexpr uint32_t ADX_LOOPS = 0x16;
constexpr uint32_t ADX_LOOP_START = 0x1c;
constexpr uint32_t ADX_LOOP_END = 0x24;
constexpr uint32_t ADX_LOOP_HEADER = 0x30;

uint32_t read16(const uint8_t *at)
{
    return static_cast<uint32_t>(at[0] | at[1] << 8);
}

uint32_t read32(const uint8_t *at)
{
    return read16(at) | read16(at + 2) << 16;
}

uint32_t big16(const uint8_t *at)
{
    return static_cast<uint32_t>(at[0] << 8 | at[1]);
}

uint32_t big32(const uint8_t *at)
{
    return big16(at) << 16 | big16(at + 2);
}

inline int32_t clamp16(int32_t x)
{
#if defined(__arm__) && !defined(__thumb__)
    int32_t out;

    __asm__("ssat %0, #16, %1" : "=r"(out) : "r"(x));
    return out;
#else
    return x > 32767 ? 32767 : x < -32768 ? -32768 : x;
#endif
}

/* an ADPCM code's sample and step, from the sample and step before it */
inline void adpcm_decode(uint32_t code, int32_t &value, int32_t &quant)
{
    int32_t change = static_cast<int32_t>(
        (static_cast<uint32_t>(quant) * static_cast<uint32_t>(ADPCM_SIZE[code & 7])) >> 3);

    /* the change holds at 0x7fff, as on the AICA */
    change = change > 0x7fff ? 0x7fff : change;
    value = clamp16(value + (code & 8 ? -change : change));
    quant = (quant * ADPCM_SCALE[code & 7]) >> 8;
    quant = quant < ADPCM_LEAST  ? ADPCM_LEAST
            : quant > ADPCM_MOST ? ADPCM_MOST
                                 : quant;
}

/* it returns bank + offset where count records of each bytes fit in size,
 * and null otherwise. it divides, so no sum wraps */
const uint8_t *within(const uint8_t *bank, uint32_t size, uint32_t offset,
                      uint32_t count, uint32_t each)
{
    return offset <= size && count <= (size - offset) / each ? bank + offset
                                                             : nullptr;
}

/* the offset of a program bank's table of levels, or 0 where it has none */
uint32_t levels_at(const uint8_t *bank)
{
    return read32(bank + 0x1c) ? read32(bank + 0x18) : 0;
}

/* whether bank is a program bank whose tables all lie within size. its
 * header holds the programs' table's offset at 0x10 and their count at
 * 0x14. a layer holds its count of splits, then the first's offset. an
 * offset of 0 is a program or a layer the bank goes without */
bool programs_whole(const uint8_t *bank, uint32_t size)
{
    if (size < 0x30 || memcmp(bank, "SMPB", 4) != 0) {
        return false;
    }
    uint32_t count = read32(bank + 0x14), levels = levels_at(bank);
    const uint8_t *table = within(bank, size, read32(bank + 0x10), count, 4);

    if (!table || (levels && !within(bank, size, levels, 128, 1))) {
        return false;
    }
    for (uint32_t p = 0; p < count; p++) {
        uint32_t program = read32(table + 4 * p);
        const uint8_t *layers = within(bank, size, program, 4, 4);

        if (!program) {
            continue;
        }
        if (!layers) {
            return false;
        }
        for (uint32_t layer = 0; layer < 4; layer++) {
            uint32_t at = read32(layers + 4 * layer);
            const uint8_t *head = within(bank, size, at, 1, 16);

            if (at && (!head || !within(bank, size, read32(head + 4),
                                        read32(head), SPLIT))) {
                return false;
            }
        }
    }
    return true;
}

/* a rate's change of level a frame, from its time over the whole range */
double per_frame(double ms)
{
    if (ms == 0) {
        return 0;
    }
    if (ms < 0) {
        return LEVELS;
    }
    return LEVELS / (ms * RATE / 1000.0);
}

double decibels(double db)
{
    return pow(10.0, db / 20.0);
}

/* the gain of an envelope's level, from 0 to LEVELS - 1. each whole level's
 * gain is worked out once, not each frame of each voice. a level between two
 * takes the line between their gains, which strays from the curve by under
 * 0.0002 dB */
/* built as the program starts, where a function's own static would test a
 * guard behind a memory barrier each call: each frame of each voice */
const struct EnvelopeGains {
    float at[static_cast<int>(LEVELS) + 1];
    uint16_t q15[static_cast<int>(LEVELS) + 1];

    EnvelopeGains()
    {
        for (int i = 0; i <= static_cast<int>(LEVELS); i++) {
            double g = decibels(-i * 3.0 / 32.0);

            at[i] = static_cast<float>(g);
            q15[i] = static_cast<uint16_t>(g * 32768.0 + 0.5);
        }
    }
} gains;

float envelope_gain(double level)
{
    int whole = static_cast<int>(level);
    float part = static_cast<float>(level - whole);

    return gains.at[whole] + (gains.at[whole + 1] - gains.at[whole]) * part;
}

const uint16_t *envelope_q15()
{
    return gains.q15;
}

/* the filter's damping by its resonance Q. the AICA documents a resonance of
 * -3 dB at 0, rising 0.75 dB a step. this curve gives the same at 4 and
 * 1.9 dB more at 31 */
double damping(uint32_t q)
{
    return q < 4    ? 1.5 - q / 8.0
           : q < 12 ? 1 - (q - 4) / 16.0
           : q < 20 ? 0.5 - (q - 12) / 32.0
                    : 0.25 - (q - 20) / 64.0;
}

/* a stream's volume, in tenths of a dB, as the library carries it to the
 * driver. sofdec's mw_rna.c makes it an attenuation of 0 to 255. mw_sdcs.c
 * makes that a port's volume of -127 to 127. the driver gives the stream's
 * channels a total level of twice the port's fall below 0. the factor of two
 * is inferred, not read */
float stream_gain(int32_t vol)
{
    int32_t att = vol >= 0 ? 0 : vol <= -999 ? 255 : (vol * 255 - 128) / -999;
    int32_t fall = att * 10 / 18;
    int32_t port = att <= 0 ? 127 : fall > 127 ? -127 : -fall;
    int32_t tl = port < 0 ? -2 * port : 0;

    return static_cast<float>(decibels(-TL_DB * tl));
}

/* the gain of a send level as DISDL, IMXL and EFSDL take it. it falls 3 dB
 * a step below 15, and 0 is silent */
double send_gain(int level)
{
    return level > 0 ? decibels(-3.0 * (15 - (level > 15 ? 15 : level))) : 0;
}

/* the gains of a pan as DIPAN and EFPAN take it. its low 4 bits lower the
 * far side 3 dB a step, to silence at 15. with 0x10 set the far side is
 * the right */
void pan_gains(int pan, double &left, double &right)
{
    left = right = 1;
    if (pan & 15) {
        double away = (pan & 15) == 15 ? 0 : decibels(-3.0 * (pan & 15));

        (pan & 16 ? right : left) *= away;
    }
}

/* level once the driver adds add to it. add counts in 255ths of the room
 * between level and 255 */
int total_level(int level, int add)
{
    return level + add * (255 - level) / 255;
}

/* a tick's length in frames at a sequence's tempo. a tick lasts
 * tempo / 800 ms, and the 800 is inferred, not read */
double tick_frames(uint32_t tempo)
{
    return RATE * tempo / 800.0 / 1000.0;
}

} // namespace

bool Sound::create()
{
    memory_ = static_cast<uint8_t *>(calloc(SOUND_MEMORY, 1));
    bytes_ = static_cast<uint8_t *>(malloc(SOUND_BYTES));
    queue_ = static_cast<Entry *>(calloc(QUEUE, sizeof(Entry)));
    for (Stream &s : streams_) {
#ifdef SA_3DS
        s.data = static_cast<uint8_t *>(malloc(STREAM_WINDOW));
        s.file = nullptr;
        s.room = STREAM_WINDOW;
#else
        s.data = static_cast<uint8_t *>(malloc(STREAM_BYTES));
#endif
        s.gain = 1;
    }
    for (float &gain : port_gain_) {
        gain = 1;
    }
    for (auto &port : channels_) {
        for (Channel &c : port) {
            c = Channel{};
        }
    }
    bool made = memory_ && bytes_ && queue_;

    for (const Stream &s : streams_) {
        made = made && s.data;
    }
    if (!made) {
        destroy();
    }
    return made;
}

void Sound::destroy()
{
#ifdef SA_3DS
    pcm_cache_clear(false);
    drain_deferred_pcm_frees();
    if (queue_ != nullptr) {
        uint32_t head = head_.load(std::memory_order_relaxed);
        uint32_t tail = tail_.load(std::memory_order_relaxed);

        while (head != tail) {
            Entry &e = queue_[head % QUEUE];

            if (e.what == ENTRY_STREAM && e.file != nullptr) {
                fclose(static_cast<FILE *>(e.file));
                e.file = nullptr;
            }
            head++;
        }
    }
#endif
    free(memory_);
    free(bytes_);
    free(queue_);
    memory_ = bytes_ = nullptr;
    queue_ = nullptr;
    for (Stream &s : streams_) {
        stream_close(s);
        free(s.data);
        s.data = nullptr;
    }
}

void Sound::stream_close(Stream &s)
{
#ifdef SA_3DS
    if (s.file != nullptr) {
        fclose(static_cast<FILE *>(s.file));
        s.file = nullptr;
    }
    s.window_at = 0;
    s.window_bytes = 0;
#else
    (void)s;
#endif
}

const uint8_t *Sound::stream_at(Stream &s, uint32_t at, uint32_t n)
{
    if (n > s.bytes || at > s.bytes - n) {
        return nullptr;
    }
#ifdef SA_3DS
    if (s.file != nullptr &&
        (at < s.window_at || n > s.window_bytes || at - s.window_at > s.window_bytes - n)) {
        FILE *file = static_cast<FILE *>(s.file);
        const uint32_t cur_end = s.window_at + s.window_bytes;

        /* Sequential boundary straddle: preserve the <= (n-1) tail bytes and
         * keep reading forward from cur_end with zero backward fseek. */
        if (s.window_bytes > 0 && at >= s.window_at && at < cur_end &&
            cur_end - at < n && n <= STREAM_WINDOW) {
            const uint32_t keep = cur_end - at;
            const uint32_t want = STREAM_WINDOW - keep;

            memmove(s.data, s.data + (at - s.window_at), keep);
            uint32_t got = static_cast<uint32_t>(fread(s.data + keep, 1, want, file));

            s.window_at = at;
            s.window_bytes = keep + got;
        } else {
            uint32_t aligned = at & ~4095U;

            if (n > STREAM_WINDOW || at - aligned > STREAM_WINDOW - n) {
                aligned = at;
            }
            const bool contiguous = s.window_bytes > 0 && aligned == cur_end;

            s.window_at = aligned;
            s.window_bytes = 0;
            if (contiguous) {
                s.window_bytes = static_cast<uint32_t>(fread(s.data, 1, STREAM_WINDOW, file));
            } else if (fseek(file, static_cast<long>(s.base + aligned), SEEK_SET) == 0) {
                s.window_bytes = static_cast<uint32_t>(fread(s.data, 1, STREAM_WINDOW, file));
            }
        }
        if (at < s.window_at || n > s.window_bytes ||
            at - s.window_at > s.window_bytes - n) {
            return nullptr;
        }
    }
    return s.data + (at - s.window_at);
#else
    return s.data + at;
#endif
}

/* what the queue refuses is lost. the next render first carries out what
 * was queued before the refusal, then silences what plays. until then the
 * queue takes nothing more, so the silence falls where the refusal did. a
 * program or sequence bank refused is forgotten then. so its notes go
 * unplayed, not played from the bank it was to replace */
void Sound::lose(const sa_audio_bank *bank, uint32_t count)
{
    if (bank && bank->number < BANKS &&
        (bank->kind == SA_BANK_PROGRAMS || bank->kind == SA_BANK_SEQUENCES)) {
        lost_banks_[bank->kind == SA_BANK_SEQUENCES][bank->number / 64]
            .fetch_or(1ULL << bank->number % 64, std::memory_order_relaxed);
    }
    refused_.fetch_add(count, std::memory_order_relaxed);
    lost_.fetch_add(1, std::memory_order_release);
}

bool Sound::push(const Entry &entry, const void *data, uint32_t bytes)
{
    uint32_t tail = tail_.load(std::memory_order_relaxed);
    uint32_t queued = tail - head_.load(std::memory_order_acquire);
    uint64_t at = bytes_tail_;
    const sa_audio_bank *bank =
        entry.what == ENTRY_BANK ? &entry.bank : nullptr;

    if (lost_.load(std::memory_order_acquire) != 0 || queued >= QUEUE ||
        bytes > SOUND_BYTES) {
        lose(bank, 1);
        return false;
    }
    if (at % SOUND_BYTES + bytes > SOUND_BYTES) {
        at += SOUND_BYTES - at % SOUND_BYTES;
    }
    if (at + bytes - bytes_head_.load(std::memory_order_acquire) >
        SOUND_BYTES) {
        lose(bank, 1);
        return false;
    }
    Entry &slot = queue_[tail % QUEUE];

    slot = entry;
    slot.at = at;
    slot.end = bytes ? at + bytes : 0;
    if (bytes) {
        memcpy(bytes_ + at % SOUND_BYTES, data, bytes);
        bytes_tail_ = at + bytes;
    }
    tail_.store(tail + 1, std::memory_order_release);
    if (queued + 1 > most_queued_.load(std::memory_order_relaxed)) {
        most_queued_.store(queued + 1, std::memory_order_relaxed);
    }
    return true;
}

/* the commands go in whole or not at all. the places past the tail are the
 * game's thread's to write. the render reads none of them until the tail
 * moves, and it moves once, past them all */
sa_result Sound::submit(const sa_audio_command *commands, uint32_t count)
{
    uint32_t tail = tail_.load(std::memory_order_relaxed);
    uint32_t queued = tail - head_.load(std::memory_order_acquire);

    if (count > QUEUE - queued ||
        (count != 0 && lost_.load(std::memory_order_acquire) != 0)) {
        lose(nullptr, count);
        return SA_ERR_FULL;
    }
    for (uint32_t i = 0; i < count; i++) {
        Entry &slot = queue_[(tail + i) % QUEUE];

        slot = Entry{};
        slot.what = ENTRY_COMMAND;
        slot.command = commands[i];
    }
    tail_.store(tail + count, std::memory_order_release);
    if (queued + count > most_queued_.load(std::memory_order_relaxed)) {
        most_queued_.store(queued + count, std::memory_order_relaxed);
    }
    return SA_OK;
}

sa_result Sound::load(const sa_audio_bank &bank)
{
    Entry entry{};

    if (bank.address > SOUND_MEMORY ||
        bank.bytes > SOUND_MEMORY - bank.address ||
        (bank.data == nullptr && bank.bytes != 0)) {
        return SA_ERR_INVALID;
    }
    if (bank.kind == SA_BANK_PROGRAMS &&
        !programs_whole(static_cast<const uint8_t *>(bank.data), bank.bytes)) {
        return SA_ERR_INVALID;
    }
    entry.what = ENTRY_BANK;
    entry.bank = bank;
    entry.bank.data = nullptr;
    return push(entry, bank.data, bank.bytes) ? SA_OK : SA_ERR_FULL;
}

sa_result Sound::stream(uint32_t index, const void *data, uint32_t bytes)
{
    Entry entry{};

    if (index >= STREAMS || bytes > STREAM_BYTES || bytes > SOUND_BYTES || data == nullptr) {
        return SA_ERR_INVALID;
    }
    entry.what = ENTRY_STREAM;
    entry.stream = index;
    return push(entry, data, bytes) ? SA_OK : SA_ERR_FULL;
}

#ifdef SA_3DS
sa_result Sound::stream_file(uint32_t index, void *file, uint32_t base,
                             uint32_t bytes)
{
    Entry entry{};

    if (index >= STREAMS || file == nullptr) {
        if (file != nullptr) {
            fclose(static_cast<FILE *>(file));
        }
        return SA_ERR_INVALID;
    }
    setvbuf(static_cast<FILE *>(file), nullptr, _IONBF, 0);
    entry.what = ENTRY_STREAM;
    entry.stream = index;
    entry.file = file;
    entry.file_base = base;
    entry.file_bytes = bytes;
    if (!push(entry, nullptr, 0)) {
        fclose(static_cast<FILE *>(file));
        return SA_ERR_FULL;
    }
    return SA_OK;
}
#endif

sa_pc_sound_stats Sound::stats() const
{
    sa_pc_sound_stats s{};

    s.refused = refused_.load(std::memory_order_relaxed);
    s.most_queued = most_queued_.load(std::memory_order_relaxed);
    s.most_voices = most_voices_.load(std::memory_order_relaxed);
    s.unplayed = unplayed_.load(std::memory_order_relaxed);
    return s;
}

/* the count of refusals is read before the tail. so the queue up to the
 * tail holds all that came before them. the game's thread queues nothing
 * after them until the count clears */
void Sound::drain()
{
    uint32_t lost = lost_.load(std::memory_order_acquire);
    uint32_t head = head_.load(std::memory_order_relaxed);
    uint32_t tail = tail_.load(std::memory_order_acquire);

    for (; head != tail; head++) {
        const Entry &e = queue_[head % QUEUE];
        const uint8_t *data = bytes_ + e.at % SOUND_BYTES;
        uint32_t bytes = e.end ? static_cast<uint32_t>(e.end - e.at) : 0;

        if (e.what == ENTRY_BANK) {
            if (e.end) {
                memcpy(memory_ + e.bank.address, data, bytes);
#ifdef SA_3DS
                pcm_cache_invalidate(e.bank.address, bytes);
#endif
            }
            if (e.bank.kind == SA_BANK_PROGRAMS && e.bank.number < BANKS) {
                programs_[e.bank.number] = Place{e.bank.address, bytes};
            }
            if (e.bank.kind == SA_BANK_SEQUENCES && e.bank.number < BANKS) {
                sequence_banks_[e.bank.number] = Place{e.bank.address, bytes};
            }
            /* the driver lies at sound memory's start. an fx bank is known
             * by its mark. SFPB holds the DSP's programs, and SFOB holds its
             * outputs' levels and pans */
            if (e.bank.kind == SA_BANK_OTHER && e.bank.address == 0) {
                driver_bytes_ = bytes;
            }
            if (e.bank.kind == SA_BANK_OTHER && bytes >= 16 &&
                !memcmp(data, "SFPB", 4)) {
                fx_programs_ = Place{e.bank.address, bytes};
            }
            if (e.bank.kind == SA_BANK_OTHER && bytes >= 16 &&
                !memcmp(data, "SFOB", 4)) {
                fx_outputs_ = Place{e.bank.address, bytes};
            }
        } else if (e.what == ENTRY_STREAM) {
#ifdef SA_3DS
            /* a file's stream takes the file, and reads its header first.
             * the entry ends as any other, so the queue's head passes it: a
             * second take of it would close the file the stream reads */
            Stream &s = streams_[e.stream];

            stream_close(s);
            if (e.file != nullptr) {
                s.file = e.file;
                s.base = e.file_base;
                s.bytes = e.file_bytes;
                const uint8_t *head = stream_at(s, 0, 0x2c);

                start_stream(e.stream, head, head ? e.file_bytes : 0);
                if (!s.playing) {
                    stream_close(s);
                }
            } else
#endif
            start_stream(e.stream, e.end ? data : nullptr, e.end ? bytes : 0);
        } else {
            const sa_audio_command &c = e.command;
            uint32_t id = c.key.id;

            switch (c.kind) {
            case SA_AUDIO_MIDI:
                midi(id, static_cast<uint32_t>(c.value));
                break;
            case SA_AUDIO_SEQUENCE:
                sequence_start(id, static_cast<uint32_t>(c.sound) >> 8 & 0xff,
                               static_cast<uint32_t>(c.sound) & 0xff);
                break;
            case SA_AUDIO_SEQUENCE_STOP:
                sequence_stop(id);
                break;
            case SA_AUDIO_SEQUENCE_VOLUME:
                if (id < PORTS) {
                    double share = (127 + (c.value < 0 ? c.value : 0)) / 127.0;

                    port_gain_[id] =
                        static_cast<float>(share < 0 ? 0 : share * share);
                    for (Voice &v : voices_) {
                        if (v.on && v.port == id) {
                            gains(v);
                        }
                    }
                }
                break;
            case SA_AUDIO_STREAM_STOP:
                if (id < STREAMS) {
                    streams_[id].playing = false;
                    streams_[id].ending = false;
                    stream_close(streams_[id]);
                }
                break;
            case SA_AUDIO_STREAM_VOLUME:
                if (id < STREAMS) {
                    streams_[id].gain = stream_gain(c.value);
                }
                break;
            case SA_AUDIO_STREAM_WAIT:
                if (id < STREAMS) {
                    wait_[id] = c.value;
                }
                break;
            case SA_AUDIO_FX_PROGRAM:
                fx_program(static_cast<uint32_t>(c.sound),
                           static_cast<uint32_t>(c.value));
                break;
            case SA_AUDIO_FX_OUTPUT:
                if (id < FX_OUTPUTS) {
                    fx_[id].level_moved = c.value;
                    fx_output_gains(id);
                }
                break;
            case SA_AUDIO_QSOUND:
                qsound_place(id, static_cast<uint32_t>(c.value));
                break;
            case SA_AUDIO_SPACE:
                mono_ = c.value != 0;
                for (Voice &v : voices_) {
                    if (v.on) {
                        gains(v);
                    }
                }
                for (uint32_t i = 0; i < FX_OUTPUTS; i++) {
                    fx_output_gains(i);
                }
                break;
            default:
                break;
            }
        }
        if (e.end) {
            bytes_head_.store(e.end, std::memory_order_release);
        }
        head_.store(head + 1, std::memory_order_release);
    }
    /* a refusal since the count was read keeps it from clearing. the next
     * drain then silences again */
    if (lost != 0) {
        silence();
        lost_.compare_exchange_strong(lost, 0, std::memory_order_acq_rel);
    }
}

/* each sequence, voice and stream stops. a voice stops at once, not by its
 * release. a release of rate 0 adds nothing a frame, so it never ends a
 * voice that loops. a stream's wait goes too, since the start it waits for
 * comes after the refusal. each bank refused is forgotten */
void Sound::silence()
{
    for (uint32_t port = 0; port < PORTS; port++) {
        sequence_stop(port);
    }
    for (Voice &v : voices_) {
        v.on = false;
#ifdef SA_3DS
        hw_release_voice(v);
#endif
    }
    active_voice_count_ = 0;
    for (uint32_t i = 0; i < STREAMS; i++) {
        streams_[i].playing = false;
        streams_[i].ending = false;
        stream_close(streams_[i]);
        wait_[i] = 0;
    }
    for (uint32_t word = 0; word < BANKS / 64; word++) {
        uint64_t programs =
            lost_banks_[0][word].exchange(0, std::memory_order_relaxed);
        uint64_t sequences =
            lost_banks_[1][word].exchange(0, std::memory_order_relaxed);

        for (uint32_t bit = 0; bit < 64; bit++) {
            if (programs >> bit & 1) {
                programs_[64 * word + bit] = Place{};
            }
            if (sequences >> bit & 1) {
                sequence_banks_[64 * word + bit] = Place{};
            }
        }
    }
}

void Sound::midi(uint32_t port, uint32_t message)
{
    uint32_t status = message & 0xf0, channel = message & 15;
    uint32_t d1 = message >> 8 & 0x7f, d2 = message >> 16 & 0x7f;

    if (port >= PORTS) {
        return;
    }
    Channel &c = channels_[port][channel];

    switch (status) {
    case 0x80:
        note_off(port, channel, d1);
        return;
    case 0x90:
        if (d2 == 0) {
            note_off(port, channel, d1);
        } else {
            note_on(port, channel, d1, d2);
        }
        return;
    case 0xb0:
        switch (d1) {
        case 0:
        case 32:
            c.bank = static_cast<uint8_t>(d2);
            break;
        case 7:
            c.volume = static_cast<uint8_t>(d2);
            break;
        case 10:
            c.pan = static_cast<uint8_t>(d2);
            break;
        case 11:
            c.expression = static_cast<uint8_t>(d2);
            break;
        case 120:
        case 123:
            for (Voice &v : voices_) {
                if (v.on && v.port == port && v.channel == channel) {
                    v.released = true;
                    v.phase = PHASE_RELEASE;
                    v.filter_phase = PHASE_RELEASE;
                }
            }
            break;
        case 121:
            c.expression = Channel{}.expression;
            c.bend = Channel{}.bend;
            break;
        default:
            break;
        }
        break;
    case 0xc0:
        c.program = static_cast<uint8_t>(d1);
        return;
    case 0xe0:
        c.bend = static_cast<uint16_t>(d1 | d2 << 7);
        break;
    default:
        return;
    }
    for (Voice &v : voices_) {
        if (v.on && v.port == port && v.channel == channel) {
            tune(v);
            gains(v);
        }
    }
}

/* a split's sample plays at the output's rate at its own note. keys and the
 * channel's bend move it in semitones, and the fine tune in cents */
void Sound::tune(Voice &v) const
{
    const Channel &c = channels_[v.port][v.channel];
    double bend = (c.bend - 8192.0) / 8192.0 * v.bend_range;
    double semitones = v.key - v.base + v.fine / 100.0 + bend;

    v.step = pow(2.0, semitones / 12.0);
}

/* what the driver adds to a voice's total level for x of 0 to 127. x is a
 * velocity, volume or expression. it is twice the fall below 127 of x's
 * entry in the bank's table of levels. with no table it is 46 for each
 * halving below 127. that velocity and expression take the table as volume
 * does is inferred */
int Sound::added_level(const Voice &v, int x) const
{
    if (v.levels) {
        /* an entry past 127 counts as 127: a rise would take the gain past
         * full scale */
        int level = memory_[v.levels + (x < 0 ? 0 : x > 127 ? 127 : x)];

        return 2 * (127 - (level > 127 ? 127 : level));
    }
    if (x >= 127) {
        return 0;
    }
    /* below 3 the steps pass 255, the most an addition takes */
    int add = x <= 0 ? 255 : static_cast<int>(lround(46.0 * log2(127.0 / x)));

    return add > 255 ? 255 : add;
}

void Sound::gains(Voice &v) const
{
    const Channel &c = channels_[v.port][v.channel];
    int tl = total_level(v.total_level, added_level(v, v.velocity));
    double left, right;

    /* velocity, volume and expression lower the send to the DSP as they
     * lower the direct output */
    tl = total_level(tl, added_level(v, c.volume));
    tl = total_level(tl, added_level(v, c.expression));
    double gain = decibels(-TL_DB * tl) * port_gain_[v.port];

    /* the driver pans a voice by its channel, in place of the split's pan.
     * the far side falls linearly to nothing at 0 or 127, on the direct
     * output alone. in mono every pan is heard centred, as on the AICA */
    left = right = 1;
    if (!mono_ && c.pan < 64) {
        right *= c.pan / 64.0;
    } else if (!mono_ && c.pan > 64) {
        left *= (127 - c.pan) / 63.0;
    }
    v.gain = static_cast<float>(gain);
    v.direct_left = static_cast<float>(send_gain(v.direct) * left);
    v.direct_right = static_cast<float>(send_gain(v.direct) * right);
    v.send = static_cast<float>(send_gain(v.send_level));
}

/* Keep the same slot order as the full-array render loop. Stealing an on
 * voice replaces its contents without adding its slot a second time. */
void Sound::activate_voice(Voice &voice)
{
    static_assert(VOICES <= 256, "voice indices fit in one byte");
    uint32_t index = static_cast<uint32_t>(&voice - voices_);
    uint32_t at = 0;

    while (at < active_voice_count_ && active_voices_[at] < index) {
        at++;
    }
    if (at < active_voice_count_ && active_voices_[at] == index) {
        return;
    }
    memmove(active_voices_ + at + 1, active_voices_ + at,
            active_voice_count_ - at);
    active_voices_[at] = static_cast<uint8_t>(index);
    active_voice_count_++;
}

/* a voice that is free, or else the oldest released, or else the oldest */
Voice *Sound::take_voice()
{
    Voice *best = &voices_[0];

    for (Voice &v : voices_) {
        if (!v.on) {
            return &v;
        }
        if (v.released > best->released ||
            (v.released == best->released && v.age < best->age)) {
            best = &v;
        }
    }
    return best;
}

void Sound::note_on(uint32_t port, uint32_t channel, uint32_t key,
                    uint32_t velocity)
{
    const Channel &c = channels_[port][channel];
    Place place = programs_[c.bank];
    const uint8_t *bank = memory_ + place.address;
    uint32_t size = place.bytes;
    bool played = false;

    if (size < 0x30 || memcmp(bank, "SMPB", 4) != 0) {
        unplayed_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    /* load checks a bank whole, but bytes loaded later may lie over its
     * tables. each read here holds to the bank's bytes */
    uint32_t count = read32(bank + 0x14), levels = levels_at(bank);
    const uint8_t *table =
        c.program < count
            ? within(bank, size, read32(bank + 0x10), c.program + 1U, 4)
            : nullptr;
    uint32_t program = table ? read32(table + 4 * c.program) : 0;
    const uint8_t *layers =
        program ? within(bank, size, program, 4, 4) : nullptr;

    levels = levels && within(bank, size, levels, 128, 1)
                 ? place.address + levels
                 : 0;
    for (uint32_t layer = 0; layers && layer < 4; layer++) {
        uint32_t at = read32(layers + 4 * layer);
        const uint8_t *head = at ? within(bank, size, at, 1, 16) : nullptr;

        if (!head) {
            continue;
        }
        /* no more splits than the bank's bytes hold */
        uint32_t splits = read32(head), first = read32(head + 4);
        uint32_t held = first <= size ? (size - first) / SPLIT : 0;

        for (uint32_t s = 0; s < splits && s < held; s++) {
            const uint8_t *split = bank + first + SPLIT * s;

            if (key < split[36] || key > split[37]) {
                continue;
            }
            Voice &v = *take_voice();
#ifdef SA_3DS
            hw_release_voice(v);
#endif
            /* the registers are 16-bit words, rNN at split + NN / 2 */
            uint32_t r00 = read16(split), r04 = read16(split + 2);
            uint32_t r10 = read16(split + 8), r14 = read16(split + 10);
            uint32_t r1c = read16(split + 14), r20 = read16(split + 16);
            uint32_t r24 = read16(split + 18), r28 = read16(split + 20);
            uint32_t r40 = read16(split + 32), r44 = read16(split + 34);

            v = Voice{};
            v.on = true;
            v.port = static_cast<uint8_t>(port);
            v.channel = static_cast<uint8_t>(channel);
            v.key = static_cast<uint8_t>(key);
            v.velocity = static_cast<uint8_t>(velocity > 127 ? 127 : velocity);
            v.levels = levels;
            v.age = ++age_;
            v.start = place.address + ((r00 & 0x7f) << 16 | r04);
            v.format = r00 >> 7 & 3;
            v.loops = (r00 >> 9 & 1) != 0;
            v.loop_start = read16(split + 4);
            v.loop_end = read16(split + 6);
            v.base = split[38];
            v.fine = static_cast<int8_t>(split[39]);
            v.bend_range = head[12] ? head[12] : 2;
            v.quant = ADPCM_LEAST;
            v.level = LEVELS - 1;
            tune(v);
            /* as on the AICA, a rate is twice its register's. a KRS below
             * 15 adds twice the sum of KRS and octave. octave counts the
             * pitch's octaves above the split's own note */
            int krs = static_cast<int>(r14 >> 10 & 15);
            int octave = static_cast<int>(floor(log2(v.step)));
            int scale = krs == 15 ? 0 : 2 * (octave + krs);
            auto rate = [scale](uint32_t r) {
                int x = r ? static_cast<int>(2 * r) + scale : 0;

                return x < 0 ? 0 : x > 63 ? 63 : x;
            };
            v.attack = per_frame(ATTACK_MS[rate(r10 & 31)]);
            v.decay1 = per_frame(DECAY_MS[rate(r10 >> 6 & 31)]);
            v.decay2 = per_frame(DECAY_MS[rate(r10 >> 11 & 31)]);
            v.release = per_frame(DECAY_MS[rate(r14 & 31)]);
            v.decay_level = (r14 >> 5 & 31) * 32.0;
            v.direct = static_cast<int>(r24 >> 8 & 15);
            v.total_level = static_cast<int>(r28 >> 8);
            v.send_level = static_cast<int>(r20 >> 4 & 15);
            v.input = r20 & 15;
            /* the LFO, from its period's start */
            v.lfo_step = LFO_HZ[r1c >> 10 & 31] / RATE;
            v.pitch_wave = static_cast<int>(r1c >> 8 & 3);
            v.pitch_depth = PITCH_CENTS[r1c >> 5 & 7];
            v.level_wave = static_cast<int>(r1c >> 3 & 3);
            v.level_depth = LEVEL_DB[r1c & 7];
            v.noise = 0x12345U + static_cast<uint32_t>(v.age);
            v.noise_step = ~0U;
            /* the filter, unless LPOFF. its envelope takes the amplitude's
             * decay times across 8192 levels, eight times the amplitude's
             * 1024 */
            v.filtered = !(r28 & 0x20);
            for (uint32_t k = 0; k < FILTER_LEVELS; k++) {
                v.cutoffs[k] = read16(split + 22 + 2 * k) & 0x1fff;
            }
            v.cutoff = v.cutoffs[0];
            v.filter_rates[0] = 8 * per_frame(DECAY_MS[rate(r40 >> 8 & 31)]);
            v.filter_rates[1] = 8 * per_frame(DECAY_MS[rate(r40 & 31)]);
            v.filter_rates[2] = 8 * per_frame(DECAY_MS[rate(r44 >> 8 & 31)]);
            v.filter_rates[3] = 8 * per_frame(DECAY_MS[rate(r44 & 31)]);
            v.damping = damping(r28 & 31);
            v.filter_at = -1;
            gains(v);
            activate_voice(v);
            played = true;
            break;
        }
    }
    if (!played) {
        unplayed_.fetch_add(1, std::memory_order_relaxed);
    }
    uint32_t on = 0;

    for (const Voice &v : voices_) {
        on += v.on;
    }
    if (on > most_voices_.load(std::memory_order_relaxed)) {
        most_voices_.store(on, std::memory_order_relaxed);
    }
}

void Sound::note_off(uint32_t port, uint32_t channel, uint32_t key)
{
    for (Voice &v : voices_) {
        if (v.on && !v.released && v.port == port && v.channel == channel &&
            v.key == key) {
            v.released = true;
            v.phase = PHASE_RELEASE;
            v.filter_phase = PHASE_RELEASE;
        }
    }
}

/* a voice's sample at, in 16 bits. ADPCM decodes in order. it saves its
 * state on first reaching the loop's start. each pass of the loop starts
 * from that state */
int32_t Sound::sample(Voice &v, uint32_t at)
{
    switch (v.format) {
    case FORMAT_PCM16:
        if (v.start + 2 * at + 2 > SOUND_MEMORY) {
            return 0;
        }
        return static_cast<int16_t>(read16(memory_ + v.start + 2 * at));
    case FORMAT_PCM8:
        if (v.start + at >= SOUND_MEMORY) {
            return 0;
        }
        return static_cast<int8_t>(memory_[v.start + at]) * 256;
    default:
        break;
    }
    while (v.decoded <= at) {
        uint32_t n = v.decoded;

        if (v.loops && n == v.loop_start && !v.loop_saved) {
            v.loop_value = v.value;
            v.loop_quant = v.quant;
            v.loop_saved = true;
        }
        if (v.start + n / 2 >= SOUND_MEMORY) {
            return 0;
        }
        uint32_t code = memory_[v.start + n / 2] >> (n & 1 ? 4 : 0) & 15;

        v.previous = v.value;
        adpcm_decode(code, v.value, v.quant);
        v.decoded++;
    }
    return at + 1 == v.decoded ? v.value : v.previous;
}

/* the sample a voice's loop starts with, as the voice takes it once it
 * wraps. ADPCM decodes it from the state saved at the loop's start */
int32_t Sound::loop_first(Voice &v)
{
    uint32_t n = v.loop_start;
    int32_t value = v.loop_value, quant = v.loop_quant;

    if (v.format != FORMAT_ADPCM) {
        return sample(v, n);
    }
    if (!v.loop_saved || v.start + n / 2 >= SOUND_MEMORY) {
        return 0;
    }
    adpcm_decode(memory_[v.start + n / 2] >> (n & 1 ? 4 : 0) & 15, value,
                 quant);
    return value;
}

/* the LFO's frame: pitch, a factor of the step, and gain. a wave is a saw,
 * square or triangle, or noise drawn anew each 256th of its period. pitch
 * swings both ways, and gain only falls, as far as its depth */
void Sound::lfo_frame(Voice &v, double &pitch, double &gain)
{
    double p = v.lfo, swing, fall;
    uint32_t step = static_cast<uint32_t>(p * 256);

    if (step != v.noise_step) {
        v.noise = v.noise * 1103515245U + 12345U;
        v.noise_value = (v.noise >> 8 & 0xffff) / 32768.0 - 1.0;
        v.noise_step = step;
    }
    auto wave = [&](int kind, bool both) {
        switch (kind) {
        case WAVE_SAW:
            return both ? 2 * p - 1 : 1 - p;
        case WAVE_SQUARE:
            return p < 0.5 ? 1.0 : both ? -1.0 : 0.0;
        case WAVE_TRIANGLE:
            if (!both) {
                return p < 0.5 ? 1 - 2 * p : 2 * p - 1;
            }
            return p < 0.25 ? 4 * p : p < 0.75 ? 2 - 4 * p : 4 * p - 4;
        default:
            return both ? v.noise_value : (v.noise_value + 1) / 2;
        }
    };
    swing = v.pitch_depth ? wave(v.pitch_wave, true) : 0;
    fall = v.level_depth ? wave(v.level_wave, false) : 0;
#ifdef SA_3DS
    /* single precision's exp2f and expf, where the ARM11's double pow takes
     * ten times as long, each sample of each voice under an LFO */
    pitch = swing ? exp2f(static_cast<float>(swing * v.pitch_depth / 1200.0)) : 1;
    gain = fall ? expf(static_cast<float>(-fall * v.level_depth * 0.11512925464970228)) : 1;
#else
    pitch = swing ? pow(2.0, swing * v.pitch_depth / 1200.0) : 1;
    gain = fall ? decibels(-fall * v.level_depth) : 1;
#endif
    v.lfo += v.lfo_step;
    if (v.lfo >= 1) {
        v.lfo -= 1;
    }
}

/* the filter's envelope runs from FLV0 through FLV1 and FLV2 to FLV3, and to
 * FLV4 once released. the low-pass has two poles. f is the level read as a
 * float, 4 bits of exponent over 9 of mantissa. it is 0.99 at 0x1ff8 and
 * halves every 512 levels down. at 0x1ff8 and Q 4, the filter passes all but
 * 0.4 dB at half the output's rate */
/* ldexp(512 + (at & 511), (at >> 9) - 25), the filter's f at the level
 * at: a power of two times a whole number, which a table's product gives as
 * exactly, where ldexp took a call of the library's each change */
inline double filter_f(int at)
{
    static_assert(sizeof(double) == 8, "a double is 64 bits");
    if (at < 0 || at > 0x1fff) {
        return ldexp(512 + (at & 511), (at >> 9) - 25);
    }
    /* 2^-25 to 2^-10 */
    static const double powers[16] = {
        0x1p-25, 0x1p-24, 0x1p-23, 0x1p-22, 0x1p-21, 0x1p-20, 0x1p-19, 0x1p-18,
        0x1p-17, 0x1p-16, 0x1p-15, 0x1p-14, 0x1p-13, 0x1p-12, 0x1p-11, 0x1p-10};

    return (512 + (at & 511)) * powers[at >> 9];
}

float Sound::filter_frame(Voice &v, float x)
{
    int phase = v.filter_phase > PHASE_RELEASE ? PHASE_RELEASE : v.filter_phase;
    double target = v.cutoffs[phase + 1];
    double rate = v.filter_rates[phase];

    if (v.cutoff < target) {
        v.cutoff = v.cutoff + rate < target ? v.cutoff + rate : target;
    } else if (v.cutoff > target) {
        v.cutoff = v.cutoff - rate > target ? v.cutoff - rate : target;
    }
    if (v.cutoff == target && phase < PHASE_DECAY2) {
        v.filter_phase++;
    }
    int at = static_cast<int>(v.cutoff);

    if (at != v.filter_at) {
        double f = filter_f(at);

        v.filter_gain = f * f;
        v.filter_b1 = 2 - f * v.damping - f * f;
        v.filter_b2 = 1 - f * v.damping;
        v.filter_at = at;
    }
    double y = v.filter_gain * x + v.filter_b1 * v.filter_y1 -
               v.filter_b2 * v.filter_y2;

    y = y > 1 ? 1 : y < -1 ? -1 : y;
    v.filter_y2 = v.filter_y1;
    v.filter_y1 = y;
    return static_cast<float>(y);
}

/* whether d is other than 0, by its bits: the VFP's compare and the move of
 * its flags to the ARM took a voice's frame many cycles, twice a frame */
inline bool nonzero(double d)
{
    uint64_t bits;

    memcpy(&bits, &d, sizeof bits);
    return (bits << 1) != 0;
}

void Sound::voice_frame(Voice &v, float &left, float &right,
                        const int16_t *cached_pcm)
{
    /* the position past the loop's end, by its whole part: the end is a
     * whole sample, so the two tests agree */
    uint32_t at = static_cast<uint32_t>(v.position);

    if (at >= v.loop_end) {
        if (!v.loops || v.loop_end <= v.loop_start) {
            v.on = false;
            return;
        }
        double length = v.loop_end - v.loop_start;
        double past = v.position - v.loop_end;

        v.position = v.loop_start + (past < length ? past : fmod(past, length));
        if (v.format == FORMAT_ADPCM && v.loop_saved) {
            v.decoded = v.loop_start;
            v.value = v.loop_value;
            v.quant = v.loop_quant;
        }
        at = static_cast<uint32_t>(v.position);
    }
    /* the AICA interpolates between the samples around the position. ADPCM
     * decodes the next first, which leaves this one in previous. the sample
     * after a loop's last is its first, as MAME's aica.cpp has it for PCM. a
     * voice with no loop holds its last sample to its end, where MAME ends
     * it a sample sooner */
    double frac = v.position - at;
    int32_t a, b;

    if (cached_pcm != nullptr && at < v.loop_end) {
        a = cached_pcm[at];
        b = cached_pcm[at + 1];
    } else if (at + 1 < v.loop_end && v.format == FORMAT_ADPCM && v.decoded > at + 1) {
        /* sample's answer where the decoder already stands past at + 1 */
        b = at + 2 == v.decoded ? v.value : v.previous;
        a = v.previous;
    } else if (at + 1 < v.loop_end) {
        b = sample(v, at + 1);
        a = v.format == FORMAT_ADPCM ? v.previous : sample(v, at);
    } else if (v.loops && v.loop_end > v.loop_start) {
        a = sample(v, at);
        b = loop_first(v);
    } else {
        a = b = sample(v, at);
    }
#ifdef SA_3DS
    /* in single precision, which the ARM11's VFP takes in fewer cycles */
    float x = (static_cast<float>(a) + static_cast<float>(b - a) * static_cast<float>(frac)) *
              (1.0F / 32768.0F);
#else
    /* times 2^-15, the same as dividing by 32768 */
    float x = static_cast<float>((a + (b - a) * frac) * (1.0 / 32768.0));
#endif

    switch (v.phase) {
    case PHASE_ATTACK:
        v.level -= v.attack;
        if (v.level <= 0) {
            v.level = 0;
            v.phase = PHASE_DECAY1;
        }
        break;
    case PHASE_DECAY1:
        v.level += v.decay1;
        if (v.level >= v.decay_level) {
            v.phase = PHASE_DECAY2;
        }
        break;
    case PHASE_DECAY2:
        v.level += v.decay2;
        break;
    default:
        v.level += v.release;
        break;
    }
    if (v.level >= LEVELS - 1 && v.phase != PHASE_ATTACK) {
        v.on = false;
        return;
    }
    double pitch = 1, lfo_gain = 1;

    if (nonzero(v.pitch_depth) || nonzero(v.level_depth)) {
        lfo_frame(v, pitch, lfo_gain);
    }
    if (v.filtered) {
        x = filter_frame(v, x);
    }
    float out =
        x * v.gain * static_cast<float>(envelope_gain(v.level) * lfo_gain);

    left += out * v.direct_left;
    right += out * v.direct_right;
    if (!effects_bypassed_ && v.send > 0) {
        dsp_.send(v.input, static_cast<int32_t>(out * v.send * 32768.0F));
    }
    v.position += v.step * pitch * RATE_SCALE;
}

/* an ADX file has a big-endian header, as adx_dcd.c reads one. its blocks
 * start 4 past the offset at 2. they take the channels in turn. the stream
 * loops where sa_audio_stream says its file holds a loop. the loop's words
 * lie at one place whatever version the header gives, as adx_dcd.c's
 * ADX_DecodeInfoExLoop reads them. a rate of 0 plays no sample, and
 * ADX_GetCoefficient would divide by it */
void Sound::start_stream(uint32_t index, const uint8_t *data, uint32_t bytes)
{
    Stream &s = streams_[index];

    s.lead = wait_[index] > 0 ? wait_[index] * RATE / 1000 : 0;
    wait_[index] = 0;
    s.playing = false;
    if (!data || bytes < 0x2c || big16(data) != 0x8000 || data[4] != 3 ||
        data[5] != ADX_BLOCK || data[7] < 1 || data[7] > STREAM_CHANNELS ||
        big32(data + 8) == 0) {
        return;
    }
#ifdef SA_3DS
    if (s.file == nullptr) {
        /* bytes given whole play from data, which grows to hold them */
        stream_close(s);
        if (bytes > s.room) {
            auto *more = static_cast<uint8_t *>(realloc(s.data, bytes));

            if (more == nullptr) {
                return;
            }
            s.data = more;
            s.room = bytes;
        }
        memcpy(s.data, data, bytes);
    }
#else
    memcpy(s.data, data, bytes);
#endif
    s.bytes = bytes;
    s.offset = big16(data + 2) + 4;
    s.channels = data[7];
    s.rate = big32(data + 8);
    s.samples = big32(data + 12);
    uint32_t cutoff = big16(data + 16);

    /* the loop's words lie in the header, and in the bytes given */
    s.loops = s.offset >= ADX_LOOP_HEADER && bytes >= ADX_LOOP_HEADER &&
              big16(data + ADX_LOOPS) == 1;
    s.loop_start = s.loops ? big32(data + ADX_LOOP_START) : 0;
    s.loop_end = s.loops ? big32(data + ADX_LOOP_END) : s.samples;
    if (s.loop_end <= s.loop_start || s.loop_end > s.samples) {
        s.loops = false;
    }
    /* as ADX_GetCoefficient, in the game's single precision */
    float a = sqrtf(2.0F) - cosf(6.283185307F * static_cast<float>(cutoff) /
                                 static_cast<float>(s.rate));
    float b = sqrtf(2.0F) - 1.0F;
    float disc = (a + b) * (a - b);
    float c = (a - sqrtf(disc > 0.0F ? disc : 0.0F)) / b;

    s.k0 = static_cast<int16_t>(c * 8192.0F);
    s.k1 = static_cast<int16_t>(-(c * c * 4096.0F));
    memset(s.history, 0, sizeof s.history);
    s.loop_saved = false;
    s.next = 0;
    s.block_at = ~0U;
    s.position = 0;
    s.ending = false;
#ifdef SA_3DS
    stream_serial_[index]++;
    if (streams_external_) {
        s.playing = true;
        return;
    }
#endif
    s.playing = stream_take(s, s.current);
    if (s.playing && !stream_take(s, s.following)) {
        s.ending = true;
        s.following[0] = s.current[0];
        s.following[1] = s.current[1];
    }
}

bool Sound::stream_decode(Stream &s)
{
    uint32_t block = s.next / ADX_CODES;

    s.block_at = block * ADX_CODES;
    if (s.loops && block == s.loop_start / ADX_CODES) {
        if (!s.loop_saved) {
            memcpy(s.loop_history, s.history, sizeof s.history);
            s.loop_saved = true;
        } else {
            memcpy(s.history, s.loop_history, sizeof s.history);
        }
    }
    if (s.channels == 0 || s.offset > s.bytes ||
        block > (UINT32_MAX - s.offset) / (s.channels * ADX_BLOCK)) {
        return false;
    }
    for (uint32_t ch = 0; ch < s.channels; ch++) {
        uint32_t at = s.offset + (block * s.channels + ch) * ADX_BLOCK;
        int32_t newer = s.history[ch][0], older = s.history[ch][1];

        /* a scale with its top bit set ends the data, as adx_dcda.c's
         * SCALE_END does */
        const uint8_t *code_at = stream_at(s, at, ADX_BLOCK);

        if (code_at == nullptr || (code_at[0] & 0x80)) {
            return false;
        }
        int32_t gain = static_cast<int32_t>(big16(code_at) & 0x1fff) + 1;
        const int32_t k0 = s.k0, k1 = s.k1;
        int16_t *__restrict out_blk = s.block[ch];

        for (uint32_t i = 0; i < ADX_CODES / 2; i++) {
            int8_t byte = static_cast<int8_t>(code_at[2 + i]);
            int32_t c0 = byte >> 4;
            int32_t x0 = clamp16(gain * c0 + ((k0 * newer + k1 * older) >> 12));

            out_blk[2 * i] = static_cast<int16_t>(x0);
            older = newer;
            newer = x0;
            int32_t c1 = ADX_STEP[byte & 15];
            int32_t x1 = clamp16(gain * c1 + ((k0 * newer + k1 * older) >> 12));

            out_blk[2 * i + 1] = static_cast<int16_t>(x1);
            older = newer;
            newer = x1;
        }
        s.history[ch][0] = newer;
        s.history[ch][1] = older;
    }
    return true;
}

/* the next sample of each channel, wrapping from the loop's end to its
 * start. it returns false at the stream's end */
bool Sound::stream_take(Stream &s, int16_t *out)
{
    if (s.loops && s.next >= s.loop_end) {
        s.next = s.loop_start;
        s.block_at = ~0U;
    }
    if (!s.loops && s.next >= s.samples) {
        return false;
    }
    if (s.block_at == ~0U || s.next < s.block_at ||
        s.next >= s.block_at + ADX_CODES) {
        if (!stream_decode(s)) {
            return false;
        }
    }
    for (uint32_t ch = 0; ch < s.channels; ch++) {
        out[ch] = s.block[ch][s.next - s.block_at];
    }
    s.next++;
    return true;
}

/* a frame between the two samples around the stream's position, once its
 * lead has passed. a file at the output's rate plays its own samples */
void Sound::stream_frame(Stream &s, float &left, float &right)
{
    if (s.lead >= 1) {
        s.lead--;
        return;
    }
    uint32_t right_channel = s.channels > 1 ? 1 : 0;
    float frac = static_cast<float>(s.position);
    float left_sample = s.current[0] + (s.following[0] - s.current[0]) * frac;
    float right_sample =
        s.current[right_channel] +
        (s.following[right_channel] - s.current[right_channel]) * frac;

    /* a stereo stream plays each channel on its own side. the driver pans
     * the right 0x0e, 42 dB down on the left, and the mix leaves that out.
     * mono plays both on both sides */
    if (mono_ && right_channel) {
        left_sample = right_sample = left_sample + right_sample;
    }
    left += left_sample / 32768.0F * s.gain;
    right += right_sample / 32768.0F * s.gain;
    s.position += s.rate * RATE_PER;
    while (s.position >= 1.0) {
        s.position -= 1.0;
        s.current[0] = s.following[0];
        s.current[1] = s.following[1];
        /* past the last sample, it plays once more, held */
        if (s.ending) {
            s.playing = false;
            return;
        }
        s.ending = !stream_take(s, s.following);
        if (s.ending) {
            s.following[0] = s.current[0];
            s.following[1] = s.current[1];
        }
    }
}

/* a sequence bank, SMSB, holds its count of sequences at 12 and each one's
 * offset from 16. a sequence, SMSD, holds its tempo at 8 and its events
 * from 12 */
void Sound::sequence_start(uint32_t port, uint32_t bank, uint32_t number)
{
    if (port >= PORTS || bank >= BANKS) {
        return;
    }
    sequence_stop(port);
    Place place = sequence_banks_[bank];
    const uint8_t *at = memory_ + place.address;
    Sequence &q = sequences_[port];

    if (place.bytes < 16 || memcmp(at, "SMSB", 4) != 0 ||
        number >= read32(at + 12) || 16 + 4 * number + 4 > place.bytes) {
        unplayed_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    uint32_t offset = read32(at + 16 + 4 * number);

    if (!within(at, place.bytes, offset, 1, 12) ||
        memcmp(at + offset, "SMSD", 4) != 0) {
        unplayed_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    q = Sequence{};
    q.playing = true;
    q.at = place.address + offset + 12;
    q.end = place.address + place.bytes;
    q.frames = tick_frames(read32(at + offset + 8));
}

void Sound::sequence_stop(uint32_t port)
{
    if (port >= PORTS) {
        return;
    }
    Sequence &q = sequences_[port];

    for (uint32_t i = 0; i < q.holding; i++) {
        note_off(port, q.held[i].channel, q.held[i].key);
    }
    q.holding = 0;
    q.playing = false;
}

/* one event, then its step, the ticks to the next. a note's first byte,
 * below 0x80, holds its channel. its bits 0x20 and 0x10 make its gate and
 * its step two bytes. EVENT_TEMPO sets the tempo, 0xbn is a controller and
 * 0xcn a program. EVENT_END ends the sequence, and the byte after
 * EVENT_UNREAD goes unread */
void Sound::sequence_event(uint32_t port, Sequence &q)
{
    const uint8_t *m = memory_ + q.at;
    uint32_t room = q.end - q.at, step = 0, used = 0;
    uint32_t c = room ? m[0] : EVENT_END;

    if (c < 0x80 && room >= 5) {
        uint32_t gate = c & 0x20 ? m[3] << 8 | m[4] : m[3];
        uint32_t at = c & 0x20 ? 5 : 4;

        if (at + (c & 0x10 ? 2 : 1) <= room) {
            step = c & 0x10 ? m[at] << 8 | m[at + 1] : m[at];
            used = at + (c & 0x10 ? 2 : 1);
            if (m[2] != 0 && q.holding < HELD) {
                note_on(port, c & 15, m[1], m[2]);
                q.held[q.holding++] = {static_cast<uint8_t>(c & 15), m[1],
                                       q.next + gate};
            }
        }
    } else if (c == EVENT_TEMPO && room >= 4) {
        q.frames = tick_frames(m[1] << 8 | m[2]);
        step = m[3];
        used = 4;
    } else if ((c & 0xf0) == 0xb0 && room >= 4) {
        midi(port, c | m[1] << 8 | m[2] << 16);
        step = m[3];
        used = 4;
    } else if ((c & 0xf0) == 0xc0 && room >= 3) {
        midi(port, c | m[1] << 8);
        step = m[2];
        used = 3;
    } else if (c == EVENT_UNREAD && room >= 3) {
        step = m[2];
        used = 3;
    }
    if (used == 0) {
        q.playing = false;
        if (c != EVENT_END) {
            unplayed_.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    q.at += used;
    q.next += step;
}

/* a frame of a port's sequence: the gates that end, then the events due.
 * where a gate ends on the tick a note of its key starts, the gate ends
 * first. so it releases the old note, not the new */
void Sound::sequence_frame(uint32_t port)
{
    Sequence &q = sequences_[port];

    for (uint32_t i = 0; i < q.holding;) {
        if (q.tick >= q.held[i].off) {
            note_off(port, q.held[i].channel, q.held[i].key);
            q.held[i] = q.held[--q.holding];
        } else {
            i++;
        }
    }
    while (q.playing && q.tick >= q.next) {
        sequence_event(port, q);
    }
    if (q.frames > 0) {
        q.tick += 1.0 / q.frames;
    }
}

/* an fx programs bank, SFPB, holds its count at 12 and each program's
 * offset from 16. a program's ring holds 8K, 16K, 32K or 64K words by the
 * low two bits at 0x20. its registers' image lies at the offset at 0x24. an fx
 * outputs bank, SFOB, holds its count at 12 and each output set's offset
 * from 16 */
void Sound::fx_program(uint32_t program, uint32_t output_set)
{
    const uint8_t *fpb = memory_ + fx_programs_.address;
    const uint8_t *fob = memory_ + fx_outputs_.address;
    uint32_t size = fx_programs_.bytes;
    const uint8_t *table = size >= 20 && program < read32(fpb + 12)
                               ? within(fpb, size, 0x10, program + 1, 4)
                               : nullptr;

    if (table) {
        const uint8_t *entry =
            within(fpb, size, read32(table + 4 * program), 1, 0x28);
        uint32_t image = entry ? read32(entry + 0x24) : 0;
        const uint8_t *registers =
            image ? within(fpb, size, image, 1, Dsp::IMAGE) : nullptr;

        if (registers) {
            dsp_.load(registers, Dsp::RING_LEAST << (entry[0x20] & 3));
        }
    }
    size = fx_outputs_.bytes;
    table = size >= 20 && output_set < read32(fob + 12)
                ? within(fob, size, 0x10, output_set + 1, 4)
                : nullptr;
    if (table) {
        uint32_t set = read32(table + 4 * output_set);

        for (uint32_t i = 0; i < FX_OUTPUTS && within(fob, size, set, i + 1, 2);
             i++) {
            fx_[i] =
                FxOutput{fob[set + 2 * i] & 15, fob[set + 2 * i + 1] & 31, 0};
            fx_output_gains(i);
        }
    }
}

/* the game moves an output's level from the set's in eighths of a step.
 * the game moves no pan, so the unit of a pan's move is unknown. the set's
 * pan stays */
void Sound::fx_output_gains(uint32_t i)
{
    double gain = send_gain(fx_[i].level + fx_[i].level_moved / 8);
    double left, right;

    pan_gains(mono_ ? 0 : fx_[i].pan, left, right);
    fx_left_[i] = static_cast<float>(gain * left);
    fx_right_[i] = static_cast<float>(gain * right);
}

/* 0x80 marks a qsound place changed. a marked place sets its channel's send
 * to each of the program's four mixes. the driver's table holds a row of
 * four sends for each four places. the table is the game's driver's,
 * version 1.01 build 0x38 as it says at 0x20. under a driver of another
 * build, no place moves a send */
void Sound::qsound_place(uint32_t channel, uint32_t place)
{
    const uint8_t *table = memory_ + QSOUND_TABLE;

    if (!(place & 0x80) || channel >= QSOUND_CHANNELS ||
        driver_bytes_ < QSOUND_TABLE + 512 ||
        memcmp(memory_ + 0x20, "\x01\x01\x38\x00 GM ", 8) != 0) {
        return;
    }
    for (uint32_t mix = 0; mix < QSOUND_MIXES; mix++) {
        uint32_t at = 16 * ((place & 0x7f) >> 2) + 4 * mix;

        dsp_.set_coefficient(QSOUND_SENDS + QSOUND_CHANNELS * mix + channel,
                             static_cast<int16_t>(read16(table + at)));
    }
}

#ifdef SA_3DS
/* the mixing's load since the log last read it: frames, voices played in
 * them, and the DSP's steps run (engine/3ds/main.c) */
extern "C" {
uint64_t sa3ds_mix_frames, sa3ds_mix_voices, sa3ds_mix_steps;
}
#endif

void Sound::set_rate(double hz)
{
    RATE = hz;
    RATE_SCALE = SA_PC_SOUND_RATE / hz;
    RATE_PER = 1.0 / hz;
}

double Sound::rate() const
{
    return RATE;
}

#ifdef SA_3DS
/* Fixed-point Q15 gain (1.0 == 32768) with Q5 accumulator (shift >> 10 on
 * each voice add, then >> 5 on output):
 * - Single voice product: int16 [-32768..32767] * gain_q15 [0..32768] fits in
 *   int32_t [-2^30..2^30].
 * - After >> 10 (free ARM11 barrel shift on ADD), each voice contributes at
 *   most +/-2^20, so all 64 voices at max amplitude sum to at most +/-2^26,
 *   leaving 32x headroom below int32_t overflow with full 15-bit (-90 dB) gain
 *   precision. */
constexpr int GAIN_Q = 15;
constexpr int ACC_SHIFT = 10;
constexpr int OUT_SHIFT = GAIN_Q - ACC_SHIFT; /* 5 */
constexpr float GAIN_SCALE = static_cast<float>(1 << GAIN_Q);
constexpr float ACC_OUT_SCALE = 32768.0F * static_cast<float>(1 << OUT_SHIFT);

static inline int32_t clamp_gain_q15(float g)
{
    if (g <= 0.0F) {
        return 0;
    }
    if (g >= 65535.0F) {
        return 65535;
    }
    return static_cast<int32_t>(g + 0.5F);
}

bool Sound::pcm_is_hw_pinned(const int16_t *pcm) const
{
    if (!voices_external_ || pcm == nullptr) {
        return false;
    }
    for (uint32_t i = 0; i < HW_VOICES; i++) {
        int8_t vi = hw_slots_[i];

        if (vi >= 0 && vi < static_cast<int8_t>(VOICES) &&
            voices_[vi].on && voices_[vi].hw_slot == static_cast<int8_t>(i) &&
            voices_[vi].hw_pcm == pcm) {
            return true;
        }
    }
    return false;
}

void Sound::pcm_release_ptr(int16_t *pcm, bool defer)
{
    if (pcm == nullptr) {
        return;
    }
    if (defer && voices_external_ && deferred_pcm_free_count_ < 64) {
        deferred_pcm_frees_[deferred_pcm_free_count_++] = pcm;
        return;
    }
    if (pcm_free_ != nullptr) {
        pcm_free_(pcm);
    } else {
        free(pcm);
    }
}

void Sound::drain_deferred_pcm_frees()
{
    for (uint32_t i = 0; i < deferred_pcm_free_count_; i++) {
        if (pcm_free_ != nullptr) {
            pcm_free_(deferred_pcm_frees_[i]);
        } else {
            free(deferred_pcm_frees_[i]);
        }
        deferred_pcm_frees_[i] = nullptr;
    }
    deferred_pcm_free_count_ = 0;
}

void Sound::hw_release_voice(Voice &v)
{
    if (v.hw_slot >= 0 && v.hw_slot < static_cast<int8_t>(HW_VOICES)) {
        uint32_t vi = static_cast<uint32_t>(&v - voices_);

        if (hw_slots_[v.hw_slot] == static_cast<int8_t>(vi)) {
            hw_slots_[v.hw_slot] = -1;
        }
    }
    v.hw_slot = -1;
    v.hw_pcm = nullptr;
}

void Sound::hw_detach_pcm(const int16_t *pcm)
{
    for (uint32_t i = 0; i < HW_VOICES; i++) {
        int8_t vi = hw_slots_[i];

        if (vi >= 0 && vi < static_cast<int8_t>(VOICES) &&
            voices_[vi].hw_pcm == pcm) {
            voices_[vi].hw_slot = -1;
            voices_[vi].hw_pcm = nullptr;
            hw_slots_[i] = -1;
        }
    }
}

int8_t Sound::hw_claim_slot(Voice &v, const int16_t *pcm)
{
    uint32_t vi = static_cast<uint32_t>(&v - voices_);

    for (uint32_t i = 0; i < HW_VOICES; i++) {
        int8_t cur = hw_slots_[i];

        if (cur < 0 || !voices_[cur].on || voices_[cur].hw_slot != static_cast<int8_t>(i)) {
            hw_slots_[i] = static_cast<int8_t>(vi);
            v.hw_slot = static_cast<int8_t>(i);
            v.hw_pcm = pcm;
            uint32_t pos = v.position > 0.0 ? static_cast<uint32_t>(v.position) : 0U;

            if (pos >= v.loop_end) {
                pos = v.loops ? v.loop_start : (v.loop_end > 0 ? v.loop_end - 1U : 0U);
            }
            v.hw_start_pos = pos;
            return static_cast<int8_t>(i);
        }
    }
    return -1;
}

void Sound::advance_hw_voice(Voice &v, uint32_t count)
{
    if (!v.on || count == 0) {
        return;
    }
    double next_pos = v.position + v.step * static_cast<double>(count);

    if (v.loops) {
        double loop_len = static_cast<double>(v.loop_end - v.loop_start);

        if (loop_len > 0.0 && next_pos >= static_cast<double>(v.loop_end)) {
            double past = next_pos - static_cast<double>(v.loop_end);

            next_pos = static_cast<double>(v.loop_start) + fmod(past, loop_len);
        }
    } else if (next_pos >= static_cast<double>(v.loop_end)) {
        v.position = static_cast<double>(v.loop_end);
        v.on = false;
        hw_release_voice(v);
        return;
    }
    v.position = next_pos;

    double rem = static_cast<double>(count);

    while (rem > 0.0 && v.on) {
        if (v.phase == PHASE_ATTACK) {
            if (v.attack <= 0.0) {
                break;
            }
            double need = v.level / v.attack;

            if (need <= rem) {
                v.level = 0.0;
                v.phase = PHASE_DECAY1;
                rem -= need;
            } else {
                v.level -= v.attack * rem;
                rem = 0.0;
            }
        } else if (v.phase == PHASE_DECAY1) {
            if (v.decay1 <= 0.0 || v.level >= v.decay_level) {
                if (v.level >= v.decay_level) {
                    v.phase = PHASE_DECAY2;
                    continue;
                }
                break;
            }
            double need = (v.decay_level - v.level) / v.decay1;

            if (need <= rem) {
                v.level = v.decay_level;
                v.phase = PHASE_DECAY2;
                rem -= need;
            } else {
                v.level += v.decay1 * rem;
                rem = 0.0;
            }
        } else if (v.phase == PHASE_DECAY2) {
            v.level += v.decay2 * rem;
            rem = 0.0;
        } else {
            v.level += v.release * rem;
            rem = 0.0;
        }
        if (v.level >= LEVELS - 1 && v.phase != PHASE_ATTACK) {
            v.level = LEVELS - 1;
            v.on = false;
            hw_release_voice(v);
            break;
        }
    }
    if (v.pitch_depth != 0.0 || v.level_depth != 0.0) {
        v.lfo += v.lfo_step * static_cast<double>(count);
        if (v.lfo >= 1.0) {
            v.lfo -= floor(v.lfo);
        }
    }
    if (v.filtered && v.on) {
        double frem = static_cast<double>(count);

        while (frem > 0.0) {
            int fp = v.filter_phase > PHASE_RELEASE ? PHASE_RELEASE : v.filter_phase;
            double target = v.cutoffs[fp + 1];
            double rate = v.filter_rates[fp];

            if (v.cutoff == target) {
                if (fp < PHASE_DECAY2) {
                    v.filter_phase++;
                    continue;
                }
                break;
            }
            if (rate <= 0.0) {
                break;
            }
            double dist = v.cutoff < target ? (target - v.cutoff) : (v.cutoff - target);
            double need = dist / rate;

            if (need <= frem) {
                v.cutoff = target;
                frem -= need;
                if (fp < PHASE_DECAY2) {
                    v.filter_phase++;
                } else {
                    break;
                }
            } else {
                v.cutoff = v.cutoff < target ? (v.cutoff + rate * frem)
                                             : (v.cutoff - rate * frem);
                frem = 0.0;
            }
        }
        int at = static_cast<int>(v.cutoff);

        if (at != v.filter_at) {
            double f = filter_f(at);

            v.filter_gain = f * f;
            v.filter_b1 = 2.0 - f * v.damping - f * f;
            v.filter_b2 = 1.0 - f * v.damping;
            v.filter_at = at;
        }
    }
}

void Sound::hw_voice_snapshot(VoiceHwInfo out[HW_VOICES]) const
{
    for (uint32_t i = 0; i < HW_VOICES; i++) {
        out[i] = VoiceHwInfo{};
        if (!voices_external_) {
            continue;
        }
        int8_t vi = hw_slots_[i];

        if (vi < 0 || vi >= static_cast<int8_t>(VOICES)) {
            continue;
        }
        const Voice &v = voices_[vi];

        if (!v.on || v.hw_slot != static_cast<int8_t>(i) || v.hw_pcm == nullptr) {
            continue;
        }
        double lvl = v.level < 0.0 ? 0.0 : (v.level >= LEVELS - 1 ? LEVELS - 1 : v.level);
        float g = v.gain * envelope_gain(lvl) * MASTER;
        double pitch_mul = 1.0;

        if (v.pitch_depth != 0.0 || v.level_depth != 0.0) {
            const double p = v.lfo;
            auto wave = [p](int kind, bool both) {
                switch (kind) {
                case WAVE_SAW:
                    return both ? 2.0 * p - 1.0 : 1.0 - p;
                case WAVE_SQUARE:
                    return p < 0.5 ? 1.0 : (both ? -1.0 : 0.0);
                case WAVE_TRIANGLE:
                    if (!both) {
                        return p < 0.5 ? 1.0 - 2.0 * p : 2.0 * p - 1.0;
                    }
                    return p < 0.25 ? 4.0 * p : (p < 0.75 ? 2.0 - 4.0 * p : 4.0 * p - 4.0);
                default:
                    return 0.0;
                }
            };

            if (v.pitch_depth != 0.0) {
                double swing = wave(v.pitch_wave, true);

                if (swing != 0.0) {
                    pitch_mul = exp2f(static_cast<float>(swing * v.pitch_depth / 1200.0));
                }
            }
            if (v.level_depth != 0.0) {
                double fall = wave(v.level_wave, false);

                if (fall != 0.0) {
                    g *= expf(static_cast<float>(-fall * v.level_depth * 0.11512925464970228));
                }
            }
        }
        float hz = static_cast<float>(v.step * pitch_mul * RATE);

        if (!(hz >= 100.0F && hz <= 192000.0F)) {
            continue;
        }
        out[i].active = true;
        out[i].loops = v.loops;
        out[i].filtered = v.filtered;
        out[i].age = v.age;
        out[i].pcm = v.hw_pcm;
        out[i].start_pos = v.hw_start_pos;
        out[i].loop_start = v.loop_start;
        out[i].loop_end = v.loop_end;
        out[i].rate = hz;
        out[i].left = g * v.direct_left;
        out[i].right = g * v.direct_right;
        if (v.filtered) {
            int at = v.filter_at >= 0 ? v.filter_at : static_cast<int>(v.cutoff);
            double f = filter_f(at);

            out[i].filter_at = at;
            out[i].fg = static_cast<float>(f * f);
            out[i].fb1 = static_cast<float>(2.0 - f * v.damping - f * f);
            out[i].fb2 = static_cast<float>(1.0 - f * v.damping);
        }
    }
}

void Sound::pcm_cache_clear(bool defer)
{
    for (uint32_t i = 0; i < HW_VOICES; i++) {
        int8_t vi = hw_slots_[i];

        if (vi >= 0 && vi < static_cast<int8_t>(VOICES)) {
            voices_[vi].hw_slot = -1;
            voices_[vi].hw_pcm = nullptr;
        }
        hw_slots_[i] = -1;
    }
    for (PcmCacheEntry &e : pcm_cache_) {
        pcm_release_ptr(e.pcm, defer);
        e = PcmCacheEntry{};
    }
    pcm_cache_bytes_ = 0;
    pcm_cache_clock_ = 0;
}

void Sound::pcm_cache_invalidate(uint32_t addr, uint32_t bytes)
{
    uint32_t end = addr + bytes;

    for (PcmCacheEntry &e : pcm_cache_) {
        if (e.pcm != nullptr && e.start < end && e.start + e.byte_len > addr) {
            bool pinned = pcm_is_hw_pinned(e.pcm);

            if (pinned) {
                hw_detach_pcm(e.pcm);
            }
            pcm_cache_bytes_ -= e.pcm_bytes;
            pcm_release_ptr(e.pcm, pinned);
            e = PcmCacheEntry{};
        }
    }
}

inline int32_t clamp24(int32_t x)
{
#if defined(__arm__) && !defined(__thumb__)
    int32_t out;

    __asm__("ssat %0, #24, %1" : "=r"(out) : "r"(x));
    return out;
#else
    return x > 8388607 ? 8388607 : x < -8388608 ? -8388608 : x;
#endif
}

const int16_t *Sound::pcm_cache_get(const Voice &v)
{
    if (v.format != FORMAT_ADPCM && v.format != FORMAT_PCM16 &&
        v.format != FORMAT_PCM8) {
        return nullptr;
    }
    if (v.loops) {
        if (v.loop_end <= v.loop_start || v.loop_end > PCM_CACHE_MAX_SAMPLES) {
            return nullptr;
        }
    } else {
        if (v.loop_end <= 1 || v.loop_end > PCM_CACHE_MAX_SAMPLES) {
            return nullptr;
        }
    }
    const uint32_t loop_start_key = v.loops ? v.loop_start : UINT32_MAX;
    const uint32_t byte_len = v.format == FORMAT_ADPCM   ? (v.loop_end / 2 + 1)
                              : v.format == FORMAT_PCM16 ? (v.loop_end * 2)
                                                         : v.loop_end;

    if (v.start + byte_len > SOUND_MEMORY) {
        return nullptr;
    }
    pcm_cache_clock_++;
    PcmCacheEntry *victim = nullptr;

    for (PcmCacheEntry &e : pcm_cache_) {
        if (e.pcm != nullptr && e.start == v.start && e.format == v.format &&
            e.loop_start == loop_start_key && e.loop_end == v.loop_end) {
            e.used = pcm_cache_clock_;
            e.used_frame = pcm_cache_frame_;
            return e.pcm;
        }
        if (e.pcm == nullptr) {
            victim = &e;
        } else if ((victim == nullptr || victim->pcm != nullptr) &&
                   e.used_frame != pcm_cache_frame_ &&
                   !pcm_is_hw_pinned(e.pcm) &&
                   (victim == nullptr || e.used < victim->used)) {
            victim = &e;
        }
    }
    const uint32_t need_bytes = (v.loop_end + 1) * sizeof(int16_t);

    /* Never evict entries actively used in this render block or pinned by
     * hardware NDSP channels 3..23. */
    uint32_t evictable_bytes = 0;

    for (const PcmCacheEntry &e : pcm_cache_) {
        if (e.pcm != nullptr && e.used_frame != pcm_cache_frame_ &&
            !pcm_is_hw_pinned(e.pcm)) {
            evictable_bytes += e.pcm_bytes;
        }
    }
    if (pcm_cache_bytes_ - evictable_bytes + need_bytes > PCM_CACHE_MAX_BYTES ||
        victim == nullptr) {
        return nullptr;
    }
    /* Evict oldest unpinned entries until total cached PCM stays under budget. */
    while (pcm_cache_bytes_ + need_bytes > PCM_CACHE_MAX_BYTES) {
        PcmCacheEntry *oldest = nullptr;

        for (PcmCacheEntry &e : pcm_cache_) {
            if (e.pcm != nullptr && e.used_frame != pcm_cache_frame_ &&
                !pcm_is_hw_pinned(e.pcm) &&
                (oldest == nullptr || e.used < oldest->used)) {
                oldest = &e;
            }
        }
        if (oldest == nullptr) {
            return nullptr;
        }
        pcm_cache_bytes_ -= oldest->pcm_bytes;
        pcm_release_ptr(oldest->pcm, false);
        *oldest = PcmCacheEntry{};
        victim = oldest;
    }
    auto *pcm = static_cast<int16_t *>(
        pcm_alloc_ != nullptr ? pcm_alloc_(need_bytes) : malloc(need_bytes));

    if (pcm == nullptr) {
        return nullptr;
    }
    const uint8_t *mem = memory_ + v.start;

    if (v.format == FORMAT_ADPCM) {
        int32_t val = 0, q = ADPCM_LEAST;

        for (uint32_t n = 0; n < v.loop_end; n++) {
            uint32_t code = (mem[n >> 1] >> ((n & 1) << 2)) & 15;

            adpcm_decode(code, val, q);
            pcm[n] = static_cast<int16_t>(val);
        }
    } else if (v.format == FORMAT_PCM16) {
        memcpy(pcm, mem, v.loop_end * sizeof(int16_t));
    } else {
        for (uint32_t n = 0; n < v.loop_end; n++) {
            pcm[n] = static_cast<int16_t>(static_cast<int8_t>(mem[n]) << 8);
        }
    }
    pcm[v.loop_end] = v.loops ? pcm[v.loop_start] : pcm[v.loop_end - 1];
    if (pcm_flush_ != nullptr) {
        pcm_flush_(pcm, need_bytes);
    }
    if (victim->pcm != nullptr) {
        pcm_cache_bytes_ -= victim->pcm_bytes;
        pcm_release_ptr(victim->pcm, false);
    }
    victim->start = v.start;
    victim->format = v.format;
    victim->loop_start = loop_start_key;
    victim->loop_end = v.loop_end;
    victim->byte_len = byte_len;
    victim->pcm_bytes = need_bytes;
    victim->used = pcm_cache_clock_;
    victim->used_frame = pcm_cache_frame_;
    victim->pcm = pcm;
    pcm_cache_bytes_ += need_bytes;
    return pcm;
}

/* voice_frame for count frames, into Q5 int32 left and right, where nothing
 * but the voice's own frames comes between them: ADPCM, PCM16, and PCM8 voices
 * run in integer registers on ARM11. Voices with LFO update pitch/gain at
 * control rate (every 16 samples, ~2 kHz) and share the same fast paths. */
void Sound::voice_block(Voice &v, int32_t *__restrict left, int32_t *__restrict right,
                        uint32_t count)
{
    if (count == 0 || !v.on) {
        return;
    }
    if (!nonzero(v.pitch_depth) && !nonzero(v.level_depth)) {
        voice_block_run(v, left, right, count, 1.0, 1.0F);
        return;
    }
    constexpr uint32_t LFO_STEP_SAMPLES = 16;
    uint32_t done = 0;

    while (done < count && v.on) {
        uint32_t sub = count - done < LFO_STEP_SAMPLES ? count - done : LFO_STEP_SAMPLES;
        double lfo_pitch = 1.0, lfo_gain = 1.0;

        lfo_frame(v, lfo_pitch, lfo_gain);
        if (sub > 1) {
            v.lfo += v.lfo_step * static_cast<double>(sub - 1);
            if (v.lfo >= 1.0) {
                v.lfo -= floor(v.lfo);
            }
        }
        voice_block_run(v, left + done, right + done, sub, lfo_pitch,
                        static_cast<float>(lfo_gain));
        done += sub;
    }
}

void Sound::voice_block_run(Voice &v, int32_t *__restrict left, int32_t *__restrict right,
                            uint32_t count, double pitch_mul, float gain_mul)
{
    if (count == 0 || !v.on) {
        return;
    }
    const double advance = v.step * pitch_mul * RATE_SCALE;
    const uint32_t mem_need =
        v.format == FORMAT_ADPCM   ? v.loop_end / 2 + 1
        : v.format == FORMAT_PCM16 ? v.loop_end * 2
                                   : v.loop_end;
    bool fast_base = v.loop_end > 1 && v.start + mem_need < SOUND_MEMORY &&
                     advance >= 0 && advance < 256.0 && v.position >= 0 &&
                     v.position < static_cast<double>(v.loop_end);

    if (!fast_base) {
        for (uint32_t k = 0; k < count && v.on; k++) {
            float fl = 0.0F, fr = 0.0F;

            voice_frame(v, fl, fr);
            left[k] += static_cast<int32_t>(fl * (MASTER * ACC_OUT_SCALE));
            right[k] += static_cast<int32_t>(fr * (MASTER * ACC_OUT_SCALE));
        }
        return;
    }
    const bool filtered = v.filtered;
    int phase = v.phase;
    float level = static_cast<float>(v.level);
    const float v_gain = v.gain * gain_mul;
    const bool amp_steady =
        (phase == PHASE_DECAY2 && v.decay2 == 0.0) ||
        (phase == PHASE_DECAY1 && v.decay1 == 0.0 && level < static_cast<float>(v.decay_level));
    const bool steady_env = !filtered && amp_steady;
    const int16_t *__restrict cached_pcm =
        v.format == FORMAT_ADPCM ? pcm_cache_get(v) : nullptr;

    /* Ultra-fast 32-bit 17.15 fixed-point path for ALL steady looping voices
     * (cached ADPCM up to 98304 samples, plus native PCM16 and PCM8 up to
     * 131071 samples) with inline loop wrap and zero 64-bit arithmetic. */
    if (steady_env && v.loops && v.loop_end > v.loop_start && v.loop_end < 131071U) {
        if (level >= LEVELS - 1 && phase != PHASE_ATTACK) {
            v.on = false;
            return;
        }
        const int16_t *__restrict pcm = cached_pcm;
        const bool fast_pcm16 = (v.format == FORMAT_PCM16 && (v.start & 1U) == 0);
        const bool fast_pcm8 = (v.format == FORMAT_PCM8);

        if (pcm != nullptr || fast_pcm16 || fast_pcm8) {
            const float scale = v_gain * envelope_gain(level) * (MASTER * GAIN_SCALE);
            const int32_t gl_q = clamp_gain_q15(scale * v.direct_left);
            const int32_t gr_q = clamp_gain_q15(scale * v.direct_right);
            const uint32_t loop_end_fp = v.loop_end << 15;
            const uint32_t loop_len_fp = (v.loop_end - v.loop_start) << 15;
            uint32_t pos = static_cast<uint32_t>(v.position * 32768.0);
            const uint32_t adv = static_cast<uint32_t>(advance * 32768.0 + 0.5);

            if (gl_q != 0 || gr_q != 0) {
                if (pcm != nullptr) {
                    uint32_t k = 0;

                    while (k < count) {
                        if (pos >= loop_end_fp) {
                            pos -= loop_len_fp;
                            while (pos >= loop_end_fp) {
                                pos -= loop_len_fp;
                            }
                        }
                        uint32_t chunk = count - k;

                        if (adv != 0 && pos + adv * chunk >= loop_end_fp) {
                            chunk = (loop_end_fp - 1U - pos) / adv + 1U;
                            if (chunk > count - k) {
                                chunk = count - k;
                            }
                        }
                        uint32_t end_k = k + chunk;

                        if (gl_q == gr_q) {
                            for (; k < end_k; k++) {
                                uint32_t at = pos >> 15;
                                int32_t frac = static_cast<int32_t>(pos & 0x7fffU);
                                int32_t a = pcm[at];
                                int32_t x = a + (((pcm[at + 1] - a) * frac) >> 15);
                                int32_t m = (x * gl_q) >> ACC_SHIFT;

                                left[k] += m;
                                right[k] += m;
                                pos += adv;
                            }
                        } else {
                            for (; k < end_k; k++) {
                                uint32_t at = pos >> 15;
                                int32_t frac = static_cast<int32_t>(pos & 0x7fffU);
                                int32_t a = pcm[at];
                                int32_t x = a + (((pcm[at + 1] - a) * frac) >> 15);

                                left[k] += (x * gl_q) >> ACC_SHIFT;
                                right[k] += (x * gr_q) >> ACC_SHIFT;
                                pos += adv;
                            }
                        }
                    }
                } else if (fast_pcm16) {
                    const auto *__restrict p16 =
                        reinterpret_cast<const int16_t *>(memory_ + v.start);
                    const uint32_t llast = v.loop_end - 1;
                    const int32_t wrap_b = p16[v.loop_start];

                    for (uint32_t k = 0; k < count; k++) {
                        if (pos >= loop_end_fp) {
                            pos -= loop_len_fp;
                            while (pos >= loop_end_fp) {
                                pos -= loop_len_fp;
                            }
                        }
                        uint32_t at = pos >> 15;
                        int32_t frac = static_cast<int32_t>(pos & 0x7fffU);
                        int32_t a = p16[at];
                        int32_t b = at < llast ? p16[at + 1] : wrap_b;
                        int32_t x = a + (((b - a) * frac) >> 15);

                        left[k] += (x * gl_q) >> ACC_SHIFT;
                        right[k] += (x * gr_q) >> ACC_SHIFT;
                        pos += adv;
                    }
                } else {
                    const auto *__restrict p8 =
                        reinterpret_cast<const int8_t *>(memory_ + v.start);
                    const uint32_t llast = v.loop_end - 1;
                    const int32_t wrap_b = static_cast<int32_t>(p8[v.loop_start]) * 256;

                    for (uint32_t k = 0; k < count; k++) {
                        if (pos >= loop_end_fp) {
                            pos -= loop_len_fp;
                            while (pos >= loop_end_fp) {
                                pos -= loop_len_fp;
                            }
                        }
                        uint32_t at = pos >> 15;
                        int32_t frac = static_cast<int32_t>(pos & 0x7fffU);
                        int32_t a = static_cast<int32_t>(p8[at]) * 256;
                        int32_t b = at < llast ? static_cast<int32_t>(p8[at + 1]) * 256 : wrap_b;
                        int32_t x = a + (((b - a) * frac) >> 15);

                        left[k] += (x * gl_q) >> ACC_SHIFT;
                        right[k] += (x * gr_q) >> ACC_SHIFT;
                        pos += adv;
                    }
                }
            } else {
                uint64_t next_pos = static_cast<uint64_t>(pos) + static_cast<uint64_t>(adv) * count;

                if (next_pos >= loop_end_fp) {
                    uint64_t past = next_pos - loop_end_fp;
                    pos = (v.loop_start << 15) + static_cast<uint32_t>(past % loop_len_fp);
                } else {
                    pos = static_cast<uint32_t>(next_pos);
                }
            }
            if (pos >= loop_end_fp) {
                pos -= loop_len_fp;
                while (pos >= loop_end_fp) {
                    pos -= loop_len_fp;
                }
            }
            v.position = static_cast<double>(pos) * (1.0 / 32768.0);
            /* Keep ADPCM decoder consistent if voice ever switches to voice_frame. */
            if (v.format == FORMAT_ADPCM && v.decoded > 0) {
                v.decoded = 0;
                v.value = 0;
                v.quant = ADPCM_LEAST;
                v.previous = 0;
                v.loop_saved = false;
            }
            return;
        }
    }
    /* Ultra-fast 32-bit 17.15 fixed-point path for steady-filter + steady-amp
     * cached ADPCM voices (both looping and one-shot): native 32x32->64 smull/
     * smlal biquad, hoisted constant (gl_q, gr_q), zero per-sample envelope
     * switch, and inline loop wrap for looping voices. */
    if (filtered && amp_steady && cached_pcm != nullptr && v.loop_end < 131071U &&
        (v.loops ? (v.loop_end > v.loop_start) : (v.position < static_cast<double>(v.loop_end) - 1.0))) {
        int fphase0 = v.filter_phase > PHASE_RELEASE ? PHASE_RELEASE : v.filter_phase;
        float cutoff = static_cast<float>(v.cutoff);
        float target0 = static_cast<float>(v.cutoffs[fphase0 + 1]);
        bool is_sfilt = (fphase0 >= PHASE_DECAY2 && cutoff == target0) ||
                        (cutoff != target0 && static_cast<float>(v.filter_rates[fphase0]) == 0.0F);

        if (is_sfilt) {
            if (level >= LEVELS - 1 && phase != PHASE_ATTACK) {
                v.on = false;
                return;
            }
            int cat = static_cast<int>(cutoff);
            float fg = static_cast<float>(v.filter_gain);
            float fb1 = static_cast<float>(v.filter_b1);
            float fb2 = static_cast<float>(v.filter_b2);

            if (cat != v.filter_at) {
                float f = static_cast<float>(filter_f(cat));
                float damp = static_cast<float>(v.damping);

                fg = f * f;
                fb1 = 2.0F - f * damp - fg;
                fb2 = 1.0F - f * damp;
                v.filter_gain = fg;
                v.filter_b1 = fb1;
                v.filter_b2 = fb2;
                v.filter_at = cat;
            }
            const int32_t fg_q = static_cast<int32_t>(fg * 16777216.0F + 0.5F);
            const int32_t fb1_q = static_cast<int32_t>(fb1 * 16777216.0F + 0.5F);
            const int32_t fb2_q = static_cast<int32_t>(fb2 * 16777216.0F + 0.5F);
            int32_t iy1 = static_cast<int32_t>(static_cast<float>(v.filter_y1) * 8388608.0F);
            int32_t iy2 = static_cast<int32_t>(static_cast<float>(v.filter_y2) * 8388608.0F);
            const float scale = v_gain * envelope_gain(level) * (MASTER * GAIN_SCALE);
            const int32_t gl_q = clamp_gain_q15(scale * v.direct_left);
            const int32_t gr_q = clamp_gain_q15(scale * v.direct_right);
            const uint32_t loop_end_fp = v.loop_end << 15;
            const uint32_t loop_len_fp = v.loops ? ((v.loop_end - v.loop_start) << 15) : 0U;
            uint32_t pos = static_cast<uint32_t>(v.position * 32768.0);
            const uint32_t adv = static_cast<uint32_t>(advance * 32768.0 + 0.5);
            uint32_t run_count = count;

            if (!v.loops) {
                const uint32_t safe_end = (v.loop_end - 1U) << 15;

                if (pos >= safe_end) {
                    run_count = 0;
                } else if (adv != 0 && static_cast<uint64_t>(pos) + static_cast<uint64_t>(adv) * run_count >= safe_end) {
                    run_count = (safe_end - 1U - pos) / adv;
                    if (run_count > count) {
                        run_count = count;
                    }
                }
            }
            if (run_count > 0) {
                uint32_t k = 0;

                while (k < run_count) {
                    if (v.loops && pos >= loop_end_fp) {
                        pos -= loop_len_fp;
                        while (pos >= loop_end_fp) {
                            pos -= loop_len_fp;
                        }
                    }
                    uint32_t chunk = run_count - k;

                    if (v.loops && adv != 0 &&
                        static_cast<uint64_t>(pos) + static_cast<uint64_t>(adv) * chunk >= loop_end_fp) {
                        chunk = (loop_end_fp - 1U - pos) / adv + 1U;
                        if (chunk > run_count - k) {
                            chunk = run_count - k;
                        }
                    }
                    const uint32_t end_k = k + chunk;

                    if (gl_q == gr_q) {
                        for (; k < end_k; k++) {
                            uint32_t at = pos >> 15;
                            int32_t frac = static_cast<int32_t>(pos & 0x7fffU);
                            int32_t a = cached_pcm[at];
                            int32_t x = a + (((cached_pcm[at + 1] - a) * frac) >> 15);
                            int64_t acc = static_cast<int64_t>(fg_q) * (x * 256);

                            acc += static_cast<int64_t>(fb1_q) * iy1;
                            acc -= static_cast<int64_t>(fb2_q) * iy2;
                            int32_t iy = clamp24(static_cast<int32_t>(acc >> 24));

                            iy2 = iy1;
                            iy1 = iy;
                            int32_t m = ((iy >> 8) * gl_q) >> ACC_SHIFT;

                            left[k] += m;
                            right[k] += m;
                            pos += adv;
                        }
                    } else {
                        for (; k < end_k; k++) {
                            uint32_t at = pos >> 15;
                            int32_t frac = static_cast<int32_t>(pos & 0x7fffU);
                            int32_t a = cached_pcm[at];
                            int32_t x = a + (((cached_pcm[at + 1] - a) * frac) >> 15);
                            int64_t acc = static_cast<int64_t>(fg_q) * (x * 256);

                            acc += static_cast<int64_t>(fb1_q) * iy1;
                            acc -= static_cast<int64_t>(fb2_q) * iy2;
                            int32_t iy = clamp24(static_cast<int32_t>(acc >> 24));

                            iy2 = iy1;
                            iy1 = iy;
                            int32_t iy16 = iy >> 8;

                            left[k] += (iy16 * gl_q) >> ACC_SHIFT;
                            right[k] += (iy16 * gr_q) >> ACC_SHIFT;
                            pos += adv;
                        }
                    }
                }
                if (v.loops && pos >= loop_end_fp) {
                    pos -= loop_len_fp;
                    while (pos >= loop_end_fp) {
                        pos -= loop_len_fp;
                    }
                }
                v.position = static_cast<double>(pos) * (1.0 / 32768.0);
                v.filter_y1 = static_cast<float>(iy1) * (1.0F / 8388608.0F);
                v.filter_y2 = static_cast<float>(iy2) * (1.0F / 8388608.0F);
                if (v.decoded > 0) {
                    v.decoded = 0;
                    v.value = 0;
                    v.quant = ADPCM_LEAST;
                    v.previous = 0;
                    v.loop_saved = false;
                }
            }
            for (uint32_t k = run_count; k < count && v.on; k++) {
                float fl = 0.0F, fr = 0.0F;

                voice_frame(v, fl, fr, cached_pcm);
                left[k] += static_cast<int32_t>(fl * (MASTER * ACC_OUT_SCALE));
                right[k] += static_cast<int32_t>(fr * (MASTER * ACC_OUT_SCALE));
            }
            return;
        }
    }
    if (v.position >= static_cast<double>(v.loop_end) - 1.0) {
        for (uint32_t k = 0; k < count && v.on; k++) {
            float fl = 0.0F, fr = 0.0F;

            voice_frame(v, fl, fr, cached_pcm);
            left[k] += static_cast<int32_t>(fl * (MASTER * ACC_OUT_SCALE));
            right[k] += static_cast<int32_t>(fr * (MASTER * ACC_OUT_SCALE));
        }
        return;
    }
    /* Run as many frames as stay strictly before loop_end - 1 in the fast
     * integer path; if the block crosses loop_end, finish the tail via
     * voice_frame so loop wrap / one-shot stop is exact. */
    uint32_t fast_n = count;
    double end_pos = v.position + advance * (count + 1) + 1.0;

    if (end_pos >= static_cast<double>(v.loop_end) - 1.0) {
        if (advance > 0.0) {
            double avail = (static_cast<double>(v.loop_end) - 2.0 - v.position) / advance;

            fast_n = avail > 1.0 ? static_cast<uint32_t>(avail) - 1U : 0U;
            if (fast_n > count) {
                fast_n = count;
            }
        } else {
            fast_n = 0;
        }
    }
    if (fast_n == 0) {
        for (uint32_t k = 0; k < count && v.on; k++) {
            float fl = 0.0F, fr = 0.0F;

            voice_frame(v, fl, fr, cached_pcm);
            left[k] += static_cast<int32_t>(fl * (MASTER * ACC_OUT_SCALE));
            right[k] += static_cast<int32_t>(fr * (MASTER * ACC_OUT_SCALE));
        }
        return;
    }

    const uint8_t *memory = memory_ + v.start;
    uint64_t pos_fp = static_cast<uint64_t>(v.position * 4294967296.0);
    const uint64_t adv_fp = static_cast<uint64_t>(advance * 4294967296.0);
    uint32_t decoded = v.decoded;
    int32_t value = v.value, quant = v.quant, previous = v.previous;
    const float gain = v_gain, to_left = v.direct_left, to_right = v.direct_right;

    auto decode_sample = [&](uint32_t at, int32_t &a_out, int32_t &b_out) {
        if (v.format == FORMAT_ADPCM) {
            while (decoded <= at + 1) {
                uint32_t n = decoded;

                if (v.loops && n == v.loop_start && !v.loop_saved) {
                    v.loop_value = value;
                    v.loop_quant = quant;
                    v.loop_saved = true;
                }
                uint32_t code = (memory[n >> 1] >> ((n & 1) << 2)) & 15;

                previous = value;
                adpcm_decode(code, value, quant);
                decoded++;
            }
            b_out = at + 2 == decoded ? value : previous;
            a_out = previous;
        } else if (v.format == FORMAT_PCM16) {
            a_out = static_cast<int16_t>(read16(memory + 2 * at));
            b_out = static_cast<int16_t>(read16(memory + 2 * (at + 1)));
        } else {
            a_out = static_cast<int32_t>(static_cast<int8_t>(memory[at])) << 8;
            b_out = static_cast<int32_t>(static_cast<int8_t>(memory[at + 1])) << 8;
        }
    };

    if (steady_env) {
        if (level >= LEVELS - 1 && phase != PHASE_ATTACK) {
            v.on = false;
            return;
        }
        const float scale = gain * envelope_gain(level) * (MASTER * GAIN_SCALE);
        const int32_t gl_q = clamp_gain_q15(scale * to_left);
        const int32_t gr_q = clamp_gain_q15(scale * to_right);

        if (gl_q != 0 || gr_q != 0) {
            if (cached_pcm != nullptr) {
                if (v.loop_end < 131071U) {
                    uint32_t pos = static_cast<uint32_t>(v.position * 32768.0);
                    const uint32_t adv = static_cast<uint32_t>(advance * 32768.0 + 0.5);

                    if (gl_q == gr_q) {
                        for (uint32_t k = 0; k < fast_n; k++) {
                            uint32_t at = pos >> 15;
                            int32_t frac = static_cast<int32_t>(pos & 0x7fffU);
                            int32_t a = cached_pcm[at];
                            int32_t x = a + (((cached_pcm[at + 1] - a) * frac) >> 15);
                            int32_t m = (x * gl_q) >> ACC_SHIFT;

                            left[k] += m;
                            right[k] += m;
                            pos += adv;
                        }
                    } else {
                        for (uint32_t k = 0; k < fast_n; k++) {
                            uint32_t at = pos >> 15;
                            int32_t frac = static_cast<int32_t>(pos & 0x7fffU);
                            int32_t a = cached_pcm[at];
                            int32_t x = a + (((cached_pcm[at + 1] - a) * frac) >> 15);

                            left[k] += (x * gl_q) >> ACC_SHIFT;
                            right[k] += (x * gr_q) >> ACC_SHIFT;
                            pos += adv;
                        }
                    }
                    pos_fp = static_cast<uint64_t>(pos) << 17;
                } else {
                    for (uint32_t k = 0; k < fast_n; k++) {
                        uint32_t at = static_cast<uint32_t>(pos_fp >> 32);
                        int32_t frac15 = static_cast<int32_t>(static_cast<uint32_t>(pos_fp) >> 17);
                        int32_t a = cached_pcm[at];
                        int32_t x = a + (((cached_pcm[at + 1] - a) * frac15) >> 15);

                        left[k] += (x * gl_q) >> ACC_SHIFT;
                        right[k] += (x * gr_q) >> ACC_SHIFT;
                        pos_fp += adv_fp;
                    }
                }
            } else if (v.format == FORMAT_ADPCM) {
                const bool check_loop = v.loops && !v.loop_saved;
                const uint32_t lstart = v.loop_start;

                for (uint32_t k = 0; k < fast_n; k++) {
                    uint32_t at = static_cast<uint32_t>(pos_fp >> 32);
                    int32_t frac15 = static_cast<int32_t>(static_cast<uint32_t>(pos_fp) >> 17);

                    while (decoded <= at + 1) {
                        uint32_t n = decoded;

                        if (check_loop && n == lstart && !v.loop_saved) {
                            v.loop_value = value;
                            v.loop_quant = quant;
                            v.loop_saved = true;
                        }
                        uint32_t code = (memory[n >> 1] >> ((n & 1) << 2)) & 15;

                        previous = value;
                        adpcm_decode(code, value, quant);
                        decoded++;
                    }
                    int32_t b = at + 2 == decoded ? value : previous;
                    int32_t a = previous;
                    int32_t x = a + (((b - a) * frac15) >> 15);

                    left[k] += (x * gl_q) >> ACC_SHIFT;
                    right[k] += (x * gr_q) >> ACC_SHIFT;
                    pos_fp += adv_fp;
                }
            } else {
                for (uint32_t k = 0; k < fast_n; k++) {
                    uint32_t at = static_cast<uint32_t>(pos_fp >> 32);
                    int32_t frac15 = static_cast<int32_t>(static_cast<uint32_t>(pos_fp) >> 17);
                    int32_t a, b;

                    decode_sample(at, a, b);
                    int32_t x = a + (((b - a) * frac15) >> 15);

                    left[k] += (x * gl_q) >> ACC_SHIFT;
                    right[k] += (x * gr_q) >> ACC_SHIFT;
                    pos_fp += adv_fp;
                }
            }
        } else {
            pos_fp += adv_fp * fast_n;
        }
        v.position = static_cast<double>(pos_fp) * (1.0 / 4294967296.0);
        v.decoded = decoded;
        v.value = value;
        v.quant = quant;
        v.previous = previous;
    } else if (!filtered) {
        const float attack = static_cast<float>(v.attack);
        const float decay1 = static_cast<float>(v.decay1);
        const float decay2 = static_cast<float>(v.decay2);
        const float release = static_cast<float>(v.release);
        const float decay_level = static_cast<float>(v.decay_level);
        const int32_t gl_base_q = clamp_gain_q15(gain * to_left * (MASTER * GAIN_SCALE));
        const int32_t gr_base_q = clamp_gain_q15(gain * to_right * (MASTER * GAIN_SCALE));
        const uint16_t *env_q15 = envelope_q15();
        const bool is_adpcm = v.format == FORMAT_ADPCM;
        const bool check_loop = v.loops && !v.loop_saved;
        const uint32_t lstart = v.loop_start;

        for (uint32_t k = 0; k < fast_n; k++) {
            uint32_t at = static_cast<uint32_t>(pos_fp >> 32);
            int32_t frac15 = static_cast<int32_t>(static_cast<uint32_t>(pos_fp) >> 17);
            int32_t a, b;

            if (cached_pcm != nullptr) {
                a = cached_pcm[at];
                b = cached_pcm[at + 1];
            } else if (is_adpcm) {
                while (decoded <= at + 1) {
                    uint32_t n = decoded;

                    if (check_loop && n == lstart && !v.loop_saved) {
                        v.loop_value = value;
                        v.loop_quant = quant;
                        v.loop_saved = true;
                    }
                    uint32_t code = (memory[n >> 1] >> ((n & 1) << 2)) & 15;

                    previous = value;
                    adpcm_decode(code, value, quant);
                    decoded++;
                }
                b = at + 2 == decoded ? value : previous;
                a = previous;
            } else {
                decode_sample(at, a, b);
            }
            int32_t x = a + (((b - a) * frac15) >> 15);

            switch (phase) {
            case PHASE_ATTACK:
                level -= attack;
                if (level <= 0.0F) {
                    level = 0.0F;
                    phase = PHASE_DECAY1;
                }
                break;
            case PHASE_DECAY1:
                level += decay1;
                if (level >= decay_level) {
                    phase = PHASE_DECAY2;
                }
                break;
            case PHASE_DECAY2:
                level += decay2;
                break;
            default:
                level += release;
                break;
            }
            if (level >= LEVELS - 1 && phase != PHASE_ATTACK) {
                v.on = false;
                break;
            }
            int32_t env_q = env_q15[static_cast<int>(level)];
            int32_t gl_q = (env_q * gl_base_q) >> 15;
            int32_t gr_q = (env_q * gr_base_q) >> 15;

            left[k] += (x * gl_q) >> ACC_SHIFT;
            right[k] += (x * gr_q) >> ACC_SHIFT;
            pos_fp += adv_fp;
        }
        v.position = static_cast<double>(pos_fp) * (1.0 / 4294967296.0);
        v.level = level;
        v.phase = phase;
        v.decoded = decoded;
        v.value = value;
        v.quant = quant;
        v.previous = previous;
    } else {
        const float attack = static_cast<float>(v.attack);
        const float decay1 = static_cast<float>(v.decay1);
        const float decay2 = static_cast<float>(v.decay2);
        const float release = static_cast<float>(v.release);
        const float decay_level = static_cast<float>(v.decay_level);
        float cutoff = static_cast<float>(v.cutoff);
        float y1 = static_cast<float>(v.filter_y1), y2 = static_cast<float>(v.filter_y2);
        float fg = static_cast<float>(v.filter_gain), fb1 = static_cast<float>(v.filter_b1),
              fb2 = static_cast<float>(v.filter_b2);
        int filter_phase = v.filter_phase, filter_at = v.filter_at;
        const float damping = static_cast<float>(v.damping);
        const bool is_adpcm = v.format == FORMAT_ADPCM;
        const bool check_loop = v.loops && !v.loop_saved;
        const uint32_t lstart = v.loop_start;
        /* Fixed-point Q14 biquad when filter cutoff is steady at its target
         * (true for >95% of a filtered note's lifetime). */
        int fphase0 = filter_phase > PHASE_RELEASE ? PHASE_RELEASE : filter_phase;
        float target0 = static_cast<float>(v.cutoffs[fphase0 + 1]);
        bool steady_filter = (fphase0 >= PHASE_DECAY2 && cutoff == target0) ||
                             (cutoff != target0 && static_cast<float>(v.filter_rates[fphase0]) == 0.0F);

        if (steady_filter) {
            int cat = static_cast<int>(cutoff);
            if (cat != filter_at) {
                float f = static_cast<float>(filter_f(cat));
                fg = f * f;
                fb1 = 2.0F - f * damping - fg;
                fb2 = 1.0F - f * damping;
                filter_at = cat;
            }
            const int32_t fg_q = static_cast<int32_t>(fg * 16777216.0F + 0.5F);
            const int32_t fb1_q = static_cast<int32_t>(fb1 * 16777216.0F + 0.5F);
            const int32_t fb2_q = static_cast<int32_t>(fb2 * 16777216.0F + 0.5F);
            int32_t iy1 = static_cast<int32_t>(y1 * 8388608.0F);
            int32_t iy2 = static_cast<int32_t>(y2 * 8388608.0F);
            const int32_t gl_base_q = clamp_gain_q15(gain * to_left * (MASTER * GAIN_SCALE));
            const int32_t gr_base_q = clamp_gain_q15(gain * to_right * (MASTER * GAIN_SCALE));
            const uint16_t *env_q15 = envelope_q15();

            for (uint32_t k = 0; k < fast_n; k++) {
                uint32_t at = static_cast<uint32_t>(pos_fp >> 32);
                int32_t frac15 = static_cast<int32_t>(static_cast<uint32_t>(pos_fp) >> 17);
                int32_t a, b;

                if (cached_pcm != nullptr) {
                    a = cached_pcm[at];
                    b = cached_pcm[at + 1];
                } else if (is_adpcm) {
                    while (decoded <= at + 1) {
                        uint32_t n = decoded;

                        if (check_loop && n == lstart && !v.loop_saved) {
                            v.loop_value = value;
                            v.loop_quant = quant;
                            v.loop_saved = true;
                        }
                        uint32_t code = (memory[n >> 1] >> ((n & 1) << 2)) & 15;

                        previous = value;
                        adpcm_decode(code, value, quant);
                        decoded++;
                    }
                    b = at + 2 == decoded ? value : previous;
                    a = previous;
                } else {
                    decode_sample(at, a, b);
                }
                int32_t x = a + (((b - a) * frac15) >> 15);

                switch (phase) {
                case PHASE_ATTACK:
                    level -= attack;
                    if (level <= 0.0F) {
                        level = 0.0F;
                        phase = PHASE_DECAY1;
                    }
                    break;
                case PHASE_DECAY1:
                    level += decay1;
                    if (level >= decay_level) {
                        phase = PHASE_DECAY2;
                    }
                    break;
                case PHASE_DECAY2:
                    level += decay2;
                    break;
                default:
                    level += release;
                    break;
                }
                if (level >= LEVELS - 1 && phase != PHASE_ATTACK) {
                    v.on = false;
                    break;
                }
                int64_t acc = static_cast<int64_t>(fg_q) * (x * 256);

                acc += static_cast<int64_t>(fb1_q) * iy1;
                acc -= static_cast<int64_t>(fb2_q) * iy2;
                int32_t iy = clamp24(static_cast<int32_t>(acc >> 24));
                iy2 = iy1;
                iy1 = iy;
                int32_t env_q = env_q15[static_cast<int>(level)];
                int32_t gl_q = (env_q * gl_base_q) >> 15;
                int32_t gr_q = (env_q * gr_base_q) >> 15;

                int32_t iy16 = iy >> 8;
                left[k] += (iy16 * gl_q) >> ACC_SHIFT;
                right[k] += (iy16 * gr_q) >> ACC_SHIFT;
                pos_fp += adv_fp;
            }
            y1 = static_cast<float>(iy1) * (1.0F / 8388608.0F);
            y2 = static_cast<float>(iy2) * (1.0F / 8388608.0F);
        } else {
            const float gl_f = gain * to_left * (MASTER * ACC_OUT_SCALE);
            const float gr_f = gain * to_right * (MASTER * ACC_OUT_SCALE);

            for (uint32_t k = 0; k < fast_n; k++) {
                uint32_t at = static_cast<uint32_t>(pos_fp >> 32);
                int32_t frac15 = static_cast<int32_t>(static_cast<uint32_t>(pos_fp) >> 17);
                int32_t a, b;

                if (cached_pcm != nullptr) {
                    a = cached_pcm[at];
                    b = cached_pcm[at + 1];
                } else {
                    decode_sample(at, a, b);
                }
                float x = static_cast<float>(a + (((b - a) * frac15) >> 15)) * (1.0F / 32768.0F);

                switch (phase) {
                case PHASE_ATTACK:
                    level -= attack;
                    if (level <= 0.0F) {
                        level = 0.0F;
                        phase = PHASE_DECAY1;
                    }
                    break;
                case PHASE_DECAY1:
                    level += decay1;
                    if (level >= decay_level) {
                        phase = PHASE_DECAY2;
                    }
                    break;
                case PHASE_DECAY2:
                    level += decay2;
                    break;
                default:
                    level += release;
                    break;
                }
                if (level >= LEVELS - 1 && phase != PHASE_ATTACK) {
                    v.on = false;
                    break;
                }
                int fphase = filter_phase > PHASE_RELEASE ? PHASE_RELEASE : filter_phase;
                float target = static_cast<float>(v.cutoffs[fphase + 1]);
                float rate = static_cast<float>(v.filter_rates[fphase]);

                if (cutoff < target) {
                    cutoff = cutoff + rate < target ? cutoff + rate : target;
                } else if (cutoff > target) {
                    cutoff = cutoff - rate > target ? cutoff - rate : target;
                }
                if (cutoff == target && fphase < PHASE_DECAY2) {
                    filter_phase++;
                }
                int cat = static_cast<int>(cutoff);

                if (cat != filter_at) {
                    float f = static_cast<float>(filter_f(cat));

                    fg = f * f;
                    fb1 = 2.0F - f * damping - fg;
                    fb2 = 1.0F - f * damping;
                    filter_at = cat;
                }
                float y = fg * x + fb1 * y1 - fb2 * y2;

                y = y > 1.0F ? 1.0F : y < -1.0F ? -1.0F : y;
                y2 = y1;
                y1 = y;
                float out = y * envelope_gain(level);

                left[k] += static_cast<int32_t>(out * gl_f);
                right[k] += static_cast<int32_t>(out * gr_f);
                pos_fp += adv_fp;
            }
        }
        v.position = static_cast<double>(pos_fp) * (1.0 / 4294967296.0);
        v.level = level;
        v.phase = phase;
        v.decoded = decoded;
        v.value = value;
        v.quant = quant;
        v.previous = previous;
        v.cutoff = cutoff;
        v.filter_y1 = y1;
        v.filter_y2 = y2;
        v.filter_gain = fg;
        v.filter_b1 = fb1;
        v.filter_b2 = fb2;
        v.filter_phase = filter_phase;
        v.filter_at = filter_at;
    }
    if (cached_pcm != nullptr && v.decoded > 0) {
        v.decoded = 0;
        v.value = 0;
        v.quant = ADPCM_LEAST;
        v.previous = 0;
        v.loop_saved = false;
    }
    for (uint32_t k = fast_n; k < count && v.on; k++) {
        float fl = 0.0F, fr = 0.0F;

        voice_frame(v, fl, fr, cached_pcm);
        left[k] += static_cast<int32_t>(fl * (MASTER * ACC_OUT_SCALE));
        right[k] += static_cast<int32_t>(fr * (MASTER * ACC_OUT_SCALE));
    }
}

void Sound::stream_block(Stream &s, int32_t *__restrict left, int32_t *__restrict right,
                         uint32_t count)
{
    uint32_t k = 0;

    if (s.lead >= 1.0) {
        uint32_t skip = static_cast<uint32_t>(s.lead);

        if (skip >= count) {
            s.lead -= count;
            return;
        }
        s.lead -= skip;
        k = skip;
    }
    const uint32_t right_channel = s.channels > 1 ? 1 : 0;
    const int32_t scale_q = clamp_gain_q15(s.gain * (MASTER * GAIN_SCALE));
    const bool mono_stereo = mono_ && right_channel != 0;
    uint32_t pos_fp = static_cast<uint32_t>(s.position * 16777216.0);
    const uint32_t step_fp = static_cast<uint32_t>(s.rate * RATE_PER * 16777216.0 + 0.5);
    int32_t cur0 = s.current[0], cur1 = s.current[right_channel];
    int32_t fol0 = s.following[0], fol1 = s.following[right_channel];
    const uint32_t limit = s.loops ? s.loop_end : s.samples;
    const int16_t *blk0 = s.block[0];
    const int16_t *blk1 = s.block[right_channel];
    uint32_t s_next = s.next;
    uint32_t blk_at = s.block_at;
    uint32_t blk_end = (blk_at != ~0U && s_next >= blk_at && s_next < limit)
                           ? (blk_at + ADX_CODES < limit ? blk_at + ADX_CODES : limit)
                           : 0U;

    for (; k < count; k++) {
        int32_t frac15 = static_cast<int32_t>((pos_fp >> 9) & 0x7fffU);
        int32_t ls = cur0 + (((fol0 - cur0) * frac15) >> 15);
        int32_t rs = cur1 + (((fol1 - cur1) * frac15) >> 15);

        if (mono_stereo) {
            int32_t m = ((ls + rs) * scale_q) >> ACC_SHIFT;

            left[k] += m;
            right[k] += m;
        } else {
            left[k] += (ls * scale_q) >> ACC_SHIFT;
            right[k] += (rs * scale_q) >> ACC_SHIFT;
        }
        pos_fp += step_fp;
        while (pos_fp >= (1U << 24)) {
            pos_fp -= (1U << 24);
            cur0 = fol0;
            cur1 = fol1;
            if (s.ending) {
                s.current[0] = static_cast<int16_t>(cur0);
                s.current[1] = static_cast<int16_t>(cur1);
                s.next = s_next;
                s.playing = false;
                s.position = static_cast<double>(pos_fp) * (1.0 / 16777216.0);
                return;
            }
            if (s_next < blk_end) {
                uint32_t bi = s_next - blk_at;
                fol0 = blk0[bi];
                fol1 = blk1[bi];
                s_next++;
            } else {
                s.current[0] = static_cast<int16_t>(cur0);
                s.current[1] = static_cast<int16_t>(cur1);
                s.next = s_next;
                s.ending = !stream_take(s, s.following);
                if (s.ending) {
                    s.following[0] = s.current[0];
                    s.following[1] = s.current[1];
                }
                fol0 = s.following[0];
                fol1 = s.following[right_channel];
                s_next = s.next;
                blk_at = s.block_at;
                blk_end = (blk_at != ~0U && s_next >= blk_at && s_next < limit)
                              ? (blk_at + ADX_CODES < limit ? blk_at + ADX_CODES : limit)
                              : 0U;
            }
        }
    }
    s.current[0] = static_cast<int16_t>(cur0);
    s.current[1] = static_cast<int16_t>(cur1);
    s.following[0] = static_cast<int16_t>(fol0);
    s.following[1] = static_cast<int16_t>(fol1);
    s.next = s_next;
    s.position = static_cast<double>(pos_fp) * (1.0 / 16777216.0);
}

/* whether a sequence of port fires anything the frame after one whose tick
 * is tick: a held note's end, or its next event */
static bool fires(const Sequence &q, double tick)
{
    for (uint32_t i = 0; i < q.holding; i++) {
        if (tick >= q.held[i].off) {
            return true;
        }
    }
    return q.playing && tick >= q.next;
}

/* render where the effects are bypassed, so no voice feeds the DSP frame by
 * frame: the sequences move a frame at a time as before, and between two
 * frames where one fires, which they foresee by the same additions their
 * ticks will take, each voice mixes its run of frames at once. the voices
 * add into each frame in the same order, so the mix is render's own */
void Sound::render_blocks(int16_t *out, uint32_t frames)
{
    constexpr uint32_t BLOCK = 256;
    int32_t left[BLOCK], right[BLOCK];
    uint32_t f = 0;

    while (f < frames) {
        /* frame f's sequence events, as render takes them */
        for (uint32_t port = 0; port < PORTS; port++) {
            if (sequences_[port].playing || sequences_[port].holding) {
                sequence_frame(port);
            }
        }
        /* the frames after f up to the next that fires */
        uint32_t n = 1;
        uint32_t most = frames - f < BLOCK ? frames - f : BLOCK;

        for (uint32_t port = 0; port < PORTS && most > 1; port++) {
            const Sequence &q = sequences_[port];

            if (!(q.playing || q.holding)) {
                continue;
            }
            const double inv = q.frames > 0 ? 1.0 / q.frames : 0.0;
            double tick = q.tick;
            uint32_t quiet = 1;

            while (quiet < most && !fires(q, tick)) {
                tick += inv;
                quiet++;
            }
            most = quiet;
        }
        n = most;
        if (n > 1) {
            for (uint32_t port = 0; port < PORTS; port++) {
                Sequence &q = sequences_[port];

                if ((q.playing || q.holding) && q.frames > 0) {
                    q.tick += static_cast<double>(n - 1) / q.frames;
                }
            }
        }
        memset(left, 0, n * sizeof left[0]);
        memset(right, 0, n * sizeof right[0]);
        pcm_cache_frame_++;
        for (uint32_t i = 0; i < active_voice_count_;) {
            Voice &v = voices_[active_voices_[i]];
            bool hw_handled = false;

            if (voices_external_) {
                const double hz = v.step * RATE;
                const bool lfo_ok =
                    (v.pitch_depth == 0.0 && v.level_depth == 0.0) ||
                    (v.lfo_step * RATE <= 12.0 &&
                     (v.pitch_depth == 0.0 || v.pitch_wave < 3) &&
                     (v.level_depth == 0.0 || v.level_wave < 3));
                const bool hw_ok =
                    lfo_ok &&
                    (v.format == FORMAT_ADPCM || v.format == FORMAT_PCM16 ||
                     v.format == FORMAT_PCM8) &&
                    hz >= 100.0 && hz <= 192000.0 &&
                    (v.loops ? (v.loop_end > v.loop_start && (v.loop_end - v.loop_start) >= 32U)
                             : (v.loop_end >= 64U));

                if (v.hw_slot >= 0) {
                    if (hw_ok && v.hw_pcm != nullptr) {
                        advance_hw_voice(v, n);
                        hw_handled = true;
                    } else {
                        hw_release_voice(v);
                    }
                } else if (hw_ok && (v.phase != PHASE_ATTACK || v.attack >= LEVELS - 1)) {
                    const int16_t *pcm = pcm_cache_get(v);

                    if (pcm != nullptr && hw_claim_slot(v, pcm) >= 0) {
                        advance_hw_voice(v, n);
                        hw_handled = true;
                    }
                }
            }
            if (!hw_handled) {
                voice_block(v, left, right, n);
                sa3ds_mix_voices += n;
            }
            if (v.on) {
                i++;
            } else {
                hw_release_voice(v);
                active_voice_count_--;
                memmove(active_voices_ + i, active_voices_ + i + 1,
                        active_voice_count_ - i);
            }
        }
        for (Stream &s : streams_) {
            if (s.playing && !streams_external_) {
                stream_block(s, left, right, n);
            }
        }
        for (uint32_t k = 0; k < n; k++) {
            uint32_t lo = static_cast<uint16_t>(clamp16(left[k] >> OUT_SHIFT));
            uint32_t hi = static_cast<uint16_t>(clamp16(right[k] >> OUT_SHIFT));
            uint32_t pair = lo | (hi << 16);

            memcpy(out + 2 * (f + k), &pair, sizeof pair);
        }
        sa3ds_mix_frames += n;
        f += n;
    }
}
#endif

#ifdef SA_3DS
Sound::StreamHwInfo Sound::stream_hw_info(uint32_t index) const
{
    StreamHwInfo info;

    if (index >= STREAMS) {
        return info;
    }
    const Stream &s = streams_[index];

    info.playing = s.playing;
    info.ending = s.ending;
    info.mono = mono_;
    info.rate = s.rate;
    info.channels = s.channels;
    info.serial = stream_serial_[index];
    info.gain = s.gain;
    return info;
}

uint32_t Sound::stream_pull(uint32_t index, int16_t *out, uint32_t frames)
{
    if (index >= STREAMS || out == nullptr || frames == 0) {
        return 0;
    }
    Stream &s = streams_[index];

    if (!s.playing || s.channels == 0 || s.channels > STREAM_CHANNELS) {
        return 0;
    }
    uint32_t written = 0;

    if (s.lead >= 1.0 && s.rate > 0) {
        double out_rate = rate() > 0.0 ? rate() : 44100.0;
        uint32_t lead_samples = static_cast<uint32_t>(s.lead * (static_cast<double>(s.rate) / out_rate));
        uint32_t zeros = lead_samples < frames ? lead_samples : frames;

        if (zeros > 0) {
            memset(out, 0, zeros * s.channels * sizeof(int16_t));
            written += zeros;
            s.lead -= static_cast<double>(zeros) * (out_rate / static_cast<double>(s.rate));
            if (s.lead < 0.0) {
                s.lead = 0.0;
            }
        } else {
            s.lead = 0.0;
        }
    }
    while (written < frames) {
        if (s.loops && s.next >= s.loop_end) {
            s.next = s.loop_start;
            s.block_at = ~0U;
        }
        if (!s.loops && s.next >= s.samples) {
            s.playing = false;
            s.ending = true;
            stream_close(s);
            break;
        }
        if (s.block_at == ~0U || s.next < s.block_at ||
            s.next >= s.block_at + ADX_CODES) {
            if (!stream_decode(s)) {
                s.playing = false;
                s.ending = true;
                stream_close(s);
                break;
            }
        }
        const uint32_t in_blk = s.next - s.block_at;
        const uint32_t blk_rem = ADX_CODES - in_blk;
        const uint32_t end_at = s.loops ? s.loop_end : s.samples;
        const uint32_t end_rem = end_at - s.next;
        uint32_t chunk = frames - written;

        if (blk_rem < chunk) {
            chunk = blk_rem;
        }
        if (end_rem < chunk) {
            chunk = end_rem;
        }
        if (s.channels == 2) {
            const int16_t *__restrict b0 = s.block[0] + in_blk;
            const int16_t *__restrict b1 = s.block[1] + in_blk;
            int16_t *__restrict dst = out + written * 2;

            if (mono_) {
                for (uint32_t k = 0; k < chunk; k++) {
                    int16_t m = static_cast<int16_t>(
                        clamp16(static_cast<int32_t>(b0[k]) + static_cast<int32_t>(b1[k])));
                    dst[k * 2] = m;
                    dst[k * 2 + 1] = m;
                }
            } else {
                for (uint32_t k = 0; k < chunk; k++) {
                    dst[k * 2] = b0[k];
                    dst[k * 2 + 1] = b1[k];
                }
            }
        } else {
            memcpy(out + written, s.block[0] + in_blk, chunk * sizeof(int16_t));
        }
        s.next += chunk;
        written += chunk;
    }
    return written;
}
#endif

void Sound::render(int16_t *out, uint32_t frames)
{
    drain();
#ifdef SA_3DS
    if (effects_bypassed_) {
        render_blocks(out, frames);
        return;
    }
#endif
    for (uint32_t f = 0; f < frames; f++) {
        float left = 0, right = 0;

        for (uint32_t port = 0; port < PORTS; port++) {
            if (sequences_[port].playing || sequences_[port].holding) {
                sequence_frame(port);
            }
        }
        for (uint32_t i = 0; i < active_voice_count_;) {
            Voice &v = voices_[active_voices_[i]];

            voice_frame(v, left, right);
#ifdef SA_3DS
            sa3ds_mix_voices++;
#endif
            if (v.on) {
                i++;
            } else {
                active_voice_count_--;
                memmove(active_voices_ + i, active_voices_ + i + 1,
                        active_voice_count_ - i);
            }
        }
        for (Stream &s : streams_) {
            if (s.playing
#ifdef SA_3DS
                && !streams_external_
#endif
            ) {
                stream_frame(s, left, right);
            }
        }
#ifdef SA_3DS
        sa3ds_mix_frames++;
        sa3ds_mix_steps += dsp_.running() && !effects_bypassed_ ? dsp_.used() : 0;
#endif
        if (dsp_.running() && !effects_bypassed_) {
            int32_t fx[FX_OUTPUTS];

            dsp_.run(fx);
            for (uint32_t i = 0; i < FX_OUTPUTS; i++) {
                left += fx[i] / 32768.0F * fx_left_[i];
                right += fx[i] / 32768.0F * fx_right_[i];
            }
        }
        out[2 * f] = static_cast<int16_t>(
            clamp16(static_cast<int32_t>(left * MASTER * 32768.0F)));
        out[2 * f + 1] = static_cast<int16_t>(
            clamp16(static_cast<int32_t>(right * MASTER * 32768.0F)));
    }
}

} // namespace pc

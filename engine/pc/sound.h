/* the PC backend's sound. the sound library's banks and midi play as its
 * driver plays them on the AICA and its DSP. ADX streams mix with them on
 * the host. the game's thread queues what it asks for. one other thread
 * carries out the queue, then renders. it is the audio device's thread or
 * the caller of sa_pc_audio_render. the game's thread never waits for the
 * render: a full queue refuses. what it refuses is lost, and the queue then
 * refuses all until the render has carried out what it holds and silenced
 * what plays */
#ifndef PC_SOUND_H
#define PC_SOUND_H
#include <stdint.h>

#include <atomic>

#include "dsp.h"
#include "sa_engine.h"
#include "sa_pc.h"

namespace pc {

constexpr uint32_t SOUND_MEMORY = 2U << 20; /* the AICA's sound memory */
constexpr uint32_t VOICES = 64;
constexpr uint32_t PORTS = 8;
constexpr uint32_t CHANNELS = 16;
constexpr uint32_t BANKS = 128;
constexpr uint32_t STREAMS = 2;
/* the DSP's outputs */
constexpr uint32_t FX_OUTPUTS = 16;
#ifdef SA_3DS
/* the 3DS's ring carries banks alone, at most the sound memory's size twice:
 * a stream reads its file from the SD card as it plays, through a window of
 * STREAM_WINDOW bytes (Sound::stream_file) */
constexpr uint32_t SOUND_BYTES = 3U << 20;
constexpr uint32_t STREAM_BYTES = 32U << 20;
constexpr uint32_t STREAM_WINDOW = 64U << 10;
#else
/* the byte ring's size. the ring carries banks and streams to the render.
 * in any two vsyncs, the game gives at most a stage's banks, two music
 * files and two voices. the banks fit sound memory. the disc's longest
 * music file is 16.7 MB, and its longest voice 0.5 MB. a bank or stream
 * that would pass the ring's end starts at its start, which can leave as
 * many bytes unused. so the ring holds all the game gives between renders
 * no more than two vsyncs apart. it holds a lone stream of STREAM_BYTES
 * wherever the last one ended */
constexpr uint32_t SOUND_BYTES = 64U << 20;
/* the most a stream's file holds: over eight minutes of stereo ADX at
 * 44.1 kHz */
constexpr uint32_t STREAM_BYTES = 24U << 20;
#endif
/* a stream's channels at the most, and the samples an ADX block gives each */
constexpr uint32_t STREAM_CHANNELS = 2;
constexpr uint32_t ADX_CODES = 32;
/* the notes a sequence holds at once. a note past them isn't played */
constexpr uint32_t HELD = 32;
/* a filter's levels, FLV0 to FLV4 */
constexpr uint32_t FILTER_LEVELS = 5;

/* one layer of a note, played as the AICA plays a channel */
struct Voice {
    bool on;
    bool released;
    uint8_t port, channel, key, velocity;
    uint64_t age;
    /* its split's sample: where it starts in sound memory, its format and
     * its loop, in samples */
    uint32_t start, format, loop_start, loop_end;
    bool loops;
    double position; /* in samples, from the start */
    double step; /* samples a frame */
    int base, fine; /* the split's own note and its cents */
    int bend_range;
    /* the ADPCM decoder: how many samples it has decoded, the last two, and
     * its step. loop_value and loop_quant keep the last and the step from
     * the loop's start */
    uint32_t decoded;
    int32_t value, quant, previous;
    int32_t loop_value, loop_quant;
    bool loop_saved;
    /* the envelope. its level is an attenuation from 0, the loudest, to
     * 1023, in steps of 3/32 dB. its rates are levels a frame */
    int phase;
    double level;
    double attack, decay1, decay2, release;
    double decay_level;
    /* the split's levels: total level and direct send, and its send to
     * one of the DSP's inputs */
    int total_level, direct, send_level;
    uint32_t input;
    uint32_t levels; /* the bank's table of levels in sound memory, or 0 */
    float gain; /* from total level, velocity, volume, expression and port */
    float direct_left, direct_right, send;
    /* the LFO: its place in its period, its move a frame, and its waves and
     * depths. its pitch depth is in cents, and its level depth in dB */
    double lfo, lfo_step;
    int pitch_wave, level_wave;
    double pitch_depth, level_depth;
    uint32_t noise;
    double noise_value;
    uint32_t noise_step; /* the period's 256th that drew noise_value, or ~0 */
    /* the filter: its levels FLV0 to FLV4, and its envelope's level, phase
     * and rates a frame. each rate is for the move to one level past FLV0 */
    bool filtered;
    double cutoffs[FILTER_LEVELS];
    double cutoff;
    int filter_phase;
    double filter_rates[FILTER_LEVELS - 1];
    double damping;
    int filter_at; /* the cutoff the coefficients are for, or -1 */
    double filter_gain, filter_b1, filter_b2;
    double filter_y1, filter_y2;
#ifdef SA_3DS
    /* Hardware NDSP voice slot (0..20 -> NDSP ch 3..23), or -1 if software. */
    int8_t hw_slot = -1;
    const int16_t *hw_pcm = nullptr;
    uint32_t hw_start_pos = 0;
#endif
};

/* a midi channel. its pan and its bend start centred */
struct Channel {
    uint8_t bank = 0, program = 0, volume = 100, pan = 64, expression = 127;
    uint16_t bend = 0x2000;
};

/* a port playing a sequence: its events in sound memory, and its clock and
 * next event in ticks. it holds notes until their gates end */
struct Sequence {
    bool playing;
    uint32_t at, end;
    double tick, next;
    double frames; /* a tick's length in frames, by the tempo */
    struct Held {
        uint8_t channel, key;
        double off;
    } held[HELD];
    uint32_t holding;
};

/* an ADX stream: its file's bytes and where its decoder stands */
struct Stream {
    uint8_t *data;
    uint32_t bytes;
#ifdef SA_3DS
    /* the file the stream reads, a FILE, and where data's window of it
     * starts and how much it holds */
    void *file;
    uint32_t base; /* where the stream's ADX file starts in file */
    uint32_t window_at, window_bytes;
    uint32_t room; /* data's bytes, STREAM_WINDOW or more */
#endif
    bool playing;
    bool ending; /* the file has run out: following repeats current */
    uint32_t channels, rate, samples, offset;
    int16_t k0, k1;
    bool loops;
    uint32_t loop_start, loop_end;
    uint32_t next; /* each channel's next sample to take */
    /* each channel's last two samples decoded, the newer first, and as they
     * stood entering the loop's block */
    int32_t history[STREAM_CHANNELS][2];
    int32_t loop_history[STREAM_CHANNELS][2];
    bool loop_saved;
    int16_t block[STREAM_CHANNELS][ADX_CODES];
    uint32_t block_at; /* the sample block[] begins at, or ~0 */
    double position; /* past current, in the file's samples */
    /* the samples around position */
    int16_t current[STREAM_CHANNELS], following[STREAM_CHANNELS];
    float gain;
    double lead; /* the frames it waits before it's heard */
};

/* a DSP output's level and pan from the fx outputs bank. level_moved is
 * the game's move of that level */
struct FxOutput {
    int level, pan;
    int level_moved;
};

/* what the queue carries */
struct Entry {
    uint32_t what; /* ENTRY_* */
    sa_audio_command command;
    sa_audio_bank bank; /* its bytes lie in the byte ring, not at data */
    uint32_t stream;
    uint64_t at, end; /* its bytes in the ring, unwrapped. end is 0 for none */
    void *file; /* a stream's open file, under SA_3DS, or null */
    uint32_t file_base, file_bytes;
};

class Sound {
public:
    bool create();
    void destroy();
    /* the game's thread */
    sa_result submit(const sa_audio_command *commands, uint32_t count);
    sa_result load(const sa_audio_bank &bank);
    sa_result stream(uint32_t index, const void *data, uint32_t bytes);
#ifdef SA_3DS
    /* play stream from an ADX file of bytes at base in file, a FILE, which
     * the render reads as it plays and closes as the stream ends. the call
     * takes the file, whatever it returns */
    sa_result stream_file(uint32_t index, void *file, uint32_t base,
                          uint32_t bytes);
#endif
    /* the render's thread: carry out the queue, then render frames of two
     * int16_t */
    void render(int16_t *out, uint32_t frames);
    /* any thread */
    sa_pc_sound_stats stats() const;
    /* bypass the DSP's effects, or take them again: a host that can't mix
     * them in time leaves them out rather than let the sound break up. the
     * voices' sends to the DSP go nowhere meanwhile */
    void bypass_effects(bool bypass) { effects_bypassed_ = bypass; }
    /* mix at hz rather than SA_PC_SOUND_RATE, before the first note: the
     * effects, which the AICA runs at its own rate, should stay bypassed */
    void set_rate(double hz);
    double rate() const;
    bool effects_bypassed() const { return effects_bypassed_; }
#ifdef SA_3DS
    static constexpr uint32_t HW_VOICES = 21; /* NDSP channels 3..23 */
    void set_streams_external(bool on) { streams_external_ = on; }
    bool streams_external() const { return streams_external_; }
    void set_voices_external(bool on) { voices_external_ = on; }
    bool voices_external() const { return voices_external_; }
    void set_pcm_allocator(void *(*alloc_fn)(size_t), void (*free_fn)(void *),
                           void (*flush_fn)(const void *, size_t))
    {
        pcm_alloc_ = alloc_fn;
        pcm_free_ = free_fn;
        pcm_flush_ = flush_fn;
    }
    struct StreamHwInfo {
        bool playing = false;
        bool ending = false;
        bool mono = false;
        uint32_t rate = 0;
        uint32_t channels = 0;
        uint32_t serial = 0;
        float gain = 0.0F;
    };
    StreamHwInfo stream_hw_info(uint32_t index) const;
    uint32_t stream_pull(uint32_t index, int16_t *out, uint32_t frames);
    struct VoiceHwInfo {
        bool active = false;
        bool loops = false;
        bool filtered = false;
        uint64_t age = 0;
        const int16_t *pcm = nullptr;
        uint32_t start_pos = 0;
        uint32_t loop_start = 0;
        uint32_t loop_end = 0;
        float rate = 0.0F;
        float left = 0.0F;
        float right = 0.0F;
        int filter_at = -1;
        float fg = 1.0F;
        float fb1 = 0.0F;
        float fb2 = 0.0F;
    };
    void hw_voice_snapshot(VoiceHwInfo out[HW_VOICES]) const;
    void drain_deferred_pcm_frees();
#endif

private:
    bool push(const Entry &entry, const void *data, uint32_t bytes);
    void lose(const sa_audio_bank *bank, uint32_t count);
    void drain();
    void silence();
    void midi(uint32_t port, uint32_t message);
    void sequence_start(uint32_t port, uint32_t bank, uint32_t number);
    void sequence_stop(uint32_t port);
    void sequence_frame(uint32_t port);
    void sequence_event(uint32_t port, Sequence &sequence);
    void note_on(uint32_t port, uint32_t channel, uint32_t key,
                 uint32_t velocity);
    void note_off(uint32_t port, uint32_t channel, uint32_t key);
    Voice *take_voice();
    void tune(Voice &voice) const;
    void gains(Voice &voice) const;
    int added_level(const Voice &voice, int x) const;
    void start_stream(uint32_t index, const uint8_t *data, uint32_t bytes);
    int32_t sample(Voice &voice, uint32_t at);
    int32_t loop_first(Voice &voice);
    void voice_frame(Voice &voice, float &left, float &right,
                     const int16_t *cached_pcm = nullptr);
#ifdef SA_3DS
    static constexpr uint32_t PCM_CACHE_SLOTS = 32;
    /* AICA split loop_end is a 16-bit register (<= 65535), so 65536 covers
     * 100% of all possible SA1 soundbank voices. */
    static constexpr uint32_t PCM_CACHE_MAX_SAMPLES = 65536;
    static constexpr uint32_t PCM_CACHE_MAX_BYTES = 458752;
    struct PcmCacheEntry {
        uint32_t start = 0;
        uint32_t format = 0;
        uint32_t loop_start = 0;
        uint32_t loop_end = 0;
        uint32_t byte_len = 0;
        uint32_t pcm_bytes = 0;
        uint32_t used = 0;
        uint32_t used_frame = 0;
        int16_t *pcm = nullptr;
    };
    PcmCacheEntry pcm_cache_[PCM_CACHE_SLOTS] = {};
    uint32_t pcm_cache_bytes_ = 0;
    uint32_t pcm_cache_clock_ = 0;
    uint32_t pcm_cache_frame_ = 0;
    void *(*pcm_alloc_)(size_t) = nullptr;
    void (*pcm_free_)(void *) = nullptr;
    void (*pcm_flush_)(const void *, size_t) = nullptr;
    void *deferred_pcm_frees_[64] = {};
    uint32_t deferred_pcm_free_count_ = 0;
    bool pcm_is_hw_pinned(const int16_t *pcm) const;
    void pcm_release_ptr(int16_t *pcm, bool defer);
    void hw_detach_pcm(const int16_t *pcm);
    void hw_release_voice(Voice &v);
    int8_t hw_claim_slot(Voice &v, const int16_t *pcm);
    void advance_hw_voice(Voice &v, uint32_t count);
    const int16_t *pcm_cache_get(const Voice &v);
    void pcm_cache_invalidate(uint32_t addr, uint32_t bytes);
    void pcm_cache_clear(bool defer = false);
    void voice_block(Voice &voice, int32_t *__restrict left, int32_t *__restrict right,
                     uint32_t count);
    void voice_block_run(Voice &voice, int32_t *__restrict left, int32_t *__restrict right,
                         uint32_t count, double pitch_mul, float gain_mul);
    void stream_block(Stream &stream, int32_t *__restrict left, int32_t *__restrict right,
                      uint32_t count);
    void render_blocks(int16_t *out, uint32_t frames);
#endif
    void stream_frame(Stream &stream, float &left, float &right);
    bool stream_take(Stream &stream, int16_t *out);
    bool stream_decode(Stream &stream);
    /* the stream's bytes at at, n of them, or null past its file */
    const uint8_t *stream_at(Stream &stream, uint32_t at, uint32_t n);
    void stream_close(Stream &stream);
    void lfo_frame(Voice &voice, double &pitch, double &gain);
    float filter_frame(Voice &voice, float x);
    void fx_program(uint32_t program, uint32_t output_set);
    void fx_output_gains(uint32_t output);
    void qsound_place(uint32_t channel, uint32_t place);

    uint8_t *memory_ = nullptr;
    uint8_t *bytes_ = nullptr;
    Entry *queue_ = nullptr;
    /* submit and push move the tails, and drain moves the heads */
    std::atomic<uint32_t> head_{0}, tail_{0};
    std::atomic<uint64_t> bytes_head_{0};
    uint64_t bytes_tail_ = 0;
    struct Place {
        uint32_t address, bytes;
    };
    Place programs_[BANKS] = {};
    Place sequence_banks_[BANKS] = {};
    Sequence sequences_[PORTS] = {};
    float port_gain_[PORTS] = {}; /* 1 from create() */
    Voice voices_[VOICES] = {};
    /* Indices of on voices, in original slot order. Only the render thread
     * changes them: note_on inserts, voice_frame retires, silence clears. */
    uint8_t active_voices_[VOICES] = {};
    uint32_t active_voice_count_ = 0;
#ifdef SA_3DS
    bool streams_external_ = false;
    bool voices_external_ = false;
    uint32_t stream_serial_[STREAMS] = {};
    int8_t hw_slots_[HW_VOICES] = {
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
    };
#endif
    void activate_voice(Voice &voice);
    Channel channels_[PORTS][CHANNELS] = {};
    Stream streams_[STREAMS] = {};
    /* the DSP, the fx programs and outputs banks, and each output's level,
     * pan and gain each side */
    Dsp dsp_;
    bool effects_bypassed_ = false;
    Place fx_programs_ = {}, fx_outputs_ = {};
    uint32_t driver_bytes_ = 0; /* the driver's size, at address 0 */
    FxOutput fx_[FX_OUTPUTS] = {};
    float fx_left_[FX_OUTPUTS] = {}, fx_right_[FX_OUTPUTS] = {};
    uint64_t age_ = 0;
    bool mono_ = false; /* from SA_AUDIO_SPACE: each pan plays centred */
    int32_t wait_[STREAMS] = {}; /* each stream's next lead, in ms */
    /* the refusals the render has yet to silence, and the program and
     * sequence banks whose loads they refused, a bit each */
    std::atomic<uint32_t> lost_{0};
    std::atomic<uint64_t> lost_banks_[2][BANKS / 64] = {};
    std::atomic<uint32_t> refused_{0}, most_queued_{0};
    std::atomic<uint32_t> most_voices_{0}, unplayed_{0};
};

} // namespace pc
#endif

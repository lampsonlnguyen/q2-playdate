/* playdate->sound for native games: samples, sample players, file players
 * (PCM and ADPCM .pda/.wav, and MP3 through minimp3), synths with the basic
 * waveforms and an ADSR envelope, channels, and game-supplied callback
 * sources. Sequences, instruments, effects and modulators are accepted as
 * silent objects.
 *
 * Mixing happens on the game thread: runtime.c pulls frames from
 * native_sound_mix each display frame, and finish/loop callbacks the mix
 * raised are delivered before the next update. */
#define _GNU_SOURCE

#include "native_api.h"
#include "native_table.h"
#include "sound.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_SIMD
#include "minimp3.h"

enum { KIND_SOURCE = 20, KIND_SAMPLE, KIND_CHANNEL, KIND_SILENT };
enum { SRC_SAMPLEPLAYER, SRC_FILEPLAYER, SRC_SYNTH, SRC_CALLBACK };
enum { OUT_RATE = 48000, PD_RATE = 44100 };
/* SoundFormat */
enum { FMT_8MONO, FMT_8STEREO, FMT_16MONO, FMT_16STEREO, FMT_ADPCM_MONO, FMT_ADPCM_STEREO };
/* SoundWaveform */
enum { WAVE_SQUARE, WAVE_TRIANGLE, WAVE_SINE, WAVE_NOISE, WAVE_SAWTOOTH };

typedef struct {
    int16_t *pcm;           /* interleaved, `channels` per frame */
    uint32_t frames;
    int channels, rate;
    uint32_t data;          /* guest copy for getData, made on demand */
    int format;             /* as loaded, for getData */
    uint32_t handle;
} Sample;

/* A decoder for file players: MP3 frames or a decoded/decodable PCM image. */
typedef struct SoundStream {
    int mp3;
    uint8_t *file;
    size_t size, at;
    mp3dec_t dec;
    int16_t frame[MINIMP3_MAX_SAMPLES_PER_FRAME];
    int frame_len, frame_pos;   /* in frames */
    Sample *pcm;                /* non-MP3: fully decoded */
    uint32_t pcm_pos;
    int channels, rate;
    uint32_t total;             /* frames, 0 unknown */
} Stream;

typedef struct {
    int type;
    uint32_t handle;
    float left, right;
    uint32_t channel;
    int playing, paused;
    uint32_t finish_cb, finish_ud, loop_cb, loop_ud;
    int finished_pending, loop_pending;
    /* players */
    Sample *sample;
    double pos;             /* frames into the sample */
    float rate;
    int repeat;             /* remaining plays, 0 = endless */
    int range_start, range_end;
    /* file player */
    Stream stream;
    float fade_from_l, fade_from_r, fade_to_l, fade_to_r;
    uint32_t fade_len, fade_at, fade_cb, fade_ud;
    double frac;            /* resampling phase */
    int16_t last[2], next[2];
    /* synth */
    int wave;
    float freq, velocity, transpose;
    double phase;
    float attack, decay, sustain, release;
    int env_stage;          /* 0 off, 1 attack, 2 decay, 3 sustain, 4 release */
    float env, env_release_from;
    double env_t;
    int64_t note_left;      /* output frames until noteOff, -1 = held */
    uint64_t note_when;     /* start time (44.1 kHz samples), 0 = now */
    uint32_t noise;
    float noise_value;
    Sample *synth_sample;
    /* callback source */
    uint32_t fn, context;
    int stereo;
} Source;

typedef struct {
    uint32_t handle;
    float volume, pan;
    uint32_t *sources;
    int count, capacity;
} Channel;

static struct {
    Channel *channels[32];
    int channel_count;
    uint32_t default_channel;
    uint64_t time;          /* 44.1 kHz samples since start */
    double time_frac;
    uint32_t cb_left, cb_right;   /* guest buffers for callback sources */
    uint32_t error;
    int active;
} A;

/* ---- decoding ---------------------------------------------------------- */
static uint8_t *read_all(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *data = n > 0 && n < (64 << 20) ? malloc((size_t)n) : NULL;
    if (data && fread(data, 1, (size_t)n, f) != (size_t)n) {
        free(data);
        data = NULL;
    }
    fclose(f);
    *size = data ? (size_t)n : 0;
    return data;
}

/* Resolve a game audio path: as given, then with .pda / .wav / .mp3. */
static uint8_t *load_audio(const char *path, size_t *size, char *found, size_t found_size)
{
    static const char *exts[] = {"", ".pda", ".wav", ".mp3"};
    char name[512];
    snprintf(name, sizeof name, "%s", path ? path : "");
    char *dot = strrchr(name, '.'), *slash = strrchr(name, '/');
    if (dot && (!slash || dot > slash) && (!strcmp(dot, ".wav") || !strcmp(dot, ".aif") || !strcmp(dot, ".aiff")))
        *dot = '\0';
    for (int i = 0; i < 4; i++) {
        char full[1200];
        if (image_resolve_path(name, exts[i], full, sizeof full) != 0)
            continue;
        uint8_t *data = read_all(full, size);
        if (data) {
            snprintf(found, found_size, "%s", full);
            return data;
        }
    }
    return NULL;
}

static const int ima_steps[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66,
    73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408,
    449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878,
    2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845,
    8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086,
    29794, 32767};
static const int ima_index[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};

static int16_t ima_nibble(int nibble, int *predictor, int *index)
{
    int step = ima_steps[*index];
    int diff = step >> 3;
    if (nibble & 4) diff += step;
    if (nibble & 2) diff += step >> 1;
    if (nibble & 1) diff += step >> 2;
    *predictor += nibble & 8 ? -diff : diff;
    if (*predictor > 32767) *predictor = 32767;
    if (*predictor < -32768) *predictor = -32768;
    *index += ima_index[nibble];
    if (*index < 0) *index = 0;
    if (*index > 88) *index = 88;
    return (int16_t)*predictor;
}

/* IMA ADPCM blocks: per channel a 4-byte header (first sample, step
 * index), then 4-bit codes, low nibble first; stereo interleaves 4-byte
 * runs (8 samples) per channel. */
static int16_t *decode_adpcm(const uint8_t *data, size_t size, int channels, size_t block,
                             uint32_t *frames_out)
{
    if (block < 4u * (size_t)channels + 1)
        return NULL;
    size_t blocks = (size + block - 1) / block;
    size_t per_block = (block - 4u * (size_t)channels) * 2 / (size_t)channels + 1;
    int16_t *out = malloc(sizeof *out * per_block * blocks * (size_t)channels);
    if (!out)
        return NULL;
    size_t frames = 0;
    for (size_t b = 0; b < blocks; b++) {
        const uint8_t *p = data + b * block;
        size_t len = size - b * block < block ? size - b * block : block;
        if (len < 4u * (size_t)channels)
            break;
        int pred[2], index[2];
        for (int c = 0; c < channels; c++) {
            pred[c] = (int16_t)(p[4 * c] | p[4 * c + 1] << 8);
            index[c] = p[4 * c + 2] > 88 ? 88 : p[4 * c + 2];
            out[(frames)*channels + c] = (int16_t)pred[c];
        }
        size_t base = frames;
        frames++;
        const uint8_t *q = p + 4 * channels, *end = p + len;
        if (channels == 1) {
            for (; q < end; q++) {
                out[frames++] = ima_nibble(*q & 15, &pred[0], &index[0]);
                out[frames++] = ima_nibble(*q >> 4, &pred[0], &index[0]);
            }
        } else {
            size_t produced = 0;
            while (q + 8 <= end) {
                for (int c = 0; c < 2; c++) {
                    for (int k = 0; k < 4; k++) {
                        uint8_t byte = q[c * 4 + k];
                        size_t f = base + 1 + produced + 2u * k;
                        out[f * 2 + c] = ima_nibble(byte & 15, &pred[c], &index[c]);
                        out[(f + 1) * 2 + c] = ima_nibble(byte >> 4, &pred[c], &index[c]);
                    }
                }
                produced += 8;
                q += 8;
            }
            frames = base + 1 + produced;
        }
    }
    *frames_out = (uint32_t)frames;
    return out;
}

static Sample *sample_alloc(void)
{
    Sample *s = calloc(1, sizeof *s);
    if (s) {
        s->handle = nobj_new(KIND_SAMPLE, s);
        if (!s->handle) {
            free(s);
            return NULL;
        }
    }
    return s;
}

/* PCM bytes in a SoundFormat to int16 frames. */
static int16_t *convert_pcm(const uint8_t *data, size_t size, int format, uint32_t *frames, int *channels)
{
    *channels = format == FMT_8STEREO || format == FMT_16STEREO || format == FMT_ADPCM_STEREO ? 2 : 1;
    int bytes = format == FMT_8MONO || format == FMT_8STEREO ? 1 : 2;
    size_t count = size / (size_t)bytes / (size_t)*channels;
    int16_t *out = malloc(sizeof *out * (count ? count : 1) * (size_t)*channels);
    if (!out)
        return NULL;
    for (size_t i = 0; i < count * (size_t)*channels; i++)
        out[i] = bytes == 1 ? (int16_t)((data[i] - 128) << 8) : (int16_t)(data[2 * i] | data[2 * i + 1] << 8);
    *frames = (uint32_t)count;
    return out;
}

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static unsigned rd16(const uint8_t *p) { return p[0] | p[1] << 8; }

/* Decode a .pda or .wav image into s. Returns 0 on success. */
static int decode_file(const uint8_t *d, size_t n, Sample *s)
{
    if (n >= 16 && !memcmp(d, "Playdate AUD", 12)) {
        s->rate = (int)(d[12] | d[13] << 8 | d[14] << 16);
        s->format = d[15];
        const uint8_t *body = d + 16;
        size_t len = n - 16;
        if (s->format == FMT_ADPCM_MONO || s->format == FMT_ADPCM_STEREO) {
            if (len < 2)
                return -1;
            size_t block = rd16(body);
            s->channels = s->format == FMT_ADPCM_STEREO ? 2 : 1;
            s->pcm = decode_adpcm(body + 2, len - 2, s->channels, block, &s->frames);
        } else if (s->format <= FMT_16STEREO) {
            s->pcm = convert_pcm(body, len, s->format, &s->frames, &s->channels);
        }
        return s->pcm ? 0 : -1;
    }
    if (n >= 44 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WAVE", 4)) {
        unsigned fmt = 0, channels = 1, bits = 16, align = 0;
        for (size_t at = 12; at + 8 <= n;) {
            uint32_t len = rd32(d + at + 4);
            const uint8_t *body = d + at + 8;
            if (len > n - at - 8)
                len = (uint32_t)(n - at - 8);
            if (!memcmp(d + at, "fmt ", 4) && len >= 16) {
                fmt = rd16(body);
                channels = rd16(body + 2);
                s->rate = (int)rd32(body + 4);
                align = rd16(body + 12);
                bits = rd16(body + 14);
            } else if (!memcmp(d + at, "data", 4) && (channels == 1 || channels == 2)) {
                if (fmt == 1 && (bits == 8 || bits == 16)) {
                    s->format = (bits == 8 ? FMT_8MONO : FMT_16MONO) + (channels == 2);
                    s->pcm = convert_pcm(body, len, s->format, &s->frames, &s->channels);
                } else if (fmt == 0x11 && align) {
                    s->format = channels == 2 ? FMT_ADPCM_STEREO : FMT_ADPCM_MONO;
                    s->channels = (int)channels;
                    s->pcm = decode_adpcm(body, len, (int)channels, align, &s->frames);
                }
                return s->pcm ? 0 : -1;
            }
            at += 8 + len + (len & 1);
        }
    }
    return -1;
}

static void sample_destroy(Sample *s)
{
    if (!s)
        return;
    nobj_free(s->handle, KIND_SAMPLE);
    if (s->data)
        native_free(nat, s->data);
    free(s->pcm);
    free(s);
}

/* ---- sources and channels ---------------------------------------------- */
static Source *source_of(uint32_t handle) { return nobj_get(handle, KIND_SOURCE); }
static Channel *channel_of(uint32_t handle) { return nobj_get(handle, KIND_CHANNEL); }

static void channel_remove(Channel *ch, uint32_t source)
{
    for (int i = 0; i < ch->count; i++)
        if (ch->sources[i] == source) {
            memmove(ch->sources + i, ch->sources + i + 1, sizeof *ch->sources * (size_t)(ch->count - i - 1));
            ch->count--;
            return;
        }
}

static int channel_add(Channel *ch, Source *s)
{
    if (s->channel == ch->handle)
        return 1;
    Channel *old = s->channel ? channel_of(s->channel) : NULL;
    if (old)
        channel_remove(old, s->handle);
    if (ch->count == ch->capacity) {
        int capacity = ch->capacity ? ch->capacity * 2 : 16;
        uint32_t *grown = realloc(ch->sources, sizeof *grown * (size_t)capacity);
        if (!grown)
            return 0;
        ch->sources = grown;
        ch->capacity = capacity;
    }
    ch->sources[ch->count++] = s->handle;
    s->channel = ch->handle;
    return 1;
}

static Channel *channel_new(void)
{
    if (A.channel_count >= 32)
        return NULL;
    Channel *ch = calloc(1, sizeof *ch);
    if (!ch)
        return NULL;
    ch->volume = 1;
    ch->handle = nobj_new(KIND_CHANNEL, ch);
    if (!ch->handle) {
        free(ch);
        return NULL;
    }
    A.channels[A.channel_count++] = ch;
    return ch;
}

static Source *source_new(int type)
{
    Source *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->type = type;
    s->left = s->right = 1;
    s->rate = 1;
    s->range_end = -1;
    s->attack = 0.0f;
    s->decay = 0.1f;
    s->sustain = 1.0f;
    s->release = 0.1f;
    s->noise = 0x12345678u;
    s->handle = nobj_new(KIND_SOURCE, s);
    if (!s->handle) {
        free(s);
        return NULL;
    }
    Channel *def = channel_of(A.default_channel);
    if (def)
        channel_add(def, s);
    return s;
}

static void stream_close(Stream *st)
{
    free(st->file);
    if (st->pcm) {
        free(st->pcm->pcm);
        free(st->pcm);
    }
    memset(st, 0, sizeof *st);
}

static void source_destroy(Source *s)
{
    if (!s)
        return;
    Channel *ch = s->channel ? channel_of(s->channel) : NULL;
    if (ch)
        channel_remove(ch, s->handle);
    stream_close(&s->stream);
    nobj_free(s->handle, KIND_SOURCE);
    free(s);
}

/* ---- rendering ---------------------------------------------------------- */
/* Next frame of a stream (stereo, at the stream's own rate); 0 at the end. */
static int stream_next(Stream *st, int16_t out[2])
{
    if (st->mp3) {
        while (st->frame_pos >= st->frame_len) {
            if (st->at >= st->size)
                return 0;
            mp3dec_frame_info_t info;
            int n = mp3dec_decode_frame(&st->dec, st->file + st->at, (int)(st->size - st->at), st->frame, &info);
            if (!info.frame_bytes)
                return 0;
            st->at += (size_t)info.frame_bytes;
            if (n > 0) {
                st->frame_len = n;
                st->frame_pos = 0;
                st->channels = info.channels;
                st->rate = info.hz;
            }
        }
        const int16_t *f = st->frame + (size_t)st->frame_pos * (size_t)st->channels;
        out[0] = f[0];
        out[1] = st->channels > 1 ? f[1] : f[0];
        st->frame_pos++;
        return 1;
    }
    if (!st->pcm || st->pcm_pos >= st->pcm->frames)
        return 0;
    const int16_t *f = st->pcm->pcm + (size_t)st->pcm_pos * (size_t)st->pcm->channels;
    out[0] = f[0];
    out[1] = st->pcm->channels > 1 ? f[1] : f[0];
    st->pcm_pos++;
    return 1;
}

static void stream_rewind(Stream *st)
{
    if (st->mp3) {
        st->at = 0;
        st->frame_len = st->frame_pos = 0;
        mp3dec_init(&st->dec);
    } else {
        st->pcm_pos = 0;
    }
}

static int stream_rate(const Stream *st) { return st->mp3 ? (st->rate ? st->rate : PD_RATE) : (st->pcm ? st->pcm->rate : PD_RATE); }

/* Mix `frames` output frames of source s into mix (stereo, int32). */
static void render_player(Source *s, int32_t *mix, unsigned frames, float gl, float gr)
{
    Sample *smp = s->sample;
    if (!smp || !smp->frames || !smp->pcm)
        return;
    double step = (double)smp->rate / OUT_RATE * s->rate;
    uint32_t start = s->range_start > 0 ? (uint32_t)s->range_start : 0;
    uint32_t end = s->range_end > 0 && (uint32_t)s->range_end <= smp->frames ? (uint32_t)s->range_end : smp->frames;
    if (start >= end)
        start = 0;
    for (unsigned i = 0; i < frames; i++) {
        if (s->rate >= 0 && s->pos < start)
            s->pos = start;
        uint32_t at = (uint32_t)s->pos;
        if (s->rate < 0 ? s->pos < start : at >= end) {
            if (s->repeat == 1) {
                s->playing = 0;
                s->finished_pending = 1;
                return;
            }
            if (s->repeat > 1)
                s->repeat--;
            s->pos = s->rate < 0 ? end - 1 : start;
            s->loop_pending = 1;
            at = (uint32_t)s->pos;
        }
        const int16_t *f = smp->pcm + (size_t)at * (size_t)smp->channels;
        int l = f[0], r = smp->channels > 1 ? f[1] : f[0];
        mix[2 * i] += (int32_t)(l * gl);
        mix[2 * i + 1] += (int32_t)(r * gr);
        s->pos += step;
    }
}

static void render_file(Source *s, int32_t *mix, unsigned frames, float gl, float gr)
{
    Stream *st = &s->stream;
    for (unsigned i = 0; i < frames; i++) {
        double step = (double)stream_rate(st) / OUT_RATE * s->rate;
        s->frac += step;
        while (s->frac >= 1.0) {
            s->frac -= 1.0;
            s->last[0] = s->next[0];
            s->last[1] = s->next[1];
            if (!stream_next(st, s->next)) {
                if (s->repeat == 1) {
                    s->playing = 0;
                    s->finished_pending = 1;
                    return;
                }
                if (s->repeat > 1)
                    s->repeat--;
                stream_rewind(st);
                s->loop_pending = 1;
                if (!stream_next(st, s->next)) {
                    s->playing = 0;
                    s->finished_pending = 1;
                    return;
                }
            }
        }
        if (s->fade_len) {
            float t = (float)s->fade_at / (float)s->fade_len;
            s->left = s->fade_from_l + (s->fade_to_l - s->fade_from_l) * t;
            s->right = s->fade_from_r + (s->fade_to_r - s->fade_from_r) * t;
            if (++s->fade_at >= s->fade_len) {
                s->left = s->fade_to_l;
                s->right = s->fade_to_r;
                s->fade_len = 0;
            }
        }
        double a = s->frac;
        mix[2 * i] += (int32_t)((s->last[0] + (s->next[0] - s->last[0]) * a) * gl * s->left);
        mix[2 * i + 1] += (int32_t)((s->last[1] + (s->next[1] - s->last[1]) * a) * gr * s->right);
    }
}

static float wave_value(Source *s)
{
    double p = s->phase;
    switch (s->wave) {
    case WAVE_TRIANGLE: return (float)(p < 0.5 ? 4 * p - 1 : 3 - 4 * p);
    case WAVE_SINE: return (float)sin(2 * M_PI * p);
    case WAVE_SAWTOOTH: return (float)(2 * p - 1);
    case WAVE_NOISE: return s->noise_value;
    default: return p < 0.5 ? 1.0f : -1.0f;
    }
}

static void render_synth(Source *s, int32_t *mix, unsigned frames, float gl, float gr)
{
    double dt = 1.0 / OUT_RATE;
    float freq = s->freq * powf(2.0f, s->transpose / 12.0f);
    double step = freq / OUT_RATE;
    for (unsigned i = 0; i < frames; i++) {
        if (s->note_when) {
            /* Not started yet: wait for the sound clock. */
            uint64_t now = A.time + (uint64_t)((double)i * PD_RATE / OUT_RATE);
            if (now < s->note_when)
                continue;
            s->note_when = 0;
        }
        if (s->note_left > 0 && --s->note_left == 0 && s->env_stage && s->env_stage < 4) {
            s->env_stage = 4;
            s->env_release_from = s->env;
            s->env_t = 0;
        }
        switch (s->env_stage) {
        case 1:
            s->env = s->attack > 0 ? (float)(s->env_t / s->attack) : 1.0f;
            if (s->env >= 1) { s->env = 1; s->env_stage = 2; s->env_t = 0; }
            break;
        case 2:
            s->env = s->decay > 0 ? 1.0f - (1.0f - s->sustain) * (float)(s->env_t / s->decay) : s->sustain;
            if (s->env <= s->sustain) { s->env = s->sustain; s->env_stage = 3; }
            break;
        case 3:
            s->env = s->sustain;
            break;
        case 4:
            s->env = s->release > 0 ? s->env_release_from * (1.0f - (float)(s->env_t / s->release)) : 0;
            if (s->env <= 0) {
                s->env = 0;
                s->env_stage = 0;
                s->playing = 0;
                s->finished_pending = 1;
                return;
            }
            break;
        default:
            return;
        }
        s->env_t += dt;
        float v;
        if (s->synth_sample && s->synth_sample->frames) {
            Sample *smp = s->synth_sample;
            uint32_t at = (uint32_t)(s->phase * smp->frames) % smp->frames;
            v = smp->pcm[(size_t)at * (size_t)smp->channels] / 32768.0f;
        } else {
            v = wave_value(s);
        }
        s->phase += step;
        if (s->phase >= 1.0) {
            s->phase -= floor(s->phase);
            s->noise ^= s->noise << 13;
            s->noise ^= s->noise >> 17;
            s->noise ^= s->noise << 5;
            s->noise_value = (float)(int32_t)s->noise / 2147483648.0f;
        }
        if (s->wave == WAVE_NOISE && step < 0.05) {
            /* Noise changes every sample at low notes too. */
            s->noise ^= s->noise << 13;
            s->noise ^= s->noise >> 17;
            s->noise ^= s->noise << 5;
            s->noise_value = (float)(int32_t)s->noise / 2147483648.0f;
        }
        float a = v * s->env * s->velocity * 0.5f * 32767.0f;
        mix[2 * i] += (int32_t)(a * gl);
        mix[2 * i + 1] += (int32_t)(a * gr);
    }
}

static void render_callback(Source *s, int32_t *mix, unsigned frames, float gl, float gr)
{
    for (unsigned done = 0; done < frames;) {
        unsigned n = frames - done > 256 ? 256 : frames - done;
        /* Ask for frames at 44.1 kHz and stretch them to the output. */
        unsigned want = (unsigned)((double)n * PD_RATE / OUT_RATE) + 1;
        uint64_t args[4] = {s->context, A.cb_left, s->stereo ? A.cb_right : 0, want};
        int16_t *l = native_host(nat, A.cb_left, 2 * 257), *r = native_host(nat, A.cb_right, 2 * 257);
        if (!l || !r)
            return;
        memset(l, 0, 2 * 257);
        memset(r, 0, 2 * 257);
        int any = (int)native_invoke(nat, s->fn, "pppi", args, 'i', NULL);
        if (native_error(nat)[0])
            return;
        if (any)
            for (unsigned i = 0; i < n; i++) {
                unsigned at = (unsigned)((double)i * PD_RATE / OUT_RATE);
                mix[2 * (done + i)] += (int32_t)(l[at] * gl);
                mix[2 * (done + i) + 1] += (int32_t)((s->stereo ? r[at] : l[at]) * gr);
            }
        done += n;
    }
}

int native_sound_active(void) { return nat && A.active; }

void native_sound_mix(int32_t *mix, unsigned frames)
{
    if (!nat)
        return;
    int any = 0;
    for (int c = 0; c < A.channel_count; c++) {
        Channel *ch = A.channels[c];
        float pl = ch->pan <= 0 ? 1 : 1 - ch->pan, pr = ch->pan >= 0 ? 1 : 1 + ch->pan;
        for (int k = 0; k < ch->count; k++) {
            Source *s = source_of(ch->sources[k]);
            if (!s || !s->playing || s->paused)
                continue;
            any = 1;
            float gl = ch->volume * pl, gr = ch->volume * pr;
            if (s->type != SRC_FILEPLAYER) {
                gl *= s->left;
                gr *= s->right;
            }
            switch (s->type) {
            case SRC_SAMPLEPLAYER: render_player(s, mix, frames, gl, gr); break;
            case SRC_FILEPLAYER: render_file(s, mix, frames, gl, gr); break;
            case SRC_SYNTH: render_synth(s, mix, frames, gl, gr); break;
            case SRC_CALLBACK: render_callback(s, mix, frames, gl, gr); break;
            }
        }
    }
    A.active = any;
    A.time_frac += (double)frames * PD_RATE / OUT_RATE;
    A.time += (uint64_t)A.time_frac;
    A.time_frac -= floor(A.time_frac);
}

/* Deliver finish and loop callbacks raised while mixing. */
static void deliver(uint32_t handle, void *ptr)
{
    Source *s = ptr;
    if (s->loop_pending) {
        s->loop_pending = 0;
        if (s->loop_cb) {
            uint64_t args[2] = {handle, s->loop_ud};
            native_invoke(nat, s->loop_cb, "pp", args, 'n', NULL);
        }
    }
    if (s->finished_pending) {
        s->finished_pending = 0;
        if (s->finish_cb) {
            uint64_t args[2] = {handle, s->finish_ud};
            native_invoke(nat, s->finish_cb, "pp", args, 'n', NULL);
        }
    }
}

void native_sound_callbacks(void) { nobj_each(KIND_SOURCE, deliver); }

/* ---- API: samples ------------------------------------------------------ */
static void sm_load(NativeCall *c)
{
    size_t n;
    char found[1200];
    uint8_t *data = load_audio(arg_s(c, 0), &n, found, sizeof found);
    Sample *s = data ? sample_alloc() : NULL;
    if (s && decode_file(data, n, s) != 0) {
        sample_destroy(s);
        s = NULL;
    }
    free(data);
    ret_u(c, s ? s->handle : 0);
}

static void sm_load_into(NativeCall *c)
{
    Sample *s = nobj_get(arg_p(c, 0), KIND_SAMPLE);
    size_t n;
    char found[1200];
    uint8_t *data = s ? load_audio(arg_s(c, 1), &n, found, sizeof found) : NULL;
    Sample tmp = {0};
    if (!data || decode_file(data, n, &tmp) != 0) {
        free(data);
        free(tmp.pcm);
        ret_i(c, 0);
        return;
    }
    free(data);
    free(s->pcm);
    if (s->data) {
        native_free(nat, s->data);
        s->data = 0;
    }
    s->pcm = tmp.pcm;
    s->frames = tmp.frames;
    s->channels = tmp.channels;
    s->rate = tmp.rate;
    s->format = tmp.format;
    ret_i(c, 1);
}

static void sm_from_data(NativeCall *c)
{
    int format = arg_i(c, 1);
    uint32_t bytes = (uint32_t)arg_i(c, 3);
    const uint8_t *data = native_host(c->native, arg_p(c, 0), bytes);
    Sample *s = data ? sample_alloc() : NULL;
    if (!s) {
        ret_u(c, 0);
        return;
    }
    s->rate = (int)arg_u(c, 2);
    s->format = format;
    if (format == FMT_ADPCM_MONO || format == FMT_ADPCM_STEREO) {
        s->channels = format == FMT_ADPCM_STEREO ? 2 : 1;
        s->pcm = bytes >= 2 ? decode_adpcm(data + 2, bytes - 2, s->channels, rd16(data), &s->frames) : NULL;
    } else {
        s->pcm = convert_pcm(data, bytes, format, &s->frames, &s->channels);
    }
    if (!s->pcm) {
        sample_destroy(s);
        ret_u(c, 0);
        return;
    }
    s->data = 0;
    if (arg_i(c, 4))
        native_free(c->native, arg_p(c, 0));
    ret_u(c, s->handle);
}

static void sm_new_buffer(NativeCall *c)
{
    int bytes = arg_i(c, 0);
    Sample *s = bytes > 0 ? sample_alloc() : NULL;
    if (s) {
        s->rate = PD_RATE;
        s->format = FMT_16MONO;
        s->channels = 1;
        s->frames = (uint32_t)bytes / 2;
        s->pcm = calloc(s->frames ? s->frames : 1, sizeof *s->pcm);
    }
    ret_u(c, s ? s->handle : 0);
}

static void put32(uint32_t address, uint32_t value)
{
    uint32_t *p = address ? native_host(nat, address, 4) : NULL;
    if (p)
        *p = value;
}

static void sm_get_data(NativeCall *c)
{
    Sample *s = nobj_get(arg_p(c, 0), KIND_SAMPLE);
    if (!s)
        return;
    uint32_t bytes = s->frames * (uint32_t)s->channels * 2;
    if (!s->data && bytes) {
        s->data = native_alloc(c->native, bytes);
        int16_t *p = s->data ? native_host(c->native, s->data, bytes) : NULL;
        if (p)
            memcpy(p, s->pcm, bytes);
    }
    put32(arg_p(c, 1), s->data);
    put32(arg_p(c, 2), s->channels == 2 ? FMT_16STEREO : FMT_16MONO);
    put32(arg_p(c, 3), (uint32_t)s->rate);
    put32(arg_p(c, 4), bytes);
}

static void sm_free(NativeCall *c) { sample_destroy(nobj_get(arg_p(c, 0), KIND_SAMPLE)); }

static void sm_length(NativeCall *c)
{
    Sample *s = nobj_get(arg_p(c, 0), KIND_SAMPLE);
    ret_f(c, s && s->rate ? (float)s->frames / (float)s->rate : 0);
}

static void sm_decompress(NativeCall *c) { ret_i(c, nobj_get(arg_p(c, 0), KIND_SAMPLE) != NULL); }

/* ---- API: sources (shared) ---------------------------------------------- */
static void set_volume(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (s) {
        s->left = arg_f(c, 1);
        s->right = arg_f(c, 2);
        s->fade_len = 0;
    }
}

static void get_volume(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    put32(arg_p(c, 1), float_bits(s ? s->left : 0));
    put32(arg_p(c, 2), float_bits(s ? s->right : 0));
}

static void is_playing(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    ret_i(c, s && s->playing && !s->paused);
}

static void set_finish(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (s) {
        s->finish_cb = arg_p(c, 1);
        s->finish_ud = arg_p(c, 2);
    }
}

static void set_loop(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (s) {
        s->loop_cb = arg_p(c, 1);
        s->loop_ud = arg_p(c, 2);
    }
}

static void src_stop(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (s && s->playing) {
        s->playing = 0;
        s->paused = 0;
        s->env_stage = 0;
        s->finished_pending = 1;
    }
}

static void src_free(NativeCall *c) { source_destroy(source_of(arg_p(c, 0))); }

/* ---- API: sample players ------------------------------------------------- */
static void sp_new(NativeCall *c)
{
    Source *s = source_new(SRC_SAMPLEPLAYER);
    ret_u(c, s ? s->handle : 0);
}

static void sp_set_sample(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (s) {
        s->sample = nobj_get(arg_p(c, 1), KIND_SAMPLE);
        s->pos = 0;
    }
}

static void sp_play(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (!s || !s->sample) {
        ret_i(c, 0);
        return;
    }
    s->repeat = arg_i(c, 1);
    float rate = arg_f(c, 2);
    s->rate = rate != 0 ? rate : 1;
    s->pos = s->rate < 0 ? (double)s->sample->frames - 1 : 0;
    s->playing = 1;
    s->paused = 0;
    A.active = 1;
    ret_i(c, 1);
}

static void sp_length(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    ret_f(c, s && s->sample && s->sample->rate ? (float)s->sample->frames / (float)s->sample->rate : 0);
}

static void sp_set_offset(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (s && s->sample)
        s->pos = arg_f(c, 1) * s->sample->rate;
}

static void sp_get_offset(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    ret_f(c, s && s->sample && s->sample->rate ? (float)(s->pos / s->sample->rate) : 0);
}

static void sp_set_rate(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (s)
        s->rate = arg_f(c, 1);
}

static void sp_get_rate(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    ret_f(c, s ? s->rate : 0);
}

static void sp_set_range(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (s) {
        s->range_start = arg_i(c, 1);
        s->range_end = arg_i(c, 2);
    }
}

static void sp_set_paused(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (s)
        s->paused = arg_i(c, 1) != 0;
}

/* ---- API: file players --------------------------------------------------- */
static void fp_new(NativeCall *c)
{
    Source *s = source_new(SRC_FILEPLAYER);
    ret_u(c, s ? s->handle : 0);
}

/* Open an audio file for streaming: .pda/.wav decoded whole, MP3 decoded
 * frame by frame while playing. Returns 0 on success. */
static int stream_load(Stream *st, const char *path)
{
    size_t n;
    char found[1200];
    uint8_t *data = load_audio(path, &n, found, sizeof found);
    if (!data)
        return -1;
    stream_close(st);
    if (n >= 16 && (!memcmp(data, "Playdate AUD", 12) || !memcmp(data, "RIFF", 4))) {
        Sample *pcm = calloc(1, sizeof *pcm);
        if (!pcm || decode_file(data, n, pcm) != 0) {
            free(pcm);
            free(data);
            return -1;
        }
        free(data);
        st->pcm = pcm;
        st->total = pcm->frames;
        return 0;
    }
    /* MP3: keep the file and decode frames while playing. */
    st->mp3 = 1;
    st->file = data;
    st->size = n;
    mp3dec_init(&st->dec);
    mp3dec_frame_info_t info;
    int16_t probe[MINIMP3_MAX_SAMPLES_PER_FRAME];
    int samples = mp3dec_decode_frame(&st->dec, data, (int)n, probe, &info);
    if (!info.frame_bytes || samples <= 0) {
        stream_close(st);
        return -1;
    }
    st->rate = info.hz;
    st->channels = info.channels;
    /* Estimate the length from the first frame's bitrate. */
    if (info.bitrate_kbps > 0)
        st->total = (uint32_t)((double)n * 8 / (info.bitrate_kbps * 1000.0) * info.hz);
    stream_rewind(st);
    return 0;
}

static void fp_load(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (!s) {
        ret_i(c, 0);
        return;
    }
    s->playing = 0;
    ret_i(c, stream_load(&s->stream, arg_s(c, 1)) == 0);
}

/* ---- for the Lua runtime (sound.h) ------------------------------------- */
int sound_load_pcm(const char *path, int16_t **pcm, uint32_t *frames, int *channels, int *rate)
{
    size_t n;
    char found[1200];
    uint8_t *data = load_audio(path, &n, found, sizeof found);
    if (!data)
        return -1;
    Sample s;
    memset(&s, 0, sizeof s);
    int ok = decode_file(data, n, &s) == 0;
    free(data);
    if (!ok)
        return -1;
    *pcm = s.pcm;
    *frames = s.frames;
    *channels = s.channels;
    *rate = s.rate ? s.rate : PD_RATE;
    return 0;
}

SoundStream *sound_stream_open(const char *path)
{
    Stream *st = calloc(1, sizeof *st);
    if (st && stream_load(st, path) != 0) {
        free(st);
        st = NULL;
    }
    return st;
}

void sound_stream_close(SoundStream *st)
{
    if (!st)
        return;
    stream_close(st);
    free(st);
}

int sound_stream_next(SoundStream *st, int16_t out[2]) { return stream_next(st, out); }
void sound_stream_rewind(SoundStream *st) { stream_rewind(st); }
int sound_stream_rate(const SoundStream *st) { return stream_rate(st); }
uint32_t sound_stream_total(const SoundStream *st) { return st->total; }

static void fp_play(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (!s || (!s->stream.mp3 && !s->stream.pcm)) {
        ret_i(c, 0);
        return;
    }
    s->repeat = arg_i(c, 1);
    if (!s->paused) {
        s->frac = 1.0;
        s->next[0] = s->next[1] = 0;
    }
    s->playing = 1;
    s->paused = 0;
    A.active = 1;
    ret_i(c, 1);
}

static void fp_pause(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (s && s->playing)
        s->paused = 1;
}

static void fp_stop(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (!s)
        return;
    if (s->playing)
        s->finished_pending = 1;
    s->playing = s->paused = 0;
    stream_rewind(&s->stream);
}

static void fp_length(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    int rate = s ? stream_rate(&s->stream) : 0;
    ret_f(c, s && rate ? (float)s->stream.total / (float)rate : 0);
}

static void fp_set_offset(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (!s)
        return;
    Stream *st = &s->stream;
    uint32_t target = (uint32_t)(arg_f(c, 1) * stream_rate(st));
    stream_rewind(st);
    int16_t skip[2];
    if (st->pcm)
        st->pcm_pos = target < st->pcm->frames ? target : st->pcm->frames;
    else
        for (uint32_t i = 0; i < target && stream_next(st, skip); i++)
            ;
}

static void fp_get_offset(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (!s) {
        ret_f(c, 0);
        return;
    }
    Stream *st = &s->stream;
    double pos = st->pcm ? st->pcm_pos : 0;
    if (st->mp3 && st->size)
        pos = (double)st->at / (double)st->size * st->total;
    ret_f(c, (float)(pos / stream_rate(st)));
}

static void fp_fade(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (!s)
        return;
    s->fade_from_l = s->left;
    s->fade_from_r = s->right;
    s->fade_to_l = arg_f(c, 1);
    s->fade_to_r = arg_f(c, 2);
    int len = arg_i(c, 3);   /* in 44.1 kHz samples */
    s->fade_len = len > 0 ? (uint32_t)((double)len * OUT_RATE / PD_RATE) : 0;
    s->fade_at = 0;
    if (!s->fade_len) {
        s->left = s->fade_to_l;
        s->right = s->fade_to_r;
    }
}

static void fp_zero(NativeCall *c) { ret_i(c, 0); }
static void nothing(NativeCall *c) { (void)c; }

/* ---- API: synths ------------------------------------------------------- */
static void sy_new(NativeCall *c)
{
    Source *s = source_new(SRC_SYNTH);
    ret_u(c, s ? s->handle : 0);
}

static void sy_copy(NativeCall *c)
{
    Source *from = source_of(arg_p(c, 0));
    Source *s = from ? source_new(SRC_SYNTH) : NULL;
    if (s) {
        uint32_t handle = s->handle, channel = s->channel;
        *s = *from;
        s->handle = handle;
        s->channel = channel;
        s->playing = 0;
        memset(&s->stream, 0, sizeof s->stream);
    }
    ret_u(c, s ? s->handle : 0);
}

static void sy_waveform(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (s) {
        int w = arg_i(c, 1);
        s->wave = w >= 0 && w <= WAVE_SAWTOOTH ? w : WAVE_SQUARE;
        s->synth_sample = NULL;
    }
}

static void sy_sample(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (s)
        s->synth_sample = nobj_get(arg_p(c, 1), KIND_SAMPLE);
}

#define SYNTH_FLOAT(name, field) \
    static void name(NativeCall *c) \
    { \
        Source *s = source_of(arg_p(c, 0)); \
        if (s) s->field = arg_f(c, 1); \
    }
SYNTH_FLOAT(sy_attack, attack)
SYNTH_FLOAT(sy_decay, decay)
SYNTH_FLOAT(sy_sustain, sustain)
SYNTH_FLOAT(sy_release, release)
SYNTH_FLOAT(sy_transpose, transpose)

static void start_note(Source *s, float freq, float vel, float len, uint32_t when)
{
    s->freq = freq;
    s->velocity = vel;
    s->env_stage = 1;
    s->env_t = 0;
    s->env = 0;
    s->phase = 0;
    s->note_left = len > 0 ? (int64_t)(len * OUT_RATE) : -1;
    s->note_when = when > A.time ? when : 0;
    s->playing = 1;
    A.active = 1;
}

static void sy_play_note(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (s)
        start_note(s, arg_f(c, 1), arg_f(c, 2), arg_f(c, 3), arg_u(c, 4));
}

static void sy_play_midi(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (s)
        start_note(s, 440.0f * powf(2.0f, (arg_f(c, 1) - 69.0f) / 12.0f), arg_f(c, 2), arg_f(c, 3), arg_u(c, 4));
}

static void sy_note_off(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    if (s && s->env_stage && s->env_stage < 4) {
        s->env_stage = 4;
        s->env_release_from = s->env;
        s->env_t = 0;
    }
}

static void sy_param_count(NativeCall *c) { ret_i(c, 0); }

/* ---- API: channels and the sound system ---------------------------------- */
static void ch_new(NativeCall *c)
{
    Channel *ch = channel_new();
    ret_u(c, ch ? ch->handle : 0);
}

static void ch_free(NativeCall *c)
{
    Channel *ch = channel_of(arg_p(c, 0));
    if (!ch || ch->handle == A.default_channel)
        return;
    Channel *def = channel_of(A.default_channel);
    for (int i = ch->count - 1; i >= 0; i--) {
        Source *s = source_of(ch->sources[i]);
        if (s) {
            s->channel = 0;
            if (def)
                channel_add(def, s);
        }
    }
    for (int i = 0; i < A.channel_count; i++)
        if (A.channels[i] == ch) {
            A.channels[i] = A.channels[--A.channel_count];
            break;
        }
    nobj_free(ch->handle, KIND_CHANNEL);
    free(ch->sources);
    free(ch);
}

static void ch_add_source(NativeCall *c)
{
    Channel *ch = channel_of(arg_p(c, 0));
    Source *s = source_of(arg_p(c, 1));
    ret_i(c, ch && s ? channel_add(ch, s) : 0);
}

static void ch_remove_source(NativeCall *c)
{
    Channel *ch = channel_of(arg_p(c, 0));
    Source *s = source_of(arg_p(c, 1));
    if (!ch || !s || s->channel != ch->handle) {
        ret_i(c, 0);
        return;
    }
    channel_remove(ch, s->handle);
    s->channel = 0;
    ret_i(c, 1);
}

static Source *callback_source(uint32_t fn, uint32_t context, int stereo)
{
    Source *s = source_new(SRC_CALLBACK);
    if (s) {
        s->fn = fn;
        s->context = context;
        s->stereo = stereo;
        s->playing = 1;
        A.active = 1;
    }
    return s;
}

static void ch_add_callback(NativeCall *c)
{
    Channel *ch = channel_of(arg_p(c, 0));
    Source *s = ch ? callback_source(arg_p(c, 1), arg_p(c, 2), arg_i(c, 3)) : NULL;
    if (s)
        channel_add(ch, s);
    ret_u(c, s ? s->handle : 0);
}

static void ch_set_volume(NativeCall *c)
{
    Channel *ch = channel_of(arg_p(c, 0));
    if (ch)
        ch->volume = arg_f(c, 1);
}

static void ch_get_volume(NativeCall *c)
{
    Channel *ch = channel_of(arg_p(c, 0));
    ret_f(c, ch ? ch->volume : 0);
}

static void ch_set_pan(NativeCall *c)
{
    Channel *ch = channel_of(arg_p(c, 0));
    if (ch)
        ch->pan = arg_f(c, 1);
}

static void snd_time(NativeCall *c) { ret_u(c, (uint32_t)A.time); }

static void snd_add_source(NativeCall *c)
{
    Source *s = callback_source(arg_p(c, 0), arg_p(c, 1), arg_i(c, 2));
    ret_u(c, s ? s->handle : 0);
}

static void snd_default_channel(NativeCall *c) { ret_u(c, A.default_channel); }

static void snd_add_channel(NativeCall *c) { ret_i(c, channel_of(arg_p(c, 0)) != NULL); }
static void snd_remove_channel(NativeCall *c) { ret_i(c, channel_of(arg_p(c, 0)) != NULL); }

static void snd_remove_source(NativeCall *c)
{
    Source *s = source_of(arg_p(c, 0));
    Channel *ch = s && s->channel ? channel_of(s->channel) : NULL;
    if (ch) {
        channel_remove(ch, s->handle);
        s->channel = 0;
    }
    ret_i(c, ch != NULL);
}

static void snd_get_error(NativeCall *c)
{
    if (!A.error)
        A.error = native_strdup(c->native, "");
    ret_u(c, A.error);
}

/* Everything else (sequences, tracks, instruments, effects, LFOs,
 * envelopes, signals): valid silent objects so set-up code runs. */
static void silent(NativeCall *c)
{
    const char *name = c->name + strlen("playdate_sound_");
    char ret = native_funcs[c->index].ret;
    if (ret == 'p' && (strstr(name, "new") || strstr(name, "copy") || strstr(name, "get"))) {
        uint32_t block = native_alloc(c->native, 64);
        uint32_t *p = block ? native_host(c->native, block, 64) : NULL;
        if (p)
            memset(p, 0, 64);
        ret_u(c, block);
        return;
    }
    if (ret == 'i' && (strstr(name, "add") || strstr(name, "load") || strstr(name, "set") ||
                       strstr(name, "remove")))
        ret_i(c, 1);
}

const NativeBinding native_sound_bindings[] = {
    {"playdate_sound_sample_newSampleBuffer", sm_new_buffer},
    {"playdate_sound_sample_loadIntoSample", sm_load_into},
    {"playdate_sound_sample_load", sm_load},
    {"playdate_sound_sample_newSampleFromData", sm_from_data},
    {"playdate_sound_sample_getData", sm_get_data},
    {"playdate_sound_sample_freeSample", sm_free},
    {"playdate_sound_sample_getLength", sm_length},
    {"playdate_sound_sample_decompress", sm_decompress},
    {"playdate_sound_sampleplayer_newPlayer", sp_new},
    {"playdate_sound_sampleplayer_freePlayer", src_free},
    {"playdate_sound_sampleplayer_setSample", sp_set_sample},
    {"playdate_sound_sampleplayer_play", sp_play},
    {"playdate_sound_sampleplayer_isPlaying", is_playing},
    {"playdate_sound_sampleplayer_stop", src_stop},
    {"playdate_sound_sampleplayer_setVolume", set_volume},
    {"playdate_sound_sampleplayer_getVolume", get_volume},
    {"playdate_sound_sampleplayer_getLength", sp_length},
    {"playdate_sound_sampleplayer_setOffset", sp_set_offset},
    {"playdate_sound_sampleplayer_setRate", sp_set_rate},
    {"playdate_sound_sampleplayer_setPlayRange", sp_set_range},
    {"playdate_sound_sampleplayer_setFinishCallback", set_finish},
    {"playdate_sound_sampleplayer_setLoopCallback", set_loop},
    {"playdate_sound_sampleplayer_getOffset", sp_get_offset},
    {"playdate_sound_sampleplayer_getRate", sp_get_rate},
    {"playdate_sound_sampleplayer_setPaused", sp_set_paused},
    {"playdate_sound_fileplayer_newPlayer", fp_new},
    {"playdate_sound_fileplayer_freePlayer", src_free},
    {"playdate_sound_fileplayer_loadIntoPlayer", fp_load},
    {"playdate_sound_fileplayer_setBufferLength", nothing},
    {"playdate_sound_fileplayer_play", fp_play},
    {"playdate_sound_fileplayer_isPlaying", is_playing},
    {"playdate_sound_fileplayer_pause", fp_pause},
    {"playdate_sound_fileplayer_stop", fp_stop},
    {"playdate_sound_fileplayer_setVolume", set_volume},
    {"playdate_sound_fileplayer_getVolume", get_volume},
    {"playdate_sound_fileplayer_getLength", fp_length},
    {"playdate_sound_fileplayer_setOffset", fp_set_offset},
    {"playdate_sound_fileplayer_setRate", sp_set_rate},
    {"playdate_sound_fileplayer_didUnderrun", fp_zero},
    {"playdate_sound_fileplayer_setFinishCallback", set_finish},
    {"playdate_sound_fileplayer_setLoopCallback", set_loop},
    {"playdate_sound_fileplayer_getOffset", fp_get_offset},
    {"playdate_sound_fileplayer_getRate", sp_get_rate},
    {"playdate_sound_fileplayer_setStopOnUnderrun", nothing},
    {"playdate_sound_fileplayer_fadeVolume", fp_fade},
    {"playdate_sound_synth_newSynth", sy_new},
    {"playdate_sound_synth_freeSynth", src_free},
    {"playdate_sound_synth_copy", sy_copy},
    {"playdate_sound_synth_setWaveform", sy_waveform},
    {"playdate_sound_synth_setSample", sy_sample},
    {"playdate_sound_synth_setAttackTime", sy_attack},
    {"playdate_sound_synth_setDecayTime", sy_decay},
    {"playdate_sound_synth_setSustainLevel", sy_sustain},
    {"playdate_sound_synth_setReleaseTime", sy_release},
    {"playdate_sound_synth_setTranspose", sy_transpose},
    {"playdate_sound_synth_getParameterCount", sy_param_count},
    {"playdate_sound_synth_playNote", sy_play_note},
    {"playdate_sound_synth_playMIDINote", sy_play_midi},
    {"playdate_sound_synth_noteOff", sy_note_off},
    {"playdate_sound_synth_stop", src_stop},
    {"playdate_sound_synth_setVolume", set_volume},
    {"playdate_sound_synth_getVolume", get_volume},
    {"playdate_sound_synth_isPlaying", is_playing},
    {"playdate_sound_source_setVolume", set_volume},
    {"playdate_sound_source_getVolume", get_volume},
    {"playdate_sound_source_isPlaying", is_playing},
    {"playdate_sound_source_setFinishCallback", set_finish},
    {"playdate_sound_channel_newChannel", ch_new},
    {"playdate_sound_channel_freeChannel", ch_free},
    {"playdate_sound_channel_addSource", ch_add_source},
    {"playdate_sound_channel_removeSource", ch_remove_source},
    {"playdate_sound_channel_addCallbackSource", ch_add_callback},
    {"playdate_sound_channel_setVolume", ch_set_volume},
    {"playdate_sound_channel_getVolume", ch_get_volume},
    {"playdate_sound_channel_setPan", ch_set_pan},
    {"playdate_sound_getCurrentTime", snd_time},
    {"playdate_sound_addSource", snd_add_source},
    {"playdate_sound_getDefaultChannel", snd_default_channel},
    {"playdate_sound_addChannel", snd_add_channel},
    {"playdate_sound_removeChannel", snd_remove_channel},
    {"playdate_sound_removeSource", snd_remove_source},
    {"playdate_sound_getError", snd_get_error},
    {"playdate_sound_*", silent},
    {NULL, NULL},
};

void native_sound_start(void)
{
    memset(&A, 0, sizeof A);
    Channel *def = channel_new();
    A.default_channel = def ? def->handle : 0;
    A.cb_left = native_alloc(nat, 2 * 257);
    A.cb_right = native_alloc(nat, 2 * 257);
}

static void free_source(uint32_t handle, void *ptr)
{
    (void)handle;
    Source *s = ptr;
    stream_close(&s->stream);
    free(s);
}

static void free_sample(uint32_t handle, void *ptr)
{
    (void)handle;
    Sample *s = ptr;
    free(s->pcm);
    free(s);
}

void native_sound_stop(void)
{
    nobj_each(KIND_SOURCE, free_source);
    nobj_each(KIND_SAMPLE, free_sample);
    for (int i = 0; i < A.channel_count; i++) {
        free(A.channels[i]->sources);
        free(A.channels[i]);
    }
    memset(&A, 0, sizeof A);
}

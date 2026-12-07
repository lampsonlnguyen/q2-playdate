/* playdate.sound.sample, .sampleplayer and .fileplayer for Lua games.
 *
 * Samples are .pda/.wav files decoded to PCM; file players stream .pda,
 * .wav or MP3 (the decoders are native_sound.c's, see sound.h). Players
 * mix at 48 kHz on the game thread when runtime.c ticks, with linear
 * resampling for their rate; finish callbacks run after the mix.
 *
 * The behaviour follows Panic's published "Inside Playdate" (Lua)
 * documentation; no Panic code is used. */
#include "sound.h"
#include "lauxlib.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define REG_SAMPLE "q2.sound.sample"
#define REG_SAMPLEPLAYER "q2.sound.sampleplayer"
#define REG_FILEPLAYER "q2.sound.fileplayer"
#define REG_PLAYERS "q2.sound.players"      /* weak: LPlayer* -> its userdata */

enum { OUT_RATE = 48000, MAX_PLAYING = 64 };

typedef struct {
    int16_t *pcm;
    uint32_t frames;
    int channels, rate;
} LSample;

typedef struct {
    int file;               /* fileplayer, else sampleplayer */
    LSample *sample;        /* sampleplayer */
    int sample_ref;
    SoundStream *stream;    /* fileplayer */
    double pos;             /* sampleplayer: frames into the sample */
    double frac;            /* fileplayer: resampling phase */
    int16_t prev[2], next[2];
    uint64_t played;        /* fileplayer: stream frames consumed */
    double rate;
    float left, right;
    float fade_left, fade_right;    /* fade target, with fade_left_frames to go */
    uint32_t fade_frames;
    int repeat;             /* plays left; 0 = endless */
    int playing, paused, finished;
    uint32_t range_start, range_end;    /* sampleplayer play range (frames) */
    int finish_ref, finish_arg_ref;
    int self_ref;           /* keeps a sample:play() player alive */
} LPlayer;

static LPlayer *playing[MAX_PLAYING];
static int playing_count;
static lua_State *root;

/* ---- the mix -------------------------------------------------------------- */
static void start(LPlayer *p)
{
    for (int i = 0; i < playing_count; i++)
        if (playing[i] == p)
            return;
    if (playing_count < MAX_PLAYING)
        playing[playing_count++] = p;
}

static void unlist(LPlayer *p)
{
    for (int i = 0; i < playing_count; i++)
        if (playing[i] == p) {
            playing[i] = playing[--playing_count];
            return;
        }
}

/* The sound reached its end: loop, or stop and raise the finish callback. */
static int at_end(LPlayer *p)
{
    if (p->repeat != 1) {
        if (p->repeat > 1)
            p->repeat--;
        return 1;
    }
    p->playing = 0;
    p->finished = 1;
    return 0;
}

static void gains(LPlayer *p, float *gl, float *gr)
{
    if (p->fade_frames) {
        p->left += (p->fade_left - p->left) / (float)p->fade_frames;
        p->right += (p->fade_right - p->right) / (float)p->fade_frames;
        p->fade_frames--;
    }
    *gl = p->left;
    *gr = p->right;
}

static void add(int32_t *mix, int32_t l, int32_t r, float gl, float gr)
{
    mix[0] += (int32_t)((float)l * gl);
    mix[1] += (int32_t)((float)r * gr);
}

static void mix_sample(LPlayer *p, int32_t *mix, unsigned frames)
{
    LSample *s = p->sample;
    if (!s || !s->frames || !s->pcm) {
        p->playing = 0;
        p->finished = 1;
        return;
    }
    double lo = p->range_start, hi = p->range_end && p->range_end <= s->frames ? p->range_end : s->frames;
    if (hi <= lo)
        hi = s->frames, lo = 0;
    double step = p->rate * s->rate / OUT_RATE;
    for (unsigned i = 0; i < frames && p->playing; i++) {
        if (p->pos >= hi || p->pos < lo) {
            if (!at_end(p))
                break;
            p->pos = step >= 0 ? lo : hi - 1;
        }
        uint32_t k = (uint32_t)p->pos;
        double t = p->pos - k;
        uint32_t k2 = k + 1 < s->frames ? k + 1 : k;
        const int16_t *a = s->pcm + (size_t)k * (size_t)s->channels;
        const int16_t *b = s->pcm + (size_t)k2 * (size_t)s->channels;
        int32_t l = (int32_t)(a[0] + (b[0] - a[0]) * t);
        int32_t r = s->channels > 1 ? (int32_t)(a[1] + (b[1] - a[1]) * t) : l;
        float gl, gr;
        gains(p, &gl, &gr);
        add(mix + 2 * i, l, r, gl, gr);
        p->pos += step;
    }
}

static int pull(LPlayer *p)
{
    p->prev[0] = p->next[0];
    p->prev[1] = p->next[1];
    if (sound_stream_next(p->stream, p->next)) {
        p->played++;
        return 1;
    }
    if (!at_end(p))
        return 0;
    sound_stream_rewind(p->stream);
    p->played = 0;
    if (!sound_stream_next(p->stream, p->next)) {
        p->playing = 0;
        p->finished = 1;
        return 0;
    }
    p->played++;
    return 1;
}

static void mix_file(LPlayer *p, int32_t *mix, unsigned frames)
{
    if (!p->stream) {
        p->playing = 0;
        return;
    }
    double step = fabs(p->rate) * sound_stream_rate(p->stream) / OUT_RATE;
    for (unsigned i = 0; i < frames && p->playing; i++) {
        p->frac += step;
        while (p->frac >= 1.0 && p->playing) {
            p->frac -= 1.0;
            if (!pull(p))
                break;
        }
        if (!p->playing)
            break;
        double t = p->frac;
        int32_t l = (int32_t)(p->prev[0] + (p->next[0] - p->prev[0]) * t);
        int32_t r = (int32_t)(p->prev[1] + (p->next[1] - p->prev[1]) * t);
        float gl, gr;
        gains(p, &gl, &gr);
        add(mix + 2 * i, l, r, gl, gr);
    }
}


/* ---- synth voices ---------------------------------------------------------
 * playdate.sound.synth notes (src/compat.lua): a waveform at a frequency
 * through an ADSR envelope, mixed with the players. */
enum { MAX_VOICES = 24 };

typedef struct {
    int active, wave, released;
    double phase, step;         /* cycles */
    float volume, level;        /* level: the envelope now (0..1) */
    float attack, decay, sustain, release;  /* rates per frame; sustain level */
    int64_t hold;               /* frames until release; -1 = until noteOff */
    uint32_t noise;
    int id;
} Voice;

static Voice voices[MAX_VOICES];
static int next_voice_id = 1;

static float voice_wave(Voice *v)
{
    double t = v->phase - floor(v->phase);
    switch (v->wave) {
    case 1: return (float)(t < 0.5 ? 4 * t - 1 : 3 - 4 * t);           /* triangle */
    case 2: return (float)sin(t * 2 * M_PI);                            /* sine */
    case 3:                                                            /* noise */
        v->noise = v->noise * 1664525u + 1013904223u;
        return (float)((int32_t)v->noise >> 16) / 32768.0f;
    case 4: return (float)(2 * t - 1);                                  /* sawtooth */
    default: return t < 0.5 ? 1.0f : -1.0f;                             /* square */
    }
}

static void mix_voices(int32_t *mix, unsigned frames)
{
    for (int i = 0; i < MAX_VOICES; i++) {
        Voice *v = &voices[i];
        if (!v->active)
            continue;
        for (unsigned f = 0; f < frames; f++) {
            if (!v->released) {
                if (v->hold >= 0 && v->hold-- == 0)
                    v->released = 1;
            }
            if (v->released) {
                v->level -= v->release;
                if (v->level <= 0) {
                    v->active = 0;
                    break;
                }
            } else if (v->attack > 0) {
                v->level += v->attack;
                if (v->level >= 1) {
                    v->level = 1;
                    v->attack = 0;
                }
            } else if (v->level > v->sustain) {
                v->level -= v->decay;
                if (v->level < v->sustain)
                    v->level = v->sustain;
            }
            int32_t sample = (int32_t)(voice_wave(v) * v->level * v->volume * 9000);
            mix[2 * f] += sample;
            mix[2 * f + 1] += sample;
            v->phase += v->step;
        }
    }
}

static int voices_active(void)
{
    for (int i = 0; i < MAX_VOICES; i++)
        if (voices[i].active)
            return 1;
    return 0;
}

static float per_frame(double seconds)
{
    return seconds > 0 ? (float)(1.0 / (seconds * OUT_RATE)) : 0;
}

/* playdate.sound._q2voice(wave, frequency, volume, seconds, attack, decay,
 * sustain, release) -> id; seconds < 0 holds until _q2voiceOff(id). */
static int voice_start(lua_State *lua)
{
    int wave = (int)luaL_optinteger(lua, 1, 0);
    double frequency = luaL_checknumber(lua, 2);
    double volume = luaL_optnumber(lua, 3, 1);
    double seconds = luaL_optnumber(lua, 4, 0.25);
    double attack = luaL_optnumber(lua, 5, 0), decay = luaL_optnumber(lua, 6, 0);
    double sustain = luaL_optnumber(lua, 7, 1), release = luaL_optnumber(lua, 8, 0.05);
    if (!(frequency > 0 && frequency < 20000) || !(volume > 0)) {
        lua_pushinteger(lua, 0);
        return 1;
    }
    Voice *v = NULL;
    for (int i = 0; i < MAX_VOICES && !v; i++)
        if (!voices[i].active)
            v = &voices[i];
    if (!v) {
        v = &voices[0];   /* steal the oldest slot */
        for (int i = 1; i < MAX_VOICES; i++)
            if (voices[i].id < v->id)
                v = &voices[i];
    }
    memset(v, 0, sizeof *v);
    v->active = 1;
    v->wave = wave;
    v->step = frequency / OUT_RATE;
    v->volume = (float)(volume > 1 ? 1 : volume);
    v->attack = per_frame(attack);
    v->level = v->attack > 0 ? 0 : 1;
    v->decay = per_frame(decay) * (float)(1 - sustain);
    v->sustain = (float)(sustain < 0 ? 0 : sustain > 1 ? 1 : sustain);
    v->release = release > 0 ? per_frame(release) : 1;
    v->hold = seconds < 0 ? -1 : (int64_t)(seconds * OUT_RATE);
    v->noise = 0x12345678u;
    v->id = next_voice_id++;
    lua_pushinteger(lua, v->id);
    return 1;
}

static int voice_stop(lua_State *lua)
{
    lua_Integer id = luaL_checkinteger(lua, 1);
    for (int i = 0; i < MAX_VOICES; i++)
        if (voices[i].active && voices[i].id == id)
            voices[i].released = 1;
    return 0;
}

static int voice_playing(lua_State *lua)
{
    lua_Integer id = luaL_checkinteger(lua, 1);
    int on = 0;
    for (int i = 0; i < MAX_VOICES; i++)
        if (voices[i].active && voices[i].id == id)
            on = 1;
    lua_pushboolean(lua, on);
    return 1;
}

void lua_sound_mix(int32_t *mix, unsigned frames)
{
    mix_voices(mix, frames);
    for (int i = 0; i < playing_count; i++) {
        LPlayer *p = playing[i];
        if (!p->playing || p->paused)
            continue;
        if (p->file)
            mix_file(p, mix, frames);
        else
            mix_sample(p, mix, frames);
    }
}

int lua_sound_active(void)
{
    if (voices_active())
        return 1;
    for (int i = 0; i < playing_count; i++)
        if (playing[i]->playing && !playing[i]->paused)
            return 1;
    return 0;
}

void lua_sound_callbacks(void)
{
    if (!root)
        return;
    for (int i = 0; i < playing_count;) {
        LPlayer *p = playing[i];
        if (!p->finished) {
            i++;
            continue;
        }
        p->finished = 0;
        unlist(p);      /* swaps the last one into i */
        int self = p->self_ref;
        p->self_ref = LUA_NOREF;
        if (p->finish_ref != LUA_NOREF) {
            lua_rawgeti(root, LUA_REGISTRYINDEX, p->finish_ref);
            lua_getfield(root, LUA_REGISTRYINDEX, REG_PLAYERS);
            lua_pushlightuserdata(root, p);
            lua_rawget(root, -2);
            lua_remove(root, -2);
            lua_rawgeti(root, LUA_REGISTRYINDEX, p->finish_arg_ref);
            if (lua_pcall(root, 2, 0, 0) != LUA_OK)
                lua_pop(root, 1);
        }
        luaL_unref(root, LUA_REGISTRYINDEX, self);
    }
}

void lua_sound_reset(void)
{
    memset(voices, 0, sizeof voices);
    playing_count = 0;
    root = NULL;
}

/* ---- samples ---------------------------------------------------------------- */
static LSample *check_sample(lua_State *lua, int k) { return luaL_checkudata(lua, k, REG_SAMPLE); }

static LSample *push_sample(lua_State *lua)
{
    LSample *s = lua_newuserdata(lua, sizeof *s);
    memset(s, 0, sizeof *s);
    s->channels = 1;
    s->rate = 44100;
    luaL_setmetatable(lua, REG_SAMPLE);
    return s;
}

static int sample_new(lua_State *lua)
{
    if (lua_type(lua, 1) == LUA_TNUMBER) {
        /* sample.new(seconds, [format]): a silent buffer. */
        double seconds = luaL_checknumber(lua, 1);
        int format = (int)luaL_optinteger(lua, 2, 2);
        LSample *s = push_sample(lua);
        s->channels = format & 1 ? 2 : 1;
        if (seconds > 0 && seconds < 600) {
            s->frames = (uint32_t)(seconds * s->rate);
            s->pcm = calloc((size_t)s->frames * (size_t)s->channels, sizeof *s->pcm);
            if (!s->pcm)
                s->frames = 0;
        }
        return 1;
    }
    const char *path = luaL_checkstring(lua, 1);
    LSample *s = push_sample(lua);
    /* A missing file gives a silent sample: games call methods on it
     * without checking, as they could on the silent stubs before. */
    if (sound_load_pcm(path, &s->pcm, &s->frames, &s->channels, &s->rate) != 0) {
        s->pcm = NULL;
        s->frames = 0;
        lua_pushfstring(lua, "could not load sample %s", path);
        return 2;
    }
    return 1;
}

static int sample_gc(lua_State *lua)
{
    LSample *s = check_sample(lua, 1);
    free(s->pcm);
    s->pcm = NULL;
    s->frames = 0;
    return 0;
}

static int sample_load(lua_State *lua)
{
    LSample *s = check_sample(lua, 1);
    int16_t *pcm;
    uint32_t frames;
    int channels, rate;
    int ok = sound_load_pcm(luaL_checkstring(lua, 2), &pcm, &frames, &channels, &rate) == 0;
    if (ok) {
        free(s->pcm);
        s->pcm = pcm;
        s->frames = frames;
        s->channels = channels;
        s->rate = rate;
    }
    lua_pushboolean(lua, ok);
    return 1;
}

static int sample_length(lua_State *lua)
{
    LSample *s = check_sample(lua, 1);
    lua_pushnumber(lua, s->rate ? (double)s->frames / s->rate : 0);
    return 1;
}

static int sample_rate(lua_State *lua)
{
    lua_pushinteger(lua, check_sample(lua, 1)->rate);
    return 1;
}

static int sample_format(lua_State *lua)
{
    lua_pushinteger(lua, check_sample(lua, 1)->channels == 2 ? 3 : 2);  /* 16-bit mono/stereo */
    return 1;
}

static int sample_subsample(lua_State *lua)
{
    LSample *s = check_sample(lua, 1);
    lua_Integer a = luaL_checkinteger(lua, 2), b = luaL_checkinteger(lua, 3);
    if (a < 0)
        a = 0;
    if (b > (lua_Integer)s->frames)
        b = s->frames;
    LSample *sub = push_sample(lua);
    sub->channels = s->channels;
    sub->rate = s->rate;
    if (b > a && s->pcm) {
        sub->frames = (uint32_t)(b - a);
        sub->pcm = malloc((size_t)sub->frames * (size_t)sub->channels * sizeof *sub->pcm);
        if (sub->pcm)
            memcpy(sub->pcm, s->pcm + (size_t)a * (size_t)s->channels,
                   (size_t)sub->frames * (size_t)sub->channels * sizeof *sub->pcm);
        else
            sub->frames = 0;
    }
    return 1;
}

static int sample_true(lua_State *lua)
{
    lua_pushboolean(lua, 1);
    return 1;
}

/* ---- players ---------------------------------------------------------------- */
static LPlayer *new_player(lua_State *lua, int file)
{
    LPlayer *p = lua_newuserdata(lua, sizeof *p);
    memset(p, 0, sizeof *p);
    p->file = file;
    p->rate = 1.0;
    p->left = p->right = 1.0f;
    p->repeat = 1;
    p->sample_ref = p->finish_ref = p->finish_arg_ref = p->self_ref = LUA_NOREF;
    luaL_setmetatable(lua, file ? REG_FILEPLAYER : REG_SAMPLEPLAYER);
    lua_getfield(lua, LUA_REGISTRYINDEX, REG_PLAYERS);
    lua_pushlightuserdata(lua, p);
    lua_pushvalue(lua, -3);
    lua_rawset(lua, -3);
    lua_pop(lua, 1);
    root = lua;
    return p;
}

static LPlayer *check_player(lua_State *lua)
{
    LPlayer *p = luaL_testudata(lua, 1, REG_SAMPLEPLAYER);
    if (!p)
        p = luaL_checkudata(lua, 1, REG_FILEPLAYER);
    return p;
}

static void set_sample(lua_State *lua, LPlayer *p, int k)
{
    luaL_unref(lua, LUA_REGISTRYINDEX, p->sample_ref);
    p->sample_ref = LUA_NOREF;
    p->sample = luaL_testudata(lua, k, REG_SAMPLE);
    lua_pushvalue(lua, k);
    p->sample_ref = luaL_ref(lua, LUA_REGISTRYINDEX);   /* any value: tables from the PDZ too */
    p->pos = 0;
}

static int sampleplayer_new(lua_State *lua)
{
    if (lua_type(lua, 1) == LUA_TSTRING) {
        lua_pushcfunction(lua, sample_new);
        lua_pushvalue(lua, 1);
        lua_call(lua, 1, 1);
        lua_replace(lua, 1);
    }
    LPlayer *p = new_player(lua, 0);
    if (!lua_isnoneornil(lua, 1))
        set_sample(lua, p, 1);
    return 1;
}

static int player_gc(lua_State *lua)
{
    LPlayer *p = check_player(lua);
    unlist(p);
    sound_stream_close(p->stream);
    p->stream = NULL;
    luaL_unref(lua, LUA_REGISTRYINDEX, p->sample_ref);
    luaL_unref(lua, LUA_REGISTRYINDEX, p->finish_ref);
    luaL_unref(lua, LUA_REGISTRYINDEX, p->finish_arg_ref);
    p->sample_ref = p->finish_ref = p->finish_arg_ref = LUA_NOREF;
    return 0;
}

static int player_play(lua_State *lua)
{
    LPlayer *p = check_player(lua);
    lua_Integer repeat = luaL_optinteger(lua, 2, 1);
    if (!p->file && lua_isnumber(lua, 3))
        p->rate = lua_tonumber(lua, 3);
    int ok = p->file ? p->stream != NULL : p->sample && p->sample->frames;
    if (ok) {
        p->repeat = repeat < 0 ? 1 : (int)repeat;
        if (!p->paused) {
            if (p->file) {
                if (!p->playing) {
                    sound_stream_rewind(p->stream);
                    p->played = 0;
                    p->frac = 1.0;
                    p->next[0] = p->next[1] = 0;
                }
            } else {
                p->pos = p->rate >= 0 ? p->range_start : (p->range_end ? p->range_end : p->sample->frames) - 1;
            }
        }
        p->playing = 1;
        p->paused = 0;
        p->finished = 0;
        start(p);
    }
    lua_pushboolean(lua, ok);
    return 1;
}

static int player_stop(lua_State *lua)
{
    LPlayer *p = check_player(lua);
    if (p->playing) {
        p->finished = 1;
        start(p);   /* for the callback */
    }
    p->playing = p->paused = 0;
    p->pos = 0;
    return 0;
}

static int player_pause(lua_State *lua)
{
    LPlayer *p = check_player(lua);
    if (p->playing)
        p->paused = 1;
    return 0;
}

static int player_set_paused(lua_State *lua)
{
    LPlayer *p = check_player(lua);
    if (p->playing)
        p->paused = lua_toboolean(lua, 2);
    return 0;
}

static int player_is_playing(lua_State *lua)
{
    LPlayer *p = check_player(lua);
    lua_pushboolean(lua, p->playing && !p->paused);
    return 1;
}

static int player_set_volume(lua_State *lua)
{
    LPlayer *p = check_player(lua);
    float l = (float)luaL_checknumber(lua, 2);
    float r = (float)luaL_optnumber(lua, 3, l);
    double fade = luaL_optnumber(lua, 4, 0);
    l = l < 0 ? 0 : l > 1 ? 1 : l;
    r = r < 0 ? 0 : r > 1 ? 1 : r;
    if (p->file && fade > 0) {
        p->fade_left = l;
        p->fade_right = r;
        p->fade_frames = (uint32_t)(fade * OUT_RATE);
    } else {
        p->left = l;
        p->right = r;
        p->fade_frames = 0;
    }
    return 0;
}

static int player_get_volume(lua_State *lua)
{
    LPlayer *p = check_player(lua);
    lua_pushnumber(lua, p->left);
    lua_pushnumber(lua, p->right);
    return 2;
}

static int player_set_rate(lua_State *lua)
{
    check_player(lua)->rate = luaL_checknumber(lua, 2);
    return 0;
}

static int player_get_rate(lua_State *lua)
{
    lua_pushnumber(lua, check_player(lua)->rate);
    return 1;
}

static int player_set_finish(lua_State *lua)
{
    LPlayer *p = check_player(lua);
    luaL_unref(lua, LUA_REGISTRYINDEX, p->finish_ref);
    luaL_unref(lua, LUA_REGISTRYINDEX, p->finish_arg_ref);
    p->finish_ref = p->finish_arg_ref = LUA_NOREF;
    if (lua_isfunction(lua, 2)) {
        lua_pushvalue(lua, 2);
        p->finish_ref = luaL_ref(lua, LUA_REGISTRYINDEX);
        lua_pushvalue(lua, 3);
        p->finish_arg_ref = luaL_ref(lua, LUA_REGISTRYINDEX);
    }
    return 0;
}

static int player_length(lua_State *lua)
{
    LPlayer *p = check_player(lua);
    double seconds = 0;
    if (p->file && p->stream)
        seconds = (double)sound_stream_total(p->stream) / sound_stream_rate(p->stream);
    else if (!p->file && p->sample && p->sample->rate)
        seconds = (double)p->sample->frames / p->sample->rate;
    lua_pushnumber(lua, seconds);
    return 1;
}

static int player_offset(lua_State *lua)
{
    LPlayer *p = check_player(lua);
    double seconds = 0;
    if (p->file && p->stream)
        seconds = (double)p->played / sound_stream_rate(p->stream);
    else if (!p->file && p->sample && p->sample->rate)
        seconds = p->pos / p->sample->rate;
    lua_pushnumber(lua, seconds);
    return 1;
}

static int player_set_offset(lua_State *lua)
{
    LPlayer *p = check_player(lua);
    double seconds = luaL_checknumber(lua, 2);
    if (seconds < 0)
        seconds = 0;
    if (p->file && p->stream) {
        uint64_t target = (uint64_t)(seconds * sound_stream_rate(p->stream));
        sound_stream_rewind(p->stream);
        p->played = 0;
        int16_t frame[2];
        while (p->played < target && sound_stream_next(p->stream, frame))
            p->played++;
        p->frac = 1.0;
    } else if (!p->file && p->sample) {
        p->pos = seconds * p->sample->rate;
    }
    return 0;
}

static int player_set_sample(lua_State *lua)
{
    set_sample(lua, luaL_checkudata(lua, 1, REG_SAMPLEPLAYER), 2);
    return 0;
}

static int player_get_sample(lua_State *lua)
{
    LPlayer *p = luaL_checkudata(lua, 1, REG_SAMPLEPLAYER);
    lua_rawgeti(lua, LUA_REGISTRYINDEX, p->sample_ref);
    return 1;
}

static int player_set_range(lua_State *lua)
{
    LPlayer *p = luaL_checkudata(lua, 1, REG_SAMPLEPLAYER);
    lua_Integer a = luaL_checkinteger(lua, 2), b = luaL_checkinteger(lua, 3);
    p->range_start = a > 0 ? (uint32_t)a : 0;
    p->range_end = b > 0 ? (uint32_t)b : 0;
    return 0;
}

static int player_copy(lua_State *lua)
{
    LPlayer *p = luaL_checkudata(lua, 1, REG_SAMPLEPLAYER);
    LPlayer *q = new_player(lua, 0);
    q->rate = p->rate;
    q->left = p->left;
    q->right = p->right;
    lua_rawgeti(lua, LUA_REGISTRYINDEX, p->sample_ref);
    set_sample(lua, q, lua_gettop(lua));
    lua_pop(lua, 1);
    return 1;
}

static int sample_play(lua_State *lua)
{
    check_sample(lua, 1);
    lua_settop(lua, 3);     /* sample, repeat, rate */
    LPlayer *p = new_player(lua, 0);
    int player = lua_gettop(lua);
    set_sample(lua, p, 1);
    lua_pushcfunction(lua, player_play);
    lua_pushvalue(lua, player);
    lua_pushvalue(lua, 2);
    lua_pushvalue(lua, 3);
    lua_call(lua, 3, 1);
    if (lua_toboolean(lua, -1)) {
        lua_pushvalue(lua, player);
        p->self_ref = luaL_ref(lua, LUA_REGISTRYINDEX);
    }
    return 1;
}

static int fileplayer_load(lua_State *lua)
{
    LPlayer *p = luaL_checkudata(lua, 1, REG_FILEPLAYER);
    SoundStream *st = sound_stream_open(luaL_checkstring(lua, 2));
    if (st) {
        sound_stream_close(p->stream);
        p->stream = st;
        p->playing = p->paused = 0;
        p->played = 0;
    }
    lua_pushboolean(lua, st != NULL);
    return 1;
}

static int fileplayer_new(lua_State *lua)
{
    int path = lua_type(lua, 1) == LUA_TSTRING;
    new_player(lua, 1);
    if (path) {
        int self = lua_gettop(lua);
        lua_pushcfunction(lua, fileplayer_load);
        lua_pushvalue(lua, self);
        lua_pushvalue(lua, 1);
        lua_call(lua, 2, 1);
        int ok = lua_toboolean(lua, -1);
        lua_pop(lua, 1);
        if (!ok) {
            /* The SDK returns nil; keep a silent player instead, since
             * games often don't check (it was always silent before). */
            lua_pushfstring(lua, "could not open %s", lua_tostring(lua, 1));
            return 2;
        }
    }
    return 1;
}

static int nothing(lua_State *lua) { (void)lua; return 0; }

static int false_result(lua_State *lua)
{
    lua_pushboolean(lua, 0);
    return 1;
}

static int is_looping(lua_State *lua)
{
    lua_pushboolean(lua, check_player(lua)->repeat == 0);
    return 1;
}

static int set_loop(lua_State *lua)
{
    LPlayer *p = check_player(lua);
    p->repeat = lua_toboolean(lua, 2) ? 0 : 1;
    return 0;
}

static void class(lua_State *lua, const char *reg, const luaL_Reg *methods, lua_CFunction gc)
{
    luaL_newmetatable(lua, reg);
    lua_newtable(lua);
    luaL_setfuncs(lua, methods, 0);
    lua_setfield(lua, -2, "__index");
    lua_pushcfunction(lua, gc);
    lua_setfield(lua, -2, "__gc");
    lua_pop(lua, 1);
}

static void constructor(lua_State *lua, const char *name, lua_CFunction fn)
{
    lua_newtable(lua);
    lua_pushcfunction(lua, fn);
    lua_setfield(lua, -2, "new");
    lua_setfield(lua, -2, name);
}

void lua_sound_install(lua_State *lua)
{
    static const luaL_Reg sample_methods[] = {
        {"load", sample_load}, {"getLength", sample_length}, {"getSampleRate", sample_rate},
        {"getFormat", sample_format}, {"getSubsample", sample_subsample}, {"play", sample_play},
        {"playAt", sample_play}, {"decompress", sample_true}, {"setVolume", nothing},
        {NULL, NULL},
    };
    static const luaL_Reg sampleplayer_methods[] = {
        {"play", player_play}, {"playAt", player_play}, {"stop", player_stop},
        {"isPlaying", player_is_playing}, {"setPaused", player_set_paused},
        {"setVolume", player_set_volume}, {"getVolume", player_get_volume},
        {"setRate", player_set_rate}, {"getRate", player_get_rate},
        {"setSample", player_set_sample}, {"getSample", player_get_sample},
        {"getLength", player_length}, {"setOffset", player_set_offset},
        {"getOffset", player_offset}, {"setPlayRange", player_set_range},
        {"setFinishCallback", player_set_finish}, {"setLoopCallback", nothing},
        {"copy", player_copy}, {"setRateModulator", nothing},
        {"setLoop", set_loop}, {"isLooping", is_looping},
        {NULL, NULL},
    };
    static const luaL_Reg fileplayer_methods[] = {
        {"load", fileplayer_load}, {"play", player_play}, {"stop", player_stop},
        {"pause", player_pause}, {"isPlaying", player_is_playing},
        {"setVolume", player_set_volume}, {"getVolume", player_get_volume},
        {"setRate", player_set_rate}, {"getRate", player_get_rate},
        {"getLength", player_length}, {"setOffset", player_set_offset},
        {"getOffset", player_offset}, {"setFinishCallback", player_set_finish},
        {"setStopOnUnderrun", nothing}, {"didUnderrun", false_result},
        {"setBufferSize", nothing}, {"setLoopRange", nothing}, {"setLoopCallback", nothing},
        {"setRateModulator", nothing}, {"setLoop", set_loop}, {"isLooping", is_looping},
        {NULL, NULL},
    };
    lua_newtable(lua);
    lua_newtable(lua);
    lua_pushstring(lua, "v");
    lua_setfield(lua, -2, "__mode");
    lua_setmetatable(lua, -2);
    lua_setfield(lua, LUA_REGISTRYINDEX, REG_PLAYERS);
    class(lua, REG_SAMPLE, sample_methods, sample_gc);
    class(lua, REG_SAMPLEPLAYER, sampleplayer_methods, player_gc);
    class(lua, REG_FILEPLAYER, fileplayer_methods, player_gc);
    constructor(lua, "sample", sample_new);
    constructor(lua, "sampleplayer", sampleplayer_new);
    constructor(lua, "fileplayer", fileplayer_new);
    root = lua;
    playing_count = 0;
    memset(voices, 0, sizeof voices);
    lua_pushcfunction(lua, voice_start);
    lua_setfield(lua, -2, "_q2voice");
    lua_pushcfunction(lua, voice_stop);
    lua_setfield(lua, -2, "_q2voiceOff");
    lua_pushcfunction(lua, voice_playing);
    lua_setfield(lua, -2, "_q2voicePlaying");
}

/* MMDSP for Windows (FM local synthesis / MIDI output, selectable;
 * USB MIDI keyboard IN plays the local FM synth, or forwards to MIDI out)
 * Scan a folder tree for X68000 MDX files and play them either with a
 * self-written OPM-style 4-operator FM synth using the MDX file's own
 * voice data, or to a MIDI output (USB MIDI / Roland SC-8850).
 * Interface inspired by gaolay's MMDSP
 * (Multi Music status Displayer / Selector / Player) for X68000:
 * file selector + per-channel status + spectrum-style level bars.
 * MDX parsing written from the public MDX format description
 * (MXDRV MML binary format; see vampirefrog/mdxtools docs/MDX.md).
 * No original MMDSP or mdxtools code is included.  The FM synth is an
 * approximation written for this player, not cycle-accurate YM2151
 * emulation; envelope rates and modulation depth are musical estimates.
 */
#define _WIN32_WINNT 0x0601
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shellapi.h>
#endif

#define MAX_TRACKS 16
#define FM_TRACKS 8

/* ---------------- MDX core (platform independent) ---------------- */

typedef void (*MidiFn)(void *ctx, int status, int d1, int d2);

typedef struct {
    uint8_t *data;          /* owned mutable copy (repeat counters) */
    size_t   len;
    char     title[256];    /* Shift_JIS bytes */
    char     pdx[128];
    int      num_tracks;
    int      voice_off, voice_len;   /* 27-byte OPM voice records */
    int      track_off[MAX_TRACKS];
    int      track_len[MAX_TRACKS];
} Song;

static int be16(const uint8_t *p) { return (p[0] << 8) | p[1]; }
static int be16s(const uint8_t *p) { int v = be16(p); return v >= 32768 ? v - 65536 : v; }

/* Parse header from buf (may be only the head of the file when file_len > len).
   Returns 0 on success. */
static int song_parse_header(Song *s, const uint8_t *buf, size_t len, size_t file_len)
{
    memset(s, 0, sizeof(*s));
    size_t i;
    int found = 0;
    for (i = 2; i < len; i++) {
        if (buf[i] == 0x1a && buf[i-1] == 0x0a && buf[i-2] == 0x0d) { found = 1; break; }
    }
    if (!found) return -1;
    size_t tlen = i - 2; if (tlen > sizeof(s->title) - 1) tlen = sizeof(s->title) - 1;
    memcpy(s->title, buf, tlen); s->title[tlen] = 0;
    i++; /* past 0x1a */
    size_t pdx_start = i;
    while (i < len && buf[i] != 0) i++;
    if (i >= len) return -2;
    size_t plen = i - pdx_start; if (plen > sizeof(s->pdx) - 1) plen = sizeof(s->pdx) - 1;
    memcpy(s->pdx, buf + pdx_start, plen); s->pdx[plen] = 0;
    i++; /* past NUL */
    size_t base = i;
    if (base + 4 > len) return -3;
    if (base + 7 <= len && buf[base+4] == 'L' && buf[base+5] == 'Z' && buf[base+6] == 'X')
        return -4; /* LZX compressed MDX: unsupported */
    /* offsets: [voice][track0..] relative to base; count from smallest offset */
    int offs[17];
    int min_ofs = 0x7fffffff;
    for (int k = 0; k < 17; k++) {
        if (base + (size_t)k * 2 + 2 > len) { offs[k] = -1; continue; }
        offs[k] = be16(buf + base + k * 2);
        if (k < 10 && offs[k] > 0 && offs[k] < min_ofs) min_ofs = offs[k];
    }
    if (min_ofs == 0x7fffffff) return -5;
    int n = (min_ofs - 2) / 2;
    if (n < 1) n = 1;
    if (n > MAX_TRACKS) n = MAX_TRACKS;
    s->num_tracks = n;
    if (offs[0] > 0 && base + (size_t)offs[0] < file_len) {
        int vend = (int)file_len - (int)base;
        for (int j = 1; j <= n; j++)
            if (offs[j] > offs[0] && offs[j] < vend) vend = offs[j];
        s->voice_off = (int)base + offs[0];
        s->voice_len = vend - offs[0];
    }
    for (int k = 0; k < n; k++) {
        int o = offs[k + 1];
        if (o <= 0 || base + (size_t)o >= file_len) { s->track_off[k] = 0; s->track_len[k] = 0; continue; }
        int end = (int)file_len - (int)base;
        for (int j = 0; j <= n; j++) {
            if (offs[j] > o && offs[j] < end) end = offs[j];
        }
        s->track_off[k] = (int)base + o;
        s->track_len[k] = end - o;
    }
    return 0;
}

typedef struct {
    int used, ended, waiting;
    int pos, end;           /* absolute offsets into Song.data */
    int ticks;              /* ticks until next event */
    int sound_ticks;        /* ticks until note off (staccato) */
    int note;               /* sounding MIDI note, -1 none */
    int pending_note, pending_delay, pending_vel;
    int voice, volume, pan, staccato, detune, key_delay;
    int legato;
    int legato_offset;      /* semitones from sounding note (pitch-bend tie) */
    int portamento;         /* raw rate per tick */
    long porta_accum;
    int loop_done;
    int bend_sent;
    /* pitch LFO */
    int lfo_on, lfo_wave, lfo_period, lfo_amp, lfo_phase, lfo_pitch, lfo_delay, lfo_delay_cnt;
    double pitch_offset;    /* semitones: legato+detune+porta+LFO (FM) */
    int level;              /* UI meter 0..127 */
    int ui_note;
} Track;

/* ---- FM local synthesis (OPM-style, self-written approximation) ---- */
#define FM_SR 44100
typedef struct {
    int dt1, mul, tl, ks, ar, d1r, d2r, rr, d1l, ame, dt2;
} FmOpDef;
typedef struct {
    int present, fl, con, slot;
    FmOpDef op[4];          /* file order M1, M2, C1, C2 */
} FmVoiceDef;
typedef struct {
    double phase, env;
    int stage;              /* 0 attack 1 decay1 2 decay2 3 release 4 off */
} FmOpState;
typedef struct {
    int active, released, note;
    double freq;            /* Hz before pitch_offset */
    double fb1, fb2;        /* feedback history (M1 output) */
    FmVoiceDef v;
    FmOpState op[4];
} FmChan;
typedef struct {
    int active, type;       /* GM drum note number */
    double t, phase, lp, hp_x, hp_y, amp;
    uint32_t rng;
} FmDrum;
typedef struct {
    FmChan ch[FM_TRACKS];
    FmDrum drum[16];
    int drum_next;
    double tick_acc;        /* samples until next MDX tick (FM render) */
} FmState;

typedef struct {
    Song song;
    Track tr[MAX_TRACKS];
    int out_fm;             /* 0 = MIDI output, 1 = FM local synthesis */
    FmVoiceDef voices[256];
    int voice_count;
    FmState fm;
    MidiFn midi; void *midi_ctx;
    int tempo_opm;          /* @t value */
    double bpm;
    long tick_count;
    int ended;
    int loop_setting;       /* -1 endless, else repeats allowed */
    int master_vol;         /* 0..127 */
    int program_map[256];   /* -1 = voice % 128 */
    int drum_map[96];       /* -1 = default table */
    int fade_ticks, fade_total;
    int wait_deadlock;
    long note_ons;
    int note_ons_ch[MAX_TRACKS];
} Player;

static const uint8_t drum_default[16] =
    {36,38,42,46,49,51,45,47,50,39,56,54,55,52,44,37};

static void p_midi(Player *p, int status, int d1, int d2)
{
    if (p->midi) p->midi(p->midi_ctx, status, d1 & 0x7f, d2 & 0x7f);
}
static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static int track_midi_ch(int t) { return t < FM_TRACKS ? t : 9; }

static int volume_to_vel(int vol)
{
    if (vol <= 15) return clampi(18 + vol * 7, 1, 127);
    if (vol >= 128) return clampi(127 - (vol - 128), 1, 127);
    return clampi(vol, 1, 127);
}


/* ---- FM synth engine ---- */
static float fm_sine[4096];
static int fm_sine_ready = 0;
static void fm_init_tables(void)
{
    if (fm_sine_ready) return;
    for (int i = 0; i < 4096; i++)
        fm_sine[i] = (float)sin(i * 6.283185307179586 / 4096.0);
    fm_sine_ready = 1;
}
static double fm_sin(double phase)   /* phase in cycles */
{
    double x = phase - floor(phase);
    double pos = x * 4096.0;
    int i = (int)pos & 4095;
    double frac = pos - (int)pos;
    return fm_sine[i] * (1.0 - frac) + fm_sine[(i + 1) & 4095] * frac;
}
/* envelope rate 0..31 -> per-sample exponential coefficient.
   Attack full-scale time roughly 2ms * 2^((31-r)/2); decay similar scale. */
static double fm_rate_k(int r, double base_ms)
{
    if (r <= 0) return 0.0;
    if (r >= 31) return 1.0;
    double tau_ms = base_ms * pow(2.0, (31 - r) * 0.5);
    double k = 1.0 / (tau_ms * 0.001 * FM_SR);
    return k > 1.0 ? 1.0 : k;
}
static void fm_parse_voices(Player *p)
{
    memset(p->voices, 0, sizeof(p->voices));
    p->voice_count = 0;
    if (!p->song.data || p->song.voice_len < 27) return;
    int n = p->song.voice_len / 27;
    for (int i = 0; i < n; i++) {
        const uint8_t *v = p->song.data + p->song.voice_off + i * 27;
        int id = v[0];
        FmVoiceDef *d = &p->voices[id];
        d->present = 1;
        d->fl = (v[1] >> 3) & 7;
        d->con = v[1] & 7;
        d->slot = v[2] & 15;
        for (int o = 0; o < 4; o++) {
            FmOpDef *op = &d->op[o];
            op->dt1 = (v[3 + o] >> 4) & 7;  op->mul = v[3 + o] & 15;
            op->tl  = v[7 + o] & 127;
            op->ks  = (v[11 + o] >> 6) & 3; op->ar = v[11 + o] & 31;
            op->ame = (v[15 + o] >> 7) & 1; op->d1r = v[15 + o] & 31;
            op->dt2 = (v[19 + o] >> 6) & 3; op->d2r = v[19 + o] & 31;
            op->d1l = (v[23 + o] >> 4) & 15; op->rr = v[23 + o] & 15;
        }
        p->voice_count++;
    }
}
static void fm_all_release(Player *p)
{
    for (int t = 0; t < FM_TRACKS; t++) {
        FmChan *c = &p->fm.ch[t];
        if (c->active && !c->released) {
            c->released = 1;
            for (int o = 0; o < 4; o++) c->op[o].stage = 3;
        }
    }
    for (int i = 0; i < 16; i++) p->fm.drum[i].active = 0;
}
static void fm_note_off(Player *p, int t)
{
    if (t >= FM_TRACKS) return;
    FmChan *c = &p->fm.ch[t];
    if (c->active && !c->released) {
        c->released = 1;
        for (int o = 0; o < 4; o++) c->op[o].stage = 3;
    }
}
static void fm_note_on(Player *p, int t, int note)
{
    fm_init_tables();
    if (t >= FM_TRACKS) {   /* PCM track: simple synthesized drum */
        int idx = note;     /* already mapped to GM drum note by core */
        FmDrum *dr = &p->fm.drum[p->fm.drum_next];
        p->fm.drum_next = (p->fm.drum_next + 1) & 15;
        memset(dr, 0, sizeof(*dr));
        dr->active = 1; dr->type = idx; dr->amp = 0.9;
        dr->rng = 0x1234567u + (uint32_t)(p->tick_count * 2654435761u) + (uint32_t)t * 97u;
        return;
    }
    FmChan *c = &p->fm.ch[t];
    int vid = p->tr[t].voice;
    if (vid >= 0 && vid < 256 && p->voices[vid].present) c->v = p->voices[vid];
    else {  /* no voice data: plain sine-ish fallback voice */
        memset(&c->v, 0, sizeof(c->v));
        c->v.present = 1; c->v.con = 7;
        for (int o = 0; o < 4; o++) {
            c->v.op[o].mul = 1; c->v.op[o].tl = o == 0 ? 0 : 127;
            c->v.op[o].ar = 31; c->v.op[o].d1r = 8; c->v.op[o].rr = 8;
        }
    }
    c->active = 1; c->released = 0; c->note = note;
    c->freq = 440.0 * pow(2.0, (note - 69) / 12.0);
    c->fb1 = c->fb2 = 0;
    for (int o = 0; o < 4; o++) {
        c->op[o].phase = 0;
        c->op[o].env = 0;
        c->op[o].stage = 0;
    }
}
static double fm_op_env_step(FmChan *c, int o, double ks_factor)
{
    FmOpState *st = &c->op[o];
    const FmOpDef *d = &c->v.op[o];
    switch (st->stage) {
    case 0: {   /* attack */
        double k = fm_rate_k(d->ar, 0.7) * ks_factor;
        st->env += (1.0 - st->env) * (k > 1 ? 1 : k);
        if (st->env >= 0.999 || d->ar >= 31) { st->env = 1.0; st->stage = 1; }
        break; }
    case 1: {   /* decay to D1L (3 dB per step) */
        double sustain = d->d1l >= 15 ? 0.0 : pow(10.0, -3.0 * d->d1l / 20.0);
        double k = fm_rate_k(d->d1r, 6.0) * ks_factor;
        st->env += (sustain - st->env) * (k > 1 ? 1 : k);
        if (fabs(st->env - sustain) < 0.001) { st->env = sustain; st->stage = 2; }
        break; }
    case 2: {   /* decay2 toward silence */
        double k = fm_rate_k(d->d2r, 30.0) * ks_factor;
        st->env += (0.0 - st->env) * (k > 1 ? 1 : k);
        if (st->env < 0.0005) { st->env = 0; st->stage = 4; }
        break; }
    case 3: {   /* release */
        double k = fm_rate_k(d->rr * 2 + 1, 6.0) * ks_factor;
        st->env += (0.0 - st->env) * (k > 1 ? 1 : k);
        if (st->env < 0.0005) { st->env = 0; st->stage = 4; }
        break; }
    default: st->env = 0; break;
    }
    return st->env;
}
/* Render one FM voice sample (mono, before pan/gain).  Shared by the
   MDX player channels and the MIDI keyboard voices. */
static double fm_voice_sample(FmChan *c, double pitch_offset)
{
    if (!c->active) return 0;
    double freq = c->freq * pow(2.0, pitch_offset / 12.0);
    double ks_factor = pow(2.0, (c->note - 60) / 36.0);
    /* sequence order for algorithms: M1, C1, M2, C2 = file idx 0,2,1,3 */
    static const int seq[4] = {0, 2, 1, 3};
    double out[4] = {0, 0, 0, 0};
    static const double dt1_cents[8] = {0, 4, 8, 12, 0, -4, -8, -12};
    static const double dt2_ratio[4] = {1.0, 1.4142, 1.6818, 2.0};
    for (int s = 0; s < 4; s++) {
        int o = seq[s];
        const FmOpDef *d = &c->v.op[o];
        double env = fm_op_env_step(c, o, ks_factor * (0.5 + d->ks * 0.5));
        double mul = d->mul == 0 ? 0.5 : d->mul;
        double f = freq * mul * dt2_ratio[d->dt2]
                 * pow(2.0, dt1_cents[d->dt1] / 1200.0);
        double mod = 0;
        switch (c->v.con) {
        case 0: if (s > 0) mod = out[s-1]; break;
        case 1: mod = s == 2 ? out[0] + out[1] : s == 3 ? out[2] : 0; break;
        case 2: mod = s == 1 ? 0 : s == 2 ? out[1] : s == 3 ? out[0] + out[2] : 0; break;
        case 3: mod = s == 1 ? out[0] : s == 2 ? 0 : s == 3 ? out[1] + out[2] : 0; break;
        case 4: mod = (s == 1 || s == 3) ? out[s-1] : 0; break;
        case 5: mod = s > 0 ? out[0] : 0; break;
        case 6: mod = s == 1 ? out[0] : 0; break;
        default: mod = 0; break;
        }
        double phase_mod = mod * 0.45;   /* cycles; ~2.8 rad max index */
        if (s == 0 && c->v.fl > 0)
            phase_mod += (c->fb1 + c->fb2) * 0.5 * c->v.fl * 0.09;
        double tl_amp = pow(10.0, -0.75 * d->tl / 20.0);
        out[s] = fm_sin(c->op[o].phase + phase_mod) * env * tl_amp;
        c->op[o].phase += f / FM_SR;
        if (c->op[o].phase > 1e6) c->op[o].phase -= floor(c->op[o].phase);
    }
    c->fb2 = c->fb1; c->fb1 = out[0];
    double y;
    switch (c->v.con) {
    case 4: y = (out[1] + out[3]) * 0.7; break;
    case 5: y = (out[1] + out[2] + out[3]) * 0.55; break;
    case 6: y = (out[1] + out[2] + out[3]) * 0.55; break;
    case 7: y = (out[0] + out[1] + out[2] + out[3]) * 0.45; break;
    default: y = out[3]; break;
    }
    int alive = 0;
    for (int o = 0; o < 4; o++) if (c->op[o].stage != 4) alive = 1;
    if (!alive) c->active = 0;
    return y;
}
static double fm_chan_sample(Player *p, int t)
{
    return fm_voice_sample(&p->fm.ch[t], p->tr[t].pitch_offset);
}
static double fm_drum_sample(FmDrum *dr)
{
    if (!dr->active) return 0;
    dr->rng = dr->rng * 1664525u + 1013904223u;
    double noise = ((dr->rng >> 9) & 0x7fff) / 16383.5 - 1.0;
    dr->t += 1.0 / FM_SR;
    double y = 0, dur = 0.3;
    switch (dr->type) {
    case 36: case 35: {  /* kick */
        double f = 45 + 90 * exp(-dr->t * 55);
        dr->phase += f / FM_SR;
        y = fm_sin(dr->phase) * exp(-dr->t * 16);
        dur = 0.35; break; }
    case 38: case 39: case 40: {  /* snare / clap */
        dr->lp += (noise - dr->lp) * 0.45;
        dr->phase += 190.0 / FM_SR;
        y = (dr->lp * 0.8 + fm_sin(dr->phase) * 0.5 * exp(-dr->t * 45))
          * exp(-dr->t * 22);
        dur = 0.3; break; }
    case 42: case 44: case 46: {  /* hats */
        double hp = noise - dr->hp_x + 0.92 * dr->hp_y;
        dr->hp_x = noise; dr->hp_y = hp;
        double dec = dr->type == 46 ? 9 : 55;
        y = hp * 0.5 * exp(-dr->t * dec);
        dur = dr->type == 46 ? 0.7 : 0.15; break; }
    case 49: case 52: case 55: case 57: {  /* crash / splash */
        double hp = noise - dr->hp_x + 0.94 * dr->hp_y;
        dr->hp_x = noise; dr->hp_y = hp;
        y = hp * 0.55 * exp(-dr->t * 3.2);
        dur = 1.6; break; }
    case 51: case 53: case 59: {  /* ride */
        double hp = noise - dr->hp_x + 0.9 * dr->hp_y;
        dr->hp_x = noise; dr->hp_y = hp;
        dr->phase += 6200.0 / FM_SR;
        y = (hp * 0.3 + fm_sin(dr->phase) * 0.12) * exp(-dr->t * 7);
        dur = 0.9; break; }
    case 45: case 47: case 48: case 50: {  /* toms */
        double base = dr->type == 45 ? 110 : dr->type == 47 ? 140 :
                      dr->type == 48 ? 165 : 190;
        double f = base * (0.7 + 0.5 * exp(-dr->t * 30));
        dr->phase += f / FM_SR;
        y = fm_sin(dr->phase) * exp(-dr->t * 11);
        dur = 0.5; break; }
    case 56: {  /* cowbell */
        dr->phase += 540.0 / FM_SR;
        y = (fm_sin(dr->phase) + 0.6 * fm_sin(dr->phase * 1.48)) * 0.5
          * exp(-dr->t * 14);
        dur = 0.4; break; }
    case 54: {  /* tambourine */
        double hp = noise - dr->hp_x + 0.93 * dr->hp_y;
        dr->hp_x = noise; dr->hp_y = hp;
        y = hp * 0.45 * exp(-dr->t * 18);
        dur = 0.35; break; }
    default: {  /* stick / click / other */
        dr->lp += (noise - dr->lp) * 0.3;
        y = dr->lp * exp(-dr->t * 70);
        dur = 0.12; break; }
    }
    if (dr->t > dur) dr->active = 0;
    return y * dr->amp;
}

/* ---- MIDI keyboard voices (USB MIDI IN -> local FM, or forward) ---- */
#define KB_VOICES 16
#define KB_PRESETS 4
typedef struct {
    int active, held, note, channel, vel;
    unsigned long age;
    double gain;
    FmChan c;
} KbVoice;
typedef struct {
    KbVoice v[KB_VOICES];
    int preset;             /* 0 EP 1 Brass 2 Pad 3 Lead */
    int sustain;            /* CC64 pedal down */
    double bend_semi;       /* pitch bend, +-2 semitones */
    unsigned long age_next;
    int last_note, last_vel;
    long note_ons;
} KbState;

static void kb_op(FmVoiceDef *v, int o, int mul, int tl, int ar,
                  int d1r, int d1l, int d2r, int rr, int dt1)
{
    FmOpDef *op = &v->op[o];
    op->mul = mul; op->tl = tl; op->ar = ar; op->d1r = d1r;
    op->d1l = d1l; op->d2r = d2r; op->rr = rr; op->dt1 = dt1;
    op->ks = 1; op->ame = 0; op->dt2 = 0;
}
/* Hand-written OPM-style presets.  Operator file order M1,M2,C1,C2.
   Held notes sustain (d2r=0) except the EP, which decays gently. */
static void kb_preset_voice(int preset, FmVoiceDef *v)
{
    memset(v, 0, sizeof(*v));
    v->present = 1; v->slot = 15;
    switch (preset & 3) {
    case 0: /* FM E.Piano: two modulator->carrier pairs (con 4) */
        v->con = 4; v->fl = 3;
        kb_op(v, 0, 1, 26, 31, 16,  9, 3, 12, 0);   /* M1 */
        kb_op(v, 1, 2, 34, 31, 20, 11, 4, 12, 0);   /* M2 octave shimmer */
        kb_op(v, 2, 1,  2, 31, 10,  5, 2, 12, 0);   /* C1 */
        kb_op(v, 3, 1, 10, 31, 12,  7, 3, 12, 0);   /* C2 */
        break;
    case 1: /* FM Brass: serial operators, soft attack, full sustain */
        v->con = 0; v->fl = 4;
        kb_op(v, 0, 1, 20, 27, 10, 4, 0, 12, 0);
        kb_op(v, 1, 1, 24, 28, 10, 4, 0, 12, 0);
        kb_op(v, 2, 1, 16, 28,  9, 3, 0, 12, 0);
        kb_op(v, 3, 1,  0, 27,  8, 2, 0, 12, 0);
        break;
    case 2: /* FM Pad: one modulator, three detuned carriers (con 5) */
        v->con = 5; v->fl = 1;
        kb_op(v, 0, 1, 30, 22,  8, 4, 0, 8, 0);    /* M1 modulator */
        kb_op(v, 1, 1,  6, 20,  7, 2, 0, 8, 5);    /* M2 carrier -4 cents */
        kb_op(v, 2, 1, 10, 20,  7, 2, 0, 8, 1);    /* C1 carrier +4 cents */
        kb_op(v, 3, 1,  2, 20,  7, 2, 0, 8, 0);    /* C2 carrier */
        break;
    default: /* FM Lead: bright, fast attack, full sustain */
        v->con = 2; v->fl = 5;
        kb_op(v, 0, 1, 22, 31, 12, 5, 0, 13, 0);
        kb_op(v, 1, 2, 28, 31, 14, 7, 0, 13, 0);
        kb_op(v, 2, 1, 20, 31, 12, 5, 0, 13, 0);
        kb_op(v, 3, 1,  0, 31, 10, 2, 0, 13, 0);
        break;
    }
}
static void kb_init(KbState *k)
{
    memset(k, 0, sizeof(*k));
    k->preset = 0; k->last_note = -1;
}
static void kb_voice_release(KbVoice *v)
{
    if (v->active && !v->c.released) {
        v->c.released = 1;
        for (int o = 0; o < 4; o++) v->c.op[o].stage = 3;
    }
}
static void kb_note_off(KbState *k, int channel, int note);
static void kb_note_on(KbState *k, int channel, int note, int vel)
{
    if (vel <= 0) { /* note-on velocity 0 is note-off */
        kb_note_off(k, channel, note);
        return;
    }
    fm_init_tables();
    KbVoice *pick = NULL;
    for (int i = 0; i < KB_VOICES; i++)
        if (k->v[i].active && k->v[i].note == note && k->v[i].channel == channel)
            pick = &k->v[i];
    if (!pick)
        for (int i = 0; i < KB_VOICES; i++)
            if (!k->v[i].active) { pick = &k->v[i]; break; }
    if (!pick) { /* steal the oldest released voice, else the oldest */
        unsigned long best = ~0UL;
        for (int i = 0; i < KB_VOICES; i++)
            if (k->v[i].c.released && k->v[i].age < best) { best = k->v[i].age; pick = &k->v[i]; }
        if (!pick) {
            best = ~0UL;
            for (int i = 0; i < KB_VOICES; i++)
                if (k->v[i].age < best) { best = k->v[i].age; pick = &k->v[i]; }
        }
    }
    memset(pick, 0, sizeof(*pick));
    pick->active = 1; pick->held = 1;
    pick->note = note; pick->channel = channel; pick->vel = vel;
    pick->age = ++k->age_next;
    pick->gain = 0.50 * pow(vel / 127.0, 1.4);   /* velocity -> volume */
    kb_preset_voice(k->preset, &pick->c.v);
    pick->c.active = 1; pick->c.released = 0; pick->c.note = note;
    pick->c.freq = 440.0 * pow(2.0, (note - 69) / 12.0);
    k->last_note = note; k->last_vel = vel; k->note_ons++;
}
static void kb_note_off(KbState *k, int channel, int note)
{
    for (int i = 0; i < KB_VOICES; i++) {
        KbVoice *v = &k->v[i];
        if (v->active && v->note == note && v->channel == channel) {
            v->held = 0;
            if (!k->sustain) kb_voice_release(v);  /* pedal holds it */
        }
    }
}
static void kb_all_off(KbState *k)
{
    k->sustain = 0; k->bend_semi = 0;
    for (int i = 0; i < KB_VOICES; i++) {
        k->v[i].held = 0;
        kb_voice_release(&k->v[i]);
    }
}
static double kb_sample(KbState *k)
{
    double y = 0;
    for (int i = 0; i < KB_VOICES; i++) {
        KbVoice *v = &k->v[i];
        if (!v->active) continue;
        y += fm_voice_sample(&v->c, k->bend_semi) * v->gain;
        if (!v->c.active) v->active = 0;
    }
    return y;
}
/* Route one incoming channel message.  FM mode plays it locally;
   MIDI mode forwards it unchanged to the selected MIDI output
   (SC-8850 / MT-32).  Returns 1 on note-on (for the UI note label). */
static int kb_route(KbState *k, int out_fm, int status, int d1, int d2,
                    MidiFn fwd, void *fwd_ctx)
{
    int type = status & 0xf0, channel = status & 0x0f;
    if (!out_fm) {
        if (fwd && type >= 0x80 && type <= 0xe0)
            fwd(fwd_ctx, status, d1 & 0x7f, d2 & 0x7f);
        if (type == 0x90 && d2 > 0) {
            k->last_note = d1; k->last_vel = d2; k->note_ons++;
            return 1;
        }
        return 0;
    }
    switch (type) {
    case 0x90: kb_note_on(k, channel, d1, d2); return d2 > 0;
    case 0x80: kb_note_off(k, channel, d1); return 0;
    case 0xb0:
        if (d1 == 64) {                     /* sustain pedal */
            int down = d2 >= 64;
            if (k->sustain && !down)
                for (int i = 0; i < KB_VOICES; i++)
                    if (k->v[i].active && !k->v[i].held)
                        kb_voice_release(&k->v[i]);
            k->sustain = down;
        } else if (d1 == 120 || d1 == 123) kb_all_off(k);
        return 0;
    case 0xe0: {                            /* pitch bend +-2 semitones */
        int v = ((d2 & 0x7f) << 7) | (d1 & 0x7f);
        k->bend_semi = (v - 8192) / 8192.0 * 2.0;
        return 0; }
    case 0xc0:                              /* program 0..3 = FM preset */
        if (d1 < KB_PRESETS) k->preset = d1;
        return 0;
    default: return 0;
    }
}
/* Keyboard-only render (no MDX playing): stereo 16-bit, tanh limited. */
static void kb_render(KbState *k, int16_t *out, int frames, int master_vol)
{
    fm_init_tables();
    double master = master_vol / 127.0;
    for (int i = 0; i < frames; i++) {
        double y = tanh(kb_sample(k) * master * 0.9);
        out[i * 2] = out[i * 2 + 1] = (int16_t)(y * 30000);
    }
}

/* Render stereo 16-bit frames. Master volume and fade applied here.
   Keyboard voices (kb, may be NULL) mix in before the limiter, so
   playing along with an MDX in FM mode works too. */
static void fm_render_kb(Player *p, KbState *kb, int16_t *out, int frames)
{
    fm_init_tables();
    double master = p->master_vol / 127.0;
    if (p->fade_total > 0) master *= (double)p->fade_ticks / p->fade_total;
    for (int i = 0; i < frames; i++) {
        double l = 0, r = 0;
        for (int t = 0; t < FM_TRACKS; t++) {
            if (!p->fm.ch[t].active) continue;
            Track *tr = &p->tr[t];
            if (tr->pan == 0) { fm_chan_sample(p, t); continue; }
            double g = pow(volume_to_vel(tr->volume) / 127.0, 1.2) * 0.30;
            double y = fm_chan_sample(p, t) * g;
            if (tr->pan == 1) l += y;
            else if (tr->pan == 2) r += y;
            else { l += y * 0.85; r += y * 0.85; }
        }
        double dr = 0;
        for (int d = 0; d < 16; d++) dr += fm_drum_sample(&p->fm.drum[d]);
        l += dr * 0.40; r += dr * 0.40;
        if (kb) { double ky = kb_sample(kb); l += ky; r += ky; }
        double sl = tanh(l * master * 0.9), sr = tanh(r * master * 0.9);
        out[i * 2]     = (int16_t)(sl * 30000);
        out[i * 2 + 1] = (int16_t)(sr * 30000);
    }
}

#ifdef FMRENDER
static void fm_render(Player *p, int16_t *out, int frames)
{
    fm_render_kb(p, NULL, out, frames);
}
#endif

static void send_bend(Player *p, int t, int force)
{
    Track *tr = &p->tr[t];
    if (t >= FM_TRACKS) return;
    double semis = tr->legato_offset + tr->detune / 64.0 + tr->porta_accum / 16384.0
                 + (tr->lfo_on && tr->lfo_delay_cnt == 0 ? tr->lfo_pitch / 16384.0 : 0.0);
    semis = semis < -24 ? -24 : semis > 24 ? 24 : semis;
    tr->pitch_offset = semis;
    if (p->out_fm) return;
    int v = 8192 + (int)(semis / 24.0 * 8192.0);
    v = clampi(v, 0, 16383);
    if (force || abs(v - tr->bend_sent) >= 24) {
        tr->bend_sent = v;
        p_midi(p, 0xE0 | t, v & 0x7f, (v >> 7) & 0x7f);
    }
}

static void note_off(Player *p, int t)
{
    Track *tr = &p->tr[t];
    if (tr->note >= 0) {
        if (p->out_fm) fm_note_off(p, t);
        else p_midi(p, 0x80 | track_midi_ch(t), tr->note, 0);
        tr->note = -1;
    }
    tr->pending_note = -1;
    tr->legato_offset = 0;
}

static void note_on_now(Player *p, int t, int note, int vel)
{
    Track *tr = &p->tr[t];
    int v = vel * p->master_vol / 127;
    if (p->fade_total > 0) v = v * p->fade_ticks / p->fade_total;
    v = clampi(v, 1, 127);
    tr->legato_offset = 0;
    send_bend(p, t, 1);
    if (p->out_fm) fm_note_on(p, t, note);
    else p_midi(p, 0x90 | track_midi_ch(t), note, v);
    tr->note = note;
    tr->level = v;
    tr->ui_note = note;
    p->note_ons++;
    p->note_ons_ch[t]++;
    /* restart pitch LFO */
    if (tr->lfo_on) {
        tr->lfo_delay_cnt = tr->lfo_delay;
        tr->lfo_phase = (tr->lfo_wave == 0 || tr->lfo_wave == 2) ? tr->lfo_period / 2 : 0;
        tr->lfo_pitch = (tr->lfo_wave == 2) ? tr->lfo_amp * 2 : 0;
    }
}

static void set_tempo(Player *p, int t)
{
    p->tempo_opm = t;
    int d = 256 - t; if (d < 1) d = 1;
    p->bpm = 78125.0 / (16.0 * d);
}

static void player_init(Player *p, MidiFn fn, void *ctx)
{
    memset(p, 0, sizeof(*p));
    p->midi = fn; p->midi_ctx = ctx;
    p->loop_setting = 1;
    p->master_vol = 127;
    for (int i = 0; i < 256; i++) p->program_map[i] = -1;
    for (int i = 0; i < 96; i++) p->drum_map[i] = -1;
    set_tempo(p, 200);
}

static void player_free_song(Player *p)
{
    free(p->song.data);
    p->song.data = NULL;
}

/* data ownership transferred. Returns 0 ok. */
static int player_load(Player *p, uint8_t *data, size_t len)
{
    Song s;
    if (song_parse_header(&s, data, len, len) != 0) return -1;
    player_free_song(p);
    p->song = s;
    p->song.data = data;
    p->song.len = len;
    p->tick_count = 0;
    p->ended = 0;
    p->fade_ticks = p->fade_total = 0;
    p->wait_deadlock = 0;
    p->note_ons = 0;
    memset(p->note_ons_ch, 0, sizeof(p->note_ons_ch));
    memset(&p->fm, 0, sizeof(p->fm));
    fm_parse_voices(p);
    set_tempo(p, 200);
    for (int t = 0; t < MAX_TRACKS; t++) {
        Track *tr = &p->tr[t];
        memset(tr, 0, sizeof(*tr));
        tr->note = -1; tr->pending_note = -1; tr->ui_note = -1;
        tr->voice = -1; tr->volume = 8; tr->pan = 3; tr->staccato = 8;
        tr->bend_sent = 8192;
        if (t < s.num_tracks && s.track_len[t] > 0) {
            tr->used = 1;
            tr->pos = s.track_off[t];
            tr->end = s.track_off[t] + s.track_len[t];
            if (tr->end > (int)len) tr->end = (int)len;
        }
    }
    return 0;
}

static void player_all_notes_off(Player *p)
{
    for (int t = 0; t < MAX_TRACKS; t++) note_off(p, t);
    fm_all_release(p);
    if (p->out_fm) {
        for (int t = 0; t < MAX_TRACKS; t++) p->tr[t].level = 0;
        return;
    }
    for (int ch = 0; ch < 16; ch++) {
        p_midi(p, 0xB0 | ch, 123, 0);   /* all notes off */
        p_midi(p, 0xB0 | ch, 120, 0);   /* all sound off */
        p_midi(p, 0xB0 | ch, 1, 0);
        p_midi(p, 0xB0 | ch, 11, 127);
        p_midi(p, 0xE0 | ch, 0, 64);
    }
    for (int t = 0; t < MAX_TRACKS; t++) { p->tr[t].bend_sent = 8192; p->tr[t].level = 0; }
}

/* Advance one track until a note/rest duration is set, it ends, or it waits. */
static void track_advance(Player *p, int t)
{
    Track *tr = &p->tr[t];
    uint8_t *d = p->song.data;
    for (int guard = 0; guard < 20000; guard++) {
        if (tr->pos >= tr->end) { note_off(p, t); tr->ended = 1; return; }
        uint8_t c = d[tr->pos];
        if (c <= 0x7f) {                    /* rest */
            note_off(p, t);
            tr->legato = 0;
            tr->ticks = c + 1;
            tr->pos++;
            return;
        }
        if (c <= 0xdf) {                    /* note / PCM sample */
            int dur = (tr->pos + 1 < tr->end) ? d[tr->pos + 1] + 1 : 1;
            int idx = c - 0x80;             /* 0..95 */
            int note, vel = volume_to_vel(tr->volume);
            if (t < FM_TRACKS) {
                note = clampi(idx + 3, 0, 127);   /* o0d+ = MIDI 3 */
                if (tr->pan == 0) vel = 0;
            } else {
                note = (idx < 96 && p->drum_map[idx] >= 0) ? p->drum_map[idx]
                       : drum_default[idx & 15];
            }
            tr->pos += 2;
            tr->ticks = dur;
            int sound = (tr->staccato <= 8) ? dur * tr->staccato / 8
                                            : dur - (256 - tr->staccato);
            tr->sound_ticks = clampi(sound, 0, dur);
            tr->porta_accum = 0;
            if (tr->legato && tr->note >= 0 && t < FM_TRACKS &&
                abs(note - tr->note) <= 24) {
                /* legato tie: keep envelope, glide pitch by bend
                   (FM original changes pitch without re-keying) */
                tr->legato_offset = note - tr->note;
                tr->ui_note = note;
                tr->level = volume_to_vel(tr->volume);
                send_bend(p, t, 1);
                tr->legato = 0;
                return;
            }
            tr->legato = 0;
            note_off(p, t);
            if (vel > 0 && tr->sound_ticks > 0) {
                if (tr->key_delay > 0 && tr->key_delay < dur) {
                    tr->pending_note = note;
                    tr->pending_vel = vel;
                    tr->pending_delay = tr->key_delay;
                } else {
                    note_on_now(p, t, note, vel);
                }
            }
            return;
        }
        switch (c) {
        case 0xff: set_tempo(p, d[tr->pos+1]); tr->pos += 2; break;
        case 0xfe: tr->pos += 3; break;                     /* OPM reg: ignore */
        case 0xfd: {                                        /* voice */
            tr->voice = d[tr->pos+1];
            if (t < FM_TRACKS && !p->out_fm) {
                int prog = p->program_map[tr->voice & 0xff];
                if (prog < 0) prog = tr->voice & 0x7f;
                p_midi(p, 0xC0 | t, prog, 0);
            }
            tr->pos += 2; break; }
        case 0xfc:                                          /* pan */
            tr->pan = d[tr->pos+1];
            if (t < FM_TRACKS && !p->out_fm) {
                int pan = tr->pan == 1 ? 0 : tr->pan == 2 ? 127 : 64;
                p_midi(p, 0xB0 | t, 10, pan);
            }
            tr->pos += 2; break;
        case 0xfb:                                          /* volume */
            tr->volume = d[tr->pos+1];
            if (t < FM_TRACKS && !p->out_fm)
                p_midi(p, 0xB0 | t, 7, volume_to_vel(tr->volume) * p->master_vol / 127);
            tr->pos += 2; break;
        case 0xfa:                                          /* volume down */
            if (tr->volume < 16 && tr->volume > 0) tr->volume--;
            else if (tr->volume >= 128 && tr->volume < 255) tr->volume++;
            tr->pos++; break;
        case 0xf9:                                          /* volume up */
            if (tr->volume < 15) tr->volume++;
            else if (tr->volume > 128) tr->volume--;
            tr->pos++; break;
        case 0xf8: tr->staccato = d[tr->pos+1]; tr->pos += 2; break;
        case 0xf7: tr->legato = 1; tr->pos++; break;
        case 0xf6:                                          /* repeat start */
            if (tr->pos + 2 < tr->end) d[tr->pos+2] = d[tr->pos+1];
            tr->pos += 3; break;
        case 0xf5: {                                        /* repeat end */
            int ofs = be16s(d + tr->pos + 1);
            tr->pos += 3;
            int counter = tr->pos + ofs - 1;
            if (counter >= 0 && counter < (int)p->song.len && d[counter] > 1) {
                d[counter]--;
                tr->pos += ofs;
            }
            break; }
        case 0xf4: {                                        /* repeat escape */
            int ofs = be16s(d + tr->pos + 1);
            tr->pos += 3;
            int at = tr->pos + ofs;
            if (at >= 0 && at + 1 < (int)p->song.len) {
                int start_ofs = be16s(d + at);
                int counter = at + start_ofs + 1;
                if (counter >= 0 && counter < (int)p->song.len && d[counter] <= 1)
                    tr->pos += ofs + 2;
            }
            break; }
        case 0xf3: tr->detune = be16s(d + tr->pos + 1); tr->pos += 3; break;
        case 0xf2: tr->portamento = be16s(d + tr->pos + 1); tr->pos += 3; break;
        case 0xf1:                                          /* end / loop */
            if (d[tr->pos+1] == 0) {
                note_off(p, t); tr->ended = 1; tr->pos += 2; return;
            } else {
                int ofs = be16s(d + tr->pos + 1);
                if (p->loop_setting >= 0 && tr->loop_done >= p->loop_setting) {
                    note_off(p, t); tr->ended = 1; tr->pos += 3; return;
                }
                tr->loop_done++;
                tr->pos += 3 + ofs;
                if (tr->pos < 0 || tr->pos >= tr->end) { note_off(p, t); tr->ended = 1; return; }
            }
            break;
        case 0xf0: tr->key_delay = d[tr->pos+1]; tr->pos += 2; break;
        case 0xef: {                                        /* sync send */
            int target = d[tr->pos+1];
            if (target < MAX_TRACKS) p->tr[target].waiting = 0;
            tr->pos += 2; break; }
        case 0xee:                                          /* sync wait */
            note_off(p, t);
            tr->waiting = 1; tr->pos++; return;
        case 0xed: tr->pos += 2; break;                     /* noise / PCM freq */
        case 0xec:                                          /* pitch LFO */
            if (d[tr->pos+1] == 0x80) { tr->lfo_on = 0; tr->pos += 2; }
            else if (d[tr->pos+1] == 0x81) { tr->lfo_on = 1; tr->pos += 2; }
            else {
                tr->lfo_wave = d[tr->pos+1] & 3;
                tr->lfo_period = be16(d + tr->pos + 2);
                tr->lfo_amp = be16s(d + tr->pos + 4);
                tr->lfo_on = 1;
                tr->pos += 6;
            }
            break;
        case 0xeb:                                          /* amplitude LFO: parse only */
            tr->pos += (d[tr->pos+1] == 0x80 || d[tr->pos+1] == 0x81) ? 2 : 6;
            break;
        case 0xea:                                          /* OPM LFO */
            if (d[tr->pos+1] == 0x80) { if (t < FM_TRACKS && !p->out_fm) p_midi(p, 0xB0|t, 1, 0); tr->pos += 2; }
            else if (d[tr->pos+1] == 0x81) { tr->pos += 2; }
            else {
                if (t < FM_TRACKS && !p->out_fm) p_midi(p, 0xB0|t, 1, clampi(((d[tr->pos+5] >> 4) & 7) * 12, 0, 127));
                tr->pos += 6;
            }
            break;
        case 0xe9: tr->lfo_delay = d[tr->pos+1]; tr->pos += 2; break;
        case 0xe8: tr->pos += 1; break;                     /* PCM8 enable */
        case 0xe7:                                          /* fade out */
            if (p->fade_total == 0) {
                p->fade_total = p->fade_ticks = 96 + d[tr->pos+2] * 16;
            }
            tr->pos += 3; break;
        default: tr->pos += 1; break;                       /* unknown: skip 1 */
        }
        if (tr->pos > tr->end) { note_off(p, t); tr->ended = 1; return; }
    }
    note_off(p, t); tr->ended = 1;                          /* guard tripped */
}

static void lfo_tick(Track *tr)
{
    if (!tr->lfo_on || tr->lfo_period <= 0) return;
    if (tr->lfo_delay_cnt > 0) { tr->lfo_delay_cnt--; return; }
    tr->lfo_phase++;
    int reset = 0;
    if (tr->lfo_phase >= tr->lfo_period) { reset = 1; tr->lfo_phase = 0; }
    if (tr->lfo_wave == 0) {
        if (reset) tr->lfo_pitch = -tr->lfo_amp * tr->lfo_period / 2;
        else tr->lfo_pitch += tr->lfo_amp;
    } else if (tr->lfo_wave == 1) {
        tr->lfo_pitch = tr->lfo_amp;
        if (reset) tr->lfo_amp = -tr->lfo_amp;
    } else if (tr->lfo_wave == 2) {
        if (reset) tr->lfo_amp = -tr->lfo_amp;
        tr->lfo_pitch += tr->lfo_amp;
    }
}

/* One MDX clock tick (quarter note = 48 ticks). */
static void player_tick(Player *p)
{
    if (p->ended) return;
    p->tick_count++;
    if (p->fade_total > 0) {
        if (--p->fade_ticks <= 0) {
            player_all_notes_off(p);
            p->ended = 1;
            return;
        }
        if (!p->out_fm && (p->fade_ticks & 15) == 0) {
            for (int t = 0; t < FM_TRACKS; t++) {
                int v = volume_to_vel(p->tr[t].volume) * p->master_vol / 127
                      * p->fade_ticks / p->fade_total;
                p_midi(p, 0xB0 | t, 7, clampi(v, 0, 127));
            }
        }
    }
    int alive = 0, waiting_alive = 0;
    for (int t = 0; t < MAX_TRACKS; t++) {
        Track *tr = &p->tr[t];
        if (!tr->used || tr->ended) continue;
        alive++;
        if (tr->waiting) { waiting_alive++; continue; }
        if (tr->ticks > 0) {
            if (tr->pending_note >= 0) {
                if (--tr->pending_delay <= 0) {
                    int n = tr->pending_note, v = tr->pending_vel;
                    tr->pending_note = -1;
                    note_on_now(p, t, n, v);
                }
            } else if (tr->note >= 0 && tr->sound_ticks > 0) {
                tr->sound_ticks--;
                if (tr->sound_ticks == 0 && tr->ticks > 1) note_off(p, t);
            }
            if (tr->note >= 0 && t < FM_TRACKS) {
                tr->porta_accum += tr->portamento;
                lfo_tick(tr);
                send_bend(p, t, 0);
            }
            tr->ticks--;
        }
        if (tr->ticks <= 0 && !tr->ended && !tr->waiting) {
            tr->portamento = 0;
            track_advance(p, t);
        }
    }
    if (alive > 0 && waiting_alive == alive) {
        if (++p->wait_deadlock > 960) {     /* sync deadlock safety */
            for (int t = 0; t < MAX_TRACKS; t++) p->tr[t].waiting = 0;
            p->wait_deadlock = 0;
        }
    } else p->wait_deadlock = 0;
    int any = 0;
    for (int t = 0; t < MAX_TRACKS; t++)
        if (p->tr[t].used && !p->tr[t].ended) any = 1;
    if (!any) { player_all_notes_off(p); p->ended = 1; }
}

#ifdef _WIN32
/* ---------------- Windows GUI ---------------- */

#define WM_APP_SONG_END (WM_APP + 1)
#define WM_APP_TICKUI   (WM_APP + 2)
#define WM_APP_KBNOTE   (WM_APP + 3)
enum {
    ID_LIST = 100, ID_PLAY, ID_STOP, ID_PREV, ID_NEXT, ID_CONT, ID_LOOP,
    ID_RESCAN, ID_FOLDER, ID_MIDI, ID_FILTER, ID_VOL, ID_STATUS,
    ID_OUT_FM, ID_OUT_MIDI, ID_OUT_MT32, ID_WAVE, ID_WAVE_TEST, ID_LANG,
    ID_KB_IN, ID_KB_PRESET, ID_KB_REFRESH,
    ID_KB_OUT_FM, ID_KB_OUT_MIDI, ID_KB_OUT_MT32
};

typedef struct {
    wchar_t *path;      /* full path */
    wchar_t *rel;       /* relative display path */
    wchar_t *title;     /* decoded title */
    wchar_t *pdx;
    int tracks;
} Entry;

static HWND g_hwnd, g_list, g_status, g_midi_combo, g_filter, g_vol;
static HWND g_btn_play, g_btn_cont, g_btn_loop, g_radio_fm, g_radio_midi, g_radio_mt32;
static HWND g_wave_combo, g_btn_wave_test, g_lang_combo;
static HWND g_kb_combo, g_kb_preset_combo, g_kb_note_label;
static HWND g_kb_radio_fm, g_kb_radio_midi, g_kb_radio_mt32;
static HWND g_device_label, g_rom_label, g_kb_detail_label;
static RECT g_zone_output, g_zone_kb, g_zone_status;
static int g_out_fm = 0;            /* 1 = FM local synthesis */
static int g_out_mode = 0;          /* MDX: 0 = MIDI, 1 = FM, 2 = MT-32 ROM */
static int g_kb_mode = 0;           /* keyboard sound, independent of MDX output */
static HANDLE g_mt32_pipe = NULL, g_mt32_proc = NULL;
/* waveOut for FM mode */
#define WAVE_BUFS 3
#define WAVE_FRAMES 512   /* ~12ms per buffer: low keyboard latency */
static HWAVEOUT g_wave = NULL;
static WAVEHDR g_wave_hdr[WAVE_BUFS];
static int16_t g_wave_data[WAVE_BUFS][WAVE_FRAMES * 2];
static int g_wave_next = 0;
static int g_wave_queued[WAVE_BUFS] = {0};
static int g_wave_dev = -1;                 /* -1 = WAVE_MAPPER (Windows default) */
static wchar_t g_wave_dev_name[128] = L"Windows default";
static volatile int g_wave_error = 0;
static Entry *g_entries = NULL;
static int g_count = 0, g_cap = 0;
static int *g_view = NULL;          /* filtered indices */
static int g_view_count = 0;
static wchar_t g_folder[MAX_PATH] = L"";
static wchar_t g_ini[MAX_PATH] = L"";
static HMIDIOUT g_midi_out = NULL;
static int g_midi_dev = -1;
static Player g_player;
/* USB MIDI keyboard IN */
static KbState g_kb;
static HMIDIIN g_midi_in = NULL;
static int g_kb_dev = -1;
static wchar_t g_kb_dev_name[128] = L"";
static HANDLE g_kb_thread = NULL;
static volatile int g_kb_stop = 0;
static volatile DWORD g_kb_pump_hold_until = 0;
static CRITICAL_SECTION g_wave_lock;
typedef struct { uint8_t st, d1, d2; } KbEvent;
static KbEvent g_kb_queue[256];
static volatile LONG g_kb_q_head = 0, g_kb_q_tail = 0;
static int wave_open(void);
static void update_lower_ui(void);
static void set_kb_output(int mode, int announce);
static CRITICAL_SECTION g_lock;
static HANDLE g_thread = NULL;
static volatile int g_playing = 0, g_paused = 0, g_stop_thread = 0;
static int g_current = -1;          /* entry index */
static int g_continuous = 1;
static int g_loop_setting = 1;
static wchar_t g_now_title[512] = L"";
static wchar_t g_now_file[MAX_PATH] = L"";
static HFONT g_font, g_font_big, g_font_mono;

/* ---- UI language: 0 = Traditional Chinese, 1 = English, 2 = Japanese ---- */
static int g_lang = 0;
enum {
    S_TITLE, S_PLAY, S_PAUSE, S_RESUME, S_STOP, S_PREV, S_NEXT, S_CONT,
    S_LOOP_INF, S_LOOP_OFF, S_LOOP_1, S_LOOP_2, S_RESCAN, S_FOLDER,
    S_FILTER, S_OUTPUT, S_FM_LOCAL, S_FM_TEST, S_VOLUME, S_NOT_PLAYING,
    S_CHANNELS, S_PAUSED, S_PLAYING, S_STOPPED, S_CONT_SUFFIX,
    S_HINT_FM, S_HINT_MIDI, S_SCANNING, S_SCAN_DONE, S_NO_MIDI,
    S_MIDI_FAIL, S_WAVE_DEFAULT, S_WAVE_DEV, S_FM_AUDIO, S_TEST_PLAYING,
    S_FM_DEV_FAIL, S_TEST_FAIL, S_TEST_SENT, S_FM_OPEN_FAIL, S_OUT_FM,
    S_OUT_MIDI, S_NO_MIDI_OUT, S_OPEN_FAIL, S_BAD_SIZE, S_NOT_MDX,
    S_NOW_FM, S_NOW, S_ENDED, S_STOPPED_N, S_PICK_FOLDER, S_MIDI_OUT,
    S_WAVE_DEV_SET, S_LANG_SET, S_KB_IN, S_KB_OFF_ITEM, S_KB_PRESET,
    S_KB_REFRESH, S_KB_READY_FM, S_KB_READY_MIDI, S_KB_NONE_READY,
    S_KB_ON_FM, S_KB_ON_MIDI, S_KB_FAIL, S_KB_OFF, S_KB_PRESET_SET,
    S_MT32_LOCAL, S_OUT_MT32, S_MT32_MISSING, S_HINT_MT32, S_NOW_MT32,
    S_KB_READY_MT32, S_KB_ON_MT32,
    S_ZONE_OUTPUT, S_ZONE_KB, S_ZONE_STATUS, S_KB_DEST, S_KB_DEST_FM,
    S_MIDI_HW, S_ROM_STATUS, S_ROM_FOUND, S_ROM_MISSING_SHORT,
    S_KB_DETAIL_MIDI, S_KB_DEST_SET, S_COUNT
};
static const wchar_t *const g_str[S_COUNT][3] = {
 {L"MMDSP — MDX 播放器（FM / MIDI / 鍵盤 IN）", L"MMDSP — MDX Player (FM / MIDI / Keyboard IN)", L"MMDSP — MDXプレーヤー（FM / MIDI / 鍵盤IN）"},
 {L"▶ 播放", L"▶ Play", L"▶ 再生"},
 {L"⏸ 暫停", L"⏸ Pause", L"⏸ 一時停止"},
 {L"▶ 繼續", L"▶ Resume", L"▶ 再開"},
 {L"■ 停止", L"■ Stop", L"■ 停止"},
 {L"⏮ 上一首", L"⏮ Prev", L"⏮ 前へ"},
 {L"⏭ 下一首", L"⏭ Next", L"⏭ 次へ"},
 {L"連續播放", L"Continuous", L"連続再生"},
 {L"迴圈：無限", L"Loop: ∞", L"ループ：無限"},
 {L"迴圈：關", L"Loop: off", L"ループ：オフ"},
 {L"迴圈：1次", L"Loop: 1x", L"ループ：1回"},
 {L"迴圈：2次", L"Loop: 2x", L"ループ：2回"},
 {L"重新掃描", L"Rescan", L"再スキャン"},
 {L"開啟資料夾…", L"Open folder…", L"フォルダを開く…"},
 {L"篩選檔名／標題…", L"Filter name / title…", L"ファイル名／タイトルで絞り込み…"},
 {L"輸出：", L"Output:", L"出力："},
 {L"FM 本機合成", L"FM (local)", L"FMローカル合成"},
 {L"FM測試音", L"FM test", L"FMテスト音"},
 {L"音量", L"Volume", L"音量"},
 {L"（未播放）", L"(not playing)", L"（未再生）"},
 {L"通道", L"tracks", L"トラック"},
 {L"暫停", L"Paused", L"一時停止"},
 {L"播放中", L"Playing", L"再生中"},
 {L"停止", L"Stopped", L"停止"},
 {L"・連續播放", L" · continuous", L"・連続再生"},
 {L"A–H：FM 本機合成（MDX 音色）  P–W：合成鼓  Enter 播放 / Space 暫停 / Esc 停止",
  L"A-H: local FM (MDX voices)  P-W: drums  Enter play / Space pause / Esc stop",
  L"A–H：FMローカル合成（MDX音色）  P–W：ドラム  Enter 再生 / Space 一時停止 / Esc 停止"},
 {L"A–H：FM → MIDI ch1–8  P–W：PCM 鼓 → ch10  Enter 播放 / Space 暫停 / Esc 停止",
  L"A-H: FM -> MIDI ch1-8  P-W: PCM drums -> ch10  Enter play / Space pause / Esc stop",
  L"A–H：FM → MIDI ch1–8  P–W：PCMドラム → ch10  Enter 再生 / Space 一時停止 / Esc 停止"},
 {L"掃描中：%s …", L"Scanning: %s …", L"スキャン中：%s …"},
 {L"%s — 共 %d 個 MDX（子目錄全掃）。雙擊或 Enter 播放，Space 暫停，Esc 停止。",
  L"%s — %d MDX files (all subfolders). Double-click or Enter to play, Space pause, Esc stop.",
  L"%s — MDX %d件（全サブフォルダ）。ダブルクリック／Enterで再生、Space一時停止、Esc停止。"},
 {L"（沒有 MIDI 裝置）", L"(no MIDI device)", L"（MIDIデバイスなし）"},
 {L"MIDI 裝置開啟失敗，請換一個裝置。", L"Could not open MIDI device; pick another.", L"MIDIデバイスを開けません。別のデバイスを選んでください。"},
 {L"Windows 預設", L"Windows default", L"Windows既定"},
 {L"FM 音效裝置", L"FM audio device", L"FMオーディオデバイス"},
 {L"FM音效：%s", L"FM audio: %s", L"FM音声：%s"},
 {L"播放中不用測試音；FM 沒聲請看下方 FM音效裝置選得對不對。",
  L"No test tone while playing; if FM is silent, check the FM audio device below.",
  L"再生中はテスト音不要。FMが無音なら下のFM音声デバイスを確認してください。"},
 {L"FM 音效裝置開啟失敗，請換一個 FM音效裝置。",
  L"Could not open FM audio device; pick another.",
  L"FM音声デバイスを開けません。別のデバイスを選んでください。"},
 {L"FM 測試音送出失敗，請換一個 FM音效裝置。",
  L"FM test tone failed; pick another FM audio device.",
  L"FMテスト音を送れません。別のFM音声デバイスを選んでください。"},
 {L"FM 測試音（660Hz）→ %s，聽不到就換 FM音效裝置。",
  L"FM test tone (660 Hz) → %s; if silent, pick another FM audio device.",
  L"FMテスト音（660Hz）→ %s。聞こえなければFM音声デバイスを変更してください。"},
 {L"FM 本機輸出開啟失敗（音效裝置忙碌？）。",
  L"Could not open local FM output (audio device busy?).",
  L"FMローカル出力を開けません（デバイス使用中？）。"},
 {L"輸出：FM 本機合成 → %s（不經 MIDI）。", L"Output: local FM → %s (no MIDI).", L"出力：FMローカル合成 → %s（MIDI経由なし）。"},
 {L"輸出：MIDI（送 USB MIDI / SC-8850）。", L"Output: MIDI (USB MIDI / SC-8850).", L"出力：MIDI（USB MIDI / SC-8850へ送信）。"},
 {L"沒有可用的 MIDI 輸出裝置（或改選 FM 本機輸出）。",
  L"No MIDI output device available (or switch to local FM).",
  L"利用できるMIDI出力デバイスがありません（FMローカル出力に切り替えてください）。"},
 {L"開不了檔案：%s", L"Cannot open file: %s", L"ファイルを開けません：%s"},
 {L"檔案大小異常。", L"Invalid file size.", L"ファイルサイズが異常です。"},
 {L"不是可播的 MDX（或 LZX 壓縮）：%s", L"Not a playable MDX (or LZX-compressed): %s", L"再生できるMDXではありません（LZX圧縮の可能性）：%s"},
 {L"播放中（FM → %s）：%s", L"Playing (FM → %s): %s", L"再生中（FM → %s）：%s"},
 {L"播放中：%s", L"Playing: %s", L"再生中：%s"},
 {L"播放結束。共 %d 個 MDX。", L"Playback finished. %d MDX files.", L"再生終了。MDX %d件。"},
 {L"已停止。共 %d 個 MDX。", L"Stopped. %d MDX files.", L"停止しました。MDX %d件。"},
 {L"選擇 MDX 資料夾（子目錄全掃）", L"Choose MDX folder (all subfolders)", L"MDXフォルダを選択（全サブフォルダ）"},
 {L"MIDI 輸出：%s", L"MIDI output: %s", L"MIDI出力：%s"},
 {L"FM音效裝置：%s（按 FM測試音確認出聲）",
  L"FM audio device: %s (use FM test to check sound)",
  L"FM音声デバイス：%s（FMテスト音で確認）"},
 {L"語言：中文。共 %d 個 MDX。", L"Language: English. %d MDX files.", L"言語：日本語。MDX %d件。"},
 {L"鍵盤 IN：", L"Keyboard IN:", L"鍵盤IN："},
 {L"不使用", L"Off", L"使わない"},
 {L"FM 音色：", L"FM voice:", L"FM音色："},
 {L"整理", L"Refresh", L"更新"},
 {L"接上鍵盤按鍵試試（FM 發聲）", L"Play the keyboard (FM sound)", L"鍵盤を弾いてください（FM発音）"},
 {L"接上鍵盤按鍵試試（轉發 MIDI 輸出）", L"Play the keyboard (forward to MIDI out)", L"鍵盤を弾いてください（MIDI出力へ転送）"},
 {L"選鍵盤 IN 裝置後按鍵發聲", L"Pick a Keyboard IN device, then play", L"鍵盤INデバイスを選んで弾いてください"},
 {L"鍵盤 IN：%s → FM 本機合成，按鍵發聲。延音踏板、Pitch Bend 可用。", L"Keyboard IN: %s -> local FM. Play! Sustain pedal and pitch bend work.", L"鍵盤IN：%s → FMローカル合成。弾いてください。サステインペダル／ピッチベンド対応。"},
 {L"鍵盤 IN：%s → MIDI 輸出轉發（SC-8850 / MT-32），按鍵發聲。", L"Keyboard IN: %s -> forwarded to MIDI out (SC-8850 / MT-32). Play!", L"鍵盤IN：%s → MIDI出力へ転送（SC-8850 / MT-32）。弾いてください。"},
 {L"鍵盤 IN 裝置開啟失敗，請換一個裝置或按整理。", L"Could not open Keyboard IN device; pick another or Refresh.", L"鍵盤INデバイスを開けません。別のデバイスを選ぶか更新してください。"},
 {L"鍵盤 IN：不使用。", L"Keyboard IN: off.", L"鍵盤IN：使わない。"},
 {L"FM 音色：%s（下一個音開始生效）", L"FM voice: %s (from the next note)", L"FM音色：%s（次の音から）"},
 {L"MT-32 模擬", L"MT-32 (ROM)", L"MT-32エミュ"},
 {L"輸出：MT-32 模擬（ROM 在 rom\\mt32）。", L"Output: MT-32 emulation (ROMs in rom\\mt32).", L"出力：MT-32エミュ（ROMは rom\\mt32）。"},
 {L"MT-32 ROM 沒找到：請把自備 MT32_CONTROL.ROM 與 MT32_PCM.ROM 放到 exe 旁 rom\\mt32\\，先退回 FM。", L"MT-32 ROMs not found: put your MT32_CONTROL.ROM and MT32_PCM.ROM in rom\\mt32\\ beside the exe. Falling back to FM.", L"MT-32 ROMが見つかりません。自備の MT32_CONTROL.ROM と MT32_PCM.ROM を exe の隣の rom\\mt32\\ に置いてください。FMに戻ります。"},
 {L"A–H：FM → MT-32 ch2–9  P–W：鼓 → ch10  Enter 播放 / Space 暫停 / Esc 停止",
  L"A-H: FM -> MT-32 ch2-9  P-W: drums -> ch10  Enter play / Space pause / Esc stop",
  L"A–H：FM → MT-32 ch2–9  P–W：ドラム → ch10  Enter 再生 / Space 一時停止 / Esc 停止"},
 {L"播放中（MT-32）：%s", L"Playing (MT-32): %s", L"再生中（MT-32）：%s"},
 {L"接上鍵盤按鍵試試（MT-32 發聲）", L"Play the keyboard (MT-32 sound)", L"鍵盤を弾いてください（MT-32発音）"},
 {L"鍵盤 IN：%s → MT-32 模擬，按鍵發聲。", L"Keyboard IN: %s -> MT-32 emulation. Play!", L"鍵盤IN：%s → MT-32エミュ。弾いてください。"},
 {L"播放輸出（MDX）", L"Playback output (MDX)", L"再生出力（MDX）"},
 {L"USB 鍵盤演奏", L"USB keyboard", L"USB鍵盤演奏"},
 {L"音量與狀態", L"Volume & status", L"音量と状態"},
 {L"鍵盤音源：", L"Keyboard sound:", L"鍵盤音源："},
 {L"FM 音色", L"FM voice", L"FM音色"},
 {L"MIDI 硬體", L"MIDI hardware", L"MIDIハード"},
 {L"ROM 狀態：", L"ROM status:", L"ROM状態："},
 {L"ROM 已找到（rom\\mt32）", L"ROMs found (rom\\mt32)", L"ROMあり（rom\\mt32）"},
 {L"ROM 未找到，請放 rom\\mt32", L"ROMs missing; put them in rom\\mt32", L"ROMなし。rom\\mt32 に置いてください"},
 {L"送到 MIDI OUT：%s", L"To MIDI OUT: %s", L"MIDI OUTへ：%s"},
 {L"鍵盤音源：%s", L"Keyboard sound: %s", L"鍵盤音源：%s"},
};
static const wchar_t *const g_kb_preset_names[KB_PRESETS][3] = {
 {L"FM 電鋼琴", L"FM E.Piano", L"FMエレピ"},
 {L"FM 銅管", L"FM Brass", L"FMブラス"},
 {L"FM 弦樂墊", L"FM Pad", L"FMパッド"},
 {L"FM 主奏", L"FM Lead", L"FMリード"},
};
#define TR(id) (g_str[id][g_lang])


/* ---- MT-32 emulation bridge (munt_oxide via mt32synth.exe) ----
   ROMs are player-supplied in rom\mt32 beside the exe, never bundled.
   Missing ROM only prompts and falls back to FM. */
static int mt32_check_roms(wchar_t *dir_out, size_t dir_cap)
{
    wchar_t exe[MAX_PATH] = L"";
    GetModuleFileNameW(NULL, exe, MAX_PATH - 1);
    wchar_t *slash = wcsrchr(exe, L'\\');
    if (slash) *slash = 0;
    wchar_t dir[MAX_PATH];
    _snwprintf(dir, MAX_PATH - 1, L"%s\\rom\\mt32", exe);
    if (dir_out) wcsncpy(dir_out, dir, dir_cap - 1);
    wchar_t path[MAX_PATH];
    _snwprintf(path, MAX_PATH - 1, L"%s\\MT32_CONTROL.ROM", dir);
    int control = GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
    _snwprintf(path, MAX_PATH - 1, L"%s\\MT32_PCM.ROM", dir);
    int pcm = GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
    return control && pcm;
}
static void mt32_bridge_stop(void)
{
    if (g_mt32_pipe) { CloseHandle(g_mt32_pipe); g_mt32_pipe = NULL; }
    if (g_mt32_proc) {
        if (WaitForSingleObject(g_mt32_proc, 300) != WAIT_OBJECT_0)
            TerminateProcess(g_mt32_proc, 0);
        CloseHandle(g_mt32_proc); g_mt32_proc = NULL;
    }
}
static int mt32_bridge_start(void)
{
    if (g_mt32_pipe && g_mt32_proc &&
        WaitForSingleObject(g_mt32_proc, 0) == WAIT_TIMEOUT) return 1;
    mt32_bridge_stop();
    wchar_t rom_dir[MAX_PATH] = L"";
    if (!mt32_check_roms(rom_dir, MAX_PATH)) return 0;
    wchar_t exe[MAX_PATH] = L"";
    GetModuleFileNameW(NULL, exe, MAX_PATH - 1);
    wchar_t *slash = wcsrchr(exe, L'\\');
    if (slash) *slash = 0;
    wchar_t synth[MAX_PATH], cmd[1200];
    _snwprintf(synth, MAX_PATH - 1, L"%s\\mt32synth.exe", exe);
    if (GetFileAttributesW(synth) == INVALID_FILE_ATTRIBUTES) return 0;
    _snwprintf(cmd, 1199, L"\"%s\" --rom-dir \"%s\"", synth, rom_dir);
    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return 0;
    SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, 0, NULL);
    STARTUPINFOW si; memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = rd; si.hStdOutput = nul; si.hStdError = nul;
    PROCESS_INFORMATION pi; memset(&pi, 0, sizeof(pi));
    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE,
                             CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    CloseHandle(rd);
    if (nul && nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) { CloseHandle(wr); return 0; }
    CloseHandle(pi.hThread);
    if (WaitForSingleObject(pi.hProcess, 300) != WAIT_TIMEOUT) {
        CloseHandle(wr); CloseHandle(pi.hProcess);
        return 0;   /* ROM pair rejected: caller falls back to FM */
    }
    g_mt32_pipe = wr; g_mt32_proc = pi.hProcess;
    return 1;
}
static void midi_cb(void *ctx, int status, int d1, int d2)
{
    (void)ctx;
    if (g_out_mode == 2) {
        if (!g_mt32_pipe) return;
        int type = status & 0xf0, ch = status & 0x0f;
        /* MT-32 parts 1-8 listen on ch2-9, rhythm on ch10:
           MDX FM tracks ch1-8 shift +1, drums ch10 stay. */
        if (ch < 8) ch += 1;
        BYTE b[3] = {(BYTE)(type | ch), (BYTE)(d1 & 0x7f), (BYTE)(d2 & 0x7f)};
        int n = (type == 0xC0 || type == 0xD0) ? 2 : 3;
        DWORD wr = 0;
        WriteFile(g_mt32_pipe, b, n, &wr, NULL);
        return;
    }
    if (g_midi_out) {
        DWORD msg = (DWORD)(status & 0xff) | ((DWORD)(d1 & 0x7f) << 8) | ((DWORD)(d2 & 0x7f) << 16);
        midiOutShortMsg(g_midi_out, msg);
    }
}

static void midi_sysex_gs_reset(void)
{
    if (!g_midi_out) return;
    static const BYTE gs[] = {0xF0,0x41,0x10,0x42,0x12,0x40,0x00,0x7F,0x00,0x41,0xF7};
    MIDIHDR hdr; memset(&hdr, 0, sizeof(hdr));
    hdr.lpData = (LPSTR)gs; hdr.dwBufferLength = sizeof(gs);
    if (midiOutPrepareHeader(g_midi_out, &hdr, sizeof(hdr)) == MMSYSERR_NOERROR) {
        midiOutLongMsg(g_midi_out, &hdr, sizeof(hdr));
        Sleep(60);
        midiOutUnprepareHeader(g_midi_out, &hdr, sizeof(hdr));
    }
}

static void set_status(const wchar_t *fmt, ...)
{
    wchar_t buf[1024];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf(buf, 1023, fmt, ap); buf[1023] = 0;
    va_end(ap);
    SetWindowTextW(g_status, buf);
}

static wchar_t *xstrdup(const wchar_t *s)
{
    size_t n = (wcslen(s) + 1) * sizeof(wchar_t);
    wchar_t *p = malloc(n); memcpy(p, s, n); return p;
}

static wchar_t *sjis_to_wide(const char *s)
{
    if (!s || !*s) return xstrdup(L"");
    int n = MultiByteToWideChar(932, 0, s, -1, NULL, 0);
    if (n <= 0) return xstrdup(L"");
    wchar_t *w = malloc(n * sizeof(wchar_t));
    MultiByteToWideChar(932, 0, s, -1, w, n);
    return w;
}

static FILE *wfopen_long(const wchar_t *path, const wchar_t *mode)
{
    if (wcslen(path) < 240) return _wfopen(path, mode);
    wchar_t buf[1100];
    _snwprintf(buf, 1099, L"\\\\?\\%s", path);
    return _wfopen(buf, mode);
}

/* ---- recursive scan ---- */
static void scan_dir(const wchar_t *dir, const wchar_t *rel_prefix, int depth)
{
    if (depth > 24 || g_count >= 100000) return;
    wchar_t pattern[1100];
    if (wcslen(dir) >= 240) _snwprintf(pattern, 1099, L"\\\\?\\%s\\*", dir);
    else _snwprintf(pattern, 1099, L"%s\\*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        wchar_t full[1024], rel[1024];
        _snwprintf(full, 1023, L"%s\\%s", dir, fd.cFileName);
        if (rel_prefix[0]) _snwprintf(rel, 1023, L"%s\\%s", rel_prefix, fd.cFileName);
        else _snwprintf(rel, 1023, L"%s", fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            scan_dir(full, rel, depth + 1);
        } else {
            const wchar_t *ext = wcsrchr(fd.cFileName, L'.');
            if (!ext || _wcsicmp(ext, L".mdx") != 0) continue;
            if (g_count >= g_cap) {
                g_cap = g_cap ? g_cap * 2 : 1024;
                g_entries = realloc(g_entries, g_cap * sizeof(Entry));
            }
            Entry *e = &g_entries[g_count];
            memset(e, 0, sizeof(*e));
            e->path = xstrdup(full);
            e->rel = xstrdup(rel);
            e->title = xstrdup(L"");
            e->pdx = xstrdup(L"");
            /* header peek for title */
            FILE *f = wfopen_long(full, L"rb");
            if (f) {
                uint8_t head[16384];
                size_t got = fread(head, 1, sizeof(head), f);
                fseek(f, 0, SEEK_END);
                long fsize = ftell(f);
                fclose(f);
                Song s;
                if (got > 0 && song_parse_header(&s, head, got, fsize > 0 ? (size_t)fsize : got) == 0) {
                    free(e->title); e->title = sjis_to_wide(s.title);
                    free(e->pdx);   e->pdx = sjis_to_wide(s.pdx);
                    e->tracks = s.num_tracks;
                }
            }
            g_count++;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static int entry_cmp(const void *a, const void *b)
{
    return _wcsicmp(((const Entry *)a)->rel, ((const Entry *)b)->rel);
}

static void rebuild_view(void)
{
    wchar_t filter[256] = L"";
    GetWindowTextW(g_filter, filter, 255);
    free(g_view);
    g_view = malloc(sizeof(int) * (g_count > 0 ? g_count : 1));
    g_view_count = 0;
    SendMessageW(g_list, LB_RESETCONTENT, 0, 0);
    SendMessageW(g_list, WM_SETREDRAW, FALSE, 0);
    for (int i = 0; i < g_count; i++) {
        Entry *e = &g_entries[i];
        if (filter[0]) {
            /* case-insensitive substring on rel + title */
            wchar_t hay[MAX_PATH + 512];
            _snwprintf(hay, MAX_PATH + 511, L"%s %s", e->rel, e->title);
            int ok = 0;
            size_t fl = wcslen(filter), hl = wcslen(hay);
            for (size_t k = 0; k + fl <= hl; k++)
                if (_wcsnicmp(hay + k, filter, fl) == 0) { ok = 1; break; }
            if (!ok) continue;
        }
        g_view[g_view_count++] = i;
        wchar_t line[MAX_PATH + 512];
        if (e->title[0])
            _snwprintf(line, MAX_PATH + 511, L"%s  —  %s%s", e->rel, e->title,
                       e->pdx[0] ? L"  [PDX]" : L"");
        else
            _snwprintf(line, MAX_PATH + 511, L"%s%s", e->rel, e->pdx[0] ? L"  [PDX]" : L"");
        SendMessageW(g_list, LB_ADDSTRING, 0, (LPARAM)line);
    }
    SendMessageW(g_list, LB_SETHORIZONTALEXTENT, 1800, 0);
    SendMessageW(g_list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g_list, NULL, TRUE);
}

static void free_entries(void)
{
    for (int i = 0; i < g_count; i++) {
        free(g_entries[i].path); free(g_entries[i].rel);
        free(g_entries[i].title); free(g_entries[i].pdx);
    }
    g_count = 0;
}

static void do_scan(const wchar_t *folder)
{
    wcsncpy(g_folder, folder, MAX_PATH - 1);
    size_t L = wcslen(g_folder);
    while (L > 3 && g_folder[L-1] == L'\\') g_folder[--L] = 0;
    free_entries();
    set_status(TR(S_SCANNING), g_folder);
    UpdateWindow(g_status);
    scan_dir(g_folder, L"", 0);
    if (g_count > 1) qsort(g_entries, g_count, sizeof(Entry), entry_cmp);
    rebuild_view();
    set_status(TR(S_SCAN_DONE),
               g_folder, g_count);
    WritePrivateProfileStringW(L"MMDSP", L"Folder", g_folder, g_ini);
}

/* ---- MIDI device ---- */
static void midi_close(void)
{
    if (g_midi_out) {
        EnterCriticalSection(&g_lock);
        player_all_notes_off(&g_player);
        LeaveCriticalSection(&g_lock);
        midiOutReset(g_midi_out);
        midiOutClose(g_midi_out);
        g_midi_out = NULL;
    }
}

static int midi_open_dev(int dev)
{
    midi_close();
    if (dev < 0) return -1;
    if (midiOutOpen(&g_midi_out, dev, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
        g_midi_out = NULL;
        return -1;
    }
    g_midi_dev = dev;
    midi_sysex_gs_reset();
    /* pitch bend range 24 semitones on FM channels */
    for (int ch = 0; ch < FM_TRACKS; ch++) {
        midi_cb(NULL, 0xB0|ch, 101, 0); midi_cb(NULL, 0xB0|ch, 100, 0);
        midi_cb(NULL, 0xB0|ch, 6, 24);  midi_cb(NULL, 0xB0|ch, 38, 0);
        midi_cb(NULL, 0xB0|ch, 101, 127); midi_cb(NULL, 0xB0|ch, 100, 127);
    }
    return 0;
}

static void midi_fill_combo(void)
{
    SendMessageW(g_midi_combo, CB_RESETCONTENT, 0, 0);
    UINT n = midiOutGetNumDevs();
    wchar_t saved[256] = L"";
    GetPrivateProfileStringW(L"MMDSP", L"MidiDevice", L"", saved, 255, g_ini);
    int pick = -1, prefer = -1;
    for (UINT i = 0; i < n; i++) {
        MIDIOUTCAPSW caps;
        if (midiOutGetDevCapsW(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
        SendMessageW(g_midi_combo, CB_ADDSTRING, 0, (LPARAM)caps.szPname);
        if (saved[0] && !_wcsicmp(caps.szPname, saved)) pick = (int)i;
        if (prefer < 0 && (wcsstr(caps.szPname, L"USB MIDI") ||
                           wcsstr(caps.szPname, L"SC-8850") ||
                           wcsstr(caps.szPname, L"SC8850")))
            prefer = (int)i;
    }
    if (n == 0) {
        SendMessageW(g_midi_combo, CB_ADDSTRING, 0, (LPARAM)TR(S_NO_MIDI));
        SendMessageW(g_midi_combo, CB_SETCURSEL, 0, 0);
        return;
    }
    if (pick < 0) pick = prefer >= 0 ? prefer : 0;
    SendMessageW(g_midi_combo, CB_SETCURSEL, pick, 0);
    if (midi_open_dev(pick) != 0)
        set_status(TR(S_MIDI_FAIL));
}


/* ---- USB MIDI keyboard IN device ---- */
static void kb_update_label_idle(void)
{
    if (!g_kb_note_label) return;
    SetWindowTextW(g_kb_note_label,
        g_kb_dev < 0 ? TR(S_KB_NONE_READY) :
        g_kb_mode == 2 ? TR(S_KB_READY_MT32) : g_kb_mode == 1 ? TR(S_KB_READY_FM) : TR(S_KB_READY_MIDI));
}
static void kb_announce(void)
{
    if (g_kb_dev < 0) set_status(TR(S_KB_OFF));
    else if (g_kb_mode == 2) set_status(TR(S_KB_ON_MT32), g_kb_dev_name);
    else if (g_kb_mode == 1) set_status(TR(S_KB_ON_FM), g_kb_dev_name);
    else set_status(TR(S_KB_ON_MIDI), g_kb_dev_name);
    kb_update_label_idle();
}
static void CALLBACK kb_midi_in_cb(HMIDIIN hmi, UINT msg, DWORD_PTR inst,
                                   DWORD_PTR p1, DWORD_PTR p2)
{
    (void)hmi; (void)inst; (void)p2;
    if (msg != MIM_DATA) return;
    /* WinMM callback: only enqueue.  The service thread routes the
       event (FM synth or MIDI-out forward) within about a millisecond. */
    LONG tail = g_kb_q_tail;
    LONG next = (tail + 1) & 255;
    if (next == g_kb_q_head) return;            /* full: drop */
    g_kb_queue[tail].st = (uint8_t)(p1 & 0xff);
    g_kb_queue[tail].d1 = (uint8_t)((p1 >> 8) & 0x7f);
    g_kb_queue[tail].d2 = (uint8_t)((p1 >> 16) & 0x7f);
    InterlockedExchange(&g_kb_q_tail, next);
}
static void kb_close_in(void)
{
    if (g_midi_in) {
        midiInStop(g_midi_in);
        midiInReset(g_midi_in);
        midiInClose(g_midi_in);
        g_midi_in = NULL;
    }
    EnterCriticalSection(&g_lock);
    kb_all_off(&g_kb);
    LeaveCriticalSection(&g_lock);
}
static int kb_open_in(int dev, int save)
{
    kb_close_in();
    g_kb_dev = -1;
    g_kb_dev_name[0] = 0;
    if (dev < 0) {
        if (save) WritePrivateProfileStringW(L"MMDSP", L"MidiInDevice", L"OFF", g_ini);
        return 0;
    }
    MIDIINCAPSW caps;
    if (midiInGetDevCapsW(dev, &caps, sizeof(caps)) != MMSYSERR_NOERROR)
        return -1;
    if (midiInOpen(&g_midi_in, dev, (DWORD_PTR)kb_midi_in_cb, 0,
                   CALLBACK_FUNCTION) != MMSYSERR_NOERROR) {
        g_midi_in = NULL;
        return -1;
    }
    midiInStart(g_midi_in);
    g_kb_dev = dev;
    wcsncpy(g_kb_dev_name, caps.szPname, 127);
    g_kb_dev_name[127] = 0;
    if (save) WritePrivateProfileStringW(L"MMDSP", L"MidiInDevice", caps.szPname, g_ini);
    if (g_kb_mode == 1) wave_open();   /* ready to sound immediately */
    return 0;
}
/* Combo index 0 = Off, devices follow.  reopen=0 only rebuilds the
   list (language switch) without touching the open device. */
static void kb_fill_combo(int reopen, int announce)
{
    SendMessageW(g_kb_combo, CB_RESETCONTENT, 0, 0);
    SendMessageW(g_kb_combo, CB_ADDSTRING, 0, (LPARAM)TR(S_KB_OFF_ITEM));
    UINT n = midiInGetNumDevs();
    wchar_t saved[256] = L"";
    GetPrivateProfileStringW(L"MMDSP", L"MidiInDevice", L"", saved, 255, g_ini);
    int pick = -1, prefer = -1;
    for (UINT i = 0; i < n; i++) {
        MIDIINCAPSW caps;
        if (midiInGetDevCapsW(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
        SendMessageW(g_kb_combo, CB_ADDSTRING, 0, (LPARAM)caps.szPname);
        if (saved[0] && _wcsicmp(saved, L"OFF") && !_wcsicmp(caps.szPname, saved))
            pick = (int)i;
        if (prefer < 0 && (wcsstr(caps.szPname, L"USB") ||
                           wcsstr(caps.szPname, L"Keyboard") ||
                           wcsstr(caps.szPname, L"Keystation") ||
                           wcsstr(caps.szPname, L"MIDI")))
            prefer = (int)i;
    }
    if (!reopen) {
        SendMessageW(g_kb_combo, CB_SETCURSEL, g_kb_dev + 1, 0);
        kb_update_label_idle();
        return;
    }
    int dev;
    if (saved[0] && !_wcsicmp(saved, L"OFF")) dev = -1;      /* user chose Off */
    else if (pick >= 0) dev = pick;                          /* remembered */
    else if (n > 0) dev = prefer >= 0 ? prefer : 0;          /* plug and play */
    else dev = -1;
    SendMessageW(g_kb_combo, CB_SETCURSEL, dev + 1, 0);
    if (kb_open_in(dev, 0) != 0) {
        SendMessageW(g_kb_combo, CB_SETCURSEL, 0, 0);
        if (announce) set_status(TR(S_KB_FAIL));
        kb_update_label_idle();
    } else if (announce && dev >= 0) kb_announce();
    else kb_update_label_idle();
}
static void kb_preset_fill_combo(void)
{
    SendMessageW(g_kb_preset_combo, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < KB_PRESETS; i++)
        SendMessageW(g_kb_preset_combo, CB_ADDSTRING, 0,
                     (LPARAM)g_kb_preset_names[i][g_lang]);
    SendMessageW(g_kb_preset_combo, CB_SETCURSEL, g_kb.preset, 0);
}

/* Keyboard destination is independent of the MDX playback output:
   FM presets, MIDI hardware forwarding, or MT-32 ROM emulation. */
static void kb_forward_for_mode(int mode, int status, int d1, int d2)
{
    if (mode == 2) {
        if (!g_mt32_pipe) return;
        int type = status & 0xf0, ch = status & 0x0f;
        if (ch < 8) ch += 1;            /* keyboard ch1 -> MT-32 part 1 (ch2) */
        BYTE b[3] = {(BYTE)(type | ch), (BYTE)(d1 & 0x7f), (BYTE)(d2 & 0x7f)};
        int n = (type == 0xC0 || type == 0xD0) ? 2 : 3;
        DWORD wr = 0;
        WriteFile(g_mt32_pipe, b, n, &wr, NULL);
    } else if (mode == 0 && g_midi_out) {
        DWORD msg = (DWORD)(status & 0xff) | ((DWORD)(d1 & 0x7f) << 8) |
                    ((DWORD)(d2 & 0x7f) << 16);
        midiOutShortMsg(g_midi_out, msg);
    }
}
static void kb_forward_cb(void *ctx, int status, int d1, int d2)
{
    (void)ctx;
    kb_forward_for_mode(g_kb_mode, status, d1, d2);
}
static const wchar_t *kb_mode_name(int mode)
{
    return mode == 2 ? L"MT-32 ROM" : mode == 1 ? TR(S_KB_DEST_FM) : TR(S_MIDI_HW);
}
/* Show only the controls that belong to the selected routes, so the
   lower GUI reads as three zones instead of one crowded row. */
static void update_lower_ui(void)
{
    if (!g_hwnd) return;
    if (g_wave_combo) ShowWindow(g_wave_combo, g_out_mode == 1 ? SW_SHOW : SW_HIDE);
    if (g_btn_wave_test) ShowWindow(g_btn_wave_test, g_out_mode == 1 ? SW_SHOW : SW_HIDE);
    if (g_midi_combo) ShowWindow(g_midi_combo, g_out_mode == 0 ? SW_SHOW : SW_HIDE);
    if (g_rom_label) {
        ShowWindow(g_rom_label, g_out_mode == 2 ? SW_SHOW : SW_HIDE);
        SetWindowTextW(g_rom_label,
            mt32_check_roms(NULL, 0) ? TR(S_ROM_FOUND) : TR(S_ROM_MISSING_SHORT));
    }
    if (g_device_label)
        SetWindowTextW(g_device_label,
            g_out_mode == 1 ? TR(S_WAVE_DEV) :
            g_out_mode == 2 ? TR(S_ROM_STATUS) : L"MIDI OUT:");
    HWND preset_label = GetDlgItem(g_hwnd, 204);
    if (preset_label) ShowWindow(preset_label, g_kb_mode == 1 ? SW_SHOW : SW_HIDE);
    if (g_kb_preset_combo) ShowWindow(g_kb_preset_combo, g_kb_mode == 1 ? SW_SHOW : SW_HIDE);
    if (g_kb_detail_label) {
        ShowWindow(g_kb_detail_label, g_kb_mode == 1 ? SW_HIDE : SW_SHOW);
        if (g_kb_mode == 2) {
            SetWindowTextW(g_kb_detail_label,
                mt32_check_roms(NULL, 0) ? TR(S_ROM_FOUND) : TR(S_ROM_MISSING_SHORT));
        } else if (g_kb_mode == 0) {
            wchar_t dev[256] = L"", buf[320];
            if (g_midi_combo) GetWindowTextW(g_midi_combo, dev, 255);
            _snwprintf(buf, 319, TR(S_KB_DETAIL_MIDI), dev[0] ? dev : TR(S_NO_MIDI));
            SetWindowTextW(g_kb_detail_label, buf);
        }
    }
    if (g_kb_radio_fm) {
        SendMessageW(g_kb_radio_fm, BM_SETCHECK, g_kb_mode == 1 ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(g_kb_radio_midi, BM_SETCHECK, g_kb_mode == 0 ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(g_kb_radio_mt32, BM_SETCHECK, g_kb_mode == 2 ? BST_CHECKED : BST_UNCHECKED, 0);
        InvalidateRect(g_kb_radio_fm, NULL, TRUE);
        InvalidateRect(g_kb_radio_midi, NULL, TRUE);
        InvalidateRect(g_kb_radio_mt32, NULL, TRUE);
    }
    kb_update_label_idle();
}
static void set_kb_output(int mode, int announce)
{
    if (mode < 0 || mode > 2) mode = 1;
    int mt32_wanted = (mode == 2);
    if (mode == 2 && !mt32_bridge_start()) mode = 1;  /* missing ROM: fall back FM */
    if (mode != g_kb_mode) {
        for (int ch = 0; ch < 16; ch++) {   /* no stuck notes on old route */
            kb_forward_for_mode(g_kb_mode, 0xB0 | ch, 123, 0);
            kb_forward_for_mode(g_kb_mode, 0xB0 | ch, 64, 0);
        }
        EnterCriticalSection(&g_lock);
        kb_all_off(&g_kb);
        LeaveCriticalSection(&g_lock);
    }
    g_kb_mode = mode;
    if (mode == 1) wave_open();
    WritePrivateProfileStringW(L"MMDSP", L"KbOutput",
        mode == 2 ? L"MT32" : mode == 1 ? L"FM" : L"MIDI", g_ini);
    update_lower_ui();
    if (announce) {
        if (mt32_wanted && mode == 1) set_status(TR(S_MT32_MISSING));
        else set_status(TR(S_KB_DEST_SET), kb_mode_name(mode));
    }
}
/* Keyboard service: route queued MIDI IN events (~1ms poll), and pump
   FM audio while no MDX is playing so keys sound immediately.  During
   FM MDX playback the play thread mixes keyboard voices in instead. */
static DWORD WINAPI kb_thread(LPVOID arg)
{
    (void)arg;
    while (!g_kb_stop) {
        int did = 0;
        while (g_kb_q_head != g_kb_q_tail) {
            KbEvent ev = g_kb_queue[g_kb_q_head];
            InterlockedExchange(&g_kb_q_head, (g_kb_q_head + 1) & 255);
            EnterCriticalSection(&g_lock);
            int is_on = kb_route(&g_kb, g_kb_mode == 1, ev.st, ev.d1, ev.d2,
                                 kb_forward_cb, NULL);
            int note = g_kb.last_note, vel = g_kb.last_vel;
            int preset = g_kb.preset;
            LeaveCriticalSection(&g_lock);
            if (is_on && g_hwnd)
                PostMessageW(g_hwnd, WM_APP_KBNOTE,
                             (WPARAM)(note | (vel << 8) | (preset << 16)), 0);
            did = 1;
        }
        if (g_kb_mode == 1 && g_midi_in && !(g_playing && g_out_fm) &&
            (LONG)(GetTickCount() - g_kb_pump_hold_until) >= 0) {
            if (!g_wave && wave_open() != 0) { Sleep(50); continue; }
            int queued = 0;
            for (int b = 0; b < WAVE_BUFS; b++)
                if (g_wave_queued[b] && !(g_wave_hdr[b].dwFlags & WHDR_DONE))
                    queued++;
            WAVEHDR *hdr = &g_wave_hdr[g_wave_next];
            if (queued >= 2 || (g_wave_queued[g_wave_next] &&
                                !(hdr->dwFlags & WHDR_DONE))) {
                Sleep(1);
                continue;
            }
            EnterCriticalSection(&g_wave_lock);
            if (!(g_playing && g_out_fm) && g_wave) {
                EnterCriticalSection(&g_lock);
                kb_render(&g_kb, g_wave_data[g_wave_next], WAVE_FRAMES,
                          g_player.master_vol);
                LeaveCriticalSection(&g_lock);
                hdr->dwFlags &= ~WHDR_DONE;
                g_wave_queued[g_wave_next] = 1;
                if (waveOutWrite(g_wave, hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
                    g_wave_queued[g_wave_next] = 0;
                    hdr->dwFlags |= WHDR_DONE;
                    Sleep(20);
                }
                g_wave_next = (g_wave_next + 1) % WAVE_BUFS;
            }
            LeaveCriticalSection(&g_wave_lock);
            did = 1;
        }
        if (!did) Sleep(1);
    }
    return 0;
}

/* ---- FM waveOut ---- */
static int wave_open(void)
{
    if (g_wave) return 0;
    WAVEFORMATEX fmt; memset(&fmt, 0, sizeof(fmt));
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = 2;
    fmt.nSamplesPerSec = FM_SR;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = 4;
    fmt.nAvgBytesPerSec = FM_SR * 4;
    UINT dev = g_wave_dev < 0 ? WAVE_MAPPER : (UINT)g_wave_dev;
    if (waveOutOpen(&g_wave, dev, &fmt, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
        g_wave = NULL;
        return -1;
    }
    /* Device volume full; the app master-volume slider controls level.
       (A muted per-device mixer entry was another way FM could be silent
       while external MIDI still sounded.) */
    waveOutSetVolume(g_wave, 0xFFFFFFFF);
    for (int i = 0; i < WAVE_BUFS; i++) {
        memset(&g_wave_hdr[i], 0, sizeof(WAVEHDR));
        g_wave_hdr[i].lpData = (LPSTR)g_wave_data[i];
        g_wave_hdr[i].dwBufferLength = WAVE_FRAMES * 4;
        if (waveOutPrepareHeader(g_wave, &g_wave_hdr[i], sizeof(WAVEHDR))
                != MMSYSERR_NOERROR) {
            waveOutClose(g_wave);
            g_wave = NULL;
            return -1;
        }
        /* Mark free AFTER prepare: prepare may clear dwFlags, and the old
           code set WHDR_DONE before prepare, so the playback thread could
           wait forever for a first buffer that was never queued -> FM
           silence while MIDI worked.  g_wave_queued is the real bookkeeping. */
        g_wave_hdr[i].dwFlags |= WHDR_DONE;
        g_wave_queued[i] = 0;
    }
    g_wave_next = 0;
    g_wave_error = 0;
    if (g_wave_dev < 0) {
        wcsncpy(g_wave_dev_name, TR(S_WAVE_DEFAULT), 127);
    } else {
        WAVEOUTCAPSW caps;
        if (waveOutGetDevCapsW((UINT)g_wave_dev, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
            wcsncpy(g_wave_dev_name, caps.szPname, 127);
        else
            wcsncpy(g_wave_dev_name, TR(S_WAVE_DEV), 127);
    }
    g_wave_dev_name[127] = 0;
    return 0;
}
static void wave_stop(void)
{
    EnterCriticalSection(&g_wave_lock);
    if (g_wave) {
        waveOutReset(g_wave);
        for (int i = 0; i < WAVE_BUFS; i++) g_wave_queued[i] = 0;
    }
    LeaveCriticalSection(&g_wave_lock);
}
static void wave_close(void)
{
    EnterCriticalSection(&g_wave_lock);
    if (g_wave) {
        waveOutReset(g_wave);
        for (int i = 0; i < WAVE_BUFS; i++) {
            g_wave_queued[i] = 0;
            waveOutUnprepareHeader(g_wave, &g_wave_hdr[i], sizeof(WAVEHDR));
        }
        waveOutClose(g_wave);
        g_wave = NULL;
    }
    LeaveCriticalSection(&g_wave_lock);
}
static void wave_fill_combo(void)
{
    SendMessageW(g_wave_combo, CB_RESETCONTENT, 0, 0);
    { wchar_t label[160]; _snwprintf(label, 159, TR(S_FM_AUDIO), TR(S_WAVE_DEFAULT));
      SendMessageW(g_wave_combo, CB_ADDSTRING, 0, (LPARAM)label); }
    wchar_t saved[256] = L"";
    GetPrivateProfileStringW(L"MMDSP", L"WaveDevice", L"", saved, 255, g_ini);
    UINT n = waveOutGetNumDevs();
    int pick = 0;
    g_wave_dev = -1;
    for (UINT i = 0; i < n; i++) {
        WAVEOUTCAPSW caps;
        if (waveOutGetDevCapsW(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
        wchar_t label[160];
        _snwprintf(label, 159, TR(S_FM_AUDIO), caps.szPname);
        SendMessageW(g_wave_combo, CB_ADDSTRING, 0, (LPARAM)label);
        if (saved[0] && !_wcsicmp(caps.szPname, saved)) {
            pick = (int)i + 1;
            g_wave_dev = (int)i;
            wcsncpy(g_wave_dev_name, caps.szPname, 127);
        }
    }
    SendMessageW(g_wave_combo, CB_SETCURSEL, pick, 0);
}
/* Short test tone through the selected FM audio device, independent of
   any song, so the output route can be checked in one click. */
static void wave_test_tone(void)
{
    if (g_playing) {
        set_status(TR(S_TEST_PLAYING));
        return;
    }
    if (wave_open() != 0) {
        set_status(TR(S_FM_DEV_FAIL));
        return;
    }
    g_kb_pump_hold_until = GetTickCount() + 700;  /* let the tone play out */
    wave_stop();
    if (g_wave) waveOutRestart(g_wave);
    for (int b = 0; b < WAVE_BUFS; b++) {
        for (int i = 0; i < WAVE_FRAMES; i++) {
            double t = (b * WAVE_FRAMES + i) / (double)FM_SR;
            double env = exp(-t * 5.0);
            int16_t v = (int16_t)(sin(t * 6.283185307179586 * 660.0) * env * 14000);
            g_wave_data[b][i * 2] = v;
            g_wave_data[b][i * 2 + 1] = v;
        }
        g_wave_hdr[b].dwFlags &= ~WHDR_DONE;
        g_wave_queued[b] = 1;
        if (waveOutWrite(g_wave, &g_wave_hdr[b], sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            g_wave_queued[b] = 0;
            set_status(TR(S_TEST_FAIL));
            return;
        }
    }
    set_status(TR(S_TEST_SENT), g_wave_dev_name);
}
/* Switch output FM <-> MIDI.  Sounding notes stop on the old output;
   the song position keeps going and new notes sound on the new output. */
static void set_output(int mode, int announce)
{
    int mt32_wanted = (mode == 2);
    if (mode == 2 && !mt32_bridge_start()) mode = 1; /* missing ROM: prompt below, fall back FM */
    int fm = (mode == 1);
    if (mode == g_out_mode && announce) return;
    int mt32_fallback = (mt32_wanted && mode == 1);
    EnterCriticalSection(&g_lock);
    player_all_notes_off(&g_player);        /* stop notes on old output */
    g_out_mode = mode;
    g_out_fm = fm;
    g_player.out_fm = fm;
    g_player.fm.tick_acc = 0;
    if (!fm) {  /* resend voice/pan/volume/bend state to MIDI device */
        for (int t = 0; t < FM_TRACKS; t++) {
            Track *tr = &g_player.tr[t];
            if (tr->voice >= 0) {
                int prog = g_player.program_map[tr->voice & 0xff];
                if (prog < 0) prog = tr->voice & 0x7f;
                p_midi(&g_player, 0xC0 | t, prog, 0);
            }
            int pan = tr->pan == 1 ? 0 : tr->pan == 2 ? 127 : 64;
            p_midi(&g_player, 0xB0 | t, 10, pan);
            p_midi(&g_player, 0xB0 | t, 7,
                   volume_to_vel(tr->volume) * g_player.master_vol / 127);
            tr->bend_sent = -99999;
            send_bend(&g_player, t, 1);
        }
    }
    LeaveCriticalSection(&g_lock);
    if (fm) {
        if (wave_open() != 0 && announce)
            set_status(TR(S_FM_OPEN_FAIL));
        else if (g_wave && !g_paused) waveOutRestart(g_wave);
    } else if (g_kb_mode != 1) {
        wave_stop();       /* keep wave alive for independent FM keyboard */
    }
    SendMessageW(g_radio_fm, BM_SETCHECK, mode == 1 ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(g_radio_midi, BM_SETCHECK, mode == 0 ? BST_CHECKED : BST_UNCHECKED, 0);
    if (g_radio_mt32) SendMessageW(g_radio_mt32, BM_SETCHECK, mode == 2 ? BST_CHECKED : BST_UNCHECKED, 0);
    if (g_radio_fm) InvalidateRect(g_radio_fm, NULL, TRUE);
    if (g_radio_midi) InvalidateRect(g_radio_midi, NULL, TRUE);
    if (g_radio_mt32) InvalidateRect(g_radio_mt32, NULL, TRUE);
    WritePrivateProfileStringW(L"MMDSP", L"Output",
        mode == 2 ? L"MT32" : mode == 1 ? L"FM" : L"MIDI", g_ini);
    update_lower_ui();
    if (announce) {
        if (mt32_fallback) set_status(TR(S_MT32_MISSING));
        else if (mode == 2) set_status(TR(S_OUT_MT32));
        else if (fm) set_status(TR(S_OUT_FM), g_wave_dev_name);
        else set_status(TR(S_OUT_MIDI));
    }
    InvalidateRect(g_hwnd, NULL, FALSE);
}

/* ---- playback thread ---- */
static DWORD WINAPI play_thread(LPVOID arg)
{
    (void)arg;
    LARGE_INTEGER freq, next, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&next);
    long ui_counter = 0;
    while (!g_stop_thread) {
        if (g_paused) {
            Sleep(20);
            QueryPerformanceCounter(&next);
            continue;
        }
        if (g_out_fm) {
            if (!g_wave && wave_open() != 0) { Sleep(50); continue; }
            WAVEHDR *hdr = &g_wave_hdr[g_wave_next];
            while (g_wave_queued[g_wave_next] && !(hdr->dwFlags & WHDR_DONE)
                   && !g_stop_thread && g_out_fm && !g_paused)
                Sleep(1);
            g_wave_queued[g_wave_next] = 0;
            if (g_stop_thread) break;
            if (!g_out_fm || g_paused) continue;
            EnterCriticalSection(&g_lock);
            int done_frames = 0;
            while (done_frames < WAVE_FRAMES && !g_player.ended) {
                if (g_player.fm.tick_acc <= 0) {
                    player_tick(&g_player);
                    double spb = g_player.bpm > 0 ? g_player.bpm : 120;
                    g_player.fm.tick_acc += FM_SR * 60.0 / (spb * 48.0);
                    if (g_player.ended) break;
                }
                int n = (int)ceil(g_player.fm.tick_acc);
                if (n > WAVE_FRAMES - done_frames) n = WAVE_FRAMES - done_frames;
                if (n < 1) n = 1;
                fm_render_kb(&g_player, &g_kb, g_wave_data[g_wave_next] + done_frames * 2, n);
                g_player.fm.tick_acc -= n;
                done_frames += n;
            }
            if (done_frames < WAVE_FRAMES)  /* tail / ended: silence */
                memset(g_wave_data[g_wave_next] + done_frames * 2, 0,
                       (WAVE_FRAMES - done_frames) * 4);
            int ended_fm = g_player.ended;
            LeaveCriticalSection(&g_lock);
            hdr->dwFlags &= ~WHDR_DONE;
            g_wave_queued[g_wave_next] = 1;
            if (waveOutWrite(g_wave, hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
                g_wave_queued[g_wave_next] = 0;
                hdr->dwFlags |= WHDR_DONE;
                g_wave_error = 1;
                Sleep(50);
            }
            g_wave_next = (g_wave_next + 1) % WAVE_BUFS;
            if (++ui_counter >= 2) {
                ui_counter = 0;
                PostMessageW(g_hwnd, WM_APP_TICKUI, 0, 0);
            }
            if (ended_fm) {
                /* let queued audio drain briefly, then finish */
                for (int i = 0; i < 40 && !g_stop_thread; i++) {
                    int busy = 0;
                    for (int b = 0; b < WAVE_BUFS; b++)
                        if (g_wave_queued[b] && !(g_wave_hdr[b].dwFlags & WHDR_DONE)) busy = 1;
                    if (!busy) break;
                    Sleep(5);
                }
                break;
            }
            continue;
        }
        EnterCriticalSection(&g_lock);
        double bpm = g_player.bpm;
        int ended = g_player.ended;
        if (!ended) player_tick(&g_player);
        ended = g_player.ended;
        LeaveCriticalSection(&g_lock);
        if (ended) break;
        double interval = 60.0 / (bpm * 48.0);
        next.QuadPart += (LONGLONG)(interval * (double)freq.QuadPart);
        QueryPerformanceCounter(&now);
        LONGLONG remain = next.QuadPart - now.QuadPart;
        if (remain > 0) {
            DWORD ms = (DWORD)(remain * 1000 / freq.QuadPart);
            if (ms > 1) Sleep(ms - 1);
            while (!g_stop_thread && !g_paused) {
                QueryPerformanceCounter(&now);
                if (now.QuadPart >= next.QuadPart) break;
                Sleep(0);
            }
        } else if (remain < -freq.QuadPart / 2) {
            next = now;   /* fell far behind: resync */
        }
        if (++ui_counter >= 6) {   /* ~ every 50ms at typical tempo */
            ui_counter = 0;
            PostMessageW(g_hwnd, WM_APP_TICKUI, 0, 0);
        }
    }
    g_playing = 0;
    if (!g_stop_thread) PostMessageW(g_hwnd, WM_APP_SONG_END, 0, 0);
    return 0;
}

static void stop_playback(int join)
{
    g_stop_thread = 1;
    g_paused = 0;
    if (g_thread) {
        if (join) WaitForSingleObject(g_thread, 3000);
        CloseHandle(g_thread);
        g_thread = NULL;
    }
    EnterCriticalSection(&g_lock);
    player_all_notes_off(&g_player);
    LeaveCriticalSection(&g_lock);
    wave_stop();
    g_playing = 0;
    SetWindowTextW(g_btn_play, TR(S_PLAY));
}

static int play_entry(int idx)
{
    if (idx < 0 || idx >= g_count) return -1;
    if (g_out_mode == 0 && !g_midi_out) {
        set_status(TR(S_NO_MIDI_OUT));
        return -1;
    }
    if (g_out_fm && wave_open() != 0) {
        set_status(TR(S_FM_OPEN_FAIL));
        return -1;
    }
    stop_playback(1);
    FILE *f = wfopen_long(g_entries[idx].path, L"rb");
    if (!f) { set_status(TR(S_OPEN_FAIL), g_entries[idx].rel); return -1; }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 64 * 1024 * 1024) { fclose(f); set_status(TR(S_BAD_SIZE)); return -1; }
    uint8_t *data = malloc(size);
    if (fread(data, 1, size, f) != (size_t)size) { fclose(f); free(data); return -1; }
    fclose(f);
    EnterCriticalSection(&g_lock);
    int rc = player_load(&g_player, data, size);
    if (rc != 0) { free(data); LeaveCriticalSection(&g_lock);
                   set_status(TR(S_NOT_MDX), g_entries[idx].rel); return -1; }
    g_player.loop_setting = g_loop_setting;
    LeaveCriticalSection(&g_lock);
    g_current = idx;
    wcsncpy(g_now_title, g_entries[idx].title[0] ? g_entries[idx].title : g_entries[idx].rel, 511);
    wcsncpy(g_now_file, g_entries[idx].rel, MAX_PATH - 1);
    if (g_out_fm) {
        wave_stop();
        if (g_wave) waveOutRestart(g_wave);
    } else if (g_out_mode == 0) midi_sysex_gs_reset();
    if (!g_out_fm) {
        for (int ch = 0; ch < FM_TRACKS; ch++) {
            midi_cb(NULL, 0xB0|ch, 101, 0); midi_cb(NULL, 0xB0|ch, 100, 0);
            midi_cb(NULL, 0xB0|ch, 6, 24);  midi_cb(NULL, 0xB0|ch, 38, 0);
            midi_cb(NULL, 0xB0|ch, 101, 127); midi_cb(NULL, 0xB0|ch, 100, 127);
            midi_cb(NULL, 0xB0|ch, 7, 100);
        }
        midi_cb(NULL, 0xC0 | 9, 0, 0);   /* drum kit */
    }
    g_stop_thread = 0;
    g_paused = 0;
    g_playing = 1;
    g_thread = CreateThread(NULL, 0, play_thread, NULL, 0, NULL);
    SetWindowTextW(g_btn_play, TR(S_PAUSE));
    if (g_out_mode == 2) set_status(TR(S_NOW_MT32), g_entries[idx].rel);
    else if (g_out_fm) set_status(TR(S_NOW_FM), g_wave_dev_name, g_entries[idx].rel);
    else set_status(TR(S_NOW), g_entries[idx].rel);
    /* highlight in list if visible */
    for (int i = 0; i < g_view_count; i++)
        if (g_view[i] == idx) { SendMessageW(g_list, LB_SETCURSEL, i, 0); break; }
    InvalidateRect(g_hwnd, NULL, FALSE);
    return 0;
}

static int selected_entry(void)
{
    int sel = (int)SendMessageW(g_list, LB_GETCURSEL, 0, 0);
    if (sel < 0 || sel >= g_view_count) return g_current >= 0 ? g_current : (g_view_count ? g_view[0] : -1);
    return g_view[sel];
}

static void play_relative(int delta)
{
    if (g_view_count == 0) return;
    int pos = 0;
    for (int i = 0; i < g_view_count; i++) if (g_view[i] == g_current) pos = i;
    pos = (pos + delta + g_view_count) % g_view_count;
    play_entry(g_view[pos]);
}

static const wchar_t *loop_label(void)
{
    return g_loop_setting < 0 ? TR(S_LOOP_INF) :
           g_loop_setting == 0 ? TR(S_LOOP_OFF) :
           g_loop_setting == 1 ? TR(S_LOOP_1) : TR(S_LOOP_2);
}

static void paint_panel(HDC hdc, RECT *rc)
{
    HBRUSH bg = CreateSolidBrush(RGB(0, 0, 0));
    FillRect(hdc, rc, bg);
    DeleteObject(bg);
    SetBkMode(hdc, TRANSPARENT);
    /* title */
    SelectObject(hdc, g_font_big);
    SetTextColor(hdc, RGB(0, 255, 255));
    wchar_t line[1024];
    _snwprintf(line, 1023, L"MMDSP  %s", g_now_title[0] ? g_now_title : TR(S_NOT_PLAYING));
    TextOutW(hdc, 14, 8, line, (int)wcslen(line));
    SelectObject(hdc, g_font);
    SetTextColor(hdc, RGB(190, 255, 190));
    EnterCriticalSection(&g_lock);
    double bpm = g_player.bpm;
    long ticks = g_player.tick_count;
    int tracks = g_player.song.num_tracks;
    int levels[MAX_TRACKS], notes[MAX_TRACKS], used[MAX_TRACKS];
    for (int t = 0; t < MAX_TRACKS; t++) {
        levels[t] = g_player.tr[t].level;
        notes[t] = g_player.tr[t].note >= 0 ? g_player.tr[t].note : g_player.tr[t].ui_note;
        used[t] = g_player.tr[t].used;
    }
    LeaveCriticalSection(&g_lock);
    double secs = bpm > 0 ? ticks / (bpm * 48.0) : 0;
    _snwprintf(line, 1023, L"%s   BPM %.1f   %02d:%02d   %s %d   %s%s",
               g_now_file, bpm, (int)secs / 60, (int)secs % 60, TR(S_CHANNELS), tracks,
               g_paused ? TR(S_PAUSED) : g_playing ? TR(S_PLAYING) : TR(S_STOPPED),
               g_continuous ? TR(S_CONT_SUFFIX) : L"");
    TextOutW(hdc, 14, 44, line, (int)wcslen(line));
    /* channel meters: A-H FM, P-W PCM */
    static const char *note_names[12] = {"C","C#","D","D#","E","F","F#","G","G#","A","A#","B"};
    int width = rc->right - rc->left;
    int col_w = (width - 28) / 16;
    if (col_w < 34) col_w = 34;
    SelectObject(hdc, g_font_mono);
    for (int t = 0; t < MAX_TRACKS; t++) {
        int x = 14 + t * col_w;
        wchar_t lab[8];
        _snwprintf(lab, 7, L"%c", t < 8 ? 'A' + t : 'P' + t - 8);
        SetTextColor(hdc, used[t] ? RGB(255, 255, 0) : RGB(150, 150, 150));
        TextOutW(hdc, x + col_w/2 - 5, 72, lab, 1);
        /* bar background */
        RECT bar = {x + 4, 94, x + col_w - 6, 150};
        HBRUSH bb = CreateSolidBrush(RGB(24, 24, 24));
        FillRect(hdc, &bar, bb); DeleteObject(bb);
        int h = levels[t] * 56 / 127;
        if (h > 0) {
            RECT fill = {bar.left, bar.bottom - h, bar.right, bar.bottom};
            COLORREF col = t < 8 ? RGB(0, 220, 80) : RGB(255, 160, 0);
            if (levels[t] > 105) col = RGB(255, 60, 60);
            HBRUSH fb = CreateSolidBrush(col);
            FillRect(hdc, &fill, fb); DeleteObject(fb);
        }
        if (used[t] && notes[t] >= 0) {
            wchar_t nn[16];
            if (t < 8) _snwprintf(nn, 15, L"%hs%d", note_names[notes[t] % 12], notes[t] / 12 - 1);
            else _snwprintf(nn, 15, L"d%d", notes[t]);
            SetTextColor(hdc, RGB(180, 255, 180));
            TextOutW(hdc, x + 2, 154, nn, (int)wcslen(nn));
        }
    }
    SetTextColor(hdc, RGB(190, 240, 190));
    SelectObject(hdc, g_font);
    const wchar_t *hint = g_out_mode == 2 ? TR(S_HINT_MT32) : g_out_fm ? TR(S_HINT_FM) : TR(S_HINT_MIDI);
    TextOutW(hdc, 14, 176, hint, (int)wcslen(hint));
}


static void apply_language(HWND hwnd)
{
    SetWindowTextW(hwnd, TR(S_TITLE));
    SetWindowTextW(g_btn_play, g_playing ? (g_paused ? TR(S_RESUME) : TR(S_PAUSE)) : TR(S_PLAY));
    SetWindowTextW(GetDlgItem(hwnd, ID_STOP), TR(S_STOP));
    SetWindowTextW(GetDlgItem(hwnd, ID_PREV), TR(S_PREV));
    SetWindowTextW(GetDlgItem(hwnd, ID_NEXT), TR(S_NEXT));
    SetWindowTextW(g_btn_cont, TR(S_CONT));
    SetWindowTextW(g_btn_loop, loop_label());
    SetWindowTextW(GetDlgItem(hwnd, ID_RESCAN), TR(S_RESCAN));
    SetWindowTextW(GetDlgItem(hwnd, ID_FOLDER), TR(S_FOLDER));
    SendMessageW(g_filter, EM_SETCUEBANNER, TRUE, (LPARAM)TR(S_FILTER));
    SetWindowTextW(GetDlgItem(hwnd, 210), TR(S_ZONE_OUTPUT));
    SetWindowTextW(GetDlgItem(hwnd, 211), TR(S_ZONE_KB));
    SetWindowTextW(GetDlgItem(hwnd, 212), TR(S_ZONE_STATUS));
    SetWindowTextW(GetDlgItem(hwnd, 206), TR(S_KB_DEST));
    SetWindowTextW(g_radio_fm, TR(S_FM_LOCAL));
    SetWindowTextW(g_radio_midi, TR(S_MIDI_HW));
    if (g_radio_mt32) SetWindowTextW(g_radio_mt32, L"MT-32 ROM");
    if (g_kb_radio_fm) {
        SetWindowTextW(g_kb_radio_fm, TR(S_KB_DEST_FM));
        SetWindowTextW(g_kb_radio_midi, TR(S_MIDI_HW));
        SetWindowTextW(g_kb_radio_mt32, L"MT-32 ROM");
    }
    SetWindowTextW(g_btn_wave_test, TR(S_FM_TEST));
    SetWindowTextW(GetDlgItem(hwnd, 200), TR(S_VOLUME));
    SetWindowTextW(GetDlgItem(hwnd, 203), TR(S_KB_IN));
    SetWindowTextW(GetDlgItem(hwnd, 204), TR(S_KB_PRESET));
    SetWindowTextW(GetDlgItem(hwnd, ID_KB_REFRESH), TR(S_KB_REFRESH));
    InvalidateRect(g_btn_cont, NULL, TRUE);
    InvalidateRect(g_radio_fm, NULL, TRUE);
    InvalidateRect(g_radio_midi, NULL, TRUE);
    if (g_radio_mt32) InvalidateRect(g_radio_mt32, NULL, TRUE);
    if (g_kb_radio_fm) {
        InvalidateRect(g_kb_radio_fm, NULL, TRUE);
        InvalidateRect(g_kb_radio_midi, NULL, TRUE);
        InvalidateRect(g_kb_radio_mt32, NULL, TRUE);
    }
    update_lower_ui();
    kb_fill_combo(0, 0);
    kb_preset_fill_combo();
    if (g_wave_dev < 0) wcsncpy(g_wave_dev_name, TR(S_WAVE_DEFAULT), 127);
    wave_fill_combo();
    if (midiOutGetNumDevs() == 0) {
        SendMessageW(g_midi_combo, CB_RESETCONTENT, 0, 0);
        SendMessageW(g_midi_combo, CB_ADDSTRING, 0, (LPARAM)TR(S_NO_MIDI));
        SendMessageW(g_midi_combo, CB_SETCURSEL, 0, 0);
    }
    InvalidateRect(hwnd, NULL, FALSE);
}

static void layout(HWND hwnd)
{
    RECT rc; GetClientRect(hwnd, &rc);
    int w = rc.right, h = rc.bottom;
    int panel_h = 202;
    /* Lower GUI is three labelled zones under the transport row:
       playback output / USB keyboard / volume & status. */
    int ctrl_y = h - 244;
    if (ctrl_y < panel_h + 40) ctrl_y = panel_h + 40;
    MoveWindow(g_list, 8, panel_h + 4, w - 16, ctrl_y - panel_h - 10, TRUE);
    int x = 8;
    struct { HWND h; int w; } row1[] = {
        {g_btn_play, 96}, {GetDlgItem(hwnd, ID_STOP), 80},
        {GetDlgItem(hwnd, ID_PREV), 88}, {GetDlgItem(hwnd, ID_NEXT), 88},
        {g_btn_cont, 122}, {g_btn_loop, 126},
        {GetDlgItem(hwnd, ID_RESCAN), 104}, {GetDlgItem(hwnd, ID_FOLDER), 152},
    };
    for (size_t i = 0; i < sizeof(row1)/sizeof(row1[0]); i++) {
        MoveWindow(row1[i].h, x, ctrl_y, row1[i].w, 30, TRUE);
        x += row1[i].w + 6;
    }
    MoveWindow(g_filter, x, ctrl_y, w - x - 8 > 120 ? w - x - 8 : 120, 30, TRUE);

    /* Zone 1: playback output (MDX) — route segmented + its device only */
    int zy = ctrl_y + 38;
    g_zone_output = (RECT){8, zy, w - 8, zy + 62};
    MoveWindow(GetDlgItem(hwnd, 210), 18, zy + 3, 260, 20, TRUE);
    int oy = zy + 26;
    MoveWindow(g_radio_fm, 16, oy, 150, 30, TRUE);
    MoveWindow(g_radio_midi, 172, oy, 190, 30, TRUE);
    if (g_radio_mt32) MoveWindow(g_radio_mt32, 368, oy, 140, 30, TRUE);
    MoveWindow(g_device_label, 516, oy + 5, 160, 24, TRUE);
    int dev_x = 682, dev_w = w - dev_x - 116;
    if (dev_w < 220) dev_w = 220;
    MoveWindow(g_midi_combo, dev_x, oy + 2, dev_w, 200, TRUE);
    MoveWindow(g_wave_combo, dev_x, oy + 2, dev_w, 200, TRUE);
    MoveWindow(g_rom_label, dev_x, oy + 5, dev_w + 104, 24, TRUE);
    MoveWindow(g_btn_wave_test, dev_x + dev_w + 8, oy + 2, 96, 26, TRUE);

    /* Zone 2: USB keyboard — IN device row, then sound route row */
    zy = ctrl_y + 106;
    g_zone_kb = (RECT){8, zy, w - 8, zy + 86};
    MoveWindow(GetDlgItem(hwnd, 211), 18, zy + 3, 260, 20, TRUE);
    int ky = zy + 24;
    MoveWindow(GetDlgItem(hwnd, 203), 16, ky + 4, 104, 24, TRUE);
    MoveWindow(g_kb_combo, 124, ky, 300, 200, TRUE);
    MoveWindow(GetDlgItem(hwnd, ID_KB_REFRESH), 432, ky + 2, 84, 26, TRUE);
    MoveWindow(g_kb_note_label, 528, ky + 4, w - 528 - 16 > 220 ? w - 528 - 16 : 220, 24, TRUE);
    ky = zy + 54;
    MoveWindow(GetDlgItem(hwnd, 206), 16, ky + 5, 128, 24, TRUE);
    if (g_kb_radio_fm) {
        MoveWindow(g_kb_radio_fm, 148, ky, 118, 28, TRUE);
        MoveWindow(g_kb_radio_midi, 272, ky, 150, 28, TRUE);
        MoveWindow(g_kb_radio_mt32, 428, ky, 140, 28, TRUE);
    }
    MoveWindow(GetDlgItem(hwnd, 204), 582, ky + 5, 82, 24, TRUE);
    MoveWindow(g_kb_preset_combo, 668, ky + 1, 190, 160, TRUE);
    MoveWindow(g_kb_detail_label, 582, ky + 5, w - 582 - 16 > 260 ? w - 582 - 16 : 260, 24, TRUE);

    /* Zone 3: volume + status + language */
    zy = ctrl_y + 198;
    g_zone_status = (RECT){8, zy, w - 8, zy + 42};
    MoveWindow(GetDlgItem(hwnd, 212), 18, zy + 11, 118, 24, TRUE);
    MoveWindow(GetDlgItem(hwnd, 200), 142, zy + 11, 60, 24, TRUE);
    MoveWindow(g_vol, 206, zy + 9, 188, 26, TRUE);
    MoveWindow(g_status, 408, zy + 11, w - 408 - 196, 24, TRUE);
    MoveWindow(GetDlgItem(hwnd, 202), w - 184, zy + 11, 78, 24, TRUE);
    MoveWindow(g_lang_combo, w - 104, zy + 8, 88, 120, TRUE);
    InvalidateRect(hwnd, &g_zone_output, FALSE);
    InvalidateRect(hwnd, &g_zone_kb, FALSE);
    InvalidateRect(hwnd, &g_zone_status, FALSE);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        g_font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                             0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft JhengHei UI");
        g_font_big = CreateFontW(-24, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                                 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft JhengHei UI");
        g_font_mono = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                  0, 0, CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");
        DWORD btn = WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON;
        g_list = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
            0, 0, 100, 100, hwnd, (HMENU)ID_LIST, NULL, NULL);
        g_btn_play = CreateWindowW(L"BUTTON", TR(S_PLAY), btn, 0,0,10,10, hwnd, (HMENU)ID_PLAY, NULL, NULL);
        CreateWindowW(L"BUTTON", TR(S_STOP), btn, 0,0,10,10, hwnd, (HMENU)ID_STOP, NULL, NULL);
        CreateWindowW(L"BUTTON", TR(S_PREV), btn, 0,0,10,10, hwnd, (HMENU)ID_PREV, NULL, NULL);
        CreateWindowW(L"BUTTON", TR(S_NEXT), btn, 0,0,10,10, hwnd, (HMENU)ID_NEXT, NULL, NULL);
        g_btn_cont = CreateWindowW(L"BUTTON", TR(S_CONT), btn | BS_OWNERDRAW, 0,0,10,10, hwnd, (HMENU)ID_CONT, NULL, NULL);
        g_btn_loop = CreateWindowW(L"BUTTON", loop_label(), btn, 0,0,10,10, hwnd, (HMENU)ID_LOOP, NULL, NULL);
        CreateWindowW(L"BUTTON", TR(S_RESCAN), btn, 0,0,10,10, hwnd, (HMENU)ID_RESCAN, NULL, NULL);
        CreateWindowW(L"BUTTON", TR(S_FOLDER), btn, 0,0,10,10, hwnd, (HMENU)ID_FOLDER, NULL, NULL);
        g_filter = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0,0,10,10, hwnd, (HMENU)ID_FILTER, NULL, NULL);
        SendMessageW(g_filter, EM_SETCUEBANNER, TRUE, (LPARAM)TR(S_FILTER));
        CreateWindowW(L"STATIC", TR(S_ZONE_OUTPUT), WS_CHILD | WS_VISIBLE, 8,0,260,20, hwnd, (HMENU)210, NULL, NULL);
        CreateWindowW(L"STATIC", TR(S_ZONE_KB), WS_CHILD | WS_VISIBLE, 8,0,260,20, hwnd, (HMENU)211, NULL, NULL);
        CreateWindowW(L"STATIC", TR(S_ZONE_STATUS), WS_CHILD | WS_VISIBLE, 8,0,118,24, hwnd, (HMENU)212, NULL, NULL);
        g_device_label = CreateWindowW(L"STATIC", L"MIDI OUT:", WS_CHILD | WS_VISIBLE, 0,0,118,24, hwnd, (HMENU)213, NULL, NULL);
        g_rom_label = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0,0,300,24, hwnd, (HMENU)214, NULL, NULL);
        g_kb_detail_label = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0,0,300,24, hwnd, (HMENU)215, NULL, NULL);
        CreateWindowW(L"STATIC", TR(S_KB_DEST), WS_CHILD | WS_VISIBLE, 0,0,128,24, hwnd, (HMENU)206, NULL, NULL);
        g_radio_fm = CreateWindowW(L"BUTTON", TR(S_FM_LOCAL),
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_GROUP, 0,0,10,10, hwnd, (HMENU)ID_OUT_FM, NULL, NULL);
        g_radio_midi = CreateWindowW(L"BUTTON", TR(S_MIDI_HW),
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0,0,10,10, hwnd, (HMENU)ID_OUT_MIDI, NULL, NULL);
        g_radio_mt32 = CreateWindowW(L"BUTTON", L"MT-32 ROM",
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0,0,10,10, hwnd, (HMENU)ID_OUT_MT32, NULL, NULL);
        g_kb_radio_fm = CreateWindowW(L"BUTTON", TR(S_KB_DEST_FM),
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_GROUP, 0,0,10,10, hwnd, (HMENU)ID_KB_OUT_FM, NULL, NULL);
        g_kb_radio_midi = CreateWindowW(L"BUTTON", TR(S_MIDI_HW),
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0,0,10,10, hwnd, (HMENU)ID_KB_OUT_MIDI, NULL, NULL);
        g_kb_radio_mt32 = CreateWindowW(L"BUTTON", L"MT-32 ROM",
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0,0,10,10, hwnd, (HMENU)ID_KB_OUT_MT32, NULL, NULL);
        g_midi_combo = CreateWindowW(L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 0,0,10,10, hwnd, (HMENU)ID_MIDI, NULL, NULL);
        g_wave_combo = CreateWindowW(L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 0,0,10,10, hwnd, (HMENU)ID_WAVE, NULL, NULL);
        g_btn_wave_test = CreateWindowW(L"BUTTON", TR(S_FM_TEST), btn, 0,0,10,10, hwnd, (HMENU)ID_WAVE_TEST, NULL, NULL);
        CreateWindowW(L"STATIC", TR(S_VOLUME), WS_CHILD | WS_VISIBLE, 320,0,36,26, hwnd, (HMENU)200, NULL, NULL);
        g_vol = CreateWindowW(TRACKBAR_CLASSW, L"",
            WS_CHILD | WS_VISIBLE | TBS_HORZ, 0,0,10,10, hwnd, (HMENU)ID_VOL, NULL, NULL);
        SendMessageW(g_vol, TBM_SETRANGE, TRUE, MAKELONG(0, 127));
        SendMessageW(g_vol, TBM_SETPOS, TRUE, g_player.master_vol);
        g_status = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT,
                                 0,0,10,10, hwnd, (HMENU)ID_STATUS, NULL, NULL);
        CreateWindowW(L"STATIC", L"Language:", WS_CHILD | WS_VISIBLE, 0,0,62,26, hwnd, (HMENU)202, NULL, NULL);
        CreateWindowW(L"STATIC", TR(S_KB_IN), WS_CHILD | WS_VISIBLE, 0,0,92,26, hwnd, (HMENU)203, NULL, NULL);
        g_kb_combo = CreateWindowW(L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 0,0,10,10, hwnd, (HMENU)ID_KB_IN, NULL, NULL);
        CreateWindowW(L"BUTTON", TR(S_KB_REFRESH), btn, 0,0,10,10, hwnd, (HMENU)ID_KB_REFRESH, NULL, NULL);
        CreateWindowW(L"STATIC", TR(S_KB_PRESET), WS_CHILD | WS_VISIBLE, 0,0,82,26, hwnd, (HMENU)204, NULL, NULL);
        g_kb_preset_combo = CreateWindowW(L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 0,0,10,10, hwnd, (HMENU)ID_KB_PRESET, NULL, NULL);
        g_kb_note_label = CreateWindowW(L"STATIC", TR(S_KB_NONE_READY),
            WS_CHILD | WS_VISIBLE | SS_LEFT, 0,0,10,10, hwnd, (HMENU)205, NULL, NULL);
        g_lang_combo = CreateWindowW(L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, 0,0,10,10, hwnd, (HMENU)ID_LANG, NULL, NULL);
        SendMessageW(g_lang_combo, CB_ADDSTRING, 0, (LPARAM)L"中文");
        SendMessageW(g_lang_combo, CB_ADDSTRING, 0, (LPARAM)L"English");
        SendMessageW(g_lang_combo, CB_ADDSTRING, 0, (LPARAM)L"日本語");
        SendMessageW(g_lang_combo, CB_SETCURSEL, g_lang, 0);
        HWND kids[] = {g_list, g_btn_play, g_btn_cont, g_btn_loop, g_filter,
                       g_midi_combo, g_wave_combo, g_btn_wave_test, g_status, g_radio_fm, g_radio_midi, g_radio_mt32,
                       g_kb_combo, g_kb_preset_combo, g_kb_note_label,
                       GetDlgItem(hwnd, ID_KB_REFRESH),
                       GetDlgItem(hwnd, 200), GetDlgItem(hwnd, 202),
                       GetDlgItem(hwnd, 203), GetDlgItem(hwnd, 204), GetDlgItem(hwnd, 206),
                       GetDlgItem(hwnd, 210), GetDlgItem(hwnd, 211), GetDlgItem(hwnd, 212),
                       g_device_label, g_rom_label, g_kb_detail_label,
                       g_kb_radio_fm, g_kb_radio_midi, g_kb_radio_mt32, g_lang_combo};
        for (size_t i = 0; i < sizeof(kids)/sizeof(kids[0]); i++)
            SendMessageW(kids[i], WM_SETFONT, (WPARAM)g_font, TRUE);
        for (int id = ID_STOP; id <= ID_FOLDER; id++) {
            HWND c = GetDlgItem(hwnd, id);
            if (c) SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
        }
        SendMessageW(g_btn_cont, BM_SETCHECK, g_continuous ? BST_CHECKED : BST_UNCHECKED, 0);
        DragAcceptFiles(hwnd, TRUE);
        return 0; }
    case WM_GETMINMAXINFO: {
        MINMAXINFO *mm = (MINMAXINFO *)lp;
        mm->ptMinTrackSize.x = 1180;
        mm->ptMinTrackSize.y = 720;
        return 0; }
    case WM_SIZE: layout(hwnd); return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        RECT panel = {0, 0, rc.right, 202};
        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right, 202);
        SelectObject(mem, bmp);
        paint_panel(mem, &panel);
        BitBlt(hdc, 0, 0, rc.right, 202, mem, 0, 0, SRCCOPY);
        DeleteObject(bmp); DeleteDC(mem);
        /* lower-GUI zone frames (titles/controls are child windows) */
        RECT zones[3] = {g_zone_output, g_zone_kb, g_zone_status};
        for (int i = 0; i < 3; i++) {
            if (zones[i].right <= zones[i].left) continue;
            HBRUSH zb = CreateSolidBrush(RGB(20, 26, 20));
            FillRect(hdc, &zones[i], zb); DeleteObject(zb);
            HPEN zp = CreatePen(PS_SOLID, 1, RGB(80, 130, 80));
            HGDIOBJ op = SelectObject(hdc, zp);
            HGDIOBJ ob = SelectObject(hdc, GetStockObject(NULL_BRUSH));
            RoundRect(hdc, zones[i].left, zones[i].top, zones[i].right, zones[i].bottom, 10, 10);
            SelectObject(hdc, ob); SelectObject(hdc, op); DeleteObject(zp);
        }
        EndPaint(hwnd, &ps);
        return 0; }
    case WM_ERASEBKGND: {
        RECT rc; GetClientRect(hwnd, &rc);
        HBRUSH b = CreateSolidBrush(RGB(16, 16, 16));
        FillRect((HDC)wp, &rc, b); DeleteObject(b);
        return 1; }

    case WM_DRAWITEM: {
        /* Radio/checkbox are owner-drawn: with Common-Controls v6 visual
         * styles the themed button text ignores WM_CTLCOLORBTN and stays
         * black on the dark panel (real-machine report 2026-12-23).
         * Drawing them here guarantees bright text on every machine. */
        DRAWITEMSTRUCT *di = (DRAWITEMSTRUCT *)lp;
        if (di->CtlID != ID_CONT && di->CtlID != ID_OUT_FM && di->CtlID != ID_OUT_MIDI && di->CtlID != ID_OUT_MT32 &&
            di->CtlID != ID_KB_OUT_FM && di->CtlID != ID_KB_OUT_MIDI && di->CtlID != ID_KB_OUT_MT32) break;
        HDC hdc = di->hDC; RECT rc = di->rcItem;
        int checked = SendMessageW(di->hwndItem, BM_GETCHECK, 0, 0) == BST_CHECKED;
        int segmented = di->CtlID != ID_CONT;
        HBRUSH bg = CreateSolidBrush(segmented && checked ? RGB(24, 92, 48) :
                                     segmented ? RGB(28, 36, 28) : RGB(16, 16, 16));
        if (segmented) {
            HPEN bp = CreatePen(PS_SOLID, 1, checked ? RGB(120, 255, 160) : RGB(90, 130, 90));
            HGDIOBJ op2 = SelectObject(hdc, bp);
            HGDIOBJ ob2 = SelectObject(hdc, bg);
            RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, 8, 8);
            SelectObject(hdc, ob2); SelectObject(hdc, op2); DeleteObject(bp);
        } else FillRect(hdc, &rc, bg);
        DeleteObject(bg);
        int cy = (rc.top + rc.bottom) / 2;
        HPEN pen = CreatePen(PS_SOLID, 2, RGB(240, 255, 240));
        HGDIOBJ oldpen = SelectObject(hdc, pen);
        HGDIOBJ oldbrush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
        if (di->CtlID == ID_CONT) {
            Rectangle(hdc, rc.left + 2, cy - 8, rc.left + 18, cy + 8);
            if (checked) {
                MoveToEx(hdc, rc.left + 5, cy, NULL);
                LineTo(hdc, rc.left + 9, cy + 5);
                LineTo(hdc, rc.left + 16, cy - 5);
            }
        } else {
            Ellipse(hdc, rc.left + 2, cy - 8, rc.left + 18, cy + 8);
            if (checked) {
                HBRUSH dot = CreateSolidBrush(RGB(240, 255, 240));
                SelectObject(hdc, dot);
                Ellipse(hdc, rc.left + 6, cy - 4, rc.left + 14, cy + 4);
                SelectObject(hdc, GetStockObject(NULL_BRUSH));
                DeleteObject(dot);
            }
        }
        SelectObject(hdc, oldbrush); SelectObject(hdc, oldpen); DeleteObject(pen);
        wchar_t txt[128];
        GetWindowTextW(di->hwndItem, txt, 127);
        HFONT font = (HFONT)SendMessageW(di->hwndItem, WM_GETFONT, 0, 0);
        HGDIOBJ oldfont = font ? SelectObject(hdc, font) : NULL;
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, RGB(240, 255, 240));
        RECT tr = rc; tr.left += 24;
        DrawTextW(hdc, txt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        if (oldfont) SelectObject(hdc, oldfont);
        if (di->itemState & ODS_FOCUS) DrawFocusRect(hdc, &rc);
        return TRUE; }
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLOREDIT: {
        SetTextColor((HDC)wp, RGB(0, 255, 140));
        SetBkColor((HDC)wp, RGB(0, 0, 0));
        static HBRUSH black = NULL;
        if (!black) black = CreateSolidBrush(RGB(0, 0, 0));
        return (LRESULT)black; }
    case WM_CTLCOLORBTN:
    case WM_CTLCOLORSTATIC: {
        SetTextColor((HDC)wp, RGB(240, 255, 240));
        SetBkColor((HDC)wp, RGB(20, 26, 20));
        static HBRUSH dark = NULL;
        if (!dark) dark = CreateSolidBrush(RGB(20, 26, 20));
        return (LRESULT)dark; }
    case WM_APP_TICKUI: {
        EnterCriticalSection(&g_lock);
        for (int t = 0; t < MAX_TRACKS; t++) {
            int lv = g_player.tr[t].level;
            g_player.tr[t].level = g_player.tr[t].note >= 0 ? lv * 15 / 16 : lv * 3 / 4;
        }
        LeaveCriticalSection(&g_lock);
        RECT panel = {0, 0, 10000, 202};
        InvalidateRect(hwnd, &panel, FALSE);
        return 0; }
    case WM_APP_KBNOTE: {
        static const wchar_t *nn[12] = {L"C",L"C#",L"D",L"D#",L"E",L"F",
                                        L"F#",L"G",L"G#",L"A",L"A#",L"B"};
        int note = (int)(wp & 0xff), vel = (int)((wp >> 8) & 0xff);
        int preset = (int)((wp >> 16) & 0xff);
        wchar_t buf[160];
        if (g_kb_mode == 1)
            _snwprintf(buf, 159, L"♪ %s%d  vel %d  %s",
                       nn[note % 12], note / 12 - 1, vel,
                       g_kb_preset_names[preset & 3][g_lang]);
        else
            _snwprintf(buf, 159, L"♪ %s%d  vel %d  -> %s",
                       nn[note % 12], note / 12 - 1, vel,
                       g_kb_mode == 2 ? L"MT-32 ROM" : L"MIDI");
        SetWindowTextW(g_kb_note_label, buf);
        /* keep preset combo in sync if program change switched it */
        if ((int)SendMessageW(g_kb_preset_combo, CB_GETCURSEL, 0, 0) != (preset & 3))
            SendMessageW(g_kb_preset_combo, CB_SETCURSEL, preset & 3, 0);
        return 0; }
    case WM_APP_SONG_END: {
        SetWindowTextW(g_btn_play, TR(S_PLAY));
        InvalidateRect(hwnd, NULL, FALSE);
        if (g_continuous && g_view_count > 0) play_relative(1);
        else set_status(TR(S_ENDED), g_count);
        return 0; }
    case WM_DROPFILES: {
        HDROP drop = (HDROP)wp;
        wchar_t path[MAX_PATH];
        if (DragQueryFileW(drop, 0, path, MAX_PATH)) {
            DWORD attr = GetFileAttributesW(path);
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
                do_scan(path);
            } else {
                wchar_t dir[MAX_PATH]; wcsncpy(dir, path, MAX_PATH - 1);
                wchar_t *slash = wcsrchr(dir, L'\\');
                if (slash) *slash = 0;
                do_scan(dir);
                for (int i = 0; i < g_count; i++)
                    if (!_wcsicmp(g_entries[i].path, path)) { play_entry(i); break; }
            }
        }
        DragFinish(drop);
        return 0; }
    case WM_HSCROLL:
        if ((HWND)lp == g_vol) {
            int v = (int)SendMessageW(g_vol, TBM_GETPOS, 0, 0);
            EnterCriticalSection(&g_lock);
            g_player.master_vol = v;
            LeaveCriticalSection(&g_lock);
            wchar_t buf[16]; _snwprintf(buf, 15, L"%d", v);
            WritePrivateProfileStringW(L"MMDSP", L"MasterVolume", buf, g_ini);
        }
        return 0;
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        if (id == ID_LIST && code == LBN_DBLCLK) play_entry(selected_entry());
        else if (id == ID_PLAY) {
            if (g_playing) {
                g_paused = !g_paused;
                if (g_paused) {
                    EnterCriticalSection(&g_lock);
                    player_all_notes_off(&g_player);
                    LeaveCriticalSection(&g_lock);
                    if (g_wave) waveOutPause(g_wave);
                    SetWindowTextW(g_btn_play, TR(S_RESUME));
                } else {
                    if (g_wave && g_out_fm) waveOutRestart(g_wave);
                    SetWindowTextW(g_btn_play, TR(S_PAUSE));
                }
                InvalidateRect(hwnd, NULL, FALSE);
            } else play_entry(selected_entry());
        }
        else if (id == ID_STOP) { stop_playback(1); set_status(TR(S_STOPPED_N), g_count);
                                  InvalidateRect(hwnd, NULL, FALSE); }
        else if (id == ID_NEXT) play_relative(1);
        else if (id == ID_PREV) play_relative(-1);
        else if (id == ID_CONT) {
            g_continuous = !g_continuous;
            SendMessageW(g_btn_cont, BM_SETCHECK, g_continuous ? BST_CHECKED : BST_UNCHECKED, 0);
            InvalidateRect(g_btn_cont, NULL, TRUE);
            WritePrivateProfileStringW(L"MMDSP", L"Continuous", g_continuous ? L"1" : L"0", g_ini);
        }
        else if (id == ID_LOOP) {
            g_loop_setting = g_loop_setting == 1 ? 2 : g_loop_setting == 2 ? -1 :
                             g_loop_setting == -1 ? 0 : 1;
            SetWindowTextW(g_btn_loop, loop_label());
            EnterCriticalSection(&g_lock);
            g_player.loop_setting = g_loop_setting;
            LeaveCriticalSection(&g_lock);
            wchar_t buf[16]; _snwprintf(buf, 15, L"%d", g_loop_setting);
            WritePrivateProfileStringW(L"MMDSP", L"Loop", buf, g_ini);
        }
        else if (id == ID_RESCAN) do_scan(g_folder);
        else if (id == ID_FOLDER) {
            BROWSEINFOW bi; memset(&bi, 0, sizeof(bi));
            bi.hwndOwner = hwnd;
            bi.lpszTitle = TR(S_PICK_FOLDER);
            bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
            LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
            if (pidl) {
                wchar_t path[MAX_PATH];
                if (SHGetPathFromIDListW(pidl, path)) do_scan(path);
                CoTaskMemFree(pidl);
            }
        }
        else if (id == ID_MIDI && code == CBN_SELCHANGE) {
            int sel = (int)SendMessageW(g_midi_combo, CB_GETCURSEL, 0, 0);
            if (sel >= 0 && midi_open_dev(sel) == 0) {
                MIDIOUTCAPSW caps;
                if (midiOutGetDevCapsW(sel, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
                    WritePrivateProfileStringW(L"MMDSP", L"MidiDevice", caps.szPname, g_ini);
                    set_status(TR(S_MIDI_OUT), caps.szPname);
                }
                update_lower_ui();
            } else set_status(TR(S_MIDI_FAIL));
        }
        else if (id == ID_WAVE && code == CBN_SELCHANGE) {
            int sel = (int)SendMessageW(g_wave_combo, CB_GETCURSEL, 0, 0);
            int was_fm_playing = g_playing && g_out_fm;
            int cur = g_current;
            if (was_fm_playing) stop_playback(1);
            wave_close();
            g_wave_dev = sel <= 0 ? -1 : sel - 1;
            if (g_wave_dev < 0) {
                WritePrivateProfileStringW(L"MMDSP", L"WaveDevice", L"", g_ini);
                wcsncpy(g_wave_dev_name, TR(S_WAVE_DEFAULT), 127);
            } else {
                WAVEOUTCAPSW caps;
                if (waveOutGetDevCapsW((UINT)g_wave_dev, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
                    WritePrivateProfileStringW(L"MMDSP", L"WaveDevice", caps.szPname, g_ini);
                    wcsncpy(g_wave_dev_name, caps.szPname, 127);
                }
            }
            g_wave_dev_name[127] = 0;
            if (g_out_fm && wave_open() != 0)
                set_status(TR(S_FM_DEV_FAIL));
            else
                set_status(TR(S_WAVE_DEV_SET), g_wave_dev_name);
            if (was_fm_playing && cur >= 0) play_entry(cur);
        }
        else if (id == ID_LANG && code == CBN_SELCHANGE) {
            int sel = (int)SendMessageW(g_lang_combo, CB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel <= 2) {
                g_lang = sel;
                WritePrivateProfileStringW(L"MMDSP", L"Language",
                    sel == 1 ? L"en" : sel == 2 ? L"ja" : L"zh", g_ini);
                apply_language(hwnd);
                set_status(TR(S_LANG_SET), g_count);
            }
        }
        else if (id == ID_KB_IN && code == CBN_SELCHANGE) {
            int sel = (int)SendMessageW(g_kb_combo, CB_GETCURSEL, 0, 0);
            if (kb_open_in(sel - 1, 1) == 0) kb_announce();
            else {
                SendMessageW(g_kb_combo, CB_SETCURSEL, 0, 0);
                set_status(TR(S_KB_FAIL));
                kb_update_label_idle();
            }
        }
        else if (id == ID_KB_REFRESH) kb_fill_combo(1, 1);
        else if (id == ID_KB_PRESET && code == CBN_SELCHANGE) {
            int sel = (int)SendMessageW(g_kb_preset_combo, CB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < KB_PRESETS) {
                EnterCriticalSection(&g_lock);
                g_kb.preset = sel;
                LeaveCriticalSection(&g_lock);
                wchar_t buf[16]; _snwprintf(buf, 15, L"%d", sel);
                WritePrivateProfileStringW(L"MMDSP", L"KbPreset", buf, g_ini);
                set_status(TR(S_KB_PRESET_SET), g_kb_preset_names[sel][g_lang]);
            }
        }
        else if (id == ID_WAVE_TEST) wave_test_tone();
        else if (id == ID_KB_OUT_FM) set_kb_output(1, 1);
        else if (id == ID_KB_OUT_MIDI) set_kb_output(0, 1);
        else if (id == ID_KB_OUT_MT32) set_kb_output(2, 1);
        else if (id == ID_OUT_FM) set_output(1, 1);
        else if (id == ID_OUT_MIDI) set_output(0, 1);
        else if (id == ID_OUT_MT32) set_output(2, 1);
        else if (id == ID_FILTER && code == EN_CHANGE) rebuild_view();
        return 0; }
    case WM_DESTROY:
        g_kb_stop = 1;
        if (g_kb_thread) {
            WaitForSingleObject(g_kb_thread, 3000);
            CloseHandle(g_kb_thread);
            g_kb_thread = NULL;
        }
        kb_close_in();
        stop_playback(1);
        wave_close();
        midi_close();
        mt32_bridge_stop();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void load_ini_maps(void)
{
    for (int i = 0; i < 256; i++) {
        wchar_t key[16]; _snwprintf(key, 15, L"%d", i);
        int v = GetPrivateProfileIntW(L"ProgramMap", key, -1, g_ini);
        if (v >= 0 && v <= 127) g_player.program_map[i] = v;
    }
    for (int i = 0; i < 96; i++) {
        wchar_t key[16]; _snwprintf(key, 15, L"%d", i);
        int v = GetPrivateProfileIntW(L"DrumMap", key, -1, g_ini);
        if (v >= 0 && v <= 127) g_player.drum_map[i] = v;
    }
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, LPWSTR cmdline, int show)
{
    (void)prev;
    InitializeCriticalSection(&g_lock);
    InitializeCriticalSection(&g_wave_lock);
    player_init(&g_player, midi_cb, NULL);
    kb_init(&g_kb);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    wchar_t *slash = wcsrchr(exe, L'\\');
    wchar_t exe_dir[MAX_PATH] = L".";
    if (slash) { *slash = 0; wcsncpy(exe_dir, exe, MAX_PATH - 1); }
    _snwprintf(g_ini, MAX_PATH - 1, L"%s\\MMDSP-MIDI.ini", exe_dir);
    g_continuous = GetPrivateProfileIntW(L"MMDSP", L"Continuous", 1, g_ini);
    g_loop_setting = GetPrivateProfileIntW(L"MMDSP", L"Loop", 1, g_ini);
    if (g_loop_setting < -1 || g_loop_setting > 2) g_loop_setting = 1;
    g_player.loop_setting = g_loop_setting;
    g_player.master_vol = GetPrivateProfileIntW(L"MMDSP", L"MasterVolume", 127, g_ini);
    if (g_player.master_vol < 0) g_player.master_vol = 0;
    if (g_player.master_vol > 127) g_player.master_vol = 127;
    {
        wchar_t lang[16] = L"";
        GetPrivateProfileStringW(L"MMDSP", L"Language", L"zh", lang, 15, g_ini);
        g_lang = !_wcsicmp(lang, L"en") ? 1 : !_wcsicmp(lang, L"ja") ? 2 : 0;
    }
    g_kb.preset = GetPrivateProfileIntW(L"MMDSP", L"KbPreset", 0, g_ini);
    if (g_kb.preset < 0 || g_kb.preset >= KB_PRESETS) g_kb.preset = 0;
    load_ini_maps();
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_BAR_CLASSES};
    InitCommonControlsEx(&icc);
    CoInitialize(NULL);
    WNDCLASSW wc; memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = L"MMDSPMIDI";
    wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    RegisterClassW(&wc);
    g_hwnd = CreateWindowExW(0, L"MMDSPMIDI",
        TR(S_TITLE),
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1180, 780,
        NULL, NULL, inst, NULL);
    if (!g_hwnd) return 1;
    ShowWindow(g_hwnd, show);
    UpdateWindow(g_hwnd);
    midi_fill_combo();
    wave_fill_combo();
    kb_preset_fill_combo();
    kb_fill_combo(1, 0);
    {
        wchar_t out_mode[32] = L"";
        GetPrivateProfileStringW(L"MMDSP", L"Output", L"MIDI", out_mode, 31, g_ini);
        int om = _wcsicmp(out_mode, L"MT32") == 0 ? 2 : _wcsicmp(out_mode, L"FM") == 0 ? 1 : 0;
        set_output(om, 0);
        wchar_t kb_mode[32] = L"";
        GetPrivateProfileStringW(L"MMDSP", L"KbOutput", L"", kb_mode, 31, g_ini);
        /* old ini has no KbOutput: keyboard followed the output, keep that */
        int km = !kb_mode[0] ? om :
                 _wcsicmp(kb_mode, L"MT32") == 0 ? 2 :
                 _wcsicmp(kb_mode, L"FM") == 0 ? 1 : 0;
        set_kb_output(km, 0);
    }
    g_kb_thread = CreateThread(NULL, 0, kb_thread, NULL, 0, NULL);
    /* initial folder: arg > ini > exe dir */
    wchar_t start_folder[MAX_PATH] = L"";
    wchar_t play_file[MAX_PATH] = L"";
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc > 1) {
        DWORD attr = GetFileAttributesW(argv[1]);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
            wcsncpy(start_folder, argv[1], MAX_PATH - 1);
        else if (attr != INVALID_FILE_ATTRIBUTES) {
            wcsncpy(play_file, argv[1], MAX_PATH - 1);
            wcsncpy(start_folder, argv[1], MAX_PATH - 1);
            wchar_t *s = wcsrchr(start_folder, L'\\');
            if (s) *s = 0;
        }
    }
    (void)cmdline;
    if (!start_folder[0]) {
        GetPrivateProfileStringW(L"MMDSP", L"Folder", L"", start_folder, MAX_PATH - 1, g_ini);
        if (!start_folder[0] || GetFileAttributesW(start_folder) == INVALID_FILE_ATTRIBUTES)
            wcsncpy(start_folder, exe_dir, MAX_PATH - 1);
    }
    do_scan(start_folder);
    if (play_file[0]) {
        for (int i = 0; i < g_count; i++)
            if (!_wcsicmp(g_entries[i].path, play_file)) { play_entry(i); break; }
    }
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && GetFocus() != g_filter &&
            GetFocus() != g_midi_combo && GetFocus() != g_lang_combo &&
            GetFocus() != g_wave_combo && GetFocus() != g_kb_combo &&
            GetFocus() != g_kb_preset_combo) {
            int handled = 1;
            switch (msg.wParam) {
            case VK_RETURN: play_entry(selected_entry()); break;
            case VK_SPACE: SendMessageW(g_hwnd, WM_COMMAND, ID_PLAY, 0); break;
            case VK_ESCAPE: SendMessageW(g_hwnd, WM_COMMAND, ID_STOP, 0); break;
            case 'N': play_relative(1); break;
            case 'P': play_relative(-1); break;
            default: handled = 0; break;
            }
            if (handled) continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    return (int)msg.wParam;
}
#endif /* _WIN32 */


#ifdef FMRENDER
/* Headless verification: render FM mode to WAV and/or count MIDI-mode
   note-ons for the same span.  Usage:
     fmrender file.mdx seconds out.wav     (FM render + stats)
     fmrender --midi file.mdx seconds      (MIDI-mode note count)
     fmrender --voices file.mdx            (voice-data sanity) */
static long fr_notes = 0;
static void fr_midi(void *ctx, int status, int d1, int d2)
{
    (void)ctx; (void)d1; (void)d2;
    if ((status & 0xf0) == 0x90) fr_notes++;
}
static uint8_t *fr_load(const char *path, long *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); *size = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *data = malloc(*size);
    if (fread(data, 1, *size, f) != (size_t)*size) { fclose(f); free(data); return NULL; }
    fclose(f);
    return data;
}
int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "--voices")) {
        long size; uint8_t *data = fr_load(argv[2], &size);
        if (!data) { perror("open"); return 2; }
        Player p; player_init(&p, fr_midi, NULL);
        if (player_load(&p, data, size) != 0) { printf("PARSE FAIL\n"); return 1; }
        int bad = 0, cons[8] = {0};
        for (int i = 0; i < 256; i++) if (p.voices[i].present) {
            cons[p.voices[i].con & 7]++;
            for (int o = 0; o < 4; o++) {
                FmOpDef *op = &p.voices[i].op[o];
                if (op->ar > 31 || op->tl > 127 || op->mul > 15 || op->rr > 15) bad++;
            }
        }
        printf("voices=%d voice_len=%d bad_params=%d con0-7=%d,%d,%d,%d,%d,%d,%d,%d tracks=%d\n",
               p.voice_count, p.song.voice_len, bad,
               cons[0],cons[1],cons[2],cons[3],cons[4],cons[5],cons[6],cons[7],
               p.song.num_tracks);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "--midi")) {
        long size; uint8_t *data = fr_load(argv[2], &size);
        if (!data) { perror("open"); return 2; }
        double seconds = atof(argv[3]);
        Player p; player_init(&p, fr_midi, NULL);
        p.loop_setting = 1; p.out_fm = 0;
        if (player_load(&p, data, size) != 0) { printf("PARSE FAIL\n"); return 1; }
        double t = 0;
        while (!p.ended && t < seconds) {
            t += 60.0 / (p.bpm * 48.0);
            player_tick(&p);
        }
        printf("midi_mode seconds=%.2f ticks=%ld note_ons=%ld cb_note_ons=%ld\n",
               t, p.tick_count, p.note_ons, fr_notes);
        printf("per-channel:");
        for (int i = 0; i < MAX_TRACKS; i++) printf(" %c=%d", i < 8 ? 'A'+i : 'P'+i-8, p.note_ons_ch[i]);
        printf("\n");
        return 0;
    }
    if (argc < 4) { fprintf(stderr, "usage: fmrender file.mdx seconds out.wav\n"); return 2; }
    long size; uint8_t *data = fr_load(argv[1], &size);
    if (!data) { perror("open"); return 2; }
    double seconds = atof(argv[2]);
    Player p; player_init(&p, fr_midi, NULL);
    p.loop_setting = 1; p.out_fm = 1;
    if (player_load(&p, data, size) != 0) { printf("PARSE FAIL\n"); return 1; }
    long total_frames = (long)(seconds * FM_SR);
    int16_t *buf = malloc(total_frames * 4);
    long done = 0;
    double tick_acc = 0;
    while (done < total_frames && !p.ended) {
        if (tick_acc <= 0) {
            player_tick(&p);
            tick_acc += FM_SR * 60.0 / (p.bpm * 48.0);
            if (p.ended) break;
        }
        int n = (int)ceil(tick_acc);
        if (n > total_frames - done) n = (int)(total_frames - done);
        if (n < 1) n = 1;
        fm_render(&p, buf + done * 2, n);
        tick_acc -= n; done += n;
    }
    if (done < total_frames) memset(buf + done * 2, 0, (total_frames - done) * 4);
    double sumsq = 0; int peak = 0; long nonzero = 0;
    for (long i = 0; i < total_frames * 2; i++) {
        int v = buf[i]; if (v < 0) v = -v;
        if (v > peak) peak = v;
        if (v > 16) nonzero++;
        sumsq += (double)buf[i] * buf[i];
    }
    double rms = sqrt(sumsq / (total_frames * 2)) / 32768.0;
    FILE *w = fopen(argv[3], "wb");
    if (w) {
        uint32_t data_len = (uint32_t)(total_frames * 4);
        uint8_t hdr[44]; memset(hdr, 0, 44);
        memcpy(hdr, "RIFF", 4); memcpy(hdr + 8, "WAVEfmt ", 8);
        memcpy(hdr + 36, "data", 4);
        uint32_t v32; uint16_t v16;
        v32 = 36 + data_len; memcpy(hdr + 4, &v32, 4);
        v32 = 16; memcpy(hdr + 16, &v32, 4);
        v16 = 1; memcpy(hdr + 20, &v16, 2);
        v16 = 2; memcpy(hdr + 22, &v16, 2);
        v32 = FM_SR; memcpy(hdr + 24, &v32, 4);
        v32 = FM_SR * 4; memcpy(hdr + 28, &v32, 4);
        v16 = 4; memcpy(hdr + 32, &v16, 2);
        v16 = 16; memcpy(hdr + 34, &v16, 2);
        memcpy(hdr + 40, &data_len, 4);
        fwrite(hdr, 1, 44, w);
        fwrite(buf, 1, data_len, w);
        fclose(w);
    }
    printf("fm_render seconds=%.1f frames=%ld ticks=%ld note_ons=%ld voices=%d peak=%d (%.3f) rms=%.4f nonzero_pct=%.1f ended=%d\n",
           seconds, total_frames, p.tick_count, p.note_ons, p.voice_count,
           peak, peak / 32768.0, rms, 100.0 * nonzero / (total_frames * 2), p.ended);
    printf("per-channel:");
    for (int i = 0; i < MAX_TRACKS; i++) printf(" %c=%d", i < 8 ? 'A'+i : 'P'+i-8, p.note_ons_ch[i]);
    printf("\n");
    return 0;
}
#endif

#ifdef SELFTEST
static long st_notes = 0;
static void st_midi(void *ctx, int status, int d1, int d2)
{
    (void)ctx; (void)d1; (void)d2;
    if ((status & 0xf0) == 0x90) st_notes++;
}
int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: selftest file.mdx [loop]\n"); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("open"); return 2; }
    fseek(f, 0, SEEK_END); long size = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *data = malloc(size);
    if (fread(data, 1, size, f) != (size_t)size) return 2;
    fclose(f);
    Player p; player_init(&p, st_midi, NULL);
    p.loop_setting = argc > 2 ? atoi(argv[2]) : 1;
    if (player_load(&p, data, size) != 0) { printf("PARSE FAIL\n"); return 1; }
    printf("title_bytes=%zu pdx=%s tracks=%d\n", strlen(p.song.title), p.song.pdx, p.song.num_tracks);
    double seconds = 0;
    long guard = 0;
    while (!p.ended && guard < 5000000) {
        seconds += 60.0 / (p.bpm * 48.0);
        player_tick(&p);
        guard++;
    }
    printf("ticks=%ld seconds=%.1f bpm=%.1f note_ons=%ld ended=%d\n",
           p.tick_count, seconds, p.bpm, p.note_ons, p.ended);
    printf("per-channel:");
    for (int t = 0; t < MAX_TRACKS; t++) printf(" %c=%d", t < 8 ? 'A'+t : 'P'+t-8, p.note_ons_ch[t]);
    printf("\n");
    return p.ended ? 0 : 1;
}
#endif

#ifdef KBTEST
/* Headless verification of the keyboard path: inject MIDI IN messages
   into kb_route and measure the FM render / MIDI forward capture. */
static long kb_fwd_count = 0;
static int kb_fwd_last[3] = {0, 0, 0};
static void kb_fwd(void *ctx, int status, int d1, int d2)
{
    (void)ctx;
    kb_fwd_count++;
    kb_fwd_last[0] = status; kb_fwd_last[1] = d1; kb_fwd_last[2] = d2;
}
static double kb_rms(KbState *k, double seconds, int *peak_out)
{
    int frames = (int)(seconds * FM_SR);
    int16_t *buf = malloc(frames * 4);
    kb_render(k, buf, frames, 127);
    double sumsq = 0; int peak = 0;
    for (int i = 0; i < frames * 2; i++) {
        int v = buf[i] < 0 ? -buf[i] : buf[i];
        if (v > peak) peak = v;
        sumsq += (double)buf[i] * buf[i];
    }
    free(buf);
    if (peak_out) *peak_out = peak;
    return sqrt(sumsq / (frames * 2)) / 32768.0;
}
int main(void)
{
    int fail = 0;
    KbState k; kb_init(&k);
    int peak = 0;
    /* silence before any note */
    double r0 = kb_rms(&k, 0.2, &peak);
    printf("silence rms=%.6f peak=%d\n", r0, peak);
    if (r0 > 0.0001) fail++;
    /* note on C4 vel 100 -> FM sound */
    if (!kb_route(&k, 1, 0x90, 60, 100, kb_fwd, NULL)) fail++;
    double r_on = kb_rms(&k, 0.5, &peak);
    printf("note_on C4 vel100 rms=%.4f peak=%d (%.3f)\n", r_on, peak, peak / 32768.0);
    if (r_on < 0.02 || peak < 3000) fail++;
    /* held note keeps sounding (EP gentle decay, still audible) */
    double r_hold = kb_rms(&k, 0.5, NULL);
    printf("held rms=%.4f\n", r_hold);
    if (r_hold < 0.005) fail++;
    /* note off -> release, then silence */
    kb_route(&k, 1, 0x80, 60, 0, kb_fwd, NULL);
    double r_rel = kb_rms(&k, 0.3, NULL);
    double r_after = kb_rms(&k, 0.5, &peak);
    printf("release rms=%.4f after rms=%.6f peak=%d\n", r_rel, r_after, peak);
    if (r_after > 0.001) fail++;
    /* velocity -> volume */
    kb_init(&k);
    kb_route(&k, 1, 0x90, 60, 30, kb_fwd, NULL);
    double r_soft = kb_rms(&k, 0.4, NULL);
    kb_init(&k);
    kb_route(&k, 1, 0x90, 60, 120, kb_fwd, NULL);
    double r_loud = kb_rms(&k, 0.4, NULL);
    printf("velocity rms soft30=%.4f loud120=%.4f ratio=%.2f\n",
           r_soft, r_loud, r_soft > 0 ? r_loud / r_soft : 0);
    if (!(r_loud > r_soft * 2.0)) fail++;
    /* polyphony: chord of 3 */
    kb_init(&k);
    kb_route(&k, 1, 0x90, 60, 100, kb_fwd, NULL);
    kb_route(&k, 1, 0x90, 64, 100, kb_fwd, NULL);
    kb_route(&k, 1, 0x90, 67, 100, kb_fwd, NULL);
    double r_chord = kb_rms(&k, 0.4, &peak);
    printf("chord3 rms=%.4f peak=%d note_ons=%ld\n", r_chord, peak, k.note_ons);
    if (r_chord < 0.02 || k.note_ons != 3) fail++;
    /* sustain pedal holds after key release, pedal up releases */
    kb_init(&k); k.preset = 1;   /* brass sustains */
    kb_route(&k, 1, 0xb0, 64, 127, kb_fwd, NULL);
    kb_route(&k, 1, 0x90, 69, 110, kb_fwd, NULL);
    kb_rms(&k, 0.2, NULL);
    kb_route(&k, 1, 0x80, 69, 0, kb_fwd, NULL);
    double r_pedal = kb_rms(&k, 0.4, NULL);
    kb_route(&k, 1, 0xb0, 64, 0, kb_fwd, NULL);
    kb_rms(&k, 0.3, NULL);
    double r_pedal_up = kb_rms(&k, 0.4, NULL);
    printf("pedal held rms=%.4f pedal_up rms=%.6f\n", r_pedal, r_pedal_up);
    if (r_pedal < 0.01 || r_pedal_up > 0.001) fail++;
    /* every preset sounds */
    for (int pr = 0; pr < KB_PRESETS; pr++) {
        kb_init(&k); k.preset = pr;
        kb_route(&k, 1, 0x90, 72, 110, kb_fwd, NULL);
        double r = kb_rms(&k, 0.5, &peak);
        printf("preset%d rms=%.4f peak=%d\n", pr, r, peak);
        if (r < 0.01) fail++;
    }
    /* pitch bend changes pitch (render differs, still sounds) */
    kb_init(&k);
    kb_route(&k, 1, 0xe0, 0x7f, 0x7f, kb_fwd, NULL);   /* full up +2 st */
    if (k.bend_semi < 1.9) fail++;
    kb_route(&k, 1, 0x90, 60, 100, kb_fwd, NULL);
    double r_bend = kb_rms(&k, 0.3, NULL);
    printf("bend semi=%.2f rms=%.4f\n", k.bend_semi, r_bend);
    if (r_bend < 0.01) fail++;
    /* MIDI-out forward mode: messages pass through unchanged, no FM */
    kb_init(&k); kb_fwd_count = 0;
    kb_route(&k, 0, 0x90, 60, 100, kb_fwd, NULL);
    kb_route(&k, 0, 0xb0, 64, 127, kb_fwd, NULL);
    kb_route(&k, 0, 0x80, 60, 0, kb_fwd, NULL);
    double r_fwd = kb_rms(&k, 0.2, NULL);
    printf("forward count=%ld last=%02x %d %d fm_rms=%.6f\n",
           kb_fwd_count, kb_fwd_last[0], kb_fwd_last[1], kb_fwd_last[2], r_fwd);
    if (kb_fwd_count != 3 || kb_fwd_last[0] != 0x80 || r_fwd > 0.0001) fail++;
    printf(fail ? "KBTEST FAIL (%d)\n" : "KBTEST PASS\n", fail);
    return fail ? 1 : 0;
}
#endif

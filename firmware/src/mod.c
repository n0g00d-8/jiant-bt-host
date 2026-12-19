/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (C) 2026 Leo Kuroshita (@kurogedelic), Hügelton Instruments
 * Portions Copyright (C) 2026 Juan Ignacio Antonucci (Juan Jiant) */
/* Modulation matrix: per track four slots, each SRC -> DST by AMT (-128..127: 64 = 100 %, 127 = +198 %, -128 = -200 %; V10.8.51, was -64..63), added to the fixed
 * routings (ENV DEST, LFO DEST). Runs in the audio ISR (fx.c mix_part, voice.c track_render).
 *
 * Sources, Q15:
 *   LFO   the track LFO with its FADE (as LFO DEST), bipolar
 *   ENV   the amp envelope of the voice (after the engine's own amp curve, as ENV DEST), 0..1
 *   VEL   the note-on velocity (before UNISON's level scaling), 0..1
 *   KEY   the note relative to C4, bipolar: +-64 semitones = +-1 (an octave = 0.19)
 *   RAND  a new random value per note-on (its own generator: the shared rng is not touched), bipolar
 *   MODW  MIDI CC1, AT channel aftertouch, EXPR CC11 of the track's channel (seq.c), 0..1; until a
 *         controller arrives (and after CC121 RESET ALL CONTROLLERS) MODW and AT are 0, EXPR 1
 *   STEP  (JIANT) the track's modulation sequence (LFO > MSEQ, a CV sequencer): the level of its step now (LEN steps of
 *         DIV from PLAY; stopped: where it was), 0..1, slewed by SLEW (ms_tick, once a block when a slot reads it)
 *   M1..M4 (JIANT) the project's macros (macro_v, the knobs with LFO held), 0..1: the same for every track, so a
 *         macro reaches as many destinations as the slots that name it
 * Destinations:
 *   per voice (vmod_t, like the fixed routings):
 *     PITCH  AMT 63 at a full source = +-11.8 semitones (as LFO DEST PIT)
 *     CUT    m->cutoff, SHP m->shape: AMT 64 = +-64 steps (as ENV DEST; V10.8.51: 127 = +-127, the whole 0..127 from a unipolar source); the sums are clamped to what
 *            the fixed routings can reach, so the engines see no new range
 *     AMP    a gain <= 1: AMT > 0 the source opens it (AMT 64: silent at 0, full at 1), AMT < 0 closes it
 *            (bipolar sources as 0..1, as LFO DEST AMP); several AMP slots multiply
 *   per track, once per block: PAN, DIST CHO DLY REV (the sends), RATE (LFO rate), VIB (LFO DEST PIT, the
 *     vibrato depth), E1..E8 (the engine's parameters P_E0..P_E7, named by the engine): AMT 64 at a full
 *     source = the parameter's whole range; the sum is clamped to its range
 *   the master (JIANT): CLIP and PNCH (G_CLIP, G_PUNCH, FX > MASTER), from any track's slot, AMT 64 at a full
 *     source = 0..100; the slots of all tracks add (macro_master, once an audio block)
 * A per-voice source on a per-block destination takes the latest note-on's value (VEL, KEY, RAND), ENV the
 * envelope of the latest note-on's voice (one block late, 0 when it has ended).
 *
 * Per-block destinations are modulated in place: mod_begin writes the modulated values into t->p for the
 * part's block (its render and its mix in fx.c mix_part) and mod_end puts the stored values back. Both run
 * in the audio ISR, so nothing outside it ever sees a modulated value (the UI, the editor, projects and
 * presets read and write t->p from the main loop, which the ISR preempts; TIMER5 only fills the MIDI rings),
 * and the engines read t->p as before. An engine reads its parameters in note_on (events_block) unmodulated.
 * Nothing active (every slot with SRC, DST or AMT at 0): no work, and the sound is bit-identical. */
enum { MS_OFF, MS_LFO, MS_ENV, MS_VEL, MS_KEY, MS_RAND, MS_MODW, MS_AT, MS_EXPR, MS_M1, MS_STEP = MS_M1 + 4, MS_NOISE, MS_PROX, MS_ENV2,
       MS_FOLLOW, MS_T1, MS_OCTUP = MS_T1 + NTRK, MS_OCTDN, MS_RAMP, MS_N };   /* (V10.54) FOLLOW: the audio input's envelope */
/* (V10.6v) RAMP (core.h CV_RAMP_*, seq.c ramp_run): a track's one gliding parameter (the RAMP launched last): its id + 1 (0
 * none), the step that launched it, VALUE, LENGTH - 1; how far, Q24 of the way (past RAMP_ONE: the knob's value coming
 * back, in samples); the lock's value it goes to. (V10.8.78, the owner) id RAMP_MOD: a RAMP on a step without a lock, the
 * matrix's source RAMP (MS_RAMP, kx_src): `to` its value, Q15, 0 -> 1 along its CURVE over its LENGTH (FROM OPP: 1 -> 0;
 * END: BACK to 0, HOLD, PING), as a lock's value would glide */
typedef struct { uint8_t id, st, val, len; uint32_t pos; int16_t to; uint8_t back; } ramp_t;   /* (back: BOUNCE on its
                                                     * way back, V10.7.62) */
static ramp_t rmp[NTRK] __attribute__((section(".bss.swarm")));   /* (out of the merged statics, as fx.c's djf; seq.c's) */
#define RAMP_MOD 0xFFu
/* (V10.7.22, the owner) OCT+ / OCT-: the expression keys as sources (seq.c kx_block), 0..1 / bipolar; a route from one on
 * the track takes it off the pitch (OCT+ no bend, OCT- no pitch vibrato) */   /* (V10.22) ENV2: ENV > ENV 2, per voice */
static volatile int16_t mod_prox;   /* (V10.14) PROX, the Bluetooth proximity: 0..32767 (bt.c bt_prox_step, the main loop; 0
                                     * with Bluetooth off or no central connected) */
static uint32_t div_samples(uint32_t div);   /* fx.c */
#define CLK_START 0xFFFFFFFFu
static uint32_t clk_pos = CLK_START, clk_step;  /* (seq.c click_tick) samples into the transport's 1/16 step, the step of
                                                 * the bar (0..15); after events_block: the block's start */
static uint32_t clk_n;                          /* (JIANT) .. the 1/16 steps since PLAY (the SLICER's and the FX layer's grid) */
static uint32_t ms_clock;        /* (JIANT) samples since PLAY on the transport's grid (fx.c mix_block; seq.c seq_start:
                                  * 0): MS_STEP's place */
enum { MD_OFF, MD_PITCH, MD_CUT, MD_SHP, MD_AMP, MD_PAN, MD_DIST, MD_CHO, MD_DLY, MD_REV, MD_RATE, MD_VIB, MD_E1,
       MD_CLIP = MD_E1 + 8, MD_PNCH, MD_DTIME, MD_DFDBK, MD_DCOL, MD_DMIX, MD_RSIZE, MD_RDAMP, MD_CRATE, MD_CDEPTH, MD_MASTER_END,
       MD_FCUT = MD_MASTER_END, MD_LEVEL, MD_M1, MD_N = MD_M1 + 4 };   /* (V10.8.7, the owner) M1..M4 a track's slot
                                                         * moves (macro_master: the macro's value, every route of it) */
/* (0.7.0) the FX buses' globals as destinations (a mod sequence on the delay time ..): once an audio block
 * macro_master sums every track's slots on them and fx.c reads the stored value plus that offset through GFX(k) in
 * place of song.g[] (no slot on a bus: the stored value, live for the UI's graphs and the host tests of a bus alone) */
static const uint8_t GFX_ID[8] = {G_DTIME, G_DFDBK, G_DCOLOR, G_DMIX, G_RSIZE, G_RDAMP, G_CRATE, G_CDEPTH};
/* (V10.8.21, JIANT BYTE's DRONE CLAY) its DEST knob -> the matrix's destination: every per-voice and per-track one but the
 * master's (FM: no LIFE destination; the macros M1..M4 not a track's to move) */
static const uint8_t CLAY_MD[] = {MD_OFF, MD_PITCH, MD_FCUT, MD_SHP, MD_AMP, MD_PAN, MD_DIST, MD_CHO, MD_DLY, MD_REV, MD_RATE,
                                  MD_VIB, MD_E1, MD_E1 + 1, MD_E1 + 2, MD_E1 + 3, MD_E1 + 4, MD_E1 + 5, MD_E1 + 6, MD_E1 + 7,
                                  MD_CUT, MD_LEVEL};   /* (CUTOFF: the part's filter, every engine's; VOICE CUT: a voice's own) */
#define CLAY_ND ((int32_t)sizeof CLAY_MD)
enum { GF_DTIME, GF_DFDBK, GF_DCOL, GF_DMIX, GF_RSIZE, GF_RDAMP, GF_CRATE, GF_CDEPTH };
static volatile int16_t gfx_off[8];                      /* the matrix's offset on each (0: the stored value, as before) */
static inline int32_t gfx_val(uint32_t k)
{
    int32_t o = gfx_off[k], v = song.g[GFX_ID[k]];
    return o ? clamp(v + o, GP[GFX_ID[k]].min, GP[GFX_ID[k]].max) : v;
}
#define GFX(k) gfx_val(k)
static uint8_t macro_v[4];       /* (JIANT) the macros M1..M4, 0..127: the project's (project.c), LFO held turns them */
static volatile uint8_t pkr_d, pkr_v;   /* (V10.7.66, the owner) a punch-in key's parameter: its destination (MD_*), its
                                 * shape's value now (0..127, 0: none), on every track as a macro route would be */
static volatile int8_t pkr_a;   /* .. its amount (AMT: 64 the whole range) */
/* (V10.7.59, the owner) the MACROS' own matrix, beside the tracks' (their slots stay the sound's): MX_N routes, each a
 * macro onto a destination of every track (the master's once) by an amount, as a slot with SRC M1..M4 would be on each
 * track. Kept with the project (project.c 'M' 'X'); a new one (and one saved before) the defaults: M1 the tracks' filters
 * closing, M2 the reverb's send, M3 the delay's, M4 the drive. A macro at 0 does nothing: the sound bit for bit */
/* (MX_N, mx_t, mx_r: params.c, LFO > MACROS's) */
/* (V10.7.62) LIFE's sources a track (life_block) and whether it runs */
static int16_t life_x[NTRK] __attribute__((section(".bss.tape"))), life_p[NTRK] __attribute__((section(".bss.tape")));
static uint8_t life_on __attribute__((section(".bss.tape")));
static uint16_t life_ph[NTRK] __attribute__((section(".bss.tape")));   /* (V10.8.64) STEREO's swing */
static uint8_t life_fol __attribute__((section(".bss.tape")));
/* (V10.8.90, the owner: "la modulacion cruzada en 100 sea extrema", evolving) life_evo's: each track's slow memory (m,
 * Q23: its neighbours' sound gathered and let go over ~3 bars), its FILTER / TIMBRE / FX sources past 80 as
 * they act (s: life_ext; STEREO's in life_p, life_mod's), the ring (who moves whom: pv now, po the one it fades from over
 * fd), the order its 4 bars play it in (ord) and their count (ep; stopped: fq, on the tempo: fr) */
/* (V10.8.91, the owner: "fx ... mas dinamico, cortar colas, activar reverb en un golpe, tener mas espacio, estirar
 * secuencias de sends") FX's send engine (life_fx): the song's seed (sd: the 4 bars' line), the last 1/16 (ls); a track's
 * throw (tg its ramp, 0..255), its send closed (dg), tk its throw's kind (bits 0-1: REV DLY), its slot's class (2-3:
 * PASS REV DLY DRY) and the slots its throw holds (4-5); the cut (cg its ramp, cq what the return had, cn its 1/16s
 * left, big: its end's 1/16, every hit thrown), the space (sp, Q16). (s[][2], FX's source before: a track's follower
 * of the block before, its hits) */
static struct {
    int32_t m[NTRK];
    uint32_t ep, fq, fr, sd, ls;
    int16_t s[NTRK][3];
    uint16_t fd, sp;
    uint8_t pv[NTRK], po[NTRK], ord[NTRK], tg[NTRK], dg[NTRK], tk[NTRK], cg, cq, cn, big;
} lf __attribute__((section(".bss.tape")));
static int16_t macro_e[4];       /* (V10.8.7) M1..M4 as they act this block: the knob's value plus what the tracks' slots
                                  * added the block before (macro_master, once a block, first) */
static int16_t macro_mm[4];
#define macro_eff(m) ((int32_t)macro_e[(m) & 3u])
static uint16_t mx_on;
static uint8_t mx_hi;            /* (V10.8.7) the last route acting + 1: mod_begin reads no further */            /* bit r: route r acts this block (macro_master: its destination, amount, macro not 0) */
static uint8_t mx_trk;           /* .. one of them on a track's destination (mod_begin) */
static void mx_defaults(void)
{
    static const mx_t D[4] = {{0, MD_CUT, -40}, {1, MD_REV, 48}, {2, MD_DLY, 48}, {3, MD_DIST, 40}};
    uint32_t i;
    for (i = 0; i < MX_N; i++) mx_r[i] = i < 4u ? D[i] : (mx_t){0, 0, 0};
}
_Static_assert(N_MSRC_N == MS_N && N_MDST_N == MD_N, "N_MSRC / N_MDST == MS_* / MD_*");
_Static_assert(PS_LFO == MS_LFO && PS_ENV2 == MS_ENV2 && PS_NOISE == MS_NOISE && PS_MODW == MS_MODW && PS_RAND == MS_RAND &&
               PD_VIB == MD_VIB && PD_E1 == MD_E1 && PD_FCUT == MD_FCUT && PD_LEVEL == MD_LEVEL && PD_REV == MD_REV,
               "core.h PS_* / PD_* (a preset's MOD slots) == MS_* / MD_*");
_Static_assert(LW_DRIFT == 5, "core.h LW_*: params.c N_LWAVE6");
_Static_assert(P_M2SRC == P_M1SRC + 3 && P_M4AMT == P_M1SRC + 11 && P_M4AMT + 1 == P_FM1_ATK, "matrix slots: 3 ids each");
#define NMSLOT 4u
#define MS_VMASK ((1u << MS_ENV) | (1u << MS_VEL) | (1u << MS_KEY) | (1u << MS_RAND) | (1u << MS_ENV2))
#define MS_VOICE(s) ((MS_VMASK >> ((s) & 31u)) & 1u)   /* a value per voice: ENV VEL KEY RAND, (V10.22) ENV2 */
#define MS_BIPOLAR(s) ((s) == MS_LFO || (s) == MS_KEY || (s) == MS_RAND || (s) == MS_NOISE)

_Static_assert(MS_N <= 32 && MD_N <= 36, "matrix UI bitsets hold all IDs");   /* (V10.8.7: M1..M4 past 32: no bitset of destinations reaches them; the editor protocol lists the first 32) */

/* the track parameter of a per-block destination */
#define ARPC_API static                                 /* (V10.8.98) the ARP's portable core (seq.c arp_pick, arp_mod) */
#include "arp_core.c"
static uint32_t mod_param(uint32_t d)
{
    static const uint8_t ID[MD_E1] = {[MD_PAN] = P_PAN, [MD_DIST] = P_DIST, [MD_CHO] = P_CHOR, [MD_DLY] = P_DLY,
                                      [MD_REV] = P_REV, [MD_RATE] = P_LRATE, [MD_VIB] = P_LD_PIT};
    if (d == MD_FCUT) return P_FCUT;
    if (d == MD_LEVEL) return P_LEVEL;
    return d >= MD_E1 ? P_E0 + d - MD_E1 : ID[d];
}

/* The mode's parameter range, not its engine's generic fallback descriptor. */
static const param_desc_t *mod_track_desc(const track_t *t, uint32_t id)
{
    if (id >= P_E0) {
        const engine_t *e = ENGINES[eng_idx(t->engine)];
        const param_desc_t *d = e->desc ? e->desc(t, id - P_E0) : 0;
        return d ? d : &e->edit[id - P_E0];
    }
    return &TP[id];
}

#define LF_N 5u                  /* (V10.7.62) LIFE's routes a track: FILTER TIMBRE PUMP, FX's reverb and delay sends */
typedef struct {                 /* the part in mix_part (one at a time) */
    uint8_t on;                  /* a slot is active: track_render calls mod_voice */
    uint8_t amp;                 /* an AMP slot: the voice gain applies */
    uint8_t nv, nk;              /* voice terms, per-block parameters held */
    int32_t pit, cut, shp, gain; /* per voice, from the per-track sources (gain Q15) */
    uint8_t vsrc[NMSLOT], vdst[NMSLOT];
    int8_t vamt[NMSLOT];
    uint8_t kid[NMSLOT + MX_N + LF_N + 1u + 4u];   /* per-block: the parameter, its stored value (V10.7.59: the MACROS' routes
                                         * too; V10.7.62: LIFE's; V10.8.21: DRONE CLAY's four) */
    int16_t keep[NMSLOT + MX_N + LF_N + 1u + 4u];
} mod_t;
static mod_t mod_c[2];                      /* (JIANT 0.6.71) one a core: each renders its own parts at once (fx.c mix_block) */
#define MOD (mod_c[MC_CPU() & 1u])

static uint32_t mod_seed = 0x2545F491u;
static int16_t mod_rand(void)    /* RAND of a note-on: xorshift32, bipolar */
{
    mod_seed ^= mod_seed << 13;
    mod_seed ^= mod_seed >> 17;
    mod_seed ^= mod_seed << 5;
    return (int16_t)(mod_seed >> 16);
}

static int32_t mod_key(uint32_t note) { return clamp(((int32_t)note - 60) * 512, -32767, 32767); }

/* (JIANT 0.7.8) a smooth value noise, -32768..32767: a new random point every 2^lg steps of clk, eased between
 * (smoothstep); seed picks the stream. No state. DRIFT's per voice (voice.c), NOISE's per track (mod_tsrc) */
static int32_t drift_noise(uint32_t seed, uint32_t clk, uint32_t lg)   /* (0.7.9: a point every 2^lg steps, no divide) */
{
    uint32_t k = clk >> lg, f = ((clk & ((1u << lg) - 1u)) << 8) >> lg, a = (seed + k) * 2654435761u,
             b = (seed + k + 1u) * 2654435761u;
    int32_t ya, yb;
    a ^= a >> 15; a *= 2246822519u; a ^= a >> 13;
    b ^= b >> 15; b *= 2246822519u; b ^= b >> 13;
    ya = (int32_t)(a >> 16) - 32768;
    yb = (int32_t)(b >> 16) - 32768;
    f = f * f * (768u - 2u * f) >> 16;                  /* smoothstep, 0..256 */
    return ya + (((yb - ya) * (int32_t)f) >> 8);
}
static uint32_t mns_clk;         /* (0.7.8) NOISE's clock: audio blocks (macro_master) */
/* (V10.54) FOLLOW: the audio input's envelope (eng_input.c uin_l / uin_r, both inputs), 0..32767: its peak each block,
 * up at once (half the way a block), down in ~50 ms; x2 (an input rarely peaks at full scale). ain_pk: each input's peak
 * for the INPUT page's meters */
/* Each renderer publishes one peak. macro_master consumes it after the previous
 * job's join/csync and keeps the envelope immutable throughout the next block.
 * Shared-cache hardware: one writer per track; no UI meter or audio buffer. */
static int16_t track_env[NTRK];
static volatile int16_t track_pk[NTRK];
static uint8_t track_follow_mask;
static int32_t follow_step(int32_t env, int32_t peak)
{
    return env + (peak > env ? (peak - env + 1) >> 1 : -((env - peak + 31) >> 5));
}
static int32_t mod_follow, ain_fol;
static int16_t ain_pk[2];
static __attribute__((noinline)) void ain_follow(void)
{
    int32_t pl = 0, pr = 0, pk;
    uint32_t i;
    if (uin_on)
        for (i = 0; i < CTL; i++) {
            int32_t a = uin_l[i] < 0 ? -uin_l[i] : uin_l[i], b = uin_r[i] < 0 ? -uin_r[i] : uin_r[i];
            if (a > pl) pl = a;
            if (b > pr) pr = b;
        }
    pk = pl > pr ? pl : pr;
    ain_fol = follow_step(ain_fol, pk);
    mod_follow = clamp(ain_fol * 2, 0, 32767);
    ain_pk[0] = (int16_t)(pl > ain_pk[0] ? clamp(pl, 0, 32767) : ain_pk[0] - ((ain_pk[0] + 31) >> 5));
    ain_pk[1] = (int16_t)(pr > ain_pk[1] ? clamp(pr, 0, 32767) : ain_pk[1] - ((ain_pk[1] + 31) >> 5));
}

/* (V10.6z4) the expression keys' ramps (seq.c kx_block, here for OCT+ / OCT- as sources) */
#define KX_BSS __attribute__((section(".bss.kx")))   /* (out of the merged statics, as fx.c's djf: theirs keep their places) */
static volatile uint8_t kx_semi KX_BSS;            /* the bend's range, semitones (0: OFF) */
static uint16_t kx_amt[NTRK][2] KX_BSS, kx_ph[NTRK] KX_BSS;   /* the ramps (vibrato depth, bend: 0..65535), the vibrato's phase */
/* (VEL, core.h P_TVEL) a velocity as track t's sound takes it: its distance from 100 scaled by VEL / 127 (127: as
 * played; 0: 100). (V10.7.22) the matrix's VEL follows the velocity as played: seq.c tvel, vel_note; voice.c vel_sound */
static inline uint32_t tvel_of(const track_t *t, uint32_t v)
{
    return FELUCCA_FM4 && t->eng_req % NENGINES == ENGI_DIGITAL ? v : (uint32_t)(100 + ((int32_t)v - 100) * t->p[P_TVEL] / 127);
}
static void vel_note(track_t *t, uint32_t vel);   /* (seq.c) */
/* track i's bend (k 1: smoothstep of its ramp, Q12 0..4096) or vibrato's wave (k 0: a sine near enough, Q15) */
static __attribute__((noinline)) int32_t kx_shape(uint32_t i, uint32_t k)
{
    int32_t x = (kx_amt[i][1] + 8) >> 4, q = (int16_t)kx_ph[i];
    return k ? (x * x >> 12) * (3 * 4096 - 2 * x) >> 12 : q * (32768 - (q < 0 ? -q : q)) >> 13;
}
/* (V10.7.22) the sources: OCT+ the bend's curve, Q15 (OCT BEND OFF: 0), OCT- the vibrato, its depth faded in, bipolar;
 * (V10.8.78) RAMP (rmp[], seq.c ramp_run).
 * (Out of line, as kx_shape and kx_route: new code at the image's end, the sound's code where it was) */
static __attribute__((noinline)) int32_t kx_src(const track_t *t, uint32_t s)
{
    uint32_t i = (uint32_t)(t - trk);
    if (s == MS_RAMP)                                   /* (V10.8.78) the step component RAMP running (stopped: 0) */
        return song.playing && rmp[i].id == RAMP_MOD ? rmp[i].to : 0;
    return s == MS_OCTUP ? (kx_semi ? kx_shape(i, 1u) << 3 : 0) : kx_shape(i, 0u) * (kx_amt[i][0] >> 1) >> 15;
}
/* track i's slots routing OCT- (bit 0) / OCT+ (bit 1): those keys are off its pitch (seq.c kx_block) */
static __attribute__((noinline)) uint32_t kx_route(uint32_t i)
{
    const int16_t *p = &trk[i].p[P_M1SRC];
    uint32_t k, m = 0, s;
    for (k = 0; k < 12u; k += 3u)
        if ((s = (uint32_t)p[k] - MS_OCTUP) < 2u && p[k + 1u] && p[k + 2u])
            m |= 2u >> s;
    return m;
}
/* source s of the track: the per-track ones, the per-voice ones of the latest note-on */
static int32_t mod_tsrc(const track_t *t, uint32_t s, int32_t lfo)
{
    if (s >= MS_T1) return s < MS_OCTUP ? track_env[s - MS_T1] : kx_src(t, s);   /* (V10.7.22 OCT+ OCT-: the keys; V10.8.78
                                                         * RAMP) */
    if ((s == MS_ENV || s == MS_ENV2) && (t->m_vi >= NVOICE || !t->v[t->m_vi].active)) return 0;
    switch (s) {
    case MS_LFO:
        return lfo;
    case MS_ENV:
        return t->m_env;
    case MS_VEL:
        return t->m_vel * 258;
    case MS_KEY:
        return mod_key(t->m_key);
    case MS_RAND:
        return t->m_rnd;
    case MS_MODW:
        return t->mw * 258;
    case MS_AT:
        return t->at * 258;
    case MS_EXPR:
        return (127 - t->ex_off) * 258;
    case MS_STEP:
        return t->ms_v;
    case MS_PROX:                                       /* (V10.14) a hand near the antenna (bt.c) */
        return mod_prox;
    case MS_NOISE:                                      /* (0.7.8) a random wander, a new point every ~46 ms, eased */
        return drift_noise((uint32_t)(t - trk) * 7919u + 0x1234u, mns_clk, 6u - (CTL_LOG2 - 5u));
    default:
        return s == MS_ENV2 ? t->m_env2 : s == MS_FOLLOW ? mod_follow : macro_eff(s - MS_M1);   /* (V10.22 ENV2: out of the switch's run) */
    }
}

/* AMP: the gain (Q15, 0..32767) of source x (bipolar: as 0..1) at amount a */
static int32_t mod_gain(uint32_t s, int32_t x, int32_t a)
{
    int32_t u = MS_BIPOLAR(s) ? (x + 32768) >> 1 : x;
    return clamp(32767 - (a > 0 ? ((32767 - u) * a) >> 6 : (u * -a) >> 6), 0, 32767);
}

/* a per-voice destination d by source value x, amount a */
static void mod_voice_add(uint32_t s, uint32_t d, int32_t x, int32_t a, int32_t *pit, int32_t *cut, int32_t *shp,
                          int32_t *gain)
{
    if (d == MD_PITCH)
        *pit += (x * a * 3) >> 15;
    else if (d == MD_CUT)
        *cut += (x * a) >> 7;
    else if (d == MD_SHP)
        *shp += (x * a) >> 7;
    else
        *gain = mulq15(*gain, mod_gain(s, x, a));
}

/* (JIANT) MS_STEP: the level of the step now towards t->ms_v, at SLEW's pace (0: at once; 127: ~1.5 s) */
static __attribute__((noinline)) void ms_tick(track_t *t)
{
    const int16_t *p = t->p;
    uint32_t per = div_samples((uint32_t)p[P_MSDIV]), len = p[P_MSLEN] > 0 ? (uint32_t)p[P_MSLEN] : 1u;
    int32_t target = p[P_MS0 + (per ? ms_clock / per % len : 0u)] * 258, s = p[P_MSSLW];
    if (!s) {
        t->ms_v = target;
        return;
    }
    t->ms_v += ((target - t->ms_v) * (32767 / (1 + s * s / (8 * (int32_t)CTL / 32)))) >> 15;   /* (a block of 32's step: 1 / (1 + s^2 / 8)) */
}

/* (V10.7.62) LIFE's routes on track t (mod_begin, once a part's block, LIFE on): FILTER and TIMBRE per voice (a filter
 * the voices lack: the track's), PUMP the level, FX the reverb and delay sends; at 100 % twice a slot's full amount.
 * Out of mod_begin's loop (and of the RAM code: a call through a pointer) */
static __attribute__((noinline)) void life_mod(track_t *t, int32_t *off)
{
    static const uint8_t LD[LF_N] = {MD_CUT, MD_SHP, MD_PAN, MD_REV, MD_DLY};   /* (V10.8.64: STEREO, was PUMP's level) */
    mod_t *const mp = &MOD;
    uint32_t q, j, ti = (uint32_t)(t - trk) % NTRK, e = t->engine;
    for (q = 0; q < LF_N; q++) {
        uint32_t d = LD[q], id;
        int32_t v = life_v[q < 3u ? q : 3u], a = v * 127 / 100 + (v > 60 ? ((v - 60) * (v - 60) * 39) >> 8 : 0),
                x = q == 2u ? life_p[ti] : life_x[ti];   /* (V10.8.64, the owner: "todo en 100 mucho más extremo") as
                                                         * before to 60, then curved: at 100 about 2.5 times */
        const param_desc_t *pd;
        if (!a || !x)
            continue;
        if (d == MD_CUT && (e == ENGI_WHEEL || e == ENGI_DRUM || e == ENGI_STRING || e == ENGI_INPUT || e == ENGI_ANALOG))
            d = MD_FCUT;                                /* (ANALOG: its CUTOFF, P_E4, a block's: lighter than a voice's) */
        if (d == MD_CUT) {
            mp->cut += (x * a) >> 7;
            continue;
        }
        if (d == MD_SHP && e == ENGI_ANALOG)            /* (ANALOG: its DRIVE, a block's; its shape would take MORPH's
                                                         * heavier loop) */
            d = MD_E1 + 6u;
        else if (d == MD_SHP) {
            mp->shp += (x * a) >> 7;
            continue;
        }
        id = d == MD_FCUT && e == ENGI_ANALOG ? P_E4 : mod_param(d);
        pd = mod_track_desc(t, id);
        for (j = 0; j < mp->nk && mp->kid[j] != id; j++)
            ;
        if (j == mp->nk) {
            mp->kid[j] = (uint8_t)id;
            mp->keep[j] = t->p[id];
            off[j] = 0;
            mp->nk++;
        }
        off[j] += (((x * a) >> 6) * (pd->max - pd->min)) >> 15;
    }
    if (pkr_v && pkr_d && pkr_a && (pkr_d < MD_CLIP || pkr_d >= MD_MASTER_END)) {   /* (V10.7.66, the owner) a punch-in
                                                         * key's parameter, as a macro route on every track (ui_layer.c
                                                         * pk_mod_bt; the buses': macro_master) */
        uint32_t d = pkr_d, id;
        int32_t a = pkr_a, x = pkr_v * 258;
        const param_desc_t *pd;
        if (d == MD_CUT && (e == ENGI_WHEEL || e == ENGI_DRUM || e == ENGI_STRING || e == ENGI_INPUT)) d = MD_FCUT;
        if (d <= MD_AMP) {
            mp->amp |= d == MD_AMP;
            mod_voice_add(MS_M1, d, x, a, &mp->pit, &mp->cut, &mp->shp, &mp->gain);
            return;
        }
        if (d == MD_PAN && (ti & 1u)) a = -a;            /* (PAN: every other track the other way, the image spread) */
        id = mod_param(d);
        pd = mod_track_desc(t, id);
        for (j = 0; j < mp->nk && mp->kid[j] != id; j++)
            ;
        if (j == mp->nk) {
            mp->kid[j] = (uint8_t)id;
            mp->keep[j] = t->p[id];
            off[j] = 0;
            mp->nk++;
        }
        off[j] += (((x * a) >> 6) * (pd->max - pd->min)) >> 15;
    }
}
static void genv_mod(track_t *t, int32_t *off);
static void (*const volatile LIFE_MOD)(track_t *, int32_t *) = genv_mod;   /* (mod_begin's RAM copy: its reach; V10.8.89:
                                                         * genv_mod, life_mod first) */

/* (BYTE's 1adbf0a6) a per-block destination id moved by x, Q15 of its range: its slot among the block's, kept to put back */
static void clay_off(const track_t *t, mod_t *mp, int32_t *off, uint32_t id, int32_t x)
{
    const param_desc_t *pd = mod_track_desc(t, id);
    uint32_t j;
    for (j = 0; j < mp->nk && mp->kid[j] != id; j++)
        ;
    if (j == mp->nk) {
        if (j >= sizeof mp->kid)                        /* (V10.8.27: the HITs' CUTOFF and the held SUS beside the four:
                                                         * room for them only when the other slots leave it) */
            return;
        mp->kid[j] = (uint8_t)id;
        mp->keep[j] = t->p[id];
        off[j] = 0;
        mp->nk++;
    }
    off[j] += (x * (id == P_LRATE ? 127 : pd->max - pd->min)) >> 15;
}
/* (V10.8.98, the owner: "arpegiador también de timbre con un amount: timbre, decay, paneo... similar a LIFE pero entre el
 * patrón de arpegio y el motor") the ARP's MOD on track t (genv_mod, while t->arp_walk, the last hit's -127..127 held to
 * the next one, seq.c arp_pick, is not 0): TIMB the engine's shape (ANALOG: its DRIVE), DEC the envelope's DECAY, PAN,
 * CUT the filter (the track's on the engines without a voice's), as LIFE moves them; 127 the whole range */
static __attribute__((noinline)) void arp_mod(track_t *t, mod_t *mp, int32_t *off)
{
    uint32_t b = arpc_dest_bits(((uint32_t)(uint16_t)t->p[P_AORDER] >> 9) & 15u), e = t->engine;
    int32_t x = (int8_t)t->arp_walk * 258;
    if (b & ARPC_DB_TIMB) {
        if (e == ENGI_ANALOG) clay_off(t, mp, off, mod_param(MD_E1 + 6u), x);
        else mp->shp += x;
    }
    if (b & ARPC_DB_DEC) clay_off(t, mp, off, P_DEC, x);
    if (b & ARPC_DB_PAN) clay_off(t, mp, off, P_PAN, x);
    if (b & ARPC_DB_CUT) {
        if (e == ENGI_ANALOG) clay_off(t, mp, off, P_E4, x);
        else if (e == ENGI_WHEEL || e == ENGI_DRUM || e == ENGI_STRING || e == ENGI_INPUT) clay_off(t, mp, off, mod_param(MD_FCUT), x);
        else mp->cut += x;
    }
}
/* (V10.8.90) LIFE's FILTER and TIMBRE past 80 on track t (genv_mod, after life_mod: every knob's from life_x there),
 * what each knob's own source (life_evo: lf.s) adds to it, by life_mod's amounts; TIMBRE past 90 also the pitch, up to
 * a semitone at 100. (V10.8.91) FX: below */
static __attribute__((noinline)) void life_ext(track_t *t, int32_t *off)
{
    mod_t *const mp = &MOD;
    uint32_t q, ti = trk_slot(t), e = t->engine;
    int32_t v;
    for (q = 0; q < 2u; q++) {
        uint32_t d = q ? MD_SHP : MD_CUT;
        int32_t a, x = lf.s[ti][q] - life_x[ti];
        v = life_v[q];
        a = v * 127 / 100 + (v > 60 ? ((v - 60) * (v - 60) * 39) >> 8 : 0);
        if (v <= 80 || !x)
            continue;
        if (d == MD_CUT && (e == ENGI_WHEEL || e == ENGI_DRUM || e == ENGI_STRING || e == ENGI_INPUT || e == ENGI_ANALOG))
            d = MD_FCUT;
        if (d == MD_SHP && e == ENGI_ANALOG)            /* (ANALOG: its DRIVE, as life_mod) */
            d = MD_E1 + 6u;
        if (d == MD_CUT)
            mp->cut += (x * a) >> 7;
        else if (d == MD_SHP)
            mp->shp += (x * a) >> 7;
        else
            clay_off(t, mp, off, d == MD_FCUT && e == ENGI_ANALOG ? P_E4 : mod_param(d), (x * a) >> 6);
    }
    if (life_v[1] > 90)                                 /* (up to 15/16 of a semitone, as a slot's PITCH: x * a * 3 >> 15) */
        mp->pit += (lf.s[ti][1] * ((life_v[1] - 90) >> 1) * 3) >> 15;
    if ((v = life_v[3]) > 0) {                          /* (V10.8.91) FX on the REV and DLY sends (life_fx's): the
                                                         * neighbours' swell (life_mod's, taken back) a quarter of what
                                                         * it was (at 100 ~1/5 of the range: a breath, the throws above
                                                         * it), a throw towards the whole send (1/4 of the way at FX 0,
                                                         * all at 100), a DRY slot or the cut closing them */
        int32_t a = v * 127 / 100 + (v > 60 ? ((v - 60) * (v - 60) * 39) >> 8 : 0), x = life_x[ti], c,
                f = ((((x * v) >> 8) * 127) >> 15) - ((((x * a) >> 6) * 127) >> 15), g = lf.tg[ti] * (64 + v * 192 / 100),
                dg = lf.dg[ti] > lf.cg ? lf.dg[ti] : lf.cg;
        for (q = 0; q < 2u; q++) {
            uint32_t j, id = q ? P_DLY : P_REV;
            for (j = 0; j < mp->nk && mp->kid[j] != id; j++)
                ;
            if (j == mp->nk) {                          /* (life_mod's not there: x 0, f 0) */
                if (j >= sizeof mp->kid)
                    continue;
                mp->kid[j] = (uint8_t)id;
                mp->keep[j] = t->p[id];
                off[j] = 0;
                mp->nk++;
            }
            c = clamp(mp->keep[j] + off[j] + f, 0, 127);
            if ((lf.tk[ti] >> q) & 1u)
                c += ((127 - c) * g + 65535) >> 16;
            off[j] = c - ((c * dg) >> 8) - mp->keep[j];
        }
    }
}
/* (V10.8.89) GLO > GLOBAL ENVELOPE (params.c genv_v) on track t, once a part's block while a knob is off its middle: ATK
 * DEC REL each moved by its knob's steps (their times x 10000^(k/127)), SUS times that factor (GENV_F), and a kit's DECAY
 * (P_E3: its hits') moved by DECAY's steps x1.5 (the kit's 9 octaves over 127 against ENV's 13.3: the same factor), added
 * to what the slots move them by (clay_off: d steps of the 0..127 range, d * 258 + 1 above 0), put back by mod_end. A
 * parameter with no room left among the block's stays as it is */
static __attribute__((noinline)) void genv_mod(track_t *t, int32_t *off)
{
    uint32_t k;
    life_mod(t, off);                                   /* (LIFE's STEREO and a punch-in key's routes; none on: nothing) */
    if (life_on)
        life_ext(t, off);                               /* (V10.8.90) LIFE's FILTER TIMBRE FX past 80 */
    if (t->arp_walk)
        arp_mod(t, &MOD, off);                          /* (V10.8.98) the ARP's MOD */
    if (!GENV_ON)
        return;
    for (k = 0; k < 5u; k++) {
        int32_t g = genv_v[k & 3u], v = t->p[P_ATK + (k & 3u)], f = GENV_F[g < 0 ? -g : g], d = v + g;
        if (k == 2u)
            d = g > 0 ? (v * f + 32) >> 6 : (v * 64 + f / 2) / f;
        d = clamp(d, 0, 127) - v;
        if (k == 4u)
            d = t->engine == ENGI_DRUM ? genv_v[1] + (genv_v[1] >> 1) : 0;
        if (d)
            clay_off(t, &MOD, off, k < 4u ? P_ATK + k : P_E3, d * 258 + (d > 0));
    }
}
/* (FM) a destination's knob: CUTOFF on the engines whose filter is the track's (as the matrix), ANALOG's its E5 */
static uint32_t clay_param(const track_t *t, uint32_t d)
{
    return d == MD_FCUT && t->engine == ENGI_ANALOG ? P_E4 : mod_param(d);
}
/* (V10.8.21, BYTE's; V10.8.27 its 1adbf0a6) DRONE CLAY's four: what each adds now on its DEST, as a slot of the whole
 * range (clay.c clay_tick; its AMOUNT in it); the HITs' bundle: the voice as a drum on any engine (its pitch and noise,
 * its level gated, the CUTOFF); a held drone held on any envelope */
static __attribute__((noinline)) void clay_mod(mod_t *mp, const track_t *t, uint32_t tr, int32_t *off)
{
    const clay_hb_t *hb = &form_st[tr].hb;
    uint32_t k;
    if (hb->on) {
        mp->pit += hb->pit;
        mp->amp = 1u;
        mp->gain = mulq15(mp->gain, hb->gain);
        if (hb->cut)
            clay_off(t, mp, off, clay_param(t, MD_FCUT), hb->cut);
    }
    if (!clay[tr][CL_RATE] && t->p[P_SUS] < 100)      /* (the owner: "any engine") a held drone held: a decaying envelope
                                                         * (a pluck's, any engine's) sustains while it is (RATE: struck) */
        clay_off(t, mp, off, P_SUS, (100 - t->p[P_SUS]) * 258);
    for (k = 0; k < 4u; k++) {
        uint32_t d = CLAY_MD[clamp(clay[tr][CL_MF(k, 0u)], 0, CLAY_ND - 1)], id;
        int32_t x = clay_vk(tr, k);
        if (!d || !x)
            continue;
        if (d == MD_CUT && (t->engine == ENGI_WHEEL || t->engine == ENGI_DRUM ||
                            t->engine == ENGI_STRING || t->engine == ENGI_INPUT)) d = MD_FCUT;
        if (d <= MD_AMP) {
            if (clay_is_hit(clay[tr], k) && (d == MD_PITCH || d == MD_AMP))
                continue;                               /* (a HIT's pitch and level: its bundle's) */
            mp->amp |= d == MD_AMP;
            mod_voice_add(MS_LFO, d, x, 64, &mp->pit, &mp->cut, &mp->shp, &mp->gain);
            continue;
        }
        id = clay_param(t, d);
        if (id != P_LRATE && 2 * (int32_t)t->p[id] > mod_track_desc(t, id)->max + mod_track_desc(t, id)->min)
            x = -x;                                     /* (the owner: "a sensible depth") a knob over its middle moved down,
                                                         * under it up: a one-sided shape always has room */
        clay_off(t, mp, off, id, x);
    }
}
/* before a part's block (fx.c mix_part): the per-track offsets, the per-block destinations into t->p.
 * 0 = no slot active (then nothing changed) */
static __attribute__((noinline)) int mod_begin(track_t *t)
{
    mod_t *const mp = &MOD;                          /* (0.6.71) this core's */
    const int16_t *p = t->p;
    int32_t lfo, off[NMSLOT + MX_N + LF_N + 1u + 4u];
    uint32_t k, j, n, tr = (uint32_t)(t - trk) % NTRK, cl = clay[tr][CL_ON] != 0;
    mp->on = 0;
    for (k = 0; k < NMSLOT; k++)
        if (p[P_M1SRC + 3u * k] && p[P_M1DST + 3u * k] && p[P_M1AMT + 3u * k])
            break;
    if (k == NMSLOT && !mx_trk && !life_on && !pkr_v && !cl && !GENV_ON && !t->arp_walk)   /* (V10.8.89: GLOBAL ENV;
                                                         * V10.8.98: the ARP's MOD) */
        return 0;
    lfo = mulq15(t->lfo_val, t->lfo_fade);              /* (the LFO of the block before: track_render ticks it) */
    for (j = k; j < NMSLOT; j++)
        if (p[P_M1SRC + 3u * j] == MS_STEP && p[P_M1AMT + 3u * j]) {
            ms_tick(t);                                 /* (once, for every slot reading it) */
            break;
        }
    mp->on = 1;
    mp->amp = 0;
    mp->nv = mp->nk = 0;
    mp->pit = mp->cut = mp->shp = 0;
    mp->gain = 32767;
    for (n = NMSLOT + mx_hi; k < n; k++) {              /* the track's slots, then (V10.7.59) the MACROS' routes */
        uint32_t s, d;
        int32_t a, x;
        if (k < NMSLOT) {
            s = (uint32_t)p[P_M1SRC + 3u * k]; d = (uint32_t)p[P_M1DST + 3u * k]; a = p[P_M1AMT + 3u * k];
        } else {
            const mx_t *r = &mx_r[k - NMSLOT];
            if (!((mx_on >> (k - NMSLOT)) & 1u))
                continue;
            s = MS_M1 + (r->m & 3u); d = r->d; a = r->a;
        }
        if (!s || !d || !a || s >= MS_N || d >= MD_M1 || (d >= MD_CLIP && d < MD_MASTER_END))   /* (the master's: macro_master) */
            continue;
        /* These engines have no voice-level CUT consumer: use their track filter. */
        if (d == MD_CUT && (t->engine == ENGI_WHEEL || t->engine == ENGI_DRUM ||
                            t->engine == ENGI_STRING || t->engine == ENGI_INPUT)) d = MD_FCUT;
        if (d <= MD_AMP) {                              /* per voice */
            mp->amp |= d == MD_AMP;
            if (MS_VOICE(s)) {
                mp->vsrc[mp->nv] = (uint8_t)s;
                mp->vdst[mp->nv] = (uint8_t)d;
                mp->vamt[mp->nv++] = (int8_t)a;
            } else {
                mod_voice_add(s, d, mod_tsrc(t, s, lfo), a, &mp->pit, &mp->cut, &mp->shp, &mp->gain);
            }
            continue;
        }
        {                                               /* per block: AMT 64 = the whole range */
            uint32_t id = d == MD_FCUT && t->engine == ENGI_ANALOG ? P_E4 : mod_param(d);
            const param_desc_t *pd = mod_track_desc(t, id);
            x = mod_tsrc(t, s, lfo);
            for (j = 0; j < mp->nk && mp->kid[j] != id; j++)
                ;
            if (j == mp->nk) {
                mp->kid[j] = (uint8_t)id;
                mp->keep[j] = p[id];
                off[j] = 0;
                mp->nk++;
            }
            off[j] += (((x * a) >> 6) * (id == P_LRATE ? 127 : pd->max - pd->min)) >> 15;   /* (0.6.51: RATE's free span,
                                                                                               * as before its in-time values) */
        }
    }
    if (cl)                                             /* (V10.8.21, BYTE's) DRONE CLAY's four (out of mod_begin's
                                                         * budget: its own function) */
        clay_mod(mp, t, tr, off);
    if (life_on || pkr_v || GENV_ON || t->arp_walk)     /* (V10.7.62) LIFE's routes; (V10.7.66) a punch-in key's; (V10.8.89)
                                                         * GLOBAL ENVELOPE's (genv_mod, life_mod first) */
        LIFE_MOD(t, off);
    for (j = 0; j < mp->nk; j++) {
        uint32_t id = mp->kid[j];
        const param_desc_t *pd = mod_track_desc(t, id);
        int32_t lo = pd->min, hi = pd->max;
        if (id == P_LRATE)                              /* (0.6.51) the LFO's RATE moved within its kind: free / in time */
            lo = mp->keep[j] < 0 ? lo : 0, hi = mp->keep[j] < 0 ? -1 : hi;
        t->p[id] = (int16_t)clamp(mp->keep[j] + off[j], lo, hi);
    }
    return 1;
}

/* (WAVE, 1.7) eng_wave.c wv_user: how far POS (P_E1, Q8) can move from base on part t, BYTE's wf_span: the depths to
 * the shape of the LFO, the envelope, each matrix slot, macro route and punch-in key on SHP and LIFE's TIMBRE, both ways;
 * all of 0 .. 127 when something moves POS itself (a slot, a macro route or the punch-in key on E2) or CLAY plays the
 * part. Its parameters only, not what they do now: a steady LFO keeps the range */
#ifndef FM1_ADDR                                     /* (hosts: hal/fm1_cc.h not included) */
#define FM1_ADDR(p, g) ((p) = (const void *)&(g))
#endif
/* .. a route's: d (MD_*) its destination, a its amount: its depth on SHP (+ *dep), POS itself (*full) */
static void wv_span_add(uint32_t d, int32_t a, int32_t *dep, uint32_t *full)
{
    *full |= a && d == MD_E1 + 1u;
    *dep += a && d == MD_SHP ? (a < 0 ? -a : a) : 0;
}
static __attribute__((noinline)) void wv_span(const track_t *t, int32_t base, int32_t *lo, int32_t *hi)
{
    const int16_t *p = t->p;
    const void *a;
    const mx_t *r;
    uint32_t k, full;
    int32_t d = (p[P_LD_SHP] < 0 ? -p[P_LD_SHP] : p[P_LD_SHP]) + (p[P_ED_SHP] < 0 ? -p[P_ED_SHP] : p[P_ED_SHP]), v;
    FM1_ADDR(a, clay);
    full = ((const clay_t (*)[52])a)[(uint32_t)(t - trk) % NTRK][CL_ON] != 0;
    for (k = 0; k < NMSLOT; k++)
        if (p[P_M1SRC + 3u * k])
            wv_span_add((uint32_t)p[P_M1DST + 3u * k], p[P_M1AMT + 3u * k], &d, &full);
    FM1_ADDR(a, mx_r);                                /* the macros' routes */
    r = (const mx_t *)a;
    for (k = 0; k < MX_N; k++)
        wv_span_add(r[k].d, r[k].a, &d, &full);
    FM1_ADDR(a, pkr_d);                               /* the punch-in key's */
    k = *(const uint8_t *)a;
    FM1_ADDR(a, pkr_a);
    wv_span_add(k, *(const int8_t *)a, &d, &full);
    FM1_ADDR(a, life_v);                              /* LIFE's TIMBRE (life_mod: its amount, its curve past 60) */
    v = ((const int16_t *)a)[1];
    d += v <= 0 ? 0 : v * 127 / 100 + (v > 60 ? ((v - 60) * (v - 60) * 39) >> 8 : 0);
    *lo = full ? 0 : clamp(base - (d << 8), 0, 127 << 8);
    *hi = full ? 127 << 8 : clamp(base + (d << 8), 0, 127 << 8);
}

/* (V10.7.62) LIFE (params.c life_v: HOME > LIFE): each track moved by the others' sound of the block before, their
 * followers (track_env). Who moves whom: most the track before it in the ring of the tracks (two: each the other's), the
 * rest a quarter. A kit's hits close (negative), a voice's open (positive). (V10.8.90) The work: life_evo, past the
 * sound's recorded code (this one pinned, its size no larger). Per block only: no voice or sample work of its own; every
 * value is a matrix offset, restored after the part */
static void life_evo(uint32_t n, uint32_t was, int32_t *off);
static __attribute__((noinline)) void life_block(int32_t *off)   /* (V10.8.91: off, macro_master's: FX's buses) */
{
    uint32_t n = trk_live < NTRK ? trk_live : NTRK, was = life_on;
    life_on = (uint8_t)((life_v[0] | life_v[1] | life_v[2] | life_v[3]) != 0 && n > 1u);
    life_fol = 0;
    if (life_on)
        life_evo(n, was, off);
    else
        lf.cg = 0;                                      /* (FX's cut let go: the return back over a block, life_ret) */
}
/* (V10.8.90) LIFE's block, once an audio block while it runs (life_block): the ring (each 4 bars of the transport, free
 * on the tempo stopped, a new order: the first 4 bars after PLAY the tracks' own, then a shuffle of the bar count, the
 * same every time; the mover faded from the old ring's to the new one's over ~1.5 s), the followers (life_x as before,
 * each track's memory of them), and each knob's source (lf.s, life_p): to 80 the followers and twice the memory; past
 * 80 centred on the memory (at 100 the followers against what it gathered: below it closes, above it opens), up to x8,
 * slewed */
static void life_fx(uint32_t n, uint32_t on, int32_t *off);
static __attribute__((noinline)) void life_evo(uint32_t n, uint32_t was, int32_t *off)
{
    uint32_t i, j, kit = 0, on = 0, rk = 0, ep, last = NTRK, f, bpm = (uint32_t)song.g[G_BPM];
    for (i = 0; i < n; i++) {
        kit |= (uint32_t)(trk[i].engine == ENGI_DRUM) << i;
        on |= (uint32_t)!trk[i].p[P_MUTE] << i;         /* (the ring: the tracks not muted, in its order) */
    }
    if (song.playing)
        ep = (clk_pos == CLK_START ? 0u : clk_n >> 6) + 1u;   /* (4 bars of 16 1/16s since PLAY; never 0: lf.ord set the
                                                         * first time) */
    else {
        lf.fr += CTL * bpm;                             /* (4 bars on the tempo: FS * 60 * 16 samples x BPM) */
        if (lf.fr >= (uint32_t)FS * 960u) {
            lf.fr -= (uint32_t)FS * 960u;
            lf.fq++;
        }
        ep = lf.fq | 0x80000000u;
    }
    if (ep != lf.ep) {                                  /* (a new order: from the old ring's mover to the new one's) */
        uint32_t h = ep * 2654435761u, k;
        lf.ep = ep;
        lf.fd = 0;
        lf.sd = ep * 0x9E3779B1u ^ bpm;                 /* (V10.8.91) FX's seed: the tempo, the tracks' engines and the
                                                         * memory's signs, the 4 bars' count */
        for (i = 0; i < n; i++)
            lf.sd = lf.sd * 33u + trk[i].engine + ((uint32_t)lf.m[i] >> 31 << 8);
        for (i = 0; i < NTRK; i++) lf.ord[i] = (uint8_t)i, lf.po[i] = lf.pv[i];
        for (i = NTRK - 1u; ep != 1u && i > 0u; i--) {  /* (Fisher-Yates on the count's hash; the first 4 bars: none) */
            h ^= h >> 15; h *= 2246822519u; h ^= h >> 13;
            j = ((h >> 16) * (i + 1u)) >> 16;
            k = lf.ord[i]; lf.ord[i] = lf.ord[j]; lf.ord[j] = (uint8_t)k;
        }
    }
    memset(lf.pv, NTRK, sizeof lf.pv);
    for (j = 0; j < 2u * NTRK; j++) {                   /* (each one's before it, round the ring: the last's the first's) */
        i = lf.ord[j < NTRK ? j : j - NTRK];
        if (i < n && ((on >> i) & 1u)) {
            if (last < NTRK) lf.pv[i] = (uint8_t)last;
            last = i;
        }
    }
    if (!was) {                                         /* (on again: no memory, no fade: lf.po not weighed) */
        memset(lf.m, 0, sizeof lf.m);
        lf.fd = 1024;
    }
    if (lf.fd < 1024u)
        lf.fd++;
    f = lf.fd >> 2;
    for (i = 0; i < n; i++) {
        int32_t x = 0, push = 0, m, mh, q;
        life_x[i] = life_p[i] = 0;
        if (!((on >> i) & 1u))
            continue;
        for (j = 0; j < n; j++) {
            int32_t e = track_env[j] * (256 + (j == lf.pv[i] ? 3 * (int32_t)f : 0) + (j == lf.po[i] ? 768 - 3 * (int32_t)f : 0));
            if (j == i || !((on >> j) & 1u))
                continue;
            x += (kit >> j) & 1u ? -e : e;
            push += e;
        }
        x = clamp(x >> 9, -32767, 32767);               /* (x2 over the weights' 4: a follower seldom peaks full) */
        m = lf.m[i];                                    /* (the memory: a leak of ~3 bars, on the tempo: 2^19 / BPM blocks) */
        m += ((((x << 8) - m) >> 8) * (int32_t)bpm) >> 11;
        lf.m[i] = m;
        mh = m >> 7;                                    /* (twice it, Q15: a memory is lower than the peaks) */
        life_x[i] = (int16_t)clamp(x + mh, -32767, 32767);   /* (life_mod's, every knob's to 80) */
        {   /* (V10.8.64, the owner) STEREO: each track pushed across the stereo field by its neighbours' sound (the louder
             * they play, the further; V10.8.90: its memory too), every other one in the ring the other way, swinging at
             * a speed the track before it sets; past 80 up to x8 (hard left and right) */
            int32_t pu = clamp((push >> 9) + ((mh < 0 ? -mh : mh) >> 1), 0, 32767), tri, t = life_v[2] - 80;
            life_ph[i] = (uint16_t)(life_ph[i] + 24u + ((uint32_t)track_env[lf.pv[i] < NTRK ? lf.pv[i] : i] >> 8));
            tri = (int32_t)(life_ph[i] & 0x7FFFu) * 2 - 32767;
            tri = life_ph[i] & 0x8000u ? -tri : tri;
            q = (((rk++ & 1u) ? -16384 : 16384) + (tri >> 1)) * pu >> 15;
            life_p[i] = (int16_t)clamp((q * (256 + (t > 0 ? t * 90 : 0))) >> 8, -32767, 32767);
        }
        for (j = 0; j < 2u; j++) {                      /* FILTER TIMBRE past 80 (life_ext): centred on the memory, at
                                                         * 100 on -1/2 of it (its own), up to x8, slewed (no clicks) */
            int32_t t = life_v[j] - 80, c = x + mh - ((mh * t * 154) >> 11);
            if (t > 0) {
                c = clamp((c * (256 + t * 90)) >> 8, -32767, 32767);
                lf.s[i][j] = (int16_t)(lf.s[i][j] + ((c - lf.s[i][j]) >> 3));
            }
        }
    }
    life_fol = (uint8_t)(on & ~track_follow_mask);      /* (the followers LIFE alone asks for: every 4th sample, fx.c) */
    track_follow_mask |= (uint8_t)on;                   /* (every track's follower: the next block's) */
    if (life_v[3] || lf.cg)
        life_fx(n, on, off);                            /* (V10.8.91) FX's send engine */
}
static uint32_t life_h(uint32_t h)                      /* (a 32-bit mix: the same in, the same out) */
{
    h ^= h >> 16; h *= 0x7FEB352Du; h ^= h >> 15; h *= 0x846CA68Bu;
    return h ^ (h >> 16);
}
/* (V10.8.91, the owner: "fx ... mas dinamico, cortar colas, activar reverb en un golpe, tener mas espacio, estirar
 * secuencias de sends") LIFE's FX, once a block (life_evo, after the followers), on the transport's 1/16s (stopped: on
 * the tempo, life_evo's clock). A send sequence a track: 16 slots PASS REV DLY DRY drawn from the seed (the song, the
 * memory; a new one every other 4 bars; the bar's first slot more often a throw), at 1/16, 1/8 or 1/4: the rate
 * stretching over the 4 bars' lines, a track its own (past 80 the last 2 bars of 4 one step slower; under 40 1/8). A hit
 * (the follower's rise, louder the lower FX is) in a REV or DLY slot throws that send whole until the slot's end (past
 * 80 one more, both sends 1 in 4); a DRY slot closes the sends. The cut, by chance on the bar's last 1/16 (from 20: 12 %
 * at 25, 23 % at 50, 62 % at 100; past 80 its 8th too, half as often): every send closed, the return ducked (fx.c
 * life_ret, ~6 ms), the delay's FEEDBK and the reverb's SIZE to 0, the tails stop dead; the next 1/16's hits all thrown
 * (past 80 both sends). Past 40 a throw opens the space: SIZE towards 118 (CLOUD's FREEZE at 127 left alone), FEEDBK
 * towards 90 (x0.78 a pass, never a runaway), back over ~2 s. FX 0: no throw, no cut (the cut let go, then not called) */
static __attribute__((noinline)) void life_fx(uint32_t n, uint32_t on, int32_t *off)
{
    int32_t v = life_v[3], w, b;
    uint32_t i, k, S, ns, h, any = 0;
    S = song.playing ? (clk_pos == CLK_START ? 0u : clk_n) : lf.fq * 64u + lf.fr / ((uint32_t)FS * 15u);
    ns = S != lf.ls;
    lf.ls = S;
    if (!v)
        n = 0, lf.cn = 0;
    else if (ns) {                                      /* a new 1/16: the cut (its end: the big throw) */
        h = life_h(lf.sd ^ S);
        lf.big = 0;
        if (lf.cn)
            lf.big = !--lf.cn;
        else if (v > 20 && ((S & 15u) == 15u || ((S & 15u) == 7u && v >= 80)) && (h & 255u) < (uint32_t)(v - 20) << ((S >> 3) & 1u))
            lf.cn = 1;
    }
    for (i = 0; i < n; i++) {
        int32_t e = track_env[i], r = e - lf.s[i][2], tg = lf.tg[i], dg = lf.dg[i];
        uint32_t hold, rs = v < 40 ? 1u : ((0x1210u >> (((lf.ep + i) & 3u) << 2)) & 3u) + (v >= 80 && (S & 32u));   /* (1/16 1/8 1/4 1/8) */
        k = lf.tk[i];
        hold = k >> 4;
        lf.s[i][2] = (int16_t)e;                        /* (the follower's rise: a hit) */
        if (rs > 2u)
            rs = 2u;
        if (ns && !(S & ((1u << rs) - 1u))) {           /* its slot: drawn, a throw's hold counted */
            uint32_t tp = (uint32_t)(v * v * 9 / 500 + 8) + ((S & 15u) ? 0u : 32u), u;
            h = life_h(lf.sd ^ i << 24 ^ (lf.ep >> 1) << 8 ^ ((S >> rs) & 15u));
            u = h & 255u;
            k = (k & 3u) | (u < tp ? 1u + ((h >> 8) & 1u) : u < tp + (uint32_t)(v > 30 ? v - 30 : 0) ? 3u : 0u) << 2;
            hold -= hold != 0u;
        }
        if (((on >> i) & 1u) && !lf.cn && r > 4096 - v * 32 && r * 5 > e && ((k >> 2) - 1u < 2u || lf.big)) {
            k = (k & 12u) | (v >= 80 && (lf.big || !(r & 3)) ? 3u : lf.big ? 1u : k >> 2);
            hold = 1u + (v >= 80);
        }
        if (lf.cn || !((on >> i) & 1u))
            hold = 0;
        any |= hold;
        lf.tg[i] = (uint8_t)(hold ? (tg > 159 ? 255 : tg + 96) : (tg > 12 ? tg - 12 : 0));   /* (in ~4 ms, out ~30) */
        lf.dg[i] = (uint8_t)(k >> 2 == 3u && !hold ? (dg > 191 ? 255 : dg + 64) : (dg > 64 ? dg - 64 : 0));
        lf.tk[i] = (uint8_t)((k & 15u) | hold << 4);
    }
    k = lf.cg;
    lf.cg = (uint8_t)(lf.cn ? (k > 191u ? 255u : k + 64u) : (k > 32u ? k - 32u : 0u));
    w = any && v > 40 ? (v - 40) * 1092 : 0;            /* the space: up in ~23 ms, back in ~2 s (the cut: shut) */
    k = lf.sp;
    lf.sp = (uint16_t)(lf.cn ? 0 : (int32_t)k < w ? (k + 4096 < (uint32_t)w ? k + 4096 : (uint32_t)w) : k > 48u ? k - 48u : 0u);
    for (i = 0; i < 2u; i++) {                          /* SIZE, FEEDBK */
        int32_t *o = off + (i ? MD_DFDBK - MD_CLIP : MD_RSIZE - MD_CLIP), g = song.g[i ? G_DFDBK : G_RSIZE], top = i ? 90 : 118;
        b = clamp(g + *o, 0, 127);
        if (b < 127) {
            w = b < top ? b + (((top - b) * lf.sp) >> 16) : b;
            *o = w - ((w * lf.cg) >> 8) - g;
        }
    }
}

/* (JIANT) once an audio block, before the parts (fx.c): CLIP and PUNCH as the master plays them, the stored
 * values plus every track's slots on them (per-voice sources: the latest note-on's value; LFO: the block before) */
static void (*const volatile DLY_REV_SET)(void);         /* (fx.c: REVERSE's grains, set from flash) */
static __attribute__((noinline)) void macro_master(void)
{
    int32_t off[MD_MASTER_END - MD_CLIP] = {0}, mm[4] = {0};
    uint32_t i, k, any = 0, sw1 = 0;
    mns_clk++;
    for (k = 0; k < 4u; k++) macro_e[k] = (int16_t)clamp(macro_v[k] * 258 + macro_mm[k], 0, 32767);
    DLY_REV_SET();
    if (ain_sw)                                         /* (SWARM: a track's SOURCE; its own block, a USB input too) */
        AIN_SWARM(CTL);
    ain_follow();
    for (i = 0; i < NTRK; i++) {
        track_env[i] = (int16_t)follow_step(track_env[i], track_pk[i]);
        track_pk[i] = 0;
    }
    track_follow_mask = 0;
    for (i = 0; i < trk_live; i++) {
        const track_t *t = &trk[i];
        if (t->engine == ENGI_INPUT && t->p[P_E0] == AIN_SW && !sw1)
            ain_tr = (uint8_t)i, sw1 = 1;               /* (SWARM: the first SWARM track's knobs and scale) */
        any |= t->engine == ENGI_INPUT;
        for (k = 0; k < NMSLOT; k++) {
            uint32_t s = (uint32_t)t->p[P_M1SRC + 3u * k], d = (uint32_t)t->p[P_M1DST + 3u * k];
            int32_t a = t->p[P_M1AMT + 3u * k], v;
            if (!s || !a || s >= MS_N || !d || d >= MD_N) continue;
            if (s - MS_T1 < NTRK) track_follow_mask |= (uint8_t)(1u << (s - MS_T1));
            if ((d < MD_CLIP || d >= MD_MASTER_END) && d < MD_M1) continue;
            v = (mod_tsrc(t, s, mulq15(t->lfo_val, t->lfo_fade)) * a) >> 6;   /* Q15: AMT 64 at a full source = the range */
            if (d >= MD_M1) { mm[d - MD_M1] += v; continue; }   /* (V10.8.7) a macro moved: every route of it */
            if (d <= MD_PNCH)
                off[d - MD_CLIP] += (v * 100) >> 15;
            else {                                      /* (0.7.0) an FX bus global: its whole range */
                const param_desc_t *pd = &GP[GFX_ID[d - MD_DTIME]];
                off[d - MD_CLIP] += (v * (d == MD_DTIME ? DT_FREE + 47 : pd->max - pd->min)) >> 15;   /* (0.8.4: TIME's
                                                         * range as it was, its free times since appended: a slot's
                                                         * depth the same) */
            }
        }
    }
    for (k = 0; k < 4u; k++) macro_mm[k] = (int16_t)clamp(mm[k], -32767, 32767);
    {   /* (V10.7.59) the MACROS' routes: which act; the master's destinations once (not a track's each) */
        uint32_t on = 0, tr = 0, hi = 0;
        for (k = 0; k < MX_N; k++) {
            const mx_t *r = &mx_r[k];
            uint32_t d = r->d;
            int32_t v;
            if (!d || d >= MD_M1 || !r->a || !macro_eff((uint32_t)r->m))
                continue;
            on |= 1u << k;
            hi = k + 1u;
            if (d < MD_CLIP || d >= MD_MASTER_END) {
                tr = 1;
                continue;
            }
            v = (macro_eff((uint32_t)r->m) * r->a) >> 6;
            if (d <= MD_PNCH)
                off[d - MD_CLIP] += (v * 100) >> 15;
            else {
                const param_desc_t *pd = &GP[GFX_ID[d - MD_DTIME]];
                off[d - MD_CLIP] += (v * (d == MD_DTIME ? DT_FREE + 47 : pd->max - pd->min)) >> 15;
            }
        }
        if (pkr_v && pkr_a && pkr_d >= MD_DTIME && pkr_d < MD_MASTER_END) {   /* (V10.7.66) a punch-in key on a bus */
            const param_desc_t *pd = &GP[GFX_ID[pkr_d - MD_DTIME]];
            int32_t v = (pkr_v * 258 * pkr_a) >> 6;
            off[pkr_d - MD_CLIP] += (v * (pkr_d == MD_DTIME ? DT_FREE + 47 : pd->max - pd->min)) >> 15;
        }
        mx_on = (uint16_t)on;
        mx_hi = (uint8_t)hi;
        mx_trk = (uint8_t)tr;
    }
    life_block(off);                                    /* (V10.7.62) LIFE; (V10.8.91) its FX on the buses */
    ain_any = (uint8_t)any;
    ain_sw = (uint8_t)sw1;
    clip_eff = (int16_t)clamp(song.g[G_CLIP] + off[0], 0, 100);
    pnch_eff = (int16_t)clamp(song.g[G_PUNCH] + off[1], 0, 100);
    for (k = 0; k < 8u; k++)
        gfx_off[k] = (int16_t)clamp(off[MD_DTIME - MD_CLIP + k], -32000, 32000);
}

/* after the part's block (when MOD.on): the stored values back */
static __attribute__((noinline)) void mod_end(track_t *t)
{
    mod_t *const mp = &MOD;                          /* (0.6.71) this core's */
    uint32_t j;
    for (j = 0; j < mp->nk; j++)
        t->p[mp->kid[j]] = mp->keep[j];
    mp->on = 0;
}

/* a voice's modulation (voice.c track_render, when MOD.on), onto its vmod_t m as track_render made it:
 * pitch (the increment again, with the fine factor fine as there), cutoff and shape (clamped to what the
 * fixed routings can reach), the amplitude (and v->env_out, the next block's start). env: its envelope */
static __attribute__((noinline)) void mod_voice(track_t *t, voice_t *v, vmod_t *m, int32_t fine)
{
    mod_t *const mp = &MOD;                          /* (0.6.71) this core's */
    int32_t pit = mp->pit, cut = mp->cut, shp = mp->shp, gain = mp->gain, env = m->envq15;
    uint32_t k;
    if (v == &t->v[t->m_vi]) {
        t->m_env = env;                                 /* ENV of the latest note, for per-block destinations */
        t->m_env2 = m->env2q15;                         /* (V10.22) and its ENV 2 */
    }
    {
        int32_t xv[MS_ENV2 + 1];                               /* (V10.22) the per-voice sources by number, read in the loop */
        xv[MS_ENV] = env;
        xv[MS_VEL] = v->mvel * 258;
        xv[MS_KEY] = mod_key(v->note);
        xv[MS_RAND] = v->mrnd;
        xv[MS_ENV2] = m->env2q15;
        for (k = 0; k < mp->nv; k++) {
            uint32_t s = mp->vsrc[k];
            mod_voice_add(s, mp->vdst[k], xv[s], mp->vamt[k], &pit, &cut, &shp, &gain);
        }
    }
    if (pit) {
        m->pitch16 = clamp(m->pitch16 + pit, 0, 2047);
        m->inc = pitch_inc(m->pitch16);
        if (fine)
            m->inc += (uint32_t)((int32_t)(m->inc >> 12) * fine);
    }
    m->cutoff = clamp(m->cutoff + cut, -150 * 256, 150 * 256);
    m->shape = clamp(m->shape + shp, -62 * 256, 190 * 256);
    if (mp->amp) {
        m->amp1 = mulq15(m->amp1, gain);
        v->env_out = m->amp1;
    }
}

/* a note-on of track t (voice.c trk_note_on): the per-voice sources of the latest note */
static void mod_note(track_t *t, uint32_t note, uint32_t vel)
{
    vel_note(t, vel);                               /* (V10.7.22) m_vel: the velocity as played (VEL: the sound's share) */
    t->m_key = (uint8_t)note;
    t->m_rnd = mod_rand();
}

/* a MIDI controller for track t (seq.c events_block): CC1 / CC11 / channel aftertouch; CC121 resets them */
static __attribute__((noinline)) void mod_midi(track_t *t, uint32_t st, uint32_t d1, uint32_t d2)
{
    if (st == 0xD0u) {
        t->at = (uint8_t)d1;
    } else if (st == 0xB0u) {
        if (d1 == 1u)
            t->mw = (uint8_t)d2;
        else if (d1 == 11u)
            t->ex_off = (uint8_t)(127u - d2);
        else if (d1 == 121u)
            t->mw = t->at = t->ex_off = 0;
    }
}

/* Selection policy only: stored IDs and DSP semantics never change here. */
BTAPP_FN static int mod_dst_ok(const track_t *t, uint32_t d)
{
    uint32_t e = eng_idx(t->eng_req), k;
    if (d >= MD_N) return 0;
    if (d >= MD_M1) return 1;                           /* (V10.8.7) the macros */
    if (d == MD_CUT) {
        if (e == ENGI_ADD || (e == ENGI_VOICE && t->p[P_VLANG])) return 0;
        if (e == ENGI_ANIMAL) return t->p[P_E0] == AN_PULSE || t->p[P_E0] >= AN_WING;
    }
    if (d == MD_SHP && (e == ENGI_DRUM || e == ENGI_ANIMAL || e == ENGI_INPUT)) return 0;
    if (d == MD_PITCH && e == ENGI_DRUM) return 0;
    if (e == ENGI_INPUT && !t->p[P_E3] && (d == MD_PITCH || d == MD_AMP || d == MD_VIB)) return 0;
    if (d >= MD_E1 && d < MD_CLIP) {
        const param_desc_t *pd = track_desc(t, P_E0 + (k = d - MD_E1));
        if (!pd->label || !pd->label[0] || pd->label[0] == '-' || pd->max - pd->min <= 1) return 0;
        if (e == ENGI_FM6 && (k == 7u || k == 3u || k == 5u)) return 0;  /* SLOT requires a bank load, not a parameter offset. */
        if (e == ENGI_LOFI && k == 1u) return 0;         /* (V10.8.62) MATH's WAVE (BYTE FLOAT SYNC): a list, as when it was two */
        if (e == ENGI_STRING && k == 3u && t->p[P_E0] != SX_FDBK) return 0; /* POS is excitation-only. */
        if (e == ENGI_WAVE && (k == 0u || k == 2u || k == 4u)) return 0;  /* WAVE's A WARP B: lists (a table, a warp) */
        if (e == ENGI_INPUT && (k == 3u || (k == 5u && !t->p[P_E3]) || (k == 4u && (t->p[P_E0] != AIN_ST || t->p[P_E3])))) return 0;
    }
    return 1;
}

/* Hide exact aliases and composite legacy controls from new routes. */
BTAPP_FN static int mod_dst_offer_bt(const track_t *t, uint32_t d)
{
    uint32_t e = eng_idx(t->eng_req);
    if (!mod_dst_ok(t, d)) return 0;
    if (d == MD_CUT && (e == ENGI_WHEEL || e == ENGI_DRUM || e == ENGI_STRING || e == ENGI_INPUT || e == ENGI_ANIMAL)) return 0;
    if (d == MD_SHP && (e == ENGI_PHASE || e == ENGI_FM6 || (e == ENGI_STRING && t->p[P_E0] == SX_FDBK))) return 0;
    return d != MD_FCUT || e != ENGI_ANALOG; /* ANALOG already offers its actual CUT parameter. */
}

/* UI policy lives in the existing checked cold-code bank. Incomplete old
 * packages retain the generic selector; never call an unmatched segment. */
static int mod_dst_offer(const track_t *t, uint32_t d)
{
    return bt_hw_seg() ? mod_dst_offer_bt(t, d) : d < MD_N;
}

/* Bounded, clamped navigation. An old unavailable route survives until edited. */
static int32_t mod_dst_turn(const track_t *t, int32_t d, int32_t steps)
{
    int32_t dir = steps > 0 ? 1 : -1, v, n;
    d = clamp(d, 0, MD_N - 1); steps = clamp(steps, -MD_N, MD_N);
    n = steps > 0 ? steps : -steps;
    while (n-- > 0) {
        for (v = d + dir; v > 0 && v < MD_N - 1 && !mod_dst_offer(t, (uint32_t)v); v += dir) ;
        if (v < 0 || v >= MD_N || !mod_dst_offer(t, (uint32_t)v)) break;
        d = v;
    }
    return d;
}

static char mod_dst_scope(const track_t *t, uint32_t d)
{
    uint32_t e = eng_idx(t->eng_req);
    if ((d >= MD_CLIP && d < MD_MASTER_END) || d >= MD_M1) return 'M';
    if (d && d <= MD_AMP && !(d == MD_CUT && (e == ENGI_WHEEL || e == ENGI_DRUM || e == ENGI_STRING || e == ENGI_INPUT))) return 'V';
    return 'T';
}

static const char *mod_dst_name_bt(const track_t *t, int32_t v)   /* (bt-host) back in the image: BTSEG pays for HOST */
{
    uint32_t e = eng_idx(t->eng_req), k;
    v = clamp(v, 0, MD_N - 1);
    if (!mod_dst_ok(t, (uint32_t)v)) return "N/A";
    if (v >= MD_E1 && v < MD_CLIP) return track_desc(t, P_E0 + (uint32_t)v - MD_E1)->label;
    if (v == MD_CUT) {
        static const uint8_t CUT_ID[NENGINES] = {P_E4, P_FCUT, P_E2, P_FCUT, P_FCUT, P_E0, P_FCUT, P_FCUT,
                                                P_FCUT, P_FCUT, P_FCUT, P_E2, P_E2, P_FCUT, P_FCUT, P_FCUT};
        if (e == ENGI_WHEEL || e == ENGI_DRUM || e == ENGI_STRING || e == ENGI_INPUT) return PN_AT(N_MDST, MD_FCUT);
        return track_desc(t, CUT_ID[e])->label;
    }
    if (v == MD_SHP) {
        static const uint8_t SHP_ID[NENGINES] = {P_MORPH, P_MORPH, P_E2, P_MORPH, P_MORPH, P_E4, P_MORPH, P_E6,
                                                P_E2, P_E1, P_MORPH, P_E1, P_MORPH, P_E5, P_MORPH, P_MORPH};
        if (e == ENGI_FM6) return "FB+MOD";
        if (e == ENGI_STRING && t->p[P_E0] == SX_FDBK) return "BR+SIZE";
        k = e == ENGI_LOFI && t->p[P_E1] >= RW_BYTE ? P_E3 : SHP_ID[e];
        return track_desc(t, k)->label;
    }
    return PN_AT(N_MDST, v);
}

static const char *mod_dst_name(const track_t *t, int32_t v)
{
    return bt_hw_seg() ? mod_dst_name_bt(t, v) : PN_AT(N_MDST, clamp(v, 0, MD_N - 1));
}

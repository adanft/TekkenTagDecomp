/*
 * VU1: the vertex unit. The game uploads its VU1 programs once (the boot packet, src/vu1/*.vsm) and, per object
 * and per batch, matrices and vertices through VIF1 UNPACK (gs_vif1.c); MSCAL / MSCALF / MSCNT run a program,
 * which transforms, lights and clips the batch and sends the finished GIF packet to the GS with XGKICK (PATH1):
 *     VIF1 UNPACK / MPG / MSCAL  ->  VU1 memory and program  ->  vu_fast.c  ->  XGKICK  ->  GIF (gs_core.c)
 * The ORIGINAL programs run unchanged on the shared micro-mode interpreter (vu_fast.c, predecoded; vu_micro.c, the
 * reference) with the EE float model's vector-unit arithmetic. TTT_VU_CHECK=1 runs every program on both and compares.
 *
 * Structure after the reference project's VU1 unit (port/src/gs/gs_vu1.c of Tenkaichi3Decomp): the program runs to
 * its end at the VIF code that starts it, XGKICK hands the GIF one packet (its tags up to EOP, read across the end of
 * VU memory) at once.
 *
 * old-hw-perf T5: the game's own programs (src/vu1/vu1.vsm) run as C instead (vu1_native_inl.h, which
 * port/tools/vu1gen.py writes from the listings; Vu1_RunNative in vu_fast.c) while micro memory holds their words: each
 * program's FNV-1a hash is checked again when micro memory may have changed (an MPG, a reset, a state load), and the
 * first instruction of an entry at every run (against its copy taken from micro memory when the program was
 * recognised: no game word is in the program). Other programs, other start slots and vf0 / vi0 out of place run on the interpreter. TTT_VU1_NATIVE=0
 * runs everything on the interpreter; TTT_VU_CHECK=1 compares the reference with what runs (the C program where there
 * is one).
 *
 * TTT_SELFTEST=vu1 runs small hand-assembled programs (scripts/vuasm.py) through VIF1 and checks their results
 * against the VU's rules: pairing, branches and their delay slots, the E bit, Q / P latency, the MAC and clipping
 * flags' delay, integer and EFU instructions, XTOP / XITOP with the double buffer, XGKICK; then the programs in C
 * against the reference interpreter from random states (native_selftest), their words from the game's boot packet in
 * the game data (skipped, and said so, without it).
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define memcpy __builtin_memcpy /* -fno-builtin: inline the small copies of the hot paths */
#include "port_addr.h"
#include "gs.h"
#include "vu_micro.h"
#include "plat_state.h"

#define VU1_DATA ((uint8_t *)Port_Ptr(0x1100C000u))
#define VU1_MICRO ((uint8_t *)Port_Ptr(0x11008000u))

static uint32_t sVf[32][4] __attribute__((aligned(16)));
static uint16_t sVi[16];
static uint32_t sAcc[4], sQ;
static VuOp sOps[0x800]; /* the predecoded program cache (vu_fast.c) */
static VuCore sVu = { .ops = sOps }; /* (ops is not part of a state: set here for a process that starts from one) */
static uint32_t sRuns, sKicks, sEndless;
static uint32_t sEntry[0x800], sLastEntry; /* runs per entry address (MSCNT counts for the program it continues) */
static uint64_t sEntryNs[0x800]; /* TTT_VU1_CALLS: their time (ns) */
static int sTimed = -1;
/* the programs in C: TTT_VU1_NATIVE (default on), the runs that started in C */
static int sNative = -1;
static uint32_t sNativeRuns;
/* micro memory as last identified: gGsVu1Mpg and sMicroGen (resets, state loads, writes of the self-tests) then, and
   the gVu1NativeEntry starting at each slot (-1: none, or its program's words are not there), and each recognised
   entry's instruction as micro memory held it then (valid only where sNativeAt names the entry) */
static uint32_t sMicroGen = 1, sIdMpg, sIdGen;
static int16_t sNativeAt[0x800];
static uint8_t sEntryWord[256][8];

static void kick(uint32_t qw);

void Gs_Vu1MicroWritten(void) { sMicroGen++; }

static uint64_t micro_hash(uint32_t slot, uint32_t len) {
    const uint8_t *m = VU1_MICRO;
    uint64_t h = 0xCBF29CE484222325ull;
    uint32_t k;

    for (k = slot * 8; k < (slot + len) * 8; k++) {
        h = (h ^ m[k & 0x3FFF]) * 0x100000001B3ull;
    }
    return h;
}

static void identify(void) {
    uint8_t ok[256];
    int k;

    for (k = 0; k < gVu1NativeProgs && k < 256; k++) {
        ok[k] = micro_hash(gVu1NativeProg[k].slot, gVu1NativeProg[k].len) == gVu1NativeProg[k].hash;
    }
    for (k = 0; k < 0x800; k++) {
        sNativeAt[k] = -1;
    }
    for (k = 0; k < gVu1NativeEntries && k < 256; k++) {
        if (ok[gVu1NativeEntry[k].prog]) { /* its program's hash matched: the words it was generated from are there */
            sNativeAt[gVu1NativeEntry[k].pc] = (int16_t)k;
            memcpy(sEntryWord[k], VU1_MICRO + gVu1NativeEntry[k].pc * 8, 8);
        }
    }
    sIdMpg = gGsVu1Mpg;
    sIdGen = sMicroGen;
}

/* The gVu1NativeEntry for a run from slot pc, or -1 (the interpreter). */
static int native_entry(uint32_t pc) {
    int k;

    if (sNative <= 0) {
        if (sNative == 0) {
            return -1;
        }
        {
            const char *e = getenv("TTT_VU1_NATIVE");
            sNative = !(e != NULL && e[0] == '0' && e[1] == 0);
        }
        if (!sNative) {
            return -1;
        }
    }
    if (sIdMpg != gGsVu1Mpg || sIdGen != sMicroGen) {
        identify();
    }
    k = sNativeAt[pc & 0x7FF];
    if (k < 0) {
        return -1;
    }
    /* the entry's own instruction too (cheap: the EE's own writes to micro memory, Gfx_Init's clearing, bump no
       counter), against the copy identify() took when the program's hash matched: the generated program's words */
    if (memcmp(VU1_MICRO + (pc & 0x7FF) * 8, sEntryWord[k], 8) != 0) {
        return -1;
    }
    return k;
}

static int run(uint32_t pc, int k) { return k >= 0 ? Vu1_RunNative(&sVu, k) : Vu_Run(&sVu, pc); }

void Gs_Vu1Reset(void) {
    memset(sVf, 0, sizeof sVf);
    memset(sVi, 0, sizeof sVi);
    memset(sAcc, 0, sizeof sAcc);
    sQ = 0;
    memset(&sVu, 0, sizeof sVu);
    sVf[0][3] = 0x3F800000u;
    sVu.vf = sVf;
    sVu.vi = sVi;
    sVu.acc = sAcc;
    sVu.q = &sQ;
    sVu.micro = VU1_MICRO;
    sVu.data = VU1_DATA;
    sVu.microMask = 0x7FF;
    sVu.dataMask = 0x3FF;
    sVu.vu1 = 1;
    sVu.kick = kick;
    sVu.settle = 1;
    sVu.ops = sOps;
    sMicroGen++;
}

/* The quadwords of the GIF packet at quadword `a` of VU1 memory, tag by tag up to the one with EOP (at most all of VU
   memory: a broken packet, send what there is). */
static uint32_t kick_len(uint32_t a) {
    uint32_t len = 0;
    for (;;) {
        uint64_t lo;
        uint32_t nloop, flg, nreg, n;
        memcpy(&lo, VU1_DATA + a * 16, 8);
        nloop = lo & 0x7FFF;
        flg = (lo >> 58) & 3;
        nreg = (lo >> 60) & 15;
        if (nreg == 0) {
            nreg = 16;
        }
        n = 1 + (flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop);
        if (len + n > 0x400) {
            n = 0x400 - len;
        }
        len += n;
        a = (a + n) & 0x3FF;
        if (((lo >> 15) & 1) || len >= 0x400) {
            return len;
        }
    }
}

/* XGKICK: the GIF packet at quadword `qw` of VU1 memory. When the GIF runs on this thread it reads the packet where it
   lies (the program goes on only after it), unless the packet wraps around the end of VU memory; the GIF thread's
   queue gets a copy, written in place. */
static void kick(uint32_t qw) {
    static uint8_t local[0x4000];
    uint8_t *q = Gs_AsyncGifReserve(0x400), *buf = q != NULL ? q : local;
    uint32_t a = qw & 0x3FF, len = kick_len(a), first = len < 0x400 - a ? len : 0x400 - a;

    sKicks++;
    if (q == NULL && first == len) {
        Gs_Gif(1, VU1_DATA + a * 16, len);
        return;
    }
    memcpy(buf, VU1_DATA + a * 16, first * 16);
    memcpy(buf + first * 16, VU1_DATA, (len - first) * 16);
    if (q != NULL) {
        Gs_AsyncGifCommit(1, len);
    } else {
        Gs_Gif(1, buf, len);
    }
}

/* TTT_VU_CHECK=1: each program also runs on the reference interpreter, from a copy of the unit (registers, data
   memory, pipeline) whose XGKICKs only hash their packets; both must end in the same state with the same packets. The
   unit itself runs what it runs without the check: the program in C where there is one (k >= 0). */
static int sCheck = -1;
static uint32_t sCheckRuns, sCheckBad;
static uint32_t sRefVf[32][4] __attribute__((aligned(16)));
static uint16_t sRefVi[16];
static uint32_t sRefAcc[4], sRefQ;
static uint8_t sRefData[0x4000];
static uint64_t sHash[3];

static void hash_packet(int which, const uint8_t *data, uint32_t qw) {
    uint32_t a = qw & 0x3FF, n = 0;
    uint64_t h = sHash[which];
    for (;;) { /* the quadwords kick() sends */
        uint64_t lo, w[2];
        uint32_t nloop, flg, nreg, len;
        memcpy(&lo, data + a * 16, 8);
        nloop = lo & 0x7FFF;
        flg = (lo >> 58) & 3;
        nreg = (lo >> 60) & 15;
        nreg = nreg == 0 ? 16 : nreg;
        len = 1 + (flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop);
        len = n + len > 0x400 ? 0x400 - n : len;
        for (; len != 0; len--, n++, a = (a + 1) & 0x3FF) {
            memcpy(w, data + a * 16, 16);
            h = (h ^ w[0]) * 0x100000001B3ull ^ w[1];
        }
        if (((lo >> 15) & 1) || n >= 0x400) {
            break;
        }
    }
    sHash[which] = h * 31 + 1;
}
static void ref_kick(uint32_t qw) { hash_packet(0, sRefData, qw); }
static void fast_kick(uint32_t qw) {
    hash_packet(1, VU1_DATA, qw);
    kick(qw);
}

static int run_checked(uint32_t pc, int k) {
    VuCore ref = sVu;
    int r0, r1;

    memcpy(sRefVf, sVf, sizeof sVf);
    memcpy(sRefVi, sVi, sizeof sVi);
    memcpy(sRefAcc, sAcc, sizeof sAcc);
    sRefQ = sQ;
    memcpy(sRefData, VU1_DATA, sizeof sRefData);
    ref.vf = sRefVf;
    ref.vi = sRefVi;
    ref.acc = sRefAcc;
    ref.q = &sRefQ;
    ref.data = sRefData;
    ref.kick = ref_kick;
    ref.ops = NULL;
    sHash[0] = sHash[1] = 0;
    r0 = Vu_RunRef(&ref, pc);
    sVu.kick = fast_kick;
    r1 = run(pc, k);
    sVu.kick = kick;
    sCheckRuns++;
    if (r0 != r1 || sHash[0] != sHash[1] || !Vu_SameState(&ref, &sVu)) {
        if (sCheckBad++ < 5) {
            fprintf(stderr, "ttt: vu1 check: run %u (entry 0x%03X, %s) differs from the reference\n", sRuns, pc,
                    k >= 0 ? "in C" : "interpreter");
        }
    }
    return r1;
}

/* MSCAL / MSCALF (addr: the instruction address) or MSCNT (addr < 0: where the last program stopped), with TOP and
   ITOP as the VIF latched them. */
void Gs_Vu1Run(int addr, uint32_t top, uint32_t itop) {
    uint32_t pc;
    int rc, k;

    if (sVu.vf == NULL) {
        Gs_Vu1Reset();
    }
    sVu.top = top;
    sVu.itop = itop;
    sRuns++;
    if (addr >= 0) {
        sLastEntry = (uint32_t)addr & 0x7FF;
    }
    sEntry[sLastEntry]++;
    if (sCheck < 0) {
        sCheck = getenv("TTT_VU_CHECK") != NULL;
    }
    pc = addr >= 0 ? (uint32_t)addr : sVu.pc;
    k = native_entry(pc);
    sNativeRuns += k >= 0;
    if (sTimed < 0) {
        sTimed = getenv("TTT_VU1_CALLS") != NULL;
    }
    if (sTimed) {
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        rc = sCheck ? run_checked(pc, k) : run(pc, k);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        sEntryNs[sLastEntry] += (uint64_t)((t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec));
    } else {
        rc = sCheck ? run_checked(pc, k) : run(pc, k);
    }
    if (rc != 0 && sEndless++ == 0) {
        fprintf(stderr, "ttt: vu1: program at 0x%03X did not end (stopped at 0x%03X)\n", addr, sVu.pc);
    }
}

void Gs_Vu1Report(void) {
    unsigned k, n = Vu_Unknown(&sVu);
    printf("ttt: vu1: %u MPG, %u program runs, %llu instructions, %u kicks, %u not implemented", gGsVu1Mpg, sRuns,
           (unsigned long long)sVu.instr, sKicks, n);
    for (k = 0; k < 256 && n != 0; k++) {
        if (sVu.unknown[k >> 7][k & 127] != 0) {
            printf(" %s:0x%02X", k < 128 ? "upper" : "lower", k & 127);
        }
    }
    printf("\n");
    /* (the runs Vu1_RunNative left to the interpreter, vf0 / vi0 out of place, count as the interpreter's) */
    printf("ttt: vu1: %u program runs in C (%s), %u on the interpreter, %u handed over part way\n",
           sNativeRuns - gVu1NativeVf0, sNative == 0 ? "off" : "on", sRuns - (sNativeRuns - gVu1NativeVf0),
           gVu1NativeBail);
    if (sCheck > 0) {
        printf("ttt: vu1 check: %u runs, %u differ\n", sCheckRuns, sCheckBad);
    }
    if (getenv("TTT_VU1_CALLS") != NULL) { /* which programs ran, by the entry the last MSCAL / MSCALF named */
        uint64_t all = 0;
        for (k = 0; k < 0x800; k++) {
            if (sEntry[k] != 0) {
                printf("ttt: vu1: entry 0x%03X: %u runs\n", k, sEntry[k]);
                all += sEntryNs[k];
            }
        }
        /* the time in the programs (host clock, their XGKICKs included), by entry: how much of the GS thread VU1 is */
        printf("ttt: vu1: %llu ms in programs:", (unsigned long long)(all / 1000000));
        for (k = 0; k < 0x800; k++) {
            if (sEntry[k] != 0) {
                printf(" 0x%03X %llu ms", k, (unsigned long long)(sEntryNs[k] / 1000000));
            }
        }
        printf("\n");
    }
}

/* ------------------------------------------------------------------------------------------------ self-test */

static int sFails;
static void expect(int ok, const char *what) {
    if (!ok) {
        printf("ttt: vu1 self-test FAILED: %s\n", what);
        sFails++;
    }
}

static uint32_t *mem(uint32_t qw) { return (uint32_t *)(VU1_DATA + (qw & 0x3FF) * 16); }
static void put(uint32_t qw, uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
    uint32_t v[4] = {x, y, z, w};
    memcpy(mem(qw), v, 16);
}
static int vec(uint32_t qw, uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
    const uint32_t *v = mem(qw);
    if (v[0] == x && v[1] == y && v[2] == z && v[3] == w) {
        return 1;
    }
    printf("ttt: vu1 self-test: memory %u = %08X %08X %08X %08X, expected %08X %08X %08X %08X\n", qw, v[0], v[1], v[2],
           v[3], x, y, z, w);
    return 0;
}

/* The programs below are scripts/vuasm.py output (MPG code + instructions, lower word first); the listing of each is
   in the comment above it. */

/* .mpg 0x0: pairing (the lower half reads registers before the upper half writes them), I, ACC, MR32, OPMULA /
   OPMSUB, FTOI0 / ITOF0
       nop                        | lq.xyzw vf1, 0(vi0)
       nop                        | lq.xyzw vf2, 1(vi0)
       add.xyzw vf1, vf1, vf2     | sq.xyzw vf1, 2(vi0)
       nop                        | sq.xyzw vf1, 3(vi0)
       mulx.xyzw vf3, vf2, vf1x   | loi 0x40000000 [I]
       muli.xyzw vf4, vf3, i      | nop
       mulaw.xyzw acc, vf1, vf0w  | nop
       maddw.xyzw vf5, vf2, vf0w  | nop
       ftoi0.xyzw vf6, vf5        | mr32.xyzw vf7, vf2
       opmula.xyz acc, vf1, vf2   | sq.xyzw vf4, 4(vi0)
       opmsub.xyz vf8, vf2, vf1   | sq.xyzw vf5, 5(vi0)
       itof0.xyzw vf9, vf6        | sq.xyzw vf6, 6(vi0)
       nop                        | sq.xyzw vf7, 7(vi0)
       nop                        | sq.xyzw vf8, 8(vi0)
       nop                        | sq.xyzw vf9, 9(vi0) [E]
       nop                        | nop                                                                              */
static const uint32_t kProgA[] = {
    0x4A100000u, 0x01E10000u, 0x000002FFu, 0x01E20001u, 0x000002FFu, 0x03E00802u, 0x01E20868u, 0x03E00803u,
    0x000002FFu, 0x40000000u, 0x81E110D8u, 0x8000033Cu, 0x01E0191Eu, 0x8000033Cu, 0x01E009BFu, 0x8000033Cu,
    0x01E0114Bu, 0x81E7133Du, 0x01E6297Cu, 0x03E02004u, 0x01C20AFEu, 0x03E02805u, 0x01C1122Eu, 0x03E03006u,
    0x01E9313Cu, 0x03E03807u, 0x000002FFu, 0x03E04008u, 0x000002FFu, 0x03E04809u, 0x400002FFu, 0x8000033Cu,
    0x000002FFu};

/* .mpg 0x40: branches and their delay slots, BAL / JR, the E bit's delay slot, MSCNT continuing after it
   start:  nop | iaddiu vi1, vi0, 0x3          nop | isw.z vi5, 16(vi0) [E]
           nop | iaddiu vi2, vi0, 0x0          nop | iaddiu vi6, vi0, 0x77      ; E delay slot: runs
           nop | iaddiu vi3, vi0, 0x0          nop | isw.x vi6, 17(vi0)         ; MSCNT starts here
   loop:   nop | iaddi vi2, vi2, 2             nop | iaddiu vi6, vi0, 0x55
           nop | isubiu vi1, vi1, 0x1          nop | isw.y vi6, 17(vi0) [E]
           nop | nop                           nop | nop
           nop | ibne vi1, vi0, loop     sub:  nop | iadd vi5, vi4, vi4
           nop | iaddiu vi3, vi3, 0x1          nop | jr vi15
           nop | bal vi15, sub                 nop | nop
           nop | iaddiu vi4, vi0, 0x10
           nop | isw.x vi2, 16(vi0)
           nop | isw.y vi3, 16(vi0)                                                                                */
static const uint32_t kProgB[] = {
    0x4A150040u, 0x10010003u, 0x000002FFu, 0x10020000u, 0x000002FFu, 0x10030000u, 0x000002FFu, 0x800210B2u,
    0x000002FFu, 0x12010801u, 0x000002FFu, 0x8000033Cu, 0x000002FFu, 0x520107FCu, 0x000002FFu, 0x10031801u,
    0x000002FFu, 0x420F0009u, 0x000002FFu, 0x10040010u, 0x000002FFu, 0x0B020010u, 0x000002FFu, 0x0A830010u,
    0x000002FFu, 0x0A450010u, 0x400002FFu, 0x10060077u, 0x000002FFu, 0x0B060011u, 0x000002FFu, 0x10060055u,
    0x000002FFu, 0x0A860011u, 0x400002FFu, 0x8000033Cu, 0x000002FFu, 0x80042170u, 0x000002FFu, 0x48007800u,
    0x000002FFu, 0x8000033Cu, 0x000002FFu};

/* .mpg 0x80: Q latency (DIV, WAITQ), P (ERLENG, EATANxy, WAITP, MFP), the MAC flags' and the clipping flags' delay
       nop                        | lq.xyzw vf1, 20(vi0)
       nop                        | lq.xyzw vf2, 21(vi0)
       nop                        | div q, vf0w, vf0w
       nop                        | waitq
       nop                        | div q, vf1x, vf2w
       mulq.xyzw vf3, vf2, q      | nop                       ; Q not ready: the old Q
       nop                        | waitq
       mulq.xyzw vf4, vf2, q      | erleng.xyz p, vf1
       nop                        | waitp
       nop                        | mfp.xyzw vf5, p
       nop                        | eatanxy.xy p, vf2
       nop                        | mfp.y vf6, p              ; P not ready: the old P
       nop                        | waitp
       nop                        | mfp.x vf6, p
       nop                        | iaddiu vi7, vi0, 0xff
       add.xyzw vf0, vf0, vf0     | fcset 0x0                 ; MAC: x, y, z zero
       sub.xyzw vf0, vf1, vf2     | nop                       ; MAC: z, w negative
       nop                        | nop
       nop                        | nop
       nop                        | fmand vi2, vi7            ; four instructions after the add
       nop                        | fmand vi3, vi7            ; ... after the sub
       clipw.xyz vf1, vf2w        | nop
       clipw.xyz vf2, vf1w        | nop
       nop                        | nop
       nop                        | fcget vi4
       nop                        | fcget vi5
       nop                        | fcget vi6
       nop                        | fcand vi1, 0x100
       nop                        | sq.xyzw vf3, 22(vi0)
       ...                          sq vf4..vf6 to 23..25, isw vi2..vi5 to 26, vi6 / vi1 to 27.x / 27.y [E]      */
static const uint32_t kProgC[] = {
    0x4A270080u, 0x01E10014u, 0x000002FFu, 0x01E20015u, 0x000002FFu, 0x81E003BCu, 0x000002FFu, 0x800003BFu,
    0x000002FFu, 0x81820BBCu, 0x000002FFu, 0x8000033Cu, 0x01E010DCu, 0x800003BFu, 0x000002FFu, 0x81C00F3Fu,
    0x01E0111Cu, 0x800007BFu, 0x000002FFu, 0x81E5067Cu, 0x000002FFu, 0x8180177Cu, 0x000002FFu, 0x8086067Cu,
    0x000002FFu, 0x800007BFu, 0x000002FFu, 0x8106067Cu, 0x000002FFu, 0x100700FFu, 0x000002FFu, 0x22000000u,
    0x01E00028u, 0x8000033Cu, 0x01E2082Cu, 0x8000033Cu, 0x000002FFu, 0x8000033Cu, 0x000002FFu, 0x34023800u,
    0x000002FFu, 0x34033800u, 0x000002FFu, 0x8000033Cu, 0x01C209FFu, 0x8000033Cu, 0x01C111FFu, 0x8000033Cu,
    0x000002FFu, 0x38040000u, 0x000002FFu, 0x38050000u, 0x000002FFu, 0x38060000u, 0x000002FFu, 0x24000100u,
    0x000002FFu, 0x03E01816u, 0x000002FFu, 0x03E02017u, 0x000002FFu, 0x03E02818u, 0x000002FFu, 0x03E03019u,
    0x000002FFu, 0x0B02001Au, 0x000002FFu, 0x0A83001Au, 0x000002FFu, 0x0A44001Au, 0x000002FFu, 0x0A25001Au,
    0x000002FFu, 0x0B06001Bu, 0x000002FFu, 0x0A81001Bu, 0x400002FFu, 0x8000033Cu, 0x000002FFu};

/* .mpg 0xC0: XTOP / XITOP, XGKICK of the batch at TOP
       nop | xtop vi1
       nop | xitop vi2
       nop | isw.x vi1, 28(vi0)
       nop | isw.y vi2, 28(vi0)
       nop | xgkick vi1 [E]
       nop | nop                                                                                                   */
static const uint32_t kProgD[] = {
    0x4A0600C0u, 0x800106BCu, 0x000002FFu, 0x800206BDu, 0x000002FFu, 0x0B01001Cu, 0x000002FFu, 0x0A82001Cu,
    0x000002FFu, 0x80000EFCu, 0x400002FFu, 0x8000033Cu, 0x000002FFu};

/* .mpg 0xD0: LQI / SQD, ILW, MTIR / MFIR, ABS, MAXx / MINIz, IAND / IOR / ISUB, FTOI4 / ITOF4, XGKICK across the
   end of VU memory
       nop                        | iaddiu vi1, vi0, 0x3ff
       nop                        | iaddiu vi3, vi0, 0x28
       nop                        | iaddiu vi4, vi0, 0x32
       nop                        | lqi.xyzw vf1, (vi3++)
       nop                        | sqd.xyzw vf1, (--vi4)
       nop                        | ilw.w vi5, 0(vi4)
       nop                        | mtir vi6, vf1y
       nop                        | mfir.xyzw vf2, vi6
       abs.xyzw vf3, vf2          | iand vi7, vi5, vi6
       maxx.xz vf4, vf1, vf0x     | ior vi8, vi5, vi6
       miniz.xz vf5, vf1, vf0z    | isub vi9, vi5, vi6
       ftoi4.xz vf6, vf1          | sq.xyzw vf3, 50(vi0)
       nop                        | sq.xyzw vf4, 51(vi0)
       itof4.xz vf7, vf6          | sq.xyzw vf5, 52(vi0)
       ...                          sq vf6 / vf7 to 53 / 54; isw vi3, vi4, vi7, vi8 to 55, vi9 / vi5 to 56.x / .y
       nop                        | xgkick vi1 [E]
       nop                        | nop                                                                              */
static const uint32_t kProgE[] = {
    0x4A1800D0u, 0x100103FFu, 0x000002FFu, 0x10030028u, 0x000002FFu, 0x10040032u, 0x000002FFu, 0x81E11B7Cu,
    0x000002FFu, 0x81E40B7Fu, 0x000002FFu, 0x08252000u, 0x000002FFu, 0x80260BFCu, 0x000002FFu, 0x81E233FDu,
    0x000002FFu, 0x800629F4u, 0x01E311FDu, 0x80062A35u, 0x01400910u, 0x80062A71u, 0x01400956u, 0x03E01832u,
    0x0146097Du, 0x03E02033u, 0x000002FFu, 0x03E02834u, 0x0147313Du, 0x03E03035u, 0x000002FFu, 0x03E03836u,
    0x000002FFu, 0x0B030037u, 0x000002FFu, 0x0A840037u, 0x000002FFu, 0x0A470037u, 0x000002FFu, 0x0A280037u,
    0x000002FFu, 0x0B090038u, 0x000002FFu, 0x0A850038u, 0x000002FFu, 0x80000EFCu, 0x400002FFu, 0x8000033Cu,
    0x000002FFu};

static void vif(uint32_t code) { Gs_Vif1(&code, 1); }
static void regs_clear(void) {
    memset(sVf, 0, sizeof sVf);
    memset(sVi, 0, sizeof sVi);
    memset(sAcc, 0, sizeof sAcc);
    sVf[0][3] = 0x3F800000u;
}
static uint32_t label(void) { return (uint32_t)(GS_PRIV(GS_SIGLBLID) >> 32); }

/* A GIF packet at quadword qw: one A+D quadword writing LABEL = id (SIGLBLID.LBLID, all bits). */
static void label_packet(uint32_t qw, uint32_t id) {
    put(qw, 0x00008001u, 0x10000000u, 0xEu, 0); /* NLOOP 1, EOP, PACKED, NREG 1, A+D */
    put((qw + 1) & 0x3FF, id, 0xFFFFFFFFu, 0x62u, 0);
}

/* The programs in C against the interpreters (old-hw-perf T5). The programs' words go to micro memory through VIF1
   MPG, and each program must be recognised (mesh no more after one changed word, again after it is put back). Then
   every entry of every program runs from random states on three units: the reference interpreter (Vu_RunRef: the same
   state by Vu_SameState and the same kicked packets), the predecoded one (Vu_Run: the same bytes, the whole unit) and
   the C program. The states: registers and VU memory of ordinary floats, now and then edge ones (exponent 0 and 255,
   the largest); the x fields of VU memory often small integers with the programs' flag bits and EOP (segments, vertex
   counts, mesh's variants), with vi12 (the count mask) small mostly so that the runs stay short; results in flight in
   the pipeline (Q, P, MAC and clipping queues at any position), settling on or off, vf0 / vi0 out of place (the
   interpreter runs it); and in a quarter of the runs a lowered step-count check, so that the C program hands over to
   the interpreter part way. */
static uint32_t sSeed = 0x2545F491u, sEdge;
static int sMemOnly; /* old-hw-perf T12: the edge values (sEdge) only in VU memory, the registers and pipeline clean */
static uint32_t rnd(void) {
    sSeed ^= sSeed << 13;
    sSeed ^= sSeed >> 17;
    sSeed ^= sSeed << 5;
    return sSeed;
}
/* a float near the game's (about 2^-7 .. 2^4), or with probability 1 / sEdge an edge one */
static uint32_t rfloat(void) {
    uint32_t r = rnd();
    if (sEdge != 0 && rnd() % sEdge == 0) {
        switch (rnd() & 3) {
        case 0: return r | 0x7F800000u;                  /* exponent 255 */
        case 1: return r & 0x807FFFFFu;                  /* exponent 0 */
        case 2: return (r & 0x807FFFFFu) | (254u << 23); /* the largest */
        default: return r & 0x80000000u;                 /* zero */
        }
    }
    return (r & 0x807FFFFFu) | ((120 + rnd() % 12) << 23);
}

typedef struct TestUnit {
    uint32_t vf[32][4] __attribute__((aligned(16)));
    uint32_t acc[4], q;
    uint16_t vi[16];
    uint8_t data[0x4000];
    VuCore c;
} TestUnit;
static TestUnit sTu[3]; /* reference, C, predecoded */
static VuOp sTestOps[0x800];
static void tu_kick0(uint32_t qw) { hash_packet(0, sTu[0].data, qw); }
/* old-hw-perf T12: the host's MXCSR around a program in C (Vu1_RunNative sets its own and puts the host's back, also
   around each XGKICK); inline asm, as this file is not built with SSE on the 32-bit variants */
#define CSR_PROBE 0x9FC0u /* all masked, DAZ, flush to zero, round to nearest: none of the programs' bits but the masks */
static int sCsrProbe;
static uint32_t sCsrKicks, sCsrBad;
static uint32_t csr_get(void) {
    uint32_t v;
    __asm__ volatile("stmxcsr %0" : "=m"(v));
    return v;
}
static void csr_set(uint32_t v) { __asm__ volatile("ldmxcsr %0" : : "m"(v)); }
static void tu_kick1(uint32_t qw) {
    if (sCsrProbe) {
        sCsrKicks++;
        sCsrBad += (csr_get() & ~0x3Fu) != CSR_PROBE; /* the host's mode inside the kick */
    }
    hash_packet(1, sTu[1].data, qw);
}
static void tu_kick2(uint32_t qw) { hash_packet(2, sTu[2].data, qw); }

static void unit_bind(int w) {
    static void (*const kicks[3])(uint32_t) = {tu_kick0, tu_kick1, tu_kick2};
    TestUnit *x = &sTu[w];
    x->c.vf = x->vf;
    x->c.vi = x->vi;
    x->c.acc = x->acc;
    x->c.q = &x->q;
    x->c.micro = VU1_MICRO;
    x->c.data = x->data;
    x->c.microMask = 0x7FF;
    x->c.dataMask = 0x3FF;
    x->c.vu1 = 1;
    x->c.kick = kicks[w];
    x->c.ops = w == 0 ? NULL : sTestOps; /* (one cache: it follows micro memory, shared by both units) */
    x->c.opsInit = w != 0;
}

static void random_state(TestUnit *a) {
    uint32_t k, c, cyc, wide = rnd() % 8 == 0;
    const uint32_t edge = sEdge;

    sEdge = sMemOnly ? 0 : edge;

    for (k = 0; k < 32; k++) {
        for (c = 0; c < 4; c++) {
            a->vf[k][c] = rfloat();
        }
    }
    a->vf[0][0] = a->vf[0][1] = a->vf[0][2] = 0;
    a->vf[0][3] = 0x3F800000u;
    for (c = 0; c < 4; c++) {
        a->acc[c] = rfloat();
    }
    a->q = rfloat();
    for (k = 0; k < 16; k++) {
        a->vi[k] = (uint16_t)rnd();
    }
    a->vi[0] = 0;
    a->vi[12] = (uint16_t)(wide ? 0x7FFF : (2u << (1 + rnd() % 4)) - 1); /* init's count mask, or a small one */
    if (rnd() & 1) {
        a->vi[13] = 0x8000; /* init's ADC bit */
    }
    if (rnd() % 64 == 0) { /* out of place: the interpreter runs it */
        if (rnd() & 1) {
            a->vi[0] = (uint16_t)rnd();
        } else {
            c = rnd() & 3;
            a->vf[0][c] = rfloat();
        }
    }
    sEdge = edge;
    for (k = 0; k < 0x400; k++) {
        for (c = 0; c < 4; c++) {
            uint32_t w = rfloat();
            if (c == 0 && (wide || (rnd() & 1))) { /* a count, flags, EOP (the draws in sequence: the same in every
                                                      build) */
                w = rnd() % 16;
                w |= rnd() & 1 ? 1u << (4 + rnd() % 7) : 0;
                w |= rnd() % 4 ? 0x8000u : 0;
            }
            memcpy(a->data + k * 16 + c * 4, &w, 4);
        }
    }
    sEdge = sMemOnly ? 0 : edge;
    memset(&a->c, 0, sizeof a->c);
    a->c.top = rnd() & 0x3FF;
    a->c.itop = rnd() & 0x3FF;
    a->c.i = sMemOnly ? rfloat() : rnd();
    a->c.p = rnd();
    cyc = (rnd() & 0x0FFFFFFFu) | 0x100;
    a->c.cycle = cyc;
    a->c.qPending = rfloat();
    a->c.qReady = rnd() & 1 ? cyc + 1 + rnd() % 14 : 0;
    a->c.pPending = rfloat();
    a->c.pReady = rnd() & 1 ? cyc + 1 + rnd() % 60 : 0;
    a->c.clip = rnd() & 0xFFFFFF;
    a->c.clipLatest = rnd() & 0xFFFFFF;
    a->c.mac = rnd() & 0xFF;
    for (k = 0; k < 8; k++) { /* old entries */
        a->c.clipQueue[k].cycle = rnd();
        a->c.clipQueue[k].value = rnd() & 0xFFFFFF;
        a->c.macQueue[k].cycle = rnd();
        a->c.macQueue[k].mask = rnd() & 15;
        for (c = 0; c < 4; c++) {
            a->c.macQueue[k].res[c] = rfloat();
        }
    }
    a->c.macNow = a->c.macQueue[rnd() & 7];
    a->c.macLazy = (int)(rnd() & 1);
    a->c.clipHead = (int)(rnd() & 7);
    a->c.clipCount = (int)(rnd() % 4);
    a->c.macHead = (int)(rnd() & 7);
    a->c.macCount = (int)(rnd() % 4);
    for (k = 0; k < (uint32_t)a->c.clipCount; k++) { /* in flight: in order, arriving in the next steps */
        a->c.clipQueue[(a->c.clipHead + (int)k) & 7].cycle = cyc + 1 + k;
    }
    for (k = 0; k < (uint32_t)a->c.macCount; k++) {
        a->c.macQueue[(a->c.macHead + (int)k) & 7].cycle = cyc + 1 + k;
    }
    a->c.settle = rnd() % 8 != 0;
    a->c.pc = rnd() & 0x7FF;
    a->c.instr = rnd();
    sEdge = edge;
}

/* the same bytes: registers, VU memory, I / P and the whole pipeline with the queues' old entries */
static int same_bytes(const TestUnit *a, const TestUnit *b) {
    return memcmp(a->vf, b->vf, sizeof a->vf) == 0 && memcmp(a->vi, b->vi, sizeof a->vi) == 0 &&
           memcmp(a->acc, b->acc, sizeof a->acc) == 0 && a->q == b->q && memcmp(a->data, b->data, 0x4000) == 0 &&
           a->c.i == b->c.i && a->c.p == b->c.p &&
           memcmp(&a->c.cycle, &b->c.cycle, offsetof(VuCore, ops) - offsetof(VuCore, cycle)) == 0;
}

/* what differs between two units' bytes (the first differences), for the report of a failed trial */
static void bytes_diff(const TestUnit *a, const TestUnit *b) {
    const uint32_t *x = &a->c.cycle, *y = &b->c.cycle;
    int j, n = 0;

    for (j = 0; j < 32 * 4; j++) {
        if (a->vf[j >> 2][j & 3] != b->vf[j >> 2][j & 3] && n++ < 6) {
            printf("  vf%d.%c %08X / %08X\n", j >> 2, "xyzw"[j & 3], a->vf[j >> 2][j & 3], b->vf[j >> 2][j & 3]);
        }
    }
    for (j = 0; j < 16; j++) {
        if (a->vi[j] != b->vi[j] && n++ < 8) {
            printf("  vi%d %04X / %04X\n", j, a->vi[j], b->vi[j]);
        }
    }
    for (j = 0; j < 0x1000; j++) {
        uint32_t u, v;
        memcpy(&u, a->data + j * 4, 4);
        memcpy(&v, b->data + j * 4, 4);
        if (u != v && n++ < 10) {
            printf("  memory %03X.%c %08X / %08X\n", j >> 2, "xyzw"[j & 3], u, v);
        }
    }
    if (memcmp(a->acc, b->acc, 16) != 0 || a->q != b->q || a->c.i != b->c.i || a->c.p != b->c.p) {
        printf("  acc / q / i / p differ\n");
    }
    for (j = 0; j < (int)((offsetof(VuCore, ops) - offsetof(VuCore, cycle)) / 4); j++) {
        if (x[j] != y[j] && n++ < 14) {
            printf("  pipeline word %d %08X / %08X\n", j, x[j], y[j]);
        }
    }
}

/* MPG of n instructions at slot from (lower, upper) words, through VIF1 */
static void mpg_words(uint32_t slot, const uint32_t *w, uint32_t n) {
    static uint32_t buf[1 + 512];
    while (n != 0) {
        uint32_t m = n > 256 ? 256 : n;
        buf[0] = 0x4A000000u | (m & 0xFF) << 16 | slot;
        memcpy(&buf[1], w, m * 8);
        Gs_Vif1(buf, 1 + m * 2);
        slot += m;
        w += m * 2;
        n -= m;
    }
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* One trial from sTu[0]'s state at entry k: the reference, the program in C (under the host MXCSR CSR_PROBE when
   sCsrProbe) and the predecoded interpreter; 1 when they differ (reported for the first three of *bad). */
static int native_trial(int k, uint32_t i, uint32_t *bad) {
    const uint32_t pc = gVu1NativeEntry[k].pc;
    uint32_t host = 0;
    int r0, r1, r2, sb, ss;

    sTu[1] = sTu[0];
    sTu[2] = sTu[0];
    unit_bind(0);
    unit_bind(1);
    unit_bind(2);
    sHash[0] = sHash[1] = sHash[2] = 0;
    r0 = Vu_RunRef(&sTu[0].c, pc);
    if (sCsrProbe) {
        host = csr_get();
        csr_set(CSR_PROBE);
    }
    r1 = Vu1_RunNative(&sTu[1].c, k);
    if (sCsrProbe) {
        sCsrBad += (csr_get() & ~0x3Fu) != CSR_PROBE; /* put back after the program */
        csr_set(host);
    }
    r2 = Vu_Run(&sTu[2].c, pc);
    sb = same_bytes(&sTu[1], &sTu[2]); /* (first: Vu_SameState works the MAC flags out) */
    if (!sb && *bad < 3) {
        bytes_diff(&sTu[1], &sTu[2]);
    }
    ss = Vu_SameState(&sTu[0].c, &sTu[1].c);
    if (r0 != r1 || r1 != r2 || sHash[0] != sHash[1] || sHash[1] != sHash[2] || !ss || !sb) {
        if ((*bad)++ < 3) {
            printf("ttt: vu1 native: entry 0x%03X (%s), trial %u differs: rc %d / %d / %d, packets %s, "
                   "reference state %s, predecoded bytes %s\n", pc, gVu1NativeProg[gVu1NativeEntry[k].prog].name, i,
                   r0, r1, r2, sHash[0] == sHash[1] && sHash[1] == sHash[2] ? "same" : "differ", ss ? "same" : "differs",
                   sb ? "same" : "differ");
        }
        return 1;
    }
    return 0;
}

/* The game's VU1 boot packet (D_004F7A00, the DMA chain Gfx_Init sends once: every program's MPG, the double buffer,
   two constants, MSCAL of init) through VIF1 from the game data in EE RAM, as the game sends it; -1 when it is not
   there (no game data: EE RAM stays zero under TTT_SELFTEST). The program holds no word of the game's programs. */
static int boot_packet(void) {
    const uint32_t *p = (const uint32_t *)Port_DmaPtr(0x4F7A00u);
    int n;

    for (n = 0; n < 16; n++) {
        uint32_t qwc = p[0] & 0xFFFF, id = (p[0] >> 28) & 7;
        if ((id != 1 && id != 7) || qwc > 0x400 || (n == 0 && (id != 1 || qwc != 1))) {
            return -1;
        }
        Gs_Vif1(&p[2], 2);
        Gs_Vif1(&p[4], qwc * 4);
        if (id == 7) {
            return 0;
        }
        p += 4 + qwc * 4;
    }
    return -1;
}

static int native_selftest(void) {
    const uint32_t cap = gVu1NativeCap, bail0 = gVu1NativeBail, vf00 = gVu1NativeVf0;
    uint32_t runs = 0, bad = 0, seen[8] = {0}, word[2], t[2] = {0, 0}, steps = 0;
    uint32_t memRuns = 0, memBail = 0, memBad = 0, qRuns = 0, qBad = 0;
    int k, i, progs = 0, entries = 0, fails = 0, mesh = -1, me, moved;

    Gs_Vif1Reset();
    Gs_Vu1Reset();
    memset(VU1_MICRO, 0, 0x4000);
    if (boot_packet() != 0) {
        printf("ttt: vu1 native: self-test skipped: no game data (the programs' words come from the game's boot "
               "packet in it: TTT_DISC or TTT_DATA)\n");
        return 0;
    }
    for (k = 0; k < gVu1NativeProgs; k++) {
        mesh = strcmp(gVu1NativeProg[k].name, "mesh") == 0 ? k : mesh;
        if (micro_hash(gVu1NativeProg[k].slot, gVu1NativeProg[k].len) != gVu1NativeProg[k].hash) {
            printf("ttt: vu1 native: the boot packet's %s (slot 0x%03X) is not what vu1_native_inl.h was made from\n",
                   gVu1NativeProg[k].name, gVu1NativeProg[k].slot);
            fails++;
        }
    }
    sNative = 1;
    for (k = 0; k < gVu1NativeEntries; k++) {
        int g = gVu1NativeEntry[k].prog;
        if (native_entry(gVu1NativeEntry[k].pc) == k) {
            entries++;
            if (g < 256 && !(seen[g >> 5] >> (g & 31) & 1)) {
                seen[g >> 5] |= 1u << (g & 31);
                progs++;
            }
        }
    }
    if (mesh < 0) {
        printf("ttt: vu1 native: no mesh program in vu1_native_inl.h\n");
        return 1;
    }
    /* one changed word in mesh's second MPG block (slot 0x100): mesh is not recognised, the others are; then back */
    memcpy(word, VU1_MICRO + (gVu1NativeProg[mesh].slot + 0xB0) * 8, 8);
    word[0] ^= 1;
    mpg_words(gVu1NativeProg[mesh].slot + 0xB0, word, 1);
    moved = native_entry(gVu1NativeProg[mesh].slot) < 0 && native_entry(0x004) >= 0;
    word[0] ^= 1;
    mpg_words(gVu1NativeProg[mesh].slot + 0xB0, word, 1);
    if (!moved || native_entry(gVu1NativeProg[mesh].slot) < 0) {
        printf("ttt: vu1 native: mesh recognised after one changed word, or not after it was put back\n");
        fails++;
    }
    /* mesh's entry instruction changed behind the VIF (as the EE's own writes do: no counter moves, the hashes stay):
       the spot check refuses it, and takes it again once put back */
    VU1_MICRO[gVu1NativeProg[mesh].slot * 8 + 4] ^= 0x80;
    moved = native_entry(gVu1NativeProg[mesh].slot) < 0;
    VU1_MICRO[gVu1NativeProg[mesh].slot * 8 + 4] ^= 0x80;
    if (!moved || native_entry(gVu1NativeProg[mesh].slot) < 0) {
        printf("ttt: vu1 native: mesh's entry recognised with a changed instruction there, or not once put back\n");
        fails++;
    }
    for (k = 0; k < gVu1NativeEntries; k++) {
        for (i = 0; i < 700; i++) {
            sEdge = i % 4 == 0 ? 8 + rnd() % 200 : 0;
            random_state(&sTu[0]);
            gVu1NativeCap = i % 4 == 1 ? rnd() % 400 : cap;
            native_trial(k, i, &bad);
            runs++;
        }
    }
    gVu1NativeCap = cap;
    /* old-hw-perf T12: (1) exponent-255 / denormal / -0 values in VU memory only, the registers clean, so that the
       programs in C meet them in their loads and hand over part way (N1_CHECK), not at the entry; (2) Q on its way
       with exponent 255 (qPending 0x7F800001, arriving 1-14 steps in), the registers clean (the entry's N1_QBAD);
       (3) under both, the host's MXCSR CSR_PROBE: unchanged after the program, and the host's inside each XGKICK */
    sMemOnly = 1;
    sCsrProbe = 1;
    for (k = 0; k < gVu1NativeEntries; k++) {
        for (i = 0; i < 700; i++) {
            const uint32_t b0 = gVu1NativeBail;
            sEdge = 2 + rnd() % 30;
            random_state(&sTu[0]);
            memBad += native_trial(k, i, &bad);
            memBail += gVu1NativeBail != b0;
            memRuns++;
        }
        for (i = 1; i <= 14; i++) {
            sEdge = 0;
            random_state(&sTu[0]);
            sTu[0].c.qPending = 0x7F800001u;
            sTu[0].c.qReady = sTu[0].c.cycle + i;
            qBad += native_trial(k, 1000 + i, &bad);
            qRuns++;
        }
    }
    sMemOnly = 0;
    sCsrProbe = 0;
    printf("ttt: vu1 native: %u runs with edge values in VU memory only (%u handed over part way, %u differ), %u with "
           "Q on its way at exponent 255 (%u differ), host MXCSR %u kicks, %u wrong\n", memRuns, memBail, memBad, qRuns,
           qBad, sCsrKicks, sCsrBad);
    if (memBail == 0 || sCsrKicks == 0 || sCsrBad != 0) {
        fails++;
    }
    if (progs != gVu1NativeProgs || entries != gVu1NativeEntries || gVu1NativeBail == bail0 || gVu1NativeVf0 == vf00) {
        fails++;
    }
    printf("ttt: vu1 native: %d programs (%d entries) recognised; %u random runs, %u handed over to the interpreter, "
           "%u on it (vf0 / vi0), %u differ\n", progs, entries, runs, gVu1NativeBail - bail0, gVu1NativeVf0 - vf00,
           bad);
    /* CPU time per run of mesh, predecoded interpreter / C, from one state without edge operands (informative) */
    sEdge = 0;
    do {
        random_state(&sTu[1]);
    } while (sTu[1].vi[0] != 0 || sTu[1].vf[0][3] != 0x3F800000u || sTu[1].vf[0][0] != 0 || sTu[1].vf[0][1] != 0 ||
             sTu[1].vf[0][2] != 0);
    sTu[2] = sTu[1];
    unit_bind(1);
    unit_bind(2);
    sTu[1].c.kick = sTu[2].c.kick = NULL;
    for (me = 0; gVu1NativeEntry[me].pc != gVu1NativeProg[mesh].slot; me++) {
    }
    for (i = 0; i < 2; i++) {
        uint64_t t0 = now_ns(), n0 = sTu[2 - i].c.instr;
        for (k = 0; k < 2000; k++) {
            if (i == 0) {
                Vu_Run(&sTu[2].c, gVu1NativeProg[mesh].slot);
            } else {
                Vu1_RunNative(&sTu[1].c, me);
            }
        }
        t[i] = (uint32_t)((now_ns() - t0) / 2000);
        steps = (uint32_t)((sTu[2 - i].c.instr - n0) / 2000);
    }
    printf("ttt: vu1 native: mesh ns per run interpreter / C: %u / %u (%u instructions per run)\n", t[0], t[1], steps);
    sNative = -1;
    return fails + (int)bad;
}

int Port_Vu1SelfTest(void) {
    uint32_t s[16];

    sFails = 0;
    Gs_Vif1Reset();
    Gs_Vu1Reset();
    memset(VU1_DATA, 0, 0x4000);
    memset(VU1_MICRO, 0, 0x4000);
    Gs_Vif1(kProgA, sizeof kProgA / 4);
    Gs_Vif1(kProgB, sizeof kProgB / 4);
    Gs_Vif1(kProgC, sizeof kProgC / 4);
    Gs_Vif1(kProgD, sizeof kProgD / 4);
    Gs_Vif1(kProgE, sizeof kProgE / 4);

    /* A */
    put(0, 0x3F800000u, 0x40000000u, 0x40400000u, 0x40800000u); /* 1 2 3 4 */
    put(1, 0x40A00000u, 0x40C00000u, 0x40E00000u, 0x41000000u); /* 5 6 7 8 */
    vif(0x14000000u);                                            /* MSCAL 0x0 */
    expect(vec(2, 0x3F800000u, 0x40000000u, 0x40400000u, 0x40800000u), "pairing: SQ reads vf1 before ADD writes it");
    expect(vec(3, 0x40C00000u, 0x41000000u, 0x41200000u, 0x41400000u), "ADD");
    expect(vec(4, 0x42700000u, 0x42900000u, 0x42A80000u, 0x42C00000u), "MULx, LOI / MULi");
    expect(vec(5, 0x41300000u, 0x41600000u, 0x41880000u, 0x41A00000u), "MULAw / MADDw");
    expect(vec(6, 11, 14, 17, 20), "FTOI0");
    expect(vec(7, 0x40C00000u, 0x40E00000u, 0x41000000u, 0x40A00000u), "MR32");
    expect(vec(8, 0xC0800000u, 0x41000000u, 0xC0800000u, 0), "OPMULA / OPMSUB (cross product)");
    expect(vec(9, 0x41300000u, 0x41600000u, 0x41880000u, 0x41A00000u), "ITOF0");

    /* B */
    vif(0x14000040u); /* MSCAL 0x40 */
    expect(vec(16, 6, 3, 0x20, 0), "IBNE loop with its delay slot, BAL / JR");
    expect(vec(17, 0, 0, 0, 0), "the program stops after the E bit's delay slot");
    vif(0x17000000u); /* MSCNT */
    expect(vec(17, 0x77, 0x55, 0, 0), "E bit delay slot ran; MSCNT continues after it");

    /* C */
    regs_clear();
    put(20, 0x40400000u, 0x40800000u, 0, 0x3F800000u); /* 3 4 0 1 */
    put(21, 0x3F800000u, 0x3F800000u, 0x3F800000u, 0x40000000u); /* 1 1 1 2 */
    vif(0x14000080u);
    expect(vec(22, 0x3F800000u, 0x3F800000u, 0x3F800000u, 0x40000000u), "Q latency: MULq right after DIV");
    expect(vec(23, 0x3FC00000u, 0x3FC00000u, 0x3FC00000u, 0x40400000u), "DIV / WAITQ / MULq");
    expect(vec(24, 0x3E4CCCCCu, 0x3E4CCCCCu, 0x3E4CCCCCu, 0x3E4CCCCCu), "ERLENG / WAITP / MFP");
    expect(vec(25, 0x3F490FDBu, 0x3E4CCCCCu, 0, 0), "EATANxy; P latency");
    expect(vec(26, 0x0E, 0x30, 0, 0x05), "MAC flag delay (FMAND), clipping flag delay (FCGET)");
    expect(vec(27, 0x140, 1, 0, 0), "CLIP history, FCAND");

    /* D: TOP / ITOP through the VIF's double buffer, XGKICK */
    s[0] = 0x01000101u; /* STCYCL 1, 1 */
    s[1] = 0x03000100u; /* BASE 0x100 */
    s[2] = 0x02000080u; /* OFFSET 0x80 */
    s[3] = 0x0400002Au; /* ITOP 0x2A */
    s[4] = 0x6C028000u; /* UNPACK V4-32, 2 quadwords at TOPS + 0 */
    s[5] = 0x00008001u; s[6] = 0x10000000u; s[7] = 0xEu; s[8] = 0;
    s[9] = 0x12345678u; s[10] = 0xFFFFFFFFu; s[11] = 0x62u; s[12] = 0;
    s[13] = 0x140000C0u; /* MSCAL 0xC0 */
    Gs_Vif1(s, 14);
    expect(vec(28, 0x100, 0x2A, 0, 0), "XTOP / XITOP");
    expect(label() == 0x12345678u, "XGKICK of the batch at TOP (LABEL)");
    s[4] = 0x6C028000u;
    s[9] = 0x9ABCDEF0u;
    Gs_Vif1(&s[4], 10);
    expect(vec(28, 0x180, 0x2A, 0, 0), "XTOP after the double buffer swapped");
    expect(label() == 0x9ABCDEF0u, "XGKICK of the second batch");

    /* E */
    regs_clear();
    put(40, 0x40200000u, 0x00018005u, 0xBFC00000u, 0x00000F0Fu); /* 2.5, (int), -1.5, (int) */
    label_packet(0x3FF, 0xCAFEBABEu);
    vif(0x140000D0u);
    expect(vec(49, 0x40200000u, 0x00018005u, 0xBFC00000u, 0x00000F0Fu), "LQI / SQD");
    expect(vec(50, 0x7FFF8005u, 0x7FFF8005u, 0x7FFF8005u, 0x7FFF8005u), "MTIR / MFIR (sign-extended) / ABS");
    expect(vec(51, 0x40200000u, 0, 0, 0), "MAXx");
    expect(vec(52, 0, 0, 0xBFC00000u, 0), "MINIz");
    expect(vec(53, 0x28, 0, 0xFFFFFFE8u, 0), "FTOI4");
    expect(vec(54, 0x40200000u, 0, 0xBFC00000u, 0), "ITOF4");
    expect(vec(55, 41, 49, 5, 0x8F0F), "LQI / SQD address steps, IAND, IOR");
    expect(vec(56, 0x8F0A, 0x0F0F, 0, 0), "ISUB, ILW");
    expect(label() == 0xCAFEBABEu, "XGKICK across the end of VU memory");
    expect(Vu_Unknown(&sVu) == 0, "no instruction left unimplemented");

    Gs_Vif1Reset();
    Gs_Vu1Reset();
    memset(VU1_DATA, 0, 0x4000);
    memset(VU1_MICRO, 0, 0x4000);
    sFails += Vu_FastSelfTest();
    sFails += native_selftest();
    Gs_Vif1Reset();
    Gs_Vu1Reset();
    memset(VU1_DATA, 0, 0x4000);
    memset(VU1_MICRO, 0, 0x4000);
    return sFails;
}

/* VU1's registers and pipeline (the unit's pointers name this file's variables and VU memory: the same in every process
   of the build). Not the predecoded program (ops, opsInit): each slot is checked against micro memory when it runs. */
__attribute__((constructor(101))) static void vu1_state(void) {
    Port_StateAdd("vu1.vf", sVf, sizeof sVf, PS_GSSIDE);
    Port_StateAdd("vu1.vi", sVi, sizeof sVi, PS_GSSIDE);
    Port_StateAdd("vu1.acc", sAcc, sizeof sAcc, PS_GSSIDE);
    Port_StateAdd("vu1.q", &sQ, sizeof sQ, PS_GSSIDE);
    Port_StateAdd("vu1.core", &sVu, (uint32_t)offsetof(VuCore, ops), PS_GSSIDE);
    Port_StateHooks(NULL, NULL, Gs_Vu1MicroWritten); /* (a load may bring other micro memory: vu1.mem) */
}

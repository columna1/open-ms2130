/* SPDX-License-Identifier: MIT */
/*
 * Genlock: keeps the output VSYNC in phase with the input. With it: the search for the first copy of
 * 30 fps games (par_*), the two-speed read (rd_*) and the switch of the latency setting
 */
#include "video.h"
#include "handover.h"
#include "video_int.h"
#include "hw.h"
#include "ms2130_regs.h"
#include "dwc3.h"
#include "hdmirx.h"
#include "uvc.h"
#include "usb_hid.h"

static void video_big_calc(void);
static void video_low_apply(uint8_t enabled);
static void gl_input_moved(void);

/* Over 1080p at a part of the input's rate, or without genlock timing: the latency setting changes the read clock */
#define GL_BIG  (vid_dbg_frc_big && !match_gl)

static __xdata uint8_t gl_cnt;           /* output frames; the genlock redoes its slow math at 0, 64, ... */
#define LOW_WAITS 0x80u
#define LOW_STEP  0x02u                      /* added per output frame that it waits, ... */
#define LOW_LIMIT 0x20u                      /* ... until this bit is set, after 16 */
/* Longest time after the input VSYNC: 0.16 ms. At 120 Hz the picture starts after 0.28 ms, and the VSYNC may have been
 * seen late */
#define LOW_SPAN  80u
static __xdata uint8_t low_next;          /* LOW_WAITS | setting that waits for video_low_apply() */
__bit low_retime;  /* the latency setting changed the timing of a running <= 1080p stream */

/*
 * Genlock, one for all modes. The output runs at exactly the input rate or a fraction of it
 * (video_compute_matched_timing), but in the phase it happened to start in, so a frame waited in the SDRAM for up to
 * one input period, and with one buffer the tear could stand anywhere. This keeps the output VSYNC just behind the
 * input's:
 *   - input event: an AVI InfoFrame arrives (0xEF80 bit 18), once per input frame at VSYNC
 *     (checked with an Xbox Series S: 600 in 600 frames). Without one for GL_AVI_MAX periods (DVI):
 *     0xE160..0xE161 (input period in 24 MHz ticks, rewritten at every input VSYNC) changes
 *     value. That marks a VSYNC too, but only when the period moves by a tick (every 1..3
 *     frames with a Pi 5, 8..17 times a second with the Xbox);
 *   - output event: 0xF620 bit 0 (timing latch) clears at the output VSYNC; it is re-armed
 *     at every event. (0xF1AC, the MS2131 patches' output event, is USB-side: it moves
 *     once per USB frame, not at the output VSYNC. Timed over HID it
 *     looked 24..54 ms apart, but HID polling itself delays frames here, see below.)
 *   - time: DSTS.SOFFN, 125 us USB microframes, kept as 1/64 uframe (1.95 us) units.
 * Per output VSYNC, the time since the last input event modulo the input period is compared with a target
 * (gl_setup). vtot is written with the re-arm right after VSYNC (a vtot below the current line count would run the
 * counter to 65535: ~1.5 s frozen frame): changed by half of the error, or by all of it after a start.
 *
 * What a wrong phase does depends on the buffers:
 *   - two (tearfree up to 1080p): nothing, it is only latency;
 *   - one, and the read is as fast as the write (up to 1080p, and 2560x1440 at 60 fps): whole from the start of
 *     the write to one input period later;
 *   - one, every n-th input frame, and a read longer than an input period (2560x1440 at 30 fps): the frames in between
 *     are kept out of the buffer, so it is whole from the start of the write to ~14 ms later (rd_hold).
 * So with one buffer only an output that is early needs a jump: a longer frame. Input events older than 32 periods
 * are not used (nominal vtot until the next one).
 */
__xdata uint8_t  gl_dbg_on = 1u;          /* 0 = off: the output free-runs at nominal vtot */
__xdata uint8_t  gl_dbg_max = 16u;        /* most lines a frame gets longer in one proportional step */
__xdata uint8_t  gl_dbg_settle = 2u;      /* frames without corrections after a jump */
__xdata uint8_t  gl_dbg_jumps;       /* one-frame corrections (wrap-around) */
__xdata uint8_t  gl_dbg_state;       /* 0 off, 1 waiting for an input event, 2 locked */
__xdata int16_t  gl_dbg_err;          /* last phase error, 1/64 uframe (+ = output late) */
__xdata int8_t   gl_dbg_corr;         /* last vtot correction (lines, + = shorter frame) */
__xdata uint8_t  gl_dbg_in_ev;       /* input events (wrap-around) */
__xdata uint8_t  gl_dbg_out_ev;      /* output events (wrap-around) */
__xdata uint8_t  gl_dbg_log_i;       /* next slot of gl_dbg_log */
__xdata int8_t   gl_dbg_log[32];          /* phase errors, 1/8 uframe (15.6 us) units, clamped */
__xdata uint8_t  gl_dbg_late = 2u;        /* events after a longer pass gap (uframes) don't correct */
__xdata uint8_t  gl_dbg_late_in;     /* input events seen late (wrap-around) */
__xdata uint8_t  gl_dbg_late_out;    /* output events seen late (wrap-around) */
__xdata uint8_t  gl_dbg_gap_max;     /* longest pass gap while the genlock ran (uframes, write 0) */
/* 0xF620 was armed since the watchdog did it (genlock, new timing or scaler values): a set bit at the next
 * watchdog check is then that arm waiting for VSYNC, not a stall (it reset the bridge: short frame, phase jump) */
__bit gl_latched;
/*
 * Times are 16 bits, 1/64 uframe (1.95 us), so they wrap after 128 ms: every difference below is between
 * two moments of one or two frames (an input period is at most 50 ms, see hdmirx_read_frame_ticks), and
 * after a main loop pass over GL_GAP_MAX the genlock starts again. PASSED(t): is it time t yet?
 */
static __data uint16_t gl_now;           /* DSTS.SOFFN of this pass */
#define PASSED(t)    ((int16_t)(gl_now - (t)) >= 0)
#define MS(n)        ((uint16_t)((n) << 9))
#define GL_GAP_MAX   511u                /* uframes: 64 ms */
static __xdata uint16_t gl_uf;            /* the same in uframes: its low 13 bits, 1 s */
static __xdata uint16_t gl_t_in;          /* the last input VSYNC: an event, or a whole number of periods later */
static __xdata uint8_t  gl_age;           /* periods since that event ... */
static __xdata uint8_t  gl_no_avi;        /* ... and since the last AVI InfoFrame */
#define GL_AGE_MAX   32u                 /* older events aren't used */
#define GL_AVI_MAX   6u                  /* 100 ms at 60 Hz without one: 0xE160 counts */
static __xdata uint16_t gl_p;             /* input period */
static __data int16_t  gl_e;             /* phase or phase error */
static __xdata uint16_t gl_line;          /* output line time, 1/64 uframe */
static __xdata uint16_t gl_line4;         /* four of them: gl_line alone is up to 17 % short (5.87 -> 5 with htot 2750) */
static __xdata uint16_t gl_raw;           /* input pixel clock, hdmirx_get_pixclk_raw() */
static __xdata uint8_t  gl_e0, gl_e1, gl_settle;
static __bit gl_due;  /* gl_setup() has to run */
static __bit gl_first;  /* correct the whole error in this frame, however long it gets: a start, or too early */
static __bit gl_catch;  /* the same for a late output (a probe): never by waiting for the next input frame */

static void gl_time(void) {
    gl_uf = (uint16_t)dwc3_reg_read(DWC3_DSTS) >> 3;
    gl_now = gl_uf << 6;
}

/* 1 = an AVI InfoFrame arrived since the last call */
uint8_t gl_avi_event(void) {
    (void)XREG(HDMI_PDEC_ISTS);              /* byte 0 latches the word */
    if (!(XREG(HDMI_PDEC_ISTS + 2u) & 0x04u)) return 0u;
    XREG(HDMI_PDEC_ICLR) = 0u;
    XREG(HDMI_PDEC_ICLR + 1u) = 0u;
    XREG(HDMI_PDEC_ICLR + 2u) = 0x04u;
    XREG(HDMI_PDEC_ICLR + 3u) = 0u;          /* the last byte writes the word */
    hdmi_avi_seen = 1u;                      /* for the link watchdog in hdmirx.c */
    return 1u;
}

static void gl_arm(uint16_t vtot) {
    XREG16(REG_TG_VTOT) = vtot;
    XREG(REG_TG_LATCH_ADDR) = 0x01;
    gl_latched = 1u;
}

/*
 * First copy of a 30 fps game. A console sends a 30 fps game at 60 Hz, every picture twice
 * (A A B B), and the 60 -> 30 fps mode takes every second input frame. The genlock above
 * works modulo one input period, so which copy it took was random per stream start; with the
 * second one every frame is 16.7 ms older than it has to be.
 *
 * Nothing on the input side depends on the picture (all registers 0xD000..0xFFFF compared
 * between still pictures), but the output passes through the USB SRAM, and the last ~6 lines of each
 * frame stay there until the next one overwrites them, ~0.6 ms after the output VSYNC. What
 * they show depends on when they are read: normally they belong to input frame N, but read as late as
 * the end of the output period the input has already overwritten them with N + 1 (PROBE). So:
 *   - probe: the last part of one output frame is read at half or a third of the pixel clock, so that
 *     it ends PAR_LATE after its period. Works at any read clock. The next frame starts late by that much
 *     and the genlock catches up in its blanking;
 *   - compare a line at the bottom (par_place): PROBE (frame N + 1) with the next frame (N + 2), which are
 *     consecutive input frames. Equal although the picture moves (previous frame against next
 *     frame, N - 2 and N + 2) = N + 1 and N + 2 are a pair, so we take second copies;
 *   - after par_need of those in a row (film, A A A B B, gives at most three), slide the read one input period earlier, all
 *     the blanking per frame (~14 frames at 2560x1440, one up to 1080p). The frame being overtaken is the same picture, so
 *     this shows no tear and loses no frame (one longer frame would drop a game frame).
 * On the first copy N + 1 is the same picture as N, so probing can't be seen. With 60 fps
 * content the bottom ~70 lines of a probe frame are one input frame newer.
 * Only YUY2 (a JPEG's last bytes can't be compared like this), only n = 2, and only with the
 * low-latency setting: tear-free lets the FRC drop the frames a probe has to see.
 *
 * It works the same at every output size. What depends on the mode is worked out by par_place() (where the line is)
 * and par_setup() (the times). gl_on_output() marks the frames and adds par_step() to its correction,
 * video_genlock_poll() calls the rest.
 */
#define PAR_N      64u                        /* samples: luma every 40 px of one line. Also a literal in par_sample() */
#define PAR_DATA   ((uint16_t)UVC_MAX_PAYLOAD_SIZE - UVC_HDR_LEN)   /* bytes of a frame in one payload */
#define PAR_NONE   0u                         /* phase unknown or not sampled */
#define PAR_BASE   1u
#define PAR_PROBE  2u
__xdata uint8_t  par_dbg_on = 1u;             /* 0 = keep whichever copy the lock-in found (HID_CFG_FIRST_COPY) */
__xdata uint8_t  par_dbg_need = 5u;           /* second-copy results in a row before a slide, if it may be film */
/*
 * Film shows every 5th output frame twice (24 fps; 25 fps: every 6th), and search frames can't hide all of
 * those repeats: at most 7 (9) compared frames in a row move. After PAR_QUIET of them it is a game, and fewer
 * results are enough: PAR_NEED_GAME, or one after a picture that was held too long (a game that missed a refresh: it
 * is back on the first copy 4 frames later. With 4 results that took 16..24 frames, 0.7 s with every hitch).
 * That goes for the next PAR_TRUST repeats, because hitches come in groups. If film follows, it ends there
 */
#define PAR_QUIET       10u
#define PAR_NEED_GAME   2u
#define PAR_TRUST       3u
/*
 * When to probe. A probe frame is late, and unless we are on the first copy its bottom lines are
 * newer than the rest, so it only pays if the copy can have changed:
 *   - soon (par_dbg_fast frames after the last one): after a start, a slide, a second-copy result or
 *     a genlock jump, and if an output frame repeats the one before although the picture was moving.
 *     On the first copies that means a picture was held for 3 refreshes instead of 2, and from then
 *     on we take second copies. It costs nothing to see: every frame's last line is sampled anyway.
 *     Film repeats all the time, so after a hint that led to nothing the next has to wait, up to 8 s;
 *   - else after par_dbg_ival frames, doubled with every result that is no second copy, up to par_cap. A
 *     picture held for one refresh gives no hint. If that is how a second copy was found, par_cap
 *     is halved, and doubled again after PAR_CAP_OK results;
 *   - never while the picture stands still: that can't give a result.
 * Not a multiple of 5 frames apart: film repeats every 5 output frames, so every probe would see the
 * same place of the A A A B B cycle.
 */
__xdata uint8_t  par_dbg_fast = 4u;           /* at least 4 (probe, return, settle) */
__xdata uint8_t  par_dbg_max = 128u;          /* most frames between probes: 16, 32, 64 or 128 */
#define PAR_IVAL_MIN    16u
#define PAR_CAP_OK      16u
#define PAR_HOLD_MIN    16u                   /* frames until the next hint counts, doubled up to ... */
#define PAR_HOLD_MAX    240u
__xdata uint16_t par_dbg_min = 96u;           /* least SAD that counts as motion */
/* A source may change a repeated picture by single levels (temporal dithering): +-1 on half of the pixels is a SAD
 * of ~31. That much more is still the same picture if the motion is at least PAR_CLEAR, where 60 fps content differs
 * by more. With less motion it can't be told */
#define PAR_NOISE       40u
#define PAR_CLEAR       320u
__xdata uint16_t par_dbg_adj;            /* last SAD, N + 1 against N + 2 */
__xdata uint16_t par_dbg_mot;            /* last SAD, N - 2 against N + 2 */
__xdata uint8_t  par_dbg_wrong;          /* second-copy results in a row */
__xdata uint8_t  par_dbg_probes;         /* probes started (wrap-around) */
__xdata uint8_t  par_dbg_second;         /* results: second copy (wrap-around) */
__xdata uint8_t  par_dbg_other;          /* results: first copy or 60 fps content */
__xdata uint8_t  par_dbg_still;          /* results: too little motion in the line */
__xdata uint8_t  par_dbg_slides;         /* slides to the first copy (wrap-around) */
__xdata uint8_t  par_dbg_missed;         /* frames whose end was seen too late to read the line */
__xdata uint8_t  par_dbg_ok;             /* 1 = the input timing allows probing */
static __xdata uint8_t  par_buf[3][PAR_N];
static __xdata uint8_t  par_cls[3];           /* PAR_* of the frame in each slot */
static __xdata uint8_t  par_i;                /* slot of the frame being output */
static __xdata uint8_t  par_cmp = PAR_N;      /* next sample to compare; PAR_N = idle */
#define PAR_LATE     307u                     /* 0.6 ms, 1/64 uframe */
static __xdata uint8_t  par_div;              /* 0xF006 of a probe after that line */
static __xdata uint16_t par_sw;               /* line at which a probe slows down */
static __xdata uint16_t par_t;                /* that time after the output VSYNC, 1/64 uframe */
static __xdata uint8_t  par_due;              /* the last line of this frame: 1 = to be read, 2 = when 0xF1AC changes */
static __xdata uint8_t  par_frm;              /* 0xF1AC before that */
static __xdata uint8_t  par_gap;              /* output frames since the last probe started */
__xdata uint8_t  par_dbg_hints;          /* repeated frames that led to a probe (wrap-around) */
__xdata uint8_t  par_dbg_ival;           /* frames between probes now */
static __bit par_soon;  /* 1 = probe as soon as possible */
static __xdata uint8_t  par_cap;              /* see above */
static __xdata uint8_t  par_cap_ok;           /* results at par_cap */
static __bit par_found;  /* the second copy was found without a hint */
static __xdata uint8_t  par_rep;              /* 1 = a frame was repeated */
static __xdata uint8_t  par_hold;             /* frames until a hint counts again */
static __xdata uint8_t  par_hold_len;         /* the last par_hold */
static __xdata uint8_t  par_need;             /* second-copy results a slide takes now */
static __xdata uint8_t  par_quiet;            /* compared frames that moved since the last repeated or still one */
static __xdata uint8_t  par_trust;            /* > 0: no film, for that many repeats */
/* What rd_poll() has to do in this frame (N = the input frame it shows) */
#define RD_NONE       0u
#define RD_RUNS       1u                      /* two speeds: N is running */
#define RD_FROZEN     2u                      /* ... N + 1 will be kept out */
#define RD_FAST       3u                      /* ... read fast */
#define RD_PROBE      4u                      /* probe frame: not slowed down yet */
#define RD_PROBE_SLOW 5u
#define RD_HOLD       6u                      /* one speed: N is running */
#define RD_HELD       7u                      /* ... the next ones are kept out */
static __xdata uint8_t  rd_state;
static __xdata uint16_t gl_t_out;             /* time of the last output VSYNC */
static __bit par_trip;  /* the comparison is a probe result, not just two frames */
static __xdata uint16_t par_last;             /* last SAD of two output frames in a row (motion) */
static __xdata uint16_t par_slide;            /* lines left to slide */
static __xdata uint16_t par_room;             /* most lines a frame can lose */
static __xdata uint16_t par_src, par_dst;
static __xdata uint16_t par_off;              /* the line in its half */
static __xdata uint8_t  par_pitch;            /* bytes between two samples */
static __xdata uint8_t  par_tail;             /* low byte of the fill level the tail of a frame leaves */
static __xdata uint8_t * __xdata par_p0;
static __xdata uint8_t * __xdata par_p1;
static __xdata uint8_t * __xdata par_p2;

static void par_reset(void) {
    par_cls[0] = PAR_NONE; par_cls[1] = PAR_NONE; par_cls[2] = PAR_NONE;
    par_i = 0u;
    par_cmp = PAR_N;
    par_due = 0u;
    par_gap = 0u;
    par_soon = 1u;
    par_dbg_ival = PAR_IVAL_MIN >> 1;
    par_cap = par_dbg_max;
    par_cap_ok = 0u;
    par_found = 0u;
    par_need = par_dbg_need;
    par_quiet = 0u;
    par_trust = 0u;
    par_rep = 0u;
    par_hold = 0u;
    par_hold_len = PAR_HOLD_MIN;
    par_last = 0u;
    par_slide = 0u;
    par_dbg_wrong = 0u;
    par_dbg_ok = 0u;
    if (rd_state == RD_PROBE) rd_state = RD_NONE;       /* a probe that hasn't slowed down yet: the timing may change now */
}

/* Where the line to sample is, once per stream: the last one that is whole in the last full payload. That
 * payload is in one of the two halves, and the tail of the frame, a short one, in the other. Which is which can
 * change with every frame: payloads go into the halves in turn, and after a frame one is left out. So with an even
 * number of payloads (1920x1080: 136) the next frame starts in the other half, with an odd one (1280x720: 61,
 * 2560x1440: 241) in the same. par_grab() sees it from the fill level of half 1 */
static void par_place(void) {
    uint16_t n = cur_out_h;
    uint16_t fill = 0u;                      /* bytes in the payload up to the end of this line */
    uint16_t line = cur_out_w << 1;
    do {
        fill += line;
        if (fill >= PAR_DATA) {              /* full within this line: the one before is whole */
            fill -= PAR_DATA;
            par_off = UVC_HDR_LEN + PAR_DATA + fill - line - line;
        }
    } while (--n);
    par_tail = (uint8_t)fill + UVC_HDR_LEN;  /* never that, the level of an empty half */
    par_pitch = (uint8_t)(cur_out_w >> 5) & 0xFEu;   /* even: luma */
}

/* PAR_N bytes from USB SRAM, every par_pitch-th from par_src, to XDATA par_dst (~0.2 ms; C would take
 * several times that, and the line is only there for ~0.6 ms) */
#ifndef GENLOCK_TEST /* tests/genlock_test.c reads its simulated SRAM in C */
static void par_sample(void) __naked {
    __asm
        mov     dptr,#_par_src
        movx    a,@dptr
        mov     r6,a
        inc     dptr
        movx    a,@dptr
        mov     r7,a
        mov     dptr,#_par_pitch
        movx    a,@dptr
        mov     r5,a
        mov     dptr,#_par_dst
        movx    a,@dptr
        mov     r4,a
        inc     dptr
        movx    a,@dptr
        mov     dph,a
        mov     dpl,r4
        mov     r3,#64
        mov     c,_EA
        clr     a
        rlc     a
        mov     r2,a
        clr     _EA
00001$:
        mov     _DWC3_MEM_ADDR_L,r6
        mov     _DWC3_MEM_ADDR_H,r7
        mov     a,_DWC3_MEM_D0
        movx    @dptr,a
        inc     dptr
        mov     a,r6
        add     a,r5
        mov     r6,a
        clr     a
        addc    a,r7
        mov     r7,a
        djnz    r3,00001$
        mov     a,r2
        jz      00002$
        setb    _EA
00002$:
        ret
    __endasm;
}
#endif

/* Do two frames that differ by `sad` show the same picture, when the picture moves by `mot`? */
#define PAR_DIFFERENT   0u
#define PAR_SAME        1u
#define PAR_UNCLEAR     2u
static uint8_t par_same(uint16_t sad, uint16_t mot) {
    uint16_t most = mot >> 4;                /* 60 fps motion gives at least about a quarter: one frame step against four */
    if (sad <= most) return PAR_SAME;
    if (sad > most + PAR_NOISE) return PAR_DIFFERENT;
    return (mot >= PAR_CLEAR) ? PAR_SAME : PAR_UNCLEAR;
}

/* A comparison is complete */
static void par_eval(void) {
    uint8_t same;
    if (!par_trip) {
        /* Two output frames in a row: the same picture again, after motion? Unclear will do: it only starts a search */
        if (par_last >= par_dbg_min && par_same(par_dbg_mot, par_last) != PAR_DIFFERENT) {
            par_rep = 1u;
            if (par_trust) {
                par_trust--;
                par_need = 1u;
                par_hold = 0u;               /* this hint counts at once */
                par_hold_len = PAR_HOLD_MIN;
            }
            par_quiet = 0u;
        } else if (par_dbg_mot < par_dbg_min) {
            par_quiet = 0u;
        } else if (par_quiet < PAR_QUIET) {
            par_quiet++;
        } else {
            par_trust = PAR_TRUST;
        }
        par_last = par_dbg_mot;
        return;
    }
    par_last = par_dbg_mot >> 1;                 /* over two output frames */
    same = par_same(par_dbg_adj, par_dbg_mot);
    if (par_dbg_mot < par_dbg_min || same == PAR_UNCLEAR) {
        par_dbg_still++;
        if (!par_dbg_wrong) par_soon = 0u;
    } else if (same) {
        par_dbg_second++;
        if (!par_soon) par_found = 1u;
        par_soon = 1u;
        if (par_trust && par_need > PAR_NEED_GAME) par_need = PAR_NEED_GAME;
        if (++par_dbg_wrong >= par_need) {
            par_dbg_wrong = 0u;
            par_need = par_dbg_need;
            par_dbg_slides++;
            par_slide = (cur_vtot + 1u) >> 1;        /* one input period (n = 2) */
            if (par_found && par_cap > PAR_IVAL_MIN) par_cap >>= 1;
            par_found = 0u;
            par_cap_ok = 0u;
            par_dbg_ival = PAR_IVAL_MIN >> 1;
        }
    } else {
        par_dbg_other++;
        par_dbg_wrong = 0u;
        par_need = par_dbg_need;
        par_soon = 0u;
        par_found = 0u;
        if (par_dbg_ival < par_cap) {
            par_dbg_ival <<= 1;
        } else {
            par_dbg_ival = par_cap;
            if (par_cap < par_dbg_max && ++par_cap_ok >= PAR_CAP_OK) {
                par_cap_ok = 0u;
                par_cap <<= 1;
            }
        }
    }
}

/* Every pass: compare a few samples */
static void par_poll(void) {
    uint8_t i, v, a;
    if (par_cmp >= PAR_N) return;
    for (i = 0u; i < 4u; i++) {
        v = *par_p0++;
        a = *par_p1++;
        par_dbg_adj += (a > v) ? (uint8_t)(a - v) : (uint8_t)(v - a);
        a = *par_p2++;
        par_dbg_mot += (a > v) ? (uint8_t)(a - v) : (uint8_t)(v - a);
    }
    par_cmp += 4u;
    if (par_cmp >= PAR_N) par_eval();
}

/* No sample of the frame in the current slot */
static void par_skip(void) {
    par_cls[par_i] = PAR_NONE;
    par_due = 0u;
}

/* Read the line of the frame in the current slot. It stays there from the end of the read until ~0.4 ms
 * (at 240 MHz) after the next output VSYNC: 20 blank lines, the other half, then up to this line */
static void par_grab(void) {
    uint8_t a, b;
    par_due = 0u;
    par_src = par_off;
    if (XREG(0xF136) != par_tail) par_src += DWC3_DMA_VID_BUF1;       /* the tail is in half 0 */
    par_dst = (uint16_t)&par_buf[par_i][0];
    par_sample();
    a = (par_i == 0u) ? 2u : par_i - 1u;         /* the frame before */
    b = (a == 0u) ? 2u : a - 1u;                 /* and the one before that */
    par_trip = (par_cls[a] == PAR_PROBE && par_cls[b] == PAR_BASE) ? 1u : 0u;
    if (par_cls[par_i] == PAR_BASE && (par_trip || par_cls[a] == PAR_BASE)) {
        par_p0 = par_buf[par_i];
        par_p1 = par_buf[a];
        par_p2 = par_buf[par_trip ? b : a];
        par_dbg_adj = 0u;
        par_dbg_mot = 0u;
        par_cmp = 0u;
    }
}

/* Every pass until then. 0xF1AC steps at the end of a USB frame, maybe after the VSYNC of a
 * probe: look at it again in the middle of the frame, no read takes less */
static void par_wait(void) {
    uint8_t f = XREG(REG_USB_FRAME);
    if (par_due == 1u) {
        if (gl_now - gl_t_out < MS(8u)) return;
        par_frm = f;
        par_due = 2u;
    } else if (f != par_frm) {
        par_grab();
    }
}

/* Output event: take the next slot. The line of a probe, which ends 8 lines before VSYNC, may still
 * have to be read; the clock is still the slow one then, so there is time */
static void par_next_frame(uint8_t late) {
    if (par_due) {
        if (!late && par_cls[par_i] == PAR_PROBE) {
            par_grab();
        } else {
            par_skip();
            par_dbg_missed++;
        }
    }
    par_i = (par_i >= 2u) ? 0u : par_i + 1u;
    par_cls[par_i] = PAR_NONE;

    if (par_hold) {
        par_hold--;
    } else if (par_rep) {
        par_rep = 0u;
        par_soon = 1u;
        par_dbg_hints++;
        par_hold = par_hold_len;
        par_hold_len = (par_hold_len >= PAR_HOLD_MAX >> 1) ? PAR_HOLD_MAX : par_hold_len << 1;
    } else {
        par_hold_len = PAR_HOLD_MIN;
    }
}

/* Lines to take off the next frame for a slide. start: a new probe may begin. Also runs for late
 * output events: the steps don't depend on the measured phase */
static int16_t par_step(uint8_t start) {
    uint16_t n;
    if (par_slide) {
        n = (par_slide > par_room) ? par_room : par_slide;
        par_slide -= n;
        if (!par_slide) {
            gl_settle = gl_dbg_settle;
            par_gap = 0u;
            par_last = 0u;
        }
        return (int16_t)n;
    }
    /* Up to 254, not 255: it stays there while the picture is still or black, and a multiple of 5
     * (below) would keep every later probe from starting */
    if (par_gap < 254u) par_gap++;
    if (!start || par_last < (par_dbg_min >> 1)) return 0;   /* no motion */
    if (par_gap < (par_soon ? par_dbg_fast : par_dbg_ival) || par_gap % 5u == 0u) return 0;
    par_gap = 0u;
    par_dbg_probes++;
    par_cls[par_i] = PAR_PROBE;
    rd_state = RD_PROBE;                           /* N + 1 has to be written: no freeze */
    return 0;
}

/*
 * Two-speed read (2560x1440 from a 1440p50/60 input, low-latency setting). A UVC frame is complete
 * right after its last line, so the read-out time is latency: 31.6 ms at 120 MHz. A faster
 * read corrupts the store while a 1440p60 input writes: the limit is the pixel rate within a line
 * (~380 Mpx/s: 241.5 in + 120 out works, + 160 doesn't, at any htot), and once the writer has lost
 * data the rest of the frame is misplaced. Without a writer 240 MHz is pixel-exact. Input frame
 * N + 1 is never shown (n >= 2), so once N is complete (the next input VSYNC, about half the read):
 *   - 0xF582 bit 3 keeps N + 1 out of the buffer (it also can't overtake a stalled read). The
 *     bit takes effect at the start of an input frame, so it is set while N still runs (set
 *     after that start, N + 1 was written next to the fast read and N + 2 was garbled);
 *   - the rest is read at 240 MHz with longer lines (YUY2, 367 MB/s on USB) or at 160 MHz (MJPEG:
 *     the encoder needs twice the pixel clock, and the VPLL runs at 320 MHz);
 *   - N + 2 is let in again, and after the last line (the end of the USB frame) the clock goes back.
 *     vtot gets the lines the faster clock counted on top, so the frame period stays the same.
 * A host that can't take the data that fast stalls the output (369..382 MB/s was the most here). No
 * data is lost, but every VSYNC comes late: after a run of those the stream goes on one step slower.
 * Probe and slide frames (par_*) need N + 1 in the buffer: they are read at the base clock.
 *
 * With the SDRAM at 282 MHz (video_sdram_calibrate_fast) a 240 MHz read next to the write is
 * pixel-exact, so the base clock is 240 MHz already: 19.9 ms, about what USB can take. Then only the
 * freeze is left of the above: N + 1 can't overtake a stalled read.
 */
__xdata uint8_t  rd_dbg_mode = 3u;            /* bit 0 = freeze N + 1, bit 1 = fast read (needs bit 0) */
__xdata uint8_t  rd_dbg_div = 1u;             /* 0xF006 of the fast read: 1 = 240 MHz, 2 = 160 MHz */
/* htot at 240 MHz (pixel-exact down to 2636): 367 MB/s. An MS2131 behind a USB hub got 369 MB/s through: 3300
 * (372) made every frame late there, and the stream fell back after ~24 of them. An MS2130 took up to 382.
 * A host that is slower gets RD_HTOT_SAFE first (361 MB/s) */
__xdata uint16_t rd_dbg_htot = 3350u;
#define RD_HTOT_SAFE 3400u
/* The same with the fast USB bus clock (fast-usb): 447 MB/s, so the read takes about as long as the write of a
 * 1440p60 input (htot 2703). The USB link takes ~458. A slower host gets RD_HTOT_MID first (396 MB/s) */
__xdata uint16_t rd_dbg_htot_usb = 2750u;
#define RD_HTOT_MID  3100u
__xdata uint16_t rd_htot = 3350u;             /* the one this stream uses: rd_dbg_htot at its start */
__xdata uint8_t  rd_dbg_long = 26u;           /* lines the long line of rd_long_line takes on top of its
                                               * own, about 65536 / 2636 (measured: no phase error) */
__xdata uint8_t  rd_dbg_wait = 5u;            /* its wait, 10 us units */
__xdata uint8_t  rd_dbg_now;             /* divider this stream uses; >= the base clock's = none */
__xdata uint8_t  rd_dbg_ok;              /* 1 = the mode and input timing allow it */
__xdata uint8_t  rd_dbg_frames;          /* frames read in two speeds (wrap-around) */
__xdata uint8_t  rd_dbg_late;            /* ... still fast at their end (wrap-around) */
__xdata uint8_t  rd_dbg_forced;          /* ... not finished when the clock had to go back */
__xdata uint8_t  rd_dbg_slow;            /* late VSYNCs after fast reads: +2 each, -1 if in time */
#define RD_SLOW_MAX  24u                      /* then one step slower */
#define RD_FREEZE_AT MS(4u)                   /* after the output VSYNC: well inside N */
#define RD_THAW_AT   MS(2u)                   /* after the switch: N + 1 has started */
#define RD_BACK_AT   MS(2u)                   /* before N + 2: the clock has to go back by then */
static __xdata uint16_t rd_t3;                /* that time */
static __xdata uint8_t  rd_frm;               /* 0xF1AC at the switch: changes when the USB frame ends */
#define RD_LATCH     MS(1u)                   /* least time from the freeze to N + 1 */
#define RD_SPARE     700u                     /* lines (see rd_go_fast) */
static __xdata uint8_t  rd_near;              /* N has just started at this VSYNC, as in lock */
static __bit rd_fast;  /* this frame was read fast */
static __xdata uint16_t rd_t0;                /* output VSYNC, then (RD_FROZEN) end of the read */
static __xdata uint16_t rd_t1;                /* when N is complete, RD_FAST: switched at */
static __xdata uint16_t rd_t2;                /* RD_FAST: when to switch back */
static __xdata uint16_t rd_f;                 /* fast line length / base line length, x 256 */
static __xdata uint16_t rd_k;                 /* extra lines per 1/64 uframe at the fast clock, x 65536 */
static __xdata uint16_t rd_vt;                /* vtot of this frame at the base clock */

/*
 * One-speed read with n >= 2 (every n-th input frame is shown): tearfree, and with low latency the
 * frames the two-speed read can't take. It takes longer than an input period, so the input frame that starts
 * next would overtake it, whatever the phase of the output. That one is kept out (n > 2: and
 * the ones after it, up to the frame for the next read). The read shows N, whole, and a host may stall
 * it for about an input period.
 *
 * The FRC's own dropping (0xF58E bit 1) skips N and writes N + 1. The read then shows N - 1, and N + 1
 * reaches the last line only ~0.6 ms after it (1440p60 -> 30): with the output VSYNC 1.3 ms or more after
 * the input VSYNC every frame was torn, and one that is 0.7 ms late isn't rare (#44). With rd_hold,
 * 0..14 ms were clean.
 */
static __xdata uint8_t  rd_left;              /* input frames to keep out after the next one */

/* Output VSYNC, gl_e = time since the last input VSYNC: how this frame is read */
static void rd_start(void) {
    uint8_t held = rd_state;                 /* RD_HELD: the buffer is held since before this VSYNC (video_leave_60) */
    rd_near = ((uint16_t)gl_e < (gl_p >> 2));
    rd_t0 = gl_now;
    rd_t1 = gl_now + gl_p - (uint16_t)gl_e;  /* the next input VSYNC: N is complete */
    rd_state = RD_NONE;
    if (rd_dbg_ok && rd_near) {
        rd_state = RD_RUNS;
    } else if (match_n >= 2u) {
        rd_state = RD_HOLD;
        rd_left = match_n - 2u;
        if (held) {
            rd_state = RD_HELD;                   /* shows the frame that is there */
            return;
        }
        /* A bit early: N is about to start, too late to keep it out. It is the one to show */
        if (gl_p - (uint16_t)gl_e < RD_LATCH) rd_t1 += gl_p;
    }
}

/* vtot of a frame that has nothing to wait for after its picture */
#define RD_VTOT_MIN  (cur_out_h + 28u)

static void rd_base_clock(void) {
    XREG(REG_PCLK_DIV) = cur_f006;
    XREG16(REG_TG_HTOT) = cur_htot;
}

/* Back to the shorter htot. The pixel counter only stops where it equals htot: written while it is
 * past the new one (22 % of the time, and it can't be read), that line is 65536 pixels long and the
 * VSYNC 0.5 ms late. So make it one every time, here in the blanking: with a large htot the
 * counter runs on, and once it is past the new one that is safe to write. (Not with htot 0:
 * every line then ends at once.) */
static void rd_long_line(void) {
    XREG16(REG_TG_HTOT) = 0xFFFFu;
    delay_10us(rd_dbg_wait);                 /* > 1 line (22 us), < 0.4 ms */
    XREG16(REG_TG_HTOT) = cur_htot;
}

/* A stream starts: a stop during the fast read leaves the buffer frozen */
void video_genlock_reset(void) {
    rd_state = RD_NONE;
    gl_behind = 0u;
    REG_FRC_MODE &= (uint8_t)~FRC_MODE_FREEZE;
}

static void rd_restore(void) {
    if (rd_state == RD_FAST) rd_base_clock();     /* before the writer may run again */
    if (rd_state == RD_PROBE_SLOW) XREG(REG_PCLK_DIV) = cur_f006;
    if (rd_state >= RD_FROZEN) REG_FRC_MODE &= (uint8_t)~FRC_MODE_FREEZE;
    rd_state = RD_NONE;
}

/* The slow math for the fast part, done well before the switch: what it takes there is read at the
 * base clock. Line lengths in 1/480 us = 2/1875 x 1/64 uframe */
static void rd_setup(void) {
    static __xdata uint16_t base, fast;
    rd_t3 = rd_t1 + gl_p - RD_BACK_AT;
    base = (uint16_t)(cur_f006 + 1u) * cur_htot;
    /* End of the read: 20 blank lines and the picture */
    rd_t0 += (uint16_t)((uint32_t)base * (cur_out_h + 20u) / 1875uL) << 1;
    fast = (uint16_t)(rd_dbg_now + 1u) * ((rd_dbg_now == 1u) ? rd_htot : cur_htot);
    rd_k = (uint16_t)(61440000uL / fast) - (uint16_t)(61440000uL / base);
    rd_f = (uint16_t)(((uint32_t)fast << 8) / base);
}

/* RD_RUNS: keep N + 1 out of the buffer */
static void rd_freeze(void) {
    /* After a long main loop pass it can be too late for N + 1, and then the fast read would run
     * next to its write. Read this frame at the base clock instead (the bit takes effect
     * at an input VSYNC, and rd_t1 is only known to ~0.25 ms) */
    if (PASSED(rd_t1 - RD_LATCH)) {
        rd_restore();
        par_cls[par_i] = PAR_NONE;           /* may end with N + 1 */
        return;
    }
    REG_FRC_MODE |= FRC_MODE_FREEZE;
    rd_state = RD_FROZEN;
    rd_setup();
}

/* RD_FROZEN, N is complete: read the rest fast */
static void rd_go_fast(void) {
    uint16_t left = rd_t0 - gl_now;          /* time left at the base clock */
    uint16_t vt;
    if (left & 0x8000u) {                    /* already read */
        rd_restore();
        return;
    }
    rd_state = RD_FAST;
    rd_dbg_frames++;
    if ((rd_dbg_mode & 0x02u) && rd_dbg_now < cur_f006) {
        rd_fast = 1u;
        /* vtot: more than the lines it can gain in 8192/65536 x rd_k, and RD_SPARE. If a long main loop pass
         * delays the switch back, the output VSYNC then waits (~10 ms) instead of starting the next
         * frame at the fast clock, next to the write of N + 2 */
        vt = (rd_k >> 3) + rd_vt + RD_SPARE;
        gl_arm((vt > VTOT_MAX) ? VTOT_MAX : vt);
        if (rd_dbg_now == 1u) {
            /* High byte first: this is inside the picture, and the low one first made 2636 -> 3350 (0x0A4C ->
             * 0x0D16) pass through 0x0A16 = 2582. A pixel counter already past that ran on (see
             * rd_long_line): a few incomplete or wrong frames in 230 */
            XREG(REG_TG_HTOT + 1u) = (uint8_t)(rd_htot >> 8);
            XREG(REG_TG_HTOT) = (uint8_t)rd_htot;
        }
        XREG(REG_PCLK_DIV) = rd_dbg_now;
        left = (uint16_t)(((uint32_t)left * rd_f) >> 8);
    }
    rd_t1 = gl_now;
    rd_t2 = gl_now + left + 128u;            /* the read should end then, + 0.25 ms */
    rd_frm = XREG(REG_USB_FRAME);
}

/* RD_FAST, the read should be over: back to the base clock */
static void rd_go_back(void) {
    uint8_t long_line = 0u;
    uint16_t vt;
    if (rd_fast) {
        /* A host stall delays the end by a few ms, and a long line (rd_long_line) inside the picture
         * added data to the frame (2 in 1000 marked bad): wait for the end of the USB frame */
        if (rd_dbg_now == 1u) {
            if (XREG(REG_USB_FRAME) != rd_frm) long_line = 1u;
            else if (!PASSED(rd_t3)) return;
            else rd_dbg_forced++;            /* N + 2 is about to start */
        }
        gl_time();
        XREG(REG_PCLK_DIV) = cur_f006;
        if (long_line) rd_long_line();
        else XREG16(REG_TG_HTOT) = cur_htot;
        vt = rd_vt + (uint16_t)(((uint32_t)(uint16_t)(gl_now - rd_t1) * rd_k) >> 16);
        if (long_line) vt -= rd_dbg_long;
        /* A very long main loop pass: a vtot below the current line would freeze the output, so the one of the fast part stays */
        if (PASSED(rd_t3 + MS(1u))) vt = XREG16(REG_TG_VTOT);
        gl_arm(vt);
    }
    REG_FRC_MODE &= (uint8_t)~FRC_MODE_FREEZE;
    rd_state = RD_NONE;
}

/* RD_PROBE: slow down for the end of a probe frame */
static void rd_probe(void) {
    rd_state = RD_NONE;
    if (gl_now - gl_t_out - par_t > 128u) {  /* > 0.25 ms late (a long main loop pass): no probe */
        par_skip();
        return;
    }
    XREG(REG_PCLK_DIV) = par_div;
    gl_arm(RD_VTOT_MIN);
    rd_state = RD_PROBE_SLOW;
}

/* RD_HOLD and RD_HELD */
static void rd_hold(void) {
    if (rd_state == RD_HOLD) {
        if (!PASSED(rd_t1 - gl_p + RD_THAW_AT)) return;      /* N may not have started yet */
        rd_state = RD_NONE;
        if (PASSED(rd_t1 - RD_LATCH)) return;    /* too late (a long main loop pass) */
        REG_FRC_MODE |= FRC_MODE_FREEZE;
        rd_state = RD_HELD;
    } else if (PASSED(rd_t1 + RD_THAW_AT)) {
        if (rd_left) {
            rd_left--;
            rd_t1 += gl_p;
        } else {
            rd_restore();
        }
    }
}

/* Every pass while rd_state is set */
static void rd_poll(void) {
    if (rd_state >= RD_HOLD) {
        rd_hold();
    } else if (rd_state == RD_RUNS) {
        if (gl_now - rd_t0 >= RD_FREEZE_AT) rd_freeze();
    } else if (rd_state == RD_FROZEN) {
        if (PASSED(rd_t1)) rd_go_fast();
    } else if (rd_state == RD_FAST) {
        if (PASSED(rd_t2)) rd_go_back();
        /* N + 1 is being skipped: let the next one in again. Takes effect at its start */
        else if (gl_now - rd_t1 > RD_THAW_AT) REG_FRC_MODE &= (uint8_t)~FRC_MODE_FREEZE;
    } else if (rd_state == RD_PROBE) {
        if (PASSED(gl_t_out + par_t)) rd_probe();
    }
}

/* After each measured output VSYNC, late by l lines: see the host that can't keep up above */
static void rd_check(int16_t l) {
    if (cur_f006 == 1u) l >>= 1;             /* shorter lines */
    else if (!rd_fast) return;
    if (l <= 12) {                           /* 0.26 ms; one time step is 6 lines */
        if (rd_dbg_slow) rd_dbg_slow--;
        return;
    }
    rd_dbg_slow += 2u;
    if (rd_dbg_slow < RD_SLOW_MAX) return;
    rd_dbg_slow = 0u;
    if (rd_htot < RD_HTOT_SAFE && (cur_f006 == 1u || rd_dbg_now == 1u)) {
        /* the first step, or two: a bit slower at the same clock */
        rd_htot = (rd_htot < RD_HTOT_MID) ? RD_HTOT_MID : RD_HTOT_SAFE;
        if (cur_f006 != 1u) return;          /* only the second part of the read uses it */
    } else if (cur_f006 == 1u) {
        big_slow = 1u;
        rd_dbg_now = 2u;                     /* nor a faster second part */
    } else {
        rd_dbg_now++;
        return;
    }
    video_big_calc();
    low_next = LOW_WAITS | frc_low_latency;  /* new timing at the next VSYNC */
}

/* A late output event (nominal vtot): the measured phase is useless for the genlock, but good
 * enough to place the switch, which only needs the input VSYNC. Not if this is a probe or
 * slide frame, or so late that it could be one */
static void rd_start_late(void) {
    if (!GL_BIG || par_slide || gl_dbg_state != 2u || gl_age >= GL_AGE_MAX) return;
    gl_e = (int16_t)(gl_now - gl_t_in);
    rd_start();
    rd_vt = cur_vtot;
    rd_fast = 0u;
}

/*
 * A late output VSYNC, seen after a pass of `gap` uframes: the nominal frame, less the step of a slide, and no correction.
 * After GL_LOST the output can be anywhere, also past the end of a frame that is shorter than the running one, and it would
 * never meet that: the picture stood still for 0.25 to 0.7 s, until the watchdog came. (A source that changes its mode: long
 * frames, then ~150 ms for the PHY.) So the longer length stays, and this frame isn't read in two speeds, which needs the
 * time of the VSYNC. gl_setup() allows that again
 */
#define GL_LOST 64u                      /* 8 ms, less than any frame takes */
static void gl_arm_late(int16_t step, uint16_t gap) {
    uint16_t vtot = cur_vtot - step;
    gl_dbg_corr = 0;
    if (gap > GL_LOST) {
        uint16_t old = XREG16(REG_TG_VTOT);
        if (old > vtot) vtot = old;
        rd_dbg_ok = 0u;
        gl_due = 1;
    }
    if (!step) rd_start_late();
    gl_arm(vtot);
}

/* P: 24 MHz ticks / 3000 = uframes, x 64. Line: htot x (div + 1) / 480 MHz, same units */
static uint32_t gl_out_lines(uint16_t n) {
    return (uint32_t)n * cur_htot * (uint16_t)((cur_f006 + 1u) << 1) / 1875uL;
}

#define GL_FAST      (match_in.low & MATCH_60)

/* Most lines the next frame can lose. From cur_vtot every time: the latency setting changes it in a
 * running stream, and a vtot below the picture freezes the output (see above). So some lines stay after the picture. At
 * 2560x1440 with 60 fps only 2: an AMD B550 PC with USB audio (336 MHz, no early handover) left 0.03 ms
 * per frame with 4, and 0.05 with 2. 1 gave 0.01 more, fewer lines nothing */
static int16_t gl_room(void) {
    return (int16_t)(cur_vtot - cur_out_h - vid_top - (GL_FAST ? 2u : 4u));
}

static void gl_period(void) {
    gl_p = (uint16_t)((match_in.tin << 3) / 375uL);
    if (gl_p == 0u) gl_p = 0xFFFFu;          /* can't be (match_n is 0 then), but it would hang the poll */
    gl_line = (uint16_t)gl_out_lines(1u);
    if (gl_line == 0u) gl_line = 1u;
    gl_line4 = (uint16_t)gl_out_lines(4u);
    if (gl_line4 == 0u) gl_line4 = 1u;
}

/* One input line x n, 1/64 uframe: pixel clock = gl_raw x 375/64 kHz; 32768/375 ~ 437/5. (/ 4 and x 4:
 * 2160 lines of 5500 pixels (4K24) x 437 is more than 32 bits) */
static uint32_t gl_in_lines(uint16_t n) {
    return ((((uint32_t)n * hdmirx_get_input_htot()) >> 2) * 437uL / gl_raw << 2) / 5uL;
}

/* The timing the search needs: how much a frame can be shortened, and a probe frame: lines x at the base clock and
 * the others at half of it give the output period + PAR_LATE. At a third if a whole frame at half the clock is
 * over before the period is: at 240 MHz, and up to 1080p, where the read takes only one of the two input periods.
 * Only every second frame of a ~60 Hz input (gl_p between 15.6 and 17.6 ms, 57..64 Hz): that is what a 30 fps game
 * sends twice. Not 120 Hz -> 60 fps: there it would only cost the bottom lines of the probe frames */
static void par_setup(void) {
    uint8_t third;
    par_dbg_ok = 0u;
    par_room = (uint16_t)gl_room();
    if (!(par_dbg_on || lat_extreme) || !frc_low_latency || match_n != 2u || cur_is_mjpeg || gl_p < 8000u || gl_p >= 9000u
        || !usb_hid_is_superspeed()) return;
    par_div = (uint8_t)(cur_f006 << 1) | 1u;
    par_sw = RD_VTOT_MIN << 1;
    third = (cur_f006 == 1u || !vid_dbg_frc_big);
    if (third) {
        par_div += cur_f006 + 1u;
        par_sw += RD_VTOT_MIN;
    }
    par_sw -= cur_vtot;
    par_sw -= (PAR_LATE << 2) / gl_line4;
    if (third) par_sw >>= 1;
    par_t = (uint16_t)gl_out_lines(par_sw);
    if (par_sw < cur_out_h) par_dbg_ok = 1u;
}

/*
 * What the genlock needs of the input and output timing: the target (gl_dbg_tgt), output VSYNC after the input VSYNC =
 *     input blanking (all of it: how much is before VSYNC isn't known, so a few lines are lost) and 4 lines
 *   - output blanking in front of the picture
 *   + how much longer the write of the picture takes than the read, if it does (letterbox, 1440p30, reduced blanking)
 *   + a margin.
 * The read of a line then follows its write (one buffer), or the last input frame has just been completed and the FRC
 * switched to it (two buffers).
 */
__xdata uint8_t  gl_dbg_margin = 50u;     /* 1/64 uframe (0.1 ms) */
/* On top of that over 1080p (one buffer), where an output that is early tears at the top. 0.2 ms are enough with status
 * reads and audio at 30 and 60 fps, without them 3 % of the frames tore at 30. Tearfree takes 1 ms at the input's rate, see GL_LATE_60 */
__xdata uint8_t  gl_dbg_marg_big = 100u;
__xdata int16_t  gl_dbg_tgt;          /* target, 1/64 uframe */
static __xdata uint16_t gl_iw, gl_ih;
static __xdata uint16_t gl_slot;      /* match_cad: input period / m */

/* ~10 slow divisions (2..4 ms), so not at the output VSYNC but when no read is being timed (rd_state), every 64 frames
 * and after a change (gl_due): the DWC3 event buffer overflows after ~5 ms without usb_hid_poll() in a fast read */
static void gl_setup(void) {
    usb_hid_drain();
    gl_period();
    par_dbg_ok = 0u;
    rd_dbg_ok = 0u;
    gl_slot = match_cad ? gl_p / match_cad : 0u;
    gl_dbg_tgt = (int16_t)(gl_p >> 4);                      /* no input timing: 1 ms at 60 Hz */
    gl_raw = hdmirx_get_pixclk_raw();
    if (!gl_raw || !hdmirx_get_input_size(&gl_iw, &gl_ih)) return;
    match_num = gl_in_lines(gl_ih);          /* write and read of the picture. Not gl_line: it is rounded down */
    match_tmp = gl_out_lines(g_disp_h);
    /* A slow read (10 fps up to 1080p) takes over 64 ms longer than the write: more than 16 bits hold, and the
     * difference came out positive (a target of 46 ms, so the output never locked and ran 16 lines long) */
    gl_e = (match_tmp > match_num + 32767uL) ? -32767 : (int16_t)(match_num - match_tmp);
    gl_iw = hdmirx_get_input_vtot();
    if (gl_iw > gl_ih && gl_iw - gl_ih <= 255u) {
        gl_dbg_tgt = (int16_t)gl_in_lines(gl_iw - gl_ih + 4u) + gl_dbg_margin;
        /* Output lines before the picture (native: it starts at the top) */
        match_tmp = (vid_dbg_layout & VID_LAYOUT_TOP_LEFT) ? 0u : ((cur_out_h - g_disp_h) >> 1);
        gl_dbg_tgt -= (int16_t)((match_tmp + vid_top) * gl_line);
        if (gl_e > 0) gl_dbg_tgt += gl_e;
        if (vid_dbg_frc_big) gl_dbg_tgt += (match_n == 1u && !match_cad && !frc_low_latency) ? MS(1u) : gl_dbg_marg_big;
    }
    if (GL_BIG) {
        /* Output phase from which the last line shows input frame N + 1: P + (write time - read time). Positive = N is
         * complete before the read ends */
        gl_e += (int16_t)gl_p - gl_dbg_tgt;
        if (!frc_low_latency || match_n < 2u || !usb_hid_is_superspeed() || cur_out_w != 2560u
            || (gl_ih != cur_out_h && cur_f006 != 1u) || gl_e <= (int16_t)(gl_p >> 6)) return;
        rd_dbg_ok = rd_dbg_mode;
    }
    par_setup();
}

/* The input period or the output timing changed in a running stream. At once and not at the next output
 * VSYNC: with match_n = 2 and the period of a 30 Hz input, rd_hold kept every frame of a 60 Hz one out of
 * the buffer, and the picture stood still until the slow math ran again (up to 64 frames) */
void video_genlock_retime(void) {
    gl_cnt = 0u;
    if (!gl_dbg_state) return;               /* the start does it */
    if (rd_state == RD_PROBE) rd_state = RD_NONE;       /* no probe with the old times */
    gl_setup();
}

/* gl_e = output VSYNC against the target (after the last input VSYNC), within half a period of it.
 * Returns the error in lines, + = late */
static int16_t gl_error(int16_t goal) {
    gl_e -= goal;
    if (gl_e > (int16_t)(gl_p >> 1)) gl_e -= (int16_t)gl_p;
    else if (gl_e < -(int16_t)(gl_p >> 1)) gl_e += (int16_t)gl_p;
    gl_dbg_err = gl_e;
    /* A correction that is too large makes the output early, and that tears at the top. 16 bits are enough up
     * to 16 ms, more only happens with inputs of 30 Hz and less */
    if (gl_e > 8191 || gl_e < -8191) return gl_e / (int16_t)gl_line;
    return (int16_t)(gl_e * 4) / (int16_t)gl_line4;
}

/* The same error, but waiting for the next input frame instead of catching up */
static int16_t gl_error_wait(void) {
    return -(int16_t)(((uint16_t)(gl_p - (uint16_t)gl_e) / gl_line4) << 2);   /* up to 3 lines short: a step follows */
}

/* The proportional step: half of the error, at most lo lines longer or hi shorter */
static int16_t gl_step(int16_t corr, int16_t hi) {
    corr >>= 1;
    if (corr > hi) corr = hi;
    if (corr < -(int16_t)gl_dbg_max) corr = -(int16_t)gl_dbg_max;
    return corr;
}

/*
 * 2560x1440 at 60 fps can make up only ~0.2 ms per frame, and a host that reads the status while it records audio
 * takes 5 ms from each of some frames in a row. The output then falls behind until the next input frame overtakes it.
 * So after such a frame, when it is over a quarter of a period late, it gives an input frame up and waits for the
 * next one, in one long frame. That early, because the frame that starts now is still read in the old phase and can
 * lose as much again. A long frame, because in small steps the read would be in the write's way for some
 * frames. When the host only took a bit, it catches up. A host that needs this again and again can't take this rate:
 * the stream goes on with 30 fps (video_leave_60).
 */
static __xdata int16_t gl_last;      /* gl_e of the frame before */
__xdata uint8_t  gl_dbg_slips;       /* frames given up, - 1 per 16 frames (~4 a second) */
#define GL_SLIPS_MAX 12u
/* Longest pass gap (uframes) after which an output event still corrects there. With nonstop control requests most
 * are seen after 0.4..0.6 ms, and ignoring those let the output fall behind. Early by that much is no harm */
#define GL_LATE_60   6u
uint8_t video_is_full_rate(void) { return GL_FAST; }
/* handover.c: do the pixels come fast enough for a half to be full before USB has sent it? A half has 6 lines of 2560, and
 * USB takes 67 us for it. True at 60 fps (11.2 us a line), not at 50 (13.5) */
uint8_t video_is_fast_fill(void) { return (usb_level && GL_FAST && cur_f006 == 1u && cur_htot <= 2720u) ? 1u : 0u; }
#define GL_EARLY     150                     /* 0.3 ms before the target, which is 0.5 behind the input frame */

/*
 * m output frames in m + 1 input periods (match_cad; 60 Hz -> 50 fps: 5 in 6). The phase grows by 1/m of an input period
 * per frame, so there are m targets, one slot apart, and the nearest counts: a late output just goes on in the
 * next slot. The read in slot s shows the input frame that started last, and the one after it is s slots closer than in
 * slot 0. In the last slot that one isn't shown, so it is kept out of the buffer (rd_hold). That is decided a frame
 * before, because it starts soon after that output VSYNC; if a late output skipped that slot, there may still be time.
 * So the narrowest is slot m - 2: whole from the start of the write to 2 slots + (write time - read time) later.
 * That leaves 2..3 ms at 60 -> 50 fps: a host that takes longer from a frame in this slot tears it.
 */
static int16_t gl_cadence(void) {
    int16_t goal = gl_dbg_tgt;
    int16_t t = gl_e - goal + (int16_t)(gl_slot >> 1);
    uint8_t s = 0u;
    if (t < 0) t += (int16_t)gl_p;
    while (t >= (int16_t)gl_slot) {
        t -= (int16_t)gl_slot;
        goal += (int16_t)gl_slot;
        s++;
    }
    s = match_cad - s;                       /* 1 = the last slot */
    if (s == 2u || (s == 1u && !rd_state)) {
        rd_state = RD_HOLD;
        rd_left = 0u;
        rd_t1 = gl_now - (uint16_t)gl_e + gl_p;
        if (s == 2u) rd_t1 += gl_p;
    }
    return goal;
}

/*
 * Tearfree up to 1080p at the input's rate reads one buffer while the other one is written, which is whole only while
 * the output keeps up. If the host takes longer than an input period for a frame, the write laps the read again and
 * again (20 ms per 1080p60 frame: 40 of 180 frames torn). The stream then reads like low latency, where the FRC drops
 * the input frames that don't fit (video_apply_frc_drop): none torn at 17 to 21 ms.
 * It is the lag that counts, added up: what each output frame took longer than an input period, less what later ones make
 * up for. A host that is slower than the input gets to a whole period sooner or later, single hold-ups (a status read)
 * don't, because the genlock makes up for them. BEHIND_SLACK per frame lets it go down again.
 * While the bit is clear, the two frames after a jump don't count: at a stream start the genlock itself makes one longer, by
 * up to a period, to get behind the input. That alone set the bit in 1 of 40 starts, and left half of the margin on average
 * for seconds.
 */
#define BEHIND_SLACK  32u                    /* 62 us: at 60 Hz back to normal after 4 to 6 s in time */
__xdata uint16_t gl_dbg_behind;              /* the lag, 1/64 uframe */
__bit gl_behind;

static __xdata uint8_t gl_jumped;            /* frames to leave out */

static void gl_watch_host(void) {
    uint16_t t = gl_now - gl_t_out;
    uint16_t want = gl_p + BEHIND_SLACK;
    if (vid_dbg_frc_big || frc_low_latency || match_n != 1u) {
        gl_dbg_behind = 0u;
    } else if (gl_jumped && !gl_behind) {
        gl_jumped--;
        return;
    } else if (t > want) {
        t -= want;
        gl_dbg_behind += (t > gl_p) ? gl_p : t;
        want = gl_p + (gl_p >> 2);
        if (gl_dbg_behind > want) gl_dbg_behind = want;
    } else {
        t = want - t;
        gl_dbg_behind = (gl_dbg_behind > t) ? gl_dbg_behind - t : 0u;
    }
    if (gl_behind ? !gl_dbg_behind : (gl_dbg_behind >= gl_p)) {
        gl_behind = !gl_behind;
        video_apply_frc_drop();
    }
}

static void gl_on_output(void) {
    int16_t corr = 0, room;
    if (gl_dbg_state == 2u && gl_age >= GL_AGE_MAX) {
        gl_dbg_state = 1u;                   /* input event too old: wait for a new one */
        gl_first = 1u;
    }
    if (gl_dbg_state == 2u) {
        /* The source changes its rate: gl_p and GL_BIG can come from the match for the new one (video_check_input) while the
         * output still runs with the old timing. One line is only rounding (video_big_vtot) */
        if ((uint16_t)(match_vtot - cur_vtot + 1u) > 2u) gl_input_moved();
        gl_e = (int16_t)(gl_now - gl_t_in);
        if (GL_BIG && !par_slide) rd_start();
        /* gl_slot is 0 while match_cad is new and gl_setup() hasn't run for it: an input re-check can come in between */
        corr = gl_error((match_cad && gl_slot) ? gl_cadence() : gl_dbg_tgt);
        if (GL_BIG) rd_check(corr);
        if (vid_dbg_frc_big && !gl_first && !par_slide && (corr < -(int16_t)gl_dbg_max
            || (match_n == 1u && gl_e > (int16_t)(gl_p >> 2) && (int16_t)(gl_e - gl_last) > (int16_t)MS(2u)))) {
            gl_first = 1u;                   /* the whole error at once */
            if (GL_FAST && ++gl_dbg_slips >= GL_SLIPS_MAX) {
                /* The host is too slow. This frame is still read as it is, and then the blanking lasts until the
                 * new timing is set */
                gl_leave_60 = 1u;
                gl_arm(VTOT_MAX);
                return;
            }
        }
        /* Up to 1080p with low latency an early output is close to the start of the input frame, where it tears, or shows
         * an older frame. In small steps it stayed there for many frames (30 of 960 torn with audio and status reads) */
        if ((frc_low_latency || gl_behind) && !vid_dbg_frc_big && !par_slide && !match_cad && gl_e < -GL_EARLY) gl_first = 1u;
        gl_last = gl_e;
        /* Not a slide, and over 1080p only a frame that is read in two speeds or fast */
        if (par_dbg_ok && !gl_first && !par_slide && (!GL_BIG || rd_state == RD_RUNS)) {
            par_cls[par_i] = PAR_BASE;
            par_due = 1u;
        }
        if (gl_settle) {
            gl_settle--;
            corr = 0;
        } else {
            room = gl_room();
            if (gl_first || gl_catch) {
                if (!vid_dbg_frc_big) gl_settle = gl_dbg_settle;
                gl_jumped = 2u;
                gl_dbg_jumps++;
                if (corr > room) {
                    if (gl_first) {
                        corr = gl_error_wait();
                        par_soon = 1u;       /* may be the other copy now */
                    } else {
                        corr = room;
                    }
                }
                gl_first = 0u;
                gl_catch = 0u;
            } else {
                corr = gl_step(corr, room);
            }
        }
        gl_e >>= 3;
        gl_dbg_log[gl_dbg_log_i] = (gl_e > 127) ? 127 : (gl_e < -127) ? -127 : (int8_t)gl_e;
        gl_dbg_log_i = (gl_dbg_log_i + 1u) & 31u;
    }
    if (par_slide) corr = par_step(0u);      /* open loop: the steps are exact */
    else if (par_dbg_ok) corr += par_step((!gl_settle && par_cls[par_i] == PAR_BASE) ? 1u : 0u);
    gl_dbg_corr = (int8_t)corr;
    corr = (int16_t)cur_vtot - corr;
    rd_vt = (corr > (int16_t)VTOT_MAX) ? VTOT_MAX : (uint16_t)corr;
    rd_fast = 0u;
    gl_arm(rd_vt);
}

/*
 * From 50 or 60 to 30 fps in a running stream, for a host that is too slow, without a damaged frame: after the last
 * line of a frame (its USB frame ends) and before the next one, which waits meanwhile (gl_on_output() made this one 4095
 * lines long). The clocks of the SDRAM and the USB bus stay as they are, they can only change at a start.
 */
__xdata uint8_t gl_leave_60;
void video_leave_60(void) {
    static __xdata uint16_t t_out, line;
    if (gl_now - gl_t_out < MS(8u)) {        /* no read takes less */
        rd_frm = XREG(REG_USB_FRAME);
        return;
    }
    if (gl_now - gl_t_out > MS(40u)) gl_leave_60 = 2u;       /* the host stopped reading: the time below would wrap */
    if (XREG(REG_USB_FRAME) == rd_frm) return;
    handover_stop();                         /* the read gets slower than USB */
    t_out = gl_t_out;
    line = gl_line4;
    if (rd_htot < RD_HTOT_SAFE) rd_htot = RD_HTOT_SAFE;
    /* The next frame starts in any phase, also just before an input frame, which would tear it at the top. So nothing
     * new gets into the buffer until then */
    REG_FRC_MODE |= FRC_MODE_FREEZE;
    rd_state = RD_HELD;
    rd_left = 0u;
    rd_t1 = gl_now + (gl_p << 1);
    gl_first = 1u;
    big_60_off = 1u;                         /* 30 fps, until the host opens the next stream */
    video_update_framerate();
    (void)gl_avi_event();                    /* that took ~5 ms: an input VSYNC in it has no time */
    /* End this frame now: never below the current line (see above), and it can't have counted more than this */
    gl_time();
    t_out = ((uint16_t)(gl_now - t_out) << 1) / (line >> 1) + 8u;
    gl_arm((gl_leave_60 == 2u || t_out > VTOT_MAX) ? VTOT_MAX : t_out);
    gl_leave_60 = 0u;
}

/*
 * An input event is not where gl_p puts it: the source changes its rate, or its signal has just come back. The output is off
 * by as much, in every frame until gl_p follows (0.2 to 0.3 s, hdmirx_poll_framerate), or until the steps have made up for
 * it. The host has no part in that, but all three counts of what it was late took it for slow, and the stream went on at a
 * lower rate or with a slower read until the next start (60 -> 50 Hz: 25 fps in 12 of 24 streams). So they start again. The
 * same when gl_p is new and the output timing isn't, see gl_on_output()
 */
#define GL_MOVED_MIN 256u                /* 0.5 ms. A steady input stays below 0.25, also with nonstop status reads */
static void gl_input_moved(void) {
    gl_dbg_slips = 0u;
    rd_dbg_slow = 0u;
    gl_dbg_behind = 0u;
}

/* Main loop, every pass */
void video_genlock_poll(void) {
    uint8_t a, b, in, late;
    uint16_t gap;
    if (!video_streaming || !gl_dbg_on || !match_n || !(vid_dbg_frc_big || match_gl)) {
        rd_restore();
        if (low_next) video_low_apply(low_next & 1u);
        if (gl_dbg_state) {
            gl_dbg_state = 0u;
            if (video_streaming) gl_arm(cur_vtot);   /* back to the nominal frame length */
        }
        return;
    }
    if (!gl_dbg_state) {
        gl_dbg_state = 1u;
        gl_settle = 0u;
        gl_first = 1u;
        gl_catch = 0u;
        gl_leave_60 = 0u;
        gl_cnt = 0u;
        gl_dbg_slips = 0u;
        gl_dbg_behind = 0u;
        gl_jumped = 1u;                      /* the time up to the first output VSYNC is no frame */
        par_reset();
        par_place();
        gl_setup();
        rd_restore();
        rd_fast = 0u;
        rd_dbg_slow = 0u;
        rd_dbg_now = (cur_is_mjpeg || big_slow) ? 2u : rd_dbg_div;
        (void)gl_avi_event();                /* forget the ones from before the stream */
        gl_no_avi = GL_AVI_MAX;
        gl_age = 0u;
        gl_e0 = XREG(HDMI_MD_FRAME_TICKS); gl_e1 = XREG(HDMI_MD_FRAME_TICKS + 1u);
        gl_time();
        gl_t_in = gl_now;
        gl_t_out = gl_now;
        gl_arm(cur_vtot);
        return;
    }
    /* Both events are seen only when this pass runs, so each one happened somewhere between
     * the previous pass and now. A long gap (an EP0/HID request, a 10 Hz HDMI poll) makes its
     * time unknown: a host polling HID registers at 1440p30 gave readings late by ms, which
     * the genlock took as phase errors and "corrected" with one-frame jumps (45 frames of
     * 50 ms in 300). Such events only re-arm; they don't move the phase. */
    gap = gl_uf;
    gl_time();
    gap = (gl_uf - gap) & 0x1FFFu;                          /* uframes */
    if (gap > gl_dbg_gap_max) gl_dbg_gap_max = (gap > 255u) ? 255u : (uint8_t)gap;
    late = (gap > gl_dbg_late);
    if (gap > GL_GAP_MAX) {                  /* the times below have wrapped */
        rd_restore();
        gl_dbg_state = 1u;
    }
    /* 0xE160 only counts when no InfoFrame came for GL_AVI_MAX periods */
    in = gl_avi_event();
    if (in) gl_no_avi = 0u;
    a = XREG(HDMI_MD_FRAME_TICKS);
    b = XREG(HDMI_MD_FRAME_TICKS + 1u);
    if (a != gl_e0 || b != gl_e1) {
        gl_e0 = a; gl_e1 = b;
        if (gl_no_avi >= GL_AVI_MAX) in = 1u;
    }
    if (in) {
        gl_dbg_in_ev++;
        if (late) {
            gl_dbg_late_in++;                /* keep the older event: the phase is mod P */
        } else {
            /* The time since the last one is about 0 or a period */
            if ((uint16_t)(gl_now - gl_t_in - GL_MOVED_MIN) < (uint16_t)(gl_p - 2u * GL_MOVED_MIN)) gl_input_moved();
            gl_t_in = gl_now;
            gl_age = 0u;
            gl_dbg_state = 2u;
        }
    }
    /* Keep it the last input VSYNC, whether that gave an event or not */
    while ((uint16_t)(gl_now - gl_t_in) >= gl_p) {
        gl_t_in += gl_p;
        if (gl_no_avi < GL_AVI_MAX) gl_no_avi++;
        if (gl_age < GL_AGE_MAX) gl_age++;
    }
    /* Up to 1080p a new latency setting: in the input's blanking, see video_set_low_latency() */
    if (low_next && !GL_BIG && !late && gl_dbg_state == 2u && (uint16_t)(gl_now - gl_t_in) < LOW_SPAN) {
        video_low_apply(low_next & 1u);
    }
    if (rd_state) rd_poll();
    if (gl_due && !rd_state) {
        gl_due = 0u;
        gl_setup();
        return;                              /* that took ms: an output VSYNC in it is late, which the next pass sees */
    }
    if (par_due) par_wait();
    if (par_dbg_ok) par_poll();
    if (!(XREG(REG_TG_LATCH_ADDR) & 0x01u)) {
        gl_dbg_out_ev++;
        if (rd_state == RD_FAST) rd_dbg_late++;
        if (rd_state == RD_PROBE_SLOW) gl_catch = 1u;   /* a probe ends PAR_LATE late: catch up at once */
        /* A hold goes on with match_cad (it is about the frame after the next) and after a switch to 30 fps (gl_first) */
        if (!(rd_state == RD_HELD && gl_first) && !(rd_state >= RD_HOLD && match_cad)) rd_restore();
        if (low_next && (GL_BIG || gl_dbg_state != 2u || ((low_next += LOW_STEP) & LOW_LIMIT))) {
            /* First, and enough for one pass: serve USB before the next one */
            rd_restore();
            par_skip();
            gl_t_out = gl_now;
            video_low_apply(low_next & 1u);
            gl_arm_late(0u, gap);
            return;
        }
        gl_watch_host();
        gl_t_out = gl_now;
        if (!(gl_cnt & 63u)) gl_due = 1u;
        if (!(gl_cnt & 15u) && gl_dbg_slips) gl_dbg_slips--;
        gl_cnt++;
        par_next_frame(late);
        if (late && !(match_n == 1u && (vid_dbg_frc_big || match_cad) && gap <= GL_LATE_60)) {
            gl_dbg_late_out++;
            gl_arm_late(par_slide ? par_step(0u) : 0, gap);
        } else {
            gl_on_output();
        }
    }
}

/* The read clock of a > 1080p stream after a change of the latency setting or for a slow USB host. Runs at
 * the output VSYNC (video_low_apply). The frame period stays, so vtot follows from it. Not
 * video_compute_matched_timing() or video_update_framerate(): they take several ms, and during a fast read
 * that overflowed the DWC3 event buffer (64 events, ~12 per ms), which stopped USB until the next replug */
static __xdata uint8_t  big_div;         /* the values for that VSYNC */
static __xdata uint16_t big_htot, big_vtot;

/* vtot for the same frame period with 0xF006 = big_div, 0 = too many lines, as in
 * video_compute_matched_timing() */
static void video_big_vtot(void) {
    big_htot = (big_div == 1u) ? rd_htot : vid_dbg_big_htot;
    match_tmp = div_round(match_num, (uint16_t)(big_div + 1u) * big_htot);
    big_vtot = (match_tmp > VTOT_MAX) ? 0u : (uint16_t)match_tmp;
}

/* Before that VSYNC: the divisions. big_div = 0: nothing to change */
static void video_big_calc(void) {
    big_div = video_big_fast_base();
    if (!big_div) big_div = vid_dbg_big_div;
    if (big_div != cur_f006 || (big_div == 1u && rd_htot != cur_htot)) {
        match_num = cur_f006 + 1u;
        match_num *= cur_htot;
        match_num *= cur_vtot;
        video_big_vtot();
        if (!big_vtot && big_div == 1u) {
            big_div = 2u;
            video_big_vtot();
        }
        if (big_vtot && (big_div != cur_f006 || big_htot != cur_htot)) return;
    }
    big_div = 0u;
}

/* At the VSYNC, before anything else: the registers have to change in the blanking (0.28 ms at 240 MHz),
 * later in the frame the switch made it a bad one */
static void video_big_clock(void) {
    video_timing_forget();
    if (!video_streaming || !big_div) return;
    XREG(REG_PCLK_DIV) = big_div;                  /* VPLL: 320 MHz for all of them */
    if (big_htot < cur_htot) {
        cur_htot = big_htot;
        rd_long_line();
    } else {
        cur_htot = big_htot;
        XREG16(REG_TG_HTOT) = cur_htot;
    }
    match_f006 = big_div;
    match_htot = big_htot;
    match_vtot = big_vtot;
    cur_f006 = big_div;
    cur_vtot = big_vtot;
    big_div = 0u;
}

static void video_low_apply(uint8_t enabled) {
    low_next = 0u;
    if (GL_BIG) video_big_clock();
    if (!enabled && frc_low_latency) par_reset();   /* no more steps of a running slide or probe */
    gl_cnt = 0u;
    if (!enabled) rd_dbg_ok = 0u;            /* no fast read after a late VSYNC (rd_start_late) */
    frc_low_latency = enabled;
    video_apply_frc_drop();
    if (!vid_dbg_frc_big) low_retime = 1u;   /* maybe another read speed or a cadence; done by the ~10 Hz poll */
}

/* With the genlock running the setting changes between two frames: in the middle of one, the FRC would start or stop
 * dropping input frames under the read. Over 1080p that is at the next output VSYNC. Up to 1080p it is in the input's
 * blanking (LOW_SPAN), because in about half of the streams the FRC goes on writing in the other buffer at once: both
 * then held parts of two frames (1080p60, low -> tearfree: up to two damaged frames at every switch). The output is
 * between two pictures then, too, or in the bar above it. Such a stream still shows the picture before once more.
 * A main loop that never comes by at the right time (a host that asks all the time) gets it at an output VSYNC */
static void video_set_low_latency(uint8_t enabled) {
    enabled = enabled ? 1u : 0u;
    if (video_streaming) {
        if (GL_BIG) {
            uint8_t old = frc_low_latency;
            frc_low_latency = enabled;       /* for this setting */
            video_big_calc();
            frc_low_latency = old;
        }
        if (gl_dbg_state) {
            low_next = LOW_WAITS | enabled;
            return;
        }
    }
    video_low_apply(enabled);
}

void video_set_latency(uint8_t mode) {
    lat_extreme = (mode == VID_LAT_EXTREME);
    video_set_low_latency(mode);
}

uint8_t video_get_latency(void) {
    return lat_extreme ? VID_LAT_EXTREME : video_get_low_latency();
}

uint8_t video_get_low_latency(void) {
    return low_next ? (low_next & 1u) : frc_low_latency;
}

/* First-copy search (par_*): off = keep the copy of a 30 fps game the stream started with */
void video_set_first_copy(uint8_t enabled) {
    enabled = enabled ? 1u : 0u;
    if (enabled != par_dbg_on) par_reset();
    par_dbg_on = enabled;
    if (!enabled) par_dbg_ok = 0u;           /* on: within 64 frames */
}


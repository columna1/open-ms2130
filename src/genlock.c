/* SPDX-License-Identifier: MIT */
/*
 * Genlock: keeps the output VSYNC in phase with the input. With it: the search for the first copy of
 * 30 fps games (par_*), the two-speed read (rd_*) and the switch of the latency setting
 */
#include "video.h"
#include "video_int.h"
#include "hw.h"
#include "ms2130_regs.h"
#include "dwc3.h"
#include "hdmirx.h"
#include "usb_hid.h"

static void video_big_calc(void);
static void video_low_apply(uint8_t enabled);

static __xdata uint8_t gl_cnt;           /* output frames; the genlock redoes its slow math at 0, 64, ... */
static __xdata uint8_t low_next;          /* 0x80 | setting that waits for the next output VSYNC */
__bit low_retime;  /* the latency setting changed the timing of a running <= 1080p stream */

/*
 * Genlock for the one-buffer (> 1080p) modes. The input writes the buffer at the input rate
 * (2560 px in 16.2 ms at 1440p60) while the output reads it 1:1 at 120 MHz (31.6 ms). A
 * frame is whole only if the read of line 0 starts after the write of line 0 and less than
 * ~1.2 ms later (then the next input frame never overtakes the read). The output timing is
 * locked to n input periods (video_compute_matched_timing), and this keeps the phase (with n >= 2 the
 * next input frame is kept out of the buffer, so there only the start counts, see rd_hold):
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
 * Per output VSYNC, d = time since the last input event modulo the input period P is
 * compared with gl_dbg_target / 256 * P. vtot is written with the re-arm right after VSYNC
 * (a vtot below the current line count would run the counter to 65535: ~1.5 s frozen frame):
 *   - error within gl_dbg_big lines: changed by error / (2 lines), at most gl_dbg_max;
 *   - larger (lock-in, a source hiccup): one frame changed by the whole error, shorter if
 *     the blanking allows (vtot >= height + 24), up to three such frames in a row for an
 *     output that is a bit late, else longer up to the next input frame;
 *     then gl_dbg_settle frames without corrections while it takes effect. With only the
 *     proportional step the tear swept the picture for ~20 frames after every start.
 * The read must not start before the write: at 1440p60 -> 30 targets from 0 on are tear-free, up to
 * 224 with one speed (rd_hold), 255 and less tear at the top. The phase came at most 0.16 ms early. An input that
 * writes the frame slower than the output reads it (1440p30 1:1) adds twice the difference to the
 * target (gl_dbg_slow), so the read still ends behind the write. Input events
 * older than 32 periods are not used (nominal vtot until the next one).
 */
__xdata uint8_t  gl_dbg_on = 1u;          /* 0 = off: the output free-runs at nominal vtot */
__xdata uint8_t  gl_dbg_target = 8u;      /* output VSYNC phase target, 1/256 input period */
__xdata uint8_t  gl_dbg_max = 16u;        /* largest proportional vtot correction (lines) */
__xdata uint8_t  gl_dbg_big = 8u;         /* larger errors (lines) are corrected in one frame */
__xdata uint8_t  gl_dbg_settle = 2u;      /* frames without corrections after that */
__xdata uint8_t  gl_dbg_jumps;       /* one-frame corrections (wrap-around) */
__xdata uint8_t  gl_dbg_outliers;    /* big errors ignored as single readings (wrap-around) */
__xdata uint16_t gl_dbg_slow;        /* extra target: 2 x (input write - output read time), 1/64 uframe */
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
/* The genlock armed 0xF620 since the watchdog did: a set bit at the next watchdog check is
 * then that arm waiting for VSYNC, not a stall (it reset the bridge: short frame, phase jump) */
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
static __xdata uint16_t gl_raw;           /* input pixel clock, hdmirx_get_pixclk_raw() */
static __xdata uint8_t  gl_e0, gl_e1, gl_settle, gl_big;
static __xdata uint16_t gl_goal;          /* output VSYNC after the input VSYNC (> 1080p), 1/64 uframe */
static __bit gl_due;  /* gl_big_setup() has to run */
static __bit gl_big_ok;
static __bit gl_first;  /* no big correction yet since the start */
static __bit gl_new_in;  /* an input event since the last big error was noted */

static void gl_time(void) {
    gl_uf = (uint16_t)dwc3_reg_read(DWC3_DSTS) >> 3;
    gl_now = gl_uf << 6;
}

/* 1 = an AVI InfoFrame arrived since the last call (0xEF80 bit 18, cleared through 0xEF88) */
static uint8_t gl_avi_event(void) {
    (void)XREG(0xEF80);                      /* byte 0 latches the word */
    if (!(XREG(0xEF82) & 0x04u)) return 0u;
    XREG(0xEF88) = 0u;
    XREG(0xEF89) = 0u;
    XREG(0xEF8A) = 0x04u;
    XREG(0xEF8B) = 0u;                       /* the last byte writes the word */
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
 *   - probe: the last part of one output frame is read at half the pixel clock, so that it ends
 *     PAR_LATE after its period. Works at any read clock. The next frame starts late by that much
 *     and the genlock catches up in its blanking;
 *   - compare line PAR_LINE: PROBE (frame N + 1) with the next frame (N + 2), which are
 *     consecutive input frames. Equal although the picture moves (previous frame against next
 *     frame, N - 2 and N + 2) = N + 1 and N + 2 are a pair, so we take second copies;
 *   - after par_dbg_need of those in a row (film, A A A B B, gives at most three), slide the read one input period earlier, all
 *     the blanking per frame (~14 frames). The frame being overtaken is the same picture, so
 *     this shows no tear and loses no frame (one longer frame would drop a game frame).
 * On the first copy N + 1 is the same picture as N, so probing can't be seen. With 60 fps
 * content the bottom ~70 lines of a probe frame are one input frame newer.
 * Only YUY2 (a JPEG's last bytes can't be compared like this), only n = 2, and only with the
 * low-latency setting: tear-free lets the FRC drop the frames a probe has to see.
 */
#define PAR_N      64u                        /* samples: luma every 40 px of one line */
#define PAR_LINE   1437u
/* Where that line is: payloads carry 30720 - 12 bytes and every frame starts in half 0, so
 * payload 239 in half 1 has lines 1433..1439 (seen there in 5 of 5 stream starts) */
#define PAR_OFFS   ((uint16_t)(12uL + PAR_LINE * 5120uL - 239uL * 30708uL))
#define PAR_NONE   0u                         /* phase unknown or not sampled */
#define PAR_BASE   1u
#define PAR_PROBE  2u
__xdata uint8_t  par_dbg_on = 1u;             /* 0 = keep whichever copy the lock-in found (HID_CFG_FIRST_COPY) */
__xdata uint8_t  par_dbg_need = 5u;           /* second-copy results in a row before a slide */
__xdata uint8_t  par_dbg_hneed = 4u;          /* the same after a first hint (below). With 3, film slid in 6
                                               * of 40 stream starts, with 4 in 2 */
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
__xdata uint16_t par_dbg_adj;            /* last SAD, N + 1 against N + 2 */
__xdata uint16_t par_dbg_mot;            /* last SAD, N - 2 against N + 2 */
__xdata uint8_t  par_dbg_wrong;          /* second-copy results in a row */
__xdata uint8_t  par_dbg_probes;         /* probes started (wrap-around) */
__xdata uint8_t  par_dbg_second;         /* results: second copy (wrap-around) */
__xdata uint8_t  par_dbg_other;          /* results: first copy or 60 fps content */
__xdata uint8_t  par_dbg_still;          /* results: no motion in the line */
__xdata uint8_t  par_dbg_slides;         /* slides to the first copy (wrap-around) */
__xdata uint8_t  par_dbg_missed;         /* frames whose end was seen too late to read the line */
__xdata uint8_t  par_dbg_ok;             /* 1 = the input timing allows probing */
static __xdata uint8_t  par_buf[3][PAR_N];
static __xdata uint8_t  par_cls[3];           /* PAR_* of the frame in each slot */
static __xdata uint8_t  par_i;                /* slot of the frame being output */
static __xdata uint8_t  par_cmp = PAR_N;      /* next sample to compare; PAR_N = idle */
#define PAR_LATE     307u                     /* 0.6 ms, 1/64 uframe */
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
static __xdata uint8_t  par_need;             /* par_dbg_need or par_dbg_hneed */
__xdata uint8_t  rd_state;        /* 1 = N running, 2 = N + 1 will be kept out, 3 = fast;
                                               * probe frame: 4 = not slowed down yet, 5 = slow;
                                               * one speed: 6 = N running, 7 = the next ones are kept out */
static __xdata uint16_t gl_t_out;             /* time of the last output VSYNC */
static __bit par_trip;  /* the comparison is a probe result, not just two frames */
static __xdata uint16_t par_last;             /* last SAD of two output frames in a row (motion) */
static __xdata uint16_t par_slide;            /* lines left to slide */
static __xdata uint16_t par_room;             /* most lines a frame can lose */
static __xdata uint16_t par_src, par_dst;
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
    par_rep = 0u;
    par_hold = 0u;
    par_hold_len = PAR_HOLD_MIN;
    par_last = 0u;
    par_slide = 0u;
    par_dbg_wrong = 0u;
    par_dbg_ok = 0u;
}

/* PAR_N bytes from USB SRAM, every 80th from par_src, to XDATA par_dst (~0.2 ms; C would take
 * several times that, and the line is only there for ~0.6 ms) */
static void par_sample(void) __naked {
    __asm
        mov     dptr,#_par_src
        movx    a,@dptr
        mov     r6,a
        inc     dptr
        movx    a,@dptr
        mov     r7,a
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
        add     a,#80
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

/* A comparison is complete */
static void par_eval(void) {
    if (!par_trip) {
        /* Two output frames in a row: the same picture again, after motion? */
        if (par_last >= par_dbg_min && par_dbg_mot <= (par_last >> 4)) par_rep = 1u;
        par_last = par_dbg_mot;
        return;
    }
    par_last = par_dbg_mot >> 1;                 /* over two output frames */
    if (par_dbg_mot < par_dbg_min) {
        par_dbg_still++;
        if (!par_dbg_wrong) par_soon = 0u;
    } else if (par_dbg_adj <= (par_dbg_mot >> 4)) {
        /* 60 fps motion gives at least about a quarter: one frame step against four */
        par_dbg_second++;
        if (!par_soon) par_found = 1u;
        par_soon = 1u;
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

/* Read the line of the frame in the current slot. It stays there from the end of the read until ~0.4 ms
 * (at 240 MHz) after the next output VSYNC: 20 blank lines, the other half, then up to this line */
static void par_grab(void) {
    uint8_t a, b;
    par_due = 0u;
    par_src = DWC3_DMA_VID_BUF1 + PAR_OFFS;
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
    uint8_t f = XREG(0xF1AC);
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
            par_cls[par_i] = PAR_NONE;
            par_due = 0u;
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
        if (par_hold_len == PAR_HOLD_MIN) par_need = par_dbg_hneed;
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
    rd_state = 4u;                           /* N + 1 has to be written: no freeze */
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
static __xdata uint16_t rd_t0;                /* output VSYNC, then (state 2) end of the read */
static __xdata uint16_t rd_t1;                /* states 1, 2: when N is complete, 3: switched at */
static __xdata uint16_t rd_t2;                /* state 3: when to switch back */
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
    rd_near = ((uint16_t)gl_e < (gl_p >> 2));
    rd_t0 = gl_now;
    rd_t1 = gl_now + gl_p - (uint16_t)gl_e;  /* the next input VSYNC: N is complete */
    rd_state = 0u;
    if (rd_dbg_ok && rd_near) {
        rd_state = 1u;
    } else if (match_n >= 2u) {
        rd_state = 6u;
        rd_left = match_n - 2u;
        /* A bit early: N is about to start, too late to keep it out. It is the one to show */
        if (gl_p - (uint16_t)gl_e < RD_LATCH) rd_t1 += gl_p;
    }
}

static void rd_base_clock(void) {
    XREG(0xF006) = cur_f006;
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

static void rd_restore(void) {
    if (rd_state == 3u) rd_base_clock();     /* before the writer may run again */
    if (rd_state == 5u) XREG(0xF006) = cur_f006;
    if (rd_state >= 2u) REG_FRC_MODE &= (uint8_t)~0x08u;
    rd_state = 0u;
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

/* State 1: keep N + 1 out of the buffer */
static void rd_freeze(void) {
    /* After a long main loop pass it can be too late for N + 1, and then the fast read would run
     * next to its write. Read this frame at the base clock instead (the bit takes effect
     * at an input VSYNC, and rd_t1 is only known to ~0.25 ms) */
    if (PASSED(rd_t1 - RD_LATCH)) {
        rd_restore();
        par_cls[par_i] = PAR_NONE;           /* may end with N + 1 */
        return;
    }
    REG_FRC_MODE |= 0x08u;
    rd_state = 2u;
    rd_setup();
}

/* State 2, N is complete: read the rest fast */
static void rd_go_fast(void) {
    uint16_t left = rd_t0 - gl_now;          /* time left at the base clock */
    uint16_t vt;
    if (left & 0x8000u) {                    /* already read */
        rd_restore();
        return;
    }
    rd_state = 3u;
    rd_dbg_frames++;
    if ((rd_dbg_mode & 0x02u) && rd_dbg_now < cur_f006) {
        rd_fast = 1u;
        /* vtot: more than the lines it can gain in 8192/65536 x rd_k, and RD_SPARE. If a long main loop pass
         * delays the switch back, the output VSYNC then waits (~10 ms) instead of starting the next
         * frame at the fast clock, next to the write of N + 2 */
        vt = (rd_k >> 3) + rd_vt + RD_SPARE;
        gl_arm((vt > 4095u) ? 4095u : vt);
        if (rd_dbg_now == 1u) {
            /* High byte first: this is inside the picture, and the low one first made 2636 -> 3350 (0x0A4C ->
             * 0x0D16) pass through 0x0A16 = 2582. A pixel counter already past that ran on (see
             * rd_long_line): a few incomplete or wrong frames in 230 */
            XREG(REG_TG_HTOT + 1u) = (uint8_t)(rd_htot >> 8);
            XREG(REG_TG_HTOT) = (uint8_t)rd_htot;
        }
        XREG(0xF006) = rd_dbg_now;
        left = (uint16_t)(((uint32_t)left * rd_f) >> 8);
    }
    rd_t1 = gl_now;
    rd_t2 = gl_now + left + 128u;            /* the read should end then, + 0.25 ms */
    rd_frm = XREG(0xF1AC);
}

/* State 3, the read should be over: back to the base clock */
static void rd_go_back(void) {
    uint8_t long_line = 0u;
    uint16_t vt;
    if (rd_fast) {
        /* A host stall delays the end by a few ms, and a long line (rd_long_line) inside the picture
         * added data to the frame (2 in 1000 marked bad): wait for the end of the USB frame */
        if (rd_dbg_now == 1u) {
            if (XREG(0xF1AC) != rd_frm) long_line = 1u;
            else if (!PASSED(rd_t3)) return;
            else rd_dbg_forced++;            /* N + 2 is about to start */
        }
        gl_time();
        XREG(0xF006) = cur_f006;
        if (long_line) rd_long_line();
        else XREG16(REG_TG_HTOT) = cur_htot;
        vt = rd_vt + (uint16_t)(((uint32_t)(uint16_t)(gl_now - rd_t1) * rd_k) >> 16);
        if (long_line) vt -= rd_dbg_long;
        /* A very long main loop pass: a vtot below the current line would freeze the output for 180 ms */
        if (PASSED(rd_t3 + MS(1u))) vt += 150u;
        gl_arm(vt);
    }
    REG_FRC_MODE &= (uint8_t)~0x08u;
    rd_state = 0u;
}

/* State 4: slow down for the end of a probe frame */
static void rd_probe(void) {
    rd_state = 0u;
    if (gl_now - gl_t_out - par_t > 128u) {  /* > 0.25 ms late (a long main loop pass): no probe */
        par_cls[par_i] = PAR_NONE;
        par_due = 0u;
        return;
    }
    XREG(0xF006) = (uint8_t)(cur_f006 << 1) | 1u;            /* half the clock */
    gl_arm(cur_out_h + 28u);
    rd_state = 5u;
}

/* States 6 and 7 */
static void rd_hold(void) {
    if (rd_state == 6u) {
        if (!PASSED(rd_t1 - gl_p + RD_THAW_AT)) return;      /* N may not have started yet */
        rd_state = 0u;
        if (PASSED(rd_t1 - RD_LATCH)) return;    /* too late (a long main loop pass) */
        REG_FRC_MODE |= 0x08u;
        rd_state = 7u;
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
    if (rd_state >= 6u) {
        rd_hold();
    } else if (rd_state == 1u) {
        if (gl_now - rd_t0 >= RD_FREEZE_AT) rd_freeze();
    } else if (rd_state == 2u) {
        if (PASSED(rd_t1)) rd_go_fast();
    } else if (rd_state == 3u) {
        if (PASSED(rd_t2)) rd_go_back();
        /* N + 1 is being skipped: let the next one in again. Takes effect at its start */
        else if (gl_now - rd_t1 > RD_THAW_AT) REG_FRC_MODE &= (uint8_t)~0x08u;
    } else if (rd_state == 4u) {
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
        rd_htot = RD_HTOT_SAFE;              /* the first step: a bit slower at the same clock */
        if (cur_f006 != 1u) return;          /* only the second part of the read uses it */
        video_big_calc();
        low_next = 0x80u | frc_low_latency;
        return;
    }
    if (cur_f006 == 1u) {
        big_slow = 1u;
        rd_dbg_now = 2u;                     /* nor a faster second part */
        video_big_calc();
        low_next = 0x80u | frc_low_latency;  /* new timing at the next VSYNC */
        return;
    }
    rd_dbg_now++;
}

/* A late output event (nominal vtot): the measured phase is useless for the genlock, but good
 * enough to place the switch, which only needs the input VSYNC. Not if this is a probe or
 * slide frame, or so late that it could be one */
static void rd_start_late(void) {
    if (par_slide || gl_dbg_state != 2u || gl_age >= GL_AGE_MAX) return;
    gl_e = (int16_t)(gl_now - gl_t_in);
    rd_start();
    rd_vt = cur_vtot;
    rd_fast = 0u;
}

/* P: 24 MHz ticks / 3000 = uframes, x 64. Line: htot x (div + 1) / 480 MHz, same units */
static uint32_t gl_out_lines(uint16_t n) {
    return (uint32_t)n * cur_htot * (uint16_t)((cur_f006 + 1u) << 1) / 1875uL;
}

/* Most lines the next frame can lose. From cur_vtot every time: the latency setting changes it in a
 * running stream, and a vtot below the picture freezes the output (see above) */
static int16_t gl_room(void) {
    return (int16_t)(cur_vtot - cur_out_h - 24u);
}

static void gl_period(void) {
    gl_p = (uint16_t)((match_in.tin << 3) / 375uL);
    if (gl_p == 0u) gl_p = 0xFFFFu;          /* can't be (match_n is 0 then), but it would hang the poll */
    gl_line = (uint16_t)gl_out_lines(1u);
    if (gl_line == 0u) gl_line = 1u;
}

/* One input line x n, 1/64 uframe: pixel clock = gl_raw x 375/64 kHz; 32768/375 ~ 437/5. (/ 4 and x 4:
 * 2160 lines of 5500 pixels (4K24) x 437 is more than 32 bits) */
static uint32_t gl_in_lines(uint16_t n) {
    return ((((uint32_t)n * hdmirx_get_input_htot()) >> 2) * 437uL / gl_raw << 2) / 5uL;
}

/* What gl_on_output() needs of the input and output timing. ~10 slow divisions (~2 ms), so not at the output
 * VSYNC but late in a frame, every 64 frames and after a change (gl_due): the DWC3 event buffer overflows after
 * ~5 ms without usb_hid_poll() in a fast read */
static void gl_big_setup(void) {
    uint16_t iw, ih;
    usb_hid_drain();
    gl_period();
    /* An input slower to write the frame than the output reads it (1440p30: 32.6 vs 31.6 ms)
     * needs the read to start later, else it overtakes the write. Twice the difference: with
     * 1x (0.81 ms at 1440p30 CVT-RB) the tear edge was only ~0.5 ms below the target, while
     * targets up to half a period later were all clean (300 frames each). */
    gl_dbg_slow = 0u;
    par_dbg_ok = 0u;
    rd_dbg_ok = 0u;
    par_room = (uint16_t)gl_room();
    gl_goal = (uint16_t)(((uint32_t)gl_p * gl_dbg_target) >> 8);
    gl_raw = hdmirx_get_pixclk_raw();
    if (!gl_raw || !hdmirx_get_input_size(&iw, &ih)) return;
    gl_e = (int16_t)gl_in_lines(ih) - (int16_t)gl_out_lines(cur_out_h);
    if (gl_e > 0 && gl_e < (int16_t)(gl_p >> 2)) gl_dbg_slow = (uint16_t)(gl_e << 1);
    /* Output phase (from the target) from which the last line shows input frame N + 1:
     * P + (write time - read time). Positive = N is complete before the read ends */
    gl_e += (int16_t)(gl_p - gl_goal);
    gl_goal += gl_dbg_slow;
    if (frc_low_latency && match_n >= 2u && usb_hid_is_superspeed()
        && ih == cur_out_h && cur_out_w == 2560u && gl_e > (int16_t)(gl_p >> 6)) {
        rd_dbg_ok = rd_dbg_mode;
        /* Lines x at the base clock and the others at half of it give the output period
         * + PAR_LATE. ~60 Hz inputs only (gl_p: 17.6 ms) */
        par_sw = (cur_out_h + 28u) * 2u - cur_vtot - PAR_LATE / gl_line;
        if (par_dbg_on && match_n == 2u && !cur_is_mjpeg && gl_p < 9000u
            && par_sw < cur_out_h) par_dbg_ok = 1u;
        par_t = (uint16_t)gl_out_lines(par_sw);
    }
}

/* The input period or the output timing changed in a running stream. At once and not at the next output
 * VSYNC: with match_n = 2 and the period of a 30 Hz input, rd_hold kept every frame of a 60 Hz one out of
 * the buffer, and the picture stood still until the slow math ran again (up to 64 frames) */
void video_genlock_retime(void) {
    gl_cnt = 0u;
    if (!gl_dbg_state) return;               /* the start does it */
    if (vid_dbg_frc_big) gl_big_setup();
    else gl_period();                        /* the rest at the next output VSYNC (gl_cnt) */
}

/* gl_e = output VSYNC against the target (after the last input VSYNC), within half a period of it.
 * Returns the error in lines, + = late */
static int16_t gl_error(uint16_t goal) {
    gl_e -= (int16_t)goal;
    if (gl_e > (int16_t)(gl_p >> 1)) gl_e -= (int16_t)gl_p;
    else if (gl_e < -(int16_t)(gl_p >> 1)) gl_e += (int16_t)gl_p;
    gl_dbg_err = gl_e;
    return gl_e / (int16_t)gl_line;
}

/* The same error, but waiting for the next input frame instead of catching up */
static int16_t gl_error_wait(void) {
    return (gl_e - (int16_t)gl_p) / (int16_t)gl_line;
}

/* The proportional step: half of the error, at most lo lines longer or hi shorter */
static int16_t gl_step(int16_t corr, int16_t hi) {
    corr >>= 1;
    if (corr > hi) corr = hi;
    if (corr < -(int16_t)gl_dbg_max) corr = -(int16_t)gl_dbg_max;
    return corr;
}

static void gl_on_output(void) {
    int16_t corr = 0;
    int16_t room = gl_room();
    uint8_t big = gl_dbg_big;
    if (cur_f006 == 1u) big <<= 1;           /* shorter lines */
    if (gl_age >= GL_AGE_MAX) gl_dbg_state = 1u;     /* input event too old: wait for a new one */
    if (gl_dbg_state == 2u) {
        gl_e = (int16_t)(gl_now - gl_t_in);
        /* Not a slide. One that starts late after a stall or a probe counts too: N + 1 can't
         * overtake it then, so it ends with N */
        if (!par_slide) {
            rd_start();
            if (par_dbg_ok && rd_state == 1u) {
                par_cls[par_i] = PAR_BASE;
                par_due = 1u;
            }
        }
        corr = gl_error(gl_goal);
        rd_check(corr);
        if (par_slide) {
            corr = 0;                        /* open loop: the steps are exact */
        } else if (gl_settle) {
            gl_settle--;
            corr = 0;
        } else if (corr <= (int16_t)big && corr >= -(int16_t)big) {
            gl_big = 0u;
            gl_big_ok = 0u;
            corr = gl_step(corr, gl_dbg_max);
        } else if (!gl_big_ok && !(gl_big && gl_new_in)) {
            /* Only act on a second big error in a row (but on the first reading after
             * a start): one late reading (a long main loop pass) made a whole-error
             * jump and 2 torn frames in 1800. The second one has to come from another
             * input event: without AVI InfoFrames one event can serve several outputs. */
            if (!gl_big) gl_new_in = 0u;
            gl_big = 1u;
            gl_dbg_outliers++;
            corr = 0;
        } else {
            gl_big = 0u;
            gl_big_ok = 0u;
            gl_settle = gl_dbg_settle;
            gl_dbg_jumps++;
            if (corr > room) {
                if (!gl_first && corr <= room * (match_n >= 2u ? 6 : 3)) {
                    /* A bit late: long main loop passes (HID traffic, the 10 Hz polls) can
                     * delay the output VSYNC itself by 1..3 ms. Catch up over up to three
                     * short frames; waiting for the next input frame made one ~15 ms longer.
                     * A host stall during the fast read (rd_*) can make it ~6 ms late: up
                     * to six frames, or it would end on the second copy of a 30 fps game. Late
                     * reads are whole with n >= 2 (rd_hold), so that costs nothing there. */
                    corr = room;
                    gl_settle = 0u;
                    gl_big_ok = 1u;
                } else {
                    /* later than that, or just started: wait for the next input frame */
                    corr = gl_error_wait();
                    par_soon = 1u;           /* may be the other copy now */
                }
            }
            gl_first = 0u;
        }
        gl_e >>= 3;
        gl_dbg_log[gl_dbg_log_i] = (gl_e > 127) ? 127 : (gl_e < -127) ? -127 : (int8_t)gl_e;
        gl_dbg_log_i = (gl_dbg_log_i + 1u) & 31u;
    }
    if (par_slide)
        corr = par_step(0u);
    else if (par_dbg_ok && gl_dbg_state == 2u)
        corr += par_step((!gl_settle && !gl_big && par_cls[par_i] == PAR_BASE) ? 1u : 0u);
    gl_dbg_corr = (int8_t)corr;
    rd_vt = (uint16_t)((int16_t)cur_vtot - corr);
    rd_fast = 0u;
    gl_arm(rd_vt);
}

/*
 * Genlock up to 1080p. The output runs at exactly the input rate there (or a fraction of it), but in
 * the phase it happened to start in, and a frame waits in the SDRAM for up to one input period:
 * 1080p60 took 16.5..32.9 ms (low) or 32.7..48.9 ms (tearfree) from the source's scanout to the
 * complete UVC frame, different at every stream start, and with one buffer the tear could stand anywhere.
 * Locked just behind the input it is always the shortest of these. One target serves both settings:
 *   - low: the read of a line follows its write;
 *   - tearfree: the last input frame has just been completed, and the FRC switched to it.
 * Output VSYNC after the input VSYNC (gl_dbg_tgt) = input blanking (all of it: how much is before VSYNC
 * isn't known, so a few lines are lost) - output blanking in front of the picture + a margin, and if
 * the picture is read faster than it is written (letterbox, reduced blanking), later by the difference.
 * Every phase from there to one input period later is free of tears, so unlike above nothing needs
 * a jump: only the first correction after a start lengthens one frame by up to a period, later ones are
 * a few lines per frame.
 */
__xdata uint8_t  gl_dbg_margin = 50u;     /* 1/64 uframe (0.1 ms), + 4 input lines */
__xdata int16_t  gl_dbg_tgt;          /* target, 1/64 uframe */
static __xdata uint16_t gl_iw, gl_ih;

static void gl_small_setup(void) {
    usb_hid_drain();                         /* ~2 ms */
    gl_period();
    gl_dbg_tgt = (int16_t)(gl_p >> 4);                      /* no input timing: 1 ms at 60 Hz */
    gl_raw = hdmirx_get_pixclk_raw();
    if (!gl_raw || !hdmirx_get_input_size(&gl_iw, &gl_ih)) return;
    gl_iw = hdmirx_get_input_vtot();
    if (gl_iw <= gl_ih || gl_iw - gl_ih > 255u) return;
    gl_e = (int16_t)gl_in_lines(gl_iw - gl_ih + 4u) + gl_dbg_margin;
    /* Output lines before the picture */
    gl_e -= (int16_t)((((cur_out_h - g_disp_h) >> 1) + 20u) * gl_line);
    /* The picture at the output. Not gl_line: it is rounded down (1 in ~30) */
    match_tmp = gl_out_lines(g_disp_h);
    match_num = gl_in_lines(gl_ih);
    if (match_num > match_tmp) gl_e += (int16_t)(match_num - match_tmp);
    gl_dbg_tgt = (int16_t)gl_e;
}

static void gl_on_output_small(void) {
    int16_t corr = 0, room;
    if (!(gl_cnt & 63u)) gl_small_setup();
    gl_cnt++;
    if (gl_dbg_state == 2u && gl_age >= GL_AGE_MAX) {
        gl_dbg_state = 1u;                   /* input event too old: wait for a new one */
        gl_first = 1u;
        gl_cnt = 0u;
    }
    if (gl_dbg_state == 2u) {
        gl_e = (int16_t)(gl_now - gl_t_in);
        corr = gl_error(gl_dbg_tgt);
        if (gl_settle) {
            gl_settle--;
            corr = 0;
        } else {
            room = gl_room();
            if (gl_first) {
                gl_first = 0u;
                gl_settle = gl_dbg_settle;
                gl_dbg_jumps++;
                if (corr > room) corr = gl_error_wait();
            } else {
                corr = gl_step(corr, room);
            }
        }
    }
    gl_dbg_corr = (int8_t)corr;
    corr = (int16_t)cur_vtot - corr;
    gl_arm((corr > 4095) ? 4095u : (uint16_t)corr);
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
        gl_big = 0u;
        gl_big_ok = 1u;
        gl_first = 1u;
        gl_cnt = 0u;
        par_reset();
        par_dbg_ok = 0u;                     /* may be left from a 2560x1440 stream */
        rd_dbg_ok = 0u;
        if (vid_dbg_frc_big) gl_big_setup();
        else gl_period();
        rd_restore();
        rd_fast = 0u;
        rd_dbg_slow = 0u;
        rd_dbg_now = (cur_is_mjpeg || big_slow) ? 2u : rd_dbg_div;
        (void)gl_avi_event();                /* forget the ones from before the stream */
        gl_no_avi = GL_AVI_MAX;
        gl_age = 0u;
        gl_e0 = XREG(0xE160); gl_e1 = XREG(0xE161);
        gl_time();
        gl_t_in = gl_now;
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
    a = XREG(0xE160);
    b = XREG(0xE161);
    if (a != gl_e0 || b != gl_e1) {
        gl_e0 = a; gl_e1 = b;
        if (gl_no_avi >= GL_AVI_MAX) in = 1u;
    }
    if (in) {
        gl_dbg_in_ev++;
        if (late) {
            gl_dbg_late_in++;                /* keep the older event: the phase is mod P */
        } else {
            gl_t_in = gl_now;
            gl_age = 0u;
            gl_new_in = 1u;
            gl_dbg_state = 2u;
        }
    }
    /* Keep it the last input VSYNC, whether that gave an event or not */
    while ((uint16_t)(gl_now - gl_t_in) >= gl_p) {
        gl_t_in += gl_p;
        if (gl_no_avi < GL_AVI_MAX) gl_no_avi++;
        if (gl_age < GL_AGE_MAX) gl_age++;
    }
    if (rd_state) rd_poll();
    if (gl_due && gl_now - gl_t_out > MS(25u)) {         /* a fast read is over */
        gl_due = 0u;
        gl_big_setup();
    }
    if (par_due) par_wait();
    if (par_dbg_ok) par_poll();
    if (!(XREG(REG_TG_LATCH_ADDR) & 0x01u)) {
        gl_dbg_out_ev++;
        if (!vid_dbg_frc_big) {
            if (late) {
                gl_dbg_late_out++;
                gl_dbg_corr = 0;
                gl_arm(cur_vtot);
            } else {
                gl_on_output_small();
            }
            return;
        }
        if (rd_state == 3u) rd_dbg_late++;
        if (rd_state != 5u) rd_restore();
        if (low_next) {
            /* First, and enough for one pass: serve USB before the next one */
            rd_restore();
            par_cls[par_i] = PAR_NONE;
            par_due = 0u;
            gl_t_out = gl_now;
            video_low_apply(low_next & 1u);
            gl_dbg_corr = 0;
            rd_start_late();
            gl_arm(cur_vtot);
            return;
        }
        gl_t_out = gl_now;
        if (!(gl_cnt & 63u)) gl_due = 1u;
        gl_cnt++;
        par_next_frame(late);
        if (rd_state == 5u) {
            rd_restore();
            gl_big_ok = 1u;                  /* PAR_LATE is no outlier: catch up at once */
        }
        if (late) {
            gl_dbg_late_out++;
            gl_dbg_corr = 0;
            rd_start_late();
            /* nominal frame, no correction from this one */
            gl_arm((uint16_t)((int16_t)cur_vtot - (par_slide ? par_step(0u) : 0)));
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
    big_vtot = (match_tmp > 4095uL) ? 0u : (uint16_t)match_tmp;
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
    match_last.w = 0u;  /* Invalidate cached timing after a live clock change */
    if (!video_streaming || !big_div) return;
    XREG(0xF006) = big_div;                  /* VPLL: 320 MHz for all of them */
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
    if (vid_dbg_frc_big) video_big_clock();
    if (!enabled && frc_low_latency) par_reset();   /* no more steps of a running slide or probe */
    gl_cnt = 0u;
    if (!enabled) rd_dbg_ok = 0u;            /* no fast read after a late VSYNC (rd_start_late) */
    frc_low_latency = enabled;
    video_frc_apply_buffers();
    video_apply_frc_drop();
    if (!vid_dbg_frc_big && match_n > 1u) low_retime = 1u;  /* other read speed; done by the ~10 Hz poll */
}

/* With the genlock running (> 1080p) the setting changes at the next output VSYNC, between two
 * frames: in the middle of one, the FRC would start or stop dropping input frames under the read */
void video_set_low_latency(uint8_t enabled) {
    enabled = enabled ? 1u : 0u;
    if (video_streaming && vid_dbg_frc_big) {
        uint8_t old = frc_low_latency;
        frc_low_latency = enabled;           /* for this setting */
        video_big_calc();
        frc_low_latency = old;
        if (gl_dbg_state) {
            low_next = 0x80u | enabled;
            return;
        }
    }
    video_low_apply(enabled);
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


/* SPDX-License-Identifier: MIT */
#ifndef BOARD_H
#define BOARD_H

/* What the boards have. BOARD_MS2131S comes with BOARD_MS2130S: the same firmware plus the outputs */
#if defined(BOARD_MS2131) || defined(BOARD_MS2131S)
#define HAS_HDMI_OUT            /* hdmitx.c */
#define HAS_CODEC               /* codec.c: 3.5 mm jacks, if the card has them */
#endif

#endif /* BOARD_H */

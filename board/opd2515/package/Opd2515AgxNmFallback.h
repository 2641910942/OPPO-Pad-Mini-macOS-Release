/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * When does the render server go back from NativeMetal to AdrenoMetal by itself? (Opd2515AgxAccelerator.cpp; no kernel
 * dependency, shared with tests/agx_nm_fallback_host_test.cpp.) Two ways it can fail to start:
 *   it ends     twice in a row before it showed a picture. agx_nmfb_told / agx_nmfb_left count that; the method is described
 *               at agx_nmfb_live in the driver, moved here as it was.
 *   it hangs    it lives and shows nothing for kAGXNmfbHungSeconds with the screen on. agx_nmfb_look counts that, and the
 *               driver ends the process, so that launchd starts the next one on AdrenoMetal. Once is enough: a user has
 *               looked at a dark screen for a minute by then, and Boot Guard takes a window server that only lives for healthy.
 */
#ifndef OPD2515_AGX_NM_FALLBACK_H
#define OPD2515_AGX_NM_FALLBACK_H

#include <stdbool.h>
#include <stdint.h>

struct agx_nmfb {
	volatile int32_t pid;   /* the render server that was told NativeMetal's names; 0: none */
	uint32_t swaps;         /* the display's accepted swaps then */
	uint32_t strikes;       /* ends before a swap, in a row */
	uint32_t off;           /* 1: agx-nmv2 is off for this boot */
	uint32_t said;          /* the "armed" line is out */
	uint32_t dark;          /* seconds with the screen on and no swap since then */
};
enum { kAGXNmfbNone = 0, kAGXNmfbCleared, kAGXNmfbStrike, kAGXNmfbOff };
enum { kAGXNmfbLookDone = 0, kAGXNmfbLookAgain, kAGXNmfbLookHung };
enum { kAGXNmfbLookSeconds = 5, kAGXNmfbHungSeconds = 60 };

/* true: this is a new render server, and somebody has to look after it (agx_nmfb_look) */
static inline bool
agx_nmfb_told(struct agx_nmfb * s, int pid, uint32_t swaps)
{
	if (pid == 0 || s->pid == pid) {
		return false;
	}
	s->swaps = swaps;
	s->dark = 0;
	s->pid = pid;
	return true;
}

static inline int
agx_nmfb_left(struct agx_nmfb * s, int pid, uint32_t swaps, bool armed)
{
	if (pid == 0 || s->pid != pid) {
		return kAGXNmfbNone;
	}
	s->pid = 0;
	if (swaps != s->swaps) {
		s->strikes = 0;
		return kAGXNmfbCleared;
	}
	s->strikes++;
	if (armed && s->strikes >= 2 && s->off == 0) {
		s->off = 1;
		return kAGXNmfbOff;
	}
	return kAGXNmfbStrike;
}

/* Every kAGXNmfbLookSeconds after agx_nmfb_told was true, until the answer is not kAGXNmfbLookAgain. On kAGXNmfbLookHung the
 * route is off already and the caller ends the process. With the screen off nobody expects a picture: that time does not count. */
static inline int
agx_nmfb_look(struct agx_nmfb * s, int pid, uint32_t swaps, bool screen_off, bool armed)
{
	if (pid == 0 || s->pid != pid || swaps != s->swaps || s->off != 0 || !armed) {
		return kAGXNmfbLookDone;
	}
	if (!screen_off) {
		s->dark += kAGXNmfbLookSeconds;
	}
	if (s->dark < kAGXNmfbHungSeconds) {
		return kAGXNmfbLookAgain;
	}
	s->off = 1;
	s->pid = 0;
	return kAGXNmfbLookHung;
}

#endif /* OPD2515_AGX_NM_FALLBACK_H */

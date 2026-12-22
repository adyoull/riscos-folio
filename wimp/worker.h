/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 Andrew Youll */
/* Folio's page worker thread (see worker.c). */
#ifndef WORKER_H
#define WORKER_H

#include "folio.h"
#include <stddef.h>
#include <stdio.h>

enum { JOB_PAGE = 0, JOB_THUMB = 1, JOB_COVER = 2, JOB_OCR = 3 };

typedef struct {
	void *owner;             /* the window */
	int kind;                /* JOB_PAGE, JOB_THUMB, JOB_COVER or JOB_OCR */
	folio_ctx *fc;
	folio_doc *doc;
	int page, gen;
	folio_page_mode mode;
	folio_loc loc;
	float ppp;               /* pixels per point */
	int px_w, px_h;
	int *area;               /* sprite area, header filled in; pixels go after it */
	size_t bytes;
	/* JOB_COVER: the worker opens path itself and draws page 1 px_w wide
	 * (at most px_h high: the sprite's height is set to what was drawn),
	 * and returns the title and author. */
	char path[256];
	char title[128], author[96];
	/* JOB_OCR: recognise the text on page loc with the data in datadir
	 * (folio_ocr_page); chars gets its result. No sprite (area NULL). */
	char datadir[256];
	char lang[16];
	int only_scans;
	/* JOB_PAGE: underline the page's links. */
	int links;
	int chars;
	/* results */
	int ok, aborted, cs;
	char err[128];
} render_job;

int worker_init(void);
void worker_quit(void);
int worker_parallel(void);
int worker_mwc_refused(void);   /* Folio$MWC 0 kept the worker on this core */          /* drawing on a core of its own (MWC) */
int worker_background(unsigned *wake);
int worker_idle(void);              /* nothing queued, running or waiting to be taken */
int worker_busy(void);              /* queued or running */
int worker_submit(const render_job *j);
const render_job *worker_current(void);
/* Gives the worker up to cs centiseconds; returns 1 if a result is ready. */
int worker_slice(int cs);
/* What the worker thread is at, for the log. */
enum { WORKER_WAITING, WORKER_STARTED, WORKER_LOCKING, WORKER_RENDERING, WORKER_FINISHED };
int worker_stage(void);
int worker_take(render_job *out);
/* Stops and discards the job if it belongs to owner (any job if NULL). */
void worker_stop_for(void *owner);
void worker_abort_current(void);    /* ask it to stop; don't wait */

void core_lock(void);
void core_unlock(void);
int core_trylock(void);
/* Stops the worker's page, then takes the lock (main thread). */
void core_now(void);

/* Frees a JOB_PAGE sprite area (docwin.c's; free() where there's none). */
void page_area_free(int *area);

#endif

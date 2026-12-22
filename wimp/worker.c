/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 Andrew Youll */
/* Folio's page worker: one thread that loads and draws pages, so a heavy
 * page (up to a second on a Pi, mostly reading its contents) never holds up
 * the desktop. The main thread gives it a time slice after each Wimp_Poll
 * (worker_slice) and can stop a page that's no longer wanted (folio_abort).
 *
 * MuPDF isn't used by two threads at once: every core call holds core_lock.
 * The worker takes it for each page; the main thread takes it for its own
 * core calls (opening, closing, counting with trylock, marks).
 *
 * Threads only run while Folio has the machine: UnixLib's ticker switches
 * threads as Wimp_Poll returns and on its own ticks (UnixLib 5.0.3.1 K9),
 * with PThreadTicker loaded by !Run.
 *
 * Other cores (MWC): when MWC is loaded, the worker asks UnixLib for a core
 * of its own (Folio$MWC 0 says no), so pages are drawn while the desktop
 * goes on as usual on core 0; worker_slice then gives nothing up. Without
 * MWC the request is ignored and all is as above. The two threads share
 * only what core_mutex and job_mutex guard, and 'state', which is read
 * outside the lock with acquire ordering (the worker sets it under
 * job_mutex after writing the job's results). */
#define _GNU_SOURCE        /* UnixLib's pthread_*_np */
#if defined(__riscos__) && !defined(FOLIO_RISCPC)
#define FOLIO_MWC          /* UnixLib 5.0.3.14 on: threads on other cores (MWC) */
#endif
#include "worker.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <swis.h>
#ifdef __riscos__
#define yield() pthread_yield()       /* UnixLib */
#else
#include <sched.h>
#define yield() sched_yield()         /* the Linux test build */
#endif

enum { IDLE, QUEUED, RUNNING, DONE };

static pthread_mutex_t core_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t job_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_cond = PTHREAD_COND_INITIALIZER;
static volatile int state = IDLE;
static render_job job;
static int started;
static int refused;             /* Folio$MWC 0 */
static int parallel;            /* the worker has a core of its own (MWC) */

/* 'state' outside job_mutex: the worker's results (in 'job' and its
 * sprite) are seen before the state that says they're there. */
#ifdef FOLIO_RISCPC
/* One core and an ARMv3: a plain read (GCC 4.7 has no barrier for it). */
#define state_now() (state)
#define state_set(v) (state = (v))
#else
static int state_now(void)
{
	return __atomic_load_n(&state, __ATOMIC_ACQUIRE);
}
#define state_set(v) __atomic_store_n(&state, (v), __ATOMIC_RELEASE)
#endif

void core_lock(void) { pthread_mutex_lock(&core_mutex); }
void core_unlock(void) { pthread_mutex_unlock(&core_mutex); }
int core_trylock(void) { return pthread_mutex_trylock(&core_mutex) == 0; }

/* The core for the main thread, now: the worker's page (if any) is stopped
 * and will be drawn again later. */
void core_now(void)
{
	worker_stop_for(NULL);
	core_lock();
}

static unsigned now_cs(void)
{
	unsigned t;
	_swix(OS_ReadMonotonicTime, _OUT(0), &t);
	return t;
}

/* A cover: open the book, draw page 1 into the sprite, close it. The
 * document is put in job.doc while it's open, so folio_abort can reach it. */
static void run_cover(void)
{
	folio_doc *doc;
	folio_loc loc;
	folio_rect b;
	core_lock();
	doc = folio_open(job.fc, job.path, NULL);
	/* Under job_mutex: worker_stop_for reads it there, so it never aborts a
	 * document this has closed. */
	pthread_mutex_lock(&job_mutex);
	job.doc = doc;
	pthread_mutex_unlock(&job_mutex);
	job.ok = 0;
	if (!doc) {
		snprintf(job.err, sizeof job.err, "%s", folio_error(job.fc));
	} else {
		snprintf(job.title, sizeof job.title, "%s", folio_title(doc));
		snprintf(job.author, sizeof job.author, "%s", folio_author(doc));
		if (folio_count_step(doc, 1) >= 0 && folio_loc_from_number(doc, 0, &loc) == 0 &&
				folio_page_bounds(doc, loc, &b) == 0 && b.x1 > 0 && b.y1 > 0) {
			float zoom = (float)job.px_w / b.x1;
			int h = (int)(b.y1 * zoom + 0.5f);
			folio_irect tile;
			if (h > job.px_h)
				h = job.px_h;
			if (h < 1)
				h = 1;
			tile.x0 = 0;
			tile.y0 = 0;
			tile.x1 = job.px_w;
			tile.y1 = h;
			if (folio_render_tile(doc, loc, zoom, tile, FOLIO_PAGE_NORMAL, 1,
					(uint32_t *)(job.area + 4 + 11), job.px_w * 4) == 0) {
				job.area[4 + 5] = h - 1;             /* the sprite's height */
				job.px_h = h;
				job.ok = 1;
			} else {
				job.aborted = folio_aborted(doc);
			}
		}
		if (!job.ok && !job.err[0])
			snprintf(job.err, sizeof job.err, "%s", folio_error(job.fc));
		pthread_mutex_lock(&job_mutex);
		job.doc = NULL;
		pthread_mutex_unlock(&job_mutex);
		folio_close(doc);
	}
	core_unlock();
}

/* Draws the current job (in the worker, or in the caller without one). */
/* What the worker thread is doing, for the log's open trace (written by the
 * thread, read by the main thread; a plain int is enough for that). */
static volatile int stage;

int worker_stage(void)
{
	return stage;
}

static void run_job(void)
{
	folio_irect tile;
	unsigned t0;
	int rc;
	t0 = now_cs();
	if (job.kind == JOB_COVER) {
		run_cover();
		job.cs = (int)(now_cs() - t0);
		return;
	}
	if (job.kind == JOB_OCR) {
		core_lock();
		job.chars = folio_ocr_page(job.doc, job.loc, job.datadir, job.lang, job.only_scans);
		job.ok = job.chars >= 0 || job.chars == FOLIO_OCR_NOT_SCAN;
		job.aborted = !job.ok && folio_aborted(job.doc);
		if (!job.ok)
			snprintf(job.err, sizeof job.err, "%s", folio_error(job.fc));
		core_unlock();
		job.cs = (int)(now_cs() - t0);
		return;
	}
	tile.x0 = 0;
	tile.y0 = 0;
	tile.x1 = job.px_w;
	tile.y1 = job.px_h;
	stage = WORKER_LOCKING;
	core_lock();
	stage = WORKER_RENDERING;
	rc = folio_render_tile(job.doc, job.loc, job.ppp, tile, job.mode,
			FOLIO_RENDER_ANNOTS | (job.kind == JOB_PAGE && job.links ? FOLIO_RENDER_LINKS : 0),
			(uint32_t *)(job.area + 4 + 11), job.px_w * 4);
	job.ok = rc == 0;
	job.aborted = rc != 0 && folio_aborted(job.doc);
	if (rc)
		snprintf(job.err, sizeof job.err, "%s", folio_error(job.fc));
	core_unlock();
	job.cs = (int)(now_cs() - t0);
}

static pthread_t thread;
static int ending;		/* under job_mutex: worker_quit */

static void *worker_main(void *arg)
{
	(void)arg;
	for (;;) {
		pthread_mutex_lock(&job_mutex);
		while (state != QUEUED && !ending)
			pthread_cond_wait(&job_cond, &job_mutex);
		if (ending) {
			pthread_mutex_unlock(&job_mutex);
			return NULL;
		}
		state = RUNNING;
		stage = WORKER_STARTED;
		pthread_mutex_unlock(&job_mutex);
		run_job();
		pthread_mutex_lock(&job_mutex);
		state = DONE;
		stage = WORKER_FINISHED;
		pthread_mutex_unlock(&job_mutex);
	}
	return NULL;
}

int worker_init(void)
{
	pthread_attr_t attr;
	int want = 0;
	pthread_attr_init(&attr);
	/* MuPDF's interpreter and rasteriser recurse; give them room. */
	pthread_attr_setstacksize(&attr, 1024 * 1024);
#ifdef FOLIO_MWC
	{
		/* Another core if MWC is loaded (UnixLib ignores the request if
		 * it isn't), unless Folio$MWC is 0. */
		const char *v = getenv("Folio$MWC");
		if (v) {	/* "0", allowing spaces (a Set line can end in one) */
			v += strspn(v, " ");
			if (*v == '0' && !v[1 + strspn(v + 1, " ")])
				want = 0;
			else
				want = 1;
		} else {
			want = 1;
		}
		pthread_attr_setmwc_np(&attr, want);
	}
#endif
	if (pthread_create(&thread, &attr, worker_main, NULL)) {
		pthread_attr_destroy(&attr);
		return -1;
	}
	pthread_attr_destroy(&attr);
	(void)want;
#ifdef FOLIO_MWC
	pthread_setname_np(thread, "Folio pages");
	/* On a worker core? UnixLib widens the priority range (0..0 to
	 * -16..15) once the program has a thread there, with MWC 1.17 or later
	 * (level 16). With an older MWC this says no: the worker still gets
	 * its slices as before, which costs only a little time. */
	parallel = want && sched_get_priority_max(SCHED_OTHER) > 0;
	refused = !want;
#endif
	started = 1;
	return 0;
}

/* At quit: stop any job, then end the thread and wait for it, so that it
 * isn't left for UnixLib to kill at exit (on another core under MWC). */
void worker_quit(void)
{
	if (!started)
		return;
	worker_stop_for(NULL);
	pthread_mutex_lock(&job_mutex);
	ending = 1;
	pthread_cond_broadcast(&job_cond);
	pthread_mutex_unlock(&job_mutex);
	pthread_join(thread, NULL);
	started = 0;
}

int worker_parallel(void)
{
	return parallel;
}

int worker_mwc_refused(void)
{
	return refused;
}

int worker_idle(void)
{
	return state_now() == IDLE;
}

int worker_busy(void)
{
	int s = state_now();
	return s == QUEUED || s == RUNNING;
}

/* Background (each poll): while the worker draws on its own core there's
 * nothing for the poll loop to give it, so instead of null events it asks
 * to be woken shortly, to take the page when it's done. */
int worker_background(unsigned *wake)
{
	if (parallel && worker_busy()) {
		unsigned when = now_cs() + 2;
		if (!*wake || (int)(*wake - when) > 0)
			*wake = when;
	}
	return 0;
}

int worker_submit(const render_job *j)
{
	if (state_now() != IDLE)
		return -1;
	if (!started) {
		/* No thread: draw it now, in the poll loop. */
		job = *j;
		job.ok = job.aborted = 0;
		job.err[0] = 0;
		state = RUNNING;
		run_job();
		state = DONE;
		return 0;
	}
	pthread_mutex_lock(&job_mutex);
	job = *j;
	job.ok = 0;
	job.aborted = 0;
	job.err[0] = 0;
	state = QUEUED;
	pthread_cond_signal(&job_cond);
	pthread_mutex_unlock(&job_mutex);
	return 0;
}

const render_job *worker_current(void)
{
	return state_now() == IDLE ? NULL : &job;
}

int worker_slice(int cs)
{
	unsigned t0 = now_cs();
	/* On its own core it needs no time from this one. */
	while (!parallel && worker_busy() && (int)(now_cs() - t0) < cs)
		yield();
	return state_now() == DONE;
}

int worker_take(render_job *out)
{
	if (state_now() != DONE)
		return 0;
	*out = job;
	state_set(IDLE);
	return 1;
}

/* For the tests, which have no docwin.c. */
__attribute__((weak)) void page_area_free(int *area)
{
	free(area);
}

/* Asks the running job to stop, without waiting for it: its result comes
 * back as usual, marked aborted. */
void worker_abort_current(void)
{
	pthread_mutex_lock(&job_mutex);
	if (state == RUNNING && job.doc)
		folio_abort(job.doc);
	pthread_mutex_unlock(&job_mutex);
}

void worker_stop_for(void *owner)
{
	render_job r;
	if (state_now() == IDLE)
		return;
	if (owner && job.owner != owner)
		return;
	/* Not started yet: take it back. Running: stop it. */
	pthread_mutex_lock(&job_mutex);
	if (state == QUEUED) {
		state = IDLE;
		pthread_mutex_unlock(&job_mutex);
		if (job.kind == JOB_PAGE)
			page_area_free(job.area);
		else
			free(job.area);
		return;
	}
	if (state == RUNNING && job.doc)
		folio_abort(job.doc);
	pthread_mutex_unlock(&job_mutex);
	while (worker_busy())
		yield();
	if (worker_take(&r)) {
		if (r.kind == JOB_PAGE)
			page_area_free(r.area);
		else
			free(r.area);
	}
}

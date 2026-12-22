/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 Andrew Youll */
/* What MuPDF's OCR (Tesseract and Leptonica) needs from the C library that
 * UnixLib doesn't have. Linked into RISC OS programs only. */
#include <errno.h>
#include <stdio.h>

/* Leptonica uses these only for reading and writing images in memory, which
 * MuPDF never asks of it. */
FILE *open_memstream(char **buf, size_t *size)
{
	(void)buf; (void)size;
	errno = ENOSYS;
	return NULL;
}

FILE *fmemopen(void *buf, size_t size, const char *mode)
{
	(void)buf; (void)size; (void)mode;
	errno = ENOSYS;
	return NULL;
}

/* getauxval (Tesseract's NEON check) was here; UnixLib has its own from
 * 5.0.3.16 (crossdev 1.18), which reads the CPU's real features. */

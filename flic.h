/*
 *  Reader for Autodesk Animator files: FLI (320x200, 64-level palette), FLC
 *  (any size, 256-level palette) and the FLX and DTA files that followed, with
 *  15, 16 or 24 bits per pixel.
 *
 *  A file is a header, then one chunk per picture, which holds what changed
 *  since the last one. The implementation is in flic.c and is kept free of any
 *  GPAC or emscripten dependency, so it can be compiled and tested natively.
 *  It follows the description at https://www.compuphase.com/flic.htm.
 */

#ifndef _FLIC_H_
#define _FLIC_H_

#include <stddef.h>

typedef struct Flic Flic;

typedef struct
{
	unsigned int width, height, depth;   /* depth is 8, 15, 16 or 24 */
	unsigned int frames;                 /* pictures to show: the ring frame is not one */
	unsigned int timescale;              /* ticks per second: 70 for FLI, 1000 for FLC */
	unsigned int frame_duration;         /* the usual duration of a picture, in ticks */
	unsigned long long duration;         /* of the whole animation, in ticks */
	unsigned int sar_num, sar_den;       /* shape of a pixel, 1/1 when not given */
} FlicInfo;

#define FLIC_OK              0
#define FLIC_ERR_MEMORY     -1
#define FLIC_ERR_BITSTREAM  -2   /* truncated or damaged: what could be read is in the picture */
#define FLIC_ERR_VARIANT    -3   /* a variant of the format not handled here */

/* The file is not copied: it must stay in memory until flic_close().
 * Returns NULL on failure, with the reason in *err. */
Flic *flic_open(const unsigned char *data, size_t size, int *err);

const FlicInfo *flic_info(const Flic *flic);

/* Goes to the next picture and gives its duration in ticks. Returns 1 when
 * there is one, 0 at the end. *err tells whether the picture is damaged. */
int flic_next(Flic *flic, unsigned int *duration, int *err);

/* Writes the current picture as 24-bit RGB, top row first. */
void flic_rgb(const Flic *flic, unsigned char *out, size_t stride);

void flic_close(Flic *flic);

#endif

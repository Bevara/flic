/* See flic.h. */

#include "flic.h"
#include <stdlib.h>
#include <string.h>

enum
{
	FILE_FLI = 0xAF11,
	FILE_FLC = 0xAF12,
	FILE_FLC_DEEP = 0xAF44, /* Dave's Targa Animator: depths other than 8 */

	CHUNK_FRAME = 0xF1FA,
	CHUNK_FRAME_MAX = 0xF5FA, /* written by a version of 3D Studio MAX */

	CHUNK_COLOR_256 = 4,
	CHUNK_DELTA_FLC = 7,
	CHUNK_COLOR_64 = 11,
	CHUNK_DELTA_FLI = 12,
	CHUNK_BLACK = 13,
	CHUNK_BYTE_RUN = 15,
	CHUNK_COPY = 16,
	CHUNK_DTA_RUN = 25,
	CHUNK_DTA_COPY = 26,
	CHUNK_DTA_DELTA = 27
};

#define HEADER_SIZE 128
#define FRAME_HEADER_SIZE 16
#define MAX_PIXELS (1u << 26)

typedef unsigned char u8;

struct Flic
{
	FlicInfo info;
	const u8 *data;
	size_t size, pos;
	unsigned int index;
	int type;
	unsigned int bpp, row; /* bytes per pixel, per row */
	u8 *pixels;            /* as the file stores them */
	u8 palette[256][3];
};

/* What is left of a chunk. Reading past the end gives zeros and is noted. */
typedef struct
{
	const u8 *p, *end;
	int overrun;
} Reader;

static unsigned int rd16(const u8 *p)
{
	return p[0] | p[1] << 8;
}

static unsigned int rd32(const u8 *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (unsigned int)p[3] << 24;
}

static const u8 *take(Reader *r, size_t n)
{
	const u8 *p = r->p;
	if ((size_t)(r->end - p) < n)
	{
		r->overrun = 1;
		r->p = r->end;
		return NULL;
	}
	r->p += n;
	return p;
}

static unsigned int get8(Reader *r)
{
	const u8 *p = take(r, 1);
	return p ? *p : 0;
}

static unsigned int get16(Reader *r)
{
	const u8 *p = take(r, 2);
	return p ? rd16(p) : 0;
}

/* A row being written. Nothing goes past its end. */
typedef struct
{
	u8 *p, *end;
	int overrun;
} Row;

static Row row_at(const Flic *f, unsigned int y)
{
	Row w;
	w.p = f->pixels + (size_t)y * f->row;
	w.end = w.p + f->row;
	w.overrun = 0;
	return w;
}

static void skip(Row *w, size_t n)
{
	if ((size_t)(w->end - w->p) < n)
	{
		w->overrun = 1;
		n = w->end - w->p;
	}
	w->p += n;
}

static void copy(Row *w, Reader *r, size_t n)
{
	const u8 *src = take(r, n);
	size_t room = w->end - w->p;
	if (!src)
		return;
	if (room < n)
	{
		w->overrun = 1;
		n = room;
	}
	memcpy(w->p, src, n);
	w->p += n;
}

/* count times the same unit of 1 to 3 bytes */
static void repeat(Row *w, Reader *r, size_t unit, size_t count)
{
	const u8 *src = take(r, unit);
	size_t i, n = unit * count, room = w->end - w->p;
	if (!src)
		return;
	if (room < n)
	{
		w->overrun = 1;
		n = room;
	}
	for (i = 0; i < n; i++)
		w->p[i] = src[i % unit];
	w->p += n;
}

static void read_palette(Flic *f, Reader *r, int six_bits)
{
	unsigned int packets = get16(r), at = 0;
	while (packets-- && !r->overrun)
	{
		unsigned int n;
		at += get8(r);
		n = get8(r);
		if (!n)
			n = 256;
		while (n--)
		{
			const u8 *c = take(r, 3);
			int i;
			if (!c)
				return;
			for (i = 0; i < 3; i++)
				f->palette[at & 255][i] = six_bits ? (u8)((c[i] & 63) << 2 | (c[i] & 63) >> 4) : c[i];
			at++;
		}
	}
}

/* The whole picture, in runs of "unit" bytes. The count of packets that
 * starts a row does not hold more than 255, so it is the width that counts. */
static int read_runs(Flic *f, Reader *r, unsigned int unit)
{
	unsigned int y;
	for (y = 0; y < f->info.height; y++)
	{
		Row w = row_at(f, y);
		get8(r);
		while (w.p < w.end)
		{
			int n = (signed char)get8(r);
			if (r->overrun || !n)
				return FLIC_ERR_BITSTREAM;
			if (n > 0)
				repeat(&w, r, unit, n);
			else
				copy(&w, r, (size_t)-n * unit);
		}
		if (w.overrun)
			return FLIC_ERR_BITSTREAM;
	}
	return FLIC_OK;
}

/* FLI: some rows, in runs of bytes */
static int read_delta_fli(Flic *f, Reader *r)
{
	unsigned int y = get16(r), rows = get16(r);
	for (; rows--; y++)
	{
		Row w;
		unsigned int packets;
		if (y >= f->info.height)
			return FLIC_ERR_BITSTREAM;
		w = row_at(f, y);
		packets = get8(r);
		while (packets--)
		{
			int n;
			skip(&w, get8(r));
			n = (signed char)get8(r);
			if (n >= 0)
				copy(&w, r, n);
			else
				repeat(&w, r, 1, -n);
		}
		if (r->overrun || w.overrun)
			return FLIC_ERR_BITSTREAM;
	}
	return FLIC_OK;
}

/* FLC: some rows, in runs of two pixels of 8 bits, or of one larger pixel */
static int read_delta_flc(Flic *f, Reader *r)
{
	unsigned int y = 0, rows = get16(r), unit = f->bpp == 1 ? 2 : f->bpp;
	while (rows)
	{
		unsigned int op = get16(r);
		Row w;
		if (r->overrun)
			return FLIC_ERR_BITSTREAM;
		if ((op & 0xC000) == 0xC000)
		{
			y += 0x10000 - op;
			continue;
		}
		if (y >= f->info.height)
			return FLIC_ERR_BITSTREAM;
		w = row_at(f, y);
		if (op & 0xC000)
		{
			/* the last pixel of an odd row, that no pair reaches */
			if ((op & 0xC000) != 0x8000 || f->bpp != 1)
				return FLIC_ERR_BITSTREAM;
			w.end[-1] = op & 255;
			continue;
		}
		while (op--)
		{
			int n;
			skip(&w, (size_t)get8(r) * f->bpp);
			n = (signed char)get8(r);
			if (n >= 0)
				copy(&w, r, (size_t)n * unit);
			else
				repeat(&w, r, unit, -n);
			if (r->overrun || w.overrun)
				return FLIC_ERR_BITSTREAM;
		}
		y++;
		rows--;
	}
	return FLIC_OK;
}

/* The whole picture as it is. Some writers pad the rows: to four bytes with 8
 * bits per pixel, to two pixels with more. The size of the chunk tells. */
static int read_copy(Flic *f, Reader *r)
{
	unsigned int padded = f->bpp == 1 ? (f->row + 3) & ~3u : (f->info.width + 1) / 2 * 2 * f->bpp;
	unsigned int y, pad = (size_t)(r->end - r->p) >= (size_t)padded * f->info.height ? padded - f->row : 0;
	for (y = 0; y < f->info.height; y++)
	{
		Row w = row_at(f, y);
		copy(&w, r, f->row);
		take(r, pad);
		if (r->overrun)
			return FLIC_ERR_BITSTREAM;
	}
	return FLIC_OK;
}

static int read_frame(Flic *f, const u8 *p, size_t size)
{
	const u8 *end = p + size;
	unsigned int chunks = rd16(p + 6);
	int res = FLIC_OK;

	p += FRAME_HEADER_SIZE;
	while (chunks-- && end - p >= 6)
	{
		size_t n = rd32(p);
		int err = FLIC_OK, type = rd16(p + 4);
		Reader r = {p + 6, end, 0};

		if (n < 6)
			return FLIC_ERR_BITSTREAM;
		if (n > (size_t)(end - p))
		{
			res = FLIC_ERR_BITSTREAM;
			n = end - p;
		}
		/* an uncompressed picture may announce a wrong size: its own is known */
		if (type != CHUNK_COPY && type != CHUNK_DTA_COPY)
			r.end = p + n;
		else if (n - 6 >= (size_t)f->row * f->info.height)
			r.end = p + n;

		switch (type)
		{
		case CHUNK_COLOR_256:
		case CHUNK_COLOR_64:
			/* files of more than 8 bits may have one, of no use */
			if (f->bpp == 1)
				read_palette(f, &r, type == CHUNK_COLOR_64);
			break;
		case CHUNK_DELTA_FLI:
			err = f->bpp == 1 ? read_delta_fli(f, &r) : FLIC_ERR_BITSTREAM;
			break;
		case CHUNK_DELTA_FLC:
		case CHUNK_DTA_DELTA:
			err = read_delta_flc(f, &r);
			break;
		case CHUNK_BLACK:
			memset(f->pixels, 0, (size_t)f->row * f->info.height);
			break;
		case CHUNK_BYTE_RUN:
			err = read_runs(f, &r, 1);
			break;
		case CHUNK_DTA_RUN:
			err = read_runs(f, &r, f->bpp);
			break;
		case CHUNK_COPY:
		case CHUNK_DTA_COPY:
			err = read_copy(f, &r);
			break;
		default:
			/* thumbnails, labels, masks */
			break;
		}
		if (err || r.overrun)
			res = FLIC_ERR_BITSTREAM;
		p += n;
	}
	return res;
}

/* The next picture from *pos on, or NULL; *pos goes past it. */
static const u8 *find_frame(const Flic *f, size_t *pos, size_t *size)
{
	while (f->size - *pos >= 6)
	{
		const u8 *p = f->data + *pos;
		size_t left = f->size - *pos, n = rd32(p);
		unsigned int type = rd16(p + 4);
		if (n < 6)
			return NULL;
		if (n > left)
			n = left;
		*pos += n;
		if ((type == CHUNK_FRAME || type == CHUNK_FRAME_MAX) && n >= FRAME_HEADER_SIZE)
		{
			*size = n;
			return p;
		}
	}
	return NULL;
}

/* A frame of an FLC file may have its own duration, in the first of four
 * fields that are zero otherwise. The last two are a size, for overlays. */
static unsigned int frame_duration(const Flic *f, const u8 *p)
{
	unsigned int delay = rd16(p + 8);
	return f->type != FILE_FLI && delay && !rd16(p + 10) ? delay : f->info.frame_duration;
}

Flic *flic_open(const unsigned char *data, size_t size, int *err)
{
	Flic *f;
	FlicInfo *info;
	const u8 *p;
	size_t pos, n;
	unsigned int dx, dy, announced;

	*err = FLIC_ERR_BITSTREAM;
	if (size < HEADER_SIZE)
		return NULL;
	*err = FLIC_ERR_MEMORY;
	f = calloc(1, sizeof(*f));
	if (!f)
		return NULL;
	f->data = data;
	f->size = size;
	f->pos = HEADER_SIZE;
	f->type = rd16(data + 4);
	info = &f->info;
	announced = rd16(data + 6);
	info->width = rd16(data + 8);
	info->height = rd16(data + 10);
	info->depth = rd16(data + 12);
	info->sar_num = info->sar_den = 1;

	*err = FLIC_ERR_VARIANT;
	if (f->type != FILE_FLI && f->type != FILE_FLC && f->type != FILE_FLC_DEEP)
		goto fail;
	if (!info->depth)
		info->depth = 8;
	/* FLX files announce 16 bits for the 15 they use */
	if (f->type == FILE_FLC && info->depth == 16)
		info->depth = 15;
	if (info->depth != 8 && info->depth != 15 && info->depth != 16 && info->depth != 24)
		goto fail;
	if (f->type == FILE_FLI && info->depth != 8)
		goto fail;
	/* some games put the first frame right after the size */
	if (rd16(data + 16) == CHUNK_FRAME)
		goto fail;

	*err = FLIC_ERR_BITSTREAM;
	if (!info->width || !info->height || (size_t)info->width * info->height > MAX_PIXELS)
		goto fail;
	f->bpp = (info->depth + 7) / 8;
	f->row = info->width * f->bpp;

	if (f->type == FILE_FLI)
	{
		info->timescale = 70;
		info->frame_duration = rd16(data + 16) ? rd16(data + 16) : 5;
	}
	else
	{
		info->timescale = 1000;
		info->frame_duration = rd32(data + 16) ? rd32(data + 16) : 70;
		/* "width and height of a square rectangle": 6 and 5 for the tall
		 * pixels of 320x200 */
		dx = rd16(data + 38);
		dy = rd16(data + 40);
		if (dx && dy && dx != dy && dx <= 2 * dy && dy <= 2 * dx)
		{
			info->sar_num = dy;
			info->sar_den = dx;
		}
	}
	if (info->frame_duration > 3600 * info->timescale)
		goto fail;

	/* The header does not count the frame at the end that leads back to the
	 * first picture. Without a count, all are shown. */
	pos = f->pos;
	while ((p = find_frame(f, &pos, &n)) && (!announced || info->frames < announced))
	{
		info->frames++;
		info->duration += frame_duration(f, p);
	}
	if (!info->frames)
		goto fail;

	*err = FLIC_ERR_MEMORY;
	f->pixels = calloc(info->height, f->row);
	if (!f->pixels)
		goto fail;
	*err = FLIC_OK;
	return f;
fail:
	flic_close(f);
	return NULL;
}

const FlicInfo *flic_info(const Flic *flic)
{
	return &flic->info;
}

int flic_next(Flic *f, unsigned int *duration, int *err)
{
	size_t size;
	const u8 *p;
	*err = FLIC_OK;
	if (f->index >= f->info.frames || !(p = find_frame(f, &f->pos, &size)))
		return 0;
	f->index++;
	*duration = frame_duration(f, p);
	*err = read_frame(f, p, size);
	return 1;
}

void flic_rgb(const Flic *f, unsigned char *out, size_t stride)
{
	unsigned int x, y, w = f->info.width;
	for (y = 0; y < f->info.height; y++, out += stride)
	{
		const u8 *s = f->pixels + (size_t)y * f->row;
		u8 *d = out;
		for (x = 0; x < w; x++, d += 3, s += f->bpp)
		{
			unsigned int v;
			switch (f->info.depth)
			{
			case 8:
				memcpy(d, f->palette[*s], 3);
				break;
			case 15:
				v = rd16(s);
				d[0] = (v >> 7 & 0xF8) | (v >> 12 & 7);
				d[1] = (v >> 2 & 0xF8) | (v >> 7 & 7);
				d[2] = (v << 3 & 0xF8) | (v >> 2 & 7);
				break;
			case 16:
				v = rd16(s);
				d[0] = (v >> 8 & 0xF8) | (v >> 13 & 7);
				d[1] = (v >> 3 & 0xFC) | (v >> 9 & 3);
				d[2] = (v << 3 & 0xF8) | (v >> 2 & 7);
				break;
			default:
				d[0] = s[2], d[1] = s[1], d[2] = s[0];
			}
		}
	}
}

void flic_close(Flic *f)
{
	if (!f)
		return;
	free(f->pixels);
	free(f);
}

/*
 * pitvham: turns RGB frames into Amiga HAM6 frames, for the pitv service.
 *
 *   pitvham <width> <height>          frames of RGB24 on stdin
 *   pitvham <width> <height> --test   a moving test pattern instead
 *
 * Each frame written to stdout is 16 colours (big-endian 0x0RGB words, for
 * COLOR00 to COLOR15) followed by the six bitplanes, one after the other,
 * width/8 bytes per row: the layout of a 6-plane BitMap whose planes are
 * consecutive in memory.
 *
 * In HAM6 a pixel either takes one of the 16 colours, or keeps the
 * colour of the pixel to its left with one of red, green or blue changed
 * (4 bits each). The 16 colours are chosen for each frame by median cut
 * (colour 0, also the border, is black), and each pixel then takes
 * whichever of the 16 colours or the three changes comes nearest, with
 * the error carried on to the next pixel.
 *
 * Build: cc -O2 -o pitvham pitvham.c -lm
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define COLOURS 16

struct box {
	int lo[3], hi[3];       /* inclusive ranges of 4-bit levels */
	long count;
};

static long hist[4096];             /* pixels per 12-bit colour */
static int pal[COLOURS][3];         /* the frame's colours, 4-bit levels */

static void box_shrink(struct box *b)
{
	int lo[3] = { 15, 15, 15 }, hi[3] = { 0, 0, 0 };
	long count = 0;
	for (int r = b->lo[0]; r <= b->hi[0]; r++)
		for (int g = b->lo[1]; g <= b->hi[1]; g++)
			for (int bl = b->lo[2]; bl <= b->hi[2]; bl++) {
				long n = hist[(r << 8) | (g << 4) | bl];
				if (!n)
					continue;
				count += n;
				int c[3] = { r, g, bl };
				for (int i = 0; i < 3; i++) {
					if (c[i] < lo[i])
						lo[i] = c[i];
					if (c[i] > hi[i])
						hi[i] = c[i];
				}
			}
	b->count = count;
	if (count)
		for (int i = 0; i < 3; i++) {
			b->lo[i] = lo[i];
			b->hi[i] = hi[i];
		}
}

/* Splits the box with the most pixels times the widest side, at the
   median of that side. Returns 0 when no box can be split. */
static int split(struct box *boxes, int n)
{
	int best = -1, axis = 0;
	long score = 0;
	for (int i = 0; i < n; i++)
		for (int a = 0; a < 3; a++) {
			long s = boxes[i].count * (boxes[i].hi[a] - boxes[i].lo[a]);
			if (s > score) {
				score = s;
				best = i;
				axis = a;
			}
		}
	if (best < 0)
		return 0;
	struct box *b = &boxes[best];
	long levels[16] = { 0 }, half = b->count / 2, sum = 0;
	for (int r = b->lo[0]; r <= b->hi[0]; r++)
		for (int g = b->lo[1]; g <= b->hi[1]; g++)
			for (int bl = b->lo[2]; bl <= b->hi[2]; bl++) {
				int c[3] = { r, g, bl };
				levels[c[axis]] += hist[(r << 8) | (g << 4) | bl];
			}
	int cut = b->lo[axis];
	for (; cut < b->hi[axis]; cut++) {
		sum += levels[cut];
		if (sum >= half)
			break;
	}
	if (cut >= b->hi[axis])
		cut = b->hi[axis] - 1;
	struct box *nb = &boxes[n];
	*nb = *b;
	b->hi[axis] = cut;
	nb->lo[axis] = cut + 1;
	box_shrink(b);
	box_shrink(nb);
	return 1;
}

static void choose_palette(const uint8_t *rgb, int pixels)
{
	struct box boxes[COLOURS];
	int n = 1;

	memset(hist, 0, sizeof(hist));
	for (int i = 0; i < pixels; i++, rgb += 3)
		hist[((rgb[0] >> 4) << 8) | ((rgb[1] >> 4) << 4) | (rgb[2] >> 4)]++;

	boxes[0] = (struct box){ { 0, 0, 0 }, { 15, 15, 15 }, 0 };
	box_shrink(&boxes[0]);
	while (n < COLOURS - 1 && split(boxes, n))
		n++;

	/* Colour 0 is black (the border, and letterboxing); the others are
	   the boxes' weighted means. Unused ones repeat black. */
	memset(pal, 0, sizeof(pal));
	for (int i = 0; i < n; i++) {
		struct box *b = &boxes[i];
		double s[3] = { 0, 0, 0 };
		long count = 0;
		for (int r = b->lo[0]; r <= b->hi[0]; r++)
			for (int g = b->lo[1]; g <= b->hi[1]; g++)
				for (int bl = b->lo[2]; bl <= b->hi[2]; bl++) {
					long k = hist[(r << 8) | (g << 4) | bl];
					s[0] += k * r;
					s[1] += k * g;
					s[2] += k * bl;
					count += k;
				}
		if (!count)
			continue;
		for (int a = 0; a < 3; a++)
			pal[i + 1][a] = (int)(s[a] / count + 0.5);
	}
}

/* Perceptual weights for the error (green counts most, blue least) */
static inline long dist(int r, int g, int b)
{
	return 3L * r * r + 4L * g * g + 2L * b * b;
}

static void to_ham(const uint8_t *rgb, int width, int height, uint8_t *planes)
{
	int bpr = width / 8;
	long plane_size = (long)bpr * height;

	memset(planes, 0, plane_size * 6);
	for (int y = 0; y < height; y++) {
		/* Levels scaled by 17 are 8-bit values (15 * 17 = 255) */
		int cur[3] = { pal[0][0] * 17, pal[0][1] * 17, pal[0][2] * 17 };
		int carry[3] = { 0, 0, 0 };
		for (int x = 0; x < width; x++) {
			const uint8_t *p = rgb + ((long)y * width + x) * 3;
			int want[3];
			for (int a = 0; a < 3; a++) {
				want[a] = p[a] + carry[a] * 7 / 16;
				if (want[a] < 0)
					want[a] = 0;
				if (want[a] > 255)
					want[a] = 255;
			}

			/* The three changes: one component set to the nearest level */
			int value = 0, got[3];
			long best = -1;
			static const int ctrl[3] = { 2, 3, 1 };   /* R, G, B */
			for (int a = 0; a < 3; a++) {
				int level = (want[a] + 8) / 17;
				int c[3] = { cur[0], cur[1], cur[2] };
				c[a] = level * 17;
				long d = dist(c[0] - want[0], c[1] - want[1], c[2] - want[2]);
				if (best < 0 || d < best) {
					best = d;
					value = (ctrl[a] << 4) | level;
					memcpy(got, c, sizeof(got));
				}
			}
			for (int i = 0; i < COLOURS; i++) {
				long d = dist(pal[i][0] * 17 - want[0], pal[i][1] * 17 - want[1],
					pal[i][2] * 17 - want[2]);
				if (d < best) {
					best = d;
					value = i;
					got[0] = pal[i][0] * 17;
					got[1] = pal[i][1] * 17;
					got[2] = pal[i][2] * 17;
				}
			}
			for (int a = 0; a < 3; a++) {
				carry[a] = want[a] - got[a];
				cur[a] = got[a];
			}

			long offset = (long)y * bpr + (x >> 3);
			uint8_t bit = 0x80 >> (x & 7);
			for (int pl = 0; pl < 6; pl++)
				if (value & (1 << pl))
					planes[pl * plane_size + offset] |= bit;
		}
	}
}

/* A moving pattern with smooth gradients, saturated bars and sharp
   edges, which are hard for HAM */
static void test_frame(uint8_t *rgb, int width, int height, int frame)
{
	double t = frame * 0.08;
	for (int y = 0; y < height; y++)
		for (int x = 0; x < width; x++) {
			uint8_t *p = rgb + ((long)y * width + x) * 3;
			if (y < height / 4) {
				/* colour bars */
				static const uint8_t bars[8][3] = {
					{ 255, 255, 255 }, { 255, 255, 0 }, { 0, 255, 255 }, { 0, 255, 0 },
					{ 255, 0, 255 }, { 255, 0, 0 }, { 0, 0, 255 }, { 0, 0, 0 } };
				memcpy(p, bars[(x * 8 / width + frame / 25) & 7], 3);
			} else {
				double h = atan2(y - height * 0.6, x - width * 0.5) + t;
				double r = hypot(y - height * 0.6, x - width * 0.5) / (width * 0.5);
				p[0] = (uint8_t)(127.5 + 127.5 * sin(h) * (r < 1 ? r : 1));
				p[1] = (uint8_t)(127.5 + 127.5 * sin(h + 2.094) * (r < 1 ? r : 1));
				p[2] = (uint8_t)(127.5 + 127.5 * sin(h + 4.189) * (r < 1 ? r : 1));
			}
		}
	/* a white square going round */
	int sx = (int)(width * (0.5 + 0.35 * cos(t))), sy = (int)(height * (0.6 + 0.3 * sin(t)));
	for (int y = sy - 12; y < sy + 12; y++)
		for (int x = sx - 12; x < sx + 12; x++)
			if (x >= 0 && x < width && y >= 0 && y < height)
				memset(rgb + ((long)y * width + x) * 3, 255, 3);
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: pitvham <width> <height> [--test]\n");
		return 1;
	}
	int width = atoi(argv[1]), height = atoi(argv[2]);
	int test = argc > 3 && !strcmp(argv[3], "--test");
	if (width <= 0 || width % 16 || height <= 0) {
		fprintf(stderr, "pitvham: the width must be a multiple of 16\n");
		return 1;
	}
	long pixels = (long)width * height;
	uint8_t *rgb = malloc(pixels * 3);
	uint8_t *out = malloc(COLOURS * 2 + pixels / 8 * 6);
	if (!rgb || !out)
		return 1;

	for (int frame = 0;; frame++) {
		if (test) {
			/* 25 frames a second, as a broadcast has */
			static struct timespec next;
			if (!next.tv_sec)
				clock_gettime(CLOCK_MONOTONIC, &next);
			clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
			next.tv_nsec += 40000000;
			if (next.tv_nsec >= 1000000000) {
				next.tv_nsec -= 1000000000;
				next.tv_sec++;
			}
			test_frame(rgb, width, height, frame);
		}
		else if (fread(rgb, 3, pixels, stdin) != (size_t)pixels)
			break;
		choose_palette(rgb, pixels);
		for (int i = 0; i < COLOURS; i++) {
			out[2 * i] = pal[i][0];
			out[2 * i + 1] = (pal[i][1] << 4) | pal[i][2];
		}
		to_ham(rgb, width, height, out + COLOURS * 2);
		if (fwrite(out, COLOURS * 2 + pixels / 8 * 6, 1, stdout) != 1)
			break;
		fflush(stdout);
	}
	return 0;
}

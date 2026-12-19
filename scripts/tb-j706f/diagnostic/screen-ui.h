/* SPDX-License-Identifier: GPL-2.0-only */
/* In-memory test pattern. No device data is drawn apart from current contacts. */
#ifndef J706F_SCREEN_UI_H
#define J706F_SCREEN_UI_H

#define WIDTH 2560
#define HEIGHT 1600
#define CONTACTS 10
#define ALL_TARGETS 31
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

struct point {
	int x;
	int y;
	int active;
};

struct survey {
	struct point points[CONTACTS];
	unsigned int slot;
	unsigned int hits;
	unsigned int multi;
	unsigned int seen;
	int dropped;
};

struct surface {
	unsigned int *pixels;
	unsigned int pitch;
	unsigned int fb;
};

static const struct point targets[] = {
	{206, 206}, {WIDTH - 206, 206}, {WIDTH / 2, HEIGHT / 2},
	{206, HEIGHT - 206}, {WIDTH - 206, HEIGHT - 206},
};

/* Coordinates are inclusive on this controller. Keep all drawing in bounds. */
static int clamp_axis(int value, int limit)
{
	if (value < 0)
		return 0;
	return value >= limit ? limit - 1 : value;
}

static int near(const struct point *a, const struct point *b)
{
	int dx = a->x - b->x, dy = a->y - b->y;

	return dx * dx + dy * dy <= 142 * 142;
}

static void evaluate(struct survey *s)
{
	unsigned int i, k, count = 0;

	for (i = 0; i < CONTACTS; i++) {
		if (!s->points[i].active)
			continue;
		count++;
		for (k = 0; k < ARRAY_LEN(targets); k++)
			if (near(&s->points[i], &targets[k]))
				s->hits |= 1U << k;
	}
	if (count)
		s->seen = 1;
	if (count >= 2)
		s->multi = 1;
}

/* Small 5 by 7 uppercase alphabet for the freestanding initramfs. */
static const unsigned char glyphs[][7] = {
	{ 14, 17, 19, 21, 25, 17, 14 },
	{ 4, 12, 4, 4, 4, 4, 14 },
	{ 14, 17, 1, 2, 4, 8, 31 },
	{ 30, 1, 1, 14, 1, 1, 30 },
	{ 2, 6, 10, 18, 31, 2, 2 },
	{ 31, 16, 16, 30, 1, 1, 30 },
	{ 14, 16, 16, 30, 17, 17, 14 },
	{ 31, 1, 2, 4, 8, 8, 8 },
	{ 14, 17, 17, 14, 17, 17, 14 },
	{ 14, 17, 17, 15, 1, 1, 14 },
	{ 14, 17, 17, 31, 17, 17, 17 },
	{ 30, 17, 17, 30, 17, 17, 30 },
	{ 15, 16, 16, 16, 16, 16, 15 },
	{ 30, 17, 17, 17, 17, 17, 30 },
	{ 31, 16, 16, 30, 16, 16, 31 },
	{ 31, 16, 16, 30, 16, 16, 16 },
	{ 15, 16, 16, 23, 17, 17, 14 },
	{ 17, 17, 17, 31, 17, 17, 17 },
	{ 14, 4, 4, 4, 4, 4, 14 },
	{ 7, 2, 2, 2, 2, 18, 12 },
	{ 17, 18, 20, 24, 20, 18, 17 },
	{ 16, 16, 16, 16, 16, 16, 31 },
	{ 17, 27, 21, 21, 17, 17, 17 },
	{ 17, 25, 25, 21, 19, 19, 17 },
	{ 14, 17, 17, 17, 17, 17, 14 },
	{ 30, 17, 17, 30, 16, 16, 16 },
	{ 14, 17, 17, 17, 21, 18, 13 },
	{ 30, 17, 17, 30, 20, 18, 17 },
	{ 15, 16, 16, 14, 1, 1, 30 },
	{ 31, 4, 4, 4, 4, 4, 4 },
	{ 17, 17, 17, 17, 17, 17, 14 },
	{ 17, 17, 17, 17, 17, 10, 4 },
	{ 17, 17, 17, 21, 21, 21, 10 },
	{ 17, 17, 10, 4, 10, 17, 17 },
	{ 17, 17, 10, 4, 4, 4, 4 },
	{ 31, 1, 2, 4, 8, 16, 31 },
	{ 0, 0, 0, 31, 0, 0, 0 },
	{ 0, 0, 0, 0, 0, 0, 0 },
};

static void box(struct surface *f, int left, int top, int width, int height, unsigned int rgb)
{
	int x, y, right = left + width, bottom = top + height;

	if (left < 0)
		left = 0;
	if (top < 0)
		top = 0;
	if (right > WIDTH)
		right = WIDTH;
	if (bottom > HEIGHT)
		bottom = HEIGHT;
	for (y = top; y < bottom; y++)
		for (x = left; x < right; x++)
			f->pixels[y * f->pitch + x] = rgb;
}

static void ring(struct surface *f, int x, int y, int r, int thickness, unsigned int c)
{
	int i, j, d, inner = (r - thickness) * (r - thickness);

	for (j = -r; j <= r; j++) {
		for (i = -r; i <= r; i++) {
			d = i * i + j * j;
			if (d >= inner && d <= r * r && (unsigned int)(x + i) < WIDTH &&
			    (unsigned int)(y + j) < HEIGHT)
				f->pixels[(y + j) * f->pitch + x + i] = c;
		}
	}
}

static void label(struct surface *f, int y, const char *msg, int size, unsigned int color)
{
	int len = 0, i, j, k, start;

	while (msg[len])
		len++;
	start = (WIDTH - (len * 6 - 1) * size) / 2;
	for (i = 0; i < len; i++) {
		char c = msg[i];
		int n = c >= '0' && c <= '9' ? c - '0' :
			c >= 'A' && c <= 'Z' ? c - 'A' + 10 : c == '-' ? 36 : 37;

		for (j = 0; j < 7; j++)
			for (k = 0; k < 5; k++)
				if (glyphs[n][j] & (16 >> k))
					box(f, start + (6*i + k)*size, y + j*size,
					    size, size, color);
	}
}

static void paint(struct surface *f, const struct survey *s, int input, int remain)
{
	static const unsigned int bars[] = {
		0xee4248, 0x46db85, 0x5470f5, 0x28c9dc, 0xd858e6, 0xf4d15a,
		0xe2e2e2, 0x959595, 0x484848, 0x000000,
	};
	const unsigned int white = 0xeaf2ff, sky = 0x54c8fa, mint = 0x49e9ac;
	int done = s->hits == ALL_TARGETS && s->multi;
	char timer[] = "AUTO RESTART IN 00 S";
	unsigned int i;

	box(f, 0, 0, WIDTH, HEIGHT, 0x080f19);
	box(f, 14, 14, WIDTH-28, HEIGHT-28, 0x415269);
	box(f, 18, 18, WIDTH-36, HEIGHT-36, 0x080f19);
	label(f, 90, "TB-J706F   DISPLAY AND TOUCH", 8, sky);
	label(f, 225, !input ? "TOUCH NOT READY" : done ? "TOUCH PASSED" :
	      s->hits == ALL_TARGETS ? "USE TWO FINGERS" : "TAP ALL FIVE TARGETS",
	      13, !input ? 0xffb768 : done ? mint : white);
	for (i = 0; i < 10; i++)
		box(f, 480 + 160*i, 410, 160, 102, bars[i]);

	for (i = 0; i < ARRAY_LEN(targets); i++) {
		int x = targets[i].x, y = targets[i].y;
		int hit = (s->hits >> i) & 1;
		unsigned int color = hit ? mint : sky;

		ring(f, x, y, 124, 4, hit ? 0x205643 : 0x203951);
		ring(f, x, y, 100, 13, color);
		ring(f, x, y, hit ? 50 : 22, hit ? 50 : 22, color);
	}
	for (i = 0; i < CONTACTS; i++)
		if (s->points[i].active)
			ring(f, s->points[i].x, s->points[i].y, 60, 10, white);
	for (i = 0; i < 5; i++)
		box(f, 960 + i*132, 1080, 112, 16, s->hits & (1U << i) ? mint : 0x263748);
	label(f, 1168, s->multi ? "TWO FINGERS OK" : "TWO FINGERS TOGETHER", 9,
	      s->multi ? mint : white);
	timer[16] = '0' + remain / 10;
	timer[17] = '0' + remain % 10;
	label(f, 1376, timer, 8, 0xb0c0d2);
}
#endif

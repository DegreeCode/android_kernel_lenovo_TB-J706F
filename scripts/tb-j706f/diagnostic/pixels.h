/* SPDX-License-Identifier: GPL-2.0-only */
/* TB-J706F display test card, linear 2560 x 1600 XRGB8888. */
#ifndef J706F_PIXELS_H
#define J706F_PIXELS_H

enum {
	card_ink = 0x07162d, card_white = 0xffffff, card_gold = 0xffe04c,
};

static void card_box(__u32 *p, int x, int y, int w, int h, __u32 color)
{
	int i, j;

	for (j = y; j < y + h; j++)
		for (i = x; i < x + w; i++)
			p[j * 2560 + i] = color;
}

/* Half-pixel centers put each diameter exactly across the panel split. */
static void card_ring(__u32 *p, int cx, int cy, int inner, int outer, __u32 color)
{
	int i = inner, o = outer, y;

	for (y = 0; y < outer; y++) {
		int v = (2 * y + 1) * (2 * y + 1);

		while (i && (2 * i - 1) * (2 * i - 1) + v > 4 * inner * inner)
			i--;
		while ((2 * o - 1) * (2 * o - 1) + v > 4 * outer * outer)
			o--;
		card_box(p, cx - o, cy + y, o - i, 1, color);
		card_box(p, cx + i, cy + y, o - i, 1, color);
		card_box(p, cx - o, cy - y - 1, o - i, 1, color);
		card_box(p, cx + i, cy - y - 1, o - i, 1, color);
	}
}

static void card_type(__u32 *p, int x, int y, const char *text, int s, __u32 color)
{
	static const unsigned char letters[][7] = {
		['0'] = {14, 17, 17, 17, 17, 17, 14}, ['1'] = {4, 12, 4, 4, 4, 4, 14},
		['2'] = {30, 1, 1, 14, 16, 16, 31}, ['3'] = {30, 1, 1, 14, 1, 1, 30},
		['4'] = {2, 6, 10, 18, 31, 2, 2}, ['5'] = {31, 16, 16, 30, 1, 1, 30},
		['6'] = {14, 16, 16, 30, 17, 17, 14}, ['7'] = {31, 1, 2, 4, 4, 8, 8},
		['8'] = {14, 17, 17, 14, 17, 17, 14}, ['9'] = {14, 17, 17, 15, 1, 1, 14},
		['A'] = {14, 17, 17, 31, 17, 17, 17}, ['B'] = {30, 17, 17, 30, 17, 17, 30},
		['E'] = {31, 16, 16, 30, 16, 16, 31}, ['F'] = {31, 16, 16, 30, 16, 16, 16},
		['J'] = {7, 2, 2, 2, 2, 18, 12}, ['L'] = {16, 16, 16, 16, 16, 16, 31},
		['M'] = {17, 27, 21, 21, 17, 17, 17}, ['R'] = {30, 17, 17, 30, 20, 18, 17},
		['T'] = {31, 4, 4, 4, 4, 4, 4}, ['X'] = {17, 17, 10, 4, 10, 17, 17},
		['-'] = {0, 0, 0, 31, 0, 0, 0},
	};
	int i, j;

	for (; *text; text++, x += 6 * s)
		for (j = 0; j < 7; j++)
			for (i = 0; i < 5; i++)
				if (letters[(unsigned char)*text][j] & (16 >> i))
					card_box(p, x + i*s, y + j*s, s, s, color);
}

/* Each control point anchors one ridge. Fill horizontal spans down to the lake. */
struct card_peak { short x, y; };

static void card_range(__u32 *p, const struct card_peak *a, __u32 color,
		       __u32 light, __u32 shadow)
{
	for (; a->x < 2560; a++) {
		const struct card_peak *b = a + 1;
		int left = a->y > b->y;
		int top = left ? b->y : a->y;
		int bottom = left ? a->y : b->y;
		int width = b->x - a->x, h = bottom - top;
		int y;

		for (y = top; y < 1080; y++) {
			int cut = y < bottom ? (bottom - y) * width / h : 0;

			card_box(p, a->x + (left ? cut : 0), y, width - cut, 1, color);
			if (y < bottom + h / 2) {
				int start = (y-top) * width * 4 / (9*h);
				int end = y < bottom ? width-cut :
					  width - (y-bottom) * width * 2 / (3*h);

				card_box(p, left ? b->x-end : a->x+start, y, end-start,
					 1, left ? light : shadow);
			}
		}
	}
}

static void card_scenery(__u32 *p)
{
	static const __u32 sky[] = {
		0x07162d, 0x103264, 0x1684bd, 0x77d6cf, 0xffc68f,
		0xff8770, 0xff9d86, 0xe0657f, 0x485197, 0x132a52,
	};
	static const struct card_peak far[] = {
		{0, 450}, {210, 615}, {290, 577}, {505, 735}, {585, 675}, {752, 725},
		{965, 581}, {1120, 670}, {1290, 620}, {1460, 722}, {1730, 508},
		{1820, 580}, {1970, 465}, {2130, 587}, {2290, 510}, {2560, 665},
	};
	static const struct card_peak middle[] = {
		{0, 661}, {215, 776}, {342, 710}, {510, 829}, {605, 815}, {755, 884},
		{969, 758}, {1050, 780}, {1180, 710}, {1420, 824}, {1570, 720},
		{1610, 747}, {1830, 608}, {1920, 651}, {2170, 370}, {2280, 535},
		{2330, 535}, {2450, 677}, {2560, 725},
	};
	static const struct card_peak near[] = {
		{0, 565}, {139, 652}, {226, 637}, {450, 835}, {577, 867}, {859, 985},
		{1110, 863}, {1410, 949}, {1601, 867}, {1700, 897}, {1800, 826},
		{1980, 914}, {2180, 740}, {2260, 724}, {2470, 505}, {2560, 553},
	};
	unsigned int seed = 13;
	int x, y, i;

	/* Interpolate red and blue in parallel on each scanline. */
	for (y = 0; y < 1340; y++) {
		__u32 a = sky[y / 160], b = sky[y / 160 + 1];
		unsigned int t = y % 160 * 256 / 160;
		unsigned int rb = 0xff00ff, g = 0x00ff00;

		card_box(p, 0, y, 2560, 1,
			 ((((a & rb) * (256-t) + (b & rb) * t) >> 8) & rb) |
			 ((((a & g) * (256-t) + (b & g) * t) >> 8) & g));
	}
	for (i = 0; i < 140; i++) {
		seed = seed * 1664525 + 1013904223;
		x = 60 + (seed >> 16) % 2440;
		y = 64 + seed % 305;
		if (y < 196 && (x < 720 || x > 1680))
			continue;
		card_box(p, x, y, 2, 2, card_white);
		if (!(i % 11)) {
			card_box(p, x-7, y, 16, 2, card_white);
			card_box(p, x, y-7, 2, 16, card_white);
		}
	}
	card_ring(p, 640, 604, 0, 190, 0xfff6c5);
	card_box(p, 320, 554, 205, 8, 0xfff6c5);
	card_box(p, 238, 569, 157, 4, 0xfff6c5);
	card_box(p, 727, 490, 283, 6, 0xfff6c5);
	card_box(p, 875, 502, 185, 4, 0xfff6c5);
	card_range(p, far, 0xd05a79, 0xfa8d74, 0xbc4477);
	card_range(p, middle, 0x78448b, 0xed8491, 0x4c3783);
	card_range(p, near, 0x283365, 0x5356a1, 0x132a52);
	for (i = 0; i < 540; i++) {
		seed = seed * 1664525 + 1013904223;
		x = (seed >> 16) % 2400;
		y = 1080 + seed % 250;
		card_box(p, x, y, 14 + seed % 120, 4, x > 470 && x < 740 ?
			 0xffde8f : (seed & 1) ? 0x994e8a : 0xd87194);
	}
	/* A tapered shore and staggered pine silhouettes on each side. */
	for (i = 0; i < 2; i++) {
		int length = i ? 660 : 434, base = i ? 1174 : 1134;

		for (x = 0; x < length; x += 24) {
			int offset = i ? 2536 - x : x;
			int rise = (length - x) / 3;
			int h, j;

			card_box(p, offset, base-rise, 24, rise, card_ink);
			if (x < 48 || rise < 18)
				continue;
			seed = seed * 1664525 + 1013904223;
			h = 12 + ((seed >> 16) % 36 + 20) * rise / 100;
			for (j = 0; j < h; j++) {
				int w = 1 + j/6 + (j % (h/3))/5;

				card_box(p, offset + 12 - w, base - rise - h + j + 10,
					 w * 2, 1, card_ink);
			}
		}
	}
	card_box(p, 0, 1340, 2560, 260, card_ink);
}

static void card_chart(__u32 *p)
{
	static const __u32 swatch[] = {
		0xff0000, 0x00ff00, 0x0000ff, 0x00ffff, 0xff00ff, 0xffff00,
	};
	int i, s;

	card_scenery(p);
	for (i = 0; i < 2; i++) {
		int x = i ? 2348 : 80;

		card_type(p, x, 88, i ? "TR" : "TL", 12, card_white);
		card_type(p, x, 1420, i ? "BR" : "BL", 12, card_white);
		card_box(p, 28, i ? 1568 : 28, 2504, 4, card_white);
		card_box(p, i ? 2528 : 28, 28, 4, 1544, card_white);
		for (s = 64; s < 2497; s += 64) {
			int h = s % 320 ? 14 : 36;

			card_box(p, s-2, i ? 1568-h : 32, 4, h, card_white);
		}
		for (s = 80; s < 1521; s += 80) {
			int w = s % 400 ? 14 : 36;

			card_box(p, i ? 2528-w : 32, s-2, w, 4, card_white);
		}
		card_box(p, i ? 2298 : 256, 88, 6, 84, card_gold);
		card_box(p, i ? 2298 : 256, 1420, 6, 84, card_gold);
		card_type(p, i ? 1966 : 420, 1374, "FRAME", 6, card_gold);
		for (s = 0; s < 6; s++)
			card_box(p, (i ? 1392 : 640) + 88*s, 1395, 88, 82, swatch[s]);
		for (s = 0; s < 16; s++)
			card_box(p, (i ? 1392 : 640) + 33*s, 1477, 33, 34,
				 0x111111 * s);
	}
	card_type(p, 304, 102, "TB-J706F", 8, card_white);
	card_type(p, 1736, 102, "2560 X 1600", 8, card_white);
	card_ring(p, 1280, 800, 246, 354, card_ink);
	card_ring(p, 1280, 800, 253, 260, card_white);
	card_ring(p, 1280, 800, 340, 347, card_white);
	card_ring(p, 1280, 800, 54, 76, card_ink);
	card_ring(p, 1280, 800, 61, 69, card_white);
	card_box(p, 1273, 0, 14, 1600, card_ink);
	card_box(p, 0, 793, 2560, 14, card_ink);
}

/* Frame 0 initializes the entire buffer. Reuse it for frames 1 through 31. */
static void draw_frame(__u32 *pixels, unsigned int frame)
{
	static const short orbit[] = {
		0, 59, 115, 167, 212, 249, 277, 294, 300, 294, 277, 249, 212, 167, 115, 59,
		0, -59, -115, -167, -212, -249, -277, -294,
		-300, -294, -277, -249, -212, -167, -115, -59,
	};
	char number[] = "00";
	unsigned int i;
	int x, y;

	frame &= 31;
	if (!frame)
		card_chart(pixels);
	number[0] += (frame + 1) / 10;
	number[1] += (frame + 1) % 10;
	for (i = 0; i < 2; i++) {
		x = i ? 1965 : 419;
		card_box(pixels, x, 1428, 176, 112, card_ink);
		card_type(pixels, x, 1428, number, 16, card_white);
	}
	for (i = 0; i < 32; i++) {
		x = 1280 + orbit[i];
		y = 800 + orbit[(i + 24) & 31];
		card_ring(pixels, x, y, 0, 35, card_ink);
	}
	card_box(pixels, 1277, 0, 6, 1600, card_white);
	card_box(pixels, 0, 797, 2560, 6, card_white);
	card_ring(pixels, 1280, 800, 0, 28, card_ink);
	card_ring(pixels, 1280, 800, 0, 20, card_gold);
	for (i = 0; i < 32; i++) {
		x = 1280 + orbit[i];
		y = 800 + orbit[(i + 24) & 31];
		card_ring(pixels, x, y, 0, i == frame ? 35 : 8,
			  i < frame ? card_gold : card_white);
	}
	card_ring(pixels, 1280 + orbit[frame], 800 + orbit[(frame + 24) & 31],
		  0, 28, card_gold);
}
#endif

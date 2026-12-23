// SPDX-License-Identifier: GPL-2.0-only
#define WIDTH 1440
#define HEIGHT 1600

/* A one-pixel grid, circular alignment marks, up arrow and asymmetric L/R. */
static uint32_t pixel(int x, int y, int right)
{
	static const uint8_t letters[][7] = {
		{ 16, 16, 16, 16, 16, 16, 31 },
		{ 30, 17, 17, 30, 20, 18, 17 },
	};
	static const uint32_t bars[] = {
		0xf3f8fd, 0xffdb58, 0x52e7ef, 0x50d496, 0xee6cce, 0xfd6659, 0x537fff,
	};
	uint32_t accent = right ? 0xff9760 : 0x40e0ce;
	int u = x - WIDTH / 2, v = y - HEIGHT / 2;
	int a = abs(u), b = abs(v), r = u * u + v * v;

	if (x < 6 || x >= WIDTH - 6 || y < 6 || y >= HEIGHT - 6)
		return accent;
	if (v >= 635 && v < 705 && u >= -490 && u < 490)
		return bars[(u + 490) / 140];
	if (v >= -733 && v < -620 && a <= v + 733 && a >= v + 700)
		return accent;
	if (a < 120 && b < 168 && (letters[right][(v + 168) / 48] & (16 >> ((u + 120) / 48))))
		return 0xf3f8fd;
	if (r < 250 * 250)
		return 0x101a2b;
	if ((r >= 250 * 250 && r < 258 * 258) || (r >= 554 * 554 && r < 558 * 558))
		return accent;
	if (r >= 402 * 402 && r < 404 * 404)
		return 0xb4c5d9;
	if ((a < 4 && b < 600) || (b < 4 && a < 600))
		return accent;
	if ((a % 80 == 0 && b % 80 < 9) || (b % 80 == 0 && a % 80 < 9))
		return 0xc9d9ee;
	if (!(a % 80) || !(b % 80))
		return 0x485974;
	return 0x0a111f;
}

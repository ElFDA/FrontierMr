// gif_dump <file.gif>: writes "w h" and then for each frame "delay_ms" and w*h*4 bytes RGBA to stdout
// (the test of fe_gif.cpp, see gif_test.py)
#include <stdio.h>
#include "../../../fe_gif.h"

int main(int argc, char **argv)
{
	if (argc < 2) return 2;
	FILE *fp = fopen(argv[1], "rb");
	if (!fp) return 2;
	std::vector<uint8_t> data;
	uint8_t buf[65536];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) data.insert(data.end(), buf, buf + n);
	fclose(fp);

	int w = 0, h = 0;
	std::vector<std::vector<uint32_t>> frames;
	std::vector<int> delays;
	int count = fe_gif_decode(data, &w, &h, [&](const uint32_t *px, int ms)
	{
		frames.push_back(std::vector<uint32_t>(px, px + (size_t)w * h));
		delays.push_back(ms);
		return 1;
	});
	printf("%d %d %d\n", w, h, count);
	for (int i = 0; i < count; i++)
	{
		printf("%d\n", delays[i]);
		for (size_t j = 0; j < frames[i].size(); j++)
		{
			uint32_t p = frames[i][j];
			putchar((p >> 16) & 255); putchar((p >> 8) & 255); putchar(p & 255); putchar(p >> 24);
		}
		putchar('\n');
	}
	return 0;
}

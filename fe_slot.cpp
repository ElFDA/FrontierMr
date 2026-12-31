// Frontier: which file entry of a core takes a game (see fe_slot.h).
#include <ctype.h>
#include <string.h>

#include "fe_slot.h"

int fe_ext_takes(const char *exts, const char *path)
{
	const char *slash = strrchr(path, '/'), *dot = strrchr(path, '.');
	if (!dot || (slash && dot < slash) || !dot[1] || strlen(dot + 1) > 3) return 0;
	char ext[4] = "   ";
	for (int i = 0; dot[1 + i]; i++) ext[i] = toupper((unsigned char)dot[1 + i]);

	size_t len = strcspn(exts, ",;");
	for (size_t at = 0; at < len; at += 3)
	{
		int ok = 1;
		for (size_t i = 0; i < 3 && ok; i++)
		{
			char c = at + i < len ? toupper((unsigned char)exts[at + i]) : ' ';
			if (c == '*') break;
			if (c == '?' ? ext[i] == ' ' : c != ext[i]) ok = 0;
		}
		if (ok) return 1;
	}
	return 0;
}

int fe_slot_score(const char *p, int num, char type, int index, const char *path)
{
	if (p[0] != type) return 0;
	const char *exts = strchr(p, ',');
	int takes = exts && fe_ext_takes(exts + 1, path);
	return (takes ? 2 : 0) + (num == index ? 1 : 0);
}

#ifndef FE_SLOT_TEST
#include "user_io.h"
#include "support/arcade/mra_loader.h"

int fe_mgl_entry(const char *p, int num, const mgl_struct *mgl)
{
	const mgl_item_struct *item = &mgl->item[mgl->current];
	// the other MGLs: by the number, as they always were
	if (strncmp(get_rbf_dir(), "frontier/launch", 15)) return num == item->index && p[0] == item->type;

	// (the menu can be drawn again, with the same entry at another line)
	static int current = -1, best = 0, best_num = -1;
	if (current != mgl->current || item->submenu < 0) best = 0;
	current = mgl->current;
	int score = fe_slot_score(p, num, item->type, item->index, item->path);
	if (!score || score < best || (score == best && num != best_num)) return 0;
	best = score;
	best_num = num;
	return 1;
}
#endif

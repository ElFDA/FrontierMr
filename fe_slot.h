// Frontier: which file entry of a core ("FS1,SFCSMCBINBS ,Load;") takes a game started by an MGL.
// The number of the entry (the index of the MGL) changes between the versions of a core: for the games
// started by Frontier the extensions of the entry decide, the number only among entries that take the file.
#pragma once

// 1 if the extension list (3 characters each, padded with spaces, '?' any character, '*' the rest) has that of path
int fe_ext_takes(const char *exts, const char *path);

// 3 = number and extension, 2 = extension only, 1 = number only, 0 = not this entry.
// p: the entry of the config string; num: its number; type, index, path: those of the MGL
int fe_slot_score(const char *p, int num, char type, int index, const char *path);

struct mgl_struct;
// 1 if the entry p of the core's menu is the best one so far for the current item of the MGL
int fe_mgl_entry(const char *p, int num, const mgl_struct *mgl);

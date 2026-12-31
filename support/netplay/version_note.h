#ifndef NETPLAY_VERSION_NOTE_H
#define NETPLAY_VERSION_NOTE_H
// The server's version (SPEC.md 7, Version): what GET /version says of it.
#include <string>

extern const char *const netplay_version;   // this Main's ("dev" unless a release built it)

// version_note: the notice for a player, "" for none: a release MiSTer (mine
// not "dev") tells when the server is not an official release, older (no
// /version: its code not 200), or of another version. code -1 (no answer):
// none here.
std::string version_note(const char *mine, int code, const std::string &body);

// online_note (SPEC.md 1.2, Updates): the notice when update_all (downloader,
// the release's database) brought a MiSTer_online other than the netplay
// binary running as <fat>/MiSTer; "" otherwise (another binary runs, e.g.
// through MiSTer.ini main=, or there is no MiSTer_online).
std::string online_note(const char *self, const char *fat);
#endif

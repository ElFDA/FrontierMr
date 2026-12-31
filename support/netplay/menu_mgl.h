// The main menu's matchmaker (SPEC.md 7, "The menu's Host and
// Join"): Netplay > Host and Netplay > Join are RAM folders of MGL files, one
// per server game and per waiting room. Picking one loads the system's newest
// netplay core (the MGL's <rbf>); the core's Main reads the MGL it was started
// from and gets the game (it hosts) or joins the room, as the BS-X town's
// matchmaker does. Pure logic here (the x86 tests build it); netplay.cpp keeps
// the folders and reads the MGL.
#ifndef MENU_MGL_H
#define MENU_MGL_H

#include <set>
#include <string>
#include <utility>
#include <vector>

struct MenuSystem
{
	const char *core;     // the server's name for it (a room's core, /roms?core=)
	const char *rbf;      // the netplay core's file name before its date (in _Netplay)
	const char *folder;   // its folder in Host (a leading _, or the menu hides it)
	const char *label;    // in a room's name: "Alex - Contra (NES)"
};

extern const MenuSystem MENU_SYSTEMS[];
extern const int MENU_SYSTEM_COUNT;

// menu_system: the system a server core name is (case does not matter), or
// nullptr when the menu does not list it.
const MenuSystem *menu_system(const std::string &core);

// mgl_text: the MGL for a game to host (kind "game", id its md5) or a room to
// join (kind "room", id the room's): the netplay core in folder (from the SD
// card's root: "_Netplay/_Cores", or "_Netplay" on an older install) and our
// element.
std::string mgl_text(const MenuSystem &s, const char *kind, const std::string &id, const std::string &folder);

// mgl_netplay: our element of an MGL's text: the kind ("game" or "room") and
// the id (hex digits, at most 64). False when there is none or it is not ours.
bool mgl_netplay(const std::string &text, std::string *kind, std::string *id);

// The main menu's notices (part 3): which rooms are new. update() takes the
// waiting rooms of an answer (id, the notice's text) and gives the texts of
// those not seen before, oldest first; the first answer only primes (the
// rooms already there when the menu came are no news). A room that went is
// forgotten.
struct MenuNotices
{
	std::set<std::string> seen;
	bool primed = false;
	std::vector<std::string> update(const std::vector<std::pair<std::string, std::string>> &rooms);
};

// the notices' switch in Join (the file's name, the menu shows it without
// ".mgl"; "+" sorts it first)
extern const char *const MENU_NOTICES_ON;
extern const char *const MENU_NOTICES_OFF;
// its MGL: no core (an official Main that does not know it loads nothing)
std::string mgl_notices_text();

#endif

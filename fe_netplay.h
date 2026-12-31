#ifndef FE_NETPLAY_H
#define FE_NETPLAY_H

// Online play for Frontier (the engine is support/netplay, from misternetplay): which games can
// be played online, the files which start their netplay core, the open rooms of the server.
//
// The netplay cores are not part of Frontier: they are in _Netplay/_Cores (or in _Netplay, older
// releases), as misternetplay installs them, next to the normal cores.

#include <string>
#include <vector>

#include "fe_render.h"

// the folders of the cores are read again
void fe_net_reset();

// 1 if a netplay core is installed
int fe_net_cores();

// 1 if a server is set in netplay.ini (rooms need one)
int fe_net_server();

// 1 if the game (path relative to the root, "games/NES/Game.nes") has a netplay core and the
// engine can read it: not from inside a zip file (Neo Geo: a zip is a romset, it can)
int fe_net_playable(const std::string &path);

// the game is hosted (join = 0), or the room with it is joined: writes the MGL of the netplay
// core and what the engine does when it runs (NETPLAY_FRONTIER_GO). The MGL's path as
// fe_games_mgl gives it, "" if it can not be written
std::string fe_net_game(const std::string &path, const std::string &label, int join);

// what fe_net_game asked for is forgotten: another title is launched
void fe_net_cancel();

// the open rooms of the server, kept in RAM folders by the engine while the menu runs: name = path
// of the file which joins the room (relative to the root), label = "Alex - Contra (NES)"
std::vector<fe_entry> fe_net_rooms();

#endif

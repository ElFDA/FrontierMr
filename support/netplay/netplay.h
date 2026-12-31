// netplay.h — NES, SNES, Game Boy 2P, arcade and Neo Geo lockstep netplay, Main_MiSTer integration (SPEC.md 7, 10, 11, 12, 14)

#ifndef NETPLAY_H
#define NETPLAY_H

void netplay_start(void);                                // a core was loaded; arms only for NES, SNES, GAMEBOY2P, arcade with netplay
void netplay_stop(void);                                 // core is about to change
void netplay_poll(void);                                 // main loop
void netplay_note_file(const char *name, unsigned char index, char opensave);   // from user_io_file_tx
void netplay_note_arcade_rom(int index, const unsigned char *md5);   // mra_loader: a ROM index assembled
void netplay_note_arcade(const char *xml, int nvram);    // mra_loader: the MRA is loaded (ROMs and DIP switches sent)
void netplay_note_dip(void);                             // mra_loader: DIP switches sent
// Arcade, OSD "Join room" (jtframe F9, SPEC.md 12.5): the folder to browse
// ("" when there is none: a message says why), nullptr for any other entry
const char *netplay_rooms_dir(unsigned char index);
bool netplay_take_file(const char *name, unsigned char index);   // user_io_file_tx: true = a room was picked, nothing goes to the core
// Neo Geo (SPEC.md 14.2), from neogeo_romset_tx: before (true = the core is being
// loaded again for a fresh session, do not load) and after a ROM set loads (with
// the cart's configuration word); in between each piece of ROM as it goes to the
// core (index, offset in the index, data): the program and M1 make its identity
#include <stdint.h>
// Satellaview (SPEC 16.4): netplay.ini's bsx=: 0 off, 1 SatData on the SD card,
// 2 the server's broadcast (host, port, key filled in)
#include <string>
int netplay_bsx_source(std::string *host, uint16_t *port, std::string *key, std::string *name = nullptr);
// the BS-X's programs kept in Programs on the card (netplay.ini bsx_keep=on);
// else they are a broadcast: in memory only (bsx_program.h)
bool netplay_bsx_keep();
// the matchmaker: this core's room file for a room id ("" none)
bool netplay_room_file(const std::string &room_id, std::string *path);
// From the BS-X town: a server game by md5 (its file in the lobby's
// "Server games"), and another core started for a server game ("game", md5)
// or a room ("room", id): the core's newest <core>_netplay_*.rbf in
// _Netplay/_Cores (else in _Netplay, an older install) is
// loaded, and the Main that runs with it loads the game or joins the room
// once its lobby has it (/tmp/np_bsx_go). False: no such core.
bool netplay_server_game(const std::string &md5, std::string *path);
bool netplay_start_core(const std::string &core, const std::string &kind, const std::string &id);
// The core's Netplay option to Host (a server game started from the town
// opens a room; a room picked there joins through its file).
void netplay_set_host();
// ... and to Off (a program of the broadcast list: one player, SPEC 16.8).
void netplay_set_off();
bool netplay_neogeo_before(const char *name, int cd_en);
void netplay_neogeo_data(int index, uint32_t offset, const uint8_t *data, uint32_t len);
void netplay_neogeo_loaded(const char *name, int cd_en, uint32_t config);

// The main menu (menu.cpp): a notice of a room that
// opened while the menu shows ("Alex hosts Contra (NES)\nNetplay > Join"),
// false when there is none or netplay.ini says notify=off. Main thread.
bool netplay_menu_notice(char *out, size_t cap);
// The menu picked a file in its core list: true when it was Netplay > Join's
// notices switch (now the other way, in netplay.ini too); the menu shows the
// folder again.
bool netplay_menu_pick(const char *path);

// FRONTIER: a game chosen in Frontier (fe_netplay.cpp), read when the netplay
// core starts; netplay.ini for its settings; the menu's lobby with the new ones
#define NETPLAY_FRONTIER_GO "/tmp/fe_netplay_go"
std::string netplay_ini_get(const std::string &key);
bool netplay_ini_set(const std::string &key, const std::string &value);
void netplay_menu_restart();

#endif

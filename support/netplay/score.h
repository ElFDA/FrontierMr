// High scores on the MiSTer: see score.cpp.
#ifndef SCORE_H
#define SCORE_H

#include <cstdint>
#include <string>

// main thread: a NES or SNES game (OSD slot 1) was loaded in a netplay core;
// md5 of the file, and the server, port, key and player name from netplay.ini
void score_start(const uint8_t md5[16], const std::string &host, uint16_t port, const std::string &key, const std::string &name);
void score_poll(void);   // main thread, every main loop
void score_stop(void);   // main thread: core change or another game

#endif

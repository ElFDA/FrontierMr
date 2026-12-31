#ifndef SNES_H
#define SNES_H

#include <time.h>

#define SNES_FILE_RAW		0
#define SNES_FILE_ROM		1
#define SNES_FILE_SPC		2
#define SNES_FILE_BS		3

uint8_t* snes_get_header(fileTYPE *f);
void snes_patch_bs_header(fileTYPE *f, uint8_t *buf);
void snes_msu_init(const char* name);
void snes_poll(void);
// Satellaview broadcast from SatData (bsx.cpp)
void snes_bsx_init(const char *name);
void snes_bsx_poll();
// the broadcast's clock for the core's RTC while a BS-X game runs with the
// server (SPEC 16.5): false without it (the MiSTer's own local time then)
bool snes_bsx_rtc(time_t now, struct tm *tm);
// The server's radio as MSU-1 tracks $F001-$F0FF (bsx.cpp, bsx_radio.cpp)
bool snes_bsx_radio_on();
bool snes_bsx_radio_tune(uint32_t track);   // false: not a radio track (the radio stops)
void snes_bsx_radio_sector(uint8_t *buf);   // 1024 bytes
// Returns a malloc'd buffer of *out_size bytes; caller must free(). Returns NULL on failure.
uint8_t* snes_get_mirrored_rom(fileTYPE *f, uint32_t *out_size);

char is_snes();
char is_sgb();


#endif

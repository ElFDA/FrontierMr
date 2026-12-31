// The BS-X BIOS's save (SPEC 16.7): netplay.ini's name in the BIOS's own
// record, so the BIOS has the name and never asks for one.
//
// The core's .sav of a BS-X game is the BIOS's 32 KB SRAM ($10-17:5000-5FFF,
// offset (bank-$10)*$1000 + addr-$5000). The record (the BIOS, $80:C8F7 and
// $80:C9AA): "SG" at 0, the checksum's complement at 2, the checksum at 4
// (the 16-bit sum of bytes 0..2FFFh, bytes 2..5 counted as FF FF 00 00), the
// name at 6 (full-width Shift-JIS, at most 10 characters, then a 0; the field
// ends at 1Bh), and a copy of 0..2FFFh at 3000h, which the BIOS takes when
// the record is damaged.
// No MiSTer calls: the x86 tests build it as it is.
#ifndef BSX_SAVE_H
#define BSX_SAVE_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

enum
{
	BSX_SRAM_SIZE = 0x8000,   // the .sav
	BSX_REC_SIZE  = 0x3000,   // the record (and its copy at 3000h)
	BSX_NAME_AT   = 6,
	BSX_NAME_FIELD = 22,      // 6..1Bh
	BSX_NAME_MAX  = 10        // characters (the BIOS's own name entry takes 10)
};

// bsx_sram_sum: the record's checksum.
uint16_t bsx_sram_sum(const uint8_t *rec);
// bsx_sram_valid: "SG", the checksum and its complement right.
bool bsx_sram_valid(const uint8_t *rec);
// bsx_name_code: an ASCII name (netplay.ini's, cleaned: letters, digits,
// space, -_.) as the BIOS keeps it: full-width Shift-JIS, at most 10, then
// zeros to the end of the field. Returns the name's bytes (without the 0).
size_t bsx_name_code(const char *name, uint8_t out[BSX_NAME_FIELD]);
// bsx_sram_put_name: the name in a valid record, the checksum and the copy
// anew. false (and nothing changed) when the record is not valid.
bool bsx_sram_put_name(uint8_t *sram, size_t size, const char *name);
// bsx_sram_new: the record the BIOS makes for a new player (from a blank
// SRAM: $80:C957) and its name entry, built from the BIOS file as the BIOS
// does it: zeros, "SG", the money and two pointers ($94:BCFF), six words
// ($80:C95F), its two tables ($81:C5D7, $80:C5BC), the name, sealed.
// false when the BIOS's code there is not what Main knows (another BIOS):
// then nothing is made, and the BIOS asks for the name as always.
bool bsx_sram_new(uint8_t *sram, const std::vector<uint8_t> &bios, const char *name);

// bsx_save_prepare: the core's save at sav before the core mounts it.
// - The progress goes with the player: the newest valid record among the
//   BS-X saves in the list file (the games played since, with Autosave or
//   Save Backup RAM) goes into this one (its record and copy, 0..5FFFh; the
//   rest stays the game's). The list keeps the saves Main has seen.
// - Then the name (when there is one and it differs).
// - Missing or blank (empty, all $00 or all $FF) with no record to share: a
//   new record from the BIOS file at bios, with the name (none without one).
// Anything else (another size, a damaged record, a save that cannot be read)
// is left alone. Written whole, then renamed. Returns what it did: "shared",
// "name", "shared+name", "new", "same", or "" (nothing, why in *why).
std::string bsx_save_prepare(const std::string &sav, const char *name, const std::string &bios,
                             const std::string &list, std::string *why = nullptr);

// bsx_rom_is_bsx: a .bs game, or a BS-X BIOS loaded on its own (its header).
bool bsx_rom_is_bsx(const std::string &path);

#endif

libxmp 4.7.4 (https://github.com/libxmp/libxmp), MIT licence (COPYING.txt), by
Claudio Matsuoka, Hipolito Carraro Jr and the libxmp authors.

From libxmp-4.7.4.tar.gz (SHA-256
a25583aa3b031c78ba0b4e83387fa596fb05742622e60f60d1540ee2af79b8d9): include/xmp.h,
the headers of src/ and src/loaders/, and the C files of cmake/libxmp-sources.cmake's
LIBXMP_SRC_LIST (no depackers, no ProWizard: built with LIBXMP_NO_DEPACKERS and
LIBXMP_NO_PROWIZARD).

One change, in src/loaders/mod_load.c (mod_test): a "M.K." file with more than
two patterns that look like UNIC is not refused when its size is exactly that
of a Protracker module (1084 + 1024 per pattern + the samples). Real Protracker
files have such bytes; without this they did not play (the same change as the
MiSTer Retro Player's toolchain/build-libxmp.sh).

Netplay uses it for the BS-X radio (support/snes/bsx_radio.cpp): a station's
music modules are played on the MiSTer, at 44.1 kHz into the core's MSU-1,
with the tracker's rows from the player. The server works out their lengths
with the same libxmp (server/radiowasm), so both agree on the station's clock.
The Makefile builds it as a static library.

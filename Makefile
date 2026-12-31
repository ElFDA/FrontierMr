# makefile to fail if any command in pipe is failed.
SHELL = /bin/bash -o pipefail

MAKEFLAGS += "-j $(shell nproc)"

# using gcc version 10.2.1
BASE    = arm-none-linux-gnueabihf

CC      = $(BASE)-gcc
LD      = $(BASE)-ld
STRIP   = $(BASE)-strip

ifeq ($(V),1)
	Q :=
else
	Q := @
endif

INCLUDE	= -I./
INCLUDE	+= -I./lib/libco
INCLUDE	+= -I./lib/miniz
INCLUDE	+= -I./lib/md5
INCLUDE += -I./lib/lzma
INCLUDE += -I./lib/zstd/lib
INCLUDE += -I./lib/libchdr/include
INCLUDE += -I./lib/bluetooth
INCLUDE += -I./lib/serial_server/library
INCLUDE += -I./lib/freetype2 # FRONTIER: FreeType 2.13.3 headers (text of the themes)
INCLUDE += -I./lib/monocypher
INCLUDE += -I./lib/bearssl/inc
INCLUDE += -I./lib/libxmp/include

BUILDDIR = bin

PRJ = MiSTer
C_SRC =   $(wildcard *.c) \
          $(wildcard ./lib/miniz/*.c) \
          $(wildcard ./lib/md5/*.c) \
          $(wildcard ./lib/lzma/*.c) \
					$(wildcard ./lib/zstd/lib/common/*.c) \
					$(wildcard ./lib/zstd/lib/decompress/*.c) \
          $(wildcard ./lib/libchdr/*.c) \
          $(wildcard ./lib/monocypher/*.c) \
          lib/libco/arm.c

CPP_SRC = $(wildcard *.cpp) \
          $(wildcard ./lib/serial_server/library/*.cpp) \
          $(wildcard ./support/*/*.cpp)

IMG =     $(wildcard *.png)

IMLIB2_LIB  = -Llib/imlib2 -lfreetype -lbz2 -lpng16 -lz -lImlib2 -ldl

OBJ	= $(C_SRC:%.c=$(BUILDDIR)/%.c.o) $(CPP_SRC:%.cpp=$(BUILDDIR)/%.cpp.o) $(IMG:%.png=$(BUILDDIR)/%.png.o)
DEP	= $(C_SRC:%.c=$(BUILDDIR)/%.c.d) $(CPP_SRC:%.cpp=$(BUILDDIR)/%.cpp.d)

# BearSSL (netplay's TLS, lib/bearssl/README.txt) as a static library: only
# what is used goes into the binary
BEARSSL_SRC = $(wildcard lib/bearssl/src/*.c) $(wildcard lib/bearssl/src/*/*.c)
BEARSSL_OBJ = $(BEARSSL_SRC:%.c=$(BUILDDIR)/%.c.o)
DEP	+= $(BEARSSL_SRC:%.c=$(BUILDDIR)/%.c.d)

# libxmp (the BS-X radio's music modules, lib/libxmp/README.txt) as a static
# library too
LIBXMP_SRC = $(wildcard lib/libxmp/src/*.c) $(wildcard lib/libxmp/src/loaders/*.c)
LIBXMP_OBJ = $(LIBXMP_SRC:%.c=$(BUILDDIR)/%.c.o)
DEP	+= $(LIBXMP_SRC:%.c=$(BUILDDIR)/%.c.d)

# the netplay release's version (make NETPLAY_VERSION=v0.8)
NETPLAY_VERSION ?= dev
DFLAGS	= $(INCLUDE) -DNETPLAY_VERSION=\"$(NETPLAY_VERSION)\" -D_7ZIP_ST -DPACKAGE_VERSION=\"1.3.3\" -DHAVE_LROUND -DHAVE_STDINT_H -DHAVE_STDLIB_H -DHAVE_SYS_PARAM_H -DENABLE_64_BIT_WORDS=0 -D_FILE_OFFSET_BITS=64 -D_LARGEFILE64_SOURCE -DVDATE=\"`date +"%y%m%d"`\"
CFLAGS	= $(DFLAGS) -Wall -Wextra -Wno-strict-aliasing -Wno-stringop-overflow -Wno-stringop-truncation -Wno-format-truncation -Wno-psabi -Wno-restrict -c
LFLAGS	= -lc -lstdc++ -lm -lrt $(IMLIB2_LIB) -Llib/bluetooth -lbluetooth -lpthread

OUTPUT_FILTER = sed -e 's/\(.[a-zA-Z]\+\):\([0-9]\+\):\([0-9]\+\):/\1(\2,\ \3):/g'

ifneq ($(DEBUG),1)
	CFLAGS += -O3
else
	CFLAGS += -O0 -g -fomit-frame-pointer
endif

ifeq ($(PROFILING),1)
	DFLAGS += -DPROFILING
endif

# FRONTIER: make FE_LOG=1 BUILDDIR=bin_log -> debug build, frontier/debug.log from the first line of main()
ifeq ($(FE_LOG),1)
	DFLAGS += -DFE_DEBUG_LOG_DEFAULT
endif

$(BUILDDIR)/$(PRJ): $(OBJ) $(BUILDDIR)/libbearssl.a $(BUILDDIR)/libxmp.a
	$(Q)$(info $@)
	$(Q)$(CC) -o $@ $+ $(LFLAGS)
	$(Q)cp $@ $@.elf
ifneq ($(DEBUG),1)
	$(Q)$(STRIP) $@
endif

$(BUILDDIR)/libbearssl.a: $(BEARSSL_OBJ)
	$(Q)$(info $@)
	$(Q)rm -f $@
	$(Q)$(BASE)-ar rcs $@ $+

# BearSSL's own files find its inner headers (only they: its src/config.h)
$(BUILDDIR)/lib/bearssl/%.c.o $(BUILDDIR)/lib/bearssl/%.c.d: DFLAGS += -I./lib/bearssl/src

$(BUILDDIR)/libxmp.a: $(LIBXMP_OBJ)
	$(Q)$(info $@)
	$(Q)rm -f $@
	$(Q)$(BASE)-ar rcs $@ $+

# libxmp's own files: its inner headers, its build's switches
$(BUILDDIR)/lib/libxmp/%.c.o $(BUILDDIR)/lib/libxmp/%.c.d: DFLAGS += -I./lib/libxmp/src -DLIBXMP_STATIC -DLIBXMP_NO_DEPACKERS -DLIBXMP_NO_PROWIZARD -D_REENTRANT -DHAVE_POWF
# (its own code's -Wextra warnings, unchanged upstream: not ours to fix)
$(BUILDDIR)/lib/libxmp/%.c.o: CFLAGS += -Wno-unused-parameter -Wno-sign-compare

.PHONY: clean
clean:
	$(Q)rm -rf bin

$(BUILDDIR)/%.c.o: %.c
	$(Q)$(info $<)
	$(Q)$(CC) $(CFLAGS) -std=gnu99 -o $@ -c $< 2>&1 | $(OUTPUT_FILTER)

$(BUILDDIR)/%.cpp.o: %.cpp
	$(Q)$(info $<)
	$(Q)$(CC) $(CFLAGS) -std=gnu++14 -Wno-class-memaccess -o $@ -c $< 2>&1 | $(OUTPUT_FILTER)

$(BUILDDIR)/%.png.o: %.png
	$(Q)$(info $<)
	$(Q)$(LD) -r -b binary -o $@ $< 2>&1 | $(OUTPUT_FILTER)

ifneq ($(MAKECMDGOALS), clean)
-include $(DEP)
endif
$(BUILDDIR)/%.c.d: %.c
	@mkdir -p $(dir $(BUILDDIR)/$*)
	$(Q)$(info $< >> $@)
	$(Q)$(CC) $(DFLAGS) -MM $< -MT $@ -MT $(BUILDDIR)/$*.c.o -MF $@ 2>&1 | $(OUTPUT_FILTER)

$(BUILDDIR)/%.cpp.d: %.cpp
	@mkdir -p $(dir $(BUILDDIR)/$*)
	$(Q)$(info $< >> $@)
	$(Q)$(CC) $(DFLAGS) -MM $< -MT $@ -MT $(BUILDDIR)/$*.cpp.o -MF $@ 2>&1 | $(OUTPUT_FILTER)

# Ensure correct time stamp
$(BUILDDIR)/main.cpp.o: $(filter-out $(BUILDDIR)/main.cpp.o, $(OBJ))

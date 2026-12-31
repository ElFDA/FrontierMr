# x86 tests for the netplay engine and its MiSTer glue (SPEC.md T3). Needs g++.
#   make        engine tests, then host+join over real UDP on localhost

CXX      ?= g++
CXXFLAGS ?= -std=gnu++14 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined
ROOT     := ../../..
ENGINE   := ../netplay_proto.cpp ../netplay_session.cpp
MONO_DIR := $(ROOT)/lib/monocypher
MONO_O   := monocypher.o monocypher-ed25519.o
# BearSSL for http_req.cpp's TLS (lib/bearssl, as it came: C, no -Werror, no sanitizers)
BEAR_DIR := $(ROOT)/lib/bearssl
BEAR_SRC := $(wildcard $(BEAR_DIR)/src/*.c $(BEAR_DIR)/src/*/*.c)
BEAR_OBJ := $(patsubst $(BEAR_DIR)/src/%.c,bearssl-obj/%.o,$(BEAR_SRC))
BEAR     := libbearssl.a
BEAR_INC := -I$(BEAR_DIR)/inc
# libxmp (the radio's modules, lib/libxmp/README.txt), as Main builds it
XMP_DIR  := $(ROOT)/lib/libxmp
XMP_SRC  := $(wildcard $(XMP_DIR)/src/*.c $(XMP_DIR)/src/loaders/*.c)
XMP_OBJ  := $(patsubst $(XMP_DIR)/src/%.c,xmp-obj/%.o,$(XMP_SRC))
XMP      := libxmp.a
HDRS     := ../netplay_proto.h ../netplay_session.h fake_fpga.h

.PHONY: test clean
test: test_version_note test_netplay test_core_restart test_rfu test_rfu_link test_ne2000 test_eth_link test_bsx_feed test_bsx_net test_bsx_rt test_bsx_program test_bsx_radio test_score test_member test_tls test_bsx_save udp_harness test_menu_mgl
	./test_version_note
	./test_netplay
	./test_core_restart
	./test_bsx_feed
	NP_BSX_SERVER=$(BSX_SERVER) ./test_bsx_net
	NP_RT_SERVER=$(RT_SERVER) ./test_bsx_rt
	NP_BSX_SERVER=$(BSX_SERVER) ./test_bsx_program
	./test_bsx_radio
	NP_BSX_SERVER=$(BSX_SERVER) ./test_score
	NP_BSX_SERVER=$(BSX_SERVER) ./test_member
	NP_BSX_SERVER=$(BSX_SERVER) ./test_tls
	./test_bsx_save
	./udp_harness bsxsave
	./test_ne2000
	./test_eth_link
	./test_rfu
	./test_rfu_link
	./run_udp_test.sh
	NP_OSD=1 ./run_udp_test.sh
	@for s in nes snes gb2p; do d=$$(mktemp -d); NP_SYSTEM=$$s NP_PLAIN=1 ./udp_harness host $$d 0 || exit 1; rm -rf $$d; done
	NP_SYSTEM=snes ./run_udp_test.sh
	NP_SYSTEM=snes NP_OSD=1 ./run_udp_test.sh
	NP_SYSTEM=gb2p ./run_udp_test.sh
	NP_SYSTEM=gb2p NP_TWO=1 ./run_udp_test.sh
	NP_SYSTEM=gb2p NP_TWO=1 NP_OSD=1 ./run_udp_test.sh
	./test_menu_mgl
	NP_JOIN_STATUS='[72:70]=1' ./run_udp_test.sh
	NP_SYSTEM=snes NP_JOIN_STATUS='[15:14]=2' ./run_udp_test.sh
	NP_SYSTEM=gb2p NP_JOIN_STATUS='[11]=1' ./run_udp_test.sh
	NP_JOIN_STATUS='[72:70]=1' NP_JOIN_STUCK=1 NP_EXPECT="Different core settings" ./run_udp_test.sh
	NP_SYSTEM=arcade ./run_udp_test.sh
	NP_SYSTEM=arcade NP_OSD=1 ./run_udp_test.sh
	NP_SYSTEM=arcade NP_OSD=1 NP_OSD_STEPS=1 ./run_udp_test.sh
	NP_SYSTEM=gba ./run_udp_test.sh
	NP_SYSTEM=neogeo ./run_udp_test.sh
	NP_SYSTEM=neogeo NP_OSD=1 NP_NEO_RAN=1 ./run_udp_test.sh
	NP_SYSTEM=neogeo NP_NEO_SPLIT_JOIN=1 ./run_udp_test.sh
	NP_SYSTEM=neogeo NP_ROMSALT=5 NP_EXPECT="Different ROM set" ./run_udp_test.sh
	NP_SYSTEM=neogeo NP_BIOSSALT=7 NP_EXPECT="Different BIOS files" ./run_udp_test.sh
	NP_SYSTEM=ao486 ./run_udp_test.sh
	NP_SYSTEM=ao486 NP_OSD=1 ./run_udp_test.sh
	NP_SYSTEM=ao486 NP_OSD=1 NP_AO486_NET_OFF=1 ./run_udp_test.sh
	NP_SYSTEM=ao486 NP_OSD=1 NP_AO486_REPAIR=join ./run_udp_test.sh
	@srv=$(BSX_SERVER); \
	if [ -x $$srv ]; then srv=$$(cd $$(dirname $$srv) && pwd)/$$(basename $$srv); \
	  NP_SERVER_BIN=$$srv ./run_udp_test.sh && \
	  NP_SERVER_BIN=$$srv NP_DIRECT=no ./run_udp_test.sh && \
	  NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 ./run_udp_test.sh && \
	  NP_SERVER_BIN=$$srv NP_SAV=1 ./run_udp_test.sh && \
	  NP_SERVER_BIN=$$srv NP_MEMBERS=required ./run_udp_test.sh && \
	  NP_SERVER_BIN=$$srv NP_JOIN_STATUS='[72:70]=1' ./run_udp_test.sh && \
	  NP_SERVER_BIN=$$srv NP_MATCHMAKER=1 ./run_udp_test.sh && \
	  NP_SYSTEM=snes NP_SERVER_BIN=$$srv NP_MATCHMAKER=1 ./run_udp_test.sh && \
	  NP_SYSTEM=gb2p NP_SERVER_BIN=$$srv NP_MATCHMAKER=1 ./run_udp_test.sh && \
	  NP_SYSTEM=snes NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 NP_JOIN_STATUS='[15:14]=2' ./run_udp_test.sh && \
	  NP_SYSTEM=snes NP_SERVER_BIN=$$srv ./run_udp_test.sh && \
	  NP_SYSTEM=snes NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 ./run_udp_test.sh && \
	  NP_SYSTEM=snes NP_SERVER_BIN=$$srv NP_SAV=1 ./run_udp_test.sh && \
	  NP_SYSTEM=gb2p NP_SERVER_BIN=$$srv ./run_udp_test.sh && \
	  NP_SYSTEM=gb2p NP_TWO=1 NP_SERVER_BIN=$$srv ./run_udp_test.sh && \
	  NP_SYSTEM=gb2p NP_TWO=1 NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 ./run_udp_test.sh && \
	  NP_SYSTEM=gb2p NP_TWO=1 NP_SERVER_BIN=$$srv NP_SAV=1 ./run_udp_test.sh && \
	  NP_SYSTEM=arcade NP_SERVER_BIN=$$srv ./run_udp_test.sh && \
	  NP_SYSTEM=arcade NP_SERVER_BIN=$$srv NP_MENU=1 ./run_udp_test.sh && \
	  NP_SYSTEM=arcade NP_SERVER_BIN=$$srv NP_INCORE=1 NP_DECOY=1 ./run_udp_test.sh && \
	  NP_SYSTEM=arcade NP_SERVER_BIN=$$srv NP_DECOY=1 ./run_udp_test.sh && \
	  NP_SYSTEM=arcade NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 ./run_udp_test.sh && \
	  NP_SYSTEM=arcade NP_SERVER_BIN=$$srv NP_DIRECT=no NP_AUTOJOIN=1 ./run_udp_test.sh && \
	  NP_SYSTEM=gba NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 ./run_udp_test.sh && \
	  NP_SYSTEM=gba NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 NP_DIRECT=no ./run_udp_test.sh && \
	  NP_SYSTEM=gba NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 NP_GBA_RELOAD=host ./run_udp_test.sh && \
	  NP_SYSTEM=gba NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 NP_GBA_RELOAD=join ./run_udp_test.sh && \
	  NP_SYSTEM=neogeo NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 ./run_udp_test.sh && \
	  NP_SYSTEM=neogeo NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 NP_OSD=1 NP_NEO_RAN=1 ./run_udp_test.sh && \
	  NP_SYSTEM=ao486 NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 ./run_udp_test.sh && \
	  NP_SYSTEM=ao486 NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 NP_DIRECT=no ./run_udp_test.sh && \
	  NP_SYSTEM=ao486 NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 NP_OSD=1 NP_AO486_REPAIR=host ./run_udp_test.sh && \
	  NP_SYSTEM=ao486 NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 NP_OSD=1 NP_AO486_REPAIR=join ./run_udp_test.sh && \
	  NP_SYSTEM=ao486 NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 NP_AO486_PLAYERS=3 ./run_udp_test.sh && \
	  NP_SYSTEM=ao486 NP_SERVER_BIN=$$srv NP_AUTOJOIN=1 NP_OSD=1 NP_AO486_REPAIR=host NP_AO486_RELOAD=1 ./run_udp_test.sh; \
	else echo "SKIP udp (server): no $$srv (the server repository's scripts/publish.sh builds it)"; fi

test_eth_link: test_eth_link.cpp ../eth_link.cpp ../eth_link.h ../netplay_session.h
	$(CXX) $(CXXFLAGS) -o $@ test_eth_link.cpp ../eth_link.cpp

# T3x: the Satellaview feed (SPEC.md 16)
test_bsx_feed: test_bsx_feed.cpp ../../snes/bsx_feed.cpp ../../snes/bsx_feed.h
	$(CXX) $(CXXFLAGS) -o $@ test_bsx_feed.cpp ../../snes/bsx_feed.cpp

# the server's Satellaview broadcast (SPEC 16.5); BSX_SERVER: a netplay-server with GET /bsx, the
# server repository's build (netplay-server-dotnet: scripts/publish.sh); none there: those parts skipped
BSX_SERVER ?= $(abspath ../../../../netplay-server-dotnet/publish/netplay-server-linux-amd64)
# the same server for test_bsx_rt's real-server part (world=on): the Zelda world over HTTP and UDP
RT_SERVER ?= $(BSX_SERVER)
test_score: test_score.cpp ../score_logic.cpp ../score_logic.h ../http_req.cpp ../http_req.h $(BEAR)
	$(CXX) $(CXXFLAGS) $(BEAR_INC) -o $@ test_score.cpp ../score_logic.cpp ../http_req.cpp $(BEAR) -lpthread

test_bsx_radio: test_bsx_radio.cpp ../../snes/bsx_radio.cpp ../../snes/bsx_radio.h ../http_req.cpp ../http_req.h radio_a.mp3 radio_b.mp3 $(BEAR) $(XMP)
	$(CXX) $(CXXFLAGS) -I../../../lib $(BEAR_INC) -o $@ test_bsx_radio.cpp ../../snes/bsx_radio.cpp ../http_req.cpp $(BEAR) $(XMP) -lpthread -lm

test_bsx_program: test_bsx_program.cpp ../../snes/bsx_program.cpp ../../snes/bsx_program.h ../http_req.cpp ../http_req.h $(BEAR)
	$(CXX) $(CXXFLAGS) $(BEAR_INC) -o $@ test_bsx_program.cpp ../../snes/bsx_program.cpp ../http_req.cpp $(BEAR) -lpthread

test_bsx_rt: test_bsx_rt.cpp ../../snes/bsx_net.cpp ../../snes/bsx_net.h ../http_req.cpp ../http_req.h ../member.cpp ../member.h $(MONO_O) $(BEAR)
	$(CXX) $(CXXFLAGS) -I$(MONO_DIR) $(BEAR_INC) -o $@ test_bsx_rt.cpp ../../snes/bsx_net.cpp ../http_req.cpp ../member.cpp $(MONO_O) $(BEAR) -lpthread

test_bsx_net: test_bsx_net.cpp ../../snes/bsx_net.cpp ../../snes/bsx_net.h ../http_req.cpp ../http_req.h ../member.cpp ../member.h $(MONO_O) $(BEAR)
	$(CXX) $(CXXFLAGS) -I$(MONO_DIR) $(BEAR_INC) -o $@ test_bsx_net.cpp ../../snes/bsx_net.cpp ../http_req.cpp ../member.cpp $(MONO_O) $(BEAR) -lpthread

bearssl-obj/%.o: $(BEAR_DIR)/src/%.c
	@mkdir -p $(dir $@)
	$(CC) -O2 $(BEAR_INC) -I$(BEAR_DIR)/src -c -o $@ $<
$(BEAR): $(BEAR_OBJ)
	rm -f $@
	ar rcs $@ $^
xmp-obj/%.o: $(XMP_DIR)/src/%.c
	@mkdir -p $(dir $@)
	$(CC) -O2 -w -DLIBXMP_STATIC -DLIBXMP_NO_DEPACKERS -DLIBXMP_NO_PROWIZARD -D_REENTRANT -DHAVE_POWF -I$(XMP_DIR)/include -I$(XMP_DIR)/src -c -o $@ $<
$(XMP): $(XMP_OBJ)
	rm -f $@
	ar rcs $@ $^

# Monocypher's Ed25519 for the member card (lib/monocypher, as it came: C, no -Werror)
monocypher.o: $(MONO_DIR)/monocypher.c $(MONO_DIR)/monocypher.h
	$(CC) -O1 -g -fsanitize=address,undefined -c -o $@ $<
monocypher-ed25519.o: $(MONO_DIR)/monocypher-ed25519.c $(MONO_DIR)/monocypher-ed25519.h
	$(CC) -O1 -g -fsanitize=address,undefined -I$(MONO_DIR) -c -o $@ $<

test_bsx_save: test_bsx_save.cpp fake_bsx_bios.h ../../snes/bsx_save.cpp ../../snes/bsx_save.h
	$(CXX) $(CXXFLAGS) -o $@ test_bsx_save.cpp ../../snes/bsx_save.cpp

test_member: test_member.cpp ../member.cpp ../member.h ../http_req.cpp ../http_req.h $(MONO_O) $(BEAR)
	$(CXX) $(CXXFLAGS) -I$(MONO_DIR) $(BEAR_INC) -o $@ test_member.cpp ../member.cpp ../http_req.cpp $(MONO_O) $(BEAR) -lpthread

# TLS to the server (http_req.cpp, SPEC.md 7, Encryption) against real servers
test_menu_mgl: test_menu_mgl.cpp ../menu_mgl.cpp ../menu_mgl.h
	$(CXX) $(CXXFLAGS) -o $@ test_menu_mgl.cpp ../menu_mgl.cpp

test_tls: test_tls.cpp ../http_req.cpp ../http_req.h $(BEAR)
	$(CXX) $(CXXFLAGS) $(BEAR_INC) -o $@ test_tls.cpp ../http_req.cpp $(BEAR) -lpthread

test_ne2000: test_ne2000.cpp ../ne2000.cpp ../ne2000.h
	$(CXX) $(CXXFLAGS) -o $@ test_ne2000.cpp

test_version_note: test_version_note.cpp ../version_note.cpp ../version_note.h
	$(CXX) $(CXXFLAGS) -DNETPLAY_VERSION='"v0.8"' -o $@ test_version_note.cpp ../version_note.cpp

test_netplay: $(ENGINE) test_netplay.cpp $(HDRS)
	$(CXX) $(CXXFLAGS) -o $@ $(ENGINE) test_netplay.cpp

# T3r: a core load with MiSTer.ini main= another Main (fpga_io.cpp's app_restart),
# with the real fpga_io.cpp: the file without its ARM assembly (the block copy
# in fpgamgr_program_write), its 32-bit register casts allowed (-fpermissive)
fpga_io_x86.cpp: $(ROOT)/fpga_io.cpp
	sed '/asm volatile(/,/"cc");/d' $< > $@
fpga_io_x86.o: fpga_io_x86.cpp $(ROOT)/fpga_io.h
	$(CXX) -std=gnu++14 -O1 -g -fpermissive -w -fsanitize=address,undefined -I$(ROOT) -c -o $@ fpga_io_x86.cpp
test_core_restart: test_core_restart.cpp fpga_io_x86.o $(ENGINE) $(HDRS)
	$(CXX) $(CXXFLAGS) -o $@ test_core_restart.cpp fpga_io_x86.o $(ENGINE)

# T3w: the emulated GBA Wireless Adapter (SPEC.md 13.6)
test_rfu: test_rfu.cpp ../rfu.cpp ../rfu.h
	$(CXX) $(CXXFLAGS) -o $@ test_rfu.cpp ../rfu.cpp

test_rfu_link: test_rfu_link.cpp ../rfu_link.cpp ../rfu_link.h ../netplay_session.h
	$(CXX) $(CXXFLAGS) -o $@ test_rfu_link.cpp ../rfu_link.cpp

# The real netplay.cpp, with MiSTer functions stubbed in udp_harness.cpp.
md5.o: $(ROOT)/lib/md5/md5.c
	$(CC) -O1 -g -fsanitize=address,undefined -c -o $@ $<

RFU := ../rfu.cpp ../rfu_mailbox.cpp ../rfu_link.cpp ../eth_link.cpp
SCORE := ../score.cpp ../score_logic.cpp ../http_req.cpp
udp_harness: $(ENGINE) $(RFU) $(SCORE) ../netplay.cpp ../netplay.h ../version_note.cpp ../version_note.h ../member.cpp ../member.h ../menu_mgl.cpp ../menu_mgl.h ../../snes/bsx_save.cpp ../../snes/bsx_save.h fake_bsx_bios.h udp_harness.cpp $(HDRS) md5.o $(MONO_O) $(BEAR)
	$(CXX) $(CXXFLAGS) -Wno-psabi -D_FILE_OFFSET_BITS=64 -I$(ROOT) -I$(ROOT)/lib/md5 -I$(MONO_DIR) $(BEAR_INC) \
	  -o $@ $(ENGINE) $(RFU) $(SCORE) ../netplay.cpp ../version_note.cpp ../member.cpp ../menu_mgl.cpp ../../snes/bsx_save.cpp udp_harness.cpp md5.o $(MONO_O) $(BEAR) -lpthread

clean:
	rm -f fpga_io_x86.cpp fpga_io_x86.o test_core_restart test_menu_mgl test_bsx_feed test_bsx_net test_bsx_rt test_bsx_program test_bsx_radio test_score test_member test_tls test_bsx_save test_netplay test_rfu test_rfu_link test_ne2000 test_eth_link udp_harness md5.o $(MONO_O) $(BEAR) $(XMP)
	rm -rf bearssl-obj xmp-obj

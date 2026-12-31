# Fuzzing what a server (or another player through it) sends a MiSTer:
# libFuzzer with AddressSanitizer and UndefinedBehaviorSanitizer (clang).
#   make            build the harnesses
#   make run T=60   each for T seconds (their crashes in crash-*, stopping)
# The corpora grow in corpus/<name>/ (not in git).
CXX      := clang++
CC       := clang
SAN      := -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined
CXXFLAGS := -std=gnu++14 -O1 -g $(SAN)
ROOT     := ../../../..
NP       := ../..
SNES     := ../../../snes
BEAR_DIR := $(ROOT)/lib/bearssl
BEAR_SRC := $(wildcard $(BEAR_DIR)/src/*.c $(BEAR_DIR)/src/*/*.c)
BEAR_OBJ := $(patsubst $(BEAR_DIR)/src/%.c,bear/%.o,$(BEAR_SRC))
XMP_DIR  := $(ROOT)/lib/libxmp
XMP_SRC  := $(wildcard $(XMP_DIR)/src/*.c $(XMP_DIR)/src/loaders/*.c)
XMP_OBJ  := $(patsubst $(XMP_DIR)/src/%.c,xmp/%.o,$(XMP_SRC))
MONO     := $(ROOT)/lib/monocypher
ALL      := fuzz_proto fuzz_bsx fuzz_program fuzz_score fuzz_mp3 fuzz_xmp
T        ?= 60

.PHONY: all run clean
all: $(ALL)

bear/%.o: $(BEAR_DIR)/src/%.c
	@mkdir -p $(dir $@)
	$(CC) -O1 -w -I$(BEAR_DIR)/inc -I$(BEAR_DIR)/src -c -o $@ $<
libbear.a: $(BEAR_OBJ)
	rm -f $@; ar rcs $@ $^
# libxmp with the sanitizers and coverage: its loaders are what a module reaches
xmp/%.o: $(XMP_DIR)/src/%.c
	@mkdir -p $(dir $@)
	$(CC) -O1 -g -w -fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=undefined -DLIBXMP_STATIC -DLIBXMP_NO_DEPACKERS -DLIBXMP_NO_PROWIZARD -D_REENTRANT -DHAVE_POWF -I$(XMP_DIR)/include -I$(XMP_DIR)/src -c -o $@ $<
libxmp.a: $(XMP_OBJ)
	rm -f $@; ar rcs $@ $^
mono.o: $(MONO)/monocypher.c
	$(CC) -O1 -c -o $@ $<
mono-ed.o: $(MONO)/monocypher-ed25519.c
	$(CC) -O1 -I$(MONO) -c -o $@ $<

fuzz_proto: fuzz_proto.cpp $(NP)/netplay_proto.cpp
	$(CXX) $(CXXFLAGS) -o $@ $^
fuzz_bsx: fuzz_bsx.cpp $(SNES)/bsx_net.cpp $(NP)/http_req.cpp $(NP)/member.cpp mono.o mono-ed.o libbear.a
	$(CXX) $(CXXFLAGS) -I$(MONO) -I$(BEAR_DIR)/inc -o $@ $^ -lpthread
fuzz_program: fuzz_program.cpp $(SNES)/bsx_program.cpp $(NP)/http_req.cpp libbear.a
	$(CXX) $(CXXFLAGS) -I$(BEAR_DIR)/inc -o $@ $^ -lpthread
fuzz_score: fuzz_score.cpp $(NP)/score_logic.cpp
	$(CXX) $(CXXFLAGS) -o $@ $^
fuzz_mp3: fuzz_mp3.cpp
	$(CXX) $(CXXFLAGS) -o $@ $^
fuzz_xmp: fuzz_xmp.cpp libxmp.a
	$(CXX) $(CXXFLAGS) -o $@ $^ -lm

run: all
	@for f in $(ALL); do mkdir -p corpus/$$f; echo "== $$f"; ./$$f -max_total_time=$(T) -max_len=65536 -rss_limit_mb=2048 -timeout=10 -print_final_stats=1 corpus/$$f 2>&1 | grep -E 'ERROR|SUMMARY|crash-|Done|stat::number_of_executed_units|cov:' | tail -4 || exit 1; done

clean:
	rm -rf $(ALL) bear xmp libbear.a libxmp.a mono.o mono-ed.o crash-* leak-* timeout-* oom-*

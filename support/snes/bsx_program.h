// The broadcast list's programs (SPEC.md 16.8): a program picked in the BS-X
// town ("play SNES <id>" in the matchmaker's index) is fetched from the
// server into <the SNES games folder>/Programs/<title>/ on a thread of its
// own. Its game starts as soon as the game file and the start of its .msu are
// there (READY); the rest comes while it plays: the .msu into the core's
// MSU-1 data in DDR3 as it arrives (in its order: the game reads it forward),
// a track the game asks for first and kept ahead of where it plays, then the
// other tracks, so that next time it all is on the card.
//
// Each file is kept with the server's tag in .netplay-tags in the folder, so
// a program is fetched once and only a changed file again; a cut download
// goes on from where it stopped (<name>.part, HTTP Range). Files are written
// a megabyte at a time: the MiSTer mounts its cards with sync, where 8 KB
// writes go at 0.45 MB/s and 1 MB ones at 5.
// The thread touches only its sockets, the folder, the DDR3 it
// is given and this object's state; the main thread asks for tracks.
//
// Not kept (a broadcast, netplay.ini bsx_keep= off): nothing
// goes on the SD card. The game file goes into a folder in RAM (/tmp), the
// .msu's first HEAD bytes into memory and the rest straight into DDR3 once
// the game gives the place, and a track the core plays is streamed from the
// server into memory a megabyte at a time (CACHE at most: what was played
// goes, its start and its loop point stay), from where the core asks when it
// seeks. Played again, it comes from the server again.
#ifndef BSX_PROGRAM_H
#define BSX_PROGRAM_H
#include <atomic>
#include <functional>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct BsxProgramFile { std::string name, tag; uint64_t size; };
struct BsxProgramManifest { std::string title; std::vector<BsxProgramFile> files; };

// bsx_program_manifest: the server's manifest ("NPP1", "title\t<title>", then
// "file\t<name>\t<size>\t<tag>" per file). False when it is not one: the
// first file not a .bs, .sfc or .smc, another not a .msu or .pcm, a name that
// is not a plain file name (no path, nothing hidden, at most 120 characters),
// a tag not of letters, digits and "-", more than 256 files.
bool bsx_program_manifest(const std::string &text, BsxProgramManifest *out);

// bsx_program_folder: a title as a folder name: no characters FAT refuses or
// control characters, no dots or spaces at the end, at most 60; "Program"
// when nothing is left.
std::string bsx_program_folder(const std::string &title);

class BsxProgramGet {
public:
	// RUNNING: getting what its game needs first; READY: load the game now,
	// the rest comes while it plays; DONE: all of it here (DDR3 may still be
	// filling); FAILED: message() says why (only before READY: after it the
	// thread tries again, the game playing on with what it has).
	enum State { RUNNING, READY, DONE, FAILED };
	static const uint64_t HEAD = 16u << 20;     // the .msu's start fetched before its game starts
	static const size_t WRITE = 1u << 20;       // written to the card at a time
	static const uint64_t AHEAD = 8u << 20;     // a playing track fetched this far past where it plays,
	static const uint64_t AHEAD_LOW = 4u << 20; // and fetched first again when less is left
	static uint64_t test_rate;                  // tests: bytes per second at most (0: as fast as it comes)
	static const size_t CHUNK = 1u << 20;       // not kept: a track in memory in pieces of this
	static const uint64_t CACHE = 64u << 20;    // not kept: the tracks' memory at most
	static const uint64_t LOOP_KEEP = 2u << 20; // not kept: kept from a track's loop point on
	static uint64_t test_cache;                 // tests: CACHE in its place (0: CACHE)

	// games: the SNES games folder (its full path); id: the program's id;
	// keep: into Programs on the card (else a broadcast: ram is the folder in
	// RAM for its game file, one folder per program, the others removed).
	BsxProgramGet(const std::string &host, uint16_t port, const std::string &key, const std::string &id,
	              const std::string &games, bool keep = true, const std::string &ram = "/tmp/bsx_program");
	~BsxProgramGet();                // stops and joins the thread (a .part stays for next time)
	State state() const { return state_; }
	std::string message();           // why it FAILED
	long long on_at() const { return on_at_; }   // FAILED off the air: its next start (unix ms; 0 none)
	std::string title();             // from the manifest ("" before it)
	std::string game_path();         // the game file's full path, from READY
	uint64_t done() const { return done_; }    // bytes in place (kept ones count)
	uint64_t total() const { return total_; }  // all the program's bytes
	uint64_t need() const { return need_; }    // bytes its start waits for
	uint64_t head_done();                      // of them, in place
	unsigned fetched() const { return fetched_; }  // files fetched from the server (tests)
	unsigned resumed() const { return resumed_; }  // of them, fetched on from a .part (tests)
	unsigned flushes() const { return flushes_; }  // writes to the card (tests)
	bool kept() const { return keep_; }
	uint64_t cached();                             // not kept: the tracks' bytes in memory (tests)
	unsigned ranges() const { return ranges_; }    // requests for a part of a file (tests)

	// While its game plays (the main thread, from READY: snes.cpp).
	bool has_msu();                  // a .msu (an empty one too: the MSU-1 on)
	uint64_t msu_size();             // its size (0: none or empty)
	// the MSU-1 data's place in DDR3: mem mapped from phys, with the core's
	// 8 MB gap at 0x22000000 (as user_io_file_tx loads it); filled from here
	// on, what is not there yet zeros. A new place replaces the one before
	// (that one is not written again once this returns).
	void attach_ddr(uint8_t *mem, uint32_t phys);
	uint64_t ddr_filled() const { return ddr_filled_; }   // bytes of the .msu in DDR3
	bool track(int n, uint64_t *size);       // the program's track n (false: it has none)
	void track_want(int n);                  // the core asked for it: it is fetched first
	bool track_ready(int n);                 // enough of it there to start (or all)
	// len bytes of track n from off: len when they are there (zeros past its
	// end), 0 when not yet
	size_t track_read(int n, uint64_t off, uint8_t *buf, size_t len);

	// where byte off of the .msu is in a mapping made from phys
	static uint64_t ddr_offset(uint32_t phys, uint64_t off);

private:
	void run();
	void fail(const std::string &why);
	bool fetch(size_t i, uint64_t to, bool head);
	bool finish(size_t i);
	bool yield(size_t i);
	void ddr_copy(uint64_t off, const char *d, size_t n);   // (with ddr_mu_ held)
	void ddr_service();
	void run_kept(const std::string &title);
	void run_broadcast();
	int get_range(size_t i, uint64_t from, const std::function<bool(const char *, size_t, uint64_t)> &sink);
	bool fetch_head();                   // the .msu's start into head_
	void ddr_fill();                     // a new place: head_ into it, zeros after
	bool fetch_msu();                    // the .msu on into DDR3
	bool track_needs(int i);             // track i lacks some of its next AHEAD bytes
	bool fetch_track(int i);             // track i ahead of where it plays, into mem_
	uint64_t ahead(int i, uint64_t pos); // (trk_mu_) bytes of track i there from pos on
	void evict(int i);                   // (trk_mu_) mem_ back under CACHE, track i playing
	void write_tags();
	std::string path_of(size_t i, bool part);

	std::string host_, key_, id_, games_, ram_;
	uint16_t port_;
	bool keep_;
	std::atomic<State> state_{RUNNING};
	std::atomic<bool> stop_{false};
	std::atomic<uint64_t> done_{0}, total_{0}, need_{0};
	std::atomic<unsigned> fetched_{0}, resumed_{0}, flushes_{0}, ranges_{0};
	std::atomic<long long> on_at_{0};
	std::mutex mu_;
	std::string message_, title_, game_;
	std::thread thread_;

	// the files: set before READY, then only their atomics change
	std::vector<BsxProgramFile> files_;
	std::string dir_;
	std::unique_ptr<std::atomic<uint64_t>[]> avail_;   // bytes of each on the card
	std::unique_ptr<std::atomic<bool>[]> complete_;    // each whole (renamed)
	std::atomic<bool> known_{false};                   // files_ and the rest set
	int msu_ = -1;                                     // the .msu's index
	std::map<int, int> tracks_;                        // track number to index
	std::map<std::string, std::string> tags_;          // (the thread's)
	std::atomic<int> want_{-1};                        // the track asked for (its index)
	std::atomic<uint64_t> want_pos_{0};                // where it plays

	std::mutex ddr_mu_;                                // held while DDR3 is written
	uint8_t *ddr_ = nullptr;                           // (ddr_mu_)
	uint32_t ddr_phys_ = 0;                            // (ddr_mu_)
	bool ddr_new_ = false;                             // (ddr_mu_) a new place: filled from 0
	std::atomic<uint64_t> ddr_filled_{0};
	uint64_t zeroed_ = 0;                              // (the thread's) zeros written up to

	std::map<int, int> readers_;                       // (the main thread's) open tracks

	// not kept
	std::vector<char> head_;                           // (ddr_mu_) the .msu's start, for each new place
	struct TrackMem
	{
		std::map<uint64_t, std::vector<uint8_t>> chunk; // by offset / CHUNK
		uint64_t loop = 0;                              // its loop point's offset (0: not known)
	};
	std::mutex trk_mu_;
	std::map<int, TrackMem> mem_;                      // (trk_mu_) by file index
	uint64_t mem_bytes_ = 0;                           // (trk_mu_)
};

// The program whose game plays now (one at a time; the main thread).
void bsx_program_play(BsxProgramGet *p);              // takes it (the one before is stopped at the
                                                      // next bsx_program_playing)
BsxProgramGet *bsx_program_playing(const char *game); // that game's program (nullptr: none, and
                                                      // a program of another game is stopped)

#endif

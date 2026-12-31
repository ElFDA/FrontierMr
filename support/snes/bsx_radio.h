// The Satellaview radio (SPEC.md 16): a station from the server's /bsx/radio
// (MP3, paced from "now") decoded on Main and given to the core's MSU-1
// player, which the BS-X viewer starts as track $F000 + the station. Music
// modules come as they are and play here with libxmp (lib/libxmp): the
// stream (v=2) is records, "MP3 " frames and "MOD " modules (from where in it,
// how long, its file, the module), all on one clock.
//
// The thread touches only its socket and the ring of decoded samples; the
// main thread (snes_poll) takes 1 KB sectors from the ring as the core asks.
#ifndef BSX_RADIO_H
#define BSX_RADIO_H

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class BsxRadio
{
public:
	static const int RATE = 44100;                 // the MSU-1's samples a second
	static const uint32_t TRACK_FIRST = 0xF001, TRACK_LAST = 0xF0FF;
	static const uint32_t TRACK_SIZE = 0xFFFFF000; // the track's size for the core (6 hours)

	BsxRadio(const std::string &host, uint16_t port, const std::string &key);
	~BsxRadio();
	static bool is_radio(uint32_t track) { return track >= TRACK_FIRST && track <= TRACK_LAST; }

	void tune(int station);                        // main thread: (again) from the start
	void stop();                                   // main thread
	void sector(uint8_t out[1024]);                // main thread: the next sector, "MSU1" first
	int station() const { return st; }
	unsigned short_sectors() const { return n_short; } // sectors padded with silence
	size_t buffered() const;                       // samples (stereo frames) in the ring
	bool live() const;                             // sound came within LIVE_MS (off the air: not)
	static const int LIVE_MS = 4000;

	// decoding, for the thread and the tests: MP3 bytes in, samples into the ring
	void feed(const char *data, size_t n);
	void finish();                                 // the stream ended: the rest of it
	// the stream's bytes as they come (the thread; the tests): "NPA2" and its
	// records, or MP3 from an older server; a module plays here, its time
	// (blocking while the ring is full)
	void feed_stream(const char *data, size_t n, int station);
	static const size_t MOD_MAX = 16u << 20;       // a module's record at most

	// The music player: where the
	// music the core plays is on the station's clock (the stream's
	// X-Radio-At, then the samples the core has taken since), the song there
	// (the thread asks /bsx/radio/at), and 16 bands of the sound the core
	// took last. Main thread.
	struct Now
	{
		int         state = 0;       // 0 off, 1 tuning (no clock yet), 2 playing
		uint32_t    pos_ms = 0, len_ms = 0;
		uint16_t    serial = 0;      // another song: another number
		bool        rows = false;    // the server has the song's tracker rows
		std::string title, artist, file;
		uint8_t     levels[16] = {}; // 0-32, low to high
		uint8_t     levels26[26] = {}; // the same in 26 bands (the radio's wide analyzer)
		uint16_t    kbps = 0;        // the MP3's bit rate in its last frame (0: none yet)
		long long   clock_ms = 0;    // the station's clock where the core plays (unix ms; 0 without one)
	};
	void now(Now *out);
	// the stream's answer's header lines (the thread; the tests)
	void heard_head(const std::string &head);
	// $3F50, Main's channel for the player: "NPRP", the station, the state,
	// the song's number (LE 16), where in it and its length (ms, LE 32), flags
	// (1: rows), 1 byte, the 16 levels, the title and the artist (28
	// characters each: Latin-1 as the viewer's font, spaces after), then the
	// seconds into the song and its length (LE 16, for the program's clock:
	// the 65816 does not divide); then (flags bit 1) the bit rate (LE 16),
	// the place in the song as 0-255, a byte, and 26 levels (0-32); 124
	// bytes, as the program reads them (a fast channel's file: no packet
	// header, as the server's $3F42)
	static std::vector<uint8_t> packet(int station, const Now &n);
	// $3F51-$3F60, the tracker (the player's other look): channels 4g+1 to
	// 4g+4 (g = the channel's offset from $3F51) of the song's rows around the
	// one playing, from the server's /bsx/radio/rows (the thread fetches them
	// once a song). "NPRW", the song's number (LE 16, as $3F50's), the state
	// (0 no rows for this song, 1 coming, 2 here), the song's channels, g, the
	// playing row's order, pattern and row, the seconds into the song and its
	// length (LE 16), 4 levels (0-32: a channel's last note's volume, falling
	// over 0.8 s), the title (28), then 16 rows with the playing one ninth:
	// its row in the pattern (255: none) and per channel 5 bytes (note,
	// instrument, volume, command, parameter as in the rows); 384 bytes
	static const int ROWS_GROUPS = 16;             // 64 channels
	std::vector<uint8_t> rows_packet(int group, const Now &n);

private:
	void run(int station);
	void decode(size_t keep);
	void push(const int16_t *pcm, int frames, int channels, int hz);
	void put(int16_t l, int16_t r);

	std::string host, key;
	uint16_t port;
	std::thread th;
	std::atomic<bool> quit { false };
	int st = 0;
	bool first = true;
	unsigned n_short = 0;
	std::atomic<long long> last_sound { 0 };        // steady clock ms of the last samples

	mutable std::mutex m;
	std::vector<int16_t> ring;                     // stereo frames
	size_t rd = 0, wr = 0, fill = 0;

	// the music player's clock: the stream's (X-Radio-At, unix ms) from the
	// sample written when it began, and the one before while its samples play
	struct Base { long long at_ms; uint64_t first; };
	Base base_now { 0, 0 }, base_before { 0, 0 };  // (m)
	uint64_t written = 0, taken = 0;               // samples into and out of the ring (m)
	int16_t hist[2048] = {};                       // the sound the core took last, mono (main thread)
	size_t hist_at = 0;
	// the song: the thread asks for the one at want_at (unix ms)
	struct Song { std::string file, title, artist; long long start = 0, len = 0; bool rows = false, mod = false; };
	mutable std::mutex song_m;
	Song song;                                     // (song_m)
	uint16_t serial = 0;                           // (song_m)
	std::atomic<long long> want_at { 0 };
	std::atomic<int> kbps_now { 0 };                // the decoder's last frame
	long long asked = 0;                           // main thread: when it last asked
	void ask_song(int station, long long t);       // the thread
	// the song's rows (song_m): the server's "NPMR" after its 12-byte head,
	// checked; rows_file: the song they were asked for (once a song)
	std::string rows_file;
	std::vector<uint8_t> rows;
	int rows_ch = 0;
	uint32_t rows_n = 0;
	void get_rows(const std::string &file);        // the thread
	// the rows of the modules played here (song_m), in the same form as the
	// server's: the one before still sounds while the next one is made
	struct ModRows { std::string file; std::vector<uint8_t> rows; int ch = 0; uint32_t n = 0; };
	ModRows mods[2];
	// the stream's records (the thread): 0 the start, 1 MP3 from an older
	// server, 2 records, 3 broken (the rest skipped)
	int smode = 0;
	std::string sbuf;
	void play_module(const uint8_t *p, size_t n, int station);

	// the decoder (the thread's)
	std::vector<uint8_t> in;                       // MP3 bytes not decoded yet
	bool synced = false;
	void *dec = nullptr;                           // drmp3dec
	double pos = 0;                                // the resampler's place between prev and the next input
	int16_t prev_l = 0, prev_r = 0;
	int last_hz = 0;
};

#endif

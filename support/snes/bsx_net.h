// Satellaview broadcast from the netplay server (SPEC 16.4).
//
// BsxNet asks the server's GET /bsx?key=<key>&v=<version> on its own thread,
// every 30 s, and keeps the newest broadcast in memory: the same packet files
// as a SatData folder (BSXhhhh-N.bin), which BsxFeed then cuts into frames
// for the core exactly as from the SD card. The thread touches only its
// socket and this store; the main thread reads the store (file()). A live
// channel the server has real-time (SPEC 16.11) comes over UDP on a second
// thread, which also touches only its socket and the store.
#ifndef BSX_NET_H
#define BSX_NET_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

// The /bsx body: "BSX1", version (u32), number of files (u16), then per file
// the logical channel (u16), the packet number (u16), the length (u32) and the
// bytes, little-endian. False for anything else (and then nothing is changed).
typedef std::map<uint32_t, std::vector<uint8_t>> BsxFiles;   // key: lci << 16 | n
bool bsx_parse(const std::string &body, uint32_t *version, BsxFiles *files);
inline uint32_t bsx_file_key(uint16_t lci, int n) { return (uint32_t)lci << 16 | (uint16_t)n; }

// The matchmaker: the broadcast's room index (logical channel
// 0xFFFF, above the 14 bits the BIOS tunes): "LCI id core md5 game" per line.
// A room is picked when the BIOS tunes its file's channel.
static const uint16_t BSX_LCI_ROOMS = 0xFFFF;
struct BsxRoom { std::string id, core, md5, game; };
typedef std::map<uint16_t, BsxRoom> BsxRooms;
// lines that do not fit (hex LCI 1-3FFF, an id of letters and digits, a core
// name, 32 hex digits, a game name) are skipped
BsxRooms bsx_room_index(const std::string &text);

// Real-time channels (SPEC 16.11): a live channel the server pushes over UDP as
// it changes, and the answer channels that go with it sent up the same way,
// instead of a POST each and a fetch every 250 ms. The live channel is asked
// with rt=1; a server that has it real-time answers with an offer beside the
// channel's file, on logical channel $FFFE (above the 14 bits a program tunes):
// "NPR1", the UDP port (u16; 0: the HTTP port), the live channel, the first and
// last answer channel (u16 each), a token of 16 bytes and the words the session
// has taken so far (u32), little-endian. The words of a session are numbered
// from 1 on; that count lets a Main that starts anew (a core reload) go on with
// a session the server still has for the player.
struct BsxRtOffer {
	uint16_t port, live, first, last;
	uint8_t token[16];
	uint32_t taken;
};
static const uint16_t BSX_LCI_RT_OFFER = 0xFFFE;
// false for anything else (and then *out is unchanged)
bool bsx_rt_offer_parse(const std::vector<uint8_t> &file, BsxRtOffer *out);

class BsxNet {
public:
	// the largest /bsx body taken: the server's broadcast of up to 16 MiB of
	// files (a week of broadcasts with its 1 MB programs is about 7 MB) and 8
	// bytes each; Main asks with max=BODY_MAX, and a server sends a larger
	// broadcast without its largest channels (an older Main took 4 MiB + 4 KiB
	// and says nothing)
	static const size_t BODY_MAX = 17u << 20;

	BsxNet(const std::string &host, uint16_t port, const std::string &key, unsigned interval_ms = 30000, const std::string &name = "");
	~BsxNet();                       // stops and joins the thread

	uint32_t version();              // 0 until the first broadcast has arrived
	// the broadcast's clock (/bsx/clock, SPEC 16.5): the server's time less
	// this one's (ms, half the request's time added) and its zone's offset
	// from UTC (s); serial changes when either moves (false: not known yet)
	bool clock(long long *skew_ms, int *utc_off, unsigned *serial);
	static const unsigned CLOCK_MS = 10 * 60 * 1000;   // asked again after this
	bool file(uint16_t lci, int n, std::vector<uint8_t> &out);
	unsigned answers();              // 200 and 304 answers so far (tests)

	// A running program's fast channels: its pictures are not
	// in the broadcast; want() asks GET /bsx/ch?key=<key>&lci=<channel>&more=1
	// for one on the thread (the server sends the channels after it in its
	// group with it, held as fetched too), and file(lci, 0) has it from then on (the newest
	// FAST_HELD; all forgotten when the broadcast changes). A channel the
	// server does not have is asked again after FAST_RETRY_MS at the earliest.
	static const uint16_t FAST_FIRST = 0x3000, FAST_LAST = 0x3EFF;
	static const size_t FAST_HELD = 64;
	static const unsigned FAST_RETRY_MS = 3000;
	static bool fast(uint16_t lci) { return lci >= FAST_FIRST && lci <= FAST_LAST; }
	void want(uint16_t lci);
	unsigned fetched();              // fast channels fetched so far

	// A poll's or quiz's answer: a program tunes stream 2 to
	// an answer channel ($2000-$2FFF); vote() sends it to POST
	// /bsx/vote?key=<key>&ch=<channel>&name=<the player's name> on the thread
	// (at most VOTES_QUEUED waiting, more are dropped and logged; one the server
	// refuses is dropped). A channel of the real-time channel's answers goes
	// with it instead (below).
	static const uint16_t VOTE_FIRST = 0x2000, VOTE_LAST = 0x2FFF;
	static const size_t VOTES_QUEUED = 8;
	static bool vote_channel(uint16_t ch) { return ch >= VOTE_FIRST && ch <= VOTE_LAST; }
	void vote(uint16_t ch);
	unsigned voted();                // answers the server took

	// The live quiz's channels ($3F40-$3F4F): their file changes all the time;
	// while the feed reads one (file() asked within LIVE_IDLE_MS) the thread
	// fetches it again from /bsx/ch (with the player's name) every LIVE_MS.
	static const uint16_t LIVE_FIRST = 0x3F40, LIVE_LAST = 0x3F4F;
	static const unsigned LIVE_MS = 250, LIVE_IDLE_MS = 3000;
	static bool live(uint16_t lci) { return lci >= LIVE_FIRST && lci <= LIVE_LAST; }
	unsigned live_fetched();         // live fetches so far (tests)

	// The real-time channel (bsx_rt_offer_parse): its own thread with a UDP
	// socket to the server's netplay port (the HTTP thread may wait seconds on a
	// request), sharing only this store and a pipe that wakes it.
	//   off: no offer; everything over HTTP as before.
	//   trying: an offer: a hello (a U without words) at once, every RT_HELLO_MS
	//     for RT_HELLO_FOR_MS, then every RT_HELLO_SLOW_MS; the live channel is
	//     still fetched over HTTP, and its words go over HTTP with the token and
	//     their sequence (the server hears each once, whichever way it came).
	//   on: the server answered (an A or an L): the live channel is no longer
	//     fetched; each L replaces its packet in the store the feed reads (so the
	//     newest is there when stream 2 tunes back to it from an answer channel).
	//     The words go up in U datagrams, all not yet taken from the oldest (at
	//     most RT_WORDS_PER_U): at once when RT_GAP_MS have passed since the last
	//     U, else at the end of them with what has come (the batching), again
	//     after RT_RESEND_MS while not taken, and a U without words after
	//     RT_KEEPALIVE_MS (the server pushes only to a client it hears from).
	//   Nothing from the server for RT_FALLBACK_MS: trying again, and the HTTP
	//   fetch at once. A G (the server does not know the token): off until the
	//   next HTTP answer brings a new offer.
	// The session rests (off, no datagrams) when the live channel has not been
	// read for LIVE_IDLE_MS and no word waits, and tries again when it is. A
	// word is never dropped without the log saying so (at most RT_WORDS_HELD
	// wait).
	enum RtState { RT_OFF, RT_TRYING, RT_ON };
	static const unsigned RT_HELLO_MS = 250, RT_HELLO_FOR_MS = 3000, RT_HELLO_SLOW_MS = 5000;
	static const unsigned RT_GAP_MS = 20, RT_RESEND_MS = 150, RT_KEEPALIVE_MS = 250, RT_FALLBACK_MS = 1500;
	static const unsigned RT_HTTP_RETRY_MS = 500;
	static const size_t RT_WORDS_HELD = 1024, RT_WORDS_PER_U = 64;
	RtState rt_state();
	unsigned rt_pushes();            // L datagrams taken so far (tests)
	unsigned rt_ups();               // U datagrams with words sent so far (tests)
	unsigned rt_words_waiting();     // words not yet taken by the server (tests)

private:
	std::string host, path_key, path_ch, path_clock, name;
	std::string key;                 // the players' key (the member card's login)
	uint16_t port;
	std::string who();               // "&name=...", with the member's ticket when there is one
	unsigned interval_ms;
	std::mutex mtx;
	std::condition_variable cv;
	bool quit = false;
	uint32_t ver = 0;
	unsigned n_answers = 0;
	bool clock_known = false;
	long long clock_skew = 0;
	int clock_off = 0;
	unsigned clock_serial = 0;
	void ask_clock();
	BsxFiles files;
	std::map<uint16_t, std::vector<uint8_t>> chans;
	std::deque<uint16_t> chan_order, wanted;
	std::map<uint16_t, std::chrono::steady_clock::time_point> refused;
	unsigned n_fetched = 0, n_voted = 0, n_live = 0;
	std::map<uint16_t, std::vector<uint8_t>> live_data;
	uint16_t live_lci = 0;
	std::chrono::steady_clock::time_point live_asked;
	std::deque<uint16_t> votes;
	unsigned votes_dropped = 0;
	std::thread thr;
	void fetch(uint16_t lci);
	void run();
	int get(const std::string &path, std::string *body);
	bool stopping();

	// the real-time channel's store (under mtx)
	bool rt_have = false;            // an offer is there
	bool rt_gone = false;            // the server answered G: its words go as plain answers until a new offer
	BsxRtOffer rt_offer = {};
	RtState rt_st = RT_OFF;
	// the words not taken yet: a number of this Main's own (rt_id) and the
	// channel; a word's sequence in the session is its number less rt_base
	std::deque<std::pair<uint32_t, uint16_t>> rt_words;
	uint32_t rt_id = 1, rt_base = 0;
	uint32_t rt_live_seq = 0;        // the newest L's sequence
	unsigned rt_n_pushes = 0, rt_n_ups = 0, rt_dropped = 0;
	std::chrono::steady_clock::time_point rt_http_retry;   // a sequenced POST not answered: again from then
	bool http_kick = false;          // the HTTP thread looks at once (the UDP went quiet: the live channel over HTTP)
	bool rt_by_http();               // (under mtx) the real-time words go over HTTP now
	void rt_take_offer(const BsxRtOffer &o);
	void rt_taken(uint32_t seq);
	void rt_wake();
	int rt_pipe[2] = {-1, -1};
	std::thread rt_thr;
	void rt_run();
};

// bsx_clock_parse: /bsx/clock's answer ("NPCK1", unix ms, offset s, zone):
// false when it is not one (or a time before 2020, an offset past 15 hours).
bool bsx_clock_parse(const std::string &body, long long *ms, int *utc_off);
// bsx_clock_tm: the broadcast's time as the RTC takes it: now (this MiSTer's
// clock) moved by skew_ms, in the zone utc_off seconds from UTC.
void bsx_clock_tm(time_t now, long long skew_ms, int utc_off, struct tm *tm);

#endif

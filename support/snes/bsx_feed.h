// Satellaview broadcast for the SNES core's receiver (rtl/chip/BSX/BSX_BS.vhd).
//
// The core has a queue per stream; the BIOS picks a channel on each stream.
// BsxFeed decides which frames go into which queue: for the channel a stream
// is on, the channel's files one after another (BSXhhhh-0.bin, -1.bin, ...,
// then from 0 again), each file one packet, cut into 22-byte frames with the
// status byte 0x10 on the first and 0x80 on the last frame, as Snes9x does with
// the same SatData files. Pure logic: the caller reads the core's state, asks
// for frames, and writes them (bsx.cpp on the MiSTer, snes_sim in simulation).
#ifndef BSX_FEED_H
#define BSX_FEED_H

#include <cstdint>
#include <functional>
#include <vector>

struct BsxCoreState {
	uint16_t ch[2];     // the channel each stream is on (14 bits), 0 = time (the core's own)
	uint8_t  gen[2];    // counts up each time the BIOS writes a channel
	uint8_t  free[2];   // free frames in the queue (0-128)
};

class BsxFeed {
public:
	static const int FRAME = 23;     // status byte + 22 data bytes
	static const int SLOTS = 128;    // frames per queue in the core
	// a file of the broadcast: false if channel lci has no file n
	typedef std::function<bool(uint16_t lci, int n, std::vector<uint8_t> &out)> Source;

	explicit BsxFeed(Source src) : src(src) { reset(); }
	void reset();

	// The frames to write into stream s now (header: stream, generation), at
	// most max_frames. Empty when nothing is due. now_us: a monotonic clock.
	// The batch format is the one ioctl index 5 carries:
	//   byte 0: stream (0/1), byte 1: generation, then n frames of 23 bytes.
	std::vector<uint8_t> poll(const BsxCoreState &st, int s, uint64_t now_us, int max_frames = SLOTS);

	// a missing file may be there now (a fast channel fetched): stream s
	// tries again at once instead of after RETRY_US
	void kick(int s);

	// for tests and the log
	int file_index(int s) const { return str[s].n; }
	uint32_t frames_sent(int s) const { return str[s].sent; }

	// A new packet on a channel waits until the previous one has been read
	// (the queue is empty) and then this long: fullsnes, "the transmitter
	// should not send new Packet Fragments (on the same Hardware Channel) for
	// at least 1/60 seconds".
	static const uint64_t GAP_US = 20000;
	// The Zelda world's live channel (one file, new every 15 ms): a packet that
	// is new goes as soon as the one before it has been read, so the game has one
	// every frame; the same one again keeps the gap.
	static const uint16_t LIVE_CH = 0x3F4F;
	// a channel without files is tried again after this long
	static const uint64_t RETRY_US = 1000000;

private:
	struct Stream {
		uint16_t ch;
		uint8_t gen;
		bool known;                 // ch/gen seen at least once
		int n;                      // file number in the channel's sequence
		std::vector<uint8_t> file;  // the current packet
		uint32_t frame;             // next frame of it
		uint32_t frames;            // frames in it (0: none loaded)
		bool done;                  // all of it written; the next waits for the gap
		uint64_t wait_until;        // the gap, or the retry of a missing file
		uint32_t sent;
	};
	Source src;
	Stream str[2];
	bool load(Stream &t, uint64_t now_us);
};

#endif

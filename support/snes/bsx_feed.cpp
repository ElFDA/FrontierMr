// Satellaview broadcast for the SNES core's receiver: see bsx_feed.h.
#include <cstddef>
#include "bsx_feed.h"

void BsxFeed::reset()
{
	for (int s = 0; s < 2; s++) str[s] = Stream{0, 0, false, 0, {}, 0, 0, false, 0, 0};
}

void BsxFeed::kick(int s)
{
	Stream &t = str[s];
	if (!t.frames && !t.done) t.wait_until = 0;
}

bool BsxFeed::load(Stream &t, uint64_t now_us)
{
	t.file.clear();
	if (!src(t.ch, t.n, t.file) || t.file.empty()) {
		// past the last file: from the first again (Snes9x does the same)
		t.file.clear();
		if (t.n == 0 || !src(t.ch, t.n = 0, t.file) || t.file.empty()) {
			t.n = 0;
			t.frames = 0;
			t.wait_until = now_us + RETRY_US;
			return false;
		}
	}
	t.frame = 0;
	t.frames = (uint32_t)((t.file.size() + 21) / 22);
	t.done = false;
	return true;
}

std::vector<uint8_t> BsxFeed::poll(const BsxCoreState &st, int s, uint64_t now_us, int max_frames)
{
	std::vector<uint8_t> out;
	Stream &t = str[s];
	if (!t.known || st.ch[s] != t.ch || st.gen[s] != t.gen) {
		// the BIOS picked a channel (or the core was reset): its files from the first
		t = Stream{st.ch[s], st.gen[s], true, 0, {}, 0, 0, false, 0, t.sent};
	}
	if (!t.ch) return out;   // channel 0 is the time, the core answers it itself

	if (t.done) {
		if (st.free[s] < SLOTS) return out;          // not all read yet
		if (!t.wait_until) t.wait_until = now_us + GAP_US;
		if (now_us < t.wait_until) {
			if (t.ch != LIVE_CH) return out;
			std::vector<uint8_t> next;
			if (!src(t.ch, 0, next) || next == t.file) return out;   // a new one goes at once
		}
		t.done = false;
		t.frames = 0;
		t.wait_until = 0;
		if (t.ch != LIVE_CH) t.n++;
	}
	if (!t.frames) {
		if (now_us < t.wait_until) return out;
		if (!load(t, now_us)) return out;
	}

	uint32_t n = t.frames - t.frame;
	if (n > st.free[s]) n = st.free[s];
	if (max_frames >= 0 && n > (uint32_t)max_frames) n = (uint32_t)max_frames;
	if (!n) return out;

	out.reserve(2 + n * FRAME);
	out.push_back((uint8_t)s);
	out.push_back(t.gen);
	for (uint32_t i = 0; i < n; i++, t.frame++) {
		uint8_t status = 0;
		if (t.frame == 0) status |= 0x10;
		if (t.frame == t.frames - 1) status |= 0x80;
		out.push_back(status);
		size_t at = (size_t)t.frame * 22;
		for (int b = 0; b < 22; b++) out.push_back(at + b < t.file.size() ? t.file[at + b] : 0xFF);
	}
	t.sent += n;
	if (t.frame == t.frames) {
		t.done = true;
		t.wait_until = 0;
	}
	return out;
}

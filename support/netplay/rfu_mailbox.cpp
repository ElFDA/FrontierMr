// rfu_mailbox.cpp — the HPS side of the wireless adapter's mailbox (SPEC.md 13.3).

#include "rfu_mailbox.h"

namespace {
const uint64_t MAGIC = 0x4742415246553031ull;   // "GBARFU01" as gba_rfu.sv writes it
const uint32_t OFF_MAGIC = 0x000, OFF_STATUS = 0x008, OFF_CMD = 0x010, OFF_CDATA = 0x018,
               OFF_ANS = 0x200, OFF_ADATA = 0x208, OFF_EVT = 0x500, OFF_EDATA = 0x508;
const int MAX_CMD_WORDS = 32, MAX_ANS_WORDS = 64, MAX_EVT_WORDS = 4;

// answer and event data carry {seq16, index16} in the upper half: the FPGA
// reads the header first and may see a data word before it has landed (the
// HPS's writes and the FPGA's reads take different ways to the DDR3); it reads
// a word again until its tag is right
uint64_t tagged(uint16_t seq, int i, uint32_t word) { return (uint64_t)((uint32_t)seq << 16 | (uint16_t)i) << 32 | word; }
}

bool RfuMailbox::present() const
{
	return rd(OFF_MAGIC) == MAGIC;
}

bool RfuMailbox::poll(uint32_t now_ms, Rfu &rfu)
{
	if (!present()) { synced_ = false; return false; }
	bool did = false;

	// SD pulses (and the core starting) reset the adapter
	uint64_t st = rd(OFF_STATUS);
	if ((uint32_t)st == (uint32_t)(st >> 32))
	{
		uint16_t resets = (uint16_t)(st >> 16);
		if (!synced_ || resets != resets_)
		{
			resets_ = resets;
			rfu.reset();
			if (trace) trace('R', 0, nullptr, 0, nullptr, 0);
			waiting_ = false;
			did = true;
		}
	}

	// a new command: both halves alike, a sequence number not served yet
	uint64_t h = rd(OFF_CMD);
	uint32_t lo = (uint32_t)h;
	if (lo == (uint32_t)(h >> 32))
	{
		uint16_t seq = lo >> 16;
		if (!synced_) { last_seq_ = seq; synced_ = true; }   // what was there before is old
		else if (seq != last_seq_)
		{
			last_seq_ = seq;
			uint8_t cmd = (uint8_t)(lo >> 8);
			int len = lo & 0xff;
			if (len > MAX_CMD_WORDS) len = MAX_CMD_WORDS;
			uint32_t in[MAX_CMD_WORDS], out[Rfu::MAX_WORDS];
			for (int i = 0; i < len; i++) in[i] = (uint32_t)rd(OFF_CDATA + 8 * i);
			int n = rfu.command(cmd, in, len, out);
			commands_++;
			last_cmd_ = cmd;
			if (trace) trace('C', cmd, in, len, out, n);
			uint32_t hdr;
			if (n < 0)
			{
				wr(OFF_ADATA, tagged(seq, 0, (uint32_t)-n));   // error code
				hdr = (uint32_t)seq << 16 | 1 << 8 | 1;
			}
			else
			{
				if (n > MAX_ANS_WORDS) n = MAX_ANS_WORDS;
				for (int i = 0; i < n; i++) wr(OFF_ADATA + 8 * i, tagged(seq, i, out[i]));
				hdr = (uint32_t)seq << 16 | (uint32_t)n;
			}
			wr(OFF_ANS, twice(hdr));   // after the data
			if (n >= 0 && Rfu::waits(cmd))
			{
				rfu.begin_wait(now_ms);
				waiting_ = true;
			}
			did = true;
		}
	}
	else if (!synced_) synced_ = true;

	// the adapter is clock master: hand the event to the core when there is one
	if (waiting_)
	{
		uint32_t ev[8];
		int n = rfu.wait_poll(now_ms, ev);
		if (n > 0)
		{
			if (n > MAX_EVT_WORDS) n = MAX_EVT_WORDS;
			if (trace) trace('E', 0, nullptr, 0, ev, n);
			eseq_++;
			if (!eseq_) eseq_ = 1;
			for (int i = 0; i < n; i++) wr(OFF_EDATA + 8 * i, tagged(eseq_, i, ev[i]));
			wr(OFF_EVT, twice((uint32_t)eseq_ << 16 | (uint32_t)n));
			waiting_ = false;
			did = true;
		}
	}
	return did;
}

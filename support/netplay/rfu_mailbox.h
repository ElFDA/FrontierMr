// rfu_mailbox.h — the HPS side of the wireless adapter's mailbox
// (SPEC.md 13.3; the FPGA side is GBA_MiSTer rtl/gba_rfu.sv). Works on a plain
// pointer to the mailbox so the same code runs in Main (DDR3 mapped) and in the
// core's test bench (an array). No OS calls.

#ifndef RFU_MAILBOX_H
#define RFU_MAILBOX_H

#include <stdint.h>
#include "rfu.h"
#include <functional>

class RfuMailbox
{
public:
	static const uint32_t SIZE = 0x600;            // bytes from the base
	explicit RfuMailbox(volatile uint64_t *base) : mb_(base) {}

	bool present() const;                          // the core wrote its magic
	// Serves the core: a reset, a new command, events while waiting.
	// Returns true when something was done.
	bool poll(uint32_t now_ms, Rfu &rfu);

	uint32_t commands() const { return commands_; }  // observation (tests)
	uint8_t last_cmd() const { return last_cmd_; }   // the command served last

	// optional: every command ('C', its words, the answer; n < 0 an error) and
	// every event ('E', no command words) for a trace file
	std::function<void(char kind, uint8_t cmd, const uint32_t *in, int len, const uint32_t *out, int n)> trace;

private:
	volatile uint64_t *mb_;
	uint16_t last_seq_ = 0, eseq_ = 0, resets_ = 0;
	bool synced_ = false, waiting_ = false;
	uint32_t commands_ = 0;
	uint8_t last_cmd_ = 0;

	uint64_t rd(uint32_t off) const { return mb_[off / 8]; }
	void wr(uint32_t off, uint64_t v) { mb_[off / 8] = v; }
	static uint64_t twice(uint32_t v) { return (uint64_t)v << 32 | v; }
};

#endif

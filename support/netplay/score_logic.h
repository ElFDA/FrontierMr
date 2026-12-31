// High scores: the game's description from the server and the
// arithmetic from watched RAM bytes to a score. Pure logic, no I/O, so it
// builds in the x86 tests (score.cpp does the SPI and the network).
//
// Description (the server's /scoredef, server/scores.go):
//   addr=0x0531,0x0532      up to 8 RAM addresses, most significant first
//   format=digits           digits (one digit per byte), bcd, le, be
//   digitbase=0             digits: the byte for digit 0 (games that keep tile numbers)
//   multiply=10             the score is the value times this
//   max=9999990             anything above is not sent
//   active=0x0040==0x01     optional: only while this address holds this value
//                           (one more watch slot; keeps the attract mode out)
#ifndef SCORE_LOGIC_H
#define SCORE_LOGIC_H

#include <cstdint>
#include <string>
#include <vector>

struct ScoreDef {
	std::string game;
	std::vector<uint32_t> addr;
	enum Format { DIGITS, BCD, LE, BE } format = DIGITS;
	int digitbase = 0;
	int64_t multiply = 1, max = 0;
	bool has_active = false;
	uint32_t active_addr = 0;
	uint8_t active_val = 0;
	std::vector<uint32_t> slots() const;   // the watch slots: addr, then active_addr
};

// false (and why) for a description Main cannot use
bool score_parse(const std::string &text, ScoreDef *d, std::string *why);

// the score from the watched bytes (in slot order), -1 when a byte is not a
// valid digit for the format
int64_t score_value(const ScoreDef &d, const std::vector<uint8_t> &bytes);

// When to send: a change of the score starts a 2 s wait (games rewrite the
// same value often, so a write alone does not); when the score stayed the
// same for that long, every score address has been written at least once,
// the active condition holds (else it waits for it) and the score is above
// the best sent this game, it is due.
class ScoreTracker {
public:
	explicit ScoreTracker(const ScoreDef &d) : def(d) {}
	// returns the score to send now, or -1
	int64_t poll(uint64_t now_ms, const std::vector<uint8_t> &values, const std::vector<uint8_t> &counts);
	int64_t best() const { return sent; }
	static const uint64_t SETTLE_MS = 2000;
private:
	ScoreDef def;
	std::vector<uint8_t> last_counts;
	std::vector<bool> written;
	uint64_t changed_at = 0;
	bool pending = false;
	int64_t last_score = -1;
	int64_t sent = 0;
};

#endif

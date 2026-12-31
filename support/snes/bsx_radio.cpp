// The Satellaview radio: see bsx_radio.h.
#include "bsx_radio.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

#include "../netplay/http_req.h"

#define DR_MP3_IMPLEMENTATION
#define DR_MP3_NO_STDIO
#include "../../lib/dr_mp3/dr_mp3.h"
#define LIBXMP_STATIC
#include "../../lib/libxmp/include/xmp.h"

static const size_t RING = BsxRadio::RATE * 6;   // 6 s: the server sends 3 s ahead
// a song's rows at most (a module of 64 channels and 20 minutes is under it)
static const size_t ROWS_MAX = 8u << 20;
static const size_t LOOK_BYTES = 4096;             // kept back while more comes (the largest frame fits)

BsxRadio::BsxRadio(const std::string &h, uint16_t p, const std::string &k) : host(h), key(k), port(p)
{
	ring.assign(RING * 2, 0);
	dec = new drmp3dec;
	drmp3dec_init((drmp3dec *)dec);
}

BsxRadio::~BsxRadio()
{
	stop();
	delete (drmp3dec *)dec;
}

void BsxRadio::stop()
{
	quit = true;
	if (th.joinable()) th.join();
	quit = false;
	st = 0;
}

void BsxRadio::tune(int station)
{
	stop();
	{
		std::lock_guard<std::mutex> g(m);
		rd = wr = fill = 0;
		base_now = base_before = Base { 0, 0 };
		written = taken = 0;
	}
	{
		std::lock_guard<std::mutex> g(song_m);
		song = Song();
		serial++;
		rows_file.clear();
		rows.clear();
		rows_ch = 0;
		rows_n = 0;
		for (auto &mr : mods) mr = ModRows();
	}
	smode = 0;
	sbuf.clear();
	want_at = 0;
	asked = 0;
	kbps_now = 0;
	memset(hist, 0, sizeof(hist));
	in.clear();
	synced = false;
	drmp3dec_init((drmp3dec *)dec);
	pos = 0;
	prev_l = prev_r = 0;
	last_hz = 0;
	first = true;
	n_short = 0;
	st = station;
	printf("BS-X radio: station %d\n", station);
	if (!host.empty()) th = std::thread(&BsxRadio::run, this, station);
}

static long long ms_now()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool BsxRadio::live() const
{
	return st && (buffered() > 0 || ms_now() - last_sound < LIVE_MS);
}

size_t BsxRadio::buffered() const
{
	std::lock_guard<std::mutex> g(m);
	return fill;
}

void BsxRadio::sector(uint8_t out[1024])
{
	size_t at = 0;
	if (first)
	{
		memcpy(out, "MSU1", 4);
		memset(out + 4, 0, 4);                     // the loop point (no loop: the core asks on)
		at = 8;
		first = false;
	}
	size_t want = (1024 - at) / 4, got = 0;
	{
		std::lock_guard<std::mutex> g(m);
		for (; got < want && fill; got++, fill--)
		{
			int16_t l = ring[rd * 2], r = ring[rd * 2 + 1];
			out[at++] = l & 0xFF; out[at++] = (l >> 8) & 0xFF;
			out[at++] = r & 0xFF; out[at++] = (r >> 8) & 0xFF;
			rd = (rd + 1) % RING;
			hist[hist_at] = (int16_t)((l + r) / 2);
			hist_at = (hist_at + 1) % (sizeof(hist) / sizeof(hist[0]));
		}
		taken += got;
	}
	if (got < want)
	{
		n_short++;
		memset(out + at, 0, 1024 - at);            // not there (yet): silence
	}
}

// put: one stereo frame into the ring, waiting while it is full (the
// server's pace and the core's use keep it about half full).
void BsxRadio::put(int16_t l, int16_t r)
{
	for (;;)
	{
		{
			std::lock_guard<std::mutex> g(m);
			if (fill < RING)
			{
				ring[wr * 2] = l;
				ring[wr * 2 + 1] = r;
				wr = (wr + 1) % RING;
				fill++;
				written++;
				return;
			}
		}
		if (quit) return;
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
}

// push: decoded samples (8 to 48 kHz, mono or stereo) as 44.1 kHz stereo,
// by linear steps between the samples.
void BsxRadio::push(const int16_t *pcm, int frames, int channels, int hz)
{
	if (hz < 8000 || hz > 48000 || channels < 1 || channels > 2) return;
	if (hz != last_hz)
	{
		last_hz = hz;
		pos = 0;
	}
	if (hz == RATE)
	{
		for (int i = 0; i < frames && !quit; i++)
			put(pcm[i * channels], pcm[i * channels + channels - 1]);
		if (frames) prev_l = pcm[(frames - 1) * channels], prev_r = pcm[(frames - 1) * channels + channels - 1];
		return;
	}
	// pos: where the next output sample lies after prev (0..1 = between prev
	// and input 0, k..k+1 between input k-1 and k)
	double step = (double)hz / RATE;
	for (int k = 0; k < frames && !quit; k++)
	{
		int16_t l = pcm[k * channels], r = pcm[k * channels + channels - 1];
		while (pos < 1.0 && !quit)
		{
			put((int16_t)(prev_l + (l - prev_l) * pos), (int16_t)(prev_r + (r - prev_r) * pos));
			pos += step;
		}
		pos -= 1.0;
		prev_l = l;
		prev_r = r;
	}
}

void BsxRadio::feed(const char *data, size_t n)
{
	in.insert(in.end(), (const uint8_t *)data, (const uint8_t *)data + n);
	decode(LOOK_BYTES);
}

void BsxRadio::finish()
{
	decode(0);
	in.clear();
	synced = false;
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static std::string field_ok(const std::string &s, size_t n);

void BsxRadio::feed_stream(const char *data, size_t n, int station)
{
	if (smode == 1) { feed(data, n); return; }
	if (smode == 3) return;
	sbuf.append(data, n);
	if (smode == 0)
	{
		if (sbuf.size() < 4) return;
		if (sbuf.compare(0, 4, "NPA2"))
		{
			// an older server: its MP3 as it comes
			smode = 1;
			std::string b;
			b.swap(sbuf);
			feed(b.data(), b.size());
			return;
		}
		smode = 2;
		sbuf.erase(0, 4);
	}
	size_t at = 0;
	while (!quit && sbuf.size() - at >= 8)
	{
		const uint8_t *h = (const uint8_t *)sbuf.data() + at;
		uint32_t len = le32(h + 4);
		if (len > MOD_MAX + 4096)
		{
			printf("BS-X radio: a record of %u bytes: the stream is not one\n", len);
			smode = 3;
			sbuf.clear();
			return;
		}
		if (sbuf.size() - at < 8 + (size_t)len) break;
		if (!memcmp(h, "MP3 ", 4)) feed((const char *)h + 8, len);
		else if (!memcmp(h, "MOD ", 4)) play_module(h + 8, len, station);
		at += 8 + len;                             // (another kind: skipped)
	}
	sbuf.erase(0, at);
}

// fx_char: the command as the module's tracker shows it ('0'-'9', 'A'-'Z'):
// Scream Tracker 3 and Impulse Tracker by their letters (libxmp's codes back
// through its loaders' tables), the rest as Protracker and Fasttracker; '?'
// for one with no letter there
static uint8_t fx_char(bool letters, uint8_t fxt)
{
	if (letters)
	{
		switch (fxt)
		{
		case 0xa3: return 'A';                     // FX_S3M_SPEED
		case 0x0b: return 'B';
		case 0x0d: case 0x8e: return 'C';          // FX_BREAK, FX_IT_BREAK
		case 0x0a: return 'D';
		case 0x02: return 'E';
		case 0x01: return 'F';
		case 0x03: return 'G';
		case 0x04: return 'H';
		case 0x1d: return 'I';
		case 0xb4: return 'J';
		case 0x06: return 'K';
		case 0x05: return 'L';
		case 0x80: return 'M';
		case 0x81: return 'N';
		case 0x09: return 'O';
		case 0x89: return 'P';
		case 0x1b: return 'Q';
		case 0x07: return 'R';
		case 0xfe: return 'S';
		case 0xab: case 0x87: return 'T';          // FX_S3M_BPM, FX_IT_BPM
		case 0xac: return 'U';
		case 0x10: return 'V';
		case 0x11: return 'W';
		case 0x08: return 'X';
		case 0x8a: return 'Y';
		case 0xbe: return 'Z';
		}
		return '?';
	}
	return fxt < 36 ? (uint8_t)"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"[fxt] : '?';
}

// play_module: a "MOD " record: from where (ms into the module) and how long
// (ms), its file's name, the module. It plays here exactly that long, into the
// ring as the core takes it: silence after an end that comes early, cut at one
// that comes late, so the clock goes on as the server's. Its rows go into a
// slot of mods as each row starts, at its time in the song.
void BsxRadio::play_module(const uint8_t *p, size_t n, int station)
{
	decode(0);                                     // the MP3 before it, all of it first
	in.clear();
	synced = false;
	kbps_now = 0;
	if (n < 10) return;
	uint32_t from = le32(p), play = le32(p + 4);
	size_t nl = p[8] | p[9] << 8;
	if (10 + nl > n || play > 24u * 3600 * 1000) return;
	std::string file = field_ok(std::string((const char *)p + 10, nl), 40);
	const uint8_t *data = p + 10 + nl;
	size_t len = n - 10 - nl;
	const uint64_t total = (uint64_t)play * RATE / 1000;
	uint64_t done = 0;
	auto service = [&]() { if (long long t = want_at.exchange(0)) ask_song(station, t); };

	xmp_context c = xmp_create_context();
	struct xmp_test_info ti;
	bool letters = false;
	int shift = 12;                                // libxmp's notes to the rows' (C-0 = 1) by format
	if (xmp_test_module_from_memory(data, (long)len, &ti) == 0)
	{
		letters = strstr(ti.type, "Impulse Tracker") || strstr(ti.type, "Scream Tracker 3");
		shift = strstr(ti.type, "Impulse Tracker") ? 0 :
		        (strstr(ti.type, "Protracker") || strstr(ti.type, "Soundtracker") || strstr(ti.type, "Amiga")) ? 36 : 12;
	}
	if (c && xmp_load_module_from_memory(c, data, (long)len) == 0 && xmp_start_player(c, RATE, 0) == 0)
	{
		struct xmp_module_info mi;
		xmp_get_module_info(c, &mi);
		const struct xmp_module *m = mi.mod;
		int ch = m->chn < 1 ? 1 : m->chn > ROWS_GROUPS * 4 ? ROWS_GROUPS * 4 : m->chn;
		if (from) xmp_seek_time(c, (int)from);
		ModRows *slot;
		{
			std::lock_guard<std::mutex> g(song_m);
			// (the slot not holding the song that sounds now)
			slot = &mods[mods[0].file == song.file && !song.file.empty() ? 1 : 0];
			*slot = ModRows();
			slot->file = file;
			slot->ch = ch;
		}
		printf("BS-X radio: %s, a module of %d channels (%s), from %u ms for %u ms\n", file.c_str(), m->chn, ti.type, from, play);
		int last_pos = -1, last_row = -1;
		std::vector<uint8_t> row(8 + 5 * (size_t)ch);
		while (done < total && !quit)
		{
			if (xmp_play_frame(c) != 0) break;
			struct xmp_frame_info fi;
			xmp_get_frame_info(c, &fi);
			if (fi.loop_count > 0) break;          // (once through: the server's length)
			if (fi.pos != last_pos || fi.row != last_row)
			{
				last_pos = fi.pos;
				last_row = fi.row;
				uint32_t at = from + (uint32_t)(done * 1000 / RATE);
				memset(row.data(), 0, row.size());
				row[0] = at & 0xFF; row[1] = at >> 8 & 0xFF; row[2] = at >> 16 & 0xFF; row[3] = at >> 24;
				row[4] = (uint8_t)fi.pos; row[5] = (uint8_t)fi.pattern; row[6] = (uint8_t)fi.row;
				if (fi.pattern >= 0 && fi.pattern < m->pat && fi.row >= 0 && fi.row < m->xxp[fi.pattern]->rows)
				{
					for (int k = 0; k < ch && k < m->chn; k++)
					{
						int tr = m->xxp[fi.pattern]->index[k];
						if (tr < 0 || tr >= m->trk || fi.row >= m->xxt[tr]->rows) continue;
						const struct xmp_event &e = m->xxt[tr]->event[fi.row];
						uint8_t *o = &row[8 + 5 * k];
						o[0] = e.note == XMP_KEY_OFF ? 255 : e.note == XMP_KEY_CUT ? 254 : e.note == XMP_KEY_FADE ? 253 :
						       !e.note || e.note > 0x80 ? 0 : (uint8_t)(e.note > shift ? e.note - shift : 1);
						o[1] = e.ins;
						o[2] = e.vol ? (uint8_t)(e.vol - 1 > 64 ? 64 : e.vol - 1) : 255;
						o[3] = e.fxt || e.fxp ? fx_char(letters, e.fxt) : 0;
						o[4] = e.fxp;
					}
				}
				std::lock_guard<std::mutex> g(song_m);
				if (slot->rows.size() < ROWS_MAX)
				{
					slot->rows.insert(slot->rows.end(), row.begin(), row.end());
					slot->n++;
				}
			}
			const int16_t *s = (const int16_t *)fi.buffer;
			int frames = fi.buffer_size / 4;
			for (int i = 0; i < frames && done < total && !quit; i++, done++) put(s[2 * i], s[2 * i + 1]);
			last_sound = ms_now();
			service();
		}
		xmp_end_player(c);
		xmp_release_module(c);
	}
	else printf("BS-X radio: %s: libxmp does not play it (%zu bytes): its time silent\n", file.c_str(), len);
	if (c) xmp_free_context(c);
	// the rest of its time: silence (the clock goes on)
	for (; done < total && !quit; done++)
	{
		put(0, 0);
		if (!(done & 4095)) service();
	}
}

// decode: the frames in "in", keeping keep bytes back for a frame still
// coming.
void BsxRadio::decode(size_t keep)
{
	size_t used = 0;
	drmp3d_sample_t pcm[DRMP3_MAX_SAMPLES_PER_FRAME];
	while (!quit && in.size() - used > keep)
	{
		drmp3dec_frame_info info;
		int ns = drmp3dec_decode_frame((drmp3dec *)dec, in.data() + used, (int)(in.size() - used), pcm, &info);
		if (!info.frame_bytes) break;
		used += info.frame_bytes;
		if (ns > 0)
		{
			synced = true;
			last_sound = ms_now();
			kbps_now = info.bitrate_kbps;
			push(pcm, ns, info.channels, info.sample_rate);
		}
	}
	in.erase(in.begin(), in.begin() + used);
	if (in.size() > 256 * 1024) in.clear();       // never a frame in it: start over
}

void BsxRadio::run(int station)
{
	std::string path = "/bsx/radio?key=" + http_url_enc(key) + "&st=" + std::to_string(station) + "&v=2";
	while (!quit)
	{
		std::string head;
		bool heard = false;
		int code = http_stream(host, port, path, [&](const char *d, size_t n) {
			if (!heard) { heard = true; heard_head(head); }
			feed_stream(d, n, station);
			if (long long t = want_at.exchange(0)) ask_song(station, t);
			return !quit.load();
		}, [this] { return quit.load(); }, &head);
		if (quit) break;
		finish();
		smode = 0;
		sbuf.clear();
		printf("BS-X radio: station %d %s, again in 3 s\n", station, code < 0 ? "not answering" : code == 200 ? "ended" : "refused");
		for (int i = 0; i < 30 && !quit; i++)
		{
			if (long long t = want_at.exchange(0)) ask_song(station, t);
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
	}
}

// the server's times (unix ms) at most: about 35000 years, so that sums stay
// far from overflowing
static const long long CLOCK_MAX = 1LL << 50;

void BsxRadio::heard_head(const std::string &head)
{
	// "X-Radio-At: <unix ms>" (any case); a server without it: no clock
	long long at = 0;
	for (size_t p = 0; p < head.size(); )
	{
		size_t e = head.find("\r\n", p);
		std::string l = head.substr(p, e == std::string::npos ? std::string::npos : e - p);
		p = e == std::string::npos ? head.size() : e + 2;
		if (l.size() > 11 && !strncasecmp(l.c_str(), "X-Radio-At:", 11)) at = strtoll(l.c_str() + 11, nullptr, 10);
	}
	if (at <= 0 || at > CLOCK_MAX) return;
	std::lock_guard<std::mutex> g(m);
	base_before = base_now;
	base_now = Base { at, written };
}

// a field of the at line: printable, at most n bytes
static std::string field_ok(const std::string &s, size_t n)
{
	std::string out;
	for (unsigned char c : s) if (c >= 0x20 && c != 0x7F && out.size() < n) out += (char)c;
	return out;
}

void BsxRadio::ask_song(int station, long long t)
{
	std::string body;
	int code = http_request(host, port, "GET", "/bsx/radio/at?key=" + http_url_enc(key) + "&st=" + std::to_string(station) +
	                        "&t=" + std::to_string(t), "", nullptr, &body, 2048, [this] { return quit.load(); });
	if (code != 200) return;
	std::string f[8];
	int k = 0;
	for (char c : body)
	{
		if (c == '\n' || c == '\r') break;
		if (c == '\t') { if (++k >= 8) break; }
		else if (f[k].size() < 200) f[k] += c;
	}
	if (k != 6 || f[0] != "NPRS1") return;
	Song s;
	s.file = field_ok(f[1], 40);
	s.start = strtoll(f[2].c_str(), nullptr, 10);
	s.len = strtoll(f[3].c_str(), nullptr, 10);
	s.title = field_ok(f[4], 120);
	s.artist = field_ok(f[5], 120);
	s.rows = f[6] == "rows" || f[6] == "mod";
	s.mod = f[6] == "mod";                         // (played here: its rows are Main's own)
	if (s.start <= 0 || s.start > CLOCK_MAX || s.len <= 0 || s.len > 24LL * 3600 * 1000) return;
	bool want_rows;
	{
		std::lock_guard<std::mutex> g(song_m);
		if (s.file != song.file || s.start != song.start) serial++;
		song = s;
		want_rows = s.rows && !s.mod && rows_file != s.file;
	}
	if (want_rows) get_rows(s.file);
}

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }


// a song's rows from /bsx/radio/rows: "NPMR", the channels (1-64), 3 bytes,
// the rows (u32 LE), then per row 8 bytes (its start in ms, order, pattern,
// row, 1 byte) and 5 per channel; anything else is no rows
void BsxRadio::get_rows(const std::string &file)
{
	std::string body;
	int code = http_request(host, port, "GET", "/bsx/radio/rows?key=" + http_url_enc(key) + "&file=" + http_url_enc(file),
	                        "", nullptr, &body, ROWS_MAX, [this] { return quit.load(); });
	std::vector<uint8_t> d;
	int ch = 0;
	uint32_t n = 0;
	if (code == 200 && body.size() >= 12 && !memcmp(body.data(), "NPMR", 4))
	{
		ch = (uint8_t)body[4];
		n = rd32((const uint8_t *)body.data() + 8);
		size_t per = 8 + 5 * (size_t)ch;
		if (ch >= 1 && ch <= ROWS_GROUPS * 4 && n >= 1 && n <= (body.size() - 12) / per && body.size() == 12 + n * per)
			d.assign(body.begin() + 12, body.end());
	}
	if (d.empty()) ch = 0, n = 0;
	printf("BS-X radio: %s's rows: %u rows of %d channels\n", file.c_str(), n, ch);
	std::lock_guard<std::mutex> g(song_m);
	rows_file = file;                              // asked: not again for this song
	rows.swap(d);
	rows_ch = ch;
	rows_n = n;
}

// fft: in place, n a power of two (radix 2)
static void fft(double *re, double *im, size_t n)
{
	for (size_t i = 1, j = 0; i < n; i++)
	{
		size_t bit = n >> 1;
		for (; j & bit; bit >>= 1) j ^= bit;
		j ^= bit;
		if (i < j) { double t = re[i]; re[i] = re[j]; re[j] = t; t = im[i]; im[i] = im[j]; im[j] = t; }
	}
	for (size_t len = 2; len <= n; len <<= 1)
	{
		double a = -2.0 * M_PI / len, wr = cos(a), wi = sin(a);
		for (size_t i = 0; i < n; i += len)
		{
			double cr = 1, ci = 0;
			for (size_t k = 0; k < len / 2; k++)
			{
				size_t p = i + k, q = i + k + len / 2;
				double tr = re[q] * cr - im[q] * ci, ti = re[q] * ci + im[q] * cr;
				re[q] = re[p] - tr; im[q] = im[p] - ti;
				re[p] += tr; im[p] += ti;
				double nr = cr * wr - ci * wi;
				ci = cr * wi + ci * wr;
				cr = nr;
			}
		}
	}
}

void BsxRadio::now(Now *out)
{
	*out = Now();
	if (!st) return;
	long long pos = 0;
	{
		std::lock_guard<std::mutex> g(m);
		const Base &b = taken >= base_now.first || !base_before.at_ms ? base_now : base_before;
		if (!b.at_ms) { out->state = 1; return; }
		// signed: the base before can begin after the samples taken when two
		// streams came before the core played the first one's
		pos = b.at_ms + ((long long)taken - (long long)b.first) * 1000 / RATE;
	}
	out->state = 2;
	out->clock_ms = pos;
	{
		std::lock_guard<std::mutex> g(song_m);
		bool in_song = song.len && pos >= song.start && pos < song.start + song.len;
		if (in_song)
		{
			out->pos_ms = (uint32_t)(pos - song.start);
			out->len_ms = (uint32_t)song.len;
			out->title = song.title;
			out->artist = song.artist;
			out->file = song.file;
			out->rows = song.rows;
		}
		out->serial = serial;
		// another song (or none yet): asked for, at most once a second
		if (!in_song && ms_now() - asked >= 1000)
		{
			asked = ms_now();
			want_at = pos;
		}
	}
	// 16 bands of the last 1024 samples the core took: an FFT (Hann window),
	// each band the strongest of its bins, the bands' edges apart by the same
	// ratio from 40 Hz to 16 kHz; 0-32 for -54..0 dB
	const size_t N = 1024, H = sizeof(hist) / sizeof(hist[0]);
	static double re[1024], im[1024];
	for (size_t i = 0; i < N; i++)
	{
		double w = 0.5 - 0.5 * cos(2.0 * M_PI * i / (N - 1));
		re[i] = w * hist[(hist_at + H - N + i) % H] / 32768.0;
		im[i] = 0;
	}
	fft(re, im, N);
	auto bands = [&](int n, uint8_t *lv) {
		for (int b = 0; b < n; b++)
		{
			double lo = 40.0 * pow(400.0, (double)b / n), hi = 40.0 * pow(400.0, (double)(b + 1) / n);
			size_t k0 = (size_t)(lo * N / RATE), k1 = (size_t)(hi * N / RATE);
			if (k1 <= k0) k1 = k0 + 1;
			if (k1 > N / 2) k1 = N / 2;
			double best = 0;
			for (size_t k = k0; k < k1; k++)
			{
				double m = sqrt(re[k] * re[k] + im[k] * im[k]) * 4.0 / N;   // (Hann's gain 1/2, one side)
				if (m > best) best = m;
			}
			double db = best > 0 ? 20.0 * log10(best) : -100.0;
			int v = (int)((db + 54.0) * 32.0 / 54.0);
			lv[b] = (uint8_t)(v < 0 ? 0 : v > 32 ? 32 : v);
		}
	};
	bands(16, out->levels);
	bands(26, out->levels26);
	int kb = kbps_now;
	out->kbps = (uint16_t)(kb < 0 ? 0 : kb > 65535 ? 65535 : kb);
}

// Latin-1 for the viewer's font: UTF-8's two-byte letters (C2/C3), ASCII, else '?'
static void put_text(std::vector<uint8_t> &out, const std::string &s, size_t n)
{
	size_t k = 0;
	for (size_t i = 0; i < s.size() && k < n; i++, k++)
	{
		unsigned char c = (unsigned char)s[i];
		if (c < 0x80) out.push_back(c >= 0x20 && c != 0x7F ? c : ' ');
		else if ((c == 0xC2 || c == 0xC3) && i + 1 < s.size()) { out.push_back((uint8_t)(((c & 3) << 6) | (s[i + 1] & 0x3F))); i++; }
		else
		{
			out.push_back('?');
			while (i + 1 < s.size() && ((unsigned char)s[i + 1] & 0xC0) == 0x80) i++;
		}
	}
	for (; k < n; k++) out.push_back(' ');
}

std::vector<uint8_t> BsxRadio::rows_packet(int group, const Now &n)
{
	std::vector<uint8_t> d { 'N', 'P', 'R', 'W', (uint8_t)(n.serial & 0xFF), (uint8_t)(n.serial >> 8), 0, 0,
	                         (uint8_t)group, 0, 0, 0 };
	for (uint32_t v : { n.pos_ms / 1000, n.len_ms / 1000 })
	{
		uint32_t s = v > 65535 ? 65535 : v;
		d.push_back((uint8_t)s);
		d.push_back((uint8_t)(s >> 8));
	}
	const size_t lv = d.size();
	d.resize(lv + 4, 0);
	put_text(d, n.title, 28);
	const size_t at = d.size();
	d.resize(at + 16 * 21, 0);
	for (int i = 0; i < 16; i++) d[at + i * 21] = 255;
	std::lock_guard<std::mutex> g(song_m);
	if (!n.rows || n.file.empty()) return d;      // no rows for this song (or none playing)
	// a module played here: its rows as they were made; else the server's
	const std::vector<uint8_t> *src = nullptr;
	int rows_ch = 0;
	uint32_t rows_n = 0;
	for (const ModRows &mr : mods)
		if (!mr.file.empty() && mr.file == n.file) src = &mr.rows, rows_ch = mr.ch, rows_n = mr.n;
	if (!src)
	{
		if (rows_file != n.file) { d[6] = 1; return d; }
		src = &rows, rows_ch = this->rows_ch, rows_n = this->rows_n;
	}
	const std::vector<uint8_t> &rows = *src;
	if (rows.empty() || !rows_n) return d;        // asked, none came (or none made yet)
	d[6] = 2;
	d[7] = (uint8_t)rows_ch;
	const size_t per = 8 + 5 * (size_t)rows_ch;
	// the row playing: the last that starts at or before the position
	uint32_t lo = 0, hi = rows_n;
	while (lo < hi)
	{
		uint32_t mid = lo + (hi - lo) / 2;
		if (rd32(&rows[mid * per]) <= n.pos_ms) lo = mid + 1;
		else hi = mid;
	}
	if (!lo) return d;
	const uint32_t cur = lo - 1;
	d[9] = rows[cur * per + 4];
	d[10] = rows[cur * per + 5];
	d[11] = rows[cur * per + 6];
	for (int i = 0; i < 16; i++)
	{
		long long k = (long long)cur - 8 + i;
		if (k < 0 || k >= (long long)rows_n) continue;
		const uint8_t *row = &rows[(size_t)k * per];
		uint8_t *o = &d[at + i * 21];
		o[0] = row[6];
		for (int c = 0; c < 4 && group * 4 + c < rows_ch; c++) memcpy(o + 1 + c * 5, row + 8 + (group * 4 + c) * 5, 5);
	}
	// a channel's level: its last note in the 64 rows before (a cut, off or
	// fade: none), at its volume (none: 64), falling to nothing over 0.8 s
	for (int c = 0; c < 4 && group * 4 + c < rows_ch; c++)
	{
		for (long long k = cur; k >= 0 && k > (long long)cur - 64; k--)
		{
			const uint8_t *row = &rows[(size_t)k * per];
			const uint8_t *cell = row + 8 + (group * 4 + c) * 5;
			if (!cell[0]) continue;
			if (cell[0] > 120) break;
			uint32_t dt = n.pos_ms - rd32(row);
			int v = (cell[2] == 255 || cell[2] > 64 ? 64 : cell[2]) / 2;
			d[lv + c] = (uint8_t)(dt >= 800 ? 0 : v * (int)(800 - dt) / 800);
			break;
		}
	}
	return d;
}

std::vector<uint8_t> BsxRadio::packet(int station, const Now &n)
{
	std::vector<uint8_t> d { 'N', 'P', 'R', 'P', (uint8_t)station, (uint8_t)n.state,
	                         (uint8_t)(n.serial & 0xFF), (uint8_t)(n.serial >> 8) };
	for (uint32_t v : { n.pos_ms, n.len_ms })
		for (int i = 0; i < 4; i++) d.push_back((uint8_t)(v >> (8 * i)));
	d.push_back((n.rows ? 1 : 0) | 2);             // bit 1: the fields after byte 94
	d.push_back(0);
	d.insert(d.end(), n.levels, n.levels + 16);
	put_text(d, n.title, 28);
	put_text(d, n.artist, 28);
	for (uint32_t v : { n.pos_ms / 1000, n.len_ms / 1000 })
	{
		uint32_t s = v > 65535 ? 65535 : v;
		d.push_back((uint8_t)s);
		d.push_back((uint8_t)(s >> 8));
	}
	d.push_back((uint8_t)(n.kbps & 0xFF));
	d.push_back((uint8_t)(n.kbps >> 8));
	d.push_back((uint8_t)(n.len_ms ? (uint64_t)n.pos_ms * 256 / n.len_ms > 255 ? 255 : (uint64_t)n.pos_ms * 256 / n.len_ms : 0));
	d.push_back(0);
	d.insert(d.end(), n.levels26, n.levels26 + 26);
	return d;
}

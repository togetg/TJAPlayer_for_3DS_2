#include "replay.h"
#include "util.h"
#include <3ds.h>
#include <string.h>
#include <sys/stat.h>

#define REPLAY_MAGIC "TJAPRPL1"
#define REPLAY_MAX_SIZE (8 * 1024 * 1024)

// ---- 記録の形: 前のフレームからの時間(マイクロ秒)を、符号と「叩いたか」のビットを付けて 7 ビットずつ。叩いていれば、続けて数を 1 バイト(上 4 ビット = ドン)

void replay_put(std::string& frames, long long* last, long long us, int don, int katsu) {
	const long long d = us - *last;
	*last = us;
	const bool hit = don > 0 || katsu > 0;
	unsigned long long v = (((unsigned long long)(d < 0 ? -d : d) << 1 | (d < 0 ? 1 : 0)) << 1) | (hit ? 1 : 0);
	do {
		unsigned char b = v & 0x7F;
		v >>= 7;
		frames += (char)(v ? b | 0x80 : b);
	} while (v);
	if (hit) frames += (char)((don > 15 ? 15 : don) << 4 | (katsu > 15 ? 15 : katsu));
}

bool replay_get(const std::string& frames, size_t* pos, long long* last, int* don, int* katsu) {
	size_t p = *pos;
	unsigned long long v = 0;
	for (int sh = 0;; sh += 7) {
		if (p >= frames.size() || sh > 56) return false;
		const unsigned char b = (unsigned char)frames[p++];
		v |= (unsigned long long)(b & 0x7F) << sh;
		if (!(b & 0x80)) break;
	}
	*don = *katsu = 0;
	if (v & 1) {
		if (p >= frames.size()) return false;
		const unsigned char b = (unsigned char)frames[p++];
		*don = b >> 4;
		*katsu = b & 15;
	}
	v >>= 1;
	const long long d = (long long)(v >> 1);
	*last += (v & 1) ? -d : d;
	*pos = p;
	return true;
}

// ---- ファイル

static uint32_t fnv(const char* p, size_t n) {
	uint32_t h = 2166136261u;
	for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)p[i]) * 16777619u;
	return h;
}

static std::string song_id(const SongEntry& s) { return path_join(s.dir, s.file); }

static std::string replay_path(const SongEntry& s, int course) {
	const std::string id = song_id(s);
	char b[32];
	snprintf(b, sizeof(b), "%08lX.RP%d", (unsigned long)fnv(id.data(), id.size()), course);
	return std::string(REPLAY_DIR) + b;
}

struct Writer {
	std::string s;
	void u32v(uint32_t v) { for (int i = 0; i < 4; i++) s += (char)(v >> (8 * i)); }
	void f64(double d) { uint64_t v; memcpy(&v, &d, 8); u32v((uint32_t)v); u32v((uint32_t)(v >> 32)); }
	void str(const std::string& t) { u32v((uint32_t)t.size()); s += t; }
};
struct Reader {
	const std::string& s;
	size_t p;
	bool ok;
	uint32_t u32v() {
		if (s.size() - p < 4) { ok = false; return 0; }
		uint32_t v = 0;
		for (int i = 0; i < 4; i++) v |= (uint32_t)(unsigned char)s[p++] << (8 * i);
		return v;
	}
	double f64() { uint64_t v = u32v(); v |= (uint64_t)u32v() << 32; double d; memcpy(&d, &v, 8); return d; }
	std::string str() {
		const uint32_t n = u32v();
		if (!ok || s.size() - p < n) { ok = false; return std::string(); }
		std::string t = s.substr(p, n);
		p += n;
		return t;
	}
};

bool replay_exists(const SongEntry& song, int course) {
	struct stat st;
	return stat(replay_path(song, course).c_str(), &st) == 0 && st.st_size > 0;
}

bool replay_load(const SongEntry& song, int course, ReplayData& o) {
	replay_save_finish();
	std::string raw;
	const std::string path = replay_path(song, course);
	recover_file(path);
	if (!read_whole_file(path, raw, REPLAY_MAX_SIZE)) return false;
	const size_t ml = strlen(REPLAY_MAGIC);
	if (raw.size() < ml + 4 || raw.compare(0, ml, REPLAY_MAGIC) != 0) return false;
	Reader tail = { raw, raw.size() - 4, true };
	if (tail.u32v() != fnv(raw.data(), raw.size() - 4)) return false;	// 壊れている
	Reader r = { raw, ml, true };
	if (r.str() != song_id(song)) return false;		// 名前の値がたまたま同じになった別の曲
	o.speed = r.f64(); o.offset = r.f64(); o.random = r.f64();
	o.judge_perfect = r.f64(); o.judge_nice = r.f64(); o.judge_bad = r.f64(); o.judge_adj = r.f64(); o.song_speed = r.f64();
	o.special = r.u32v();
	o.player = (int)r.u32v();
	const uint32_t fl = r.u32v();
	o.swap = fl & 1; o.shinuchi = (fl >> 1) & 1; o.fix_scroll = (fl >> 2) & 1; o.compat = (fl >> 3) & 3;
	o.seed = r.u32v(); o.chart_sum = r.u32v(); o.score = (int)r.u32v();
	o.frames = r.str();
	return r.ok && !o.frames.empty();
}

struct ReplayJob { SongEntry song; int course; ReplayData d; };
static ReplayJob g_job;
static Thread g_thread = NULL;
static volatile bool g_done = true;

static void save_thread(void*) {
	const ReplayData& d = g_job.d;
	Writer w;
	w.s.reserve(d.frames.size() + 1024);
	w.s = REPLAY_MAGIC;
	w.str(song_id(g_job.song));
	w.f64(d.speed); w.f64(d.offset); w.f64(d.random);
	w.f64(d.judge_perfect); w.f64(d.judge_nice); w.f64(d.judge_bad); w.f64(d.judge_adj); w.f64(d.song_speed);
	w.u32v(d.special);
	w.u32v((uint32_t)d.player);
	w.u32v((d.swap ? 1 : 0) | (d.shinuchi ? 2 : 0) | (d.fix_scroll ? 4 : 0) | ((uint32_t)d.compat << 3));
	w.u32v(d.seed); w.u32v(d.chart_sum); w.u32v((uint32_t)d.score);
	w.str(d.frames);
	w.u32v(fnv(w.s.data(), w.s.size()));
	mkdir(TJA_ROOT_DIR "/replay", 0777);
	write_file_safe(replay_path(g_job.song, g_job.course), w.s);
	std::string().swap(g_job.d.frames);
	__sync_synchronize();
	g_done = true;
}

bool replay_save_busy() { return !g_done; }

void replay_save_finish() {
	if (g_thread == NULL) return;
	threadJoin(g_thread, U64_MAX);
	threadFree(g_thread);
	g_thread = NULL;
}

void replay_save_begin(const SongEntry& song, int course, ReplayData& data) {
	replay_save_finish();
	g_job.song = song;
	g_job.course = course;
	g_job.d = std::move(data);
	g_done = false;
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	g_thread = threadCreate(save_thread, NULL, 32 * 1024, prio + 1 < 0x3F ? prio + 1 : 0x3F, -2, false);
	if (g_thread == NULL) save_thread(NULL);
}

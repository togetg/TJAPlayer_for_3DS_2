#include "tja.h"
#include "util.h"
#include "option.h"
#include <algorithm>
#include <map>
#include <ctype.h>

#define MAX_NOTES_PER_CHART 60000
#define MAX_ITEMS_PER_MEASURE 32768	// 1小節の文字の上限(OpenTaiko の譜面には 1小節 20160 文字のものがある)

// "KEY:VALUE" 形式の行を分解する。KEY は英数字のみ
static bool split_header(const std::string& line, std::string& key, std::string& value) {

	size_t colon = line.find(':');
	if (colon == std::string::npos || colon == 0) return false;
	for (size_t i = 0; i < colon; i++) {
		if (!isalnum((unsigned char)line[i]) && line[i] != '_') return false;	// TITLEZH_TW のような _ 入りも
	}
	key = to_upper(line.substr(0, colon));
	value = line.substr(colon + 1);
	return true;
}

int tja_parse_course(const std::string& value) {

	std::string v = trim(value);
	if (v.size() == 1 && v[0] >= '0' && v[0] <= '4') return v[0] - '0';
	if (v == "6" || equals_ci(v, "Dan") || equals_ci(v, "EndlessDan")) return COURSE_DAN;
	if (v == "5" || equals_ci(v, "Tower")) return COURSE_TOWER;
	if (equals_ci(v, "Easy")) return COURSE_EASY;
	if (equals_ci(v, "Normal")) return COURSE_NORMAL;
	if (equals_ci(v, "Hard")) return COURSE_HARD;
	if (equals_ci(v, "Oni")) return COURSE_ONI;
	if (equals_ci(v, "Edit") || equals_ci(v, "Ura")) return COURSE_EDIT;
	return COURSE_ONI;	// 知らない名前・空はおに(OpenTaiko と同じ)
}

// COURSE:EndlessDan(合格条件を満たす間、全曲から選んだ曲を続けて遊ぶ)
static bool is_endless_course(const std::string& value) { return equals_ci(trim(strip_comment(value)), "EndlessDan"); }

// SIDE: 1 / Normal = 表、2 / Ex = 裏、ほかは両方
static uint8_t parse_side(const std::string& value) {
	const std::string v = trim(strip_comment(value));
	return v == "1" || equals_ci(v, "Normal") ? 1 : v == "2" || equals_ci(v, "Ex") ? 2 : 3;
}

static std::string strip_subtitle_prefix(const std::string& s) {

	if (s.size() >= 2 && (s.compare(0, 2, "--") == 0 || s.compare(0, 2, "++") == 0)) return s.substr(2);
	return s;
}

static std::string basename_no_ext(const std::string& file) {

	size_t dot = file.rfind('.');
	return dot == std::string::npos ? file : file.substr(0, dot);
}

std::string tja_title_key(bool fallback = false);
std::string tja_subtitle_key(bool fallback = false);

bool tja_scan(SongEntry& song) {

	song.maker.clear();
	for (int i = 0; i < COURSE_NUM; i++) song.designer[i].clear();
	int fmt = chart_format(song.file);
	if (fmt != FMT_TJA) {
		song.loc.clear();
		bool r = fmt_scan(song, fmt);
		song.title_base = song.title;
		song.subtitle_base = song.subtitle;
		song_localize(song);
		return r;
	}

	song.loc.clear();
	for (int i = 0; i < COURSE_NUM; i++) {
		song.level[i] = 0;
		song.level_icon[i] = 0;
		song.course[i] = false;
	}
	song.title = basename_no_ext(song.file);
	song.subtitle.clear();
	song.wave.clear();
	song.genre_name.clear();
	song.side = 3;
	song.endless = false;

	std::string raw;
	if (!read_whole_file(path_join(song.dir, song.file), raw, MAX_TJA_FILE_SIZE)) return false;

	// 選曲リスト用なので速度優先: ファイル全体は変換せず、必要なヘッダの値だけ UTF-8 にする
	// (Shift_JIS の2バイト目に '\n' '\r' ':' '#' は現れないので、バイト列のまま行を区切れる)
	const char* p = raw.data();
	const char* end = p + raw.size();
	bool utf8 = false;
	if (raw.size() >= 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
		utf8 = true;
		p += 3;
	}
	else utf8 = is_valid_utf8(p, raw.size());

	int course = COURSE_ONI, level = 0, level_icon = 0;
	int level_all = 0, level_icon_all = 0;	// COURSE: より前の LEVEL(LEVEL の無いコースに使う)
	bool in_chart = false, any = false, seen_course = false;

	while (p < end) {

		const char* nl = (const char*)memchr(p, '\n', end - p);
		const char* line_end = nl ? nl : end;
		const char* q = line_end;
		if (q > p && q[-1] == '\r') q--;
		const char* ls = p;
		p = nl ? nl + 1 : end;
		while (ls < q && (*ls == ' ' || *ls == '\t')) ls++;	// 行頭の空白は無視(TJAPlayer3 と同じ)
		size_t llen = q - ls;
		if (llen == 0) continue;
		if (in_chart && ls[0] != '#') continue;	// 譜面本体は読み飛ばす
		std::string line(ls, llen);

		if (line[0] == '#') {
			if (starts_with_ci(line, "#START")) {
				if (course >= 0) {
					song.course[course] = true;
					song.level[course] = level;
					song.level_icon[course] = (uint8_t)level_icon;
					any = true;
				}
				in_chart = true;
			}
			else if (starts_with_ci(line, "#END")) {
				in_chart = false;
			}
			continue;
		}
		if (in_chart) continue;

		std::string key, value;
		if (!split_header(line, key, value)) continue;
		// OpenTaiko の言語別の曲名(TITLEJA / SUBTITLEEN / TITLEZH_TW …)。全部の言語のものを覚えておく
		bool is_sub_loc = key.size() > 8 && key.compare(0, 8, "SUBTITLE") == 0;
		bool is_title_loc = !is_sub_loc && key.size() > 5 && key.compare(0, 5, "TITLE") == 0;
		if (key != "TITLE" && key != "SUBTITLE" && key != "WAVE" && key != "SIDE" && key != "COURSE" && key != "LEVEL" && key != "DEMOSTART" && key != "GENRE" &&
			key != "MAKER" && key.compare(0, 13, "NOTESDESIGNER") != 0 && !is_sub_loc && !is_title_loc) continue;
		if (!utf8) value = sjis_to_utf8(value.data(), value.size());
		if (is_title_loc) { std::string v = trim(value); if (!v.empty()) loc_add(song.loc, 'T', key.substr(5), v); continue; }
		if (is_sub_loc) { loc_add(song.loc, 'S', key.substr(8), trim(value)); continue; }	// "--" / "++" は付けたまま(song_localize で取る)

		if (key == "TITLE") song.title = trim(value);	// 空なら曲名も空(OpenTaiko と同じ。TITLE の行が無い時だけファイル名)
		else if (key == "SUBTITLE") { song.subtitle = strip_subtitle_prefix(trim(value)); song.sub_hide = trim(value).compare(0, 2, "--") == 0; }
		else if (key == "WAVE") song.wave = trim(strip_comment(value));
		else if (key == "COURSE") {
			int c = tja_parse_course(strip_comment(value));
			// LEVEL は前のコースから引き継がない(同じコースを続けて書いた時は、書いてあった値のまま)
			if (!seen_course || c != course) {
				level = level_all;
				level_icon = level_icon_all;
				if (c >= 0 && song.course[c]) { level = song.level[c]; level_icon = song.level_icon[c]; }
			}
			course = c;
			seen_course = true;
			if (is_endless_course(value)) song.endless = true;
		}
		else if (key == "SIDE") song.side = parse_side(value);
		else if (key == "LEVEL") {
			level = (int)parse_double(strip_comment(value), 0);
			if (level < 0) level = 0;
			level_icon = tja_level_icon(strip_comment(value));
			if (!seen_course) { level_all = level; level_icon_all = level_icon; }
		}
		else if (key == "GENRE") song.genre_name = trim(strip_comment(value));
		else if (key == "MAKER") song.maker = trim(strip_comment(value));
		else if (key.compare(0, 13, "NOTESDESIGNER") == 0) {
			// COURSE: の後に書いたものは、番号に関係なくそのコースの作者(OpenTaiko と同じ)
			int c = seen_course ? course : key.size() == 14 && key[13] >= '0' && key[13] <= '4' ? key[13] - '0' : -1;
			if (c >= 0 && c < COURSE_NUM) song.designer[c] = trim(strip_comment(value));
		}
		else if (key == "DEMOSTART") { double v = parse_double(strip_comment(value), 0); song.demostart = v > 0 && v < 3600 ? v : 0; }
	}
	song.title_base = song.title;
	song.subtitle_base = song.subtitle;
	song_localize(song);
	return any;
}

int tja_level_icon(const std::string& value) {
	std::string v = trim(value);
	size_t dot = v.find('.');
	if (dot == std::string::npos || dot + 1 >= v.size() || !isdigit((unsigned char)v[dot + 1])) return 0;	// 小数が書いていない
	if (v.find_first_of("eE") != std::string::npos) return 0;
	double d = parse_double(v, 0);
	if (d < 0) return 0;
	return (d - floor(d)) >= 0.5 ? 2 : 1;
}

int tja_level_icon(double value) {
	if (value < 0 || value == floor(value)) return 0;
	return (value - floor(value)) >= 0.5 ? 2 : 1;
}

void loc_add(std::string& loc, char kind, const std::string& code, const std::string& value) {
	std::string v = value;
	for (size_t i = 0; i < v.size(); i++) if (v[i] == '\x1e' || v[i] == '\x1f' || v[i] == '\t' || v[i] == '\n' || v[i] == '\r') v[i] = ' ';
	loc += kind;
	for (size_t i = 0; i < code.size(); i++) loc += (char)toupper((unsigned char)code[i]);
	loc += '\x1f';
	loc += v;
	loc += '\x1e';
}

// kind + code の値を探す(同じものが何度もあれば最後のもの。TJA で後の行が勝つのと同じ)
static bool loc_find(const std::string& loc, char kind, const std::string& code, std::string& out) {
	if (code.empty()) return false;
	std::string head = std::string(1, kind) + code + '\x1f';
	bool found = false;
	size_t p = 0;
	while (p < loc.size()) {
		size_t e = loc.find('\x1e', p);
		if (e == std::string::npos) e = loc.size();
		if (e - p >= head.size() && loc.compare(p, head.size(), head) == 0) { out = loc.substr(p + head.size(), e - p - head.size()); found = true; }
		p = e + 1;
	}
	return found;
}

static std::string upper_code(const char* c) {
	std::string r;
	if (c) for (; *c; c++) r += (char)toupper((unsigned char)*c);
	return r;
}

std::string loc_pick(const std::string& loc, char kind, const std::string& base, bool empty_ok) {
	if (loc.empty()) return base;
	std::string v;
	if (loc_find(loc, kind, upper_code(lang_code()), v) && (empty_ok || !v.empty())) return v;
	if (loc_find(loc, kind, upper_code(lang_code_fallback()), v) && (empty_ok || !v.empty())) return v;
	return base;
}

void song_localize(SongEntry& s) {
	s.title = loc_pick(s.loc, 'T', s.title_base, false);
	// 演奏画面(tja_load_text)と同じ: 言語別 → 代わりの言語 → SUBTITLE:。どれかの "--" で隠す
	std::string sub = loc_pick(s.loc, 'S', s.subtitle_base, true);
	s.sub_hide_cur = s.sub_hide || (sub.size() >= 2 && sub.compare(0, 2, "--") == 0);
	s.subtitle = strip_subtitle_prefix(sub);
}

// OpenTaiko の言語別の曲名(TITLEJA / TITLEEN / TITLEZH_TW …)。設定の言語に合うもの。
// fallback: 設定の言語のものが無い時に次に探すもの(繁体字 → TITLEZH)。無ければ空
std::string tja_title_key(bool fallback) { return lang_key("TITLE", fallback); }
std::string tja_subtitle_key(bool fallback) { return lang_key("SUBTITLE", fallback); }

// ---------------------------------------------------------------- 譜面の解析

// SCOREINIT / SCOREDIFF の値。OpenTaiko・TJAPlayer3 と同じく、全体が整数(-32768〜32767)の時だけ使い、
// それ以外("1000d" など)と空の値は無視する(前の値のまま。何も無ければ -1 = 自動で計算)
static void parse_score_value(const std::string& s, int& out) {
	std::string t = trim(s);
	if (t.empty()) return;
	char* end = NULL;
	long v = strtol(t.c_str(), &end, 10);
	if (end == t.c_str() || *end != '\0' || v < -32768 || v > 32767) return;
	out = (int)v;
}

static bool parse_exam(const std::string& v0, DanExam& e);

namespace {

struct ParseState {
	double time;
	double bpm_time;			// 直前の #BPMCHANGE か、それのあった小節の終わりの時刻(次郎の方式で時刻を切り捨てる基準)
	double last_time, last_beat, last_beat_i, last_pure;	// 1つ前の文字の時刻と拍
	size_t stop_tempo;			// 最後に #DELAY で止めた所(chart.tempo の番号)と、止まり終わる時刻
	double stop_end;
	bool bpm_changed;			// この小節に #BPMCHANGE があった
	// 次郎2: #DELAY で止まり始める時刻を決めるための物
	double measure_start, measure_reach;	// 今の小節の始まりと、そこまでに進んだいちばん先の時刻
	double last_start, last_reach;			// 1つ前の文字・命令があった小節の、同じ物
	double reach;							// 進んだいちばん先の時刻(時間が巻き戻っても減らない)
	bool in_head, first_char, last_first;	// 小節の頭の命令の所か / 小節の最初の文字か / 1つ前の物が、長さのある小節の最初の物か
	double hold;				// #DELAY で止めてから時間を戻した時の、戻す前の時刻。ここまでは画面が止まったまま
	double beat;				// 譜面の先頭からの位置(16分音符 = 1。DELAY も含む。#HISPEED の分だけ速く・遅く進む)
	double beat_i;				// その虚数部
	double pure_beat;			// #HISPEED を含めない拍
	double bpm;
	double scroll;
	double scroll_y;			// #SCROLL の虚数部
	double measure;
	bool barline;
	int dir;					// #DIRECTION
	double appear, move;		// #SUDDEN
	double hs_re, hs_im;		// OpenTaiko #HISPEED(複素数。HBSCROLL/BMSCROLL では拍の進む速さ、NMSCROLL では SCROLL に掛ける)
	bool doron;					// OpenTaiko #ENABLEDORON
	bool gogo;					// #GOGOSTART 〜 #GOGOEND の中
	bool dummy;					// #DUMMYSTART 〜 #DUMMYEND の中
	bool jumped;				// #DELAY で、今の BPM の始まりより前へ戻した
	bool last_jumped;			// 1つ前の文字が、その戻した所にある
	double last_measure_start;	// 直前に始まった小節の開始時刻
	bool has_measure;
	int smode;					// 今のスクロールの方式(SCROLL_MODE)
};

// "1.5", "1+2i", "-0.5-1.2i", "2i", "i" を実部と虚数部に分ける。読めなければ false
static bool parse_complex(const std::string& s0, double& re, double& im) {

	std::string s = trim(s0);
	re = im = 0;
	if (s.empty()) return false;
	size_t ip = s.find_first_of("iI");
	if (ip == std::string::npos) {
		char* end = NULL;
		re = strtod(s.c_str(), &end);
		return end != s.c_str() && isfinite(re);
	}
	std::string body;
	for (size_t i = 0; i < ip; i++) if (s[i] != ' ' && s[i] != '\t') body += s[i];
	// 虚数部の始まり: 先頭以外で、指数の e の直後でない最後の + / -
	size_t split = std::string::npos;
	for (size_t i = body.size(); i-- > 1;) {
		if ((body[i] == '+' || body[i] == '-') && body[i - 1] != 'e' && body[i - 1] != 'E') { split = i; break; }
	}
	std::string rs = split == std::string::npos ? std::string() : body.substr(0, split);
	std::string is = split == std::string::npos ? body : body.substr(split);
	if (is.empty() || is == "+") im = 1;
	else if (is == "-") im = -1;
	else {
		char* end = NULL;
		im = strtod(is.c_str(), &end);
		if (end == is.c_str() || !isfinite(im)) return false;
	}
	if (!rs.empty()) {
		char* end = NULL;
		re = strtod(rs.c_str(), &end);
		if (end == rs.c_str() || !isfinite(re)) return false;
	}
	return true;
}

// ',' で分ける。"\," は区切りではなく ',' そのもの(TJAPlayer3 の #NEXTSONG と同じ)
static std::vector<std::string> split_escaped(const std::string& s) {
	std::vector<std::string> r;
	std::string cur;
	for (size_t i = 0; i < s.size(); i++) {
		if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == ',') { cur += ','; i++; }
		else if (s[i] == ',') { r.push_back(cur); cur.clear(); }
		else cur += s[i];
	}
	r.push_back(cur);
	return r;
}

// TJAPlayer3 の座標(1280x720)を 3DS の上画面に直す倍率(判定枠から画面右端までの長さの比)
#define TJAP3_PX_SCALE ((TOP_WIDTH - NOTES_JUDGE_X) / (1280.0 - 413.0))

struct Item {
	char note;			// 0 のときはコマンド
	std::string cmd;
};

class ChartParser {
public:
	ChartParser(Chart& c, const ChartOption& o, const std::vector<int> balloons[4], const int balloon_def[4])
		: chart(c), opt(o) {
		for (int i = 0; i < 4; i++) balloon[i] = balloons[i];
		for (int i = 0; i < 4; i++) balloon_idx[i] = 0;
		// どの風船の並びを使うか(OpenTaiko と同じ)。#START のすぐ前に書いたものがあれば、離れた所のものは無いとみなす
		//   分岐ごとの BALLOONEXP / MAS / NOR が無い、または BALLOON と BALLOONNOR の両方がある → BALLOON を出てきた順に
		//   BALLOON と BALLOONEXP / MAS → 普通は BALLOON、玄人・達人はそれぞれの並び
		//   BALLOON が無い → 分岐ごとの並び(分岐していない所は BALLOONNOR)
		int mx = 0;
		bool def[4];
		for (int i = 0; i < 4; i++) mx = std::max(mx, balloon_def[i]);
		for (int i = 0; i < 4; i++) def[i] = balloon_def[i] > 0 && balloon_def[i] == mx;
		balloon_common = (!def[BRANCH_N] && !def[BRANCH_E] && !def[BRANCH_M]) || (def[BRANCH_N] && def[0]);
		if (!balloon_common && def[0]) balloon[BRANCH_N] = balloon[0];
		st.time = st.bpm_time = 0;
		st.stop_tempo = 0; st.stop_end = st.hold = -1e18; st.bpm_changed = st.jumped = st.last_jumped = false;
		st.measure_start = st.measure_reach = st.last_start = st.last_reach = st.reach = 0; st.in_head = true; st.first_char = false; st.last_first = false;
		st.last_time = st.last_beat = st.last_beat_i = st.last_pure = 0;
		st.beat = st.beat_i = st.pure_beat = 0;
		st.bpm = c.bpm > 0 ? c.bpm : 120.0;
		st.scroll = opt.fix_scroll ? 1.0 : c.headscroll;
		st.scroll_y = 0; scrolls.clear();
		st.measure = 1.0;
		st.barline = true;
		st.dir = 0;
		st.appear = st.move = 0;
		st.hs_re = 1; st.hs_im = 0;
		st.doron = false;
		st.gogo = false;
		st.dummy = false;
		st.smode = c.scroll_mode;	// 譜面の前に書いた #HBSCROLL など
		senote_fix = -1;
		seg = 0;
		for (int i = 0; i < 4; i++) roll[i] = -1;
		st.last_measure_start = 0;
		st.has_measure = false;
		last_roll_end = sec_last_measure = -1e18;
		branch = BRANCH_COMMON;
		delays.clear(); delay_lag = 0; delay_last = false;
		in_branch_section = false;
		branch_parsed = false;
		finished = false;
		chart.has_branch = false;
		add_tempo(true);
	}

	// 1行を処理する。#END に達したら true
	bool line(const std::string& raw_line) {

		if (finished) return true;
		std::string t = trim(strip_comment(raw_line));
		if (t.empty()) return false;

		if (t[0] == '#') {
			std::string upper = to_upper(t);
			if (upper.compare(0, 4, "#END") == 0) {	// "#ENDq9999" のような書き損じも終了とみなす
				if (!items.empty()) flush_measure();
				chart.end_time = st.time;
				finish();
				return true;
			}
			if (items.size() < MAX_ITEMS_PER_MEASURE) {
				Item it;
				it.note = 0;
				it.cmd = t;
				items.push_back(it);
			}
			return false;
		}

		std::string key, value;
		// 数字で始まる行は譜面。それ以外で ':' のある行は譜面ではない(OpenTaiko と同じ)
		if (!isdigit((unsigned char)t[0]) && t.find(':') != std::string::npos) {
			if (!split_header(t, key, value)) return false;
			// OpenTaiko: 段位道場の #NEXTSONG の後の EXAMn は、その曲だけの条件
			// 命令と同じ順に処理するため、命令として並べる(#NEXTSONG は小節を処理する時に効く)
			if (key.size() == 5 && key.compare(0, 4, "EXAM") == 0 && key[4] >= '1' && key[4] <= '9' && items.size() < MAX_ITEMS_PER_MEASURE) {
				Item it;
				it.note = 0;
				it.cmd = "#__OTEXAM " + value;
				items.push_back(it);
			}
			return false;	// ほかの譜面中のヘッダ行は無視
		}

		for (size_t i = 0; i < t.size(); i++) {
			char c = t[i];
			if (c == ',') {
				flush_measure();
			}
			else if (isalnum((unsigned char)c)) {	// 音符に無い英字も 1 文字分の空白として数える(OpenTaiko と同じ)
				if (items.size() < MAX_ITEMS_PER_MEASURE) {
					Item it;
					it.note = c;
					items.push_back(it);
				}
			}
		}
		return false;
	}

	void finish() {

		if (finished) return;
		finished = true;
		chart.tempo[cur_tempo].fwd = 1e18;	// 譜面が終わった後もそのまま進む
		for (int i = 0; i < 4; i++) {	// 閉じられていない連打
			if (roll[i] >= 0) {
				Note& r = chart.notes[roll[i]];
				r.end_time = std::max(st.time, r.time + 0.1);
				if (st.time >= r.time + 0.1) { r.end_beat = st.beat; r.end_beat_i = (float)st.beat_i; }
				else { r.end_beat = r.beat + 0.1 * r.bpm / 15.0 * r.hs_re; r.end_beat_i = (float)(r.beat_i + 0.1 * r.bpm / 15.0 * r.hs_im); }
			}
			roll[i] = -1;
		}
		if (chart.compat == 0) return;
		if (jiro2 && !drift_refs.empty()) build_jiro2();
		else { calc_drift(); limit_bars(); }
	}

	bool jiro2 = false;		// 次郎2 の方式で拍を決める(#HISPEED・段位道場・分岐の中で BPM などが変わる譜面では使わない)

private:
	// 次郎は BPM が変わるごとに、流れた距離をドット単位に切り捨てて足していく。4 拍の距離は 420 × SCROLL ドットで、これも整数に切り捨てる
	// (0.1 より小さい SCROLL は、切り捨てると割合が大きく変わるのでそのまま使う)。
	// SCROLL がとても小さい音符では 1 ドットが何小節分にもなり、BPM を何百回も変える譜面では見た目が大きく変わるので、同じだけずらす
	void calc_drift() {
		auto width = [](float scroll) {
			const double px = 420.0 * scroll;
			return (fabs(scroll) < 0.1f ? px : trunc(px + (px < 0 ? -1e-3 : 1e-3))) / 16.0;
		};	// 16分音符 1 つ分のドット数
		auto fit = [&](float& bms, float scroll) { bms = (float)(bms * (width(scroll) / (420.0 / 16.0 * scroll))); };
		std::vector<TempoPoint>& tp = chart.tempo;
		for (size_t i = tp.size(), nx = tp.size(); i-- > 0; ) {
			if (nx < tp.size()) { tp[i].next_time = tp[nx].time; tp[i].next_def = tp[nx].def; }
			if (tp[i].bpmchange) nx = i;
		}
		// 次郎では、音符の拍と BPM は書いた所ではなく、その時刻に使われている(いちばん後に書かれた)BPM の所から決まる。
		// 時間が巻き戻る所だけで変わる
		auto active = [&](size_t own, double t, int br) {
			size_t best = own;
			for (size_t i = tp.size(); i-- > own + 1; ) {
				const TempoPoint& p = tp[i];
				if (p.stop || (p.branch != BRANCH_COMMON && p.branch != br)) continue;
				const double E = 1e-7;
				if (p.back > E ? (t > p.time - p.back + E && t < p.time + E) : (t > p.time - E && t < p.time + p.fwd - E)) { best = i; break; }
			}
			return best;
		};
		auto beat_of = [&](size_t i, double t) { return tp[i].beat + (t - tp[i].time) * tp[i].bpm / 15.0 * tp[i].hs_re; };
		auto speed_of = [&](size_t i, float scroll) { return (float)(NOTES_AREA * tp[i].bpm * scroll * opt.speed / 240.0); };
		std::vector<float> scrolls;
		if (chart.compat == 2) {	// 次郎2: BPM の選び方だけ同じで、端数は切り捨てない
			for (const DriftRef& r : drift_refs) {
				if (r.tempo == (size_t)-1) continue;
				if (r.bar >= 0) { BarLine& b = chart.bars[r.bar]; const size_t k = active(r.tempo, b.time, b.branch); if (k != r.tempo) b.beat = beat_of(k, b.time); continue; }
				Note& n = chart.notes[r.note];
				const size_t k = active(r.tempo, r.end ? n.end_time : n.time, n.branch);
				if (k == r.tempo) continue;
				if (r.end) { n.end_beat = beat_of(k, n.end_time); continue; }
				n.beat = beat_of(k, n.time); n.bpm = (float)tp[k].bpm;
				if (!note_is_roll(n.type)) n.end_beat = n.beat;
			}
			drift_refs.clear();
			return;
		}
		for (DriftRef& r : drift_refs) {
			if (r.scroll == 0) continue;
			size_t g = std::find(scrolls.begin(), scrolls.end(), r.scroll) - scrolls.begin();
			if (g == scrolls.size()) {
				if (g >= 256 || (g + 1) * chart.tempo.size() > 500000) continue;
				scrolls.push_back(r.scroll);
				std::vector<float> d(chart.tempo.size());
				double sum = 0, last = chart.tempo[0].beat;
				const double w = width(r.scroll);
				for (size_t i = 0; i < chart.tempo.size(); i++) {
					const TempoPoint& p = chart.tempo[i];
					if (p.bpmchange) {
						const double px = (p.beat - last) * w;
						if (w != 0) sum -= (px - trunc(px + (px < 0 ? -1e-6 : 1e-6))) / w;
						last = p.beat;
					}
					d[i] = (float)sum;
				}
				chart.drift.push_back(d);
			}
			if (r.bar >= 0) { BarLine& b = chart.bars[r.bar]; b.drift = (uint16_t)(g + 1); fit(b.bms_speed, r.scroll);
				const size_t k = active(r.tempo, b.time, b.branch);
				if (k != r.tempo) { b.beat = beat_of(k, b.time); b.speed = speed_of(k, r.scroll); }
				b.tempo = (uint32_t)k; b.beat += chart.drift[g][k]; continue; }
			Note& n = chart.notes[r.note];
			if (r.end) {
				if (n.has_end) fit(n.end_bms, r.scroll);
				if (r.tempo == (size_t)-1) { n.end_drift = n.drift; n.end_beat = n.beat; n.end_tempo = n.tempo; n.end_speed = n.speed; }
				else {
					const size_t k = active(r.tempo, n.end_time, n.branch);
					n.end_drift = (uint16_t)(g + 1); n.end_tempo = (uint32_t)k;
					if (k != r.tempo) { n.end_beat = beat_of(k, n.end_time); n.end_speed = speed_of(k, r.scroll); }
					n.end_beat += chart.drift[g][k];
				}
			}
			else {
				const size_t k = active(r.tempo, n.time, n.branch);
				fit(n.bms_speed, r.scroll);
				n.drift = n.end_drift = (uint16_t)(g + 1); n.tempo = n.end_tempo = (uint32_t)k;
				if (k != r.tempo) { n.beat = beat_of(k, n.time); n.speed = speed_of(k, r.scroll); n.bpm = (float)tp[k].bpm; }
				n.beat += chart.drift[g][k];
				if (!note_is_roll(n.type)) n.end_beat = n.beat;
			}
		}
		drift_refs.clear();
	}

	// 次郎2 の方式。
	// ・BPM の表は書いた順に並び、それまでの BPM の変わり目より前の時刻に書いた物は、その変わり目の時刻から効く
	// ・#DELAY は、音符の拍を変えずに時刻だけをずらす。その #DELAY より後に書いた物から見た今の拍が、その分だけずれる(＋は決まった間かけて止まり、－は一度に進む)。
	//   ずれる量は「秒 × 効き始める時刻の BPM(後に書いた物も含む)」。重なった物は足し合わせるので、流れが逆向きになることもある
	struct BasePoint { double time, beat, bpm, written; };	// written: 書いた所の時刻(time より前のことがある)
	struct Shift { double start, end, value, amount; size_t bpm; double written; };	// value: #DELAY の秒 / amount: ずれる拍 / bpm: base の番号(最後に、効き始める所の番号に直す) / written: 1 つ前に書いた物の時刻
	std::vector<BasePoint> base;
	std::vector<Shift> shifts;
	double shift_beat = 0;	// st.beat から引いてある(その場の BPM で計算した)ずれ

	size_t base_at(double t) const {
		size_t k = std::upper_bound(base.begin(), base.end(), t + 1e-7, [](double v, const BasePoint& p) { return v < p.time; }) - base.begin();
		return k > 0 ? k - 1 : 0;
	}
	void jiro2_bpm(double v) {
		if (base.empty()) base.push_back({ 0, 0, chart.tempo[0].bpm, 0 });
		const BasePoint p = base.back();
		const double t = std::max(p.time, st.time), b = p.beat + (t - p.time) * p.bpm / 15.0;
		if (st.time < p.time) st.beat += (b + (st.time - t) * v / 15.0) - (p.beat + (st.time - p.time) * p.bpm / 15.0);
		base.push_back({ t, b, v, st.time });
		st.last_first = st.in_head && st.measure != 0;
		st.last_start = st.in_head ? st.time : st.measure_start;
		st.last_reach = st.in_head ? st.reach : st.measure_reach;
	}
	void jiro2_delay(double v) {
		Shift s;
		if (v > 0 && !(st.in_head && st.last_first)) {
			s.start = (st.last_time - st.last_start) + std::max(st.last_start, st.last_reach);
			s.end = s.start + v;
		}
		else s.start = s.end = st.last_time + v;
		s.value = v; s.amount = 0; s.written = st.last_time;
		s.bpm = base.empty() ? 0 : base.size() - 1;
		shift_beat += v * st.bpm / 15.0;
		shifts.push_back(s);
		st.reach = std::max(st.reach, st.time) + std::min(v, 0.0);	// －の #DELAY で戻した分は、いちばん先の時刻も戻る(負の BPM では戻らない)
		st.last_start = st.in_head ? st.time : st.measure_start;
		st.last_reach = st.in_head ? st.reach : st.measure_reach;
		st.last_first = false;
		if (v < 0 || st.smode == SCROLL_NORMAL) st.pure_beat += v * st.bpm / 15.0;
		mark_last();
		st.time += v;
		cover();
	}

	// 書き終わった後に、ずれる量を決めて、音符の拍と流れの基準(chart.tempo)を作り直す
	void build_jiro2() {
		if (base.empty()) base.push_back({ 0, 0, chart.tempo[0].bpm, 0 });
		// 負の BPM で時間を戻した後の物は、その前の BPM の変わり目に着くまで、戻った分だけ後ろの時刻になる
		for (const DriftRef& r : drift_refs) {
			const BasePoint& w = base[r.base];
			const double back = w.time - w.written;
			double& t = r.bar >= 0 ? chart.bars[r.bar].time : r.end ? chart.notes[r.note].end_time : chart.notes[r.note].time;
			if (back < 1e-6 || t < w.written - 1e-6 || t > w.time - 1e-6) continue;
			const double beats = back * w.bpm / 15.0;
			t += back;
			if (r.bar >= 0) chart.bars[r.bar].beat += beats;
			else if (r.end) chart.notes[r.note].end_beat += beats;
			else {
				Note& n = chart.notes[r.note];
				n.beat += beats;
				if (!note_is_roll(n.type)) n.end_time = n.time;
			}
		}
		std::vector<double> sum(shifts.size() + 1, 0.0);
		for (size_t i = 0; i < shifts.size(); i++) {
			Shift& x = shifts[i];
			x.bpm = base_at(std::max(0.0, x.start < x.end ? x.start : x.start - x.value));	// 効き始める所の BPM(書いた所より前の区間や、後に書いた物のこともある)
			x.amount = x.value * base[x.bpm].bpm / 15.0;
			sum[i + 1] = sum[i] + shifts[i].amount;
		}
		// 判定枠を過ぎた連打は、書いた順で 11 個先までが全部過ぎると消える(始まりと終わりは別に数える)
		// 分岐のある譜面では、分岐ごとに数える(どの分岐にも出る物は、長く残る方)
		const std::vector<int> routes = chart.has_branch ? std::vector<int>{ BRANCH_N, BRANCH_E, BRANCH_M } : std::vector<int>{ BRANCH_COMMON };
		for (int route : routes) {
			std::vector<std::pair<int, bool>> order;
			std::vector<double> latest;
			for (const DriftRef& r : drift_refs) {
				if (r.bar >= 0 || (chart.notes[r.note].branch != BRANCH_COMMON && chart.notes[r.note].branch != route)) continue;
				const double at = r.end ? chart.notes[r.note].end_time : chart.notes[r.note].time;
				order.push_back({ r.note, r.end });
				latest.push_back(latest.empty() ? at : std::max(latest.back(), at));
			}
			for (size_t i = 0; i + 11 < order.size(); i++) {
				Note& n = chart.notes[order[i].first];
				float& g = order[i].second ? n.end_gone : n.gone;
				g = std::max(g, (float)std::max(latest[i + 11] - n.time, 0.001));
			}
		}

		// 音符が感じる #DELAY: 書いた時刻が音符より前の物すべて(音符より後の行に書いた物も含む)。1/1000 秒以内の差は同時とみなす
		std::vector<double> ahead(shifts.size() + 1, 1e18);	// それより後に書いた #DELAY の、いちばん早い時刻
		for (size_t i = shifts.size(); i-- > 0;) ahead[i] = std::min(ahead[i + 1], shifts[i].written);
		std::map<FeltSet, uint16_t> sets;
		auto feel = [&](double time, double* beats) -> uint16_t {
			const double lim = time - 0.001;
			FeltSet f;
			size_t i = 0;
			while (i < shifts.size() && shifts[i].written < lim) i++;
			f.head = (uint32_t)i;
			*beats = sum[i];
			while (i < shifts.size() && ahead[i] < lim) {
				while (shifts[i].written >= lim) i++;
				const size_t from = i;
				while (i < shifts.size() && shifts[i].written < lim) i++;
				f.runs.push_back({ (uint32_t)from, (uint32_t)i });
				*beats += sum[i] - sum[from];
			}
			if (f.runs.empty()) return (uint16_t)std::min<size_t>(f.head + 1, 0xFFFF);
			const auto it = sets.find(f);
			if (it != sets.end()) return it->second;
			const uint16_t k = (uint16_t)std::min<size_t>(shifts.size() + 2 + chart.felt.size(), 0xFFFF);
			chart.felt.push_back(f);
			sets[f] = k;
			return k;
		};
		// 負の BPM で巻き戻す譜面では、書いた順にそこまでの物だけが効く
		const bool rewound = std::any_of(base.begin(), base.end(), [](const BasePoint& b) { return b.written < b.time - 1e-6; });
		std::map<int, double> moved;	// 前の BPM の区間へ戻った連打の、拍の直し
		for (const DriftRef& r : drift_refs) {	// 音符の拍は、書いた順にそこまでの #DELAY の分を引く(st.beat はその場の BPM で引いてある)
			double d = r.shift_beat - sum[r.shifts];
			size_t felt = r.shifts;
			const double time = r.bar >= 0 ? chart.bars[r.bar].time : chart.notes[r.note].time;
			const size_t at = std::min(base_at(time), r.base);
			const bool back = at < r.base;	// #DELAY で、書いた所の #BPMCHANGE より前まで戻った物。その #BPMCHANGE の後の #DELAY は効かない
			if (back && !r.end) {
				while (felt > 0 && shifts[felt - 1].bpm > at) felt--;
				d = base[at].beat + (time - base[at].time) * base[at].bpm / 15.0 - sum[felt] - (r.bar >= 0 ? chart.bars[r.bar].beat : chart.notes[r.note].beat);
			}
			uint16_t k = shifts.empty() ? 0 : (uint16_t)std::min<size_t>(felt + 1, 0xFFFF);
			if (!back && !rewound && !shifts.empty()) {	// #DELAY は、書いた時刻より後の物にだけ効く(連打の始まりと終わりは、それぞれの時刻で決まる)
				double beats;
				k = feel(r.end ? chart.notes[r.note].end_time : time, &beats);
				d = r.shift_beat - beats;
			}
			if (r.bar >= 0) { chart.bars[r.bar].beat += d; chart.bars[r.bar].drift = k; continue; }
			Note& n = chart.notes[r.note];
			if (!r.end) {
				if (back || k != r.shifts + 1) moved[r.note] = d - (r.shift_beat - sum[r.shifts]);
				n.beat += d; n.drift = n.end_drift = k;
				if (!note_is_roll(n.type)) n.end_beat = n.beat;
			}
			else if (r.tempo == (size_t)-1) { n.end_beat = n.beat; n.end_drift = n.drift; }
			else {
				const auto m = back ? moved.find(r.note) : moved.end();
				if (m != moved.end()) { n.end_beat += d + m->second; n.end_drift = n.drift; }	// 連打の長さは変えない
				else { n.end_beat += d; n.end_drift = k; }
			}
		}
		drift_refs.clear();
		// 次郎2 は 1/1000 秒ごとに進み、止まり始めるのはその次から。とても速い BPM では、この差で音符が判定枠から離れて見える(文字を描く譜面が使う)
		for (const Shift& x : shifts) {
			const double lag = x.start < x.end ? 0.001 : 0;
			chart.shifts.push_back({ x.start + lag, x.end + lag, x.amount, (uint32_t)x.bpm, x.value });
		}

		// 流れの基準は #BPMCHANGE だけで作り直す
		const TempoPoint first = chart.tempo[0];
		std::vector<TempoPoint> out;
		for (const BasePoint& b : base) {
			TempoPoint p = first;
			p.time = b.time; p.beat = p.pure_beat = b.beat; p.bpm = b.bpm;
			p.back = p.fwd = 0;
			p.bpmchange = true;
			p.def = (uint32_t)out.size();
			out.push_back(p);
		}
		chart.tempo.swap(out);
		cur_tempo = chart.tempo.size() - 1;
		chart.jiro2 = true;

		// 次郎2 が用意しておく音符は、連打の終わりも数えて 99 個まで。先の音符は、前の音符が判定枠に着いて空きができるまで出てこない
		const size_t SLOTS = 99;
		std::vector<float> first_seen(chart.notes.size(), -1.0f);
		for (int route : routes) {
			std::vector<double> slot;
			double from = -1e18;
			for (size_t i = 0; i < chart.notes.size(); i++) {
				const Note& n = chart.notes[i];
				if (n.branch != BRANCH_COMMON && n.branch != route) continue;
				for (int e = 0; e < (note_is_roll(n.type) ? 2 : 1); e++) {
					if (slot.size() >= SLOTS) {
						const size_t k = std::min_element(slot.begin(), slot.end()) - slot.begin();
						from = std::max(from, slot[k]);
						slot.erase(slot.begin() + k);
					}
					slot.push_back(e ? n.end_time : n.time);
					if (e == 0) first_seen[i] = from > -1e17 ? std::max(first_seen[i], (float)(n.time - from)) : 1e9f;
				}
			}
		}
		for (size_t i = 0; i < chart.notes.size(); i++) if (first_seen[i] < 1e8f && chart.notes[i].appear == 0) chart.notes[i].appear = first_seen[i];
		// 小節線は 14 本先まで。判定枠を過ぎた物は、後の 6 本が過ぎるまで残る
		std::vector<BarLine>& bars = chart.bars;
		for (size_t i = 0; i < bars.size(); i++) {
			if (i >= 14) bars[i].from = bars[i - 14].time;
			bars[i].until = bars[i].time + 6.0;
			if (i + 6 < bars.size()) bars[i].until = std::max(bars[i].time, std::min(bars[i].until, bars[i + 6].time));
		}
	}

	// 次郎が同時に出す小節線は、#BARLINEOFF のものも含めて 8 本まで。書いた順に見ていき、判定枠を 1 秒過ぎたものから入れ替える。
	// ずっと先の時刻の小節線が 8 本たまると、その後に書いた小節線は出てこない(時間を戻す譜面の余計な線が見えないのはこのため)
	void limit_bars() {
		if (chart.has_branch) return;
		std::vector<double> shown;
		double from = -1e18;
		for (BarLine& b : chart.bars) {
			if (shown.size() >= 8) {
				size_t k = std::min_element(shown.begin(), shown.end()) - shown.begin();
				from = std::max(from, shown[k] + 1.0);
				shown.erase(shown.begin() + k);
			}
			shown.push_back(b.time);
			b.from = from;
			b.until = b.time + 1.0;
		}
	}

	Chart& chart;
	const ChartOption& opt;
	std::vector<int> balloon[4];	// 0:共通 1:普通 2:玄人 3:達人
	size_t balloon_idx[4];
	bool balloon_common;			// 分岐があっても BALLOON: を出てきた順に使う
	struct DriftRef { int note, bar; size_t tempo; float scroll; bool end; size_t shifts; double shift_beat; size_t base; };	// 次郎の方式: 音符・小節線を書いた所
	std::vector<DriftRef> drift_refs;
	size_t cur_tempo = 0;			// 今進めている chart.tempo
	double last_roll_end;			// いちばん後の連打の終わり(連打の分岐の判定の時刻に使う)
	double sec_last_measure;		// 分岐の中で、先に書いた分岐の最後の小節の時刻
	int roll[4];					// 連打中のノーツのindex(分岐ルート毎)。なければ -1
	ParseState st, branch_snapshot;
	std::vector<Item> items;
	int branch;
	int senote_fix;					// #SENOTECHANGE(次の1文字だけ。-1 = なし)
	int seg;						// 段位道場: 今の曲(#NEXTSONG の数 - 1)
	bool in_branch_section, branch_parsed, finished;
	std::vector<double> delays;		// 次郎1: 書いた順の #DELAY の値
	size_t delay_lag = 0;			// 次郎1: #DELAY のすぐ後に #BRANCHSTART がある毎に、後の #DELAY が 1 つずつ前の値になる
	bool delay_last = false;		// 最後の #DELAY の後に、まだ音符も小節も無い
	double branch_scroll = 1, branch_scroll_y = 0;	// 分岐の普通譜面の、最後の #SCROLL

	// NMSCROLL の SCROLL × HISPEED(複素数の掛け算)
	double eff_re(double re, double im) const { return re * st.hs_re - im * st.hs_im; }
	double eff_im(double re, double im) const { return re * st.hs_im + im * st.hs_re; }
	float speed_now() const {
		return (float)(NOTES_AREA * st.bpm * eff_re(st.scroll, st.scroll_y) * opt.speed / 240.0);
	}
	float speed_y_now() const {
		return (float)(NOTES_AREA * st.bpm * eff_im(st.scroll, st.scroll_y) * opt.speed / 240.0);
	}
	// BMSCROLL/HBSCROLL の 16分音符1つ分の長さ(px)
	float bms_speed_now() const {
		double sc = st.smode == SCROLL_HB ? st.scroll : 1.0;
		return (float)(NOTES_AREA / 16.0 * sc * opt.speed);
	}
	float bms_speed_y_now() const {
		return (float)(NOTES_AREA / 16.0 * (st.smode == SCROLL_HB ? st.scroll_y : 0.0) * opt.speed);
	}
	// 拍を進める。HBSCROLL/BMSCROLL の位置に使う拍は、#HISPEED の分だけ速く・遅く(複素数なら向きも変えて)進む(OpenTaiko)
	void advance_beat(double b) {
		st.pure_beat += b;
		st.beat += b * st.hs_re;
		st.beat_i += b * st.hs_im;
	}

	// 時刻を進めた後に呼ぶ。今の BPM で進んだ範囲を広げる
	void cover() {
		TempoPoint& p = chart.tempo[cur_tempo];
		const double d = st.time - p.time;
		if (d > p.fwd) p.fwd = d;
		if (-d > p.back && !st.jumped) p.back = -d;
	}
	void mark_last() {
		st.last_jumped = st.jumped && st.time < chart.tempo[cur_tempo].time;
		st.last_time = st.time; st.last_beat = st.beat; st.last_beat_i = st.beat_i; st.last_pure = st.pure_beat;
	}

	uint16_t branch_sec() const { return (uint16_t)chart.branches.size(); }	// 今いる分岐の番号

	void add_tempo(bool bpmchange = false) {
		TempoPoint p;
		p.time = st.time;
		p.beat = st.beat;
		p.beat_i = st.beat_i;
		p.pure_beat = st.pure_beat;
		p.hs_re = (float)st.hs_re;
		p.hs_im = (float)st.hs_im;
		p.bpm = st.bpm;
		p.branch = (uint8_t)branch;
		p.sec = branch_sec();
		p.bpmchange = bpmchange;
		p.def = (uint32_t)chart.tempo.size();
		cur_tempo = chart.tempo.size();
		chart.tempo.push_back(p);
		st.jumped = false;
	}

	void add_event(int type) {
		ChartEvent e;
		e.time = st.time;
		e.type = (uint8_t)type;
		e.branch = (uint8_t)branch;
		e.sec = branch_sec();
		chart.events.push_back(e);
	}

	// "#JPOSSCROLL 秒 距離 向き"(距離は "100" か "100+50i" / "100 50i")
	void jposscroll(const std::string& arg) {

		std::vector<std::string> a;
		{
			std::string cur;
			for (size_t i = 0; i <= arg.size(); i++) {
				char c = i < arg.size() ? arg[i] : ' ';
				if (c == ' ' || c == '\t') { if (!cur.empty()) a.push_back(cur); cur.clear(); }
				else cur += c;
			}
		}
		if (a.size() < 2) return;
		double dur = parse_double(a[0], 0);
		if (dur < 0) dur = 0;
		if (!(dur >= 0) || dur > 600) return;
		double re = 0, im = 0;
		size_t dir_idx = 2;
		if (a.size() >= 4 && a[2].find_first_of("iI") != std::string::npos) {	// "100 50i 0" のように空白で区切った書き方
			re = parse_double(a[1], 0);
			double r2, i2;
			if (parse_complex(a[2], r2, i2)) im = i2;
			dir_idx = 3;
		}
		else if (!parse_complex(a[1], re, im)) return;
		int dir = a.size() > dir_idx ? parse_int(a[dir_idx], 0) : 0;
		double sign = dir == 1 ? 1.0 : -1.0;		// TJAPlayer3: 向き 1 は右(下)へ、それ以外は左(上)へ
		JposMove m;
		m.time = st.time;
		m.duration = (float)dur;
		m.dx = (float)(re * sign * TJAP3_PX_SCALE);
		m.dy = (float)(im * sign * TJAP3_PX_SCALE);
		m.branch = (uint8_t)branch;
		m.sec = branch_sec();
		chart.jpos.push_back(m);
	}

	// 次郎: 直前の #BPMCHANGE か、それのあった小節の終わりからの時間を 1/1000 秒に切り捨てる
	void cut_ms() {
		const double ms = (st.time - st.bpm_time) * 1000.0;
		const double lost = st.bpm_time + trunc(ms + (ms < 0 ? -1e-6 : 1e-6)) / 1000.0 - st.time;
		st.time += lost;
		advance_beat(lost * st.bpm / 15.0);
		st.bpm_time = st.time;
	}

	void apply_command(const std::string& cmd_line) {

		// 命令名は英字と '_'(TJAPlayer3 と同じく "#BPMCHANGE120" のように空白が無くても読む)
		std::string cmd, arg;
		size_t k = 1;
		while (k < cmd_line.size() && (isalpha((unsigned char)cmd_line[k]) || cmd_line[k] == '_')) k++;
		{	// "#BRANCHSTARTp,…" のように大文字の命令のすぐ後に小文字が続く時は、そこまでが命令
			size_t u = 1;
			while (u < k && (isupper((unsigned char)cmd_line[u]) || cmd_line[u] == '_')) u++;
			if (u < k && u >= 6) k = u;
		}
		cmd = to_upper(cmd_line.substr(1, k - 1));
		arg = trim(cmd_line.substr(k));

		if (cmd == "BPMCHANGE") {
			// マイナスも OpenTaiko と同じくそのまま使う(拍子と符号が違えば時間が巻き戻る。譜面の仕掛けに使われる)
			double v = parse_double(arg, 0);
			if (isfinite(v) && fabs(v) > 1e-6 && fabs(v) < 1e18) {
				if (jiro2) jiro2_bpm(v);
				else if (chart.compat > 0) {
					if (chart.compat == 1) { cut_ms(); st.bpm_changed = true; }
					// 画面が止まっている間に重ねて書いた所: 止まり終わる時に、止まった時の続きになるように合わせる
					if (st.time < st.hold && st.smode != SCROLL_NORMAL) {
						const double b = (st.hold - st.time) * (v - st.bpm) / 15.0;
						st.beat -= b * st.hs_re; st.beat_i -= b * st.hs_im;
					}
				}
				st.bpm = v;
				add_tempo(true);
				mark_last();
			}
		}
		else if (opt.fix_scroll && (cmd == "SCROLL" || cmd == "HISPEED" || cmd == "JPOSSCROLL")) {}	// はやさ固定: 流れる速さを変える命令と、判定枠の移動を使わない
		else if (cmd == "SCROLL") {
			double re, im;
			if (parse_complex(arg, re, im) && fabs(re) < 1e12 && fabs(im) < 1e12) {	// 判定枠に来る瞬間だけ見せるために 10000 倍などを使う譜面がある
				st.scroll = re;
				st.scroll_y = chart.compat > 0 ? -im : im;	// 次郎では i は上向き
				if (chart.compat == 1) { scrolls.insert({ st.time, { st.scroll, st.scroll_y } }); scroll_time = st.time; scroll_own = { st.scroll, st.scroll_y }; }
			}
		}
		else if (cmd == "MEASURE") {
			double v = NAN;
			size_t slash = arg.find('/');
			if (slash != std::string::npos) {
				double a = parse_double(arg.substr(0, slash), 0);
				double b = parse_double(arg.substr(slash + 1), 0);
				if (b != 0) v = a / b;
			}
			// '/' の無いものは無視する(OpenTaiko・TJAPlayer3 と同じ)
			// マイナスも OpenTaiko と同じくそのまま使う(BPM と符号が違えば時間が巻き戻る)
			if (isfinite(v) && fabs(v) < 1e12) st.measure = v;	// TJAPlayer3 と同じく、小節の途中でも以降の音符から反映
		}
		else if (cmd == "DELAY") {
			double v = parse_double(arg, 0);
			if (chart.compat == 1) {
				v = trunc(v * 1000.0 + (v < 0 ? -1e-6 : 1e-6)) / 1000.0;
				if (!in_branch_section) {
					delays.push_back(v);
					v = delays[delays.size() - 1 - std::min(delay_lag, delays.size() - 1)];
					delay_last = true;
				}
			}
			if (v > -3600 && v < 3600) {
				if (jiro2) { if (v != 0) jiro2_delay(v); }
				// 次郎1: 1つ前の文字が、#DELAY で今の BPM の始まりより前へ戻した所にある時: 流れは止めない(過去の時刻に止まる所を作らない)
				else if (st.last_jumped && v > 0) st.time += v;
				else if (chart.compat > 0 && v > 0 && st.smode != SCROLL_NORMAL) {
					// 次郎: 1つ前の文字の所から v 秒だけ流れが止まり、そこから元の速さで続く
					const double t = st.time, b = st.beat, bi = st.beat_i, pb = st.pure_beat;
					st.time = st.last_time; st.beat = st.last_beat; st.beat_i = st.last_beat_i; st.pure_beat = st.last_pure;
					add_tempo();
					chart.tempo[cur_tempo].stop = true;
					chart.tempo[cur_tempo].prio = 1;
					st.stop_tempo = cur_tempo;
					st.time += v;
					cover();
					add_tempo();
					st.last_time += v;
					st.stop_end = st.last_time;
					st.time = t + v; st.beat = b; st.beat_i = bi; st.pure_beat = pb;
				}
				else {
					// 次郎: 「#DELAY 2」「#DELAY -2」と続けて、画面を止めたまま音符を叩かせる仕掛け。止めた所を、戻した後に書いた物より優先する
					const bool under = chart.compat > 0 && v < 0 && st.smode != SCROLL_NORMAL && st.time + v < st.stop_end - 1e-4 &&
						st.time + v > chart.tempo[st.stop_tempo].time - 1e-4;	// 止めた所より前へ戻す物は違う
					if (under) {
						for (size_t i = st.stop_tempo; i <= cur_tempo; i++) chart.tempo[i].prio = 1;
						st.hold = st.time;
					}
					st.time += v;
					advance_beat(v * st.bpm / 15.0);
					if (under) add_tempo();
					// 次郎1: #DELAY で今の BPM の始まりより前へ戻した所には、その BPM は効かない(前に書いた BPM のまま)
					else if (chart.compat == 1 && st.time < chart.tempo[cur_tempo].time) st.jumped = true;
				}
				cover();
			}
		}
		else if (cmd == "GOGOSTART") { st.gogo = true; add_event(EVENT_GOGO_START); }
		else if (cmd == "DUMMYSTART") st.dummy = true;		// ここから見た目だけの音符
		else if (cmd == "DUMMYEND") st.dummy = false;
		else if (cmd == "GOGOEND") { st.gogo = false; add_event(EVENT_GOGO_END); }
		else if (cmd == "__OTEXAM") {	// 譜面中の EXAMn(上で命令にしたもの)
			DanExam e;
			if (!chart.dan.empty() && parse_exam(arg, e) && chart.exams.size() < 32) {
				e.seg = seg;
				chart.exams.push_back(e);
			}
		}
		else if (cmd == "HISPEED") {	// OpenTaiko
			double re, im;
			if (parse_complex(arg, re, im) && fabs(re) < 10000 && fabs(im) < 10000) {
				st.hs_re = re;
				st.hs_im = im;
				add_tempo();
			}
		}
		else if (cmd == "ENABLEDORON") { st.doron = true; add_event(EVENT_DORON_ON); }		// OpenTaiko: その時刻から音符を隠す
		else if (cmd == "DISABLEDORON") { st.doron = false; add_event(EVENT_DORON_OFF); }
		else if (cmd == "SPLITLANE") add_event(EVENT_SPLITLANE);
		else if (cmd == "MERGELANE") add_event(EVENT_MERGELANE);
		else if (cmd == "BARLINE") {	// OpenTaiko: ここに小節線を1本足す(#BARLINEOFF 中でも出す)
			BarLine bar;
			bar.time = st.time;
			bar.beat = st.beat;
			bar.beat_i = (float)st.beat_i;
			bar.hs_re = (float)st.hs_re;
			bar.hs_im = (float)st.hs_im;
			bar.speed = speed_now();
			bar.speed_y = speed_y_now();
			bar.bms_speed = bms_speed_now();
			bar.bms_speed_y = bms_speed_y_now();
			bar.branch = (uint8_t)branch;
			bar.sec = branch_sec();
			bar.dir = (uint8_t)st.dir;
			bar.visible = true;
			bar.smode = (uint8_t)st.smode;
			chart.bars.push_back(bar);
		}
		else if (cmd == "BARLINEON") st.barline = true;
		else if (cmd == "BARLINEOFF") st.barline = false;
		else if (cmd == "SECTION") {
			add_event(EVENT_SECTION);
			chart.events.back().branch = BRANCH_COMMON;	// #N / #E / #M のどれか1つの中だけに書かれていても、通っている分岐に関係なく数え直す(TJAPlayer3・OpenTaiko と同じ)
		}
		else if (cmd == "LEVELHOLD") {
			if (in_branch_section && branch >= BRANCH_N) chart.branches.back().hold |= (uint8_t)(1 << branch);	// その分岐に決まった時から固定する(OpenTaiko)
			else add_event(EVENT_LEVELHOLD);
		}
		else if (cmd == "DIRECTION") {
			int v = parse_int(arg, 0);
			st.dir = (v >= 0 && v <= 7) ? v : 0;
		}
		else if (cmd == "SUDDEN") {
			std::vector<std::string> a = split(arg, ' ');
			std::vector<double> v;
			for (size_t i = 0; i < a.size(); i++) if (!trim(a[i]).empty()) v.push_back(parse_double(a[i], 0));
			if (v.size() >= 2) {
				// マイナスもそのまま(叩く時刻より後に出る・動き出す。見えない音符などの仕掛けに使われる)。0 は指定なし
				st.appear = fabs(v[0]) >= 0.001 && fabs(v[0]) < 600 ? v[0] : 0;
				st.move = fabs(v[1]) >= 0.001 && fabs(v[1]) < 600 ? v[1] : 0;
			}
		}
		else if (cmd == "JPOSSCROLL") jposscroll(arg);
		else if (cmd == "SENOTECHANGE") {
			int v = parse_int(arg, 0);
			senote_fix = (v >= 1 && v <= 12) ? v : -1;
		}
		else if (cmd == "LYRIC") {
			Lyric l;
			l.time = st.time;
			// "\n" は改行(1行で出すので空白にする)
			std::string s = arg;
			for (size_t p = s.find("\\n"); p != std::string::npos; p = s.find("\\n", p)) s.replace(p, 2, " ");
			l.text = s;
			l.branch = (uint8_t)branch;
			l.sec = branch_sec();
			if (chart.lyrics.size() < 4096) chart.lyrics.push_back(l);
		}
		else if (cmd == "NEXTSONG") {
			// 段位道場: 次の曲。幕(6.2秒)と音源前の待ち(1秒)だけ時間を空ける(TJAPlayer3 と同じ)
			if (chart.dan.size() >= 64) return;
			if (in_branch_section) end_branch_section();	// #BRANCHEND を書かずに次の曲へ移っても、分岐は曲ごとに終わる(OpenTaiko)
			add_event(EVENT_NEXTSONG);
			chart.events.back().song = (uint8_t)chart.dan.size();
			std::vector<std::string> a = split_escaped(arg);
			DanSong d;
			d.title = a.size() > 0 ? trim(a[0]) : std::string();
			d.subtitle = a.size() > 1 ? trim(a[1]) : std::string();
			d.genre = a.size() > 2 ? trim(a[2]) : std::string();
			d.wave = a.size() > 3 ? trim(a[3]) : std::string();
			d.scoreinit = a.size() > 4 ? parse_int(a[4], 0) : 0;
			d.scorediff = a.size() > 5 ? parse_int(a[5], 0) : 0;
			d.curtain_time = st.time;
			const double gap = 6.2 + 1.0;
			st.time += gap;
			advance_beat(gap * st.bpm / 15.0);
			cover();
			d.start_time = st.time;
			st.last_measure_start = st.time - 1.0;	// 曲のはじめの分岐は、前の曲の小節ではなく幕が開いてから判定する(OpenTaiko)
			st.has_measure = true;
			if (!chart.dan.empty()) seg++;
			chart.dan.push_back(d);
		}
		else if (cmd == "BMSCROLL") st.smode = SCROLL_BM;		// 譜面の途中でも切り替わる(OpenTaiko と同じく、この後に書いた物から)
		else if (cmd == "HBSCROLL") st.smode = SCROLL_HB;
		else if (cmd == "NMSCROLL") st.smode = SCROLL_NORMAL;
		else if (cmd == "BRANCHSTART") {

			if (delay_last && !in_branch_section) { delay_lag++; delay_last = false; }
			if (in_branch_section) end_branch_section();

			BranchPoint bp;
			bp.start_time = st.time;
			// 直前の小節の始まりで判定する。最初の小節から分岐する時は、譜面が始まる 4 拍前(OpenTaiko)
			bp.judge_time = st.has_measure ? st.last_measure_start : -fabs(4 * 60.0 / (chart.bpm > 0 ? chart.bpm : 120.0));
			bp.condition = BRANCH_COND_KEEP;
			bp.range = BRANCH_RANGE_M;
			bp.x = bp.y = 0;
			bp.branch = (uint8_t)branch;

			std::string as = trim(arg);
			{	// "p50,80" のように条件と値の間に , が無いものも読む(OpenTaiko)
				size_t k = 0;
				while (k < as.size() && isalpha((unsigned char)as[k])) k++;
				size_t m = k;
				while (m < as.size() && (as[m] == ' ' || as[m] == '\t')) m++;
				if (k > 0 && m < as.size() && (isdigit((unsigned char)as[m]) || as[m] == '-' || as[m] == '.')) as = as.substr(0, k) + "," + as.substr(m);
			}
			std::vector<std::string> a = split(as, ',');
			for (size_t k = 0; k < a.size(); k++) a[k] = trim(a[k]);
			if (!a.empty() && !a[0].empty()) {
				const std::string& k = a[0];
				std::string lo = k;
				for (size_t q = 0; q < lo.size(); q++) lo[q] = (char)tolower((unsigned char)lo[q]);
				bool big = isupper((unsigned char)k[0]) != 0;	// OpenTaiko と同じく1文字目だけで見る
				if (lo.compare(0, 3, "lc:") == 0 || lo.compare(0, 4, "lcf:") == 0 || lo == "lt" || lo == "ltf") bp.condition = BRANCH_COND_KEEP;	// 譜面の変数(未対応)
				else if (lo == "r") bp.condition = big ? BRANCH_COND_ROLL_BIG : BRANCH_COND_ROLL;
				else if (lo == "rb") bp.condition = big ? BRANCH_COND_BALLOON_BIG : BRANCH_COND_BALLOON;
				else if (lo == "s") bp.condition = BRANCH_COND_SCORE;
				else if (lo == "c") bp.condition = BRANCH_COND_COMBO;
				else if (lo == "p") bp.condition = big ? BRANCH_COND_PRECISION_BIG : BRANCH_COND_PRECISION;
				else if (lo == "pp") bp.condition = big ? BRANCH_COND_PERFECT_RATE_BIG : BRANCH_COND_PERFECT_RATE;
				else if (lo == "d") bp.condition = BRANCH_COND_PERFECT_BIG;	// OpenTaiko: 大きい音符の良の数
				else if (lo == "jp") bp.condition = big ? BRANCH_COND_PERFECT_BIG : BRANCH_COND_PERFECT;
				else if (lo == "jg") bp.condition = big ? BRANCH_COND_NICE_BIG : BRANCH_COND_NICE;
				else if (lo == "jb") bp.condition = big ? BRANCH_COND_BAD_BIG : BRANCH_COND_BAD;
				else bp.condition = BRANCH_COND_PRECISION;	// TJAPlayer3 と同じく、知らない条件は精度分岐
				if (a.size() >= 4) {
					const std::string& r = a[3];
					if (r == "l") bp.range = BRANCH_RANGE_L;
					else if (r == "le") bp.range = BRANCH_RANGE_LE;
					else if (r == "e") bp.range = BRANCH_RANGE_E;
					else if (r == "mt") bp.range = BRANCH_RANGE_MT;
					else if (r == "d") bp.range = BRANCH_RANGE_D;
				}
			}
			if (a.size() >= 2) bp.x = parse_double(a[1], 0);
			if (a.size() >= 3) bp.y = parse_double(a[2], 0);
			if (bp.condition == BRANCH_COND_ROLL || bp.condition == BRANCH_COND_ROLL_BIG || bp.condition == BRANCH_COND_BALLOON || bp.condition == BRANCH_COND_BALLOON_BIG) {
				// 連打の分岐: 直前の小節の中の連打も数えるため、その連打が終わる時刻(まだ続いていれば分岐の時刻)まで待つ
				bool rolling = false;
				for (int i = 0; i < 4; i++) rolling = rolling || roll[i] >= 0;
				double jt = rolling ? st.time : std::min(last_roll_end, st.time);
				if (jt > bp.judge_time) bp.judge_time = jt;
			}
			bp.sec = (uint16_t)(chart.branches.size() + 1);
			chart.branches.push_back(bp);
			chart.has_branch = true;

			in_branch_section = true;
			branch_parsed = false;
			sec_last_measure = -1e18;
			branch_snapshot = st;
			branch_scroll = st.scroll; branch_scroll_y = st.scroll_y;
		}
		else if (cmd == "N" || cmd == "E" || cmd == "M") {
			if (!in_branch_section) return;
			keep_scroll();
			if (branch_parsed) {
				// 2つ目以降の分岐は、分岐開始時点の状態から(OpenTaiko と同じく、MEASURE・BARLINEOFF・DIRECTION・SUDDEN・スクロールの方式も戻す)
				if (st.has_measure) sec_last_measure = std::max(sec_last_measure, st.last_measure_start);
				bool doron = st.doron;
				st = branch_snapshot;
				st.doron = doron;
			}
			senote_fix = -1;
			branch_parsed = true;
			branch = (cmd == "N") ? BRANCH_N : (cmd == "E") ? BRANCH_E : BRANCH_M;
			add_tempo();	// 分岐ごとに BPM の流れを持つ
		}
		else if (cmd == "BRANCHEND") {
			if (in_branch_section) end_branch_section();
		}
		// それ以外は無視
	}

	void end_branch_section() {
		keep_scroll();
		in_branch_section = false;
		if (chart.compat == 2) { st.scroll = branch_scroll; st.scroll_y = branch_scroll_y; }	// 次郎2 の #SCROLL は分岐ごとに続く。分岐の後は普通譜面の値で見せる
		if (sec_last_measure > -1e17 && (!st.has_measure || sec_last_measure > st.last_measure_start)) {	// どの分岐でも、いちばん後の小節
			st.last_measure_start = sec_last_measure;
			st.has_measure = true;
		}
		senote_fix = -1;
		branch_parsed = false;
		branch = BRANCH_COMMON;
		add_tempo();
	}

	void keep_scroll() {
		if (branch != BRANCH_N) return;
		branch_scroll = st.scroll; branch_scroll_y = st.scroll_y;
	}

	int next_balloon() {

		int b = balloon_common ? 0 : branch >= BRANCH_N ? branch : BRANCH_N;
		int v = 5;
		if (balloon_idx[b] < balloon[b].size()) v = balloon[b][balloon_idx[b]];
		if (balloon_common || branch >= BRANCH_N) balloon_idx[b]++;
		else for (int i = BRANCH_N; i <= BRANCH_M; i++) balloon_idx[i]++;	// 分岐していない所の風船は、どの分岐の並びでも 1 つ進む
		if (v <= 0) v = 5;
		if (v > 9999) v = 9999;
		return v;
	}

	// #SENOTECHANGE の番号(1〜12)を SENOTE_KND に
	static int senote_from_fix(int v) {
		switch (v) {
		case 1: return SENOTE_DON;
		case 2: return SENOTE_DO;
		case 3: return SENOTE_KO;
		case 4: return SENOTE_KATSU;
		case 5: return SENOTE_KA;
		case 6: return SENOTE_BIG_DON;
		case 7: return SENOTE_BIG_KATSU;
		case 8: case 9: case 10: return SENOTE_ROLL;
		case 11: return SENOTE_BIG_ROLL;
		case 12: return SENOTE_BALLOON;
		}
		return 0xFF;
	}

	void add_note(char c, int fix) {

		int type = NOTE_NONE;
		switch (c) {
		case '1': type = NOTE_DON; break;
		case '2': type = NOTE_KATSU; break;
		case '3': case 'A': type = NOTE_BIG_DON; break;
		case '4': case 'B': type = NOTE_BIG_KATSU; break;
		case '5': type = NOTE_ROLL; break;
		case '6': type = NOTE_BIG_ROLL; break;
		case '7': type = NOTE_BALLOON; break;
		case '8': type = NOTE_ROLL_END; break;
		case '9': type = NOTE_KUSUDAMA; break;
		case 'C': type = NOTE_BOMB; break;
		case 'D': type = NOTE_FUSE; break;
		case 'F': type = NOTE_ADLIB; break;
		case 'G': type = NOTE_KADON; break;
		case 'P': type = NOTE_DENDEN; break;
		case 'H': type = NOTE_BIG_ROLL; break;	// OpenTaiko: 太鼓モードでは大連打
		case 'I': type = NOTE_ROLL; break;		// OpenTaiko: 太鼓モードでは連打
		default: return;
		}

		// 連打は分岐ルート毎に管理する(分岐の各ルート末尾で始まり、次の分岐区間で終わる譜面がある)
		bool rolling = roll[branch] >= 0 || roll[BRANCH_COMMON] >= 0;
		if (branch == BRANCH_COMMON) for (int i = 1; i < 4; i++) rolling = rolling || roll[i] >= 0;
		if (rolling) {
			// 連打・風船の始まりではない音符は、閉じていない連打をそこで終わらせてから置く(太鼓さん次郎・OpenTaiko と同じ)
			if (type == NOTE_ROLL_END || !note_is_roll(type)) {
				for (int i = 0; i < 4; i++) {
					bool target = (branch == BRANCH_COMMON) || i == branch || (i == BRANCH_COMMON && roll[branch] < 0);
					if (!target || roll[i] < 0) continue;
					Note& r = chart.notes[roll[i]];
					r.end_time = st.time > r.time ? st.time : r.time;
					bool fwd = st.time > r.time;
					r.end_beat = fwd ? st.beat : r.beat;
					r.end_beat_i = fwd ? (float)st.beat_i : r.beat_i;
					last_roll_end = std::max(last_roll_end, r.end_time);
					if (chart.compat > 0 && r.smode != SCROLL_NORMAL) drift_refs.push_back({ roll[i], -1, fwd ? cur_tempo : (size_t)-1, r.smode != SCROLL_HB ? 1.0f : r.smode == st.smode ? (float)st.scroll : r.scroll, true, shifts.size(), shift_beat, base.empty() ? 0 : base.size() - 1 });
					if (r.smode == st.smode) {	// スクロールの方式が途中で変わった時は先頭の速さのまま
						r.has_end = true;
						r.end_speed = speed_now();
						r.end_speed_y = speed_y_now();
						r.end_bms = bms_speed_now();
						r.end_bms_y = bms_speed_y_now();
						r.end_dir = (uint8_t)st.dir;
					}
					// くす玉のボーナスの境目: 指定が無ければ長さの 6 割(太鼓さん次郎・OpenTaiko と同じ)
					if (r.type == NOTE_KUSUDAMA && r.border < 0) r.border = (float)((r.end_time - r.time) * 0.6);
					roll[i] = -1;
				}
				if (type == NOTE_ROLL_END) return;
			}
			else {
				// 55558 のような連打の重ね書きは無視。くす玉の中のものは、ボーナスの境目(9009008 なら 2つ目の 9 まで。いくつもあれば最後のもの)
				int ri = roll[branch] >= 0 ? roll[branch] : roll[BRANCH_COMMON];
				if (ri >= 0 && chart.notes[ri].type == NOTE_KUSUDAMA) chart.notes[ri].border = (float)(st.time - chart.notes[ri].time);
				return;
			}
		}
		if (type == NOTE_ROLL_END) return;
		if (chart.notes.size() >= MAX_NOTES_PER_CHART) return;

		if (type <= NOTE_BIG_KATSU) {
			bool flip = opt.swap;
			if (opt.random > 0 && (rand() % 1000) < opt.random * 1000) flip = !flip;
			if (flip) {
				if (type == NOTE_DON) type = NOTE_KATSU;
				else if (type == NOTE_KATSU) type = NOTE_DON;
				else if (type == NOTE_BIG_DON) type = NOTE_BIG_KATSU;
				else if (type == NOTE_BIG_KATSU) type = NOTE_BIG_DON;
			}
		}

		Note n;
		n.time = st.time;
		n.end_time = st.time;
		n.speed = speed_now();
		n.speed_y = speed_y_now();
		n.bms_speed = bms_speed_now();
		n.bms_speed_y = bms_speed_y_now();
		n.smode = (uint8_t)st.smode;
		n.type = (uint8_t)type;
		n.branch = (uint8_t)branch;
		n.sec = branch_sec();
		n.state = NS_PENDING;
		n.balloon_need = 0;
		n.hits = 0;
		n.border = -1;
		n.senote = 0;
		n.senote_fix = (uint8_t)(fix > 0 ? senote_from_fix(fix) : 0xFF);
		n.bpm = (float)st.bpm;
		n.scroll = (float)st.scroll;
		n.beat = st.beat;
		n.end_beat = st.beat;
		n.beat_i = n.end_beat_i = (float)st.beat_i;
		n.pure_beat = st.pure_beat;
		n.hs_re = (float)st.hs_re;
		n.hs_im = (float)st.hs_im;
		n.def = (uint32_t)chart.notes.size();
		n.appear = (float)st.appear;
		n.move = (float)st.move;
		n.dir = (uint8_t)st.dir;
		n.seg = (uint8_t)(seg < 255 ? seg : 255);
		n.flags = (uint8_t)((st.doron ? NF_DORON : 0) | (st.gogo ? NF_GOGO : 0) | (st.dummy ? NF_DUMMY : 0));
		if (type == NOTE_BALLOON || type == NOTE_KUSUDAMA || type == NOTE_FUSE || type == NOTE_DENDEN) n.balloon_need = (uint16_t)next_balloon();
		if (type == NOTE_BOMB) n.senote = SENOTE_BOMB;		// OpenTaiko と同じく爆弾にも文字を出す
		if (type == NOTE_ADLIB) n.senote = SENOTE_NUM;		// 見えない音符なので文字は出さない
		if (chart.compat > 0 && n.smode != SCROLL_NORMAL) drift_refs.push_back({ (int)chart.notes.size(), -1, cur_tempo, n.smode == SCROLL_HB ? n.scroll : 1.0f, false, shifts.size(), shift_beat, base.empty() ? 0 : base.size() - 1 });
		chart.notes.push_back(n);

		if (note_is_roll(type)) roll[branch] = (int)chart.notes.size() - 1;
	}

	void step(int count) {
		delay_last = false;
		mark_last();
		st.last_first = st.first_char && st.measure != 0; st.first_char = false;
		st.last_start = st.measure_start; st.last_reach = st.measure_reach;
		st.reach = std::max(st.reach, st.time);
		st.time += 240.0 / st.bpm * st.measure / count;
		st.reach = std::max(st.reach, st.time);
		advance_beat(16.0 * st.measure / count);
		cover();
	}

	// 次郎の #SCROLL は、書いた順ではなく時刻で効く。#DELAY などで、最後の #SCROLL より前の時刻へ戻した所では、その時刻より前にある物を使う
	std::multimap<double, std::pair<double, double>> scrolls;
	std::pair<double, double> scroll_own{ 1.0, 0.0 };
	double scroll_time = 0;
	void scroll_by_time() {
		if (chart.compat != 1 || scrolls.empty() || !chart.branches.empty() || opt.fix_scroll) return;
		std::pair<double, double> v = scroll_own;
		if (st.time < scroll_time - 5e-4) {
			auto it = scrolls.upper_bound(st.time + 5e-4);
			v = it == scrolls.begin() ? std::pair<double, double>{ chart.headscroll, 0.0 } : std::prev(it)->second;
		}
		st.scroll = v.first; st.scroll_y = v.second;
	}

	bool at_start = false;		// 次郎: 直前の小節で、曲の始まりまで巻き戻して止まった

	void flush_measure() {

		size_t i = 0;
		st.in_head = true;
		while (i < items.size() && items[i].note == 0) {	// 小節頭の命令
			apply_command(items[i].cmd);
			i++;
		}
		st.in_head = false; st.first_char = true;
		st.measure_start = st.time; st.measure_reach = st.reach;

		int count = 0;
		for (size_t k = i; k < items.size(); k++) if (items[k].note != 0) count++;

		scroll_by_time();
		BarLine bar;
		bar.time = st.time;
		bar.beat = st.beat;
		bar.beat_i = (float)st.beat_i;
		bar.hs_re = (float)st.hs_re;
		bar.hs_im = (float)st.hs_im;
		bar.speed = speed_now();
		bar.speed_y = speed_y_now();
		bar.bms_speed = bms_speed_now();
		bar.bms_speed_y = bms_speed_y_now();
		bar.branch = (uint8_t)branch;
		bar.sec = branch_sec();
		bar.dir = (uint8_t)st.dir;
		bar.visible = st.barline;
		bar.smode = (uint8_t)st.smode;
		if (chart.compat > 0 && bar.smode != SCROLL_NORMAL) drift_refs.push_back({ -1, (int)chart.bars.size(), cur_tempo, bar.smode == SCROLL_HB ? (float)st.scroll : 1.0f, false, shifts.size(), shift_beat, base.empty() ? 0 : base.size() - 1 });
		chart.bars.push_back(bar);

		if (opt.marks) chart.measures.push_back(MeasureMark{ st.time, branch, (int)chart.step_time.size(), st.bpm });

		st.last_measure_start = st.time;
		st.has_measure = true;

		if (count == 0) {
			step(1);
		}
		else {
			for (; i < items.size(); i++) {
				if (items[i].note == 0) apply_command(items[i].cmd);
				else {
					// #SENOTECHANGE は次の1文字(0 も含む)にだけ効く(TJAPlayer3 と同じ)
					int fix = senote_fix;
					senote_fix = -1;
					if (opt.marks) chart.step_time.push_back(st.time);
					scroll_by_time();
					add_note(items[i].note, fix);
					step(count);
				}
			}
		}
		// 次郎: 時間を巻き戻しても、曲の始まりより前へは行かない(始まりに重ねて置き直すために、わざと戻しすぎる譜面がある)。流れる位置だけは進む
		if (chart.compat == 1 && st.time < 0) {
			st.time = st.bpm_time = 0;
			if (at_start && cur_tempo + 1 == chart.tempo.size()) chart.tempo[cur_tempo].beat = st.beat;
			else add_tempo();
			at_start = true;
			st.bpm_changed = false;
		}
		else at_start = false;
		if (st.bpm_changed) {	// 次郎: #BPMCHANGE のあった小節は、小節の終わりでも切り捨てる
			cut_ms();
			add_tempo();
			st.bpm_changed = false;
		}
		items.clear();
	}
};

bool note_time_less(const Note& a, const Note& b) { return a.time < b.time; }

// ---------------------------------------------------------------- ノーツの下の文字(ドン・ド・コ・カッ・カ)
// TJAPlayer3 の tSenotes_Core_V2 と同じ決め方。前後のノーツとの間隔(16分音符 = 1)で決める

static bool senote_target(int type) {
	return type == NOTE_DON || type == NOTE_KATSU || type == NOTE_BIG_DON || type == NOTE_BIG_KATSU ||
		type == NOTE_ROLL || type == NOTE_BIG_ROLL || type == NOTE_BALLOON || type == NOTE_KUSUDAMA ||
		type == NOTE_FUSE || type == NOTE_KADON || type == NOTE_DENDEN;
}

static bool near_eq(double a, double b) { return fabs(a - b) < 0.01; }

// list は時刻順に並んだノーツ番号。結果は se に入れる(list と同じ並び)
static void senote_core(const std::vector<Note>& notes, const std::vector<int>& list, std::vector<uint8_t>& se) {

	const int D = 3;
	int n = (int)list.size();
	se.assign(n, SENOTE_DON);
	for (int i = 0; i < n; i++) {
		int t0 = notes[list[i]].type;
		se[i] = t0 == NOTE_KATSU ? SENOTE_KATSU : t0 == NOTE_BIG_DON ? SENOTE_BIG_DON : t0 == NOTE_BIG_KATSU ? SENOTE_BIG_KATSU :
			t0 == NOTE_ROLL ? SENOTE_ROLL : t0 == NOTE_BIG_ROLL ? SENOTE_BIG_ROLL : t0 == NOTE_BALLOON ? SENOTE_BALLOON :
			t0 == NOTE_KUSUDAMA ? SENOTE_KUSUDAMA : t0 == NOTE_FUSE ? SENOTE_FUSE : t0 == NOTE_KADON ? SENOTE_KADON : t0 == NOTE_DENDEN ? SENOTE_DENDEN : SENOTE_DON;
	}

	for (int i = 0; i < n; i++) {
		int sort[7];
		double tm[7];
		for (int j = 0; j < 7; j++) {
			int k = i + (j - D);
			if (k < 0) { sort[j] = -1; tm[j] = 1e9; }
			else if (k >= n) { sort[j] = -1; tm[j] = 1e9; }
			else {
				const Note& o = notes[list[k]];
				sort[j] = o.type;
				tm[j] = fabs((o.pure_beat - notes[list[i]].pure_beat) * o.scroll);
			}
		}
		const Note& c = notes[list[i]];
		auto big = [](int t) { return t == NOTE_BIG_DON || t == NOTE_BIG_KATSU; };

		if (c.type == NOTE_DON) {
			// 8分ドコドン
			if (tm[D - 2] >= 4.1 && near_eq(tm[D - 1], 2) && near_eq(tm[D + 1], 2) && tm[D + 2] >= 4.1 &&
				sort[D - 1] == NOTE_DON && sort[D + 1] == NOTE_DON) {
				if (c.bpm >= 120.0f) {
					se[i - 1] = SENOTE_DO;
					se[i] = SENOTE_KO;
					se[i + 1] = SENOTE_DON;
				}
				else se[i - 1] = se[i] = se[i + 1] = SENOTE_DON;
				continue;
			}
			// BPM120未満の8分間隔は「ドン」
			if (tm[D - 1] >= 2 && tm[D + 1] >= 2 && c.bpm < 120.0f) {
				se[i] = SENOTE_DON;
				continue;
			}
			// ドコドコドン(16分の 5 つ)
			if (tm[D - 3] >= 3.4 && near_eq(tm[D - 2], 2) && near_eq(tm[D - 1], 1) && near_eq(tm[D + 1], 1) && near_eq(tm[D + 2], 2) && tm[D + 3] >= 3.4 &&
				sort[D - 2] == NOTE_DON && sort[D - 1] == NOTE_DON && sort[D + 1] == NOTE_DON && sort[D + 2] == NOTE_DON) {
				se[i - 2] = SENOTE_DO;
				se[i - 1] = SENOTE_KO;
				se[i] = SENOTE_DO;
				se[i + 1] = SENOTE_KO;
				se[i + 2] = SENOTE_DON;
				i += 2;
			}
			else if (tm[D - 2] >= 2.4 && near_eq(tm[D - 1], 1) && near_eq(tm[D + 1], 1) && tm[D + 2] >= 2.4 &&
				sort[D - 1] == NOTE_DON && sort[D + 1] == NOTE_DON) se[i] = SENOTE_KO;	// ドコドン
			else if (tm[D + 1] > 2) se[i] = SENOTE_DON;
			else if (tm[D + 1] >= 1.4 && tm[D - 1] <= 1.4) se[i] = SENOTE_DON;
			else if (tm[D + 1] >= 2 && tm[D + 2] <= 3) se[i] = SENOTE_DON;
			else if (tm[D + 1] >= 2 && big(sort[D + 1])) se[i] = SENOTE_DON;
			else se[i] = SENOTE_DO;
		}
		else if (c.type == NOTE_KATSU) {
			if (near_eq(tm[D - 1], 2) && near_eq(tm[D + 1], 2) &&
				notes[list[i - 1]].bpm < 120.0f && c.bpm < 120.0f && notes[list[i + 1]].bpm < 120.0f) {
				se[i] = SENOTE_KATSU;
				continue;
			}
			if (tm[D + 1] > 2) se[i] = SENOTE_KATSU;
			else if (tm[D + 1] >= 1.4 && tm[D - 1] <= 1.4) se[i] = SENOTE_KATSU;
			else if (tm[D + 1] >= 2 && tm[D + 2] <= 3) se[i] = SENOTE_KATSU;
			else if (tm[D + 1] >= 2 && big(sort[D + 1])) se[i] = SENOTE_KATSU;
			else se[i] = SENOTE_KA;
		}
	}
}

static void assign_senotes(Chart& chart) {

	std::vector<Note>& notes = chart.notes;
	std::vector<int> list;
	std::vector<uint8_t> se;
	// 分岐がある時は 普通・玄人・達人 それぞれの並びで決める(共通部分は先に決めた結果を使う)
	const int passes[3] = { BRANCH_N, BRANCH_E, BRANCH_M };
	int pass_num = chart.has_branch ? 3 : 1;
	std::vector<bool> done(notes.size(), false);
	for (int p = 0; p < pass_num; p++) {
		list.clear();
		for (int i = 0; i < (int)notes.size(); i++) {
			if (!senote_target(notes[i].type)) continue;
			if (chart.has_branch && notes[i].branch != BRANCH_COMMON && notes[i].branch != passes[p]) continue;
			list.push_back(i);
		}
		senote_core(notes, list, se);
		for (size_t k = 0; k < list.size(); k++) {
			if (done[list[k]]) continue;
			notes[list[k]].senote = se[k];
			done[list[k]] = true;
		}
	}
	// #SENOTECHANGE で決められた文字。OpenTaiko・TJAPlayer3 と同じく小さいドン・カッだけ
	// (大音符・連打・風船・カドンなどは文字が決まっていて、#SENOTECHANGE があっても変わらない)
	for (size_t i = 0; i < notes.size(); i++)
		if (notes[i].senote_fix < SENOTE_NUM && (notes[i].type == NOTE_DON || notes[i].type == NOTE_KATSU)) notes[i].senote = notes[i].senote_fix;
}
bool bar_time_less(const BarLine& a, const BarLine& b) { return a.time < b.time; }
bool event_time_less(const ChartEvent& a, const ChartEvent& b) { return a.time < b.time; }
bool branch_time_less(const BranchPoint& a, const BranchPoint& b) { return a.judge_time < b.judge_time; }

std::vector<int> parse_balloon_list(const std::string& value) {

	std::vector<int> r;
	std::vector<std::string> a = split(strip_comment(value), ',');
	for (size_t i = 0; i < a.size() && r.size() < 4096; i++) {
		std::string t = trim(a[i]);
		if (!t.empty()) r.push_back(parse_int(t, 5));
	}
	return r;
}

} // namespace

// "#START" の引数から何人用の譜面かを返す(0 = 1人用 "#START"、1 = "#START P1"、2 以上 = P2 以降)
static int start_player(const std::string& upper_line) {

	std::string a = trim(upper_line.substr(6));
	if (a.size() >= 2 && a[0] == 'P' && isdigit((unsigned char)a[1])) {
		int p = atoi(a.c_str() + 1);
		return p >= 1 ? p : 0;
	}
	return 0;
}

static bool is_start_line(const std::string& line, std::string* upper) {
	if (line.empty() || line[0] != '#') return false;
	std::string t = to_upper(trim(strip_comment(line)));
	if (upper) *upper = t;
	return t.compare(0, 6, "#START") == 0;
}

static bool is_end_line(const std::string& line) {
	if (line.empty() || line[0] != '#') return false;
	std::string t = to_upper(trim(strip_comment(line)));
	return t.compare(0, 4, "#END") == 0;
}

// "EXAM1:g,98,100,m"
static bool parse_exam(const std::string& v0, DanExam& e) {
	std::vector<std::string> a = split(strip_comment(v0), ',');
	if (a.size() < 3) return false;
	std::string k = trim(a[0]);
	if (k == "g") e.type = EXAM_GAUGE;
	else if (k == "jp") e.type = EXAM_PERFECT;
	else if (k == "jg") e.type = EXAM_GOOD;
	else if (k == "jb") e.type = EXAM_BAD;
	else if (k == "s") e.type = EXAM_SCORE;
	else if (k == "r") e.type = EXAM_ROLL;
	else if (k == "h") e.type = EXAM_HIT;
	else if (k == "c") e.type = EXAM_COMBO;
	else if (k == "a") e.type = EXAM_ACCURACY;		// OpenTaiko
	else if (k == "ja") e.type = EXAM_ADLIB;
	else if (k == "jm") e.type = EXAM_MINE;
	else e.type = EXAM_GAUGE;		// TJAPlayer3 と同じく、知らない種類は魂ゲージ
	e.red = parse_int(a[1], 100);
	e.gold = parse_int(a[2], e.red);
	e.less = a.size() >= 4 && trim(a[3]) == "l";
	e.seg = -1;
	return true;
}

static int parse_gauge_incr(const std::string& v0) {
	std::string v = trim(v0);
	if (equals_ci(v, "Floor")) return GAUGEINCR_FLOOR;
	if (equals_ci(v, "Round")) return GAUGEINCR_ROUND;
	if (equals_ci(v, "Ceiling")) return GAUGEINCR_CEILING;
	if (equals_ci(v, "Notfix")) return GAUGEINCR_NOTFIX;
	return GAUGEINCR_NORMAL;
}

// ---- 歌詞ファイル(OpenTaiko の LYRICS:)

// "01:02.50" / "00:01:02.500" を秒に。読めなければ -1
static double parse_clock(const std::string& s0) {
	std::string s = trim(s0);
	double parts[3] = { 0, 0, 0 };
	int n = 0;
	size_t p = 0;
	while (n < 3) {
		size_t c = s.find(':', p);
		std::string f = s.substr(p, c == std::string::npos ? std::string::npos : c - p);
		for (size_t k = 0; k < f.size(); k++) if (f[k] == ',') f[k] = '.';
		char* end = NULL;
		double v = strtod(f.c_str(), &end);
		if (end == f.c_str()) return -1;
		parts[n++] = v;
		if (c == std::string::npos) break;
		p = c + 1;
	}
	if (n == 1) return parts[0];
	if (n == 2) return parts[0] * 60 + parts[1];
	return parts[0] * 3600 + parts[1] * 60 + parts[2];
}

static void add_file_lyric(std::vector<Lyric>& out, double t, const std::string& text) {
	if (out.size() >= 4096 || t < -3600 || t > 36000) return;
	Lyric l;
	l.time = t;
	l.text = text;
	l.branch = BRANCH_COMMON;
	out.push_back(l);
}

// .lrc: "[mm:ss.xx]歌詞"(1行に時刻がいくつあってもよい)/ .vtt: "00:01.000 --> 00:03.000" の次の行から空行まで
static void load_lyric_file(const std::string& path, double base, std::vector<Lyric>& out) {

	std::string raw;
	if (!read_whole_file(path, raw, 512 * 1024)) return;
	std::string text = decode_text(raw);
	std::vector<std::string> lines;
	split_lines(text, lines);
	bool vtt = path.size() >= 4 && equals_ci(path.substr(path.size() - 4), ".vtt");

	if (!vtt) {
		double ofs = 0;
		for (size_t i = 0; i < lines.size(); i++) {
			std::string l = trim(lines[i]);
			std::vector<double> times;
			while (!l.empty() && l[0] == '[') {
				size_t e = l.find(']');
				if (e == std::string::npos) break;
				std::string tag = l.substr(1, e - 1);
				if (tag.size() > 7 && equals_ci(tag.substr(0, 7), "offset:")) ofs = parse_double(tag.substr(7), 0) / 1000.0;
				else if (!tag.empty() && isdigit((unsigned char)tag[0])) {
					double t = parse_clock(tag);
					if (t >= 0) times.push_back(t);
				}
				l = trim(l.substr(e + 1));
			}
			for (size_t k = 0; k < times.size(); k++) add_file_lyric(out, base + times[k] - ofs, l);
		}
		return;
	}

	// OpenTaiko: 1行目の "WEBVTT Offset: 1.513;" / "WEBVTT Offset: 00:01.001;" の分だけ後ろへずらす
	if (!lines.empty()) {
		std::string h = trim(lines[0]);
		size_t o = h.find("Offset:");
		size_t w = h.find("WEBVTT");	// 先頭の BOM が残っていても
		if (w != std::string::npos && w <= 3 && o != std::string::npos) {
			std::string v = trim(h.substr(o + 7));
			size_t sc = v.find(';');
			if (sc != std::string::npos) v = trim(v.substr(0, sc));
			double d = v.find(':') != std::string::npos ? parse_clock(v) : parse_double(v, 0);
			if (d > -60 && d < 600) base += d;
		}
	}

	for (size_t i = 0; i < lines.size(); i++) {
		std::string l = trim(lines[i]);
		size_t arrow = l.find("-->");
		if (arrow == std::string::npos) continue;
		double t0 = parse_clock(l.substr(0, arrow));
		std::string rest = trim(l.substr(arrow + 3));
		size_t sp = rest.find_first_of(" \t");
		double t1 = parse_clock(sp == std::string::npos ? rest : rest.substr(0, sp));
		if (t0 < 0) continue;
		// <lang xx>: 設定の言語のものがあればそれだけを、なければタグの付いていない文を出す(OpenTaiko と同じ)。
		// タグの付いていない文も無ければ、最初の言語のものを出す
		const char* want = lang_code();
		const char* want2 = lang_code_fallback();	// 繁体字の時の簡体字(設定の言語のものが無い時だけ使う)
		std::string plain, exact, fb, first;		// タグの無い文 / 設定の言語 / 次に探す言語 / 最初の言語の文
		int nlang = 0;					// 出てきた <lang xx> の数
		int mode = 0;					// 今の文: 0 = タグ無し, 1 = 設定の言語, 2 = 次に探す言語, 3 = ほかの言語
		auto add = [](std::string& dst, const std::string& v) {
			if (v.empty()) return;
			if (!dst.empty()) dst += " ";
			dst += v;
		};
		for (i++; i < lines.size(); i++) {
			std::string b = trim(lines[i]);
			if (b.empty()) break;
			// <c.color> や <00:01.000> のような書式は外す
			std::string seg[4], clean_first, name;
			bool tag = false;
			// ルビ(<ruby>漢字<rt>かんじ</rt></ruby>)は "\x01漢字\x02かんじ\x03" にして残す(演奏画面で漢字の上に読みを描く)
			for (size_t k = 0; k < b.size(); k++) {
				if (b[k] == '<') { tag = true; name.clear(); }
				else if (b[k] == '>' && tag) {
					tag = false;
					if (name.size() > 5 && equals_ci(name.substr(0, 5), "lang ")) {
						nlang++;
						std::string code = trim(name.substr(5));
						mode = equals_ci(code, want) ? 1 : (want2 && equals_ci(code, want2)) ? 2 : 3;
					}
					else if (equals_ci(trim(name), "/lang")) mode = 0;	// </lang> の後はタグ無しの文
					else if (equals_ci(trim(name), "ruby")) seg[mode] += '\x01';
					else if (equals_ci(trim(name), "rt")) seg[mode] += '\x02';
					else if (equals_ci(trim(name), "/rt")) seg[mode] += '\x03';

				}
				else if (tag) name += b[k];
				else {
					seg[mode] += b[k];
					if (nlang == 1 && mode != 0) clean_first += b[k];
				}
			}
			add(plain, trim(seg[0]));
			add(exact, trim(seg[1]));
			add(fb, trim(seg[2]));
			add(first, trim(clean_first));
		}
		std::string body = !exact.empty() ? exact : !fb.empty() ? fb : !plain.empty() ? plain : first;
		add_file_lyric(out, base + t0, body);
		if (t1 > t0) add_file_lyric(out, base + t1, "");
	}
}

bool tja_load_chart(const SongEntry& song, int course, const ChartOption& opt, Chart& chart) {

	int fmt = chart_format(song.file);
	if (fmt != FMT_TJA) { chart = Chart(); return fmt_load_chart(song, course, opt, chart, fmt); }
	std::string raw;
	if (!read_whole_file(path_join(song.dir, song.file), raw, MAX_TJA_FILE_SIZE)) return false;
	std::string text = decode_text(raw);
	raw.clear();
	return tja_load_text(song, text, course, opt, chart);
}

// 譜面(#END まで)に、挙げた命令のどれかがあるか
static bool has_command(const std::vector<std::string>& lines, size_t from, std::initializer_list<const char*> names) {
	for (size_t j = from; j < lines.size(); j++) {
		const std::string t = trim(lines[j]);
		if (is_end_line(t)) break;
		for (const char* n : names) if (t.compare(0, strlen(n), n) == 0) return true;
	}
	return false;
}

// 分岐の中(#N/#E/#M から、次の #BRANCHSTART か #BRANCHEND まで)で、流れの速さや時刻を変えているか
static bool tempo_in_branch(const std::vector<std::string>& lines, size_t from) {

	bool in = false;
	for (size_t i = from; i < lines.size(); i++) {
		const std::string t = trim(lines[i]);
		if (is_end_line(t)) break;
		if (t == "#N" || t == "#E" || t == "#M") in = true;
		else if (starts_with_ci(t, "#BRANCH")) in = false;
		else if (in && (starts_with_ci(t, "#BPMCHANGE") || starts_with_ci(t, "#DELAY"))) return true;
	}
	return false;
}

// 次郎には無いヘッダーか(OpenTaiko・TJAPlayer3 の譜面の目印)
static bool newer_header(const std::string& key) {
	for (const char* n : { "MAKER", "LYRICS", "PREIMAGE", "SCENEPRESET", "BGMOVIE", "EXPLICIT", "LIFE", "HIDDENBRANCH" }) if (key == n) return true;
	for (const char* n : { "NOTESDESIGNER", "EXAM", "DANTICK", "BGA" }) if (key.compare(0, strlen(n), n) == 0) return true;
	return (key.compare(0, 5, "TITLE") == 0 && key.size() > 5) || (key.compare(0, 8, "SUBTITLE") == 0 && key.size() > 8);
}

// 音符の時刻が、BPM の拍(4・8・12 分割のうち合うもの)にどれだけそろっているか(1 = 全部同じ位相)
static double beat_fit(const std::vector<double>& times, double bpm) {
	double best = 0;
	for (int div : { 4, 8, 12 }) {
		double re = 0, im = 0;
		for (double t : times) {
			const double p = 2 * M_PI * fmod(t * bpm * div / 60.0, 1.0);
			re += cos(p); im += sin(p);
		}
		best = std::max(best, sqrt(re * re + im * im) / times.size());
	}
	return best;
}

// 次郎1 のように #BPMCHANGE の所で 1/1000 秒より下を捨てる方が、曲の拍に合うか(1 = 合う、-1 = 捨てない方がはっきり合う、0 = 決められない)。
// 捨てる時と捨てない時の両方で音符の時刻を求めて比べる。拍では決められない時(曲の速さが何度も変わるなど)は、ずれの大きさで決める
static int cut_fits(const std::vector<std::string>& lines, size_t from, double song_bpm) {
	double plain = 0, cut = 0, mark = 0, bpm = song_bpm, measure = 1, diff = 0;
	bool changed = false, skip = false;
	std::vector<double> a, b;
	std::vector<Item> items;	// 1小節分
	auto drop = [&]() {
		const double ms = (cut - mark) * 1000.0;
		mark = cut = mark + trunc(ms + (ms < 0 ? -1e-6 : 1e-6)) / 1000.0;
	};
	auto step = [&](double len) { plain += len; cut += len; };
	for (size_t j = from; j < lines.size(); j++) {
		const std::string t = trim(strip_comment(lines[j]));
		if (t.empty()) continue;
		if (is_end_line(t)) break;
		if (t[0] == '#') {
			// 分岐は普通譜面だけを見る
			if (t == "#E" || t == "#M") skip = true;
			else if (t == "#N" || t.compare(0, 7, "#BRANCH") == 0) skip = false;
			if (!skip && (t.compare(0, 10, "#BPMCHANGE") == 0 || t.compare(0, 8, "#MEASURE") == 0 || t.compare(0, 6, "#DELAY") == 0)) items.push_back({ 0, t });
			continue;
		}
		if (skip || (!isdigit((unsigned char)t[0]) && t.find(':') != std::string::npos)) continue;
		for (char c : t) {
			if (c != ',') {
				if (isalnum((unsigned char)c)) items.push_back({ c, std::string() });
				continue;
			}
			int count = 0;
			for (const Item& it : items) if (it.note) count++;
			for (const Item& it : items) {
				if (it.note) {
					if (strchr("1234AB", it.note) && (a.empty() || fabs(plain - a.back()) > 1e-9)) {
						a.push_back(plain); b.push_back(cut);
						diff = std::max(diff, fabs(plain - cut));
					}
					step(240.0 / bpm * measure / count);
				}
				else if (it.cmd[1] == 'B') {
					const double v = parse_double(trim(it.cmd.substr(10)), 0);
					if (isfinite(v) && fabs(v) > 1e-6 && fabs(v) < 1e18) { drop(); changed = true; bpm = v; }
				}
				else if (it.cmd[1] == 'M') {
					const size_t slash = it.cmd.find('/');
					const double d = slash == std::string::npos ? 0 : parse_double(it.cmd.substr(slash + 1), 0);
					if (d != 0) measure = parse_double(it.cmd.substr(8, slash - 8), 0) / d;
				}
				else {
					const double v = parse_double(trim(it.cmd.substr(6)), 0);
					if (v > -3600 && v < 3600) { plain += v; cut += trunc(v * 1000.0 + (v < 0 ? -1e-6 : 1e-6)) / 1000.0; }
				}
			}
			if (count == 0) step(240.0 / bpm * measure);
			if (changed) { drop(); changed = false; }
			items.clear();
		}
	}
	if (a.size() < 30 || diff < 0.015 || !isfinite(diff)) return 0;
	double beat = fabs(song_bpm);
	if (!(beat > 1e-6)) beat = 120;
	while (beat > 400) beat /= beat > 4000 ? 10 : 2;
	while (beat < 60) beat *= 2;
	const double fa = beat_fit(a, beat), fb = beat_fit(b, beat);
	if (fb > fa + 0.05 || (diff > 0.14 && std::max(fa, fb) < 0.45 && fb > fa - 0.035)) return 1;
	return fa > fb + 0.15 ? -1 : 0;
}

// COMPAT: の無い譜面が、どのプレイヤーの動きに合わせて作られているかを、書き方から決める(COMPAT と同じ値。0 = ふつう)。
// ふつうの譜面を優先し、はっきりしない時は 0 にする
// 次郎1: #BPMCHANGE の所で 1/1000 秒より下が捨てられるので、その分を足し戻す「#DELAY 0.001」がたくさん入っている。
//        負の BPM と 100 小節分を超える拍子で、時間を大きく巻き戻す仕掛けも使われる
//        どちらも無くても、#HBSCROLL で極端な BPM を何度も使うギミック譜面は、曲の拍に合う方を選ぶ(cut_fits)
// 次郎2: 縦や斜めに流す #SCROLL(i)と、負の #DELAY を組み合わせる
static int jiro_timing(const std::vector<std::string>& lines, size_t from, double song_bpm, bool hbscroll, bool& gimmick) {
	int tiny = 0, bpm = 0, minus = 0, extreme = 0, vert = 0, back = 0;
	double measure = 0;
	for (size_t j = from; j < lines.size(); j++) {
		const std::string t = trim(lines[j]);
		if (t.empty() || t[0] != '#') continue;
		if (is_end_line(t)) break;
		if (t.compare(0, 9, "#HBSCROLL") == 0 || t.compare(0, 9, "#BMSCROLL") == 0) hbscroll = true;
		else if (t.compare(0, 10, "#BPMCHANGE") == 0) {
			const double v = parse_double(trim(strip_comment(t.substr(10))), 0);
			bpm++;
			if (v < 0) minus++;
			if (v < 20 || v > 1000) extreme++;
		}
		else if (t.compare(0, 8, "#MEASURE") == 0) {
			const std::string a = trim(strip_comment(t.substr(8)));
			const size_t slash = a.find('/');
			const double b = slash == std::string::npos ? 0 : parse_double(a.substr(slash + 1), 0);
			if (b != 0) measure = std::max(measure, fabs(parse_double(a.substr(0, slash), 0) / b));
		}
		else if (t.compare(0, 7, "#SCROLL") == 0) { if (strip_comment(t.substr(7)).find('i') != std::string::npos) vert++; }
		else if (t.compare(0, 6, "#DELAY") == 0) {
			const double v = parse_double(trim(strip_comment(t.substr(6))), 0);
			if (fabs(v - 0.001) < 1e-7) tiny++;
			if (v < 0) back++;
		}
	}
	if (vert > 0) return vert >= 10 && back >= 5 ? 2 : 0;
	gimmick = hbscroll && extreme >= 20;
	if ((tiny >= 10 && bpm >= tiny) || (minus >= 10 && measure >= 100)) return cut_fits(lines, from, song_bpm) >= 0 ? 1 : 0;
	return gimmick && cut_fits(lines, from, song_bpm) > 0 ? 1 : 0;
}

// 叩く時刻に判定枠からはずれている音符の数(拍で動く音符だけ)。時間を巻き戻す仕掛けを、書いた物とは違うプレイヤーの動きで再生すると増える。
// 時刻が重なる所では、後に書いた BPM が使われる(game.cpp の update_tempo と同じ)
static int count_off(const Chart& chart) {
	const std::vector<TempoPoint>& tp = chart.tempo;
	std::vector<std::pair<double, size_t>> start;	// 効き始める時刻と番号
	for (size_t i = 0; i < tp.size(); i++) if (tp[i].branch == BRANCH_COMMON || tp[i].branch == BRANCH_N) start.push_back({ tp[i].time - tp[i].back, i });
	std::vector<std::pair<double, size_t>> hit;
	for (size_t i = 0; i < chart.notes.size(); i++) {
		const Note& n = chart.notes[i];
		if (n.smode != SCROLL_NORMAL && (n.branch == BRANCH_COMMON || n.branch == BRANCH_N) && !(n.flags & NF_NOPLAY) &&
			(n.type == NOTE_DON || n.type == NOTE_KATSU || n.type == NOTE_BIG_DON || n.type == NOTE_BIG_KATSU)) hit.push_back({ n.time, i });
	}
	std::sort(start.begin(), start.end());
	std::sort(hit.begin(), hit.end());
	std::vector<size_t> heap;	// 今効いている物。いちばん後に書いた物が先頭
	size_t k = 0;
	int off = 0;
	for (const std::pair<double, size_t>& h : hit) {
		const double t = h.first;
		while (k < start.size() && start[k].first <= t) { heap.push_back(start[k++].second); std::push_heap(heap.begin(), heap.end()); }
		while (!heap.empty() && tp[heap.front()].time + tp[heap.front()].fwd <= t) { std::pop_heap(heap.begin(), heap.end()); heap.pop_back(); }
		if (heap.empty()) continue;
		const TempoPoint& p = tp[heap.front()];
		const Note& n = chart.notes[h.second];
		if (fabs((n.beat - p.beat - (t - p.time) * p.bpm / 15.0 * p.hs_re) * n.bms_speed) > 8) off++;
	}
	return off;
}

// 次郎は音符を書いた順に判定し、先に書いた音符がまだ来ていない間は、後に書いた音符が判定の所へ来ても叩けない。
// 主な譜面を書き終えてから時間を巻き戻して重ねた飾りの音符に、印を付ける
static void mark_late_written(Chart& chart) {
	const double HIT = 0.15, TAIL = 0.5;	// これより遅れる音符は叩けない。飾りの列が、主な譜面の終わりを少しだけ越えることがある
	std::vector<Note*> order;
	for (Note& n : chart.notes) if (!(n.flags & NF_NOPLAY)) order.push_back(&n);
	std::sort(order.begin(), order.end(), [](const Note* a, const Note* b) { return a->def < b->def; });
	double top[4] = { -1e18, -1e18, -1e18, -1e18 };
	double wall = -1e18;
	size_t head = order.size();		// 今の飾りの列の始まり
	for (size_t i = 0; i < order.size(); i++) {
		Note& n = *order[i];
		if (n.type > NOTE_BIG_KATSU || n.branch > 3) continue;
		const double lim = n.branch == BRANCH_COMMON ? std::min(top[1], std::min(top[2], top[3])) : top[n.branch];
		if (n.time < lim - HIT) {
			if (lim > wall + TAIL || head == order.size()) head = i;
			wall = std::max(wall, lim);
			n.flags |= NF_FAR;
			continue;
		}
		if (n.time > wall + TAIL) head = order.size();
		if (n.branch == BRANCH_COMMON) for (double& v : top) v = std::max(v, n.time);
		else top[n.branch] = std::max(top[n.branch], n.time);
	}
	for (size_t i = head; i < order.size(); i++) if (order[i]->time < wall + TAIL) order[i]->flags |= NF_FAR;
}

// 演奏が終わってから何分も後に置かれた音符に印を付ける。拍で動く方式で拍を大きく巻き戻し、演奏中の画面に絵として出す仕掛け。
// 叩くことはできないので、数・点数・譜面の長さには入れない
static void mark_far_notes(Chart& chart) {
	const double GAP = 300;
	double end = -1e18;
	bool far_away = false;
	// 時間を大きく巻き戻して、始まりよりずっと前に置いた飾りの音符。ここから始めると長く待たされるので、数に入れずに流すだけにする
	const double begin = chart.rewind && chart.has_first_bar ? chart.first_bar_time - 10 : -1e18;
	for (Note& n : chart.notes) {
		if (n.time < begin) { n.flags |= NF_FAR; continue; }
		if (!far_away && end > -1e17 && n.time > end + GAP) {
			far_away = true;
			chart.end_time = std::min(chart.end_time, end + 1.0);
		}
		if (far_away) n.flags |= NF_FAR;
		else end = std::max(end, std::max(n.time, n.end_time));
	}
}

bool tja_load_text(const SongEntry& song, std::string& text, int course, const ChartOption& opt, Chart& chart) {

	std::string title_loc, sub_loc, title_loc2, sub_loc2;
	bool has_sub_loc = false, has_sub_loc2 = false, sub_hide = false;
	const std::string loc_title = tja_title_key(), loc_sub = tja_subtitle_key();
	const std::string loc_title2 = tja_title_key(true), loc_sub2 = tja_subtitle_key(true);
	std::vector<std::string> lyric_files;
	chart = Chart();
	chart.title = song.title;
	chart.subtitle.clear();
	chart.wave = song.wave;
	chart.bpm = 120;
	chart.offset = 0;
	chart.songvol = 100;
	chart.sevol = 100;
	chart.scoreinit = -1;
	chart.scorediff = -1;
	chart.scoremode = 2;		// SCOREMODE が無い時は TJAPlayer3 の既定(2)
	chart.course = course;
	chart.level = song.level[course];
	chart.level_icon = song.level_icon[course];
	chart.has_branch = false;
	chart.hidden_branch = false;
	chart.scroll_mode = SCROLL_NORMAL;
	chart.gauge_incr = GAUGEINCR_NORMAL;
	chart.headscroll = 1.0;
	chart.life = 0;
	chart.maker = song.maker;
	if (course >= 0 && course < COURSE_NUM) chart.designer = song.designer[course];

	std::vector<std::string> lines;
	split_lines(text, lines);
	text.clear();

	// 読む譜面を決める
	//   1P: 1人用の "#START" を優先し、無ければ "#START P1"(STYLE:Double の譜面の1P側)
	//   2P: "#START P2"(STYLE:Double の譜面の2P側)を優先し、無ければ 1P と同じ
	size_t target = (size_t)-1;
	{
		int cur = COURSE_ONI, best = 1 << 30;
		bool in_chart = false;
		for (size_t i = 0; i < lines.size(); i++) {
			const std::string line = trim(lines[i]);
			if (line.empty()) continue;
			std::string up;
			if (is_start_line(line, &up)) {
				if (!in_chart && cur == course) {
					int p = start_player(up);
					int rank = p == 0 ? 1 : p == 1 ? 2 : 3 + p;
					if (opt.player == 2 && p == 2) rank = 0;
					if (opt.start >= 0) rank = p == opt.start ? -1 : rank;
					if (rank < best) { best = rank; target = i; }
				}
				in_chart = true;
				continue;
			}
			if (is_end_line(line)) { in_chart = false; continue; }
			if (in_chart) continue;
			std::string key, value;
			if (split_header(line, key, value) && key == "COURSE") cur = tja_parse_course(strip_comment(value));
		}
	}
	if (target == (size_t)-1) return false;

	int cur_course = COURSE_ONI;
	std::vector<int> balloons[4];
	int balloon_def[4] = { 0, 0, 0, 0 };	// 0 = 無い、1 = ある、2 = #START のすぐ前にある
	int scoreinit = -1, scorediff = -1;
	bool in_other_chart = false, found = false, seen_course = false;
	bool newer = false;		// 次郎には無いヘッダーがある

	for (size_t i = 0; i < lines.size() && !found; i++) {

		const std::string line = trim(lines[i]);
		if (line.empty()) continue;

		if (line[0] == '#') {
			std::string t = to_upper(trim(strip_comment(line)));
			if (t.compare(0, 6, "#START") == 0) {

				if (i != target) {
					in_other_chart = true;
					continue;
				}
				chart.scoreinit = scoreinit;
				chart.scorediff = scorediff;

				// 譜面の中に書かれた風船の数も使う(OpenTaiko)
				for (size_t j = i + 1; j < lines.size(); j++) {
					if (is_end_line(trim(lines[j]))) break;
					std::string k2, v2;
					const std::string l2 = trim(lines[j]);
					if (l2.compare(0, 7, "BALLOON") != 0 || !split_header(l2, k2, v2)) continue;
					int b2 = k2 == "BALLOON" ? 0 : k2 == "BALLOONNOR" ? BRANCH_N : k2 == "BALLOONEXP" ? BRANCH_E : k2 == "BALLOONMAS" ? BRANCH_M : -1;
					if (b2 >= 0) { balloons[b2] = parse_balloon_list(v2); balloon_def[b2] = 2; }
				}
				bool gimmick = false;
				if (opt.compat != 0) chart.compat = opt.compat <= 2 ? opt.compat : -1;	// 設定で決めている時は、譜面の COMPAT: よりも優先する
				else if (chart.compat == 0 && !newer) chart.compat = jiro_timing(lines, i + 1, chart.bpm, chart.scroll_mode != SCROLL_NORMAL, gimmick);
				Chart head;		// 読み直す時のための、譜面を読む前の状態
				if (gimmick && chart.compat == 0) head = chart;
				else gimmick = false;
				for (;;) {
					ChartParser parser(chart, opt, balloons, balloon_def);
					parser.jiro2 = chart.compat == 2 && !has_command(lines, i + 1, { "#HISPEED", "#NEXTSONG" }) && !tempo_in_branch(lines, i + 1);
					for (size_t j = i + 1; j < lines.size(); j++) {
						if (parser.line(lines[j])) break;
					}
					parser.finish();
					// ギミック譜面で、ふつうの動きでは判定枠に来ない音符がある時は、次郎の動きで読み直す
					if (!gimmick || count_off(chart) < 5) break;
					gimmick = false;
					chart = head;
					chart.compat = 1;
				}
				found = true;
			}
			else if (t.compare(0, 4, "#END") == 0) {
				in_other_chart = false;
				for (int b = 0; b < 4; b++) if (balloon_def[b]) balloon_def[b] = 1;
			}
			else if (!in_other_chart && (cur_course == course || !seen_course)) {
				// 譜面の前に置く命令(TJAPlayer3 はコースの範囲で読む)
				if (t == "#BMSCROLL") chart.scroll_mode = SCROLL_BM;
				else if (t == "#HBSCROLL") chart.scroll_mode = SCROLL_HB;
				else if (t == "#NMSCROLL") chart.scroll_mode = SCROLL_NORMAL;
			}
			continue;
		}
		if (in_other_chart) continue;

		std::string key, value;
		if (!split_header(line, key, value)) continue;
		if (newer_header(key) && !trim(value).empty()) newer = true;

		// ほかのコースに書いた 風船の数・配点・ライフなどは使わない(COURSE: より前に書いたものは全部のコースに効く)
		const bool mine = !seen_course || cur_course == course;
		if (!mine && (key.compare(0, 7, "BALLOON") == 0 || key.compare(0, 5, "SCORE") == 0 || key == "LIFE" || key == "HIDDENBRANCH")) continue;
		if (key == "STYLE" || key == "COURSE") for (int b = 0; b < 4; b++) if (balloon_def[b]) balloon_def[b] = 1;

		if (key == "TITLE") chart.title = trim(value);
		else if (key == "SUBTITLE") { chart.subtitle = trim(value); sub_hide = chart.subtitle.compare(0, 2, "--") == 0; }	// "--" 付きは演奏画面で非表示にするため加工しない
		else if (key == loc_title) { std::string v = trim(value); if (!v.empty()) title_loc = v; }
		else if (key == loc_sub) { sub_loc = trim(value); has_sub_loc = true; }
		else if (!loc_title2.empty() && key == loc_title2) { std::string v = trim(value); if (!v.empty()) title_loc2 = v; }
		else if (!loc_title2.empty() && key == loc_sub2) { sub_loc2 = trim(value); has_sub_loc2 = true; }
		else if (key == "LYRICS" || key == "LYRICFILE") {	// OpenTaiko: 歌詞ファイル(.lrc / .vtt)。段位道場では曲ごとにカンマで並べる
			std::vector<std::string> fs = split(strip_comment(value), ',');
			for (size_t k = 0; k < fs.size(); k++) lyric_files.push_back(trim(fs[k]));
		}
		else if (key == "COMPAT") {	// OpenTaiko(jiro1 / jiro2 / tmg / tjap3 / oos)
			const std::string v = to_upper(trim(strip_comment(value)));
			chart.compat = v == "JIRO1" ? 1 : v == "JIRO2" ? 2 : -1;
		}
		else if (key == "WAVE") chart.wave = trim(strip_comment(value));
		else if (key == "MAKER") chart.maker = trim(strip_comment(value));
		else if (key.compare(0, 13, "NOTESDESIGNER") == 0) {
			if (seen_course ? cur_course == course : (course < 5 && key == "NOTESDESIGNER" + std::to_string(course))) chart.designer = trim(strip_comment(value));
		}
		else if (key == "BPM") {
			std::string v = strip_comment(value);
			for (size_t k = 0; k < v.size(); k++) if (v[k] == ',') v[k] = '.';	// "120,5" も読む(TJAPlayer3)
			double b = parse_double(v, -1);
			if (b > 0) chart.bpm = b;
		}
		else if (key == "OFFSET") chart.offset = parse_double(strip_comment(value), 0);
		else if (key == "SONGVOL") chart.songvol = parse_int(strip_comment(value), 100);
		else if (key == "SEVOL") chart.sevol = parse_int(strip_comment(value), 100);
		else if (key == "LIFE") { int v = parse_int(strip_comment(value), 0); chart.life = v > 0 && v < 1000 ? v : 0; }
		else if (key == "SCOREMODE") chart.scoremode = parse_int(strip_comment(value), 2);
		else if (key == "COURSE") { cur_course = tja_parse_course(strip_comment(value)); seen_course = true; }
		else if (key == "LEVEL") { if (cur_course == course) { chart.level = (int)parse_double(strip_comment(value), chart.level); chart.level_icon = tja_level_icon(strip_comment(value)); } }
		else if (key == "BALLOON") { balloons[0] = parse_balloon_list(value); balloon_def[0] = 2; }
		else if (key == "BALLOONNOR") { balloons[BRANCH_N] = parse_balloon_list(value); balloon_def[BRANCH_N] = 2; }
		else if (key == "BALLOONEXP") { balloons[BRANCH_E] = parse_balloon_list(value); balloon_def[BRANCH_E] = 2; }
		else if (key == "BALLOONMAS") { balloons[BRANCH_M] = parse_balloon_list(value); balloon_def[BRANCH_M] = 2; }
		else if (key == "SCOREINIT") parse_score_value(split(strip_comment(value), ',')[0], scoreinit);	// 2つ目の値は OpenTaiko でも使わない
		else if (key == "SCOREDIFF") parse_score_value(strip_comment(value), scorediff);
		else if (key == "BGIMAGE") chart.bgimage = trim(strip_comment(value));
		else if (key == "BGIMG") chart.bgimg = trim(strip_comment(value));
		else if (key == "HEADSCROLL") {
			double v = parse_double(strip_comment(value), 1.0);
			if (fabs(v) < 10000) chart.headscroll = v;
		}
		else if (key == "HIDDENBRANCH") { if (!trim(strip_comment(value)).empty()) chart.hidden_branch = true; }
		else if (key.size() == 5 && key.compare(0, 4, "EXAM") == 0 && key[4] >= '1' && key[4] <= '7') {
			if (cur_course == course || !seen_course) {
				unsigned idx = key[4] - '1';
				DanExam e;
				if (parse_exam(value, e)) {
					if (chart.exams.size() <= idx) chart.exams.resize(idx + 1, DanExam{ -1, 0, 0, false, -1 });
					chart.exams[idx] = e;
				}
			}
		}
		else if (key == "TOTAL") {	// 太鼓さん次郎: 全部良で叩いた時の魂ゲージの増え方の合計(BMS の #TOTAL と同じく、満タンが 100)
			std::string v = trim(strip_comment(value));
			chart.total = v.empty() ? -1 : parse_double(v, -1);
		}
		else if (key == "GAUGEINCR") { if (!trim(strip_comment(value)).empty()) chart.gauge_incr = parse_gauge_incr(strip_comment(value)); }
	}

	if (!found) return false;

	// 抜けている番号の条件は使わない
	for (size_t i = 0; i < chart.exams.size();) {
		if (chart.exams[i].type < 0) chart.exams.erase(chart.exams.begin() + i);
		else i++;
	}
	if (!chart.dan.empty()) chart.wave.clear();	// 段位道場は WAVE ではなく #NEXTSONG の音源を鳴らす

	if (chart.scoremode < 0 || chart.scoremode > 3) chart.scoremode = 2;
	if (chart.scoremode == 3) chart.scoremode = 2;	// TJAPlayer3 v1.4.0 以降は 3 を 2 と同じに扱う
	if (chart.songvol < 0) chart.songvol = 0;
	if (chart.songvol > 500) chart.songvol = 500;
	if (chart.sevol < 0) chart.sevol = 0;
	if (chart.sevol > 500) chart.sevol = 500;

	// 時刻を「音源の再生位置」基準に変換(OFFSETが負なら音源の途中から譜面が始まる)
	double shift = -(chart.offset + opt.offset);
	for (size_t i = 0; i < chart.notes.size(); i++) {
		chart.notes[i].time += shift;
		chart.notes[i].end_time += shift;
	}
	for (size_t i = 0; i < chart.bars.size(); i++) { chart.bars[i].time += shift; chart.bars[i].from += shift; chart.bars[i].until += shift; }
	for (MeasureMark& m : chart.measures) m.time += shift;
	for (double& s : chart.step_time) s += shift;
	chart.end_time += shift;
	for (size_t i = 0; i < chart.events.size(); i++) chart.events[i].time += shift;
	for (size_t i = 0; i < chart.branches.size(); i++) {
		chart.branches[i].judge_time += shift;
		chart.branches[i].start_time += shift;
	}
	for (size_t i = 0; i < chart.tempo.size(); i++) { chart.tempo[i].time += shift; chart.tempo[i].next_time += shift; }
	for (BeatShift& x : chart.shifts) { x.start += shift; x.end += shift; x.from += shift; }
	for (size_t i = 0; i < chart.jpos.size(); i++) chart.jpos[i].time += shift;
	for (size_t i = 0; i < chart.lyrics.size(); i++) chart.lyrics[i].time += shift;
	// 段位道場の幕も音符と一緒にずらす(音源を鳴らし始める時刻はそのまま。前の曲を小さくして次の音源を開く間は空けておく)
	for (size_t i = 0; i < chart.dan.size(); i++) chart.dan[i].curtain_time = std::min(chart.dan[i].curtain_time + shift, chart.dan[i].start_time - 1.2);

	if (!title_loc.empty()) chart.title = title_loc;
	else if (!title_loc2.empty()) chart.title = title_loc2;
	if (has_sub_loc) chart.subtitle = sub_loc;
	else if (has_sub_loc2) chart.subtitle = sub_loc2;
	// SUBTITLE: が "--" 付きなら、言語別の副題(SUBTITLEJA など)に "--" が無くても演奏画面では隠す
	if (sub_hide && !chart.subtitle.empty() && chart.subtitle.compare(0, 2, "--") != 0) chart.subtitle = "--" + strip_subtitle_prefix(chart.subtitle);

	// 歌詞ファイル。読めた時は #LYRIC の代わりに使う(OpenTaiko と同じ)。時刻は音源の再生位置なのでずらさない(段位道場は曲の始まりから)
	{
		std::vector<Lyric> fl;
		for (size_t k = 0; k < lyric_files.size(); k++) {
			double base = chart.dan.empty() ? 0.0 : (k < chart.dan.size() ? chart.dan[k].start_time : -1.0);
			if (base < 0) break;
			if (!lyric_files[k].empty()) load_lyric_file(path_join(song.dir, lyric_files[k]), base, fl);
		}
		if (!fl.empty()) chart.lyrics.swap(fl);
	}

	{	// 時間が巻き戻る所があるか(隣り合う BPM の範囲が重なるか)
		std::vector<TempoPoint>& tp = chart.tempo;
		for (size_t i = 0; i < tp.size() && !chart.rewind; i++) chart.rewind = tp[i].back > 1e-6 || (i + 1 < tp.size() && tp[i + 1].branch == tp[i].branch && tp[i + 1].time < tp[i].time + tp[i].fwd - 1e-6);
	}
	chart.has_first_bar = !chart.bars.empty();
	if (chart.has_first_bar) {
		chart.first_bar_time = chart.bars[0].time;
		chart.first_bar_speed = chart.bars[0].speed;
	}
	std::stable_sort(chart.notes.begin(), chart.notes.end(), note_time_less);
	assign_senotes(chart);
	mark_far_notes(chart);
	if (chart.compat == 1 && chart.rewind) mark_late_written(chart);
	std::stable_sort(chart.bars.begin(), chart.bars.end(), bar_time_less);
	std::stable_sort(chart.events.begin(), chart.events.end(), event_time_less);
	std::stable_sort(chart.branches.begin(), chart.branches.end(), branch_time_less);
	std::stable_sort(chart.tempo.begin(), chart.tempo.end(), [](const TempoPoint& a, const TempoPoint& b) { return a.time < b.time; });
	{	// 譜面のどこかで拍で動く方式を使っているか(表示の見積もり用)
		bool beat_mode = false;
		for (size_t i = 0; i < chart.notes.size() && !beat_mode; i++) beat_mode = chart.notes[i].smode != SCROLL_NORMAL;
		for (size_t i = 0; i < chart.bars.size() && !beat_mode; i++) beat_mode = chart.bars[i].smode != SCROLL_NORMAL;
		if (beat_mode) { if (chart.scroll_mode == SCROLL_NORMAL) chart.scroll_mode = SCROLL_HB; }
		else chart.scroll_mode = SCROLL_NORMAL;
	}
	std::stable_sort(chart.jpos.begin(), chart.jpos.end(), [](const JposMove& a, const JposMove& b) { return a.time < b.time; });
	std::stable_sort(chart.lyrics.begin(), chart.lyrics.end(), [](const Lyric& a, const Lyric& b) { return a.time < b.time; });

	tja_finalize(chart, opt);
	return true;
}

void tja_finalize(Chart& chart, const ChartOption& opt) {

	chart.first_time = 0;
	chart.first_speed = (float)(NOTES_AREA * chart.bpm * opt.speed / 240.0);
	bool has_first = false;
	if (chart.has_first_bar) {		// 時間を巻き戻した所の小節線から始めると、長く待たされるので
		chart.first_time = chart.first_bar_time;
		chart.first_speed = chart.first_bar_speed;
		has_first = true;
	}
	else if (!chart.bars.empty()) {
		chart.first_time = chart.bars[0].time;
		chart.first_speed = chart.bars[0].speed;
		has_first = true;
	}
	size_t top = 0;
	while (top + 1 < chart.notes.size() && (chart.notes[top].flags & NF_FAR)) top++;
	if (!chart.notes.empty() && (!has_first || chart.notes[top].time < chart.first_time)) {
		chart.first_time = chart.notes[top].time;
		chart.first_speed = chart.notes[top].speed;
	}

	chart.last_time = chart.first_time;
	for (size_t i = 0; i < chart.notes.size(); i++) {
		if (chart.notes[i].flags & NF_FAR) continue;
		double e = chart.notes[i].end_time > chart.notes[i].time ? chart.notes[i].end_time : chart.notes[i].time;
		if (e > chart.last_time) chart.last_time = e;
	}
}

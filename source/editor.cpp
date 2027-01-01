#include "editor.h"
#include "draw.h"
#include "ui.h"
#include "audio.h"
#include "option.h"
#include "util.h"
#include "noteskin.h"
#include <algorithm>
#include <functional>
#include <memory>
#include <math.h>
#include <string.h>
#include <dirent.h>

#define CHART_MAX (4 * 1024 * 1024)
#define UNDO_MAX 60
#define STEP_MAX 1920		// 1 小節に書ける文字数の上限(命令の細かい譜面でも足りる)
#define BRANCH_COLORS { UI_PANEL_LINE, 0x7A84B8, 0x2F8FC8, 0xC04A9A }

static const char* T(const char* ja, const char* en) { return g_opt.lang == LANG_JP ? ja : en; }

// ---------------------------------------------------------------- 譜面の中身

// 小節の中の命令。step: notes の何文字目の前にあるか(notes の長さと同じなら最後)
struct EdCmd { int step; std::string text; };

struct EdMeasure {
	std::string raw;			// 書かれていた文字(',' と、その後の改行まで)
	bool edited = false;		// 書き換えた(raw を使わず、作り直して書く)
	std::string notes;
	std::vector<EdCmd> cmds;	// 命令・コメント・譜面の中のヘッダ
	std::vector<int> balloon;	// 数だけ叩く音符の数(notes に出てくる順)
	std::string after;			// ',' の後のコメント
	bool starts_line = false;	// raw が命令から始まる(行の頭に置かないと読めない)
};
typedef std::shared_ptr<EdMeasure> MP;

static inline bool is_count_char(char c) { return c == '7' || c == '9' || c == 'D' || c == 'P'; }	// 風船・くす玉・導火線・でんでん太鼓
static inline bool is_roll_char(char c) { return c == '5' || c == '6' || c == 'H' || c == 'I' || is_count_char(c); }

struct CourseRef { int course, player; std::string label; };

struct Snap {
	std::vector<MP> ms;
	std::shared_ptr<std::string> head, tail;
	int cur, rev;
	int course, player;
	std::vector<int> bal0[4];
	bool bal_split;
	std::vector<CourseRef> courses;
};

static struct Editor {
	bool open;
	SongEntry song;
	bool bom, sjis;
	std::string nl;
	std::string original;			// 開いた時のファイルの中身(初めて保存する時に .bak に残す)
	bool backed_up;
	int course, player;
	std::shared_ptr<std::string> head, tail;	// 譜面(#START の次の行〜#END の前)の前と後ろ
	std::vector<MP> ms;				// 最後の 1 つは、最後の ',' の後ろ(命令だけ。音符を置くと小節になる)
	std::vector<int> bal0[4];		// 開いた時の風船の数(変わった時だけ BALLOON: を書き直す)
	bool bal_split;					// 分岐ごとの BALLOONNOR / EXP / MAS を使う譜面
	std::vector<CourseRef> courses;

	int m, cell, div;				// カーソル
	char tool;						// 選んでいる音符('0' = 消す)
	bool pending;					// 連打の終わりを待っている
	int pend_m; double pend_pos;
	int sel;						// 選択の片方の端(-1 = 選んでいない。もう片方は m)
	std::vector<MP> clip;
	std::vector<Snap> undo, redo;
	int rev, rev_next, saved_rev;
	bool test_auto, metronome;
	double speed;
	std::string toast; double toast_until;
} E;

static std::vector<SongEntry> g_saved;

// テキスト編集。ファイル全体を行に分けて持ち、譜面の画面に戻る時・再生する時・保存する時に読み直す
struct TxLine {
	std::string s;
	uint8_t nl;		// 行の終わり: 0 なし(最後の行だけ)、1 LF、2 CRLF、3 CR
	bool operator==(const TxLine& o) const { return nl == o.nl && s == o.s; }
};
struct TxOp {			// at 行目からの del を ins に置き換えた
	int at;
	std::vector<TxLine> del, ins;
	int line0, col0, line1, col1;	// 前と後のカーソル
	int rev0, rev1;
	bool typing;		// 続けて打った文字は、1 回で元に戻す
};
struct TxPos { size_t off; int line, col; };
static struct TextEdit {
	bool on;
	std::vector<TxLine> ln;		// 1 行以上ある
	int cur, col;				// カーソル(行と、行の中のバイト位置)
	int top;					// 表示の始まりの行
	int hs[2], hline;			// カーソルの行(hline)の、描き始めるバイト位置(上画面・下画面)
	int sel;					// 選択の片方の端(-1 = 選んでいない)
	std::vector<TxOp> undo, redo;
	int rev, rev_next, base;	// base: 最後に読み直した時の rev
	size_t b0, b1;				// 編集中のコースの譜面の範囲と、小節の始まり(base の時のもの)
	std::vector<TxPos> ms;
	std::vector<std::string> clip;
	int kb_a, kb_b;				// キーボードで直している範囲
} TX;
static int g_tx_gen = 0;		// 開くたびに変わる番号
static bool tx_dirty() { return TX.on && TX.rev != TX.base; }
static std::string tx_text();

static void toast(const std::string& s) { E.toast = s; E.toast_until = sys_time() + 2.6; }
static bool modified() { return E.rev != E.saved_rev || tx_dirty(); }

// 行の頭が key(大文字)で始まる命令か
static bool cmd_is(const std::string& t, const char* key) {
	const size_t n = strlen(key);
	if (t.size() < n) return false;
	for (size_t i = 0; i < n; i++) if (toupper((unsigned char)t[i]) != key[i]) return false;
	return t.size() == n || !isalpha((unsigned char)t[n]);
}
static std::string cmd_value(const std::string& t) {
	size_t i = 0;
	while (i < t.size() && t[i] != ' ' && t[i] != '\t') i++;
	return trim(strip_comment(t.substr(i)));
}

// ---- 読む

static void next_line(const std::string& s, size_t pos, size_t* end, size_t* next) {
	size_t e = pos;
	while (e < s.size() && s[e] != '\n' && s[e] != '\r') e++;
	size_t n = e;
	if (n < s.size() && s[n] == '\r') n++;
	if (n < s.size() && s[n] == '\n') n++;
	*end = e;
	*next = n;
}
static bool header_line(const std::string& line, std::string* key, std::string* value) {
	const std::string t = trim(line);
	if (t.empty() || t[0] == '#' || t[0] == '/') return false;
	const size_t c = t.find(':');
	if (c == std::string::npos) return false;
	*key = to_upper(trim(t.substr(0, c)));
	*value = trim(t.substr(c + 1));
	return true;
}
static bool is_start(const std::string& line) { return starts_with_ci(trim(line), "#START"); }
static bool is_end(const std::string& line) { return starts_with_ci(trim(line), "#END"); }

static void parse_body(const std::string& body, std::vector<MP>& out) {
	out.clear();
	MP m = std::make_shared<EdMeasure>();
	size_t raw0 = 0;
	auto close = [&](size_t end) {
		m->raw = body.substr(raw0, end - raw0);
		raw0 = end;
		out.push_back(m);
		m = std::make_shared<EdMeasure>();
	};
	auto add_cmd = [&](const std::string& t) {
		if (m->notes.empty() && m->cmds.empty()) m->starts_line = true;
		m->cmds.push_back(EdCmd{ (int)m->notes.size(), t });
	};
	size_t pos = 0;
	while (pos < body.size()) {
		size_t e, n;
		next_line(body, pos, &e, &n);
		const std::string line = body.substr(pos, e - pos);
		const std::string t = trim(strip_comment(line));
		if (t.empty()) {
			const std::string c = trim(line);
			if (!c.empty()) add_cmd(c);		// コメントだけの行
		}
		else if (t[0] == '#' || (!isdigit((unsigned char)t[0]) && t.find(':') != std::string::npos)) add_cmd(trim(line));
		else {
			size_t cm = line.find("//");
			const size_t len = cm == std::string::npos ? line.size() : cm;
			bool closed_at_end = false;
			for (size_t i = 0; i < len; i++) {
				const char c = line[i];
				closed_at_end = false;
				if (c == ',') {
					if (std::none_of(line.begin() + i + 1, line.begin() + len, [](char x) { return x == ',' || isalnum((unsigned char)x); })) {	// 行の最後の小節: 改行と、後ろのコメントまで
						if (cm != std::string::npos) m->after = trim(line.substr(cm));
						close(n);
						closed_at_end = true;
						break;
					}
					close(pos + i + 1);
				}
				else if (isalnum((unsigned char)c)) m->notes += c;
			}
			if (!closed_at_end && cm != std::string::npos) add_cmd(trim(line.substr(cm)));
		}
		pos = n;
	}
	if (!m->notes.empty()) {	// 最後の ',' が書かれていない小節: 書き足して、ふつうの小節にする
		m->edited = true;
		close(body.size());
	}
	close(body.size());		// 最後の ',' の後ろ(空のこともある)
}

// ---- 書く

static std::string measure_text(const EdMeasure& m, bool last) {
	std::string s;
	size_t ci = 0;
	bool line = false;	// 行の途中
	for (int i = 0; i <= (int)m.notes.size(); i++) {
		while (ci < m.cmds.size() && m.cmds[ci].step <= i) {
			if (line) { s += E.nl; line = false; }
			s += m.cmds[ci++].text;
			s += E.nl;
		}
		if (i < (int)m.notes.size()) { s += m.notes[i]; line = true; }
	}
	if (!last) {
		s += ',';
		if (!m.after.empty()) s += " " + m.after;
		s += E.nl;
	}
	else if (line) s += "," + E.nl;
	return s;
}

static bool at_line_start(const std::string& s) { return s.empty() || s.back() == '\n' || s.back() == '\r'; }

static void append_body(std::string& out) {
	for (size_t i = 0; i < E.ms.size(); i++) {
		const EdMeasure& m = *E.ms[i];
		const bool last = i + 1 == E.ms.size();
		const bool cmd_first = m.edited ? !m.cmds.empty() && m.cmds[0].step == 0 : m.starts_line;
		if (cmd_first && !at_line_start(out)) out += E.nl;
		out += m.edited ? measure_text(m, last) : m.raw;
	}
	if (!at_line_start(out)) out += E.nl;	// 次は #END
}

// ---- 風船の数

// 小節ごとの分岐(0 なし、1 普通、2 玄人、3 達人)と、音符の数の並びを作る
static int next_branch(int b, const std::string& t) {
	if (cmd_is(t, "#BRANCHEND") || cmd_is(t, "#BRANCHSTART")) return 0;
	if (cmd_is(t, "#N")) return 1;
	if (cmd_is(t, "#E")) return 2;
	if (cmd_is(t, "#M")) return 3;
	return b;
}
static void balloon_lists(std::vector<int> out[4]) {
	for (int i = 0; i < 4; i++) out[i].clear();
	int b = 0;
	for (const MP& p : E.ms) {
		size_t ci = 0, k = 0;
		for (size_t i = 0; i <= p->notes.size(); i++) {
			while (ci < p->cmds.size() && p->cmds[ci].step <= (int)i) b = next_branch(b, p->cmds[ci++].text);
			if (i >= p->notes.size() || !is_count_char(p->notes[i])) continue;
			const int v = k < p->balloon.size() ? p->balloon[k] : 5;
			k++;
			if (!E.bal_split) out[0].push_back(v);
			else if (b > 0) out[b].push_back(v);
			else for (int j = 1; j < 4; j++) out[j].push_back(v);
		}
	}
}

static const char* const BALLOON_KEYS[4] = { "BALLOON", "BALLOONNOR", "BALLOONEXP", "BALLOONMAS" };
static int balloon_key(const std::string& key) { for (int i = 0; i < 4; i++) if (key == BALLOON_KEYS[i]) return i; return -1; }

// 譜面を読む時と同じ決め方(tja.cpp)で、譜面に出てくる順の数を音符に付ける
static void attach_balloons() {
	std::vector<int> list[4];
	int def[4] = { 0, 0, 0, 0 };
	int cur = COURSE_ONI;
	bool seen = false, in_chart = false;
	auto weaken = [&]() { for (int i = 0; i < 4; i++) if (def[i]) def[i] = 1; };
	const std::string& h = *E.head;
	for (size_t pos = 0, e, n; pos < h.size(); pos = n) {
		next_line(h, pos, &e, &n);
		const std::string line = h.substr(pos, e - pos);
		if (is_start(line)) { in_chart = true; continue; }
		if (is_end(line)) { in_chart = false; weaken(); continue; }
		std::string key, value;
		if (in_chart || !header_line(line, &key, &value)) continue;
		if (key == "COURSE") { cur = tja_parse_course(strip_comment(value)); seen = true; }
		if (key == "COURSE" || key == "STYLE") weaken();
		const int b = balloon_key(key);
		if (b < 0 || (seen && cur != E.course)) continue;
		list[b].clear();
		for (const std::string& v : split(strip_comment(value), ',')) if (!trim(v).empty()) list[b].push_back(parse_int(v, 5));
		def[b] = 2;
	}
	// 譜面の中に書かれたものは、ヘッダに書かれたのと同じ
	for (MP& p : E.ms) for (const EdCmd& c : p->cmds) {
		std::string key, value;
		if (!header_line(c.text, &key, &value)) continue;
		const int b = balloon_key(key);
		if (b < 0) continue;
		list[b].clear();
		for (const std::string& v : split(strip_comment(value), ',')) if (!trim(v).empty()) list[b].push_back(parse_int(v, 5));
		def[b] = 2;
	}
	int mx = 0;
	for (int i = 0; i < 4; i++) mx = std::max(mx, def[i]);
	bool d[4];
	for (int i = 0; i < 4; i++) d[i] = def[i] > 0 && def[i] == mx;
	const bool common = (!d[1] && !d[2] && !d[3]) || (d[1] && d[0]);
	if (!common && d[0]) list[1] = list[0];
	E.bal_split = !common;
	size_t idx[4] = { 0, 0, 0, 0 };
	int b = 0;
	for (MP& p : E.ms) {
		p->balloon.clear();
		size_t ci = 0;
		for (size_t i = 0; i <= p->notes.size(); i++) {
			while (ci < p->cmds.size() && p->cmds[ci].step <= (int)i) b = next_branch(b, p->cmds[ci++].text);
			if (i >= p->notes.size() || !is_count_char(p->notes[i])) continue;
			const int k = common ? 0 : b > 0 ? b : 1;
			int v = idx[k] < list[k].size() ? list[k][idx[k]] : 5;
			if (common || b > 0) idx[k]++;
			else for (int j = 1; j < 4; j++) idx[j]++;
			p->balloon.push_back(v > 0 && v <= 9999 ? v : 5);
		}
	}
	balloon_lists(E.bal0);
}

static std::string balloon_header(const std::vector<int> list[4]) {
	std::string s;
	for (int i = E.bal_split ? 1 : 0; i < (E.bal_split ? 4 : 1); i++) {
		s += std::string(BALLOON_KEYS[i]) + ":";
		for (size_t k = 0; k < list[i].size(); k++) { if (k) s += ','; s += std::to_string(list[i][k]); }
		s += E.nl;
	}
	return s;
}

// 今の内容をファイル全体の文字にする
static std::string compose() {
	std::string head = *E.head, tail = *E.tail;
	std::vector<int> now[4];
	balloon_lists(now);
	bool same = true;
	for (int i = 0; i < 4; i++) if (now[i] != E.bal0[i]) same = false;
	if (!same) {
		// このコースのヘッダにある BALLOON: を、譜面の通りに書き直す(無ければ #START の前に足す)
		std::string out;
		size_t bound = 0, start = 0;
		for (size_t pos = 0, e, n; pos < head.size(); pos = n) {
			next_line(head, pos, &e, &n);
			const std::string line = head.substr(pos, e - pos);
			std::string key, value;
			if (is_end(line) || (header_line(line, &key, &value) && key == "COURSE")) bound = n;
			if (is_start(line)) start = pos;
		}
		out = head.substr(0, bound);
		bool put = false;
		for (size_t pos = bound, e, n; pos < head.size(); pos = n) {
			next_line(head, pos, &e, &n);
			std::string key, value;
			if (pos < start && header_line(head.substr(pos, e - pos), &key, &value) && balloon_key(key) >= 0) {
				if (!put) out += balloon_header(now);
				put = true;
				continue;
			}
			if (pos == start && !put) out += balloon_header(now);
			out += head.substr(pos, n - pos);
		}
		head.swap(out);
		// 同じコースの次の譜面(2 人用の 2P 側など)が、上の BALLOON: を使っていた時は、元の数を書いておく
		bool first = true;
		for (size_t pos = 0, e, n; pos < tail.size(); pos = n) {
			next_line(tail, pos, &e, &n);
			const std::string line = tail.substr(pos, e - pos);
			std::string key, value;
			if (first) { first = false; continue; }		// #END
			if (header_line(line, &key, &value) && (key == "COURSE" || balloon_key(key) >= 0)) break;
			if (is_start(line)) { tail.insert(pos, balloon_header(E.bal0)); break; }
		}
	}
	std::string s;
	s.reserve(head.size() + tail.size() + E.ms.size() * 24);
	s += head;
	append_body(s);
	s += tail;
	return s;
}

// ---- ヘッダ(曲の情報)

// course_key: このコースのヘッダだけを見る(LEVEL など)
static bool header_find(const std::string& h, const char* key, bool course_key, size_t* pos0, size_t* pos1, std::string* value) {
	size_t bound = 0;
	bool in_chart = false, found = false;
	for (size_t pos = 0, e, n; pos < h.size(); pos = n) {
		next_line(h, pos, &e, &n);
		const std::string line = h.substr(pos, e - pos);
		if (is_start(line)) { in_chart = true; continue; }
		if (is_end(line)) { in_chart = false; continue; }
		std::string k, v;
		if (in_chart || !header_line(line, &k, &v)) continue;
		if (k == "COURSE" && course_key) { found = false; bound = n; }
		if (k != key) continue;
		found = true;
		*pos0 = pos; *pos1 = e;
		*value = v;
	}
	(void)bound;
	return found;
}
static std::string header_get(const char* key, bool course_key) {
	size_t a, b;
	std::string v;
	return header_find(*E.head, key, course_key, &a, &b, &v) ? v : std::string();
}
static void header_set(const char* key, bool course_key, const std::string& value) {
	std::string h = *E.head, old;
	size_t a = 0, b = 0;
	if (header_find(h, key, course_key, &a, &b, &old)) h = h.substr(0, a) + key + ":" + value + h.substr(b);
	else {
		// 無ければ、コースのものは COURSE: の次、全体のものは TITLE: の次(どちらも無ければ先頭)に足す
		size_t at = 0;
		if (header_find(h, course_key ? "COURSE" : "TITLE", false, &a, &b, &old)) { size_t e; next_line(h, a, &e, &at); }
		h.insert(at, std::string(key) + ":" + value + E.nl);
	}
	E.head = std::make_shared<std::string>(h);
}

// ---- 小節ごとの状態(表示用)

struct EdState {
	double bpm = 120;
	std::string meas = "4/4";
	double ratio = 1;
	std::string scroll = "1";
	bool gogo = false;
	int branch = 0;
	char roll = 0;			// 続いている連打('0' 以外)
};
static std::vector<EdState> g_st;	// 小節の始まり(先頭の命令の後)の状態
static bool g_st_dirty = true;

static void state_cmd(EdState& s, EdState& snap, const std::string& t) {
	if (t.empty() || t[0] != '#') return;
	if (cmd_is(t, "#BPMCHANGE")) { double v = parse_double(cmd_value(t), 0); if (v != 0) s.bpm = v; }
	else if (cmd_is(t, "#MEASURE")) {
		const std::string v = cmd_value(t);
		const std::vector<std::string> p = split(v, '/');
		double a = p.empty() ? 4 : parse_double(p[0], 4), b = p.size() < 2 ? 1 : parse_double(p[1], 4);
		if (a != 0 && b != 0) { s.meas = v; s.ratio = fabs(a / b); }
	}
	else if (cmd_is(t, "#SCROLL")) s.scroll = cmd_value(t);
	else if (cmd_is(t, "#GOGOSTART")) s.gogo = true;
	else if (cmd_is(t, "#GOGOEND")) s.gogo = false;
	else if (cmd_is(t, "#BRANCHSTART")) { s.branch = 0; snap = s; }
	else if (cmd_is(t, "#N") || cmd_is(t, "#E") || cmd_is(t, "#M")) { const int b = next_branch(0, t); s = snap; s.branch = b; }
	else if (cmd_is(t, "#BRANCHEND")) s.branch = 0;
}
static void refresh_state() {
	if (!g_st_dirty) return;
	g_st_dirty = false;
	g_st.assign(E.ms.size(), EdState());
	EdState s, snap;
	const double b = parse_double(strip_comment(header_get("BPM", false)), 120);
	if (b > 0) s.bpm = b;
	for (size_t i = 0; i < E.ms.size(); i++) {
		const EdMeasure& m = *E.ms[i];
		size_t ci = 0;
		while (ci < m.cmds.size() && m.cmds[ci].step == 0) state_cmd(s, snap, m.cmds[ci++].text);
		g_st[i] = s;
		for (size_t k = 0; k <= m.notes.size(); k++) {
			while (ci < m.cmds.size() && m.cmds[ci].step <= (int)k) state_cmd(s, snap, m.cmds[ci++].text);
			if (k >= m.notes.size()) break;
			const char c = m.notes[k];
			if (is_roll_char(c)) { if (!s.roll) s.roll = c; }
			else if (c != '0') s.roll = 0;
		}
	}
}

// ---------------------------------------------------------------- 編集

static int real_measures() { return (int)E.ms.size() - 1; }	// 最後の 1 つ(',' の後ろ)を除いた数

static Snap snap_now() {
	Snap s = { E.ms, E.head, E.tail, E.m, E.rev, E.course, E.player, {}, E.bal_split, E.courses };
	for (int i = 0; i < 4; i++) s.bal0[i] = E.bal0[i];
	return s;
}
static void push_undo() {
	E.undo.push_back(snap_now());
	if (E.undo.size() > UNDO_MAX) E.undo.erase(E.undo.begin());
	E.redo.clear();
	E.rev = ++E.rev_next;
	g_st_dirty = true;
}
static void clamp_cursor() {
	const int last = (int)E.ms.size() - 1;
	if (E.m > last) E.m = last;
	if (E.m < 0) E.m = 0;
	if (E.cell < 0) E.cell = 0;
	if (E.cell >= E.div) E.cell = E.div - 1;
	if (E.sel > last) E.sel = last;
}
static void step_history(std::vector<Snap>& from, std::vector<Snap>& to) {
	if (from.empty()) { toast(T("これ以上戻せません", "Nothing left")); return; }
	to.push_back(snap_now());
	const Snap s = from.back();
	from.pop_back();
	E.ms = s.ms; E.head = s.head; E.tail = s.tail; E.rev = s.rev; E.m = s.cur;
	E.course = s.course; E.player = s.player; E.bal_split = s.bal_split; E.courses = s.courses;
	for (int i = 0; i < 4; i++) E.bal0[i] = s.bal0[i];
	E.pending = false;
	g_st_dirty = true;
	clamp_cursor();
}

static int gcd_i(int a, int b) { while (b) { int t = a % b; a = b; b = t; } return a; }

// 書き換えるために写しを作って差し替える(元に戻す時のために、前のものは残す)
static EdMeasure& edit_measure(int i) {
	MP p = std::make_shared<EdMeasure>(*E.ms[i]);
	p->edited = true;
	E.ms[i] = p;
	g_st_dirty = true;
	return *p;
}
// 最後の ',' の後ろに音符を置いた時は、そこを小節にして、後ろに空のものを足す
static void ensure_real(int i) {
	if (i != (int)E.ms.size() - 1) return;
	edit_measure(i);
	MP p = std::make_shared<EdMeasure>();
	p->edited = true;
	E.ms.push_back(p);
}

// 1 小節を n 文字に広げる(n は今の長さの倍数)
static void expand(EdMeasure& m, int n) {
	const int o = (int)m.notes.size();
	if (o == n) return;
	std::string s(n, '0');
	if (o > 0) {
		const int k = n / o;
		for (int i = 0; i < o; i++) s[i * k] = m.notes[i];
		for (EdCmd& c : m.cmds) c.step *= k;
	}
	m.notes = s;
}
// 音符と命令の位置を変えずに、短く書けるだけ短くする(4 文字までは残す)
static void reduce(EdMeasure& m) {
	const int n = (int)m.notes.size();
	if (n == 0) return;
	int g = n;
	for (int i = 0; i < n; i++) if (m.notes[i] != '0') g = gcd_i(g, i);
	for (const EdCmd& c : m.cmds) g = gcd_i(g, c.step);
	while (g > 1 && n / g < 4 && n > 4) {	// 1〜3 文字にはしない(4 で割れる所で止める)
		int d = 2;
		while (g % d) d++;
		g /= d;
	}
	if (g <= 1) return;
	std::string s;
	for (int i = 0; i < n; i += g) s += m.notes[i];
	for (EdCmd& c : m.cmds) c.step /= g;
	m.notes = s;
}
static bool make_grid(EdMeasure& m, int div) {		// div 分割の位置に置けるようにする
	const int n = m.notes.empty() ? 1 : (int)m.notes.size();
	const long long l = (long long)n / gcd_i(n, div) * div;
	if (l > STEP_MAX) return false;
	expand(m, (int)l);
	return true;
}
static int count_before(const EdMeasure& m, int idx) {
	int k = 0;
	for (int i = 0; i < idx && i < (int)m.notes.size(); i++) if (is_count_char(m.notes[i])) k++;
	return k;
}
static void set_char(EdMeasure& m, int idx, char c, int count) {
	const int k = count_before(m, idx);
	if (is_count_char(m.notes[idx]) && k < (int)m.balloon.size()) m.balloon.erase(m.balloon.begin() + k);
	m.notes[idx] = c;
	if (is_count_char(c)) m.balloon.insert(m.balloon.begin() + std::min(k, (int)m.balloon.size()), count);
}
// div 分割の cell の位置の文字(その位置に書ける文字が無ければ '0')。idx: 今の notes での位置(-1 = 無い)
static char char_at(const EdMeasure& m, int cell, int div, int* idx = NULL) {
	const int n = (int)m.notes.size();
	if (idx) *idx = -1;
	if (n == 0 || (long long)cell * n % div != 0) return '0';
	const int i = (int)((long long)cell * n / div);
	if (idx) *idx = i;
	return m.notes[i];
}

static bool put_note(int mi, int cell, int div, char c, bool undo = true) {
	if (c == '0') {		// 何も無い所を消しても、履歴に残さない
		const std::string& s = E.ms[mi]->notes;
		const int n = (int)s.size();
		bool any = false;
		for (int i = 0; i < n; i++) if ((long long)i * div >= (long long)cell * n && (long long)i * div < (long long)(cell + 1) * n && s[i] != '0') any = true;
		if (!any) return true;
	}
	if (undo) push_undo();
	ensure_real(mi);
	EdMeasure& m = edit_measure(mi);
	if (c == '0') {		// 消す: マスの中にある細かい音符もまとめて消す
		const int n = (int)m.notes.size();
		for (int i = 0; i < n; i++) if ((long long)i * div >= (long long)cell * n && (long long)i * div < (long long)(cell + 1) * n && m.notes[i] != '0') set_char(m, i, '0', 0);
	}
	else {
		if (!make_grid(m, div)) { toast(T("この小節は、これより細かく分けられません", "This measure cannot be divided further")); return false; }
		set_char(m, (int)((long long)cell * (int)m.notes.size() / div), c, 5);
	}
	reduce(m);
	return true;
}

static bool sel_range(int* a, int* b) {		// 選んでいる小節(選んでいなければ今の小節)。小節の無い所(終わり)なら false
	*a = E.sel < 0 ? E.m : std::min(E.sel, E.m);
	*b = E.sel < 0 ? E.m : std::max(E.sel, E.m);
	if (*b > real_measures() - 1) *b = real_measures() - 1;
	if (*a < 0) *a = 0;
	return *a <= *b;
}
static bool sel_or_toast(int* a, int* b) {
	if (sel_range(a, b)) return true;
	toast(T("ここには小節がありません", "There is no bar here"));
	return false;
}
static void do_copy() {
	int a, b;
	if (!sel_or_toast(&a, &b)) return;
	E.clip.clear();
	for (int i = a; i <= b; i++) E.clip.push_back(E.ms[i]);
	char s[64];
	snprintf(s, sizeof(s), T("%d小節をコピーしました", "Copied %d measure(s)"), (int)E.clip.size());
	toast(s);
}
static MP clone(const MP& p) { MP q = std::make_shared<EdMeasure>(*p); q->edited = true; return q; }
static void do_paste(bool insert) {
	if (E.clip.empty()) { toast(T("コピーした小節がありません", "Nothing has been copied")); return; }
	push_undo();
	int at = std::min(E.m, real_measures());
	if (insert) {
		std::vector<MP> c;
		for (const MP& p : E.clip) c.push_back(clone(p));
		E.ms.insert(E.ms.begin() + at, c.begin(), c.end());
	}
	else for (size_t i = 0; i < E.clip.size(); i++) {		// 上書き: 音符だけを写す(命令はそのまま)
		ensure_real(at + (int)i);
		EdMeasure& m = edit_measure(at + (int)i);
		const EdMeasure& s = *E.clip[i];
		// 貼り付け先の命令の位置を保つため、両方が置ける長さに広げる
		const int n0 = std::max(1, (int)m.notes.size()), n1 = std::max(1, (int)s.notes.size());
		const long long l = (long long)n0 / gcd_i(n0, n1) * n1;
		if (l > STEP_MAX) continue;
		expand(m, (int)l);
		EdMeasure src = s;
		src.cmds.clear();
		expand(src, (int)l);
		m.notes = src.notes;
		m.balloon = src.balloon;
		reduce(m);
	}
	E.sel = -1;
	g_st_dirty = true;
}
static void do_insert(bool after) {
	push_undo();
	int at = std::min(E.m + (after ? 1 : 0), real_measures());
	MP p = std::make_shared<EdMeasure>();
	p->edited = true;
	p->notes = "0";
	E.ms.insert(E.ms.begin() + at, p);
	E.m = at;
	E.sel = -1;
}
static void do_delete() {
	int a, b;
	if (!sel_or_toast(&a, &b)) return;
	push_undo();
	// 命令(BPM・分岐など)は次の小節に残す
	std::vector<EdCmd> keep;
	for (int i = a; i <= b; i++) for (const EdCmd& c : E.ms[i]->cmds) keep.push_back(EdCmd{ 0, c.text });
	E.ms.erase(E.ms.begin() + a, E.ms.begin() + b + 1);
	if (!keep.empty()) {
		EdMeasure& m = edit_measure(a);
		m.cmds.insert(m.cmds.begin(), keep.begin(), keep.end());
	}
	E.m = a;
	E.sel = -1;
	clamp_cursor();
}
static void do_clear() {
	int a, b;
	if (!sel_or_toast(&a, &b)) return;
	push_undo();
	for (int i = a; i <= b; i++) {
		EdMeasure& m = edit_measure(i);
		for (char& c : m.notes) c = '0';
		m.balloon.clear();
		reduce(m);
	}
}
static void do_swap() {		// あべこべ
	int a, b;
	if (!sel_or_toast(&a, &b)) return;
	push_undo();
	for (int i = a; i <= b; i++) {
		EdMeasure& m = edit_measure(i);
		for (char& c : m.notes) c = c == '1' ? '2' : c == '2' ? '1' : c == '3' ? '4' : c == '4' ? '3' : c == 'A' ? 'B' : c == 'B' ? 'A' : c;
	}
}
// 選んだ小節を、普通・玄人・達人の 3 つに分ける(中身は同じものを写す)
static void do_branch() {
	int a, b;
	if (!sel_or_toast(&a, &b)) return;
	refresh_state();
	for (int i = a; i <= b + 1 && i < (int)g_st.size(); i++) if (g_st[i].branch) { toast(T("すでに分岐の中です", "Already inside a branch")); return; }
	push_undo();
	std::vector<MP> src(E.ms.begin() + a, E.ms.begin() + b + 1), out;
	const char* const lab[3] = { "#N", "#E", "#M" };
	for (int k = 0; k < 3; k++) for (size_t i = 0; i < src.size(); i++) {
		MP p = clone(src[i]);
		if (i == 0) {
			std::vector<EdCmd> c;
			if (k == 0) {	// 前からあった先頭の命令は、分岐の前に
				while (!p->cmds.empty() && p->cmds[0].step == 0) { c.push_back(p->cmds[0]); p->cmds.erase(p->cmds.begin()); }
				c.push_back(EdCmd{ 0, "#BRANCHSTART p,75,90" });
			}
			else while (!p->cmds.empty() && p->cmds[0].step == 0) p->cmds.erase(p->cmds.begin());
			c.push_back(EdCmd{ 0, lab[k] });
			p->cmds.insert(p->cmds.begin(), c.begin(), c.end());
		}
		out.push_back(p);
	}
	E.ms.erase(E.ms.begin() + a, E.ms.begin() + b + 1);
	E.ms.insert(E.ms.begin() + a, out.begin(), out.end());
	EdMeasure& m = edit_measure(a + (int)out.size());
	m.cmds.insert(m.cmds.begin(), EdCmd{ 0, "#BRANCHEND" });
	E.m = a;
	E.sel = -1;
	toast(T("分岐を作りました(条件は命令で変えられます)", "Branch created (edit its condition as a command)"));
}

static void add_command(const std::string& text, bool at_start) {
	push_undo();
	EdMeasure* m = &edit_measure(E.m);
	int step = 0;
	if (!at_start && E.cell > 0) {
		ensure_real(E.m);
		m = &edit_measure(E.m);
		if (!make_grid(*m, E.div)) { toast(T("この小節は、これより細かく分けられません", "This measure cannot be divided further")); return; }
		step = (int)((long long)E.cell * (int)m->notes.size() / E.div);
	}
	size_t i = 0;
	while (i < m->cmds.size() && m->cmds[i].step <= step) i++;
	m->cmds.insert(m->cmds.begin() + i, EdCmd{ step, text });
	reduce(*m);
}

// ---------------------------------------------------------------- 開く・保存

static void list_courses(const std::string& text) {
	E.courses.clear();
	int cur = COURSE_ONI;
	bool in_chart = false;
	for (size_t pos = 0, e, n; pos < text.size(); pos = n) {
		next_line(text, pos, &e, &n);
		const std::string line = text.substr(pos, e - pos);
		if (is_start(line)) {
			if (in_chart) continue;
			in_chart = true;
			const std::string u = to_upper(trim(strip_comment(line)));
			const size_t p = u.find('P');
			E.courses.push_back(CourseRef{ cur, p != std::string::npos && p + 1 < u.size() && u[p + 1] >= '1' && u[p + 1] <= '9' ? u[p + 1] - '0' : 0, std::string() });
			continue;
		}
		if (is_end(line)) { in_chart = false; continue; }
		std::string k, v;
		if (!in_chart && header_line(line, &k, &v) && k == "COURSE") cur = tja_parse_course(strip_comment(v));
	}
}

// text の中の、course の譜面の範囲(#START の次の行〜#END の前)。player: 0 = 1 人用、1 = P1、2 = P2(無ければ近いもの)、-1 = 設定の 1P / 2P で演奏される譜面
static bool find_block(const std::string& text, int course, int player, size_t* r0, size_t* r1, int* rp) {
	int cur = COURSE_ONI;
	bool in_chart = false, any = false;
	size_t b0 = 0, b1 = 0;
	int best = 1 << 30;
	for (size_t pos = 0, e, n; pos < text.size(); pos = n) {
		next_line(text, pos, &e, &n);
		const std::string line = text.substr(pos, e - pos);
		if (is_start(line)) {
			if (in_chart) continue;
			in_chart = true;
			if (cur != course) continue;
			const std::string u = to_upper(trim(strip_comment(line)));
			const size_t p = u.find('P');
			const int pl = p != std::string::npos && p + 1 < u.size() ? u[p + 1] - '0' : 0;
			const int rank = pl == (player < 0 ? (g_opt.player == 2 ? 2 : 0) : player) ? 0 : pl == 0 ? 1 : 1 + pl;	// 譜面を読む時(tja.cpp)と同じ順
			if (rank >= best) continue;
			best = rank;
			*rp = pl;
			any = true;
			b0 = n;
			// 終わり(#END)まで
			size_t q = n, qe, qn;
			b1 = text.size();
			for (; q < text.size(); q = qn) {
				next_line(text, q, &qe, &qn);
				if (is_end(text.substr(q, qe - q))) { b1 = q; break; }
			}
			continue;
		}
		if (is_end(line)) { in_chart = false; continue; }
		std::string k, v;
		if (!in_chart && header_line(line, &k, &v) && k == "COURSE") cur = tja_parse_course(strip_comment(v));
	}
	*r0 = b0;
	*r1 = b1;
	return any;
}

// text の中の、course の譜面を編集できる形にする
static bool load_block(const std::string& text, int course, int player) {
	size_t b0, b1;
	int pl;
	if (!find_block(text, course, player, &b0, &b1, &pl)) return false;
	E.player = pl;
	E.course = course;
	E.head = std::make_shared<std::string>(text.substr(0, b0));
	if (!at_line_start(*E.head)) *E.head += E.nl;
	E.tail = std::make_shared<std::string>(b1 < text.size() ? text.substr(b1) : "#END" + E.nl);
	parse_body(text.substr(b0, b1 - b0), E.ms);
	attach_balloons();
	E.m = E.cell = 0;
	E.sel = -1;
	E.pending = false;
	E.undo.clear();
	E.redo.clear();
	g_st_dirty = true;
	list_courses(text);
	return true;
}

static std::string file_path() { return path_join(E.song.dir, E.song.file); }
static std::string unsaved_path() { return file_path() + ".unsaved"; }

static std::string encode(const std::string& utf8) {
	if (E.sjis) {	// 元が Shift_JIS なら Shift_JIS で。書けない文字を使った時は UTF-8 にする
		const std::string s = utf8_to_sjis(utf8);
		if (sjis_to_utf8(s.data(), s.size()) == utf8) return s;
		return "\xEF\xBB\xBF" + utf8;
	}
	return (E.bom ? "\xEF\xBB\xBF" : "") + utf8;
}

static bool save() {
	const std::string text = compose();
	const std::string path = file_path();
	if (!E.backed_up) {		// はじめて書き換える時は、元の譜面を .bak に残す(すでにあれば、いちばん古いものを残す)
		if (!E.original.empty() && !file_exists(path + ".bak") && !write_file_safe(path + ".bak", E.original)) { toast(T("保存できませんでした(SD カードを確認してください)", "Could not save (check the SD card)")); return false; }
		E.backed_up = true;
	}
	if (!write_file_safe(path, encode(text))) { toast(T("保存できませんでした(SD カードを確認してください)", "Could not save (check the SD card)")); return false; }
	remove(unsaved_path().c_str());
	E.saved_rev = E.rev;
	SongEntry s = E.song;
	SongEntry fresh;
	fresh.dir = s.dir;
	fresh.file = s.file;
	if (tja_scan(fresh)) {
		fresh.uid = s.uid;
		for (size_t i = 0; i < g_saved.size(); i++) if (g_saved[i].file == s.file && g_saved[i].dir == s.dir) { g_saved.erase(g_saved.begin() + i); break; }
		g_saved.push_back(fresh);
		E.song = fresh;
		song_localize(E.song);
	}
	toast(T("保存しました", "Saved"));
	return true;
}

enum PANEL { P_MAIN = 0, P_MENU, P_MEASURE, P_CMD, P_CMD_ADD, P_INFO, P_COURSE, P_COURSE_ADD, P_TIMING, P_BROWSE, P_EXIT, P_RECOVER, P_DIV, P_TEXT, P_TEXT_CMD, P_TEXT_BAD };
static int g_panel = P_MAIN;
static int g_scroll = 0, g_pick = 0;	// 一覧のスクロールとカーソル
static int g_result = EDITOR_NONE;
static int g_list_x = 0;				// 一覧でタッチした横の位置
static void set_panel(int p) { g_panel = p; g_scroll = g_pick = 0; }

static void stop_play(bool back);

static bool open_file(const SongEntry& song, int course, int player) {
	if (chart_format(song.file) != FMT_TJA) return false;
	std::string raw;
	const std::string path = path_join(song.dir, song.file);
	recover_file(path);
	if (!read_whole_file(path, raw, CHART_MAX)) return false;
	const std::vector<MP> clip = E.clip;	// 曲やコースをまたいで貼り付けられるように
	const bool ta = E.test_auto, mt = E.metronome;
	TX.on = false;
	E = Editor();
	E.clip = clip;
	E.test_auto = ta;
	E.metronome = mt;
	E.speed = 1.0;
	E.song = song;
	E.original = raw;
	E.bom = raw.compare(0, 3, "\xEF\xBB\xBF") == 0;
	E.sjis = !E.bom && !is_valid_utf8(raw.data(), raw.size());
	const std::string text = decode_text(raw);
	const size_t nl = text.find('\n');
	E.nl = nl != std::string::npos && nl > 0 && text[nl - 1] == '\r' ? "\r\n" : nl == std::string::npos ? "\r\n" : "\n";
	E.div = 16;
	E.tool = '1';
	if (!load_block(text, course, player)) return false;
	E.open = true;
	set_panel(P_MAIN);
	return true;
}

bool editor_open(const SongEntry& song, int course) {
	stop_play(false);
	if (course < 0 || course >= COURSE_NUM || !song.course[course]) {
		course = -1;
		for (int c = COURSE_NUM - 1; c >= 0; c--) if (song.course[c] && c != COURSE_DAN && c != COURSE_TOWER) { course = c; break; }
		for (int c = 0; c < COURSE_NUM && course < 0; c++) if (song.course[c]) course = c;
		if (course < 0) return false;
	}
	if (!open_file(song, course, -1)) return false;
	if (file_exists(unsaved_path())) set_panel(P_RECOVER);
	return true;
}

void editor_take_saved(std::vector<SongEntry>& out) {
	out.swap(g_saved);
	g_saved.clear();
	const bool ta = E.test_auto, mt = E.metronome;	// 使い終わった譜面を手放す
	E = Editor();
	E.test_auto = ta;
	E.metronome = mt;
}

void editor_emergency_save() {
	if (E.open && modified()) write_file_safe(unsaved_path(), encode(tx_dirty() ? tx_text() : compose()));
}

// ---------------------------------------------------------------- 再生

static struct Play {
	bool on, rec, music, started;
	Chart chart;
	int branch;				// 聞く分岐
	double now, base, wall, end;	// wall: 音源を使わない間の時計(前のフレームの時刻)
	struct Hit { double t; uint8_t kind; };		// 0 ドン、1 カツ、2 拍の音
	std::vector<Hit> hits;
	size_t ptr;
	int m; double pos;		// 今の小節と、その中の位置(0〜1)
	int m0, cell0;			// 始めた所
	bool rec_undo;
} P;

static bool build_chart(Chart& c) {
	std::string text = compose();
	ChartOption opt = {};
	opt.speed = 1.0;
	opt.compat = g_opt.compat;
	opt.player = E.player == 2 ? 2 : 1;
	opt.start = E.player;
	opt.marks = true;
	return tja_load_text(E.song, text, E.course, opt, c);
}

static int mark_steps(const Chart& c, int i) {
	return (i + 1 < (int)c.measures.size() ? c.measures[i + 1].first_step : (int)c.step_time.size()) - c.measures[i].first_step;
}
static double mark_end(const Chart& c, int i) {
	const MeasureMark& m = c.measures[i];
	if (i + 1 < (int)c.measures.size() && c.measures[i + 1].time > m.time && c.measures[i + 1].branch == m.branch) return c.measures[i + 1].time;
	const int n = mark_steps(c, i);
	if (n >= 2) { const double a = c.step_time[m.first_step + n - 2], b = c.step_time[m.first_step + n - 1]; return b + std::max(0.001, b - a); }
	const double r = i < (int)g_st.size() ? g_st[i].ratio : 1;
	return m.time + 240.0 / std::max(1.0, fabs(m.bpm)) * r;
}
static double pos_time(const Chart& c, int i, double pos) {
	if (c.measures.empty()) return 0;
	if (i >= (int)c.measures.size()) return mark_end(c, (int)c.measures.size() - 1);
	const MeasureMark& m = c.measures[i];
	const int n = mark_steps(c, i);
	const double e = mark_end(c, i);
	if (n <= 0) return m.time + (e - m.time) * pos;
	const double f = pos * n;
	const int k = std::min((int)f, n - 1);
	const double a = c.step_time[m.first_step + k], b = k + 1 < n ? c.step_time[m.first_step + k + 1] : e;
	return a + (b - a) * (f - k);
}
static bool time_pos(const Chart& c, double t, int branch, int* mi, double* pos) {
	int i = -1;
	for (int k = 0; k < (int)c.measures.size(); k++) {
		const MeasureMark& m = c.measures[k];
		if ((m.branch == 0 || m.branch == branch) && m.time <= t && (i < 0 || m.time >= c.measures[i].time)) i = k;
	}
	if (i < 0) return false;
	const int n = mark_steps(c, i);
	const double e = mark_end(c, i);
	const MeasureMark& m = c.measures[i];
	double p;
	if (n <= 0) p = (t - m.time) / std::max(1e-6, e - m.time);
	else {
		int k = 0;
		while (k + 1 < n && c.step_time[m.first_step + k + 1] <= t) k++;
		const double a = c.step_time[m.first_step + k], b = k + 1 < n ? c.step_time[m.first_step + k + 1] : e;
		p = (k + (t - a) / std::max(1e-6, b - a)) / n;
	}
	*mi = i;
	*pos = p < 0 ? 0 : p > 0.9999 ? 0.9999 : p;
	return true;
}

static void stop_play(bool back) {
	if (!P.on) return;
	P.on = false;
	music_close();
	music_set_speed(1.0f);
	if (back) { E.m = P.m0; E.cell = P.cell0; }
	else if (P.m < (int)E.ms.size()) { E.m = P.m; E.cell = (int)(P.pos * E.div); }
	clamp_cursor();
	P.chart = Chart();
	std::vector<Play::Hit>().swap(P.hits);
}
static void start_play(bool rec) {
	stop_play(false);
	refresh_state();
	Chart c;
	if (!build_chart(c) || c.measures.empty()) { toast(T("譜面を読めませんでした", "Could not read the chart")); return; }
	P.chart = std::move(c);
	const int mi = std::min(E.m, (int)P.chart.measures.size() - 1);
	P.branch = P.chart.measures[mi].branch ? P.chart.measures[mi].branch : BRANCH_M;
	double t0 = pos_time(P.chart, mi, E.m == mi ? (double)E.cell / E.div : 0);
	if (rec) t0 -= 1.5;		// 録音は、少し前から流して構える
	P.hits.clear();
	auto on = [](int b) { return b == 0 || b == P.branch; };
	for (const Note& n : P.chart.notes) {
		if (!on(n.branch) || (n.flags & NF_NOPLAY)) continue;
		if (note_is_roll(n.type)) {
			int left = n.type == NOTE_ROLL || n.type == NOTE_BIG_ROLL ? 1 << 30 : n.balloon_need, k = 0;
			for (double t = n.time; t < n.end_time && left > 0; t += 1.0 / 12, left--, k++) P.hits.push_back(Play::Hit{ t, (uint8_t)(n.type == NOTE_DENDEN && (k & 1)) });
		}
		else if (n.type == NOTE_KATSU || n.type == NOTE_BIG_KATSU) P.hits.push_back(Play::Hit{ n.time, 1 });
		else if (n.type == NOTE_DON || n.type == NOTE_BIG_DON || n.type == NOTE_KADON) P.hits.push_back(Play::Hit{ n.time, 0 });
	}
	if (E.metronome || rec) for (int i = 0; i < (int)P.chart.measures.size(); i++) {
		if (!on(P.chart.measures[i].branch)) continue;
		const double r = i < (int)g_st.size() ? g_st[i].ratio : 1;
		for (int k = 0; k < 64 && k < r * 4 - 0.01; k++) P.hits.push_back(Play::Hit{ pos_time(P.chart, i, k / (r * 4)), 2 });
	}
	std::sort(P.hits.begin(), P.hits.end(), [](const Play::Hit& a, const Play::Hit& b) { return a.t < b.t; });
	P.ptr = 0;
	while (P.ptr < P.hits.size() && P.hits[P.ptr].t < t0 - 0.001) P.ptr++;
	P.end = P.chart.measures.back().time;
	for (int i = 0; i < (int)P.chart.measures.size(); i++) if (on(P.chart.measures[i].branch)) P.end = std::max(P.end, mark_end(P.chart, i));
	P.m0 = E.m; P.cell0 = E.cell;
	P.m = mi; P.pos = (double)E.cell / E.div;
	P.rec = rec;
	P.rec_undo = false;
	P.now = t0;
	P.base = std::max(0.0, t0);
	P.started = false;
	const std::string wave = P.chart.dan.empty() ? P.chart.wave : std::string();
	P.music = !wave.empty() && music_open(path_join(E.song.dir, wave), g_opt.buffer_size, P.chart.songvol / 100.0f, P.base) == MUSIC_OK;
	music_set_speed((float)E.speed);
	if (!P.music) toast(T("音源が無いので、音符の音だけを鳴らします", "No audio file: playing the notes only"));
	P.on = true;
	P.wall = sys_time();
}

// 録音: 今の時刻にいちばん近いマスに置く
static void record_hit(char c) {
	int i;
	double pos;
	if (!time_pos(P.chart, P.now + g_opt.offset, P.branch, &i, &pos)) return;
	int cell = (int)floor(pos * E.div + 0.5);
	if (cell >= E.div) {	// 次の小節の頭
		int k = i + 1;
		while (k < (int)P.chart.measures.size() && P.chart.measures[k].branch != 0 && P.chart.measures[k].branch != P.branch) k++;
		i = k;
		cell = 0;
	}
	if (i >= (int)E.ms.size()) return;
	if (!P.rec_undo) { push_undo(); P.rec_undo = true; }	// 1 回の録音を、1 回で元に戻せるように
	put_note(i, cell, E.div, c, false);
}

static void update_play() {
	if (!P.on) return;
	const double w = sys_time();
	const double dt = std::min(0.1, w - P.wall) * E.speed;
	P.wall = w;
	if (P.music && P.started && !music_is_finished()) {
		const double t = P.base + music_time();
		P.now = std::max(P.now, t);
	}
	else {
		P.now += dt;
		if (P.music && !P.started && P.now >= P.base) { music_start(); P.started = true; }
	}
	bool snd[3] = { false, false, false };
	while (P.ptr < P.hits.size() && P.hits[P.ptr].t <= P.now) snd[P.hits[P.ptr++].kind] = true;
	if (snd[0]) se_play(SOUND_DON);
	if (snd[1]) se_play(SOUND_KATSU);
	if (snd[2]) se_play(SOUND_CLICK);
	time_pos(P.chart, P.now, P.branch, &P.m, &P.pos);
	if (P.now > P.end + 0.5) stop_play(true);
}

void editor_suspend() { stop_play(true); }

// ---- 試し演奏

static void tx_goto(int mi);
bool editor_test(EditorTest* out) {
	refresh_state();
	Chart c;
	if (!build_chart(c) || c.measures.empty() || c.notes.empty()) { toast(T("音符がありません", "There are no notes")); return false; }
	out->song = E.song;
	out->song.title = c.title;
	out->song.wave = c.wave;
	out->text = compose();
	out->course = E.course;
	out->player = E.player;
	out->start = pos_time(c, std::min(E.m, (int)c.measures.size() - 1), 0);
	out->auto_play = E.test_auto;
	return true;
}
void editor_test_end(double t, bool ok) {
	music_set_speed(1.0f);
	if (!ok) { toast(T("譜面を読めませんでした", "Could not read the chart")); return; }
	Chart c;
	refresh_state();
	int i;
	double pos;
	const int b = E.m < (int)g_st.size() && g_st[E.m].branch ? g_st[E.m].branch : BRANCH_M;
	if (build_chart(c) && time_pos(c, t + g_opt.offset, b, &i, &pos) && i < (int)E.ms.size()) { E.m = i; E.cell = 0; clamp_cursor(); }
	if (TX.on) tx_goto(E.m);
}

// ---------------------------------------------------------------- キーボード

enum KB_ID { KB_NONE = 0, KB_HEADER, KB_CMD_NEW, KB_CMD_EDIT, KB_BALLOON, KB_TEXT_LINE, KB_TEXT_CMD };
#define KB_LINE 200		// テキスト編集で、1 回にキーボードへ渡す文字数
enum KB_TYPE { KT_TEXT = 0, KT_NUM, KT_FRAC, KT_INT };
static struct { int id, type, arg; std::string init, hint; } g_kb = {};
static void kb_open(int id, int type, int arg, const std::string& init, const std::string& hint) {
	stop_play(true);
	g_kb.id = id; g_kb.type = type; g_kb.arg = arg; g_kb.init = init; g_kb.hint = hint;
}
bool editor_kb_pending() { return g_kb.id != KB_NONE; }

static bool kb_input(std::string* out) {
	static char buf[KB_LINE * 2 * 3 + 16];
	memset(buf, 0, sizeof(buf));
	SwkbdState s;
	if (g_kb.type == KT_TEXT) {
		swkbdInit(&s, SWKBD_TYPE_NORMAL, 2, g_kb.id == KB_TEXT_LINE ? KB_LINE * 2 : 200);
		swkbdSetFeatures(&s, SWKBD_PREDICTIVE_INPUT);
		swkbdSetValidation(&s, SWKBD_ANYTHING, 0, 0);
	}
	else {
		swkbdInit(&s, SWKBD_TYPE_NUMPAD, 2, 12);
		swkbdSetFeatures(&s, SWKBD_FIXED_WIDTH);
		swkbdSetValidation(&s, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
		if (g_kb.type == KT_NUM) swkbdSetNumpadKeys(&s, L'.', L'-');
		else if (g_kb.type == KT_FRAC) swkbdSetNumpadKeys(&s, L'/', L'.');
	}
	swkbdSetHintText(&s, g_kb.hint.c_str());
	swkbdSetInitialText(&s, g_kb.init.c_str());
	if (swkbdInputText(&s, buf, sizeof(buf)) != SWKBD_BUTTON_CONFIRM) return false;
	*out = buf;
	return true;
}

struct HeadField { const char* key; const char* ja; const char* en; bool course; int type; };
static const HeadField HEAD[] = {
	{ "TITLE", "曲名", "Title", false, KT_TEXT },
	{ "SUBTITLE", "サブタイトル", "Subtitle", false, KT_TEXT },
	{ "BPM", "BPM", "BPM", false, KT_NUM },
	{ "OFFSET", "OFFSET(秒)", "Offset (s)", false, KT_NUM },
	{ "WAVE", "音源のファイル名", "Audio file", false, KT_TEXT },
	{ "DEMOSTART", "試聴の始まり(秒)", "Preview start (s)", false, KT_NUM },
	{ "SONGVOL", "曲の音量(%)", "Song volume (%)", false, KT_INT },
	{ "SEVOL", "音符の音量(%)", "Note volume (%)", false, KT_INT },
	{ "MAKER", "譜面の作者", "Charter", false, KT_TEXT },
	{ "GENRE", "ジャンル", "Genre", false, KT_TEXT },
	{ "LEVEL", "★の数(このコース)", "Level (this course)", true, KT_NUM },
	{ "SCOREINIT", "初項(このコース)", "SCOREINIT (this course)", true, KT_INT },
	{ "SCOREDIFF", "公差(このコース)", "SCOREDIFF (this course)", true, KT_INT },
};
#define HEAD_NUM ((int)(sizeof(HEAD) / sizeof(HEAD[0])))

struct CmdKind { const char* cmd; const char* ja; const char* en; int type; bool at_start; };	// type: -1 = 値なし
static const CmdKind CMDS[] = {
	{ "#BPMCHANGE", "BPM変更", "BPM", KT_NUM, false },
	{ "#MEASURE", "拍子", "Time signature", KT_FRAC, true },
	{ "#SCROLL", "スクロール", "Scroll", KT_NUM, false },
	{ "#GOGOSTART", "ゴーゴー開始", "Go-Go start", -1, false },
	{ "#GOGOEND", "ゴーゴー終了", "Go-Go end", -1, false },
	{ "#DELAY", "待つ(秒)", "Delay (s)", KT_NUM, false },
	{ "#BARLINEOFF", "小節線を消す", "Bar lines off", -1, true },
	{ "#BARLINEON", "小節線を出す", "Bar lines on", -1, true },
	{ "#SECTION", "分岐の集計を戻す", "Reset branch count", -1, true },
	{ "#BRANCHSTART", "分岐の始まり", "Branch start", KT_TEXT, true },
	{ "#BRANCHEND", "分岐の終わり", "Branch end", -1, true },
	{ "#LEVELHOLD", "分岐の固定", "Hold branch", -1, true },
	{ "#N", "普通譜面", "Normal branch", -1, true },
	{ "#E", "玄人譜面", "Expert branch", -1, true },
	{ "#M", "達人譜面", "Master branch", -1, true },
	{ "#LYRIC", "歌詞", "Lyrics", KT_TEXT, false },
	{ "#DUMMYSTART", "ダミー開始", "Dummy start", -1, false },
	{ "#DUMMYEND", "ダミー終了", "Dummy end", -1, false },
	{ "#SPLITLANE", "レーン分割", "Split lane", -1, false },
	{ "#MERGELANE", "分割を戻す", "Merge lane", -1, false },
	{ "#", "自由に入力", "Free input", KT_TEXT, false },
};
#define CMDS_NUM ((int)(sizeof(CMDS) / sizeof(CMDS[0])))

static std::string kind_default(int k) {
	refresh_state();
	const EdState& s = g_st[E.m];
	const std::string c = CMDS[k].cmd;
	char b[32];
	if (c == "#BPMCHANGE") { snprintf(b, sizeof(b), "%g", s.bpm); return b; }
	if (c == "#MEASURE") return s.meas;
	if (c == "#SCROLL") return s.scroll;
	if (c == "#DELAY") return "0.1";
	if (c == "#BRANCHSTART") return "p,75,90";
	if (c == "#") return "#";
	return std::string();
}

static void tx_kb_line(const std::string& v);
static void tx_insert_line(const std::string& t);

void editor_handle_kb() {
	const int id = g_kb.id, arg = g_kb.arg, type = g_kb.type;
	std::string v;
	const bool ok = kb_input(&v);
	g_kb.id = KB_NONE;
	if (!ok) return;
	for (char& c : v) if (c == '\n' || c == '\r') c = ' ';
	if (id == KB_TEXT_LINE) { tx_kb_line(v); return; }
	v = trim(v);
	char* end = NULL;
	if (type == KT_NUM || type == KT_INT) {		// 数として読めないものは使わない
		const double d = strtod(v.c_str(), &end);
		if (end == v.c_str() || *end || !isfinite(d)) { toast(T("数字を入れてください", "Please enter a number")); return; }
	}
	else if (type == KT_FRAC) {
		const std::vector<std::string> p = split(v, '/');
		if (p.size() != 2 || parse_double(p[0], 0) <= 0 || parse_double(p[1], 0) <= 0) { toast(T("「4/4」のように入れてください", "Enter it like 4/4")); return; }
	}
	switch (id) {
	case KB_HEADER:
		if (std::string(HEAD[arg].key) == "BPM" && parse_double(v, 0) <= 0) { toast(T("BPM は 0 より大きくしてください", "BPM must be above 0")); return; }
		push_undo();
		header_set(HEAD[arg].key, HEAD[arg].course, v);
		break;
	case KB_CMD_NEW: {
		std::string c = CMDS[arg].cmd;
		if (c == "#") { if (v.empty() || v == "#") return; add_command(v[0] == '#' ? v : "#" + v, false); }
		else add_command(c + (v.empty() ? "" : " " + v), CMDS[arg].at_start);
		set_panel(P_CMD);
		break;
	}
	case KB_TEXT_CMD:
		if (v.empty() || v == "#") return;
		if (std::string(CMDS[arg].cmd) == "#") tx_insert_line(v[0] == '#' ? v : "#" + v);
		else tx_insert_line(std::string(CMDS[arg].cmd) + " " + v);
		set_panel(P_TEXT);
		break;
	case KB_CMD_EDIT: {
		if (arg >= (int)E.ms[E.m]->cmds.size() || v.empty()) return;
		push_undo();
		edit_measure(E.m).cmds[arg].text = v;
		break;
	}
	case KB_BALLOON: {
		const int n = parse_int(v, 0);
		if (n < 1 || n > 9999) { toast(T("1-9999 で入れてください", "Enter 1 to 9999")); return; }
		if (arg >= (int)E.ms[E.m]->balloon.size()) return;
		push_undo();
		edit_measure(E.m).balloon[arg] = n;
		break;
	}
	}
}

// ---------------------------------------------------------------- BPM と OFFSET を測る

static struct { bool on; std::vector<double> taps; double bpm, start; double flash; } TM;

static void timing_stop() { if (TM.on) { TM.on = false; music_close(); } }
static void timing_start() {
	stop_play(true);
	timing_stop();
	TM.taps.clear();
	TM.bpm = TM.start = 0;
	const std::string w = trim(strip_comment(header_get("WAVE", false)));
	music_set_speed(1.0f);
	if (w.empty() || music_open(path_join(E.song.dir, w), g_opt.buffer_size, 1.0f, 0) != MUSIC_OK) { toast(T("音源を開けませんでした", "Could not open the audio file")); return; }
	music_start();
	TM.on = true;
}
static void timing_tap() {
	if (!TM.on) return;
	const double t = music_time() + g_opt.offset;	// 叩く癖・音の遅れは「オフセット調整」の分だけ引く
	if (!TM.taps.empty() && t - TM.taps.back() > 3.0) TM.taps.clear();	// 間が空いたら測り直す
	TM.taps.push_back(t);
	TM.flash = sys_time();
	const int n = (int)TM.taps.size();
	if (n < 4) { TM.bpm = 0; return; }
	std::vector<double> d;
	for (int i = 1; i < n; i++) d.push_back(TM.taps[i] - TM.taps[i - 1]);
	std::sort(d.begin(), d.end());
	const double med = d[d.size() / 2];
	if (med < 0.1) return;
	// 何拍目かを数えて、直線を当てはめる
	double sx = 0, sy = 0, sxx = 0, sxy = 0;
	double k = 0;
	for (int i = 0; i < n; i++) {
		if (i) k += std::max(1.0, floor((TM.taps[i] - TM.taps[i - 1]) / med + 0.5));
		sx += k; sy += TM.taps[i]; sxx += k * k; sxy += k * TM.taps[i];
	}
	const double den = n * sxx - sx * sx;
	if (den <= 0) return;
	double p = (n * sxy - sx * sy) / den;
	double a = (sy - p * sx) / n;
	double bpm = 60 / p;
	const double r = floor(bpm + 0.5);
	if (fabs(bpm - r) < 0.4) {		// ほとんどの曲は整数の BPM
		bpm = r;
		p = 60 / bpm;
		a = (sy - p * sx) / n;
	}
	TM.bpm = floor(bpm * 100 + 0.5) / 100;
	const double bar = p * 4;
	TM.start = a - floor(a / bar) * bar;	// はじめに叩いた拍を小節の頭とみなして、曲の中でいちばん早い小節の頭
}

// ---------------------------------------------------------------- 新しい譜面

static struct { std::string dir; std::vector<std::string> names; std::vector<bool> is_dir; bool from_edit; } BR;

static bool is_audio(const std::string& n) {
	const size_t d = n.rfind('.');
	if (d == std::string::npos) return false;
	const std::string e = to_upper(n.substr(d + 1));
	return e == "OGG" || e == "MP3";
}
static void browse(const std::string& dir) {
	BR.dir = dir;
	BR.names.clear();
	BR.is_dir.clear();
	std::vector<std::pair<int, std::string> > v;
	if (DIR* d = opendir(dir.c_str())) {
		while (struct dirent* e = readdir(d)) {
			const std::string n = e->d_name;
			if (n.empty() || n[0] == '.') continue;
			const bool dr = e->d_type == DT_DIR;
			if (dr && dir == TJA_ROOT_DIR && (equals_ci(n, "theme") || equals_ci(n, "theme2") || equals_ci(n, "replay"))) continue;
			if (dr || is_audio(n)) v.push_back(std::make_pair(dr ? 0 : 1, n));
			if (v.size() >= 2000) break;
		}
		closedir(d);
	}
	std::sort(v.begin(), v.end());
	if (dir != TJA_ROOT_DIR) { BR.names.push_back(".."); BR.is_dir.push_back(true); }
	for (const auto& p : v) { BR.names.push_back(p.second); BR.is_dir.push_back(p.first == 0); }
	set_panel(P_BROWSE);
}
void editor_open_new(const std::string& dir) {
	stop_play(false);
	E = Editor();
	E.div = 16;
	E.speed = 1.0;
	E.nl = "\r\n";
	E.head = E.tail = std::make_shared<std::string>();
	E.ms.assign(1, std::make_shared<EdMeasure>());
	g_st_dirty = true;
	BR.from_edit = false;
	browse(dir.empty() ? std::string(TJA_ROOT_DIR) : dir);
}
static void create_chart(const std::string& audio) {
	SongEntry s;
	const std::string base = audio.substr(0, audio.rfind('.'));
	s.dir = BR.dir;
	s.file = base + ".tja";
	const bool made = !file_exists(path_join(s.dir, s.file));	// もう譜面があれば、上書きせずにそれを開く
	if (made) {
		std::string t = "\xEF\xBB\xBFTITLE:" + base + "\r\nSUBTITLE:--\r\nBPM:120\r\nWAVE:" + audio + "\r\nOFFSET:0\r\nDEMOSTART:0\r\n\r\nCOURSE:Oni\r\nLEVEL:5\r\nBALLOON:\r\n\r\n#START\r\n";
		for (int i = 0; i < 4; i++) t += "0,\r\n";
		t += "#END\r\n";
		if (!write_file_safe(path_join(s.dir, s.file), t)) { toast(T("保存できませんでした(SD カードを確認してください)", "Could not save (check the SD card)")); return; }
	}
	if (!tja_scan(s) || !editor_open(s, -1)) { toast(T("譜面を読めませんでした", "Could not read the chart")); return; }
	song_localize(E.song);
	g_saved.push_back(s);	// 選曲画面の一覧に加える
	E.backed_up = made;		// 作ったばかりの譜面は、.bak を残さない
	toast(made ? T("譜面を作りました。まず BPM と OFFSET を合わせましょう", "Chart created. Set the BPM and offset first")
		: T("この音源には譜面があるので、それを開きました", "This audio already has a chart, so it was opened"));
}

// ---- コースを足す

static const char* const COURSE_KEYS[5] = { "Easy", "Normal", "Hard", "Oni", "Edit" };
static const int COURSE_TEXT[COURSE_NUM] = { TEXT_EASY, TEXT_NORMAL, TEXT_HARD, TEXT_ONI, TEXT_EDIT, TEXT_DAN, TEXT_TOWER };

static void switch_course(int course, int player) {
	// 元に戻す履歴はコースごと。今のコースの編集は、文字にして引き継ぐ(保存はまだ)
	const std::string text = compose();
	const bool mod = modified();
	if (!load_block(text, course, player)) { toast(T("譜面を読めませんでした", "Could not read the chart")); return; }
	E.rev = ++E.rev_next;
	if (!mod) E.saved_rev = E.rev;
	set_panel(P_MAIN);
}
static void add_course(int course, bool copy) {
	std::string text = compose();
	if (!at_line_start(text)) text += E.nl;
	const std::string lv = trim(strip_comment(header_get("LEVEL", true)));
	std::string b = E.nl + "COURSE:" + COURSE_KEYS[course] + E.nl + "LEVEL:" + (copy && !lv.empty() ? lv : "5") + E.nl;
	if (copy) {
		std::vector<int> l[4];
		balloon_lists(l);
		b += balloon_header(l);
	}
	else b += "BALLOON:" + E.nl;
	b += E.nl + "#START" + E.nl;
	text += b;
	if (copy) append_body(text);
	else for (int i = 0; i < std::max(4, real_measures()); i++) text += "0," + E.nl;
	text += "#END" + E.nl;
	if (!load_block(text, course, 0)) { toast(T("コースを足せませんでした", "Could not add the course")); return; }
	E.rev = ++E.rev_next;
	set_panel(P_MAIN);
	toast(T("コースを足しました", "Course added"));
}

// ---------------------------------------------------------------- テキスト編集

#define TX_UNDO_MAX 200

static int ch_next(const std::string& s, int i) {		// 次の文字の始まり(UTF-8)
	if (i >= (int)s.size()) return (int)s.size();
	i++;
	while (i < (int)s.size() && ((unsigned char)s[i] & 0xC0) == 0x80) i++;
	return i;
}
static int ch_prev(const std::string& s, int i) {
	if (i <= 0) return 0;
	i--;
	while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--;
	return i;
}
static int ch_floor(const std::string& s, int i) {		// 文字の途中なら、その文字の始まり
	if (i >= (int)s.size()) return (int)s.size();
	while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--;
	return i < 0 ? 0 : i;
}

static void tx_split(const std::string& text, std::vector<TxLine>& out) {
	out.clear();
	size_t pos = 0;
	for (;;) {
		size_t e, n;
		next_line(text, pos, &e, &n);
		const uint8_t nl = n == e ? 0 : n - e == 2 ? 2 : text[e] == '\n' ? 1 : 3;
		out.push_back(TxLine{ text.substr(pos, e - pos), nl });
		if (nl == 0) break;
		pos = n;
	}
}
static std::string tx_text() {
	static const char* const NL[4] = { "", "\n", "\r\n", "\r" };
	size_t n = 0;
	for (const TxLine& l : TX.ln) n += l.s.size() + 2;
	std::string s;
	s.reserve(n);
	for (const TxLine& l : TX.ln) { s += l.s; s += NL[l.nl]; }
	return s;
}
static size_t tx_offset() {		// カーソルの位置(ファイルの先頭から)
	size_t n = 0;
	for (int i = 0; i < TX.cur; i++) n += TX.ln[i].s.size() + (TX.ln[i].nl == 2 ? 2 : TX.ln[i].nl ? 1 : 0);
	return n + TX.col;
}
static void tx_clamp() {
	TX.cur = std::max(0, std::min(TX.cur, (int)TX.ln.size() - 1));
	TX.col = ch_floor(TX.ln[TX.cur].s, std::max(0, TX.col));
	if (TX.sel >= (int)TX.ln.size()) TX.sel = (int)TX.ln.size() - 1;
}

// at 行目から n 行を ins に置き換える
static void tx_replace(int at, int n, std::vector<TxLine>&& ins, int cur, int col, bool typing) {
	const int rev = ++TX.rev_next;
	const bool merge = typing && !TX.undo.empty() && TX.undo.back().typing && TX.undo.back().at == at && n == 1 && ins.size() == 1 &&
		TX.undo.back().rev1 == TX.rev && TX.rev != TX.base && TX.undo.back().line1 == TX.cur && TX.undo.back().col1 == TX.col;
	if (!merge) {
		TxOp o = {};
		o.at = at;
		o.del.assign(TX.ln.begin() + at, TX.ln.begin() + at + n);
		o.line0 = TX.cur; o.col0 = TX.col;
		o.rev0 = TX.rev;
		o.typing = typing;
		TX.undo.push_back(std::move(o));
		if (TX.undo.size() > TX_UNDO_MAX) TX.undo.erase(TX.undo.begin());
	}
	TX.redo.clear();
	if (n == (int)ins.size()) std::copy(ins.begin(), ins.end(), TX.ln.begin() + at);
	else {
		TX.ln.erase(TX.ln.begin() + at, TX.ln.begin() + at + n);
		TX.ln.insert(TX.ln.begin() + at, ins.begin(), ins.end());
	}
	TxOp& o = TX.undo.back();
	o.ins = std::move(ins);
	o.line1 = cur; o.col1 = col;
	o.rev1 = TX.rev = rev;
	TX.cur = cur; TX.col = col;
	tx_clamp();
}
static void tx_edit(int at, int n, std::vector<std::string> s, int cur, int col, bool typing = false) {
	if (s.empty() && at + n >= (int)TX.ln.size()) s.push_back(std::string());	// 最後の行は、空の行として残す
	const uint8_t def = E.nl == "\n" ? 1 : 2;
	std::vector<TxLine> ins(s.size());
	for (size_t i = 0; i < s.size(); i++) {
		ins[i].s.swap(s[i]);
		ins[i].nl = n > 0 && i + 1 == s.size() ? TX.ln[at + n - 1].nl : (int)i < n - 1 && TX.ln[at + i].nl ? TX.ln[at + i].nl : def;
	}
	tx_replace(at, n, std::move(ins), cur, col, typing);
}
static void tx_step(bool redo) {
	std::vector<TxOp>& from = redo ? TX.redo : TX.undo;
	if (from.empty()) { toast(T("これ以上戻せません", "Nothing left")); return; }
	TxOp o = std::move(from.back());
	from.pop_back();
	const std::vector<TxLine>& a = redo ? o.del : o.ins;
	const std::vector<TxLine>& b = redo ? o.ins : o.del;
	TX.ln.erase(TX.ln.begin() + o.at, TX.ln.begin() + o.at + a.size());
	TX.ln.insert(TX.ln.begin() + o.at, b.begin(), b.end());
	TX.cur = redo ? o.line1 : o.line0;
	TX.col = redo ? o.col1 : o.col0;
	TX.rev = redo ? o.rev1 : o.rev0;
	TX.sel = -1;
	tx_clamp();
	(redo ? TX.undo : TX.redo).push_back(std::move(o));
}

// ---- 文字を打つ
static void tx_type(const char* c) {
	std::string s = TX.ln[TX.cur].s;
	s.insert(TX.col, c);
	tx_edit(TX.cur, 1, { s }, TX.cur, TX.col + (int)strlen(c), true);
}
static void tx_enter() {
	const std::string s = TX.ln[TX.cur].s;
	tx_edit(TX.cur, 1, { s.substr(0, TX.col), s.substr(TX.col) }, TX.cur + 1, 0);
}
static void tx_backspace() {
	std::string s = TX.ln[TX.cur].s;
	if (TX.col > 0) {
		const int p = ch_prev(s, TX.col);
		s.erase(p, TX.col - p);
		tx_edit(TX.cur, 1, { s }, TX.cur, p, true);
	}
	else if (TX.cur > 0) {
		const std::string u = TX.ln[TX.cur - 1].s;
		tx_edit(TX.cur - 1, 2, { u + s }, TX.cur - 1, (int)u.size());
	}
}
static void tx_insert_line(const std::string& t) {	// 今の行の上に足す(続けて足すと、上から順に並ぶ)
	tx_edit(TX.cur, 0, { t }, TX.cur + 1, TX.col);
}
static void tx_range(int* a, int* b) {
	*a = TX.sel < 0 ? TX.cur : std::min(TX.sel, TX.cur);
	*b = TX.sel < 0 ? TX.cur : std::max(TX.sel, TX.cur);
}
static void tx_copy(bool cut) {
	int a, b;
	tx_range(&a, &b);
	TX.clip.clear();
	for (int i = a; i <= b; i++) TX.clip.push_back(TX.ln[i].s);
	TX.sel = -1;
	if (cut) tx_edit(a, b - a + 1, {}, a, 0);
	char s[64];
	snprintf(s, sizeof(s), cut ? T("%d 行を切り取りました", "%d line(s) cut") : T("%d 行をコピーしました", "%d line(s) copied"), b - a + 1);
	toast(s);
}
static void tx_paste() {
	if (TX.clip.empty()) { toast(T("コピーした行がありません", "Nothing copied")); return; }
	TX.sel = -1;
	tx_edit(TX.cur, 0, TX.clip, TX.cur + (int)TX.clip.size(), TX.col);
}
// 今の行をキーボードで直す。長い行は、カーソルの所から KB_LINE 文字だけ
static void tx_keyboard() {
	const std::string& s = TX.ln[TX.cur].s;
	int n = 0;
	for (int i = 0; i < (int)s.size(); i = ch_next(s, i)) n++;
	TX.kb_a = 0;
	TX.kb_b = (int)s.size();
	if (n > KB_LINE) {
		TX.kb_a = TX.kb_b = TX.col;
		for (int i = 0; i < KB_LINE; i++) TX.kb_b = ch_next(s, TX.kb_b);
	}
	kb_open(KB_TEXT_LINE, KT_TEXT, 0, s.substr(TX.kb_a, TX.kb_b - TX.kb_a), n > KB_LINE ? T("カーソルから 200 文字を直します", "200 characters from the cursor") : T("この行の文字", "Text of this line"));
}
static void tx_kb_line(const std::string& v) {
	std::string s = TX.ln[TX.cur].s;
	if (s.compare(TX.kb_a, TX.kb_b - TX.kb_a, v) == 0) return;
	s.replace(TX.kb_a, TX.kb_b - TX.kb_a, v);
	tx_edit(TX.cur, 1, { s }, TX.cur, TX.kb_a + (int)v.size());
}
// 命令の値の、はじめに入れておくもの: 上の行で最後に使われた値
static std::string tx_default(int k) {
	const std::string c = CMDS[k].cmd;
	if (c == "#") return "#";
	if (c == "#DELAY") return "0.1";
	if (c == "#BRANCHSTART") return "p,75,90";
	if (c != "#BPMCHANGE" && c != "#MEASURE" && c != "#SCROLL") return std::string();
	bool in = true;		// 今のコースの譜面の中
	for (int i = TX.cur; i >= 0; i--) {
		const std::string t = trim(TX.ln[i].s);
		if (t.empty()) continue;
		if (in && cmd_is(t, c.c_str())) return cmd_value(t);
		if (is_start(t)) in = false;
		std::string key, value;
		if (c == "#BPMCHANGE" && !in && header_line(t, &key, &value) && key == "BPM") return trim(strip_comment(value));
	}
	return c == "#BPMCHANGE" ? "120" : c == "#MEASURE" ? "4/4" : "1";
}

// ---- 譜面とつなぐ

static void tx_index(const std::string& text) {		// 小節の始まりが、何行目にあるか
	TX.ms.clear();
	TX.b0 = TX.b1 = 0;
	int pl;
	if (!find_block(text, E.course, E.player, &TX.b0, &TX.b1, &pl)) return;
	std::vector<MP> ms;
	parse_body(text.substr(TX.b0, TX.b1 - TX.b0), ms);
	size_t off = TX.b0, l0 = 0, e, n;
	int line = 0;
	next_line(text, 0, &e, &n);
	for (const MP& m : ms) {
		size_t p = off;
		const size_t q = off + m->raw.size();
		while (p < q && isspace((unsigned char)text[p])) p++;
		while (n <= p && n < text.size()) { l0 = n; line++; next_line(text, l0, &e, &n); }
		TX.ms.push_back(TxPos{ p, line, (int)(p - l0) });
		off = q;
	}
}
static void tx_goto(int mi) {
	if (TX.ms.empty()) return;
	const TxPos& p = TX.ms[std::max(0, std::min(mi, (int)TX.ms.size() - 1))];
	TX.cur = p.line;
	TX.col = p.col;
	TX.sel = -1;
	tx_clamp();
}
static void tx_free() {
	std::vector<std::string> clip;
	clip.swap(TX.clip);		// ほかの譜面にも貼り付けられるように残す
	TX = TextEdit();
	TX.clip.swap(clip);
}
static void tx_open() {
	const std::string text = compose();
	tx_free();
	g_tx_gen++;
	tx_split(text, TX.ln);
	TX.on = true;
	TX.sel = -1;
	E.sel = -1;
	E.pending = false;
	tx_index(text);
	tx_goto(E.m);
	TX.top = TX.cur - 4;
	set_panel(P_TEXT);
}
// カーソルが、ほかのコースの譜面の中にある時は、そのコースにする
static void tx_course_at(const std::string& text, size_t at, int* course, int* player) {
	int cur = COURSE_ONI, c0 = -1, p0 = 0;
	bool in_chart = false;
	for (size_t pos = 0, e, n; pos < text.size() && pos <= at; pos = n) {
		next_line(text, pos, &e, &n);
		const std::string line = text.substr(pos, e - pos);
		if (is_start(line)) {
			if (in_chart) continue;
			in_chart = true;
			const std::string u = to_upper(trim(strip_comment(line)));
			const size_t p = u.find('P');
			c0 = cur;
			p0 = p != std::string::npos && p + 1 < u.size() && u[p + 1] >= '1' && u[p + 1] <= '9' ? u[p + 1] - '0' : 0;
			continue;
		}
		if (is_end(line)) { if (n <= at) { in_chart = false; c0 = -1; } continue; }
		std::string k, v;
		if (!in_chart && header_line(line, &k, &v) && k == "COURSE") cur = tja_parse_course(strip_comment(v));
	}
	if (c0 >= 0 && c0 < COURSE_NUM) { *course = c0; *player = p0; }
}
// テキストを譜面として読み直す。元に戻す履歴は残す。譜面が 1 つも無ければ false
static bool tx_apply() {
	const std::string text = tx_text();
	const size_t at = tx_offset();
	int course = E.course, player = E.player;
	tx_course_at(text, at, &course, &player);
	const bool dirty = tx_dirty();
	const int m = E.m;
	if (dirty || course != E.course || player != E.player) {
		const Snap before = snap_now();
		std::vector<Snap> hist;
		hist.swap(E.undo);
		bool ok = load_block(text, course, player);
		if (!ok) {		// 編集していたコースが無くなった: 残っているコースを開く
			list_courses(text);
			const std::vector<CourseRef> cs = E.courses;
			for (size_t i = 0; i < cs.size() && !ok; i++) ok = load_block(text, cs[i].course, cs[i].player);
		}
		if (!ok) { E.undo.swap(hist); E.courses = before.courses; return false; }
		hist.push_back(before);
		if (hist.size() > UNDO_MAX) hist.erase(hist.begin());
		E.undo.swap(hist);
		if (dirty) E.rev = ++E.rev_next;	// コースを移っただけなら、中身は同じ
	}
	const std::string now = compose();
	if (now != text) {		// 足りない ',' や #END を足した
		std::vector<TxLine> l;
		tx_split(now, l);
		size_t a = 0, b = 0;
		const size_t mx = std::min(l.size(), TX.ln.size());
		while (a < mx && l[a] == TX.ln[a]) a++;
		while (b < mx - a && l[l.size() - 1 - b] == TX.ln[TX.ln.size() - 1 - b]) b++;
		tx_replace((int)a, (int)(TX.ln.size() - a - b), std::vector<TxLine>(l.begin() + a, l.end() - b), TX.cur, TX.col, false);
	}
	TX.base = TX.rev;
	tx_index(now);
	E.m = m;
	if (at >= TX.b0 && at <= TX.b1) for (int i = 0; i < (int)TX.ms.size() && (i == 0 || TX.ms[i].off <= at); i++) E.m = i;
	E.cell = 0;
	clamp_cursor();
	return true;
}
static bool tx_ready() {
	if (tx_apply()) return true;
	set_panel(P_TEXT_BAD);
	return false;
}
static void tx_close(int panel) {
	if (!tx_ready()) return;
	tx_free();
	set_panel(panel);
}
static void tx_play() { if (tx_ready()) start_play(false); }

// 音符の行か(命令・ヘッダ・コメントだけの行ではない)
static bool tx_note_line(const std::string& line, int* len) {
	const std::string t = strip_comment(line);
	*len = (int)t.size();
	size_t i = 0;
	while (i < t.size() && isspace((unsigned char)t[i])) i++;
	return i < t.size() && t[i] != '#' && (isdigit((unsigned char)t[i]) || t.find(':') == std::string::npos);
}
// カーソルの所の、コース・小節の番号・その小節の文字数
static std::string tx_info() {
	static int rev = -1, cur = -1, col = -1, lang = -1, gen = -1;
	static std::string info;
	if (rev == TX.rev && cur == TX.cur && col == TX.col && gen == g_tx_gen && lang == g_opt.lang) return info;
	rev = TX.rev; cur = TX.cur; col = TX.col; gen = g_tx_gen; lang = g_opt.lang;
	info.clear();
	int s = TX.cur;
	while (s >= 0 && !is_start(TX.ln[s].s) && !(is_end(TX.ln[s].s) && s < TX.cur)) s--;
	if (s < 0 || !is_start(TX.ln[s].s) || s == TX.cur) return info;
	int c = COURSE_ONI;
	for (int i = s; i >= 0; i--) {
		std::string k, v;
		if (header_line(TX.ln[i].s, &k, &v) && k == "COURSE") { c = tja_parse_course(strip_comment(v)); break; }
	}
	int bar = 1, cnt = 0;
	bool past = false, done = false;
	for (int i = s + 1; i < (int)TX.ln.size() && !done; i++) {
		const std::string& t = TX.ln[i].s;
		if (is_end(t)) break;
		int len, stop = 1 << 30;
		const bool notes = tx_note_line(t, &len);
		if (i == TX.cur) {
			stop = TX.col;
			if (stop > 0 && stop <= len && t[stop - 1] == ',' && trim(t.substr(stop, len - stop)).empty()) stop--;	// ',' を打った直後は、その小節
		}
		if (notes) for (int k = 0; k < len && !done; k++) {
			if (k >= stop) past = true;
			if (t[k] == ',') { if (past) done = true; else { bar++; cnt = 0; } }
			else if (isalnum((unsigned char)t[k])) cnt++;
		}
		if (i >= TX.cur) past = true;
	}
	char b[96];
	snprintf(b, sizeof(b), T("%s  %d小節目  %d文字", "%s  Bar %d  %d chars"), tr(COURSE_TEXT[c >= 0 && c < COURSE_NUM ? c : COURSE_ONI]), bar, cnt);
	info = b;
	return info;
}

#define TX_ROWS 14
static void tx_update(u32 kDown, u32 kHeld, u32 kRepeat) {
	const bool L = kHeld & KEY_L, R = kHeld & KEY_R;
	if (kRepeat & (KEY_DUP | KEY_DDOWN)) {
		if (L && TX.sel < 0) TX.sel = TX.cur;
		else if (!L && !R) TX.sel = -1;
		TX.cur += (kRepeat & KEY_DUP ? -1 : 1) * (R ? TX_ROWS - 2 : 1);
		tx_clamp();
	}
	if (kRepeat & (KEY_DLEFT | KEY_DRIGHT)) {
		const std::string& s = TX.ln[TX.cur].s;
		if (kRepeat & KEY_DLEFT) {
			if (R) TX.col = 0;
			else if (TX.col > 0) TX.col = ch_prev(s, TX.col);
			else if (TX.cur > 0) { TX.cur--; TX.col = (int)TX.ln[TX.cur].s.size(); }
		}
		else {
			if (R) TX.col = (int)s.size();
			else if (TX.col < (int)s.size()) TX.col = ch_next(s, TX.col);
			else if (TX.cur + 1 < (int)TX.ln.size()) { TX.cur++; TX.col = 0; }
		}
	}
	if (kDown & KEY_A) tx_keyboard();
	else if (kRepeat & KEY_Y) tx_backspace();
	else if (kDown & KEY_X) tx_play();
	else if (kDown & KEY_SELECT) { if (tx_ready()) g_result = EDITOR_TEST; }
	else if (kDown & KEY_START) tx_close(P_MENU);
}

// ---------------------------------------------------------------- 描画: 共通

static int note_sprite_of(char c) {
	switch (c) {
	case '1': return SPRITE_DON;
	case '2': return SPRITE_KATSU;
	case '3': case 'A': return SPRITE_BIG_DON;
	case '4': case 'B': return SPRITE_BIG_KATSU;
	case '5': case 'I': return SPRITE_ROLL_START;
	case '6': case 'H': return SPRITE_BIG_ROLL_START;
	case '7': return SPRITE_BALLOON;
	case '9': return SPRITE_KUSU_NOTE;
	case 'C': return SPRITE_BOMB;
	case 'D': return SPRITE_FUSE;
	case 'G': return SPRITE_KADON;
	case 'P': return SPRITE_DENDEN;
	}
	return -1;
}
static int roll_color(char c) { return c == '7' || c == '9' ? 0xFF8A3C : c == 'D' ? 0x9A62D8 : c == 'P' ? 0x5FA8E8 : UI_ROLL; }

static void draw_note_char(char c, float x, float y, float s) {
	if (c == 'F') {		// アドリブ(演奏中は見えない)
		draw_circle(x, y, 11 * s, UI_TEXT_DIM, 0.8f);
		draw_text(x, y - 13 * s * 0.55f, 0.42f * s, UI_TEXT, "F", ALIGN_CENTER);
		return;
	}
	if (c == '8') {
		draw_circle(x, y, 7 * s, UI_ROLL);
		draw_circle(x, y, 4 * s, UI_BG_BOTTOM);
		return;
	}
	if (c == '7') { draw_sprite_ex(SPRITE_BALLOON, x, y, s, 1.0f, 13.0f / 65, 0.5f); return; }	// 顔の中心を合わせる(右にゴムの部分がある)
	if (c == 'D' && !note_custom(SPRITE_FUSE)) {	// 導火線(時計)
		draw_circle(x, y, 14 * s, 0x1E1A50);
		draw_circle(x, y, 12.5f * s, 0x6A5ADC);
		draw_circle(x, y, 9 * s, 0xFFFDF2);
		C2D_DrawLine(x, y, color_rgb(0x2A2A3A), x, y - 7 * s, color_rgb(0x2A2A3A), 1.6f * s, 0.0f);
		C2D_DrawLine(x, y, color_rgb(0x2A2A3A), x + 5 * s, y + 2 * s, color_rgb(0x2A2A3A), 1.6f * s, 0.0f);
		return;
	}
	const int sp = note_sprite_of(c);
	if (sp >= 0) { draw_sprite_ex(sp, x, y, s); return; }
	draw_circle(x, y, 8 * s, UI_TEXT_DIM);	// 音符に無い文字
}

static std::string cmd_label(const std::string& t) {
	if (t.compare(0, 2, "//") == 0 || t.empty()) return std::string();
	if (cmd_is(t, "#BPMCHANGE")) return "BPM" + cmd_value(t);
	if (cmd_is(t, "#MEASURE")) return cmd_value(t);
	if (cmd_is(t, "#SCROLL")) return "HS" + cmd_value(t);
	if (cmd_is(t, "#GOGOSTART")) return "GOGO";
	if (cmd_is(t, "#GOGOEND")) return T("GOGO終", "GOGO end");
	if (cmd_is(t, "#LYRIC")) return T("歌詞", "Lyric");
	for (int i = 0; i < CMDS_NUM; i++) if (cmd_is(t, CMDS[i].cmd) && CMDS[i].cmd[1]) return T(CMDS[i].ja, CMDS[i].en);
	return t[0] == '#' ? t.substr(1) : t;
}

// 1 小節を描く。place(pos, &x, &y) が位置を決める。rows: 段の数(帯が段をまたぐ時に分ける)
struct Lane { float x, w, y[2], h; int rows; float inset; };
static void lane_xy(const Lane& l, double pos, float* x, float* y) {
	double p = pos * l.rows;
	int r = (int)p;
	if (r >= l.rows) r = l.rows - 1;
	*x = l.x + l.inset + (float)((p - r) * l.w);
	*y = l.y[r] + l.h / 2;
}
static void draw_measure(int mi, const Lane& l, float scale, bool counts) {
	const EdMeasure& m = *E.ms[mi];
	const int n = (int)m.notes.size();
	char roll = g_st[mi].roll;
	// 先頭の状態は、前の小節から続く連打
	double from = 0;
	auto bar = [&](char c, double a, double b, bool open_l, bool open_r) {
		for (int r = 0; r < l.rows; r++) {
			const double r0 = (double)r / l.rows, r1 = (double)(r + 1) / l.rows;
			if (b <= r0 || a >= r1) continue;
			const float x0 = a <= r0 && (open_l || a < r0) ? l.x : l.x + l.inset + (float)((a - r0) * l.rows * l.w);
			const float x1 = b >= r1 && (open_r || b > r1) ? l.x + l.w : std::min(l.x + l.w, l.x + l.inset + (float)((b - r0) * l.rows * l.w));
			const float hh = (c == '6' || c == 'H' || c == '9' ? 26 : 18) * scale;
			if (x1 > x0) draw_rect(x0, l.y[r] + (l.h - hh) / 2, x1 - x0, hh, roll_color(c), 0.8f);
		}
	};
	bool open_l = roll != 0;
	for (int i = 0; i < n; i++) {
		const char c = m.notes[i];
		if (roll && c != '0' && !is_roll_char(c)) { bar(roll, from, (double)i / n, open_l, false); roll = 0; open_l = false; }
		else if (!roll && is_roll_char(c)) { roll = c; from = (double)i / n; }
	}
	if (roll) bar(roll, from, 1, open_l, true);
	int k = (int)m.balloon.size();
	for (int i = n - 1; i >= 0; i--) {
		if (m.notes[i] == '0') continue;
		float x, y;
		lane_xy(l, (double)i / n, &x, &y);
		draw_note_char(m.notes[i], x, y, scale);
		if (is_count_char(m.notes[i])) {
			k--;
			if (counts && k >= 0) {
				char b[8];
				snprintf(b, sizeof(b), "%d", m.balloon[k]);
				draw_round_rect(x - 9, y + l.h / 2 - 11, 18, 10, 4, 0x000000, 0.65f);
				draw_text(x, y + l.h / 2 - 12, 0.36f, UI_GOLD, b, ALIGN_CENTER);
			}
		}
	}
}

static const char* course_name(int c) { return tr(COURSE_TEXT[c >= 0 && c < COURSE_NUM ? c : COURSE_ONI]); }

// ---------------------------------------------------------------- テキスト編集の描画

static float tx_width(const std::string& s, int a, int b, float size) {
	if (b <= a) return 0;
	float w, h;
	text_size(s.substr(a, b - a).c_str(), size, &w, &h);
	return w;
}
static int tx_note_color(char c) {
	switch (c) {
	case '1': case '3': case 'A': return 0xFF8A6A;
	case '2': case '4': case 'B': return 0x74CCF4;
	case '0': return 0x8A92BC;
	case ',': return UI_TEXT;
	}
	return isalnum((unsigned char)c) ? UI_ROLL : UI_TEXT;
}
// 1 行を、種類ごとに色を分けて描く。from: 描き始めるバイト位置
static void tx_draw_line(const std::string& s, int from, float x, float y, float size, float max_x) {
	struct Seg { int a, b, color; };
	std::vector<Seg> seg;
	int len;
	const bool notes = tx_note_line(s, &len);
	size_t i0 = 0;
	while (i0 < s.size() && isspace((unsigned char)s[i0])) i0++;
	if (notes) {
		// 見える所だけ、同じ色の続く所ごとに分ける。細かすぎる行は 1 色で描く
		const int end = std::min(len, ch_floor(s, from + 110));
		for (int i = from; i < end; ) {
			const int c = tx_note_color(s[i]);
			int k = i + 1;
			while (k < end && tx_note_color(s[k]) == c) k++;
			seg.push_back(Seg{ i, k, c });
			i = k;
		}
		if (seg.size() > 44) seg.assign(1, Seg{ from, end, UI_TEXT });
	}
	else if (i0 < s.size() && s[i0] == '#') seg.push_back(Seg{ 0, len, is_start(s) || is_end(s) ? 0xFFB070 : 0x8CE0B0 });
	else {
		const size_t c = s.find(':');
		if (c != std::string::npos && (int)c < len) { seg.push_back(Seg{ 0, (int)c + 1, UI_GOLD }); seg.push_back(Seg{ (int)c + 1, len, UI_TEXT }); }
		else seg.push_back(Seg{ 0, len, UI_TEXT });
	}
	if (len < (int)s.size()) seg.push_back(Seg{ len, (int)s.size(), UI_TEXT_DIM });
	for (const Seg& g : seg) {
		const int a = std::max(g.a, from), b = std::min(g.b, ch_floor(s, a + 150));
		if (b <= a) continue;
		float w = 0;
		draw_text(x, y, size, g.color, s.substr(a, b - a).c_str(), ALIGN_LEFT, &w);
		x += w;
		if (x > max_x) break;
	}
}
// カーソルが幅 w の中に見えるように、描き始める位置を決める
static int tx_scroll(const std::string& s, int from, int col, float size, float w) {
	from = ch_floor(s, from);
	if (col < from) from = ch_floor(s, std::max(0, col - 12));
	if (col - from > 160) from = ch_floor(s, col - 160);
	while (from < col && tx_width(s, from, col, size) > w) for (int i = 0; i < 6 && from < col; i++) from = ch_next(s, from);
	return from;
}
static bool tx_blink() { return fmod(sys_time(), 1.0) < 0.6; }

#define TX_LINE_H 14
#define TX_TEXT_X 36
#define TX_SIZE 0.44f
static void tx_draw_top() {
	int now = TX.cur, end = TX.cur;
	if (P.on && P.m < (int)TX.ms.size()) {		// 再生中: 今の小節の行
		now = end = TX.ms[P.m].line;
		if (P.m + 1 < (int)TX.ms.size()) end = std::max(now, TX.ms[P.m + 1].line - 1);
	}
	const int n = (int)TX.ln.size();
	if (now < TX.top + 2) TX.top = now - 2;
	if (now > TX.top + TX_ROWS - 3) TX.top = now - TX_ROWS + 3;
	if (TX.top > n - TX_ROWS) TX.top = n - TX_ROWS;
	if (TX.top < 0) TX.top = 0;
	int sa = -1, sb = -2;
	if (TX.sel >= 0) tx_range(&sa, &sb);
	if (TX.hline != TX.cur) { TX.hline = TX.cur; TX.hs[0] = TX.hs[1] = 0; }
	TX.hs[0] = tx_scroll(TX.ln[TX.cur].s, TX.hs[0], TX.col, TX_SIZE, TOP_WIDTH - TX_TEXT_X - 16);
	draw_set_text_on_top(false);	// お知らせの枠が、文字の上に出るように
	draw_rect(0, 22, TX_TEXT_X - 4, TX_ROWS * TX_LINE_H + 3, 0x14182F, 0.6f);
	char b[16];
	for (int r = 0; r < TX_ROWS && TX.top + r < n; r++) {
		const int i = TX.top + r;
		const float y = 24 + r * TX_LINE_H;
		const bool cur = i == TX.cur && !P.on, play = P.on && i >= now && i <= end;
		if (play) draw_rect(0, y, TOP_WIDTH, TX_LINE_H, 0x2C7A4C, 0.7f);
		else if (i >= sa && i <= sb) draw_rect(0, y, TOP_WIDTH, TX_LINE_H, 0x4A5AA8);
		else if (cur) draw_rect(0, y, TOP_WIDTH, TX_LINE_H, UI_PANEL_HI);
		snprintf(b, sizeof(b), "%d", i + 1);
		draw_text_fit(TX_TEXT_X - 7, y + 1, 0.38f, cur ? UI_GOLD : UI_TEXT_DIM, b, TX_TEXT_X - 9, ALIGN_RIGHT);
		const int from = i == TX.cur ? TX.hs[0] : 0;
		tx_draw_line(TX.ln[i].s, from, TX_TEXT_X, y, TX_SIZE, TOP_WIDTH);
		if (cur && tx_blink()) draw_rect(TX_TEXT_X + tx_width(TX.ln[i].s, from, TX.col, TX_SIZE) - 0.5f, y + 1, 1.5f, TX_LINE_H - 2, UI_GOLD);
	}
	if (n > TX_ROWS) {
		const float h = TX_ROWS * TX_LINE_H, k = std::max(10.0f, h * TX_ROWS / n);
		draw_rect(TOP_WIDTH - 3, 24 + (h - k) * TX.top / (n - TX_ROWS), 3, k, UI_TEXT_DIM);
	}
	draw_set_text_on_top(true);
}

static bool btn(float x, float y, float w, float h, const char* s, const touchPosition& tp, u32 kDown, bool on = false, float size = 0.44f);
static void panel_frame(const char* title);
static bool panel_back(const touchPosition& tp, u32 kDown);

static void tx_draw_bottom(const touchPosition& tp, u32 kDown, u32 kHeld) {
	const bool idle = !P.on;
	const std::string info = tx_info();
	panel_frame(info.empty() ? T("テキストで編集", "Edit as text") : info.c_str());

	// 今の行。触った所にカーソルを動かす
	{
		int& from = TX.hs[1];
		static bool drag = false;
		const float size = 0.5f, x0 = 10, w = 300;
		const std::string& s = TX.ln[TX.cur].s;
		if (!drag) from = tx_scroll(s, from, TX.col, size, w - 14);
		draw_round_rect(4, 26, 312, 21, 5, 0x14182F);
		draw_clip_begin(4, 26, 312, 21, BOTTOM_WIDTH);
		tx_draw_line(s, from, x0, 29, size, BOTTOM_WIDTH);
		draw_clip_end();
		if (idle && tx_blink()) draw_rect(x0 + tx_width(s, from, TX.col, size) - 0.5f, 28, 1.5f, 17, UI_GOLD);
		if (idle && (kDown & KEY_TOUCH) && hit_rect(tp, 0, 24, 320, 24)) drag = true;
		else if (!(kHeld & KEY_TOUCH)) drag = false;
		if (drag && idle) {
			float x = x0;
			int i = from;
			while (i < (int)s.size() && x < x0 + w) {
				const int k = ch_next(s, i);
				const float cw = tx_width(s, i, k, size);
				if (tp.px < x + cw / 2) break;
				x += cw;
				i = k;
			}
			TX.col = i;
		}
	}

	// 文字のキー。どの言語でも同じ並び
	static const char* const KEYS[28] = { "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "A", "B", "C", "D", "F", "G", "H", "I", "P", ",", ".", "/", "-", ":", "#", " ", "=", "+" };
	for (int i = 0; i < 28; i++) {
		const float x = 4 + (i % 8) * 39.2f, y = 50 + (i / 8) * 30;
		draw_round_rect(x, y, 37, 28, 6, UI_PANEL_HI);
		if (KEYS[i][0] == ' ') draw_text(x + 18.5f, y + 7, 0.42f, UI_TEXT, T("空白", "Space"), ALIGN_CENTER);
		else draw_text(x + 18.5f, y + 4, 0.62f, i < 19 ? tx_note_color(KEYS[i][0]) : UI_TEXT, KEYS[i], ALIGN_CENTER);
		if (idle && (kDown & KEY_TOUCH) && hit_rect(tp, x, y, 39, 30)) { se_play(SOUND_CLICK); TX.sel = -1; tx_type(KEYS[i]); }
	}
	if (btn(4 + 4 * 39.2f, 140, 76, 28, T("改行", "Enter"), tp, kDown) && idle) { TX.sel = -1; tx_enter(); }
	if (btn(4 + 6 * 39.2f, 140, 76, 28, T("1字消す", "Delete"), tp, kDown) && idle) { TX.sel = -1; tx_backspace(); }

	auto at = [&](int i, const char* s, bool on = false) { return btn(4 + (i % 5) * 62.6f, 172 + (i / 5) * 33, 61, 31, s, tp, kDown, on, 0.42f); };
	if (at(0, T("キーボード", "Keyboard")) && idle) tx_keyboard();
	if (at(1, T("命令", "Command")) && idle) set_panel(P_TEXT_CMD);
	if (at(2, T("コピー", "Copy"), TX.sel >= 0) && idle) tx_copy(false);
	if (at(3, T("切り取り", "Cut"), TX.sel >= 0) && idle) tx_copy(true);
	if (at(4, T("貼り付け", "Paste")) && idle) tx_paste();
	if (at(5, P.on ? T("停止", "Stop") : T("再生", "Play"), P.on)) { if (P.on) stop_play(true); else tx_play(); }
	if (at(6, T("試す", "Test")) && idle && tx_ready()) g_result = EDITOR_TEST;
	if (at(7, T("戻す", "Undo")) && idle) tx_step(false);
	if (at(8, T("やり直す", "Redo")) && idle) tx_step(true);
	if (at(9, T("保存", "Save"), modified()) && idle && tx_ready()) save();
	if (g_panel == P_TEXT && !g_kb.id && panel_back(tp, kDown) && idle) tx_close(P_MAIN);
}

// ---------------------------------------------------------------- 上画面

#define TOP_ROWS 5
#define TOP_ROW_H 38
#define LANE_X 36
#define LANE_W (TOP_WIDTH - LANE_X - 6)

void editor_draw_top() {
	refresh_state();
	ui_background(TOP_WIDTH, TOP_HEIGHT);
	char buf[96];
	if (!E.open) {
		ui_header(TOP_WIDTH, T("新しい譜面を作る", "New chart"), NULL);
		draw_text_fit(TOP_WIDTH / 2, 90, 0.6f, UI_TEXT, T("音源(ogg / mp3)を選んでください", "Choose an audio file (ogg / mp3)"), TOP_WIDTH - 40, ALIGN_CENTER);
		draw_text_fit(TOP_WIDTH / 2, 118, 0.45f, UI_TEXT_SUB, T("同じフォルダに、同じ名前の .tja を作ります", "A .tja with the same name is created next to it"), TOP_WIDTH - 40, ALIGN_CENTER);
		draw_text_fit(TOP_WIDTH / 2, 150, 0.42f, UI_TEXT_DIM, BR.dir.c_str(), TOP_WIDTH - 40, ALIGN_CENTER);
	}
	else if (TX.on) {
		tx_draw_top();
		std::string title = (modified() ? "* " : "") + E.song.file;
		snprintf(buf, sizeof(buf), T("%d / %d 行", "Line %d / %d"), TX.cur + 1, (int)TX.ln.size());
		ui_header(TOP_WIDTH, title.c_str(), buf);
	}
	else {
		const int cm = P.on ? P.m : E.m;
		int top = cm - 1;
		if (top > (int)E.ms.size() - TOP_ROWS) top = (int)E.ms.size() - TOP_ROWS;
		if (top < 0) top = 0;
		int sa = -1, sb = -2;
		if (E.sel >= 0) { sa = std::min(E.sel, E.m); sb = std::max(E.sel, E.m); }
		static const int bc[4] = BRANCH_COLORS;
		for (int r = 0; r < TOP_ROWS && top + r < (int)E.ms.size(); r++) {
			const int i = top + r;
			const EdState& st = g_st[i];
			const float y = 24 + r * TOP_ROW_H;
			const bool cur = i == cm, last = i == (int)E.ms.size() - 1;
			if (cur || (i >= sa && i <= sb)) draw_round_rect(2, y, TOP_WIDTH - 4, TOP_ROW_H - 1, 5, i >= sa && i <= sb ? 0x4A5AA8 : UI_PANEL_HI);
			if (last) snprintf(buf, sizeof(buf), "%s", T("終", "End"));
			else snprintf(buf, sizeof(buf), "%d", i + 1);
			draw_text_fit(18, y + 13, 0.46f, cur ? UI_GOLD : UI_TEXT_SUB, buf, 28, ALIGN_CENTER);
			if (st.branch) {
				static const char* const bn_ja[4] = { "", "普通", "玄人", "達人" };
				static const char* const bn_en[4] = { "", "N", "E", "M" };
				draw_text_fit(18, y + 25, 0.34f, bc[st.branch], g_opt.lang == LANG_JP ? bn_ja[st.branch] : bn_en[st.branch], 28, ALIGN_CENTER);
			}
			Lane l = { LANE_X, LANE_W, { y + 12, 0 }, 24, 1, 9 };
			if (last && E.ms[i]->notes.empty() && E.ms[i]->cmds.empty()) { draw_rect(l.x, y + 23, l.w, 1, UI_PANEL_LINE); continue; }
			draw_rect(l.x, l.y[0], l.w, l.h, st.gogo ? 0x5A2636 : 0x14182F);
			draw_rect(l.x, l.y[0], 2, l.h, st.branch ? bc[st.branch] : UI_TEXT_SUB);
			const double beats = st.ratio * 4;
			for (int k = 1; k < beats - 0.01 && k < 32; k++) draw_rect(l.x + l.inset + (float)(k / beats * l.w), l.y[0], 1, l.h, UI_PANEL_LINE);
			draw_measure(i, l, 0.72f, false);
			// 命令の札
			float tx = l.x;
			for (const EdCmd& c : E.ms[i]->cmds) {
				const std::string s = cmd_label(c.text);
				if (s.empty()) continue;
				const int n = std::max(1, (int)E.ms[i]->notes.size());
				float x = std::max(tx, l.x + (float)((double)c.step / n * l.w));
				float w, h;
				text_size(s.c_str(), 0.34f, &w, &h);
				if (x + w + 6 > TOP_WIDTH - 2) break;
				draw_round_rect(x, y + 1, w + 6, 10, 3, cmd_is(c.text, "#GOGOSTART") || cmd_is(c.text, "#GOGOEND") ? 0xB04028 : 0x3A6A9A);
				draw_text(x + 3, y, 0.34f, UI_TEXT, s.c_str());
				tx = x + w + 8;
			}
			// 位置の線
			if (cur) {
				const double p = P.on ? P.pos : (double)E.cell / E.div;
				draw_rect(l.x + l.inset + (float)(p * l.w) - 1, y + 10, 2, 28, P.on ? (P.rec ? 0xFF4040 : 0x60FF90) : UI_GOLD);
			}
		}
		snprintf(buf, sizeof(buf), "%s ★%s%s", course_name(E.course), trim(strip_comment(header_get("LEVEL", true))).c_str(), E.player >= 2 ? " 2P" : "");
		std::string title = (modified() ? "* " : "") + (E.song.title.empty() ? E.song.file : E.song.title);
		ui_header(TOP_WIDTH, title.c_str(), buf);
	}
	ui_footer_begin(TOP_WIDTH, TOP_HEIGHT);
	const char* keys[7];
	const char* labels[7];
	int n = 0;
	auto hint = [&](const char* k, const char* l) { if (n < 7) { keys[n] = k; labels[n++] = l; } };
	if (E.open && P.on) {
		hint("X", T("始めた所に戻る", "Stop"));
		hint("SELECT", T("ここで止める", "Stop here"));
		if (P.rec) hint("A/B", T("ドン・カッを録音", "Record Don / Ka"));
	}
	else if (g_panel == P_TEXT) {
		hint("A", T("キーボード", "Keyboard"));
		hint("B", T("譜面の画面へ", "Chart view"));
		hint("Y", T("1字消す", "Delete"));
		hint("X", T("再生", "Play"));
		hint("L", T("+↑↓ 範囲", "+Up/Down select"));
		hint("R", T("+↑↓ ページ", "+Up/Down page"));
	}
	else if (g_panel == P_TIMING) { hint("A", T("拍に合わせて押す", "Tap to the beat")); hint("B", tr(TEXT_HINT_BACK)); }
	else if (g_panel != P_MAIN) { hint("B", tr(TEXT_HINT_BACK)); if (g_panel == P_BROWSE) hint("A", tr(TEXT_HINT_OK)); }
	else {
		hint("A", T("ドン", "Don"));
		hint("B", T("カッ", "Ka"));
		hint("Y", T("消す", "Erase"));
		hint("R", T("+A/B 大", "+A/B big"));
		hint("L", T("+↑↓ 範囲", "+Up/Down select"));
		hint("X", T("再生", "Play"));
		hint("SELECT", T("試す", "Test"));
	}
	ui_hints(6, TOP_HEIGHT - 17, keys, labels, n, TOP_WIDTH - 12);
	if (sys_time() < E.toast_until) {
		draw_round_rect(30, 186, TOP_WIDTH - 60, 26, 9, 0x000000, 0.85f);
		draw_text_fit(TOP_WIDTH / 2, 191, 0.5f, UI_GOLD, E.toast.c_str(), TOP_WIDTH - 80, ALIGN_CENTER);
	}
	if (g_kb.id != KB_NONE) {
		draw_rect(0, 0, TOP_WIDTH, TOP_HEIGHT, 0x000000, 0.35f);
		draw_round_rect(TOP_WIDTH / 2 - 130, TOP_HEIGHT / 2 - 22, 260, 44, 12, UI_PANEL_HI);
		draw_text_fit(TOP_WIDTH / 2, TOP_HEIGHT / 2 - 9, 0.55f, UI_TEXT, tr(TEXT_KB_OPENING), 240, ALIGN_CENTER);
	}
}

// ---------------------------------------------------------------- 下画面

static const char TOOLS[16] = { '1', '2', '3', '4', '5', '6', '7', '9', '0', 'G', 'F', 'C', 'D', 'P', 'A', 'B' };
static const int DIVS[] = { 4, 8, 12, 16, 20, 24, 32, 40, 48, 64, 96, 192 };
#define DIVS_NUM ((int)(sizeof(DIVS) / sizeof(DIVS[0])))
#define GRID_X 4
#define GRID_W 312

static void set_div(int d) {
	E.cell = (int)((long long)E.cell * d / E.div);
	E.div = d;
	clamp_cursor();
}
static Lane grid_lane() {
	Lane l = { GRID_X, GRID_W, { 27, 69 }, 40, 2, 0 };
	if (E.div <= 8) { l.rows = 1; l.h = 82; }
	l.inset = l.w * l.rows / E.div / 2;
	return l;
}
static void move_cell(int d) {
	E.cell += d;
	if (E.cell < 0) { if (E.m > 0) { E.m--; E.cell = E.div - 1; } else E.cell = 0; }
	if (E.cell >= E.div) { if (E.m < (int)E.ms.size() - 1) { E.m++; E.cell = 0; } else E.cell = E.div - 1; }
}
static void move_measure(int d) { E.m += d; clamp_cursor(); }

// 連打の終わりを置く。始まりより前なら、待つのをやめる
static void finish_roll(int mi, int cell) {
	E.pending = false;
	const double p = (double)cell / E.div;
	if (mi < E.pend_m || (mi == E.pend_m && p <= E.pend_pos + 1e-9)) { toast(T("連打の終わりは、始まりより後に置いてください", "The end must come after the start")); return; }
	put_note(mi, cell, E.div, '8');
}
static void touch_cell(int cell) {
	E.cell = cell;
	if (E.pending) { finish_roll(E.m, cell); return; }
	int idx;
	const char now = char_at(*E.ms[E.m], cell, E.div, &idx);
	if (E.tool == '0') { put_note(E.m, cell, E.div, '0'); return; }
	if (now == E.tool) {
		if (is_count_char(now)) {	// 数を変える
			const int k = count_before(*E.ms[E.m], idx);
			const int v = k < (int)E.ms[E.m]->balloon.size() ? E.ms[E.m]->balloon[k] : 5;
			kb_open(KB_BALLOON, KT_INT, k, std::to_string(v), T("叩く数(1-9999)", "Number of hits (1-9999)"));
		}
		else put_note(E.m, cell, E.div, '0');
		return;
	}
	if (put_note(E.m, cell, E.div, E.tool) && is_roll_char(E.tool)) {
		E.pending = true;
		E.pend_m = E.m;
		E.pend_pos = (double)cell / E.div;
	}
}

static void open_measure_menu() { set_panel(P_MEASURE); }

void editor_update(u32 kDown, u32 kHeld, u32 kRepeat) {
	if (!E.open) return;
	update_play();
	clamp_cursor();
	if (P.on) {
		if (kDown & KEY_X) stop_play(true);
		else if (kDown & (KEY_SELECT | KEY_START)) { stop_play(false); if (TX.on) tx_goto(E.m); }
		else if (g_panel == P_MAIN) {
			for (int i = 0; i < KEYMAP_NUM; i++) if ((kDown & KEYMAP_MASK[i]) && !(KEYMAP_MASK[i] & KEY_X)) {
				if (g_opt.keymap[i] == KEYMAP_NONE) continue;
				const bool don = g_opt.keymap[i] == KEYMAP_DON;
				se_play(don ? SOUND_DON : SOUND_KATSU);
				if (P.rec) record_hit(don ? '1' : '2');
			}
		}
		return;
	}
	if (g_panel == P_TEXT && !g_kb.id) { tx_update(kDown, kHeld, kRepeat); return; }
	if (g_panel != P_MAIN) return;
	const bool L = kHeld & KEY_L, R = kHeld & KEY_R;
	if (kRepeat & (KEY_DUP | KEY_DDOWN)) {
		if (L && E.sel < 0) E.sel = E.m;		// L を押しながら上下で、小節の範囲を選ぶ
		else if (!L) E.sel = -1;
		move_measure(kRepeat & KEY_DUP ? -1 : 1);
	}
	if (R && (kDown & (KEY_DLEFT | KEY_DRIGHT))) {		// R + 左右: 分け方
		int k = 0;
		while (k + 1 < DIVS_NUM && DIVS[k] < E.div) k++;
		k += kDown & KEY_DLEFT ? -1 : 1;
		if (k >= 0 && k < DIVS_NUM) set_div(DIVS[k]);
	}
	else if (!R && (kRepeat & (KEY_DLEFT | KEY_DRIGHT))) move_cell(kRepeat & KEY_DLEFT ? -1 : 1);
	if (kDown & (KEY_A | KEY_B)) {
		if (E.pending) finish_roll(E.m, E.cell);
		else {
			const bool don = kDown & KEY_A;
			if (put_note(E.m, E.cell, E.div, R ? (don ? '3' : '4') : (don ? '1' : '2'))) { se_play(don ? SOUND_DON : SOUND_KATSU); move_cell(1); }
		}
	}
	else if (kDown & KEY_Y) { E.pending = false; put_note(E.m, E.cell, E.div, '0'); move_cell(1); }
	else if (kDown & KEY_X) start_play(R);
	else if (kDown & KEY_SELECT) g_result = EDITOR_TEST;
	else if (kDown & KEY_START) set_panel(P_MENU);
}

static bool btn(float x, float y, float w, float h, const char* s, const touchPosition& tp, u32 kDown, bool on, float size) {
	return ui_button(x, y, w, h, s, on, tp, kDown, size);
}
static void panel_frame(const char* title) {
	ui_background(BOTTOM_WIDTH, BOTTOM_HEIGHT);
	draw_rect(0, 0, BOTTOM_WIDTH, 24, UI_PANEL);
	draw_text_fit(10, 4, 0.5f, UI_TEXT, title, 230);
}
// 右上の「戻る」。B でも戻る
static bool panel_back(const touchPosition& tp, u32 kDown) { return btn(252, 2, 64, 20, tr(TEXT_HINT_BACK), tp, kDown) || (kDown & KEY_B); }

// 一覧(1 行 24 ドット、y から rows 行)。選ばれた番号を返す(-1 = なし)
static int list_panel(float y, int rows, int count, const touchPosition& tp, u32 kDown, u32 kHeld, u32 kRepeat, const std::function<void(int, float, bool)>& row) {
	if (kRepeat & KEY_DUP) g_pick--;
	if (kRepeat & KEY_DDOWN) g_pick++;
	if (kRepeat & (KEY_L | KEY_DLEFT)) g_pick -= rows;
	if (kRepeat & (KEY_R | KEY_DRIGHT)) g_pick += rows;
	static float drag_y = -1, drag_s = 0;
	static bool moved = false;
	int hit = -1;
	if ((kDown & KEY_TOUCH) && hit_rect(tp, 0, y, 300, rows * 24)) { drag_y = tp.py; drag_s = g_scroll; moved = false; }
	if (drag_y >= 0) {
		static u16 lx = 0, ly = 0;
		if (kHeld & KEY_TOUCH) {
			lx = tp.px; ly = tp.py;
			g_list_x = lx;
			if (fabsf(tp.py - drag_y) > 8) moved = true;
			if (moved) { g_scroll = (int)(drag_s + (drag_y - tp.py) / 24 + 0.5f); g_pick = std::max(g_scroll, std::min(g_pick, g_scroll + rows - 1)); }
		}
		else {
			if (!moved && lx < 300) hit = g_scroll + (int)((ly - y) / 24);
			drag_y = -1;
		}
	}
	if (g_pick >= count) g_pick = count - 1;
	if (g_pick < 0) g_pick = 0;
	if (kRepeat & (KEY_DUP | KEY_DDOWN | KEY_L | KEY_R | KEY_DLEFT | KEY_DRIGHT)) {
		if (g_pick < g_scroll) g_scroll = g_pick;
		if (g_pick >= g_scroll + rows) g_scroll = g_pick - rows + 1;
	}
	if (g_scroll > count - rows) g_scroll = count - rows;
	if (g_scroll < 0) g_scroll = 0;
	for (int r = 0; r < rows && g_scroll + r < count; r++) {
		const int i = g_scroll + r;
		draw_round_rect(6, y + r * 24 + 1, 296, 22, 5, i == g_pick ? UI_PANEL_HI : UI_PANEL);
		row(i, y + r * 24, i == g_pick);
	}
	if (count > rows) {
		const float h = rows * 24.0f, b = std::max(12.0f, h * rows / count);
		draw_round_rect(308, y, 5, h, 2, UI_PANEL);
		draw_round_rect(308, y + (h - b) * g_scroll / (count - rows), 5, b, 2, UI_TEXT_DIM);
	}
	if (kDown & KEY_A) hit = g_pick;
	if (hit < 0 || hit >= count) return -1;
	g_pick = hit;
	se_play(SOUND_CLICK);
	return hit;
}

static void draw_main(const touchPosition& tp, u32 kDown, u32 kHeld) {
	char buf[96];
	const int mi = P.on ? P.m : E.m;
	const EdState& st = g_st[mi];
	const bool last = mi == (int)E.ms.size() - 1;
	const bool idle = !P.on;
	ui_background(BOTTOM_WIDTH, BOTTOM_HEIGHT);

	// 小節の移動
	if (btn(3, 2, 28, 21, "<", tp, kDown) && idle) move_measure(-1);	// 選んでいる途中なら、範囲を広げる
	if (last) snprintf(buf, sizeof(buf), "%s", T("終わり", "End"));
	else snprintf(buf, sizeof(buf), T("%d / %d 小節", "Bar %d / %d"), mi + 1, real_measures());
	if (btn(33, 2, 84, 21, buf, tp, kDown, E.sel >= 0) && idle) open_measure_menu();
	if (btn(119, 2, 28, 21, ">", tp, kDown) && idle) move_measure(1);
	snprintf(buf, sizeof(buf), "BPM%g  %s  HS%s", st.bpm, st.meas.c_str(), st.scroll.c_str());
	draw_text_fit(152, 5, 0.42f, UI_TEXT_SUB, buf, 98);
	if (btn(254, 2, 63, 21, T("メニュー", "Menu"), tp, kDown) && idle) set_panel(P_MENU);

	// 今の小節
	const Lane l = grid_lane();
	const float cw = l.w * l.rows / E.div;
	const int per = E.div / l.rows;
	const double beats = st.ratio * 4;
	for (int r = 0; r < l.rows; r++) {
		draw_rect(l.x, l.y[r], l.w, l.h, st.gogo ? 0x4A2030 : 0x14182F);
		for (int i = 0; i < per; i++) {
			const int c = r * per + i;
			const double b = (double)c / E.div * beats;
			const bool beat = fabs(b - floor(b + 0.5)) < 1e-6;
			if (beat) draw_rect(l.x + i * cw, l.y[r], cw, l.h, 0xFFFFFF, 0.07f);
			if (cw >= 6 || beat) draw_rect(l.x + i * cw, l.y[r], 1, l.h, beat ? 0x8088B8 : UI_PANEL_LINE, beat ? 1.0f : 0.7f);
		}
		draw_rect(l.x + l.w - 1, l.y[r], 1, l.h, 0x8088B8);
	}
	{	// カーソル
		const int c = P.on ? (int)(P.pos * E.div) : E.cell;
		const int r = c / per;
		draw_rect(l.x + (c % per) * cw, l.y[r], cw, l.h, P.on ? (P.rec ? 0xFF4040 : 0x60FF90) : UI_GOLD, 0.35f);
	}
	const float sc = std::max(0.5f, std::min(1.0f, cw / 24));
	draw_measure(mi, l, sc, true);

	// マスのタッチ
	static int drag = -1;
	static bool drag_roll = false;
	auto cell_at = [&]() {
		if (tp.px < l.x || tp.px >= l.x + l.w) return -1;
		for (int r = 0; r < l.rows; r++) if (tp.py >= l.y[r] && tp.py < l.y[r] + l.h + 2) return r * per + std::min(per - 1, (int)((tp.px - l.x) / cw));
		return -1;
	};
	if (idle && (kDown & KEY_TOUCH)) {
		const int c = cell_at();
		if (c >= 0) {
			touch_cell(c);
			drag = c;
			drag_roll = E.pending;
			se_play(SOUND_CLICK);
		}
	}
	else if (drag >= 0 && (kHeld & KEY_TOUCH)) {
		const int c = cell_at();
		if (c >= 0 && c != drag) {
			if (E.tool == '0' && idle) put_note(E.m, c, E.div, '0');	// 消しゴムはなぞれる
			drag = c;
			if (drag_roll) E.cell = c;
		}
	}
	else if (drag >= 0) {	// 離した: 連打をなぞって置いた時は、離した所が終わり
		if (drag_roll && E.pending && E.pend_m == E.m && (double)drag / E.div > E.pend_pos + 1e-9) finish_roll(E.m, drag);
		drag = -1;
	}

	// 命令
	{
		std::string s;
		for (const EdCmd& c : E.ms[mi]->cmds) { const std::string t = cmd_label(c.text); if (!t.empty()) s += (s.empty() ? "" : "  ") + t; }
		const bool none = s.empty();
		if (none) s = T("命令なし(BPM・拍子・ゴーゴーなどを足す)", "No commands (add BPM, time signature, Go-Go...)");
		draw_round_rect(4, 112, 312, 16, 5, UI_PANEL);
		draw_text_fit(12, 113, 0.4f, none ? UI_TEXT_DIM : UI_TEXT, E.pending ? T("連打の終わりをタッチしてください(次の小節でも可)", "Touch the end of the roll (later bars are fine)") : s.c_str(), 296);
		if (idle && (kDown & KEY_TOUCH) && hit_rect(tp, 4, 112, 312, 16)) { se_play(SOUND_CLICK); set_panel(P_CMD); return; }
	}

	// 音符を選ぶ
	for (int i = 0; i < 16; i++) {
		const float x = 4 + (i % 8) * 39.2f, y = 131 + (i / 8) * 34;
		const bool on = TOOLS[i] == E.tool;
		draw_round_rect(x, y, 37, 32, 6, on ? UI_ACCENT : UI_PANEL);
		const float cx = x + 18.5f, cy = y + 16;
		if (TOOLS[i] == '0') draw_text(cx, cy - 8, 0.46f, UI_TEXT, T("消す", "Erase"), ALIGN_CENTER);
		else {
			if (TOOLS[i] == '5' || TOOLS[i] == '6') draw_rect(cx, cy - (TOOLS[i] == '6' ? 8 : 6), 15, TOOLS[i] == '6' ? 16 : 12, UI_ROLL);
			draw_note_char(TOOLS[i], cx - (TOOLS[i] == '5' || TOOLS[i] == '6' ? 5 : TOOLS[i] == '7' ? 9 : 0), cy, TOOLS[i] == '9' || TOOLS[i] == 'P' ? 0.72f : TOOLS[i] == '7' ? 0.5f : TOOLS[i] == '6' ? 0.66f : 0.8f);
			if (TOOLS[i] == 'A' || TOOLS[i] == 'B') {	// 手つなぎの大音符
				float tw, th;
				text_size(T("手", "Hand"), 0.34f, &tw, &th);
				draw_round_rect(x + 35 - tw - 4, y + 20, tw + 4, 11, 4, 0x101426, 0.85f);
				draw_text(x + 33, y + 20.5f, 0.34f, UI_TEXT, T("手", "Hand"), ALIGN_RIGHT);
			}
		}
		if ((kDown & KEY_TOUCH) && hit_rect(tp, x, y, 37, 32)) { E.tool = TOOLS[i]; E.pending = false; se_play(SOUND_CLICK); }
	}

	// 再生など
	const float by = 201, bh = 36;
	if (btn(4, by, 50, bh, P.on && !P.rec ? T("停止", "Stop") : T("再生", "Play"), tp, kDown, P.on && !P.rec)) { if (P.on) stop_play(true); else start_play(false); }
	if (btn(57, by, 50, bh, P.on && P.rec ? T("停止", "Stop") : T("録音", "Rec"), tp, kDown, P.on && P.rec)) { if (P.on) stop_play(true); else start_play(true); }
	if (btn(110, by, 50, bh, T("試す", "Test"), tp, kDown) && idle) g_result = EDITOR_TEST;
	snprintf(buf, sizeof(buf), "1/%d", E.div);
	if (btn(163, by, 50, bh, buf, tp, kDown) && idle) set_panel(P_DIV);
	if (btn(216, by, 50, bh, T("戻す", "Undo"), tp, kDown) && idle) step_history(E.undo, E.redo);
	if (btn(269, by, 47, bh, T("やり直す", "Redo"), tp, kDown) && idle) step_history(E.redo, E.undo);
}

static void leave() {
	stop_play(false);
	timing_stop();
	E.open = false;
	g_result = EDITOR_EXIT;
}

int editor_draw_bottom(const touchPosition& tp, u32 kDown, u32 kHeld, u32 kRepeat) {
	refresh_state();
	g_result = g_result == EDITOR_TEST ? EDITOR_TEST : EDITOR_NONE;
	static int shown = -1;
	if (shown != g_panel) {		// 画面を切り替えたボタンを、次の画面の操作にしない
		shown = g_panel;
		kDown = kRepeat = 0;
	}
	char buf[128];
	switch (g_panel) {
	case P_MAIN:
		draw_main(tp, g_kb.id ? 0 : kDown, kHeld);
		break;

	case P_DIV:
		panel_frame(T("1小節をいくつに分けるか", "Grid (steps per bar)"));
		for (int i = 0; i < DIVS_NUM; i++) {
			snprintf(buf, sizeof(buf), "1/%d", DIVS[i]);
			if (btn(10 + (i % 4) * 76, 40 + (i / 4) * 52, 70, 44, buf, tp, kDown, DIVS[i] == E.div, 0.55f)) { set_div(DIVS[i]); set_panel(P_MAIN); }
		}
		draw_text_fit(160, 206, 0.42f, UI_TEXT_SUB, T("R + ←→ でも変えられます", "R + Left/Right also changes it"), 300, ALIGN_CENTER);
		if (panel_back(tp, kDown)) set_panel(P_MAIN);
		break;

	case P_MENU: {
		panel_frame(T("メニュー", "Menu"));
		const float w = 148, h = 32;
		auto at = [&](int i, const std::string& s, bool on = false) { return btn(8 + (i % 2) * 156, 29 + (i / 2) * 35, w, h, s.c_str(), tp, kDown, on, 0.47f); };
		if (at(0, T("保存", "Save"), modified())) { if (save()) set_panel(P_MAIN); }
		else if (at(1, T("終わる", "Close"))) { if (modified()) set_panel(P_EXIT); else leave(); }
		else if (at(2, T("曲の情報", "Song info"))) set_panel(P_INFO);
		else if (at(3, T("BPM・OFFSETを測る", "Measure BPM / offset"))) { set_panel(P_TIMING); timing_start(); }
		else if (at(4, T("コース", "Courses"))) set_panel(P_COURSE);
		else if (at(5, T("小節の操作", "Bar tools"))) set_panel(P_MEASURE);
		else if (at(6, T("テキストで編集", "Edit as text"))) tx_open();
		else if (at(8, std::string(T("試し演奏: ", "Test play: ")) + (E.test_auto ? T("オート", "Auto") : T("自分で叩く", "Manual")))) E.test_auto = !E.test_auto;
		else if (at(9, std::string(T("拍の音: ", "Metronome: ")) + tr(E.metronome ? TEXT_ON : TEXT_OFF), E.metronome)) E.metronome = !E.metronome;
		else if (snprintf(buf, sizeof(buf), T("再生の速さ: x%g", "Playback speed: x%g"), E.speed), at(10, buf)) E.speed = E.speed > 0.9 ? 0.75 : E.speed > 0.6 ? 0.5 : 1.0;
		else if (at(7, T("新しい譜面を作る", "New chart"))) {
			if (modified()) toast(T("先に保存してください", "Please save first"));
			else { BR.from_edit = true; browse(E.song.dir); }
		}
		else if (g_panel == P_MENU && (panel_back(tp, kDown) || (kDown & KEY_START))) set_panel(P_MAIN);
		break;
	}

	case P_MEASURE: {
		int a, b;
		sel_range(&a, &b);
		if (E.sel >= 0) snprintf(buf, sizeof(buf), T("小節の操作(%d-%d)", "Bar tools (%d-%d)"), a + 1, b + 1);
		else snprintf(buf, sizeof(buf), T("小節の操作(%d)", "Bar tools (%d)"), a + 1);
		panel_frame(buf);
		const float w = 98, h = 34;
		auto at = [&](int i, const char* s, bool on = false) { return btn(8 + (i % 3) * 103, 32 + (i / 3) * 39, w, h, s, tp, kDown, on); };
		bool done = true;
		if (at(0, T("コピー", "Copy"))) do_copy();
		else if (at(1, T("音符を貼り付け", "Paste notes"))) do_paste(false);
		else if (at(2, T("挿入して貼り付け", "Paste (insert)"))) do_paste(true);
		else if (at(3, T("前に1小節足す", "Insert before"))) do_insert(false);
		else if (at(4, T("後に1小節足す", "Insert after"))) do_insert(true);
		else if (at(5, T("小節を削除", "Delete bars"))) do_delete();
		else if (at(6, T("音符を全部消す", "Clear notes"))) do_clear();
		else if (at(7, T("ドン・カッ入替", "Swap Don/Ka"))) do_swap();
		else if (at(8, T("分岐にする", "Make a branch"))) do_branch();
		else if (at(9, T("最初の小節へ", "First bar"))) { E.m = 0; E.sel = -1; }
		else if (at(10, T("最後の小節へ", "Last bar"))) { E.m = real_measures(); E.sel = -1; }
		else if (at(11, E.sel >= 0 ? T("選択をやめる", "Unselect") : T("ここから選ぶ", "Select from here"), E.sel >= 0)) {
			if (E.sel >= 0) E.sel = -1;
			else { E.sel = E.m; toast(T("<  > で終わりの小節へ動かしてください", "Move to the last bar with <  >")); }
		}
		else done = false;
		draw_text_fit(160, 196, 0.4f, UI_TEXT_SUB, T("L を押しながら ↑↓ で、範囲を選べます", "Hold L and press Up/Down to select a range"), 300, ALIGN_CENTER);
		if (done || panel_back(tp, kDown)) set_panel(P_MAIN);
		break;
	}

	case P_CMD: {
		snprintf(buf, sizeof(buf), T("命令(%d小節目)", "Commands (bar %d)"), E.m + 1);
		panel_frame(buf);
		const std::vector<EdCmd>& cs = E.ms[E.m]->cmds;
		const int n = std::max(1, (int)E.ms[E.m]->notes.size());
		int del = -1;
		if (cs.empty()) draw_text_fit(160, 90, 0.48f, UI_TEXT_DIM, T("この小節に命令はありません", "No commands in this bar"), 290, ALIGN_CENTER);
		const int hit = list_panel(28, 7, (int)cs.size(), tp, kDown, kHeld, kRepeat, [&](int i, float y, bool) {
			const int g = gcd_i(cs[i].step, n);
			char p[24];
			if (cs[i].step == 0) snprintf(p, sizeof(p), "%s", T("先頭", "Start"));
			else snprintf(p, sizeof(p), "%d/%d", cs[i].step / g, n / g);
			draw_text_fit(14, y + 5, 0.4f, UI_GOLD, p, 40);
			draw_text_fit(58, y + 4, 0.45f, UI_TEXT, cs[i].text.c_str(), 180);
			draw_round_rect(250, y + 3, 48, 18, 5, 0x8A3040);
			draw_text(274, y + 5, 0.4f, UI_TEXT, T("消す", "Delete"), ALIGN_CENTER);
		});
		if (hit >= 0) {
			if (!(kDown & KEY_A) && g_list_x >= 246) del = hit;
			else kb_open(KB_CMD_EDIT, KT_TEXT, hit, cs[hit].text, T("命令", "Command"));
		}
		if (del >= 0) { push_undo(); EdMeasure& m = edit_measure(E.m); m.cmds.erase(m.cmds.begin() + del); reduce(m); }
		snprintf(buf, sizeof(buf), T("命令を足す(カーソルの位置 %d/%d)", "Add a command (at the cursor, %d/%d)"), E.cell, E.div);
		if (btn(8, 202, 304, 32, buf, tp, kDown)) set_panel(P_CMD_ADD);
		else if (panel_back(tp, kDown)) set_panel(P_MAIN);
		break;
	}

	case P_CMD_ADD:
		panel_frame(T("足す命令を選ぶ", "Choose a command"));
		for (int i = 0; i < CMDS_NUM; i++) {
			if (!btn(6 + (i % 3) * 104, 28 + (i / 3) * 30, 100, 27, T(CMDS[i].ja, CMDS[i].en), tp, kDown, false, 0.42f)) continue;
			if (CMDS[i].type < 0) { add_command(CMDS[i].cmd, CMDS[i].at_start); set_panel(P_CMD); }
			else kb_open(KB_CMD_NEW, CMDS[i].type, i, kind_default(i), T(CMDS[i].ja, CMDS[i].en));
			break;
		}
		if (g_panel == P_CMD_ADD && panel_back(tp, kDown)) set_panel(P_CMD);
		break;

	case P_INFO: {
		panel_frame(T("曲の情報", "Song info"));
		const int hit = list_panel(28, 7, HEAD_NUM, tp, kDown, kHeld, kRepeat, [&](int i, float y, bool) {
			draw_text_fit(14, y + 5, 0.42f, UI_TEXT_SUB, T(HEAD[i].ja, HEAD[i].en), 118);
			draw_text_fit(138, y + 4, 0.45f, UI_TEXT, header_get(HEAD[i].key, HEAD[i].course).c_str(), 158);
		});
		if (hit >= 0) kb_open(KB_HEADER, HEAD[hit].type, hit, strip_comment(header_get(HEAD[hit].key, HEAD[hit].course)), T(HEAD[hit].ja, HEAD[hit].en));
		// OFFSET は、再生して聞きながら少しずつ動かす
		draw_text(10, 208, 0.42f, UI_TEXT_SUB, "OFFSET");
		const int d[4] = { -10, -1, 1, 10 };
		for (int i = 0; i < 4; i++) {
			snprintf(buf, sizeof(buf), "%+dms", d[i]);
			if (btn(62 + i * 46, 202, 43, 30, buf, tp, kDown, false, 0.4f)) {
				push_undo();
				snprintf(buf, sizeof(buf), "%.3f", parse_double(strip_comment(header_get("OFFSET", false)), 0) + d[i] / 1000.0);
				header_set("OFFSET", false, buf);
			}
		}
		if (btn(250, 202, 62, 30, P.on ? T("停止", "Stop") : T("再生", "Play"), tp, kDown, P.on)) { if (P.on) stop_play(true); else start_play(false); }
		if (panel_back(tp, kDown)) { stop_play(true); set_panel(P_MAIN); }
		break;
	}

	case P_COURSE: {
		panel_frame(T("コース", "Courses"));
		const int hit = list_panel(28, 7, (int)E.courses.size(), tp, kDown, kHeld, kRepeat, [&](int i, float y, bool) {
			const CourseRef& c = E.courses[i];
			draw_rect(8, y + 4, 4, 16, ui_course_color(c.course));
			snprintf(buf, sizeof(buf), "%s%s", course_name(c.course), c.player >= 2 ? " (2P)" : c.player == 1 ? " (1P)" : "");
			draw_text(20, y + 4, 0.48f, UI_TEXT, buf);
			if (c.course == E.course && c.player == E.player) draw_text(292, y + 5, 0.42f, UI_GOLD, T("編集中", "Editing"), ALIGN_RIGHT);
		});
		if (hit >= 0) switch_course(E.courses[hit].course, E.courses[hit].player);
		else if (btn(8, 202, 304, 32, T("コースを足す", "Add a course"), tp, kDown)) set_panel(P_COURSE_ADD);
		else if (panel_back(tp, kDown)) set_panel(P_MAIN);
		break;
	}

	case P_COURSE_ADD: {
		panel_frame(T("コースを足す", "Add a course"));
		int n = 0;
		for (int c = COURSE_EASY; c <= COURSE_EDIT; c++) {
			bool have = false;
			for (const CourseRef& r : E.courses) if (r.course == c) have = true;
			if (have) continue;
			const float y = 34 + n++ * 38;
			draw_rect(10, y + 6, 4, 18, ui_course_color(c));
			draw_text_fit(22, y + 7, 0.5f, UI_TEXT, course_name(c), 80);
			if (btn(108, y, 98, 32, T("空で足す", "Empty"), tp, kDown)) { add_course(c, false); return EDITOR_NONE; }
			if (btn(212, y, 100, 32, T("今の譜面を写す", "Copy this one"), tp, kDown)) { add_course(c, true); return EDITOR_NONE; }
		}
		if (n == 0) draw_text_fit(160, 100, 0.5f, UI_TEXT_SUB, T("すべてのコースがあります", "All courses already exist"), 290, ALIGN_CENTER);
		if (panel_back(tp, kDown)) set_panel(P_COURSE);
		break;
	}

	case P_TIMING: {
		panel_frame(T("BPM・OFFSETを測る", "Measure BPM / offset"));
		draw_text_fit(160, 28, 0.42f, UI_TEXT_SUB, T("小節の頭から、曲に合わせて 1 拍ごとに叩いてください", "Tap every beat with the music, starting on the first beat of a bar"), 304, ALIGN_CENTER);
		const bool fl = sys_time() - TM.flash < 0.1;
		draw_circle(160, 100, fl ? 50 : 46, fl ? UI_ACCENT : 0xB03A24);
		draw_text(160, 90, 0.6f, UI_TEXT, T("ここを叩く", "Tap here"), ALIGN_CENTER);
		if ((kDown & KEY_A) || ((kDown & KEY_TOUCH) && hit_rect(tp, 60, 46, 200, 108))) timing_tap();
		if (TM.bpm > 0) snprintf(buf, sizeof(buf), "BPM %g   OFFSET %.3f   (%d)", TM.bpm, -TM.start, (int)TM.taps.size());
		else snprintf(buf, sizeof(buf), T("あと %d 回", "%d more"), std::max(0, 4 - (int)TM.taps.size()));
		draw_text(160, 160, 0.55f, UI_GOLD, buf, ALIGN_CENTER);
		if (btn(8, 190, 98, 40, T("BPMに使う", "Use BPM"), tp, kDown) && TM.bpm > 0) { push_undo(); snprintf(buf, sizeof(buf), "%g", TM.bpm); header_set("BPM", false, buf); toast(std::string("BPM ") + buf); }
		if (btn(111, 190, 98, 40, T("両方に使う", "Use both"), tp, kDown) && TM.bpm > 0) {
			push_undo();
			snprintf(buf, sizeof(buf), "%g", TM.bpm);
			header_set("BPM", false, buf);
			snprintf(buf, sizeof(buf), "%.3f", -TM.start);
			header_set("OFFSET", false, buf);
			toast(T("BPM と OFFSET に入れました", "BPM and offset set"));
		}
		if (btn(214, 190, 98, 40, T("最初から", "Restart"), tp, kDown)) timing_start();
		if (panel_back(tp, kDown)) { timing_stop(); set_panel(P_MAIN); }
		break;
	}

	case P_BROWSE: {
		panel_frame(T("音源を選ぶ", "Choose an audio file"));
		if (BR.names.empty()) draw_text_fit(160, 100, 0.48f, UI_TEXT_DIM, T("フォルダも音源もありません", "No folders or audio files"), 290, ALIGN_CENTER);
		const int hit = list_panel(28, 8, (int)BR.names.size(), tp, kDown, kHeld, kRepeat, [&](int i, float y, bool) {
			draw_round_rect(12, y + 7, 14, 10, 2, BR.is_dir[i] ? UI_GOLD : UI_ACCENT2);
			draw_text_fit(34, y + 4, 0.46f, UI_TEXT, BR.names[i].c_str(), 260);
		});
		if (hit >= 0) {
			const std::string n = BR.names[hit];
			if (n == "..") browse(BR.dir.substr(0, BR.dir.rfind('/')));
			else if (BR.is_dir[hit]) browse(path_join(BR.dir, n));
			else create_chart(n);
		}
		else if (panel_back(tp, kDown)) {
			if (BR.from_edit && E.open) set_panel(P_MENU);
			else leave();
		}
		break;
	}

	case P_TEXT:
		tx_draw_bottom(tp, g_kb.id ? 0 : kDown, kHeld);
		break;

	case P_TEXT_CMD:
		panel_frame(T("今の行の上に入れる命令を選ぶ", "Command to insert above this line"));
		for (int i = 0; i < CMDS_NUM; i++) {
			if (!btn(6 + (i % 3) * 104, 28 + (i / 3) * 30, 100, 27, T(CMDS[i].ja, CMDS[i].en), tp, kDown, false, 0.42f)) continue;
			if (CMDS[i].type < 0) { tx_insert_line(CMDS[i].cmd); set_panel(P_TEXT); }
			else kb_open(KB_TEXT_CMD, CMDS[i].type, i, tx_default(i), T(CMDS[i].ja, CMDS[i].en));
			break;
		}
		if (g_panel == P_TEXT_CMD && panel_back(tp, kDown)) set_panel(P_TEXT);
		break;

	case P_TEXT_BAD:
		panel_frame(T("譜面を読めません", "The chart cannot be read"));
		draw_text_fit(160, 44, 0.45f, UI_TEXT_SUB, T("#START から始まる譜面が見つかりません", "There is no chart starting with #START"), 300, ALIGN_CENTER);
		if (btn(30, 76, 260, 42, T("テキストに戻って直す", "Go back and fix the text"), tp, kDown, false, 0.52f) || panel_back(tp, kDown)) set_panel(P_TEXT);
		else if (btn(30, 128, 260, 42, T("テキストの変更を捨てる", "Discard the text changes"), tp, kDown, false, 0.52f)) { tx_free(); set_panel(P_MAIN); }
		break;

	case P_EXIT:
		panel_frame(T("保存していない編集があります", "There are unsaved changes"));
		if (btn(30, 50, 260, 42, T("保存して終わる", "Save and close"), tp, kDown, false, 0.52f)) { if (save()) leave(); }
		else if (btn(30, 102, 260, 42, T("保存しないで終わる", "Close without saving"), tp, kDown, false, 0.52f)) leave();
		else if (btn(30, 154, 260, 42, T("編集を続ける", "Keep editing"), tp, kDown, false, 0.52f) || panel_back(tp, kDown)) set_panel(P_MAIN);
		break;

	case P_RECOVER:
		panel_frame(T("保存せずに終わった編集があります", "Unsaved changes were kept"));
		draw_text_fit(160, 40, 0.45f, UI_TEXT_SUB, T("前に、保存する前にアプリが終わったようです", "The app was closed before saving"), 300, ALIGN_CENTER);
		if (btn(30, 70, 260, 42, T("続きから編集する", "Continue from there"), tp, kDown, false, 0.52f)) {
			std::string raw;
			if (read_whole_file(unsaved_path(), raw, CHART_MAX) && load_block(decode_text(raw), E.course, E.player)) E.rev = ++E.rev_next;
			else toast(T("読めませんでした", "Could not read it"));
			set_panel(P_MAIN);
		}
		else if (btn(30, 122, 260, 42, T("捨てて、保存した譜面を開く", "Discard and open the saved chart"), tp, kDown, false, 0.52f)) { remove(unsaved_path().c_str()); set_panel(P_MAIN); }
		break;
	}
	const int r = g_result;
	g_result = EDITOR_NONE;
	return r;
}

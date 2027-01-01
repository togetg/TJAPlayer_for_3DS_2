#pragma once
#include "common.h"
#include "tja.h"
#include <string>
#include <vector>

// 譜面エディタ: TJA の 1 コースを、上画面で小節を見ながら、下画面のタッチとボタンで書き換える
// 触っていない小節・ほかのコース・コメントは、書かれていた文字のまま残す

// 開く。TJA でない・読めない時は false
bool editor_open(const SongEntry& song, int course);
// 新しい譜面を作る(音源を選ぶ画面から始める)。dir: はじめに見せるフォルダ
void editor_open_new(const std::string& dir);

enum EDITOR_RESULT {
	EDITOR_NONE = 0,
	EDITOR_EXIT,		// 閉じる
	EDITOR_TEST,		// 今の小節から試しに演奏する(editor_test で渡す)
};
void editor_update(u32 kDown, u32 kHeld, u32 kRepeat);
void editor_draw_top();
int editor_draw_bottom(const touchPosition& tp, u32 kDown, u32 kHeld, u32 kRepeat);

// 試し演奏に渡すもの
struct EditorTest {
	SongEntry song;
	std::string text;	// 譜面(UTF-8)
	int course, player;
	double start;		// 始める小節の時刻
	bool auto_play;
};
bool editor_test(EditorTest* out);
void editor_test_end(double t, bool ok);	// 戻ってきた(t: 止めた時刻)

// キーボードは描画フレームの外で開く
bool editor_kb_pending();
void editor_handle_kb();

// 閉じた後: 書き換えた(作った)曲。読むと空になる
void editor_take_saved(std::vector<SongEntry>& out);
void editor_suspend();		// ホーム画面などから戻った: 再生を止める
void editor_emergency_save();	// 保存していない編集があるままアプリを終わる: 別のファイルに残す

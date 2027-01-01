#pragma once
#include "common.h"
#include "tja.h"

struct GameResult {
	int score;
	int perfect;
	int nice;
	int bad;
	int mine;		// 叩いた爆弾と、爆発した導火線の数
	int roll;
	int max_combo;
	bool cleared;
};

enum GAME_LOAD_RESULT {
	GAME_OK = 0,
	GAME_CHART_ERROR,
	GAME_WAVE_NOT_FOUND,
	GAME_WAVE_NOT_OGG,
	GAME_REPLAY_CHANGED,	// リプレイを残した後に譜面が変わった
};

int game_load(const SongEntry& song, int course);	// 譜面と音源を読み込む
// 裏のスレッドで読み込む(選曲画面の曲を止める・設定の保存も含む)。読み終わるまで game_load_poll は false
bool game_load_begin(const SongEntry& song, int course);
// リプレイ: 次の game_load_begin で、この記録を再生する(中身は移す)
struct ReplayData;
void game_set_replay(ReplayData& data);
bool game_is_replay();
void game_replay_hits(int* don, int* katsu);	// 直前の game_update で再生した叩き(下画面の太鼓を動かすため)
bool game_take_replay(ReplayData* out);			// 遊び終わった演奏の記録を取り出す(記録していなければ false)
// エンドレス(COURSE:EndlessDan): 合格条件を読んで始める。読めなければ false
bool game_endless_begin(const SongEntry& song);
bool game_is_endless();
bool game_endless_next();	// 今の曲を条件を満たして終えていれば、数を引き継いで true(次の曲を game_load_begin で読む)
void game_endless_end();
int game_endless_cleared();
// 譜面エディタの試し演奏: 次の game_load_begin で、ファイルの代わりに text の譜面を読み、start(譜面の時刻)の少し前から始める
void game_set_test(const std::string& text, double start, bool auto_play, int player);
bool game_is_test();
bool game_load_is_test();	// 読み込んでいるのが試し演奏か
bool game_test_finished();	// 試し演奏で譜面の終わりまで来た
double game_test_time();	// 試し演奏の今の時刻
bool game_load_poll(int* result);					// 読み終わったら true(result に GAME_LOAD_RESULT)
const std::string& game_error_file();			// 見つからない・読めない音楽ファイルの名前(WAVE:)
void game_draw_loading();							// 読み込み中の上画面
void game_restart();								// はじめから
void game_unload();									// 音楽スレッドを止めて解放

// 1フレーム分の進行と上画面の描画。don/katsu はこのフレームの入力回数
void game_update(int don, int katsu);
void game_set_paused(bool paused);
void game_suspend();	// ホーム画面へ行く・ふたを閉じる直前に呼ぶ(時計と音を止める)。戻ったら game_set_paused(true) でポーズにする
bool game_is_paused();
void game_rewind_music();	// ポーズ中に呼ぶ。音楽だけ先に進んでしまった時に、止めた時刻から流し直せるようにする
float game_fade_alpha();	// 結果画面へ移る時の暗転の濃さ(0〜1)。上画面は game_update が描く
double game_anim_time();		// 飾りの動き(背景の流れ・炎など)に使う時刻(秒)。ポーズ中は止まる
bool game_is_finished();
void game_get_result(GameResult* r);

// リザルト画面(上画面)
void game_draw_denden_bottom(float x, float y);	// 下画面のでんでん太鼓(叩いている間だけ描く)
void game_draw_result();
// リザルト画面に出す王冠と記録更新(saved: 記録したか。オートでは記録しない)
void game_set_result_error();	// 成績を書けなかった(SD カードの空きが無いなど)
void game_set_result_info(int crown, bool new_record, bool saved);

// れんしゅう(とくしゅ)
bool game_is_practice();
// ポーズ中の下画面。戻り値 0: 再開 1: はじめから 2: 曲選択へ -1: なし
int game_practice_window(const touchPosition& tp, u32 kDown, u32 kRepeat);
void game_practice_prepare_resume();	// 再開の前(カウントダウンの前)に呼ぶ

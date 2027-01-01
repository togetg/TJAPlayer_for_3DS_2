#pragma once
#include "common.h"
#include "tja.h"

// リプレイ: 遊び終わった演奏を、曲・コースごとに最後の 1 回だけ残す(sdmc:/tjafiles/replay/)
// 演奏の 1 フレームごとの譜面の時刻と、そこで叩いた数を記録する。再生では同じ時刻に同じ処理をするので、結果も同じになる
#define REPLAY_DIR TJA_ROOT_DIR "/replay/"

struct ReplayData {
	// 遊んだ時の設定
	double speed, offset, random, judge_perfect, judge_nice, judge_bad, judge_adj, song_speed;
	unsigned special;
	int player;
	bool swap, shinuchi, fix_scroll;
	int compat;
	unsigned seed;			// ランダム・雪崩・掃海の種
	unsigned chart_sum;		// 譜面の中身の確認の値(譜面が書き換わっていたら再生しない)
	int score;
	std::string frames;		// 記録(replay_put / replay_get)
};

// 記録に 1 フレーム足す。last は前の時刻(マイクロ秒。はじめは 0)
void replay_put(std::string& frames, long long* last, long long us, int don, int katsu);
// pos から 1 フレーム読む。終わりなら false
bool replay_get(const std::string& frames, size_t* pos, long long* last, int* don, int* katsu);

bool replay_exists(const SongEntry& song, int course);
bool replay_load(const SongEntry& song, int course, ReplayData& out);
// 裏のスレッドで書く
void replay_save_begin(const SongEntry& song, int course, ReplayData& data);	// data の中身は移す
bool replay_save_busy();
void replay_save_finish();		// 書き終わるまで待つ

#include "bgimage.h"
#include <citro2d.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_BMP
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmisleading-indentation"
#pragma GCC diagnostic ignored "-Wsign-compare"
#include "stb_image.h"
#pragma GCC diagnostic pop

#define BG_W TOP_WIDTH			// 400
#define BG_H TOP_HEIGHT			// 240
#define BG_TW 512
#define BG_TH 256
#define BG_MAX_PIXELS (4096 * 4096)

// 上画面の下側に敷く絵(BGIMG:)
#define LOW_H 96
#define LOW_TH 128
#define LOW_Y (TOP_HEIGHT - LOW_H)

struct BgTex { C3D_Tex tex; Tex3DS_SubTexture sub; Tex3DS_Texture t3x; bool ready; };
static BgTex g_full = {}, g_low = {};

// 8x8 タイル内の並び(Z 字)
static inline u32 morton8(u32 x, u32 y) {
	x = (x | (x << 2)) & 0x33; x = (x | (x << 1)) & 0x55;
	y = (y | (y << 2)) & 0x33; y = (y | (y << 1)) & 0x55;
	return x | (y << 1);
}

#define IMAGE_READ_SIZE (32 * 1024)	// 標準の 1KB ずつでは、SD カードを読む回数が多くなりすぎる

static void tex_free(BgTex& g) {
	if (g.ready) { C3D_TexDelete(&g.tex); if (g.t3x) Tex3DS_TextureFree(g.t3x); }
	g.ready = false;
	g.t3x = NULL;
}

// 画像を bw×bh に合わせて読む(texw×texh はそれが入るテクスチャの大きさ)
static bool tex_load(BgTex& g, const std::string& path, const int bw, const int bh, const int texw, const int texh) {

	tex_free(g);
	if (path.empty()) return false;
	FILE* fp = fopen(path.c_str(), "rb");
	if (!fp) return false;
	setvbuf(fp, NULL, _IOFBF, IMAGE_READ_SIZE);
	int w, h, comp;
	if (!stbi_info_from_file(fp, &w, &h, &comp) || w <= 0 || h <= 0 || (long long)w * h > BG_MAX_PIXELS) {
		fclose(fp);
		return false;
	}
	unsigned char* img = stbi_load_from_file(fp, &w, &h, &comp, 3);
	fclose(fp);
	if (!img) return false;

	if (!C3D_TexInit(&g.tex, texw, texh, GPU_RGBA8)) {
		stbi_image_free(img);
		return false;
	}
	memset(g.tex.data, 0, g.tex.size);

	// 出す所を覆うように拡大縮小して、はみ出す所は真ん中で切る
	double sc = (double)w / bw;
	if ((double)h / bh < sc) sc = (double)h / bh;
	double ox = (w - bw * sc) / 2, oy = (h - bh * sc) / 2;
	u32* dst = (u32*)g.tex.data;
	for (int y = 0; y < bh; y++) {
		int y0 = (int)(oy + y * sc), y1 = (int)(oy + (y + 1) * sc);
		if (y1 <= y0) y1 = y0 + 1;
		if (y1 > h) y1 = h;
		if (y0 >= h) y0 = h - 1;
		int ystep = (y1 - y0 + 3) / 4;	// 1 画素に使う元の画素は縦横 4 つまで(重くならないよう間引く)
		for (int x = 0; x < bw; x++) {
			int x0 = (int)(ox + x * sc), x1 = (int)(ox + (x + 1) * sc);
			if (x1 <= x0) x1 = x0 + 1;
			if (x1 > w) x1 = w;
			if (x0 >= w) x0 = w - 1;
			int xstep = (x1 - x0 + 3) / 4;
			u32 r = 0, gr = 0, b = 0, n = 0;
			for (int sy = y0; sy < y1; sy += ystep) {
				const unsigned char* p = img + ((size_t)sy * w + x0) * 3;
				for (int sx = x0; sx < x1; sx += xstep, p += xstep * 3) {
					r += p[0]; gr += p[1]; b += p[2]; n++;
				}
			}
			if (n == 0) n = 1;
			u32 off = (((y >> 3) * (texw >> 3) + (x >> 3)) << 6) + morton8(x & 7, y & 7);
			dst[off] = ((r / n) << 24) | ((gr / n) << 16) | ((b / n) << 8) | 0xFF;
		}
	}
	stbi_image_free(img);
	C3D_TexFlush(&g.tex);
	C3D_TexSetFilter(&g.tex, GPU_LINEAR, GPU_LINEAR);

	g.sub.width = bw;
	g.sub.height = bh;
	g.sub.left = 0.0f;
	g.sub.top = 1.0f;
	g.sub.right = (float)bw / texw;
	g.sub.bottom = 1.0f - (float)bh / texh;
	g.ready = true;
	return true;
}

// .t3x(tex3ds で作ったもの)。はじめの絵を使う
static bool tex_load_t3x(BgTex& g, const std::string& path) {
	tex_free(g);
	FILE* fp = fopen(path.c_str(), "rb");
	if (!fp) return false;
	setvbuf(fp, NULL, _IOFBF, IMAGE_READ_SIZE);
	g.t3x = Tex3DS_TextureImportStdio(fp, &g.tex, NULL, false);
	fclose(fp);
	if (!g.t3x) return false;
	g.ready = true;
	if (Tex3DS_GetNumSubTextures(g.t3x) < 1) { tex_free(g); return false; }
	g.sub = *Tex3DS_GetSubTexture(g.t3x, 0);
	if (g.sub.width == 0 || g.sub.height == 0) { tex_free(g); return false; }
	C3D_TexSetFilter(&g.tex, GPU_LINEAR, GPU_LINEAR);
	return true;
}

bool bgimage_load(const std::string& path) { return tex_load(g_full, path, BG_W, BG_H, BG_TW, BG_TH); }

bool bgimage_load_lower(const std::string& path) {
	if (path.size() > 4 && strcasecmp(path.c_str() + path.size() - 4, ".t3x") == 0) return tex_load_t3x(g_low, path);
	return tex_load(g_low, path, BG_W, LOW_H, BG_TW, LOW_TH);
}

void bgimage_draw_lower() {
	if (!g_low.ready) return;
	C2D_Image im = { &g_low.tex, &g_low.sub };
	C2D_DrawImageAt(im, 0, LOW_Y, 0.0f, NULL, (float)BG_W / g_low.sub.width, (float)LOW_H / g_low.sub.height);
}

void bgimage_free() {
	tex_free(g_full);
	tex_free(g_low);
}

bool bgimage_ready() {
	return g_full.ready;
}

void bgimage_draw(float alpha) {

	if (!g_full.ready) return;
	C2D_Image im = { &g_full.tex, &g_full.sub };
	C2D_ImageTint tint;
	C2D_AlphaImageTint(&tint, alpha);
	C2D_DrawImageAt(im, 0, 0, 0.0f, alpha < 1.0f ? &tint : NULL, 1.0f, 1.0f);
}

unsigned char* image_load_rgba(const char* path, int* w, int* h) {
	int comp;
	FILE* fp = fopen(path, "rb");
	if (!fp) return NULL;
	setvbuf(fp, NULL, _IOFBF, IMAGE_READ_SIZE);
	unsigned char* p = stbi_load_from_file(fp, w, h, &comp, 4);
	fclose(fp);
	return p;
}

bool image_size(const char* path, int* w, int* h) {
	int comp;
	return stbi_info(path, w, h, &comp) != 0;
}

void image_free(unsigned char* p) {
	if (p) stbi_image_free(p);
}

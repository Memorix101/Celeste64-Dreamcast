#include "sprites.h"
#include "gfx.h"
#include <stdio.h>
#include <malloc.h>
#include <string.h>
#include <vector>

namespace Sprites
{
	using Gfx::SpriteVertex;
	using Gfx::Texture;

	struct Batch { Texture* tex; u32 first, count; };

	// a single buffer per frame: the renderer only reads the vertices in Gfx::EndFrame
	static constexpr u32 PoolVerts = 24576;
	static SpriteVertex* pool;
	static u32 cursor;
	static std::vector<Batch> batches3D, batchesPost;
	static Texture* pendTex;
	static u32 pendFirst, pendCount;
	static bool additive;

	struct Glyph { u32 code; float x, y, w, advance; };
	static std::vector<Glyph> glyphs;
	static Texture* fontTex;
	static Texture* fontOutlineTex;
	static float fontTexW = 1, fontTexH = 1, fontH = 1;

	Texture* White() { return Gfx::White(); }

	void Init()
	{
		pool = (SpriteVertex*)memalign(32, sizeof(SpriteVertex) * PoolVerts);

		// game font (tools/convert.py: convert_font)
		FILE* f = fopen(DATA_ROOT "font_ui.bin", "rb");
		if (f)
		{
			u32 h[4];
			fread(h, 4, 4, f);
			fontTexW = (float)h[1];
			fontTexH = (float)h[2];
			fontH = (float)h[3];
			glyphs.resize(h[0]);
			for (auto& g : glyphs)
			{
				fread(&g.code, 4, 1, f);
				fread(&g.x, 4, 4, f);
			}
			fclose(f);
		}
		fontTex = Gfx::GetTexture("font_ui", false);
		fontOutlineTex = Gfx::GetTexture("font_ui_outline", false);
	}

	void BeginFrame()
	{
		cursor = 0;
		batches3D.clear();
		batchesPost.clear();
		pendCount = 0;
	}

	static SpriteVertex* alloc(u32 n)
	{
		if (cursor + n > PoolVerts) return nullptr;
		SpriteVertex* v = &pool[cursor];
		cursor += n;
		return v;
	}

	static inline u32 toARGB(Color4 c)
	{
		u32 r = (u32)(Calc::Clamp(c.r, 0, 1) * 255), g = (u32)(Calc::Clamp(c.g, 0, 1) * 255);
		u32 b = (u32)(Calc::Clamp(c.b, 0, 1) * 255), a = (u32)(Calc::Clamp(c.a, 0, 1) * 255);
		return (a << 24) | (r << 16) | (g << 8) | b;
	}

	// u, t in the 3DS convention (t = 1 at the top); the PVR has its origin at the top
	static inline void setVertex(SpriteVertex& v, Vec3 p, float u, float t, u32 argb)
	{
		v.x = p.x; v.y = p.y; v.z = p.z;
		v.u = u; v.v = 1.0f - t;
		v.argb = argb;
	}

	// two triangles A-B-D, B-D-C (as a strip); texture corners like Foster (top-left, top-right, bottom-right, bottom-left)
	static bool pushQuad(Vec3 a, Vec3 b, Vec3 c, Vec3 d, float u0, float t0, float u1, float t1, Color4 col, u32& first)
	{
		// one 4-vertex strip per quad (Gfx::DrawSprites): a, b, d, c
		SpriteVertex* v = alloc(4);
		if (!v) return false;
		first = (u32)(v - pool);
		const u32 argb = toARGB(col);
		setVertex(v[0], a, u0, t0, argb);
		setVertex(v[1], b, u1, t0, argb);
		setVertex(v[2], d, u0, t1, argb);
		setVertex(v[3], c, u1, t1, argb);
		return true;
	}

	void Clear3D() { batches3D.clear(); batchesPost.clear(); }

	void Quad(Texture* tex, Vec3 a, Vec3 b, Vec3 c, Vec3 d, Color4 color, bool post)
	{
		if (!tex) return;
		u32 first;
		if (!pushQuad(a, b, c, d, 0, 1, 1, 0, color, first)) return;
		std::vector<Batch>& list = post ? batchesPost : batches3D;
		if (!list.empty() && list.back().tex == tex && list.back().first + list.back().count == first)
			list.back().count += 4;
		else
			list.push_back({ tex, first, 4 });
	}

	void QuadUV(Texture* tex, Vec3 a, Vec3 b, Vec3 c, Vec3 d, Vec2 uvA, Vec2 uvC, Color4 color)
	{
		if (!tex) return;
		u32 first;
		if (!pushQuad(a, b, c, d, uvA.x, uvA.y, uvC.x, uvC.y, color, first)) return;
		batches3D.push_back({ tex, first, 4 });
	}

	void Billboard(Texture* tex, Vec3 at, float size, Color4 color, Vec3 camLeft, Vec3 camUp, bool post)
	{
		Vec3 left = camLeft * size, up = camUp * size;
		Quad(tex, at + left + up, at - left + up, at - left - up, at + left - up, color, post);
	}

	void Billboards(Texture* tex, const Vec3* at, int count, float size, Color4 color, Vec3 camLeft, Vec3 camUp)
	{
		if (!tex || count <= 0) return;
		SpriteVertex* v = alloc(4 * count);
		if (!v) return;
		const u32 first = (u32)(v - pool);
		const u32 argb = toARGB(color);
		const Vec3 l = camLeft * size, u = camUp * size;
		// corners a = +l+u, b = -l+u, c = -l-u, d = +l-u, as a strip a, b, d, c (pushQuad)
		const Vec3 oa = l + u, ob = u - l, od = l - u, oc = -l - u;
		for (int i = 0; i < count; i++, v += 4)
		{
			const Vec3 p = at[i];
			setVertex(v[0], p + oa, 0, 1, argb);
			setVertex(v[1], p + ob, 1, 1, argb);
			setVertex(v[2], p + od, 0, 0, argb);
			setVertex(v[3], p + oc, 1, 0, argb);
		}
		if (!batches3D.empty() && batches3D.back().tex == tex && batches3D.back().first + batches3D.back().count == first)
			batches3D.back().count += 4 * count;
		else
			batches3D.push_back({ tex, first, 4 * (u32)count });
	}

	void Flush3D()
	{
		if (batches3D.empty() && batchesPost.empty()) return;
		// SpriteRenderer: BlendMode.Premultiply, DepthCompare.Less without depth writes
		Gfx::SetBlend(Gfx::Blend::Premul);
		Gfx::SetCull(false);
		Gfx::SetDepth(Gfx::Depth::Test);
		for (const Batch& b : batches3D)
			Gfx::DrawSprites(b.tex, pool + b.first, b.count, false);
		// Post: DepthCompare.Always
		Gfx::SetDepth(Gfx::Depth::Always);
		for (const Batch& b : batchesPost)
			Gfx::DrawSprites(b.tex, pool + b.first, b.count, false);
		batches3D.clear();
		batchesPost.clear();
		Gfx::ResetState();
	}

	// ---------------------------------------------------------------- 2D
	void Begin2D()
	{
		pendCount = 0;
		additive = false;
		Gfx::SetBlend(Gfx::Blend::Premul);
		Gfx::SetCull(false);
		Gfx::SetDepth(Gfx::Depth::Always);
	}

	void Flush2D()
	{
		if (!pendCount) return;
		Gfx::DrawSprites(pendTex, pool + pendFirst, pendCount, true);
		pendCount = 0;
	}

	void SetAdditive(bool on)
	{
		Flush2D();
		additive = on;
		Gfx::SetBlend(on ? Gfx::Blend::Additive : Gfx::Blend::Premul);
	}

	// pending 2D batch: closed when the texture or state changes (like Foster's Batcher)
	static void queue2D(Texture* tex, u32 first, u32 count)
	{
		if (tex != pendTex || first != pendFirst + pendCount)
		{
			Flush2D();
			pendTex = tex;
			pendFirst = first;
		}
		pendCount += count;
	}

	static void draw2D(Texture* tex, Vec2 a, Vec2 b, Vec2 c, Vec2 d, float u0, float t0, float u1, float t1, Color4 col)
	{
		u32 first;
		if (!tex || !pushQuad(Vec3(a, 0), Vec3(b, 0), Vec3(c, 0), Vec3(d, 0), u0, t0, u1, t1, col, first)) return;
		queue2D(tex, first, 4);
	}

	void Image2DUV(Texture* tex, Vec2 a, Vec2 b, Vec2 c, Vec2 d, Vec2 uvA, Vec2 uvC, Color4 color)
	{
		draw2D(tex, a, b, c, d, uvA.x, uvA.y, uvC.x, uvC.y, color);
	}

	void Rect2D(float x, float y, float w, float h, Color4 color)
	{
		draw2D(White(), Vec2(x, y), Vec2(x + w, y), Vec2(x + w, y + h), Vec2(x, y + h), 0, 1, 1, 0, color);
	}

	void Triangle2D(Vec2 a, Vec2 b, Vec2 c, Color4 color)
	{
		// a quad with its last corner repeated (the second triangle is degenerate)
		SpriteVertex* v = alloc(4);
		if (!v) return;
		u32 first = (u32)(v - pool);
		const u32 argb = toARGB(color);
		setVertex(v[0], Vec3(a, 0), 0, 0, argb);
		setVertex(v[1], Vec3(b, 0), 0, 0, argb);
		setVertex(v[2], Vec3(c, 0), 0, 0, argb);
		setVertex(v[3], Vec3(c, 0), 0, 0, argb);
		queue2D(White(), first, 4);
	}

	void Image2D(Texture* tex, float x, float y, float w, float h, Color4 color)
	{
		draw2D(tex, Vec2(x, y), Vec2(x + w, y), Vec2(x + w, y + h), Vec2(x, y + h), 0, 1, 1, 0, color);
	}

	static const Glyph* findGlyph(char ch)
	{
		unsigned c = (unsigned char)ch;
		if (c >= 32 && c - 32 < glyphs.size() && glyphs[c - 32].code == c) return &glyphs[c - 32];
		for (const Glyph& g : glyphs)
			if (g.code == c) return &g;
		return nullptr;
	}

	float LineHeight() { return fontH; }

	float TextWidth(const char* text)
	{
		return TextSize(text).x;
	}

	Vec2 TextSize(const char* text)
	{
		float w = 0, line = 0;
		int lines = 1;
		for (const char* c = text; *c; c++)
		{
			if (*c == '\n') { w = fmaxf(w, line); line = 0; lines++; continue; }
			const Glyph* g = findGlyph(*c);
			line += g ? g->advance : fontH * 0.4f;
		}
		return Vec2(fmaxf(w, line), lines * fontH);
	}

	static void textPass(const char* text, float x, float y, Color4 color, int maxChars, float scale = 1, bool outline = false)
	{
		Texture* tex = outline ? fontOutlineTex : fontTex;
		const float pad = outline ? 1.0f : 0.0f;   // the outline extends 1 px on each side
		float x0 = x;
		int n = 0;
		for (const char* c = text; *c && (maxChars < 0 || n < maxChars); c++, n++)
		{
			if (*c == '\n') { x = x0; y += fontH * scale; continue; }
			const Glyph* g = findGlyph(*c);
			if (!g) { x += fontH * 0.4f * scale; continue; }
			if (*c != ' ')
			{
				float u0 = (g->x - pad) / fontTexW, u1 = (g->x + g->w + pad) / fontTexW;
				float t0 = 1.0f - g->y / fontTexH, t1 = 1.0f - (g->y + fontH) / fontTexH;
				float w = (g->w + 2 * pad) * scale, h = fontH * scale, gx = x - pad * scale;
				draw2D(tex, Vec2(gx, y), Vec2(gx + w, y), Vec2(gx + w, y + h), Vec2(gx, y + h), u0, t0, u1, t1, color);
			}
			x += g->advance * scale;
		}
	}

	float Text2D(const char* text, float x, float y, Color4 color, bool outline, int maxChars, float scale)
	{
		// UI.Text: black outline (pre-rendered in the outline atlas) with the text on top
		if (outline)
			textPass(text, x, y, Color4(1, 1, 1, 1) * color.a, maxChars, scale, true);
		textPass(text, x, y, color, maxChars, scale);
		return TextWidth(text) * scale;
	}

	void RectRounded2D(float x, float y, float w, float h, float r, Color4 color)
	{
		Rect2D(x, y + r, w, h - 2 * r, color);
		Rect2D(x + r, y, w - 2 * r, r, color);
		Rect2D(x + r, y + h - r, w - 2 * r, r, color);
	}

	void End2D()
	{
		Flush2D();
		Gfx::ResetState();
	}
}

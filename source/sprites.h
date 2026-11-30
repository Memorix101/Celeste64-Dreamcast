// Sprites and 2D drawing (SpriteRenderer.cs + Batcher for the UI).
// Colors are premultiplied, as in Foster: Color * 0.5 also scales alpha.
#pragma once
#include "platform.h"
#include "gfx.h"
#include "math3d.h"

struct Color4
{
	float r = 1, g = 1, b = 1, a = 1;
	constexpr Color4() = default;
	constexpr Color4(float r, float g, float b, float a) : r(r), g(g), b(b), a(a) {}
	static Color4 FromRGB(u32 rgb, float alpha = 1.0f)
	{
		return { ((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, alpha };
	}
	Color4 operator*(float s) const { return { r * s, g * s, b * s, a * s }; }
};

namespace Sprites
{
	void Init();
	// at the start of each frame (swaps the vertex buffer)
	void BeginFrame();

	// ---- 3D: accumulated, then drawn with Flush3D
	void Clear3D();
	// post = drawn on top of everything (Sprite.Post in the original)
	void Quad(Gfx::Texture* tex, Vec3 a, Vec3 b, Vec3 c, Vec3 d, Color4 color, bool post = false);
	void Billboard(Gfx::Texture* tex, Vec3 at, float size, Color4 color, Vec3 camLeft, Vec3 camUp, bool post = false);
	// many billboards of the same size and color (snow)
	void Billboards(Gfx::Texture* tex, const Vec3* at, int count, float size, Color4 color, Vec3 camLeft, Vec3 camUp);
	// 3D quad with its own UVs: uvA = corner a (top-left), uvC = corner c (bottom-right)
	void QuadUV(Gfx::Texture* tex, Vec3 a, Vec3 b, Vec3 c, Vec3 d, Vec2 uvA, Vec2 uvC, Color4 color);
	// draws the accumulated 3D sprites (depth test without depth writes, premultiplied blending)
	void Flush3D();

	// ---- 2D in original pixels (400x240, the game window)
	void Begin2D();
	// additive blending for whatever is drawn next (until End2D or SetAdditive(false))
	void SetAdditive(bool on);
	void Image2DUV(Gfx::Texture* tex, Vec2 a, Vec2 b, Vec2 c, Vec2 d, Vec2 uvA, Vec2 uvC, Color4 color);
	void Rect2D(float x, float y, float w, float h, Color4 color);
	void Triangle2D(Vec2 a, Vec2 b, Vec2 c, Color4 color);
	void Image2D(Gfx::Texture* tex, float x, float y, float w, float h, Color4 color);
	// text in the game font (Renogare at 240p scale); supports '\n'. maxChars < 0 = all
	float Text2D(const char* text, float x, float y, Color4 color, bool outline = true, int maxChars = -1, float scale = 1);
	float TextWidth(const char* text);
	Vec2 TextSize(const char* text);
	float LineHeight();
	void RectRounded2D(float x, float y, float w, float h, float r, Color4 color);
	void End2D();
	// flushes the pending 2D batch (before changing states manually)
	void Flush2D();

	// 8x8 white texture for solid shapes
	Gfx::Texture* White();
}

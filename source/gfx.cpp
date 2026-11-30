#include "gfx.h"
#include <kos.h>
#include <dc/pvr.h>
#include <dc/matrix.h>
#include <dc/sq.h>
#include <stdio.h>
#include <malloc.h>
#include <string.h>
#include <stddef.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace Gfx
{
	// ---------------------------------------------------------------- screen
	// 640x480; the game viewport (5:3) is centered with black bars above and below
	static constexpr float ScreenW = 640, ScreenH = 480;
	static constexpr float Scale2D = ScreenW / GameW;              // 1.6
	static constexpr float VpW = ScreenW, VpH = GameH * Scale2D;  // 640x384
	static constexpr float VpX = 0, VpY = (ScreenH - VpH) / 2;      // 48

	// near-plane clipping for 2D (the PVR does not clip anything behind the camera)
	static constexpr float MinW2D = 1e-4f;

	Mat4 projection = Mat4::Identity();
	Mat4 view = Mat4::Identity();
	float nearPlane = 20;

	// ---------------------------------------------------------------- state
	struct State
	{
		Depth depth = Depth::Write;
		Blend blend = Blend::Opaque;
		bool cull = true;
		float zScale = 1, zAdd = 0;
	};
	static State cur;
	static Vec3 Sun = Vec3(0, -0.7f, -1.0f).Normalized();
	static float FogR = 0xdc / 255.0f, FogG = 0xea / 255.0f, FogB = 0xf0 / 255.0f;

	void SetDepth(Depth d) { cur.depth = d; }
	void SetBlend(Blend b) { cur.blend = b; }
	void SetCull(bool on) { cur.cull = on; }
	void SetDepthMap(float scale, float add) { cur.zScale = scale; cur.zAdd = add; }
	void ResetState() { cur = State(); }

	void SetSun(Vec3 dir) { Sun = dir.Normalized(); }
	void SetFogColor(u32 rgb)
	{
		FogR = ((rgb >> 16) & 0xFF) / 255.0f;
		FogG = ((rgb >> 8) & 0xFF) / 255.0f;
		FogB = (rgb & 0xFF) / 255.0f;
	}
	Vec3 WorldSun() { return Vec3(0, -0.7f, -1.0f).Normalized(); }

	static bool distFog;
	void SetDistanceFog(bool on, float start, float end, u32 rgb)
	{
		distFog = on;
		if (!on) return;
		// the fog table registers are only rewritten when something changes
		static float lastStart = -1, lastEnd = -1;
		static u32 lastRgb = 0xFFFFFFFF;
		if (start != lastStart || end != lastEnd || rgb != lastRgb)
		{
			pvr_fog_table_color(1.0f, ((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f);
			pvr_fog_table_linear(start, end);
			lastStart = start; lastEnd = end; lastRgb = rgb;
		}
	}

	u32 ColorABGR(u32 rgb, float alpha)
	{
		u32 r = (rgb >> 16) & 0xFF, g = (rgb >> 8) & 0xFF, b = rgb & 0xFF;
		u32 a = (u32)(Calc::Clamp(alpha, 0, 1) * 255.0f);
		return (a << 24) | (b << 16) | (g << 8) | r;
	}

	// ---------------------------------------------------------------- matrices
	Mat4 Perspective(float fovYDeg, float aspect, float zNear, float zFar)
	{
		// OpenGL style: the camera looks down -Z, clip.w = -z
		float f = 1.0f / tanf(fovYDeg * DEG2RAD * 0.5f);
		Mat4 m{};
		m.m[0][0] = f / aspect;
		m.m[1][1] = f;
		m.m[2][2] = (zFar + zNear) / (zNear - zFar);
		m.m[2][3] = 2 * zFar * zNear / (zNear - zFar);
		m.m[3][2] = -1;
		return m;
	}

	Mat4 LookAt(Vec3 eye, Vec3 target, Vec3 up)
	{
		Vec3 f = (target - eye).Normalized();
		Vec3 s = Cross(f, up).Normalized();
		Vec3 u = Cross(s, f);
		Mat4 m = Mat4::Identity();
		m.m[0][0] = s.x; m.m[0][1] = s.y; m.m[0][2] = s.z; m.m[0][3] = -Dot(s, eye);
		m.m[1][0] = u.x; m.m[1][1] = u.y; m.m[1][2] = u.z; m.m[1][3] = -Dot(u, eye);
		m.m[2][0] = -f.x; m.m[2][1] = -f.y; m.m[2][2] = -f.z; m.m[2][3] = Dot(f, eye);
		return m;
	}

	void SetPerspective(float fovYDeg, float zNear, float zFar)
	{
		projection = Perspective(fovYDeg, Aspect, zNear, zFar);
		nearPlane = zNear;
	}

	// final matrix for ftrv (column-major): screen = V * P * M, w ends up in row 3
	struct alignas(32) XMat { float c[4][4]; };

	// zRow: what ftrv returns in z (the input's dot product with it); the PVR only needs 1/w, so z
	// carries something useful per command: the world height (vertical fog) or the fog value itself
	static void toXMat(const Mat4& clip, XMat& out, const float* zRow = nullptr)
	{
		// screen x row = hx*row_x + cx*row_w; screen y row = -hy*row_y + cy*row_w
		const float hx = VpW * 0.5f, cx = VpX + VpW * 0.5f;
		const float hy = VpH * 0.5f, cy = VpY + VpH * 0.5f;
		for (int c = 0; c < 4; c++)
		{
			float x = clip.m[0][c], y = clip.m[1][c], w = clip.m[3][c];
			out.c[c][0] = hx * x + cx * w;
			out.c[c][1] = -hy * y + cy * w;
			out.c[c][2] = zRow ? zRow[c] : 0;
			out.c[c][3] = w;
		}
	}

	// 2D: original pixels (400x240, y down) -> screen, w = 1
	static void screenXMat(XMat& out)
	{
		memset(&out, 0, sizeof(out));
		out.c[0][0] = Scale2D;
		out.c[1][1] = Scale2D;
		out.c[3][0] = VpX;
		out.c[3][1] = VpY;
		out.c[3][3] = 1;
	}

	// ---------------------------------------------------------------- draw commands
	enum CmdType : u8 { CmdLevel, CmdSkin, CmdWorld, CmdSprite };
	enum ListId : u8 { LOp, LPt, LTr, NumLists };

	struct Cmd
	{
		XMat m;
		CmdType type;
		u8 list;
		State st;
		const Texture* tex;
		float nearW;
		u32 tint;
		float effects;
		float sun[3];
		float fog[3];
		const void* verts;
		u32 vcount;
		const u16* indices;
		u32 icount;
		// skinned: bones and world matrix live in the frame arena
		const float* bones;
		const float* world;
		int numJoints;
		const u16* runs;
		u32 numRuns;
		const u16* groups;
		u32 numGroups;
		// skinned parts drawn twice in a frame with the same pose (silhouette + normal pass):
		// the first draw keeps its transformed vertices, the second only recomputes the colors
		s8 cacheSlot;
		u8 cacheMode;           // 0 none, 1 store, 2 reuse
		bool distFog;           // PVR table fog (SetDistanceFog)
		bool direct;            // level: in front of the near plane, transformed straight into the TA
		bool lit;               // level: the vertices carry their colors (LevelColors)
	};

	static std::vector<Cmd> lists[NumLists];

	enum : u8 { CacheNone, CacheStore, CacheReuse };
	static constexpr int MaxSkinCache = 8, MaxSkinRecent = 32;
	struct SkinRecent { const void* verts; const float* joints; u8 list; u16 index; };
	static SkinRecent skinRecent[MaxSkinRecent];
	static int skinRecentCount, skinSlotsUsed;

	// per-frame memory
	static u8* arena;
	static size_t arenaSize = 256 * 1024, arenaUsed;
	static u32 frameCounter;

	void* FrameAlloc(size_t bytes)
	{
		bytes = (bytes + 31) & ~(size_t)31;
		if (arenaUsed + bytes > arenaSize) return nullptr;
		void* p = arena + arenaUsed;
		arenaUsed += bytes;
		return p;
	}

	static Texture whiteTex;
	Texture* White() { return &whiteTex; }

	static u8 listFor(const Texture* tex, Blend b)
	{
		if (b != Blend::Opaque) return LTr;
		return (tex && tex->alpha) ? LPt : LOp;
	}

	static Cmd& push(CmdType type, const Texture* tex)
	{
		if (!tex) tex = &whiteTex;
		u8 l = listFor(tex, cur.blend);
		lists[l].emplace_back();
		Cmd& c = lists[l].back();
		c.type = type;
		c.list = l;
		c.st = cur;
		c.tex = tex;
		c.nearW = nearPlane;
		c.sun[0] = Sun.x; c.sun[1] = Sun.y; c.sun[2] = Sun.z;
		c.fog[0] = FogR; c.fog[1] = FogG; c.fog[2] = FogB;
		c.effects = 1;
		c.tint = WhiteABGR;
		c.cacheSlot = -1;
		c.cacheMode = CacheNone;
		c.distFog = distFog && type != CmdSprite;
		c.direct = false;
		c.lit = false;
		return c;
	}

	// ---------------------------------------------------------------- drawing (recorded)
	static float lcFogR = -1, lcFogG = -1, lcFogB = -1;   // fog color LevelColors used

	void DrawLevel(const Texture* tex, const LevelMesh& mesh, Vec3 offset, u32 tint)
	{
		if (!mesh.icount) return;
		Cmd& c = push(CmdLevel, tex);
		const Mat4 model = Mat4::Translate(offset);
		// Default.hlsl: fall = clamp(1 - z/50, 0, 1) using world z, computed by ftrv's z row
		const float zRow[4] = { 0, 0, -1.0f / 50.0f, 1.0f - offset.z / 50.0f };
		const Mat4 pv = projection * view;
		toXMat(pv * model, c.m, zRow);
		// all 8 corners of the bounds in front of the near plane (w = clip row 3)?
		{
			const Vec3 lo = mesh.bmin + offset, hi = mesh.bmax + offset;
			const float minW = nearPlane * 1.01f + 0.01f;
			bool inFront = true;
			for (int k = 0; k < 8 && inFront; k++)
			{
				const float x = (k & 1) ? hi.x : lo.x, y = (k & 2) ? hi.y : lo.y, z = (k & 4) ? hi.z : lo.z;
				inFront = pv.m[3][0] * x + pv.m[3][1] * y + pv.m[3][2] * z + pv.m[3][3] >= minW;
			}
			c.direct = inFront;
		}
		c.verts = mesh.verts;
		c.vcount = mesh.vcount;
		c.indices = mesh.indices;
		c.icount = mesh.icount;
		c.tint = tint;
		// the vertical fog (1 - z/50) is 0 from z = 50 up: a mesh above that both at offset 0 and at its
		// current offset has the same colors either way
		const bool sameFog = offset.z == 0 || (mesh.bmin.z >= 50 && mesh.bmin.z + offset.z >= 50);
		c.lit = mesh.lit && sameFog && tint == WhiteABGR && FogR == lcFogR && FogG == lcFogG && FogB == lcFogB;
	}

	static const float WorldZRow[4] = { 0, 0, 1, 0 };

	// per joint, once per model draw: J = world * bone (3x4) and the sun in the joint's space,
	// pre-divided by the matrix scale and the normal length (127), so that per vertex
	// dot(n, sunJ) = dot(normalize(J * n), sun) without a square root
	static constexpr int JointFloats = 16;   // 12 matrix + 3 sun + 1 pad

	void DrawSkinned(const Texture* tex, const SkinPart& part, const float* bones, int numJoints, const Mat4& world,
		u32 tint, float effects)
	{
		if (!part.icount || numJoints <= 0) return;
		// parts of one model share the pose and the world matrix: build the joints once per model draw
		static const float* lastSrc;
		static float lastWorld[12];
		static float* lastJoints;
		static int lastCount;
		static u32 lastFrame;
		float w[12];
		for (int r = 0; r < 3; r++)
			for (int k = 0; k < 4; k++)
				w[r * 4 + k] = world.m[r][k];
		float* J;
		if (bones == lastSrc && numJoints == lastCount && lastFrame == frameCounter && !memcmp(w, lastWorld, sizeof(w)))
			J = lastJoints;
		else
		{
			J = (float*)FrameAlloc(sizeof(float) * JointFloats * numJoints);
			if (!J) return;
			for (int j = 0; j < numJoints; j++)
			{
				const float* B = bones + j * 12;
				float* o = J + j * JointFloats;
				for (int r = 0; r < 3; r++)
				{
					const float* W = w + r * 4;
					for (int k = 0; k < 4; k++)
						o[r * 4 + k] = W[0] * B[k] + W[1] * B[4 + k] + W[2] * B[8 + k] + (k == 3 ? W[3] : 0);
				}
				// uniform scale of the joint matrix (length of its first column)
				float s2 = o[0] * o[0] + o[4] * o[4] + o[8] * o[8];
				float inv = s2 > 1e-12f ? 1.0f / (sqrtf(s2) * 127.0f) : 0;
				o[12] = (o[0] * Sun.x + o[4] * Sun.y + o[8] * Sun.z) * inv;
				o[13] = (o[1] * Sun.x + o[5] * Sun.y + o[9] * Sun.z) * inv;
				o[14] = (o[2] * Sun.x + o[6] * Sun.y + o[10] * Sun.z) * inv;
				o[15] = 0;
			}
			lastSrc = bones;
			memcpy(lastWorld, w, sizeof(w));
			lastJoints = J;
			lastCount = numJoints;
			lastFrame = frameCounter;
		}
		Cmd& c = push(CmdSkin, tex);
		toXMat(projection * view, c.m, WorldZRow);
		c.verts = part.verts;
		c.vcount = part.vcount;
		c.indices = part.indices;
		c.icount = part.icount;
		c.bones = J;
		c.world = nullptr;
		c.numJoints = numJoints;
		c.runs = part.runs;
		c.numRuns = part.numRuns;
		c.groups = part.groups;
		c.numGroups = part.numGroups;
		c.tint = tint;
		c.effects = effects;

		// same part with the same pose already recorded this frame? (J is shared per model draw)
		for (int i = 0; i < skinRecentCount; i++)
		{
			SkinRecent& r = skinRecent[i];
			if (r.verts != part.verts || r.joints != J) continue;
			if (r.list > c.list) return;   // lists run OP, PT, TR: the stored copy must come first
			Cmd& first = lists[r.list][r.index];
			if (first.cacheMode == CacheNone)
			{
				if (skinSlotsUsed >= MaxSkinCache) return;
				first.cacheMode = CacheStore;
				first.cacheSlot = (s8)skinSlotsUsed++;
			}
			c.cacheMode = CacheReuse;
			c.cacheSlot = first.cacheSlot;
			return;
		}
		if (skinRecentCount < MaxSkinRecent)
			skinRecent[skinRecentCount++] = { part.verts, J, c.list, (u16)(lists[c.list].size() - 1) };
	}

	void DrawLitWorld(const Texture* tex, const WorldVertex* verts, u32 vcount, const u16* indices, u32 icount,
		u32 tint, float effects)
	{
		if (!icount) return;
		Cmd& c = push(CmdWorld, tex);
		toXMat(projection * view, c.m, WorldZRow);
		c.verts = verts;
		c.vcount = vcount;
		c.indices = indices;
		c.icount = icount;
		c.tint = tint;
		c.effects = effects;
	}

	void DrawSprites(const Texture* tex, const SpriteVertex* verts, u32 count, bool screen)
	{
		if (count < 4) return;
		Cmd& c = push(CmdSprite, tex);
		if (screen) { screenXMat(c.m); c.nearW = MinW2D; }
		else toXMat(projection * view, c.m);
		c.verts = verts;
		c.vcount = count;
	}

	void DrawSpritesModel(const Texture* tex, const SpriteVertex* verts, u32 count, const Mat4& model)
	{
		if (count < 4) return;
		Cmd& c = push(CmdSprite, tex);
		toXMat(projection * view * model, c.m);
		c.verts = verts;
		c.vcount = count;
	}

	// ---------------------------------------------------------------- submission to the PVR
	// transformed vertex: if clip == 0, x/y on screen and z = 1/w; otherwise clip-space x/y/w
	struct alignas(32) TVert
	{
		float x, y, z;
		u32 clip;
		float u, v;
		u32 argb, oargb;
	};

	static TVert* scratch;
	static u32 scratchCap;
	static Stats stats, lastStats;

	static TVert* scratchFor(u32 n)
	{
		if (n > scratchCap)
		{
			free(scratch);
			scratchCap = n + 256;
			scratch = (TVert*)memalign(32, sizeof(TVert) * scratchCap);
		}
		return scratch;
	}

	static inline u32 to8(float v)
	{
		v = v < 0 ? 0 : (v > 1 ? 1 : v);
		return (u32)(v * 255.0f + 0.5f);
	}

	struct Tint { float r, g, b, a; };
	static inline Tint tintOf(u32 abgr)
	{
		return { (abgr & 0xFF) / 255.0f, ((abgr >> 8) & 0xFF) / 255.0f, ((abgr >> 16) & 0xFF) / 255.0f, (abgr >> 24) / 255.0f };
	}

	// per command constants for litColors, as integers
	// per command constants for litColors, as integers. Colors are packed two ways so that one
	// 32-bit multiply handles two channels: R and B in 16-bit lanes (0x00RR00BB), G alone (0xGG)
	struct LitK
	{
		u32 ta;             // alpha << 24
		u32 tRB, tG;        // tint 0..255
		u32 fRB, fG;        // fog color 0..255
	};
	static constexpr u32 ShRB = (0x04 << 16) | 0x2c, ShG = 0x1b;   // shadow color (Default.hlsl)
	static constexpr u32 WhRB = 0x00FF00FF, WhG = 0xFF;

	static inline LitK litK(const Tint& t, const float* fog)
	{
		LitK k;
		k.ta = to8(t.a) << 24;
		k.tRB = (to8(t.r) << 16) | to8(t.b);
		k.tG = to8(t.g);
		k.fRB = (to8(fog[0]) << 16) | to8(fog[2]);
		k.fG = to8(fog[1]);
		return k;
	}

	// a = shadow, r = brighten, g = fog (all in [0, 1]). Weights in 8.8 fixed point: the three
	// offset weights sum to at most 1 (256), so a lane never exceeds 255 * 256 and nothing overflows
	// into the next one; no per-channel clamping either
	static inline void litColors(float a, float r, float g, const LitK& K, u32& base, u32& offset)
	{
		const float ig = 1 - g;
		const float irg = (1 - r) * ig;
		const u32 k8 = (u32)(s32)((1 - a) * irg * 256.0f);
		const u32 sa8 = (u32)(s32)(a * irg * 256.0f);
		const u32 wr8 = (u32)(s32)(r * ig * 256.0f);
		const u32 g8 = (u32)(s32)(g * 256.0f);
		base = K.ta | (((k8 * K.tRB) >> 8) & 0x00FF00FF) | ((k8 * K.tG) & 0xFF00);
		const u32 rb = sa8 * ShRB + wr8 * WhRB + g8 * K.fRB;
		const u32 gg = sa8 * ShG + wr8 * WhG + g8 * K.fG;
		offset = ((rb >> 8) & 0x00FF00FF) | (gg & 0xFF00);
	}

	// the hot loops below copy everything they need from the command into locals and take their
	// pointers as __restrict: otherwise every store into out[] forces gcc to reload c.* each vertex
	static inline void finish(TVert& tv, float x, float y, float w, float nearW)
	{
		if (w < nearW)
		{
			tv.x = x; tv.y = y; tv.z = w; tv.clip = 1;
		}
		else
		{
			// w > 0 here: 1/sqrt(w*w) is a single fsrra instead of a ~13 cycle fdiv
			const float iw = 1.0f / __builtin_sqrtf(w * w);
			tv.x = x * iw; tv.y = y * iw; tv.z = iw; tv.clip = 0;
		}
	}

	static inline float clamp01(float v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }

	static inline float levelLight(s8 light, float& r)
	{
		const float d = light * (1.0f / 127.0f);
		r = d < 0 ? -0.10f * d : 0;
		return d > 0 ? 0.80f * d : 0;
	}

	void LevelColors(LevelVertex* verts, u32 count)
	{
		const float fog[3] = { FogR, FogG, FogB };
		lcFogR = FogR; lcFogG = FogG; lcFogB = FogB;
		const LitK K = litK({ 1, 1, 1, 1 }, fog);
		for (u32 i = 0; i < count; i++)
		{
			LevelVertex& v = verts[i];
			float r;
			const float a = levelLight(v.light, r);
			litColors(a, r, clamp01(1.0f - v.z * (1.0f / 50.0f)), K, v.argb, v.oargb);
		}
	}


	static void transformLevel(const Cmd& c, TVert* __restrict out)
	{
		mat_load((const matrix_t*)&c.m);
		const LevelVertex* __restrict v = (const LevelVertex*)c.verts;
		const LitK K = litK(tintOf(c.tint), c.fog);
		const float nearW = c.nearW;
		const u32 n = c.vcount;
		const bool lit = c.lit;
		for (u32 i = 0; i < n; i++, v++)
		{
			// z comes back as the fog value (zRow = fogA, fogB)
			float x = v->x, y = v->y, z = v->z, w = 1;
			mat_trans_nodiv(x, y, z, w);
			TVert& tv = out[i];
			finish(tv, x, y, w, nearW);
			tv.u = v->u;
			tv.v = v->v;
			if (lit)
			{
				tv.argb = v->argb;
				tv.oargb = v->oargb;
				continue;
			}
			float r;
			const float a = levelLight(v->light, r);
			litColors(a, r, clamp01(z), K, tv.argb, tv.oargb);
		}
	}

	// screen * joint into XMTRX (c.m's z row is the world height, so z comes back as world z)
	static inline void loadJoint(const Cmd& c, const float* m)
	{
		alignas(32) matrix_t jm = {
			{ m[0], m[4], m[8], 0 },
			{ m[1], m[5], m[9], 0 },
			{ m[2], m[6], m[10], 0 },
			{ m[3], m[7], m[11], 1 },
		};
		mat_load((const matrix_t*)&c.m);
		mat_apply(&jm);
	}

	// one-bone vertices of a skinned part, grouped by joint: XMTRX = screen * joint for each run,
	// one ftrv per vertex; z comes back as the world height (vertical fog)
	static u32 transformSkinRuns(const Cmd& c, TVert* __restrict out, float* __restrict dg, const LitK& K)
	{
		const SkinVertex* __restrict v = (const SkinVertex*)c.verts;
		const float* J = c.bones;
		const float a8 = 0.80f * c.effects, r1 = -0.10f * c.effects;
		const float nearW = c.nearW;
		u32 i = 0;
		for (u32 r = 0; r < c.numRuns; r++)
		{
			const float* m = J + c.runs[2 * r] * JointFloats;
			const u32 end = i + c.runs[2 * r + 1];
			loadJoint(c, m);
			const float sx = m[12], sy = m[13], sz = m[14];
			for (; i < end; i++, v++)
			{
				float x = v->pos[0], y = v->pos[1], z = v->pos[2], w = 1;
				const float d = sx * v->nrm[0] + sy * v->nrm[1] + sz * v->nrm[2];
				mat_trans_nodiv(x, y, z, w);
				TVert& tv = out[i];
				finish(tv, x, y, w, nearW);
				tv.u = v->uv[0];
				tv.v = v->uv[1];
				const float a = d > 0 ? a8 * d : 0;
				const float rr = d < 0 ? r1 * d : 0;
				const float g = clamp01(1.0f - z * (1.0f / 50.0f));
				litColors(a, rr, g, K, tv.argb, tv.oargb);
				if (dg) { dg[2 * i] = d; dg[2 * i + 1] = g; }
			}
		}
		return i;
	}

	// blended vertices grouped by their set of bones (model.cpp): one pass per bone, each one ftrv
	// per vertex, accumulating w_k * (screen * joint_k * p) - the same as screen * (sum w_k joint_k) * p.
	// The sums live in the vertex's own TVert until the last pass: x, y, z (world z), u (w), v (sun)
	static u32 transformSkinGroups(const Cmd& c, u32 first, TVert* __restrict out, float* __restrict dg, const LitK& K)
	{
		const SkinVertex* __restrict V = (const SkinVertex*)c.verts;
		const float* J = c.bones;
		const float a8 = 0.80f * c.effects, r1 = -0.10f * c.effects;
		const float nearW = c.nearW;
		u32 i0 = first;
		for (u32 g = 0; g < c.numGroups; g++)
		{
			const u16* G = c.groups + 6 * g;
			const u32 nb = G[0], end = i0 + G[5];
			for (u32 k = 0; k < nb; k++)
			{
				const float* m = J + G[1 + k] * JointFloats;
				loadJoint(c, m);
				const float sx = m[12] * (1 / 255.0f), sy = m[13] * (1 / 255.0f), sz = m[14] * (1 / 255.0f);
				const SkinVertex* __restrict v = V + i0;
				TVert* __restrict o = out + i0;
				if (k == 0)
				{
					for (u32 i = i0; i < end; i++, v++, o++)
					{
						float x = v->pos[0], y = v->pos[1], z = v->pos[2], w = 1;
						mat_trans_nodiv(x, y, z, w);
						const float wk = v->weight[0];
						const float wn = wk * (1 / 255.0f);
						o->x = x * wn; o->y = y * wn; o->z = z * wn; o->u = w * wn;
						o->v = wk * (sx * v->nrm[0] + sy * v->nrm[1] + sz * v->nrm[2]);
					}
				}
				else
				{
					for (u32 i = i0; i < end; i++, v++, o++)
					{
						float x = v->pos[0], y = v->pos[1], z = v->pos[2], w = 1;
						mat_trans_nodiv(x, y, z, w);
						const float wk = v->weight[k];
						const float wn = wk * (1 / 255.0f);
						o->x += x * wn; o->y += y * wn; o->z += z * wn; o->u += w * wn;
						o->v += wk * (sx * v->nrm[0] + sy * v->nrm[1] + sz * v->nrm[2]);
					}
				}
			}
			// finish: perspective, uv and lighting
			const SkinVertex* __restrict v = V + i0;
			for (u32 i = i0; i < end; i++, v++)
			{
				TVert& tv = out[i];
				const float x = tv.x, y = tv.y, wz = tv.z, w = tv.u, d = tv.v;
				finish(tv, x, y, w, nearW);
				tv.u = v->uv[0];
				tv.v = v->uv[1];
				const float a = d > 0 ? a8 * d : 0;
				const float r = d < 0 ? r1 * d : 0;
				const float gg = clamp01(1.0f - wz * (1.0f / 50.0f));
				litColors(a, r, gg, K, tv.argb, tv.oargb);
				if (dg) { dg[2 * i] = d; dg[2 * i + 1] = gg; }
			}
			i0 = end;
		}
		return i0;
	}

	// dg (optional): per vertex the sun term d and the fog g, for recolorSkin
	static void transformSkin(const Cmd& c, TVert* __restrict out, float* __restrict dg)
	{
		const LitK K = litK(tintOf(c.tint), c.fog);
		const u64 t0 = NowMicros();
		const u32 runsEnd = c.numRuns ? transformSkinRuns(c, out, dg, K) : 0;
		const u64 t1 = NowMicros();
		stats.skMs[0] += (t1 - t0) / 1000.0f;
		stats.skV[0] += runsEnd;
		const u32 first = c.numGroups ? transformSkinGroups(c, runsEnd, out, dg, K) : runsEnd;
		const u64 t2 = NowMicros();
		stats.skMs[1] += (t2 - t1) / 1000.0f;
		stats.skV[1] += first - runsEnd;
		if (first >= c.vcount) return;
		// blended vertices (and models whose vertices could not be grouped)
		const SkinVertex* __restrict v = (const SkinVertex*)c.verts + first;
		const float* J = c.bones;
		const float a8 = 0.80f * c.effects, r1 = -0.10f * c.effects;
		const float nearW = c.nearW;
		const u32 n = c.vcount;
		mat_load((const matrix_t*)&c.m);
		for (u32 i = first; i < n; i++, v++)
		{
			const float px = v->pos[0], py = v->pos[1], pz = v->pos[2];
			const float nx = v->nrm[0], ny = v->nrm[1], nz = v->nrm[2];
			float wx, wy, wz, d;
			// joint = bone index (model.cpp converts it on load)
			if (v->weight[0] == 255)
			{
				const float* m = J + v->joint[0] * JointFloats;
				wx = m[0] * px + m[1] * py + m[2] * pz + m[3];
				wy = m[4] * px + m[5] * py + m[6] * pz + m[7];
				wz = m[8] * px + m[9] * py + m[10] * pz + m[11];
				d = m[12] * nx + m[13] * ny + m[14] * nz;
			}
			else
			{
				wx = wy = wz = d = 0;
				for (int k = 0; k < 4; k++)
				{
					if (!v->weight[k]) continue;
					const float wk = v->weight[k] * (1 / 255.0f);
					const float* m = J + v->joint[k] * JointFloats;
					wx += wk * (m[0] * px + m[1] * py + m[2] * pz + m[3]);
					wy += wk * (m[4] * px + m[5] * py + m[6] * pz + m[7]);
					wz += wk * (m[8] * px + m[9] * py + m[10] * pz + m[11]);
					d += wk * (m[12] * nx + m[13] * ny + m[14] * nz);
				}
			}
			float x = wx, y = wy, z = wz, w = 1;
			mat_trans_nodiv(x, y, z, w);
			TVert& tv = out[i];
			finish(tv, x, y, w, nearW);
			tv.u = v->uv[0];
			tv.v = v->uv[1];
			const float a = d > 0 ? a8 * d : 0;
			const float r = d < 0 ? r1 * d : 0;
			const float g = clamp01(1.0f - wz * (1.0f / 50.0f));
			litColors(a, r, g, K, tv.argb, tv.oargb);
			if (dg) { dg[2 * i] = d; dg[2 * i + 1] = g; }
		}
	}

	// same part and pose as an earlier draw: positions are already in out, only the colors change
	static void recolorSkin(const Cmd& c, TVert* __restrict out, const float* __restrict dg)
	{
		const LitK K = litK(tintOf(c.tint), c.fog);
		const float a8 = 0.80f * c.effects, r1 = -0.10f * c.effects;
		const u32 n = c.vcount;
		for (u32 i = 0; i < n; i++)
		{
			const float d = dg[2 * i], g = dg[2 * i + 1];
			const float a = d > 0 ? a8 * d : 0;
			const float r = d < 0 ? r1 * d : 0;
			litColors(a, r, g, K, out[i].argb, out[i].oargb);
		}
	}

	static void transformWorld(const Cmd& c, TVert* __restrict out)
	{
		mat_load((const matrix_t*)&c.m);
		const WorldVertex* __restrict v = (const WorldVertex*)c.verts;
		const LitK K = litK(tintOf(c.tint), c.fog);
		const float a8 = 0.80f * c.effects, r1 = -0.10f * c.effects;
		const float sx = c.sun[0], sy = c.sun[1], sz = c.sun[2];
		const float nearW = c.nearW;
		const u32 n = c.vcount;
		for (u32 i = 0; i < n; i++, v++)
		{
			float x = v->pos[0], y = v->pos[1], z = v->pos[2], w = 1;
			const float d = v->nrm[0] * sx + v->nrm[1] * sy + v->nrm[2] * sz;
			mat_trans_nodiv(x, y, z, w);
			TVert& tv = out[i];
			finish(tv, x, y, w, nearW);
			tv.u = tv.v = 0.5f;
			const float a = d > 0 ? a8 * d : 0;
			const float r = d < 0 ? r1 * d : 0;
			litColors(a, r, clamp01(1.0f - z * (1.0f / 50.0f)), K, tv.argb, tv.oargb);
		}
	}

	static void transformSprites(const Cmd& c, TVert* __restrict out)
	{
		mat_load((const matrix_t*)&c.m);
		const SpriteVertex* __restrict v = (const SpriteVertex*)c.verts;
		const float nearW = c.nearW;
		const u32 n = c.vcount;
		for (u32 i = 0; i < n; i++, v++)
		{
			float x = v->x, y = v->y, z = v->z, w = 1;
			mat_trans_nodiv(x, y, z, w);
			TVert& tv = out[i];
			finish(tv, x, y, w, nearW);
			tv.u = v->u;
			tv.v = v->v;
			tv.argb = v->argb;
			tv.oargb = 0;
		}
	}

	// ---- vertex submission to the TA (store queues)
	static float zScale = 1, zAdd = 0;
	static u32 sentVerts, sentHeaders;

	// writes one TA vertex to the store queue at addr and sends it. SH-4 has no displacement form of
	// fmov.s, so field-by-field C stores cost ~3 instructions each; filling it backwards with
	// pre-decrement is one per field. Nothing in C reads the store queue: no memory clobber needed
	static inline void storeVert(u32 addr, u32 flags, float x, float y, float z, float u, float v, u32 argb, u32 oargb)
	{
		u32 p = addr + 32;
		__asm__ __volatile__(
			"mov.l	%[oargb], @-%[p]\n\t"
			"mov.l	%[argb], @-%[p]\n\t"
			"fmov.s	%[v], @-%[p]\n\t"
			"fmov.s	%[u], @-%[p]\n\t"
			"fmov.s	%[z], @-%[p]\n\t"
			"fmov.s	%[y], @-%[p]\n\t"
			"fmov.s	%[x], @-%[p]\n\t"
			"mov.l	%[flags], @-%[p]\n\t"
			"pref	@%[p]"
			: [p] "+r"(p)
			: [flags] "r"(flags), [x] "f"(x), [y] "f"(y), [z] "f"(z), [u] "f"(u), [v] "f"(v),
			  [argb] "r"(argb), [oargb] "r"(oargb));
	}

	static inline void sendVert(u32 flags, float x, float y, float z, float u, float v, u32 argb, u32 oargb)
	{
		pvr_dr_addr ^= 32;
		storeVert(pvr_dr_addr, flags, x, y, z * zScale + zAdd, u, v, argb, oargb);
		sentVerts++;
	}

	// One strip of a lit level mesh straight into the TA, in hand-scheduled SH-4 (XMTRX = c.m loaded).
	// Per vertex: the 32-byte vertex is read in order with post-increment (x y z u v argb oargb), ftrv's
	// and fsrra's latencies are filled with the loads and the first stores, the TA vertex is written
	// backwards with pre-decrement, and the last vertex's EOL flag comes from dt's T bit (no branch).
	// About 35 instructions; gcc's version of the same loop needed ~60 cycles more per vertex
	static_assert(offsetof(LevelVertex, x) == 0 && offsetof(LevelVertex, u) == 12 && offsetof(LevelVertex, argb) == 20,
		"emitStripLit reads LevelVertex in order");
	static inline void emitStripLit(const LevelVertex* V, const u16* idx, u32 n, u32& addr, float zs, float za)
	{
		u32 d = addr, i, a, o, t, e;
		const u32 s5 = 5, s28 = 28, fl = PVR_CMD_VERTEX;   // EOL = PVR_CMD_VERTEX | 1 << 28
		__asm__ __volatile__(
			"1:\n\t"
			"mov.w	@%[p]+, %[i]\n\t"
			"extu.w	%[i], %[i]\n\t"
			"shld	%[s5], %[i]\n\t"
			"add	%[v], %[i]\n\t"
			"fmov.s	@%[i]+, fr0\n\t"
			"fmov.s	@%[i]+, fr1\n\t"
			"fmov.s	@%[i]+, fr2\n\t"
			"fldi1	fr3\n\t"
			"ftrv	xmtrx, fv0\n\t"
			"fmov.s	@%[i]+, fr4\n\t"
			"fmov.s	@%[i]+, fr5\n\t"
			"mov.l	@%[i]+, %[a]\n\t"
			"mov.l	@%[i]+, %[o]\n\t"
			"xor	#32, %[d]\n\t"
			"mov	%[d], %[t]\n\t"
			"add	#32, %[t]\n\t"
			"fmul	fr3, fr3\n\t"
			"mov.l	%[o], @-%[t]\n\t"
			"mov.l	%[a], @-%[t]\n\t"
			"fsrra	fr3\n\t"
			"fmov.s	fr5, @-%[t]\n\t"
			"fmov.s	fr4, @-%[t]\n\t"
			"dt	%[n]\n\t"
			"movt	%[e]\n\t"
			"shld	%[s28], %[e]\n\t"
			"or	%[fl], %[e]\n\t"
			"fmul	fr3, fr0\n\t"
			"fmul	fr3, fr1\n\t"
			"fmul	%[zs], fr3\n\t"
			"fadd	%[za], fr3\n\t"
			"fmov.s	fr3, @-%[t]\n\t"
			"fmov.s	fr1, @-%[t]\n\t"
			"fmov.s	fr0, @-%[t]\n\t"
			"mov.l	%[e], @-%[t]\n\t"
			"pref	@%[t]\n\t"
			"bf	1b"
			: [p] "+r"(idx), [n] "+r"(n), [d] "+z"(d), [i] "=&r"(i), [a] "=&r"(a), [o] "=&r"(o), [t] "=&r"(t),
			  [e] "=&r"(e)
			: [v] "r"(V), [s5] "r"(s5), [s28] "r"(s28), [fl] "r"(fl), [zs] "f"(zs), [za] "f"(za)
			: "fr0", "fr1", "fr2", "fr3", "fr4", "fr5", "t", "memory");
		addr = d;
	}

	// level command entirely in front of the near plane: each strip vertex is transformed, lit and
	// written to the TA in one go (no scratch buffer, no clip flags; strips share almost no vertices)
	__attribute__((noinline)) static void emitLevelDirect(const Cmd& c)
	{
		mat_load((const matrix_t*)&c.m);
		const LevelVertex* __restrict V = (const LevelVertex*)c.verts;
		const float zs = zScale, za = zAdd;
		const u16* p = c.indices;
		const u16* const end = p + c.icount;
		u32 addr = pvr_dr_addr;
		u32 sent = 0, tris = 0;
		if (c.lit)
		{
			// colors precomputed: position only (emitStripLit)
			while (p < end)
			{
				const u32 n = *p++;
				emitStripLit(V, p, n, addr, zs, za);
				p += n;
				sent += n;
				tris += n - 2;
			}
			pvr_dr_addr = addr;
			sentVerts += sent;
			stats.tris += tris;
			return;
		}
		const LitK K = litK(tintOf(c.tint), c.fog);
		while (p < end)
		{
			const u32 n = *p++;
			for (u32 k = 0; k < n; k++)
			{
				const LevelVertex& v = V[p[k]];
				float x = v.x, y = v.y, z = v.z, w = 1;
				mat_trans_nodiv(x, y, z, w);
				const float iw = 1.0f / __builtin_sqrtf(w * w);
				const float d = v.light * (1.0f / 127.0f);
				const float a = d > 0 ? 0.80f * d : 0;
				const float r = d < 0 ? -0.10f * d : 0;
				u32 argb, oargb;
				litColors(a, r, clamp01(z), K, argb, oargb);
				addr ^= 32;
				storeVert(addr, k + 1 < n ? PVR_CMD_VERTEX : PVR_CMD_VERTEX_EOL, x * iw, y * iw, iw * zs + za, v.u, v.v,
					argb, oargb);
			}
			p += n;
			sent += n;
			tris += n - 2;
		}
		pvr_dr_addr = addr;
		sentVerts += sent;
		stats.tris += tris;
	}

	static inline void sendT(u32 flags, const TVert& t)
	{
		sendVert(flags, t.x, t.y, t.z, t.u, t.v, t.argb, t.oargb);
	}

	// clip vertex (x, y, w before division) with its attributes
	struct CV { float x, y, w, u, v; float c[8]; };

	static inline void unpack(u32 argb, float* c)
	{
		c[0] = (argb >> 24) & 0xFF; c[1] = (argb >> 16) & 0xFF; c[2] = (argb >> 8) & 0xFF; c[3] = argb & 0xFF;
	}
	static inline u32 pack(const float* c)
	{
		return ((u32)c[0] << 24) | ((u32)c[1] << 16) | ((u32)c[2] << 8) | (u32)c[3];
	}

	static inline CV toCV(const TVert& t)
	{
		CV o;
		if (t.clip) { o.x = t.x; o.y = t.y; o.w = t.z; }
		else { float w = 1.0f / t.z; o.x = t.x * w; o.y = t.y * w; o.w = w; }
		o.u = t.u; o.v = t.v;
		unpack(t.argb, o.c);
		unpack(t.oargb, o.c + 4);
		return o;
	}

	static inline CV lerpCV(const CV& a, const CV& b, float t)
	{
		CV o;
		o.x = a.x + (b.x - a.x) * t;
		o.y = a.y + (b.y - a.y) * t;
		o.w = a.w + (b.w - a.w) * t;
		o.u = a.u + (b.u - a.u) * t;
		o.v = a.v + (b.v - a.v) * t;
		for (int k = 0; k < 8; k++) o.c[k] = a.c[k] + (b.c[k] - a.c[k]) * t;
		return o;
	}

	static inline void sendCV(u32 flags, const CV& p)
	{
		float iw = 1.0f / p.w;
		sendVert(flags, p.x * iw, p.y * iw, iw, p.u, p.v, pack(p.c), pack(p.c + 4));
	}

	// Sutherland-Hodgman against w = near; yields 0, 3 or 4 vertices
	static void clipTriangle(const TVert& a, const TVert& b, const TVert& c, float nearW)
	{
		CV in[3] = { toCV(a), toCV(b), toCV(c) };
		CV out[4];
		int n = 0;
		for (int i = 0; i < 3; i++)
		{
			const CV& p = in[i];
			const CV& q = in[(i + 1) % 3];
			bool pin = p.w >= nearW, qin = q.w >= nearW;
			if (pin) out[n++] = p;
			if (pin != qin)
			{
				float t = (nearW - p.w) / (q.w - p.w);
				out[n++] = lerpCV(p, q, t);
			}
		}
		if (n == 3)
		{
			sendCV(PVR_CMD_VERTEX, out[0]);
			sendCV(PVR_CMD_VERTEX, out[1]);
			sendCV(PVR_CMD_VERTEX_EOL, out[2]);
			stats.tris++;
		}
		else if (n == 4)
		{
			// strip 0, 1, 3, 2 = triangles (0,1,3) and (3,1,2) with the same winding
			sendCV(PVR_CMD_VERTEX, out[0]);
			sendCV(PVR_CMD_VERTEX, out[1]);
			sendCV(PVR_CMD_VERTEX, out[3]);
			sendCV(PVR_CMD_VERTEX_EOL, out[2]);
			stats.tris += 2;
		}
		stats.clipped++;
	}

	static inline void emitTri(const TVert& a, const TVert& b, const TVert& c, float nearW)
	{
		u32 cl = a.clip + b.clip + c.clip;
		if (cl == 0)
		{
			sendT(PVR_CMD_VERTEX, a);
			sendT(PVR_CMD_VERTEX, b);
			sendT(PVR_CMD_VERTEX_EOL, c);
			stats.tris++;
		}
		else if (cl < 3)
			clipTriangle(a, b, c, nearW);
	}

	// ---- polygon headers
	struct HdrKey
	{
		const Texture* tex;
		u8 list, depth, blend, cull, specular, fog;
		bool operator==(const HdrKey& o) const
		{
			return tex == o.tex && list == o.list && depth == o.depth && blend == o.blend && cull == o.cull &&
				specular == o.specular && fog == o.fog;
		}
	};
	static HdrKey lastKey;
	static bool haveLastKey;

	static const pvr_list_t pvrList[NumLists] = { PVR_LIST_OP_POLY, PVR_LIST_PT_POLY, PVR_LIST_TR_POLY };
	// the original culls back faces; all meshes are counter-clockwise seen from the front (checked
	// against their normals), which with this projection is PVR_CULLING_CW (verified in Deecy)
	static constexpr pvr_cull_mode_t CullBack = PVR_CULLING_CW;

	static void sendHeader(const Cmd& c)
	{
		bool lit = c.type != CmdSprite;
		const bool cull = c.st.cull;
		HdrKey key = { c.tex, c.list, (u8)c.st.depth, (u8)c.st.blend, (u8)cull, (u8)lit, (u8)c.distFog };
		if (haveLastKey && key == lastKey) return;
		lastKey = key;
		haveLastKey = true;

		const Texture* t = c.tex;
		pvr_poly_cxt_t cxt;
		pvr_poly_cxt_txr(&cxt, pvrList[c.list], t->fmt, t->w, t->h, (pvr_ptr_t)t->ptr,
			t->linear ? PVR_FILTER_BILINEAR : PVR_FILTER_NEAREST);
		cxt.gen.culling = cull ? CullBack : PVR_CULLING_NONE;
		cxt.gen.fog_type = c.distFog ? PVR_FOG_TABLE : PVR_FOG_DISABLE;
		cxt.gen.specular = lit;
		cxt.gen.shading = true;
		cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
		cxt.txr.uv_clamp = t->repeat ? PVR_UVCLAMP_NONE : PVR_UVCLAMP_UV;
		cxt.txr.mipmap = t->mipmap;
		// careful: depth.write goes straight into the hardware's "depth write DISABLE" bit
		// (pvr_prim.c), so it takes PVR_DEPTHWRITE_ENABLE (0) / PVR_DEPTHWRITE_DISABLE (1), not a bool
		switch (c.st.depth)
		{
		case Depth::Write: cxt.depth.comparison = PVR_DEPTHCMP_GREATER; cxt.depth.write = PVR_DEPTHWRITE_ENABLE; break;
		case Depth::Test: cxt.depth.comparison = PVR_DEPTHCMP_GREATER; cxt.depth.write = PVR_DEPTHWRITE_DISABLE; break;
		case Depth::Behind: cxt.depth.comparison = PVR_DEPTHCMP_LESS; cxt.depth.write = PVR_DEPTHWRITE_DISABLE; break;
		case Depth::Always: cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS; cxt.depth.write = PVR_DEPTHWRITE_DISABLE; break;
		}
		if (c.list == LTr)
		{
			cxt.gen.alpha = true;
			cxt.txr.alpha = false;   // false = use the texture's alpha
			cxt.blend.src_enable = cxt.blend.dst_enable = false;
			switch (c.st.blend)
			{
			case Blend::Premul: cxt.blend.src = PVR_BLEND_ONE; cxt.blend.dst = PVR_BLEND_INVSRCALPHA; break;
			case Blend::Alpha: cxt.blend.src = PVR_BLEND_SRCALPHA; cxt.blend.dst = PVR_BLEND_INVSRCALPHA; break;
			case Blend::Additive: cxt.blend.src = PVR_BLEND_ONE; cxt.blend.dst = PVR_BLEND_ONE; break;
			default: cxt.blend.src = PVR_BLEND_ONE; cxt.blend.dst = PVR_BLEND_ZERO; break;
			}
		}
		else if (c.list == LPt)
		{
			cxt.gen.alpha = true;
			cxt.txr.alpha = false;
		}
		else
		{
			cxt.gen.alpha = false;
			cxt.txr.alpha = true;    // ignore texture alpha
		}
		pvr_poly_hdr_t* hdr = (pvr_poly_hdr_t*)pvr_dr_target();
		sentHeaders++;
		pvr_poly_compile(hdr, &cxt);
		pvr_dr_commit(hdr);
	}

	// Level geometry goes out as triangle strips (the PVR flips the winding of every other strip
	// triangle when culling, like OpenGL; checked in Deecy, Flycast does the same)
	static inline bool asStrips(const Cmd& c) { return c.type != CmdSprite; }

	struct SkinSlot { TVert* tv; float* dg; };
	static SkinSlot skinSlots[MaxSkinCache];

	// TA vertex buffer (pvr_init): real hardware hangs when a frame's parameter data overflows it
	// (emulators don't care). A busy scene with four dash trails (each a whole Madeline) needs about
	// 1.1 MB; 1.75 MB (x2, double buffered) still leaves over 1 MB of VRAM after the level textures. Commands that would cross the budget are dropped: 3D ones 64 KB earlier than
	// sprites, so the HUD and the letterbox bars at the end of the translucent list always fit.
	// One TA vertex or header is 32 bytes here, a bit more than the PVR stores; the margin covers
	// what near-plane clipping adds to the estimate
	static constexpr u32 TaVertBuf = 1792 * 1024, TaBudget = TaVertBuf - 96 * 1024, TaReserve2D = 64 * 1024;
	static u32 frameVerts0, frameHeaders0;

	static void runCmd(const Cmd& c)
	{
		{
			const u32 used = (sentVerts - frameVerts0 + sentHeaders - frameHeaders0) * 32;
			const u32 est = ((c.icount ? c.icount : c.vcount) + 1) * 32;
			if (used + est > TaBudget - (c.type == CmdSprite ? 0 : TaReserve2D)) { stats.dropped++; return; }
		}
		TVert* tv = nullptr;
		float* dg = nullptr;
		bool reuse = false;
		if (c.type == CmdSkin && c.cacheMode != CacheNone)
		{
			SkinSlot& s = skinSlots[c.cacheSlot];
			if (c.cacheMode == CacheStore)
			{
				s.tv = (TVert*)FrameAlloc(sizeof(TVert) * c.vcount);
				s.dg = s.tv ? (float*)FrameAlloc(sizeof(float) * 2 * c.vcount) : nullptr;
				if (!s.dg) s.tv = nullptr;
				tv = s.tv;
				dg = s.dg;
			}
			else if (s.tv)
			{
				tv = s.tv;
				dg = s.dg;
				reuse = true;
			}
		}
		if (c.type == CmdLevel && c.direct)
		{
			const u64 t0 = NowMicros();
			const u32 sent0 = sentVerts;
			sendHeader(c);
			zScale = c.st.zScale;
			zAdd = c.st.zAdd;
			emitLevelDirect(c);
			const float dt = (NowMicros() - t0) / 1000.0f;
			stats.emType[CmdLevel] += dt;
			stats.vType[CmdLevel] += sentVerts - sent0;
			stats.sent[CmdLevel] += sentVerts - sent0;
			stats.verts += c.vcount;
			stats.cmds++;
			return;
		}
		if (!tv) tv = scratchFor(c.vcount);
		if (!tv) return;
		const u64 tx0 = NowMicros();
		switch (c.type)
		{
		case CmdLevel: transformLevel(c, tv); break;
		case CmdSkin:
			if (reuse) { recolorSkin(c, tv, dg); stats.skMs[2] += (NowMicros() - tx0) / 1000.0f; stats.skV[2] += c.vcount; }
			else transformSkin(c, tv, dg);
			break;
		case CmdWorld: transformWorld(c, tv); break;
		case CmdSprite: transformSprites(c, tv); break;
		}
		const float dt = (NowMicros() - tx0) / 1000.0f;
		stats.xfMs += dt;
		stats.xfType[c.type] += dt;
		stats.vType[c.type] += c.vcount;
		const u64 em0 = NowMicros();
		const u32 sent0 = sentVerts;
		sendHeader(c);
		zScale = c.st.zScale;
		zAdd = c.st.zAdd;
		const float nw = c.nearW;
		if (c.type == CmdSprite)
		{
			// quads as 4-vertex strips
			for (u32 i = 0; i + 3 < c.vcount; i += 4)
			{
				const TVert* q = tv + i;
				const u32 cl = q[0].clip | q[1].clip | q[2].clip | q[3].clip;
				if (!cl)
				{
					sendT(PVR_CMD_VERTEX, q[0]);
					sendT(PVR_CMD_VERTEX, q[1]);
					sendT(PVR_CMD_VERTEX, q[2]);
					sendT(PVR_CMD_VERTEX_EOL, q[3]);
					stats.tris += 2;
				}
				else
				{
					emitTri(q[0], q[1], q[2], nw);
					emitTri(q[2], q[1], q[3], nw);
				}
			}
		}
		else if (asStrips(c))
		{
			// triangle strips: [n, n indices]... One vertex per triangle when nothing in the strip
			// is behind the near plane; otherwise triangle by triangle through the clipper
			const u16* p = c.indices;
			const u16* end = p + c.icount;
			while (p < end)
			{
				const u32 n = *p++;
				const u16* s = p;
				p += n;
				u32 clip = 0;
				for (u32 k = 0; k < n; k++) clip |= tv[s[k]].clip;
				if (!clip)
				{
					for (u32 k = 0; k + 1 < n; k++) sendT(PVR_CMD_VERTEX, tv[s[k]]);
					sendT(PVR_CMD_VERTEX_EOL, tv[s[n - 1]]);
					stats.tris += n - 2;
				}
				else
				{
					for (u32 k = 0; k + 2 < n; k++)
					{
						if (k & 1) emitTri(tv[s[k + 1]], tv[s[k]], tv[s[k + 2]], nw);
						else emitTri(tv[s[k]], tv[s[k + 1]], tv[s[k + 2]], nw);
					}
				}
			}
		}
		else
		{
			const u16* idx = c.indices;
			for (u32 i = 0; i + 2 < c.icount; i += 3)
				emitTri(tv[idx[i]], tv[idx[i + 1]], tv[idx[i + 2]], nw);
		}
		stats.emType[c.type] += (NowMicros() - em0) / 1000.0f;
		stats.sent[c.type] += sentVerts - sent0;
		stats.verts += c.vcount;
		stats.cmds++;
	}

	// ---------------------------------------------------------------- textures
	struct DtHeader
	{
		char fourcc[4];
		u32 chunkSize;
		u8 version, headerSize, codebookSize, colorsUsed;
		u16 width, height;
		u32 pvrType;
		u32 pad[3];
	};

	static std::unordered_map<std::string, Texture*> textures;

	static bool loadDt(const char* path, Texture* t)
	{
		FILE* f = fopen(path, "rb");
		if (!f) return false;
		DtHeader h;
		if (fread(&h, sizeof(h), 1, f) != 1 || memcmp(h.fourcc, "DcTx", 4) != 0)
		{
			fclose(f);
			return false;
		}
		size_t hsize = (h.headerSize + 1) * 32;
		size_t dsize = h.chunkSize - hsize;
		fseek(f, (long)hsize, SEEK_SET);
		void* buf = memalign(32, dsize);
		if (!buf) { fclose(f); return false; }
		size_t got = fread(buf, 1, dsize, f);
		fclose(f);
		pvr_ptr_t vram = pvr_mem_malloc(dsize);
		if (!vram)
		{
			logf_("out of VRAM for %s (%u bytes, %u free)\n", path, (unsigned)dsize, (unsigned)pvr_mem_available());
			free(buf);
			return false;
		}
		pvr_txr_load(buf, vram, got);
		free(buf);
		t->ptr = vram;
		t->w = (u16)(8 << ((h.pvrType >> 3) & 7));
		t->h = (u16)(8 << (h.pvrType & 7));
		t->fmt = h.pvrType & 0xFC000000u & ~0x80000000u;   // without the mipmap bit (that goes in the header)
		t->mipmap = (h.pvrType >> 31) & 1;
		u32 pf = (h.pvrType >> 27) & 7;
		t->alpha = pf == 0 ? 1 : (pf == 2 ? 2 : 0);
		t->srcW = h.width;
		t->srcH = h.height;
		return true;
	}

	Texture* GetTexture(const char* key, bool repeat)
	{
		auto it = textures.find(key);
		if (it != textures.end())
			return it->second;
		char path[128];
		snprintf(path, sizeof(path), DATA_ROOT "tex/%s.dt", key);
		Texture* t = new Texture();
		if (!loadDt(path, t))
		{
			logf_("could not load %s\n", path);
			delete t;
			textures[key] = nullptr;
			return nullptr;
		}
		// Materials.cs: Nearest + Repeat; sprites and UI: linear, clamped
		t->repeat = repeat;
		t->linear = !repeat;
		textures[key] = t;
		return t;
	}

	void SetTextureFilter(Texture* t, bool linear) { if (t) t->linear = linear; }

	// ---------------------------------------------------------------- frame
	static u64 frameStart;

	void Init()
	{
		vid_set_mode(DM_640x480, PM_RGB565);
		pvr_init_params_t params = {
			{ PVR_BINSIZE_16, PVR_BINSIZE_0, PVR_BINSIZE_16, PVR_BINSIZE_0, PVR_BINSIZE_16 },
			TaVertBuf,     // TA vertex buffer (x2)
			0,             // no vertex DMA
			0,             // no FSAA
			1,             // translucent list unsorted (draw order like the original)
			3,             // extra OPBs
			0,
			0,
		};
		pvr_init(&params);
		pvr_set_bg_color(0, 0, 0);
		// punch-through: alpha >= 0x80 (C3D_AlphaTest(GPU_GREATER, 0x7F))
		PVR_SET(0x011C, 0x80);

		arena = (u8*)memalign(32, arenaSize);

		// 8x8 white texture for flat shapes
		whiteTex.w = whiteTex.h = 8;
		whiteTex.fmt = PVR_TXRFMT_ARGB4444 | PVR_TXRFMT_TWIDDLED;
		whiteTex.ptr = pvr_mem_malloc(8 * 8 * 2);
		static u16 white[64];
		for (auto& p : white) p = 0xFFFF;
		pvr_txr_load(white, whiteTex.ptr, sizeof(white));
		whiteTex.repeat = true;
		whiteTex.linear = false;
		whiteTex.alpha = 0;   // alpha is 1 everywhere: usable in the opaque list (silhouette)

		for (auto& l : lists) l.reserve(512);
		logf_("PVR ready, free VRAM %u KB\n", (unsigned)(pvr_mem_available() / 1024));
	}

	static u32 clearColor;

	void BeginFrame(u32 clearRGB)
	{
		frameStart = NowMicros();
		clearColor = clearRGB;
		for (auto& l : lists) l.clear();
		arenaUsed = 0;
		frameCounter++;
		skinRecentCount = 0;
		skinSlotsUsed = 0;
		ResetState();
		stats = Stats();
	}

	static void letterbox()
	{
		// black bars around the 5:3 viewport (end of the translucent list, on top of everything)
		static SpriteVertex bars[8];
		const float top = -VpY / Scale2D, bottom = GameH + VpY / Scale2D;
		auto quad = [](SpriteVertex* v, float y0, float y1)
		{
			const float x0 = 0, x1 = GameW;
			SpriteVertex a = { x0, y0, 0, 0, 0, 0xFF000000 }, b = { x1, y0, 0, 1, 0, 0xFF000000 };
			SpriteVertex c = { x1, y1, 0, 1, 1, 0xFF000000 }, d = { x0, y1, 0, 0, 1, 0xFF000000 };
			v[0] = a; v[1] = b; v[2] = d; v[3] = c;
		};
		quad(bars, top, 0);
		quad(bars + 4, GameH, bottom);
		State saved = cur;
		cur = State();
		cur.depth = Depth::Always;
		cur.blend = Blend::Premul;
		cur.cull = false;
		DrawSprites(&whiteTex, bars, 8, true);
		cur = saved;
	}

	void EndFrame()
	{
		letterbox();
		for (auto& s : skinSlots) s = SkinSlot();
		u64 t0 = NowMicros();
		pvr_wait_ready();
		u64 tw = NowMicros();
		pvr_set_bg_color(((clearColor >> 16) & 0xFF) / 255.0f, ((clearColor >> 8) & 0xFF) / 255.0f, (clearColor & 0xFF) / 255.0f);
		pvr_scene_begin();
		frameVerts0 = sentVerts;
		frameHeaders0 = sentHeaders;
		for (int l = 0; l < NumLists; l++)
		{
			pvr_list_begin(pvrList[l]);
			haveLastKey = false;
			for (const Cmd& c : lists[l])
				runCmd(c);
			pvr_list_finish();
		}
#if defined(BENCH) || defined(AUTOPLAY)
		{
			// TA parameter data per frame and list (vertex buffer overflow hangs real hardware;
			// emulators neither limit it nor report the TA registers)
			static u32 lastV, lastH, maxB, frames;
			const u32 b = (sentVerts - lastV + sentHeaders - lastH) * 32;
			const u32 lastH0 = lastH;
			lastV = sentVerts; lastH = sentHeaders;
			static u32 mx[5];
			static u32 dropped;
			dropped += stats.dropped;
			if (b > maxB) { maxB = b; for (int k = 0; k < 4; k++) mx[k] = stats.sent[k]; mx[4] = sentHeaders - lastH0; }
			if (++frames % 60 == 0)
			{
				logf_("TA mem: max %lu KB per frame (verts L %lu S %lu W %lu P %lu, %lu headers), dropped %lu cmds, VRAM free %lu KB\n", maxB / 1024, mx[0], mx[1], mx[2], mx[3], mx[4], dropped, (u32)(pvr_mem_available() / 1024));
				dropped = 0;
				maxB = 0;
			}
		}
#endif
		pvr_scene_finish();
		u64 t1 = NowMicros();
		pvr_stats_t ps;
		if (pvr_get_stats(&ps) == 0)
		{
			stats.rndMs = ps.rnd_last_time / 1e6f;   // nanoseconds
			stats.taMs = ps.reg_last_time / 1e6f;
		}
		stats.waitMs = (tw - t0) / 1000.0f;
		stats.submitMs = (t1 - tw) / 1000.0f;
		stats.frameMs = (t1 - frameStart) / 1000.0f;
		stats.vramFree = pvr_mem_available();
		lastStats = stats;
	}

	const Stats& LastStats() { return lastStats; }
}

// Dreamcast renderer on the PowerVR2 (KallistiOS, no GL).
//
// The PVR has no vertex shaders: everything is transformed on the SH-4 (ftrv) and sent to the Tile
// Accelerator already in screen space. Draw commands are collected during the frame and in EndFrame
// they are submitted list by list (opaque, punch-through, translucent), each in the order requested.
// The translucent list is not sorted (presort mode), matching the original's draw order.
//
// Lighting (Default.hlsl, like the 3DS TexEnv stages): texture * material, then three blends towards
// shadow (a), white (r) and vertical fog (g). Expanded:
//     color = texture * material*(1-a)(1-r)(1-g) + [shadow*a(1-r)(1-g) + white*r(1-g) + fog*g]
// which on the PVR is a (modulated) base color + offset ("specular") color.
#pragma once
#include "platform.h"
#include "math3d.h"

namespace Gfx
{
	struct Texture
	{
		void* ptr = nullptr;    // texture memory (pvr_ptr_t)
		u16 w = 0, h = 0;       // size in VRAM (power of 2)
		u32 fmt = 0;            // PVR_TXRFMT_*
		u8 alpha = 0;           // 0 opaque, 1 cutout (1555), 2 partial alpha (4444)
		bool linear = false, repeat = true, mipmap = false;
		u16 srcW = 0, srcH = 0; // size of the source image
	};

	// ---- state (captured by every draw command)
	enum class Depth : u8
	{
		Write,      // "closer" test and write (normal geometry)
		Test,       // test without writing (3D sprites, transparent models)
		Behind,     // only where it is behind something, no writes (silhouette)
		Always,     // no test, no writes (2D)
	};
	enum class Blend : u8
	{
		Opaque,     // no blending: opaque list, or punch-through if the texture has alpha
		Premul,     // ONE, 1 - SRC_ALPHA (Foster: premultiplied colors)
		Alpha,      // SRC_ALPHA, 1 - SRC_ALPHA (skybox)
		Additive,   // ONE, ONE
	};

	void SetDepth(Depth d);
	void SetBlend(Blend b);
	void SetCull(bool on);
	// final depth = (1/w) * scale + add (bias for ghost blocks, strawberry effect)
	void SetDepthMap(float scale, float add);
	void ResetState();      // Write + Opaque + cull + no bias

	// RenderState.SunDirection / VerticalFogColor (the title screen uses other values)
	void SetSun(Vec3 dir);
	void SetFogColor(u32 rgb);
	// port-specific distance fog (PVR fog table, per pixel, free on the CPU): from start to end
	// (view distance) the lit geometry fades to rgb. Applies to the draws recorded while it is on
	void SetDistanceFog(bool on, float start = 0, float end = 0, u32 rgb = 0);
	Vec3 WorldSun();

	// ---- camera (column vectors: clip = projection * view * world)
	extern Mat4 projection;
	extern Mat4 view;
	extern float nearPlane;
	Mat4 Perspective(float fovYDeg, float aspect, float zNear, float zFar);
	Mat4 LookAt(Vec3 eye, Vec3 target, Vec3 up = Vec3(0, 0, 1));
	void SetPerspective(float fovYDeg, float zNear, float zFar);   // with the 3D viewport's aspect

	// the game viewport: the original's 400x240 scaled by 1.6 and centered (black bars)
	constexpr float GameW = 400, GameH = 240;
	constexpr float Aspect = GameW / GameH;

	// ---- frame
	void Init();
	void BeginFrame(u32 clearRGB);
	void EndFrame();

	// ---- textures (DATA_ROOT/tex/<key>.dt, loaded once)
	Texture* GetTexture(const char* key, bool repeat = true);
	void SetTextureFilter(Texture* t, bool linear);
	Texture* White();

	// colors as 0xAABBGGRR (like the 3DS TexEnv), premultiplied
	constexpr u32 WhiteABGR = 0xFFFFFFFF;
	u32 ColorABGR(u32 rgb, float alpha = 1.0f);

	// ---- level geometry: one 32-byte vertex (a cache line) with everything the renderer reads
	struct LevelVertex
	{
		float x, y, z;      // position (in the world, before the chunk's offset)
		float u, v;
		u32 argb, oargb;    // lit colors (LevelColors), for meshes drawn with lit = true
		s8 light;           // dot(normal, sun) * 127
		u8 pad[3];
	};
	static_assert(sizeof(LevelVertex) == 32, "LevelVertex is one cache line");
	struct LevelMesh
	{
		const LevelVertex* verts;
		u32 vcount;
		const u16* indices; // triangle strips relative to verts: [n, n indices], [n, ...] ...
		u32 icount;         // u16 words in indices
		Vec3 bmin, bmax;    // world bounds (before the offset): whole mesh in front of the near
		                    // plane -> transformed and sent to the TA in one pass, no clipping
		bool lit = false;   // the vertices' argb/oargb are valid (LevelColors)
	};
	// lights level vertices once (sun + vertical fog, white tint, offset 0, the current fog color)
	// into their argb/oargb. DrawLevel uses those for a mesh with lit = true while the tint is white,
	// the fog color is that same one and the vertical fog can't differ from offset 0 (no vertical
	// offset, or the mesh is above the fog both ways); otherwise it lights the vertices every frame
	void LevelColors(LevelVertex* verts, u32 count);
	// offset = the chunk's displacement in the world (moving blocks, floating decorations)
	void DrawLevel(const Texture* tex, const LevelMesh& mesh, Vec3 offset, u32 tintABGR = WhiteABGR);

	// ---- skinned models: skinning on the CPU (up to 4 bones per vertex)
	struct SkinVertex
	{
		float pos[3], uv[2];
		s8 nrm[4];
		u8 joint[4];        // bone index (the .mdl stores index * 3; model.cpp converts it on load)
		u8 weight[4];       // * 255
	};
	struct SkinPart
	{
		const SkinVertex* verts;
		u32 vcount;
		const u16* indices;   // triangle strips like LevelMesh: [n, n indices]...
		u32 icount;           // u16 words in indices
		// optional (model.cpp sorts the vertices on load): the first vertices have one bone each and
		// come grouped by joint as runs of [joint, count] pairs; the rest blend several bones
		const u16* runs = nullptr;
		u32 numRuns = 0;
		// then the blended vertices, grouped by their bones: [nb, j0, j1, j2, j3, count] per group,
		// each vertex's slots k < nb holding joint jk and its weight
		const u16* groups = nullptr;
		u32 numGroups = 0;
	};
	// bones: nj row-major 3x4 matrices (12 floats); world: model matrix
	void DrawSkinned(const Texture* tex, const SkinPart& part, const float* bones, int numJoints, const Mat4& world,
		u32 tintABGR, float effects);

	// ---- triangle strips ([n, n indices]..., like LevelMesh) already in world space, with normals (hair)
	struct WorldVertex { float pos[3]; float nrm[3]; };
	void DrawLitWorld(const Texture* tex, const WorldVertex* verts, u32 vcount, const u16* indices, u32 icount,
		u32 tintABGR, float effects);

	// ---- sprites: quads of 4 vertices each, as a strip a, b, d, c (corners a-b-c-d around the quad;
	// triangles a-b-d and b-d-c); premultiplied ARGB color. Drawn without culling
	struct SpriteVertex { float x, y, z, u, v; u32 argb; };
	// screen = 2D in the original's pixels (400x240); otherwise in the world with the current camera
	void DrawSprites(const Texture* tex, const SpriteVertex* verts, u32 count, bool screen);
	// in the world with a model matrix (skybox)
	void DrawSpritesModel(const Texture* tex, const SpriteVertex* verts, u32 count, const Mat4& model);

	// ---- per-frame memory (valid until EndFrame)
	void* FrameAlloc(size_t bytes);

	// waitMs: waiting for the PVR to finish the previous frame; submitMs: transform + TA submission (CPU);
	// rndMs/taMs: the PVR's own render / TA times of the last finished frame
	struct Stats { u32 tris, verts, cmds, clipped; float frameMs, waitMs, submitMs, xfMs, rndMs, taMs; size_t vramFree;
		float xfType[4]; u32 vType[4]; float emType[4]; u32 sent[4]; float skMs[3]; u32 skV[3]; u32 dropped; };   // skinned: runs, blended, recolor   // level, skinned, world, sprites
	const Stats& LastStats();
}

// Celeste 64 for Dreamcast (based on the 3DS port).
//
// Controls (like the original with a gamepad):
//   Stick       move             D-pad    camera (turn / zoom)
//   A / Y       jump             X / B    dash
//   L / R       climb            START    pause
//   Trigger + START: show / hide the debug overlay

#include <kos.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <array>
#include <vector>

#include "actors.h"
#include "audio.h"
#include "menu.h"
#include "scenes.h"
#include <functional>
#include "save.h"
#include "cutscene.h"
#include "gfx.h"
#include "sprites.h"
#include "input.h"
#include "math3d.h"
#include "model.h"
#include "player.h"
#include "world.h"

KOS_INIT_FLAGS(INIT_DEFAULT);

#define CLEAR_COLOR 0x444C83   // World.Render: target.Clear(0x444c83)

constexpr float FOV_Y = 45.0f;        // Camera.cs: PI/4 * FOVMultiplier
constexpr int MAX_STEPS = 4;          // max logic steps per frame
constexpr float GHOST_DEPTH_SCALE = 0.999f;   // inactive cassette blocks: pushed back a hair
// port-specific: the original sees up to the far plane (800). The Dreamcast only draws what is
// closer than DRAW_DISTANCE and hides the edge with distance fog (PVR fog table, free on the CPU);
// FOG_END is below DRAW_DISTANCE because the fog uses the view depth, which is shorter than the
// distance towards the edges of the screen
constexpr float DRAW_DISTANCE = 400.0f;
constexpr float FOG_START = 170.0f;
constexpr float FOG_END = 330.0f;
constexpr u32 FOG_COLOR = 0xdceaf0;             // the vertical fog color (the horizon of the sky)
constexpr float DETAIL_DISTANCE = 260.0f;     // spikes and props: tiny beyond this, and fogged
constexpr float SKY_DEPTH = 0.00015f;         // just in front of the PVR background plane (0.0001)
constexpr float POST_DEPTH = 1.0f;            // strawberry effect: in front of the whole world (1/w <= 1/20)

// ---------------------------------------------------------------- logging and time
void logf_(const char* fmt, ...)
{
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	fputs(buf, stdout);   // emulator console / dcload
}

u64 NowMicros() { return timer_us_gettime64(); }

#ifdef BENCH
// per-section times of the frame (ms): BENCH_MARK(-1) starts, BENCH_MARK(k) ends section k
static float benchSec[5];
static u64 benchMark;
#define BENCH_MARK(k) do { u64 t_ = NowMicros(); if ((k) >= 0) benchSec[(k)] = (t_ - benchMark) / 1000.0f; benchMark = t_; } while (0)
#else
#define BENCH_MARK(k) do {} while (0)
#endif

// ---------------------------------------------------------------- level (.lvl from tools/convert.py)
struct LevelHeader { char magic[4]; u32 version, numTex, numChunks, numParts, numVerts, numIdx; float spawn[3], angle; u32 numCheckpoints; };
struct LvlCheckpoint { float pos[3], angle; };
struct Chunk { float min[3], max[3]; u32 vstart, vcount, pstart, pcount, group; };
struct Part { u32 tex, istart, icount; };
// on disk: normal as signed bytes
struct FileVertex { float pos[3], uv[2]; s8 nrm[4]; };
struct PartRange { u32 vfirst, vcount; };

static LevelHeader hdr;
static char skyName[32];
static std::vector<CheckpointInfo> checkpoints;
static Gfx::Texture** levelTex;
static Chunk* chunks;
static Part* parts;
static PartRange* partRanges;
static Gfx::LevelVertex** chunkVerts;
static u16** chunkIdx;

static std::vector<std::array<Gfx::Texture*, 6>> skyLayers;   // one sky or several layers ("bsides_0..2")
static Gfx::SpriteVertex skyVerts[6][4];   // one quad per face (Gfx::DrawSprites: a, b, d, c)

static char levelMusic[32], levelAmbience[32];

// converts a chunk's vertices: flips v and computes the sun lighting. The colors are computed once
// here for every chunk (at offset 0); Gfx::DrawLevel decides whether they still hold where it is
static void convertChunk(const Chunk& ch, const FileVertex* src, Gfx::LevelVertex* dst, Vec3 sun)
{
	for (u32 k = 0; k < ch.vcount; k++)
	{
		const FileVertex& s = src[k];
		Gfx::LevelVertex& d = dst[k];
		d.x = s.pos[0];
		d.y = s.pos[1];
		d.z = s.pos[2];
		d.u = s.uv[0];
		d.v = 1.0f - s.uv[1];   // the 3DS has the texture origin at the bottom, the PVR at the top
		// Default.hlsl per vertex, done once: the dot product with the sun
		float dsun = (s.nrm[0] * sun.x + s.nrm[1] * sun.y + s.nrm[2] * sun.z) / 127.0f;
		d.light = (s8)Calc::Clamp(rintf(dsun * 127.0f), -127, 127);
		d.pad[0] = d.pad[1] = d.pad[2] = 0;
		d.argb = d.oargb = 0;
	}
	Gfx::LevelColors(dst, ch.vcount);
}

static bool loadLevel(const char* name)
{
	char path[128];
	snprintf(path, sizeof(path), DATA_ROOT "levels/%s.lvl", name);
	FILE* f = fopen(path, "rb");
	if (!f) { logf_("missing %s\n", path); return false; }
	fread(&hdr, sizeof(hdr), 1, f);
	if (memcmp(hdr.magic, "C64L", 4) != 0 || hdr.version != 10) { logf_("invalid .lvl format\n"); fclose(f); return false; }
	fread(skyName, 32, 1, f);
	for (u32 i = 0; i < hdr.numCheckpoints; i++)
	{
		LvlCheckpoint c;
		fread(&c, sizeof(c), 1, f);
		checkpoints.push_back({ Vec3(c.pos[0], c.pos[1], c.pos[2]), c.angle });
	}
	u32 floatGroups = 0;
	fread(&floatGroups, 4, 1, f);
	Actors::InitFloating((int)floatGroups);
	float snow[4];
	fread(snow, 4, 4, f);
	Actors::snowAmount = snow[0];
	Actors::snowDirection = Vec3(snow[1], snow[2], snow[3]);
	fread(levelMusic, 32, 1, f);
	fread(levelAmbience, 32, 1, f);

	char (*names)[32] = (char(*)[32])malloc(32 * hdr.numTex);
	fread(names, 32, hdr.numTex, f);
	chunks = (Chunk*)malloc(sizeof(Chunk) * hdr.numChunks);
	fread(chunks, sizeof(Chunk), hdr.numChunks, f);
	parts = (Part*)malloc(sizeof(Part) * hdr.numParts);
	fread(parts, sizeof(Part), hdr.numParts, f);
	partRanges = (PartRange*)calloc(hdr.numParts, sizeof(PartRange));
	long vertsAt = ftell(f);
	long idxAt = vertsAt + (long)sizeof(FileVertex) * hdr.numVerts;
	chunkVerts = (Gfx::LevelVertex**)calloc(hdr.numChunks, sizeof(Gfx::LevelVertex*));
	chunkIdx = (u16**)calloc(hdr.numChunks, sizeof(u16*));
	u32 maxV = 1;
	for (u32 c = 0; c < hdr.numChunks; c++) if (chunks[c].vcount > maxV) maxV = chunks[c].vcount;
	FileVertex* tmp = (FileVertex*)malloc(sizeof(FileVertex) * maxV);
	bool memOk = tmp != nullptr;
	const Vec3 sun = Gfx::WorldSun();
	size_t levelBytes = 0;
	for (u32 c = 0; c < hdr.numChunks && memOk; c++)
	{
		Chunk& ch = chunks[c];
		u32 icount = 0;
		for (u32 p = 0; p < ch.pcount; p++) icount += parts[ch.pstart + p].icount;
		chunkVerts[c] = (Gfx::LevelVertex*)malloc(sizeof(Gfx::LevelVertex) * (ch.vcount ? ch.vcount : 1));
		chunkIdx[c] = (u16*)malloc(sizeof(u16) * (icount ? icount : 1));
		if (!chunkVerts[c] || !chunkIdx[c]) { memOk = false; break; }
		levelBytes += sizeof(Gfx::LevelVertex) * ch.vcount + sizeof(u16) * icount;
		fseek(f, vertsAt + (long)sizeof(FileVertex) * ch.vstart, SEEK_SET);
		fread(tmp, sizeof(FileVertex), ch.vcount, f);
		convertChunk(ch, tmp, chunkVerts[c], sun);
		// each part's indices are stored back to back in the chunk's block, relative to the
		// first vertex the part uses (each part is transformed on its own)
		u32 at = 0;
		for (u32 p = 0; p < ch.pcount; p++)
		{
			Part& part = parts[ch.pstart + p];
			u16* idx = chunkIdx[c] + at;
			fseek(f, idxAt + 2L * part.istart, SEEK_SET);
			fread(idx, 2, part.icount, f);
			// triangle strips: [vertex count n, n indices] back to back
			u32 lo = 0xFFFF, hi = 0;
			for (u32 k = 0; k < part.icount; k += 1 + idx[k])
				for (u32 j = 1; j <= idx[k]; j++) { u32 v = idx[k + j]; if (v < lo) lo = v; if (v > hi) hi = v; }
			if (!part.icount) lo = hi = 0;
			for (u32 k = 0; k < part.icount; k += 1 + idx[k])
				for (u32 j = 1; j <= idx[k]; j++) idx[k + j] -= (u16)lo;
			partRanges[ch.pstart + p] = { lo, part.icount ? hi - lo + 1 : 0 };
			part.istart = at;
			at += part.icount;
		}
	}
	free(tmp);
	if (!memOk)
	{
		logf_("out of memory loading %s\n", name);
		free(names);
		fclose(f);
		return false;
	}
	logf_("%s geometry: %u KB\n", name, (unsigned)(levelBytes / 1024));
	fseek(f, idxAt + 2L * hdr.numIdx, SEEK_SET);
	bool ok = World::LoadCollision(f);
	// actors: (type, position, angle, flags, solid they are attached to, text)
	u32 numActors = 0;
	fread(&numActors, 4, 1, f);
	for (u32 i = 0; i < numActors; i++)
	{
		u32 type, flags;
		s32 attach;
		float d[4];
		char text[32];
		fread(&type, 4, 1, f);
		fread(d, 4, 4, f);
		fread(&flags, 4, 1, f);
		fread(&attach, 4, 1, f);
		float extra[3];
		fread(extra, 4, 3, f);
		fread(text, 32, 1, f);
		Vec3 pos(d[0], d[1], d[2]);
		// HandleActorCreation: Facing = AngleToVector(angle - 90°)
		Vec2 facing = Calc::AngleToVector(d[3] * DEG2RAD - PI / 2);
		if (type == 1)
		{
			Strawberry st;
			st.id = (int)Actors::strawberries.size();
			st.sid = std::string(name) + "/" + std::to_string(st.id);   // "{map}/{counter}"
			st.position = pos;
			st.hasBubble = (flags & 4) != 0;
			st.bubbleTo = Vec3(extra[0], extra[1], extra[2]);
			st.locked = (flags & 1) != 0;
			st.playUnlockSound = (flags & 2) == 0;
			memcpy(st.unlockGroup, text, 32);
			Actors::strawberries.push_back(st);
		}
		else if (type == 2)
		{
			Spring s;
			s.base = s.position = pos;
			s.facing = facing;
			s.attach = attach;
			Actors::springs.push_back(s);
		}
		else if (type == 3)
		{
			Refill r;
			r.position = pos;
			r.isDouble = (flags & 1) != 0;
			Actors::refills.push_back(r);
		}
		else if (type == 4)
		{
			Feather fe;
			fe.position = pos;
			Actors::feathers.push_back(fe);
		}
		else if (type == 10)
		{
			Cassette c;
			c.position = pos;
			c.map = std::string(text, strnlen(text, 32));
			Actors::cassettes.push_back(c);
		}
		else if (type == 11)
		{
			Coin c;
			c.position = pos;
			Actors::coins.push_back(c);
		}
		else if (type >= 6 && type <= 9)
		{
			Npc n;
			n.type = (int)type;
			n.position = pos;
			n.facing = facing;
			n.dialog = std::string(text, strnlen(text, 32));
			Cutscenes::npcs.push_back(n);
		}
	}
	// dynamic solids: (type, center, target, flags, group)
	u32 numBlocks = 0;
	fread(&numBlocks, 4, 1, f);
	for (u32 i = 0; i < numBlocks; i++)
	{
		Block b;
		float c[3], e[3];
		fread(&b.kind, 4, 1, f);
		fread(c, 4, 3, f);
		fread(e, 4, 3, f);
		fread(&b.flags, 4, 1, f);
		fread(b.group, 32, 1, f);
		b.index = (int)i;
		b.start = b.position = Vec3(c[0], c[1], c[2]);
		b.end = Vec3(e[0], e[1], e[2]);
		Actors::blocks.push_back(b);
	}
	fclose(f);

	// checkpoint flags: one per named PlayerSpawn (all except "Start")
	for (size_t i = 1; i < checkpoints.size(); i++)
	{
		CheckpointFlag fl;
		fl.checkpoint = (int)i;
		fl.position = checkpoints[i].position;
		Actors::flags.push_back(fl);
	}
	if (!ok) { logf_("level has no collision data\n"); return false; }

	levelTex = (Gfx::Texture**)calloc(hdr.numTex, sizeof(Gfx::Texture*));
	for (u32 i = 0; i < hdr.numTex; i++)
		levelTex[i] = Gfx::GetTexture(names[i]);
	free(names);

	logf_("level %s: %lu chunks, %lu parts, %lu vertices, %lu indices, %lu textures, %lu checkpoints, skybox %s\n",
		name, hdr.numChunks, hdr.numParts, hdr.numVerts, hdr.numIdx, hdr.numTex, hdr.numCheckpoints, skyName);
	return true;
}

// frees the loaded map (textures and models stay cached for the next one)
static void unloadLevel()
{
	free(chunks); chunks = nullptr;
	free(parts); parts = nullptr;
	free(partRanges); partRanges = nullptr;
	if (chunkVerts)
		for (u32 c = 0; c < hdr.numChunks; c++)
		{
			free(chunkVerts[c]);
			free(chunkIdx[c]);
		}
	free(chunkVerts); chunkVerts = nullptr;
	free(chunkIdx); chunkIdx = nullptr;
	free(levelTex); levelTex = nullptr;
	checkpoints.clear();
	World::solids.clear();
	World::verts.clear();
	World::faces.clear();
	World::volumes.clear();
	Actors::Clear();
	for (auto& n : Cutscenes::npcs) delete n.model;
	Cutscenes::npcs.clear();
	memset(&hdr, 0, sizeof(hdr));
}

// Skybox.cs: cube from -1..1, one texture per face
static void initSkybox()
{
	static const float P[8][3] = {
		{-1,-1, 1}, { 1,-1, 1}, { 1, 1, 1}, {-1, 1, 1},
		{-1,-1,-1}, { 1,-1,-1}, { 1, 1,-1}, {-1, 1,-1},
	};
	// subtexture corners (Foster: 0=top-left, 1=top-right, 2=bottom-right, 3=bottom-left), V flipped
	static const float T[4][2] = { {0, 1}, {1, 1}, {1, 0}, {0, 0} };
	static const int faceVerts[6][4] = {
		{0, 1, 2, 3}, {7, 6, 5, 4}, {4, 5, 1, 0}, {6, 7, 3, 2}, {0, 3, 7, 4}, {5, 6, 2, 1},
	};
	static const int faceUVs[6][4] = {
		{3, 2, 1, 0}, {3, 2, 1, 0}, {2, 3, 0, 1}, {2, 3, 0, 1}, {0, 1, 2, 3}, {2, 3, 0, 1},
	};
	static const int tri[4] = { 0, 1, 3, 2 };
	for (int f = 0; f < 6; f++)
		for (int k = 0; k < 4; k++)
		{
			int corner = tri[k];
			const float* p = P[faceVerts[f][corner]];
			const float* t = T[faceUVs[f][corner]];
			skyVerts[f][k] = { p[0], p[1], p[2], t[0], 1.0f - t[1], 0xFFFFFFFF };
		}
}

static bool texExists(const std::string& key)
{
	FILE* f = fopen((DATA_ROOT "tex/" + key + ".dt").c_str(), "rb");
	if (f) fclose(f);
	return f != nullptr;
}

// World(): one sky "skyboxes/<name>" or a group "skyboxes/<name>_0.._n"
static void loadSkyTextures()
{
	static const char* faceNames[6] = { "u", "d", "n", "s", "e", "w" };
	skyLayers.clear();
	auto addLayer = [](const std::string& base)
	{
		std::array<Gfx::Texture*, 6> faces;
		for (int f = 0; f < 6; f++)
			faces[f] = Gfx::GetTexture((base + "_" + faceNames[f]).c_str(), false);
		skyLayers.push_back(faces);
	};
	std::string base = std::string("sky_") + skyName;
	if (texExists(base + "_u"))
		addLayer(base);
	else
		for (int i = 0; texExists(base + "_" + std::to_string(i) + "_u"); i++)
			addLayer(base + "_" + std::to_string(i));
}

// ---------------------------------------------------------------- render camera
struct ViewPose { Vec3 eye, target; float fovY; };

// ---------------------------------------------------------------- culling
static float planes[4][4];

static void extractPlanes(const Mat4& m)
{
	for (int k = 0; k < 4; k++)
	{
		planes[0][k] = m.m[3][k] + m.m[0][k];
		planes[1][k] = m.m[3][k] - m.m[0][k];
		planes[2][k] = m.m[3][k] + m.m[1][k];
		planes[3][k] = m.m[3][k] - m.m[1][k];
	}
	for (int p = 0; p < 4; p++)
	{
		float l = sqrtf(planes[p][0] * planes[p][0] + planes[p][1] * planes[p][1] + planes[p][2] * planes[p][2]);
		for (int k = 0; k < 4; k++) planes[p][k] /= l;
	}
}

static bool boxVisible(const float* mn, const float* mx, Vec3 eye, float margin, float farPlane)
{
	for (int p = 0; p < 4; p++)
	{
		const float* pl = planes[p];
		float x = pl[0] >= 0 ? mx[0] : mn[0];
		float y = pl[1] >= 0 ? mx[1] : mn[1];
		float z = pl[2] >= 0 ? mx[2] : mn[2];
		if (pl[0] * x + pl[1] * y + pl[2] * z + pl[3] < -margin) return false;
	}
	float dx = fmaxf(fmaxf(mn[0] - eye.x, eye.x - mx[0]), 0);
	float dy = fmaxf(fmaxf(mn[1] - eye.y, eye.y - mx[1]), 0);
	float dz = fmaxf(fmaxf(mn[2] - eye.z, eye.z - mx[2]), 0);
	return dx * dx + dy * dy + dz * dz < farPlane * farPlane;
}

// ---------------------------------------------------------------- drawing
static u16* visible;
static std::vector<u32> ghostChunks;   // inactive cassette blocks (30 % opacity)
static u32 visibleCount;
static u32 statTris, statCalls;

static ModelData playerData;
static SkinnedModel* playerModel;
static Player player;

static Vec3 viewEye;
static bool sphereVisible(Vec3 c, float r)
{
	for (int p = 0; p < 4; p++)
		if (planes[p][0] * c.x + planes[p][1] * c.y + planes[p][2] * c.z + planes[p][3] < -r)
			return false;
	float far = DRAW_DISTANCE + r;
	return (c - viewEye).LengthSquared() < far * far;
}

static void cullChunks(const ViewPose& v)
{
	Mat4 vp = Gfx::Perspective(v.fovY, Gfx::Aspect, Game::Camera.NearPlane, Game::Camera.FarPlane) *
		Gfx::LookAt(v.eye, v.target);
	extractPlanes(vp);
	viewEye = v.eye;
	visibleCount = 0;
	ghostChunks.clear();
	for (u32 c = 0; c < hdr.numChunks; c++)
	{
		const Chunk& ch = chunks[c];
		if (ch.group >= 0x10000)
		{
			// dynamic solid: local bounds + current position
			const Block& b = Actors::blocks[ch.group - 0x10000];
			if (!b.visible) continue;
			// inactive cassette block: goes into the transparent pass
			if (b.kind == Block::Cassette && !World::solids[World::actorSolid[b.index]].collidable)
			{
				ghostChunks.push_back(c);
				continue;
			}
			float mn[3] = { ch.min[0] + b.position.x, ch.min[1] + b.position.y, ch.min[2] + b.position.z };
			float mx[3] = { ch.max[0] + b.position.x, ch.max[1] + b.position.y, ch.max[2] + b.position.z };
			if (boxVisible(mn, mx, v.eye, 2.0f, DRAW_DISTANCE))
				visible[visibleCount++] = c;
			continue;
		}
		if (ch.group >= 0x8000 && ch.group <= 0x8006)
		{
			// detail (spikes, props): beyond DETAIL_DISTANCE it is a couple of pixels; skipped
			float dx = fmaxf(fmaxf(ch.min[0] - v.eye.x, v.eye.x - ch.max[0]), 0);
			float dy = fmaxf(fmaxf(ch.min[1] - v.eye.y, v.eye.y - ch.max[1]), 0);
			float dz = fmaxf(fmaxf(ch.min[2] - v.eye.z, v.eye.z - ch.max[2]), 0);
			if (dx * dx + dy * dy + dz * dz > DETAIL_DISTANCE * DETAIL_DISTANCE) continue;
		}
		float margin = 1.0f + ((ch.group > 0 && ch.group < 0x8000) ? 12.0f : 0.0f);
		if (boxVisible(ch.min, ch.max, v.eye, margin, DRAW_DISTANCE))
			visible[visibleCount++] = c;
	}
}

static void drawChunk(u32 c, Vec3 offset, u32 tint = Gfx::WhiteABGR)
{
	const Chunk& ch = chunks[c];
	for (u32 p = 0; p < ch.pcount; p++)
	{
		const Part& part = parts[ch.pstart + p];
		const Gfx::Texture* tex = levelTex[part.tex];
		if (!tex || !part.icount) continue;
		const PartRange& r = partRanges[ch.pstart + p];
		Gfx::LevelMesh mesh = { chunkVerts[c] + r.vfirst, r.vcount, chunkIdx[c] + part.istart, part.icount,
			Vec3(ch.min[0], ch.min[1], ch.min[2]), Vec3(ch.max[0], ch.max[1], ch.max[2]), true };
		Gfx::DrawLevel(tex, mesh, offset, tint);
		statTris += part.icount / 3;
		statCalls++;
	}
}

static void renderWorld(const ViewPose& v)
{
	Gfx::SetPerspective(v.fovY, Game::Camera.NearPlane, Game::Camera.FarPlane);
	Gfx::view = Gfx::LookAt(v.eye, v.target);

	// skybox (World.Render: scale 300, z * 0.5, centered on the camera, no depth):
	// at a fixed depth just in front of the background, so anything in the world covers it.
	// The first layer goes in the opaque list (drawn before the level, cheap on the PVR and
	// independent of how translucent depth tests are handled); extra layers blend on top
	Gfx::ResetState();
	Gfx::SetCull(false);
	Gfx::SetDepthMap(0, SKY_DEPTH);
	for (size_t layer = 0; layer < skyLayers.size(); layer++)
	{
		Gfx::SetBlend(layer == 0 ? Gfx::Blend::Opaque : Gfx::Blend::Alpha);
		Gfx::SetDepth(layer == 0 ? Gfx::Depth::Write : Gfx::Depth::Test);
		// RotZ(i * GeneralTimer * 0.01) * Scale(1, 1, 0.5) * Translate(camera), size 300
		Mat4 m = Mat4::Translate(v.eye) * Mat4::Scale(Vec3(1, 1, 0.5f)) *
			Mat4::RotateZ(layer * Actors::GeneralTimer * 0.01f) * Mat4::Scale(300.0f);
		for (int f = 0; f < 6; f++)
			if (skyLayers[layer][f])
				Gfx::DrawSpritesModel(skyLayers[layer][f], skyVerts[f], 4, m);
	}
	Gfx::ResetState();

	// level geometry (and everything lit after it) with distance fog
	Gfx::SetDistanceFog(true, FOG_START, FOG_END, FOG_COLOR);
	for (u32 i = 0; i < visibleCount; i++)
	{
		u32 c = visible[i];
		const Chunk& ch = chunks[c];
		Vec3 offset;
		if (ch.group >= 0x10000)
			offset = Actors::blocks[ch.group - 0x10000].RenderOffset();   // dynamic solid + shake
		else if (ch.group > 0)
			offset = Vec3(0, 0, Actors::FloatingOffset((int)ch.group)); // FloatingDecoration: sin(t) * 12
		drawChunk(c, offset);
	}

	// Madeline and strawberries (the ones being collected go in the effect below)
	bool strawbEffect = player.InStrawbGet();
	// silhouette (ModelFlags.Silhouette): Madeline's hidden parts, in her hair color
	if (playerModel && player.DrawModel && !strawbEffect)
	{
		u32 c = player.HairColor();
		u32 abgr = 0xFF000000 | ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF);
		Gfx::SetDepth(Gfx::Depth::Behind);
		playerModel->DrawTinted(player.ModelMatrix(), abgr, Sprites::White());
		if (player.DrawHair)
			player.HairModel.Draw();
		Gfx::SetDepth(Gfx::Depth::Write);
	}
	if (playerModel && player.DrawModel && !strawbEffect)
	{
		playerModel->Draw(player.ModelMatrix());
		statTris += playerData.numIdx / 3;
		statCalls += playerData.parts.size();
	}
	if (player.DrawHair && !strawbEffect)
		player.HairModel.Draw();
	Actors::DrawModels(false);
	Cutscenes::DrawNpcs();

	// 3D sprites: shadows, fall guide, halos
	Sprites::Flush3D();

	// transparent models: dash trails and already collected strawberries (no depth writes)
	Gfx::SetBlend(Gfx::Blend::Premul);
	Gfx::SetDepth(Gfx::Depth::Test);
	Actors::DrawGhosts(Sprites::White());
	player.DrawTrails(Sprites::White());
	if (!ghostChunks.empty())
	{
		// CassetteBlock.SetOn(false): Color.White * 0.30 (premultiplied); the two-color blocks share
		// faces: the inactive one is pushed back a hair so it doesn't z-fight with the active one
		Gfx::SetDepthMap(GHOST_DEPTH_SCALE, 0);
		for (u32 c : ghostChunks)
			drawChunk(c, Actors::blocks[chunks[c].group - 0x10000].RenderOffset(), 0x4D4D4D4D);
	}
	Gfx::ResetState();

	// World.Render: strawberry collect effect. The black backdrop and the image go into the
	// translucent list at a fixed depth between the world and the models, which are "in front of everything"
	if (strawbEffect)
	{
		static Gfx::Texture* splash = Gfx::GetTexture("spr_splash", false);
		Sprites::Begin2D();
		Gfx::SetDepth(Gfx::Depth::Test);
		Gfx::SetDepthMap(0, POST_DEPTH * 0.5f);
		Sprites::Rect2D(0, 0, 400, 240, Color4(0, 0, 0, 1) * 0.90f);
		Sprites::Flush2D();
		Gfx::SetDepthMap(0, POST_DEPTH * 0.6f);
		// the 256 px image at 240/360 scale
		float sz = 256.0f * 240.0f / 360.0f;
		Sprites::Image2D(splash, 200 - sz / 2, 120 - sz / 2, sz, sz, Color4());
		Sprites::End2D();
		Gfx::SetDepthMap(1, POST_DEPTH);
		if (playerModel)
			playerModel->Draw(player.ModelMatrix());
		player.HairModel.Draw();
		Actors::DrawModels(true);
		Gfx::ResetState();
	}
	Gfx::SetDistanceFog(false);
}

// ---------------------------------------------------------------- 2D UI (strawberry counter and transition)
static int returnCheckpoint = 0;     // main level checkpoint when entering an extra level
static GameCamera returnCamera;       // main level camera (the original does not unload it)
static bool inEnding = false;        // World.IsInEndingArea
static double musicTime = 0;         // for the music beats (cassette blocks)
static int lastBeat = -1;

static float strawbCounterEase, strawbCounterCooldown, strawbCounterWiggle;
static int strawbCounterWas;

static void updateHud(float dt)
{
	// World.Update: strawberry counter
	if (strawbCounterWas != Actors::collectedCount)
	{
		strawbCounterCooldown = 4.0f;
		strawbCounterWiggle = 1.0f;
		strawbCounterWas = Actors::collectedCount;
	}
	else
		Calc::ApproachRef(strawbCounterWiggle, 0, dt / .6f);

	if (player.InStrawbGet())
		strawbCounterCooldown = 2.0f;
	else
		strawbCounterCooldown -= dt;

	if (strawbCounterCooldown > 0 || player.InStrawbGet() || inEnding)
		strawbCounterEase = Calc::Approach(strawbCounterEase, 1, dt * 6.0f);
	else
		strawbCounterEase = Calc::Approach(strawbCounterEase, 0, dt * 6.0f);
}

// ---------------------------------------------------------------- transitions (Game.cs + Screenwipes)
enum Wipe { WipeAngled, WipeSlide, WipeSpotlight };
struct TransitionState
{
	int step = 0;               // 0 none, 1 to black, 2 black, 3 from black
	float percent = 0, hold = 0;
	Wipe to = WipeAngled, from = WipeAngled;
	std::function<void()> perform;
};
static TransitionState trans;

static float wipeDuration(Wipe w) { return w == WipeAngled ? 0.50f : (w == WipeSlide ? 0.20f : 1.2f); }
static bool inTransition() { return trans.step != 0; }

static void startTransition(Wipe to, Wipe from, float hold, std::function<void()> perform)
{
	if (trans.step) return;
	trans.step = 1;
	trans.percent = 0;
	trans.hold = hold;
	trans.to = to;
	trans.from = from;
	trans.perform = perform;
	if (to == WipeSpotlight) Audio::Play("ui_spotlight_out");
}

static void transitionUpdate(float dt)
{
	if (!trans.step) return;
	if (trans.step == 1)
	{
		trans.percent = Calc::Approach(trans.percent, 1.0f, dt / wipeDuration(trans.to));
		if (trans.percent >= 1) trans.step = 2;
	}
	else if (trans.step == 2)
	{
		trans.hold -= dt;
		if (trans.hold <= 0)
		{
			if (trans.perform) trans.perform();
			trans.step = 3;
			trans.percent = 0;
			if (trans.from == WipeSpotlight) Audio::Play("ui_spotlight_in");
		}
	}
	else
	{
		trans.percent = Calc::Approach(trans.percent, 1.0f, dt / wipeDuration(trans.from));
		if (trans.percent >= 1) trans.step = 0;
	}
}

static void drawTransition()
{
	if (!trans.step) return;
	const bool fromBlack = trans.step == 3;
	const Wipe wipe = fromBlack ? trans.from : trans.to;
	const float percent = trans.step == 2 ? 1.0f : trans.percent;
	const float W = 640, H = 360;            // the original draws at 640x360
	const float sx = 400.0f / W, sy = 240.0f / H;
	const Color4 black(0, 0, 0, 1);
	if ((percent <= 0 && fromBlack) || (percent >= 1 && !fromBlack))
	{
		Sprites::Rect2D(0, 0, 400, 240, black);
		return;
	}
	auto tri = [&](Vec2 a, Vec2 b, Vec2 c)
	{
		Sprites::Triangle2D(Vec2(a.x * sx, a.y * sy), Vec2(b.x * sx, b.y * sy), Vec2(c.x * sx, c.y * sy), black);
	};
	if (wipe == WipeAngled)
	{
		const int Rows = 12;
		const float AngleSize = 64;
		float rowHeight = (H + 20) / Rows;
		float left = -AngleSize, width = W + AngleSize;
		for (int i = 0; i < Rows; i++)
		{
			float x = left, y = -10 + i * rowHeight, e = 0;
			float across = i / (float)Rows;
			float delay = (fromBlack ? 1 - across : across) * 0.3f;
			if (percent > delay)
				e = fminf(1.0f, (percent - delay) / 0.7f);
			if (fromBlack)
				e = 1 - e;
			float w = width * e;
			Vec2 t[6] = {
				{ x, y }, { x + w, y }, { x, y + rowHeight },
				{ x + w, y }, { x + w + AngleSize, y + rowHeight }, { x, y + rowHeight },
			};
			if (fromBlack)
				for (auto& p : t) { p.x = W - p.x; p.y = H - p.y; }
			tri(t[0], t[1], t[2]);
			tri(t[3], t[4], t[5]);
		}
	}
	else if (wipe == WipeSlide)
	{
		// SlideWipe: a slanted rectangle sweeping across the screen
		const float shift = 64;
		float rx = fromBlack ? Calc::Lerp(-shift, W, percent) : Calc::Lerp(-W, -shift, percent);
		float rw = W + shift * 2;
		Vec2 a(rx + shift, 0), b(rx + rw, 0), c(rx + rw - shift, H), d(rx, H);
		tri(a, b, c);
		tri(a, c, d);
	}
	else
	{
		// SpotlightWipe: a circle opening from the center
		float ease = fromBlack ? percent : 1 - percent;
		const float openRadius = 96;
		float radius;
		if (ease < 0.3f)
		{
			float t = ease / 0.3f;
			radius = (t < 0.5f ? 4 * t * t * t : 1 - powf(-2 * t + 2, 3) / 2) * openRadius;
		}
		else if (ease < 0.7f)
			radius = openRadius;
		else
			radius = openRadius + ((ease - 0.7f) / 0.3f) * (W - openRadius);
		Vec2 c(W / 2, H / 2);
		Vec2 last(1, 0);
		for (int i = 0; i < 256; i += 12)
		{
			Vec2 next = Calc::AngleToVector(((i + 12.0f) / 256) * TAU);
			tri(c + last * 5000, c + last * radius, c + next * radius);
			tri(c + last * 5000, c + next * 5000, c + next * radius);
			last = next;
		}
	}
}

enum class SceneId { Title, Overworld, World };
static SceneId scene = SceneId::Title;
static int ambience = 0;

static Menu pauseMenu, optionsMenu;
static bool paused = false;
static bool quitRequested = false;

static void drawIcon(Gfx::Texture* icon, const char* label, float x, float y, float size, float scale = 1)
{
	// UI.Icon: icon with a black outline and the text to its right
	float s = size * scale;
	float ix = x + (size - s) / 2, iy = y + (size - s) / 2;
	for (int ox = -1; ox <= 1; ox++)
		for (int oy = -1; oy <= 1; oy++)
			if (ox || oy) Sprites::Image2D(icon, ix + ox, iy + oy, s, s, Color4(0, 0, 0, 1));
	Sprites::Image2D(icon, ix, iy, s, s, Color4());
	Sprites::Text2D(label, x + size * 0.7f, y + size / 2 - Sprites::LineHeight() / 2, Color4());
}

// ---------------------------------------------------------------- debug overlay
static bool showDebug = false;  // trigger + START toggles it
static char debugText[512] = "";

static void drawDebug()
{
	if (!showDebug) return;
	u32 b; int jx, jy, lt, rt; bool conn;
	Controls::RawState(b, jx, jy, lt, rt, conn);
	char line[112];
	snprintf(line, sizeof(line), "pad %s  buttons %04lx  stick %d,%d  triggers %d,%d  scene %d", conn ? "yes" : "no",
		b & 0xFFFF, jx, jy, lt, rt, (int)scene);
	Sprites::Rect2D(0, 0, 400, 84, Color4(0, 0, 0, 1) * 0.6f);
	Sprites::Text2D(debugText, 4, 2, Color4(), true, -1, 0.75f);
	Sprites::Text2D(line, 4, 71, Color4(1, 1, 0.5f, 1), true, -1, 0.75f);
}

static void drawHud()
{
	static Gfx::Texture* icon = Gfx::GetTexture("spr_icon_strawberry", false);
	static Gfx::Texture* stopwatch = Gfx::GetTexture("spr_icon_stopwatch", false);
	Sprites::Begin2D();
	const float k = 240.0f / 360.0f;
	float hudY = 8 * k;
	if (Save.speedrunTimer)
	{
		// UI.Timer: mm:ss:mmm (or hh:mm:ss:mmm)
		int ms = (int)(Save.record.time * 1000);
		int h = ms / 3600000, m = (ms / 60000) % 60, sec = (ms / 1000) % 60, mil = ms % 1000;
		char t[32];
		if (h > 0) snprintf(t, sizeof(t), "%02d:%02d:%02d:%03d", h, m, sec, mil);
		else snprintf(t, sizeof(t), "%02d:%02d:%03d", m, sec, mil);
		drawIcon(stopwatch, t, 4 * k, hudY, 30 * k);
		hudY += 30 * k + 4 * k;
	}
	if (strawbCounterEase > 0 || paused)
	{
		// UI.Strawberries at (4, 8) with IconSize 30, all scaled by 240/360
		float size = 30 * k;
		float wiggle = 1 + sinf(strawbCounterWiggle * TAU * 2) * strawbCounterWiggle * .3f;
		float x = 4 * k - 60 * k * (1 - Ease::CubeOut(paused ? 1 : strawbCounterEase));
		float y = hudY;
		float s = size * wiggle;
		float ix = x + (size - s) / 2, iy = y + (size - s) / 2;
		for (int ox = -1; ox <= 1; ox++)
			for (int oy = -1; oy <= 1; oy++)
				if (ox || oy) Sprites::Image2D(icon, ix + ox, iy + oy, s, s, Color4(0, 0, 0, 1));
		Sprites::Image2D(icon, ix, iy, s, s, Color4());
		char label[16];
		snprintf(label, sizeof(label), "x%02d", Actors::collectedCount);
		Sprites::Text2D(label, x + size * 0.7f, y + size / 2 - Sprites::LineHeight() / 2, Color4());
	}
	Cutscenes::RenderUI();
	if (paused)
	{
		Sprites::Rect2D(0, 0, 400, 240, Color4(0, 0, 0, 1) * 0.70f);
		pauseMenu.Render(200, 120);
	}
	drawTransition();
	drawDebug();
	Sprites::End2D();
}

// ---------------------------------------------------------------- player
static void spawnPlayer(int checkpoint, bool respawned, bool reveal = false, Cassette* resume = nullptr)
{
	const CheckpointInfo& c = checkpoints[checkpoint];
	delete playerModel;
	playerModel = new SkinnedModel(&playerData);
	player = Player();
	Actors::player = &player;
	Actors::currentCheckpoint = checkpoint;
	// Checkpoint.Added: the current checkpoint's flag is moved 8 towards -Y
	for (auto& fl : Actors::flags)
	{
		fl.position = checkpoints[fl.checkpoint].position;
		if (fl.checkpoint == checkpoint)
			fl.position.y -= 8;
	}
	// HandleActorCreation: Facing = AngleToVector(angle - 90°)
	player.Init(playerModel, c.position, Calc::AngleToVector(c.angle * DEG2RAD - PI / 2), respawned, reveal, resume);
}

// applies the saved game to the loaded map
static void applySave()
{
	for (auto& st : Actors::strawberries)
	{
		st.collected = Save.record.strawberries.count(st.sid) > 0;
		if (st.collected) st.locked = false;
		st.destroyed = false;
	}
	Actors::collectedCount = (int)Save.record.strawberries.size();
	for (auto& n : Cutscenes::npcs) n.CheckForDialog();
}

// unloads the current map and loads another ("1" or an extra level "1-N")
static bool loadMap(const std::string& name)
{
	unloadLevel();
	if (!loadLevel(name.c_str())) return false;
	Actors::mapName = name;
	Actors::submap = name != "1";
	loadSkyTextures();
	free(visible);
	visible = (u16*)malloc(sizeof(u16) * hdr.numChunks);
	Actors::LoadModels();
	Cutscenes::InitNpcs();
	applySave();
	Actors::AddedAll();
	logf_("map %s loaded, free RAM: %u KB\n", name.c_str(), (unsigned)(mallinfo().fordblks / 1024));
	return true;
}



// LevelInfo.Enter: enters the level with the saved record (or a cleared one if "Restart" was chosen)
static void enterWorld(bool restart)
{
	if (restart)
	{
		Save.EraseRecord();
		Save.Write();
	}
	if (Actors::mapName != "1") loadMap("1");
	applySave();
	Actors::ResetForRespawn();
	inEnding = false;
	int cp = Save.record.checkpoint < (int)checkpoints.size() ? Save.record.checkpoint : 0;
	spawnPlayer(cp, false);
	paused = false;
	Audio::PlayMusic(levelMusic);
	musicTime = 0;
	lastBeat = -1;
	ambience = 0;
	scene = SceneId::World;
}

// 1/60 s logic step (World.Update reduced to the player)

static void gameStep()
{
	Game::Elapsed += Game::Delta;
	if (!inEnding) Save.record.time += Game::Delta;   // World.Update: the timer stops in the ending area
	musicTime += Game::Delta;
	if (paused) return;
	if (player.Dead)
	{
		player.Update();
		player.LateUpdate();
		if (player.RequestRespawn && !inTransition())
			startTransition(WipeAngled, WipeAngled, 0, []
			{
				// Perform: the world reloads with the player respawning at the checkpoint
				Actors::ResetForRespawn();
				spawnPlayer(Actors::currentCheckpoint, true);
			});
		return;
	}
	// cutscene that freezes everything else (strawberry unlock)
	if (Cutscenes::FreezeGame())
	{
		Cutscenes::Update(Game::Delta);
		return;
	}
	if (Game::HitStun > 0)
	{
		Game::HitStun -= Game::Delta;
		return;
	}
	Actors::GeneralTimer += Game::Delta;
	Actors::UpdateSolids(Game::Delta);
	player.Update();
	Actors::Update(Game::Delta);
	Cutscenes::UpdateNpcs(Game::Delta);
	Cutscenes::Update(Game::Delta);
	player.LateUpdate();
	Cutscenes::LateUpdateNpcs();

	// music beats (FMOD signalled every beat): "Cassette Jam" runs at 100 bpm
	int beat = (int)(musicTime * 100.0 / 60.0);
	if (beat != lastBeat)
	{
		lastBeat = beat;
		Actors::beatCounter++;
		Actors::OnBeat(Actors::beatCounter);
	}

	// ending area: "at_baddy" switches the music to Inner Goth
	bool nowEnding = !Actors::submap && World::OverlapsVolume(VolumeKind::Ending, player.Position) != nullptr;
	if (nowEnding != inEnding)
	{
		inEnding = nowEnding;
		Audio::PlayMusic(inEnding ? "mus_lvl1_baddy" : levelMusic);
	}

	// map changes requested by the game logic (cassettes)
	if (player.PendingRequest != Player::Request::None && !inTransition())
	{
		Player::Request req = player.PendingRequest;
		std::string map = player.RequestMap;
		player.PendingRequest = Player::Request::None;
		Audio::Stop(ambience);   // EnterCassette: Game.Ambience.Stop()
		ambience = -1;
		if (req == Player::Request::EnterSubmap)
		{
			returnCheckpoint = Actors::currentCheckpoint;
			returnCamera = Game::Camera;
			startTransition(WipeSpotlight, WipeSpotlight, 0, [map]
			{
				Audio::StopMusic();
				Audio::StopAll();
				if (loadMap(map))
					spawnPlayer(0, false, true);
				else
				{
					// out of memory: back to the main level, leaving the cassette
					loadMap("1");
					Cassette* back = nullptr;
					for (auto& c : Actors::cassettes)
						if (c.map == map) back = &c;
					Game::Camera = returnCamera;
					spawnPlayer(returnCheckpoint, false, false, back);
				}
				Audio::PlayMusic(levelMusic);
				musicTime = 0;
				lastBeat = -1;
				ambience = 0;
			});
		}
		else if (req == Player::Request::LeaveSubmap)
		{
			startTransition(WipeSpotlight, WipeSpotlight, 0, []
			{
				std::string from = Actors::mapName;
				Audio::StopMusic();
				Audio::StopAll();
				loadMap("1");
				Cassette* back = nullptr;
				for (auto& c : Actors::cassettes)
					if (c.map == from) back = &c;
				Game::Camera = returnCamera;
				spawnPlayer(returnCheckpoint, false, false, back);
				Audio::PlayMusic(levelMusic);
				musicTime = 0;
				ambience = 0;
			});
		}
		else
		{
			Save.Write();
			startTransition(WipeSpotlight, WipeSlide, 0, []
			{
				Audio::StopAll();
				Overworld::Enter(true);
				scene = SceneId::Overworld;
			});
		}
	}
}

static void cycleMap()
{
	// switches maps: 1 -> 1-1 -> ... -> 1-10 -> 1 (for measuring)
	static const char* maps[] = { "1", "1-1", "1-2", "1-3", "1-4", "1-5", "1-6", "1-7", "1-8", "1-9", "1-10" };
	int cur = 0;
	for (int m = 0; m < 11; m++) if (Actors::mapName == maps[m]) cur = m;
	std::string next = maps[(cur + 1) % 11];
	startTransition(WipeAngled, WipeAngled, 0, [next]
	{
		Audio::StopMusic();
		Audio::StopAll();
		if (!loadMap(next)) loadMap("1");
		spawnPlayer(0, false);
		Audio::PlayMusic(levelMusic);
		musicTime = 0;
		lastBeat = -1;
		ambience = 0;
	});
}


// ---------------------------------------------------------------- main

int main(int, char**)
{
	logf_("Celeste 64 - Dreamcast port\n");
	Gfx::Init();

	Save.Load();
	Sprites::Init();
	if (!loadMap("1") || !playerData.Load("player"))
	{
		logf_("Could not load the level.\n");
		for (;;)
		{
			Gfx::BeginFrame(0x400000);
			Sprites::BeginFrame();
			Gfx::EndFrame();
		}
	}
	initSkybox();
	Actors::IsVisible = sphereVisible;
	Actors::OnStrawberryUnlock = [](Strawberry& s) { Cutscenes::StrawberryUnlock(s); };
	int startCheckpoint = Save.record.checkpoint < (int)checkpoints.size() ? Save.record.checkpoint : 0;
	spawnPlayer(startCheckpoint, false);

	// World(): pause menu
	optionsMenu.Title = "Options";
	optionsMenu.AddToggle("Z-Guide", [] { Save.zGuide = !Save.zGuide; }, [] { return Save.zGuide; });
	optionsMenu.AddToggle("Timer", [] { Save.speedrunTimer = !Save.speedrunTimer; }, [] { return Save.speedrunTimer; });
	// port-specific: locked 30 fps (smoother than jumping between 60 and 30)
	optionsMenu.AddToggle("30 FPS", [] { Save.fps30 = !Save.fps30; }, [] { return Save.fps30; });
	optionsMenu.AddMultiSelect("Inverted Camera", { "None", "X", "Y", "Both" },
		[] { return Save.invertCamera; }, [](int i) { Save.invertCamera = i; });
	optionsMenu.AddSpacer();
	optionsMenu.AddSlider("BGM", 0, 10, [] { return Save.musicVolume; },
		[](int i) { Save.musicVolume = i; Audio::SetMusicVolume(i / 10.0f); });
	optionsMenu.AddSlider("SFX", 0, 10, [] { return Save.sfxVolume; },
		[](int i) { Save.sfxVolume = i; Audio::SetSfxVolume(i / 10.0f); });
	pauseMenu.Title = "Paused";
	pauseMenu.AddOption("Resume", [] { paused = false; Audio::Play("ui_unpause"); });
	pauseMenu.AddOption("Retry", [] { paused = false; player.Kill(); });
	pauseMenu.AddSubmenu("Options", &optionsMenu);
	pauseMenu.AddOption("Save & Quit", []
	{
		// back to the map with the postcard already flipped (Overworld(true))
		Save.Write();
		startTransition(WipeAngled, WipeAngled, 0, []
		{
			paused = false;
			pauseMenu.CloseSubMenus();
			Audio::Stop(ambience);
			ambience = -1;
			Audio::StopAll();
			Overworld::Enter(true);
			scene = SceneId::Overworld;
		});
	});

	// map music and ambience (worldspawn: music "mus_lvl1", ambience "mountain")
	Audio::Init();
	Audio::SetMusicVolume(Save.musicVolume / 10.0f);
	Audio::SetSfxVolume(Save.sfxVolume / 10.0f);
	ambience = -1;   // -1 = no ambience; 0 = request it once its sample is decoded
	Title::Enter();

	u64 lastTick = NowMicros();
	double accumulator = 0;
	u32 fpsFrames = 0;
	u64 fpsTick = lastTick;
	float fps = 0, logicMs = 0;
	int stepsLast = 0;

	{
		// heap = arena in use; sbrk(0) up to the 16 MB RAM end (minus the stack) is still unclaimed
		const unsigned unclaimed = (unsigned)((0x8d000000u - 64 * 1024) - (uintptr_t)sbrk(0));
		logf_("heap arena %u KB (free in it %u KB), sbrk %p, unclaimed above heap %u KB\n",
			(unsigned)(mallinfo().arena / 1024), (unsigned)(mallinfo().fordblks / 1024), sbrk(0), unclaimed / 1024);
	}
	logf_("free RAM: %u KB, free VRAM: %u KB\n", (unsigned)(mallinfo().fordblks / 1024),
		(unsigned)(Gfx::LastStats().vramFree / 1024));

#ifdef BENCH
	// benchmark (make BENCH=1): straight into the level, then every checkpoint for BENCH_SECS;
	// after a settle second the frame stats are averaged and printed to the console
	constexpr float BENCH_SECS = 3.0f, BENCH_SETTLE = 1.0f;
	enterWorld(false);
	spawnPlayer(0, false);
	{
		// cost of the building blocks the renderer uses per draw command
		const u64 t0 = NowMicros();
		u64 sink = 0;
		for (int i = 0; i < 1000; i++) sink += NowMicros();
		const u64 t1 = NowMicros();
		pvr_poly_cxt_t cxt;
		pvr_poly_hdr_t hdr;
		for (int i = 0; i < 1000; i++)
		{
			pvr_poly_cxt_txr(&cxt, PVR_LIST_OP_POLY, PVR_TXRFMT_RGB565, 64, 64, nullptr, PVR_FILTER_NEAREST);
			pvr_poly_compile(&hdr, &cxt);
		}
		const u64 t2 = NowMicros();
		for (int i = 0; i < 1000; i++) Gfx::FrameAlloc(0);
		logf_("BENCH micro: NowMicros %.2f us, poly header %.2f us (sink %u)\n", (t1 - t0) / 1000.0f, (t2 - t1) / 1000.0f,
			(unsigned)(sink + hdr.cmd));
	}
	int benchCp = 0;
	u64 benchStart = NowMicros(), benchLast = benchStart;
	struct BenchAcc { u32 n; double frame, logic, submit, xf, wait, rnd, ta, xft[4]; double tris, vt[4], cmds, em[4], sent[4], sec[5], sk[3], skv[3]; } ba{}, total{};
#endif

	for (;;)
	{
		u64 now = NowMicros();
		double frameSecs = (now - lastTick) / 1e6;
		lastTick = now;

#ifdef AUTOPLAY
		{
			// test build: the normal game, driven by a script. A taps through the title and the map
			// into the level, then Madeline is put on a strawberry (collected through Actors::Pickups,
			// like when playing) and later on a second one; the audio thread logs its state meanwhile
			static u32 frame;
			static u64 worldSince;
			static int collected;
			frame++;
			Controls::AutoButtons = 0;
			if (scene != SceneId::World)
			{
				if (frame % 90 < 3) Controls::AutoButtons = CONT_A;
			}
			else
			{
				if (!worldSince) { worldSince = now; logf_("AUTOPLAY: in the level\n"); }
				const float t = (now - worldSince) / 1e6f;
				static bool wasGet;
				if (player.InStrawbGet() != wasGet)
				{
					wasGet = player.InStrawbGet();
					logf_("AUTOPLAY: %.1f s, strawberry get %s (collected %d)\n", t, wasGet ? "starts" : "ends", Actors::collectedCount);
				}
				if (collected == 0 && t > 7.8f && t < 7.9f) Controls::AutoButtons = CONT_X;   // dash into it
				if ((collected == 0 && t > 8) || (collected == 1 && t > 35))
				{
					for (auto& st : Actors::strawberries)
						if (!st.destroyed && !st.collected && !st.collecting && !st.locked)
						{
							logf_("AUTOPLAY: %.1f s, onto strawberry %d\n", t, (int)(&st - Actors::strawberries.data()));
							player.Position = st.position - Vec3::UnitZ() * 3;
							break;
						}
					collected++;
				}
			}
		}
#endif
		Controls::Sample();

		// trigger + START: debug overlay; START alone: opens / closes the pause menu (World.Update)
		bool startDown = Controls::StartPressed();
		if (startDown && Controls::Climb.Down())
		{
			showDebug = !showDebug;
			startDown = false;
		}
		bool canPause = scene == SceneId::World && !player.Dead && !player.InStrawbGet() && !inTransition() && !Cutscenes::Active();
		if (startDown)
		{
			if (!paused && canPause) { paused = true; pauseMenu.Index = 0; Audio::Play("ui_pause"); }
			else if (paused) { pauseMenu.CloseSubMenus(); paused = false; Audio::Play("ui_unpause"); }
		}
		if (quitRequested) break;

		// ---- title and map
		if (scene != SceneId::World)
		{
			float dt = (float)fmin(frameSecs, 0.1);
			if (!inTransition())
			{
				if (scene == SceneId::Title)
				{
					Title::Result r = Title::Update(dt);
					if (r == Title::ToOverworld)
						startTransition(WipeAngled, WipeAngled, 0, [] { Overworld::Enter(false); scene = SceneId::Overworld; });
					// Title::Exit: there is nothing to exit to on the console; stay on the title
				}
				else
				{
					Overworld::Result r = Overworld::Update(dt);
					if (r == Overworld::ToTitle)
						startTransition(WipeAngled, WipeAngled, 0, [] { Title::Enter(); scene = SceneId::Title; });
					else if (r == Overworld::EnterLevel)
						startTransition(WipeSlide, WipeSpotlight, 1.5f, [] { enterWorld(Overworld::RestartRequested()); });
				}
			}
			else if (scene == SceneId::Title) Title::Update(dt);
			else Overworld::Update(dt);
			transitionUpdate(dt);
			Controls::Step(dt);
			Audio::Update();

			Gfx::BeginFrame(scene == SceneId::Title ? 0x000000 : 0x0b090d);
			Sprites::BeginFrame();
			Hair::BeginFrame();
			if (scene == SceneId::Title) Title::Render();
			else Overworld::Render();
			Sprites::Begin2D();
			drawTransition();
			drawDebug();
			Sprites::End2D();
			Gfx::EndFrame();
			if (Save.fps30) vid_waitvbl();
			continue;
		}

		// ---- 1/60 s logic steps
		accumulator += frameSecs;
		if (accumulator > MAX_STEPS * Game::Delta) accumulator = MAX_STEPS * Game::Delta;
		int steps = (int)(accumulator / Game::Delta);
		accumulator -= steps * Game::Delta;

		u64 logicStart = NowMicros();
		World::statRayCasts = World::statWallChecks = World::statFacesTested = 0;
		if (paused)
		{
			pauseMenu.Update((float)frameSecs, Controls::MenuUp(), Controls::MenuDown(), Controls::MenuLeft(), Controls::MenuRight());
			if (paused && pauseMenu.IsInMainMenu() && Controls::Cancel.ConsumePress())
			{
				paused = false;
				Audio::Play("ui_unpause");
			}
			Controls::Step((float)frameSecs);
			steps = 0;
		}
		for (int i = 0; i < steps; i++)
		{
			gameStep();
			transitionUpdate(Game::Delta);
			updateHud(Game::Delta);
			Controls::Step(Game::Delta);
		}
		stepsLast = steps;
		logicMs = (NowMicros() - logicStart) / 1000.0f;

		// ---- camera
		ViewPose pose = { Game::Camera.Position, Game::Camera.LookAt, FOV_Y * Game::Camera.FOVMultiplier };

		// ---- audio: the listener is the camera (World.Update: Audio.SetListener(Camera))
		BENCH_MARK(-1);
		Audio::SetListener(pose.eye, (pose.target - pose.eye).Normalized());
		Audio::Update();
		if (ambience == 0) ambience = Audio::Play("amb_mountain");

		// ---- frustum culling (also used by the actors)
		statTris = statCalls = 0;
		BENCH_MARK(0);   // audio
		cullChunks(pose);
		BENCH_MARK(1);   // culling

		Gfx::BeginFrame(CLEAR_COLOR);
		Sprites::BeginFrame();
		Hair::BeginFrame();

		// ---- this frame's 3D sprites
		{
			Vec3 fwd = (pose.target - pose.eye).Normalized();
			Vec3 right = Cross(fwd, Vec3::UnitZ()).Normalized();
			Vec3 camLeft = -right, camUp = Cross(right, fwd);
			static Gfx::Texture* circle = Gfx::GetTexture("spr_circle", false);
			// Madeline's point shadow (ICastPointShadow)
			if (player.PointShadowAlpha > 0 && !player.InStrawbGet())
				AddShadowSprite(player.Position + Vec3::UnitZ(), player.PointShadowAlpha);
			// fall guide (Save.ZGuide): a gray circle every 5 units down to the ground
			if (Save.zGuide && !player.OnGround() && !player.Dead && player.PointShadowAlpha > 0)
			{
				float distance = 1000.0f;
				RayHit hit;
				if (World::SolidRayCast(player.Position, -Vec3::UnitZ(), distance, hit))
					distance = hit.distance;
				const Color4 gray = Color4(128 / 255.0f, 128 / 255.0f, 128 / 255.0f, 1) * 0.50f;
				for (int i = 3; i < distance; i += 5)
					Sprites::Billboard(circle, player.Position - Vec3::UnitZ() * (float)i, 0.5f, gray, camLeft, camUp);
			}
			Actors::CollectSprites(pose.eye, camLeft, camUp);
			Cutscenes::CollectSprites(camLeft, camUp);
			Actors::CollectSnow(pose.eye, fwd, camLeft, camUp);
			if (player.InBubble())
			{
				static Gfx::Texture* bubble = Gfx::GetTexture("spr_bubble", false);
				Sprites::Billboard(bubble, player.Position + Vec3::UnitZ() * 8, 10, Color4(), camLeft, camUp, true);
			}

			// orbs on death / respawn (Player.CollectSprites with drawOrbs)
			if (player.DrawOrbs() && player.OrbsEase() > 0)
			{
				float ease = player.OrbsEase();
				Color4 col = ((int)floorf(ease * 10) % 2 == 0) ? Color4::FromRGB(player.HairColor()) : Color4();
				float s = ease < 0.5f ? 0.5f + ease : Ease::CubeOut(1 - (ease - 0.5f) * 2);
				for (int i = 0; i < 8; i++)
				{
					float rot = (i / 8.0f + ease * 0.25f) * TAU;
					float rad = Ease::CubeOut(ease) * 16;
					Vec3 pos = player.WaistPosition() + camLeft * (cosf(rot) * rad) + camUp * (sinf(rot) * rad);
					float size = 3 * s;
					Sprites::Billboard(circle, pos, size + 0.5f, Color4(0, 0, 0, 1), camLeft, camUp, true);
					Sprites::Billboard(circle, pos, size, col, camLeft, camUp, true);
				}
			}
		}

		// ---- drawing
		BENCH_MARK(2);   // 3D sprites
		renderWorld(pose);
		BENCH_MARK(3);   // recording the world
		drawHud();
		BENCH_MARK(4);   // HUD
		Gfx::EndFrame();
		if (Save.fps30) vid_waitvbl();

#ifdef BENCH
		{
			u64 t = NowMicros();
			const Gfx::Stats& st = Gfx::LastStats();
			if ((t - benchStart) / 1e6f >= BENCH_SETTLE)
			{
				ba.n++;
				ba.frame += (t - benchLast) / 1000.0; ba.logic += logicMs; ba.submit += st.submitMs; ba.xf += st.xfMs;
				ba.wait += st.waitMs; ba.rnd += st.rndMs; ba.ta += st.taMs; ba.tris += st.tris;
				ba.cmds += st.cmds;
				for (int k = 0; k < 5; k++) ba.sec[k] += benchSec[k];
				for (int k = 0; k < 3; k++) { ba.sk[k] += st.skMs[k]; ba.skv[k] += st.skV[k]; }
				for (int k = 0; k < 4; k++) { ba.xft[k] += st.xfType[k]; ba.vt[k] += st.vType[k]; ba.em[k] += st.emType[k]; ba.sent[k] += st.sent[k]; }
			}
			benchLast = t;
			if ((t - benchStart) / 1e6f >= BENCH_SECS)
			{
				auto print = [](const char* label, const BenchAcc& a)
				{
					double n = a.n ? a.n : 1;
					logf_("BENCH %s: fps %.1f frame %.2f logic %.2f submit %.2f xf %.2f (L %.2f S %.2f W %.2f P %.2f) wait %.2f rnd %.2f ta %.2f tris %.0f\n",
						label, 1000.0 / (a.frame / n), a.frame / n, a.logic / n, a.submit / n, a.xf / n, a.xft[0] / n, a.xft[1] / n,
						a.xft[2] / n, a.xft[3] / n, a.wait / n, a.rnd / n, a.ta / n, a.tris / n);
					logf_("      verts L %.0f S %.0f W %.0f P %.0f  cmds %.0f\n", a.vt[0] / n, a.vt[1] / n, a.vt[2] / n, a.vt[3] / n, a.cmds / n);
					logf_("      emit L %.2f S %.2f W %.2f P %.2f  sent L %.0f S %.0f W %.0f P %.0f\n", a.em[0] / n, a.em[1] / n, a.em[2] / n,
						a.em[3] / n, a.sent[0] / n, a.sent[1] / n, a.sent[2] / n, a.sent[3] / n);
					logf_("      audio %.2f cull %.2f sprites %.2f world %.2f hud %.2f\n", a.sec[0] / n, a.sec[1] / n, a.sec[2] / n,
						a.sec[3] / n, a.sec[4] / n);
					logf_("      skin runs %.2f ms / %.0f v, blended %.2f / %.0f, recolor %.2f / %.0f\n", a.sk[0] / n, a.skv[0] / n,
						a.sk[1] / n, a.skv[1] / n, a.sk[2] / n, a.skv[2] / n);
				};
				char label[16];
				snprintf(label, sizeof(label), "cp%d", benchCp);
				print(label, ba);
				{
					static u64 lastBusy[3];
					u64* b = Audio::BusyMicros();
					const double secs = BENCH_SECS;
					logf_("      audio thread: requests %.2f%% music %.2f%% long %.2f%% of the time\n",
						(b[0] - lastBusy[0]) / (secs * 1e4), (b[1] - lastBusy[1]) / (secs * 1e4), (b[2] - lastBusy[2]) / (secs * 1e4));
					for (int k = 0; k < 3; k++) lastBusy[k] = b[k];
				}
				total.n += ba.n; total.frame += ba.frame; total.logic += ba.logic; total.submit += ba.submit; total.xf += ba.xf;
				total.wait += ba.wait; total.rnd += ba.rnd; total.ta += ba.ta; total.tris += ba.tris; total.cmds += ba.cmds;
				for (int k = 0; k < 5; k++) total.sec[k] += ba.sec[k];
				for (int k = 0; k < 3; k++) { total.sk[k] += ba.sk[k]; total.skv[k] += ba.skv[k]; }
				for (int k = 0; k < 4; k++) { total.xft[k] += ba.xft[k]; total.vt[k] += ba.vt[k]; total.em[k] += ba.em[k]; total.sent[k] += ba.sent[k]; }
				ba = BenchAcc{};
				if (++benchCp >= (int)checkpoints.size())
				{
					print("TOTAL", total);
					logf_("BENCH done\n");
					total = BenchAcc{};
					benchCp = 0;
				}
				Actors::ResetForRespawn();
				spawnPlayer(benchCp, false);
				benchStart = benchLast = NowMicros();
			}
		}
#endif

		// ---- debug overlay
		fpsFrames++;
		if (now - fpsTick >= 500000)
		{
			fps = fpsFrames * 1e6f / (now - fpsTick);
			fpsFrames = 0;
			fpsTick = now;
			const Gfx::Stats& st = Gfx::LastStats();
			snprintf(debugText, sizeof(debugText),
				"FPS %.1f  steps %d  logic %.1f  submit %.1f (xf %.1f)  wait %.1f ms\n%lu tris (%lu sent, %lu clipped)  %lu draws\n"
				"PVR render %.1f  TA %.1f ms  VRAM %u KB  RAM %u KB\nMap %s  checkpoint %d  chunks %lu",
				fps, stepsLast, logicMs, st.submitMs, st.xfMs, st.waitMs, statTris, st.tris, st.clipped, st.cmds,
				st.rndMs, st.taMs, (unsigned)(st.vramFree / 1024), (unsigned)(mallinfo().fordblks / 1024),
				Actors::mapName.c_str(), Actors::currentCheckpoint, visibleCount);
			size_t n = strlen(debugText);
			snprintf(debugText + n, sizeof(debugText) - n, "\nxf L %.1f S %.1f W %.1f P %.1f  verts L %lu S %lu W %lu P %lu",
				st.xfType[0], st.xfType[1], st.xfType[2], st.xfType[3],
				(unsigned long)st.vType[0], (unsigned long)st.vType[1], (unsigned long)st.vType[2], (unsigned long)st.vType[3]);
		}
	}

	Audio::Exit();
	return 0;
}

#include "model.h"
#include "gfx.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <algorithm>

void logf_(const char* fmt, ...);

// calls f(index) for every index word of a part's triangle strips [n, n indices]...
template <typename F> static void forEachIndex(u16* words, u32 count, F f)
{
	u16* p = words;
	u16* end = words + count;
	while (p < end)
	{
		const u32 n = *p++;
		for (u32 k = 0; k < n && p < end; k++) f(*p++);
	}
}

static Mat4 rows34(const float* f)
{
	Mat4 m = Mat4::Identity();
	for (int r = 0; r < 3; r++)
		for (int c = 0; c < 4; c++)
			m.m[r][c] = f[r * 4 + c];
	return m;
}

bool ModelData::Load(const char* name)
{
	char path[96];
	snprintf(path, sizeof(path), DATA_ROOT "models/%s.mdl", name);
	FILE* f = fopen(path, "rb");
	if (!f) { logf_("missing %s\n", path); return false; }

	struct { char magic[4]; u32 version, nVerts, nIdx, nParts, nJoints, nAnims, nMats; } h;
	fread(&h, sizeof(h), 1, f);
	if (memcmp(h.magic, "C64M", 4) != 0 || h.version != 2 || h.nJoints > MaxJoints)
	{
		logf_("%s: invalid format\n", path);
		fclose(f);
		return false;
	}
	numVerts = h.nVerts;
	numIdx = h.nIdx;

	float r[12];
	fread(r, sizeof(r), 1, f);
	root = rows34(r);

	materials.resize(h.nMats);
	for (auto& m : materials)
	{
		fread(m.name, 32, 1, f);
		fread(m.tex, 32, 1, f);
		m.texture = m.tex[0] ? Gfx::GetTexture(m.tex) : nullptr;
	}
	parts.resize(h.nParts);
	fread(parts.data(), sizeof(Part), h.nParts, f);

	joints.resize(h.nJoints);
	invBind.resize(h.nJoints);
	for (u32 i = 0; i < h.nJoints; i++)
	{
		Joint& j = joints[i];
		fread(&j.parent, 4, 1, f);
		fread(j.invBind, 4, 12, f);
		fread(j.rest, 4, 10, f);
		fread(j.name, 16, 1, f);
		invBind[i] = rows34(j.invBind);
	}

	anims.resize(h.nAnims);
	u32 totalFloats = 0;
	for (auto& a : anims)
	{
		fread(a.name, 32, 1, f);
		fread(&a.frames, 4, 1, f);
		fread(&a.duration, 4, 1, f);
		fread(&a.offset, 4, 1, f);
		u32 end = a.offset + a.frames * h.nJoints * 10;
		if (end > totalFloats) totalFloats = end;
	}
	animData.resize(totalFloats);
	fread(animData.data(), 4, totalFloats, f);

	static_assert(sizeof(Gfx::SkinVertex) == 32, ".mdl vertex");
	verts = (Gfx::SkinVertex*)malloc(sizeof(Gfx::SkinVertex) * numVerts);
	fread(verts, sizeof(Gfx::SkinVertex), numVerts, f);
	indices = (u16*)malloc(sizeof(u16) * numIdx);
	fread(indices, sizeof(u16), numIdx, f);
	fclose(f);
	// the 3DS stores v flipped (origin at the bottom); the PVR has its origin at the top
	// joints come as index * 3 (the 3DS shader's uniform row); the renderer wants the plain index
	for (u32 i = 0; i < numVerts; i++)
	{
		verts[i].uv[1] = 1.0f - verts[i].uv[1];
		for (int k = 0; k < 4; k++)
			verts[i].joint[k] /= 3;
	}

	// each part is transformed on its own: its vertex range, with indices relative to it
	drawParts.resize(parts.size());
	for (size_t p = 0; p < parts.size(); p++)
	{
		const Part& part = parts[p];
		u32 lo = 0xFFFF, hi = 0;
		forEachIndex(indices + part.istart, part.icount, [&](u16& i)
		{
			if (i < lo) lo = i;
			if (i > hi) hi = i;
		});
		if (!part.icount) lo = hi = 0;
		forEachIndex(indices + part.istart, part.icount, [lo](u16& i) { i -= (u16)lo; });
		drawParts[p] = { verts + lo, part.icount ? hi - lo + 1 : 0, indices + part.istart, part.icount };
	}
	groupByJoint();

	u32 single = 0, runs = 0, blended = 0, groups = 0;
	for (auto& dp : drawParts)
	{
		runs += dp.numRuns;
		groups += dp.numGroups;
		for (u32 r = 0; r < dp.numRuns; r++) single += dp.runs[2 * r + 1];
		for (u32 g = 0; g < dp.numGroups; g++) blended += dp.groups[6 * g + 5];
	}
	logf_("model %s: %lu vertices, %lu joints, %lu animations; %lu one-bone in %lu runs, %lu blended in %lu groups\n",
		name, numVerts, (u32)joints.size(), (u32)anims.size(), single, runs, blended, groups);
	return true;
}

// Sorts each part's vertices for the renderer (gfx.cpp, transformSkin):
//  - one-bone vertices first, grouped by joint: runs of [joint, count]. The renderer loads
//    camera * joint once per run and needs a single ftrv per vertex
//  - then the blended ones, grouped by their set of bones: [nb, j0, j1, j2, j3, count] per group, with
//    each vertex's joint/weight slots sorted to match. The renderer does one pass per bone of the
//    group (one ftrv per vertex and pass) and accumulates the weighted results
//  - last, anything else (a bone index out of range): the generic per-vertex path
// Parts whose vertex ranges overlap are left alone (sorting one would break the other).
void ModelData::groupByJoint()
{
	const size_t np = drawParts.size();
	for (size_t a = 0; a < np; a++)
		for (size_t b = a + 1; b < np; b++)
		{
			const auto& A = drawParts[a];
			const auto& B = drawParts[b];
			if (A.vcount && B.vcount && A.verts < B.verts + B.vcount && B.verts < A.verts + A.vcount)
				return;
		}
	const int nj = (int)joints.size();
	for (auto& dp : drawParts)
	{
		const u32 n = dp.vcount;
		if (!n) continue;
		Gfx::SkinVertex* V = const_cast<Gfx::SkinVertex*>(dp.verts);

		// normalize the blended vertices' slots (bones in ascending order, unused slots last) and
		// collect the distinct bone sets as packed keys: nb << 20 | j0 << 15 | j1 << 10 | j2 << 5 | j3
		std::vector<u32> sets;
		auto setKey = [nj](Gfx::SkinVertex& v) -> s32
		{
			if (v.weight[0] == 255) return v.joint[0] < nj ? -1 : -2;   // one bone (-2: invalid)
			u8 jj[4], ww[4];
			int nb = 0;
			for (int k = 0; k < 4; k++)
				if (v.weight[k])
				{
					if (v.joint[k] >= nj) return -2;
					int at = nb++;
					while (at > 0 && jj[at - 1] > v.joint[k]) { jj[at] = jj[at - 1]; ww[at] = ww[at - 1]; at--; }
					jj[at] = v.joint[k];
					ww[at] = v.weight[k];
				}
			if (!nb) return -2;
			for (int k = 0; k < 4; k++)
			{
				v.joint[k] = k < nb ? jj[k] : 0;
				v.weight[k] = k < nb ? ww[k] : 0;
			}
			u32 key = (u32)nb << 20;
			for (int k = 0; k < nb; k++) key |= (u32)jj[k] << (15 - 5 * k);
			return (s32)key;
		};
		std::vector<s32> keyOf(n);
		for (u32 i = 0; i < n; i++)
		{
			keyOf[i] = setKey(V[i]);
			if (keyOf[i] >= 0 && std::find(sets.begin(), sets.end(), (u32)keyOf[i]) == sets.end())
				sets.push_back((u32)keyOf[i]);
		}
		std::sort(sets.begin(), sets.end());
		// buckets: joints (one bone), bone sets (blended), the rest
		const u32 numSets = (u32)sets.size(), numBuckets = nj + numSets + 1;
		auto bucket = [&](u32 i) -> u32
		{
			const s32 k = keyOf[i];
			if (k == -1) return V[i].joint[0];
			if (k == -2) return numBuckets - 1;
			return nj + (u32)(std::lower_bound(sets.begin(), sets.end(), (u32)k) - sets.begin());
		};
		std::vector<u32> count(numBuckets, 0), start(numBuckets);
		std::vector<u32> bucketOf(n);
		for (u32 i = 0; i < n; i++) count[bucketOf[i] = bucket(i)]++;
		u32 numRuns = 0, numGroups = 0, at = 0;
		for (u32 k = 0; k < numBuckets; k++)
		{
			start[k] = at;
			at += count[k];
			if (count[k] && k < (u32)nj) numRuns++;
			if (count[k] && k >= (u32)nj && k < numBuckets - 1) numGroups++;
		}
		u16* newIndex = (u16*)malloc(sizeof(u16) * n);
		u8* done = (u8*)calloc(n, 1);
		u16* runs = numRuns ? (u16*)malloc(sizeof(u16) * 2 * numRuns) : nullptr;
		u16* groups = numGroups ? (u16*)malloc(sizeof(u16) * 6 * numGroups) : nullptr;
		if (!newIndex || !done || (numRuns && !runs) || (numGroups && !groups))
		{
			free(newIndex); free(done); free(runs); free(groups);
			continue;
		}
		for (u32 i = 0; i < n; i++) newIndex[i] = (u16)start[bucketOf[i]]++;
		// apply the permutation in place, cycle by cycle
		for (u32 i = 0; i < n; i++)
		{
			if (done[i]) continue;
			Gfx::SkinVertex cur = V[i];
			u32 j = i;
			for (;;)
			{
				u32 t = newIndex[j];
				Gfx::SkinVertex next = V[t];
				V[t] = cur;
				done[t] = 1;
				if (t == i) break;
				cur = next;
				j = t;
			}
		}
		forEachIndex(const_cast<u16*>(dp.indices), dp.icount, [newIndex](u16& i) { i = newIndex[i]; });
		u32 r = 0, g = 0;
		for (u32 k = 0; k < (u32)nj; k++)
			if (count[k]) { runs[2 * r] = (u16)k; runs[2 * r + 1] = (u16)count[k]; r++; }
		for (u32 s = 0; s < numSets; s++)
		{
			const u32 c = count[nj + s];
			if (!c) continue;
			const u32 key = sets[s];
			u16* G = groups + 6 * g++;
			G[0] = (u16)(key >> 20);
			for (int k = 0; k < 4; k++) G[1 + k] = (u16)((key >> (15 - 5 * k)) & 31);
			G[5] = (u16)c;
		}
		dp.runs = runs;
		dp.numRuns = numRuns;
		dp.groups = groups;
		dp.numGroups = numGroups;
		free(newIndex);
		free(done);
	}
}

int ModelData::JointIndex(const char* name) const
{
	for (size_t i = 0; i < joints.size(); i++)
		if (strcmp(joints[i].name, name) == 0)
			return (int)i;
	return -1;
}

// ---------------------------------------------------------------- SkinnedModel

SkinnedModel::SkinnedModel(const ModelData* data) : Data(data)
{
	MaterialColors.assign(data->materials.size(), 0xFFFFFF);
	MaterialEffects.assign(data->materials.size(), 1.0f);
	for (int i = 0; i < MaxJoints; i++)
		global[i] = skin[i] = Mat4::Identity();
	PackSkin();
}

int SkinnedModel::IndexOf(const char* name) const
{
	for (size_t i = 0; i < Data->anims.size(); i++)
		if (strcasecmp(Data->anims[i].name, name) == 0)
			return (int)i;
	return -1;
}

void SkinnedModel::SetBlendDuration(const char* from, const char* to, float duration, bool twoWay)
{
	int a = IndexOf(from), b = IndexOf(to);
	if (a < 0 || b < 0) return;
	blendDurations.push_back({ { a, b }, duration });
	if (twoWay)
		blendDurations.push_back({ { b, a }, duration });
}

void SkinnedModel::SetLooping(const char* name, bool looping)
{
	int i = IndexOf(name);
	if (i >= 0) loops.push_back({ i, looping });
}

float SkinnedModel::BlendDurationFor(int a, int b) const
{
	for (auto it = blendDurations.rbegin(); it != blendDurations.rend(); ++it)
		if (it->first.first == a && it->first.second == b)
			return it->second;
	return 0.01f;
}

bool SkinnedModel::LoopsFor(int index) const
{
	for (auto it = loops.rbegin(); it != loops.rend(); ++it)
		if (it->first == index)
			return it->second;
	return true;
}

SkinnedModel::Playing SkinnedModel::Request(int index)
{
	Playing it = { index, 0, 0, 0, 0, true };
	for (size_t i = 0; i < playing.size(); i++)
		if (playing[i].index == index)
		{
			it = playing[i];
			playing.erase(playing.begin() + i);
			break;
		}
	it.duration = Data->anims[index].duration;
	it.loops = LoopsFor(index);
	return it;
}

void SkinnedModel::Play(const char* name, bool restart)
{
	int i = IndexOf(name);
	if (i >= 0) Play(i, restart);
}

void SkinnedModel::Play(int index, bool restart)
{
	Playing it = Request(index);
	if (playing.empty())
		it.blend = 1;
	if (restart || it.blend <= 0)
		it.time = 0;
	int last = playing.empty() ? -1 : playing.back().index;
	it.blendDuration = BlendDurationFor(index, last);
	playing.push_back(it);
}

void SkinnedModel::Play(const char* nameA, const char* nameB, float blendAmount)
{
	int a = IndexOf(nameA), b = IndexOf(nameB);
	if (a < 0 || b < 0) return;
	Playing pa = Request(a), pb = Request(b);
	pa.blendDuration = pb.blendDuration = 0;
	pa.blend = 1.0f - blendAmount;
	pb.blend = blendAmount;
	playing.clear();
	playing.push_back(pa);
	playing.push_back(pb);
}

void SkinnedModel::Update(float delta)
{
	float blendDuration = playing.empty() ? 0 : playing.back().blendDuration;
	for (size_t i = 0; i < playing.size(); i++)
	{
		Playing& it = playing[i];
		it.time += Rate * delta;
		if (it.time >= it.duration)
			it.time = it.loops ? it.time - it.duration : it.duration;
		if (blendDuration > 0)
			it.blend = Calc::Approach(it.blend, i == playing.size() - 1 ? 1.0f : 0.0f, delta / blendDuration);
	}

	// blended (local) pose of each bone
	const int nj = (int)Data->joints.size();
	float pose[MaxJoints][10];
	SamplePose(pose);

	for (int j = 0; j < nj; j++)
	{
		const float* p = pose[j];
		Quat q = { p[3], p[4], p[5], p[6] };
		Mat4 local = Mat4::FromTRS(Vec3(p[0], p[1], p[2]), q, Vec3(p[7], p[8], p[9]));
		int parent = Data->joints[j].parent;
		global[j] = (parent >= 0 ? global[parent] : Data->root) * local;
		skin[j] = global[j] * Data->invBind[j];
	}
	PackSkin();
}

void SkinnedModel::PackSkin()
{
	const int nj = (int)Data->joints.size();
	for (int j = 0; j < nj; j++)
		for (int r = 0; r < 3; r++)
			for (int c = 0; c < 4; c++)
				skinRows[j * 12 + r * 4 + c] = skin[j].m[r][c];
}

// blending of the active animations: linear position/scale, nlerp rotation
void SkinnedModel::SamplePose(float out[][10]) const
{
	const int nj = (int)Data->joints.size();
	float total = 0;
	for (int j = 0; j < nj; j++)
		for (int k = 0; k < 10; k++)
			out[j][k] = 0;

	for (const Playing& it : playing)
	{
		if (it.blend <= 0) continue;
		const ModelData::Anim& a = Data->anims[it.index];
		float t = it.duration > 0 ? fmodf(it.time, it.duration) : 0;
		if (it.time >= it.duration && !it.loops) t = it.duration;
		float fpos = t * 30.0f;
		u32 f0 = (u32)fpos;
		if (f0 >= a.frames - 1) f0 = a.frames - 1;
		u32 f1 = f0 + 1 < a.frames ? f0 + 1 : f0;
		float fr = fpos - f0;
		if (fr > 1) fr = 1;
		const float* d0 = &Data->animData[a.offset + f0 * nj * 10];
		const float* d1 = &Data->animData[a.offset + f1 * nj * 10];

		for (int j = 0; j < nj; j++)
		{
			const float* p0 = d0 + j * 10;
			const float* p1 = d1 + j * 10;
			float* o = out[j];
			// rotation: align the sign with the accumulated value
			float dq = p0[3] * p1[3] + p0[4] * p1[4] + p0[5] * p1[5] + p0[6] * p1[6];
			float s1 = dq < 0 ? -1.0f : 1.0f;
			float q[4];
			for (int k = 0; k < 4; k++) q[k] = p0[3 + k] + (p1[3 + k] * s1 - p0[3 + k]) * fr;
			float acc = o[3] * q[0] + o[4] * q[1] + o[5] * q[2] + o[6] * q[3];
			float sa = acc < 0 ? -1.0f : 1.0f;
			for (int k = 0; k < 3; k++) o[k] += (p0[k] + (p1[k] - p0[k]) * fr) * it.blend;
			for (int k = 0; k < 4; k++) o[3 + k] += q[k] * sa * it.blend;
			for (int k = 7; k < 10; k++) o[k] += (p0[k] + (p1[k] - p0[k]) * fr) * it.blend;
		}
		total += it.blend;
	}

	for (int j = 0; j < nj; j++)
	{
		float* o = out[j];
		if (total <= 0)
		{
			memcpy(o, Data->joints[j].rest, sizeof(float) * 10);
			continue;
		}
		for (int k = 0; k < 3; k++) o[k] /= total;
		for (int k = 7; k < 10; k++) o[k] /= total;
		float l = sqrtf(o[3] * o[3] + o[4] * o[4] + o[5] * o[5] + o[6] * o[6]);
		if (l > 0) for (int k = 3; k < 7; k++) o[k] /= l;
		else { o[3] = o[4] = o[5] = 0; o[6] = 1; }
	}
}

void SkinnedModel::CopyPose(const SkinnedModel& other)
{
	for (int i = 0; i < MaxJoints; i++)
	{
		global[i] = other.global[i];
		skin[i] = other.skin[i];
	}
	memcpy(skinRows, other.skinRows, sizeof(skinRows));
}

void SkinnedModel::DrawTinted(const Mat4& world, u32 abgr, Gfx::Texture* white) const
{
	const int nj = (int)Data->joints.size();
	for (const auto& part : Data->drawParts)
		Gfx::DrawSkinned(white, part, skinRows, nj, world, abgr, 0);
}

void SkinnedModel::Draw(const Mat4& world) const
{
	const int nj = (int)Data->joints.size();
	for (size_t p = 0; p < Data->parts.size(); p++)
	{
		const auto& part = Data->parts[p];
		const auto& mat = Data->materials[part.material];
		if (!mat.texture) continue;
		Gfx::DrawSkinned(mat.texture, Data->drawParts[p], skinRows, nj, world,
			Gfx::ColorABGR(MaterialColors[part.material]), MaterialEffects[part.material]);
	}
}

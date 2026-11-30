// World collision: solids with polygonal faces (Solid.cs) and the World.cs queries.
#pragma once
#include "platform.h"
#include <stdio.h>
#include <vector>
#include "math3d.h"

struct CollisionFace
{
	Vec3 normal;
	float d;            // System.Numerics.Plane: dot(normal, p) + d = 0
	u32 vstart, vcount;
};

struct CollisionSolid
{
	Vec3 min, max;          // local bounds (add offset for world space)
	u32 fstart, fcount;     // faces with local vertices
	int actor = -1;         // -1 static level geometry; otherwise, index of the dynamic solid (Block)
	bool collidable = true;
	bool transparent = false;
	Vec3 offset;            // actor position (0 for level geometry)
};

struct RayHit
{
	Vec3 point, normal;
	float distance = 0;
	int solid = -1;
	int intersections = 0;
};

struct WallHit
{
	Vec3 pushout, normal, point;
	int solid = -1;
};

enum class VolumeKind : u32 { Death = 0, Spike = 1, FixedCamera = 2, Pushout = 3, Ending = 4 };

struct Volume
{
	VolumeKind kind;
	Vec3 min, max;
	int attach = -1;     // dynamic solid it is attached to (Attacher)
	Vec3 extra;          // spikes: direction; fixed camera: point; pushout: (radius, height, 0) with min = max = position
	Vec3 Center() const { return (min + max) * 0.5f; }
	bool Contains(Vec3 p, Vec3 shift = Vec3()) const
	{
		p -= shift;
		return p.x >= min.x && p.x <= max.x && p.y >= min.y && p.y <= max.y && p.z >= min.z && p.z <= max.z;
	}
};

namespace World
{
	constexpr float DeathPlane = -100;

	extern std::vector<CollisionSolid> solids;
	extern std::vector<Vec3> verts;
	extern std::vector<CollisionFace> faces;
	extern std::vector<Volume> volumes;
	// per dynamic solid: index of its CollisionSolid, offset from its start, and whether it is still alive
	extern std::vector<int> actorSolid;
	extern std::vector<Vec3> actorDisplacement;
	extern std::vector<bool> actorAlive;
	Vec3 VolumeShift(const Volume& v);

	// reads the collision section of the .lvl (the file is already positioned there)
	bool LoadCollision(FILE* f);

	bool SolidRayCast(Vec3 point, Vec3 direction, float distance, RayHit& hit,
		bool ignoreBackfaces = true, bool ignoreTransparent = false);

	// up to 8 results, like StackList8<WallHit>
	int SolidWallCheck(Vec3 point, float radius, WallHit out[8]);
	bool SolidWallCheckNearest(Vec3 point, float radius, WallHit& hit);
	bool SolidWallCheckClosestToNormal(Vec3 point, float radius, Vec3 normal, WallHit& hit);

	// first volume of the given type that contains the point (or nullptr)
	const Volume* OverlapsVolume(VolumeKind kind, Vec3 point, bool (*predicate)(const Volume&, void*) = nullptr, void* user = nullptr);

	// stats for measuring query cost
	extern u32 statRayCasts, statWallChecks, statFacesTested;
}

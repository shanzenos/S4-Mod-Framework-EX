#include <math.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <map>
#include <queue>
#include <tuple>
#include <unordered_map>
#include "NavMesh.h"
#include "Sight.h"

// Tunables in game units; NAV_* overridable for NavTest variants
#ifndef NAV_CELL_SIZE
#define NAV_CELL_SIZE 150.0f
#endif
// Floor samples per cell when the cell center misses (1 = center only, 5 = center plus quarter-cell offsets)
#ifndef NAV_OFFS
#define NAV_OFFS 5
#endif
// Climb jumps must have a clear arc
#ifndef NAV_ARC
#define NAV_ARC 1
#endif
// Jump targets kept per direction sector
#ifndef NAV_SLOTS
#define NAV_SLOTS 2
#endif
#ifndef NAV_WALL_RADIUS
#define NAV_WALL_RADIUS 60.0f
#endif
static const float CELL_SIZE      = NAV_CELL_SIZE;   // node spacing
static const float WALKABLE_NY    = 0.62f;    // steepest walkable slope (about 52 degrees, stair ramps)
static const float HEAD_MIN       = 30.0f;    // headroom needed above a node
static const float HEAD_MAX       = 250.0f;
static const float WALL_RADIUS    = NAV_WALL_RADIUS;    // clearance to walls around a node
static const float KNEE_HEIGHT    = 50.0f;    // walls from this height up stop a walk, lower ones are stepped over
static const float MAX_SLOPE      = 1.3f;     // rise over run of a walk edge
static const float FLOOR_TOLERANCE = 75.0f;   // how far the floor may stray from a walk edge's line
static const float JUMP_UP        = 300.0f;   // highest ledge a jump reaches
static const float JUMP_REACH     = 700.0f;   // longest horizontal jump or drop off a ledge
static const float DROP_REACH     = 1600.0f;  // longest horizontal jump off a high ledge
static const float DROP_GRAVITY   = 5000.0f;
static const float DROP_LIFT      = 2160.0f;  // upward speed of a jump
static const float DROP_SPEED     = 720.0f;   // run speed kept in the air, with some to spare
static const float FALL_MIN_DROP  = 120.0f;   // drops deeper than this count as falls
static const float BREAK_COST     = 1200.0f;  // extra cost of breaking through a destructible object
static const float WALL_HUG_COST  = 0.3f;     // extra share of a step's cost onto a node with no open ground on any side
static const int   MAX_GRID       = 256;

namespace {

struct CTri
{
    Tri t;
    float nx, ny, nz;   // normal, y is the winding based up direction
    bool walkable;
    int src;            // index in the triangles the soup was made from
};

float Dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 Sub(const Vec3& a, const Vec3& b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
Vec3 Cross(const Vec3& a, const Vec3& b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }

bool InsideXZ(const Tri& t, float x, float z)
{
    const float eps = 0.5f;
    float d1 = (x - t.b.x) * (t.a.z - t.b.z) - (t.a.x - t.b.x) * (z - t.b.z);
    float d2 = (x - t.c.x) * (t.b.z - t.c.z) - (t.b.x - t.c.x) * (z - t.c.z);
    float d3 = (x - t.a.x) * (t.c.z - t.a.z) - (t.c.x - t.a.x) * (z - t.a.z);
    bool neg = d1 < -eps || d2 < -eps || d3 < -eps;
    bool pos = d1 > eps || d2 > eps || d3 > eps;
    return !(neg && pos);
}

// Triangle soup with a 2D grid over x and z; a solid soup has no walkable floors, every triangle blocks
class Collision
{
public:
    explicit Collision(const std::vector<Tri>& tris, bool solid = false)
    {
        float lo[2] = { 1e30f, 1e30f }, hi[2] = { -1e30f, -1e30f };
        for (size_t k = 0; k < tris.size(); k++)
        {
            const Tri& t = tris[k];
            Vec3 n = Cross(Sub(t.b, t.a), Sub(t.c, t.a));
            float len = sqrtf(Dot(n, n));
            if (len < 1e-3f) continue;
            CTri c = { t, n.x, n.y, n.z, !solid && n.y / len > WALKABLE_NY, (int)k };
            tris_.push_back(c);
            const Vec3* v[3] = { &t.a, &t.b, &t.c };
            for (const Vec3* p : v)
            {
                lo[0] = std::min(lo[0], p->x); hi[0] = std::max(hi[0], p->x);
                lo[1] = std::min(lo[1], p->z); hi[1] = std::max(hi[1], p->z);
            }
            if (c.walkable)
                for (const Vec3* p : v)
                {
                    floorLo_[0] = std::min(floorLo_[0], p->x); floorHi_[0] = std::max(floorHi_[0], p->x);
                    floorLo_[1] = std::min(floorLo_[1], p->z); floorHi_[1] = std::max(floorHi_[1], p->z);
                }
        }
        if (tris_.empty()) return;
        minX_ = lo[0]; minZ_ = lo[1];
        cell_ = std::max(256.0f, std::max(hi[0] - lo[0], hi[1] - lo[1]) / MAX_GRID);
        w_ = (int)((hi[0] - lo[0]) / cell_) + 1;
        h_ = (int)((hi[1] - lo[1]) / cell_) + 1;
        cells_.resize((size_t)w_ * h_);
        for (size_t i = 0; i < tris_.size(); i++)
        {
            const Tri& t = tris_[i].t;
            int x0 = CellX(std::min(t.a.x, std::min(t.b.x, t.c.x))), x1 = CellX(std::max(t.a.x, std::max(t.b.x, t.c.x)));
            int z0 = CellZ(std::min(t.a.z, std::min(t.b.z, t.c.z))), z1 = CellZ(std::max(t.a.z, std::max(t.b.z, t.c.z)));
            for (int z = z0; z <= z1; z++)
                for (int x = x0; x <= x1; x++) cells_[(size_t)z * w_ + x].push_back((int)i);
        }
        seen_.assign(tris_.size(), 0);
    }

    bool Empty() const { return cells_.empty(); }
    bool HasFloors() const { return floorLo_[0] <= floorHi_[0]; }
    float FloorMinX() const { return floorLo_[0]; }
    float FloorMinZ() const { return floorLo_[1]; }
    float FloorMaxX() const { return floorHi_[0]; }
    float FloorMaxZ() const { return floorHi_[1]; }

    // Heights of every walkable surface at x,z, lowest first; surfaces closer than 50 count as one, the top one is stood on
    void Floors(float x, float z, std::vector<float>& out) const
    {
        out.clear();
        for (int i : Cell(x, z))
        {
            const CTri& c = tris_[i];
            if (c.walkable && InsideXZ(c.t, x, z)) out.push_back(PlaneY(c, x, z));
        }
        std::sort(out.begin(), out.end());
        size_t keep = 0;
        for (size_t i = 0; i < out.size(); i++)
        {
            // Surfaces closer than standing headroom are one floor, the top one is stood on
            if (keep > 0 && out[i] - out[keep - 1] <= HEAD_MIN) out[keep - 1] = out[i];
            else out[keep++] = out[i];
        }
        out.resize(keep);
    }

    bool HasFloorNear(float x, float z, float y, float tolerance) const
    {
        return FloorNear(x, z, y, tolerance) >= 0;
    }

    // Index into the constructor's triangles of a walkable surface at x,z within tolerance of y, -1 for none
    int FloorNear(float x, float z, float y, float tolerance) const
    {
        for (int i : Cell(x, z))
        {
            const CTri& c = tris_[i];
            if (c.walkable && InsideXZ(c.t, x, z) && fabsf(PlaneY(c, x, z) - y) <= tolerance) return c.src;
        }
        return -1;
    }

    // Any surface (floor or ceiling) lying between yLo and yHi above x,z
    bool HasSurfaceBetween(float x, float z, float yLo, float yHi) const
    {
        for (int i : Cell(x, z))
        {
            const CTri& c = tris_[i];
            if (fabsf(c.ny) < 1e-3f * sqrtf(c.nx * c.nx + c.ny * c.ny + c.nz * c.nz)) continue;
            if (!InsideXZ(c.t, x, z)) continue;
            float y = PlaneY(c, x, z);
            if (y > yLo && y < yHi) return true;
        }
        return false;
    }

    // True when the segment a-b crosses a wall or ceiling (walkable floors never block)
    bool Blocked(const Vec3& a, const Vec3& b) const
    {
        if (cells_.empty()) return false;
        if (++seenId_ == 0) { std::fill(seen_.begin(), seen_.end(), 0); seenId_ = 1; }
        int x0 = CellX(std::min(a.x, b.x)), x1 = CellX(std::max(a.x, b.x));
        int z0 = CellZ(std::min(a.z, b.z)), z1 = CellZ(std::max(a.z, b.z));
        for (int z = z0; z <= z1; z++)
            for (int x = x0; x <= x1; x++)
                for (int i : cells_[(size_t)z * w_ + x])
                {
                    if (seen_[i] == seenId_) continue;
                    seen_[i] = seenId_;
                    if (!tris_[i].walkable && SegmentHits(tris_[i].t, a, b)) return true;
                }
        return false;
    }

private:
    int CellX(float x) const { return std::max(0, std::min(w_ - 1, (int)floorf((x - minX_) / cell_))); }
    int CellZ(float z) const { return std::max(0, std::min(h_ - 1, (int)floorf((z - minZ_) / cell_))); }
    const std::vector<int>& Cell(float x, float z) const
    {
        static const std::vector<int> none;
        return cells_.empty() ? none : cells_[(size_t)CellZ(z) * w_ + CellX(x)];
    }

    static float PlaneY(const CTri& c, float x, float z)
    {
        return c.t.a.y - (c.nx * (x - c.t.a.x) + c.nz * (z - c.t.a.z)) / c.ny;
    }

    static bool SegmentHits(const Tri& t, const Vec3& a, const Vec3& b)
    {
        Vec3 dir = Sub(b, a), e1 = Sub(t.b, t.a), e2 = Sub(t.c, t.a);
        Vec3 p = Cross(dir, e2);
        float det = Dot(e1, p);
        if (fabsf(det) < 1e-6f) return false;
        float inv = 1.0f / det;
        Vec3 tv = Sub(a, t.a);
        float u = Dot(tv, p) * inv;
        if (u < 0 || u > 1) return false;
        Vec3 q = Cross(tv, e1);
        float v = Dot(dir, q) * inv;
        if (v < 0 || u + v > 1) return false;
        float s = Dot(e2, q) * inv;
        return s >= 0 && s <= 1;
    }

    std::vector<CTri> tris_;
    std::vector<std::vector<int>> cells_;
    mutable std::vector<unsigned> seen_;
    mutable unsigned seenId_ = 0;
    float minX_ = 0, minZ_ = 0, cell_ = 256;
    int w_ = 0, h_ = 0;
    float floorLo_[2] = { 1e30f, 1e30f }, floorHi_[2] = { -1e30f, -1e30f };
};

float Distance(const Vec3& a, const Vec3& b) { Vec3 d = Sub(a, b); return sqrtf(Dot(d, d)); }
float HorizontalDistance(const Vec3& a, const Vec3& b) { return sqrtf((a.x - b.x) * (a.x - b.x) + (a.z - b.z) * (a.z - b.z)); }

bool NodeIsClear(const Collision& col, const Vec3& p)
{
    if (col.HasSurfaceBetween(p.x, p.z, p.y + HEAD_MIN, p.y + HEAD_MAX)) return false;
    const float dx[4] = { WALL_RADIUS, -WALL_RADIUS, 0, 0 };
    const float dz[4] = { 0, 0, WALL_RADIUS, -WALL_RADIUS };
    for (int i = 0; i < 4; i++)
        if (col.Blocked({ p.x, p.y + 100, p.z }, { p.x + dx[i], p.y + 100, p.z + dz[i] })) return false;
    return true;
}

bool Crossed(const Collision& col, const Vec3& a, const Vec3& b);

// Walking from a to b: gentle slope, floor all the way, no wall from knee to head height
bool CanWalk(const Collision& col, const Vec3& a, const Vec3& b)
{
    float run = HorizontalDistance(a, b);
    if (fabsf(b.y - a.y) > MAX_SLOPE * run) return false;
    for (int i = 1; i <= 3; i++)
    {
        float t = i * 0.25f;
        if (!col.HasFloorNear(a.x + (b.x - a.x) * t, a.z + (b.z - a.z) * t, a.y + (b.y - a.y) * t, FLOOR_TOLERANCE)) return false;
    }
    return !Crossed(col, a, b);
}

// Any wall between a and b from knee to head height, along the middle and both shoulders
bool Crossed(const Collision& col, const Vec3& a, const Vec3& b)
{
    const float heights[3] = { KNEE_HEIGHT, 80.0f, 220.0f };
    for (float h : heights)
        if (col.Blocked({ a.x, a.y + h, a.z }, { b.x, b.y + h, b.z })) return true;
    float run = HorizontalDistance(a, b);
    if (run < 1.0f) return false;
    float sx = -(b.z - a.z) / run * WALL_RADIUS * 0.6f, sz = (b.x - a.x) / run * WALL_RADIUS * 0.6f;
    for (int side = -1; side <= 1; side += 2)
        if (col.Blocked({ a.x + sx * side, a.y + 80, a.z + sz * side }, { b.x + sx * side, b.y + 80, b.z + sz * side })) return true;
    return false;
}

bool IsWalkable(const Tri& t)
{
    Vec3 n = Cross(Sub(t.b, t.a), Sub(t.c, t.a));
    float len = sqrtf(Dot(n, n));
    return len >= 1e-3f && n.y / len > WALKABLE_NY;
}

// Jumping or dropping between neighbouring nodes over the side of an object: clear above the lower node and at the top
bool HopClear(const Collision& col, const Collision& bcol, const Vec3& a, const Vec3& b)
{
    float top = std::max(a.y, b.y) + 200.0f;
    Vec3 ha = { a.x, top, a.z }, hb = { b.x, top, b.z };
    if (col.Blocked(ha, hb) || bcol.Blocked(ha, hb)) return false;
    const Vec3& low = a.y < b.y ? a : b;
    return !col.HasSurfaceBetween(low.x, low.z, low.y + HEAD_MIN, top) && !bcol.HasSurfaceBetween(low.x, low.z, low.y + HEAD_MIN, top);
}

// Jumping from a to b: feet and head stay clear of walls and floors along a hop arc, so it neither runs into steps
// on the way nor passes under a ramp or the bottom edge of a raised wall
bool JumpBodyClear(const Collision& col, const Collision& bcol, const Vec3& a, const Vec3& b)
{
    const int steps = 8;
    const float arc = 130.0f, feet = 20.0f, waist = 90.0f, head = 170.0f;
    Vec3 prev = a;
    for (int k = 1; k <= steps; k++)
    {
        float t = (float)k / steps;
        Vec3 cur = { a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t + 4.0f * arc * t * (1.0f - t), a.z + (b.z - a.z) * t };
        for (float h : { feet, head })
        {
            Vec3 p = { prev.x, prev.y + h, prev.z }, q = { cur.x, cur.y + h, cur.z };
            if (col.Blocked(p, q) || bcol.Blocked(p, q)) return false;
        }
        // Passing beneath a ramp or floor; a low rail top the feet hop over is fine
        if (col.HasSurfaceBetween(cur.x, cur.z, cur.y + waist, cur.y + head) ||
            bcol.HasSurfaceBetween(cur.x, cur.z, cur.y + waist, cur.y + head)) return false;
        prev = cur;
    }
    return true;
}

float EdgeCost(const Vec3& a, const Vec3& b, NavEdgeType type)
{
    float d = Distance(a, b);
    if (type == NAV_JUMP) return d * 1.5f + 300.0f;
    if (type == NAV_FALL) return d * 1.2f + 100.0f;
    if (type == NAV_BREAK) return d + BREAK_COST;
    return d;
}

// How far out a running jump off a ledge carries before falling the given depth
static float JumpOffRun(float depth)
{
    float rise = DROP_LIFT * DROP_LIFT / (2.0f * DROP_GRAVITY);
    float t = DROP_LIFT / DROP_GRAVITY + sqrtf(2.0f * (depth + rise) / DROP_GRAVITY);
    return std::min(DROP_SPEED * t, DROP_REACH);
}

struct FileHeader { char magic[4]; uint32_t version; uint64_t stamp; uint32_t nodes, edges; };
// Bump when builder constants change the graph; file names only carry the scene stamp
#ifndef NAV_FILE_VERSION
#define NAV_FILE_VERSION 21
#endif
const uint32_t FILE_VERSION = NAV_FILE_VERSION;

// Crate and barrel tops are often smaller than the node spacing; each top without a node gets one at its middle
void AddTopNodes(const std::vector<Tri>& tops, const Collision& col, const Collision& bcol, std::vector<Vec3>& nodes,
                 std::vector<std::vector<int>>& grid, int w, int h)
{
    // Triangles sharing a corner form one top
    std::vector<int> parent(tops.size());
    for (size_t i = 0; i < tops.size(); i++) parent[i] = (int)i;
    auto root = [&](int i) { while (parent[i] != i) i = parent[i] = parent[parent[i]]; return i; };
    std::map<std::tuple<int, int, int>, int> corners;
    for (size_t i = 0; i < tops.size(); i++)
    {
        const Vec3* v[3] = { &tops[i].a, &tops[i].b, &tops[i].c };
        for (const Vec3* p : v)
        {
            auto key = std::make_tuple((int)floorf(p->x + 0.5f), (int)floorf(p->y + 0.5f), (int)floorf(p->z + 0.5f));
            auto it = corners.find(key);
            if (it == corners.end()) corners[key] = (int)i;
            else parent[root((int)i)] = root(it->second);
        }
    }

    struct Patch { float area = 0, x = 0, z = 0, lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f }; int big = -1; float bigArea = 0; };
    std::map<int, Patch> patches;
    for (size_t i = 0; i < tops.size(); i++)
    {
        const Tri& t = tops[i];
        Vec3 n = Cross(Sub(t.b, t.a), Sub(t.c, t.a));
        float area = fabsf(n.y) * 0.5f;
        Patch& pt = patches[root((int)i)];
        pt.area += area;
        pt.x += (t.a.x + t.b.x + t.c.x) / 3.0f * area;
        pt.z += (t.a.z + t.b.z + t.c.z) / 3.0f * area;
        if (area > pt.bigArea) { pt.bigArea = area; pt.big = (int)i; }
        const Vec3* v[3] = { &t.a, &t.b, &t.c };
        for (const Vec3* p : v)
        {
            pt.lo[0] = std::min(pt.lo[0], p->x); pt.hi[0] = std::max(pt.hi[0], p->x);
            pt.lo[1] = std::min(pt.lo[1], p->y); pt.hi[1] = std::max(pt.hi[1], p->y);
            pt.lo[2] = std::min(pt.lo[2], p->z); pt.hi[2] = std::max(pt.hi[2], p->z);
        }
    }

    std::vector<float> floors;
    for (auto& kv : patches)
    {
        Patch& pt = kv.second;
        if (pt.area < 1500.0f) continue;
        int i0 = std::max(0, (int)((pt.lo[0] - col.FloorMinX()) / CELL_SIZE)), i1 = std::min(w - 1, (int)((pt.hi[0] - col.FloorMinX()) / CELL_SIZE));
        int j0 = std::max(0, (int)((pt.lo[2] - col.FloorMinZ()) / CELL_SIZE)), j1 = std::min(h - 1, (int)((pt.hi[2] - col.FloorMinZ()) / CELL_SIZE));
        bool covered = false;
        for (int j = j0; j <= j1 && !covered; j++)
            for (int i = i0; i <= i1 && !covered; i++)
                for (int n : grid[(size_t)j * w + i])
                {
                    const Vec3& p = nodes[n];
                    if (p.x >= pt.lo[0] && p.x <= pt.hi[0] && p.z >= pt.lo[2] && p.z <= pt.hi[2] &&
                        p.y >= pt.lo[1] - 10.0f && p.y <= pt.hi[1] + 10.0f) { covered = true; break; }
                }
        if (covered) continue;

        float x = pt.x / pt.area, z = pt.z / pt.area;
        const Tri& bt = tops[pt.big];
        float mid = (pt.lo[1] + pt.hi[1]) * 0.5f, half = (pt.hi[1] - pt.lo[1]) * 0.5f + 10.0f;
        // An odd shaped top may not cover its own middle, the middle of its largest piece then
        for (int tries = 0; tries < 2; tries++)
        {
            col.Floors(x, z, floors);
            float y = 1e30f;
            for (float f : floors) if (fabsf(f - mid) <= half) y = f;
            Vec3 p = { x, y, z };
            // Room to stand on the top, not boxed in by the rest of the object
            if (y < 1e29f && NodeIsClear(col, p) && NodeIsClear(bcol, p))
            {
                int i = std::max(0, std::min(w - 1, (int)((x - col.FloorMinX()) / CELL_SIZE)));
                int j = std::max(0, std::min(h - 1, (int)((z - col.FloorMinZ()) / CELL_SIZE)));
                grid[(size_t)j * w + i].push_back((int)nodes.size());
                nodes.push_back(p);
                break;
            }
            x = (bt.a.x + bt.b.x + bt.c.x) / 3.0f;
            z = (bt.a.z + bt.b.z + bt.c.z) / 3.0f;
        }
    }
}

} // namespace

bool NavMesh::Build(const std::vector<Tri>& tris, const std::vector<Tri>& blasts, const std::vector<int>* blastMesh)
{
    nodes_.clear(); first_.clear(); edges_.clear(); blast_.clear(); broken_.clear();
    // The tops of destructible objects, such as bridges, crates and barrels, are floor while they stand
    std::vector<Tri> floorTris(tris), blastTops;
    std::vector<int> topMesh;
    for (size_t k = 0; k < blasts.size(); k++)
        if (IsWalkable(blasts[k]))
        {
            blastTops.push_back(blasts[k]);
            topMesh.push_back(blastMesh && k < blastMesh->size() ? (*blastMesh)[k] : -1);
        }
    floorTris.insert(floorTris.end(), blastTops.begin(), blastTops.end());
    Collision col(floorTris);
    if (!col.HasFloors()) return false;
    Collision bcol(blasts, true);
    Collision btop(blastTops);

    int w = (int)((col.FloorMaxX() - col.FloorMinX()) / CELL_SIZE) + 1;
    int h = (int)((col.FloorMaxZ() - col.FloorMinZ()) / CELL_SIZE) + 1;
    if (w > 1024 || h > 1024) return false;
    std::vector<std::vector<int>> grid((size_t)w * h);

    std::vector<float> floors;
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
        {
            float x = col.FloorMinX() + (i + 0.5f) * CELL_SIZE;
            float z = col.FloorMinZ() + (j + 0.5f) * CELL_SIZE;
            col.Floors(x, z, floors);
            // Ledges/stairs/doors can miss cell centres: try ±0.25 cell before dropping
            static const float OFF[5][2] = { { 0, 0 }, { 0.25f, 0 }, { -0.25f, 0 }, { 0, 0.25f }, { 0, -0.25f } };
            bool center = !floors.empty();
            for (int o = 0; o < (center ? 1 : NAV_OFFS); o++)
            {
                float sx = x + OFF[o][0] * CELL_SIZE, sz = z + OFF[o][1] * CELL_SIZE;
                if (o) col.Floors(sx, sz, floors);
                for (float y : floors)
                {
                    Vec3 p = { sx, y, sz };
                    if (!NodeIsClear(col, p)) continue;
                    int gi = std::max(0, std::min(w - 1, (int)((sx - col.FloorMinX()) / CELL_SIZE)));
                    int gj = std::max(0, std::min(h - 1, (int)((sz - col.FloorMinZ()) / CELL_SIZE)));
                    grid[(size_t)gj * w + gi].push_back((int)nodes_.size());
                    nodes_.push_back(p);
                }
            }
        }
    AddTopNodes(blastTops, col, bcol, nodes_, grid, w, h);

    std::vector<std::vector<NavEdge>> adj(nodes_.size());
    // Nodes standing on a destructible object, and nodes a destructible object stands on or next to;
    // for nodes on top of one only something overhead counts
    std::vector<uint8_t> onBlast(nodes_.size(), 0), inBlast(nodes_.size(), 0);
    blast_.assign(nodes_.size(), -1);
    if (!bcol.Empty())
        for (size_t n = 0; n < nodes_.size(); n++)
        {
            const Vec3& p = nodes_[n];
            int top = btop.FloorNear(p.x, p.z, p.y, 10.0f);
            onBlast[n] = top >= 0;
            if (top >= 0) blast_[n] = topMesh[top];
            inBlast[n] = onBlast[n] ? bcol.HasSurfaceBetween(p.x, p.z, p.y + HEAD_MIN, p.y + HEAD_MAX) : !NodeIsClear(bcol, p);
        }
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            for (int a : grid[(size_t)j * w + i])
                for (int dj = -1; dj <= 1; dj++)
                    for (int di = -1; di <= 1; di++)
                    {
                        int ni = i + di, nj = j + dj;
                        if (ni < 0 || nj < 0 || ni >= w || nj >= h) continue;
                        for (int b : grid[(size_t)nj * w + ni])
                        {
                            if (b == a) continue;
                            const Vec3& pa = nodes_[a];
                            const Vec3& pb = nodes_[b];
                            float dy = pb.y - pa.y;
                            bool hop = (onBlast[a] || onBlast[b]) && (dy < 0 || !inBlast[b]) && fabsf(dy) > KNEE_HEIGHT &&
                                       dy <= JUMP_UP && HopClear(col, bcol, pa, pb);
                            NavEdgeType type;
                            if (CanWalk(col, pa, pb))
                            {
                                bool blast = inBlast[b] || Crossed(bcol, pa, pb);
                                // Getting up on an object is a jump, getting off one is a step or drop
                                if (blast && hop) type = dy > 0 ? NAV_JUMP : (dy < -FALL_MIN_DROP ? NAV_FALL : NAV_WALK);
                                else if (blast && onBlast[a] && !onBlast[b] && dy <= 0 && HopClear(col, bcol, pa, pb)) type = NAV_WALK;
                                else type = blast ? NAV_BREAK : NAV_WALK;
                            }
                            else if (hop) type = dy > 0 ? NAV_JUMP : NAV_FALL;
                            else continue;
                            adj[a].push_back({ b, EdgeCost(pa, pb, type), type, {} });
                        }
                    }

    // Jump arc must clear floors/ceilings (same gravity/lift as drop reach)
    auto JumpArcClear = [&](const Collision& c, const Collision& bc, const Vec3& a, const Vec3& b)
    {
        float run = HorizontalDistance(a, b);
        if (run < 1.0f) return true;
        float tEnd = run / DROP_SPEED;
        if (tEnd > 1.5f) tEnd = 1.5f;
        float t = tEnd * 0.5f;
        float x = (a.x + b.x) * 0.5f, z = (a.z + b.z) * 0.5f;
        float y = a.y + DROP_LIFT * t - 0.5f * DROP_GRAVITY * t * t;
        if (y < a.y + KNEE_HEIGHT) y = a.y + KNEE_HEIGHT;
        // Only surfaces at the arc count; lower floors are flown over
        if (c.HasSurfaceBetween(x, z, y - 15.0f, y + 15.0f)) return false;
        if (bc.HasSurfaceBetween(x, z, y - 15.0f, y + 15.0f)) return false;
        return true;
    };

    // Jumps and drops start from nodes missing a walk neighbour, one target per compass sector.
    // Deep drops reach farther out, with a running jump off the edge.
    int reach = (int)(DROP_REACH / CELL_SIZE) + 1;
    std::vector<float> rise;
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            for (int a : grid[(size_t)j * w + i])
            {
                if (adj[a].size() >= 8) continue;
                const Vec3& pa = nodes_[a];
                // Two jump targets per sector: one per direction misses floors/corridors
                int best[8][2];
                float bestScore[8][2];
                for (int s = 0; s < 8; s++) { best[s][0] = best[s][1] = -1; bestScore[s][0] = bestScore[s][1] = 1e30f; }
                for (int nj = std::max(0, j - reach); nj <= std::min(h - 1, j + reach); nj++)
                    for (int ni = std::max(0, i - reach); ni <= std::min(w - 1, i + reach); ni++)
                        for (int b : grid[(size_t)nj * w + ni])
                        {
                            const Vec3& pb = nodes_[b];
                            float run = HorizontalDistance(pa, pb), dy = pb.y - pa.y;
                            bool drop = dy < -FALL_MIN_DROP;
                            float longest = drop ? std::max(JUMP_REACH, JumpOffRun(-dy)) : JUMP_REACH;
                            if (run < CELL_SIZE * (drop ? 0.9f : 1.4f) || run > longest || dy > JUMP_UP) continue;
                            bool linked = false;
                            for (const NavEdge& e : adj[a]) if (e.to == b) linked = true;
                            if (linked) continue;
                            int sector = ((int)floorf(atan2f(pb.z - pa.z, pb.x - pa.x) / 0.7853982f + 8.5f)) & 7;
                            float score = run + fabsf(dy) * 0.5f;
                            if (score >= bestScore[sector][1] || inBlast[b]) continue;
                            if (drop)
                            {
                                // Out over the edge at the upper level, then straight down with nothing in between
                                Vec3 ha = { pa.x, pa.y + 200, pa.z }, hb = { pb.x, pa.y + 200, pb.z };
                                if (col.Blocked(ha, hb) || bcol.Blocked(ha, hb)) continue;
                                // Both shoulders clear too, so the way off doesn't graze a wall corner
                                float sx = -(pb.z - pa.z) / run * WALL_RADIUS * 0.6f, sz = (pb.x - pa.x) / run * WALL_RADIUS * 0.6f;
                                bool grazes = false;
                                for (int side = -1; side <= 1 && !grazes; side += 2)
                                {
                                    Vec3 sa = { pa.x + sx * side, pa.y + 200, pa.z + sz * side };
                                    Vec3 sb = { pb.x + sx * side, pa.y + 200, pb.z + sz * side };
                                    grazes = col.Blocked(sa, sb) || bcol.Blocked(sa, sb);
                                }
                                if (grazes) continue;
                                if (col.HasSurfaceBetween(pb.x, pb.z, pb.y + HEAD_MIN, pa.y + 200) ||
                                    bcol.HasSurfaceBetween(pb.x, pb.z, pb.y + HEAD_MIN, pa.y + 200)) continue;
                                // No floor rises across the way out, such as a ramp over the landing the bot would walk up instead
                                bool rises = false;
                                int steps = (int)(run / (CELL_SIZE * 0.5f));
                                for (int k = 1; k <= steps && !rises; k++)
                                {
                                    float t = k * CELL_SIZE * 0.5f / run;
                                    col.Floors(pa.x + (pb.x - pa.x) * t, pa.z + (pb.z - pa.z) * t, rise);
                                    for (float y : rise)
                                        if (y > pa.y + KNEE_HEIGHT && y <= pa.y + HEAD_MAX) rises = true;
                                }
                                if (rises) continue;
                            }
                            else
                            {
                                if (col.Blocked({ pa.x, pa.y + 200, pa.z }, { pb.x, pb.y + 200, pb.z })) continue;
                                if (bcol.Blocked({ pa.x, pa.y + 200, pa.z }, { pb.x, pb.y + 200, pb.z })) continue;
                                // Climbs: arc must not cross a floor or ceiling
                                if (NAV_ARC && dy > 200.0f && !JumpArcClear(col, bcol, pa, pb)) continue;
                                // Nothing overhead at take-off or landing, such as a ramp the jump would pass under
                                float top = std::max(pa.y, pb.y) + JUMP_UP;
                                bool under = col.HasSurfaceBetween(pa.x, pa.z, pa.y + HEAD_MIN, top) ||
                                             bcol.HasSurfaceBetween(pa.x, pa.z, pa.y + HEAD_MIN, top) ||
                                             col.HasSurfaceBetween(pb.x, pb.z, pb.y + HEAD_MIN, top) ||
                                             bcol.HasSurfaceBetween(pb.x, pb.z, pb.y + HEAD_MIN, top);
                                if (under) continue;
                                if (!JumpBodyClear(col, bcol, pa, pb)) continue;
                            }
                            if (score < bestScore[sector][0])
                            {
                                best[sector][1] = best[sector][0];
                                bestScore[sector][1] = bestScore[sector][0];
                                best[sector][0] = b;
                                bestScore[sector][0] = score;
                            }
                            else
                            {
                                best[sector][1] = b;
                                bestScore[sector][1] = score;
                            }
                        }
                for (int s = 0; s < 8; s++)
                    for (int k = 0; k < NAV_SLOTS; k++)
                    {
                        if (best[s][k] < 0) continue;
                        // A low wall along the edge is jumped over on the way down, and so is a gap too wide to step off into
                        const Vec3& pb = nodes_[best[s][k]];
                        bool drop = pb.y - pa.y < -FALL_MIN_DROP;
                        bool lip = drop && (col.Blocked({ pa.x, pa.y + KNEE_HEIGHT, pa.z }, { pb.x, pa.y + KNEE_HEIGHT, pb.z }) ||
                                            bcol.Blocked({ pa.x, pa.y + KNEE_HEIGHT, pa.z }, { pb.x, pa.y + KNEE_HEIGHT, pb.z }));
                        NavEdgeType type = drop && !lip && HorizontalDistance(pa, pb) <= JUMP_REACH ? NAV_FALL : NAV_JUMP;
                        adj[a].push_back({ best[s][k], EdgeCost(pa, pb, type), type, {} });
                    }
            }

    // Walking along a wall or through the edge of a doorway costs a little more than out in the open,
    // so ways keep off walls and door frames where they can
    std::vector<uint8_t> around(adj.size(), 0);
    for (size_t a = 0; a < adj.size(); a++)
    {
        int walks = 0;
        for (const NavEdge& e : adj[a])
            if (e.type == NAV_WALK || e.type == NAV_BREAK) walks++;
        around[a] = (uint8_t)std::min(walks, 8);
    }
    for (auto& list : adj)
        for (NavEdge& e : list)
            if (e.type == NAV_WALK) e.cost *= 1.0f + WALL_HUG_COST * (8 - around[e.to]) / 8.0f;

    first_.push_back(0);
    for (const auto& list : adj)
    {
        edges_.insert(edges_.end(), list.begin(), list.end());
        first_.push_back((uint32_t)edges_.size());
    }
    return !nodes_.empty();
}

bool NavMesh::Save(const char* path, uint64_t stamp) const
{
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    FileHeader hd = { { 'S', '4', 'N', 'V' }, FILE_VERSION, stamp, (uint32_t)nodes_.size(), (uint32_t)edges_.size() };
    bool ok = fwrite(&hd, sizeof(hd), 1, f) == 1 &&
              fwrite(nodes_.data(), sizeof(Vec3), nodes_.size(), f) == nodes_.size() &&
              fwrite(first_.data(), 4, first_.size(), f) == first_.size() &&
              fwrite(edges_.data(), sizeof(NavEdge), edges_.size(), f) == edges_.size() &&
              fwrite(blast_.data(), 4, blast_.size(), f) == blast_.size();
    fclose(f);
    return ok;
}

bool NavMesh::Load(const char* path, uint64_t stamp)
{
    nodes_.clear(); first_.clear(); edges_.clear(); blast_.clear(); broken_.clear();
    pads_.clear(); padOf_.clear(); kills_.clear();
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    FileHeader hd;
    bool ok = fread(&hd, sizeof(hd), 1, f) == 1 && memcmp(hd.magic, "S4NV", 4) == 0 &&
              hd.version == FILE_VERSION && hd.stamp == stamp && hd.nodes > 0 && hd.nodes < 4000000 && hd.edges < 40000000;
    if (ok)
    {
        nodes_.resize(hd.nodes);
        first_.resize(hd.nodes + 1);
        edges_.resize(hd.edges);
        blast_.resize(hd.nodes);
        ok = fread(nodes_.data(), sizeof(Vec3), hd.nodes, f) == hd.nodes &&
             fread(first_.data(), 4, hd.nodes + 1, f) == hd.nodes + 1 &&
             fread(edges_.data(), sizeof(NavEdge), hd.edges, f) == hd.edges && first_.back() == hd.edges &&
             fread(blast_.data(), 4, hd.nodes, f) == hd.nodes;
    }
    fclose(f);
    // Reject truncated/corrupt caches (every edge must point at a valid node)
    if (ok)
    {
        ok = first_[0] == 0;
        for (uint32_t i = 0; ok && i < hd.nodes; i++) ok = first_[i] <= first_[i + 1];
        for (uint32_t i = 0; ok && i < hd.edges; i++) ok = edges_[i].to >= 0 && edges_[i].to < (int32_t)hd.nodes;
    }
    if (!ok) { nodes_.clear(); first_.clear(); edges_.clear(); blast_.clear(); }
    return ok;
}

// Distance to a node, heights count more and a node above stepping height more again
static float NodeScore(float dx, float dz, float dy)
{
    return dx * dx + dz * dz + (dy < -KNEE_HEIGHT ? 16.0f : 4.0f) * dy * dy;
}

int NavMesh::Nearest(const Vec3& foot) const
{
    int best = -1, bestAny = -1;
    float score = 1e30f, scoreAny = 1e30f;
    for (size_t i = 0; i < nodes_.size(); i++)
    {
        const Vec3& n = nodes_[i];
        float dx = n.x - foot.x, dz = n.z - foot.z, dy = foot.y - n.y;
        float s = NodeScore(dx, dz, dy);
        if (s < scoreAny) { scoreAny = s; bestAny = (int)i; }
        if (dy >= -100.0f && dy <= 700.0f && s < score && !Down((int)i)) { score = s; best = (int)i; }
    }
    return best >= 0 ? best : bestAny;
}

int NavMesh::NearestOpen(const Vec3& foot, const Sight* sight) const
{
    if (!sight) return Nearest(foot);
    const int KEEP = 8;
    int best[KEEP];
    float score[KEEP];
    int count = 0;
    for (size_t i = 0; i < nodes_.size(); i++)
    {
        const Vec3& n = nodes_[i];
        float dx = n.x - foot.x, dz = n.z - foot.z, dy = foot.y - n.y;
        if (dy < -100.0f || dy > 700.0f || Down((int)i)) continue;
        float s = NodeScore(dx, dz, dy);
        if (count == KEEP && s >= score[KEEP - 1]) continue;
        int k = count < KEEP ? count++ : KEEP - 1;
        while (k > 0 && score[k - 1] > s) { score[k] = score[k - 1]; best[k] = best[k - 1]; k--; }
        score[k] = s;
        best[k] = (int)i;
    }
    if (!count) return Nearest(foot);
    // Checked above the floor, a thin wall stands between a position and a node behind it
    Vec3 a = { foot.x, foot.y + 100.0f, foot.z };
    for (int k = 0; k < count; k++)
    {
        const Vec3& n = nodes_[best[k]];
        Vec3 b = { n.x, n.y + 100.0f, n.z };
        if (!sight->Blocked(a, b)) return best[k];
    }
    return best[0];
}

static int TeamBit(int team)
{
    return team >= 0 && team < 7 ? team : 7;
}

bool NavMesh::FindPath(const Vec3& from, const Vec3& to, std::vector<NavPoint>& out, int* goalNode,
                       const std::vector<uint64_t>* avoid, bool* complete, const Sight* sight, int team, bool wallJumps,
                       float padWeight, uint32_t variety) const
{
    out.clear();
    if (complete) *complete = false;
    int start = NearestOpen(from, sight), goal = NearestOpen(to, sight);
    if (goalNode) *goalNode = goal;
    if (start < 0 || goal < 0) return false;

    // Unreachable goals end at the explored node closest to them, searches stop after MAX_EXPAND nodes
    const int MAX_EXPAND = 30000;
    int closest = start, expanded = 0;
    float closestScore = 1e30f;

    const float inf = 1e30f;
    std::vector<float> cost(nodes_.size(), inf);
    std::vector<int> prev(nodes_.size(), -1);
    std::vector<uint8_t> prevType(nodes_.size(), NAV_WALK);
    std::vector<int32_t> prevPad(nodes_.size(), -1);
    typedef std::pair<float, int> Item;
    std::priority_queue<Item, std::vector<Item>, std::greater<Item>> open;
    cost[start] = 0;
    open.push({ Distance(nodes_[start], nodes_[goal]), start });
    while (!open.empty())
    {
        Item top = open.top();
        open.pop();
        int n = top.second;
        if (n == goal) break;
        if (top.first - Distance(nodes_[n], nodes_[goal]) > cost[n] + 0.01f) continue;
        const Vec3& p = nodes_[n];
        float dx = p.x - to.x, dz = p.z - to.z, dy = p.y - to.y;
        float score = dx * dx + dz * dz + dy * dy;
        if (score < closestScore) { closestScore = score; closest = n; }
        if (++expanded >= MAX_EXPAND) break;
        // Standing on a jump pad launches the runner, so from there it only goes where the pad sends it
        bool onPad = n != start && PadOf(n) >= 0;
        for (uint32_t e = first_[n]; e < first_[n + 1]; e++)
        {
            const NavEdge& edge = edges_[e];
            if (onPad && edge.type != NAV_PAD) continue;
            if (!wallJumps && edge.type == NAV_WALLJUMP) continue;
            if (avoid && !avoid->empty() &&
                std::find(avoid->begin(), avoid->end(), ((uint64_t)(uint32_t)n << 32) | (uint32_t)edge.to) != avoid->end()) continue;
            if (Down(edge.to) && edge.to != goal) continue;
            if (team >= 0 && edge.to != goal && Deadly(edge.to, team)) continue;
            if (team >= 0 && ((edge.kills >> TeamBit(team)) & 1)) continue;
            // Stable per-search cost nudge: keeps A* consistent, spreads equal routes
            float ec = edge.cost;
            if (variety)
            {
                uint32_t h = (uint32_t)e * 2654435761u ^ variety;
                h ^= h >> 16; h *= 0x7feb352d; h ^= h >> 15;
                ec *= 0.85f + 0.3f * (h & 0xFF) / 255.0f;
            }
            float c = cost[n] + (edge.type == NAV_PAD ? ec * padWeight : ec);
            if (c >= cost[edge.to]) continue;
            cost[edge.to] = c;
            prev[edge.to] = n;
            prevType[edge.to] = edge.type;
            prevPad[edge.to] = edge.type == NAV_PAD || edge.type == NAV_WALLJUMP ? edge.pad : -1;
            open.push({ c + Distance(nodes_[edge.to], nodes_[goal]), edge.to });
        }
    }
    int end = goal;
    if (cost[goal] >= inf)
    {
        if (closest == start) return false;
        end = closest;
    }
    else if (complete) *complete = true;

    for (int n = end; n >= 0; n = prev[n]) out.push_back({ nodes_[n], prevType[n], n, prevPad[n] });
    std::reverse(out.begin(), out.end());
    out[0].type = NAV_WALK;
    out[0].pad = -1;
    return true;
}

bool NavBox::Inside(const Vec3& p, float grow) const
{
    Vec3 d = Sub(p, center);
    for (int k = 0; k < 3; k++)
        if (fabsf(Dot(d, axis[k])) > half[k] + grow) return false;
    return true;
}

// Launch physics of the game, in units and seconds
static const float GRAVITY      = 5000.0f;
static const float FALL_LIMIT   = 5000.0f;   // fastest fall speed
static const float RUN_SPEED    = 900.0f;
static const float PAD_GROW     = 40.0f;     // how far around a pad's box a node still counts as on it
static const float PAD_FALLBACK = 250.0f;    // a pad smaller than the node spacing takes the closest node this near
static const float LAND_REACH   = 160.0f;    // how far beside the flight a node may be to count as landed on, over half a cell's diagonal
static const float LAND_CELL    = 200.0f;
static const float PAD_COST     = 200.0f;
static const float PAD_RISE     = 150.0f;    // a steered launch only leads to floors at least this much higher
static const int   PAD_TARGETS  = 12;        // most floors a steered launch leads to

static uint8_t AreaMask(int team)
{
    if (team == 3 || team < 0 || team >= 7) return 0xFF;
    return (uint8_t)~(1u << team);
}

// The stretch from a to b passes through the box grown by grow
static bool Crosses(const NavBox& box, const Vec3& a, const Vec3& b, float grow)
{
    float t0 = 0.0f, t1 = 1.0f;
    Vec3 da = Sub(a, box.center), d = Sub(b, a);
    for (int k = 0; k < 3; k++)
    {
        float s = Dot(da, box.axis[k]), v = Dot(d, box.axis[k]), h = box.half[k] + grow;
        if (fabsf(v) < 1e-6f)
        {
            if (fabsf(s) > h) return false;
            continue;
        }
        float e0 = (-h - s) / v, e1 = (h - s) / v;
        if (e0 > e1) std::swap(e0, e1);
        t0 = std::max(t0, e0);
        t1 = std::min(t1, e1);
        if (t0 > t1) return false;
    }
    return true;
}

void NavMesh::AddPads(const std::vector<NavPad>& pads, const Sight* sight)
{
    pads_.clear();
    padOf_.assign(nodes_.size(), -1);
    if (nodes_.empty() || pads.empty()) return;

    // Nodes by floor cell, for finding where a flight comes down
    std::unordered_map<int64_t, std::vector<int>> grid;
    auto cellOf = [](float x, float z)
    {
        return ((int64_t)(int32_t)floorf(x / LAND_CELL) << 32) | (uint32_t)(int32_t)floorf(z / LAND_CELL);
    };
    float lowest = 1e30f;
    for (size_t i = 0; i < nodes_.size(); i++)
    {
        grid[cellOf(nodes_[i].x, nodes_[i].z)].push_back((int)i);
        lowest = std::min(lowest, nodes_[i].y);
    }
    // Highest node within reach beside a point and no higher than top, -1 for none
    auto below = [&](const Vec3& p, float reach, float top, float bottom)
    {
        int best = -1;
        float bestY = -1e30f, bestD = 1e30f;
        int cx = (int)floorf(p.x / LAND_CELL), cz = (int)floorf(p.z / LAND_CELL), r = (int)ceilf(reach / LAND_CELL);
        for (int x = cx - r; x <= cx + r; x++)
            for (int z = cz - r; z <= cz + r; z++)
            {
                auto it = grid.find(((int64_t)x << 32) | (uint32_t)z);
                if (it == grid.end()) continue;
                for (int i : it->second)
                {
                    const Vec3& n = nodes_[i];
                    float d = HorizontalDistance(n, p);
                    if (d > reach || n.y > top || n.y < bottom || Down(i)) continue;
                    if (!kills_.empty() && (kills_[i] & 0x06) == 0x06) continue;
                    if (n.y > bestY + 1.0f || (fabsf(n.y - bestY) <= 1.0f && d < bestD)) { best = i; bestY = n.y; bestD = d; }
                }
            }
        return best;
    };

    std::vector<std::vector<NavEdge>> added(nodes_.size());
    for (const NavPad& pad : pads)
    {
        if (pads_.size() >= 0xFFFF) break;
        int index = (int)pads_.size();
        std::vector<int> on;
        for (size_t i = 0; i < nodes_.size(); i++)
        {
            const Vec3& n = nodes_[i];
            if (pad.box.Inside({ n.x, n.y + 20.0f, n.z }, PAD_GROW)) on.push_back((int)i);
        }
        bool inside = !on.empty();
        if (on.empty())
        {
            int best = -1;
            float bestD = PAD_FALLBACK;
            float reachY = 0.0f;
            for (int k = 0; k < 3; k++) reachY += fabsf(pad.box.axis[k].y) * pad.box.half[k];
            for (size_t i = 0; i < nodes_.size(); i++)
            {
                const Vec3& n = nodes_[i];
                float d = HorizontalDistance(n, pad.box.center);
                if (d < bestD && fabsf(n.y - pad.box.center.y) < reachY + 150.0f) { bestD = d; best = (int)i; }
            }
            if (best < 0) continue;
            on.push_back(best);
        }
        float floorY = 0.0f;
        for (int i : on) floorY += nodes_[i].y;
        floorY /= on.size();
        Vec3 start = { pad.box.center.x, floorY + 30.0f, pad.box.center.z };

        std::vector<std::pair<int, float>> lands;   // node, flight time
        if (!pad.steer)
        {
            // Follows the launch until it comes down on a floor or hits something
            const float dt = 1.0f / 60.0f;
            Vec3 p = start, v = pad.vel, check = start;
            for (int step = 1; step <= 360; step++)
            {
                v.y = std::max(v.y - GRAVITY * dt, -FALL_LIMIT);
                Vec3 q = { p.x + v.x * dt, p.y + v.y * dt, p.z + v.z * dt };
                float t = step * dt;
                if (v.y < 0.0f)
                {
                    int n = below(q, LAND_REACH, p.y + 5.0f, q.y - 5.0f);
                    if (n >= 0) { lands.push_back({ n, t }); break; }
                }
                if (sight && step % 4 == 0)
                {
                    if (sight->Blocked(check, q))
                    {
                        // Settles on whatever floor lies around the stretch it hit
                        float top = std::max(check.y, q.y) + 50.0f;
                        int n = below(q, PAD_FALLBACK, top, std::min(check.y, q.y) - 400.0f);
                        if (n >= 0) lands.push_back({ n, t + 0.5f });
                        break;
                    }
                    check = q;
                }
                if (q.y < lowest - 500.0f) break;
                p = q;
            }
        }
        else
        {
            // Rises straight up and the runner steers on the way, reaching floors higher than the pad
            float vy = pad.vel.y;
            float apex = start.y + vy * vy / (2.0f * GRAVITY);
            Vec3 top = { start.x, apex - 20.0f, start.z };
            if (sight && sight->Blocked(start, top)) top.y = start.y + 200.0f;
            std::vector<std::pair<float, int>> found;
            for (size_t i = 0; i < nodes_.size(); i++)
            {
                const Vec3& n = nodes_[i];
                float rise = n.y - floorY;
                if (rise < PAD_RISE || n.y > top.y - 30.0f || Down((int)i)) continue;
                float h = top.y - n.y;   // drop from the top down to the floor
                float t = (top.y - start.y) / std::max(vy * 0.5f, 1.0f) + sqrtf(2.0f * h / GRAVITY);
                float d = HorizontalDistance(n, start);
                if (d > RUN_SPEED * t * 0.8f) continue;
                if (sight && sight->Blocked(top, { n.x, n.y + 60.0f, n.z })) continue;
                found.push_back({ d, (int)i });
            }
            std::sort(found.begin(), found.end());
            for (size_t k = 0; k < found.size() && (int)lands.size() < PAD_TARGETS; k++)
            {
                const Vec3& n = nodes_[found[k].second];
                float h = top.y - n.y;
                lands.push_back({ found[k].second, (top.y - start.y) / std::max(vy * 0.5f, 1.0f) + sqrtf(2.0f * h / GRAVITY) });
            }
        }

        bool any = false;
        for (const auto& land : lands)
        {
            // Coming back down on the same pad goes nowhere
            const Vec3& ln = nodes_[land.first];
            if (pad.box.Inside({ ln.x, ln.y + 20.0f, ln.z }, PAD_GROW)) continue;
            for (int s : on)
            {
                if (s == land.first) continue;
                added[s].push_back({ land.first, land.second * RUN_SPEED + PAD_COST, NAV_PAD, 0, (uint16_t)index });
                any = true;
            }
        }
        if (!any) continue;
        // A node merely close to a small pad can still be walked past
        if (inside)
            for (int s : on) padOf_[s] = (int16_t)index;
        pads_.push_back(pad);
    }

    // Rebuilds the edge lists with the launches added
    std::vector<uint32_t> first;
    std::vector<NavEdge> edges;
    first.reserve(first_.size());
    edges.reserve(edges_.size() + 64);
    first.push_back(0);
    for (size_t i = 0; i < nodes_.size(); i++)
    {
        edges.insert(edges.end(), edges_.begin() + first_[i], edges_.begin() + first_[i + 1]);
        edges.insert(edges.end(), added[i].begin(), added[i].end());
        first.push_back((uint32_t)edges.size());
    }
    first_.swap(first);
    edges_.swap(edges);
}

// Wall jump reach, kept under what the kick gives so a bot reaches the far floor without needing a good bounce
static const int   WJ_DIRS      = 16;
static const float WJ_WALL      = 160.0f;    // farthest a wall may be from the take-off
static const float WJ_RISE_LOW  = 200.0f;    // lower floors are reached with a plain jump
static const float WJ_RISE_HIGH = 550.0f;
static const float WJ_LAND_LOW  = 120.0f;    // how far out from the kick the landing floor may be
static const float WJ_LAND_HIGH = 450.0f;
static const float WJ_AIM       = 0.64f;     // landing within about 50 degrees of straight out from the wall
static const float WJ_COST      = 600.0f;
static const float WJ_SAVING    = 400.0f;    // how much quicker than the way round it has to be
static const int   WJ_PER_NODE  = 3;

void WallJumpDir(int index, float& x, float& z)
{
    float a = (float)index * (6.2831853f / WJ_DIRS);
    x = cosf(a);
    z = sinf(a);
}

int NavMesh::AddWallJumps(const Sight* sight)
{
    if (!sight || nodes_.empty()) return 0;
    std::unordered_map<int64_t, std::vector<int>> grid;
    auto cellOf = [](int x, int z) { return ((int64_t)x << 32) | (uint32_t)z; };
    for (size_t i = 0; i < nodes_.size(); i++)
        grid[cellOf((int)floorf(nodes_[i].x / LAND_CELL), (int)floorf(nodes_[i].z / LAND_CELL))].push_back((int)i);

    // Costs of the existing ways out of a node, up to a limit
    std::vector<float> reach(nodes_.size(), 0.0f);
    std::vector<uint32_t> stamp(nodes_.size(), 0);
    uint32_t round = 0;
    auto spread = [&](int from, float limit)
    {
        round++;
        typedef std::pair<float, int> Item;
        std::priority_queue<Item, std::vector<Item>, std::greater<Item>> open;
        stamp[from] = round;
        reach[from] = 0.0f;
        open.push({ 0.0f, from });
        while (!open.empty())
        {
            Item top = open.top();
            open.pop();
            if (top.first > reach[top.second]) continue;
            for (uint32_t e = first_[top.second]; e < first_[top.second + 1]; e++)
            {
                const NavEdge& edge = edges_[e];
                float c = top.first + edge.cost;
                if (c > limit) continue;
                if (stamp[edge.to] == round && c >= reach[edge.to]) continue;
                stamp[edge.to] = round;
                reach[edge.to] = c;
                open.push({ c, edge.to });
            }
        }
    };
    auto known = [&](int n) { return stamp[n] == round ? reach[n] : 1e30f; };

    struct Pick { int to; int dir; float cost; float d; };
    std::vector<std::vector<NavEdge>> added(nodes_.size());
    int total = 0;
    float span = WJ_WALL + WJ_LAND_HIGH;
    int r = (int)ceilf(span / LAND_CELL);
    std::vector<int> higher;
    for (size_t ai = 0; ai < nodes_.size(); ai++)
    {
        int a = (int)ai;
        if (blast_[a] >= 0) continue;
        // Open floor has a walk link every way round, a wall close by takes some away
        int walks = 0;
        for (uint32_t e = first_[a]; e < first_[a + 1]; e++)
            if (edges_[e].type == NAV_WALK) walks++;
        if (walks >= 8) continue;
        const Vec3& pa = nodes_[a];
        higher.clear();
        int cx = (int)floorf(pa.x / LAND_CELL), cz = (int)floorf(pa.z / LAND_CELL);
        for (int x = cx - r; x <= cx + r; x++)
            for (int z = cz - r; z <= cz + r; z++)
            {
                auto it = grid.find(cellOf(x, z));
                if (it == grid.end()) continue;
                for (int b : it->second)
                {
                    float rise = nodes_[b].y - pa.y;
                    if (rise < WJ_RISE_LOW || rise > WJ_RISE_HIGH || blast_[b] >= 0) continue;
                    if (HorizontalDistance(nodes_[b], pa) <= span) higher.push_back(b);
                }
            }
        if (higher.empty()) continue;

        Pick picks[WJ_DIRS];
        int pickCount = 0;
        bool spreadDone = false;
        Vec3 low = { pa.x, pa.y + 80.0f, pa.z };
        for (int k = 0; k < WJ_DIRS; k++)
        {
            float wx, wz;
            WallJumpDir(k, wx, wz);
            // A tall wall close ahead, both at knee height and above a jump
            float wall = 0.0f;
            if (sight->Blocked(low, { pa.x + wx * 110.0f, low.y, pa.z + wz * 110.0f })) wall = 100.0f;
            else if (sight->Blocked(low, { pa.x + wx * WJ_WALL, low.y, pa.z + wz * WJ_WALL })) wall = 150.0f;
            if (wall <= 0.0f) continue;
            Vec3 upper = { pa.x, pa.y + 300.0f, pa.z };
            if (sight->Blocked({ pa.x, pa.y + 80.0f, pa.z }, upper)) continue;
            if (!sight->Blocked(upper, { pa.x + wx * (WJ_WALL + 30.0f), upper.y, pa.z + wz * (WJ_WALL + 30.0f) })) continue;
            Vec3 kick = { pa.x + wx * (wall - 45.0f), pa.y + 250.0f, pa.z + wz * (wall - 45.0f) };
            if (sight->Blocked(low, kick)) continue;

            int best = -1;
            float bestD = 1e30f;
            for (int b : higher)
            {
                const Vec3& pb = nodes_[b];
                float ox = pb.x - kick.x, oz = pb.z - kick.z;
                float d = sqrtf(ox * ox + oz * oz);
                if (d < WJ_LAND_LOW || d > WJ_LAND_HIGH || d >= bestD) continue;
                if (-(ox * wx + oz * wz) < WJ_AIM * d) continue;
                // Up along the wall, across above the far floor's edge, then down onto it
                float top = pb.y + 150.0f;
                Vec3 peak = { kick.x, top, kick.z }, over = { pb.x, top, pb.z };
                if (sight->Blocked(kick, peak) || sight->Blocked(peak, over) || sight->Blocked(over, { pb.x, pb.y + 40.0f, pb.z })) continue;
                best = b;
                bestD = d;
            }
            if (best < 0) continue;

            float cost = Distance(pa, nodes_[best]) * 1.5f + WJ_COST;
            bool dup = false;
            for (int m = 0; m < pickCount; m++)
                if (picks[m].to == best)
                {
                    dup = true;
                    if (cost < picks[m].cost || (cost == picks[m].cost && bestD < picks[m].d)) picks[m] = { best, k, cost, bestD };
                }
            if (dup) continue;
            if (!spreadDone)
            {
                spread(a, sqrtf(span * span + WJ_RISE_HIGH * WJ_RISE_HIGH) * 1.5f + WJ_COST + WJ_SAVING);
                spreadDone = true;
            }
            if (known(best) < cost + WJ_SAVING) continue;
            picks[pickCount++] = { best, k, cost, bestD };
        }
        std::sort(picks, picks + pickCount, [](const Pick& x, const Pick& y) { return x.d < y.d; });
        for (int m = 0; m < pickCount && m < WJ_PER_NODE; m++)
        {
            added[a].push_back({ picks[m].to, picks[m].cost, NAV_WALLJUMP, 0, (uint16_t)picks[m].dir });
            total++;
        }
    }
    if (!total) return 0;

    std::vector<uint32_t> first;
    std::vector<NavEdge> edges;
    first.reserve(first_.size());
    edges.reserve(edges_.size() + total);
    first.push_back(0);
    for (size_t i = 0; i < nodes_.size(); i++)
    {
        edges.insert(edges.end(), edges_.begin() + first_[i], edges_.begin() + first_[i + 1]);
        edges.insert(edges.end(), added[i].begin(), added[i].end());
        first.push_back((uint32_t)edges.size());
    }
    first_.swap(first);
    edges_.swap(edges);
    return total;
}

void NavMesh::SetAreas(const std::vector<NavArea>& areas)
{
    kills_.assign(nodes_.size(), 0);
    for (NavEdge& e : edges_) e.kills = 0;
    for (const NavArea& a : areas)
    {
        uint8_t mask = AreaMask(a.team);
        for (size_t i = 0; i < nodes_.size(); i++)
        {
            const Vec3& n = nodes_[i];
            if (a.box.Inside({ n.x, n.y + 60.0f, n.z }, 40.0f)) kills_[i] |= mask;
        }
        // A thin area can stand between two nodes, so every step between them is checked too
        for (size_t i = 0; i < nodes_.size(); i++)
        {
            Vec3 from = { nodes_[i].x, nodes_[i].y + 60.0f, nodes_[i].z };
            for (uint32_t k = first_[i]; k < first_[i + 1]; k++)
            {
                NavEdge& e = edges_[k];
                if (e.type == NAV_PAD) continue;
                const Vec3& n = nodes_[e.to];
                if (Crosses(a.box, from, { n.x, n.y + 60.0f, n.z }, 40.0f)) e.kills |= mask;
            }
        }
    }
}

// Squared distance from a point to a triangle (closest point on the triangle, Ericson)
static float Dist2PointTri(const Vec3& p, const Tri& t)
{
    const Vec3 &a = t.a, &b = t.b, &c = t.c;
    float abx = b.x - a.x, aby = b.y - a.y, abz = b.z - a.z;
    float acx = c.x - a.x, acy = c.y - a.y, acz = c.z - a.z;
    float apx = p.x - a.x, apy = p.y - a.y, apz = p.z - a.z;
    float d1 = abx * apx + aby * apy + abz * apz;
    float d2 = acx * apx + acy * apy + acz * apz;
    float qx, qy, qz;
    if (d1 <= 0 && d2 <= 0) { qx = a.x; qy = a.y; qz = a.z; }
    else
    {
        float bpx = p.x - b.x, bpy = p.y - b.y, bpz = p.z - b.z;
        float d3 = abx * bpx + aby * bpy + abz * bpz;
        float d4 = acx * bpx + acy * bpy + acz * bpz;
        if (d3 >= 0 && d4 <= d3) { qx = b.x; qy = b.y; qz = b.z; }
        else
        {
            float vc = d1 * d4 - d3 * d2;
            if (vc <= 0 && d1 >= 0 && d3 <= 0) { float v = d1 / (d1 - d3); qx = a.x + abx * v; qy = a.y + aby * v; qz = a.z + abz * v; }
            else
            {
                float cpx = p.x - c.x, cpy = p.y - c.y, cpz = p.z - c.z;
                float d5 = abx * cpx + aby * cpy + abz * cpz;
                float d6 = acx * cpx + acy * cpy + acz * cpz;
                if (d6 >= 0 && d5 <= d6) { qx = c.x; qy = c.y; qz = c.z; }
                else
                {
                    float vb = d5 * d2 - d1 * d6;
                    if (vb <= 0 && d2 >= 0 && d6 <= 0) { float w = d2 / (d2 - d6); qx = a.x + acx * w; qy = a.y + acy * w; qz = a.z + acz * w; }
                    else
                    {
                        float va = d3 * d6 - d5 * d4;
                        if (va <= 0 && d4 - d3 >= 0 && d5 - d6 >= 0)
                        {
                            float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
                            qx = b.x + (c.x - b.x) * w; qy = b.y + (c.y - b.y) * w; qz = b.z + (c.z - b.z) * w;
                        }
                        else
                        {
                            float den = 1.0f / (va + vb + vc), v = vb * den, w = vc * den;
                            qx = a.x + abx * v + acx * w; qy = a.y + aby * v + acy * w; qz = a.z + abz * v + acz * w;
                        }
                    }
                }
            }
        }
    }
    float dx = p.x - qx, dy = p.y - qy, dz = p.z - qz;
    return dx * dx + dy * dy + dz * dz;
}

void NavMesh::SetHazards(const std::vector<Tri>& hazards, float radius)
{
    if (hazards.empty() || nodes_.empty()) return;
    if (kills_.size() != nodes_.size()) kills_.assign(nodes_.size(), 0);
    const float r2 = radius * radius;
    for (size_t i = 0; i < nodes_.size(); i++)
    {
        const Vec3& p = nodes_[i];
        for (const Tri& t : hazards)
        {
            float lo = std::min(t.a.x, std::min(t.b.x, t.c.x)) - radius, hi = std::max(t.a.x, std::max(t.b.x, t.c.x)) + radius;
            if (p.x < lo || p.x > hi) continue;
            lo = std::min(t.a.y, std::min(t.b.y, t.c.y)) - radius; hi = std::max(t.a.y, std::max(t.b.y, t.c.y)) + radius;
            if (p.y < lo || p.y > hi) continue;
            lo = std::min(t.a.z, std::min(t.b.z, t.c.z)) - radius; hi = std::max(t.a.z, std::max(t.b.z, t.c.z)) + radius;
            if (p.z < lo || p.z > hi) continue;
            if (Dist2PointTri(p, t) <= r2) { kills_[i] = 0xFF; break; }
        }
    }
    for (size_t i = 0; i < nodes_.size(); i++)
        if (kills_[i])
            for (uint32_t k = first_[i]; k < first_[i + 1]; k++) edges_[k].kills = 0xFF;
}

bool NavMesh::Deadly(int node, int team) const
{
    if (node < 0 || node >= (int)kills_.size()) return false;
    return (kills_[node] >> TeamBit(team)) & 1;
}

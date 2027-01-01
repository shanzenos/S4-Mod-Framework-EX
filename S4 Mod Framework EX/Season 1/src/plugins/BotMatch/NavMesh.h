// Walkable node graph built from map collision triangles, with A* pathfinding over it
#pragma once
#include <stdint.h>
#include <vector>
#include "Scn.h"

enum NavEdgeType : uint8_t { NAV_WALK = 0, NAV_JUMP = 1, NAV_FALL = 2, NAV_BREAK = 3, NAV_PAD = 4, NAV_WALLJUMP = 5 };

// Jump pad launches count this much over their flight time, so one is only taken when it is
// at least a quarter quicker than walking
static const float NAV_PAD_WEIGHT = 1.34f;

// pad is the jump pad a NAV_PAD edge launches from, or the wall direction of a NAV_WALLJUMP edge
// (see WallJumpDir); kills the teams an area kills along a walked step
struct NavEdge { int32_t to; float cost; uint8_t type; uint8_t kills; uint16_t pad; };

// A waypoint on a path; type is how the bot gets here from the previous waypoint,
// NAV_BREAK means a destructible object is in the way, NAV_PAD that a jump pad launches it here (pad says which),
// NAV_WALLJUMP that it kicks off the wall beside the previous waypoint up to here (pad holds the wall direction)
struct NavPoint { Vec3 pos; uint8_t type; int32_t node; int32_t pad; };

// Horizontal unit direction from a wall jump's take-off toward its wall
void WallJumpDir(int index, float& x, float& z);

// A turned box in world space, axes unit length
struct NavBox
{
    Vec3 center;
    Vec3 axis[3];
    float half[3];
    bool Inside(const Vec3& p, float grow) const;
};

// A box that launches whoever stands in it. A steered launch only sets the upward speed and keeps the runner's own.
struct NavPad { NavBox box; Vec3 vel; bool steer; };

// A box that kills every team but its own; team 3 kills everyone. In touchdown a team's own area
// also sends a carried ball back.
struct NavArea { NavBox box; int team; };

class Sight;

class NavMesh
{
public:
    // blasts are destructible colliders, walking through them is allowed at a cost;
    // blastMesh numbers the destructible mesh each blast triangle belongs to
    bool Build(const std::vector<Tri>& tris, const std::vector<Tri>& blasts = std::vector<Tri>(),
               const std::vector<int>* blastMesh = 0);
    bool Save(const char* path, uint64_t stamp) const;
    bool Load(const char* path, uint64_t stamp);

    int NodeCount() const { return (int)nodes_.size(); }
    int EdgeCount() const { return (int)edges_.size(); }

    // Node closest to a position on the floor, -1 when the mesh is empty
    int Nearest(const Vec3& foot) const;
    // Like Nearest, but prefers a close node with no wall between it and the position
    int NearestOpen(const Vec3& foot, const Sight* sight) const;
    const Vec3& Node(int i) const { return nodes_[i]; }
    const NavEdge* EdgesOf(int node, int& count) const { count = (int)(first_[node + 1] - first_[node]); return edges_.data() + first_[node]; }

    // Destructible mesh a node stands on, -1 for solid floor
    int BlastOf(int node) const { return blast_[node]; }
    // Marks destructible meshes as broken, indexed like blastMesh; nodes on broken ones are left out of paths
    void SetBroken(const std::vector<uint8_t>& broken) { broken_ = broken; }
    // The node stands on a destructible object that is broken right now
    bool Down(int node) const { int b = blast_[node]; return b >= 0 && b < (int)broken_.size() && broken_[b]; }

    // Cheapest route between the nodes nearest to the two positions; goalNode receives the end node.
    // avoid lists edges to leave out, each as (from << 32) | to.
    // When the goal can't be reached the route ends as close to it as possible and complete is false.
    // team keeps the route out of areas that kill that team, -1 ignores them.
    // Wall jumps are only taken with wallJumps set. padWeight scales what each jump pad launch costs,
    // a launch that is the only way on is still taken however high it is.
    // variety != 0 spreads equal-cost routes per search
    bool FindPath(const Vec3& from, const Vec3& to, std::vector<NavPoint>& out, int* goalNode = 0,
                  const std::vector<uint64_t>* avoid = 0, bool* complete = 0, const Sight* sight = 0, int team = -1,
                  bool wallJumps = false, float padWeight = NAV_PAD_WEIGHT, uint32_t variety = 0) const;

    // Adds kicks off walls up onto higher floors that are otherwise a long way round. Not saved with the mesh.
    // Call before SetAreas so steps through deadly areas get marked on them too. Returns how many were added.
    int AddWallJumps(const Sight* sight);

    // Adds launches from the nodes on each jump pad to where it lands them. Not saved with the mesh.
    // Call after SetAreas so landings inside deadly areas are skipped.
    void AddPads(const std::vector<NavPad>& pads, const Sight* sight);
    int PadCount() const { return (int)pads_.size(); }
    const NavPad& Pad(int i) const { return pads_[i]; }
    // Jump pad a node stands on, -1 for none
    int PadOf(int node) const { return node >= 0 && node < (int)padOf_.size() ? padOf_[node] : -1; }

    // Marks the nodes inside areas that kill some teams. Not saved with the mesh.
    void SetAreas(const std::vector<NavArea>& areas);
    // Marks nodes near hazard triangles (wires) and their edges as lethal; call after SetAreas
    void SetHazards(const std::vector<Tri>& hazards, float radius);
    // The node lies in an area that kills the team
    bool Deadly(int node, int team) const;

private:
    std::vector<Vec3> nodes_;
    std::vector<uint32_t> first_;   // first_[i]..first_[i+1] are node i's edges
    std::vector<NavEdge> edges_;
    std::vector<int32_t> blast_;    // destructible mesh under each node, -1 for none
    std::vector<uint8_t> broken_;   // per destructible mesh
    std::vector<NavPad> pads_;
    std::vector<int16_t> padOf_;    // per node
    std::vector<uint8_t> kills_;    // per node, bit t set when an area there kills team t, bit 7 any other team
};

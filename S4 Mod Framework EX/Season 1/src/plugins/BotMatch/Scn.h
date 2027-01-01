// Reads the collision meshes out of a map .scn file
#pragma once
#include <stdint.h>
#include <string>
#include <vector>

struct Vec3 { float x, y, z; };
struct Tri { Vec3 a, b, c; };

// A box node in world space: centered on its node, axes are unit length, half holds the half size along each axis.
// size is the box's own size before scaling, which for a jump pad's power box holds the launch strength in z.
struct ScnBox
{
    std::string name, parent;
    Vec3 center;
    Vec3 axis[3];
    float half[3];
    float size[3];
    Vec3 row[3];        // world matrix rows, scale included
};

// Appends the world space triangles of every oct* mesh except oct_weapon* to out; meshes of
// destructible (blast2) objects go to blasts instead when given, oct_weapon* meshes to shots when given.
// blastMesh receives, for each blast triangle, the index of its mesh in blastPivots; each mesh's pivots are
// the positions of its node and every parent up to the destructible object, world then local, mesh first.
// boxes receives every box node when given. True when the file parsed to its end.
// wires: oct_weapon_wire meshes (block shots and kill on touch)
bool ScnLoadCollision(const uint8_t* data, size_t size, std::vector<Tri>& out, std::vector<Tri>* blasts = 0,
                      std::vector<Tri>* shots = 0, std::vector<int>* blastMesh = 0,
                      std::vector<std::vector<Vec3>>* blastPivots = 0, std::vector<ScnBox>* boxes = 0,
                      std::vector<Tri>* wires = 0);

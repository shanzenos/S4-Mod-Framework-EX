// Keeps the navmesh of the map being played: built from the map's scenes in the background, cached on disk
#pragma once
#include "NavMesh.h"
#include "Sight.h"

// pluginDir ends with a backslash, log takes a printf style message
void MapNavInit(const char* pluginDir, void (*log)(const char* text));

// Call when a map starts loading, for each scene it loads, and when it finished loading
void MapNavBegin();
void MapNavAddScene(const char* path);
void MapNavEnd();

// The mesh of the current map, 0 while it is not ready. Call from the game thread only.
const NavMesh* MapNavGet();

// Reads which breakable objects are destroyed and keeps paths off them. Game thread only, after MapNavGet.
void MapNavUpdateBlasts(uint32_t now);

// The current map's sight grid, taken over together with the mesh by MapNavGet. Game thread only.
const Sight* MapSightGet();

// Team's *_net centre (1 = alpha, 2 = beta); false when absent
bool MapNavNet(int team, Vec3& out);

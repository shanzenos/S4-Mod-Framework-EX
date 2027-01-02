#include <math.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include "Scn.h"

static const uint32_t TAG_GROUP = 0x6278D57A;
static const uint32_t TAG_GEOMETRY = 0x081098F8;
static const uint32_t TAG_BONE = 0x6D411AD1;
static const uint32_t TAG_BONE_SYSTEM = 0x5E74333F;
static const uint32_t TAG_LIGHT = 0xC3E8BE62;
static const uint32_t TAG_BOX = 0x25ADF0D1;
static const uint32_t TAG_SPHERE = 0x4F1C2440;
static const uint32_t TAG_SHAPE = 0xADEE38A2;

static bool IsVersion02(float v) { return fabsf(v - 0.2f) < 1e-3f; }

// Bounds checked reader, once it runs past the end every read returns zero
struct Reader
{
    const uint8_t* d;
    size_t n, p;
    bool bad;
    Reader(const uint8_t* data, size_t size) : d(data), n(size), p(0), bad(false) {}

    bool Has(size_t k) { if (bad || p + k > n || p + k < p) { bad = true; return false; } return true; }
    void Skip(uint64_t k) { if (k > n || !Has((size_t)k)) { bad = true; return; } p += (size_t)k; }
    uint32_t U32() { uint32_t v = 0; if (Has(4)) { memcpy(&v, d + p, 4); p += 4; } return v; }
    float F32() { float v = 0; if (Has(4)) { memcpy(&v, d + p, 4); p += 4; } return v; }
    uint8_t U8() { uint8_t v = 0; if (Has(1)) v = d[p++]; return v; }
    void Floats(float* out, int k) { if (Has(k * 4)) { memcpy(out, d + p, k * 4); p += k * 4; } }
    std::string Str()
    {
        std::string s;
        while (!bad && p < n && d[p]) s += (char)d[p++];
        if (p >= n) bad = true; else p++;
        return s;
    }
};

struct Mesh { std::vector<float> verts; std::vector<uint16_t> faces; };
struct Node { std::string name, parent; float m[16]; int anims; bool hasMesh; Mesh mesh; bool isBox; float box[16]; };

// Several nodes may share a name, so nodes are kept in file order and parents resolve to the first match
struct Scene
{
    std::vector<Node> nodes;
    std::unordered_map<std::string, size_t> byName;

    const Node* Find(const std::string& name) const
    {
        auto it = byName.find(name);
        return it == byName.end() ? 0 : &nodes[it->second];
    }
};

static void ReadAnimation(Reader& r, float version, bool isMesh)
{
    r.Str();
    // Version 0.2 bone clips may only name another clip they copy, mesh clips never do
    if (IsVersion02(version) && !isMesh && !r.Str().empty()) return;
    r.U32(); r.U8(); r.Skip(12 + 16 + 12);
    const int strides[4] = { 12, 16, 12, 4 };
    for (int s = 0; s < 4 && !r.bad; s++) r.Skip((uint64_t)r.U32() * (4 + strides[s]));
    if (!isMesh) return;
    uint32_t count = r.U32();
    for (uint32_t i = 0; i < count && !r.bad; i++)
    {
        r.U32();
        r.Skip((uint64_t)r.U32() * (4 + 12));
        r.Skip((uint64_t)r.U32() * (4 + 8));
    }
}

static uint32_t ReadMesh(Reader& r, float version, Mesh& mesh, bool keep)
{
    r.U32();
    float texVersion = r.F32();
    uint32_t vertexFormat = IsVersion02(texVersion) ? r.U32() : 0;
    uint32_t textures = r.U32();
    for (uint32_t i = 0; i < textures && !r.bad; i++)
    {
        r.Skip(IsVersion02(texVersion) ? 2048 : 1024);
        r.U32(); r.U32();
    }
    uint32_t nv = r.U32();
    if ((uint64_t)nv * 12 > r.n) { r.bad = true; return 0; }
    if (keep && r.Has(nv * 12)) { mesh.verts.resize(nv * 3); r.Floats(mesh.verts.data(), nv * 3); }
    else r.Skip((uint64_t)nv * 12);
    uint32_t nf = r.U32();
    if ((uint64_t)nf * 6 > r.n) { r.bad = true; return 0; }
    if (keep && r.Has(nf * 6)) { mesh.faces.resize(nf * 3); memcpy(mesh.faces.data(), r.d + r.p, nf * 6); r.p += nf * 6; }
    else r.Skip((uint64_t)nf * 6);
    r.Skip((uint64_t)r.U32() * 12);
    uint32_t uvs = r.U32();
    r.Skip((uint64_t)uvs * 8);
    if (vertexFormat == 1) r.Skip((uint64_t)uvs * 8);
    r.Skip((uint64_t)r.U32() * 12);
    uint32_t subsets = r.U32();
    for (uint32_t i = 0; i < subsets && !r.bad; i++)
    {
        r.Str(); r.Skip(64);
        r.Skip((uint64_t)r.U32() * 8);
    }
    uint32_t anims = r.U32();
    for (uint32_t i = 0; i < anims && !r.bad; i++) ReadAnimation(r, version, true);
    return anims;
}

static std::string Lower(const std::string& name)
{
    std::string s;
    for (char c : name) s += (char)tolower((unsigned char)c);
    return s;
}

// Every oct* mesh collides with players except oct_weapon*, which only stops shots
static bool IsColliderName(const std::string& name)
{
    std::string s = Lower(name);
    return s.compare(0, 3, "oct") == 0 && s.compare(0, 10, "oct_weapon") != 0;
}

static bool IsShotOnlyName(const std::string& name) { return Lower(name).compare(0, 10, "oct_weapon") == 0; }

// Material index 25: weapon collider that also kills on touch
static bool IsWireName(const std::string& name) { return Lower(name).compare(0, 15, "oct_weapon_wire") == 0; }

// Row vector convention: result = a * b
static void Multiply(const float* a, const float* b, float* out)
{
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            out[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
}

// Meshes and bones without an animation track are placed as stored, their node matrix is not applied
static const float* LocalMatrix(const Node& node)
{
    static const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    return node.anims == 0 ? identity : node.m;
}

// A node's world matrix is its own matrix times each parent's up the chain
static void WorldMatrix(const Scene& scene, const Node& node, float* out, bool stored = false)
{
    memcpy(out, stored ? node.m : LocalMatrix(node), sizeof(node.m));
    const Node* n = &node;
    for (int depth = 0; depth < 64; depth++)
    {
        const Node* p = n->parent.empty() ? 0 : scene.Find(n->parent);
        if (!p || p == n) break;
        float t[16];
        Multiply(out, stored ? p->m : LocalMatrix(*p), t);
        memcpy(out, t, sizeof(t));
        n = p;
    }
    // The scene's root group places every top-level node, some maps scale the whole scene with it
    if (!scene.nodes.empty() && n != &scene.nodes[0])
    {
        float t[16];
        Multiply(out, scene.nodes[0].m, t);
        memcpy(out, t, sizeof(t));
    }
}

static Vec3 Transform(const float* m, float x, float y, float z)
{
    return { x * m[0] + y * m[4] + z * m[8] + m[12],
             x * m[1] + y * m[5] + z * m[9] + m[13],
             x * m[2] + y * m[6] + z * m[10] + m[14] };
}

// Destructible objects have blast2 in their name or a parent's name
static bool IsBlast(const Scene& scene, const Node& node)
{
    const Node* n = &node;
    for (int depth = 0; depth < 64 && n; depth++)
    {
        if (Lower(n->name).find("blast2") != std::string::npos) return true;
        if (n->parent.empty()) break;
        const Node* p = scene.Find(n->parent);
        if (p == n) break;
        n = p;
    }
    return false;
}

static void AppendMesh(const Scene& scene, const Node& node, std::vector<Tri>& out)
{
    const Mesh& mesh = node.mesh;
    float w[16];
    WorldMatrix(scene, node, w);
    size_t nv = mesh.verts.size() / 3;
    std::vector<Vec3> v(nv);
    for (size_t i = 0; i < nv; i++) v[i] = Transform(w, mesh.verts[i * 3], mesh.verts[i * 3 + 1], mesh.verts[i * 3 + 2]);
    for (size_t f = 0; f + 2 < mesh.faces.size(); f += 3)
    {
        uint16_t a = mesh.faces[f], b = mesh.faces[f + 1], c = mesh.faces[f + 2];
        if (a < nv && b < nv && c < nv) out.push_back({ v[a], v[b], v[c] });
    }
}

// Where a destructible mesh's node and each parent up to the destructible object sit
static void BlastPivots(const Scene& scene, const Node& node, std::vector<Vec3>& out)
{
    const Node* n = &node;
    for (int depth = 0; depth < 64 && n; depth++)
    {
        // Parts may sit on the placed or the stored transform, so both are candidates
        float w[16], s[16];
        WorldMatrix(scene, *n, w);
        WorldMatrix(scene, *n, s, true);
        const float* m = n->m;
        Vec3 world = { w[12], w[13], w[14] }, stored = { s[12], s[13], s[14] }, local = { m[12], m[13], m[14] };
        for (const Vec3& p : { world, stored, local })
        {
            // Zero offsets and repeats say nothing about which object this is
            if (fabsf(p.x) + fabsf(p.y) + fabsf(p.z) < 1.0f) continue;
            bool seen = false;
            for (const Vec3& q : out) seen |= fabsf(q.x - p.x) + fabsf(q.y - p.y) + fabsf(q.z - p.z) < 0.01f;
            if (!seen) out.push_back(p);
        }
        if (Lower(n->name).find("blast2") != std::string::npos || n->parent.empty()) break;
        const Node* p = scene.Find(n->parent);
        if (p == n) break;
        n = p;
    }
}

bool ScnLoadCollision(const uint8_t* data, size_t size, std::vector<Tri>& out, std::vector<Tri>* blasts, std::vector<Tri>* shots,
                      std::vector<int>* blastMesh, std::vector<std::vector<Vec3>>* blastPivots, std::vector<ScnBox>* boxes,
                      std::vector<Tri>* wires)
{
    Reader r(data, size);
    while (!r.bad && r.U32() != TAG_GROUP) {}
    if (r.bad) return false;
    r.p -= 4;

    Scene scene;
    std::vector<size_t> collision, shotOnly, wireOnly;
    int objects = 1;
    bool complete = true;
    for (int i = 0; i <= objects && !r.bad; i++)
    {
        uint32_t tag = r.U32();
        Node node;
        node.name = r.Str();
        node.parent = r.Str();
        r.F32();
        r.Floats(node.m, 16);
        float version = r.F32();
        node.anims = -1;
        node.hasMesh = false;
        node.isBox = false;
        if (r.bad) break;

        size_t index = scene.nodes.size();
        if (tag == TAG_GROUP)
        {
            objects = (int)r.U32();
            if (IsVersion02(version)) r.Str();
        }
        else if (tag == TAG_GEOMETRY)
        {
            bool keep = IsColliderName(node.name);
            bool shot = shots && IsShotOnlyName(node.name);
            bool wire = wires && IsWireName(node.name);
            node.anims = (int)ReadMesh(r, version, node.mesh, keep || shot || wire);
            node.hasMesh = keep || shot || wire;
            if (keep) collision.push_back(index);
            if (shot) shotOnly.push_back(index);
            if (wire) wireOnly.push_back(index);
        }
        else if (tag == TAG_BONE)
        {
            uint32_t anims = r.U32();
            node.anims = (int)anims;
            for (uint32_t a = 0; a < anims && !r.bad; a++) ReadAnimation(r, version, false);
        }
        else if (tag == TAG_SHAPE) r.Skip((uint64_t)r.U32() * 24);
        else if (tag == TAG_LIGHT) { r.U32(); r.Skip(16 + 16 + 56); }
        else if (tag == TAG_BOX)
        {
            r.Floats(node.box, 16);
            node.isBox = !r.bad;
        }
        else if (tag == TAG_SPHERE) r.Skip(20);
        else if (tag != TAG_BONE_SYSTEM) complete = false;
        scene.byName.emplace(node.name, index);
        scene.nodes.push_back(std::move(node));
        if (!complete) break;
    }
    if (r.bad) complete = false;

    for (size_t index : collision)
    {
        const Node& node = scene.nodes[index];
        if (!IsBlast(scene, node)) AppendMesh(scene, node, out);
        else if (blasts)
        {
            AppendMesh(scene, node, *blasts);
            if (blastMesh && blastPivots)
            {
                blastMesh->resize(blasts->size(), (int)blastPivots->size());
                blastPivots->emplace_back();
                BlastPivots(scene, node, blastPivots->back());
            }
        }
    }
    for (size_t index : shotOnly) AppendMesh(scene, scene.nodes[index], *shots);
    for (size_t index : wireOnly) AppendMesh(scene, scene.nodes[index], *wires);
    if (boxes)
        for (const Node& node : scene.nodes)
        {
            if (!node.isBox) continue;
            ScnBox b;
            b.name = node.name;
            b.parent = node.parent;
            float w[16];
            WorldMatrix(scene, node, w);
            // The box sits on its node; its size scales with the matrix rows and turns with them
            b.center = { w[12], w[13], w[14] };
            for (int k = 0; k < 3; k++)
            {
                Vec3 v = { w[k * 4], w[k * 4 + 1], w[k * 4 + 2] };
                float len = sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
                b.row[k] = v;
                b.axis[k] = len > 1e-6f ? Vec3{ v.x / len, v.y / len, v.z / len } : Vec3{ k == 0 ? 1.0f : 0.0f, k == 1 ? 1.0f : 0.0f, k == 2 ? 1.0f : 0.0f };
                b.size[k] = node.box[13 + k];
                b.half[k] = fabsf(node.box[13 + k]) * len;
            }
            boxes->push_back(b);
        }
    return complete;
}
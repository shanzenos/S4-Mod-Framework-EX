#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include "Vfs.h"
#include "VfsTable.h"

#pragma comment(lib, "bcrypt.lib")

static const uint8_t KEY32[32] = {
    0x82, 0x53, 0x43, 0x4c, 0x2b, 0x0d, 0x37, 0xd7, 0xd9, 0xd8, 0x1b, 0x6d, 0xa0, 0xc3, 0x2b, 0xee,
    0x45, 0x88, 0x1a, 0xa6, 0x18, 0x1d, 0x9d, 0x38, 0x2a, 0x55, 0x03, 0x1d, 0xcd, 0xa6, 0x73, 0x07
};

struct Entry { uint64_t crc; uint32_t size; };
static std::unordered_map<std::string, Entry> g_index;
static std::string g_dir;
static bool g_disk;   // extracted client (no resource.s4hd)

static uint8_t ror1(uint8_t b) { return (uint8_t)((b >> 1) | (b << 7)); }

static void Crypt(uint8_t* b, size_t n)
{
    if (n > 256) n = 256;
    for (size_t i = 0; i < n; i++) b[i] = ror1(b[i]) ^ KEY32[i & 31];
}

static void ReverseBlock(uint8_t* b, size_t n)
{
    size_t c = (n < 128 ? n : 128) / 2;
    for (size_t i = 0; i < c; i++) { uint8_t t = b[i]; b[i] = b[n - 1 - i]; b[n - 1 - i] = t; }
}

// LZO1X decompression, returns the output size or -1
static long Lzo1xDecompress(const uint8_t* in, long inLen, uint8_t* out, long outCap)
{
    const uint8_t* ip = in;
    const uint8_t* ipEnd = in + inLen;
    uint8_t* op = out;
    uint8_t* opEnd = out + outCap;
    const uint8_t* m;
    long t;
    if (ip >= ipEnd) return -1;
    if (*ip > 17)
    {
        t = *ip++ - 17;
        while (t-- > 0) { if (op >= opEnd || ip >= ipEnd) return -1; *op++ = *ip++; }
        t = *ip++;
        goto match;
    }
    t = *ip++;
    for (;;)
    {
        if (t < 16)
        {
            if (t == 0)
            {
                while (*ip == 0) { t += 255; ip++; if (ip >= ipEnd) return -1; }
                t += 15 + *ip++;
            }
            t += 3;
            while (t-- > 0) { if (op >= opEnd || ip >= ipEnd) return -1; *op++ = *ip++; }
            t = *ip++;
        }
    match:
        for (;;)
        {
            if (t >= 64)
            {
                m = op - 1 - ((t >> 2) & 7) - ((long)(*ip++) << 3);
                t = (t >> 5) - 1;
            }
            else if (t >= 32)
            {
                t &= 31;
                if (t == 0)
                {
                    while (*ip == 0) { t += 255; ip++; if (ip >= ipEnd) return -1; }
                    t += 31 + *ip++;
                }
                m = op - 1 - (ip[0] >> 2) - ((long)ip[1] << 6);
                ip += 2;
            }
            else if (t >= 16)
            {
                m = op - (((long)(t & 8)) << 11);
                t &= 7;
                if (t == 0)
                {
                    while (*ip == 0) { t += 255; ip++; if (ip >= ipEnd) return -1; }
                    t += 7 + *ip++;
                }
                m -= (ip[0] >> 2) + ((long)ip[1] << 6);
                ip += 2;
                if (m == op) return (long)(op - out);
                m -= 0x4000;
            }
            else
            {
                m = op - 1 - (t >> 2) - ((long)(*ip++) << 2);
                if (m < out || op + 2 > opEnd) return -1;
                *op++ = *m++;
                *op++ = *m++;
                goto trailer;
            }
            if (m < out) return -1;
            for (long mt = t + 2; mt-- > 0;) { if (op >= opEnd) return -1; *op++ = *m++; }
        trailer:
            t = ip[-2] & 3;
            if (t == 0) break;
            while (t-- > 0) { if (op >= opEnd || ip >= ipEnd) return -1; *op++ = *ip++; }
            t = *ip++;
        }
        t = *ip++;
    }
}

static bool ReadWholeFile(const std::string& path, std::vector<uint8_t>& out)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.resize(n > 0 ? n : 0);
    bool ok = n <= 0 || fread(out.data(), 1, n, f) == (size_t)n;
    fclose(f);
    return ok;
}

// AES-192 with 128 bit CFB feedback. Decrypting needs only the cipher's forward direction:
// the keystream for block k is AES(ciphertext block k-1), so all of it is made in one ECB call.
static bool DecryptCfb(const uint8_t* key, const uint8_t* iv, std::vector<uint8_t>& data)
{
    size_t n = data.size();
    size_t blocks = n / 16 + 1;
    std::vector<uint8_t> shifted(blocks * 16, 0);
    memcpy(shifted.data(), iv, 16);
    memcpy(shifted.data() + 16, data.data(), blocks * 16 - 16);

    BCRYPT_ALG_HANDLE alg = 0;
    BCRYPT_KEY_HANDLE k = 0;
    bool ok = false;
    ULONG got = 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, 0, 0) >= 0 &&
        BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB,
                          sizeof(BCRYPT_CHAIN_MODE_ECB), 0) >= 0 &&
        BCryptGenerateSymmetricKey(alg, &k, 0, 0, (PUCHAR)key, 24, 0) >= 0 &&
        BCryptEncrypt(k, shifted.data(), (ULONG)shifted.size(), 0, 0, 0, shifted.data(),
                      (ULONG)shifted.size(), &got, 0) >= 0)
    {
        for (size_t i = 0; i < n; i++) data[i] ^= shifted[i];
        ok = true;
    }
    if (k) BCryptDestroyKey(k);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

static std::string Normalize(const char* path)
{
    std::string s;
    for (const char* p = path; *p; p++)
    {
        char c = *p == '\\' ? '/' : *p;
        if (c >= 'A' && c <= 'Z') c += 32;
        s += c;
    }
    return s;
}

// Path of a file the game kept on disk instead of in the archive
static bool DiskPath(const char* path, std::string& out)
{
    std::string p = path ? path : "";
    for (char& c : p) if (c == '/') c = '\\';
    if (p.empty()) return false;
    if (!(p.size() >= 2 && p[1] == ':'))
    {
        while (!p.empty() && p[0] == '\\') p.erase(0, 1);
        // Installs use <game>\, <game>\resources\ or <game>\resources\resources\ folders
        const char* roots[] = { "", "resources\\", "resources\\resources\\" };
        for (const char* root : roots)
        {
            std::string candidate = g_dir + "\\" + root + p;
            if (GetFileAttributesA(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) { out = candidate; return true; }
        }
        p = g_dir + "\\" + p;
    }
    out = p;
    return true;
}

// Cache key for a loose file: size plus the start of its contents
static uint64_t DiskStamp(const std::string& path)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return 0;
    uint8_t buf[4096];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fclose(f);
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) { h ^= buf[i]; h *= 1099511628211ULL; }
    return h ^ ((uint64_t)(size > 0 ? size : 0) << 32);
}

bool VfsOpen(const char* gameDir)
{
    g_dir = gameDir;
    g_index.clear();
    g_disk = false;
    std::vector<uint8_t> d;
    if (!ReadWholeFile(g_dir + "\\resource.s4hd", d) || d.size() < 16)
    {
        // No archive: files sit under <game dir>\resources
        g_disk = true;
        return true;
    }

    uint32_t s = (uint32_t)(((d.size() - 8) / 4) ^ 0xCD4802EF);
    size_t base = (s % 10) * 40 + (s % 2) * 400;
    // Index bytes are scrambled with the table, and so are the cipher's built in key and iv
    for (size_t i = 0; i < d.size(); i++) d[i] = ror1(d[i]) ^ INDEX_TABLE[i % 40 + base];
    const uint8_t keyConst[8] = { 0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef };
    const uint8_t ivConst[8] = { 0x12, 0x34, 0x56, 0x78, 0x90, 0xab, 0xcd, 0xef };
    uint8_t key[24], iv[16];
    for (int i = 0; i < 24; i++) key[i] = ror1(keyConst[i % 8]) ^ INDEX_TABLE[i % 40 + base];
    for (int i = 0; i < 8; i++) iv[i] = ror1(ivConst[i]) ^ INDEX_TABLE[i % 40 + base];
    memcpy(iv + 8, key, 8);
    if (!DecryptCfb(key, iv, d)) return false;

    uint32_t count;
    memcpy(&count, d.data() + 4, 4);
    size_t off = 8;
    for (uint32_t i = 0; i < count && off + 4 <= d.size(); i++)
    {
        uint32_t len;
        memcpy(&len, d.data() + off, 4);
        off += 4;
        if (len < 0x10C || off + len > d.size()) break;
        uint8_t rec[0x110];
        memcpy(rec, d.data() + off, sizeof(rec) < len ? sizeof(rec) : len);
        off += len;
        Crypt(rec, sizeof(rec));
        rec[255] = 0;
        Entry e;
        memcpy(&e.crc, rec + 0x100, 8);
        memcpy(&e.size, rec + 0x108, 4);
        g_index[Normalize((const char*)rec)] = e;
    }
    return !g_index.empty();
}

uint64_t VfsStamp(const char* path)
{
    auto it = g_index.find(Normalize(path));
    if (it != g_index.end()) return it->second.crc ^ ((uint64_t)it->second.size << 32);
    std::string p;
    return g_disk && DiskPath(path, p) ? DiskStamp(p) : 0;
}

bool VfsRead(const char* path, std::vector<uint8_t>& out)
{
    auto it = g_index.find(Normalize(path));
    if (it == g_index.end())
    {
        std::string p;
        return g_disk && DiskPath(path, p) && ReadWholeFile(p, out);
    }
    const Entry& e = it->second;

    char name[32];
    sprintf(name, "%llx", (unsigned long long)e.crc);
    std::vector<uint8_t> raw;
    if (!ReadWholeFile(g_dir + "\\_resources\\" + name, raw)) return false;
    ReverseBlock(raw.data(), raw.size());
    if (e.size && raw.size() == e.size)
        out.swap(raw);
    else
    {
        out.resize(e.size ? e.size : 1 << 20);
        long n = Lzo1xDecompress(raw.data(), (long)raw.size(), out.data(), (long)out.size());
        if (n < 0) return false;
        out.resize(n);
    }
    Crypt(out.data(), out.size());
    return true;
}

// Bot kits and costumes: the server's loadout block and putting it on the bot actors.
#include <windows.h>
#include <string.h>
#include "BotShared.h"

BotKit g_kits[MAX_ROSTER];
int g_kitCount;

const BotKit* KitOf(uint32_t lo)
{
    for (int i = 0; i < g_kitCount; i++) if (g_kits[i].lo == lo) return &g_kits[i];
    return 0;
}

static const uintptr_t ADDR_ITEM_NEW = 0xB5989A;
static const uintptr_t ADDR_ITEM_CTOR = 0x884AF0;
static const uintptr_t ADDR_ITEM_PTR_ASSIGN = 0x45B8E0;
static const uintptr_t ADDR_ITEMINFO_MGR = 0x10E1944;
static const uintptr_t ADDR_ITEMINFO_GET = 0xBE02F0;
static const uintptr_t ADDR_SET_COSTUME = 0x8E95B0;
static const uintptr_t ADDR_BUILD_COSTUMES = 0x8ADF60;
static const int OFF_ACTOR_COSTUMES = 0x248;

// Builds a costume item the way the client does for another player's avatar
static void* MakeCostume(uint32_t itemNo)
{
    void* mgr = *(void**)ADDR_ITEMINFO_MGR;
    if (!mgr || !((void* (__fastcall*)(void*, void*, int))ADDR_ITEMINFO_GET)(mgr, 0, (int)itemNo)) return 0;
    void* mem = ((void* (__cdecl*)(size_t))ADDR_ITEM_NEW)(0x90);
    if (!mem) return 0;
    char* item = (char*)((void* (__fastcall*)(void*))ADDR_ITEM_CTOR)(mem);
    void* keepAlive = 0;
    ((void (__fastcall*)(void*, void*, void*))ADDR_ITEM_PTR_ASSIGN)(&keepAlive, 0, item);
    *(uint32_t*)(item + 0x10) = itemNo;
    *(uint32_t*)(item + 0x18) = 0;
    *(uint32_t*)(item + 0x08) = 0;
    *(uint32_t*)(item + 0x0C) = 0;
    return item;
}

// Whether a worn part differs from the kit. An empty slot is a part the client dropped for the other gender
static bool WearsOther(void* actor, const uint32_t* costumes)
{
    __try
    {
        char* parts = *(char**)((char*)actor + OFF_ACTOR_COSTUMES);
        if (!parts) return false;
        for (int s = 0; s < 7; s++)
        {
            if (!costumes[s]) continue;
            char* part = *(char**)(parts + 8 + s * 4);
            if (part && *(uint32_t*)(part + 0x10) != costumes[s]) return true;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}

// Puts the server's costumes on a bot. Empty slots keep what the client gave the actor, and a part made
// for the other gender is dropped by the client. A respawn or a reused actor that went back to other
// clothes gets dressed again
void DressBot(RosterBot& b)
{
    const BotKit* k = KitOf(b.lo);
    if (!b.actor || !k) return;
    bool any = false;
    for (int s = 0; s < 7; s++) if (k->costumes[s]) any = true;
    if (!any) return;
    bool same = b.dressedOn == b.actor && !memcmp(b.dressed, k->costumes, sizeof(b.dressed));
    bool redress = same && WearsOther(b.actor, k->costumes);
    if (same && !redress) return;
    b.dressedOn = b.actor;
    memcpy(b.dressed, k->costumes, sizeof(b.dressed));

    int set = 0, missing = 0;
    __try
    {
        void* parts = *(void**)((char*)b.actor + OFF_ACTOR_COSTUMES);
        if (!parts) { BOT_LOG("bot %u has no costume parts", b.lo); return; }
        for (int s = 0; s < 7; s++)
        {
            if (!k->costumes[s]) continue;
            void* item = MakeCostume(k->costumes[s]);
            if (!item) { missing++; continue; }
            ((void (__cdecl*)(void*, int, void*, int))ADDR_SET_COSTUME)(b.actor, s, item, 1);
            set++;
        }
        if (set) ((void (__fastcall*)(void*))ADDR_BUILD_COSTUMES)(parts);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { BOT_LOG("dressing bot %u failed", b.lo); return; }
    BOT_LOG("bot %u %sdressed in %d costumes%s", b.lo, redress ? "re" : "", set, missing ? ", some items are unknown to the client" : "");
}

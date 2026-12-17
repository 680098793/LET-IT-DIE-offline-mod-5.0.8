// Minimal UE3 bridge for LET IT DIE 5.0.1. All offsets were found with Ghidra.
//   ProcessEvent    = base + 0x10E770  void(UObject* this, UFunction* fn, void* parms, void* unused)
//   ProcessInternal = base + 0x10EC70  void(UObject* this, FFrame& stack, void* result) - runs EVERY script
//                     function body (CallFunction calls it directly for script->script calls).
//   FString::op=    = base + 0x019850  FString* (FString* dst, const FString* src)   (engine allocator)
//   GNames          = base + 0x2949C98 TArray<FNameEntry*>; entry name @+0x14, flags @+0x08 (bit0 = wide)
//   UObject         : Index @+0x38, Outer @+0x40, Name(FName idx,num) @+0x48, Class @+0x50
//   UField::Next @+0x60; UStruct::Children @+0x80; UProperty::Flags @+0x70, Offset @+0x94
//   FFrame          : Node(UFunction*) @+0x14, Object @+0x1C, Code @+0x24, Locals @+0x2C
//
// Script calls we make must run on the game thread: requests are queued and executed from inside the
// player's PlayerTick event (ProcessEvent hook), so they never run inside teardown/GC-adjacent events. The
// live GameInfo/UserData are reached from that PlayerController (WorldInfo.Game.mUserData), not by scanning.
//
// Cheats (skip a decrement-only script function when it acts for the local player):
//   durability: BrgCommonPawn_CustomChara.{Weapon,WeaponShot,Armor}DurabilityDown  (owner = this.mPawn)
//   ammo:       BrgWeapon_*.BulletConsumption (9 overrides, void, no parms)          (owner = this.mOwnerPawn)
//   stamina:    BrgPawn_CustomCharaPlayer.StaminaConsumption                         (owner = this)
// Repairs (PartDurabilityRecovery*), reloads, pickups and swaps are untouched.
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <vector>
#include <fstream>

#include "MinHook.h"
#include "compat_gcc.h"
#include "settings.h"
#include "seh_ops.h"
#include "ue3.h"
#include "savequeue.h"

namespace {
    constexpr uintptr_t RVA_PROCESSEVENT = 0x10F340;   // 5.0.8
    constexpr uintptr_t RVA_PROCESSINTERNAL = 0x10F840;   // 5.0.8
    constexpr uintptr_t RVA_FSTRING_ASSIGN = 0x19B80;   // 5.0.8
    constexpr uintptr_t RVA_GNAMES = 0x292DF18;   // 5.0.8
    constexpr int OFF_INDEX = 0x38, OFF_OUTER = 0x40, OFF_NAME = 0x48, OFF_CLASS = 0x50;
    constexpr int OFF_PROP_OFFSET = 0x94;
    constexpr int FR_NODE = 0x14;
    constexpr size_t kParmBytes = 512;    // ProcessEvent copies ParmsSize bytes in AND back out: never undersize
    constexpr int kMaxWorldResolves = 10;
    // Native save-store soul record (static object). The stat-distribute check (FUN_141366480 -> FUN_14133f7c0)
    // takes its Bloodnium pool from soul+0xB4 plus the current chara record +0x5C, and spends from those - not
    // from the BrgUserData object the UI reads. So a UI-side SetUserBloodnium alone crashes the level-up.
    constexpr uintptr_t RVA_NATIVE_SOUL = 0xF875B90;   // 5.0.8
    constexpr int OFF_SOUL_FREE_MONEY = 0x04;   // save-store soul: carried Kill Coins (native checks use this)
    constexpr int OFF_SOUL_SPIRIT = 0x10;       // carried SPLithium
    constexpr int OFF_SOUL_TDM = 0x28;          // TDM points
    constexpr int OFF_SOUL_BLOODNIUM = 0xAC;
    constexpr int OFF_SOUL_REPLICA_BLOODNIUM = 0xB0;   // -1, or a cap the spend path clamps to (>= the pool)
    constexpr int OFF_SOUL_RECYCLE = 0xA8;               // recycle points (save-store soul record)
    constexpr DWORD kExpectedPeTimestamp = 0x6B199808;   // 5.0.8 // the 5.0.1 build these offsets were taken from

    bool IsExpectedBuild() {
        uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
        auto dos = (IMAGE_DOS_HEADER*)base;
        auto nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
        return nt->FileHeader.TimeDateStamp == kExpectedPeTimestamp;
    }
    constexpr DWORD kNoTickFallbackMs = 10000;

    using PE_t = void(__fastcall*)(void*, void*, void*, void*);
    using PI_t = void(__fastcall*)(void*, void*, void*);
    struct FString { const wchar_t* Data; int Num; int Max; };
    using FStrAssign_t = FString*(__fastcall*)(FString*, const FString*);
    struct TArrayRaw { void** Data; int Num; int Max; };

    PE_t oProcessEvent = nullptr;
    PI_t oProcessInternal = nullptr;
    FStrAssign_t FStringAssign = nullptr;
    uintptr_t gBase = 0;
    TArrayRaw* gObjects = nullptr;
    DWORD gInstallTick = 0;

    // ---- requests (game thread) ----
    enum Kind { PART_EQUIP, ADD_CURRENCY, MUSH_APPLY, MUSH_DEBUG, MUSH_RAW, MUSH_APPLY_ALL };
    struct Request { Kind kind; std::wstring a, b; int n; int amount; };
    std::mutex gMu;
    std::deque<Request> gQueue;
    std::atomic<bool> gHaveWork{ false };       // queue non-empty or resolve pending: checked before any lock
    thread_local bool tInPump = false;

    std::mutex gStatusMu;
    std::string gStatus = "UE3 桥接：未安装";
    void SetStatus(const char* fmt, ...) {
        char b[512];
        va_list ap; va_start(ap, fmt); _vsnprintf_s(b, sizeof b, _TRUNCATE, fmt, ap); va_end(ap);
        std::lock_guard<std::mutex> lk(gStatusMu);
        gStatus = b;
    }

    // ---- resolved targets ----
    struct Fn { uintptr_t ptr; int cheat; };
    Fn gCheatFns[32];
    int gCheatFnCount = 0;
    // ---- mushrooms ----
    struct MushRow {
        std::wstring msrid, name, pefcid, nefcid;
        bool eaten = false, beaten = false, checked = false, haveRow = false;
    };
    std::mutex gMushMu;
    std::vector<MushRow> gMushRows;
    std::atomic<bool> gMushBuilt{ false };
    std::atomic<DWORD> gMushNextTry{ 0 };
    std::atomic<bool> gMushAutoDone{ false };
    std::atomic<bool> gMushInfArm{ false };
    std::vector<std::wstring> gMushApplyList, gMushInfList, gMushEnhList;
    std::atomic<int> gMushApplied{ 0 };
    std::atomic<int> gMushKeepHits{ 0 };
    uintptr_t gFnMushBookList = 0, gFnGetMushroom = 0, gFnEatMushEfc = 0, gFnMushKeepTime = 0, gFnMushEatInfo = 0;
    uintptr_t gFnApplyDebugMush = 0;
    uintptr_t gFnDecAil = 0;
    uintptr_t gFnAddStatus = 0;
    uintptr_t gFnUpdStatus = 0;
    int gNameUpdStatus = -1;
    int gNameAddStatus = -1;
    int gNameDecAil = -1;
    uintptr_t gFnMushEfcValKeep = 0;
    uintptr_t gFnGetMushEfcDef = 0;
    int gNameGetMushEfcDef = -1;
    int gNameMushEfcValKeep = -1;
    uintptr_t gDbInstance = 0;
    int gNameMushBookList = -1, gNameGetMushroom = -1, gNameEatMushEfc = -1, gNameMushKeepTime = -1, gNameMushEatInfo = -1;
    int gNameApplyDebugMush = -1;
    int gMushEatRank = -1, gMushKeepRank = -1;
    uintptr_t gFnMushName = 0, gUIUtility = 0;
    int gNameMushName = -1;
    uintptr_t FindInstance(const char* prefix);

    // ---- skill stickers (equip list) ----
    uintptr_t gFnPsSkillCount = 0, gFnPsSkill = 0, gFnEqSkillCount = 0, gFnEqSkill = 0;
    int gNamePsSkillCount = -1, gNamePsSkill = -1, gNameEqSkillCount = -1, gNameEqSkill = -1;
    uintptr_t gFnSkillName = 0;
    int gNameSkillName = -1;
    uintptr_t gFnAtkPower = 0, gFnDefPower = 0, gFnAtkRate = 0, gFnEquipAddHp = 0;
    uintptr_t gFnFinalStatusUpdate = 0, gFnBodyStatusUpdate = 0, gFnApplySticker = 0;
    int gNameApplySticker = -1;
    uintptr_t gFnGetSkill = 0;
    int gNameGetSkill = -1;
    // --- extra stickers: make the extra list visible to real-equipment queries too ---
    // 5.0.8 BrgUserData vtable slots used by the native/script equipment getters:
    //   +0x6C0 int GetEqSkillCount(self, cindex)          (RVA 0x1535750)
    //   +0x6C8 int GetEqSkill(self, index, skl*, cindex)  (RVA 0x15356D0)  skl = BrgDbEqSkill {FString Mid@0; int mSlot@16; float x,y,rot@20..31}
    //   +0x6E0 int ContainEqSkillType(self, FString* type, cindex) (RVA 0x152E0C0)
    constexpr uintptr_t RVA_UD_EQSKILL_COUNT = 0x1535750;
    constexpr uintptr_t RVA_UD_EQSKILL_GET = 0x15356D0;
    constexpr uintptr_t RVA_UD_CONTAIN_EQSKILL_TYPE = 0x152E0C0;
    // 5.0.8 BrgCommonPawn_CustomCharaNative::GetEquipLimitParamRate_DbSkillArray core (called by the
    // _DbChara / _DbEqSkillArray / GetEquipLimitParamRate variants as well):
    //   float __fastcall f(const FString* Lvllmttp, const TArray<BrgDbSkill>* SkillArray)
    // This is the single choke point that turns the discount sticker types (SKLTP_DISCOUNT_*) into the
    // equipment-requirement rate used by the item detail screen. The real-equipment wrappers only pass
    // BrgDbEqSkill[7], so the extras must be appended here too.
    constexpr uintptr_t RVA_DB_SKILL_ARRAY = 0xFA4F70;
    // 5.0.8 death-proof / native "record has skill type" chain:
    //   vtable+0x1130 (RVA 0x1533C80) returns the current fighter's 0x220-byte skill record;
    //   0xFD0120(record, FString* type) checks whether the record's real EqSkill[7] (+0x84/+0x8C) has that SKLTP type.
    //   The fatal-damage helper at 0xFCFF80 checks SKLTP_DEATH_PROOF / SKLTP_DEFUP_DEATH_PROOF through 0xFD0120 directly
    //   (bypassing the BrgUserData vtable hook), then consumes one charge from record+0x60.
    constexpr uintptr_t RVA_UD_GET_CURRENT_RECORD = 0x1533C80;
    constexpr uintptr_t RVA_RECORD_HAS_SKILL_TYPE = 0xFD0120;
    uintptr_t gFnGetSkillArray = 0;        // BrgCommonPawn_CustomChara.GetSkillArray (script UFunction)
    uintptr_t gFnCheckEatCancel = 0;       // BrgPlayerCtrl_CustomChara.CheckEatConsumeCancel (anti-msr sticker check)
    uintptr_t gFnPlayerIsEnableEqSkill = 0;// BrgPawn_CustomCharaPlayer.IsEnableEqSkill (loops equipped stickers)
    uintptr_t gFnDeletePossessionMaterial = 0; // BrgUIMenu_PartShop.DeletePossessionMaterial (R&D material deduction path)
    std::atomic<bool> gRdNoConsume{ false };
    void LogRdGuard(const char* msg);
    std::wstring ReadRdItemId(uintptr_t fstrAddr);
    // Opening logos: BrgUIMenu_OpeningLogo (UE / GOE / GhM sequence, unskippable by input) has bool mEnd at +0xB0.
    // Setting it ends the whole logo menu early when skip_intro is on.
    int gNameLogoTick = -1, gNameLogoStart = -1, gNameLogoCheckEnd = -1, gNameLogoResume = -1;
    constexpr int OFF_OPENING_LOGO_END = 0xB0;
    std::atomic<int> gLogoSkipLogged{ 0 };
    uintptr_t gExtraUd = 0;                // live BrgUserData instance
    uintptr_t gPlayerRecord = 0;           // current fighter skill record (captured from vtable+0x1130 when self==gExtraUd)
    bool gExtraFixResolved = false;
    bool gExtraHooksOk = false;
    std::wstring gSkExtraTypes[256];       // mType of each cached extra skill (SKLTP_*)
    // 0 = untouched, 1 = GetSkillArray, 2 = CheckEatConsumeCancel, 3 = BrgPawn_CustomCharaPlayer.IsEnableEqSkill.
    // Only these known consumers may see the extra entries through the equipment getters; UI grids and everything
    // else keep seeing the real <=9 slots.
    thread_local int tEqMode = 0;
    typedef int(__fastcall* UdEqCount_t)(void*, int);
    typedef int(__fastcall* UdEqGet_t)(void*, int, void*, int);
    typedef int(__fastcall* UdContainType_t)(void*, void*, int);
    UdEqCount_t oUdEqCount = nullptr;
    UdEqGet_t oUdEqGet = nullptr;
    UdContainType_t oUdContainType = nullptr;
    typedef float(__fastcall* DbSkillArray_t)(void*, void*);
    DbSkillArray_t oDbSkillArray = nullptr;
    typedef void* (__fastcall* UdGetRecord_t)(void*);
    typedef int (__fastcall* RecordHasType_t)(void*, void*);
    UdGetRecord_t oUdGetRecord = nullptr;
    RecordHasType_t oRecordHasType = nullptr;
    void LogExtraFix(const char* msg);
    int __fastcall hkUdEqCount(void* self, int cindex);
    int __fastcall hkUdEqGet(void* self, int index, void* out, int cindex);
    int __fastcall hkUdContainType(void* self, void* typeFstr, int cindex);
    float __fastcall hkDbSkillArray(void* lvllmttp, void* skillArray);
    void* __fastcall hkUdGetRecord(void* self);
    int __fastcall hkRecordHasType(void* record, void* typeFstr);
    void ResolveExtraFix();
    alignas(16) unsigned char gSkExtra[256 * 196];
    alignas(16) unsigned char gSkBase[9 * 196];
    int gSkBaseCount = 0;
    int gSkExtraCount = 0;
    std::wstring gSkExtraIds[256];
    std::wstring gSkBaseIds[9];
    int gMushApplyIdx = 0;
    uintptr_t gFastPawn = 0;
    uintptr_t gPawnClass = 0;
    std::atomic<int> gMushAppliedEffects{ 0 };
    std::wstring gMushLastCsv;
    std::atomic<DWORD> gMushWatchAt{ 0 };
    uintptr_t gEfcDumpPawn = 0;
    DWORD gEfcDumpAt = 0;
    int gEfcDumpLeft = 0;
    uintptr_t gLastPawn = 0;
    typedef void (__fastcall* NativeFn3)(void*, void*, void*);
    void __fastcall hkNativeStatus(void*, void*, void*);
    NativeFn3 oNativeStatus = nullptr;
    bool gNativeStatusHooked = false;
    struct TraceFn { uintptr_t ptr; int nidx; };
    TraceFn gTraceFns[32]; int gTraceFnCount = 0; bool gTraceBuilt = false;
    alignas(16) unsigned char gSkDupBuf[256 * 196];
    int gSkDupTotal = 0;
    std::atomic<bool> gSkDupDirty{ true };
    std::vector<std::wstring> gSkExtraTypeSet;   // unique SKLTP_* types (fast membership test in combat)
    int gTraceNameIds[10] = { -1,-1,-1,-1,-1,-1,-1,-1,-1,-1 };
    const char* kTraceNames[10] = { "FinalStatusUpdate","BodyStatusUpdate","GetSkillStatus","GetSkillArray",
                                    "CalcTotalAddStatus","ApplyStickerToPawn","ApplyDebugPresentSkillSticker",
                                    "GetEqSkill","GetPsSkill","GetEqSkillCount" };
    std::atomic<bool> gStkAutoDone{ false };
    int gNameFinalStatusUpdate = -1, gNameBodyStatusUpdate = -1;
    int gHpBase = 0;   // original MaxHP int, captured once
    int gNameAtkPower = -1, gNameDefPower = -1, gNameAtkRate = -1, gNameEquipAddHp = -1;
    struct SklEntry { std::wstring id; int slot; float x, y, rot; };
    std::mutex gSklMu;
    std::vector<SklEntry> gSklList;
    std::atomic<bool> gSklOverride{ false };
    struct StickerRow { std::wstring id; std::wstring name; bool equipped; };
    std::mutex gSklCacheMu;
    std::vector<StickerRow> gSklCache;
    std::atomic<bool> gSklCacheWanted{ false };   // set by UI/RPC; consumed on the game thread pump
    std::atomic<bool> gSklCacheBuilt{ false };     // true once owned stickers + localized names were preloaded
    uintptr_t gFnPartEquip = 0;

    // ---- currencies: BrgUserData natives (they write the game's own user-data store, so changes are saved) ----
    // Each add = Get current -> clamp(current + amount, 0, limit) -> Set. Carried Kill Coins/SPLithium use the
    // per-fighter Add*/Get* natives with cindex = -1 (current fighter).
    struct CurrencySpec {
        const char* label;
        const char* getFn;       // int Get...([optional int cindex])
        const char* setFn;       // bool Set...(int value [, optional int cindex])   (or Add... when isAdd)
        const char* limitFn;     // int Get...Limit()   (nullptr: fixed cap below)
        int fixedCap;
        bool perFighter;         // takes optional cindex (= -1)
        bool isAdd;              // setFn adds a delta instead of setting a value
    };
    const CurrencySpec kCurrencies[ue3::CUR_COUNT] = {
        { "击杀币",     "GetMoney",         "AddMoney",         nullptr,              0,        true,  true  },
        { "SPLithium",      "GetSpirit",        "AddSpirit",        nullptr,              0,        true,  true  },
        { "银行资金",     "GetSafeMoney",     "SetSafeMoney",     "GetSafeLimit",       0,        false, false },
        { "SPLithium 储罐", "GetSafeSpirit",    "SetSafeSpirit",    "GetSpiritTankLimit", 0,        false, false },
        { "血晶",      "GetUserBloodnium", "SetUserBloodnium", "GetBloodniumLimit",  999999,   false, false },
        { "TDM 点数",     "GetTdmPoint",      "SetTdmPoint",      nullptr,              99999999, false, false },
        { "回收点数",     "GetRecyclePoint",   nullptr,            "GetRecyclePointLimit", 0,      false, false },
    };
    struct CurrencyFns { uintptr_t get, set, limit; };
    CurrencyFns gCurFns[ue3::CUR_COUNT] = {};
    int gCurNameIds[ue3::CUR_COUNT][3];
    const char* CurFnName(int c, int f) {
        const CurrencySpec& cs = kCurrencies[c];
        return f == 0 ? cs.getFn : f == 1 ? cs.setFn : cs.limitFn;
    }
    int gOffCommonPawnPawn = -1;       // BrgCommonPawn_CustomChara.mPawn
    int gOffWeaponOwnerPawn = -1;      // BrgWeapon_Base.mOwnerPawn
    int gOffWorldInfo = -1;            // Actor.WorldInfo
    int gOffGame = -1;                 // WorldInfo.Game
    int gOffUserData = -1;             // BrgGameInfo.mUserData
    int gOffRecycleUd = -1;            // BrgUserData.mRecycle_point
    int gOffRecycleBase = -1;          // BrgGameBase.mRecycle_point
    int gOffDeadCancel = -1;           // BrgGameInfo.mbDeadInfoOutputCancel (bitfield: whole DWORD restored)
    int gNamePlayerTick = -1;
    std::atomic<bool> gResolved{ false };      // every cheat target found
    std::atomic<bool> gScanned{ false };       // at least one full pass done (request functions usable)
    std::atomic<bool> gGaveUp{ false };        // targets missing after kMaxWorldResolves in-world passes
    std::atomic<bool> gTickSeen{ false };      // PlayerTick observed through ProcessEvent
    DWORD gNextResolveTick = 0;
    std::atomic<uintptr_t> gPlayerClass{ 0 };
    std::uintptr_t gLastUd = 0;   // last BrgUserData used by a currency op (diagnostics)

    // ---- cheats ----
    std::atomic<int> gCheatMask{ 0 };
    std::atomic<int> gBlocked[3]{};    // dur, ammo, stamina
    std::atomic<bool> gFaulted{ false };

    // ---- SEH-safe reads ----
    bool ReadPtr(uintptr_t a, uintptr_t* out) { return SehRun(0, a, 0, 0, 0, out, 0); }
    bool ReadI32(uintptr_t a, int* out)       { return SehRun(1, a, 0, 0, 0, out, 0); }
    bool WriteI32(uintptr_t a, int v)         { return SehRun(2, a, (uintptr_t)v, 0, 0, nullptr, 0); }

    void EnsureBase() { if (!gBase) gBase = (uintptr_t)GetModuleHandleW(nullptr); }
    TArrayRaw* GNames() { EnsureBase(); return (TArrayRaw*)(gBase + RVA_GNAMES); }

    bool NameOf(int idx, char* buf, size_t cap) {
        TArrayRaw* gn = GNames();
        if (idx < 0 || idx >= gn->Num) return false;
        uintptr_t e = 0;
        if (!ReadPtr((uintptr_t)gn->Data + (uintptr_t)idx * 8, &e) || !e) return false;
        int flags = 0; if (!ReadI32(e + 8, &flags)) return false;
        return SehRun(3, e, (uintptr_t)flags, 0, 0, buf, cap);
    }
    bool ObjName(uintptr_t obj, char* buf, size_t cap) {
        int idx = 0; if (!obj || !ReadI32(obj + OFF_NAME, &idx)) return false;
        return NameOf(idx, buf, cap);
    }
    bool ClassName(uintptr_t obj, char* buf, size_t cap) {
        uintptr_t c = 0; if (!ReadPtr(obj + OFF_CLASS, &c) || !c) return false;
        return ObjName(c, buf, cap);
    }
    bool OuterName(uintptr_t obj, char* buf, size_t cap) {
        uintptr_t o = 0; if (!ReadPtr(obj + OFF_OUTER, &o) || !o) return false;
        return ObjName(o, buf, cap);
    }

    TArrayRaw* FindGObjects() {
        EnsureBase();
        auto dos = (IMAGE_DOS_HEADER*)gBase;
        auto nt = (IMAGE_NT_HEADERS64*)(gBase + dos->e_lfanew);
        auto sec = IMAGE_FIRST_SECTION(nt);
        for (int s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++sec) {
            if (!(sec->Characteristics & IMAGE_SCN_MEM_WRITE)) continue;
            uintptr_t lo = gBase + sec->VirtualAddress, hi = lo + sec->Misc.VirtualSize;
            for (uintptr_t a = lo; a + 16 <= hi; a += 8) {
                if (a == gBase + RVA_GNAMES) continue;
                uintptr_t data = 0; int num = 0, max = 0;
                if (!ReadPtr(a, &data) || !ReadI32(a + 8, &num) || !ReadI32(a + 12, &max)) continue;
                if (!data || num < 20000 || num > 5000000 || max < num || max > 8000000) continue;
                int good = 0, checked = 0;
                for (int i = 0; i < 64 && checked < 24; ++i) {
                    uintptr_t o = 0; if (!ReadPtr(data + (uintptr_t)i * 8, &o)) { good = -1000; break; }
                    if (!o) continue;
                    ++checked;
                    int idx = -1; if (ReadI32(o + OFF_INDEX, &idx) && idx == i) ++good;
                }
                if (checked >= 10 && good == checked) return (TArrayRaw*)a;
            }
        }
        return nullptr;
    }
    bool EnsureObjects() { if (!gObjects) gObjects = FindGObjects(); return gObjects != nullptr; }

    // FName indices of the names we care about (one GNames pass instead of decoding every object's name).
    enum NameId { N_WeaponDur, N_WeaponShotDur, N_ArmorDur, N_BulletCons, N_StaminaCons, N_DebugPartEquip,
                  N_mPawn, N_mOwnerPawn, N_WorldInfo, N_Game, N_mUserData,
                  N_mbDeadInfoOutputCancel, N_PlayerTick, N_mRecyclePoint, N_COUNT };
    const char* kNames[N_COUNT] = { "WeaponDurabilityDown", "WeaponShotDurabilityDown", "ArmorDurabilityDown",
                                    "BulletConsumption", "StaminaConsumption", "DebugPartEquip",
                                    "mPawn", "mOwnerPawn", "WorldInfo", "Game", "mUserData",
                                    "mbDeadInfoOutputCancel", "PlayerTick", "mRecycle_point" };
    int gNameIds[N_COUNT] = { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };

    // Property offsets: exact declaring class preferred; a same-family parent class is accepted as a fallback
    // (an inherited property keeps the parent's offset).
    struct PropSpec { NameId id; const char* outer; const char* family; int* out; };
    const PropSpec kProps[] = {
        { N_mPawn,      "BrgCommonPawn_CustomChara", "BrgCommonPawn", &gOffCommonPawnPawn },
        { N_mOwnerPawn, "BrgWeapon_Base",            "BrgWeapon",     &gOffWeaponOwnerPawn },
        { N_WorldInfo,  "Actor",                     nullptr,         &gOffWorldInfo },
        { N_Game,       "WorldInfo",                 nullptr,         &gOffGame },
        { N_mUserData,  "BrgGameInfo",               "BrgGameInfo",   &gOffUserData },
        { N_mbDeadInfoOutputCancel, "BrgGameInfo",   "BrgGameInfo",   &gOffDeadCancel },
        { N_mRecyclePoint, "BrgUserData", "BrgUserData", &gOffRecycleUd },
        { N_mRecyclePoint, "BrgGameBase", "BrgGameBase", &gOffRecycleBase },
    };

    // Single pass over GNames + GObjects on the game thread. In-world passes are capped (kMaxWorldResolves)
    // so a target that does not exist in this build cannot cause periodic hitches for the whole session.
    int MushOuterRank(const char* o) {
        if (!strcmp(o, "BrgPawn_CustomCharaPlayer")) return 4;
        if (!strcmp(o, "BrgPawn_CustomCharaAI")) return 3;
        if (!strcmp(o, "BrgCommonPawn_CustomChara")) return 2;
        if (!strcmp(o, "BrgPawn_Base")) return 1;
        return 0;
    }

    // ---- native UFunction.Func hook (DecTimeStatusAilmentByType) ----
    std::string WideToUtf8(const std::wstring& w);
    uintptr_t gOrigDecAilNative = 0;
    bool gDecAilNativePatched = false;
    static void __fastcall HkDecAilNative(void* obj, void* stack, void* res) {
        uintptr_t lc = 0; ReadPtr((uintptr_t)stack + 0x2C, &lc);
        std::ofstream af(WideToUtf8(settings::ModDir()) + "\\native_trace.log", std::ios::app);
        af << GetTickCount() << " decAilN self=" << std::hex << (unsigned long long)(uintptr_t)obj << std::dec << " :";
        if (lc) for (int k = 0; k < 64; k += 4) { char hb[12]; snprintf(hb, sizeof hb, " %08X", *(unsigned*)(lc + k)); af << hb; }
        af << "\n";
        if (gOrigDecAilNative) ((void(*)(void*, void*, void*))gOrigDecAilNative)(obj, stack, res);
    }
    static void PatchDecAilNativeIfNative() {
        if (gDecAilNativePatched || !gFnDecAil) return;
        uintptr_t fn = 0; ReadPtr(gFnDecAil + 0xF0, &fn);
        if (!fn) return;
        if (gBase && fn == gBase + 0x10EDB0) return;
        gOrigDecAilNative = fn;
        void* p = (void*)&HkDecAilNative;
        SIZE_T wr = 0;
        if (WriteProcessMemory(GetCurrentProcess(), (LPVOID)(gFnDecAil + 0xF0), &p, 8, &wr)) gDecAilNativePatched = true;
        std::ofstream rf(WideToUtf8(settings::ModDir()) + "\\native_trace.log", std::ios::app);
        rf << GetTickCount() << " patch decAil func=" << std::hex << (unsigned long long)fn << " -> " << (unsigned long long)(uintptr_t)p << " wr=" << std::dec << wr << "\n";
    }

    void LogExtraFix(const char* msg) {
        std::ofstream lf(WideToUtf8(settings::ModDir()) + "\\sk_extra_fix.log", std::ios::app);
        lf << GetTickCount() << " " << msg << "\n";
    }
    void ResolveExtraFix() {
        if (gExtraFixResolved) return;
        if (!EnsureObjects()) return;
        if (!gExtraUd) {
            // The live BrgUserData is the non-Default__ instance (same lookup the sticker list already uses).
            gExtraUd = FindInstance("BrgUserData");
        }
        if (!gFnGetSkillArray || !gFnCheckEatCancel || !gFnPlayerIsEnableEqSkill || !gFnDeletePossessionMaterial) {
            for (int i = 0; i < gObjects->Num; ++i) {
                uintptr_t o = 0;
                if (!ReadPtr((uintptr_t)gObjects->Data + (uintptr_t)i * 8, &o) || !o) continue;
                char cn[96], on[96], fn[96];
                if (!ClassName(o, cn, sizeof cn) || strcmp(cn, "Function")) continue;
                if (!ObjName(o, fn, sizeof fn)) continue;
                if (!OuterName(o, on, sizeof on)) continue;
                if (!strcmp(fn, "GetSkillArray") && !strcmp(on, "BrgCommonPawn_CustomChara")) gFnGetSkillArray = o;
                else if (!strcmp(fn, "CheckEatConsumeCancel") && !strcmp(on, "BrgPlayerCtrl_CustomChara")) gFnCheckEatCancel = o;
                else if (!strcmp(fn, "IsEnableEqSkill") && !strcmp(on, "BrgPawn_CustomCharaPlayer")) gFnPlayerIsEnableEqSkill = o;
                else if (!strcmp(fn, "DeletePossessionMaterial") && !strcmp(on, "BrgUIMenu_PartShop")) gFnDeletePossessionMaterial = o;
            }
        }
        if (gFnGetSkillArray && gExtraUd && gFnDeletePossessionMaterial) {
            gExtraFixResolved = true;
            char b[256];
            snprintf(b, sizeof b, "resolved ud=%p GetSkillArray=%p CheckEatCancel=%p PlayerIsEnableEqSkill=%p DeletePossessionMaterial=%p hooksOk=%d",
                     (void*)gExtraUd, (void*)gFnGetSkillArray, (void*)gFnCheckEatCancel, (void*)gFnPlayerIsEnableEqSkill,
                     (void*)gFnDeletePossessionMaterial, (int)gExtraHooksOk);
            LogExtraFix(b);
        }
    }

    void ResolveAll(bool inWorld) {
        static int worldAttempts = 0;
        static bool any = false;
        DWORD now = GetTickCount();
        if (any && (int)(now - gNextResolveTick) < 0) return;
        any = true;
        gNextResolveTick = now + 3000;
        if (inWorld && ++worldAttempts > kMaxWorldResolves) {
            gGaveUp = true;
            SetStatus("作弊不可用：未找到部分游戏函数（见 设置 > 诊断）");
            return;
        }
        if (!EnsureObjects()) { SetStatus("作弊：尚未找到 GObjects（重试中）"); return; }

        static bool curInit = false;
        if (!curInit) { for (auto& row : gCurNameIds) for (int& v : row) v = -1; curInit = true; }
        bool missing = false;
        for (int k = 0; k < N_COUNT; ++k) missing |= gNameIds[k] < 0;
        for (int c = 0; c < ue3::CUR_COUNT; ++c)
            for (int f = 0; f < 3; ++f) missing |= CurFnName(c, f) && gCurNameIds[c][f] < 0;
        if (missing) {
            TArrayRaw* gn = GNames();
            char nb[64];
            for (int i = 0; i < gn->Num; ++i) {
                if (!NameOf(i, nb, sizeof nb)) continue;
                {
                    static bool sAllNames = false;
                    static std::ofstream sAllFile;
                    if (!sAllNames) { sAllFile.open("lid_mod\\gnames_all.txt", std::ios::trunc); sAllNames = true; }
                    if (sAllFile) sAllFile << i << " " << nb << "\n";
                }
                if (strstr(nb, "Mushroom") || strstr(nb, "Mush")) {
                    static bool sNamesOnce = false;
                    if (!sNamesOnce) {
                        std::ofstream nf("lid_mod\\mush_names.txt", std::ios::trunc);
                        sNamesOnce = true;
                    }
                    std::ofstream nf("lid_mod\\mush_names.txt", std::ios::app);
                    nf << i << " " << nb << "\n";
                }
                for (int k = 0; k < N_COUNT; ++k) if (gNameIds[k] < 0 && !strcmp(nb, kNames[k])) gNameIds[k] = i;
                for (int c = 0; c < ue3::CUR_COUNT; ++c)
                    for (int f = 0; f < 3; ++f)
                        if (CurFnName(c, f) && gCurNameIds[c][f] < 0 && !strcmp(nb, CurFnName(c, f))) gCurNameIds[c][f] = i;
            }
        }
        if (gNameMushBookList < 0 || gNameGetMushroom < 0 || gNameEatMushEfc < 0 ||
            gNameMushKeepTime < 0 || gNameMushEatInfo < 0 || gNameLogoTick < 0 || gNameLogoCheckEnd < 0) {
            TArrayRaw* gn = GNames();
            char nb[64];
            for (int i = 0; i < gn->Num; ++i) {
                if (!NameOf(i, nb, sizeof nb)) continue;
                if (gNameMushBookList < 0 && !strcmp(nb, "GetMushroomBookList")) gNameMushBookList = i;
                else if (gNameGetMushroom < 0 && !strcmp(nb, "GetMushroom")) gNameGetMushroom = i;
                else if (gNameEatMushEfc < 0 && !strcmp(nb, "EatMushroomEffect")) gNameEatMushEfc = i;
                else if (gNameMushKeepTime < 0 && !strcmp(nb, "GetMushroomKeepTime")) gNameMushKeepTime = i;
                else if (gNameMushEatInfo < 0 && !strcmp(nb, "GetMushroomEatEfcInfo")) gNameMushEatInfo = i;
                else if (gNameApplyDebugMush < 0 && !strcmp(nb, "ApplyDebugPresentMushroom")) gNameApplyDebugMush = i;
                else if (gNameMushName < 0 && !strcmp(nb, "GetMushroomNameLocalizeText")) gNameMushName = i;
                else if (gNameDecAil < 0 && !strcmp(nb, "DecTimeStatusAilmentByType")) gNameDecAil = i;
                else if (gNameAddStatus < 0 && !strcmp(nb, "AddStatus")) gNameAddStatus = i;
                else if (gNameUpdStatus < 0 && !strcmp(nb, "UpdateStatusEffect")) gNameUpdStatus = i;
                else if (gNameMushEfcValKeep < 0 && !strcmp(nb, "GetMushroomEffectValueAndKeepTime")) gNameMushEfcValKeep = i;
                else if (gNameGetMushEfcDef < 0 && !strcmp(nb, "GetBrgDbMushroomEfcValue")) gNameGetMushEfcDef = i;
                else if (gNamePsSkillCount < 0 && !strcmp(nb, "GetPsSkillCount")) gNamePsSkillCount = i;
                else if (gNamePsSkill < 0 && !strcmp(nb, "GetPsSkill")) gNamePsSkill = i;
                else if (gNameEqSkillCount < 0 && !strcmp(nb, "GetEqSkillCount")) gNameEqSkillCount = i;
                else if (gNameEqSkill < 0 && !strcmp(nb, "GetEqSkill")) gNameEqSkill = i;
                else if (gNameSkillName < 0 && !strcmp(nb, "GetSkillNameLocalizeText")) gNameSkillName = i;
                else if (gNameAtkPower < 0 && !strcmp(nb, "GetAttackPower")) gNameAtkPower = i;
                else if (gNameDefPower < 0 && !strcmp(nb, "GetDefencePower")) gNameDefPower = i;
                else if (gNameAtkRate < 0 && !strcmp(nb, "GetAttackPowerAdjustRate")) gNameAtkRate = i;
                else if (gNameEquipAddHp < 0 && !strcmp(nb, "GetEquipAddHp")) gNameEquipAddHp = i;
                else if (gNameFinalStatusUpdate < 0 && !strcmp(nb, "FinalStatusUpdate")) gNameFinalStatusUpdate = i;
                else if (gNameBodyStatusUpdate < 0 && !strcmp(nb, "BodyStatusUpdate")) gNameBodyStatusUpdate = i;
                else if (gNameApplySticker < 0 && !strcmp(nb, "ApplyDebugPresentSkillSticker")) gNameApplySticker = i;
                else if (gNameGetSkill < 0 && !strcmp(nb, "GetSkill")) gNameGetSkill = i;
                if (gNameLogoTick < 0 && !strcmp(nb, "Tick")) gNameLogoTick = i;
                if (gNameLogoStart < 0 && !strcmp(nb, "StartOpeningLogo")) gNameLogoStart = i;
                if (gNameLogoCheckEnd < 0 && !strcmp(nb, "CheckEnd")) gNameLogoCheckEnd = i;
                if (gNameLogoResume < 0 && !strcmp(nb, "ResumeOpeningLogo")) gNameLogoResume = i;
                for (int t = 0; t < 10; ++t) if (gTraceNameIds[t] < 0 && !strcmp(nb, kTraceNames[t])) gTraceNameIds[t] = i;
            }
        }
        CurrencyFns cur[ue3::CUR_COUNT] = {};
        gNamePlayerTick = gNameIds[N_PlayerTick];

        Fn fns[32]; int nf = 0;
        uintptr_t partEquip = 0;
        int offs[6] = { -1, -1, -1, -1, -1, -1 };
        bool exact[6] = {};
        char cls[96], outer[96];
        for (int i = 0; i < gObjects->Num; ++i) {
            uintptr_t obj = 0;
            if (!ReadPtr((uintptr_t)gObjects->Data + (uintptr_t)i * 8, &obj) || !obj) continue;
            int nidx = -1; if (!ReadI32(obj + OFF_NAME, &nidx) || nidx < 0) continue;
            if (nidx == gNameMushBookList || nidx == gNameGetMushroom || nidx == gNameEatMushEfc ||
                nidx == gNameMushKeepTime || nidx == gNameMushEatInfo || nidx == gNameApplyDebugMush || nidx == gNameDecAil || nidx == gNameAddStatus || nidx == gNameUpdStatus ||
                nidx == gNameMushName || nidx == gNamePsSkillCount || nidx == gNamePsSkill ||
                nidx == gNameEqSkillCount || nidx == gNameEqSkill || nidx == gNameSkillName ||
                nidx == gNameAtkPower || nidx == gNameDefPower || nidx == gNameAtkRate ||
                nidx == gNameEquipAddHp || nidx == gNameFinalStatusUpdate || nidx == gNameBodyStatusUpdate || nidx == gNameApplySticker ||
                nidx == gNameGetSkill || nidx == gNameMushEfcValKeep || nidx == gNameGetMushEfcDef) {
                char mc[96], mo[96];
                if (ClassName(obj, mc, sizeof mc) && !strcmp(mc, "Function") && OuterName(obj, mo, sizeof mo)) {
                    if (nidx == gNameMushBookList && !strcmp(mo, "BrgUserData")) gFnMushBookList = obj;
                    else if (nidx == gNameMushEfcValKeep && !strcmp(mo, "BrgGame")) gFnMushEfcValKeep = obj;
                    else if (nidx == gNameGetMushEfcDef) gFnGetMushEfcDef = obj;
                    else if (nidx == gNameDecAil) gFnDecAil = obj;
                    if (nidx == gNameDecAil) PatchDecAilNativeIfNative();
                    else if (nidx == gNameAddStatus && !strcmp(mo, "BrgGame")) gFnAddStatus = obj;
                    else if (nidx == gNameUpdStatus && !strcmp(mo, "BrgGame")) gFnUpdStatus = obj;
                    else if (nidx == gNameGetMushroom && !strcmp(mo, "BrgDatabase")) gFnGetMushroom = obj;
                    else if (nidx == gNameEatMushEfc) {
                        int rk = MushOuterRank(mo);
                        if (rk > gMushEatRank) { gMushEatRank = rk; gFnEatMushEfc = obj; }
                    }
                    else if (nidx == gNameMushKeepTime) {
                        int rk = MushOuterRank(mo);
                        if (rk > gMushKeepRank) { gMushKeepRank = rk; gFnMushKeepTime = obj; }
                    }
                    else if (nidx == gNameMushEatInfo && !strcmp(mo, "BrgDatabase")) gFnMushEatInfo = obj;
                    else if (nidx == gNameApplyDebugMush && !strncmp(mo, "BrgGameInfo", 11)) gFnApplyDebugMush = obj;
                    else if (nidx == gNameMushName && !strcmp(mo, "BrgUI_Utility")) gFnMushName = obj;
                    else if (nidx == gNamePsSkillCount && !strcmp(mo, "BrgUserData")) gFnPsSkillCount = obj;
                    else if (nidx == gNamePsSkill && !strcmp(mo, "BrgUserData")) gFnPsSkill = obj;
                    else if (nidx == gNameEqSkillCount && !strcmp(mo, "BrgUserData")) gFnEqSkillCount = obj;
                    else if (nidx == gNameEqSkill && !strcmp(mo, "BrgUserData")) gFnEqSkill = obj;
                    else if (nidx == gNameSkillName && !strcmp(mo, "BrgUI_Utility")) gFnSkillName = obj;
                    else if (nidx == gNameAtkPower && !strcmp(mo, "BrgPawn_Base")) gFnAtkPower = obj;
                    else if (nidx == gNameDefPower && !strcmp(mo, "BrgPawn_Base")) gFnDefPower = obj;
                    else if (nidx == gNameAtkRate && !strcmp(mo, "BrgPawn_Base")) gFnAtkRate = obj;
                    else if (nidx == gNameEquipAddHp && !strcmp(mo, "BrgPawn_Base")) gFnEquipAddHp = obj;
                    else if (nidx == gNameFinalStatusUpdate) gFnFinalStatusUpdate = obj;
                    else if (nidx == gNameBodyStatusUpdate) gFnBodyStatusUpdate = obj;
                    else if (nidx == gNameApplySticker && !strcmp(mo, "BrgGameInfoNative")) gFnApplySticker = obj;
                    else if (nidx == gNameGetSkill && !strcmp(mo, "BrgDatabase")) gFnGetSkill = obj;
                }
                continue;
            }
            bool curHit = false;
            for (int c = 0; c < ue3::CUR_COUNT && !curHit; ++c)
                for (int f = 0; f < 3; ++f) curHit |= gCurNameIds[c][f] == nidx;
            if (curHit && ClassName(obj, cls, sizeof cls) && !strcmp(cls, "Function") &&
                OuterName(obj, outer, sizeof outer) && !strcmp(outer, "BrgUserData")) {
                for (int c = 0; c < ue3::CUR_COUNT; ++c) {
                    if (gCurNameIds[c][0] == nidx) cur[c].get = obj;
                    if (gCurNameIds[c][1] == nidx) cur[c].set = obj;
                    if (gCurNameIds[c][2] == nidx) cur[c].limit = obj;
                }
                continue;
            }
            int k = 0; for (; k < N_COUNT; ++k) if (gNameIds[k] == nidx) break;
            if (k == N_COUNT || k == N_PlayerTick) continue;
            if (!ClassName(obj, cls, sizeof cls) || !OuterName(obj, outer, sizeof outer)) continue;
            bool isFn = !strcmp(cls, "Function");
            if (!isFn && strstr(cls, "Property")) {
                for (int p = 0; p < 6; ++p) {
                    const PropSpec& ps = kProps[p];
                    if (ps.id != k) continue;
                    int off = -1; ReadI32(obj + OFF_PROP_OFFSET, &off);
                    if (!strcmp(outer, ps.outer)) { offs[p] = off; exact[p] = true; }
                    else if (!exact[p] && ps.family && !strncmp(outer, ps.family, strlen(ps.family))) offs[p] = off;
                }
                continue;
            }
            if (!isFn) continue;
            int cheat = 0;
            if ((k == N_WeaponDur || k == N_WeaponShotDur || k == N_ArmorDur) && !strcmp(outer, "BrgCommonPawn_CustomChara")) cheat = ue3::DURABILITY;
            else if (k == N_BulletCons && !strncmp(outer, "BrgWeapon_", 10)) cheat = ue3::AMMO;
            else if (k == N_StaminaCons && !strcmp(outer, "BrgPawn_CustomCharaPlayer")) cheat = ue3::STAMINA;
            else if (k == N_DebugPartEquip && !strcmp(outer, "BrgGameInfo")) partEquip = obj;
            if (cheat && nf < 32) fns[nf++] = { obj, cheat };
        }
        int dur = 0, ammo = 0, stam = 0;
        for (int i = 0; i < nf; ++i) { dur += fns[i].cheat == ue3::DURABILITY; ammo += fns[i].cheat == ue3::AMMO; stam += fns[i].cheat == ue3::STAMINA; }

        if (!gDbInstance) gDbInstance = FindInstance("BrgDatabase");
        // Publish: function table first, count last (the ProcessInternal hook reads count then entries).
        for (int i = 0; i < nf; ++i) gCheatFns[i] = fns[i];
        gCheatFnCount = nf;
        gFnPartEquip = partEquip;
        for (int c = 0; c < ue3::CUR_COUNT; ++c) gCurFns[c] = cur[c];
        for (int p = 0; p < 6; ++p) *kProps[p].out = offs[p];
        gScanned = true;
        ResolveExtraFix();
        if (!gTraceBuilt) {
            gTraceBuilt = true;
            for (int i = 0; i < gObjects->Num && gTraceFnCount < 32; ++i) {
                uintptr_t to = 0;
                if (!ReadPtr((uintptr_t)gObjects->Data + (uintptr_t)i * 8, &to) || !to) continue;
                int tn = -1;
                if (!ReadI32(to + OFF_NAME, &tn) || tn < 0) continue;
                int slot = -1;
                for (int t = 0; t < 10; ++t) if (gTraceNameIds[t] == tn) { slot = t; break; }
                if (slot < 0) continue;
                char tc[96];
                if (!ClassName(to, tc, sizeof tc) || strcmp(tc, "Function")) continue;
                gTraceFns[gTraceFnCount++] = { to, tn };
            }
            SetStatus("UE3：脚本函数追踪已建立 %d 个", gTraceFnCount);
        }
        bool ok = dur == 3 && ammo >= 1 && stam == 1 && gOffCommonPawnPawn > 0 && gOffWeaponOwnerPawn > 0;
        if (ok) gResolved = true;
        if (false && ok && !gNativeStatusHooked && gFnFinalStatusUpdate) {   // 5.0.8: GNatives base unverified
            int inat = 0;
            if (ReadI32((uintptr_t)gFnFinalStatusUpdate + 0xD8, &inat)) {
                int idx = inat & 0xFFFF;
                uintptr_t slot = gBase + 0x2761000 + (uintptr_t)idx * 8;
                void* target = *(void**)slot;
                if (target && MH_CreateHook(target, (LPVOID)&hkNativeStatus, (void**)&oNativeStatus) == MH_OK &&
                    MH_EnableHook(target) == MH_OK) {
                    gNativeStatusHooked = true;
                    SetStatus("UE3：native 表 hook 已安装 iNative=%d", idx);
                }
            }
        }
        SetStatus("作弊钩子%s：耐久 %d/3，弹药 %d 把枪，体力 %d/1",
                  ok ? "已挂载" : "不完整（重试中）", dur, ammo, stam);
    }

    bool IsPlayerPawn(uintptr_t p) {
        uintptr_t cls = 0;
        if (!p || !ReadPtr(p + OFF_CLASS, &cls) || !cls) return false;
        if (cls == gPlayerClass) return true;
        char c[96];
        if (ObjName(cls, c, sizeof c) && !strcmp(c, "BrgPawn_CustomCharaPlayer")) { gPlayerClass = cls; return true; }
        return false;
    }

    bool ActsForPlayer(int cheat, uintptr_t obj) {
        if (cheat == ue3::STAMINA) return IsPlayerPawn(obj);
        int off = cheat == ue3::DURABILITY ? gOffCommonPawnPawn : gOffWeaponOwnerPawn;
        uintptr_t owner = 0;
        return off > 0 && ReadPtr(obj + off, &owner) && IsPlayerPawn(owner);
    }

    std::string WideToUtf8(const std::wstring& w);
    bool ReadFStr(uintptr_t addr, std::wstring* out);
    void TraceScriptCall(int nidx, void* self) {
        static DWORD lastMs[10] = { 0 };
        int slot = -1;
        for (int k = 0; k < 10; ++k) if (gTraceNameIds[k] == nidx) { slot = k; break; }
        if (slot < 0) return;
        DWORD now = GetTickCount();
        if (now - lastMs[slot] < 300) return;
        lastMs[slot] = now;
        uintptr_t cls = self ? *(uintptr_t*)((uintptr_t)self + OFF_CLASS) : 0;
        char cn[96];
        std::ofstream lf(WideToUtf8(settings::ModDir()) + "\\skill_calls.log", std::ios::app);
        lf << now << " " << kTraceNames[slot] << " self=" << std::hex << (unsigned long long)(uintptr_t)self << std::dec
           << " cls=" << (cls && ClassName(cls, cn, sizeof cn) ? cn : "?") << "\n";
    }



    // --- VM opcode trace via code caves. CFG blocks indirect calls to unregistered thunks, so instead
    // of rewriting the dispatch table we patch the interpreter's `call [r14+rax*8]` sites to jump to
    // naked stubs that record (opcode, Code) with plain memory stores, then perform the original call.
    extern "C" {
        __attribute__((aligned(64))) unsigned long long gVmOpBuf[1 << 20];
        __attribute__((aligned(64))) unsigned long long gVmCodeBuf[1 << 20];
        unsigned gVmCount;
        int gVmEnabled;
        unsigned long long gVmContA, gVmContB;
    }
    static __attribute__((naked)) void VmStubA() {
        __asm__ __volatile__(
            "cmpb $0, gVmEnabled(%rip)\n\t"
            "je 1f\n\t"
            "push %rax\n\t"
            "push %rcx\n\t"
            "push %rdx\n\t"
            "push %r8\n\t"
            "push %r10\n\t"
            "push %r11\n\t"
            "mov gVmCount(%rip), %ecx\n\t"
            "mov 0x24(%rbx), %r10\n\t"
            "lea gVmOpBuf(%rip), %r11\n\t"
            "mov %rax, (%r11,%rcx,8)\n\t"
            "lea gVmCodeBuf(%rip), %r11\n\t"
            "mov %r10, (%r11,%rcx,8)\n\t"
            "inc %ecx\n\t"
            "mov %ecx, gVmCount(%rip)\n\t"
            "pop %r11\n\t"
            "pop %r10\n\t"
            "pop %r8\n\t"
            "pop %rdx\n\t"
            "pop %rcx\n\t"
            "pop %rax\n\t"
            "1:\n\t"
            "call *(%r14,%rax,8)\n\t"
            "mov 0x24(%rbx), %rax\n\t"
            "mov gVmContA(%rip), %r11\n\t"
            "jmp *%r11\n\t");
    }
    static __attribute__((naked)) void VmStubB() {
        __asm__ __volatile__(
            "cmpb $0, gVmEnabled(%rip)\n\t"
            "je 1f\n\t"
            "push %rax\n\t"
            "push %rcx\n\t"
            "push %rdx\n\t"
            "push %r8\n\t"
            "push %r10\n\t"
            "push %r11\n\t"
            "mov gVmCount(%rip), %ecx\n\t"
            "mov 0x24(%rbx), %r10\n\t"
            "lea gVmOpBuf(%rip), %r11\n\t"
            "mov %rax, (%r11,%rcx,8)\n\t"
            "lea gVmCodeBuf(%rip), %r11\n\t"
            "mov %r10, (%r11,%rcx,8)\n\t"
            "inc %ecx\n\t"
            "mov %ecx, gVmCount(%rip)\n\t"
            "pop %r11\n\t"
            "pop %r10\n\t"
            "pop %r8\n\t"
            "pop %rdx\n\t"
            "pop %rcx\n\t"
            "pop %rax\n\t"
            "1:\n\t"
            "call *(%r14,%rax,8)\n\t"
            "mov 0x24(%rbx), %rax\n\t"
            "mov gVmContB(%rip), %r11\n\t"
            "jmp *%r11\n\t");
    }
    bool InstallVmCodeHook() {
        gVmContA = gBase + 0x10EF24;
        gVmContB = gBase + 0x10EF4F;
        DWORD old = 0;
        if (!VirtualProtect((void*)(gBase + 0x10E000), 0x2000, PAGE_EXECUTE_READWRITE, &old)) return false;
        uintptr_t s1 = gBase + 0x10EF1C;
        uintptr_t s2 = gBase + 0x10EF47;
        int32_t r1 = (int32_t)((uintptr_t)&VmStubA - (s1 + 5));
        int32_t r2 = (int32_t)((uintptr_t)&VmStubB - (s2 + 5));
        *(unsigned char*)s1 = 0xE9; *(int32_t*)(s1 + 1) = r1;
        *(unsigned char*)s2 = 0xE9; *(int32_t*)(s2 + 1) = r2;
        VirtualProtect((void*)(gBase + 0x10E000), 0x2000, old, &old);
        return true;
    }
    void DumpVmTrace() {
        std::ofstream f(std::string(WideToUtf8(settings::ModDir()) + "\\vm_trace.txt"), std::ios::binary);
        unsigned n = gVmCount; if (n > (1u << 20)) n = 1u << 20;
        uintptr_t base = n ? gVmCodeBuf[0] : 0;
        for (unsigned i = 0; i < n; ++i) {
            uintptr_t code = gVmCodeBuf[i];
            f << i << " " << std::hex << gVmOpBuf[i] << " " << (code - base) << " ";
            unsigned char buf[16] = { 0 };
            SIZE_T got = 0;
            ReadProcessMemory(GetCurrentProcess(), (LPCVOID)code, buf, sizeof buf, &got);
            for (size_t k = 0; k < got; ++k) f << (int)buf[k] << " ";
            f << "\n";
        }
        f << "# total " << n << "\n";
    }

    // Lazy resolver for the R&D script gate: BrgUIMenu_PartShop functions may only be registered in
    // GObjects after the hub/R&D UI package loads, so ResolveExtraFix's early single pass can miss it.
    void ResolveRdScriptGate() {
        if (gFnDeletePossessionMaterial) return;
        static DWORD lastTry = 0;
        DWORD now = GetTickCount();
        if (now - lastTry < 500) return;
        lastTry = now;
        if (!EnsureObjects()) return;
        for (int i = 0; i < gObjects->Num; ++i) {
            uintptr_t o = 0;
            if (!ReadPtr((uintptr_t)gObjects->Data + (uintptr_t)i * 8, &o) || !o) continue;
            char cn[64], on[64], fn[64];
            if (!ClassName(o, cn, sizeof cn) || strcmp(cn, "Function")) continue;
            if (!ObjName(o, fn, sizeof fn) || strcmp(fn, "DeletePossessionMaterial")) continue;
            if (!OuterName(o, on, sizeof on) || strcmp(on, "BrgUIMenu_PartShop")) continue;
            gFnDeletePossessionMaterial = o;
            LogRdGuard("resolved gate: BrgUIMenu_PartShop.DeletePossessionMaterial (generic MateId/Num/lIndex deduction)");
            break;
        }
    }
    // Build the "real equipped stickers + extra stickers" scratch array once per cache change instead of
    // copying and de-duplicating up to 256 * 196 bytes on every GetSkillStatus call.
    void RebuildSkDupCache() {
        int total = 0;
        for (int i = 0; i < gSkBaseCount && total < 256; ++i)
            memcpy(gSkDupBuf + (size_t)(total++) * 196, gSkBase + (size_t)i * 196, 196);
        for (int e = 0; e < gSkExtraCount && total < 256; ++e) {
            bool dup = false;
            for (int i = 0; i < gSkBaseCount && !dup; ++i)
                if (gSkBaseIds[i] == gSkExtraIds[e]) dup = true;
            if (!dup)
                memcpy(gSkDupBuf + (size_t)(total++) * 196, gSkExtra + (size_t)e * 196, 196);
        }
        gSkDupTotal = total;
        gSkDupDirty.store(false, std::memory_order_relaxed);
    }
    void __fastcall hkProcessInternal(void* obj, void* stack, void* result) {
        // Hot path: only detect GetSkillStatus (needed for the runtime sticker override). All per-call
        // diagnostics that used to open/write skill_calls.log, skillarray.log, script_dump.*, keep.log,
        // updstatus.log, addstatus.log and ailment.log have been removed from ProcessInternal.
        bool gss = false;
        if (stack && gTraceFnCount) {
            uintptr_t tnode = *(uintptr_t*)((uintptr_t)stack + FR_NODE);
            for (int i = 0; i < gTraceFnCount; ++i) if (gTraceFns[i].ptr == tnode) {
                gss = (gTraceNameIds[2] == gTraceFns[i].nidx);
                break;
            }
        }
        if (gMushInfArm.load(std::memory_order_relaxed) && gFnMushKeepTime && stack) {
            uintptr_t node = *(uintptr_t*)((uintptr_t)stack + FR_NODE);
            if (node == gFnMushKeepTime) {
                gMushInfArm = false;
                if (result) *(float*)result = 1.0e6f;   // 1e9s * 60 overflows int32 frames; 1e6s is ~11.5 days
                ++gMushKeepHits;
                return;
            }
        }
        // R&D (Part Research) material deduction: the R&D UI deducts each required material from the
        // player's possession through the generic BrgUIMenu_PartShop.DeletePossessionMaterial(MateId,
        // Num, lIndex) script call. The material ID is a parameter, so this one gate covers every
        // weapon/blueprint recipe and every ITMT_* material without per-item hardcoding. Skipping the
        // whole function leaves the possession list unchanged while the R&D request still proceeds.
        if (gRdNoConsume.load(std::memory_order_relaxed) && !gFnDeletePossessionMaterial) ResolveRdScriptGate();
        if (gRdNoConsume.load(std::memory_order_relaxed) && stack && gFnDeletePossessionMaterial) {
            uintptr_t nodeRd = *(uintptr_t*)((uintptr_t)stack + FR_NODE);
            if (nodeRd == gFnDeletePossessionMaterial) {
                uintptr_t lcRd = 0; ReadPtr((uintptr_t)stack + 0x2C, &lcRd);
                std::wstring mateId; int mateNum = -1, mateIndex = -1;
                if (lcRd) {
                    mateId = ReadRdItemId(lcRd);
                    ReadI32(lcRd + 16, &mateNum);
                    ReadI32(lcRd + 20, &mateIndex);
                }
                char b[420];
                snprintf(b, sizeof b, "BLOCK generic material deduction: BrgUIMenu_PartShop.DeletePossessionMaterial self=%p mateId=%s num=%d lIndex=%d -> skipped, materials kept",
                         obj, WideToUtf8(mateId).c_str(), mateNum, mateIndex);
                LogRdGuard(b);
                return;
            }
        }
        int mask = gCheatMask.load(std::memory_order_relaxed);
        if (mask && !gFaulted.load(std::memory_order_relaxed)) {
            uintptr_t node = *(uintptr_t*)((uintptr_t)stack + FR_NODE);
            int n = gCheatFnCount;
            for (int i = 0; i < n; ++i) {
                if (gCheatFns[i].ptr != node) continue;
                int cheat = gCheatFns[i].cheat;
                if ((mask & cheat) && ActsForPlayer(cheat, (uintptr_t)obj)) {
                    ++gBlocked[cheat == ue3::DURABILITY ? 0 : cheat == ue3::AMMO ? 1 : 2];
                    return;                       // decrement-only void function: skipping it is a no-op
                }
                break;
            }
        }
        void* skData = nullptr; int skNum = 0, skMax = 0; bool skPatched = false; uintptr_t skLocals = 0;
        if (gss && stack && ReadPtr((uintptr_t)stack + 0x2C, &skLocals) && skLocals) {
            skData = *(void**)(skLocals + 1052);
            skNum = *(int*)(skLocals + 1060);
            skMax = *(int*)(skLocals + 1064);
            if (skData && skNum >= 1 && skNum <= 9 && gSkBaseCount > 0) {
                if (gSkDupDirty.load(std::memory_order_relaxed)) RebuildSkDupCache();
                if (gSkDupTotal > skNum) {
                    *(void**)(skLocals + 1052) = gSkDupBuf;
                    *(int*)(skLocals + 1060) = gSkDupTotal;
                    *(int*)(skLocals + 1064) = gSkDupTotal;
                    skPatched = true;
                }
            }
        }
        if (gss && obj) gFastPawn = (uintptr_t)obj;
        int eqMode = 0;
        bool logoNode = false;
        if (stack) {
            uintptr_t n = *(uintptr_t*)((uintptr_t)stack + FR_NODE);
            if (gFnCheckEatCancel && n == gFnCheckEatCancel) eqMode = 2;
            else if (gFnPlayerIsEnableEqSkill && n == gFnPlayerIsEnableEqSkill) eqMode = 3;
            else if (gFnGetSkillArray && n == gFnGetSkillArray) eqMode = 1;
            if (n && gNameLogoTick >= 0) {
                int ni = -1;
                if (ReadI32(n + OFF_NAME, &ni) && ni >= 0 &&
                    (ni == gNameLogoTick || ni == gNameLogoStart || ni == gNameLogoCheckEnd || ni == gNameLogoResume)) {
                    uintptr_t ndo = 0; char oc[96];
                    if (ReadPtr(n + OFF_OUTER, &ndo) && ndo && ObjName(ndo, oc, sizeof oc) && !strcmp(oc, "BrgUIMenu_OpeningLogo"))
                        logoNode = true;
                }
            }
        }
        if (logoNode && obj && settings::Get().skipIntro) {
            *(volatile unsigned char*)((uintptr_t)obj + OFF_OPENING_LOGO_END) = 0xFF;   // mEnd = true (and mCanRender)
            if (gLogoSkipLogged++ < 4) LogExtraFix("skip_intro: BrgUIMenu_OpeningLogo mEnd=true (UE/GOE/GhM logos bypassed)");
        }
        int prevEqMode = tEqMode;
        if (eqMode) tEqMode = eqMode;
        oProcessInternal(obj, stack, result);
        if (eqMode) tEqMode = prevEqMode;
        if (logoNode && obj && settings::Get().skipIntro) {
            *(volatile unsigned char*)((uintptr_t)obj + OFF_OPENING_LOGO_END) = 0xFF;
        }
        if (skPatched) {
            *(void**)(skLocals + 1052) = skData;
            *(int*)(skLocals + 1060) = skNum;
            *(int*)(skLocals + 1064) = skMax;
        }
    }

    // Fallback only (used if this build never routes PlayerTick through ProcessEvent).
    uintptr_t FindInstance(const char* prefix) {
        if (!EnsureObjects()) return 0;
        char n[128], c[128];
        size_t plen = strlen(prefix);
        uintptr_t bestExact = 0, bestAny = 0;
        for (int i = 0; i < gObjects->Num; ++i) {
            uintptr_t obj = 0; if (!ReadPtr((uintptr_t)gObjects->Data + (uintptr_t)i * 8, &obj) || !obj) continue;
            if (!ClassName(obj, c, sizeof c) || strncmp(c, prefix, plen)) continue;
            if (!ObjName(obj, n, sizeof n) || !strncmp(n, "Default__", 9)) continue;
            if (!strcmp(c, prefix)) bestExact = obj; else bestAny = obj;
        }
        return bestExact ? bestExact : bestAny;
    }

    uintptr_t FindCDO(const char* cls) {
        if (!EnsureObjects()) return 0;
        char n[128], c[128];
        for (int i = 0; i < gObjects->Num; ++i) {
            uintptr_t obj = 0; if (!ReadPtr((uintptr_t)gObjects->Data + (uintptr_t)i * 8, &obj) || !obj) continue;
            if (!ClassName(obj, c, sizeof c) || strcmp(c, cls)) continue;
            if (!ObjName(obj, n, sizeof n)) continue;
            if (!strncmp(n, "Default__", 9) && !strcmp(n + 9, cls)) return obj;
        }
        return 0;
    }

    bool ClassStartsWith(uintptr_t obj, const char* prefix) {
        char c[96];
        return obj && ClassName(obj, c, sizeof c) && !strncmp(c, prefix, strlen(prefix));
    }

    // PlayerController -> WorldInfo -> Game: the GameInfo of the world that is ticking right now.
    uintptr_t LiveGameInfo(uintptr_t pc) {
        uintptr_t wi = 0, gi = 0;
        if (pc && gOffWorldInfo > 0 && gOffGame > 0 && ReadPtr(pc + gOffWorldInfo, &wi) && wi &&
            ReadPtr(wi + gOffGame, &gi) && ClassStartsWith(gi, "BrgGameInfo"))
            return gi;
        return pc ? 0 : FindInstance("BrgGameInfo");
    }
    uintptr_t LiveUserData(uintptr_t pc) {
        uintptr_t gi = LiveGameInfo(pc), ud = 0;
        if (gi && gOffUserData > 0 && ReadPtr(gi + gOffUserData, &ud) && ClassStartsWith(ud, "BrgUserData")) return ud;
        return pc ? 0 : FindInstance("BrgUserData");
    }

    // Engine faults inside our calls are caught so the game survives, but script-VM state may be left
    // unbalanced, so everything is latched off and the user is told to save and restart.
    void __fastcall hkProcessEvent(void* obj, void* fn, void* parms, void* res);   // routed so the sticker override applies to our own reads too

    bool CallPE(uintptr_t obj, uintptr_t fn, void* parms) {
        if (SehRun(4, (uintptr_t)oProcessEvent, obj, fn, (uintptr_t)parms, nullptr, 0)) return true;
        gFaulted = true;
        gCheatMask = 0;
        return false;
    }

    // Parm strings must be engine-owned: script may reassign them (DebugPartEquip does `inDbPartId = ""`),
    // which frees/reallocs through GMalloc. A few bytes leak per call; that is the price of never freeing
    // memory the engine might already have replaced.
    void EngineFStr(FString* dst, const std::wstring& s) {
        FString tmp{ s.c_str(), (int)s.size() + 1, (int)s.size() + 1 };
        FStringAssign(dst, &tmp);
    }

    void RunPartEquip(Request& r, uintptr_t pc) {
        uintptr_t gi = LiveGameInfo(pc);
        if (!gFnPartEquip || !gi) { SetStatus("试穿失败：%s", gFnPartEquip ? "游戏世界未就绪" : "未找到 DebugPartEquip"); return; }
        alignas(16) unsigned char parms[kParmBytes] = {};
        FString* p = (FString*)parms;
        EngineFStr(&p[0], r.a);
        EngineFStr(&p[1], r.b);
        // DebugPartEquip sets the debug flag mbDeadInfoOutputCancel (alters death bookkeeping): put it back.
        int saved = 0;
        bool haveFlag = gOffDeadCancel > 0 && ReadI32(gi + gOffDeadCancel, &saved);
        bool ok = CallPE(gi, gFnPartEquip, parms);
        if (haveFlag) WriteI32(gi + gOffDeadCancel, saved);
        SetStatus(ok ? "试穿 %ls（%ls）——临时预览，不会保存" : "试穿 %ls 时出错——作弊已暂停，请保存并重启",
                  r.b.c_str(), r.a.c_str());
    }

    // int Get...([cindex]): the return value follows the optional cindex when present.
    bool CallGetInt(uintptr_t ud, uintptr_t fn, bool perFighter, int* out) {
        alignas(16) unsigned char parms[kParmBytes] = {};
        if (perFighter) *(int*)parms = -1;
        if (!CallPE(ud, fn, parms)) return false;
        *out = *(int*)(parms + (perFighter ? 4 : 0));
        return true;
    }

    void RunAddCurrency(const Request& r, uintptr_t pc) {
        if (r.n < 0 || r.n >= ue3::CUR_COUNT) return;
        const CurrencySpec& cs = kCurrencies[r.n];
        const CurrencyFns& fn = gCurFns[r.n];
        int amount = r.amount;
        uintptr_t ud = LiveUserData(pc);
        if (ud) gLastUd = ud;
        if (!fn.get || !ud) {
            SetStatus("%s 失败：%s", cs.label, ud ? "未找到游戏函数" : "游戏对象未就绪");
            return;
        }
        if (!fn.set) {                    // recycle points: save record + live user-data field
            if (r.n != ue3::CUR_RECYCLE) { SetStatus("%s 没有可用的写入函数", cs.label); return; }
            int live = 0, limit = cs.fixedCap, soul = 0;
            if (!CallGetInt(ud, fn.get, false, &live)) { SetStatus("%s 读取失败（可稍后重试）", cs.label); return; }
            if (fn.limit && CallGetInt(ud, fn.limit, false, &limit) && limit <= 0) limit = 0;
            bool soulOk = IsExpectedBuild() && ReadI32(gBase + RVA_NATIVE_SOUL + OFF_SOUL_RECYCLE, &soul);
            long long before = soulOk && soul > live ? soul : live;
            long long want = before + amount;
            if (limit > 0 && want > limit) want = limit;
            if (want < 0) want = 0;
            if (want == before) { SetStatus("%s 已是目标值（%lld，上限 %d）", cs.label, before, limit); return; }
            if (soulOk) WriteI32(gBase + RVA_NATIVE_SOUL + OFF_SOUL_RECYCLE, (int)want);
            // the live value sits in the user-data object: find the field holding it and rewrite it
            int found = 0, foundOff = -1;
            for (int off = 0; off < 0x1000 && found < 2; off += 4) {
                int v = 0;
                if (!ReadI32(ud + off, &v)) break;
                if (v == live) { found++; foundOff = off; }
            }
            if (found == 1) WriteI32(ud + foundOff, (int)want);
            int after = 0;
            bool ok = CallGetInt(ud, fn.get, false, &after);
            if (ok && after == (int)want) { SetStatus("%s：%d -> %d（上限 %d）", cs.label, (int)before, after, limit); return; }
            SetStatus("%s：已写入存档记录 %d（游戏内当前显示为 %d，重启后生效）", cs.label, (int)want, ok ? after : live);
            return;
        }
        int before = 0, limit = cs.fixedCap;
        if (!CallGetInt(ud, fn.get, cs.perFighter, &before)) { SetStatus("%s 调用出错——作弊已暂停，请保存并重启", cs.label); return; }
        if (fn.limit) {
            int l = 0;
            if (!CallGetInt(ud, fn.limit, false, &l)) { SetStatus("%s 调用出错——作弊已暂停，请保存并重启", cs.label); return; }
            if (l > 0) limit = l;
        }
        if (amount <= 0) { SetStatus("%s：没有可增加的数量", cs.label); return; }
        if (limit > 0 && before >= limit) {     // never lower a balance that is already at/over the limit
            SetStatus("%s 已达游戏上限（%d / %d）", cs.label, before, limit);
            return;
        }
        // Bloodnium: the native soul field must hold exactly what the game just reported, which proves the offset
        // before we write it.
        int nativeBefore = INT_MIN;
        bool nativeOk = false;
        if (r.n == ue3::CUR_BLOODNIUM) {
            // Proof that soul+0xB4 is the pool: right exe build, value equal to what the game reports, and the
            // neighbouring replica cap is -1 or >= the pool (a random zeroed global fails at least one of these).
            int replica = 0;
            nativeOk = IsExpectedBuild() &&
                       ReadI32(gBase + RVA_NATIVE_SOUL + OFF_SOUL_BLOODNIUM, &nativeBefore) && nativeBefore == before &&
                       ReadI32(gBase + RVA_NATIVE_SOUL + OFF_SOUL_REPLICA_BLOODNIUM, &replica) &&
                       (replica == -1 || replica >= nativeBefore);
            if (!nativeOk) {            // change nothing: a UI-only raise is exactly what crashes the level-up
                SetStatus("未增加血晶：原生记录校验失败（游戏=%d，原生=%d）——请报告",
                          before, nativeBefore);
                return;
            }
        }
        // These natives validate against the save-store soul record; if the client copy is stale (e.g. before the
        // fighter loads) use the soul value as the baseline so the mirrored write cannot shrink the real balance.
        int soulOff = r.n == ue3::CUR_KILLCOINS ? OFF_SOUL_FREE_MONEY
                     : r.n == ue3::CUR_SPLITHIUM ? OFF_SOUL_SPIRIT
                     : r.n == ue3::CUR_TDM ? OFF_SOUL_TDM : -1;
        long long base = before;
        if (soulOff >= 0) {
            int soulBefore = 0;
            if (ReadI32(gBase + RVA_NATIVE_SOUL + soulOff, &soulBefore) && soulBefore > base) base = soulBefore;
        }
        long long want = base + amount;
        if (limit > 0 && want > limit) want = limit;
        if (want < 0) want = 0;
        alignas(16) unsigned char parms[kParmBytes] = {};
        *(int*)(parms + 0) = cs.isAdd ? (int)(want - before) : (int)want;
        if (cs.perFighter) *(int*)(parms + 4) = -1;
        if (!CallPE(ud, fn.set, parms)) { SetStatus("%s 调用出错——作弊已暂停，请保存并重启", cs.label); return; }
        int after = before;
        if (!CallGetInt(ud, fn.get, cs.perFighter, &after)) { SetStatus("%s 调用出错——作弊已暂停，请保存并重启", cs.label); return; }
        if (r.n == ue3::CUR_BLOODNIUM) {        // verified above: mirror into the native store, or undo the UI raise
            if (after != (int)want || !WriteI32(gBase + RVA_NATIVE_SOUL + OFF_SOUL_BLOODNIUM, after)) {
                alignas(16) unsigned char undo[kParmBytes] = {};
                *(int*)undo = before;
                CallPE(ud, fn.set, undo);
                SetStatus("未增加血晶：无法更新原生记录（已回滚）");
                return;
            }
        }
        // Mirror into the save-store soul record: purchase / stat-distribute natives validate against that
        // record, not BrgUserData, so a client-only raise desyncs and the game pops the error and reloads.
        if (r.n == ue3::CUR_KILLCOINS) WriteI32(gBase + RVA_NATIVE_SOUL + OFF_SOUL_FREE_MONEY, after);
        else if (r.n == ue3::CUR_SPLITHIUM) WriteI32(gBase + RVA_NATIVE_SOUL + OFF_SOUL_SPIRIT, after);
        else if (r.n == ue3::CUR_TDM) WriteI32(gBase + RVA_NATIVE_SOUL + OFF_SOUL_TDM, after);
        if (limit > 0) SetStatus("%s：%d -> %d（游戏上限 %d）", cs.label, before, after, limit);
        else           SetStatus("%s：%d -> %d", cs.label, before, after);
    }

    std::wstring Utf8ToWide(const char* s) {
        if (!s || !*s) return L"";
        int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
        std::wstring w(n > 0 ? n - 1 : 0, L'\0');
        if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
        return w;
    }
    std::string WideToUtf8(const std::wstring& w) {
        if (w.empty()) return "";
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
        std::string s(n > 0 ? n : 0, '\0');
        if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
        return s;
    }
    bool ReadFStr(uintptr_t addr, std::wstring* out) {
        char b[512];
        if (!SehRun(5, addr, 0, 0, 0, b, sizeof b)) return false;
        *out = Utf8ToWide(b);
        return true;
    }

    // Reads the player's mushroom collection and each mushroom's DB row (name + effect ids).
    void BuildMushList(uintptr_t pc) {
        if (gMushBuilt.load()) return;
        DWORD now = GetTickCount();
        DWORD next = gMushNextTry.load();
        if (next && (int)(now - next) < 0) return;
        gMushNextTry = now + 3000;
        if (!gDbInstance) gDbInstance = FindInstance("BrgDatabase");
        if (!gFnMushBookList || !gFnGetMushroom || !gDbInstance) return;
        uintptr_t ud = LiveUserData(pc);
        if (!ud) return;
        alignas(16) unsigned char parms[kParmBytes] = {};
        if (!CallPE(ud, gFnMushBookList, parms)) { SetStatus("蘑菇：读取收藏失败"); return; }
        void** data = *(void***)parms;
        int num = *(int*)(parms + 8);
        if (!data || num <= 0 || num > 1024) return;
        std::vector<MushRow> rows;
        rows.reserve(num);
        for (int i = 0; i < num; ++i) {
            uintptr_t e = (uintptr_t)data + (size_t)i * 28;
            MushRow r;
            if (!ReadFStr(e, &r.msrid) || r.msrid.empty()) continue;
            int eat = 0, beat = 0, chk = 0;
            ReadI32(e + 16, &eat); ReadI32(e + 20, &beat); ReadI32(e + 24, &chk);
            r.eaten = eat != 0; r.beaten = beat != 0; r.checked = chk != 0;
            if (r.msrid.rfind(L"MSREFC_", 0) == 0) r.name = r.msrid;   // effect id from the new book list: show as-is
            rows.push_back(r);
        }
        // 2026-12-11: the book list now returns MSREFC_* effect ids. Enumerate the mushroom database
        // (MSR_001..MSR_120) instead, so the tab lists real mushrooms whose ids EatMushroomEffect accepts.
        bool anyEff = true;   // always enumerate the mushroom db (book list now returns MSREFC_* effect ids)
        if (anyEff) {
            rows.clear();
            for (int n = 1; n <= 120; ++n) {
                wchar_t id[16];
                swprintf(id, 16, L"MSR_%03d", n);
                alignas(16) unsigned char p2[kParmBytes] = {};
                EngineFStr((FString*)p2, id);
                if (!CallPE(gDbInstance, gFnGetMushroom, p2)) continue;
                if (!*(signed char*)(p2 + 348)) continue;
                if (n == 45) {
                    static bool sD = false;
                    if (!sD) {
                        std::ofstream ff(WideToUtf8(settings::ModDir()) + "\\msr045_floats.txt", std::ios::trunc);
                        for (int k = 0; k < 332; k += 4) { float fv; memcpy(&fv, (char*)p2 + 16 + k, 4); if (fv != 0.0f && fv > -1e5f && fv < 1e5f) { char line[64]; snprintf(line, sizeof line, "off=%d val=%.4f\n", k, fv); ff << line; }
                            int iv; memcpy(&iv, (char*)p2 + 16 + k, 4); if (iv >= 1 && iv <= 10000) { char line[64]; snprintf(line, sizeof line, "off=%d int=%d\n", k, iv); ff << line; } }
                        sD = true;
                    }
                }
                                MushRow r;
                r.msrid = id;
                uintptr_t st = (uintptr_t)p2 + 16;
                ReadFStr(st + 100, &r.name);
                ReadFStr(st + 116, &r.pefcid);
                ReadFStr(st + 232, &r.nefcid);   // cooked/enhanced record in the same struct
                if (gFnMushName) {
                    if (!gUIUtility) gUIUtility = FindCDO("BrgUI_Utility");
                    if (gUIUtility) {
                        alignas(16) unsigned char pn[kParmBytes] = {};
                        EngineFStr((FString*)pn, r.msrid);
                        if (CallPE(gUIUtility, gFnMushName, pn)) {
                            std::wstring local;
                            if (ReadFStr((uintptr_t)pn + 16, &local) && !local.empty()) r.name = local;
                        }
                    }
                }
                if (!r.name.empty() || !r.pefcid.empty()) { r.haveRow = true; rows.push_back(r); }
            }
        }
        int have = 0;
        for (auto& r : rows) {
            if (anyEff) { ++have; continue; }
            if (r.msrid.rfind(L"MSREFC_", 0) == 0) { r.haveRow = true; ++have; continue; }
            alignas(16) unsigned char p2[kParmBytes] = {};
            EngineFStr((FString*)p2, r.msrid);
            if (!CallPE(gDbInstance, gFnGetMushroom, p2)) continue;
            if (!*(signed char*)(p2 + 348)) continue;
            uintptr_t st = (uintptr_t)p2 + 16;
            ReadFStr(st + 100, &r.name);
            ReadFStr(st + 116, &r.pefcid);
            ReadFStr(st + 232, &r.nefcid);   // same struct: enhanced record at 232
            if (gFnMushName) {
                if (!gUIUtility) gUIUtility = FindCDO("BrgUI_Utility");
                if (gUIUtility) {
                    alignas(16) unsigned char pn[kParmBytes] = {};
                    EngineFStr((FString*)((uintptr_t)pn), r.msrid);
                    if (CallPE(gUIUtility, gFnMushName, pn)) {
                        std::wstring local;
                        if (ReadFStr((uintptr_t)pn + 16, &local) && !local.empty()) r.name = local;
                    }
                }
            }
            if (!r.name.empty() || !r.pefcid.empty()) { r.haveRow = true; ++have; }
        }
        {
            std::lock_guard<std::mutex> lk(gMushMu);
            gMushRows = std::move(rows);
        }
        gMushBuilt = true;
        {
            std::ofstream hf(WideToUtf8(settings::ModDir()) + "\\hub.log", std::ios::app);
            hf << GetTickCount() << " ready rows=" << (int)gMushRows.size() << "\n";
        }
        {
            std::ofstream hf(WideToUtf8(settings::ModDir()) + "\\hub.log", std::ios::app);
            hf << GetTickCount() << " ready rows=" << (int)gMushRows.size() << "\n";
        }
        {
            std::ofstream mf(WideToUtf8(settings::ModDir()) + "\\mush_rows.txt", std::ios::trunc);
            for (auto& r : gMushRows)
                mf << WideToUtf8(r.msrid) << "\t" << WideToUtf8(r.name) << "\t" << WideToUtf8(r.pefcid) << "\t" << WideToUtf8(r.nefcid) << "\n";
        }
        SetStatus("蘑菇：已读取 %d 种（有效数据 %d 种）", (int)gMushRows.size(), have);
    }

    std::wstring MushEffectId(const std::wstring& msrid) {
        std::lock_guard<std::mutex> lk(gMushMu);
        for (auto& r : gMushRows) if (r.msrid == msrid && !r.pefcid.empty()) return r.pefcid;
        return L"";
    }

    // Debug path: the game itself uses mDebugMushroom / mDebugMushroomId / mDebugMushroomEfcId with
    // ApplyDebugPresentMushroom to hand the player a present mushroom carrying a chosen effect.
    bool RunMushDebug(uintptr_t pc, const std::wstring& msrid) {
        uintptr_t gi = LiveGameInfo(pc);
        if (!gi) gi = FindInstance("BrgGameInfo");
        if (!gi) gi = FindInstance("BrgGameInfoNative");
        if (!gi) { SetStatus("蘑菇：未找到 GameInfo"); return false; }
        std::wstring eid = MushEffectId(msrid);
        EngineFStr((FString*)(gi + 6140), msrid);
        if (!eid.empty()) EngineFStr((FString*)(gi + 6156), eid);
        int flags = 0;
        if (ReadI32(gi + 5504, &flags)) WriteI32(gi + 5504, flags | 1);
        bool ok = false;
        if (gFnApplyDebugMush) {
            alignas(16) unsigned char p[kParmBytes] = {};
            EngineFStr((FString*)p, msrid);
            ok = CallPE(gi, gFnApplyDebugMush, p);
        }
        SetStatus("蘑菇调试入口 %ls / %ls：%s", msrid.c_str(), eid.c_str(), ok ? "已调用" : "调用失败");
        return ok;
    }

    bool IsMushInfinite(const std::wstring& msrid) {
        std::lock_guard<std::mutex> lk(gMushMu);
        for (auto& s : gMushInfList) if (s == msrid) return true;
        return false;
    }

    // Calls the game's EatMushroomEffect directly without the infinite arm (test/debug only).
    bool RunMushRaw(uintptr_t pc, const std::wstring& efcid) {
        (void)pc;
        if (!gFnEatMushEfc || efcid.empty()) return false;
        uintptr_t pawn = FindInstance("BrgPawn_CustomCharaPlayer");
        if (!pawn) { SetStatus("蘑菇：未找到角色"); return false; }
        alignas(16) unsigned char p[kParmBytes] = {};
        EngineFStr((FString*)p, efcid);
        bool ok = CallPE(pawn, gFnEatMushEfc, p);
        SetStatus("蘑菇原始调用 %ls：%s", efcid.c_str(), ok ? "已调用" : "调用失败");
        return ok;
    }

    static std::string W2U(const std::wstring& w) { return WideToUtf8(w); }

    // Reads the player's owned (ps) and equipped (eq) skill stickers through the game's own natives.
    std::vector<StickerRow> BuildStickerList(uintptr_t pc = 0) {
        std::vector<StickerRow> out;
        // When called from the PlayerTick pump, resolve the live UserData through the player
        // controller (WorldInfo.Game.mUserData). FindInstance can pick a stale/other BrgUserData
        // during loading or in the hub and then GetPsSkillCount legitimately returns 0.
        uintptr_t ud = LiveUserData(pc);
        if (!ud) return out;
        std::vector<std::wstring> ps, eq;
        if (gFnPsSkillCount) {
            alignas(16) unsigned char p[kParmBytes] = {};
            int n = 0;
            if (CallPE(ud, gFnPsSkillCount, p)) n = *(int*)p;
            // No artificial 128-entry cap: players can own more stickers after new drops (the owned list has
            // already reached 130 on this save). Cap only against bogus counts from a bad engine call.
            for (int i = 0; i < n && i < 4096; ++i) {
                alignas(16) unsigned char q[kParmBytes] = {};
                *(int*)q = i;
                if (!CallPE(ud, gFnPsSkill, q)) continue;
                std::wstring id;
                if (ReadFStr((uintptr_t)q + 4, &id) && !id.empty()) ps.push_back(id);
            }
        }
        if (gFnEqSkillCount) {
            alignas(16) unsigned char p[kParmBytes] = {};
            *(int*)p = -1;
            int n = 0;
            if (CallPE(ud, gFnEqSkillCount, p)) n = *(int*)((uintptr_t)p + 4);
            for (int i = 0; i < n && i < 4096; ++i) {
                alignas(16) unsigned char q[kParmBytes] = {};
                *(int*)q = i;
                *(int*)((uintptr_t)q + 36) = -1;
                if (!CallPE(ud, gFnEqSkill, q)) continue;
                std::wstring id;
                if (ReadFStr((uintptr_t)q + 4, &id) && !id.empty()) eq.push_back(id);
            }
        }
        for (auto& id : ps) {
            bool on = false;
            for (auto& e : eq) if (e == id) on = true;
            std::wstring name;
            if (gFnSkillName) {
                if (!gUIUtility) gUIUtility = FindCDO("BrgUI_Utility");
                if (gUIUtility) {
                    alignas(16) unsigned char pn[kParmBytes] = {};
                    EngineFStr((FString*)((uintptr_t)pn), id);
                    if (CallPE(gUIUtility, gFnSkillName, pn)) {
                        std::wstring local;
                        if (ReadFStr((uintptr_t)pn + 16, &local) && !local.empty()) name = local;
                    }
                }
            }
            out.push_back({ id, name, on });
        }
        // Pre-sort once on the game thread; the overlay/render thread only consumes this finished list.
        std::sort(out.begin(), out.end(), [](const StickerRow& a, const StickerRow& b) {
            const std::wstring& x = a.name.empty() ? a.id : a.name;
            const std::wstring& y = b.name.empty() ? b.id : b.name;
            return x < y;
        });
        return out;
    }

    void RefreshStickerCache(uintptr_t pc) {
        // MUST run on the game thread (inside the ProcessEvent pump): it calls UE3 UFunctions
        // (GetPsSkill/GetEqSkill/GetSkillNameLocalizeText) and walks GObjects. Calling this from the
        // RPC worker while the game is ticking corrupts engine state and crashed when the sticker
        // page requested its first refresh.
        static DWORD sLastEmptyTry = 0;
        const bool forced = gSklCacheWanted.exchange(false);
        const DWORD now = GetTickCount();
        if (!forced && gSklCacheBuilt.load()) return;
        // The first PlayerTick happens during loading, before BrgUserData has the owned list.
        // Do not cache/publish an empty list: retry on the game thread (at most once per second).
        if (!forced && sLastEmptyTry && now - sLastEmptyTry < 1000) return;
        auto v = BuildStickerList(pc);
        size_t named = 0;
        for (auto& r : v) if (!r.name.empty()) ++named;
        if (v.empty() || named == 0) {
            sLastEmptyTry = now;
            std::ofstream lf(WideToUtf8(settings::ModDir()) + "\\skl_cache.log", std::ios::app);
            lf << now << " preload pending rows=" << v.size() << " named=" << named
               << (gSklCacheBuilt.load() ? " (keep previous cache)" : " (retry on next game tick)") << "\n";
            return;
        }
        sLastEmptyTry = 0;
        {
            std::ofstream lf(WideToUtf8(settings::ModDir()) + "\\skl_cache.log", std::ios::app);
            lf << GetTickCount() << " preload rows=" << v.size() << " named=" << named;
            size_t shown = 0;
            for (auto& r : v) {
                if (r.name.empty() || shown >= 5) continue;
                lf << " [" << WideToUtf8(r.id) << "=" << WideToUtf8(r.name) << "]";
                ++shown;
            }
            lf << "\n";
        }
        {
            std::lock_guard<std::mutex> lk(gSklCacheMu);
            gSklCache = std::move(v);
        }
        gSklCacheBuilt = true;
        gSklCacheWanted = false;
    }

    std::string SkillDumpImpl() {
        uintptr_t ud = FindInstance("BrgUserData");
        if (!ud) return "userdata: not found";
        std::string out;
        char b[256];
        if (gFnPsSkillCount) {
            alignas(16) unsigned char p[kParmBytes] = {};
            int n = 0;
            if (CallPE(ud, gFnPsSkillCount, p)) n = *(int*)p;
            _snprintf_s(b, sizeof b, _TRUNCATE, "ps_count=%d\n", n);
            out += b;
            for (int i = 0; i < n && i < 4096; ++i) {
                alignas(16) unsigned char q[kParmBytes] = {};
                *(int*)q = i;
                if (!CallPE(ud, gFnPsSkill, q)) continue;
                std::wstring id;
                ReadFStr((uintptr_t)q + 4, &id);
                int lvl = *(int*)((uintptr_t)q + 4 + 16);
                int cnt = *(int*)((uintptr_t)q + 4 + 20);
                int chk = *(int*)((uintptr_t)q + 4 + 24);
                _snprintf_s(b, sizeof b, _TRUNCATE, "ps|%d|%s|lvl=%d|cnt=%d|chk=%d|p=%p\n", i, W2U(id).c_str(), lvl, cnt, chk, *(void**)((uintptr_t)q + 4));
                out += b;
            }
        } else out += "ps: no fns\n";
        if (gFnEqSkillCount) {
            alignas(16) unsigned char p[kParmBytes] = {};
            *(int*)p = -1;
            int n = 0;
            if (CallPE(ud, gFnEqSkillCount, p)) n = *(int*)((uintptr_t)p + 4);
            _snprintf_s(b, sizeof b, _TRUNCATE, "eq_count=%d\n", n);
            out += b;
            for (int i = 0; i < n && i < 4096; ++i) {
                alignas(16) unsigned char q[kParmBytes] = {};
                *(int*)q = i;
                *(int*)((uintptr_t)q + 36) = -1;
                if (!CallPE(ud, gFnEqSkill, q)) continue;
                std::wstring id;
                ReadFStr((uintptr_t)q + 4, &id);
                int slot = *(int*)((uintptr_t)q + 4 + 16);
                float x = *(float*)((uintptr_t)q + 4 + 20);
                float y = *(float*)((uintptr_t)q + 4 + 24);
                float rot = *(float*)((uintptr_t)q + 4 + 28);
                _snprintf_s(b, sizeof b, _TRUNCATE, "eq|%d|%s|slot=%d|x=%.3f|y=%.3f|rot=%.3f|p=%p\n", i, W2U(id).c_str(), slot, x, y, rot, *(void**)((uintptr_t)q + 4));
                out += b;
            }
        } else out += "eq: no fns\n";
        return out;
    }

    uintptr_t FastPlayerPawn() {
        auto clsOf = [](uintptr_t p)->uintptr_t { uintptr_t c = 0; return (p && ReadPtr(p + OFF_CLASS, &c)) ? c : 0; };
        uintptr_t c = clsOf(gFastPawn);
        if (c) {
            if (!gPawnClass) {
                char cn[64];
                if (ClassName(c, cn, sizeof cn) && strstr(cn, "CustomCharaPlayer")) { gPawnClass = c; return gFastPawn; }
            } else if (c == gPawnClass) return gFastPawn;
        }
        if (gPawnClass && gLastPawn) {
            for (uintptr_t off = 0x20; off < 0x500; off += 8) {
                uintptr_t v = 0;
                if (ReadPtr(gLastPawn + off, &v) && clsOf(v) == gPawnClass) { gFastPawn = v; return v; }
            }
        }
        uintptr_t p = FindInstance("BrgPawn_CustomCharaPlayer");
        if (p) { gFastPawn = p; uintptr_t cc = clsOf(p); if (cc) gPawnClass = cc; }
        return p;
    }
    // ---- mushroom effect timers (vampire mushroom ignores the GetMushroomKeepTime override) ----------------
    // Active mushroom buffs live in BrgPawn_BaseNative.mStatusAilmentArray @+0xFD0 (verified on 5.0.8):
    //   TArray<BrgStatusAilment>, element stride 0x34 (52):
    //   +0x00 FString DbMsrEfcId, +0x10 FString EffectName, +0x20 int Type,
    //   +0x24 float Value, +0x28 float SecondValue, +0x2C float KeepTimeInit, +0x30 float KeepTime.
    // MSREFC_VAMPIRE_0x entries do not take the 1e6f returned by GetMushroomKeepTime (observed KeepTimeInit ~59 s
    // while DEF_UP/ATK_UP/ATTRIBUTE entries from the same apply call held 1000000 s), so write the big value into
    // the active entry itself after applying / while the mushroom is in the infinite list.
    constexpr uintptr_t PAWN_AILMENT_ARRAY_OFF = 0xFD0;
    constexpr size_t AILMENT_STRIDE = 0x34;

    // ---- player-only Fireball Baton ("Fire Burst") strengthened phase hold --------------------
    // Verified from live 5.0.8 game (weapon: BrgWeapon_FireBaton / Fireball Baton, mastery 10 attack2):
    //   BrgCommonPawn_CustomChara (the LOCAL PLAYER's common pawn, controller + 0x858):
    //     mFireBatonFlameLevelL/R @ +0x54D8 / +0x54D4 (int): 0=normal, 1=PowerUp (strengthened), 2=PowerDown (weakened/overheat)
    //     mFireBatonFlameTimeL/R  @ +0x54E0 / +0x54DC (float): counts UP from 0 while the flame state runs;
    //         around 5.0 s the game changes level 1 -> 2 (weakened) and clears it at ~23 s (5 s + 18 s cooldown).
    //   BrgWeapon_FireBaton.mFlameLevel (+0x56C) mirrors the active side's level.
    // The old assumption that mbStatusAilment_PowerUp / mFireBatonPowerUpTime on the pawn tracked the active
    // buff was WRONG: those stayed at defaults (flag=false, 5/18 s) during real gameplay. Do not touch enemies:
    // we only ever write to the local player's common pawn, and only while its own level is ALREADY 1.
    std::atomic<bool> gFireBatonInf{ false };
    constexpr uintptr_t CP_FIRE_LEVEL_R = 0x54D4;
    constexpr uintptr_t CP_FIRE_TIME_R  = 0x54DC;
    constexpr uintptr_t CP_FIRE_LEVEL_L = 0x54D8;
    constexpr uintptr_t CP_FIRE_TIME_L  = 0x54E0;
    constexpr float kFireBatonHoldTime = 0.25f;   // well below the ~5.0 s strengthened -> weakened boundary
    void LogWeaponInf(const char* msg) {
        std::ofstream lf(WideToUtf8(settings::ModDir()) + "\\weapon_inf.log", std::ios::app);
        lf << GetTickCount() << " " << msg << "\n";
    }
    void HoldPlayerFireBatonPowerUp(uintptr_t commonPawn) {
        if (!commonPawn || !ClassStartsWith(commonPawn, "BrgCommonPawn_CustomChara")) return;
        struct Side { uintptr_t lvlOff, timeOff; const char* name; };
        static const Side sides[2] = {
            { CP_FIRE_LEVEL_L, CP_FIRE_TIME_L, "L" },
            { CP_FIRE_LEVEL_R, CP_FIRE_TIME_R, "R" },
        };
        static bool sWasHolding[2] = { false, false };
        static DWORD sLastLog[2] = { 0, 0 };
        for (int id = 0; id < 2; ++id) {
            const Side& s = sides[id];
            int lvl = -1;
            if (!ReadI32(commonPawn + s.lvlOff, &lvl)) continue;
            if (lvl != 1) {
                if (sWasHolding[id]) {
                    sWasHolding[id] = false;
                    char m[260];
                    snprintf(m, sizeof m, "firebaton hold ended: local-player commonPawn=%p side=%s level=%d (natural countdown restored)", (void*)commonPawn, s.name, lvl);
                    LogWeaponInf(m);
                }
                continue;
            }
            int bi = 0;
            if (!ReadI32(commonPawn + s.timeOff, &bi)) continue;
            float oldT = 0; memcpy(&oldT, &bi, 4);
            float hold = kFireBatonHoldTime;
            WriteProcessMemory(GetCurrentProcess(), (LPVOID)(commonPawn + s.timeOff), &hold, sizeof hold, nullptr);
            DWORD now = GetTickCount();
            if (!sWasHolding[id] || now - sLastLog[id] >= 5000) {
                sWasHolding[id] = true; sLastLog[id] = now;
                char m[300];
                snprintf(m, sizeof m, "firebaton hold PLAYER-ONLY commonPawn=%p side=%s level=%d oldTime=%.4f -> %.3f (strengthened kept; enemies/other pawns untouched)", (void*)commonPawn, s.name, lvl, oldT, hold);
                LogWeaponInf(m);
            }
        }
    }
    // ---- R&D (Part Research) material deduction guard --------------------------------------------
    // BrgUserData native PsItem helpers (5.0.8 vtable: +0x7a0/+0x7b8 -> RVA 0x1546F90, +0x798 ->
    // RVA 0x154A310, +0x790 -> RVA 0x154CEF0). R&D materials are PsItem stacks whose eitemid starts
    // with "ITMT_" (master_item.itemtype == ITTP_MATERIAL). We intercept only material PsItem removal/
    // reset calls while the user enabled this cheat; the calls are logged with their caller RVA so
    // the actual R&D deduction site is provable from rd_guard.log. Non-material items always pass.
    typedef int (__fastcall *FnPsItemById)(void*, void*, int);
    typedef int (__fastcall *FnPsItemByEntity)(void*, void*, int);
    FnPsItemById oPsItemRemoveOrResetId = nullptr;
    FnPsItemByEntity oPsItemResetEntity = nullptr;
    FnPsItemByEntity oPsItemSetEntity = nullptr;
    constexpr uintptr_t RVA_PSITEM_REMOVE_OR_RESET_ID = 0x1546F90;
    constexpr uintptr_t RVA_PSITEM_RESET_ENTITY = 0x154A310;
    constexpr uintptr_t RVA_PSITEM_SET_ENTITY = 0x154CEF0;
    // Native R&D cost settlement: sole caller is the research request handler at 0x12D1330
    // (0x1322100 validates and deducts part-research costs: materials + money + spirit).
    typedef bool (__fastcall *FnResearchCostSettle)(void*, void*, int);
    FnResearchCostSettle oResearchCostSettle = nullptr;
    constexpr uintptr_t RVA_RESEARCH_COST_SETTLE = 0x1322100;
    void LogRdGuard(const char* msg) {
        std::ofstream lf(WideToUtf8(settings::ModDir()) + "\\rd_guard.log", std::ios::app);
        lf << GetTickCount() << " " << msg << "\n";
    }
    std::wstring ReadRdItemId(uintptr_t fstrAddr) {
        uintptr_t data = 0; int num = 0;
        if (!ReadPtr(fstrAddr, &data) || !data) return L"";
        if (!ReadI32(fstrAddr + 8, &num) || num <= 0 || num > 128) return L"";
        std::wstring s((size_t)num, L'\0');
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)data, &s[0], (SIZE_T)num * sizeof(wchar_t), &got)) return L"";
        while (!s.empty() && s.back() == L'\0') s.pop_back();
        return s;
    }
    bool IsRdMaterialId(const std::wstring& id) { return id.rfind(L"ITMT_", 0) == 0; }
    int __fastcall hkPsItemRemoveOrResetId(void* self, void* fstr, int cindex) {
        std::wstring id = ReadRdItemId((uintptr_t)fstr);
        if (IsRdMaterialId(id) && gRdNoConsume.load(std::memory_order_relaxed)) {
            void* ret = __builtin_return_address(0);
            char b[360];
            snprintf(b, sizeof b, "BLOCK RemovePsItem/ResetPsItemByEitemid self=%p id=%s cindex=%d callerRva=0x%llX -> return true, inventory untouched",
                     self, WideToUtf8(id).c_str(), cindex, (unsigned long long)((uintptr_t)ret - gBase));
            LogRdGuard(b);
            return 1;
        }
        return oPsItemRemoveOrResetId ? oPsItemRemoveOrResetId(self, fstr, cindex) : 0;
    }
    int __fastcall hkPsItemResetEntity(void* self, void* entity, int cindex) {
        std::wstring id = ReadRdItemId((uintptr_t)entity);
        if (IsRdMaterialId(id) && gRdNoConsume.load(std::memory_order_relaxed)) {
            void* ret = __builtin_return_address(0);
            char b[360];
            snprintf(b, sizeof b, "BLOCK ResetPsItem self=%p id=%s cindex=%d callerRva=0x%llX -> return true, inventory untouched",
                     self, WideToUtf8(id).c_str(), cindex, (unsigned long long)((uintptr_t)ret - gBase));
            LogRdGuard(b);
            return 1;
        }
        return oPsItemResetEntity ? oPsItemResetEntity(self, entity, cindex) : 0;
    }
    int __fastcall hkPsItemSetEntity(void* self, void* entity, int cindex) {
        if (gRdNoConsume.load(std::memory_order_relaxed)) {
            std::wstring id = ReadRdItemId((uintptr_t)entity);
            if (IsRdMaterialId(id)) {
                void* ret = __builtin_return_address(0);
                char b[360];
                snprintf(b, sizeof b, "PASSTHROUGH SetPsItem self=%p id=%s cindex=%d callerRva=0x%llX (logged only; not blocked by current rule)",
                         self, WideToUtf8(id).c_str(), cindex, (unsigned long long)((uintptr_t)ret - gBase));
                LogRdGuard(b);
            }
        }
        return oPsItemSetEntity ? oPsItemSetEntity(self, entity, cindex) : 0;
    }
    bool __fastcall hkResearchCostSettle(void* db, void* partId, int level) {
        if (gRdNoConsume.load(std::memory_order_relaxed)) {
            std::wstring pid = ReadRdItemId((uintptr_t)partId);
            void* ret = __builtin_return_address(0);
            char b[420];
            snprintf(b, sizeof b, "BYPASS native R&D cost settlement 0x1322100: partId=%s level=%d callerRva=0x%llX -> returned true; no materials/currency deducted, research request continues",
                     WideToUtf8(pid).c_str(), level, (unsigned long long)((uintptr_t)ret - gBase));
            LogRdGuard(b);
            return true;
        }
        return oResearchCostSettle ? oResearchCostSettle(db, partId, level) : false;
    }
    std::atomic<bool> gMushInfAny{ false };
    void ExtendMushroomTimers(uintptr_t pawn, const std::wstring* onlyEfc) {
        if (!pawn) return;
        std::vector<std::wstring> want;
        {
            std::lock_guard<std::mutex> lk(gMushMu);
            if (onlyEfc) {
                if (!onlyEfc->empty()) want.push_back(*onlyEfc);
            } else {
                for (auto& r : gMushRows) {
                    bool inf = false;
                    for (auto& e : gMushInfList) if (e == r.msrid) { inf = true; break; }
                    if (!inf) continue;
                    if (!r.pefcid.empty()) want.push_back(r.pefcid);
                    if (!r.nefcid.empty()) want.push_back(r.nefcid);
                }
            }
        }
        if (want.empty()) return;
        uintptr_t data = 0; int num = 0;
        if (!ReadPtr(pawn + PAWN_AILMENT_ARRAY_OFF, &data) || !data) return;
        if (!ReadI32(pawn + PAWN_AILMENT_ARRAY_OFF + 8, &num) || num <= 0 || num > 64) return;
        const float big = 1000000.0f;
        for (int i = 0; i < num; ++i) {
            uintptr_t e = data + (size_t)i * AILMENT_STRIDE;
            std::wstring id;
            if (!ReadFStr(e, &id)) continue;
            bool match = false;
            for (auto& w : want) if (w == id) { match = true; break; }
            if (!match) continue;
            int b1 = 0, b2 = 0;
            if (!ReadI32(e + 0x2C, &b1) || !ReadI32(e + 0x30, &b2)) continue;
            float oldInit = 0, oldKeep = 0;
            memcpy(&oldInit, &b1, 4); memcpy(&oldKeep, &b2, 4);
            if (onlyEfc || oldKeep < big || oldInit < big) {
                float vals[2] = { big, big };
                SIZE_T wr = 0;
                WriteProcessMemory(GetCurrentProcess(), (LPVOID)(e + 0x2C), vals, sizeof vals, &wr);
                static DWORD sLastExtLog = 0;
                DWORD nowL = GetTickCount();
                if (onlyEfc || nowL - sLastExtLog > 10000) {
                    sLastExtLog = nowL;
                    char m[220];
                    snprintf(m, sizeof m, "mushroom timer extended id=%s oldInit=%.3f oldKeep=%.3f -> %.0f", WideToUtf8(id).c_str(), oldInit, oldKeep, big);
                    LogExtraFix(m);
                }
            }
        }
    }
    void DumpEfcArray(uintptr_t pawn, const char* tag) {
        if (!pawn) return;
        uintptr_t arr = pawn + 5660;
        uintptr_t data = *(uintptr_t*)arr;
        int num = *(int*)(arr + 8);
        std::ofstream df(WideToUtf8(settings::ModDir()) + "\\mush_efc.txt", std::ios::app);
        df << GetTickCount() << " " << tag << " pawn=" << std::hex << pawn << std::dec << " num=" << num << "\n";
        if (!data || num <= 0 || num > 32) return;
        for (int i = 0; i < num && i < 6; ++i) {
            uintptr_t e = data + (size_t)i * 128;
            df << " [" << i << "] ";
            for (int k = 0; k < 128; k += 4) {
                unsigned v = *(unsigned*)(e + k);
                char hb[12]; snprintf(hb, sizeof hb, "%08X ", v);
                df << hb;
            }
            df << "\n";
        }
    }
    bool ApplyMushEffect(uintptr_t pc, const std::wstring& msrid) {
        (void)pc;
        DWORD t0 = GetTickCount();
        auto mlog = [&](const char* stage, int n) {
            std::ofstream lf(WideToUtf8(settings::ModDir()) + "\\\\mush_apply.log", std::ios::app);
            lf << GetTickCount() << " " << WideToUtf8(msrid) << " " << stage << " n=" << n << "\n";
        };
        if (msrid.rfind(L"MSR_", 0) != 0) return false;   // only real mushroom ids: MSREFC_* freezes the game
        if (msrid.empty()) return false;
        if (!gFnEatMushEfc) { SetStatus("蘑菇：未找到 EatMushroomEffect"); return false; }
        uintptr_t pawn = FastPlayerPawn();
        if (!pawn) { SetStatus("蘑菇：未找到角色"); return false; }
        std::vector<std::wstring> efcs;
        if (false && gFnMushEatInfo && gDbInstance) {   // 3s native call; use cached pefcid/nefcid instead
            alignas(16) unsigned char p[kParmBytes] = {};
            EngineFStr((FString*)p, msrid);
            EngineFStr((FString*)((uintptr_t)p + 16), L"");
            *(int*)((uintptr_t)p + 32) = 0;
            *(int*)((uintptr_t)p + 36) = 0;
            if (CallPE(gDbInstance, gFnMushEatInfo, p)) {
                void** d = *(void***)((uintptr_t)p + 40);
                int n = *(int*)((uintptr_t)p + 48);
                if (d && n > 0 && n < 64) {
                    for (int i = 0; i < n; ++i) {
                        std::wstring eid;
                        if (ReadFStr((uintptr_t)d + (size_t)i * 16, &eid) && !eid.empty()) efcs.push_back(eid);
                    }
                }
            }
        }
        if (!efcs.empty()) {
            std::ofstream lf(WideToUtf8(settings::ModDir()) + "\\keep.log", std::ios::app);
            lf << GetTickCount() << " apply " << WideToUtf8(msrid) << " efc0=" << WideToUtf8(efcs[0]) << "\n";
        }
        if (efcs.empty()) {
            std::lock_guard<std::mutex> lk(gMushMu);
            for (auto& r : gMushRows) if (r.msrid == msrid) {
                bool enh = false;
                for (auto& e : gMushEnhList) if (e == msrid) { enh = true; break; }
                if (enh && !r.nefcid.empty()) efcs.push_back(r.nefcid);
                else if (!r.pefcid.empty()) efcs.push_back(r.pefcid);
                break;
            }
        }
        if (efcs.empty()) { SetStatus("蘑菇 %ls：没有可用效果 ID", msrid.c_str()); return false; }
        bool inf = IsMushInfinite(msrid);
        int done = 0;
        for (auto& id : efcs) {
            alignas(16) unsigned char p[kParmBytes] = {};
            EngineFStr((FString*)p, id);
            if (inf) gMushInfArm = true;
            bool ok = CallPE(pawn, gFnEatMushEfc, p);
            gMushInfArm = false;
            if (!ok) { SetStatus("蘑菇：应用效果时游戏调用出错"); return false; }
            if (inf) ExtendMushroomTimers(pawn, &id);
            ++done;
        }
        gMushApplied += done;
        gMushAppliedEffects = done;
        SetStatus("蘑菇 %ls：已附加 %d 个效果%s", msrid.c_str(), done, inf ? "（时长无限）" : "");
        return true;
    }

    bool FastApplyAll(const std::wstring& csv) {
        DWORD t0 = GetTickCount();
        if (!gFnEatMushEfc) { SetStatus("Ģ����δ�ҵ� EatMushroomEffect"); return false; }
        uintptr_t pawn = FastPlayerPawn();
        if (!pawn) { SetStatus("Ģ����δ�ҵ���ɫ"); return false; }
        size_t p0 = 0; int applied = 0;
        while (p0 <= csv.size()) {
            size_t p1 = csv.find(L',', p0);
            if (p1 == std::wstring::npos) p1 = csv.size();
            std::wstring id = csv.substr(p0, p1 - p0);
            if (!id.empty() && id.rfind(L"MSR_", 0) == 0) {
                std::wstring efc;
                bool inf = false;
                { std::lock_guard<std::mutex> lk(gMushMu);
                  bool enh = false;
                  for (auto& e : gMushEnhList) if (e == id) { enh = true; break; }
                  for (auto& r : gMushRows) if (r.msrid == id) { efc = (enh && !r.nefcid.empty()) ? r.nefcid : r.pefcid; break; }
                  for (auto& e : gMushInfList) if (e == id) { inf = true; break; }
                }
                if (!efc.empty()) {
                    DWORD ts = GetTickCount();
                    alignas(16) unsigned char bp[kParmBytes] = {};
                    EngineFStr((FString*)bp, efc);
                    if (inf) gMushInfArm = true;
                    bool okEfc = CallPE(pawn, gFnEatMushEfc, bp);
                    if (okEfc) ++applied;
                    gMushInfArm = false;
                    if (okEfc && inf) ExtendMushroomTimers(pawn, &efc);
                    { std::ofstream lf(WideToUtf8(settings::ModDir()) + "\\mush_fast.log", std::ios::app);
                      lf << ts << " one " << WideToUtf8(id) << " efc=" << WideToUtf8(efc) << " ms=" << (GetTickCount() - ts) << "\n"; }
                }
            }
            if (p1 >= csv.size()) break;
            p0 = p1 + 1;
        }
        gMushAppliedEffects = applied;
        { std::ofstream lf(WideToUtf8(settings::ModDir()) + "\\mush_fast.log", std::ios::app);
          lf << t0 << " fast apply n=" << applied << " ms=" << (GetTickCount() - t0) << "\n"; }
        SetStatus("快速附加：%d 个效果", applied);
        return applied > 0;
    }
    bool IsPlayerTick(void* fn) {
        int idx = -1;
        return gNamePlayerTick >= 0 && ReadI32((uintptr_t)fn + OFF_NAME, &idx) && idx == gNamePlayerTick;
    }

    void __fastcall hkNativeStatus(void* self, void* stack, void* result) {
        static std::atomic<int> calls{ 0 };
        int n = ++calls;
        static DWORD lastLog = 0;
        DWORD now = GetTickCount();
        if (now - lastLog > 500) {
            lastLog = now;
            std::ofstream lf(WideToUtf8(settings::ModDir()) + "\\native_hits.log", std::ios::app);
            uintptr_t cls = self ? *(uintptr_t*)((uintptr_t)self + OFF_CLASS) : 0;
            char cn[96];
            lf << now << " calls=" << n << " self=" << std::hex << (unsigned long long)(uintptr_t)self << std::dec
               << " cls=" << (cls && ClassName(cls, cn, sizeof cn) ? cn : "?") << "\n";
        }
        oNativeStatus(self, stack, result);
    }


    bool IsGetSkillStatusFn(uintptr_t fn) {
        for (int i = 0; i < gTraceFnCount; ++i)
            if (gTraceFns[i].ptr == fn && gTraceFns[i].nidx == gTraceNameIds[2]) return true;
        return false;
    }

    void BuildSkExtraCache() {
        if (!gFnGetSkill || !gDbInstance) return;
        std::vector<std::wstring> ids;
        const std::string& raw = settings::Get().stickerExtra;
        size_t p0 = 0;
        while (p0 <= raw.size()) {
            size_t p1 = raw.find(',', p0);
            if (p1 == std::string::npos) p1 = raw.size();
            std::string tok = raw.substr(p0, p1 - p0);
            if (!tok.empty()) ids.push_back(Utf8ToWide(tok.c_str()));
            if (p1 >= raw.size()) break;
            p0 = p1 + 1;
        }
        int n = 0, failCount = 0; std::string okIds, failIds;
        for (auto& id : ids) {
            if (n >= 256) break;
            alignas(16) unsigned char q[0x200] = {};
            EngineFStr((FString*)q, id);
            bool ok = CallPE(gDbInstance, gFnGetSkill, q) && *(unsigned char*)(q + 212);
            if (!ok) { ++failCount; failIds += WideToUtf8(id); failIds += ","; continue; }
            memcpy(gSkExtra + (size_t)n * 196, q + 16, 196);
            gSkExtraIds[n] = id;
            {
                // BrgDbSkill.mType is an FString at +0x34 inside the copied 196-byte record.
                std::wstring ty;
                if (!ReadFStr((uintptr_t)(gSkExtra + (size_t)n * 196) + 0x34, &ty)) ty.clear();
                gSkExtraTypes[n] = ty;
            }
            okIds += WideToUtf8(id); okIds += ",";
            ++n;
        }
        gSkExtraCount = n;
        gSkExtraTypeSet.clear();
        for (int i = 0; i < n; ++i) {
            const std::wstring& ty = gSkExtraTypes[i];
            if (ty.empty()) continue;
            bool seen = false;
            for (auto& t : gSkExtraTypeSet) if (t == ty) { seen = true; break; }
            if (!seen) gSkExtraTypeSet.push_back(ty);
        }
        {
            std::ofstream af(WideToUtf8(settings::ModDir()) + "\\sk_extra_ids.log", std::ios::app);
            af << GetTickCount() << " build ok=" << n << " fail=" << failCount << " ids=" << okIds << " failed=" << failIds << "\n";
        }
        // Also build the base 9-slot selection from [sticker] list so it applies live (not only from the save).
        std::vector<std::wstring> baseIds;
        const std::string& braw = settings::Get().stickerSel;
        size_t b0 = 0;
        while (b0 <= braw.size()) {
            size_t b1 = braw.find(',', b0);
            if (b1 == std::string::npos) b1 = braw.size();
            std::string tok = braw.substr(b0, b1 - b0);
            if (!tok.empty()) baseIds.push_back(Utf8ToWide(tok.c_str()));
            if (b1 >= braw.size()) break;
            b0 = b1 + 1;
        }
        int bn = 0;
        for (auto& id : baseIds) {
            if (bn >= 9) break;
            alignas(16) unsigned char q[0x200] = {};
            EngineFStr((FString*)q, id);
            if (!CallPE(gDbInstance, gFnGetSkill, q)) continue;
            if (!*(unsigned char*)(q + 212)) continue;
            memcpy(gSkBase + (size_t)bn * 196, q + 16, 196);
            gSkBaseIds[bn] = id;
            ++bn;
        }
        gSkBaseCount = bn;
        gSkDupDirty.store(true, std::memory_order_relaxed);
        {
            std::ofstream lf(WideToUtf8(settings::ModDir()) + "\\sk_cache.log", std::ios::app);
            lf << GetTickCount() << " cache base=" << bn << " extra=" << n << "\n";
        }
        SetStatus("贴饰缓存：基础 %d 项 / 额外 %d 项", bn, n);
    }

    // ---- Extra stickers for real-equipment consumers -------------------------------------------
    // The old GetSkillStatus hook only rewrote a temporary local SkillArray. These hooks make the
    // extra list flow through the engine's own equipment getters while BrgCommonPawn_CustomChara.
    // GetSkillArray builds its result (engine-allocated TArray<BrgDbSkill>), so every script caller
    // (SkillStatusUpdate, reward/settlement calculations, ContainSkill/Type, IsEnableEqSkill, ...)
    // receives the real equipped stickers plus the extras. Outside that call the getters are untouched,
    // so the sticker grid / save data keep seeing only the real 9 slots.
    int __fastcall hkUdEqCount(void* self, int cindex) {
        int n = oUdEqCount ? oUdEqCount(self, cindex) : 0;
        // Expose extras to every non-UI caller of the real equipment getters, not only inside GetSkillArray:
        // script functions such as BrgPlayerCtrl_CustomChara.CheckEatConsumeCancel (anti negative-mushroom
        // stickers) and BrgPawn_CustomCharaPlayer.IsEnableEqSkill iterate GetEqSkillCount/GetEqSkill directly.
        if (cindex < 0 && tEqMode != 0 && gSkExtraCount > 0 &&
            (!gExtraUd || (uintptr_t)self == gExtraUd) && n >= 0 && n <= 9) {
            return n + gSkExtraCount;
        }
        return n;
    }
    int __fastcall hkUdEqGet(void* self, int index, void* out, int cindex) {
        int r = oUdEqGet ? oUdEqGet(self, index, out, cindex) : 0;
        if (cindex < 0 && tEqMode != 0 && gSkExtraCount > 0 &&
            (!gExtraUd || (uintptr_t)self == gExtraUd) && out) {
            int real = oUdEqCount ? oUdEqCount(self, cindex) : -1;
            if (real >= 0 && real <= 9 && index >= real) {
                int k = index - real;
                if (k >= 0 && k < gSkExtraCount) {
                    EngineFStr((FString*)out, gSkExtraIds[k]);
                    unsigned char* b = (unsigned char*)out;
                    *(int*)(b + 16) = -1 - k;             // mSlot: not a real grid slot (GetSkillArray only reads Mid)
                    *(float*)(b + 20) = 0.0f; *(float*)(b + 24) = 0.0f; *(float*)(b + 28) = 0.0f;
                    return 1;
                }
            }
        }
        return r;
    }
    int __fastcall hkUdContainType(void* self, void* typeFstr, int cindex) {
        int r = oUdContainType ? oUdContainType(self, typeFstr, cindex) : 0;
        if (r) return r;
        if (cindex < 0 && gSkExtraCount > 0 && typeFstr && (!gExtraUd || (uintptr_t)self == gExtraUd)) {
            const FString* fs = (const FString*)typeFstr;
            if (fs->Data && fs->Num > 0) {
                for (auto& t : gSkExtraTypeSet) if (t == fs->Data) return 1;
            }
        }
        return r;
    }
    float __fastcall hkDbSkillArray(void* lvllmttp, void* skillArray) {
        if (!oDbSkillArray) return 0.0f;
        // Include the extra stickers in every equipment-limit calculation: the native function only
        // looks at its input TArray<BrgDbSkill>, so build "real items + extras" on a scratch buffer and
        // run the original computation on that. Needed by item detail (required DEX/STR/... display),
        // blacksmith / shop unlock checks and equip validation.
        if (gSkExtraCount > 0 && skillArray) {
            uintptr_t data = 0; int n = 0;
            memcpy(&data, skillArray, sizeof data);
            memcpy(&n, (const unsigned char*)skillArray + 8, sizeof n);
            if (n >= 0 && n <= 256) {
                static thread_local std::vector<unsigned char> tmp;
                const size_t total = (size_t)n + (size_t)gSkExtraCount;
                tmp.resize(total * 196);
                if (n > 0 && data) memcpy(tmp.data(), (const void*)data, (size_t)n * 196);
                memcpy(tmp.data() + (size_t)n * 196, gSkExtra, (size_t)gSkExtraCount * 196);
                TArrayRaw ta{ (void**)tmp.data(), (int)total, (int)total };
                float res = oDbSkillArray(lvllmttp, &ta);
                return res;
            }
        }
        return oDbSkillArray(lvllmttp, skillArray);
    }
    void* __fastcall hkUdGetRecord(void* self) {
        void* rec = oUdGetRecord ? oUdGetRecord(self) : nullptr;
        if (rec && (!gExtraUd || (uintptr_t)self == gExtraUd)) gPlayerRecord = (uintptr_t)rec;
        return rec;
    }
    int __fastcall hkRecordHasType(void* record, void* typeFstr) {
        int r = oRecordHasType ? oRecordHasType(record, typeFstr) : 0;
        if (r) return r;
        // Same type check as BrgUserData.ContainEqSkillType, but reached directly (death-proof fatal-damage helper
        // calls 0xFD0120 without the vtable). Only augment the current local player's record.
        if (record && gPlayerRecord && (uintptr_t)record == gPlayerRecord && gSkExtraCount > 0 && typeFstr) {
            const FString* fs = (const FString*)typeFstr;
            if (fs->Data && fs->Num > 0) {
                for (auto& t : gSkExtraTypeSet) if (t == fs->Data) return 1;
            }
        }
        return r;
    }
    void __fastcall hkProcessEvent(void* obj, void* fn, void* parms, void* res) {
        if (gMushInfAny.load(std::memory_order_relaxed) && fn && IsPlayerTick(fn)) {
            static DWORD sLastExt = 0;
            DWORD nowExt = GetTickCount();
            if (nowExt - sLastExt >= 1000) {
                sLastExt = nowExt;
                uintptr_t mp = FastPlayerPawn();
                if (mp) ExtendMushroomTimers(mp, nullptr);
            }
        }
        // Fireball Baton player-only hold: runs on the local PlayerTick, resolves the local player's
        // common pawn from the controller (never scans enemies), and only extends the strengthened
        // phase (level == 1) that the player already activated with attack2.
        if (gFireBatonInf.load(std::memory_order_relaxed) && fn && IsPlayerTick(fn) && obj) {
            uintptr_t cp = 0;
            if (!ReadPtr((uintptr_t)obj + 0x858, &cp) || !cp || !ClassStartsWith(cp, "BrgCommonPawn_CustomChara")) {
                uintptr_t lp = 0; cp = 0;
                if (ReadPtr((uintptr_t)obj + 0x82C, &lp) && lp && ClassStartsWith(lp, "BrgPawn_CustomCharaPlayer"))
                    ReadPtr(lp + 6136, &cp);
            }
            if (cp && ClassStartsWith(cp, "BrgCommonPawn_CustomChara")) HoldPlayerFireBatonPowerUp(cp);
        }
        if (gEfcDumpLeft > 0 && GetTickCount() >= gEfcDumpAt) { DumpEfcArray(gEfcDumpPawn, "later"); gEfcDumpAt = GetTickCount() + 3000; --gEfcDumpLeft; }
        if (gHaveWork.load(std::memory_order_relaxed) && !tInPump) {
            bool tick = IsPlayerTick(fn);
            if (tick) gTickSeen = true;
            // Requests only inside PlayerTick; if this build never fires it, fall back to any event after 10 s.
            bool fallback = !gTickSeen && GetTickCount() - gInstallTick > kNoTickFallbackMs;
            bool resolveOk = gNamePlayerTick < 0 || tick || fallback;      // read-only scans: early is fine
            if (resolveOk) {
                tInPump = true;
                if (!gResolved && !gGaveUp) ResolveAll(tick || fallback);
                if ((tick || fallback) && gScanned && !gFaulted) {
                    Request req; bool have = false;
                    {
                        std::lock_guard<std::mutex> lk(gMu);
                        if (!gQueue.empty()) { req = gQueue.front(); gQueue.pop_front(); have = true; }
                    }
                    uintptr_t pc = tick ? (uintptr_t)obj : 0;
                    if (have) {
                        if (req.kind == PART_EQUIP) RunPartEquip(req, pc);
                        else if (req.kind == MUSH_APPLY) ApplyMushEffect(pc, req.a);
                        else if (req.kind == MUSH_APPLY_ALL) FastApplyAll(req.a);
                        else if (req.kind == MUSH_DEBUG) RunMushDebug(pc, req.a);
                        else if (req.kind == MUSH_RAW) RunMushRaw(pc, req.a);
                        else RunAddCurrency(req, pc);
                    }
                    if (tick && (uintptr_t)obj != gLastPawn) {
                        gLastPawn = (uintptr_t)obj;
                        if (gMushBuilt.load()) gMushAutoDone = false;
                        gStkAutoDone = false;
                    }
                    if (gEfcDumpLeft > 0 && GetTickCount() >= gEfcDumpAt) { DumpEfcArray(gEfcDumpPawn, "later"); gEfcDumpAt = GetTickCount() + 3000; --gEfcDumpLeft; }
                    // Preload owned stickers + localized (Chinese) names + final sort on the game
                    // thread, before the user ever opens the sticker page. The overlay/RPC threads
                    // only consume the finished cache and never invoke UE3 functions themselves.
                    // Only on a real PlayerTick (never on the pre-tick fallback event): during early
                    // loading BrgUserData/owned stickers are not ready, and invoking engine UFunctions
                    // from the fallback context stalled startup. Before the first PlayerTick the UI
                    // simply shows the "preparing names" notice.
                    if (tick && (!gSklCacheBuilt.load() || gSklCacheWanted.load())) {
                        if (gFnPsSkillCount && gFnPsSkill && gFnEqSkillCount && gFnEqSkill && gFnSkillName)
                            RefreshStickerCache((uintptr_t)obj);
                    }
                    if (!gMushBuilt.load()) BuildMushList(tick ? (uintptr_t)obj : 0);
                    else if (!gMushAutoDone.load()) {
                        std::vector<std::wstring> want;
                        { std::lock_guard<std::mutex> lk(gMushMu); want = gMushApplyList; }
                        if (want.empty()) gMushAutoDone = true;
                        else {
                            if (!want.empty()) {
                                size_t idx = (size_t)gMushApplyIdx % want.size();
                                ApplyMushEffect(tick ? (uintptr_t)obj : 0, want[idx]);
                                if (++gMushApplyIdx >= (int)want.size()) { gMushApplyIdx = 0; gMushAutoDone = true; }
                            }
                        }
                    }
                }
                static DWORD sSkRetry = 0;
                    if (tick && gFnGetSkill && gDbInstance && gSkExtraCount == 0 && !settings::Get().stickerSel.empty() && GetTickCount() - sSkRetry > 2000) { sSkRetry = GetTickCount(); BuildSkExtraCache(); }
                if (tick && gFnApplySticker && !gStkAutoDone.load() && !settings::Get().stickerSel.empty()) {
                    uintptr_t gi = FindInstance("BrgGameInfo");
                    if (gi) {
                        std::vector<std::wstring> sel;
                        {
                            const std::string& raw = settings::Get().stickerSel;
                            size_t p0 = 0;
                            while (p0 <= raw.size()) {
                                size_t p1 = raw.find(',', p0);
                                if (p1 == std::string::npos) p1 = raw.size();
                                std::string tok = raw.substr(p0, p1 - p0);
                                if (!tok.empty()) sel.push_back(Utf8ToWide(tok.c_str()));
                                if (p1 >= raw.size()) break;
                                p0 = p1 + 1;
                            }
                        }
                        for (auto& id : sel) {
                            alignas(16) unsigned char q[kParmBytes] = {};
                            EngineFStr((FString*)q, id);
                            CallPE(gi, gFnApplySticker, q);
                        }
                        gStkAutoDone = true;
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(gMu);
                    gHaveWork = !gQueue.empty() || (!gResolved && !gGaveUp) || !gMushBuilt.load() || !gMushAutoDone.load()
                        || (!gStkAutoDone.load() && !settings::Get().stickerSel.empty())
                        || !gSklCacheBuilt.load() || gSklCacheWanted.load();
                }
                tInPump = false;
            }
        }
        oProcessEvent(obj, fn, parms, res);
        // numeric buffs: scale the engine's own getters for the local player, so the 9-slot sticker grid is bypassed
        if (parms && gPlayerClass && (fn == (void*)gFnAtkPower || fn == (void*)gFnDefPower || fn == (void*)gFnAtkRate)) {
            uintptr_t op = (uintptr_t)obj;
            uintptr_t cls = op ? *(uintptr_t*)(op + OFF_CLASS) : 0;
            if (!gPlayerClass && cls) {
                char cn[96];
                if (ClassName(cls, cn, sizeof cn) && !strcmp(cn, "BrgPawn_CustomCharaPlayer")) gPlayerClass = cls;
            }
            if (cls == gPlayerClass) {
                if (fn == (void*)gFnAtkPower) {
                    float* r = (float*)((unsigned char*)parms + 16);
                    float m = settings::Get().attackMult;
                    if (m > 0.0f && m != 1.0f) *r *= m;
                }
                else if (fn == (void*)gFnDefPower) {
                    float* r = (float*)((unsigned char*)parms + 0);
                    float m = settings::Get().defenceMult;
                    if (m > 0.0f && m != 1.0f) *r *= m;
                }
                else if (fn == (void*)gFnEquipAddHp) {
                    int* r = (int*)parms;
                    float m = settings::Get().hpMult;
                    if (m > 1.0f && *r > 0) *r = (int)(*r * m);
                }
                else if (fn == (void*)gFnAtkRate) {
                    float* r = (float*)((unsigned char*)parms + 28);
                    float m = settings::Get().attackMult;
                    if (m > 0.0f && m != 1.0f) *r *= m;
                }
            }
        }
    }

    void Enqueue(Request r, const char* what) {
        if (gFaulted) { SetStatus("拒绝 %s：此前游戏调用出错——请保存并重启游戏", what); return; }
        std::lock_guard<std::mutex> lk(gMu);
        gQueue.push_back(std::move(r));
        gHaveWork = true;
        SetStatus("已排队：%s（下一游戏 tick 执行）", what);
    }
}

namespace ue3 {
    bool Install() {
        EnsureBase();
        gInstallTick = GetTickCount();
        FStringAssign = (FStrAssign_t)(gBase + RVA_FSTRING_ASSIGN);
        MH_STATUS st = MH_Initialize();
        if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) { SetStatus("UE3 桥接：MH_Initialize 失败"); return false; }
        void* pe = (void*)(gBase + RVA_PROCESSEVENT);
        void* pi = (void*)(gBase + RVA_PROCESSINTERNAL);
        if (MH_CreateHook(pe, (LPVOID)&hkProcessEvent, (void**)&oProcessEvent) != MH_OK ||
            MH_CreateHook(pi, (LPVOID)&hkProcessInternal, (void**)&oProcessInternal) != MH_OK ||
            MH_EnableHook(pe) != MH_OK || MH_EnableHook(pi) != MH_OK) {
            SetStatus("UE3 桥接：钩子安装失败"); return false;
        }
        // InstallVmCodeHook();    // DISABLED: code-cave patch broke startup; VM trace not needed
        {
            // Extra stickers for real-equipment consumers: hook BrgUserData's native equipment getters.
            struct EH { uintptr_t rva; LPVOID detour; LPVOID* orig; const char* name; } eh[] = {
                { RVA_UD_EQSKILL_COUNT, (LPVOID)&hkUdEqCount,   (LPVOID*)&oUdEqCount,   "BrgUserData.GetEqSkillCount(internal)" },
                { RVA_UD_EQSKILL_GET,   (LPVOID)&hkUdEqGet,     (LPVOID*)&oUdEqGet,     "BrgUserData.GetEqSkill(internal)" },
                { RVA_UD_CONTAIN_EQSKILL_TYPE, (LPVOID)&hkUdContainType, (LPVOID*)&oUdContainType, "BrgUserData.ContainEqSkillType(internal)" },
                { RVA_DB_SKILL_ARRAY, (LPVOID)&hkDbSkillArray, (LPVOID*)&oDbSkillArray, "GetEquipLimitParamRate_DbSkillArray(core)" },
                { RVA_UD_GET_CURRENT_RECORD, (LPVOID)&hkUdGetRecord, (LPVOID*)&oUdGetRecord, "BrgUserData.GetCurrentRecord(vtable+0x1130)" },
                { RVA_RECORD_HAS_SKILL_TYPE, (LPVOID)&hkRecordHasType, (LPVOID*)&oRecordHasType, "RecordHasSkillType(core 0xFD0120)" },
                { RVA_PSITEM_REMOVE_OR_RESET_ID, (LPVOID)&hkPsItemRemoveOrResetId, (LPVOID*)&oPsItemRemoveOrResetId, "BrgUserData.RemovePsItem/ResetPsItemByEitemid(internal)" },
                { RVA_PSITEM_RESET_ENTITY, (LPVOID)&hkPsItemResetEntity, (LPVOID*)&oPsItemResetEntity, "BrgUserData.ResetPsItem(internal)" },
                { RVA_PSITEM_SET_ENTITY, (LPVOID)&hkPsItemSetEntity, (LPVOID*)&oPsItemSetEntity, "BrgUserData.SetPsItem(internal,log-only)" },
                { RVA_RESEARCH_COST_SETTLE, (LPVOID)&hkResearchCostSettle, (LPVOID*)&oResearchCostSettle, "R&D native cost settlement 0x1322100 (materials/money/spirit)" },
            };
            int okCount = 0;
            char lb[160];
            for (auto& e : eh) {
                MH_STATUS cs = MH_CreateHook((LPVOID)(gBase + e.rva), e.detour, e.orig);
                MH_STATUS es = (cs == MH_OK) ? MH_EnableHook((LPVOID)(gBase + e.rva)) : cs;
                snprintf(lb, sizeof lb, "hook %s create=%d enable=%d", e.name, (int)cs, (int)es);
                LogExtraFix(lb);
                if (cs == MH_OK && es == MH_OK) ++okCount;
            }
            gExtraHooksOk = (okCount == 10);
        }
        gHaveWork = true;          // resolve targets on the first player tick            // resolve targets on the first player tick
        SetStatus("UE3 桥接：就绪（等待进入游戏世界）");
        return true;
    }

    bool QueuePartEquip(const std::wstring& site, const std::wstring& ptid) {
        // DebugPartEquip: "All" wipes the inventory and unknown names silently fall through to Head (site 0),
        // so only the five real sites are accepted; "NONE"/empty ids would hand the bag a part with no id.
        static const wchar_t* kSites[] = { L"Head", L"Arm_R", L"Arm_L", L"Body", L"Legs" };
        bool siteOk = false;
        for (auto s : kSites) siteOk |= site == s;
        if (!siteOk || ptid.size() < 4 || ptid.compare(0, 3, L"PT_") != 0 || ptid.find(L"NONE") != std::wstring::npos) {
            SetStatus("试穿被拒绝：槽位或部件 ID 无效");
            return false;
        }
        Enqueue({ PART_EQUIP, site, ptid, 0, 0 }, "try-on");
        return true;
    }
    void QueueAddCurrency(Currency c, int amount) {
        if (c < 0 || c >= CUR_COUNT) return;
        if (c == CUR_RECYCLE) {           // no setter native: apply to the save file when the game closes
            savequeue::Add({ "recycle", std::to_string(amount), "回收点数" });
            SetStatus("回收点数 +%d 已加入队列：退出游戏时写入存档", amount);
            return;
        }
        Enqueue({ ADD_CURRENCY, L"", L"", (int)c, amount }, kCurrencies[c].label);
    }
    const char* CurrencyName(Currency c) { return (c >= 0 && c < CUR_COUNT) ? kCurrencies[c].label : "?"; }
    static_assert(sizeof(kCurrencies) / sizeof(kCurrencies[0]) == CUR_COUNT, "currency table out of sync");
    bool CurrencyAvailable(Currency c) { return c >= 0 && c < CUR_COUNT && gCurFns[c].get && (gCurFns[c].set || c == CUR_RECYCLE); }

    bool MushroomReady() { return gMushBuilt.load(); }
    std::vector<MushroomInfo> Mushrooms() {
        std::lock_guard<std::mutex> lk(gMushMu);
        std::vector<MushroomInfo> out;
        out.reserve(gMushRows.size());
        for (auto& r : gMushRows) out.push_back({ WideToUtf8(r.msrid), WideToUtf8(r.name), WideToUtf8(r.pefcid), WideToUtf8(r.nefcid),
                                                  r.eaten, r.beaten, r.checked, r.haveRow });
        return out;
    }
    void SetMushroomSelection(const std::vector<std::string>& applyIds, const std::vector<std::string>& infIds,
                              const std::vector<std::string>& enhIds) {
        std::lock_guard<std::mutex> lk(gMushMu);
        gMushApplyList.clear();
        gMushInfList.clear();
        gMushEnhList.clear();
        for (auto& s : applyIds) {
            std::wstring w = Utf8ToWide(s.c_str());
            if (!w.empty() && w.rfind(L"MSR_", 0) == 0) gMushApplyList.push_back(w);
        }
        gMushApplyIdx = 0;
        for (auto& s : infIds) if (!s.empty()) gMushInfList.push_back(Utf8ToWide(s.c_str()));
        for (auto& s : enhIds) if (!s.empty()) gMushEnhList.push_back(Utf8ToWide(s.c_str()));
        gMushInfAny = !gMushInfList.empty();
        gMushAutoDone = false;
        {
            std::lock_guard<std::mutex> lk(gMu);
            gHaveWork = true;             // wake the pump so the new selection applies on the next tick
        }
    }
    std::vector<std::string> MushroomApplyList() {
        std::lock_guard<std::mutex> lk(gMushMu);
        std::vector<std::string> out;
        for (auto& s : gMushApplyList) out.push_back(WideToUtf8(s));
        return out;
    }
    std::vector<std::string> MushroomInfList() {
        std::lock_guard<std::mutex> lk(gMushMu);
        std::vector<std::string> out;
        for (auto& s : gMushInfList) out.push_back(WideToUtf8(s));
        return out;
    }
    std::vector<std::string> MushroomEnhList() {
        std::lock_guard<std::mutex> lk(gMushMu);
        std::vector<std::string> out;
        for (auto& s : gMushEnhList) out.push_back(WideToUtf8(s));
        return out;
    }
    std::string RecycleStatus() {
        int soul = 0, live = -1;
        bool soulOk = ReadI32(gBase + RVA_NATIVE_SOUL + OFF_SOUL_RECYCLE, &soul);
        if (gLastUd) CallGetInt(gLastUd, gCurFns[ue3::CUR_RECYCLE].get, false, &live);
        int udv = -1, basev = -1;
        if (gLastUd && gOffRecycleUd > 0) ReadI32(gLastUd + gOffRecycleUd, &udv);
        uintptr_t gi = 0;
        if (gOffGame > 0) { uintptr_t wi = 0; if (gLastPawn && ReadPtr(gLastPawn, &wi)) { int64_t dummy = 0; (void)dummy; } }
        if (gOffRecycleBase > 0) { int dummy = 0; (void)dummy; }
        char buf[256];
        snprintf(buf, sizeof buf, "soul=%d live=%d udOff=%d udVal=%d baseOff=%d ud=%p\n",
                 soulOk ? soul : -1, live, gOffRecycleUd, udv, gOffRecycleBase, (void*)gLastUd);
        return buf;
    }
    void FastApplyMush(const std::vector<std::string>& apply, const std::vector<std::string>& inf, const std::vector<std::string>& enh) {
        {
            std::lock_guard<std::mutex> lk(gMushMu);
            gMushApplyList.clear(); gMushInfList.clear(); gMushEnhList.clear();
            for (auto& x : apply) if (x.rfind("MSR_", 0) == 0) gMushApplyList.push_back(Utf8ToWide(x.c_str()));
            for (auto& x : inf) gMushInfList.push_back(Utf8ToWide(x.c_str()));
            for (auto& x : enh) gMushEnhList.push_back(Utf8ToWide(x.c_str()));
            gMushInfAny = !gMushInfList.empty();
        }
        std::wstring csv;
        for (auto& x : apply) { if (!csv.empty()) csv += L','; csv += Utf8ToWide(x.c_str()); }
        gMushLastCsv = csv;
        gMushAutoDone = true;
        Enqueue({ MUSH_APPLY_ALL, csv, L"", 0, 0 }, "mush fast apply");
    }
    void FastApplySaved() {
        std::vector<std::string> a = MushroomApplyList(), f = MushroomInfList(), e = MushroomEnhList();
        if (a.empty()) { SetStatus("no mushroom selected"); return; }
        FastApplyMush(a, f, e);
    }
    void RequestMushroomRaw(const std::string& efcid) {
        if (efcid.empty()) return;
        Enqueue({ MUSH_RAW, Utf8ToWide(efcid.c_str()), L"", 0, 0 }, "蘑菇原始调用");
    }
    void RequestMushroomDebug(const std::string& msrid) {
        if (msrid.empty()) return;
        Enqueue({ MUSH_DEBUG, Utf8ToWide(msrid.c_str()), L"", 0, 0 }, "蘑菇调试");
    }
    void RequestMushroomApply(const std::string& msrid) {
        if (msrid.empty()) { SetStatus("蘑菇：请先选择一种蘑菇"); return; }
        Enqueue({ MUSH_APPLY, Utf8ToWide(msrid.c_str()), L"", 0, 0 }, "蘑菇效果");
    }
    std::string SkillStickerDump() { return SkillDumpImpl(); }

    void SetSkillStickers(const std::vector<std::string>& ids) {
        std::lock_guard<std::mutex> lk(gSklMu);
        gSklList.clear();
        for (size_t i = 0; i < ids.size(); ++i) {
            if (ids[i].empty()) continue;
            gSklList.push_back({ Utf8ToWide(ids[i].c_str()), (int)gSklList.size(), 0.0f, 0.0f, 0.0f });
        }
        gSklOverride = !gSklList.empty();
    }
    void ClearSkillStickers() {
        std::lock_guard<std::mutex> lk(gSklMu);
        gSklList.clear();
        gSklOverride = false;
    }
    void ResetSkExtraCache() {
        gSkExtraCount = 0;
        gSkDupDirty.store(true, std::memory_order_relaxed);
    }

    std::vector<StickerRow> SkillStickerCache() {
        std::lock_guard<std::mutex> lk(gSklCacheMu);
        std::vector<StickerRow> out;
        out.reserve(gSklCache.size());
        for (auto& r : gSklCache) out.push_back({ WideToUtf8(r.id), WideToUtf8(r.name), r.equipped });
        return out;
    }

    // Runs on the RPC worker (the thread that also serves skl_dump), never on the render or game thread.
    unsigned long long BuffDiagFn(int which) {
        if (which == 0) return gFnAtkPower;
        if (which == 1) return gFnDefPower;
        if (which == 2) return gFnAtkRate;
        return gPlayerClass;
    }

    void ServiceStickerRefresh() {
        // Called every 150 ms by the RPC worker. NEVER call engine functions here: UE3 scripting and
        // GObjects are game-thread-only. Just wake the game-thread pump; it builds the list and names.
        if (gSklCacheWanted.load(std::memory_order_relaxed)) gHaveWork = true;
    }
    void RequestStickerRefresh() {
        gSklCacheWanted = true;
        gHaveWork = true;
    }
    bool SkillStickerReady() { return gSklCacheBuilt.load(); }
    std::string SkillStickerStatus() {
        std::lock_guard<std::mutex> lk(gSklMu);
        char b[128];
        _snprintf_s(b, sizeof b, _TRUNCATE, "override=%d count=%d", (int)gSklOverride.load(), (int)gSklList.size());
        return b;
    }

    std::string MushroomDiag() {
        char b[256];
        _snprintf_s(b, sizeof b, _TRUNCATE,
                    "mushBuilt=%d rows=%d fns book=%d get=%d eat=%d keep=%d info=%d dbg=%d db=%d applied=%d keepHits=%d",
                    (int)gMushBuilt.load(), (int)gMushRows.size(),
                    gFnMushBookList ? 1 : 0, gFnGetMushroom ? 1 : 0, gFnEatMushEfc ? 1 : 0,
                    gFnMushKeepTime ? 1 : 0, gFnMushEatInfo ? 1 : 0, gFnApplyDebugMush ? 1 : 0, gDbInstance ? 1 : 0,
                    gMushApplied.load(), gMushKeepHits.load());
        return b;
    }

    void SetCheat(Cheat c, bool on) {
        if (on && gFaulted) return;
        if (on) gCheatMask |= c; else gCheatMask &= ~c;
    }
    void SetFireBatonInf(bool on) {
        gFireBatonInf = on;
        LogWeaponInf(on ? "feature ENABLED: hold local player's Fireball Baton strengthened phase (level 1 -> timer reset to 0.25; enemies untouched)"
                        : "feature DISABLED: holds released; natural 5 s strengthened -> 18 s weakened countdown restored");
    }
    void SetRdNoConsume(bool on) {
        gRdNoConsume = on;
        LogRdGuard(on ? "R&D no-consume ENABLED: native R&D cost settlement 0x1322100 bypassed (all recipes/materials; money/spirit also not deducted) + UI DeletePossessionMaterial skipped"
                      : "R&D no-consume DISABLED: original material deduction calls pass through");
    }
    bool GetCheat(Cheat c) { return (gCheatMask & c) != 0; }
    bool Faulted() { return gFaulted; }
    bool Ready() { return gResolved; }
    bool Scanned() { return gScanned; }
    bool Unavailable() { return gGaveUp; }
    std::string CheatStats() {
        char b[200];
        _snprintf_s(b, sizeof b, _TRUNCATE, "已拦截：耐久 %d 次，弹药 %d 次，体力 %d 次",
                    gBlocked[0].load(), gBlocked[1].load(), gBlocked[2].load());
        return b;
    }

    std::string Status() { std::lock_guard<std::mutex> lk(gStatusMu); return gStatus; }
    std::string Diag() {
        char b[512];
        _snprintf_s(b, sizeof b, _TRUNCATE,
            "resolved=%d gaveUp=%d faulted=%d tickSeen=%d cheatFns=%d | offsets pawn=%X owner=%X worldinfo=%X game=%X "
            "userdata=%X deadcancel=%X | GObjects=%s GNames=%d",
            (int)gResolved.load(), (int)gGaveUp.load(), (int)gFaulted.load(), (int)gTickSeen.load(), gCheatFnCount,
            gOffCommonPawnPawn, gOffWeaponOwnerPawn, gOffWorldInfo, gOffGame, gOffUserData, gOffDeadCancel,
            gObjects ? "ok" : "not yet", GNames()->Num);
        return b;
    }
}

#pragma once
// Minimal UE3 bridge for LET IT DIE 5.0.1 (BrgGame-Steam.exe). Offsets were found with Ghidra.
#include <string>
#include <vector>

namespace ue3 {
    enum Cheat { DURABILITY = 1, AMMO = 2, STAMINA = 4 };

    bool Install();                         // hook ProcessEvent (game-thread pump) + ProcessInternal (cheats)
    // Queued; executed on the game thread during the player's next PlayerTick.
    // BrgGameInfo.DebugPartEquip (temporary). site: Head|Arm_R|Arm_L|Body|Legs; ptid must be PT_*. false = rejected.
    bool QueuePartEquip(const std::wstring& site, const std::wstring& ptid);
    // Currencies (BrgUserData natives, saved by the game): adds `amount`, clamped to the game's own limit.
    // Bloodnium: the native stat-distribute check spends from the native save-store soul record (+0xB4) plus the
    // current chara record, not from BrgUserData, so the Bloodnium add also writes soul+0xB4 (after verifying it).
    // A UI-only raise lets the stat screen allow an upgrade the native check then rejects with an assert (crash).
    enum Currency { CUR_KILLCOINS, CUR_SPLITHIUM, CUR_BANK, CUR_TANK, CUR_BLOODNIUM, CUR_TDM, CUR_RECYCLE, CUR_COUNT };
    void QueueAddCurrency(Currency c, int amount);
    const char* CurrencyName(Currency c);
    bool CurrencyAvailable(Currency c);     // its game functions were found
    bool Scanned();                         // the game-function lookup has run at least once
    // Live XP is intentionally absent: AddExp only raises the script-side value and the native stat-distribute
    // check then asserts ("body_lvl distribute failed"). Levels are edited in the save instead.

    // ---- mushrooms ----
    struct MushroomInfo {
        std::string msrid, name, pefcid, nefcid;
        bool eaten, beaten, checked, haveRow;
    };
    bool MushroomReady();
    std::vector<MushroomInfo> Mushrooms();          // snapshot of the game's mushroom collection
    void SetMushroomSelection(const std::vector<std::string>& applyIds, const std::vector<std::string>& infIds,
                           const std::vector<std::string>& enhIds = {});
    std::vector<std::string> MushroomApplyList();
    std::vector<std::string> MushroomInfList();
    std::vector<std::string> MushroomEnhList();
    void RequestMushroomApply(const std::string& msrid);   // queued; runs on the next game tick
    void FastApplyMush(const std::vector<std::string>& apply, const std::vector<std::string>& inf, const std::vector<std::string>& enh);  // apply now, no save
    void FastApplySaved();                                  // F8: apply the saved selection without saving
    void RequestMushroomDebug(const std::string& msrid);   // debug present-mushroom path
    void RequestMushroomRaw(const std::string& efcid);      // direct EatMushroomEffect, no infinite
    std::string MushroomDiag();
    std::string RecycleStatus();
    std::string SkillStickerDump();   // owned (ps) and equipped (eq) skill stickers, for the sticker tab
    struct StickerRow { std::string id; std::string name; bool equipped; };
    std::vector<StickerRow> SkillStickerCache();               // owned stickers (cached from the game thread)
    bool SkillStickerReady();                                  // true after the game-thread preload finished
    void RequestStickerRefresh();
    void ServiceStickerRefresh();
    unsigned long long BuffDiagFn(int which);   // 0=atk 1=def 2=rate 3=playerClass (for diagnostics)                            // call from the RPC worker thread
    void SetSkillStickers(const std::vector<std::string>& ids);  // override the equipped sticker list (live)
    void ClearSkillStickers();
    void ResetSkExtraCache();
    std::string SkillStickerStatus();

    void SetCheat(Cheat c, bool on);
    void SetFireBatonInf(bool on);              // player-only: hold an active Fireball Baton PowerUp timer
    void SetRdNoConsume(bool on);               // R&D: block material deductions for part research
    bool GetCheat(Cheat c);
    bool Faulted();                         // an engine call faulted: cheats latched off until restart
    bool Ready();                           // cheat targets resolved
    bool Unavailable();                     // gave up: targets missing in this build
    std::string CheatStats();
    std::string Status();                   // human-readable state for the overlay / RPC
    std::string Diag();
}

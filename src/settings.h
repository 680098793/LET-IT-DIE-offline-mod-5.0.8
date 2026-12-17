#pragma once
// Persistent overlay settings: <game>\Binaries\Win64\lid_mod\settings.ini (next to dinput8.dll).
#include <string>

namespace settings {
    struct Values {
        bool borderless = false;
        bool infDur = false;
        bool infAmmo = false;
        bool infStamina = false;
        bool fireBatonInf = false; // player-only: keep an already active Fireball Baton PowerUp from expiring
        bool rdNoConsume = false;  // R&D (part research): block material deductions from the player's inventory
        bool skipIntro = true;   // block the three unskippable boot logos (MV_UE/MV_GOE/MV_GhM)
        std::string mushApply;
    std::string mushEnh;   // mushrooms whose cooked (enhanced) effect is used             // comma-separated mushroom ids to attach
        std::string mushInf;               // comma-separated mushroom ids with infinite duration
        std::string stickerSel;
        std::string stickerExtra;   // extra skill stickers appended at runtime (beyond the 9-slot grid)
    float attackMult = 1.0f;
    float hpMult = 1.0f;           // HP 上限倍率（每个 tick 写 pawn 的 MaxHP 字段）      // 数值强化：攻击倍率（走 GetAttackPower 返回值的钩子，不占贴饰槽位）
    float defenceMult = 1.0f;     // 防御倍率            // comma-separated skill sticker ids to equip
        std::wstring python;               // pythonw.exe for the save helper ("" = auto-detect)
    };
    Values& Get();
    void Load();                           // call once at startup (worker thread)
    const std::wstring& ModDir();          // ...\Binaries\Win64\lid_mod (created if missing)

    // Single source of truth for cheat toggles (menu, RPC, startup): updates ue3 + the ini.
    // `cheat` is a ue3::Cheat value.
    void SetCheat(int cheat, bool on);
    void SetBorderless(bool on);
    void SetSkipIntro(bool on);
    void SetFireBatonInf(bool on);
    void SetRdNoConsume(bool on);
    void SetMushroomSelection(const std::string& apply, const std::string& inf, const std::string& enh = {});
    void SetStickerSelection(const std::string& ids);
    void SetStickerExtra(const std::string& ids);
    void SetAttackMult(float m);
    void SetDefenceMult(float m);
    void SetHpMult(float m);
    void ApplyCheatsFromSettings();        // after ue3::Install()
}

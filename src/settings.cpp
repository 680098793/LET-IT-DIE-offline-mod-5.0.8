#include "settings.h"

#include <windows.h>
#include <mutex>

#include "ue3.h"

namespace {
    settings::Values gValues;
    std::wstring gModDir;
    std::recursive_mutex gMu;        // menu (render thread), RPC (scanner thread) and the worker all use this

    std::wstring IniPath() { return settings::ModDir() + L"\\settings.ini"; }

    bool ReadBool(const wchar_t* key, bool def) {
        return GetPrivateProfileIntW(L"overlay", key, def ? 1 : 0, IniPath().c_str()) != 0;
    }
    void WriteBool(const wchar_t* key, bool v) {
        WritePrivateProfileStringW(L"overlay", key, v ? L"1" : L"0", IniPath().c_str());
    }
    std::string ReadStr(const wchar_t* section, const wchar_t* key) {
        // Long runtime lists (especially [sticker] extra) outgrew 2048 wchars: the last IDs were
        // silently cut off mid-token and failed BrgDbSkill lookup. Keep a generous buffer instead.
        wchar_t buf[16384] = L"";
        GetPrivateProfileStringW(section, key, L"", buf, (DWORD)(sizeof(buf) / sizeof(buf[0])), IniPath().c_str());
        int n = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
        std::string s(n > 1 ? n - 1 : 0, '\0');
        if (n > 1) WideCharToMultiByte(CP_UTF8, 0, buf, -1, &s[0], n, nullptr, nullptr);
        return s;
    }
    void WriteStr(const wchar_t* section, const wchar_t* key, const std::string& val) {
        int n = MultiByteToWideChar(CP_UTF8, 0, val.c_str(), (int)val.size(), nullptr, 0);
        std::wstring w(n > 0 ? n : 0, L'\0');
        if (n > 0) MultiByteToWideChar(CP_UTF8, 0, val.c_str(), (int)val.size(), &w[0], n);
        WritePrivateProfileStringW(section, key, w.c_str(), IniPath().c_str());
    }
    std::vector<std::string> SplitList(const std::string& s) {
        std::vector<std::string> out;
        size_t p = 0;
        while (p <= s.size()) {
            size_t q = s.find(',', p);
            std::string part = s.substr(p, q == std::string::npos ? std::string::npos : q - p);
            size_t a = part.find_first_not_of(" \t");
            size_t b = part.find_last_not_of(" \t");
            if (a != std::string::npos) out.push_back(part.substr(a, b - a + 1));
            if (q == std::string::npos) break;
            p = q + 1;
        }
        return out;
    }
}

namespace settings {
    Values& Get() { return gValues; }

    // First call happens in DllMain (before any of our threads exist); afterwards the string is read-only.
    const std::wstring& ModDir() {
        if (gModDir.empty()) {
            HMODULE self = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)&ModDir, &self);
            wchar_t path[MAX_PATH] = L"";
            GetModuleFileNameW(self, path, MAX_PATH);
            std::wstring dir(path);
            dir = dir.substr(0, dir.find_last_of(L"\\/"));
            gModDir = dir + L"\\lid_mod";
            CreateDirectoryW(gModDir.c_str(), nullptr);
        }
        return gModDir;
    }

    void Load() {
        std::lock_guard<std::recursive_mutex> lk(gMu);
        gValues.borderless = ReadBool(L"borderless", false);
        gValues.infDur     = ReadBool(L"infinite_durability", false);
        gValues.infAmmo    = ReadBool(L"infinite_ammo", false);
        gValues.infStamina = ReadBool(L"infinite_stamina", false);
        gValues.fireBatonInf = ReadBool(L"firebaton_powerup_inf", false);
        gValues.rdNoConsume = ReadBool(L"rd_no_consume", false);
        gValues.skipIntro  = ReadBool(L"skip_intro", true);
        wchar_t py[MAX_PATH] = L"";
        GetPrivateProfileStringW(L"save_helper", L"python", L"", py, MAX_PATH, IniPath().c_str());
        gValues.python = py;
        gValues.mushApply = ReadStr(L"mushroom", L"apply");
    gValues.mushEnh = ReadStr(L"mushroom", L"enh");
        gValues.mushInf   = ReadStr(L"mushroom", L"inf");
        gValues.stickerSel = ReadStr(L"sticker", L"list");
        gValues.stickerExtra = ReadStr(L"sticker", L"extra");
        gValues.attackMult = (float)atof(ReadStr(L"buff", L"atk_mult").c_str());
        gValues.defenceMult = (float)atof(ReadStr(L"buff", L"def_mult").c_str());
        gValues.hpMult = (float)atof(ReadStr(L"buff", L"hp_mult").c_str());
        if (gValues.hpMult <= 0.0f) gValues.hpMult = 1.0f;
        if (gValues.attackMult <= 0.0f) gValues.attackMult = 1.0f;
        if (gValues.defenceMult <= 0.0f) gValues.defenceMult = 1.0f;
    }

    void Save() {
        std::lock_guard<std::recursive_mutex> lk(gMu);
        WriteBool(L"borderless", gValues.borderless);
        WriteBool(L"infinite_durability", gValues.infDur);
        WriteBool(L"infinite_ammo", gValues.infAmmo);
        WriteBool(L"infinite_stamina", gValues.infStamina);
        WriteBool(L"firebaton_powerup_inf", gValues.fireBatonInf);
        WriteBool(L"rd_no_consume", gValues.rdNoConsume);
        WriteBool(L"skip_intro", gValues.skipIntro);
        WritePrivateProfileStringW(L"save_helper", L"python", gValues.python.c_str(), IniPath().c_str());
        WriteStr(L"mushroom", L"apply", gValues.mushApply);
    WriteStr(L"mushroom", L"enh", gValues.mushEnh);
        WriteStr(L"mushroom", L"inf", gValues.mushInf);
        WriteStr(L"sticker", L"list", gValues.stickerSel);
        WriteStr(L"sticker", L"extra", gValues.stickerExtra);
        WriteStr(L"buff", L"atk_mult", std::to_string(gValues.attackMult));
        WriteStr(L"buff", L"def_mult", std::to_string(gValues.defenceMult));
        WriteStr(L"buff", L"hp_mult", std::to_string(gValues.hpMult));
        // drop keys from the old whole-menu mushroom toggles
        WritePrivateProfileStringW(L"overlay", L"mushroom_infinite", nullptr, IniPath().c_str());
        WritePrivateProfileStringW(L"overlay", L"mushroom_auto", nullptr, IniPath().c_str());
        WritePrivateProfileStringW(L"mushroom", L"selected", nullptr, IniPath().c_str());
    }

    void SetCheat(int cheat, bool on) {
        std::lock_guard<std::recursive_mutex> lk(gMu);
        // While the bridge is latched off after a fault, keep the user's saved choice for the next launch.
        if (ue3::Faulted()) return;
        ue3::SetCheat((ue3::Cheat)cheat, on);
        if (cheat == ue3::DURABILITY) gValues.infDur = on;
        if (cheat == ue3::AMMO)       gValues.infAmmo = on;
        if (cheat == ue3::STAMINA)    gValues.infStamina = on;
        Save();
    }

    void SetBorderless(bool on) {
        std::lock_guard<std::recursive_mutex> lk(gMu);
        gValues.borderless = on;
        Save();
    }

    void SetSkipIntro(bool on) {
        std::lock_guard<std::recursive_mutex> lk(gMu);
        gValues.skipIntro = on;
        Save();
    }

    void SetFireBatonInf(bool on) {
        std::lock_guard<std::recursive_mutex> lk(gMu);
        gValues.fireBatonInf = on;
        ue3::SetFireBatonInf(on);
        Save();
    }
    void SetRdNoConsume(bool on) {
        std::lock_guard<std::recursive_mutex> lk(gMu);
        gValues.rdNoConsume = on;
        ue3::SetRdNoConsume(on);
        Save();
    }

    void SetStickerSelection(const std::string& ids) {
        std::lock_guard<std::recursive_mutex> lk(gMu);
        gValues.stickerSel = ids;
        ue3::SetSkillStickers(SplitList(ids));
        ue3::RequestStickerRefresh();
        Save();
    }

    void SetStickerExtra(const std::string& ids) {
        std::lock_guard<std::recursive_mutex> lk(gMu);
        gValues.stickerExtra = ids;
        ue3::ResetSkExtraCache();
        Save();
    }

    void SetMushroomSelection(const std::string& apply, const std::string& inf, const std::string& enh) {
        std::lock_guard<std::recursive_mutex> lk(gMu);
        gValues.mushApply = apply;
    gValues.mushEnh = enh;
        gValues.mushInf = inf;
        ue3::SetMushroomSelection(SplitList(apply), SplitList(inf), SplitList(enh));
        Save();
    }

    void SetAttackMult(float m) {
        if (m < 0.1f) m = 0.1f;
        if (m > 100.0f) m = 100.0f;
        std::lock_guard<std::recursive_mutex> lk(gMu);
        gValues.attackMult = m;
        Save();
    }
    void SetDefenceMult(float m) {
        if (m < 0.1f) m = 0.1f;
        if (m > 100.0f) m = 100.0f;
        std::lock_guard<std::recursive_mutex> lk(gMu);
        gValues.defenceMult = m;
        Save();
    }
    void SetHpMult(float m) {
        if (m < 1.0f) m = 1.0f;
        if (m > 100.0f) m = 100.0f;
        std::lock_guard<std::recursive_mutex> lk(gMu);
        gValues.hpMult = m;
        Save();
    }
    void ApplyCheatsFromSettings() {
        std::lock_guard<std::recursive_mutex> lk(gMu);
        ue3::SetCheat(ue3::DURABILITY, gValues.infDur);
        ue3::SetCheat(ue3::AMMO, gValues.infAmmo);
        ue3::SetCheat(ue3::STAMINA, gValues.infStamina);
        ue3::SetFireBatonInf(gValues.fireBatonInf);
        ue3::SetRdNoConsume(gValues.rdNoConsume);
        ue3::SetMushroomSelection(SplitList(gValues.mushApply), SplitList(gValues.mushInf), SplitList(gValues.mushEnh));
        ue3::SetSkillStickers(SplitList(gValues.stickerSel));
    }
}

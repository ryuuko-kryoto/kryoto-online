// ============================================================
// KryotoOnline plugin -- achievement tracking
//
// gbe_fork-style achievement persistence for games running
// through KryotoOnline. Intercepts ISteamUserStats calls
// (SetAchievement, GetAchievement, StoreStats, ...) and
// persists earned/unlocked state to disk so it survives
// game restarts.
//
// Files (all beside the game executable):
//
//   steam_settings/achievements.json   achievement definitions
//   steam_settings/user_achievements.json  per-user earned state
//
// kryoto-online.ini:
//
//   [Achievements]
//   Enabled=true
//   DefinitionsFile=steam_settings\achievements.json
//   UserStateFile=steam_settings\user_achievements.json
//
// The definitions file is optional: when missing, every
// achievement name the game passes to SetAchievement is
// tracked automatically. When present, only listed names are
// tracked and hidden achievements are reported as not earned
// until unlocked.
// ============================================================
#include <Windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <map>
#include <vector>
#include <string>
#include <mutex>
#include <chrono>
#include <fstream>

#include "../../include/MinHook.h"
#include "../../include/kryoto_plugin.h"
#include "../../include/sdk/isteamclient.h"
#include "../../include/sdk/isteamuserstats.h"

#define LOG(...) do { if (g_Log) g_Log(__VA_ARGS__); } while (0)

static KRYOTO_LogFn g_Log = nullptr;

// ============================================================
// Minimal JSON parser/writer
//
// Handles objects, arrays, strings, numbers, booleans, null.
// Enough for achievements.json and user_achievements.json.
// ============================================================
namespace json {

struct Value {
    enum Type { Null, False, True, Number, String, Array, Object } type = Null;
    double num = 0;
    std::string str;
    std::vector<Value> arr;
    std::map<std::string, Value> obj;

    bool isObject() const { return type == Object; }
    bool isArray() const { return type == Array; }
    bool isString() const { return type == String; }
    bool isNumber() const { return type == Number; }
    bool isBool() const { return type == True || type == False; }
    bool asBool() const { return type == True; }
    double asNumber() const { return num; }
    const std::string& asString() const { return str; }

    const Value* find(const char* key) const {
        if (!isObject()) return nullptr;
        auto it = obj.find(key);
        return it == obj.end() ? nullptr : &it->second;
    }
};

struct Parser {
    const char* p;
    const char* end;

    Parser(const char* text) : p(text), end(text + strlen(text)) {}

    void skipWs() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    }

    bool parse(Value& out) {
        skipWs();
        if (p >= end) return false;
        switch (*p) {
            case '{': return parseObject(out);
            case '[': return parseArray(out);
            case '"': return parseString(out);
            case 't': return parseTrue(out);
            case 'f': return parseFalse(out);
            case 'n': return parseNull(out);
            default:  return parseNumber(out);
        }
    }

    bool parseObject(Value& out) {
        if (*p != '{') return false;
        out.type = Value::Object;
        ++p; skipWs();
        if (*p == '}') { ++p; return true; }
        while (true) {
            skipWs();
            if (*p != '"') return false;
            Value key;
            if (!parseString(key)) return false;
            skipWs();
            if (*p != ':') return false;
            ++p;
            Value val;
            if (!parse(val)) return false;
            out.obj[key.str] = val;
            skipWs();
            if (*p == '}') { ++p; return true; }
            if (*p != ',') return false;
            ++p;
        }
    }

    bool parseArray(Value& out) {
        if (*p != '[') return false;
        out.type = Value::Array;
        ++p; skipWs();
        if (*p == ']') { ++p; return true; }
        while (true) {
            Value val;
            if (!parse(val)) return false;
            out.arr.push_back(val);
            skipWs();
            if (*p == ']') { ++p; return true; }
            if (*p != ',') return false;
            ++p;
        }
    }

    bool parseString(Value& out) {
        if (*p != '"') return false;
        ++p;
        std::string s;
        while (p < end && *p != '"') {
            if (*p == '\\') {
                ++p;
                if (p >= end) return false;
                switch (*p) {
                    case '"':  s += '"'; break;
                    case '\\': s += '\\'; break;
                    case '/':  s += '/'; break;
                    case 'b':  s += '\b'; break;
                    case 'f':  s += '\f'; break;
                    case 'n':  s += '\n'; break;
                    case 'r':  s += '\r'; break;
                    case 't':  s += '\t'; break;
                    case 'u': {
                        if (p + 4 >= end) return false;
                        unsigned int cp = 0;
                        for (int i = 0; i < 4; ++i) {
                            char c = p[1 + i];
                            cp <<= 4;
                            if (c >= '0' && c <= '9') cp += c - '0';
                            else if (c >= 'a' && c <= 'f') cp += c - 'a' + 10;
                            else if (c >= 'A' && c <= 'F') cp += c - 'A' + 10;
                            else return false;
                        }
                        p += 4;
                        if (cp < 0x80) s += (char)cp;
                        else if (cp < 0x800) { s += (char)(0xC0 | (cp >> 6)); s += (char)(0x80 | (cp & 0x3F)); }
                        else { s += (char)(0xE0 | (cp >> 12)); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F)); }
                        break;
                    }
                    default: return false;
                }
            } else {
                s += *p;
            }
            ++p;
        }
        if (p >= end) return false;
        ++p;
        out.type = Value::String;
        out.str = s;
        return true;
    }

    bool parseTrue(Value& out) {
        if (strncmp(p, "true", 4) == 0) { p += 4; out.type = Value::True; return true; }
        return false;
    }

    bool parseFalse(Value& out) {
        if (strncmp(p, "false", 5) == 0) { p += 5; out.type = Value::False; return true; }
        return false;
    }

    bool parseNull(Value& out) {
        if (strncmp(p, "null", 4) == 0) { p += 4; out.type = Value::Null; return true; }
        return false;
    }

    bool parseNumber(Value& out) {
        const char* start = p;
        if (*p == '-') ++p;
        while (p < end && (*p >= '0' && *p <= '9')) ++p;
        if (p < end && *p == '.') { ++p; while (p < end && (*p >= '0' && *p <= '9')) ++p; }
        if (p < end && (*p == 'e' || *p == 'E')) { ++p; if (p < end && (*p == '+' || *p == '-')) ++p; while (p < end && (*p >= '0' && *p <= '9')) ++p; }
        std::string numStr(start, p - start);
        out.type = Value::Number;
        out.num = std::stod(numStr);
        return true;
    }
};

std::string escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if ((unsigned char)c < 0x20) {
                    char buf[8];
                    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "\\u%04x", c);
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    return out;
}

std::string stringify(const Value& v, int indent = 0) {
    std::string out;
    std::string pad(indent * 2, ' ');
    std::string pad2((indent + 1) * 2, ' ');
    switch (v.type) {
        case Value::Object:
            out += "{\n";
            if (!v.obj.empty()) {
                bool first = true;
                for (auto& kv : v.obj) {
                    if (!first) out += ",\n";
                    first = false;
                    out += pad2 + "\"" + escape(kv.first) + "\": " + stringify(kv.second, indent + 1);
                }
                out += "\n" + pad;
            }
            out += "}";
            break;
        case Value::Array:
            out += "[\n";
            if (!v.arr.empty()) {
                for (size_t i = 0; i < v.arr.size(); ++i) {
                    if (i) out += ",\n";
                    out += pad2 + stringify(v.arr[i], indent + 1);
                }
                out += "\n" + pad;
            }
            out += "]";
            break;
        case Value::String:
            out += "\"" + escape(v.str) + "\"";
            break;
        case Value::Number:
            if (v.num == (int)v.num)
                out += std::to_string((int)v.num);
            else
                out += std::to_string(v.num);
            break;
        case Value::True:  out += "true"; break;
        case Value::False: out += "false"; break;
        case Value::Null:  out += "null"; break;
    }
    return out;
}

} // namespace json

// ============================================================
// Paths & config
// ============================================================
static char g_ExeDir[MAX_PATH] = { 0 };
static char g_DefsPath[MAX_PATH] = { 0 };
static char g_UserStatePath[MAX_PATH] = { 0 };
static bool g_AchievementsEnabled = true;

static void InitPaths()
{
    if (GetModuleFileNameA(nullptr, g_ExeDir, MAX_PATH) == 0) return;
    char* slash = strrchr(g_ExeDir, '\\');
    if (slash) *slash = '\0';

    _snprintf_s(g_DefsPath, sizeof(g_DefsPath), _TRUNCATE, "%s\\steam_settings\\achievements.json", g_ExeDir);
    _snprintf_s(g_UserStatePath, sizeof(g_UserStatePath), _TRUNCATE, "%s\\steam_settings\\user_achievements.json", g_ExeDir);
}

static void ReadConfig()
{
    char iniPath[MAX_PATH] = { 0 };
    _snprintf_s(iniPath, sizeof(iniPath), _TRUNCATE, "%s\\kryoto-online.ini", g_ExeDir);
    if (GetFileAttributesA(iniPath) == INVALID_FILE_ATTRIBUTES) return;

    char buf[16] = { 0 };
    GetPrivateProfileStringA("Achievements", "Enabled", "true", buf, sizeof(buf), iniPath);
    g_AchievementsEnabled = (_stricmp(buf, "true") == 0 || _stricmp(buf, "1") == 0 ||
                             _stricmp(buf, "yes") == 0 || _stricmp(buf, "on") == 0);

    GetPrivateProfileStringA("Achievements", "DefinitionsFile", g_DefsPath, buf, sizeof(buf), iniPath);
    if (buf[0]) _snprintf_s(g_DefsPath, sizeof(g_DefsPath), _TRUNCATE, "%s", buf);

    GetPrivateProfileStringA("Achievements", "UserStateFile", g_UserStatePath, buf, sizeof(buf), iniPath);
    if (buf[0]) _snprintf_s(g_UserStatePath, sizeof(g_UserStatePath), _TRUNCATE, "%s", buf);
}

// ============================================================
// Achievement state
// ============================================================
struct AchievementState {
    bool earned = false;
    uint32_t unlockTime = 0;
    uint32_t curProgress = 0;
    uint32_t maxProgress = 0;
};

typedef std::map<std::string, AchievementState> AchMap;
static AchMap g_Achievements;
static std::mutex g_AchMutex;
static std::vector<std::string> g_DefinitionNames;
static std::map<std::string, std::string> g_DisplayNames;
static std::map<std::string, std::string> g_Descriptions;
static std::map<std::string, bool> g_HiddenFlags;

static uint32_t NowUnix()
{
    return (uint32_t)std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

static void LoadDefinitions()
{
    FILE* f = nullptr;
    if (fopen_s(&f, g_DefsPath, "rb") != 0 || !f) return;

    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0) { fclose(f); return; }

    std::vector<char> buf(len + 1);
    size_t rd = fread(buf.data(), 1, len, f);
    buf[rd] = '\0';
    fclose(f);

    json::Value root;
    json::Parser p(buf.data());
    if (!p.parse(root)) {
        LOG("[Achievements] failed to parse %s", g_DefsPath);
        return;
    }

    const json::Value* arr = root.find("achievements");
    const json::Value* topArr = nullptr;
    if (!arr || !arr->isArray()) {
        topArr = root.isArray() ? &root : nullptr;
    }

    const std::vector<json::Value>* items = nullptr;
    if (arr && arr->isArray()) items = &arr->arr;
    else if (topArr) items = &topArr->arr;

    if (items) {
        for (auto& v : *items) {
            const json::Value* name = v.find("name");
            if (name && name->isString()) {
                g_DefinitionNames.push_back(name->asString());
                if (const json::Value* dn = v.find("display_name"))
                    g_DisplayNames[name->asString()] = dn->asString();
                if (const json::Value* d = v.find("description"))
                    g_Descriptions[name->asString()] = d->asString();
                if (const json::Value* h = v.find("hidden"))
                    g_HiddenFlags[name->asString()] = h->asBool();
            }
        }
    }

    LOG("[Achievements] loaded %zu achievement definitions from %s", g_DefinitionNames.size(), g_DefsPath);
}

static void LoadUserState()
{
    std::lock_guard<std::mutex> lock(g_AchMutex);

    FILE* f = nullptr;
    if (fopen_s(&f, g_UserStatePath, "rb") != 0 || !f) return;

    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0) { fclose(f); return; }

    std::vector<char> buf(len + 1);
    size_t rd = fread(buf.data(), 1, len, f);
    buf[rd] = '\0';
    fclose(f);

    json::Value root;
    json::Parser p(buf.data());
    if (!p.parse(root)) {
        LOG("[Achievements] failed to parse %s", g_UserStatePath);
        return;
    }

    if (!root.isObject()) return;

    for (auto& kv : root.obj) {
        const json::Value* val = kv.second.find("earned");
        AchievementState st;
        st.earned = val ? val->asBool() : false;
        const json::Value* t = kv.second.find("unlock_time");
        st.unlockTime = t ? (uint32_t)t->asNumber() : 0;
        const json::Value* cp = kv.second.find("cur_progress");
        st.curProgress = cp ? (uint32_t)cp->asNumber() : 0;
        const json::Value* mp = kv.second.find("max_progress");
        st.maxProgress = mp ? (uint32_t)mp->asNumber() : 0;
        g_Achievements[kv.first] = st;
    }

    LOG("[Achievements] loaded %zu user achievement states from %s", g_Achievements.size(), g_UserStatePath);
}

static void SaveUserStateLocked()
{
    char dir[MAX_PATH] = { 0 };
    _snprintf_s(dir, sizeof(dir), _TRUNCATE, "%s", g_UserStatePath);
    char* slash = strrchr(dir, '\\');
    if (slash) *slash = '\0';
    CreateDirectoryA(dir, nullptr);

    json::Value root;
    root.type = json::Value::Object;
    for (auto& kv : g_Achievements) {
        json::Value st;
        st.type = json::Value::Object;
        st.obj["earned"].type = kv.second.earned ? json::Value::True : json::Value::False;
        st.obj["unlock_time"].type = json::Value::Number;
        st.obj["unlock_time"].num = (double)kv.second.unlockTime;
        st.obj["cur_progress"].type = json::Value::Number;
        st.obj["cur_progress"].num = (double)kv.second.curProgress;
        st.obj["max_progress"].type = json::Value::Number;
        st.obj["max_progress"].num = (double)kv.second.maxProgress;
        root.obj[kv.first] = st;
    }

    std::string text = json::stringify(root) + "\n";
    FILE* f = nullptr;
    if (fopen_s(&f, g_UserStatePath, "wb") != 0 || !f) {
        LOG("[Achievements] failed to write %s", g_UserStatePath);
        return;
    }
    fwrite(text.data(), 1, text.size(), f);
    fclose(f);
}

static void SetState(const char* name, bool earned, uint32_t unlockTime)
{
    std::lock_guard<std::mutex> lock(g_AchMutex);
    AchievementState& st = g_Achievements[name];
    st.earned = earned;
    if (earned && unlockTime != 0) st.unlockTime = unlockTime;
    else if (!earned) st.unlockTime = 0;
    SaveUserStateLocked();
}

static AchievementState* GetStateLocked(const char* name)
{
    auto it = g_Achievements.find(name);
    return it == g_Achievements.end() ? nullptr : &it->second;
}

static bool IsKnown(const char* name)
{
    if (g_DefinitionNames.empty()) return true;
    for (auto& n : g_DefinitionNames) if (n == name) return true;
    return false;
}

static bool IsHidden(const char* name)
{
    auto it = g_HiddenFlags.find(name);
    return it != g_HiddenFlags.end() && it->second;
}

// ============================================================
// ISteamUserStats vtable hooks
//
// Slot numbers for ISteamUserStats_INTERFACE_VERSION013:
//   0  GetStat(int32)
//   1  GetStat(float)
//   2  SetStat(int32)
//   3  SetStat(float)
//   4  UpdateAvgRateStat
//   5  GetAchievement
//   6  SetAchievement
//   7  ClearAchievement
//   8  GetAchievementAndUnlockTime
//   9  StoreStats
//  10  GetAchievementIcon
//  11  GetAchievementDisplayAttribute
//  12  IndicateAchievementProgress
//  13  GetNumAchievements
//  14  GetAchievementName
//  15  RequestUserStats
//  16  GetUserStat(int32)
//  17  GetUserStat(float)
//  18  GetUserAchievement
//  19  GetUserAchievementAndUnlockTime
//  20  ResetAllStats
// ============================================================

#if defined(_M_IX86)
#  define KCC       __fastcall
#  define KTHIS     void* self, void* /*edx*/
#  define KSELF(s)  s, nullptr
#else
#  define KCC
#  define KTHIS     void* self
#  define KSELF(s)  s
#endif

typedef bool(KCC* Fn_GetAchievement)(KTHIS, const char*, bool*);
typedef bool(KCC* Fn_SetAchievement)(KTHIS, const char*);
typedef bool(KCC* Fn_ClearAchievement)(KTHIS, const char*);
typedef bool(KCC* Fn_GetAchievementAndUnlockTime)(KTHIS, const char*, bool*, uint32*);
typedef bool(KCC* Fn_StoreStats)(KTHIS);
typedef bool(KCC* Fn_IndicateAchievementProgress)(KTHIS, const char*, uint32, uint32);

static Fn_GetAchievement                        g_OrigGetAchievement = nullptr;
static Fn_SetAchievement                        g_OrigSetAchievement = nullptr;
static Fn_ClearAchievement                      g_OrigClearAchievement = nullptr;
static Fn_GetAchievementAndUnlockTime           g_OrigGetAchievementAndUnlockTime = nullptr;
static Fn_StoreStats                            g_OrigStoreStats = nullptr;
static Fn_IndicateAchievementProgress           g_OrigIndicateAchievementProgress = nullptr;

static void* g_StatsIface = nullptr;

template <int I>
static bool KCC Hooked_GetAchievement(KTHIS, const char* pchName, bool* pbAchieved)
{
    if (!g_AchievementsEnabled || !pchName || !IsKnown(pchName) || !pbAchieved)
        return g_OrigGetAchievement(KSELF(self), pchName, pbAchieved);

    *pbAchieved = false;
    AchievementState* st = GetStateLocked(pchName);
    if (st) *pbAchieved = st->earned;
    return true;
}

template <int I>
static bool KCC Hooked_SetAchievement(KTHIS, const char* pchName)
{
    if (!g_AchievementsEnabled || !pchName || !IsKnown(pchName))
        return g_OrigSetAchievement(KSELF(self), pchName);

    AchievementState* st = GetStateLocked(pchName);
    if (!st || !st->earned) {
        SetState(pchName, true, NowUnix());
        LOG("[Achievements] %s unlocked", pchName);
    }
    return true;
}

template <int I>
static bool KCC Hooked_ClearAchievement(KTHIS, const char* pchName)
{
    if (!g_AchievementsEnabled || !pchName || !IsKnown(pchName))
        return g_OrigClearAchievement(KSELF(self), pchName);

    SetState(pchName, false, 0);
    LOG("[Achievements] %s cleared", pchName);
    return true;
}

template <int I>
static bool KCC Hooked_GetAchievementAndUnlockTime(KTHIS, const char* pchName, bool* pbAchieved, uint32* punUnlockTime)
{
    if (!g_AchievementsEnabled || !pchName || !IsKnown(pchName) || !pbAchieved)
        return g_OrigGetAchievementAndUnlockTime(KSELF(self), pchName, pbAchieved, punUnlockTime);

    *pbAchieved = false;
    if (punUnlockTime) *punUnlockTime = 0;

    AchievementState* st = GetStateLocked(pchName);
    if (st) {
        *pbAchieved = st->earned;
        if (punUnlockTime) *punUnlockTime = st->unlockTime;
    }
    return true;
}

template <int I>
static bool KCC Hooked_StoreStats(KTHIS)
{
    return g_OrigStoreStats(KSELF(self));
}

template <int I>
static bool KCC Hooked_IndicateAchievementProgress(KTHIS, const char* pchName, uint32 nCurProgress, uint32 nMaxProgress)
{
    if (!g_AchievementsEnabled || !pchName || !IsKnown(pchName))
        return g_OrigIndicateAchievementProgress(KSELF(self), pchName, nCurProgress, nMaxProgress);

    {
        std::lock_guard<std::mutex> lock(g_AchMutex);
        AchievementState& st = g_Achievements[pchName];
        st.curProgress = nCurProgress;
        st.maxProgress = nMaxProgress;
    }
    SaveUserStateLocked();
    return g_OrigIndicateAchievementProgress(KSELF(self), pchName, nCurProgress, nMaxProgress);
}

static bool InstallStatsHooks()
{
    if (!g_StatsIface) return false;
    void** vtable = *reinterpret_cast<void***>(g_StatsIface);
    if (!vtable) return false;

    MH_STATUS s;

    s = MH_CreateHook(vtable[5], (void*)&Hooked_GetAchievement<0>, (void**)&g_OrigGetAchievement);
    if (s != MH_OK) { LOG("[Achievements] GetAchievement hook failed: %d", s); return false; }
    s = MH_EnableHook(vtable[5]);
    if (s != MH_OK) { LOG("[Achievements] GetAchievement enable failed: %d", s); return false; }

    s = MH_CreateHook(vtable[6], (void*)&Hooked_SetAchievement<0>, (void**)&g_OrigSetAchievement);
    if (s != MH_OK) { LOG("[Achievements] SetAchievement hook failed: %d", s); return false; }
    s = MH_EnableHook(vtable[6]);
    if (s != MH_OK) { LOG("[Achievements] SetAchievement enable failed: %d", s); return false; }

    s = MH_CreateHook(vtable[7], (void*)&Hooked_ClearAchievement<0>, (void**)&g_OrigClearAchievement);
    if (s != MH_OK) { LOG("[Achievements] ClearAchievement hook failed: %d", s); return false; }
    s = MH_EnableHook(vtable[7]);
    if (s != MH_OK) { LOG("[Achievements] ClearAchievement enable failed: %d", s); return false; }

    s = MH_CreateHook(vtable[8], (void*)&Hooked_GetAchievementAndUnlockTime<0>, (void**)&g_OrigGetAchievementAndUnlockTime);
    if (s != MH_OK) { LOG("[Achievements] GetAchievementAndUnlockTime hook failed: %d", s); return false; }
    s = MH_EnableHook(vtable[8]);
    if (s != MH_OK) { LOG("[Achievements] GetAchievementAndUnlockTime enable failed: %d", s); return false; }

    s = MH_CreateHook(vtable[9], (void*)&Hooked_StoreStats<0>, (void**)&g_OrigStoreStats);
    if (s != MH_OK) { LOG("[Achievements] StoreStats hook failed: %d", s); return false; }
    s = MH_EnableHook(vtable[9]);
    if (s != MH_OK) { LOG("[Achievements] StoreStats enable failed: %d", s); return false; }

    s = MH_CreateHook(vtable[12], (void*)&Hooked_IndicateAchievementProgress<0>, (void**)&g_OrigIndicateAchievementProgress);
    if (s != MH_OK) { LOG("[Achievements] IndicateAchievementProgress hook failed: %d", s); return false; }
    s = MH_EnableHook(vtable[12]);
    if (s != MH_OK) { LOG("[Achievements] IndicateAchievementProgress enable failed: %d", s); return false; }

    LOG("[Achievements] ISteamUserStats vtable hooks installed");
    return true;
}

// ============================================================
// Plugin ABI entry points
// ============================================================
extern "C" __declspec(dllexport) int __cdecl KRYOTO_PluginInit(const KRYOTO_PluginContext* ctx)
{
    if (!ctx) return 1;
    if (ctx->ApiVersion != KRYOTO_PLUGIN_API_VERSION) return 2;

    g_Log = ctx->Log;
    LOG("[Achievements] plugin init: AppId=%u ogAppId=%u", ctx->ForcedAppId, ctx->OriginalAppId);

    InitPaths();
    ReadConfig();

    if (!g_AchievementsEnabled) {
        LOG("[Achievements] disabled by config");
        return 0;
    }

    if (MH_Initialize() != MH_OK) {
        LOG("[Achievements] MH_Initialize already initialized or failed");
    }

    if (!ctx->pSteamClient) {
        LOG("[Achievements] pSteamClient is null");
        return 0;
    }

    g_StatsIface = ctx->pSteamClient->GetISteamUserStats(ctx->HSteamUser, ctx->HSteamPipe,
        STEAMUSERSTATS_INTERFACE_VERSION);
    if (!g_StatsIface) {
        LOG("[Achievements] could not resolve ISteamUserStats");
        return 0;
    }

    LoadDefinitions();
    LoadUserState();

    if (!InstallStatsHooks()) {
        LOG("[Achievements] failed to install hooks");
        return 0;
    }

    LOG("[Achievements] tracking active");
    return 0;
}

extern "C" __declspec(dllexport) void __cdecl KRYOTO_PluginShutdown(void)
{
    if (g_StatsIface) {
        void** vtable = *reinterpret_cast<void***>(g_StatsIface);
        if (vtable) {
            MH_DisableHook(vtable[5]);
            MH_DisableHook(vtable[6]);
            MH_DisableHook(vtable[7]);
            MH_DisableHook(vtable[8]);
            MH_DisableHook(vtable[9]);
            MH_DisableHook(vtable[12]);
        }
    }
    LOG("[Achievements] plugin shutdown");
}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) { return TRUE; }

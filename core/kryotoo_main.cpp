// ============================================================
// kryotoO.dll - every patch KryotoOnline applies.
//
// This is the half that writes to other modules' code. It links
// MinHook; the steam_api proxy no longer does, and that is the
// point of the split - the file whose export table has to match
// Valve's byte for byte is now pure forwarding, and a hook fix
// ships as one small DLL dropped next to it.
//
// What lives here:
//
//   1. SteamStub  Valve's executable wrapper checks, through the
//                 live client, that the account owns the REAL
//                 AppId. Under the Spacewar spoof it does not, so
//                 the stub refuses before the game reaches its
//                 entry point. This flips the branch it makes
//                 that decision on. Opt-in (GetStubbedLol),
//                 because the packaged path strips the stub with
//                 Steamless instead and a patch looking for a
//                 signature that is not there is only overhead.
//
//   2. The AppId/ownership spoof, on the live client:
//                 GetAppID reports ogAppId; BIsSubscribedApp,
//                 BIsAppInstalled, BIsDlcInstalled and
//                 UserHasLicenseForApp say yes for the game and
//                 its configured DLC (and only those);
//                 GetAppInstallDir points at the running game;
//                 GetFriendGamePlayed reports a friend on the
//                 spoofed id as playing ogAppId; and server
//                 browser requests for ogAppId go to the spoofed id
//                 the servers registered under.
//
//   3. Lobby isolation: every lobby search is filtered on this
//                 game's tag and widened to worldwide, because the
//                 spoofed AppId is one pool shared with every other
//                 game spoofed onto it.
//
// The spoof stands down entirely when there is no ogAppId, or when
// it equals AppId: there is no mapping to make, and hooking the
// live client to return what it already returns is pure risk. The
// same goes for lobby isolation on an AppId the game has to itself.
// ============================================================

#include <Windows.h>
#include <intrin.h>
#include <stdarg.h>

#include <atomic>
#include <vector>
#include <map>
#include <string>
#include <mutex>
#include <chrono>
#include <fstream>

#include "kryotoo_abi.h"
#include "kryotoo_config.h"
#include "kryotoo_plugins.h"

#include "../include/MinHook.h"
#include "../include/sdk/isteamuserstats.h"

// ============================================================
// State
// ============================================================

static KryotoO_LogFn      g_Log = nullptr;
static kryotoo::Config    g_Config;
static kryotoo::Plugins   g_Plugins;
static std::vector<uint32_t> g_Dlc;

static uint32_t g_ForcedAppId = kryotoo::kSpacewarAppId;
static uint32_t g_OgAppId = 0;

static bool g_MinHookUp = false;
static bool g_StubHookOn = false;
static bool g_StartedUp = false;

static void Log(const char* fmt, ...);

// ============================================================
// Achievement tracking (gbe_fork-style persistence).
//
// KryotoOnline hooks the live Steam client's ISteamUserStats
// vtable so every SetAchievement / GetAchievement /
// IndicateAchievementProgress call is recorded to disk and
// survives game restarts. Independent of the AppId spoof:
// tracking works even when ogAppId is unset.
// ============================================================

namespace ach_json {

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

} // namespace ach_json

struct AchievementState {
    bool earned = false;
    uint32_t unlockTime = 0;
    uint32_t curProgress = 0;
    uint32_t maxProgress = 0;
};

static char g_AchDefsPath[MAX_PATH] = { 0 };
static char g_AchUserStatePath[MAX_PATH] = { 0 };
static bool g_AchEnabled = false;
static std::map<std::string, AchievementState> g_Achievements;
static std::mutex g_AchMutex;
static std::vector<std::string> g_DefNames;
static std::map<std::string, bool> g_HiddenFlags;

static void ResolveExeDir(char* out, size_t cch)
{
    if (cch == 0) return;
    out[0] = '\0';

    // GetModuleFileNameA(NULL) returns the running executable path.
    // Falls back to the current directory if that fails (e.g. during
    // early DLL init when the module handle isn't fully resolved yet).
    if (GetModuleFileNameA(nullptr, out, (DWORD)cch) == 0 || out[0] == '\0')
    {
        GetCurrentDirectoryA((DWORD)cch, out);
        return;
    }

    // Strip the filename and trailing backslash, keeping the directory.
    PathRemoveFileSpecA(out);
}

static void BuildPath(char* out, size_t cch, const char* exeDir, const char* relPath)
{
    if (cch == 0) return;
    out[0] = '\0';

    // Absolute path? Use as-is.
    if (relPath[0] == '\\' || relPath[0] == '/' ||
        (relPath[0] && relPath[1] == ':'))
    {
        _snprintf_s(out, cch, _TRUNCATE, "%s", relPath);
        return;
    }

    // Relative path? Resolve against exe dir.
    if (exeDir[0])
        _snprintf_s(out, cch, _TRUNCATE, "%s\\%s", exeDir, relPath);
    else
        _snprintf_s(out, cch, _TRUNCATE, "%s", relPath);
}

static void AchReadConfig()
{
    char exeDir[MAX_PATH] = { 0 };
    ResolveExeDir(exeDir, sizeof(exeDir));

    char iniPath[MAX_PATH] = { 0 };
    _snprintf_s(iniPath, sizeof(iniPath), _TRUNCATE, "%s\\kryoto-online.ini", exeDir);
    if (GetFileAttributesA(iniPath) == INVALID_FILE_ATTRIBUTES) return;

    char buf[512] = { 0 };
    GetPrivateProfileStringA("Achievements", "Enabled", "false", buf, sizeof(buf), iniPath);
    g_AchEnabled = (_stricmp(buf, "true") == 0 || _stricmp(buf, "1") == 0 ||
                    _stricmp(buf, "yes") == 0 || _stricmp(buf, "on") == 0);

    // Definitions file (optional). Default: steam_settings\achievements.json
    // beside the executable. Relative paths resolve against the exe dir.
    GetPrivateProfileStringA("Achievements", "DefinitionsFile", "", buf, sizeof(buf), iniPath);
    if (buf[0])
        BuildPath(g_AchDefsPath, sizeof(g_AchDefsPath), exeDir, buf);
    else
        BuildPath(g_AchDefsPath, sizeof(g_AchDefsPath), exeDir, "steam_settings\\achievements.json");

    // User state file (auto-written). Default: steam_settings\user_achievements.json
    GetPrivateProfileStringA("Achievements", "UserStateFile", "", buf, sizeof(buf), iniPath);
    if (buf[0])
        BuildPath(g_AchUserStatePath, sizeof(g_AchUserStatePath), exeDir, buf);
    else
        BuildPath(g_AchUserStatePath, sizeof(g_AchUserStatePath), exeDir, "steam_settings\\user_achievements.json");
}

static uint32_t AchNowUnix()
{
    return (uint32_t)std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

static void AchLoadDefinitions()
{
    FILE* f = nullptr;
    if (fopen_s(&f, g_AchDefsPath, "rb") != 0 || !f) return;

    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0) { fclose(f); return; }

    std::vector<char> buf(len + 1);
    size_t rd = fread(buf.data(), 1, len, f);
    buf[rd] = '\0';
    fclose(f);

    ach_json::Value root;
    ach_json::Parser p(buf.data());
    if (!p.parse(root)) {
        Log("[KryotoOnline] achievements: failed to parse %s", g_AchDefsPath);
        return;
    }

    const ach_json::Value* arr = root.find("achievements");
    const std::vector<ach_json::Value>* items = nullptr;
    if (arr && arr->isArray()) items = &arr->arr;
    else if (root.isArray()) items = &root.arr;

    if (items) {
        for (auto& v : *items) {
            const ach_json::Value* name = v.find("name");
            if (name && name->isString()) {
                g_DefNames.push_back(name->asString());
                if (const ach_json::Value* h = v.find("hidden"))
                    g_HiddenFlags[name->asString()] = h->asBool();
            }
        }
    }

    Log("[KryotoOnline] achievements: loaded %zu definitions from %s", g_DefNames.size(), g_AchDefsPath);
}

static void AchLoadUserState()
{
    std::lock_guard<std::mutex> lock(g_AchMutex);

    FILE* f = nullptr;
    if (fopen_s(&f, g_AchUserStatePath, "rb") != 0 || !f) return;

    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0) { fclose(f); return; }

    std::vector<char> buf(len + 1);
    size_t rd = fread(buf.data(), 1, len, f);
    buf[rd] = '\0';
    fclose(f);

    ach_json::Value root;
    ach_json::Parser p(buf.data());
    if (!p.parse(root)) {
        Log("[KryotoOnline] achievements: failed to parse %s", g_AchUserStatePath);
        return;
    }

    if (!root.isObject()) return;

    for (auto& kv : root.obj) {
        const ach_json::Value* val = kv.second.find("earned");
        AchievementState st;
        st.earned = val ? val->asBool() : false;
        const ach_json::Value* t = kv.second.find("unlock_time");
        st.unlockTime = t ? (uint32_t)t->asNumber() : 0;
        const ach_json::Value* cp = kv.second.find("cur_progress");
        st.curProgress = cp ? (uint32_t)cp->asNumber() : 0;
        const ach_json::Value* mp = kv.second.find("max_progress");
        st.maxProgress = mp ? (uint32_t)mp->asNumber() : 0;
        g_Achievements[kv.first] = st;
    }

    Log("[KryotoOnline] achievements: loaded %zu user states from %s", g_Achievements.size(), g_AchUserStatePath);
}

static void AchSaveUserStateLocked()
{
    char dir[MAX_PATH] = { 0 };
    _snprintf_s(dir, sizeof(dir), _TRUNCATE, "%s", g_AchUserStatePath);
    char* slash = strrchr(dir, '\\');
    if (slash) *slash = '\0';
    CreateDirectoryA(dir, nullptr);

    ach_json::Value root;
    root.type = ach_json::Value::Object;
    for (auto& kv : g_Achievements) {
        ach_json::Value st;
        st.type = ach_json::Value::Object;
        st.obj["earned"].type = kv.second.earned ? ach_json::Value::True : ach_json::Value::False;
        st.obj["unlock_time"].type = ach_json::Value::Number;
        st.obj["unlock_time"].num = (double)kv.second.unlockTime;
        st.obj["cur_progress"].type = ach_json::Value::Number;
        st.obj["cur_progress"].num = (double)kv.second.curProgress;
        st.obj["max_progress"].type = ach_json::Value::Number;
        st.obj["max_progress"].num = (double)kv.second.maxProgress;
        root.obj[kv.first] = st;
    }

    std::string text = ach_json::stringify(root) + "\n";
    FILE* f = nullptr;
    if (fopen_s(&f, g_AchUserStatePath, "wb") != 0 || !f) {
        Log("[KryotoOnline] achievements: failed to write %s", g_AchUserStatePath);
        return;
    }
    fwrite(text.data(), 1, text.size(), f);
    fclose(f);
}

static void AchSetState(const char* name, bool earned, uint32_t unlockTime)
{
    std::lock_guard<std::mutex> lock(g_AchMutex);
    AchievementState& st = g_Achievements[name];
    st.earned = earned;
    if (earned && unlockTime != 0) st.unlockTime = unlockTime;
    else if (!earned) st.unlockTime = 0;
    AchSaveUserStateLocked();
}

static AchievementState* AchGetStateLocked(const char* name)
{
    auto it = g_Achievements.find(name);
    return it == g_Achievements.end() ? nullptr : &it->second;
}

static bool AchIsKnown(const char* name)
{
    if (g_DefNames.empty()) return true;
    for (auto& n : g_DefNames) if (n == name) return true;
    return false;
}

static bool AchIsHidden(const char* name)
{
    auto it = g_HiddenFlags.find(name);
    return it != g_HiddenFlags.end() && it->second;
}

// ---- ISteamUserStats vtable hooks ---------------------------
//
// Slot numbers for ISteamUserStats_INTERFACE_VERSION013:
//   5  GetAchievement
//   6  SetAchievement
//   7  ClearAchievement
//   8  GetAchievementAndUnlockTime
//   9  StoreStats
//  12  IndicateAchievementProgress
// ============================================================

#if defined(_M_IX86)
#  define ACH_KCC       __fastcall
#  define ACH_KTHIS     void* self, void* /*edx*/
#  define ACH_KSELF(s)  s, nullptr
#else
#  define ACH_KCC
#  define ACH_KTHIS     void* self
#  define ACH_KSELF(s)  s
#endif

typedef bool(ACH_KCC* Fn_GetAchievement)(ACH_KTHIS, const char*, bool*);
typedef bool(ACH_KCC* Fn_SetAchievement)(ACH_KTHIS, const char*);
typedef bool(ACH_KCC* Fn_ClearAchievement)(ACH_KTHIS, const char*);
typedef bool(ACH_KCC* Fn_GetAchievementAndUnlockTime)(ACH_KTHIS, const char*, bool*, uint32*);
typedef bool(ACH_KCC* Fn_StoreStats)(ACH_KTHIS);
typedef bool(ACH_KCC* Fn_IndicateAchievementProgress)(ACH_KTHIS, const char*, uint32, uint32);

static Fn_GetAchievement                        g_OrigGetAchievement = nullptr;
static Fn_SetAchievement                        g_OrigSetAchievement = nullptr;
static Fn_ClearAchievement                      g_OrigClearAchievement = nullptr;
static Fn_GetAchievementAndUnlockTime           g_OrigGetAchievementAndUnlockTime = nullptr;
static Fn_StoreStats                            g_OrigStoreStats = nullptr;
static Fn_IndicateAchievementProgress           g_OrigIndicateAchievementProgress = nullptr;

static void* g_StatsIface = nullptr;
static bool g_AchHooksInstalled = false;

template <int I>
static bool ACH_KCC Hooked_GetAchievement(ACH_KTHIS, const char* pchName, bool* pbAchieved)
{
    if (!g_AchEnabled || !pchName || !AchIsKnown(pchName) || !pbAchieved)
        return g_OrigGetAchievement(ACH_KSELF(self), pchName, pbAchieved);

    *pbAchieved = false;
    AchievementState* st = AchGetStateLocked(pchName);
    if (st) *pbAchieved = st->earned;
    return true;
}

template <int I>
static bool ACH_KCC Hooked_SetAchievement(ACH_KTHIS, const char* pchName)
{
    if (!g_AchEnabled || !pchName || !AchIsKnown(pchName))
        return g_OrigSetAchievement(ACH_KSELF(self), pchName);

    AchievementState* st = AchGetStateLocked(pchName);
    if (!st || !st->earned) {
        AchSetState(pchName, true, AchNowUnix());
        Log("[KryotoOnline] achievements: %s unlocked", pchName);
    }
    return true;
}

template <int I>
static bool ACH_KCC Hooked_ClearAchievement(ACH_KTHIS, const char* pchName)
{
    if (!g_AchEnabled || !pchName || !AchIsKnown(pchName))
        return g_OrigClearAchievement(ACH_KSELF(self), pchName);

    AchSetState(pchName, false, 0);
    Log("[KryotoOnline] achievements: %s cleared", pchName);
    return true;
}

template <int I>
static bool ACH_KCC Hooked_GetAchievementAndUnlockTime(ACH_KTHIS, const char* pchName, bool* pbAchieved, uint32* punUnlockTime)
{
    if (!g_AchEnabled || !pchName || !AchIsKnown(pchName) || !pbAchieved)
        return g_OrigGetAchievementAndUnlockTime(ACH_KSELF(self), pchName, pbAchieved, punUnlockTime);

    *pbAchieved = false;
    if (punUnlockTime) *punUnlockTime = 0;

    AchievementState* st = AchGetStateLocked(pchName);
    if (st) {
        *pbAchieved = st->earned;
        if (punUnlockTime) *punUnlockTime = st->unlockTime;
    }
    return true;
}

template <int I>
static bool ACH_KCC Hooked_StoreStats(ACH_KTHIS)
{
    return g_OrigStoreStats(ACH_KSELF(self));
}

template <int I>
static bool ACH_KCC Hooked_IndicateAchievementProgress(ACH_KTHIS, const char* pchName, uint32 nCurProgress, uint32 nMaxProgress)
{
    if (!g_AchEnabled || !pchName || !AchIsKnown(pchName))
        return g_OrigIndicateAchievementProgress(ACH_KSELF(self), pchName, nCurProgress, nMaxProgress);

    {
        std::lock_guard<std::mutex> lock(g_AchMutex);
        AchievementState& st = g_Achievements[pchName];
        st.curProgress = nCurProgress;
        st.maxProgress = nMaxProgress;
    }
    AchSaveUserStateLocked();
    return g_OrigIndicateAchievementProgress(ACH_KSELF(self), pchName, nCurProgress, nMaxProgress);
}

static bool InstallAchievementHooks(const KryotoO_Interfaces* ifaces)
{
    if (!g_AchEnabled || g_AchHooksInstalled) return false;

    void* stats = ifaces->GetInterface(STEAMUSERSTATS_INTERFACE_VERSION);
    if (!stats) {
        Log("[KryotoOnline] achievements: could not resolve ISteamUserStats");
        return false;
    }

    g_StatsIface = stats;
    void** vtable = *reinterpret_cast<void***>(stats);
    if (!vtable) return false;

    MH_STATUS s;

    s = MH_CreateHook(vtable[5], (void*)&Hooked_GetAchievement<0>, (void**)&g_OrigGetAchievement);
    if (s != MH_OK) { Log("[KryotoOnline] achievements: GetAchievement hook failed: %d", s); return false; }
    s = MH_EnableHook(vtable[5]);
    if (s != MH_OK) { Log("[KryotoOnline] achievements: GetAchievement enable failed: %d", s); return false; }

    s = MH_CreateHook(vtable[6], (void*)&Hooked_SetAchievement<0>, (void**)&g_OrigSetAchievement);
    if (s != MH_OK) { Log("[KryotoOnline] achievements: SetAchievement hook failed: %d", s); return false; }
    s = MH_EnableHook(vtable[6]);
    if (s != MH_OK) { Log("[KryotoOnline] achievements: SetAchievement enable failed: %d", s); return false; }

    s = MH_CreateHook(vtable[7], (void*)&Hooked_ClearAchievement<0>, (void**)&g_OrigClearAchievement);
    if (s != MH_OK) { Log("[KryotoOnline] achievements: ClearAchievement hook failed: %d", s); return false; }
    s = MH_EnableHook(vtable[7]);
    if (s != MH_OK) { Log("[KryotoOnline] achievements: ClearAchievement enable failed: %d", s); return false; }

    s = MH_CreateHook(vtable[8], (void*)&Hooked_GetAchievementAndUnlockTime<0>, (void**)&g_OrigGetAchievementAndUnlockTime);
    if (s != MH_OK) { Log("[KryotoOnline] achievements: GetAchievementAndUnlockTime hook failed: %d", s); return false; }
    s = MH_EnableHook(vtable[8]);
    if (s != MH_OK) { Log("[KryotoOnline] achievements: GetAchievementAndUnlockTime enable failed: %d", s); return false; }

    s = MH_CreateHook(vtable[9], (void*)&Hooked_StoreStats<0>, (void**)&g_OrigStoreStats);
    if (s != MH_OK) { Log("[KryotoOnline] achievements: StoreStats hook failed: %d", s); return false; }
    s = MH_EnableHook(vtable[9]);
    if (s != MH_OK) { Log("[KryotoOnline] achievements: StoreStats enable failed: %d", s); return false; }

    s = MH_CreateHook(vtable[12], (void*)&Hooked_IndicateAchievementProgress<0>, (void**)&g_OrigIndicateAchievementProgress);
    if (s != MH_OK) { Log("[KryotoOnline] achievements: IndicateAchievementProgress hook failed: %d", s); return false; }
    s = MH_EnableHook(vtable[12]);
    if (s != MH_OK) { Log("[KryotoOnline] achievements: IndicateAchievementProgress enable failed: %d", s); return false; }

    g_AchHooksInstalled = true;
    Log("[KryotoOnline] achievements: ISteamUserStats vtable hooks installed");
    return true;
}

static void DisableAchievementHooks()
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
    g_AchHooksInstalled = false;
}

// ============================================================
// Patch 1: SteamStub
//
// Original approach from DenuvoSanctuary, in Rust; this is the
// same idea rewritten to live inside the DLL that needs it.
//
/// Logging goes through the proxy so both halves land in one file
/// in one order. A null logger is normal when the core is loaded
/// by something that does not provide one; it must never crash.
static void Log(const char* fmt, ...)
{
    if (!g_Log)
        return;

    // The host's Log is printf-style and variadic, and there is no
    // portable way to forward a va_list into it. Format here and
    // hand it a finished string; "%s" keeps a stray percent in a
    // path or a plugin name from being read as a directive.
    char msg[2048] = { 0 };
    va_list args;
    va_start(args, fmt);
    _vsnprintf_s(msg, sizeof(msg), _TRUNCATE, fmt, args);
    va_end(args);

    g_Log("%s", msg);
}

/// MinHook is initialised once and shared by both patches.
static bool EnsureMinHook()
{
    if (g_MinHookUp)
        return true;

    MH_STATUS s = MH_Initialize();
    // ALREADY_INITIALIZED is success as far as this is concerned -
    // something else in the process got there first, and the hooks
    // below work either way.
    if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED)
    {
        Log("[KryotoOnline] MH_Initialize failed: %d", s);
        return false;
    }

    g_MinHookUp = true;
    return true;
}

// //
// Original approach from DenuvoSanctuary, in Rust; this is the
// same idea rewritten to live inside the DLL that needs it.
//
// The stub calls GetTickCount as part of its check. Hook that,
// look back from the return address at the code that called us,
// and if the ownership comparison is sitting there, turn its
// JZ (0x84) into a JNZ (0x85). One site is enough - the stub
// asks once - so the hook disables itself immediately afterwards
// rather than scanning on every tick for the rest of the run.
// ============================================================

static constexpr uint8_t kStubSignature[] = { 0x44, 0x0F, 0xB6, 0xF8, 0x3C, 0x30, 0x0F, 0x84 };
/// How far back from the return address to look. The comparison is
/// within a few instructions of the call; a wider window only
/// raises the chance of matching something that is not the stub.
static constexpr size_t kStubScanBytes = 128;

typedef DWORD(WINAPI* GetTickCount_Fn)(void);
static GetTickCount_Fn g_OrigGetTickCount = nullptr;
static std::atomic<bool> g_StubPatched{ false };

static uint8_t* FindSignature(uint8_t* start, uint8_t* end, const uint8_t* sig, size_t len)
{
    if (!start || !end || end <= start || (size_t)(end - start) < len)
        return nullptr;

    for (uint8_t* p = start; p <= end - len; ++p)
    {
        if (memcmp(p, sig, len) == 0)
            return p;
    }
    return nullptr;
}

static DWORD WINAPI Hooked_GetTickCount(void)
{
    // Already done: fall straight through. This runs on the game's
    // hot path until the hook is removed, so it does no work.
    if (g_StubPatched.load(std::memory_order_acquire))
        return g_OrigGetTickCount();

    uint8_t* start = reinterpret_cast<uint8_t*>(_ReturnAddress());
    uint8_t* end = start + kStubScanBytes;

    DWORD oldProtect = 0;
    if (!VirtualProtect(start, kStubScanBytes, PAGE_EXECUTE_READWRITE, &oldProtect))
        return g_OrigGetTickCount();

    uint8_t* found = FindSignature(start, end, kStubSignature, sizeof(kStubSignature));
    if (found)
    {
        found[7] = 0x85;  // JZ -> JNZ: the ownership test now passes.
        g_StubPatched.store(true, std::memory_order_release);
    }

    VirtualProtect(start, kStubScanBytes, oldProtect, &oldProtect);

    if (found)
    {
        // Disabled, not removed: MH_RemoveHook frees the trampoline
        // this call is about to return through.
        MH_DisableHook(reinterpret_cast<LPVOID>(GetTickCount));
        Log("[KryotoOnline] SteamStub ownership branch patched");
    }

    return g_OrigGetTickCount();
}

static void InstallSteamStubPatch()
{
    if (!EnsureMinHook())
        return;

    LPVOID target = reinterpret_cast<LPVOID>(GetTickCount);
    MH_STATUS s = MH_CreateHook(target, &Hooked_GetTickCount,
                                reinterpret_cast<LPVOID*>(&g_OrigGetTickCount));
    if (s != MH_OK)
    {
        Log("[KryotoOnline] SteamStub: MH_CreateHook failed: %d", s);
        return;
    }

    s = MH_EnableHook(target);
    if (s != MH_OK)
    {
        Log("[KryotoOnline] SteamStub: MH_EnableHook failed: %d", s);
        return;
    }

    g_StubHookOn = true;
    Log("[KryotoOnline] SteamStub patch armed");
}

// ============================================================
// Patches 2+: the client hooks
//
// Everything below redirects a method on one of the live client's
// interfaces. Three things about that are easy to get wrong, and the
// 1.9 hooks got all three wrong:
//
//   CALLING CONVENTION  steamclient is built with MSVC, so on x86 its
//       interface methods are __thiscall: `this` in ECX, arguments on
//       the stack, callee pops them. A __cdecl detour reads `this`
//       off the stack (it is the first argument instead), and returns
//       without popping, so every 32-bit game that called a hooked
//       method with an argument came back with a broken stack. A
//       __fastcall detour with a dummy second parameter takes ECX and
//       EDX in registers and pops the rest, which is exactly thiscall.
//       x64 has one convention and needs none of this.
//
//   INTERFACE VERSION  Hooking the vtable of the version this build
//       was compiled against only catches games that use that version.
//       An older C++ game asks steamclient for SteamUtils009 or
//       SteamFriends017 itself, gets another adapter with its own
//       code, and never touches the hook. So every hook is installed on
//       each version whose slot layout is known, through the resolver
//       the proxy hands over, and a version this client does not have
//       is simply skipped.
//
//   ONE TRAMPOLINE PER TARGET  Each version's method is its own
//       function with its own trampoline, so each needs its own
//       detour to know which original to call. Hence the templates:
//       Detour<0> calls the first target's original, Detour<1> the
//       second's, and so on.
//
// A function hooked once is never hooked twice: the client folds
// identical adapter thunks together, so two versions often share one
// address, and the server pipe hands out the same code as the client.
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

static constexpr int kMaxTargets = 6;

#define KRYOTO_DETOURS(fn) \
    { (void*)&fn<0>, (void*)&fn<1>, (void*)&fn<2>, (void*)&fn<3>, (void*)&fn<4>, (void*)&fn<5> }

struct VersionSlot
{
    const char* version;
    size_t      slot;
};

/// Every function this core has redirected, client and server.
static std::vector<void*> g_HookedTargets;

static bool g_SpoofOn = false;           // ogAppId set and different from AppId
static bool g_LobbyIsolation = false;
static bool g_LobbyWorldwide = false;
static char g_LobbyTagKey[32] = "kryoto_app";
static char g_LobbyTagValue[64] = { 0 };

static bool IsReadablePtr(const void* p)
{
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!p || VirtualQuery(p, &mbi, sizeof(mbi)) == 0)
        return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    return true;
}

static bool IsExecutablePtr(const void* p)
{
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!p || VirtualQuery(p, &mbi, sizeof(mbi)) == 0)
        return false;
    if (mbi.State != MEM_COMMIT)
        return false;
    return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ |
                           PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

static bool AlreadyHooked(void* target)
{
    for (void* t : g_HookedTargets)
        if (t == target)
            return true;
    return false;
}

/// The function at `slot` of `version`'s vtable, or null when the
/// client does not have that version or the slot does not look like code.
static void* ResolveSlot(const KryotoO_Interfaces* ifaces, const char* version, size_t slot)
{
    void* iface = ifaces->GetInterface(version);
    if (!iface || !IsReadablePtr(iface))
        return nullptr;

    void** vtable = *reinterpret_cast<void***>(iface);
    if (!vtable || !IsReadablePtr(vtable + slot))
        return nullptr;

    void* target = vtable[slot];
    return IsExecutablePtr(target) ? target : nullptr;
}

/// Install one logical hook on every interface version in `where`.
/// `detours` and `originals` are parallel arrays of `maxTargets`;
/// `used` counts how many of them are taken and carries across calls,
/// so a second InstallHooks (the game server) appends rather than
/// overwriting a trampoline that is live.
static int HookAcross(const KryotoO_Interfaces* ifaces, const char* what,
                      const VersionSlot* where, size_t whereCount,
                      void* const* detours, void** originals, int* used, int maxTargets)
{
    int installed = 0;

    for (size_t i = 0; i < whereCount; ++i)
    {
        void* target = ResolveSlot(ifaces, where[i].version, where[i].slot);
        if (!target || AlreadyHooked(target))
            continue;

        if (*used >= maxTargets)
        {
            Log("[KryotoOnline] %s: out of detour slots, %s not hooked", what, where[i].version);
            break;
        }

        int n = *used;
        MH_STATUS s = MH_CreateHook(target, detours[n], &originals[n]);
        if (s != MH_OK)
        {
            Log("[KryotoOnline] %s (%s): MH_CreateHook failed: %d", what, where[i].version, s);
            continue;
        }

        s = MH_EnableHook(target);
        if (s != MH_OK)
        {
            Log("[KryotoOnline] %s (%s): MH_EnableHook failed: %d", what, where[i].version, s);
            MH_RemoveHook(target);
            continue;
        }

        ++*used;
        g_HookedTargets.push_back(target);
        ++installed;
        Log("[KryotoOnline] %s hooked (%s, slot %u)", what, where[i].version, (unsigned)where[i].slot);
    }

    return installed;
}

static bool IsUnlockedDlc(uint32_t appId)
{
    for (uint32_t id : g_Dlc)
        if (id == appId)
            return true;
    return false;
}

/// "The game is asking about itself": the real AppId, or the spoofed
/// one when no real one was configured.
static bool IsSelfApp(uint32_t appId)
{
    if (appId == 0)
        return false;
    return appId == g_OgAppId || appId == g_ForcedAppId;
}

/// The folder the running executable is in, for games that ask Steam
/// where they are installed. The answer Steam gives is for an AppId
/// this account does not have installed - or worse, for Spacewar.
static uint32_t ExeDir(char* out, uint32_t cch)
{
    if (!out || cch == 0)
        return 0;

    char path[MAX_PATH] = { 0 };
    DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return 0;

    char* slash = strrchr(path, '\\');
    if (!slash)
        return 0;
    *slash = '\0';

    size_t len = strlen(path);
    if (len + 1 > cch)
        return 0;

    memcpy(out, path, len + 1);
    return (uint32_t)(len + 1);
}

// ---- ISteamUtils::GetAppID ----------------------------------
//
// Report ogAppId: the client genuinely thinks Spacewar is running,
// and a game building its state off that talks to the wrong title.

typedef uint32_t(KCC* Fn_GetAppID)(KTHIS);
static void* g_OrigGetAppID[kMaxTargets];
static int   g_UsedGetAppID = 0;
static std::atomic<bool> g_LoggedGetAppID{ false };

template <int I>
static uint32_t KCC Hooked_GetAppID(KTHIS)
{
    uint32_t real = reinterpret_cast<Fn_GetAppID>(g_OrigGetAppID[I])(KSELF(self));
    if (!g_LoggedGetAppID.exchange(true))
        Log("[KryotoOnline] GetAppID -> %u (client says %u)", g_OgAppId, real);
    return g_OgAppId;
}

// ---- ISteamApps --------------------------------------------
//
// Ownership questions about the game itself and the configured DLC
// answer yes. Every other app keeps the client's answer: a game told
// it owns everything behaves worse than one told the truth.

typedef bool(KCC* Fn_AppQuery)(KTHIS, uint32_t appId);
static void* g_OrigSubscribedApp[kMaxTargets];
static int   g_UsedSubscribedApp = 0;
static void* g_OrigDlcInstalled[kMaxTargets];
static int   g_UsedDlcInstalled = 0;
static void* g_OrigAppInstalled[kMaxTargets];
static int   g_UsedAppInstalled = 0;

template <int I>
static bool KCC Hooked_BIsSubscribedApp(KTHIS, uint32_t appId)
{
    bool owned = reinterpret_cast<Fn_AppQuery>(g_OrigSubscribedApp[I])(KSELF(self), appId);
    if (owned)
        return true;
    return (g_SpoofOn && appId == g_OgAppId) || IsUnlockedDlc(appId);
}

template <int I>
static bool KCC Hooked_BIsDlcInstalled(KTHIS, uint32_t appId)
{
    bool installed = reinterpret_cast<Fn_AppQuery>(g_OrigDlcInstalled[I])(KSELF(self), appId);
    return installed || IsUnlockedDlc(appId);
}

template <int I>
static bool KCC Hooked_BIsAppInstalled(KTHIS, uint32_t appId)
{
    bool installed = reinterpret_cast<Fn_AppQuery>(g_OrigAppInstalled[I])(KSELF(self), appId);
    return installed || IsSelfApp(appId) || IsUnlockedDlc(appId);
}

typedef uint32_t(KCC* Fn_GetAppInstallDir)(KTHIS, uint32_t appId, char* folder, uint32_t cch);
static void* g_OrigAppInstallDir[kMaxTargets];
static int   g_UsedAppInstallDir = 0;

template <int I>
static uint32_t KCC Hooked_GetAppInstallDir(KTHIS, uint32_t appId, char* folder, uint32_t cch)
{
    // The game's own folder is where it is running, whatever Steam
    // has on file for Spacewar or for a title this account never
    // installed. Games that load content from this path otherwise
    // load nothing.
    if (IsSelfApp(appId))
    {
        uint32_t n = ExeDir(folder, cch);
        if (n != 0)
            return n;
    }
    return reinterpret_cast<Fn_GetAppInstallDir>(g_OrigAppInstallDir[I])(KSELF(self), appId, folder, cch);
}

// ---- ISteamUser / ISteamGameServer::UserHasLicenseForApp ----
//
// After BeginAuthSession, a host asking "does this player own the
// game?" hears no - nobody in the session owns ogAppId - and kicks
// them. Answer yes for the game and its configured DLC. NoAuth (no
// auth session at all) is left alone; that is a real error.
//
// CSteamID crosses as a uint64: it is an 8-byte trivially-copyable
// class, passed on the stack on x86 and in a register on x64, which
// is exactly how a uint64 travels.

static constexpr int32_t kHasLicense = 0;
static constexpr int32_t kDoesNotHaveLicense = 1;

typedef int32_t(KCC* Fn_UserHasLicense)(KTHIS, uint64_t steamId, uint32_t appId);
static void* g_OrigUserLicense[kMaxTargets];
static int   g_UsedUserLicense = 0;

template <int I>
static int32_t KCC Hooked_UserHasLicenseForApp(KTHIS, uint64_t steamId, uint32_t appId)
{
    int32_t r = reinterpret_cast<Fn_UserHasLicense>(g_OrigUserLicense[I])(KSELF(self), steamId, appId);
    if (r == kDoesNotHaveLicense && ((g_SpoofOn && appId == g_OgAppId) || IsUnlockedDlc(appId)))
        return kHasLicense;
    return r;
}

// ---- ISteamFriends::GetFriendGamePlayed ---------------------
//
// A friend running the same spoofed game is "playing Spacewar". The
// game compares that against GetAppID - which now says ogAppId - and
// decides the friend is in another game: no Join button, no invite.
// Report the friend's game as ogAppId when it is the spoofed id.
//
// FriendGameInfo_t starts with a CGameID: AppId in the low 24 bits,
// the type in the next 8 (0 = a plain app), mod id above.

typedef bool(KCC* Fn_FriendGamePlayed)(KTHIS, uint64_t friendId, void* info);
static void* g_OrigFriendGame[kMaxTargets];
static int   g_UsedFriendGame = 0;

template <int I>
static bool KCC Hooked_GetFriendGamePlayed(KTHIS, uint64_t friendId, void* info)
{
    bool ok = reinterpret_cast<Fn_FriendGamePlayed>(g_OrigFriendGame[I])(KSELF(self), friendId, info);
    if (ok && info)
    {
        uint64_t* gameId = reinterpret_cast<uint64_t*>(info);
        uint32_t app = (uint32_t)(*gameId & 0xFFFFFFull);
        uint32_t type = (uint32_t)((*gameId >> 24) & 0xFFull);
        if (type == 0 && app == g_ForcedAppId)
            *gameId = (*gameId & ~0xFFFFFFull) | (uint64_t)(g_OgAppId & 0xFFFFFFu);
    }
    return ok;
}

// ---- ISteamMatchmaking: lobby search ------------------------
//
// AppId 480 is one lobby pool shared by Valve's sample and every
// game spoofed onto it. A search returns at most 50 lobbies, nearest
// first, so a game that does not filter on a key of its own gets
// other titles' lobbies and can join them, and one that does filter
// gets nothing once the pool is busy. Every search is filtered on
// this game's tag (which the proxy writes onto the lobbies it owns),
// and widened to worldwide unless the game chose a distance itself -
// "nearby" on a player base this small is usually an empty list.

typedef uint64_t(KCC* Fn_RequestLobbyList)(KTHIS);
typedef void(KCC* Fn_AddStringFilter)(KTHIS, const char* key, const char* value, int comparison);
typedef void(KCC* Fn_AddDistanceFilter)(KTHIS, int distance);

static constexpr size_t kSlotAddStringFilter = 5;   // SteamMatchMaking009
static constexpr size_t kSlotAddDistanceFilter = 9; // SteamMatchMaking009
static constexpr int kLobbyComparisonEqual = 0;
static constexpr int kLobbyDistanceWorldwide = 3;

static void* g_OrigRequestLobbyList[kMaxTargets];
static int   g_UsedRequestLobbyList = 0;
static void* g_OrigDistanceFilter[kMaxTargets];
static int   g_UsedDistanceFilter = 0;
static std::atomic<bool> g_GameSetDistance{ false };
static std::atomic<bool> g_LoggedLobbyFilter{ false };

template <int I>
static void KCC Hooked_AddDistanceFilter(KTHIS, int distance)
{
    g_GameSetDistance.store(true);
    reinterpret_cast<Fn_AddDistanceFilter>(g_OrigDistanceFilter[I])(KSELF(self), distance);
}

template <int I>
static uint64_t KCC Hooked_RequestLobbyList(KTHIS)
{
    void** vtable = *reinterpret_cast<void***>(self);
    bool gameChoseDistance = g_GameSetDistance.exchange(false);

    if (g_LobbyIsolation && g_LobbyTagValue[0])
        reinterpret_cast<Fn_AddStringFilter>(vtable[kSlotAddStringFilter])(
            KSELF(self), g_LobbyTagKey, g_LobbyTagValue, kLobbyComparisonEqual);

    if (g_LobbyWorldwide && !gameChoseDistance)
        reinterpret_cast<Fn_AddDistanceFilter>(vtable[kSlotAddDistanceFilter])(
            KSELF(self), kLobbyDistanceWorldwide);

    // The call above came back through Hooked_AddDistanceFilter.
    g_GameSetDistance.store(false);

    if (!g_LoggedLobbyFilter.exchange(true))
        Log("[KryotoOnline] Lobby search filtered: %s=%s%s%s",
            g_LobbyTagKey, g_LobbyIsolation ? g_LobbyTagValue : "(isolation off)",
            g_LobbyWorldwide ? ", worldwide" : "",
            gameChoseDistance ? " (game set its own distance)" : "");

    return reinterpret_cast<Fn_RequestLobbyList>(g_OrigRequestLobbyList[I])(KSELF(self));
}

// ---- ISteamMatchmakingServers: the server browser -----------
//
// Servers register under the spoofed AppId (the proxy initialises
// them with it). A game that asks for "servers of GetAppID()" now
// asks for ogAppId and finds none. Send those requests to the
// spoofed id. One detour per slot - each is its own method.

typedef void*(KCC* Fn_ServerList)(KTHIS, uint32_t app, void** filters, uint32_t count, void* response);
typedef void*(KCC* Fn_LanServerList)(KTHIS, uint32_t app, void* response);
static void* g_OrigServerList[kMaxTargets];  // indexed by vtable slot 0..5
static int   g_UsedServerListSlot[kMaxTargets] = { 0 };

static uint32_t MapServerApp(uint32_t app)
{
    return (g_SpoofOn && app == g_OgAppId) ? g_ForcedAppId : app;
}

template <int I>
static void* KCC Hooked_ServerList(KTHIS, uint32_t app, void** filters, uint32_t count, void* response)
{
    return reinterpret_cast<Fn_ServerList>(g_OrigServerList[I])(KSELF(self), MapServerApp(app), filters, count, response);
}

template <int I>
static void* KCC Hooked_LanServerList(KTHIS, uint32_t app, void* response)
{
    return reinterpret_cast<Fn_LanServerList>(g_OrigServerList[I])(KSELF(self), MapServerApp(app), response);
}

// ---- Where each hook goes -----------------------------------
//
// Slots are from the Steamworks headers of each version. Only
// versions whose layout up to the slot is certain are listed; a
// wrong slot would redirect a different method with a different
// signature, which is worse than not hooking at all.

// ISteamUtils: GetCSERIPPort (private) at 7 has kept GetAppID at 9
// since SteamUtils005.
static const VersionSlot kUtilsGetAppID[] = {
    { "SteamUtils010", 9 }, { "SteamUtils009", 9 }, { "SteamUtils008", 9 },
    { "SteamUtils007", 9 }, { "SteamUtils006", 9 }, { "SteamUtils005", 9 },
};

// ISteamApps: the first eight methods have not moved since 004.
static const VersionSlot kAppsSubscribedApp[] = {
    { "STEAMAPPS_INTERFACE_VERSION008", 6 }, { "STEAMAPPS_INTERFACE_VERSION007", 6 },
    { "STEAMAPPS_INTERFACE_VERSION006", 6 },
};
static const VersionSlot kAppsDlcInstalled[] = {
    { "STEAMAPPS_INTERFACE_VERSION008", 7 }, { "STEAMAPPS_INTERFACE_VERSION007", 7 },
    { "STEAMAPPS_INTERFACE_VERSION006", 7 },
};
static const VersionSlot kAppsInstallDir[] = { { "STEAMAPPS_INTERFACE_VERSION008", 18 } };
static const VersionSlot kAppsAppInstalled[] = { { "STEAMAPPS_INTERFACE_VERSION008", 19 } };

// ISteamUser 023 put GetAuthTicketForWebApi at 14, pushing this to 18.
static const VersionSlot kUserLicense[] = { { "SteamUser023", 18 } };
// ISteamGameServer: InitGameServer (private) at 0.
static const VersionSlot kGameServerLicense[] = { { "SteamGameServer015", 29 } };

// ISteamFriends 018 dropped SetPersonaName from slot 1.
static const VersionSlot kFriendsGamePlayed[] = {
    { "SteamFriends018", 7 }, { "SteamFriends017", 8 },
    { "SteamFriends016", 8 }, { "SteamFriends015", 8 },
};

// ISteamMatchmaking 009 has been current since 2012.
static const VersionSlot kMatchmakingRequestLobbyList[] = { { "SteamMatchMaking009", 4 } };
static const VersionSlot kMatchmakingDistanceFilter[] = { { "SteamMatchMaking009", 9 } };

static const char kServersVersion[] = "SteamMatchMakingServers002";

/// SteamFriends018 slot 7 is GetFriendGamePlayed only if 018 really
/// dropped SetPersonaName. The client folds identical adapter thunks,
/// so if 018's slot 7 is the same code as 017's slot 7 (which is
/// GetFriendPersonaName), the layout assumption is wrong for this
/// client and that one entry must not be hooked.
static bool FriendsLayoutLooksWrong(const KryotoO_Interfaces* ifaces)
{
    void* v18 = ResolveSlot(ifaces, "SteamFriends018", 7);
    void* v17Name = ResolveSlot(ifaces, "SteamFriends017", 7);
    return v18 && v17Name && v18 == v17Name;
}

static void InstallClientHooks(const KryotoO_Interfaces* ifaces)
{
    if (g_SpoofOn)
    {
        static void* const dGetAppID[] = KRYOTO_DETOURS(Hooked_GetAppID);
        HookAcross(ifaces, "GetAppID", kUtilsGetAppID, _countof(kUtilsGetAppID),
                   dGetAppID, g_OrigGetAppID, &g_UsedGetAppID, kMaxTargets);

        static void* const dInstallDir[] = KRYOTO_DETOURS(Hooked_GetAppInstallDir);
        HookAcross(ifaces, "GetAppInstallDir", kAppsInstallDir, _countof(kAppsInstallDir),
                   dInstallDir, g_OrigAppInstallDir, &g_UsedAppInstallDir, kMaxTargets);

        if (!ifaces->IsGameServer)
        {
            // kFriendsGamePlayed[0] is SteamFriends018; skip it when the
            // client's 018 is not laid out the way the SDK says.
            static void* const dFriend[] = KRYOTO_DETOURS(Hooked_GetFriendGamePlayed);
            size_t first = 0;
            if (FriendsLayoutLooksWrong(ifaces))
            {
                Log("[KryotoOnline] SteamFriends018 layout differs from the SDK; "
                    "GetFriendGamePlayed hooked on older versions only");
                first = 1;
            }
            HookAcross(ifaces, "GetFriendGamePlayed", kFriendsGamePlayed + first,
                       _countof(kFriendsGamePlayed) - first,
                       dFriend, g_OrigFriendGame, &g_UsedFriendGame, kMaxTargets);

            // Server browser: slot 1 (LAN) has its own signature.
            static void* const dServer[] = KRYOTO_DETOURS(Hooked_ServerList);
            static void* const dLan[] = KRYOTO_DETOURS(Hooked_LanServerList);
            for (size_t slot = 0; slot < 6; ++slot)
            {
                VersionSlot where = { kServersVersion, slot };
                void* const* detours = (slot == 1) ? dLan : dServer;
                HookAcross(ifaces, slot == 1 ? "RequestLANServerList" : "Request*ServerList",
                           &where, 1, detours + slot, g_OrigServerList + slot,
                           &g_UsedServerListSlot[slot], 1);
            }
        }
    }

    if (g_SpoofOn || !g_Dlc.empty())
    {
        static void* const dSubscribed[] = KRYOTO_DETOURS(Hooked_BIsSubscribedApp);
        HookAcross(ifaces, "BIsSubscribedApp", kAppsSubscribedApp, _countof(kAppsSubscribedApp),
                   dSubscribed, g_OrigSubscribedApp, &g_UsedSubscribedApp, kMaxTargets);

        static void* const dDlc[] = KRYOTO_DETOURS(Hooked_BIsDlcInstalled);
        HookAcross(ifaces, "BIsDlcInstalled", kAppsDlcInstalled, _countof(kAppsDlcInstalled),
                   dDlc, g_OrigDlcInstalled, &g_UsedDlcInstalled, kMaxTargets);

        static void* const dInstalled[] = KRYOTO_DETOURS(Hooked_BIsAppInstalled);
        HookAcross(ifaces, "BIsAppInstalled", kAppsAppInstalled, _countof(kAppsAppInstalled),
                   dInstalled, g_OrigAppInstalled, &g_UsedAppInstalled, kMaxTargets);

        static void* const dLicense[] = KRYOTO_DETOURS(Hooked_UserHasLicenseForApp);
        if (ifaces->IsGameServer)
            HookAcross(ifaces, "GameServer::UserHasLicenseForApp", kGameServerLicense,
                       _countof(kGameServerLicense), dLicense, g_OrigUserLicense,
                       &g_UsedUserLicense, kMaxTargets);
        else
            HookAcross(ifaces, "UserHasLicenseForApp", kUserLicense, _countof(kUserLicense),
                       dLicense, g_OrigUserLicense, &g_UsedUserLicense, kMaxTargets);
    }

    if (!ifaces->IsGameServer && (g_LobbyIsolation || g_LobbyWorldwide))
    {
        static void* const dDistance[] = KRYOTO_DETOURS(Hooked_AddDistanceFilter);
        HookAcross(ifaces, "AddRequestLobbyListDistanceFilter", kMatchmakingDistanceFilter,
                   _countof(kMatchmakingDistanceFilter), dDistance, g_OrigDistanceFilter,
                   &g_UsedDistanceFilter, kMaxTargets);

        static void* const dRequest[] = KRYOTO_DETOURS(Hooked_RequestLobbyList);
        HookAcross(ifaces, "RequestLobbyList", kMatchmakingRequestLobbyList,
                   _countof(kMatchmakingRequestLobbyList), dRequest, g_OrigRequestLobbyList,
                   &g_UsedRequestLobbyList, kMaxTargets);
    }
}

// ============================================================
// Exports
// ============================================================

extern "C" uint32_t __cdecl KryotoO_AbiVersion(void)
{
    return KRYOTOO_ABI_VERSION;
}

extern "C" int32_t __cdecl KryotoO_Startup(const KryotoO_Host* host, KryotoO_Config* outCfg)
{
    if (!host || host->StructSize != sizeof(KryotoO_Host))
        return 1;
    if (!outCfg || outCfg->StructSize != sizeof(KryotoO_Config))
        return 2;
    if (host->AbiVersion != KRYOTOO_ABI_VERSION)
        return 3;
    if (g_StartedUp)
        return 4;

    g_StartedUp = true;
    g_Log = host->Log;

    g_Config.Read();
    g_ForcedAppId = g_Config.AppId();
    g_OgAppId = g_Config.OgAppId();
    g_Dlc = g_Config.UnlockDlc();

    AchReadConfig();
    if (g_AchEnabled)
    {
        AchLoadDefinitions();
        AchLoadUserState();
        Log("[KryotoOnline] achievements: enabled (defs=%s state=%s)", g_AchDefsPath, g_AchUserStatePath);
    }
    else
    {
        Log("[KryotoOnline] achievements: disabled");
    }

    // There is something to spoof only when the real AppId is known
    // and is not the one Steam is being told. With no ogAppId, or with
    // ogAppId == AppId, the client already answers with the truth.
    g_SpoofOn = g_OgAppId != 0 && g_OgAppId != g_ForcedAppId;

    // Lobby filtering only makes sense on a shared AppId. A game run
    // as itself (ogAppId == AppId) has its own lobby pool already.
    bool sharedAppId = !(g_OgAppId != 0 && g_OgAppId == g_ForcedAppId);
    g_Config.LobbyTag(g_LobbyTagValue, sizeof(g_LobbyTagValue), g_OgAppId);
    g_LobbyIsolation = sharedAppId && g_Config.LobbyIsolation() && g_LobbyTagValue[0] != '\0';
    g_LobbyWorldwide = sharedAppId && g_Config.LobbyWorldwide();

    if (g_Config.HaveIni())
        Log("[KryotoOnline] Config: %s", g_Config.IniPath());
    else
        Log("[KryotoOnline] No kryoto-online.ini beside the executable; using defaults");

    Log("[KryotoOnline] AppId=%u ogAppId=%u dlc=%zu ticket=%d stub=%d lobbyTag=%s worldwide=%d ach=%d",
        g_ForcedAppId, g_OgAppId, g_Dlc.size(),
        (int)g_Config.EmulateTicket(), (int)g_Config.SteamStubEnabled(),
        g_LobbyIsolation ? g_LobbyTagValue : "(off)", (int)g_LobbyWorldwide, (int)g_AchEnabled);

    outCfg->AppId = g_ForcedAppId;
    outCfg->OgAppId = g_OgAppId;
    outCfg->EmulateTicket = g_Config.EmulateTicket() ? 1 : 0;
    // What the ini asked for. The patch itself is armed later, in
    // KryotoO_LoadPlugins, so reporting `g_StubHookOn` here would
    // always answer 0.
    outCfg->SteamStubEnabled = g_Config.SteamStubEnabled() ? 1 : 0;
    outCfg->DlcCount = (uint32_t)g_Dlc.size();
    outCfg->Dlc = g_Dlc.empty() ? nullptr : g_Dlc.data();
    outCfg->HaveIni = g_Config.HaveIni() ? 1 : 0;
    outCfg->LobbyIsolation = g_LobbyIsolation ? 1 : 0;
    strncpy_s(outCfg->LobbyTagKey, sizeof(outCfg->LobbyTagKey), g_LobbyTagKey, _TRUNCATE);
    strncpy_s(outCfg->LobbyTagValue, sizeof(outCfg->LobbyTagValue), g_LobbyTagValue, _TRUNCATE);

    return 0;
}

extern "C" uint32_t __cdecl KryotoO_LoadPlugins(void)
{
    if (!g_StartedUp)
        return 0;

    char folder[MAX_PATH] = { 0 };
    g_Config.PluginsFolder(folder, sizeof(folder));
    g_Plugins.Load(folder, &Log);
    Log("[KryotoOnline] %zu plugin(s) loaded", g_Plugins.Count());

    // AFTER the plugins, which is where it has always gone.
    //
    // The hook fires on every GetTickCount until it finds its signature,
    // and what it inspects is the CALLER's code. Arming it earlier would
    // point it at each plugin's DllMain on the way past - an eight-byte
    // signature is unlikely to collide, but the reward for winning that
    // gamble is writing a byte into somebody else's function.
    if (g_Config.SteamStubEnabled())
        InstallSteamStubPatch();

    return (uint32_t)g_Plugins.Count();
}

extern "C" void __cdecl KryotoO_InstallHooks(const KryotoO_Interfaces* ifaces)
{
    if (!g_StartedUp || !ifaces || ifaces->StructSize != sizeof(KryotoO_Interfaces) || !ifaces->GetInterface)
        return;

    if (!EnsureMinHook())
        return;

    size_t before = g_HookedTargets.size();
    InstallClientHooks(ifaces);

    // Achievement tracking works even without a spoof - it only
    // needs ISteamUserStats from the live client (not the game server).
    if (!ifaces->IsGameServer)
        InstallAchievementHooks(ifaces);

    Log("[KryotoOnline] %s hooks: %zu new, %zu total",
        ifaces->IsGameServer ? "Game server" : "Client",
        g_HookedTargets.size() - before, g_HookedTargets.size());
}

extern "C" uint32_t __cdecl KryotoO_InitPlugins(const void* pluginCtx)
{
    if (!pluginCtx)
        return 0;
    return (uint32_t)g_Plugins.Init(
        reinterpret_cast<const KRYOTO_PluginContext*>(pluginCtx), &Log);
}

extern "C" void __cdecl KryotoO_Shutdown(void)
{
    DisableAchievementHooks();

    g_Plugins.Shutdown();

    if (g_StubHookOn)
    {
        MH_DisableHook(reinterpret_cast<LPVOID>(GetTickCount));
        g_StubHookOn = false;
    }

    if (g_MinHookUp)
    {
        // Every hook at once. Individually disabling the vtable
        // slots would need the interface pointers again, and the
        // client may already be gone by the time this runs.
        MH_DisableHook(MH_ALL_HOOKS);
        MH_Uninitialize();
        g_MinHookUp = false;
    }

    g_HookedTargets.clear();
    g_Log = nullptr;
}

// ============================================================
// DllMain
//
// Does nothing. Everything happens in KryotoO_Startup, called
// explicitly by the proxy, because the work here loads libraries
// and patches code and none of that belongs under the loader
// lock any longer than it has to be.
// ============================================================

BOOL WINAPI DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
    (void)reserved;

    if (reason == DLL_PROCESS_ATTACH)
    {
        // Nothing here needs per-thread notifications, and a game
        // that spawns threads constantly pays for them.
        DisableThreadLibraryCalls(module);
    }
    return TRUE;
}

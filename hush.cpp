// Hush - system-wide microphone mute bound to a mouse button or key.
//
// Input:   Raw Input with RIDEV_INPUTSINK, read on its own thread. Passive listener: no hooks, no DLL
//          injection, no synthetic input, never touches other processes.
// Output:  Core Audio IAudioEndpointVolume::SetMute on capture endpoints, so the
//          mute applies to every app (Discord, games, browsers, ...).
// Display: tray icon + optional click-through overlay badge (own window only).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <shellscalingapi.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <mmsystem.h>
#include <taskschd.h>
#include <aclapi.h>
#include <sddl.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <audiopolicy.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <cstdarg>
#include <cstdio>
#include <memory>
#include <share.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <winver.h>
#include "version.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "msimg32.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "version.lib")
// Common Controls 6, so the settings window's buttons get the modern look.
#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using Microsoft::WRL::ComPtr;

// --debug: log input and mute activity to Hush.log next to the exe.
static FILE* g_log;

static void Log(const wchar_t* fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fwprintf(g_log, L"%02d:%02d:%02d.%03d  ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list args;
    va_start(args, fmt);
    vfwprintf(g_log, fmt, args);
    va_end(args);
    fputwc(L'\n', g_log);
    fflush(g_log);
}

static double QpcMs(LONGLONG from, LONGLONG to) {
    static const double perMs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart / 1000.0;
    }();
    return (to - from) / perMs;
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

enum : DWORD { MODE_TOGGLE = 0, MODE_PTT = 1, MODE_PTM = 2 };
enum : DWORD { BIND_MOUSE = 0, BIND_KEY = 1 };
enum : DWORD { SCOPE_ALL = 0, SCOPE_DEFAULT = 1 };
enum : DWORD { OVL_OFF = 0, OVL_MUTED = 1, OVL_ALWAYS = 2, OVL_FLASH = 3, OVL_LIVE = 4 };
enum : DWORD { POS_TL = 0, POS_TC, POS_TR, POS_BL, POS_BC, POS_BR };
// 3 and 4 were Chip and Corner; they stay unused so old saved settings fall back to Capsule.
enum : DWORD { STYLE_CAPSULE = 0, STYLE_ORB = 1, STYLE_EDGE = 2, STYLE_GHOST = 5, STYLE_GLOW = 6 };
struct StyleInfo { DWORD id; const wchar_t* name; };
static const StyleInfo kStyles[] = {
    {STYLE_CAPSULE, L"Capsule"}, {STYLE_ORB, L"Orb"}, {STYLE_EDGE, L"Edge"}, {STYLE_GHOST, L"Ghost"}, {STYLE_GLOW, L"Glow"},
};
static bool IsStyle(DWORD v) {
    for (auto& st : kStyles)
        if (st.id == v) return true;
    return false;
}

struct WhenInfo { DWORD id; const wchar_t* name; };
static const WhenInfo kWhen[] = {
    {OVL_OFF, L"Off"}, {OVL_FLASH, L"Flash on change"}, {OVL_MUTED, L"Only while muted"},
    {OVL_LIVE, L"Only while live"}, {OVL_ALWAYS, L"Always"},
};
static const wchar_t* const kPosNames[] = {L"Top left", L"Top center", L"Top right", L"Bottom left", L"Bottom center", L"Bottom right"};

// Sound themes. Chirp is generated in code; every other theme's mute and unmute
// .wav files are embedded in hush.rc as RCDATA kThemeResBase + 2*id and + 2*id + 1.
// Ids are saved in settings, so never reuse one.
enum : DWORD { THEME_CHIRP = 0, THEME_DISCORD = 1 };
struct ThemeInfo { DWORD id; const wchar_t* name; };
static const ThemeInfo kThemes[] = {
    {THEME_CHIRP, L"Chirp"}, {THEME_DISCORD, L"Discord"},
};
static const int kThemeResBase = 200;
static bool IsTheme(DWORD v) {
    for (auto& t : kThemes)
        if (t.id == v) return true;
    return false;
}

struct Settings {
    DWORD mode = MODE_TOGGLE;
    DWORD bindKind = BIND_MOUSE;
    DWORD bindCode = 4;   // mouse: 3=middle 4=back 5=forward, key: virtual-key code
    DWORD bindScan = 0;   // key only: scan code | E0 << 8 | E1 << 9; 0 = match by bindCode
    DWORD scope = SCOPE_ALL;
    DWORD sounds = 1;
    DWORD overlay = OVL_FLASH;
    DWORD overlayPos = POS_TC;
    DWORD overlayStyle = STYLE_CAPSULE;
    DWORD soundTheme = THEME_CHIRP;
    DWORD voiceGlow = 1;  // Edge's glow breathes with your voice while an app is listening
    DWORD checkUpdates = 1;  // look for a newer release once a day
    DWORD autoUpdate = 1;    // and install it quietly at a safe moment (needs checkUpdates)
    std::wstring muteSound, unmuteSound;  // custom .wav files; empty = the theme's sound
};

static Settings g_cfg;
// Dev build (`build.bat dev`, /DHUSH_DEV): for measuring or testing while the real Hush keeps
// running. Own names and registry key; the mute is dry (never written to an endpoint); no tray
// icon, scheduled task or sound, and the badge window stays hidden. The `if (kDev)` lines below.
#ifdef HUSH_DEV
static constexpr bool kDev = true;
#define HUSH_NAME L"HushDev"
#else
static constexpr bool kDev = false;
#define HUSH_NAME L"Hush"
#endif
#ifdef HUSH_DEV
#define HUSH_VER_SUFFIX "-dev"
#else
#define HUSH_VER_SUFFIX ""
#endif
static const wchar_t* const kVersion = L"" HUSH_VERSION_STRING HUSH_VER_SUFFIX;  // version.h is the one source
static const wchar_t* kRegKey = L"Software\\" HUSH_NAME;
static const wchar_t* kInputClass = HUSH_NAME L"Input";
static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* kAppName = L"Hush";

static bool LoadSettings() {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    auto get = [&](const wchar_t* name, DWORD& v, DWORD max) {
        DWORD d, sz = sizeof(d), type;
        if (RegQueryValueExW(k, name, nullptr, &type, (BYTE*)&d, &sz) == ERROR_SUCCESS && type == REG_DWORD && d <= max) v = d;
    };
    get(L"Mode", g_cfg.mode, MODE_PTM);
    get(L"BindKind", g_cfg.bindKind, BIND_KEY);
    get(L"BindCode", g_cfg.bindCode, 0xFF);
    get(L"BindScan", g_cfg.bindScan, 0x3FF);
    get(L"Scope", g_cfg.scope, SCOPE_DEFAULT);
    get(L"Sounds", g_cfg.sounds, 1);
    get(L"Overlay", g_cfg.overlay, OVL_LIVE);
    get(L"OverlayPos", g_cfg.overlayPos, POS_BR);
    get(L"OverlayStyle", g_cfg.overlayStyle, STYLE_GLOW);
    if (!IsStyle(g_cfg.overlayStyle)) g_cfg.overlayStyle = STYLE_CAPSULE;  // a removed style
    get(L"SoundTheme", g_cfg.soundTheme, 0xFF);
    get(L"VoiceGlow", g_cfg.voiceGlow, 1);
    get(L"CheckUpdates", g_cfg.checkUpdates, 1);
    get(L"AutoUpdate", g_cfg.autoUpdate, 1);
    if (!IsTheme(g_cfg.soundTheme)) g_cfg.soundTheme = THEME_CHIRP;
    auto getStr = [&](const wchar_t* name, std::wstring& v) {
        wchar_t buf[MAX_PATH * 2];
        DWORD sz = sizeof(buf) - sizeof(wchar_t), type;
        if (RegQueryValueExW(k, name, nullptr, &type, (BYTE*)buf, &sz) == ERROR_SUCCESS && type == REG_SZ) {
            buf[sz / sizeof(wchar_t)] = 0;
            v = buf;
        }
    };
    getStr(L"MuteSound", g_cfg.muteSound);
    getStr(L"UnmuteSound", g_cfg.unmuteSound);
    RegCloseKey(k);
    return true;
}

static void SaveSettings() {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegKey, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    auto set = [&](const wchar_t* name, DWORD v) { RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&v, sizeof(v)); };
    set(L"Mode", g_cfg.mode);
    set(L"BindKind", g_cfg.bindKind);
    set(L"BindCode", g_cfg.bindCode);
    set(L"BindScan", g_cfg.bindScan);
    set(L"Scope", g_cfg.scope);
    set(L"Sounds", g_cfg.sounds);
    set(L"Overlay", g_cfg.overlay);
    set(L"OverlayPos", g_cfg.overlayPos);
    set(L"OverlayStyle", g_cfg.overlayStyle);
    set(L"SoundTheme", g_cfg.soundTheme);
    set(L"VoiceGlow", g_cfg.voiceGlow);
    set(L"CheckUpdates", g_cfg.checkUpdates);
    set(L"AutoUpdate", g_cfg.autoUpdate);
    auto setStr = [&](const wchar_t* name, const std::wstring& v) {
        if (v.empty()) RegDeleteValueW(k, name);
        else RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
    };
    setStr(L"MuteSound", g_cfg.muteSound);
    setStr(L"UnmuteSound", g_cfg.unmuteSound);
    RegCloseKey(k);
}

// ---------------------------------------------------------------------------
// Start with Windows: a per-user Task Scheduler logon task. Explorer's Run-key handling is
// opaque (it silently skipped Hush even with a StartupApproved value), and only a task can
// start Hush elevated, which games running as administrator need to see the hotkey.
// ---------------------------------------------------------------------------

enum AutoMode { AM_OFF, AM_NORMAL, AM_ELEVATED };

#define WM_APP_AUTOSTART (WM_APP + 4)  // an elevated task change finished (see StartElevatedTask)

static HWND g_hwnd;
static HWND g_settingsHwnd;  // the settings window while it is open
static void SettingsSync();  // refresh its controls after a change from anywhere
static void OpenSettings();
static bool g_autoBusy = false;  // an elevated change is waiting on UAC; ignore autostart clicks

static const wchar_t* kApprovedKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
static const wchar_t* kExeName = L"Hush.exe";

static bool IsElevated() {
    HANDLE tok;
    TOKEN_ELEVATION elev = {};
    DWORD sz;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &sz);
        CloseHandle(tok);
    }
    return elev.TokenIsElevated != 0;
}

// "DOMAIN\user" of this process's token. The elevated helper is handed the caller's name
// instead, since a standard user's UAC prompt can elevate as a different account.
static std::wstring& TaskUser() {
    static std::wstring user;
    if (user.empty()) {
        HANDLE tok;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
            BYTE buf[256];
            DWORD len;
            if (GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &len)) {
                wchar_t name[256], dom[256];
                DWORD nn = 256, dn = 256;
                SID_NAME_USE use;
                if (LookupAccountSidW(nullptr, ((TOKEN_USER*)buf)->User.Sid, name, &nn, dom, &dn, &use))
                    user = std::wstring(dom) + L"\\" + name;
            }
            CloseHandle(tok);
        }
    }
    return user;
}

static std::wstring ExePath() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    return std::wstring(path, n);
}

// An elevated task runs Hush.exe with no UAC prompt at every login, so it must never point at a
// file a non-administrator can replace. This reads the real DACLs (owner, the exe, its folder,
// and every parent folder, which could be renamed away) and looks for write-type rights granted
// to Everyone, Authenticated Users, Users, INTERACTIVE or the current user. It fails closed.
typedef std::vector<std::vector<BYTE>> SidList;

static void AddSid(SidList& v, PSID s) {
    const DWORD n = GetLengthSid(s);
    v.emplace_back((BYTE*)s, (BYTE*)s + n);
}

static SidList NonAdminSids() {
    SidList v;
    static const WELL_KNOWN_SID_TYPE kinds[] = {WinWorldSid, WinAuthenticatedUserSid, WinBuiltinUsersSid, WinInteractiveSid};
    for (WELL_KNOWN_SID_TYPE k : kinds) {
        BYTE b[SECURITY_MAX_SID_SIZE];
        DWORD n = sizeof(b);
        if (CreateWellKnownSid(k, nullptr, b, &n)) AddSid(v, b);
    }
    HANDLE tok;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        BYTE buf[256];
        DWORD len;
        if (GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &len)) AddSid(v, ((TOKEN_USER*)buf)->User.Sid);
        CloseHandle(tok);
    }
    const std::wstring& user = TaskUser();  // the account the task is for (the elevated helper may be another one)
    if (!user.empty()) {
        BYTE b[SECURITY_MAX_SID_SIZE];
        wchar_t dom[256];
        DWORD n = sizeof(b), dn = 256;
        SID_NAME_USE use;
        if (LookupAccountNameW(nullptr, user.c_str(), b, &n, dom, &dn, &use)) AddSid(v, b);
    }
    return v;
}

static bool OwnerIsTrusted(PSID owner) {
    static const WELL_KNOWN_SID_TYPE kinds[] = {WinBuiltinAdministratorsSid, WinLocalSystemSid};
    for (WELL_KNOWN_SID_TYPE k : kinds) {
        BYTE b[SECURITY_MAX_SID_SIZE];
        DWORD n = sizeof(b);
        if (CreateWellKnownSid(k, nullptr, b, &n) && EqualSid(owner, b)) return true;
    }
    PSID ti = nullptr;  // NT SERVICE TrustedInstaller owns Program Files
    bool ok = ConvertStringSidToSidW(L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464", &ti) &&
              EqualSid(owner, ti);
    if (ti) LocalFree(ti);
    return ok;
}

// True if `path` is not owned by an administrator-class account, or its DACL allows any of
// `mask` to one of `sids`.
static bool ObjectChangeableByNonAdmins(const std::wstring& path, DWORD mask, const SidList& sids) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    PSID owner = nullptr;
    PACL dacl = nullptr;
    if (GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                              &owner, nullptr, &dacl, nullptr, &sd) != ERROR_SUCCESS)
        return true;
    bool bad = !owner || !dacl || !OwnerIsTrusted(owner);  // a null DACL is full access for everyone
    for (WORD i = 0; !bad && i < dacl->AceCount; i++) {
        void* ace;
        if (!GetAce(dacl, i, &ace)) { bad = true; break; }
        const ACE_HEADER* h = (const ACE_HEADER*)ace;
        if (h->AceType != ACCESS_ALLOWED_ACE_TYPE && h->AceType != ACCESS_ALLOWED_CALLBACK_ACE_TYPE) continue;
        if (h->AceFlags & INHERIT_ONLY_ACE) continue;  // applies to children, not to this object
        const ACCESS_ALLOWED_ACE* a = (const ACCESS_ALLOWED_ACE*)ace;
        if (!(a->Mask & mask)) continue;
        for (const auto& s : sids)
            if (EqualSid((PSID)&a->SidStart, (PSID)s.data())) { bad = true; break; }
    }
    LocalFree(sd);
    return bad;
}

static bool PathTrustedForAdmin(const std::wstring& exe) {
    const SidList sids = NonAdminSids();
    // The exe and its folder: anything that lets a non-admin replace, delete or re-permission them.
    const DWORD self = FILE_WRITE_DATA | FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL;
    // Parent folders only matter if they allow the child folder to be removed or re-permissioned.
    const DWORD parent = FILE_DELETE_CHILD | WRITE_DAC | WRITE_OWNER | GENERIC_ALL;
    if (exe.empty() || ObjectChangeableByNonAdmins(exe, self, sids)) return false;
    std::wstring dir = exe;
    bool first = true;
    for (;;) {
        const size_t slash = dir.find_last_of(L'\\');
        if (slash == std::wstring::npos || slash < 3) break;  // reached the drive root
        dir.resize(slash);
        if (ObjectChangeableByNonAdmins(dir, first ? self : parent, sids)) return false;
        first = false;
    }
    return !ObjectChangeableByNonAdmins(dir + L"\\", parent, sids);  // the drive root
}

static bool ExeLocationTrusted() { return PathTrustedForAdmin(ExePath()); }

struct Bstr {
    BSTR s;
    explicit Bstr(const wchar_t* v) : s(SysAllocString(v)) {}
    ~Bstr() { SysFreeString(s); }
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;
    operator BSTR() const { return s; }
};

static VARIANT EmptyVariant() {
    VARIANT v;
    VariantInit(&v);
    return v;
}

struct TaskSvc {
    Microsoft::WRL::ComPtr<ITaskService> svc;
    Microsoft::WRL::ComPtr<ITaskFolder> folder;  // root
    bool Open() {
        if (kDev) return false;  // the dev build never reads or writes scheduled tasks
        if (FAILED(CoCreateInstance(__uuidof(TaskScheduler), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&svc))))
            return false;
        VARIANT e = EmptyVariant();
        if (FAILED(svc->Connect(e, e, e, e))) return false;
        Bstr root(L"\\");
        return SUCCEEDED(svc->GetFolder(root, &folder)) && folder;
    }
};

struct TaskInfo {
    bool found = false, enabled = false, elevated = false, ours = false;
    std::wstring exe;
};

static const wchar_t kTaskDescription[] = L"Starts Hush when you sign in.";

static bool GetExecAction(ITaskDefinition* def, Microsoft::WRL::ComPtr<IExecAction>& out) {
    Microsoft::WRL::ComPtr<IActionCollection> acts;
    Microsoft::WRL::ComPtr<IAction> a;
    return SUCCEEDED(def->get_Actions(&acts)) && acts && SUCCEEDED(acts->get_Item(1, &a)) && a &&
           SUCCEEDED(a.As(&out)) && out;
}

static TaskInfo ReadTask(ITaskFolder* f, const std::wstring& name, Microsoft::WRL::ComPtr<IRegisteredTask>* keep = nullptr) {
    TaskInfo t;
    Microsoft::WRL::ComPtr<IRegisteredTask> rt;
    Bstr n(name.c_str());
    if (FAILED(f->GetTask(n, &rt)) || !rt) return t;
    t.found = true;
    VARIANT_BOOL en = VARIANT_FALSE;
    rt->get_Enabled(&en);
    t.enabled = en != VARIANT_FALSE;
    bool ourDescription = false;
    Microsoft::WRL::ComPtr<ITaskDefinition> def;
    if (SUCCEEDED(rt->get_Definition(&def)) && def) {
        Microsoft::WRL::ComPtr<IRegistrationInfo> info;
        BSTR d = nullptr;
        if (SUCCEEDED(def->get_RegistrationInfo(&info)) && info && SUCCEEDED(info->get_Description(&d)) && d) {
            ourDescription = lstrcmpW(d, kTaskDescription) == 0;
            SysFreeString(d);
        }
        Microsoft::WRL::ComPtr<IPrincipal> pr;
        TASK_RUNLEVEL_TYPE lvl = TASK_RUNLEVEL_LUA;
        if (SUCCEEDED(def->get_Principal(&pr)) && pr && SUCCEEDED(pr->get_RunLevel(&lvl)))
            t.elevated = lvl == TASK_RUNLEVEL_HIGHEST;
        Microsoft::WRL::ComPtr<IExecAction> ex;
        BSTR p = nullptr;
        if (GetExecAction(def.Get(), ex) && SUCCEEDED(ex->get_Path(&p)) && p) {
            t.exe = p;
            SysFreeString(p);
        }
    }
    if (t.exe.size() > 1 && t.exe.front() == L'"' && t.exe.back() == L'"') t.exe = t.exe.substr(1, t.exe.size() - 2);
    size_t slash = t.exe.find_last_of(L"\\/");
    const wchar_t* leaf = t.exe.c_str() + (slash == std::wstring::npos ? 0 : slash + 1);
    // Ours by what we wrote (the description) or by the file name, so one odd path can't orphan the task.
    t.ours = !t.exe.empty() &&
             (ourDescription || lstrcmpiW(leaf, kExeName) == 0 || lstrcmpiW(t.exe.c_str(), ExePath().c_str()) == 0);
    if (keep) *keep = rt;
    return t;
}

// "Hush", unless a task of that name already exists and belongs to something else.
static std::wstring TaskNameFor(ITaskFolder* f) {
    TaskInfo t = ReadTask(f, kAppName);
    if (!t.found || t.ours) return kAppName;
    const std::wstring& u = TaskUser();
    size_t slash = u.find_last_of(L'\\');
    return std::wstring(kAppName) + L" (" + (slash == std::wstring::npos ? u : u.substr(slash + 1)) + L")";
}

static HRESULT RegisterTask(ITaskFolder* f, const std::wstring& name, ITaskDefinition* def) {
    Bstr n(name.c_str());
    VARIANT e = EmptyVariant();
    Microsoft::WRL::ComPtr<IRegisteredTask> reg;
    return f->RegisterTaskDefinition(n, def, TASK_CREATE_OR_UPDATE, e, e, TASK_LOGON_INTERACTIVE_TOKEN, e, &reg);
}

static bool SetExecPath(IExecAction* ex) {
    const std::wstring exe = ExePath();
    const std::wstring dir = exe.substr(0, exe.find_last_of(L'\\'));
    Bstr p(exe.c_str()), d(dir.c_str());
    return SUCCEEDED(ex->put_Path(p)) && SUCCEEDED(ex->put_WorkingDirectory(d));
}

// Create (normal / elevated) or delete the task. Anything that touches a highest-run-level task
// needs administrator rights; the caller arranges that.
static bool ApplyTask(AutoMode mode) {
    using Microsoft::WRL::ComPtr;
    if (mode == AM_ELEVATED && !ExeLocationTrusted()) return false;
    TaskSvc s;
    if (!s.Open()) return false;
    const std::wstring name = TaskNameFor(s.folder.Get());
    if (mode == AM_OFF) {
        Bstr n(name.c_str());
        HRESULT hr = s.folder->DeleteTask(n, 0);
        return SUCCEEDED(hr) || hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }

    ComPtr<ITaskDefinition> def;
    if (FAILED(s.svc->NewTask(0, &def)) || !def) return false;
    const std::wstring& user = TaskUser();
    if (user.empty()) return false;
    Bstr bUser(user.c_str());

    ComPtr<IRegistrationInfo> info;
    if (SUCCEEDED(def->get_RegistrationInfo(&info)) && info) {
        Bstr d(kTaskDescription);
        info->put_Description(d);
    }

    ComPtr<IPrincipal> pr;
    if (FAILED(def->get_Principal(&pr)) || !pr) return false;
    pr->put_UserId(bUser);
    pr->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN);
    pr->put_RunLevel(mode == AM_ELEVATED ? TASK_RUNLEVEL_HIGHEST : TASK_RUNLEVEL_LUA);

    ComPtr<ITaskSettings> set;
    if (FAILED(def->get_Settings(&set)) || !set) return false;
    Bstr noLimit(L"PT0S");
    set->put_Enabled(VARIANT_TRUE);
    set->put_DisallowStartIfOnBatteries(VARIANT_FALSE);
    set->put_StopIfGoingOnBatteries(VARIANT_FALSE);
    set->put_ExecutionTimeLimit(noLimit);
    set->put_MultipleInstances(TASK_INSTANCES_IGNORE_NEW);
    set->put_Priority(4);  // the default (7) is below-normal CPU/IO/memory priority: sluggish hotkey under game load
    set->put_StartWhenAvailable(VARIANT_FALSE);
    set->put_AllowHardTerminate(VARIANT_TRUE);

    ComPtr<ITriggerCollection> trigs;
    ComPtr<ITrigger> trig;
    ComPtr<ILogonTrigger> logon;
    if (FAILED(def->get_Triggers(&trigs)) || !trigs || FAILED(trigs->Create(TASK_TRIGGER_LOGON, &trig)) || !trig ||
        FAILED(trig.As(&logon)))
        return false;
    logon->put_UserId(bUser);

    ComPtr<IActionCollection> acts;
    ComPtr<IAction> act;
    ComPtr<IExecAction> ex;
    if (FAILED(def->get_Actions(&acts)) || !acts || FAILED(acts->Create(TASK_ACTION_EXEC, &act)) || !act ||
        FAILED(act.As(&ex)) || !SetExecPath(ex.Get()))
        return false;

    return SUCCEEDED(RegisterTask(s.folder.Get(), name, def.Get()));
}

// Point an existing task at the current exe, but only if the file it names is gone (the exe was
// moved): a second copy of Hush run from elsewhere must not take the task over. Keeps every other
// setting, including a user's "disabled". An elevated task can only be rewritten by an elevated
// instance, and is dropped to the normal run level whenever its exe sits somewhere a non-admin
// can write.
static void RepairTaskPath() {
    using Microsoft::WRL::ComPtr;
    TaskSvc s;
    if (!s.Open()) return;
    const std::wstring name = TaskNameFor(s.folder.Get());
    ComPtr<IRegisteredTask> rt;
    TaskInfo t = ReadTask(s.folder.Get(), name, &rt);
    if (!t.found || !t.ours) return;
    const bool moved = GetFileAttributesW(t.exe.c_str()) == INVALID_FILE_ATTRIBUTES;
    const bool downgrade = t.elevated && !PathTrustedForAdmin(moved ? ExePath() : t.exe);
    if (!moved && !downgrade) return;
    if (t.elevated && !IsElevated()) return;
    ComPtr<ITaskDefinition> def;
    ComPtr<IExecAction> ex;
    if (FAILED(rt->get_Definition(&def)) || !def || !GetExecAction(def.Get(), ex)) return;
    if (moved && !SetExecPath(ex.Get())) return;
    if (downgrade) {
        ComPtr<IPrincipal> pr;
        if (FAILED(def->get_Principal(&pr)) || !pr || FAILED(pr->put_RunLevel(TASK_RUNLEVEL_LUA))) return;
    }
    RegisterTask(s.folder.Get(), name, def.Get());
}

// Cached task state: refreshed at launch, whenever the tray menu opens and after each change.
static struct { bool on = false, elevated = false; } g_auto;

static void RefreshAutostart() {
    g_auto = {};
    TaskSvc s;
    if (!s.Open()) return;
    TaskInfo t = ReadTask(s.folder.Get(), TaskNameFor(s.folder.Get()));
    g_auto.on = t.found && t.enabled;
    g_auto.elevated = t.found && t.elevated;
}

static bool AutostartEnabled() { return g_auto.on; }

struct ElevJob { std::wstring exe, args; HWND hwnd; };

// Worker: the UAC prompt blocks ShellExecuteEx, so keep it off the UI thread (hotkey and tray
// stay live). A cancelled prompt just ends here; either way the UI thread re-reads the task.
static DWORD WINAPI ElevatedTaskThread(LPVOID p) {
    ElevJob* job = (ElevJob*)p;
    if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) {
        SHELLEXECUTEINFOW sei = {sizeof(sei)};
        sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
        sei.lpVerb = L"runas";
        sei.lpFile = job->exe.c_str();
        sei.lpParameters = job->args.c_str();
        sei.nShow = SW_HIDE;
        if (ShellExecuteExW(&sei) && sei.hProcess) {
            WaitForSingleObject(sei.hProcess, 60000);  // the helper itself takes well under a second
            CloseHandle(sei.hProcess);
        }
        CoUninitialize();
    }
    PostMessageW(job->hwnd, WM_APP_AUTOSTART, 0, 0);
    delete job;
    return 0;
}

// Relaunch ourselves through UAC just to write the task. Returns once the worker is running;
// WM_APP_AUTOSTART announces the end.
static bool StartElevatedTask(AutoMode mode) {
    static const wchar_t* modes[] = {L"off", L"normal", L"elevated"};
    ElevJob* job = new ElevJob{ExePath(), std::wstring(L"--task ") + modes[mode] + L" \"" + TaskUser() + L"\"", g_hwnd};
    HANDLE th = CreateThread(nullptr, 0, ElevatedTaskThread, job, 0, nullptr);
    if (!th) {
        delete job;
        return false;
    }
    CloseHandle(th);
    return true;
}

static void ChangeAutostart(AutoMode want) {
    if (g_autoBusy) return;
    RefreshAutostart();
    if (want == AM_ELEVATED && !ExeLocationTrusted()) return;
    if ((want == AM_ELEVATED || g_auto.elevated) && !IsElevated()) {
        g_autoBusy = StartElevatedTask(want);
        return;
    }
    ApplyTask(want);
    RefreshAutostart();  // show what is actually there, whatever happened
}

static void SetAutostart(bool on) {
    RefreshAutostart();
    ChangeAutostart(!on ? AM_OFF : g_auto.elevated && ExeLocationTrusted() ? AM_ELEVATED : AM_NORMAL);
}

// Entry for the elevated helper: `Hush.exe --task off|normal|elevated "DOMAIN\user"`. Returns
// -1 for a normal launch, otherwise the process exit code (0 = done).
static int TaskCommandMain() {
    if (!wcsstr(GetCommandLineW(), L"--task")) return -1;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return -1;
    int rc = -1;
    for (int i = 1; i + 1 < argc; i++) {
        if (lstrcmpW(argv[i], L"--task") != 0) continue;
        AutoMode mode = AM_OFF;
        if (lstrcmpiW(argv[i + 1], L"normal") == 0) mode = AM_NORMAL;
        else if (lstrcmpiW(argv[i + 1], L"elevated") == 0) mode = AM_ELEVATED;
        else if (lstrcmpiW(argv[i + 1], L"off") != 0) { rc = 2; break; }
        if (i + 2 < argc) TaskUser() = argv[i + 2];
        if (mode == AM_ELEVATED && !ExeLocationTrusted()) { rc = 3; break; }  // never from a user-writable folder
        if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) { rc = 1; break; }
        rc = ApplyTask(mode) ? 0 : 1;
        CoUninitialize();
        break;
    }
    LocalFree(argv);
    return rc;
}

// One-time move from the old Run-key autostart. A user who had turned it off in Task Manager
// (StartupApproved odd) stays off; otherwise it becomes a task. The old values always go.
static void MigrateAutostart() {
    bool legacy = false, disabled = false;
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        legacy = RegQueryValueExW(k, kAppName, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
        RegCloseKey(k);
    }
    if (legacy && RegOpenKeyExW(HKEY_CURRENT_USER, kApprovedKey, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        BYTE v[12];
        DWORD size = sizeof(v);
        disabled = RegQueryValueExW(k, kAppName, nullptr, nullptr, v, &size) == ERROR_SUCCESS && size && (v[0] & 1);
        RegCloseKey(k);
    }
    RefreshAutostart();
    bool moved = true;  // false only if the task could not be created: keep the old entry then
    if (legacy && !disabled) {
        TaskSvc s;
        const bool haveTask = s.Open() && ReadTask(s.folder.Get(), TaskNameFor(s.folder.Get())).found;
        if (!haveTask) moved = ApplyTask(AM_NORMAL);
    }
    if (moved) {
        for (const wchar_t* key : {kRunKey, kApprovedKey}) {
            if (RegOpenKeyExW(HKEY_CURRENT_USER, key, 0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
                RegDeleteValueW(k, kAppName);
                RegCloseKey(k);
            }
        }
    }
    RepairTaskPath();
    RefreshAutostart();
}

// ---------------------------------------------------------------------------
// Bindings
// ---------------------------------------------------------------------------

struct MouseButton { DWORD code; USHORT down, up; const wchar_t* name; };
static const MouseButton kMouseButtons[] = {
    {3, RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP, L"Middle button"},
    {4, RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_4_UP, L"Back side button"},
    {5, RI_MOUSE_BUTTON_5_DOWN, RI_MOUSE_BUTTON_5_UP, L"Forward side button"},
};

static const MouseButton* FindMouseButton(DWORD code) {
    for (auto& b : kMouseButtons)
        if (b.code == code) return &b;
    return nullptr;
}

static std::wstring BindName() {
    if (g_cfg.bindKind == BIND_MOUSE) {
        auto b = FindMouseButton(g_cfg.bindCode);
        return b ? b->name : L"(none)";
    }
    LONG lp = (LONG)((g_cfg.bindScan & 0xFF) << 16);
    if (g_cfg.bindScan & 0x100) lp |= 1 << 24;
    if (g_cfg.bindScan & 0x200) lp = 0x45 << 16;  // Pause arrives as E1 1D; its name lives at 45
    wchar_t name[64] = {};
    if (GetKeyNameTextW(lp, name, 64) > 0) return name;
    wchar_t buf[32];
    wsprintfW(buf, L"Key 0x%02X", g_cfg.bindCode);
    return buf;
}

// ---------------------------------------------------------------------------
// Audio
// ---------------------------------------------------------------------------

#define WM_APP_TRAY    (WM_APP + 1)
#define WM_APP_REFRESH (WM_APP + 2)  // mute changed outside this app
#define WM_APP_DEVICES (WM_APP + 3)  // capture devices added/removed/default changed

static ComPtr<IMMDeviceEnumerator> g_devices;
// Event context passed to SetMute so our own changes can be told apart.
static const GUID kMuteContext = {0x6d1c7a2e, 0x4b8f, 0x4e1a, {0x9c, 0x31, 0x52, 0x7e, 0x0f, 0x8a, 0x1d, 0x44}};
static std::atomic<bool> g_refreshPending, g_devicesPending;

static void CollectEndpoints(std::vector<ComPtr<IAudioEndpointVolume>>& out, std::vector<ComPtr<IMMDevice>>* devs = nullptr) {
    if (!g_devices) return;
    auto add = [&](IMMDevice* d) {
        ComPtr<IAudioEndpointVolume> v;
        if (SUCCEEDED(d->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)v.GetAddressOf()))) {
            out.push_back(v);
            if (devs) devs->push_back(d);
        }
    };
    if (g_cfg.scope == SCOPE_ALL) {
        ComPtr<IMMDeviceCollection> list;
        if (FAILED(g_devices->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &list))) return;
        UINT n = 0;
        list->GetCount(&n);
        for (UINT i = 0; i < n; i++) {
            ComPtr<IMMDevice> d;
            if (SUCCEEDED(list->Item(i, &d))) add(d.Get());
        }
        return;
    }
    // Default device only: console and communications defaults can differ.
    std::wstring seen;
    for (ERole role : {eConsole, eCommunications}) {
        ComPtr<IMMDevice> d;
        if (FAILED(g_devices->GetDefaultAudioEndpoint(eCapture, role, &d))) continue;
        LPWSTR id = nullptr;
        d->GetId(&id);
        std::wstring s = id ? id : L"";
        CoTaskMemFree(id);
        if (s == seen) continue;
        seen = s;
        add(d.Get());
    }
}

// Muted only if every targeted endpoint is muted. Returns false, leaving `muted`
// alone, when there is no microphone to ask.
static bool g_devMuted;  // dev build only: the dry mute

// The endpoints we are watching for outside changes (WatchEndpoints refreshes them on every device
// or scope change). Reads and writes reuse them: enumerating costs ~3 ms and a press did it 3-4 times.
static std::vector<ComPtr<IAudioEndpointVolume>> g_watched;

// g_watched if it has anything, else a fresh enumeration into `scratch` (no mic yet, so look again).
static const std::vector<ComPtr<IAudioEndpointVolume>>& TargetEndpoints(std::vector<ComPtr<IAudioEndpointVolume>>& scratch) {
    if (!g_watched.empty()) return g_watched;
    CollectEndpoints(scratch);
    return scratch;
}

static bool ReadMuted(bool& muted) {
    std::vector<ComPtr<IAudioEndpointVolume>> scratch;
    const auto& eps = TargetEndpoints(scratch);
    if (eps.empty()) return false;
    if (kDev) {
        muted = g_devMuted;
        return true;
    }
    muted = true;
    for (auto& v : eps) {
        BOOL m = FALSE;
        if (SUCCEEDED(v->GetMute(&m)) && !m) { muted = false; break; }
    }
    return true;
}

static void WriteMuted(bool mute) {
    if (kDev) {
        g_devMuted = mute;
        return;
    }
    std::vector<ComPtr<IAudioEndpointVolume>> scratch;
    for (auto& v : TargetEndpoints(scratch)) v->SetMute(mute, &kMuteContext);
}

// Core Audio calls these on its own threads; they only post to the UI thread.
class VolumeWatcher : public IAudioEndpointVolumeCallback {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IAudioEndpointVolumeCallback)) { *out = this; return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA d) override {
        if (d && d->guidEventContext != kMuteContext && !g_refreshPending.exchange(true))
            PostMessageW(g_hwnd, WM_APP_REFRESH, 0, 0);
        return S_OK;
    }
};

class DeviceWatcher : public IMMNotificationClient {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) { *out = this; return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { Post(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { Post(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { Post(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole, LPCWSTR) override {
        if (flow == eCapture) Post();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    static void Post() {
        if (!g_devicesPending.exchange(true)) PostMessageW(g_hwnd, WM_APP_DEVICES, 0, 0);
    }
};

static VolumeWatcher g_volumeWatcher;
static DeviceWatcher g_deviceWatcher;

static std::vector<ComPtr<IMMDevice>> g_watchedDevs;  // the same endpoints as devices, for the voice meter

static void VoiceSetup();
static void VoiceStop();

static void UnwatchEndpoints() {
    for (auto& v : g_watched) v->UnregisterControlChangeNotify(&g_volumeWatcher);
    g_watched.clear();
    g_watchedDevs.clear();
}

static void WatchEndpoints() {
    UnwatchEndpoints();
    CollectEndpoints(g_watched, &g_watchedDevs);
    for (auto& v : g_watched) v->RegisterControlChangeNotify(&g_volumeWatcher);
    VoiceSetup();
}

// ---------------------------------------------------------------------------
// Live voice (Edge): is an app listening on the targeted mics, and how loud is the signal?
// Both come from Core Audio's read-only side: each endpoint's IAudioMeterInformation (a peak the
// audio engine already computes) and its audio sessions' state, delivered as events. No capture
// stream is ever opened, so Windows never counts Hush as using the microphone.
// Session notifications are only delivered to a multithreaded apartment, and the UI thread is an STA,
// so a small worker thread follows the sessions and tells the UI thread when "anyone is listening"
// changes. The meter is read on the UI thread, and only while someone is listening.
// ---------------------------------------------------------------------------

#define WM_APP_UPDATE (WM_APP + 7)  // the update check finished: wp = 1 and lp = UpdateResult*, or wp = 0 on failure
#define WM_APP_VOICE (WM_APP + 6) // wp = 1: an app is capturing from the targeted mics, 0: nobody is

static bool VoiceFeatureOn() { return g_cfg.overlayStyle == STYLE_EDGE && g_cfg.voiceGlow; }

struct VoiceSession {
    ComPtr<IAudioSessionControl> ctl;
    std::wstring id;
};
static std::vector<ComPtr<IAudioMeterInformation>> g_voiceMeters;  // UI thread
static HANDLE g_vwThread, g_vwCmd, g_vwWake, g_vwStop;             // worker; cmd: follow g_vwIds, wake: a session changed
static std::vector<std::wstring> g_vwIds;                          // endpoints the worker should follow
static std::vector<ComPtr<IAudioSessionControl>> g_voiceNew;       // announced by Core Audio, not yet adopted
static SRWLOCK g_voiceLock = SRWLOCK_INIT;                         // guards g_vwIds and g_voiceNew

// Core Audio calls these on its own threads; they only hand over and wake the worker.
class VoiceEvents : public IAudioSessionEvents {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IAudioSessionEvents)) { *out = this; return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDisplayNameChanged(LPCWSTR, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnIconPathChanged(LPCWSTR, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnSimpleVolumeChanged(float, BOOL, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnChannelVolumeChanged(DWORD, float[], DWORD, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnGroupingParamChanged(LPCGUID, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnStateChanged(AudioSessionState) override { SetEvent(g_vwWake); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnSessionDisconnected(AudioSessionDisconnectReason) override { SetEvent(g_vwWake); return S_OK; }
};

class VoiceNotify : public IAudioSessionNotification {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IAudioSessionNotification)) { *out = this; return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnSessionCreated(IAudioSessionControl* c) override {
        AcquireSRWLockExclusive(&g_voiceLock);
        g_voiceNew.push_back(c);
        ReleaseSRWLockExclusive(&g_voiceLock);
        SetEvent(g_vwWake);
        return S_OK;
    }
};

static VoiceEvents g_voiceEvents;
static VoiceNotify g_voiceNotify;

// Worker thread: starts following a capture session's state (once; the same session can arrive twice).
static void VoiceAdopt(std::vector<VoiceSession>& sessions, IAudioSessionControl* c) {
    ComPtr<IAudioSessionControl2> c2;
    LPWSTR raw = nullptr;
    if (FAILED(c->QueryInterface(IID_PPV_ARGS(&c2))) || FAILED(c2->GetSessionInstanceIdentifier(&raw)) || !raw) return;
    std::wstring id = raw;
    CoTaskMemFree(raw);
    for (auto& e : sessions)
        if (e.id == id) return;
    if (FAILED(c->RegisterAudioSessionNotification(&g_voiceEvents))) return;
    sessions.push_back({c, id});
}

// Worker thread: takes in newly announced sessions, drops finished ones, and says whether any
// session on the targeted mics is Active (an app is capturing right now): how many are.
static int VoiceActiveCount(std::vector<VoiceSession>& sessions) {
    std::vector<ComPtr<IAudioSessionControl>> fresh;
    AcquireSRWLockExclusive(&g_voiceLock);
    fresh.swap(g_voiceNew);
    ReleaseSRWLockExclusive(&g_voiceLock);
    for (auto& c : fresh) VoiceAdopt(sessions, c.Get());
    int active = 0;
    for (size_t i = 0; i < sessions.size();) {
        AudioSessionState st = AudioSessionStateExpired;
        if (FAILED(sessions[i].ctl->GetState(&st)) || st == AudioSessionStateExpired) {
            sessions[i].ctl->UnregisterAudioSessionNotification(&g_voiceEvents);
            sessions.erase(sessions.begin() + i);
            continue;
        }
        active += st == AudioSessionStateActive;
        i++;
    }
    return active;
}

static DWORD WINAPI VoiceThread(void*) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        ComPtr<IMMDeviceEnumerator> devices;
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices));
        std::vector<ComPtr<IAudioSessionManager2>> mgrs;
        std::vector<VoiceSession> sessions;
        bool listening = false;
        auto release = [&] {
            for (auto& m : mgrs) m->UnregisterSessionNotification(&g_voiceNotify);
            for (auto& s : sessions) s.ctl->UnregisterAudioSessionNotification(&g_voiceEvents);
            mgrs.clear();
            sessions.clear();
            AcquireSRWLockExclusive(&g_voiceLock);
            g_voiceNew.clear();
            ReleaseSRWLockExclusive(&g_voiceLock);
        };
        const HANDLE waits[] = {g_vwStop, g_vwCmd, g_vwWake};
        for (;;) {
            const DWORD w = WaitForMultipleObjects(3, waits, FALSE, INFINITE);
            if (w != WAIT_OBJECT_0 + 1 && w != WAIT_OBJECT_0 + 2) break;
            if (w == WAIT_OBJECT_0 + 1) {  // follow a new set of endpoints
                release();
                std::vector<std::wstring> ids;
                AcquireSRWLockShared(&g_voiceLock);
                ids = g_vwIds;
                ReleaseSRWLockShared(&g_voiceLock);
                for (auto& id : ids) {
                    ComPtr<IMMDevice> d;
                    ComPtr<IAudioSessionManager2> mgr;
                    if (!devices || FAILED(devices->GetDevice(id.c_str(), &d)) ||
                        FAILED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)mgr.GetAddressOf())) ||
                        FAILED(mgr->RegisterSessionNotification(&g_voiceNotify)))
                        continue;
                    ComPtr<IAudioSessionEnumerator> list;
                    int n = 0;
                    if (SUCCEEDED(mgr->GetSessionEnumerator(&list)) && SUCCEEDED(list->GetCount(&n)))
                        for (int i = 0; i < n; i++) {
                            ComPtr<IAudioSessionControl> c;
                            if (SUCCEEDED(list->GetSession(i, &c))) VoiceAdopt(sessions, c.Get());
                        }
                    mgrs.push_back(std::move(mgr));
                }
            }
            const int active = VoiceActiveCount(sessions);
            const bool any = active > 0;
            Log(L"voice: worker sees %zu capture sessions, %d active", sessions.size(), active);
            if (any != listening) {
                listening = any;
                PostMessageW(g_hwnd, WM_APP_VOICE, any, 0);
            }
        }
        release();
    }
    CoUninitialize();
    return 0;
}

// The loudest peak (0..1, linear) over the targeted mics right now.
static float VoicePeak() {
    float peak = 0;
    for (auto& m : g_voiceMeters) {
        float p = 0;
        if (SUCCEEDED(m->GetPeakValue(&p))) peak = std::max(peak, p);
    }
    return peak;
}

static void VoiceStop() {
    g_voiceMeters.clear();
    if (!g_vwThread) return;
    SetEvent(g_vwStop);
    WaitForSingleObject(g_vwThread, 3000);
    for (HANDLE* h : {&g_vwThread, &g_vwCmd, &g_vwWake, &g_vwStop}) {
        CloseHandle(*h);
        *h = nullptr;
    }
}

// Follows the watched endpoints, if the feature applies (Edge, setting on); else follows nothing.
// The worker reports back through WM_APP_VOICE when "someone is listening" changes.
static void VoiceSetup() {
    g_voiceMeters.clear();
    std::vector<std::wstring> ids;
    if (VoiceFeatureOn())
        for (auto& d : g_watchedDevs) {
            ComPtr<IAudioMeterInformation> m;
            LPWSTR id = nullptr;
            if (SUCCEEDED(d->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, nullptr, (void**)m.GetAddressOf())) &&
                SUCCEEDED(d->GetId(&id)) && id) {
                g_voiceMeters.push_back(m);
                ids.push_back(id);
            }
            CoTaskMemFree(id);
        }
    if (!g_vwThread && ids.empty()) return;  // nothing to follow, and no worker to tell
    AcquireSRWLockExclusive(&g_voiceLock);
    g_vwIds = std::move(ids);
    ReleaseSRWLockExclusive(&g_voiceLock);
    if (!g_vwThread) {
        g_vwStop = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_vwCmd = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_vwWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_vwThread = CreateThread(nullptr, 0, VoiceThread, nullptr, 0, nullptr);
    }
    SetEvent(g_vwCmd);
}

// ---------------------------------------------------------------------------
// Feedback sounds: the theme's pair (generated or embedded) or the user's own
// .wav files, loaded into memory once and played async.
// ---------------------------------------------------------------------------

static std::vector<BYTE> g_sndMute, g_sndUnmute;    // current theme
static std::vector<BYTE> g_userMute, g_userUnmute;  // custom files; empty = use the theme

// Reads a .wav file whole. Returns nothing for a missing, oversized or non-WAV file.
static std::vector<BYTE> LoadWav(const std::wstring& path) {
    std::vector<BYTE> data;
    if (path.empty()) return data;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return data;
    LARGE_INTEGER size;
    if (GetFileSizeEx(f, &size) && size.QuadPart > 44 && size.QuadPart <= 8 * 1024 * 1024) {
        data.resize((size_t)size.QuadPart);
        DWORD got = 0;
        if (!ReadFile(f, data.data(), (DWORD)data.size(), &got, nullptr) || got != data.size()) data.clear();
    }
    CloseHandle(f);
    if (data.size() < 12 || memcmp(data.data(), "RIFF", 4) != 0 || memcmp(data.data() + 8, "WAVE", 4) != 0) data.clear();
    return data;
}

static std::vector<BYTE> MakeChirp(std::initializer_list<float> freqs, int msEach) {
    const int rate = 44100;
    const int each = rate * msEach / 1000;
    const int total = each * (int)freqs.size();
    const DWORD dataBytes = total * 2;
    std::vector<BYTE> buf(44 + dataBytes);
    BYTE* p = buf.data();
    auto u32 = [&](size_t off, uint32_t v) { memcpy(p + off, &v, 4); };
    auto u16 = [&](size_t off, uint16_t v) { memcpy(p + off, &v, 2); };
    memcpy(p, "RIFF", 4); u32(4, 36 + dataBytes);
    memcpy(p + 8, "WAVEfmt ", 8); u32(16, 16);
    u16(20, 1); u16(22, 1); u32(24, rate); u32(28, rate * 2); u16(32, 2); u16(34, 16);
    memcpy(p + 36, "data", 4); u32(40, dataBytes);

    int16_t* s = (int16_t*)(p + 44);
    const int fade = rate * 6 / 1000;
    double phase = 0;
    int i = 0;
    for (float f : freqs) {
        for (int k = 0; k < each; k++, i++) {
            double env = 1.0;
            if (k < fade) env = (double)k / fade;
            else if (k > each - fade) env = (double)(each - k) / fade;
            phase += 2.0 * 3.14159265358979 * f / rate;
            s[i] = (int16_t)(std::sin(phase) * env * 0.22 * 32767);
        }
    }
    return buf;
}

// Copies an embedded .wav out of the exe, byte for byte.
static std::vector<BYTE> LoadWavResource(int id) {
    std::vector<BYTE> data;
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    HGLOBAL g = r ? LoadResource(nullptr, r) : nullptr;
    const BYTE* p = g ? (const BYTE*)LockResource(g) : nullptr;
    if (p) data.assign(p, p + SizeofResource(nullptr, r));
    return data;
}

static void LoadTheme(DWORD theme) {
    PlaySoundW(nullptr, nullptr, 0);  // stop anything still playing from the buffers being replaced
    if (theme != THEME_CHIRP) {
        g_sndMute = LoadWavResource(kThemeResBase + 2 * theme);
        g_sndUnmute = LoadWavResource(kThemeResBase + 2 * theme + 1);
        if (!g_sndMute.empty() && !g_sndUnmute.empty()) return;
    }
    g_sndMute = MakeChirp({700.f, 440.f}, 70);
    g_sndUnmute = MakeChirp({440.f, 700.f}, 70);
}

static void PlaySoundFor(bool muted) {
    if (kDev) return;  // the dev build stays silent
    const auto& user = muted ? g_userMute : g_userUnmute;
    const auto& b = !user.empty() ? user : muted ? g_sndMute : g_sndUnmute;
    PlaySoundW((LPCWSTR)b.data(), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

static void PlayFeedback(bool muted) {
    if (g_cfg.sounds) PlaySoundFor(muted);
}

static const wchar_t* ThemeName() {
    for (auto& t : kThemes)
        if (t.id == g_cfg.soundTheme) return t.name;
    return kThemes[0].name;
}

// For the menu: the file's name, or the theme's.
static std::wstring SoundName(bool muted) {
    const std::wstring& path = muted ? g_cfg.muteSound : g_cfg.unmuteSound;
    if (path.empty()) return ThemeName();
    const wchar_t* slash = wcsrchr(path.c_str(), L'\\');
    std::wstring name = slash ? slash + 1 : path;
    if ((muted ? g_userMute : g_userUnmute).empty()) name += std::wstring(L" (can't play, using ") + ThemeName() + L")";
    return name;
}

// ---------------------------------------------------------------------------
// Mic glyph (drawn procedurally, 4x4 supersampled)
// ---------------------------------------------------------------------------

static const uint32_t kRed = 0xF23F43, kGreen = 0x23A55A, kGrey = 0x80848E;

static float SegDist(float px, float py, float ax, float ay, float bx, float by) {
    float dx = bx - ax, dy = by - ay;
    float len2 = dx * dx + dy * dy;
    float t = len2 > 0 ? ((px - ax) * dx + (py - ay) * dy) / len2 : 0;
    t = t < 0 ? 0 : (t > 1 ? 1 : t);
    float ex = px - (ax + t * dx), ey = py - (ay + t * dy);
    return std::sqrt(ex * ex + ey * ey);
}

// The mic shape and its slash, in unit coordinates (0..1 across the glyph box).
static bool MicAt(float u, float v) {
    float da = std::sqrt((u - 0.5f) * (u - 0.5f) + (v - 0.47f) * (v - 0.47f));
    return SegDist(u, v, 0.5f, 0.27f, 0.5f, 0.47f) <= 0.12f ||
           (std::fabs(da - 0.205f) <= 0.04f && v >= 0.47f) ||
           SegDist(u, v, 0.5f, 0.675f, 0.5f, 0.77f) <= 0.04f ||
           SegDist(u, v, 0.39f, 0.77f, 0.61f, 0.77f) <= 0.04f;
}
static float SlashDist(float u, float v) { return SegDist(u, v, 0.24f, 0.22f, 0.76f, 0.80f); }

// Coloured disc with a white mic (slashed when muted), used by the on-screen indicator badges. ARGB, straight alpha.
// none: no microphone present, drawn grey and slashed.
static std::vector<uint32_t> RenderMicGlyph(bool muted, int size, bool none = false) {
    const uint32_t bg = none ? kGrey : muted ? kRed : kGreen;
    muted = muted || none;
    std::vector<uint32_t> px(size * size);
    const int ss = 4;
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            float r = 0, g = 0, b = 0, a = 0;
            for (int sy = 0; sy < ss; sy++) {
                for (int sx = 0; sx < ss; sx++) {
                    float u = (x + (sx + 0.5f) / ss) / size;
                    float v = (y + (sy + 0.5f) / ss) / size;
                    float dc = std::sqrt((u - 0.5f) * (u - 0.5f) + (v - 0.5f) * (v - 0.5f));
                    if (dc > 0.5f) continue;
                    uint32_t c = bg;
                    if (MicAt(u, v)) c = 0xFFFFFF;
                    if (muted) {
                        float ds = SlashDist(u, v);
                        if (ds <= 0.095f) c = bg;
                        if (ds <= 0.045f) c = 0xFFFFFF;
                    }
                    r += (c >> 16) & 0xFF; g += (c >> 8) & 0xFF; b += c & 0xFF; a += 255;
                }
            }
            if (a <= 0) { px[y * size + x] = 0; continue; }
            float k = a / 255;
            uint32_t A = (uint32_t)(a / (ss * ss) + 0.5f);
            uint32_t R = (uint32_t)(r / k + 0.5f), G = (uint32_t)(g / k + 0.5f), B = (uint32_t)(b / k + 0.5f);
            px[y * size + x] = (A << 24) | (R << 16) | (G << 8) | B;
        }
    }
    return px;
}

static HBITMAP CreateDib32(HDC dc, int w, int h, void** bits) {
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    return CreateDIBSection(dc, &bi, DIB_RGB_COLORS, bits, nullptr, 0);
}

// Tray icons are resources 2-4 in hush.rc (Hushie, see assets/hush.svg).
static HICON LoadTrayIcon(int id, int size) {
    HICON icon = nullptr;
    if (FAILED(LoadIconWithScaleDown(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(id), size, size, &icon))) return nullptr;
    return icon;
}

// ---------------------------------------------------------------------------
// Badge rendering: a small float canvas, signed-distance shapes, blur for glow
// and shadow. Runs when the badge changes; the result is cached (see PaintOverlay) and Edge's
// change animation has its own cheap per-frame path (EdgeLayers).
// ---------------------------------------------------------------------------

struct Mask {
    int w = 0, h = 0;
    std::vector<float> a;
    Mask(int w_, int h_) : w(w_), h(h_), a((size_t)w_ * h_, 0.f) {}
};

static float Coverage(float sd) { return std::min(1.f, std::max(0.f, 0.5f - sd)); }
static float Clamp01(float v) { return std::min(1.f, std::max(0.f, v)); }

static float SdRoundRect(float px, float py, float x, float y, float w, float h, float r) {
    float qx = std::fabs(px - (x + w / 2)) - (w / 2 - r);
    float qy = std::fabs(py - (y + h / 2)) - (h / 2 - r);
    float ox = std::max(qx, 0.f), oy = std::max(qy, 0.f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.f) - r;
}

template <class F>
static Mask MakeMask(int w, int h, F coverage) {
    Mask m(w, h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) m.a[(size_t)y * w + x] = coverage(x + 0.5f, y + 0.5f);
    return m;
}

// Copy a smaller mask into a canvas-sized one at (ox, oy).
static Mask Placed(const Mask& src, int w, int h, int ox, int oy) {
    Mask m(w, h);
    for (int y = 0; y < src.h; y++)
        for (int x = 0; x < src.w; x++) {
            int tx = ox + x, ty = oy + y;
            if (tx >= 0 && ty >= 0 && tx < w && ty < h) m.a[(size_t)ty * w + tx] = src.a[(size_t)y * src.w + x];
        }
    return m;
}

// Box radius of each of the three passes that approximate a Gaussian of the given sigma.
static int BlurRadius(float sigma) { return (int)((std::sqrt(4 * sigma * sigma + 1) - 1) / 2 + 0.5f); }

// One box pass of radius r over n samples `stride` floats apart (zero beyond the ends).
static void BoxPass(float* data, int n, int stride, int r, float* tmp) {
    const float inv = 1.f / (2 * r + 1);
    for (int i = 0; i < n; i++) tmp[i] = data[(size_t)i * stride];
    float sum = 0;
    for (int i = 0; i <= r && i < n; i++) sum += tmp[i];
    for (int i = 0; i < n; i++) {
        data[(size_t)i * stride] = sum * inv;
        if (i + r + 1 < n) sum += tmp[i + r + 1];
        if (i - r >= 0) sum -= tmp[i - r];
    }
}

// Three box passes per axis approximate a Gaussian of the given sigma.
static void Blur(Mask& m, float sigma) {
    const int r = BlurRadius(sigma);
    if (r < 1) return;
    std::vector<float> tmp(std::max(m.w, m.h));
    for (int k = 0; k < 3; k++) {
        for (int y = 0; y < m.h; y++) BoxPass(&m.a[(size_t)y * m.w], m.w, 1, r, tmp.data());
        for (int x = 0; x < m.w; x++) BoxPass(&m.a[x], m.h, m.w, r, tmp.data());
    }
}

struct Canvas {
    int w, h;
    std::vector<float> px;  // premultiplied RGBA
    Canvas(int w_, int h_) : w(w_), h(h_), px((size_t)w_ * h_ * 4, 0.f) {}

    void Blend(int x, int y, float r, float g, float b, float a) {
        if (x < 0 || y < 0 || x >= w || y >= h || a <= 0) return;
        float* p = &px[((size_t)y * w + x) * 4];
        p[0] = r * a + p[0] * (1 - a);
        p[1] = g * a + p[1] * (1 - a);
        p[2] = b * a + p[2] * (1 - a);
        p[3] = a + p[3] * (1 - a);
    }
    // Solid colour through a mask placed at (ox, oy).
    void Fill(const Mask& m, int ox, int oy, uint32_t rgb, float alpha) {
        float r = ((rgb >> 16) & 0xFF) / 255.f, g = ((rgb >> 8) & 0xFF) / 255.f, b = (rgb & 0xFF) / 255.f;
        for (int y = 0; y < m.h; y++)
            for (int x = 0; x < m.w; x++) Blend(ox + x, oy + y, r, g, b, m.a[(size_t)y * m.w + x] * alpha);
    }
    // Straight-alpha ARGB image.
    void Image(const std::vector<uint32_t>& img, int size, int ox, int oy) {
        for (int y = 0; y < size; y++)
            for (int x = 0; x < size; x++) {
                uint32_t c = img[(size_t)y * size + x];
                Blend(ox + x, oy + y, ((c >> 16) & 0xFF) / 255.f, ((c >> 8) & 0xFF) / 255.f, (c & 0xFF) / 255.f,
                      (c >> 24) / 255.f);
            }
    }
};

struct FontChoice { const wchar_t* face; int weight; };

// Segoe UI Variable (Windows 11) at its Text optical size, else classic Segoe UI.
// GDI exposes each named instance as its own family, truncated to 31 characters.
static FontChoice BadgeFont() {
    static const FontChoice kFaces[] = {
        {L"Segoe UI Variable Text Semibold", FW_SEMIBOLD},
        {L"Segoe UI Semibold", FW_SEMIBOLD},
    };
    static FontChoice chosen = [] {
        HDC dc = GetDC(nullptr);
        FontChoice pick = {L"Segoe UI", FW_BOLD};
        for (auto& f : kFaces) {
            LOGFONTW lf = {};
            lf.lfCharSet = DEFAULT_CHARSET;
            lstrcpynW(lf.lfFaceName, f.face, LF_FACESIZE);
            bool found = false;
            EnumFontFamiliesExW(dc, &lf, [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM p) -> int {
                *(bool*)p = true;
                return 0;
            }, (LPARAM)&found, 0);
            if (found) { pick = f; break; }
        }
        ReleaseDC(nullptr, dc);
        return pick;
    }();
    return chosen;
}

// White-on-black GDI text read back as a coverage mask (GDI text has no alpha).
static Mask TextMask(const wchar_t* text, int px, int spacing) {
    HDC dc = CreateCompatibleDC(nullptr);
    const FontChoice fc = BadgeFont();
    HFONT font = CreateFontW(-px, 0, 0, 0, fc.weight, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, fc.face);
    HGDIOBJ oldFont = SelectObject(dc, font);
    SetTextCharacterExtra(dc, spacing);
    const int len = lstrlenW(text);
    SIZE ts = {1, 1};
    GetTextExtentPoint32W(dc, text, len, &ts);
    Mask m(std::max(1L, ts.cx), std::max(1L, ts.cy));
    void* bits = nullptr;
    if (HBITMAP bmp = CreateDib32(dc, m.w, m.h, &bits)) {
        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        memset(bits, 0, (size_t)m.w * m.h * 4);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        TextOutW(dc, 0, 0, text, len);
        GdiFlush();
        const uint32_t* p = (const uint32_t*)bits;
        for (size_t i = 0; i < m.a.size(); i++)
            m.a[i] = std::max({(p[i] >> 16) & 0xFF, (p[i] >> 8) & 0xFF, p[i] & 0xFF}) / 255.f;
        SelectObject(dc, oldBmp);
        DeleteObject(bmp);
    }
    SelectObject(dc, oldFont);
    DeleteObject(font);
    DeleteDC(dc);
    return m;
}

// Dark translucent surface behind the Capsule: drop shadow, fill, hairline.
static void PaintMaterial(Canvas& cv, float x, float y, float w, float h, float r, float s) {
    Mask shadow = MakeMask(cv.w, cv.h, [&](float px, float py) { return Coverage(SdRoundRect(px, py, x, y + 6 * s, w, h, r)); });
    Blur(shadow, 9 * s);
    cv.Fill(shadow, 0, 0, 0x000000, 0.28f);
    Mask body = MakeMask(cv.w, cv.h, [&](float px, float py) { return Coverage(SdRoundRect(px, py, x, y, w, h, r)); });
    cv.Fill(body, 0, 0, 0x1E1F22, 0.86f);
    Mask hair = MakeMask(cv.w, cv.h, [&](float px, float py) {
        float d = SdRoundRect(px, py, x, y, w, h, r);
        return Coverage(d) - Coverage(d + 1.f);
    });
    cv.Fill(hair, 0, 0, 0xFFFFFF, 0.07f);
}

struct Badge {
    Canvas cv;
    RECT body;  // the visible shape inside the canvas; glow and shadow spill around it
};

static int Px(float v, float s) { return (int)(v * s + 0.5f); }
static int Px(int v, float s) { return Px((float)v, s); }

static Badge BuildCapsule(bool muted, bool none, const std::wstring& label, float s) {
    const wchar_t* text = !label.empty() ? label.c_str() : muted ? L"MUTED" : L"LIVE";
    Mask t = TextMask(text, Px(13, s), 0);
    const int h = Px(30, s), g = Px(20, s), padL = Px(5, s), gap = Px(7, s), padR = Px(13, s), P = Px(28, s);
    const int w = padL + g + gap + t.w + padR;
    Canvas cv(w + 2 * P, h + 2 * P);
    PaintMaterial(cv, (float)P, (float)P, (float)w, (float)h, h / 2.f, s);
    cv.Image(RenderMicGlyph(muted, g, none), g, P + padL, P + (h - g) / 2);
    cv.Fill(t, P + padL + g + gap, P + (h - t.h) / 2, 0xFFFFFF, 1.f);
    return {std::move(cv), {P, P, P + w, P + h}};
}

static Badge BuildOrb(bool muted, float s) {
    const uint32_t c = muted ? kRed : kGreen;
    const int d = Px(40, s), g = Px(34, s), P = Px(24, s);
    Canvas cv(d + 2 * P, d + 2 * P);
    const float cx = P + d / 2.f;
    Mask disc = MakeMask(cv.w, cv.h, [&](float px, float py) { return Coverage(std::hypot(px - cx, py - cx) - d / 2.f); });
    Mask glow = disc;
    Blur(glow, 9 * s);
    cv.Fill(glow, 0, 0, c, 0.5f);
    cv.Fill(disc, 0, 0, c, 0.32f);
    cv.Image(RenderMicGlyph(muted, g), g, P + (d - g) / 2, P + (d - g) / 2);
    return {std::move(cv), {P, P, P + d, P + d}};
}

static float EaseOut(float t) { t = Clamp01(t); return 1 - (1 - t) * (1 - t) * (1 - t); }

static const UINT kEdgeAnimMs = 600;

// anim: 0..1 through the state-change animation; 1 is the resting badge. The line
// draws out from the centre, its bloom flares and settles, and the word fades in.
static Badge BuildEdge(bool muted, bool bottom, float s, float anim = 1.f) {
    const uint32_t c = muted ? kRed : kGreen;
    const int W = Px(240, s), lh = Px(4, s), gap = Px(7, s), P = Px(20, s), spacing = Px(1.76f, s);
    Mask t = TextMask(muted ? L"MUTED" : L"LIVE", Px(11, s), spacing);
    const int bodyH = lh + gap + t.h;
    Canvas cv(W + 2 * P, bodyH + 2 * P);
    const float ms = anim * kEdgeAnimMs;
    const float draw = EaseOut(ms / 480), settle = EaseOut(ms / kEdgeAnimMs), word = EaseOut((ms - 120) / 340);
    const float lineY = (float)(bottom ? P + bodyH - lh : P);
    const int textY = (bottom ? P : P + lh + gap) - (int)std::lround(3 * s * (1 - word));
    // Line fades out over its outer 22% on each side. Muted is dashed, so the state
    // reads without relying on red versus green.
    const float cx = P + W / 2.f, dash = 12 * s, period = 18 * s;
    const float feather = 24 * s, reach = (W / 2.f + feather) * (0.12f + 0.88f * draw);
    Mask line = MakeMask(cv.w, cv.h, [&](float px, float py) {
        float u = (px - P) / W;
        float f = Clamp01(u < 0.22f ? u / 0.22f : u > 0.78f ? (1 - u) / 0.22f : 1.f);
        f *= Clamp01((reach - std::fabs(px - cx)) / feather);  // how far it has drawn out
        if (!muted) return Coverage(SdRoundRect(px, py, (float)P, lineY, (float)W, (float)lh, lh / 2.f)) * f;
        // Nearest dash, centred on the middle of the line, with rounded ends.
        float dc = cx + std::round((px - cx) / period) * period;
        return Coverage(SdRoundRect(px, py, dc - dash / 2, lineY, dash, (float)lh, lh / 2.f)) * f;
    });
    Mask glow = line;
    Blur(glow, (12 - 5 * settle) * s);
    cv.Fill(glow, 0, 0, c, 1 - 0.3f * settle);
    cv.Fill(line, 0, 0, c, 0.3f + 0.7f * draw);
    if (word <= 0) return {std::move(cv), {P, P, P + W, P + bodyH}};

    const int tx = P + (W - t.w + spacing) / 2;
    // Soft dark halo so the white word survives bright scenes; invisible over dark ones.
    // Blurred thin strokes spread very faint, so the halo is boosted back up after blurring.
    Mask halo = Placed(t, cv.w, cv.h, tx, textY);
    Blur(halo, 2.5f * s);
    for (float& v : halo.a) v = std::min(1.f, v * 3.f);
    cv.Fill(halo, 0, 0, 0x000000, 0.55f * word);
    Mask shade = Placed(t, cv.w, cv.h, tx, textY + Px(1, s));
    Blur(shade, 1 * s);
    cv.Fill(shade, 0, 0, 0x000000, 0.7f * word);
    Mask tglow = Placed(t, cv.w, cv.h, tx, textY);
    Blur(tglow, 4 * s);
    cv.Fill(tglow, 0, 0, c, 0.7f * word);
    cv.Fill(t, tx, textY, 0xFFFFFF, word);
    return {std::move(cv), {P, P, P + W, P + bodyH}};
}

// Coverage of a unit-coordinate shape in a size x size box, 4x4 supersampled.
template <class F>
static Mask GlyphMask(int size, F inside) {
    Mask m(size, size);
    const int ss = 4;
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
            int hits = 0;
            for (int sy = 0; sy < ss; sy++)
                for (int sx = 0; sx < ss; sx++)
                    hits += inside((x + (sx + 0.5f) / ss) / size, (y + (sy + 0.5f) / ss) / size);
            m.a[(size_t)y * size + x] = hits / float(ss * ss);
        }
    return m;
}

// Ghost: the mic on its own, white with a coloured glow. Muted cuts a red slash through it.
static Badge BuildGhost(bool muted, float s) {
    const uint32_t c = muted ? kRed : kGreen;
    const int g = Px(36, s), P = Px(16, s);
    Canvas cv(g + 2 * P, g + 2 * P);
    Mask mic = Placed(GlyphMask(g, [&](float u, float v) { return MicAt(u, v) && !(muted && SlashDist(u, v) <= 0.095f); }),
                      cv.w, cv.h, P, P);
    Mask slash = Placed(GlyphMask(g, [&](float u, float v) { return muted && SlashDist(u, v) <= 0.045f; }), cv.w, cv.h, P, P);
    Mask shape = mic;
    for (size_t i = 0; i < shape.a.size(); i++) shape.a[i] = std::max(shape.a[i], slash.a[i]);
    Mask glow = shape;
    Blur(glow, 6 * s);
    for (float& v : glow.a) v = std::min(1.f, v * 2.f);  // thin strokes blur faint; bring the glow back up
    cv.Fill(glow, 0, 0, c, 0.85f);
    Mask shade = Placed(shape, cv.w, cv.h, 0, Px(1, s));
    Blur(shade, 2 * s);
    cv.Fill(shade, 0, 0, 0x000000, 0.6f);
    cv.Fill(mic, 0, 0, 0xFFFFFF, 1.f);
    cv.Fill(slash, 0, 0, c, 1.f);
    return {std::move(cv), {P, P, P + g, P + g}};
}

// Glow: coloured light pouring in from the screen corner. No shape, no text.
static Badge BuildGlow(bool muted, DWORD pos, float s) {
    const uint32_t c = muted ? kRed : kGreen;
    const int R = Px(220, s);
    Canvas cv(R, R);
    const float ox = (pos == POS_TL || pos == POS_BL) ? 0.f : (float)R, oy = pos <= POS_TR ? 0.f : (float)R;
    // Main pool: strong at the corner and holding its colour well out, easing to nothing by
    // the box's edges so it never clips.
    Mask light = MakeMask(R, R, [&](float px, float py) {
        float t = Clamp01(std::hypot(px - ox, py - oy) / R);
        return std::pow(1 - t, 1.4f);
    });
    cv.Fill(light, 0, 0, c, 0.9f);
    // A small, lighter hot spot right in the corner, so it reads as a light source.
    const float core = 0.22f * R;
    Mask hot = MakeMask(R, R, [&](float px, float py) {
        float t = Clamp01(std::hypot(px - ox, py - oy) / core);
        return (1 - t) * (1 - t);
    });
    auto mix = [&](int shift) { return (uint32_t)((((c >> shift) & 0xFF) * 65 + 255 * 35) / 100) << shift; };
    cv.Fill(hot, 0, 0, mix(16) | mix(8) | mix(0), 0.6f);
    return {std::move(cv), {0, 0, R, R}};
}

// Edge only sits at a center position, Glow only in a corner.
static DWORD EffectivePos(DWORD style, DWORD pos) {
    const bool top = pos <= POS_TR;
    if (style == STYLE_EDGE) return top ? POS_TC : POS_BC;
    if (style == STYLE_GLOW && (pos == POS_TC || pos == POS_BC)) return top ? POS_TR : POS_BR;
    return pos;
}

static Badge BuildBadge(DWORD style, bool muted, bool none, const std::wstring& label, DWORD pos, float s) {
    return style == STYLE_ORB   ? BuildOrb(muted, s)
         : style == STYLE_EDGE  ? BuildEdge(muted, pos >= POS_BL, s)
         : style == STYLE_GHOST ? BuildGhost(muted, s)
         : style == STYLE_GLOW  ? BuildGlow(muted, pos, s)
                                : BuildCapsule(muted, none, label, s);
}

// A finished badge: premultiplied BGRA in a DIB section that stays selected into its own memory
// DC, so repainting an unchanged badge is a bare UpdateLayeredWindow.
struct Surface {
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ old = nullptr;
    uint32_t* bits = nullptr;
    int w = 0, h = 0;
    RECT body = {};  // the visible shape inside the surface; glow and shadow spill around it

    Surface() = default;
    Surface(const Surface&) = delete;
    Surface& operator=(const Surface&) = delete;
    ~Surface() { Free(); }

    void Free() {
        if (dc) {
            SelectObject(dc, old);
            DeleteDC(dc);
        }
        if (bmp) DeleteObject(bmp);
        dc = nullptr;
        bmp = nullptr;
        bits = nullptr;
        w = h = 0;
    }
    // Make this w x h (a surface that is already the right size is kept). Contents are the caller's.
    bool Ensure(int w_, int h_) {
        if (bmp && w == w_ && h == h_) return true;
        Free();
        dc = CreateCompatibleDC(nullptr);
        void* p = nullptr;
        bmp = dc ? CreateDib32(dc, w_, h_, &p) : nullptr;
        if (!bmp) {
            Free();
            return false;
        }
        old = SelectObject(dc, bmp);
        bits = (uint32_t*)p;
        w = w_;
        h = h_;
        return true;
    }
};

static bool ToSurface(const Canvas& cv, Surface& s) {
    if (!s.Ensure(cv.w, cv.h)) return false;
    const float* c = cv.px.data();
    uint32_t* p = s.bits;
    for (size_t i = 0, n = (size_t)cv.w * cv.h; i < n; i++, c += 4)
        p[i] = ((uint32_t)(c[3] * 255 + 0.5f) << 24) | ((uint32_t)(c[0] * 255 + 0.5f) << 16) |
               ((uint32_t)(c[1] * 255 + 0.5f) << 8) | (uint32_t)(c[2] * 255 + 0.5f);
    return true;
}

// Edge's change animation, cheaply. BuildEdge does the resting badge once; frames of the animation
// come from here instead, because rebuilding every mask and blur per frame cost ~4 ms at 150%.
//   - The word's three blurred layers don't change during the animation (the word only fades and
//     slides a few pixels, and a blur commutes with a shift), so they are blurred once.
//   - The line is one row band, so it is only rasterised there; its glow is that band blurred,
//     which for a (near enough) horizontal bar is the blurred horizontal profile times the
//     blurred vertical profile. Two 1-D blurs instead of a 2-D one.
// A frame differs from BuildEdge's only by sub-percent rounding at the line's ends.
// The glow is kept as those two profiles (gx, hy), so a later per-frame glow intensity (a voice
// level) is a change of one scale factor, not a rebuild.
static const float kVoiceGain = 1.2f;    // how much brighter Edge's bloom gets at full voice (x2.2)
static const float kVoiceSpread = 0.2f;  // and how much wider

struct EdgeLayers {
    bool valid = false;
    bool muted = false, bottom = false;
    float s = 0;
    int W = 0, lh = 0, gap = 0, P = 0, spacing = 0, bodyH = 0, tx = 0, M = 0;
    Mask t{1, 1}, halo{1, 1}, shade{1, 1}, tglow{1, 1};  // the three blurs carry a margin M around the word
    Canvas cv{1, 1};                                     // scratch, reused by every frame
    std::vector<float> gx, hy, tmp, band;

    bool Matches(bool m, bool b, float sc) const { return valid && muted == m && bottom == b && s == sc; }

    void Reset() {
        if (!valid) return;
        *this = EdgeLayers();
    }

    void Prepare(bool m, bool b, float sc) {
        muted = m;
        bottom = b;
        s = sc;
        W = Px(240, s);
        lh = Px(4, s);
        gap = Px(7, s);
        P = Px(20, s);
        spacing = Px(1.76f, s);
        t = TextMask(muted ? L"MUTED" : L"LIVE", Px(11, s), spacing);
        bodyH = lh + gap + t.h;
        tx = P + (W - t.w + spacing) / 2;
        M = 3 * BlurRadius(4 * s) + 2;  // widest blur here is the word's glow
        auto layer = [&](float sigma, bool boost) {
            Mask l = Placed(t, t.w + 2 * M, t.h + 2 * M, M, M);
            Blur(l, sigma);
            if (boost)
                for (float& v : l.a) v = std::min(1.f, v * 3.f);
            return l;
        };
        halo = layer(2.5f * s, true);
        shade = layer(1 * s, false);
        tglow = layer(4 * s, false);
        cv = Canvas(W + 2 * P, bodyH + 2 * P);
        valid = true;
    }

    // anim: 0..1, as in BuildEdge. voice: 0..1 live voice level; the bloom is up to kVoiceGain brighter and
    // kVoiceSpread wider at 1, the line and the word don't change. Renders into `out`.
    void Render(float anim, Surface& out, float voice = 0) {
        const uint32_t c = muted ? kRed : kGreen;
        const float cr = ((c >> 16) & 0xFF) / 255.f, cg = ((c >> 8) & 0xFF) / 255.f, cb = (c & 0xFF) / 255.f;
        const float ms = anim * kEdgeAnimMs;
        const float draw = EaseOut(ms / 480), settle = EaseOut(ms / kEdgeAnimMs), word = EaseOut((ms - 120) / 340);
        const int cw = cv.w, ch = cv.h;
        const float lineY = (float)(bottom ? P + bodyH - lh : P);
        const int textY = (bottom ? P : P + lh + gap) - (int)std::lround(3 * s * (1 - word));
        std::fill(cv.px.begin(), cv.px.end(), 0.f);

        // The line, rasterised only in its band of rows (same maths as BuildEdge's mask).
        const int y0 = std::max(0, (int)lineY - 1), y1 = std::min(ch, (int)lineY + lh + 1);
        const float cx = P + W / 2.f, dash = 12 * s, period = 18 * s;
        const float feather = 24 * s, reach = (W / 2.f + feather) * (0.12f + 0.88f * draw);
        band.assign((size_t)(y1 - y0) * cw, 0.f);
        gx.assign(cw, 0.f);
        hy.assign(ch, 0.f);
        float hsum = 0;
        for (int y = y0; y < y1; y++) {
            hy[y] = Coverage(std::fabs(y + 0.5f - (lineY + lh / 2.f)) - lh / 2.f);
            hsum += hy[y];
        }
        for (int x = 0; x < cw; x++) {
            const float px = x + 0.5f;
            const float u = (px - P) / W;
            float f = Clamp01(u < 0.22f ? u / 0.22f : u > 0.78f ? (1 - u) / 0.22f : 1.f);
            f *= Clamp01((reach - std::fabs(px - cx)) / feather);
            if (f <= 0) continue;
            const float dc = cx + std::round((px - cx) / period) * period;
            float col = 0;
            for (int y = y0; y < y1; y++) {
                const float py = y + 0.5f;
                const float v = (muted ? Coverage(SdRoundRect(px, py, dc - dash / 2, lineY, dash, (float)lh, lh / 2.f))
                                       : Coverage(SdRoundRect(px, py, (float)P, lineY, (float)W, (float)lh, lh / 2.f))) * f;
                band[(size_t)(y - y0) * cw + x] = v;
                col += v;
            }
            gx[x] = hsum > 0 ? col / hsum : 0.f;  // column mass, spread over the bar's vertical profile
        }

        // Glow: blurred profiles, outer product. The canvas is empty, so the first layer is a plain store.
        {
            const int r = BlurRadius((12 - 5 * settle) * s * (1 + kVoiceSpread * voice));
            tmp.resize(std::max(cw, ch));
            if (r >= 1)
                for (int k = 0; k < 3; k++) {
                    BoxPass(gx.data(), cw, 1, r, tmp.data());
                    BoxPass(hy.data(), ch, 1, r, tmp.data());
                }
            const float ga = (1 - 0.3f * settle) * (1 + kVoiceGain * voice);
            for (int y = 0; y < ch; y++) {
                const float hv = hy[y] * ga;
                if (hv <= 0) continue;
                float* p = &cv.px[(size_t)y * cw * 4];
                for (int x = 0; x < cw; x++, p += 4) {
                    const float a = gx[x] * hv;
                    if (a <= 0) continue;
                    p[0] = cr * a;
                    p[1] = cg * a;
                    p[2] = cb * a;
                    p[3] = a;
                }
            }
        }
        // The line itself, over its glow.
        const float la = 0.3f + 0.7f * draw;
        for (int y = y0; y < y1; y++)
            for (int x = 0; x < cw; x++) cv.Blend(x, y, cr, cg, cb, band[(size_t)(y - y0) * cw + x] * la);

        if (word > 0) {
            cv.Fill(halo, tx - M, textY - M, 0x000000, 0.55f * word);
            cv.Fill(shade, tx - M, textY + Px(1, s) - M, 0x000000, 0.7f * word);
            cv.Fill(tglow, tx - M, textY - M, c, 0.7f * word);
            cv.Fill(t, tx, textY, 0xFFFFFF, word);
        }
        if (ToSurface(cv, out)) out.body = {P, P, P + W, P + bodyH};
    }
};

// ---------------------------------------------------------------------------
// Overlay window: layered, click-through, never activated, hidden from capture
// ---------------------------------------------------------------------------

enum : UINT_PTR { TIMER_OVL_HOLD = 1, TIMER_OVL_FADE = 2, TIMER_OVL_TOPMOST = 3, TIMER_CAPTURE = 4, TIMER_OVL_ANIM = 5, TIMER_VOICE = 6, TIMER_UPDATE = 7, TIMER_UPDINSTALL = 8, TIMER_UPDCLEAN = 9 };

// Last known mic state. While no microphone is present g_noMic is set and g_muted
// keeps its old value, so a mic that comes back is put back the way it was.
static bool g_muted, g_noMic;
static bool g_capturing;  // waiting for a new hotkey

static HWND g_overlay;
static bool g_overlayVisible;
static int g_overlayAlpha;
static bool g_overlayMuted, g_overlayNone;
static int g_fadeFrom, g_fadeTo;  // alpha animation, driven by TIMER_OVL_FADE
static ULONGLONG g_fadeStart;
static UINT g_fadeMs;
static std::wstring g_overlayLabel;  // non-empty: a text prompt, always drawn as a Capsule
static float g_edgeAnim = 1.f;       // Edge's change animation, 0..1, driven by TIMER_OVL_ANIM
static ULONGLONG g_edgeAnimStart;
static const UINT kEdgeFrameMs = 30;  // ~30 frames a second is plenty for a 600 ms flourish

// What the cached resting badge was built for. Everything that changes the pixels is in here;
// where the badge sits on the monitor is recomputed on every paint and is not.
struct RestKey {
    DWORD style = 0, pos = 0;
    bool muted = false, none = false;
    UINT dpi = 0;
    std::wstring label;
    bool operator==(const RestKey& o) const {
        return style == o.style && pos == o.pos && muted == o.muted && none == o.none && dpi == o.dpi && label == o.label;
    }
};

static Surface g_rest;       // the finished resting badge
static RestKey g_restKey;
static bool g_restValid;
static Surface g_animSurf;   // scratch for Edge's animation frames; freed when it ends
static EdgeLayers g_edgeLayers;

// Live voice: while an app is listening (g_voiceListening, from the session events), one timer polls the
// mic's peak, g_voiceSmooth follows it, and g_voiceStep is that quantised: what Edge's glow shows.
static const UINT kVoiceFrameMs = 33;  // ~30 polls a second
static const int kVoiceSteps = 24;
static bool g_voiceListening, g_voiceOn;  // on: the timer runs
static float g_voiceSmooth;
static int g_voiceStep;
static LONGLONG g_voiceQpc;
static double g_lastPaintMs;
static bool g_voicePainting;  // --debug: voice frames are counted, not logged one by one

static void FreeRenderCaches() {
    g_rest.Free();
    g_restValid = false;
    g_animSurf.Free();
    g_edgeLayers.Reset();
}

static void PaintOverlay() {
    LARGE_INTEGER q0, q1, q2;
    QueryPerformanceCounter(&q0);
    HMONITOR mon = MonitorFromWindow(GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    UINT dpiX = 96, dpiY = 96;
    GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
    const float s = dpiX / 96.0f;

    const DWORD style = g_overlayLabel.empty() ? g_cfg.overlayStyle : STYLE_CAPSULE;
    const DWORD pos = EffectivePos(style, g_cfg.overlayPos);
    const bool muted = g_overlayMuted;

    // Edge's change animation draws cheap frames into a scratch surface; everything else is the
    // resting badge, built once per distinct state and then just re-placed.
    // Level 0 of the live voice is the resting badge itself; only a lit glow is drawn per frame.
    Surface* src;
    bool built = false;
    const bool plainEdge = style == STYLE_EDGE && g_overlayLabel.empty();
    const float voice = plainEdge && !muted ? (float)g_voiceStep / kVoiceSteps : 0.f;
    if (plainEdge && (g_edgeAnim < 1.f || voice > 0)) {
        const bool bottom = pos >= POS_BL;
        if (!g_edgeLayers.Matches(muted, bottom, s)) g_edgeLayers.Prepare(muted, bottom, s);
        g_edgeLayers.Render(g_edgeAnim, g_animSurf, voice);
        src = &g_animSurf;
        built = true;
    } else {
        if (!g_voiceOn) {  // while the voice meter runs the frame buffers stay, the next syllable needs them
            g_animSurf.Free();
            g_edgeLayers.Reset();
        }
        RestKey key;
        key.style = style;
        key.pos = pos;
        key.muted = muted;
        key.none = g_overlayNone;
        key.dpi = dpiX;
        key.label = g_overlayLabel;
        if (!g_restValid || !(key == g_restKey)) {
            Badge b = BuildBadge(style, muted, g_overlayNone, g_overlayLabel, pos, s);
            g_restValid = ToSurface(b.cv, g_rest);
            if (!g_restValid) return;
            g_rest.body = b.body;
            g_restKey = key;
            built = true;
        }
        src = &g_rest;
    }
    QueryPerformanceCounter(&q1);

    // Place the visible shape; Edge and Glow sit flush against the screen edge.
    const int bw = src->body.right - src->body.left, bh = src->body.bottom - src->body.top;
    const int margin = (style == STYLE_EDGE || style == STYLE_GLOW) ? 0 : Px(16, s);
    const RECT& rc = mi.rcWork;
    int sx = (pos == POS_TL || pos == POS_BL) ? rc.left + margin
           : (pos == POS_TC || pos == POS_BC) ? (rc.left + rc.right - bw) / 2
                                              : rc.right - margin - bw;
    int sy = pos <= POS_TR ? rc.top + margin : rc.bottom - margin - bh;
    RECT win = {sx - src->body.left, sy - src->body.top, sx - src->body.left + src->w, sy - src->body.top + src->h};
    RECT vis;  // keep glow from spilling onto a neighbouring monitor
    if (!IntersectRect(&vis, &win, &mi.rcMonitor)) return;

    HDC screen = GetDC(nullptr);
    POINT dst = {vis.left, vis.top};
    SIZE size = {vis.right - vis.left, vis.bottom - vis.top};
    POINT from = {vis.left - win.left, vis.top - win.top};
    BLENDFUNCTION blend = {AC_SRC_OVER, 0, (BYTE)g_overlayAlpha, AC_SRC_ALPHA};
    UpdateLayeredWindow(g_overlay, screen, &dst, &size, src->dc, &from, 0, &blend, ULW_ALPHA);
    ReleaseDC(nullptr, screen);
    QueryPerformanceCounter(&q2);
    g_lastPaintMs = QpcMs(q0.QuadPart, q2.QuadPart);
    if (g_log && !g_voicePainting)
        Log(L"paint style=%lu muted=%d s=%.2f anim=%.2f %s build=%.3f total=%.3f ms", style, muted, s, g_edgeAnim,
            built ? L"built" : L"cached", QpcMs(q0.QuadPart, q1.QuadPart), QpcMs(q0.QuadPart, q2.QuadPart));
}

// Honours "Animation effects" in Windows settings.
static bool AnimationsEnabled() {
    BOOL on = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0);
    return on != FALSE;
}

// The live-voice glow runs only while every one of these holds; otherwise there is no timer and no polling.
static bool VoiceWanted() {
    return g_voiceListening && g_overlayVisible && g_overlayLabel.empty() && !g_overlayMuted && !g_muted && !g_noMic &&
           !g_capturing && VoiceFeatureOn() && AnimationsEnabled();
}

// Stops metering and puts the level back to rest. Doesn't repaint.
static void VoiceHalt() {
    if (g_voiceOn) KillTimer(g_hwnd, TIMER_VOICE);
    g_voiceOn = false;
    g_voiceSmooth = 0;
    g_voiceStep = 0;
}

// Starts or stops the voice timer to match VoiceWanted. Call whenever one of its inputs may have changed.
static void UpdateVoice() {
    if (VoiceWanted()) {
        if (g_voiceOn) return;
        g_voiceOn = true;
        g_voiceQpc = 0;
        SetTimer(g_hwnd, TIMER_VOICE, kVoiceFrameMs, nullptr);
        Log(L"voice: metering on");
        return;
    }
    const bool wasOn = g_voiceOn, lit = g_voiceStep > 0;
    VoiceHalt();
    if (!wasOn) return;
    Log(L"voice: metering off");
    if (lit && g_overlayVisible) PaintOverlay();  // glow back to rest (this also frees the frame buffers)
    else if (g_edgeAnim >= 1.f) {
        g_animSurf.Free();
        g_edgeLayers.Reset();
    }
}

// One poll: peak -> dB with a noise floor -> 0..1, then fast attack and slow release, then quantised so a
// repaint only happens when the glow visibly changes.
static void VoiceTick() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const float dt = g_voiceQpc ? (float)QpcMs(g_voiceQpc, now.QuadPart) : (float)kVoiceFrameMs;
    g_voiceQpc = now.QuadPart;
    const float peak = VoicePeak();
    float level = 0;
    if (peak > 0) {
        level = Clamp01((20 * std::log10(peak) + 50.f) / 38.f);  // -50 dBFS and below: nothing; -12 and up: full
        level = level * level * (3 - 2 * level);                 // the low end eases in, so hiss doesn't flicker
    }
    g_voiceSmooth += (level - g_voiceSmooth) * (1 - std::exp(-dt / (level > g_voiceSmooth ? 40.f : 300.f)));
    const float want = g_voiceSmooth * kVoiceSteps;
    int step = g_voiceStep;
    if (std::fabs(want - step) > 0.65f) step = (int)std::lround(want);  // hysteresis: no flicker on a step boundary
    bool painted = false;
    if (step != g_voiceStep) {
        g_voiceStep = step;
        if (g_overlayVisible && g_edgeAnim >= 1.f) {  // during the change animation its own timer paints
            g_voicePainting = true;
            PaintOverlay();
            g_voicePainting = false;
            painted = true;
        }
    }
    if (g_log) {
        static int polls, paints, stepMax;
        static double msSum, msMax;
        static float peakMax;
        static LONGLONG since;
        polls++;
        peakMax = std::max(peakMax, peak);
        stepMax = std::max(stepMax, g_voiceStep);
        if (painted) {
            paints++;
            msSum += g_lastPaintMs;
            msMax = std::max(msMax, g_lastPaintMs);
        }
        if (!since) since = now.QuadPart;
        if (QpcMs(since, now.QuadPart) >= 1000) {
            Log(L"voice: %d polls, %d paints (avg %.3f max %.3f ms), peak max %.4f, step max %d", polls, paints,
                paints ? msSum / paints : 0.0, msMax, peakMax, stepMax);
            polls = paints = stepMax = 0;
            msSum = msMax = 0;
            peakMax = 0;
            since = now.QuadPart;
        }
    }
}

static void SetOverlayAlpha(int alpha) {
    BLENDFUNCTION blend = {AC_SRC_OVER, 0, (BYTE)alpha, AC_SRC_ALPHA};
    UpdateLayeredWindow(g_overlay, nullptr, nullptr, nullptr, nullptr, nullptr, 0, &blend, ULW_ALPHA);
}

static const UINT kFadeInMs = 140, kFadeOutMs = 240;

// Animate alpha from its current value; the duration shrinks if we start part way.
static void StartFade(int to, UINT fullMs) {
    g_fadeFrom = g_overlayAlpha;
    g_fadeTo = to;
    g_fadeStart = GetTickCount64();
    g_fadeMs = std::max(1u, (UINT)(fullMs * std::abs(to - g_overlayAlpha) / 255));
    SetTimer(g_hwnd, TIMER_OVL_FADE, 10, nullptr);
}

// Borderless games can sit above other topmost windows, and take that spot when they get focus.
// So the badge re-asserts itself once, shortly after the foreground window changes, and polls
// nothing. The hook is only installed while a badge is on screen.
static HWINEVENTHOOK g_fgHook;
static const UINT kTopmostDelayMs = 250;

static void CALLBACK ForegroundChanged(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD) {
    if (g_overlayVisible) SetTimer(g_hwnd, TIMER_OVL_TOPMOST, kTopmostDelayMs, nullptr);  // restarts a pending one
}

static void HideOverlay() {
    KillTimer(g_hwnd, TIMER_OVL_HOLD);
    KillTimer(g_hwnd, TIMER_OVL_FADE);
    KillTimer(g_hwnd, TIMER_OVL_TOPMOST);
    KillTimer(g_hwnd, TIMER_OVL_ANIM);
    VoiceHalt();
    if (g_fgHook) {
        UnhookWinEvent(g_fgHook);
        g_fgHook = nullptr;
    }
    ShowWindow(g_overlay, SW_HIDE);
    g_overlayVisible = false;
    g_overlayAlpha = 0;
    g_edgeAnim = 1.f;
    FreeRenderCaches();
}

// Fade in eases out (fast start, soft landing); fade out eases in and out.
static void StepFade() {
    float t = Clamp01((float)(GetTickCount64() - g_fadeStart) / g_fadeMs);
    float e = g_fadeTo > g_fadeFrom ? 1 - (1 - t) * (1 - t) * (1 - t)
                                    : t < 0.5f ? 4 * t * t * t : 1 - std::pow(-2 * t + 2, 3.f) / 2;
    g_overlayAlpha = (int)(g_fadeFrom + (g_fadeTo - g_fadeFrom) * e + 0.5f);
    if (t >= 1) {
        KillTimer(g_hwnd, TIMER_OVL_FADE);
        if (g_fadeTo == 0) { HideOverlay(); return; }
    }
    SetOverlayAlpha(g_overlayAlpha);
}

static void ShowOverlay(bool muted, const std::wstring& label = L"") {
    KillTimer(g_hwnd, TIMER_OVL_HOLD);
    KillTimer(g_hwnd, TIMER_OVL_FADE);
    // Edge plays its draw-out whenever what it shows changes; a repaint of the same state doesn't.
    const bool changed = !g_overlayVisible || muted != g_overlayMuted || g_noMic != g_overlayNone || !g_overlayLabel.empty();
    if (label.empty() && g_cfg.overlayStyle == STYLE_EDGE && changed && AnimationsEnabled()) {
        g_edgeAnim = 0.f;
        g_edgeAnimStart = GetTickCount64();
        SetTimer(g_hwnd, TIMER_OVL_ANIM, kEdgeFrameMs, nullptr);
    } else if (!label.empty()) {
        KillTimer(g_hwnd, TIMER_OVL_ANIM);
        g_edgeAnim = 1.f;
    }
    g_overlayMuted = muted;
    g_overlayNone = g_noMic;
    g_overlayLabel = label;
    if (muted || !label.empty()) VoiceHalt();  // the glow is at rest the moment this paints
    if (!g_overlayVisible) g_overlayAlpha = 0;  // appear from nothing; a mid-fade badge picks up where it is
    PaintOverlay();
    SetWindowPos(g_overlay, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | (kDev ? 0 : SWP_SHOWWINDOW));
    g_overlayVisible = true;
    UpdateVoice();
    if (g_overlayAlpha < 255) StartFade(255, kFadeInMs);
    if (!g_fgHook)
        g_fgHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, ForegroundChanged, 0, 0,
                                   WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
}

static void FlashOverlay(bool muted, UINT holdMs, const std::wstring& label = L"") {
    ShowOverlay(muted, label);
    SetTimer(g_hwnd, TIMER_OVL_HOLD, holdMs, nullptr);
}

// Whether the current settings keep a badge on screen once any flash is over.
static bool WantsPersistentBadge() {
    if (g_noMic) return false;
    return g_cfg.overlay == OVL_ALWAYS || (g_cfg.overlay == OVL_MUTED && g_muted) ||
           (g_cfg.overlay == OVL_LIVE && !g_muted);
}

// changed: the mic state just changed (or the hotkey was pressed with no mic),
// so transient badges should flash.
static void UpdateOverlay(bool changed) {
    if (g_capturing) return;  // keep the "press new hotkey" prompt up
    if (g_noMic) {
        // Never claim LIVE or MUTED for a mic that isn't there.
        if (changed && g_cfg.overlay != OVL_OFF) FlashOverlay(false, 1500, L"No microphone");
        else if (!changed) HideOverlay();
        return;
    }
    switch (g_cfg.overlay) {
        case OVL_ALWAYS: ShowOverlay(g_muted); return;
        case OVL_MUTED:
        case OVL_LIVE:
            // Steady badge in the chosen state; a short flash when entering the other one.
            if (WantsPersistentBadge()) ShowOverlay(g_muted);
            else if (changed) FlashOverlay(g_muted, 1000);
            else HideOverlay();
            return;
        case OVL_FLASH:
            // Nothing stays on screen, so a fullscreen game is never left composited.
            if (changed) FlashOverlay(g_muted, 1500);
            return;
        default: HideOverlay(); return;
    }
}

// ---------------------------------------------------------------------------
// App state
// ---------------------------------------------------------------------------

enum : UINT { ID_TOGGLE = 1, ID_SETTINGS, ID_UPDATE, ID_EXIT };

static HICON g_iconLive, g_iconMuted, g_iconNone;
static NOTIFYICONDATAW g_nid;
static UINT g_msgTaskbarCreated;
static bool g_pressed;     // bound button currently held

// ---------------------------------------------------------------------------
// Raw input runs on its own thread. A gaming mouse reports 1-8 kHz and every report wakes a sink
// listener, which on the UI thread meant thousands of wakeups a second to learn that nothing was
// pressed. This thread drains the queue in batches (GetRawInputBuffer), naps between batches so
// a fast mouse costs at most ~250 wakeups a second, and posts only button and key events on.
// ---------------------------------------------------------------------------

#define WM_APP_INPUT (WM_APP + 5)  // wp = IN_MOUSE: lp = usButtonFlags; IN_KEY: lp = VKey | MakeCode << 16 | Flags << 32
enum : WPARAM { IN_MOUSE = 1, IN_KEY = 2 };

static HANDLE g_inThread, g_inCmd, g_inDone, g_inStop;  // cmd: re-register; done: that finished; stop: exit
static bool g_inWantMouse, g_inWantKbd;                 // what the UI thread wants registered
static HWND g_inWnd;
static bool g_regMouse, g_regKbd;                       // what is registered (input thread only)
static LONGLONG g_inputQpc;                             // when the latest button/key event was seen (--debug latency)

static void InputApply() {
    auto apply = [](USHORT usage, bool want, bool& have) {
        if (want == have) return;
        RAWINPUTDEVICE r = {0x01, usage, want ? (DWORD)RIDEV_INPUTSINK : (DWORD)RIDEV_REMOVE, want ? g_inWnd : nullptr};
        BOOL ok = RegisterRawInputDevices(&r, 1, sizeof(r));
        Log(L"RegisterRawInputDevices usage=0x%02X %s -> %s (err %lu)", usage, want ? L"add" : L"remove",
            ok ? L"ok" : L"FAILED", ok ? 0 : GetLastError());
        if (ok) have = want;
    };
    apply(0x02, g_inWantMouse, g_regMouse);
    apply(0x06, g_inWantKbd, g_regKbd);
}

// Passes a button or key event on to the UI thread. Returns whether it did.
static bool ForwardRaw(const RAWINPUT& ri) {
    LPARAM lp;
    WPARAM kind;
    if (ri.header.dwType == RIM_TYPEMOUSE) {
        lp = ri.data.mouse.usButtonFlags & 0x03FF;  // button transitions, not the wheel
        if (!lp) return false;                      // plain movement, the overwhelmingly common case
        kind = IN_MOUSE;
    } else if (ri.header.dwType == RIM_TYPEKEYBOARD) {
        const RAWKEYBOARD& k = ri.data.keyboard;
        if (k.VKey == 0xFF || k.VKey == 0) return false;  // fake keys from escape sequences
        lp = (LPARAM)k.VKey | ((LPARAM)k.MakeCode << 16) | ((LPARAM)k.Flags << 32);
        kind = IN_KEY;
    } else {
        return false;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    g_inputQpc = now.QuadPart;
    PostMessageW(g_hwnd, WM_APP_INPUT, kind, lp);
    return true;
}

// Reads everything queued. Returns whether any of it was a button or key event.
static bool DrainRawInput() {
    alignas(8) static BYTE buf[8192];
    bool hot = false;
    for (int round = 0; round < 64; round++) {
        UINT size = sizeof(buf);
        const UINT n = GetRawInputBuffer((PRAWINPUT)buf, &size, sizeof(RAWINPUTHEADER));
        if (n == 0 || n == (UINT)-1) break;
        const RAWINPUT* ri = (const RAWINPUT*)buf;
        for (UINT i = 0; i < n; i++) {
            hot |= ForwardRaw(*ri);
            ri = (const RAWINPUT*)(((ULONG_PTR)ri + ri->header.dwSize + 7) & ~(ULONG_PTR)7);  // NEXTRAWINPUTBLOCK
        }
    }
    // Any WM_INPUT left over still needs reading, and the DefWindowProc cleanup if it came in as foreground input.
    MSG m;
    while (PeekMessageW(&m, nullptr, WM_INPUT, WM_INPUT, PM_REMOVE)) {
        RAWINPUT ri;
        UINT size = sizeof(ri);
        if (GetRawInputData((HRAWINPUT)m.lParam, RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) != (UINT)-1)
            hot |= ForwardRaw(ri);
        if (GET_RAWINPUT_CODE_WPARAM(m.wParam) == RIM_INPUT) DefWindowProcW(m.hwnd, m.message, m.wParam, m.lParam);
    }
    return hot;
}

static DWORD WINAPI InputThread(LPVOID) {
    // A message-only window is enough for sink input.
    g_inWnd = CreateWindowExW(0, kInputClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    SetEvent(g_inDone);  // ready (g_inWnd is null if that failed)
    if (!g_inWnd) return 1;
    const HANDLE waits[2] = {g_inStop, g_inCmd};
    // A plain 4 ms wait rounds up to the system timer tick (15.6 ms by default); a high-resolution
    // timer keeps the nap near 4 ms without raising the global timer rate. Older Windows 10 builds
    // lack it and get an ordinary waitable timer.
    HANDLE napTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!napTimer) napTimer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    const HANDLE napWaits[2] = {g_inStop, napTimer};
    // --debug: how long the nap really lasts, averaged over a batch of naps instead of one line each.
    LONGLONG napSum = 0, napMax = 0;
    int napCount = 0;
    for (;;) {
        const DWORD r = MsgWaitForMultipleObjectsEx(2, waits, INFINITE, QS_RAWINPUT, MWMO_INPUTAVAILABLE);
        if (r == WAIT_OBJECT_0 || r == WAIT_FAILED) break;
        if (r == WAIT_OBJECT_0 + 1) {
            InputApply();
            SetEvent(g_inDone);
        }
        // Let more movement pile up before the next wakeup; a button or key event skips the nap,
        // so a release right behind a press isn't held back.
        if (DrainRawInput()) continue;
        LARGE_INTEGER t0, t1;
        QueryPerformanceCounter(&t0);
        bool stop;
        LARGE_INTEGER due;
        due.QuadPart = -4 * 10000LL;  // relative, 100 ns units
        if (napTimer && SetWaitableTimer(napTimer, &due, 0, nullptr, nullptr, FALSE))
            stop = WaitForMultipleObjects(2, napWaits, FALSE, INFINITE) == WAIT_OBJECT_0;
        else
            stop = WaitForSingleObject(g_inStop, 4) == WAIT_OBJECT_0;
        if (stop) break;
        QueryPerformanceCounter(&t1);
        if (g_log) {
            napSum += t1.QuadPart - t0.QuadPart;
            if (t1.QuadPart - t0.QuadPart > napMax) napMax = t1.QuadPart - t0.QuadPart;
            if (++napCount == 200) {
                Log(L"input nap (asked 4 ms): avg %.2f ms, max %.2f ms over %d naps", QpcMs(0, napSum) / napCount,
                    QpcMs(0, napMax), napCount);
                napSum = napMax = 0;
                napCount = 0;
            }
        }
    }
    if (napTimer) CloseHandle(napTimer);
    DestroyWindow(g_inWnd);
    return 0;
}

static bool StartInput(HINSTANCE inst) {
    WNDCLASSEXW ic = {sizeof(ic)};
    ic.lpfnWndProc = DefWindowProcW;
    ic.hInstance = inst;
    ic.lpszClassName = kInputClass;
    RegisterClassExW(&ic);
    g_inCmd = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_inDone = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_inStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_inThread = CreateThread(nullptr, 0, InputThread, nullptr, 0, nullptr);
    if (!g_inThread) return false;
    WaitForSingleObject(g_inDone, 5000);
    return g_inWnd != nullptr;
}

static void StopInput() {
    if (!g_inThread) return;
    SetEvent(g_inStop);
    WaitForSingleObject(g_inThread, 3000);
    CloseHandle(g_inThread);
    g_inThread = nullptr;
}

// Registration happens on the input thread, which owns the window the events are addressed to.
static void RegisterRaw(bool mouse, bool kbd) {
    g_inWantMouse = mouse;
    g_inWantKbd = kbd;
    if (!g_inThread) return;
    SetEvent(g_inCmd);
    WaitForSingleObject(g_inDone, 3000);
}

static void RegisterForBinding() {
    if (g_capturing) RegisterRaw(true, true);
    else if (g_log) RegisterRaw(true, g_cfg.bindKind == BIND_KEY);  // debug: see every mouse button
    else RegisterRaw(g_cfg.bindKind == BIND_MOUSE, g_cfg.bindKind == BIND_KEY);
}

static void UpdateTray(DWORD msg = NIM_MODIFY) {
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    g_nid.hIcon = g_noMic ? g_iconNone : g_muted ? g_iconMuted : g_iconLive;
    static const wchar_t* modeNames[] = {L"toggle", L"push-to-talk", L"push-to-mute"};
    std::wstring tip = std::wstring(g_noMic ? L"No microphone" : g_muted ? L"Mic MUTED" : L"Mic LIVE") + L"\n" +
                       BindName() + L" → " + modeNames[g_cfg.mode];
    lstrcpynW(g_nid.szTip, tip.c_str(), ARRAYSIZE(g_nid.szTip));
    Shell_NotifyIconW(msg, &g_nid);
}

static void AddTray() {
    g_nid = {};
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uCallbackMessage = WM_APP_TRAY;
    UpdateTray(NIM_ADD);
    g_nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
}

static void Notify(const wchar_t* title, const std::wstring& text) {
    NOTIFYICONDATAW n = g_nid;
    n.uFlags = NIF_INFO;
    n.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
    lstrcpynW(n.szInfoTitle, title, ARRAYSIZE(n.szInfoTitle));
    lstrcpynW(n.szInfo, text.c_str(), ARRAYSIZE(n.szInfo));
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

// ---------------------------------------------------------------------------
// Update check: once ~60 s after launch, then at most once a day, one short-lived thread asks
// GitHub for the latest release tag (a single HTTPS GET to api.github.com). A newer version only
// adds a notice (one balloon per version, a tray item, a line in settings) that opens the release
// page in the browser. With "Install updates automatically" on (the default) the same thread also
// downloads that release's Hush.exe, checks its SHA-256 against the digest GitHub publishes and its
// version, and a timer that exists only while an update is pending swaps it in when it is safe
// (see UpdateSafeNow). With the check off there is no thread and no timer.
// ---------------------------------------------------------------------------

struct UpdateResult {  // the latest release as GitHub reports it
    std::wstring tag, url;
    std::string digest;   // hex of the Hush.exe asset's sha256, "" if GitHub gave none
    ULONGLONG size = 0;   // that asset's size
    bool staged = false;  // downloaded and verified as stagedPath
    std::wstring stagedPath;
};
static std::wstring g_updTag, g_updUrl;          // set only while a newer release is known
static std::wstring g_updStaged;                 // a verified "<exe>.new" waits for a safe moment
static std::string g_updDigest;                  // its sha256, checked again right before the swap
static std::atomic<bool> g_updHaveStaged;        // same, readable from the worker
static bool g_updRunning;
static const wchar_t* const kRepoPage = L"https://github.com/shanuflash/hush/";
static const DWORD kUpdateFirstMs = 60 * 1000, kUpdateRetryMs = 6 * 3600 * 1000;
static const DWORD kUpdateDaySecs = 24 * 3600;

// "1.2.3", "v1.2.3" or "1.2.3-dev" -> {1,2,3}. Anything after the third number is ignored.
static bool ParseVersion(const wchar_t* s, int v[3]) {
    if (*s == L'v' || *s == L'V') s++;
    for (int i = 0; i < 3; i++) {
        if (*s < L'0' || *s > L'9') return false;
        long n = 0;
        while (*s >= L'0' && *s <= L'9') {
            if ((n = n * 10 + (*s++ - L'0')) > 100000) return false;
        }
        v[i] = (int)n;
        if (i < 2) {
            if (*s != L'.') return false;
            s++;
        }
    }
    return true;
}

// The version this run compares against. The dev build can pretend to be older (HUSH_FAKE_VERSION=1.0.0).
static const wchar_t* RunningVersion() {
    static wchar_t fake[32];
    if (kDev && GetEnvironmentVariableW(L"HUSH_FAKE_VERSION", fake, 32)) return fake;
    return kVersion;
}

static bool IsNewerVersion(const std::wstring& tag) {
    int a[3], b[3];
    if (!ParseVersion(tag.c_str(), a) || !ParseVersion(RunningVersion(), b)) return false;
    return std::lexicographical_compare(b, b + 3, a, a + 3);
}

// The string value of "key" in a JSON document, found with a plain scan: no escapes, no nesting.
// The first match is the release's own field (author and assets come later).
static bool JsonString(const std::string& js, const char* key, std::string& out) {
    const std::string k = std::string("\"") + key + "\"";
    size_t p = js.find(k);
    if (p == std::string::npos) return false;
    p = js.find_first_not_of(" \t\r\n", p + k.size());
    if (p == std::string::npos || js[p] != ':') return false;
    p = js.find_first_not_of(" \t\r\n", p + 1);
    if (p == std::string::npos || js[p] != '"') return false;
    const size_t e = js.find('"', p + 1);
    if (e == std::string::npos) return false;
    out = js.substr(p + 1, e - p - 1);
    return out.find('\\') == std::string::npos;
}

static std::wstring Widen(const std::string& s) {
    std::wstring w;
    for (unsigned char c : s) w += c < 0x80 ? (wchar_t)c : L'?';
    return w;
}

static bool FindAsset(const std::string& js, const char* name, std::string& obj);
static bool JsonNumber(const std::string& js, const char* key, ULONGLONG& out);
static bool ParseDigest(const std::string& d, std::string& hex);

// Runs on the worker thread. Returns the release tag, page and the exe's digest, or false on any failure.
static bool FetchLatestRelease(UpdateResult& out) {
    bool ok = false;
    std::string body;
    HINTERNET ses = WinHttpOpen(L"Hush-update-check", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET con = ses ? WinHttpConnect(ses, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", L"/repos/shanuflash/hush/releases/latest", nullptr, WINHTTP_NO_REFERER,
                                             WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                        : nullptr;
    if (req) {
        WinHttpSetTimeouts(ses, 10000, 10000, 10000, 10000);  // resolve, connect, send, receive: 10 s each
        const ULONGLONG deadline = GetTickCount64() + 20000;
        DWORD status = 0, sz = sizeof(status);
        if (WinHttpSendRequest(req, L"Accept: application/vnd.github+json", (DWORD)-1, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(req, nullptr) &&
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                                WINHTTP_NO_HEADER_INDEX) &&
            status == 200) {
            char buf[4096];
            DWORD got;
            ok = true;
            while (WinHttpReadData(req, buf, sizeof(buf), &got) && got) {
                body.append(buf, got);
                if (body.size() > 256 * 1024 || GetTickCount64() > deadline) { ok = false; break; }
            }
        } else {
            Log(L"update: request failed (error %lu, status %lu)", GetLastError(), status);
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);
    if (!ok) return false;

    std::string tag, url;
    if (!JsonString(body, "tag_name", tag) || tag.empty() || tag.size() > 32) return false;
    for (char c : tag)  // a tag is shown in the UI: keep it to plain characters
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '+')) return false;
    out.tag = Widen(tag);
    // The page is only ever opened if it is on this project's GitHub page; otherwise fall back to the tag's page.
    const std::wstring wurl = JsonString(body, "html_url", url) ? Widen(url) : L"";
    out.url = wurl.compare(0, wcslen(kRepoPage), kRepoPage) == 0 && wurl.find_first_of(L" \"<>") == std::wstring::npos
                  ? wurl
                  : std::wstring(kRepoPage) + L"releases/tag/" + out.tag;
    std::string asset, dg;
    ULONGLONG sz = 0;
    if (FindAsset(body, "Hush.exe", asset) && JsonString(asset, "digest", dg) && ParseDigest(dg, out.digest) &&
        JsonNumber(asset, "size", sz) && sz > 0 && sz <= 16u * 1024 * 1024)
        out.size = sz;
    else
        out.digest.clear();  // no usable digest: notice only
    return true;
}

// The number value of "key" (digits only) in a JSON document.
static bool JsonNumber(const std::string& js, const char* key, ULONGLONG& out) {
    const std::string k = std::string("\"") + key + "\"";
    size_t p = js.find(k);
    if (p == std::string::npos) return false;
    p = js.find_first_not_of(" \t\r\n", p + k.size());
    if (p == std::string::npos || js[p] != ':') return false;
    p = js.find_first_not_of(" \t\r\n", p + 1);
    if (p == std::string::npos || js[p] < '0' || js[p] > '9') return false;
    ULONGLONG n = 0;
    for (; p < js.size() && js[p] >= '0' && js[p] <= '9'; p++) {
        n = n * 10 + (js[p] - '0');
        if (n > (1ULL << 40)) return false;
    }
    out = n;
    return true;
}

// The object in the release's "assets" array whose "name" is exactly `name`.
static bool FindAsset(const std::string& js, const char* name, std::string& obj) {
    size_t p = js.find("\"assets\"");
    if (p == std::string::npos || (p = js.find('[', p)) == std::string::npos) return false;
    int depth = 0;
    size_t start = 0;
    bool str = false;
    for (size_t i = p + 1; i < js.size(); i++) {
        const char c = js[i];
        if (str) {
            if (c == '\\') i++;
            else if (c == '"') str = false;
        } else if (c == '"') {
            str = true;
        } else if (c == '{') {
            if (depth++ == 0) start = i;
        } else if (c == '}') {
            if (--depth == 0) {
                std::string o = js.substr(start, i - start + 1), n;
                if (JsonString(o, "name", n) && n == name) {
                    obj = o;
                    return true;
                }
            }
        } else if (c == ']' && depth == 0) {
            break;
        }
    }
    return false;
}

// "sha256:<64 hex>" -> the 64 hex digits, lower case. Anything else is refused.
static bool ParseDigest(const std::string& d, std::string& hex) {
    if (d.size() != 71 || d.compare(0, 7, "sha256:") != 0) return false;
    hex.clear();
    for (size_t i = 7; i < d.size(); i++) {
        char c = d[i];
        if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        hex += c;
    }
    return true;
}

struct Sha256 {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    bool ok;
    Sha256() {
        ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
             BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0;
    }
    ~Sha256() {
        if (h) BCryptDestroyHash(h);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    }
    bool Update(const void* p, DWORD n) { return ok && BCryptHashData(h, (PUCHAR)p, n, 0) == 0; }
    bool Finish(std::string& hex) {
        BYTE d[32];
        if (!ok || BCryptFinishHash(h, d, sizeof(d), 0) != 0) return false;
        static const char* const dig = "0123456789abcdef";
        hex.clear();
        for (BYTE b : d) {
            hex += dig[b >> 4];
            hex += dig[b & 15];
        }
        return true;
    }
};

static bool DevEnv(const wchar_t* name) {  // dev build only: is this test switch set?
    wchar_t t[8];
    return kDev && GetEnvironmentVariableW(name, t, 8) != 0;
}
static bool UpdSelfTest() { return DevEnv(L"HUSH_UPDATE_SELFTEST"); }
// Installing is on when the user wants it; the dev build only ever does it as a self-test.
static bool AutoInstallAllowed() { return g_cfg.checkUpdates && g_cfg.autoUpdate && (!kDev || UpdSelfTest()); }

static void RemoveFile(const std::wstring& p) {
    SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
    DeleteFileW(p.c_str());
}

static bool HashFile(const std::wstring& path, std::string& hex) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    Sha256 sha;
    std::vector<BYTE> buf(64 * 1024);
    DWORD got;
    bool ok = sha.ok;
    while (ok && ReadFile(f, buf.data(), (DWORD)buf.size(), &got, nullptr) && got) ok = sha.Update(buf.data(), got);
    CloseHandle(f);
    return ok && sha.Finish(hex);
}

static bool FileProductVersion(const std::wstring& path, std::wstring& out) {
    DWORD dummy;
    const DWORD n = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (!n) return false;
    std::vector<BYTE> buf(n);
    void* v = nullptr;
    UINT len = 0;
    if (!GetFileVersionInfoW(path.c_str(), 0, n, buf.data()) ||
        !VerQueryValueW(buf.data(), L"\\StringFileInfo\\040904B0\\ProductVersion", &v, &len) || !len)
        return false;
    out.assign((const wchar_t*)v, wcsnlen((const wchar_t*)v, len));
    return true;
}

// Worker thread. Downloads this release's Hush.exe next to the running exe as "<exe>.new", checking
// the size, the SHA-256 GitHub publishes for the asset and the file's own version. On any failure
// the file is deleted and false returned (the caller then just shows the notice).
static bool DownloadRelease(const UpdateResult& r, std::wstring& outPath) {
    const std::wstring dst = ExePath() + L".new";
    HANDLE f = CreateFileW(dst.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        Log(L"update: can't write %s (error %lu): notice only", dst.c_str(), GetLastError());
        return false;
    }
    const std::wstring path = L"/shanuflash/hush/releases/download/" + r.tag + L"/Hush.exe";
    Log(L"update: downloading https://github.com%s (%llu bytes expected)", path.c_str(), r.size);
    const ULONGLONG deadline = GetTickCount64() + 60000;
    std::string hash;
    bool ok = false;
    HINTERNET ses = WinHttpOpen(L"Hush-updater", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET con = ses ? WinHttpConnect(ses, L"github.com", INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             WINHTTP_FLAG_SECURE)
                        : nullptr;
    if (req) {
        WinHttpSetTimeouts(ses, 10000, 10000, 10000, 10000);
        DWORD pol = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;  // follow redirects, never down to plain HTTP
        WinHttpSetOption(ses, WINHTTP_OPTION_REDIRECT_POLICY, &pol, sizeof(pol));
        DWORD status = 0, sz = sizeof(status);
        if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(req, nullptr) &&
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                                WINHTTP_NO_HEADER_INDEX) &&
            status == 200) {
            DWORD usz = 0;  // the signed redirect target is long: ask for the size first
            WinHttpQueryOption(req, WINHTTP_OPTION_URL, nullptr, &usz);
            std::vector<wchar_t> urlBuf(usz / sizeof(wchar_t) + 2, 0);
            if (usz) WinHttpQueryOption(req, WINHTTP_OPTION_URL, urlBuf.data(), &usz);
            const wchar_t* url = urlBuf.data();
            std::wstring host(url, wcsnlen(url, 80));
            host.resize(host.find(L'?') == std::wstring::npos ? host.size() : host.find(L'?'));
            Log(L"update: final URL starts %s", host.c_str());
            DWORD clen = 0;
            sz = sizeof(clen);
            const bool hasLen = WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                                                    WINHTTP_HEADER_NAME_BY_INDEX, &clen, &sz, WINHTTP_NO_HEADER_INDEX) != 0;
            if (wcsncmp(url, L"https://", 8) != 0) Log(L"update: download ended on a non-HTTPS URL, refused");
            else if (hasLen && clen != r.size) Log(L"update: Content-Length %lu is not the expected %llu, refused", clen, r.size);
            else {
                Sha256 sha;
                std::vector<BYTE> buf(64 * 1024);
                ULONGLONG total = 0;
                DWORD got;
                bool good = sha.ok, first = true;
                while (good && WinHttpReadData(req, buf.data(), (DWORD)buf.size(), &got) && got) {
                    total += got;
                    if (total > r.size || GetTickCount64() > deadline) {
                        good = false;
                        Log(L"update: download too big or too slow, aborted");
                        break;
                    }
                    if (first && DevEnv(L"HUSH_UPDATE_CORRUPT")) buf[0] ^= 1;  // dev: prove a bad download is rejected
                    first = false;
                    DWORD wr;
                    good = sha.Update(buf.data(), got) && WriteFile(f, buf.data(), got, &wr, nullptr) && wr == got;
                }
                if (good && total != r.size) {
                    good = false;
                    Log(L"update: got %llu bytes, expected %llu", total, r.size);
                }
                ok = good && sha.Finish(hash);
            }
        } else {
            Log(L"update: download request failed (error %lu, status %lu)", GetLastError(), status);
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);
    CloseHandle(f);
    if (ok) {
        Log(L"update: sha256 expected=%s actual=%s", Widen(r.digest).c_str(), Widen(hash).c_str());
        ok = hash == r.digest;
        if (!ok) Log(L"update: digest mismatch, discarding the download");
    }
    if (ok) {
        std::wstring ver;
        const std::wstring want = (r.tag[0] == L'v' || r.tag[0] == L'V') ? r.tag.substr(1) : r.tag;
        ok = FileProductVersion(dst, ver) && ver == want && IsNewerVersion(r.tag);
        Log(L"update: file version \"%s\" vs release %s (running %s): %s", ver.c_str(), r.tag.c_str(), RunningVersion(),
            ok ? L"passed" : L"FAILED");
    }
    if (!ok) {
        RemoveFile(dst);
        return false;
    }
    outPath = dst;
    return true;
}


static DWORD WINAPI UpdateCheckThread(LPVOID) {
    UpdateResult* r = new UpdateResult;
    const bool ok = FetchLatestRelease(*r);
    if (ok && !r->digest.empty() && AutoInstallAllowed() && !g_updHaveStaged && IsNewerVersion(r->tag))
        r->staged = DownloadRelease(*r, r->stagedPath);
    if (!ok) {
        delete r;
        r = nullptr;
    }
    if (!g_hwnd || !PostMessageW(g_hwnd, WM_APP_UPDATE, ok, (LPARAM)r)) delete r;
    return 0;
}

// Unix seconds, for the "last checked" value. Stored per registry key, so the dev build keeps its own.
static DWORD NowSecs() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return (DWORD)((((ULONGLONG)ft.dwHighDateTime << 32 | ft.dwLowDateTime) / 10000000ULL) - 11644473600ULL);
}

static DWORD RegDword(const wchar_t* name, DWORD def) {
    DWORD v = def, sz = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, kRegKey, name, RRF_RT_REG_DWORD, nullptr, &v, &sz);
    return v;
}

static std::wstring NotifiedTag() {
    wchar_t buf[64] = {};
    DWORD sz = sizeof(buf) - sizeof(wchar_t);
    RegGetValueW(HKEY_CURRENT_USER, kRegKey, L"UpdateNotified", RRF_RT_REG_SZ, nullptr, buf, &sz);
    return buf;
}

static bool g_updatedLaunch;  // started by the updater with --updated <pid>

// Forget a downloaded update (the setting was switched off): no timer, no file.
static void DropStagedUpdate() {
    KillTimer(g_hwnd, TIMER_UPDINSTALL);
    if (!g_updStaged.empty()) RemoveFile(g_updStaged);
    g_updStaged.clear();
    g_updHaveStaged = false;
}

static void ScheduleUpdateCheck(DWORD delayMs) {
    if (!g_cfg.checkUpdates || !g_hwnd) {
        KillTimer(g_hwnd, TIMER_UPDATE);
        return;
    }
    SetTimer(g_hwnd, TIMER_UPDATE, delayMs, nullptr);
}

// At launch and when the setting is switched on: first check ~60 s from now, or later if one succeeded
// less than a day ago. (Dev only: HUSH_FAKE_VERSION or HUSH_UPDATE_NOW=1 checks after 2 s.)
static void ScheduleFirstUpdateCheck() {
    wchar_t tmp[8];
    if (kDev && !g_updatedLaunch && (GetEnvironmentVariableW(L"HUSH_FAKE_VERSION", tmp, 8) || GetEnvironmentVariableW(L"HUSH_UPDATE_NOW", tmp, 8))) {
        ScheduleUpdateCheck(2000);
        return;
    }
    const DWORD last = RegDword(L"UpdateLastCheck", 0), now = NowSecs();
    DWORD delay = kUpdateFirstMs;
    if (last && now >= last && now - last < kUpdateDaySecs) delay = std::max(delay, (kUpdateDaySecs - (now - last)) * 1000);
    ScheduleUpdateCheck(delay);
}

static void OnUpdateTimer() {
    KillTimer(g_hwnd, TIMER_UPDATE);
    if (!g_cfg.checkUpdates || g_updRunning) return;
    HANDLE t = CreateThread(nullptr, 0, UpdateCheckThread, nullptr, 0, nullptr);
    if (!t) {
        ScheduleUpdateCheck(kUpdateRetryMs);
        return;
    }
    g_updRunning = true;
    CloseHandle(t);
}

static void OnUpdateResult(WPARAM ok, UpdateResult* r) {
    std::unique_ptr<UpdateResult> res(r);
    g_updRunning = false;
    if (res && res->staged && (!AutoInstallAllowed() || g_updHaveStaged)) RemoveFile(res->stagedPath);  // switched off meanwhile
    if (!g_cfg.checkUpdates) return;  // switched off while the request was out
    if (!ok || !res) {
        Log(L"update: check failed, trying again later");
        ScheduleUpdateCheck(kUpdateRetryMs);
        return;
    }
    const DWORD now = NowSecs();
    RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, L"UpdateLastCheck", REG_DWORD, &now, sizeof(now));
    if (IsNewerVersion(res->tag)) {
        g_updTag = res->tag;
        g_updUrl = res->url;
        Log(L"update: %s is available (running %s)", g_updTag.c_str(), RunningVersion());
        if (res->staged && AutoInstallAllowed() && !g_updHaveStaged) {
            g_updStaged = res->stagedPath;
            g_updDigest = res->digest;
            g_updHaveStaged = true;
            Log(L"update: %s is downloaded and verified; installing at the next quiet moment", g_updTag.c_str());
            SetTimer(g_hwnd, TIMER_UPDINSTALL, UpdSelfTest() ? 3000 : 60000, nullptr);  // exists only while an update is pending
        } else if (!g_updHaveStaged && NotifiedTag() != g_updTag) {  // one balloon per version
            Notify(L"Update available", L"Hush " + g_updTag + L" is available. Right-click the tray icon to open the release page.");
            RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, L"UpdateNotified", REG_SZ, g_updTag.c_str(),
                            (DWORD)((g_updTag.size() + 1) * sizeof(wchar_t)));
        }
    } else {
        Log(L"update: up to date (latest %s, running %s)", res->tag.c_str(), RunningVersion());
        g_updTag.clear();
        g_updUrl.clear();
    }
    ScheduleUpdateCheck(kUpdateDaySecs * 1000);
    SettingsSync();
}

static void OpenUpdatePage() {
    if (g_updUrl.empty()) return;
    ShellExecuteW(nullptr, L"open", g_updUrl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

static void SetCheckUpdates(bool on) {
    g_cfg.checkUpdates = on;
    SaveSettings();
    if (on) {
        ScheduleFirstUpdateCheck();
    } else {
        KillTimer(g_hwnd, TIMER_UPDATE);
        g_updTag.clear();  // the notice goes with the setting
        g_updUrl.clear();
        DropStagedUpdate();
    }
}

static void SetAutoUpdate(bool on) {
    g_cfg.autoUpdate = on;
    SaveSettings();
    if (!on) DropStagedUpdate();
    else if (g_cfg.checkUpdates && !g_updTag.empty() && !g_updHaveStaged) ScheduleUpdateCheck(2000);  // fetch the one we only announced
}

// The current mute was applied by Hush, so Hush lifts it again on exit. Cleared
// when the mic is unmuted, or muted by Windows or another app.
static bool g_muteOwned;

// Re-read the endpoints into g_muted / g_noMic. Returns whether muted/live flipped.
static bool ReadState() {
    bool m = g_muted;
    g_noMic = !ReadMuted(m);
    bool flipped = m != g_muted;
    g_muted = m;
    return flipped;
}

// Re-read the real state (it may have been changed by Windows or another app, or
// the mic may have come or gone). Returns whether muted/live flipped.
static bool RefreshState() {
    bool wasNone = g_noMic;
    bool flipped = ReadState();
    if (flipped || wasNone != g_noMic) {
        UpdateTray();
        UpdateOverlay(true);
    }
    return flipped;
}

static void SetMute(bool mute, bool feedback = true) {
    WriteMuted(mute);
    bool wasNone = g_noMic;
    bool flipped = ReadState();
    if (!g_noMic) g_muteOwned = g_muted;
    if (g_log) {
        std::vector<ComPtr<IAudioEndpointVolume>> scratch;
        Log(L"SetMute(%d): %zu endpoint(s), now muted=%d", mute, TargetEndpoints(scratch).size(), g_muted);
    }
    UpdateTray();
    UpdateOverlay(flipped || g_noMic || wasNone);  // with no mic, every press says so
    if (flipped && feedback) PlayFeedback(g_muted);
}

static void ToggleMute() {
    bool m = g_muted;
    ReadMuted(m);  // the cached state can lag an outside change by a message
    SetMute(!m);
}

// Undo a mute Hush applied, so the mic isn't left dead with nothing on screen to say so.
static void ReleaseMute() {
    if (g_muteOwned && g_muted && !g_noMic) WriteMuted(false);
    g_muteOwned = false;
}

// ---------------------------------------------------------------------------
// Installing a staged update. Only while one is pending does a 60 s timer run; it swaps when the
// user is away and nothing is happening that a restart would disturb.
// ---------------------------------------------------------------------------

static bool g_updating;  // the swap is done and this instance is on its way out: leave the mic alone

static bool UpdateSafeNow(const wchar_t*& why) {
    if (!DevEnv(L"HUSH_UPDATE_IGNORE_IDLE")) {
        LASTINPUTINFO li = {sizeof(li)};
        const DWORD need = UpdSelfTest() ? 5000 : 120000;
        if (!GetLastInputInfo(&li) || GetTickCount() - li.dwTime < need) { why = L"user active"; return false; }
    }
    QUERY_USER_NOTIFICATION_STATE qs = QUNS_NOT_PRESENT;
    if (FAILED(SHQueryUserNotificationState(&qs)) || (qs != QUNS_ACCEPTS_NOTIFICATIONS && qs != QUNS_QUIET_TIME)) { why = L"busy, fullscreen or presenting"; return false; }
    if (g_pressed) { why = L"hotkey held"; return false; }
    if (g_settingsHwnd) { why = L"settings open"; return false; }
    if (g_capturing) { why = L"hotkey rebind in progress"; return false; }
    if (g_autoBusy) { why = L"autostart change in flight"; return false; }
    return true;
}

static void InstallUpdate() {
    const std::wstring exe = ExePath(), neu = exe + L".new", old = exe + L".old";
    std::string have;
    // The file sat on disk for a while: check it is still the verified one.
    if (!HashFile(neu, have) || have != g_updDigest) {
        Log(L"update: staged file unreadable or changed since it was verified, giving up until the next check");
        DropStagedUpdate();
        return;
    }
    if (UpdSelfTest()) {  // the dev build must never run a real build: the payload becomes a copy of this very exe
        Log(L"update: selftest: real download verified (sha256 %s); swapping in a copy of the running exe instead", Widen(have).c_str());
        if (!CopyFileW(exe.c_str(), neu.c_str(), FALSE)) {
            Log(L"update: selftest copy failed (%lu)", GetLastError());
            DropStagedUpdate();
            return;
        }
    }
    if (!MoveFileExW(exe.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        Log(L"update: can't rename the running exe (%lu), giving up until the next check", GetLastError());
        DropStagedUpdate();
        return;
    }
    if (!MoveFileExW(neu.c_str(), exe.c_str(), 0)) {
        Log(L"update: can't move the new exe into place (%lu), restoring", GetLastError());
        MoveFileExW(old.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING);
        DropStagedUpdate();
        return;
    }
    // The mic stays exactly as it is: the new instance adopts the state (and the claim to lift a mute Hush made).
    std::wstring cmd = L"\"" + exe + L"\" --updated " + std::to_wstring(GetCurrentProcessId());
    if (g_muteOwned && g_muted && !g_noMic) cmd += L" --muteowned";
    if (g_log) cmd += L" --debug";
    std::wstring dir = exe.substr(0, exe.find_last_of(L'\\'));
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) {
        Log(L"update: can't start the new exe (%lu), restoring", GetLastError());
        MoveFileExW(exe.c_str(), neu.c_str(), MOVEFILE_REPLACE_EXISTING);
        MoveFileExW(old.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING);
        DropStagedUpdate();
        return;
    }
    Log(L"update: swapped; started pid %lu with \"%s\"; this pid %lu exits without touching the mic (muted=%d owned=%d)", pi.dwProcessId,
        cmd.c_str(), GetCurrentProcessId(), g_muted, g_muteOwned);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    g_updStaged.clear();
    g_updating = true;
    DestroyWindow(g_hwnd);
}

static void OnUpdateInstallTimer() {
    if (g_updStaged.empty()) {
        KillTimer(g_hwnd, TIMER_UPDINSTALL);
        return;
    }
    static const wchar_t* lastWhy;
    const wchar_t* why = L"";
    if (!UpdateSafeNow(why)) {
        if (why != lastWhy) Log(L"update: waiting (%s)", why);
        lastWhy = why;
        return;
    }
    KillTimer(g_hwnd, TIMER_UPDINSTALL);
    Log(L"update: safe moment reached, installing");
    InstallUpdate();
}

// Startup after an update: remove the previous exe, which may take a moment to unlock.
static void CleanOldExe(bool retry) {
    const std::wstring old = ExePath() + L".old";
    if (GetFileAttributesW(old.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    RemoveFile(old);
    const bool gone = GetFileAttributesW(old.c_str()) == INVALID_FILE_ATTRIBUTES;
    Log(L"update: removing %s: %s", old.c_str(), gone ? L"done" : retry ? L"still locked, trying again in 5 s" : L"failed");
    if (!gone && retry) SetTimer(g_hwnd, TIMER_UPDCLEAN, 5000, nullptr);
}

static void OnBindEvent(bool down) {
    if (down == g_pressed) return;  // ignore key auto-repeat and stray ups
    g_pressed = down;
    switch (g_cfg.mode) {
        case MODE_TOGGLE: if (down) ToggleMute(); break;
        case MODE_PTT:    SetMute(!down); break;
        case MODE_PTM:    SetMute(down); break;
    }
    if (g_log) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        Log(L"bind %s handled: %.3f ms from the input thread seeing it to the mute being applied", down ? L"down" : L"up",
            QpcMs(g_inputQpc, now.QuadPart));
    }
}

// Hotkey capture is prompted on screen: tray balloons are easy to miss or suppressed.
static void StartCapture() {
    g_capturing = true;
    RegisterForBinding();
    ShowOverlay(g_muted, L"Press new hotkey…  (Esc cancels)");
    SetTimer(g_hwnd, TIMER_CAPTURE, 10000, nullptr);
    SettingsSync();
}

static void EndCapture(const std::wstring& message) {
    g_capturing = false;
    g_pressed = false;
    KillTimer(g_hwnd, TIMER_CAPTURE);
    RegisterForBinding();
    UpdateTray();
    FlashOverlay(g_muted, 1800, message);
    SettingsSync();
}

static void FinishCapture(DWORD kind, DWORD code, DWORD scan) {
    g_cfg.bindKind = kind;
    g_cfg.bindCode = code;
    g_cfg.bindScan = scan;
    SaveSettings();
    EndCapture(L"Hotkey: " + BindName());
}

// A button transition from the mouse (usButtonFlags), as forwarded by the input thread.
static void OnMouseButtons(USHORT f) {
    Log(L"mouse buttonFlags=0x%04X capturing=%d bind=%lu/%lu", f, g_capturing, g_cfg.bindKind, g_cfg.bindCode);
    if (g_capturing) {
        for (auto& b : kMouseButtons)
            if (f & b.down) { FinishCapture(BIND_MOUSE, b.code, 0); return; }
        return;
    }
    if (g_cfg.bindKind != BIND_MOUSE) return;
    auto b = FindMouseButton(g_cfg.bindCode);
    if (!b) return;
    if (f & b->down) OnBindEvent(true);
    if (f & b->up) OnBindEvent(false);
}

// A keyboard event as forwarded by the input thread (the fake 0xFF/0 keys are already gone).
static void OnKeyEvent(USHORT vkey, USHORT makeCode, USHORT flags) {
    // VKey can't tell left/right Ctrl, Shift and Alt apart, or Enter from numpad
    // Enter, so match on the physical key. Bindings saved without a scan code,
    // or keys injected with none, fall back to the virtual key.
    const DWORD scan = makeCode ? (makeCode & 0xFF) | ((flags & RI_KEY_E0) ? 0x100 : 0) | ((flags & RI_KEY_E1) ? 0x200 : 0)
                                : 0;
    const bool isBound = g_cfg.bindKind == BIND_KEY && (g_cfg.bindScan && scan ? scan == g_cfg.bindScan : vkey == g_cfg.bindCode);
    // Never log ordinary typing: only the bound key, or the key chosen while capturing.
    if (g_capturing || isBound) Log(L"key vk=0x%02X scan=0x%03lX flags=0x%X capturing=%d", vkey, scan, flags, g_capturing);
    const bool down = !(flags & RI_KEY_BREAK);
    if (g_capturing) {
        if (!down) return;
        if (vkey == VK_ESCAPE) {
            EndCapture(L"Hotkey unchanged: " + BindName());
            return;
        }
        FinishCapture(BIND_KEY, vkey, scan);
        return;
    }
    if (isBound) OnBindEvent(down);
}

static void SetMode(DWORD mode) {
    g_cfg.mode = mode;
    g_pressed = false;
    SaveSettings();
    if (mode == MODE_PTT) SetMute(true);
    else if (mode == MODE_PTM) SetMute(false);
    else UpdateTray();
}

static void SetScope(DWORD scope) {
    g_cfg.scope = scope;
    SaveSettings();
    WatchEndpoints();
    RefreshState();
}

// Let the user pick their own .wav for the mute or unmute sound, then play it once.
static void ChooseSound(bool muted) {
    std::wstring& path = muted ? g_cfg.muteSound : g_cfg.unmuteSound;
    wchar_t file[MAX_PATH] = {};
    lstrcpynW(file, path.c_str(), MAX_PATH);
    OPENFILENAMEW ofn = {sizeof(ofn)};
    ofn.hwndOwner = g_settingsHwnd ? g_settingsHwnd : g_hwnd;
    ofn.lpstrFilter = L"WAV sound (*.wav)\0*.wav\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = muted ? L"Choose the mute sound" : L"Choose the unmute sound";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&ofn)) return;
    std::vector<BYTE> wav = LoadWav(file);
    if (wav.empty()) {
        Notify(L"Can't use that file", L"Pick a .wav file under 8 MB.");
        return;
    }
    PlaySoundW(nullptr, nullptr, 0);  // stop anything still playing from the buffer being replaced
    (muted ? g_userMute : g_userUnmute) = std::move(wav);
    path = file;
    SaveSettings();
    PlaySoundFor(muted);
}

static void ClearSound(bool muted) {
    (muted ? g_userMute : g_userUnmute).clear();
    (muted ? g_cfg.muteSound : g_cfg.unmuteSound).clear();
    SaveSettings();
}

// Switch theme, dropping any custom files so the choice is actually heard, then preview it.
static void SetTheme(DWORD theme) {
    LoadTheme(theme);
    g_userMute.clear();
    g_userUnmute.clear();
    g_cfg.muteSound.clear();
    g_cfg.unmuteSound.clear();
    g_cfg.soundTheme = theme;
    SaveSettings();
    PlaySoundFor(g_muted);
}

static void SetOverlayMode(DWORD v) {
    g_cfg.overlay = v;
    SaveSettings();
    HideOverlay();
    UpdateOverlay(v == OVL_FLASH);  // flash once so the choice is visible
}

static void SetStyle(DWORD v) {
    g_cfg.overlayStyle = v;
    SaveSettings();
    VoiceSetup();  // follows the mic's sessions only for Edge
    FlashOverlay(g_muted, 1500);  // preview the new style
}

static void SetPos(DWORD v) {
    g_cfg.overlayPos = v;
    SaveSettings();
    FlashOverlay(g_muted, 1500);  // preview the new position
}

static void SetSounds(bool on) {
    g_cfg.sounds = on;
    SaveSettings();
}

static void SetVoiceGlow(bool on) {
    g_cfg.voiceGlow = on;
    SaveSettings();
    VoiceSetup();
}

// ---------------------------------------------------------------------------
// Dark menus: Win32 popup menus ignore the system theme unless the app opts in
// through uxtheme's unnamed exports (stable since Windows 10 1809, build 17763).
// ---------------------------------------------------------------------------

using FnSetPreferredAppMode = int(WINAPI*)(int);              // #135 (1809: AllowDarkModeForApp(BOOL))
using FnAllowDarkModeForWindow = bool(WINAPI*)(HWND, bool);   // #133
using FnThemeVoid = void(WINAPI*)();                          // #104 RefreshImmersiveColorPolicyState, #136 FlushMenuThemes
static FnThemeVoid g_refreshColorPolicy, g_flushMenuThemes;
static FnAllowDarkModeForWindow g_allowDarkWindow;

static bool BuildAtLeast(DWORD build) {
    using FnRtlGetVersion = LONG(WINAPI*)(OSVERSIONINFOW*);
    auto rtl = (FnRtlGetVersion)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    OSVERSIONINFOW v = {sizeof(v)};
    return rtl && rtl(&v) == 0 && v.dwBuildNumber >= build;
}

static void ApplyMenuTheme() {
    if (g_refreshColorPolicy) g_refreshColorPolicy();
    if (g_flushMenuThemes) g_flushMenuThemes();
}

static void InitDarkMenus(HWND owner) {
    if (!BuildAtLeast(17763)) return;  // ordinals mean other things on older builds
    HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!ux) return;
    auto setMode = (FnSetPreferredAppMode)GetProcAddress(ux, MAKEINTRESOURCEA(135));
    g_allowDarkWindow = (FnAllowDarkModeForWindow)GetProcAddress(ux, MAKEINTRESOURCEA(133));
    g_refreshColorPolicy = (FnThemeVoid)GetProcAddress(ux, MAKEINTRESOURCEA(104));
    g_flushMenuThemes = (FnThemeVoid)GetProcAddress(ux, MAKEINTRESOURCEA(136));
    if (setMode) setMode(1);  // AllowDark: follow the system light/dark setting
    if (g_allowDarkWindow) g_allowDarkWindow(owner, true);
    ApplyMenuTheme();
}

static void ShowMenu(int x, int y) {
    if (RefreshState()) g_muteOwned = false;  // changed outside Hush before its notification arrived
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, ID_SETTINGS, L"Settings…");
    SetMenuDefaultItem(m, ID_SETTINGS, FALSE);
    if (!g_updTag.empty()) {
        const std::wstring upd = L"Update available: " + g_updTag;
        AppendMenuW(m, MF_STRING, ID_UPDATE, upd.c_str());
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0,
                g_noMic ? L"Microphone: none found" : g_muted ? L"Microphone: MUTED" : L"Microphone: LIVE");
    AppendMenuW(m, MF_STRING | (g_noMic ? MF_GRAYED : 0), ID_TOGGLE, g_muted ? L"Unmute" : L"Mute");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_EXIT, L"Exit");

    SetForegroundWindow(g_hwnd);
    UINT cmd = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, x, y, g_hwnd, nullptr);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);

    switch (cmd) {
        case ID_SETTINGS: OpenSettings(); break;
        case ID_UPDATE: OpenUpdatePage(); break;
        case ID_TOGGLE: ToggleMute(); break;
        case ID_EXIT: DestroyWindow(g_hwnd); break;
    }
}

// ---------------------------------------------------------------------------
// Settings window: the app's settings in a native Windows 11 window. Every control calls the
// setters and applies at once. The window exists only while it is open: it is
// created on demand and everything it owns (fonts, preview surfaces, timer) goes with it.
// Layout is in 96-dpi units at a 520-wide column; labels are owner-drawn (semibold heads, dim text) and
// every colour follows the system light/dark setting.
// ---------------------------------------------------------------------------

enum : int {
    C_BIND = 101, C_CHANGE, C_MODE = 110, C_SCOPE = 115,       // C_MODE + MODE_*, C_SCOPE + SCOPE_*
    C_PVLIVE = 120, C_PVMUTED, C_PVVOICE, C_POS = 130,         // C_POS + POS_*
    C_GLOW = 140, C_SOUNDS,
    C_WHEN = 170, C_STYLE = 180, C_THEME = 190,                // + the index in kWhen / kStyles / kThemes
    C_NAME = 150, C_PLAY = 152, C_CHOOSE = 154, C_CLEAR = 156,  // each + 0 for mute, + 1 for unmute
    C_AUTO = 160, C_ADMIN, C_LOG, C_UPDCHK, C_UPDATE, C_UPDAUTO,
};

struct SettingsWin {
    struct Item { HWND h; int x, y, w, hh, sec; };  // y is relative to its section's top
    HWND hwnd = nullptr, preview = nullptr;
    UINT dpi = 96;
    int scroll = 0, contentH = 0;  // scroll in device px, content in 96-dpi units
    static constexpr int kSections = 5;
    int secH[kSections] = {}, secX[kSections] = {}, secY[kSections] = {};  // sections: Controls, Indicator, Sounds, Startup, footer
    bool dark = false, trusted = false, pvMuted = false, pvVoice = false, pvTimer = false, keyValid = false;
    HFONT font[3] = {};  // body, section head, semibold body
    HBRUSH solid = nullptr;
    std::vector<Item> items;
    float pvLevel = 0;
    Surface bg, badge, frame;  // preview: backdrop, the badge, the composed frame
    EdgeLayers layers;
    RestKey key;
};
static SettingsWin* g_sw;

static bool SystemDark() {
    wchar_t env[8];
    if (kDev && GetEnvironmentVariableW(L"HUSH_THEME", env, 8)) return env[0] == L'd';  // dev only: force light or dark
    DWORD light = 1, sz = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                 RRF_RT_REG_DWORD, nullptr, &light, &sz);
    return light == 0;
}

static void DrawLabel(const DRAWITEMSTRUCT* di) {
    SettingsWin& w = *g_sw;
    wchar_t text[300];
    GetWindowTextW(di->hwndItem, text, 300);
    const int kind = (int)GetWindowLongPtrW(di->hwndItem, GWLP_USERDATA);  // 0 label, 1 section head, 2 dim, 3 value
    RECT rc = di->rcItem;
    FillRect(di->hDC, &rc, w.solid);
    HGDIOBJ old = SelectObject(di->hDC, w.font[kind == 1 ? 1 : kind == 3 ? 2 : 0]);
    SetBkMode(di->hDC, TRANSPARENT);
    const bool off = !IsWindowEnabled(di->hwndItem);
    SetTextColor(di->hDC, off ? (w.dark ? RGB(0x70, 0x70, 0x70) : RGB(0xA0, 0xA0, 0xA0))
                         : kind == 2 ? (w.dark ? RGB(0xA6, 0xA6, 0xA6) : RGB(0x60, 0x60, 0x60))
                                     : (w.dark ? RGB(0xFF, 0xFF, 0xFF) : RGB(0x1A, 0x1A, 0x1A)));
    DrawTextW(di->hDC, text, -1, &rc, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_HIDEPREFIX);
    SelectObject(di->hDC, old);
}

// Push buttons and the segmented (push-like radio) groups are drawn here, so the selected segment gets
// an accent fill and disabled ones are clearly dimmed in both themes. Returns false for other buttons.
static bool DrawPushButton(const NMCUSTOMDRAW* nm) {
    SettingsWin& w = *g_sw;
    const LONG style = (LONG)GetWindowLongPtrW(nm->hdr.hwndFrom, GWL_STYLE);
    const LONG type = style & BS_TYPEMASK;
    if (type != BS_PUSHBUTTON && type != BS_DEFPUSHBUTTON && !(type == BS_AUTORADIOBUTTON && (style & BS_PUSHLIKE))) return false;
    if (!(nm->dwDrawStage & CDDS_PREPAINT)) return true;
    const float s = w.dpi / 96.f;
    const bool on = type == BS_AUTORADIOBUTTON && SendMessageW(nm->hdr.hwndFrom, BM_GETCHECK, 0, 0) == BST_CHECKED;
    const bool off = (nm->uItemState & CDIS_DISABLED) != 0, down = (nm->uItemState & CDIS_SELECTED) != 0, hot = (nm->uItemState & CDIS_HOT) != 0;
    const bool d = w.dark;
    COLORREF fill, edge, text;
    if (off)       fill = d ? RGB(0x27, 0x27, 0x27) : RGB(0xF7, 0xF7, 0xF7), edge = d ? RGB(0x32, 0x32, 0x32) : RGB(0xE6, 0xE6, 0xE6), text = d ? RGB(0x70, 0x70, 0x70) : RGB(0xA0, 0xA0, 0xA0);
    else if (on)   fill = d ? RGB(0x0F, 0x6C, 0xBD) : RGB(0xCC, 0xE4, 0xF7), edge = d ? RGB(0x4C, 0xA0, 0xE8) : RGB(0x00, 0x67, 0xC0), text = d ? RGB(0xFF, 0xFF, 0xFF) : RGB(0x1A, 0x1A, 0x1A);
    else           fill = d ? (down ? RGB(0x26, 0x26, 0x26) : hot ? RGB(0x3A, 0x3A, 0x3A) : RGB(0x2D, 0x2D, 0x2D))
                            : (down ? RGB(0xE8, 0xE8, 0xE8) : hot ? RGB(0xF3, 0xF3, 0xF3) : RGB(0xFF, 0xFF, 0xFF)),
                   edge = d ? RGB(0x5A, 0x5A, 0x5A) : RGB(0xCF, 0xCF, 0xCF), text = d ? RGB(0xFF, 0xFF, 0xFF) : RGB(0x1A, 0x1A, 0x1A);
    RECT rc = nm->rc;
    FillRect(nm->hdc, &rc, w.solid);  // the corners show the window's own fill
    HPEN pen = CreatePen(PS_SOLID, 1, edge);
    HBRUSH br = CreateSolidBrush(fill);
    HGDIOBJ op = SelectObject(nm->hdc, pen), ob = SelectObject(nm->hdc, br);
    RoundRect(nm->hdc, rc.left, rc.top, rc.right, rc.bottom, Px(8, s), Px(8, s));
    SelectObject(nm->hdc, ob);
    SelectObject(nm->hdc, op);
    DeleteObject(br);
    DeleteObject(pen);
    wchar_t label[80];
    GetWindowTextW(nm->hdr.hwndFrom, label, 80);
    HGDIOBJ of = SelectObject(nm->hdc, w.font[0]);
    SetBkMode(nm->hdc, TRANSPARENT);
    SetTextColor(nm->hdc, text);
    DrawTextW(nm->hdc, label, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_HIDEPREFIX);
    SelectObject(nm->hdc, of);
    if (nm->uItemState & CDIS_FOCUS) {
        InflateRect(&rc, -Px(3, s), -Px(3, s));
        SetTextColor(nm->hdc, d ? RGB(0xFF, 0xFF, 0xFF) : RGB(0, 0, 0));
        DrawFocusRect(nm->hdc, &rc);
    }
    return true;
}

// Live preview: a game-like backdrop with the real badge on it, drawn by the overlay's own builders.
static void PaintPreview(HWND h) {
    SettingsWin& w = *g_sw;
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    const float s = w.dpi / 96.f;
    const int W = Px(520, s), H = Px(110, s);
    if (w.bg.w != W || w.bg.h != H) {  // four corner colours blended, with a darker ground along the bottom
        w.bg.Ensure(W, H);
        static const float c[4][3] = {{0x1A, 0x2A, 0x4A}, {0x3A, 0x24, 0x55}, {0x0B, 0x12, 0x20}, {0x1B, 0x30, 0x3C}};
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                const float u = (x + 0.5f) / W, v = (y + 0.5f) / H, g = v > 0.72f ? 1 - 0.45f * (v - 0.72f) / 0.28f : 1.f;
                uint32_t px = 0xFF000000;
                for (int k = 0; k < 3; k++) {
                    const float val = ((c[0][k] * (1 - u) + c[1][k] * u) * (1 - v) + (c[2][k] * (1 - u) + c[3][k] * u) * v) * g;
                    px |= (uint32_t)(val + 0.5f) << (16 - 8 * k);
                }
                w.bg.bits[(size_t)y * W + x] = px;
            }
    }
    const DWORD style = g_cfg.overlayStyle, pos = EffectivePos(style, g_cfg.overlayPos);
    const bool muted = w.pvMuted;
    const float voice = style == STYLE_EDGE && w.pvVoice && !muted ? w.pvLevel : 0.f;
    if (voice > 0) {  // Edge's glow, as the overlay draws it while you speak
        const bool bottom = pos >= POS_BL;
        if (!w.layers.Matches(muted, bottom, s)) w.layers.Prepare(muted, bottom, s);
        w.layers.Render(1.f, w.badge, voice);
        w.keyValid = false;
    } else {
        RestKey k;
        k.style = style, k.pos = pos, k.muted = muted, k.dpi = w.dpi;
        if (!w.keyValid || !(k == w.key)) {
            Badge b = BuildBadge(style, muted, false, L"", pos, s);
            if (ToSurface(b.cv, w.badge)) w.badge.body = b.body;
            w.key = k;
            w.keyValid = true;
        }
    }
    if (w.frame.Ensure(W, H) && w.badge.bits) {
        BitBlt(w.frame.dc, 0, 0, W, H, w.bg.dc, 0, 0, SRCCOPY);
        const int bw = w.badge.body.right - w.badge.body.left, bh = w.badge.body.bottom - w.badge.body.top;
        const int m = (style == STYLE_EDGE || style == STYLE_GLOW) ? 0 : Px(14, s);
        const int sx = (pos == POS_TL || pos == POS_BL) ? m : (pos == POS_TC || pos == POS_BC) ? (W - bw) / 2 : W - m - bw;
        const int sy = pos <= POS_TR ? m : H - m - bh;
        BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        AlphaBlend(w.frame.dc, sx - w.badge.body.left, sy - w.badge.body.top, w.badge.w, w.badge.h, w.badge.dc, 0, 0, w.badge.w,
                   w.badge.h, bf);
        BitBlt(dc, 0, 0, W, H, w.frame.dc, 0, 0, SRCCOPY);
    }
    EndPaint(h, &ps);
}

static LRESULT CALLBACK PreviewProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT && g_sw) { PaintPreview(h); return 0; }
    if (msg == WM_ERASEBKGND) return 1;
    return DefWindowProcW(h, msg, wp, lp);
}

static HFONT MakeFont(const wchar_t* face, int weight, int px) {
    return CreateFontW(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH, face);
}

static void SettingsFonts() {
    SettingsWin& w = *g_sw;
    const float s = w.dpi / 96.f;
    for (HFONT f : w.font) if (f) DeleteObject(f);
    const FontChoice semi = BadgeFont();
    const bool variable = wcsncmp(semi.face, L"Segoe UI Variable", 17) == 0;
    w.font[0] = MakeFont(variable ? L"Segoe UI Variable Text" : L"Segoe UI", FW_NORMAL, Px(14, s));
    w.font[1] = MakeFont(semi.face, semi.weight, Px(18, s));
    w.font[2] = MakeFont(semi.face, semi.weight, Px(14, s));
    for (auto& it : w.items) SendMessageW(it.h, WM_SETFONT, (WPARAM)w.font[0], TRUE);
}

static const int kColW = 520, kOneW = 24 + kColW + 24, kTwoW = 24 + kColW + 32 + kColW + 24;  // 96-dpi client widths
static const DWORD kSettingsStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_THICKFRAME | WS_CLIPCHILDREN;

// Two columns (Indicator on the right) when wide, otherwise every section stacked in order. Returns the content height.
static int SettingsPlace(bool wide) {
    SettingsWin& w = *g_sw;
    int col[2] = {12, 12};
    for (int i = 0; i < SettingsWin::kSections; i++) {
        const int c = wide && i == 1;
        w.secX[i] = c ? 24 + kColW + 32 : 24;
        w.secY[i] = col[c];
        col[c] += w.secH[i];
    }
    return std::max(col[0], col[1]);
}

static void SettingsLayout() {
    SettingsWin& w = *g_sw;
    const float s = w.dpi / 96.f;
    HDWP d = BeginDeferWindowPos((int)w.items.size());
    for (auto& it : w.items)
        d = DeferWindowPos(d, it.h, nullptr, Px(w.secX[it.sec] + it.x, s), Px(w.secY[it.sec] + it.y, s) - w.scroll, Px(it.w, s), Px(it.hh, s),
                           SWP_NOZORDER | SWP_NOACTIVATE);
    EndDeferWindowPos(d);
    SetWindowRgn(w.preview, CreateRoundRectRgn(0, 0, Px(kColW, s) + 1, Px(110, s) + 1, Px(16, s), Px(16, s)), TRUE);  // rounded corners
    InvalidateRect(w.hwnd, nullptr, TRUE);
}

// After any size change: pick the layout for the current width, keep the scroll in range, show the scroll bar only when needed.
static void SettingsArrange() {
    SettingsWin& w = *g_sw;
    const float s = w.dpi / 96.f;
    RECT rc;
    GetClientRect(w.hwnd, &rc);
    const bool bar = (GetWindowLongPtrW(w.hwnd, GWL_STYLE) & WS_VSCROLL) != 0;  // the bar's width doesn't decide the layout
    w.contentH = SettingsPlace(rc.right + (bar ? GetSystemMetricsForDpi(SM_CXVSCROLL, w.dpi) : 0) >= Px(kTwoW, s));
    const int content = Px(w.contentH, s);
    w.scroll = std::max(0, std::min(w.scroll, content - (int)rc.bottom));
    SCROLLINFO si = {sizeof(si), SIF_RANGE | SIF_PAGE | SIF_POS, 0, content - 1, (UINT)rc.bottom, w.scroll, 0};
    SetScrollInfo(w.hwnd, SB_VERT, &si, TRUE);
    SettingsLayout();
}

// Size the window to its content (a scrollbar when the work area is shorter) and put it on screen.
static void SettingsFit(bool center) {
    SettingsWin& w = *g_sw;
    const float s = w.dpi / 96.f;
    HMONITOR mon = MonitorFromWindow(w.hwnd, MONITOR_DEFAULTTONEAREST);
    if (center) {
        POINT pt;
        GetCursorPos(&pt);
        mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    }
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    const RECT& wa = mi.rcWork;
    auto frame = [&](int cw, int ch) {
        RECT r = {0, 0, cw, ch};
        AdjustWindowRectExForDpi(&r, kSettingsStyle, FALSE, 0, w.dpi);
        return r;
    };
    const RECT two = frame(Px(kTwoW, s), 0);
    const bool wide = two.right - two.left <= (wa.right - wa.left) - Px(16, s);  // two columns when they fit
    const int cw = Px(wide ? kTwoW : kOneW, s), content = Px(SettingsPlace(wide), s);
    const RECT top = frame(cw, 0);
    const int clientH = std::min(content, (int)((wa.bottom - wa.top) - (top.bottom - top.top)) - Px(16, s));
    const RECT r = frame(cw, clientH);
    const int ww = r.right - r.left, wh = r.bottom - r.top;
    RECT cur;
    GetWindowRect(w.hwnd, &cur);
    int x = center ? (wa.left + wa.right - ww) / 2 : cur.left, y = center ? (wa.top + wa.bottom - wh) / 2 : cur.top;
    x = std::max((int)wa.left, std::min(x, (int)wa.right - ww));
    y = std::max((int)wa.top, std::min(y, (int)wa.bottom - wh));
    SetWindowPos(w.hwnd, nullptr, x, y, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
    SettingsArrange();
}

static void SettingsScroll(int pos) {
    SettingsWin& w = *g_sw;
    RECT rc;
    GetClientRect(w.hwnd, &rc);
    pos = std::max(0, std::min(pos, Px(w.contentH, w.dpi / 96.f) - (int)rc.bottom));
    if (pos == w.scroll) return;
    w.scroll = pos;
    SetScrollPos(w.hwnd, SB_VERT, pos, TRUE);
    SettingsLayout();
}

// Light or dark: the title bar, its Mica backdrop and every control's theme follow the system.
static void SettingsTheme() {
    SettingsWin& w = *g_sw;
    w.dark = SystemDark();
    const BOOL dark = w.dark;
    DwmSetWindowAttribute(w.hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    if (BuildAtLeast(22621)) {  // Windows 11 22H2: a Mica title bar; older builds keep the plain frame
        const int mica = 2;  // DWMSBT_MAINWINDOW
        DwmSetWindowAttribute(w.hwnd, 38 /*DWMWA_SYSTEMBACKDROP_TYPE*/, &mica, sizeof(mica));
    }
    // The client is a solid fill in Mica's own base colours: native control text can't be drawn over glass in light mode.
    if (w.solid) DeleteObject(w.solid);
    w.solid = CreateSolidBrush(w.dark ? RGB(0x20, 0x20, 0x20) : RGB(0xF3, 0xF3, 0xF3));
    ApplyMenuTheme();
    if (g_allowDarkWindow) g_allowDarkWindow(w.hwnd, w.dark);
    SetWindowTheme(w.hwnd, w.dark ? L"DarkMode_Explorer" : nullptr, nullptr);  // the scroll bar
    for (auto& it : w.items) {
        wchar_t cls[16];
        GetClassNameW(it.h, cls, 16);
        if (cls[0] == L'B') SetWindowTheme(it.h, w.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    }
    RedrawWindow(w.hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

static void SettingsBuild() {
    SettingsWin& w = *g_sw;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    int y = 0, sec = -1;
    auto add = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id, int x, int yy, int ww, int hh) {
        HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, w.hwnd, (HMENU)(INT_PTR)id, inst, nullptr);
        w.items.push_back({c, x, yy, ww, hh, sec});
        return c;
    };
    const DWORD tab = WS_TABSTOP, grp = WS_GROUP | WS_TABSTOP;
    // kind: 0 label, 1 section head, 2 dim, 3 value
    auto label = [&](const wchar_t* t, int x, int yy, int ww, int kind, int id = 0) {
        SetWindowLongPtrW(add(L"STATIC", t, SS_OWNERDRAW, id, x, yy, ww, kind == 1 ? 26 : 22), GWLP_USERDATA, kind);
    };
    auto button = [&](const wchar_t* t, int id, int x, int yy, int ww, DWORD extra = 0) {
        add(L"BUTTON", t, BS_PUSHBUTTON | tab | extra, id, x, yy, ww, 30);
    };
    // Pick-one groups are segmented buttons (push-like radios): the dark theme draws plain radio text black.
    auto radio = [&](const wchar_t* t, int id, int x, int yy, int ww, bool first) {
        add(L"BUTTON", t, BS_AUTORADIOBUTTON | BS_PUSHLIKE | (first ? grp : 0), id, x, yy, ww, 30);
    };
    auto check = [&](const wchar_t* t, int id, int x, int yy, int ww) { add(L"BUTTON", t, BS_AUTOCHECKBOX | tab, id, x, yy, ww, 24); };
    auto head = [&](const wchar_t* t) {
        if (sec >= 0) w.secH[sec] = y;  // closes the previous section
        sec++;
        y = 0;
        label(t, 0, y, 520, 1);
        y += 36;
    };
    const int X = 130;

    head(L"Controls");
    label(L"Hotkey", 0, y + 4, 120, 0);
    label(L"", X, y + 4, 270, 3, C_BIND);
    button(L"&Change…", C_CHANGE, 410, y, 110);
    y += 38;
    label(L"Mode", 0, y + 4, 120, 0);
    radio(L"&Toggle", C_MODE + MODE_TOGGLE, X, y, 90, true);
    radio(L"&Push to talk", C_MODE + MODE_PTT, X + 94, y, 140, false);
    radio(L"Push to m&ute", C_MODE + MODE_PTM, X + 238, y, 140, false);
    y += 38;
    label(L"Microphones", 0, y + 4, 120, 0);
    radio(L"&All microphones", C_SCOPE + SCOPE_ALL, X, y, 150, true);
    radio(L"&Default microphone only", C_SCOPE + SCOPE_DEFAULT, X + 154, y, 220, false);
    y += 52;

    head(L"Indicator");
    w.preview = add(L"HushPreview", L"", 0, 0, 0, y, 520, 110);
    y += 120;
    radio(L"&Live", C_PVLIVE, 0, y, 84, true);
    radio(L"&Muted", C_PVMUTED, 88, y, 84, false);
    check(L"Simulate &voice", C_PVVOICE, X + 60, y + 3, 200);
    y += 38;
    label(L"&Show", 0, y + 3, 120, 0);
    for (int i = 0; i < (int)ARRAYSIZE(kWhen); i++) radio(kWhen[i].name, C_WHEN + i, X + (i % 3) * 128, y + (i / 3) * 34, 124, i == 0);
    y += 72;
    label(L"St&yle", 0, y + 3, 120, 0);
    for (int i = 0; i < (int)ARRAYSIZE(kStyles); i++) radio(kStyles[i].name, C_STYLE + i, X + i * 78, y, 74, i == 0);
    y += 36;
    check(L"&Glow with your voice (Edge only)", C_GLOW, X, y, 380);
    y += 34;
    label(L"Position", 0, y + 4, 120, 0);
    for (int i = POS_TL; i <= POS_BR; i++) radio(kPosNames[i], C_POS + i, X + (i % 3) * 128, y + (i / 3) * 34, 124, i == 0);
    y += 86;

    head(L"Sounds");
    check(L"Play s&ounds", C_SOUNDS, 0, y, 300);
    y += 32;
    label(L"T&heme", 0, y + 3, 120, 0);
    for (int i = 0; i < (int)ARRAYSIZE(kThemes); i++) radio(kThemes[i].name, C_THEME + i, X + i * 104, y, 100, i == 0);
    y += 38;
    for (int i = 0; i < 2; i++) {
        label(i == 0 ? L"Mute" : L"Unmute", 0, y + 4, 120, 0);
        label(L"", X, y + 4, 120, 2, C_NAME + i);
        button(L"▶ Play", C_PLAY + i, X + 126, y, 70);
        button(L"Choose…", C_CHOOSE + i, X + 200, y, 92);
        button(L"Clear", C_CLEAR + i, X + 296, y, 84);
        y += 38;
    }
    y += 8;

    head(L"Startup");
    check(L"Start with &Windows", C_AUTO, 0, y, 520);
    y += 30;
    check(L"", C_ADMIN, 0, y, 520);  // its text depends on where the exe lives; SettingsSync sets it
    y += 30;
    check(L"Check for &updates once a day", C_UPDCHK, 0, y, 520);
    y += 30;
    check(L"Install updates automa&tically", C_UPDAUTO, 0, y, 520);
    y += 42;

    w.secH[sec] = y;
    sec++;  // the footer is its own section
    y = 0;
    label((std::wstring(L"Hush ") + kVersion).c_str(), 0, y + 3, 130, 2);
    button(L"", C_UPDATE, X, y, 250);  // "Update available: vX.Y.Z", shown only while a newer release is known
    if (g_log) button(L"Open log &folder", C_LOG, 380, y, 140);
    w.secH[sec] = y + 40;
}

static void SettingsPvTimer() {  // the voice simulation runs only while it is switched on and visible
    SettingsWin& w = *g_sw;
    const bool want = w.pvVoice && g_cfg.overlayStyle == STYLE_EDGE && !w.pvMuted;
    if (want == w.pvTimer) return;
    w.pvTimer = want;
    if (want) SetTimer(w.hwnd, 1, kVoiceFrameMs, nullptr);
    else {
        KillTimer(w.hwnd, 1);
        w.pvLevel = 0;
    }
}

// Make every control show the current settings. Safe to call at any time, from either side.
static void SettingsSync() {
    if (!g_sw) return;
    SettingsWin& w = *g_sw;
    HWND h = w.hwnd;
    auto text = [&](int id, const std::wstring& t) {  // only touches a control whose text changed
        wchar_t cur[300] = {};
        GetDlgItemTextW(h, id, cur, 300);
        if (t != cur) SetDlgItemTextW(h, id, t.c_str());
    };
    auto enable = [&](int id, bool on) { EnableWindow(GetDlgItem(h, id), on); };
    text(C_BIND, g_capturing ? L"Press a key or button…" : BindName());
    CheckRadioButton(h, C_MODE, C_MODE + 2, C_MODE + g_cfg.mode);
    CheckRadioButton(h, C_SCOPE, C_SCOPE + 1, C_SCOPE + g_cfg.scope);
    CheckRadioButton(h, C_PVLIVE, C_PVMUTED, w.pvMuted ? C_PVMUTED : C_PVLIVE);
    CheckDlgButton(h, C_PVVOICE, w.pvVoice);
    for (int i = 0; i < (int)ARRAYSIZE(kWhen); i++) if (kWhen[i].id == g_cfg.overlay) CheckRadioButton(h, C_WHEN, C_WHEN + (int)ARRAYSIZE(kWhen) - 1, C_WHEN + i);
    for (int i = 0; i < (int)ARRAYSIZE(kStyles); i++) if (kStyles[i].id == g_cfg.overlayStyle) CheckRadioButton(h, C_STYLE, C_STYLE + (int)ARRAYSIZE(kStyles) - 1, C_STYLE + i);
    for (int i = 0; i < (int)ARRAYSIZE(kThemes); i++) if (kThemes[i].id == g_cfg.soundTheme) CheckRadioButton(h, C_THEME, C_THEME + (int)ARRAYSIZE(kThemes) - 1, C_THEME + i);
    const DWORD eff = EffectivePos(g_cfg.overlayStyle, g_cfg.overlayPos);
    CheckRadioButton(h, C_POS, C_POS + POS_BR, C_POS + eff);
    for (DWORD i = POS_TL; i <= POS_BR; i++) enable(C_POS + i, EffectivePos(g_cfg.overlayStyle, i) == i);
    const bool edge = g_cfg.overlayStyle == STYLE_EDGE;
    CheckDlgButton(h, C_GLOW, g_cfg.voiceGlow != 0);
    enable(C_GLOW, edge);
    const bool sim = edge && g_cfg.voiceGlow != 0;
    if (!sim) w.pvVoice = false;
    CheckDlgButton(h, C_PVVOICE, w.pvVoice);
    enable(C_PVVOICE, sim);
    const bool snd = g_cfg.sounds != 0;
    CheckDlgButton(h, C_SOUNDS, snd);
    for (int i = 0; i < (int)ARRAYSIZE(kThemes); i++) enable(C_THEME + i, snd);
    for (int i = 0; i < 2; i++) {
        const bool muted = i == 0;
        text(C_NAME + i, SoundName(muted));
        const bool had = IsWindowEnabled(GetDlgItem(h, C_NAME + i)) != 0;
        enable(C_NAME + i, snd);
        if (had != snd) InvalidateRect(GetDlgItem(h, C_NAME + i), nullptr, TRUE);
        enable(C_PLAY + i, snd);
        enable(C_CHOOSE + i, snd);
        enable(C_CLEAR + i, snd && !(muted ? g_cfg.muteSound : g_cfg.unmuteSound).empty());
    }
    // Admin mode only from a folder non-admins can't write to.
    const bool auto_ = !kDev && !g_autoBusy;  // the dev build never touches the scheduled task
    CheckDlgButton(h, C_AUTO, g_auto.on);
    CheckDlgButton(h, C_ADMIN, g_auto.on && g_auto.elevated);
    enable(C_AUTO, auto_);
    enable(C_ADMIN, auto_ && g_auto.on && (w.trusted || g_auto.elevated));
    text(C_ADMIN, w.trusted || g_auto.elevated ? L"Run as admin&istrator at login"
                                                : L"Run as admin&istrator at login (move Hush to Program Files first)");
    CheckDlgButton(h, C_UPDCHK, g_cfg.checkUpdates != 0);
    CheckDlgButton(h, C_UPDAUTO, g_cfg.autoUpdate != 0);
    enable(C_UPDAUTO, g_cfg.checkUpdates != 0);
    text(C_UPDATE, g_updTag.empty() ? std::wstring() : L"Update available: " + g_updTag);
    ShowWindow(GetDlgItem(h, C_UPDATE), g_updTag.empty() ? SW_HIDE : SW_SHOW);
    SettingsPvTimer();
    InvalidateRect(w.preview, nullptr, FALSE);
}

static void SettingsCommand(int id, int code) {
    SettingsWin& w = *g_sw;
    HWND h = w.hwnd;
    if (id == IDCANCEL) {  // Esc
        DestroyWindow(h);
        return;
    }
    if (code != BN_CLICKED) return;  // only a click changes anything
    auto checked = [&] { return IsDlgButtonChecked(h, id) == BST_CHECKED; };
    {
        if (id >= C_WHEN && id < C_WHEN + (int)ARRAYSIZE(kWhen)) { if (g_cfg.overlay != (DWORD)kWhen[id - C_WHEN].id) SetOverlayMode(kWhen[id - C_WHEN].id); }
        else if (id >= C_STYLE && id < C_STYLE + (int)ARRAYSIZE(kStyles)) { if (g_cfg.overlayStyle != (DWORD)kStyles[id - C_STYLE].id) SetStyle(kStyles[id - C_STYLE].id); }
        else if (id >= C_THEME && id < C_THEME + (int)ARRAYSIZE(kThemes)) { if (g_cfg.soundTheme != (DWORD)kThemes[id - C_THEME].id) SetTheme(kThemes[id - C_THEME].id); }
        else if (id >= C_MODE && id <= C_MODE + 2) { if (g_cfg.mode != (DWORD)(id - C_MODE)) SetMode(id - C_MODE); }
        else if (id >= C_SCOPE && id <= C_SCOPE + 1) { if (g_cfg.scope != (DWORD)(id - C_SCOPE)) SetScope(id - C_SCOPE); }
        else if (id >= C_POS && id <= C_POS + POS_BR) SetPos(id - C_POS);
        else if (id == C_CHANGE) StartCapture();
        else if (id == C_PVLIVE || id == C_PVMUTED) w.pvMuted = id == C_PVMUTED;
        else if (id == C_PVVOICE) w.pvVoice = checked();
        else if (id == C_GLOW) SetVoiceGlow(checked());
        else if (id == C_SOUNDS) SetSounds(checked());
        else if (id == C_PLAY || id == C_PLAY + 1) PlaySoundFor(id == C_PLAY);
        else if (id == C_CHOOSE || id == C_CHOOSE + 1) ChooseSound(id == C_CHOOSE);
        else if (id == C_CLEAR || id == C_CLEAR + 1) ClearSound(id == C_CLEAR);
        else if (id == C_AUTO) { if (!g_autoBusy) SetAutostart(checked()); }
        else if (id == C_ADMIN) ChangeAutostart(checked() ? AM_ELEVATED : AM_NORMAL);
        else if (id == C_UPDCHK) SetCheckUpdates(checked());
        else if (id == C_UPDAUTO) SetAutoUpdate(checked());
        else if (id == C_UPDATE) OpenUpdatePage();
        else if (id == C_LOG) {
            std::wstring dir = ExePath();
            dir.resize(dir.find_last_of(L'\\'));
            ShellExecuteW(h, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }
    SettingsSync();
}

static LRESULT CALLBACK SettingsProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    SettingsWin* w = g_sw;
    if (!w) return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
        case WM_ERASEBKGND: {
            RECT rc;
            GetClientRect(hwnd, &rc);
            FillRect((HDC)wp, &rc, w->solid);
            return 1;
        }
        case WM_CTLCOLORBTN:
        case WM_CTLCOLORSTATIC:  // check boxes sit on the window's own fill, not the system button colour
            SetBkColor((HDC)wp, w->dark ? RGB(0x20, 0x20, 0x20) : RGB(0xF3, 0xF3, 0xF3));
            return (LRESULT)w->solid;
        case WM_DRAWITEM:
            DrawLabel((const DRAWITEMSTRUCT*)lp);
            return TRUE;
        case WM_NOTIFY:
            if (((const NMHDR*)lp)->code == NM_CUSTOMDRAW && DrawPushButton((const NMCUSTOMDRAW*)lp)) return CDRF_SKIPDEFAULT;
            return 0;
        case WM_COMMAND:
            SettingsCommand(LOWORD(wp), HIWORD(wp));
            return 0;
        case WM_TIMER: {
            const float t = GetTickCount64() / 1000.f;  // syllables inside slow phrases
            w->pvLevel = Clamp01((0.55f + 0.45f * std::sin(t * 9.f)) * (0.35f + 0.65f * std::fabs(std::sin(t * 1.4f))));
            InvalidateRect(w->preview, nullptr, FALSE);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto frame = [&](int cw, int ch) {
                RECT r = {0, 0, Px(cw, w->dpi / 96.f), Px(ch, w->dpi / 96.f)};
                AdjustWindowRectExForDpi(&r, kSettingsStyle, FALSE, 0, w->dpi);
                return r;
            };
            MINMAXINFO* mm = (MINMAXINFO*)lp;
            const RECT lo = frame(kOneW, 300), hi = frame(kTwoW, 0);
            mm->ptMinTrackSize = {lo.right - lo.left, lo.bottom - lo.top};
            mm->ptMaxTrackSize.x = hi.right - hi.left;
            return 0;
        }
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED && w->preview) SettingsArrange();
            return 0;
        case WM_VSCROLL: {
            SCROLLINFO si = {sizeof(si), SIF_ALL};
            GetScrollInfo(hwnd, SB_VERT, &si);
            const int line = Px(24, w->dpi / 96.f);
            int pos = si.nPos;
            switch (LOWORD(wp)) {
                case SB_LINEUP: pos -= line; break;
                case SB_LINEDOWN: pos += line; break;
                case SB_PAGEUP: pos -= si.nPage; break;
                case SB_PAGEDOWN: pos += si.nPage; break;
                case SB_THUMBTRACK: pos = si.nTrackPos; break;
                case SB_TOP: pos = 0; break;
                case SB_BOTTOM: pos = si.nMax; break;
            }
            SettingsScroll(pos);
            return 0;
        }
        case WM_MOUSEWHEEL:
            SettingsScroll(w->scroll - GET_WHEEL_DELTA_WPARAM(wp) * Px(60, w->dpi / 96.f) / WHEEL_DELTA);
            return 0;
        case WM_DPICHANGED: {
            w->dpi = HIWORD(wp);
            const RECT* r = (const RECT*)lp;
            w->scroll = 0;
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            w->keyValid = false;
            w->layers.Reset();
            w->bg.Free();
            SettingsFonts();
            SettingsFit(false);
            return 0;
        }
        case WM_SETTINGCHANGE:
            if (lp && lstrcmpiW((LPCWSTR)lp, L"ImmersiveColorSet") == 0) SettingsTheme();
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, 1);
            return 0;
        case WM_NCDESTROY: {
            LRESULT r = DefWindowProcW(hwnd, msg, wp, lp);
            for (HFONT f : w->font) if (f) DeleteObject(f);
            if (w->solid) DeleteObject(w->solid);
            g_settingsHwnd = nullptr;
            g_sw = nullptr;
            delete w;
            return r;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void OpenSettings() {
    if (g_settingsHwnd) {
        if (IsIconic(g_settingsHwnd)) ShowWindow(g_settingsHwnd, SW_RESTORE);
        SetForegroundWindow(g_settingsHwnd);
        return;
    }
    HINSTANCE inst = GetModuleHandleW(nullptr);
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW pc = {sizeof(pc)};
        pc.lpfnWndProc = PreviewProc;
        pc.hInstance = inst;
        pc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        pc.lpszClassName = L"HushPreview";
        WNDCLASSEXW sc = pc;
        sc.lpfnWndProc = SettingsProc;
        sc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
        sc.hIconSm = sc.hIcon;
        sc.lpszClassName = HUSH_NAME L"Settings";
        registered = RegisterClassExW(&pc) && RegisterClassExW(&sc);
    }
    g_sw = new SettingsWin;
    POINT pt;
    GetCursorPos(&pt);
    UINT dx = 96, dy = 96;
    GetDpiForMonitor(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), MDT_EFFECTIVE_DPI, &dx, &dy);
    g_sw->dpi = dx;
    if (!kDev) RefreshAutostart();
    g_sw->trusted = ExeLocationTrusted();
    g_sw->hwnd = CreateWindowExW(0, HUSH_NAME L"Settings", L"Hush settings",
                                 kSettingsStyle, 0, 0, 100, 100, nullptr,
                                 nullptr, inst, nullptr);
    if (!g_sw->hwnd) {
        delete g_sw;
        g_sw = nullptr;
        return;
    }
    g_settingsHwnd = g_sw->hwnd;
    SettingsBuild();
    SettingsFonts();
    SettingsTheme();
    SettingsFit(true);
    SettingsSync();
    ShowWindow(g_settingsHwnd, SW_SHOW);
    SetForegroundWindow(g_settingsHwnd);
    wchar_t dpiEnv[8];  // dev only: HUSH_DPI=144 plays a DPI change at startup, to test the layout at another scale
    if (kDev && GetEnvironmentVariableW(L"HUSH_DPI", dpiEnv, 8)) {
        RECT r;
        GetWindowRect(g_settingsHwnd, &r);
        SendMessageW(g_settingsHwnd, WM_DPICHANGED, MAKEWPARAM(_wtoi(dpiEnv), _wtoi(dpiEnv)), (LPARAM)&r);
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_APP_INPUT:
            if (wp == IN_MOUSE) OnMouseButtons((USHORT)lp);
            else if (wp == IN_KEY) OnKeyEvent((USHORT)(lp & 0xFFFF), (USHORT)((lp >> 16) & 0xFFFF), (USHORT)((lp >> 32) & 0xFFFF));
            return 0;
        case WM_APP_TRAY:
            switch (LOWORD(lp)) {
                case NIN_SELECT:
                case NIN_KEYSELECT: ToggleMute(); break;
                case WM_CONTEXTMENU:
                    ShowMenu((short)LOWORD(wp), (short)HIWORD(wp));
                    SettingsSync();  // the menu may have changed anything the window shows
                    break;
            }
            return 0;
        case WM_APP_REFRESH:
            g_refreshPending = false;
            if (RefreshState()) g_muteOwned = false;  // someone else changed it; it's theirs now
            return 0;
        case WM_APP_VOICE:
            g_voiceListening = wp != 0;
            Log(L"voice: an app is %s the mic", wp ? L"listening to" : L"no longer listening to");
            UpdateVoice();
            return 0;
        case WM_APP_UPDATE:
            OnUpdateResult(wp, (UpdateResult*)lp);
            return 0;
        case WM_APP_AUTOSTART:
            g_autoBusy = false;
            RefreshAutostart();
            SettingsSync();
            return 0;
        case WM_APP_DEVICES: {
            g_devicesPending = false;
            // A newly connected mic shouldn't be live while Hush says "muted", or while
            // push-to-talk isn't held.
            bool want = g_cfg.mode == MODE_PTT ? !g_pressed : g_cfg.mode == MODE_PTM ? g_pressed : g_muted;
            WatchEndpoints();
            if (want) {
                WriteMuted(true);
                g_muteOwned = g_muteOwned || g_cfg.mode != MODE_TOGGLE;
            }
            RefreshState();
            return 0;
        }
        case WM_TIMER:
            switch (wp) {
                case TIMER_OVL_HOLD:
                    KillTimer(hwnd, TIMER_OVL_HOLD);
                    // After a flash, fall back to the steady badge if settings call for one.
                    if (WantsPersistentBadge()) ShowOverlay(g_muted);
                    else StartFade(0, kFadeOutMs);
                    break;
                case TIMER_CAPTURE:
                    if (g_capturing) EndCapture(L"Hotkey unchanged: " + BindName());
                    break;
                case TIMER_OVL_FADE:
                    StepFade();
                    break;
                case TIMER_OVL_ANIM:
                    g_edgeAnim = std::min(1.f, (float)(GetTickCount64() - g_edgeAnimStart) / kEdgeAnimMs);
                    if (g_edgeAnim >= 1) KillTimer(hwnd, TIMER_OVL_ANIM);
                    if (g_overlayVisible) PaintOverlay();
                    break;
                case TIMER_VOICE:
                    VoiceTick();
                    break;
                case TIMER_UPDATE:
                    OnUpdateTimer();
                    break;
                case TIMER_UPDINSTALL:
                    OnUpdateInstallTimer();
                    break;
                case TIMER_UPDCLEAN:
                    KillTimer(hwnd, TIMER_UPDCLEAN);  // one retry only
                    CleanOldExe(false);
                    break;
                case TIMER_OVL_TOPMOST:
                    KillTimer(hwnd, TIMER_OVL_TOPMOST);  // one-shot, armed by the foreground hook
                    if (g_overlayVisible)
                        SetWindowPos(g_overlay, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                    break;
            }
            return 0;
        case WM_SETTINGCHANGE:
            // Light/dark switch: menus are rebuilt on every open, so just drop the cached theme.
            if (lp && lstrcmpiW((LPCWSTR)lp, L"ImmersiveColorSet") == 0) ApplyMenuTheme();
            UpdateVoice();  // "Animation effects" may have changed
            [[fallthrough]];
        case WM_DISPLAYCHANGE:  // resolution / work area / DPI change: re-place the badge
            if (g_overlayVisible) PaintOverlay();
            return 0;
        case WM_ENDSESSION:
            // Logoff/shutdown skips WM_DESTROY. If Hush comes back at login it shows the
            // mute itself; otherwise lift it so the mic isn't silently dead next session.
            if (wp && !AutostartEnabled()) ReleaseMute();
            return 0;
        case WM_DESTROY:
            if (g_settingsHwnd) DestroyWindow(g_settingsHwnd);
            StopInput();  // no more events from here on
            if (!g_updating) ReleaseMute();  // an update restart keeps the mic as it is
            if (g_devices) g_devices->UnregisterEndpointNotificationCallback(&g_deviceWatcher);
            VoiceStop();
            UnwatchEndpoints();
            Shell_NotifyIconW(NIM_DELETE, &g_nid);
            DestroyWindow(g_overlay);
            PostQuitMessage(0);
            return 0;
    }
    if (msg == g_msgTaskbarCreated && msg) {  // Explorer restarted
        AddTray();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    // The elevated helper only edits the task; it must not trip over the running instance.
    int taskRc = TaskCommandMain();
    if (taskRc >= 0) return taskRc;

    // Started by the updater: the old instance is on its way out and still holds the single-instance mutex.
    const wchar_t* cmdline = GetCommandLineW();
    const wchar_t* upd = wcsstr(cmdline, L"--updated ");
    if (upd) {
        g_updatedLaunch = true;
        if (HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)_wtoi(upd + 10))) {
            WaitForSingleObject(h, 10000);
            CloseHandle(h);
        }
    }
    CreateMutexW(nullptr, TRUE, L"Local\\" HUSH_NAME L".SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    RemoveFile(ExePath() + L".new");  // a download that never got installed: it is fetched and checked again anyway

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&g_devices));

    bool firstRun = !LoadSettings();
    if (firstRun) SaveSettings();
    if (kDev) g_cfg.sounds = 0;  // a dev instance sees the real button presses; it stays silent
    if (!kDev) MigrateAutostart();

    if (wcsstr(GetCommandLineW(), L"--debug")) {
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        lstrcpyW(wcsrchr(path, L'\\') + 1, L"Hush.log");
        g_log = _wfsopen(path, g_updatedLaunch ? L"a, ccs=UTF-8" : L"w, ccs=UTF-8", _SH_DENYWR);  // readable while running
        Log(L"start: elevated=%d mode=%lu bind=%lu/%lu scope=%lu", IsElevated(), g_cfg.mode,
            g_cfg.bindKind, g_cfg.bindCode, g_cfg.scope);
    }

    LoadTheme(g_cfg.soundTheme);
    g_userMute = LoadWav(g_cfg.muteSound);  // a missing file just falls back to the built-in sound
    g_userUnmute = LoadWav(g_cfg.unmuteSound);
    int iconSize = GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem());
    g_iconLive = LoadTrayIcon(2, iconSize);
    g_iconMuted = LoadTrayIcon(3, iconSize);
    g_iconNone = LoadTrayIcon(4, iconSize);

    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = HUSH_NAME L"Wnd";
    RegisterClassExW(&wc);
    // Hidden top-level window: receives raw input, tray callbacks and timers.
    g_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, kAppName, WS_POPUP, 0, 0, 0, 0,
                             nullptr, nullptr, inst, nullptr);
    if (!g_hwnd) return 1;
    InitDarkMenus(g_hwnd);
    g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW oc = {sizeof(oc)};
    oc.lpfnWndProc = DefWindowProcW;
    oc.hInstance = inst;
    oc.lpszClassName = HUSH_NAME L"Overlay";
    RegisterClassExW(&oc);
    g_overlay = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                oc.lpszClassName, L"Hush indicator", WS_POPUP, 0, 0, 0, 0,
                                nullptr, nullptr, inst, nullptr);
    // Keep the badge out of screenshots, OBS and Discord screen share.
    SetWindowDisplayAffinity(g_overlay, WDA_EXCLUDEFROMCAPTURE);

    WatchEndpoints();
    if (g_devices) g_devices->RegisterEndpointNotificationCallback(&g_deviceWatcher);

    ReadState();
    // After an update the old instance left a mute it made in place: it is still Hush's to lift on exit.
    if (g_updatedLaunch && wcsstr(cmdline, L"--muteowned") && g_muted && !g_noMic) g_muteOwned = true;
    if (!kDev) AddTray();
    if (!StartInput(inst)) return 1;
    RegisterForBinding();
    if (g_cfg.mode == MODE_PTT) SetMute(true, false);  // quietly: no chirp at every login
    else UpdateOverlay(false);
    if (firstRun)
        Notify(L"Hush is running", BindName() + L" toggles your microphone. Right-click the tray icon for options.");

    CleanOldExe(g_updatedLaunch);  // the previous exe of an update (a leftover from an interrupted one, too)
    if (g_updatedLaunch) {
        const std::wstring tag = L"v" HUSH_VERSION_STRING;
        Log(L"update: now running %s (mic muted=%d owned=%d)", tag.c_str(), g_muted, g_muteOwned);
        Notify(L"Hush updated", L"Hush updated to " + tag);
        Log(L"update: toast shown: Hush updated to %s", tag.c_str());
        RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, L"UpdateNotified", REG_SZ, tag.c_str(), (DWORD)((tag.size() + 1) * sizeof(wchar_t)));
    }

    ScheduleFirstUpdateCheck();  // no-op when the setting is off

    if (kDev && wcsstr(GetCommandLineW(), L"--settings")) OpenSettings();  // the dev build has no tray

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (g_settingsHwnd && IsDialogMessageW(g_settingsHwnd, &m)) continue;  // Tab, Esc and mnemonics
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }

    g_watched.clear();
    g_watchedDevs.clear();
    g_devices.Reset();
    CoUninitialize();
    return 0;
}

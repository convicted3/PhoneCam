// PhoneCam for Windows: connects to the phone, shows a preview and feeds the "PhoneCam" virtual webcam.
#define WIN32_LEAN_AND_MEAN
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <thread>
#include <cmath>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../core/phonecam_client.h"
#include "../core/qr.h"
#include "../core/web_link.h"
#include "../core/i18n.h"
#include "../core/overlay.h"
#include "../core/motion.h"
#include "../core/gpu_fruc.h"

using namespace phonecam;

namespace {

enum : int {
    IDC_WIFI = 100, IDC_USB, IDC_IP, IDC_FIND, IDC_CAMERA, IDC_RES, IDC_FPS, IDC_QUALITY,
    IDC_MIRROR, IDC_ROT, IDC_TORCH, IDC_ZOOM, IDC_CONNECT, IDC_VCAM, IDC_INSTALL, IDC_UNINSTALL,
    IDC_STATUS, IDC_VCAMSTATE, IDC_AF, IDC_HS, IDC_THEME, IDC_WARN, IDC_ORIENT, IDC_GEAR, IDC_WARN2, IDC_VCAMHINT, IDC_TG, IDC_STAB, IDC_INTERP, IDC_GENX,
    // settings window
    IDS_EV = 130, IDS_EV_VAL, IDS_WB, IDS_EDGE, IDS_NR, IDS_AELOCK, IDS_AWBLOCK,
    IDS_BRI, IDS_BRI_VAL, IDS_CON, IDS_CON_VAL, IDS_SAT, IDS_SAT_VAL, IDS_GAM, IDS_GAM_VAL, IDS_SHP, IDS_SHP_VAL,
    IDS_RESET, IDS_DONE, IDS_TMP, IDS_TMP_VAL, IDS_AUTOBRI, IDS_VCAM_STATE, IDS_VCAM_BTN, IDS_VCAM_PROG, IDS_LANG,
};
constexpr UINT WM_APP_FRAME = WM_APP + 1;
constexpr UINT WM_APP_STATUS = WM_APP + 2;
constexpr UINT WM_APP_FOUND = WM_APP + 3;
constexpr UINT WM_APP_CAPS = WM_APP + 4;
constexpr UINT WM_APP_ORIENT = WM_APP + 5;
constexpr UINT WM_APP_CTRL = WM_APP + 6;
constexpr UINT WM_APP_VCAMDONE = WM_APP + 7;
constexpr UINT WM_APP_TRAY = WM_APP + 8;
constexpr UINT ID_TRAY_OPEN = 40001, ID_TRAY_SETTINGS = 40002, ID_TRAY_EXIT = 40003, ID_TRAY_BATTERY = 40004;
void SetBattery(int pct, bool charging);

const wchar_t* kVcamClsid = L"{BCCAFE7B-72EE-4201-B71A-72A05420E24D}";

struct Res { int w, h; const wchar_t* name; };
const Res kRes[] = {{640, 480, L"640 × 480"}, {1280, 720, L"1280 × 720 (HD)"}, {1920, 1080, L"1920 × 1080 (Full HD)"}};
const int kFps[] = {15, 24, 30, 60};
struct Quality { int kbps; const wchar_t* name; };
const Quality kQuality[] = {{2000, TRW(L"Низкое (2 Мбит/с)")}, {4000, TRW(L"Среднее (4 Мбит/с)")},
                            {8000, TRW(L"Высокое (8 Мбит/с)")}, {16000, TRW(L"Максимум (16 Мбит/с)")}};

// softcam sender API (loaded at runtime from PhoneCamVirtual64.dll)
using scCreateCamera_t = void*(__cdecl*)(int, int, float);
using scDeleteCamera_t = void(__cdecl*)(void*);
using scSendFrame_t = void(__cdecl*)(void*, const void*);
using scIsConnected_t = bool(__cdecl*)(void*);

phonecam::Overlays g_ovl;  // pictures drawn into the video

struct App {
    HINSTANCE inst{};
    HWND wnd{};
    HFONT font{}, bold{}, big{};
    float dpi = 1.f;
    HWND h[64]{};
    bool chk[64]{};          // check state of our owner-drawn check boxes / radio buttons
    int kind[64]{};          // 0 = none, 1 = button, 2 = primary button, 3 = check, 4 = radio, 5 = icon button
    bool dark = true;
    HFONT title{}, symbol{};
    HICON logo{};
    HBRUSH br_bg{}, br_panel{}, br_input{};
    RECT ip_field{};
    HWND tooltip{};
    HWND make_parent{};     // parent for Make(); defaults to the main window
    HWND settings{};        // image settings window (null when closed)
    // phone camera controls
    int ev10 = 0;           // exposure compensation x10 (EV)
    int wb = 1, edge = -1, nr = -1;
    bool ae_lock = false, awb_lock = false;
    ImageAdjust adj;
    bool auto_bri = false;
    std::atomic<bool> stab{false};     // stabilisation (PC side)
    std::atomic<bool> interp{false};   // frame generation (PC side)
    std::atomic<int> gen_mult{2};      // x2 / x3 / x4
    std::mutex gen_mu;
    std::wstring gen_info;             // what generates the frames (GPU / CPU), for the status line
    int vcam_fps = 30;                 // virtual camera frame rate, chosen when connecting
    std::atomic<int> out_frames{0}, gen_frames{0};   // counters for the status line
    std::atomic<int> stab_points{0};
    std::atomic<float> stab_shift{0};
    DWORD stat_t0 = 0;
    std::string wanted_side = "back";
    bool phone_found = false;   // the phone app answered a capability query
    // Telegram / browser mode
    std::string tg_code;        // pairing code (8 chars, no dash)
    std::wstring saved_ip;      // IP text while the field shows the code
    HWND ip_label{};
    bool tray_added = false;
    bool restart = false;         // relaunch after the message loop (language change)
    RECT battery_rc{};
    int battery = -1;             // phone battery %, -1 = unknown
    bool charging = false;
    bool bat_warned15 = false, bat_warned5 = false;
    bool tray_hint_shown = false;
    UINT taskbar_created = 0;   // Explorer restarted -> re-add the tray icon
    // virtual camera install / uninstall animation
    bool vcam_busy = false;
    bool vcam_installing = false;
    float vcam_fade = 1.0f;     // action button opacity 0..1
    int vcam_fade_dir = 0;      // -1 fading out, +1 fading in
    int vcam_blink = 0;         // remaining highlight blinks of the install button
    bool vcam_hl = false;
    std::wstring vcam_result;
    std::atomic<bool> portrait{false};   // video orientation reported by the phone
    int base_w = 1280, base_h = 720, base_fps = 30;
    RECT preview_rc{};

    Client client;
    std::atomic<bool> connected{false};
    std::wstring status = TRW(L"Не подключено");
    State state = State::Idle;

    // preview buffer
    std::mutex pmu;
    std::vector<uint8_t> pbuf;
    int pw = 0, ph = 0;
    int src_w = 0, src_h = 0;
    // picture overlays (edited on the preview)
    int ov_sel = -1;                 // selected layer
    int ov_drag = 0;                 // 0 none, 1 move, 2 scale, 3 rotate
    POINT ov_p0{};                   // mouse at drag start
    double ov_cx0 = 0, ov_cy0 = 0, ov_size0 = 0, ov_rot0 = 0;
    double ov_guide_x = -1, ov_guide_y = -1;  // snap guide lines while dragging (frame pixels), -1 = none
    std::atomic<bool> frame_pending{false};
    DWORD last_preview = 0;

    // virtual cam
    HMODULE vdll{};
    scCreateCamera_t scCreate{};
    scDeleteCamera_t scDelete{};
    scSendFrame_t scSend{};
    scIsConnected_t scIsConn{};
    std::mutex vmu;
    void* vcam = nullptr;
    int vw = 0, vh = 0, vfps = 0;
    std::atomic<bool> vcam_enabled{true};
    std::vector<uint8_t> vbuf;

    std::vector<FoundPhone> found;
    std::vector<CamCaps> caps;          // what the phone said its cameras can do (empty = unknown)
    std::string caps_host;
    int wanted_fps = 30;                // fps the user picked, kept even if the list is temporarily shorter
    std::atomic<bool> caps_busy{false};
    std::wstring ini;
} g;

int S(int v) { return (int)std::lround(v * g.dpi); }

std::wstring W(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
std::string U8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring ExeDir() {
    wchar_t b[MAX_PATH];
    GetModuleFileNameW(nullptr, b, MAX_PATH);
    std::wstring s = b;
    return s.substr(0, s.find_last_of(L"\\/") + 1);
}

std::wstring GetText(HWND w) {
    int n = GetWindowTextLengthW(w);
    std::wstring s(n, 0);
    GetWindowTextW(w, &s[0], n + 1);
    return s;
}

// ---------- settings ----------
int IniInt(const wchar_t* k, int def) { return GetPrivateProfileIntW(L"phonecam", k, def, g.ini.c_str()); }
void IniSet(const wchar_t* k, const std::wstring& v) { WritePrivateProfileStringW(L"phonecam", k, v.c_str(), g.ini.c_str()); }

bool Checked(int id) { return g.chk[id - 100]; }
void SetCheck(int id, bool v) {
    g.chk[id - 100] = v;
    if (g.h[id - 100]) InvalidateRect(g.h[id - 100], nullptr, FALSE);
}

void RefreshCameraList();
std::string SelectedSide();

void LoadImageSettings() {
    g.ev10 = IniInt(L"ev10", 0);
    g.wb = IniInt(L"wb", 1);
    g.edge = IniInt(L"edge", -1);
    g.nr = IniInt(L"nr", -1);
    g.ae_lock = IniInt(L"aelock", 0) != 0;
    g.awb_lock = IniInt(L"awblock", 0) != 0;
    g.adj.brightness = IniInt(L"bri", 0);
    g.adj.contrast = IniInt(L"con", 0);
    g.adj.saturation = IniInt(L"sat", 0);
    g.adj.gamma = IniInt(L"gam", 100);
    g.adj.sharpness = IniInt(L"shp", 0);
    g.adj.temperature = IniInt(L"tmp", 0);
    g.auto_bri = IniInt(L"autobri", 0) != 0;
    g.stab = IniInt(L"stab", 0) != 0;
    g.interp = IniInt(L"interp", 0) != 0;
    g.gen_mult = std::min(4, std::max(2, IniInt(L"genx", 2)));
}

void SaveImageSettings() {
    IniSet(L"ev10", std::to_wstring(g.ev10));
    IniSet(L"wb", std::to_wstring(g.wb));
    IniSet(L"edge", std::to_wstring(g.edge));
    IniSet(L"nr", std::to_wstring(g.nr));
    IniSet(L"aelock", g.ae_lock ? L"1" : L"0");
    IniSet(L"awblock", g.awb_lock ? L"1" : L"0");
    IniSet(L"bri", std::to_wstring(g.adj.brightness));
    IniSet(L"con", std::to_wstring(g.adj.contrast));
    IniSet(L"sat", std::to_wstring(g.adj.saturation));
    IniSet(L"gam", std::to_wstring(g.adj.gamma));
    IniSet(L"shp", std::to_wstring(g.adj.sharpness));
    IniSet(L"tmp", std::to_wstring(g.adj.temperature));
    IniSet(L"autobri", g.auto_bri ? L"1" : L"0");
    IniSet(L"stab", g.stab ? L"1" : L"0");
    IniSet(L"interp", g.interp ? L"1" : L"0");
    IniSet(L"genx", std::to_wstring(g.gen_mult.load()));
}

// Camera control lines for the phone (sent on connect and whenever something changes).
std::vector<std::string> CameraCommands() {
    char b[64];
    std::vector<std::string> v;
    snprintf(b, sizeof b, "EV %.1f", g.ev10 / 10.0);
    v.push_back(b);
    v.push_back("WB " + std::to_string(g.wb));
    v.push_back("EDGE " + std::to_string(g.edge));
    v.push_back("NR " + std::to_string(g.nr));
    v.push_back(std::string("AELOCK ") + (g.ae_lock ? "1" : "0"));
    v.push_back(std::string("AWBLOCK ") + (g.awb_lock ? "1" : "0"));
    return v;
}

void LoadSettings() {
    LoadImageSettings();
    SetCheck(IDS_AUTOBRI, g.auto_bri);
    SetCheck(IDC_STAB, g.stab);
    SetCheck(IDC_INTERP, g.interp);
    SendMessageW(g.h[IDC_GENX - 100], CB_SETCURSEL, g.gen_mult - 2, 0);
    wchar_t ip[64];
    GetPrivateProfileStringW(L"phonecam", L"ip", L"", ip, 64, g.ini.c_str());
    SetWindowTextW(g.h[IDC_IP - 100], ip);
    bool usb = IniInt(L"usb", 0) != 0;
    bool tg = IniInt(L"tg", 0) != 0;
    SetCheck(IDC_WIFI, !usb && !tg);
    SetCheck(IDC_USB, usb && !tg);
    SetCheck(IDC_TG, tg);
    {
        wchar_t code[16];
        GetPrivateProfileStringW(L"phonecam", L"tgcode", L"", code, 16, g.ini.c_str());
        g.tg_code = NormalizePairCode(U8(code));
        if (g.tg_code.empty()) {
            g.tg_code = NewPairCode();
            IniSet(L"tgcode", W(g.tg_code));
        }
    }
    {
        wchar_t side[16];
        GetPrivateProfileStringW(L"phonecam", L"camside", L"", side, 16, g.ini.c_str());
        // older settings stored an index: 0 = back, 1 = front
        g.wanted_side = side[0] ? U8(side) : (IniInt(L"camera", 0) == 1 ? "front" : "back");
        RefreshCameraList();
    }
    SendMessageW(g.h[IDC_RES - 100], CB_SETCURSEL, IniInt(L"res", 1), 0);
    g.wanted_fps = IniInt(L"fpsv", 30);
    SendMessageW(g.h[IDC_QUALITY - 100], CB_SETCURSEL, IniInt(L"quality", 2), 0);
    SetCheck(IDC_MIRROR, IniInt(L"mirror", 0));
    SetCheck(IDC_HS, IniInt(L"hs", 0));
    SetCheck(IDC_ROT, IniInt(L"rot180", 0));
}

int Sel(int id) { int s = (int)SendMessageW(g.h[id - 100], CB_GETCURSEL, 0, 0); return s < 0 ? 0 : s; }

void SaveSettings() {
    IniSet(L"ip", Checked(IDC_TG) ? g.saved_ip : GetText(g.h[IDC_IP - 100]));
    IniSet(L"usb", Checked(IDC_USB) ? L"1" : L"0");
    IniSet(L"tg", Checked(IDC_TG) ? L"1" : L"0");
    IniSet(L"tgcode", W(g.tg_code));
    IniSet(L"camside", W(SelectedSide()));
    IniSet(L"res", std::to_wstring(Sel(IDC_RES)));
    IniSet(L"fpsv", std::to_wstring(g.wanted_fps));
    IniSet(L"quality", std::to_wstring(Sel(IDC_QUALITY)));
    IniSet(L"mirror", Checked(IDC_MIRROR) ? L"1" : L"0");
    IniSet(L"hs", Checked(IDC_HS) ? L"1" : L"0");
    IniSet(L"rot180", Checked(IDC_ROT) ? L"1" : L"0");
}

// ---------- virtual camera ----------
bool VcamRegistered() {
    std::wstring key = std::wstring(L"CLSID\\") + kVcamClsid + L"\\InprocServer32";
    HKEY k;
    if (RegOpenKeyExW(HKEY_CLASSES_ROOT, key.c_str(), 0, KEY_READ, &k) == ERROR_SUCCESS) {
        RegCloseKey(k);
        return true;
    }
    return false;
}

void UpdateVcamUi() {
    bool reg = VcamRegistered();
    if (g.h[IDC_VCAMHINT - 100]) ShowWindow(g.h[IDC_VCAMHINT - 100], reg ? SW_HIDE : SW_SHOW);
    if (HWND st = g.h[IDS_VCAM_STATE - 100]) {
        std::wstring t = !g.vcam_result.empty() ? g.vcam_result
            : reg ? TRW(L"Вебка «PhoneCam» установлена. Выбирай её в Discord, Zoom, Telegram, OBS и т.д. - картинка идёт, пока программа подключена к телефону.")
                  : TRW(L"Вебка не установлена. Установи её, чтобы телефон появился как камера в Discord, Zoom и других программах.");
        SetWindowTextW(st, t.c_str());
    }
    if (HWND b = g.h[IDS_VCAM_BTN - 100]) {
        if (!g.vcam_busy) SetWindowTextW(b, reg ? TRW(L"Удалить вебку") : TRW(L"Установить вебку"));
        g.kind[IDS_VCAM_BTN - 100] = reg ? 1 : 2;   // install is the primary action
        InvalidateRect(b, nullptr, FALSE);
    }
}

bool LoadVcamDll() {
    if (g.vdll) return true;
    g.vdll = LoadLibraryW((ExeDir() + L"PhoneCamVirtual64.dll").c_str());
    if (!g.vdll) return false;
    g.scCreate = (scCreateCamera_t)GetProcAddress(g.vdll, "scCreateCamera");
    g.scDelete = (scDeleteCamera_t)GetProcAddress(g.vdll, "scDeleteCamera");
    g.scSend = (scSendFrame_t)GetProcAddress(g.vdll, "scSendFrame");
    g.scIsConn = (scIsConnected_t)GetProcAddress(g.vdll, "scIsConnected");
    return g.scCreate && g.scDelete && g.scSend;
}

void VcamOpen(int w, int h, int fps) {
    std::lock_guard<std::mutex> lk(g.vmu);
    if (g.vcam && g.vw == w && g.vh == h && g.vfps == fps) return;
    if (g.vcam) { g.scDelete(g.vcam); g.vcam = nullptr; }
    if (!LoadVcamDll()) return;
    g.vcam = g.scCreate(w, h, (float)fps);
    g.vw = w;
    g.vh = h;
    g.vfps = fps;
    g.vbuf.assign((size_t)w * h * 3, 0);
}

void VcamClose() {
    std::lock_guard<std::mutex> lk(g.vmu);
    if (g.vcam) { g.scDelete(g.vcam); g.vcam = nullptr; }
}

bool RunElevated(const std::wstring& args) {
    SHELLEXECUTEINFOW sei{sizeof sei};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.hwnd = g.settings ? g.settings : g.wnd;
    sei.lpVerb = L"runas";
    sei.lpFile = L"cmd.exe";
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) return false;
    WaitForSingleObject(sei.hProcess, 30000);
    DWORD code = 1;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    return code == 0;
}

struct VcamJob { bool install; HWND notify; };

DWORD WINAPI VcamThread(LPVOID arg) {
    std::unique_ptr<VcamJob> job((VcamJob*)arg);
    std::wstring d = ExeDir();
    std::wstring a64 = d + L"PhoneCamVirtual64.dll", a32 = d + L"PhoneCamVirtual32.dll";
    int result = 0;  // 1 ok, 0 failed, 2 dll missing
    if (GetFileAttributesW(a64.c_str()) == INVALID_FILE_ATTRIBUTES) {
        result = 2;
    } else {
        std::wstring u = job->install ? L"" : L"/u ";
        std::wstring args = L"/c regsvr32 /s " + u + L"\"" + a64 + L"\"";
        if (GetFileAttributesW(a32.c_str()) != INVALID_FILE_ATTRIBUTES)
            args += L" && %SystemRoot%\\SysWOW64\\regsvr32.exe /s " + u + L"\"" + a32 + L"\"";
        result = RunElevated(args) ? 1 : 0;
    }
    Sleep(400);  // let the progress bar be seen even when it's instant
    PostMessageW(job->notify, WM_APP_VCAMDONE, job->install ? 1 : 0, result);
    return 0;
}

void StartVcamJob() {
    if (g.vcam_busy) return;
    g.vcam_busy = true;
    g.vcam_installing = !VcamRegistered();
    g.vcam_result.clear();
    if (!g.vcam_installing) VcamClose();
    g.vcam_fade_dir = -1;  // fade the button out; the progress bar takes over when it's gone
    SetTimer(g.settings, 1, 16, nullptr);
}

void OnVcamDone(bool install, int result) {
    g.vcam_busy = false;
    g.vcam_result = result == 2 ? TRW(L"Рядом с программой нет PhoneCamVirtual64.dll - переложи все файлы PhoneCam в одну папку.")
                  : result == 0 ? (install ? TRW(L"Не получилось установить: нужны права администратора (нажми «Да» в окне Windows).")
                                           : TRW(L"Не получилось удалить: нужны права администратора."))
                  : install ? TRW(L"Готово! Вебка «PhoneCam» установлена. Если Discord/Zoom были открыты - перезапусти их.")
                            : TRW(L"Вебка «PhoneCam» удалена из системы.");
    if (g.settings) {
        ShowWindow(g.h[IDS_VCAM_PROG - 100], SW_HIDE);
        ShowWindow(g.h[IDS_VCAM_BTN - 100], SW_SHOW);
        g.vcam_fade = 0;
        g.vcam_fade_dir = 1;
        SetTimer(g.settings, 1, 16, nullptr);
    }
    UpdateVcamUi();
}

// ---------- streaming ----------
// Conversion (vcam + preview) runs on its own thread so the network/decoder thread never waits for it.
// Only the newest frame matters: if conversion falls behind, older frames are simply skipped.
struct SrcFrame {
    std::vector<uint8_t> nv12;
    int w = 0, h = 0;
    double t = 0;       // capture time on the phone (s), or arrival time when unknown
    double arrive = 0;  // arrival time on this PC (s)
};
struct FrameSlot {
    std::mutex mu;
    std::condition_variable cv;
    std::vector<SrcFrame> q;     // waiting frames, oldest first
    std::vector<SrcFrame> spare; // recycled buffers
    bool quit = false;
    std::thread worker;
} g_slot;

// One more status line about stabilisation / frame generation while streaming.
std::wstring GenStatus() {
    std::wstring s;
    DWORD now = GetTickCount();
    double sec = g.stat_t0 ? (now - g.stat_t0) / 1000.0 : 0;
    g.stat_t0 = now;
    int outs = g.out_frames.exchange(0), gens = g.gen_frames.exchange(0);
    wchar_t b[200];
    if (sec > 0.2) {
        swprintf(b, 200, TRW(L"\nВебка получает %.0f к/с"), outs / sec);
        s += b;
        if (g.interp) {
            std::wstring info;
            { std::lock_guard<std::mutex> lk(g.gen_mu); info = g.gen_info; }
            swprintf(b, 200, TRW(L", из них сгенерировано %.0f (x%d, %ls)"), gens / sec, g.gen_mult.load(), info.c_str());
            s += b;
        }
    }
    if (g.stab) {
        swprintf(b, 200, TRW(L"\nСтабилизация: точек %d, поправка %.0f пикс."), g.stab_points.load(), g.stab_shift.load());
        s += b;
    }
    int want = g.interp ? std::min(240, g.base_fps * g.gen_mult) : g.base_fps;
    if (g.vcam && want != g.vcam_fps)
        s += std::wstring(L"\n") + TRW(L"Чтобы вебка выдавала новую частоту кадров, переподключись");
    return s;
}

void SetGenInfo(const std::wstring& s) {
    std::lock_guard<std::mutex> lk(g.gen_mu);
    g.gen_info = s;
}

double NowSec() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return v; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}

void ConvertFrame(const Frame& f) {
    // Vertical video: the virtual camera switches to the rotated size, so nothing is stretched or padded.
    bool portrait = f.height > f.width;
    if (portrait != g.portrait) {
        g.portrait = portrait;
        PostMessageW(g.wnd, WM_APP_ORIENT, 0, 0);
    }
    if (g.vcam_enabled && g.connected) {
        int want_w = portrait ? g.base_h : g.base_w, want_h = portrait ? g.base_w : g.base_h;
        // the frame rate is chosen when connecting and never changed while streaming: re-creating the camera with
        // another rate makes Discord and others drop it
        if (g.vw != want_w || g.vh != want_h) VcamOpen(want_w, want_h, g.vcam_fps);
        std::lock_guard<std::mutex> lk(g.vmu);
        if (g.vcam) {
            // uniform scale; if the aspect ratio differs (e.g. 4:3 camera) the edges are cropped, never stretched
            Nv12ToBgr24(f, g.vbuf.data(), g.vw, g.vh, std::min(f.width, f.height) >= 720);
            g.scSend(g.vcam, g.vbuf.data());
        }
    }
    DWORD now = GetTickCount();
    // up to ~60 fps preview; frame_pending skips frames while the UI is still drawing the previous one
    if (now - g.last_preview < 14 || g.frame_pending || !IsWindowVisible(g.wnd) || IsIconic(g.wnd)) return;
    g.last_preview = now;
    RECT r = g.preview_rc;
    int aw = r.right - r.left, ah = r.bottom - r.top;
    if (aw <= 0 || ah <= 0) return;
    int w = aw, h = (int)((int64_t)aw * f.height / f.width);
    if (h > ah) { h = ah; w = (int)((int64_t)ah * f.width / f.height); }
    w &= ~3;
    if (w <= 0 || h <= 0) return;
    {
        std::lock_guard<std::mutex> lk(g.pmu);
        g.pbuf.resize((size_t)w * h * 4);
        Nv12ToBgra(f, g.pbuf.data(), w, h, std::min(f.width, f.height) >= 720);
        g.pw = w;
        g.ph = h;
        g.src_w = f.width;
        g.src_h = f.height;
    }
    g.frame_pending = true;
    PostMessageW(g.wnd, WM_APP_FRAME, 0, 0);
}

// Draws the overlays and hands the picture to the virtual camera and the preview.
void Output(std::vector<uint8_t>& buf, int w, int h) {
    g.out_frames++;
    if (g_ovl.AnyVisible())
        g_ovl.Compose(buf.data(), w, buf.data() + (size_t)w * h, w, w, h, (int64_t)GetTickCount64());
    Frame f;
    f.width = w;
    f.height = h;
    f.y = buf.data();
    f.uv = buf.data() + (size_t)w * h;
    f.y_stride = w;
    f.uv_stride = w;
    ConvertFrame(f);
}

void Recycle(SrcFrame&& f) {
    std::lock_guard<std::mutex> lk(g_slot.mu);
    g_slot.spare.push_back(std::move(f));
}

// Creates the frame generator: the NVIDIA one when its library is there and works, otherwise the CPU one.
std::unique_ptr<FrameGen> MakeGen(int w, int h, int mult) {
    std::wstring info;
    if (GpuFrameGen::LibraryPresent()) {
        auto gpu = std::make_unique<GpuFrameGen>();
        std::string err;
        if (gpu->Init(w, h, mult, err)) {
            SetGenInfo(TRW(L"видеокарта NVIDIA"));
            return gpu;
        }
        info = std::wstring(TRW(L"процессор (видеокарта: ")) + W(err) + L")";
    } else {
        info = TRW(L"процессор");
    }
    SetGenInfo(info);
    return std::make_unique<FrameInterpolator>();
}

void ConvertLoop() {
    Stabilizer stab;
    std::unique_ptr<FrameGen> gen;
    int gen_w = 0, gen_h = 0, gen_mult = 0;
    bool stab_on = false, gen_on = false;
    double last_t = -1;
    std::vector<uint8_t> out;
    // Frame generation: the picture for clock time T shows the source time T - delay. delay follows how late frames
    // arrive (network jitter) plus one frame interval, so the frame after that moment is always already here.
    // Frames wait in `pending` until the picture time reaches them. The clock runs at (source rate) x multiplier.
    std::vector<SrcFrame> pending;
    double lag_max = 0, delay = 0, interval = 1.0 / 30, next_tick = 0;
    bool timing_ok = false;
    auto drop_pending = [&] {
        for (auto& p : pending) Recycle(std::move(p));
        pending.clear();
        timing_ok = false;
    };
    for (;;) {
        SrcFrame src;
        bool have = false;
        const bool ticking = gen_on && ((gen && gen->HasFrame()) || !pending.empty());
        {
            std::unique_lock<std::mutex> lk(g_slot.mu);
            if (ticking) {
                double wait = next_tick - NowSec();
                if (wait > 0 && g_slot.q.empty() && !g_slot.quit)
                    g_slot.cv.wait_for(lk, std::chrono::microseconds((int64_t)(wait * 1e6) + 1));
            } else {
                g_slot.cv.wait(lk, [] { return !g_slot.q.empty() || g_slot.quit; });
            }
            if (g_slot.quit) return;
            if (!g_slot.q.empty()) {
                if (!g.interp) {  // without frame generation only the newest frame matters
                    while (g_slot.q.size() > 1) {
                        g_slot.spare.push_back(std::move(g_slot.q.front()));
                        g_slot.q.erase(g_slot.q.begin());
                    }
                }
                src = std::move(g_slot.q.front());
                g_slot.q.erase(g_slot.q.begin());
                have = true;
            }
        }
        // settings switched on the fly
        if (g.stab != stab_on) { stab_on = g.stab; stab.Reset(); }
        if (g.interp != gen_on || (gen_on && g.gen_mult != gen_mult)) {
            gen_on = g.interp;
            gen.reset();  // made again for the next frame
            drop_pending();
            if (!gen_on) SetGenInfo(L"");
        }

        if (have) {
            const int w = src.w, h = src.h;
            double dt = last_t >= 0 ? src.t - last_t : 0;
            bool jump = last_t < 0 || dt < -0.5 || dt > 1;  // new stream, reconnect, clock jump
            if (!jump && dt <= 0.001) {  // same / out-of-order time stamp: assume the usual interval
                src.t = last_t + interval;
                dt = interval;
            }
            last_t = src.t;
            if (stab_on) {
                stab.Process(src.nv12.data(), w, h, jump ? 1.0 / 30 : dt);
                g.stab_points = stab.meas_inliers;
                g.stab_shift = (float)std::hypot(stab.corr_tx, stab.corr_ty);
            }
            if (!gen_on) {
                Output(src.nv12, w, h);
                Recycle(std::move(src));
            } else {
                if (!gen || w != gen_w || h != gen_h) {
                    gen_mult = g.gen_mult;
                    gen = MakeGen(w, h, gen_mult);
                    gen_w = w;
                    gen_h = h;
                    drop_pending();
                } else if (jump) {
                    gen->Reset();
                    drop_pending();
                }
                if (!jump) interval += (std::min(dt, 0.2) - interval) * 0.1;
                double lag = src.arrive - src.t;  // includes the clock difference, only its changes matter
                if (!timing_ok) {
                    lag_max = lag;
                    delay = lag + interval + 0.004;
                    next_tick = NowSec();
                    timing_ok = true;
                } else {
                    lag_max = std::max(lag, lag_max - 0.0002);  // slowly forgets a late frame
                    double want = lag_max + interval + 0.004;
                    if (want > delay + 0.15 || want < delay - 0.3) delay = want;  // something changed a lot
                    else if (want > delay) delay += (want - delay) * 0.25;         // late: catch up quickly
                    else delay += (want - delay) * 0.02;                           // early: shrink gently
                }
                pending.push_back(std::move(src));
                while (pending.size() > 6) { Recycle(std::move(pending.front())); pending.erase(pending.begin()); }
            }
        }
        // frame generation: one picture per tick
        if (gen_on && gen && (gen->HasFrame() || !pending.empty())) {
            const double rate = std::min(240.0, std::max(10.0, gen_mult / interval));
            double now = NowSec();
            if (now + 0.0005 >= next_tick) {
                if (now - next_tick > 0.05) next_tick = now;  // fell behind (slow PC / pause): don't try to catch up
                next_tick += 1.0 / rate;
                const double t = now - delay;
                // move on to the next pair of frames once the picture time has passed the newer one
                while (!pending.empty() && (!gen->HasFrame() || t >= gen->T1())) {
                    SrcFrame& f = pending.front();
                    // the moments the next ticks will ask for between the current newest frame and this one
                    double want[8];
                    int n = 0;
                    for (int j = 0; j < 64 && n < gen_mult && n < 8; j++) {
                        double s = t + j / rate;
                        if (s >= f.t) break;
                        if (s > gen->T1()) want[n++] = s;
                    }
                    gen->Push(f.nv12.data(), f.w, f.h, f.t, want, n);
                    std::string err = gen->Error();
                    if (!err.empty()) {  // the GPU generator broke down: carry on with the CPU one
                        SetGenInfo(std::wstring(TRW(L"процессор (видеокарта: ")) + W(err) + L")");
                        gen = std::make_unique<FrameInterpolator>();
                        gen->Push(f.nv12.data(), f.w, f.h, f.t, want, n);
                    }
                    Recycle(std::move(f));
                    pending.erase(pending.begin());
                }
                out.resize((size_t)gen->Width() * gen->Height() * 3 / 2);
                if (gen->Render(t, out.data())) g.gen_frames++;
                Output(out, gen->Width(), gen->Height());
            }
        }
    }
}

void OnFrame(const Frame& f) {
    const double arrive = NowSec();
    std::lock_guard<std::mutex> lk(g_slot.mu);
    SrcFrame s;
    if (!g_slot.spare.empty()) { s = std::move(g_slot.spare.back()); g_slot.spare.pop_back(); }
    size_t ysz = (size_t)f.width * f.height;
    s.nv12.resize(ysz * 3 / 2);
    uint8_t* d = s.nv12.data();
    for (int y = 0; y < f.height; y++) memcpy(d + (size_t)y * f.width, f.y + (size_t)y * f.y_stride, f.width);
    uint8_t* duv = d + ysz;
    for (int y = 0; y < f.height / 2; y++) memcpy(duv + (size_t)y * f.width, f.uv + (size_t)y * f.uv_stride, f.width);
    s.w = f.width;
    s.h = f.height;
    s.arrive = arrive;
    s.t = f.pts_us ? f.pts_us / 1e6 : arrive;
    // the converter is far behind (slow PC): drop the oldest
    while (g_slot.q.size() >= 4) {
        g_slot.spare.push_back(std::move(g_slot.q.front()));
        g_slot.q.erase(g_slot.q.begin());
    }
    g_slot.q.push_back(std::move(s));
    while (g_slot.spare.size() > 4) g_slot.spare.pop_back();
    if (!g_slot.worker.joinable()) g_slot.worker = std::thread(ConvertLoop);
    g_slot.cv.notify_one();
}

void StopConverter() {
    {
        std::lock_guard<std::mutex> lk(g_slot.mu);
        g_slot.quit = true;
    }
    g_slot.cv.notify_one();
    if (g_slot.worker.joinable()) g_slot.worker.join();
}

void OnStatus(State s, const std::string& msg) {
    auto* p = new std::pair<State, std::wstring>(s, W(msg));
    PostMessageW(g.wnd, WM_APP_STATUS, 0, (LPARAM)p);
}

void RefreshFpsList();

// Camera settings are only usable once the phone answered (or while streaming).
void UpdateCameraSettingsEnabled() {
    bool idle = !g.connected;
    bool found = g.phone_found || g.connected;
    for (int id : {IDC_CAMERA, IDC_RES, IDC_FPS, IDC_QUALITY}) EnableWindow(g.h[id - 100], idle && g.phone_found);
    for (int id : {IDC_MIRROR, IDC_ROT, IDS_AUTOBRI}) EnableWindow(g.h[id - 100], found);
    if (idle) RefreshFpsList();  // also decides whether the high-speed box is available
    else EnableWindow(g.h[IDC_HS - 100], FALSE);
}

void SetControlsEnabled(bool idle) {
    for (int id : {IDC_WIFI, IDC_USB, IDC_TG, IDC_IP, IDC_FIND})
        EnableWindow(g.h[id - 100], idle && !(Checked(IDC_USB) && (id == IDC_IP || id == IDC_FIND)));
    UpdateCameraSettingsEnabled();
    EnableWindow(g.h[IDC_TORCH - 100], !idle);
    EnableWindow(g.h[IDC_ZOOM - 100], !idle);
    EnableWindow(g.h[IDC_AF - 100], !idle);
    EnableWindow(g.h[IDC_ORIENT - 100], !idle && !Checked(IDC_TG));  // the browser follows the phone's rotation itself
    InvalidateRect(g.wnd, &g.ip_field, FALSE);
    SetWindowTextW(g.h[IDC_CONNECT - 100], idle ? TRW(L"Подключить") : TRW(L"Отключить"));
}

int SelectedFps() {
    int i = (int)SendMessageW(g.h[IDC_FPS - 100], CB_GETCURSEL, 0, 0);
    if (i < 0) return g.wanted_fps;
    return (int)SendMessageW(g.h[IDC_FPS - 100], CB_GETITEMDATA, i, 0);
}

const char* kSides[] = {"back", "wide", "front"};

std::string SelectedSide() {
    int i = (int)SendMessageW(g.h[IDC_CAMERA - 100], CB_GETCURSEL, 0, 0);
    if (i < 0) return g.wanted_side;
    int k = (int)SendMessageW(g.h[IDC_CAMERA - 100], CB_GETITEMDATA, i, 0);
    return k >= 0 && k < 3 ? kSides[k] : "back";
}

// Front camera has no flash: the same control switches the phone screen to white (screen light).
void UpdateTorchLabel() {
    if (HWND t = g.h[IDC_TORCH - 100]) {
        SetWindowTextW(t, SelectedSide() == "front" ? TRW(L"Подсветка") : TRW(L"Фонарик"));
        InvalidateRect(t, nullptr, FALSE);
    }
}

// Camera list: "Широкоугольная" only appears when the phone said it has one.
void RefreshCameraList() {
    HWND cb = g.h[IDC_CAMERA - 100];
    bool wide = false;
    for (auto& c : g.caps) wide |= c.side == "wide";
    if (Checked(IDC_TG)) wide = true;  // the phone page uses it if the phone has one
    std::string keep = g.wanted_side;
    SendMessageW(cb, CB_RESETCONTENT, 0, 0);
    const wchar_t* names[] = {TRW(L"Основная (задняя)"), TRW(L"Широкоугольная"), TRW(L"Фронтальная")};
    int sel = 0;
    for (int k = 0; k < 3; k++) {
        if (k == 1 && !wide) continue;
        int idx = (int)SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)names[k]);
        SendMessageW(cb, CB_SETITEMDATA, idx, k);
        if (keep == kSides[k]) sel = idx;
    }
    SendMessageW(cb, CB_SETCURSEL, sel, 0);
    UpdateTorchLabel();
}

// Rebuild the FPS list from what the phone reported for the chosen camera + resolution.
void RefreshFpsList() {
    HWND cb = g.h[IDC_FPS - 100];
    const Res& r = kRes[Sel(IDC_RES)];
    const CamCaps* c = FindCaps(g.caps, SelectedSide(), r.w, r.h);
    int normal_max = c ? c->max_fps : 60;
    bool hs_ok = c ? (c->hs_fps >= 60 && c->max_fps < 60) : true;
    if (!g.connected) EnableWindow(g.h[IDC_HS - 100], hs_ok && g.phone_found);
    bool hs_on = hs_ok && Checked(IDC_HS);
    std::vector<int> list;
    for (int f : kFps)
        if (f <= normal_max || (f == 60 && hs_on)) list.push_back(f);
    if (list.empty()) list.push_back(normal_max);
    SendMessageW(cb, CB_RESETCONTENT, 0, 0);
    int sel = -1, best = -1;
    for (size_t i = 0; i < list.size(); i++) {
        std::wstring t = std::to_wstring(list[i]) + L" fps";
        if (list[i] == 60 && normal_max < 60) t += TRW(L" (скоростная)");
        int idx = (int)SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)t.c_str());
        SendMessageW(cb, CB_SETITEMDATA, idx, list[i]);
        if (list[i] == g.wanted_fps) sel = idx;
        if (list[i] <= g.wanted_fps) best = idx;
    }
    if (sel < 0) sel = best >= 0 ? best : 0;
    SendMessageW(cb, CB_SETCURSEL, sel, 0);
}

std::wstring CapsSummary() {
    const Res& r = kRes[Sel(IDC_RES)];
    const CamCaps* c = FindCaps(g.caps, SelectedSide(), r.w, r.h);
    if (!c) return L"";
    std::wstring s = TRW(L"Камера телефона в ") + std::to_wstring(c->w) + L"×" + std::to_wstring(c->h) + TRW(L": до ") +
                     std::to_wstring(c->max_fps) + TRW(L" к/с");
    if (c->max_fps < 60) s += c->hs_fps >= 60 ? TRW(L", 60 - через скоростную съёмку") : TRW(L", скоростной съёмки нет");
    return s;
}

struct CapsJob { std::string host; bool usb; };

DWORD WINAPI CapsThread(LPVOID arg) {
    std::unique_ptr<CapsJob> job((CapsJob*)arg);
    auto* res = new std::pair<std::string, std::vector<CamCaps>>();
    res->first = job->usb ? "usb" : job->host;
    std::string err;
    QueryCaps(job->host, kTcpPort, job->usb, res->second, err);
    PostMessageW(g.wnd, WM_APP_CAPS, 0, (LPARAM)res);
    return 0;
}

// Ask the phone (in the background) what its cameras can do.
void StartCapsQuery() {
    if (Checked(IDC_TG)) return;
    bool usb = Checked(IDC_USB);
    std::string host = U8(GetText(g.h[IDC_IP - 100]));
    while (!host.empty() && host.back() == ' ') host.pop_back();
    if (!usb && host.empty()) return;
    if (g.caps_busy.exchange(true)) return;
    auto* job = new CapsJob{host, usb};
    CloseHandle(CreateThread(nullptr, 0, CapsThread, job, 0, nullptr));
}

// What the QR code on the PC holds: a Telegram link that opens the bot's mini app with the code
// (or the plain web page, which also works in any phone browser).
std::string TgLink() {
    wchar_t bot[64];
    GetPrivateProfileStringW(L"phonecam", L"tgbot", W(kPhoneCamBot).c_str(), bot, 64, g.ini.c_str());
    return PairLink(g.tg_code, U8(bot));
}

std::wstring PrettyCode() { return W(g.tg_code.substr(0, 4) + "-" + g.tg_code.substr(4)); }

// Wi-Fi / USB / Telegram: what the address field and the buttons mean.
void ApplyMode() {
    bool tg = Checked(IDC_TG);
    HWND ip = g.h[IDC_IP - 100];
    bool showing_code = GetPropW(ip, L"pc_code") != nullptr;
    if (tg && !showing_code) {
        g.saved_ip = GetText(ip);
        SetPropW(ip, L"pc_code", (HANDLE)1);
        SetWindowTextW(ip, PrettyCode().c_str());
    } else if (!tg && showing_code) {
        RemovePropW(ip, L"pc_code");
        SetWindowTextW(ip, g.saved_ip.c_str());
    }
    SendMessageW(ip, EM_SETREADONLY, tg, 0);
    SetWindowTextW(g.ip_label, tg ? TRW(L"Код для телефона") : TRW(L"IP телефона (показан в приложении)"));
    SetWindowTextW(g.h[IDC_FIND - 100], tg ? TRW(L"Новый код") : TRW(L"Найти"));
    if (!g.connected) {
        EnableWindow(ip, !Checked(IDC_USB));
        EnableWindow(g.h[IDC_FIND - 100], !Checked(IDC_USB));
    }
    InvalidateRect(g.h[IDC_FIND - 100], nullptr, FALSE);
    InvalidateRect(g.ip_label, nullptr, TRUE);
    if (tg) {
        g.phone_found = true;  // no capability query: the phone page adapts to what is asked
        g.caps.clear();
        RefreshCameraList();
        UpdateCameraSettingsEnabled();
        SetCheck(IDC_HS, false);
        EnableWindow(g.h[IDC_HS - 100], FALSE);
        if (!g.connected) SetWindowTextW(g.h[IDC_STATUS - 100],
            TRW(L"Телеграм: подходит для iPhone и любого телефона. Нажми «Подключить», потом наведи камеру телефона на QR-код."));
    }
    InvalidateRect(g.wnd, &g.ip_field, TRUE);
    InvalidateRect(g.wnd, &g.preview_rc, FALSE);
}

void Connect() {
    if (g.connected) {
        g.client.Stop();
        g.connected = false;
        SetBattery(-1, false);
        VcamClose();
        SetControlsEnabled(true);
        g.status = TRW(L"Не подключено");
        SetWindowTextW(g.h[IDC_STATUS - 100], g.status.c_str());
        { std::lock_guard<std::mutex> lk(g.pmu); g.pw = g.ph = 0; }
        InvalidateRect(g.wnd, &g.preview_rc, FALSE);
        return;
    }
    Config c;
    c.web = Checked(IDC_TG);
    c.web_code = g.tg_code;
    c.web_link = TgLink();
    c.usb = Checked(IDC_USB);
    c.host = U8(GetText(g.h[IDC_IP - 100]));
    while (!c.host.empty() && c.host.back() == ' ') c.host.pop_back();
    if (!c.web && !c.usb && c.host.empty()) {
        MessageBoxW(g.wnd, TRW(L"Введи IP-адрес, который показывает приложение на телефоне, или нажми «Найти»."),
                    L"PhoneCam", MB_ICONINFORMATION);
        return;
    }
    const Res& r = kRes[Sel(IDC_RES)];
    c.width = r.w;
    c.height = r.h;
    c.fps = SelectedFps();
    c.kbps = kQuality[Sel(IDC_QUALITY)].kbps;
    c.camera = SelectedSide();
    c.mirror = Checked(IDC_MIRROR);
    c.high_speed = !c.web && Checked(IDC_HS) && IsWindowEnabled(g.h[IDC_HS - 100]);
    c.rotate180 = Checked(IDC_ROT);
    SaveSettings();
    SetCheck(IDC_TORCH, false);
    SendMessageW(g.h[IDC_ZOOM - 100], TBM_SETPOS, TRUE, 10);
    g.base_w = r.w;
    g.base_h = r.h;
    g.base_fps = c.fps;
    c.init_commands = CameraCommands();
    g.client.SetAdjust(g.adj);
    g.client.SetExposureEv(g.ev10 / 10.0f);
    g.client.SetAutoBrightness(g.auto_bri);
    g.vcam_fps = g.interp ? std::min(240, c.fps * g.gen_mult) : c.fps;
    if (g.vcam_enabled) VcamOpen(r.w, r.h, g.vcam_fps);
    g.client.SetControlCallback([](const std::string& name, float v) {
        WPARAM k = name == "torch" ? 1 : name == "zoom" ? 2 : name == "battery" ? 3 : name == "charging" ? 4 : 0;
        if (k) PostMessageW(g.wnd, WM_APP_CTRL, k, (LPARAM)(int)lround(v * 10));
    });
    g.client.Start(c, OnFrame, OnStatus);
    g.connected = true;
    SetControlsEnabled(false);
}

DWORD WINAPI FindThread(LPVOID) {
    auto* v = new std::vector<FoundPhone>(Discover(1500));
    PostMessageW(g.wnd, WM_APP_FOUND, 0, (LPARAM)v);
    return 0;
}

// ---------- UI ----------
struct Theme {
    COLORREF bg, panel, text, sub, border, input, accent, accent_text, preview, preview_text, ok, err, idle, pressed;
};
const Theme kDark{RGB(17, 19, 24),   RGB(24, 27, 34),   RGB(232, 234, 240), RGB(140, 146, 162), RGB(52, 57, 70),
                  RGB(34, 38, 48),   RGB(76, 201, 140), RGB(10, 22, 16),    RGB(10, 12, 16),    RGB(120, 126, 142),
                  RGB(76, 201, 140), RGB(240, 110, 100), RGB(170, 176, 190), RGB(46, 51, 64)};
const Theme kLight{RGB(236, 238, 243), RGB(255, 255, 255), RGB(26, 29, 37),    RGB(98, 104, 118),  RGB(212, 216, 225),
                   RGB(245, 246, 249), RGB(28, 150, 94),   RGB(255, 255, 255), RGB(224, 227, 234), RGB(104, 110, 124),
                   RGB(22, 135, 80),   RGB(200, 60, 50),   RGB(80, 86, 100),   RGB(228, 231, 237)};
const Theme& T() { return g.dark ? kDark : kLight; }

constexpr int kPanelW = 320;   // left panel width (unscaled)
constexpr int kL = 20;         // left margin
constexpr int kW = 280;        // content width

const wchar_t* kHsTip =
    TRW(L"ЭКСПЕРИМЕНТАЛЬНЫЙ режим: 60 FPS через скоростную съёмку\n"
    L"(возможны баги и нестабильная работа)\n\n"
    L"Как работает: камера телефона включает режим замедленной съёмки (120 кадров/с), а телефон отдаёт "
    L"в видео только каждый второй кадр. Получаются честные 60 кадров/с, даже если обычный режим камеры "
    L"умеет только 30.\n\n"
    L"Когда включать: если нужна плавная картинка - движение, игры, стрим или запись в OBS на 60 FPS.\n\n"
    L"Минусы: при слабом освещении картинка темнее и шумнее (выдержка не длиннее 1/120 с), телефон сильнее "
    L"греется и быстрее разряжается.\n\n"
    L"Не нужно для Discord, Zoom и Telegram: они всё равно показывают вебку максимум в 30 кадров/с.");

void ApplyTitleBarTheme(HWND wnd = nullptr) {
    if (!wnd) wnd = g.wnd;
    BOOL d = g.dark ? TRUE : FALSE;
    using Fn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    static Fn fn = (Fn)GetProcAddress(LoadLibraryW(L"dwmapi.dll"), "DwmSetWindowAttribute");
    if (!fn) return;
    if (FAILED(fn(wnd, 20, &d, sizeof d))) fn(wnd, 19, &d, sizeof d);  // DWMWA_USE_IMMERSIVE_DARK_MODE
}

void ApplyControlThemes() {
    using Fn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
    static Fn set = (Fn)GetProcAddress(LoadLibraryW(L"uxtheme.dll"), "SetWindowTheme");
    if (!set) return;
    for (int id : {IDC_CAMERA, IDC_RES, IDC_FPS, IDC_QUALITY, IDC_GENX, IDS_WB, IDS_EDGE, IDS_NR}) {
        HWND c = g.h[id - 100];
        if (!c || !IsWindow(c)) continue;
        set(c, g.dark ? L"DarkMode_CFD" : L"CFD", nullptr);
        COMBOBOXINFO ci{sizeof ci};
        if (GetComboBoxInfo(c, &ci) && ci.hwndList) set(ci.hwndList, g.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    }
    set(g.h[IDC_IP - 100], g.dark ? L"DarkMode_CFD" : L"CFD", nullptr);
}

void MakeBrushes() {
    for (HBRUSH* b : {&g.br_bg, &g.br_panel, &g.br_input}) if (*b) DeleteObject(*b);
    g.br_bg = CreateSolidBrush(T().bg);
    g.br_panel = CreateSolidBrush(T().panel);
    g.br_input = CreateSolidBrush(T().input);
}

void SetTheme(bool dark) {
    g.dark = dark;
    MakeBrushes();
    ApplyTitleBarTheme();
    ApplyControlThemes();
    IniSet(L"theme", dark ? L"dark" : L"light");
    RedrawWindow(g.wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
    if (g.settings) {
        ApplyTitleBarTheme(g.settings);
        RedrawWindow(g.settings, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
    }
}

bool SystemPrefersDark() {
    DWORD v = 1, sz = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS)
        return v == 0;
    return false;
}

HWND Make(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id,
          HFONT f = nullptr, int kind = 0) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h),
                             g.make_parent ? g.make_parent : g.wnd,
                             (HMENU)(INT_PTR)id, g.inst, nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)(f ? f : g.font), TRUE);
    if (id >= 100 && id < 164) { g.h[id - 100] = c; g.kind[id - 100] = kind; }
    return c;
}

// kind for statics: 0 normal text, 1 secondary text, 2 section header
HWND Label(const wchar_t* t, int x, int y, int w = kW, HFONT f = nullptr, int kind = 0, int h = 20) {
    HWND c = Make(L"STATIC", t, SS_LEFT, x, y, w, h, 0, f);
    SetPropW(c, L"pc_kind", (HANDLE)(INT_PTR)(kind + 1));
    return c;
}

HWND Button(int id, const wchar_t* text, int x, int y, int w, int h, bool primary = false, HFONT f = nullptr) {
    return Make(L"BUTTON", text, BS_OWNERDRAW | WS_TABSTOP, x, y, w, h, id, f, primary ? 2 : 1);
}
HWND CheckBox(int id, const wchar_t* text, int x, int y, int w) {
    return Make(L"BUTTON", text, BS_OWNERDRAW | WS_TABSTOP, x, y, w, 22, id, nullptr, 3);
}
HWND Radio(int id, const wchar_t* text, int x, int y, int w) {
    return Make(L"BUTTON", text, BS_OWNERDRAW | WS_TABSTOP, x, y, w, 22, id, nullptr, 4);
}
HWND Combo(int id, int x, int y, int w) {
    return Make(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_TABSTOP | WS_VSCROLL,
                x, y, w, 240, id);
}

int TextWidth(HFONT f, const wchar_t* t) {
    HDC dc = GetDC(g.wnd);
    HFONT o = (HFONT)SelectObject(dc, f);
    SIZE sz{};
    GetTextExtentPoint32W(dc, t, (int)wcslen(t), &sz);
    SelectObject(dc, o);
    ReleaseDC(g.wnd, dc);
    return sz.cx;
}

const wchar_t* StabTip() { return TRW(L"Стабилизация\n\n"
    L"Убирает дрожание рук: программа следит, как сдвигается картинка от кадра к кадру, и сдвигает её обратно. "
    L"Плавные повороты камеры остаются.\n\n"
    L"Картинка немного приближается (на 10%), чтобы по краям не было пустых полос."); }
const wchar_t* GenxTip() { return TRW(L"Во сколько раз больше кадров делать.\n\n"
    L"2x: 30 к/с станут 60. 3x и 4x нужны, если телефон шлёт мало кадров (15-20 к/с) или для OBS с высокой частотой: "
    L"Discord и Zoom обычно берут не больше 30-60 к/с.\n\n"
    L"Частота вебки выбирается при подключении: после смены переподключись."); }
const wchar_t* InterpTip() { return TRW(L"Генерация кадров\n\n"
    L"Достраивает промежуточные кадры между настоящими по движению в картинке: движение плавнее, "
    L"даже если кадры приходят неровно. Сколько кадров делать - в списке справа (2x, 3x, 4x).\n\n"
    L"На видеокартах NVIDIA RTX работает через NVIDIA Optical Flow, если рядом с PhoneCam.exe лежат "
    L"NvOFFRUC.dll и cudart64_110.dll из NVIDIA Optical Flow SDK. Иначе считает процессор.\n\n"
    L"Добавляет задержку примерно на один кадр. При очень быстром движении по краям движущихся предметов "
    L"бывают искажения."); }

void AddTip(HWND owner, HWND target, const wchar_t* tip) {
    HWND tt = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                              CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, owner, nullptr, g.inst,
                              nullptr);
    TOOLINFOW ti{};
    ti.cbSize = sizeof ti;
    ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    ti.hwnd = owner;
    ti.uId = (UINT_PTR)target;
    ti.lpszText = (LPWSTR)tip;
    SendMessageW(tt, TTM_ADDTOOLW, 0, (LPARAM)&ti);
    SendMessageW(tt, TTM_SETMAXTIPWIDTH, 0, S(360));
    SendMessageW(tt, TTM_SETDELAYTIME, TTDT_AUTOPOP, 60000);
    SendMessageW(tt, TTM_SETDELAYTIME, TTDT_INITIAL, 500);
    SendMessageW(tt, WM_SETFONT, (WPARAM)g.font, TRUE);
}

void AddSmartBrightnessTip(HWND owner, HWND target) {
    HWND tt = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                              CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, owner, nullptr, g.inst,
                              nullptr);
    static const wchar_t* tip =
        TRW(L"Умная яркость PhoneCam\n\n"
        L"Включается сама, только когда света реально не хватает: в тёмной комнате, в режиме 60 FPS, "
        L"на слабой камере или при зафиксированной экспозиции. Если камера телефона справляется сама, "
        L"ничего не делает.\n\n"
        L"Плавно вытягивает тени и средние тона, яркие места (лампы, окна) не трогает. Никогда не затемняет.\n\n"
        L"В темноте картинка становится светлее, но немного шумнее: это усиление на ПК, а не настоящий свет.");
    TOOLINFOW ti{};
    ti.cbSize = sizeof ti;
    ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    ti.hwnd = owner;
    ti.uId = (UINT_PTR)target;
    ti.lpszText = (LPWSTR)tip;
    SendMessageW(tt, TTM_ADDTOOLW, 0, (LPARAM)&ti);
    SendMessageW(tt, TTM_SETMAXTIPWIDTH, 0, S(360));
    SendMessageW(tt, TTM_SETDELAYTIME, TTDT_AUTOPOP, 60000);
    SendMessageW(tt, TTM_SETDELAYTIME, TTDT_INITIAL, 300);
    SendMessageW(tt, WM_SETFONT, (WPARAM)g.font, TRUE);
}

void BuildUi() {
    const int L = kL;
    int y = 74;  // header (logo + name) is painted in WM_PAINT
    Button(IDC_THEME, L"", L + kW - 34, 22, 34, 34, false, g.symbol);
    g.kind[IDC_THEME - 100] = 5;
    Button(IDC_GEAR, L"", L + kW - 74, 22, 34, 34, false, g.symbol);
    g.kind[IDC_GEAR - 100] = 5;

    Label(TRW(L"Подключение"), L, y, kW - 100, g.bold, 2);
    g.battery_rc = {S(L + kW - 100), S(y - 2), S(L + kW), S(y + 20)};
    y += 26;
    Radio(IDC_WIFI, L"Wi-Fi", L, y, 72);
    Radio(IDC_USB, L"USB", L + 80, y, 66);
    Radio(IDC_TG, TRW(L"Телеграм"), L + 154, y, 126);
    y += 30;
    g.ip_label = Label(TRW(L"IP телефона (показан в приложении)"), L, y, kW, nullptr, 1);
    y += 21;
    g.ip_field = {S(L), S(y), S(L + 190), S(y + 30)};
    Make(WC_EDITW, L"", ES_AUTOHSCROLL | WS_TABSTOP, L + 8, y + 6, 176, 20, IDC_IP);
    Button(IDC_FIND, TRW(L"Найти"), L + 198, y, 82, 30);
    y += 44;

    Label(TRW(L"Камера"), L, y, kW, g.bold, 2);
    y += 26;
    Label(TRW(L"Камера телефона"), L, y, 135, nullptr, 1);
    Label(TRW(L"Разрешение"), L + 145, y, 135, nullptr, 1);
    y += 20;
    Combo(IDC_CAMERA, L, y, 135);  // filled by RefreshCameraList()
    HWND res = Combo(IDC_RES, L + 145, y, 135);
    for (auto& r : kRes) SendMessageW(res, CB_ADDSTRING, 0, (LPARAM)r.name);
    y += 36;
    Label(TRW(L"Кадров/с"), L, y, 135, nullptr, 1);
    Label(TRW(L"Качество"), L + 145, y, 135, nullptr, 1);
    y += 20;
    Combo(IDC_FPS, L, y, 135);  // filled by RefreshFpsList() from the phone's capabilities
    HWND q = Combo(IDC_QUALITY, L + 145, y, 135);
    for (auto& k : kQuality) SendMessageW(q, CB_ADDSTRING, 0, (LPARAM)k.name);
    y += 38;

    CheckBox(IDC_MIRROR, TRW(L"Отразить зеркально"), L, y, 150);
    CheckBox(IDC_ROT, TRW(L"Повернуть 180°"), L + 150, y, 130);
    y += 28;
    CheckBox(IDC_STAB, TRW(L"Стабилизация"), L, y + 3, 112);
    CheckBox(IDC_INTERP, TRW(L"Генерация кадров"), L + 112, y + 3, 116);
    HWND gx = Combo(IDC_GENX, L + 230, y, 50);
    for (const wchar_t* t : {L"2x", L"3x", L"4x"}) SendMessageW(gx, CB_ADDSTRING, 0, (LPARAM)t);
    AddTip(g.wnd, g.h[IDC_STAB - 100], StabTip());
    AddTip(g.wnd, g.h[IDC_INTERP - 100], InterpTip());
    AddTip(g.wnd, gx, GenxTip());
    y += 34;
    const wchar_t* sb = TRW(L"Умная яркость PhoneCam");
    int sbw = (int)(TextWidth(g.font, sb) / g.dpi) + 28;
    CheckBox(IDS_AUTOBRI, sb, L, y, sbw);
    HWND sbinfo = Make(L"STATIC", L"", SS_OWNERDRAW | SS_NOTIFY, L + sbw + 4, y + 2, 18, 18, IDC_WARN2);
    AddSmartBrightnessTip(g.wnd, sbinfo);
    y += 28;
    const wchar_t* hs = TRW(L"60 FPS через скоростную съёмку");
    int hsw = (int)(TextWidth(g.font, hs) / g.dpi) + 28;
    CheckBox(IDC_HS, hs, L, y, hsw);
    HWND warn = Make(L"STATIC", L"", SS_OWNERDRAW | SS_NOTIFY, L + hsw + 4, y + 2, 18, 18, IDC_WARN);
    y += 36;

    Label(TRW(L"Управление"), L, y, kW, g.bold, 2);
    y += 26;
    Button(IDC_ORIENT, TRW(L"Горизонтально"), L, y, 135, 30);
    Button(IDC_AF, TRW(L"Фокус"), L + 145, y, 135, 30);
    y += 38;
    CheckBox(IDC_TORCH, TRW(L"Фонарик"), L, y, 100);
    Label(TRW(L"Зум"), L + 112, y + 2, 30, nullptr, 1);
    HWND z = Make(L"PhoneCamSlider", L"", WS_TABSTOP, L + 140, y - 4, 140, 30, IDC_ZOOM);
    SendMessageW(z, TBM_SETRANGE, TRUE, MAKELPARAM(10, 50));
    SendMessageW(z, TBM_SETPOS, TRUE, 10);
    y += 30;
    Label(TRW(L"Если фонарик или зум не отвечают - переподключись."), L, y, kW, nullptr, 1, 36);
    y += 40;

    Button(IDC_CONNECT, TRW(L"Подключить"), L, y, kW, 42, true, g.bold);
    y += 52;
    Make(L"STATIC", TRW(L"Не подключено"), SS_LEFT, L, y, kW, 84, IDC_STATUS);
    y += 88;

    // shown only while the virtual camera isn't installed; opens the settings with the install button highlighted
    Button(IDC_VCAMHINT, TRW(L"Вебка «PhoneCam» не установлена\nНажми, чтобы установить"), L, y, kW, 50);
    g.kind[IDC_VCAMHINT - 100] = 7;

    // tooltip for the high-speed warning icon
    g.tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                                CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, g.wnd, nullptr, g.inst,
                                nullptr);
    TOOLINFOW ti{};
    ti.cbSize = sizeof ti;
    ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    ti.hwnd = g.wnd;
    ti.uId = (UINT_PTR)warn;
    ti.lpszText = (LPWSTR)kHsTip;
    SendMessageW(g.tooltip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
    SendMessageW(g.tooltip, TTM_SETMAXTIPWIDTH, 0, S(380));
    SendMessageW(g.tooltip, TTM_SETDELAYTIME, TTDT_AUTOPOP, 60000);
    SendMessageW(g.tooltip, TTM_SETDELAYTIME, TTDT_INITIAL, 150);
    SendMessageW(g.tooltip, WM_SETFONT, (WPARAM)g.font, TRUE);
}

void Layout() {
    RECT c;
    GetClientRect(g.wnd, &c);
    g.preview_rc = {S(kPanelW + 16), S(16), c.right - S(16), c.bottom - S(16)};
}

// ---- owner drawing ----
HPEN Pen(COLORREF c, int w = 1) { return CreatePen(PS_SOLID, w, c); }

COLORREF Mix(COLORREF a, COLORREF b, float t) {
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    return RGB((int)(GetRValue(a) + (GetRValue(b) - GetRValue(a)) * t), (int)(GetGValue(a) + (GetGValue(b) - GetGValue(a)) * t),
               (int)(GetBValue(a) + (GetBValue(b) - GetBValue(a)) * t));
}


void RoundBox(HDC dc, RECT r, COLORREF fill, COLORREF border, int radius) {
    HBRUSH b = CreateSolidBrush(fill);
    HPEN p = Pen(border);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(b);
    DeleteObject(p);
}

void DrawShield(HDC dc, int x, int y) {
    HICON ic = (HICON)LoadImageW(nullptr, MAKEINTRESOURCEW(32518), IMAGE_ICON, S(16), S(16), LR_SHARED);
    if (ic) DrawIconEx(dc, x, y, ic, S(16), S(16), 0, nullptr, DI_NORMAL);
}

void DrawButtonItem(DRAWITEMSTRUCT* di) {
    int id = (int)di->CtlID;
    int kind = (id >= 100 && id < 164) ? g.kind[id - 100] : 1;
    HDC dc = di->hDC;
    RECT r = di->rcItem;
    bool disabled = di->itemState & ODS_DISABLED, pressed = di->itemState & ODS_SELECTED;
    bool focus = di->itemState & ODS_FOCUS;
    const Theme& t = T();
    FillRect(dc, &r, g.br_panel);
    SetBkMode(dc, TRANSPARENT);
    wchar_t text[128];
    GetWindowTextW(di->hwndItem, text, 128);
    HFONT of = (HFONT)SelectObject(dc, (HFONT)SendMessageW(di->hwndItem, WM_GETFONT, 0, 0));

    if (kind == 3 || kind == 4) {
        bool on = Checked(id);
        int bs = S(16);
        RECT box{r.left + S(1), r.top + (r.bottom - r.top - bs) / 2, r.left + S(1) + bs, 0};
        box.bottom = box.top + bs;
        COLORREF fill = on ? (disabled ? t.border : t.accent) : t.input;
        COLORREF border = on ? fill : (focus ? t.accent : t.border);
        if (kind == 3) {
            RoundBox(dc, box, fill, border, S(5));
            if (on) {
                HPEN p = Pen(t.accent_text == RGB(255, 255, 255) || g.dark ? (g.dark ? RGB(10, 22, 16) : RGB(255, 255, 255)) : t.accent_text, S(2));
                HGDIOBJ op = SelectObject(dc, p);
                POINT pts[3] = {{box.left + S(4), box.top + S(8)}, {box.left + S(7), box.top + S(11)},
                                {box.left + S(12), box.top + S(5)}};
                Polyline(dc, pts, 3);
                SelectObject(dc, op);
                DeleteObject(p);
            }
        } else {
            HBRUSH b = CreateSolidBrush(t.input);
            HPEN p = Pen(on ? (disabled ? t.border : t.accent) : (focus ? t.accent : t.border), on ? S(2) : 1);
            HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
            Ellipse(dc, box.left, box.top, box.right, box.bottom);
            SelectObject(dc, op);
            DeleteObject(p);
            if (on) {
                HBRUSH dot = CreateSolidBrush(disabled ? t.border : t.accent);
                SelectObject(dc, dot);
                HPEN np = (HPEN)GetStockObject(NULL_PEN);
                op = SelectObject(dc, np);
                Ellipse(dc, box.left + S(4), box.top + S(4), box.right - S(4) + 1, box.bottom - S(4) + 1);
                SelectObject(dc, op);
                SelectObject(dc, b);
                DeleteObject(dot);
            }
            SelectObject(dc, ob);
            DeleteObject(b);
        }
        SetTextColor(dc, disabled ? t.sub : t.text);
        RECT tr = r;
        tr.left = box.right + S(8);
        DrawTextW(dc, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    } else if (kind == 7) {
        // warning card: yellow stripe on the left, two lines of text
        RoundBox(dc, r, pressed ? t.pressed : t.input, RGB(225, 170, 40), S(10));
        RECT stripe{r.left + S(1), r.top + S(8), r.left + S(5), r.bottom - S(8)};
        HBRUSH yb = CreateSolidBrush(RGB(245, 190, 40));
        FillRect(dc, &stripe, yb);
        DeleteObject(yb);
        SetTextColor(dc, t.text);
        RECT tr = r;
        tr.left += S(16);
        tr.right -= S(8);
        RECT calc = tr;
        int th = DrawTextW(dc, text, -1, &calc, DT_LEFT | DT_WORDBREAK | DT_CALCRECT | DT_NOPREFIX);
        tr.top = r.top + (r.bottom - r.top - th) / 2;
        DrawTextW(dc, text, -1, &tr, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
    } else {
        bool primary = kind == 2;
        COLORREF fill = primary ? (disabled ? t.border : t.accent) : (pressed ? t.pressed : t.input);
        if (primary && pressed) fill = g.dark ? RGB(60, 170, 118) : RGB(22, 125, 78);
        COLORREF border = primary ? fill : (focus ? t.accent : t.border);
        COLORREF tcol = primary ? t.accent_text : (disabled ? t.sub : t.text);
        if (id == IDS_VCAM_BTN) {
            if (g.vcam_hl) { fill = RGB(245, 190, 40); border = RGB(255, 220, 110); tcol = RGB(40, 30, 0); }
            float a = g.vcam_fade;  // fade towards the panel colour
            fill = Mix(t.panel, fill, a);
            border = Mix(t.panel, border, a);
            tcol = Mix(t.panel, tcol, a);
        }
        RoundBox(dc, r, fill, border, S(10));
        SetTextColor(dc, tcol);
        if (kind == 5) {
            // theme toggle: sun in dark mode (switch to light), moon in light mode
            const wchar_t* glyph = id == IDC_GEAR ? L"⚙" : g.dark ? L"☀" : L"☾";
            DrawTextW(dc, glyph, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        } else if (id == IDS_VCAM_BTN) {
            int tw = TextWidth((HFONT)SendMessageW(di->hwndItem, WM_GETFONT, 0, 0), text);
            int total = S(16) + S(6) + tw;
            int x = r.left + (r.right - r.left - total) / 2;
            DrawShield(dc, x, r.top + (r.bottom - r.top - S(16)) / 2);
            RECT tr = r;
            tr.left = x + S(22);
            DrawTextW(dc, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        } else {
            DrawTextW(dc, text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }
    }
    SelectObject(dc, of);
}

void DrawComboItem(DRAWITEMSTRUCT* di) {
    const Theme& t = T();
    HDC dc = di->hDC;
    bool field = di->itemState & ODS_COMBOBOXEDIT;
    bool sel = (di->itemState & ODS_SELECTED) && !field;
    bool disabled = di->itemState & ODS_DISABLED;
    HBRUSH b = CreateSolidBrush(sel ? t.accent : t.input);
    FillRect(dc, &di->rcItem, b);
    DeleteObject(b);
    if (di->itemID == (UINT)-1) return;
    wchar_t text[128] = {0};
    SendMessageW(di->hwndItem, CB_GETLBTEXT, di->itemID, (LPARAM)text);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, sel ? t.accent_text : (disabled ? t.sub : t.text));
    RECT tr = di->rcItem;
    tr.left += S(6);
    DrawTextW(dc, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
}

void DrawWarnIcon(DRAWITEMSTRUCT* di) {
    HDC dc = di->hDC;
    RECT r = di->rcItem;
    FillRect(dc, &r, g.br_panel);
    int w = r.right - r.left, h = r.bottom - r.top;
    POINT tri[3] = {{r.left + w / 2, r.top + S(1)}, {r.right - S(1), r.bottom - S(2)}, {r.left + S(1), r.bottom - S(2)}};
    HBRUSH b = CreateSolidBrush(RGB(245, 190, 40));
    HPEN p = Pen(RGB(220, 160, 20));
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
    Polygon(dc, tri, 3);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(b);
    DeleteObject(p);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(40, 30, 0));
    HFONT of = (HFONT)SelectObject(dc, g.bold);
    RECT tr{r.left, r.top + S(3), r.right, r.bottom};
    DrawTextW(dc, L"!", 1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dc, of);
    (void)h;
}

LRESULT TrackbarCustomDraw(NMCUSTOMDRAW* cd) {
    const Theme& t = T();
    if (cd->dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
    if (cd->dwDrawStage != CDDS_ITEMPREPAINT) return CDRF_DODEFAULT;
    HWND tb = cd->hdr.hwndFrom;
    bool enabled = IsWindowEnabled(tb);
    RECT thumb{};
    SendMessageW(tb, TBM_GETTHUMBRECT, 0, (LPARAM)&thumb);
    int cy = (thumb.top + thumb.bottom) / 2, tx = (thumb.left + thumb.right) / 2;
    if (cd->dwItemSpec == TBCD_CHANNEL) {
        RECT ch{cd->rc.left, cy - S(2), cd->rc.right, cy + S(2)};
        RoundBox(cd->hdc, ch, t.border, t.border, S(4));
        RECT act{cd->rc.left, cy - S(2), tx, cy + S(2)};
        if (enabled && act.right > act.left) RoundBox(cd->hdc, act, t.accent, t.accent, S(4));
        return CDRF_SKIPDEFAULT;
    }
    if (cd->dwItemSpec == TBCD_THUMB) {
        int rad = S(7);
        HBRUSH b = CreateSolidBrush(enabled ? t.accent : t.border);
        HPEN p = Pen(t.panel, S(2));
        HGDIOBJ ob = SelectObject(cd->hdc, b), op = SelectObject(cd->hdc, p);
        Ellipse(cd->hdc, tx - rad, cy - rad, tx + rad + 1, cy + rad + 1);
        SelectObject(cd->hdc, ob);
        SelectObject(cd->hdc, op);
        DeleteObject(b);
        DeleteObject(p);
        return CDRF_SKIPDEFAULT;
    }
    return CDRF_SKIPDEFAULT;
}


// ---------- animated progress bar ("Идёт установка…") ----------
LRESULT CALLBACK ProgressProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_CREATE: SetTimer(w, 1, 16, nullptr); return 0;
    case WM_TIMER: {
        LONG_PTR ph = GetWindowLongPtrW(w, GWLP_USERDATA);
        SetWindowLongPtrW(w, GWLP_USERDATA, (ph + 1) % 1000);
        if (IsWindowVisible(w)) InvalidateRect(w, nullptr, FALSE);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC wdc = BeginPaint(w, &ps);
        RECT r;
        GetClientRect(w, &r);
        HDC dc = CreateCompatibleDC(wdc);
        HBITMAP bmp = CreateCompatibleBitmap(wdc, r.right, r.bottom);
        HGDIOBJ ob = SelectObject(dc, bmp);
        const Theme& t = T();
        FillRect(dc, &r, g.br_panel);
        RoundBox(dc, r, t.input, t.border, S(10));
        // a soft accent block sliding left to right
        int phase = (int)GetWindowLongPtrW(w, GWLP_USERDATA);
        int W = r.right, seg = W * 2 / 5;
        int x = (int)((phase % 90) / 90.0 * (W + seg)) - seg;
        HRGN clip = CreateRoundRectRgn(r.left + 1, r.top + 1, r.right, r.bottom, S(10), S(10));
        SelectClipRgn(dc, clip);
        for (int i = 0; i < seg; i += 2) {
            float f = 1.0f - fabsf((i - seg / 2.0f) / (seg / 2.0f));  // brightest in the middle
            HBRUSH b = CreateSolidBrush(Mix(t.input, t.accent, f * 0.85f));
            RECT sr{x + i, r.top, x + i + 2, r.bottom};
            FillRect(dc, &sr, b);
            DeleteObject(b);
        }
        SelectClipRgn(dc, nullptr);
        DeleteObject(clip);
        wchar_t text[64];
        GetWindowTextW(w, text, 64);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, t.text);
        HFONT of = (HFONT)SelectObject(dc, g.bold);
        DrawTextW(dc, text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, of);
        BitBlt(wdc, 0, 0, r.right, r.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, ob);
        DeleteObject(bmp);
        DeleteDC(dc);
        EndPaint(w, &ps);
        return 0;
    }
    }
    return DefWindowProcW(w, m, wp, lp);
}

// ---------- our own slider control ----------
// Replaces the Windows trackbar (which repaints only pieces of itself and leaves artifacts when custom drawn).
// Speaks the same messages the code already uses: TBM_SETRANGE / TBM_SETPOS / TBM_GETPOS, and notifies the
// parent with WM_HSCROLL (TB_THUMBTRACK while dragging, TB_ENDTRACK when released).
struct SliderData { int lo = 0, hi = 100, pos = 0; bool drag = false; };

int SliderX(HWND w, const SliderData& d, int pos) {
    RECT r;
    GetClientRect(w, &r);
    int pad = S(9);
    int span = std::max(1, (int)(r.right - 2 * pad));
    return pad + (int)((int64_t)(pos - d.lo) * span / std::max(1, d.hi - d.lo));
}

int SliderPosFromX(HWND w, const SliderData& d, int x) {
    RECT r;
    GetClientRect(w, &r);
    int pad = S(9);
    int span = std::max(1, (int)(r.right - 2 * pad));
    int v = d.lo + (int)lround((double)(x - pad) * (d.hi - d.lo) / span);
    return std::max(d.lo, std::min(d.hi, v));
}

void SliderNotify(HWND w, int code) {
    SendMessageW(GetParent(w), WM_HSCROLL, MAKEWPARAM(code, 0), (LPARAM)w);
}

LRESULT CALLBACK SliderProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    auto* d = (SliderData*)GetWindowLongPtrW(w, GWLP_USERDATA);
    switch (m) {
    case WM_NCCREATE:
        SetWindowLongPtrW(w, GWLP_USERDATA, (LONG_PTR)new SliderData);
        return TRUE;
    case WM_NCDESTROY:
        delete d;
        SetWindowLongPtrW(w, GWLP_USERDATA, 0);
        return 0;
    case TBM_SETRANGE:
        d->lo = (short)LOWORD(lp);
        d->hi = (short)HIWORD(lp);
        d->pos = std::max(d->lo, std::min(d->hi, d->pos));
        InvalidateRect(w, nullptr, FALSE);
        return 0;
    case TBM_SETPOS:
        d->pos = std::max(d->lo, std::min(d->hi, (int)lp));
        InvalidateRect(w, nullptr, FALSE);
        return 0;
    case TBM_GETPOS:
        return d->pos;
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS;
    case WM_ENABLE: case WM_SETFOCUS: case WM_KILLFOCUS:
        InvalidateRect(w, nullptr, FALSE);
        return 0;
    case WM_LBUTTONDOWN: {
        SetFocus(w);
        SetCapture(w);
        d->drag = true;
        int v = SliderPosFromX(w, *d, (short)LOWORD(lp));
        if (v != d->pos) { d->pos = v; InvalidateRect(w, nullptr, FALSE); SliderNotify(w, TB_THUMBTRACK); }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (d->drag) {
            int v = SliderPosFromX(w, *d, (short)LOWORD(lp));
            if (v != d->pos) { d->pos = v; InvalidateRect(w, nullptr, FALSE); SliderNotify(w, TB_THUMBTRACK); }
        }
        return 0;
    case WM_LBUTTONUP: case WM_CAPTURECHANGED:
        if (d->drag) {
            d->drag = false;
            if (m == WM_LBUTTONUP) ReleaseCapture();
            SliderNotify(w, TB_ENDTRACK);
        }
        return 0;
    case WM_MOUSEWHEEL: case WM_KEYDOWN: {
        int step = std::max(1, (d->hi - d->lo) / 20), delta = 0;
        if (m == WM_MOUSEWHEEL) delta = GET_WHEEL_DELTA_WPARAM(wp) > 0 ? step : -step;
        else if (wp == VK_LEFT || wp == VK_DOWN) delta = -1;
        else if (wp == VK_RIGHT || wp == VK_UP) delta = 1;
        else if (wp == VK_HOME) delta = d->lo - d->pos;
        else if (wp == VK_END) delta = d->hi - d->pos;
        else return DefWindowProcW(w, m, wp, lp);
        int v = std::max(d->lo, std::min(d->hi, d->pos + delta));
        if (v != d->pos) {
            d->pos = v;
            InvalidateRect(w, nullptr, FALSE);
            SliderNotify(w, TB_THUMBTRACK);
            SliderNotify(w, TB_ENDTRACK);
        }
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC wdc = BeginPaint(w, &ps);
        RECT r;
        GetClientRect(w, &r);
        // draw everything into a memory bitmap, then copy at once: no flicker, no leftovers
        HDC dc = CreateCompatibleDC(wdc);
        HBITMAP bmp = CreateCompatibleBitmap(wdc, r.right, r.bottom);
        HGDIOBJ ob = SelectObject(dc, bmp);
        const Theme& t = T();
        FillRect(dc, &r, g.br_panel);
        bool en = IsWindowEnabled(w);
        int cy = r.bottom / 2, x0 = SliderX(w, *d, d->lo), x1 = SliderX(w, *d, d->hi), tx = SliderX(w, *d, d->pos);
        RECT ch{x0, cy - S(2), x1, cy + S(2)};
        RoundBox(dc, ch, t.border, t.border, S(4));
        // filled part: from the left end, or from the centre for sliders with a neutral middle (-100..100)
        int from = (d->lo < 0 && d->hi > 0) ? SliderX(w, *d, 0) : x0;
        RECT act{std::min(from, tx), cy - S(2), std::max(from, tx), cy + S(2)};
        if (en && act.right > act.left) RoundBox(dc, act, t.accent, t.accent, S(4));
        int rad = S(7);
        HBRUSH b = CreateSolidBrush(en ? t.accent : t.border);
        HPEN p = CreatePen(PS_SOLID, S(2), GetFocus() == w ? t.text : t.panel);
        HGDIOBJ obr = SelectObject(dc, b), op = SelectObject(dc, p);
        Ellipse(dc, tx - rad, cy - rad, tx + rad + 1, cy + rad + 1);
        SelectObject(dc, obr);
        SelectObject(dc, op);
        DeleteObject(b);
        DeleteObject(p);
        BitBlt(wdc, 0, 0, r.right, r.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, ob);
        DeleteObject(bmp);
        DeleteDC(dc);
        EndPaint(w, &ps);
        return 0;
    }
    }
    return DefWindowProcW(w, m, wp, lp);
}

void PaintHeader(HDC dc) {
    const Theme& t = T();
    int x = S(kL), y = S(20);
    if (g.logo) DrawIconEx(dc, x, y, g.logo, S(38), S(38), 0, nullptr, DI_NORMAL);
    SetBkMode(dc, TRANSPARENT);
    HFONT of = (HFONT)SelectObject(dc, g.title);
    int tx = x + S(48);
    SetTextColor(dc, t.text);
    TextOutW(dc, tx, y - S(3), L"Phone", 5);
    SIZE sz{};
    GetTextExtentPoint32W(dc, L"Phone", 5, &sz);
    SetTextColor(dc, t.accent);
    TextOutW(dc, tx + sz.cx, y - S(3), L"Cam", 3);
    SelectObject(dc, g.font);
    SetTextColor(dc, t.sub);
    TextOutW(dc, tx + S(1), y + S(24), TRW(L"телефон как вебкамера"), 21);
    SelectObject(dc, of);
}

void PaintIpField(HDC dc) {
    bool en = IsWindowEnabled(g.h[IDC_IP - 100]);
    RoundBox(dc, g.ip_field, T().input, GetFocus() == g.h[IDC_IP - 100] && en ? T().accent : T().border, S(10));
}

// Telegram mode, no picture yet: QR code + code + short instructions.
void PaintTgPairing(HDC dc, RECT r) {
    const Theme& t = T();
    QrCode q = MakeQr(TgLink());
    int aw = r.right - r.left, ah = r.bottom - r.top;
    const wchar_t* steps = g.connected
        ? TRW(L"Ждём телефон…\n\n1. Наведи камеру телефона на QR-код - откроется бот @phonecamweb_bot\n"
          L"2. Нажми «Запустить», потом «Открыть камеру»\n"
          L"3. Разреши доступ к камере\n"
          L"Или в боте: «Сканировать QR-код» / ввести код вручную")
        : TRW(L"Нажми «Подключить», потом на телефоне:\n\n1. Наведи камеру телефона на QR-код - откроется бот @phonecamweb_bot\n"
          L"2. Нажми «Запустить», потом «Открыть камеру»\n"
          L"3. Разреши доступ к камере\n"
          L"Или в боте: «Сканировать QR-код» / ввести код вручную");
    HFONT old = (HFONT)SelectObject(dc, g.font);
    RECT calc{0, 0, aw - S(60), 0};
    int th = DrawTextW(dc, steps, -1, &calc, DT_CENTER | DT_WORDBREAK | DT_CALCRECT);
    int code_h = S(40);
    int side = std::min(aw - S(80), ah - th - code_h - S(90));
    side = std::max(side, S(120));
    side = std::min(side, S(360));
    int total = side + S(16) + code_h + S(18) + th;
    int top = r.top + std::max(S(10), (ah - total) / 2);
    int left = r.left + (aw - side) / 2;
    RECT card{left, top, left + side, top + side};
    RoundBox(dc, card, RGB(255, 255, 255), RGB(255, 255, 255), S(14));
    if (q.size) {
        int quiet = 3;
        int mod = (side - S(8)) / (q.size + quiet * 2);
        int qs = mod * q.size;
        int qx = left + (side - qs) / 2, qy = top + (side - qs) / 2;
        HBRUSH dark = CreateSolidBrush(RGB(0, 0, 0));
        for (int y = 0; y < q.size; y++)
            for (int x = 0; x < q.size; x++)
                if (q.At(x, y)) {
                    RECT m{qx + x * mod, qy + y * mod, qx + (x + 1) * mod, qy + (y + 1) * mod};
                    FillRect(dc, &m, dark);
                }
        DeleteObject(dark);
    }
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, g.title);
    SetTextColor(dc, t.text);
    std::wstring code = PrettyCode();
    RECT cr{r.left, top + side + S(16), r.right, top + side + S(16) + code_h};
    DrawTextW(dc, code.c_str(), -1, &cr, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
    SelectObject(dc, g.font);
    SetTextColor(dc, t.preview_text);
    RECT tr{r.left + S(30), cr.bottom + S(18), r.right - S(30), r.bottom};
    DrawTextW(dc, steps, -1, &tr, DT_CENTER | DT_WORDBREAK);
    SelectObject(dc, old);
}

// ---------- picture overlays: storage + editing on the preview ----------
std::wstring OverlayDir() {
    std::wstring d = g.ini.substr(0, g.ini.find_last_of(L"\\/")) + L"\\overlays";
    CreateDirectoryW(d.c_str(), nullptr);
    return d;
}

void SaveOverlays() {
    const wchar_t* sec = L"overlays";
    WritePrivateProfileStringW(sec, nullptr, nullptr, g.ini.c_str());  // clear the section
    int n = g_ovl.Count();
    WritePrivateProfileStringW(sec, L"count", std::to_wstring(n).c_str(), g.ini.c_str());
    for (int i = 0; i < n; i++) {
        OverlayLayer l = g_ovl.Get(i);
        wchar_t v[1200];
        swprintf(v, 1200, L"%.5f|%.5f|%.5f|%.3f|%.3f|%d|%.5f|%.5f|%.5f|%.5f|%ls", l.cx, l.cy, l.size, l.rot, l.opacity,
                 l.visible ? 1 : 0, l.crop_l, l.crop_t, l.crop_r, l.crop_b, l.file.c_str());
        WritePrivateProfileStringW(sec, (L"o" + std::to_wstring(i)).c_str(), v, g.ini.c_str());
    }
}

void LoadOverlays() {
    int n = GetPrivateProfileIntW(L"overlays", L"count", 0, g.ini.c_str());
    for (int i = 0; i < n && i < 64; i++) {
        wchar_t v[1200] = L"";
        GetPrivateProfileStringW(L"overlays", (L"o" + std::to_wstring(i)).c_str(), L"", v, 1200, g.ini.c_str());
        OverlayLayer l;
        int vis = 1, pos = 0;
        if (swscanf(v, L"%lf|%lf|%lf|%lf|%lf|%d|%lf|%lf|%lf|%lf|%n", &l.cx, &l.cy, &l.size, &l.rot, &l.opacity, &vis,
                    &l.crop_l, &l.crop_t, &l.crop_r, &l.crop_b, &pos) < 10 || !pos) {
            // older format without crop
            l.crop_l = l.crop_t = 0;
            l.crop_r = l.crop_b = 1;
            pos = 0;
            if (swscanf(v, L"%lf|%lf|%lf|%lf|%lf|%d|%n", &l.cx, &l.cy, &l.size, &l.rot, &l.opacity, &vis, &pos) < 6 || !pos)
                continue;
        }
        l.file = v + pos;
        l.visible = vis != 0;
        auto img = std::make_shared<OverlayImage>();
        std::wstring err;
        if (LoadOverlayImage(l.file, *img, err)) g_ovl.Add(l, img);
        else Log("overlay not loaded: " + U8(l.file));
    }
}

// The preview image rectangle on screen (empty if there is no picture).
bool PreviewImageRect(RECT& r) {
    std::lock_guard<std::mutex> lk(g.pmu);
    if (g.pw <= 0 || g.ph <= 0 || g.src_w <= 0) return false;
    int aw = g.preview_rc.right - g.preview_rc.left, ah = g.preview_rc.bottom - g.preview_rc.top;
    r.left = g.preview_rc.left + (aw - g.pw) / 2;
    r.top = g.preview_rc.top + (ah - g.ph) / 2;
    r.right = r.left + g.pw;
    r.bottom = r.top + g.ph;
    return true;
}

void FrameSize(int& w, int& h) {
    std::lock_guard<std::mutex> lk(g.pmu);
    w = g.src_w > 0 ? g.src_w : 1280;
    h = g.src_h > 0 ? g.src_h : 720;
}

// corners of a layer in screen pixels (TL, TR, BR, BL)
void OverlayScreenCorners(int i, const RECT& img, POINT pts[4]) {
    int fw, fh;
    FrameSize(fw, fh);
    double xy[8];
    g_ovl.Corners(i, fw, fh, xy);
    double sx = (double)(img.right - img.left) / fw, sy = (double)(img.bottom - img.top) / fh;
    for (int k = 0; k < 4; k++) pts[k] = {img.left + (LONG)lround(xy[2 * k] * sx), img.top + (LONG)lround(xy[2 * k + 1] * sy)};
}

// Axis-aligned bounding box of a layer in frame pixels.
void OverlayBox(int i, int fw, int fh, double& x0, double& y0, double& x1, double& y1) {
    double xy[8];
    g_ovl.Corners(i, fw, fh, xy);
    x0 = x1 = xy[0];
    y0 = y1 = xy[1];
    for (int k = 1; k < 4; k++) {
        x0 = std::min(x0, xy[2 * k]);
        x1 = std::max(x1, xy[2 * k]);
        y0 = std::min(y0, xy[2 * k + 1]);
        y1 = std::max(y1, xy[2 * k + 1]);
    }
}

POINT RotateHandle(const POINT c[4]) {
    // above the middle of the top edge, pointing away from the centre
    double mx = (c[0].x + c[1].x) / 2.0, my = (c[0].y + c[1].y) / 2.0;
    double cx = (c[0].x + c[2].x) / 2.0, cy = (c[0].y + c[2].y) / 2.0;
    double dx = mx - cx, dy = my - cy, len = std::max(1.0, sqrt(dx * dx + dy * dy));
    return {(LONG)lround(mx + dx / len * S(26)), (LONG)lround(my + dy / len * S(26))};
}

RECT AddButtonRect(const RECT& img) { return {img.left + S(10), img.top + S(10), img.left + S(10) + S(150), img.top + S(10) + S(28)}; }

void PaintOverlayUi(HDC dc, const RECT& img) {
    const Theme& t = T();
    // "+ picture" button
    RECT b = AddButtonRect(img);
    RoundBox(dc, b, t.panel, t.border, S(14));
    SetBkMode(dc, TRANSPARENT);
    HFONT of = (HFONT)SelectObject(dc, g.font);
    SetTextColor(dc, t.text);
    DrawTextW(dc, TRW(L"+ Картинка / GIF"), -1, &b, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    int sel = g.ov_sel;
    if (g.ov_drag == 1 && (g.ov_guide_x >= 0 || g.ov_guide_y >= 0)) {  // snap guides
        int fw, fh;
        FrameSize(fw, fh);
        HPEN gp = CreatePen(PS_DOT, 1, RGB(255, 80, 200));
        HGDIOBJ op = SelectObject(dc, gp);
        SetBkMode(dc, TRANSPARENT);
        if (g.ov_guide_x >= 0) {
            int x = img.left + (int)lround(g.ov_guide_x * (img.right - img.left) / fw);
            x = std::min<int>(x, img.right - 1);
            MoveToEx(dc, x, img.top, nullptr);
            LineTo(dc, x, img.bottom);
        }
        if (g.ov_guide_y >= 0) {
            int y = img.top + (int)lround(g.ov_guide_y * (img.bottom - img.top) / fh);
            y = std::min<int>(y, img.bottom - 1);
            MoveToEx(dc, img.left, y, nullptr);
            LineTo(dc, img.right, y);
        }
        SelectObject(dc, op);
        DeleteObject(gp);
    }
    if (sel >= 0 && sel < g_ovl.Count()) {
        POINT c[4];
        OverlayScreenCorners(sel, img, c);
        HPEN pen = Pen(t.accent, std::max(1, S(2)));
        HGDIOBJ op = SelectObject(dc, pen);
        POINT loop[5] = {c[0], c[1], c[2], c[3], c[0]};
        Polyline(dc, loop, 5);
        POINT rh = RotateHandle(c);
        POINT mid{(c[0].x + c[1].x) / 2, (c[0].y + c[1].y) / 2};
        MoveToEx(dc, mid.x, mid.y, nullptr);
        LineTo(dc, rh.x, rh.y);
        HBRUSH fill = CreateSolidBrush(t.accent);
        HGDIOBJ ob = SelectObject(dc, fill);
        int hs = S(5);
        for (auto& p : c) Rectangle(dc, p.x - hs, p.y - hs, p.x + hs + 1, p.y + hs + 1);
        Ellipse(dc, rh.x - hs - 1, rh.y - hs - 1, rh.x + hs + 2, rh.y + hs + 2);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(fill);
        DeleteObject(pen);
        // hint strip
        RECT hr{img.left, img.bottom - S(26), img.right, img.bottom};
        HBRUSH hb = CreateSolidBrush(RGB(0, 0, 0));
        FillRect(dc, &hr, hb);
        DeleteObject(hb);
        SetTextColor(dc, RGB(230, 230, 230));
        DrawTextW(dc, TRW(L"Тяни - двигать (липнет к краям, Ctrl - без) • уголки - размер • кружок - поворот • колесо - размер • ПКМ - меню • Del - удалить"),
                  -1, &hr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
    SelectObject(dc, of);
}

double Dist(double ax, double ay, double bx, double by) { return sqrt((ax - bx) * (ax - bx) + (ay - by) * (ay - by)); }

void AddOverlayFile(const std::wstring& src, double cx, double cy) {
    // keep a private copy so the overlay survives moving or deleting the original
    std::wstring name = src.substr(src.find_last_of(L"\\/") + 1);
    std::wstring dst = OverlayDir() + L"\\" + std::to_wstring(GetTickCount64()) + L"_" + name;
    if (!CopyFileW(src.c_str(), dst.c_str(), FALSE)) dst = src;
    auto img = std::make_shared<OverlayImage>();
    std::wstring err;
    if (!LoadOverlayImage(dst, *img, err)) {
        if (dst != src) DeleteFileW(dst.c_str());
        MessageBoxW(g.wnd, (std::wstring(TRW(L"Не получилось открыть картинку: ")) + name).c_str(), L"PhoneCam",
                    MB_ICONWARNING);
        return;
    }
    int fw, fh;
    FrameSize(fw, fh);
    OverlayLayer l;
    l.file = dst;
    l.cx = cx;
    l.cy = cy;
    // natural size if it is small, otherwise about a third of the frame
    l.size = std::min(0.35, std::max(0.05, (double)img->w / std::min(fw, fh)));
    g.ov_sel = g_ovl.Add(l, img);
    SaveOverlays();
    InvalidateRect(g.wnd, &g.preview_rc, FALSE);
}

void AddOverlayDialog() {
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW of{};
    of.lStructSize = sizeof of;
    of.hwndOwner = g.wnd;
    std::wstring filter = std::wstring(TRW(L"Картинки и GIF")) + L" (*.png;*.jpg;*.gif;*.webp;*.bmp)";
    filter.push_back(L'\0');
    filter += L"*.png;*.jpg;*.jpeg;*.gif;*.webp;*.bmp;*.tif;*.tiff;*.ico";
    filter.push_back(L'\0');
    filter.push_back(L'\0');
    of.lpstrFilter = filter.c_str();
    of.lpstrFile = file;
    of.nMaxFile = MAX_PATH;
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&of)) AddOverlayFile(file, 0.5, 0.5);
}

void OverlayChanged() {
    InvalidateRect(g.wnd, &g.preview_rc, FALSE);
}

// What is under the mouse: 1 move (inside the selection), 2 scale (corner), 3 rotate (handle), 0 nothing.
int OverlayHandleAt(POINT p, const RECT& img) {
    int sel = g.ov_sel;
    if (sel < 0 || sel >= g_ovl.Count()) return 0;
    POINT c[4];
    OverlayScreenCorners(sel, img, c);
    POINT rh = RotateHandle(c);
    int tol = S(9);
    if (Dist(p.x, p.y, rh.x, rh.y) <= tol) return 3;
    for (auto& q : c)
        if (Dist(p.x, p.y, q.x, q.y) <= tol) return 2;
    int fw, fh;
    FrameSize(fw, fh);
    double fx = (double)(p.x - img.left) / (img.right - img.left), fy = (double)(p.y - img.top) / (img.bottom - img.top);
    return g_ovl.HitTest(fx, fy, fw, fh) == sel ? 1 : 0;
}

bool OverlayMouseDown(POINT p) {
    RECT img;
    if (!PreviewImageRect(img) || !PtInRect(&img, p)) return false;
    SetFocus(g.wnd);
    RECT ab = AddButtonRect(img);
    if (PtInRect(&ab, p)) {
        AddOverlayDialog();
        return true;
    }
    int mode = OverlayHandleAt(p, img);
    if (!mode) {
        int fw, fh;
        FrameSize(fw, fh);
        double fx = (double)(p.x - img.left) / (img.right - img.left), fy = (double)(p.y - img.top) / (img.bottom - img.top);
        g.ov_sel = g_ovl.HitTest(fx, fy, fw, fh);
        mode = g.ov_sel >= 0 ? 1 : 0;
    }
    OverlayChanged();
    if (!mode) return true;
    OverlayLayer l = g_ovl.Get(g.ov_sel);
    g.ov_drag = mode;
    g.ov_p0 = p;
    g.ov_cx0 = l.cx;
    g.ov_cy0 = l.cy;
    g.ov_size0 = l.size;
    g.ov_rot0 = l.rot;
    SetCapture(g.wnd);
    return true;
}

void OverlayMouseMove(POINT p, bool shift) {
    if (!g.ov_drag || g.ov_sel < 0) return;
    RECT img;
    if (!PreviewImageRect(img)) return;
    OverlayLayer l = g_ovl.Get(g.ov_sel);
    double iw = img.right - img.left, ih = img.bottom - img.top;
    double ccx = img.left + g.ov_cx0 * iw, ccy = img.top + g.ov_cy0 * ih;  // centre on screen
    if (g.ov_drag == 1) {
        l.cx = std::max(-0.5, std::min(1.5, g.ov_cx0 + (p.x - g.ov_p0.x) / iw));
        l.cy = std::max(-0.5, std::min(1.5, g.ov_cy0 + (p.y - g.ov_p0.y) / ih));
        g.ov_guide_x = g.ov_guide_y = -1;
        if (GetKeyState(VK_CONTROL) >= 0) {  // magnet to the frame edges and centre lines (hold Ctrl to place freely, as in OBS)
            g_ovl.Set(g.ov_sel, l);
            int fw, fh;
            FrameSize(fw, fh);
            double x0, y0, x1, y1;
            OverlayBox(g.ov_sel, fw, fh, x0, y0, x1, y1);
            double tx = S(10) * fw / iw, ty = S(10) * fh / ih;  // ~10 screen pixels
            double best = tx, shift = 0;
            const double xs[3][2] = {{x0, 0}, {(x0 + x1) / 2, fw / 2.0}, {x1, (double)fw}};
            for (auto& c : xs)
                if (fabs(c[1] - c[0]) < best) { best = fabs(c[1] - c[0]); shift = c[1] - c[0]; g.ov_guide_x = c[1]; }
            l.cx += shift / fw;
            best = ty;
            shift = 0;
            const double ys[3][2] = {{y0, 0}, {(y0 + y1) / 2, fh / 2.0}, {y1, (double)fh}};
            for (auto& c : ys)
                if (fabs(c[1] - c[0]) < best) { best = fabs(c[1] - c[0]); shift = c[1] - c[0]; g.ov_guide_y = c[1]; }
            l.cy += shift / fh;
        }
    } else if (g.ov_drag == 2) {
        double d0 = std::max(2.0, Dist(g.ov_p0.x, g.ov_p0.y, ccx, ccy));
        l.size = std::max(0.02, std::min(4.0, g.ov_size0 * Dist(p.x, p.y, ccx, ccy) / d0));
    } else {
        double a0 = atan2(g.ov_p0.y - ccy, g.ov_p0.x - ccx), a1 = atan2(p.y - ccy, p.x - ccx);
        double r = g.ov_rot0 + (a1 - a0) * 180 / 3.14159265358979;
        r = fmod(fmod(r, 360) + 540, 360) - 180;
        if (shift) r = lround(r / 15) * 15.0;
        if (fabs(r) < 2 && !shift) r = 0;  // easy to get back to straight
        l.rot = r;
    }
    g_ovl.Set(g.ov_sel, l);
    OverlayChanged();
}

void OverlayMouseUp() {
    if (!g.ov_drag) return;
    g.ov_drag = 0;
    g.ov_guide_x = g.ov_guide_y = -1;
    OverlayChanged();
    ReleaseCapture();
    SaveOverlays();
}

bool OverlayWheel(POINT screen_pt, int delta) {
    POINT p = screen_pt;
    ScreenToClient(g.wnd, &p);
    RECT img;
    if (g.ov_sel < 0 || !PreviewImageRect(img) || !PtInRect(&img, p)) return false;
    OverlayLayer l = g_ovl.Get(g.ov_sel);
    l.size = std::max(0.02, std::min(4.0, l.size * pow(1.08, delta / 120.0)));
    g_ovl.Set(g.ov_sel, l);
    SaveOverlays();
    OverlayChanged();
    return true;
}

bool OverlayKey(WPARAM vk) {
    if (g.ov_sel < 0 || g.ov_sel >= g_ovl.Count()) return false;
    if (vk == VK_DELETE) {
        g_ovl.Remove(g.ov_sel);
        g.ov_sel = -1;
        SaveOverlays();
        OverlayChanged();
        return true;
    }
    if (vk == VK_ESCAPE) {
        g.ov_sel = -1;
        OverlayChanged();
        return true;
    }
    int dx = vk == VK_LEFT ? -1 : vk == VK_RIGHT ? 1 : 0, dy = vk == VK_UP ? -1 : vk == VK_DOWN ? 1 : 0;
    if (!dx && !dy) return false;
    int fw, fh;
    FrameSize(fw, fh);
    double step = (GetKeyState(VK_SHIFT) < 0) ? 10 : 1;
    OverlayLayer l = g_ovl.Get(g.ov_sel);
    l.cx += dx * step / fw;
    l.cy += dy * step / fh;
    g_ovl.Set(g.ov_sel, l);
    SaveOverlays();
    OverlayChanged();
    return true;
}

enum { IDM_OV_ADD = 41000, IDM_OV_FRONT, IDM_OV_UP, IDM_OV_DOWN, IDM_OV_BACK, IDM_OV_ROT0, IDM_OV_HIDE, IDM_OV_DEL,
       IDM_OV_CLEAR, IDM_OV_OP100, IDM_OV_OP75, IDM_OV_OP50, IDM_OV_OP25, IDM_OV_PLACE0 = 41050, IDM_OV_CROP = 41060, IDM_OV_LAYER0 = 41100 };

std::wstring LayerName(int i) {
    std::wstring f = g_ovl.Get(i).file;
    f = f.substr(f.find_last_of(L"\\/") + 1);
    size_t us = f.find(L'_');  // drop our time prefix
    if (us != std::wstring::npos && us > 0 && iswdigit(f[0])) f = f.substr(us + 1);
    return f;
}

// ---------- crop editor: a separate window to choose which part of a picture is shown ----------
struct CropEditor {
    HWND wnd = nullptr;
    int layer = -1;
    std::shared_ptr<OverlayImage> img;
    double l = 0, t = 0, r = 1, b = 1;   // crop (fractions of the picture)
    int aspect = 0;                      // 0 free, 1 1:1, 2 4:3, 3 16:9, 4 9:16, 5 original
    int drag = 0;                        // bit flags: 1 left, 2 top, 4 right, 8 bottom; 16 move; 32 new
    POINT p0{};
    double l0 = 0, t0 = 0, r0 = 1, b0 = 1;
    RECT img_rc{};                       // where the picture is drawn
    std::vector<uint8_t> base;           // picture over a checkerboard at display size (BGRA)
    int bw = 0, bh = 0;
    RECT btn[3]{}, asp[6]{};             // Reset / Cancel / Done, aspect chips
} g_crop;

const wchar_t* kAspectNames[6] = {L"", L"1:1", L"4:3", L"16:9", L"9:16", L""};

void CropLayout() {
    CropEditor& c = g_crop;
    RECT cr;
    GetClientRect(c.wnd, &cr);
    int bar = S(64), m = S(16);
    int aw = cr.right - 2 * m, ah = cr.bottom - bar - 2 * m;
    if (!c.img || aw <= 0 || ah <= 0) return;
    int w = aw, h = (int)((int64_t)aw * c.img->h / c.img->w);
    if (h > ah) { h = ah; w = (int)((int64_t)ah * c.img->w / c.img->h); }
    w = std::max(1, w);
    h = std::max(1, h);
    c.img_rc = {m + (aw - w) / 2, m + (ah - h) / 2, m + (aw - w) / 2 + w, m + (ah - h) / 2 + h};
    if (w != c.bw || h != c.bh) {
        c.bw = w;
        c.bh = h;
        c.base.assign((size_t)w * h * 4, 0);
        std::vector<uint8_t> src;
        c.img->Expand(0, src);
        int cell = S(8);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                int sx = (int)((int64_t)x * c.img->w / w), sy = (int)((int64_t)y * c.img->h / h);
                const uint8_t* s = &src[((size_t)sy * c.img->w + sx) * 4];
                int bg = ((x / cell + y / cell) & 1) ? 200 : 150;
                uint8_t* d = &c.base[((size_t)y * w + x) * 4];
                for (int k = 0; k < 3; k++) d[k] = (uint8_t)(s[k] + bg * (255 - s[3]) / 255);
                d[3] = 255;
            }
    }
    // bottom bar: aspect chips on the left, buttons on the right
    int by = cr.bottom - bar + S(16), bh2 = S(32);
    int x = m;
    for (int i = 0; i < 6; i++) {
        int cw = i == 0 || i == 5 ? S(96) : S(56);
        c.asp[i] = {x, by, x + cw, by + bh2};
        x += cw + S(6);
    }
    int bx = cr.right - m;
    const int bws[3] = {S(110), S(100), S(110)};  // Done, Cancel, Reset (right to left)
    for (int i = 2; i >= 0; i--) {
        int k = 2 - i;
        c.btn[i] = {bx - bws[k], by, bx, by + bh2};
        bx -= bws[k] + S(8);
    }
}

// crop rectangle in window pixels
RECT CropScreenRect() {
    CropEditor& c = g_crop;
    int w = c.img_rc.right - c.img_rc.left, h = c.img_rc.bottom - c.img_rc.top;
    return {c.img_rc.left + (LONG)lround(c.l * w), c.img_rc.top + (LONG)lround(c.t * h),
            c.img_rc.left + (LONG)lround(c.r * w), c.img_rc.top + (LONG)lround(c.b * h)};
}

double CropTargetAspect() {  // width / height in picture pixels, 0 = free
    CropEditor& c = g_crop;
    switch (c.aspect) {
    case 1: return 1.0;
    case 2: return 4.0 / 3;
    case 3: return 16.0 / 9;
    case 4: return 9.0 / 16;
    case 5: return (double)c.img->w / c.img->h;
    }
    return 0;
}

// Makes the crop fit the chosen aspect ratio (keeps the centre, stays inside the picture).
void CropApplyAspect() {
    CropEditor& c = g_crop;
    double a = CropTargetAspect();
    if (a <= 0) return;
    double W = c.img->w, H = c.img->h;
    double cw = (c.r - c.l) * W, ch = (c.b - c.t) * H;
    double mx = (c.l + c.r) / 2 * W, my = (c.t + c.b) / 2 * H;
    if (cw / ch > a) cw = ch * a; else ch = cw / a;
    // fit inside
    double s = std::min({1.0, W / cw, H / ch});
    cw *= s;
    ch *= s;
    mx = std::max(cw / 2, std::min(W - cw / 2, mx));
    my = std::max(ch / 2, std::min(H - ch / 2, my));
    c.l = (mx - cw / 2) / W;
    c.r = (mx + cw / 2) / W;
    c.t = (my - ch / 2) / H;
    c.b = (my + ch / 2) / H;
}

void PaintCrop(HDC wdc) {
    CropEditor& c = g_crop;
    const Theme& th = T();
    RECT cr;
    GetClientRect(c.wnd, &cr);
    HDC dc = CreateCompatibleDC(wdc);
    HBITMAP bm = CreateCompatibleBitmap(wdc, cr.right, cr.bottom);
    HGDIOBJ obm = SelectObject(dc, bm);
    HBRUSH bg = CreateSolidBrush(th.bg);
    FillRect(dc, &cr, bg);
    DeleteObject(bg);
    if (c.bw > 0) {
        // picture, darkened outside the crop
        std::vector<uint8_t> buf = c.base;
        int x0 = (int)lround(c.l * c.bw), x1 = (int)lround(c.r * c.bw), y0 = (int)lround(c.t * c.bh), y1 = (int)lround(c.b * c.bh);
        for (int y = 0; y < c.bh; y++)
            for (int x = 0; x < c.bw; x++)
                if (x < x0 || x >= x1 || y < y0 || y >= y1) {
                    uint8_t* d = &buf[((size_t)y * c.bw + x) * 4];
                    d[0] = d[0] * 3 / 10;
                    d[1] = d[1] * 3 / 10;
                    d[2] = d[2] * 3 / 10;
                }
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = c.bw;
        bi.bmiHeader.biHeight = -c.bh;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        SetDIBitsToDevice(dc, c.img_rc.left, c.img_rc.top, c.bw, c.bh, 0, 0, 0, c.bh, buf.data(), &bi, DIB_RGB_COLORS);
        // crop frame, thirds and handles
        RECT q = CropScreenRect();
        HPEN pen = Pen(th.accent, std::max(1, S(2)));
        HGDIOBJ op = SelectObject(dc, pen);
        HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
        Rectangle(dc, q.left, q.top, q.right, q.bottom);
        SelectObject(dc, op);
        DeleteObject(pen);
        HPEN thin = CreatePen(PS_DOT, 1, RGB(255, 255, 255));
        SelectObject(dc, thin);
        SetBkMode(dc, TRANSPARENT);
        for (int k = 1; k <= 2; k++) {
            int x = q.left + (q.right - q.left) * k / 3, y = q.top + (q.bottom - q.top) * k / 3;
            MoveToEx(dc, x, q.top, nullptr);
            LineTo(dc, x, q.bottom);
            MoveToEx(dc, q.left, y, nullptr);
            LineTo(dc, q.right, y);
        }
        SelectObject(dc, op);
        DeleteObject(thin);
        HBRUSH hb = CreateSolidBrush(th.accent);
        SelectObject(dc, hb);
        SelectObject(dc, GetStockObject(NULL_PEN));
        int hs = S(5), mx = (q.left + q.right) / 2, my = (q.top + q.bottom) / 2;
        POINT hp[8] = {{q.left, q.top}, {mx, q.top}, {q.right, q.top}, {q.right, my},
                       {q.right, q.bottom}, {mx, q.bottom}, {q.left, q.bottom}, {q.left, my}};
        for (auto& p : hp) Rectangle(dc, p.x - hs, p.y - hs, p.x + hs + 2, p.y + hs + 2);
        SelectObject(dc, ob);
        DeleteObject(hb);
        // size in picture pixels
        wchar_t sz[64];
        swprintf(sz, 64, L"%d × %d", (int)lround((c.r - c.l) * c.img->w), (int)lround((c.b - c.t) * c.img->h));
        HFONT of = (HFONT)SelectObject(dc, g.font);
        RECT tr{q.left, q.top - S(22), q.right, q.top - S(2)};
        if (tr.top < 0) tr = {q.left, q.top + S(4), q.right, q.top + S(24)};
        SetTextColor(dc, th.text);
        DrawTextW(dc, sz, -1, &tr, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
        SelectObject(dc, of);
    }
    // bottom bar
    HFONT of = (HFONT)SelectObject(dc, g.font);
    SetBkMode(dc, TRANSPARENT);
    for (int i = 0; i < 6; i++) {
        bool on = c.aspect == i;
        RoundBox(dc, c.asp[i], on ? th.accent : th.panel, on ? th.accent : th.border, S(16));
        SetTextColor(dc, on ? th.accent_text : th.text);
        const wchar_t* name = i == 0 ? TRW(L"Свободно") : i == 5 ? TRW(L"Как у картинки") : kAspectNames[i];
        DrawTextW(dc, name, -1, &c.asp[i], DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    const wchar_t* bt[3] = {TRW(L"Сбросить"), TRW(L"Отмена"), TRW(L"Готово")};
    for (int i = 0; i < 3; i++) {
        bool primary = i == 2;
        RoundBox(dc, c.btn[i], primary ? th.accent : th.panel, primary ? th.accent : th.border, S(8));
        SetTextColor(dc, primary ? th.accent_text : th.text);
        DrawTextW(dc, bt[i], -1, &c.btn[i], DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    SelectObject(dc, of);
    BitBlt(wdc, 0, 0, cr.right, cr.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, obm);
    DeleteObject(bm);
    DeleteDC(dc);
}

// Applies the crop to the layer so the part that stays keeps its place and size in the video.
void CropFinish(bool apply) {
    CropEditor& c = g_crop;
    if (apply && c.layer >= 0 && c.layer < g_ovl.Count() && g_ovl.Image(c.layer) == c.img) {
        OverlayLayer L = g_ovl.Get(c.layer);
        int fw, fh;
        FrameSize(fw, fh);
        double mn = std::min(fw, fh);
        double ow = std::max(1e-6, L.crop_r - L.crop_l), nw = std::max(1e-6, c.r - c.l);
        double k = L.size * mn / (ow * c.img->w);  // video pixels per picture pixel
        double u = ((c.l + c.r) / 2 - (L.crop_l + L.crop_r) / 2) * c.img->w * k;
        double v = ((c.t + c.b) / 2 - (L.crop_t + L.crop_b) / 2) * c.img->h * k;
        double rad = L.rot * 3.14159265358979 / 180;
        L.cx += (u * cos(rad) - v * sin(rad)) / fw;
        L.cy += (u * sin(rad) + v * cos(rad)) / fh;
        L.size = std::max(0.02, k * nw * c.img->w / mn);
        L.crop_l = c.l;
        L.crop_t = c.t;
        L.crop_r = c.r;
        L.crop_b = c.b;
        g_ovl.Set(c.layer, L);
        SaveOverlays();
    }
    EnableWindow(g.wnd, TRUE);
    HWND w = c.wnd;
    c.wnd = nullptr;
    c.img.reset();
    c.base.clear();
    c.bw = c.bh = 0;
    if (w) DestroyWindow(w);
    SetForegroundWindow(g.wnd);
    OverlayChanged();
}

int CropHitEdges(POINT p) {
    RECT q = CropScreenRect();
    int tol = S(9), f = 0;
    bool inx = p.x >= q.left - tol && p.x <= q.right + tol, iny = p.y >= q.top - tol && p.y <= q.bottom + tol;
    if (iny && abs(p.x - q.left) <= tol) f |= 1;
    if (inx && abs(p.y - q.top) <= tol) f |= 2;
    if (iny && abs(p.x - q.right) <= tol) f |= 4;
    if (inx && abs(p.y - q.bottom) <= tol) f |= 8;
    if (!f && PtInRect(&q, p)) f = 16;
    return f;
}

LRESULT CALLBACK CropProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    CropEditor& c = g_crop;
    if (!c.wnd && c.img && m != WM_NCDESTROY && m != WM_DESTROY) c.wnd = w;  // messages that arrive while it is being created
    switch (m) {
    case WM_SIZE:
        if (c.img) CropLayout();
        InvalidateRect(w, nullptr, FALSE);
        return 0;
    case WM_GETMINMAXINFO: {
        auto* mm = (MINMAXINFO*)lp;
        mm->ptMinTrackSize = {S(720), S(420)};
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps);
        PaintCrop(dc);
        EndPaint(w, &ps);
        return 0;
    }
    case WM_LBUTTONDOWN: {
        POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
        for (int i = 0; i < 6; i++)
            if (PtInRect(&c.asp[i], p)) {
                c.aspect = i;
                CropApplyAspect();
                InvalidateRect(w, nullptr, FALSE);
                return 0;
            }
        if (PtInRect(&c.btn[0], p)) {  // reset
            c.l = c.t = 0;
            c.r = c.b = 1;
            c.aspect = 0;
            InvalidateRect(w, nullptr, FALSE);
            return 0;
        }
        if (PtInRect(&c.btn[1], p)) { CropFinish(false); return 0; }
        if (PtInRect(&c.btn[2], p)) { CropFinish(true); return 0; }
        int f = CropHitEdges(p);
        if (!f) {
            if (!PtInRect(&c.img_rc, p)) return 0;
            f = 32;  // draw a new rectangle from here
        }
        c.drag = f;
        c.p0 = p;
        c.l0 = c.l;
        c.t0 = c.t;
        c.r0 = c.r;
        c.b0 = c.b;
        SetCapture(w);
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (!c.drag) return 0;
        POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
        double iw = c.img_rc.right - c.img_rc.left, ih = c.img_rc.bottom - c.img_rc.top;
        double fx = std::max(0.0, std::min(1.0, (p.x - c.img_rc.left) / iw));
        double fy = std::max(0.0, std::min(1.0, (p.y - c.img_rc.top) / ih));
        const double mins = 0.02;
        double a = CropTargetAspect();
        double W = c.img->w, H = c.img->h;
        if (c.drag == 16) {  // move
            double dx = (p.x - c.p0.x) / iw, dy = (p.y - c.p0.y) / ih;
            double cw = c.r0 - c.l0, ch = c.b0 - c.t0;
            c.l = std::max(0.0, std::min(1 - cw, c.l0 + dx));
            c.t = std::max(0.0, std::min(1 - ch, c.t0 + dy));
            c.r = c.l + cw;
            c.b = c.t + ch;
        } else if (c.drag == 32) {  // new rectangle
            double ax = std::max(0.0, std::min(1.0, (c.p0.x - c.img_rc.left) / iw));
            double ay = std::max(0.0, std::min(1.0, (c.p0.y - c.img_rc.top) / ih));
            double cw = fabs(fx - ax), ch = fabs(fy - ay);
            if (a > 0) {  // keep the ratio, follow the larger movement
                if (cw * W / (ch * H + 1e-9) > a) ch = cw * W / a / H; else cw = ch * H * a / W;
            }
            double nl = fx < ax ? ax - cw : ax, nt = fy < ay ? ay - ch : ay;
            if (cw > mins && ch > mins && nl >= 0 && nt >= 0 && nl + cw <= 1.0001 && nt + ch <= 1.0001) {
                c.l = nl;
                c.t = nt;
                c.r = nl + cw;
                c.b = nt + ch;
            }
        } else {  // edges / corners
            double nl = c.l0, nt = c.t0, nr = c.r0, nb = c.b0;
            if (c.drag & 1) nl = std::min(fx, nr - mins);
            if (c.drag & 4) nr = std::max(fx, nl + mins);
            if (c.drag & 2) nt = std::min(fy, nb - mins);
            if (c.drag & 8) nb = std::max(fy, nt + mins);
            if (a > 0) {
                double cw = (nr - nl) * W, ch = (nb - nt) * H;
                bool horiz = (c.drag & 5) != 0, vert = (c.drag & 10) != 0;
                if (horiz && !vert) ch = cw / a;
                else if (vert && !horiz) cw = ch * a;
                else if (cw / ch > a) ch = cw / a;
                else cw = ch * a;
                // anchor the opposite side
                if (c.drag & 1) nl = nr - cw / W; else nr = nl + cw / W;
                if (c.drag & 2) nt = nb - ch / H; else if (c.drag & 8) nb = nt + ch / H;
                else { double my = (c.t0 + c.b0) / 2; nt = my - ch / H / 2; nb = my + ch / H / 2; }
                if (!horiz) { double mx = (c.l0 + c.r0) / 2; nl = mx - cw / W / 2; nr = mx + cw / W / 2; }
                if (nl < 0 || nt < 0 || nr > 1.0001 || nb > 1.0001) return 0;  // would leave the picture
            }
            c.l = nl;
            c.t = nt;
            c.r = nr;
            c.b = nb;
        }
        InvalidateRect(w, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONUP:
        if (c.drag) {
            c.drag = 0;
            ReleaseCapture();
        }
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            POINT p;
            GetCursorPos(&p);
            ScreenToClient(w, &p);
            int f = c.drag ? c.drag : CropHitEdges(p);
            LPCWSTR cur = IDC_ARROW;
            if (f == 16) cur = IDC_SIZEALL;
            else if (f == 32 || (!f && PtInRect(&c.img_rc, p))) cur = IDC_CROSS;
            else if (f == 1 || f == 4) cur = IDC_SIZEWE;
            else if (f == 2 || f == 8) cur = IDC_SIZENS;
            else if (f == 3 || f == 12) cur = IDC_SIZENWSE;
            else if (f == 6 || f == 9) cur = IDC_SIZENESW;
            for (auto& r : c.btn)
                if (PtInRect(&r, p)) cur = IDC_HAND;
            for (auto& r : c.asp)
                if (PtInRect(&r, p)) cur = IDC_HAND;
            SetCursor(LoadCursorW(nullptr, cur));
            return TRUE;
        }
        break;
    case WM_KEYDOWN:
        if (wp == VK_RETURN) CropFinish(true);
        else if (wp == VK_ESCAPE) CropFinish(false);
        return 0;
    case WM_CLOSE:
        CropFinish(false);
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

void OpenCropEditor(int layer) {
    if (g_crop.wnd || layer < 0 || layer >= g_ovl.Count()) return;
    auto img = g_ovl.Image(layer);
    if (!img || img->frames.empty()) return;
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = CropProc;
        wc.hInstance = g.inst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(g.inst, MAKEINTRESOURCEW(1));
        wc.lpszClassName = L"PhoneCamCrop";
        RegisterClassExW(&wc);
        reg = true;
    }
    CropEditor& c = g_crop;
    OverlayLayer L = g_ovl.Get(layer);
    c.layer = layer;
    c.img = img;
    c.l = L.crop_l;
    c.t = L.crop_t;
    c.r = L.crop_r;
    c.b = L.crop_b;
    c.aspect = 0;
    c.drag = 0;
    RECT mr;
    GetWindowRect(g.wnd, &mr);
    int ww = S(820), wh = S(640);
    c.wnd = CreateWindowExW(0, L"PhoneCamCrop", (std::wstring(TRW(L"Обрезка картинки")) + L" - " + LayerName(layer)).c_str(),
                            WS_OVERLAPPEDWINDOW & ~WS_MINIMIZEBOX, (mr.left + mr.right - ww) / 2, (mr.top + mr.bottom - wh) / 2,
                            ww, wh, g.wnd, nullptr, g.inst, nullptr);
    ApplyTitleBarTheme(c.wnd);
    CropLayout();
    EnableWindow(g.wnd, FALSE);  // modal
    ShowWindow(c.wnd, SW_SHOW);
    SetFocus(c.wnd);
}

bool OverlayContextMenu(POINT p) {
    RECT img;
    if (!PreviewImageRect(img) || !PtInRect(&img, p)) return false;
    int fw, fh;
    FrameSize(fw, fh);
    double fx = (double)(p.x - img.left) / (img.right - img.left), fy = (double)(p.y - img.top) / (img.bottom - img.top);
    int hit = g_ovl.HitTest(fx, fy, fw, fh);
    if (hit >= 0) g.ov_sel = hit;
    OverlayChanged();
    HMENU m = CreatePopupMenu();
    if (hit >= 0) {
        OverlayLayer l = g_ovl.Get(hit);
        HMENU op = CreatePopupMenu();
        const int ops[4] = {100, 75, 50, 25};
        for (int k = 0; k < 4; k++)
            AppendMenuW(op, MF_STRING | (lround(l.opacity * 100) == ops[k] ? MF_CHECKED : 0), IDM_OV_OP100 + k,
                        (std::to_wstring(ops[k]) + L"%").c_str());
        HMENU pl = CreatePopupMenu();
        const wchar_t* names[9] = {TRW(L"Слева сверху"), TRW(L"Сверху по центру"), TRW(L"Справа сверху"),
                                   TRW(L"Слева по центру"), TRW(L"По центру"), TRW(L"Справа по центру"),
                                   TRW(L"Слева снизу"), TRW(L"Снизу по центру"), TRW(L"Справа снизу")};
        for (int k = 0; k < 9; k++) {
            AppendMenuW(pl, MF_STRING, IDM_OV_PLACE0 + k, names[k]);
            if (k == 2 || k == 5) AppendMenuW(pl, MF_SEPARATOR, 0, nullptr);
        }
        AppendMenuW(m, MF_STRING, IDM_OV_CROP, TRW(L"Обрезать…"));
        AppendMenuW(m, MF_POPUP, (UINT_PTR)pl, TRW(L"Расположить"));
        AppendMenuW(m, MF_POPUP, (UINT_PTR)op, TRW(L"Прозрачность"));
        AppendMenuW(m, MF_STRING | (l.rot == 0 ? MF_GRAYED : 0), IDM_OV_ROT0, TRW(L"Убрать поворот"));
        AppendMenuW(m, MF_STRING, IDM_OV_HIDE, TRW(L"Скрыть"));
        AppendMenuW(m, MF_STRING, IDM_OV_DEL, TRW(L"Удалить"));
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(m, MF_STRING, IDM_OV_ADD, TRW(L"Добавить картинку / GIF…"));
    int n = g_ovl.Count();
    if (n > 0) {
        HMENU lm = CreatePopupMenu();
        for (int i = n - 1; i >= 0; i--)
            AppendMenuW(lm, MF_STRING | (g_ovl.Get(i).visible ? MF_CHECKED : 0), IDM_OV_LAYER0 + i, LayerName(i).c_str());
        AppendMenuW(m, MF_POPUP, (UINT_PTR)lm, TRW(L"Картинки (показать / скрыть)"));
        AppendMenuW(m, MF_STRING, IDM_OV_CLEAR, TRW(L"Удалить все картинки"));
    }
    POINT sp = p;
    ClientToScreen(g.wnd, &sp);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, sp.x, sp.y, 0, g.wnd, nullptr);
    DestroyMenu(m);
    int sel = g.ov_sel;
    OverlayLayer l = g_ovl.Get(sel);
    switch (cmd) {
    case 0: return true;
    case IDM_OV_ADD: AddOverlayDialog(); return true;
    case IDM_OV_CROP: OpenCropEditor(sel); return true;
    case IDM_OV_FRONT: g_ovl.MoveTo(sel, n - 1); g.ov_sel = n - 1; break;
    case IDM_OV_UP: g_ovl.MoveTo(sel, sel + 1); g.ov_sel = std::min(n - 1, sel + 1); break;
    case IDM_OV_DOWN: g_ovl.MoveTo(sel, sel - 1); g.ov_sel = std::max(0, sel - 1); break;
    case IDM_OV_BACK: g_ovl.MoveTo(sel, 0); g.ov_sel = 0; break;
    case IDM_OV_ROT0: l.rot = 0; g_ovl.Set(sel, l); break;
    case IDM_OV_HIDE: l.visible = false; g_ovl.Set(sel, l); g.ov_sel = -1; break;
    case IDM_OV_DEL: g_ovl.Remove(sel); g.ov_sel = -1; break;
    case IDM_OV_CLEAR:
        if (MessageBoxW(g.wnd, TRW(L"Удалить все картинки с видео?"), L"PhoneCam", MB_YESNO | MB_ICONQUESTION) != IDYES)
            return true;
        g_ovl.Clear();
        g.ov_sel = -1;
        break;
    default:
        if (cmd >= IDM_OV_PLACE0 && cmd < IDM_OV_PLACE0 + 9) {
            // 3x3 grid: column 0 left / 1 centre / 2 right, row 0 top / 1 middle / 2 bottom, flush with the edges
            int k = cmd - IDM_OV_PLACE0, col = k % 3, row = k / 3;
            int fw, fh;
            FrameSize(fw, fh);
            double x0, y0, x1, y1;
            OverlayBox(sel, fw, fh, x0, y0, x1, y1);
            double bw = x1 - x0, bh = y1 - y0;
            double tx = col == 0 ? bw / 2 : col == 1 ? fw / 2.0 : fw - bw / 2;
            double ty = row == 0 ? bh / 2 : row == 1 ? fh / 2.0 : fh - bh / 2;
            l.cx = tx / fw;
            l.cy = ty / fh;
            g_ovl.Set(sel, l);
        } else if (cmd >= IDM_OV_OP100 && cmd <= IDM_OV_OP25) {
            l.opacity = (100 - 25 * (cmd - IDM_OV_OP100)) / 100.0;
            g_ovl.Set(sel, l);
        } else if (cmd >= IDM_OV_LAYER0 && cmd < IDM_OV_LAYER0 + n) {
            int i = cmd - IDM_OV_LAYER0;
            OverlayLayer li = g_ovl.Get(i);
            li.visible = !li.visible;
            g_ovl.Set(i, li);
            if (!li.visible && g.ov_sel == i) g.ov_sel = -1;
        }
    }
    SaveOverlays();
    OverlayChanged();
    return true;
}

void OverlayDrop(HDROP drop) {
    POINT p;
    DragQueryPoint(drop, &p);
    RECT img;
    double cx = 0.5, cy = 0.5;
    if (PreviewImageRect(img) && PtInRect(&img, p)) {
        cx = (double)(p.x - img.left) / (img.right - img.left);
        cy = (double)(p.y - img.top) / (img.bottom - img.top);
    }
    UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    for (UINT i = 0; i < n; i++) {
        wchar_t f[MAX_PATH];
        if (DragQueryFileW(drop, i, f, MAX_PATH)) AddOverlayFile(f, cx + i * 0.03, cy + i * 0.03);
    }
    DragFinish(drop);
}

LPCWSTR OverlayCursor(POINT p) {
    RECT img;
    if (!PreviewImageRect(img) || !PtInRect(&img, p)) return nullptr;
    RECT ab = AddButtonRect(img);
    if (PtInRect(&ab, p)) return IDC_HAND;
    switch (g.ov_drag ? g.ov_drag : OverlayHandleAt(p, img)) {
    case 1: return IDC_SIZEALL;
    case 2: return IDC_SIZENWSE;
    case 3: return IDC_CROSS;
    }
    return nullptr;
}

void PaintPreviewInner(HDC dc);

// Draws the preview through an off-screen bitmap (no flicker under the overlay frame and handles).
void PaintPreview(HDC wdc) {
    RECT r = g.preview_rc;
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return;
    HDC dc = CreateCompatibleDC(wdc);
    HBITMAP bm = CreateCompatibleBitmap(wdc, w, h);
    HGDIOBJ ob = SelectObject(dc, bm);
    SetViewportOrgEx(dc, -r.left, -r.top, nullptr);
    PaintPreviewInner(dc);
    RECT img;
    if (PreviewImageRect(img)) PaintOverlayUi(dc, img);
    SetViewportOrgEx(dc, 0, 0, nullptr);
    BitBlt(wdc, r.left, r.top, w, h, dc, 0, 0, SRCCOPY);
    SelectObject(dc, ob);
    DeleteObject(bm);
    DeleteDC(dc);
}

void PaintPreviewInner(HDC dc) {
    const Theme& t = T();
    RECT r = g.preview_rc;
    HBRUSH bg = CreateSolidBrush(t.preview);
    std::lock_guard<std::mutex> lk(g.pmu);
    int aw = r.right - r.left, ah = r.bottom - r.top;
    if (g.pw > 0 && g.ph > 0) {
        int x = r.left + (aw - g.pw) / 2, y = r.top + (ah - g.ph) / 2;
        RECT b1{r.left, r.top, r.right, y}, b2{r.left, y + g.ph, r.right, r.bottom};
        RECT b3{r.left, y, x, y + g.ph}, b4{x + g.pw, y, r.right, y + g.ph};
        for (RECT* rr : {&b1, &b2, &b3, &b4}) FillRect(dc, rr, bg);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = g.pw;
        bi.bmiHeader.biHeight = -g.ph;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        SetDIBitsToDevice(dc, x, y, g.pw, g.ph, 0, 0, 0, g.ph, g.pbuf.data(), &bi, DIB_RGB_COLORS);
    } else if (Checked(IDC_TG)) {
        FillRect(dc, &r, bg);
        PaintTgPairing(dc, r);
    } else {
        FillRect(dc, &r, bg);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, t.preview_text);
        HFONT old = (HFONT)SelectObject(dc, g.font);
        const wchar_t* tx = g.connected
            ? TRW(L"Ждём картинку с телефона…")
            : TRW(L"1. Открой PhoneCam на телефоне (телефон и ПК в одной Wi-Fi сети)\n"
              L"2. Впиши IP с экрана телефона или нажми «Найти»\n"
              L"3. Нажми «Подключить»\n\n"
              L"Для USB: включи на телефоне «Отладку по USB» и положи adb.exe рядом с программой.");
        RECT tr = r;
        InflateRect(&tr, -S(30), -S(30));
        RECT calc = tr;
        int th = DrawTextW(dc, tx, -1, &calc, DT_CENTER | DT_WORDBREAK | DT_CALCRECT);
        tr.top = r.top + (ah - th) / 2;
        DrawTextW(dc, tx, -1, &tr, DT_CENTER | DT_WORDBREAK);
        SelectObject(dc, old);
    }
    DeleteObject(bg);
}

void UpdateOrientButton() {
    SetWindowTextW(g.h[IDC_ORIENT - 100], g.portrait ? TRW(L"Вертикально") : TRW(L"Горизонтально"));
    InvalidateRect(g.h[IDC_ORIENT - 100], nullptr, FALSE);
}


// ---------- image settings window (gear button) ----------
struct Choice { int value; const wchar_t* name; };
const Choice kWb[] = {{1, TRW(L"Авто")}, {5, TRW(L"Дневной свет")}, {6, TRW(L"Облачно")}, {2, TRW(L"Лампа накаливания")},
                      {3, TRW(L"Люминесцентная лампа")}};
const Choice kEdge[] = {{-1, TRW(L"Как в камере")}, {0, TRW(L"Выключена")}, {1, TRW(L"Обычная")}, {2, TRW(L"Высокая")}};
const Choice kNr[] = {{-1, TRW(L"Как в камере")}, {0, TRW(L"Выключено")}, {1, TRW(L"Обычное")}, {2, TRW(L"Сильное")}};

constexpr int kSetW = 420;

void FillChoice(int id, const Choice* c, int n, int cur) {
    HWND cb = g.h[id - 100];
    SendMessageW(cb, CB_RESETCONTENT, 0, 0);
    int sel = 0;
    for (int i = 0; i < n; i++) {
        int idx = (int)SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)c[i].name);
        SendMessageW(cb, CB_SETITEMDATA, idx, c[i].value);
        if (c[i].value == cur) sel = idx;
    }
    SendMessageW(cb, CB_SETCURSEL, sel, 0);
}

int ChoiceValue(int id) {
    int i = (int)SendMessageW(g.h[id - 100], CB_GETCURSEL, 0, 0);
    return i < 0 ? 0 : (int)SendMessageW(g.h[id - 100], CB_GETITEMDATA, i, 0);
}

HWND Slider(int id, int x, int y, int w, int lo, int hi, int v) {
    HWND t = Make(L"PhoneCamSlider", L"", WS_TABSTOP, x, y, w, 30, id);
    SendMessageW(t, TBM_SETRANGE, TRUE, MAKELPARAM(lo, hi));
    SendMessageW(t, TBM_SETPOS, TRUE, v);
    return t;
}

int SliderPos(int id) { return (int)SendMessageW(g.h[id - 100], TBM_GETPOS, 0, 0); }

void UpdateValueLabels() {
    wchar_t b[32];
    swprintf(b, 32, L"%+.1f EV", g.ev10 / 10.0);
    SetWindowTextW(g.h[IDS_EV_VAL - 100], b);
    swprintf(b, 32, L"%+d", g.adj.brightness);
    SetWindowTextW(g.h[IDS_BRI_VAL - 100], b);
    swprintf(b, 32, L"%+d", g.adj.contrast);
    SetWindowTextW(g.h[IDS_CON_VAL - 100], b);
    swprintf(b, 32, L"%+d", g.adj.saturation);
    SetWindowTextW(g.h[IDS_SAT_VAL - 100], b);
    swprintf(b, 32, L"%.2f", g.adj.gamma / 100.0);
    SetWindowTextW(g.h[IDS_GAM_VAL - 100], b);
    swprintf(b, 32, g.adj.temperature < 0 ? TRW(L"холодн. %d") : g.adj.temperature > 0 ? TRW(L"тёпл. %d") : L"0", abs(g.adj.temperature));
    SetWindowTextW(g.h[IDS_TMP_VAL - 100], b);
    swprintf(b, 32, L"%d", g.adj.sharpness);
    SetWindowTextW(g.h[IDS_SHP_VAL - 100], b);
}

void SendCameraControls() {
    if (!g.connected) return;
    for (auto& c : CameraCommands()) g.client.SendCommand(c);
}

void SyncSettingsControls() {
    SendMessageW(g.h[IDS_EV - 100], TBM_SETPOS, TRUE, g.ev10);
    FillChoice(IDS_WB, kWb, 5, g.wb);
    FillChoice(IDS_EDGE, kEdge, 4, g.edge);
    FillChoice(IDS_NR, kNr, 4, g.nr);
    SetCheck(IDS_AELOCK, g.ae_lock);
    SetCheck(IDS_AWBLOCK, g.awb_lock);
    SendMessageW(g.h[IDS_BRI - 100], TBM_SETPOS, TRUE, g.adj.brightness);
    SendMessageW(g.h[IDS_CON - 100], TBM_SETPOS, TRUE, g.adj.contrast);
    SendMessageW(g.h[IDS_SAT - 100], TBM_SETPOS, TRUE, g.adj.saturation);
    SendMessageW(g.h[IDS_GAM - 100], TBM_SETPOS, TRUE, g.adj.gamma);
    SendMessageW(g.h[IDS_SHP - 100], TBM_SETPOS, TRUE, g.adj.sharpness);
    SendMessageW(g.h[IDS_TMP - 100], TBM_SETPOS, TRUE, g.adj.temperature);
    UpdateValueLabels();
}

void ExitApp();

void BuildSettingsUi(HWND wnd) {
    g.make_parent = wnd;
    const int L = 20, LW = 128, SX = 140, SW = 196, VX = 344;
    int y = 16;
    Label(TRW(L"Язык"), L, y + 3, LW, g.bold, 2);
    {
        HWND cb = Combo(IDS_LANG, SX, y, 250);
        for (const wchar_t* n : {TRW(L"Авто (как в Windows)"), L"Русский", L"English", L"Українська"})
            SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)n);
        wchar_t v[16] = L"";
        GetPrivateProfileStringW(L"phonecam", L"lang", L"auto", v, 16, g.ini.c_str());
        std::wstring lv(v);
        SendMessageW(cb, CB_SETCURSEL, lv == L"ru" ? 1 : lv == L"en" ? 2 : lv == L"uk" ? 3 : 0, 0);
    }
    y += 44;
    Label(TRW(L"Камера телефона"), L, y, 360, g.bold, 2);
    y += 28;
    Label(TRW(L"Экспозиция"), L, y + 4, LW);
    Slider(IDS_EV, SX, y, SW, -30, 30, 0);
    Make(L"STATIC", L"", SS_LEFT, VX, y + 4, 60, 20, IDS_EV_VAL);
    SetPropW(g.h[IDS_EV_VAL - 100], L"pc_kind", (HANDLE)(INT_PTR)2);
    y += 36;
    Label(TRW(L"Баланс белого"), L, y + 3, LW);
    Combo(IDS_WB, SX, y, 250);
    y += 34;
    Label(TRW(L"Резкость камеры"), L, y + 3, LW);
    Combo(IDS_EDGE, SX, y, 250);
    y += 34;
    Label(TRW(L"Шумоподавление"), L, y + 3, LW);
    Combo(IDS_NR, SX, y, 250);
    y += 36;
    CheckBox(IDS_AELOCK, TRW(L"Зафиксировать экспозицию"), L, y, 360);
    y += 26;
    CheckBox(IDS_AWBLOCK, TRW(L"Зафиксировать баланс белого"), L, y, 360);
    y += 28;
    Label(TRW(L"Это делает сама камера телефона, поэтому качество не теряется. Если телефон что-то не "
          L"поддерживает, настройка просто не сработает. Резкость и шумоподавление не работают в режиме 60 FPS."),
          L, y, 380, nullptr, 1, 52);
    y += 64;

    Label(TRW(L"Обработка на ПК"), L, y, 360, g.bold, 2);
    y += 28;
    struct Row { const wchar_t* name; int id, val, lo, hi; };
    Row rows[] = {{TRW(L"Яркость"), IDS_BRI, IDS_BRI_VAL, -100, 100}, {TRW(L"Контраст"), IDS_CON, IDS_CON_VAL, -100, 100},
                  {TRW(L"Насыщенность"), IDS_SAT, IDS_SAT_VAL, -100, 100}, {TRW(L"Гамма"), IDS_GAM, IDS_GAM_VAL, 50, 200},
                  {TRW(L"Температура"), IDS_TMP, IDS_TMP_VAL, -100, 100}, {TRW(L"Резкость"), IDS_SHP, IDS_SHP_VAL, 0, 100}};
    for (auto& r : rows) {
        Label(r.name, L, y + 4, LW);
        Slider(r.id, SX, y, SW, r.lo, r.hi, 0);
        Make(L"STATIC", L"", SS_LEFT, VX - 4, y + 4, 74, 20, r.val);
        SetPropW(g.h[r.val - 100], L"pc_kind", (HANDLE)(INT_PTR)2);
        y += 34;
    }
    Label(TRW(L"Применяется к вебке «PhoneCam» и превью. Работает с любым телефоном."), L, y, 380, nullptr, 1, 36);
    y += 40;
    Label(TRW(L"Виртуальная вебка"), L, y, 360, g.bold, 2);
    y += 26;
    Make(L"STATIC", L"", SS_LEFT, L, y, 380, 40, IDS_VCAM_STATE);
    SetPropW(g.h[IDS_VCAM_STATE - 100], L"pc_kind", (HANDLE)(INT_PTR)2);
    y += 44;
    Button(IDS_VCAM_BTN, L"", L, y, 380, 36);
    Make(L"PhoneCamProgress", L"", 0, L, y, 380, 36, IDS_VCAM_PROG);
    ShowWindow(g.h[IDS_VCAM_PROG - 100], g.vcam_busy ? SW_SHOW : SW_HIDE);
    ShowWindow(g.h[IDS_VCAM_BTN - 100], g.vcam_busy ? SW_HIDE : SW_SHOW);
    if (g.vcam_busy) SetWindowTextW(g.h[IDS_VCAM_PROG - 100], g.vcam_installing ? TRW(L"Идёт установка…") : TRW(L"Идёт удаление…"));
    g.vcam_fade = 1.0f;
    y += 50;
    Button(IDS_RESET, TRW(L"Сбросить всё"), L, y, 150, 34);
    Button(IDS_DONE, TRW(L"Готово"), kSetW - L - 150, y, 150, 34, true, g.bold);
    g.make_parent = nullptr;
    ApplyControlThemes();
    SyncSettingsControls();
    UpdateVcamUi();
}

void OnSettingsChanged(bool camera) {
    SaveImageSettings();
    UpdateValueLabels();
    g.client.SetExposureEv(g.ev10 / 10.0f);
    if (camera) SendCameraControls();
    else g.client.SetAdjust(g.adj);
}

LRESULT CALLBACK WndProc(HWND w, UINT m, WPARAM wp, LPARAM lp);

LRESULT CALLBACK SettingsProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_CREATE:
        g.settings = w;
        ApplyTitleBarTheme(w);
        BuildSettingsUi(w);
        return 0;
    case WM_ERASEBKGND: {
        RECT c;
        GetClientRect(w, &c);
        FillRect((HDC)wp, &c, g.br_panel);
        return 1;
    }
    case WM_DRAWITEM: case WM_MEASUREITEM: case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX: case WM_CTLCOLORSTATIC:
        return WndProc(g.wnd, m, wp, lp);
    case WM_NOTIFY: {
        auto* nh = (NMHDR*)lp;
        if (nh->code == NM_CUSTOMDRAW) {
            wchar_t cls[32];
            GetClassNameW(nh->hwndFrom, cls, 32);
            if (wcscmp(cls, TRACKBAR_CLASSW) == 0) return TrackbarCustomDraw((NMCUSTOMDRAW*)lp);
        }
        return 0;
    }
    case WM_HSCROLL: {
        HWND t = (HWND)lp;
        int id = GetDlgCtrlID(t);
        int v = (int)SendMessageW(t, TBM_GETPOS, 0, 0);
        bool cam = false;
        switch (id) {
        case IDS_EV: g.ev10 = v; cam = true; break;
        case IDS_BRI: g.adj.brightness = v; break;
        case IDS_CON: g.adj.contrast = v; break;
        case IDS_SAT: g.adj.saturation = v; break;
        case IDS_GAM: g.adj.gamma = v; break;
        case IDS_SHP: g.adj.sharpness = v; break;
        case IDS_TMP: g.adj.temperature = v; break;
        default: return 0;
        }
        // camera exposure is sent when the slider is released, so the phone isn't flooded
        if (cam && LOWORD(wp) != TB_ENDTRACK && LOWORD(wp) != TB_THUMBPOSITION) { UpdateValueLabels(); return 0; }
        OnSettingsChanged(cam);
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id >= 100 && id < 164 && HIWORD(wp) == BN_CLICKED && g.kind[id - 100] == 3) SetCheck(id, !Checked(id));
        switch (id) {
        case IDS_AELOCK: g.ae_lock = Checked(IDS_AELOCK); OnSettingsChanged(true); break;

        case IDS_AWBLOCK: g.awb_lock = Checked(IDS_AWBLOCK); OnSettingsChanged(true); break;
        case IDS_WB: if (HIWORD(wp) == CBN_SELCHANGE) { g.wb = ChoiceValue(IDS_WB); OnSettingsChanged(true); } break;
        case IDS_EDGE: if (HIWORD(wp) == CBN_SELCHANGE) { g.edge = ChoiceValue(IDS_EDGE); OnSettingsChanged(true); } break;
        case IDS_NR: if (HIWORD(wp) == CBN_SELCHANGE) { g.nr = ChoiceValue(IDS_NR); OnSettingsChanged(true); } break;
        case IDS_RESET:
            g.ev10 = 0; g.wb = 1; g.edge = -1; g.nr = -1; g.ae_lock = g.awb_lock = false;
            g.adj = ImageAdjust();
            SyncSettingsControls();
            OnSettingsChanged(true);
            OnSettingsChanged(false);
            break;
        case IDS_DONE: DestroyWindow(w); break;
        case IDS_LANG:
            if (HIWORD(wp) == CBN_SELCHANGE) {
                int sel = (int)SendMessageW(g.h[IDS_LANG - 100], CB_GETCURSEL, 0, 0);
                const wchar_t* codes[] = {L"auto", L"ru", L"en", L"uk"};
                IniSet(L"lang", codes[sel < 0 || sel > 3 ? 0 : sel]);
                SetLang(DetectLang());  // so the question below is already in the new language
                if (MessageBoxW(w, TRW(L"Язык изменится после перезапуска программы. Перезапустить сейчас?"), L"PhoneCam",
                                MB_YESNO | MB_ICONQUESTION) == IDYES) {
                    g.restart = true;
                    DestroyWindow(w);
                    ExitApp();
                }
            }
            break;
        case IDS_VCAM_BTN: StartVcamJob(); break;
        }
        return 0;
    }
    case WM_TIMER:
        if (wp == 1) {  // fade of the install/uninstall button
            g.vcam_fade += g.vcam_fade_dir * 0.08f;
            if (g.vcam_fade <= 0.0f && g.vcam_fade_dir < 0) {
                g.vcam_fade = 0.0f;
                g.vcam_fade_dir = 0;
                KillTimer(w, 1);
                ShowWindow(g.h[IDS_VCAM_BTN - 100], SW_HIDE);
                SetWindowTextW(g.h[IDS_VCAM_PROG - 100], g.vcam_installing ? TRW(L"Идёт установка…") : TRW(L"Идёт удаление…"));
                ShowWindow(g.h[IDS_VCAM_PROG - 100], SW_SHOW);
                CloseHandle(CreateThread(nullptr, 0, VcamThread, new VcamJob{g.vcam_installing, w}, 0, nullptr));
            } else if (g.vcam_fade >= 1.0f && g.vcam_fade_dir > 0) {
                g.vcam_fade = 1.0f;
                g.vcam_fade_dir = 0;
                KillTimer(w, 1);
            }
            InvalidateRect(g.h[IDS_VCAM_BTN - 100], nullptr, FALSE);
        } else if (wp == 2) {  // highlight blinks of the install button
            g.vcam_hl = !g.vcam_hl;
            if (!g.vcam_hl && --g.vcam_blink <= 0) KillTimer(w, 2);
            InvalidateRect(g.h[IDS_VCAM_BTN - 100], nullptr, FALSE);
        }
        return 0;
    case WM_APP_VCAMDONE:
        OnVcamDone(wp == 1, (int)lp);
        return 0;
    case WM_CLOSE:
        DestroyWindow(w);
        return 0;
    case WM_DESTROY:
        for (int id = IDS_EV; id <= IDS_VCAM_PROG; id++) g.h[id - 100] = nullptr;
        g.vcam_hl = false;
        g.vcam_blink = 0;
        g.settings = nullptr;
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

void OpenSettings(bool highlight_install = false) {
    if (!g.settings) {
    RECT r{0, 0, S(kSetW), S(792)};
    AdjustWindowRect(&r, WS_CAPTION | WS_SYSMENU, FALSE);
    RECT mw;
    GetWindowRect(g.wnd, &mw);
    CreateWindowExW(WS_EX_DLGMODALFRAME, L"PhoneCamSettings", TRW(L"Настройки изображения"),
                    WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE | WS_CLIPCHILDREN,
                    mw.left + S(60), mw.top + S(30), r.right - r.left, r.bottom - r.top, g.wnd, nullptr, g.inst,
                    nullptr);
    }
    SetForegroundWindow(g.settings);
    if (highlight_install && !VcamRegistered() && !g.vcam_busy) {
        g.vcam_blink = 4;
        g.vcam_hl = false;
        SetTimer(g.settings, 2, 260, nullptr);
        SetFocus(g.h[IDS_VCAM_BTN - 100]);
    }
}


// ---------- phone battery ----------
std::wstring BatteryText() {
    std::wstring t = std::to_wstring(g.battery) + L"%";
    if (g.charging) t += TRW(L" (заряжается)");
    return t;
}

void TrayUpdate(bool add, const wchar_t* balloon, const wchar_t* title);

void SetBattery(int pct, bool charging) {
    bool changed = pct != g.battery || charging != g.charging;
    g.battery = pct;
    g.charging = charging;
    if (pct < 0 || charging) { g.bat_warned15 = g.bat_warned5 = false; }
    else if (pct > 20) g.bat_warned15 = g.bat_warned5 = false;
    if (pct >= 0 && !charging && pct <= 5 && !g.bat_warned5) {
        g.bat_warned5 = g.bat_warned15 = true;
        TrayUpdate(false, TRW(L"Телефон почти разряжен - поставь его на зарядку, иначе трансляция скоро прервётся."),
                   TRW(L"PhoneCam: батарея телефона почти села"));
    } else if (pct >= 0 && !charging && pct <= 15 && !g.bat_warned15) {
        g.bat_warned15 = true;
        TrayUpdate(false, (TRW(L"Осталось ") + std::to_wstring(pct) + TRW(L"%. Поставь телефон на зарядку.")).c_str(),
                   TRW(L"PhoneCam: батарея телефона садится"));
    } else if (changed) {
        TrayUpdate(false, nullptr, nullptr);
    }
    if (changed && g.wnd) InvalidateRect(g.wnd, &g.battery_rc, FALSE);
}

// Battery icon + percent, right-aligned in the "Подключение" row of the main window.
void PaintBattery(HDC dc) {
    if (g.battery < 0) return;
    const Theme& t = T();
    RECT r = g.battery_rc;
    int bw = S(24), bh = S(12), nub = S(3);
    int bx = r.right - bw - nub, by = (r.top + r.bottom - bh) / 2;
    COLORREF lvl = g.charging || g.battery > 20 ? t.ok : g.battery > 10 ? RGB(232, 168, 40) : t.err;
    // body outline
    HPEN pen = Pen(t.sub, S(1) < 1 ? 1 : S(1));
    HPEN op = (HPEN)SelectObject(dc, pen);
    HBRUSH ob = (HBRUSH)SelectObject(dc, GetStockObject(NULL_BRUSH));
    RoundRect(dc, bx, by, bx + bw, by + bh, S(4), S(4));
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(pen);
    RECT nr{bx + bw, by + bh / 2 - S(3), bx + bw + nub, by + bh / 2 + S(3)};
    HBRUSH sb = CreateSolidBrush(t.sub);
    FillRect(dc, &nr, sb);
    DeleteObject(sb);
    // fill
    int in = S(2);
    int fw = (bw - 2 * in) * std::max(0, std::min(100, g.battery)) / 100;
    if (fw < S(2) && g.battery > 0) fw = S(2);
    RECT fr{bx + in, by + in, bx + in + fw, by + bh - in};
    HBRUSH fb = CreateSolidBrush(lvl);
    FillRect(dc, &fr, fb);
    DeleteObject(fb);
    if (g.charging) {
        // lightning bolt over the body
        int cx = bx + bw / 2, cy = by + bh / 2;
        POINT b[6] = {{cx + S(2), by - S(2)}, {cx - S(4), cy + S(1)}, {cx, cy + S(1)},
                      {cx - S(2), by + bh + S(2)}, {cx + S(4), cy - S(1)}, {cx, cy - S(1)}};
        HPEN bp = Pen(t.bg, 1);
        HBRUSH bb = CreateSolidBrush(t.text);
        op = (HPEN)SelectObject(dc, bp);
        ob = (HBRUSH)SelectObject(dc, bb);
        Polygon(dc, b, 6);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(bb);
        DeleteObject(bp);
    }
    std::wstring txt = std::to_wstring(g.battery) + L"%";
    SetBkMode(dc, TRANSPARENT);
    HFONT of = (HFONT)SelectObject(dc, g.font);
    SetTextColor(dc, g.charging || g.battery > 20 ? t.sub : lvl);
    RECT tr{r.left, r.top, bx - S(6), r.bottom};
    DrawTextW(dc, txt.c_str(), (int)txt.size(), &tr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dc, of);
}

// ---------- tray icon ----------
void TrayUpdate(bool add, const wchar_t* balloon = nullptr, const wchar_t* title = nullptr) {
    NOTIFYICONDATAW nd{};
    nd.cbSize = sizeof nd;
    nd.hWnd = g.wnd;
    nd.uID = 1;
    nd.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    nd.uCallbackMessage = WM_APP_TRAY;
    nd.hIcon = (HICON)LoadImageW(g.inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                 GetSystemMetrics(SM_CYSMICON), 0);
    std::wstring tip = g.connected ? (g.state == State::Streaming ? TRW(L"PhoneCam - идёт трансляция") : TRW(L"PhoneCam - подключение…"))
                                   : TRW(L"PhoneCam - не подключено");
    if (g.battery >= 0) tip += TRW(L"\nБатарея телефона: ") + BatteryText();
    wcsncpy(nd.szTip, tip.c_str(), 127);
    if (balloon) {
        nd.uFlags |= NIF_INFO;
        wcsncpy(nd.szInfoTitle, title ? title : TRW(L"PhoneCam работает в фоне"), 63);
        wcsncpy(nd.szInfo, balloon, 255);
        nd.dwInfoFlags = NIIF_INFO;
    }
    if (add || !g.tray_added) {
        g.tray_added = Shell_NotifyIconW(NIM_ADD, &nd) != FALSE;
        if (!g.tray_added) g.tray_added = Shell_NotifyIconW(NIM_MODIFY, &nd) != FALSE;
    } else {
        Shell_NotifyIconW(NIM_MODIFY, &nd);
    }
    if (nd.hIcon) DestroyIcon(nd.hIcon);
}

void TrayRemove() {
    NOTIFYICONDATAW nd{};
    nd.cbSize = sizeof nd;
    nd.hWnd = g.wnd;
    nd.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nd);
    g.tray_added = false;
}

void ShowMainWindow() {
    ShowWindow(g.wnd, IsIconic(g.wnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(g.wnd);
}

void HideToTray() {
    ShowWindow(g.wnd, SW_HIDE);
    if (!g.tray_hint_shown) {
        g.tray_hint_shown = true;
        IniSet(L"trayhint", L"1");
        TrayUpdate(false, TRW(L"Программа свёрнута в трей и продолжает работать. Открыть - двойной клик по значку, "
                          L"выйти - правой кнопкой -> «Выйти»."));
    }
}

void TrayMenu() {
    HMENU m = CreatePopupMenu();
    std::wstring bat = g.battery >= 0 ? TRW(L"Батарея телефона: ") + BatteryText()
                                      : std::wstring(TRW(L"Батарея телефона: нет подключения"));
    AppendMenuW(m, MF_STRING | (g.battery >= 0 ? 0 : MF_GRAYED), ID_TRAY_BATTERY, bat.c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_TRAY_OPEN, TRW(L"Открыть"));
    AppendMenuW(m, MF_STRING, ID_TRAY_SETTINGS, TRW(L"Настройки"));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_TRAY_EXIT, TRW(L"Выйти"));
    SetMenuDefaultItem(m, ID_TRAY_OPEN, FALSE);
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g.wnd);  // so the menu closes when clicking elsewhere
    TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, g.wnd, nullptr);
    PostMessageW(g.wnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

void ExitApp() {
    SaveSettings();
    g.client.Stop();
    StopConverter();
    VcamClose();
    TrayRemove();
    DestroyWindow(g.wnd);
}

LRESULT CALLBACK WndProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (g.taskbar_created && m == g.taskbar_created) {  // Explorer restarted
        g.tray_added = false;
        TrayUpdate(true);
        return 0;
    }
    switch (m) {
    case WM_CREATE:
        g.wnd = w;
        MakeBrushes();
        BuildUi();
        ApplyTitleBarTheme();
        ApplyControlThemes();
        LoadSettings();
        LoadOverlays();
        DragAcceptFiles(w, TRUE);
        g.client.SetAdjust(g.adj);
        RefreshFpsList();
        StartCapsQuery();
        UpdateVcamUi();
        SetControlsEnabled(true);
        UpdateOrientButton();
        Layout();
        SetTimer(w, 7, 3000, nullptr);  // keep looking for the phone while it isn't found
        g.taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
        g.tray_hint_shown = IniInt(L"trayhint", 0) != 0;
        TrayUpdate(true);
        if (Checked(IDC_TG)) ApplyMode();
        else if (!Checked(IDC_USB) && GetWindowTextLengthW(g.h[IDC_IP - 100]) == 0)
            SetWindowTextW(g.h[IDC_STATUS - 100], TRW(L"Введи IP телефона или нажми «Найти»."));
        return 0;
    case WM_SIZE:
        Layout();
        InvalidateRect(w, nullptr, TRUE);
        return 0;
    case WM_GETMINMAXINFO: {
        auto* mm = (MINMAXINFO*)lp;
        mm->ptMinTrackSize = {S(880), S(838)};
        return 0;
    }
    case WM_ERASEBKGND: {
        HDC dc = (HDC)wp;
        RECT c;
        GetClientRect(w, &c);
        RECT panel{0, 0, S(kPanelW), c.bottom};
        FillRect(dc, &panel, g.br_panel);
        RECT rest{S(kPanelW), 0, c.right, c.bottom};
        HRGN rg = CreateRectRgnIndirect(&rest), pr = CreateRectRgnIndirect(&g.preview_rc);
        CombineRgn(rg, rg, pr, RGN_DIFF);
        FillRgn(dc, rg, g.br_bg);
        DeleteObject(rg);
        DeleteObject(pr);
        HPEN p = Pen(T().border);
        HGDIOBJ op = SelectObject(dc, p);
        MoveToEx(dc, S(kPanelW) - 1, 0, nullptr);
        LineTo(dc, S(kPanelW) - 1, c.bottom);
        SelectObject(dc, op);
        DeleteObject(p);
        return 1;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps);
        PaintHeader(dc);
        PaintBattery(dc);
        PaintIpField(dc);
        PaintPreview(dc);
        EndPaint(w, &ps);
        return 0;
    }
    case WM_MEASUREITEM: {
        auto* mi = (MEASUREITEMSTRUCT*)lp;
        if (mi->CtlType == ODT_COMBOBOX) mi->itemHeight = S(22);
        return TRUE;
    }
    case WM_DRAWITEM: {
        auto* di = (DRAWITEMSTRUCT*)lp;
        if (di->CtlType == ODT_COMBOBOX) DrawComboItem(di);
        else if (di->CtlType == ODT_STATIC) DrawWarnIcon(di);
        else DrawButtonItem(di);
        return TRUE;
    }
    case WM_NOTIFY: {
        auto* nh = (NMHDR*)lp;
        if (nh->code == NM_CUSTOMDRAW && nh->hwndFrom == g.h[IDC_ZOOM - 100])
            return TrackbarCustomDraw((NMCUSTOMDRAW*)lp);
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
        RECT img;
        if (PreviewImageRect(img) && PtInRect(&img, p)) {
            int fw, fh;
            FrameSize(fw, fh);
            int hit = g_ovl.HitTest((double)(p.x - img.left) / (img.right - img.left),
                                    (double)(p.y - img.top) / (img.bottom - img.top), fw, fh);
            if (hit >= 0) {
                g.ov_sel = hit;
                OpenCropEditor(hit);
                return 0;
            }
        }
        if (OverlayMouseDown(p)) return 0;
        break;
    }
    case WM_LBUTTONDOWN: {
        POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
        if (OverlayMouseDown(p)) return 0;
        break;
    }
    case WM_MOUSEMOVE:
        OverlayMouseMove({(short)LOWORD(lp), (short)HIWORD(lp)}, (wp & MK_SHIFT) != 0);
        break;
    case WM_LBUTTONUP:
        OverlayMouseUp();
        break;
    case WM_CAPTURECHANGED:
        if ((HWND)lp != w && g.ov_drag) {
            g.ov_drag = 0;
            SaveOverlays();
        }
        break;
    case WM_RBUTTONUP: {
        POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
        if (OverlayContextMenu(p)) return 0;
        break;
    }
    case WM_MOUSEWHEEL:
        if (OverlayWheel({(short)LOWORD(lp), (short)HIWORD(lp)}, GET_WHEEL_DELTA_WPARAM(wp))) return 0;
        break;
    case WM_KEYDOWN:
        if (OverlayKey(wp)) return 0;
        break;
    case WM_DROPFILES:
        OverlayDrop((HDROP)wp);
        return 0;
    case WM_SETCURSOR:
        if ((HWND)wp == w && LOWORD(lp) == HTCLIENT) {
            POINT p;
            GetCursorPos(&p);
            ScreenToClient(w, &p);
            if (LPCWSTR c = OverlayCursor(p)) {
                SetCursor(LoadCursorW(nullptr, c));
                return TRUE;
            }
        }
        break;
    case WM_APP_FRAME:
        g.frame_pending = false;
        InvalidateRect(w, &g.preview_rc, FALSE);
        return 0;
    case WM_TIMER:
        if (wp == 7 && !g.phone_found && !g.connected && GetFocus() != g.h[IDC_IP - 100]) StartCapsQuery();
        return 0;
    case WM_APP_VCAMDONE:  // finished while the settings window was closed
        OnVcamDone(wp == 1, (int)lp);
        return 0;
    case WM_APP_CTRL:
        // torch / zoom changed on the phone's screen
        if (wp == 1) SetCheck(IDC_TORCH, lp >= 5);
        else if (wp == 3) SetBattery((int)(lp / 10), g.charging);
        else if (wp == 4) g.charging = lp >= 5;
        else if (wp == 2) SendMessageW(g.h[IDC_ZOOM - 100], TBM_SETPOS, TRUE, std::max(10, std::min(50, (int)lp)));
        return 0;
    case WM_APP_ORIENT:
        UpdateOrientButton();
        return 0;
    case WM_APP_STATUS: {
        auto* p = (std::pair<State, std::wstring>*)lp;
        if (g.connected) {
            bool changed = g.state != p->first;
            g.state = p->first;
            g.status = p->second;
            if (p->first == State::Streaming) {
                // what the webcam really gets goes first: the status box shows only the first lines
                std::wstring gs = GenStatus();
                if (!gs.empty()) g.status = gs.substr(1) + L"\n" + g.status;
            }
            if (changed && p->first != State::Streaming) SetBattery(-1, false);
            if (changed) TrayUpdate(false);
            SetWindowTextW(g.h[IDC_STATUS - 100], g.status.c_str());
            if (p->first != State::Streaming) {
                std::lock_guard<std::mutex> lk(g.pmu);
                g.pw = g.ph = 0;
            }
            InvalidateRect(w, &g.preview_rc, FALSE);
        }
        delete p;
        return 0;
    }
    case WM_APP_FOUND: {
        auto* v = (std::vector<FoundPhone>*)lp;
        EnableWindow(g.h[IDC_FIND - 100], !g.connected);
        SetWindowTextW(g.h[IDC_FIND - 100], TRW(L"Найти"));
        if (v->empty()) {
            MessageBoxW(w, TRW(L"Телефон не найден в сети.\n\nПроверь, что приложение PhoneCam открыто на телефоне "
                           L"и что телефон с ПК в одной Wi-Fi сети. Можно вписать IP вручную."),
                        L"PhoneCam", MB_ICONINFORMATION);
        } else {
            SetWindowTextW(g.h[IDC_IP - 100], W((*v)[0].ip).c_str());
            std::wstring s = TRW(L"Найден: ") + W((*v)[0].name) + L" (" + W((*v)[0].ip) + L")";
            if (v->size() > 1) s += TRW(L"\nи ещё ") + std::to_wstring(v->size() - 1);
            SetWindowTextW(g.h[IDC_STATUS - 100], s.c_str());
            StartCapsQuery();
        }
        delete v;
        return 0;
    }
    case WM_APP_CAPS: {
        auto* res = (std::pair<std::string, std::vector<CamCaps>>*)lp;
        g.caps_busy = false;
        if (Checked(IDC_TG)) {
            // answer to an old query from Wi-Fi/USB mode: not relevant now
        } else if (!res->second.empty()) {
            g.caps = res->second;
            g.caps_host = res->first;
            bool was = g.phone_found;
            g.phone_found = true;
            RefreshCameraList();
            UpdateCameraSettingsEnabled();
            if (!g.connected) SetWindowTextW(g.h[IDC_STATUS - 100], CapsSummary().c_str());
            (void)was;
        } else if (!g.connected) {
            g.phone_found = false;
            UpdateCameraSettingsEnabled();
            std::wstring where = res->first == "usb" ? TRW(L"по USB") : TRW(L"по адресу ") + W(res->first);
            std::wstring msg = res->first.empty() || res->first == "?"
                ? TRW(L"Введи IP телефона или нажми «Найти».")
                : TRW(L"Телефон не найден ") + where + TRW(L". Открой PhoneCam на телефоне или нажми «Найти». Настройки камеры станут доступны, когда телефон ответит.");
            SetWindowTextW(g.h[IDC_STATUS - 100], msg.c_str());
        }
        delete res;
        return 0;
    }
    case WM_HSCROLL:
        if ((HWND)lp == g.h[IDC_ZOOM - 100]) {
            int pos = (int)SendMessageW(g.h[IDC_ZOOM - 100], TBM_GETPOS, 0, 0);
            char b[32];
            snprintf(b, sizeof b, "ZOOM %.1f", pos / 10.0);
            g.client.SendCommand(b);
        }
        return 0;
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id == ID_TRAY_OPEN || id == ID_TRAY_BATTERY) { ShowMainWindow(); return 0; }
        if (id == ID_TRAY_SETTINGS) { OpenSettings(); return 0; }
        if (id == ID_TRAY_EXIT) { ExitApp(); return 0; }
        // our owner-drawn check boxes and radio buttons keep their own state
        if (id >= 100 && id < 164 && HIWORD(wp) == BN_CLICKED) {
            if (g.kind[id - 100] == 3) SetCheck(id, !Checked(id));
            if (g.kind[id - 100] == 4) {
                SetCheck(IDC_WIFI, id == IDC_WIFI);
                SetCheck(IDC_USB, id == IDC_USB);
                SetCheck(IDC_TG, id == IDC_TG);
            }
        }
        switch (id) {
        case IDC_CONNECT: Connect(); break;
        case IDC_THEME: SetTheme(!g.dark); break;
        case IDC_STAB:
            g.stab = Checked(IDC_STAB);
            SaveImageSettings();
            break;
        case IDC_INTERP:
            g.interp = Checked(IDC_INTERP);
            SaveImageSettings();
            break;
        case IDS_AUTOBRI:
            g.auto_bri = Checked(IDS_AUTOBRI);
            g.client.SetAutoBrightness(g.auto_bri);
            SaveImageSettings();
            break;
        case IDC_GEAR: OpenSettings(); break;
        case IDC_ORIENT:
            g.client.SendCommand(g.portrait ? "ORIENT l" : "ORIENT p");
            break;
        case IDC_FIND:
            if (Checked(IDC_TG)) {
                if (MessageBoxW(w, TRW(L"Сделать новый код? Телефонам, которые подключались со старым кодом, "
                                   L"нужно будет отсканировать новый QR-код."), L"PhoneCam",
                                MB_YESNO | MB_ICONQUESTION) == IDYES) {
                    g.tg_code = NewPairCode();
                    SaveSettings();
                    SetWindowTextW(g.h[IDC_IP - 100], PrettyCode().c_str());
                    InvalidateRect(w, &g.preview_rc, FALSE);
                }
                break;
            }
            EnableWindow(g.h[IDC_FIND - 100], FALSE);
            SetWindowTextW(g.h[IDC_FIND - 100], TRW(L"Ищу…"));
            CloseHandle(CreateThread(nullptr, 0, FindThread, nullptr, 0, nullptr));
            break;
        case IDC_MIRROR: g.client.SetMirror(Checked(IDC_MIRROR)); SaveSettings(); break;
        case IDC_ROT: g.client.SetRotate180(Checked(IDC_ROT)); SaveSettings(); break;
        case IDC_TORCH: g.client.SendCommand(Checked(IDC_TORCH) ? "TORCH 1" : "TORCH 0"); break;
        case IDC_AF: g.client.SendCommand("AF"); break;
        case IDC_VCAMHINT: OpenSettings(true); break;
        case IDC_WIFI: case IDC_USB: case IDC_TG:
            if (!g.connected) { g.phone_found = false; UpdateCameraSettingsEnabled(); StartCapsQuery(); }
            ApplyMode();
            if (!g.connected && HIWORD(wp) == BN_CLICKED) SaveSettings();
            InvalidateRect(w, &g.ip_field, TRUE);
            if (HIWORD(wp) == BN_CLICKED && Checked(IDC_USB)) StartCapsQuery();
            break;
        case IDC_FPS:
            if (HIWORD(wp) == CBN_SELCHANGE) { g.wanted_fps = SelectedFps(); SaveSettings(); }
            break;
        case IDC_GENX:
            if (HIWORD(wp) == CBN_SELCHANGE) {
                g.gen_mult = 2 + (int)SendMessageW(g.h[IDC_GENX - 100], CB_GETCURSEL, 0, 0);
                SaveImageSettings();
            }
            break;
        case IDC_CAMERA: case IDC_RES:
            if (HIWORD(wp) == CBN_SELCHANGE) {
                if (id == IDC_CAMERA) { g.wanted_side = SelectedSide(); UpdateTorchLabel(); }
                RefreshFpsList();
                if (!g.connected && !g.caps.empty()) SetWindowTextW(g.h[IDC_STATUS - 100], CapsSummary().c_str());
            }
            break;
        case IDC_HS:
            if (Checked(IDC_HS)) g.wanted_fps = 60;
            RefreshFpsList();
            SaveSettings();
            break;
        case IDC_IP:
            if (Checked(IDC_TG)) break;
            if (HIWORD(wp) == EN_CHANGE && g.phone_found && !g.connected) {
                // another address: lock the settings until this phone answers
                g.phone_found = false;
                UpdateCameraSettingsEnabled();
            }
            if (HIWORD(wp) == EN_KILLFOCUS) StartCapsQuery();
            if (HIWORD(wp) == EN_KILLFOCUS || HIWORD(wp) == EN_SETFOCUS) InvalidateRect(w, &g.ip_field, FALSE);
            break;
        }
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = (HDC)wp;
        SetTextColor(dc, T().text);
        SetBkColor(dc, T().input);
        return (LRESULT)g.br_input;
    }
    case WM_CTLCOLORLISTBOX: {
        HDC dc = (HDC)wp;
        SetTextColor(dc, T().text);
        SetBkColor(dc, T().input);
        return (LRESULT)g.br_input;
    }
    case WM_CTLCOLORSTATIC: {
        HWND c = (HWND)lp;
        HDC dc = (HDC)wp;
        const Theme& t = T();
        if (c == g.h[IDC_IP - 100]) {  // disabled edit
            SetTextColor(dc, t.sub);
            SetBkColor(dc, t.input);
            return (LRESULT)g.br_input;
        }
        SetBkMode(dc, TRANSPARENT);
        SetBkColor(dc, t.panel);
        int kind = (int)(INT_PTR)GetPropW(c, L"pc_kind") - 1;
        COLORREF col = t.text;
        if (kind == 1) col = t.sub;
        if (c == g.h[IDC_STATUS - 100])
            col = g.state == State::Streaming ? t.ok : g.state == State::Error ? t.err : t.idle;
        SetTextColor(dc, col);
        return (LRESULT)g.br_panel;
    }
    case WM_CLOSE:
        // the cross only hides the window; streaming and the virtual camera keep working
        SaveSettings();
        HideToTray();
        return 0;
    case WM_APP_TRAY:
        if (lp == WM_LBUTTONDBLCLK) ShowMainWindow();
        else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) TrayMenu();
        return 0;
    case WM_DESTROY:
        TrayRemove();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

}  // namespace

static int CALLBACK FontEnumProc(const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM lp) {
    *(bool*)lp = true;
    return 0;
}

static bool FontExists(const wchar_t* face) {
    LOGFONTW lf{};
    lf.lfCharSet = DEFAULT_CHARSET;
    wcsncpy(lf.lfFaceName, face, LF_FACESIZE - 1);
    bool found = false;
    HDC dc = GetDC(nullptr);
    EnumFontFamiliesExW(dc, &lf, FontEnumProc, (LPARAM)&found, 0);
    ReleaseDC(nullptr, dc);
    return found;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    // one copy only: a second launch just brings the running one (maybe sitting in the tray) to the front
    HANDLE single = CreateMutexW(nullptr, TRUE, L"PhoneCam.SingleInstance");
    if (single && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(L"PhoneCamWnd", nullptr)) {
            ShowWindow(other, IsIconic(other) ? SW_RESTORE : SW_SHOW);
            SetForegroundWindow(other);
        }
        return 0;
    }
    g.inst = inst;
    SetProcessDPIAware();
    HDC sdc = GetDC(nullptr);
    g.dpi = GetDeviceCaps(sdc, LOGPIXELSX) / 96.0f;
    ReleaseDC(nullptr, sdc);

    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES | ICC_BAR_CLASSES};
    InitCommonControlsEx(&icc);

    wchar_t appdata[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appdata))) {
        std::wstring dir = std::wstring(appdata) + L"\\PhoneCam";
        CreateDirectoryW(dir.c_str(), nullptr);
        g.ini = dir + L"\\phonecam.ini";
    } else {
        g.ini = ExeDir() + L"phonecam.ini";
    }

    NONCLIENTMETRICSW ncm{sizeof ncm};
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
    LOGFONTW lf = ncm.lfMessageFont;
    lf.lfHeight = -S(13);
    wcscpy(lf.lfFaceName, L"Segoe UI");
    g.font = CreateFontIndirectW(&lf);
    lf.lfWeight = FW_SEMIBOLD;
    g.bold = CreateFontIndirectW(&lf);
    lf.lfHeight = -S(24);
    lf.lfWeight = FW_BOLD;
    g.big = CreateFontIndirectW(&lf);
    lf.lfHeight = -S(26);
    lf.lfWeight = FW_BOLD;
    wcscpy(lf.lfFaceName, FontExists(L"Segoe UI Variable Display") ? L"Segoe UI Variable Display" : L"Segoe UI");
    g.title = CreateFontIndirectW(&lf);
    lf.lfHeight = -S(16);
    lf.lfWeight = FW_NORMAL;
    wcscpy(lf.lfFaceName, L"Segoe UI Symbol");
    g.symbol = CreateFontIndirectW(&lf);
    g.logo = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, S(38), S(38), 0);
    {
        wchar_t th[16];
        GetPrivateProfileStringW(L"phonecam", L"theme", L"", th, 16, g.ini.c_str());
        g.dark = wcscmp(th, L"dark") == 0 ? true : wcscmp(th, L"light") == 0 ? false : SystemPrefersDark();
    }

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.lpszClassName = L"PhoneCamWnd";
    wc.style = CS_DBLCLKS;  // double click on a picture overlay opens the crop editor
    RegisterClassExW(&wc);
    WNDCLASSEXW sl{sizeof sl};
    sl.lpfnWndProc = SliderProc;
    sl.hInstance = inst;
    sl.hCursor = LoadCursor(nullptr, IDC_HAND);
    sl.lpszClassName = L"PhoneCamSlider";
    RegisterClassExW(&sl);
    WNDCLASSEXW pg = sl;
    pg.lpfnWndProc = ProgressProc;
    pg.hCursor = LoadCursor(nullptr, IDC_WAIT);
    pg.lpszClassName = L"PhoneCamProgress";
    RegisterClassExW(&pg);
    WNDCLASSEXW sc = wc;
    sc.lpfnWndProc = SettingsProc;
    sc.lpszClassName = L"PhoneCamSettings";
    RegisterClassExW(&sc);

    RECT r{0, 0, S(1060), S(828)};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND w = CreateWindowExW(0, wc.lpszClassName, TRW(L"PhoneCam - телефон как вебкамера"), WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                             CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr,
                             inst, nullptr);
    ShowWindow(w, show);
    UpdateWindow(w);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (msg.message == WM_KEYDOWN && msg.hwnd == w && g.ov_sel >= 0 && OverlayKey(msg.wParam)) continue;
        if (!IsDialogMessageW(w, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (g.restart) {
        if (single) {
            ReleaseMutex(single);
            CloseHandle(single);
        }
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(exe, nullptr, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    return 0;
}

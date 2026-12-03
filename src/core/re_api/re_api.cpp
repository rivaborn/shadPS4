// SPDX-FileCopyrightText: Copyright 2026 rivaborn (shadPS4 fork, branch re-api)
// SPDX-License-Identifier: GPL-2.0-or-later

// The RE API (re_api.h). Commands, one per line; each reply is one JSON object on one line:
//   help                                   the command list
//   status                                 title, frames, fps, paused, HLE recording, uptime
//   frames                                 presented frames and the last 600 frame times (mean, p50, p95, p99, max)
//   modules                                index, name, base, end, entry of every loaded module
//   threads                                guest threads: id, name, rip / rsp / rbp, rip as module+offset
//   backtrace <tid>                        the thread's frame-pointer chain (up to 32), module+offset each
//   read <addr> <len>                      hex bytes (up to 1 MB); refused unless every page is committed, readable
//   find <start> <end> <hex> [max]         addresses where the bytes occur (readable memory only)
//   pause | resume                         all guest threads (DebugState)
//   hle count | top [n] | reset | dump <path>   with SHADPS4_RE_HLE=1: calls per system function, first/last caller
//   screenshot <path.bmp>                  the window's client area (PrintWindow, full content)
//   pad <button> down|up|tap [ms]          the first controller (cross circle square triangle up down left right
//                                          l1 r1 l2 r2 l3 r3 options touchpad)
//   mem                                    commit, working set, peak commit (MB)
// Listens on 127.0.0.1 only; one client at a time; a first line that looks like HTTP is refused.
// SHADPS4_RE_WATCH_FN=<eboot offset hex>[,...] (up to 4; SHADPS4_RE_WATCH_FROM=<s> after the window, default 0): an
// execute breakpoint (debug registers, every thread, re-armed every 2 s) on those game functions; each new (call site,
// esi) pair at entry is logged as "[watch-fn] eboot+<fn> called from eboot+<site> with esi <n> (rdi <x>)" and the
// counts every 10 s: psrecomp's LARECOMP_WATCH_FN, for comparing who asks a game function what (PS4-45).
// SHADPS4_RE_WATCH_MEM=<addr>[:<len 1|2|4|8>][:w|rw][,...] (the free slots of the 4): data watchpoints, psrecomp's
// LARECOMP_WATCH_MEM: the first access from each place (the game's own instruction: its code runs natively here) with
// [rsp] (the caller, in a leaf function), and every change of the value (first 400). An address may be relative to
// the game's pad buffer (the first scePadRead's): pad+<off>, *pad<+-off>[+<off2>] (the pointer stored there).

#include "core/re_api/re_api.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/arch.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/aerolib/aerolib.h"
#include "core/debug_state.h"
#include "core/linker.h"
#include "input/controller.h"
#include "sdl_window.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#endif

using json = nlohmann::json;

namespace Core::ReApi {

namespace {

std::string Hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v));
    return b;
}

double EnvSeconds(const char* name, double def) {
    const char* e = std::getenv(name);
    return e && *e ? std::atof(e) : def;
}

u64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// ---- state shared with the presenter
Frontend::WindowSDL* g_window = nullptr;
std::string g_title_id, g_title;
std::atomic<u64> g_frames{0};
const u64 g_start_ns = NowNs();
std::mutex g_times_mutex;
constexpr int kTimes = 600;
float g_times[kTimes];
int g_tpos = 0, g_ntimes = 0;
std::atomic<float> g_fps{0};

// ---- memory checks (Windows: VirtualQuery)
bool Readable(u64 addr, u64 len) {
#ifdef _WIN32
    u64 a = addr;
    const u64 end = addr + len;
    while (a < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof mbi)) return false;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
        const DWORD rd = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                         PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        if (!(mbi.Protect & rd)) return false;
        a = reinterpret_cast<u64>(mbi.BaseAddress) + mbi.RegionSize;
    }
    return true;
#else
    return false;
#endif
}

// ---- modules
json ModuleOf(u64 addr) {
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    for (s32 i = 0;; i++) {
        auto* m = linker->GetModule(i);
        if (!m) break;
        const u64 b = m->GetBaseAddress();
        if (addr >= b && addr < b + m->aligned_base_size)
            return json{{"module", m->name}, {"offset", Hex(addr - b)}};
    }
    return json{{"module", nullptr}};
}

json Modules() {
    json list = json::array();
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    for (s32 i = 0;; i++) {
        auto* m = linker->GetModule(i);
        if (!m) break;
        list.push_back({{"index", i},
                        {"name", m->name},
                        {"file", m->file.filename().string()},
                        {"base", Hex(m->GetBaseAddress())},
                        {"end", Hex(m->GetBaseAddress() + m->aligned_base_size)},
                        {"entry", Hex(m->GetEntryAddress())}});
    }
    return json{{"modules", list}};
}

// ---- threads
#ifdef _WIN32
std::string ThreadName(HANDLE h) {
    PWSTR w = nullptr;
    std::string out;
    if (SUCCEEDED(GetThreadDescription(h, &w)) && w) {
        char b[256];
        WideCharToMultiByte(CP_UTF8, 0, w, -1, b, sizeof b, nullptr, nullptr);
        out = b;
        LocalFree(w);
    }
    return out;
}

// Suspends the thread (unless it is this one), reads its context, optionally walks the frame-pointer chain.
json ThreadInfo(DWORD tid, int frames) {
    json t{{"tid", tid}};
    if (tid == GetCurrentThreadId()) return t;
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE,
                          tid);
    if (!h) {
        t["error"] = "OpenThread failed";
        return t;
    }
    t["name"] = ThreadName(h);
    if (SuspendThread(h) == static_cast<DWORD>(-1)) {
        CloseHandle(h);
        t["error"] = "SuspendThread failed";
        return t;
    }
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (GetThreadContext(h, &ctx)) {
        t["rip"] = Hex(ctx.Rip);
        t["rsp"] = Hex(ctx.Rsp);
        t["rbp"] = Hex(ctx.Rbp);
        t["at"] = ModuleOf(ctx.Rip);
        if (frames > 0) {
            json bt = json::array();
            u64 fp = ctx.Rbp;
            for (int i = 0; i < frames && fp && (fp & 7) == 0 && Readable(fp, 16); i++) {
                const u64 next = reinterpret_cast<u64*>(fp)[0];
                const u64 ret = reinterpret_cast<u64*>(fp)[1];
                if (!ret) break;
                json f = ModuleOf(ret);
                f["ret"] = Hex(ret);
                bt.push_back(f);
                if (next <= fp) break;
                fp = next;
            }
            t["backtrace"] = bt;
        }
    } else {
        t["error"] = "GetThreadContext failed";
    }
    ResumeThread(h);
    CloseHandle(h);
    return t;
}
#endif

// ---- HLE call recording: one slot and one thunk per bound system function
struct HleSlot {
    u64 count;        // +0
    u64 last_caller;  // +8
    u64 target;       // +16
    u64 first_caller; // +24
    std::string library, nid, name;
};
std::mutex g_hle_mutex;
std::vector<HleSlot*> g_hle_slots;
std::unordered_map<u64, u64> g_hle_thunks; // target -> thunk
bool g_hle_on = [] {
    const char* e = std::getenv("SHADPS4_RE_HLE");
    return e && *e && std::strcmp(e, "0") != 0;
}();
u8* g_thunk_page = nullptr;
size_t g_thunk_used = 0, g_thunk_cap = 0;

json HleList(size_t top) {
    std::vector<HleSlot*> v;
    {
        std::lock_guard lk{g_hle_mutex};
        v = g_hle_slots;
    }
    std::sort(v.begin(), v.end(), [](auto* a, auto* b) { return a->count > b->count; });
    json list = json::array();
    for (auto* s : v) {
        if (top && list.size() >= top) break;
        if (!s->count && top) break;
        json e{{"library", s->library}, {"nid", s->nid},     {"name", s->name},
               {"count", s->count},     {"target", Hex(s->target)}};
        if (s->count) {
            e["first_caller"] = Hex(s->first_caller);
            e["first_at"] = ModuleOf(s->first_caller);
            e["last_caller"] = Hex(s->last_caller);
            e["last_at"] = ModuleOf(s->last_caller);
        }
        list.push_back(e);
    }
    return list;
}

// ---- telemetry lines
void MemLine() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pm{};
    pm.cb = sizeof pm;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm))
        return;
    const double MB = 1048576.0;
    std::fprintf(stderr, "[mem] commit %.0f MB, working set %.0f MB (peak commit %.0f)\n", pm.PrivateUsage / MB,
                 pm.WorkingSetSize / MB, pm.PeakPagefileUsage / MB);
    std::fflush(stderr);
#endif
}

json MemJson() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pm{};
    pm.cb = sizeof pm;
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm);
    const double MB = 1048576.0;
    return json{{"commit_mb", pm.PrivateUsage / MB},
                {"working_set_mb", pm.WorkingSetSize / MB},
                {"peak_commit_mb", pm.PeakPagefileUsage / MB}};
#else
    return json::object();
#endif
}

json Frames() {
    std::vector<float> t;
    {
        std::lock_guard lk{g_times_mutex};
        t.assign(g_times, g_times + g_ntimes);
    }
    json r{{"frames", g_frames.load()}, {"samples", t.size()}};
    if (t.empty()) return r;
    double sum = 0;
    for (float x : t) sum += x;
    std::sort(t.begin(), t.end());
    auto pct = [&](double p) { return t[std::min(t.size() - 1, static_cast<size_t>(p * t.size()))]; };
    r["mean_ms"] = sum / t.size();
    r["p50_ms"] = pct(0.50);
    r["p95_ms"] = pct(0.95);
    r["p99_ms"] = pct(0.99);
    r["max_ms"] = t.back();
    return r;
}

// ---- pad
using B = Libraries::Pad::OrbisPadButtonDataOffset;
const std::pair<const char*, B> kButtons[] = {
    {"cross", B::Cross}, {"circle", B::Circle}, {"square", B::Square}, {"triangle", B::Triangle},
    {"up", B::Up},       {"down", B::Down},     {"left", B::Left},     {"right", B::Right},
    {"l1", B::L1},       {"r1", B::R1},         {"l2", B::L2},         {"r2", B::R2},
    {"l3", B::L3},       {"r3", B::R3},         {"options", B::Options}, {"touchpad", B::TouchPad}};

bool FindButton(const std::string& name, B* out) {
    for (auto& [n, b] : kButtons)
        if (name == n) {
            *out = b;
            return true;
        }
    return false;
}

Input::GameController* Pad() {
    return (*Common::Singleton<Input::GameControllers>::Instance())[0];
}

// SHADPS4_RE_INPUT: psrecomp's LARECOMP_INPUT syntax, from the start of the run.
void InputScriptStart() {
    const char* e = std::getenv("SHADPS4_RE_INPUT");
    if (!e || !*e) return;
    struct Step {
        double at;
        B button;
        int ms;
        std::string name;
    };
    std::vector<Step> steps;
    std::stringstream ss{std::string{e}};
    std::string item;
    while (std::getline(ss, item, ',')) {
        const size_t c1 = item.find(':');
        if (c1 == std::string::npos) continue;
        const size_t c2 = item.find(':', c1 + 1);
        const std::string name =
            item.substr(c1 + 1, c2 == std::string::npos ? std::string::npos : c2 - c1 - 1);
        B b;
        if (!FindButton(name, &b)) {
            LOG_ERROR(Input, "SHADPS4_RE_INPUT: unknown button '{}'", name);
            continue;
        }
        steps.push_back({std::atof(item.substr(0, c1).c_str()), b,
                         c2 == std::string::npos ? 150 : std::atoi(item.substr(c2 + 1).c_str()), name});
    }
    std::sort(steps.begin(), steps.end(), [](auto& a, auto& b) { return a.at < b.at; });
    std::thread([steps] {
        const auto t0 = std::chrono::steady_clock::now();
        for (const auto& st : steps) {
            std::this_thread::sleep_until(t0 + std::chrono::duration<double>(st.at));
            LOG_INFO(Input, "SHADPS4_RE_INPUT: {} at {:.1f} s for {} ms", st.name, st.at, st.ms);
            Pad()->Button(st.button, true);
            std::this_thread::sleep_for(std::chrono::milliseconds(st.ms));
            Pad()->Button(st.button, false);
        }
    }).detach();
}

// ---- screenshot
#ifdef _WIN32
std::string Screenshot(const std::string& path) {
    if (!g_window) return "no window";
    HWND hwnd = static_cast<HWND>(g_window->GetWindowInfo().render_surface);
    if (!hwnd) return "no window handle";
    RECT rc;
    GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left, h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return "empty window";
    HDC wdc = GetDC(hwnd);
    HDC mdc = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateCompatibleBitmap(wdc, w, h);
    HGDIOBJ old = SelectObject(mdc, bmp);
    // (PW_CLIENTONLY | PW_RENDERFULLCONTENT: the flip-model Vulkan surface too)
    // No BitBlt fallback: a copy from the window's DC takes whatever covers it on the screen, so another program's
    // (private) windows could be captured (psrecomp PS4-36). Without PrintWindow there is no shot.
    if (!PrintWindow(hwnd, mdc, 1 | 2)) {
        SelectObject(mdc, old);
        DeleteObject(bmp);
        DeleteDC(mdc);
        ReleaseDC(hwnd, wdc);
        return "PrintWindow failed";
    }
    BITMAPINFOHEADER bi{sizeof bi, w, -h, 1, 24, BI_RGB};
    const int stride = (w * 3 + 3) & ~3;
    std::vector<u8> px(static_cast<size_t>(stride) * h);
    GetDIBits(mdc, bmp, 0, h, px.data(), reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS);
    SelectObject(mdc, old);
    DeleteObject(bmp);
    DeleteDC(mdc);
    ReleaseDC(hwnd, wdc);
    std::ofstream f(path, std::ios::binary);
    if (!f) return "cannot write " + path;
    BITMAPFILEHEADER fh{0x4D42, static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + sizeof bi + px.size()), 0, 0,
                        sizeof(BITMAPFILEHEADER) + sizeof bi};
    f.write(reinterpret_cast<const char*>(&fh), sizeof fh);
    f.write(reinterpret_cast<const char*>(&bi), sizeof bi);
    f.write(reinterpret_cast<const char*>(px.data()), px.size());
    return "";
}
#endif

std::vector<u8> ParseHex(const std::string& s) {
    std::vector<u8> out;
    std::string h;
    for (char c : s)
        if (std::isxdigit(static_cast<unsigned char>(c))) h += c;
    for (size_t i = 0; i + 1 < h.size(); i += 2) out.push_back(static_cast<u8>(std::stoul(h.substr(i, 2), nullptr, 16)));
    return out;
}

json Run(const std::string& line) {
    std::istringstream in(line);
    std::string cmd;
    in >> cmd;
    if (cmd == "help") {
        return json{{"commands",
                     "status | frames | modules | threads | backtrace <tid> | read <addr> <len> | "
                     "find <start> <end> <hex> [max] | pause | resume | hle count|top [n]|reset|dump <path> | "
                     "screenshot <path.bmp> | pad <button> down|up|tap [ms] | mem"}};
    }
    if (cmd == "status") {
        return json{{"running", true},
                    {"title_id", g_title_id},
                    {"title", g_title},
                    {"frames", g_frames.load()},
                    {"fps", g_fps.load()},
                    {"paused", DebugState.IsGuestThreadsPaused()},
                    {"hle_recording", g_hle_on},
                    {"uptime_s", (NowNs() - g_start_ns) / 1e9}};
    }
    if (cmd == "frames") return Frames();
    if (cmd == "modules") return Modules();
    if (cmd == "mem") return MemJson();
#ifdef _WIN32
    if (cmd == "threads") {
        json list = json::array();
        for (ThreadID tid : DebugState.GuestThreadsCopy()) list.push_back(ThreadInfo(tid, 0));
        return json{{"threads", list}};
    }
    if (cmd == "backtrace") {
        unsigned long tid = 0;
        in >> tid;
        if (!tid) return json{{"error", "backtrace <tid>"}};
        return ThreadInfo(static_cast<DWORD>(tid), 32);
    }
    if (cmd == "screenshot") {
        std::string path;
        std::getline(in >> std::ws, path);
        if (path.empty()) return json{{"error", "screenshot <path.bmp>"}};
        const std::string err = Screenshot(path);
        return err.empty() ? json{{"ok", path}} : json{{"error", err}};
    }
#endif
    if (cmd == "read") {
        std::string a;
        u64 len = 0;
        in >> a >> len;
        const u64 addr = std::strtoull(a.c_str(), nullptr, 16);
        if (!addr || !len || len > (1u << 20)) return json{{"error", "read <hex addr> <len up to 1048576>"}};
        if (!Readable(addr, len)) return json{{"error", "not readable"}, {"addr", Hex(addr)}};
        static const char* d = "0123456789abcdef";
        std::string hex;
        hex.reserve(len * 2);
        const u8* p = reinterpret_cast<const u8*>(addr);
        for (u64 i = 0; i < len; i++) hex += d[p[i] >> 4], hex += d[p[i] & 15];
        return json{{"addr", Hex(addr)}, {"len", len}, {"hex", hex}};
    }
    if (cmd == "find") {
        std::string sa, se, hx;
        size_t max = 64;
        in >> sa >> se >> hx >> max;
        const u64 start = std::strtoull(sa.c_str(), nullptr, 16), end = std::strtoull(se.c_str(), nullptr, 16);
        const auto pat = ParseHex(hx);
        if (!start || end <= start || pat.empty()) return json{{"error", "find <start> <end> <hex> [max]"}};
        json hits = json::array();
        for (u64 page = start & ~0xFFFFull; page < end && hits.size() < max; page += 0x10000) {
            const u64 lo = std::max(page, start), hi = std::min(page + 0x10000 + pat.size() - 1, end);
            if (hi <= lo || !Readable(lo, hi - lo)) continue;
            const u8* p = reinterpret_cast<const u8*>(lo);
            for (u64 i = 0; i + pat.size() <= hi - lo && hits.size() < max; i++)
                if (lo + i < page + 0x10000 && std::memcmp(p + i, pat.data(), pat.size()) == 0)
                    hits.push_back(Hex(lo + i));
        }
        return json{{"hits", hits}};
    }
    if (cmd == "pause") {
        DebugState.PauseGuestThreads();
        return json{{"paused", true}};
    }
    if (cmd == "resume") {
        DebugState.ResumeGuestThreads();
        return json{{"paused", false}};
    }
    if (cmd == "hle") {
        std::string sub;
        in >> sub;
        if (!g_hle_on) return json{{"error", "HLE recording is off: start the emulator with SHADPS4_RE_HLE=1"}};
        if (sub == "count") {
            std::lock_guard lk{g_hle_mutex};
            u64 calls = 0, used = 0;
            for (auto* s : g_hle_slots) calls += s->count, used += s->count != 0;
            return json{{"functions", g_hle_slots.size()}, {"called", used}, {"calls", calls}};
        }
        if (sub == "top") {
            size_t n = 20;
            in >> n;
            return json{{"top", HleList(n ? n : 20)}};
        }
        if (sub == "reset") {
            std::lock_guard lk{g_hle_mutex};
            for (auto* s : g_hle_slots) s->count = s->last_caller = s->first_caller = 0;
            return json{{"reset", true}};
        }
        if (sub == "dump") {
            std::string path;
            std::getline(in >> std::ws, path);
            std::ofstream f(path);
            if (!f) return json{{"error", "cannot write " + path}};
            f << HleList(0).dump(1) << "\n";
            return json{{"ok", path}};
        }
        return json{{"error", "hle count | top [n] | reset | dump <path>"}};
    }
    if (cmd == "pad") {
        std::string name, how;
        int ms = 150;
        in >> name >> how >> ms;
        B b;
        if (!FindButton(name, &b) || (how != "down" && how != "up" && how != "tap"))
            return json{{"error", "pad <button> down|up|tap [ms]"}};
        if (how == "down" || how == "tap") Pad()->Button(b, true);
        if (how == "tap") std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        if (how == "up" || how == "tap") Pad()->Button(b, false);
        return json{{"pad", name}, {"action", how}};
    }
    return json{{"error", "unknown command '" + cmd + "' (help)"}};
}

#ifdef _WIN32
void Serve(SOCKET c) {
    std::string line;
    bool first = true;
    char ch;
    while (recv(c, &ch, 1, 0) == 1) {
        if (ch == '\r') continue;
        if (ch != '\n') {
            if (line.size() < 4096) line += ch;
            continue;
        }
        if (first && (line.rfind("GET ", 0) == 0 || line.rfind("POST ", 0) == 0 || line.rfind("HEAD ", 0) == 0 ||
                      line.rfind("OPTIONS ", 0) == 0 || line.rfind("PUT ", 0) == 0)) {
            send(c, "{\"error\":\"not HTTP\"}\n", 21, 0);
            return;
        }
        first = false;
        if (line.empty()) continue;
        std::string reply;
        try {
            reply = Run(line).dump() + "\n";
        } catch (const std::exception& e) {
            reply = json{{"error", e.what()}}.dump() + "\n";
        }
        line.clear();
        for (size_t off = 0; off < reply.size();) {
            const int k = send(c, reply.data() + off, static_cast<int>(reply.size() - off), 0);
            if (k <= 0) return;
            off += k;
        }
    }
}

void StartServer() {
    const char* e = std::getenv("SHADPS4_RE_API_PORT");
    const int port = e ? std::atoi(e) : 0;
    if (port <= 0 || port > 65535) return;
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd)) return;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(static_cast<u16>(port));
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (s == INVALID_SOCKET || bind(s, reinterpret_cast<sockaddr*>(&sa), sizeof sa) || listen(s, 1)) {
        LOG_ERROR(Debug, "[re-api] cannot listen on 127.0.0.1:{}", port);
        return;
    }
    LOG_INFO(Debug, "[re-api] listening on 127.0.0.1:{} (help)", port);
    std::fprintf(stderr, "[re-api] listening on 127.0.0.1:%d (help)\n", port);
    std::thread([s] {
        for (;;) {
            SOCKET c = accept(s, nullptr, nullptr);
            if (c == INVALID_SOCKET) continue;
            Serve(c);
            closesocket(c);
        }
    }).detach();
}
#else
void StartServer() {}
#endif

#ifdef _WIN32
// ---- execute and data watchpoints (SHADPS4_RE_WATCH_FN, SHADPS4_RE_WATCH_MEM)
u64 g_eboot_base, g_eboot_end;
struct WatchFn {
    u64 addr, off;
    int data, len, rw, rel; // (data: a data watch; rel 1: pad + off, 2: *(pad + off) + off2)
    s64 doff, doff2;
    u64 last;
};
WatchFn g_wf[4];
int g_nwf;
std::atomic<u64> g_pad_buffer;
std::atomic<long> g_wm_changes;
struct WmPlace {
    u64 pc, ret;
    int slot;
};
WmPlace g_wm_places[512];
int g_wm_nplaces;
struct WfCall {
    u64 fn, site, esi, rdi;
    std::atomic<long> n;
};
WfCall g_wf_calls[1024];
std::atomic<int> g_wf_ncalls;
SRWLOCK g_wf_lock = SRWLOCK_INIT;

u64 WmRead(const WatchFn& w) {
    u64 v = 0;
    std::memcpy(&v, reinterpret_cast<const void*>(w.addr), w.len);
    return v;
}

std::string Where(u64 pc) {
    char b[64];
    if (pc >= g_eboot_base && pc < g_eboot_end)
        std::snprintf(b, sizeof b, "eboot+%llx", (unsigned long long)(pc - g_eboot_base));
    else
        std::snprintf(b, sizeof b, "%llx", (unsigned long long)pc);
    return b;
}

LONG WINAPI WatchFnHandler(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* cx = ep->ContextRecord;
    const DWORD64 dr6 = cx->Dr6;
    if (!(dr6 & 0xF)) return EXCEPTION_CONTINUE_SEARCH;
    static thread_local int inside;
    if (inside) { // (the handler's own reads of a watched value)
        cx->Dr6 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    inside = 1;
    for (int k = 0; k < g_nwf; k++) {
        if (!(dr6 & (1u << k))) continue;
        WatchFn& w = g_wf[k];
        if (w.data) {
            const u64 pc = cx->Rip, ret = *reinterpret_cast<const u64*>(cx->Rsp), now = WmRead(w);
            if (now != w.last && ++g_wm_changes <= 400) {
                std::fprintf(stderr, "[watch] %d %llx: %llx -> %llx by %s\n", k, (unsigned long long)w.addr,
                             (unsigned long long)w.last, (unsigned long long)now, Where(pc).c_str());
                std::fflush(stderr);
            }
            w.last = now;
            bool fresh = true;
            AcquireSRWLockExclusive(&g_wf_lock);
            for (int i = 0; i < g_wm_nplaces; i++)
                if (g_wm_places[i].pc == pc && g_wm_places[i].ret == ret && g_wm_places[i].slot == k) fresh = false;
            if (fresh && g_wm_nplaces < 512) g_wm_places[g_wm_nplaces++] = {pc, ret, k};
            else fresh = false;
            ReleaseSRWLockExclusive(&g_wf_lock);
            if (fresh) {
                std::fprintf(stderr, "[watch] %d %llx %s by %s (thread %lu, [rsp] %s), value now 0x%llx\n", k,
                             (unsigned long long)w.addr, w.rw ? "rw" : "w", Where(pc).c_str(), GetCurrentThreadId(),
                             Where(ret).c_str(), (unsigned long long)now);
                std::fflush(stderr);
            }
            continue;
        }
        const u64 ret = *reinterpret_cast<const u64*>(cx->Rsp);
        u64 site = ret >= g_eboot_base && ret < g_eboot_end ? ret - g_eboot_base : ret;
        // SHADPS4_RE_WATCH_FN_ARG2=<off1>,<off2>: the dword at [[rdx+off1]+off2] replaces the call site in the key
        // (a script argument: Havok Script's frame base is at [L+0x50], slot 2's value at +0x18; PS4-45)
        static const char* a2 = std::getenv("SHADPS4_RE_WATCH_FN_ARG2");
        if (a2 && *a2) {
            char* e2;
            const s64 o1 = std::strtoll(a2, &e2, 16), o2 = *e2 == ',' ? std::strtoll(e2 + 1, nullptr, 16) : 0;
            const u64 p = *reinterpret_cast<const u64*>(cx->Rdx + o1);
            site = p ? *reinterpret_cast<const u32*>(p + o2) : 0xdead00000000ull;
        }
        const u64 esi = static_cast<u32>(cx->Rsi), rdi = cx->Rdi;
        // SHADPS4_RE_WATCH_FN_SEQ=<n>: the first n calls in order, one line each (psrecomp's LARECOMP_WATCH_FN_SEQ)
        static std::atomic<long> seq_left{[] {
            const char* q = std::getenv("SHADPS4_RE_WATCH_FN_SEQ");
            return q && *q ? std::atol(q) : 0L;
        }()};
        if (seq_left.load() > 0 && seq_left.fetch_sub(1) > 0) {
            std::fprintf(stderr, "[watch-seq] eboot+%llx %llx %llx %llx %lu\n", (unsigned long long)w.off,
                         (unsigned long long)site, (unsigned long long)esi, (unsigned long long)rdi,
                         (unsigned long)GetCurrentThreadId());
        }
        const int n = g_wf_ncalls.load();
        int i = 0;
        for (; i < n; i++)
            if (g_wf_calls[i].fn == w.off && g_wf_calls[i].site == site && g_wf_calls[i].esi == esi &&
                g_wf_calls[i].rdi == rdi)
                break;
        if (i < n) g_wf_calls[i].n++;
        else {
            AcquireSRWLockExclusive(&g_wf_lock);
            const int m = g_wf_ncalls.load();
            if (m < 1024) {
                g_wf_calls[m].fn = w.off, g_wf_calls[m].site = site, g_wf_calls[m].esi = esi;
                g_wf_calls[m].rdi = rdi;
                g_wf_calls[m].n = 1;
                g_wf_ncalls.store(m + 1);
                std::fprintf(stderr, "[watch-fn] eboot+%llx called from %s with esi %llu (rdi %llx)\n",
                             (unsigned long long)w.off, Where(ret).c_str(), (unsigned long long)esi,
                             (unsigned long long)rdi);
                std::fflush(stderr);
            }
            ReleaseSRWLockExclusive(&g_wf_lock);
        }
        cx->EFlags |= 0x10000; // (RF: run the instruction without trapping again)
    }
    inside = 0;
    cx->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

void WatchFnArmAll() {
    const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te{};
    te.dwSize = sizeof te;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
        HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE,
                               te.th32ThreadID);
        if (!th) continue;
        if (SuspendThread(th) != static_cast<DWORD>(-1)) {
            CONTEXT cx{};
            cx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(th, &cx)) {
                DWORD64* dr[4] = {&cx.Dr0, &cx.Dr1, &cx.Dr2, &cx.Dr3};
                for (int k = 0; k < g_nwf; k++) {
                    cx.Dr7 &= ~((3ull << (2 * k)) | (0xFull << (16 + 4 * k)));
                    if (!g_wf[k].addr) continue;
                    *dr[k] = g_wf[k].addr;
                    if (g_wf[k].data) {
                        const unsigned len = g_wf[k].len == 1 ? 0 : g_wf[k].len == 2 ? 1 : g_wf[k].len == 8 ? 2 : 3;
                        const unsigned rw = g_wf[k].rw ? 3 : 1;
                        cx.Dr7 |= (1ull << (2 * k)) | ((DWORD64)rw << (16 + 4 * k)) | ((DWORD64)len << (18 + 4 * k));
                    } else {
                        cx.Dr7 |= 1ull << (2 * k); // (execute, length 1: both fields 00)
                    }
                }
                SetThreadContext(th, &cx);
            }
            ResumeThread(th);
        }
        CloseHandle(th);
    }
    CloseHandle(snap);
}

void WatchFnStart() {
    const char* e = std::getenv("SHADPS4_RE_WATCH_FN");
    const char* m = std::getenv("SHADPS4_RE_WATCH_MEM");
    if ((!e || !*e) && (!m || !*m)) return;
    std::thread([fns = std::string(e ? e : ""), mems = std::string(m ? m : "")] {
        const double from = EnvSeconds("SHADPS4_RE_WATCH_FROM", 0);
        if (from > 0) std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<long long>(from * 1000)));
        auto* mod = Common::Singleton<Core::Linker>::Instance()->GetModule(0);
        if (!mod) return;
        g_eboot_base = mod->GetBaseAddress(), g_eboot_end = g_eboot_base + mod->aligned_base_size;
        for (const char* f = fns.c_str(); *f && g_nwf < 4;) {
            char* end;
            const u64 off = std::strtoull(f, &end, 16);
            if (end == f) break;
            g_wf[g_nwf] = {};
            g_wf[g_nwf].addr = g_eboot_base + off, g_wf[g_nwf].off = off;
            g_nwf++;
            f = *end == ',' ? end + 1 : end;
        }
        for (const char* f = mems.c_str(); *f && g_nwf < 4;) {
            char* end;
            WatchFn w{};
            w.data = 1, w.len = 4, w.rw = 1;
            const int deref = *f == '*';
            if (!std::strncmp(f + deref, "pad", 3)) {
                w.rel = deref ? 2 : 1;
                f += deref + 3;
                w.doff = std::strtoll(f, &end, 16), f = end;
                if (deref && *f == '+') w.doff2 = std::strtoll(f + 1, &end, 16), f = end;
            } else {
                w.addr = std::strtoull(f, &end, 16);
                if (end == f) break;
                f = end;
            }
            if (*f == ':' && f[1] >= '0' && f[1] <= '9') w.len = static_cast<int>(std::strtol(f + 1, &end, 10)), f = end;
            if (*f == ':') {
                w.rw = !(f[1] == 'w' && f[2] != 'r');
                f++;
                while (*f && *f != ',') f++;
            }
            if (w.len != 1 && w.len != 2 && w.len != 4 && w.len != 8) w.len = 4;
            if (w.rel) {
                const u64 pad = g_pad_buffer.load();
                if (!pad) {
                    std::fprintf(stderr, "[watch] %d: the game has not read the pad yet: off\n", g_nwf);
                    w.addr = 0;
                } else {
                    u64 a = pad + static_cast<u64>(w.doff);
                    if (w.rel == 2) a = *reinterpret_cast<const u64*>(a) + static_cast<u64>(w.doff2);
                    w.addr = a;
                }
            }
            w.addr &= ~static_cast<u64>(w.len - 1);
            if (w.addr) {
                w.last = WmRead(w);
                std::fprintf(stderr, "[watch] %d resolved to %llx (value 0x%llx)\n", g_nwf, (unsigned long long)w.addr,
                             (unsigned long long)w.last);
            }
            g_wf[g_nwf++] = w;
            if (*f == ',') f++;
        }
        AddVectoredExceptionHandler(1, WatchFnHandler);
        WatchFnArmAll();
        std::fprintf(stderr, "[watch-fn] armed %d watchpoint(s), eboot at %llx\n", g_nwf,
                     (unsigned long long)g_eboot_base);
        std::fflush(stderr);
        for (unsigned tick = 1;; tick++) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            WatchFnArmAll();
            if (tick % 5) continue;
            const int n = g_wf_ncalls.load();
            for (int i = 0; i < n; i++)
                std::fprintf(stderr, "[watch-fn] eboot+%llx from %llx esi %llu rdi %llx: %ld calls\n",
                             (unsigned long long)g_wf_calls[i].fn, (unsigned long long)g_wf_calls[i].site,
                             (unsigned long long)g_wf_calls[i].esi, (unsigned long long)g_wf_calls[i].rdi,
                             g_wf_calls[i].n.load());
            std::fflush(stderr);
        }
    }).detach();
}
#else
void WatchFnStart() {}
#endif

} // namespace

void NotePadBuffer(u64 addr) {
#ifdef _WIN32
    u64 none = 0;
    g_pad_buffer.compare_exchange_strong(none, addr);
#endif
}

void Start(Frontend::WindowSDL* window, const std::string& title_id, const std::string& title) {
    g_window = window;
    g_title_id = title_id;
    g_title = title;
    StartServer();
    InputScriptStart();
    WatchFnStart();
    if (g_hle_on) LOG_INFO(Debug, "[re-api] HLE call recording on ({} functions bound so far)", g_hle_slots.size());
}

void OnPresent() {
    static const double fps_s = EnvSeconds("SHADPS4_RE_FPS_EVERY", 5), mem_s = EnvSeconds("SHADPS4_RE_MEM_EVERY", 30);
    static u64 lt0, last, worst, n, mt0;
    const u64 now = NowNs();
    if (!lt0) lt0 = last = mt0 = now;
    else {
        std::lock_guard lk{g_times_mutex};
        g_times[g_tpos] = static_cast<float>((now - last) / 1e6);
        g_tpos = (g_tpos + 1) % kTimes;
        if (g_ntimes < kTimes) g_ntimes++;
    }
    if (now - last > worst) worst = now - last;
    last = now, n++;
    g_frames++;
    if (now - lt0 >= 1000000000ull * 5 || (fps_s > 0 && now - lt0 >= static_cast<u64>(fps_s * 1e9))) {
        const double s = (now - lt0) / 1e9;
        g_fps = static_cast<float>(n / s);
        if (fps_s > 0) {
            std::fprintf(stderr, "[fps] %.1f presents/s over %.1f s, longest gap %.0f ms\n", n / s, s, worst / 1e6);
            std::fflush(stderr);
        }
        lt0 = now, n = 0, worst = 0;
    }
    if (mem_s > 0 && now - mt0 >= static_cast<u64>(mem_s * 1e9)) {
        MemLine();
        mt0 = now;
    }
}

u64 WrapHle(u64 target, const std::string& library, const std::string& nid_name, const std::string& name) {
#if defined(_WIN32) && defined(ARCH_X86_64)
    if (!g_hle_on || !target) return target;
    std::lock_guard lk{g_hle_mutex};
    if (auto it = g_hle_thunks.find(target); it != g_hle_thunks.end()) return it->second;
    constexpr size_t kThunk = 64;
    if (g_thunk_used + kThunk > g_thunk_cap) {
        g_thunk_cap = 1 << 20;
        g_thunk_page = static_cast<u8*>(
            VirtualAlloc(nullptr, g_thunk_cap, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        g_thunk_used = 0;
        if (!g_thunk_page) return target;
    }
    auto* slot = new HleSlot{0, 0, target, 0, library, nid_name, name};
    u8* t = g_thunk_page + g_thunk_used;
    g_thunk_used += kThunk;
    // mov r11, slot ; lock inc qword [r11] ; push rax ; mov rax, [rsp+8] ; mov [r11+8], rax ;
    // cmp qword [r11+24], 0 ; jne skip ; mov [r11+24], rax ; skip: pop rax ; jmp qword [r11+16]
    // (r11 is scratch at a call in the SysV ABI and carries no argument; rax is saved for al, the vector-register
    // count of a variadic call)
    size_t k = 0;
    auto put = [&](std::initializer_list<u8> b) {
        for (u8 x : b) t[k++] = x;
    };
    put({0x49, 0xBB});
    std::memcpy(t + k, &slot, 8);
    k += 8;
    put({0xF0, 0x49, 0xFF, 0x03});             // lock inc qword [r11]
    put({0x50});                               // push rax
    put({0x48, 0x8B, 0x44, 0x24, 0x08});       // mov rax, [rsp+8]
    put({0x49, 0x89, 0x43, 0x08});             // mov [r11+8], rax
    put({0x49, 0x83, 0x7B, 0x18, 0x00});       // cmp qword [r11+24], 0
    put({0x75, 0x04});                         // jne +4
    put({0x49, 0x89, 0x43, 0x18});             // mov [r11+24], rax
    put({0x58});                               // pop rax
    put({0x41, 0xFF, 0x63, 0x10});             // jmp qword [r11+16]
    FlushInstructionCache(GetCurrentProcess(), t, k);
    g_hle_slots.push_back(slot);
    const u64 thunk = reinterpret_cast<u64>(t);
    g_hle_thunks.emplace(target, thunk);
    return thunk;
#else
    return target;
#endif
}

} // namespace Core::ReApi

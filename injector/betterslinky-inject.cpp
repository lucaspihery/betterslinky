// betterslinky-inject.cpp — BetterSlinky DLL Injector
//
// Two injection modes:
//   Default       : LoadLibraryW (classic, simple)
//   --manual-map  : Manual map (no LoadLibrary, hidden from module lists)
//
// Build (all modes):
//   clang-cl /nologo /EHsc /O2 /W3 /std:c++17 ^
//       /Fe:betterslinky-inject.exe ^
//       injector/betterslinky-inject.cpp injector/manual_map.cpp ^
//       user32.lib kernel32.lib advapi32.lib
//
// Or via CMake:
//   cmake --build build --target betterslinky_inject

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <wchar.h>
#include <string.h>
#include <stdarg.h>

#include "manual_map.h"

// == build config =============================================================

#define VERSION         "2.0.0"
#define DEFAULT_DLL     L"libslinky.dll"
#define INJECT_TIMEOUT  20000   // ms (LoadLibraryW path)

// == ANSI colors ==============================================================

#define COL_RESET   "\x1b[0;97m"   // back to plain text, in bright white
#define COL_DEFAULT "\x1b[0m"      // the console's own colours, restored on exit
#define COL_BOLD    "\x1b[1m"
#define COL_RED     "\x1b[31m"
#define COL_GREEN   "\x1b[32m"
#define COL_YELLOW  "\x1b[33m"
#define COL_CYAN    "\x1b[36m"
#define COL_ACCENT  "\x1b[38;2;205;120;55m"   // orange-brown, like the dachshund's coat
#define COL_MAGENTA "\x1b[35m"

static bool g_color = true;
static bool g_anim  = true;

// All console output goes through g_out, because the dachshund is redrawn
// from its own thread while the injection logs below it.
static CRITICAL_SECTION g_out;
// Lines printed since the line right under the dog, so the dog thread knows
// how far up to move the cursor to redraw it.
static int g_lines_below = 0;

static void enable_vt_colors() {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h == INVALID_HANDLE_VALUE) { g_color = false; return; }
    DWORD mode = 0;
    if (!GetConsoleMode(h, &mode)) { g_color = false; return; }
    if (!SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING))
        g_color = false;
}

static void log_line(FILE* f, const char* tag_col, const char* tag, const char* fmt, va_list va) {
    EnterCriticalSection(&g_out);
    fflush(stdout);
    if (g_color) fprintf(f, "%s%s" COL_RESET, tag_col, tag);
    else         fputs(tag, f);
    vfprintf(f, fmt, va);
    fputc('\n', f);
    fflush(f);
    ++g_lines_below;
    LeaveCriticalSection(&g_out);
}

void log_ok(const char* fmt, ...) {
    va_list va; va_start(va, fmt); log_line(stdout, COL_GREEN, "[+] ", fmt, va); va_end(va);
}
void log_info(const char* fmt, ...) {
    va_list va; va_start(va, fmt); log_line(stdout, COL_ACCENT, "[*] ", fmt, va); va_end(va);
}
void log_warn(const char* fmt, ...) {
    va_list va; va_start(va, fmt); log_line(stdout, COL_YELLOW, "[!] ", fmt, va); va_end(va);
}
void log_err(const char* fmt, ...) {
    va_list va; va_start(va, fmt); log_line(stderr, COL_RED, "[-] ", fmt, va); va_end(va);
}

// == spinner ==================================================================

static int g_spin_idx = 0;
static void spin(const char* msg) {
    if (!g_anim) return;
    static const char* F = "|/-\\";
    EnterCriticalSection(&g_out);
    printf("\r%s%c%s %s... ", g_color ? COL_ACCENT : "", F[g_spin_idx++ & 3], g_color ? COL_RESET : "", msg);
    fflush(stdout);
    LeaveCriticalSection(&g_out);
}
static void spin_clear() {
    if (!g_anim) return;
    EnterCriticalSection(&g_out);
    printf("\r                                              \r");
    fflush(stdout);
    LeaveCriticalSection(&g_out);
}

// == pixel-art dachshund ======================================================
//
// Drawn with 24-bit ANSI colors and the half-block "▀": each console character
// shows two pixels (foreground on top, background below). It trots on the spot
// in a loop, like a GIF, from its own thread while the injection runs, and
// stops when the injector exits. Static with --no-anim, hidden with --no-color.

static const char* const DOG[] = {
    "..........................KKKK..........",
    "........................KKBBBBKK........",
    ".......................KBBBBBBBBK.......",
    ".......................KBBBBBKKBBK......",
    "..KK..................KDDBBBBWEBBBKKK...",
    ".KBK.................KDDDDBBBEEBBBBBBKK.",
    ".KBK.KKKKKKKKKKKKKKKKDDDDDDBBBBBBLLLLNNK",
    "..KBKBBBBBBBBBBBBBBBBDDDDDDKBBBLLLLLLNK.",
    "...KBBBBBBBBBBBBBBBBBCDDDDDKKLLLLLLKKK..",
    "...KBBBBBBBBBBBBBBBBBCKDDDK..KKKKKK.....",
    "...KBBBBBBBBBBBBBBBBBBCKDK..............",
    "...KBBBBBLLLLLLLLLLLLBBBK...............",
    "....KBBKKKKKKKKKKKKKKBBK................",   // legs: rows 12-15,
    "....KBBK............KBBK................",   // replaced per frame
    "...KBBBK...........KBBBK................",
    "...KKKKK...........KKKKK................",
};
#define DOG_ROWS  ((int)(sizeof(DOG) / sizeof(DOG[0])))
#define DOG_LINES (DOG_ROWS / 2)

// The tail (rows 4-7, columns 0-4) and the legs (rows 12-15) change per frame.
static const char* const DOG_TAIL[2][4] = {
    { "..KK.", ".KBK.", ".KBK.", "..KBK" },   // up
    { ".....", "KKK..", "KBBK.", ".KKBK" },   // wagging
};
static const char* const DOG_LEGS[3][4] = {
    {   "....KBBKKKKKKKKKKKKKKBBK................",   // standing
        "....KBBK............KBBK................",
        "...KBBBK...........KBBBK................",
        "...KKKKK...........KKKKK................" },
    {   "....KBBKKKKKKKKKKKKKKBBK................",   // stride
        "...KBBK..............KBBK...............",
        "..KBBBK...............KBBBK.............",
        "..KKKKK...............KKKKK............." },
    {   "....KBBKKKKKKKKKKKKKKBBK................",   // legs crossing
        ".....KBBK..........KBBK.................",
        "....KBBBK.........KBBBK.................",
        "....KKKKK.........KKKKK................." },
};

static bool dog_rgb(char c, int* r, int* g, int* b) {
    switch (c) {
        case 'K': *r = 40;  *g = 22;  *b = 14;  return true;  // outline
        case 'B': *r = 150; *g = 82;  *b = 38;  return true;  // coat
        case 'D': *r = 92;  *g = 48;  *b = 22;  return true;  // ear
        case 'L': *r = 214; *g = 160; *b = 100; return true;  // snout, belly
        case 'W': *r = 255; *g = 255; *b = 255; return true;  // eye shine
        case 'E': *r = 10;  *g = 10;  *b = 10;  return true;  // eye
        case 'N': *r = 20;  *g = 20;  *b = 20;  return true;  // nose
        case 'C': *r = 220; *g = 40;  *b = 40;  return true;  // collar
        default:  return false;
    }
}

static char dog_px(int y, int x, int tail, int legs) {
    if (y >= 4 && y <= 7 && x < 5) return DOG_TAIL[tail][y - 4][x];
    if (y >= 12)                   return DOG_LEGS[legs][y - 12][x];
    return DOG[y][x];
}

// Prints the dog's DOG_LINES lines, each ending with a newline. Caller holds g_out.
static void draw_dog_frame(int tail, int legs) {
    for (int y = 0; y + 1 < DOG_ROWS; y += 2) {
        fputs("  ", stdout);
        for (int x = 0; DOG[y][x]; ++x) {
            int tr, tg, tb, br, bg, bb;
            bool top = dog_rgb(dog_px(y, x, tail, legs), &tr, &tg, &tb);
            bool bot = dog_rgb(dog_px(y + 1, x, tail, legs), &br, &bg, &bb);
            if (top && bot)
                printf("\x1b[38;2;%d;%d;%dm\x1b[48;2;%d;%d;%dm\xE2\x96\x80" COL_RESET, tr, tg, tb, br, bg, bb);
            else if (top)
                printf("\x1b[38;2;%d;%d;%dm\xE2\x96\x80" COL_RESET, tr, tg, tb);
            else if (bot)
                printf("\x1b[38;2;%d;%d;%dm\xE2\x96\x84" COL_RESET, br, bg, bb);
            else
                putchar(' ');
        }
        putchar('\n');
    }
}

// Redraws the dog in place: save the cursor, move up to the dog, draw, restore.
// Skipped once the dog has scrolled out of the visible window.
static void redraw_dog(int tail, int legs) {
    EnterCriticalSection(&g_out);
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    int up = DOG_LINES + g_lines_below;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &csbi) &&
        csbi.dwCursorPosition.Y - csbi.srWindow.Top >= up) {
        printf("\x1b" "7" "\x1b[%dA\r", up);
        draw_dog_frame(tail, legs);
        fputs("\x1b" "8", stdout);
        fflush(stdout);
    }
    LeaveCriticalSection(&g_out);
}

#define DOG_FRAME_MS 120

static HANDLE        g_dog_thread = nullptr;
static volatile LONG g_dog_stop   = 0;
static UINT          g_old_cp     = 0;

static DWORD WINAPI dog_thread(LPVOID) {
    static const int CYCLE_LEGS[4] = { 0, 1, 0, 2 };
    for (unsigned f = 1; !g_dog_stop; ++f) {
        Sleep(DOG_FRAME_MS);
        if (g_dog_stop) break;
        redraw_dog(f & 1, CYCLE_LEGS[f & 3]);
    }
    return 0;
}

// Restores the cursor and the code page if the user closes with Ctrl+C.
static BOOL WINAPI on_console_ctrl(DWORD) {
    fputs("\x1b[?25h" COL_DEFAULT, stdout);
    fflush(stdout);
    if (g_old_cp) SetConsoleOutputCP(g_old_cp);
    return FALSE;
}

static void start_dog() {
    if (!g_color) return;
    g_old_cp = GetConsoleOutputCP();
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCtrlHandler(on_console_ctrl, TRUE);
    EnterCriticalSection(&g_out);
    draw_dog_frame(0, 0);
    putchar('\n');
    g_lines_below = 1;
    if (g_anim) fputs("\x1b[?25l", stdout);   // hide the cursor while animating
    fflush(stdout);
    LeaveCriticalSection(&g_out);
    if (g_anim) g_dog_thread = CreateThread(nullptr, 0, dog_thread, nullptr, 0, nullptr);
}

static void stop_dog() {
    if (g_dog_thread) {
        InterlockedExchange(&g_dog_stop, 1);
        WaitForSingleObject(g_dog_thread, INFINITE);
        CloseHandle(g_dog_thread);
        g_dog_thread = nullptr;
        redraw_dog(0, 0);
        fputs("\x1b[?25h", stdout);
        fflush(stdout);
    }
    if (g_old_cp) { SetConsoleOutputCP(g_old_cp); g_old_cp = 0; }
}

// == process detection ========================================================

static const wchar_t* MC_WINDOW_CLASSES[] = { L"LWJGL", L"GLFW30", L"LWJGL Canary", nullptr };
static const wchar_t* MC_PROC_NAMES[]     = { L"javaw.exe", L"java.exe", L"minecraft.exe", L"minecraftlauncher.exe", nullptr };

struct EnumCtx { DWORD pid; bool found; };

static BOOL CALLBACK enum_windows_cb(HWND hwnd, LPARAM lp) {
    if (!IsWindowVisible(hwnd)) return TRUE;
    WCHAR cls[64] = {};
    GetClassNameW(hwnd, cls, 64);
    for (int i = 0; MC_WINDOW_CLASSES[i]; ++i) {
        if (wcsncmp(cls, MC_WINDOW_CLASSES[i], wcslen(MC_WINDOW_CLASSES[i])) == 0) {
            auto* ctx = reinterpret_cast<EnumCtx*>(lp);
            GetWindowThreadProcessId(hwnd, &ctx->pid);
            ctx->found = true;
            return FALSE;
        }
    }
    return TRUE;
}

static DWORD find_minecraft_pid() {
    EnumCtx ctx = {};
    EnumWindows(enum_windows_cb, reinterpret_cast<LPARAM>(&ctx));
    if (ctx.found) return ctx.pid;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe = { sizeof(pe) };
    DWORD found = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            for (int i = 0; MC_PROC_NAMES[i]; ++i)
                if (_wcsicmp(pe.szExeFile, MC_PROC_NAMES[i]) == 0) { found = pe.th32ProcessID; break; }
        } while (!found && Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

static DWORD find_pid_by_name(const wchar_t* substr) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe = { sizeof(pe) };
    DWORD found = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, substr) == 0 || wcsstr(pe.szExeFile, substr))
                { found = pe.th32ProcessID; break; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

static void list_processes() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) { log_err("Snapshot failed"); return; }
    PROCESSENTRY32W pe = { sizeof(pe) };
    printf(g_color ? COL_BOLD "  %-8s  %s\n" COL_RESET : "  %-8s  %s\n", "PID", "Name");
    printf("  --------  ----------------------\n");
    if (Process32FirstW(snap, &pe)) {
        do {
            bool mc = false;
            for (int i = 0; MC_PROC_NAMES[i]; ++i)
                if (_wcsicmp(pe.szExeFile, MC_PROC_NAMES[i]) == 0) { mc = true; break; }
            if (mc && g_color)
                printf(COL_GREEN "  %-8lu  %ls\n" COL_RESET, (unsigned long)pe.th32ProcessID, pe.szExeFile);
            else
                printf("  %-8lu  %ls\n", (unsigned long)pe.th32ProcessID, pe.szExeFile);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
}

// == privilege ================================================================

static bool acquire_debug_privilege() {
    HANDLE tok;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok))
        return false;
    TOKEN_PRIVILEGES tp = {};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    bool ok = LookupPrivilegeValue(nullptr, SE_DEBUG_NAME, &tp.Privileges[0].Luid) &&
              AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr) &&
              GetLastError() == ERROR_SUCCESS;
    CloseHandle(tok);
    return ok;
}

// == DLL path resolution ======================================================

#define PATH_MAX_W 32768

static bool resolve_dll_path(const wchar_t* hint, wchar_t* out, DWORD len) {
    if (hint) {
        if (GetFileAttributesW(hint) != INVALID_FILE_ATTRIBUTES)
            return GetFullPathNameW(hint, len, out, nullptr) != 0;
        return false;
    }
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    wchar_t* sep = wcsrchr(self, L'\\');
    wchar_t dir[MAX_PATH] = {};
    if (sep) wcsncpy_s(dir, MAX_PATH, self, sep - self);

    static const wchar_t* SUFFIXES[] = {
        L"", L"\\..\\build\\cmake", L"\\build\\cmake", L"\\build", L"\\bin", nullptr
    };
    for (int i = 0; SUFFIXES[i]; ++i) {
        wchar_t cand[PATH_MAX_W] = {};
        _snwprintf_s(cand, PATH_MAX_W, _TRUNCATE, L"%s%s\\%s", dir, SUFFIXES[i], DEFAULT_DLL);
        if (GetFileAttributesW(cand) != INVALID_FILE_ATTRIBUTES)
            return GetFullPathNameW(cand, len, out, nullptr) != 0;
    }
    return false;
}

// == PE validation ============================================================

static bool validate_dll(const wchar_t* path, bool* out_x64) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    IMAGE_DOS_HEADER dos = {}; DWORD rd = 0;
    bool ok = ReadFile(f, &dos, sizeof(dos), &rd, nullptr) && dos.e_magic == IMAGE_DOS_SIGNATURE;
    if (ok) {
        SetFilePointer(f, dos.e_lfanew, nullptr, FILE_BEGIN);
        DWORD sig = 0; ReadFile(f, &sig, 4, &rd, nullptr);
        ok = sig == IMAGE_NT_SIGNATURE;
        if (ok) {
            IMAGE_FILE_HEADER fh = {}; ReadFile(f, &fh, sizeof(fh), &rd, nullptr);
            *out_x64 = (fh.Machine == IMAGE_FILE_MACHINE_AMD64);
        }
    }
    CloseHandle(f);
    return ok;
}

// == DLL file reader (manual map) =============================================

static BYTE* read_dll_file(const wchar_t* path, SIZE_T* out_size) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(f, &sz)) { CloseHandle(f); return nullptr; }
    auto* buf = (BYTE*)VirtualAlloc(nullptr, (SIZE_T)sz.QuadPart,
                                    MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buf) { CloseHandle(f); return nullptr; }
    DWORD rd = 0;
    if (!ReadFile(f, buf, (DWORD)sz.QuadPart, &rd, nullptr)) {
        VirtualFree(buf, 0, MEM_RELEASE); CloseHandle(f); return nullptr;
    }
    CloseHandle(f);
    *out_size = (SIZE_T)sz.QuadPart;
    return buf;
}

// == injection ================================================================

static bool g_manual_map = false;

static bool inject(DWORD pid, const wchar_t* dll_path) {
    log_info("Target PID : %lu", (unsigned long)pid);
    log_info("Mode       : %s",
        g_manual_map ? "manual map (hidden from module list)" : "LoadLibraryW");

    if (acquire_debug_privilege())
        log_info("Debug privilege acquired");

    HANDLE proc = OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION |
        PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_QUERY_INFORMATION,
        FALSE, pid);
    if (!proc) {
        DWORD e = GetLastError();
        if (e == ERROR_ACCESS_DENIED)
            log_err("Access denied (error %lu) — try running as Administrator", (unsigned long)e);
        else
            log_err("OpenProcess failed (error %lu)", (unsigned long)e);
        return false;
    }

    BOOL wow64 = FALSE;
    if (IsWow64Process(proc, &wow64) && wow64) {
        log_err("Target is 32-bit; %ls is x64-only", DEFAULT_DLL);
        CloseHandle(proc); return false;
    }

    // ---- manual map ---------------------------------------------------------
    if (g_manual_map) {
        SIZE_T dll_size = 0;
        BYTE* dll_data = read_dll_file(dll_path, &dll_size);
        if (!dll_data) {
            log_err("Cannot read DLL: %ls (error %lu)", dll_path, (unsigned long)GetLastError());
            CloseHandle(proc); return false;
        }
        log_ok("DLL loaded into local memory (%zu bytes)", dll_size);

        bool result = ManualMapDll(proc, dll_data);
        VirtualFree(dll_data, 0, MEM_RELEASE);
        CloseHandle(proc);
        if (!result) log_err("Manual map injection failed");
        return result;
    }

    // ---- LoadLibraryW -------------------------------------------------------
    bool dll_x64 = false;
    if (!validate_dll(dll_path, &dll_x64)) {
        log_warn("DLL failed PE validation — not a valid PE, proceeding anyway");
    } else if (!dll_x64) {
        log_err("DLL is 32-bit but target is 64-bit");
        CloseHandle(proc); return false;
    } else {
        log_ok("DLL validated (x64 PE)");
    }

    SIZE_T path_bytes = (wcslen(dll_path) + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(proc, nullptr, path_bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote || !WriteProcessMemory(proc, remote, dll_path, path_bytes, nullptr)) {
        log_err("Remote memory write failed (error %lu)", (unsigned long)GetLastError());
        if (remote) VirtualFreeEx(proc, remote, 0, MEM_RELEASE);
        CloseHandle(proc); return false;
    }
    log_ok("Path written to remote memory");

    auto load_lib = (LPTHREAD_START_ROUTINE)GetProcAddress(
        GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
    if (!load_lib) {
        log_err("Cannot resolve LoadLibraryW");
        VirtualFreeEx(proc, remote, 0, MEM_RELEASE); CloseHandle(proc); return false;
    }

    HANDLE thread = CreateRemoteThread(proc, nullptr, 0, load_lib, remote, 0, nullptr);
    if (!thread) {
        log_err("CreateRemoteThread failed (error %lu)", (unsigned long)GetLastError());
        VirtualFreeEx(proc, remote, 0, MEM_RELEASE); CloseHandle(proc); return false;
    }
    log_ok("Remote thread started");

    log_info("Waiting up to %d s...", INJECT_TIMEOUT / 1000);
    DWORD elapsed = 0, res = WAIT_TIMEOUT;
    while (elapsed < INJECT_TIMEOUT) {
        spin("Loading"); res = WaitForSingleObject(thread, 100); elapsed += 100;
        if (res != WAIT_TIMEOUT) break;
    }
    spin_clear();

    if (res == WAIT_TIMEOUT) {
        log_warn("Timed out — DLL may still be loading");
        TerminateThread(thread, 0);
    }

    DWORD exit_code = 0;
    GetExitCodeThread(thread, &exit_code);
    CloseHandle(thread);
    VirtualFreeEx(proc, remote, 0, MEM_RELEASE);
    CloseHandle(proc);

    if (!exit_code) {
        log_err("LoadLibraryW returned NULL — injection failed");
        log_err("Check: DLL exists, all dependencies are present");
        return false;
    }
    log_ok("Injected! Module handle: 0x%08lx", (unsigned long)exit_code);
    return true;
}

// == usage ====================================================================

static void usage(const char* name) {
    if (g_color) printf(COL_BOLD COL_ACCENT "BetterSlinky Injector v" VERSION COL_RESET "\n\n");
    else         printf("BetterSlinky Injector v" VERSION "\n\n");
    printf("Usage: %s [options]\n\n", name);
    printf("  -p, --pid        <pid>   Inject into a specific PID\n");
    printf("  -n, --name       <name>  Target first process whose name contains <name>\n");
    printf("  -l, --lib        <path>  DLL to inject (default: %ls)\n", DEFAULT_DLL);
    printf("  -m, --manual-map         Use manual map (hidden from module list)\n");
    printf("  --list                   List all running processes\n");
    printf("  --no-anim                Disable spinner\n");
    printf("  --no-color               Disable colour output\n");
    printf("  -h, --help               Show this help\n\n");
    printf("With no target flag the injector auto-detects Minecraft.\n\n");
    printf("Injection modes:\n");
    printf("  default       LoadLibraryW  — simple, DLL visible in module list\n");
    printf("  -m            Manual map    — no LoadLibrary, hidden from module lists,\n");
    printf("                               supports C++ exceptions, TLS, section cleanup\n");
}

// == entry point ==============================================================

// Keep the console window open a few seconds before exiting, so the result
// (success or error) stays readable when the injector is launched by double-click.
#define CLOSE_DELAY_SEC 3

static void countdown_before_exit() {
    EnterCriticalSection(&g_out);
    printf("\n");
    ++g_lines_below;
    LeaveCriticalSection(&g_out);
    for (int s = CLOSE_DELAY_SEC; s > 0; --s) {
        EnterCriticalSection(&g_out);
        printf("\rClosing in %s%d%s s... ", g_color ? COL_BOLD COL_ACCENT : "", s, g_color ? COL_RESET : "");
        fflush(stdout);
        LeaveCriticalSection(&g_out);
        Sleep(1000);
    }
    stop_dog();
    printf("\n");
}

static int run(int argc, wchar_t** argv) {

    DWORD          target_pid = 0;
    const wchar_t* proc_name  = nullptr;
    const wchar_t* dll_hint   = nullptr;
    bool           do_list    = false;

    for (int i = 1; i < argc; ++i) {
        const wchar_t* a = argv[i];
        if      (wcscmp(a, L"--no-anim")    == 0) g_anim       = false;
        else if (wcscmp(a, L"--no-color")   == 0) g_color      = false;
        else if (wcscmp(a, L"--list")       == 0) do_list      = true;
        else if (wcscmp(a, L"-m") == 0 || wcscmp(a, L"--manual-map") == 0) g_manual_map = true;
        else if (wcscmp(a, L"-h") == 0 || wcscmp(a, L"--help")       == 0)
            { usage("betterslinky-inject.exe"); return 0; }
        else if ((wcscmp(a, L"-p") == 0 || wcscmp(a, L"--pid")  == 0) && i + 1 < argc)
            target_pid = (DWORD)_wtoi(argv[++i]);
        else if ((wcscmp(a, L"-n") == 0 || wcscmp(a, L"--name") == 0) && i + 1 < argc)
            proc_name = argv[++i];
        else if ((wcscmp(a, L"-l") == 0 || wcscmp(a, L"--lib")  == 0) && i + 1 < argc)
            dll_hint = argv[++i];
        else { log_err("Unknown option: %ls", a); usage("betterslinky-inject.exe"); return 1; }
    }

    if (g_color) fputs(COL_RESET, stdout);   // plain text in white, not grey

    if (do_list) { list_processes(); return 0; }

    // Title centred over the dog (2-column indent + 40 pixels wide).
    {
        static const char TITLE[] = "BetterSlinky";
        const int width = 2 + (int)strlen(DOG[0]);
        const int pad   = (width - (int)(sizeof(TITLE) - 1)) / 2;
        printf("\n%*s%s%s%s\n\n", pad > 0 ? pad : 0, "",
               g_color ? COL_BOLD COL_ACCENT : "", TITLE, g_color ? COL_RESET : "");
    }
    start_dog();

    wchar_t dll_path[PATH_MAX_W] = {};
    if (!resolve_dll_path(dll_hint, dll_path, PATH_MAX_W)) {
        if (dll_hint) log_err("DLL not found: %ls", dll_hint);
        else          log_err("Cannot locate %ls — use -l <path>", DEFAULT_DLL);
        return 1;
    }
    log_info("DLL : %ls", dll_path);

    if (!target_pid) {
        if (proc_name) {
            spin("Searching"); Sleep(200); spin_clear();
            target_pid = find_pid_by_name(proc_name);
            if (!target_pid) { log_err("No process matching '%ls'", proc_name); return 1; }
        } else {
            spin("Auto-detecting Minecraft"); Sleep(300); spin_clear();
            target_pid = find_minecraft_pid();
            if (!target_pid) {
                log_err("Minecraft not found — make sure a world is loaded");
                log_info("Use --list to see all processes and -p <pid> to target one");
                return 1;
            }
            log_ok("Minecraft found (PID %lu)", (unsigned long)target_pid);
        }
    }

    return inject(target_pid, dll_path) ? 0 : 1;
}

int wmain(int argc, wchar_t** argv) {
    InitializeCriticalSection(&g_out);
    enable_vt_colors();
    int rc = run(argc, argv);
    countdown_before_exit();
    if (g_color) { fputs(COL_DEFAULT, stdout); fflush(stdout); }
    return rc;
}

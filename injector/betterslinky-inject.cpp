// betterslinky-inject.cpp â€” BetterSlinky DLL Injector
//
// Build:
//   clang-cl /nologo /EHsc /O2 /W3 /Fe:betterslinky-inject.exe ^
//       injector/betterslinky-inject.cpp user32.lib kernel32.lib advapi32.lib
//
// Improvements over OpenSlinky's slinky-inject.cpp:
//   - ANSI color output with VT sequence detection
//   - Spinner animation with --no-anim / --no-color flags
//   - Broader Minecraft process detection (java, javaw, minecraft launchers)
//   - SE_DEBUG_NAME privilege acquisition for restricted processes
//   - PE header validation before injection (checks x64 / valid DLL)
//   - More DLL search paths relative to the injector directory
//   - Cleaner error messages including GetLastError context
//   - --list highlights Minecraft-related processes in green

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <wchar.h>
#include <stdarg.h>

// â”€â”€ build config â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

#define VERSION         "1.0.0"
#define DEFAULT_DLL     L"libslinky.dll"
#define INJECT_TIMEOUT  20000   // ms

// â”€â”€ ANSI colors â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

#define COL_RESET   "\x1b[0m"
#define COL_BOLD    "\x1b[1m"
#define COL_RED     "\x1b[31m"
#define COL_GREEN   "\x1b[32m"
#define COL_YELLOW  "\x1b[33m"
#define COL_CYAN    "\x1b[36m"

static bool g_color = true;
static bool g_anim  = true;

static void enable_vt_colors() {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h == INVALID_HANDLE_VALUE) { g_color = false; return; }
    DWORD mode = 0;
    if (!GetConsoleMode(h, &mode)) { g_color = false; return; }
    if (!SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING))
        g_color = false;
}

static void log_ok(const char *fmt, ...) {
    fputs(g_color ? COL_GREEN "[+] " COL_RESET : "[+] ", stdout);
    va_list va; va_start(va, fmt); vprintf(fmt, va); va_end(va);
    putchar('\n'); fflush(stdout);
}
static void log_info(const char *fmt, ...) {
    fputs(g_color ? COL_CYAN "[*] " COL_RESET : "[*] ", stdout);
    va_list va; va_start(va, fmt); vprintf(fmt, va); va_end(va);
    putchar('\n'); fflush(stdout);
}
static void log_warn(const char *fmt, ...) {
    fputs(g_color ? COL_YELLOW "[!] " COL_RESET : "[!] ", stdout);
    va_list va; va_start(va, fmt); vprintf(fmt, va); va_end(va);
    putchar('\n'); fflush(stdout);
}
static void log_err(const char *fmt, ...) {
    fputs(g_color ? COL_RED "[-] " COL_RESET : "[-] ", stderr);
    va_list va; va_start(va, fmt); vfprintf(stderr, fmt, va); va_end(va);
    fputc('\n', stderr); fflush(stderr);
}

// â”€â”€ spinner â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

static int g_spin_idx = 0;

static void spin(const char *msg) {
    if (!g_anim) return;
    static const char *FRAMES = "|/-\\";
    printf("\r%s%c%s %s... ",
        g_color ? COL_CYAN : "", FRAMES[g_spin_idx++ & 3],
        g_color ? COL_RESET : "", msg);
    fflush(stdout);
}
static void spin_clear() {
    if (!g_anim) return;
    printf("\r                                              \r");
    fflush(stdout);
}

// â”€â”€ process detection â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

// Window class prefixes used by LWJGL / GLFW (Minecraft's display library)
static const wchar_t *MC_WINDOW_CLASSES[] = {
    L"LWJGL",           // LWJGL 2 â€” classic 1.8.9
    L"GLFW30",          // LWJGL 3 / GLFW â€” 1.13+
    L"LWJGL Canary",    // Some modded variants
    nullptr
};

// Process names to fall back to when no window matches
static const wchar_t *MC_PROC_NAMES[] = {
    L"javaw.exe",
    L"java.exe",
    L"minecraft.exe",
    L"minecraftlauncher.exe",
    nullptr
};

struct EnumCtx { DWORD pid; bool found; };

static BOOL CALLBACK enum_windows_cb(HWND hwnd, LPARAM lp) {
    if (!IsWindowVisible(hwnd)) return TRUE;
    WCHAR cls[64] = {};
    GetClassNameW(hwnd, cls, 64);
    for (int i = 0; MC_WINDOW_CLASSES[i]; ++i) {
        size_t n = wcslen(MC_WINDOW_CLASSES[i]);
        if (wcsncmp(cls, MC_WINDOW_CLASSES[i], n) == 0) {
            auto *ctx = reinterpret_cast<EnumCtx*>(lp);
            GetWindowThreadProcessId(hwnd, &ctx->pid);
            ctx->found = true;
            return FALSE;
        }
    }
    return TRUE;
}

static DWORD find_minecraft_pid() {
    // 1. Prefer the LWJGL / GLFW window â€” only the in-game window matches
    EnumCtx ctx = {};
    EnumWindows(enum_windows_cb, reinterpret_cast<LPARAM>(&ctx));
    if (ctx.found) return ctx.pid;

    // 2. Fall back to process name scan
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe = { sizeof(pe) };
    DWORD found = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            for (int i = 0; MC_PROC_NAMES[i]; ++i) {
                if (_wcsicmp(pe.szExeFile, MC_PROC_NAMES[i]) == 0) {
                    found = pe.th32ProcessID; break;
                }
            }
        } while (!found && Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

static DWORD find_pid_by_name(const wchar_t *substr) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe = { sizeof(pe) };
    DWORD found = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, substr) == 0 ||
                wcsstr(pe.szExeFile, substr) != nullptr) {
                found = pe.th32ProcessID; break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

static void list_processes() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) { log_err("Snapshot failed"); return; }
    PROCESSENTRY32W pe = { sizeof(pe) };
    if (g_color) printf(COL_BOLD "  %-8s  %s\n" COL_RESET, "PID", "Name");
    else         printf("  %-8s  %s\n",              "PID", "Name");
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

// â”€â”€ debug privilege â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

static bool acquire_debug_privilege() {
    HANDLE tok;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok))
        return false;
    TOKEN_PRIVILEGES tp = {};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    bool ok = LookupPrivilegeValueW(nullptr, SE_DEBUG_NAME, &tp.Privileges[0].Luid) &&
              AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr) &&
              GetLastError() == ERROR_SUCCESS;
    CloseHandle(tok);
    return ok;
}

// â”€â”€ DLL path resolution â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

#define PATH_MAX_W 32768

static bool resolve_dll_path(const wchar_t *hint, wchar_t *out, DWORD len) {
    if (hint) {
        if (GetFileAttributesW(hint) != INVALID_FILE_ATTRIBUTES) {
            return GetFullPathNameW(hint, len, out, nullptr) != 0;
        }
        return false;
    }

    // Build directory of this injector executable
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    wchar_t *sep = wcsrchr(self, L'\\');
    wchar_t dir[MAX_PATH] = {};
    if (sep) wcsncpy_s(dir, MAX_PATH, self, sep - self);

    static const wchar_t *SUFFIXES[] = {
        L"",
        L"\\..\\build\\cmake",
        L"\\build\\cmake",
        L"\\build",
        L"\\bin",
        nullptr
    };
    for (int i = 0; SUFFIXES[i]; ++i) {
        wchar_t cand[PATH_MAX_W] = {};
        _snwprintf_s(cand, PATH_MAX_W, _TRUNCATE, L"%s%s\\%s", dir, SUFFIXES[i], DEFAULT_DLL);
        if (GetFileAttributesW(cand) != INVALID_FILE_ATTRIBUTES)
            return GetFullPathNameW(cand, len, out, nullptr) != 0;
    }
    return false;
}

// â”€â”€ PE validation â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

static bool validate_dll(const wchar_t *path, bool *out_x64) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    IMAGE_DOS_HEADER dos = {};
    DWORD rd = 0;
    bool ok = ReadFile(f, &dos, sizeof(dos), &rd, nullptr) &&
              dos.e_magic == IMAGE_DOS_SIGNATURE;
    if (ok) {
        SetFilePointer(f, dos.e_lfanew, nullptr, FILE_BEGIN);
        DWORD sig = 0; ReadFile(f, &sig, 4, &rd, nullptr);
        ok = sig == IMAGE_NT_SIGNATURE;
        if (ok) {
            IMAGE_FILE_HEADER fh = {};
            ReadFile(f, &fh, sizeof(fh), &rd, nullptr);
            *out_x64 = (fh.Machine == IMAGE_FILE_MACHINE_AMD64);
        }
    }
    CloseHandle(f);
    return ok;
}

// â”€â”€ injection â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

static bool inject(DWORD pid, const wchar_t *dll_path) {
    log_info("Target PID : %lu", (unsigned long)pid);

    if (acquire_debug_privilege())
        log_info("Debug privilege acquired");

    HANDLE proc = OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION |
        PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_QUERY_INFORMATION,
        FALSE, pid);
    if (!proc) {
        DWORD e = GetLastError();
        if (e == ERROR_ACCESS_DENIED)
            log_err("Access denied (error %lu) â€” try running as Administrator", (unsigned long)e);
        else
            log_err("OpenProcess failed (error %lu)", (unsigned long)e);
        return false;
    }

    // Reject 32-bit targets â€” the DLL is x64 only
    BOOL wow64 = FALSE;
    if (IsWow64Process(proc, &wow64) && wow64) {
        log_err("Target process is 32-bit; %ls is x64-only", DEFAULT_DLL);
        CloseHandle(proc);
        return false;
    }

    // Validate DLL before writing anything into the target
    bool dll_x64 = false;
    if (!validate_dll(dll_path, &dll_x64)) {
        log_warn("DLL failed PE validation â€” not a valid PE file, proceeding anyway");
    } else if (!dll_x64) {
        log_err("DLL is 32-bit but target is 64-bit");
        CloseHandle(proc); return false;
    } else {
        log_ok("DLL validated (x64 PE)");
    }

    // Allocate remote memory for the DLL path string
    SIZE_T path_bytes = (wcslen(dll_path) + 1) * sizeof(wchar_t);
    void *remote = VirtualAllocEx(proc, nullptr, path_bytes,
                                  MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) {
        log_err("VirtualAllocEx failed (error %lu)", (unsigned long)GetLastError());
        CloseHandle(proc); return false;
    }
    if (!WriteProcessMemory(proc, remote, dll_path, path_bytes, nullptr)) {
        log_err("WriteProcessMemory failed (error %lu)", (unsigned long)GetLastError());
        VirtualFreeEx(proc, remote, 0, MEM_RELEASE);
        CloseHandle(proc); return false;
    }
    log_ok("Path written to remote memory");

    // kernel32!LoadLibraryW is at the same VA in every x64 process
    auto load_lib = (LPTHREAD_START_ROUTINE)GetProcAddress(
        GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
    if (!load_lib) {
        log_err("Could not resolve LoadLibraryW");
        VirtualFreeEx(proc, remote, 0, MEM_RELEASE);
        CloseHandle(proc); return false;
    }

    HANDLE thread = CreateRemoteThread(proc, nullptr, 0, load_lib, remote, 0, nullptr);
    if (!thread) {
        log_err("CreateRemoteThread failed (error %lu)", (unsigned long)GetLastError());
        VirtualFreeEx(proc, remote, 0, MEM_RELEASE);
        CloseHandle(proc); return false;
    }
    log_ok("Remote thread started");

    // Poll with spinner until the thread finishes or times out
    log_info("Waiting up to %d s for DLL to initialise...", INJECT_TIMEOUT / 1000);
    DWORD elapsed = 0;
    DWORD result  = WAIT_TIMEOUT;
    while (elapsed < INJECT_TIMEOUT) {
        spin("Loading");
        result = WaitForSingleObject(thread, 100);
        elapsed += 100;
        if (result != WAIT_TIMEOUT) break;
    }
    spin_clear();

    if (result == WAIT_TIMEOUT) {
        log_warn("Timed out â€” DLL may still be initialising in the background");
        TerminateThread(thread, 0);
    }

    DWORD exit_code = 0;
    GetExitCodeThread(thread, &exit_code);
    CloseHandle(thread);
    VirtualFreeEx(proc, remote, 0, MEM_RELEASE);
    CloseHandle(proc);

    if (!exit_code) {
        log_err("LoadLibraryW returned NULL â€” injection failed");
        log_err("Possible causes: missing dependencies, DLL init crash, bad path");
        return false;
    }
    log_ok("Injected! Module handle low-32: 0x%08lx", (unsigned long)exit_code);
    return true;
}

// â”€â”€ usage â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

static void usage(const char *name) {
    if (g_color)
        printf(COL_BOLD COL_CYAN "BetterSlinky Injector v" VERSION COL_RESET "\n\n");
    else
        printf("BetterSlinky Injector v" VERSION "\n\n");
    printf("Usage: %s [options]\n\n", name);
    printf("  -p, --pid   <pid>    Inject into a specific PID\n");
    printf("  -n, --name  <name>   Target first process whose name contains <name>\n");
    printf("  -l, --lib   <path>   DLL to inject (default: %ls)\n", DEFAULT_DLL);
    printf("  --list               List all running processes\n");
    printf("  --no-anim            Disable spinner\n");
    printf("  --no-color           Disable colour output\n");
    printf("  -h, --help           Show this help\n\n");
    printf("With no target flag the injector auto-detects Minecraft.\n");
}

// â”€â”€ entry point â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

int wmain(int argc, wchar_t **argv) {
    enable_vt_colors();

    DWORD          target_pid = 0;
    const wchar_t *proc_name  = nullptr;
    const wchar_t *dll_hint   = nullptr;
    bool           do_list    = false;

    for (int i = 1; i < argc; ++i) {
        const wchar_t *a = argv[i];
        if      (wcscmp(a, L"--no-anim")  == 0) g_anim  = false;
        else if (wcscmp(a, L"--no-color") == 0) g_color = false;
        else if (wcscmp(a, L"--list")     == 0) do_list = true;
        else if (wcscmp(a, L"-h")  == 0 || wcscmp(a, L"--help") == 0)
            { usage("betterslinky-inject.exe"); return 0; }
        else if ((wcscmp(a, L"-p") == 0 || wcscmp(a, L"--pid")  == 0) && i + 1 < argc)
            target_pid = (DWORD)_wtoi(argv[++i]);
        else if ((wcscmp(a, L"-n") == 0 || wcscmp(a, L"--name") == 0) && i + 1 < argc)
            proc_name = argv[++i];
        else if ((wcscmp(a, L"-l") == 0 || wcscmp(a, L"--lib")  == 0) && i + 1 < argc)
            dll_hint = argv[++i];
        else { log_err("Unknown option: %ls", a); usage("betterslinky-inject.exe"); return 1; }
    }

    if (do_list) { list_processes(); return 0; }

    if (g_color) printf(COL_BOLD COL_CYAN "\nBetterSlinky Injector v" VERSION COL_RESET "\n\n");
    else         printf("\nBetterSlinky Injector v" VERSION "\n\n");

    // Resolve DLL path
    wchar_t dll_path[PATH_MAX_W] = {};
    if (!resolve_dll_path(dll_hint, dll_path, PATH_MAX_W)) {
        if (dll_hint) log_err("DLL not found: %ls", dll_hint);
        else          log_err("Cannot locate %ls â€” use -l <path> to specify it", DEFAULT_DLL);
        return 1;
    }
    log_info("DLL : %ls", dll_path);

    // Determine target PID
    if (!target_pid) {
        if (proc_name) {
            spin("Searching"); Sleep(200); spin_clear();
            target_pid = find_pid_by_name(proc_name);
            if (!target_pid) { log_err("No process matching '%ls'", proc_name); return 1; }
        } else {
            spin("Auto-detecting Minecraft"); Sleep(300); spin_clear();
            target_pid = find_minecraft_pid();
            if (!target_pid) {
                log_err("Minecraft not found â€” make sure a world is loaded");
                log_info("Or use --list to see all processes and -p <pid> to target one");
                return 1;
            }
            log_ok("Minecraft found (PID %lu)", (unsigned long)target_pid);
        }
    }

    return inject(target_pid, dll_path) ? 0 : 1;
}


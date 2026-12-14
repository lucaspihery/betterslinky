// pattern.h — Byte-pattern scanner
// Source: TheCruZ/Simple-Manual-Map-Injector (MIT License)
// https://github.com/TheCruZ/Simple-Manual-Map-Injector
// Minimal changes: attribution comment added.
#pragma once

#include <windows.h>
#include <vector>
#include <string>

#define CHECK_VALID_MEMORY

struct Pattern {
    struct sTok {
        enum Kind : unsigned char { Byte = 0, Range = 1 };
        Kind          kind;
        bool          wildcard;
        unsigned char data;
        unsigned int  minSkip;
        unsigned int  maxSkip;
        sTok() : kind(Byte), wildcard(true), data(0), minSkip(0), maxSkip(0) {}
        static sTok MakeByte(unsigned char b)              { sTok t; t.kind = Byte;  t.wildcard = false; t.data = b;             return t; }
        static sTok MakeWildcard()                         { sTok t; t.kind = Byte;  t.wildcard = true;  t.data = 0;             return t; }
        static sTok MakeRange(unsigned int lo, unsigned int hi) { sTok t; t.kind = Range; t.minSkip = lo; t.maxSkip = hi;        return t; }
    };

#ifdef CHECK_VALID_MEMORY
    struct ValidationResult { bool valid; DWORD64 endOfThisSection; };
    static ValidationResult isMemoryValid(void* ptr, size_t size) {
        MEMORY_BASIC_INFORMATION meminfo = {};
        auto ret = VirtualQueryEx(GetCurrentProcess(), ptr, &meminfo, sizeof(meminfo));
        auto regionEnd     = (DWORD64)meminfo.BaseAddress + meminfo.RegionSize;
        auto checkRangeEnd = (DWORD64)ptr + size;
        if (ret <= 0) return { false, regionEnd };
        if ((meminfo.State & MEM_COMMIT)      == 0) return { false, regionEnd };
        if ((meminfo.AllocationProtect & PAGE_GUARD) != 0) return { false, regionEnd };
        if ((meminfo.Protect & PAGE_GUARD)    != 0) return { false, regionEnd };
        if (!(meminfo.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                 PAGE_READONLY | PAGE_READWRITE |
                                 PAGE_EXECUTE_WRITECOPY | PAGE_WRITECOPY)))
            return { false, regionEnd };
        if (regionEnd < checkRangeEnd)
            return isMemoryValid((void*)regionEnd, checkRangeEnd - regionEnd);
        return { true, regionEnd };
    }
#endif

    static PVOID ResolveRelativeAddress(PVOID Instruction, ULONG OffsetOffset, ULONG InstructionSize) {
        ULONG_PTR Instr   = (ULONG_PTR)Instruction;
        LONG      RipOffset = *(PLONG)(Instr + OffsetOffset);
        return (PVOID)(Instr + InstructionSize + RipOffset);
    }

private:
    static unsigned char hexCharToU8(char c) {
        if (c >= '0' && c <= '9') return (unsigned char)(c - '0');
        if (c >= 'A' && c <= 'F') return (unsigned char)(c - 'A' + 10);
        if (c >= 'a' && c <= 'f') return (unsigned char)(c - 'a' + 10);
        return 0;
    }
    static unsigned char hexByteToU8(const char* s) { return (unsigned char)((hexCharToU8(s[0]) << 4) | hexCharToU8(s[1])); }
    static bool isHex(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'); }

    static bool parseDecimal(const char* s, size_t& i, size_t len, unsigned int& out) {
        if (i >= len || s[i] < '0' || s[i] > '9') return false;
        unsigned int v = 0;
        while (i < len && s[i] >= '0' && s[i] <= '9') v = v * 10 + (unsigned int)(s[i++] - '0');
        out = v; return true;
    }

    static size_t compile(const char* pattern, sTok* out, size_t max) {
        size_t plen = strlen(pattern), n = 0, i = 0;
        while (i < plen) {
            char c = pattern[i];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { ++i; continue; }
            if (n >= max) return 0;
            if (c == '?') {
                out[n++] = sTok::MakeWildcard();
                i += (i + 1 < plen && pattern[i + 1] == '?') ? 2 : 1;
                continue;
            }
            if (c == '[') {
                size_t j = i + 1; unsigned int lo = 0, hi = 0;
                if (!parseDecimal(pattern, j, plen, lo)) return 0;
                if (j >= plen || pattern[j++] != '-')    return 0;
                if (!parseDecimal(pattern, j, plen, hi)) return 0;
                if (j >= plen || pattern[j]   != ']')    return 0;
                if (lo > hi) return 0;
                out[n++] = sTok::MakeRange(lo, hi); i = j + 1; continue;
            }
            if (i + 1 < plen && isHex(c) && isHex(pattern[i + 1])) { out[n++] = sTok::MakeByte(hexByteToU8(&pattern[i])); i += 2; continue; }
            return 0;
        }
        return n;
    }

    static void patternSize(const sTok* t, size_t n, size_t& mn, size_t& mx) {
        mn = mx = 0;
        for (size_t k = 0; k < n; ++k) {
            if (t[k].kind == sTok::Range) { mn += t[k].minSkip; mx += t[k].maxSkip; }
            else                          { mn += 1;            mx += 1;            }
        }
    }

    static bool matchAt(const unsigned char* data, size_t len, const sTok* toks, size_t cnt) {
        return matchFrom(data, len, 0, toks, cnt, 0);
    }
    static bool matchFrom(const unsigned char* data, size_t len, size_t pos, const sTok* toks, size_t cnt, size_t t) {
        while (t < cnt) {
            const sTok& tk = toks[t];
            if (tk.kind == sTok::Range) {
                for (unsigned int skip = tk.minSkip; skip <= tk.maxSkip; ++skip) {
                    if (pos + skip > len) break;
                    if (matchFrom(data, len, pos + skip, toks, cnt, t + 1)) return true;
                }
                return false;
            }
            if (pos >= len) return false;
            if (!tk.wildcard && data[pos] != tk.data) return false;
            ++pos; ++t;
        }
        return true;
    }

public:
    static DWORD64 Scan(DWORD64 dwStart, size_t dwLength, const char* pattern, size_t skipCount = 0) {
        std::vector<sTok> bufv(512);
        size_t tokCount = compile(pattern, bufv.data(), bufv.size());
        if (!tokCount) return 0;
        size_t minLen = 0, maxLen = 0;
        patternSize(bufv.data(), tokCount, minLen, maxLen);
        if (!minLen || minLen > dwLength) return 0;
#ifdef CHECK_VALID_MEMORY
        auto vCheck = isMemoryValid((void*)dwStart, minLen);
#endif
        for (DWORD64 i = 0; i <= dwLength - minLen; ++i) {
            auto* p = (UINT8*)(dwStart + i);
#ifdef CHECK_VALID_MEMORY
            if ((DWORD64)p + minLen > vCheck.endOfThisSection || !vCheck.valid) {
                vCheck = isMemoryValid(p, minLen);
                if (!vCheck.valid) { i += vCheck.endOfThisSection - (DWORD64)p; --i; continue; }
            }
#endif
            if (matchAt(p, dwLength - (size_t)i, bufv.data(), tokCount)) {
                if (!skipCount--) return (DWORD64)p;
            }
        }
        return 0;
    }

    static DWORD64 ScanBackward(DWORD64 dwStart, size_t dwLength, const char* pattern, size_t skipCount = 0) {
        std::vector<sTok> bufv(512);
        size_t tokCount = compile(pattern, bufv.data(), bufv.size());
        if (!tokCount) return 0;
        size_t minLen = 0, maxLen = 0;
        patternSize(bufv.data(), tokCount, minLen, maxLen);
        if (!minLen || minLen > dwLength) return 0;
#ifdef CHECK_VALID_MEMORY
        auto vCheck = isMemoryValid((void*)dwStart, dwLength);
        if (!vCheck.valid) return 0;
#endif
        for (DWORD64 i = dwLength - minLen; ; --i) {
            auto* p = (UINT8*)(dwStart + i);
            if (matchAt(p, dwLength - (size_t)i, bufv.data(), tokCount)) {
                if (!skipCount--) return (DWORD64)p;
            }
            if (!i) break;
        }
        return 0;
    }

    static PIMAGE_SECTION_HEADER GetSectionByName(const void* module, const char* name) {
        auto* dos = (PIMAGE_DOS_HEADER)module;
        auto* nt  = (PIMAGE_NT_HEADERS)((DWORD64)dos + dos->e_lfanew);
        auto* sec = IMAGE_FIRST_SECTION(nt);
        size_t nl  = strlen(name);
        for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
            if ((nl == 8 && memcmp(sec->Name, name, nl) == 0) ||
                strcmp((char*)sec->Name, name) == 0) return sec;
        }
        return nullptr;
    }

    static DWORD64 ScanPatternInSection(const void* module, const char* sectionName, const char* pattern, size_t skipCount = 0) {
        auto* sec = GetSectionByName(module, sectionName);
        if (!sec) return 0;
        return Scan((DWORD64)module + sec->VirtualAddress, sec->Misc.VirtualSize, pattern, skipCount);
    }

    static DWORD64 ScanBackwardInSection(const void* module, const char* sectionName, const char* pattern, size_t skipCount = 0) {
        auto* sec = GetSectionByName(module, sectionName);
        if (!sec) return 0;
        return ScanBackward((DWORD64)module + sec->VirtualAddress, sec->Misc.VirtualSize, pattern, skipCount);
    }

    static DWORD64 ScanPatternInExecutableSection(const void* module, const char* pattern, size_t skipCount = 0) {
        auto* dos = (PIMAGE_DOS_HEADER)module;
        auto* nt  = (PIMAGE_NT_HEADERS)((DWORD64)dos + dos->e_lfanew);
        auto* sec = IMAGE_FIRST_SECTION(nt);
        for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
            if ((sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) &&
               !(sec->Characteristics & IMAGE_SCN_MEM_DISCARDABLE)) {
                auto r = Scan((DWORD64)module + sec->VirtualAddress, sec->Misc.VirtualSize, pattern, skipCount);
                if (r) return r;
            }
        }
        return 0;
    }
};

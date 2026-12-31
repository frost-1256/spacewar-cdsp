// SPDX-License-Identifier: MIT
// Path sandbox for CDSP reverse-RPC file requests (apps_std) rooted at C:\ProgramData\spacewar-cdsp\.
//
// Serves read-only DSP shells and .so skels from:
//   - /vendor/dsp/cdsp/*  -> relative to C:\ProgramData\spacewar-cdsp
//   - /dsp/cdsp/*         -> relative to C:\ProgramData\spacewar-cdsp
//   - bare library names via fopen_with_env (e.g. "libfoo_skel.so", "fastrpc_shell_unsigned_3")
//   - /sys/devices/soc0/* -> virtual SM7325 SoC identity files
//
// Rejects path traversal (".." escaping a tree), Windows-special characters, drive prefixes,
// backslashes, control characters, trailing dots, and Windows reserved device names.
// Pure integer C++17, zero WDK dependencies.
#pragma once
#include <stdint.h>
#include <string.h>

namespace epi::cdsp::sandbox {

constexpr uint32_t kMaxPath = 200u;
constexpr uint32_t kMaxComponents = 9u;
constexpr uint32_t kMaxComponent = 64u;

// Linux errno values passed back to the DSP
constexpr int kOk = 0;
constexpr int kENOENT = 2;
constexpr int kEIO = 5;
constexpr int kEBADF = 9;
constexpr int kEACCES = 13;
constexpr int kEEXIST = 17;
constexpr int kENOTDIR = 20;
constexpr int kEISDIR = 21;
constexpr int kEINVAL = 22;
constexpr int kEMFILE = 24;
constexpr int kEFBIG = 27;
constexpr int kENOSPC = 28;
constexpr int kEROFS = 30;
constexpr int kENAMETOOLONG = 36;

enum class Kind : uint32_t {
    Ancestor,  // directory above an allowed tree: exists for stat, cannot be opened/listed
    Virtual,   // synthetic SM7325 metadata text
    ReadOnly,  // C:\ProgramData\spacewar-cdsp\ (relative path, '\\' separator, empty == root)
};

struct Target {
    Kind kind = Kind::Ancestor;
    char relative[kMaxPath + 1] = {};
    const char* text = nullptr;
};

struct VirtualFile {
    const char* name;
    const char* text;
};

constexpr VirtualFile kSoc0[] = {
    {"hw_platform", "QRD\n"},
    {"platform_subtype", "QRD\n"},
    {"platform_subtype_id", "0\n"},
    {"platform_version", "65536\n"},
    {"soc_id", "475\n"},
    {"revision", "1.0\n"},
};

namespace detail {

struct Parts {
    const char* text[kMaxComponents] = {};
    uint32_t length[kMaxComponents] = {};
    uint32_t count = 0;
};

inline bool Is(const Parts& p, uint32_t i, const char* name) {
    return i < p.count && strlen(name) == p.length[i] && memcmp(p.text[i], name, p.length[i]) == 0;
}

inline char ToUpperAscii(char c) { return (c >= 'a' && c <= 'z') ? static_cast<char>(c - ('a' - 'A')) : c; }

inline bool IsWindowsReservedName(const char* s, uint32_t len) {
    // Strip extension after first '.' (Windows treats "NUL.txt" as reserved too).
    uint32_t baseLen = 0;
    while (baseLen < len && s[baseLen] != '.') ++baseLen;
    if (baseLen < 3 || baseLen > 4) return false;
    char up[5] = {};
    for (uint32_t i = 0; i < baseLen; ++i) up[i] = ToUpperAscii(s[i]);
    if (baseLen == 3) {
        return !memcmp(up, "CON", 3) || !memcmp(up, "PRN", 3) || !memcmp(up, "AUX", 3) || !memcmp(up, "NUL", 3);
    }
    if ((!memcmp(up, "COM", 3) || !memcmp(up, "LPT", 3)) && up[3] >= '1' && up[3] <= '9') return true;
    return false;
}

inline bool ValidComponent(const char* s, uint32_t len) {
    if (!len || len > kMaxComponent) return false;
    if (s[0] == '.' || s[len - 1] == '.') return false;
    for (uint32_t i = 0; i < len; ++i) {
        const char c = s[i];
        const bool good = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!good) return false;
    }
    if (IsWindowsReservedName(s, len)) return false;
    return true;
}

struct Tree {
    const char* parts[4];
    uint32_t count;
    Kind kind;
};

constexpr Tree kTrees[] = {
    {{"vendor", "dsp", "cdsp", nullptr}, 3, Kind::ReadOnly},
    {{"dsp", "cdsp", nullptr, nullptr}, 2, Kind::ReadOnly},
    {{"sys", "devices", "soc0", nullptr}, 3, Kind::Virtual},
};

inline bool BelowTree(const Parts& p) {
    for (const Tree& tree : kTrees) {
        uint32_t same = 0;
        while (same < tree.count && Is(p, same, tree.parts[same])) ++same;
        if (same == tree.count) return p.count > tree.count;
    }
    return false;
}

inline int Split(const char* path, uint32_t length, Parts& p) {
    if (length > kMaxPath) return kENAMETOOLONG;
    if (!length || path[0] != '/') return kENOENT;
    for (uint32_t i = 0; i < length;) {
        if (path[i] == '/') {
            ++i;
            continue;
        }
        const uint32_t start = i;
        for (; i < length && path[i] != '/'; ++i) {
            const char c = path[i];
            const bool good = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
            if (!good) return kEACCES;
        }
        const uint32_t size = i - start;
        if (size == 1 && path[start] == '.') continue;
        if (size == 2 && path[start] == '.' && path[start + 1] == '.') {
            if (!BelowTree(p)) return kEACCES;
            --p.count;
            continue;
        }
        if (path[start] == '.' || path[i - 1] == '.') return kEACCES;
        if (size > kMaxComponent || p.count == kMaxComponents) return kENAMETOOLONG;
        if (IsWindowsReservedName(path + start, size)) return kEACCES;
        p.text[p.count] = path + start;
        p.length[p.count++] = size;
    }
    return kOk;
}

inline void Append(char* to, const char* text, size_t length) {
    size_t at = strlen(to);
    if (at) to[at++] = '\\';
    memcpy(to + at, text, length);
    to[at + length] = 0;
}

}  // namespace detail

// Resolves an absolute POSIX path from the CDSP. Returns kOk or a Linux errno.
inline int Resolve(const char* path, uint32_t length, Target& t) {
    using namespace detail;
    t = Target{};
    if (!path) return kEINVAL;
    Parts p;
    if (const int error = Split(path, length, p)) return error;
    for (const Tree& tree : kTrees) {
        uint32_t same = 0;
        while (same < tree.count && Is(p, same, tree.parts[same])) ++same;
        if (same < tree.count) {
            if (same == p.count) return kOk;  // Ancestor (including "/")
            continue;
        }
        const uint32_t rest = p.count - tree.count;
        t.kind = tree.kind;
        if (tree.kind == Kind::Virtual) {
            if (!rest) return kOk;
            if (rest == 1) {
                for (const VirtualFile& f : kSoc0) {
                    if (Is(p, tree.count, f.name)) {
                        t.text = f.text;
                        return kOk;
                    }
                }
            }
            return kENOENT;
        }
        // ReadOnly tree: /vendor/dsp/cdsp[/...] or /dsp/cdsp[/...] -> relative to C:\ProgramData\spacewar-cdsp
        for (uint32_t i = tree.count; i < p.count; ++i) Append(t.relative, p.text[i], p.length[i]);
        return kOk;
    }
    return kENOENT;
}

// Resolves either an absolute allowed path OR a bare library filename from fopen_with_env (e.g. "libfoo_skel.so").
// Never permits slashes or traversal in relative names.
inline int ResolveLibrary(const char* path, uint32_t length, Target& t) {
    using namespace detail;
    t = Target{};
    if (!path || !length) return kENOENT;
    if (path[0] == '/') return Resolve(path, length, t);
    if (length > kMaxComponent) return kENAMETOOLONG;
    // Reject any slash, backslash, traversal, or invalid character in bare library names.
    for (uint32_t i = 0; i < length; ++i) {
        if (path[i] == '/' || path[i] == '\\') return kEACCES;
    }
    if (!ValidComponent(path, length)) return kEACCES;
    t.kind = Kind::ReadOnly;
    memcpy(t.relative, path, length);
    t.relative[length] = 0;
    return kOk;
}

}  // namespace epi::cdsp::sandbox

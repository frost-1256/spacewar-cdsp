// SPDX-License-Identifier: MIT
// Reverse-RPC interface server for Hexagon CDSP (cdsp_default_listener):
//   - apps_remotectl (handle 0): opens "apps_std" (handle 1) and "apps_mem" (handle 2)
//   - apps_std       (handle 1): read-only access to C:\ProgramData\spacewar-cdsp\ via sandbox.hxx
//   - apps_mem       (handle 2): dynamic DSP heap map/unmap via AppsMemServer
//
// Pure integer C++17, zero WDK dependencies, 100% host-testable.
#pragma once
#include "apps_mem.hxx"
#include "frpc_wire.hxx"
#include "sandbox.hxx"

namespace epi::frpc {

struct FileInfo {
    bool directory = false;
    uint64_t size = 0;
    int64_t modified = 0;  // Unix seconds
};

enum class OpenMode { Read };

// Paths are relative to C:\ProgramData\spacewar-cdsp\ (empty string = root directory itself).
class FileStore {
public:
    virtual int Open(const char* path, OpenMode mode, void** file) = 0;
    virtual int Read(void* file, uint64_t offset, void* data, uint32_t size, uint32_t* done) = 0;
    virtual int Size(void* file, uint64_t* size) = 0;
    virtual void Close(void* file) = 0;
    virtual int Stat(const char* path, FileInfo* info) = 0;
    virtual int OpenDirectory(const char* path, void** directory) = 0;
    virtual int NextName(void* directory, char* name) = 0;  // 255 bytes max; empty ends list

protected:
    ~FileStore() = default;
};

struct Operation {
    const char* name;
    const char* path;
    uint32_t pathLength;
    int32_t result;
    uint32_t value;
};

class Journal {
public:
    virtual void Record(const Operation& op) = 0;

protected:
    ~Journal() = default;
};

constexpr uint32_t kIfRemotectl = 0u;
constexpr uint32_t kIfAppsStd = 1u;
constexpr uint32_t kMaxOpenFiles = 32u;

class AppsServer {
public:
    void Init(FileStore* store, AppsMemServer* mem, Journal* journal) {
        m_store = store;
        m_mem = mem;
        m_journal = journal;
    }

    void Reset() {
        for (Open& o : m_open) Release(o);
        m_filesOpened = 0;
    }

    uint32_t FilesOpened() const { return m_filesOpened; }

    int32_t Invoke(uint32_t handle, uint32_t scalars, const TunnelCall& call, const OutArg* out) {
        Args a{call, out, 0};
        uint32_t method = ScalarsMethod(scalars);
        if (method == 31u) {
            if (!call.inCount || call.in[0].size < 4u) return Unknown("method", method, kAeeBadParm);
            memcpy(&method, call.in[0].data, 4);
            if (method < 31u) return Unknown("method", method, kAeeBadParm);
            a.base = 4u;
        }
        if (handle == kIfRemotectl) return Remotectl(method, a);
        if (handle == kIfAppsStd) return AppsStd(method, a);
        if (handle == kIfAppsMem) {
            const int32_t rc = m_mem ? m_mem->Invoke(method, call, out, a.base) : static_cast<int32_t>(kAeeUnsupported);
            Log("apps_mem", "heap", 4, rc, method);
            return rc;
        }
        return Unknown("handle", handle, kAeeUnsupported);
    }

private:
    struct Args {
        const TunnelCall& call;
        const OutArg* out;
        uint32_t base;

        bool Shape(uint32_t in, uint32_t inPrim, uint32_t outs, uint32_t outPrim) const {
            return call.inCount == in && call.outCount == outs && (!inPrim || call.in[0].size >= base + inPrim) &&
                   (!outPrim || out[0].size >= outPrim);
        }
        uint32_t In32(uint32_t offset) const {
            uint32_t v = 0;
            memcpy(&v, static_cast<const uint8_t*>(call.in[0].data) + base + offset, 4);
            return v;
        }
        uint64_t In64(uint32_t offset) const {
            uint64_t v = 0;
            memcpy(&v, static_cast<const uint8_t*>(call.in[0].data) + base + offset, 8);
            return v;
        }
        template <class T>
        void Put(uint32_t offset, T v) const {
            memcpy(static_cast<uint8_t*>(out[0].data) + offset, &v, sizeof(v));
        }
        bool Text(uint32_t lengthOffset, uint32_t index, const char*& text, uint32_t& length) const {
            const uint32_t size = In32(lengthOffset);
            text = static_cast<const char*>(call.in[index].data);
            if (!size || size > call.in[index].size || text[size - 1]) return false;
            length = size - 1u;
            return !memchr(text, 0, length);
        }
    };

    enum class Slot { Free, File, VirtualFile, Directory, VirtualDirectory };
    struct Open {
        Slot kind = Slot::Free;
        uint32_t id = 0;
        void* object = nullptr;
        const char* text = nullptr;
        uint64_t position = 0;
        bool atEnd = false;
    };

    int32_t Log(const char* name, const char* path, uint32_t length, int32_t result, uint32_t value = 0) {
        if (m_journal) m_journal->Record({name, path, length, result, value});
        return result;
    }
    int32_t Unknown(const char* what, uint32_t number, uint32_t result) {
        return Log(what, "unsupported", 11, static_cast<int32_t>(result), number);
    }

    int32_t Remotectl(uint32_t method, const Args& a) {
        if (method == 0u) {
            const char* name = nullptr;
            uint32_t length = 0;
            if (!a.Shape(2, 8, 2, 8) || !a.Text(0, 1, name, length)) return static_cast<int32_t>(kAeeBadParm);
            uint32_t h = 0;
            if (length == 8 && !memcmp(name, "apps_std", 8)) {
                h = kIfAppsStd;
            } else if (m_mem && length == 8 && !memcmp(name, "apps_mem", 8)) {
                h = kIfAppsMem;
            }
            a.Put<uint32_t>(0, h);
            a.Put<int32_t>(4, h ? 0 : -5);
            Log("interface", name, length, h ? 0 : -5, h);
            return 0;
        }
        if (method == 1u) return a.Shape(1, 8, 2, 4) ? 0 : static_cast<int32_t>(kAeeBadParm);
        return Unknown("remotectl", method, kAeeUnsupported);
    }

    int32_t AppsStd(uint32_t method, const Args& a) {
        namespace sb = epi::cdsp::sandbox;
        constexpr int32_t bad = static_cast<int32_t>(kAeeBadParm);
        const char *path = nullptr, *other = nullptr;
        uint32_t length = 0, otherLength = 0;
        switch (method) {
        case 0u:  // fopen(name, mode, out file)
            if (!a.Shape(3, 8, 1, 4) || !a.Text(0, 1, path, length) || !a.Text(4, 2, other, otherLength)) return bad;
            return OpenFile(path, length, other, false, a);
        case 19u: {  // fopen_with_env(variable, delimiter, name, mode, out file)
            const char* unused = nullptr;
            uint32_t unusedLength = 0;
            if (!a.Shape(5, 16, 1, 4) || !a.Text(0, 1, unused, unusedLength) || !a.Text(4, 2, unused, unusedLength) ||
                !a.Text(8, 3, path, length) || !a.Text(12, 4, other, otherLength)) {
                return bad;
            }
            return OpenFile(path, length, other, true, a);
        }
        case 2u:   // fflush
        case 23u:  // fsync
            if (!a.Shape(1, 4, 0, 0)) return bad;
            return Find(a.In32(0), false) ? 0 : sb::kEBADF;
        case 3u:  // fclose
            if (!a.Shape(1, 4, 0, 0)) return bad;
            return CloseHandle(a.In32(0), false);
        case 4u: return Read(a);
        case 5u:  // fwrite (read-only sandbox)
            if (!a.Shape(2, 8, 1, 8)) return bad;
            return sb::kEROFS;
        case 8u: {  // ftell
            if (!a.Shape(1, 4, 1, 4)) return bad;
            Open* o = Find(a.In32(0), false);
            if (!o) return sb::kEBADF;
            a.Put<uint32_t>(0, static_cast<uint32_t>(o->position));
            return 0;
        }
        case 9u: return Seek(a);
        case 10u: {  // flen
            if (!a.Shape(1, 4, 1, 8)) return bad;
            Open* o = Find(a.In32(0), false);
            uint64_t size = 0;
            const int error = o ? SizeOf(*o, size) : sb::kEBADF;
            if (!error) a.Put<uint64_t>(0, size);
            return error;
        }
        case 11u:  // rewind
        case 14u:  // clearerr
            if (!a.Shape(1, 4, 0, 0)) return bad;
            if (Open* o = Find(a.In32(0), false)) {
                if (method == 11u) o->position = 0;
                o->atEnd = false;
                return 0;
            }
            return sb::kEBADF;
        case 12u:  // feof
        case 13u:  // ferror
            if (!a.Shape(1, 4, 1, 4)) return bad;
            if (Open* o = Find(a.In32(0), false)) {
                a.Put<uint32_t>(0, method == 12u && o->atEnd ? 1u : 0u);
                return 0;
            }
            return sb::kEBADF;
        case 15u:  // print_string
            if (!a.Shape(2, 4, 0, 0) || !a.Text(0, 1, path, length)) return bad;
            return Log("print", path, length, 0);
        case 16u:  // getenv
            if (!a.Shape(2, 8, 2, 4) || !a.Text(0, 1, path, length)) return bad;
            return GetEnv(path, length, a);
        case 22u: {  // fileExists
            if (!a.Shape(2, 4, 1, 1) || !a.Text(0, 1, path, length)) return bad;
            FileInfo info;
            const int error = StatPath(path, length, info);
            a.Put<uint8_t>(0, error ? 0u : 1u);
            Log("exists", path, length, error);
            return 0;
        }
        case 24u:  // fremove
        case 29u:  // mkdir
        case 30u:  // rmdir
        case 32u:  // ftrunc
        case 33u:  // frename
            return sb::kEROFS;
        case 26u: return OpenDirectory(a);
        case 27u:  // closedir
            if (!a.Shape(1, 8, 0, 0)) return bad;
            return a.In64(0) > 0xFFFFFFFFull ? sb::kEBADF : CloseHandle(static_cast<uint32_t>(a.In64(0)), true);
        case 28u: return ReadDirectory(a);
        case 31u: return Stat(a);
        default: return Unknown("apps_std", method, kAeeUnsupported);
        }
    }

    int32_t GetEnv(const char* name, uint32_t length, const Args& a) {
        namespace sb = epi::cdsp::sandbox;
        // Provide ADSP_LIBRARY_PATH / DSP_LIBRARY_PATH pointing to the sandboxed /vendor/dsp/cdsp path.
        if ((length == 17 && !memcmp(name, "ADSP_LIBRARY_PATH", 17)) || (length == 16 && !memcmp(name, "DSP_LIBRARY_PATH", 16))) {
            static constexpr char kPath[] = "/vendor/dsp/cdsp;/dsp/cdsp";
            constexpr uint32_t kLen = sizeof(kPath);  // includes NUL
            a.Put<uint32_t>(0, kLen);
            if (a.out[1].size >= kLen) {
                memcpy(a.out[1].data, kPath, kLen);
                return Log("getenv", name, length, 0, kLen);
            }
            return Log("getenv", name, length, static_cast<int32_t>(kAeeNoMemory), kLen);
        }
        return Log("getenv", name, length, sb::kENOENT);
    }

    int32_t OpenFile(const char* path, uint32_t length, const char* mode, bool allowBareLib, const Args& a) {
        namespace sb = epi::cdsp::sandbox;
        sb::Target t;
        const int error = [&]() -> int {
            if (!m_store) return sb::kEIO;
            const int e = allowBareLib ? sb::ResolveLibrary(path, length, t) : sb::Resolve(path, length, t);
            if (e) return e;
            const bool plus = strchr(mode, '+') != nullptr;
            const bool write = mode[0] == 'w' || mode[0] == 'a' || plus;
            if (mode[0] != 'r' && mode[0] != 'w' && mode[0] != 'a') return sb::kEINVAL;
            if (write) return sb::kEROFS;
            if (t.kind == sb::Kind::Ancestor || (t.kind == sb::Kind::Virtual && !t.text)) return sb::kEISDIR;
            if (t.kind == sb::Kind::ReadOnly && t.relative[0] == '\0') return sb::kEISDIR;
            Open* o = Allocate();
            if (!o) return sb::kEMFILE;
            if (t.kind == sb::Kind::Virtual) {
                o->text = t.text;
                o->kind = Slot::VirtualFile;
            } else {
                const int oe = m_store->Open(t.relative, OpenMode::Read, &o->object);
                if (oe) return oe;
                o->kind = Slot::File;
            }
            ++m_filesOpened;
            a.Put<uint32_t>(0, o->id);
            return 0;
        }();
        return Log("open", path, length, error);
    }

    int32_t Read(const Args& a) {
        namespace sb = epi::cdsp::sandbox;
        if (!a.Shape(1, 8, 2, 8) || a.out[1].size < a.In32(4)) return static_cast<int32_t>(kAeeBadParm);
        Open* o = Find(a.In32(0), false);
        if (!o) return sb::kEBADF;
        const uint32_t wanted = a.In32(4);
        uint32_t done = 0;
        int error = 0;
        if (o->kind == Slot::VirtualFile) {
            const uint64_t size = strlen(o->text);
            const uint64_t left = o->position < size ? size - o->position : 0;
            done = static_cast<uint32_t>(left < wanted ? left : wanted);
            if (done) memcpy(a.out[1].data, o->text + o->position, done);
        } else if (wanted) {
            error = m_store->Read(o->object, o->position, a.out[1].data, wanted, &done);
        }
        if (error) return error;
        o->position += done;
        o->atEnd = done < wanted;
        a.Put<uint32_t>(0, done);
        a.Put<uint32_t>(4, o->atEnd ? 1u : 0u);
        return 0;
    }

    int32_t Seek(const Args& a) {
        namespace sb = epi::cdsp::sandbox;
        if (!a.Shape(1, 12, 0, 0)) return static_cast<int32_t>(kAeeBadParm);
        Open* o = Find(a.In32(0), false);
        if (!o) return sb::kEBADF;
        const int64_t offset = static_cast<int32_t>(a.In32(4));
        int64_t from = 0;
        if (a.In32(8) == 1u) {
            from = static_cast<int64_t>(o->position);
        } else if (a.In32(8) == 2u) {
            uint64_t size = 0;
            if (const int error = SizeOf(*o, size)) return error;
            from = static_cast<int64_t>(size);
        } else if (a.In32(8) != 0u) {
            return sb::kEINVAL;
        }
        if (from + offset < 0 || from + offset > 0x7FFFFFFF) return sb::kEINVAL;
        o->position = static_cast<uint64_t>(from + offset);
        o->atEnd = false;
        return 0;
    }

    int32_t OpenDirectory(const Args& a) {
        namespace sb = epi::cdsp::sandbox;
        const char* path = nullptr;
        uint32_t length = 0;
        if (!a.Shape(2, 4, 1, 8) || !a.Text(0, 1, path, length)) return static_cast<int32_t>(kAeeBadParm);
        sb::Target t;
        const int error = [&]() -> int {
            if (!m_store) return sb::kEIO;
            if (const int e = sb::Resolve(path, length, t)) return e;
            if (t.kind == sb::Kind::Ancestor) return sb::kEACCES;
            if (t.text) return sb::kENOTDIR;
            Open* o = Allocate();
            if (!o) return sb::kEMFILE;
            if (t.kind != sb::Kind::Virtual) {
                if (const int e = m_store->OpenDirectory(t.relative, &o->object)) return e;
            }
            o->kind = t.kind == sb::Kind::Virtual ? Slot::VirtualDirectory : Slot::Directory;
            a.Put<uint64_t>(0, o->id);
            return 0;
        }();
        return Log("opendir", path, length, error);
    }

    int32_t ReadDirectory(const Args& a) {
        namespace sb = epi::cdsp::sandbox;
        if (!a.Shape(1, 8, 1, 264)) return static_cast<int32_t>(kAeeBadParm);
        Open* o = a.In64(0) > 0xFFFFFFFFull ? nullptr : Find(static_cast<uint32_t>(a.In64(0)), true);
        if (!o) return sb::kEBADF;
        char* name = static_cast<char*>(a.out[0].data) + 4;
        if (o->kind == Slot::VirtualDirectory) {
            constexpr uint32_t count = sizeof(sb::kSoc0) / sizeof(sb::kSoc0[0]);
            if (o->position < count) memcpy(name, sb::kSoc0[o->position].name, strlen(sb::kSoc0[o->position].name));
            ++o->position;
        } else if (const int error = m_store->NextName(o->object, name)) {
            return error;
        }
        a.Put<uint32_t>(260, name[0] ? 0u : 1u);
        return 0;
    }

    int StatPath(const char* path, uint32_t length, FileInfo& info) {
        namespace sb = epi::cdsp::sandbox;
        sb::Target t;
        if (const int error = sb::Resolve(path, length, t)) return error;
        info = FileInfo{};
        if (t.kind == sb::Kind::ReadOnly) return m_store ? m_store->Stat(t.relative, &info) : sb::kEIO;
        info.directory = !t.text;
        info.size = t.text ? strlen(t.text) : 0;
        return 0;
    }

    int32_t Stat(const Args& a) {
        const char* path = nullptr;
        uint32_t length = 0;
        if (!a.Shape(2, 4, 1, 96) || !a.Text(0, 1, path, length)) return static_cast<int32_t>(kAeeBadParm);
        FileInfo info;
        const int error = StatPath(path, length, info);
        if (!error) {
            a.Put<uint32_t>(24, info.directory ? 0040755u : 0100644u);
            a.Put<uint32_t>(28, 1u);
            a.Put<uint64_t>(40, info.size);
            for (uint32_t offset = 48; offset <= 80; offset += 16) a.Put<int64_t>(offset, info.modified);
        }
        return Log("stat", path, length, error, static_cast<uint32_t>(info.size));
    }

    Open* Allocate() {
        for (uint32_t i = 0; i < kMaxOpenFiles; ++i) {
            Open& o = m_open[i];
            if (o.kind != Slot::Free) continue;
            m_generation = m_generation % 0xFFFFFFu + 1u;
            o = Open{};
            o.id = (m_generation << 5) | i;
            return &o;
        }
        return nullptr;
    }
    Open* Find(uint32_t id, bool directory) {
        Open& o = m_open[id & (kMaxOpenFiles - 1u)];
        if (o.kind == Slot::Free || o.id != id) return nullptr;
        return (o.kind == Slot::Directory || o.kind == Slot::VirtualDirectory) == directory ? &o : nullptr;
    }
    void Release(Open& o) {
        if (o.object && m_store) m_store->Close(o.object);
        o = Open{};
    }
    int32_t CloseHandle(uint32_t id, bool directory) {
        namespace sb = epi::cdsp::sandbox;
        Open* o = Find(id, directory);
        if (!o) return sb::kEBADF;
        Release(*o);
        return 0;
    }
    int SizeOf(const Open& o, uint64_t& size) {
        if (o.kind != Slot::VirtualFile) return m_store->Size(o.object, &size);
        size = strlen(o.text);
        return 0;
    }

    static_assert(kMaxOpenFiles == 32, "Allocate and Find");
    FileStore* m_store = nullptr;
    AppsMemServer* m_mem = nullptr;
    Journal* m_journal = nullptr;
    Open m_open[kMaxOpenFiles] = {};
    uint32_t m_generation = 0;
    uint32_t m_filesOpened = 0;
};

}  // namespace epi::frpc

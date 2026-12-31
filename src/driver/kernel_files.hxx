// SPDX-License-Identifier: MIT
// Read-only NTFS FileStore rooted at \SystemRoot\System32\drivers\Firmware\EpiCdsp (legacy fallback: \??\C:\ProgramData\spacewar-cdsp).
// Every relative path is opened with OBJ_DONT_REPARSE so no symlink/junction can escape the folder.
// PASSIVE_LEVEL only.
#pragma once
#include <ntifs.h>

#include "../rpc/apps_std.hxx"

namespace epi::cdsp::driver {

class KernelFiles final : public frpc::FileStore {
public:
    NTSTATUS OpenRoot(PCWSTR folder) {
        CloseRoot();
        UNICODE_STRING name;
        RtlInitUnicodeString(&name, folder);
        OBJECT_ATTRIBUTES oa;
        InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, nullptr, nullptr);
        IO_STATUS_BLOCK io = {};
        return ZwCreateFile(&m_root, FILE_LIST_DIRECTORY | FILE_TRAVERSE | SYNCHRONIZE, &oa, &io, nullptr, 0,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                            FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT, nullptr, 0);
    }

    void CloseRoot() {
        if (m_root) ZwClose(m_root);
        m_root = nullptr;
    }

    bool IsOpen() const { return m_root != nullptr; }

    int Open(const char* path, frpc::OpenMode, void** file) override {
        if (!m_root || !path || !path[0]) return sandbox::kENOENT;
        return Create(path, FILE_GENERIC_READ, FILE_OPEN, FILE_NON_DIRECTORY_FILE, file);
    }

    int Read(void* file, uint64_t offset, void* data, uint32_t size, uint32_t* done) override {
        IO_STATUS_BLOCK io = {};
        LARGE_INTEGER at;
        at.QuadPart = static_cast<LONGLONG>(offset);
        const NTSTATUS st = ZwReadFile(file, nullptr, nullptr, nullptr, &io, data, size, &at, nullptr);
        *done = NT_SUCCESS(st) ? static_cast<uint32_t>(io.Information) : 0u;
        return st == STATUS_END_OF_FILE ? 0 : Errno(st);
    }

    int Size(void* file, uint64_t* size) override {
        IO_STATUS_BLOCK io = {};
        FILE_STANDARD_INFORMATION info = {};
        const NTSTATUS st = ZwQueryInformationFile(file, &io, &info, sizeof(info), FileStandardInformation);
        *size = NT_SUCCESS(st) ? static_cast<uint64_t>(info.EndOfFile.QuadPart) : 0ull;
        return Errno(st);
    }

    void Close(void* file) override {
        if (file) ZwClose(file);
    }

    int Stat(const char* path, frpc::FileInfo* out) override {
        if (!m_root) return sandbox::kENOENT;
        if (!path || !path[0]) {
            out->directory = true;
            out->size = 0;
            out->modified = 0;
            return 0;
        }
        void* file = nullptr;
        if (const int error = Create(path, FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_OPEN, 0, &file)) return error;
        IO_STATUS_BLOCK io = {};
        FILE_NETWORK_OPEN_INFORMATION info = {};
        const NTSTATUS st = ZwQueryInformationFile(file, &io, &info, sizeof(info), FileNetworkOpenInformation);
        ZwClose(file);
        if (!NT_SUCCESS(st)) return Errno(st);
        out->directory = (info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        out->size = out->directory ? 0ull : static_cast<uint64_t>(info.EndOfFile.QuadPart);
        out->modified = (info.LastWriteTime.QuadPart - 116444736000000000ll) / 10000000ll;
        return 0;
    }

    int OpenDirectory(const char* path, void** directory) override {
        if (!m_root) return sandbox::kENOENT;
        const char* rel = (path && path[0]) ? path : ".";
        return Create(rel, FILE_LIST_DIRECTORY | SYNCHRONIZE, FILE_OPEN, FILE_DIRECTORY_FILE, directory);
    }

    int NextName(void* directory, char* name) override {
        for (;;) {
            union {
                FILE_NAMES_INFORMATION info;
                UCHAR raw[sizeof(FILE_NAMES_INFORMATION) + 255 * sizeof(WCHAR)];
            } u = {};
            IO_STATUS_BLOCK io = {};
            const NTSTATUS st =
                ZwQueryDirectoryFile(directory, nullptr, nullptr, nullptr, &io, &u, sizeof(u), FileNamesInformation, TRUE, nullptr, FALSE);
            if (st == STATUS_NO_MORE_FILES || st == STATUS_NO_SUCH_FILE) {
                name[0] = 0;
                return 0;
            }
            if (!NT_SUCCESS(st)) return Errno(st);
            const ULONG length = u.info.FileNameLength / sizeof(WCHAR);
            if (!length || length > sandbox::kMaxComponent || u.info.FileName[0] == L'.') continue;
            bool plain = true;
            for (ULONG i = 0; i < length; ++i) {
                plain = plain && u.info.FileName[i] > 0x20 && u.info.FileName[i] < 0x7F;
                name[i] = static_cast<char>(u.info.FileName[i]);
            }
            name[length] = 0;
            if (plain) return 0;
        }
    }

private:
    static ULONG Widen(const char* text, WCHAR* out) {
        ULONG i = 0;
        for (; text[i] && i < sandbox::kMaxPath; ++i) out[i] = static_cast<UCHAR>(text[i]);
        return i * sizeof(WCHAR);
    }

    int Create(const char* path, ACCESS_MASK access, ULONG disposition, ULONG options, void** file) {
        WCHAR wide[sandbox::kMaxPath + 1];
        UNICODE_STRING name;
        name.Buffer = wide;
        name.Length = static_cast<USHORT>(Widen(path, wide));
        name.MaximumLength = name.Length;
        OBJECT_ATTRIBUTES oa;
        InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE, m_root, nullptr);
        IO_STATUS_BLOCK io = {};
        HANDLE handle = nullptr;
        const NTSTATUS st = ZwCreateFile(&handle, access | SYNCHRONIZE, &oa, &io, nullptr, FILE_ATTRIBUTE_NORMAL,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, disposition,
                                         options | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT, nullptr, 0);
        *file = NT_SUCCESS(st) ? handle : nullptr;
        return Errno(st);
    }

    static int Errno(NTSTATUS st) {
        if (NT_SUCCESS(st)) return 0;
        switch (st) {
        case STATUS_OBJECT_NAME_NOT_FOUND:
        case STATUS_OBJECT_PATH_NOT_FOUND:
        case STATUS_NO_SUCH_FILE: return sandbox::kENOENT;
        case STATUS_OBJECT_NAME_COLLISION: return sandbox::kEEXIST;
        case STATUS_FILE_IS_A_DIRECTORY: return sandbox::kEISDIR;
        case STATUS_NOT_A_DIRECTORY: return sandbox::kENOTDIR;
        case STATUS_DISK_FULL: return sandbox::kENOSPC;
        case STATUS_ACCESS_DENIED:
        case STATUS_SHARING_VIOLATION:
        case STATUS_REPARSE_POINT_ENCOUNTERED: return sandbox::kEACCES;
        default: return sandbox::kEIO;
        }
    }

    HANDLE m_root = nullptr;
};

}  // namespace epi::cdsp::driver

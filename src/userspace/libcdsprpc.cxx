// SPDX-License-Identifier: MIT
// libcdsprpc.dll — Open-source ABI-compatible FastRPC user-mode client for \\.\EpiCdsp.
// Inbox-only imports: KERNEL32.dll ONLY.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>

#include "../common/epicdsp_ioctl.h"
#include "cdsprpc.h"

namespace {

constexpr uint32_t kMaxRpcMemEntries = 256u;

struct RpcMemEntry {
    void* ptr = nullptr;
    size_t size = 0;
    int32_t fd = -1;
    uint64_t dspVaddr = 0;
    bool driverMapped = false;
};

SRWLOCK g_lock = SRWLOCK_INIT;
HANDLE g_device = INVALID_HANDLE_VALUE;
bool g_sessionCreated = false;
bool g_unsignedModule = false;
uint32_t g_clientId = 0;
int32_t g_nextFallbackFd = 0x1000;
RpcMemEntry g_memTable[kMaxRpcMemEntries] = {};

size_t StrLenBounded(const char* s, size_t limit) {
    if (!s) return 0;
    size_t n = 0;
    while (n < limit && s[n]) ++n;
    return n;
}

bool EnsureSessionLocked() {
    if (g_device == INVALID_HANDLE_VALUE) {
        g_device = CreateFileW(EPICDSP_WIN32_PATH, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (g_device == INVALID_HANDLE_VALUE) return false;
    }
    if (g_sessionCreated) return true;

    EPICDSP_INIT_CREATE_IN in = {};
    in.Flags = g_unsignedModule ? EPICDSP_CREATE_UNSIGNED : 0u;
    in.TimeoutMs = 10000u;
    EPICDSP_INIT_CREATE_OUT out = {};
    DWORD returned = 0;
    if (DeviceIoControl(g_device, IOCTL_EPICDSP_INIT_CREATE, &in, sizeof(in), &out, sizeof(out), &returned, nullptr)) {
        g_sessionCreated = true;
        g_clientId = out.ClientId;
        return true;
    }

    // Fallback to root-PD attach if user-PD shell is not yet provisioned (e.g. Stage 0 root-PD ping).
    EPICDSP_INIT_ATTACH_IN aIn = {};
    aIn.TimeoutMs = 10000u;
    EPICDSP_INIT_ATTACH_OUT aOut = {};
    if (DeviceIoControl(g_device, IOCTL_EPICDSP_INIT_ATTACH, &aIn, sizeof(aIn), &aOut, sizeof(aOut), &returned, nullptr)) {
        g_sessionCreated = true;
        g_clientId = aOut.ClientId;
        return true;
    }
    return false;
}

int DoInvoke(HANDLE dev, uint32_t handle, uint32_t scalars, const remote_arg* pra) {
    const uint32_t total = epi::frpc::ScalarsTotal(scalars);
    const uint32_t nIn = epi::frpc::ScalarsIn(scalars);
    const uint32_t nOut = epi::frpc::ScalarsOut(scalars);
    if (total > epi::frpc::kMaxCallArgs) return -1;
    if (total && !pra) return -1;

    EPICDSP_INVOKE_REQ req = {};
    req.Handle = handle;
    req.Scalars = scalars;
    req.TimeoutMs = 10000u;
    req.ArgCount = total;

    for (uint32_t i = 0; i < total; ++i) {
        if (i < nIn + nOut) {
            req.Args[i].UserPtr = reinterpret_cast<uint64_t>(pra[i].buf.pv);
            req.Args[i].Length = static_cast<uint32_t>(pra[i].buf.nLen);
            req.Args[i].Fd = -1;
            req.Args[i].Offset = 0u;
        } else {
            req.Args[i].UserPtr = 0;
            req.Args[i].Length = 0;
            req.Args[i].Fd = pra[i].dma.fd;
            req.Args[i].Offset = pra[i].dma.offset;
        }
    }

    DWORD returned = 0;
    if (!DeviceIoControl(dev, IOCTL_EPICDSP_INVOKE, &req, sizeof(req), &req, sizeof(req), &returned, nullptr)) {
        return -1;
    }
    return req.DspResult;
}

}  // namespace

extern "C" {

int remote_session_control(uint32_t req, void* data, uint32_t datalen) {
    if (req == DSPRPC_CONTROL_UNSIGNED_MODULE) {
        if (!data || datalen < sizeof(remote_rpc_control_unsigned_module)) return -1;
        const auto* cfg = static_cast<const remote_rpc_control_unsigned_module*>(data);
        if (cfg->domain != CDSP_DOMAIN_ID && cfg->domain != -1) return -1;
        AcquireSRWLockExclusive(&g_lock);
        g_unsignedModule = (cfg->enable != 0);
        ReleaseSRWLockExclusive(&g_lock);
        return 0;
    }
    if (req == DSPRPC_GET_DOMAIN) {
        if (!data || datalen < sizeof(int32_t)) return -1;
        *static_cast<int32_t*>(data) = CDSP_DOMAIN_ID;
        return 0;
    }
    return -1;
}

int remote_handle64_open(const char* name, remote_handle64* ph) {
    if (!name || !ph) return -1;
    const size_t len = StrLenBounded(name, 255);
    if (!len || len >= 255) return -1;

    AcquireSRWLockExclusive(&g_lock);
    const bool ready = EnsureSessionLocked();
    HANDLE dev = g_device;
    ReleaseSRWLockExclusive(&g_lock);
    if (!ready || dev == INVALID_HANDLE_VALUE) return -1;

    char dlerr[128] = {};
    struct {
        uint32_t nameLen;
        uint32_t errLen;
    } inHdr = {static_cast<uint32_t>(len + 1), sizeof(dlerr)};
    struct {
        uint32_t handle;
        int32_t dlErrCode;
    } outHdr = {};

    remote_arg args[4] = {};
    args[0].buf = {&inHdr, sizeof(inHdr)};
    args[1].buf = {const_cast<char*>(name), len + 1};
    args[2].buf = {&outHdr, sizeof(outHdr)};
    args[3].buf = {dlerr, sizeof(dlerr)};

    const int rc = DoInvoke(dev, epi::frpc::kHandleRemotectl, REMOTE_SCALARS_MAKE(epi::frpc::kRemotectlOpen, 2, 2), args);
    if (rc != 0) return rc;
    if (outHdr.dlErrCode != 0) return outHdr.dlErrCode;
    *ph = static_cast<remote_handle64>(outHdr.handle);
    return 0;
}

int remote_handle64_invoke(remote_handle64 h, uint32_t dwScalars, remote_arg* pra) {
    AcquireSRWLockShared(&g_lock);
    HANDLE dev = g_device;
    const bool ready = g_sessionCreated;
    ReleaseSRWLockShared(&g_lock);
    if (!ready || dev == INVALID_HANDLE_VALUE) return -1;
    return DoInvoke(dev, static_cast<uint32_t>(h), dwScalars, pra);
}

int remote_handle64_close(remote_handle64 h) {
    AcquireSRWLockShared(&g_lock);
    HANDLE dev = g_device;
    const bool ready = g_sessionCreated;
    ReleaseSRWLockShared(&g_lock);
    if (!ready || dev == INVALID_HANDLE_VALUE) return -1;

    char dlerr[64] = {};
    struct {
        uint32_t handle;
        uint32_t errLen;
    } inHdr = {static_cast<uint32_t>(h), sizeof(dlerr)};
    int32_t outErr = 0;

    remote_arg args[3] = {};
    args[0].buf = {&inHdr, sizeof(inHdr)};
    args[1].buf = {&outErr, sizeof(outErr)};
    args[2].buf = {dlerr, sizeof(dlerr)};

    const int rc = DoInvoke(dev, epi::frpc::kHandleRemotectl, REMOTE_SCALARS_MAKE(epi::frpc::kRemotectlClose, 1, 2), args);
    return rc != 0 ? rc : outErr;
}

int remote_handle_open(const char* name, remote_handle* ph) {
    if (!ph) return -1;
    remote_handle64 h64 = 0;
    const int rc = remote_handle64_open(name, &h64);
    if (rc == 0) *ph = static_cast<remote_handle>(h64);
    return rc;
}

int remote_handle_invoke(remote_handle h, uint32_t dwScalars, remote_arg* pra) {
    return remote_handle64_invoke(static_cast<remote_handle64>(h), dwScalars, pra);
}

int remote_handle_close(remote_handle h) { return remote_handle64_close(static_cast<remote_handle64>(h)); }

void rpcmem_init(void) {}

void rpcmem_deinit(void) {
    AcquireSRWLockExclusive(&g_lock);
    for (RpcMemEntry& e : g_memTable) {
        if (!e.ptr) continue;
        if (e.driverMapped && g_device != INVALID_HANDLE_VALUE) {
            EPICDSP_MUNMAP_IN ui = {e.fd, 0u, e.dspVaddr, e.size};
            EPICDSP_MUNMAP_OUT uo = {};
            DWORD ret = 0;
            (void)DeviceIoControl(g_device, IOCTL_EPICDSP_MUNMAP, &ui, sizeof(ui), &uo, sizeof(uo), &ret, nullptr);
        }
        VirtualFree(e.ptr, 0, MEM_RELEASE);
        e = RpcMemEntry{};
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void* rpcmem_alloc(int, uint32_t flags, int size) {
    if (size <= 0) return nullptr;
    const size_t aligned = (static_cast<size_t>(size) + 0xFFFu) & ~static_cast<size_t>(0xFFFu);
    void* ptr = VirtualAlloc(nullptr, aligned, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!ptr) return nullptr;

    AcquireSRWLockExclusive(&g_lock);
    RpcMemEntry* slot = nullptr;
    for (RpcMemEntry& e : g_memTable) {
        if (!e.ptr) {
            slot = &e;
            break;
        }
    }
    if (!slot) {
        ReleaseSRWLockExclusive(&g_lock);
        VirtualFree(ptr, 0, MEM_RELEASE);
        return nullptr;
    }

    int32_t fd = -1;
    uint64_t dspVaddr = 0;
    bool driverMapped = false;
    if (g_device != INVALID_HANDLE_VALUE && g_sessionCreated) {
        EPICDSP_MMAP_IN mi = {};
        mi.Flags = flags;
        mi.Length = aligned;
        EPICDSP_MMAP_OUT mo = {};
        DWORD ret = 0;
        if (DeviceIoControl(g_device, IOCTL_EPICDSP_MMAP, &mi, sizeof(mi), &mo, sizeof(mo), &ret, nullptr) && mo.Fd > 0) {
            fd = mo.Fd;
            dspVaddr = mo.DspVaddr;
            driverMapped = true;
        }
    }
    if (fd < 0) fd = g_nextFallbackFd++;

    slot->ptr = ptr;
    slot->size = aligned;
    slot->fd = fd;
    slot->dspVaddr = dspVaddr;
    slot->driverMapped = driverMapped;
    ReleaseSRWLockExclusive(&g_lock);
    return ptr;
}

void rpcmem_free(void* po) {
    if (!po) return;
    AcquireSRWLockExclusive(&g_lock);
    for (RpcMemEntry& e : g_memTable) {
        if (e.ptr != po) continue;
        if (e.driverMapped && g_device != INVALID_HANDLE_VALUE) {
            EPICDSP_MUNMAP_IN ui = {e.fd, 0u, e.dspVaddr, e.size};
            EPICDSP_MUNMAP_OUT uo = {};
            DWORD ret = 0;
            (void)DeviceIoControl(g_device, IOCTL_EPICDSP_MUNMAP, &ui, sizeof(ui), &uo, sizeof(uo), &ret, nullptr);
        }
        VirtualFree(e.ptr, 0, MEM_RELEASE);
        e = RpcMemEntry{};
        break;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

int rpcmem_to_fd(void* po) {
    if (!po) return -1;
    int fd = -1;
    AcquireSRWLockShared(&g_lock);
    for (const RpcMemEntry& e : g_memTable) {
        if (e.ptr == po) {
            fd = e.fd;
            break;
        }
    }
    ReleaseSRWLockShared(&g_lock);
    return fd;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_DETACH) {
        rpcmem_deinit();
        if (g_device != INVALID_HANDLE_VALUE) {
            CloseHandle(g_device);
            g_device = INVALID_HANDLE_VALUE;
        }
    }
    return TRUE;
}

}  // extern "C"

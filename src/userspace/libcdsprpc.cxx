// SPDX-License-Identifier: MIT
// libcdsprpc.dll — Open-source ABI-compatible FastRPC user-mode client for \\.\EpiCdsp.
// Supports Qualcomm QNN HTP v68 (QnnHtpV68Stub.dll / onnxruntime-qnn) and automatic
// fail-open EpiNpu MCDM Node-0 utilization tracking (opt-out: EPINPU_DISABLE_TELEMETRY=1).
// Static inbox-only imports: KERNEL32.dll ONLY.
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
#include "cdsprpc_core.hxx"
#include "npu_telemetry.hxx"

namespace {

SRWLOCK g_lock = SRWLOCK_INIT;
HANDLE g_device = INVALID_HANDLE_VALUE;
bool g_sessionCreated = false;
uint32_t g_clientId = 0;

epi::cdsprpc::ControlConfig g_ctrl = {};
epi::cdsprpc::MemTracker g_mem;
epi::cdsprpc::npu_client::AutoNpuReporter g_npu;

size_t StrLenBounded(const char* s, size_t limit) noexcept {
    if (!s) return 0;
    size_t n = 0;
    while (n < limit && s[n]) ++n;
    return n;
}

bool EnsureSessionLocked() noexcept {
    if (g_device == INVALID_HANDLE_VALUE) {
        g_device = CreateFileW(EPICDSP_WIN32_PATH, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (g_device == INVALID_HANDLE_VALUE) return false;
    }
    if (g_sessionCreated) return true;

    EPICDSP_INIT_CREATE_IN in = {};
    in.Flags = g_ctrl.unsignedModule ? EPICDSP_CREATE_UNSIGNED : 0u;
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

void* Win32AllocPages(size_t bytes, bool noAccess, void*) noexcept {
    return VirtualAlloc(nullptr, bytes, noAccess ? MEM_RESERVE : (MEM_COMMIT | MEM_RESERVE),
                        noAccess ? PAGE_NOACCESS : PAGE_READWRITE);
}

void Win32FreePages(void* ptr, size_t, void*) noexcept {
    if (ptr) (void)VirtualFree(ptr, 0, MEM_RELEASE);
}

bool Win32HasSession(void*) noexcept {
    return g_device != INVALID_HANDLE_VALUE && g_sessionCreated;
}

bool Win32EnsureSession(void*) noexcept {
    return EnsureSessionLocked();
}

bool Win32DriverMmap(bool dspMap, uint32_t attrs, uint64_t length, uint64_t vaddrIn,
                     int32_t& outFd, uint64_t& outDspVaddr, uint64_t& outLength, void*) noexcept {
    outFd = -1;
    outDspVaddr = 0u;
    outLength = 0u;
    if (g_device == INVALID_HANDLE_VALUE || !g_sessionCreated) return false;

    EPICDSP_MMAP_IN mi = {};
    mi.Flags = dspMap ? EPICDSP_MMAP_DSP_MAP : 0u;
    mi.Attrs = attrs;
    mi.Length = length;
    mi.DspVaddrIn = vaddrIn;
    EPICDSP_MMAP_OUT mo = {};
    DWORD ret = 0;
    if (!DeviceIoControl(g_device, IOCTL_EPICDSP_MMAP, &mi, sizeof(mi), &mo, sizeof(mo), &ret, nullptr) || mo.Fd <= 0) {
        return false;
    }
    outFd = mo.Fd;
    outDspVaddr = mo.DspVaddr;
    outLength = mo.Length;
    return true;
}

void Win32DriverMunmap(int32_t driverFd, uint64_t dspVaddr, uint64_t length, void*) noexcept {
    if (g_device == INVALID_HANDLE_VALUE || driverFd <= 0) return;
    EPICDSP_MUNMAP_IN ui = {driverFd, 0u, dspVaddr, length};
    EPICDSP_MUNMAP_OUT uo = {};
    DWORD ret = 0;
    (void)DeviceIoControl(g_device, IOCTL_EPICDSP_MUNMAP, &ui, sizeof(ui), &uo, sizeof(uo), &ret, nullptr);
}

epi::cdsprpc::RpcMemBackend MakeBackend() noexcept {
    epi::cdsprpc::RpcMemBackend be = {};
    be.allocPages = Win32AllocPages;
    be.freePages = Win32FreePages;
    be.hasSession = Win32HasSession;
    be.ensureSession = Win32EnsureSession;
    be.driverMmap = Win32DriverMmap;
    be.driverMunmap = Win32DriverMunmap;
    return be;
}

int DoInvoke(HANDLE dev, uint32_t handle, uint32_t scalars, const remote_arg* pra) noexcept {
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

    const uint64_t pulseToken = g_npu.BeginWork(handle);
    DWORD returned = 0;
    const BOOL ok = DeviceIoControl(dev, IOCTL_EPICDSP_INVOKE, &req, sizeof(req), &req, sizeof(req), &returned, nullptr);
    g_npu.EndWork(pulseToken);
    if (!ok) return -1;
    return req.DspResult;
}

}  // namespace

extern "C" {

int remote_handle_control(uint32_t req, void* data, uint32_t datalen) {
    AcquireSRWLockExclusive(&g_lock);
    const int rc = epi::cdsprpc::ApplyHandleControl(g_ctrl, req, data, datalen);
    ReleaseSRWLockExclusive(&g_lock);
    return rc;
}

int remote_handle64_control(remote_handle64, uint32_t req, void* data, uint32_t datalen) {
    return remote_handle_control(req, data, datalen);
}

int remote_session_control(uint32_t req, void* data, uint32_t datalen) {
    AcquireSRWLockExclusive(&g_lock);
    const int rc = epi::cdsprpc::ApplySessionControl(g_ctrl, req, data, datalen);
    ReleaseSRWLockExclusive(&g_lock);
    return rc;
}

int remote_set_mode(uint32_t mode) {
    AcquireSRWLockExclusive(&g_lock);
    const int rc = epi::cdsprpc::ApplySetMode(g_ctrl, mode);
    ReleaseSRWLockExclusive(&g_lock);
    return rc;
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

int remote_mmap64(int fd, uint32_t flags, uint64_t vaddrin, int64_t size, uint64_t* vaddrout) {
    AcquireSRWLockExclusive(&g_lock);
    const int rc = g_mem.Mmap64(MakeBackend(), fd, flags, vaddrin, size, vaddrout);
    ReleaseSRWLockExclusive(&g_lock);
    return rc;
}

int remote_munmap64(uint64_t vaddrout, int64_t size) {
    AcquireSRWLockExclusive(&g_lock);
    const int rc = g_mem.Munmap64(MakeBackend(), vaddrout, size);
    ReleaseSRWLockExclusive(&g_lock);
    return rc;
}

int remote_mmap(int fd, uint32_t flags, uint32_t vaddrin, int size, uint32_t* vaddrout) {
    if (!vaddrout || size <= 0) return -1;
    uint64_t out64 = 0;
    const int rc = remote_mmap64(fd, flags, static_cast<uint64_t>(vaddrin), static_cast<int64_t>(size), &out64);
    if (rc != 0) return rc;
    if (out64 > 0xFFFFFFFFull) {
        (void)remote_munmap64(out64, static_cast<int64_t>(size));
        return -1;
    }
    *vaddrout = static_cast<uint32_t>(out64);
    return 0;
}

int remote_munmap(uint32_t vaddrout, int size) {
    if (size <= 0) return -1;
    return remote_munmap64(static_cast<uint64_t>(vaddrout), static_cast<int64_t>(size));
}

int fastrpc_mmap(int domain, int fd, void* addr, int offset, size_t length, uint32_t flags) {
    AcquireSRWLockExclusive(&g_lock);
    const int rc = g_mem.FastrpcMmap(MakeBackend(), domain, fd, addr, offset, length, flags);
    ReleaseSRWLockExclusive(&g_lock);
    return rc;
}

int fastrpc_munmap(int domain, int fd, void* addr, size_t length) {
    AcquireSRWLockExclusive(&g_lock);
    const int rc = g_mem.FastrpcMunmap(MakeBackend(), domain, fd, addr, length);
    ReleaseSRWLockExclusive(&g_lock);
    return rc;
}

void remote_register_buf(void* buf, int size, int fd) {
    remote_register_buf_attr(buf, size, fd, 0);
}

void remote_register_buf_attr(void* buf, int size, int fd, int attr) {
    AcquireSRWLockExclusive(&g_lock);
    g_mem.RegisterBufAttr(MakeBackend(), buf, size, fd, attr);
    ReleaseSRWLockExclusive(&g_lock);
}

int remote_register_dma_handle(int fd, uint32_t len) {
    return remote_register_dma_handle_attr(fd, len, 0u);
}

int remote_register_dma_handle_attr(int fd, uint32_t len, uint32_t attr) {
    AcquireSRWLockExclusive(&g_lock);
    const int rc = g_mem.RegisterDmaHandleAttr(fd, len, attr);
    ReleaseSRWLockExclusive(&g_lock);
    return rc;
}

void* remote_register_fd(int fd, int size) {
    AcquireSRWLockExclusive(&g_lock);
    void* ptr = g_mem.RegisterFd(MakeBackend(), fd, size);
    ReleaseSRWLockExclusive(&g_lock);
    return ptr;
}

void rpcmem_init(void) {}

void rpcmem_deinit(void) {
    AcquireSRWLockExclusive(&g_lock);
    g_mem.Deinit(MakeBackend());
    ReleaseSRWLockExclusive(&g_lock);
}

void* rpcmem_alloc2(int, uint32_t flags, size_t size) {
    AcquireSRWLockExclusive(&g_lock);
    void* ptr = g_mem.Alloc(MakeBackend(), flags, size);
    ReleaseSRWLockExclusive(&g_lock);
    return ptr;
}

void* rpcmem_alloc(int heapid, uint32_t flags, int size) {
    if (size <= 0) return nullptr;
    return rpcmem_alloc2(heapid, flags, static_cast<size_t>(size));
}

void rpcmem_free(void* po) {
    AcquireSRWLockExclusive(&g_lock);
    g_mem.Free(MakeBackend(), po);
    ReleaseSRWLockExclusive(&g_lock);
}

int rpcmem_to_fd(void* po) {
    AcquireSRWLockShared(&g_lock);
    const int fd = g_mem.ToFd(po);
    ReleaseSRWLockShared(&g_lock);
    return fd;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_DETACH) {
        g_npu.Shutdown(reserved != nullptr);
        if (reserved == nullptr) {
            rpcmem_deinit();
            if (g_device != INVALID_HANDLE_VALUE) {
                CloseHandle(g_device);
                g_device = INVALID_HANDLE_VALUE;
            }
        }
    }
    return TRUE;
}

}  // extern "C"

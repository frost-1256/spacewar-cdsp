// SPDX-License-Identifier: MIT
// epicdspctl.exe — ARM64 diagnostic & bring-up CLI for \\.\EpiCdsp (EpiCdsp.sys).
//
// Commands:
//   epicdspctl smmu                                    Read-only check of Apps SMMU SMR[26..38] & CB25..CB37
//   epicdspctl status                                  Query driver state, GLINK, sessions, CB mask, apps_mem
//   epicdspctl log [first]                             Read driver journal lines
//   epicdspctl ping                                    Root-PD INIT_ATTACH + remotectl echo test (Stage 0)
//   epicdspctl invoke [--unsigned] [--six-args] [--vcm] [--shell <file>] [--uri <uri>] [--method <n>] [--in <hex>] [--out <bytes>]
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../common/epicdsp_ioctl.h"

namespace {

HANDLE OpenDevice() {
    HANDLE h = CreateFileW(EPICDSP_WIN32_PATH, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "error: cannot open \\\\.\\EpiCdsp (Win32 error %lu)\n", GetLastError());
    }
    return h;
}

void PrintBlockers(uint32_t b) {
    if (!b) {
        printf("SAFE");
        return;
    }
    struct Flag {
        uint32_t bit;
        const char* name;
    };
    static constexpr Flag kFlags[] = {
        {epi::cdsp::smmu::kNotMapped, "NOT_MAPPED"}, {epi::cdsp::smmu::kSmmuOff, "SMMU_OFF"},
        {epi::cdsp::smmu::kLayout, "LAYOUT"},        {epi::cdsp::smmu::kMatch, "MATCH"},
        {epi::cdsp::smmu::kEntry, "ENTRY"},          {epi::cdsp::smmu::kType, "TYPE"},
        {epi::cdsp::smmu::kBank, "BANK"},            {epi::cdsp::smmu::kStage1On, "STAGE1_ON"},
        {epi::cdsp::smmu::kBankFault, "BANK_FAULT"}, {epi::cdsp::smmu::kGlobalFault, "GLOBAL_FAULT"},
    };
    bool first = true;
    for (const Flag& f : kFlags) {
        if (b & f.bit) {
            printf("%s%s", first ? "" : "|", f.name);
            first = false;
        }
    }
}

int CmdSmmu() {
    HANDLE h = OpenDevice();
    if (h == INVALID_HANDLE_VALUE) return 3;
    epi::cdsp::smmu::Report r = {};
    DWORD ret = 0;
    const BOOL ok = DeviceIoControl(h, IOCTL_EPICDSP_PROBE_SMMU, nullptr, 0, &r, sizeof(r), &ret, nullptr);
    const DWORD err = GetLastError();
    CloseHandle(h);
    if (!ok) {
        fprintf(stderr, "IOCTL_EPICDSP_PROBE_SMMU failed (Win32 error %lu)\n", err);
        return 1;
    }

    printf("APPS SMMU @ 0x%08X  sCR0=0x%08X  IDR0=0x%08X  IDR1=0x%08X  sGFSR=0x%08X  global=", epi::cdsp::smmu::kBase, r.scr0, r.idr0,
           r.idr1, r.sgfsr);
    PrintBlockers(r.blockers);
    printf("\n");
    printf("  #   SID    SMR[idx]        S2CR        CB   SCTLR       FSR         Status\n");
    for (uint32_t i = 0; i < epi::cdsp::smmu::kStreams; ++i) {
        const auto& s = r.streams[i];
        printf("  %2u  0x%04X 0x%08X[%2u]  0x%08X  %2u   0x%08X  0x%08X  ", i, s.sid, s.smr, s.index, s.s2cr, s.bank, s.sctlr, s.fsr);
        PrintBlockers(s.blockers);
        printf("\n");
    }
    const uint32_t safe = epi::cdsp::smmu::SafeCount(r);
    printf("Summary: %u / %u CDSP context banks safe for Stage-0/1 bypass DMA\n", safe, epi::cdsp::smmu::kStreams);
    return safe > 0 ? 0 : 1;
}

int CmdStatus() {
    HANDLE h = OpenDevice();
    if (h == INVALID_HANDLE_VALUE) return 3;
    EPICDSP_STATUS st = {};
    DWORD ret = 0;
    const BOOL ok = DeviceIoControl(h, IOCTL_EPICDSP_STATUS, nullptr, 0, &st, sizeof(st), &ret, nullptr);
    const DWORD err = GetLastError();
    CloseHandle(h);
    if (!ok) {
        fprintf(stderr, "IOCTL_EPICDSP_STATUS failed (Win32 error %lu)\n", err);
        return 1;
    }

    static const char* const kStates[] = {"Idle", "WaitingChannel", "Connected", "SmmuRefused", "AutoBlocked"};
    const char* sname = st.DriverState < 5 ? kStates[st.DriverState] : "Unknown";
    printf("EpiCdsp v%u  state=%s  glink=%s  autoGuardTripped=%u\n", st.Version, sname, st.GlinkConnected ? "CONNECTED" : "OFFLINE",
           st.AutoGuardTripped);
    printf("  sessions=%u  usedCbMask=0x%04X  inFlight=%u  abandoned=%u\n", st.ActiveSessions, st.UsedCbMask, st.InFlightCalls,
           st.AbandonedCalls);
    printf("  totalInvokes=%u  reverseRequests=%u  appsMem=%u allocs (%llu bytes)\n", st.TotalInvokes, st.ReverseRequests,
           st.AppsMemAllocs, static_cast<unsigned long long>(st.AppsMemBytes));
    printf("  logNext=%u  lastNtStatus=0x%08X\n", st.LogNext, static_cast<unsigned>(st.LastNtStatus));
    return 0;
}

int CmdLog(uint32_t first) {
    HANDLE h = OpenDevice();
    if (h == INVALID_HANDLE_VALUE) return 3;
    EPICDSP_LOG log = {};
    DWORD ret = 0;
    const BOOL ok = DeviceIoControl(h, IOCTL_EPICDSP_LOG, &first, sizeof(first), &log, sizeof(log), &ret, nullptr);
    const DWORD err = GetLastError();
    CloseHandle(h);
    if (!ok) {
        fprintf(stderr, "IOCTL_EPICDSP_LOG failed (Win32 error %lu)\n", err);
        return 1;
    }
    if (log.Lost) printf("... (%u overwritten log lines skipped)\n", log.Lost);
    for (uint32_t i = 0; i < log.Count; ++i) {
        const auto& l = log.Lines[i];
        printf("[%4u] %7u ms  %-12s  res=%d val=0x%X  %s\n", l.Number, l.TimeMs, l.Name, l.Result, l.Value, l.Path);
    }
    if (!log.Count) printf("(no log entries >= %u)\n", first);
    return 0;
}

int CmdPing() {
    HANDLE h = OpenDevice();
    if (h == INVALID_HANDLE_VALUE) return 3;

    EPICDSP_INIT_ATTACH_IN aIn = {};
    aIn.TimeoutMs = 10000u;
    EPICDSP_INIT_ATTACH_OUT aOut = {};
    DWORD ret = 0;
    if (!DeviceIoControl(h, IOCTL_EPICDSP_INIT_ATTACH, &aIn, sizeof(aIn), &aOut, sizeof(aOut), &ret, nullptr)) {
        fprintf(stderr, "INIT_ATTACH failed (Win32 error %lu, dspResult=%d)\n", GetLastError(), aOut.DspResult);
        CloseHandle(h);
        return 1;
    }
    printf("CDSP root-PD attached: clientId=0x%08X sid=0x%04X bank=CB%u listener=%u dspResult=%d\n", aOut.ClientId, aOut.Sid, aOut.Bank,
           aOut.ListenerStarted, aOut.DspResult);

    // Probe remotectl_open("adsp_current_process") as a safe root-PD echo check
    static constexpr char kProbeUri[] = "adsp_current_process";
    char dlerr[64] = {};
    struct {
        uint32_t nameLen;
        uint32_t errLen;
    } openIn = {sizeof(kProbeUri), sizeof(dlerr)};
    struct {
        uint32_t handle;
        int32_t dlErr;
    } openOut = {};

    EPICDSP_INVOKE_REQ req = {};
    req.Handle = epi::frpc::kHandleRemotectl;
    req.Scalars = epi::frpc::Scalars(epi::frpc::kRemotectlOpen, 2, 2);
    req.TimeoutMs = 5000u;
    req.ArgCount = 4;
    req.Args[0] = {reinterpret_cast<uint64_t>(&openIn), sizeof(openIn), -1, 0, 0};
    req.Args[1] = {reinterpret_cast<uint64_t>(kProbeUri), sizeof(kProbeUri), -1, 0, 0};
    req.Args[2] = {reinterpret_cast<uint64_t>(&openOut), sizeof(openOut), -1, 0, 0};
    req.Args[3] = {reinterpret_cast<uint64_t>(dlerr), sizeof(dlerr), -1, 0, 0};

    const BOOL ok = DeviceIoControl(h, IOCTL_EPICDSP_INVOKE, &req, sizeof(req), &req, sizeof(req), &ret, nullptr);
    const DWORD err = GetLastError();
    CloseHandle(h);
    if (!ok) {
        fprintf(stderr, "remotectl echo failed (Win32 error %lu, callStatus=%u, dspResult=%d)\n", err, req.CallStatus, req.DspResult);
        return 1;
    }
    printf("CDSP remotectl echo OK: dspResult=%d handle=0x%X dlErr=%d\n", req.DspResult, openOut.handle, openOut.dlErr);
    return 0;
}

bool ParseHex(const char* hex, uint8_t* out, uint32_t maxLen, uint32_t& outLen) {
    outLen = 0;
    const size_t n = strlen(hex);
    if (n % 2 != 0 || n / 2 > maxLen) return false;
    for (size_t i = 0; i < n; i += 2) {
        auto nyb = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const int hi = nyb(hex[i]);
        const int lo = nyb(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[outLen++] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

int CmdInvoke(int argc, char** argv) {
    bool isUnsigned = false;
    bool sixArgs = false;
    bool useVcm = false;
    const char* shellName = "";
    const char* uri = "file:///libsysmonquery_skel.so?sysmonquery_skel_handle_invoke&_modver=1.0&_dom=cdsp";
    uint32_t method = 0;
    uint8_t inBytes[1024] = {};
    uint32_t inLen = 0;
    uint32_t outLen = 16;

    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--unsigned")) {
            isUnsigned = true;
        } else if (!strcmp(argv[i], "--six-args")) {
            sixArgs = true;
        } else if (!strcmp(argv[i], "--vcm")) {
            useVcm = true;
        } else if (!strcmp(argv[i], "--shell") && i + 1 < argc) {
            shellName = argv[++i];
        } else if (!strcmp(argv[i], "--uri") && i + 1 < argc) {
            uri = argv[++i];
        } else if (!strcmp(argv[i], "--method") && i + 1 < argc) {
            method = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
        } else if (!strcmp(argv[i], "--in") && i + 1 < argc) {
            if (!ParseHex(argv[++i], inBytes, sizeof(inBytes), inLen)) {
                fprintf(stderr, "error: invalid --in hex payload\n");
                return 2;
            }
        } else if (!strcmp(argv[i], "--out") && i + 1 < argc) {
            outLen = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
            if (outLen > 4096u) {
                fprintf(stderr, "error: --out must be <= 4096 bytes\n");
                return 2;
            }
        } else {
            fprintf(stderr, "error: unknown option '%s'\n", argv[i]);
            return 2;
        }
    }

    HANDLE h = OpenDevice();
    if (h == INVALID_HANDLE_VALUE) return 3;

    EPICDSP_INIT_CREATE_IN cIn = {};
    if (isUnsigned) cIn.Flags |= EPICDSP_CREATE_UNSIGNED;
    if (sixArgs) cIn.Flags |= EPICDSP_CREATE_SIX_ATTR_ARGS;
    if (useVcm) cIn.Flags |= EPICDSP_CREATE_USE_VCM;
    cIn.TimeoutMs = 10000u;
    snprintf(cIn.ProcName, sizeof(cIn.ProcName), "epicdspctl");
    if (shellName[0]) snprintf(cIn.ShellName, sizeof(cIn.ShellName), "%s", shellName);

    EPICDSP_INIT_CREATE_OUT cOut = {};
    DWORD ret = 0;
    if (!DeviceIoControl(h, IOCTL_EPICDSP_INIT_CREATE, &cIn, sizeof(cIn), &cOut, sizeof(cOut), &ret, nullptr)) {
        fprintf(stderr, "INIT_CREATE (%s) failed (Win32 error %lu, dspResult=%d)\n", isUnsigned ? "unsigned" : "signed", GetLastError(),
                cOut.DspResult);
        CloseHandle(h);
        return 1;
    }
    printf("User-PD created (%s): clientId=0x%08X sid=0x%04X bank=CB%u vcm=%u imem=0x%llX (%llu B) shell=%u B\n",
           isUnsigned ? "unsigned" : "signed", cOut.ClientId, cOut.Sid, cOut.Bank, cOut.UsingVcm,
           static_cast<unsigned long long>(cOut.ImemDevAddr), static_cast<unsigned long long>(cOut.ImemSize), cOut.ShellSize);

    // Open target module URI via remotectl_open
    const uint32_t uriLen = static_cast<uint32_t>(strlen(uri) + 1);
    char dlerr[128] = {};
    struct {
        uint32_t nameLen;
        uint32_t errLen;
    } openIn = {uriLen, sizeof(dlerr)};
    struct {
        uint32_t handle;
        int32_t dlErr;
    } openOut = {};

    EPICDSP_INVOKE_REQ openReq = {};
    openReq.Handle = epi::frpc::kHandleRemotectl;
    openReq.Scalars = epi::frpc::Scalars(epi::frpc::kRemotectlOpen, 2, 2);
    openReq.TimeoutMs = 10000u;
    openReq.ArgCount = 4;
    openReq.Args[0] = {reinterpret_cast<uint64_t>(&openIn), sizeof(openIn), -1, 0, 0};
    openReq.Args[1] = {reinterpret_cast<uint64_t>(uri), uriLen, -1, 0, 0};
    openReq.Args[2] = {reinterpret_cast<uint64_t>(&openOut), sizeof(openOut), -1, 0, 0};
    openReq.Args[3] = {reinterpret_cast<uint64_t>(dlerr), sizeof(dlerr), -1, 0, 0};

    if (!DeviceIoControl(h, IOCTL_EPICDSP_INVOKE, &openReq, sizeof(openReq), &openReq, sizeof(openReq), &ret, nullptr) ||
        openReq.DspResult != 0 || openOut.dlErr != 0) {
        fprintf(stderr, "remotectl_open('%s') failed: win32=%lu dsp=%d dlErr=%d (%s)\n", uri, GetLastError(), openReq.DspResult,
                openOut.dlErr, dlerr);
        CloseHandle(h);
        return 1;
    }
    printf("Opened '%s' -> handle=0x%X\n", uri, openOut.handle);

    // Invoke target method
    uint8_t outBytes[4096] = {};
    EPICDSP_INVOKE_REQ inv = {};
    inv.Handle = openOut.handle;
    const uint32_t nIn = inLen ? 1u : 0u;
    const uint32_t nOut = outLen ? 1u : 0u;
    inv.Scalars = epi::frpc::Scalars(method, nIn, nOut);
    inv.TimeoutMs = 10000u;
    inv.ArgCount = nIn + nOut;
    uint32_t idx = 0;
    if (nIn) inv.Args[idx++] = {reinterpret_cast<uint64_t>(inBytes), inLen, -1, 0, 0};
    if (nOut) inv.Args[idx++] = {reinterpret_cast<uint64_t>(outBytes), outLen, -1, 0, 0};

    if (!DeviceIoControl(h, IOCTL_EPICDSP_INVOKE, &inv, sizeof(inv), &inv, sizeof(inv), &ret, nullptr)) {
        fprintf(stderr, "INVOKE failed (Win32 error %lu, callStatus=%u, dspResult=%d)\n", GetLastError(), inv.CallStatus, inv.DspResult);
        CloseHandle(h);
        return 1;
    }

    printf("INVOKE method=%u completed: dspResult=%d", method, inv.DspResult);
    if (outLen) {
        printf(" out[%u]=", outLen);
        for (uint32_t i = 0; i < outLen && i < 64u; ++i) printf("%02X", outBytes[i]);
        if (outLen > 64u) printf("...");
    }
    printf("\n");
    CloseHandle(h);
    return inv.DspResult == 0 ? 0 : 1;
}

void Usage() {
    printf("epicdspctl — Nothing Phone (1) Hexagon CDSP FastRPC diagnostic CLI\n"
           "Usage:\n"
           "  epicdspctl smmu\n"
           "  epicdspctl status\n"
           "  epicdspctl log [first]\n"
           "  epicdspctl ping\n"
           "  epicdspctl invoke [--unsigned] [--six-args] [--vcm] [--shell <name>] [--uri <uri>] [--method <n>] [--in <hex>] [--out <bytes>]\n");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        Usage();
        return 2;
    }
    if (!strcmp(argv[1], "smmu")) return CmdSmmu();
    if (!strcmp(argv[1], "status")) return CmdStatus();
    if (!strcmp(argv[1], "log")) return CmdLog(argc >= 3 ? static_cast<uint32_t>(strtoul(argv[2], nullptr, 0)) : 0u);
    if (!strcmp(argv[1], "ping")) return CmdPing();
    if (!strcmp(argv[1], "invoke")) return CmdInvoke(argc, argv);
    Usage();
    return 2;
}

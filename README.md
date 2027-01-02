# spacewar-cdsp (`EpiCdsp` + `EpiNpu`)

Open-source Windows 11 ARM64 Hexagon CDSP FastRPC driver (`EpiCdsp.sys`), MCDM WDDM 2.6 NPU miniport (`EpiNpu.sys`), drop-in user-mode FastRPC runtime (`libcdsprpc.dll`), and diagnostic CLIs (`epicdspctl.exe`, `epinpudemo.exe`, `epiqnnprobe.exe`) for the Nothing Phone (1) (`spacewar`, Qualcomm Snapdragon 778G+ / SM7325).

## Architecture

- **Pure integer C++17 core (`src/rpc/`)** — zero WDK dependencies, host-tested under x64 ASan:
  - `cdsp_smmu_guard.hxx`: Read-only APPS SMMU (`0x15000000`) validator for all 13 SM7325 CDSP FastRPC context banks (`CB25..CB37`, SIDs `0x1181..0x1188` & `0x118B..0x118F`, `MASK = 0x0420` -> `SMR == (0x84200000 | sid)`).
  - `frpc_wire.hxx`: FastRPC wire codec for `CDSP_DOMAIN_ID = 3` (up to 64 arguments, multi-page `PhysPage` arrays, RMIDs `0..11`, and `FASTRPC_MODE_UNSIGNED_MODULE (0x08)`).
  - `frpc_mux.hxx`: 64-slot concurrent context multiplexer supporting parallel `INVOKE` calls, per-session reverse-tunnel (`init2`/`next2`) listeners, and clean SSR/disconnect cancellation.
  - `sandbox.hxx` & `apps_std.hxx`: Read-only path sandbox serving `/vendor/dsp/cdsp/*`, `/dsp/cdsp/*`, and bare `.so` lookups with path-traversal and Windows-reserved-name rejection.
  - `apps_mem.hxx`: Reverse-RPC dynamic DSP heap allocator (`apps_mem_request_map64` / `unmap64` + 32-bit variants) with per-session quotas and `ReleaseAll()` teardown.
- **KMDF 1.31 Driver (`src/driver/EpiCdsp.sys`, `v1.0.0.9`)**:
  - Binds to `ROOT\EPICDSP` (`EpiCdsp.inf`, `StartType = 3`, zero DSDT edits) with opt-in `EnableAutoGuard` (`0` by default) and `CdspSocProfile`.
  - Connects to `qcglink7325.sys` edge `"cdsp"`, channel `"fastrpcglink-apps-dsp"` via `EpiGlinkClient`.
  - Allocates a dedicated context bank (`CB25..CB37`) per `FILE_OBJECT`, validates `cdsp_smmu_guard` before DMA, and uses `< 4 GiB` contiguous Stage-1 bypass DMA (`EPICDSP_CREATE_USE_VCM` returns `STATUS_NOT_SUPPORTED` because `qcsmmu7325` `VcmActivate` faults on SM7325 CDSP banks).
  - Exposes `\\.\EpiCdsp` (`src/common/epicdsp_ioctl.h`), releases all session state in `EvtFileCleanup`, and compiles with 0 floating-point instructions.
- **User-mode Library & CLIs (`src/userspace/`)**:
  - `libcdsprpc.dll` (ARM64, inbox-only `KERNEL32.dll` imports): QNN HTP v68 FastRPC ABI (27 exports including `remote_handle64_open/invoke/close`, `remote_session_control(DSPRPC_CONTROL_UNSIGNED_MODULE)`, `rpcmem_alloc/free/to_fd`) with automatic `EpiNpu` telemetry submission.
  - `epicdspctl.exe`: `smmu`, `status`, `log`, `ping`, and `invoke` (signed/unsigned PD harness).
  - `epiqnnprobe.exe`: QNN HTP v68 FastRPC ABI + Hexagon 770 execution probe (`--skip-dsp`, `--unsigned`, `--qnn-dll`).
- **MCDM NPU Miniport (`src/npu/`)**:
  - `EpiNpu.sys` (`v1.0.0.1`, `EpiNpu.inf`, `Class=ComputeAccelerator`, `ROOT\EPINPU`, WDDM 2.6 `ComputeOnly = 1`, `DXCORE_HARDWARE_TYPE_ATTRIBUTE_NPU`, Node 0 `Compute` + Node 1 `Copy`, 2-level CPU_VIRTUAL `GpuMmu`, 512 MiB Aperture segment, `NpuCancelCommand` preemption, 0 floating-point instructions) + `epinpu_umd.dll`.
  - Surfaces Qualcomm Hexagon 770 NPU in Device Manager (`Neural processors`), `DXCore`, and Windows 11 Task Manager (`Performance -> NPU`) synchronized to live `EpiCdsp` execution.

## Runtime Firmware / Shell Provisioning & Windows 11 26H2 Setup

This repository contains **no proprietary Qualcomm firmware or DSP binaries**. At runtime, place your device's CDSP shells and skels (matching your `cdsp.mdt` firmware build, e.g. `fastrpc_shell_3`, `fastrpc_shell_unsigned_3`, `libsysmonquery_skel.so`, `libQnnHtpV68Skel.so`, or custom Hexagon `.so` modules) into:

```text
C:\Windows\System32\drivers\Firmware\EpiCdsp\
```

(`EpiCdsp v1.0.0.8+` checks `C:\Windows\System32\drivers\Firmware\EpiCdsp\` first and falls back to `C:\ProgramData\spacewar-cdsp\`.)

For QNN HTP / `epiqnnprobe.exe` and third-party FastRPC callers:
- Copy `libcdsprpc.dll` to `C:\Windows\System32\` (or `C:\Program Files\EpiCdsp\`).
- Set the environment variable:
  ```cmd
  set ADSP_LIBRARY_PATH=C:\Windows\System32\drivers\Firmware\EpiCdsp
  ```

> **Windows 11 26H2 (`26300.10253`) CDSP Class `Interfaces` / `RPE_RestartingClientList` note:** If `ACPI\QCOM0AB0` was disabled while staging the stock CDSP extension INF, Windows 11 26H2 can leave the CDSP device class `Interfaces` or `RPE_RestartingClientList` registry entries unpopulated or stale, preventing CDSP subsystem bring-up. Keep `ACPI\QCOM0AB0` enabled when staging/re-applying the extension INF (and confirm `ACPI\QCOM0AB0` is `Status: OK`) before testing `EpiCdsp` or `epiqnnprobe`.

## Verification Summary

Live-verified on Nothing Phone (1) running Windows 11 ARM64 22H2 and 26H2 (`26300.10253`) with retail Hexagon CDSP firmware (`CDSP.HT.2.5-00884-LAHAINA-1` via `ACPI\QCOM0AB0` / `qcpil` `PAS 18`):
- **SMMU & Root/User PDs:** All 13 CDSP context banks (`CB25..CB37`) verified `SAFE`; Root-PD `remotectl`, signed User-PD (`fastrpc_shell_3`), and unsigned User-PD (`fastrpc_shell_unsigned_3`, `FASTRPC_MODE_UNSIGNED_MODULE`) verified end-to-end over `apps_std` and `apps_mem`.
- **Hexagon 770 HVX/HMX & QNN HTP v68:** 4×128-byte HVX vector compute, HMX tensor execution, and `epiqnnprobe.exe` QNN HTP v68 FastRPC ABI verified over `libcdsprpc.dll` with leak-free session teardown.
- **MCDM NPU integration:** `EpiNpu` enumerates cleanly under `DXCore` (`DXCORE_HARDWARE_TYPE_ATTRIBUTE_NPU`) and drives live per-process NPU utilization in Windows 11 Task Manager without TDRs.

## Build & Verification

Requires EWDK (`10.0.28000.0`, default `H:`) and a test-signing certificate in `CurrentUser\My` (looked up dynamically at sign time, or pass `CERT=<thumbprint>`):

```cmd
tests\build_host_tests.cmd
src\driver\build_epicdsp.cmd
src\userspace\build_userspace.cmd
src\npu\build_epinpu.cmd
```

## Quick Usage

1. **Install `EpiCdsp`:** `devcon install build\driver\EpiCdsp.inf ROOT\EPICDSP`
2. **Install `EpiNpu` MCDM:** `devcon install build\npu\EpiNpu.inf ROOT\EPINPU`
3. **SMMU & Root-PD check:**
   - `epicdspctl smmu` — confirms 13/13 CDSP context banks (`CB25..CB37`) `SAFE`.
   - `epicdspctl ping` — attaches Root-PD and runs `remotectl` echo test.
4. **Signed & Unsigned User-PD invoke:**
   - Provision `fastrpc_shell_3`, `fastrpc_shell_unsigned_3`, and target `.so` skels into `C:\Windows\System32\drivers\Firmware\EpiCdsp\` (legacy fallback: `C:\ProgramData\spacewar-cdsp\`).
   - Signed PD: `epicdspctl invoke --uri "file:///libbenchmark_skel.so?benchmark_skel_handle_invoke&_modver=1.0&_dom=cdsp" --method 21 --out 4`
   - Unsigned PD: `epicdspctl invoke --unsigned --uri "adsp_current_process" --method 0 --out 4`
5. **Windows 11 NPU & QNN HTP v68 probe:**
   - `epinpudemo info` — verifies DXCore NPU adapter and `EpiNpu` KMD status.
   - `epinpudemo load 10` — runs live Hexagon 770 HMX+HVX compute while driving the Task Manager NPU graph.
   - `epiqnnprobe` — verifies `libcdsprpc.dll` (`System32`) and `ADSP_LIBRARY_PATH` end-to-end.

## License

MIT — see [LICENSE](LICENSE).

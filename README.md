# spacewar-cdsp (`EpiCdsp` + `EpiNpu`)

Open-source Windows 11 ARM64 Hexagon CDSP FastRPC driver (`EpiCdsp.sys`), **MCDM WDDM 2.6 NPU miniport (`EpiNpu.sys`)**, drop-in user-mode library (`libcdsprpc.dll`), and diagnostic/benchmark CLIs (`epicdspctl.exe`, `epinpudemo.exe`) for the Nothing Phone (1) (`spacewar`, Qualcomm Snapdragon 778G+ / SM7325).

## Architecture

- **Pure integer C++17 core (`src/rpc/`)** — zero WDK dependencies, 100% host-testable under x64 ASan:
  - `cdsp_smmu_guard.hxx`: Read-only APPS SMMU (`0x15000000`) validator for all 13 SM7325 CDSP FastRPC context banks (`CB25..CB37`, SIDs `0x1181..0x1188` & `0x118B..0x118F`, `MASK = 0x0420` -> `SMR == (0x84200000 | sid)`, `sid_pos = 32`).
  - `frpc_wire.hxx`: Generalized FastRPC wire format for `CDSP_DOMAIN_ID = 3`, up to 64 arguments (`inBufs + outBufs + inHandles + outHandles`), multi-page `PhysPage` arrays, process-group RMIDs `0..11`, and `FASTRPC_MODE_UNSIGNED_MODULE (0x08)` payload builders.
  - `frpc_mux.hxx`: 64-slot concurrent context multiplexer (`ctx = (seq << 16) | (slot << 6) | domainId`) supporting concurrent `INVOKE` calls alongside per-session reverse-tunnel (`init2`/`next2`) listeners and clean SSR/disconnect cancellation.
  - `sandbox.hxx` & `apps_std.hxx`: Read-only path sandbox serving `/vendor/dsp/cdsp/*`, `/dsp/cdsp/*`, and bare `.so` library lookups from `C:\ProgramData\spacewar-cdsp\` with strict path-traversal and Windows-reserved-name rejection.
  - `apps_mem.hxx`: Reverse-RPC dynamic DSP heap allocator (`apps_mem_request_map64` / `apps_mem_request_unmap64` + 32-bit variants) with per-session quota enforcement and leak-free `ReleaseAll()` teardown.
- **KMDF 1.31 Driver (`src/driver/EpiCdsp.sys`)**:
  - Binds to `ROOT\EPICDSP` (`EpiCdsp.inf`, `StartType = 3`, zero DSDT edits) with `AutoGuard` crash-loop protection.
  - Connects to `qcglink7325.sys` edge `"cdsp"`, channel `"fastrpcglink-apps-dsp"` via `EpiGlinkClient`.
  - Allocates a dedicated CDSP context bank (`CB25..CB37`) per `FILE_OBJECT` session, verifying `cdsp_smmu_guard` before any DMA, with optional `qcsmmu7325.sys` `Vcm*` Stage-1 mapping (`cdsp_smmu_vcm.hxx`) or `< 4 GiB` contiguous bypass mode.
  - Exposes `\\.\EpiCdsp` (`src/common/epicdsp_ioctl.h`) and cleans up (`INIT_RELEASE`, `apps_mem`, `MMAP`, CB release) in `EvtFileCleanup`.
  - Verified **0 floating-point instructions** via `dumpbin` and `llvm-objdump`.
- **User-mode Library & CLI (`src/userspace/`)**:
  - `libcdsprpc.dll` (ARM64, inbox-only `KERNEL32.dll` imports): ABI-compatible exports (`remote_handle64_open/invoke/close`, `remote_session_control(DSPRPC_CONTROL_UNSIGNED_MODULE)`, `rpcmem_alloc/free/to_fd`).
  - `epicdspctl.exe` (ARM64): `smmu`, `status`, `log`, `ping`, and `invoke` (signed/unsigned PD test harness).
- **Stage 2 MCDM NPU Miniport (`src/npu/`)**:
  - `EpiNpu.sys` (`EpiNpu.inf`, `Class=ComputeAccelerator`, `ROOT\EPINPU`, WDDM 2.6 `ComputeOnly = 1`, `DXCoreAttributes = DXCORE_HARDWARE_TYPE_ATTRIBUTE_NPU`, 2 execution nodes: Node 0 `Compute` + Node 1 `Copy`/Paging, 2-level CPU_VIRTUAL `GpuMmu`, 512 MiB Aperture shared memory segment, 0 floating-point instructions) + `epinpu_umd.dll`.
  - Exposes the Qualcomm Hexagon 770 NPU natively in Windows 11 Device Manager (**Neural processors**), `DXCore` (`DXCORE_HARDWARE_TYPE_ATTRIBUTE_NPU`), and **Windows 11 Task Manager → Performance → NPU** with live per-process utilization graphs synchronized to real `EpiCdsp` Hexagon execution (`epinpudemo.exe`).

## Runtime Firmware / Shell Provisioning

This repository contains **no proprietary Qualcomm firmware or DSP binaries**. At runtime, place your device's legally obtained CDSP shells and skels (matching your `cdsp.mdt` firmware build, e.g. `fastrpc_shell_3`, `fastrpc_shell_unsigned_3`, `libsysmonquery_skel.so`, or self-compiled Hexagon `.so` modules) into:

```text
C:\ProgramData\spacewar-cdsp\
```

## Live-Verified Results (Nothing Phone (1) / SM7325, `EpiCdsp v1.0.0.7`)

Verified on real Nothing Phone (1) silicon running Windows 11 ARM64 with retail-signed Hexagon CDSP firmware (`CDSP.HT.2.5-00884-LAHAINA-1` loaded via `ACPI\QCOM0AB0` / `qcpil` `PAS 18`):

- **Cold boot & coexistence**: `ACPI\QCOM0AB0` (`Status: OK`) and `ROOT\EPICDSP` (`EpiCdsp v1.0.0.7`) coexist cleanly with Touch (`FT3680`), Fingerprint (`SpacewarFpWbdi`), GNSS (`EpiGnss`), and NFC (`EpiNfc`).
- **Stage 0 SMMU guard (`epicdspctl smmu`)**: **13 / 13** CDSP context banks (`CB25..CB37`, `SMR[26..38] = 0x8420118x`, `SCTLR.M = 0`, `FSR = 0`) verified `SAFE`.
- **Stage 0 Root-PD (`epicdspctl ping`)**: `INIT_ATTACH` (`clientId=0x43440001`, `sid=0x1181`, `CB25`) + `adsp_default_listener` active + `remotectl_open("adsp_current_process")` -> **`dspResult=0`**.
- **Stage 1 Signed User-PD (`fastrpc_shell_3`)**:
  - `libsysmonquery_skel.so` loaded over `apps_std` reverse tunnel -> `INVOKE method=2` **`dspResult=0`**.
  - `libbenchmark_skel.so` (2.4 MiB) loaded over `apps_std` (4 MiB reply buffer) + `apps_mem` (`FASTRPC_RMID_INIT_MMAP` / `INIT_MUNMAP`) -> `benchmark_get_hvx_units` (`method=21`) returned **`512`** (4 × 128-byte HVX vector units on SM7325 Hexagon 770).
- **Stage 1 Unsigned User-PD (`fastrpc_shell_unsigned_3`, `FASTRPC_MODE_UNSIGNED_MODULE = 0x08`)**:
  - `INIT_CREATE_ATTR` succeeded cleanly, `adsp_default_listener` active, `remotectl_open("adsp_current_process")` -> `INVOKE method=0` **`dspResult=0`**.
- **User-mode ABI (`libcdsprpc.dll`)**: Live-verified `remote_handle64_open`, `remote_handle64_invoke` (`libsysmonquery_skel.so` -> `0`, `libbenchmark_skel.so` `get_hvx_units` -> `512`), `remote_handle64_close`, and `rpcmem_alloc`/`to_fd`/`free`.
- **Real Hexagon 770 HVX + HMX Compute Benchmarks (`libbenchmark_skel.so` over `libcdsprpc.dll`)**:
  - 256-bin HVX Histogram (`1024×1024` 1 MiB image × 50): **256/256 bit-exact match** vs CPU, **`336.1 µs`** (`3.12 GB/s`, **6.1× faster** than ARM64 CPU).
  - 11×11 HVX Box Filter (`1024×1024` × 20): **`536.8 µs`** (`1,953.4 MPix/s`).
  - HMX + 4×HVX AI Depthwise Convolution (`convdw_hmx_hvx`): **`262.7–272.4 µs/iter`** (~557 MHz live HMX tensor engine).
- **Stage 2 MCDM NPU (`EpiNpu v1.0.0.1`, `ROOT\COMPUTEACCELERATOR\0000`)**:
  - Device Manager **Neural processors** (`Class=ComputeAccelerator`): `Status: OK` (`CM_PROB_NONE`).
  - `DXCore` (`DXCORE_HARDWARE_TYPE_ATTRIBUTE_NPU`): `1` adapter (`Qualcomm Hexagon 770 NPU (EpiNpu)`, `WDDM=0x2600`, `nodes=2`, `SharedMem=3552 MiB`).
  - Live Task Manager / Windows Performance Counter (`\GPU Engine(*engtype_compute)\Utilization Percentage`): **`99.2%`** during `epinpudemo.exe load 6` (`21,800` HMX+HVX iterations, `5,725,871 µs` real DSP compute, `218/218` Node-0 MCDM submits OK, `0` drops/TDRs), returning cleanly to `0%` on idle.
- **Clean teardown & safety**: `sessions=0`, `usedCbMask=0x0000`, `inFlight=0`, `abandoned=0`, `appsMem=0 allocs (0 bytes)`, `0` floating-point instructions in both `EpiCdsp.sys` and `EpiNpu.sys` (`dumpbin` + `llvm-objdump`), `599/599` x64 ASan host checks passing, `InfVerif VALID`. (`EPICDSP_CREATE_USE_VCM` returns `STATUS_NOT_SUPPORTED` because `qcsmmu7325` `VcmActivate` on CDSP banks faults on SM7325; Stage-0/1 `< 4 GiB` contiguous bypass DMA with `cdsp_smmu_guard` is used instead.)

## Build & Verification

Requires EWDK (`10.0.28000.0`, default `H:`) and a test-signing certificate in `CurrentUser\My` (looked up dynamically at sign time, or pass `CERT=<thumbprint>`):

```cmd
tests\build_host_tests.cmd
src\driver\build_epicdsp.cmd
src\userspace\build_userspace.cmd
src\npu\build_epinpu.cmd
```

## Quick Usage

1. **Install Stage 1 (`EpiCdsp`):** `devcon install build\driver\EpiCdsp.inf ROOT\EPICDSP`
2. **Install Stage 2 (`EpiNpu` MCDM):** `devcon install build\npu\EpiNpu.inf ROOT\EPINPU`
3. **Stage 0 (Read-only SMMU + Root-PD Ping):**
   - `epicdspctl smmu` — confirms `13 / 13` CDSP context banks (`CB25..CB37`) `SAFE`.
   - `epicdspctl ping` — attaches Root-PD and runs `remotectl` echo test.
4. **Stage 1 (Signed & Unsigned User-PD Invoke):**
   - Provision `fastrpc_shell_3`, `fastrpc_shell_unsigned_3`, and target `.so` skels into `C:\ProgramData\spacewar-cdsp\`.
   - Signed PD: `epicdspctl invoke --uri "file:///libbenchmark_skel.so?benchmark_skel_handle_invoke&_modver=1.0&_dom=cdsp" --method 21 --out 4`.
   - Unsigned PD: `epicdspctl invoke --unsigned --uri "adsp_current_process" --method 0 --out 4`.
5. **Stage 2 (Windows 11 NPU / Task Manager live graph):**
   - `epinpudemo info` — verifies DXCore NPU adapter and `EpiNpu` KMD status.
   - `epinpudemo load 10` — runs live Hexagon 770 HMX+HVX compute while driving the Windows 11 Task Manager **NPU** graph.

// SPDX-License-Identifier: MIT
// Minimal ARM64 user-mode driver stub (epinpu_umd.dll) for EpiNpu.sys (MCDM ComputeAccelerator).
// Satisfies dxgkrnl's UserModeDriverName requirement (avoids Code 43 after DRIVERCAPS) while
// keeping Stage 2 strictly clean and lightweight. Full DirectML/QNN UMD belongs to Stage 3.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

extern "C" {

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }

HRESULT APIENTRY OpenAdapter10_2(void*) { return E_NOTIMPL; }

HRESULT APIENTRY OpenAdapter12(void*) { return E_NOTIMPL; }

}  // extern "C"

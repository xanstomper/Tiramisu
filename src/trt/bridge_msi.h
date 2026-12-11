// tiramisu/src/trt/bridge_msi.h
// Windows Installer (msi.dll) for the guest (bridge_msi.cpp).
//
// Brawlhalla's updater component imports msi.dll BY ORDINAL (telemetry:
// 24 distinct ordinals, all W variants). The module therefore registers
// both the named A/W exports and the "#N" ordinal aliases from Wine's
// dlls/msi/msi.spec.
//
// What is REAL here vs what honestly cannot run on Xbox:
//   - Records (MsiCreateRecord, MsiRecordSet/GetString/Integer,
//     MsiRecordGetFieldCount/ClearData/IsNull/DataSize/ReadStream,
//     MsiFormatRecord) are FULLY REAL in-process objects, ported from
//     Wine's dlls/msi/record.c + format.c (pinned commit d5fc2b8f6306).
//     FormatRecord implements the [N] field-substitution subset of the
//     MSI format grammar ([[ / ]] escapes, [Property] dropped with no
//     package); the full group/property grammar is NOT ported.
//   - MsiVerifyPackage / MsiOpenDatabase / MsiOpenPackage /
//     MsiGetSummaryInformation genuinely VALIDATE the file (OLE compound
//     magic + MSI CLSID). A non-MSI file gets ERROR_INSTALL_PACKAGE_INVALID;
//     a missing file gets ERROR_FILE_NOT_FOUND.
//   - There is NO installer service and NO MSI database engine on Xbox,
//     so install/configure/database/action calls return truthful errors
//     (ERROR_INSTALL_SERVICE_FAILURE / ERROR_UNKNOWN_PRODUCT /
//     INSTALLSTATE_UNKNOWN / ERROR_NO_MORE_ITEMS /
//     ERROR_CALL_NOT_IMPLEMENTED), never fake success.
//   - MsiEnableLog stores the log settings and returns ERROR_SUCCESS,
//     exactly as on Windows (the log is never written because no install
//     ever runs).
#ifndef TIRAMISU_BRIDGE_MSI_H
#define TIRAMISU_BRIDGE_MSI_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Register msi.dll as BUILTIN (records + honest installer errors).
int trt_bridge_register_msi(void);

// Test-only hooks (SysV, not guest ABI): inspect/clear the handle table.
// Returns the number of live MSI handles.
int trt_msi_test_live_handles(void);
void trt_msi_test_close_all(void);

#ifdef __cplusplus
}
#endif

#endif  // TIRAMISU_BRIDGE_MSI_H

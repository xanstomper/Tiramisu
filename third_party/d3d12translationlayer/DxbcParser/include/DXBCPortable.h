// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.
//
// TIRAMISU LOCAL CHANGE: upstream DxbcParser/src/BlobContainer.cpp includes
// <dxbcutils.h>, which pulls in DXBCUtils.h and the WDK-only
// d3d12TokenizedProgramFormat.hpp. BlobContainer only needs one helper from
// DXBCUtils.cpp; keep just that helper here so the parser is portable.
#pragma once

#include "pch.h"
#include "BlobContainer.h"

static inline UINT32 DXBCGetSizeAssumingValidPointer(const void* pDXBC)
{
    if (!pDXBC)
        return 0;
    return *(const UINT32*)((const BYTE*)pDXBC + DXBCSizeOffset);
}

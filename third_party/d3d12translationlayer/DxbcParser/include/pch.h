// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.
//
// TIRAMISU LOCAL CHANGE: upstream DxbcParser/include/pch.h only includes
// <d3d11_3.h>. This implementation keeps that on Windows and supplies the
// minimal fixed-width types on portable hosts (Linux offline gate) so the
// DXBC container parser builds on both targets.
#pragma once

#if defined(_WIN32)
#include <d3d11_3.h>
#else
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned int UINT;
typedef unsigned int UINT32;
typedef unsigned short UINT16;
typedef unsigned char BYTE;
typedef unsigned int DWORD;
typedef int BOOL;
typedef const char* LPCSTR;
typedef int32_t HRESULT;
typedef uintptr_t UINT_PTR;

#ifndef S_OK
#define S_OK ((HRESULT)0)
#endif
#ifndef S_FALSE
#define S_FALSE ((HRESULT)1)
#endif
#ifndef E_FAIL
#define E_FAIL ((HRESULT)0x80004005)
#endif
#ifndef E_OUTOFMEMORY
#define E_OUTOFMEMORY ((HRESULT)0x8007000E)
#endif
#endif

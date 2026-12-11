// tiramisu/src/trt/bridge_d3dx9_mesh.h
// D3DX9 mesh / skinning / X-file / animation family (bridge_d3dx9_mesh.cpp).
#ifndef TIRAMISU_BRIDGE_D3DX9_MESH_H
#define TIRAMISU_BRIDGE_D3DX9_MESH_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Build a real ID3DXMesh from caller vertex data (FVF layout) and 16-bit
// triangle indices. Used by the font worker for D3DXCreateText. Returns an
// HRESULT (0 on success); *out receives the ID3DXMesh* (refcount 1).
int trt_d3dx9_mesh_from_data(void* device, const void* verts,
                             unsigned vert_count, unsigned fvf,
                             const unsigned short* indices,
                             unsigned face_count, void** out);

#ifdef __cplusplus
}
#endif

#endif

#pragma once
#include "../src/trt/trt.h"
#include <cstdlib>
#include <cstdio>
#include <filesystem>

// Use a real guest drive. A stale DDS from another process must never
// satisfy a FromFile assertion after a failed SaveVolume call.
class D3dxFixture {
  char dir[64] = "/tmp/trt-d3dx-XXXXXX";
 public:
  D3dxFixture() {
    if (!mkdtemp(dir)) { perror("D3DX fixture"); std::exit(2); }
  }
  D3dxFixture(const D3dxFixture&) = delete;
  D3dxFixture& operator=(const D3dxFixture&) = delete;
  void mount() const { trt_vfs_mount("q:", dir); }
  std::filesystem::path file(const char* leaf) const {
    return std::filesystem::path(dir) / leaf;
  }
  ~D3dxFixture() {
    std::error_code err;
    std::filesystem::remove_all(dir, err);
    if (err) perror("D3DX fixture cleanup");
  }
};

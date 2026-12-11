// tiramisu/tests/test_fna3d_present_count.cpp
// Regression guard for the FNA present-counting fix: D3D11_SwapBuffers in
// the FNA3D D3D11 driver must report a successful host-adopted Present to
// the host telemetry counter (trt_telemetry_note_present), or FNA games
// present frames the counter never sees -- Celeste draws but presents
// stays 0, and a clean run can never be recognised.
//
// Why a source-level guard: the D3D11 driver is Windows-only (it needs
// d3d11.h/dxgi.h and the host swapchain), so its SwapBuffers cannot be
// unit-tested on the Linux gate host. This test parses the real driver
// source and asserts the invariant directly: the IDXGISwapChain_Present
// result is captured, and on success under hostAdopted the driver calls
// trt_telemetry_note_present. The counter half is covered by
// tests/test_d3d.cpp ("fna present hook increments the telemetry present
// counter"); without this test the counter half could pass while the
// driver never calls it -- that is the actual bug.
//
// Usage:
//   test_fna3d_present_count <path-to-FNA3D_Driver_D3D11.c> <path-to-FNA3D.h>
// Exit 0 on pass, 1 on failure (prints the offending evidence).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <fstream>
#include <sstream>

namespace {

bool read_file(const char* path, std::string& out) {
  std::ifstream in(path);
  if (!in) return false;
  std::ostringstream ss;
  ss << in.rdbuf();
  out = ss.str();
  return true;
}

// Extract the body of a function (from the opening '{' after the given
// signature marker to its matching '}'). Returns false if not found.
bool extract_function_body(const std::string& src, const std::string& sig,
                           std::string& body) {
  const size_t start = src.find(sig);
  if (start == std::string::npos) return false;
  const size_t brace = src.find('{', start);
  if (brace == std::string::npos) return false;
  int depth = 0;
  for (size_t i = brace; i < src.size(); ++i) {
    if (src[i] == '{') ++depth;
    if (src[i] == '}') {
      --depth;
      if (depth == 0) {
        body = src.substr(brace, i - brace + 1);
        return true;
      }
    }
  }
  return false;
}

int failures = 0;

void check(bool ok, const char* what) {
  std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) ++failures;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr,
                 "usage: %s <FNA3D_Driver_D3D11.c> <FNA3D.h>\n", argv[0]);
    return 2;
  }
  std::string driver, header;
  if (!read_file(argv[1], driver)) {
    std::fprintf(stderr, "cannot read %s\n", argv[1]);
    return 2;
  }
  if (!read_file(argv[2], header)) {
    std::fprintf(stderr, "cannot read %s\n", argv[2]);
    return 2;
  }

  // 1. SwapBuffers exists and presents through IDXGISwapChain_Present.
  // The marker must be the definition itself: the bare name also occurs
  // in the FrameTimeSample comment above it, and the extractor takes the
  // first match -- a comment match would extract the wrong function.
  std::string swap_body;
  const bool found_swap = extract_function_body(
      driver, "static void D3D11_SwapBuffers(", swap_body);
  check(found_swap, "D3D11_SwapBuffers exists");
  if (found_swap) {
    const size_t present_at =
        swap_body.find("IDXGISwapChain_Present(");
    check(present_at != std::string::npos,
          "SwapBuffers presents through IDXGISwapChain_Present");
    // 2. The Present result is captured (not discarded).
    check(swap_body.find("= IDXGISwapChain_Present(") != std::string::npos,
          "SwapBuffers captures the IDXGISwapChain_Present result");
    // 3. The note call exists, after the Present, on the success path.
    const size_t note_at =
        swap_body.find("trt_telemetry_note_present");
    check(note_at != std::string::npos,
          "SwapBuffers calls trt_telemetry_note_present");
    if (present_at != std::string::npos && note_at != std::string::npos) {
      check(note_at > present_at,
            "the note call comes after the Present, not before it");
      const std::string between =
          swap_body.substr(present_at, note_at - present_at);
      check(between.find("SUCCEEDED") != std::string::npos,
            "the note call is on the Present success path (SUCCEEDED)");
      check(between.find("hostAdopted") != std::string::npos,
            "the note call is gated on hostAdopted (console-only scope)");
    }
    // 4. No test present is ever counted: SwapBuffers only ever passes 0
    // or DXGI_PRESENT_ALLOW_TEARING, never DXGI_PRESENT_TEST.
    check(swap_body.find("DXGI_PRESENT_TEST") == std::string::npos,
          "SwapBuffers never presents with DXGI_PRESENT_TEST");
  }

  // 5. The host function is declared in FNA3D.h so the C driver can call
  // into the C++ bridge (same plumbing as FNA3D_D3D11_SetHostDevice).
  check(header.find("trt_telemetry_note_present") != std::string::npos,
        "FNA3D.h declares trt_telemetry_note_present");

  std::printf("%s\n", failures == 0 ? "test_fna3d_present_count: ALL PASS"
                                    : "test_fna3d_present_count: FAILURES");
  return failures == 0 ? 0 : 1;
}

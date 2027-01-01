// tiramisu/tests/test_cover_art.cpp
// Offline regression tests for the decoded artwork byte budget. Covers the
// issue #29 failure mode: a 1000+ title Steam library must not retain decoded
// card/hero/portrait pixels for every game.
#include "../src/host/cover_art_cache.h"

#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

using namespace longan;

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                 \
  do {                                                   \
    if (cond) {                                          \
      ++g_pass;                                          \
    } else {                                             \
      ++g_fail;                                          \
      printf("  FAIL: %s (line %d)\n", (msg), __LINE__); \
    }                                                    \
  } while (0)

struct slot {
  std::vector<uint8_t> bgra;
  uint64_t last_used = 0;
  std::string disk_path;
};

static void release_pixels(slot& entry) {
  std::vector<uint8_t>().swap(entry.bgra);
}

static void test_pixel_size_validation() {
  CHECK(cover_art_pixel_bytes(0, 10) == std::numeric_limits<size_t>::max(),
        "zero width is rejected");
  CHECK(cover_art_pixel_bytes(10, 0) == std::numeric_limits<size_t>::max(),
        "zero height is rejected");
  CHECK(cover_art_pixel_bytes(2, 3) == 24, "BGRA pixel size is width*height*4");
  CHECK(cover_art_pixel_bytes(std::numeric_limits<size_t>::max(), 2) ==
            std::numeric_limits<size_t>::max(),
        "pixel multiplication cannot wrap");
  const auto budget = cover_art_default_memory_budget();
  CHECK(budget.covers > 0 && budget.heroes > 0 && budget.portraits > 0,
        "every decoded-art category has a budget");
  CHECK(budget.covers <= 64ull * 1024 * 1024 &&
            budget.heroes <= 64ull * 1024 * 1024 &&
            budget.portraits <= 64ull * 1024 * 1024,
        "decoded-art budgets stay conservative");
}

static void test_large_library_trim() {
  const size_t entry_bytes = 512 * 1024;
  const size_t budget = 4 * 1024 * 1024;
  std::unordered_map<std::string, slot> cache;
  uint64_t clock = 0;
  for (int i = 0; i < 200; ++i) {
    const std::string key = "game" + std::to_string(i);
    auto& entry = cache[key];
    entry.bgra.assign(entry_bytes, static_cast<uint8_t>(i));
    entry.last_used = ++clock;
    entry.disk_path = "/covers/" + key + ".jpg";
    trim_cover_art_cache(cache, budget, key, release_pixels);
  }
  CHECK(cache.size() == 200, "eviction keeps entry metadata for disk reload");
  CHECK(cover_art_cache_bytes(cache) <= budget,
        "200-title cache stays inside the byte budget");
  CHECK(!cache["game199"].bgra.empty(), "newest decoded art is resident");
  CHECK(cache["game0"].bgra.empty(), "oldest decoded art is reclaimed");
  CHECK(cache["game0"].disk_path == "/covers/game0.jpg",
        "reclaimed art keeps its disk path for lazy reload");

  // A recently used title survives while an older resident is evicted.
  cache["game193"].last_used = ++clock;
  const std::string newest = "game200";
  auto& entry = cache[newest];
  entry.bgra.assign(entry_bytes, 200);
  entry.last_used = ++clock;
  trim_cover_art_cache(cache, budget, newest, release_pixels);
  CHECK(!cache[newest].bgra.empty() && !cache["game193"].bgra.empty(),
        "recently used and newly stored art survive");
  CHECK(cache["game192"].bgra.empty(),
        "the least-recently-used resident is evicted first");
  CHECK(cover_art_cache_bytes(cache) <= budget,
        "cache remains bounded after a touch and insert");
}

static void test_current_image_is_protected() {
  const size_t budget = 1024;
  std::unordered_map<std::string, slot> cache;
  auto& big = cache["big"];
  big.bgra.assign(budget + 1, 7);
  big.last_used = 1;
  trim_cover_art_cache(cache, budget, "big", release_pixels);
  CHECK(!big.bgra.empty(), "trim never evicts the image being stored");
  CHECK(cover_art_cache_bytes(cache) > budget,
        "an oversized current image is rejected by the caller, not trimmed");
}

int main() {
  test_pixel_size_validation();
  test_large_library_trim();
  test_current_image_is_protected();
  printf("test_cover_art: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}

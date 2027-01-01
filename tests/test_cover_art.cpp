// tiramisu/tests/test_cover_art.cpp
// Offline regression tests for the issue #29 failure mode: a 5,000-20,000
// title Steam library must not retain decoded card/hero/portrait/wordmark
// pixels for every game, must fetch only a viewport-sized window and must keep
// the pending artwork queue bounded.
#include "../src/host/cover_art_cache.h"

#include <algorithm>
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
  CHECK(budget.covers > 0 && budget.heroes > 0 && budget.portraits > 0 &&
            budget.wordmarks > 0,
        "every decoded-art category, including wordmarks, has a budget");
  CHECK(budget.covers <= 64ull * 1024 * 1024 &&
            budget.heroes <= 64ull * 1024 * 1024 &&
            budget.portraits <= 64ull * 1024 * 1024 &&
            budget.wordmarks <= 64ull * 1024 * 1024,
        "decoded-art budgets stay conservative");
  CHECK(budget.cache_entries > 0 && budget.cache_entries <= 65536,
        "metadata entries have a finite cap");
  CHECK(cover_art_total_memory_budget(budget) <=
            192ull * 1024 * 1024,
        "combined decoded-art budget stays well below the memory governor");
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

static void test_wordmark_budget_and_metadata_cap() {
  // The old loader kept at most eight logos with no byte budget. Exercise both
  // the wordmark byte budget and the metadata cap so the logo map cannot grow
  // with the library either.
  const size_t budget = 8 * 1024;
  const size_t max_entries = 16;
  std::unordered_map<std::string, slot> logos;
  uint64_t clock = 0;
  for (int i = 0; i < 500; ++i) {
    const std::string key = "logo" + std::to_string(i);
    auto& entry = logos[key];
    entry.bgra.assign(3 * 1024, static_cast<uint8_t>(i));
    entry.last_used = ++clock;
    entry.disk_path = "/covers/" + key + ".png";
    trim_cover_art_cache(logos, budget, key, release_pixels, max_entries);
  }
  CHECK(logos.size() <= max_entries,
        "wordmark metadata stays under its entry cap");
  CHECK(cover_art_cache_bytes(logos) <= budget,
        "wordmarks stay inside the byte budget");
  CHECK(!logos["logo499"].bgra.empty(), "newest logo is resident");
  CHECK(logos.find("logo0") == logos.end(),
        "old logo metadata is erased after the cap");
}

static void test_huge_library_all_categories() {
  // Regression for #29: 20,000 app entries with art in every category. Use
  // smaller budgets than production so the test is fast while exercising the
  // exact same trim paths.
  const int titles = 20000;
  cover_art_memory_budget budget;
  budget.covers = 64 * 1024;
  budget.heroes = 96 * 1024;
  budget.portraits = 64 * 1024;
  budget.wordmarks = 48 * 1024;
  budget.cache_entries = 2048;

  std::unordered_map<std::string, slot> covers, heroes, portraits, logos;
  uint64_t clock = 0;
  const auto add = [&](std::unordered_map<std::string, slot>& cache,
                       const std::string& key, size_t bytes, size_t limit,
                       uint8_t fill) {
    auto& entry = cache[key];
    entry.bgra.assign(bytes, fill);
    entry.last_used = ++clock;
    entry.disk_path = "/covers/" + key + ".jpg";
    trim_cover_art_cache(cache, limit, key, release_pixels,
                         budget.cache_entries);
  };

  for (int i = 0; i < titles; ++i) {
    const std::string key = "app_" + std::to_string(i);
    add(covers, key, 6 * 1024, budget.covers, static_cast<uint8_t>(i));
    add(heroes, key, 12 * 1024, budget.heroes, static_cast<uint8_t>(i + 1));
    add(portraits, key, 8 * 1024, budget.portraits,
        static_cast<uint8_t>(i + 2));
    add(logos, key, 4 * 1024, budget.wordmarks, static_cast<uint8_t>(i + 3));
  }

  CHECK(cover_art_cache_bytes(covers) <= budget.covers,
        "20k covers stay inside the cover byte budget");
  CHECK(cover_art_cache_bytes(heroes) <= budget.heroes,
        "20k heroes stay inside the hero byte budget");
  CHECK(cover_art_cache_bytes(portraits) <= budget.portraits,
        "20k portraits stay inside the portrait byte budget");
  CHECK(cover_art_cache_bytes(logos) <= budget.wordmarks,
        "20k wordmarks stay inside the logo byte budget");
  CHECK(covers.size() <= budget.cache_entries &&
            heroes.size() <= budget.cache_entries &&
            portraits.size() <= budget.cache_entries &&
            logos.size() <= budget.cache_entries,
        "20k titles do not retain metadata for every game");
  const size_t total_bytes = cover_art_cache_bytes(covers) +
                             cover_art_cache_bytes(heroes) +
                             cover_art_cache_bytes(portraits) +
                             cover_art_cache_bytes(logos);
  CHECK(total_bytes <= cover_art_total_memory_budget(budget),
        "total decoded bytes across all categories stay bounded");
  CHECK(!covers["app_19999"].bgra.empty() &&
            !heroes["app_19999"].bgra.empty() &&
            !portraits["app_19999"].bgra.empty() &&
            !logos["app_19999"].bgra.empty(),
        "the newest title remains resident in every category");
  CHECK(covers["app_0"].bgra.empty() && heroes["app_0"].bgra.empty() &&
            portraits["app_0"].bgra.empty() && logos["app_0"].bgra.empty(),
        "the oldest title's pixels are reclaimed in every category");
}

static void test_viewport_windowing() {
  const int total = 20000;
  bool contains_selected = true, in_bounds = true;
  int max_items = 0;
  for (int selected = 0; selected < total; ++selected) {
    const auto window = cover_art_paginated_window(
        selected, total, 5, 3, 1);
    if (!window.contains(selected, total)) contains_selected = false;
    if (window.first_item() < 0 || window.end_item(total) > total)
      in_bounds = false;
    max_items = std::max(max_items, window.item_count(total));
  }
  CHECK(contains_selected,
        "paginated library window always contains the selected title");
  CHECK(in_bounds, "paginated window never leaves the library range");
  CHECK(max_items <= (3 + 2) * 5,
        "library requests are capped at the visible rows plus one margin row");
  CHECK(cover_art_paginated_window(0, total, 5, 3, 1).first_item() == 0,
        "top of a huge library starts at the first row");
  CHECK(cover_art_paginated_window(total - 1, total, 5, 3, 1).end_item(total) ==
            total,
        "bottom of a huge library ends at the last title");

  const auto store =
      cover_art_paginated_window(total / 2, total, 1, 4, 1, true);
  CHECK(store.contains(total / 2, total),
        "centered store window contains the selected row");
  CHECK(store.item_count(total) <= 4 + 2,
        "store requests are capped at the visible rows plus one margin row");
  CHECK(cover_art_paginated_window(total - 1, total, 5, 1000, 1)
            .item_count(total) <= (cover_art_max_viewport_rows + 2) * 5,
        "an oversized visible-row count is clamped before fetching");
}

static void test_fetch_queue_is_bounded() {
  const size_t limit = cover_art_max_pending_jobs;
  cover_art_fetch_queue<int> queue(limit);
  size_t released = 0;
  for (int i = 0; i < 20000; ++i) {
    queue.push("job" + std::to_string(i), i,
               [&](const std::string&) { ++released; });
  }
  CHECK(queue.size() == limit,
        "pending fetch queue never exceeds its bound for 20k requests");
  CHECK(released == static_cast<size_t>(20000) - limit,
        "displaced jobs are reported so the UI can re-request them later");

  int job = 0;
  size_t popped = 0;
  while (queue.pop(nullptr, &job)) ++popped;
  CHECK(popped == limit, "the bounded queue still drains every accepted job");

  released = 0;
  for (size_t i = 0; i < limit; ++i) {
    queue.push("normal" + std::to_string(i), static_cast<int>(i),
               [&](const std::string&) { ++released; });
  }
  queue.push("urgent", 99, [&](const std::string&) { ++released; }, true, true);
  std::string key;
  CHECK(queue.size() == limit, "priority insertion keeps the queue bounded");
  CHECK(queue.pop(&key, &job) && key == "urgent" && job == 99,
        "priority work (wordmark/gallery) stays ahead of normal covers");

  queue.clear();
  released = 0;
  queue.push("logo-a", 1, [&](const std::string&) { ++released; }, true, true);
  queue.push("logo-b", 2, [&](const std::string&) { ++released; }, true, true);
  queue.push("cover", 3, [&](const std::string&) { ++released; });
  const size_t canceled = queue.cancel(
      [](const std::string&, const int& value) { return value < 3; },
      [&](const std::string&) { ++released; });
  CHECK(canceled == 2 && released == 2,
        "canceled wordmark work is reported and forgotten");
  CHECK(queue.size() == 1, "only the unaffected cover job remains");
}

static void test_request_guard_is_bounded() {
  cover_art_request_guard guard(cover_art_max_request_keys);
  for (int i = 0; i < 20000; ++i) {
    CHECK(guard.first_request("steam_" + std::to_string(i)),
          "each visible title is requested once");
  }
  CHECK(guard.size() <= cover_art_max_request_keys,
        "UI request keys stay bounded across 20k titles");
  CHECK(!guard.first_request("steam_19999"),
        "a title still in the request window is not requested twice");
  CHECK(guard.first_request("steam_0"),
        "a title evicted from the request window can be requested again");
}

static void test_legacy_capsule_card_detection() {
  CHECK(cover_art_is_legacy_capsule_card(616, 353),
        "a 616x353 Steam main capsule cached as a card is legacy");
  CHECK(!cover_art_is_legacy_capsule_card(460, 215),
        "the 460x215 header is the current card art");
  CHECK(!cover_art_is_legacy_capsule_card(300, 450),
        "a 600x900 portrait is not a legacy card");
  CHECK(!cover_art_is_legacy_capsule_card(1232, 706),
        "a larger image with the capsule aspect is left alone");
  CHECK(!cover_art_is_legacy_capsule_card(0, 0), "empty dimensions are not legacy");
}

int main() {
  test_pixel_size_validation();
  test_large_library_trim();
  test_current_image_is_protected();
  test_wordmark_budget_and_metadata_cap();
  test_huge_library_all_categories();
  test_viewport_windowing();
  test_fetch_queue_is_bounded();
  test_request_guard_is_bounded();
  test_legacy_capsule_card_detection();
  printf("test_cover_art: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}

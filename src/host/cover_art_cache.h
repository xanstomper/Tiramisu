// tiramisu/src/host/cover_art_cache.h
// Decoded-artwork residency limits shared by the cover-art loader and its
// offline tests. The loader stores premultiplied BGRA pixels for cards, heroes
// and portraits; without a byte budget a large Steam library keeps every title
// resident until the app runs out of memory.
#ifndef TIRAMISU_HOST_COVER_ART_CACHE_H
#define TIRAMISU_HOST_COVER_ART_CACHE_H

#include <cstddef>
#include <cstdint>
#include <limits>

namespace longan {

// Conservative decoded-pixel budgets for the 1080p dashboard. Visible cards,
// the selected hero and the current portrait row fit comfortably; off-screen
// artwork is evicted and reloaded from its cached file when it returns.
struct cover_art_memory_budget {
  size_t covers = 32ull * 1024 * 1024;
  size_t heroes = 48ull * 1024 * 1024;
  size_t portraits = 32ull * 1024 * 1024;
};

constexpr cover_art_memory_budget cover_art_default_memory_budget() {
  return {};
}

// Returns the byte size of one BGRA image, or SIZE_MAX when the dimensions
// cannot be represented safely.
constexpr size_t cover_art_pixel_bytes(size_t width, size_t height) {
  if (width == 0 || height == 0 ||
      width > std::numeric_limits<size_t>::max() / 4 / height)
    return std::numeric_limits<size_t>::max();
  return width * height * 4;
}

template <class Entries>
size_t cover_art_cache_bytes(const Entries& entries) {
  size_t total = 0;
  for (const auto& item : entries) total += item.second.bgra.size();
  return total;
}

// Reclaims least-recently-used decoded pixels until the cache fits the byte
// budget. `protected_key` is the image currently being stored/read and is
// never selected. Release must free the pixel buffer (for example by swapping
// it with an empty vector) but should leave the entry metadata in place so a
// later read can reload it from disk. Returns the remaining byte count.
template <class Entries, class Key, class Release>
size_t trim_cover_art_cache(Entries& entries, size_t budget_bytes,
                            const Key& protected_key, Release release) {
  size_t bytes = cover_art_cache_bytes(entries);
  while (bytes > budget_bytes) {
    auto victim = entries.end();
    for (auto it = entries.begin(); it != entries.end(); ++it) {
      if (it->first == protected_key || it->second.bgra.empty()) continue;
      if (victim == entries.end() ||
          it->second.last_used < victim->second.last_used)
        victim = it;
    }
    if (victim == entries.end()) break;
    bytes -= victim->second.bgra.size();
    release(victim->second);
  }
  return bytes;
}

} // namespace longan

#endif // TIRAMISU_HOST_COVER_ART_CACHE_H

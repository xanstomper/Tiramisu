// tiramisu/src/host/cover_art_cache.h
// Decoded-artwork residency limits and lazy fetch policies shared by the
// cover-art loader, the dashboard UI and their offline tests. The loader
// stores premultiplied BGRA pixels for cards, heroes, portraits and title
// logos; without byte budgets a large Steam library keeps every title
// resident until the app runs out of memory. Fetching is viewport-driven and
// the pending worker queue is bounded so scrolling 20,000 titles cannot
// allocate one job per title.
#ifndef TIRAMISU_HOST_COVER_ART_CACHE_H
#define TIRAMISU_HOST_COVER_ART_CACHE_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <string>
#include <unordered_set>
#include <utility>

namespace longan {

// Conservative decoded-pixel budgets for the 1080p dashboard. Visible cards,
// the selected hero, the current portrait row and the selected title logo fit
// comfortably; off-screen artwork is evicted and reloaded from its cached file
// when it returns. `cache_entries` also caps metadata (keys, dimensions and
// disk paths) so the maps cannot grow without bound in a 20,000-title library.
struct cover_art_memory_budget {
  size_t covers = 32ull * 1024 * 1024;
  size_t heroes = 48ull * 1024 * 1024;
  size_t portraits = 32ull * 1024 * 1024;
  size_t wordmarks = 16ull * 1024 * 1024;
  size_t cache_entries = 8192;
};

constexpr cover_art_memory_budget cover_art_default_memory_budget() {
  return {};
}

// Steam's 616x353 "main capsule" was the preferred library-card download
// before the shelf switched to the 460x215 header. A cache file of exactly
// that size under the covers directory is such a legacy download: on the
// wide shelf tile it is pillarboxed, and the tile shows darkened copies of
// the art in the side bars. Header art (460x215) fills the tile.
constexpr bool cover_art_is_legacy_capsule_card(unsigned w, unsigned h) {
  return w == 616 && h == 353;
}

constexpr size_t cover_art_total_memory_budget(
    const cover_art_memory_budget& budget) {
  return budget.covers + budget.heroes + budget.portraits + budget.wordmarks;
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
// later read can reload it from disk. When `max_entries` is non-zero, the
// least-recently-used metadata entries above that count are erased as well;
// pass zero to retain every metadata entry. Returns the remaining byte count.
template <class Entries, class Key, class Release>
size_t trim_cover_art_cache(Entries& entries, size_t budget_bytes,
                            const Key& protected_key, Release release,
                            size_t max_entries = 0) {
  if (max_entries > 0) {
    while (entries.size() > max_entries) {
      auto victim = entries.end();
      for (auto it = entries.begin(); it != entries.end(); ++it) {
        if (it->first == protected_key) continue;
        if (victim == entries.end() ||
            it->second.last_used < victim->second.last_used)
          victim = it;
      }
      if (victim == entries.end()) break;
      entries.erase(victim);
    }
  }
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

// A viewport is a page of grid rows. The caller requests only this window plus
// one margin row (for smooth scrolling); a 20,000-title library never enqueues
// the whole list.
struct cover_art_viewport_window {
  int first_row = 0;
  int rows = 0;
  int columns = 1;

  int first_item() const { return first_row * columns; }
  int end_item(int total_items) const {
    if (total_items <= 0) return 0;
    return std::min(total_items, (first_row + rows) * columns);
  }
  int item_count(int total_items) const {
    return std::max(0, end_item(total_items) - first_item());
  }
  bool contains(int item, int total_items) const {
    return item >= first_item() && item < end_item(total_items);
  }
};

// Hard cap on rows requested per frame, even if a caller passes an absurd
// visible-row count after a display-mode change.
constexpr int cover_art_max_viewport_rows = 24;

inline cover_art_viewport_window cover_art_paginated_window(
    int selected_item, int total_items, int columns, int visible_rows,
    int margin_rows = 1, bool center_selected = false) {
  cover_art_viewport_window window;
  if (total_items <= 0 || columns <= 0 || visible_rows <= 0) return window;
  visible_rows = std::min(visible_rows, cover_art_max_viewport_rows);
  margin_rows = std::max(0, margin_rows);
  const int total_rows = (total_items + columns - 1) / columns;
  const int selected = std::clamp(selected_item, 0, total_items - 1);
  const int selected_row = selected / columns;
  const int max_start = std::max(0, total_rows - visible_rows);
  const int page_start =
      std::clamp(center_selected ? selected_row - visible_rows / 2
                                 : selected_row - visible_rows + 1,
                 0, max_start);
  const int first = std::max(0, page_start - margin_rows);
  const int end =
      std::min(total_rows, page_start + visible_rows + margin_rows);
  window.first_row = first;
  window.rows = end - first;
  window.columns = columns;
  return window;
}

// Maximum number of fetch jobs waiting for the single artwork worker. The
// worker itself is network/decode bound, so a larger queue only wastes RAM.
constexpr size_t cover_art_max_pending_jobs = 64;
// Maximum recently requested UI keys remembered for deduplication. Off-screen
// titles fall out of this window and can be re-requested when they return.
constexpr size_t cover_art_max_request_keys = 256;

// Bounded pending queue. Normal cover fetches are appended; priority jobs
// (wordmarks, gallery, hero) go to the front. When full, the oldest normal job
// is displaced and `release` clears the caller's retry marker so the title can
// be requested again when it is still visible.
template <class Job>
class cover_art_fetch_queue {
 public:
  struct entry {
    std::string key;
    Job job;
    bool priority = false;
  };

  explicit cover_art_fetch_queue(size_t max_pending)
      : max_pending_(max_pending) {}

  size_t max_pending() const { return max_pending_; }
  size_t size() const { return jobs_.size(); }
  bool empty() const { return jobs_.empty(); }

  template <class Release>
  bool push(const std::string& key, Job job, Release release,
            bool priority = false, bool front = false) {
    if (max_pending_ == 0) return false;
    while (jobs_.size() >= max_pending_) {
      auto victim = pick_victim();
      if (victim == jobs_.end()) break;
      const std::string victim_key = victim->key;
      jobs_.erase(victim);
      if (!victim_key.empty()) release(victim_key);
    }
    if (front) {
      jobs_.push_front(entry{key, std::move(job), priority});
    } else {
      jobs_.push_back(entry{key, std::move(job), priority});
    }
    return true;
  }

  bool pop(std::string* key, Job* job) {
    if (jobs_.empty()) return false;
    if (key) *key = jobs_.front().key;
    if (job) *job = std::move(jobs_.front().job);
    jobs_.pop_front();
    return true;
  }

  // Removes matching jobs and invokes `release` for their non-empty keys.
  template <class Pred, class Release>
  size_t cancel(Pred pred, Release release) {
    size_t removed = 0;
    for (auto it = jobs_.begin(); it != jobs_.end();) {
      if (pred(it->key, it->job)) {
        const std::string key = it->key;
        it = jobs_.erase(it);
        if (!key.empty()) release(key);
        ++removed;
      } else {
        ++it;
      }
    }
    return removed;
  }

  void clear() { jobs_.clear(); }

 private:
  using deque_type = std::deque<entry>;

  deque_type::iterator pick_victim() {
    for (auto it = jobs_.begin(); it != jobs_.end(); ++it) {
      if (!it->priority) return it;
    }
    return jobs_.empty() ? jobs_.end() : jobs_.begin();
  }

  size_t max_pending_;
  deque_type jobs_;
};

// Tracks recently requested UI keys without retaining one entry per title in a
// huge library. `first_request` returns true only for a key not in the window.
class cover_art_request_guard {
 public:
  explicit cover_art_request_guard(size_t max_keys = cover_art_max_request_keys)
      : max_keys_(max_keys == 0 ? 1 : max_keys) {}

  bool first_request(const std::string& key) {
    if (key.empty()) return false;
    if (seen_.find(key) != seen_.end()) return false;
    seen_.insert(key);
    order_.push_back(key);
    while (order_.size() > max_keys_) {
      seen_.erase(order_.front());
      order_.pop_front();
    }
    return true;
  }

  size_t size() const { return order_.size(); }
  size_t max_size() const { return max_keys_; }

 private:
  size_t max_keys_;
  std::deque<std::string> order_;
  std::unordered_set<std::string> seen_;
};

} // namespace longan

#endif // TIRAMISU_HOST_COVER_ART_CACHE_H

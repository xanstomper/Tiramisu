// tiramisu/src/host/cover_art.h
// Real game cover art loader & automatic Steam CDN art fetcher for Xbox UWP.
#ifndef TIRAMISU_HOST_COVER_ART_H
#define TIRAMISU_HOST_COVER_ART_H

#include <cstddef>
#include <cstdint>
#include <list>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace longan {

// ---------------------------------------------------------------------------
// Cover-art admission policy (issue #29)
//
// Pure, host-independent memory/admission logic. Keeping it in the header
// (no WinRT, no DirectX) lets tests/test_cover_art_budget.cpp exercise the
// exact LRU/budget math the host uses, offline, on any compiler.
//
// A 1,200+ title Steam library used to enqueue every title at startup and
// keep every decoded bitmap forever, so host memory grew without bound until
// the process died around a deterministic point in the alphabetical scan.
// These budgets make the caches bounded by construction: 128 MB decoded,
// 64 MB encoded in flight, at most 256 cached entries, and only the visible
// rows plus a small lookahead are ever fetched.
// ---------------------------------------------------------------------------
namespace cover_policy {

// Hard decoded-bitmap budget shared by card / hero / portrait caches.
constexpr uint64_t kDecodedBudgetBytes = 128ull << 20;  // 128 MB
// Hard budget for encoded image bytes held while downloading/decoding.
constexpr uint64_t kEncodedBudgetBytes = 64ull << 20;   // 64 MB
// Explicit upper bound on cached decoded entries across all art caches.
constexpr size_t kMaxCacheEntries = 256;
// Rows queued ahead of (and behind) the visible window. Bounds prefetch work
// per frame so a large library never floods the worker queue.
constexpr size_t kPrefetchLookahead = 24;
// Reject a single decode larger than this before allocating: one 4K image
// must not eat the whole budget or spike the 5 GB guest/host allocation.
[[maybe_unused]] constexpr uint64_t kMaxEntryDecodedBytes = 32ull << 20;  // 32 MB

enum class verdict {
  admitted,            // inserted (possibly after evicting LRU entries)
  duplicate,           // key already cached
  skipped_entry_cap,   // entry cap configured to zero
  skipped_byte_budget, // entry larger than the whole byte budget
  skipped_oversize     // decoded or encoded size exceeds its budget
};

struct decision {
  verdict v = verdict::admitted;
  const char* reason = "";
  bool ok() const { return v == verdict::admitted; }
};

struct gate_config {
  uint64_t decoded_bytes = kDecodedBudgetBytes;
  uint64_t encoded_bytes = kEncodedBudgetBytes;
  size_t max_entries = kMaxCacheEntries;
};

// Fixed-budget LRU gate over (key -> decoded, encoded) costs. Every submit()
// returns a decision that always carries a non-empty reason when it did not
// admit, so callers can log exactly why an entry was skipped.
class byte_gate {
 public:
  explicit byte_gate(gate_config cfg = gate_config()) : cfg_(cfg) {}

  decision submit(const std::string& key, uint64_t decoded, uint64_t encoded) {
    if (key.empty()) return {verdict::skipped_byte_budget, "empty key"};
    if (entries_.count(key)) {
      touch(key);
      return {verdict::duplicate, "already cached"};
    }
    if (decoded > cfg_.decoded_bytes || encoded > cfg_.encoded_bytes)
      return {verdict::skipped_oversize, "entry exceeds budget"};
    if (cfg_.max_entries == 0)
      return {verdict::skipped_entry_cap, "entry cap is zero"};
    evict_until_fit(decoded, encoded);
    node n;
    n.decoded = decoded;
    n.encoded = encoded;
    n.stamp = ++clock_;
    order_.push_front(key);
    entries_.emplace(key, n);
    decoded_ += decoded;
    encoded_ += encoded;
    return {verdict::admitted, ""};
  }

  void touch(const std::string& key) {
    auto it = entries_.find(key);
    if (it == entries_.end()) return;
    it->second.stamp = ++clock_;
    for (auto lit = order_.begin(); lit != order_.end(); ++lit) {
      if (*lit == key) {
        order_.erase(lit);
        break;
      }
    }
    order_.push_front(key);
  }

  bool contains(const std::string& key) const { return entries_.count(key) != 0; }
  void clear() {
    entries_.clear();
    order_.clear();
    decoded_ = 0;
    encoded_ = 0;
  }

  uint64_t decoded_used() const { return decoded_; }
  uint64_t encoded_used() const { return encoded_; }
  size_t size() const { return entries_.size(); }

 private:
  struct node {
    uint64_t decoded = 0;
    uint64_t encoded = 0;
    uint64_t stamp = 0;
  };

  void evict_one() {
    if (order_.empty()) return;
    auto it = entries_.find(order_.back());
    if (it != entries_.end()) {
      decoded_ -= it->second.decoded;
      encoded_ -= it->second.encoded;
      entries_.erase(it);
    }
    order_.pop_back();
  }

  void evict_until_fit(uint64_t decoded, uint64_t encoded) {
    while (!entries_.empty() &&
           (entries_.size() + 1 > cfg_.max_entries ||
            decoded_ + decoded > cfg_.decoded_bytes ||
            encoded_ + encoded > cfg_.encoded_bytes)) {
      evict_one();
    }
  }

  gate_config cfg_;
  std::unordered_map<std::string, node> entries_;
  std::list<std::string> order_;  // front = most recently used
  uint64_t decoded_ = 0;
  uint64_t encoded_ = 0;
  uint64_t clock_ = 0;
};

// Inclusive-exclusive [lo, hi) index span covering the visible rows plus
// lookahead rows after them, clamped to [0, total]. Used to decide which
// library rows may prefetch; rows outside the span stay deferred.
constexpr std::pair<size_t, size_t> prefetch_span(size_t total, size_t first_visible,
                                                 size_t visible_count,
                                                 size_t lookahead = kPrefetchLookahead) {
  if (total == 0 || visible_count == 0) return {0, 0};
  if (first_visible >= total) return {total, total};
  size_t hi = first_visible + visible_count + lookahead;
  if (hi > total) hi = total;
  return {first_visible, hi};
}

}  // namespace cover_policy

// Initialize cover art cache under <state_dir>\\covers.
void cover_art_init(const std::string& state_dir);

// Request cover art for a game (checks local disk first, otherwise fetches
// Steam header art in background without blocking the UI).
void cover_art_request(const std::string& game_name,
                       const std::string& game_dir, uint32_t steam_appid);

// Request Steam portrait capsule art (keyed e.g. "steam_portrait_<appid>").
void cover_art_request_portrait(const std::string& key, uint32_t steam_appid);

// Save custom uploaded cover bytes (JPEG/PNG) to disk and decode immediately.
bool cover_art_save_bytes(const std::string& game_name, const uint8_t* data,
                          size_t len);

// Get decoded premultiplied BGRA pixels for Direct2D upload (card cover art).
// Returns true if pixels are ready; out_version increments on updates.
bool cover_art_get_bgra(const std::string& game_name,
                        std::vector<uint8_t>* out_bgra, unsigned* out_w,
                        unsigned* out_h, uint64_t* out_version);

// Get decoded premultiplied BGRA pixels for Steam portrait capsule art.
bool cover_art_get_portrait_bgra(const std::string& key,
                                 std::vector<uint8_t>* out_bgra,
                                 unsigned* out_w, unsigned* out_h,
                                 uint64_t* out_version);

// Get decoded premultiplied BGRA pixels for the high-res widescreen Hero banner
// (1920px Steam library_hero / 1080p key art; falls back to card art if absent).
bool cover_art_get_hero_bgra(const std::string& game_name,
                             std::vector<uint8_t>* out_bgra, unsigned* out_w,
                             unsigned* out_h, uint64_t* out_version);

// Transparent title logo, if available. No fallback to opaque cover art.
// On-demand Steam gallery. One title and at most four thumbnails are retained.
void cover_art_request_gallery(uint32_t appid);
int cover_art_gallery_size(uint32_t appid);
bool cover_art_gallery_frame(const std::string& slot, std::vector<uint8_t>* bgra,
                             unsigned* w, unsigned* h, uint64_t* version);
uint32_t cover_art_appid(const std::string& game_name);
void cover_art_request_wordmark(const std::string& game_name);
bool cover_art_get_wordmark_bgra(const std::string& game_name,
                             std::vector<uint8_t>* out_bgra, unsigned* out_w,
                             unsigned* out_h, uint64_t* out_version);

// Return cached cover file path on disk (for serving via webxfer /api/cover).
std::string cover_art_disk_path(const std::string& game_name);

// Clear in-memory queue/cache so cover_art_request re-fetches missing art.
void cover_art_reset_queue();

// Stop all queued and in-flight art work immediately and free cached pixels.
// Safe from any thread; called on foreground loss / sheet close so a large
// library cannot keep decoding after the UI is gone.
void cover_art_cancel_all();

// Foreground lifecycle hook: leaving the foreground cancels art work.
void cover_art_set_foreground(bool foreground);

} // namespace longan

#endif // TIRAMISU_HOST_COVER_ART_H

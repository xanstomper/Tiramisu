// tiramisu/src/host/record_fmp4.h
// Minimal fragmented-MP4 (fMP4) writer for the live H.264 stream (issue #16,
// slice 1). PURE LOGIC: no Media Foundation, no D3D, no sockets, so the box
// structure is unit-testable offline (tests/test_record.cpp parses it back).
//
// Layout produced:
//   ftyp + moov (mvhd, trak/tkhd, mdia/mdhd+hdlr, minf/vmhd+dinf+stbl with
//   stsd/avc1/avcC and empty stts/stsc/stsz/stco, mvex/mehd+trex)
//   then one moof+mdat per fragment, each fragment starting on a keyframe or
//   closing after ~1 s of samples.
// Slice 2 adds an optional second track (audio): moov gains a trak with
// mdhd timescale 48,000, hdlr "soun", minf/smhd, stsd/mp4a+esds carrying
// the AAC AudioSpecificConfig, and a second trex. Each fragment then carries
// a second traf (track_ID 2) whose samples are the AAC frames whose time
// falls inside the fragment's video window, and the mdat holds the video
// payload followed by the audio payload.
//
// The byte stream is what a browser <video> element fed through Media Source
// Extensions plays, and what an OBS browser source records.
#ifndef TIRAMISU_RECORD_FMP4_H
#define TIRAMISU_RECORD_FMP4_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace longan {

// Track configuration. timescale 10,000,000 matches the 100 ns capture clock,
// so fragment decode times are exact present timestamps with no rounding.
// The audio track (slice 2) uses its own timescale, the AAC sample rate
// (48,000), and its decode times are AAC sample counts on the same base as
// the video decode times, so the player aligns the two tracks.
struct fmp4_config {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t timescale = 10000000;  // 100 ns units
  uint32_t bitrate_bps = 12000000;
  std::vector<uint8_t> sps;  // one NAL unit, NAL header included
  std::vector<uint8_t> pps;
  // --- audio track (slice 2): present only when has_audio -----------------
  bool has_audio = false;
  uint32_t audio_timescale = 48000;  // AAC sample rate
  uint32_t audio_channels = 2;
  uint32_t audio_bitrate_bps = 128000;
  std::vector<uint8_t> audio_config;  // AudioSpecificConfig, e.g. {0x11, 0x90}
};

// --- AAC helpers (slice 2) -------------------------------------------------

// Build the 2-byte AudioSpecificConfig for an AAC stream: profile (2 = AAC
// LC), sample rate, channel count. Returns false for an unsupported rate
// (the table covers the rates the MF AAC encoder can be configured for).
bool fmp4_aac_config(uint32_t profile, uint32_t sample_rate,
                     uint32_t channels, std::vector<uint8_t>* out);

// "mp4a.40.2" for AAC LC (object type 2), "" when the config is not 2 bytes.
std::string fmp4_audio_codec_string(const std::vector<uint8_t>& config);

// 100 ns clock <-> AAC sample counts, rounded to the nearest sample. The
// mixer submits 10 ms PCM chunks (480 samples at 48 kHz), so the conversion
// is exact at chunk boundaries and at most half a sample off anywhere else.
uint64_t fmp4_100ns_to_samples(uint64_t t_100ns, uint32_t sample_rate);
uint64_t fmp4_samples_to_100ns(uint64_t samples, uint32_t sample_rate);

// --- Annex B helpers (the MF H.264 encoder emits Annex B access units) -----

// Rewrite one Annex B access unit as an MP4 sample: every 00 00 01 / 00 00 00 01
// start code becomes a 4-byte big-endian NAL length. Returns false when the
// input carries no start code (nothing was written to *out).
bool fmp4_annexb_to_sample(const uint8_t* data, size_t len,
                           std::vector<uint8_t>* out);

// True when the access unit holds an IDR slice (NAL type 5): the sample can
// start a fragment. Pure NAL scan, never decodes anything.
bool fmp4_annexb_has_idr(const uint8_t* data, size_t len);

// Pull the first SPS (type 7) and PPS (type 8) NAL units out of an Annex B
// stream such as MF_MT_MPEG_SEQUENCE_HEADER. NAL headers are kept, so the
// vectors are exactly what avcC carries. Returns false when either is absent.
bool fmp4_annexb_split_ps(const uint8_t* data, size_t len,
                          std::vector<uint8_t>* sps,
                          std::vector<uint8_t>* pps);

class fmp4_writer {
 public:
  // Build ftyp + moov. Fails when the SPS/PPS or the frame size is missing:
  // an avcC without parameter sets is not a playable init segment.
  bool init(const fmp4_config& cfg);
  bool inited() const { return inited_; }

  // ftyp + moov, the bytes a client appends before any fragment.
  const std::string& init_segment() const { return init_; }

  // "avc1.640028" from the SPS profile/compat/level bytes, "" before init().
  // The MSE viewer page asks the host for this string before creating its
  // SourceBuffer, so it is derived from the real parameter sets, not assumed.
  std::string codec_string() const;

  uint32_t width() const { return cfg_.width; }
  uint32_t height() const { return cfg_.height; }
  uint32_t timescale() const { return cfg_.timescale; }

  // Buffer one encoded sample (already in MP4 form, see fmp4_annexb_to_sample).
  // dts is in the track timescale. Returns true and fills *fragment when this
  // sample closed a run: a keyframe arrived after buffered samples, or the
  // buffered run reached ~1 s. A non-keyframe submitted while nothing is
  // buffered is refused (a fragment may only start on a keyframe).
  bool add_sample(const uint8_t* sample, size_t len, uint64_t dts,
                  uint32_t duration, bool keyframe, std::string* fragment);

  // Buffer one encoded AAC sample (raw AAC frame, no ADTS header). dts and
  // duration are in the AUDIO timescale (48,000) and on the same base as the
  // video dts, so the player aligns the tracks. Audio never closes a
  // fragment on its own: fragments are video-driven, and the audio samples
  // whose time falls inside a fragment's video window ride in that
  // fragment's second traf. Returns false when the writer is not inited or
  // has no audio track. An audio sample submitted before init (or before any
  // video) is refused, never silently dropped into the wrong fragment.
  bool add_audio_sample(const uint8_t* sample, size_t len, uint64_t dts,
                        uint32_t duration);

  // Close the buffered run whatever its length (recorder stop, final flush).
  // The final fragment carries every audio sample still buffered, even ones
  // past the last video sample, so the tail of the audio is not lost.
  bool flush(std::string* fragment);

  size_t pending_samples() const { return pending_data_.size(); }
  size_t pending_audio_samples() const { return audio_pending_data_.size(); }
  bool has_audio() const { return cfg_.has_audio; }
  uint32_t audio_timescale() const { return cfg_.audio_timescale; }

  // "mp4a.40.2" once init() built an audio track, "" without one.
  std::string audio_codec_string() const;

 private:
  // Build one moof+mdat from the buffered video run. final_flush takes every
  // audio sample still buffered (recorder stop); otherwise only the audio
  // samples whose time falls inside the video window are included, and
  // *audio_used reports how many were consumed.
  bool build_fragment(std::string* out, bool final_flush, size_t* audio_used);
  bool flush_internal(std::string* fragment, bool final_flush);

  fmp4_config cfg_;
  std::string init_;
  std::vector<std::vector<uint8_t>> pending_data_;
  std::vector<uint64_t> pending_dts_;
  std::vector<uint32_t> pending_duration_;
  std::vector<bool> pending_key_;
  // Audio samples buffered for the fragment currently being built. Their dts
  // is in the audio timescale; the 100 ns time of a sample is
  // fmp4_samples_to_100ns(dts, audio_timescale).
  std::vector<std::vector<uint8_t>> audio_pending_data_;
  std::vector<uint64_t> audio_pending_dts_;
  std::vector<uint32_t> audio_pending_duration_;
  uint32_t sequence_ = 0;
  bool inited_ = false;
};

}  // namespace longan

#endif  // TIRAMISU_RECORD_FMP4_H

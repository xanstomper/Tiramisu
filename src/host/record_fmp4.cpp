// tiramisu/src/host/record_fmp4.cpp
// Minimal fragmented-MP4 writer + Annex B helpers (pure logic).
#include "record_fmp4.h"

#include <cstdio>
#include <cstring>

namespace longan {
namespace {

void put8(std::string& s, uint32_t v) {
  s.push_back(static_cast<char>(v & 0xFFu));
}
void put16(std::string& s, uint32_t v) {
  put8(s, v >> 8);
  put8(s, v);
}
void put24(std::string& s, uint32_t v) {
  put8(s, v >> 16);
  put8(s, v >> 8);
  put8(s, v);
}
void put32(std::string& s, uint32_t v) {
  put8(s, v >> 24);
  put8(s, v >> 16);
  put8(s, v >> 8);
  put8(s, v);
}
void put64(std::string& s, uint64_t v) {
  put32(s, static_cast<uint32_t>(v >> 32));
  put32(s, static_cast<uint32_t>(v));
}
void put_tag(std::string& s, const char* tag) { s.append(tag, 4); }

uint32_t read32(const std::string& s, size_t at) {
  return (static_cast<uint32_t>(static_cast<uint8_t>(s[at])) << 24) |
         (static_cast<uint32_t>(static_cast<uint8_t>(s[at + 1])) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(s[at + 2])) << 8) |
         static_cast<uint32_t>(static_cast<uint8_t>(s[at + 3]));
}

// Offset of the first box of `type` in [begin, end), std::string::npos if any.
// Only the containers this writer emits are walked (moof > traf > ...).
size_t find_box(const std::string& s, size_t begin, size_t end,
                const char* type) {
  size_t p = begin;
  while (p + 8 <= end) {
    const uint32_t size = read32(s, p);
    if (size < 8 || p + size > end) break;
    if (std::memcmp(s.data() + p + 4, type, 4) == 0) return p;
    p += size;
  }
  return std::string::npos;
}

// MP4 box: 4-byte size (header included) + 4-byte type + body.
void box(std::string& out, const char* type, const std::string& body) {
  put32(out, static_cast<uint32_t>(8 + body.size()));
  put_tag(out, type);
  out += body;
}

// Full box: version byte + 24-bit flags precede the body.
void full_box(std::string& out, const char* type, uint8_t version,
              uint32_t flags, const std::string& body) {
  std::string b;
  put8(b, version);
  put24(b, flags & 0xFFFFFFu);
  b += body;
  box(out, type, b);
}

void put_matrix(std::string& s) {
  put32(s, 0x00010000u);  // a
  put32(s, 0);            // b
  put32(s, 0);            // u
  put32(s, 0);            // c
  put32(s, 0x00010000u);  // d
  put32(s, 0);            // v
  put32(s, 0);            // x
  put32(s, 0);            // y
  put32(s, 0x40000000u);  // w
}

// One NAL unit's extent inside an Annex B buffer.
struct nal {
  size_t offset;  // first byte after the start code
  size_t size;
};

// Collect the NAL units of an Annex B buffer. Returns the count, or 0 when the
// buffer does not begin with a start code (not Annex B at all).
//
// Both start-code lengths occur in the wild: the H.264 encoder emits
// 00 00 00 01 (a 4-byte code is a leading_zero_8bits followed by 00 00 01),
// and SPS/PPS blobs may carry either. A zero byte that belongs to the next
// start code is not part of the slice, so it is trimmed off the NAL's tail.
size_t split_nals(const uint8_t* data, size_t len, std::vector<nal>* out) {
  out->clear();
  // The first start code may be preceded by its leading zero byte.
  size_t first = len;
  for (size_t p = 0; p + 3 <= len && p < 4; ++p) {
    if (data[p] == 0 && data[p + 1] == 0 && data[p + 2] == 1) {
      first = p;
      break;
    }
  }
  if (first == len) return 0;  // no start code: not Annex B
  size_t pos = first;
  while (pos + 3 <= len) {
    if (data[pos] == 0 && data[pos + 1] == 0 && data[pos + 2] == 1) {
      const size_t start = pos + 3;
      size_t next = len;
      for (size_t p = start; p + 3 <= len; ++p) {
        if (data[p] == 0 && data[p + 1] == 0 && data[p + 2] == 1) {
          next = p;
          break;
        }
      }
      size_t end = next;
      if (next < len && end > start && data[end - 1] == 0) --end;
      if (end > start) out->push_back({start, end - start});
      pos = next;
      continue;
    }
    ++pos;
  }
  return out->size();
}

}  // namespace

bool fmp4_annexb_to_sample(const uint8_t* data, size_t len,
                           std::vector<uint8_t>* out) {
  if (!data || !len || !out) return false;
  std::vector<nal> nals;
  if (split_nals(data, len, &nals) == 0) return false;
  out->clear();
  out->reserve(len + nals.size() * 2);
  for (const nal& n : nals) {
    const uint32_t size = static_cast<uint32_t>(n.size);
    out->push_back(static_cast<uint8_t>(size >> 24));
    out->push_back(static_cast<uint8_t>(size >> 16));
    out->push_back(static_cast<uint8_t>(size >> 8));
    out->push_back(static_cast<uint8_t>(size));
    out->insert(out->end(), data + n.offset, data + n.offset + n.size);
  }
  return !out->empty();
}

bool fmp4_annexb_has_idr(const uint8_t* data, size_t len) {
  if (!data || !len) return false;
  std::vector<nal> nals;
  if (split_nals(data, len, &nals) == 0) return false;
  for (const nal& n : nals) {
    // NAL header: forbidden_zero_bit | nal_ref_idc | nal_unit_type
    if ((data[n.offset] & 0x1Fu) == 5) return true;
  }
  return false;
}

bool fmp4_annexb_split_ps(const uint8_t* data, size_t len,
                          std::vector<uint8_t>* sps,
                          std::vector<uint8_t>* pps) {
  if (!data || !len || !sps || !pps) return false;
  std::vector<nal> nals;
  if (split_nals(data, len, &nals) == 0) return false;
  bool have_sps = false, have_pps = false;
  for (const nal& n : nals) {
    const uint8_t type = data[n.offset] & 0x1Fu;
    if (type == 7 && !have_sps) {
      sps->assign(data + n.offset, data + n.offset + n.size);
      have_sps = true;
    } else if (type == 8 && !have_pps) {
      pps->assign(data + n.offset, data + n.offset + n.size);
      have_pps = true;
    }
  }
  return have_sps && have_pps;
}

bool fmp4_aac_config(uint32_t profile, uint32_t sample_rate,
                     uint32_t channels, std::vector<uint8_t>* out) {
  if (!out) return false;
  // Sampling frequency index table (ISO/IEC 14496-3).
  static const uint32_t k_rates[] = {96000, 88200, 64000, 48000, 44100,
                                     32000, 24000, 22050, 16000, 12000,
                                     11025, 8000,  7350};
  int freq_index = -1;
  for (size_t i = 0; i < sizeof(k_rates) / sizeof(k_rates[0]); ++i) {
    if (k_rates[i] == sample_rate) {
      freq_index = static_cast<int>(i);
      break;
    }
  }
  if (profile == 0 || profile > 31 || freq_index < 0 || channels == 0 ||
      channels > 7)
    return false;
  // 16 bits: [audioObjectType 5][samplingFrequencyIndex 4]
  //          [channelConfiguration 4][GASpecificConfig 3 = 0].
  const uint16_t bits = static_cast<uint16_t>(
      ((profile & 0x1Fu) << 11) | ((freq_index & 0xFu) << 7) |
      ((channels & 0xFu) << 3));
  out->assign({static_cast<uint8_t>(bits >> 8),
               static_cast<uint8_t>(bits & 0xFFu)});
  return true;
}

std::string fmp4_audio_codec_string(const std::vector<uint8_t>& config) {
  if (config.size() != 2) return std::string();
  const uint32_t object_type = (config[0] >> 3) & 0x1Fu;
  if (!object_type) return std::string();
  char buf[16];
  snprintf(buf, sizeof(buf), "mp4a.40.%u", object_type);
  return std::string(buf);
}

uint64_t fmp4_100ns_to_samples(uint64_t t_100ns, uint32_t sample_rate) {
  if (!sample_rate) return 0;
  // Round to nearest: (t * rate + 5,000,000) / 10,000,000.
  return (t_100ns * sample_rate + 5000000ull) / 10000000ull;
}

uint64_t fmp4_samples_to_100ns(uint64_t samples, uint32_t sample_rate) {
  if (!sample_rate) return 0;
  return (samples * 10000000ull + sample_rate / 2) / sample_rate;
}

bool fmp4_writer::init(const fmp4_config& cfg) {
  inited_ = false;
  init_.clear();
  cfg_ = cfg;
  if (!cfg.width || !cfg.height) return false;
  if (!cfg.timescale) cfg_.timescale = 10000000;
  if (cfg.sps.size() < 4 || cfg.sps.size() > 255) return false;
  if (cfg.pps.empty() || cfg.pps.size() > 255) return false;
  // An audio track without its decoder config is not a playable track.
  if (cfg.has_audio) {
    if (!cfg.audio_timescale || !cfg.audio_channels ||
        cfg.audio_config.size() != 2)
      return false;
  }

  std::string ftyp;
  put_tag(ftyp, "isom");
  put32(ftyp, 512);      // minor version
  put_tag(ftyp, "isom");  // compatible brands: iso base, iso6 (fragmented),
  put_tag(ftyp, "iso6");  // avc1, mp41 -- the set browsers accept
  put_tag(ftyp, "avc1");
  put_tag(ftyp, "mp41");
  std::string out;
  box(out, "ftyp", ftyp);

  std::string moov;

  std::string mvhd;
  put32(mvhd, 0);                 // creation_time
  put32(mvhd, 0);                 // modification_time
  put32(mvhd, cfg_.timescale);    // timescale
  put32(mvhd, 0);                 // duration (fragmented: unknown)
  put32(mvhd, 0x00010000u);       // rate 1.0
  put16(mvhd, 0x0100);            // volume 1.0
  put16(mvhd, 0);                 // reserved
  put32(mvhd, 0);                 // reserved
  put32(mvhd, 0);                 // reserved
  put_matrix(mvhd);
  for (int i = 0; i < 6; ++i) put32(mvhd, 0);  // pre_defined
  put32(mvhd, cfg_.has_audio ? 3 : 2);  // next_track_ID
  full_box(moov, "mvhd", 0, 0, mvhd);

  std::string tkhd;
  put32(tkhd, 0);                 // creation_time
  put32(tkhd, 0);                 // modification_time
  put32(tkhd, 1);                 // track_ID
  put32(tkhd, 0);                 // reserved
  put32(tkhd, 0);                 // duration
  put32(tkhd, 0);                 // reserved
  put32(tkhd, 0);                 // reserved
  put16(tkhd, 0);                 // layer
  put16(tkhd, 0);                 // alternate_group
  put16(tkhd, 0);                 // volume (video: 0)
  put16(tkhd, 0);                 // reserved
  put_matrix(tkhd);
  put32(tkhd, cfg_.width << 16);  // width, 16.16 fixed point
  put32(tkhd, cfg_.height << 16);

  std::string mdhd;
  put32(mdhd, 0);                 // creation_time
  put32(mdhd, 0);                 // modification_time
  put32(mdhd, cfg_.timescale);
  put32(mdhd, 0);                 // duration
  put16(mdhd, 0x55C4);            // language 'und'
  put16(mdhd, 0);                 // pre_defined

  std::string hdlr;
  put32(hdlr, 0);                 // pre_defined
  put_tag(hdlr, "vide");          // handler_type
  put32(hdlr, 0);                 // reserved
  put32(hdlr, 0);
  put32(hdlr, 0);
  hdlr.append("VideoHandler", 12);
  put8(hdlr, 0);                  // name, NUL terminated

  std::string vmhd;
  put16(vmhd, 0);                 // graphicsmode: copy
  put16(vmhd, 0);                 // opcolor r
  put16(vmhd, 0);                 // opcolor g
  put16(vmhd, 0);                 // opcolor b

  std::string dref;
  put32(dref, 1);                 // entry_count
  full_box(dref, "url ", 0, 1, std::string());  // self-contained

  // avc1 sample entry
  std::string avc1;
  for (int i = 0; i < 6; ++i) put8(avc1, 0);  // reserved
  put16(avc1, 1);                             // data_reference_index
  put16(avc1, 0);                             // pre_defined
  put16(avc1, 0);                             // reserved
  for (int i = 0; i < 3; ++i) put32(avc1, 0);  // pre_defined
  put16(avc1, cfg_.width);
  put16(avc1, cfg_.height);
  put32(avc1, 0x00480000u);  // horizresolution 72 dpi
  put32(avc1, 0x00480000u);  // vertresolution 72 dpi
  put32(avc1, 0);            // reserved
  put16(avc1, 1);            // frame_count
  for (int i = 0; i < 8; ++i) put8(avc1, 0);  // compressorname (32 bytes)
  for (int i = 8; i < 32; ++i) put8(avc1, 0);
  put16(avc1, 0x0018);       // depth
  put16(avc1, 0xFFFF);       // pre_defined = -1

  std::string avcc;
  put8(avcc, 1);             // configurationVersion
  put8(avcc, cfg_.sps[1]);   // AVCProfileIndication
  put8(avcc, cfg_.sps[2]);   // profile_compatibility
  put8(avcc, cfg_.sps[3]);   // AVCLevelIndication
  put8(avcc, 0xFC | 3);      // lengthSizeMinusOne: 4-byte NAL lengths
  put8(avcc, 0xE0 | 1);      // numOfSequenceParameterSets
  put16(avcc, static_cast<uint32_t>(cfg_.sps.size()));
  avcc.append(reinterpret_cast<const char*>(cfg_.sps.data()), cfg_.sps.size());
  put8(avcc, 1);             // numOfPictureParameterSets
  put16(avcc, static_cast<uint32_t>(cfg_.pps.size()));
  avcc.append(reinterpret_cast<const char*>(cfg_.pps.data()), cfg_.pps.size());
  box(avc1, "avcC", avcc);

  std::string stsd;
  put32(stsd, 1);            // entry_count
  box(stsd, "avc1", avc1);

  std::string empty_table;
  put32(empty_table, 0);     // entry_count

  std::string stsz;
  put32(stsz, 0);            // sample_size (0 = per-sample sizes in trun)
  put32(stsz, 0);            // sample_count (fragmented: empty)

  std::string stbl;
  full_box(stbl, "stsd", 0, 0, stsd);
  full_box(stbl, "stts", 0, 0, empty_table);
  full_box(stbl, "stsc", 0, 0, empty_table);
  full_box(stbl, "stsz", 0, 0, stsz);
  full_box(stbl, "stco", 0, 0, empty_table);

  std::string dinf;
  full_box(dinf, "dref", 0, 0, dref);

  std::string minf;
  full_box(minf, "vmhd", 0, 1, vmhd);
  box(minf, "dinf", dinf);
  box(minf, "stbl", stbl);

  std::string mdia;
  full_box(mdia, "mdhd", 0, 0, mdhd);
  full_box(mdia, "hdlr", 0, 0, hdlr);
  box(mdia, "minf", minf);

  std::string trak;
  full_box(trak, "tkhd", 0, 3, tkhd);  // flags 3: enabled + in movie
  box(trak, "mdia", mdia);
  box(moov, "trak", trak);

  if (cfg_.has_audio) {
    // --- audio track (track_ID 2, slice 2) -------------------------------
    std::string a_tkhd;
    put32(a_tkhd, 0);                 // creation_time
    put32(a_tkhd, 0);                 // modification_time
    put32(a_tkhd, 2);                 // track_ID
    put32(a_tkhd, 0);                 // reserved
    put32(a_tkhd, 0);                 // duration
    put32(a_tkhd, 0);                 // reserved
    put32(a_tkhd, 0);                 // reserved
    put16(a_tkhd, 0);                 // layer
    put16(a_tkhd, 0);                 // alternate_group
    put16(a_tkhd, 0x0100);            // volume 1.0 (audio)
    put16(a_tkhd, 0);                 // reserved
    put_matrix(a_tkhd);
    put32(a_tkhd, 0);                 // width 0
    put32(a_tkhd, 0);                 // height 0

    std::string a_mdhd;
    put32(a_mdhd, 0);                 // creation_time
    put32(a_mdhd, 0);                 // modification_time
    put32(a_mdhd, cfg_.audio_timescale);
    put32(a_mdhd, 0);                 // duration
    put16(a_mdhd, 0x55C4);            // language 'und'
    put16(a_mdhd, 0);                 // pre_defined

    std::string a_hdlr;
    put32(a_hdlr, 0);                 // pre_defined
    put_tag(a_hdlr, "soun");          // handler_type
    put32(a_hdlr, 0);                 // reserved
    put32(a_hdlr, 0);
    put32(a_hdlr, 0);
    a_hdlr.append("SoundHandler", 12);
    put8(a_hdlr, 0);                  // name, NUL terminated

    std::string smhd;
    put16(smhd, 0);                   // balance 0 (center)
    put16(smhd, 0);                   // reserved

    std::string a_dref;
    put32(a_dref, 1);                 // entry_count
    full_box(a_dref, "url ", 0, 1, std::string());  // self-contained

    // mp4a sample entry
    std::string mp4a;
    for (int i = 0; i < 6; ++i) put8(mp4a, 0);  // reserved
    put16(mp4a, 1);                             // data_reference_index
    put16(mp4a, 0);                             // reserved
    put16(mp4a, 0);                             // reserved
    put32(mp4a, 0);                             // reserved
    put32(mp4a, 0);
    put16(mp4a, static_cast<uint32_t>(cfg_.audio_channels));
    put16(mp4a, 16);                            // samplesize
    put16(mp4a, 0);                             // pre_defined
    put16(mp4a, 0);                             // reserved
    put32(mp4a, cfg_.audio_timescale << 16);    // samplerate, 16.16

    // esds: ES_Descriptor(0x03) > DecoderConfigDescriptor(0x04) >
    // DecoderSpecificInfo(0x05, the AudioSpecificConfig) + SLConfig(0x06).
    // Every length here is under 128, so single-byte length fields are exact.
    std::string dsi;
    put8(dsi, 0x05);                  // DecoderSpecificInfo
    put8(dsi, static_cast<uint32_t>(cfg_.audio_config.size()));
    dsi.append(reinterpret_cast<const char*>(cfg_.audio_config.data()),
               cfg_.audio_config.size());
    std::string dcd;
    put8(dcd, 0x04);                  // DecoderConfigDescriptor
    put8(dcd, static_cast<uint32_t>(13 + dsi.size()));
    put8(dcd, 0x40);                  // objectTypeIndication: AAC
    put8(dcd, 0x15);                  // streamType AudioStream + upstream
    put24(dcd, 0);                    // bufferSizeDB (0 = unknown)
    put32(dcd, cfg_.audio_bitrate_bps);  // maxBitrate
    put32(dcd, cfg_.audio_bitrate_bps);  // avgBitrate
    dcd += dsi;
    std::string slc;
    put8(slc, 0x06);                  // SLConfigDescriptor
    put8(slc, 1);
    put8(slc, 0x02);                  // predefined
    std::string esd;
    put8(esd, 0x03);                  // ES_Descriptor
    put8(esd, static_cast<uint32_t>(3 + dcd.size() + slc.size()));
    put16(esd, 1);                    // ES_ID
    put8(esd, 0);                     // flags
    esd += dcd;
    esd += slc;
    full_box(mp4a, "esds", 0, 0, esd);

    std::string a_stsd;
    put32(a_stsd, 1);                 // entry_count
    box(a_stsd, "mp4a", mp4a);

    std::string a_stsz;
    put32(a_stsz, 0);                 // sample_size
    put32(a_stsz, 0);                 // sample_count (fragmented: empty)

    std::string a_stbl;
    full_box(a_stbl, "stsd", 0, 0, a_stsd);
    full_box(a_stbl, "stts", 0, 0, empty_table);
    full_box(a_stbl, "stsc", 0, 0, empty_table);
    full_box(a_stbl, "stsz", 0, 0, a_stsz);
    full_box(a_stbl, "stco", 0, 0, empty_table);

    std::string a_dinf;
    full_box(a_dinf, "dref", 0, 0, a_dref);

    std::string a_minf;
    full_box(a_minf, "smhd", 0, 0, smhd);
    box(a_minf, "dinf", a_dinf);
    box(a_minf, "stbl", a_stbl);

    std::string a_mdia;
    full_box(a_mdia, "mdhd", 0, 0, a_mdhd);
    full_box(a_mdia, "hdlr", 0, 0, a_hdlr);
    box(a_mdia, "minf", a_minf);

    std::string a_trak;
    full_box(a_trak, "tkhd", 0, 3, a_tkhd);  // flags 3: enabled + in movie
    box(a_trak, "mdia", a_mdia);
    box(moov, "trak", a_trak);
  }

  // Movie extends box: without mvex+trex a parser treats the file as a plain
  // MP4 and ignores every moof, so this is required for fragmented playback.
  std::string mehd;
  put32(mehd, 0);            // fragment_duration (unknown)
  std::string trex;
  put32(trex, 1);            // track_ID
  put32(trex, 1);            // default_sample_description_index
  put32(trex, 0);            // default_sample_duration
  put32(trex, 0);            // default_sample_size
  put32(trex, 0);            // default_sample_flags
  std::string mvex;
  full_box(mvex, "mehd", 0, 0, mehd);
  full_box(mvex, "trex", 0, 0, trex);
  if (cfg_.has_audio) {
    std::string trex2;
    put32(trex2, 2);            // track_ID
    put32(trex2, 1);            // default_sample_description_index
    put32(trex2, 0);            // default_sample_duration
    put32(trex2, 0);            // default_sample_size
    put32(trex2, 0);            // default_sample_flags
    full_box(mvex, "trex", 0, 0, trex2);
  }
  box(moov, "mvex", mvex);

  box(out, "moov", moov);

  init_ = std::move(out);
  inited_ = true;
  return true;
}

std::string fmp4_writer::codec_string() const {
  if (!inited_ || cfg_.sps.size() < 4) return std::string();
  char buf[32];
  snprintf(buf, sizeof(buf), "avc1.%02x%02x%02x", cfg_.sps[1], cfg_.sps[2],
           cfg_.sps[3]);
  return std::string(buf);
}

std::string fmp4_writer::audio_codec_string() const {
  if (!inited_ || !cfg_.has_audio) return std::string();
  return fmp4_audio_codec_string(cfg_.audio_config);
}

bool fmp4_writer::add_audio_sample(const uint8_t* sample, size_t len,
                                   uint64_t dts, uint32_t duration) {
  if (!inited_ || !cfg_.has_audio || !sample || !len) return false;
  // Safety net for a video stall: never let un-fragmented audio grow
  // without bound. Dropping the oldest keeps the stream live; the encoder
  // feeds audio promptly, so in practice fewer than 64 are ever pending.
  constexpr size_t k_max_pending_audio = 512;
  if (audio_pending_data_.size() >= k_max_pending_audio) {
    audio_pending_data_.erase(audio_pending_data_.begin());
    audio_pending_dts_.erase(audio_pending_dts_.begin());
    audio_pending_duration_.erase(audio_pending_duration_.begin());
  }
  audio_pending_data_.emplace_back(sample, sample + len);
  audio_pending_dts_.push_back(dts);
  audio_pending_duration_.push_back(duration ? duration : 1);
  return true;
}

bool fmp4_writer::add_sample(const uint8_t* sample, size_t len, uint64_t dts,
                             uint32_t duration, bool keyframe,
                             std::string* fragment) {
  if (!inited_ || !sample || !len) return false;
  if (fragment) fragment->clear();
  if (pending_data_.empty() && !keyframe) return false;  // no keyframe to start

  std::string closed;
  if (keyframe && !pending_data_.empty()) {
    // Mid-stream close, not a final flush: only the audio inside this
    // fragment's video window rides along. The rest waits for the next
    // fragment (the final flush() at stream end takes the tail).
    std::string prev;
    if (flush_internal(&prev, false)) closed += prev;
  }

  pending_data_.emplace_back(sample, sample + len);
  pending_dts_.push_back(dts);
  pending_duration_.push_back(duration ? duration : 1);
  pending_key_.push_back(keyframe);

  // ~1 s fragments keep the latency and the buffered range manageable even
  // when the encoder's keyframe interval is longer.
  uint64_t span = 0;
  for (size_t i = 0; i < pending_duration_.size(); ++i) span += pending_duration_[i];
  if (span >= cfg_.timescale) {
    std::string next;
    if (flush_internal(&next, false)) closed += next;
  }
  if (closed.empty()) return false;
  if (fragment) *fragment = std::move(closed);
  return true;
}

bool fmp4_writer::flush(std::string* fragment) {
  return flush_internal(fragment, true);
}

bool fmp4_writer::flush_internal(std::string* fragment, bool final_flush) {
  if (!inited_ || pending_data_.empty()) return false;
  std::string out;
  size_t audio_used = 0;
  if (!build_fragment(&out, final_flush, &audio_used)) return false;
  pending_data_.clear();
  pending_dts_.clear();
  pending_duration_.clear();
  pending_key_.clear();
  if (audio_used > 0) {
    audio_pending_data_.erase(audio_pending_data_.begin(),
                              audio_pending_data_.begin() +
                                  static_cast<std::ptrdiff_t>(audio_used));
    audio_pending_dts_.erase(audio_pending_dts_.begin(),
                             audio_pending_dts_.begin() +
                                 static_cast<std::ptrdiff_t>(audio_used));
    audio_pending_duration_.erase(
        audio_pending_duration_.begin(),
        audio_pending_duration_.begin() +
            static_cast<std::ptrdiff_t>(audio_used));
  }
  if (fragment) *fragment = std::move(out);
  return true;
}

// Patch one traf's trun data_offset (the 4 bytes after version/flags +
// sample_count inside the trun box) to `value`.
bool patch_trun_data_offset(std::string& moof, size_t traf_at,
                            uint32_t value) {
  const uint32_t traf_size = read32(moof, traf_at);
  const size_t trun_at =
      find_box(moof, traf_at + 8, traf_at + traf_size, "trun");
  if (trun_at == std::string::npos) return false;
  const size_t data_offset_at = trun_at + 8 + 4 + 4;
  if (data_offset_at + 4 > moof.size()) return false;
  moof[data_offset_at + 0] = static_cast<char>((value >> 24) & 0xFF);
  moof[data_offset_at + 1] = static_cast<char>((value >> 16) & 0xFF);
  moof[data_offset_at + 2] = static_cast<char>((value >> 8) & 0xFF);
  moof[data_offset_at + 3] = static_cast<char>(value & 0xFF);
  return true;
}

bool fmp4_writer::build_fragment(std::string* out, bool final_flush,
                                 size_t* audio_used) {
  if (pending_data_.empty()) return false;

  // The video window, in the video timescale (100 ns units). Audio samples
  // whose time falls inside it ride in this fragment; the rest wait for the
  // next one. A final flush takes every audio sample still buffered, so the
  // tail of the audio is not lost when the video stops first.
  const uint64_t win_end =
      pending_dts_.back() + pending_duration_.back();
  size_t audio_n = 0;
  for (size_t i = 0; i < audio_pending_data_.size(); ++i) {
    const uint64_t t100 = fmp4_samples_to_100ns(audio_pending_dts_[i],
                                                cfg_.audio_timescale);
    if (final_flush || t100 < win_end) {
      ++audio_n;
    } else {
      break;
    }
  }

  std::string traf;

  std::string tfhd;
  put32(tfhd, 1);  // track_ID
  full_box(traf, "tfhd", 0, 0x020000, tfhd);  // default-base-is-moof

  std::string tfdt;
  put64(tfdt, pending_dts_.front());          // baseMediaDecodeTime
  full_box(traf, "tfdt", 1, 0, tfdt);         // version 1: 64-bit

  // trun: data-offset + per-sample duration/size/flags
  std::string trun;
  put32(trun, static_cast<uint32_t>(pending_data_.size()));
  put32(trun, 0);  // data_offset: patched once the moof size is known
  for (size_t i = 0; i < pending_data_.size(); ++i) {
    put32(trun, pending_duration_[i]);
    put32(trun, static_cast<uint32_t>(pending_data_[i].size()));
    // sample_flags: bit 16 is_sample_depended_on... layout is
    //   reserved(4) is_leading(2) sample_depends_on(2) is_depended_on(2)
    //   has_redundancy(2) sample_padding(3) is_non_sync(1) ... in the high 16.
    // Keyframe: depends_on=2 (I), sync. Others: depends_on=1, non-sync.
    put32(trun, pending_key_[i] ? 0x02000000u : 0x01010000u);
  }
  full_box(traf, "trun", 0, 0x000701, trun);

  // --- audio traf (track_ID 2, slice 2) -----------------------------------
  std::string audio_traf;
  if (audio_n > 0) {
    std::string a_tfhd;
    put32(a_tfhd, 2);  // track_ID
    full_box(audio_traf, "tfhd", 0, 0x020000, a_tfhd);

    std::string a_tfdt;
    put64(a_tfdt, audio_pending_dts_.front());  // baseMediaDecodeTime
    full_box(audio_traf, "tfdt", 1, 0, a_tfdt);  // version 1: 64-bit

    std::string a_trun;
    put32(a_trun, static_cast<uint32_t>(audio_n));
    put32(a_trun, 0);  // data_offset: patched once the moof size is known
    for (size_t i = 0; i < audio_n; ++i) {
      put32(a_trun, audio_pending_duration_[i]);
      put32(a_trun,
            static_cast<uint32_t>(audio_pending_data_[i].size()));
      // Every AAC frame is independently decodable: depends_on=2, sync.
      put32(a_trun, 0x02000000u);
    }
    full_box(audio_traf, "trun", 0, 0x000701, a_trun);
  }

  std::string mfhd;
  put32(mfhd, ++sequence_);
  std::string moof_body;
  full_box(moof_body, "mfhd", 0, 0, mfhd);
  box(moof_body, "traf", traf);
  if (audio_n > 0) box(moof_body, "traf", audio_traf);

  std::string moof;
  box(moof, "moof", moof_body);

  // Payload sizes: video samples first, then the audio samples.
  size_t video_payload = 0;
  for (const auto& sample : pending_data_) video_payload += sample.size();
  size_t audio_payload = 0;
  for (size_t i = 0; i < audio_n; ++i)
    audio_payload += audio_pending_data_[i].size();

  // data_offset = first sample byte relative to the start of the moof box:
  // the mdat header follows the moof, then the payload. The audio payload
  // starts after the video payload.
  const size_t video_at = moof.size() + 8;
  const size_t video_traf_at = find_box(moof, 8, moof.size(), "traf");
  if (video_traf_at == std::string::npos) return false;
  if (!patch_trun_data_offset(moof, video_traf_at,
                              static_cast<uint32_t>(video_at)))
    return false;
  if (audio_n > 0) {
    const uint32_t video_traf_size = read32(moof, video_traf_at);
    const size_t audio_traf_at = find_box(
        moof, video_traf_at + video_traf_size, moof.size(), "traf");
    if (audio_traf_at == std::string::npos) return false;
    if (!patch_trun_data_offset(
            moof, audio_traf_at,
            static_cast<uint32_t>(video_at + video_payload)))
      return false;
  }

  std::string payload;
  payload.reserve(video_payload + audio_payload);
  for (const auto& sample : pending_data_)
    payload.append(reinterpret_cast<const char*>(sample.data()), sample.size());
  for (size_t i = 0; i < audio_n; ++i)
    payload.append(
        reinterpret_cast<const char*>(audio_pending_data_[i].data()),
        audio_pending_data_[i].size());

  std::string mdat;
  put32(mdat, static_cast<uint32_t>(8 + payload.size()));
  put_tag(mdat, "mdat");
  mdat += payload;

  std::string frag = std::move(moof);
  frag += mdat;
  if (out) *out = std::move(frag);
  if (audio_used) *audio_used = audio_n;
  return true;
}

}  // namespace longan

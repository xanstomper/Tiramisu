// tiramisu/src/trt/audio_codecs.cpp
// Real audio codec implementations shared across FMOD Core, FMOD Studio, and Wwise:
//   - FMOD FADPCM (publicly documented XA/PSX-derived 4-bit ADPCM, 140B -> 256 samples/ch)
//   - Microsoft ADPCM and IMA-ADPCM (WAV, Wwise, FSB5 IMA)
//   - FSB5 container & non-Vorbis sample decode (PCM8/16/24/32/Float, IMA-ADPCM, MP3, FADPCM)
//   - RIFF/WAVE + Wwise .wem + Ogg Vorbis + MP3 buffer decode
#include "audio_codecs.h"
#include "acm_codec.h"
#include "bridge_fmod_studio.h"
#include "fsb_vorbis_setups.h"
#include "thunk.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" {
typedef struct stb_vorbis stb_vorbis;
typedef struct {
  unsigned int sample_rate;
  int channels;
  unsigned int setup_memory_required;
  unsigned int setup_temp_memory_required;
  unsigned int temp_memory_required;
  int max_frame_size;
} stb_vorbis_info;
stb_vorbis* stb_vorbis_open_memory(const unsigned char* data, int len,
                                   int* error_ret, const void* alloc);
void stb_vorbis_close(stb_vorbis* f);
stb_vorbis_info stb_vorbis_get_info(stb_vorbis* f);
int stb_vorbis_get_frame_short_interleaved(stb_vorbis* f, int num_c,
                                           short* buffer, int num_shorts);
#include "vendor_dr_mp3.h"
}

namespace {

static const u8* find_vorbis_setup(u32 crc, size_t* len_out) {
  for (size_t i = 0; i < sizeof(kFsbVorbisSetups) / sizeof(kFsbVorbisSetups[0]); ++i) {
    if (kFsbVorbisSetups[i].crc == crc) {
      *len_out = kFsbVorbisSetups[i].len;
      return kFsbVorbisSetups[i].data;
    }
  }
  return nullptr;
}

static void vorbis_id_header(u8 out[30], int channels, u32 rate) {
  memset(out, 0, 30);
  out[0] = 0x01;
  memcpy(out + 1, "vorbis", 6);
  out[11] = (u8)channels;
  memcpy(out + 12, &rate, 4);
  out[28] = 0xB8;
  out[29] = 0x01;
}

static const u8 k_vorbis_comment_header[] = {
    0x03, 'v', 'o', 'r', 'b', 'i', 's',
    0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00,
    0x01};

static u32 ogg_crc(const u8* data, size_t len) {
  static u32 table[256];
  static bool ready = false;
  if (!ready) {
    for (u32 i = 0; i < 256; ++i) {
      u32 r = i << 24;
      for (int j = 0; j < 8; ++j)
        r = (r & 0x80000000u) ? ((r << 1) ^ 0x04C11DB7u) : (r << 1);
      table[i] = r;
    }
    ready = true;
  }
  u32 crc = 0;
  for (size_t i = 0; i < len; ++i)
    crc = (crc << 8) ^ table[((crc >> 24) ^ data[i]) & 0xFF];
  return crc;
}

static void ogg_page_append(std::vector<u8>* out, u32* seq_io, const u8* packet,
                            size_t packet_len, i64 granulepos, u8 header_type) {
  const u32 serial = 1;
  size_t offset = 0;
  bool first = true;
  while (first || offset < packet_len) {
    first = false;
    size_t take = packet_len - offset;
    bool last_page = take <= 65025;
    if (!last_page) take = 65025;
    u8 segs[256];
    size_t nseg = 0;
    size_t remaining = take;
    do {
      u8 s = remaining >= 255 ? 255 : (u8)remaining;
      segs[nseg++] = s;
      remaining -= s;
    } while (remaining > 0);
    if (last_page && take > 0 && (take % 255) == 0) segs[nseg++] = 0;
    if (last_page && take == 0) segs[nseg++] = 0;
    const size_t header_len = 27 + nseg;
    const size_t page_start = out->size();
    out->resize(page_start + header_len + take);
    u8* h = out->data() + page_start;
    memcpy(h, "OggS", 4);
    h[4] = 0;
    h[5] = (u8)(header_type & (last_page ? 0xFF : 0x02));
    if (offset > 0) h[5] |= 0x01;
    i64 gp = last_page ? granulepos : -1;
    memcpy(h + 6, &gp, 8);
    memcpy(h + 14, &serial, 4);
    u32 seq = (*seq_io)++;
    memcpy(h + 18, &seq, 4);
    memset(h + 22, 0, 4);
    h[26] = (u8)nseg;
    memcpy(h + 27, segs, nseg);
    if (take) memcpy(h + header_len, packet + offset, take);
    u32 crc = ogg_crc(out->data() + page_start, header_len + take);
    memcpy(h + 22, &crc, 4);
    offset += take;
  }
}

inline u16 rd16(const u8* p) {
  u16 v = 0;
  memcpy(&v, p, 2);
  return v;
}

inline int16_t rds16(const u8* p) {
  int16_t v = 0;
  memcpy(&v, p, 2);
  return v;
}

inline u32 rd32(const u8* p) {
  u32 v = 0;
  memcpy(&v, p, 4);
  return v;
}

inline u64 rd64(const u8* p) {
  u64 v = 0;
  memcpy(&v, p, 8);
  return v;
}

inline int16_t clamp_s16(int32_t v) {
  if (v > 32767) return 32767;
  if (v < -32768) return -32768;
  return static_cast<int16_t>(v);
}

// WAVE_FORMAT_ADPCM uses a coefficient pair, two seed samples and a delta
// per channel. Its samples are not the predictor/index pairs used by IMA.
int decode_ms_adpcm(const u8* fmt, u32 fmt_len, const u8* data, u32 data_len,
                    u32 channels, u32 block_align, u32 fact_frames,
                    trt_decoded_pcm* out) {
  const u32 header_size = 7 * channels;
  if (!fmt || fmt_len < 22 || channels > 2 || block_align < header_size ||
      data_len < block_align || data_len % block_align != 0) return -1;
  const u32 extra_size = rd16(fmt + 16);
  const u32 frames_per_block = rd16(fmt + 18);
  const u32 coefficient_count = rd16(fmt + 20);
  if (extra_size > fmt_len - 18 || extra_size < 4 + 4 * coefficient_count ||
      coefficient_count == 0 || coefficient_count > 256 ||
      frames_per_block != 2 + (block_align - header_size) * 2 / channels)
    return -1;

  const u64 available = u64(data_len / block_align) * frames_per_block;
  const u64 frames = fact_frames ? fact_frames : available;
  if (frames > available || frames > 20000000) return -1;
  auto* pcm = static_cast<int16_t*>(malloc(size_t(frames) * channels * sizeof(int16_t)));
  if (!pcm) return -1;

  i16 coefficients[512];
  for (u32 i = 0; i < 2 * coefficient_count; ++i)
    coefficients[i] = rds16(fmt + 22 + 2 * i);
  for (u32 start = 0, offset = 0; start < frames;
       start += frames_per_block, offset += block_align) {
    const u32 count = (std::min)(frames_per_block, u32(frames) - start);
    if (!trt_decode_ms_adpcm_block(data + offset, block_align, channels,
                                    coefficients, coefficient_count,
                                    pcm + size_t(start) * channels, count)) {
      free(pcm);
      return -1;
    }
  }
  out->samples = pcm;
  out->frames = u32(frames);
  return 0;
}

// FADPCM predictor coefficients (XA/PSX-derived, fixed-point << 6, 7-entry modulo).
static constexpr int8_t k_fadpcm_coefs[8][2] = {
    {  0,  0},
    { 60,  0},
    {122, 60},
    {115, 52},
    { 98, 55},
    {  0,  0},
    {  0,  0},
    {  0,  0},
};

// Standard IMA-ADPCM step and index tables (ITU/IMA spec).
static constexpr int8_t k_ima_index_table[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
};

static constexpr int16_t k_ima_step_table[89] = {
       7,     8,     9,    10,    11,    12,    13,    14,    16,    17,
      19,    21,    23,    25,    28,    31,    34,    37,    41,    45,
      50,    55,    60,    66,    73,    80,    88,    97,   107,   118,
     130,   143,   157,   173,   190,   209,   230,   253,   279,   307,
     337,   371,   408,   449,   494,   544,   598,   658,   724,   796,
     876,   963,  1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,
    5894,  6484,  7132,  7845,  8630,  9493, 10442, 11487, 12635, 13899,
   15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
};

inline int16_t ima_step(u8 nibble, int32_t& predictor, int32_t& step_idx,
                         bool wwise_rounding = false) {
  int32_t step = k_ima_step_table[step_idx];
  int32_t diff = step >> 3;
  if (nibble & 1) diff += step >> 2;
  if (nibble & 2) diff += step >> 1;
  if (nibble & 4) diff += step;
  if (wwise_rounding) diff = (step * (2 * (nibble & 7) + 1)) >> 3;
  if (nibble & 8) predictor -= diff;
  else predictor += diff;
  if (predictor > 32767) predictor = 32767;
  if (predictor < -32768) predictor = -32768;
  step_idx += k_ima_index_table[nibble & 0x0F];
  if (step_idx < 0) step_idx = 0;
  if (step_idx > 88) step_idx = 88;
  return static_cast<int16_t>(predictor);
}

int decode_wwise_ima(const u8* data, u32 data_len, u32 channels, u32 fact_frames,
                     trt_decoded_pcm* out) {
  // Each 36-byte channel block contains a predictor plus 63 coded samples.
  constexpr u32 channel_bytes = 36, block_frames = 64;
  const u32 block_bytes = channel_bytes * channels;
  if (data_len < block_bytes) return -1;
  const u32 full_blocks = data_len / block_bytes;
  const u64 available = u64(full_blocks) * block_frames;
  const u64 frames = fact_frames ? fact_frames : available;
  if (!frames || frames > available || frames > 20000000) return -1;
  auto* pcm = static_cast<int16_t*>(malloc(size_t(frames) * channels * sizeof(int16_t)));
  if (!pcm) return -1;
  for (u32 start = 0, offset = 0; start < frames; start += block_frames, offset += block_bytes) {
    const u32 count = (std::min)(block_frames, u32(frames) - start);
    for (u32 ch = 0; ch < channels; ++ch) {
      const u8* block = data + offset + ch * channel_bytes;
      int32_t predictor = rds16(block);
      int32_t index = std::clamp(int32_t(int8_t(block[2])), 0, 88);
      pcm[size_t(start) * channels + ch] = int16_t(predictor);
      for (u32 n = 0; n + 1 < count; ++n) {
        const u8 nibble = (block[4 + n / 2] >> (4 * (n & 1))) & 0xFu;
        pcm[size_t(start + n + 1) * channels + ch] = ima_step(nibble, predictor, index, true);
      }
    }
  }
  out->samples = pcm;
  out->frames = u32(frames);
  return 0;
}

int decode_mp3_to_s16(const u8* data, size_t len, trt_decoded_pcm* out) {
  drmp3 mp3{};
  if (!drmp3_init_memory(&mp3, data, len, nullptr)) return -1;
  const drmp3_uint64 frames = drmp3_get_pcm_frame_count(&mp3);
  const u32 rate = mp3.sampleRate;
  const u32 channels = mp3.channels;
  if (!frames || frames > 20000000ull || !rate || !channels || channels > 8) {
    drmp3_uninit(&mp3);
    return -1;
  }
  int16_t* pcm = static_cast<int16_t*>(
      malloc(static_cast<size_t>(frames) * channels * sizeof(int16_t)));
  if (!pcm) {
    drmp3_uninit(&mp3);
    return -1;
  }
  const drmp3_uint64 got = drmp3_read_pcm_frames_s16(&mp3, frames, pcm);
  drmp3_uninit(&mp3);
  if (!got) {
    free(pcm);
    return -1;
  }
  out->samples = pcm;
  out->frames = static_cast<u32>(got);
  out->rate = rate;
  out->channels = channels;
  return 0;
}

int decode_ogg_to_s16(const u8* data, size_t len, trt_decoded_pcm* out) {
  int err = 0;
  // stb_vorbis takes a signed 32-bit length; a larger buffer would wrap negative.
  if (len > static_cast<size_t>(0x7fffffff)) return -1;
  stb_vorbis* v = stb_vorbis_open_memory(data, static_cast<int>(len), &err, nullptr);
  if (!v) return -1;
  const stb_vorbis_info info = stb_vorbis_get_info(v);
  if (!info.channels || info.channels > 8 || !info.sample_rate) {
    stb_vorbis_close(v);
    return -1;
  }
  std::vector<int16_t> pcm;
  pcm.reserve(65536u * static_cast<size_t>(info.channels));
  int16_t frame_buf[4096 * 8];
  int n = 0;
  while ((n = stb_vorbis_get_frame_short_interleaved(
              v, info.channels, frame_buf, 4096 * info.channels)) > 0) {
    const size_t total_frames = pcm.size() / static_cast<size_t>(info.channels);
    if (total_frames + static_cast<size_t>(n) > 20000000u) break;
    pcm.insert(pcm.end(), frame_buf, frame_buf + static_cast<size_t>(n) * info.channels);
  }
  stb_vorbis_close(v);
  if (pcm.empty()) return -1;
  int16_t* buf = static_cast<int16_t*>(malloc(pcm.size() * sizeof(int16_t)));
  if (!buf) return -1;
  memcpy(buf, pcm.data(), pcm.size() * sizeof(int16_t));
  out->samples = buf;
  out->frames = static_cast<u32>(pcm.size() / static_cast<size_t>(info.channels));
  out->rate = info.sample_rate;
  out->channels = static_cast<u32>(info.channels);
  return 0;
}

int decode_fsb_vorbis(const u8* data, size_t data_len, u32 rate, u32 channels,
                      u32 expected_frames, u32 vorbis_crc, trt_decoded_pcm* out) {
  (void)expected_frames;
  if (!data || !data_len) return -1;
  if (data_len >= 4 && memcmp(data, "OggS", 4) == 0) {
    return decode_ogg_to_s16(data, data_len, out);
  }
  size_t setup_len = 0;
  const u8* setup = find_vorbis_setup(vorbis_crc, &setup_len);
  if (!setup) {
    setup = find_vorbis_setup(0xA4F666FCu, &setup_len);
  }
  if (!setup || setup_len < 7 || setup[0] != 0x05 || memcmp(setup + 1, "vorbis", 6) != 0) {
    return -1;
  }
  u8 id_header[30];
  vorbis_id_header(id_header, static_cast<int>(channels ? channels : 2), rate ? rate : 44100u);
  std::vector<u8> ogg;
  u32 seq = 0;
  ogg_page_append(&ogg, &seq, id_header, 30, 0, 0x02);
  ogg_page_append(&ogg, &seq, k_vorbis_comment_header, 16, 0, 0x00);
  ogg_page_append(&ogg, &seq, setup, setup_len, 0, 0x00);

  size_t pos = 0;
  i64 granulepos = 0;
  int prev_blocksize = 0;
  int packet_count = 0;
  while (pos + 2 <= data_len) {
    u16 plen = 0;
    memcpy(&plen, data + pos, 2);
    pos += 2;
    if (plen == 0) break;
    if (pos + plen > data_len) return -1;
    const u8* pkt = data + pos;
    int blocksize = (pkt[0] & 0x02) ? 2048 : 256;
    granulepos += (blocksize + prev_blocksize) / 4;
    prev_blocksize = blocksize;
    bool last = (pos + plen + 2 > data_len) ||
                (pos + plen + 2 <= data_len &&
                 data[pos + plen] == 0 && data[pos + plen + 1] == 0);
    ogg_page_append(&ogg, &seq, pkt, plen, granulepos, last ? 0x04 : 0x00);
    pos += plen;
    ++packet_count;
  }
  if (packet_count == 0) return -1;
  return decode_ogg_to_s16(ogg.data(), ogg.size(), out);
}

}  // namespace

extern "C" {

const char* trt_fsb5_mode_name(u32 mode) {
  switch (mode) {
    case TRT_FSB5_PCM8: return "PCM8";
    case TRT_FSB5_PCM16: return "PCM16";
    case TRT_FSB5_PCM24: return "PCM24";
    case TRT_FSB5_PCM32: return "PCM32";
    case TRT_FSB5_PCMFLOAT: return "PCMFLOAT";
    case TRT_FSB5_GCADPCM: return "GCADPCM";
    case TRT_FSB5_IMAADPCM: return "IMA-ADPCM";
    case TRT_FSB5_VAG: return "VAG";
    case TRT_FSB5_HEVAG: return "HEVAG";
    case TRT_FSB5_XMA: return "XMA";
    case TRT_FSB5_MPEG: return "MPEG";
    case TRT_FSB5_CELT: return "CELT";
    case TRT_FSB5_AT9: return "AT9";
    case TRT_FSB5_XWMA: return "XWMA";
    case TRT_FSB5_VORBIS: return "Vorbis";
    case TRT_FSB5_FADPCM: return "FADPCM";
    case TRT_FSB5_OPUS: return "Opus";
    default: return "unknown";
  }
}

int trt_fsb5_mode_decoded(u32 mode) {
  switch (mode) {
    case TRT_FSB5_PCM8:
    case TRT_FSB5_PCM16:
    case TRT_FSB5_PCM24:
    case TRT_FSB5_PCM32:
    case TRT_FSB5_PCMFLOAT:
    case TRT_FSB5_IMAADPCM:
    case TRT_FSB5_MPEG:
    case TRT_FSB5_VORBIS:
    case TRT_FSB5_FADPCM:
      return 1;
    default:
      return 0;
  }
}

void trt_audio_log_unsupported(const char* bank, const char* stream,
                               const char* reason) {
  char line[448];
  snprintf(line, sizeof(line), "audio: %s %s unsupported (%s)",
           (bank && bank[0]) ? bank : "(bank)",
           (stream && stream[0]) ? stream : "(stream)",
           (reason && reason[0]) ? reason : "unknown");
  trt_core_log(line);
}

// Nominal samples carried by one compressed block, per mode. MPEG/Vorbis are
// variable-rate: no declaration can be checked without decoding, so they pass.
int trt_fsb5_payload_sane(u32 mode, u32 payload_bytes, u32 frames,
                          u32 channels, const char** why) {
  const char* ignored = "";
  if (!why) why = &ignored;
  *why = "";
  if (channels == 0 || channels > 8) {
    *why = "channel count out of range";
    return 0;
  }
  if (frames == 0) {
    *why = "sample declares zero frames";
    return 0;
  }
  u64 need_bytes = 0;
  switch (mode) {
    case TRT_FSB5_PCM8:
      need_bytes = u64(frames) * channels;
      break;
    case TRT_FSB5_PCM16:
      need_bytes = u64(frames) * channels * 2u;
      break;
    case TRT_FSB5_PCM24:
      need_bytes = u64(frames) * channels * 3u;
      break;
    case TRT_FSB5_PCM32:
    case TRT_FSB5_PCMFLOAT:
      need_bytes = u64(frames) * channels * 4u;
      break;
    case TRT_FSB5_FADPCM: {
      // 0x8C bytes per channel per 256-frame block.
      const u64 blocks = (u64(frames) + 255u) / 256u;
      need_bytes = blocks * 0x8Cu * channels;
      break;
    }
    case TRT_FSB5_IMAADPCM: {
      // 36 bytes per channel per 65-sample block (4-byte header + 32 nibbles).
      const u64 blocks = (u64(frames) + 64u) / 65u;
      need_bytes = blocks * 36u * channels;
      break;
    }
    case TRT_FSB5_MPEG:
    case TRT_FSB5_VORBIS:
      return 1;  // variable-rate: the payload length is the frame count
    default: {
      static thread_local char buf[96];
      snprintf(buf, sizeof(buf), "FSB5 codec mode %u (%s) has no decoder", mode,
               trt_fsb5_mode_name(mode));
      *why = buf;
      return 0;
    }
  }
  if (u64(payload_bytes) < need_bytes) {
    static thread_local char buf[128];
    snprintf(buf, sizeof(buf),
             "%s payload of %u bytes cannot hold %u frames (%u channels, needs %llu)",
             trt_fsb5_mode_name(mode), payload_bytes, frames, channels,
             (unsigned long long)need_bytes);
    *why = buf;
    return 0;
  }
  return 1;
}

int trt_decode_fadpcm(const u8* data, size_t data_len, u32 channels,
                      u32 num_frames, int16_t** out_pcm, u32* out_frames) {
  if (!data || !out_pcm || !out_frames) return -1;
  *out_pcm = nullptr;
  *out_frames = 0;
  if (channels == 0 || channels > 8) return -1;

  constexpr size_t k_frame_bytes = 0x8Cu;     // 140 bytes per channel block
  constexpr u32 k_samples_per_block = 256u;   // (140 - 12) * 2 nibbles
  const size_t block_stride = k_frame_bytes * static_cast<size_t>(channels);
  if (data_len < block_stride) return -1;

  const size_t total_blocks = data_len / block_stride;
  u64 max_decoded = static_cast<u64>(total_blocks) * k_samples_per_block;
  if (num_frames > 0 && num_frames < max_decoded) max_decoded = num_frames;
  if (max_decoded == 0 || max_decoded > 20000000ull) return -1;

  const u32 target_frames = static_cast<u32>(max_decoded);
  int16_t* pcm = static_cast<int16_t*>(
      malloc(static_cast<size_t>(target_frames) * channels * sizeof(int16_t)));
  if (!pcm) return -1;

  u32 produced_frames = 0;
  for (size_t blk = 0; blk < total_blocks && produced_frames < target_frames; ++blk) {
    const u32 frames_this_blk =
        (target_frames - produced_frames < k_samples_per_block)
            ? (target_frames - produced_frames)
            : k_samples_per_block;
    for (u32 ch = 0; ch < channels; ++ch) {
      const u8* fr = data + blk * block_stride + ch * k_frame_bytes;
      const u32 coefs = rd32(fr + 0x00);
      const u32 shifts = rd32(fr + 0x04);
      int32_t hist1 = rds16(fr + 0x08);
      int32_t hist2 = rds16(fr + 0x0A);

      u32 local_sample = 0;
      for (int i = 0; i < 8 && local_sample < frames_this_blk; ++i) {
        const int idx = static_cast<int>(((coefs >> (i * 4)) & 0x0Fu) % 7u);
        const int raw_shift = static_cast<int>((shifts >> (i * 4)) & 0x0Fu);
        const int shift = 22 - raw_shift;  // 7..22
        const int32_t coef1 = k_fadpcm_coefs[idx][0];
        const int32_t coef2 = k_fadpcm_coefs[idx][1];

        for (int j = 0; j < 4 && local_sample < frames_this_blk; ++j) {
          const u32 nibbles = rd32(fr + 0x0C + i * 16 + j * 4);
          for (int k = 0; k < 8 && local_sample < frames_this_blk; ++k) {
            const int32_t nibble = static_cast<int32_t>((nibbles >> (k * 4)) & 0x0Fu);
            // The reference decoder computes int32(nibble << 28) >> shift,
            // i.e. a sign-extended 4-bit residual scaled by 2^(28 - shift).
            // Written as a multiply so there is no negative left shift (UB)
            // and no implementation-defined signed cast: shift is 7..22, so
            // 28 - shift is 6..21 and |signed_nib| <= 8 (max 2^24).
            const int32_t signed_nib = (nibble & 8) ? (nibble - 16) : nibble;
            const int32_t residual = signed_nib * (1 << (28 - shift));
            const int32_t sample =
                (residual - hist2 * coef2 + hist1 * coef1) >> 6;
            const int16_t clamped = clamp_s16(sample);

            pcm[(static_cast<size_t>(produced_frames) + local_sample) * channels + ch] = clamped;
            hist2 = hist1;
            hist1 = clamped;
            ++local_sample;
          }
        }
      }
    }
    produced_frames += frames_this_blk;
  }

  if (produced_frames == 0) {
    free(pcm);
    return -1;
  }
  *out_pcm = pcm;
  *out_frames = produced_frames;
  return 0;
}

int trt_decode_ima_adpcm(const u8* data, size_t data_len, u32 channels,
                         u32 block_align, u32 max_frames,
                         int16_t** out_pcm, u32* out_frames) {
  if (!data || !out_pcm || !out_frames) return -1;
  *out_pcm = nullptr;
  *out_frames = 0;
  if (channels == 0 || channels > 8) return -1;
  const u32 hdr_bytes = channels * 4u;
  if (block_align < hdr_bytes || (block_align - hdr_bytes) % (channels * 4u) != 0)
    return -1;
  if (data_len < block_align) return -1;

  const size_t total_blocks = data_len / block_align;
  const u32 word_groups = (block_align - hdr_bytes) / (channels * 4u);
  const u32 samples_per_block = 1u + word_groups * 8u;
  u64 total_frames = static_cast<u64>(total_blocks) * samples_per_block;
  if (max_frames > 0 && max_frames < total_frames) total_frames = max_frames;
  if (total_frames == 0 || total_frames > 20000000ull) return -1;

  const u32 target = static_cast<u32>(total_frames);
  int16_t* pcm = static_cast<int16_t*>(
      malloc(static_cast<size_t>(target) * channels * sizeof(int16_t)));
  if (!pcm) return -1;

  u32 out_pos = 0;
  for (size_t blk = 0; blk < total_blocks && out_pos < target; ++blk) {
    const u8* bp = data + blk * block_align;
    int32_t pred[8] = {};
    int32_t sidx[8] = {};
    for (u32 ch = 0; ch < channels; ++ch) {
      pred[ch] = rds16(bp + ch * 4u);
      sidx[ch] = bp[ch * 4u + 2u];
      if (sidx[ch] > 88) sidx[ch] = 88;
      pcm[static_cast<size_t>(out_pos) * channels + ch] = static_cast<int16_t>(pred[ch]);
    }
    ++out_pos;
    const u8* nib = bp + hdr_bytes;
    for (u32 g = 0; g < word_groups && out_pos < target; ++g) {
      for (u32 ch = 0; ch < channels; ++ch) {
        const u8* cw = nib + (g * channels + ch) * 4u;
        for (u32 b = 0; b < 4u; ++b) {
          const u8 byte = cw[b];
          const u32 f0 = out_pos + b * 2u;
          const u32 f1 = f0 + 1u;
          const int16_t s0 = ima_step(byte & 0x0Fu, pred[ch], sidx[ch]);
          const int16_t s1 = ima_step((byte >> 4) & 0x0Fu, pred[ch], sidx[ch]);
          if (f0 < target) pcm[static_cast<size_t>(f0) * channels + ch] = s0;
          if (f1 < target) pcm[static_cast<size_t>(f1) * channels + ch] = s1;
        }
      }
      out_pos = (out_pos + 8u <= target) ? (out_pos + 8u) : target;
    }
  }

  *out_pcm = pcm;
  *out_frames = out_pos;
  return 0;
}

int trt_fsb5_decode_payload(u32 fsb_mode, const u8* payload, size_t payload_len,
                            u32 rate, u32 channels, u32 expected_frames,
                            trt_decoded_pcm* out) {
  if (!payload || !payload_len || !out || channels == 0 || channels > 8) return -1;
  memset(out, 0, sizeof(*out));
  if (!rate) rate = 44100u;

  if (fsb_mode == TRT_FSB5_FADPCM) {
    int16_t* pcm = nullptr;
    u32 got = 0;
    if (trt_decode_fadpcm(payload, payload_len, channels, expected_frames, &pcm, &got) != 0)
      return -1;
    out->samples = pcm;
    out->frames = got;
    out->rate = rate;
    out->channels = channels;
    return 0;
  }

  if (fsb_mode == TRT_FSB5_IMAADPCM) {
    int16_t* pcm = nullptr;
    u32 got = 0;
    // FSB5 IMA-ADPCM uses 36 bytes per channel per block (4B header + 32B nibbles = 65 samples)
    if (trt_decode_ima_adpcm(payload, payload_len, channels, 36u * channels,
                             expected_frames, &pcm, &got) != 0)
      return -1;
    out->samples = pcm;
    out->frames = got;
    out->rate = rate;
    out->channels = channels;
    return 0;
  }

  if (fsb_mode == TRT_FSB5_MPEG) {
    return decode_mp3_to_s16(payload, payload_len, out);
  }

  if (fsb_mode == TRT_FSB5_VORBIS) {
    return decode_fsb_vorbis(payload, payload_len, rate, channels, expected_frames, 0, out);
  }

  // Raw PCM variants: PCM8, PCM16, PCM24, PCM32, PCMFLOAT
  u32 bps = 0;
  if (fsb_mode == TRT_FSB5_PCM8) bps = 1;
  else if (fsb_mode == TRT_FSB5_PCM16) bps = 2;
  else if (fsb_mode == TRT_FSB5_PCM24) bps = 3;
  else if (fsb_mode == TRT_FSB5_PCM32 || fsb_mode == TRT_FSB5_PCMFLOAT) bps = 4;
  else return -1;

  const size_t stride = static_cast<size_t>(channels) * bps;
  u64 avail_frames = payload_len / stride;
  if (expected_frames > 0 && expected_frames < avail_frames)
    avail_frames = expected_frames;
  if (avail_frames == 0 || avail_frames > 20000000ull) return -1;

  const u32 frames = static_cast<u32>(avail_frames);
  const size_t total_samples = static_cast<size_t>(frames) * channels;
  int16_t* pcm = static_cast<int16_t*>(malloc(total_samples * sizeof(int16_t)));
  if (!pcm) return -1;

  if (fsb_mode == TRT_FSB5_PCM8) {
    for (size_t i = 0; i < total_samples; ++i)
      pcm[i] = static_cast<int16_t>((static_cast<int32_t>(payload[i]) - 128) << 8);
  } else if (fsb_mode == TRT_FSB5_PCM16) {
    memcpy(pcm, payload, total_samples * 2u);
  } else if (fsb_mode == TRT_FSB5_PCM24) {
    for (size_t i = 0; i < total_samples; ++i) {
      const u8* p = payload + i * 3u;
      pcm[i] = static_cast<int16_t>(static_cast<u16>(p[1]) | (static_cast<u16>(p[2]) << 8));
    }
  } else if (fsb_mode == TRT_FSB5_PCM32) {
    for (size_t i = 0; i < total_samples; ++i) {
      int32_t v = static_cast<int32_t>(rd32(payload + i * 4u));
      pcm[i] = static_cast<int16_t>(v >> 16);
    }
  } else if (fsb_mode == TRT_FSB5_PCMFLOAT) {
    for (size_t i = 0; i < total_samples; ++i) {
      float f = 0.0f;
      memcpy(&f, payload + i * 4u, 4);
      if (f > 1.0f) f = 1.0f;
      else if (f < -1.0f) f = -1.0f;
      else if (!(f == f)) f = 0.0f;  // NaN: converting it to int is undefined
      pcm[i] = clamp_s16(static_cast<int32_t>(f * 32767.0f));
    }
  }

  out->samples = pcm;
  out->frames = frames;
  out->rate = rate;
  out->channels = channels;
  return 0;
}

int trt_fsb5_decode_first_sample_ex(const u8* fsb_data, size_t fsb_len,
                                    trt_decoded_pcm* out, const char** why) {
  const char* ignored = "";
  if (!why) why = &ignored;
  *why = "";
  if (!out) {
    *why = "null output";
    return -1;
  }
  memset(out, 0, sizeof(*out));
  if (!fsb_data) {
    *why = "null buffer";
    return -1;
  }
  if (fsb_len < 60u) {
    *why = "file shorter than the 60-byte FSB5 header";
    return -1;
  }
  if (memcmp(fsb_data, "FSB5", 4) != 0) {
    *why = "not an FSB5 bank (bad magic)";
    return -1;
  }
  const u32 num_samples = rd32(fsb_data + 8);
  const u32 shdr_size = rd32(fsb_data + 12);
  const u32 name_size = rd32(fsb_data + 16);
  const u32 data_size = rd32(fsb_data + 20);
  const u32 mode = rd32(fsb_data + 24);
  if (!trt_fsb5_header_sane(num_samples, shdr_size, name_size, data_size,
                            static_cast<u64>(fsb_len), why))
    return -1;

  static constexpr u32 k_freq_table[10] = {
      0, 8000, 11000, 11025, 16000, 22050, 24000, 32000, 44100, 48000};
  const u8* sh = fsb_data + 60u;
  size_t pos = 0;
  if (pos + 8u > shdr_size) {
    *why = "sample-header table shorter than one sample header";
    return -1;
  }
  const u64 raw0 = rd64(sh + pos);
  pos += 8u;
  int next_chunk = static_cast<int>(raw0 & 1ull);
  const u32 freq_idx = static_cast<u32>((raw0 >> 1) & 0xFull);
  u32 channels = static_cast<u32>(((raw0 >> 5) & 1ull) + 1u);
  const u32 data_off0 = static_cast<u32>(((raw0 >> 6) & 0xFFFFFFFull) * 16u);
  const u32 samples0 = static_cast<u32>((raw0 >> 34) & 0x3FFFFFFFull);
  u32 rate = freq_idx < 10 ? k_freq_table[freq_idx] : 44100u;
  u32 loop_start = 0, loop_end = 0, has_loop = 0;
  u32 vorbis_crc = 0;
  while (next_chunk) {
    if (pos + 4u > shdr_size) {
      *why = "sample-header chunk chain runs past the header table";
      return -1;
    }
    const u32 craw = rd32(sh + pos);
    pos += 4u;
    next_chunk = static_cast<int>(craw & 1u);
    const u32 csz = (craw >> 1) & 0xFFFFFFu;
    const u32 ctype = (craw >> 25) & 0x7Fu;
    if (pos + csz > shdr_size) {
      *why = "sample-header chunk size runs past the header table";
      return -1;
    }
    if (ctype == 1 && csz >= 1) channels = sh[pos];
    else if (ctype == 2 && csz >= 4) rate = rd32(sh + pos);
    else if (ctype == 3 && csz >= 8) {
      loop_start = rd32(sh + pos);
      loop_end = rd32(sh + pos + 4u);
      has_loop = 1;
    } else if (ctype == 11 && csz >= 4) {
      vorbis_crc = rd32(sh + pos);
    }
    pos += csz;
  }
  u32 data_end = data_size;
  if (num_samples > 1 && pos + 8u <= shdr_size) {
    const u64 raw1 = rd64(sh + pos);
    const u32 off1 = static_cast<u32>(((raw1 >> 6) & 0xFFFFFFFull) * 16u);
    if (off1 > data_off0 && off1 <= data_size) data_end = off1;
  }
  if (!trt_fsb5_sample_sane(samples0, channels ? channels : 1u, why)) return -1;
  const size_t data_base = 60u + shdr_size + name_size;
  if (data_end <= data_off0) {
    *why = "sample data offset lies outside the declared data chunk";
    return -1;
  }
  if (data_base + data_end > fsb_len) {
    *why = "declared sample data extends past the end of the file";
    return -1;
  }
  // Envelope before a byte is allocated: the payload must be able to hold the
  // declared frames at the declared channel count for this codec.
  if (!trt_fsb5_payload_sane(mode, data_end - data_off0, samples0, channels, why))
    return -1;

  const u8* payload = fsb_data + data_base + data_off0;
  const size_t payload_len = data_end - data_off0;
  if (mode == TRT_FSB5_VORBIS) {
    if (decode_fsb_vorbis(payload, payload_len, rate, channels, samples0,
                          vorbis_crc, out) != 0) {
      static thread_local char buf[96];
      if (vorbis_crc) {
        snprintf(buf, sizeof(buf), "Vorbis payload did not decode (setup crc 0x%08x)",
                 vorbis_crc);
      } else {
        snprintf(buf, sizeof(buf), "Vorbis payload did not decode (no setup crc)");
      }
      *why = buf;
      return -1;
    }
  } else {
    if (trt_fsb5_decode_payload(mode, payload, payload_len, rate, channels,
                                samples0, out) != 0) {
      *why = "payload decode failed";
      return -1;
    }
  }
  out->loop = has_loop;
  out->loop_start = loop_start;
  out->loop_end = loop_end;
  return 0;
}

int trt_fsb5_decode_first_sample(const u8* fsb_data, size_t fsb_len,
                                 trt_decoded_pcm* out) {
  return trt_fsb5_decode_first_sample_ex(fsb_data, fsb_len, out, nullptr);
}

int trt_decode_audio_buffer_ex(const u8* data, size_t len,
                               trt_decoded_pcm* out, const char** why) {
  const char* ignored = "";
  if (!why) why = &ignored;
  *why = "";
  if (!out) {
    *why = "null output";
    return -1;
  }
  memset(out, 0, sizeof(*out));
  if (!data) {
    *why = "null buffer";
    return -1;
  }
  if (len < 12u) {
    *why = "buffer shorter than a 12-byte container header";
    return -1;
  }

  // Ogg Vorbis
  if (memcmp(data, "OggS", 4) == 0) {
    if (decode_ogg_to_s16(data, len, out) != 0) {
      *why = "Ogg Vorbis: stb_vorbis could not decode the stream";
      return -1;
    }
    return 0;
  }
  // FSB5
  if (memcmp(data, "FSB5", 4) == 0) {
    return trt_fsb5_decode_first_sample_ex(data, len, out, why);
  }
  // MP3 (ID3 or MPEG frame sync)
  if (memcmp(data, "ID3", 3) == 0 || (data[0] == 0xFF && (data[1] & 0xE0) == 0xE0)) {
    if (decode_mp3_to_s16(data, len, out) != 0) {
      *why = "MP3: dr_mp3 could not decode the stream";
      return -1;
    }
    return 0;
  }
  // RIFF / WAVE (standard WAV and Wwise .wem)
  if (memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WAVE", 4) == 0) {
    size_t pos = 12u;
    u16 fmt_tag = 0, channels = 0, block_align = 0, bits = 0;
    u32 rate = 0, fact_frames = 0, fmt_len = 0;
    const u8* fmt = nullptr;
    const u8* payload = nullptr;
    u32 payload_len = 0;
    while (pos + 8u <= len) {
      const u8* cid = data + pos;
      const u32 clen = rd32(data + pos + 4u);
      pos += 8u;
      if (pos + clen > len) break;
      if (memcmp(cid, "fmt ", 4) == 0 && clen >= 16u) {
        fmt = data + pos;
        fmt_len = clen;
        fmt_tag = rd16(data + pos);
        channels = rd16(data + pos + 2u);
        rate = rd32(data + pos + 4u);
        block_align = rd16(data + pos + 12u);
        bits = rd16(data + pos + 14u);
        if (fmt_tag == 0xFFFEu && clen >= 40u) {
          // WAVEFORMATEXTENSIBLE: SubFormat first u16 gives PCM/Float/IMA tag
          fmt_tag = rd16(data + pos + 24u);
        }
      } else if (memcmp(cid, "fact", 4) == 0 && clen >= 4u) {
        fact_frames = rd32(data + pos);
      } else if (memcmp(cid, "data", 4) == 0) {
        payload = data + pos;
        payload_len = clen;
      }
      pos += clen + (clen & 1u);
    }
    if (!fmt || !payload || !payload_len) {
      *why = "WAV: no fmt or data chunk";
      return -1;
    }
    if (!channels || channels > 8 || !rate) {
      *why = "WAV: invalid channel count or sample rate";
      return -1;
    }
    if (fmt_tag == 1u) {
      u32 mode = 0;
      if (bits == 8) mode = TRT_FSB5_PCM8;
      else if (bits == 16) mode = TRT_FSB5_PCM16;
      else if (bits == 24) mode = TRT_FSB5_PCM24;
      else if (bits == 32) mode = TRT_FSB5_PCM32;
      else {
        *why = "WAV: PCM sample width not 8/16/24/32 bits";
        return -1;
      }
      if (trt_fsb5_decode_payload(mode, payload, payload_len, rate, channels, 0, out) != 0) {
        *why = "WAV: PCM payload too short for its header";
        return -1;
      }
      return 0;
    }
    if (fmt_tag == 3u && bits == 32) {
      if (trt_fsb5_decode_payload(TRT_FSB5_PCMFLOAT, payload, payload_len,
                                  rate, channels, 0, out) != 0) {
        *why = "WAV: float payload too short for its header";
        return -1;
      }
      return 0;
    }
    if (fmt_tag == 0x0002u && bits == 4u) {
      // Wwise reuses this tag with its own per-channel IMA block format.
      const bool wwise_ima = block_align == 36u * channels &&
          (fmt_len == 20u || fmt_len == 24u ||
           (fmt_len == 40u && rd16(fmt + 18) != 60u));
      const int rc = wwise_ima
          ? decode_wwise_ima(payload, payload_len, channels, fact_frames, out)
          : decode_ms_adpcm(fmt, fmt_len, payload, payload_len, channels,
                             block_align, fact_frames, out);
      if (rc != 0) {
        *why = wwise_ima ? "Wwise ADPCM: block layout or frame count invalid"
                         : "MS ADPCM: block layout or frame count invalid";
        return -1;
      }
      out->rate = rate;
      out->channels = channels;
      return 0;
    }
    if (fmt_tag == 0x0011u || fmt_tag == 0x0069u) {
      // WAV IMA-ADPCM (0x0011) or Xbox IMA (0x0069).
      const u32 ba = block_align ? block_align : (36u * channels);
      int16_t* pcm = nullptr;
      u32 got = 0;
      if (trt_decode_ima_adpcm(payload, payload_len, channels, ba, 0, &pcm, &got) != 0) {
        *why = "IMA-ADPCM: block layout or frame count invalid";
        return -1;
      }
      out->samples = pcm;
      out->frames = got;
      out->rate = rate;
      out->channels = channels;
      return 0;
    }
    if (fmt_tag == 0xFFFFu) {
      // Wwise Vorbis (.wem): locate embedded standard OggS stream if present.
      for (size_t off = 0; off + 4u <= payload_len; ++off) {
        if (memcmp(payload + off, "OggS", 4) == 0) {
          if (decode_ogg_to_s16(payload + off, payload_len - off, out) == 0) {
            if (!out->rate) out->rate = rate;
            if (!out->channels) out->channels = channels;
            return 0;
          }
          break;
        }
      }
      // Also check full RIFF buffer in case OggS lives in a vorb/data payload boundary.
      for (size_t off = 12u; off + 4u <= len; ++off) {
        if (memcmp(data + off, "OggS", 4) == 0) {
          if (decode_ogg_to_s16(data + off, len - off, out) == 0) {
            if (!out->rate) out->rate = rate;
            if (!out->channels) out->channels = channels;
            return 0;
          }
          break;
        }
      }
      // If raw Vorbis packets without OggS container:
      if (decode_fsb_vorbis(payload, payload_len, rate, channels, 0, 0, out) == 0) {
        if (!out->rate) out->rate = rate;
        if (!out->channels) out->channels = channels;
        return 0;
      }
      *why = "Wwise Vorbis: stripped codebooks have no setup table here";
      return -1;
    }
    static thread_local char buf[96];
    snprintf(buf, sizeof(buf), "WAV: format tag 0x%04x has no decoder", fmt_tag);
    *why = buf;
    return -1;
  }
  static thread_local char buf[96];
  if (len >= 4u) {
    snprintf(buf, sizeof(buf),
             "unsupported container (magic '%.4s', no OggS/FSB5/MP3/RIFF decoder)",
             reinterpret_cast<const char*>(data));
  } else {
    snprintf(buf, sizeof(buf), "unsupported container (no decoder)");
  }
  *why = buf;
  return -1;
}

int trt_decode_audio_buffer(const u8* data, size_t len, trt_decoded_pcm* out) {
  return trt_decode_audio_buffer_ex(data, len, out, nullptr);
}

}  // extern "C"

// tiramisu/src/host/record_encoder.h
// Slice 1 of issue #16: live video streaming from the console.
//
//   Present hook -> record_capture_present() -> backbuffer copy into a 3-slot
//   ring (+ GPU NV12 conversion) -> encoder thread -> Media Foundation H.264
//   (CLSID_CMSH264EncoderMFT, DXGI device manager) -> fMP4 fragments -> the
//   HTTP stream subscribers.
//
// Everything here is Windows/UWP only (D3D11 + Media Foundation); the fMP4
// writer and the recorder state machine it drives are pure and offline-tested.
#ifdef TIRAMISU_UWP_HOST

#ifndef TIRAMISU_RECORD_ENCODER_H
#define TIRAMISU_RECORD_ENCODER_H

#include <cstdint>
#include <string>

namespace longan {

// Bring up the recorder: D3D11 video processor, staging ring, H.264 MFT.
// Returns false (and fills *error) when the encoder cannot be created — the
// /api/stream endpoint then answers 503. There is no silent fallback to fake
// or empty video.
bool record_start(std::string* error = nullptr);

// Tear the recorder down and drain the MFT. Safe when not running.
void record_stop();

bool record_running();

// "avc1.640028" once the encoder has produced SPS/PPS, "" before that.
std::string record_codec_string();

// "mp4a.40.2" once the AAC encoder is up, "" when audio is off or failed.
std::string record_audio_codec_string();

// Called from the bridge Present path after the TFX upscale and the overlay
// composite, before the real Present. When the recorder is off this is one
// atomic load and nothing else — the Present path stays exactly as it was.
void record_capture_present();

// Called from the host audio mixer's submit path (audio.cpp, mixer_tick)
// with the final mixed PCM the app sends to XAudio2: 48 kHz stereo 16-bit,
// one 10 ms chunk (1920 bytes) at a time, ts in 100 ns steady-clock units
// (the same clock the video capture uses, so the muxer can align the two
// tracks). When the recorder is off, or audio is disabled, this is one
// atomic load and a return — the mixer thread never waits on the encoder:
// the chunk is copied into a bounded queue and dropped when the queue is
// full. Called from the mixer thread, so it must never block.
void record_audio_pcm(const uint8_t* pcm, size_t bytes, uint64_t ts_100ns);

}  // namespace longan

#endif  // TIRAMISU_RECORD_ENCODER_H
#endif  // TIRAMISU_UWP_HOST

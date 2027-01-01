// tiramisu/src/trt/bridge_audio.h
// XAudio2 for the guest (bridge_audio.cpp).
#ifndef TIRAMISU_BRIDGE_AUDIO_H
#define TIRAMISU_BRIDGE_AUDIO_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

int trt_bridge_register_audio(void);

// XAudio 2.7 COM factory (CLSID_XAudio2 / CLSID_XAudio2_Debug). The factory
// lives with the IXAudio2 vtables in bridge_audio.cpp; trt_bridge_register_ole
// registers it as an OLE personality so CoCreateInstance resolves the 2.7
// interface even before the audio module tables are touched.
int trt_xaudio27_com_factory(const void* iid, void** out, void* user);

// the console host publishes its real audio sink here
void trt_audio_set_hooks(int (*submit)(const void* pcm, u32 bytes, u32 rate,
                                       u32 channels, u32 bytes_per_sample,
                                       void* user),
                         void* user);
void trt_audio_get_hooks(void (**submit)(const void* pcm, u32 bytes, u32 rate,
                                         u32 channels, u32 bytes_per_sample,
                                         void* user),
                         void** user);

// Multi-voice mixer hook (host registers a concurrent software mixer here)
typedef int (*trt_audio_voice_submit_fn)(u64 voice_id, const void* pcm,
                                         u32 bytes, u32 rate, u32 channels,
                                         u32 bytes_per_sample, u32 is_float,
                                         float volume, void* user);
void trt_audio_set_voice_hook(trt_audio_voice_submit_fn fn, void* user);
int trt_audio_submit_voice(u64 voice_id, const void* pcm, u32 bytes, u32 rate,
                           u32 channels, u32 bytes_per_sample, u32 is_float,
                           float volume);

#ifdef __cplusplus
}
#endif

#endif

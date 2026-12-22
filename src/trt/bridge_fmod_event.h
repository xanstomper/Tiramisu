// tiramisu/src/trt/bridge_fmod_event.h
// FMOD Ex 4.44 EventSystem (fmod_event64.dll) C++ surface. The guest imports
// MSVC-mangled member functions (?getInfo@EventParameter@FMOD@@...); the
// module table maps those exact names to implementations here.
#ifndef TIRAMISU_BRIDGE_FMOD_EVENT_H
#define TIRAMISU_BRIDGE_FMOD_EVENT_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Register fmod_event64.dll (48 imported C++ members) and the fmodex64.dll
// C++ members outside the core System/Channel/Sound/Playback set.
int trt_bridge_register_fmod_event(void);

#ifdef __cplusplus
}
#endif

#endif  // TIRAMISU_BRIDGE_FMOD_EVENT_H
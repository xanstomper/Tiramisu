// tiramisu/tests/test_middleware_bridges.cpp
// Unit tests for expanded audio and video middleware bridges:
// Wwise, Bink Video, Miles Sound System, and CriWare.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_audio.h"
#include "../src/trt/bridge_wwise.h"
#include "../src/trt/bridge_eos.h"
#include "../src/trt/bridge_vivox_playfab.h"
#include "../src/trt/bridge_bink.h"
#include "../src/trt/bridge_miles.h"
#include "../src/trt/bridge_criware.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

#define CHECK(cond, msg) \
  do { \
    if (!(cond)) { \
      fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
      exit(1); \
    } else { \
      printf("  PASS %s\n", msg); \
    } \
  } while (0)

extern "C" {
// Declare bridge functions with TRT_GUEST_ABI (ms_abi on Linux)
int TRT_GUEST_ABI wwise_AK_SoundEngine_Init(void* settings, void* platform);
int TRT_GUEST_ABI wwise_AK_SoundEngine_Term(void);
unsigned TRT_GUEST_ABI wwise_AK_SoundEngine_IsInitialized(void);
unsigned TRT_GUEST_ABI wwise_AK_SoundEngine_GetIDFromString(const char* str);
void* TRT_GUEST_ABI wwise_AK_MemoryMgr_Malloc(unsigned size);
void TRT_GUEST_ABI wwise_AK_MemoryMgr_Free(void* p);
unsigned TRT_GUEST_ABI wwise_AK_SoundEngine_PostEvent(const char* event_name, unsigned game_obj, unsigned flags, void* cb, void* cookie);
unsigned TRT_GUEST_ABI wwise_AK_SoundEngine_PostEventID(unsigned event_id, unsigned game_obj, unsigned flags, void* cb, void* cookie);
int TRT_GUEST_ABI wwise_AK_SoundEngine_LoadBankMemoryView(const void* buf, unsigned size, unsigned* out_bank_id);
int TRT_GUEST_ABI wwise_AK_SoundEngine_RenderAudio(int allow_sync);
int TRT_GUEST_ABI wwise_AK_SoundEngine_SetRTPCValue(const char* name, float val, unsigned game_obj, int dur, int curve);

int TRT_GUEST_ABI vx_get_default_config3(void* config, size_t config_size);
int TRT_GUEST_ABI vx_initialize3(void* config, size_t config_size);
int TRT_GUEST_ABI vx_uninitialize(void);
int TRT_GUEST_ABI vx_is_initialized(void);
int TRT_GUEST_ABI vx_get_message(void** message);
void* TRT_GUEST_ABI vx_wait_for_message(int ms_timeout);
int TRT_GUEST_ABI vx_destroy_message(void* message);
int TRT_GUEST_ABI vx_issue_request3(void* request, int* request_count);
int TRT_GUEST_ABI vx_req_connector_create_create(void** req);
int TRT_GUEST_ABI vx_req_account_anonymous_login_create(void** req);
int TRT_GUEST_ABI vx_req_sessiongroup_add_session_create(void** req);
int TRT_GUEST_ABI vx_req_connector_mute_local_mic_create(void** req);
int TRT_GUEST_ABI vx_req_connector_get_local_audio_info_create(void** req);
int TRT_GUEST_ABI vx_req_aux_get_capture_devices_create(void** req);
const char* TRT_GUEST_ABI vx_get_error_string(int code);
const char* TRT_GUEST_ABI vx_get_sdk_version_info(void);
char* TRT_GUEST_ABI vx_get_random_user_id(const char* prefix);
int TRT_GUEST_ABI vx_free(char* p);
char* TRT_GUEST_ABI vx_debug_generate_token(const char*, long long, const char*,
                                            unsigned long long, const char*,
                                            const char*, const char*,
                                            const unsigned char*, size_t);
int TRT_GUEST_ABI PFInitialize(void* queue);
int TRT_GUEST_ABI PFServiceConfigCreateHandle(const char* endpoint,
                                              const char* title_id, void** out);
int TRT_GUEST_ABI PFServiceConfigDuplicateHandle(void* handle, void** out);
int TRT_GUEST_ABI PFServiceConfigCloseHandle(void* handle);
int TRT_GUEST_ABI PFAuthenticationLoginWithCustomIDAsync(void* config,
                                                         const void* request,
                                                         void* async_block);
int TRT_GUEST_ABI PFAuthenticationLoginWithCustomIDGetResultSize(
    void* async_block, size_t* size_out);
int TRT_GUEST_ABI PFAuthenticationLoginWithCustomIDGetResult(
    void* async_block, void** entity_out, size_t buffer_size, void* buffer,
    const void** result_out, size_t* used_out);
int TRT_GUEST_ABI PFEntityGetEntityTokenAsync(void* handle, void* async_block);
int TRT_GUEST_ABI XAsyncGetStatus(void* block, int wait);
int TRT_GUEST_ABI PFMultiplayerInitialize(const void* config, void** handle_out);
int TRT_GUEST_ABI PFMultiplayerUninitialize(void* handle);
int TRT_GUEST_ABI PFMultiplayerSetEntityToken(void* handle,
                                              const void* entity_key,
                                              const char* token);
int TRT_GUEST_ABI PFMultiplayerCreateAndJoinLobby(
    void* handle, const void* creator, const void* create_config,
    const void* join_config, void* async_context, void** lobby_out);
int TRT_GUEST_ABI PFMultiplayerJoinLobby(void* handle, const void* new_member,
                                         const char* connection_string,
                                         const void* join_config,
                                         void* async_context, void** lobby_out);
int TRT_GUEST_ABI PFMultiplayerFindLobbies(void* handle,
                                           const void* searching_entity,
                                           const void* search_config,
                                           void* async_context);
int TRT_GUEST_ABI PFMultiplayerStartProcessingLobbyStateChanges(
    void* handle, unsigned* count_out, const void* const** changes_out);
int TRT_GUEST_ABI PFMultiplayerFinishProcessingLobbyStateChanges(
    void* handle, unsigned count, const void* const* changes);
int TRT_GUEST_ABI PFMultiplayerCreateMatchmakingTicket(
    void* handle, const void* creator, const void* config, void* async_context,
    void** ticket_out);
int TRT_GUEST_ABI PFLobbyGetConnectionString(void* lobby, const char** out);
int TRT_GUEST_ABI PFLobbyGetMembers(void* lobby, unsigned* count_out,
                                    const void** members_out);
int TRT_GUEST_ABI PFLobbySetCustomContext(void* lobby, void* context);
int TRT_GUEST_ABI PFLobbyGetCustomContext(void* lobby, void** context_out);
void* TRT_GUEST_ABI party_GetSingleton(void);
unsigned TRT_GUEST_ABI party_Initialize_title(void* self, const char* title_id);
unsigned TRT_GUEST_ABI party_Initialize_config(void* self, const void* config);
void TRT_GUEST_ABI party_Cleanup(void* self);
unsigned TRT_GUEST_ABI party_CreateLocalUser_v1(void* self,
                                                const char* entity_id,
                                                const char* entity_token,
                                                void** user_out);
unsigned TRT_GUEST_ABI party_CreateNewNetwork(
    void* self, const void* local_user, const void* network_config,
    unsigned region_count, const void* regions, const void* invitation_config,
    void* async_identifier, void* network_descriptor,
    char* applied_invitation_id);
unsigned TRT_GUEST_ABI party_StartProcessingStateChanges(
    void* self, unsigned* count_out, const void* const** changes_out);
unsigned TRT_GUEST_ABI party_GetErrorMessage(unsigned error,
                                            const char** message_out);
int TRT_GUEST_ABI eos_Initialize(const void* options);
int TRT_GUEST_ABI eos_Shutdown(void);
const char* TRT_GUEST_ABI eos_GetVersion(void);
void* TRT_GUEST_ABI eos_Platform_Create(const void* options);
void TRT_GUEST_ABI eos_Platform_Release(void* handle);
void TRT_GUEST_ABI eos_Platform_Tick(void* handle);
int TRT_GUEST_ABI eos_Platform_CheckForLauncherAndRestart(void* handle);
void* TRT_GUEST_ABI eos_Platform_GetAuthInterface(void* handle);
void* TRT_GUEST_ABI eos_Platform_GetAntiCheatClientInterface(void* handle);
void TRT_GUEST_ABI eos_Auth_Login(void* handle, const void* opts, void* client_data, void* cb);
void TRT_GUEST_ABI galaxy_Init(const void* opts);
void TRT_GUEST_ABI galaxy_Shutdown(void);
int TRT_GUEST_ABI galaxy_IsSignedIn(void);

struct BinkHeader {
  unsigned int Width;
  unsigned int Height;
  unsigned int Frames;
  unsigned int FrameNum;
  unsigned int LastFrameNum;
  unsigned int FrameRate;
  unsigned int FrameRateDiv;
  unsigned int ReadError;
  unsigned int OpenFlags;
  unsigned int BinkType;
  unsigned int Size;
  unsigned int FrameSize;
  unsigned int SndSize;
  // Real BINK layout (BinkSDK bink.h) through NumTracks: the bridge now
  // publishes NumTracks at offset 216, not at the old compact 52.
  struct BinkRect {
    int left, top, width, height;
  } FrameRects[8];
  int NumRects;
  void* FrameBuffers;
  void* MaskPlane;
  unsigned int MaskPitch;
  unsigned int MaskLength;
  unsigned int LargestFrameSize;
  unsigned int InternalFrames;
  int NumTracks;
};
void* TRT_GUEST_ABI bink_BinkOpen(const void* file, unsigned flags);
void* TRT_GUEST_ABI bink_BinkOpenDirect(const char* name, unsigned flags);
int TRT_GUEST_ABI bink_BinkClose(void* bnk);
int TRT_GUEST_ABI bink_BinkDoFrame(void* bnk);
int TRT_GUEST_ABI bink_BinkNextFrame(void* bnk);
int TRT_GUEST_ABI bink_BinkWait(void* bnk);
int TRT_GUEST_ABI bink_BinkShouldSkip(void* bnk);
unsigned TRT_GUEST_ABI bink_BinkGetFrameNum(void* bnk);
int TRT_GUEST_ABI bink_BinkGoto(void* bnk, unsigned frame, int flags);
int TRT_GUEST_ABI bink_BinkCopyToBuffer(void* bnk, void* buf, int pitch, int desth, int destx, int desty, unsigned flags);
int TRT_GUEST_ABI bink_BinkPause(void* bnk, int pause);
int TRT_GUEST_ABI bink_BinkSetVolume(void* bnk, int track, int volume);
int TRT_GUEST_ABI bink_BinkSetSoundTrack(void* bnk, int track);
void* TRT_GUEST_ABI bink_BinkAllocateFrameBuffers(void* bnk, void* fb);
void TRT_GUEST_ABI bink_BinkFreeFrameBuffers(void* bnk);
void TRT_GUEST_ABI bink_BinkRegisterFrameBuffers(void* bnk, void* fb);
int TRT_GUEST_ABI bink_BinkControlBackgroundIO(void* bnk, unsigned control);
unsigned int TRT_GUEST_ABI bink_BinkSetIOSize(unsigned int size);
int TRT_GUEST_ABI bink_BinkStartAsyncThread(int thread_num, void* param);
int TRT_GUEST_ABI bink_BinkWaitStopAsyncThread(int thread_num);
int TRT_GUEST_ABI bink_BinkDoFrameAsyncMulti(void* bnk, unsigned int flags, void* out);
int TRT_GUEST_ABI bink_BinkDoFrameAsyncWait(void* bnk, unsigned int max_wait);

int TRT_GUEST_ABI miles_AIL_startup(void);
int TRT_GUEST_ABI miles_AIL_shutdown(void);
void* TRT_GUEST_ABI miles_AIL_allocate_sample_handle(void* dig);
int TRT_GUEST_ABI miles_AIL_free_sample_handle(void* sam);
void* TRT_GUEST_ABI miles_AIL_open_stream(void* dig, const char* filename, int stream_flags);
int TRT_GUEST_ABI miles_AIL_sample_status(void* sam);
int TRT_GUEST_ABI miles_AIL_load_sample_buffer(void* sam, unsigned index, const void* data, unsigned len);
int TRT_GUEST_ABI miles_AIL_start_sample(void* sam);
int TRT_GUEST_ABI miles_AIL_init_sample(void* sam, int format);
int TRT_GUEST_ABI miles_AIL_end_sample(void* sam);
int TRT_GUEST_ABI miles_AIL_set_sample_buffer_count(void* sam, int count);
int TRT_GUEST_ABI miles_AIL_sample_buffer_available(void* sam);
int TRT_GUEST_ABI miles_AIL_sample_buffer_info(void* sam, void* pos, void* len,
                                               void* max_len, void* pool_len,
                                               void* buffer);
unsigned TRT_GUEST_ABI miles_AIL_sample_user_data(void* sam, int idx);
int TRT_GUEST_ABI miles_AIL_set_sample_user_data(void* sam, int idx, unsigned val);
int TRT_GUEST_ABI miles_AIL_set_sample_channel_levels(void* sam, float l1,
                                                       float l2, float l3, float l4);
int TRT_GUEST_ABI miles_AIL_set_sample_playback_rate(void* sam, int rate);
int TRT_GUEST_ABI miles_AIL_minimum_sample_buffer_size(void* dig, int rate, int format);
int TRT_GUEST_ABI miles_AIL_register_EOB_callback(void* sam, void* cb);
int TRT_GUEST_ABI miles_AIL_set_sample_volume(void* sam, int vol);
int TRT_GUEST_ABI miles_AIL_set_sample_pan(void* sam, int pan);
int TRT_GUEST_ABI miles_AIL_set_sample_loop_count(void* sam, int count);
int TRT_GUEST_ABI miles_AIL_set_sample_type(void* sam, int format, unsigned flags);
int TRT_GUEST_ABI miles_AIL_set_sample_address(void* sam, const void* start, unsigned len);
int TRT_GUEST_ABI miles_AIL_set_sample_position(void* sam, unsigned pos);
unsigned TRT_GUEST_ABI miles_AIL_sample_position(void* sam);
int TRT_GUEST_ABI miles_AIL_sample_volume(void* sam);
int TRT_GUEST_ABI miles_AIL_sample_pan(void* sam);
int TRT_GUEST_ABI miles_AIL_sample_playback_rate(void* sam);
int TRT_GUEST_ABI miles_AIL_sample_loop_count(void* sam);
int TRT_GUEST_ABI miles_AIL_sample_volume_pan(void* sam, float* vol, float* pan);
int TRT_GUEST_ABI miles_AIL_set_sample_volume_level(void* sam, float vol);
float TRT_GUEST_ABI miles_AIL_sample_volume_level(void* sam);
int TRT_GUEST_ABI miles_AIL_sample_channel_levels(void* sam, float* levels, int n);
int TRT_GUEST_ABI miles_AIL_set_sample_loop_block(void* sam, int loop_start, int loop_end);
void* TRT_GUEST_ABI miles_AIL_register_SOB_callback(void* sam, void* cb);
void* TRT_GUEST_ABI miles_AIL_register_EOS_callback(void* sam, void* cb);
int TRT_GUEST_ABI miles_AIL_sample_ms_position(void* sam, int* total_ms, int* current_ms);
int TRT_GUEST_ABI miles_AIL_set_sample_ms_position(void* sam, int ms);
int TRT_GUEST_ABI miles_AIL_active_sample_count(void* dig);
int TRT_GUEST_ABI miles_AIL_set_digital_master_volume(void* dig, int vol);
int TRT_GUEST_ABI miles_AIL_digital_master_volume(void* dig);
int TRT_GUEST_ABI miles_AIL_lock(void);
int TRT_GUEST_ABI miles_AIL_unlock(void);
int TRT_GUEST_ABI miles_AIL_service(void);
int TRT_GUEST_ABI miles_AIL_digital_latency(void* dig);
void* TRT_GUEST_ABI miles_AIL_3D_provider_open(void* dig, const char* name);
const char* TRT_GUEST_ABI miles_AIL_last_error(void);
int TRT_GUEST_ABI miles_AIL_set_error(const char* msg);
const char* TRT_GUEST_ABI bink_BinkGetError(void);
int TRT_GUEST_ABI bink_BinkGetRects(void* bnk, unsigned flags);
unsigned TRT_GUEST_ABI bink_BinkGetKeyFrame(void* bnk, unsigned frame, int flags);
void TRT_GUEST_ABI bink_BinkGetRealtime(void* bnk, void* rt);

int TRT_GUEST_ABI cri_CriAtom_Initialize(const void* config);
int TRT_GUEST_ABI cri_CriAtom_Finalize(void);
int TRT_GUEST_ABI cri_criAtomEx_Initialize(const void* config, void* work, int work_size);
void TRT_GUEST_ABI cri_criAtomEx_Finalize(void);
int TRT_GUEST_ABI cri_criAtomEx_IsInitialized(void);
int TRT_GUEST_ABI cri_criAtomEx_RegisterAcfFile(void* binder, const char* path, void* work, int work_size);
void* TRT_GUEST_ABI cri_criAtomExPlayer_Create(const void* config, void* work, int work_size);
void TRT_GUEST_ABI cri_criAtomExPlayer_Destroy(void* player);
void TRT_GUEST_ABI cri_criAtomExPlayer_SetCueId(void* player, void* acb, unsigned cue_id);
void TRT_GUEST_ABI cri_criAtomExPlayer_SetCueName(void* player, void* acb, const char* name);
void TRT_GUEST_ABI cri_criAtomExPlayer_SetFile(void* player, void* binder, const char* path);
unsigned TRT_GUEST_ABI cri_criAtomExPlayer_Start(void* player);
void TRT_GUEST_ABI cri_criAtomExPlayer_Stop(void* player);
void TRT_GUEST_ABI cri_criAtomExPlayer_Pause(void* player, int sw);
int TRT_GUEST_ABI cri_criAtomExPlayer_IsPaused(void* player);
int TRT_GUEST_ABI cri_criAtomExPlayer_GetStatus(void* player);
void TRT_GUEST_ABI cri_criAtomExPlayer_SetVolume(void* player, float vol);
float TRT_GUEST_ABI cri_criAtomExPlayer_GetVolume(void* player);
int TRT_GUEST_ABI cri_criAtomExPlayback_GetStatus(unsigned id);
void TRT_GUEST_ABI cri_criAtomExPlayback_Stop(unsigned id);
void* TRT_GUEST_ABI cri_criAtomExAcb_LoadAcbFile(void* acb_binder, const char* acb_path, void* awb_binder, const char* awb_path, void* work, int work_size);
void TRT_GUEST_ABI cri_criAtomExAcb_Release(void* acb);
int TRT_GUEST_ABI cri_criAtomExAcb_GetNumCues(void* acb);
int TRT_GUEST_ABI cri_CriMana_Initialize(const void* config);
int TRT_GUEST_ABI cri_CriMana_Finalize(void);
int TRT_GUEST_ABI cri_criMana_Initialize(const void* config, void* work, int work_size);
void TRT_GUEST_ABI cri_criMana_Finalize(void);
void* TRT_GUEST_ABI cri_criManaPlayer_Create(const void* config, void* work, int work_size);
void TRT_GUEST_ABI cri_criManaPlayer_Destroy(void* player);
void TRT_GUEST_ABI cri_criManaPlayer_SetFile(void* player, void* binder, const char* path);
void TRT_GUEST_ABI cri_criManaPlayer_Start(void* player);
void TRT_GUEST_ABI cri_criManaPlayer_Stop(void* player);
int TRT_GUEST_ABI cri_criManaPlayer_GetStatus(void* player);
void TRT_GUEST_ABI cri_criFs_Initialize(const void* config, void* work, int work_size);
void TRT_GUEST_ABI cri_criFs_Finalize(void);
void* TRT_GUEST_ABI cri_criFsBinder_Create(const void* config, void* work, int work_size);
void TRT_GUEST_ABI cri_criFsBinder_Destroy(void* binder);
int TRT_GUEST_ABI cri_criFsBinder_BindFile(void* binder, void* src, const char* path, void* work, int work_size, unsigned* bind_id);
int TRT_GUEST_ABI cri_criFsBinder_GetStatus(void* binder, int* status);

// DirectStorage
int trt_bridge_register_dstorage(void);
long TRT_GUEST_ABI dstorage_DStorageGetFactory(const void* riid, void** ppv);
long TRT_GUEST_ABI dstorage_DStorageSetConfiguration(const void* config);
long TRT_GUEST_ABI dstorage_DStorageSetConfiguration1(const void* config);

// D3D9 PERF
int trt_bridge_register_d3d9(void);
void TRT_GUEST_ABI trt_D3DPERF_SetOptions(unsigned int opt);
int TRT_GUEST_ABI trt_D3DPERF_QueryRepeatFrame(void);
unsigned int TRT_GUEST_ABI trt_D3DPERF_GetStatus(void* dev);
}

// Wwise C++ mangled-surface callback capture (AK_EndOfEvent + bank cb).
static int g_wwise_cb_calls = 0;
static unsigned g_wwise_cb_type = 0;
static void* g_wwise_cb_cookie = nullptr;
static unsigned g_wwise_cb_playing = 0;
static unsigned g_wwise_cb_event = 0;
static unsigned long long g_wwise_cb_obj = 0;
struct WwiseCbInfo {
  void* pCookie;
  unsigned long long gameObjectID;
  unsigned playingID;
  unsigned eventID;
};
static void TRT_GUEST_ABI wwise_test_event_cb(unsigned type, void* info) {
  ++g_wwise_cb_calls;
  g_wwise_cb_type = type;
  const WwiseCbInfo* i = (const WwiseCbInfo*)info;
  if (i) {
    g_wwise_cb_cookie = i->pCookie;
    g_wwise_cb_obj = i->gameObjectID;
    g_wwise_cb_playing = i->playingID;
    g_wwise_cb_event = i->eventID;
  }
}
static int g_wwise_bank_cb_calls = 0;
static unsigned g_wwise_bank_id = 0;
static int g_wwise_bank_result = -1;
static void* g_wwise_bank_cookie = nullptr;
static void TRT_GUEST_ABI wwise_test_bank_cb_new(unsigned bank,
                                                 const void* mem, int result,
                                                 void* cookie) {
  (void)mem;
  ++g_wwise_bank_cb_calls;
  g_wwise_bank_id = bank;
  g_wwise_bank_result = result;
  g_wwise_bank_cookie = cookie;
}
static void TRT_GUEST_ABI wwise_test_bank_cb_old(unsigned bank,
                                                 const void* mem, int result,
                                                 int pool, void* cookie) {
  (void)mem;
  (void)pool;
  ++g_wwise_bank_cb_calls;
  g_wwise_bank_id = bank;
  g_wwise_bank_result = result;
  g_wwise_bank_cookie = cookie;
}

static int g_miles_sob_calls = 0;
static int g_miles_eos_calls = 0;
static int TRT_GUEST_ABI miles_sob_cb(void*) { ++g_miles_sob_calls; return 0; }
static int TRT_GUEST_ABI miles_eos_cb(void*) { ++g_miles_eos_calls; return 0; }

int main() {
  printf("test_middleware_bridges: audio & video middleware bridges\n");

  // 1. Wwise tests
  printf("-- Wwise (AK::SoundEngine)\n");
  CHECK(trt_bridge_register_wwise() == 0, "trt_bridge_register_wwise succeeds");
  CHECK(wwise_AK_SoundEngine_Init(nullptr, nullptr) == 0, "wwise Init succeeds");
  CHECK(wwise_AK_SoundEngine_IsInitialized() == 1, "wwise IsInitialized returns 1");

  // Memory manager
  void* mem = wwise_AK_MemoryMgr_Malloc(256);
  CHECK(mem != nullptr, "wwise MemoryMgr_Malloc returns valid memory");
  memset(mem, 0xAA, 256);
  CHECK(((unsigned char*)mem)[0] == 0xAA && ((unsigned char*)mem)[255] == 0xAA,
        "wwise allocated memory is writable");
  wwise_AK_MemoryMgr_Free(mem);
  CHECK(true, "wwise MemoryMgr_Free succeeds without fault");

  // FNV-1a hash
  unsigned hash_null = wwise_AK_SoundEngine_GetIDFromString(nullptr);
  unsigned hash_empty = wwise_AK_SoundEngine_GetIDFromString("");
  CHECK(hash_null == 0 && hash_empty == 0, "GetIDFromString returns 0 for null/empty");

  unsigned hash1 = wwise_AK_SoundEngine_GetIDFromString("Play_Footstep");
  unsigned hash2 = wwise_AK_SoundEngine_GetIDFromString("play_footstep");
  unsigned hash3 = wwise_AK_SoundEngine_GetIDFromString("Stop_Music");
  CHECK(hash1 != 0, "GetIDFromString returns non-zero hash for valid string");
  CHECK(hash1 == hash2, "GetIDFromString is case-insensitive (Wwise convention)");
  CHECK(hash1 != hash3, "GetIDFromString generates distinct hashes for distinct events");

  // PostEvent
  unsigned play_id1 = wwise_AK_SoundEngine_PostEvent("Play_BGM", 1, 0, nullptr, nullptr);
  unsigned play_id2 = wwise_AK_SoundEngine_PostEvent("Play_SFX", 1, 0, nullptr, nullptr);
  CHECK(play_id1 != 0 && play_id2 != 0, "PostEvent returns valid non-zero playing ID");
  CHECK(play_id1 != play_id2, "PostEvent returns unique playing IDs");

  unsigned play_id3 = wwise_AK_SoundEngine_PostEventID(hash1, 1, 0, nullptr, nullptr);
  CHECK(play_id3 != 0, "PostEventID returns valid non-zero playing ID");

  // Real binary Wwise .bnk (BKHD + DIDX + DATA + HIRC) -> PCM submission test
  {
    static int wwise_cap_calls = 0;
    static u32 wwise_cap_bytes = 0, wwise_cap_rate = 0, wwise_cap_ch = 0;
    trt_audio_set_voice_hook(
        [](u64, const void*, u32 bytes, u32 rate, u32 ch, u32, u32, float, void*) -> int {
          ++wwise_cap_calls;
          wwise_cap_bytes = bytes;
          wwise_cap_rate = rate;
          wwise_cap_ch = ch;
          return 0;
        },
        nullptr);

    // Build a 16-bit mono WAV payload (128 frames @ 44100 Hz)
    u8 wav[44 + 256] = {};
    memcpy(wav, "RIFF", 4);
    u32 rsz = 36 + 256; memcpy(wav + 4, &rsz, 4);
    memcpy(wav + 8, "WAVEfmt ", 8);
    u32 fsz = 16; memcpy(wav + 16, &fsz, 4);
    u16 tag = 1, ch = 1, align = 2, bits = 16;
    u32 rate = 44100, br = 88200;
    memcpy(wav + 20, &tag, 2); memcpy(wav + 22, &ch, 2);
    memcpy(wav + 24, &rate, 4); memcpy(wav + 28, &br, 4);
    memcpy(wav + 32, &align, 2); memcpy(wav + 34, &bits, 2);
    memcpy(wav + 36, "data", 4);
    u32 dsz = 256; memcpy(wav + 40, &dsz, 4);
    for (int i = 0; i < 128; ++i) {
      short s = (short)(i * 120);
      memcpy(wav + 44 + i * 2, &s, 2);
    }

    // Build .bnk: BKHD + DIDX(media=9001) + DATA(wav) + HIRC(Sound 7001->9001, Action 8001->Play 7001, Event hash("Play_WwiseTest")->[8001])
    u8 bnk[1024] = {};
    size_t bp = 0;
    auto push4 = [&](const char* s) { memcpy(bnk + bp, s, 4); bp += 4; };
    auto push_u32 = [&](u32 v) { memcpy(bnk + bp, &v, 4); bp += 4; };
    auto push_u8 = [&](u8 v) { bnk[bp++] = v; };

    push4("BKHD"); push_u32(8); push_u32(134); push_u32(4242);
    push4("DIDX"); push_u32(12); push_u32(9001); push_u32(0); push_u32(sizeof(wav));
    push4("DATA"); push_u32(sizeof(wav)); memcpy(bnk + bp, wav, sizeof(wav)); bp += sizeof(wav);

    // HIRC chunk: 3 objects
    // Obj 1 (Sound, type=2): obj_sz = 4(id) + 9(body) = 13
    // Obj 2 (Action, type=3): obj_sz = 4(id) + 6(body) = 10
    // Obj 3 (Event, type=4): obj_sz = 4(id) + 5(u8 count=1 + u32 action_id) = 9
    const u32 hirc_sz = 4 + (5 + 13) + (5 + 10) + (5 + 9);
    const u32 ev_id = wwise_AK_SoundEngine_GetIDFromString("Play_WwiseTest");
    push4("HIRC"); push_u32(hirc_sz); push_u32(3);
    push_u8(2); push_u32(13); push_u32(7001); push_u32(0x00010001u); push_u8(0); push_u32(9001);
    push_u8(3); push_u32(10); push_u32(8001); push_u8(2); push_u8(4 /*Play*/); push_u32(7001);
    push_u8(4); push_u32(9); push_u32(ev_id); push_u8(1); push_u32(8001);

    u32 loaded_bid = 0;
    CHECK(wwise_AK_SoundEngine_LoadBankMemoryView(bnk, (u32)bp, &loaded_bid) == 0 && loaded_bid == 4242,
          "Wwise LoadBankMemoryView parses BKHD/DIDX/DATA/HIRC");
    CHECK(wwise_AK_SoundEngine_PostEvent("Play_WwiseTest", 10, 0, nullptr, nullptr) != 0,
          "Wwise PostEvent resolves HIRC Event->Action->Sound->Media");
    CHECK(wwise_AK_SoundEngine_RenderAudio(1) == 0, "Wwise RenderAudio flushes voices");
    CHECK(wwise_cap_calls == 1 && wwise_cap_bytes == 256 && wwise_cap_rate == 44100 && wwise_cap_ch == 1,
          "Wwise decoded embedded .wem WAV and submitted PCM to host mixer");

    // HIRC RanSeqCntr (type=5) container + RTPC MasterVolume scaling check
    static float wwise_cap_vol = 0.0f;
    trt_audio_set_voice_hook(
        [](u64, const void*, u32 bytes, u32, u32, u32, u32, float vol, void*) -> int {
          ++wwise_cap_calls;
          wwise_cap_bytes = bytes;
          wwise_cap_vol = vol;
          return 0;
        },
        nullptr);
    u8 bnk2[1024] = {};
    size_t bp2 = 0;
    auto p4 = [&](const char* s) { memcpy(bnk2 + bp2, s, 4); bp2 += 4; };
    auto p32 = [&](u32 v) { memcpy(bnk2 + bp2, &v, 4); bp2 += 4; };
    auto p8 = [&](u8 v) { bnk2[bp2++] = v; };
    p4("BKHD"); p32(8); p32(134); p32(4243);
    p4("DIDX"); p32(12); p32(9002); p32(0); p32(sizeof(wav));
    p4("DATA"); p32(sizeof(wav)); memcpy(bnk2 + bp2, wav, sizeof(wav)); bp2 += sizeof(wav);
    // HIRC: Sound 7002->9002, RanSeqCntr 6001->[7002], Action 8002->Play 6001, Event Play_Cntr->[8002]
    const u32 ev2 = wwise_AK_SoundEngine_GetIDFromString("Play_Cntr");
    const u32 hsz2 = 4 + (5 + 13) + (5 + 12) + (5 + 10) + (5 + 9);
    p4("HIRC"); p32(hsz2); p32(4);
    p8(2); p32(13); p32(7002); p32(0x00010001u); p8(0); p32(9002);
    p8(5); p32(12); p32(6001); p32(1); p32(7002);
    p8(3); p32(10); p32(8002); p8(2); p8(4); p32(6001);
    p8(4); p32(9); p32(ev2); p8(1); p32(8002);
    u32 bid2 = 0;
    CHECK(wwise_AK_SoundEngine_LoadBankMemoryView(bnk2, (u32)bp2, &bid2) == 0 && bid2 == 4243,
          "Wwise parses HIRC RanSeqCntr container bank");
    wwise_AK_SoundEngine_SetRTPCValue("MasterVolume", 50.0f, 0, 0, 0);
    wwise_AK_SoundEngine_PostEvent("Play_Cntr", 10, 0, nullptr, nullptr);
    wwise_AK_SoundEngine_RenderAudio(1);
    CHECK(wwise_cap_calls == 2 && wwise_cap_bytes == 256 &&
              wwise_cap_vol > 0.49f && wwise_cap_vol < 0.51f,
          "Wwise resolves Event->Action->RanSeqCntr->Sound->Media and applies MasterVolume RTPC (50% -> 0.5)");
    wwise_AK_SoundEngine_SetRTPCValue("MasterVolume", 100.0f, 0, 0, 0);
    trt_audio_set_voice_hook(nullptr, nullptr);
  }


  // C++ mangled surface: AK::SoundEngine::* / MemoryMgr / StreamMgr /
  // MusicEngine names a native title imports from AkSoundEngine.dll.
  {
    printf("-- Wwise C++ mangled table\n");
    static const char* k_mangled[] = {
        "?IsInitialized@SoundEngine@AK@@YA_NXZ",
        "?Init@SoundEngine@AK@@YA?AW4AKRESULT@@PEAUAkInitSettings@@PEAUAkPlatformInitSettings@@@Z",
        "?Term@SoundEngine@AK@@YAXXZ",
        "?RenderAudio@SoundEngine@AK@@YA?AW4AKRESULT@@_N@Z",
        "?GetIDFromString@SoundEngine@AK@@YAIPEBD@Z",
        "?RegisterGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@_KPEBD@Z",
        "?UnregisterGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@_K@Z",
        "?SetPosition@SoundEngine@AK@@YA?AW4AKRESULT@@_KAEBUAkSoundPosition@@@Z",
        "?SetListenerPosition@SoundEngine@AK@@YA?AW4AKRESULT@@AEBUAkListenerPosition@@I@Z",
        "?SetRTPCValue@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDM_KHW4AkCurveInterpolation@@_N@Z",
        "?SetRTPCValue@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDM_KHW4AkCurveInterpolation@@@Z",
        "?SetState@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD0@Z",
        "?SetSwitch@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD0_K@Z",
        "?PostEvent@SoundEngine@AK@@YAII_KIP6AXW4AkCallbackType@@PEAUAkCallbackInfo@@@ZPEAXIPEAUAkExternalSourceInfo@@I@Z",
        "?PostEvent@SoundEngine@AK@@YAIPEBD_KIP6AXW4AkCallbackType@@PEAUAkCallbackInfo@@@ZPEAXIPEAUAkExternalSourceInfo@@I@Z",
        "?StopAll@SoundEngine@AK@@YAX_K@Z",
        "?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDAEAI@Z",
        "?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDP6AXIPEBXW43@PEAX@Z3AEAI@Z",
        "?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDP6AXIPEBXW43@HPEAX@Z3AEAI@Z",
        "?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDPEBX@Z",
        "?GetState@Query@SoundEngine@AK@@YA?AW4AKRESULT@@IAEAI@Z",
        "?Malloc@MemoryMgr@AK@@YAPEAXH_K@Z",
        "?Free@MemoryMgr@AK@@YAXHPEAX@Z",
        "?Create@StreamMgr@AK@@YAPEAVIAkStreamMgr@2@AEBUAkStreamMgrSettings@@@Z",
        "?Get@IAkStreamMgr@AK@@SAPEAV12@XZ",
        "?Init@MusicEngine@AK@@YA?AW4AKRESULT@@PEBUAkMusicSettings@@@Z",
    };
    bool all_resolve = true;
    for (const char* sym : k_mangled) {
      if (!trt_resolve_export("AkSoundEngine.dll", sym, 0)) {
        printf("  missing mangled export: %s\n", sym);
        all_resolve = false;
      }
    }
    CHECK(all_resolve, "Wwise C++ mangled names resolve on AkSoundEngine.dll");
    CHECK(trt_resolve_export("AkMemoryMgr.dll",
                             "?Malloc@MemoryMgr@AK@@YAPEAXH_K@Z", 0) != nullptr,
          "AK::MemoryMgr::Malloc resolves on AkMemoryMgr.dll");
    CHECK(trt_resolve_export("AkStreamMgr.dll",
                             "?Create@StreamMgr@AK@@YAPEAVIAkStreamMgr@2@AEBUAkStreamMgrSettings@@@Z",
                             0) != nullptr,
          "AK::StreamMgr::Create resolves on AkStreamMgr.dll");
    // Wrong-arity spellings stay absent (no such SDK overload).
    CHECK(trt_resolve_export("AkSoundEngine.dll",
                             "?PostEvent@SoundEngine@AK@@YAIPEBD_K@Z", 0) == nullptr,
          "2-arg PostEvent mangling absent");
    CHECK(trt_resolve_export("AkSoundEngine.dll",
                             "?SetRTPCValue@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDM_K@Z",
                             0) == nullptr,
          "3-arg SetRTPCValue mangling absent");

    typedef unsigned (TRT_GUEST_ABI *PostEventFn)(unsigned, unsigned long long,
                                                  unsigned, void*, void*,
                                                  unsigned, void*, unsigned);
    typedef int (TRT_GUEST_ABI *RenderAudioFn)(bool);
    auto cpp_post = (PostEventFn)trt_resolve_export(
        "AkSoundEngine.dll",
        "?PostEvent@SoundEngine@AK@@YAII_KIP6AXW4AkCallbackType@@PEAUAkCallbackInfo@@@ZPEAXIPEAUAkExternalSourceInfo@@I@Z",
        0);
    auto cpp_render = (RenderAudioFn)trt_resolve_export(
        "AkSoundEngine.dll", "?RenderAudio@SoundEngine@AK@@YA?AW4AKRESULT@@_N@Z",
        0);
    CHECK(cpp_post != nullptr && cpp_render != nullptr,
          "mangled PostEvent/RenderAudio pointers resolved");

    // AK_EndOfEvent callback: queued at PostEvent, delivered by RenderAudio
    // with cookie/playing/event/game-object intact.
    static int cookie_sentinel = 0;
    const unsigned ev = wwise_AK_SoundEngine_GetIDFromString("Play_WwiseTest");
    g_wwise_cb_calls = 0;
    const unsigned pid = cpp_post(ev, 0x1122334455ull, 0x0001 /*AK_EndOfEvent*/,
                                  (void*)&wwise_test_event_cb,
                                  (void*)&cookie_sentinel, 0, nullptr, 0);
    CHECK(pid != 0, "mangled PostEvent returns playing ID");
    CHECK(g_wwise_cb_calls == 0, "EndOfEvent not fired before RenderAudio");
    CHECK(cpp_render(true) == 0, "mangled RenderAudio succeeds");
    CHECK(g_wwise_cb_calls == 1 && g_wwise_cb_type == 0x0001 &&
              g_wwise_cb_cookie == (void*)&cookie_sentinel &&
              g_wwise_cb_playing == pid && g_wwise_cb_event == ev &&
              g_wwise_cb_obj == 0x1122334455ull,
          "EndOfEvent callback delivered with cookie/playing/event/object");

    // CancelEventCallback suppresses delivery.
    typedef void (TRT_GUEST_ABI *CancelCbFn)(unsigned);
    auto cpp_cancel = (CancelCbFn)trt_resolve_export(
        "AkSoundEngine.dll", "?CancelEventCallback@SoundEngine@AK@@YAXI@Z", 0);
    const unsigned pid2 = cpp_post(ev, 7, 0x0001, (void*)&wwise_test_event_cb,
                                   nullptr, 0, nullptr, 0);
    cpp_cancel(pid2);
    cpp_render(true);
    CHECK(g_wwise_cb_calls == 1, "CancelEventCallback suppresses EndOfEvent");

    // Async LoadBank bank callbacks, both callback signatures.
    typedef int (TRT_GUEST_ABI *LoadBankCbFn)(const char*, void*, void*,
                                              unsigned*);
    auto cpp_load_new = (LoadBankCbFn)trt_resolve_export(
        "AkSoundEngine.dll",
        "?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDP6AXIPEBXW43@PEAX@Z3AEAI@Z",
        0);
    auto cpp_load_old = (LoadBankCbFn)trt_resolve_export(
        "AkSoundEngine.dll",
        "?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDP6AXIPEBXW43@HPEAX@Z3AEAI@Z",
        0);
    g_wwise_bank_cb_calls = 0;
    unsigned async_bid = 0;
    CHECK(cpp_load_new("AsyncTest.bnk", (void*)&wwise_test_bank_cb_new,
                       (void*)&cookie_sentinel, &async_bid) == 0 &&
              async_bid != 0,
          "mangled async LoadBank (new cb) loads");
    CHECK(g_wwise_bank_cb_calls == 1 && g_wwise_bank_result == 0 &&
              g_wwise_bank_id == async_bid &&
              g_wwise_bank_cookie == (void*)&cookie_sentinel,
          "bank callback (new signature) completed with id/result/cookie");
    unsigned async_bid2 = 0;
    CHECK(cpp_load_old("AsyncTest2.bnk", (void*)&wwise_test_bank_cb_old,
                       (void*)&cookie_sentinel, &async_bid2) == 0,
          "mangled async LoadBank (old cb) loads");
    CHECK(g_wwise_bank_cb_calls == 2 && g_wwise_bank_id == async_bid2 &&
              g_wwise_bank_cookie == (void*)&cookie_sentinel,
          "bank callback (old 5-arg signature) completed");

    // Position / state / RTPC round-trips through mangled names.
    typedef int (TRT_GUEST_ABI *SetPosFn)(unsigned long long, const void*);
    typedef int (TRT_GUEST_ABI *GetPosFn)(unsigned long long, void*);
    auto cpp_setpos = (SetPosFn)trt_resolve_export(
        "AkSoundEngine.dll",
        "?SetPosition@SoundEngine@AK@@YA?AW4AKRESULT@@_KAEBUAkSoundPosition@@@Z",
        0);
    auto cpp_getpos = (GetPosFn)trt_resolve_export(
        "AkSoundEngine.dll",
        "?GetPosition@Query@SoundEngine@AK@@YA?AW4AKRESULT@@_KAEAUAkSoundPosition@@@Z",
        0);
    float pos_in[9] = {1, 2, 3, 0, 0, 1, 0, 1, 0};
    float pos_out[9] = {};
    CHECK(cpp_setpos(42, pos_in) == 0 && cpp_getpos(42, pos_out) == 0 &&
              pos_out[0] == 1 && pos_out[1] == 2 && pos_out[2] == 3,
          "mangled SetPosition/Query::GetPosition round-trip");

    typedef int (TRT_GUEST_ABI *SetStateFn)(const char*, const char*);
    typedef int (TRT_GUEST_ABI *GetStateFn)(unsigned, unsigned*);
    auto cpp_setstate = (SetStateFn)trt_resolve_export(
        "AkSoundEngine.dll", "?SetState@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD0@Z",
        0);
    auto cpp_getstate = (GetStateFn)trt_resolve_export(
        "AkSoundEngine.dll", "?GetState@Query@SoundEngine@AK@@YA?AW4AKRESULT@@IAEAI@Z",
        0);
    unsigned state_out = 0;
    CHECK(cpp_setstate("GameState", "Combat") == 0 &&
              cpp_getstate(wwise_AK_SoundEngine_GetIDFromString("GameState"),
                           &state_out) == 0 &&
              state_out == wwise_AK_SoundEngine_GetIDFromString("Combat"),
          "mangled SetState/Query::GetState round-trip");

    // MemoryMgr mangled alloc/free + alignment.
    typedef void* (TRT_GUEST_ABI *MmMallocFn)(int, unsigned long long);
    typedef void (TRT_GUEST_ABI *MmFreeFn)(int, void*);
    typedef void* (TRT_GUEST_ABI *MmMalignFn)(int, unsigned long long, unsigned);
    auto cpp_malloc = (MmMallocFn)trt_resolve_export(
        "AkMemoryMgr.dll", "?Malloc@MemoryMgr@AK@@YAPEAXH_K@Z", 0);
    auto cpp_free = (MmFreeFn)trt_resolve_export(
        "AkMemoryMgr.dll", "?Free@MemoryMgr@AK@@YAXHPEAX@Z", 0);
    auto cpp_malign = (MmMalignFn)trt_resolve_export(
        "AkMemoryMgr.dll", "?Malign@MemoryMgr@AK@@YAPEAXH_KI@Z", 0);
    void* mm = cpp_malloc(0, 128);
    void* ma = cpp_malign(0, 64, 64);
    CHECK(mm != nullptr && ma != nullptr &&
              ((uintptr_t)ma % 64) == 0,
          "mangled MemoryMgr Malloc/Malign (64B aligned)");
    memset(mm, 0x5A, 128);
    memset(ma, 0xA5, 64);
    cpp_free(0, mm);
    cpp_free(0, ma);
    CHECK(true, "mangled MemoryMgr Free succeeds without fault");
  }

  // Unity Wwise integration: the managed AkSoundEngine binding imports the
  // CSharp_* entry points from AkSoundEngine.dll (EntryPoint="CSharp_*")
  // instead of the MSVC-mangled AK::SoundEngine::* names. A title's import
  // table must bind every high-frequency call, and the x86 dispatcher must
  // have an exact arity for each or it would pop the guest return address.
  {
    printf("-- Wwise Unity CSharp_* P/Invoke surface\n");
    static const struct { const char* sym; int arity; } k_csharp[] = {
        {"CSharp_Init", 2},
        {"CSharp_Term", 0},
        {"CSharp_IsInitialized", 0},
        {"CSharp_RenderAudio", 1},
        {"CSharp_GetDefaultInitSettings", 1},
        {"CSharp_GetDefaultPlatformInitSettings", 1},
        {"CSharp_GetIDFromString", 1},
        {"CSharp_GetBankIDFromString", 1},
        {"CSharp_RegisterGameObj", 2},
        {"CSharp_UnregisterGameObj", 1},
        {"CSharp_UnregisterAllGameObj", 0},
        {"CSharp_SetPosition", 2},
        {"CSharp_SetDefaultListeners", 2},
        {"CSharp_LoadBank", 2},
        {"CSharp_LoadBankID", 1},
        {"CSharp_LoadBankMemoryView", 3},
        {"CSharp_LoadBankMemoryCopy", 3},
        {"CSharp_UnloadBank", 2},
        {"CSharp_UnloadBankID", 2},
        {"CSharp_ClearBanks", 0},
        {"CSharp_PostEvent", 5},
        {"CSharp_PostEventID", 5},
        {"CSharp_StopAll", 1},
        {"CSharp_StopPlayingID", 3},
        {"CSharp_SetRTPCValue", 5},
        {"CSharp_SetRTPCValueID", 5},
        {"CSharp_SetState", 2},
        {"CSharp_SetStateID", 2},
        {"CSharp_SetSwitch", 3},
        {"CSharp_SetSwitchID", 3},
        {"CSharp_SetGameObjectOutputBusVolume", 3},
    };
    bool all_resolve = true;
    for (const auto& e : k_csharp) {
      if (!trt_resolve_export("AkSoundEngine.dll", e.sym, 0)) {
        printf("  missing Unity export: %s\n", e.sym);
        all_resolve = false;
      }
      const int arity = trt_abi_arg_count("AkSoundEngine.dll", e.sym);
      if (arity != e.arity) {
        printf("  bad x86 arity for %s: %d (want %d)\n", e.sym, arity, e.arity);
        all_resolve = false;
      }
    }
    CHECK(all_resolve,
          "every Unity CSharp_* export resolves with an exact x86 arity");

    typedef int (TRT_GUEST_ABI *CsInitFn)(void*, void*);
    typedef void (TRT_GUEST_ABI *CsTermFn)(void);
    typedef unsigned (TRT_GUEST_ABI *CsIsInitFn)(void);
    typedef int (TRT_GUEST_ABI *CsRenderFn)(int);
    typedef unsigned (TRT_GUEST_ABI *CsGetIdFn)(const char*);
    typedef int (TRT_GUEST_ABI *CsRegisterFn)(u32, const char*);
    typedef int (TRT_GUEST_ABI *CsUnregisterFn)(u32);
    typedef int (TRT_GUEST_ABI *CsSetRtpcFn)(const char*, float, u32, int, int);
    typedef int (TRT_GUEST_ABI *CsSetStateFn)(const char*, const char*);
    typedef int (TRT_GUEST_ABI *CsSetSwitchFn)(const char*, const char*, u32);
    typedef int (TRT_GUEST_ABI *CsSetPosFn)(u32, const void*);
    typedef int (TRT_GUEST_ABI *CsLoadMemFn)(const void*, u32, u32*);
    typedef int (TRT_GUEST_ABI *CsLoadNameFn)(const char*, u32*);
    typedef int (TRT_GUEST_ABI *CsUnloadNameFn)(const char*, const void*);
    typedef unsigned (TRT_GUEST_ABI *CsPostFn)(const char*, u32, u32, void*, void*);
    typedef int (TRT_GUEST_ABI *CsStopAllFn)(u32);
    typedef int (TRT_GUEST_ABI *CsSetRtpcIdFn)(u32, float, u32, int, int);
    typedef int (TRT_GUEST_ABI *CsSetStateIdFn)(u32, u32);
    typedef int (TRT_GUEST_ABI *CsSetSwitchIdFn)(u32, u32, u32);

    auto cs_init = (CsInitFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_Init", 0);
    auto cs_term = (CsTermFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_Term", 0);
    auto cs_isinit = (CsIsInitFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_IsInitialized", 0);
    auto cs_render = (CsRenderFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_RenderAudio", 0);
    auto cs_getid = (CsGetIdFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_GetIDFromString", 0);
    auto cs_getbankid = (CsGetIdFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_GetBankIDFromString", 0);
    auto cs_register = (CsRegisterFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_RegisterGameObj", 0);
    auto cs_unregister = (CsUnregisterFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_UnregisterGameObj", 0);
    auto cs_setrtpc = (CsSetRtpcFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_SetRTPCValue", 0);
    auto cs_setstate = (CsSetStateFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_SetState", 0);
    auto cs_setswitch = (CsSetSwitchFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_SetSwitch", 0);
    auto cs_setpos = (CsSetPosFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_SetPosition", 0);
    auto cs_loadmem = (CsLoadMemFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_LoadBankMemoryView", 0);
    auto cs_loadname = (CsLoadNameFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_LoadBank", 0);
    auto cs_unloadname = (CsUnloadNameFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_UnloadBank", 0);
    auto cs_post = (CsPostFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_PostEvent", 0);
    auto cs_stopall = (CsStopAllFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_StopAll", 0);
    auto cs_setrtpcid = (CsSetRtpcIdFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_SetRTPCValueID", 0);
    auto cs_setstateid = (CsSetStateIdFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_SetStateID", 0);
    auto cs_setswitchid = (CsSetSwitchIdFn)trt_resolve_export("AkSoundEngine.dll", "CSharp_SetSwitchID", 0);

    // Unity lifecycle: Init -> IsInitialized.
    CHECK(cs_init(nullptr, nullptr) == 0 && cs_isinit() == 1,
          "CSharp_Init/CSharp_IsInitialized report initialized");
    CHECK(cs_getid("Play_UnityTest") == wwise_AK_SoundEngine_GetIDFromString("Play_UnityTest") &&
              cs_getid("play_unitytest") == cs_getid("Play_UnityTest"),
          "CSharp_GetIDFromString matches the Wwise FNV-1 hash (case-insensitive)");
    CHECK(cs_getbankid("UnityBank") == cs_getid("UnityBank"),
          "CSharp_GetBankIDFromString shares the string hash");

    // Game object + RTPC / State / Switch / position wiring.
    const u32 unity_obj = 0x55AA;
    CHECK(cs_register(unity_obj, "UnityActor") == 0,
          "CSharp_RegisterGameObj accepts a Unity game object");
    CHECK(cs_setrtpc("UnityRTPC", 100.0f, unity_obj, 0, 0) == 0,
          "CSharp_SetRTPCValue accepts a string-keyed RTPC");
    CHECK(cs_setstate("GameState", "Combat") == 0,
          "CSharp_SetState accepts a string state");
    CHECK(cs_setswitch("Surface", "Wood", unity_obj) == 0,
          "CSharp_SetSwitch accepts a string switch for an object");
    float unity_pos[9] = {10, 20, 30, 0, 0, 1, 0, 1, 0};
    CHECK(cs_setpos(unity_obj, unity_pos) == 0,
          "CSharp_SetPosition accepts an AkSoundPosition");
    float unity_get[9] = {};
    typedef int (TRT_GUEST_ABI *CsGetPosFn)(u64, void*);
    auto cs_getpos = (CsGetPosFn)trt_resolve_export(
        "AkSoundEngine.dll",
        "?GetPosition@Query@SoundEngine@AK@@YA?AW4AKRESULT@@_KAEAUAkSoundPosition@@@Z", 0);
    CHECK(cs_getpos != nullptr && cs_getpos(unity_obj, unity_get) == 0 &&
              unity_get[0] == 10 && unity_get[1] == 20 && unity_get[2] == 30,
          "CSharp_SetPosition stores the position the query surface reads back");

    // The Unity entry points must feed the same stored state as the native
    // query surface, for both the string- and ID-keyed spellings.
    typedef int (TRT_GUEST_ABI *CsGetRtpcFn)(const char*, u64, u32, float*, int*);
    typedef int (TRT_GUEST_ABI *CsGetStateFn)(u32, u32*);
    typedef int (TRT_GUEST_ABI *CsGetSwitchFn)(u32, u64, u32*);
    auto cs_getrtpc = (CsGetRtpcFn)trt_resolve_export(
        "AkSoundEngine.dll",
        "?GetRTPCValue@Query@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD_KIAEAMAEAW4RTPCValue_type@123@@Z", 0);
    auto cs_getstate = (CsGetStateFn)trt_resolve_export(
        "AkSoundEngine.dll",
        "?GetState@Query@SoundEngine@AK@@YA?AW4AKRESULT@@IAEAI@Z", 0);
    auto cs_getswitch = (CsGetSwitchFn)trt_resolve_export(
        "AkSoundEngine.dll",
        "?GetSwitch@Query@SoundEngine@AK@@YA?AW4AKRESULT@@I_KAEAI@Z", 0);
    float rtpc_out = 0.0f;
    int rtpc_type = -1;
    u32 state_out = 0;
    u32 switch_out = 0;
    CHECK(cs_getrtpc != nullptr && cs_getstate != nullptr &&
              cs_getswitch != nullptr &&
              cs_getrtpc("UnityRTPC", unity_obj, 0, &rtpc_out, &rtpc_type) == 0 &&
              rtpc_out == 100.0f &&
              cs_getstate(cs_getid("GameState"), &state_out) == 0 &&
              state_out == cs_getid("Combat") &&
              cs_getswitch(cs_getid("Surface"), unity_obj, &switch_out) == 0 &&
              switch_out == cs_getid("Wood"),
          "CSharp_SetRTPCValue/SetState/SetSwitch store values the query surface reads back");
    CHECK(cs_setrtpcid != nullptr && cs_setstateid != nullptr &&
              cs_setswitchid != nullptr &&
              cs_setrtpcid(cs_getid("UnityRTPC"), 37.5f, unity_obj, 0, 0) == 0 &&
              cs_getrtpc("UnityRTPC", unity_obj, 0, &rtpc_out, &rtpc_type) == 0 &&
              rtpc_out == 37.5f &&
              cs_setstateid(cs_getid("GameState"), cs_getid("Explore")) == 0 &&
              cs_getstate(cs_getid("GameState"), &state_out) == 0 &&
              state_out == cs_getid("Explore") &&
              cs_setswitchid(cs_getid("Surface"), cs_getid("Metal"), unity_obj) == 0 &&
              cs_getswitch(cs_getid("Surface"), unity_obj, &switch_out) == 0 &&
              switch_out == cs_getid("Metal"),
          "CSharp_SetRTPCValueID/SetStateID/SetSwitchID share the string-keyed storage");

    // A real .bnk (WAV media + HIRC Sound/Action/Event) posted through the
    // Unity entry point must decode and reach the host mixer.
    static int cs_cap_calls = 0;
    static u32 cs_cap_bytes = 0, cs_cap_rate = 0, cs_cap_ch = 0;
    trt_audio_set_voice_hook(
        [](u64, const void*, u32 bytes, u32 rate, u32 ch, u32, u32, float, void*) -> int {
          ++cs_cap_calls;
          cs_cap_bytes = bytes;
          cs_cap_rate = rate;
          cs_cap_ch = ch;
          return 0;
        },
        nullptr);

    u8 cs_wav[44 + 256] = {};
    memcpy(cs_wav, "RIFF", 4);
    u32 cs_rsz = 36 + 256; memcpy(cs_wav + 4, &cs_rsz, 4);
    memcpy(cs_wav + 8, "WAVEfmt ", 8);
    u32 cs_fsz = 16; memcpy(cs_wav + 16, &cs_fsz, 4);
    u16 cs_tag = 1, cs_ch = 1, cs_align = 2, cs_bits = 16;
    u32 cs_rate = 44100, cs_br = 88200;
    memcpy(cs_wav + 20, &cs_tag, 2); memcpy(cs_wav + 22, &cs_ch, 2);
    memcpy(cs_wav + 24, &cs_rate, 4); memcpy(cs_wav + 28, &cs_br, 4);
    memcpy(cs_wav + 32, &cs_align, 2); memcpy(cs_wav + 34, &cs_bits, 2);
    memcpy(cs_wav + 36, "data", 4);
    u32 cs_dsz = 256; memcpy(cs_wav + 40, &cs_dsz, 4);
    for (int i = 0; i < 128; ++i) {
      short s = (short)(i * 90);
      memcpy(cs_wav + 44 + i * 2, &s, 2);
    }

    u8 cs_bnk[1024] = {};
    size_t cs_bp = 0;
    auto cs4 = [&](const char* s) { memcpy(cs_bnk + cs_bp, s, 4); cs_bp += 4; };
    auto cs32 = [&](u32 v) { memcpy(cs_bnk + cs_bp, &v, 4); cs_bp += 4; };
    auto cs8 = [&](u8 v) { cs_bnk[cs_bp++] = v; };
    cs4("BKHD"); cs32(8); cs32(134); cs32(4244);
    cs4("DIDX"); cs32(12); cs32(9101); cs32(0); cs32(sizeof(cs_wav));
    cs4("DATA"); cs32(sizeof(cs_wav)); memcpy(cs_bnk + cs_bp, cs_wav, sizeof(cs_wav)); cs_bp += sizeof(cs_wav);
    const u32 cs_ev = cs_getid("Play_UnityTest");
    const u32 cs_hsz = 4 + (5 + 13) + (5 + 10) + (5 + 9);
    cs4("HIRC"); cs32(cs_hsz); cs32(3);
    cs8(2); cs32(13); cs32(7101); cs32(0x00010001u); cs8(0); cs32(9101);
    cs8(3); cs32(10); cs32(8101); cs8(2); cs8(4 /*Play*/); cs32(7101);
    cs8(4); cs32(9); cs32(cs_ev); cs8(1); cs32(8101);

    u32 cs_bid = 0;
    CHECK(cs_loadmem(cs_bnk, (u32)cs_bp, &cs_bid) == 0 && cs_bid == 4244,
          "CSharp_LoadBankMemoryView parses BKHD/DIDX/DATA/HIRC");
    const unsigned cs_pid = cs_post("Play_UnityTest", unity_obj, 0, nullptr, nullptr);
    CHECK(cs_pid != 0, "CSharp_PostEvent returns a playing ID");
    CHECK(cs_render(1) == 0 && cs_cap_calls == 1 && cs_cap_bytes == 256 &&
              cs_cap_rate == 44100 && cs_cap_ch == 1,
          "CSharp_RenderAudio flushes decoded .wem PCM to the host mixer");
    trt_audio_set_voice_hook(nullptr, nullptr);

    // Bank bookkeeping entry points reachable from the managed binding.
    u32 cs_named_bid = 0;
    CHECK(cs_loadname("UnityNamed.bnk", &cs_named_bid) == 0 && cs_named_bid != 0,
          "CSharp_LoadBank loads a bank by name");
    CHECK(cs_unloadname("UnityNamed.bnk", nullptr) == 0,
          "CSharp_UnloadBank accepts a bank name");
    CHECK(cs_stopall(unity_obj) == 0 && cs_unregister(unity_obj) == 0,
          "CSharp_StopAll/CSharp_UnregisterGameObj accept a Unity object");

    // Term tears the engine down through the Unity entry point.
    cs_term();
    CHECK(cs_isinit() == 0, "CSharp_Term clears the initialized flag");
  }

  CHECK(wwise_AK_SoundEngine_Term() == 0, "wwise Term succeeds");

  // 2. Bink Video tests
  printf("-- Bink 2 Video\n");
  CHECK(trt_bridge_register_bink() == 0, "trt_bridge_register_bink succeeds");
  void* bnk = bink_BinkOpen("fake.bik", 0);
  CHECK(bnk != nullptr, "BinkOpen returns a handle even for an unreadable movie");
  BinkHeader* hdr = (BinkHeader*)bnk;
  CHECK(hdr->Width == 0 && hdr->Height == 0,
        "an unreadable .bik reports no geometry instead of inventing 1080p");
  CHECK(hdr->Frames == 1 && hdr->FrameNum == 1,
        "the unreadable movie still has one frame ready so a cutscene cannot hang");

  CHECK(bink_BinkShouldSkip(bnk) == 1, "BinkShouldSkip indicates skip to main menu");
  CHECK(bink_BinkPause(bnk, 1) == 1 && bink_BinkShouldSkip(bnk) == 0,
        "a paused movie is not skipped (BinkShouldSkip reads the pause state)");
  CHECK(bink_BinkPause(bnk, 0) == 0 && bink_BinkShouldSkip(bnk) == 1,
        "unpausing makes the movie skippable again");
  CHECK(bink_BinkDoFrame(bnk) == 0, "BinkDoFrame succeeds");
  CHECK(bink_BinkNextFrame(bnk) == 0, "BinkNextFrame succeeds");
  CHECK(bink_BinkWait(bnk) == 0, "BinkWait returns ready (0)");
  CHECK(bink_BinkGetFrameNum(bnk) == 1, "BinkGetFrameNum returns 1");
  // Verify BinkGoto + BinkNextFrame anti-softlock progression & buffer zeroing
  bink_BinkGoto(bnk, 0, 0);
  CHECK(bink_BinkGetFrameNum(bnk) == 0, "BinkGoto(0) resets FrameNum to 0");
  bink_BinkNextFrame(bnk);
  CHECK(bink_BinkGetFrameNum(bnk) == 1, "BinkNextFrame advances 0 -> 1 so cutscene loops never hang");
  unsigned char bink_fb[64];
  memset(bink_fb, 0xAA, sizeof(bink_fb));
  bink_BinkCopyToBuffer(bnk, bink_fb, 16, 4, 0, 0, 0);
  CHECK(bink_fb[0] == 0 && bink_fb[63] == 0, "BinkCopyToBuffer clears target buffer cleanly to black");

  // Per-handle audio/IO state really lives on the handle.
  trt_bink_snapshot snap;
  CHECK(trt_bink_snapshot_state(bnk, &snap) == 1 && !snap.has_file,
        "snapshot of the unreadable handle reports no backing file");
  CHECK(bink_BinkSetSoundTrack(bnk, 1) == 1 && bink_BinkSetVolume(bnk, 1, 12345) == 1,
        "BinkSetSoundTrack/BinkSetVolume accept a valid track");
  CHECK(bink_BinkSetVolume(bnk, 99, 1) == 0, "an out-of-range track is refused");
  bink_BinkRegisterFrameBuffers(bnk, bink_fb);
  void* fb_set = bink_BinkAllocateFrameBuffers(bnk, nullptr);
  CHECK(bink_BinkControlBackgroundIO(bnk, 1) == 1, "BinkControlBackgroundIO stores the mode");
  CHECK(bink_BinkDoFrameAsyncMulti(bnk, 0, nullptr) == 0, "BinkDoFrameAsyncMulti starts a frame");
  CHECK(trt_bink_snapshot_state(bnk, &snap) == 1 && snap.track == 1 &&
            snap.volume == 12345 && snap.registered_buffers &&
            snap.has_frame_buffers && fb_set != nullptr &&
            snap.background_io == 1 && snap.async_frame_pending == 1,
        "the snapshot reports the track, volume, buffers, IO mode and pending frame");
  CHECK(bink_BinkDoFrameAsyncWait(bnk, 0) == 0 &&
            trt_bink_snapshot_state(bnk, &snap) == 1 && !snap.async_frame_pending,
        "BinkDoFrameAsyncWait completes the pending frame");
  CHECK(bink_BinkStartAsyncThread(0, nullptr) == 1 &&
            trt_bink_snapshot_state(bnk, &snap) == 1 && snap.async_threads == 1,
        "BinkStartAsyncThread records a running decode thread");
  CHECK(bink_BinkWaitStopAsyncThread(0) == 0 &&
            trt_bink_snapshot_state(bnk, &snap) == 1 && snap.async_threads == 0,
        "BinkWaitStopAsyncThread joins it again");
  CHECK(bink_BinkSetIOSize(32u * 1024u) == 32u * 1024u,
        "BinkSetIOSize returns the IO size it will now use");
  bink_BinkFreeFrameBuffers(bnk);
  CHECK(trt_bink_snapshot_state(bnk, &snap) == 1 && !snap.has_frame_buffers,
        "BinkFreeFrameBuffers releases the handle's buffer set");
  CHECK(bink_BinkClose(bnk) == 0, "BinkClose succeeds");

  // A real .bik: BinkOpen parses the container header instead of guessing.
  const char* bik_path = "/tmp/trt_bink_probe.bik";
  FILE* bf = fopen(bik_path, "wb");
  CHECK(bf != nullptr, "created a probe .bik on disk");
  if (bf) {
    unsigned char bh[44] = {};
    memcpy(bh, "BIK", 3);
    auto put = [&](size_t off, unsigned v) { memcpy(bh + off, &v, 4); };
    put(4, 44u + 1024u);
    put(8, 120u);   // frames
    put(12, 4096u);
    put(16, 120u);
    put(20, 1280u);
    put(24, 720u);
    put(28, 30000u);
    put(32, 1001u);
    put(36, 0x8u);
    put(40, 2u);
    fwrite(bh, 1, sizeof(bh), bf);
    unsigned char pad[1024] = {};
    fwrite(pad, 1, sizeof(pad), bf);
    fclose(bf);
  }
  void* real_bnk = bink_BinkOpen(bik_path, 0);
  CHECK(real_bnk != nullptr, "BinkOpen on a real .bik returns a handle");
  if (real_bnk) {
    BinkHeader* rh = (BinkHeader*)real_bnk;
    CHECK(rh->Width == 1280 && rh->Height == 720,
          "the parsed header carries the file's 1280x720 geometry");
    CHECK(rh->Frames == 120 && rh->FrameNum == 1,
          "the parsed header carries the file's 120 frames");
    // BINK::FrameRate/FrameRateDiv are the raw pair, not a rounded quotient:
    // 30000/1001 must read back as 30000 and 1001 (a truncated 29 would be a
    // different, slower movie).
    CHECK(rh->FrameRate == 30000 && rh->FrameRateDiv == 1001,
          "the parsed header carries 30000/1001 fps unrounded");
    // BinkWait is real frame pacing: the frame just presented owns the screen
    // for one period (1001/30000 s = 33.4 ms), then the next one is ready.
    CHECK(bink_BinkWait(real_bnk) == 1,
          "BinkWait stalls inside the first 33.4ms frame period");
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    CHECK(bink_BinkWait(real_bnk) == 0,
          "BinkWait releases the next frame once one period has elapsed");
    CHECK(bink_BinkNextFrame(real_bnk) == 0 && bink_BinkWait(real_bnk) == 1,
          "BinkNextFrame restarts the frame period");
    CHECK(bink_BinkGoto(real_bnk, 0, 0) == 0 && bink_BinkWait(real_bnk) == 0,
          "BinkGoto shows its frame without inheriting the old wait");
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    bink_BinkPause(real_bnk, 1);
    CHECK(bink_BinkWait(real_bnk) == 0, "a paused movie is never stalled");
    bink_BinkPause(real_bnk, 0);
    CHECK(bink_BinkWait(real_bnk) == 1,
          "unpausing starts a fresh period instead of releasing instantly");
    CHECK(rh->NumTracks == 2, "the parsed header carries the two audio tracks");
    CHECK(trt_bink_snapshot_state(real_bnk, &snap) == 1 && snap.has_file &&
              snap.file_size == 44u + 1024u && snap.bink_type == 1,
          "the handle keeps the open file and the Bink 1 container type");
    CHECK(bink_BinkClose(real_bnk) == 0, "BinkClose releases the parsed movie");
  }
  remove(bik_path);

  void* bnk_dir = bink_BinkOpenDirect("intro.bik", 0);
  CHECK(bnk_dir != nullptr, "BinkOpenDirect returns non-null dummy structure");
  CHECK(bink_BinkClose(bnk_dir) == 0, "BinkClose succeeds for direct open");

  // ---- Bink S1 ABI fixes ---------------------------------------------------
  // BinkGetError is char*: an unreadable movie names itself there.
  void* bnk_err = bink_BinkOpen("trt_no_such_movie_xyz.bik", 0);
  CHECK(bnk_err != nullptr && bink_BinkGetError() != nullptr &&
            strstr(bink_BinkGetError(), "trt_no_such_movie_xyz.bik") != nullptr,
        "BinkGetError names the movie BinkOpen could not open");
  // BinkGetRects is S32(bnk, flags): no decode, so an honest 0 rects.
  CHECK(bink_BinkGetRects(bnk_err, 0) == 0 &&
            ((BinkHeader*)bnk_err)->NumRects == 0,
        "BinkGetRects reports 0 dirty rects for an undecoded frame");
  // BinkGetKeyFrame is 3-arg: frame 1 is the keyframe it can honestly name.
  CHECK(bink_BinkGetKeyFrame(bnk_err, 0, 0) == 0 &&
            bink_BinkGetKeyFrame(bnk_err, 1, 0) == 1 &&
            bink_BinkGetKeyFrame(nullptr, 10, 0) == 0,
        "BinkGetKeyFrame(bnk, frame, flags) answers frame 1, 0 for frame 0/null");
  // BinkGetRealtime is 2-arg: sample = frames since the last call.
  {
    unsigned rt[14];
    memset(rt, 0xAA, sizeof(rt));
    bink_BinkGetRealtime(bnk_err, rt);
    CHECK(rt[0] == 1 && rt[3] == 1,
          "BinkGetRealtime first sample covers frame 1");
    bink_BinkGetRealtime(bnk_err, rt);
    CHECK(rt[3] == 0, "BinkGetRealtime with no new frames samples 0");
  }
  CHECK(bink_BinkClose(bnk_err) == 0, "BinkClose releases the error handle");
  // Decorated stdcall spellings bind on the 32-bit DLLs (no name
  // normalization in the resolver, so these are registered explicitly).
  CHECK(trt_resolve_module(nullptr, "binkw32.dll", "_BinkOpen@8", 0) != nullptr &&
            trt_resolve_module(nullptr, "bink2w32.dll", "_BinkGetRealtime@8", 0) !=
                nullptr &&
            trt_resolve_module(nullptr, "binkw32.dll", "_BinkGetError@0", 0) !=
                nullptr,
        "decorated _Bink*@n names resolve on binkw32/bink2w32");
  CHECK(trt_resolve_module(nullptr, "bink2w64.dll", "_BinkOpen@8", 0) == nullptr,
        "decorated names are not registered on the 64-bit DLL");

  // 3. Miles Sound System tests
  printf("-- Miles Sound System\n");
  CHECK(trt_bridge_register_miles() == 0, "trt_bridge_register_miles succeeds");
  CHECK(miles_AIL_startup() == 1, "AIL_startup returns success (1)");
  void* sample = miles_AIL_allocate_sample_handle(nullptr);
  CHECK(sample != nullptr, "AIL_allocate_sample_handle returns valid non-null handle");
  CHECK(miles_AIL_sample_status(sample) == 0, "AIL_sample_status returns done (0)");
  {
    static int miles_calls = 0;
    static u32 miles_bytes = 0;
    trt_audio_set_voice_hook(
        [](u64, const void*, u32 bytes, u32, u32, u32, u32, float, void*) -> int {
          ++miles_calls;
          miles_bytes = bytes;
          return 0;
        },
        nullptr);
    short pcm[64];
    for (int i = 0; i < 64; ++i) pcm[i] = (short)(i * 100);
    miles_AIL_load_sample_buffer(sample, 0, pcm, sizeof(pcm));
    miles_AIL_start_sample(sample);
    CHECK(miles_calls == 1 && miles_bytes == sizeof(pcm) && miles_AIL_sample_status(sample) == 0,
          "Miles AIL_load_sample_buffer + AIL_start_sample submits PCM and marks SMP_DONE");
    trt_audio_set_voice_hook(nullptr, nullptr);
  }
  // ---- sample-buffer surface: per-handle state, not constants -------------
  short pcm2[128];
  for (int i = 0; i < 128; ++i) pcm2[i] = (short)(i * 50);
  CHECK(miles_AIL_init_sample(sample, 3) == 1, "AIL_init_sample(STEREO_16) succeeds");
  CHECK(miles_AIL_set_sample_buffer_count(sample, 4) == 1,
        "AIL_set_sample_buffer_count(4) succeeds");
  CHECK(miles_AIL_sample_buffer_available(sample) == 1,
        "an unsized handle accepts its first buffer");
  {
    int pos = -1, len = -1, max_len = -1, pool_len = -1;
    void* buf_ptr = nullptr;
    miles_AIL_load_sample_buffer(sample, 0, pcm2, sizeof(pcm2));
    CHECK(miles_AIL_sample_buffer_info(sample, &pos, &len, &max_len, &pool_len,
                                       &buf_ptr) == 1 &&
              pos == 0 && len == (int)sizeof(pcm2) &&
              max_len == (int)sizeof(pcm2) &&
              pool_len == 4 * (int)sizeof(pcm2) && buf_ptr == (void*)pcm2,
          "AIL_sample_buffer_info reports the open buffer, its size and the ring");
    CHECK(miles_AIL_sample_buffer_available(sample) == 0,
          "a filled open buffer reports no space until it is submitted");
  }
  CHECK(miles_AIL_set_sample_user_data(sample, 2, 0xCAFEu) == 1 &&
            miles_AIL_sample_user_data(sample, 2) == 0xCAFEu,
        "AIL_sample_user_data slot round-trips");
  CHECK(miles_AIL_sample_user_data(sample, 9) == 0,
        "an out-of-range user-data slot reads 0");
  CHECK(miles_AIL_minimum_sample_buffer_size(nullptr, 48000, 3) == 19200,
        "AIL_minimum_sample_buffer_size(48000, STEREO_16) = 1/10 s = 19200 bytes");
  {
    static u32 miles_rate = 0;
    static float miles_gain = -1.0f;
    trt_audio_set_voice_hook(
        [](u64, const void*, u32, u32 rate, u32, u32, u32, float gain, void*) -> int {
          miles_rate = rate;
          miles_gain = gain;
          return 0;
        },
        nullptr);
    miles_AIL_set_sample_playback_rate(sample, 22050);
    // STEREO_16 handle: the mean of the two channel levels is the voice gain.
    miles_AIL_set_sample_channel_levels(sample, 1.0f, 0.5f, 0.0f, 0.0f);
    miles_AIL_start_sample(sample);
    CHECK(miles_rate == 22050 && miles_gain > 0.749f && miles_gain < 0.751f,
          "playback rate and channel levels reach the mixer voice (mean 0.75)");
    trt_audio_set_voice_hook(nullptr, nullptr);
  }
  CHECK(miles_AIL_sample_buffer_available(sample) == 1,
        "a submitted buffer is free again");
  CHECK(miles_AIL_register_EOB_callback(sample, nullptr) == 1 &&
            miles_AIL_end_sample(sample) == 1,
        "AIL_end_sample completes with no EOB callback registered");
  CHECK(miles_AIL_free_sample_handle(sample) == 1, "AIL_free_sample_handle succeeds");

  // ---- core-sample completion (S1): per-handle state, not constants -------
  {
    void* s2 = miles_AIL_allocate_sample_handle(nullptr);
    CHECK(s2 != nullptr, "S1 sample handle allocated");
    // 441 stereo frames of raw PCM at 44100 Hz = 10 ms of audio.
    static short s1_pcm[441 * 2];
    for (int i = 0; i < 441 * 2; ++i) s1_pcm[i] = (short)(i * 10);
    CHECK(miles_AIL_set_sample_type(s2, 3, 0) == 1,
          "AIL_set_sample_type(STEREO_16) succeeds");
    CHECK(miles_AIL_set_sample_address(s2, s1_pcm, sizeof(s1_pcm)) == 1,
          "AIL_set_sample_address ingests the raw PCM");
    miles_AIL_set_sample_playback_rate(s2, 44100);
    CHECK(miles_AIL_sample_playback_rate(s2) == 44100,
          "AIL_sample_playback_rate reads back the set rate");
    int total_ms = -1, current_ms = -1;
    CHECK(miles_AIL_sample_ms_position(s2, &total_ms, &current_ms) == 1 &&
              total_ms == 10 && current_ms == 0,
          "AIL_sample_ms_position reports 10ms total, 0 current");
    CHECK(miles_AIL_set_sample_ms_position(s2, 5) == 1 &&
              miles_AIL_sample_position(s2) == 220u * 4u,
          "AIL_set_sample_ms_position(5) seeks to frame 220 (880 bytes)");
    CHECK(miles_AIL_set_sample_position(s2, 400) == 1 &&
              miles_AIL_sample_position(s2) == 400,
          "AIL_set_sample_position/AIL_sample_position round-trip");
    CHECK(miles_AIL_set_sample_position(s2, 999999) == 1 &&
              miles_AIL_sample_position(s2) == sizeof(s1_pcm),
          "a seek past the end clamps to the sample length");
    miles_AIL_set_sample_position(s2, 0);
    miles_AIL_set_sample_volume(s2, 64);
    miles_AIL_set_sample_pan(s2, 32);
    CHECK(miles_AIL_sample_volume(s2) == 64 && miles_AIL_sample_pan(s2) == 32,
          "AIL_sample_volume/AIL_sample_pan read back the set values");
    float fvol = -1.0f, fpan = -1.0f;
    CHECK(miles_AIL_sample_volume_pan(s2, &fvol, &fpan) == 1 &&
              fvol > 0.50f && fvol < 0.51f && fpan > 0.25f && fpan < 0.26f,
          "AIL_sample_volume_pan reports the float pair");
    CHECK(miles_AIL_set_sample_volume_level(s2, 0.25f) == 1 &&
              miles_AIL_sample_volume_level(s2) == 0.25f &&
              miles_AIL_sample_volume(s2) == 32,
          "AIL_set_sample_volume_level/AIL_sample_volume_level round-trip");
    miles_AIL_set_sample_channel_levels(s2, 0.5f, 0.25f, 0.0f, 0.0f);
    float levels[4] = {-1, -1, -1, -1};
    CHECK(miles_AIL_sample_channel_levels(s2, levels, 4) == 1 &&
              levels[0] == 0.5f && levels[1] == 0.25f,
          "AIL_sample_channel_levels reads back the set levels");
    miles_AIL_set_sample_loop_count(s2, 0);
    CHECK(miles_AIL_sample_loop_count(s2) == 0,
          "AIL_sample_loop_count reads back infinite loop");
    miles_AIL_set_sample_loop_count(s2, 1);
    CHECK(miles_AIL_set_sample_loop_block(s2, 100, 900) == 1,
          "AIL_set_sample_loop_block stores the loop region");
    // SOB fires on start, EOS on end; register returns the previous callback.
    g_miles_sob_calls = 0;
    g_miles_eos_calls = 0;
    CHECK(miles_AIL_register_SOB_callback(s2, (void*)&miles_sob_cb) == nullptr &&
              miles_AIL_register_EOS_callback(s2, (void*)&miles_eos_cb) == nullptr,
          "SOB/EOS register returns the previous (null) callback");
    CHECK(miles_AIL_active_sample_count(nullptr) == 0,
          "no active samples before start");
    miles_AIL_start_sample(s2);
    CHECK(g_miles_sob_calls == 1, "SOB callback fires on AIL_start_sample");
    CHECK(miles_AIL_active_sample_count(nullptr) == 1,
          "AIL_active_sample_count counts the started sample");
    // 10ms sample: after it elapses, AIL_service completes it and fires EOS.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(miles_AIL_service() >= 1 && g_miles_eos_calls == 1,
          "AIL_service completes the elapsed sample and fires EOS");
    CHECK(miles_AIL_active_sample_count(nullptr) == 0,
          "the completed sample is no longer active");
    // Digital master volume scales the submitted voice gain.
    CHECK(miles_AIL_set_digital_master_volume(nullptr, 64) == 1 &&
              miles_AIL_digital_master_volume(nullptr) == 64,
          "AIL_set_digital_master_volume/AIL_digital_master_volume round-trip");
    {
      static float s1_gain = -1.0f;
      trt_audio_set_voice_hook(
          [](u64, const void*, u32, u32, u32, u32, u32, float gain, void*) -> int {
            s1_gain = gain;
            return 0;
          },
          nullptr);
      miles_AIL_set_sample_volume_level(s2, 1.0f);
      miles_AIL_start_sample(s2);
      trt_audio_set_voice_hook(nullptr, nullptr);
      CHECK(s1_gain > 0.50f && s1_gain < 0.51f,
            "master volume 64/127 scales the submitted gain");
    }
    miles_AIL_set_digital_master_volume(nullptr, 127);
    miles_AIL_end_sample(s2);
    CHECK(g_miles_eos_calls == 2, "EOS callback fires on AIL_end_sample");
    CHECK(miles_AIL_lock() == 1 && miles_AIL_lock() == 1 &&
              miles_AIL_unlock() == 1 && miles_AIL_unlock() == 1 &&
              miles_AIL_unlock() == 1,
          "AIL_lock/AIL_unlock nest and tolerate a stray unlock");
    CHECK(miles_AIL_set_error("probe error") == 1 &&
              strcmp(miles_AIL_last_error(), "probe error") == 0,
          "AIL_set_error/AIL_last_error round-trip");
    CHECK(miles_AIL_digital_latency(nullptr) == 20,
          "AIL_digital_latency reports the 20ms submission period");
    CHECK(miles_AIL_3D_provider_open(nullptr, "Miles Fast 2D Positional Audio") ==
                  nullptr &&
              strstr(miles_AIL_last_error(), "3D") != nullptr,
          "AIL_3D_provider_open named-fails instead of faking a provider");
    // Decorated spellings bind on mss32 (no resolver normalization).
    CHECK(trt_resolve_module(nullptr, "mss32.dll", "_AIL_sample_position@4", 0) !=
                  nullptr &&
              trt_resolve_module(nullptr, "mss32.dll", "_AIL_start_sample@4", 0) !=
                  nullptr &&
              trt_resolve_module(nullptr, "mss32.dll",
                                 "_AIL_register_SOB_callback@8", 0) != nullptr,
          "decorated _AIL_*@n names resolve on mss32");
    CHECK(miles_AIL_free_sample_handle(s2) == 1, "S1 sample handle freed");
  }

  void* stream = miles_AIL_open_stream(nullptr, "music.wav", 0);
  CHECK(stream != nullptr, "AIL_open_stream returns valid non-null handle");
  CHECK(miles_AIL_shutdown() == 1, "AIL_shutdown returns success (1)");

  // 4. CriWare honest shell (Atom + Mana + Fs)
  // Status values: Atom STOP0 PREP1 PLAYING2 PLAYEND3 ERROR4;
  // Playback PREP1 PLAYING2 REMOVED3; Mana STOP0 DECHDR1 WAIT_PREP2
  // PREP3 PLAYING4 PLAYEND5 ERROR6.
  printf("-- CriWare honest shell (Atom + Mana + Fs)\n");
  CHECK(trt_bridge_register_criware() == 0, "trt_bridge_register_criware succeeds");
  // CriBool: CRI_TRUE is 1. The old stub returned 0 (= CRI_FALSE).
  CHECK(cri_criAtomEx_Initialize(nullptr, nullptr, 0) == 1,
        "criAtomEx_Initialize returns CRI_TRUE");
  CHECK(cri_criAtomEx_IsInitialized() == 1, "criAtomEx_IsInitialized true");
  CHECK(cri_CriAtom_Initialize(nullptr) == 1,
        "legacy CriAtom_Initialize alias returns CRI_TRUE");
  CHECK(cri_CriAtom_Finalize() == 0, "legacy CriAtom_Finalize balances refcount");

  // Synthetic ACB: a real @UTF table whose row holds nested CueNameTable
  // (se_click, bgm_title), CueTable (ids 7, 42) and WaveformTable blobs.
  auto utf_be16 = [](std::vector<unsigned char>* v, unsigned x) {
    v->push_back((unsigned char)(x >> 8));
    v->push_back((unsigned char)x);
  };
  auto utf_be32 = [](std::vector<unsigned char>* v, unsigned x) {
    v->push_back((unsigned char)(x >> 24));
    v->push_back((unsigned char)(x >> 16));
    v->push_back((unsigned char)(x >> 8));
    v->push_back((unsigned char)x);
  };
  struct CriTestCol { const char* name; int type; };
  struct CriTestVal {
    unsigned num = 0;
    const char* str = nullptr;
    std::vector<unsigned char> blob;
  };
  auto build_utf = [&](const std::vector<CriTestCol>& cols,
                       const std::vector<std::vector<CriTestVal>>& rows) {
    auto type_size = [](int t) -> size_t {
      return t == 2 ? 2 : t == 11 ? 8 : 4;  // u16 / data / u32|string
    };
    // Strings: "" then column names then row strings.
    std::vector<unsigned char> strings(1, 0);
    std::vector<unsigned> col_name_off;
    for (const CriTestCol& c : cols) {
      col_name_off.push_back((unsigned)strings.size());
      for (const char* p = c.name; *p; ++p) strings.push_back((unsigned char)*p);
      strings.push_back(0);
    }
    std::vector<std::vector<unsigned>> str_off(rows.size());
    for (size_t r = 0; r < rows.size(); ++r) {
      str_off[r].assign(cols.size(), 0);
      for (size_t c = 0; c < cols.size(); ++c) {
        if (cols[c].type != 10) continue;
        str_off[r][c] = (unsigned)strings.size();
        for (const char* p = rows[r][c].str; *p; ++p)
          strings.push_back((unsigned char)*p);
        strings.push_back(0);
      }
    }
    // Data section: row blobs.
    std::vector<unsigned char> data;
    std::vector<std::vector<unsigned>> blob_off(rows.size());
    for (size_t r = 0; r < rows.size(); ++r) {
      blob_off[r].assign(cols.size(), 0);
      for (size_t c = 0; c < cols.size(); ++c) {
        if (cols[c].type != 11) continue;
        blob_off[r][c] = (unsigned)data.size();
        data.insert(data.end(), rows[r][c].blob.begin(), rows[r][c].blob.end());
      }
    }
    size_t row_width = 0;
    for (const CriTestCol& c : cols) row_width += type_size(c.type);
    size_t coldefs = cols.size() * 5;
    size_t rows_at = 32 + coldefs;
    size_t strings_at = rows_at + rows.size() * row_width;
    size_t data_at = strings_at + strings.size();
    size_t total = data_at + data.size();
    std::vector<unsigned char> out;
    out.insert(out.end(), {'@', 'U', 'T', 'F'});
    utf_be32(&out, (unsigned)(total - 8));
    utf_be16(&out, 0);                              // version
    utf_be16(&out, (unsigned)(rows_at - 8));        // rows offset
    utf_be32(&out, (unsigned)(strings_at - 8));     // strings offset
    utf_be32(&out, (unsigned)(data_at - 8));        // data offset
    utf_be32(&out, 0);                              // table name offset
    utf_be16(&out, (unsigned)cols.size());
    utf_be16(&out, (unsigned)row_width);
    utf_be32(&out, (unsigned)rows.size());
    for (size_t c = 0; c < cols.size(); ++c) {
      out.push_back((unsigned char)(0x20 | cols[c].type));
      utf_be32(&out, col_name_off[c]);
    }
    for (size_t r = 0; r < rows.size(); ++r) {
      for (size_t c = 0; c < cols.size(); ++c) {
        if (cols[c].type == 10) {
          utf_be32(&out, str_off[r][c]);
        } else if (cols[c].type == 11) {
          utf_be32(&out, blob_off[r][c]);
          utf_be32(&out, (unsigned)rows[r][c].blob.size());
        } else if (cols[c].type == 2) {
          utf_be16(&out, rows[r][c].num);
        } else {
          utf_be32(&out, rows[r][c].num);
        }
      }
    }
    out.insert(out.end(), strings.begin(), strings.end());
    out.insert(out.end(), data.begin(), data.end());
    return out;
  };
  CriTestVal name1; name1.str = "se_click";
  CriTestVal name2; name2.str = "bgm_title";
  std::vector<unsigned char> cue_names = build_utf(
      {{"CueName", 10}}, {{name1}, {name2}});
  CriTestVal id1; id1.num = 7;
  CriTestVal id2; id2.num = 42;
  std::vector<unsigned char> cue_table = build_utf(
      {{"CueId", 4}}, {{id1}, {id2}});
  CriTestVal wave_id; wave_id.num = 0;
  std::vector<unsigned char> wave_table = build_utf(
      {{"Id", 4}}, {{wave_id}});
  CriTestVal blob_names; blob_names.blob = cue_names;
  CriTestVal blob_cues; blob_cues.blob = cue_table;
  CriTestVal blob_wave; blob_wave.blob = wave_table;
  std::vector<unsigned char> acb_image = build_utf(
      {{"CueNameTable", 11}, {"CueTable", 11}, {"WaveformTable", 11}},
      {{blob_names, blob_cues, blob_wave}});
  const char* acb_path = "/tmp/trt_cri_test.acb";
  {
    FILE* f = fopen(acb_path, "wb");
    CHECK(f != nullptr, "write synthetic ACB");
    fwrite(acb_image.data(), 1, acb_image.size(), f);
    fclose(f);
    FILE* bad = fopen("/tmp/trt_cri_bad.acb", "wb");
    fputs("NOPE not an acb at all........", bad);
    fclose(bad);
    FILE* awb = fopen("/tmp/trt_cri_test.awb", "wb");
    fwrite("AFS2", 1, 4, awb);
    for (int i = 0; i < 60; ++i) fputc(0, awb);
    fclose(awb);
  }
  // LoadAcbFile honesty: missing / bad-magic / missing-AWB all NULL.
  CHECK(cri_criAtomExAcb_LoadAcbFile(nullptr, "/tmp/trt_cri_missing.acb",
                                     nullptr, nullptr, nullptr, 0) == nullptr,
        "LoadAcbFile missing file returns NULL");
  CHECK(cri_criAtomExAcb_LoadAcbFile(nullptr, "/tmp/trt_cri_bad.acb",
                                     nullptr, nullptr, nullptr, 0) == nullptr,
        "LoadAcbFile bad magic returns NULL");
  CHECK(cri_criAtomExAcb_LoadAcbFile(nullptr, acb_path, nullptr,
                                     "/tmp/trt_cri_missing.awb", nullptr,
                                     0) == nullptr,
        "LoadAcbFile named-but-missing AWB returns NULL");
  void* acb = cri_criAtomExAcb_LoadAcbFile(nullptr, acb_path, nullptr,
                                           "/tmp/trt_cri_test.awb", nullptr, 0);
  CHECK(acb != nullptr, "LoadAcbFile parses synthetic @UTF ACB");
  CHECK(cri_criAtomExAcb_GetNumCues(acb) == 2, "ACB cue count parsed (2)");
  CHECK(cri_criAtomEx_RegisterAcfFile(nullptr, "/tmp/trt_cri_missing.acf",
                                      nullptr, 0) == 0,
        "RegisterAcfFile missing file returns CRI_FALSE");
  CHECK(cri_criAtomEx_RegisterAcfFile(nullptr, acb_path, nullptr, 0) == 1,
        "RegisterAcfFile valid @UTF returns CRI_TRUE");

  // Player lifecycle: distinct handles, independent state.
  void* p1 = cri_criAtomExPlayer_Create(nullptr, nullptr, 0);
  void* p2 = cri_criAtomExPlayer_Create(nullptr, nullptr, 0);
  CHECK(p1 != nullptr && p2 != nullptr && p1 != p2,
        "two Atom players are distinct handles");
  CHECK(cri_criAtomExPlayer_GetStatus(p1) == 0, "new player status STOP");
  CHECK(cri_criAtomExPlayer_GetStatus(nullptr) == 4,
        "GetStatus(null) is ERROR");
  // Start with nothing set: invalid id + ERROR, never fake success.
  CHECK(cri_criAtomExPlayer_Start(p1) == 0, "Start with no source returns invalid id");
  CHECK(cri_criAtomExPlayer_GetStatus(p1) == 4, "Start with no source lands in ERROR");
  // Unknown cue name/id (cue table was parsed): ERROR at Start.
  cri_criAtomExPlayer_SetCueName(p1, acb, "no_such_cue");
  CHECK(cri_criAtomExPlayer_Start(p1) == 0, "Start unknown cue name returns invalid id");
  CHECK(cri_criAtomExPlayer_GetStatus(p1) == 4, "unknown cue name lands in ERROR");
  cri_criAtomExPlayer_SetCueId(p1, acb, 999);
  CHECK(cri_criAtomExPlayer_Start(p1) == 0, "Start unknown cue id returns invalid id");
  CHECK(cri_criAtomExPlayer_GetStatus(p1) == 4, "unknown cue id lands in ERROR");
  // Known cue: PREP/PLAYING progression, playback id tracks it, Stop is
  // per-player (p2 unaffected).
  cri_criAtomExPlayer_SetCueName(p1, acb, "se_click");
  unsigned pb1 = cri_criAtomExPlayer_Start(p1);
  CHECK(pb1 != 0, "Start known cue returns playback id");
  int st = cri_criAtomExPlayer_GetStatus(p1);
  CHECK(st == 1 || st == 2, "known cue is PREP or PLAYING after Start");
  int pst = cri_criAtomExPlayback_GetStatus(pb1);
  CHECK(pst == 1 || pst == 2, "playback status PREP or PLAYING");
  cri_criAtomExPlayer_SetCueId(p2, acb, 42);
  unsigned pb2 = cri_criAtomExPlayer_Start(p2);
  CHECK(pb2 != 0 && pb2 != pb1, "second player gets its own playback id");
  cri_criAtomExPlayer_Stop(p1);
  CHECK(cri_criAtomExPlayer_GetStatus(p1) == 0, "stopped player is STOP");
  CHECK(cri_criAtomExPlayback_GetStatus(pb1) == 3,
        "stopped playback is REMOVED");
  st = cri_criAtomExPlayer_GetStatus(p2);
  CHECK(st == 1 || st == 2, "stopping p1 does not stop p2");
  cri_criAtomExPlayback_Stop(pb2);
  CHECK(cri_criAtomExPlayer_GetStatus(p2) == 0, "Playback_Stop stops its player");
  // Volume round-trips per player.
  cri_criAtomExPlayer_SetVolume(p1, 0.25f);
  CHECK(cri_criAtomExPlayer_GetVolume(p1) > 0.24f &&
            cri_criAtomExPlayer_GetVolume(p1) < 0.26f,
        "player volume round-trips");

  // File playback with a real WAV duration (200 ms) reaches PLAYEND.
  const char* wav_path = "/tmp/trt_cri_test.wav";
  {
    FILE* f = fopen(wav_path, "wb");
    CHECK(f != nullptr, "write synthetic WAV");
    auto le32 = [&f](unsigned x) {
      fputc((int)(x & 0xff), f); fputc((int)((x >> 8) & 0xff), f);
      fputc((int)((x >> 16) & 0xff), f); fputc((int)((x >> 24) & 0xff), f);
    };
    auto le16 = [&f](unsigned x) {
      fputc((int)(x & 0xff), f); fputc((int)((x >> 8) & 0xff), f);
    };
    unsigned data_bytes = 3200;  // 8000 Hz mono s16: 16000 B/s -> 200 ms
    fwrite("RIFF", 1, 4, f); le32(36 + data_bytes); fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f); le32(16); le16(1); le16(1); le32(8000);
    le32(16000); le16(2); le16(16);
    fwrite("data", 1, 4, f); le32(data_bytes);
    for (unsigned i = 0; i < data_bytes; ++i) fputc(0, f);
    fclose(f);
  }
  cri_criAtomExPlayer_SetFile(p1, nullptr, wav_path);
  CHECK(cri_criAtomExPlayer_Start(p1) != 0, "Start WAV file returns playback id");
  bool saw_playing = false;
  for (int i = 0; i < 300; ++i) {
    st = cri_criAtomExPlayer_GetStatus(p1);
    if (st == 2) saw_playing = true;
    if (st == 3) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(st == 3, "WAV playback reaches PLAYEND (polling terminates)");
  CHECK(saw_playing, "WAV playback passed through PLAYING");
  // Missing audio file: ERROR, not fake PLAYEND.
  cri_criAtomExPlayer_SetFile(p1, nullptr, "/tmp/trt_cri_missing.wav");
  CHECK(cri_criAtomExPlayer_Start(p1) == 0, "Start missing file returns invalid id");
  CHECK(cri_criAtomExPlayer_GetStatus(p1) == 4, "missing file lands in ERROR");
  // Pause freezes progression.
  cri_criAtomExPlayer_SetFile(p1, nullptr, wav_path);
  CHECK(cri_criAtomExPlayer_Start(p1) != 0, "restart WAV for pause test");
  cri_criAtomExPlayer_Pause(p1, 1);
  CHECK(cri_criAtomExPlayer_IsPaused(p1) == 1, "player reports paused");
  std::this_thread::sleep_for(std::chrono::milliseconds(350));
  st = cri_criAtomExPlayer_GetStatus(p1);
  CHECK(st == 1 || st == 2, "paused player does not reach PLAYEND");
  cri_criAtomExPlayer_Pause(p1, 0);
  for (int i = 0; i < 300; ++i) {
    st = cri_criAtomExPlayer_GetStatus(p1);
    if (st == 3) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(st == 3, "resumed player reaches PLAYEND");
  // Destroy is per-handle; double-destroy is a safe no-op.
  cri_criAtomExPlayer_Destroy(p1);
  cri_criAtomExPlayer_Destroy(p1);
  CHECK(cri_criAtomExPlayer_GetStatus(p2) == 0, "p2 survives p1 destroy");
  cri_criAtomExPlayer_Destroy(p2);
  cri_criAtomExAcb_Release(acb);
  cri_criAtomExAcb_Release(acb);
  // After Finalize, Create fails honestly; re-Initialize restores it.
  cri_criAtomEx_Finalize();
  CHECK(cri_criAtomEx_IsInitialized() == 0, "IsInitialized false after Finalize");
  CHECK(cri_criAtomExPlayer_Create(nullptr, nullptr, 0) == nullptr,
        "Create after Finalize returns NULL");
  CHECK(cri_criAtomEx_Initialize(nullptr, nullptr, 0) == 1,
        "re-Initialize returns CRI_TRUE");
  void* p3 = cri_criAtomExPlayer_Create(nullptr, nullptr, 0);
  CHECK(p3 != nullptr, "Create works after re-Initialize");
  cri_criAtomExPlayer_Destroy(p3);
  cri_criAtomEx_Finalize();

  // Mana: missing/bad movie -> ERROR; real CRID container progresses to
  // PLAYEND so cutscene polling terminates.
  CHECK(cri_criMana_Initialize(nullptr, nullptr, 0) == 1,
        "criMana_Initialize returns CRI_TRUE");
  void* m1 = cri_criManaPlayer_Create(nullptr, nullptr, 0);
  void* m2 = cri_criManaPlayer_Create(nullptr, nullptr, 0);
  CHECK(m1 != nullptr && m2 != nullptr && m1 != m2,
        "two Mana players are distinct handles");
  CHECK(cri_criManaPlayer_GetStatus(m1) == 0, "new Mana player status STOP");
  CHECK(cri_criManaPlayer_GetStatus(nullptr) == 6, "Mana GetStatus(null) is ERROR");
  cri_criManaPlayer_SetFile(m1, nullptr, "/tmp/trt_cri_missing.usm");
  cri_criManaPlayer_Start(m1);
  CHECK(cri_criManaPlayer_GetStatus(m1) == 6, "missing movie lands in ERROR");
  cri_criManaPlayer_SetFile(m1, nullptr, "/tmp/trt_cri_bad.acb");
  cri_criManaPlayer_Start(m1);
  CHECK(cri_criManaPlayer_GetStatus(m1) == 6, "bad-magic movie lands in ERROR");
  const char* usm_path = "/tmp/trt_cri_test.usm";
  {
    FILE* f = fopen(usm_path, "wb");
    CHECK(f != nullptr, "write synthetic USM");
    fwrite("CRID", 1, 4, f);
    for (int i = 0; i < 125000; ++i) fputc(0, f);  // ~500 ms estimate
    fclose(f);
  }
  cri_criManaPlayer_SetFile(m1, nullptr, usm_path);
  cri_criManaPlayer_Start(m1);
  st = cri_criManaPlayer_GetStatus(m1);
  CHECK(st == 1 || st == 3 || st == 4, "movie is DECHDR/PREP/PLAYING after Start");
  bool saw_mana_playing = false;
  for (int i = 0; i < 400; ++i) {
    st = cri_criManaPlayer_GetStatus(m1);
    if (st == 4) saw_mana_playing = true;
    if (st == 5) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(st == 5, "movie reaches PLAYEND (cutscene polling terminates)");
  CHECK(saw_mana_playing, "movie passed through PLAYING");
  cri_criManaPlayer_Destroy(m1);
  cri_criManaPlayer_Destroy(m1);
  CHECK(cri_criManaPlayer_GetStatus(m2) == 0, "m2 survives m1 destroy");
  cri_criManaPlayer_Destroy(m2);
  cri_criMana_Finalize();
  CHECK(cri_criManaPlayer_Create(nullptr, nullptr, 0) == nullptr,
        "Mana Create after Finalize returns NULL");

  // CriFs binder: missing file is an error status, real file completes.
  cri_criFs_Initialize(nullptr, nullptr, 0);
  void* binder = cri_criFsBinder_Create(nullptr, nullptr, 0);
  CHECK(binder != nullptr, "criFsBinder_Create returns handle");
  unsigned bind_id = 0;
  int binder_status = -1;
  CHECK(cri_criFsBinder_BindFile(binder, nullptr, "/tmp/trt_cri_missing.bin",
                                 nullptr, 0, &bind_id) != 0,
        "BindFile missing file returns CriError");
  CHECK(cri_criFsBinder_GetStatus(binder, &binder_status) == 0 &&
            binder_status == 6,
        "binder status ERROR after failed bind");
  CHECK(cri_criFsBinder_BindFile(binder, nullptr, acb_path, nullptr, 0,
                                 &bind_id) == 0 && bind_id != 0,
        "BindFile real file succeeds with bind id");
  CHECK(cri_criFsBinder_GetStatus(binder, &binder_status) == 0 &&
            binder_status == 2,
        "binder status COMPLETE after real bind");
  cri_criFsBinder_Destroy(binder);
  cri_criFs_Finalize();
  unlink(acb_path);
  unlink("/tmp/trt_cri_bad.acb");
  unlink("/tmp/trt_cri_test.awb");
  unlink(wav_path);
  unlink(usm_path);

  // 5. DirectStorage (real async IDStorageFactory / File / Queue / StatusArray)
  printf("-- DirectStorage\n");
  CHECK(trt_bridge_register_dstorage() == 0, "trt_bridge_register_dstorage succeeds");
  CHECK(dstorage_DStorageSetConfiguration(nullptr) == 0, "DStorageSetConfiguration succeeds");
  CHECK(dstorage_DStorageSetConfiguration1(nullptr) == 0, "DStorageSetConfiguration1 succeeds");
  void* factory = (void*)0x1234;
  CHECK(dstorage_DStorageGetFactory(nullptr, &factory) != 0 && factory == nullptr,
        "DStorageGetFactory rejects null IID cleanly and nulls ppv");

  {
    struct test_guid { unsigned d1; unsigned short d2, d3; unsigned char d4[8]; };
    static constexpr test_guid k_factory_iid = {0x6924ea0cu, 0xc3cdu, 0x4826u, {0xb1, 0x0a, 0xf6, 0x4f, 0x4e, 0xd9, 0x27, 0xc1}};
    static constexpr test_guid k_file_iid = {0x5de95e7bu, 0x955au, 0x4868u, {0xa7, 0x3c, 0x24, 0x3b, 0x29, 0xf4, 0xb8, 0xda}};
    static constexpr test_guid k_status_iid = {0x82397587u, 0x7cd5u, 0x453bu, {0xa0, 0x2e, 0x31, 0x37, 0x9b, 0xd6, 0x46, 0x56}};
    static constexpr test_guid k_queue1_iid = {0xdd2f482cu, 0x5effu, 0x41e8u, {0x9c, 0x9e, 0xd2, 0x37, 0x4b, 0x27, 0x81, 0x28}};

    CHECK(dstorage_DStorageGetFactory(&k_factory_iid, &factory) == 0 && factory != nullptr,
          "DStorageGetFactory returns IDStorageFactory");

    char tmpl[] = "/tmp/trt_dstorage_XXXXXX";
    int fd = mkstemp(tmpl);
    CHECK(fd >= 0, "created temp test payload");
    const char payload[] = "DIRECTSTORAGE_TIRAMISU_PAYLOAD_123456";
    CHECK(write(fd, payload, sizeof(payload) - 1) == (ssize_t)(sizeof(payload) - 1),
          "wrote test payload");
    close(fd);

    u16 wpath[256] = {};
    for (size_t i = 0; tmpl[i] && i + 1 < 256; ++i) wpath[i] = (u16)(unsigned char)tmpl[i];

    auto** fvt = *(void***)factory;
    typedef long(TRT_GUEST_ABI* create_queue_fn)(void*, const void*, const void*, void**);
    typedef long(TRT_GUEST_ABI* open_file_fn)(void*, const u16*, const void*, void**);
    typedef long(TRT_GUEST_ABI* create_status_fn)(void*, u32, const char*, const void*, void**);
    typedef u32(TRT_GUEST_ABI* release_fn)(void*);

    void* file = nullptr;
    CHECK(((open_file_fn)fvt[4])(factory, wpath, &k_file_iid, &file) == 0 && file != nullptr,
          "IDStorageFactory::OpenFile opens real file");

    void* status = nullptr;
    CHECK(((create_status_fn)fvt[5])(factory, 4, "test_status", &k_status_iid, &status) == 0 &&
              status != nullptr,
          "IDStorageFactory::CreateStatusArray creates status array");

    struct { u64 source_type; u16 capacity; int8_t priority; const char* name; void* device; } qdesc = {
        0, 0x80u, 0, "test_q", nullptr};
    void* queue = nullptr;
    CHECK(((create_queue_fn)fvt[3])(factory, &qdesc, &k_queue1_iid, &queue) == 0 && queue != nullptr,
          "IDStorageFactory::CreateQueue creates async IDStorageQueue1");

    u8 dst[64] = {};
    struct {
      u8 options[16];
      u8 source[24];
      u8 destination[40];
      u32 uncompressed_size;
      u64 cancellation_tag;
      const char* name;
    } req = {};
    u32 read_offset_sz = (u32)(sizeof(payload) - 1);
    memcpy(req.source + 0, &file, 8);
    u64 off0 = 0;
    memcpy(req.source + 8, &off0, 8);
    memcpy(req.source + 16, &read_offset_sz, 4);
    void* dst_ptr = dst;
    memcpy(req.destination + 0, &dst_ptr, 8);
    memcpy(req.destination + 8, &read_offset_sz, 4);
    req.uncompressed_size = read_offset_sz;

    auto** qvt = *(void***)queue;
    typedef void(TRT_GUEST_ABI* enqueue_req_fn)(void*, const void*);
    typedef void(TRT_GUEST_ABI* enqueue_stat_fn)(void*, void*, u32);
    typedef void(TRT_GUEST_ABI* submit_fn)(void*);
    typedef void(TRT_GUEST_ABI* close_fn)(void*);
    ((enqueue_req_fn)qvt[3])(queue, &req);
    ((enqueue_stat_fn)qvt[4])(queue, status, 0);
    ((submit_fn)qvt[6])(queue);

    auto** svt = *(void***)status;
    typedef u8(TRT_GUEST_ABI* is_complete_fn)(void*, u32);
    typedef long(TRT_GUEST_ABI* get_hr_fn)(void*, u32);
    bool done = false;
    for (int i = 0; i < 200; ++i) {
      if (((is_complete_fn)svt[3])(status, 0)) {
        done = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(done && ((get_hr_fn)svt[4])(status, 0) == 0,
          "IDStorageQueue async read completed with S_OK");
    CHECK(memcmp(dst, payload, sizeof(payload) - 1) == 0,
          "DirectStorage read transferred exact file bytes into memory");

    // Compressed (GDeflate/zlib) DirectStorage read.
    {
      static const unsigned char zpayload[] = {120, 156, 115, 241, 12, 114, 117, 14, 9, 14, 241, 15, 114, 116, 119, 141, 15, 241, 12, 114, 244, 245, 12, 14, 141, 15, 112, 140, 244, 241, 119, 116, 137, 55, 52, 50, 54, 49, 53, 3, 0, 209, 128, 10, 155};
      char ztmpl[] = "/tmp/trt_dstorage_z_XXXXXX";
      int zfd = mkstemp(ztmpl);
      CHECK(zfd >= 0, "created temp compressed payload");
      CHECK(write(zfd, zpayload, sizeof(zpayload)) == (ssize_t)sizeof(zpayload), "wrote compressed payload");
      close(zfd);
      u16 zwpath[256] = {};
      for (size_t i = 0; ztmpl[i] && i + 1 < 256; ++i) zwpath[i] = (u16)(unsigned char)ztmpl[i];
      void* zfile = nullptr;
      CHECK(((open_file_fn)fvt[4])(factory, zwpath, &k_file_iid, &zfile) == 0 && zfile != nullptr, "OpenFile compressed");
      u8 zdst[64] = {};
      struct {
        u8 options[16];
        u8 source[24];
        u8 destination[40];
        u32 uncompressed_size;
        u64 cancellation_tag;
        const char* name;
      } zreq = {};
      zreq.options[0] = 1; // compression format non-zero
      u32 zcomp_sz = (u32)sizeof(zpayload);
      memcpy(zreq.source + 0, &zfile, 8);
      u64 zoff0 = 0;
      memcpy(zreq.source + 8, &zoff0, 8);
      memcpy(zreq.source + 16, &zcomp_sz, 4);
      void* zdst_ptr = zdst;
      memcpy(zreq.destination + 0, &zdst_ptr, 8);
      u32 zunc = 37;
      memcpy(zreq.destination + 8, &zunc, 4);
      zreq.uncompressed_size = zunc;
      void* zstatus = nullptr;
      CHECK(((create_status_fn)fvt[5])(factory, 4, "z_status", &k_status_iid, &zstatus) == 0 && zstatus != nullptr, "status array compressed");
      void* zqueue = nullptr;
      struct { u64 source_type; u16 capacity; int8_t priority; const char* name; void* device; } zqdesc = {0, 0x80u, 0, "z_q", nullptr};
      CHECK(((create_queue_fn)fvt[3])(factory, &zqdesc, &k_queue1_iid, &zqueue) == 0 && zqueue != nullptr, "queue compressed");
      auto** zqvt = *(void***)zqueue;
      auto** zsvt = *(void***)zstatus;
      ((enqueue_req_fn)zqvt[3])(zqueue, &zreq);
      ((enqueue_stat_fn)zqvt[4])(zqueue, zstatus, 0);
      ((submit_fn)zqvt[6])(zqueue);
      bool zdone = false;
      for (int i = 0; i < 200; ++i) {
        if (((is_complete_fn)zsvt[3])(zstatus, 0)) { zdone = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      CHECK(zdone && ((get_hr_fn)zsvt[4])(zstatus, 0) == 0, "compressed read completed with S_OK");
      CHECK(memcmp(zdst, "DIRECTSTORAGE_TIRAMISU_PAYLOAD_123456", 37) == 0, "DirectStorage decompressed exact bytes");
      ((close_fn)zqvt[8])(zqueue);
      ((release_fn)zqvt[2])(zqueue);
      ((release_fn)zsvt[2])(zstatus);
      auto** zfilevt = *(void***)zfile;
      ((close_fn)zfilevt[3])(zfile);
      unlink(ztmpl);
    }

    ((close_fn)qvt[8])(queue);
    ((release_fn)qvt[2])(queue);
    ((release_fn)svt[2])(status);
    auto** filevt = *(void***)file;
    ((close_fn)filevt[3])(file);
    ((release_fn)filevt[2])(file);
    ((release_fn)fvt[2])(factory);
    unlink(tmpl);
  }

  // 6. D3D9 PERF
  printf("-- D3D9 PERF\n");
  CHECK(trt_bridge_register_d3d9() == 0, "trt_bridge_register_d3d9 succeeds");
  trt_D3DPERF_SetOptions(1);
  CHECK(trt_D3DPERF_QueryRepeatFrame() == 0, "D3DPERF_QueryRepeatFrame returns 0");
  CHECK(trt_D3DPERF_GetStatus(nullptr) == 0, "D3DPERF_GetStatus returns 0");

  // 7. Epic Online Services (EOS) & GOG Galaxy (honest offline-safe)
  printf("-- Epic Online Services & GOG Galaxy\n");
  CHECK(trt_bridge_register_eos() == 0, "trt_bridge_register_eos succeeds");
  CHECK(eos_Initialize(nullptr) == 0, "EOS_Initialize succeeds");
  CHECK(eos_GetVersion() != nullptr && strstr(eos_GetVersion(), "tiramisu") != nullptr,
        "EOS_GetVersion reports version string");
  void* eos_plat = eos_Platform_Create(nullptr);
  CHECK(eos_plat != nullptr, "EOS_Platform_Create returns handle");
  CHECK(eos_Platform_CheckForLauncherAndRestart(eos_plat) == 24 /*EOS_NoChange*/,
        "EOS_Platform_CheckForLauncherAndRestart returns EOS_NoChange (does not exit game)");
  void* eos_auth = eos_Platform_GetAuthInterface(eos_plat);
  CHECK(eos_auth != nullptr, "EOS_Platform_GetAuthInterface returns handle");
  CHECK(eos_Platform_GetAntiCheatClientInterface(eos_plat) == nullptr,
        "EOS_Platform_GetAntiCheatClientInterface honestly returns NULL (no AC bypass)");
  {
    static int eos_cb_res = -1;
    static void* eos_cb_cd = nullptr;
    struct cb_info { int res; int pad; void* cd; };
    auto cb = +[](const void* p) TRT_GUEST_ABI {
      const auto* ci = static_cast<const cb_info*>(p);
      eos_cb_res = ci->res;
      eos_cb_cd = ci->cd;
    };
    int marker = 77;
    eos_Auth_Login(eos_auth, nullptr, &marker, (void*)cb);
    eos_Platform_Tick(eos_plat);
    CHECK(eos_cb_res == 1 /*EOS_NoConnection*/ && eos_cb_cd == &marker,
          "EOS_Auth_Login + Tick delivers honest EOS_NoConnection callback");
  }
  {
    // EOS missing families: every export resolves on the EOS DLL name with
    // a registered x86 arity, async ops complete EOS_NoConnection via Tick,
    // sync/copy/count surface fails honestly, anti-cheat stays absent.
    static const struct { const char* name; int arity; } k_eos_family[] = {
      {"EOS_Auth_Logout", 4},
      {"EOS_Auth_CopyUserAuthToken", 3},
      {"EOS_Auth_Token_Release", 1},
      {"EOS_Auth_VerifyUserAuth", 4},
      {"EOS_Auth_QueryIdToken", 4},
      {"EOS_Auth_CopyIdToken", 3},
      {"EOS_Auth_IdToken_Release", 1},
      {"EOS_Auth_DeletePersistentAuth", 4},
      {"EOS_Auth_LinkAccount", 4},
      {"EOS_Connect_CreateUser", 4},
      {"EOS_Connect_LinkAccount", 4},
      {"EOS_Connect_UnlinkAccount", 4},
      {"EOS_Connect_CreateDeviceId", 4},
      {"EOS_Connect_DeleteDeviceId", 4},
      {"EOS_Connect_QueryExternalAccountMappings", 4},
      {"EOS_Connect_GetExternalAccountMappings", 2},
      {"EOS_Connect_QueryProductUserIdMappings", 4},
      {"EOS_Connect_GetProductUserExternalAccountCount", 2},
      {"EOS_Connect_CopyProductUserExternalAccountByIndex", 3},
      {"EOS_Connect_ExternalAccountInfo_Release", 1},
      {"EOS_Connect_CopyProductUserInfo", 3},
      {"EOS_Connect_ProductUserInfo_Release", 1},
      {"EOS_Ecom_QueryEntitlements", 4},
      {"EOS_Ecom_GetEntitlementsCount", 2},
      {"EOS_Ecom_CopyEntitlementByIndex", 3},
      {"EOS_Ecom_CopyEntitlementById", 3},
      {"EOS_Ecom_Entitlement_Release", 1},
      {"EOS_Ecom_QueryEntitlementToken", 4},
      {"EOS_Ecom_RedeemEntitlements", 4},
      {"EOS_Ecom_QueryOffers", 4},
      {"EOS_Ecom_GetOfferCount", 2},
      {"EOS_Ecom_CopyOfferByIndex", 3},
      {"EOS_Ecom_CopyOfferById", 3},
      {"EOS_Ecom_CatalogOffer_Release", 1},
      {"EOS_Ecom_GetOfferItemCount", 2},
      {"EOS_Ecom_CopyOfferItemByIndex", 3},
      {"EOS_Ecom_CatalogItem_Release", 1},
      {"EOS_Ecom_Checkout", 4},
      {"EOS_Ecom_CopyTransactionById", 3},
      {"EOS_Ecom_Transaction_Release", 1},
      {"EOS_Ecom_Transaction_GetEntitlementsCount", 2},
      {"EOS_Ecom_Transaction_CopyEntitlementByIndex", 3},
      {"EOS_Ecom_QueryOwnershipToken", 4},
      {"EOS_Achievements_QueryPlayerAchievements", 4},
      {"EOS_Achievements_UnlockAchievements", 4},
      {"EOS_Achievements_CopyAchievementDefinitionV2ByIndex", 3},
      {"EOS_Achievements_CopyAchievementDefinitionV2ByAchievementId", 3},
      {"EOS_Achievements_DefinitionV2_Release", 1},
      {"EOS_Achievements_GetPlayerAchievementCount", 2},
      {"EOS_Achievements_CopyPlayerAchievementByIndex", 3},
      {"EOS_Achievements_PlayerAchievement_Release", 1},
      {"EOS_Achievements_AddNotifyAchievementsUnlockedV2", 4},
      {"EOS_Achievements_RemoveNotifyAchievementsUnlockedV2", 2},
      {"EOS_Stats_IngestStat", 4},
      {"EOS_Stats_QueryStats", 4},
      {"EOS_Stats_GetStatsCount", 2},
      {"EOS_Stats_CopyStatByIndex", 3},
      {"EOS_Stats_CopyStatByName", 3},
      {"EOS_Stats_Stat_Release", 1},
      {"EOS_Leaderboards_QueryLeaderboardDefinitions", 4},
      {"EOS_Leaderboards_GetLeaderboardDefinitionCount", 2},
      {"EOS_Leaderboards_CopyLeaderboardDefinitionByIndex", 3},
      {"EOS_Leaderboards_Definition_Release", 1},
      {"EOS_Leaderboards_QueryLeaderboardRanks", 4},
      {"EOS_Leaderboards_GetLeaderboardRecordCount", 2},
      {"EOS_Leaderboards_CopyLeaderboardRecordByIndex", 3},
      {"EOS_Leaderboards_CopyLeaderboardRecordByUserId", 3},
      {"EOS_Leaderboards_LeaderboardRecord_Release", 1},
      {"EOS_Leaderboards_QueryLeaderboardUserScores", 4},
      {"EOS_Leaderboards_GetLeaderboardUserScoreCount", 2},
      {"EOS_Leaderboards_CopyLeaderboardUserScoreByIndex", 3},
      {"EOS_Leaderboards_LeaderboardUserScore_Release", 1},
      {"EOS_Friends_QueryFriends", 4},
      {"EOS_Friends_GetFriendsCount", 2},
      {"EOS_Friends_GetFriendAtIndex", 2},
      {"EOS_Friends_GetStatus", 2},
      {"EOS_Friends_SendInvite", 4},
      {"EOS_Friends_AcceptInvite", 4},
      {"EOS_Friends_RejectInvite", 4},
      {"EOS_Friends_AddNotifyFriendsUpdate", 4},
      {"EOS_Friends_RemoveNotifyFriendsUpdate", 2},
      {"EOS_UserInfo_QueryUserInfo", 4},
      {"EOS_UserInfo_CopyUserInfo", 3},
      {"EOS_UserInfo_Release", 1},
      {"EOS_UserInfo_QueryUserInfoByDisplayName", 4},
      {"EOS_UserInfo_GetUserInfoCount", 2},
      {"EOS_UserInfo_CopyUserInfoByIndex", 3},
      {"EOS_UserInfo_CopyBestDisplayName", 3},
      {"EOS_UserInfo_BestDisplayName_Release", 1},
      {"EOS_Presence_QueryPresence", 4},
      {"EOS_Presence_HasPresence", 2},
      {"EOS_Presence_CopyPresence", 3},
      {"EOS_Presence_Info_Release", 1},
      {"EOS_Presence_CreatePresenceModification", 3},
      {"EOS_PresenceModification_SetStatus", 2},
      {"EOS_PresenceModification_SetRawRichText", 2},
      {"EOS_PresenceModification_SetData", 2},
      {"EOS_PresenceModification_DeleteData", 2},
      {"EOS_PresenceModification_SetJoinInfo", 2},
      {"EOS_PresenceModification_Release", 1},
      {"EOS_Presence_SetPresence", 4},
      {"EOS_Presence_AddNotifyOnPresenceChanged", 4},
      {"EOS_Presence_RemoveNotifyOnPresenceChanged", 2},
      {"EOS_PlayerDataStorage_QueryFileList", 4},
      {"EOS_PlayerDataStorage_GetFileMetadataCount", 2},
      {"EOS_PlayerDataStorage_CopyFileMetadataAtIndex", 3},
      {"EOS_PlayerDataStorage_CopyFileMetadataByFilename", 3},
      {"EOS_PlayerDataStorage_FileMetadata_Release", 1},
      {"EOS_PlayerDataStorage_ReadFile", 4},
      {"EOS_PlayerDataStorage_WriteFile", 4},
      {"EOS_PlayerDataStorage_DuplicateFile", 4},
      {"EOS_PlayerDataStorage_DeleteFile", 4},
      {"EOS_TitleStorage_QueryFileList", 4},
      {"EOS_TitleStorage_GetFileMetadataCount", 2},
      {"EOS_TitleStorage_CopyFileMetadataAtIndex", 3},
      {"EOS_TitleStorage_CopyFileMetadataByFilename", 3},
      {"EOS_TitleStorage_FileMetadata_Release", 1},
      {"EOS_TitleStorage_ReadFile", 4},
      {"EOS_TitleStorage_DeleteCache", 4},
      {"EOS_Lobby_CreateLobby", 4},
      {"EOS_Lobby_DestroyLobby", 4},
      {"EOS_Lobby_JoinLobby", 4},
      {"EOS_Lobby_LeaveLobby", 4},
      {"EOS_Lobby_UpdateLobby", 4},
      {"EOS_Lobby_PromoteMember", 4},
      {"EOS_Lobby_KickMember", 4},
      {"EOS_Lobby_HardMuteMember", 4},
      {"EOS_Lobby_CreateLobbyModification", 3},
      {"EOS_Lobby_CreateLobbySearch", 3},
      {"EOS_Lobby_CopyLobbyDetailsHandle", 3},
      {"EOS_Lobby_IsRTCRoomConnected", 2},
      {"EOS_LobbyModification_SetBucketId", 2},
      {"EOS_LobbyModification_SetMaxMembers", 2},
      {"EOS_LobbyModification_SetPermissionLevel", 2},
      {"EOS_LobbyModification_SetAllowInvites", 2},
      {"EOS_LobbyModification_SetEnableRTCRoom", 2},
      {"EOS_LobbyModification_AddAttribute", 2},
      {"EOS_LobbyModification_RemoveAttribute", 2},
      {"EOS_LobbyModification_AddMemberAttribute", 2},
      {"EOS_LobbyModification_RemoveMemberAttribute", 2},
      {"EOS_LobbyModification_Release", 1},
      {"EOS_LobbySearch_SetLobbyId", 2},
      {"EOS_LobbySearch_SetMaxResults", 2},
      {"EOS_LobbySearch_SetParameter", 2},
      {"EOS_LobbySearch_SetTargetUserId", 2},
      {"EOS_LobbySearch_Find", 4},
      {"EOS_LobbySearch_GetSearchResultCount", 2},
      {"EOS_LobbySearch_CopySearchResultByIndex", 3},
      {"EOS_LobbySearch_Release", 1},
      {"EOS_LobbyDetails_CopyInfo", 3},
      {"EOS_LobbyDetails_Info_Release", 1},
      {"EOS_LobbyDetails_GetMemberCount", 2},
      {"EOS_LobbyDetails_GetMemberByIndex", 2},
      {"EOS_LobbyDetails_CopyMemberInfo", 3},
      {"EOS_LobbyDetails_MemberInfo_Release", 1},
      {"EOS_LobbyDetails_GetLobbyOwner", 2},
      {"EOS_LobbyDetails_GetAttributeCount", 2},
      {"EOS_LobbyDetails_CopyAttributeByIndex", 3},
      {"EOS_LobbyDetails_CopyAttributeByKey", 3},
      {"EOS_LobbyDetails_Attribute_Release", 1},
      {"EOS_LobbyDetails_GetMemberAttributeCount", 2},
      {"EOS_LobbyDetails_CopyMemberAttributeByIndex", 3},
      {"EOS_LobbyDetails_CopyMemberAttributeByKey", 3},
      {"EOS_LobbyDetails_Release", 1},
      {"EOS_Lobby_AddNotifyLobbyUpdate", 4},
      {"EOS_Lobby_RemoveNotifyLobbyUpdate", 2},
      {"EOS_Lobby_AddNotifyLobbyMemberUpdate", 4},
      {"EOS_Lobby_RemoveNotifyLobbyMemberUpdate", 2},
      {"EOS_Lobby_AddNotifyLobbyMemberStatusReceived", 4},
      {"EOS_Lobby_RemoveNotifyLobbyMemberStatusReceived", 2},
      {"EOS_Lobby_AddNotifyLobbyInviteReceived", 4},
      {"EOS_Lobby_RemoveNotifyLobbyInviteReceived", 2},
      {"EOS_Lobby_AddNotifyLobbyInviteAccepted", 4},
      {"EOS_Lobby_RemoveNotifyLobbyInviteAccepted", 2},
      {"EOS_Lobby_AddNotifyJoinLobbyAccepted", 4},
      {"EOS_Lobby_RemoveNotifyJoinLobbyAccepted", 2},
      {"EOS_Lobby_AddNotifyLeaveLobbyRequested", 4},
      {"EOS_Lobby_RemoveNotifyLeaveLobbyRequested", 2},
      {"EOS_Sessions_CreateSessionModification", 3},
      {"EOS_Sessions_UpdateSession", 4},
      {"EOS_Sessions_DestroySession", 4},
      {"EOS_Sessions_JoinSession", 4},
      {"EOS_Sessions_StartSession", 4},
      {"EOS_Sessions_EndSession", 4},
      {"EOS_Sessions_RegisterPlayers", 4},
      {"EOS_Sessions_UnregisterPlayers", 4},
      {"EOS_Sessions_CreateSessionSearch", 3},
      {"EOS_Sessions_CopyActiveSessionHandle", 3},
      {"EOS_Sessions_DumpSessionState", 2},
      {"EOS_SessionModification_SetSessionId", 2},
      {"EOS_SessionModification_SetHostAddress", 2},
      {"EOS_SessionModification_SetPermissionLevel", 2},
      {"EOS_SessionModification_SetJoinInProgressAllowed", 2},
      {"EOS_SessionModification_SetMaxPlayers", 2},
      {"EOS_SessionModification_SetSanctionsEnabled", 2},
      {"EOS_SessionModification_AddAttribute", 2},
      {"EOS_SessionModification_RemoveAttribute", 2},
      {"EOS_SessionModification_Release", 1},
      {"EOS_SessionSearch_SetSessionId", 2},
      {"EOS_SessionSearch_SetMaxResults", 2},
      {"EOS_SessionSearch_SetParameter", 2},
      {"EOS_SessionSearch_SetTargetUserId", 2},
      {"EOS_SessionSearch_Find", 4},
      {"EOS_SessionSearch_GetSearchResultCount", 2},
      {"EOS_SessionSearch_CopySearchResultByIndex", 3},
      {"EOS_SessionSearch_Release", 1},
      {"EOS_SessionDetails_CopyInfo", 3},
      {"EOS_SessionDetails_Info_Release", 1},
      {"EOS_SessionDetails_GetSessionAttributeCount", 2},
      {"EOS_SessionDetails_CopySessionAttributeByIndex", 3},
      {"EOS_SessionDetails_CopySessionAttributeByKey", 3},
      {"EOS_SessionDetails_Attribute_Release", 1},
      {"EOS_SessionDetails_Release", 1},
      {"EOS_ActiveSession_CopyInfo", 3},
      {"EOS_ActiveSession_Info_Release", 1},
      {"EOS_ActiveSession_GetRegisteredPlayerCount", 2},
      {"EOS_ActiveSession_GetRegisteredPlayerByIndex", 2},
      {"EOS_ActiveSession_Release", 1},
      {"EOS_Sessions_AddNotifySessionInviteReceived", 4},
      {"EOS_Sessions_RemoveNotifySessionInviteReceived", 2},
      {"EOS_Sessions_AddNotifySessionInviteAccepted", 4},
      {"EOS_Sessions_RemoveNotifySessionInviteAccepted", 2},
      {"EOS_Sessions_AddNotifyJoinSessionAccepted", 4},
      {"EOS_Sessions_RemoveNotifyJoinSessionAccepted", 2},
      {"EOS_P2P_SendPacket", 2},
      {"EOS_P2P_AcceptConnection", 2},
      {"EOS_P2P_CloseConnection", 2},
      {"EOS_P2P_CloseConnections", 2},
      {"EOS_P2P_ClearPacketQueue", 2},
      {"EOS_P2P_SetRelayControl", 2},
      {"EOS_P2P_SetPortRange", 2},
      {"EOS_P2P_QueryNATType", 4},
      {"EOS_P2P_AddNotifyIncomingPacketQueueFull", 4},
      {"EOS_P2P_RemoveNotifyIncomingPacketQueueFull", 2},
      {"EOS_P2P_AddNotifyPeerConnectionRequest", 4},
      {"EOS_P2P_RemoveNotifyPeerConnectionRequest", 2},
      {"EOS_P2P_AddNotifyPeerConnectionEstablished", 4},
      {"EOS_P2P_RemoveNotifyPeerConnectionEstablished", 2},
      {"EOS_P2P_AddNotifyPeerConnectionInterrupted", 4},
      {"EOS_P2P_RemoveNotifyPeerConnectionInterrupted", 2},
      {"EOS_P2P_AddNotifyPeerConnectionClosed", 4},
      {"EOS_P2P_RemoveNotifyPeerConnectionClosed", 2},
      {"EOS_RTC_JoinRoom", 4},
      {"EOS_RTC_LeaveRoom", 4},
      {"EOS_RTC_BlockParticipant", 4},
      {"EOS_RTC_SetSetting", 2},
      {"EOS_RTC_AddNotifyDisconnected", 4},
      {"EOS_RTC_RemoveNotifyDisconnected", 2},
      {"EOS_RTC_AddNotifyParticipantStatusChanged", 4},
      {"EOS_RTC_RemoveNotifyParticipantStatusChanged", 2},
      {"EOS_RTC_AddNotifyRoomStatisticsUpdated", 4},
      {"EOS_RTC_RemoveNotifyRoomStatisticsUpdated", 2},
      {"EOS_RTCAudio_AddNotifyAudioBeforeRender", 4},
      {"EOS_RTCAudio_RemoveNotifyAudioBeforeRender", 2},
      {"EOS_RTCAudio_AddNotifyAudioBeforeSend", 4},
      {"EOS_RTCAudio_RemoveNotifyAudioBeforeSend", 2},
      {"EOS_RTCAudio_AddNotifyAudioDevicesChanged", 4},
      {"EOS_RTCAudio_RemoveNotifyAudioDevicesChanged", 2},
      {"EOS_RTCAudio_UpdateReceiving", 4},
      {"EOS_RTCAudio_UpdateSending", 4},
      {"EOS_RTCAudio_QueryInputDevicesInfo", 4},
      {"EOS_RTCAudio_GetInputDevicesCount", 2},
      {"EOS_RTCAudio_CopyInputDeviceInformationByIndex", 3},
      {"EOS_RTCAudio_InputDeviceInformation_Release", 1},
      {"EOS_RTCAudio_QueryOutputDevicesInfo", 4},
      {"EOS_RTCAudio_GetOutputDevicesCount", 2},
      {"EOS_RTCAudio_CopyOutputDeviceInformationByIndex", 3},
      {"EOS_RTCAudio_OutputDeviceInformation_Release", 1},
      {"EOS_RTCData_AddNotifyDataReceived", 4},
      {"EOS_RTCData_RemoveNotifyDataReceived", 2},
      {"EOS_RTCData_SendData", 4},
      {"EOS_Sanctions_QueryActivePlayerSanctions", 4},
      {"EOS_Sanctions_GetPlayerSanctionCount", 2},
      {"EOS_Sanctions_CopyPlayerSanctionByIndex", 3},
      {"EOS_Sanctions_PlayerSanction_Release", 1},
      {"EOS_Sanctions_CreatePlayerSanctionAppeal", 4},
      {"EOS_Reports_SendPlayerBehaviorReport", 4},
      {"EOS_Mods_EnumerateMods", 4},
      {"EOS_Mods_CopyModInfo", 3},
      {"EOS_Mods_ModInfo_Release", 1},
      {"EOS_Mods_InstallMod", 4},
      {"EOS_Mods_UninstallMod", 4},
      {"EOS_Mods_UpdateMod", 4},
      {"EOS_CustomInvites_SendCustomInvite", 4},
      {"EOS_CustomInvites_SetCustomInvite", 2},
      {"EOS_CustomInvites_FinalizeInvite", 2},
      {"EOS_CustomInvites_RejectInvite", 2},
      {"EOS_CustomInvites_AddNotifyCustomInviteReceived", 4},
      {"EOS_CustomInvites_RemoveNotifyCustomInviteReceived", 2},
      {"EOS_CustomInvites_AddNotifyCustomInviteAccepted", 4},
      {"EOS_CustomInvites_RemoveNotifyCustomInviteAccepted", 2},
      {"EOS_CustomInvites_AddNotifyRequestToJoinReceived", 4},
      {"EOS_CustomInvites_RemoveNotifyRequestToJoinReceived", 2},
      {"EOS_ProgressionSnapshot_BeginSnapshot", 4},
      {"EOS_ProgressionSnapshot_AddProgression", 2},
      {"EOS_ProgressionSnapshot_SubmitSnapshot", 4},
      {"EOS_ProgressionSnapshot_DeleteSnapshot", 4},
      {"EOS_KWS_QueryAgeGate", 4},
      {"EOS_KWS_RequestPermissions", 4},
      {"EOS_KWS_GetPermissionsCount", 2},
      {"EOS_KWS_CopyPermissionByKey", 3},
      {"EOS_KWS_PermissionStatus_Release", 1},
      {"EOS_KWS_CreateUser", 4},
      {"EOS_KWS_UpdateParentEmail", 4},
      {"EOS_UI_ShowFriends", 4},
      {"EOS_UI_HideFriends", 4},
      {"EOS_UI_IsFriendsVisible", 2},
      {"EOS_P2P_ReceivePacket", 7},
      {"EOS_P2P_GetNextReceivedPacketSize", 3},
      {"EOS_P2P_GetRelayControl", 3},
      {"EOS_P2P_GetPortRange", 4},
      {"EOS_P2P_GetNATType", 1},
      {"EOS_Lobby_GetRTCRoomName", 4},
      {"EOS_RTC_GetAudioInterface", 1},
      {"EOS_RTC_GetDataInterface", 1},
      {"EOS_ContinuanceToken_IsValid", 1},
    };
    for (const auto& e : k_eos_family) {
      if (trt_module_query("EOSSDK-Win64-Shipping.dll", e.name) != 1 ||
          trt_abi_arg_count("EOSSDK-Win32-Shipping.dll", e.name) != e.arity) {
        fprintf(stderr, "FAIL EOS family export %s (arity %d)\n", e.name,
                e.arity);
        exit(1);
      }
    }
    CHECK(trt_module_query("EOSSDK-Win64-Shipping.dll",
                           "EOS_AntiCheatClient_BeginSession") == 0,
          "EOS anti-cheat client is plainly NOT SUPPORTED (no exports)");
    printf("  PASS EOS missing families resolve with arity (%zu exports)\n",
           sizeof(k_eos_family) / sizeof(k_eos_family[0]));

    static int fam_cb_count = 0;
    static int fam_cb_bad = 0;
    static void* fam_cb_expect_cd = nullptr;
    struct fam_info { int res; int pad; void* cd; };
    auto fam_cb = +[](const void* p) TRT_GUEST_ABI {
      const auto* ci = static_cast<const fam_info*>(p);
      ++fam_cb_count;
      if (ci->res != 1 /*EOS_NoConnection*/ || ci->cd != fam_cb_expect_cd)
        ++fam_cb_bad;
    };
    using async_fn = void (TRT_GUEST_ABI*)(void*, const void*, void*, void*);
    static const char* const k_async_ops[] = {
      "EOS_Lobby_CreateLobby", "EOS_Lobby_JoinLobby", "EOS_Sessions_JoinSession",
      "EOS_P2P_QueryNATType", "EOS_RTC_JoinRoom", "EOS_Stats_IngestStat",
      "EOS_Stats_QueryStats", "EOS_Leaderboards_QueryLeaderboardRanks",
      "EOS_PlayerDataStorage_ReadFile", "EOS_TitleStorage_ReadFile",
      "EOS_Presence_QueryPresence", "EOS_Friends_QueryFriends",
      "EOS_Sanctions_QueryActivePlayerSanctions",
      "EOS_Reports_SendPlayerBehaviorReport", "EOS_Mods_EnumerateMods",
      "EOS_CustomInvites_SendCustomInvite", "EOS_Ecom_Checkout",
      "EOS_Achievements_UnlockAchievements", "EOS_Connect_CreateUser",
      "EOS_LobbySearch_Find", "EOS_SessionSearch_Find",
    };
    int fam_marker = 99;
    fam_cb_expect_cd = &fam_marker;
    for (const char* name : k_async_ops) {
      void* fn = trt_resolve_export("EOSSDK-Win64-Shipping.dll", name, 0);
      CHECK(fn != nullptr, name);
      reinterpret_cast<async_fn>(fn)(eos_auth, nullptr, &fam_marker,
                                     (void*)fam_cb);
    }
    eos_Platform_Tick(eos_plat);
    CHECK(fam_cb_count == (int)(sizeof(k_async_ops) / sizeof(k_async_ops[0])) &&
              fam_cb_bad == 0,
          "EOS family async ops all complete EOS_NoConnection with client data");

    using sync2_fn = int (TRT_GUEST_ABI*)(void*, const void*);
    using copy3_fn = int (TRT_GUEST_ABI*)(void*, const void*, void**);
    auto resolve = [](const char* name) {
      return trt_resolve_export("EOSSDK-Win64-Shipping.dll", name, 0);
    };
    CHECK(reinterpret_cast<sync2_fn>(resolve("EOS_P2P_SendPacket"))(
              eos_auth, nullptr) == 1 /*EOS_NoConnection*/,
          "EOS_P2P_SendPacket honestly returns EOS_NoConnection");
    CHECK(reinterpret_cast<sync2_fn>(resolve("EOS_Stats_GetStatsCount"))(
              eos_auth, nullptr) == 0,
          "EOS_Stats_GetStatsCount is 0 offline");
    void* out = &fam_marker;
    CHECK(reinterpret_cast<copy3_fn>(
              resolve("EOS_Leaderboards_CopyLeaderboardRecordByIndex"))(
              eos_auth, nullptr, &out) == 18 /*EOS_NotFound*/ && out == nullptr,
          "EOS copy from empty offline cache is EOS_NotFound with NULL out");
    out = &fam_marker;
    CHECK(reinterpret_cast<copy3_fn>(resolve("EOS_Auth_CopyUserAuthToken"))(
              eos_auth, nullptr, &out) == 18 && out == nullptr,
          "EOS_Auth_CopyUserAuthToken never fakes a token");
    void* mod = nullptr;
    CHECK(reinterpret_cast<copy3_fn>(
              resolve("EOS_Lobby_CreateLobbyModification"))(
              eos_auth, nullptr, &mod) == 0 && mod != nullptr,
          "EOS lobby modification is a real local handle");
    CHECK(reinterpret_cast<sync2_fn>(
              resolve("EOS_LobbyModification_SetBucketId"))(mod, nullptr) == 0,
          "EOS lobby modification setter accepts local config");
    reinterpret_cast<void (TRT_GUEST_ABI*)(void*)>(
        resolve("EOS_LobbyModification_Release"))(mod);
    using recv_fn = int (TRT_GUEST_ABI*)(void*, const void*, void*, void*,
                                         void*, void*, unsigned*);
    unsigned recv_len = 123;
    CHECK(reinterpret_cast<recv_fn>(resolve("EOS_P2P_ReceivePacket"))(
              eos_auth, nullptr, nullptr, nullptr, nullptr, nullptr,
              &recv_len) == 18 /*EOS_NotFound*/ && recv_len == 0,
          "EOS_P2P_ReceivePacket polls honestly (EOS_NotFound, len 0)");
  }
  eos_Platform_Release(eos_plat);
  CHECK(eos_Shutdown() == 0, "EOS_Shutdown succeeds");
  galaxy_Init(nullptr);
  CHECK(galaxy_IsSignedIn() == 0, "GOG Galaxy reports offline (not signed in)");
  galaxy_Shutdown();

  // 8. Vivox + PlayFab honest-offline (bridge_vivox_playfab)
  printf("-- Vivox + PlayFab honest-offline\n");
  CHECK(trt_bridge_register_vivox_playfab() == 0,
        "trt_bridge_register_vivox_playfab succeeds");
  CHECK(trt_resolve_export("vx_sdk.dll", "vx_initialize3", 0) != nullptr &&
            trt_resolve_export("vivoxsdk.dll", "vx_get_message", 0) != nullptr &&
            trt_resolve_export("PlayFabCore.dll", "PFInitialize", 0) != nullptr &&
            trt_resolve_export("PlayFabMultiplayer.dll",
                               "PFMultiplayerInitialize", 0) != nullptr &&
            trt_resolve_export("Party.dll",
                               "?GetSingleton@PartyManager@Party@@SAAEAV12@XZ",
                               0) != nullptr &&
            trt_resolve_export("xgameruntime.dll", "XAsyncGetStatus", 0) !=
                nullptr,
        "Vivox/PlayFab/Party/XAsync exports resolve on their DLL names");
  {
    // Vivox: init succeeds locally, connector/login/join fail named with
    // delivered response + login-state event, local mute state is real.
    CHECK(vx_is_initialized() == 0, "Vivox starts uninitialized");
    void* msg = reinterpret_cast<void*>(1);
    CHECK(vx_get_message(&msg) == -2 && msg == nullptr,
          "vx_get_message before init returns VX_GET_MESSAGE_FAILURE");
    static unsigned char vx_config[1024];
    CHECK(vx_get_default_config3(vx_config, sizeof(vx_config)) == 0,
          "vx_get_default_config3 succeeds");
    static int vx_notify_calls = 0;
    auto vx_cb = +[](void* handle) TRT_GUEST_ABI {
      if (handle == reinterpret_cast<void*>(0x1234)) ++vx_notify_calls;
    };
    void* cb_handle = reinterpret_cast<void*>(0x1234);
    memcpy(vx_config + 384, &cb_handle, sizeof(cb_handle));
    void* cb_fn = reinterpret_cast<void*>(vx_cb);
    memcpy(vx_config + 400, &cb_fn, sizeof(cb_fn));
    CHECK(vx_initialize3(vx_config, sizeof(vx_config)) == 0,
          "vx_initialize3 succeeds (local lifecycle)");
    CHECK(vx_is_initialized() == 1, "vx_is_initialized reports 1");
    CHECK(vx_initialize3(vx_config, sizeof(vx_config)) == 1085,
          "second vx_initialize3 returns VxErrorAlreadyInitialized");
    CHECK(strstr(vx_get_sdk_version_info(), "offline") != nullptr,
          "vx_get_sdk_version_info is truthful about offline surface");
    CHECK(strstr(vx_get_error_string(5003), "ConnectionTerminated") != nullptr,
          "vx_get_error_string names VxErrorConnectionTerminated");

    auto vx_drain_resp = [](int want_type) -> int {
      void* m = nullptr;
      if (vx_get_message(&m) != 0 || !m) return -999;
      const unsigned char* b = static_cast<const unsigned char*>(m);
      int msg_type, resp_type, return_code, status_code;
      memcpy(&msg_type, b, 4);
      memcpy(&resp_type, b + 4, 4);
      memcpy(&return_code, b + 8, 4);
      memcpy(&status_code, b + 12, 4);
      vx_destroy_message(m);
      if (msg_type != 2 || resp_type != want_type) return -998;
      return return_code == 0 ? status_code : -status_code;
    };

    void* req = nullptr;
    CHECK(vx_req_connector_create_create(&req) == 0 && req != nullptr,
          "vx_req_connector_create_create allocates request");
    int req_count = -1;
    CHECK(vx_issue_request3(req, &req_count) == 0 && req_count >= 1,
          "vx_issue_request3 queues connector response");
    CHECK(vx_notify_calls >= 1,
          "pf_sdk_message_callback fired for queued Vivox message");
    CHECK(vx_drain_resp(1) == -5003,
          "connector_create fails VxErrorConnectionTerminated (no fake connector)");

    CHECK(vx_req_account_anonymous_login_create(&req) == 0,
          "vx_req_account_anonymous_login_create allocates request");
    CHECK(vx_issue_request3(req, nullptr) == 0, "login request issued");
    CHECK(vx_drain_resp(131) == -5003,
          "anonymous login fails named, never fake logged-in");
    msg = nullptr;
    CHECK(vx_get_message(&msg) == 0 && msg != nullptr,
          "login failure event delivered (no hang waiting on login state)");
    {
      const unsigned char* b = static_cast<const unsigned char*>(msg);
      int msg_type, evt_type, state, status_code;
      void* account_handle;
      memcpy(&msg_type, b, 4);
      memcpy(&evt_type, b + 4, 4);
      memcpy(&state, b + 8, 4);
      memcpy(&account_handle, b + 16, sizeof(account_handle));
      memcpy(&status_code, b + 24, 4);
      CHECK(msg_type == 3 && evt_type == 2 && state == 0 &&
                account_handle == nullptr && status_code == 5003,
            "evt_account_login_state_change: logged_out + 5003 + no account");
      vx_destroy_message(msg);
    }

    CHECK(vx_req_sessiongroup_add_session_create(&req) == 0,
          "vx_req_sessiongroup_add_session_create allocates request");
    CHECK(vx_issue_request3(req, nullptr) == 0, "channel join issued");
    CHECK(vx_drain_resp(8) == -5003,
          "channel join fails named (no fake voice session)");

    CHECK(vx_req_connector_mute_local_mic_create(&req) == 0,
          "mute request allocates");
    {
      int mute = 1;
      memcpy(static_cast<unsigned char*>(req) + 32, &mute, 4);
    }
    CHECK(vx_issue_request3(req, nullptr) == 0, "local mic mute issued");
    CHECK(vx_drain_resp(61) == 0, "local mic mute succeeds (real local state)");
    CHECK(vx_req_connector_get_local_audio_info_create(&req) == 0,
          "audio info request allocates");
    CHECK(vx_issue_request3(req, nullptr) == 0, "audio info issued");
    msg = nullptr;
    CHECK(vx_get_message(&msg) == 0 && msg != nullptr,
          "local audio info response delivered");
    {
      int mic_muted = -1;
      memcpy(&mic_muted, static_cast<unsigned char*>(msg) + 40, 4);
      CHECK(mic_muted == 1, "local audio info reports the real mute state");
      vx_destroy_message(msg);
    }
    CHECK(vx_req_aux_get_capture_devices_create(&req) == 0,
          "capture devices request allocates");
    CHECK(vx_issue_request3(req, nullptr) == 0, "capture enumeration issued");
    msg = nullptr;
    CHECK(vx_get_message(&msg) == 0 && msg != nullptr,
          "capture enumeration response delivered");
    {
      int count = -1;
      memcpy(&count, static_cast<unsigned char*>(msg) + 40, 4);
      CHECK(count == 0, "capture device enumeration truthfully empty (no fake mic)");
      vx_destroy_message(msg);
    }
    msg = reinterpret_cast<void*>(1);
    CHECK(vx_get_message(&msg) == -1 && msg == nullptr,
          "vx_get_message on empty queue returns VX_GET_MESSAGE_NO_MESSAGE");
    CHECK(vx_wait_for_message(20) == nullptr,
          "vx_wait_for_message times out instead of hanging");
    char* random_id = vx_get_random_user_id("guest-");
    CHECK(random_id != nullptr && strncmp(random_id, "guest-", 6) == 0,
          "vx_get_random_user_id formats a local guest id");
    vx_free(random_id);
    CHECK(vx_debug_generate_token("issuer", 0, "login", 1, "sub", "from",
                                  "to", nullptr, 0) == nullptr,
          "vx_debug_generate_token mints nothing offline");
    CHECK(vx_uninitialize() == 0 && vx_is_initialized() == 0,
          "vx_uninitialize tears down local state");
  }
  {
    // PlayFab Core: init/config local, login completes async named.
    void* config = reinterpret_cast<void*>(1);
    CHECK(PFServiceConfigCreateHandle("https://ABCDEF.playfabapi.com",
                                      "ABCDEF", &config) ==
                  static_cast<int>(0x89235400u) &&
              config == nullptr,
          "PFServiceConfigCreateHandle before init -> E_PF_CORE_NOT_INITIALIZED");
    CHECK(PFInitialize(nullptr) == 0, "PFInitialize succeeds (local)");
    CHECK(PFServiceConfigCreateHandle("https://ABCDEF.playfabapi.com",
                                      "ABCDEF", &config) == 0 &&
              config != nullptr,
          "PFServiceConfigCreateHandle returns a real local handle");
    void* config2 = nullptr;
    CHECK(PFServiceConfigDuplicateHandle(config, &config2) == 0 &&
              config2 == config,
          "PFServiceConfigDuplicateHandle refcounts the handle");
    CHECK(PFServiceConfigCloseHandle(config2) == 0,
          "PFServiceConfigCloseHandle releases one reference");

    struct XAsyncBlock {
      void* queue;
      void* context;
      void* callback;
      unsigned char internal[32];
    };
    static int pf_cb_calls = 0;
    auto pf_cb = +[](void* block) TRT_GUEST_ABI {
      (void)block;
      ++pf_cb_calls;
    };
    XAsyncBlock async{};
    async.callback = reinterpret_cast<void*>(pf_cb);
    int request = 0;
    CHECK(PFAuthenticationLoginWithCustomIDAsync(config, &request, &async) ==
              0,
          "login Async starts (failure is delivered async)");
    const int login_status = XAsyncGetStatus(&async, 1);
    CHECK(login_status == static_cast<int>(0x89235006u),
          "login completes E_HC_NO_NETWORK, no hang, no fake entity");
    for (int i = 0; i < 200 && pf_cb_calls == 0; ++i) usleep(5000);
    CHECK(pf_cb_calls >= 1, "XAsync completion callback fired");
    size_t result_size = 123;
    CHECK(PFAuthenticationLoginWithCustomIDGetResultSize(&async,
                                                         &result_size) ==
                  static_cast<int>(0x89235006u) &&
              result_size == 0,
          "login GetResultSize mirrors the failure with size 0");
    void* entity = reinterpret_cast<void*>(1);
    const void* result = reinterpret_cast<const void*>(1);
    size_t used = 123;
    CHECK(PFAuthenticationLoginWithCustomIDGetResult(
              &async, &entity, 0, nullptr, &result, &used) ==
                  static_cast<int>(0x89235006u) &&
              entity == nullptr && result == nullptr && used == 0,
          "login GetResult yields no entity handle or session ticket");
    XAsyncBlock token_async{};
    CHECK(PFEntityGetEntityTokenAsync(nullptr, &token_async) == 0,
          "entity token Async starts");
    CHECK(XAsyncGetStatus(&token_async, 1) ==
              static_cast<int>(0x89235411u),
          "entity token completes E_PF_NOENTITYTOKEN");
    CHECK(PFServiceConfigCloseHandle(config) == 0,
          "PFServiceConfigCloseHandle releases the last reference");
  }
  {
    // PlayFab Multiplayer: lobby create/join deliver Completed state
    // changes with the failure; matchmaking/find fail sync named.
    void* mp = nullptr;
    CHECK(PFMultiplayerInitialize("ABCDEF", &mp) == 0 && mp != nullptr,
          "PFMultiplayerInitialize succeeds (local)");
    struct EntityKey { const char* id; const char* type; };
    EntityKey creator{"player1", "title_player_account"};
    int create_cfg = 0, join_cfg = 0;
    void* lobby = reinterpret_cast<void*>(1);
    CHECK(PFMultiplayerCreateAndJoinLobby(mp, &creator, &create_cfg,
                                           &join_cfg, nullptr, &lobby) ==
                  static_cast<int>(0x89236402u) &&
              lobby == nullptr,
          "create lobby without entity token fails sync 0x89236402");
    CHECK(PFMultiplayerSetEntityToken(mp, &creator, "presented-token") == 0,
          "PFMultiplayerSetEntityToken records token presence locally");
    int async_marker = 42;
    CHECK(PFMultiplayerCreateAndJoinLobby(mp, &creator, &create_cfg,
                                           &join_cfg, &async_marker,
                                           &lobby) == 0 &&
              lobby != nullptr,
          "create lobby starts async with a lobby handle");
    unsigned change_count = 0;
    const void* const* changes = nullptr;
    CHECK(PFMultiplayerStartProcessingLobbyStateChanges(
              mp, &change_count, &changes) == 0 &&
              change_count == 1 && changes != nullptr,
          "lobby Completed state change delivered (no hang)");
    {
      const unsigned char* b =
          static_cast<const unsigned char*>(changes[0]);
      unsigned change_type;
      int result;
      void* ctx;
      memcpy(&change_type, b, 4);
      memcpy(&result, b + 4, 4);
      memcpy(&ctx, b + 8, sizeof(ctx));
      CHECK(change_type == 0 &&
                result == static_cast<int>(0x89235006u) &&
                ctx == &async_marker,
            "CreateAndJoinLobbyCompleted: E_HC_NO_NETWORK + asyncContext");
    }
    CHECK(PFMultiplayerFinishProcessingLobbyStateChanges(mp, change_count,
                                                          changes) == 0,
          "FinishProcessingLobbyStateChanges releases the batch");
    const char* connection = reinterpret_cast<const char*>(1);
    CHECK(PFLobbyGetConnectionString(lobby, &connection) ==
                  static_cast<int>(0x89235006u) &&
              connection == nullptr,
          "no lobby connection string is invented");
    unsigned member_count = 99;
    const void* members = reinterpret_cast<const void*>(1);
    CHECK(PFLobbyGetMembers(lobby, &member_count, &members) == 0 &&
              member_count == 0 && members == nullptr,
          "failed lobby truthfully has no members");
    int ctx_marker = 7;
    void* ctx_out = nullptr;
    CHECK(PFLobbySetCustomContext(lobby, &ctx_marker) == 0 &&
              PFLobbyGetCustomContext(lobby, &ctx_out) == 0 &&
              ctx_out == &ctx_marker,
          "lobby custom context is real local state");
    void* lobby2 = nullptr;
    CHECK(PFMultiplayerJoinLobby(mp, &creator, "connection-string",
                                  &join_cfg, nullptr, &lobby2) == 0 &&
              lobby2 != nullptr,
          "join lobby starts async");
    change_count = 0;
    changes = nullptr;
    CHECK(PFMultiplayerStartProcessingLobbyStateChanges(
              mp, &change_count, &changes) == 0 &&
              change_count == 1,
          "join lobby Completed state change delivered");
    {
      unsigned change_type;
      int result;
      memcpy(&change_type, changes[0], 4);
      memcpy(&result, static_cast<const unsigned char*>(changes[0]) + 4, 4);
      CHECK(change_type == 1 && result == static_cast<int>(0x89235006u),
            "JoinLobbyCompleted: E_HC_NO_NETWORK");
    }
    PFMultiplayerFinishProcessingLobbyStateChanges(mp, change_count, changes);
    CHECK(PFMultiplayerFindLobbies(mp, &creator, &create_cfg, nullptr) ==
              static_cast<int>(0x89235006u),
          "FindLobbies fails sync named offline");
    void* ticket = reinterpret_cast<void*>(1);
    CHECK(PFMultiplayerCreateMatchmakingTicket(mp, &creator, &create_cfg,
                                                nullptr, &ticket) ==
                  static_cast<int>(0x89235006u) &&
              ticket == nullptr,
          "matchmaking ticket fails sync named, no ticket invented");
    CHECK(PFMultiplayerUninitialize(mp) == 0,
          "PFMultiplayerUninitialize tears down local state");
  }
  {
    // Party: manager lifecycle local, user/network fail named.
    void* party = party_GetSingleton();
    CHECK(party != nullptr, "PartyManager::GetSingleton returns the manager");
    CHECK(party_Initialize_title(party, "ABCDEF") == 0,
          "PartyManager::Initialize succeeds (local)");
    void* user = reinterpret_cast<void*>(1);
    CHECK(party_CreateLocalUser_v1(party, "entity1", "token", &user) == 34 &&
              user == nullptr,
          "CreateLocalUser fails named (no entity token offline)");
    int network_cfg = 0;
    CHECK(party_CreateNewNetwork(party, &user, &network_cfg, 0, nullptr,
                                  nullptr, nullptr, nullptr, nullptr) == 58,
          "CreateNewNetwork fails network-not-ready, no descriptor invented");
    unsigned party_count = 99;
    const void* const* party_changes =
        reinterpret_cast<const void* const*>(1);
    CHECK(party_StartProcessingStateChanges(party, &party_count,
                                            &party_changes) == 0 &&
              party_count == 0 && party_changes == nullptr,
          "Party state-change processing drains empty (no hang)");
    const char* party_msg = nullptr;
    CHECK(party_GetErrorMessage(58, &party_msg) == 0 &&
              party_msg != nullptr && strstr(party_msg, "offline") != nullptr,
          "PartyManager::GetErrorMessage names the offline failure");
    party_Cleanup(party);
    int party_config = 0;
    CHECK(party_Initialize_config(party, &party_config) == 0,
          "PartyManager::Initialize(config) succeeds after Cleanup");
    party_Cleanup(party);
  }

  printf("RESULT: ALL PASS\n");
  return 0;
}

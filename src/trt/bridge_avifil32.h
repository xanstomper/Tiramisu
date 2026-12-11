// tiramisu/src/trt/bridge_avifil32.h
// Video for Windows (avifil32.dll) for the guest.
//
// Ported from Wine dlls/avifil32 (api.c, avifile.c, getframe.c, tmpfile.c)
// at wine-mirror/wine commit 42c95e676ec8d00245af5839d39ba330dc6576d0
// (LGPL-2.1+), adapted to Tiramisu's bridge:
//
//   - mmio (HMMIO) replaced by plain host FILE* + a small RIFF chunk layer.
//     Guest paths resolve through the VFS (trt_vfs_resolve_utf16_rw).
//   - COM apartments / CoCreateInstance for handler classes dropped: the
//     AVIFile handler is created directly. No registry, so the default
//     compressor lookup in AVIMakeCompressedStream finds nothing.
//   - No codec stack on the console: IGetFrame passes uncompressed (BI_RGB)
//     frames through with no decompressor; compressed video returns
//     AVIERR_NOCOMPRESSOR from AVIStreamGetFrameOpen, exactly as Wine does
//     when ICLocate finds no decompressor. msvfw32 ICLocate stays a stub
//     returning 0, consistent with that.
//   - No UI on the console: AVISaveOptions returns FALSE (no options
//     chosen, as if the user cancelled); AVISaveOptionsFree really frees.
//   - WAVFile handler (.wav via AVIFileOpen) is NOT ported yet: a .wav
//     parses as RIFF/WAVE, not RIFF/AVI, so AVIFileOpen returns
//     AVIERR_BADFORMAT for it. ACMStream/ICMStream (compressed streams)
//     and EditStream* are likewise deferred.
//
// Telemetry that motivated this (36 mentions): Subnautica (read path:
// AVIFileOpenA / AVIFileGetStream / AVIStreamGetFrame for cutscenes),
// Splinter Cell Conviction + Dark Sector (write path: AVIStreamWrite).
// The previous surface in bridge_sys_extras.cpp resolved the 9 read-path
// imports but answered every open with AVIERR_BADFORMAT ("no AVI parser");
// this file replaces that surface with a real parser.
#ifndef TIRAMISU_BRIDGE_AVIFIL32_H
#define TIRAMISU_BRIDGE_AVIFIL32_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Register avifil32.dll as BUILTIN with the full flat API below.
int trt_bridge_register_avifil32(void);

// ---- flat VfW API (TRT_GUEST_ABI; the guest calls these directly) ----
// uMode bits for AVIFileOpen*: OF_READ 0, OF_WRITE 1, OF_READWRITE 2,
// OF_CREATE 0x1000.
void TRT_GUEST_ABI avi_AVIClearClipboard(void);
i32 TRT_GUEST_ABI avi_AVIFileInit(void);
void TRT_GUEST_ABI avi_AVIFileExit(void);
i32 TRT_GUEST_ABI avi_AVIFileOpenA(void** ppfile, const char* szFile, u32 uMode, const void* lpHandler);
i32 TRT_GUEST_ABI avi_AVIFileOpenW(void** ppfile, const u16* szFile, u32 uMode, const void* lpHandler);
i32 TRT_GUEST_ABI avi_AVIFileInfoA(void* pfile, void* afi, i32 size);
i32 TRT_GUEST_ABI avi_AVIFileInfoW(void* pfile, void* afi, i32 size);
i32 TRT_GUEST_ABI avi_AVIFileGetStream(void* pfile, void** avis, u32 fccType, i32 lParam);
i32 TRT_GUEST_ABI avi_AVIFileCreateStreamA(void* pfile, void** ppavi, const void* psi);
i32 TRT_GUEST_ABI avi_AVIFileCreateStreamW(void* pfile, void** avis, const void* asi);
i32 TRT_GUEST_ABI avi_AVIFileWriteData(void* pfile, u32 fcc, const void* lp, i32 size);
i32 TRT_GUEST_ABI avi_AVIFileReadData(void* pfile, u32 fcc, void* lp, i32* size);
i32 TRT_GUEST_ABI avi_AVIFileEndRecord(void* pfile);
u32 TRT_GUEST_ABI avi_AVIFileAddRef(void* pfile);
u32 TRT_GUEST_ABI avi_AVIFileRelease(void* pfile);
u32 TRT_GUEST_ABI avi_AVIStreamAddRef(void* pstream);
u32 TRT_GUEST_ABI avi_AVIStreamRelease(void* pstream);
i32 TRT_GUEST_ABI avi_AVIStreamCreate(void** ppavi, i32 lParam1, i32 lParam2, const void* pclsidHandler);
i32 TRT_GUEST_ABI avi_AVIStreamInfoA(void* pstream, void* asi, i32 size);
i32 TRT_GUEST_ABI avi_AVIStreamInfoW(void* pstream, void* asi, i32 size);
i32 TRT_GUEST_ABI avi_AVIStreamFindSample(void* pstream, i32 pos, i32 flags);
i32 TRT_GUEST_ABI avi_AVIStreamReadFormat(void* pstream, i32 pos, void* format, i32* formatsize);
i32 TRT_GUEST_ABI avi_AVIStreamSetFormat(void* pstream, i32 pos, const void* format, i32 formatsize);
i32 TRT_GUEST_ABI avi_AVIStreamRead(void* pstream, i32 start, i32 samples, void* buffer, i32 buffersize, i32* bytesread, i32* samplesread);
i32 TRT_GUEST_ABI avi_AVIStreamWrite(void* pstream, i32 start, i32 samples, const void* buffer, i32 buffersize, u32 flags, i32* sampwritten, i32* byteswritten);
i32 TRT_GUEST_ABI avi_AVIStreamReadData(void* pstream, u32 fcc, void* lp, i32* lpread);
i32 TRT_GUEST_ABI avi_AVIStreamWriteData(void* pstream, u32 fcc, const void* lp, i32 size);
void* TRT_GUEST_ABI avi_AVIStreamGetFrameOpen(void* pstream, const void* lpbiWanted);
void* TRT_GUEST_ABI avi_AVIStreamGetFrame(void* pg, i32 pos);
i32 TRT_GUEST_ABI avi_AVIStreamGetFrameClose(void* pg);
i32 TRT_GUEST_ABI avi_AVIMakeCompressedStream(void** ppsCompressed, void* psSource, const void* aco, const void* pclsidHandler);
i32 TRT_GUEST_ABI avi_AVIMakeFileFromStreams(void** ppfile, i32 nStreams, void** ppStreams);
i32 TRT_GUEST_ABI avi_AVIStreamOpenFromFileA(void** ppavi, const char* szFile, u32 fccType, i32 lParam, u32 mode, const void* pclsidHandler);
i32 TRT_GUEST_ABI avi_AVIStreamOpenFromFileW(void** ppavi, const u16* szFile, u32 fccType, i32 lParam, u32 mode, const void* pclsidHandler);
i32 TRT_GUEST_ABI avi_AVIStreamBeginStreaming(void* pavi, i32 lStart, i32 lEnd, i32 lRate);
i32 TRT_GUEST_ABI avi_AVIStreamEndStreaming(void* pavi);
i32 TRT_GUEST_ABI avi_AVIStreamStart(void* pstream);
i32 TRT_GUEST_ABI avi_AVIStreamLength(void* pstream);
i32 TRT_GUEST_ABI avi_AVIStreamSampleToTime(void* pstream, i32 lSample);
i32 TRT_GUEST_ABI avi_AVIStreamTimeToSample(void* pstream, i32 lTime);
i32 TRT_GUEST_ABI avi_AVIBuildFilterA(char* szFilter, i32 cbFilter, i32 fSaving);
i32 TRT_GUEST_ABI avi_AVIBuildFilterW(u16* szFilter, i32 cbFilter, i32 fSaving);
i32 TRT_GUEST_ABI avi_AVISaveOptions(void* hWnd, u32 uFlags, i32 nStreams, void** ppavi, void** ppOptions);
i32 TRT_GUEST_ABI avi_AVISaveOptionsFree(i32 nStreams, void** ppOptions);

#ifdef __cplusplus
}
#endif

#endif  // TIRAMISU_BRIDGE_AVIFIL32_H
